#pragma once

// [System] extra_libraries loader & external graphics middleware coexistence registry:
// 1. Loads configured auxiliary DLLs outside the Windows loader lock (during
//    deferred runtime initialization / config reload) using altered search paths
//    so isolated extension directories resolve sibling dependencies cleanly
//    without dropping extra PE files into the game root directory.
// 2. Identifies registered extra modules, sibling modules loaded from those
//    extension directories, and known graphics hooks/addons (ReShade, OptiScaler,
//    DLSS5-Feeder, DFC, OpenNR, AMDNR, Streamline, NGX) so:
//    - DX12LoadLibraryRedirect passes through explicit System32\d3d12.dll loads;
//    - DXGIHooks allows chaining CreateSwapChain* vtable slots to unwrap our
//      command queue cleanly;
//    - D3D12CreateDevice leaves private synthetic/compute helper devices created
//      by neural-rendering addons unwrapped.

#include "../Config/DX12Config.h"
#include "DX12ImGuiI18n.h"
#include "DX12LoadLibraryRedirect.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

class DX12ExtraLibraries
{
public:
	static void ConfigureFromDocument(const Bunny::IniDocument &ini, HINSTANCE selfModule)
	{
		bool allowSwapChain = true;
		ini.GetGlobalBool(L"System", L"allow_extra_swapchain_hooks", &allowSwapChain);
		sAllowExtraSwapChainHooks.store(allowSwapChain, std::memory_order_release);

		bool bypassPrivate = true;
		ini.GetGlobalBool(L"System", L"bypass_foreign_private_devices", &bypassPrivate);
		sBypassForeignPrivateDevices.store(bypassPrivate, std::memory_order_release);

		std::wstring rawList;
		ini.GetGlobalString(L"System", L"extra_libraries", &rawList);

		wchar_t selfPathBuf[MAX_PATH] = {};
		std::wstring selfPath;
		if (selfModule && GetModuleFileNameW(selfModule, selfPathBuf, ARRAYSIZE(selfPathBuf)) > 0)
			selfPath = CanonicalizePath(selfPathBuf);

		ConfigureList(rawList, selfPath);
	}

	static void ConfigureList(const std::wstring &rawList, const std::wstring &selfModulePath = {})
	{
		const std::wstring selfCanon = selfModulePath.empty() ? ResolveSelfModulePath() : CanonicalizePath(selfModulePath);
		const std::wstring baseDir = ExtractDirectory(selfCanon);
		const std::wstring sysD3d12 = CanonicalizePath(DX12LoadLibraryRedirect::SystemD3D12Path());

		std::vector<std::wstring> tokens = SplitLibraryList(rawList);
		std::vector<std::wstring> resolvedPaths;
		std::vector<std::wstring> allowedDirs;

		for (const std::wstring &token : tokens) {
			std::wstring expanded = ExpandEnvVars(token);
			if (expanded.empty())
				continue;

			for (wchar_t &ch : expanded) {
				if (ch == L'/')
					ch = L'\\';
			}

			const bool isAbs =
				(expanded.size() >= 2 && expanded[1] == L':') ||
				(expanded.size() >= 2 && expanded[0] == L'\\' && expanded[1] == L'\\');

			std::wstring candidate = expanded;
			if (!isAbs && !baseDir.empty())
				candidate = baseDir + L"\\" + expanded;

			const std::wstring canon = CanonicalizePath(candidate);
			if (canon.empty())
				continue;

			if ((!selfCanon.empty() && EqualsIgnoreCase(canon, selfCanon)) ||
				(!sysD3d12.empty() && EqualsIgnoreCase(canon, sysD3d12))) {
				sBlockedSelfCount.fetch_add(1, std::memory_order_relaxed);
				continue;
			}

			if (!ContainsIgnoreCase(resolvedPaths, canon))
				resolvedPaths.push_back(canon);

			const std::wstring dir = ExtractDirectory(canon);
			if (!dir.empty() && !EqualsIgnoreCase(dir, baseDir) && !ContainsIgnoreCase(allowedDirs, dir))
				allowedDirs.push_back(dir);
		}

		AcquireSRWLockExclusive(&sLock);
		sSelfModulePath = selfCanon;
		sConfiguredPaths = std::move(resolvedPaths);
		for (const std::wstring &dir : allowedDirs) {
			if (!ContainsIgnoreCase(sAllowedDirectories, dir))
				sAllowedDirectories.push_back(dir);
		}
		ReleaseSRWLockExclusive(&sLock);
	}

	static size_t LoadConfiguredLibraries()
	{
		AcquireSRWLockExclusive(&sLoadLock);
		std::vector<std::wstring> pending;
		{
			AcquireSRWLockShared(&sLock);
			for (const std::wstring &path : sConfiguredPaths) {
				if (!ContainsIgnoreCase(sLoadedPaths, path))
					pending.push_back(path);
			}
			ReleaseSRWLockShared(&sLock);
		}

		size_t newlyLoaded = 0;
		for (const std::wstring &path : pending) {
			const DWORD attrs = GetFileAttributesW(path.c_str());
			if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
				sFailedLoadCount.fetch_add(1, std::memory_order_relaxed);
				continue;
			}

			HMODULE mod = nullptr;
			{
				DX12LoadLibraryRedirectSuppressScope suppressRedirect;
				mod = LoadLibraryExW(
					path.c_str(),
					nullptr,
					LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
				if (!mod) {
					mod = LoadLibraryExW(
						path.c_str(),
						nullptr,
						LOAD_WITH_ALTERED_SEARCH_PATH);
				}
			}

			if (!mod) {
				sFailedLoadCount.fetch_add(1, std::memory_order_relaxed);
				continue;
			}

			RegisterLoadedModule(mod, path);
			DX12ImGuiI18n::TryInstallForLoadedModule(mod, path);
			++newlyLoaded;
		}
		ReleaseSRWLockExclusive(&sLoadLock);
		return newlyLoaded;
	}

	static void RegisterLoadedModule(HMODULE mod, const std::wstring &knownPath = {})
	{
		if (!mod)
			return;
		std::wstring canon = knownPath.empty() ? GetModulePathCanonical(mod) : CanonicalizePath(knownPath);
		const std::wstring dir = ExtractDirectory(canon);
		const std::wstring baseDir = ExtractDirectory(ResolveSelfModulePath());

		AcquireSRWLockExclusive(&sLock);
		bool exists = false;
		for (HMODULE existing : sLoadedModules) {
			if (existing == mod) {
				exists = true;
				break;
			}
		}
		if (!exists) {
			sLoadedModules.push_back(mod);
			sLoadedModuleCount.store(sLoadedModules.size(), std::memory_order_release);
		}
		if (!canon.empty() && !ContainsIgnoreCase(sLoadedPaths, canon))
			sLoadedPaths.push_back(canon);
		if (!dir.empty() && !EqualsIgnoreCase(dir, baseDir) && !ContainsIgnoreCase(sAllowedDirectories, dir))
			sAllowedDirectories.push_back(dir);
		ReleaseSRWLockExclusive(&sLock);
	}

	static void ResetForTests()
	{
		sAllowExtraSwapChainHooks.store(true, std::memory_order_release);
		sBypassForeignPrivateDevices.store(true, std::memory_order_release);
		sPrimaryDeviceWrapped.store(false, std::memory_order_release);
		sBlockedSelfCount.store(0, std::memory_order_release);
		sFailedLoadCount.store(0, std::memory_order_release);
		tMainDeviceCreateDepth = 0;

		AcquireSRWLockExclusive(&sLock);
		sSelfModulePath.clear();
		sConfiguredPaths.clear();
		sLoadedPaths.clear();
		sAllowedDirectories.clear();
		sLoadedModules.clear();
		sLoadedModuleCount.store(0, std::memory_order_release);
		ReleaseSRWLockExclusive(&sLock);
	}

	static void NotifyPrimaryDeviceWrapped() noexcept
	{
		sPrimaryDeviceWrapped.store(true, std::memory_order_release);
	}

	static bool HasWrappedPrimaryDevice() noexcept
	{
		return sPrimaryDeviceWrapped.load(std::memory_order_acquire);
	}

	static bool AllowExtraSwapChainHooks() noexcept
	{
		return sAllowExtraSwapChainHooks.load(std::memory_order_acquire);
	}

	static bool BypassForeignPrivateDevices() noexcept
	{
		return sBypassForeignPrivateDevices.load(std::memory_order_acquire);
	}

	static uint64_t BlockedSelfCount() noexcept
	{
		return sBlockedSelfCount.load(std::memory_order_acquire);
	}

	static uint64_t FailedLoadCount() noexcept
	{
		return sFailedLoadCount.load(std::memory_order_acquire);
	}

	static std::vector<std::wstring> ConfiguredPathsSnapshot()
	{
		AcquireSRWLockShared(&sLock);
		std::vector<std::wstring> copy = sConfiguredPaths;
		ReleaseSRWLockShared(&sLock);
		return copy;
	}

	static bool HasLoadedModules() noexcept
	{
		return sLoadedModuleCount.load(std::memory_order_acquire) != 0;
	}

	static size_t LoadedModuleCount()
	{
		AcquireSRWLockShared(&sLock);
		const size_t count = sLoadedModules.size();
		ReleaseSRWLockShared(&sLock);
		return count;
	}

	static bool IsRegisteredExtraModule(HMODULE mod)
	{
		if (!mod)
			return false;

		{
			AcquireSRWLockShared(&sLock);
			for (HMODULE existing : sLoadedModules) {
				if (existing == mod) {
					ReleaseSRWLockShared(&sLock);
					return true;
				}
			}
			const bool hasDirs = !sAllowedDirectories.empty();
			ReleaseSRWLockShared(&sLock);
			if (!hasDirs)
				return false;
		}

		const std::wstring modPath = GetModulePathCanonical(mod);
		if (modPath.empty())
			return false;

		AcquireSRWLockShared(&sLock);
		bool matchedDir = false;
		for (const std::wstring &dir : sAllowedDirectories) {
			if (IsPathUnderDirectory(modPath, dir)) {
				matchedDir = true;
				break;
			}
		}
		ReleaseSRWLockShared(&sLock);
		return matchedDir;
	}

	static bool IsKnownExternalGraphicsMiddlewareName(const std::wstring &fileName, const char **matchedLabelOut = nullptr) noexcept
	{
		if (fileName.empty())
			return false;

		const std::wstring lower = ToLowerAscii(fileName);
		if (lower == L"d3d12.dll" || lower == L"unityplayer.dll" || lower.ends_with(L".exe"))
			return false;

		auto matchPrefix = [&](const wchar_t *prefix, const char *label) -> bool {
			const size_t len = wcslen(prefix);
			if (lower.size() >= len && wcsncmp(lower.c_str(), prefix, len) == 0) {
				if (matchedLabelOut)
					*matchedLabelOut = label;
				return true;
			}
			return false;
		};

		auto matchSuffix = [&](const wchar_t *suffix, const char *label) -> bool {
			const size_t len = wcslen(suffix);
			if (lower.size() >= len && wcscmp(lower.c_str() + (lower.size() - len), suffix) == 0) {
				if (matchedLabelOut)
					*matchedLabelOut = label;
				return true;
			}
			return false;
		};

		// Never match game-shipped runtime libraries (sl.interposer.dll, nvngx_dlss*.dll,
		// amd_fidelityfx_*.dll, libxess*.dll, UnityPlayer.dll, GameAssembly.dll):
		// games using Streamline create their primary D3D12 device through sl.interposer.dll!
		return
			matchPrefix(L"reshade", "reshade") ||
			matchSuffix(L".addon64", "reshade_addon") ||
			matchSuffix(L".addon", "reshade_addon") ||
			matchSuffix(L".asi", "asi_plugin") ||
			matchPrefix(L"optiscaler", "optiscaler") ||
			matchPrefix(L"optipatcher", "optipatcher") ||
			matchPrefix(L"amdnr", "amdnr") ||
			matchPrefix(L"lmxxf", "lmxxf") ||
			matchPrefix(L"dlss5", "dlss5") ||
			matchPrefix(L"dlssnr", "dlssnr") ||
			matchPrefix(L"dlss-enabler", "dlss_enabler") ||
			matchPrefix(L"dlssg_to_fsr3", "dlssg_to_fsr3") ||
			matchPrefix(L"deep-fried-chicken", "dfc") ||
			matchPrefix(L"renodx", "renodx") ||
			matchPrefix(L"opennr", "opennr") ||
			matchPrefix(L"otterr", "otterr") ||
			matchPrefix(L"fakenvapi", "fakenvapi");
	}

	// Secondary synthetic/compute helper modules that create their OWN private
	// D3D12 device AFTER the game's primary rendering device is already wrapped.
	// Never include sl.*, nvngx*, amd_fidelityfx*, libxess*, ReShade64, or OptiScaler!
	static bool IsPrivateHelperDeviceModuleName(const std::wstring &fileName) noexcept
	{
		if (fileName.empty())
			return false;
		const std::wstring lower = ToLowerAscii(fileName);
		auto hasPrefix = [&](const wchar_t *p) { return lower.rfind(p, 0) == 0; };
		auto hasSuffix = [&](const wchar_t *s) {
			const size_t len = wcslen(s);
			return lower.size() >= len && wcscmp(lower.c_str() + (lower.size() - len), s) == 0;
		};

		return
			hasSuffix(L".addon64") ||
			hasSuffix(L".addon") ||
			hasPrefix(L"dlss5-feed") ||
			hasPrefix(L"dlss5_feed") ||
			hasPrefix(L"deep-fried-chicken") ||
			hasPrefix(L"lmxxfnrruntime");
	}

	static bool IsKnownExternalGraphicsMiddleware(HMODULE mod, const char **matchedLabelOut = nullptr)
	{
		if (!mod || mod == GetModuleHandleW(nullptr))
			return false;
		HMODULE self = nullptr;
		if (GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&DX12ExtraLibraries::ResetForTests), &self) && mod == self) {
			return false;
		}
		const std::wstring path = GetModulePathCanonical(mod);
		const std::wstring baseName = ExtractFileName(path);
		return IsKnownExternalGraphicsMiddlewareName(baseName, matchedLabelOut);
	}

	static bool IsAllowedSwapChainOwnerAddress(const void *targetAddress, const char **matchedLabelOut = nullptr)
	{
		if (!targetAddress || !AllowExtraSwapChainHooks())
			return false;
		HMODULE owner = ModuleFromAddress(targetAddress);
		if (!owner || owner == GetModuleHandleW(nullptr))
			return false;
		if (IsRegisteredExtraModule(owner)) {
			if (matchedLabelOut)
				*matchedLabelOut = "extra_library";
			return true;
		}
		if (IsKnownExternalGraphicsMiddleware(owner, matchedLabelOut))
			return true;

		// Also allow a local proxy dxgi.dll placed next to the executable (e.g.
		// user-installed ReShade/OptiScaler named dxgi.dll).
		const std::wstring ownerPath = GetModulePathCanonical(owner);
		const std::wstring baseName = ToLowerAscii(ExtractFileName(ownerPath));
		if (baseName == L"dxgi.dll") {
			if (matchedLabelOut)
				*matchedLabelOut = "local_dxgi_proxy";
			return true;
		}
		return false;
	}

	static bool ShouldBypassSystemD3D12RedirectForCaller(const void *callerAddress)
	{
		if (!callerAddress || !BypassForeignPrivateDevices())
			return false;
		HMODULE caller = ModuleFromAddress(callerAddress);
		if (!caller || caller == GetModuleHandleW(nullptr))
			return false;
		if (IsRegisteredExtraModule(caller))
			return true;

		// Do not bypass LoadLibrary redirect for un-registered DLLs sitting in the
		// game root directory (e.g. sl.interposer.dll must redirect to our d3d12.dll!).
		const std::wstring callerDir = ExtractDirectory(GetModulePathCanonical(caller));
		const std::wstring gameRootDir = ExtractDirectory(ResolveSelfModulePath());
		if (!gameRootDir.empty() && EqualsIgnoreCase(callerDir, gameRootDir))
			return false;

		return IsKnownExternalGraphicsMiddleware(caller);
	}

	static bool ShouldLeaveCreatedDeviceUnwrappedForCaller(const void *callerAddress)
	{
		// Ironclad invariant: NEVER bypass wrapping until the game's primary
		// D3D12 device has already been created and wrapped!
		if (!callerAddress || !BypassForeignPrivateDevices() || !HasWrappedPrimaryDevice() || tMainDeviceCreateDepth > 0)
			return false;
		HMODULE caller = ModuleFromAddress(callerAddress);
		if (!caller || caller == GetModuleHandleW(nullptr))
			return false;
		const std::wstring baseName = ExtractFileName(GetModulePathCanonical(caller));
		return IsPrivateHelperDeviceModuleName(baseName);
	}

	static bool IsMainApplicationCaller(const void *callerAddress)
	{
		if (!callerAddress)
			return false;
		HMODULE caller = ModuleFromAddress(callerAddress);
		if (!caller)
			return false;
		if (caller == GetModuleHandleW(nullptr))
			return true;
		const std::wstring lower = ToLowerAscii(ExtractFileName(GetModulePathCanonical(caller)));
		return lower == L"unityplayer.dll";
	}

	class MainDeviceCreateScope
	{
	public:
		explicit MainDeviceCreateScope(bool active) noexcept : mActive(active)
		{
			if (mActive)
				++tMainDeviceCreateDepth;
		}
		~MainDeviceCreateScope() noexcept
		{
			if (mActive && tMainDeviceCreateDepth > 0)
				--tMainDeviceCreateDepth;
		}
		MainDeviceCreateScope(const MainDeviceCreateScope &) = delete;
		MainDeviceCreateScope &operator=(const MainDeviceCreateScope &) = delete;
	private:
		bool mActive = false;
	};

private:
	static HMODULE ModuleFromAddress(const void *address) noexcept
	{
		if (!address)
			return nullptr;
		HMODULE mod = nullptr;
		if (!GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(address), &mod)) {
			return nullptr;
		}
		return mod;
	}

	static std::wstring ResolveSelfModulePath()
	{
		HMODULE self = nullptr;
		if (!GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&DX12ExtraLibraries::ResolveSelfModulePath), &self) || !self) {
			return {};
		}
		return GetModulePathCanonical(self);
	}

	static std::wstring GetModulePathCanonical(HMODULE mod)
	{
		if (!mod)
			return {};
		std::wstring buf(MAX_PATH, L'\0');
		for (;;) {
			const DWORD len = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
			if (len == 0)
				return {};
			if (len < buf.size()) {
				buf.resize(len);
				return CanonicalizePath(buf);
			}
			if (buf.size() >= 32768)
				return {};
			buf.resize(buf.size() * 2);
		}
	}

	static std::wstring CanonicalizePath(const std::wstring &raw)
	{
		if (raw.empty())
			return {};
		std::wstring cleaned = raw;
		for (wchar_t &ch : cleaned) {
			if (ch == L'/')
				ch = L'\\';
		}
		if (cleaned.size() >= 4 && wcsncmp(cleaned.c_str(), L"\\\\?\\", 4) == 0 &&
			(cleaned.size() < 8 || _wcsnicmp(cleaned.c_str(), L"\\\\?\\UNC\\", 8) != 0)) {
			cleaned.erase(0, 4);
		}
		const DWORD needed = GetFullPathNameW(cleaned.c_str(), 0, nullptr, nullptr);
		if (needed > 1 && needed <= 32768) {
			std::wstring full(needed, L'\0');
			const DWORD len = GetFullPathNameW(cleaned.c_str(), needed, full.data(), nullptr);
			if (len > 0 && len < needed) {
				full.resize(len);
				return full;
			}
		}
		return cleaned;
	}

	static std::wstring ExtractDirectory(const std::wstring &path)
	{
		const size_t slash = path.find_last_of(L"\\/");
		if (slash == std::wstring::npos)
			return {};
		return path.substr(0, slash);
	}

	static std::wstring ExtractFileName(const std::wstring &path)
	{
		const size_t slash = path.find_last_of(L"\\/");
		if (slash == std::wstring::npos)
			return path;
		return path.substr(slash + 1);
	}

	static std::wstring ExpandEnvVars(const std::wstring &input)
	{
		if (input.find(L'%') == std::wstring::npos)
			return input;
		const DWORD needed = ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
		if (needed <= 1 || needed > 32768)
			return input;
		std::wstring out(needed, L'\0');
		const DWORD written = ExpandEnvironmentStringsW(input.c_str(), out.data(), needed);
		if (written == 0 || written > needed)
			return input;
		out.resize(written - 1);
		return out;
	}

	static std::vector<std::wstring> SplitLibraryList(const std::wstring &raw)
	{
		std::vector<std::wstring> items;
		size_t i = 0;
		const size_t n = raw.size();
		while (i < n) {
			while (i < n && (raw[i] == L';' || raw[i] == L'\r' || raw[i] == L'\n' || raw[i] == L' ' || raw[i] == L'\t'))
				++i;
			if (i >= n)
				break;
			std::wstring token;
			bool inQuotes = false;
			while (i < n) {
				const wchar_t ch = raw[i];
				if (ch == L'"') {
					inQuotes = !inQuotes;
					++i;
					continue;
				}
				if (!inQuotes && (ch == L';' || ch == L'\r' || ch == L'\n'))
					break;
				token.push_back(ch);
				++i;
			}
			while (!token.empty() && (token.front() == L' ' || token.front() == L'\t'))
				token.erase(token.begin());
			while (!token.empty() && (token.back() == L' ' || token.back() == L'\t'))
				token.pop_back();
			if (!token.empty())
				items.push_back(std::move(token));
		}
		return items;
	}

	static std::wstring ToLowerAscii(std::wstring s)
	{
		for (wchar_t &ch : s) {
			if (ch >= L'A' && ch <= L'Z')
				ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
		}
		return s;
	}

	static bool EqualsIgnoreCase(const std::wstring &a, const std::wstring &b) noexcept
	{
		return a.size() == b.size() && _wcsicmp(a.c_str(), b.c_str()) == 0;
	}

	static bool ContainsIgnoreCase(const std::vector<std::wstring> &vec, const std::wstring &item) noexcept
	{
		for (const std::wstring &v : vec) {
			if (EqualsIgnoreCase(v, item))
				return true;
		}
		return false;
	}

	static bool IsPathUnderDirectory(const std::wstring &filePath, const std::wstring &dirPath) noexcept
	{
		if (dirPath.empty() || filePath.size() <= dirPath.size())
			return false;
		if (_wcsnicmp(filePath.c_str(), dirPath.c_str(), dirPath.size()) != 0)
			return false;
		const wchar_t sep = filePath[dirPath.size()];
		return sep == L'\\' || sep == L'/';
	}

	inline static std::atomic<bool> sAllowExtraSwapChainHooks{ true };
	inline static std::atomic<bool> sBypassForeignPrivateDevices{ true };
	inline static std::atomic<bool> sPrimaryDeviceWrapped{ false };
	inline static std::atomic<uint64_t> sBlockedSelfCount{ 0 };
	inline static std::atomic<uint64_t> sFailedLoadCount{ 0 };
	inline static std::atomic<size_t> sLoadedModuleCount{ 0 };
	inline static SRWLOCK sLoadLock = SRWLOCK_INIT;
	inline static SRWLOCK sLock = SRWLOCK_INIT;
	inline static std::wstring sSelfModulePath;
	inline static std::vector<std::wstring> sConfiguredPaths;
	inline static std::vector<std::wstring> sLoadedPaths;
	inline static std::vector<std::wstring> sAllowedDirectories;
	inline static std::vector<HMODULE> sLoadedModules;
	inline static thread_local unsigned tMainDeviceCreateDepth = 0;
};

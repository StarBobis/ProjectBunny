#pragma once

// [System] load_library_redirect parity with DX11 (D3D11Wrapper.cpp:1110-1230):
// intercepts LoadLibraryExW calls targeting System32\d3d12.dll and redirects
// them to the local proxy d3d12.dll next to our module, with self-load
// suppression, proxy_d3d12 auto-disable, "original_d3d12.dll" bypass, and
// "SUPPRESS_3DMIGOTO_REDIRECT" one-shot suppression.

#include "../Config/DX12Config.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>

enum class DX12LoadLibraryRedirectAction : uint8_t
{
	PassThrough = 0,
	SuppressSentinel = 1,
	LoadOriginalSystem = 2,
	RedirectToLocal = 3,
};

class DX12LoadLibraryRedirect
{
public:
	static constexpr int kDefaultMode = 2;

	static void Configure(int configuredMode, bool proxyChainingActive, const wchar_t *modulePath = nullptr)
	{
		const int effective = proxyChainingActive ? 0 : configuredMode;
		sConfiguredMode.store(configuredMode, std::memory_order_release);
		sProxyChainingActive.store(proxyChainingActive, std::memory_order_release);
		sEffectiveMode.store(effective, std::memory_order_release);

		if (modulePath) {
			AcquireSRWLockExclusive(&sPathLock);
			sModuleDir = ExtractDirectory(modulePath);
			ReleaseSRWLockExclusive(&sPathLock);
		}
	}

	static void ConfigureFromDocument(const Bunny::IniDocument &ini, HINSTANCE module)
	{
		int mode = kDefaultMode;
		ini.GetGlobalInt(L"System", L"load_library_redirect", &mode);

		std::wstring proxyPath;
		bool proxyChaining = false;
		if (ini.GetGlobalString(L"System", L"proxy_d3d12", &proxyPath))
			proxyChaining = !Bunny::IniDocumentText::Trim(proxyPath).empty();

		wchar_t modPath[MAX_PATH] = {};
		const wchar_t *resolvedModPath = nullptr;
		if (module && GetModuleFileNameW(module, modPath, ARRAYSIZE(modPath)) > 0)
			resolvedModPath = modPath;
		Configure(mode, proxyChaining, resolvedModPath);
	}

	static void ResetForTests()
	{
		sConfiguredMode.store(kDefaultMode, std::memory_order_release);
		sProxyChainingActive.store(false, std::memory_order_release);
		sEffectiveMode.store(kDefaultMode, std::memory_order_release);
		sRedirectCount.store(0, std::memory_order_release);
		sOriginalBypassCount.store(0, std::memory_order_release);
		sSuppressSentinelCount.store(0, std::memory_order_release);
		tSuppressNextCall = false;
		tSuppressDepth = 0;
		AcquireSRWLockExclusive(&sPathLock);
		sModuleDir.clear();
		ReleaseSRWLockExclusive(&sPathLock);
	}

	static int EffectiveMode() noexcept { return sEffectiveMode.load(std::memory_order_acquire); }
	static int ConfiguredMode() noexcept { return sConfiguredMode.load(std::memory_order_acquire); }
	static bool ProxyChainingActive() noexcept { return sProxyChainingActive.load(std::memory_order_acquire); }
	static uint64_t RedirectCount() noexcept { return sRedirectCount.load(std::memory_order_acquire); }
	static uint64_t OriginalBypassCount() noexcept { return sOriginalBypassCount.load(std::memory_order_acquire); }
	static uint64_t SuppressSentinelCount() noexcept { return sSuppressSentinelCount.load(std::memory_order_acquire); }

	static void PushInternalSuppress() noexcept { ++tSuppressDepth; }
	static void PopInternalSuppress() noexcept
	{
		if (tSuppressDepth > 0)
			--tSuppressDepth;
	}

	static std::wstring SystemD3D12Path()
	{
		wchar_t sysDir[MAX_PATH] = {};
		const UINT len = GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
		if (len == 0 || len >= ARRAYSIZE(sysDir))
			return {};
		std::wstring path(sysDir, len);
		if (!path.empty() && path.back() != L'\\')
			path.push_back(L'\\');
		path += L"d3d12.dll";
		return path;
	}

	static DX12LoadLibraryRedirectAction EvaluateRequest(
		LPCWSTR lpLibFileName, std::wstring *outResolvedPath, bool recordStats = true)
	{
		if (outResolvedPath)
			outResolvedPath->clear();
		if (!lpLibFileName || !lpLibFileName[0])
			return DX12LoadLibraryRedirectAction::PassThrough;

		if (_wcsicmp(lpLibFileName, L"SUPPRESS_3DMIGOTO_REDIRECT") == 0) {
			tSuppressNextCall = true;
			if (recordStats)
				sSuppressSentinelCount.fetch_add(1, std::memory_order_relaxed);
			return DX12LoadLibraryRedirectAction::SuppressSentinel;
		}

		if (tSuppressDepth > 0)
			return DX12LoadLibraryRedirectAction::PassThrough;

		if (tSuppressNextCall) {
			tSuppressNextCall = false;
			return DX12LoadLibraryRedirectAction::PassThrough;
		}

		if (EffectiveMode() <= 1)
			return DX12LoadLibraryRedirectAction::PassThrough;

		const std::wstring sysPath = SystemD3D12Path();
		if (sysPath.empty())
			return DX12LoadLibraryRedirectAction::PassThrough;

		if (_wcsicmp(lpLibFileName, L"original_d3d12.dll") == 0) {
			if (outResolvedPath)
				*outResolvedPath = sysPath;
			if (recordStats)
				sOriginalBypassCount.fetch_add(1, std::memory_order_relaxed);
			return DX12LoadLibraryRedirectAction::LoadOriginalSystem;
		}

		const std::wstring normalized = NormalizeLookupPath(lpLibFileName);
		if (_wcsicmp(normalized.c_str(), sysPath.c_str()) == 0) {
			std::wstring localPath = ResolveLocalD3D12Path();
			if (outResolvedPath)
				*outResolvedPath = localPath.empty() ? std::wstring(L"d3d12.dll") : std::move(localPath);
			if (recordStats)
				sRedirectCount.fetch_add(1, std::memory_order_relaxed);
			return DX12LoadLibraryRedirectAction::RedirectToLocal;
		}

		return DX12LoadLibraryRedirectAction::PassThrough;
	}

private:
	static std::wstring NormalizeLookupPath(LPCWSTR raw)
	{
		std::wstring path(raw ? raw : L"");
		for (wchar_t &ch : path) {
			if (ch == L'/')
				ch = L'\\';
		}
		if (path.size() >= 4 && wcsncmp(path.c_str(), L"\\\\?\\", 4) == 0 &&
			(path.size() < 8 || _wcsnicmp(path.c_str(), L"\\\\?\\UNC\\", 8) != 0)) {
			path.erase(0, 4);
		}
		return path;
	}

	static std::wstring ExtractDirectory(const wchar_t *modulePath)
	{
		if (!modulePath || !modulePath[0])
			return {};
		std::wstring dir = NormalizeLookupPath(modulePath);
		const size_t slash = dir.find_last_of(L'\\');
		if (slash == std::wstring::npos)
			return {};
		dir.resize(slash);
		return dir;
	}

	static std::wstring ResolveLocalD3D12Path()
	{
		std::wstring dir;
		AcquireSRWLockShared(&sPathLock);
		dir = sModuleDir;
		ReleaseSRWLockShared(&sPathLock);
		if (dir.empty()) {
			HMODULE self = nullptr;
			if (GetModuleHandleExW(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(&DX12LoadLibraryRedirect::ResolveLocalD3D12Path), &self) && self) {
				wchar_t selfPath[MAX_PATH] = {};
				if (GetModuleFileNameW(self, selfPath, ARRAYSIZE(selfPath)) > 0)
					dir = ExtractDirectory(selfPath);
			}
		}
		if (dir.empty())
			return L"d3d12.dll";
		return dir + L"\\d3d12.dll";
	}

	inline static std::atomic<int> sConfiguredMode{ kDefaultMode };
	inline static std::atomic<bool> sProxyChainingActive{ false };
	inline static std::atomic<int> sEffectiveMode{ kDefaultMode };
	inline static std::atomic<uint64_t> sRedirectCount{ 0 };
	inline static std::atomic<uint64_t> sOriginalBypassCount{ 0 };
	inline static std::atomic<uint64_t> sSuppressSentinelCount{ 0 };
	inline static SRWLOCK sPathLock = SRWLOCK_INIT;
	inline static std::wstring sModuleDir;
	inline static thread_local bool tSuppressNextCall = false;
	inline static thread_local unsigned tSuppressDepth = 0;
};

class DX12LoadLibraryRedirectSuppressScope
{
public:
	DX12LoadLibraryRedirectSuppressScope() noexcept
	{
		DX12LoadLibraryRedirect::PushInternalSuppress();
	}

	~DX12LoadLibraryRedirectSuppressScope() noexcept
	{
		DX12LoadLibraryRedirect::PopInternalSuppress();
	}

	DX12LoadLibraryRedirectSuppressScope(const DX12LoadLibraryRedirectSuppressScope &) = delete;
	DX12LoadLibraryRedirectSuppressScope &operator=(const DX12LoadLibraryRedirectSuppressScope &) = delete;
};

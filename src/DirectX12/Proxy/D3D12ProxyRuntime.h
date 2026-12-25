#pragma once

// d3d12 proxy runtime state, signatures, and target helper.
// Split out of DX12Hooks.h; include that umbrella header from existing code.

#include "../DX12Core.h"

#include "Nektra/NktHookLib.h"
#include "util_min.h"
#include "crc32c.h"

#include <d3dcompiler.h>

#include <climits>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <thread>

class D3D12ProxyRuntime
{
public:
	static HMODULE LoadRealD3D12();
	static void UnloadRealD3D12();
	static FARPROC GetRealProc(const char *name);
	static FARPROC GetRealProc(WORD ordinal);
	static UINT_PTR CallRealProc(
		const char *name,
		UINT_PTR a1 = 0, UINT_PTR a2 = 0, UINT_PTR a3 = 0, UINT_PTR a4 = 0,
		UINT_PTR a5 = 0, UINT_PTR a6 = 0, UINT_PTR a7 = 0, UINT_PTR a8 = 0);
	static UINT_PTR CallRealProc(
		WORD ordinal,
		UINT_PTR a1 = 0, UINT_PTR a2 = 0, UINT_PTR a3 = 0, UINT_PTR a4 = 0,
		UINT_PTR a5 = 0, UINT_PTR a6 = 0, UINT_PTR a7 = 0, UINT_PTR a8 = 0);
	static void Initialize(HINSTANCE module);
	static void DeferInitialize(
		HINSTANCE module, const wchar_t *proxyPath, const wchar_t *processPath, const wchar_t *reason);
	static void EnsureInitialized();
	static bool IsDeferredInitPending() noexcept;
	static void Shutdown();

	// Resolves [System] proxy_d3d12 from `configPath` (relative to modulePath's
	// directory if not absolute, falling back to SearchPathW for bare DLL names),
	// guarding against self-load recursion and falling back to System32\d3d12.dll
	// when absent, invalid, or pointing at self.
	static bool ResolveTargetPath(
		const wchar_t *modulePath, const wchar_t *configPath,
		std::wstring *outPath, bool *outUsedCustom = nullptr, bool *outBlockedSelf = nullptr)
	{
		if (outUsedCustom)
			*outUsedCustom = false;
		if (outBlockedSelf)
			*outBlockedSelf = false;
		if (!outPath)
			return false;
		outPath->clear();

		wchar_t sysDir[MAX_PATH] = {};
		if (!GetSystemDirectoryW(sysDir, MAX_PATH))
			return false;
		std::wstring fallback = sysDir;
		if (!fallback.empty() && fallback.back() != L'\\')
			fallback.push_back(L'\\');
		fallback += L"d3d12.dll";

		auto canonicalize = [](const std::wstring &raw) -> std::wstring {
			wchar_t full[MAX_PATH] = {};
			const DWORD len = GetFullPathNameW(raw.c_str(), MAX_PATH, full, nullptr);
			return (len > 0 && len < MAX_PATH) ? std::wstring(full) : raw;
		};

		std::wstring selfCanonical;
		std::wstring baseDir;
		if (modulePath && modulePath[0]) {
			selfCanonical = canonicalize(modulePath);
			const size_t slash = selfCanonical.find_last_of(L"\\/");
			if (slash != std::wstring::npos)
				baseDir = selfCanonical.substr(0, slash);
		}

		std::wstring iniPath;
		if (configPath && configPath[0]) {
			iniPath = configPath;
		} else {
			if (!baseDir.empty()) {
				const std::wstring besideDll = baseDir + L"\\d3dx.ini";
				if (GetFileAttributesW(besideDll.c_str()) != INVALID_FILE_ATTRIBUTES)
					iniPath = besideDll;
			}
			if (iniPath.empty()) {
				wchar_t cwd[MAX_PATH] = {};
				const DWORD cwdLen = GetCurrentDirectoryW(MAX_PATH, cwd);
				if (cwdLen > 0 && cwdLen < MAX_PATH) {
					std::wstring cwdIni(cwd, cwdLen);
					if (!cwdIni.empty() && cwdIni.back() != L'\\')
						cwdIni.push_back(L'\\');
					cwdIni += L"d3dx.ini";
					if (GetFileAttributesW(cwdIni.c_str()) != INVALID_FILE_ATTRIBUTES)
						iniPath = std::move(cwdIni);
				}
			}
			if (iniPath.empty() && !baseDir.empty())
				iniPath = baseDir + L"\\d3dx.ini";
		}

		auto readProxySettingUtf8 = [](const std::wstring &path, std::wstring *outValue) -> bool {
			if (!outValue || path.empty())
				return false;
			outValue->clear();
			HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return false;
			LARGE_INTEGER fullSize{};
			bool found = false;
			if (GetFileSizeEx(file, &fullSize) && fullSize.QuadPart > 0 &&
				fullSize.QuadPart <= static_cast<LONGLONG>(MAXDWORD)) {
				const DWORD fileSize = static_cast<DWORD>(fullSize.QuadPart);
				std::string bytes(static_cast<size_t>(fileSize) + 1, '\0');
				DWORD readSize = 0;
				if (ReadFile(file, bytes.data(), fileSize, &readSize, nullptr) && readSize == fileSize) {
					const char *start = bytes.data();
					if (fileSize >= 3 &&
						static_cast<unsigned char>(start[0]) == 0xEF &&
						static_cast<unsigned char>(start[1]) == 0xBB &&
						static_cast<unsigned char>(start[2]) == 0xBF) {
						start += 3;
					}
					if (const char *section = find_ini_section_lite(start, "system")) {
						char rawUtf8[MAX_PATH * 4] = {};
						if (find_ini_setting_lite(section, "proxy_d3d12", rawUtf8, sizeof(rawUtf8)) && rawUtf8[0]) {
							int wideLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rawUtf8, -1, nullptr, 0);
							UINT codePage = CP_UTF8;
							DWORD flags = MB_ERR_INVALID_CHARS;
							if (wideLen <= 0) {
								codePage = CP_ACP;
								flags = 0;
								wideLen = MultiByteToWideChar(codePage, flags, rawUtf8, -1, nullptr, 0);
							}
							if (wideLen > 1) {
								std::wstring wide(static_cast<size_t>(wideLen - 1), L'\0');
								if (MultiByteToWideChar(codePage, flags, rawUtf8, -1, wide.data(), wideLen) > 0) {
									*outValue = std::move(wide);
									found = true;
								}
							}
						}
					}
				}
			}
			CloseHandle(file);
			return found;
		};

		if (!iniPath.empty()) {
			std::wstring candidate;
			if (readProxySettingUtf8(iniPath, &candidate)) {
				while (!candidate.empty() && (candidate.front() == L' ' || candidate.front() == L'\t' || candidate.front() == L'"'))
					candidate.erase(candidate.begin());
				while (!candidate.empty() && (candidate.back() == L' ' || candidate.back() == L'\t' || candidate.back() == L'"'))
					candidate.pop_back();
				for (wchar_t &ch : candidate) {
					if (ch == L'/')
						ch = L'\\';
				}
				if (!candidate.empty()) {
					const bool isAbsolute =
						(candidate.size() >= 2 && candidate[1] == L':') ||
						(candidate.size() >= 2 && candidate[0] == L'\\' && candidate[1] == L'\\');
					const bool isBareName = candidate.find(L'\\') == std::wstring::npos;

					auto acceptCandidate = [&](const std::wstring &resolved) -> bool {
						const std::wstring canon = canonicalize(resolved);
						if (!selfCanonical.empty() && _wcsicmp(canon.c_str(), selfCanonical.c_str()) == 0) {
							if (outBlockedSelf)
								*outBlockedSelf = true;
							return false;
						}
						if (GetFileAttributesW(canon.c_str()) != INVALID_FILE_ATTRIBUTES) {
							*outPath = canon;
							if (outUsedCustom)
								*outUsedCustom = true;
							return true;
						}
						return false;
					};

					if (isAbsolute) {
						if (acceptCandidate(candidate))
							return true;
					} else {
						if (!baseDir.empty() && acceptCandidate(baseDir + L"\\" + candidate))
							return true;
						if (isBareName && !(outBlockedSelf && *outBlockedSelf)) {
							wchar_t searched[MAX_PATH] = {};
							const DWORD foundLen = SearchPathW(
								nullptr, candidate.c_str(), L".dll", MAX_PATH, searched, nullptr);
							if (foundLen > 0 && foundLen < MAX_PATH && acceptCandidate(searched))
								return true;
						}
					}
				}
			}
		}

		*outPath = std::move(fallback);
		return true;
	}
};


class D3D12ProxySignatures
{
public:
	using CreateDevice = HRESULT(WINAPI *)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
	using GetDebugInterface = HRESULT(WINAPI *)(REFIID, void**);
	using SerializeRootSignature = HRESULT(WINAPI *)(
		const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
	using CreateRootSignatureDeserializer = HRESULT(WINAPI *)(LPCVOID, SIZE_T, REFIID, void**);
	using SerializeVersionedRootSignature = HRESULT(WINAPI *)(
		const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
	using CreateVersionedRootSignatureDeserializer = HRESULT(WINAPI *)(LPCVOID, SIZE_T, REFIID, void**);
	using EnableExperimentalFeatures = HRESULT(WINAPI *)(UINT, const IID*, void*, UINT*);
	using GetInterface = HRESULT(WINAPI *)(REFCLSID, REFIID, void**);
	using Generic = UINT_PTR(WINAPI *)(
		UINT_PTR, UINT_PTR, UINT_PTR, UINT_PTR,
		UINT_PTR, UINT_PTR, UINT_PTR, UINT_PTR);
};


class D3D12ProxyState
{
public:
	inline static HMODULE RealD3D12 = nullptr;
	inline static D3D12ProxySignatures::CreateDevice OrigCreateDevice = nullptr;
	inline static D3D12ProxySignatures::GetDebugInterface OrigGetDebugInterface = nullptr;
	inline static D3D12ProxySignatures::SerializeRootSignature OrigSerializeRootSignature = nullptr;
	inline static D3D12ProxySignatures::CreateRootSignatureDeserializer OrigCreateRootSignatureDeserializer = nullptr;
	inline static D3D12ProxySignatures::SerializeVersionedRootSignature OrigSerializeVersionedRootSignature = nullptr;
	inline static D3D12ProxySignatures::CreateVersionedRootSignatureDeserializer OrigCreateVersionedRootSignatureDeserializer = nullptr;
	inline static D3D12ProxySignatures::EnableExperimentalFeatures OrigEnableExperimentalFeatures = nullptr;
	inline static D3D12ProxySignatures::GetInterface OrigGetInterface = nullptr;
};

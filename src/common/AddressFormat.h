#pragma once

// Zero-allocation module/RVA address formatting helpers (C++17-safe).
// Safe for crash handlers and hot stack-capture paths: uses only fixed stack
// buffers and Win32 module queries, never allocates heap memory.

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>

namespace migoto
{
struct ModuleAddressInfo
{
	HMODULE moduleBase = nullptr;
	uintptr_t rva = 0;
};

inline bool FormatModuleFullPathUtf8(HMODULE module, char *out, size_t capacity) noexcept
{
	if (!out || capacity == 0)
		return false;
	out[0] = '\0';
	if (!module)
		return false;
	wchar_t path[MAX_PATH] = {};
	const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(sizeof(path) / sizeof(path[0])));
	if (length == 0 || length >= static_cast<DWORD>(sizeof(path) / sizeof(path[0])))
		return false;
	const int written = WideCharToMultiByte(
		CP_UTF8, 0, path, -1, out, static_cast<int>(capacity), nullptr, nullptr);
	if (written <= 0) {
		out[0] = '\0';
		return false;
	}
	return true;
}

inline bool FormatModuleBasenameUtf8(HMODULE module, char *out, size_t capacity) noexcept
{
	if (!out || capacity == 0)
		return false;
	out[0] = '\0';
	if (!module)
		return false;
	wchar_t path[MAX_PATH] = {};
	const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(sizeof(path) / sizeof(path[0])));
	if (length == 0 || length >= static_cast<DWORD>(sizeof(path) / sizeof(path[0])))
		return false;
	const wchar_t *basename = path;
	for (const wchar_t *p = path; *p != L'\0'; ++p) {
		if (*p == L'\\' || *p == L'/')
			basename = p + 1;
	}
	const int written = WideCharToMultiByte(
		CP_UTF8, 0, basename, -1, out, static_cast<int>(capacity), nullptr, nullptr);
	if (written <= 0) {
		out[0] = '\0';
		return false;
	}
	return true;
}

inline bool ResolveModuleFullPathAndRva(
	const void *address,
	char *pathOut,
	size_t pathCapacity,
	ModuleAddressInfo *outInfo) noexcept
{
	if (pathOut && pathCapacity > 0)
		pathOut[0] = '\0';
	if (outInfo) {
		outInfo->moduleBase = nullptr;
		outInfo->rva = reinterpret_cast<uintptr_t>(address);
	}
	if (!address)
		return false;

	HMODULE module = nullptr;
	if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(address),
			&module) ||
		!module) {
		return false;
	}

	if (outInfo) {
		outInfo->moduleBase = module;
		outInfo->rva = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module);
	}
	if (!pathOut || pathCapacity == 0)
		return true;
	return FormatModuleFullPathUtf8(module, pathOut, pathCapacity);
}

inline bool ResolveModuleBasenameAndRva(
	const void *address,
	char *nameOut,
	size_t nameCapacity,
	ModuleAddressInfo *outInfo) noexcept
{
	if (nameOut && nameCapacity > 0)
		nameOut[0] = '\0';
	if (outInfo) {
		outInfo->moduleBase = nullptr;
		outInfo->rva = reinterpret_cast<uintptr_t>(address);
	}
	if (!address)
		return false;

	HMODULE module = nullptr;
	if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(address),
			&module) ||
		!module) {
		return false;
	}

	if (outInfo) {
		outInfo->moduleBase = module;
		outInfo->rva = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module);
	}
	if (!nameOut || nameCapacity == 0)
		return true;
	return FormatModuleBasenameUtf8(module, nameOut, nameCapacity);
}

// Formats as "module.dll+0x1234" when resolved, or "0x1234" otherwise.
// Returns true iff module resolution and basename formatting succeeded.
inline bool FormatModuleAddress(const void *address, char *out, size_t capacity) noexcept
{
	if (!out || capacity == 0)
		return false;
	out[0] = '\0';

	ModuleAddressInfo info{};
	char basename[512] = {};
	if (ResolveModuleBasenameAndRva(address, basename, sizeof(basename), &info) && basename[0] != '\0') {
		std::snprintf(out, capacity, "%s+0x%llx", basename, static_cast<unsigned long long>(info.rva));
		return true;
	}

	std::snprintf(out, capacity, "0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address)));
	return false;
}
} // namespace migoto

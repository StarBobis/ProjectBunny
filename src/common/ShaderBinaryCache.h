#pragma once

#include <windows.h>
#include <string>

namespace migoto {

// Compiled HLSL has precedence over assembled bytecode on both backends.
inline constexpr const wchar_t *ShaderBinarySuffixes[]{L"_replace.bin", L".bin"};

enum class ShaderCacheTimestamp { Matched, Stale, Unavailable };

inline ShaderCacheTimestamp CheckShaderCacheTimestamp(HANDLE binary, const wchar_t *binaryPath, FILETIME &sourceTime)
{
	std::wstring textPath(binaryPath);
	textPath.replace(textPath.size() - 3, 3, L"txt");
	const HANDLE source = CreateFileW(textPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (source == INVALID_HANDLE_VALUE)
		return ShaderCacheTimestamp::Unavailable;
	FILETIME textTime{}, binaryTime{};
	const bool known = GetFileTime(source, nullptr, nullptr, &textTime) &&
		GetFileTime(binary, nullptr, nullptr, &binaryTime);
	CloseHandle(source);
	if (!known)
		return ShaderCacheTimestamp::Unavailable;
	// Distributed sources may be older or newer than a locally generated cache.
	if (CompareFileTime(&binaryTime, &textTime))
		return ShaderCacheTimestamp::Stale;
	sourceTime = textTime;
	return ShaderCacheTimestamp::Matched;
}

}

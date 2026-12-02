#pragma once

#include <cstdio>
#include <optional>
#include <string>

namespace migoto {

// DX11 sample, color-write and stencil masks use %x, even without a 0x prefix.
inline std::optional<unsigned> ReadIniHexMask(const std::string &text)
{
	unsigned value;
	int consumed = 0;
	if (sscanf_s(text.c_str(), "%x%n", &value, &consumed) == 1 &&
		static_cast<size_t>(consumed) == text.size())
		return value;
	return std::nullopt;
}

inline std::optional<unsigned> ReadIniHexMask(const std::wstring &text)
{
	// DX11's GetIniString passes each INI code unit through char before scanning.
	std::string bytes;
	bytes.reserve(text.size());
	for (const wchar_t ch : text)
		bytes.push_back(static_cast<char>(ch));
	return ReadIniHexMask(bytes);
}

} // namespace migoto

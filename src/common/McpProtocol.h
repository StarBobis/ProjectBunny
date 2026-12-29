#pragma once

// Shared MCP JSON/UTF-8/hex/tab-protocol helpers for DX11 and DX12 (C++20).
// Keep DX12/Core/DX12JsonUtils.h separate: that header provides zero-alloc
// stack-buffer formatting for TIMING logs, whereas this header targets the
// named-pipe MCP control plane.

#include <Windows.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace migoto::mcp
{
inline std::string Utf8FromWide(std::wstring_view value)
{
	if (value.empty())
		return {};
	const int length = WideCharToMultiByte(
		CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
	if (length <= 0)
		return {};
	std::string result(static_cast<size_t>(length), '\0');
	WideCharToMultiByte(
		CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), length, nullptr, nullptr);
	return result;
}

inline std::wstring WideFromUtf8(std::string_view value)
{
	if (value.empty())
		return {};
	const int length = MultiByteToWideChar(
		CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
	if (length <= 0)
		return {};
	std::wstring result(static_cast<size_t>(length), L'\0');
	MultiByteToWideChar(
		CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), length);
	return result;
}

inline std::string JsonQuote(std::string_view value)
{
	constexpr char kHexDigits[] = "0123456789abcdef";
	std::string out;
	out.reserve(value.size() + 2);
	out.push_back('"');
	for (unsigned char c : value) {
		if (c == '"' || c == '\\') {
			out.push_back('\\');
			out.push_back(static_cast<char>(c));
		} else if (c < 0x20) {
			out += "\\u00";
			out.push_back(kHexDigits[c >> 4]);
			out.push_back(kHexDigits[c & 15]);
		} else {
			out.push_back(static_cast<char>(c));
		}
	}
	out.push_back('"');
	return out;
}

inline std::string JsonQuote(std::wstring_view value)
{
	if (value.empty())
		return "\"\"";
	return JsonQuote(Utf8FromWide(value));
}

inline std::string Hex32(uint32_t value)
{
	char buf[16];
	sprintf_s(buf, "%08x", static_cast<unsigned>(value));
	return buf;
}

inline std::string Hex64(uint64_t value)
{
	char buf[24];
	sprintf_s(buf, "%016llx", static_cast<unsigned long long>(value));
	return buf;
}

inline std::string JsonHex32(uint32_t value)
{
	char buf[16];
	sprintf_s(buf, "\"%08x\"", static_cast<unsigned>(value));
	return buf;
}

inline std::string JsonHex64(uint64_t value)
{
	char buf[24];
	sprintf_s(buf, "\"%016llx\"", static_cast<unsigned long long>(value));
	return buf;
}

inline std::string JsonHex(uint64_t value, bool wide = false)
{
	char buf[24];
	sprintf_s(buf, wide ? "\"%016llx\"" : "\"%08llx\"", static_cast<unsigned long long>(value));
	return buf;
}

inline std::string JsonPointer(const void *value)
{
	char text[32];
	sprintf_s(text, "%p", value);
	return JsonQuote(text);
}

inline bool ParseUInt64(std::string_view field, uint64_t &out, int base = 10) noexcept
{
	if (base == 16 && (field.starts_with("0x") || field.starts_with("0X")))
		field.remove_prefix(2);
	const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), out, base);
	return error == std::errc{} && end == field.data() + field.size();
}

inline std::vector<std::string_view> SplitTabs(std::string_view text)
{
	std::vector<std::string_view> fields;
	while (true) {
		const size_t tab = text.find('\t');
		fields.push_back(text.substr(0, tab));
		if (tab == std::string_view::npos)
			break;
		text.remove_prefix(tab + 1);
	}
	return fields;
}

inline constexpr bool IsUtf8ContinuationByte(unsigned char byte) noexcept
{
	return (byte & 0xc0u) == 0x80u;
}

enum class Utf8SliceStatus
{
	Ok,
	RangeInvalid,
	NotCharBoundary,
};

inline Utf8SliceStatus SliceUtf8Chunk(
	std::string_view text,
	uint64_t offset,
	uint64_t requestedLength,
	size_t maxChunkBytes,
	std::string_view &chunkOut,
	size_t minChunkBytes = 4) noexcept
{
	chunkOut = {};
	const size_t size = text.size();
	if (offset > size || requestedLength < minChunkBytes || requestedLength > maxChunkBytes)
		return Utf8SliceStatus::RangeInvalid;
	const size_t begin = static_cast<size_t>(offset);
	if (begin < size && IsUtf8ContinuationByte(static_cast<unsigned char>(text[begin])))
		return Utf8SliceStatus::NotCharBoundary;
	size_t end = begin + static_cast<size_t>((std::min<uint64_t>)(requestedLength, size - begin));
	while (end > begin && end < size && IsUtf8ContinuationByte(static_cast<unsigned char>(text[end])))
		--end;
	chunkOut = text.substr(begin, end - begin);
	return Utf8SliceStatus::Ok;
}
} // namespace migoto::mcp

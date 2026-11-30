#pragma once

#include "DxgiFormatSize.h"
#include <cmath>
#include <cstring>
#include <cwctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace migoto {

struct InputLayoutElementOverride {
	struct Match {
		std::string semantic_name;
		std::uint32_t semantic_index = UINT32_MAX;
		std::uint32_t input_slot = UINT32_MAX;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t format_byte_size = UINT32_MAX;
		std::uint32_t aligned_byte_offset = UINT32_MAX;
	} match;
	struct Replace {
		std::string semantic_name;
		std::uint32_t semantic_index = UINT32_MAX;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t aligned_byte_offset = UINT32_MAX;
	} replace;
};

inline bool SetInputLayoutSemantic(std::wstring_view name, std::string& semantic)
{
	if (name.empty() || name.size() > 256)
		return false;
	std::string normalized;
	normalized.reserve(name.size());
	for (wchar_t ch : name) {
		const auto c = std::towupper(ch);
		if (!(c >= L'A' && c <= L'Z') && !(c >= L'0' && c <= L'9') && c != L'_')
			return false;
		normalized.push_back(static_cast<char>(c));
	}
	semantic = std::move(normalized);
	return true;
}

inline bool IsInputLayoutIndex(double value)
{
	return std::isfinite(value) && value >= 0 && value < UINT32_MAX && std::floor(value) == value;
}

enum class InputLayoutResult { Unchanged, Matched, InvalidOffset };

template <typename Element>
inline bool MatchesInputLayoutOverride(const Element& element,
	const InputLayoutElementOverride::Match& match)
{
	return (match.semantic_name.empty() || (element.SemanticName &&
		!_stricmp(match.semantic_name.c_str(), element.SemanticName))) &&
		(match.semantic_index == UINT32_MAX || match.semantic_index == element.SemanticIndex) &&
		(match.input_slot == UINT32_MAX || match.input_slot == element.InputSlot) &&
		(match.format == DXGI_FORMAT_UNKNOWN || match.format == element.Format) &&
		(match.format_byte_size == UINT32_MAX || match.format_byte_size == DxgiFormatSize(element.Format)) &&
		(match.aligned_byte_offset == UINT32_MAX || match.aligned_byte_offset == element.AlignedByteOffset);
}

template <typename Element>
inline bool RealignInputLayoutOffsets(std::vector<Element>& elements,
	size_t modified_index, std::uint32_t original_offset, DXGI_FORMAT original_format, int64_t size_delta)
{
	const std::uint32_t input_slot = elements[modified_index].InputSlot;
	const uint64_t boundary = uint64_t(original_offset) + DxgiFormatSize(original_format);
	for (size_t i = 0; i < elements.size(); ++i) {
		auto& element = elements[i];
		if (i == modified_index || element.InputSlot != input_slot ||
			element.AlignedByteOffset == UINT32_MAX || element.AlignedByteOffset < boundary)
			continue;
		const int64_t offset = int64_t(element.AlignedByteOffset) + size_delta;
		if (offset < 0 || offset >= UINT32_MAX)
			return false;
		element.AlignedByteOffset = static_cast<std::uint32_t>(offset);
	}
	return true;
}

// Work on a copy. An invalid adjustment rejects the whole batch.
template <typename Element>
inline InputLayoutResult ApplyInputLayoutOverrides(std::vector<Element>& elements,
	const std::vector<InputLayoutElementOverride>& overrides)
{
	bool modified = false;
	for (size_t i = 0; i < elements.size(); ++i) {
		auto& element = elements[i];
		const DXGI_FORMAT original_format = element.Format;
		const std::uint32_t original_offset = element.AlignedByteOffset;
		for (const auto& item : overrides) {
			if (!MatchesInputLayoutOverride(element, item.match))
				continue;
			const auto& replacement = item.replace;
			if (!replacement.semantic_name.empty())
				element.SemanticName = replacement.semantic_name.c_str();
			if (replacement.semantic_index != UINT32_MAX)
				element.SemanticIndex = replacement.semantic_index;
			if (replacement.format != DXGI_FORMAT_UNKNOWN)
				element.Format = replacement.format;
			if (replacement.aligned_byte_offset != UINT32_MAX)
				element.AlignedByteOffset = replacement.aligned_byte_offset;
			modified = true;
		}
		if (element.Format != original_format && original_offset != UINT32_MAX) {
			const int64_t delta = int64_t(DxgiFormatSize(element.Format)) - DxgiFormatSize(original_format);
			if (!RealignInputLayoutOffsets(elements, i, original_offset, original_format, delta))
				return InputLayoutResult::InvalidOffset;
		}
	}
	return modified ? InputLayoutResult::Matched : InputLayoutResult::Unchanged;
}

} // namespace migoto

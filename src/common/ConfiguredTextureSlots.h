#pragma once

#include <algorithm>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace migoto {

inline constexpr int DefaultIniParamsRegister = 120;
inline constexpr unsigned ShaderResourceSlotCount = 128;

// DX11 retains negative values as disabled and warns when an upper bound is exceeded.
constexpr int IniParamsBindingRegister(int configured)
{
	return configured < static_cast<int>(ShaderResourceSlotCount) ? configured : -1;
}

enum class TextureSlotKind { IndexBuffer, VertexBuffer, PixelSrv, VertexSrv, ComputeSrv };

struct ConfiguredTextureSlot {
	TextureSlotKind kind;
	unsigned slot;
};

inline bool ParseTextureSlotIndex(std::wstring_view digits, unsigned limit, unsigned &value)
{
	if (digits.empty())
		return false;
	value = 0;
	for (const wchar_t c : digits) {
		if (c < L'0' || c > L'9')
			return false;
		value = value * 10 + static_cast<unsigned>(c - L'0');
		if (value >= limit)
			return false;
	}
	return true;
}

inline bool ParseTextureSlotToken(std::wstring token, std::vector<ConfiguredTextureSlot> &slots)
{
	std::transform(token.begin(), token.end(), token.begin(), towlower);
	TextureSlotKind kind;
	unsigned first = 0, last = 0;
	if (token == L"ib") {
		kind = TextureSlotKind::IndexBuffer;
	} else {
		std::wstring_view index(token);
		unsigned limit = ShaderResourceSlotCount;
		if (index.substr(0, 2) == L"vb") {
			kind = TextureSlotKind::VertexBuffer;
			index.remove_prefix(2);
			limit = 32;
		} else {
			const auto prefix = index.substr(0, 4);
			if (prefix == L"ps-t") kind = TextureSlotKind::PixelSrv;
			else if (prefix == L"vs-t") kind = TextureSlotKind::VertexSrv;
			else if (prefix == L"cs-t") kind = TextureSlotKind::ComputeSrv;
			else return false;
			index.remove_prefix(4);
		}
		if (!index.empty() && index.front() == L'[') {
			if (index.back() != L']')
				return false;
			index = index.substr(1, index.size() - 2);
			const auto colon = index.find(L':');
			if (colon == index.npos || !ParseTextureSlotIndex(index.substr(0, colon), limit, first) ||
			    !ParseTextureSlotIndex(index.substr(colon + 1), limit, last) || first > last)
				return false;
		} else {
			if (!ParseTextureSlotIndex(index, limit, first))
				return false;
			last = first;
		}
	}
	for (unsigned slot = first; slot <= last; ++slot) {
		if (std::none_of(slots.begin(), slots.end(), [&](const ConfiguredTextureSlot &existing) {
				return existing.kind == kind && existing.slot == slot;
			}))
			slots.push_back({kind, slot});
	}
	return true;
}

// DX11 rejects the whole setting when any whitespace-separated token is invalid.
inline bool ParseConfiguredTextureSlots(std::wstring_view value, std::vector<ConfiguredTextureSlot> &slots,
	std::wstring &invalidToken)
{
	slots.clear();
	for (size_t pos = 0; pos < value.size();) {
		while (pos < value.size() && iswspace(value[pos]))
			++pos;
		const size_t start = pos;
		while (pos < value.size() && !iswspace(value[pos]))
			++pos;
		if (pos == start)
			break;
		std::wstring token(value.substr(start, pos - start));
		if (!ParseTextureSlotToken(token, slots)) {
			slots.clear();
			invalidToken = token;
			return false;
		}
	}
	return true;
}

} // namespace migoto

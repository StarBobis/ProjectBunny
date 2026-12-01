#pragma once

#include "EnumOptionPrefix.h"
#include <climits>
#include <sstream>
#include <string>

namespace migoto {

enum class MaskedFlagsResult { Parsed, Invalid, Duplicate };

// A signed name selects individual bits. A list of bare names or a hexadecimal
// value without a mask compares the complete creation field.
template<class T>
MaskedFlagsResult ParseMaskedFlags(const std::wstring &setting, unsigned &value, unsigned &mask,
	EnumName_t<const wchar_t *, T> *names, std::wstring &token)
{
	if (setting.empty() || setting == L"0") {
		value = 0;
		mask = UINT_MAX;
		return MaskedFlagsResult::Parsed;
	}

	int valueEnd = -1, maskEnd = -1;
	const int count = swscanf_s(setting.c_str(), L"0x%x%n / 0x%x%n", &value, &valueEnd, &mask, &maskEnd);
	if (count == 1 && valueEnd == setting.size()) {
		mask = UINT_MAX;
		return MaskedFlagsResult::Parsed;
	}
	if (count == 2 && maskEnd == setting.size())
		return MaskedFlagsResult::Parsed;

	std::wistringstream tokens(setting);
	value = mask = 0;
	bool partial = false;
	while (std::getline(tokens, token, L' ')) {
		const bool clear = token[0] == L'-';
		if (clear || token[0] == L'+') {
			partial = true;
			token.erase(0, 1);
		}
		const unsigned flag = static_cast<unsigned>(lookup_enum_val(names, token.c_str(), T{}));
		if (!flag)
			return MaskedFlagsResult::Invalid;
		if ((mask & flag) == flag)
			return MaskedFlagsResult::Duplicate;
		mask |= flag;
		if (!clear)
			value |= flag;
	}
	if (!partial)
		mask = UINT_MAX;
	return MaskedFlagsResult::Parsed;
}

} // namespace migoto

#pragma once

#include <cstring>
#include <cwchar>
#include <string>

namespace migoto {

// Keep both representations until the target view format is known. Hex values
// specify the exact bits, including integers that a float cannot represent.
inline bool ReadClearValue(const std::wstring &token, float &floating, unsigned &integer, bool &useInteger)
{
	int length = 0;
	if (token.size() > 2 && token[0] == L'0' && (token[1] == L'x' || token[1] == L'X') &&
		swscanf_s(token.c_str() + 2, L"%x%n", &integer, &length) == 1 && static_cast<size_t>(length) + 2 == token.size()) {
		static_assert(sizeof(floating) == sizeof(integer));
		std::memcpy(&floating, &integer, sizeof(floating));
		useInteger = true;
		return true;
	}
	float value;
	if (swscanf_s(token.c_str(), L"%f%n", &value, &length) != 1 || static_cast<size_t>(length) != token.size())
		return false;
	floating = value;
	integer = static_cast<unsigned>(value);
	return true;
}

inline void FinishClearValues(unsigned count, float (&floating)[4], unsigned (&integer)[4])
{
	for (unsigned i = count ? count : 1; i < 4; ++i) {
		floating[i] = floating[i - 1];
		integer[i] = integer[i - 1];
	}
}

struct UavClearValues {
	float floating[4]{};
	unsigned integer[4]{};
	bool useInteger = false;
};

} // namespace migoto

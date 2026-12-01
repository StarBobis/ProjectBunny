#pragma once

#include <cstdint>
#include <cwchar>

namespace migoto {

enum class FuzzyMatchOp {
	ALWAYS,
	EQUAL,
	LESS,
	LESS_EQUAL,
	GREATER,
	GREATER_EQUAL,
	NOT_EQUAL,
};

enum class FuzzyMatchOperandType {
	VALUE,
	WIDTH,      // Width, Height & Depth useful for checking
	HEIGHT,     // for square/cube/rectangular textures.
	DEPTH,
	ARRAY,      // Probably not useful, but similar to depth
	RES_WIDTH,  // Useful for detecting full screen buffers
	RES_HEIGHT, // including arbitrary multiples of the resolution
};

// DX11 and DX12 use identical unsigned arithmetic for resource and draw selectors.
class FuzzyNumericMatch {
public:
	FuzzyMatchOp op = FuzzyMatchOp::ALWAYS;
	FuzzyMatchOperandType rhs_type1 = FuzzyMatchOperandType::VALUE;
	FuzzyMatchOperandType rhs_type2 = FuzzyMatchOperandType::VALUE;
	unsigned val = 0, mask = UINT32_MAX, numerator = 1, denominator = 1;

	bool uses_resolution() const noexcept {
		const auto resolution = [](FuzzyMatchOperandType type) {
			return type == FuzzyMatchOperandType::RES_WIDTH || type == FuzzyMatchOperandType::RES_HEIGHT;
		};
		return resolution(rhs_type1) || resolution(rhs_type2);
	}

	template <typename UInt>
	bool matches_common(UInt lhs, unsigned effective) const
	{
		if (!denominator)
			return false;
		effective = effective * numerator / denominator;
		switch (op) {
		case FuzzyMatchOp::EQUAL:
			// Numeric selectors have no mask. A DX12 allocation can exceed the
			// 32-bit expression range even when its low bits equal the operand.
			if constexpr (sizeof(UInt) > sizeof(mask)) {
				if (mask == UINT32_MAX)
					return lhs == effective;
			}
			return (lhs & mask) == effective;
		case FuzzyMatchOp::LESS: return lhs < effective;
		case FuzzyMatchOp::LESS_EQUAL: return lhs <= effective;
		case FuzzyMatchOp::GREATER: return lhs > effective;
		case FuzzyMatchOp::GREATER_EQUAL: return lhs >= effective;
		case FuzzyMatchOp::NOT_EQUAL: return lhs != effective;
		default: return false;
		}
	}
};

inline bool parse_fuzzy_field_name(const wchar_t **ptr, FuzzyMatchOperandType *field_type)
{
	bool ret;

	// whitespace
	for (; **ptr == L' '; ++*ptr);

	if (!wcsncmp(*ptr, L"width", 5)) {
		*field_type = FuzzyMatchOperandType::WIDTH;
		*ptr += 5;
	} else if (!wcsncmp(*ptr, L"height", 6)) {
		*field_type = FuzzyMatchOperandType::HEIGHT;
		*ptr += 6;
	} else if (!wcsncmp(*ptr, L"depth", 5)) {
		*field_type = FuzzyMatchOperandType::DEPTH;
		*ptr += 5;
	} else if (!wcsncmp(*ptr, L"array", 5)) {
		*field_type = FuzzyMatchOperandType::ARRAY;
		*ptr += 5;
	} else if (!wcsncmp(*ptr, L"res_width", 9)) {
		*field_type = FuzzyMatchOperandType::RES_WIDTH;
		*ptr += 9;
	} else if (!wcsncmp(*ptr, L"res_height", 10)) {
		*field_type = FuzzyMatchOperandType::RES_HEIGHT;
		*ptr += 10;
	}

	// Check field name terminated by whitespace
	ret = (**ptr == L'\0' || **ptr == L' ');

	// whitespace
	for (; **ptr == L' '; ++*ptr);

	return ret;
}

enum class FuzzyParseResult { Valid, Invalid, ZeroDivisor };

inline FuzzyParseResult ParseFuzzyNumericMatch(const wchar_t *setting, FuzzyNumericMatch *matcher, const wchar_t *&error)
{
	const wchar_t *ptr = setting;
	const auto invalid = [&]() {
		error = ptr;
		return FuzzyParseResult::Invalid;
	};
	int ret, len;

	// For now we're just supporting fairly simple expressions in the form:
	//
	//   [ operator ] ( value | ( field_name [ * multiplier ] [ / divider ] ) )
	//
	//     operator   =   "=" | "!" | "<" | ">" | "<=" | ">="
	//     field_name =   "width" | "height" | "depth" | "array" | "res_width" | "res_height"
	//     value, multiplier and divider are integers.
	//
	// That should be enough to match most things we need, including aspect
	// ratios, downsampled resources, etc. We can add a full expression
	// parser later if we really want.

	// operator. Make sure to check <= before < because of overlapping prefix:
	if (!wcsncmp(ptr, L"<=", 2)) {
		matcher->op = FuzzyMatchOp::LESS_EQUAL;
		ptr += 2;
	} else if (!wcsncmp(ptr, L">=", 2)) {
		matcher->op = FuzzyMatchOp::GREATER_EQUAL;
		ptr += 2;
	} else if (!wcsncmp(ptr, L"=", 1)) {
		matcher->op = FuzzyMatchOp::EQUAL;
		ptr++;
	} else if (!wcsncmp(ptr, L"!", 1)) {
		matcher->op = FuzzyMatchOp::NOT_EQUAL;
		ptr++;
	} else if (!wcsncmp(ptr, L"<", 1)) {
		matcher->op = FuzzyMatchOp::LESS;
		ptr++;
	} else if (!wcsncmp(ptr, L">", 1)) {
		matcher->op = FuzzyMatchOp::GREATER;
		ptr++;
	} else {
		matcher->op = FuzzyMatchOp::EQUAL;
	}

	// whitespace
	for (; *ptr == L' '; ptr++);

	// Try parsing remaining string as integer. Has to reach end of string.
	ret = swscanf_s(ptr, L"%u%n", &matcher->val, &len);
	if (ret != 0 && ret != EOF && len == wcslen(ptr))
		return FuzzyParseResult::Valid;

	// field_name
	if (!parse_fuzzy_field_name(&ptr, &matcher->rhs_type1))
		return invalid();

	// numerator
	if (*ptr == L'*') {
		ret = swscanf_s(++ptr, L"%u%n", &matcher->numerator, &len);
		if (ret != 0 && ret != EOF) {
			ptr += len;
		} else {
			// No numerator (yet?). Check for 2nd named field? In
			// RE7: 'match_byte_width = res_width * res_height'
			if (!parse_fuzzy_field_name(&ptr, &matcher->rhs_type2))
				return invalid();

			// numerator?
			if (*ptr == L'*') {
				ret = swscanf_s(++ptr, L"%u%n", &matcher->numerator, &len);
				if (ret == 0 || ret == EOF)
					return invalid();
				ptr += len;
			}
		}
	}

	// whitespace
	for (; *ptr == L' '; ptr++);

	// denominator
	if (*ptr == L'/') {
		ret = swscanf_s(++ptr, L"%u%n", &matcher->denominator, &len);
		if (ret == 0 || ret == EOF)
			return invalid();
		if (matcher->denominator == 0) {
			matcher->denominator = 1;
			error = ptr;
			return FuzzyParseResult::ZeroDivisor;
		}
		ptr += len;
	}

	if (*ptr)
		return invalid();
	return FuzzyParseResult::Valid;
}

} // namespace migoto

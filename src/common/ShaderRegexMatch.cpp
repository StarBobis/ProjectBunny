#include "ShaderRegexMatch.h"
#ifndef PCRE2_CODE_UNIT_WIDTH
#define PCRE2_CODE_UNIT_WIDTH 8
#endif
#ifndef PCRE2_STATIC
#define PCRE2_STATIC
#endif
#include <pcre2.h>

namespace migoto {
std::string NarrowShaderRegexText(std::wstring_view line)
{
	std::string result;
	result.reserve(line.size());
	for (wchar_t ch : line)
		result.push_back(static_cast<char>(ch));
	return result;
}

ShaderRegexCode *CompileShaderRegex(std::string_view pattern, int &error, size_t &offset)
{
	// DX11 mods rely on case-insensitive instructions and per-line anchors.
	auto *code = pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()), pattern.size(),
		PCRE2_CASELESS | PCRE2_MULTILINE, &error, &offset, nullptr);
	if (code)
		pcre2_jit_compile(code, 0);
	return code;
}

void FreeShaderRegex(ShaderRegexCode *code)
{
	pcre2_code_free(code);
}

bool ShaderRegexHasNamedGroup(const ShaderRegexCode *code, const char *name)
{
	const int number = pcre2_substring_number_from_name(code, reinterpret_cast<PCRE2_SPTR>(name));
	return number > 0 || number == PCRE2_ERROR_NOUNIQUESUBSTRING;
}

int MatchShaderRegex(const ShaderRegexCode *code, std::string_view assembly)
{
	auto *data = pcre2_match_data_create_from_pattern(code, nullptr);
	if (!data)
		return PCRE2_ERROR_NOMEMORY;
	const int result = pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(assembly.data()),
		assembly.size(), 0, 0, data, nullptr);
	pcre2_match_data_free(data);
	return result;
}
}

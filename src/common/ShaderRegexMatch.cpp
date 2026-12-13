#include "ShaderRegexMatch.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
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

int ReplaceShaderRegex(const ShaderRegexCode *code, std::string &assembly, const std::string &replacement)
{
	std::string output(assembly.size() + replacement.size() + 1024, '\0');
	PCRE2_SIZE size = output.size();
	const auto substitute = [&](uint32_t options) {
		return pcre2_substitute(code, reinterpret_cast<PCRE2_SPTR>(assembly.data()), assembly.size(), 0,
			PCRE2_SUBSTITUTE_EXTENDED | options, nullptr, nullptr,
			reinterpret_cast<PCRE2_SPTR>(replacement.data()), replacement.size(),
			reinterpret_cast<PCRE2_UCHAR *>(output.data()), &size);
	};
	int rc = substitute(PCRE2_SUBSTITUTE_OVERFLOW_LENGTH);
	if (rc == PCRE2_ERROR_NOMEMORY && size != PCRE2_UNSET && size > output.size()) {
		output.resize(size);
		rc = substitute(0);
	}
	if (rc > 0)
		assembly.assign(output.c_str()); // DX11 assembly is NUL-terminated text.
	return rc;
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

static std::string WideToUtf8Glob(std::wstring_view text)
{
	if (text.empty())
		return {};
	const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
		nullptr, 0, nullptr, nullptr);
	if (needed <= 0)
		return {};
	std::string utf8(static_cast<size_t>(needed), '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
		&utf8[0], needed, nullptr, nullptr);
	return utf8;
}

ShaderRegexCode *CompileGlobPattern(std::wstring_view globPattern)
{
	const std::string utf8 = WideToUtf8Glob(globPattern);
	if (utf8.empty())
		return nullptr;
	PCRE2_UCHAR *converted = nullptr;
	PCRE2_SIZE convertedLength = 0;
	if (pcre2_pattern_convert(reinterpret_cast<PCRE2_SPTR>(utf8.data()), utf8.size(),
		PCRE2_CONVERT_GLOB | PCRE2_CONVERT_UTF, &converted, &convertedLength, nullptr) != 0 || !converted) {
		return nullptr;
	}
	int error = 0;
	PCRE2_SIZE offset = 0;
	ShaderRegexCode *code = pcre2_compile(converted, convertedLength,
		PCRE2_CASELESS | PCRE2_UTF, &error, &offset, nullptr);
	pcre2_converted_pattern_free(converted);
	return code;
}

bool MatchCompiledGlob(const ShaderRegexCode *code, std::wstring_view text)
{
	if (!code)
		return false;
	const std::string utf8 = WideToUtf8Glob(text);
	return MatchShaderRegex(code, utf8) >= 0;
}
}

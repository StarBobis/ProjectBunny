#pragma once

#include <cstddef>
#include <string>
#include <string_view>

struct pcre2_real_code_8;

namespace migoto {
using ShaderRegexCode = pcre2_real_code_8;
std::string NarrowShaderRegexText(std::wstring_view line);
ShaderRegexCode *CompileShaderRegex(std::string_view pattern, int &error, size_t &offset);
void FreeShaderRegex(ShaderRegexCode *code);
bool ShaderRegexHasNamedGroup(const ShaderRegexCode *code, const char *name);
// Returns one on substitution, zero on no match, or a PCRE2 error. Only success edits assembly.
int ReplaceShaderRegex(const ShaderRegexCode *code, std::string &assembly, const std::string &replacement);
int MatchShaderRegex(const ShaderRegexCode *code, std::string_view assembly);
// Compiles a case-insensitive glob pattern (e.g. [Include] exclude_recursive) into a PCRE2 pattern.
ShaderRegexCode *CompileGlobPattern(std::wstring_view globPattern);
bool MatchCompiledGlob(const ShaderRegexCode *code, std::wstring_view text);
}

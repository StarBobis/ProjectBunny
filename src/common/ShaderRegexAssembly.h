#pragma once

#include "ShaderRegexMatch.h"
#include <set>
#include <vector>

namespace migoto {
using ShaderRegexAssemblyLog = void (*)(const char *, ...);
constexpr unsigned ShaderRegexTempLimit = 4096;

std::set<std::string> ParseShaderRegexTemps(const std::string &setting);
size_t FindShaderDeclarationEnd(std::string_view assembly);
bool ReadShaderRegexTempCount(std::string_view assembly, unsigned &count, ShaderRegexAssemblyLog log);
int ReplaceShaderRegexWithTemps(const ShaderRegexCode *code, std::string &assembly, const std::string &replacement,
	const std::set<std::string> &temps, unsigned count, ShaderRegexAssemblyLog log);
bool FinishShaderRegexGroup(std::string &assembly, unsigned originalCount, size_t tempCount,
	const std::vector<std::string> &declarations, bool replaced, ShaderRegexAssemblyLog log);
}

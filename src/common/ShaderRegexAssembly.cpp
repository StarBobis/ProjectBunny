#include "ShaderRegexAssembly.h"

#include <charconv>
#include <sstream>
#include <utility>

namespace migoto {
std::set<std::string> ParseShaderRegexTemps(const std::string &setting)
{
	std::istringstream input(setting);
	std::set<std::string> names;
	for (std::string name; std::getline(input, name, ' ');)
		names.insert(std::move(name));
	return names;
}

size_t FindShaderDeclarationEnd(std::string_view assembly)
{
	size_t anchor = std::string::npos;
	bool level9_header = false;
	char level9_stage = 0;
	for (size_t pos = 0; pos < assembly.size();) {
		const size_t line_end = assembly.find('\n', pos);
		const size_t end = line_end == std::string::npos ? assembly.size() : line_end;
		std::string_view line(assembly.data() + pos, end - pos);
		const size_t raw_first = line.find_first_not_of(" \t\r");
		if (anchor == std::string::npos && raw_first != std::string_view::npos) {
			auto comment = line.substr(raw_first);
			comment = comment.substr(0, comment.find_last_not_of(" \t\r") + 1);
			if (comment == "// Level9 shader bytecode:") level9_header = true;
		}
		line = line.substr(0, line.find("//"));
		const size_t first = line.find_first_not_of(" \t\r");
		if (first != std::string_view::npos) {
			line.remove_prefix(first);
			line = line.substr(0, line.find_last_not_of(" \t\r") + 1);
			if (anchor == std::string::npos) {
				const bool compatibility_model = line == "vs_2_0" || line == "vs_2_x" ||
					line == "ps_2_0" || line == "ps_2_x";
				if (level9_header && first != 0 && (level9_stage || compatibility_model)) {
					// Like the assembler, ignore the indented Level9 bytecode
					// until its unindented DXBC model, never treating it as dcl_.
					if (!level9_stage) level9_stage = line[0];
				} else {
					const bool model = line.size() == 6 &&
						std::string_view("pvghdc").find(line[0]) != std::string_view::npos &&
						line[1] == 's' && line[2] == '_' && line[4] == '_' &&
						line[3] >= '4' && line[3] <= '5' && line[5] >= '0' && line[5] <= '9';
					if (!model || line_end == std::string::npos || (level9_stage && line[0] != level9_stage))
						break;
					anchor = line_end;
				}
			} else if (line.substr(0, 4) == "dcl_") {
				if (line_end == std::string::npos) {
					anchor = std::string::npos;
					break;
				}
				// Keep the last declaration, including later hull-shader phases.
				anchor = line_end;
			}
		}
		if (line_end == std::string::npos)
			break;
		pos = line_end + 1;
	}

	return anchor;
}

namespace {
constexpr std::string_view tempDeclaration = "\ndcl_temps ";

bool UpdateTempCount(std::string &assembly, size_t count, ShaderRegexAssemblyLog log)
{
	if (count > ShaderRegexTempLimit) {
		log("WARNING: ShaderRegex temporary-register count exceeds the shader limit\n");
		return false;
	}
	const auto pos = assembly.find(tempDeclaration);
	if (pos != std::string::npos) {
		const auto first = pos + tempDeclaration.size();
		log("Updating dcl_temps %zu\n", count);
		assembly.replace(first, assembly.find('\n', first) - first, std::to_string(count));
		return true;
	}
	const auto anchor = FindShaderDeclarationEnd(assembly);
	if (anchor == std::string::npos) {
		log("WARNING: Unable to locate end of shader declarations!\n");
		return false;
	}
	log("Inserting dcl_temps %zu\n", count);
	assembly.insert(anchor, "\ndcl_temps " + std::to_string(count));
	return true;
}

void ReplaceTempName(std::string &replacement, const std::string &name, const std::string &reg)
{
	for (size_t pos = replacement.find(name); pos != std::string::npos; pos = replacement.find(name, pos + 1)) {
		if (pos && (replacement[pos - 1] == '$' || replacement[pos - 1] == '\\'))
			continue;
		replacement.replace(pos, name.size(), reg);
	}
}
}

bool ReadShaderRegexTempCount(std::string_view assembly, unsigned &count, ShaderRegexAssemblyLog log)
{
	count = 0;
	const auto pos = assembly.find(tempDeclaration);
	if (pos == std::string_view::npos)
		return true;
	const auto first = pos + tempDeclaration.size();
	const auto line = assembly.substr(first, assembly.find('\n', first) - first);
	const auto begin = line.find_first_not_of(" \t\r");
	if (begin != std::string_view::npos) {
		const auto end = line.data() + line.find_last_not_of(" \t\r") + 1;
		const auto parsed = std::from_chars(line.data() + begin, end, count);
		if (parsed.ec == std::errc() && parsed.ptr == end && count <= ShaderRegexTempLimit) {
			log("Found dcl_temps %u\n", count);
			return true;
		}
	}
	log("WARNING: Invalid dcl_temps count\n");
	return false;
}

int ReplaceShaderRegexWithTemps(const ShaderRegexCode *code, std::string &assembly, const std::string &replacement,
	const std::set<std::string> &temps, unsigned count, ShaderRegexAssemblyLog log)
{
	if (temps.empty())
		return ReplaceShaderRegex(code, assembly, replacement);
	if (count > ShaderRegexTempLimit || temps.size() > ShaderRegexTempLimit - count) {
		log("WARNING: ShaderRegex temporary-register allocation exceeds the shader limit\n");
		return 0;
	}
	auto expanded = replacement;
	for (const auto &name : temps) {
		const auto reg = "r" + std::to_string(count++);
		ReplaceTempName(expanded, "$" + name, reg);
		ReplaceTempName(expanded, "${" + name + "}", reg);
	}
	return ReplaceShaderRegex(code, assembly, expanded);
}

bool FinishShaderRegexGroup(std::string &assembly, unsigned originalCount, size_t tempCount,
	const std::vector<std::string> &declarations, bool replaced, ShaderRegexAssemblyLog log)
{
	if (replaced && tempCount)
		replaced = UpdateTempCount(assembly, originalCount + tempCount, log);
	if (declarations.empty())
		return replaced;
	auto anchor = FindShaderDeclarationEnd(assembly);
	if (anchor == std::string::npos) {
		log("WARNING: Unable to locate end of shader declarations!\n");
		return replaced;
	}
	for (const auto &declaration : declarations) {
		const auto line = "\n" + declaration;
		if (assembly.find(line + "\n") == std::string::npos) {
			assembly.insert(anchor, line);
			anchor += line.size();
			replaced = true;
		}
	}
	return replaced;
}
}

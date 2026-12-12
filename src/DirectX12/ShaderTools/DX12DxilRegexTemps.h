#pragma once

#include "ShaderRegexMatch.h"
#include <charconv>
#include <map>
#include <set>
#include <unordered_set>
#include <vector>

namespace dx12_dxil_regex {

struct TempReference {
	size_t start;
	size_t end;
	size_t slot;
};

inline std::vector<TempReference> FindTempReferences(std::string_view replacement, const std::set<std::string> &temps)
{
	std::map<std::string_view, size_t> slots;
	for (const auto &temp : temps)
		slots.emplace(temp, slots.size());
	std::vector<TempReference> references;
	bool quoted = false;
	for (size_t i = 0; i < replacement.size();) {
		const char ch = replacement[i++];
		if (quoted) {
			if (ch == '\\' && replacement.substr(i, 1) == "E") {
				quoted = false;
				++i;
			}
			continue;
		}
		if (ch == '\\' && i < replacement.size()) {
			quoted = replacement[i++] == 'Q'; // PCRE2 extended substitution literal
			continue;
		}
		if (ch != '$' || i == replacement.size())
			continue;
		if (replacement[i] == '$') {
			++i;
			continue;
		}
		const size_t start = i - 1;
		const bool braced = replacement[i] == '{';
		const auto nameStart = i + braced;
		auto end = braced ? replacement.find('}', nameStart) :
			replacement.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_", nameStart);
		if (end == replacement.npos)
			end = replacement.size();
		if (end == nameStart || (braced && end == replacement.size()))
			continue;
		const auto found = slots.find(replacement.substr(nameStart, end - nameStart));
		if (found != slots.end()) {
			i = end + braced;
			references.push_back({start, i, found->second});
		}
	}
	return references;
}

inline std::string ExpandTemps(std::string_view replacement, const std::vector<TempReference> &references,
	std::string_view prefix)
{
	std::string expanded;
	size_t begin = 0;
	for (const auto &ref : references) {
		expanded.append(replacement.substr(begin, ref.start - begin));
		expanded.append(prefix).append(std::to_string(ref.slot));
		begin = ref.end;
	}
	return expanded.append(replacement.substr(begin));
}

inline std::string FreshTempPrefix(std::string_view listing)
{
	// LLVM quoted identifiers may hex-escape any byte. Include bare block labels,
	// arguments and earlier regex edits, conservatively reserving names in all functions.
	std::string decoded;
	if (listing.find('\\') != listing.npos) {
		decoded.reserve(listing.size());
		for (size_t i = 0; i < listing.size(); ++i) {
			if (listing[i] == '\\' && listing.size() - i >= 3) {
				unsigned byte = 0;
				const auto *end = listing.data() + i + 3;
				if (std::from_chars(end - 2, end, byte, 16).ptr == end) {
					decoded.push_back(static_cast<char>(byte));
					i += 2;
					continue;
				}
			}
			decoded.push_back(listing[i]);
		}
		listing = decoded;
	}
	std::unordered_set<size_t> occupied;
	for (auto pos = listing.find("_."); pos != listing.npos; pos = listing.find("_.", pos + 2)) {
		const auto *end = listing.data() + listing.size();
		size_t value = 0;
		const auto parsed = std::from_chars(listing.data() + pos + 2, end, value);
		if (parsed.ec == std::errc{} && parsed.ptr != end && *parsed.ptr == '.')
			occupied.insert(value);
	}
	size_t group = 0;
	while (occupied.contains(group))
		++group;
	return "%_." + std::to_string(group) + ".";
}

inline int ReplaceWithTemps(const migoto::ShaderRegexCode *pattern, std::string &listing,
	const std::string &replacement, const std::set<std::string> &temps)
{
	const auto references = FindTempReferences(replacement, temps);
	if (references.empty())
		return migoto::ReplaceShaderRegex(pattern, listing, replacement);
	// Materialize captures and PCRE2 escapes before choosing names. The numbered
	// placeholders in this probe are never assembled or published to another rule.
	auto probe = listing;
	const int rc = migoto::ReplaceShaderRegex(pattern, probe, ExpandTemps(replacement, references, "%"));
	if (rc <= 0)
		return rc;
	return migoto::ReplaceShaderRegex(pattern, listing, ExpandTemps(replacement, references, FreshTempPrefix(probe)));
}

}

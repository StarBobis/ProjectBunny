#pragma once

#include "../Core/CommandState/DX12AnalysisOptions.h"
#include "IniInputScope.h"

#include "Core/DX12Diagnostics.h"
#include "MigotoIniCommandListUtils.hpp"
#include "IniShaderStage.h"
#include "MigotoCommandVmUtils.hpp"
#include "ShaderRegexExclusions.h"
#include "ShaderRegexAssembly.h"
#include <optional>
#include "IniDrawArguments.h"
#include "IniPresetTrigger.h"
#include "IniClearValues.h"
#include "IniRingPool.h"
#include "IniSpatialPool.h"
#include "DX12CommandListProxyStore.h"
#include "DX12TextureFifo.h"
#include "InputLayoutOverride.h"
#include "FuzzyNumericMatch.h"
#include "IniMaskedFlags.h"
#include "IniGraphicsConstants.h"
#include "DxgiFormatNames.h"
#include <cerrno>
#include <climits>

#include <algorithm>
#include <bit>
#include <cwctype>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

// Configuration data models and parsers shared by the DX12 runtime.
// This file is intentionally independent of the hook implementations.

struct DX12TextureView;

namespace Bunny {




struct PresetCommand {
	std::shared_ptr<migoto::PresetTriggerState> target;
	bool exclude;

	void Run() const
	{
		if (exclude)
			target->Exclude();
		else
			target->Trigger(this);
	}
};

class IniEntry {
public:
	std::wstring key;
	std::wstring value;
	std::wstring rawLine;
	std::wstring sourcePath;
	std::wstring sourceDir;
	std::wstring iniNamespace;
	int lineNumber = 0;
	bool hasEquals = false;
	std::shared_ptr<const PresetCommand> presetCommand;
};

struct FileTexturePoolIndex {
	uint32_t size;
	// Static resource destinations acquire their element type when DX11 parses the command.
	std::shared_ptr<std::unordered_set<size_t>> staticDestinations;
};

class IniSection {
public:
	std::wstring name;
	std::wstring originalName;
	std::wstring sourcePath;
	std::wstring sourceDir;
	std::wstring iniNamespace;
	migoto::InputDisableScope inputScope = migoto::InputDisableScope::ALL;
	std::vector<IniEntry> entries;
	std::unordered_set<std::wstring> seenRegularKeys;
	std::optional<FileTexturePoolIndex> fileTexturePool;

	// Prefixed sections are namespaced on include. DX11 keeps the first nonempty key.
	const IniEntry *FindFirstSetting(const wchar_t *key) const
	{
		for (const auto &entry : entries)
			if (entry.hasEquals && !entry.value.empty() && !_wcsicmp(entry.key.c_str(), key))
				return &entry;
		return nullptr;
	}

	const IniEntry *FindGlobalSetting(const wchar_t *key) const
	{
		const IniEntry *setting = nullptr;
		for (const auto &entry : entries) {
			// The first nonempty root value wins. Includes override global settings in load order.
			if (entry.hasEquals && !entry.value.empty() && (!setting || !entry.iniNamespace.empty()) &&
				_wcsicmp(entry.key.c_str(), key) == 0)
				setting = &entry;
		}
		return setting;
	}
};

struct IniFileParseResult {
	std::wstring conditionError;
	std::vector<IniSection> includes;
	std::vector<std::wstring> warnings;
};

class IniDocument {
public:
	bool LoadFromFile(const wchar_t *path);
	bool Parse(const wchar_t *text);
	bool AppendParse(
		const wchar_t *text,
		const std::wstring &sourcePath,
		const std::wstring &sourceDir,
		const std::wstring &iniNamespace, migoto::InputDisableScope inputScope = migoto::InputDisableScope::ALL,
		IniFileParseResult *file = nullptr, unsigned huntingMode = 0);

	const IniSection *FindSection(const wchar_t *section) const;
	const std::vector<IniSection> &Sections() const { return mSections; }

	bool GetString(const wchar_t *section, const wchar_t *key, std::wstring *value) const;
	bool GetBool(const wchar_t *section, const wchar_t *key, bool *value) const;
	bool GetInt(const wchar_t *section, const wchar_t *key, int *value) const;

	// Global-section lookup matching DX11 precedence: first nonempty value in root
	// d3dx.ini wins; included files override in load order.
	bool GetGlobalString(const wchar_t *section, const wchar_t *key, std::wstring *value) const;
	bool GetGlobalBool(const wchar_t *section, const wchar_t *key, bool *value) const;
	bool GetGlobalInt(const wchar_t *section, const wchar_t *key, int *value) const;

	const std::wstring &Path() const { return mPath; }
	const std::wstring &Error() const { return mError; }
	const std::vector<std::wstring> &Warnings() const { return mWarnings; }

public:
	std::vector<IniSection> mSections;
	std::map<std::wstring, size_t> mSectionIndex;
	std::wstring mPath;
	std::wstring mError;
	std::vector<std::wstring> mWarnings;
};

class IniDocumentText
{
public:
	static std::wstring ToLower(std::wstring value);
	static std::wstring Trim(const std::wstring &value);
	static const wchar_t *MigotoSectionPrefix(const std::wstring &section);
	static std::wstring MakeNamespacedSectionName(
		const std::wstring &section, const std::wstring &iniNamespace);
	static std::wstring ResolveNamespacedSectionReference(
		const std::wstring &reference,
		const std::wstring &prefix,
		const std::wstring &iniNamespace);
};




inline std::wstring IniDocumentText::ToLower(std::wstring value)
{
	for (wchar_t &ch : value) {
		ch = (ch >= L'A' && ch <= L'Z')
			? static_cast<wchar_t>(ch + (L'a' - L'A'))
			: ((ch < 128) ? ch : static_cast<wchar_t>(std::towlower(ch)));
	}
	return value;
}

inline std::wstring IniDocumentText::Trim(const std::wstring &value)
{
	const wchar_t *spaces = L" \t\r\n";
	size_t first = value.find_first_not_of(spaces);
	if (first == std::wstring::npos)
		return L"";
	size_t last = value.find_last_not_of(spaces);
	return value.substr(first, last - first + 1);
}

class IniDocumentParser
{
public:
class SectionPrefixEntry {
public:
	const wchar_t *prefix;
	bool isPrefix;
};

inline static const SectionPrefixEntry kMigotoCommandListSections[] = {
	{L"TextureOverride", true},
	{L"CommandList", true},
	{L"Constants", false},
	{L"Present", false},
	{L"ShaderOverride", true},
	{L"CustomShader", true},
	{L"ShaderRegex", true},
	{L"BuiltInCommandList", true},
	{L"BuiltInCustomShader", true},
	{L"ClearRenderTargetView", false},
	{L"ClearDepthStencilView", false},
	{L"ClearUnorderedAccessViewUint", false},
	{L"ClearUnorderedAccessViewFloat", false},
};

inline static const SectionPrefixEntry kMigotoRegularSections[] = {
	{L"Filter", true},
	{L"Pool", true},
	{L"Resource", true},
	{L"Key", true},
	{L"Include", true},
	{L"Preset", true},
	{L"Hunting", false},
	{L"Logging", false},
	{L"System", false},
	{L"Device", false},
	{L"Rendering", false},
	{L"Loader", false},
	{L"Input", false},
	{L"Profile", false},
	{L"Stereo", false},
	{L"ConvergenceMap", false},
};

static bool SectionInList(
	const std::wstring &section, const SectionPrefixEntry *entries, size_t count)
{
	const std::wstring lower = IniDocumentText::ToLower(section);
	for (size_t i = 0; i < count; ++i) {
		const std::wstring entryLower = IniDocumentText::ToLower(entries[i].prefix);
		if (entries[i].isPrefix) {
			if (lower.rfind(entryLower, 0) == 0)
				return true;
		} else {
			if (lower == entryLower)
				return true;
		}
	}
	return false;
}

static bool IsCommandListSection(const std::wstring &section)
{
	return SectionInList(section, kMigotoCommandListSections,
		sizeof(kMigotoCommandListSections) / sizeof(kMigotoCommandListSections[0]));
}

static bool IsRegularSection(const std::wstring &section)
{
	return SectionInList(section, kMigotoRegularSections,
		sizeof(kMigotoRegularSections) / sizeof(kMigotoRegularSections[0]));
}

static bool DoesSectionAllowLinesWithoutEquals(const std::wstring &section)
{
	if (IsCommandListSection(section))
		return true;
	const std::wstring lower = IniDocumentText::ToLower(section);
	return lower.rfind(L"shaderregex", 0) == 0 || lower == L"profile";
}

static bool WhitelistedDuplicateKey(const std::wstring &originalSection, const std::wstring &key)
{
	const std::wstring lowerSection = IniDocumentText::ToLower(originalSection);
	if (lowerSection.rfind(L"key", 0) == 0) {
		return _wcsicmp(key.c_str(), L"key") == 0 || _wcsicmp(key.c_str(), L"back") == 0;
	}
	if (lowerSection.rfind(L"shaderregex", 0) == 0 && _wcsicmp(key.c_str(), L"exclude_hash") == 0)
		return true;
	if (lowerSection.rfind(L"include", 0) == 0)
		return true;
	return false;
}

static const wchar_t *SectionPrefixFromList(
	const std::wstring &section, const SectionPrefixEntry *entries, size_t count)
{
	// DX11 parity (IniHandler.cpp SectionPrefixFromList): only prefix-style
	// sections (Key*, CommandList*, Resource*, ...) are namespaced. Exact-match
	// sections ([Present], [Constants], [System], [Hunting], ...) are global:
	// every ini file, namespaced or not, appends to the single shared section,
	// which is what lets mod files contribute [Present] frame logic and
	// [Constants] variable declarations. Namespacing them here would rename
	// them to "Present\<ns>\" etc., which the command-list parser (exact match
	// on "Present"/"Constants") and the global [System]/[Logging] lookups
	// would never find again.
	for (size_t i = 0; i < count; ++i) {
		const SectionPrefixEntry &entry = entries[i];
		if (!entry.isPrefix)
			continue;
		std::wstring prefix = entry.prefix;
		if (IniDocumentText::ToLower(section).rfind(IniDocumentText::ToLower(prefix), 0) == 0)
			return entry.prefix;
	}
	return nullptr;
}
};

inline const wchar_t *IniDocumentText::MigotoSectionPrefix(const std::wstring &section)
{
	const wchar_t *prefix = IniDocumentParser::SectionPrefixFromList(
		section, IniDocumentParser::kMigotoCommandListSections,
		sizeof(IniDocumentParser::kMigotoCommandListSections) / sizeof(IniDocumentParser::kMigotoCommandListSections[0]));
	if (prefix)
		return prefix;
	return IniDocumentParser::SectionPrefixFromList(
		section, IniDocumentParser::kMigotoRegularSections,
		sizeof(IniDocumentParser::kMigotoRegularSections) / sizeof(IniDocumentParser::kMigotoRegularSections[0]));
}

inline std::wstring IniDocumentText::MakeNamespacedSectionName(
	const std::wstring &section, const std::wstring &iniNamespace)
{
	if (iniNamespace.empty())
		return section;

	const wchar_t *prefix = IniDocumentText::MigotoSectionPrefix(section);
	if (!prefix)
		return section;

	size_t prefixLength = wcslen(prefix);
	if (section.size() < prefixLength)
		return section;
	return std::wstring(prefix) + L"\\" + iniNamespace + L"\\" + section.substr(prefixLength);
}

inline std::wstring IniDocumentText::ResolveNamespacedSectionReference(
	const std::wstring &reference,
	const std::wstring &prefix,
	const std::wstring &iniNamespace)
{
	std::wstring ref = IniDocumentText::Trim(reference);
	if (ref.empty())
		return L"";

	if (IniDocumentText::ToLower(ref).rfind(IniDocumentText::ToLower(prefix) + L"\\", 0) == 0)
		return ref;
	if (IniDocumentText::ToLower(ref).rfind(IniDocumentText::ToLower(prefix), 0) == 0)
		return IniDocumentText::MakeNamespacedSectionName(ref, iniNamespace);
	return IniDocumentText::MakeNamespacedSectionName(prefix + ref, iniNamespace);
}

inline bool IniDocument::LoadFromFile(const wchar_t *path)
{
	mPath = path ? path : L"";
	mError.clear();

	std::ifstream file(mPath, std::ios::binary);
	if (!file.is_open()) {
		mError = L"Unable to open ini file";
		return false;
	}

	std::string bytes(
		(std::istreambuf_iterator<char>(file)),
		std::istreambuf_iterator<char>());
	if (bytes.size() >= 2 &&
		((static_cast<unsigned char>(bytes[0]) == 0xff && static_cast<unsigned char>(bytes[1]) == 0xfe) ||
		 (static_cast<unsigned char>(bytes[0]) == 0xfe && static_cast<unsigned char>(bytes[1]) == 0xff))) {
		mError = L"UTF-16 encoded ini files are not supported (re-save as UTF-8): " + mPath;
		return false;
	}
	if (bytes.size() >= 3 &&
	    static_cast<unsigned char>(bytes[0]) == 0xef &&
	    static_cast<unsigned char>(bytes[1]) == 0xbb &&
	    static_cast<unsigned char>(bytes[2]) == 0xbf) {
		bytes.erase(0, 3);
	}

	DWORD decodeFlags = MB_ERR_INVALID_CHARS;
	std::wstring utf8Warning;
	int length = MultiByteToWideChar(
		CP_UTF8, decodeFlags, bytes.data(),
		static_cast<int>(bytes.size()), nullptr, 0);
	if (length <= 0 && !bytes.empty()) {
		size_t invalidLine = 1;
		size_t lineStart = 0;
		for (size_t lineNum = 1; lineStart < bytes.size(); ++lineNum) {
			size_t lineEnd = bytes.find('\n', lineStart);
			if (lineEnd == std::string::npos)
				lineEnd = bytes.size();
			const size_t lineLen = lineEnd - lineStart;
			if (lineLen > 0 && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
					bytes.data() + lineStart, static_cast<int>(lineLen), nullptr, 0) <= 0) {
				invalidLine = lineNum;
				break;
			}
			lineStart = lineEnd < bytes.size() ? lineEnd + 1 : bytes.size();
		}
		utf8Warning = mPath + L":" + std::to_wstring(invalidLine) +
			L" invalid UTF-8 byte sequence; replacing invalid bytes with U+FFFD";
		// DX11 parity (IniHandler.cpp:823): replace invalid UTF-8 sequences with
		// U+FFFD rather than falling back to CP_ACP and garbling valid UTF-8 text.
		decodeFlags = 0;
		length = MultiByteToWideChar(
			CP_UTF8, decodeFlags, bytes.data(), static_cast<int>(bytes.size()),
			nullptr, 0);
	}
	if (length == 0 && !bytes.empty()) {
		mError = L"Unable to decode ini file";
		return false;
	}

	std::wstring text(static_cast<size_t>(length), L'\0');
	if (length > 0) {
		if (!MultiByteToWideChar(
			    CP_UTF8, decodeFlags, bytes.data(), static_cast<int>(bytes.size()),
			    &text[0], length)) {
			mError = L"Unable to decode ini file";
			return false;
		}
	}
	const bool ok = Parse(text.c_str());
	if (!utf8Warning.empty())
		mWarnings.insert(mWarnings.begin(), std::move(utf8Warning));
	return ok;
}

inline bool IniDocument::Parse(const wchar_t *text)
{
	mSections.clear();
	mSectionIndex.clear();
	mError.clear();
	mWarnings.clear();
	return AppendParse(text, mPath, L"", L"");
}

inline bool IniDocument::AppendParse(
	const wchar_t *text,
	const std::wstring &sourcePath,
	const std::wstring &sourceDir,
	const std::wstring &iniNamespace, migoto::InputDisableScope inputScope, IniFileParseResult *file, unsigned huntingMode)
{
	if (!text)
		return true;

	auto emitWarning = [&](std::wstring message) {
		mWarnings.push_back(message);
		if (file)
			file->warnings.push_back(std::move(message));
	};

	IniSection *current = nullptr;
	IniSection *include = nullptr;
	std::wstring currentOriginalName;
	bool duplicateSection = false;
	bool patternSection = false;
	int warnDuplicates = 1;
	bool warnLinesWithoutEquals = true;
	bool preamble = true;
	const bool isBuiltin = sourcePath == L"<builtin>";
	std::wstring currentNamespace = iniNamespace;
	std::wistringstream stream(text);
	std::wstring line;
	int lineNumber = 0;

	while (std::getline(stream, line)) {
		lineNumber++;
		if (lineNumber == 1 && !line.empty() && line.front() == L'\xfeff')
			line.erase(line.begin());
		if (lineNumber == 1 && line.size() >= 3 &&
		    line[0] == L'\xef' && line[1] == L'\xbb' && line[2] == L'\xbf')
			line.erase(0, 3);
		if (!line.empty() && line.back() == L'\r')
			line.pop_back();

		std::wstring trimmed = IniDocumentText::Trim(line);
		// DX11 parity (IniHandler.cpp:671): only ';' begins a comment line; '#'
		// is not a comment prefix (and is valid syntax in expressions/patterns).
		if (trimmed.empty() || trimmed.front() == L';')
			continue;

		// DX11 parity (IniHandler.cpp:434-446): any line starting with '[' opens
		// a section using text up to the first ']' (or end-of-line if unclosed),
		// allowing trailing comments/text after ']'.
		if (trimmed.front() == L'[') {
			preamble = false;
			const size_t end = trimmed.find(L']');
			std::wstring originalName = IniDocumentText::Trim(trimmed.substr(1, end == trimmed.npos ? end : end - 1));
			if (originalName.empty()) {
				emitWarning(sourcePath + L":" + std::to_wstring(lineNumber) + L": Empty section header: " + trimmed);
				current = nullptr;
				include = nullptr;
				currentOriginalName.clear();
				duplicateSection = true;
				patternSection = false;
				continue;
			}
			std::wstring sectionName = IniDocumentText::MakeNamespacedSectionName(originalName, currentNamespace);
			std::wstring sectionKey = IniDocumentText::ToLower(sectionName);
			auto found = mSectionIndex.find(sectionKey);
			const bool regexSection = sectionKey.starts_with(L"shaderregex");
			patternSection = regexSection && (sectionKey.ends_with(L".pattern") ||
				sectionKey.ends_with(L".pattern.replace") || sectionKey.ends_with(L".insertdeclarations"));
			const bool isCommandList = IniDocumentParser::IsCommandListSection(originalName);
			const bool isRegular = IniDocumentParser::IsRegularSection(originalName);
			const bool isPrefixedSection = IniDocumentText::MigotoSectionPrefix(originalName) != nullptr;
			const bool isIncludeSection = sectionKey == L"include";
			// Named prefixed sections (Key*, ShaderRegex*, Resource*, Pool*, Filter*,
			// TextureOverride*, ShaderOverride*, CommandList*, CustomShader*, Preset*)
			// warn on duplicates and keep the first definition, matching DX11.
			// Exact-match global sections ([Constants], [Present], [System], [Device],
			// ...) and root [Include] append/override across sections and includes.
			const bool allowDuplicateSections = !isPrefixedSection || isIncludeSection;
			duplicateSection = found != mSectionIndex.end() && !allowDuplicateSections;
			if (duplicateSection) {
				if (!isBuiltin) {
					emitWarning(sourcePath + L":" + std::to_wstring(lineNumber) +
						L": duplicate [" + sectionName + L"]");
				}
				current = nullptr;
				include = nullptr;
				currentOriginalName.clear();
				continue;
			}
			if (!isBuiltin && !isCommandList && !isRegular) {
				emitWarning(sourcePath + L":" + std::to_wstring(lineNumber) +
					L": Unknown section type: [" + originalName + L"]");
			}
			const bool isIncludedGlobalOverride = !currentNamespace.empty() && sectionName == originalName;
			if (isBuiltin || isCommandList || patternSection)
				warnDuplicates = 0;
			else if (isIncludedGlobalOverride)
				warnDuplicates = 2;
			else
				warnDuplicates = 1;
			warnLinesWithoutEquals = !isBuiltin && !patternSection &&
				!IniDocumentParser::DoesSectionAllowLinesWithoutEquals(originalName);

			if (found == mSectionIndex.end()) {
				IniSection section;
				section.name = sectionName;
				section.originalName = originalName;
				section.sourcePath = sourcePath;
				section.inputScope = inputScope;
				section.sourceDir = sourceDir;
				section.iniNamespace = sectionName == originalName ? L"" : currentNamespace;
				mSections.push_back(section);
				mSectionIndex[sectionKey] = mSections.size() - 1;
				current = &mSections.back();
			} else {
				current = &mSections[found->second];
			}
			currentOriginalName = originalName;
			include = nullptr;
			if (file && sectionKey.starts_with(L"include")) {
				include = &file->includes.emplace_back();
				include->name = sectionName;
			}
			continue;
		}

		if (duplicateSection)
			continue;
		if (!current) {
			if (preamble) {
				size_t equals = line.find(L'=');
				if (equals != std::wstring::npos) {
					std::wstring key = IniDocumentText::ToLower(IniDocumentText::Trim(line.substr(0, equals)));
					std::wstring value = IniDocumentText::Trim(line.substr(equals + 1));
					if (key == L"namespace") {
						currentNamespace = value;
						continue;
					}
					if (key == L"condition") {
						const auto decision = MigotoCommandVmUtils::ReadIncludeCondition(value, huntingMode);
						if (decision == migoto::IncludeDecision::Load)
							continue;
						if (decision == migoto::IncludeDecision::Skip)
							return true;
						const auto reason = decision == migoto::IncludeDecision::InvalidExpression ?
							L": invalid include condition: " : L": include condition is not static: ";
						auto message = sourcePath + L":" + std::to_wstring(lineNumber) + reason + value;
						if (file) {
							file->conditionError = std::move(message);
							return true;
						}
						mError = std::move(message);
						return false;
					}
				}
			}
			// DX11 parity (IniHandler.cpp:566-567): warn on stray entries outside
			// any section and continue parsing the rest of the file.
			emitWarning(sourcePath + L":" + std::to_wstring(lineNumber) +
				L": Entry outside of section: " + trimmed);
			continue;
		}

		IniEntry entry;
		entry.rawLine = line;
		entry.sourcePath = sourcePath;
		entry.sourceDir = sourceDir;
		entry.iniNamespace = currentNamespace;
		entry.lineNumber = lineNumber;

		size_t equals = line.find(L'=');
		if (equals == std::wstring::npos) {
			if (warnLinesWithoutEquals) {
				emitWarning(sourcePath + L":" + std::to_wstring(lineNumber) +
					L": Malformed line: \"" + trimmed + L"\" in [" + current->name + L"]");
				continue;
			}
			entry.key = IniDocumentText::Trim(line);
			entry.hasEquals = false;
		} else {
			entry.key = IniDocumentText::Trim(line.substr(0, equals));
			entry.value = IniDocumentText::Trim(line.substr(equals + 1));
			entry.hasEquals = true;
			if (!patternSection && !isBuiltin && entry.value.empty() && warnDuplicates != 0) {
				// Retain explicit empty entries so Hunting unbinds (key=),
				// Rendering directory/slot clears (override_directory=), and
				// Resource match_dhash/match_format masking see them; warn on
				// regular-section empty values that are not explicit clears.
				const bool intentionalClear =
					_wcsicmp(currentOriginalName.c_str(), L"Hunting") == 0 ||
					(_wcsicmp(currentOriginalName.c_str(), L"Rendering") == 0 &&
					 (_wcsicmp(entry.key.c_str(), L"override_directory") == 0 ||
					  _wcsicmp(entry.key.c_str(), L"draw_has_override_slots") == 0));
				if (!intentionalClear) {
					emitWarning(sourcePath + L":" + std::to_wstring(lineNumber) +
						L": No value found for: \"" + trimmed + L"\" in [" + current->name + L"]");
				}
			}
			if (warnDuplicates == 1 && !patternSection && !isBuiltin) {
				const std::wstring keyLower = IniDocumentText::ToLower(entry.key);
				if (!current->seenRegularKeys.insert(keyLower).second &&
					!IniDocumentParser::WhitelistedDuplicateKey(currentOriginalName, entry.key)) {
					emitWarning(sourcePath + L":" + std::to_wstring(lineNumber) +
						L": Duplicate key found: " + entry.key + L" in [" + current->name + L"]");
				}
			}
		}
		if (include)
			include->entries.push_back(entry);
		current->entries.push_back(std::move(entry));
	}

	return true;
}

inline const IniSection *IniDocument::FindSection(const wchar_t *section) const
{
	if (!section)
		return nullptr;
	auto found = mSectionIndex.find(IniDocumentText::ToLower(section));
	if (found == mSectionIndex.end())
		return nullptr;
	return &mSections[found->second];
}

inline bool IniDocument::GetString(const wchar_t *section, const wchar_t *key, std::wstring *value) const
{
	const IniSection *iniSection = FindSection(section);
	if (!iniSection || !key)
		return false;

	std::wstring keyLower = IniDocumentText::ToLower(key);
	for (auto it = iniSection->entries.rbegin(); it != iniSection->entries.rend(); ++it) {
		if (!it->hasEquals)
			continue;
		if (IniDocumentText::ToLower(it->key) == keyLower) {
			if (value)
				*value = it->value;
			return true;
		}
	}
	return false;
}

inline bool IniDocument::GetBool(const wchar_t *section, const wchar_t *key, bool *value) const
{
	std::wstring text;
	if (!GetString(section, key, &text))
		return false;
	text = IniDocumentText::ToLower(IniDocumentText::Trim(text));
	bool parsed;
	if (!migoto::ReadIniBooleanAlias(text, parsed))
		return false;
	if (value)
		*value = parsed;
	return true;
}

inline bool IniDocument::GetInt(const wchar_t *section, const wchar_t *key, int *value) const
{
	std::wstring text;
	if (!GetString(section, key, &text))
		return false;
	text = IniDocumentText::Trim(text);
	if (text.empty())
		return false;
	size_t prefixOffset = (text[0] == L'+' || text[0] == L'-') ? 1 : 0;
	const bool isHex = text.size() > prefixOffset + 2 &&
		text[prefixOffset] == L'0' &&
		(text[prefixOffset + 1] == L'x' || text[prefixOffset + 1] == L'X');
	wchar_t *end = nullptr;
	errno = 0;
	const long parsed = std::wcstol(text.c_str(), &end, isHex ? 16 : 10);
	if (errno == ERANGE || end == text.c_str() || *IniDocumentText::Trim(end).c_str() ||
	    parsed < INT_MIN || parsed > INT_MAX)
		return false;
	if (value)
		*value = static_cast<int>(parsed);
	return true;
}

inline bool IniDocument::GetGlobalString(const wchar_t *section, const wchar_t *key, std::wstring *value) const
{
	const IniSection *iniSection = FindSection(section);
	if (!iniSection || !key)
		return false;
	const IniEntry *entry = iniSection->FindGlobalSetting(key);
	if (!entry)
		return false;
	if (value)
		*value = entry->value;
	return true;
}

inline bool IniDocument::GetGlobalBool(const wchar_t *section, const wchar_t *key, bool *value) const
{
	std::wstring text;
	if (!GetGlobalString(section, key, &text))
		return false;
	const auto parsed = MigotoCommandVmUtils::ReadEarlyIniBoolean(text);
	if (!parsed)
		return false;
	if (value)
		*value = *parsed;
	return true;
}

inline bool IniDocument::GetGlobalInt(const wchar_t *section, const wchar_t *key, int *value) const
{
	std::wstring text;
	if (!GetGlobalString(section, key, &text))
		return false;
	const auto parsed = MigotoCommandVmUtils::ReadEarlyIniInteger(text);
	if (!parsed)
		return false;
	if (value)
		*value = *parsed;
	return true;
}




enum class CommandListTargetKind
{
	Unknown,
	IndexBuffer,
	VertexBuffer,
	ConstantBuffer,
	ShaderResource,
	UnorderedAccessView,
	This,
	RenderTarget,
	DepthStencil,
	StreamOutput,
	BackBuffer,
	IniParams,
	CursorMask,
	CursorColor,
	PoolRange,
	NamedResource
};

inline bool IsGraphicsShaderStage(CommandListShaderStage stage)
{
	return stage == CommandListShaderStage::Vertex ||
		stage == CommandListShaderStage::Hull ||
		stage == CommandListShaderStage::Domain ||
		stage == CommandListShaderStage::Geometry ||
		stage == CommandListShaderStage::Pixel;
}

class CommandListTarget
{
public:
	CommandListTargetKind kind = CommandListTargetKind::Unknown;
	CommandListShaderStage stage = CommandListShaderStage::Unknown;
	uint32_t slot = 0;
	std::wstring slotExpression;
	std::wstring rangeStartExpression;
	std::wstring rangeEndExpression;
	std::wstring poolName;

	bool IsDynamicSlot() const { return !slotExpression.empty(); }
	bool IsRange() const { return !rangeStartExpression.empty() && !rangeEndExpression.empty(); }
	bool HasDynamicTarget() const { return IsDynamicSlot() || IsRange() || !poolName.empty() || kind == CommandListTargetKind::NamedResource; }

	uint32_t MaxSlotCount() const
	{
		switch (kind) {
		case CommandListTargetKind::RenderTarget:        return 8u;
		case CommandListTargetKind::VertexBuffer:        return 32u;
		case CommandListTargetKind::StreamOutput:        return 4u;
		case CommandListTargetKind::ShaderResource:      return 128u;
		case CommandListTargetKind::UnorderedAccessView: return 64u;
		case CommandListTargetKind::ConstantBuffer:      return 14u;
		default:                                         return 0u;
		}
	}
};

enum class CommandListActionKind
{
	Run,
	CheckTextureOverride,
	HandlingSkip,
	SetIndexBuffer,
	SetVertexBuffer,
	Draw,
	DrawIndexed,
	DrawAuto,
	DrawAutoStreamOut,
	DrawIndexedAuto,
	DrawIndexedInstancedAuto,
	DrawFromCaller,
	DrawIndexedFromCaller,
	Dispatch,
	DispatchIndirect,
	DrawInstancedIndirect,
	DrawIndexedInstancedIndirect,
	ControlFlow,
	VariableAssignment,
	PostVariableAssignment,
	LocalVariableAssignment,
	ResourceAssignment,
	ClearUav,
	StoreBufferFloat,
	SetConstantBuffer,
	SetShaderResource,
	SetUnorderedAccessView,
	SetRenderTarget,
	SetDepthStencil,
	SetStreamOutput,
	SetShader,
	SetShaderConstant,
	SetRenderState,
	// Deferred "this = X" replacement: the resource is chosen by a runtime
	// branch, so unlike the static drawReplaceThisResource fast path it must
	// live in the action stream and resolve against the matched SRV at draw
	// time (see MigotoTextureOverrideParser::ParseSections).
	SetThisResource,
	SignalPreset,
	HandlingAbort,
	SetInputLayoutElement,
	ResetPerFrameLimit,
	AnalyseOptions,
	DumpResource,
	GpuDrawGate,
	SetCommandListProxy,
	DrawOverlay,
	UpscalingSwitchBb,
	SetFilterReference,
	MatchTextures,
	SnapshotOriginalTextures,
	RestoreOriginalTextures
};

inline bool IsIndirectGraphicsDraw(CommandListActionKind kind)
{
	return kind == CommandListActionKind::DrawInstancedIndirect || kind == CommandListActionKind::DrawIndexedInstancedIndirect;
}

inline bool IsAutomaticDraw(CommandListActionKind kind)
{
	return kind == CommandListActionKind::DrawAuto || kind == CommandListActionKind::DrawIndexedAuto ||
		kind == CommandListActionKind::DrawIndexedInstancedAuto;
}

class PreparedResourceReference
{
public:
	std::wstring normalizedName;
	std::wstring target;
	bool unlessNull = false;
};

struct InputLayoutCommand {
	migoto::InputLayoutElementOverride element;
	std::wstring indexExpression;
};

enum class ResourceCopyOptionFlags : uint32_t
{
	None           = 0,
	Copy           = 1u << 0,
	Reference      = 1u << 1,
	CopyDesc       = 1u << 2,
	UnlessNull     = 1u << 3,
	Mono           = 1u << 4,
	SetViewport    = 1u << 5,
	NoViewCache    = 1u << 6,
	RawView        = 1u << 7,
	ReuseUnchanged = 1u << 8,
	ResolveMsaa    = 1u << 9,
};

inline ResourceCopyOptionFlags operator|(ResourceCopyOptionFlags a, ResourceCopyOptionFlags b)
{
	return static_cast<ResourceCopyOptionFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline ResourceCopyOptionFlags &operator|=(ResourceCopyOptionFlags &a, ResourceCopyOptionFlags b)
{
	a = a | b;
	return a;
}

inline bool HasCopyOption(ResourceCopyOptionFlags flags, ResourceCopyOptionFlags bit)
{
	return (static_cast<uint32_t>(flags) & static_cast<uint32_t>(bit)) != 0;
}

enum class ResourceMiscFlags : uint32_t
{
	Invalid                         = 0,
	GenerateMips                    = 0x1u,
	Shared                          = 0x2u,
	TextureCube                     = 0x4u,
	DrawIndirectArgs                = 0x10u,
	BufferAllowRawViews             = 0x20u,
	BufferStructured                = 0x40u,
	ResourceClamp                   = 0x80u,
	SharedKeyedMutex                = 0x100u,
	GdiCompatible                   = 0x200u,
	SharedNtHandle                  = 0x800u,
	RestrictedContent               = 0x1000u,
	RestrictSharedResource          = 0x2000u,
	RestrictSharedResourceDriver    = 0x4000u,
	Guarded                         = 0x8000u,
	TilePool                        = 0x20000u,
	Tiled                           = 0x40000u,
	HwProtected                     = 0x80000u,
};

inline ResourceMiscFlags operator|(ResourceMiscFlags a, ResourceMiscFlags b)
{
	return static_cast<ResourceMiscFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline ResourceMiscFlags &operator|=(ResourceMiscFlags &a, ResourceMiscFlags b)
{
	a = a | b;
	return a;
}

inline EnumName_t<const wchar_t *, ResourceMiscFlags> ResourceMiscFlagNames[] = {
	{ L"generate_mips", ResourceMiscFlags::GenerateMips },
	{ L"shared", ResourceMiscFlags::Shared },
	{ L"texturecube", ResourceMiscFlags::TextureCube },
	{ L"drawindirect_args", ResourceMiscFlags::DrawIndirectArgs },
	{ L"buffer_allow_raw_views", ResourceMiscFlags::BufferAllowRawViews },
	{ L"buffer_structured", ResourceMiscFlags::BufferStructured },
	{ L"resource_clamp", ResourceMiscFlags::ResourceClamp },
	{ L"shared_keyedmutex", ResourceMiscFlags::SharedKeyedMutex },
	{ L"gdi_compatible", ResourceMiscFlags::GdiCompatible },
	{ L"shared_nthandle", ResourceMiscFlags::SharedNtHandle },
	{ L"restricted_content", ResourceMiscFlags::RestrictedContent },
	{ L"restrict_shared_resource", ResourceMiscFlags::RestrictSharedResource },
	{ L"restrict_shared_resource_driver", ResourceMiscFlags::RestrictSharedResourceDriver },
	{ L"guarded", ResourceMiscFlags::Guarded },
	{ L"tile_pool", ResourceMiscFlags::TilePool },
	{ L"tiled", ResourceMiscFlags::Tiled },
	{ L"hw_protected", ResourceMiscFlags::HwProtected },
	{ nullptr, ResourceMiscFlags::Invalid }
};

struct TexturePoolOperand {
	std::wstring name;
	std::wstring scopedPool;
	std::wstring index;
	std::wstring rangeEnd;
	std::optional<size_t> staticSlot;
	bool allSlots = false;
};

struct BufferRegionCopy {
	std::wstring source;
	std::wstring offset;
	std::wstring length;
	CommandListTarget sourceTarget;
	std::optional<TexturePoolOperand> sourcePool;
	std::optional<TexturePoolOperand> destPool;
	ResourceCopyOptionFlags options = ResourceCopyOptionFlags::None;

	bool IsReference() const { return HasCopyOption(options, ResourceCopyOptionFlags::Reference); }
	bool IsCopyDesc() const { return HasCopyOption(options, ResourceCopyOptionFlags::CopyDesc); }
	bool IsRaw() const { return HasCopyOption(options, ResourceCopyOptionFlags::RawView); }
	bool IsUnlessNull() const { return HasCopyOption(options, ResourceCopyOptionFlags::UnlessNull); }
	bool IsNoViewCache() const { return HasCopyOption(options, ResourceCopyOptionFlags::NoViewCache); }
};

enum class DumpTargetKind : uint8_t {
	NamedResource = 0,
	PipelineSlot,
	PoolSlot,
};

struct NamedResourceDump {
	std::wstring label;
	std::wstring sectionName;
	unsigned formats = 0;
	DumpTargetKind targetKind = DumpTargetKind::NamedResource;
	CommandListTarget slotTarget{};
	TexturePoolOperand poolOperand{};
	bool hasRegion = false;
	std::wstring regionOffsetExpr;
	std::wstring regionSizeExpr;
};

enum class PoolDirectiveKind : uint8_t {
	None = 0,
	SetProxy,
	CopyMetadata,
	ResetPool
};

struct TexturePoolReference {
	TexturePoolOperand destination, source;
	bool unlessNull = false;
	bool isCopy = false;
	bool isCopyDesc = false;
	bool isResolveMsaa = false;
	PoolDirectiveKind directive = PoolDirectiveKind::None;
};

struct ResourceReferenceOptions {
	std::wstring source;
	bool reference = false;
	bool unlessNull = false;
};

struct ClearCommandSpec {
	migoto::UavClearValues values;
	float dsvDepth = 0.0f;
	uint8_t dsvStencil = 0;
	bool clearDepth = false;
	bool clearStencil = false;
	bool hasRegion = false;
	std::wstring regionOffsetExpr;
	std::wstring regionSizeExpr;
};

enum class CommandListActionPhase : uint8_t
{
	Default = 0,
	PreOnly = 1,
	PostOnly = 2
};

class CommandListAction
{
public:
	CommandListActionKind kind = CommandListActionKind::Run;
	CommandListActionPhase phase = CommandListActionPhase::Default;
	// Pairs pre branch locals with their declaration sites in post. Zero means no handoff.
	uint32_t branchLocalSlot = 0;
	std::wstring commandList;
	CommandListTarget target;
	std::wstring resource;
	std::wstring key;
	std::wstring value;
	std::wstring rawLine;
	std::wstring iniNamespace;
	std::shared_ptr<const PresetCommand> presetCommand;
	std::shared_ptr<const InputLayoutCommand> inputLayout;
	std::shared_ptr<const migoto::UavClearValues> clearValues;
	std::shared_ptr<const ClearCommandSpec> clearSpec;
	std::shared_ptr<const NamedResourceDump> dump;
	std::shared_ptr<const BufferRegionCopy> bufferRegion;
	std::shared_ptr<const TexturePoolReference> poolReference;
	std::shared_ptr<const struct TextureMatchCommand> textureMatch;
	std::optional<CommandListTarget> sourceTarget;
	bool sourceCopy = false;
	ResourceCopyOptionFlags copyOptions = ResourceCopyOptionFlags::None;
	uint32_t args[5] = {};
	uint32_t argCount = 0;
	bool preserveSrvOnNull = false;
	bool preserveIaOnNull = false;
	bool beforeOriginalDraw = false;
	bool batchDraws = false;
	bool preferDirectDrawBatch = false;
	std::shared_ptr<const PreparedResourceReference> preparedResourceReference;
	// Literal arguments stay in args. Only script-valued operands need VM work at draw time.
	std::vector<std::pair<uint32_t, std::wstring>> drawExpressions;

	bool IsBaseVertexArgument(size_t index, unsigned count) const
	{
		return kind == CommandListActionKind::DrawIndexed &&
			((count == 3 && index == 2) || (count == 5 && index == 3));
	}
};

// Copies of a named shader or resource configuration share one allowance, including across recording threads.
// The frame is sampled under the same lock as the count so a delayed worker cannot rewind it.
class CommandFrameLimit {
public:
	explicit CommandFrameLimit(int maximum) : maximum(maximum) {}

	bool Enter()
	{
		std::lock_guard lock(mutex);
		const auto current = DX12RuntimeState::GetPresentCount();
		if (frame != current) {
			frame = current;
			count = 1;
			return true;
		}
		if (count >= maximum)
			return false;
		++count;
		return true;
	}

	void Reset()
	{
		std::lock_guard lock(mutex);
		count = 0;
	}

private:
	const int maximum;
	LONG frame = 0;
	int count = 0;
	std::mutex mutex;
};

inline std::optional<int> ReadStaticIntegerSetting(const IniEntry *entry,
	std::optional<unsigned> huntingMode, MigotoCommandVmUtils::GlobalVariables *declarations, std::vector<std::wstring> *warnings)
{
	if (!entry)
		return {};
	const auto value = MigotoCommandVmUtils::ReadStaticIniInteger(
		IniDocumentText::ToLower(IniDocumentText::Trim(entry->value)), entry->iniNamespace, huntingMode, declarations);
	if (!value && warnings)
		warnings->push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) + L" invalid " + entry->key + L"=" + entry->value);
	return value;
}

inline std::shared_ptr<CommandFrameLimit> ReadFrameLimit(const IniEntry *entry, std::optional<unsigned> huntingMode,
	MigotoCommandVmUtils::GlobalVariables *declarations, std::vector<std::wstring> *warnings)
{
	const auto value = ReadStaticIntegerSetting(entry, huntingMode, declarations, warnings);
	return value && *value ? std::make_shared<CommandFrameLimit>(*value) : nullptr;
}

inline bool IsCustomShaderName(const std::wstring &name)
{
	return MigotoIniCommandListUtils::StartsWithI(name, L"CustomShader") ||
		MigotoIniCommandListUtils::StartsWithI(name, L"BuiltInCustomShader");
}

class CommandListConfig
{
public:
	std::shared_ptr<CommandFrameLimit> frameLimit;
	std::wstring section;
	std::wstring originalSection;
	std::wstring sourcePath;
	std::wstring sourceDir;
	std::wstring iniNamespace;
	std::vector<CommandListAction> actions;
};

class CommandListLinks
{
public:
	std::vector<std::wstring> pre;
	std::vector<std::wstring> main;
	std::vector<std::wstring> post;
};

using CommandListMap = std::unordered_map<std::wstring, CommandListConfig>;

// Null entries preserve namespace shadowing when a local declaration has no limit.
using NamedFrameLimits = std::unordered_map<std::wstring, std::shared_ptr<CommandFrameLimit>>;

struct CommandFrameLimits {
	NamedFrameLimits shaders;
	NamedFrameLimits resources;
};

inline std::shared_ptr<const CommandFrameLimits> CollectCommandFrameLimits(const CommandListMap &lists,
	NamedFrameLimits resources = {})
{
	const bool shaders = std::any_of(lists.begin(), lists.end(), [](const auto &item) { return bool(item.second.frameLimit); });
	if (!shaders && resources.empty())
		return {};
	auto result = std::make_shared<CommandFrameLimits>();
	result->resources = std::move(resources);
	if (shaders)
		for (const auto &[name, config] : lists)
			if (IsCustomShaderName(name))
				result->shaders.emplace(IniDocumentText::ToLower(name), config.frameLimit);
	return result;
}

inline CommandFrameLimit *FindCommandFrameLimit(const CommandFrameLimits *limits,
	const std::wstring &name, const std::wstring *fallback = nullptr)
{
	if (!limits)
		return nullptr;
	const auto &names = name.starts_with(L"resource") ? limits->resources : limits->shaders;
	auto found = names.find(name);
	if (found == names.end() && fallback)
		found = names.find(*fallback);
	return found == names.end() ? nullptr : found->second.get();
}

// Distinguish quota rejection from a missing source: a rejected copy must preserve its destination.
class ResourceCopyAdmission {
public:
	ResourceCopyAdmission(const CommandFrameLimits *limits, const std::wstring &destination)
		: limit(limits && !limits->resources.empty() ?
			FindCommandFrameLimit(limits, IniDocumentText::ToLower(destination)) : nullptr) {}

	explicit ResourceCopyAdmission(CommandFrameLimit *directLimit)
		: limit(directLimit) {}

	bool Enter()
	{
		sourceResolved = true;
		return !limit || limit->Enter();
	}

	bool PreserveOnFailure() const { return limit && sourceResolved; }

	CommandFrameLimit *const limit;

private:
	bool sourceResolved = false;
};

class MigotoCommandListParser
{
public:
	static bool ParseSectionAction(const IniEntry &entry, CommandListAction &action, const std::wstring &section = {},
		const IniDocument *ini = nullptr);
	static bool ParseTarget(const std::wstring &text, CommandListTarget *target,
		bool allowSourceOnly = false, bool allowRange = false);
	static bool ParseActionFromRawLine(const std::wstring &rawLine, CommandListAction *action);
	static bool ParseActionFromEntry(
		const std::wstring &key, const std::wstring &value, CommandListAction *action, const IniEntry *entry = nullptr,
		const std::wstring &section = {}, const IniDocument *ini = nullptr);
	static void ParseLinksFromEntry(
		const std::wstring &key, const std::wstring &value, CommandListLinks *links);
	static void ResolveLinks(
		CommandListLinks *links, const std::wstring &iniNamespace);
	static void ResolveActionReferences(
		CommandListAction *action, const std::wstring &iniNamespace);
	// ParseActionFromEntry receives the lower-cased key, but for
	// ResourceAssignment the key doubles as the loaded-resource name and
	// gLoadedResources lookups are case-sensitive; restore the entry's
	// original spelling before the action is stored.
	static void PreserveResourceAssignmentName(
		const IniEntry &entry, CommandListAction *action);
	static void ParseSections(const IniDocument &ini, CommandListMap *commandLists,
		std::optional<unsigned> huntingMode = {}, std::vector<std::wstring> *warnings = nullptr,
		MigotoCommandVmUtils::GlobalVariables *declarations = nullptr,
		const std::function<void(const CommandListConfig &)> &onCustomShader = {});
};



class MigotoCommandListParserText
{
public:
static bool StartsWithI(const std::wstring &value, const wchar_t *prefix)
{
	return MigotoIniCommandListUtils::StartsWithI(value, prefix);
}

static bool EqualsI(const std::wstring &value, const wchar_t *text)
{
	return MigotoIniCommandListUtils::EqualsI(value, text);
}

static bool HasUnlessNullSuffix(const std::wstring &value)
{
	constexpr std::wstring_view suffix = L" unless_null";
	return value.size() > suffix.size() &&
		_wcsicmp(value.c_str() + value.size() - suffix.size(), suffix.data()) == 0;
}

static bool StripUnlessNull(std::wstring &value)
{
	if (!HasUnlessNullSuffix(value))
		return false;
	value = IniDocumentText::Trim(value.substr(0, value.size() - std::wstring_view(L" unless_null").size()));
	return true;
}

static ResourceCopyOptionFlags LookupCopyOptionWord(const std::wstring &word)
{
	if (EqualsI(word, L"copy")) return ResourceCopyOptionFlags::Copy;
	if (EqualsI(word, L"ref") || EqualsI(word, L"reference")) return ResourceCopyOptionFlags::Reference;
	if (EqualsI(word, L"copy_desc") || EqualsI(word, L"copy_description")) return ResourceCopyOptionFlags::CopyDesc;
	if (EqualsI(word, L"unless_null")) return ResourceCopyOptionFlags::UnlessNull;
	if (EqualsI(word, L"mono")) return ResourceCopyOptionFlags::Mono;
	if (EqualsI(word, L"set_viewport")) return ResourceCopyOptionFlags::SetViewport;
	if (EqualsI(word, L"no_view_cache")) return ResourceCopyOptionFlags::NoViewCache;
	if (EqualsI(word, L"raw")) return ResourceCopyOptionFlags::RawView;
	if (EqualsI(word, L"reuse_unchanged")) return ResourceCopyOptionFlags::ReuseUnchanged;
	if (EqualsI(word, L"resolve_msaa")) return ResourceCopyOptionFlags::ResolveMsaa;
	return ResourceCopyOptionFlags::None;
}

// Strip DX11 ResourceCopyOptions tokens from either end while preserving spaces inside qualified names/expressions.
static std::wstring StripCopyOptions(std::wstring text, ResourceCopyOptionFlags &outFlags)
{
	outFlags = ResourceCopyOptionFlags::None;
	text = IniDocumentText::Trim(text);
	constexpr auto spaces = L" \t";
	for (auto split = text.find_first_of(spaces); split != text.npos; split = text.find_first_of(spaces)) {
		const auto opt = LookupCopyOptionWord(text.substr(0, split));
		if (opt == ResourceCopyOptionFlags::None)
			break;
		outFlags |= opt;
		text = IniDocumentText::Trim(text.substr(split));
	}
	for (auto split = text.find_last_of(spaces); split != text.npos; split = text.find_last_of(spaces)) {
		const auto opt = LookupCopyOptionWord(text.substr(split + 1));
		if (opt == ResourceCopyOptionFlags::None)
			break;
		outFlags |= opt;
		text = IniDocumentText::Trim(text.substr(0, split));
	}
	return text;
}

static ResourceReferenceOptions ReadReferenceOptions(std::wstring source)
{
	ResourceReferenceOptions result;
	const auto consume = [&](const std::wstring &word) {
		if (EqualsI(word, L"ref") || EqualsI(word, L"reference"))
			result.reference = true;
		else if (EqualsI(word, L"unless_null"))
			result.unlessNull = true;
		else
			return false;
		return true;
	};
	// Preserve spaces inside qualified names and bracketed expressions.
	constexpr auto spaces = L" \t";
	for (auto split = source.find_first_of(spaces); split != source.npos && consume(source.substr(0, split));
		split = source.find_first_of(spaces))
		source = IniDocumentText::Trim(source.substr(split));
	for (auto split = source.find_last_of(spaces); split != source.npos && consume(source.substr(split + 1));
		split = source.find_last_of(spaces))
		source = IniDocumentText::Trim(source.substr(0, split));
	result.source = std::move(source);
	return result;
}

static std::shared_ptr<const PreparedResourceReference> PrepareNamedReference(
	const std::wstring &name, const std::wstring &value, const std::wstring &iniNamespace)
{
	ResourceCopyOptionFlags flags = ResourceCopyOptionFlags::None;
	std::wstring text = StripCopyOptions(value, flags);
	constexpr uint32_t complexMask =
		static_cast<uint32_t>(ResourceCopyOptionFlags::CopyDesc) |
		static_cast<uint32_t>(ResourceCopyOptionFlags::SetViewport) |
		static_cast<uint32_t>(ResourceCopyOptionFlags::NoViewCache) |
		static_cast<uint32_t>(ResourceCopyOptionFlags::RawView) |
		static_cast<uint32_t>(ResourceCopyOptionFlags::ReuseUnchanged) |
		static_cast<uint32_t>(ResourceCopyOptionFlags::ResolveMsaa);
	if (static_cast<uint32_t>(flags) & complexMask)
		return {};
	const bool reference = HasCopyOption(flags, ResourceCopyOptionFlags::Reference);
	const bool copy = HasCopyOption(flags, ResourceCopyOptionFlags::Copy);
	const bool unlessNull = HasCopyOption(flags, ResourceCopyOptionFlags::UnlessNull);
	if (reference && copy)
		return {};
	std::wstring target;
	if (!EqualsI(text, L"null")) {
		if (!reference || !StartsWithI(text, L"Resource") || text.find(L"->") != std::wstring::npos)
			return {};
		target = ResolveResourceReference(text, iniNamespace);
	}
	return std::make_shared<const PreparedResourceReference>(PreparedResourceReference{
		IniDocumentText::ToLower(IniDocumentText::Trim(name)), std::move(target), unlessNull});
}


	static bool IsExplicitCommandListSection(const std::wstring &section)
	{
		return MigotoIniCommandListUtils::IsExplicitCommandListSection(section);
	}

	static bool IsCommandListProxySection(const std::wstring &section)
	{
		return StartsWithI(section, L"CommandList") || StartsWithI(section, L"BuiltInCommandList");
	}

static bool ParseVertexBufferTarget(const std::wstring &text, uint32_t *slot)
{
	// Command-list actions preserve out-of-range slots so binding validation
	// can reject the draw. Texture overrides bound their own static entries.
	return MigotoIniCommandListUtils::ParseVertexBufferTarget(text, slot);
}

static bool ParseTargetSlot(const std::wstring &text, size_t start, uint32_t *slot)
{
	return MigotoIniCommandListUtils::ParseUnsignedSuffix(text, start, slot);
}

static bool ParseShaderStagePrefix(
	const std::wstring &text, size_t *prefixLength, CommandListShaderStage *stage)
{
	wchar_t parsedStage = 0;
	if (!MigotoIniCommandListUtils::ParseShaderStagePrefix(text, prefixLength, &parsedStage))
		return false;

	switch (parsedStage) {
	case L'v': *stage = CommandListShaderStage::Vertex;   return true;
	case L'h': *stage = CommandListShaderStage::Hull;     return true;
	case L'd': *stage = CommandListShaderStage::Domain;   return true;
	case L'g': *stage = CommandListShaderStage::Geometry; return true;
	case L'p': *stage = CommandListShaderStage::Pixel;    return true;
	case L'c': *stage = CommandListShaderStage::Compute;  return true;
	default: return false;
	}
}

// Store reads the underlying buffer and can address every DX11 shader stage.
// Other commands retain their own supported operand grammar.
static bool ParseStoreConstantBuffer(const std::wstring &operand, CommandListTarget &target)
{
	const auto text = IniDocumentText::ToLower(IniDocumentText::Trim(operand));
	uint32_t slot;
	if (text.size() < 6 || text.compare(1, 4, L"s-cb") ||
		!ParseTargetSlot(text, 5, &slot) || slot >= 14)
		return false;
	const auto stage = ShaderStageFromInitial(text.front());
	if (stage == CommandListShaderStage::Unknown)
		return false;
	target = {CommandListTargetKind::ConstantBuffer, stage, slot};
	return true;
}

static bool StartsWithTokenI(const std::wstring &value, const wchar_t *prefix)
{
	return MigotoIniCommandListUtils::StartsWithTokenI(value, prefix);
}

	static bool IsVariableAssignmentKey(const std::wstring &value)
	{
		return MigotoIniCommandListUtils::IsVariableAssignmentKey(value);
	}

	static bool IsVariableDeclarationKey(const std::wstring &value)
	{
		return MigotoIniCommandListUtils::IsVariableDeclarationKey(value);
	}

static bool IsPostVariableAssignmentKey(const std::wstring &value)
{
	return MigotoIniCommandListUtils::IsPostVariableAssignmentKey(value);
}

static bool IsLocalVariableAssignmentKey(const std::wstring &value)
{
	return MigotoIniCommandListUtils::IsLocalVariableAssignmentKey(value);
}

static bool IsResourceAssignmentKey(const std::wstring &value)
{
	return MigotoIniCommandListUtils::IsResourceAssignmentKey(value);
}

static bool IsShaderConstantKey(const std::wstring &value)
{
	return MigotoIniCommandListUtils::IsShaderConstantKey(value);
}

static bool IsRenderStateKey(const std::wstring &value)
{
	auto isIndexedRtKey = [&](std::wstring_view prefix) {
		if (!value.starts_with(prefix))
			return false;
		const std::wstring_view tail(value.data() + prefix.size(), value.size() - prefix.size());
		if (tail.size() == 1 && tail[0] >= L'0' && tail[0] <= L'7')
			return true;
		return tail.size() == 3 && tail[0] == L'[' && tail[1] >= L'0' && tail[1] <= L'7' && tail[2] == L']';
	};
	return MigotoIniCommandListUtils::IsRenderStateKey(value) || value == L"od" ||
		value == L"compute_ini_params" || value == L"compute_native_inputs" ||
		value == L"compute_recording_context" || value == L"compute_shared_uavs" ||
		value == L"cache_on_iniparams" ||
		value == L"scope" || value == L"alpha" || value == L"mask" || value == L"front" || value == L"fill" ||
		value == L"sample_mask" || value == L"alpha_to_coverage" || value == L"independent_blend_enable" ||
		value == L"blend_state_merge" || value == L"depth_stencil_state_merge" ||
		value == L"depth" || value == L"stencil" || value == L"sampler" ||
		value == L"flags" || value == L"so_decl" || value == L"stream_output" ||
		value == L"so_stride" || value == L"so_rasterized_stream" ||
		value == L"depth_enable" || value == L"depth_write_mask" ||
		value == L"depth_func" || value == L"depth_clip_enable" || value == L"stencil_enable" ||
		value == L"stencil_read_mask" || value == L"stencil_write_mask" ||
		value == L"stencil_front" || value == L"stencil_back" || value == L"stencil_ref" ||
		value == L"depth_bias" || value == L"depth_bias_clamp" || value == L"slope_scaled_depth_bias" ||
		value == L"multisample_enable" || value == L"antialiased_line_enable" ||
		value == L"scissor_enable" || value == L"rasterizer_state_merge" || value == L"defer" ||
		value == L"ps_epilogue" || value == L"ps_aux_slots" ||
		[&]() {
			if (!value.starts_with(L"ps_aux") || value.size() < 7 || value.size() > 8)
				return false;
			const wchar_t *tail = value.c_str() + 6;
			if (tail[0] == L'0' && tail[1] != L'\0')
				return false;
			for (const wchar_t *p = tail; *p; ++p)
				if (*p < L'0' || *p > L'9') return false;
			return std::wcstoul(tail, nullptr, 10) < 16ul;
		}() ||
		value.starts_with(L"blend_factor[") ||
		isIndexedRtKey(L"blend") || isIndexedRtKey(L"alpha") || isIndexedRtKey(L"mask") ||
		value.starts_with(L"write_mask[") || value.starts_with(L"root_const[");
}

static void AppendRunList(const std::wstring &value, std::vector<std::wstring> *lists);
static std::wstring ResolveCommandListReference(
	const std::wstring &value, const std::wstring &iniNamespace);
static std::wstring ResolveResourceReference(
	const std::wstring &value, const std::wstring &iniNamespace);
static bool ParseDrawArgs(
	const std::wstring &value, uint32_t expectedArgs, CommandListAction *action);
static void ResolveCommandListVector(
	std::vector<std::wstring> *lists, const std::wstring &iniNamespace);

};

inline bool MigotoCommandListParser::ParseTarget(
	const std::wstring &text, CommandListTarget *target, bool allowSourceOnly, bool allowRange)
{
	if (!target)
		return false;
	*target = CommandListTarget();

	const std::wstring trimmed = IniDocumentText::Trim(text);
	if (trimmed.empty())
		return false;

	// Dynamic slot [expr] or slot range [start:end] (DX11 ParseTargetSlotExpression parity).
	const size_t open = trimmed.find(L'[');
	if (open != std::wstring::npos && trimmed.back() == L']') {
		const std::wstring prefix = IniDocumentText::ToLower(trimmed.substr(0, open));
		const std::wstring inner = IniDocumentText::Trim(trimmed.substr(open + 1, trimmed.size() - open - 2));
		if (inner.empty())
			return false;

		CommandListTargetKind dynKind = CommandListTargetKind::Unknown;
		CommandListShaderStage dynStage = CommandListShaderStage::Unknown;
		bool rangeAllowed = false;

		if (prefix == L"o") {
			dynKind = CommandListTargetKind::RenderTarget;
		} else if (prefix == L"o-u") {
			dynKind = CommandListTargetKind::UnorderedAccessView;
			dynStage = CommandListShaderStage::Pixel;
			rangeAllowed = true;
		} else if (prefix == L"vb") {
			dynKind = CommandListTargetKind::VertexBuffer;
		} else if (prefix == L"so") {
			dynKind = CommandListTargetKind::StreamOutput;
		} else {
			size_t prefixLength = 0;
			if (MigotoCommandListParserText::ParseShaderStagePrefix(prefix, &prefixLength, &dynStage)) {
				const std::wstring suffix = prefix.substr(prefixLength);
				if (suffix == L"t") {
					dynKind = CommandListTargetKind::ShaderResource;
					rangeAllowed = true;
				} else if (suffix == L"cb") {
					dynKind = CommandListTargetKind::ConstantBuffer;
					rangeAllowed = true;
				} else if (suffix == L"u" && (dynStage == CommandListShaderStage::Pixel || dynStage == CommandListShaderStage::Compute)) {
					dynKind = CommandListTargetKind::UnorderedAccessView;
					rangeAllowed = true;
				}
			}
		}
		if (dynKind == CommandListTargetKind::Unknown)
			return false;

		const size_t colon = inner.find(L':');
		using Parser = MigotoCommandVmUtils::ExpressionParser;
		if (colon == std::wstring::npos) {
			if (!Parser::ValidSyntax(inner))
				return false;
			target->kind = dynKind;
			target->stage = dynStage;
			target->slotExpression = inner;
			return true;
		}
		if (!allowRange || !rangeAllowed || inner.find(L':', colon + 1) != std::wstring::npos)
			return false;
		const std::wstring startExpr = IniDocumentText::Trim(inner.substr(0, colon));
		const std::wstring endExpr = IniDocumentText::Trim(inner.substr(colon + 1));
		if (startExpr.empty() || endExpr.empty() || !Parser::ValidSyntax(startExpr) || !Parser::ValidSyntax(endExpr))
			return false;
		target->kind = dynKind;
		target->stage = dynStage;
		target->rangeStartExpression = startExpr;
		target->rangeEndExpression = endExpr;
		return true;
	}

	std::wstring value = IniDocumentText::ToLower(trimmed);
	if (value == L"ib") {
		target->kind = CommandListTargetKind::IndexBuffer;
		return true;
	}
	if (value == L"od") {
		target->kind = CommandListTargetKind::DepthStencil;
		return true;
	}
	if (allowSourceOnly) {
		if (value == L"bb" || value == L"r_bb" || value == L"f_bb") {
			target->kind = CommandListTargetKind::BackBuffer;
			if (value == L"r_bb")
				target->slot = static_cast<uint32_t>(DX12BackBufferSelect::Real);
			else if (value == L"f_bb")
				target->slot = static_cast<uint32_t>(DX12BackBufferSelect::Fake);
			else
				target->slot = static_cast<uint32_t>(DX12BackBufferSelect::Active);
			return true;
		}
		if (value == L"iniparams") {
			target->kind = CommandListTargetKind::IniParams;
			return true;
		}
		if (value == L"cursor_mask") {
			target->kind = CommandListTargetKind::CursorMask;
			return true;
		}
		if (value == L"cursor_color") {
			target->kind = CommandListTargetKind::CursorColor;
			return true;
		}
		if (value == L"this") {
			target->kind = CommandListTargetKind::This;
			return true;
		}
	}

	uint32_t slot = 0;
	if (value.size() == 2 && value[0] == L'o' && value[1] >= L'0' && value[1] <= L'7') {
		target->kind = CommandListTargetKind::RenderTarget;
		target->slot = static_cast<uint32_t>(value[1] - L'0');
		return true;
	}
	if (value.rfind(L"o-u", 0) == 0 && MigotoCommandListParserText::ParseTargetSlot(value, 3, &slot)) {
		target->kind = CommandListTargetKind::UnorderedAccessView;
		target->stage = CommandListShaderStage::Pixel;
		target->slot = slot;
		return true;
	}
	if (value.size() == 3 && value[0] == L's' && value[1] == L'o' && value[2] >= L'0' && value[2] <= L'3') {
		target->kind = CommandListTargetKind::StreamOutput;
		target->slot = static_cast<uint32_t>(value[2] - L'0');
		return true;
	}
	if (MigotoCommandListParserText::ParseVertexBufferTarget(value, &slot)) {
		target->kind = CommandListTargetKind::VertexBuffer;
		target->slot = slot;
		return true;
	}

	size_t prefixLength = 0;
	CommandListShaderStage stage = CommandListShaderStage::Unknown;
	if (MigotoCommandListParserText::ParseShaderStagePrefix(value, &prefixLength, &stage)) {
		if (value.rfind(L"cb", prefixLength) == prefixLength &&
		    MigotoCommandListParserText::ParseTargetSlot(value, prefixLength + 2, &slot)) {
			target->kind = CommandListTargetKind::ConstantBuffer;
			target->stage = stage;
			target->slot = slot;
			return true;
		}
		if (value.rfind(L"t", prefixLength) == prefixLength &&
		    MigotoCommandListParserText::ParseTargetSlot(value, prefixLength + 1, &slot)) {
			target->kind = CommandListTargetKind::ShaderResource;
			target->stage = stage;
			target->slot = slot;
			return true;
		}
		if (value.rfind(L"u", prefixLength) == prefixLength &&
		    MigotoCommandListParserText::ParseTargetSlot(value, prefixLength + 1, &slot) &&
		    (stage == CommandListShaderStage::Pixel ||
		     stage == CommandListShaderStage::Compute)) {
			target->kind = CommandListTargetKind::UnorderedAccessView;
			target->stage = stage;
			target->slot = slot;
			return true;
		}
	}
	return false;
}

inline void MigotoCommandListParserText::AppendRunList(const std::wstring &value, std::vector<std::wstring> *lists)
{
	if (!lists)
		return;
	std::wstring list = IniDocumentText::Trim(value);
	if (!list.empty())
		lists->push_back(list);
}

inline std::wstring MigotoCommandListParserText::ResolveCommandListReference(
	const std::wstring &value, const std::wstring &iniNamespace)
{
	std::wstring ref = IniDocumentText::Trim(value);
	if (ref.empty())
		return L"";

	if (MigotoCommandListParserText::IsExplicitCommandListSection(ref)) {
		// Global built-in sections (BuiltInCommandListUnbindAllRenderTargets,
		// BuiltInCustomShaderDisableScissorClipping, etc.) are always registered
		// in the root namespace; never inject the caller's INI namespace.
		if (StartsWithI(ref, L"BuiltInCommandList") || StartsWithI(ref, L"BuiltInCustomShader"))
			return ref;
		if (const wchar_t *prefix = IniDocumentText::MigotoSectionPrefix(ref)) {
			const size_t length = wcslen(prefix);
			if (ref.size() > length && ref[length] == L'\\')
				return ref;
		}
		return IniDocumentText::MakeNamespacedSectionName(ref, iniNamespace);
	}
	return IniDocumentText::ResolveNamespacedSectionReference(ref, L"CommandList", iniNamespace);
}

inline std::wstring MigotoCommandListParserText::ResolveResourceReference(
	const std::wstring &value, const std::wstring &iniNamespace)
{
	// "ref X" is the DX11 reference spelling: namespace resolution must see
	// the bare name, and the prefix is re-applied for the runtime throat
	// (which strips it again before the loaded-resource lookup).
	const std::wstring trimmed = IniDocumentText::Trim(value);
	if (!_wcsicmp(trimmed.c_str(), L"null"))
		return L"null";
	if (trimmed.size() > 4 &&
	    IniDocumentText::ToLower(trimmed.substr(0, 4)) == L"ref ") {
		const auto source = IniDocumentText::Trim(trimmed.substr(4));
		if (!_wcsicmp(source.c_str(), L"null"))
			return L"null";
		return L"ref " + IniDocumentText::ResolveNamespacedSectionReference(source, L"Resource", iniNamespace);
	}
	return IniDocumentText::ResolveNamespacedSectionReference(value, L"Resource", iniNamespace);
}

inline bool MigotoCommandListParserText::ParseDrawArgs(
	const std::wstring &value, uint32_t expectedArgs, CommandListAction *action)
{
	if (!action || expectedArgs > 5)
		return false;

	const bool parsed = migoto::VisitDrawArguments(value, expectedArgs,
		[&](size_t index, std::wstring_view argument) {
			std::wstring token = IniDocumentText::Trim(std::wstring(argument));
			if (token.empty())
				return false;

			wchar_t *end = nullptr;
			errno = 0;
			const long long literal = std::wcstoll(token.c_str(), &end, 0);
			if (*end == L'\0') {
				const bool baseVertex = action->IsBaseVertexArgument(index, expectedArgs);
				// Three-argument drawindexed also accepts the original unsigned base-vertex bit pattern.
				const long long maximum = baseVertex && expectedArgs == 5 ? INT32_MAX : static_cast<long long>(UINT32_MAX);
				if (action->kind == CommandListActionKind::Dispatch && literal > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
					return false;
				if (errno == ERANGE || literal < (baseVertex ? INT32_MIN : 0) ||
					literal > maximum)
					return false;
				action->args[index] = static_cast<uint32_t>(literal);
			} else {
				if (!MigotoCommandVmUtils::ExpressionParser::ValidSyntax(token))
					return false;
				action->drawExpressions.emplace_back(static_cast<uint32_t>(index), std::move(token));
			}
			return true;
		});
	if (!parsed)
		return false;
	action->argCount = expectedArgs;
	return true;
}

inline bool MigotoCommandListParser::ParseActionFromRawLine(
	const std::wstring &rawLine, CommandListAction *action)
{
	if (!action)
		return false;

	std::wstring trimmed = IniDocumentText::Trim(rawLine);
	std::wstring lower = IniDocumentText::ToLower(trimmed);
	if (lower.empty())
		return false;

	CommandListActionPhase rawPhase = CommandListActionPhase::Default;
	if (lower.starts_with(L"pre ")) {
		rawPhase = CommandListActionPhase::PreOnly;
		trimmed = IniDocumentText::Trim(trimmed.substr(4));
		lower = IniDocumentText::ToLower(trimmed);
	} else if (lower.starts_with(L"post ")) {
		rawPhase = CommandListActionPhase::PostOnly;
		trimmed = IniDocumentText::Trim(trimmed.substr(5));
		lower = IniDocumentText::ToLower(trimmed);
	}
	if (lower.empty())
		return false;

	if (rawPhase == CommandListActionPhase::Default &&
	    MigotoIniCommandListUtils::IsControlFlowRawLine(lower)) {
		action->kind = CommandListActionKind::ControlFlow;
		action->phase = CommandListActionPhase::Default;
		action->key = lower;
		action->rawLine = trimmed;
		return true;
	}

	if (lower == L"drawauto") {
		action->kind = CommandListActionKind::DrawAutoStreamOut;
		action->phase = rawPhase;
		action->key = lower;
		action->rawLine = trimmed;
		return true;
	}

	if (MigotoCommandListParserText::IsLocalVariableAssignmentKey(lower)) {
		action->kind = CommandListActionKind::LocalVariableAssignment;
		action->phase = rawPhase;
		action->key = lower;
		action->rawLine = trimmed;
		return true;
	}

	if (rawPhase == CommandListActionPhase::Default &&
	    MigotoCommandListParserText::IsVariableDeclarationKey(lower)) {
		action->kind = CommandListActionKind::VariableAssignment;
		action->phase = CommandListActionPhase::Default;
		action->key = lower;
		action->rawLine = trimmed;
		return true;
	}

	return false;
}

inline bool ParseInputLayoutCommand(const std::wstring &key, const std::wstring &value, CommandListAction *action)
{
	const auto arrow = key.find(L"->");
	const auto open = key.find(L'(', arrow);
	uint32_t slot;
	if (open == std::wstring::npos || key.back() != L')' ||
		!MigotoIniCommandListUtils::ParseVertexBufferTarget(key.substr(0, arrow), &slot) || slot >= 32)
		return false;
	const auto operation = IniDocumentText::Trim(key.substr(arrow + 2, open - arrow - 2));
	InputLayoutCommand command;
	if (operation == L"elementformat") {
		const auto format = ParseFormatString(value.c_str(), true);
		if (format == DXGI_FORMAT_UNKNOWN || format == static_cast<DXGI_FORMAT>(-1))
			return false;
		command.element.replace.format = format;
	} else if (operation == L"elementoffset") {
		wchar_t *end = nullptr;
		const double offset = std::wcstod(value.c_str(), &end);
		if (end == value.c_str() || *end || !migoto::IsInputLayoutIndex(offset))
			return false;
		command.element.replace.aligned_byte_offset = static_cast<UINT>(offset);
	} else {
		return false;
	}

	const auto comma = key.find(L',', open + 1);
	if (comma == std::wstring::npos)
		return false;
	auto semantic = IniDocumentText::Trim(key.substr(open + 1, comma - open - 1));
	if (semantic.size() >= 2 && semantic.front() == L'"' && semantic.back() == L'"')
		semantic = semantic.substr(1, semantic.size() - 2);
	if (!migoto::SetInputLayoutSemantic(semantic, command.element.match.semantic_name))
		return false;
	command.indexExpression = IniDocumentText::Trim(key.substr(comma + 1, key.size() - comma - 2));
	if (command.indexExpression.empty() || !MigotoCommandVmUtils::ExpressionParser::ValidSyntax(command.indexExpression))
		return false;
	command.element.match.input_slot = slot;
	action->kind = CommandListActionKind::SetInputLayoutElement;
	action->inputLayout = std::make_shared<const InputLayoutCommand>(std::move(command));
	return true;
}

inline bool ParseTexturePoolOperand(const std::wstring &text, const std::wstring &iniNamespace, TexturePoolOperand &operand,
	const IniDocument *ini, bool destination = false);

struct TextureMatchCommand
{
	std::wstring filterName;
	std::wstring resourceName;
	std::optional<TexturePoolOperand> matchPool;
};

struct ResourceFilterMetadata
{
	uint32_t format = 0; // DXGI_FORMAT_UNKNOWN
	bool formatValid = true;
	uint64_t dhash = 0;
	bool dhashSet = false;
	float confidence = 0.75f;
};

struct RuntimeResourceFilter
{
	std::wstring name;
	ResourceFilterMetadata metadata;
	bool empty = true;
	std::shared_ptr<RuntimeResourceFilter> source;

	const RuntimeResourceFilter &Resolve() const
	{
		const RuntimeResourceFilter *current = this;
		size_t hops = 0;
		while (current->source && hops < 64) {
			current = current->source.get();
			++hops;
		}
		return *current;
	}

	bool SetSource(const std::shared_ptr<RuntimeResourceFilter> &filter)
	{
		auto root = filter;
		size_t hops = 0;
		while (root && root->source && hops < 64) {
			root = root->source;
			++hops;
		}
		if (root.get() == this)
			return false;
		source = std::move(root);
		return true;
	}
};

using ResourceFilterMap = std::unordered_map<std::wstring, std::shared_ptr<RuntimeResourceFilter>>;

inline std::shared_ptr<RuntimeResourceFilter> FindResourceFilterInMap(
	const ResourceFilterMap &filters, std::wstring_view name, std::wstring_view iniNamespace)
{
	if (name.size() <= 6 || _wcsnicmp(name.data(), L"filter", 6) != 0)
		return {};
	const std::wstring lowered = IniDocumentText::ToLower(std::wstring(name));
	if (!iniNamespace.empty() && lowered[6] != L'\\') {
		const std::wstring scoped = L"filter\\" + IniDocumentText::ToLower(std::wstring(iniNamespace)) + L"\\" + lowered.substr(6);
		if (const auto it = filters.find(scoped); it != filters.end())
			return it->second;
	}
	const auto it = filters.find(lowered);
	return it == filters.end() ? nullptr : it->second;
}

inline int ClassifyTextureSnapshotRunTarget(const std::wstring &value)
{
	const std::wstring lower = IniDocumentText::ToLower(IniDocumentText::Trim(value));
	if (lower == L"snapshotinitialtextures" || lower == L"snapshotoriginaltextures")
		return 1;
	if (lower == L"restoreinitialtextures")
		return 2;
	if (lower == L"restoreoriginaltextures")
		return 3;
	return 0;
}

inline bool ParseFilterReferenceAction(const std::wstring &rawKey, const std::wstring &value,
	CommandListAction &action)
{
	if (rawKey.size() <= 6 || _wcsnicmp(rawKey.c_str(), L"filter", 6) != 0)
		return false;
	std::vector<std::wstring> tokens;
	size_t i = 0;
	while (i < value.size()) {
		while (i < value.size() && iswspace(value[i]))
			++i;
		if (i >= value.size())
			break;
		const size_t start = i;
		while (i < value.size() && !iswspace(value[i]))
			++i;
		tokens.push_back(value.substr(start, i - start));
	}
	if (tokens.empty() || tokens.size() > 2)
		return false;
	std::wstring sourceToken;
	if (tokens.size() == 1) {
		sourceToken = tokens[0];
	} else if (MigotoCommandListParserText::EqualsI(tokens[0], L"ref") ||
		MigotoCommandListParserText::EqualsI(tokens[0], L"reference")) {
		sourceToken = tokens[1];
	} else if (MigotoCommandListParserText::EqualsI(tokens[1], L"ref") ||
		MigotoCommandListParserText::EqualsI(tokens[1], L"reference")) {
		sourceToken = tokens[0];
	} else {
		return false;
	}
	const bool isNull = MigotoCommandListParserText::EqualsI(sourceToken, L"null");
	if (!isNull && (sourceToken.size() <= 6 || _wcsnicmp(sourceToken.c_str(), L"filter", 6) != 0))
		return false;
	action.kind = CommandListActionKind::SetFilterReference;
	action.key = IniDocumentText::ToLower(rawKey);
	action.resource = isNull ? L"" : IniDocumentText::ToLower(sourceToken);
	return true;
}

inline bool ParseTextureMatchRhs(const std::wstring &value, const std::wstring &iniNamespace,
	CommandListAction &action, const IniDocument *ini)
{
	ResourceCopyOptionFlags slotCopyFlags = ResourceCopyOptionFlags::None;
	std::wstring rhs = MigotoCommandListParserText::StripCopyOptions(value, slotCopyFlags);
	if (HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::ReuseUnchanged) || rhs.empty())
		return false;
	action.copyOptions = slotCopyFlags;
	if (HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::UnlessNull))
		action.preserveSrvOnNull = true;
	if (MigotoCommandListParserText::StartsWithI(rhs, L"Pool")) {
		TexturePoolOperand poolOp;
		if (!ParseTexturePoolOperand(rhs, iniNamespace, poolOp, ini, false) ||
			poolOp.allSlots || !poolOp.rangeEnd.empty())
			return false;
		TexturePoolReference ref;
		ref.source = std::move(poolOp);
		ref.isCopy = HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::Copy);
		ref.isCopyDesc = HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::CopyDesc);
		ref.unlessNull = HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::UnlessNull);
		action.poolReference = std::make_shared<const TexturePoolReference>(std::move(ref));
		action.resource.clear();
		return true;
	}
	if (!MigotoCommandListParserText::EqualsI(rhs, L"null") &&
		!MigotoCommandListParserText::StartsWithI(rhs, L"Resource")) {
		CommandListTarget srcTarget;
		if (MigotoCommandListParser::ParseTarget(rhs, &srcTarget, true, false)) {
			action.sourceTarget = std::move(srcTarget);
			action.sourceCopy = HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::Copy);
			action.resource.clear();
			return true;
		}
		return false;
	}
	action.resource = rhs;
	return true;
}

inline bool SplitDumpRegionSuffix(const std::wstring &targetExpr, std::wstring &outBase,
	bool &outHasRegion, std::wstring &outOffsetExpr, std::wstring &outSizeExpr);

inline bool ParseNamedUavClear(const std::wstring &value, const std::wstring &iniNamespace, CommandListAction &action,
	const IniDocument *ini = nullptr)
{
	ClearCommandSpec spec;
	std::vector<std::wstring> tokens;
	{
		size_t i = 0;
		while (i < value.size()) {
			while (i < value.size() && iswspace(value[i]))
				++i;
			if (i >= value.size())
				break;
			const size_t start = i;
			int bracketDepth = 0;
			int parenDepth = 0;
			while (i < value.size()) {
				const wchar_t ch = value[i];
				if (ch == L'[') ++bracketDepth;
				else if (ch == L']' && bracketDepth > 0) --bracketDepth;
				else if (ch == L'(') ++parenDepth;
				else if (ch == L')' && parenDepth > 0) --parenDepth;
				else if (iswspace(ch) && bracketDepth == 0 && parenDepth == 0)
					break;
				++i;
			}
			tokens.push_back(value.substr(start, i - start));
		}
	}
	unsigned count = 0;
	bool hasTarget = false;
	for (const auto &token : tokens) {
		if (token.empty())
			continue;
		if (!hasTarget) {
			std::wstring baseToken;
			bool hasRegion = false;
			std::wstring regionOff, regionSize;
			if (!SplitDumpRegionSuffix(token, baseToken, hasRegion, regionOff, regionSize))
				return false;
			if (MigotoIniCommandListUtils::IsResourceAssignmentKey(baseToken)) {
				action.resource = baseToken;
				spec.hasRegion = hasRegion;
				spec.regionOffsetExpr = std::move(regionOff);
				spec.regionSizeExpr = std::move(regionSize);
				hasTarget = true;
				continue;
			}
			if (MigotoCommandListParserText::EqualsI(baseToken, L"this")) {
				action.target = CommandListTarget();
				action.target.kind = CommandListTargetKind::This;
				spec.hasRegion = hasRegion;
				spec.regionOffsetExpr = std::move(regionOff);
				spec.regionSizeExpr = std::move(regionSize);
				hasTarget = true;
				continue;
			}
			if (MigotoCommandListParserText::StartsWithI(baseToken, L"Pool")) {
				TexturePoolOperand poolOp;
				if (ParseTexturePoolOperand(baseToken, iniNamespace, poolOp, ini, false) &&
					!poolOp.allSlots && poolOp.rangeEnd.empty()) {
					TexturePoolReference ref;
					ref.destination = std::move(poolOp);
					action.poolReference = std::make_shared<const TexturePoolReference>(std::move(ref));
					spec.hasRegion = hasRegion;
					spec.regionOffsetExpr = std::move(regionOff);
					spec.regionSizeExpr = std::move(regionSize);
					hasTarget = true;
					continue;
				}
			}
			CommandListTarget parsedTarget;
			if (MigotoCommandListParser::ParseTarget(baseToken, &parsedTarget, true, false) &&
				(parsedTarget.kind == CommandListTargetKind::RenderTarget ||
				 parsedTarget.kind == CommandListTargetKind::DepthStencil ||
				 parsedTarget.kind == CommandListTargetKind::BackBuffer ||
				 parsedTarget.kind == CommandListTargetKind::UnorderedAccessView ||
				 parsedTarget.kind == CommandListTargetKind::ShaderResource ||
				 parsedTarget.kind == CommandListTargetKind::VertexBuffer ||
				 parsedTarget.kind == CommandListTargetKind::IndexBuffer ||
				 parsedTarget.kind == CommandListTargetKind::StreamOutput ||
				 parsedTarget.kind == CommandListTargetKind::ConstantBuffer)) {
				action.target = std::move(parsedTarget);
				spec.hasRegion = hasRegion;
				spec.regionOffsetExpr = std::move(regionOff);
				spec.regionSizeExpr = std::move(regionSize);
				hasTarget = true;
				continue;
			}
		}
		if (count < 4 && migoto::ReadClearValue(token, spec.values.floating[count], spec.values.integer[count], spec.values.useInteger)) {
			++count;
		} else if (!_wcsicmp(token.c_str(), L"int")) {
			spec.values.useInteger = true;
		} else if (!_wcsicmp(token.c_str(), L"depth")) {
			spec.clearDepth = true;
		} else if (!_wcsicmp(token.c_str(), L"stencil")) {
			spec.clearStencil = true;
		} else {
			return false;
		}
	}
	if (!hasTarget)
		return false;
	// DX11 DSV clear convention: capture depth/stencil before FinishClearValues propagates channels.
	spec.dsvDepth = spec.values.floating[0];
	spec.dsvStencil = static_cast<uint8_t>((spec.clearStencil && !spec.clearDepth ? spec.values.integer[0] : spec.values.integer[1]) & 0xFFu);
	migoto::FinishClearValues(count, spec.values.floating, spec.values.integer);
	action.clearValues = std::make_shared<const migoto::UavClearValues>(spec.values);
	action.clearSpec = std::make_shared<const ClearCommandSpec>(spec);
	action.kind = CommandListActionKind::ClearUav;
	return true;
}

inline std::wstring SanitizeDumpLabel(std::wstring label)
{
	for (auto &ch : label) {
		if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch))
			ch = L'_';
	}
	return label;
}

inline bool SplitDumpRegionSuffix(const std::wstring &targetExpr, std::wstring &outBase,
	bool &outHasRegion, std::wstring &outOffsetExpr, std::wstring &outSizeExpr)
{
	outHasRegion = false;
	outOffsetExpr.clear();
	outSizeExpr.clear();
	size_t arrowPos = std::wstring::npos;
	int parenDepth = 0;
	int bracketDepth = 0;
	for (size_t i = 0; i + 1 < targetExpr.size(); ++i) {
		const wchar_t ch = targetExpr[i];
		if (ch == L'(') ++parenDepth;
		else if (ch == L')' && parenDepth > 0) --parenDepth;
		else if (ch == L'[') ++bracketDepth;
		else if (ch == L']' && bracketDepth > 0) --bracketDepth;
		else if (parenDepth == 0 && bracketDepth == 0 && ch == L'-' && targetExpr[i + 1] == L'>') {
			arrowPos = i;
			break;
		}
	}
	if (arrowPos == std::wstring::npos) {
		outBase = IniDocumentText::Trim(targetExpr);
		return !outBase.empty();
	}
	outBase = IniDocumentText::Trim(targetExpr.substr(0, arrowPos));
	const std::wstring suffix = IniDocumentText::Trim(targetExpr.substr(arrowPos));
	if (outBase.empty() || !MigotoIniCommandListUtils::StartsWithI(suffix, L"->region(") || suffix.back() != L')')
		return false;
	const std::wstring args = suffix.substr(9, suffix.size() - 10);
	size_t comma = std::wstring::npos;
	int argParens = 0;
	int argBrackets = 0;
	for (size_t i = 0; i < args.size(); ++i) {
		const wchar_t ch = args[i];
		if (ch == L'(') ++argParens;
		else if (ch == L')' && argParens > 0) --argParens;
		else if (ch == L'[') ++argBrackets;
		else if (ch == L']' && argBrackets > 0) --argBrackets;
		else if (ch == L',' && argParens == 0 && argBrackets == 0) {
			comma = i;
			break;
		}
	}
	if (comma == std::wstring::npos)
		return false;
	outOffsetExpr = IniDocumentText::Trim(args.substr(0, comma));
	outSizeExpr = IniDocumentText::Trim(args.substr(comma + 1));
	using Parser = MigotoCommandVmUtils::ExpressionParser;
	if (outOffsetExpr.empty() || outSizeExpr.empty() ||
		!Parser::ValidSyntax(outOffsetExpr) || !Parser::ValidSyntax(outSizeExpr))
		return false;
	outHasRegion = true;
	return true;
}

inline bool HasTopLevelWhitespace(const std::wstring &text)
{
	int parenDepth = 0;
	int bracketDepth = 0;
	for (wchar_t ch : text) {
		if (ch == L'(') ++parenDepth;
		else if (ch == L')' && parenDepth > 0) --parenDepth;
		else if (ch == L'[') ++bracketDepth;
		else if (ch == L']' && bracketDepth > 0) --bracketDepth;
		else if (parenDepth == 0 && bracketDepth == 0 && (ch == L' ' || ch == L'\t'))
			return true;
	}
	return false;
}

inline bool ParseNamedResourceDump(const std::wstring &value, const std::wstring &section,
	const std::wstring &iniNamespace, CommandListAction &action)
{
	if (section.empty())
		return false;
	NamedResourceDump dump;
	dump.sectionName = section;
	for (size_t pos = value.find_first_not_of(L" \t"); pos != std::wstring::npos;) {
		const auto end = value.find_first_of(L" \t", pos);
		const auto option = IniDocumentText::ToLower(value.substr(pos, end - pos));
		bool matchedOption = false;
		unsigned optionBits = 0;
		for (const auto &[name, flag] : FrameAnalysisOptionNames) {
			if (name && option == name) {
				optionBits = DX12AnalysisOptions::Bits(flag);
				matchedOption = true;
				break;
			}
		}
		if (matchedOption && end != std::wstring::npos) {
			dump.formats |= (optionBits & DX12AnalysisOptions::Supported);
			pos = value.find_first_not_of(L" \t", end);
			continue;
		}
		const std::wstring targetExpr = IniDocumentText::Trim(value.substr(pos));
		if (targetExpr.empty() || HasTopLevelWhitespace(targetExpr))
			return false;
		std::wstring baseTarget;
		if (!SplitDumpRegionSuffix(targetExpr, baseTarget, dump.hasRegion, dump.regionOffsetExpr, dump.regionSizeExpr))
			return false;
		const std::wstring baseLower = IniDocumentText::ToLower(baseTarget);
		if (MigotoIniCommandListUtils::IsResourceAssignmentKey(baseLower)) {
			dump.targetKind = DumpTargetKind::NamedResource;
			action.resource = MigotoCommandListParserText::ResolveResourceReference(baseTarget, iniNamespace);
		} else if (baseLower == L"this") {
			dump.targetKind = DumpTargetKind::PipelineSlot;
			dump.slotTarget = CommandListTarget();
			dump.slotTarget.kind = CommandListTargetKind::This;
			action.resource.clear();
		} else if (MigotoCommandListParserText::StartsWithI(baseTarget, L"Pool") &&
			baseTarget.find(L'[') != std::wstring::npos && baseTarget.back() == L']') {
			const size_t open = baseTarget.find(L'[');
			const std::wstring poolStem = IniDocumentText::Trim(baseTarget.substr(0, open));
			const std::wstring inner = IniDocumentText::Trim(baseTarget.substr(open + 1, baseTarget.size() - open - 2));
			if (poolStem.size() <= 4 || inner.empty())
				return false;
			dump.targetKind = DumpTargetKind::PoolSlot;
			dump.poolOperand.name = IniDocumentText::ToLower(poolStem);
			dump.poolOperand.scopedPool = IniDocumentText::ToLower(
				IniDocumentText::ResolveNamespacedSectionReference(poolStem, L"Pool", iniNamespace));
			const size_t colon = inner.find(L':');
			using Parser = MigotoCommandVmUtils::ExpressionParser;
			if (colon != std::wstring::npos) {
				dump.poolOperand.index = IniDocumentText::Trim(inner.substr(0, colon));
				dump.poolOperand.rangeEnd = IniDocumentText::Trim(inner.substr(colon + 1));
				if (dump.poolOperand.index.empty() || dump.poolOperand.rangeEnd.empty() ||
					!Parser::ValidSyntax(dump.poolOperand.index) || !Parser::ValidSyntax(dump.poolOperand.rangeEnd))
					return false;
			} else {
				dump.poolOperand.index = inner;
				if (!Parser::ValidSyntax(dump.poolOperand.index))
					return false;
			}
			action.resource.clear();
		} else if (MigotoCommandListParser::ParseTarget(baseTarget, &dump.slotTarget, true, true)) {
			dump.targetKind = DumpTargetKind::PipelineSlot;
			action.resource.clear();
		} else {
			return false;
		}
		dump.formats = migoto::DefaultFrameAnalysisFormats(dump.formats, false, FrameAnalysisOptions::FMT_2D_DDS);
		dump.label = SanitizeDumpLabel(L"[" + section + L"]-" + targetExpr);
		action.dump = std::make_shared<const NamedResourceDump>(std::move(dump));
		action.kind = CommandListActionKind::DumpResource;
		return true;
	}
	return false;
}

inline bool ParseTexturePoolOperand(const std::wstring &text, const std::wstring &iniNamespace, TexturePoolOperand &operand,
	const IniDocument *ini, bool destination)
{
	using Text = MigotoCommandListParserText;
	if (Text::IsResourceAssignmentKey(text)) {
		operand.name = Text::ResolveResourceReference(text, iniNamespace);
		return true;
	}
	const auto open = text.find(L'[');
	if (!Text::StartsWithI(text, L"Pool") || open == text.npos || text.back() != L']')
		return false;
	operand.name = IniDocumentText::ToLower(text.substr(0, open));
	operand.scopedPool = IniDocumentText::ToLower(IniDocumentText::ResolveNamespacedSectionReference(
		text.substr(0, open), L"Pool", iniNamespace));
	auto index = text.substr(open + 1, text.size() - open - 2);
	if (ini) {
		const auto *pool = ini->FindSection(operand.scopedPool.c_str());
		if (!pool || !pool->fileTexturePool)
			pool = ini->FindSection(operand.name.c_str());
		if (index == L"*") {
			operand.allSlots = destination && pool && pool->fileTexturePool.has_value();
			return operand.allSlots;
		}
		const auto colon = index.find(L':');
		if (colon != index.npos) {
			if (!pool || !pool->fileTexturePool)
				return false;
			operand.index = IniDocumentText::Trim(index.substr(0, colon));
			operand.rangeEnd = IniDocumentText::Trim(index.substr(colon + 1));
			using Parser = MigotoCommandVmUtils::ExpressionParser;
			return !operand.index.empty() && !operand.rangeEnd.empty() &&
				Parser::ValidSyntax(operand.index) && Parser::ValidSyntax(operand.rangeEnd);
		}
		if (pool && pool->fileTexturePool && pool->fileTexturePool->staticDestinations) {
			float literal;
			if (!migoto::ReadIniFloatLiteral(index.c_str(), literal))
				return false;
			operand.staticSlot = migoto::RingPoolSlot(literal, pool->fileTexturePool->size);
			if (destination && operand.staticSlot)
				pool->fileTexturePool->staticDestinations->insert(*operand.staticSlot);
			return operand.staticSlot.has_value();
		}
	}
	operand.index = IniDocumentText::Trim(index);
	return !operand.index.empty() && MigotoCommandVmUtils::ExpressionParser::ValidSyntax(operand.index);
}

inline bool ParseWholePoolName(const std::wstring &text, const std::wstring &iniNamespace, TexturePoolOperand &operand)
{
	using Text = MigotoCommandListParserText;
	const std::wstring trimmed = IniDocumentText::Trim(text);
	if (!Text::StartsWithI(trimmed, L"Pool") || trimmed.size() <= 4 || trimmed.find(L'[') != std::wstring::npos)
		return false;
	operand = {};
	operand.name = IniDocumentText::ToLower(trimmed);
	operand.scopedPool = IniDocumentText::ToLower(IniDocumentText::ResolveNamespacedSectionReference(
		trimmed, L"Pool", iniNamespace));
	return true;
}

inline bool ParseTexturePoolReference(const std::wstring &key, const ResourceReferenceOptions &options, const std::wstring &iniNamespace,
	CommandListAction &action, const IniDocument *ini, const std::wstring &rawValue = {})
{
	using Text = MigotoCommandListParserText;
	ResourceCopyOptionFlags copyFlags = ResourceCopyOptionFlags::None;
	const std::wstring strippedSource = rawValue.empty() ? options.source : Text::StripCopyOptions(rawValue, copyFlags);
	const bool hasRefOpt = options.reference || HasCopyOption(copyFlags, ResourceCopyOptionFlags::Reference);
	const bool hasCopyDescOpt = HasCopyOption(copyFlags, ResourceCopyOptionFlags::CopyDesc);
	const bool hasResolveMsaaOpt = HasCopyOption(copyFlags, ResourceCopyOptionFlags::ResolveMsaa);
	const bool hasCopyOpt = HasCopyOption(copyFlags, ResourceCopyOptionFlags::Copy) || (!hasRefOpt && !hasCopyDescOpt && !hasResolveMsaaOpt);
	const bool unlessNull = options.unlessNull || HasCopyOption(copyFlags, ResourceCopyOptionFlags::UnlessNull);

	// DX11 defaults whole-pool assignments to a proxy, unlike indexed slot copies.
	if (Text::StartsWithI(key, L"Pool") && key.find(L'[') == std::wstring::npos) {
		TexturePoolReference reference;
		if (!ParseWholePoolName(key, iniNamespace, reference.destination))
			return false;
		if (Text::EqualsI(strippedSource, L"null")) {
			reference.directive = PoolDirectiveKind::ResetPool;
		} else {
			if (HasCopyOption(copyFlags, ResourceCopyOptionFlags::Copy | ResourceCopyOptionFlags::ResolveMsaa |
					ResourceCopyOptionFlags::ReuseUnchanged) ||
				!ParseWholePoolName(strippedSource, iniNamespace, reference.source))
				return false;
			if (hasCopyDescOpt) {
				reference.directive = PoolDirectiveKind::CopyMetadata;
				reference.isCopyDesc = true;
			} else {
				copyFlags |= ResourceCopyOptionFlags::Reference;
				reference.directive = PoolDirectiveKind::SetProxy;
			}
		}
		action.kind = CommandListActionKind::ResourceAssignment;
		action.resource = key;
		action.copyOptions = copyFlags;
		action.poolReference = std::make_shared<const TexturePoolReference>(std::move(reference));
		return true;
	}

	TexturePoolReference reference;
	reference.unlessNull = unlessNull;
	reference.isCopy = !hasRefOpt && !hasCopyDescOpt && !hasResolveMsaaOpt && !Text::EqualsI(strippedSource, L"null");
	reference.isCopyDesc = hasCopyDescOpt;
	reference.isResolveMsaa = hasResolveMsaaOpt;
	if (!ParseTexturePoolOperand(key, iniNamespace, reference.destination, ini, true))
		return false;
	if (!Text::EqualsI(strippedSource, L"null")) {
		if (ParseTexturePoolOperand(strippedSource, iniNamespace, reference.source, ini)) {
			if (reference.destination.rangeEnd.empty() != reference.source.rangeEnd.empty())
				return false;
			if (!hasRefOpt && !hasCopyDescOpt && !hasResolveMsaaOpt)
				reference.isCopy = true;
		} else {
			// Allow PoolName[a:b] = [ref|copy] ps-t[0:2] or PoolName[$i] = [ref|copy|copy_desc|resolve_msaa] ps-t[$j] / o0 / vb0 / bb / etc.
			CommandListTarget srcTarget;
			if (!MigotoCommandListParser::ParseTarget(strippedSource, &srcTarget, true, true))
				return false;
			if (!reference.destination.rangeEnd.empty() && !srcTarget.IsRange())
				return false;
			if (reference.destination.rangeEnd.empty() && srcTarget.IsRange())
				return false;
			action.sourceTarget = std::move(srcTarget);
			action.sourceCopy = hasCopyOpt || hasCopyDescOpt || hasResolveMsaaOpt;
		}
	} else if (!reference.destination.rangeEnd.empty()) {
		return false;
	}
	action.kind = CommandListActionKind::ResourceAssignment;
	action.resource = key;
	action.copyOptions = copyFlags;
	action.poolReference = std::make_shared<const TexturePoolReference>(std::move(reference));
	return true;
}

inline size_t FindTopLevelComma(const std::wstring &text)
{
	int parenDepth = 0;
	int bracketDepth = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		const wchar_t ch = text[i];
		if (ch == L'(') {
			++parenDepth;
		} else if (ch == L')') {
			if (parenDepth > 0)
				--parenDepth;
		} else if (ch == L'[') {
			++bracketDepth;
		} else if (ch == L']') {
			if (bracketDepth > 0)
				--bracketDepth;
		} else if (ch == L',' && parenDepth == 0 && bracketDepth == 0) {
			return i;
		}
	}
	return std::wstring::npos;
}

inline bool ParseBufferRegionCopy(const std::wstring &value, size_t member, const std::wstring &iniNamespace,
	CommandListAction &action, bool targetIsSlot = false, const IniDocument *ini = nullptr,
	const std::wstring *destKey = nullptr)
{
	ResourceCopyOptionFlags options = ResourceCopyOptionFlags::None;
	std::wstring stripped = MigotoCommandListParserText::StripCopyOptions(value, options);
	const size_t strippedMember = stripped.find(L"->");
	if (strippedMember == std::wstring::npos || _wcsnicmp(stripped.c_str() + strippedMember, L"->region", 8) != 0)
		return false;
	if (HasCopyOption(options, ResourceCopyOptionFlags::ReuseUnchanged))
		return false;
	if (HasCopyOption(options, ResourceCopyOptionFlags::Copy) && HasCopyOption(options, ResourceCopyOptionFlags::Reference))
		return false;
	auto source = IniDocumentText::Trim(stripped.substr(0, strippedMember));
	auto suffix = IniDocumentText::Trim(stripped.substr(strippedMember));
	if (!MigotoIniCommandListUtils::StartsWithI(suffix, L"->region(") || suffix.back() != L')')
		return false;
	const auto arguments = suffix.substr(9, suffix.size() - 10);
	const auto comma = FindTopLevelComma(arguments);
	if (comma == std::wstring::npos)
		return false;

	BufferRegionCopy region;
	if (!targetIsSlot && destKey && MigotoCommandListParserText::StartsWithI(*destKey, L"Pool")) {
		TexturePoolOperand dstOp;
		if (!ParseTexturePoolOperand(*destKey, iniNamespace, dstOp, ini, true) ||
			dstOp.allSlots || !dstOp.rangeEnd.empty())
			return false;
		region.destPool = std::move(dstOp);
	}

	CommandListTarget srcTarget;
	if (MigotoIniCommandListUtils::IsResourceAssignmentKey(source)) {
		source = MigotoCommandListParserText::ResolveResourceReference(source, iniNamespace);
	} else if (MigotoCommandListParserText::StartsWithI(source, L"Pool")) {
		TexturePoolOperand srcOp;
		if (!ParseTexturePoolOperand(source, iniNamespace, srcOp, ini, false) ||
			srcOp.allSlots || !srcOp.rangeEnd.empty())
			return false;
		region.sourcePool = std::move(srcOp);
		source.clear();
	} else if (MigotoCommandListParserText::EqualsI(source, L"this")) {
		srcTarget.kind = CommandListTargetKind::This;
		if (!targetIsSlot)
			action.target = srcTarget;
		source.clear();
	} else if (MigotoCommandListParser::ParseTarget(source, &srcTarget, false, false) &&
		(srcTarget.kind == CommandListTargetKind::IndexBuffer ||
		 srcTarget.kind == CommandListTargetKind::VertexBuffer ||
		 srcTarget.kind == CommandListTargetKind::ConstantBuffer ||
		 srcTarget.kind == CommandListTargetKind::ShaderResource ||
		 srcTarget.kind == CommandListTargetKind::UnorderedAccessView ||
		 srcTarget.kind == CommandListTargetKind::StreamOutput)) {
		if (srcTarget.kind == CommandListTargetKind::VertexBuffer && !srcTarget.IsDynamicSlot() &&
			srcTarget.slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
			return false;
		if (!targetIsSlot)
			action.target = srcTarget;
		source.clear();
	} else {
		return false;
	}
	if (!HasCopyOption(options, ResourceCopyOptionFlags::Copy) &&
		!HasCopyOption(options, ResourceCopyOptionFlags::CopyDesc) &&
		!HasCopyOption(options, ResourceCopyOptionFlags::Reference)) {
		// DX11 default: copying into a named Resource or Pool defaults to copy; binding into a pipeline slot defaults to ref.
		options |= targetIsSlot ? ResourceCopyOptionFlags::Reference : ResourceCopyOptionFlags::Copy;
	}
	region.source = std::move(source);
	region.offset = IniDocumentText::Trim(arguments.substr(0, comma));
	region.length = IniDocumentText::Trim(arguments.substr(comma + 1));
	region.sourceTarget = srcTarget;
	region.options = options;
	using Parser = MigotoCommandVmUtils::ExpressionParser;
	if (region.offset.empty() || region.length.empty() || !Parser::ValidSyntax(region.offset) || !Parser::ValidSyntax(region.length))
		return false;
	action.copyOptions |= options;
	action.preserveSrvOnNull |= HasCopyOption(options, ResourceCopyOptionFlags::UnlessNull);
	action.preserveIaOnNull |= HasCopyOption(options, ResourceCopyOptionFlags::UnlessNull);
	action.bufferRegion = std::make_shared<const BufferRegionCopy>(std::move(region));
	(void)member;
	return true;
}

inline const IniSection *FindCommandListProxySection(
	const IniDocument &ini, const std::wstring &name, const std::wstring &iniNamespace)
{
	const auto trimmed = IniDocumentText::Trim(name);
	if (!MigotoCommandListParserText::IsCommandListProxySection(trimmed))
		return nullptr;
	if (!iniNamespace.empty()) {
		const auto scoped = MigotoCommandListParserText::ResolveCommandListReference(trimmed, iniNamespace);
		if (const auto *section = ini.FindSection(scoped.c_str()))
			return section;
	}
	return ini.FindSection(trimmed.c_str());
}

inline bool ParseCommandListProxy(const std::wstring &key, const std::wstring &value,
	const IniEntry *entry, const IniDocument *ini, CommandListAction &action)
{
	if (!ini)
		return false;
	std::wstring dstKey = key;
	if (dstKey.starts_with(L"pre "))
		dstKey = IniDocumentText::Trim(dstKey.substr(4));
	if (!MigotoCommandListParserText::StartsWithI(dstKey, L"CommandList"))
		return false;
	const std::wstring callerNamespace = entry ? entry->iniNamespace : L"";
	const IniSection *dstSection = FindCommandListProxySection(*ini, dstKey, callerNamespace);
	if (!dstSection)
		return false;
	std::wstring source = IniDocumentText::Trim(value);
	if (source.empty())
		return false;
	if (source.size() >= 4 && !_wcsnicmp(source.c_str(), L"ref", 3) && (source[3] == L' ' || source[3] == L'\t'))
		source = IniDocumentText::Trim(source.substr(4));
	else if (source.size() >= 10 && !_wcsnicmp(source.c_str(), L"reference", 9) && (source[9] == L' ' || source[9] == L'\t'))
		source = IniDocumentText::Trim(source.substr(10));
	if (source.empty())
		return false;
	std::wstring resolvedSource;
	if (!MigotoCommandListParserText::EqualsI(source, L"null")) {
		const IniSection *srcSection = FindCommandListProxySection(*ini, source, callerNamespace);
		if (!srcSection)
			return false;
		if (!dstSection->entries.empty() && !dstSection->iniNamespace.empty() &&
			_wcsicmp(dstSection->iniNamespace.c_str(), callerNamespace.c_str()) != 0)
			return false;
		resolvedSource = srcSection->name;
	}
	action.kind = CommandListActionKind::SetCommandListProxy;
	action.commandList = dstSection->name;
	action.resource = std::move(resolvedSource);
	return true;
}

inline CommandListProxyGraph CollectCommandListProxyGraph(const IniDocument &ini)
{
	CommandListProxyGraph graph;
	for (const IniSection &section : ini.Sections()) {
		for (const IniEntry &entry : section.entries) {
			if (!entry.hasEquals)
				continue;
			std::wstring key = IniDocumentText::ToLower(IniDocumentText::Trim(entry.key));
			if (key.starts_with(L"pre "))
				key = IniDocumentText::Trim(key.substr(4));
			else if (key.starts_with(L"post "))
				key = IniDocumentText::Trim(key.substr(5));
			if (!MigotoCommandListParserText::StartsWithI(key, L"CommandList"))
				continue;
			CommandListAction action;
			if (ParseCommandListProxy(key, IniDocumentText::Trim(entry.value), &entry, &ini, action))
				graph.Record(action.commandList, action.resource);
		}
	}
	return graph;
}

inline bool MigotoCommandListParser::ParseActionFromEntry(
	const std::wstring &key, const std::wstring &value, CommandListAction *action, const IniEntry *entry, const std::wstring &section,
	const IniDocument *ini)
{
	if (!action)
		return false;

	action->key = key;
	action->value = value;
	action->phase = CommandListActionPhase::Default;

	if (MigotoCommandListParserText::IsPostVariableAssignmentKey(key)) {
		action->kind = CommandListActionKind::PostVariableAssignment;
		action->phase = CommandListActionPhase::PostOnly;
		return true;
	}

	if (key.starts_with(L"pre ") || key.starts_with(L"post ")) {
		const bool isPost = key.starts_with(L"post ");
		const size_t prefixLen = isPost ? 5u : 4u;
		const std::wstring innerKey = IniDocumentText::Trim(key.substr(prefixLen));
		if (innerKey.empty() || innerKey.starts_with(L"pre ") || innerKey.starts_with(L"post "))
			return false;
		IniEntry strippedEntry;
		const IniEntry *entryToUse = nullptr;
		if (entry) {
			strippedEntry = *entry;
			const std::wstring trimmedOrig = IniDocumentText::Trim(entry->key);
			if (trimmedOrig.size() > prefixLen)
				strippedEntry.key = IniDocumentText::Trim(trimmedOrig.substr(prefixLen));
			entryToUse = &strippedEntry;
		}
		if (!ParseActionFromEntry(innerKey, value, action, entryToUse, section, ini))
			return false;
		action->phase = isPost ? CommandListActionPhase::PostOnly : CommandListActionPhase::PreOnly;
		if (action->kind == CommandListActionKind::Run)
			action->key = key;
		return true;
	}

	if (key == L"preset" || key == L"exclude_preset") {
		action->kind = CommandListActionKind::SignalPreset;
		action->presetCommand = entry ? entry->presetCommand : nullptr;
		return bool(action->presetCommand);
	}
	if (key == L"dump")
		return ParseNamedResourceDump(value, section, entry ? entry->iniNamespace : L"", *action);
	if (key == L"store") {
		size_t first = std::wstring::npos;
		size_t second = std::wstring::npos;
		int parenDepth = 0;
		int bracketDepth = 0;
		for (size_t i = 0; i < value.size(); ++i) {
			const wchar_t ch = value[i];
			if (ch == L'(') ++parenDepth;
			else if (ch == L')' && parenDepth > 0) --parenDepth;
			else if (ch == L'[') ++bracketDepth;
			else if (ch == L']' && bracketDepth > 0) --bracketDepth;
			else if (ch == L',' && parenDepth == 0 && bracketDepth == 0) {
				if (first == std::wstring::npos)
					first = i;
				else if (second == std::wstring::npos) {
					second = i;
					break;
				}
			}
		}
		if (second == std::wstring::npos)
			return false;
		action->key = IniDocumentText::ToLower(IniDocumentText::Trim(value.substr(0, first)));
		action->resource = IniDocumentText::Trim(value.substr(first + 1, second - first - 1));
		action->value = IniDocumentText::Trim(value.substr(second + 1));
		action->kind = CommandListActionKind::StoreBufferFloat;
		const bool named = MigotoIniCommandListUtils::IsResourceAssignmentKey(action->resource);
		if (!named) {
			bool parsedPoolSrc = false;
			if (MigotoCommandListParserText::StartsWithI(action->resource, L"Pool")) {
				TexturePoolOperand poolOp;
				const std::wstring ns = entry ? entry->iniNamespace : L"";
				if (ParseTexturePoolOperand(action->resource, ns, poolOp, ini, false) &&
					!poolOp.allSlots && poolOp.rangeEnd.empty()) {
					TexturePoolReference ref;
					ref.source = std::move(poolOp);
					action->poolReference = std::make_shared<const TexturePoolReference>(std::move(ref));
					action->resource.clear();
					parsedPoolSrc = true;
				}
			}
			if (!parsedPoolSrc && MigotoCommandListParserText::EqualsI(action->resource, L"this")) {
				action->target = CommandListTarget();
				action->target.kind = CommandListTargetKind::This;
				action->resource.clear();
			} else if (!parsedPoolSrc && !MigotoCommandListParserText::ParseStoreConstantBuffer(action->resource, action->target)) {
				CommandListTarget srcTarget;
				if (!MigotoCommandListParser::ParseTarget(action->resource, &srcTarget, false, false) ||
					(srcTarget.kind != CommandListTargetKind::ConstantBuffer &&
					 srcTarget.kind != CommandListTargetKind::ShaderResource &&
					 srcTarget.kind != CommandListTargetKind::UnorderedAccessView &&
					 srcTarget.kind != CommandListTargetKind::VertexBuffer &&
					 srcTarget.kind != CommandListTargetKind::IndexBuffer &&
					 srcTarget.kind != CommandListTargetKind::StreamOutput))
					return false;
				action->target = std::move(srcTarget);
			}
		}
		bool validDest = migoto::ValidVariableName(action->key);
		if (!validDest && action->key.starts_with(L"$\\")) {
			const auto leaf = action->key.rfind(L'\\');
			if (leaf > 2 && migoto::ValidVariableName(L"$" + action->key.substr(leaf + 1)))
				validDest = true;
		}
		if (!validDest) {
			std::wstring poolName, poolIdx;
			if (MigotoCommandVmUtils::ParsePoolVariableSyntax(action->key, poolName, poolIdx) &&
				MigotoCommandVmUtils::ExpressionParser::ValidSyntax(poolIdx))
				validDest = true;
		}
		return validDest &&
			!action->value.empty() && MigotoCommandVmUtils::ExpressionParser::ValidSyntax(action->value);
	}
	if (key == L"analyse_options") {
		action->kind = CommandListActionKind::AnalyseOptions;
		action->args[0] = DX12AnalysisOptions::Parse(value);
		return true;
	}
	if (key == L"clear")
		return ParseNamedUavClear(value, entry ? entry->iniNamespace : L"", *action, ini);
	if (key == L"reset_per_frame_limits") {
		action->kind = CommandListActionKind::ResetPerFrameLimit;
		return IsCustomShaderName(value) || MigotoCommandListParserText::StartsWithI(value, L"Resource") ||
			MigotoCommandListParserText::StartsWithI(value, L"Pool");
	}
	if (key == L"special" &&
		MigotoCommandListParserText::EqualsI(value, L"draw_3dmigoto_overlay")) {
		action->kind = CommandListActionKind::DrawOverlay;
		return true;
	}
	if (key == L"special" &&
		MigotoCommandListParserText::EqualsI(value, L"upscaling_switch_bb")) {
		action->kind = CommandListActionKind::UpscalingSwitchBb;
		return true;
	}
	if (MigotoCommandListParserText::StartsWithI(key, L"CommandList"))
		return ParseCommandListProxy(key, value, entry, ini, *action);
	if (key.rfind(L"vb", 0) == 0 && key.find(L"->") != std::wstring::npos)
		return ParseInputLayoutCommand(key, value, action);
	if (key == L"run" || key == L"run_draw_batch" || key == L"run_direct_draw_batch") {
		if (key == L"run") {
			const int snapKind = ClassifyTextureSnapshotRunTarget(value);
			if (snapKind == 1) {
				action->kind = CommandListActionKind::SnapshotOriginalTextures;
				return true;
			}
			if (snapKind == 2 || snapKind == 3) {
				action->kind = CommandListActionKind::RestoreOriginalTextures;
				if (snapKind == 3)
					action->phase = CommandListActionPhase::PostOnly;
				return true;
			}
		}
		action->kind = CommandListActionKind::Run;
		action->batchDraws = key != L"run";
		action->preferDirectDrawBatch = key == L"run_direct_draw_batch";
		action->commandList = value;
		return !action->commandList.empty();
	}

	if (key == L"checktextureoverride") {
		action->kind = CommandListActionKind::CheckTextureOverride;
		if (MigotoCommandListParserText::EqualsI(value, L"this")) {
			action->target = CommandListTarget();
			action->target.kind = CommandListTargetKind::This;
			return true;
		}
		if (MigotoIniCommandListUtils::IsResourceAssignmentKey(value)) {
			action->target = CommandListTarget();
			action->target.kind = CommandListTargetKind::NamedResource;
			action->resource = value;
			return true;
		}
		if (MigotoCommandListParser::ParseTarget(value, &action->target, true, true))
			return true;
		if (MigotoCommandListParserText::StartsWithI(value, L"Pool")) {
			TexturePoolOperand poolOp;
			const std::wstring ns = entry ? entry->iniNamespace : L"";
			if (ParseTexturePoolOperand(value, ns, poolOp, ini, false) && !poolOp.allSlots) {
				action->target = CommandListTarget();
				action->target.kind = CommandListTargetKind::PoolRange;
				action->target.poolName = poolOp.name;
				if (!poolOp.rangeEnd.empty()) {
					action->target.rangeStartExpression = poolOp.index;
					action->target.rangeEndExpression = poolOp.rangeEnd;
				} else if (!poolOp.index.empty()) {
					action->target.slotExpression = poolOp.index;
				}
				TexturePoolReference ref;
				ref.source = std::move(poolOp);
				action->poolReference = std::make_shared<const TexturePoolReference>(std::move(ref));
				return true;
			}
		}
		return false;
	}

	if (key == L"handling") {
		const std::wstring lowerVal = IniDocumentText::ToLower(value);
		if (lowerVal == L"skip") {
			action->kind = CommandListActionKind::HandlingSkip;
			return true;
		}
		if (lowerVal == L"abort") {
			action->kind = CommandListActionKind::HandlingAbort;
			return true;
		}
	}

	if (key == L"gpu_draw_gate" && MigotoCommandListParserText::StartsWithI(value, L"Resource")) {
		action->kind = CommandListActionKind::GpuDrawGate;
		action->resource = value;
		return true;
	}

	if (key == L"drawinstanced" || key == L"drawindexedinstanced") {
		const bool indexed = key == L"drawindexedinstanced";
		if (indexed && IniDocumentText::ToLower(value) == L"auto") {
			action->kind = CommandListActionKind::DrawIndexedInstancedAuto;
			return true;
		}
		action->kind = indexed ? CommandListActionKind::DrawIndexed : CommandListActionKind::Draw;
		return MigotoCommandListParserText::ParseDrawArgs(value, indexed ? 5 : 4, action);
	}
	if (key == L"draw") {
		if (IniDocumentText::ToLower(value) == L"auto") {
			action->kind = CommandListActionKind::DrawAuto;
			return true;
		}
		if (IniDocumentText::ToLower(value) == L"from_caller") {
			action->kind = CommandListActionKind::DrawFromCaller;
			return true;
		}
		action->kind = CommandListActionKind::Draw;
		return MigotoCommandListParserText::ParseDrawArgs(value, 2, action);
	}

	if (key == L"drawindexed") {
		if (IniDocumentText::ToLower(value) == L"from_caller") {
			action->kind = CommandListActionKind::DrawIndexedFromCaller;
			return true;
		}
		if (IniDocumentText::ToLower(value) == L"auto") {
			action->kind = CommandListActionKind::DrawIndexedAuto;
			return true;
		}
		action->kind = CommandListActionKind::DrawIndexed;
		return MigotoCommandListParserText::ParseDrawArgs(value, 3, action);
	}

	if (key == L"drawauto") {
		if (!value.empty())
			return false;
		action->kind = CommandListActionKind::DrawAutoStreamOut;
		return true;
	}

	if (key == L"dispatchindirect" || key == L"drawinstancedindirect" || key == L"drawindexedinstancedindirect") {
		const bool graphics = key != L"dispatchindirect";
		if (graphics)
			action->kind = key == L"drawinstancedindirect" ? CommandListActionKind::DrawInstancedIndirect :
				CommandListActionKind::DrawIndexedInstancedIndirect;
		else
			action->kind = CommandListActionKind::DispatchIndirect;
		const auto comma = value.find(L',');
		if (comma != std::wstring::npos) {
			const std::wstring argSource = IniDocumentText::Trim(value.substr(0, comma));
			const auto args = value.substr(comma + 1);
			bool validSource = false;
			if (MigotoCommandListParserText::StartsWithI(argSource, L"Resource")) {
				action->resource = argSource;
				validSource = true;
			} else if (MigotoCommandListParserText::StartsWithI(argSource, L"Pool")) {
				TexturePoolOperand poolOp;
				const std::wstring ns = entry ? entry->iniNamespace : L"";
				if (ParseTexturePoolOperand(argSource, ns, poolOp, ini, false) &&
					!poolOp.allSlots && poolOp.rangeEnd.empty()) {
					TexturePoolReference ref;
					ref.source = std::move(poolOp);
					action->poolReference = std::make_shared<const TexturePoolReference>(std::move(ref));
					action->resource.clear();
					validSource = true;
				}
			} else if (MigotoCommandListParserText::EqualsI(argSource, L"this")) {
				CommandListTarget srcTarget;
				srcTarget.kind = CommandListTargetKind::This;
				action->sourceTarget = std::move(srcTarget);
				action->resource.clear();
				validSource = true;
			} else {
				CommandListTarget srcTarget;
				if (MigotoCommandListParser::ParseTarget(argSource, &srcTarget, false, false) &&
					(srcTarget.kind == CommandListTargetKind::IndexBuffer ||
					 srcTarget.kind == CommandListTargetKind::VertexBuffer ||
					 srcTarget.kind == CommandListTargetKind::StreamOutput ||
					 srcTarget.kind == CommandListTargetKind::ConstantBuffer ||
					 srcTarget.kind == CommandListTargetKind::ShaderResource ||
					 srcTarget.kind == CommandListTargetKind::UnorderedAccessView)) {
					action->sourceTarget = std::move(srcTarget);
					action->resource.clear();
					validSource = true;
				}
			}
			if (validSource) {
				if (action->kind == CommandListActionKind::DrawIndexedInstancedIndirect) {
					auto batch = *action;
					if (MigotoCommandListParserText::ParseDrawArgs(args, 2, &batch)) {
						*action = std::move(batch);
						return true;
					}
				}
				if (MigotoCommandListParserText::ParseDrawArgs(args, 1, action))
					return true;
			}
		}
		// Keep an invalid graphics draw explicit so the element cannot acquire an implicit quad.
		return graphics;
	}

	if (key == L"dispatch") {
		action->kind = CommandListActionKind::Dispatch;
		return MigotoCommandListParserText::ParseDrawArgs(value, 3, action);
	}

	if (key == L"vs" || key == L"hs" || key == L"ds" || key == L"gs" || key == L"ps" || key == L"cs") {
		action->kind = CommandListActionKind::SetShader;
		action->resource = value;
		return !action->resource.empty();
	}

	if (MigotoCommandListParserText::IsPostVariableAssignmentKey(key)) {
		action->kind = CommandListActionKind::PostVariableAssignment;
		return true;
	}

	if (MigotoCommandListParserText::IsLocalVariableAssignmentKey(key)) {
		action->kind = CommandListActionKind::LocalVariableAssignment;
		return true;
	}

	if (MigotoCommandListParserText::IsVariableAssignmentKey(key) ||
		MigotoCommandListParserText::IsVariableDeclarationKey(key)) {
		action->kind = CommandListActionKind::VariableAssignment;
		return true;
	}

	const bool poolDestination = MigotoCommandListParserText::StartsWithI(key, L"Pool");
	if (poolDestination || MigotoCommandListParserText::IsResourceAssignmentKey(key)) {
		const std::wstring dstKey = entry ? IniDocumentText::Trim(entry->key) : key;
		const auto member = value.find(L"->");
		if (member != std::wstring::npos && !_wcsnicmp(value.c_str() + member, L"->region", 8)) {
			action->kind = CommandListActionKind::ResourceAssignment;
			action->resource = dstKey;
			return ParseBufferRegionCopy(value, member, entry ? entry->iniNamespace : L"", *action, false, ini, &dstKey);
		}
		const auto options = MigotoCommandListParserText::ReadReferenceOptions(value);
		ResourceCopyOptionFlags probeFlags = ResourceCopyOptionFlags::None;
		const std::wstring probeSrc = MigotoCommandListParserText::StripCopyOptions(value, probeFlags);
		if (poolDestination || MigotoCommandListParserText::StartsWithI(options.source, L"Pool") ||
			MigotoCommandListParserText::StartsWithI(probeSrc, L"Pool"))
			return ParseTexturePoolReference(dstKey, options, entry ? entry->iniNamespace : L"", *action, ini, value);
		action->kind = CommandListActionKind::ResourceAssignment;
		action->resource = key;
		ResourceCopyOptionFlags copyFlags = ResourceCopyOptionFlags::None;
		const std::wstring strippedOperand = MigotoCommandListParserText::StripCopyOptions(value, copyFlags);
		action->copyOptions = copyFlags;
		if (HasCopyOption(copyFlags, ResourceCopyOptionFlags::ReuseUnchanged)) {
			// DX11 validate_depth_snapshot_options: only full copy (with optional unless_null) from oD to a named Resource.
			const uint32_t nonUnlessNull = static_cast<uint32_t>(copyFlags) & ~static_cast<uint32_t>(ResourceCopyOptionFlags::UnlessNull);
			const uint32_t requiredCopy = static_cast<uint32_t>(ResourceCopyOptionFlags::Copy) | static_cast<uint32_t>(ResourceCopyOptionFlags::ReuseUnchanged);
			const uint32_t implicitCopy = static_cast<uint32_t>(ResourceCopyOptionFlags::ReuseUnchanged);
			if ((nonUnlessNull != requiredCopy && nonUnlessNull != implicitCopy) ||
				!MigotoCommandListParserText::EqualsI(strippedOperand, L"od"))
				return false;
		}
		return !value.empty();
	}

	if (MigotoCommandListParserText::IsShaderConstantKey(key)) {
		action->kind = CommandListActionKind::SetShaderConstant;
		return true;
	}

	if (key == L"this") {
		// Deferred "replace the matched this-texture" assignment. Kept out
		// of ParseTarget because "this" names no fixed register: it resolves
		// against whichever view matched the section at draw time.
		action->kind = CommandListActionKind::SetThisResource;
		ResourceCopyOptionFlags copyFlags = ResourceCopyOptionFlags::None;
		const std::wstring rhs = MigotoCommandListParserText::StripCopyOptions(value, copyFlags);
		if (HasCopyOption(copyFlags, ResourceCopyOptionFlags::ReuseUnchanged) || rhs.empty())
			return false;
		action->copyOptions = copyFlags;
		action->preserveSrvOnNull = HasCopyOption(copyFlags, ResourceCopyOptionFlags::UnlessNull);
		if (MigotoCommandListParserText::StartsWithI(rhs, L"Pool")) {
			TexturePoolOperand poolOp;
			const std::wstring ns = entry ? entry->iniNamespace : L"";
			if (ParseTexturePoolOperand(rhs, ns, poolOp, ini, false) && !poolOp.allSlots && poolOp.rangeEnd.empty()) {
				TexturePoolReference ref;
				ref.source = std::move(poolOp);
				ref.isCopy = HasCopyOption(copyFlags, ResourceCopyOptionFlags::Copy);
				ref.isCopyDesc = HasCopyOption(copyFlags, ResourceCopyOptionFlags::CopyDesc);
				ref.unlessNull = action->preserveSrvOnNull;
				action->poolReference = std::make_shared<const TexturePoolReference>(std::move(ref));
				action->resource.clear();
				return true;
			}
			return false;
		}
		if (!MigotoCommandListParserText::EqualsI(rhs, L"null") &&
			!MigotoCommandListParserText::StartsWithI(rhs, L"Resource")) {
			CommandListTarget srcTarget;
			if (MigotoCommandListParser::ParseTarget(rhs, &srcTarget, true, false)) {
				action->sourceTarget = std::move(srcTarget);
				action->sourceCopy = HasCopyOption(copyFlags, ResourceCopyOptionFlags::Copy);
				action->resource.clear();
				return true;
			}
			return false;
		}
		action->resource = rhs;
		return true;
	}

	if (MigotoCommandListParserText::StartsWithI(key, L"Filter"))
		return ParseFilterReferenceAction(entry ? IniDocumentText::Trim(entry->key) : key, value, *action);

	const std::wstring targetKey = entry ? IniDocumentText::Trim(entry->key) : key;
	// ps-t[FilterName] = <source> and ps->MatchTextures(Resource|Pool[i]) = <source>
	if (key.size() > 7 && key.starts_with(L"ps-t[") && key.back() == L']') {
		const std::wstring inner = IniDocumentText::Trim(targetKey.substr(5, targetKey.size() - 6));
		if (inner.size() > 6 && _wcsnicmp(inner.c_str(), L"filter", 6) == 0 &&
			inner.find_first_of(L" \t[]()+*/%=<>!&|^~$@#,") == std::wstring::npos) {
			TextureMatchCommand cmd;
			cmd.filterName = IniDocumentText::ToLower(inner);
			if (!ParseTextureMatchRhs(value, entry ? entry->iniNamespace : L"", *action, ini))
				return false;
			action->kind = CommandListActionKind::MatchTextures;
			action->textureMatch = std::make_shared<const TextureMatchCommand>(std::move(cmd));
			return true;
		}
	}
	if (key.size() > 19 && key.starts_with(L"ps->matchtextures(") && key.back() == L')') {
		const std::wstring inner = IniDocumentText::Trim(targetKey.substr(18, targetKey.size() - 19));
		if (!inner.empty()) {
			TextureMatchCommand cmd;
			const std::wstring ns = entry ? entry->iniNamespace : L"";
			if (MigotoCommandListParserText::StartsWithI(inner, L"Resource")) {
				cmd.resourceName = MigotoCommandListParserText::ResolveResourceReference(inner, ns);
			} else if (MigotoCommandListParserText::StartsWithI(inner, L"Pool")) {
				TexturePoolOperand poolOp;
				if (!ParseTexturePoolOperand(inner, ns, poolOp, ini, false) ||
					poolOp.allSlots || !poolOp.rangeEnd.empty())
					return false;
				cmd.matchPool = std::move(poolOp);
			}
			if ((!cmd.resourceName.empty() || cmd.matchPool) &&
				ParseTextureMatchRhs(value, ns, *action, ini)) {
				action->kind = CommandListActionKind::MatchTextures;
				action->textureMatch = std::make_shared<const TextureMatchCommand>(std::move(cmd));
				return true;
			}
		}
		return false;
	}

	CommandListTarget target;
	if (MigotoCommandListParser::ParseTarget(targetKey, &target, false, true)) {
		switch (target.kind) {
		case CommandListTargetKind::IndexBuffer:
			action->kind = CommandListActionKind::SetIndexBuffer;
			break;
		case CommandListTargetKind::VertexBuffer:
			action->kind = CommandListActionKind::SetVertexBuffer;
			break;
		case CommandListTargetKind::ConstantBuffer:
			action->kind = CommandListActionKind::SetConstantBuffer;
			break;
		case CommandListTargetKind::ShaderResource:
			action->kind = CommandListActionKind::SetShaderResource;
			break;
		case CommandListTargetKind::UnorderedAccessView:
			action->kind = CommandListActionKind::SetUnorderedAccessView;
			break;
		case CommandListTargetKind::RenderTarget:
			action->kind = CommandListActionKind::SetRenderTarget;
			break;
		case CommandListTargetKind::DepthStencil:
			action->kind = CommandListActionKind::SetDepthStencil;
			break;
		case CommandListTargetKind::StreamOutput:
			action->kind = CommandListActionKind::SetStreamOutput;
			break;
		default:
			return false;
		}
		action->target = target;
		ResourceCopyOptionFlags slotCopyFlags = ResourceCopyOptionFlags::None;
		std::wstring rhs = MigotoCommandListParserText::StripCopyOptions(value, slotCopyFlags);
		if (HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::ReuseUnchanged))
			return false;
		action->copyOptions = slotCopyFlags;
		const bool isIaTarget = target.kind == CommandListTargetKind::IndexBuffer ||
			target.kind == CommandListTargetKind::VertexBuffer;
		if (HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::UnlessNull)) {
			if (isIaTarget)
				action->preserveIaOnNull = true;
			else
				action->preserveSrvOnNull = true;
		}
		if (rhs.empty())
			return false;
		const size_t regionMember = rhs.find(L"->");
		if (regionMember != std::wstring::npos && !_wcsnicmp(rhs.c_str() + regionMember, L"->region", 8)) {
			if (target.IsRange())
				return false;
			return ParseBufferRegionCopy(value, regionMember, entry ? entry->iniNamespace : L"", *action, true, ini);
		}
		const bool rhsCopy = HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::Copy) ||
			HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::CopyDesc);
		const bool rhsRef = HasCopyOption(slotCopyFlags, ResourceCopyOptionFlags::Reference);
		if (MigotoCommandListParserText::StartsWithI(rhs, L"Pool")) {
			TexturePoolOperand poolOp;
			const std::wstring ns = entry ? entry->iniNamespace : L"";
			if (ParseTexturePoolOperand(rhs, ns, poolOp, ini, false) && !poolOp.allSlots) {
				if (!target.IsRange() && !poolOp.rangeEnd.empty())
					return false;
				TexturePoolReference ref;
				ref.source = std::move(poolOp);
				ref.unlessNull = action->preserveSrvOnNull;
				action->poolReference = std::make_shared<const TexturePoolReference>(std::move(ref));
				action->sourceCopy = rhsCopy || !rhsRef;
				action->resource = rhs;
				return true;
			}
		}
		CommandListTarget srcTarget;
		if (MigotoCommandListParser::ParseTarget(rhs, &srcTarget, true, true)) {
			if (!target.IsRange() && srcTarget.IsRange())
				return false;
			action->sourceTarget = std::move(srcTarget);
			action->sourceCopy = rhsCopy;
			action->resource = rhs;
			return true;
		}
		// Keep explicit "ref " prefix for Resource operands when plain reference was requested.
		action->resource = (rhsRef && !rhsCopy && !MigotoCommandListParserText::EqualsI(rhs, L"null")) ?
			(L"ref " + rhs) : rhs;
		return true;
	}

	if (MigotoCommandListParserText::IsRenderStateKey(key)) {
		action->kind = CommandListActionKind::SetRenderState;
		return true;
	}
	return false;
}

inline void MigotoCommandListParser::ParseLinksFromEntry(
	const std::wstring &key, const std::wstring &value, CommandListLinks *links)
{
	if (!links)
		return;

	std::wstring lower = IniDocumentText::ToLower(IniDocumentText::Trim(key));
	if (lower == L"run") {
		MigotoCommandListParserText::AppendRunList(value, &links->main);
		return;
	}
	if (lower == L"pre" || lower == L"pre run" || lower == L"prerun") {
		MigotoCommandListParserText::AppendRunList(value, &links->pre);
		return;
	}
	if (lower == L"post" || lower == L"post run" || lower == L"postrun") {
		MigotoCommandListParserText::AppendRunList(value, &links->post);
		return;
	}
}

inline void MigotoCommandListParserText::ResolveCommandListVector(
	std::vector<std::wstring> *lists, const std::wstring &iniNamespace)
{
	if (!lists)
		return;
	for (std::wstring &list : *lists)
		list = MigotoCommandListParserText::ResolveCommandListReference(list, iniNamespace);
}

inline void MigotoCommandListParser::ResolveLinks(
	CommandListLinks *links, const std::wstring &iniNamespace)
{
	if (!links)
		return;
	MigotoCommandListParserText::ResolveCommandListVector(&links->pre, iniNamespace);
	MigotoCommandListParserText::ResolveCommandListVector(&links->main, iniNamespace);
	MigotoCommandListParserText::ResolveCommandListVector(&links->post, iniNamespace);
}

inline void MigotoCommandListParser::ResolveActionReferences(
	CommandListAction *action, const std::wstring &iniNamespace)
{
	if (!action)
		return;
	action->iniNamespace = iniNamespace;
	if (action->kind == CommandListActionKind::Run)
		action->commandList = MigotoCommandListParserText::ResolveCommandListReference(action->commandList, iniNamespace);
	else if (action->kind == CommandListActionKind::ResetPerFrameLimit) {
		action->commandList = IniDocumentText::ToLower(
			MigotoCommandListParserText::StartsWithI(action->value, L"Resource") ?
			MigotoCommandListParserText::ResolveResourceReference(action->value, iniNamespace) :
			MigotoCommandListParserText::StartsWithI(action->value, L"Pool") ?
			IniDocumentText::ResolveNamespacedSectionReference(action->value, L"Pool", iniNamespace) :
			MigotoCommandListParserText::ResolveCommandListReference(action->value, iniNamespace));
		action->value = IniDocumentText::ToLower(action->value);
	}
	else if (IsIndirectGraphicsDraw(action->kind) ||
	         (action->kind == CommandListActionKind::CheckTextureOverride && action->target.kind == CommandListTargetKind::NamedResource) ||
	         (action->kind == CommandListActionKind::StoreBufferFloat && action->target.kind == CommandListTargetKind::Unknown) ||
	         action->kind == CommandListActionKind::DumpResource ||
	         (action->kind == CommandListActionKind::ClearUav && !action->resource.empty()) ||
	         action->kind == CommandListActionKind::GpuDrawGate ||
	         action->kind == CommandListActionKind::DispatchIndirect ||
	         action->kind == CommandListActionKind::SetIndexBuffer ||
	         action->kind == CommandListActionKind::SetVertexBuffer ||
	         action->kind == CommandListActionKind::SetConstantBuffer ||
	         action->kind == CommandListActionKind::SetShaderResource ||
	         action->kind == CommandListActionKind::SetUnorderedAccessView ||
	         action->kind == CommandListActionKind::SetRenderTarget ||
	         action->kind == CommandListActionKind::SetDepthStencil ||
	         action->kind == CommandListActionKind::SetStreamOutput ||
	         action->kind == CommandListActionKind::SetThisResource ||
	         action->kind == CommandListActionKind::MatchTextures) {
		const bool isSpecialOutputKeyword =
			((action->kind == CommandListActionKind::SetRenderTarget ||
			  action->kind == CommandListActionKind::SetDepthStencil ||
			  action->kind == CommandListActionKind::SetStreamOutput) &&
			 (MigotoCommandListParserText::EqualsI(action->resource, L"default") ||
			  MigotoCommandListParserText::EqualsI(action->resource, L"caller"))) ||
			((action->kind == CommandListActionKind::SetRenderTarget ||
			  action->kind == CommandListActionKind::SetDepthStencil) &&
			 MigotoCommandListParserText::EqualsI(action->resource, L"bb"));
		if (!action->sourceTarget && !action->poolReference && !action->bufferRegion &&
			!MigotoCommandListParserText::EqualsI(action->resource, L"null") &&
			!isSpecialOutputKeyword)
			action->resource = MigotoCommandListParserText::ResolveResourceReference(action->resource, iniNamespace);
	}
	else if (action->kind == CommandListActionKind::ResourceAssignment) {
		// The assignment key is itself a resource name (or an absolute
		// namespaced one); resolve it so the registration and the lookup
		// side agree on the exact string.
		action->resource = MigotoCommandListParserText::ResolveResourceReference(action->resource, iniNamespace);
		action->preparedResourceReference = MigotoCommandListParserText::PrepareNamedReference(
			action->resource, action->value, iniNamespace);
	}
}

inline void MigotoCommandListParser::PreserveResourceAssignmentName(
	const IniEntry &entry, CommandListAction *action)
{
	if (action && action->kind == CommandListActionKind::ResourceAssignment) {
		std::wstring name = IniDocumentText::Trim(entry.key);
		if (MigotoCommandListParserText::StartsWithI(name, L"post "))
			name = IniDocumentText::Trim(name.substr(5));
		else if (MigotoCommandListParserText::StartsWithI(name, L"pre "))
			name = IniDocumentText::Trim(name.substr(4));
		action->resource = std::move(name);
	}
}

inline bool MigotoCommandListParser::ParseSectionAction(const IniEntry &entry, CommandListAction &action, const std::wstring &section,
	const IniDocument *ini)
{
	CommandListAction raw;
	if (ParseActionFromRawLine(entry.rawLine, &raw) && (!entry.hasEquals || raw.kind == CommandListActionKind::ControlFlow)) {
		action = std::move(raw);
	} else {
		if (!entry.hasEquals || !ParseActionFromEntry(IniDocumentText::ToLower(IniDocumentText::Trim(entry.key)),
			IniDocumentText::Trim(entry.value), &action, &entry, section, ini))
			return false;
		PreserveResourceAssignmentName(entry, &action);
	}
	ResolveActionReferences(&action, entry.iniNamespace);
	return true;
}

// Check scalar writes while the INI declaration snapshot is still available.
// Walk both arms without evaluating conditions, random() or any draw operands.
class CommandListDeclarations
{
	using Vm = MigotoCommandVmUtils;
	std::vector<std::unordered_map<std::wstring, double>> scopes;
	Vm::GlobalVariables *globals;

	Vm::ExpressionContext Context(std::wstring_view iniNamespace)
	{
		Vm::ExpressionContext context;
		context.initializing = globals;
		context.localScopes = &scopes;
		context.iniNamespace = iniNamespace;
		context.requireDeclaredVariables = globals != nullptr;
		return context;
	}

public:
	explicit CommandListDeclarations(Vm::GlobalVariables *declarations) : globals(declarations) {}

	bool AcceptNamedAction(const CommandListAction &action, bool post = false)
	{
		if (action.kind == CommandListActionKind::VariableAssignment)
			return ValidAssignment(action.key, action.value, action.iniNamespace);
		if (action.kind == CommandListActionKind::PostVariableAssignment) {
			// The flat parser retains the prefix. IniParams such as post x87
			// are not user variables and do not require a declaration.
			const auto name = Vm::ExtractVariableName(action.key);
			return name.empty() || ValidAssignment(name, action.value, action.iniNamespace);
		}
		// The declaration is in scope for later statements in either phase.
		return (post && action.kind != CommandListActionKind::LocalVariableAssignment) || Observe(action);
	}

	bool IsLocal(const std::wstring &name, std::wstring_view iniNamespace)
	{
		return Vm::FindLocal(Context(iniNamespace), name) != nullptr;
	}

	bool ValidAssignment(const std::wstring &name, const std::wstring &value, std::wstring_view iniNamespace)
	{
		if (value.empty())
			return false;
		std::wstring poolName, poolIndexExpr;
		if (Vm::ParsePoolVariableSyntax(name, poolName, poolIndexExpr)) {
			if (globals && globals->poolRegistry) {
				auto found = globals->poolRegistry->end();
				if (!iniNamespace.empty() && poolName.size() > 4 && poolName[4] != L'\\') {
					const auto scoped = L"pool\\" + MigotoIniCommandListUtils::ToLower(std::wstring(iniNamespace)) +
						L"\\" + poolName.substr(4);
					found = globals->poolRegistry->find(scoped);
				}
				if (found == globals->poolRegistry->end())
					found = globals->poolRegistry->find(poolName);
				if (found == globals->poolRegistry->end())
					return false;
			}
			const auto ctx = Context(iniNamespace);
			return Vm::ExpressionParser::ValidSyntax(poolIndexExpr, ctx) &&
				Vm::ExpressionParser::ValidSyntax(value, ctx);
		}
		// DX11 reads a destination as a whole argument. An included file may
		// have spaces in any directory. Require an exact declaration below.
		if (globals && name.starts_with(L"$\\")) {
			const auto leaf = name.rfind(L'\\');
			if (leaf <= 2 || !migoto::ValidVariableName(L"$" + name.substr(leaf + 1)))
				return false;
		} else if (!migoto::ValidScalarVariableName(name)) {
			return false;
		}
		if (globals && !IsLocal(name, iniNamespace)) {
			const auto target = Vm::FindGlobal(*globals, name, iniNamespace);
			if (target == globals->values.end() || globals->locked.contains(target->first))
				return false;
		}
		return Vm::ExpressionParser::ValidSyntax(value, Context(iniNamespace));
	}

	bool Observe(const CommandListAction &action)
	{
		const auto &key = action.key;
		if (action.kind == CommandListActionKind::ControlFlow) {
			if (key.starts_with(L"if ")) {
				if (scopes.empty())
					scopes.emplace_back();
				scopes.emplace_back();
			} else if (scopes.size() > 1) {
				if (key == L"endif")
					scopes.pop_back();
				else if (key == L"else" || key.starts_with(L"elif ") || key.starts_with(L"else if "))
					scopes.back().clear();
			}
		} else if (action.kind == CommandListActionKind::LocalVariableAssignment) {
			const auto name = Vm::ExtractVariableName(key);
			if (!migoto::ValidVariableName(name) || IsLocal(name, action.iniNamespace))
				return false;
			if (scopes.empty())
				scopes.emplace_back();
			// DX11 binds the destination before parsing its initializer. Rejecting
			// that expression also removes the declaration from the current arm.
			auto &locals = scopes.back();
			const auto it = locals.try_emplace(action.iniNamespace.empty() ? name :
				migoto::NamespacedVariable(name, action.iniNamespace)).first;
			if (!action.value.empty() && !Vm::ExpressionParser::ValidSyntax(action.value, Context(action.iniNamespace))) {
				locals.erase(it);
				return false;
			}
		}
		return true;
	}
};

inline void MigotoCommandListParser::ParseSections(const IniDocument &ini, CommandListMap *commandLists,
	std::optional<unsigned> huntingMode, std::vector<std::wstring> *warnings, MigotoCommandVmUtils::GlobalVariables *declarations,
	const std::function<void(const CommandListConfig &)> &onCustomShader)
{
	if (!commandLists)
		return;

	commandLists->clear();
	for (const IniSection &section : ini.Sections()) {
		if (!MigotoCommandListParserText::IsExplicitCommandListSection(section.name))
			continue;

		CommandListConfig config;
		config.section = section.name;
		config.originalSection = section.originalName.empty() ? section.name : section.originalName;
		config.sourcePath = section.sourcePath;
		config.sourceDir = section.sourceDir;
		config.iniNamespace = section.iniNamespace;

		const bool namedList = MigotoCommandListParserText::StartsWithI(section.name, L"CommandList") ||
			MigotoCommandListParserText::StartsWithI(section.name, L"BuiltInCommandList");
		CommandListDeclarations scope(namedList ? declarations : nullptr);
		const auto append = [&](const IniEntry &entry) {
			CommandListAction action;
			if (ParseSectionAction(entry, action, section.name, &ini) &&
				(namedList ? scope.AcceptNamedAction(action, action.phase == CommandListActionPhase::PostOnly)
				           : scope.Observe(action)))
				config.actions.push_back(std::move(action));
		};
		for (const IniEntry &entry : section.entries) {
			append(entry);
		}

		if (IsCustomShaderName(section.name)) {
			// DX11 samples random() in shader state before this section's execution limit.
			if (onCustomShader)
				onCustomShader(config);
			config.frameLimit = ReadFrameLimit(section.FindFirstSetting(L"max_executions_per_frame"), huntingMode, declarations, warnings);
		}
		(*commandLists)[config.section] = config;
		if (section.iniNamespace.empty())
			(*commandLists)[config.originalSection] = config;
	}
}




inline void UpdateCommandBranchDepth(const CommandListAction &action, int &depth)
{
	if (action.kind != CommandListActionKind::ControlFlow)
		return;
	const auto line = IniDocumentText::Trim(action.key);
	if (line.rfind(L"if ", 0) == 0)
		++depth;
	else if (line == L"endif" && depth > 0)
		--depth;
}

struct IniNumericParseContext
{
	std::optional<unsigned> huntingMode;
	MigotoCommandVmUtils::GlobalVariables *declarations = nullptr;
	std::vector<std::wstring> *warnings = nullptr;
	bool allowBufferResize = true;
};

inline float ReadShaderFilterIndex(const IniEntry &entry, std::vector<std::wstring> *warnings,
	const IniNumericParseContext &context)
{
	const auto text = IniDocumentText::Trim(entry.value);
	float value;
	if (migoto::ReadIniFloatLiteral(text.c_str(), value))
		return value;
	if (const auto expression = MigotoCommandVmUtils::ReadStaticIniExpression(text, entry.iniNamespace, context.huntingMode, context.declarations))
		return *expression;
	if (warnings)
		warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) + L" invalid filter_index=" + text);
	return migoto::UnsetShaderFilterIndex;
}

struct ShaderDrawAborts {
	bool pre = false;
	bool post = false;

	bool Any() const { return pre || post; }
};

struct DynamicShaderDrawProgram;
struct DynamicShaderDrawMatch;

struct StaticShaderDrawCommands {
	std::vector<CommandListAction> pre, post;
	ShaderDrawAborts aborts;
	bool skip = false;
};

enum class ShaderDepthFilter : uint8_t
{
	None = 0,
	DepthActive = 1,
	DepthInactive = 2
};

class ShaderOverrideConfig
{
public:
	std::wstring section;
	std::wstring originalSection;
	std::wstring sourcePath;
	std::wstring sourceDir;
	std::wstring iniNamespace;
	uint64_t hash = 0;
	uint8_t explicitStageMask = 0;
	std::string model;
	float filterIndex = migoto::UnsetShaderFilterIndex;
	ShaderDepthFilter depthFilter = ShaderDepthFilter::None;
	bool handlingSkip = false;
	int allowDuplicateHash = 0; // 0 = false, 1 = true (cooperative), 2 = overrule
	std::wstring firstSection;
	std::vector<std::wstring> mergedSections;
	CommandListLinks commandLists;
	std::vector<CommandListAction> actions;
	ShaderDrawAborts drawAborts;
	std::shared_ptr<const DynamicShaderDrawMatch> dynamicDrawMatch;

	void ApplyStaticDraw(const StaticShaderDrawCommands &commands, ShaderDrawAborts stopped = {})
	{
		commandLists = {};
		actions.clear();
		if (!stopped.pre)
			actions.insert(actions.end(), commands.pre.begin(), commands.pre.end());
		if (!stopped.post)
			actions.insert(actions.end(), commands.post.begin(), commands.post.end());
		handlingSkip = !stopped.pre && commands.skip;
		drawAborts = {stopped.pre || commands.aborts.pre, stopped.post || commands.aborts.post};
	}
};

using ShaderOverrideMap = std::unordered_map<uint64_t, ShaderOverrideConfig>;

class MigotoShaderOverrideParser
{
public:
	static bool ParseHash(const std::wstring &text, uint64_t *value);
	static void ParseSections(
		const IniDocument &ini, ShaderOverrideMap *shaderOverrides, std::vector<std::wstring> *warnings = nullptr,
		const IniNumericParseContext &context = {});
};



inline bool MigotoShaderOverrideParser::ParseHash(const std::wstring &text, uint64_t *value)
{
	if (!value)
		return false;

	std::wstring trimmed = IniDocumentText::Trim(text);
	if (trimmed.rfind(L"0x", 0) == 0 || trimmed.rfind(L"0X", 0) == 0)
		trimmed = trimmed.substr(2);
	if (trimmed.empty() || trimmed.size() > 16)
		return false;

	uint64_t parsed = 0;
	for (wchar_t ch : trimmed) {
		unsigned digit = 0;
		if (ch >= L'0' && ch <= L'9')
			digit = ch - L'0';
		else if (ch >= L'a' && ch <= L'f')
			digit = ch - L'a' + 10;
		else if (ch >= L'A' && ch <= L'F')
			digit = ch - L'A' + 10;
		else
			return false;
		parsed = (parsed << 4) | digit;
	}

	*value = parsed;
	return true;
}

inline void MigotoShaderOverrideParser::ParseSections(
	const IniDocument &ini, ShaderOverrideMap *shaderOverrides, std::vector<std::wstring> *warnings,
	const IniNumericParseContext &context)
{
	if (!shaderOverrides)
		return;

	shaderOverrides->clear();
	for (const IniSection &section : ini.Sections()) {
		if (!MigotoIniCommandListUtils::StartsWithI(section.name, L"ShaderOverride"))
			continue;

		ShaderOverrideConfig config;
		config.section = section.name;
		config.originalSection = section.originalName.empty() ? section.name : section.originalName;
		config.sourcePath = section.sourcePath;
		config.sourceDir = section.sourceDir;
		config.iniNamespace = section.iniNamespace;
		bool hasHash = false;
		bool readFilterIndex = false;
		int allowDuplicateHash = 0;
		bool hasDisableScissor = false;
		bool disableScissor = false;
		IniEntry disableScissorEntry;
		int branchDepth = 0;
		bool canAbortBefore = false;
		CommandListDeclarations localScope(nullptr);

			for (const IniEntry &entry : section.entries) {
				CommandListAction rawAction;
				if (MigotoCommandListParser::ParseActionFromRawLine(entry.rawLine, &rawAction) &&
					(!entry.hasEquals || rawAction.kind == CommandListActionKind::ControlFlow)) {
					if (rawAction.kind == CommandListActionKind::ControlFlow)
						canAbortBefore = true;
					UpdateCommandBranchDepth(rawAction, branchDepth);
					MigotoCommandListParser::ResolveActionReferences(&rawAction, entry.iniNamespace);
					if (localScope.Observe(rawAction))
						config.actions.push_back(rawAction);
					continue;
				}
				if (!entry.hasEquals)
					continue;

				std::wstring key = IniDocumentText::ToLower(entry.key);

			if (key == L"hash") {
				uint64_t hash = 0;
				if (!MigotoShaderOverrideParser::ParseHash(entry.value, &hash)) {
					if (warnings)
						warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
							L" invalid shader hash=" + entry.value + L" (expected up to 16 hexadecimal digits)");
					continue;
				}
				config.hash = hash;
				hasHash = true;
				continue;
			}

			if (key == L"filter_index") {
				if (!readFilterIndex)
					config.filterIndex = ReadShaderFilterIndex(entry, warnings, context);
				readFilterIndex = true;
				continue;
			}

			if (key == L"model") {
				const auto value = IniDocumentText::Trim(entry.value);
				config.model.clear();
				for (const auto character : value)
					config.model.push_back(character < 128 ? static_cast<char>(character) : '?');
				continue;
			}

			if (key == L"allow_duplicate_hash") {
				const std::wstring value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				bool parsedBool = false;
				if (value == L"2" || value == L"overrule") {
					allowDuplicateHash = 2;
				} else if (migoto::ReadIniBooleanAlias(value, parsedBool)) {
					allowDuplicateHash = parsedBool ? 1 : 0;
				} else if (const auto parsedInt = MigotoCommandVmUtils::ReadStaticIniInteger(
						value, entry.iniNamespace, context.huntingMode, context.declarations);
					parsedInt && *parsedInt >= 0 && *parsedInt <= 2) {
					allowDuplicateHash = *parsedInt;
				} else if (warnings) {
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid allow_duplicate_hash=" + entry.value);
				}
				continue;
			}

			if (key == L"depth_filter") {
				const std::wstring value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				if (value == L"none" || value.empty()) {
					config.depthFilter = ShaderDepthFilter::None;
				} else if (value == L"depth_active") {
					config.depthFilter = ShaderDepthFilter::DepthActive;
				} else if (value == L"depth_inactive") {
					config.depthFilter = ShaderDepthFilter::DepthInactive;
				} else if (warnings) {
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid depth_filter=" + entry.value);
				}
				continue;
			}

			if (key == L"disable_scissor") {
				const std::wstring value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				if (const auto parsed = MigotoCommandVmUtils::ReadStaticIniBoolean(
						value, entry.iniNamespace, context.huntingMode, context.declarations)) {
					hasDisableScissor = true;
					disableScissor = *parsed;
					disableScissorEntry = entry;
				} else if (warnings) {
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid disable_scissor=" + entry.value);
				}
				continue;
			}

			if (key == L"handling") {
				std::wstring value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				if (value == L"skip" || value == L"abort") {
					if (value == L"abort")
						canAbortBefore = true;
					else if (value == L"skip")
						config.handlingSkip |= (branchDepth == 0 && !canAbortBefore);
					CommandListAction action;
					if (MigotoCommandListParser::ParseActionFromEntry(key, value, &action, &entry)) {
						MigotoCommandListParser::ResolveActionReferences(&action, entry.iniNamespace);
						config.actions.push_back(action);
					}
				}
				continue;
			}

			CommandListAction action;
			if (MigotoCommandListParser::ParseActionFromEntry(key, IniDocumentText::Trim(entry.value), &action, &entry, section.name, &ini)) {
				MigotoCommandListParser::PreserveResourceAssignmentName(entry, &action);
				MigotoCommandListParser::ResolveActionReferences(&action, entry.iniNamespace);
				if (action.kind == CommandListActionKind::HandlingAbort ||
					action.kind == CommandListActionKind::Run ||
					action.kind == CommandListActionKind::CheckTextureOverride)
					canAbortBefore = true;
				if (localScope.Observe(action))
					config.actions.push_back(action);
				continue;
			}

			const size_t prevPre = config.commandLists.pre.size();
			const size_t prevMain = config.commandLists.main.size();
			MigotoCommandListParser::ParseLinksFromEntry(key, entry.value, &config.commandLists);
			if (config.commandLists.pre.size() != prevPre || config.commandLists.main.size() != prevMain)
				canAbortBefore = true;
		}

		if (hasDisableScissor) {
			CommandListAction scissorAction;
			const wchar_t *builtIn = disableScissor ?
				L"BuiltInCustomShaderDisableScissorClipping" :
				L"BuiltInCustomShaderEnableScissorClipping";
			if (MigotoCommandListParser::ParseActionFromEntry(
				    L"run", builtIn, &scissorAction, &disableScissorEntry, section.name, &ini)) {
				MigotoCommandListParser::ResolveActionReferences(&scissorAction, L"");
				config.actions.push_back(std::move(scissorAction));
			}
		}

		MigotoCommandListParser::ResolveLinks(&config.commandLists, section.iniNamespace);
		if (hasHash) {
			auto existing = shaderOverrides->find(config.hash);
			if (existing == shaderOverrides->end()) {
				config.allowDuplicateHash = allowDuplicateHash;
				config.firstSection = config.section;
				config.mergedSections.push_back(config.section);
				(*shaderOverrides)[config.hash] = std::move(config);
			} else {
				ShaderOverrideConfig &dst = existing->second;
				dst.mergedSections.push_back(config.section);
				const int combined = (allowDuplicateHash == 2 || dst.allowDuplicateHash == 2)
					? 2
					: ((allowDuplicateHash && dst.allowDuplicateHash) ? 1 : 0);
				if (!combined && warnings) {
					wchar_t hashBuf[32];
					swprintf_s(hashBuf, L"%016llx", static_cast<unsigned long long>(config.hash));
					warnings->push_back(
						L"Possible Mod Conflict: Duplicate ShaderOverride hash=" + std::wstring(hashBuf) +
						L" [" + dst.firstSection + L"] [" + config.section +
						L"] (add allow_duplicate_hash=true or allow_duplicate_hash=overrule to suppress warning)");
				}
				dst.allowDuplicateHash = combined;
				if (!config.model.empty())
					dst.model = std::move(config.model);
				if (readFilterIndex && config.filterIndex != migoto::UnsetShaderFilterIndex)
					dst.filterIndex = config.filterIndex;
				if (config.depthFilter != ShaderDepthFilter::None)
					dst.depthFilter = config.depthFilter;
				const bool dstMayAbortBeforeSibling =
					!dst.commandLists.pre.empty() || !dst.commandLists.main.empty() ||
					std::any_of(dst.actions.begin(), dst.actions.end(), [](const CommandListAction &a) {
						return a.kind == CommandListActionKind::ControlFlow ||
							a.kind == CommandListActionKind::HandlingAbort ||
							a.kind == CommandListActionKind::Run ||
							a.kind == CommandListActionKind::CheckTextureOverride;
					});
				if (!dstMayAbortBeforeSibling)
					dst.handlingSkip |= config.handlingSkip;
				dst.actions.insert(dst.actions.end(),
					std::make_move_iterator(config.actions.begin()),
					std::make_move_iterator(config.actions.end()));
				dst.commandLists.pre.insert(dst.commandLists.pre.end(),
					std::make_move_iterator(config.commandLists.pre.begin()),
					std::make_move_iterator(config.commandLists.pre.end()));
				dst.commandLists.main.insert(dst.commandLists.main.end(),
					std::make_move_iterator(config.commandLists.main.begin()),
					std::make_move_iterator(config.commandLists.main.end()));
				dst.commandLists.post.insert(dst.commandLists.post.end(),
					std::make_move_iterator(config.commandLists.post.begin()),
					std::make_move_iterator(config.commandLists.post.end()));
			}
		}
	}
}




enum class NumericMatchOp
{
	Equal,
	NotEqual,
	Less,
	LessEqual,
	Greater,
	GreaterEqual
};

class NumericMatch
{
public:
	NumericMatchOp op = NumericMatchOp::Equal;
	uint32_t value = 0;
	bool enabled = false;
	bool isConstant = true;
	migoto::FuzzyNumericMatch fuzzy{};

	bool IsExactConstant() const noexcept
	{
		return enabled && isConstant && op == NumericMatchOp::Equal;
	}

	bool Matches(uint32_t actual, uint64_t resolution = 0) const noexcept
	{
		if (!enabled)
			return true;
		if (isConstant) {
			switch (op) {
			case NumericMatchOp::Equal:
				return actual == value;
			case NumericMatchOp::NotEqual:
				return actual != value;
			case NumericMatchOp::Less:
				return actual < value;
			case NumericMatchOp::LessEqual:
				return actual <= value;
			case NumericMatchOp::Greater:
				return actual > value;
			case NumericMatchOp::GreaterEqual:
				return actual >= value;
			default:
				return false;
			}
		}
		const auto resolveOperand = [resolution, this](migoto::FuzzyMatchOperandType type) -> unsigned {
			switch (type) {
			case migoto::FuzzyMatchOperandType::VALUE:
				return fuzzy.val;
			case migoto::FuzzyMatchOperandType::RES_WIDTH:
				return static_cast<unsigned>(resolution >> 32);
			case migoto::FuzzyMatchOperandType::RES_HEIGHT:
				return static_cast<unsigned>(resolution & 0xFFFFFFFFu);
			default:
				return 0u;
			}
		};
		if (fuzzy.uses_resolution() && resolution == 0)
			return false;
		unsigned effective = resolveOperand(fuzzy.rhs_type1);
		if (fuzzy.rhs_type2 != migoto::FuzzyMatchOperandType::VALUE)
			effective *= resolveOperand(fuzzy.rhs_type2);
		return fuzzy.matches_common(actual, effective);
	}
};

struct TextureMatchViewContext
{
	uint32_t extraBindFlags = 0;
	uint32_t extraMiscFlags = 0;
	uint32_t extraCpuAccessFlags = 0;
	bool hasExtraCpuAccessFlags = false;
	uint32_t structureByteStride = 0;
	uint64_t uavByteWidth = 0;
	bool hasUavByteWidth = false;
};

class TextureDimensionMatch
{
public:
	enum Usage : unsigned { Default, Immutable, Dynamic, Staging, UsageCount };
	Usage usage = Default;
	static std::optional<Usage> UsageForHeap(UINT heapType)
	{
		switch (heapType) {
		case D3D12_HEAP_TYPE_DEFAULT: return Default;
		case D3D12_HEAP_TYPE_UPLOAD:
		case D3D12_HEAP_TYPE_GPU_UPLOAD: return Dynamic;
		case D3D12_HEAP_TYPE_READBACK: return Staging;
		default: return std::nullopt;
		}
	}

	static size_t UsagesForResource(UINT heapType, const D3D12_RESOURCE_DESC &desc, Usage (&out)[2],
		D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN)
	{
		switch (heapType) {
		case D3D12_HEAP_TYPE_DEFAULT: {
			size_t count = 0;
			out[count++] = Default;
			constexpr D3D12_RESOURCE_FLAGS kWritableFlags =
				D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
				D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if ((desc.Flags & kWritableFlags) == 0)
				out[count++] = Immutable;
			return count;
		}
		case D3D12_HEAP_TYPE_UPLOAD:
		case D3D12_HEAP_TYPE_GPU_UPLOAD:
			out[0] = Dynamic;
			return 1;
		case D3D12_HEAP_TYPE_READBACK:
			out[0] = Staging;
			return 1;
		case D3D12_HEAP_TYPE_CUSTOM:
			if (cpuPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK) {
				out[0] = Staging;
				out[1] = Dynamic;
				return 2;
			}
			if (cpuPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE) {
				out[0] = Dynamic;
				return 1;
			}
			return 0;
		default:
			return 0;
		}
	}

	static uint32_t InferCpuAccessFlags(UINT heapType, const TextureMatchViewContext &viewCtx)
	{
		if (viewCtx.hasExtraCpuAccessFlags)
			return viewCtx.extraCpuAccessFlags;
		switch (heapType) {
		case D3D12_HEAP_TYPE_UPLOAD:
		case D3D12_HEAP_TYPE_GPU_UPLOAD:
			return static_cast<uint32_t>(ResourceCPUAccessFlags::WRITE);
		case D3D12_HEAP_TYPE_READBACK:
			return static_cast<uint32_t>(ResourceCPUAccessFlags::READ);
		default:
			return 0u;
		}
	}

	static uint32_t InferBindFlags(const D3D12_RESOURCE_DESC &desc, UINT heapType, uint32_t extraBindFlags)
	{
		using Bind = CustomResourceBindFlags;
		uint32_t flags = extraBindFlags;
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
			flags |= static_cast<uint32_t>(Bind::RENDER_TARGET);
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
			flags |= static_cast<uint32_t>(Bind::DEPTH_STENCIL);
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
			flags |= static_cast<uint32_t>(Bind::UNORDERED_ACCESS);
		if (heapType != D3D12_HEAP_TYPE_READBACK &&
			!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
			if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || extraBindFlags == 0)
				flags |= static_cast<uint32_t>(Bind::SHADER_RESOURCE);
		}
		return flags;
	}

	static uint32_t InferMiscFlags(const D3D12_RESOURCE_DESC &desc, const TextureMatchViewContext &viewCtx)
	{
		uint32_t flags = viewCtx.extraMiscFlags;
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && viewCtx.structureByteStride != 0)
			flags |= static_cast<uint32_t>(ResourceMiscFlags::BufferStructured);
		if (desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
			flags |= static_cast<uint32_t>(ResourceMiscFlags::Tiled);
		return flags;
	}

	migoto::FuzzyNumericMatch width, height, depth, array, mips, samples, sampleQuality, byteWidth, stride, uavBytes;
	bool hasUavBytes = false;
	std::optional<DXGI_FORMAT> format;
	D3D12_RESOURCE_DIMENSION type = D3D12_RESOURCE_DIMENSION_UNKNOWN;

	uint32_t bindMask = 0;
	uint32_t bindValue = 0;
	uint32_t miscMask = 0;
	uint32_t miscValue = 0;
	uint32_t cpuAccessMask = 0;
	uint32_t cpuAccessValue = 0;

	bool SetBindFlags(const std::wstring &setting)
	{
		unsigned value, mask;
		std::wstring token;
		if (migoto::ParseMaskedFlags(setting, value, mask, CustomResourceBindFlagNames, token) !=
				migoto::MaskedFlagsResult::Parsed || (value & ~mask))
			return false;
		bindMask = mask;
		bindValue = value;
		return true;
	}

	bool SetMiscFlags(const std::wstring &setting)
	{
		unsigned value, mask;
		std::wstring token;
		if (migoto::ParseMaskedFlags(setting, value, mask, ResourceMiscFlagNames, token) !=
				migoto::MaskedFlagsResult::Parsed || (value & ~mask))
			return false;
		miscMask = mask;
		miscValue = value;
		return true;
	}

	migoto::FuzzyNumericMatch *FindField(std::wstring_view key)
	{
		if (key == L"match_byte_width") return &byteWidth;
		if (key == L"match_stride") return &stride;
		if (key == L"match_width") return &width;
		if (key == L"match_height") return &height;
		if (key == L"match_depth") return &depth;
		if (key == L"match_array") return &array;
		if (key == L"match_mips") return &mips;
		if (key == L"match_msaa") return &samples;
		if (key == L"match_msaa_quality") return &sampleQuality;
		return nullptr;
	}

	bool SupportsType(D3D12_RESOURCE_DIMENSION dimension) const
	{
		if (type != D3D12_RESOURCE_DIMENSION_UNKNOWN && dimension != type)
			return false;
		using Op = migoto::FuzzyMatchOp;
		if (dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
				(byteWidth.op != Op::ALWAYS || stride.op != Op::ALWAYS || hasUavBytes))
			return false;
		if (dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
				(samples.op != Op::ALWAYS || sampleQuality.op != Op::ALWAYS))
			return false;
		switch (dimension) {
		case D3D12_RESOURCE_DIMENSION_BUFFER:
			return !format && width.op == Op::ALWAYS && height.op == Op::ALWAYS &&
				depth.op == Op::ALWAYS && array.op == Op::ALWAYS && mips.op == Op::ALWAYS;
		case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return height.op == Op::ALWAYS && depth.op == Op::ALWAYS;
		case D3D12_RESOURCE_DIMENSION_TEXTURE2D: return depth.op == Op::ALWAYS;
		case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return array.op == Op::ALWAYS;
		default: return false;
		}
	}

	bool Matches(const D3D12_RESOURCE_DESC &desc, uint64_t resolution,
		UINT heapType = D3D12_HEAP_TYPE_DEFAULT,
		const TextureMatchViewContext &viewCtx = {}) const
	{
		if (!SupportsType(desc.Dimension) || (format && desc.Format != *format))
			return false;
		if (bindMask && (InferBindFlags(desc, heapType, viewCtx.extraBindFlags) & bindMask) != bindValue)
			return false;
		if (miscMask && (InferMiscFlags(desc, viewCtx) & miscMask) != miscValue)
			return false;
		if (cpuAccessMask && (InferCpuAccessFlags(heapType, viewCtx) & cpuAccessMask) != cpuAccessValue)
			return false;
		const auto operand = [&](migoto::FuzzyMatchOperandType field, unsigned value) {
			using Field = migoto::FuzzyMatchOperandType;
			switch (field) {
			case Field::WIDTH: return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 0u : static_cast<unsigned>(desc.Width);
			case Field::HEIGHT: return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.Height : 0u;
			case Field::DEPTH: return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? unsigned(desc.DepthOrArraySize) : 0u;
			case Field::ARRAY: return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ? unsigned(desc.DepthOrArraySize) : 0u;
			case Field::RES_WIDTH: return static_cast<unsigned>(resolution >> 32);
			case Field::RES_HEIGHT: return static_cast<unsigned>(resolution);
			default: return value;
			}
		};
		const auto matches = [&](const migoto::FuzzyNumericMatch &expr, auto value) {
			if (expr.op == migoto::FuzzyMatchOp::ALWAYS)
				return true;
			if (!resolution && expr.uses_resolution())
				return false;
			return expr.matches_common(value, operand(expr.rhs_type1, expr.val) * operand(expr.rhs_type2, 1));
		};
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
			if (!matches(byteWidth, desc.Width) || !matches(stride, viewCtx.structureByteStride))
				return false;
			if (hasUavBytes)
				return viewCtx.hasUavByteWidth && matches(uavBytes, viewCtx.uavByteWidth);
			return true;
		}
		if (!matches(width, static_cast<unsigned>(desc.Width)) || !matches(height, desc.Height) ||
				!matches(samples, desc.SampleDesc.Count) || !matches(sampleQuality, desc.SampleDesc.Quality))
			return false;
		const auto &slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? depth : array;
		if (!matches(slices, desc.DepthOrArraySize))
			return false;
		if (mips.op == migoto::FuzzyMatchOp::ALWAYS || desc.MipLevels)
			return matches(mips, desc.MipLevels);
		// The tracker can retain the creation request. Zero requested the full
		// chain; array length never contributes to its number of levels.
		const unsigned volumeDepth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1;
		const auto largest = (std::max)({static_cast<unsigned>(desc.Width), desc.Height, volumeDepth});
		return matches(mips, static_cast<unsigned>(std::bit_width(largest)));
	}
};

class TextureOverrideConfig
{
public:
	std::wstring section;
	std::wstring originalSection;
	std::wstring sourcePath;
	std::wstring sourceDir;
	std::wstring iniNamespace;
	uint32_t hash = 0;
	std::shared_ptr<const TextureDimensionMatch> dimensions;
	float filterIndex = migoto::UnsetShaderFilterIndex;
	bool handlingSkip = false;
	std::wstring indexBufferResource;
	std::map<uint32_t, std::wstring> vertexBufferResources;
	bool hasMatchVertexCount = false;
	bool hasMatchIndexCount = false;
	bool hasMatchInstanceCount = false;
	bool hasMatchFirstVertex = false;
	bool hasMatchFirstIndex = false;
	bool matchIndexedDraw = false;
	bool hasMatchVb1Hash = false;
	uint32_t matchVb1Hash = 0;
	bool hasMatchPreSkinOutput = false;
	uint64_t matchPreSkinOutputTag = 0;
	std::wstring matchPreSkinOutputResource;
	int32_t matchNamespacePreSkinIndex = -1;
	int32_t preSkinNamespaceIndex = -1;
	uint64_t preSkinOutputProducerTag = 0;
	bool hasMatchFirstInstance = false;
	bool hasMatchUavBytes = false;
	bool hasCsHash = false;
	std::map<uint32_t, uint32_t> preSkinMatchCsSrvHashes;
	std::map<uint32_t, std::wstring> preSkinCsSrvResources;
	std::optional<std::vector<uint32_t>> preSkinVertexCountOffsets;
	bool nativePaletteDrawCapture = false;
	bool nativePaletteGpuHistory = false;
	uint32_t nativePaletteGpuPeerRole = 0;
	std::wstring nativePaletteRecording;
	std::wstring nativePreviousPaletteRecording;
	std::wstring nativePreSkinCommandList;
	std::wstring nativePreSkinPaletteResource;
	std::wstring nativePreSkinOutputResource;
	uint32_t nativePaletteSrvSlot = 2;
	uint32_t nativePaletteSrvSpace = 0;
	uint32_t preSkinMatchCsBoneCount = 0;
	bool hasPreSkinMatchCsBoneCount = false;
	// Unconditional replacement resource for "this = X" written at the top
	// level of the section (fast path). "this =" lines nested inside if/else
	// never land here: they are branch-dependent, so the parser records them
	// as SetThisResource actions and only arms this flag so the match stage
	// still treats the section as a texture-content replacement target.
	std::wstring drawReplaceThisResource;
	bool hasConditionalThisReplacement = false;
	// Section explicitly unbinds an IA binding ("ib = null" / "vbN = null").
	// Kept for classification/diagnostics; the runtime relies on
	// handling=skip for the swallow semantics.
	bool explicitNullBindings = false;
	NumericMatch matchVertexCount;
	NumericMatch matchIndexCount;
	NumericMatch matchInstanceCount;
	NumericMatch matchFirstVertex;
	NumericMatch matchFirstIndex;
	NumericMatch matchFirstInstance;
	migoto::FuzzyNumericMatch matchUavBytes;
	uint64_t csHash = 0;
	bool hasMatchPriority = false;
	int matchPriority = 0;
	int allowDuplicateHash = 0;
	bool hasVertexLimitRaise = false;
	uint32_t overrideByteStride = 0;
	uint32_t overrideVertexCount = 0;
	uint64_t overrideByteWidth = 0;
	uint32_t uavByteStride = 0;
	uint64_t overrideNumElements = 0;
	// Creation-time resource overrides & behavior flags (DX11 TextureOverride parity)
	DXGI_FORMAT overrideFormat = DXGI_FORMAT_UNKNOWN;
	bool hasOverrideFormat = false;
	int overrideWidth = -1;
	int overrideHeight = -1;
	float overrideWidthMultiply = 1.0f;
	float overrideHeightMultiply = 1.0f;
	bool hasWidthMultiply = false;
	bool hasHeightMultiply = false;
	std::vector<uint32_t> iterations;
	bool expandRegionCopy = false;
	bool denyCpuRead = false;
	CommandListLinks commandLists;
	std::vector<CommandListAction> actions;

	bool HasCreationDescOverride() const
	{
		return hasOverrideFormat || overrideWidth > 0 || overrideHeight > 0 ||
			hasWidthMultiply || hasHeightMultiply || overrideByteWidth != 0;
	}

	bool HasCreationBehaviorOverride() const
	{
		return expandRegionCopy || denyCpuRead;
	}

	bool MatchesUavBytes(uint64_t bytes) const
	{
		if (!hasMatchUavBytes || matchUavBytes.op == migoto::FuzzyMatchOp::ALWAYS)
			return true;
		return matchUavBytes.matches_common(bytes, matchUavBytes.val);
	}
};

using TextureOverrideList = std::vector<TextureOverrideConfig>;
using TextureOverrideMap = std::unordered_map<uint32_t, TextureOverrideList>;

class MigotoTextureOverrideParser
{
public:
	static bool ParseHash(const std::wstring &text, uint32_t *value);
	static void ParseSections(
		const IniDocument &ini, TextureOverrideMap *textureOverrides, std::vector<std::wstring> *warnings = nullptr,
		const IniNumericParseContext &context = {});
};




class MigotoTextureOverrideParserText
{
public:
static bool ParseSrvIndexedKey(
	const std::wstring &key, const wchar_t *prefix, const wchar_t *suffix,
	uint32_t *index)
{
	if (!index || !MigotoIniCommandListUtils::StartsWithI(key, prefix))
		return false;

	const size_t prefixLength = wcslen(prefix);
	const size_t suffixLength = suffix ? wcslen(suffix) : 0;
	if (key.size() <= prefixLength + suffixLength)
		return false;
	if (suffixLength) {
		std::wstring keySuffix = key.substr(key.size() - suffixLength);
		if (IniDocumentText::ToLower(keySuffix) != IniDocumentText::ToLower(suffix))
			return false;
	}

	const std::wstring digits = key.substr(
		prefixLength, key.size() - prefixLength - suffixLength);
	if (digits.empty())
		return false;

	uint32_t parsed = 0;
	for (wchar_t ch : digits) {
		if (ch < L'0' || ch > L'9')
			return false;
		const uint32_t digit = static_cast<uint32_t>(ch - L'0');
		if (parsed > (UINT32_MAX - digit) / 10)
			return false;
		parsed = parsed * 10 + digit;
	}

	*index = parsed;
	return true;
}

static bool ParseUInt(const std::wstring &text, uint32_t *value);
static bool ParseNumericMatch(const std::wstring &text, NumericMatch *match);
static bool ParseUInt64(const std::wstring &text, uint64_t *value);
static std::wstring ResolveResourceReference(
	const std::wstring &value, const std::wstring &iniNamespace);

};

inline bool MigotoTextureOverrideParser::ParseHash(const std::wstring &text, uint32_t *value)
{
	if (!value)
		return false;

	std::wstring trimmed = IniDocumentText::Trim(text);
	if (trimmed.rfind(L"0x", 0) == 0 || trimmed.rfind(L"0X", 0) == 0)
		trimmed = trimmed.substr(2);
	if (trimmed.empty() || trimmed.size() > 8)
		return false;

	uint32_t parsed = 0;
	for (wchar_t ch : trimmed) {
		unsigned digit = 0;
		if (ch >= L'0' && ch <= L'9')
			digit = ch - L'0';
		else if (ch >= L'a' && ch <= L'f')
			digit = ch - L'a' + 10;
		else if (ch >= L'A' && ch <= L'F')
			digit = ch - L'A' + 10;
		else
			return false;
		parsed = (parsed << 4) | digit;
	}

	*value = parsed;
	return true;
}

inline bool MigotoTextureOverrideParserText::ParseUInt(const std::wstring &text, uint32_t *value)
{
	if (!value)
		return false;

	std::wstring trimmed = IniDocumentText::Trim(text);
	if (trimmed.empty())
		return false;

	wchar_t *end = nullptr;
	unsigned long parsed = std::wcstoul(trimmed.c_str(), &end, 0);
	if (!end || *IniDocumentText::Trim(end).c_str())
		return false;

	*value = static_cast<uint32_t>(parsed);
	return true;
}

inline bool MigotoTextureOverrideParserText::ParseNumericMatch(const std::wstring &text, NumericMatch *match)
{
	if (!match)
		return false;

	std::wstring value = IniDocumentText::Trim(text);
	if (value.empty())
		return false;

	NumericMatchOp op = NumericMatchOp::Equal;
	std::wstring operand = value;
	if (operand.rfind(L"<=", 0) == 0) {
		op = NumericMatchOp::LessEqual;
		operand = IniDocumentText::Trim(operand.substr(2));
	} else if (operand.rfind(L">=", 0) == 0) {
		op = NumericMatchOp::GreaterEqual;
		operand = IniDocumentText::Trim(operand.substr(2));
	} else if (operand.rfind(L"!=", 0) == 0) {
		op = NumericMatchOp::NotEqual;
		operand = IniDocumentText::Trim(operand.substr(2));
	} else if (operand.rfind(L"!", 0) == 0) {
		op = NumericMatchOp::NotEqual;
		operand = IniDocumentText::Trim(operand.substr(1));
	} else if (operand.rfind(L"=", 0) == 0) {
		op = NumericMatchOp::Equal;
		operand = IniDocumentText::Trim(operand.substr(1));
	} else if (operand.rfind(L"<", 0) == 0) {
		op = NumericMatchOp::Less;
		operand = IniDocumentText::Trim(operand.substr(1));
	} else if (operand.rfind(L">", 0) == 0) {
		op = NumericMatchOp::Greater;
		operand = IniDocumentText::Trim(operand.substr(1));
	}

	uint32_t parsed = 0;
	if (MigotoTextureOverrideParserText::ParseUInt(operand, &parsed)) {
		match->op = op;
		match->value = parsed;
		match->enabled = true;
		match->isConstant = true;
		match->fuzzy = {};
		return true;
	}

	// Fallback to DX11 FuzzyNumericMatch expressions (e.g. res_width * 2 / 3, <= res_height).
	std::wstring normalized = IniDocumentText::ToLower(value);
	if (normalized.rfind(L"!=", 0) == 0)
		normalized.erase(1, 1);
	if (normalized.empty() || normalized.find_last_of(L" =!<>*/") == normalized.size() - 1)
		return false;
	migoto::FuzzyNumericMatch fuzzy{};
	const wchar_t *error = nullptr;
	const auto res = migoto::ParseFuzzyNumericMatch(normalized.c_str(), &fuzzy, error);
	if (res == migoto::FuzzyParseResult::Invalid)
		return false;
	if (res == migoto::FuzzyParseResult::ZeroDivisor) {
		wchar_t *end = nullptr;
		std::wcstoul(error, &end, 10);
		if (!end || *end)
			return false;
	}
	// Draw-context selectors only support numeric values and res_width/res_height.
	const auto validDrawOperand = [](migoto::FuzzyMatchOperandType t) {
		return t == migoto::FuzzyMatchOperandType::VALUE ||
			t == migoto::FuzzyMatchOperandType::RES_WIDTH ||
			t == migoto::FuzzyMatchOperandType::RES_HEIGHT;
	};
	if (!validDrawOperand(fuzzy.rhs_type1) || !validDrawOperand(fuzzy.rhs_type2))
		return false;

	switch (fuzzy.op) {
	case migoto::FuzzyMatchOp::EQUAL: match->op = NumericMatchOp::Equal; break;
	case migoto::FuzzyMatchOp::NOT_EQUAL: match->op = NumericMatchOp::NotEqual; break;
	case migoto::FuzzyMatchOp::LESS: match->op = NumericMatchOp::Less; break;
	case migoto::FuzzyMatchOp::LESS_EQUAL: match->op = NumericMatchOp::LessEqual; break;
	case migoto::FuzzyMatchOp::GREATER: match->op = NumericMatchOp::Greater; break;
	case migoto::FuzzyMatchOp::GREATER_EQUAL: match->op = NumericMatchOp::GreaterEqual; break;
	default: return false;
	}
	match->fuzzy = fuzzy;
	match->enabled = true;
	if (fuzzy.rhs_type1 == migoto::FuzzyMatchOperandType::VALUE &&
		fuzzy.rhs_type2 == migoto::FuzzyMatchOperandType::VALUE) {
		match->isConstant = true;
		match->value = fuzzy.denominator ? (fuzzy.val * fuzzy.numerator / fuzzy.denominator) : 0u;
	} else {
		match->isConstant = false;
		match->value = 0;
	}
	return true;
}

inline bool MigotoTextureOverrideParserText::ParseUInt64(const std::wstring &text, uint64_t *value)
{
	if (!value)
		return false;

	std::wstring trimmed = IniDocumentText::Trim(text);
	if (trimmed.empty())
		return false;

	wchar_t *end = nullptr;
	unsigned long long parsed = std::wcstoull(trimmed.c_str(), &end, 0);
	if (!end || *IniDocumentText::Trim(end).c_str())
		return false;

	*value = static_cast<uint64_t>(parsed);
	return true;
}

inline std::wstring MigotoTextureOverrideParserText::ResolveResourceReference(
	const std::wstring &value, const std::wstring &iniNamespace)
{
	return MigotoCommandListParserText::ResolveResourceReference(value, iniNamespace);
}

inline void MigotoTextureOverrideParser::ParseSections(
	const IniDocument &ini, TextureOverrideMap *textureOverrides, std::vector<std::wstring> *warnings,
	const IniNumericParseContext &context)
{
	if (!textureOverrides)
		return;

	textureOverrides->clear();
	std::vector<const IniSection *> sections;
	for (const auto &section : ini.Sections())
		if (MigotoIniCommandListUtils::StartsWithI(section.name, L"TextureOverride"))
			sections.push_back(&section);
	// DX11 samples load-time expressions in the order of its case-insensitive section map.
	std::sort(sections.begin(), sections.end(), [](const IniSection *a, const IniSection *b) {
		return _wcsicmp(a->name.c_str(), b->name.c_str()) < 0;
	});
	for (const auto *source : sections) {
		const auto &section = *source;

		TextureOverrideConfig config;
		config.section = section.name;
		config.originalSection = section.originalName.empty() ? section.name : section.originalName;
		config.sourcePath = section.sourcePath;
		config.sourceDir = section.sourceDir;
		config.iniNamespace = section.iniNamespace;
		bool hasHash = false;
		bool hasHashKey = false;
		bool hasDimension = false;
		bool hasUavBytesEntry = false;
		bool validDimensions = true;
		TextureDimensionMatch dimensions;
		const IniEntry *formatEntry = nullptr;
		const IniEntry *bindFlagsEntry = nullptr;
		const IniEntry *miscFlagsEntry = nullptr;
		const IniEntry *cpuAccessEntry = nullptr;
		const IniEntry *usageEntry = nullptr;
		const auto parseDrawMatch = [&](const std::wstring &value, NumericMatch &match, bool &hasMatch) {
			if (MigotoTextureOverrideParserText::ParseNumericMatch(value, &match))
				hasMatch = true;
			else
				validDimensions = false;
		};
		// Control-flow nesting depth of the entry being processed. Binding
		// directives (ib/vbN/ps-tN/vs-tN/this) written under if/else are
		// branch-dependent: DX11 defers them to draw time and evaluates the
		// branch, so they must stay in the runtime action stream instead of
		// the load-time static capture, which cannot express conditions.
		int branchDepth = 0;
		// Parses a binding entry into an action and appends it to the
		// section's runtime stream (ResolveActionReferences mirrors the
		// static branches so both paths resolve namespaced resources the
		// same way).
		auto appendBindingAction = [&config, &section, &ini](const IniEntry &entry, const std::wstring &key) {
			CommandListAction action;
			if (MigotoCommandListParser::ParseActionFromEntry(key, IniDocumentText::Trim(entry.value), &action, &entry, section.name, &ini)) {
				MigotoCommandListParser::PreserveResourceAssignmentName(entry, &action);
				MigotoCommandListParser::ResolveActionReferences(&action, entry.iniNamespace);
				config.actions.push_back(action);
			}
		};
		std::vector<std::pair<uint32_t, std::wstring>> pendingPreSkinCsSrvs;
		std::wstring pendingStaticThisResource;
		CommandListDeclarations localScope(nullptr);

			for (const IniEntry &entry : section.entries) {
				CommandListAction rawAction;
				if (MigotoCommandListParser::ParseActionFromRawLine(entry.rawLine, &rawAction) &&
					(!entry.hasEquals || rawAction.kind == CommandListActionKind::ControlFlow)) {
					UpdateCommandBranchDepth(rawAction, branchDepth);
					MigotoCommandListParser::ResolveActionReferences(&rawAction, entry.iniNamespace);
					if (localScope.Observe(rawAction))
						config.actions.push_back(rawAction);
					continue;
				}
				if (!entry.hasEquals)
					continue;

				std::wstring key = IniDocumentText::ToLower(entry.key);

			if (key == L"hash") {
				hasHashKey = true;
				uint32_t hash = 0;
				if (!MigotoTextureOverrideParser::ParseHash(entry.value, &hash))
					continue;
				config.hash = hash;
				hasHash = true;
				continue;
			}

			if (key == L"handling") {
				std::wstring value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				if (value == L"skip" || value == L"abort") {
					if (value == L"skip")
						config.handlingSkip |= branchDepth == 0;
					CommandListAction action;
					if (MigotoCommandListParser::ParseActionFromEntry(key, value, &action, &entry)) {
						MigotoCommandListParser::ResolveActionReferences(&action, entry.iniNamespace);
						config.actions.push_back(action);
					}
				}
				continue;
			}

			if (key == L"ib") {
				const std::wstring trimmedVal = IniDocumentText::Trim(entry.value);
				if (MigotoIniCommandListUtils::EqualsI(trimmedVal, L"null")) {
					config.explicitNullBindings = true;
					if (branchDepth == 0)
						config.indexBufferResource.clear();
					appendBindingAction(entry, key);
					continue;
				}
				const bool bareResource = branchDepth == 0 &&
					MigotoIniCommandListUtils::IsResourceAssignmentKey(trimmedVal) &&
					trimmedVal.find_first_of(L" \t") == std::wstring::npos &&
					trimmedVal.find(L"->") == std::wstring::npos;
				if (bareResource) {
					config.indexBufferResource =
						MigotoTextureOverrideParserText::ResolveResourceReference(trimmedVal, entry.iniNamespace);
				} else if (branchDepth == 0) {
					config.indexBufferResource.clear();
				}
				appendBindingAction(entry, key);
				continue;
			}

			uint32_t vbSlot = 0;
			if (MigotoCommandListParserText::ParseVertexBufferTarget(key, &vbSlot) &&
			    vbSlot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
				const std::wstring trimmedVal = IniDocumentText::Trim(entry.value);
				if (MigotoIniCommandListUtils::EqualsI(trimmedVal, L"null")) {
					config.explicitNullBindings = true;
					if (branchDepth == 0)
						config.vertexBufferResources.erase(vbSlot);
					appendBindingAction(entry, key);
					continue;
				}
				const bool bareResource = branchDepth == 0 &&
					MigotoIniCommandListUtils::IsResourceAssignmentKey(trimmedVal) &&
					trimmedVal.find_first_of(L" \t") == std::wstring::npos &&
					trimmedVal.find(L"->") == std::wstring::npos;
				if (bareResource) {
					config.vertexBufferResources[vbSlot] =
						MigotoTextureOverrideParserText::ResolveResourceReference(trimmedVal, entry.iniNamespace);
				} else if (branchDepth == 0) {
					config.vertexBufferResources.erase(vbSlot);
				}
				appendBindingAction(entry, key);
				continue;
			}
			if (key.size() > 2 && key.starts_with(L"vb") &&
			    std::all_of(key.begin() + 2, key.end(), [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; })) {
				if (warnings)
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" vertex-buffer slot out of range: " + entry.key);
				continue;
			}


			if (key == L"match_bind_flags") {
				hasDimension = true;
				if (!bindFlagsEntry)
					bindFlagsEntry = &entry;
				continue;
			}
			if (key == L"match_misc_flags") {
				hasDimension = true;
				if (!miscFlagsEntry)
					miscFlagsEntry = &entry;
				continue;
			}
			if (key == L"match_cpu_access_flags") {
				hasDimension = true;
				if (!cpuAccessEntry)
					cpuAccessEntry = &entry;
				continue;
			}
			if (key == L"match_format") {
				if (entry.value.empty()) {
					if (warnings)
						warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
							L" empty match_format in [" + config.originalSection + L"]");
					continue;
				}
				if (!formatEntry)
					formatEntry = &entry;
				hasDimension = true;
				continue;
			}
			if (auto *expr = dimensions.FindField(key)) {
				hasDimension = true;
				const auto value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				const wchar_t *error = nullptr;
				const auto parsed = migoto::ParseFuzzyNumericMatch(value.c_str(), expr, error);
				if (value.empty() || value.find_last_of(L" =!<>*/") == value.size() - 1 ||
					parsed == migoto::FuzzyParseResult::Invalid)
					validDimensions = false;
				if (parsed == migoto::FuzzyParseResult::ZeroDivisor) {
					wchar_t *end = nullptr;
					std::wcstoul(error, &end, 10);
					if (*end)
						validDimensions = false;
					DX12_LOG("TextureOverride", "section=%ls,zero_divisor_using_one", config.section.c_str());
				}
				continue;
			}
			if (key == L"match_type") {
				hasDimension = true;
				auto value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				constexpr std::wstring_view prefix = L"d3d11_resource_dimension_";
				if (value.starts_with(prefix))
					value.erase(0, prefix.size());
				if (value == L"buffer") dimensions.type = D3D12_RESOURCE_DIMENSION_BUFFER;
				else if (value == L"texture1d") dimensions.type = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
				else if (value == L"texture2d") dimensions.type = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				else if (value == L"texture3d") dimensions.type = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
				else validDimensions = false;
				continue;
			}
			if (key == L"match_usage") {
				hasDimension = true;
				if (!usageEntry)
					usageEntry = &entry;
				continue;
			}
			if (key == L"match_vertex_count") {
				parseDrawMatch(entry.value, config.matchVertexCount, config.hasMatchVertexCount);
				continue;
			}

			if (key == L"match_index_count") {
				parseDrawMatch(entry.value, config.matchIndexCount, config.hasMatchIndexCount);
				continue;
			}

			if (key == L"match_instance_count") {
				parseDrawMatch(entry.value, config.matchInstanceCount, config.hasMatchInstanceCount);
				continue;
			}

			if (key == L"match_first_vertex") {
				parseDrawMatch(entry.value, config.matchFirstVertex, config.hasMatchFirstVertex);
				continue;
			}

			if (key == L"match_first_index") {
				parseDrawMatch(entry.value, config.matchFirstIndex, config.hasMatchFirstIndex);
				continue;
			}
			if (key == L"match_indexed_draw") {
				uint32_t value = 0;
				config.matchIndexedDraw = MigotoTextureOverrideParserText::ParseUInt(entry.value, &value) && value == 1;
				continue;
			}
			if (key == L"match_vb1_hash") {
				uint32_t value = 0;
				if (MigotoTextureOverrideParser::ParseHash(entry.value, &value)) {
					config.matchVb1Hash = value;
					config.hasMatchVb1Hash = true;
				}
				continue;
			}
			if (key == L"match_preskin_output") {
				config.matchPreSkinOutputResource = MigotoTextureOverrideParserText::ResolveResourceReference(
					IniDocumentText::Trim(entry.value), entry.iniNamespace);
				config.hasMatchPreSkinOutput = !config.matchPreSkinOutputResource.empty();
				continue;
			}

			if (key == L"match_first_instance") {
				parseDrawMatch(entry.value, config.matchFirstInstance, config.hasMatchFirstInstance);
				continue;
			}

			if (key == L"match_priority")
				continue;

			if (key == L"allow_duplicate_hash") {
				const std::wstring value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				bool parsedBool = false;
				if (value == L"2" || value == L"overrule") {
					config.allowDuplicateHash = 2;
				} else if (migoto::ReadIniBooleanAlias(value, parsedBool)) {
					config.allowDuplicateHash = parsedBool ? 1 : 0;
				} else if (warnings) {
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid allow_duplicate_hash=" + entry.value);
				}
				continue;
			}

			if (key == L"cs_hash") {
				uint64_t value = 0;
				if (MigotoShaderOverrideParser::ParseHash(entry.value, &value)) {
					config.csHash = value;
					config.hasCsHash = true;
				} else {
					validDimensions = false;
					if (warnings)
						warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
							L" invalid cs_hash=" + entry.value + L" (expected up to 16 hexadecimal digits)");
				}
				continue;
			}

			if (key == L"original_vertex_count_offset") {
				auto &offsets = config.preSkinVertexCountOffsets.emplace();
				for (size_t start = 0; ; ) {
					const size_t separator = entry.value.find(L',', start);
					const auto token = IniDocumentText::Trim(entry.value.substr(start,
						separator == std::wstring::npos ? separator : separator - start));
					uint32_t offset = 0;
					if (token.empty() || token.front() == L'-' ||
						!MigotoTextureOverrideParserText::ParseUInt(token, &offset) ||
						offset % sizeof(uint32_t)) {
						offsets.clear();
						if (warnings)
							warnings->push_back(L"Invalid original_vertex_count_offset in [" + section.name + L"]");
						break;
					}
					offsets.push_back(offset);
					if (separator == std::wstring::npos)
						break;
					start = separator + 1;
				}
				continue;
			}
			if (key == L"match_uav_bytes") {
				hasUavBytesEntry = true;
				const auto value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				const wchar_t *error = nullptr;
				migoto::FuzzyNumericMatch parsedExpr;
				const auto parsed = migoto::ParseFuzzyNumericMatch(value.c_str(), &parsedExpr, error);
				if (value.empty() || value.find_last_of(L" =!<>*/") == value.size() - 1 ||
					parsed == migoto::FuzzyParseResult::Invalid) {
					validDimensions = false;
					if (warnings)
						warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
							L" invalid match_uav_bytes=" + entry.value + L" in [" + config.originalSection + L"]");
				} else {
					if (parsed == migoto::FuzzyParseResult::ZeroDivisor) {
						wchar_t *end = nullptr;
						std::wcstoul(error, &end, 10);
						if (*end)
							validDimensions = false;
						DX12_LOG("TextureOverride", "section=%ls,zero_divisor_using_one", config.section.c_str());
					}
					config.matchUavBytes = parsedExpr;
					config.hasMatchUavBytes = true;
					dimensions.uavBytes = parsedExpr;
					dimensions.hasUavBytes = true;
				}
				continue;
			}
			if (key == L"cs_palette_capture_draw") {
				uint32_t value = 0;
				config.nativePaletteDrawCapture = MigotoTextureOverrideParserText::ParseUInt(entry.value, &value) && value == 1;
				continue;
			}
			if (key == L"cs_palette_gpu_history") {
				uint32_t value = 0;
				config.nativePaletteGpuHistory = MigotoTextureOverrideParserText::ParseUInt(entry.value, &value) && value == 1;
				continue;
			}
			if (key == L"cs_palette_gpu_peer") {
				if (!MigotoTextureOverrideParser::ParseHash(entry.value, &config.nativePaletteGpuPeerRole)) {
					validDimensions = false;
					if (warnings)
						warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
							L" invalid cs_palette_gpu_peer=" + entry.value);
				}
				continue;
			}
			if (key == L"cs_palette_recording" || key == L"cs_palette_previous_recording") {
				auto &name = key == L"cs_palette_recording" ? config.nativePaletteRecording : config.nativePreviousPaletteRecording;
				name = MigotoTextureOverrideParserText::ResolveResourceReference(entry.value, entry.iniNamespace);
				continue;
			}
			if (key == L"cs_preskin_command_list") {
				config.nativePreSkinCommandList = IniDocumentText::ResolveNamespacedSectionReference(
					IniDocumentText::Trim(entry.value), L"CommandList", entry.iniNamespace);
				continue;
			}
			if (key == L"cs_preskin_palette_resource") {
				config.nativePreSkinPaletteResource = MigotoTextureOverrideParserText::ResolveResourceReference(
					IniDocumentText::Trim(entry.value), entry.iniNamespace);
				continue;
			}
			if (key == L"cs_preskin_output_resource") {
				config.nativePreSkinOutputResource = MigotoTextureOverrideParserText::ResolveResourceReference(
					IniDocumentText::Trim(entry.value), entry.iniNamespace);
				continue;
			}
			if (key == L"cs_palette_srv_slot") {
				MigotoTextureOverrideParserText::ParseUInt(entry.value, &config.nativePaletteSrvSlot);
				continue;
			}
			if (key == L"cs_palette_srv_space") {
				MigotoTextureOverrideParserText::ParseUInt(entry.value, &config.nativePaletteSrvSpace);
				continue;
			}
			if (key == L"match_cs_bone_count") {
				uint32_t value = 0;
				if (MigotoTextureOverrideParserText::ParseUInt(entry.value, &value) && value > 0) {
					config.preSkinMatchCsBoneCount = value;
					config.hasPreSkinMatchCsBoneCount = true;
				}
				continue;
			}

			uint32_t srvIndex = 0;
			if (MigotoTextureOverrideParserText::ParseSrvIndexedKey(key, L"match_cs_t", L"_hash", &srvIndex)) {
				validDimensions = false;
				uint32_t value = 0;
				if (MigotoTextureOverrideParser::ParseHash(entry.value, &value))
					config.preSkinMatchCsSrvHashes[srvIndex] = value;
				continue;
			}

			if (MigotoTextureOverrideParserText::ParseSrvIndexedKey(key, L"match_srv", L"_hash", &srvIndex)) {
				validDimensions = false;
				uint32_t value = 0;
				if (MigotoTextureOverrideParser::ParseHash(entry.value, &value))
					config.preSkinMatchCsSrvHashes[srvIndex] = value;
				continue;
			}

			if (MigotoTextureOverrideParserText::ParseSrvIndexedKey(key, L"cs-t", L"", &srvIndex)) {
				const std::wstring trimmedVal = IniDocumentText::Trim(entry.value);
				const bool bareResource = branchDepth == 0 &&
					MigotoIniCommandListUtils::IsResourceAssignmentKey(trimmedVal) &&
					trimmedVal.find_first_of(L" \t") == std::wstring::npos &&
					trimmedVal.find(L"->") == std::wstring::npos;
				if (bareResource) {
					pendingPreSkinCsSrvs.emplace_back(srvIndex,
						MigotoTextureOverrideParserText::ResolveResourceReference(trimmedVal, entry.iniNamespace));
				}
				appendBindingAction(entry, key);
				continue;
			}

			if (MigotoTextureOverrideParserText::ParseSrvIndexedKey(key, L"srv", L"", &srvIndex)) {
				config.preSkinCsSrvResources[srvIndex] =
					MigotoTextureOverrideParserText::ResolveResourceReference(IniDocumentText::Trim(entry.value), entry.iniNamespace);
				continue;
			}

			if (key == L"this") {
				const std::wstring trimmedVal = IniDocumentText::Trim(entry.value);
				const bool bareResource = branchDepth == 0 &&
					MigotoIniCommandListUtils::IsResourceAssignmentKey(trimmedVal) &&
					trimmedVal.find_first_of(L" \t") == std::wstring::npos &&
					trimmedVal.find(L"->") == std::wstring::npos;
				if (bareResource) {
					pendingStaticThisResource =
						MigotoTextureOverrideParserText::ResolveResourceReference(trimmedVal, entry.iniNamespace);
				} else {
					config.hasConditionalThisReplacement = true;
					pendingStaticThisResource.clear();
				}
				appendBindingAction(entry, key);
				continue;
			}

			if (key == L"override_byte_stride") {
				uint32_t value = 0;
				if (MigotoTextureOverrideParserText::ParseUInt(entry.value, &value)) {
					config.overrideByteStride = value;
					config.hasVertexLimitRaise = true;
				}
				continue;
			}

			if (key == L"override_vertex_count") {
				uint32_t value = 0;
				if (MigotoTextureOverrideParserText::ParseUInt(entry.value, &value)) {
					config.overrideVertexCount = value;
					config.hasVertexLimitRaise = true;
				}
				continue;
			}

			if (key == L"override_byte_width") {
				uint64_t value = 0;
				if (MigotoTextureOverrideParserText::ParseUInt64(entry.value, &value) && value > 0) {
					config.overrideByteWidth = value;
					config.hasVertexLimitRaise = true;
				} else if (warnings) {
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid override_byte_width=" + entry.value + L" in [" + config.originalSection + L"]");
				}
				continue;
			}

			if (key == L"uav_byte_stride") {
				uint32_t value = 0;
				if (MigotoTextureOverrideParserText::ParseUInt(entry.value, &value)) {
					config.uavByteStride = value;
					config.hasVertexLimitRaise = true;
				}
				continue;
			}

			if (key == L"format") {
				const auto trimmed = IniDocumentText::Trim(entry.value);
				if (!trimmed.empty() && trimmed != L"-1") {
					const auto named = ParseFormatString(trimmed.c_str(), true);
					if (named != static_cast<DXGI_FORMAT>(-1)) {
						config.overrideFormat = named;
						config.hasOverrideFormat = true;
					} else if (const auto numeric = ReadStaticIntegerSetting(&entry, context.huntingMode, context.declarations, nullptr);
						numeric && *numeric >= 0) {
						config.overrideFormat = static_cast<DXGI_FORMAT>(*numeric);
						config.hasOverrideFormat = true;
					} else if (warnings) {
						warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
							L" invalid Format=" + entry.value + L" in [" + config.originalSection + L"]");
					}
				}
				continue;
			}

			if (key == L"width") {
				if (const auto parsed = ReadStaticIntegerSetting(&entry, context.huntingMode, context.declarations, warnings);
					parsed && *parsed > 0) {
					config.overrideWidth = *parsed;
				}
				continue;
			}

			if (key == L"height") {
				if (const auto parsed = ReadStaticIntegerSetting(&entry, context.huntingMode, context.declarations, warnings);
					parsed && *parsed > 0) {
					config.overrideHeight = *parsed;
				}
				continue;
			}

			if (key == L"width_multiply" || key == L"height_multiply") {
				const auto trimmed = IniDocumentText::Trim(entry.value);
				float parsed = 0.0f;
				bool ok = migoto::ReadIniFloatLiteral(trimmed.c_str(), parsed);
				if (!ok) {
					if (const auto expr = MigotoCommandVmUtils::ReadStaticIniExpression(
						trimmed, entry.iniNamespace, context.huntingMode, context.declarations)) {
						parsed = *expr;
						ok = true;
					}
				}
				if (ok && std::isfinite(parsed) && parsed > 0.0f) {
					if (key == L"width_multiply") {
						config.overrideWidthMultiply = parsed;
						config.hasWidthMultiply = parsed != 1.0f;
					} else {
						config.overrideHeightMultiply = parsed;
						config.hasHeightMultiply = parsed != 1.0f;
					}
				} else if (warnings) {
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid " + key + L"=" + entry.value + L" in [" + config.originalSection + L"]");
				}
				continue;
			}

			if (key == L"iteration") {
				config.iterations.clear();
				bool hadError = false;
				for (size_t start = 0; ; ) {
					const size_t sep = entry.value.find(L',', start);
					const auto token = IniDocumentText::Trim(entry.value.substr(start,
						sep == std::wstring::npos ? sep : sep - start));
					if (!token.empty()) {
						uint32_t iter = 0;
						if (MigotoTextureOverrideParserText::ParseUInt(token, &iter) && iter > 0) {
							config.iterations.push_back(iter);
						} else {
							hadError = true;
						}
					}
					if (sep == std::wstring::npos)
						break;
					start = sep + 1;
				}
				if (hadError && warnings) {
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid Iteration=" + entry.value + L" in [" + config.originalSection + L"]");
				}
				continue;
			}

			if (key == L"expand_region_copy") {
				if (const auto parsed = MigotoCommandVmUtils::ReadEarlyIniBoolean(entry.value))
					config.expandRegionCopy = *parsed;
				else if (warnings)
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid expand_region_copy=" + entry.value + L" in [" + config.originalSection + L"]");
				continue;
			}

			if (key == L"deny_cpu_read") {
				if (const auto parsed = MigotoCommandVmUtils::ReadEarlyIniBoolean(entry.value))
					config.denyCpuRead = *parsed;
				else if (warnings)
					warnings->push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" invalid deny_cpu_read=" + entry.value + L" in [" + config.originalSection + L"]");
				continue;
			}

			CommandListAction action;
			if (MigotoCommandListParser::ParseActionFromEntry(key, IniDocumentText::Trim(entry.value), &action, &entry, section.name, &ini)) {
				MigotoCommandListParser::PreserveResourceAssignmentName(entry, &action);
				MigotoCommandListParser::ResolveActionReferences(&action, entry.iniNamespace);
				if (localScope.Observe(action))
					config.actions.push_back(action);
				continue;
			}

			// An unknown resource predicate must never turn a descriptor rule into a broader match.
			if (key.starts_with(L"match_"))
				validDimensions = false;
			MigotoCommandListParser::ParseLinksFromEntry(key, entry.value, &config.commandLists);
		}

		if (!pendingPreSkinCsSrvs.empty() && (config.hasCsHash || !config.preSkinMatchCsSrvHashes.empty())) {
			for (const auto &[slotIdx, resName] : pendingPreSkinCsSrvs)
				config.preSkinCsSrvResources[slotIdx] = resName;
			// Remove the corresponding top-level cs-tN SetShaderResource actions from
			// PreSkin producer sections so PreSkin runtime effect and static plans stay exact.
			std::erase_if(config.actions, [&](const CommandListAction &a) {
				if (a.kind != CommandListActionKind::SetShaderResource ||
					a.target.stage != CommandListShaderStage::Compute ||
					a.phase != CommandListActionPhase::Default ||
					a.target.HasDynamicTarget() || a.sourceTarget || a.poolReference || a.bufferRegion)
					return false;
				return config.preSkinCsSrvResources.count(a.target.slot) != 0;
			});
		}

		if (hasUavBytesEntry && !hasHash && !config.hasCsHash && config.preSkinMatchCsSrvHashes.empty())
			hasDimension = true;
		if (usageEntry && !hasHash) {
			const auto value = IniDocumentText::ToLower(IniDocumentText::Trim(usageEntry->value));
			if (value == L"immutable" || value == L"d3d11_usage_immutable" || value == L"1")
				dimensions.usage = TextureDimensionMatch::Immutable;
			else if (value == L"dynamic" || value == L"d3d11_usage_dynamic" || value == L"2")
				dimensions.usage = TextureDimensionMatch::Dynamic;
			else if (value == L"staging" || value == L"d3d11_usage_staging" || value == L"3")
				dimensions.usage = TextureDimensionMatch::Staging;
			else if (value != L"default" && value != L"d3d11_usage_default" && value != L"0")
				validDimensions = false;
		}
		if (cpuAccessEntry && !hasHash && !cpuAccessEntry->value.empty()) {
			unsigned value, mask;
			std::wstring token;
			const auto setting = IniDocumentText::ToLower(IniDocumentText::Trim(cpuAccessEntry->value));
			if (migoto::ParseMaskedFlags(setting, value, mask, ResourceCPUAccessFlagNames, token) !=
					migoto::MaskedFlagsResult::Parsed || (value & ~mask)) {
				validDimensions = false;
				if (warnings)
					warnings->push_back(cpuAccessEntry->sourcePath + L":" + std::to_wstring(cpuAccessEntry->lineNumber) +
						L" invalid match_cpu_access_flags=" + cpuAccessEntry->value + L" in [" + config.originalSection + L"]");
			} else {
				dimensions.cpuAccessMask = mask;
				dimensions.cpuAccessValue = value;
				// Default and Immutable heaps never grant CPU access.
				if ((dimensions.usage == TextureDimensionMatch::Default ||
				     dimensions.usage == TextureDimensionMatch::Immutable) &&
				    (0u & mask) != value) {
					validDimensions = false;
				}
			}
		} else if (cpuAccessEntry && hasHash && warnings) {
			warnings->push_back(L"Both hash and match_cpu_access_flags in [" + config.originalSection + L"]; using hash");
		}
		if (bindFlagsEntry && !hasHash) {
			if (!dimensions.SetBindFlags(IniDocumentText::ToLower(IniDocumentText::Trim(bindFlagsEntry->value)))) {
				validDimensions = false;
				if (warnings)
					warnings->push_back(bindFlagsEntry->sourcePath + L":" + std::to_wstring(bindFlagsEntry->lineNumber) +
						L" invalid match_bind_flags=" + bindFlagsEntry->value + L" in [" + config.originalSection + L"]");
			}
		} else if (bindFlagsEntry && warnings) {
			warnings->push_back(L"Both hash and match_bind_flags in [" + config.originalSection + L"]; using hash");
		}
		if (miscFlagsEntry && !hasHash) {
			if (!dimensions.SetMiscFlags(IniDocumentText::ToLower(IniDocumentText::Trim(miscFlagsEntry->value)))) {
				validDimensions = false;
				if (warnings)
					warnings->push_back(miscFlagsEntry->sourcePath + L":" + std::to_wstring(miscFlagsEntry->lineNumber) +
						L" invalid match_misc_flags=" + miscFlagsEntry->value + L" in [" + config.originalSection + L"]");
			}
		} else if (miscFlagsEntry && warnings) {
			warnings->push_back(L"Both hash and match_misc_flags in [" + config.originalSection + L"]; using hash");
		}
		if (formatEntry && !hasHash) {
			const auto &value = formatEntry->value;
			const auto format = ParseFormatString(value.c_str(), true);
			if (format != static_cast<DXGI_FORMAT>(-1))
				dimensions.format = format;
			else if (warnings)
				warnings->push_back(formatEntry->sourcePath + L":" + std::to_wstring(formatEntry->lineNumber) +
					L" unknown match_format=" + value + L" in [" + config.originalSection + L"]; ignoring the format predicate");
		} else if (formatEntry && warnings) {
			warnings->push_back(L"Both hash and match_format in [" + config.originalSection + L"]; using hash");
		}
		if (hasDimension && !hasHash) {
			const bool hasMatchingType = dimensions.SupportsType(D3D12_RESOURCE_DIMENSION_BUFFER) ||
				dimensions.SupportsType(D3D12_RESOURCE_DIMENSION_TEXTURE1D) ||
				dimensions.SupportsType(D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
				dimensions.SupportsType(D3D12_RESOURCE_DIMENSION_TEXTURE3D);
			const bool invalidVlrOnNonBuffer = config.hasVertexLimitRaise &&
				!dimensions.SupportsType(D3D12_RESOURCE_DIMENSION_BUFFER);
			if (!hasMatchingType || !validDimensions || hasHashKey || invalidVlrOnNonBuffer || !config.preSkinCsSrvResources.empty()) {
				DX12_LOG("TextureOverride", "section=%ls,invalid_dimension_rule", config.section.c_str());
				continue;
			}
			config.dimensions = std::make_shared<const TextureDimensionMatch>(dimensions);
		}
		MigotoCommandListParser::ResolveLinks(&config.commandLists, section.iniNamespace);
		if (!pendingStaticThisResource.empty()) {
			const bool pureStaticThisOnly = !config.hasConditionalThisReplacement &&
				config.actions.size() == 1 &&
				config.actions[0].kind == CommandListActionKind::SetThisResource &&
				config.actions[0].phase == CommandListActionPhase::Default &&
				config.commandLists.pre.empty() &&
				config.commandLists.main.empty() &&
				config.commandLists.post.empty() &&
				!config.handlingSkip &&
				config.indexBufferResource.empty() &&
				config.vertexBufferResources.empty();
			if (pureStaticThisOnly) {
				config.drawReplaceThisResource = std::move(pendingStaticThisResource);
				config.actions.clear();
			} else {
				config.hasConditionalThisReplacement = true;
			}
		}
		if (!context.allowBufferResize) {
			config.hasVertexLimitRaise = false;
			config.overrideByteStride = 0;
			config.overrideVertexCount = 0;
			config.overrideByteWidth = 0;
			config.uavByteStride = 0;
			config.overrideNumElements = 0;
		} else {
			if (!config.overrideByteWidth && config.overrideVertexCount && !config.overrideByteStride && warnings) {
				warnings->push_back(L"Failed to detect stride for override_vertex_count=" +
					std::to_wstring(config.overrideVertexCount) +
					L", please set override_byte_stride in [" + config.originalSection + L"]");
			}
			if (!config.overrideByteWidth && config.overrideByteStride && config.overrideVertexCount) {
				config.overrideByteWidth =
					static_cast<uint64_t>(config.overrideByteStride) * config.overrideVertexCount;
			} else if (!config.overrideByteWidth && !config.overrideVertexCount && hasHash &&
				wcsstr(config.originalSection.c_str(), L"VertexLimitRaise") != nullptr) {
				config.overrideByteWidth = 8800000;
				config.hasVertexLimitRaise = true;
			}
			if (config.uavByteStride && config.overrideByteWidth)
				config.overrideNumElements = config.overrideByteWidth / config.uavByteStride;
			else if (config.overrideVertexCount && config.overrideByteWidth)
				config.overrideNumElements = config.overrideVertexCount;
			else if (config.overrideByteStride && config.overrideByteWidth)
				config.overrideNumElements = config.overrideByteWidth / config.overrideByteStride;
		}
		const bool hasDrawContextMatch =
			config.hasMatchVertexCount || config.hasMatchIndexCount ||
			config.hasMatchInstanceCount || config.hasMatchFirstVertex ||
			config.hasMatchFirstIndex || config.hasMatchFirstInstance;
		if (hasHash || config.dimensions || config.hasVertexLimitRaise || config.hasCsHash || hasDrawContextMatch) {
			if (const auto priority = ReadStaticIntegerSetting(section.FindFirstSetting(L"match_priority"),
				context.huntingMode, context.declarations, warnings)) {
				config.matchPriority = *priority;
				config.hasMatchPriority = true;
			}
			if (const auto *filter = section.FindFirstSetting(L"filter_index"))
				config.filterIndex = ReadShaderFilterIndex(*filter, warnings, context);
			// Warn on duplicate exact-hash [TextureOverride*] sections lacking
			// draw-context matching, match_priority, or allow_duplicate_hash
			// (matching DX11 warn_if_duplicate_texture_hash).
			if (hasHash && !config.dimensions && !hasDrawContextMatch && !config.hasMatchPriority && warnings) {
				const auto &existingBucket = (*textureOverrides)[config.hash];
				for (const auto &other : existingBucket) {
					if (other.dimensions || other.hasMatchPriority)
						continue;
					const bool otherHasDrawContext =
						other.hasMatchVertexCount || other.hasMatchIndexCount ||
						other.hasMatchInstanceCount || other.hasMatchFirstVertex ||
						other.hasMatchFirstIndex || other.hasMatchFirstInstance;
					if (otherHasDrawContext)
						continue;
					const bool suppressed = (config.allowDuplicateHash == 2 || other.allowDuplicateHash == 2) ||
						(config.allowDuplicateHash == 1 && other.allowDuplicateHash == 1);
					if (suppressed)
						continue;
					wchar_t hashBuf[16];
					swprintf_s(hashBuf, L"%08lx", static_cast<unsigned long>(config.hash));
					warnings->push_back(
						L"Possible Mod Conflict: Duplicate TextureOverride hash=" + std::wstring(hashBuf) +
						L" [" + other.originalSection + L"] [" + config.originalSection +
						L"] (add match_priority=n to suppress warning and disambiguate order)");
				}
			}
			(*textureOverrides)[config.hash].push_back(std::move(config));
		}
	}

	// Propagate the largest override_byte_width across all [TextureOverride*]
	// sections sharing the same non-zero hash (DX11 update_byte_width_overrides).
	if (context.allowBufferResize) {
		for (auto &bucket : *textureOverrides) {
			if (bucket.first == 0 || bucket.second.size() < 2)
				continue;
			uint64_t maxByteWidth = 0;
			for (const auto &cfg : bucket.second) {
				if (cfg.overrideByteWidth > maxByteWidth)
					maxByteWidth = cfg.overrideByteWidth;
			}
			if (maxByteWidth == 0)
				continue;
			for (auto &cfg : bucket.second) {
				if (cfg.overrideByteWidth < maxByteWidth) {
					cfg.overrideByteWidth = maxByteWidth;
					cfg.hasVertexLimitRaise = true;
					if (cfg.uavByteStride)
						cfg.overrideNumElements = cfg.overrideByteWidth / cfg.uavByteStride;
					else if (cfg.overrideByteStride)
						cfg.overrideNumElements = cfg.overrideByteWidth / cfg.overrideByteStride;
				}
			}
		}
	}

	for (auto &bucket : *textureOverrides) {
		std::sort(bucket.second.begin(), bucket.second.end(),
			[](const TextureOverrideConfig &lhs, const TextureOverrideConfig &rhs) {
				if (lhs.matchPriority != rhs.matchPriority)
					return lhs.matchPriority < rhs.matchPriority;
				return IniDocumentText::ToLower(lhs.section) < IniDocumentText::ToLower(rhs.section);
			});
	}
}




// Resource and ShaderRegex sections use the same INI model.


enum class TextureColorSpace { Automatic, ScanPng, Srgb, Linear };

class ResourceConfig
{
public:
	std::wstring section;
	std::wstring name;
	std::wstring originalSection;
	std::wstring sourcePath;
	std::wstring type;
	std::wstring filename;
	std::wstring sourceDir;
	std::wstring iniNamespace;
	std::wstring format;
	std::wstring data;
	TextureColorSpace colorSpace = TextureColorSpace::Automatic;
	uint32_t stride = 0;
	uint32_t arraySize = 0;
	uint32_t byteWidth = 0;
	// UINT32_MAX is the DX11 -1 fallback to the physical texture extent.
	uint32_t matchFormat = UINT32_MAX;
	bool matchFormatValid = true;
	uint32_t textureWidth = UINT32_MAX;
	uint32_t textureHeight = UINT32_MAX;
	uint32_t textureDepth = UINT32_MAX;
	uint32_t textureMipLevels = UINT32_MAX;
	int msaaCount = -1;
	int msaaQuality = -1;
	float widthMultiply = 1.0f;
	float heightMultiply = 1.0f;
	uint64_t matchDhash = 0;
	bool hasMatchDhash = false;
	float matchConfidence = 0.75f;
	bool hasStride = false;
	bool hasArraySize = false;
	bool negativeArraySize = false;
	bool hasByteWidth = false;
	// Without a recognized flag, keep automatic UAV selection and the legacy RW-only clear rule.
	std::optional<bool> bufferUavBinding;
	uint32_t bindFlagsMask = 0;
	uint32_t miscFlagsMask = 0;
	bool recordingComputeResource = false;
	bool publishRecordingComputeBuffer = false;
	bool fullWriteComputeBuffer = false;
	bool modeUav = false;
	bool drawLocalAlias = false;
};

inline bool CanAddCustomResourceBindFlags(uint32_t currentBind, uint32_t extraBind) noexcept
{
	const uint32_t combined = currentBind | extraBind;
	const uint32_t cbFlag = static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER);
	return (combined & cbFlag) == 0 || combined == cbFlag;
}

inline bool AddCustomResourceFlags(
	ResourceConfig &cfg,
	uint32_t extraBind,
	uint32_t extraMisc,
	std::vector<std::wstring> *warnings = nullptr)
{
	if (!CanAddCustomResourceBindFlags(cfg.bindFlagsMask, extraBind)) {
		if (warnings) {
			const std::wstring &label = cfg.originalSection.empty() ? cfg.section : cfg.originalSection;
			warnings->push_back(L"Cannot combine constant-buffer and other bind flags - [" + label + L"]");
		}
		return false;
	}
	const uint32_t cbFlag = static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER);
	const uint32_t combinedBind = cfg.bindFlagsMask | extraBind;
	uint32_t combinedMisc = cfg.miscFlagsMask | extraMisc;
	if ((combinedBind & cbFlag) != 0) {
		combinedMisc &= ~(static_cast<uint32_t>(ResourceMiscFlags::BufferStructured) |
			static_cast<uint32_t>(ResourceMiscFlags::BufferAllowRawViews));
	}
	cfg.bindFlagsMask = combinedBind;
	cfg.miscFlagsMask = combinedMisc;
	return true;
}

using ResourceMap = std::unordered_map<std::wstring, ResourceConfig>;

struct FileTextureSlot {
	std::optional<std::shared_ptr<const DX12TextureView>> published;
	bool readTemplate = false;
	bool physicalDestination = false;
	uint32_t matchFormat = UINT32_MAX;

	void Clear(uint32_t inheritedFormat)
	{
		// DX11 unbinds the view but keeps the selected resource's metadata.
		if (!published)
			matchFormat = inheritedFormat;
		published = nullptr;
	}
};

enum class PoolIndexType : uint8_t {
	Ring = 0,
	Fifo = 1,
	Static = 2,
	Spatial = 3
};

enum class PoolElementType : uint8_t {
	None = 0,
	Resource = 1,
	Variable = 2,
	Mixed = 3
};

struct PoolSlotMeta {
	uint32_t key = UINT32_MAX;
	uint32_t lastUpdateFrame = UINT32_MAX;
	bool occupied = false;
	bool updated = false;
	PoolElementType elementType = PoolElementType::None;
};

struct FileTexturePool {
	uint32_t size = 0;
	ResourceConfig resource;
	std::unique_ptr<TextureFifo> fifo;
	std::shared_ptr<std::unordered_set<size_t>> staticDestinations;
	bool resetElementType = true;
	// An absent view reads the template. An engaged null explicitly unbinds the slot.
	std::unordered_map<size_t, FileTextureSlot> views;
	std::optional<std::shared_ptr<const DX12TextureView>> broadcast;
	bool allDestinations = false;
	uint32_t broadcastMatchFormat = UINT32_MAX;
	float variableDefault = 0.0f;
	std::vector<float> variables;

	// General pool & lifecycle state (F8)
	std::wstring name;
	PoolIndexType indexType = PoolIndexType::Ring;
	bool lazyInitialization = true;
	uint32_t spatialRadius = 1;
	uint32_t keepAliveFrames = UINT32_MAX;
	bool resetExpiredElements = true;
	bool readRefreshesExpiration = false;
	bool allocateOnRead = false;
	bool persistVariables = false;
	int maxCopiesPerFrame = 0;
	bool expirationChecked = false;
	uint32_t lastExpirationFrame = 0;
	size_t spatialLastReplacement = 0;
	std::unordered_map<uint32_t, size_t> spatialMap;
	std::vector<PoolSlotMeta> indexTable;
	std::unordered_map<size_t, std::shared_ptr<CommandFrameLimit>> slotLimits;
	std::weak_ptr<FileTexturePool> sourcePool;
	std::function<void(size_t)> onResetSlotResource;
	std::function<void(size_t, float)> onPersistVariableChanged;

	void InitializeIndexState()
	{
		indexTable.assign(size, PoolSlotMeta{});
		spatialMap.clear();
		spatialLastReplacement = size ? static_cast<size_t>(size - 1) : 0;
		expirationChecked = false;
		if (indexType == PoolIndexType::Fifo)
			fifo = std::make_unique<TextureFifo>(size, allocateOnRead);
		else
			fifo.reset();
		if (!lazyInitialization && size)
			variables.resize(size, variableDefault);
	}

	bool IsFileTextureTemplate() const
	{
		const auto type = IniDocumentText::ToLower(resource.type);
		const uint32_t gpuTexFlags =
			static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET) |
			static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL) |
			static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
		return (type.empty() || type == L"texture" || type == L"texture2d") &&
			resource.data.empty() && !resource.recordingComputeResource && !resource.modeUav &&
			(resource.bindFlagsMask & gpuTexFlags) == 0;
	}

	FileTexturePool *ResolveRoot()
	{
		FileTexturePool *cur = this;
		for (int depth = 0; depth < 64; ++depth) {
			auto next = cur->sourcePool.lock();
			if (!next || next.get() == cur)
				break;
			cur = next.get();
		}
		return cur;
	}

	const FileTexturePool *ResolveRoot() const
	{
		const FileTexturePool *cur = this;
		for (int depth = 0; depth < 64; ++depth) {
			auto next = cur->sourcePool.lock();
			if (!next || next.get() == cur)
				break;
			cur = next.get();
		}
		return cur;
	}

	bool SetSourcePool(const std::shared_ptr<FileTexturePool> &src)
	{
		if (!src) {
			sourcePool.reset();
			return true;
		}
		std::shared_ptr<FileTexturePool> root = src;
		for (int depth = 0; depth < 64; ++depth) {
			auto next = root->sourcePool.lock();
			if (!next || next.get() == root.get())
				break;
			root = std::move(next);
		}
		if (root.get() == this)
			return false;
		sourcePool = root;
		return true;
	}

	void ResetSlotVariable(size_t slot)
	{
		if (slot < variables.size()) {
			const bool changed = variables[slot] != variableDefault;
			variables[slot] = variableDefault;
			if (changed && persistVariables && onPersistVariableChanged)
				onPersistVariableChanged(slot, variableDefault);
		}
	}

	void ResetSlotResource(size_t slot)
	{
		views.erase(slot);
		if (onResetSlotResource)
			onResetSlotResource(slot);
	}

	void SwitchElementType(size_t slot, PoolElementType newType)
	{
		if (slot >= indexTable.size())
			indexTable.resize(size);
		if (slot >= indexTable.size())
			return;
		const PoolElementType targetType = resetElementType ? newType : PoolElementType::Mixed;
		auto &elem = indexTable[slot];
		if (elem.elementType == targetType)
			return;
		if (targetType == PoolElementType::Mixed) {
			elem.elementType = PoolElementType::Mixed;
			return;
		}
		if (elem.elementType == PoolElementType::Resource)
			ResetSlotResource(slot);
		else if (elem.elementType == PoolElementType::Variable)
			ResetSlotVariable(slot);
		elem.elementType = targetType;
	}

	void ResetPool(bool resetElements = true)
	{
		expirationChecked = false;
		if (sourcePool.lock()) {
			sourcePool.reset();
			return;
		}
		for (auto &slot : indexTable)
			slot = PoolSlotMeta{};
		if (fifo)
			fifo->Clear();
		spatialMap.clear();
		spatialLastReplacement = size ? static_cast<size_t>(size - 1) : 0;
		if (resetElements) {
			views.clear();
			broadcast.reset();
			allDestinations = false;
			if (staticDestinations)
				staticDestinations->clear();
			for (size_t i = 0; i < size; ++i) {
				ResetSlotResource(i);
				ResetSlotVariable(i);
			}
		}
	}

	void CopyMetadataFrom(const FileTexturePool &src)
	{
		const FileTexturePool &meta = *src.ResolveRoot();
		if (&meta == this)
			return;
		sourcePool.reset();
		ResetPool(false);
		size = meta.size;
		indexType = meta.indexType;
		lazyInitialization = meta.lazyInitialization;
		resetElementType = meta.resetElementType;
		resource = meta.resource;
		variableDefault = meta.variableDefault;
		spatialRadius = meta.spatialRadius;
		keepAliveFrames = meta.keepAliveFrames;
		resetExpiredElements = meta.resetExpiredElements;
		readRefreshesExpiration = meta.readRefreshesExpiration;
		allocateOnRead = meta.allocateOnRead;
		persistVariables = meta.persistVariables;
		maxCopiesPerFrame = meta.maxCopiesPerFrame;
		slotLimits.clear();
		staticDestinations = indexType == PoolIndexType::Static ? std::make_shared<std::unordered_set<size_t>>() : nullptr;
		InitializeIndexState();
	}

	void PostponeExpiration(size_t slot, bool isAssignment, uint32_t currentFrame)
	{
		if (slot >= indexTable.size())
			indexTable.resize(size);
		if (slot >= indexTable.size())
			return;
		if (!isAssignment && !readRefreshesExpiration)
			return;
		indexTable[slot].lastUpdateFrame = currentFrame;
		indexTable[slot].updated = true;
	}

	void ExpireElements(uint32_t currentFrame)
	{
		if (keepAliveFrames == UINT32_MAX)
			return;
		if (expirationChecked && lastExpirationFrame == currentFrame)
			return;
		lastExpirationFrame = currentFrame;
		expirationChecked = true;
		if (indexTable.size() < size)
			indexTable.resize(size);
		for (size_t i = 0; i < indexTable.size(); ++i) {
			auto &slot = indexTable[i];
			if (!slot.updated)
				continue;
			if (currentFrame >= slot.lastUpdateFrame && (currentFrame - slot.lastUpdateFrame) > keepAliveFrames) {
				slot.lastUpdateFrame = UINT32_MAX;
				slot.updated = false;
				if (indexType == PoolIndexType::Fifo) {
					if (fifo)
						fifo->EraseSlot(i);
					slot.key = UINT32_MAX;
					slot.occupied = false;
				} else if (indexType == PoolIndexType::Spatial) {
					if (slot.occupied)
						spatialMap.erase(slot.key);
					slot.key = UINT32_MAX;
					slot.occupied = false;
				}
				if (resetExpiredElements) {
					ResetSlotResource(i);
					ResetSlotVariable(i);
					if (slot.elementType != PoolElementType::Mixed)
						slot.elementType = PoolElementType::None;
				}
			}
		}
	}

	std::optional<size_t> SelectSlot(float id, bool write, bool useRingIndex, uint32_t currentFrame, float frameTime)
	{
		if (!size)
			return {};
		ExpireElements(currentFrame);
		if (indexTable.size() < size)
			indexTable.resize(size);
		const PoolIndexType mode = useRingIndex ? PoolIndexType::Ring : indexType;
		if (mode == PoolIndexType::Ring || mode == PoolIndexType::Static) {
			const auto slot = migoto::RingPoolSlot(id, size);
			if (!slot)
				return {};
			PostponeExpiration(*slot, write, currentFrame);
			return slot;
		}
		if (mode == PoolIndexType::Fifo) {
			if (!fifo)
				return {};
			const auto slot = fifo->Select(id, write);
			if (!slot)
				return {};
			indexTable[*slot].key = migoto::FloatToUInt32Bits(id);
			indexTable[*slot].occupied = true;
			PostponeExpiration(*slot, write, currentFrame);
			return slot;
		}
		if (mode == PoolIndexType::Spatial) {
			const uint32_t hash = migoto::FloatToUInt32Bits(id);
			if (const auto exact = spatialMap.find(hash); exact != spatialMap.end()) {
				PostponeExpiration(exact->second, write, currentFrame);
				return exact->second;
			}
			uint32_t closestDistance = UINT32_MAX;
			size_t nearestSlot = SIZE_MAX;
			size_t emptySlot = SIZE_MAX;
			const auto queryCell = migoto::UnpackSpatialCellCoords(hash);
			for (size_t i = 0; i < size; ++i) {
				const auto &slot = indexTable[i];
				if (!slot.occupied) {
					if (emptySlot == SIZE_MAX)
						emptySlot = i;
					continue;
				}
				const uint32_t d = migoto::SpatialDistanceChebyshev(queryCell, migoto::UnpackSpatialCellCoords(slot.key));
				if (d < closestDistance) {
					closestDistance = d;
					nearestSlot = i;
					if (d == 0)
						break;
				}
			}
			size_t chosen = SIZE_MAX;
			if (closestDistance <= migoto::GetSpatialReuseRadius(spatialRadius, frameTime) && nearestSlot != SIZE_MAX) {
				chosen = nearestSlot;
			} else if (!write && !allocateOnRead) {
				return {};
			} else if (emptySlot != SIZE_MAX) {
				chosen = emptySlot;
			} else {
				spatialLastReplacement = (spatialLastReplacement + 1) % size;
				chosen = spatialLastReplacement;
			}
			auto &slot = indexTable[chosen];
			if (slot.occupied)
				spatialMap.erase(slot.key);
			spatialMap[hash] = chosen;
			slot.key = hash;
			slot.occupied = true;
			PostponeExpiration(chosen, write, currentFrame);
			return chosen;
		}
		return {};
	}

	bool UsesMissingTemplate(float id, bool useRingIndex, float frameTime) const
	{
		const FileTexturePool *pool = ResolveRoot();
		if (useRingIndex || !pool->size || pool->allocateOnRead)
			return false;
		if (pool->indexType == PoolIndexType::Fifo)
			return !pool->fifo || !pool->fifo->Find(id).has_value();
		if (pool->indexType == PoolIndexType::Spatial) {
			const uint32_t key = migoto::FloatToUInt32Bits(id);
			if (pool->spatialMap.find(key) != pool->spatialMap.end())
				return false;
			const auto query = migoto::UnpackSpatialCellCoords(key);
			const uint32_t reuse = migoto::GetSpatialReuseRadius(pool->spatialRadius, frameTime);
			for (const auto &slot : pool->indexTable) {
				if (slot.occupied && migoto::SpatialDistanceChebyshev(query, migoto::UnpackSpatialCellCoords(slot.key)) <= reuse)
					return false;
			}
			return true;
		}
		return false;
	}

	std::optional<uint32_t> GetLastUpdateFrame(float id, bool useRingIndex, uint32_t currentFrame, float frameTime)
	{
		FileTexturePool *root = ResolveRoot();
		if (root != this)
			return root->GetLastUpdateFrame(id, useRingIndex, currentFrame, frameTime);
		if (!size)
			return {};
		ExpireElements(currentFrame);
		if (indexTable.size() < size)
			return {};
		std::optional<size_t> slot;
		const PoolIndexType mode = useRingIndex ? PoolIndexType::Ring : indexType;
		if (mode == PoolIndexType::Ring || mode == PoolIndexType::Static) {
			slot = migoto::RingPoolSlot(id, size);
		} else if (mode == PoolIndexType::Fifo) {
			if (fifo)
				slot = fifo->Find(id);
		} else if (mode == PoolIndexType::Spatial) {
			const uint32_t key = migoto::FloatToUInt32Bits(id);
			if (const auto exact = spatialMap.find(key); exact != spatialMap.end()) {
				slot = exact->second;
			} else {
				const auto query = migoto::UnpackSpatialCellCoords(key);
				uint32_t bestDist = UINT32_MAX;
				size_t bestIdx = SIZE_MAX;
				for (size_t i = 0; i < size; ++i) {
					if (!indexTable[i].occupied)
						continue;
					const uint32_t d = migoto::SpatialDistanceChebyshev(query, migoto::UnpackSpatialCellCoords(indexTable[i].key));
					if (d < bestDist) {
						bestDist = d;
						bestIdx = i;
					}
				}
				if (bestIdx != SIZE_MAX && bestDist <= migoto::GetSpatialReuseRadius(spatialRadius, frameTime))
					slot = bestIdx;
			}
		}
		if (!slot || *slot >= indexTable.size() || !indexTable[*slot].updated)
			return {};
		PostponeExpiration(*slot, false, currentFrame);
		return indexTable[*slot].lastUpdateFrame;
	}

	// A metadata replacement can clear slotLimits after the caller releases gModLock.
	std::shared_ptr<CommandFrameLimit> SlotFrameLimit(size_t slot)
	{
		if (maxCopiesPerFrame <= 0)
			return nullptr;
		auto &entry = slotLimits[slot];
		if (!entry)
			entry = std::make_shared<CommandFrameLimit>(maxCopiesPerFrame);
		return entry;
	}

	void ResetAllSlotLimits()
	{
		for (auto &[idx, lim] : slotLimits)
			if (lim)
				lim->Reset();
	}

	// DX11 enumerates integer physical positions through the float pool API.
	static bool BroadcastReaches(size_t index)
	{
		return static_cast<size_t>(static_cast<float>(index)) == index;
	}

	// A metadata query must not register a file, warm a template or create a slot.
	const std::shared_ptr<const DX12TextureView> *ReadSlot(std::optional<size_t> slot, uint32_t &format) const
	{
		if (slot) {
			const auto found = views.find(*slot);
			if (found != views.end() && found->second.published) {
				format = found->second.matchFormat;
				return &*found->second.published;
			}
			if (broadcast && BroadcastReaches(*slot)) {
				format = broadcastMatchFormat;
				return &*broadcast;
			}
		}
		format = resource.matchFormat;
		return nullptr;
	}

	float ReadProperty(float index, MigotoCommandVmUtils::PoolProperty property,
		uint32_t currentFrame = 0, float frameTime = 0.0f)
	{
		FileTexturePool *root = ResolveRoot();
		if (root != this)
			return root->ReadProperty(index, property, currentFrame, frameTime);
		if (property == MigotoCommandVmUtils::PoolProperty::LastFrame) {
			if (const auto frame = GetLastUpdateFrame(index, false, currentFrame, frameTime))
				return static_cast<float>(*frame);
			return UsesMissingTemplate(index, false, frameTime) ? 0.0f : -1.0f;
		}
		const auto slot = SelectSlot(index, false, false, currentFrame, frameTime);
		if (property == MigotoCommandVmUtils::PoolProperty::Index) {
			if (!slot)
				return (indexType == PoolIndexType::Fifo || indexType == PoolIndexType::Spatial) ? -1.f : -3.f;
			return static_cast<float>(*slot);
		}
		if (property == MigotoCommandVmUtils::PoolProperty::Variable) {
			if (!slot)
				return UsesMissingTemplate(index, false, frameTime) ?
					variableDefault : std::numeric_limits<float>::quiet_NaN();
			return *slot < variables.size() ? variables[*slot] : variableDefault;
		}
		if (!slot && indexType != PoolIndexType::Fifo && indexType != PoolIndexType::Spatial)
			return ResourcePropertyResult::UNKNOWN;
		uint32_t format;
		ReadSlot(slot, format);
		return format == UINT32_MAX ? ResourcePropertyResult::UNKNOWN : static_cast<float>(format);
	}

	bool WriteVariable(float index, float value, uint32_t currentFrame = 0, float frameTime = 0.0f)
	{
		FileTexturePool *root = ResolveRoot();
		if (root != this)
			return root->WriteVariable(index, value, currentFrame, frameTime);
		const auto slot = SelectSlot(index, true, false, currentFrame, frameTime);
		if (!slot || *slot >= size)
			return false;
		SwitchElementType(*slot, PoolElementType::Variable);
		if (variables.size() < size)
			variables.resize(size, variableDefault);
		variables[*slot] = value;
		if (persistVariables && onPersistVariableChanged)
			onPersistVariableChanged(*slot, value);
		return true;
	}

	bool WriteAllVariables(float value, uint32_t currentFrame = 0, float frameTime = 0.0f)
	{
		FileTexturePool *root = ResolveRoot();
		if (root != this)
			return root->WriteAllVariables(value, currentFrame, frameTime);
		if (!size)
			return false;
		ExpireElements(currentFrame);
		if (indexTable.size() < size)
			indexTable.resize(size);
		if (variables.size() < size)
			variables.resize(size, variableDefault);
		for (size_t i = 0; i < size; ++i) {
			SwitchElementType(i, PoolElementType::Variable);
			variables[i] = value;
			PostponeExpiration(i, true, currentFrame);
			if (persistVariables && onPersistVariableChanged)
				onPersistVariableChanged(i, value);
		}
		(void)frameTime;
		return true;
	}

	bool ClearVariables(std::optional<float> index, uint32_t currentFrame = 0, float frameTime = 0.0f)
	{
		FileTexturePool *root = ResolveRoot();
		if (root != this)
			return root->ClearVariables(index, currentFrame, frameTime);
		if (!size)
			return false;
		ExpireElements(currentFrame);
		if (!index) {
			for (size_t i = 0; i < size; ++i) {
				ResetSlotVariable(i);
				if (i < indexTable.size() && indexTable[i].elementType == PoolElementType::Variable)
					indexTable[i].elementType = PoolElementType::None;
			}
			return true;
		}
		const auto slot = SelectSlot(*index, true, false, currentFrame, frameTime);
		if (!slot || *slot >= size)
			return false;
		ResetSlotVariable(*slot);
		if (*slot < indexTable.size() && indexTable[*slot].elementType == PoolElementType::Variable)
			indexTable[*slot].elementType = PoolElementType::None;
		return true;
	}

	bool PropagateFlags(uint32_t extraBind, uint32_t extraMisc, std::vector<std::wstring> *warnings = nullptr)
	{
		FileTexturePool *root = ResolveRoot();
		if (root != this)
			return root->PropagateFlags(extraBind, extraMisc, warnings);
		return AddCustomResourceFlags(resource, extraBind, extraMisc, warnings);
	}
};

using FileTexturePoolMap = std::unordered_map<std::wstring, std::shared_ptr<FileTexturePool>>;

class MigotoResourceParser
{
public:
	static TextureColorSpace ReadDefaultColorSpace(const IniDocument &ini, std::vector<std::wstring> &warnings);
	static NamedFrameLimits ParseSections(IniDocument &ini, ResourceMap &resources, TextureColorSpace automatic,
		unsigned huntingMode, MigotoCommandVmUtils::GlobalVariables &declarations, std::vector<std::wstring> &warnings,
		FileTexturePoolMap *pools = nullptr);
};



class MigotoResourceParserText
{
public:
	static std::optional<uint32_t> ParseBindFlagsMask(const IniEntry &entry, std::vector<std::wstring> &warnings)
	{
		using Bind = CustomResourceBindFlags;
		Bind flags = Bind::INVALID;
		// Match ParseResourceSection's input limit and space-only separators.
		wchar_t values[MAX_PATH];
		if (wcsncpy_s(values, entry.value.c_str(), _TRUNCATE))
			warnings.push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
				L" bind_flags exceeds MAX_PATH, value truncated");
		wchar_t *context = nullptr;
		for (auto *name = wcstok_s(values, L" ", &context); name; name = wcstok_s(nullptr, L" ", &context)) {
			const auto flag = lookup_enum_val(CustomResourceBindFlagNames, static_cast<const wchar_t *>(name), Bind::INVALID);
			if (flag == Bind::INVALID)
				warnings.push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
					L" unknown bind_flags option: " + name);
			flags |= flag;
		}
		if (flags == Bind::INVALID)
			return {};
		return static_cast<uint32_t>(flags);
	}

	static std::optional<uint32_t> ParseMiscFlagsMask(const IniEntry &entry, std::vector<std::wstring> &warnings)
	{
		ResourceMiscFlags flags = ResourceMiscFlags::Invalid;
		wchar_t values[MAX_PATH];
		if (wcsncpy_s(values, entry.value.c_str(), _TRUNCATE))
			warnings.push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
				L" misc_flags exceeds MAX_PATH, value truncated");
		wchar_t *context = nullptr;
		for (auto *name = wcstok_s(values, L" ", &context); name; name = wcstok_s(nullptr, L" ", &context)) {
			const auto flag = lookup_enum_val(ResourceMiscFlagNames, static_cast<const wchar_t *>(name), ResourceMiscFlags::Invalid);
			if (flag == ResourceMiscFlags::Invalid)
				warnings.push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
					L" unknown misc_flags option: " + name);
			flags |= flag;
		}
		if (flags == ResourceMiscFlags::Invalid)
			return {};
		return static_cast<uint32_t>(flags);
	}

	static std::optional<bool> ParseBufferUavBinding(const IniEntry &entry, std::vector<std::wstring> &warnings)
	{
		const auto mask = ParseBindFlagsMask(entry, warnings);
		if (!mask)
			return {};
		return (*mask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0;
	}

static bool ParseUInt(const std::wstring &text, uint32_t *value)
{
	if (!value)
		return false;

	std::wstring trimmed = IniDocumentText::Trim(text);
	if (trimmed.empty())
		return false;

	wchar_t *end = nullptr;
	errno = 0;
	unsigned long parsed = std::wcstoul(trimmed.c_str(), &end, 0);
	if (end == trimmed.c_str() || *end || errno == ERANGE)
		return false;

	*value = static_cast<uint32_t>(parsed);
	return true;
}

};

inline TextureColorSpace MigotoResourceParser::ReadDefaultColorSpace(const IniDocument &ini, std::vector<std::wstring> &warnings)
{
	bool scanPng = false;
	const auto *system = ini.FindSection(L"System");
	if (const auto *option = system ? system->FindGlobalSetting(L"force_detect_color_space") : nullptr) {
		const auto value = MigotoCommandVmUtils::ReadEarlyIniBoolean(option->value);
		scanPng = value.value_or(false);
		if (!value)
			warnings.push_back(L"Invalid [System] force_detect_color_space: " + option->value);
	}
	return scanPng ? TextureColorSpace::ScanPng : TextureColorSpace::Automatic;
}

inline NamedFrameLimits MigotoResourceParser::ParseSections(IniDocument &ini, ResourceMap &resources, TextureColorSpace automatic,
	unsigned huntingMode, MigotoCommandVmUtils::GlobalVariables &declarations, std::vector<std::wstring> &warnings,
	FileTexturePoolMap *pools)
{
	resources.clear();
	if (pools)
		pools->clear();
	NamedFrameLimits limits;
	std::vector<IniSection *> sections;
	for (auto &section : ini.mSections)
		if (MigotoIniCommandListUtils::StartsWithI(section.name, L"Resource") ||
			(pools && MigotoIniCommandListUtils::StartsWithI(section.name, L"Pool")))
			sections.push_back(&section);
	// DX11's section map and ParseResourceSection fix random() sampling order independently of INI line order.
	std::sort(sections.begin(), sections.end(), [](const IniSection *a, const IniSection *b) {
		return _wcsicmp(a->name.c_str(), b->name.c_str()) < 0;
	});
	for (auto *source : sections) {
		auto &section = *source;
		const bool pool = MigotoIniCommandListUtils::StartsWithI(section.name, L"Pool");
		int poolSize = 0;
		PoolIndexType poolIndexType = PoolIndexType::Ring;
		bool allocateOnRead = false, resetElementType = true, lazyInit = true;
		bool resetExpired = true, readRefreshesExpiration = false, persistVariables = false;
		uint32_t keepAliveFrames = UINT32_MAX;
		uint32_t spatialRadius = 1;
		int poolMaxCopies = 0;
		if (pool) {
			section.fileTexturePool.reset();
			const auto *mode = section.FindFirstSetting(L"pool_index_type");
			poolSize = ReadStaticIntegerSetting(section.FindFirstSetting(L"pool_size"), huntingMode, &declarations, &warnings).value_or(1);
			if (poolSize < 1)
				continue;
			if (mode) {
				const auto type = IniDocumentText::ToLower(IniDocumentText::Trim(mode->value));
				if (type == L"fifo")
					poolIndexType = PoolIndexType::Fifo;
				else if (type == L"static")
					poolIndexType = PoolIndexType::Static;
				else if (type == L"spatial")
					poolIndexType = PoolIndexType::Spatial;
				else if (type != L"ring")
					warnings.push_back(L"Unknown pool_index_type in [" + section.name + L"], using ring");
			}
			if (const auto *entry = section.FindFirstSetting(L"pool_lazy_initialization")) {
				const auto value = MigotoCommandVmUtils::ReadStaticIniBoolean(IniDocumentText::ToLower(IniDocumentText::Trim(entry->value)),
					entry->iniNamespace, huntingMode, &declarations);
				lazyInit = value.value_or(true);
				if (!value)
					warnings.push_back(L"Invalid pool_lazy_initialization in [" + section.name + L"]");
			}
			if (const auto *entry = section.FindFirstSetting(L"pool_element_type_switch_reset")) {
				const auto value = MigotoCommandVmUtils::ReadStaticIniBoolean(IniDocumentText::ToLower(IniDocumentText::Trim(entry->value)),
					entry->iniNamespace, huntingMode, &declarations);
				resetElementType = value.value_or(true);
				if (!value)
					warnings.push_back(L"Invalid pool_element_type_switch_reset in [" + section.name + L"]");
			}
			const auto *timeout = section.FindFirstSetting(L"pool_expiration_timeout_frames");
			if (!timeout)
				timeout = section.FindFirstSetting(L"pool_keep_alive_frames");
			const int parsedTimeout = ReadStaticIntegerSetting(timeout, huntingMode, &declarations, &warnings).value_or(-1);
			if (parsedTimeout >= 0)
				keepAliveFrames = static_cast<uint32_t>(parsedTimeout);
			const auto *resetKey = section.FindFirstSetting(L"pool_expiration_reset_elements");
			if (!resetKey)
				resetKey = section.FindFirstSetting(L"pool_reset_expired_elements");
			if (resetKey) {
				const auto value = MigotoCommandVmUtils::ReadStaticIniBoolean(IniDocumentText::ToLower(IniDocumentText::Trim(resetKey->value)),
					resetKey->iniNamespace, huntingMode, &declarations);
				resetExpired = value.value_or(true);
				if (!value)
					warnings.push_back(L"Invalid " + resetKey->key + L" in [" + section.name + L"]");
			}
			if (const auto *entry = section.FindFirstSetting(L"pool_expiration_refresh_on_read")) {
				const auto value = MigotoCommandVmUtils::ReadStaticIniBoolean(IniDocumentText::ToLower(IniDocumentText::Trim(entry->value)),
					entry->iniNamespace, huntingMode, &declarations);
				readRefreshesExpiration = value.value_or(false);
				if (!value)
					warnings.push_back(L"Invalid pool_expiration_refresh_on_read in [" + section.name + L"]");
			}
			if (const auto *entry = section.FindFirstSetting(L"pool_allocate_slot_on_missing")) {
				const auto value = MigotoCommandVmUtils::ReadStaticIniBoolean(IniDocumentText::ToLower(IniDocumentText::Trim(entry->value)),
					entry->iniNamespace, huntingMode, &declarations);
				allocateOnRead = value.value_or(false);
				if (!value)
					warnings.push_back(L"Invalid pool_allocate_slot_on_missing in [" + section.name + L"]");
			}
			if (const auto *entry = section.FindFirstSetting(L"pool_spatial_radius")) {
				int r = ReadStaticIntegerSetting(entry, huntingMode, &declarations, &warnings).value_or(1);
				if (r < 1) {
					warnings.push_back(L"Specified spatial radius below minimum 1 in [" + section.name + L"], clamping to 1");
					r = 1;
				}
				spatialRadius = static_cast<uint32_t>(r);
			}
			if (const auto *entry = section.FindFirstSetting(L"pool_persist_variables")) {
				const auto value = MigotoCommandVmUtils::ReadStaticIniBoolean(IniDocumentText::ToLower(IniDocumentText::Trim(entry->value)),
					entry->iniNamespace, huntingMode, &declarations);
				persistVariables = value.value_or(false);
				if (persistVariables && poolIndexType != PoolIndexType::Ring) {
					persistVariables = false;
					warnings.push_back(L"pool_persist_variables is only supported for ring index type in [" + section.name + L"]");
				}
			}
		}
		if (pool) {
			const auto parsedMax = ReadStaticIntegerSetting(section.FindFirstSetting(L"max_copies_per_frame"), huntingMode, &declarations, &warnings);
			if (parsedMax && *parsedMax > 0)
				poolMaxCopies = *parsedMax;
		} else {
			auto limit = ReadFrameLimit(section.FindFirstSetting(L"max_copies_per_frame"), huntingMode, &declarations, &warnings);
			if (limit)
				limits.emplace(IniDocumentText::ToLower(section.name), std::move(limit));
		}
		const auto read = [&](const IniEntry *entry) {
			return ReadStaticIntegerSetting(entry, huntingMode, &declarations, &warnings).value_or(-1);
		};
		const auto *array = section.FindFirstSetting(L"array");
		ResourceConfig config;
		config.colorSpace = automatic;
		config.section = section.name;
		config.name = section.name;
		config.originalSection = section.originalName.empty() ? section.name : section.originalName;
		config.sourcePath = section.sourcePath;
		config.sourceDir = section.sourceDir;
		config.iniNamespace = section.iniNamespace;
		// An explicit empty match key in [Resource*] masks its legacy alias
		// and later duplicates. Pools continue to skip empty settings.
		const auto findMatch = [&](const wchar_t *key, const wchar_t *legacy) -> const IniEntry * {
			for (const auto &entry : section.entries) {
				if (entry.hasEquals && (!pool || !entry.value.empty()) && !_wcsicmp(entry.key.c_str(), key))
					return &entry;
			}
			return section.FindFirstSetting(legacy);
		};
		if (const auto *matchFormat = findMatch(L"match_format", L"original_format")) {
			config.matchFormat = ParseFormatString(IniDocumentText::Trim(matchFormat->value).c_str(), true);
			if (config.matchFormat == UINT32_MAX) {
				config.matchFormatValid = false;
				warnings.push_back(L"Unknown " + matchFormat->key + L"=" + matchFormat->value + L" in [" + config.originalSection + L"]");
			}
		}
		const int width = read(section.FindFirstSetting(L"width"));
		config.textureWidth = width;
		config.textureHeight = read(section.FindFirstSetting(L"height"));
		config.textureDepth = read(section.FindFirstSetting(L"depth"));
		config.textureMipLevels = read(section.FindFirstSetting(L"mips"));
		config.msaaCount = read(section.FindFirstSetting(L"msaa"));
		config.msaaQuality = read(section.FindFirstSetting(L"msaa_quality"));
		const auto readFloat = [&](const IniEntry *entry, float fallback) {
			if (!entry)
				return fallback;
			const auto val = MigotoCommandVmUtils::ReadStaticIniFloat(entry->value, entry->iniNamespace, huntingMode, &declarations);
			if (!val || !std::isfinite(*val)) {
				warnings.push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) +
					L" invalid " + entry->key + L"=" + entry->value);
				return fallback;
			}
			return static_cast<float>(*val);
		};
		config.widthMultiply = readFloat(section.FindFirstSetting(L"width_multiply"), 1.0f);
		config.heightMultiply = readFloat(section.FindFirstSetting(L"height_multiply"), 1.0f);
		if (const auto *matchDhash = findMatch(L"match_dhash", L"original_dhash")) {
			const auto trimmed = IniDocumentText::Trim(matchDhash->value);
			wchar_t *end = nullptr;
			errno = 0;
			const unsigned long long parsedHash = std::wcstoull(trimmed.c_str(), &end, 16);
			if (end && end != trimmed.c_str() && *end == L'\0' && errno != ERANGE) {
				config.matchDhash = static_cast<uint64_t>(parsedHash);
				config.hasMatchDhash = true;
			} else {
				warnings.push_back(matchDhash->sourcePath + L":" + std::to_wstring(matchDhash->lineNumber) +
					L" invalid " + matchDhash->key + L"=" + matchDhash->value);
			}
		}
		if (const auto *conf = section.FindFirstSetting(L"match_confidence")) {
			const float parsedConf = readFloat(conf, 0.75f);
			config.matchConfidence = (std::max)(0.0f, (std::min)(1.0f, parsedConf));
		}
		const auto slices = ReadStaticIntegerSetting(array, huntingMode, &declarations, &warnings);
		// DX12 also accepts base-0 unsigned literals for buffer sizes (e.g. 010 or 0x20).
		const auto bufferSize = [&](const IniEntry *entry) -> std::optional<uint32_t> {
			if (!entry)
				return {};
			const auto text = IniDocumentText::Trim(entry->value);
			uint32_t literal;
			if (!text.empty() && text.front() != L'-' && MigotoResourceParserText::ParseUInt(text, &literal))
				return literal;
			const int value = read(entry);
			if (value == -1)
				return {};
			if (value < 0) {
				warnings.push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) +
					L" invalid negative " + entry->key + L"=" + entry->value);
				return 0;
			}
			return static_cast<uint32_t>(value);
		};
		// DX12 accepts width as a buffer fallback. A DX11 byte_width, even zero, takes precedence.
		const auto bytes = bufferSize(section.FindFirstSetting(L"byte_width"));
		if (bytes || width >= 0) {
			config.byteWidth = bytes.value_or(static_cast<uint32_t>(width));
			config.hasByteWidth = true;
		}
		if (const auto stride = bufferSize(section.FindFirstSetting(L"stride"))) {
			config.stride = *stride;
			config.hasStride = true;
		}

		for (const IniEntry &entry : section.entries) {
			if (!entry.hasEquals)
				continue;

			std::wstring key = IniDocumentText::ToLower(entry.key);
			if (key == L"type") {
				config.type = IniDocumentText::Trim(entry.value);
			} else if (key == L"filename" || key == L"file") {
				config.filename = IniDocumentText::Trim(entry.value);
			} else if (key == L"color_space") {
				const auto value = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				if (value == L"srgb")
					config.colorSpace = TextureColorSpace::Srgb;
				else if (value == L"linear")
					config.colorSpace = TextureColorSpace::Linear;
				else {
					config.colorSpace = automatic;
					if (!value.empty())
						warnings.push_back(L"Unknown color_space in [" + config.originalSection + L"]: " + entry.value);
				}
			} else if (key == L"format") {
				config.format = IniDocumentText::Trim(entry.value);
			} else if (key == L"data") {
				config.data = IniDocumentText::Trim(entry.value);
			} else if (key == L"compute_scope") {
				const auto scope = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				config.publishRecordingComputeBuffer = scope == L"command_list";
				config.recordingComputeResource = scope == L"recording" || config.publishRecordingComputeBuffer;
			} else if (key == L"alias_scope") {
				const auto scope = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				config.drawLocalAlias = scope == L"draw";
			} else if (key == L"compute_full_write") {
				config.fullWriteComputeBuffer = IniDocumentText::Trim(entry.value) == L"1";
			} else if (key == L"mode") {
				config.modeUav = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value)) == L"uav";
			} else if (&entry == array || key == L"array_size") {
				// Retain the numeric DX12 alias and its precedence relative to array.
				uint32_t value;
				if (&entry == array) {
					if (!slices)
						continue;
					value = static_cast<uint32_t>(*slices);
					config.negativeArraySize = *slices < -1;
				} else if (!MigotoResourceParserText::ParseUInt(entry.value, &value)) {
					continue;
				} else {
					config.negativeArraySize = IniDocumentText::Trim(entry.value).front() == L'-' && value && value != UINT32_MAX;
				}
				config.hasArraySize = value != UINT32_MAX;
				config.arraySize = config.hasArraySize ? value : 0;
			}
		}

		if (const auto *flags = section.FindFirstSetting(L"bind_flags")) {
			const auto parsedMask = MigotoResourceParserText::ParseBindFlagsMask(*flags, warnings);
			if (parsedMask && AddCustomResourceFlags(config, *parsedMask, 0, &warnings)) {
				const auto type = IniDocumentText::ToLower(config.type);
				if (type == L"buffer" || type == L"structuredbuffer" || type == L"rwbuffer" || type == L"rwstructuredbuffer" ||
					type == L"byteaddressbuffer" || type == L"rwbyteaddressbuffer" ||
					type == L"appendstructuredbuffer" || type == L"consumestructuredbuffer")
					config.bufferUavBinding = (config.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0;
			}
		}
		if (const auto *mflags = section.FindFirstSetting(L"misc_flags")) {
			const auto parsedMisc = MigotoResourceParserText::ParseMiscFlagsMask(*mflags, warnings);
			if (parsedMisc)
				AddCustomResourceFlags(config, 0, *parsedMisc, &warnings);
		}

		if (pool) {
			const bool isStatic = poolIndexType == PoolIndexType::Static;
			const auto targets = isStatic ? std::make_shared<std::unordered_set<size_t>>() : nullptr;
			float varDefault = 0.0f;
			if (const auto *dv = section.FindFirstSetting(L"pool_variable_default_value"))
				varDefault = readFloat(dv, 0.0f);
			section.fileTexturePool = FileTexturePoolIndex{static_cast<uint32_t>(poolSize), targets};
			auto entry = std::make_shared<FileTexturePool>();
			entry->size = static_cast<uint32_t>(poolSize);
			entry->name = IniDocumentText::ToLower(section.name);
			entry->resource = std::move(config);
			entry->staticDestinations = targets;
			entry->resetElementType = resetElementType;
			entry->variableDefault = varDefault;
			entry->indexType = poolIndexType;
			entry->lazyInitialization = lazyInit;
			entry->spatialRadius = spatialRadius;
			entry->keepAliveFrames = keepAliveFrames;
			entry->resetExpiredElements = resetExpired;
			entry->readRefreshesExpiration = readRefreshesExpiration;
			entry->allocateOnRead = allocateOnRead;
			entry->persistVariables = persistVariables;
			entry->maxCopiesPerFrame = poolMaxCopies;
			entry->InitializeIndexState();
			pools->emplace(entry->name, std::move(entry));
		} else {
			resources[section.name] = std::move(config);
		}
	}
	if (!limits.empty())
		for (const auto *section : sections)
			if (!MigotoIniCommandListUtils::StartsWithI(section->name, L"Pool"))
				limits.try_emplace(IniDocumentText::ToLower(section->name));
	return limits;
}

class MigotoFilterParser
{
public:
	static void ParseSections(
		const IniDocument &ini,
		ResourceFilterMap *filters,
		std::vector<std::wstring> &warnings,
		unsigned huntingMode = 2,
		MigotoCommandVmUtils::GlobalVariables *declarations = nullptr)
	{
		if (!filters)
			return;
		filters->clear();
		for (const auto &section : ini.Sections()) {
			if (!MigotoCommandListParserText::StartsWithI(section.name, L"Filter"))
				continue;
			auto filter = std::make_shared<RuntimeResourceFilter>();
			filter->name = IniDocumentText::ToLower(section.name);
			auto &meta = filter->metadata;
			meta.format = 0; // DXGI_FORMAT_UNKNOWN
			meta.formatValid = true;
			bool hasFormat = false;
			bool hasConfidence = false;

			const IniEntry *fmtEntry = section.FindFirstSetting(L"match_format");
			if (!fmtEntry)
				fmtEntry = section.FindFirstSetting(L"original_format");
			if (fmtEntry) {
				const uint32_t parsed = ParseFormatString(IniDocumentText::Trim(fmtEntry->value).c_str(), true);
				meta.format = parsed;
				meta.formatValid = parsed != UINT32_MAX;
				if (!meta.formatValid)
					warnings.push_back(L"Unknown " + fmtEntry->key + L"=" + fmtEntry->value + L" in [" + section.originalName + L"]");
				hasFormat = meta.formatValid;
			}

			const IniEntry *dhashEntry = section.FindFirstSetting(L"match_dhash");
			if (!dhashEntry)
				dhashEntry = section.FindFirstSetting(L"original_dhash");
			if (dhashEntry) {
				const auto trimmed = IniDocumentText::Trim(dhashEntry->value);
				wchar_t *end = nullptr;
				errno = 0;
				const unsigned long long parsedHash = std::wcstoull(trimmed.c_str(), &end, 16);
				if (end && end != trimmed.c_str() && *end == L'\0' && errno != ERANGE) {
					meta.dhash = static_cast<uint64_t>(parsedHash);
					meta.dhashSet = true;
				} else {
					warnings.push_back(dhashEntry->sourcePath + L":" + std::to_wstring(dhashEntry->lineNumber) +
						L" invalid " + dhashEntry->key + L"=" + dhashEntry->value);
				}
			}

			if (const IniEntry *confEntry = section.FindFirstSetting(L"match_confidence")) {
				hasConfidence = true;
				MigotoCommandVmUtils::ExpressionContext exprCtx;
				exprCtx.iniNamespace = confEntry->iniNamespace;
				exprCtx.iniEvaluation = MigotoCommandVmUtils::IniEvaluation::Setting;
				exprCtx.huntingMode = huntingMode;
				exprCtx.initializing = declarations;
				const std::wstring trimmedConf = IniDocumentText::Trim(confEntry->value);
				MigotoCommandVmUtils::ExpressionParser parser(trimmedConf, exprCtx);
				const float parsed = parser.Parse();
				if (!parser.ok || !std::isfinite(parsed)) {
					warnings.push_back(L"Invalid match_confidence in [" + section.originalName + L"]; using 0.75");
					meta.confidence = 0.75f;
				} else {
					meta.confidence = (std::max)(0.0f, (std::min)(1.0f, parsed));
				}
			}

			filter->empty = !hasFormat && !meta.dhashSet && !hasConfidence;
			filters->emplace(filter->name, std::move(filter));
		}
	}
};




struct ShaderRegexResourceDecl {
	uint32_t reg = 0;
	bool isBuffer = false;
};

struct ShaderRegexEdits {
	std::optional<std::string> replacement;
	std::set<std::string> temps;
	std::vector<std::string> declarations;

	bool ChangesBytecode() const { return replacement.has_value() || !declarations.empty(); }

	static bool ParseSharedIniParamsResourceDecl(std::string_view line, ShaderRegexResourceDecl *out = nullptr)
	{
		if (line.find('\n') != line.npos)
			return false;
		const auto trim = [](std::string_view s) {
			const auto first = s.find_first_not_of(" \t\r");
			if (first == s.npos)
				return std::string_view{};
			return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
		};
		const auto iequals = [](std::string_view a, std::string_view b) {
			if (a.size() != b.size())
				return false;
			for (size_t i = 0; i < a.size(); ++i) {
				const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
				const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
				if (ca != cb)
					return false;
			}
			return true;
		};
		auto s = trim(line);
		constexpr std::string_view kTex1D = "dcl_resource_texture1d";
		constexpr std::string_view kBuffer = "dcl_resource_buffer";
		bool isBuffer = false;
		if (s.size() > kTex1D.size() && iequals(s.substr(0, kTex1D.size()), kTex1D)) {
			s.remove_prefix(kTex1D.size());
			isBuffer = false;
		} else if (s.size() > kBuffer.size() && iequals(s.substr(0, kBuffer.size()), kBuffer)) {
			s.remove_prefix(kBuffer.size());
			isBuffer = true;
		} else {
			return false;
		}
		if (s.empty() || (s.front() != ' ' && s.front() != '\t' && s.front() != '('))
			return false;
		s = trim(s);
		if (s.empty() || s.front() != '(')
			return false;
		const auto closeParen = s.find(')');
		if (closeParen == s.npos)
			return false;
		std::string_view comps = s.substr(1, closeParen - 1);
		for (int i = 0; i < 4; ++i) {
			const auto comma = comps.find(',');
			if ((i < 3 && comma == comps.npos) || (i == 3 && comma != comps.npos))
				return false;
			const auto tok = trim(comma == comps.npos ? comps : comps.substr(0, comma));
			if (!iequals(tok, "float"))
				return false;
			if (comma != comps.npos)
				comps.remove_prefix(comma + 1);
		}
		s.remove_prefix(closeParen + 1);
		if (s.empty() || (s.front() != ' ' && s.front() != '\t'))
			return false;
		s = trim(s);
		if (s.size() < 2 || (s.front() != 't' && s.front() != 'T'))
			return false;
		s.remove_prefix(1);
		uint64_t regVal = 0;
		for (char ch : s) {
			if (ch < '0' || ch > '9')
				return false;
			regVal = regVal * 10u + static_cast<uint64_t>(ch - '0');
			if (regVal > UINT32_MAX)
				return false;
		}
		if (out) {
			out->reg = static_cast<uint32_t>(regVal);
			out->isBuffer = isBuffer;
		}
		return true;
	}

	bool HasResourceBindingDecl() const
	{
		return std::ranges::any_of(declarations, [](std::string_view d) {
			return ParseSharedIniParamsResourceDecl(d);
		});
	}

	static int DxilBraceDelta(std::string_view text)
	{
		int delta = 0;
		bool quoted = false;
		bool inComment = false;
		for (size_t i = 0; i < text.size(); ++i) {
			const char ch = text[i];
			if (ch == '\n') {
				inComment = false;
				quoted = false;
				continue;
			}
			if (inComment)
				continue;
			if (ch == '"')
				quoted = !quoted;
			else if (ch == ';' && !quoted)
				inComment = true;
			else if (!quoted) {
				if (ch == '{')
					++delta;
				else if (ch == '}')
					--delta;
			}
		}
		return delta;
	}

	static bool HasBalancedDxilBraces(std::string_view text, bool requireBraces)
	{
		int depth = 0;
		bool seenOpen = false;
		bool quoted = false;
		bool inComment = false;
		for (size_t i = 0; i < text.size(); ++i) {
			const char ch = text[i];
			if (ch == '\n') {
				inComment = false;
				quoted = false;
				continue;
			}
			if (inComment)
				continue;
			if (ch == '"')
				quoted = !quoted;
			else if (ch == ';' && !quoted)
				inComment = true;
			else if (!quoted) {
				if (ch == '{') {
					++depth;
					seenOpen = true;
				} else if (ch == '}') {
					--depth;
					if (depth < 0)
						return false;
				}
			}
		}
		return depth == 0 && (!requireBraces || seenOpen);
	}

	static std::string_view DxilAssignmentValue(std::string_view line, char prefix)
	{
		if (line.size() < 2 || line.front() != prefix || (line[1] >= '0' && line[1] <= '9'))
			return {};
		size_t end = line.find_first_of(" \t=", 1);
		if (line[1] == '"') {
			// LLVM escapes a quote inside an identifier as \22.
			end = line.find('"', 2);
			if (end == line.npos)
				return {};
			++end;
		}
		if (end == 1 || end == line.npos)
			return {};
		const auto equal = line.find_first_not_of(" \t", end);
		if (equal == line.npos || line[equal] != '=')
			return {};
		const auto value = line.find_first_not_of(" \t", equal + 1);
		return value == line.npos ? std::string_view{} : line.substr(value);
	}

	static bool IsDxilModuleVariable(std::string_view line)
	{
		if (line.find('\n') != line.npos)
			return false;
		auto value = DxilAssignmentValue(line, '@');
		const auto takeWord = [&value]() {
			const auto end = value.find_first_of(" \t");
			const auto word = value.substr(0, end);
			const auto next = value.find_first_not_of(" \t", end);
			value.remove_prefix(next == value.npos ? value.size() : next);
			return word;
		};
		const auto linkage = takeWord();
		if (linkage == "internal") {
			auto storage = takeWord();
			if (storage == "alias")
				return !value.empty();
			// DXC emits unnamed_addr before the optional address space for constant lookup tables.
			const bool unnamedAddress = storage == "unnamed_addr";
			if (unnamedAddress)
				storage = takeWord();
			if (storage == "addrspace(0)")
				storage = takeWord();
			return (storage == "constant" || (!unnamedAddress && storage == "global")) && !value.empty();
		}
		if (linkage == "external") {
			// DXC represents HLSL groupshared storage as an external TGSM global.
			return takeWord() == "addrspace(3)" && takeWord() == "global" && !value.empty();
		}
		if (linkage == "addrspace(3)") {
			// DXC also emits groupshared storage with an undef initializer and implicit external linkage.
			return takeWord() == "global" && !value.empty();
		}
		if (linkage == "global" || linkage == "constant" || linkage == "alias")
			return !value.empty();
		if (linkage == "unnamed_addr") {
			auto storage = takeWord();
			if (storage == "addrspace(0)")
				storage = takeWord();
			return storage == "constant" && !value.empty();
		}
		if (linkage == "addrspace(0)") {
			const auto storage = takeWord();
			return (storage == "global" || storage == "constant") && !value.empty();
		}
		return false;
	}

	static bool IsDxilNamedType(std::string_view line)
	{
		const auto value = DxilAssignmentValue(line, '%');
		if (!value.starts_with("type"))
			return false;
		const auto body = value.substr(4);
		if (body.empty())
			return false;
		const char first = body.front();
		if (first != ' ' && first != '\t' && first != '\n' && first != '\r' && first != '{' && first != '<')
			return false;
		return HasBalancedDxilBraces(body, false);
	}

	static bool IsDxilFunctionDefinition(std::string_view text)
	{
		if (!text.starts_with("define ") && !text.starts_with("define\t"))
			return false;
		const auto firstTok = text.find_first_not_of(" \t", 6);
		if (firstTok == text.npos)
			return false;
		const auto rest = text.substr(firstTok);
		if (!rest.starts_with("internal ") && !rest.starts_with("internal\t"))
			return false;
		const auto lparen = rest.find('(');
		const auto lbrace = rest.find('{');
		if (lparen == rest.npos || lbrace == rest.npos || lparen > lbrace)
			return false;
		return HasBalancedDxilBraces(text, true);
	}

	static bool IsDxilAttributeGroup(std::string_view line)
	{
		if (!line.starts_with("attributes ") && !line.starts_with("attributes\t"))
			return false;
		const auto hashPos = line.find_first_not_of(" \t", 10);
		if (hashPos == line.npos || line[hashPos] != '#')
			return false;
		size_t pos = hashPos + 1;
		const size_t digitsStart = pos;
		while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9')
			++pos;
		if (pos == digitsStart)
			return false;
		const auto eqPos = line.find_first_not_of(" \t", pos);
		if (eqPos == line.npos || line[eqPos] != '=')
			return false;
		const auto openPos = line.find_first_not_of(" \t\r\n", eqPos + 1);
		if (openPos == line.npos || line[openPos] != '{')
			return false;
		return HasBalancedDxilBraces(line.substr(openPos), true);
	}

	static bool IsDxilMetadataNode(std::string_view line)
	{
		if (line.size() < 6 || line.front() != '!' || line.find('\n') != line.npos)
			return false;
		size_t pos = 1;
		while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t' && line[pos] != '=')
			++pos;
		if (pos == 1 || pos >= line.size())
			return false;
		const auto name = line.substr(1, pos - 1);
		// Reserve !dx.* named metadata for the compiler/shader interface.
		if (name.starts_with("dx."))
			return false;
		const auto eqPos = line.find_first_not_of(" \t", pos);
		if (eqPos == line.npos || line[eqPos] != '=')
			return false;
		auto rhs = line.substr(eqPos + 1);
		const auto rhsStart = rhs.find_first_not_of(" \t");
		if (rhsStart == rhs.npos)
			return false;
		rhs.remove_prefix(rhsStart);
		if (rhs.starts_with("distinct ") || rhs.starts_with("distinct\t")) {
			const auto afterDistinct = rhs.find_first_not_of(" \t", 8);
			if (afterDistinct == rhs.npos)
				return false;
			rhs.remove_prefix(afterDistinct);
		}
		if (!rhs.starts_with("!{"))
			return false;
		return HasBalancedDxilBraces(rhs, true);
	}

	static bool IsDxilDeclaration(std::string_view line)
	{
		return line.starts_with("declare ") || line.starts_with("declare\t") ||
			IsDxilNamedType(line) || IsDxilModuleVariable(line) ||
			IsDxilFunctionDefinition(line) || IsDxilAttributeGroup(line) ||
			IsDxilMetadataNode(line);
	}
};

class ShaderRegexConfig
{
public:
	std::wstring section;
	std::wstring originalSection;
	std::wstring sourcePath;
	std::wstring sourceDir;
	std::wstring iniNamespace;
	std::vector<std::string> shaderModels;
	std::set<uint64_t> excludedHashes;
	uint32_t groupIndex = 0;
	CommandListLinks commandLists;
	std::vector<CommandListAction> actions;
	float filterIndex = migoto::UnsetShaderFilterIndex;
	bool handlingSkip = false;
	std::shared_ptr<const migoto::ShaderRegexCode> pattern;
	std::shared_ptr<const ShaderRegexEdits> edits;
	std::shared_ptr<const StaticShaderDrawCommands> staticDraw;
};

using ShaderRegexMap = std::map<std::wstring, ShaderRegexConfig>;

class MigotoShaderRegexParser
{
public:
	static void ParseSections(
		const IniDocument &ini, ShaderRegexMap *shaderRegexes, std::vector<std::wstring> &warnings,
		const IniNumericParseContext &context = {});
};



class MigotoShaderRegexParserText
{
public:
static std::wstring ShaderRegexGroupName(const std::wstring &section)
{
	size_t namespaceEnd = 0;
	if (IniDocumentText::ToLower(section).rfind(L"shaderregex\\", 0) == 0) {
		size_t suffixStart = section.find_last_of(L'\\');
		if (suffixStart != std::wstring::npos)
			namespaceEnd = suffixStart + 1;
	}
	size_t dot = section.find(L'.', namespaceEnd);
	if (dot == std::wstring::npos)
		return section;
	return section.substr(0, dot);
}

static bool IsShaderRegexMainSection(const std::wstring &section)
{
	return ShaderRegexGroupName(section) == section;
}

static void AppendShaderModels(
	const std::wstring &value, std::vector<std::string> *shaderModels)
{
	if (!shaderModels)
		return;

	size_t start = 0;
	while (start <= value.size()) {
		size_t space = value.find_first_of(L" \t\r\n", start);
		std::wstring token = space == std::wstring::npos ?
			value.substr(start) : value.substr(start, space - start);
		token = IniDocumentText::ToLower(IniDocumentText::Trim(token));
		if (!token.empty()) {
			std::string model;
			model.reserve(token.size());
			bool ascii = true;
			for (wchar_t ch : token) {
				if (ch > 0x7f) {
					ascii = false;
					break;
				}
				model.push_back(static_cast<char>(ch));
			}
			if (ascii)
				shaderModels->push_back(model);
		}
		if (space == std::wstring::npos)
			break;
		start = space + 1;
	}
}

};

inline void MigotoShaderRegexParser::ParseSections(
	const IniDocument &ini, ShaderRegexMap *shaderRegexes, std::vector<std::wstring> &warnings,
	const IniNumericParseContext &context)
{
	if (!shaderRegexes)
		return;

	shaderRegexes->clear();
	std::set<std::wstring> disabled;
	std::map<std::wstring, ShaderRegexEdits> edits;
	for (const IniSection &section : ini.Sections()) {
		if (!MigotoIniCommandListUtils::StartsWithI(section.name, L"ShaderRegex"))
			continue;

		std::wstring groupName = MigotoShaderRegexParserText::ShaderRegexGroupName(section.name);
		if (const auto *main = ini.FindSection(groupName.c_str()))
			groupName = main->name;
		ShaderRegexConfig &config = (*shaderRegexes)[groupName];
		if (config.section.empty()) {
			config.section = groupName;
			config.originalSection = section.originalName.empty() ? groupName : MigotoShaderRegexParserText::ShaderRegexGroupName(section.originalName);
			config.sourcePath = section.sourcePath;
			config.sourceDir = section.sourceDir;
			config.iniNamespace = section.iniNamespace;
		}

		const bool isMain = MigotoShaderRegexParserText::IsShaderRegexMainSection(section.name);
		if (!isMain) {
			const auto *suffix = section.name.c_str() + groupName.size();
			if (!_wcsicmp(suffix, L".InsertDeclarations")) {
				auto &lines = edits[groupName].declarations;
				std::string block;
				int braceDepth = 0;
				for (const auto &entry : section.entries) {
					const auto narrow = migoto::NarrowShaderRegexText(IniDocumentText::Trim(entry.rawLine));
					if (narrow.empty())
						continue;
					if (!block.empty()) {
						block.push_back('\n');
						block.append(narrow);
						braceDepth += ShaderRegexEdits::DxilBraceDelta(narrow);
						if (braceDepth <= 0) {
							lines.push_back(std::move(block));
							block.clear();
							braceDepth = 0;
						}
						continue;
					}
					const int delta = ShaderRegexEdits::DxilBraceDelta(narrow);
					if (delta > 0 &&
						(narrow.starts_with("define ") || narrow.starts_with("define\t") ||
						 narrow.front() == '%' || narrow.starts_with("attributes ") ||
						 narrow.starts_with("attributes\t"))) {
						block = narrow;
						braceDepth = delta;
					} else {
						lines.push_back(narrow);
					}
				}
				if (!block.empty())
					lines.push_back(std::move(block));
				continue;
			}
			const bool replace = !_wcsicmp(suffix, L".Pattern.Replace");
			if (!replace && _wcsicmp(suffix, L".Pattern")) {
				warnings.push_back(section.sourcePath + L" [" + section.name + L"] unsupported ShaderRegex subsection; group disabled");
				disabled.insert(groupName);
				continue;
			}
			std::string expression;
			for (const auto &entry : section.entries) {
				const auto line = IniDocumentText::Trim(entry.rawLine);
				expression += migoto::NarrowShaderRegexText(line);
			}
			if (replace) {
				edits[groupName].replacement = std::move(expression);
				continue;
			}
			int error = 0;
			size_t offset = 0;
			config.pattern.reset(migoto::CompileShaderRegex(expression, error, offset), migoto::FreeShaderRegex);
			if (!config.pattern) {
				warnings.push_back(section.sourcePath + L" [" + section.name + L"] PCRE2 error " +
					std::to_wstring(error) + L" at offset " + std::to_wstring(offset) + L"; group disabled");
				disabled.insert(groupName);
			}
			continue;
		}

		config.section = section.name;
		config.originalSection = section.originalName.empty() ? section.name : section.originalName;
		config.sourcePath = section.sourcePath;
		config.sourceDir = section.sourceDir;
		config.iniNamespace = section.iniNamespace;
		bool readTemps = false;
		bool readFilterIndex = false;
		int branchDepth = 0;
		bool canAbortBefore = false;
		CommandListDeclarations localScope(nullptr);
		for (const IniEntry &entry : section.entries) {
			CommandListAction rawAction;
			if (MigotoCommandListParser::ParseActionFromRawLine(entry.rawLine, &rawAction) &&
				(!entry.hasEquals || rawAction.kind == CommandListActionKind::ControlFlow)) {
				if (rawAction.kind == CommandListActionKind::ControlFlow)
					canAbortBefore = true;
				UpdateCommandBranchDepth(rawAction, branchDepth);
				MigotoCommandListParser::ResolveActionReferences(&rawAction, entry.iniNamespace);
				if (localScope.Observe(rawAction))
					config.actions.push_back(rawAction);
				continue;
			}
			if (!entry.hasEquals) {
				continue;
			}

			std::wstring key = IniDocumentText::ToLower(IniDocumentText::Trim(entry.key));
			std::wstring value = IniDocumentText::Trim(entry.value);
			if (key == L"shader_model") {
				MigotoShaderRegexParserText::AppendShaderModels(value, &config.shaderModels);
				continue;
			}
			if (key == L"exclude_hash") {
				if (!migoto::AddShaderRegexExcludedHash(config.excludedHashes, value)) {
					warnings.push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
						L" [" + groupName + L"] invalid exclude_hash=" + value + L"; group disabled");
					// Each main section is merged by IniDocument before this pass.
					// Empty models remove the whole group in the final cleanup.
					config.shaderModels.clear();
					break;
				}
				continue;
			}
			if (key == L"temps") {
				if (!readTemps) {
					edits[groupName].temps = migoto::ParseShaderRegexTemps(migoto::NarrowShaderRegexText(value));
					readTemps = true;
				}
				continue;
			}
			if (key == L"filter_index") {
				if (!readFilterIndex)
					config.filterIndex = ReadShaderFilterIndex(entry, &warnings, context);
				readFilterIndex = true;
				continue;
			}

			if (key == L"handling") {
				std::wstring handling = IniDocumentText::ToLower(IniDocumentText::Trim(value));
				if (handling == L"skip" || handling == L"abort") {
					if (handling == L"abort")
						canAbortBefore = true;
					else if (handling == L"skip")
						config.handlingSkip |= (branchDepth == 0 && !canAbortBefore);
					CommandListAction action;
					if (MigotoCommandListParser::ParseActionFromEntry(key, handling, &action, &entry)) {
						MigotoCommandListParser::ResolveActionReferences(&action, entry.iniNamespace);
						config.actions.push_back(action);
					}
				}
				continue;
			}

			CommandListAction action;
			if (MigotoCommandListParser::ParseActionFromEntry(key, value, &action, &entry, section.name, &ini)) {
				MigotoCommandListParser::PreserveResourceAssignmentName(entry, &action);
				MigotoCommandListParser::ResolveActionReferences(&action, entry.iniNamespace);
				if (action.kind == CommandListActionKind::HandlingAbort ||
					action.kind == CommandListActionKind::Run ||
					action.kind == CommandListActionKind::CheckTextureOverride)
					canAbortBefore = true;
				if (localScope.Observe(action))
					config.actions.push_back(action);
				continue;
			}

			const size_t prevPre = config.commandLists.pre.size();
			const size_t prevMain = config.commandLists.main.size();
			MigotoCommandListParser::ParseLinksFromEntry(key, entry.value, &config.commandLists);
			if (config.commandLists.pre.size() != prevPre || config.commandLists.main.size() != prevMain)
				canAbortBefore = true;
		}

		MigotoCommandListParser::ResolveLinks(&config.commandLists, section.iniNamespace);
	}

	for (auto &[name, edit] : edits) {
		auto &group = shaderRegexes->at(name);
		const bool hasEdits = edit.ChangesBytecode() || !edit.temps.empty();
		const auto dxilDeclarations = std::ranges::count_if(edit.declarations, ShaderRegexEdits::IsDxilDeclaration);
		const auto sharedResourceDeclarations = std::ranges::count_if(edit.declarations, [](std::string_view d) {
			return ShaderRegexEdits::ParseSharedIniParamsResourceDecl(d);
		});
		if (std::erase_if(group.shaderModels, [&](const std::string &model) {
			const bool sm6 = model.size() >= 6 && model.compare(2, 3, "_6_") == 0;
			return sm6 ? (dxilDeclarations + sharedResourceDeclarations) != std::ssize(edit.declarations)
				: dxilDeclarations != 0;
		}))
			warnings.push_back(group.sourcePath + L" [" + name + L"] InsertDeclarations incompatible with shader model; incompatible models disabled");
		if (!group.pattern) {
			if (edit.replacement && !disabled.contains(name)) {
				warnings.push_back(group.sourcePath + L" [" + name + L"] replacement requires .Pattern; group disabled");
				disabled.insert(name);
			}
			// DX11 links model-only groups without disassembling or inserting declarations.
			continue;
		}
		for (const auto &reg : edit.temps) {
			if (migoto::ShaderRegexHasNamedGroup(group.pattern.get(), reg.c_str())) {
				warnings.push_back(group.sourcePath + L" [" + name + L"] named capture overlaps temps; group disabled");
				disabled.insert(name);
				break;
			}
		}
		if (hasEdits)
			group.edits = std::make_shared<const ShaderRegexEdits>(std::move(edit));
	}

	uint32_t groupIndex = 0;
	for (auto it = shaderRegexes->begin(); it != shaderRegexes->end();) {
		if (it->second.shaderModels.empty() || disabled.contains(it->first)) {
			it = shaderRegexes->erase(it);
		} else {
			it->second.groupIndex = groupIndex++;
			++it;
		}
	}
}


inline DX12DeviceSettings ParseDeviceSettings(const IniDocument &ini, std::vector<std::wstring> *warnings = nullptr)
{
	DX12DeviceSettings out{};
	const IniSection *device = ini.FindSection(L"Device");
	if (!device)
		return out;

	auto readInt = [&](const wchar_t *key, int &dst) {
		if (const IniEntry *entry = device->FindGlobalSetting(key)) {
			if (const auto parsed = MigotoCommandVmUtils::ReadEarlyIniInteger(entry->value))
				dst = *parsed;
			else if (warnings)
				warnings->push_back(std::wstring(L"Invalid [Device] ") + key + L": " + entry->value);
		}
	};
	auto readBool = [&](const wchar_t *key, bool &dst) {
		if (const IniEntry *entry = device->FindGlobalSetting(key)) {
			if (const auto parsed = MigotoCommandVmUtils::ReadEarlyIniBoolean(entry->value))
				dst = *parsed;
			else if (warnings)
				warnings->push_back(std::wstring(L"Invalid [Device] ") + key + L": " + entry->value);
		}
	};

	readInt(L"width", out.width);
	readInt(L"height", out.height);
	readInt(L"refresh_rate", out.refreshRate);
	readInt(L"full_screen", out.fullScreen);
	readInt(L"upscaling", out.upscaling);
	readInt(L"upscale_mode", out.upscaleMode);
	readBool(L"allow_windowcommands", out.allowWindowCommands);
	readBool(L"hide_cursor", out.hideCursor);
	readBool(L"cursor_upscaling_bypass", out.cursorUpscalingBypass);

	if (const IniEntry *entry = device->FindGlobalSetting(L"get_resolution_from")) {
		const std::wstring lowered = IniDocumentText::ToLower(IniDocumentText::Trim(entry->value));
		if (lowered == L"swap_chain")
			out.getResolutionFrom = DX12GetResolutionFrom::SwapChain;
		else if (lowered == L"depth_stencil")
			out.getResolutionFrom = DX12GetResolutionFrom::DepthStencil;
		else if (!lowered.empty() && warnings)
			warnings->push_back(L"Invalid [Device] get_resolution_from: " + entry->value);
	}

	if (const IniEntry *entry = device->FindGlobalSetting(L"filter_refresh_rate")) {
		size_t pos = 0;
		const std::wstring &raw = entry->value;
		while (pos < raw.size() && out.filterRefreshRateCount < out.filterRefreshRates.size()) {
			size_t comma = raw.find(L',', pos);
			std::wstring token = IniDocumentText::Trim(
				comma == std::wstring::npos ? raw.substr(pos) : raw.substr(pos, comma - pos));
			if (!token.empty()) {
				if (const auto parsed = MigotoCommandVmUtils::ReadEarlyIniInteger(token); parsed && *parsed > 0)
					out.filterRefreshRates[out.filterRefreshRateCount++] = *parsed;
				else if (warnings)
					warnings->push_back(L"Invalid [Device] filter_refresh_rate token: " + token);
			}
			if (comma == std::wstring::npos)
				break;
			pos = comma + 1;
		}
	}

	return out;
}

} // namespace Bunny

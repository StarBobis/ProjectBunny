#include "DX12ModRuntimeInternal.h"
#include "D3D_Shaders/stdafx.h"
#include "DX12ShaderFixFiles.h"
#include "DX12ShaderFixIndex.h"
#include "DX12ShaderRegexCache.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include "ShaderTools/DX12DxilRegexTemps.h"
#include <unordered_set>

namespace {
static_assert(migoto::ShaderRegexTempLimit == D3D12_COMMONSHADER_TEMP_REGISTER_COUNT);

void LogAssembly([[maybe_unused]] const char *format, ...)
{
#if DX12_TIMING_BUILD
	va_list args;
	va_start(args, format);
	DX12DiagLog::FieldsV("DX12ShaderRegex", format, args, false);
	va_end(args);
#endif
}

using Pattern = std::shared_ptr<const migoto::ShaderRegexCode>;
struct ShaderRule {
	uint32_t index;
	Pattern pattern;
	std::shared_ptr<const Bunny::ShaderRegexEdits> edits;
	std::wstring exportName;
};

struct ShaderMatches {
	std::vector<uint32_t> groups;
	std::shared_ptr<const DX12FixedShader> patch;
	std::optional<std::vector<uint32_t>> gameGroups;
};

// Protected by gModLock. Group IDs refer to the current configuration generation.
std::shared_ptr<const DX12ShaderRegexCache> diskCache;
std::unordered_map<UINT64, ShaderMatches> shaderMatches;
std::unordered_set<UINT64> unlinkedRegexShaders;
bool hasPatterns = false;
bool needsFixMatch = false;

struct ShaderMatchWork {
	const char *stage;
	UINT64 hash;
	bool dxil;
	std::shared_ptr<const DX12ShaderRegexCache> cache;
	DX12DxbcDisassemblyOptions dxbc;
	std::vector<ShaderRule> rules;
	ShaderMatches result;
	bool insertedModuleData = false;
};

void CollectShaderLocked(const char *stage, UINT64 hash, const std::string &model, std::vector<ShaderMatchWork> &work)
{
	if (!hash || model.size() < 6 || shaderMatches.contains(hash) || unlinkedRegexShaders.contains(hash))
		return;
	const bool dxil = model[3] == '6';
	if (!dxil && model[3] != '4' && model[3] != '5')
		return;
	ShaderMatchWork shader{stage, hash, dxil, diskCache, gShaderFixIndex.dxbc};
	for (const auto &[name, group] : gShaderRegexes) {
		if (!group.excludedHashes.contains(hash) && ShaderModelMatchesRegex(group, model)) {
			// SSA names only take effect in replacements. A temps-only DXIL
			// pattern remains eligible when another group's edit is rejected.
			const bool matchOnly = dxil && group.edits && !group.edits->ChangesBytecode();
			shader.rules.push_back({group.groupIndex, group.pattern, matchOnly ? nullptr : group.edits,
				diskCache && diskCache->ExportsFixed() && group.edits ? group.section : std::wstring{}});
		}
	}
	work.push_back(std::move(shader));
}

std::string_view NextDxilCodeLine(std::string_view &text);

std::string NormalizeDxilDeclaration(std::string_view declaration, bool collapseLines)
{
	std::string normalized;
	while (!declaration.empty()) {
		const auto line = NextDxilCodeLine(declaration);
		if (line.empty())
			continue;
		if (!normalized.empty())
			normalized.push_back(collapseLines ? ' ' : '\n');
		normalized.append(line);
	}
	return normalized;
}

bool InsertDxilDeclarations(std::string &listing, const std::vector<std::string> &declarations)
{
	std::unordered_set<std::string> present;
	std::string_view source = listing;
	size_t typeInsertion = 0;
	bool inPreamble = true;
	while (!source.empty()) {
		const auto line = NextDxilCodeLine(source);
		if (Bunny::ShaderRegexEdits::IsDxilDeclaration(line))
			present.emplace(line);
		if (inPreamble) {
			inPreamble = line.starts_with("target ") || line.starts_with("source_filename ") ||
				Bunny::ShaderRegexEdits::IsDxilNamedType(line);
			if (inPreamble)
				typeInsertion = listing.size() - source.size();
		}
	}
	// Aggregates must be sized before instructions like getelementptr use them.
	// Function prototypes, internal helpers, attribute groups and metadata stay
	// at the end, visible there to subsequent regex groups.
	std::string types, variables, functions, attributes, metadata;
	for (std::string_view declaration : declarations) {
		const bool isType = Bunny::ShaderRegexEdits::IsDxilNamedType(declaration);
		const bool isAttr = Bunny::ShaderRegexEdits::IsDxilAttributeGroup(declaration);
		const bool isVar = !isType && !isAttr && Bunny::ShaderRegexEdits::IsDxilModuleVariable(declaration);
		const bool isMeta = !isType && !isAttr && !isVar && Bunny::ShaderRegexEdits::IsDxilMetadataNode(declaration);
		const std::string normalized = NormalizeDxilDeclaration(declaration, isType || isAttr);
		if (normalized.empty() || !present.insert(normalized).second)
			continue;
		if (isType)
			types.append(normalized).push_back('\n');
		else if (isVar)
			variables.append(normalized).push_back('\n');
		else if (isAttr)
			attributes.append(normalized).push_back('\n');
		else if (isMeta)
			metadata.append(normalized).push_back('\n');
		else
			functions.append(normalized).push_back('\n');
	}
	const bool insertedHeaderData = !types.empty() || !variables.empty();
	const bool insertedTailData = !attributes.empty() || !metadata.empty();
	types.append(variables);
	if (!types.empty())
		listing.insert(typeInsertion, types);
	std::string tail;
	tail.append(functions).append(attributes).append(metadata);
	if (!tail.empty())
		listing.append("\n").append(tail);
	return insertedHeaderData || insertedTailData;
}

bool ApplyRule(const ShaderRule &rule, std::string_view original, std::optional<std::string> &edited,
	bool &patched, bool &cacheable, ShaderMatchWork &shader)
{
	const std::string_view current = edited ? std::string_view(*edited) : original;
	const auto *edit = rule.edits.get();
	unsigned count = 0;
	if (!shader.dxil && edit && !edit->temps.empty() && !migoto::ReadShaderRegexTempCount(current, count, LogAssembly))
		return false;
	const bool replace = edit && edit->replacement.has_value();
	if (!replace) {
		const auto rc = migoto::MatchShaderRegex(rule.pattern.get(), current);
		if (rc < 0) {
			cacheable &= rc == -1; // PCRE2_ERROR_NOMATCH
			return false;
		}
	}
	if (!edit || !edit->ChangesBytecode())
		return true;
	if (!edited)
		edited.emplace(original);
	if (replace) {
		const int rc = shader.dxil && !edit->temps.empty() ?
			dx12_dxil_regex::ReplaceWithTemps(rule.pattern.get(), *edited, *edit->replacement, edit->temps) :
			migoto::ReplaceShaderRegexWithTemps(rule.pattern.get(), *edited, *edit->replacement, edit->temps, count, LogAssembly);
		if (rc <= 0) {
			if (rc < 0) {
				cacheable = false;
				DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,substitute=%d", shader.stage, shader.hash, rc);
			}
			return false;
		}
	}
	if (shader.dxil) {
		if (!edit->declarations.empty())
			shader.insertedModuleData |= InsertDxilDeclarations(*edited, edit->declarations);
		// Even duplicate-only declarations follow the DXIL no-change rollback:
		// edit commands require the successfully assembled replacement to be bound.
		patched = true;
	} else {
		patched |= migoto::FinishShaderRegexGroup(*edited, count, edit->temps.size(), edit->declarations, replace, LogAssembly);
	}
	return true;
}

// DXC re-encodes even an unedited disassembly. A change confined to F9's
// comments must not produce a replacement PSO and link its edit commands.
std::string_view NextDxilCodeLine(std::string_view &text)
{
	while (!text.empty()) {
		const auto end = text.find('\n');
		auto line = text.substr(0, end);
		text.remove_prefix(end == text.npos ? text.size() : end + 1);
		bool quoted = false;
		for (size_t i = 0; i < line.size(); ++i) {
			if (line[i] == '"')
				quoted = !quoted; // LLVM encodes a literal double quote inside a string as \22.
			else if (line[i] == ';' && !quoted) {
				line = line.substr(0, i);
				break;
			}
		}
		const auto first = line.find_first_not_of(" \t\r");
		if (first != line.npos)
			return line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
	}
	return {};
}

bool DxilCodeChanged(std::string_view original, std::string_view edited, bool insertedModuleData)
{
	// DXC drops unreferenced types/globals/attributes/metadata but still re-encodes
	// the container. If the original code only gains unused module data, keep the game PSO.
	auto before = NextDxilCodeLine(original);
	while (!edited.empty()) {
		const auto after = NextDxilCodeLine(edited);
		if (after == before)
			before = NextDxilCodeLine(original);
		else if (!insertedModuleData || (!Bunny::ShaderRegexEdits::IsDxilNamedType(after) &&
			!Bunny::ShaderRegexEdits::IsDxilModuleVariable(after) &&
			!Bunny::ShaderRegexEdits::IsDxilAttributeGroup(after) &&
			!Bunny::ShaderRegexEdits::IsDxilMetadataNode(after)))
			return true;
	}
	return !before.empty();
}

bool MatchInstructions(ShaderMatchWork &shader, std::vector<byte_t> &bytes, uint64_t generation)
{
	std::vector<byte_t> assembly;
	Microsoft::WRL::ComPtr<IDxcBlobUtf8> dxil;
	std::string_view original;
	if (shader.dxil) {
		dxil = DX12DisassembleDxil(bytes);
		if (!dxil) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,dxil_disassembly_failed=1", shader.stage, shader.hash);
			return false;
		}
		original = {dxil->GetStringPointer(), dxil->GetStringLength()};
	} else {
		if (!DX12DisassembleDxbc(bytes, assembly, shader.dxbc)) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,dxbc_disassembly_failed=1", shader.stage, shader.hash);
			return false;
		}
		original = {reinterpret_cast<const char *>(assembly.data()), assembly.size()};
	}
	const auto modelOnly = shader.result.groups.size();
	std::optional<std::string> edited;
	bool patched = false;
	bool cacheable = true;
	std::wstring exportGroups;
	for (const auto &rule : shader.rules) {
		bool groupPatched = false;
		if (!rule.pattern || !ApplyRule(rule, original, edited, groupPatched, cacheable, shader))
			continue;
		shader.result.groups.push_back(rule.index);
		patched |= groupPatched;
		if (groupPatched && !rule.exportName.empty())
			exportGroups.append(L"[").append(rule.exportName).append(L"]");
	}
	// DX11 exports the actual text submitted to the assembler, including a
	// rejected candidate. This diagnostic is independent of the binary cache.
	if (shader.cache && shader.cache->ExportsFixed())
		shader.cache->ExportCandidate(shader.hash, shader.stage, generation, exportGroups,
			patched ? std::string_view(*edited) : std::string_view{}, shader.dxil);

	if (!patched)
		return cacheable;
	if (shader.dxil) {
		auto gameGroups = std::vector<uint32_t>(shader.result.groups.begin(), shader.result.groups.begin() + modelOnly);
		for (const auto &rule : shader.rules) {
			if (rule.pattern && !rule.edits && migoto::MatchShaderRegex(rule.pattern.get(), original) >= 0)
				gameGroups.push_back(rule.index);
		}
		std::sort(gameGroups.begin(), gameGroups.end());
		if (cacheable && *edited != original && DxilCodeChanged(original, *edited, shader.insertedModuleData)) {
			std::string diagnostics;
			const auto result = DX12AssembleDxilReplacement(bytes, *edited, diagnostics, original);
			if (result) {
				const auto *begin = static_cast<const uint8_t *>(result->GetBufferPointer());
				std::vector<uint8_t> bytecode(begin, begin + result->GetBufferSize());
				if (bytecode != bytes) {
					shader.result.patch = std::make_shared<DX12FixedShader>(shader.hash, std::move(bytecode), DX12ShaderFixSource::DxilRegex);
					shader.result.gameGroups.emplace(std::move(gameGroups));
					return cacheable;
				}
			} else {
				DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,dxil_patch=%s", shader.stage, shader.hash, diagnostics.c_str());
			}
		}
		// A failed or cancelled sequence of edits runs the game shader. Match-only
		// commands must then see its original text, including groups after the edits.
		shader.result.groups = std::move(gameGroups);
		return false;
	}
	if (*edited == original)
		return cacheable;
	std::vector<char> source(edited->begin(), edited->end());
	std::vector<byte_t> bytecode;
	std::vector<AssemblerParseError> errors;
	try {
		const std::lock_guard lock(gDX12ShaderAssemblyLock);
		const auto hr = AssembleFluganWithSignatureParsing(&source, &bytecode, &errors);
		if (FAILED(hr) || bytecode.empty()) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assemble=0x%08lx", shader.stage, shader.hash, hr);
			return false;
		}
	} catch ([[maybe_unused]] const std::exception &error) {
		DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assemble=%s", shader.stage, shader.hash, error.what());
		return false;
	}
	for ([[maybe_unused]] const auto &error : errors)
		DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assembler warning=%s", shader.stage, shader.hash, error.what());
	if (bytecode != bytes)
		shader.result.patch = std::make_shared<DX12FixedShader>(shader.hash, std::move(bytecode), DX12ShaderFixSource::DxbcRegex);
	return cacheable;
}

void ResolveShader(ShaderMatchWork &shader, uint64_t generation)
{
	bool needsAssembly = false;
	for (const auto &rule : shader.rules) {
		if (rule.pattern)
			needsAssembly = true;
		else
			shader.result.groups.push_back(rule.index);
	}
	std::string_view renderer;
	std::vector<byte_t> original;
	bool canReadCache = bool(shader.cache);
	if (shader.cache && shader.dxil) {
		// Model-only SM6 rules need neither the DXC module nor instruction cache files.
		const bool hasReplacement = std::any_of(shader.rules.begin(), shader.rules.end(),
			[](const ShaderRule &rule) { return rule.edits && rule.edits->ChangesBytecode(); });
		if (needsAssembly)
			renderer = DX12DxilDisassemblerVersion();
		if (hasReplacement)
			original = DX12CopyOriginalShaderBytecode(shader.stage, shader.hash);
		if (renderer.empty() || (hasReplacement && original.empty()))
			canReadCache = false;
	}
	const auto cacheKey = canReadCache ? shader.cache->Key(renderer, original) : std::nullopt;
	if (cacheKey) {
		std::vector<uint32_t> eligible, gameEligible;
		for (const auto &rule : shader.rules) {
			eligible.push_back(rule.index);
			if (!original.empty() && !rule.edits)
				gameEligible.push_back(rule.index);
		}
		DX12ShaderRegexDiskResult record;
		if (shader.cache->Read(shader.hash, shader.stage, *cacheKey, eligible, gameEligible, record) &&
			(record.bytecode.empty() || !shader.dxil || DX12ValidateCachedDxilReplacement(original, record.bytecode))) {
			if (!record.bytecode.empty()) {
				if (shader.dxil)
					shader.result.gameGroups.emplace(std::move(record.gameGroups));
				shader.result.patch = std::make_shared<DX12FixedShader>(shader.hash, std::move(record.bytecode),
					shader.dxil ? DX12ShaderFixSource::DxilRegex : DX12ShaderFixSource::DxbcRegex);
			}
			shader.result.groups = std::move(record.groups);
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,disk_hit=%s", shader.stage, shader.hash,
				shader.result.patch ? "patch" : (shader.result.groups.empty() ? "miss" : "match"));
			return;
		}
	}
	if (needsAssembly && original.empty())
		original = DX12CopyOriginalShaderBytecode(shader.stage, shader.hash);
	if (!needsAssembly && shader.cache && shader.cache->ExportsFixed())
		shader.cache->ExportCandidate(shader.hash, shader.stage, generation, {}, {}, shader.dxil);
	const bool complete = !needsAssembly || MatchInstructions(shader, original, generation);
	std::sort(shader.result.groups.begin(), shader.result.groups.end());
	if (complete && cacheKey) {
		const auto bytes = shader.result.patch ? std::span<const unsigned char>(shader.result.patch->bytes) :
			std::span<const unsigned char>{};
		const auto gameGroups = shader.result.gameGroups ? std::span<const uint32_t>(*shader.result.gameGroups) :
			std::span<const uint32_t>{};
		shader.cache->Store(shader.hash, shader.stage, *cacheKey, shader.result.groups, gameGroups, bytes, generation);
	}
}
}

bool DX12ResetShaderRegexMatchesLocked(std::shared_ptr<const DX12ShaderRegexCache> cache)
{
	diskCache = std::move(cache);
	shaderMatches.clear();
	unlinkedRegexShaders.clear();
	hasPatterns = std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return bool(entry.second.pattern); });
	// With export enabled, even a cold model-only or nonmatching group may
	// need to remove a stale candidate. An empty config leaves the directory alone.
	needsFixMatch = (diskCache && diskCache->ExportsFixed() && !gShaderRegexes.empty()) ||
		std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return entry.second.edits && entry.second.edits->ChangesBytecode(); });
	return needsFixMatch;
}

std::shared_ptr<const DX12FixedShader> DX12ShaderRegexPatchLocked(UINT64 hash)
{
	const auto found = shaderMatches.find(hash);
	return found == shaderMatches.end() ? nullptr : found->second.patch;
}

bool DX12ShaderRegexMatchedLocked(const Bunny::ShaderRegexConfig &group, uint64_t hash, const std::string &model, bool boundDxilPatch)
{
	if (unlinkedRegexShaders.contains(hash))
		return false;
	const auto found = shaderMatches.find(hash);
	if (found != shaderMatches.end()) {
		const auto &groups = !boundDxilPatch && found->second.gameGroups ? *found->second.gameGroups : found->second.groups;
		return std::binary_search(groups.begin(), groups.end(), group.groupIndex);
	}
	return !group.pattern && !group.excludedHashes.contains(hash) && ShaderModelMatchesRegex(group, model);
}

// Returns holding gModLock exclusively, with the shader matches ready for the
// same configuration that the caller will use to build its PSO plan.
void DX12AcquireShaderOverrideMatchLock(ID3D12PipelineState *pipelineState, bool needFilterValues)
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	while (needsFixMatch || ((hasPatterns || (diskCache && !gShaderRegexes.empty())) &&
		(needFilterValues || DX12ModHasActiveShaderOverrides()))) {
		DX12PsoShaderInfo info;
		if (!DX12GetPipelineStateShaderInfo(pipelineState, &info))
			return;
		std::vector<ShaderMatchWork> work;
		if (info.hasCS)
			CollectShaderLocked("cs", info.cs, info.csModel, work);
		else
			info.VisitGraphics([&](const char *stage, UINT64 hash, const std::string &model) {
				CollectShaderLocked(stage, hash, model, work);
			});
		if (work.empty())
			return;
		const auto generation = gReloadGeneration;
		ReleaseSRWLockExclusive(&gModLock);
		for (auto &shader : work)
			ResolveShader(shader, generation);
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
		if (generation == gReloadGeneration) {
			for (auto &shader : work)
				shaderMatches.try_emplace(shader.hash, std::move(shader.result));
		}
	}
}

// Return with the shared snapshot lock held. Only a cold PSO with replacement
// rules needs exclusive access to populate the per-shader cache after F10.
void DX12AcquireShaderFixSnapshotLock(ID3D12PipelineState *pipelineState)
{
	UINT64 prepared = 0;
	for (;;) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		if (!needsFixMatch || prepared == gReloadGeneration)
			return;
		const auto found = gPsoRecords.find(pipelineState);
		if (found == gPsoRecords.end() || found->second.replacement ||
			found->second.replacementNoopGeneration == gReloadGeneration)
			return;
		ReleaseSRWLockShared(&gModLock);
		DX12AcquireShaderOverrideMatchLock(pipelineState);
		prepared = gReloadGeneration;
		ReleaseSRWLockExclusive(&gModLock);
	}
}

bool DX12ModFindShaderRegexPatchBytes(UINT64 hash, std::vector<uint8_t> &outBytes)
{
	outBytes.clear();
	if (!hash)
		return false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto it = shaderMatches.find(hash);
	if (it != shaderMatches.end() && it->second.patch && !it->second.patch->bytes.empty()) {
		outBytes.assign(it->second.patch->bytes.begin(), it->second.patch->bytes.end());
	}
	ReleaseSRWLockShared(&gModLock);
	return !outBytes.empty();
}

bool DX12ModLookupShaderRegexInfoText(UINT64 hash, std::wstring *outInfoText)
{
	if (outInfoText)
		outInfoText->clear();
	if (!hash || !outInfoText)
		return false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (unlinkedRegexShaders.contains(hash)) {
		ReleaseSRWLockShared(&gModLock);
		return false;
	}
	std::vector<std::wstring> matchedNames;
	const auto it = shaderMatches.find(hash);
	if (it != shaderMatches.end() && !it->second.groups.empty()) {
		for (const auto &[name, group] : gShaderRegexes) {
			if (std::binary_search(it->second.groups.begin(), it->second.groups.end(), group.groupIndex))
				matchedNames.push_back(group.section);
		}
	}
	ReleaseSRWLockShared(&gModLock);
	if (matchedNames.empty())
		return false;
	std::sort(matchedNames.begin(), matchedNames.end());
	std::wstring text = L"ShaderRegex: ";
	for (size_t i = 0; i < matchedNames.size(); ++i) {
		if (i)
			text += L", ";
		text += matchedNames[i];
	}
	*outInfoText = std::move(text);
	return true;
}

bool DX12ModUnlinkShaderRegexForHash(UINT64 hash)
{
	if (!hash)
		return false;
	bool unlinked = false;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	const auto it = shaderMatches.find(hash);
	if (it != shaderMatches.end() && (!it->second.groups.empty() || it->second.patch)) {
		shaderMatches.erase(it);
		unlinked = true;
	}
	if (unlinked) {
		unlinkedRegexShaders.insert(hash);
		++gReloadGeneration;
		InterlockedExchange64(
			reinterpret_cast<volatile LONG64 *>(&gShaderOverrideNegativeCacheGeneration),
			static_cast<LONG64>(gReloadGeneration));
		for (auto &item : gPsoRecords) {
			gShaderFixIndex.PrepareReload(item.second.previousReplacement, item.second.replacement, true);
			item.second.replacementNoopGeneration = 0;
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
	if (unlinked) {
		DX12HuntClearShaderInfoCache();
		DX12CommandListRuntime::BumpTrackingGeneration();
		DX12_LOG("DX12ShaderRegexUnlink", "hash=%016llx", static_cast<unsigned long long>(hash));
	}
	return unlinked;
}

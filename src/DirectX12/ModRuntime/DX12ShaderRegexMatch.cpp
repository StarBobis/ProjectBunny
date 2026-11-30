#include "DX12ModRuntimeInternal.h"
#include "D3D_Shaders/stdafx.h"
#include "DX12ShaderFixFiles.h"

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
	Pattern pattern;
	std::shared_ptr<const Bunny::ShaderRegexEdits> edits;
};

struct ShaderMatches {
	std::vector<const migoto::ShaderRegexCode *> groups;
	std::shared_ptr<const DX12FixedShader> patch;
};

// Protected by gModLock. The loaded groups own the patterns until the next reload.
std::unordered_map<UINT64, ShaderMatches> shaderMatches;
bool hasPatterns = false;
bool hasPatches = false;

struct ShaderMatchWork {
	const char *stage;
	UINT64 hash;
	std::vector<ShaderRule> rules;
	ShaderMatches result;
};

void CollectShaderLocked(const char *stage, UINT64 hash, const std::string &model, std::vector<ShaderMatchWork> &work)
{
	if (!hash || model.size() < 6 || (model[3] != '4' && model[3] != '5') || shaderMatches.contains(hash))
		return;
	ShaderMatchWork shader{stage, hash};
	for (const auto &[name, group] : gShaderRegexes) {
		if (group.pattern && !group.excludedHashes.contains(hash) && ShaderModelMatchesRegex(group, model))
			shader.rules.push_back({group.pattern, group.edits});
	}
	if (!shader.rules.empty())
		work.push_back(std::move(shader));
}

bool ApplyRule(const ShaderRule &rule, std::string_view original, std::optional<std::string> &edited,
	bool &patched, const ShaderMatchWork &shader)
{
	const std::string_view current = edited ? std::string_view(*edited) : original;
	const auto *edit = rule.edits.get();
	unsigned count = 0;
	if (edit && !edit->temps.empty() && !migoto::ReadShaderRegexTempCount(current, count, LogAssembly))
		return false;
	const bool replace = edit && edit->replacement.has_value();
	if (!replace && migoto::MatchShaderRegex(rule.pattern.get(), current) < 0)
		return false;
	if (!edit || !edit->ChangesBytecode())
		return true;
	if (!edited)
		edited.emplace(original);
	if (replace) {
		const int rc = migoto::ReplaceShaderRegexWithTemps(rule.pattern.get(), *edited, *edit->replacement,
			edit->temps, count, LogAssembly);
		if (rc <= 0) {
			if (rc < 0)
				DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,substitute=%d", shader.stage, shader.hash, rc);
			return false;
		}
	}
	patched |= migoto::FinishShaderRegexGroup(*edited, count, edit->temps.size(), edit->declarations, replace, LogAssembly);
	return true;
}

void MatchInstructions(ShaderMatchWork &shader)
{
	auto bytes = DX12CopyOriginalShaderBytecode(shader.stage, shader.hash);
	std::vector<byte_t> assembly;
	{
		// The shared disassembler records unrecognised encodings in its process-wide lookup table.
		const std::lock_guard lock(gDX12ShaderAssemblyLock);
		try {
			const auto hr = disassembler(&bytes, &assembly, nullptr, 0, true);
			if (FAILED(hr) || assembly.empty()) {
				DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,disassembly=0x%08lx", shader.stage, shader.hash, hr);
				return;
			}
		} catch ([[maybe_unused]] const std::exception &error) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,disassembly=%s", shader.stage, shader.hash, error.what());
			return;
		}
	}
	const std::string_view original(reinterpret_cast<const char *>(assembly.data()), assembly.size());
	std::optional<std::string> edited;
	bool patched = false;
	for (const auto &rule : shader.rules) {
		if (ApplyRule(rule, original, edited, patched, shader))
			shader.result.groups.push_back(rule.pattern.get());
	}

	if (!patched || *edited == original)
		return;
	std::vector<char> source(edited->begin(), edited->end());
	std::vector<byte_t> bytecode;
	std::vector<AssemblerParseError> errors;
	try {
		const std::lock_guard lock(gDX12ShaderAssemblyLock);
		const auto hr = AssembleFluganWithSignatureParsing(&source, &bytecode, &errors);
		if (FAILED(hr) || bytecode.empty()) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assemble=0x%08lx", shader.stage, shader.hash, hr);
			return;
		}
	} catch ([[maybe_unused]] const std::exception &error) {
		DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assemble=%s", shader.stage, shader.hash, error.what());
		return;
	}
	for ([[maybe_unused]] const auto &error : errors)
		DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assembler warning=%s", shader.stage, shader.hash, error.what());
	if (bytecode != bytes)
		shader.result.patch = std::make_shared<DX12FixedShader>(shader.hash, std::move(bytecode), true);
}
}

bool DX12ResetShaderRegexMatchesLocked()
{
	shaderMatches.clear();
	hasPatterns = std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return bool(entry.second.pattern); });
	hasPatches = std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return entry.second.edits && entry.second.edits->ChangesBytecode(); });
	return hasPatches;
}

std::shared_ptr<const DX12FixedShader> DX12ShaderRegexPatchLocked(UINT64 hash)
{
	const auto found = shaderMatches.find(hash);
	return found == shaderMatches.end() ? nullptr : found->second.patch;
}

bool DX12ShaderRegexMatchedLocked(uint64_t hash, const migoto::ShaderRegexCode *pattern)
{
	const auto found = shaderMatches.find(hash);
	return found != shaderMatches.end() &&
		std::find(found->second.groups.begin(), found->second.groups.end(), pattern) != found->second.groups.end();
}

// Returns holding gModLock exclusively, with the shader matches ready for the
// same configuration that the caller will use to build its PSO plan.
void DX12AcquireShaderOverrideMatchLock(ID3D12PipelineState *pipelineState, bool needFilterValues)
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	while (hasPatches || (hasPatterns && (needFilterValues || DX12ModHasActiveShaderOverrides()))) {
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
			MatchInstructions(shader);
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
		if (!hasPatches || prepared == gReloadGeneration)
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

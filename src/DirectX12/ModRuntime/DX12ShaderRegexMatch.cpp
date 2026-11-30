#include "DX12ModRuntimeInternal.h"
#include "D3D_Shaders/stdafx.h"
#include <mutex>

namespace {
using Pattern = std::shared_ptr<const migoto::ShaderRegexCode>;
using Matches = std::vector<const migoto::ShaderRegexCode *>;

// Protected by gModLock. The loaded groups own the patterns until the next reload.
std::unordered_map<UINT64, Matches> shaderMatches;
bool hasPatterns = false;

struct ShaderMatchWork {
	const char *stage;
	UINT64 hash;
	std::vector<Pattern> patterns;
	Matches matched;
};

void CollectShaderLocked(const char *stage, UINT64 hash, const std::string &model, std::vector<ShaderMatchWork> &work)
{
	if (!hash || model.size() < 6 || (model[3] != '4' && model[3] != '5') || shaderMatches.contains(hash))
		return;
	ShaderMatchWork shader{stage, hash};
	for (const auto &[name, group] : gShaderRegexes) {
		if (group.pattern && !group.excludedHashes.contains(hash) && ShaderModelMatchesRegex(group, model))
			shader.patterns.push_back(group.pattern);
	}
	if (!shader.patterns.empty())
		work.push_back(std::move(shader));
}

void MatchInstructions(ShaderMatchWork &shader)
{
	auto bytes = DX12CopyOriginalShaderBytecode(shader.stage, shader.hash);
	std::vector<byte_t> assembly;
	{
		// The shared disassembler records unrecognised encodings in its process-wide lookup table.
		static std::mutex disassemblyLock;
		const std::lock_guard lock(disassemblyLock);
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
	std::string_view text(reinterpret_cast<const char *>(assembly.data()), assembly.size());
	for (const auto &pattern : shader.patterns) {
		if (migoto::MatchShaderRegex(pattern.get(), text) >= 0)
			shader.matched.push_back(pattern.get());
	}
}
}

void DX12ResetShaderRegexMatchesLocked()
{
	shaderMatches.clear();
	hasPatterns = std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return bool(entry.second.pattern); });
}

bool DX12ShaderRegexMatchedLocked(uint64_t hash, const migoto::ShaderRegexCode *pattern)
{
	const auto found = shaderMatches.find(hash);
	return found != shaderMatches.end() &&
		std::find(found->second.begin(), found->second.end(), pattern) != found->second.end();
}

// Returns holding gModLock exclusively, with the shader matches ready for the
// same configuration that the caller will use to build its PSO plan.
void DX12AcquireShaderOverrideMatchLock(ID3D12PipelineState *pipelineState, bool dispatch)
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	while (hasPatterns && DX12ModHasActiveShaderOverrides()) {
		DX12PsoShaderInfo info;
		if (!DX12GetPipelineStateShaderInfo(pipelineState, &info))
			return;
		std::vector<ShaderMatchWork> work;
		if (dispatch)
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
				shaderMatches.try_emplace(shader.hash, std::move(shader.matched));
		}
	}
}

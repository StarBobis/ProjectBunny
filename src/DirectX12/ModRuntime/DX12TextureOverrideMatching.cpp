// DX12TextureOverrideMatching.cpp: texture override matching: IA/descriptor candidate lookup and resolved bindings.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"
#include "../Core/Models/DX12ShaderStageAccess.h"
#include <bit>
#include <new>


void DX12IndependentIndexedBucket::BuildSelector() noexcept
{
	lookup = Lookup::Scan;
	positions.reset();
	if (candidates.empty() || candidates.size() > UINT32_MAX)
		return;

	firstInstance = UINT32_MAX;
	uint32_t lastInstance = 0;
	bool ordered = true;
	for (size_t i = 0; i < candidates.size(); ++i) {
		const auto &cfg = *candidates[i].config;
		// Indexed draws pass vertexCount=0 to TextureOverrideMatchesDrawContext.
		if (cfg.hasMatchVb1Hash || cfg.hasMatchPreSkinOutput || cfg.matchNamespacePreSkinIndex >= 0 ||
			TextureOverrideDependsOnActivePreSkin(cfg) ||
			(cfg.hasMatchVertexCount && (!cfg.matchVertexCount.IsExactConstant() || cfg.matchVertexCount.value)) ||
			(cfg.hasMatchInstanceCount && !cfg.matchInstanceCount.IsExactConstant()) ||
			(cfg.hasMatchFirstVertex && !cfg.matchFirstVertex.IsExactConstant()))
			return;
		if (!cfg.hasMatchFirstInstance) {
			if (candidates.size() == 1)
				lookup = Lookup::Single;
			return;
		}
		if (!cfg.matchFirstInstance.IsExactConstant())
			return;
		const uint32_t value = cfg.matchFirstInstance.value;
		ordered &= i == 0 || value > lastInstance;
		firstInstance = (std::min)(firstInstance, value);
		lastInstance = (std::max)(lastInstance, value);
	}

	// Never allocate by an untrusted instance number. A permutation of a
	// dense range needs at most one index per rule, in-order ranges need none.
	if (lastInstance - firstInstance != candidates.size() - 1)
		return;
	if (!ordered) {
		auto order = std::unique_ptr<uint32_t[]>(new (std::nothrow) uint32_t[candidates.size()]{});
		if (!order)
			return;
		for (uint32_t i = 0; i < candidates.size(); ++i) {
			auto &position = order[candidates[i].config->matchFirstInstance.value - firstInstance];
			if (position)
				return;
			position = i + 1;
		}
		positions = std::move(order);
	}
	lookup = Lookup::Dense;
}


bool NumericMatchSatisfied(const Bunny::NumericMatch &match, uint32_t actual)
{
	if (!match.enabled)
		return true;
	const uint64_t resolution = match.isConstant ? 0ull : DX12GetTextureMatchResolution();
	return match.Matches(actual, resolution);
}


bool TextureOverrideMatchesDrawContext(
	const Bunny::TextureOverrideConfig &config,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance)
{
	if (config.hasMatchVertexCount && !NumericMatchSatisfied(config.matchVertexCount, vertexCount))
		return false;
	if (config.hasMatchIndexCount && !NumericMatchSatisfied(config.matchIndexCount, indexCount))
		return false;
	if (config.hasMatchInstanceCount && !NumericMatchSatisfied(config.matchInstanceCount, instanceCount))
		return false;
	if (config.hasMatchFirstVertex && !NumericMatchSatisfied(config.matchFirstVertex, firstVertex))
		return false;
	if (config.hasMatchFirstIndex && !NumericMatchSatisfied(config.matchFirstIndex, firstIndex))
		return false;
	if (config.hasMatchFirstInstance && !NumericMatchSatisfied(config.matchFirstInstance, firstInstance))
		return false;
	return true;
}


DX12TextureOverrideDrawKeyUsage BuildTriggeredDrawKeyUsage(
	const std::vector<DX12TriggeredTextureOverride> *candidateTriggers)
{
	DX12TextureOverrideDrawKeyUsage usage;
	if (!candidateTriggers)
		return usage;
	for (const DX12TriggeredTextureOverride &triggered : *candidateTriggers) {
		if (!triggered.config)
			continue;
		usage.MergeConfig(*triggered.config);
	}
	return usage;
}


void AppendDescriptorTriggeredPrefilterSectionIds(
	const std::vector<DX12TriggeredTextureOverride> &source,
	std::vector<uint32_t> *sectionIds)
{
	if (!sectionIds)
		return;
	for (const DX12TriggeredTextureOverride &triggered : source) {
		if (!triggered.config || !triggered.sectionId)
			continue;
		sectionIds->push_back(triggered.sectionId);
	}
}


void CollectDescriptorTriggeredPrefilterSectionIds(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t vertexCount,
	uint32_t indexCount,
	std::vector<uint32_t> *sectionIds)
{
	if (!sectionIds)
		return;
	const auto indexed = (indexCount && !snapshot.textureOverridesByIndexCount.empty())
		? snapshot.textureOverridesByIndexCount.find(indexCount)
		: snapshot.textureOverridesByIndexCount.end();
	const auto vertex = (vertexCount && !snapshot.textureOverridesByVertexCount.empty())
		? snapshot.textureOverridesByVertexCount.find(vertexCount)
		: snapshot.textureOverridesByVertexCount.end();
	if (indexed == snapshot.textureOverridesByIndexCount.end() &&
		vertex == snapshot.textureOverridesByVertexCount.end()) {
		*sectionIds = snapshot.baseDescriptorPrefilterSectionIds;
		return;
	}
	*sectionIds = snapshot.baseDescriptorPrefilterSectionIds;
	if (indexed != snapshot.textureOverridesByIndexCount.end())
		AppendDescriptorTriggeredPrefilterSectionIds(indexed->second, sectionIds);
	if (vertex != snapshot.textureOverridesByVertexCount.end())
		AppendDescriptorTriggeredPrefilterSectionIds(vertex->second, sectionIds);
	std::sort(sectionIds->begin(), sectionIds->end());
	sectionIds->erase(std::unique(sectionIds->begin(), sectionIds->end()), sectionIds->end());
}


bool TextureOverrideHasDrawKind(
	const Bunny::TextureOverrideConfig &config, Bunny::CommandListActionKind kind)
{
	for (const Bunny::CommandListAction &action : config.actions)
	{
		if (action.kind == kind)
			return true;
	}
	return false;
}


bool TextureOverrideHasDrawContextMatch(const Bunny::TextureOverrideConfig &config)
{
	return config.hasMatchVertexCount || config.hasMatchIndexCount ||
		   config.hasMatchInstanceCount || config.hasMatchFirstVertex ||
		   config.hasMatchFirstIndex || config.hasMatchFirstInstance;
}


void SetCompiledVertexResourceBinding(
	std::vector<DX12CompiledVertexResourceBinding> *bindings,
	uint32_t slot,
	const std::wstring &resource)
{
	if (!bindings)
		return;
	for (DX12CompiledVertexResourceBinding &binding : *bindings)
	{
		if (binding.slot != slot)
			continue;
		binding.resource = resource;
		return;
	}
	bindings->push_back({slot, resource});
	std::sort(bindings->begin(), bindings->end(),
			  [](const DX12CompiledVertexResourceBinding &lhs,
				 const DX12CompiledVertexResourceBinding &rhs)
			  {
				  return lhs.slot < rhs.slot;
			  });
}


std::vector<DX12CompiledVertexResourceBinding> CompileVertexResourceBindings(
	const std::map<uint32_t, std::wstring> &vertexResources)
{
	std::vector<DX12CompiledVertexResourceBinding> bindings;
	bindings.reserve(vertexResources.size());
	for (const auto &item : vertexResources)
		bindings.push_back({item.first, item.second});
	return bindings;
}


bool TextureOverrideMatchesIaBinding(
	const Bunny::TextureOverrideConfig &config, bool indexBuffer, uint32_t vertexSlot)
{
	if (config.dimensions || config.matchIndexedDraw)
		return false;
	if (config.hash == 0 && TextureOverrideHasDrawContextMatch(config) &&
		config.indexBufferResource.empty() && config.vertexBufferResources.empty())
	{
		if (indexBuffer)
			return !TextureOverrideHasDrawKind(config, Bunny::CommandListActionKind::Draw);
		return TextureOverrideHasDrawKind(config, Bunny::CommandListActionKind::Draw);
	}

	// Skip-only sections can match either IA resource without a replacement.
	// A conditional skip still needs to reach the draw-time command VM.
	if (config.handlingSkip || TextureOverrideHasDrawKind(config, Bunny::CommandListActionKind::HandlingSkip))
		return true;

	// Hash-matched overrides without static IA bindings (e.g., setting globals,
	// textures, checktextureoverride, filter_index, explicit ib/vb=null, or
	// `this = ...` replacing the checked IA slot) still match IB/VB targets
	// just like DX11's unified hash map.
	if (config.hash != 0 && config.indexBufferResource.empty() && config.vertexBufferResources.empty() &&
		!config.hasCsHash && config.preSkinMatchCsSrvHashes.empty() &&
		(!config.drawReplaceThisResource.empty() || config.hasConditionalThisReplacement ||
		 !config.actions.empty() || !config.commandLists.pre.empty() ||
		 !config.commandLists.main.empty() || !config.commandLists.post.empty() ||
		 config.filterIndex != migoto::UnsetShaderFilterIndex || config.explicitNullBindings)) {
		return true;
	}

	if (indexBuffer)
	{
		// A guarded direct batch can set its IA resources inside a linked
		// command list. The explicit index selector identifies the IB before
		// the VM evaluates the shader condition or queues any draws.
		if ((config.hasMatchIndexCount || config.hasMatchFirstIndex) &&
			std::any_of(config.actions.begin(), config.actions.end(), [](const auto &action) {
				return action.preferDirectDrawBatch;
			}))
			return true;
		if (config.indexBufferResource.empty() &&
			!TextureOverrideHasDrawKind(config, Bunny::CommandListActionKind::DrawIndexed))
			return false;
		return true;
	}

	if (config.vertexBufferResources.empty())
		return false;
	if (config.vertexBufferResources.find(vertexSlot) == config.vertexBufferResources.end())
		return false;
	return true;
}


UINT64 MakeIaVertexIndexKey(uint32_t hash, uint32_t vertexSlot)
{
	return (static_cast<UINT64>(hash) << 32) | vertexSlot;
}


bool NumericMatchIsExactValue(const Bunny::NumericMatch &match)
{
	return match.IsExactConstant();
}


void BuildDx12IaTextureOverrideIndex(
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, uint32_t> &textureOverrideSectionIds,
	const std::unordered_map<std::wstring, bool> &textureOverridePreEffect,
	const std::unordered_map<std::wstring, bool> &textureOverridePostEffect,
	std::vector<DX12IaTextureOverrideCandidate> *iaTextureOverrides,
	std::unordered_map<uint32_t, std::vector<size_t>> *indexTextureOverrideIndex,
	std::unordered_map<UINT64, std::vector<size_t>> *vertexTextureOverrideIndex,
	std::unordered_map<uint32_t, std::vector<size_t>> *anyVertexTextureOverrideIndex,
	std::unordered_map<UINT64, std::vector<size_t>> *mergedVertexTextureOverrideIndex,
	std::vector<size_t> *indexTextureOverridePrefilterIndex,
	std::unordered_map<uint32_t, std::vector<size_t>> *indexTextureOverridePrefilterByIndexCount,
	std::unordered_map<uint32_t, std::vector<size_t>> *vertexTextureOverridePrefilterIndex,
	std::vector<size_t> *anyVertexTextureOverridePrefilterIndex,
	std::unordered_map<uint32_t, std::vector<size_t>> *anyVertexTextureOverridePrefilterByVertexCount,
	std::unordered_map<uint32_t, std::vector<size_t>> *mergedVertexTextureOverridePrefilterIndex,
	std::unordered_map<UINT64, std::vector<size_t>> *vertexTextureOverridePrefilterByVertexCount,
	std::unordered_map<UINT64, std::vector<size_t>> *mergedVertexTextureOverridePrefilterByVertexCount)
{
	if (!iaTextureOverrides || !indexTextureOverrideIndex ||
		!vertexTextureOverrideIndex || !anyVertexTextureOverrideIndex ||
		!mergedVertexTextureOverrideIndex ||
		!indexTextureOverridePrefilterIndex ||
		!indexTextureOverridePrefilterByIndexCount ||
		!vertexTextureOverridePrefilterIndex ||
		!anyVertexTextureOverridePrefilterIndex ||
		!anyVertexTextureOverridePrefilterByVertexCount ||
		!mergedVertexTextureOverridePrefilterIndex ||
		!vertexTextureOverridePrefilterByVertexCount ||
		!mergedVertexTextureOverridePrefilterByVertexCount)
		return;

	iaTextureOverrides->clear();
	indexTextureOverrideIndex->clear();
	vertexTextureOverrideIndex->clear();
	anyVertexTextureOverrideIndex->clear();
	mergedVertexTextureOverrideIndex->clear();
	indexTextureOverridePrefilterIndex->clear();
	indexTextureOverridePrefilterByIndexCount->clear();
	vertexTextureOverridePrefilterIndex->clear();
	anyVertexTextureOverridePrefilterIndex->clear();
	anyVertexTextureOverridePrefilterByVertexCount->clear();
	mergedVertexTextureOverridePrefilterIndex->clear();
	vertexTextureOverridePrefilterByVertexCount->clear();
	mergedVertexTextureOverridePrefilterByVertexCount->clear();
	UINT64 order = 0;
	for (const auto &bucket : textureOverrides)
	{
		for (const Bunny::TextureOverrideConfig &config : bucket.second)
		{
			DX12IaTextureOverrideCandidate candidate;
			candidate.config = &config;
			candidate.order = order++;
			auto sectionId = textureOverrideSectionIds.find(config.section);
			candidate.sectionId =
				sectionId != textureOverrideSectionIds.end() ? sectionId->second : 0;
			candidate.preRuntimeEffect =
				LookupRuntimeEffect(textureOverridePreEffect, config.section);
			candidate.postRuntimeEffect =
				LookupRuntimeEffect(textureOverridePostEffect, config.section);
			const size_t index = iaTextureOverrides->size();
			iaTextureOverrides->push_back(std::move(candidate));

			if (TextureOverrideMatchesIaBinding(config, true, 0)) {
				(*indexTextureOverrideIndex)[config.hash].push_back(index);
				if (config.hasMatchIndexCount &&
				    NumericMatchIsExactValue(config.matchIndexCount)) {
					(*indexTextureOverridePrefilterByIndexCount)[
						config.matchIndexCount.value].push_back(index);
				} else {
					indexTextureOverridePrefilterIndex->push_back(index);
				}
			}

			bool indexedSpecificVertexSlot = false;
			for (const auto &slotResource : config.vertexBufferResources)
			{
				if (!TextureOverrideMatchesIaBinding(config, false, slotResource.first))
					continue;
				(*vertexTextureOverrideIndex)[MakeIaVertexIndexKey(config.hash, slotResource.first)].push_back(index);
				if (config.hasMatchVertexCount &&
				    NumericMatchIsExactValue(config.matchVertexCount)) {
					(*vertexTextureOverridePrefilterByVertexCount)[
						MakeIaVertexIndexKey(
							config.matchVertexCount.value,
							slotResource.first)].push_back(index);
				} else {
					(*vertexTextureOverridePrefilterIndex)[slotResource.first].push_back(index);
				}
				indexedSpecificVertexSlot = true;
			}
			if (!indexedSpecificVertexSlot &&
				TextureOverrideMatchesIaBinding(config, false, 0))
			{
				(*anyVertexTextureOverrideIndex)[config.hash].push_back(index);
				if (config.hasMatchVertexCount &&
				    NumericMatchIsExactValue(config.matchVertexCount)) {
					(*anyVertexTextureOverridePrefilterByVertexCount)[
						config.matchVertexCount.value].push_back(index);
				} else {
					anyVertexTextureOverridePrefilterIndex->push_back(index);
				}
			}
		}
	}

	auto sortCandidates = [iaTextureOverrides](std::vector<size_t> *indexes)
	{
		if (!indexes)
			return;
		std::sort(indexes->begin(), indexes->end(),
				  [iaTextureOverrides](size_t lhs, size_t rhs)
				  {
					  const DX12IaTextureOverrideCandidate &left = (*iaTextureOverrides)[lhs];
					  const DX12IaTextureOverrideCandidate &right = (*iaTextureOverrides)[rhs];
					  if (!left.config || !right.config)
						  return left.config != nullptr;
					  if (left.config->matchPriority != right.config->matchPriority)
						  return left.config->matchPriority < right.config->matchPriority;
					  if (left.config->section != right.config->section)
						  return left.config->section < right.config->section;
					  return left.order < right.order;
				  });
	};

	for (auto &bucket : *indexTextureOverrideIndex)
		sortCandidates(&bucket.second);
	for (auto &bucket : *vertexTextureOverrideIndex)
		sortCandidates(&bucket.second);
	for (auto &bucket : *anyVertexTextureOverrideIndex)
		sortCandidates(&bucket.second);
	sortCandidates(indexTextureOverridePrefilterIndex);
	for (auto &bucket : *indexTextureOverridePrefilterByIndexCount)
		sortCandidates(&bucket.second);
	for (auto &bucket : *vertexTextureOverridePrefilterIndex)
		sortCandidates(&bucket.second);
	sortCandidates(anyVertexTextureOverridePrefilterIndex);
	for (auto &bucket : *anyVertexTextureOverridePrefilterByVertexCount)
		sortCandidates(&bucket.second);
	for (auto &bucket : *vertexTextureOverridePrefilterByVertexCount)
		sortCandidates(&bucket.second);

	for (const auto &bucket : *vertexTextureOverrideIndex)
	{
		std::vector<size_t> merged = bucket.second;
		const uint32_t hash = static_cast<uint32_t>(bucket.first >> 32);
		auto anySlot = anyVertexTextureOverrideIndex->find(hash);
		if (anySlot != anyVertexTextureOverrideIndex->end())
			merged.insert(merged.end(), anySlot->second.begin(), anySlot->second.end());
		sortCandidates(&merged);
		(*mergedVertexTextureOverrideIndex)[bucket.first] = std::move(merged);
	}

	for (const auto &bucket : *vertexTextureOverridePrefilterIndex)
	{
		std::vector<size_t> merged = bucket.second;
		if (!anyVertexTextureOverridePrefilterIndex->empty()) {
			merged.insert(
				merged.end(),
				anyVertexTextureOverridePrefilterIndex->begin(),
				anyVertexTextureOverridePrefilterIndex->end());
		}
		sortCandidates(&merged);
		(*mergedVertexTextureOverridePrefilterIndex)[bucket.first] =
			std::move(merged);
	}
	for (const auto &bucket : *vertexTextureOverridePrefilterByVertexCount)
	{
		std::vector<size_t> merged = bucket.second;
		const uint32_t vertexCount = static_cast<uint32_t>(bucket.first >> 32);
		auto anySlot = anyVertexTextureOverridePrefilterByVertexCount->find(vertexCount);
		if (anySlot != anyVertexTextureOverridePrefilterByVertexCount->end()) {
			merged.insert(
				merged.end(),
				anySlot->second.begin(),
				anySlot->second.end());
		}
		sortCandidates(&merged);
		(*mergedVertexTextureOverridePrefilterByVertexCount)[bucket.first] =
			std::move(merged);
	}
}


const std::vector<size_t> *FindIaTextureOverridePrefilterCandidatesLocked(
	bool indexBuffer, uint32_t vertexSlot, uint32_t vertexCount, uint32_t indexCount,
	std::vector<size_t> *scratch)
{
	if (scratch)
		scratch->clear();

	if (indexBuffer) {
		auto indexedByCount =
			gIaIndexTextureOverridePrefilterByIndexCount.find(indexCount);
		if (indexedByCount != gIaIndexTextureOverridePrefilterByIndexCount.end()) {
			// The exact-count bucket and the generic list (candidates without
			// an exact match_index_count) are mutually exclusive in the build,
			// but generic overrides match every draw count. Returning only the
			// exact-count bucket starves generic overrides whenever a draw
			// happens to use a configured exact count, which shows up as
			// intermittent missing matches (flicker). The buckets are disjoint
			// by construction, so no dedup is required.
			if (!scratch)
				return &indexedByCount->second;
			*scratch = indexedByCount->second;
			if (!gIaIndexTextureOverridePrefilterIndex.empty())
				scratch->insert(scratch->end(),
					gIaIndexTextureOverridePrefilterIndex.begin(),
					gIaIndexTextureOverridePrefilterIndex.end());
			return scratch;
		}
		return &gIaIndexTextureOverridePrefilterIndex;
	}

	auto mergedByCount = gIaMergedVertexTextureOverridePrefilterByVertexCount.find(
		MakeIaVertexIndexKey(vertexCount, vertexSlot));
	if (mergedByCount != gIaMergedVertexTextureOverridePrefilterByVertexCount.end()) {
		// Same rationale as the index side: also consider the generic merged
		// candidates for this slot, which match any vertex count.
		if (!scratch)
			return &mergedByCount->second;
		*scratch = mergedByCount->second;
		auto mergedGeneric =
			gIaMergedVertexTextureOverridePrefilterIndex.find(vertexSlot);
		if (mergedGeneric != gIaMergedVertexTextureOverridePrefilterIndex.end())
			scratch->insert(scratch->end(),
				mergedGeneric->second.begin(),
				mergedGeneric->second.end());
		return scratch;
	}

	auto anySlotByCount =
		gIaAnyVertexTextureOverridePrefilterByVertexCount.find(vertexCount);
	if (anySlotByCount != gIaAnyVertexTextureOverridePrefilterByVertexCount.end()) {
		// Merge in the generic any-slot candidates, which match any count.
		if (!scratch)
			return &anySlotByCount->second;
		*scratch = anySlotByCount->second;
		if (!gIaAnyVertexTextureOverridePrefilterIndex.empty())
			scratch->insert(scratch->end(),
				gIaAnyVertexTextureOverridePrefilterIndex.begin(),
				gIaAnyVertexTextureOverridePrefilterIndex.end());
		return scratch;
	}

	auto merged = gIaMergedVertexTextureOverridePrefilterIndex.find(vertexSlot);
	if (merged != gIaMergedVertexTextureOverridePrefilterIndex.end())
		return &merged->second;

	if (!gIaAnyVertexTextureOverridePrefilterIndex.empty())
		return &gIaAnyVertexTextureOverridePrefilterIndex;

	auto specific = gIaVertexTextureOverridePrefilterIndex.find(vertexSlot);
	return specific != gIaVertexTextureOverridePrefilterIndex.end() ?
		&specific->second : nullptr;
}


void CollectIaTriggeredTextureOverrideCandidates(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t hash,
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount,
	std::vector<DX12TriggeredTextureOverride> *candidateTriggers)
{
	if (!candidateTriggers)
		return;
	candidateTriggers->clear();

	std::vector<size_t> prefilterScratch;
	const std::vector<size_t> *candidateIndexes =
		FindIaTextureOverridePrefilterCandidatesLocked(
			indexBuffer,
			vertexSlot,
			vertexCount,
			indexCount,
			&prefilterScratch);
	if (!candidateIndexes || candidateIndexes->empty())
		return;

	candidateTriggers->reserve(candidateIndexes->size());
	for (size_t index : *candidateIndexes) {
		if (index >= gIaTextureOverrides.size())
			continue;
		const DX12IaTextureOverrideCandidate &candidate = gIaTextureOverrides[index];
		const Bunny::TextureOverrideConfig *config = candidate.config;
		if (!config || config->hash != hash)
			continue;
		if (!TextureOverrideMatchesIaBinding(*config, indexBuffer, vertexSlot))
			continue;
		auto configIt = snapshot.textureOverridesBySectionId.find(candidate.sectionId);
		if (configIt == snapshot.textureOverridesBySectionId.end() || !configIt->second)
			continue;
		DX12TriggeredTextureOverride triggered;
		triggered.config = configIt->second.get();
		triggered.sectionId = candidate.sectionId;
		triggered.preRuntimeEffect = candidate.preRuntimeEffect;
		triggered.postRuntimeEffect = candidate.postRuntimeEffect;
		triggered.indexBuffer = indexBuffer;
		triggered.vertexSlot = vertexSlot;
		triggered.executeCommands = true;
		triggered.executeDrawActions = true;
		candidateTriggers->push_back(std::move(triggered));
	}
}



bool FindIaTextureOverridesCached(
	const Bunny::CommandListTarget &target, uint32_t hash,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	bool indexBuffer, uint32_t vertexSlot,
	std::vector<const Bunny::TextureOverrideConfig*> *configs)
{
	if (configs)
		configs->clear();

	const DX12CommandExecutionRuntimeSnapshot *snapshot =
		LoadTextureOverrideRuntimeSnapshot();
	if (!snapshot)
		return false;

	static thread_local UINT64 tlsIaTriggeredCacheGeneration = 0;
	static thread_local UINT64 tlsIaTriggeredCacheResolution = 0;
	static thread_local std::unordered_map<
		DX12TextureOverrideLookupCacheKey,
		std::vector<DX12TriggeredTextureOverride>,
		DX12TextureOverrideLookupCacheKeyHash> tlsIaTriggeredCache;

	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	const UINT64 currentResolution = DX12GetTextureMatchResolution();
	if (tlsIaTriggeredCacheGeneration != reloadGeneration ||
		tlsIaTriggeredCacheResolution != currentResolution) {
		tlsIaTriggeredCache.clear();
		tlsIaTriggeredCacheGeneration = reloadGeneration;
		tlsIaTriggeredCacheResolution = currentResolution;
	}

	std::vector<DX12TriggeredTextureOverride> collectedCandidateTriggers;
	CollectIaTriggeredTextureOverrideCandidates(
		*snapshot,
		hash,
		indexBuffer,
		vertexSlot,
		vertexCount,
		indexCount,
		&collectedCandidateTriggers);
	const std::vector<DX12TriggeredTextureOverride> *candidateTriggers =
		&collectedCandidateTriggers;
	UINT64 preSkinGeneration = 0;
	const std::unordered_set<std::wstring> &activePreSkinSections =
		(candidateTriggers &&
		 IaTriggeredCandidatesDependOnActivePreSkin(*candidateTriggers)) ?
			GetActivePreSkinSectionsSnapshot(&preSkinGeneration) :
			EmptyActivePreSkinSections();
	const DX12TextureOverrideDrawKeyUsage keyUsage =
		BuildTriggeredDrawKeyUsage(candidateTriggers);
	const DX12TextureOverrideLookupCacheKey key =
		MakeIaTextureOverrideLookupCacheKey(
			target, hash, vertexCount, indexCount, instanceCount,
			firstVertex, firstIndex, firstInstance, preSkinGeneration,
			keyUsage);

	auto cached = tlsIaTriggeredCache.find(key);
	if (cached != tlsIaTriggeredCache.end()) {
		if (configs) {
			configs->reserve(cached->second.size());
			for (const DX12TriggeredTextureOverride &triggered : cached->second) {
				if (triggered.config)
					configs->push_back(triggered.config);
			}
		}
		return !cached->second.empty();
	}

	if (!candidateTriggers || candidateTriggers->empty()) {
		tlsIaTriggeredCache.emplace(key, std::vector<DX12TriggeredTextureOverride>());
		return false;
	}

	std::vector<DX12TriggeredTextureOverride> matchedTriggers;
	matchedTriggers.reserve(candidateTriggers->size());
	for (const DX12TriggeredTextureOverride &triggered : *candidateTriggers) {
		const Bunny::TextureOverrideConfig *config = triggered.config;
		if (!config)
			continue;
		if (!TextureOverrideMatchCsSatisfied(*config, activePreSkinSections))
			continue;
		if (!TextureOverrideMatchesDrawContext(
			*config, vertexCount, indexCount, instanceCount,
			firstVertex, firstIndex, firstInstance))
			continue;
		matchedTriggers.push_back(triggered);
		if (configs)
			configs->push_back(config);
	}

	if (tlsIaTriggeredCache.size() >= MaxTextureOverrideLookupCacheEntries)
		tlsIaTriggeredCache.clear();
	tlsIaTriggeredCache.emplace(key, matchedTriggers);
	return !matchedTriggers.empty();
}


DX12IaTargetTextureOverrideCacheKey MakeIaTargetTextureOverrideCacheKey(
	const Bunny::CommandListTarget &target,
	uint32_t primaryHash,
	UINT64 bufferLocation,
	uint32_t bufferSize,
	uint32_t viewParam,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance)
{
	DX12IaTargetTextureOverrideCacheKey key = {};
	key.reloadGeneration = DX12ModGetReloadGenerationFast();
	key.runtimeGeneration = gCommandExecutionRuntimeSnapshotGeneration.load(std::memory_order_acquire);
	key.preSkinGeneration = CurrentPreSkinActiveGeneration();
	// The primary and region IA hashes use resource metadata. Buffer content
	// uploads leave their inputs intact, while a changed GPUVA mapping can alter them.
	key.resolveGeneration = DX12GetIaHashResolveGeneration();
	key.targetKind = static_cast<uint32_t>(target.kind);
	key.slot = target.slot;
	key.primaryHash = primaryHash;
	key.bufferLocation = bufferLocation;
	key.bufferSize = bufferSize;
	key.viewParam = viewParam;
	key.vertexCount = vertexCount;
	key.indexCount = indexCount;
	key.instanceCount = instanceCount;
	key.firstVertex = firstVertex;
	key.firstIndex = firstIndex;
	key.firstInstance = firstInstance;
	return key;
}


static auto &IaTargetTextureOverrideCache(const DX12IaTargetTextureOverrideCacheKey &key)
{
	static thread_local UINT64 tlsReloadGeneration = 0;
	static thread_local UINT64 tlsRuntimeGeneration = 0;
	static thread_local UINT64 tlsResolution = 0;
	static thread_local std::unordered_map<
		DX12IaTargetTextureOverrideCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12IaTargetTextureOverrideCacheKeyHash> tlsCache;

	const UINT64 currentResolution = DX12GetTextureMatchResolution();
	if (tlsReloadGeneration != key.reloadGeneration ||
			tlsRuntimeGeneration != key.runtimeGeneration ||
			tlsResolution != currentResolution) {
		tlsCache.clear();
		tlsReloadGeneration = key.reloadGeneration;
		tlsRuntimeGeneration = key.runtimeGeneration;
		tlsResolution = currentResolution;
	}
	return tlsCache;
}


const std::vector<DX12TextureOverrideMatch> *FindCachedIaTargetTextureOverrides(
	const DX12IaTargetTextureOverrideCacheKey &key)
{
	const auto &cache = IaTargetTextureOverrideCache(key);
	const auto found = cache.find(key);
	if (found == cache.end()) {
		DX12_PROF_COUNT("Rm.IaTargetTextureOverrideCacheMiss");
		return nullptr;
	}
	DX12_PROF_COUNT("Rm.IaTargetTextureOverrideCacheHit");
	return &found->second;
}


void StoreIaTargetTextureOverrideCache(
	const DX12IaTargetTextureOverrideCacheKey &key,
	std::vector<DX12TextureOverrideMatch> matches)
{
	// Matching may resolve a previously unknown view. Publish only under
	// generations that stayed valid for the whole lookup.
	if (key.reloadGeneration != DX12ModGetReloadGenerationFast() ||
			key.runtimeGeneration != gCommandExecutionRuntimeSnapshotGeneration.load(std::memory_order_acquire) ||
			key.preSkinGeneration != CurrentPreSkinActiveGeneration() ||
			key.resolveGeneration != DX12GetIaHashResolveGeneration())
		return;
	auto &cache = IaTargetTextureOverrideCache(key);
	if (cache.size() >= MaxTextureOverrideLookupCacheEntries)
		cache.clear();
	cache.insert_or_assign(key, std::move(matches));
}


const DX12IaBufferHash *FindIaVertexSlot(const DX12IaHashState &iaState, uint32_t slot)
{
	for (const DX12IaBufferHash &buffer : iaState.vertexBuffers) {
		if (buffer.slot == slot)
			return &buffer;
	}
	return nullptr;
}


bool TargetStageIsCompute(Bunny::CommandListShaderStage stage)
{
	return stage == Bunny::CommandListShaderStage::Compute;
}


D3D12_DESCRIPTOR_RANGE_TYPE DescriptorRangeTypeForTarget(
	Bunny::CommandListTargetKind kind)
{
	switch (kind) {
	case Bunny::CommandListTargetKind::ConstantBuffer:
		return D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
	case Bunny::CommandListTargetKind::ShaderResource:
		return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	case Bunny::CommandListTargetKind::UnorderedAccessView:
		return D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	default:
		return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	}
}


const DX12CurrentShaderResourceBinding *DX12FindObservedBinding(ID3D12GraphicsCommandList *list,
	Bunny::CommandListShaderStage stage, UINT slot, D3D12_DESCRIPTOR_RANGE_TYPE type,
	const DX12SimulateContext *state, std::vector<DX12CurrentShaderResourceBinding> &bindings)
{
	const bool compute = stage == Bunny::CommandListShaderStage::Compute;
	const auto [visibility, denied] = DX12ShaderStageAccess(stage);
	const UINT64 epoch = DX12HotPathState::srvPropertyEpoch[compute].load(std::memory_order_relaxed);
	if (!state || !state->srvObservations[compute].HasSignature(epoch))
		return nullptr;
	// A direct draw can observe its tables without observing native view contents.
	if (!compute && !(DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed) & DX12HotPathState::FLAG_GRAPHICS_SRV_PROPERTY))
		return nullptr;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(list, compute,
		type, slot, 0, &bindings, denied, type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV))
		return nullptr;
	for (const auto &binding : bindings) {
		if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
			binding.shaderVisibility != visibility)
			continue;
		if (!state->srvObservations[compute].CanRead(epoch, binding.rootParameterIndex, binding.rootDescriptor) ||
			(compute && (state->unknownIndirectRoots & (UINT64{1} << binding.rootParameterIndex))))
			continue;
		return &binding;
	}
	return nullptr;
}

bool DescriptorBindingMatchesTarget(
	const DX12CurrentShaderResourceBinding &binding,
	const Bunny::CommandListTarget &target)
{
	if (binding.shaderRegister != target.slot || binding.registerSpace != 0)
		return false;
	if (binding.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL)
		return true;
	return target.stage == Bunny::CommandListShaderStage::Compute ||
		binding.shaderVisibility == DX12ShaderStageAccess(target.stage).first;
}


uint32_t HashDescriptorBinding(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Device *cachedDevice,
	const DX12CurrentShaderResourceBinding &binding)
{
	if (binding.hasDescriptor) {
		// Content hash cached at descriptor write time (Create*View). The
		// fallback recompute costs device calls (CheckFeatureSupport /
		// GetCopyableFootprints) per binding per draw for texture views;
		// records without a cached hash (CBVs, untracked resources) still
		// take the fallback, so a missed cache is always safe.
		if (binding.descriptor.huntHash)
			return binding.descriptor.huntHash;
		ID3D12Device *device = AcquireModDeviceFast(commandList, cachedDevice);
		const bool deviceFromCache = (cachedDevice != nullptr);
		if (!device)
			return 0;
		const uint32_t hash =
			DX12TextureHashUtils::DescriptorHuntHash(device, binding);
		if (!deviceFromCache)
			device->Release();
		return hash;
	}
	if (binding.rootDescriptor && binding.gpuVirtualAddress) {
		DX12BufferResourceSummary summary = {};
		const UINT64 probeSize = 1;
		if (DX12ResolveBufferResourceByGpuVa(binding.gpuVirtualAddress, probeSize, &summary)) {
			const UINT64 size = summary.hasResourceDesc ?
				summary.resourceDesc.Width - summary.resourceOffset : summary.viewSize;
			return DX12HashBufferResourceView(
				&summary, binding.gpuVirtualAddress, size ? size : probeSize);
		}
		return DX12HashBufferResourceView(nullptr, binding.gpuVirtualAddress, probeSize);
	}
	return 0;
}


uint32_t HashDescriptorBindingResource(const DX12CurrentShaderResourceBinding &binding)
{
	if (!binding.hasDescriptor || !binding.descriptor.hasResourceDesc)
		return 0;
	const D3D12_RESOURCE_DIMENSION dim = binding.descriptor.resourceDesc.Dimension;
	if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
		dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
		dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
		uint32_t hash = 0;
		if (DX12TryGetTextureHash(binding.descriptor.resource, &hash))
			return hash;
		// Retry at the next top-mip write or explicit transition that proves
		// the layout on the consuming queue. A binding alone cannot prove it.
		DX12MarkTextureHashWanted(binding.descriptor.resource);
	}
	return 0;
}


bool BuildDescriptorTextureOverrideCandidateCacheKey(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	const Bunny::CommandListTarget &target,
	bool compute,
	UINT64 reloadGeneration,
	uint32_t vertexCount,
	uint32_t indexCount,
	DX12DescriptorTextureOverrideCandidateCacheKey *key)
{
	if (!key)
		return false;
	*key = DX12DescriptorTextureOverrideCandidateCacheKey();
	key->reloadGeneration = reloadGeneration;
	key->commandListIdentity =
		runtimeState && runtimeState->commandListIdentity ?
			runtimeState->commandListIdentity :
			commandList;
	key->targetKind = static_cast<uint32_t>(target.kind);
	key->shaderStage = static_cast<uint32_t>(target.stage);
	key->slot = target.slot;
	key->vertexCount = vertexCount;
	key->indexCount = indexCount;
	if (!runtimeState)
		return false;
	key->descriptorQuerySerial = compute ?
		(runtimeState->computeDescriptorQuerySerial ?
			runtimeState->computeDescriptorQuerySerial : 1) :
		(runtimeState->graphicsDescriptorQuerySerial ?
			runtimeState->graphicsDescriptorQuerySerial : 1);
	key->descriptorHeap = runtimeState->cbvSrvUavHeap;
	key->descriptorHeapVersion =
		DX12GetDescriptorHeapVersion(runtimeState->cbvSrvUavHeap);
	key->heapLifetimeSerial = CurrentDescriptorQuerySerial();
	key->textureHashGeneration = DX12GetTextureMatchGeneration();
	return true;
}


static Bunny::TextureMatchViewContext BuildTextureMatchViewContextForDescriptor(
	const DX12DescriptorSummary &descriptor,
	Bunny::CommandListTargetKind targetKind)
{
	using Bind = CustomResourceBindFlags;
	Bunny::TextureMatchViewContext ctx{};
	if (descriptor.kind == DescriptorKind::SRV || targetKind == Bunny::CommandListTargetKind::ShaderResource) {
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::SHADER_RESOURCE);
		if (descriptor.viewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
			descriptor.viewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
			ctx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::TextureCube);
		}
		if (descriptor.viewDimension == D3D12_SRV_DIMENSION_BUFFER) {
			if (descriptor.bufferViewRaw)
				ctx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
			if (descriptor.structureByteStride != 0) {
				ctx.structureByteStride = descriptor.structureByteStride;
				ctx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured);
			}
		}
	} else if (descriptor.kind == DescriptorKind::UAV || targetKind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::UNORDERED_ACCESS);
		if (descriptor.viewDimension == D3D12_UAV_DIMENSION_BUFFER ||
			(descriptor.hasResourceDesc && descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
			if (descriptor.bufferViewRaw)
				ctx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
			if (descriptor.structureByteStride != 0) {
				ctx.structureByteStride = descriptor.structureByteStride;
				ctx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured);
			}
			const UINT64 bytes = descriptor.bufferViewBytes ? descriptor.bufferViewBytes : DescriptorViewSize(descriptor);
			if (bytes > 0) {
				ctx.hasUavByteWidth = true;
				ctx.uavByteWidth = bytes;
			}
		}
	} else if (descriptor.kind == DescriptorKind::CBV || targetKind == Bunny::CommandListTargetKind::ConstantBuffer) {
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::CONSTANT_BUFFER);
	} else if (descriptor.kind == DescriptorKind::RTV || targetKind == Bunny::CommandListTargetKind::RenderTarget) {
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::RENDER_TARGET);
	} else if (descriptor.kind == DescriptorKind::DSV || targetKind == Bunny::CommandListTargetKind::DepthStencil) {
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::DEPTH_STENCIL);
	}
	return ctx;
}

static Bunny::TextureMatchViewContext BuildTextureMatchViewContextForRootBuffer(
	Bunny::CommandListTargetKind targetKind,
	const DX12BufferResourceSummary &rootBuffer)
{
	using Bind = CustomResourceBindFlags;
	Bunny::TextureMatchViewContext ctx{};
	if (targetKind == Bunny::CommandListTargetKind::ConstantBuffer)
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::CONSTANT_BUFFER);
	else if (targetKind == Bunny::CommandListTargetKind::ShaderResource)
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::SHADER_RESOURCE);
	else if (targetKind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		ctx.extraBindFlags |= static_cast<uint32_t>(Bind::UNORDERED_ACCESS);
		if (rootBuffer.hasResourceDesc && rootBuffer.resourceDesc.Width > rootBuffer.resourceOffset) {
			ctx.hasUavByteWidth = true;
			ctx.uavByteWidth = rootBuffer.resourceDesc.Width - rootBuffer.resourceOffset;
		}
	}
	return ctx;
}

template<bool matchDimensions>
static void AppendDescriptorCandidates(
	const std::vector<DX12TriggeredTextureOverride> &triggers,
	uint32_t hash,
	uint32_t resourceHash,
	uint32_t descriptorHash,
	const DX12CurrentShaderResourceBinding &binding,
	bool compute,
	const std::vector<uint32_t> &allowedSectionIds,
	const D3D12_RESOURCE_DESC *resourceDesc, uint64_t resolution,
	UINT heapType, const Bunny::TextureMatchViewContext &viewCtx,
	std::vector<DX12TextureOverrideMatch> *matches)
{
	for (const DX12TriggeredTextureOverride &triggered : triggers) {
		const Bunny::TextureOverrideConfig *config = triggered.config;
		if (!config)
			continue;
		if constexpr (matchDimensions) {
			if (!config->dimensions->Matches(*resourceDesc, resolution, heapType, viewCtx))
				continue;
		} else if (config->hasMatchUavBytes) {
			if (!viewCtx.hasUavByteWidth || !config->MatchesUavBytes(viewCtx.uavByteWidth))
				continue;
		}
		if (triggered.sectionId &&
		    !std::binary_search(
				allowedSectionIds.begin(),
				allowedSectionIds.end(),
				triggered.sectionId))
			continue;
		DX12TextureOverrideMatch match;
		match.config = config;
		match.preRuntimeEffect = triggered.preRuntimeEffect;
		match.postRuntimeEffect = triggered.postRuntimeEffect;
		match.matchedHash = hash;
		match.resourceHash = resourceHash;
		match.descriptorHash = descriptorHash;
		match.hasThisSrvTarget = binding.hasDescriptor && binding.descriptor.kind == DescriptorKind::SRV &&
			!binding.rootDescriptor;
		match.compute = compute;
		match.thisSrvBinding = binding;
		matches->push_back(match);
	}
}


static UINT ResourceHeapType(ID3D12Resource *resource)
{
	D3D12_HEAP_PROPERTIES heap{};
	return resource && SUCCEEDED(resource->GetHeapProperties(&heap, nullptr)) ? heap.Type : 0;
}

static UINT TrackedResourceHeapType(ID3D12Resource *resource, UINT64 generation)
{
	// Placed resources omit heap type from historical hashes. Pin the recorded
	// creation generation while inspecting the allocation for a fuzzy rule.
	Microsoft::WRL::ComPtr<ID3D12Resource> live;
	live.Attach(DX12AcquireTrackedViewResource(resource, generation));
	return ResourceHeapType(live.Get());
}

static void AppendBindingTextureOverrideCandidates(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	const DX12CurrentShaderResourceBinding &binding,
	Bunny::CommandListTargetKind targetKind,
	uint32_t resourceHash, uint32_t descriptorHash, bool compute,
	const std::vector<uint32_t> &allowedSectionIds,
	std::vector<DX12TextureOverrideMatch> *matches)
{
	bool rootBufferResolved = false;
	bool hasRootBuffer = false;
	DX12BufferResourceSummary rootBuffer{};
	const auto ensureRootBuffer = [&]() -> bool {
		if (!rootBufferResolved) {
			rootBufferResolved = true;
			hasRootBuffer = binding.rootDescriptor && binding.gpuVirtualAddress &&
				DX12ResolveTrackedBufferResourceByGpuVa(binding.gpuVirtualAddress, 1, &rootBuffer) &&
				rootBuffer.hasResourceDesc && rootBuffer.resourceOffset < rootBuffer.resourceDesc.Width;
		}
		return hasRootBuffer;
	};
	Bunny::TextureMatchViewContext descriptorViewCtx =
		binding.hasDescriptor ? BuildTextureMatchViewContextForDescriptor(binding.descriptor, targetKind) : Bunny::TextureMatchViewContext{};
	if (binding.rootDescriptor && targetKind == Bunny::CommandListTargetKind::UnorderedAccessView && ensureRootBuffer())
		descriptorViewCtx = BuildTextureMatchViewContextForRootBuffer(targetKind, rootBuffer);
	const auto appendHash = [&](uint32_t hash) {
		if (!hash)
			return;
		const auto bucket = snapshot.textureOverridesByHash.find(hash);
		if (bucket != snapshot.textureOverridesByHash.end())
			AppendDescriptorCandidates<false>(bucket->second, hash, resourceHash, descriptorHash,
				binding, compute, allowedSectionIds, nullptr, 0, D3D12_HEAP_TYPE_DEFAULT, descriptorViewCtx, matches);
	};
	appendHash(resourceHash);
	if (descriptorHash != resourceHash)
		appendHash(descriptorHash);
	using Match = Bunny::TextureDimensionMatch;
	if (!snapshot.hasAnyDimensionRules)
		return;

	const auto appendDimensions = [&](const D3D12_RESOURCE_DESC &allocation, UINT heapType,
		const Bunny::TextureMatchViewContext &viewCtx) {
		Match::Usage usages[2];
		const size_t usageCount = Match::UsagesForResource(heapType, allocation, usages);
		if (usageCount == 0)
			return;
		const uint64_t resolution = DX12GetTextureMatchResolution();
		for (size_t i = 0; i < usageCount; ++i) {
			const auto &rules = snapshot.textureOverridesByUsage[usages[i]];
			if (rules.empty())
				continue;
			AppendDescriptorCandidates<true>(rules, 0, resourceHash, descriptorHash,
				binding, compute, allowedSectionIds, &allocation, resolution, heapType, viewCtx, matches);
		}
	};
	if (binding.rootDescriptor) {
		if (!snapshot.hasBufferDimensionRules || !ensureRootBuffer())
			return;
		// Wrapper-local VA records lack heap metadata; use the authoritative creation record.
		const UINT heapType = rootBuffer.hasResourceHeapType ? rootBuffer.resourceHeapType :
			TrackedResourceHeapType(rootBuffer.resource, rootBuffer.resourceGeneration);
		const auto rootCtx = (targetKind == Bunny::CommandListTargetKind::UnorderedAccessView)
			? descriptorViewCtx
			: BuildTextureMatchViewContextForRootBuffer(targetKind, rootBuffer);
		appendDimensions(rootBuffer.resourceDesc, heapType, rootCtx);
		return;
	}
	const auto &descriptor = binding.descriptor;
	if (!binding.hasDescriptor || !descriptor.hasResourceDesc || !descriptor.resource)
		return;
	if (descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !snapshot.hasBufferDimensionRules)
		return;
	UINT heapType = descriptor.resourceHeapType;
	if (!descriptor.hasResourceHeapType) {
		// Logical views borrow their owner's retained resource. A game table
		// descriptor can outlive its resource and must validate its generation.
		heapType = binding.tableHeap ?
			TrackedResourceHeapType(descriptor.resource, descriptor.viewResourceGeneration) :
			ResourceHeapType(descriptor.resource);
	}
	appendDimensions(descriptor.resourceDesc, heapType, descriptorViewCtx);
}


bool FilterDescriptorTextureOverrideCandidates(
	const std::vector<DX12TextureOverrideMatch> &candidates,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches)
{
	if (matches)
		matches->clear();
	if (candidates.empty())
		return false;

	const std::unordered_set<std::wstring> &activePreSkinSections =
		GetActivePreSkinSectionsSnapshot();
	bool found = false;
	for (const DX12TextureOverrideMatch &candidate : candidates) {
		const Bunny::TextureOverrideConfig *config = candidate.config;
		if (!config)
			continue;
		if (!TextureOverrideMatchCsSatisfied(*config, activePreSkinSections))
			continue;
		if (!TextureOverrideMatchesDrawContext(
				*config,
				vertexCount,
				indexCount,
				instanceCount,
				firstVertex,
				firstIndex,
				firstInstance))
			continue;
		if (matches)
			matches->push_back(candidate);
		found = true;
	}
	return found;
}



bool HasPotentialIaTextureOverrideCandidateLocked(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance,
	std::vector<size_t> *prefilterScratch)
{
	if (const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
		snapshot && snapshot->hasBufferDimensionRules) {
		return true;
	}
	std::vector<size_t> localScratch;
	const std::vector<size_t> *candidateIndexes =
		FindIaTextureOverridePrefilterCandidatesLocked(
			indexBuffer, vertexSlot, vertexCount, indexCount,
			prefilterScratch ? prefilterScratch : &localScratch);
	if (!candidateIndexes || candidateIndexes->empty())
		return false;

	const bool dependsOnActivePreSkin =
		IaCandidateIndexesDependOnActivePreSkin(*candidateIndexes);
	const std::unordered_set<std::wstring> &activePreSkinSections =
		dependsOnActivePreSkin ?
			GetActivePreSkinSectionsSnapshot() :
			EmptyActivePreSkinSections();

	for (size_t index : *candidateIndexes) {
		if (index >= gIaTextureOverrides.size())
			continue;
		const DX12IaTextureOverrideCandidate &candidate = gIaTextureOverrides[index];
		const Bunny::TextureOverrideConfig *config = candidate.config;
		if (!config)
			continue;
		if (!TextureOverrideMatchCsSatisfied(*config, activePreSkinSections))
			continue;
		if (!TextureOverrideMatchesIaBinding(*config, indexBuffer, vertexSlot))
			continue;
		if (!TextureOverrideMatchesDrawContext(
				*config,
				vertexCount,
				indexCount,
				instanceCount,
				firstVertex,
				firstIndex,
				firstInstance))
			continue;
		return true;
	}
	return false;
}


bool HasPotentialHashedIaTextureOverrideCandidateLocked(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount)
{
	std::vector<size_t> prefilterScratch;
	const std::vector<size_t> *candidateIndexes =
		FindIaTextureOverridePrefilterCandidatesLocked(
			indexBuffer,
			vertexSlot,
			vertexCount,
			indexCount,
			&prefilterScratch);
	if (!candidateIndexes || candidateIndexes->empty())
		return false;

	const bool dependsOnActivePreSkin =
		IaCandidateIndexesDependOnActivePreSkin(*candidateIndexes);
	const std::unordered_set<std::wstring> &activePreSkinSections =
		dependsOnActivePreSkin ?
			GetActivePreSkinSectionsSnapshot() :
			EmptyActivePreSkinSections();

	for (size_t index : *candidateIndexes) {
		if (index >= gIaTextureOverrides.size())
			continue;
		const DX12IaTextureOverrideCandidate &candidate = gIaTextureOverrides[index];
		const Bunny::TextureOverrideConfig *config = candidate.config;
		if (!config || !config->hash)
			continue;
		if (!TextureOverrideMatchCsSatisfied(*config, activePreSkinSections))
			continue;
		if (!TextureOverrideMatchesIaBinding(*config, indexBuffer, vertexSlot))
			continue;
		return true;
	}

	return false;
}


bool DX12ModHasPotentialIaTextureOverrideTargetByCount(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount)
{
	if (const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
		snapshot && snapshot->hasBufferDimensionRules) {
		return true;
	}
	std::vector<size_t> prefilterScratch;
	const std::vector<size_t> *candidateIndexes =
		FindIaTextureOverridePrefilterCandidatesLocked(
			indexBuffer,
			vertexSlot,
			vertexCount,
			indexCount,
			&prefilterScratch);
	if (!candidateIndexes || candidateIndexes->empty())
		return false;

	const bool dependsOnActivePreSkin =
		IaCandidateIndexesDependOnActivePreSkin(*candidateIndexes);
	const std::unordered_set<std::wstring> &activePreSkinSections =
		dependsOnActivePreSkin ?
			GetActivePreSkinSectionsSnapshot() :
			EmptyActivePreSkinSections();

	for (size_t index : *candidateIndexes) {
		if (index >= gIaTextureOverrides.size())
			continue;
		const DX12IaTextureOverrideCandidate &candidate = gIaTextureOverrides[index];
		const Bunny::TextureOverrideConfig *config = candidate.config;
		if (!config)
			continue;
		if (!TextureOverrideMatchCsSatisfied(*config, activePreSkinSections))
			continue;
		if (!TextureOverrideMatchesIaBinding(*config, indexBuffer, vertexSlot))
			continue;
		return true;
	}

	return false;
}


bool DX12ModHasPotentialHashedIaTextureOverrideTargetByCount(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount)
{
	return HasPotentialHashedIaTextureOverrideCandidateLocked(
		indexBuffer,
		vertexSlot,
		vertexCount,
		indexCount);
}



// ---------------------------------------------------------------------------
// TIMING-build diagnostics for FindDescriptorTextureOverrides.
//
// The function has seven silent exits and two silent caches. In steady state
// the exit stage for a given (kind, stage, slot) target is constant, so a
// scene switch that breaks texture replacement appears as a stage transition
// (e.g. computed_matched -> computed_no_match with texNoHash>0 means the new
// scene's textures never got a content hash; -> bindings_query_failed means
// the binding tracker lost the heap). Only transitions are logged, a target
// that toggles every draw is sampled after the first few flips, and a sparse
// heartbeat proves the pipeline is still being reached when no transition
// happens at all. Empty inline in non-TIMING builds.
// ---------------------------------------------------------------------------
enum DX12DescriptorOverrideMatchStage : uint32_t
{
	DX12DescOverrideStage_CacheHitEmpty = 0,
	DX12DescOverrideStage_CacheHitMatches,
	DX12DescOverrideStage_NoSnapshot,
	DX12DescOverrideStage_NoPrefilterCandidates,
	DX12DescOverrideStage_NoAllowedSections,
	DX12DescOverrideStage_BindingsQueryFailed,
	DX12DescOverrideStage_BindingsEmpty,
	DX12DescOverrideStage_ComputedNoMatch,
	DX12DescOverrideStage_ComputedMatched,
	DX12DescOverrideStage_Count
};

static const char *DX12DescriptorOverrideMatchStageName(uint32_t stage)
{
	switch (stage) {
	case DX12DescOverrideStage_CacheHitEmpty: return "cache_hit_empty";
	case DX12DescOverrideStage_CacheHitMatches: return "cache_hit_matches";
	case DX12DescOverrideStage_NoSnapshot: return "no_snapshot";
	case DX12DescOverrideStage_NoPrefilterCandidates: return "no_prefilter_candidates";
	case DX12DescOverrideStage_NoAllowedSections: return "no_allowed_sections";
	case DX12DescOverrideStage_BindingsQueryFailed: return "bindings_query_failed";
	case DX12DescOverrideStage_BindingsEmpty: return "bindings_empty";
	case DX12DescOverrideStage_ComputedNoMatch: return "computed_no_match";
	case DX12DescOverrideStage_ComputedMatched: return "computed_matched";
	default: return "unknown";
	}
}

struct DX12DescriptorOverrideStageLogEntry
{
	uint32_t lastStage = DX12DescOverrideStage_Count;
	uint32_t toggles = 0;
};

// Per-target check state for the resolved-bindings path (the executor's
// checktextureoverride evaluation). The fingerprint folds every
// target-matching binding's (resourceHash, descriptorHash) pair, so a line is
// logged not only on matched/no_match flips but whenever the underlying hash
// state moves - e.g. the async readback finally publishing a texture's hash.
struct DX12ResolvedOverrideCheckLogEntry
{
	uint64_t lastFingerprint = 0;
	bool lastFound = false;
	uint32_t toggles = 0;
	bool seen = false;
};

static void DX12LogResolvedOverrideCheck(
	uint32_t stage,
	const Bunny::CommandListTarget &target,
	const std::vector<DX12ResolvedGraphicsSrvBinding> *resolvedBindings,
	size_t candidateCount,
	bool found,
	const std::vector<DX12TextureOverrideMatch> *matches)
{
#if DX12_TIMING_BUILD
	static thread_local std::unordered_map<
		uint64_t, DX12ResolvedOverrideCheckLogEntry> s_checkLogByTarget;
	uint64_t fingerprint = 14695981039361056037ull;
	uint32_t targetBindings = 0;
	uint32_t texNoHash = 0;
	if (resolvedBindings) {
		for (const DX12ResolvedGraphicsSrvBinding &resolved : *resolvedBindings) {
			if (!DescriptorBindingMatchesTarget(resolved.binding, target))
				continue;
			++targetBindings;
			fingerprint ^=
				(static_cast<uint64_t>(resolved.resourceHash) << 32) ^
				resolved.descriptorHash ^ targetBindings;
			fingerprint *= 1099511628211ull;
			if (!resolved.resourceHash && resolved.binding.hasDescriptor &&
				resolved.binding.descriptor.hasResourceDesc &&
				resolved.binding.descriptor.resource &&
				resolved.binding.descriptor.resourceDesc.Dimension ==
					D3D12_RESOURCE_DIMENSION_TEXTURE2D)
				++texNoHash;
		}
	}
	const uint64_t key =
		(static_cast<uint64_t>(static_cast<uint32_t>(target.kind)) << 40) |
		(static_cast<uint64_t>(static_cast<uint32_t>(target.stage)) << 32) |
		target.slot;
	DX12ResolvedOverrideCheckLogEntry &entry = s_checkLogByTarget[key];
	if (entry.seen && entry.lastFound == found &&
		entry.lastFingerprint == fingerprint)
		return;
	entry.seen = true;
	entry.lastFound = found;
	entry.lastFingerprint = fingerprint;
	++entry.toggles;
	if (entry.toggles > 4 && (entry.toggles & 0x3F) != 0)
		return;
	DX12_LOG("DX12TextureOverrideCheck",
		"stage=%s,kind=%u,shaderStage=%u,slot=%u,found=%d,bindings=%u,"
		"texNoHash=%u,candidates=%zu,firstHash=%08x,fingerprint=%llx,"
		"toggles=%u",
		DX12DescriptorOverrideMatchStageName(stage),
		static_cast<uint32_t>(target.kind),
		static_cast<uint32_t>(target.stage),
		target.slot,
		found ? 1 : 0,
		targetBindings,
		texNoHash,
		candidateCount,
		(found && matches && !matches->empty()) ?
			matches->front().matchedHash : 0,
		static_cast<unsigned long long>(fingerprint),
		entry.toggles);
	// Detail lines naming the exact resources that carry no content hash -
	// the pointer is the correlation key against the DX12TextureHashTrack /
	// DX12Readback* lines that explain WHY the hash is missing.
	if (!texNoHash || !resolvedBindings)
		return;
	uint32_t detailed = 0;
	for (const DX12ResolvedGraphicsSrvBinding &resolved : *resolvedBindings) {
		if (detailed >= 4)
			break;
		if (!DescriptorBindingMatchesTarget(resolved.binding, target) ||
			resolved.resourceHash ||
			!resolved.binding.hasDescriptor ||
			!resolved.binding.descriptor.hasResourceDesc ||
			!resolved.binding.descriptor.resource ||
			resolved.binding.descriptor.resourceDesc.Dimension !=
				D3D12_RESOURCE_DIMENSION_TEXTURE2D)
			continue;
		++detailed;
		DX12_LOG("DX12TextureOverrideCheck",
			"stage=binding_nohash,kind=%u,shaderStage=%u,slot=%u,"
			"resource=%p,width=%llu,height=%u,mips=%u,format=%u,"
			"descriptorHash=%08x",
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot,
			resolved.binding.descriptor.resource,
			static_cast<unsigned long long>(
				resolved.binding.descriptor.resourceDesc.Width),
			resolved.binding.descriptor.resourceDesc.Height,
			resolved.binding.descriptor.resourceDesc.MipLevels,
			static_cast<UINT>(
				resolved.binding.descriptor.resourceDesc.Format),
			resolved.descriptorHash);
	}
#else
	(void)stage;
	(void)target;
	(void)resolvedBindings;
	(void)candidateCount;
	(void)found;
	(void)matches;
#endif
}


static void DX12LogDescriptorOverrideMatchStage(
	uint32_t stage,
	const Bunny::CommandListTarget &target,
	uint32_t vertexCount,
	uint32_t indexCount,
	size_t bindingCount,
	uint32_t textureBindingsWithoutHash,
	size_t candidateCount,
	uint32_t firstMatchedHash)
{
#if DX12_TIMING_BUILD
	static thread_local std::unordered_map<
		uint64_t, DX12DescriptorOverrideStageLogEntry> s_stageLogByTarget;
	static thread_local uint32_t s_callsSinceHeartbeat = 0;
	const uint64_t key =
		(static_cast<uint64_t>(static_cast<uint32_t>(target.kind)) << 40) |
		(static_cast<uint64_t>(static_cast<uint32_t>(target.stage)) << 32) |
		target.slot;
	// Liveness heartbeat: silence in this log means the draw pipeline stopped
	// reaching descriptor matching at all (a negative cache upstream, or the
	// hook gates dropped out) - a very different failure from a stage change.
	if ((++s_callsSinceHeartbeat & 0x3FFF) == 1) {
		DX12_LOG("DX12TextureOverrideMatch",
			"stage=heartbeat,currentStage=%s",
			DX12DescriptorOverrideMatchStageName(stage));
	}
	DX12DescriptorOverrideStageLogEntry &entry = s_stageLogByTarget[key];
	if (entry.lastStage == stage)
		return;
	entry.lastStage = stage;
	++entry.toggles;
	if (entry.toggles > 4 && (entry.toggles & 0x3F) != 0)
		return;
	DX12_LOG("DX12TextureOverrideMatch",
		"stage=%s,kind=%u,shaderStage=%u,slot=%u,vertexCount=%u,"
		"indexCount=%u,bindings=%zu,texNoHash=%u,candidates=%zu,"
		"firstHash=%08x,toggles=%u",
		DX12DescriptorOverrideMatchStageName(stage),
		static_cast<uint32_t>(target.kind),
		static_cast<uint32_t>(target.stage),
		target.slot,
		vertexCount,
		indexCount,
		bindingCount,
		textureBindingsWithoutHash,
		candidateCount,
		firstMatchedHash,
		entry.toggles);
#else
	(void)stage;
	(void)target;
	(void)vertexCount;
	(void)indexCount;
	(void)bindingCount;
	(void)textureBindingsWithoutHash;
	(void)candidateCount;
	(void)firstMatchedHash;
#endif
}


bool FindDescriptorTextureOverrides(
	ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListTarget &target,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches,
	const std::vector<DX12CurrentShaderResourceBinding> *preResolvedBindings)
{
	if (matches)
		matches->clear();
	if (!commandList)
		return false;

	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	ID3D12Device *cachedDevice = runtimeState ? runtimeState->device : nullptr;
	const bool compute = TargetStageIsCompute(target.stage);

	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	static thread_local UINT64 tlsDescriptorCandidateCacheGeneration = 0;
	static thread_local std::unordered_map<
		DX12DescriptorTextureOverrideCandidateCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12DescriptorTextureOverrideCandidateCacheKeyHash> tlsDescriptorCandidateCache;
	if (tlsDescriptorCandidateCacheGeneration != reloadGeneration) {
		tlsDescriptorCandidateCache.clear();
		tlsDescriptorCandidateCacheGeneration = reloadGeneration;
	}

	const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
	DX12DescriptorTextureOverrideCandidateCacheKey cacheKey = {};
	const bool canUseSerialCache =
		BuildDescriptorTextureOverrideCandidateCacheKey(
			commandList,
			runtimeState,
			target,
			compute,
			reloadGeneration,
			vertexCount,
			indexCount,
			&cacheKey);
	if (canUseSerialCache && snapshot && snapshot->hasBufferDimensionRules)
		cacheKey.bufferRangeGeneration = DX12GetIaHashResolveGeneration();
	if (canUseSerialCache) {
		auto cachedCandidates = tlsDescriptorCandidateCache.find(cacheKey);
		if (cachedCandidates != tlsDescriptorCandidateCache.end()) {
			const bool found = FilterDescriptorTextureOverrideCandidates(
				cachedCandidates->second,
				vertexCount,
				indexCount,
				instanceCount,
				firstVertex,
				firstIndex,
				firstInstance,
				matches);
			DX12LogDescriptorOverrideMatchStage(
				found ?
					DX12DescOverrideStage_CacheHitMatches :
					DX12DescOverrideStage_CacheHitEmpty,
				target, vertexCount, indexCount, 0, 0,
				cachedCandidates->second.size(),
				(found && matches && !matches->empty()) ?
					matches->front().matchedHash : 0);
			return found;
		}
	}

	if (!snapshot) {
		DX12LogDescriptorOverrideMatchStage(
			DX12DescOverrideStage_NoSnapshot,
			target, vertexCount, indexCount, 0, 0, 0, 0);
		return false;
	}
	if (!HasPotentialResolvedDescriptorPrefilterCandidates(
			*snapshot,
			vertexCount,
			indexCount)) {
		if (canUseSerialCache) {
			if (tlsDescriptorCandidateCache.size() >= MaxTextureOverrideLookupCacheEntries)
				tlsDescriptorCandidateCache.clear();
			tlsDescriptorCandidateCache.emplace(cacheKey, std::vector<DX12TextureOverrideMatch>());
		}
		DX12LogDescriptorOverrideMatchStage(
			DX12DescOverrideStage_NoPrefilterCandidates,
			target, vertexCount, indexCount, 0, 0, 0, 0);
		return false;
	}
	static thread_local std::vector<uint32_t> tlsAllowedSectionIds;
	CollectDescriptorTriggeredPrefilterSectionIds(
		*snapshot,
		vertexCount,
		indexCount,
		&tlsAllowedSectionIds);
	if (tlsAllowedSectionIds.empty()) {
		if (canUseSerialCache) {
			if (tlsDescriptorCandidateCache.size() >= MaxTextureOverrideLookupCacheEntries)
				tlsDescriptorCandidateCache.clear();
			tlsDescriptorCandidateCache.emplace(cacheKey, std::vector<DX12TextureOverrideMatch>());
		}
		DX12LogDescriptorOverrideMatchStage(
			DX12DescOverrideStage_NoAllowedSections,
			target, vertexCount, indexCount, 0, 0, 0, 0);
		return false;
	}

	// DX11 consumes "current resources" at draw time rather than re-querying
	// per target. When the caller already has the current descriptor state for
	// this stage/range bucket, reuse it across all descriptor-trigger checks in
	// this draw.
	const bool canUsePreResolvedBindings = preResolvedBindings != nullptr;
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	const std::vector<DX12CurrentShaderResourceBinding> *bindingsView =
		canUsePreResolvedBindings ? preResolvedBindings : &bindings;
	if (!canUsePreResolvedBindings) {
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
			    commandList,
			    compute,
			    DescriptorRangeTypeForTarget(target.kind),
			    target.slot,
			    0,
			    &bindings)) {
			if (canUseSerialCache) {
				if (tlsDescriptorCandidateCache.size() >= MaxTextureOverrideLookupCacheEntries)
					tlsDescriptorCandidateCache.clear();
				tlsDescriptorCandidateCache.emplace(cacheKey, std::vector<DX12TextureOverrideMatch>());
			}
			DX12LogDescriptorOverrideMatchStage(
				DX12DescOverrideStage_BindingsQueryFailed,
				target, vertexCount, indexCount, 0, 0, 0, 0);
			return false;
		}
	}
	if (!bindingsView || bindingsView->empty()) {
		if (canUseSerialCache) {
			if (tlsDescriptorCandidateCache.size() >= MaxTextureOverrideLookupCacheEntries)
				tlsDescriptorCandidateCache.clear();
			tlsDescriptorCandidateCache.emplace(cacheKey, std::vector<DX12TextureOverrideMatch>());
		}
		DX12LogDescriptorOverrideMatchStage(
			DX12DescOverrideStage_BindingsEmpty,
			target, vertexCount, indexCount, 0, 0, 0, 0);
		return false;
	}

	std::vector<DX12TextureOverrideMatch> candidates;
	uint32_t textureBindingsWithoutHash = 0;
	for (size_t index = 0; index < bindingsView->size(); ++index) {
		const DX12CurrentShaderResourceBinding &binding = (*bindingsView)[index];
		if (!DescriptorBindingMatchesTarget(binding, target))
			continue;
		// HashDescriptorBindingResource is called once per surviving binding, so
		// the per-index memo array that used to hold this value was written and
		// read inside the same iteration and never consulted again.
		const bool needHashes = !snapshot->textureOverridesByHash.empty();
		const uint32_t resourceHash = needHashes ? HashDescriptorBindingResource(binding) : 0;
#if DX12_TIMING_BUILD
		// Scene-switch diagnostic counter: target-matching texture bindings
		// whose resource has no published content hash. texNoHash>0 on a
		// computed_no_match stage is the signature of the hash pipeline
		// (not the matching pipeline) losing the scene's textures.
		if (needHashes && !resourceHash && binding.hasDescriptor &&
			binding.descriptor.hasResourceDesc &&
			binding.descriptor.resource &&
			binding.descriptor.resourceDesc.Dimension ==
				D3D12_RESOURCE_DIMENSION_TEXTURE2D)
			++textureBindingsWithoutHash;
#endif
		const uint32_t descriptorHash = needHashes ? HashDescriptorBinding(commandList, cachedDevice, binding) : 0;
		AppendBindingTextureOverrideCandidates(*snapshot, binding, target.kind, resourceHash, descriptorHash,
			compute, tlsAllowedSectionIds, &candidates);
	}

	if (canUseSerialCache) {
		if (tlsDescriptorCandidateCache.size() >= MaxTextureOverrideLookupCacheEntries)
			tlsDescriptorCandidateCache.clear();
		tlsDescriptorCandidateCache.emplace(cacheKey, candidates);
	}

	const bool found = FilterDescriptorTextureOverrideCandidates(
		candidates,
		vertexCount,
		indexCount,
		instanceCount,
		firstVertex,
		firstIndex,
		firstInstance,
		matches);
	DX12LogDescriptorOverrideMatchStage(
		found ?
			DX12DescOverrideStage_ComputedMatched :
			DX12DescOverrideStage_ComputedNoMatch,
		target, vertexCount, indexCount,
		bindingsView ? bindingsView->size() : 0,
		textureBindingsWithoutHash,
		candidates.size(),
		(found && matches && !matches->empty()) ?
			matches->front().matchedHash : 0);
	return found;
}


void AppendTextureOverrideMatches(
	const std::vector<const Bunny::TextureOverrideConfig*> &configs,
	uint32_t matchedHash,
	std::vector<DX12TextureOverrideMatch> *resolvedMatches,
	std::unordered_set<const Bunny::TextureOverrideConfig*> *seen)
{
	if (!resolvedMatches || !seen)
		return;
	for (const Bunny::TextureOverrideConfig *config : configs) {
		if (!config || !seen->insert(config).second)
			continue;
		DX12TextureOverrideMatch match;
		match.config = config;
		match.preRuntimeEffect =
			LookupRuntimeEffect(gTextureOverridePreRuntimeEffect, config->section);
		match.postRuntimeEffect =
			LookupRuntimeEffect(gTextureOverridePostRuntimeEffect, config->section);
		match.matchedHash = matchedHash;
		resolvedMatches->push_back(match);
	}
}


// Section-name ordering used by SortTextureOverrideMatches. Comparing the
// lowered characters pairwise is exactly `ToLower(lhs) < ToLower(rhs)`
// (IniDocumentText::ToLower only maps each character through towlower), but it
// does not allocate a lowered copy of both section names per comparison - the
// comparator previously paid two heap allocations for every one of the
// O(n log n) comparisons, and section names always exceed the SSO buffer.
static bool LowerSectionLess(const std::wstring &lhs, const std::wstring &rhs)
{
	const size_t shared = lhs.size() < rhs.size() ? lhs.size() : rhs.size();
	for (size_t index = 0; index < shared; ++index) {
		const wchar_t left = MigotoIniCommandListUtils::ToLowerChar(lhs[index]);
		const wchar_t right = MigotoIniCommandListUtils::ToLowerChar(rhs[index]);
		if (left != right)
			return left < right;
	}
	return lhs.size() < rhs.size();
}


void SortTextureOverrideMatches(
	std::vector<DX12TextureOverrideMatch> *matches)
{
	if (!matches)
		return;
	std::sort(matches->begin(), matches->end(),
		[](const DX12TextureOverrideMatch &lhs,
		   const DX12TextureOverrideMatch &rhs)
		{
			if (!lhs.config || !rhs.config)
				return lhs.config != nullptr;
			if (bool(lhs.config->dimensions) != bool(rhs.config->dimensions))
				return !lhs.config->dimensions;
			if (lhs.config->matchPriority != rhs.config->matchPriority)
				return lhs.config->matchPriority < rhs.config->matchPriority;
			if (lhs.config->section != rhs.config->section)
				return lhs.config->section < rhs.config->section;
			return lhs.matchedHash > rhs.matchedHash;
		});
}


bool FindTargetTextureOverride(
	ID3D12GraphicsCommandList *commandList,
	const DX12IaHashState &iaState, const Bunny::CommandListTarget &target,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches,
	const std::vector<DX12CurrentShaderResourceBinding> *preResolvedGraphicsSrvs)
{
	if (matches)
		matches->clear();
	const bool trackRegionHashes =
		DX12HotPathState::trackRegionHashes.load(std::memory_order_relaxed);
	if (target.kind == Bunny::CommandListTargetKind::IndexBuffer) {
		if (!iaState.hasIndexBuffer) {
			return false;
		}
		const DX12IaTargetTextureOverrideCacheKey cacheKey =
			MakeIaTargetTextureOverrideCacheKey(
				target,
				iaState.indexHash,
				iaState.indexView.BufferLocation,
				iaState.indexView.SizeInBytes,
				static_cast<uint32_t>(iaState.indexView.Format),
				vertexCount,
				indexCount,
				instanceCount,
				firstVertex,
				firstIndex,
				firstInstance);
		auto filterPreSkinMatches = [&](std::vector<DX12TextureOverrideMatch> *list) {
			if (!list || list->empty())
				return;
			list->erase(
				std::remove_if(list->begin(), list->end(), [&](const DX12TextureOverrideMatch &m) {
					return m.config && !DX12ModTextureOverrideMatchesPreSkinIdentity(
						*m.config, iaState.vb0PreSkinProducerTag);
				}),
				list->end());
		};
		if (!trackRegionHashes) {
			if (const auto *cached = FindCachedIaTargetTextureOverrides(cacheKey)) {
				if (matches) {
					*matches = *cached;
					filterPreSkinMatches(matches);
					return !matches->empty();
				}
				for (const auto &m : *cached) {
					if (!m.config || DX12ModTextureOverrideMatchesPreSkinIdentity(
							*m.config, iaState.vb0PreSkinProducerTag))
						return true;
				}
				return false;
			}
		}

		std::vector<DX12TextureOverrideMatch> resolvedMatches;
		std::unordered_set<const Bunny::TextureOverrideConfig*> seen;
		std::vector<const Bunny::TextureOverrideConfig*> configs;
		bool found = FindIaTextureOverridesCached(
			target, 0,
			vertexCount, indexCount, instanceCount,
			firstVertex, firstIndex, firstInstance, true, 0, &configs);
		AppendTextureOverrideMatches(configs, 0, &resolvedMatches, &seen);

		bool regionMatched = false;
		if (trackRegionHashes && iaState.indexView.BufferLocation) {
			const UINT indexStride = iaState.indexView.Format == DXGI_FORMAT_R16_UINT ? 2u :
				(iaState.indexView.Format == DXGI_FORMAT_R32_UINT ? 4u : 0u);
			const UINT64 regionOffset = (indexStride && indexCount) ?
				static_cast<UINT64>(firstIndex) * indexStride : 0ull;
			const UINT64 regionSize = (indexStride && indexCount) ?
				static_cast<UINT64>(indexCount) * indexStride :
				static_cast<UINT64>(iaState.indexView.SizeInBytes);
			uint32_t regionHash = 0;
			if (regionSize &&
				DX12ComputeOrCachedBufferRegionCrc32c(
					iaState.indexView.BufferLocation, regionOffset, regionSize, &regionHash) &&
				regionHash != 0) {
				configs.clear();
				if (FindIaTextureOverridesCached(
					target, regionHash,
					vertexCount, indexCount, instanceCount,
					firstVertex, firstIndex, firstInstance, true, 0, &configs) && !configs.empty()) {
					AppendTextureOverrideMatches(configs, regionHash, &resolvedMatches, &seen);
					regionMatched = true;
				}
			}
		}
		if (!regionMatched && iaState.indexHash) {
			configs.clear();
			FindIaTextureOverridesCached(
				target, iaState.indexHash,
				vertexCount, indexCount, instanceCount,
				firstVertex, firstIndex, firstInstance, true, 0, &configs);
			AppendTextureOverrideMatches(configs, iaState.indexHash, &resolvedMatches, &seen);
		}
		if (const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
			snapshot && snapshot->hasBufferDimensionRules && iaState.indexView.BufferLocation) {
			DX12BufferResourceSummary bufSummary{};
			if (DX12ResolveTrackedBufferResourceByGpuVa(iaState.indexView.BufferLocation,
					iaState.indexView.SizeInBytes ? iaState.indexView.SizeInBytes : 1u, &bufSummary) &&
				bufSummary.hasResourceDesc) {
				const UINT heapType = bufSummary.hasResourceHeapType ? bufSummary.resourceHeapType :
					TrackedResourceHeapType(bufSummary.resource, bufSummary.resourceGeneration);
				Bunny::TextureDimensionMatch::Usage usages[2];
				const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(
					heapType, bufSummary.resourceDesc, usages);
				Bunny::TextureMatchViewContext viewCtx{};
				viewCtx.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::INDEX_BUFFER);
				viewCtx.structureByteStride = iaState.indexView.Format == DXGI_FORMAT_R16_UINT ? 2u :
					(iaState.indexView.Format == DXGI_FORMAT_R32_UINT ? 4u : 0u);
				const uint64_t resolution = DX12GetTextureMatchResolution();
				const std::unordered_set<std::wstring> *activePreSkinSections = nullptr;
				configs.clear();
				for (size_t i = 0; i < usageCount; ++i) {
					for (const auto &triggered : snapshot->textureOverridesByUsage[usages[i]]) {
						if (!triggered.config || !triggered.config->dimensions)
							continue;
						if (triggered.config->hasCsHash) {
							if (!activePreSkinSections)
								activePreSkinSections = &GetActivePreSkinSectionsSnapshot();
							if (!TextureOverrideMatchCsSatisfied(*triggered.config, *activePreSkinSections))
								continue;
						}
						if (!triggered.config->dimensions->Matches(bufSummary.resourceDesc, resolution, heapType, viewCtx))
							continue;
						if (!TextureOverrideMatchesDrawContext(*triggered.config,
								vertexCount, indexCount, instanceCount,
								firstVertex, firstIndex, firstInstance))
							continue;
						configs.push_back(triggered.config);
					}
				}
				AppendTextureOverrideMatches(configs, 0, &resolvedMatches, &seen);
			}
		}
		SortTextureOverrideMatches(&resolvedMatches);
		if (!trackRegionHashes)
			StoreIaTargetTextureOverrideCache(cacheKey, resolvedMatches);
		filterPreSkinMatches(&resolvedMatches);
		found = !resolvedMatches.empty();
		if (matches)
			*matches = std::move(resolvedMatches);
		return found;
	}

	if (target.kind == Bunny::CommandListTargetKind::VertexBuffer) {
		const DX12IaBufferHash *slot = FindIaVertexSlot(iaState, target.slot);
		if (!slot)
			return false;
		const DX12IaTargetTextureOverrideCacheKey cacheKey =
			MakeIaTargetTextureOverrideCacheKey(
				target,
				slot->hash,
				slot->vertexView.BufferLocation,
				slot->vertexView.SizeInBytes,
				slot->vertexView.StrideInBytes,
				vertexCount,
				indexCount,
				instanceCount,
				firstVertex,
				firstIndex,
				firstInstance);
		auto filterPreSkinMatches = [&](std::vector<DX12TextureOverrideMatch> *list) {
			if (!list || list->empty())
				return;
			list->erase(
				std::remove_if(list->begin(), list->end(), [&](const DX12TextureOverrideMatch &m) {
					return m.config && !DX12ModTextureOverrideMatchesPreSkinIdentity(
						*m.config, iaState.vb0PreSkinProducerTag);
				}),
				list->end());
		};
		if (!trackRegionHashes) {
			if (const auto *cached = FindCachedIaTargetTextureOverrides(cacheKey)) {
				if (matches) {
					*matches = *cached;
					filterPreSkinMatches(matches);
					return !matches->empty();
				}
				for (const auto &m : *cached) {
					if (!m.config || DX12ModTextureOverrideMatchesPreSkinIdentity(
							*m.config, iaState.vb0PreSkinProducerTag))
						return true;
				}
				return false;
			}
		}

		std::vector<DX12TextureOverrideMatch> resolvedMatches;
		std::unordered_set<const Bunny::TextureOverrideConfig*> seen;
		std::vector<const Bunny::TextureOverrideConfig*> configs;
		bool found = FindIaTextureOverridesCached(
			target, 0,
			vertexCount, indexCount, instanceCount,
			firstVertex, firstIndex, firstInstance, false, target.slot, &configs);
		AppendTextureOverrideMatches(configs, 0, &resolvedMatches, &seen);

		bool regionMatched = false;
		if (trackRegionHashes && slot->vertexView.BufferLocation) {
			const UINT stride = slot->vertexView.StrideInBytes;
			UINT64 regionOffset = 0ull;
			UINT64 regionSize = static_cast<UINT64>(slot->vertexView.SizeInBytes);
			if (stride && vertexCount) {
				regionOffset = static_cast<UINT64>(firstVertex) * stride;
				const UINT64 avail = regionOffset < slot->vertexView.SizeInBytes ?
					(slot->vertexView.SizeInBytes - regionOffset) : 0ull;
				regionSize = (std::min)(avail, static_cast<UINT64>(vertexCount) * stride);
			} else if (stride && indexCount) {
				regionOffset = static_cast<UINT64>(firstVertex) * stride;
				const UINT64 avail = regionOffset < slot->vertexView.SizeInBytes ?
					(slot->vertexView.SizeInBytes - regionOffset) : 0ull;
				const UINT64 estVerts = (3ull * indexCount + 10ull) / 20ull + 3ull;
				regionSize = (std::min)(avail, estVerts * stride);
			}
			uint32_t regionHash = 0;
			if (regionSize &&
				DX12ComputeOrCachedBufferRegionCrc32c(
					slot->vertexView.BufferLocation, regionOffset, regionSize, &regionHash) &&
				regionHash != 0) {
				configs.clear();
				if (FindIaTextureOverridesCached(
					target, regionHash,
					vertexCount, indexCount, instanceCount,
					firstVertex, firstIndex, firstInstance, false, target.slot, &configs) && !configs.empty()) {
					AppendTextureOverrideMatches(configs, regionHash, &resolvedMatches, &seen);
					regionMatched = true;
				}
			}
		}
		if (!regionMatched && slot->hash) {
			configs.clear();
			FindIaTextureOverridesCached(
				target, slot->hash,
				vertexCount, indexCount, instanceCount,
				firstVertex, firstIndex, firstInstance, false, target.slot, &configs);
			AppendTextureOverrideMatches(configs, slot->hash, &resolvedMatches, &seen);
		}
		if (const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
			snapshot && snapshot->hasBufferDimensionRules && slot->vertexView.BufferLocation) {
			DX12BufferResourceSummary bufSummary{};
			if (DX12ResolveTrackedBufferResourceByGpuVa(slot->vertexView.BufferLocation,
					slot->vertexView.SizeInBytes ? slot->vertexView.SizeInBytes : 1u, &bufSummary) &&
				bufSummary.hasResourceDesc) {
				const UINT heapType = bufSummary.hasResourceHeapType ? bufSummary.resourceHeapType :
					TrackedResourceHeapType(bufSummary.resource, bufSummary.resourceGeneration);
				Bunny::TextureDimensionMatch::Usage usages[2];
				const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(
					heapType, bufSummary.resourceDesc, usages);
				Bunny::TextureMatchViewContext viewCtx{};
				viewCtx.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::VERTEX_BUFFER);
				viewCtx.structureByteStride = slot->vertexView.StrideInBytes;
				const uint64_t resolution = DX12GetTextureMatchResolution();
				const std::unordered_set<std::wstring> *activePreSkinSections = nullptr;
				configs.clear();
				for (size_t i = 0; i < usageCount; ++i) {
					for (const auto &triggered : snapshot->textureOverridesByUsage[usages[i]]) {
						if (!triggered.config || !triggered.config->dimensions)
							continue;
						if (triggered.config->hasCsHash) {
							if (!activePreSkinSections)
								activePreSkinSections = &GetActivePreSkinSectionsSnapshot();
							if (!TextureOverrideMatchCsSatisfied(*triggered.config, *activePreSkinSections))
								continue;
						}
						if (!triggered.config->dimensions->Matches(bufSummary.resourceDesc, resolution, heapType, viewCtx))
							continue;
						if (!TextureOverrideMatchesDrawContext(*triggered.config,
								vertexCount, indexCount, instanceCount,
								firstVertex, firstIndex, firstInstance))
							continue;
						configs.push_back(triggered.config);
					}
				}
				AppendTextureOverrideMatches(configs, 0, &resolvedMatches, &seen);
			}
		}
		SortTextureOverrideMatches(&resolvedMatches);
		if (!trackRegionHashes)
			StoreIaTargetTextureOverrideCache(cacheKey, resolvedMatches);
		filterPreSkinMatches(&resolvedMatches);
		found = !resolvedMatches.empty();
		if (matches)
			*matches = std::move(resolvedMatches);
		return found;
	}

	if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
	    target.kind == Bunny::CommandListTargetKind::ShaderResource ||
	    target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		return FindDescriptorTextureOverrides(
			commandList, target, vertexCount, indexCount, instanceCount,
			firstVertex, firstIndex, firstInstance, matches,
			target.kind == Bunny::CommandListTargetKind::ShaderResource ? preResolvedGraphicsSrvs : nullptr);
	}

	return false;
}


bool DX12ModHasAnyPotentialDirectIaTextureOverrideCandidate(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance)
{
	if (!targetPlan.hasTextureOverrideChecks ||
	    targetPlan.hasDescriptorTargets ||
	    targetPlan.requireAllIaBuffers ||
	    !targetPlan.HasIaTargets()) {
		return true;
	}
	if (const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
		snapshot && snapshot->hasBufferDimensionRules) {
		return true;
	}

	// Reuse one scratch vector across the index-buffer probe and all
	// vertex-buffer slot probes so the merged prefilter buckets do not
	// allocate a fresh buffer for every slot.
	std::vector<size_t> prefilterScratch;

	if (targetPlan.RequiresIndexBuffer(indexed) &&
	    ia.hasIndexBuffer &&
	    HasPotentialIaTextureOverrideCandidateLocked(
			true,
			0,
			vertexCount,
			indexCount,
			instanceCount,
			firstVertex,
			firstIndex,
			firstInstance,
			&prefilterScratch)) {
		return true;
	}

	for (UINT slot = 0; slot < ARRAYSIZE(ia.vertexBuffers); ++slot) {
		if (!targetPlan.RequiresVertexBuffer(slot) || !ia.hasVertexBuffer[slot])
			continue;
		if (HasPotentialIaTextureOverrideCandidateLocked(
				false,
				slot,
				vertexCount,
				indexCount,
				instanceCount,
				firstVertex,
				firstIndex,
				firstInstance,
				&prefilterScratch)) {
			return true;
		}
	}

	return false;
}


// Lookup in the reload-built hash index. With count-sensitive tables disabled,
// these buckets contain the complete count-independent candidate set. Both
// callers fail open when count-sensitive tables are enabled.
static const std::vector<size_t> *FindIaHashCandidateIndexes(
	bool indexBuffer, uint32_t vertexSlot, uint32_t hash)
{
	// Shared by the dictionary-only rejection and the full match_cs verdict.
	// A merged bucket supersedes (rather than supplements) the any-slot bucket.
	const std::vector<size_t> *candidateIndexes = nullptr;
	if (indexBuffer) {
		auto found = gIaIndexTextureOverrideIndex.find(hash);
		if (found != gIaIndexTextureOverrideIndex.end())
			candidateIndexes = &found->second;
	} else {
		auto merged = gIaMergedVertexTextureOverrideIndex.find(
			MakeIaVertexIndexKey(hash, vertexSlot));
		if (merged != gIaMergedVertexTextureOverrideIndex.end()) {
			candidateIndexes = &merged->second;
		} else {
			auto anySlot = gIaAnyVertexTextureOverrideIndex.find(hash);
			if (anySlot != gIaAnyVertexTextureOverrideIndex.end())
				candidateIndexes = &anySlot->second;
		}
	}
	return candidateIndexes;
}

bool DX12ModIaSnapshotDefinitelyAbsent(const DX12IaStateNegativeHashSnapshot &hashes)
{
	if (DX12ModIaPrefilterCountSensitive())
		return false;
	if (hashes.indexHashValid) {
		const auto *candidates = FindIaHashCandidateIndexes(true, 0, hashes.indexHash);
		if (candidates && !candidates->empty())
			return false;
	}
	for (UINT mask = hashes.vertexHashMask; mask; mask &= mask - 1) {
		const UINT slot = std::countr_zero(mask);
		const auto *candidates = FindIaHashCandidateIndexes(false, slot, hashes.vertexHashes[slot]);
		if (candidates && !candidates->empty())
			return false;
	}
	return true;
}

bool IaHashDefinitelyHasNoCandidate(
	bool indexBuffer, uint32_t vertexSlot, uint32_t hash)
{
	if (DX12ModIaPrefilterCountSensitive())
		return false;
	const auto *candidateIndexes = FindIaHashCandidateIndexes(indexBuffer, vertexSlot, hash);
	if (!candidateIndexes || candidateIndexes->empty())
		return true;

	const bool dependsOnActivePreSkin =
		IaCandidateIndexesDependOnActivePreSkin(*candidateIndexes);
	const std::unordered_set<std::wstring> &activePreSkinSections =
		dependsOnActivePreSkin ?
			GetActivePreSkinSectionsSnapshot() :
			EmptyActivePreSkinSections();

	for (size_t index : *candidateIndexes) {
		if (index >= gIaTextureOverrides.size())
			continue;
		const DX12IaTextureOverrideCandidate &candidate =
			gIaTextureOverrides[index];
		const Bunny::TextureOverrideConfig *config = candidate.config;
		if (!config || config->hash != hash)
			continue;
		if (!TextureOverrideMatchCsSatisfied(*config, activePreSkinSections))
			continue;
		if (!TextureOverrideMatchesIaBinding(
				*config, indexBuffer, vertexSlot))
			continue;
		return false;
	}
	return true;
}


// Count-independent prefilter probe on its own: "could this binding match any
// override at all?". Used as a gate in front of the shared IA view hash resolve,
// so it deliberately mirrors IaHashDefinitelyHasNoCandidate's own lookup
// arguments (the same counts and the same scratch shape), otherwise the gate
// could disagree with the probe it is meant to short-circuit.
//
// Emptiness-only form of FindIaTextureOverridePrefilterCandidatesLocked with
// vertexCount/indexCount pinned to 0. That function's scratch form copies the
// per-count bucket and appends the generic list only so the caller can test the
// result for emptiness; every call therefore built and tore down a temporary
// vector (and reallocated it whenever a per-count bucket existed) to answer a
// question that is just "is either of those two lists non-empty". Lookup order
// and the "exact-count bucket plus generic list" semantics are preserved.
static bool IaHasAnyPrefilterCandidate(bool indexBuffer, uint32_t vertexSlot)
{
	if (indexBuffer) {
		const std::unordered_map<uint32_t, std::vector<size_t>>::const_iterator
			indexedByCount =
				gIaIndexTextureOverridePrefilterByIndexCount.find(0);
		if (indexedByCount != gIaIndexTextureOverridePrefilterByIndexCount.end() &&
		    !indexedByCount->second.empty())
			return true;
		return !gIaIndexTextureOverridePrefilterIndex.empty();
	}

	const std::unordered_map<UINT64, std::vector<size_t>>::const_iterator
		mergedByCount =
			gIaMergedVertexTextureOverridePrefilterByVertexCount.find(
				MakeIaVertexIndexKey(0, vertexSlot));
	if (mergedByCount != gIaMergedVertexTextureOverridePrefilterByVertexCount.end()) {
		if (!mergedByCount->second.empty())
			return true;
		const std::unordered_map<uint32_t, std::vector<size_t>>::const_iterator
			mergedGeneric =
				gIaMergedVertexTextureOverridePrefilterIndex.find(vertexSlot);
		return mergedGeneric != gIaMergedVertexTextureOverridePrefilterIndex.end() &&
			!mergedGeneric->second.empty();
	}

	const std::unordered_map<uint32_t, std::vector<size_t>>::const_iterator
		anySlotByCount =
			gIaAnyVertexTextureOverridePrefilterByVertexCount.find(0);
	if (anySlotByCount != gIaAnyVertexTextureOverridePrefilterByVertexCount.end()) {
		if (!anySlotByCount->second.empty())
			return true;
		return !gIaAnyVertexTextureOverridePrefilterIndex.empty();
	}

	const std::unordered_map<uint32_t, std::vector<size_t>>::const_iterator merged =
		gIaMergedVertexTextureOverridePrefilterIndex.find(vertexSlot);
	if (merged != gIaMergedVertexTextureOverridePrefilterIndex.end())
		return !merged->second.empty();

	if (!gIaAnyVertexTextureOverridePrefilterIndex.empty())
		return true;

	const std::unordered_map<uint32_t, std::vector<size_t>>::const_iterator specific =
		gIaVertexTextureOverridePrefilterIndex.find(vertexSlot);
	return specific != gIaVertexTextureOverridePrefilterIndex.end() &&
		!specific->second.empty();
}


// Build the hash inputs that the IA-state-level negative verdict actually
// probes. The prefilter gates are stable for a reload generation, so doing this
// before the resident-cache lookup lets the cache key on validated hash values
// instead of the coarse global resolve epoch.
void DX12ModBuildIaStateNegativeHashSnapshot(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	DX12IaStateNegativeHashSnapshot *snapshot)
{
	if (!snapshot)
		return;
	*snapshot = DX12IaStateNegativeHashSnapshot();
	if (!targetPlan.hasTextureOverrideChecks ||
	    targetPlan.hasDescriptorTargets ||
	    !targetPlan.HasIaTargets() ||
	    DX12ModIaPrefilterCountSensitive())
		return;

	const UINT64 resolveGeneration = DX12GetIaHashResolveGeneration();
	const bool probeIndexBuffer =
		targetPlan.RequiresIndexBuffer(indexed) && ia.hasIndexBuffer;
	if (probeIndexBuffer && IaHasAnyPrefilterCandidate(true, 0)) {
		snapshot->indexHashValid = true;
		snapshot->indexHash =
			ia.indexBufferHashValid &&
			ia.indexBufferHashResolveGeneration == resolveGeneration ?
				ia.indexBufferHash :
				DX12CommandListRuntime::GetOrBuildCachedIndexViewHash(
					const_cast<DX12ActiveIaState*>(&ia));
	}
	for (UINT slot = 0; slot < ARRAYSIZE(ia.vertexBuffers); ++slot) {
		if (!targetPlan.RequiresVertexBuffer(slot) || !ia.hasVertexBuffer[slot])
			continue;
		if (!IaHasAnyPrefilterCandidate(false, slot))
			continue;
		snapshot->vertexHashes[slot] =
			ia.vertexBufferHashValid[slot] &&
			ia.vertexBufferHashResolveGeneration[slot] == resolveGeneration ?
				ia.vertexBufferHashes[slot] :
				DX12CommandListRuntime::GetOrBuildCachedVertexViewHash(
					const_cast<DX12ActiveIaState*>(&ia), slot);
		snapshot->vertexHashMask |= 1u << slot;
	}
}


// DX11-style IA-state-level negative check: the per-view hashes are computed
// (or reused from the resident cache) and matched against the candidate tables
// without any draw-context filtering. Only call when gIaPrefilterCountSensitive
// is 0; the result is then independent of vertex/index counts and offsets, so
// the draw path can cache it across draws for the same IA bindings.
bool DX12ModIaStateDefinitelyHasNoCandidate(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	const DX12IaStateNegativeHashSnapshot *precomputedHashes)
{
	if (!targetPlan.hasTextureOverrideChecks ||
	    targetPlan.hasDescriptorTargets ||
	    !targetPlan.HasIaTargets()) {
		return false;
	}
	// requireAllIaBuffers is handled below: every bound buffer is probed
	// against the candidate table, so an all-IA plan still resolves to
	// "definitely no candidate" when none of the bound views match.
	DX12IaStateNegativeHashSnapshot computedHashes;
	const DX12IaStateNegativeHashSnapshot *hashes = precomputedHashes;
	if (!hashes) {
		DX12_PROF_STAGE_SCOPE(IaNegVerdictHashes);
		DX12ModBuildIaStateNegativeHashSnapshot(
			ia, targetPlan, indexed, &computedHashes);
		hashes = &computedHashes;
	}
	const bool indexHasCandidates = hashes->indexHashValid;
	const uint32_t vertexSlotMask = hashes->vertexHashMask;

	// Every required binding was prefiltered away, which is the whole verdict.
	if (!indexHasCandidates && !vertexSlotMask) {
		DX12_PROF_COUNT("Rm.IaNegVerdictGated");
		return true;
	}
	{
		DX12_PROF_STAGE_SCOPE(IaNegVerdictProbes);
		if (indexHasCandidates &&
		    !IaHashDefinitelyHasNoCandidate(true, 0, hashes->indexHash))
			return false;
		for (UINT slot = 0; slot < ARRAYSIZE(ia.vertexBuffers); ++slot) {
			if ((vertexSlotMask & (1u << slot)) == 0)
				continue;
			if (!IaHashDefinitelyHasNoCandidate(
					false, slot, hashes->vertexHashes[slot]))
				return false;
		}
	}

	return true;
}


bool DX12ModIaPrefilterCountSensitive()
{
	return gIaPrefilterCountSensitive != 0 ||
		DX12HotPathState::trackRegionHashes.load(std::memory_order_relaxed);
}


void ResolveGraphicsSrvBindings(
	bool needHashes,
	ID3D12GraphicsCommandList *commandList,
	ID3D12Device *cachedDevice,
	std::span<const DX12CurrentShaderResourceBinding> bindings,
	std::vector<DX12ResolvedGraphicsSrvBinding> *resolvedBindings)
{
	if (!resolvedBindings)
		return;
	resolvedBindings->clear();
	if (bindings.empty())
		return;

	resolvedBindings->reserve(bindings.size());
	for (const DX12CurrentShaderResourceBinding &binding : bindings) {
		DX12ResolvedGraphicsSrvBinding resolved;
		resolved.binding = binding;
		if (needHashes) {
			resolved.resourceHash = HashDescriptorBindingResource(binding);
			resolved.descriptorHash = HashDescriptorBinding(commandList, cachedDevice, binding);
		}
		resolvedBindings->push_back(std::move(resolved));
	}
}


DX12GraphicsSrvCacheKey GetGraphicsSrvCacheKey(const DX12SimulateContext &state, bool matchRootBuffers)
{
	return {state.cbvSrvUavHeap, DX12GetDescriptorHeapVersion(state.cbvSrvUavHeap),
		CurrentDescriptorQuerySerial(), DX12GetTextureMatchGeneration(), state.graphicsDescriptorQuerySerial,
		matchRootBuffers ? DX12GetIaHashResolveGeneration() : 0};
}

void FillSyntheticTextureBinding(
	const Bunny::CommandListTarget &target,
	ID3D12Resource *resource,
	DXGI_FORMAT format,
	DX12CurrentShaderResourceBinding *binding)
{
	if (!binding)
		return;
	*binding = DX12CurrentShaderResourceBinding();
	binding->shaderRegister = target.slot;
	binding->registerSpace = 0;
	binding->shaderVisibility = target.stage == Bunny::CommandListShaderStage::Compute ?
		D3D12_SHADER_VISIBILITY_ALL : DX12ShaderStageAccess(target.stage).first;
	if (!resource)
		return;
	binding->hasDescriptor = true;
	binding->rootDescriptor = false;
	binding->descriptor.kind = "SRV";
	binding->descriptor.resource = resource;
	binding->descriptor.hasResourceDesc = true;
	binding->descriptor.resourceDesc = resource->GetDesc();
	binding->descriptor.viewFormat = static_cast<UINT>(format);
}



Microsoft::WRL::ComPtr<ID3D12Resource> DX12AcquireObservedBuffer(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT64 address, DX12BufferResourceSummary &allocation)
{
	Microsoft::WRL::ComPtr<ID3D12Resource> live;
	live.Attach(DX12AcquireUniqueBufferAllocation(address, allocation));
	if (!live)
		return {};
	Microsoft::WRL::ComPtr<ID3D12Device> caller, owner;
	if (!device) {
		if (!list || FAILED(list->GetDevice(IID_PPV_ARGS(&caller))))
			return {};
		device = caller.Get();
	}
	if (FAILED(live->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
		return {};
	return live;
}

float DX12TextureFilterQuery::Observed(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12ComputeResourceRef *assignment, const DX12CustomComputeSession *session, UINT64 generation) const
{
	// Diagnostic bindings may predate a tracking epoch after F10.
	std::vector<DX12CurrentShaderResourceBinding> observed;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	const auto *current = DX12FindObservedBinding(list, target.stage, target.slot, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, state, observed);
	if (!current)
		return Unbound();
	// Keep the observed allocation alive through matching, including replacement
	// validation. A dead descriptor must not be mistaken for a typed null.
	Microsoft::WRL::ComPtr<ID3D12Resource> retained;
	if (current->rootDescriptor) {
		DX12BufferResourceSummary allocation;
		retained = DX12AcquireObservedBuffer(device, list, current->gpuVirtualAddress, allocation);
		if (!retained)
			return Unbound();
	} else {
		const auto &view = current->descriptor;
		if (!current->hasDescriptor || view.kind != DescriptorKind::SRV)
			return Unbound();
		if (view.resource) {
			retained.Attach(DX12AcquireTrackedViewResource(view.resource, view.viewResourceGeneration));
			if (!retained)
				return Unbound();
		}
	}
	// A typed null game descriptor still provides a valid layout for a replacement.
	if (assignment) {
		if (const auto value = AssignedCompute(device, list, *state, *current, *assignment, session, generation))
			return *value;
	}
	if (!retained)
		return Unbound();
	std::vector<DX12ResolvedGraphicsSrvBinding> resolved;
	ResolveGraphicsSrvBindings(!snapshot.textureOverridesByHash.empty(), list, device, {current, 1}, &resolved);
	return Resolved(resolved);
}

float DX12TextureFilterQuery::Resolved(const std::vector<DX12ResolvedGraphicsSrvBinding> &bindings) const
{
	if (bindings.empty())
		return Unbound();

	std::vector<DX12TextureOverrideMatch> matches;
	if (!FindDescriptorTextureOverridesFromResolvedBindings(&snapshot, target, bindings,
		call.VertexCount, call.IndexCount, call.InstanceCount, call.FirstVertex, call.FirstIndex, call.FirstInstance,
		candidateOnly ? nullptr : &matches))
		return 0.0f;
	if (candidateOnly)
		return 1.0f;

	// DX11 processes exact hashes first, then fuzzy rules. Each group orders by priority and section name.
	const auto later = [](const Bunny::TextureOverrideConfig &left, const Bunny::TextureOverrideConfig &right) {
		if (bool(left.dimensions) != bool(right.dimensions))
			return bool(left.dimensions);
		if (left.matchPriority != right.matchPriority)
			return left.matchPriority > right.matchPriority;
		return left.section > right.section;
	};
	const Bunny::TextureOverrideConfig *selected = nullptr;
	for (const auto &match : matches) {
		const auto *config = match.config;
		if (config->filterIndex == migoto::UnsetShaderFilterIndex)
			continue;
		if (!selected || later(*config, *selected))
			selected = config;
	}
	return migoto::MatchedShaderFilterValue(selected ? selected->filterIndex : migoto::UnsetShaderFilterIndex);
}

bool FindDescriptorTextureOverridesFromResolvedBindings(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const Bunny::CommandListTarget &target,
	const std::vector<DX12ResolvedGraphicsSrvBinding> &resolvedBindings,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches)
{
	if (matches)
		matches->clear();
	if (!snapshot || resolvedBindings.empty())
		return false;

	const bool compute = target.stage == Bunny::CommandListShaderStage::Compute;
	if (!HasPotentialResolvedDescriptorPrefilterCandidates(
			*snapshot,
			vertexCount,
			indexCount)) {
		DX12LogResolvedOverrideCheck(
			DX12DescOverrideStage_NoPrefilterCandidates,
			target, &resolvedBindings, 0, false, nullptr);
		return false;
	}

	static thread_local std::vector<uint32_t> tlsAllowedSectionIds;
	CollectResolvedDescriptorPrefilterSectionIds(
		*snapshot,
		vertexCount,
		indexCount,
		&tlsAllowedSectionIds);
	if (tlsAllowedSectionIds.empty()) {
		DX12LogResolvedOverrideCheck(
			DX12DescOverrideStage_NoAllowedSections,
			target, &resolvedBindings, 0, false, nullptr);
		return false;
	}

	std::vector<DX12TextureOverrideMatch> candidates;
	for (const DX12ResolvedGraphicsSrvBinding &resolved : resolvedBindings) {
		if (!DescriptorBindingMatchesTarget(resolved.binding, target))
			continue;
		AppendBindingTextureOverrideCandidates(*snapshot, resolved.binding, target.kind, resolved.resourceHash,
			resolved.descriptorHash, compute, tlsAllowedSectionIds, &candidates);
	}

	const bool found = FilterDescriptorTextureOverrideCandidates(
		candidates,
		vertexCount,
		indexCount,
		instanceCount,
		firstVertex,
		firstIndex,
		firstInstance,
		matches);
	DX12LogResolvedOverrideCheck(
		found ?
			DX12DescOverrideStage_ComputedMatched :
			DX12DescOverrideStage_ComputedNoMatch,
		target, &resolvedBindings, candidates.size(), found, matches);
	return found;
}


void AppendGraphicsSrvTextureOverrideCandidatesForTarget(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const DX12ResolvedGraphicsSrvBinding &resolved,
	const DX12TextureOverrideTargetCacheKey &cacheKey,
	const std::vector<uint32_t> &allowedSectionIds,
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> *matchesByTarget)
{
	if (!snapshot || !matchesByTarget)
		return;
	std::vector<DX12TextureOverrideMatch> &candidates =
		(*matchesByTarget)[cacheKey];
	const bool compute = cacheKey.stage == static_cast<uint32_t>(Bunny::CommandListShaderStage::Compute);
	AppendBindingTextureOverrideCandidates(*snapshot, resolved.binding,
		static_cast<Bunny::CommandListTargetKind>(cacheKey.kind), resolved.resourceHash,
		resolved.descriptorHash, compute, allowedSectionIds, &candidates);
}


void AppendResolvedBindingsToDescriptorTextureOverrideCache(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const std::vector<DX12ResolvedGraphicsSrvBinding> &resolvedBindings,
	Bunny::CommandListTargetKind kind,
	bool compute,
	const std::vector<uint32_t> &allowedSectionIds,
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> *matchesByTarget)
{
	if (!snapshot || !matchesByTarget)
		return;
	for (const DX12ResolvedGraphicsSrvBinding &resolved : resolvedBindings) {
		if (resolved.binding.registerSpace != 0)
			continue;
		if (compute) {
			AppendGraphicsSrvTextureOverrideCandidatesForTarget(
				snapshot,
				resolved,
				DX12TextureOverrideTargetCacheKey{
					static_cast<uint32_t>(kind),
					static_cast<uint32_t>(Bunny::CommandListShaderStage::Compute),
					resolved.binding.shaderRegister
				},
				allowedSectionIds,
				matchesByTarget);
			continue;
		}
		static constexpr Bunny::CommandListShaderStage kGraphicsStages[] = {
			Bunny::CommandListShaderStage::Vertex,
			Bunny::CommandListShaderStage::Hull,
			Bunny::CommandListShaderStage::Domain,
			Bunny::CommandListShaderStage::Geometry,
			Bunny::CommandListShaderStage::Pixel,
		};
		for (const Bunny::CommandListShaderStage stage : kGraphicsStages) {
			const auto vis = DX12ShaderStageAccess(stage).first;
			if (resolved.binding.shaderVisibility == vis ||
				resolved.binding.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL) {
				AppendGraphicsSrvTextureOverrideCandidatesForTarget(
					snapshot,
					resolved,
					DX12TextureOverrideTargetCacheKey{
						static_cast<uint32_t>(kind),
						static_cast<uint32_t>(stage),
						resolved.binding.shaderRegister
					},
					allowedSectionIds,
					matchesByTarget);
			}
		}
	}
}



void FillSyntheticBufferBinding(
	const Bunny::CommandListTarget &target,
	ID3D12Resource *resource,
	const std::string &kind,
	UINT64 viewBytes,
	UINT stride,
	DX12CurrentShaderResourceBinding *binding,
	DXGI_FORMAT format)
{
	if (!binding)
		return;
	*binding = DX12CurrentShaderResourceBinding();
	binding->shaderRegister = target.slot;
	binding->registerSpace = 0;
	binding->shaderVisibility = target.stage == Bunny::CommandListShaderStage::Compute ?
		D3D12_SHADER_VISIBILITY_ALL : DX12ShaderStageAccess(target.stage).first;
	if (!resource)
		return;
	binding->hasDescriptor = true;
	binding->rootDescriptor = false;
	binding->descriptor.kind = kind;
	binding->descriptor.resource = resource;
	binding->descriptor.hasResourceDesc = true;
	binding->descriptor.resourceDesc.Dimension =
		D3D12_RESOURCE_DIMENSION_BUFFER;
	binding->descriptor.resourceDesc.Width = resource->GetDesc().Width;
	binding->descriptor.resourceDesc.Height = 1;
	binding->descriptor.resourceDesc.DepthOrArraySize = 1;
	binding->descriptor.resourceDesc.MipLevels = 1;
	binding->descriptor.resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
	binding->descriptor.resourceDesc.SampleDesc.Count = 1;
	binding->descriptor.resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	binding->descriptor.gpuVirtualAddress = resource->GetGPUVirtualAddress();
	binding->descriptor.viewSize = viewBytes;
	binding->descriptor.bufferViewOffset = 0;
	binding->descriptor.bufferViewBytes = viewBytes;
	binding->descriptor.viewFormat = static_cast<UINT>(format);
	binding->descriptor.structureByteStride = format == DXGI_FORMAT_UNKNOWN ? stride : 0;
	if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
		binding->descriptor.viewDimension = 0;
		binding->descriptor.cbvSize = static_cast<UINT>(
			(std::min)(viewBytes, static_cast<UINT64>(UINT_MAX)));
	} else if (target.kind == Bunny::CommandListTargetKind::ShaderResource) {
		binding->descriptor.viewDimension = D3D12_SRV_DIMENSION_BUFFER;
		binding->descriptor.firstElement = 0;
		binding->descriptor.numElements = stride ?
			static_cast<UINT>((std::min)(
				viewBytes / stride,
				static_cast<UINT64>(UINT_MAX))) : 0;
	} else if (target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		binding->descriptor.viewDimension = D3D12_UAV_DIMENSION_BUFFER;
		binding->descriptor.firstElement = 0;
		binding->descriptor.numElements = stride ?
			static_cast<UINT>((std::min)(
				viewBytes / stride,
				static_cast<UINT64>(UINT_MAX))) : 0;
	}
}


DX12ResolvedGraphicsSrvBinding ResolveTextureViewBinding(const Bunny::CommandListTarget &target, const DX12TextureView &view)
{
	DX12ResolvedGraphicsSrvBinding resolved;
	FillSyntheticTextureBinding(target, view.resource.Get(), view.desc.Format, &resolved.binding);
	if (view.resource)
		DX12TryGetTextureHash(view.resource.Get(), &resolved.resourceHash);
	resolved.descriptorHash = resolved.resourceHash;
	return resolved;
}

bool BuildResolvedDescriptorBindingsForResourceOverride(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListTarget &target,
	const std::wstring &resourceName,
	DX12AssignedDescriptor &assigned, std::wstring *selectedName, bool resolvedName)
{
	assigned = {};
	if (!device || !commandList || resourceName.empty())
		return false;

	if (target.kind == Bunny::CommandListTargetKind::ShaderResource) {
		DX12MarkStage("drawsrv_resolve");
		// The texture loader flushes its cold-load and failure events. Cache
		// hits share the buffered draw diagnostics during a debug session.
		DX12_LOG_DEBUG("DX12DrawSrvReplacement", "stage=resolve_enter,resource=%S", resourceName.c_str());
		const auto view = DX12DdsTextureLoadUtils::LoadDrawTextureView(device, commandList, resourceName, selectedName, resolvedName);
		DX12MarkStage("drawsrv_resolved");
		DX12_LOG_DEBUG("DX12DrawSrvReplacement", "stage=resolve_done,resource=%S,ok=%d",
			resourceName.c_str(), view ? 1 : 0);
		if (view) {
			assigned.texture = view;
			assigned.bindings.push_back(ResolveTextureViewBinding(target, *view));
			return true;
		}
	}

	const auto resource = EnsureLoadedResourceForPreSkin(device, resourceName);
	if (!resource)
		return false;
	UINT stride = resource->stride ? resource->stride : 4;
	ID3D12Resource *bindingResource = resource->resource;
	UINT64 viewBytes = resource->byteWidth;
	SIZE_T cpuHandle = 0;
	const DXGI_FORMAT viewFormat = target.stage == Bunny::CommandListShaderStage::Compute &&
		target.kind != Bunny::CommandListTargetKind::ConstantBuffer ?
		resource->format : DXGI_FORMAT_UNKNOWN;
	std::string kind(DescriptorKind::SRV);

	if (target.kind == Bunny::CommandListTargetKind::ShaderResource) {
		auto &srv = assigned.srv;
		if (!EnsureResourceSrvLocked(device, resource.Get(), stride, 0, viewFormat, &srv))
			return false;
		bindingResource = srv.resource.Get();
		viewBytes = UINT64(srv.elements) * srv.stride;
		stride = srv.stride;
		cpuHandle = srv.cpu.ptr;
	} else if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
		kind = std::string(DescriptorKind::CBV);
	} else if (target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		if (!EnsureResourceUavLocked(device, commandList, resource.Get(), stride, 0, true, nullptr, viewFormat))
			return false;
		bindingResource = resource->uavResource ? resource->uavResource : resource->resource;
		viewBytes = resource->uavByteWidth ? resource->uavByteWidth : resource->byteWidth;
		stride = resource->uavStride;
		cpuHandle = resource->uavCpu.ptr;
		kind = std::string(DescriptorKind::UAV);
	} else {
		return false;
	}

	if (!bindingResource || !viewBytes)
		return false;

	DX12ResolvedGraphicsSrvBinding synthetic;
	FillSyntheticBufferBinding(
		target,
		bindingResource,
		kind,
		viewBytes,
		stride,
		&synthetic.binding,
		viewFormat);
	synthetic.binding.descriptor.cpuHandle = cpuHandle;
	synthetic.resourceHash = HashDescriptorBindingResource(synthetic.binding);
	synthetic.descriptorHash =
		HashDescriptorBinding(commandList, device, synthetic.binding);
	assigned.bindings.push_back(std::move(synthetic));
	return true;
}

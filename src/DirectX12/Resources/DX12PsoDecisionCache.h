// Pre-skin output-resize identity and PSO decision caches.
// Split from DX12Resources.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12PreSkinBindingCache.h"

class DX12PreSkinOutputResizeCacheIdentity
{
public:
	std::uintptr_t originalResource = 0;
	std::uint64_t requiredByteWidth = 0;
	std::uint32_t stride = 0;
	std::uint32_t ringSlot = 0;

	bool operator==(const DX12PreSkinOutputResizeCacheIdentity &rhs) const
	{
		return originalResource == rhs.originalResource &&
			requiredByteWidth == rhs.requiredByteWidth &&
			stride == rhs.stride &&
			ringSlot == rhs.ringSlot;
	}

	bool operator!=(const DX12PreSkinOutputResizeCacheIdentity &rhs) const
	{
		return !(*this == rhs);
	}

	bool operator<(const DX12PreSkinOutputResizeCacheIdentity &rhs) const
	{
		if (originalResource != rhs.originalResource)
			return originalResource < rhs.originalResource;
		if (requiredByteWidth != rhs.requiredByteWidth)
			return requiredByteWidth < rhs.requiredByteWidth;
		if (stride != rhs.stride)
			return stride < rhs.stride;
		return ringSlot < rhs.ringSlot;
	}
};


class DX12PsoDecisionCacheDispatchKey
{
public:
	ID3D12PipelineState *pipelineState = nullptr;
	UINT64 reloadGeneration = 0;
	bool activeShaderOverrides = false;
	bool activePreSkinProbe = false;

	bool operator==(const DX12PsoDecisionCacheDispatchKey &other) const
	{
		return pipelineState == other.pipelineState &&
			reloadGeneration == other.reloadGeneration &&
			activeShaderOverrides == other.activeShaderOverrides &&
			activePreSkinProbe == other.activePreSkinProbe;
	}
};

class DX12PsoDecisionCacheDispatchKeyHash
{
public:
	size_t operator()(const DX12PsoDecisionCacheDispatchKey &key) const
	{
		size_t hash = reinterpret_cast<size_t>(key.pipelineState);
		hash ^= key.reloadGeneration + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.activeShaderOverrides) * 0xff51afd7ed558ccdull;
		hash ^= static_cast<size_t>(key.activePreSkinProbe) * 0xc4ceb9fe1a85ec53ull;
		return hash;
	}
};

class DX12PsoDecisionCacheDrawKey
{
public:
	ID3D12PipelineState *pipelineState = nullptr;
	UINT64 reloadGeneration = 0;
	bool activeShaderOverrides = false;
	unsigned explicitStages = 0;

	bool operator==(const DX12PsoDecisionCacheDrawKey &other) const
	{
		return pipelineState == other.pipelineState &&
			reloadGeneration == other.reloadGeneration &&
			activeShaderOverrides == other.activeShaderOverrides && explicitStages == other.explicitStages;
	}
};

class DX12PsoDecisionCacheDrawKeyHash
{
public:
	size_t operator()(const DX12PsoDecisionCacheDrawKey &key) const
	{
		size_t hash = reinterpret_cast<size_t>(key.pipelineState);
		hash ^= key.reloadGeneration + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.activeShaderOverrides) * 0xff51afd7ed558ccdull;
		return hash ^ (static_cast<size_t>(key.explicitStages) * 0x9e3779b9u);
	}
};

class DX12PsoDecisionCacheDispatchEntry
{
public:
	DX12CompiledDispatchDecision decision;
};

class DX12PsoDecisionCacheDrawEntry
{
public:
	DX12CompiledDrawDecision decision;
};

class DX12PsoDecisionCacheUtils
{
public:
	// Decisions are immutable for a reload generation. Command-list recording is
	// already thread-affine, so a process-wide LRU only serialized otherwise
	// independent recording threads on every draw/dispatch cache hit. Keep the
	// resident PSO decisions in thread-local generation arenas instead: reads are
	// lock-free and a generation change discards the complete arena in O(1).
	inline static thread_local UINT64 ReloadGeneration = 0;
	inline static thread_local UINT64 retirementVersion = 0;
	static constexpr UINT64 CacheFormatVersionCurrent = 5;
	inline static thread_local UINT64 CacheFormatVersion = 0;
	static constexpr size_t InitialEntriesPerKind = 4096;
	inline static thread_local size_t DispatchGrowthBudget = InitialEntriesPerKind;
	inline static thread_local size_t DrawGrowthBudget = InitialEntriesPerKind;
	static constexpr size_t DrawFastSlotsCount = 512;
	static constexpr size_t DispatchFastSlotsCount = 128;
	struct DrawFastSlot
	{
		ID3D12PipelineState *pipelineState = nullptr;
		UINT64 reloadGeneration = 0;
		unsigned explicitStages = 0;
		bool activeShaderOverrides = false;
		const DX12CompiledDrawDecision *entry = nullptr;
	};
	struct DispatchFastSlot
	{
		ID3D12PipelineState *pipelineState = nullptr;
		UINT64 reloadGeneration = 0;
		bool activeShaderOverrides = false;
		bool activePreSkinProbe = false;
		const DX12CompiledDispatchDecision *entry = nullptr;
	};
	inline static thread_local std::array<DrawFastSlot, DrawFastSlotsCount> DrawFastSlots{};
	inline static thread_local std::array<DispatchFastSlot, DispatchFastSlotsCount> DispatchFastSlots{};
	inline static thread_local std::unordered_map<
		DX12PsoDecisionCacheDispatchKey,
		DX12PsoDecisionCacheDispatchEntry,
		DX12PsoDecisionCacheDispatchKeyHash> DispatchEntries;
	inline static thread_local std::unordered_map<
		DX12PsoDecisionCacheDrawKey,
		DX12PsoDecisionCacheDrawEntry,
		DX12PsoDecisionCacheDrawKeyHash> DrawEntries;

	static size_t FastPsoSlot(ID3D12PipelineState *pso, size_t mask)
	{
		const uintptr_t addr = reinterpret_cast<uintptr_t>(pso) >> 4;
		return static_cast<size_t>(addr ^ (addr >> 9)) & mask;
	}

	static void ClearIfReloadChanged(UINT64 reloadGeneration)
	{
		const UINT64 retired = DX12PipelineRetirementVersion();
		if (retirementVersion != retired || DX12PsoDecisionCacheUtils::ReloadGeneration != reloadGeneration ||
			DX12PsoDecisionCacheUtils::CacheFormatVersion !=
				CacheFormatVersionCurrent) {
			retirementVersion = retired;
			DX12PsoDecisionCacheUtils::ReloadGeneration = reloadGeneration;
			DX12PsoDecisionCacheUtils::CacheFormatVersion =
				CacheFormatVersionCurrent;
			DX12PsoDecisionCacheUtils::DispatchEntries.clear();
			DX12PsoDecisionCacheUtils::DrawEntries.clear();
			DX12PsoDecisionCacheUtils::DrawFastSlots.fill({});
			DX12PsoDecisionCacheUtils::DispatchFastSlots.fill({});
		}
	}

	static const DX12CompiledDispatchDecision *TryLoadDispatchPtr(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		bool activeShaderOverrides,
		bool activePreSkinProbe)
	{
		DispatchFastSlot &fast = DispatchFastSlots[FastPsoSlot(pipelineState, DispatchFastSlotsCount - 1)];
		if (fast.entry && fast.pipelineState == pipelineState &&
			fast.reloadGeneration == reloadGeneration &&
			fast.activeShaderOverrides == activeShaderOverrides &&
			fast.activePreSkinProbe == activePreSkinProbe)
			return fast.entry;

		DX12PsoDecisionCacheDispatchKey key;
		key.pipelineState = pipelineState;
		key.reloadGeneration = reloadGeneration;
		key.activeShaderOverrides = activeShaderOverrides;
		key.activePreSkinProbe = activePreSkinProbe;

		auto it = DX12PsoDecisionCacheUtils::DispatchEntries.find(key);
		if (it != DX12PsoDecisionCacheUtils::DispatchEntries.end()) {
			fast = {pipelineState, reloadGeneration, activeShaderOverrides, activePreSkinProbe, &it->second.decision};
			return &it->second.decision;
		}
		return nullptr;
	}

	static bool TryLoadDispatch(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		bool activeShaderOverrides,
		bool activePreSkinProbe,
		DX12CompiledDispatchDecision *decision)
	{
		if (!decision)
			return false;
		if (const auto *found = TryLoadDispatchPtr(
				pipelineState, reloadGeneration, activeShaderOverrides, activePreSkinProbe)) {
			*decision = *found;
			return true;
		}
		return false;
	}

	static void StoreDispatch(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		bool activeShaderOverrides,
		bool activePreSkinProbe,
		const DX12CompiledDispatchDecision &decision)
	{
		DX12PsoDecisionCacheDispatchKey key;
		key.pipelineState = pipelineState;
		key.reloadGeneration = reloadGeneration;
		key.activeShaderOverrides = activeShaderOverrides;
		key.activePreSkinProbe = activePreSkinProbe;

		if (DX12PsoDecisionCacheUtils::DispatchEntries.find(key) ==
				DX12PsoDecisionCacheUtils::DispatchEntries.end()) {
			const size_t before = DX12PsoDecisionCacheUtils::DispatchEntries.size();
			DX12FeatureCacheGrowthUtils::EnsureBudget(
				&DX12PsoDecisionCacheUtils::DispatchGrowthBudget,
				&DX12PsoDecisionCacheUtils::DispatchEntries,
				before + 1);
			if (DX12PsoDecisionCacheUtils::DispatchEntries.size() < before)
				DX12PsoDecisionCacheUtils::DispatchFastSlots.fill({});
		}
		DX12PsoDecisionCacheDispatchEntry &entry =
			DX12PsoDecisionCacheUtils::DispatchEntries[key];
		entry.decision = decision;
		DispatchFastSlots[FastPsoSlot(pipelineState, DispatchFastSlotsCount - 1)] = {
			pipelineState, reloadGeneration, activeShaderOverrides, activePreSkinProbe, &entry.decision};
	}

	static const DX12CompiledDrawDecision *TryLoadDrawPtr(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		bool activeShaderOverrides,
		unsigned explicitStages)
	{
		DrawFastSlot &fast = DrawFastSlots[FastPsoSlot(pipelineState, DrawFastSlotsCount - 1)];
		if (fast.entry && fast.pipelineState == pipelineState &&
			fast.reloadGeneration == reloadGeneration &&
			fast.activeShaderOverrides == activeShaderOverrides &&
			fast.explicitStages == explicitStages)
			return fast.entry;

		DX12PsoDecisionCacheDrawKey key;
		key.pipelineState = pipelineState;
		key.reloadGeneration = reloadGeneration;
		key.activeShaderOverrides = activeShaderOverrides;
		key.explicitStages = explicitStages;

		auto it = DX12PsoDecisionCacheUtils::DrawEntries.find(key);
		if (it != DX12PsoDecisionCacheUtils::DrawEntries.end()) {
			fast = {pipelineState, reloadGeneration, explicitStages, activeShaderOverrides, &it->second.decision};
			return &it->second.decision;
		}
		return nullptr;
	}

	static bool TryLoadDraw(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		bool activeShaderOverrides,
		unsigned explicitStages,
		DX12CompiledDrawDecision *decision)
	{
		if (!decision)
			return false;
		if (const auto *found = TryLoadDrawPtr(
				pipelineState, reloadGeneration, activeShaderOverrides, explicitStages)) {
			*decision = *found;
			return true;
		}
		return false;
	}

	static void StoreDraw(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		bool activeShaderOverrides,
		unsigned explicitStages,
		const DX12CompiledDrawDecision &decision)
	{
		DX12PsoDecisionCacheDrawKey key;
		key.pipelineState = pipelineState;
		key.reloadGeneration = reloadGeneration;
		key.activeShaderOverrides = activeShaderOverrides;
		key.explicitStages = explicitStages;

		if (DX12PsoDecisionCacheUtils::DrawEntries.find(key) ==
				DX12PsoDecisionCacheUtils::DrawEntries.end()) {
			const size_t before = DX12PsoDecisionCacheUtils::DrawEntries.size();
			DX12FeatureCacheGrowthUtils::EnsureBudget(
				&DX12PsoDecisionCacheUtils::DrawGrowthBudget,
				&DX12PsoDecisionCacheUtils::DrawEntries,
				before + 1);
			if (DX12PsoDecisionCacheUtils::DrawEntries.size() < before)
				DX12PsoDecisionCacheUtils::DrawFastSlots.fill({});
		}
		DX12PsoDecisionCacheDrawEntry &entry =
			DX12PsoDecisionCacheUtils::DrawEntries[key];
		entry.decision = decision;
		DrawFastSlots[FastPsoSlot(pipelineState, DrawFastSlotsCount - 1)] = {
			pipelineState, reloadGeneration, explicitStages, activeShaderOverrides, &entry.decision};
	}
};


// DX12RuntimeControl schedules and runs the deferred initial mod load.
// The definitions live in ModRuntime/DX12ModRuntimeLoad.cpp.
extern void DX12ModScheduleInitialLoad(const wchar_t *configPath,
	std::optional<int> configInitDelaySeconds = std::nullopt, bool skipEarlyIncludes = true);
extern void DX12ModMaybeRunDeferredInitialLoad();


// Pre-skin output-resize identity and PSO decision caches.
// Split from DX12Resources.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12PreSkinBindingCache.h"

// Lock-free retired-PSO ring reader implemented in ModRuntime/DX12PipelineLifetime.cpp.
extern bool DX12TryReadRetiredPipelinesSince(
	UINT64 sinceVersion,
	UINT64 currentVersion,
	ID3D12PipelineState **outPipelines,
	size_t maxCount,
	size_t *outCount);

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
	// Flat, generation-reused open-addressed hash table for thread-local PSO
	// decisions. Replaces std::unordered_map so steady-state updates, selective
	// retirement evictions, and full clears never allocate or free per-entry
	// _List_node heap blocks (eliminates std::_Alloc_construct_ptr and
	// RtlFreeHeap churn).
	template <class Key, class KeyHash, class Decision, size_t InitialCapacity>
	class FlatDecisionTable
	{
	public:
		struct Slot
		{
			Key key{};
			Decision decision{};
			UINT32 generation = 0;
		};

		bool Empty() const noexcept { return mCount == 0; }
		size_t Size() const noexcept { return mCount; }

		const Decision *Find(const Key &key) const noexcept
		{
			if (mCount == 0 || mSlots.empty())
				return nullptr;
			const size_t mask = mSlots.size() - 1;
			size_t idx = KeyHash{}(key) & mask;
			while (mSlots[idx].generation == mGeneration) {
				if (mSlots[idx].key == key)
					return &mSlots[idx].decision;
				idx = (idx + 1) & mask;
			}
			return nullptr;
		}

		const Decision *InsertOrAssign(const Key &key, const Decision &decision, bool &grewOut)
		{
			grewOut = false;
			if (mSlots.empty()) {
				mSlots.resize(InitialCapacity);
				grewOut = true;
			}
			size_t mask = mSlots.size() - 1;
			size_t idx = KeyHash{}(key) & mask;
			while (mSlots[idx].generation == mGeneration) {
				if (mSlots[idx].key == key) {
					mSlots[idx].decision = decision;
					return &mSlots[idx].decision;
				}
				idx = (idx + 1) & mask;
			}
			if ((mCount + 1) * 10 > mSlots.size() * 7) {
				Grow(mSlots.size() * 2);
				grewOut = true;
				mask = mSlots.size() - 1;
				idx = KeyHash{}(key) & mask;
				while (mSlots[idx].generation == mGeneration)
					idx = (idx + 1) & mask;
			}
			mSlots[idx].key = key;
			mSlots[idx].decision = decision;
			mSlots[idx].generation = mGeneration;
			++mCount;
			return &mSlots[idx].decision;
		}

		bool Erase(const Key &key) noexcept
		{
			if (mCount == 0 || mSlots.empty())
				return false;
			const size_t mask = mSlots.size() - 1;
			size_t idx = KeyHash{}(key) & mask;
			while (mSlots[idx].generation == mGeneration) {
				if (mSlots[idx].key == key) {
					size_t hole = idx;
					size_t cur = (hole + 1) & mask;
					while (mSlots[cur].generation == mGeneration) {
						const size_t ideal = KeyHash{}(mSlots[cur].key) & mask;
						const size_t distCur = (cur - ideal) & mask;
						const size_t distHole = (hole - ideal) & mask;
						if (distHole < distCur) {
							mSlots[hole] = std::move(mSlots[cur]);
							hole = cur;
						}
						cur = (cur + 1) & mask;
					}
					mSlots[hole].decision.Reset();
					mSlots[hole].generation = 0;
					--mCount;
					return true;
				}
				idx = (idx + 1) & mask;
			}
			return false;
		}

		bool EraseByPipelines(
			ID3D12PipelineState *const *retiredPipelines, size_t retiredCount)
		{
			if (mCount == 0 || mSlots.empty() || !retiredCount)
				return false;
			std::vector<Key> toErase;
			for (const Slot &slot : mSlots) {
				if (slot.generation != mGeneration)
					continue;
				for (size_t i = 0; i < retiredCount; ++i) {
					if (slot.key.pipelineState == retiredPipelines[i]) {
						toErase.push_back(slot.key);
						break;
					}
				}
			}
			bool erasedAny = false;
			for (const Key &k : toErase)
				erasedAny = Erase(k) || erasedAny;
			return erasedAny;
		}

		void Clear() noexcept
		{
			if (mCount == 0)
				return;
			for (Slot &slot : mSlots) {
				if (slot.generation == mGeneration) {
					// Release shared_ptr references (e.g. old config plans on
					// reload) while preserving backing slot & plan capacities.
					slot.decision.Reset();
				}
			}
			mCount = 0;
			++mGeneration;
			if (mGeneration == 0) {
				for (Slot &slot : mSlots)
					slot.generation = 0;
				mGeneration = 1;
			}
		}

	private:
		void Grow(size_t newCapacity)
		{
			std::vector<Slot> next(newCapacity);
			const size_t nextMask = newCapacity - 1;
			for (Slot &slot : mSlots) {
				if (slot.generation != mGeneration)
					continue;
				size_t idx = KeyHash{}(slot.key) & nextMask;
				while (next[idx].generation == 1)
					idx = (idx + 1) & nextMask;
				next[idx].key = slot.key;
				next[idx].decision = std::move(slot.decision);
				next[idx].generation = 1;
			}
			mSlots.swap(next);
			mGeneration = 1;
		}

		std::vector<Slot> mSlots;
		size_t mCount = 0;
		UINT32 mGeneration = 1;
	};

	// Decisions are immutable for a reload generation. Command-list recording is
	// already thread-affine, so a process-wide LRU only serialized otherwise
	// independent recording threads on every draw/dispatch cache hit. Keep the
	// resident PSO decisions in thread-local generation arenas instead: reads are
	// lock-free and a generation change discards the complete arena in O(1).
	inline static thread_local UINT64 ReloadGeneration = 0;
	inline static thread_local UINT64 retirementVersion = 0;
	static constexpr UINT64 CacheFormatVersionCurrent = 5;
	inline static thread_local UINT64 CacheFormatVersion = 0;
	static constexpr size_t InitialDispatchCapacity = 512;
	static constexpr size_t InitialDrawCapacity = 2048;
	static constexpr size_t RetiredSelectiveEvictLimit = 64;
	inline static thread_local bool DrawHasNonZeroExplicitStages = false;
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
	inline static thread_local FlatDecisionTable<
		DX12PsoDecisionCacheDispatchKey,
		DX12PsoDecisionCacheDispatchKeyHash,
		DX12CompiledDispatchDecision,
		InitialDispatchCapacity> DispatchEntries;
	inline static thread_local FlatDecisionTable<
		DX12PsoDecisionCacheDrawKey,
		DX12PsoDecisionCacheDrawKeyHash,
		DX12CompiledDrawDecision,
		InitialDrawCapacity> DrawEntries;

	static size_t FastPsoSlot(ID3D12PipelineState *pso, size_t mask)
	{
		const uintptr_t addr = reinterpret_cast<uintptr_t>(pso) >> 4;
		return static_cast<size_t>(addr ^ (addr >> 9)) & mask;
	}

	static void EvictRetiredPipelines(
		ID3D12PipelineState *const *retiredPipelines,
		size_t retiredCount,
		UINT64 reloadGeneration)
	{
		for (size_t i = 0; i < retiredCount; ++i) {
			ID3D12PipelineState *pso = retiredPipelines[i];
			DispatchFastSlot &dispatchFast =
				DispatchFastSlots[FastPsoSlot(pso, DispatchFastSlotsCount - 1)];
			if (dispatchFast.pipelineState == pso)
				dispatchFast = {};
			DrawFastSlot &drawFast =
				DrawFastSlots[FastPsoSlot(pso, DrawFastSlotsCount - 1)];
			if (drawFast.pipelineState == pso)
				drawFast = {};
		}
		if (!DispatchEntries.Empty()) {
			bool erasedAnyDispatch = false;
			for (size_t i = 0; i < retiredCount; ++i) {
				ID3D12PipelineState *pso = retiredPipelines[i];
				for (int shaderOv = 0; shaderOv < 2; ++shaderOv) {
					for (int preSkin = 0; preSkin < 2; ++preSkin) {
						DX12PsoDecisionCacheDispatchKey key;
						key.pipelineState = pso;
						key.reloadGeneration = reloadGeneration;
						key.activeShaderOverrides = shaderOv != 0;
						key.activePreSkinProbe = preSkin != 0;
						if (DispatchEntries.Erase(key))
							erasedAnyDispatch = true;
					}
				}
			}
			// Backward-shift deletion can relocate neighbor slots; drop cached
			// fast-slot pointers only when an entry was actually erased.
			if (erasedAnyDispatch)
				DispatchFastSlots.fill({});
		}
		if (!DrawEntries.Empty()) {
			bool erasedAnyDraw = false;
			if (!DrawHasNonZeroExplicitStages) {
				for (size_t i = 0; i < retiredCount; ++i) {
					ID3D12PipelineState *pso = retiredPipelines[i];
					for (int shaderOv = 0; shaderOv < 2; ++shaderOv) {
						DX12PsoDecisionCacheDrawKey key;
						key.pipelineState = pso;
						key.reloadGeneration = reloadGeneration;
						key.activeShaderOverrides = shaderOv != 0;
						key.explicitStages = 0;
						if (DrawEntries.Erase(key))
							erasedAnyDraw = true;
					}
				}
			} else {
				erasedAnyDraw = DrawEntries.EraseByPipelines(retiredPipelines, retiredCount);
			}
			if (erasedAnyDraw)
				DrawFastSlots.fill({});
		}
	}

	static void ClearIfReloadChanged(UINT64 reloadGeneration)
	{
		const UINT64 retired = DX12PipelineRetirementVersion();
		if (retirementVersion == retired &&
			DX12PsoDecisionCacheUtils::ReloadGeneration == reloadGeneration &&
			DX12PsoDecisionCacheUtils::CacheFormatVersion ==
				CacheFormatVersionCurrent) {
			return;
		}
		if (retirementVersion == 0 && DispatchEntries.Empty() && DrawEntries.Empty()) {
			retirementVersion = retired;
			DX12PsoDecisionCacheUtils::ReloadGeneration = reloadGeneration;
			DX12PsoDecisionCacheUtils::CacheFormatVersion = CacheFormatVersionCurrent;
			return;
		}
		if (DX12PsoDecisionCacheUtils::ReloadGeneration == reloadGeneration &&
			DX12PsoDecisionCacheUtils::CacheFormatVersion ==
				CacheFormatVersionCurrent &&
			retirementVersion != 0 &&
			retired > retirementVersion &&
			(retired - retirementVersion) <= RetiredSelectiveEvictLimit) {
			ID3D12PipelineState *retiredPipelines[RetiredSelectiveEvictLimit];
			size_t retiredCount = 0;
			if (DX12TryReadRetiredPipelinesSince(
					retirementVersion,
					retired,
					retiredPipelines,
					RetiredSelectiveEvictLimit,
					&retiredCount)) {
				EvictRetiredPipelines(retiredPipelines, retiredCount, reloadGeneration);
				retirementVersion = retired;
				return;
			}
		}
		retirementVersion = retired;
		DX12PsoDecisionCacheUtils::ReloadGeneration = reloadGeneration;
		DX12PsoDecisionCacheUtils::CacheFormatVersion =
			CacheFormatVersionCurrent;
		DX12PsoDecisionCacheUtils::DrawHasNonZeroExplicitStages = false;
		DX12PsoDecisionCacheUtils::DispatchEntries.Clear();
		DX12PsoDecisionCacheUtils::DrawEntries.Clear();
		DX12PsoDecisionCacheUtils::DrawFastSlots.fill({});
		DX12PsoDecisionCacheUtils::DispatchFastSlots.fill({});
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

		if (const DX12CompiledDispatchDecision *found =
				DX12PsoDecisionCacheUtils::DispatchEntries.Find(key)) {
			fast = {pipelineState, reloadGeneration, activeShaderOverrides, activePreSkinProbe, found};
			return found;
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

		bool grew = false;
		const DX12CompiledDispatchDecision *stored =
			DX12PsoDecisionCacheUtils::DispatchEntries.InsertOrAssign(key, decision, grew);
		if (grew)
			DX12PsoDecisionCacheUtils::DispatchFastSlots.fill({});
		DispatchFastSlots[FastPsoSlot(pipelineState, DispatchFastSlotsCount - 1)] = {
			pipelineState, reloadGeneration, activeShaderOverrides, activePreSkinProbe, stored};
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

		if (const DX12CompiledDrawDecision *found =
				DX12PsoDecisionCacheUtils::DrawEntries.Find(key)) {
			fast = {pipelineState, reloadGeneration, explicitStages, activeShaderOverrides, found};
			return found;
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

		if (explicitStages != 0)
			DX12PsoDecisionCacheUtils::DrawHasNonZeroExplicitStages = true;
		bool grew = false;
		const DX12CompiledDrawDecision *stored =
			DX12PsoDecisionCacheUtils::DrawEntries.InsertOrAssign(key, decision, grew);
		if (grew)
			DX12PsoDecisionCacheUtils::DrawFastSlots.fill({});
		DrawFastSlots[FastPsoSlot(pipelineState, DrawFastSlotsCount - 1)] = {
			pipelineState, reloadGeneration, explicitStages, activeShaderOverrides, stored};
	}
};


// DX12RuntimeControl schedules and runs the deferred initial mod load.
// The definitions live in ModRuntime/DX12ModRuntimeLoad.cpp.
extern void DX12ModScheduleInitialLoad(const wchar_t *configPath,
	std::optional<int> configInitDelaySeconds = std::nullopt, bool skipEarlyIncludes = true);
extern void DX12ModMaybeRunDeferredInitialLoad();


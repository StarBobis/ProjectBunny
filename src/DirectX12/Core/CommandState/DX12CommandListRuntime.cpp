// DX12CommandListRuntime: per-list runtime state, binding resolution and lifecycle.
// Split from DX12CommandLists.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12CustomCompute.h"
#include "Core/DX12DirectDrawConfig.h"
#include "Core/DX12RecordingVariants.h"
#include <d3d12.h>
#include <bit>
#include <unordered_set>



// DX12CommandListRuntime static state
DX12CommandListRuntimeShard DX12CommandListRuntime::Shards[DX12CommandListRuntime::kRuntimeShardCount];
volatile UINT64 DX12CommandListRuntime::TrackingGenerationValue = 1;
thread_local DX12CommandListRuntimeTlsCache DX12CommandListRuntime::Tls;

namespace {

// 256-slot direct-mapped + 1-hot-slot TLS cache for commandList -> DX12SimulateContext*.
// Keyed by gStatePtrCacheVersion which only bumps on RegisterDirectState /
// UnregisterDirectState / Unregister (never on Reset or TrackingGenerationValue),
// so multi-buffered command-list pools (>16 lists per thread) never fall back to
// AcquireSRWLockShared(&shard.lock) + shard.directStates.find(commandList).
std::atomic<UINT64> gStatePtrCacheVersion{1};

struct FastStatePtrEntry
{
	ID3D12GraphicsCommandList *commandList = nullptr;
	DX12SimulateContext *state = nullptr;
	UINT64 version = 0;
};

struct FastStatePtrTlsCache
{
	static constexpr size_t kSlots = 256;
	static constexpr size_t kMask = kSlots - 1;
	ID3D12GraphicsCommandList *hotList = nullptr;
	DX12SimulateContext *hotState = nullptr;
	UINT64 hotVersion = 0;
	std::array<FastStatePtrEntry, kSlots> slots{};

	static size_t SlotFor(ID3D12GraphicsCommandList *list) noexcept
	{
		const uintptr_t addr = reinterpret_cast<uintptr_t>(list) >> 6;
		return static_cast<size_t>(addr ^ (addr >> 8)) & kMask;
	}

	DX12SimulateContext *Find(ID3D12GraphicsCommandList *list, UINT64 ver) noexcept
	{
		if (hotList == list && hotVersion == ver)
			return hotState;
		const FastStatePtrEntry &e = slots[SlotFor(list)];
		if (e.commandList == list && e.version == ver) {
			hotList = list;
			hotState = e.state;
			hotVersion = ver;
			return e.state;
		}
		return nullptr;
	}

	void Insert(ID3D12GraphicsCommandList *list, DX12SimulateContext *state, UINT64 ver) noexcept
	{
		hotList = list;
		hotState = state;
		hotVersion = ver;
		slots[SlotFor(list)] = {list, state, ver};
	}

	void Invalidate(ID3D12GraphicsCommandList *list) noexcept
	{
		if (hotList == list) {
			hotList = nullptr;
			hotState = nullptr;
			hotVersion = 0;
		}
		FastStatePtrEntry &e = slots[SlotFor(list)];
		if (e.commandList == list) {
			e.commandList = nullptr;
			e.state = nullptr;
			e.version = 0;
		}
	}
};

thread_local FastStatePtrTlsCache gFastStatePtrTls;

} // namespace


void DX12CommandListRuntime::RegisterDirectState(
	ID3D12GraphicsCommandList *commandList, DX12SimulateContext *state)
{
	if (!commandList || !state)
		return;

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	shard.directStates[commandList] = state;
	ReleaseSRWLockExclusive(&shard.lock);
	gStatePtrCacheVersion.fetch_add(1, std::memory_order_release);
	gFastStatePtrTls.Invalidate(commandList);
	DX12CommandListRuntime::TlsInvalidateIfMatch(commandList);
}

void DX12CommandListRuntime::UnregisterDirectState(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	auto it = shard.directStates.find(commandList);
	if (it != shard.directStates.end()) {
		DX12SimulateContext *state = it->second;
		if (state && state->commandListIdentity) {
			state->commandListIdentity->Release();
			state->commandListIdentity = nullptr;
		}
		shard.directStates.erase(it);
	}
	ReleaseSRWLockExclusive(&shard.lock);
	gStatePtrCacheVersion.fetch_add(1, std::memory_order_release);
	gFastStatePtrTls.Invalidate(commandList);
	DX12CommandListRuntime::TlsInvalidateIfMatch(commandList);
}


IUnknown *DX12CommandListRuntime::GetCommandListIdentity(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return nullptr;

	if (DX12SimulateContext *fastState = DX12CommandListRuntime::GetStatePtrFast(commandList)) {
		if (IUnknown *identity = fastState->commandListIdentity)
			return identity;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	DX12SimulateContext *state = nullptr;
	auto directIt = shard.directStates.find(commandList);
	if (directIt != shard.directStates.end()) {
		state = directIt->second;
	} else {
		auto it = shard.states.find(commandList);
		if (it != shard.states.end())
			state = &it->second;
	}
	if (!state) {
		ReleaseSRWLockShared(&shard.lock);
		return nullptr;
	}
	if (state->commandListIdentity) {
		IUnknown *identity = state->commandListIdentity;
		ReleaseSRWLockShared(&shard.lock);
		return identity;
	}
	ReleaseSRWLockShared(&shard.lock);

	IUnknown *resolvedIdentity = nullptr;
	if (FAILED(commandList->QueryInterface(IID_PPV_ARGS(&resolvedIdentity))) ||
		!resolvedIdentity) {
		return nullptr;
	}

	IUnknown *borrowedIdentity = nullptr;
	AcquireSRWLockExclusive(&shard.lock);
	state = nullptr;
	directIt = shard.directStates.find(commandList);
	if (directIt != shard.directStates.end()) {
		state = directIt->second;
	} else {
		auto it = shard.states.find(commandList);
		if (it != shard.states.end())
			state = &it->second;
	}
	if (state) {
		if (!state->commandListIdentity) {
			state->commandListIdentity = resolvedIdentity;
			borrowedIdentity = resolvedIdentity;
			resolvedIdentity = nullptr;
		} else {
			borrowedIdentity = state->commandListIdentity;
		}
	}
	ReleaseSRWLockExclusive(&shard.lock);

	if (resolvedIdentity)
		resolvedIdentity->Release();
	return borrowedIdentity;
}

DX12CommandListRuntimeShard &DX12CommandListRuntime::ShardFor(ID3D12GraphicsCommandList *commandList)
{
	uintptr_t key = reinterpret_cast<uintptr_t>(commandList);
	key ^= key >> 7;
	key *= 0x9e3779b97f4a7c15ull;
	return Shards[(key >> 17) & (kRuntimeShardCount - 1)];
}

void DX12CommandListRuntime::RefreshTrackingCache(DX12CommandListTrackingCache &cache)
{
	cache.generation = TrackingGenerationValue;
	static_cast<DX12CommandListTrackingState &>(cache) = DX12CommandListStateCapture::MakeTrackingState();
}

DX12CommandListTrackingState DX12CommandListRuntime::MakeTrackingState(
	const DX12CommandListTrackingCache &cache)
{
	return cache;
}

DX12CommandListTrackingState DX12CommandListRuntime::GetTrackingState(
	DX12SimulateContext *state)
{
	DX12CommandListTrackingCache cache;
	if (!state) {
		DX12CommandListRuntime::RefreshTrackingCache(cache);
		return DX12CommandListRuntime::MakeTrackingState(cache);
	}

	if (state->trackingCache.generation != TrackingGenerationValue)
		DX12CommandListRuntime::RefreshTrackingCache(state->trackingCache);
	return DX12CommandListRuntime::MakeTrackingState(state->trackingCache);
}

void DX12CommandListRuntime::TlsRefreshFromState(
	DX12SimulateContext *state,
	ID3D12GraphicsCommandList *commandList,
	DX12CommandListRuntimeShard *shard,
	bool stateIsDirect)
{
	if (!state)
		return;

	// Demote the current hot entry into the history ring before overwriting
	// it. Prefer replacing an existing slot for the same list so each list
	// appears at most once; otherwise take the ring's next slot.
	if (Tls.commandList && Tls.commandList != commandList) {
		DX12CommandListRuntimeTlsCache::Slot *target = nullptr;
		for (size_t i = 0; i < DX12CommandListRuntimeTlsCache::kHistorySlotCount; ++i) {
			if (Tls.slots[i].commandList == Tls.commandList) {
				target = &Tls.slots[i];
				break;
			}
		}
		if (!target) {
			target = &Tls.slots[Tls.nextSlot];
			Tls.nextSlot = (Tls.nextSlot + 1) %
				DX12CommandListRuntimeTlsCache::kHistorySlotCount;
		}
		target->commandList = Tls.commandList;
		target->shard = Tls.shard;
		target->stateIsDirect = Tls.stateIsDirect;
		target->trackingGeneration = Tls.trackingGeneration;
		target->tracking = Tls.tracking;
		target->statePtr = Tls.statePtr;
	}

	Tls.commandList = commandList;
	Tls.shard = shard;
	Tls.stateIsDirect = stateIsDirect;
	Tls.statePtr = state;
	Tls.trackingGeneration = TrackingGenerationValue;

	DX12CommandListTrackingCache &mapCache = state->trackingCache;
	if (mapCache.generation != TrackingGenerationValue)
		DX12CommandListRuntime::RefreshTrackingCache(mapCache);
	Tls.tracking = mapCache;
}

DX12SimulateContext *DX12CommandListRuntime::TlsLookup(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return nullptr;

	// Hot slot first: single-list recording threads hit here every call.
	if (Tls.commandList == commandList &&
		Tls.trackingGeneration == TrackingGenerationValue) {
		return Tls.statePtr;
	}

	// History scan with move-to-front promotion. Games interleave several
	// command lists per recording thread; a linear scan of a handful of
	// slots is far cheaper than the shard lock + unordered_map fallback.
	for (size_t i = 0; i < DX12CommandListRuntimeTlsCache::kHistorySlotCount; ++i) {
		DX12CommandListRuntimeTlsCache::Slot &slot = Tls.slots[i];
		if (slot.commandList == commandList &&
			slot.trackingGeneration == TrackingGenerationValue) {
			// Promote the hit into the hot position so the next lookup for
			// this list takes the two-load path.
			Tls.SwapHotWith(slot);
			return Tls.statePtr;
		}
	}

	return nullptr;
}

void DX12CommandListRuntime::TlsRefresh(
	DX12CommandListRuntimeShard &shard, ID3D12GraphicsCommandList *commandList)
{
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext*>::iterator directIt =
		shard.directStates.find(commandList);
	if (directIt != shard.directStates.end()) {
		DX12CommandListRuntime::TlsRefreshFromState(
			directIt->second, commandList, &shard, true);
		return;
	}

	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	if (it == shard.states.end())
		return;

	DX12CommandListRuntime::TlsRefreshFromState(
		&it->second, commandList, &shard, false);
}

void DX12CommandListRuntime::GetTrackingCacheFast(
	ID3D12GraphicsCommandList *commandList,
	DX12CommandListTrackingCache &out)
{
	out = DX12CommandListTrackingCache();
	if (!commandList)
		return;
	DX12SimulateContext *state = DX12CommandListRuntime::TlsLookup(commandList);
	if (state) {
		DX12_PROF_COUNT("Rm.RuntimeLookupTlsHits");
		out = Tls.tracking;
		return;
	}
	const UINT64 ptrVer = gStatePtrCacheVersion.load(std::memory_order_acquire);
	if (DX12SimulateContext *fastPtr = gFastStatePtrTls.Find(commandList, ptrVer)) {
		if (fastPtr->trackingCache.generation != TrackingGenerationValue)
			DX12CommandListRuntime::RefreshTrackingCache(fastPtr->trackingCache);
		DX12_PROF_COUNT("Rm.RuntimeLookupTlsHits");
		out = fastPtr->trackingCache;
		return;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	DX12CommandListRuntime::TlsRefresh(shard, commandList);
	ReleaseSRWLockShared(&shard.lock);

	if (Tls.commandList == commandList) {
		if (gStatePtrCacheVersion.load(std::memory_order_acquire) == ptrVer)
			gFastStatePtrTls.Insert(commandList, Tls.statePtr, ptrVer);
		if (Tls.stateIsDirect)
			DX12_PROF_COUNT("Rm.RuntimeLookupDirectHits");
		else
			DX12_PROF_COUNT("Rm.RuntimeLookupShardHits");
		out = Tls.tracking;
		return;
	}

	DX12_PROF_COUNT("Rm.RuntimeLookupMisses");
}

DX12CommandListTrackingState DX12CommandListRuntime::GetTrackingState(
	ID3D12GraphicsCommandList *commandList)
{
	DX12CommandListTrackingCache cache;
	if (!commandList) {
		DX12CommandListRuntime::RefreshTrackingCache(cache);
	} else {
		DX12CommandListRuntime::GetTrackingCacheFast(commandList, cache);
		if (cache.generation == 0)
			DX12CommandListRuntime::RefreshTrackingCache(cache);
	}

	return DX12CommandListRuntime::MakeTrackingState(cache);
}

DX12SimulateContext *DX12CommandListRuntime::GetStatePtrFast(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return nullptr;
	const UINT64 ptrVer = gStatePtrCacheVersion.load(std::memory_order_acquire);
	if (DX12SimulateContext *fastPtr = gFastStatePtrTls.Find(commandList, ptrVer)) {
		DX12_PROF_COUNT("Rm.RuntimeLookupTlsHits");
		return fastPtr;
	}
	DX12SimulateContext *state = DX12CommandListRuntime::TlsLookup(commandList);
	if (state) {
		gFastStatePtrTls.Insert(commandList, state, ptrVer);
		DX12_PROF_COUNT("Rm.RuntimeLookupTlsHits");
		return state;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	DX12CommandListRuntime::TlsRefresh(shard, commandList);
	ReleaseSRWLockShared(&shard.lock);

	if (Tls.commandList == commandList) {
		if (gStatePtrCacheVersion.load(std::memory_order_acquire) == ptrVer)
			gFastStatePtrTls.Insert(commandList, Tls.statePtr, ptrVer);
		if (Tls.stateIsDirect)
			DX12_PROF_COUNT("Rm.RuntimeLookupDirectHits");
		else
			DX12_PROF_COUNT("Rm.RuntimeLookupShardHits");
		return Tls.statePtr;
	}

	DX12_PROF_COUNT("Rm.RuntimeLookupMisses");
	return nullptr;
}

void DX12CommandListRuntime::TlsInvalidateIfMatch(ID3D12GraphicsCommandList *commandList)
{
	if (Tls.commandList == commandList)
		Tls.ClearHot();
	for (size_t i = 0; i < DX12CommandListRuntimeTlsCache::kHistorySlotCount; ++i) {
		DX12CommandListRuntimeTlsCache::Slot &slot = Tls.slots[i];
		if (slot.commandList == commandList) {
			slot.commandList = nullptr;
			slot.shard = nullptr;
			slot.stateIsDirect = false;
			slot.statePtr = nullptr;
			slot.trackingGeneration = 0;
		}
	}
}


void DX12CommandListRuntime::BumpTrackingGeneration()
{
	InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&TrackingGenerationValue));
}

void DX12ModRefreshRuntimeStateAfterReload()
{
	// Match DX11's immediate post-reload visibility: update hot-path gates and
	// invalidate per-command-list tracking caches without waiting for Present.
	DX12HotPathState::Update();
	DX12CommandListRuntime::BumpTrackingGeneration();
}

void DX12ResolvedDrawRuntimeStateUtils::InvalidatePlan(
	DX12SimulateContextDrawTemplate *state)
{
	if (!state)
		return;
	state->plan.dirty = true;
	++state->plan.invalidationSerial;
	if (!state->plan.invalidationSerial)
		state->plan.invalidationSerial = 1;
	// The bound-draw result cache is deliberately not reset here. Everything
	// this invalidation stands for is compared by the cache itself - pipeline
	// state, IA epochs, root signature, descriptor-query serial, heap and heap
	// version - and only negative verdicts are cached, so a positive hit still
	// runs the full chain. Clearing it here meant every PSO change (28/frame)
	// and root-signature change (~116/frame) threw the cached verdict away:
	// measured, 87% of all bound-draw misses were "entry invalid" rather than a
	// failed comparison, i.e. precisely the multi-layer chain this cache exists
	// to skip. Reset() still clears it when a recording starts over.
}


void DX12CommandListRuntime::Register(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	const bool inserted = shard.states.try_emplace(commandList).second;
	ReleaseSRWLockExclusive(&shard.lock);

	if (inserted)
		DX12CommandListRuntime::BumpTrackingGeneration();
}

bool DX12CommandListRuntime::Unregister(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return false;

	bool removed = false;
	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	auto it = shard.states.find(commandList);
	if (it != shard.states.end()) {
		if (it->second.commandListIdentity) {
			it->second.commandListIdentity->Release();
			it->second.commandListIdentity = nullptr;
		}
		shard.states.erase(it);
		removed = true;
	}
	ReleaseSRWLockExclusive(&shard.lock);

	DX12CommandListRuntime::TlsInvalidateIfMatch(commandList);
	if (removed) {
		gStatePtrCacheVersion.fetch_add(1, std::memory_order_release);
		gFastStatePtrTls.Invalidate(commandList);
		DX12CommandListRuntime::BumpTrackingGeneration();
		DX12FrameAnalysis::LogJsonFunc("CommandListRuntimeUnregister",
			"\"commandList\":\"%p\"",
			commandList);
	}
	return removed;
}

static void ClearComputeRootBindings(DX12SimulateContext *state)
{
	for (UINT64 m = state->computeRootTableValidMask; m; m &= m - 1)
		state->computeRootTables[std::countr_zero(m)].valid = false;
	for (UINT64 m = state->computeRootDescriptorValidMask; m; m &= m - 1)
		state->computeRootDescriptors[std::countr_zero(m)].valid = false;
	for (UINT64 m = state->computeRootConstantValidMask; m; m &= m - 1) {
		auto &c = state->computeRootConstants[std::countr_zero(m)];
		c.valid = false;
		c.rootParameterIndex = 0;
		c.maxSet = 0;
	}
	state->computeRootTableValidMask = 0;
	state->computeRootDescriptorValidMask = 0;
	state->computeRootConstantValidMask = 0;
	state->computeRootTableValidCount = 0;
}

static void DX12RuntimeResetStateForRecording(DX12SimulateContext *state)
{
	if (!state)
		return;
	state->srvObservations[0] = state->srvObservations[1] = {};
	state->computeBufferStates.Clear();
	state->capturedTextureStates.Clear();
	state->recordingPipelines = nullptr;
	state->storeCbv.reset();
	state->recordingBufferSnapshots.reset();
	state->callerOutputs.Invalidate();
	state->hasDepthStencilBound = false;
	state->computeBufferStateGeneration = 0;
	state->pipelineState = nullptr;
	state->blendFactor.fill(1.f);
	state->computeBindingSerial = 0;
	// The pre-skin per-slot redirect negative cache ("this view needs no
	// redirect") is keyed by (generation, source view) and therefore survives
	// content changes by design; the full IA rebuild would wipe it, forcing
	// every frame's first matching draw to re-run the whole 32-slot pre-skin
	// lookup chain (~100-550us/frame in 32-slot scenes, measured). Preserve
	// it across the rebuild: generation and view equality still invalidate
	// entries exactly as before.
	DX12CommandListRuntime::RebuildActiveIaStatePreservingRedirectNegatives(
		&state->ia);
	state->iaEpoch = state->iaEpoch ? (state->iaEpoch + 1) : 1;
	state->iaContentEpoch = state->iaContentEpoch ? (state->iaContentEpoch + 1) : 1;

	state->cbvSrvUavHeap = nullptr;
	state->cbvSrvUavHeapHasReservedSlots = false;
	state->samplerHeap = nullptr;
	state->cbvSrvUavHeapVersion = 0;
	state->lastSetHeapsCount = 0xFFFFFFFF;
	state->lastSetHeapsInput[0] = nullptr;
	state->lastSetHeapsInput[1] = nullptr;
	state->runtimeCbvSrvUavHeapResolved = false;
	state->runtimeCbvSrvUavPowerOfTwo = false;
	state->runtimeCbvSrvUavIncrementShift = 0;
	state->runtimeCbvSrvUavHeap = DX12DescriptorHeapSummary();
	state->runtimeSamplerHeapResolved = false;
	state->runtimeSamplerHeap = DX12DescriptorHeapSummary();
	state->bindingQuerySerial = state->bindingQuerySerial ? (state->bindingQuerySerial + 1) : 1;
	state->graphicsDescriptorQuerySerial = state->graphicsDescriptorQuerySerial ? (state->graphicsDescriptorQuerySerial + 1) : 1;
	state->computeDescriptorQuerySerial = state->computeDescriptorQuerySerial ? (state->computeDescriptorQuerySerial + 1) : 1;
	state->computeDescriptorBindingVersion = state->computeDescriptorBindingVersion ? (state->computeDescriptorBindingVersion + 1) : 1;
	// Keep the serial/version counters strictly monotonic across Reset so
	// thread-local and per-context caches keyed on (commandList, serial) can
	// never alias across recordings when a deterministic game replays the exact
	// same bind sequence. Also drop the counter-keyed single-entry compute
	// snapshot here; the content-keyed caches validate by fingerprint.
	state->resolvedCompute.probeResultValid = false;
	state->resolvedCompute.bindingsValid = false;
	state->computeRootDirtyMask = 0;
	state->computeRootUsedMask = 0;
	state->computeRootUsedMaskValid = false;
	// graphicsRootBindingRevisions / computeRootBindingRevisions stay monotonic
	// across Reset like the descriptor serials above; resolvedDescriptorQueries
	// are invalidated below, so zeroing both 512-byte arrays is unnecessary.
	state->graphicsRootTableValidCount = 0;
	state->graphicsRootSignature = nullptr;
	state->computeRootSignature = nullptr;
	state->inlineLayoutGeneration = 0;
	state->rootBufferGeneration = 0;
	state->unknownIndirectRoots = 0;
	state->inlineWriteGeneration = 0;
	state->streamOutputMask = 0;
	std::fill(std::begin(state->streamOutputViews), std::end(state->streamOutputViews), D3D12_STREAM_OUTPUT_BUFFER_VIEW{});
	state->soFilledSizeByBufferVa.clear();
	state->depthSnapshot = {};
	++state->depthWriteVersion;
	for (UINT64 m = state->graphicsRootTableValidMask; m; m &= m - 1)
		state->graphicsRootTables[std::countr_zero(m)].valid = false;
	for (UINT64 m = state->graphicsRootDescriptorValidMask; m; m &= m - 1)
		state->graphicsRootDescriptors[std::countr_zero(m)].valid = false;
	for (UINT64 m = state->graphicsRootConstantValidMask; m; m &= m - 1) {
		auto &c = state->graphicsRootConstants[std::countr_zero(m)];
		c.valid = false;
		c.rootParameterIndex = 0;
		c.maxSet = 0;
	}
	state->graphicsRootTableValidMask = 0;
	state->graphicsRootDescriptorValidMask = 0;
	state->graphicsRootConstantValidMask = 0;
	ClearComputeRootBindings(state);
	state->boundReplacement.reset();
	state->boundGamePipeline = nullptr;
	state->boundExplicitStages = 0;
	state->resolvedDraw.boundDrawResult.valid = false;
	state->pipelineBindingGeneration = 0;
	state->pipelineShaderFixGeneration = 0;
	state->cachedCsHash = 0;
	state->cachedCsHashValid = false;
	state->dispatchDecision.Reset();
	state->drawDecision.Reset();
	state->staticTemplateReplacement.reset();
	state->staticTemplateIaApplied = false;
	state->lastRetainedPreSkinHeap = nullptr;
	// staticTemplateSavedIa is deliberately not cleared: its only reader is
	// guarded by staticTemplateIaApplied, and the next apply overwrites it
	// before re-arming that marker. Clearing it here built a whole
	// DX12ActiveIaState temporary per command-list Reset just to drop it.
	for (DX12ResolvedDescriptorQueryRuntimeState &query :
			state->resolvedDescriptorQueries)
		query.valid = false;
	state->resolvedGraphicsSrvs.valid = false;
	state->resolvedGraphicsSrvs.bindings.clear();
}

void DX12TextureTransitions::GrowAll(size_t newCapacity)
{
	std::vector<AllEntry> next(newCapacity);
	const size_t nextMask = newCapacity - 1;
	for (const AllEntry &slot : mAllSlots) {
		if (slot.generation != mGeneration)
			continue;
		size_t idx = HashAllocation(slot.allocation) & nextMask;
		while (next[idx].generation == 1)
			idx = (idx + 1) & nextMask;
		next[idx] = slot;
		next[idx].generation = 1;
	}
	mAllSlots.swap(next);
	// Keep both tables sharing mGeneration: stamp surviving sub entries with 1 too.
	for (SubEntry &slot : mSubSlots)
		slot.generation = (slot.generation == mGeneration) ? 1u : 0u;
	mGeneration = 1;
}

void DX12TextureTransitions::GrowSub(size_t newCapacity)
{
	std::vector<SubEntry> next(newCapacity);
	const size_t nextMask = newCapacity - 1;
	for (const SubEntry &slot : mSubSlots) {
		if (slot.generation != mGeneration)
			continue;
		size_t idx = HashAllocationSub(slot.allocation, slot.subresource) & nextMask;
		while (next[idx].generation == 1)
			idx = (idx + 1) & nextMask;
		next[idx] = slot;
		next[idx].generation = 1;
	}
	mSubSlots.swap(next);
	for (AllEntry &slot : mAllSlots)
		slot.generation = (slot.generation == mGeneration) ? 1u : 0u;
	mGeneration = 1;
}

void DX12TextureTransitions::InsertOrAssignAll(
	UINT64 allocation, D3D12_RESOURCE_STATES state, UINT64 seq)
{
	if (mAllSlots.empty())
		mAllSlots.resize(kInitialAllCapacity);
	size_t mask = mAllSlots.size() - 1;
	size_t idx = HashAllocation(allocation) & mask;
	while (mAllSlots[idx].generation == mGeneration) {
		if (mAllSlots[idx].allocation == allocation) {
			mAllSlots[idx].state = state;
			mAllSlots[idx].seq = seq;
			return;
		}
		idx = (idx + 1) & mask;
	}
	if ((mAllCount + 1) * 10 > mAllSlots.size() * 7) {
		GrowAll(mAllSlots.size() * 2);
		mask = mAllSlots.size() - 1;
		idx = HashAllocation(allocation) & mask;
		while (mAllSlots[idx].generation == mGeneration)
			idx = (idx + 1) & mask;
	}
	mAllSlots[idx].allocation = allocation;
	mAllSlots[idx].state = state;
	mAllSlots[idx].seq = seq;
	mAllSlots[idx].generation = mGeneration;
	++mAllCount;
}

void DX12TextureTransitions::InsertOrAssignSub(
	UINT64 allocation, UINT subresource, D3D12_RESOURCE_STATES state, UINT64 seq)
{
	if (mSubSlots.empty())
		mSubSlots.resize(kInitialSubCapacity);
	size_t mask = mSubSlots.size() - 1;
	size_t idx = HashAllocationSub(allocation, subresource) & mask;
	while (mSubSlots[idx].generation == mGeneration) {
		if (mSubSlots[idx].allocation == allocation && mSubSlots[idx].subresource == subresource) {
			mSubSlots[idx].state = state;
			mSubSlots[idx].seq = seq;
			return;
		}
		idx = (idx + 1) & mask;
	}
	if ((mSubCount + 1) * 10 > mSubSlots.size() * 7) {
		GrowSub(mSubSlots.size() * 2);
		mask = mSubSlots.size() - 1;
		idx = HashAllocationSub(allocation, subresource) & mask;
		while (mSubSlots[idx].generation == mGeneration)
			idx = (idx + 1) & mask;
	}
	mSubSlots[idx].allocation = allocation;
	mSubSlots[idx].subresource = subresource;
	mSubSlots[idx].state = state;
	mSubSlots[idx].seq = seq;
	mSubSlots[idx].generation = mGeneration;
	++mSubCount;
}

const DX12TextureTransitions::AllEntry *DX12TextureTransitions::FindAll(
	UINT64 allocation) const noexcept
{
	if (mAllCount == 0 || mAllSlots.empty())
		return nullptr;
	const size_t mask = mAllSlots.size() - 1;
	size_t idx = HashAllocation(allocation) & mask;
	while (mAllSlots[idx].generation == mGeneration) {
		if (mAllSlots[idx].allocation == allocation)
			return &mAllSlots[idx];
		idx = (idx + 1) & mask;
	}
	return nullptr;
}

const DX12TextureTransitions::SubEntry *DX12TextureTransitions::FindSub(
	UINT64 allocation, UINT subresource) const noexcept
{
	if (mSubCount == 0 || mSubSlots.empty())
		return nullptr;
	const size_t mask = mSubSlots.size() - 1;
	size_t idx = HashAllocationSub(allocation, subresource) & mask;
	while (mSubSlots[idx].generation == mGeneration) {
		if (mSubSlots[idx].allocation == allocation && mSubSlots[idx].subresource == subresource)
			return &mSubSlots[idx];
		idx = (idx + 1) & mask;
	}
	return nullptr;
}

void DX12TextureTransitions::Observe(UINT64 allocation, const D3D12_RESOURCE_TRANSITION_BARRIER &transition, bool pending)
{
	const auto sub = transition.Subresource;
	if (mAllCount + mSubCount >= 8192)
		Clear();
	// COMMON can be promoted by an intervening game command without a barrier.
	const D3D12_RESOURCE_STATES value = pending ? D3D12_RESOURCE_STATE_COMMON : transition.StateAfter;
	const UINT64 seq = ++mSeq;
	if (sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
		InsertOrAssignAll(allocation, value, seq);
	else
		InsertOrAssignSub(allocation, sub, value, seq);
}

bool DX12TextureTransitions::Find(UINT64 allocation, UINT subresource, D3D12_RESOURCE_STATES &state) const
{
	if (mAllCount == 0 && mSubCount == 0)
		return false;
	const AllEntry *allEntry = FindAll(allocation);
	const SubEntry *subEntry = (subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
		? FindSub(allocation, subresource) : nullptr;
	D3D12_RESOURCE_STATES resolved = D3D12_RESOURCE_STATE_COMMON;
	if (subEntry && allEntry) {
		resolved = (subEntry->seq > allEntry->seq) ? subEntry->state : allEntry->state;
	} else if (subEntry) {
		resolved = subEntry->state;
	} else if (allEntry) {
		resolved = allEntry->state;
	} else {
		return false;
	}
	if (resolved == D3D12_RESOURCE_STATE_COMMON)
		return false;
	state = resolved;
	return true;
}

void DX12ObserveComputeResourceBarriersWithMeta(
	DX12SimulateContext *state,
	UINT count,
	const D3D12_RESOURCE_BARRIER *barriers,
	const DX12BarrierResourceMeta *meta,
	UINT metaCount)
{
	if (!state || !barriers || !count || DX12InternalReplayState::IsActive())
		return;
	if (state->recordingBufferSnapshots)
		DX12InvalidateRecordingIaSamplesForBarriers(*state, count, barriers);
	const auto flags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
	const bool trackBuffers = flags & (DX12HotPathState::FLAG_CUSTOM_COMPUTE | DX12HotPathState::FLAG_IA_BUFFER_REGION);
	const bool trackTextures = flags & DX12HotPathState::FLAG_TEXTURE_CAPTURE;
	if (!trackBuffers && !trackTextures)
		return;

	const UINT64 generation = DX12ModGetReloadGenerationFast();
	auto &known = state->computeBufferStates;
	if (state->computeBufferStateGeneration != generation) {
		known.Clear();
		state->capturedTextureStates.Clear();
		state->computeBufferStateGeneration = generation;
	}
	constexpr size_t maxEntries = 2048;
	constexpr UINT readStates = D3D12_RESOURCE_STATE_GENERIC_READ;
	const bool reinsert = DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::ReinsertBufferState);
	for (UINT i = 0; i < count; ++i) {
		const auto &barrier = barriers[i];
		if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
			known.Clear();
			state->capturedTextureStates.Clear();
			continue;
		}
		if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
			continue;
		const auto &transition = barrier.Transition;
		auto *resource = transition.pResource;
		if (!resource)
			continue;
		const auto after = transition.StateAfter;
		const bool readable = (after & (D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
			D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) &&
			!(static_cast<UINT>(after) & ~readStates);
		const bool pending = barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
		const bool relevantBuffer = trackBuffers && !(pending ||
			(transition.Subresource != 0 && transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) ||
			(!readable && after != D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
		D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
		UINT64 resourceGeneration = 0;
		if (meta && i < metaCount) {
			dimension = meta[i].dimension;
			resourceGeneration = meta[i].generation;
		}
		if (resourceGeneration == 0 && (relevantBuffer || trackTextures)) {
			// Skip DX12TrackedResourceGeneration when the wrapper already proved
			// this resource is a non-buffer and texture capture is inactive.
			if (trackTextures || dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
				dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				resourceGeneration = DX12TrackedResourceGeneration(resource, dimension);
			}
		}
		if (!relevantBuffer || !resourceGeneration || dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
			if (!known.Empty())
				known.Erase(resource);
			if (trackTextures && resourceGeneration && dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
				state->capturedTextureStates.Observe(resourceGeneration, transition, pending);
				if (!pending)
					DX12RecordResourceBarrierImmediate(1, &barrier);
			}
			continue;
		}
		if (reinsert)
			known.Erase(resource);
		if (known.Size() >= maxEntries && !known.Contains(resource))
			known.Clear();
		known.InsertOrAssign(resource, DX12SimulateContext::ObservedBufferState{resourceGeneration, after});
	}
}

void DX12CommandListRuntime::ObserveComputeResourceBarriers(
	DX12SimulateContext *state, UINT count, const D3D12_RESOURCE_BARRIER *barriers)
{
	DX12ObserveComputeResourceBarriersWithMeta(state, count, barriers, nullptr, 0);
}

void DX12CommandListRuntime::Reset(
	DX12SimulateContext *state, ID3D12PipelineState *initialState)
{
	if (!state)
		return;

	// Targeted per-recording reset instead of `*state = DX12SimulateContext()`:
	// the full assignment zeroes ~60KB of plain arrays on every Reset (the
	// profiled title resets several lists per frame - 3.8/frame measured in the
	// current scene), dominated by the 64-entry
	// root-constants value arrays. Root constant VALUES are only meaningful
	// while valid==true, so the reset only clears the validity/layout markers
	// and leaves the payload stale. Container capacities that are useful
	// across recordings (descriptor query results) are preserved in place.
	DX12RuntimeResetStateForRecording(state);

	// The targeted reset above does not reconstruct state. Device/identity,
	// content-keyed draw/compute caches and query vector capacities already
	// remain in place; moving them out and straight back copied large inline
	// arrays and moved containers without preserving anything additional.
	// Recording-counter-keyed validity was cleared by that helper, so keeping
	// storage here cannot resurrect a previous recording's binding snapshot.
	state->barrierScratch.clear();
	DX12ResolvedDrawRuntimeStateUtils::InvalidatePlan(&state->resolvedDraw);
	DX12CommandListRuntime::RefreshTrackingCache(state->trackingCache);
	DX12CommandListRuntime::RememberPipelineState(state, initialState);
}

void DX12CommandListRuntime::Reset(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *initialState)
{
	if (!commandList)
		return;

	DX12SimulateContext *fastState = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (fastState) {
		DX12CommandListRuntime::Reset(fastState, initialState);
		DX12CommandListRuntime::TlsInvalidateIfMatch(commandList);
		return;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	DX12SimulateContext &state = shard.states[commandList];
	DX12CommandListRuntime::Reset(&state, initialState);
	ReleaseSRWLockExclusive(&shard.lock);

	DX12CommandListRuntime::TlsInvalidateIfMatch(commandList);
}

static inline void AssignDispatchDecisionFromCache(
	DX12CompiledDispatchDecision &dst,
	const DX12CompiledDispatchDecision &src)
{
	dst.kind = src.kind;
	dst.pipelineState = src.pipelineState;
	dst.reloadGeneration = src.reloadGeneration;
	dst.computeShaderHash = src.computeShaderHash;
	if (dst.commands.get() != src.commands.get())
		dst.commands = src.commands;
	dst.resolved = src.resolved;
	dst.hasComputeShader = src.hasComputeShader;
	dst.hasPreSkinCandidate = src.hasPreSkinCandidate;
	dst.hasShaderOverrideSkip = src.hasShaderOverrideSkip;
	dst.hasActiveShaderOverrides = src.hasActiveShaderOverrides;
	dst.hasActivePreSkinProbe = src.hasActivePreSkinProbe;
}

static inline void AssignDrawDecisionFromCache(
	DX12CompiledDrawDecision &dst,
	const DX12CompiledDrawDecision &src)
{
	auto assignShared = [](auto &target, const auto &source) {
		if (target.get() != source.get())
			target = source;
	};
	dst.kind = src.kind;
	dst.pipelineState = src.pipelineState;
	dst.reloadGeneration = src.reloadGeneration;
	dst.explicitStages = src.explicitStages;
	dst.resolved = src.resolved;
	dst.hasActiveShaderOverrides = src.hasActiveShaderOverrides;
	dst.hasShaderOverrides = src.hasShaderOverrides;
	dst.hasShaderOverrideSkip = src.hasShaderOverrideSkip;
	dst.targetPlanResolved = src.targetPlanResolved;
	dst.targetPlanHasIaTargets = src.targetPlanHasIaTargets;
	dst.targetPlanHasDescriptorTargets = src.targetPlanHasDescriptorTargets;
	dst.directTargetPlanResolved = src.directTargetPlanResolved;
	dst.directTextureChecksOnly = src.directTextureChecksOnly;
	dst.negativeCacheSafe = src.negativeCacheSafe;
	dst.shaderOverrideNegativeCacheAllowed = src.shaderOverrideNegativeCacheAllowed;
	dst.descriptorTargetsStatic = src.descriptorTargetsStatic;
	dst.staticReplacementReady = src.staticReplacementReady;
	assignShared(dst.indexedDrawCandidates, src.indexedDrawCandidates);
	assignShared(dst.boundShaderPlan, src.boundShaderPlan);
	assignShared(dst.indirectDraw, src.indirectDraw);
	assignShared(dst.staticReplacementSnapshot, src.staticReplacementSnapshot);
	if (src.kind != DX12CompiledDrawDecisionKind::NoopNeverMatches) {
		dst.targetPlan = src.targetPlan;
		dst.directTargetPlan = src.directTargetPlan;
		dst.targetDrawMatchUsage = src.targetDrawMatchUsage;
		dst.directTargetDrawMatchUsage = src.directTargetDrawMatchUsage;
	} else {
		dst.targetPlan = {};
		dst.directTargetPlan = {};
		dst.targetDrawMatchUsage = {};
		dst.directTargetDrawMatchUsage = {};
	}
}

static void BuildDispatchDecisionInPlace(
	ID3D12PipelineState *pipelineState,
	bool hasShaderOverrides,
	bool needsPreSkinProbe,
	DX12CompiledDispatchDecision &decision)
{
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	DX12PsoDecisionCacheUtils::ClearIfReloadChanged(reloadGeneration);
	if (const auto *cached = DX12PsoDecisionCacheUtils::TryLoadDispatchPtr(
			pipelineState,
			reloadGeneration,
			hasShaderOverrides,
			needsPreSkinProbe)) {
		DX12_PROF_COUNT("Rm.DispatchDecisionPsoCacheHits");
		AssignDispatchDecisionFromCache(decision, *cached);
		return;
	}

	DX12_PROF_COUNT("Rm.DispatchDecisionPsoCacheMisses");
	DX12_PROF_COUNT("Rm.DispatchDecisionBuilds");

	if (!pipelineState) {
		decision.SetNoComputeShader(
			pipelineState, reloadGeneration, hasShaderOverrides, needsPreSkinProbe);
		DX12_PROF_COUNT("Rm.DispatchDecisionNoCompute");
		DX12PsoDecisionCacheUtils::StoreDispatch(
			pipelineState,
			reloadGeneration,
			hasShaderOverrides,
			needsPreSkinProbe,
			decision);
		return;
	}

	DX12PsoShaderInfo shaderInfo = {};
	if (!DX12GetPipelineStateShaderInfo(pipelineState, &shaderInfo) || !shaderInfo.hasCS) {
		decision.SetNoComputeShader(
			pipelineState, reloadGeneration, hasShaderOverrides, needsPreSkinProbe);
		DX12_PROF_COUNT("Rm.DispatchDecisionNoCompute");
		DX12PsoDecisionCacheUtils::StoreDispatch(
			pipelineState,
			reloadGeneration,
			hasShaderOverrides,
			needsPreSkinProbe,
			decision);
		return;
	}

	const uint64_t csHash = shaderInfo.cs;
	bool shaderOverrideSkip = false;
	auto commands = hasShaderOverrides ?
		DX12ModCompileDispatchCommands(pipelineState, shaderInfo, shaderOverrideSkip) : nullptr;
	const bool preSkinCandidate = needsPreSkinProbe && csHash != 0 ?
		DX12ModShouldTrackPreSkinBindingsForCs(csHash) : false;

	if (preSkinCandidate) {
		decision.SetNeedsPreSkinProbe(
			pipelineState, reloadGeneration, csHash, shaderOverrideSkip,
			hasShaderOverrides, needsPreSkinProbe);
		decision.commands = std::move(commands);
		DX12_PROF_COUNT("Rm.DispatchDecisionPreSkinCandidate");
		DX12PsoDecisionCacheUtils::StoreDispatch(
			pipelineState,
			reloadGeneration,
			hasShaderOverrides,
			needsPreSkinProbe,
			decision);
		return;
	}

	if (shaderOverrideSkip || commands) {
		decision.SetNeedsShaderOverrideWork(
			pipelineState, reloadGeneration, csHash, shaderOverrideSkip,
			hasShaderOverrides, needsPreSkinProbe);
		decision.commands = std::move(commands);
		DX12_PROF_COUNT("Rm.DispatchDecisionShaderOverrideWork");
		DX12PsoDecisionCacheUtils::StoreDispatch(
			pipelineState,
			reloadGeneration,
			hasShaderOverrides,
			needsPreSkinProbe,
			decision);
		return;
	}

	decision.SetNoPreSkinCandidate(
		pipelineState, reloadGeneration, csHash,
		hasShaderOverrides, needsPreSkinProbe);
	DX12_PROF_COUNT("Rm.DispatchDecisionNoPreSkinCandidate");
	DX12PsoDecisionCacheUtils::StoreDispatch(
		pipelineState,
		reloadGeneration,
		hasShaderOverrides,
		needsPreSkinProbe,
		decision);
}

DX12CompiledDispatchDecision DX12CommandListRuntime::BuildDispatchDecision(
	ID3D12PipelineState *pipelineState,
	bool hasShaderOverrides,
	bool needsPreSkinProbe)
{
	DX12CompiledDispatchDecision decision;
	BuildDispatchDecisionInPlace(pipelineState, hasShaderOverrides, needsPreSkinProbe, decision);
	return decision;
}

// Fills a draw decision from the PSO decision cache, or compiles and stores it
// on a miss.
//
// Built in place rather than returned by value because the caller passes the
// command list's own decision: filling it directly lets the two IA target plans
// it already owns reuse their retained descriptorTargets capacity in both the
// cache-load copy and SetFromTargetPlan. Building into a temporary and
// move-assigning freed those buffers and reallocated them on every PSO switch
// (Rm.RuntimePsoChanged).
static void BuildDrawDecisionInPlace(
	ID3D12PipelineState *pipelineState,
	bool hasShaderOverrides,
	DX12CompiledDrawDecision &decision, unsigned explicitStages = 0)
{
	// Measured as a whole (cache load copy + build + store) so the cost of the
	// per-PSO decision rebuild is visible in the TIMING log instead of guessed.
	std::optional<DX12DiagProf::Scope> profScope;
	if (DX12DiagProf::Enabled())
		profScope.emplace("Stage.DrawDecisionBuild");
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	DX12PsoDecisionCacheUtils::ClearIfReloadChanged(reloadGeneration);
	if (const auto *cached = DX12PsoDecisionCacheUtils::TryLoadDrawPtr(
			pipelineState,
			reloadGeneration,
			hasShaderOverrides,
			explicitStages)) {
		DX12_PROF_COUNT("Rm.DrawDecisionPsoCacheHits");
		AssignDrawDecisionFromCache(decision, *cached);
		return;
	}

	DX12_PROF_COUNT("Rm.DrawDecisionPsoCacheMisses");
	DX12_PROF_COUNT("Rm.DrawDecisionBuilds");
	if (!DX12ModCompileDrawDecision(pipelineState, &decision, explicitStages)) {
		DX12IaHashTargetPlan targetPlan;
		targetPlan.ResetKnown();
		decision.SetFromTargetPlan(
			pipelineState, reloadGeneration,
			hasShaderOverrides, hasShaderOverrides, false,
			targetPlan,
			targetPlan, DX12DrawMatchUsage(), DX12DrawMatchUsage(), false);
	}
	decision.explicitStages = explicitStages;
	if (!decision.boundShaderPlan)
		decision.staticReplacementSnapshot = DX12ModFindStaticReplacementSnapshotForPso(pipelineState, reloadGeneration);
	decision.staticReplacementReady =
		decision.staticReplacementSnapshot != nullptr;

	if (!pipelineState) {
		DX12_PROF_COUNT("Rm.DrawDecisionNoPso");
	} else if (!decision.hasActiveShaderOverrides) {
		DX12_PROF_COUNT("Rm.DrawDecisionNoShaderOverride");
	} else if (!decision.hasShaderOverrides && !decision.hasShaderOverrideSkip) {
		DX12_PROF_COUNT("Rm.DrawDecisionNoDrawOverride");
	}

	switch (decision.kind) {
	case DX12CompiledDrawDecisionKind::NeedsIaHash:
		DX12_PROF_COUNT("Rm.DrawDecisionNeedsIaHash");
		break;
	case DX12CompiledDrawDecisionKind::NeedsDescriptorMatch:
		DX12_PROF_COUNT("Rm.DrawDecisionNeedsDescriptorMatch");
		break;
	case DX12CompiledDrawDecisionKind::NeedsReplacement:
		DX12_PROF_COUNT("Rm.DrawDecisionNeedsReplacement");
		break;
	case DX12CompiledDrawDecisionKind::SkipOriginal:
		DX12_PROF_COUNT("Rm.DrawDecisionSkipOriginal");
		break;
	default:
		break;
	}

	DX12PsoDecisionCacheUtils::StoreDraw(
		pipelineState,
		reloadGeneration,
		hasShaderOverrides,
		explicitStages,
		decision);
}

DX12CompiledDrawDecision DX12CommandListRuntime::BuildDrawDecision(
	ID3D12PipelineState *pipelineState,
	bool hasShaderOverrides)
{
	DX12CompiledDrawDecision decision;
	BuildDrawDecisionInPlace(pipelineState, hasShaderOverrides, decision);
	return decision;
}

const DX12CompiledDispatchDecision *DX12CommandListRuntime::EnsureDispatchDecision(
	DX12SimulateContext *state,
	bool hasShaderOverrides,
	bool needsPreSkinProbe)
{
	if (!state)
		return nullptr;

	auto *pipeline = state->GamePipeline();
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	if (state->dispatchDecision.resolved &&
	    state->dispatchDecision.pipelineState == pipeline &&
	    state->dispatchDecision.reloadGeneration == reloadGeneration &&
	    state->dispatchDecision.MatchesGlobals(hasShaderOverrides, needsPreSkinProbe)) {
		DX12_PROF_COUNT("Rm.DispatchDecisionCacheHits");
		state->cachedCsHash = state->dispatchDecision.computeShaderHash;
		state->cachedCsHashValid = state->dispatchDecision.hasComputeShader;
		return &state->dispatchDecision;
	}

	DX12_PROF_COUNT("Rm.DispatchDecisionCacheMisses");
	BuildDispatchDecisionInPlace(pipeline, hasShaderOverrides, needsPreSkinProbe, state->dispatchDecision);
	state->cachedCsHash = state->dispatchDecision.computeShaderHash;
	state->cachedCsHashValid = state->dispatchDecision.hasComputeShader;
	return &state->dispatchDecision;
}

const DX12CompiledDrawDecision *DX12CommandListRuntime::EnsureDrawDecision(
	DX12SimulateContext *state,
	bool hasShaderOverrides)
{
	if (!state)
		return nullptr;

	// When PSO tracking is idle, SetPipelineState records only the game
	// binding. F10 can enable draw commands before the next native bind.
	const bool idleBind = hasShaderOverrides && !state->pipelineBindingGeneration &&
		state->pipelineState != state->GamePipeline() && !state->boundReplacement;
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	if (!idleBind && state->drawDecision.resolved &&
	    state->drawDecision.pipelineState == state->pipelineState &&
	    state->drawDecision.reloadGeneration == reloadGeneration &&
	    state->drawDecision.MatchesGlobals(hasShaderOverrides)) {
		DX12_PROF_COUNT("Rm.DrawDecisionCacheHits");
		return &state->drawDecision;
	}

	DX12_PROF_COUNT("Rm.DrawDecisionCacheMisses");
	if (idleBind)
		RememberPipelineState(state, state->GamePipeline(), state->boundExplicitStages);
	else
		CompileDrawDecision(state, hasShaderOverrides);
	return &state->drawDecision;
}

void DX12CommandListRuntime::CompileDrawDecision(
	DX12SimulateContext *state,
	bool hasShaderOverrides)
{
	if (!state)
		return;
	DX12_PROF_COUNT("Rm.DrawDecisionRebuilds");
	BuildDrawDecisionInPlace(
		state->pipelineState, hasShaderOverrides, state->drawDecision, state->boundExplicitStages);
}

void DX12CommandListRuntime::InvalidateResolvedDrawPlan(
	DX12SimulateContext *state)
{
	if (!state)
		return;
	DX12ResolvedDrawRuntimeStateUtils::InvalidatePlan(&state->resolvedDraw);
}

void DX12CommandListRuntime::RememberPipelineState(
	DX12SimulateContext *state, ID3D12PipelineState *pipelineState, unsigned explicitStages)
{
	if (!state)
		return;

	const UINT64 retirement = DX12PipelineRetirementVersion();
	const bool retired = state->pipelineRetirementVersion != retirement;
	const bool stagesChanged = state->boundExplicitStages != explicitStages;
	if (retired) {
		state->pipelineRetirementVersion = retirement;
		for (auto &entry : state->resolvedDraw.residentDrawNegativeCache)
			entry.valid = false;
		state->resolvedDraw.boundDrawResult.valid = false;
	}
	if (stagesChanged)
		state->resolvedDraw.boundDrawResult.valid = false;
	const bool changed = retired || stagesChanged || state->pipelineState != pipelineState;
	DX12_PROF_COUNT("Rm.RuntimePsoCalls");
	if (changed)
		DX12_PROF_COUNT("Rm.RuntimePsoChanged");
	else
		DX12_PROF_COUNT("Rm.RuntimePsoNoChange");
	if (!changed)
		return;

	state->boundReplacement.reset();
	state->boundExplicitStages = explicitStages;
	state->pipelineBindingGeneration = 0;
	state->pipelineShaderFixGeneration = 0;
	state->cachedCsHashValid = false;
	state->cachedCsHash = 0;
	state->pipelineState = pipelineState;
	DX12CommandListRuntime::InvalidateResolvedDrawPlan(state);

	// Resolve immutable PSO policy at the state transition, matching DX11's
	// current-shader model. Draw/dispatch then consume command-list-local state.
	const UINT64 flags = DX12HotPathState::HookWorkFlags;
	const bool shaderOverrides =
		(flags & DX12HotPathState::FLAG_SHADER_OVERRIDES) != 0;
	// A build replaces the complete decision (cache assignment or a setter
	// that calls Reset itself). Pre-clearing it doubled the plan-array clears
	// on every PSO switch. Disabled consumers still need an explicit reset.
	if (shaderOverrides)
		DX12CommandListRuntime::CompileDrawDecision(state, true);
	else
		state->drawDecision.Reset();
	if (state->drawDecision.indexedDrawCandidates && !state->drawDecision.indexedDrawCandidates->empty())
		DX12CommandListRuntime::PrepareBoundIndexVerdict(state);
	// Defer dispatch decision lookup until Dispatch actually runs on this PSO:
	// graphics PSOs (~80%+ of SetPipelineState calls) never execute Dispatch.
	if (state->dispatchDecision.resolved) {
		state->dispatchDecision.resolved = false;
		state->dispatchDecision.pipelineState = nullptr;
		if (state->dispatchDecision.commands)
			state->dispatchDecision.commands.reset();
	}
}

void DX12CommandListRuntime::RememberPipelineState(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState, unsigned explicitStages)
{
	if (!commandList)
		return;

	DX12SimulateContext *fastState = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (fastState) {
		DX12CommandListRuntime::RememberPipelineState(fastState, pipelineState, explicitStages);
		return;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	DX12SimulateContext &state = shard.states[commandList];
	DX12CommandListRuntime::RememberPipelineState(&state, pipelineState, explicitStages);
	ReleaseSRWLockExclusive(&shard.lock);
}

// Reset active IA state in place while preserving both the per-slot and
// view-keyed (preSkinRedirectNegCache) pre-skin redirect negative caches.
// Large payload arrays (vertexBuffers, vertexBufferResources,
// vertexBufferStaticOriginalResources, etc.) are gated by validity flags/masks
// and skipped here instead of constructing/copying a ~14 KB DX12ActiveIaState.
void DX12CommandListRuntime::RebuildActiveIaStatePreservingRedirectNegatives(
	DX12ActiveIaState *ia)
{
	if (!ia)
		return;
	ia->propertyEpoch = 0;
	ia->observedPropertySlots = 0;

	ia->hasIndexBuffer = false;
	ia->indexBufferExplicit = false;
	ia->indexBuffer = {};
	ia->indexBufferHashValid = false;
	ia->indexBufferHash = 0;
	ia->indexBufferHashResolveGeneration = 0;
	ia->indexCandidateReloadGeneration = 0;
	ia->indexCandidateHash = 0;
	ia->indexCandidateAbsent = false;
	if (ia->indexBufferResolved) {
		ia->indexBufferResolved = false;
		ia->indexBufferResource = DX12BufferResourceSummary();
	}

	std::fill_n(ia->hasVertexBuffer, ARRAYSIZE(ia->hasVertexBuffer), false);
	uint32_t dirtyAux = ia->vbAuxDirtyMask;
	if (dirtyAux != 0) {
		ia->vbAuxDirtyMask = 0;
		while (dirtyAux != 0) {
			const unsigned slot = static_cast<unsigned>(std::countr_zero(dirtyAux));
			dirtyAux &= dirtyAux - 1u;
			ia->vertexBufferHashValid[slot] = false;
			ia->vertexBufferHashes[slot] = 0;
			ia->vertexBufferHashResolveGeneration[slot] = 0;
			if (ia->vertexBufferResolved[slot]) {
				ia->vertexBufferResolved[slot] = false;
				ia->vertexBufferResources[slot] = DX12BufferResourceSummary();
			}
		}
	}

	// preSkinRedirectNegativeValid/Generation/Source[32] and
	// preSkinRedirectNegCache[64] are intentionally preserved across Reset.

	ia->indexBufferStaticReplaced = false;
	ia->staticIaReloadGeneration = 0;
	ia->indexBufferStaticOriginalResolved = false;
	ia->indexBufferStaticContentGeneration = 0;
	ia->indexBufferStaticResolveEpoch = 0;

	if (ia->vertexBufferStaticReplacedMask != 0) {
		std::fill_n(ia->vertexBufferStaticReplaced, ARRAYSIZE(ia->vertexBufferStaticReplaced), false);
		std::fill_n(ia->vertexBufferStaticOriginalResolved, ARRAYSIZE(ia->vertexBufferStaticOriginalResolved), false);
		ia->vertexBufferStaticReplacedMask = 0;
	}

	ia->staticReplacedLastCheckedContentGeneration = 0;
	ia->staticReplacedLastCheckedResolveEpoch = 0;
	ia->preSkinReplayGeneration = 0;
	ia->preSkinReplayIaFingerprint = 0;
	ia->preSkinReplayApplied = false;
	ia->vb0PreSkinProducerTag = 0;
	ia->primitiveTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	ia->topologyGeneration = 0;
}

void DX12CommandListRuntime::ResetIa(DX12SimulateContext *state)
{
	if (!state)
		return;
	DX12CommandListRuntime::RebuildActiveIaStatePreservingRedirectNegatives(
		&state->ia);
	// Plan fix A: the command list was reset, so any live static-template IA
	// replacement must be forgotten (the driver-side IA state is gone too).
	state->staticTemplateIaApplied = false;
	state->staticTemplateReplacement.reset();
	// staticTemplateSavedIa is not cleared here either: see
	// DX12RuntimeResetStateForRecording.
	DX12CommandListRuntime::BumpIaEpoch(state);
}

void DX12CommandListRuntime::ResetIa(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	DX12SimulateContext *fastState = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (fastState) {
		DX12CommandListRuntime::ResetIa(fastState);
		return;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	DX12SimulateContext &state = shard.states[commandList];
	DX12CommandListRuntime::ResetIa(&state);
	ReleaseSRWLockExclusive(&shard.lock);
}

bool DX12CommandListRuntime::RememberIndexBuffer(
	DX12SimulateContext *state, const D3D12_INDEX_BUFFER_VIEW *view)
{
	if (!state)
		return true;

	const bool firstObserved = state->ia.ObservePropertySlots(DX12HotPathState::iaPropertyEpoch.load(std::memory_order_relaxed),
		DX12ActiveIaState::IndexPropertyBit);
	const bool newValid = view != nullptr;
	state->ia.indexBufferExplicit = newValid && view->BufferLocation != 0;
	const bool same =
		state->ia.hasIndexBuffer == newValid &&
		(!newValid ||
			(state->ia.indexBuffer.BufferLocation == view->BufferLocation &&
				state->ia.indexBuffer.SizeInBytes == view->SizeInBytes &&
				state->ia.indexBuffer.Format == view->Format));
	DX12_PROF_COUNT("Rm.RuntimeIndexBufferCalls");
	if (!same)
		DX12_PROF_COUNT("Rm.RuntimeIndexBufferChanged");
	if (same)
		return firstObserved;
	state->ia.hasIndexBuffer = newValid;
	state->ia.indexBuffer = view ? *view : D3D12_INDEX_BUFFER_VIEW();
	state->ia.indexBufferHashValid = false;
	state->ia.indexBufferHash = 0;
	state->ia.indexBufferHashResolveGeneration = 0;
	// Keep Mod-mode resident IA state lightweight: the current view must stay
	// resident across unrelated PSOs, but GPUVA->resource resolution is only
	// needed when a later draw actually builds an IA-targeted override key.
	if (state->ia.indexBufferResolved) {
		state->ia.indexBufferResolved = false;
		state->ia.indexBufferResource = DX12BufferResourceSummary();
	}
	DX12CommandListRuntime::BumpIaEpoch(state);
	return true;
}

bool DX12CommandListRuntime::RememberIndexBuffer(
	ID3D12GraphicsCommandList *commandList, const D3D12_INDEX_BUFFER_VIEW *view)
{
	if (!commandList)
		return true;

	DX12SimulateContext *fastState = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (fastState) {
		return DX12CommandListRuntime::RememberIndexBuffer(fastState, view);
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	DX12SimulateContext &state = shard.states[commandList];
	const bool changed = DX12CommandListRuntime::RememberIndexBuffer(&state, view);
	ReleaseSRWLockExclusive(&shard.lock);
	return changed;
}

bool DX12CommandListRuntime::RememberVertexBuffers(
	DX12SimulateContext *state,
	UINT startSlot,
	UINT count,
	const D3D12_VERTEX_BUFFER_VIEW *views)
{
	if (!state)
		return true;

	DX12ActiveIaState &ia = state->ia;
	const UINT trackedCount = startSlot < ARRAYSIZE(ia.vertexBuffers) ?
		min(count, static_cast<UINT>(ARRAYSIZE(ia.vertexBuffers)) - startSlot) : 0;
	if (trackedCount != count)
		return true;
	DX12_PROF_COUNT("Rm.RuntimeVertexBufferCalls");
	DX12_PROF_ADD_ITEMS("Rm.RuntimeVertexBufferSlots", static_cast<LONG64>(trackedCount));
	const UINT64 slots = trackedCount ? ((UINT64{1} << trackedCount) - 1) << startSlot : 0;
	const bool firstObserved = ia.ObservePropertySlots(DX12HotPathState::iaPropertyEpoch.load(std::memory_order_relaxed), slots);
	if (trackedCount == 1 && views) [[likely]] {
		const UINT64 va = views->BufferLocation;
		const UINT size = views->SizeInBytes;
		const UINT stride = views->StrideInBytes;
		D3D12_VERTEX_BUFFER_VIEW &dst = ia.vertexBuffers[startSlot];
		if (ia.hasVertexBuffer[startSlot] &&
			dst.BufferLocation == va &&
			dst.SizeInBytes == size &&
			dst.StrideInBytes == stride) {
			return firstObserved;
		}
		ia.hasVertexBuffer[startSlot] = true;
		dst.BufferLocation = va;
		dst.SizeInBytes = size;
		dst.StrideInBytes = stride;
		const uint32_t slotBit = 1u << startSlot;
		if (ia.vbAuxDirtyMask & slotBit) [[unlikely]] {
			ia.vbAuxDirtyMask &= ~slotBit;
			ia.vertexBufferHashValid[startSlot] = false;
			ia.vertexBufferHashes[startSlot] = 0;
			ia.vertexBufferHashResolveGeneration[startSlot] = 0;
			// See RememberIndexBuffer: resident Mod state keeps the live view here and
			// resolves the backing resource lazily only for IA-targeted override work.
			if (ia.vertexBufferResolved[startSlot]) {
				ia.vertexBufferResolved[startSlot] = false;
				ia.vertexBufferResources[startSlot] = DX12BufferResourceSummary();
			}
		}
		DX12CommandListRuntime::BumpIaEpoch(state);
		return true;
	}
	bool changedAny = false;
	for (UINT i = 0; i < trackedCount; ++i) {
		const UINT slot = startSlot + i;
		D3D12_VERTEX_BUFFER_VIEW &dst = ia.vertexBuffers[slot];
		if (views) {
			const UINT64 va = views[i].BufferLocation;
			const UINT size = views[i].SizeInBytes;
			const UINT stride = views[i].StrideInBytes;
			// Per-slot change counters removed: the call-level
			// Rm.RuntimeVertexBufferChanged/NoChange pair already records whether the
			// call changed anything, while these two ran once per bound slot.
			if (ia.hasVertexBuffer[slot] &&
				dst.BufferLocation == va &&
				dst.SizeInBytes == size &&
				dst.StrideInBytes == stride)
				continue;
			ia.hasVertexBuffer[slot] = true;
			dst.BufferLocation = va;
			dst.SizeInBytes = size;
			dst.StrideInBytes = stride;
		} else {
			if (!ia.hasVertexBuffer[slot])
				continue;
			ia.hasVertexBuffer[slot] = false;
			dst.BufferLocation = 0;
			dst.SizeInBytes = 0;
			dst.StrideInBytes = 0;
		}
		const uint32_t slotBit = 1u << slot;
		if (ia.vbAuxDirtyMask & slotBit) [[unlikely]] {
			ia.vbAuxDirtyMask &= ~slotBit;
			ia.vertexBufferHashValid[slot] = false;
			ia.vertexBufferHashes[slot] = 0;
			ia.vertexBufferHashResolveGeneration[slot] = 0;
			// See RememberIndexBuffer: resident Mod state keeps the live view here and
			// resolves the backing resource lazily only for IA-targeted override work.
			if (ia.vertexBufferResolved[slot]) {
				ia.vertexBufferResolved[slot] = false;
				ia.vertexBufferResources[slot] = DX12BufferResourceSummary();
			}
		}
		changedAny = true;
	}
	if (changedAny)
		DX12CommandListRuntime::BumpIaEpoch(state);
	return changedAny || firstObserved;
}

bool DX12CommandListRuntime::RememberVertexBuffers(
	ID3D12GraphicsCommandList *commandList, UINT startSlot, UINT count,
	const D3D12_VERTEX_BUFFER_VIEW *views)
{
	if (!commandList)
		return true;

	DX12SimulateContext *fastState = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (fastState) {
		return DX12CommandListRuntime::RememberVertexBuffers(fastState, startSlot, count, views);
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	DX12SimulateContext &state = shard.states[commandList];
	const bool changed = DX12CommandListRuntime::RememberVertexBuffers(
		&state, startSlot, count, views);
	ReleaseSRWLockExclusive(&shard.lock);
	return changed;
}

bool DX12CommandListRuntime::RememberPrimitiveTopology(
	DX12SimulateContext *state, D3D12_PRIMITIVE_TOPOLOGY topology)
{
	if (!state)
		return true;
	// A reload can enable IA capture midway through an existing recording.
	const UINT64 generation = DX12ModGetReloadGenerationFast();
	const bool changed = state->ia.primitiveTopology != topology || state->ia.topologyGeneration != generation;
	DX12_PROF_COUNT("Rm.RuntimePrimitiveTopologyCalls");
	if (changed)
		DX12_PROF_COUNT("Rm.RuntimePrimitiveTopologyChanged");
	else
		DX12_PROF_COUNT("Rm.RuntimePrimitiveTopologyNoChange");
	if (!changed)
		return false;
	state->ia.primitiveTopology = topology;
	state->ia.topologyGeneration = generation;
	return true;
}

bool DX12CommandListRuntime::RememberPrimitiveTopology(
	ID3D12GraphicsCommandList *commandList, D3D12_PRIMITIVE_TOPOLOGY topology)
{
	if (!commandList)
		return true;

	DX12SimulateContext *fastState = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (fastState) {
		return DX12CommandListRuntime::RememberPrimitiveTopology(fastState, topology);
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	DX12SimulateContext &state = shard.states[commandList];
	const bool changed = DX12CommandListRuntime::RememberPrimitiveTopology(&state, topology);
	ReleaseSRWLockExclusive(&shard.lock);
	return changed;
}

void DX12CommandListRuntime::BumpIaEpoch(DX12SimulateContext *state)
{
	if (!state)
		return;
	state->iaEpoch++;
	if (!state->iaEpoch)
		state->iaEpoch = 1;
	DX12CommandListRuntime::InvalidateResolvedDrawPlan(state);
}

void DX12CommandListRuntime::BumpIaContentEpoch(DX12SimulateContext *state)
{
	if (!state)
		return;
	state->iaContentEpoch++;
	if (!state->iaContentEpoch)
		state->iaContentEpoch = 1;
}

void DX12CommandListRuntime::BumpIaContentEpoch(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	DX12SimulateContext *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		DX12CommandListRuntime::BumpIaContentEpoch(state);
		return;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	if (it != shard.states.end())
		DX12CommandListRuntime::BumpIaContentEpoch(&it->second);
	ReleaseSRWLockExclusive(&shard.lock);
}

static bool EnsureResolvedIndexBufferForTargets(
	DX12SimulateContext *state,
	bool indexed,
	const DX12IaHashTargetPlan &targetPlan)
{
	if (!state || !targetPlan.RequiresIndexBuffer(indexed) ||
	    !state->ia.hasIndexBuffer || state->ia.indexBufferResolved)
		return false;
	const D3D12_INDEX_BUFFER_VIEW &view = state->ia.indexBuffer;
	if (!view.BufferLocation || !view.SizeInBytes)
		return false;
	DX12BufferResourceSummary summary = {};
	if (!DX12ResolveBufferResourceByGpuVa(
			view.BufferLocation,
			view.SizeInBytes,
			&summary))
		return false;
	state->ia.indexBufferResource = summary;
	state->ia.indexBufferResolved = true;
	return true;
}

static bool EnsureResolvedVertexBuffersForTargets(
	DX12SimulateContext *state,
	const DX12IaHashTargetPlan &targetPlan)
{
	if (!state)
		return false;
	bool resolvedAny = false;
	for (UINT slot = 0; slot < ARRAYSIZE(state->ia.vertexBuffers); ++slot) {
		if (!targetPlan.RequiresVertexBuffer(slot) ||
		    !state->ia.hasVertexBuffer[slot] ||
		    state->ia.vertexBufferResolved[slot])
			continue;
		const D3D12_VERTEX_BUFFER_VIEW &view = state->ia.vertexBuffers[slot];
		if (!view.BufferLocation || !view.SizeInBytes)
			continue;
		DX12BufferResourceSummary summary = {};
		if (!DX12ResolveBufferResourceByGpuVa(
				view.BufferLocation,
				view.SizeInBytes,
				&summary))
			continue;
		state->ia.vertexBufferResources[slot] = summary;
		state->ia.vertexBufferResolved[slot] = true;
		state->ia.vbAuxDirtyMask |= (1u << slot);
		resolvedAny = true;
	}
	return resolvedAny;
}

static bool EnsureResolvedIaResourcesForTargets(
	DX12SimulateContext *state,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed)
{
	const bool resolvedIndex =
		EnsureResolvedIndexBufferForTargets(state, indexed, targetPlan);
	const bool resolvedVertex =
		EnsureResolvedVertexBuffersForTargets(state, targetPlan);
	return resolvedIndex || resolvedVertex;
}

// Draw-count filter: a plan can require texture-override candidates that this
// draw's vertex/index counts cannot possibly match, and the expensive half of
// IA matching (hashing the bound views) must not run for those.
//
// The result is written into a caller-owned plan rather than returned by value.
// Only the scalar requirement set matters to every consumer of a filtered plan
// (Fingerprint, RequiresIndexBuffer/RequiresIndexBufferHash,
// RequiresVertexBuffer), so the filtered plan never carries a descriptor target
// list and the function never copies one: returning the plan by value - and
// copying the source plan's descriptorTargets with it - was a heap allocation
// on every draw that reaches IA hashing, and a second one per IA hash key
// build. When the plan needs no per-target filtering at all, the requirements
// (and the memoised fingerprint that belongs to them) are taken verbatim.
static void FilterIaHashTargetPlanForDrawCounts(
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	UINT vertexCount,
	UINT indexCount,
	DX12IaHashTargetPlan *filteredPlan)
{
	if (!filteredPlan)
		return;
	if (!targetPlan.hasTextureOverrideChecks || targetPlan.requireAllIaBuffers) {
		filteredPlan->AssignRequirementsOnly(targetPlan);
		return;
	}

	filteredPlan->ResetKnown();
	filteredPlan->hasTextureOverrideChecks = targetPlan.hasTextureOverrideChecks;
	filteredPlan->hasDescriptorTargets = targetPlan.hasDescriptorTargets;

	if (targetPlan.requireIndexBufferView || targetPlan.requireIndexBuffer) {
		if (DX12ModHasPotentialIaTextureOverrideTargetByCount(
				true,
				0,
				vertexCount,
				indexCount)) {
			filteredPlan->requireIndexBuffer = targetPlan.requireIndexBuffer;
			filteredPlan->requireIndexBufferView = targetPlan.requireIndexBufferView;
		}
	}

	for (UINT slot = 0; slot < 32; ++slot) {
		if (!targetPlan.RequiresVertexBuffer(slot))
			continue;
		if (!DX12ModHasPotentialIaTextureOverrideTargetByCount(
				false,
				slot,
				vertexCount,
				indexCount)) {
			continue;
		}
		filteredPlan->RequireVertexBuffer(slot);
	}
}


uint32_t DX12CommandListRuntime::GetOrBuildCachedIndexViewHash(DX12ActiveIaState *ia)
{
	if (!ia || !ia->hasIndexBuffer)
		return 0;
	if (!ia->indexBuffer.BufferLocation || !ia->indexBuffer.SizeInBytes)
		return 0;
	// Validity is the buffer resolve epoch plus the slot's own view-change
	// invalidation (RememberIndexBuffer clears this entry whenever the bound
	// view differs). The buffer content generation is deliberately not part of
	// the test: DX12HashIaBufferContentView is metadata-only, so a CPU content
	// write cannot change this value, and gBufferContentGeneration moves for
	// unrelated buffers on nearly every frame.
	const UINT64 resolveGeneration = DX12GetIaHashResolveGeneration();
	if (ia->indexBufferHashValid &&
	    ia->indexBufferHashResolveGeneration == resolveGeneration) {
		DX12_PROF_COUNT("Rm.IaViewHashSlotReuse");
		return ia->indexBufferHash;
	}
	// The cause split (view change vs moved resolve epoch) was removed: every
	// measurement showed 100% of rebuilds caused by a view change and 0% by a
	// moved epoch, so the two counters only restated this one - and they sat on
	// the per-hash hot path.
	DX12_PROF_COUNT("Rm.IaViewHashSlotRebuild");
	ia->indexBufferHash = DX12HashIaBufferContentView(
		ia->indexBuffer.BufferLocation,
		ia->indexBuffer.SizeInBytes,
		0,
		static_cast<UINT>(ia->indexBuffer.Format),
		0);
	ia->indexBufferHashValid = true;
	ia->indexBufferHashResolveGeneration = resolveGeneration;
	return ia->indexBufferHash;
}

void DX12CommandListRuntime::PrepareBoundIndexVerdict(DX12SimulateContext *state)
{
	const auto &decision = state->drawDecision;
	auto &ia = state->ia;
	if (!decision.indexedDrawCandidates || decision.indexedDrawCandidates->empty() ||
		!ia.hasIndexBuffer || ia.indexBufferStaticReplaced ||
		state->staticTemplateIaApplied || decision.staticReplacementReady ||
		decision.pipelineState != state->pipelineState ||
		decision.reloadGeneration != DX12ModGetReloadGenerationFast())
		return;

	const UINT64 resolveGeneration = DX12GetIaHashResolveGeneration();
	if (ia.indexBufferHashValid && ia.indexBufferHashResolveGeneration == resolveGeneration &&
		ia.indexCandidateReloadGeneration == decision.reloadGeneration &&
		ia.indexCandidateHash == ia.indexBufferHash)
		return;

	const uint32_t hash = GetOrBuildCachedIndexViewHash(&ia);
	const auto &candidates = *decision.indexedDrawCandidates;
	ia.indexCandidateAbsent = hash && !std::binary_search(candidates.begin(), candidates.end(), hash);
	ia.indexCandidateHash = hash;
	ia.indexCandidateReloadGeneration = decision.reloadGeneration;
}

uint32_t DX12CommandListRuntime::GetOrBuildCachedVertexViewHash(
	DX12ActiveIaState *ia,
	UINT slot)
{
	if (!ia || slot >= ARRAYSIZE(ia->vertexBuffers) || !ia->hasVertexBuffer[slot])
		return 0;
	const D3D12_VERTEX_BUFFER_VIEW &view = ia->vertexBuffers[slot];
	if (!view.BufferLocation || !view.SizeInBytes)
		return 0;
	// Validity is the buffer resolve epoch plus the slot's own view-change
	// invalidation (RememberVertexBuffers clears this entry whenever the bound
	// view differs). The buffer content generation is deliberately not part of
	// the test: DX12HashIaBufferContentView is metadata-only, so a CPU content
	// write cannot change this value, and gBufferContentGeneration moves for
	// unrelated buffers on nearly every frame.
	const UINT64 resolveGeneration = DX12GetIaHashResolveGeneration();
	if (ia->vertexBufferHashValid[slot] &&
	    ia->vertexBufferHashResolveGeneration[slot] == resolveGeneration) {
		DX12_PROF_COUNT("Rm.IaViewHashSlotReuse");
		return ia->vertexBufferHashes[slot];
	}
	// See GetOrBuildCachedIndexViewHash: the cause split is gone, it only ever
	// restated Rm.IaViewHashSlotRebuild.
	DX12_PROF_COUNT("Rm.IaViewHashSlotRebuild");
	// The authoritative hash function already has a thread-local, exact-key
	// GPUVA L1 and resource L2. Go there directly, just like the IB path:
	// probing the wrapper cache first took a shared shard lock and scanned
	// covering resources on every slot change, even for a warm TLS L1 hit.
	// Neither wrapper lookup nor store publishes resource identity or content;
	// both only cache the same hash. Keep the hash function's resource-token,
	// range-invalidation and unresolved-range validation authoritative.
	ia->vertexBufferHashes[slot] = DX12HashIaBufferContentView(
		view.BufferLocation,
		view.SizeInBytes,
		view.StrideInBytes,
		0,
		slot);
	ia->vertexBufferHashValid[slot] = true;
	ia->vertexBufferHashResolveGeneration[slot] = resolveGeneration;
	ia->vbAuxDirtyMask |= (1u << slot);
	return ia->vertexBufferHashes[slot];
}

bool DX12CommandListRuntime::BuildIaHashStateForTargetsCached(
	DX12ActiveIaState *ia, const DX12IaHashTargetPlan &targetPlan,
	bool indexed, UINT vertexCount, UINT indexCount,
	UINT firstVertex, UINT firstIndex, INT baseVertex, DX12IaHashState *state)
{
	if (!ia)
		return false;
	if (!state)
		return false;
	*state = DX12IaHashState();
	state->vertexBuffers.reserve(8);
	(void)vertexCount;
	(void)indexCount;
	(void)firstVertex;
	(void)firstIndex;
	(void)baseVertex;
	DX12IaHashTargetPlan filteredTargetPlan;
	FilterIaHashTargetPlanForDrawCounts(
		targetPlan,
		indexed,
		vertexCount,
		indexCount,
		&filteredTargetPlan);

	state->vb0PreSkinProducerTag = ia->vb0PreSkinProducerTag;
	if ((filteredTargetPlan.requireIndexBufferView || filteredTargetPlan.requireIndexBuffer || filteredTargetPlan.requireAllIaBuffers) && ia->hasIndexBuffer) {
		const bool requireIndexHash =
			(filteredTargetPlan.requireAllIaBuffers || filteredTargetPlan.requireIndexBuffer) &&
			DX12ModHasPotentialHashedIaTextureOverrideTargetByCount(
				true,
				0,
				vertexCount,
				indexCount);
			state->hasIndexBuffer = true;
			state->indexHash = requireIndexHash ?
				GetOrBuildCachedIndexViewHash(ia) : 0;
			state->indexView = ia->indexBuffer;
	}

	for (UINT slot = 0; slot < ARRAYSIZE(ia->vertexBuffers); ++slot) {
		if (!ia->hasVertexBuffer[slot] || !filteredTargetPlan.RequiresVertexBuffer(slot))
			continue;
		const bool requireVertexHash =
			DX12ModHasPotentialHashedIaTextureOverrideTargetByCount(
				false,
				slot,
				vertexCount,
				indexCount);
		DX12IaBufferHash item;
		item.slot = slot;
		item.hash = requireVertexHash ? GetOrBuildCachedVertexViewHash(ia, slot) : 0;
		item.vertexView = ia->vertexBuffers[slot];
		state->vertexBuffers.push_back(item);
	}

	return state->hasIndexBuffer || !state->vertexBuffers.empty();
}

DX12IaHashStateCacheKey DX12CommandListRuntime::BuildIaHashStateCacheKeyForTargets(
	const DX12ActiveIaState &ia,
	UINT64 iaContentEpoch,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	UINT vertexCount,
	UINT indexCount,
	UINT firstVertex,
	UINT firstIndex,
	INT baseVertex)
{
	DX12IaHashStateCacheKey key;
	key.targetPlanFingerprint = targetPlan.Fingerprint();
	// IA hashes depend on either captured CPU content (covered by the observed
	// resource content generation below) or immutable resource/view metadata.
	// A command-list-wide Dispatch/Copy epoch cannot change either cache input.
	(void)iaContentEpoch;
	key.iaContentEpoch = 0;
	key.bufferContentGeneration = 0xcbf29ce484222325ull;
	key.bufferResolveGeneration = 0x84222325a9582d75ull;
	key.indexed = indexed;
	key.vertexCount = vertexCount;
	key.indexCount = indexCount;
	key.firstVertex = firstVertex;
	key.firstIndex = firstIndex;
	key.baseVertex = baseVertex;
	key.vb0PreSkinProducerTag = ia.vb0PreSkinProducerTag;
	key.iaViewFingerprint = 0x84222325a9582d75ull;
	auto combineResolvedObservation = [&key](
		const DX12BufferResourceSummary &summary, UINT64 salt) {
		if (summary.resource && summary.resourceGeneration) {
			key.bufferContentGeneration =
				DX12IaHashStateCacheKeyHash::Combine(
					key.bufferContentGeneration,
					DX12GetBufferContentGenerationForResource(summary.resource) ^ salt);
			key.bufferResolveGeneration =
				DX12IaHashStateCacheKeyHash::Combine(
					key.bufferResolveGeneration,
					summary.resourceGeneration ^ salt);
			return true;
		}
		return false;
	};
	auto combineObservation = [&key, &combineResolvedObservation](
		UINT64 salt,
		const DX12BufferResourceSummary *cachedSummary) {
		if (cachedSummary && combineResolvedObservation(*cachedSummary, salt))
			return;
		// Unresolved views retain conservative global invalidation. Resolved views
		// no longer inherit unrelated resource/content churn. We keep IA binds
		// lightweight in Mod mode and only resolve GPU VA ownership when a draw
		// actually reaches IA-targeted override evaluation.
		key.usesGlobalFallback = true;
		key.bufferContentGeneration =
			DX12IaHashStateCacheKeyHash::Combine(
				key.bufferContentGeneration,
				DX12GetIaHashContentGeneration() ^ salt);
		key.bufferResolveGeneration =
			DX12IaHashStateCacheKeyHash::Combine(
				key.bufferResolveGeneration,
				DX12GetIaHashResolveGeneration() ^ salt);
	};

	if (targetPlan.RequiresIndexBuffer(indexed)) {
		key.iaViewFingerprint ^= 0x100000001b3ull;
			key.iaViewFingerprint ^= ia.hasIndexBuffer ? 0x7f4a7c15ull : 0x51afd7edull;
			if (ia.hasIndexBuffer) {
				combineObservation(
					0x100000001b3ull,
					ia.indexBufferResolved ? &ia.indexBufferResource : nullptr);
				key.iaViewFingerprint ^= ia.indexBuffer.BufferLocation +
					0x9e3779b97f4a7c15ull + (key.iaViewFingerprint << 6) +
					(key.iaViewFingerprint >> 2);
				key.iaViewFingerprint ^= static_cast<UINT64>(ia.indexBuffer.SizeInBytes) +
				0x9e3779b97f4a7c15ull + (key.iaViewFingerprint << 6) +
				(key.iaViewFingerprint >> 2);
			key.iaViewFingerprint ^= static_cast<UINT64>(ia.indexBuffer.Format) +
				0x9e3779b97f4a7c15ull + (key.iaViewFingerprint << 6) +
				(key.iaViewFingerprint >> 2);
		}
	}

	for (UINT slot = 0; slot < ARRAYSIZE(ia.vertexBuffers); ++slot) {
		if (!targetPlan.RequiresVertexBuffer(slot))
			continue;
		key.iaViewFingerprint ^= static_cast<UINT64>(slot + 1) *
			0x9e3779b97f4a7c15ull;
		key.iaViewFingerprint ^= ia.hasVertexBuffer[slot] ? 0x27d4eb2full : 0x165667b1ull;
		if (!ia.hasVertexBuffer[slot])
			continue;
		combineObservation(
			static_cast<UINT64>(slot + 1) * 0x9e3779b97f4a7c15ull,
			ia.vertexBufferResolved[slot] ? &ia.vertexBufferResources[slot] : nullptr);
		key.iaViewFingerprint ^= ia.vertexBuffers[slot].BufferLocation +
			0x9e3779b97f4a7c15ull + (key.iaViewFingerprint << 6) +
			(key.iaViewFingerprint >> 2);
		key.iaViewFingerprint ^= static_cast<UINT64>(ia.vertexBuffers[slot].SizeInBytes) +
			0x9e3779b97f4a7c15ull + (key.iaViewFingerprint << 6) +
			(key.iaViewFingerprint >> 2);
		key.iaViewFingerprint ^= static_cast<UINT64>(ia.vertexBuffers[slot].StrideInBytes) +
			0x9e3779b97f4a7c15ull + (key.iaViewFingerprint << 6) +
			(key.iaViewFingerprint >> 2);
	}

	if (!key.iaViewFingerprint)
		key.iaViewFingerprint = 1;
	return key;
}

DX12IaHashStateCacheKey DX12CommandListRuntime::BuildIaHashStateCacheKeyForTargetsCached(
	DX12SimulateContext *state,
	UINT cacheSlot,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	UINT vertexCount,
	UINT indexCount,
	UINT firstVertex,
	UINT firstIndex,
	INT baseVertex)
{
	if (!state)
		return DX12IaHashStateCacheKey();
	DX12IaHashTargetPlan filteredTargetPlan;
	FilterIaHashTargetPlanForDrawCounts(
		targetPlan,
		indexed,
		vertexCount,
		indexCount,
		&filteredTargetPlan);
	const UINT64 targetPlanFingerprint = filteredTargetPlan.Fingerprint();
	const bool resolvedAny =
		EnsureResolvedIaResourcesForTargets(state, filteredTargetPlan, indexed);
	DX12IaHashStateCacheKey key;
	DX12IaHashKeyPrefixCacheEntry &entry =
		state->resolvedDraw.iaHashKeyPrefixes[
			cacheSlot % state->resolvedDraw.iaHashKeyPrefixes.size()];
	if (!resolvedAny &&
	    !DX12IaHashKeyPrefixCacheUtils::TryLoadStable(
			entry, state->iaEpoch, targetPlanFingerprint, indexed, &key)) {
		const UINT64 globalContentGeneration = DX12GetIaHashContentGeneration();
		const UINT64 globalResolveGeneration = DX12GetIaHashResolveGeneration();
		if (!DX12IaHashKeyPrefixCacheUtils::TryLoad(
				entry, state->iaEpoch, targetPlanFingerprint, indexed,
				globalContentGeneration, globalResolveGeneration, &key)) {
			key = BuildIaHashStateCacheKeyForTargets(
				state->ia, state->iaContentEpoch, filteredTargetPlan, indexed,
				0, 0, 0, 0, 0);
			DX12IaHashKeyPrefixCacheUtils::Store(
				&entry, state->iaEpoch, targetPlanFingerprint, indexed,
				globalContentGeneration, globalResolveGeneration, key);
		}
	} else if (resolvedAny) {
		// Plan fix E: try the prefix cache before rebuilding. The built key
		// carries exact per-resource generations for resolved targets, and
		// TryLoad only compares the global generations when the key actually
		// fell back to them (usesGlobalFallback), so fully-resolved keys stay
		// cached across unrelated buffer churn that bumps the global
		// generation every frame. Previously this branch rebuilt the key on
		// every draw.
		const UINT64 globalContentGeneration = DX12GetIaHashContentGeneration();
		const UINT64 globalResolveGeneration = DX12GetIaHashResolveGeneration();
		if (!DX12IaHashKeyPrefixCacheUtils::TryLoad(
				entry, state->iaEpoch, targetPlanFingerprint, indexed,
				globalContentGeneration, globalResolveGeneration, &key)) {
			key = BuildIaHashStateCacheKeyForTargets(
				state->ia, state->iaContentEpoch, filteredTargetPlan, indexed,
				0, 0, 0, 0, 0);
			DX12IaHashKeyPrefixCacheUtils::Store(
				&entry, state->iaEpoch, targetPlanFingerprint, indexed,
				globalContentGeneration, globalResolveGeneration, key);
		}
	}
	key.vertexCount = vertexCount;
	key.indexCount = indexCount;
	// firstVertex/firstIndex/baseVertex are intentionally NOT part of the IA
	// hash key: BuildIaHashStateForTargets ignores them (the hash covers the
	// whole bound view, DX11-style), and only the candidate-match stage
	// (match_first_index etc.) consumes them. Keeping them out lets draws
	// that differ only in vertex offsets share the same IA hash cache entry.
	return key;
}

ID3D12PipelineState *DX12CommandListRuntime::GetPipelineState(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return nullptr;

	DX12SimulateContext *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state)
		return state->GamePipeline();

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	ID3D12PipelineState *result =
		it == shard.states.end() ? nullptr : it->second.GamePipeline();
	ReleaseSRWLockShared(&shard.lock);
	return result;
}

const DX12SimulateContext *DX12CommandListRuntime::GetStatePtr(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return nullptr;
	return DX12CommandListRuntime::GetStatePtrFast(commandList);
}

static void DX12RuntimeClearRootTables(DX12SimulateContext *state)
{
	if (!state)
		return;
	for (UINT64 m = state->graphicsRootTableValidMask; m; m &= m - 1)
		state->graphicsRootTables[std::countr_zero(m)].valid = false;
	state->graphicsRootTableValidMask = 0;
	for (UINT64 m = state->computeRootTableValidMask; m; m &= m - 1)
		state->computeRootTables[std::countr_zero(m)].valid = false;
	state->computeRootTableValidMask = 0;
	state->graphicsRootTableValidCount = 0;
	state->computeRootTableValidCount = 0;
}

static void DX12RuntimeInvalidateHeapSummary(
	bool *resolved,
	DX12DescriptorHeapSummary *summary)
{
	if (resolved)
		*resolved = false;
	if (summary)
		*summary = DX12DescriptorHeapSummary();
}

struct RuntimeHeapSummaryTlsEntry
{
	ID3D12DescriptorHeap *heap = nullptr;
	UINT64 retireGen = 0;
	DX12DescriptorHeapSummary summary = {};
};

static bool DX12RuntimeResolveHeapSummary(
	ID3D12DescriptorHeap *heap,
	D3D12_DESCRIPTOR_HEAP_TYPE type,
	DX12DescriptorHeapSummary *summary)
{
	if (!heap || !summary)
		return false;
	static constexpr size_t kHeapSummaryTlsSlots = 16;
	static thread_local std::array<RuntimeHeapSummaryTlsEntry, kHeapSummaryTlsSlots> tlsCache{};
	const UINT64 retireGen = gDescriptorHeapRetireGeneration.load(std::memory_order_acquire);
	const uintptr_t addr = reinterpret_cast<uintptr_t>(heap) >> 5;
	RuntimeHeapSummaryTlsEntry &slot =
		tlsCache[static_cast<size_t>(addr ^ (addr >> 7)) & (kHeapSummaryTlsSlots - 1)];
	if (slot.heap == heap && slot.retireGen == retireGen &&
		slot.summary.type == static_cast<UINT>(type) &&
		slot.summary.increment != 0) {
		*summary = slot.summary;
		return true;
	}
	*summary = DX12DescriptorHeapSummary();
	const bool ok = DX12FindDescriptorHeapByPtr(heap, summary) &&
		summary->heap == heap &&
		summary->type == static_cast<UINT>(type) &&
		summary->increment != 0;
	if (ok && gDescriptorHeapRetireGeneration.load(std::memory_order_acquire) == retireGen) {
		slot.heap = heap;
		slot.retireGen = retireGen;
		slot.summary = *summary;
	}
	return ok;
}

static bool DX12RuntimeFillRootTableFromHeap(
	RootTableState *table,
	const DX12DescriptorHeapSummary &heap,
	bool powerOfTwoIncrement,
	UINT incrementShift)
{
	if (!table || !table->valid ||
			heap.increment == 0 || heap.gpuStart == 0 ||
			table->baseDescriptor.ptr < heap.gpuStart) {
		return false;
	}

	const UINT64 byteOffset = table->baseDescriptor.ptr - heap.gpuStart;
	const UINT64 tableBaseIndex = powerOfTwoIncrement ?
		(byteOffset >> incrementShift) : (byteOffset / heap.increment);
	if (tableBaseIndex >= heap.numDescriptors)
		return false;

	if (!table->runtimeHeapResolved ||
		table->runtimeHeap != heap.heap ||
		table->runtimeHeapVersion != heap.version ||
		table->runtimeHeapGpuStart != heap.gpuStart ||
		table->runtimeHeapIncrement != heap.increment) [[unlikely]] {
		table->runtimeHeapResolved = true;
		table->runtimeHeap = heap.heap;
		table->runtimeHeapType = heap.type;
		table->runtimeHeapCpuStart = heap.cpuStart;
		table->runtimeHeapGpuStart = heap.gpuStart;
		table->runtimeHeapIncrement = heap.increment;
		table->runtimeHeapNumDescriptors = heap.numDescriptors;
		table->runtimeHeapVersion = heap.version;
	}
	const UINT64 tableOffset = powerOfTwoIncrement ?
		(tableBaseIndex << incrementShift) : (tableBaseIndex * heap.increment);
	table->runtimeTableBaseIndex = tableBaseIndex;
	table->runtimeTableCpuStart = heap.cpuStart + static_cast<SIZE_T>(tableOffset);
	table->runtimeTableGpuStart = heap.gpuStart + tableOffset;
	return true;
}

static void DX12RuntimeInvalidateRootTableResolution(
	RootTableState *table)
{
	if (!table || !table->runtimeHeapResolved)
		return;
	table->runtimeHeapResolved = false;
	table->runtimeHeap = nullptr;
	table->runtimeHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	table->runtimeHeapCpuStart = 0;
	table->runtimeHeapGpuStart = 0;
	table->runtimeHeapIncrement = 0;
	table->runtimeHeapNumDescriptors = 0;
	table->runtimeHeapVersion = 0;
	table->runtimeTableBaseIndex = 0;
	table->runtimeTableCpuStart = 0;
	table->runtimeTableGpuStart = 0;
}

static void DX12RuntimeResolveRootTable(
	DX12SimulateContext *state,
	RootTableState *table)
{
	if (!state || !table || !table->valid)
		return;
	if (state->runtimeCbvSrvUavHeapResolved &&
			state->runtimeCbvSrvUavHeap.heap == state->cbvSrvUavHeap &&
			DX12RuntimeFillRootTableFromHeap(
				table, state->runtimeCbvSrvUavHeap,
				state->runtimeCbvSrvUavPowerOfTwo, state->runtimeCbvSrvUavIncrementShift)) {
		return;
	}
	DX12RuntimeInvalidateRootTableResolution(table);
}

static void DX12RuntimeBumpBindingQuerySerial(DX12SimulateContext *state)
{
	if (!state)
		return;
	if (state->bindingQuerySerial == UINT64_MAX)
		state->bindingQuerySerial = 1;
	else
		++state->bindingQuerySerial;
}

static void DX12RuntimeBumpDescriptorQuerySerial(UINT64 *serial)
{
	if (!serial)
		return;
	if (*serial == UINT64_MAX)
		*serial = 1;
	else
		++(*serial);
}

static void DX12RuntimeBumpGraphicsDescriptorQuerySerial(
	DX12SimulateContext *state)
{
	if (!state)
		return;
	DX12RuntimeBumpDescriptorQuerySerial(&state->graphicsDescriptorQuerySerial);
}

static void DX12RuntimeBumpRootBindingRevision(
	std::array<UINT64, MaxRootParameters> *revisions,
	UINT rootParameterIndex)
{
	if (!revisions || rootParameterIndex >= revisions->size())
		return;
	DX12RuntimeBumpDescriptorQuerySerial(&(*revisions)[rootParameterIndex]);
}

static void DX12RuntimeBumpAllRootBindingRevisions(
	std::array<UINT64, MaxRootParameters> *revisions)
{
	if (!revisions)
		return;
	for (UINT root = 0; root < revisions->size(); ++root)
		DX12RuntimeBumpRootBindingRevision(revisions, root);
}

static void DX12RuntimeBumpComputeDescriptorQuerySerial(
	DX12SimulateContext *state)
{
	if (!state)
		return;
	DX12RuntimeBumpDescriptorQuerySerial(&state->computeDescriptorQuerySerial);
}

// Descriptor queries only depend on root parameters that can expose CBV/SRV/UAV
// bindings to the compute shader.  Keep the conservative behaviour until the
// current root signature has been parsed; once the mask is known, churn on an
// unrelated parameter must not invalidate the descriptor-query cache.
static bool DX12RuntimeComputeDescriptorQueryUsesRoot(
	const DX12SimulateContext *state, UINT rootParameterIndex)
{
	if (!state || rootParameterIndex >= MaxRootParameters ||
		!state->computeRootUsedMaskValid)
		return true;
	return (state->computeRootUsedMask & (1ull << rootParameterIndex)) != 0;
}

static void DX12RuntimeBumpComputeDescriptorBindingVersion(
	DX12SimulateContext *state)
{
	if (!state)
		return;
	DX12RuntimeBumpDescriptorQuerySerial(
		&state->computeDescriptorBindingVersion);
}

static void DX12RuntimeBumpComputeBindingSerial(DX12SimulateContext *state)
{
	if (!state)
		return;
	++state->computeBindingSerial;
	if (!state->computeBindingSerial)
		state->computeBindingSerial = 1;
}

void DX12CommandListRuntime::SetDescriptorHeaps(
	DX12SimulateContext *state,
	ID3D12DescriptorHeap *cbvSrvUavHeap,
	ID3D12DescriptorHeap *samplerHeap)
{
	if (!state)
		return;
	if (DX12StoreCbv::enabled.load(std::memory_order_relaxed))
		DX12StoreCbv::ObserveHeap(*state, cbvSrvUavHeap);
	const bool changed =
		state->cbvSrvUavHeap != cbvSrvUavHeap ||
		state->samplerHeap != samplerHeap;
	if (!changed)
		return;

	state->cbvSrvUavHeap = cbvSrvUavHeap;
	state->cbvSrvUavHeapHasReservedSlots = cbvSrvUavHeap &&
		DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed) &&
		DX12DirectDraw::GetLogicalHeapCount(cbvSrvUavHeap) != 0;
	state->samplerHeap = samplerHeap;
	// Cache the heap content version at bind time so the draw hot path never
	// takes the global descriptor lock (see cbvSrvUavHeapVersion comment).
	state->cbvSrvUavHeapVersion =
		DX12GetDescriptorHeapVersion(cbvSrvUavHeap);
	// Match DX11's "bind now, resolve later" policy: descriptor heap identity is
	// the hot-path state we need to preserve, while heap summaries can be filled
	// lazily the moment a draw actually needs descriptor inspection.
	DX12RuntimeInvalidateHeapSummary(
		&state->runtimeCbvSrvUavHeapResolved,
		&state->runtimeCbvSrvUavHeap);
	DX12RuntimeInvalidateHeapSummary(
		&state->runtimeSamplerHeapResolved,
		&state->runtimeSamplerHeap);
	// Resolve the heap summaries at bind time (a handful of calls per frame)
	// so the dispatch hot path never has to take the global descriptor lock
	// to map a GPU descriptor handle back to a heap. The summaries are pure
	// identity + layout data: the version field may age, but slot arithmetic
	// stays valid for the lifetime of the heap and content changes are still
	// caught by the descriptor query serial on the draw/dispatch path.
	state->runtimeCbvSrvUavHeapResolved =
		DX12RuntimeResolveHeapSummary(
			cbvSrvUavHeap,
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
			&state->runtimeCbvSrvUavHeap);
	if (state->runtimeCbvSrvUavHeapResolved && state->cbvSrvUavHeapVersion)
		state->runtimeCbvSrvUavHeap.version = state->cbvSrvUavHeapVersion;
	state->runtimeCbvSrvUavPowerOfTwo = state->runtimeCbvSrvUavHeapResolved &&
		std::has_single_bit(state->runtimeCbvSrvUavHeap.increment);
	state->runtimeCbvSrvUavIncrementShift = state->runtimeCbvSrvUavPowerOfTwo ?
		static_cast<UINT>(std::countr_zero(state->runtimeCbvSrvUavHeap.increment)) : 0u;
	state->runtimeSamplerHeapResolved =
		DX12RuntimeResolveHeapSummary(
			samplerHeap,
			D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
			&state->runtimeSamplerHeap);
	DX12RuntimeClearRootTables(state);
	// Heap swap invalidates every table-based binding (DXVK: whole mask dirty).
	state->computeRootDirtyMask = ~0ull;
	DX12RuntimeBumpGraphicsDescriptorQuerySerial(state);
	DX12RuntimeBumpComputeDescriptorQuerySerial(state);
	DX12RuntimeBumpAllRootBindingRevisions(
		&state->graphicsRootBindingRevisions);
	DX12RuntimeBumpAllRootBindingRevisions(
		&state->computeRootBindingRevisions);
	DX12RuntimeBumpComputeDescriptorBindingVersion(state);
	DX12RuntimeBumpBindingQuerySerial(state);
	DX12CommandListRuntime::InvalidateResolvedDrawPlan(state);
}

void DX12CommandListRuntime::SetDescriptorHeaps(
	ID3D12GraphicsCommandList *commandList,
	ID3D12DescriptorHeap *cbvSrvUavHeap,
	ID3D12DescriptorHeap *samplerHeap)
{
	if (!commandList)
		return;

	DX12SimulateContext *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		DX12CommandListRuntime::SetDescriptorHeaps(state, cbvSrvUavHeap, samplerHeap);
		return;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	if (it != shard.states.end())
		DX12CommandListRuntime::SetDescriptorHeaps(&it->second, cbvSrvUavHeap, samplerHeap);
	ReleaseSRWLockExclusive(&shard.lock);
}

struct ComputeRootMaskEntry
{
	ID3D12RootSignature *signature = nullptr;
	UINT64 epoch = 0;
	UINT64 usedMask = 0;
	bool valid = false;
};

bool DX12CommandListRuntime::RememberComputeRootSignature(
	DX12SimulateContext *state,
	ID3D12RootSignature *rootSignature)
{
	if (!state)
		return true;
	bool firstObservation = false;
	if (auto *observed = state->srvObservations[1].Observe(DX12HotPathState::srvPropertyEpoch[1].load(std::memory_order_relaxed)))
		firstObservation = !std::exchange(observed->signature, true);
	if (state->computeRootSignature == rootSignature)
		return firstObservation;

	state->computeRootSignature = rootSignature;
	state->inlineLayoutGeneration = DX12ModGetReloadGenerationFast();
	state->rootBufferGeneration = 0;
	state->unknownIndirectRoots = 0;
	state->inlineWriteGeneration = 0;
	// Root signature change can rewrite every binding: mark all root
	// parameters dirty (DXVK: bindingsDirty = all bits).
	state->computeRootDirtyMask = ~0ull;
	state->computeRootUsedMaskValid = false;
	// Cache rootSignature -> computeRootUsedMask per thread guarded by
	// gDX12RootSignatureEpoch so SetComputeRootSignature avoids taking
	// gDescriptorLock and deep-copying DX12RootSignatureSummary vectors.
	if (rootSignature) {
		static constexpr size_t kComputeRootMaskSlots = 16;
		static thread_local std::array<ComputeRootMaskEntry, kComputeRootMaskSlots> tlsMaskCache{};
		const UINT64 epoch = gDX12RootSignatureEpoch.load(std::memory_order_acquire);
		const uintptr_t addr = reinterpret_cast<uintptr_t>(rootSignature) >> 4;
		ComputeRootMaskEntry &cached = tlsMaskCache[static_cast<size_t>(addr ^ (addr >> 6)) & (kComputeRootMaskSlots - 1)];
		if (cached.signature == rootSignature && cached.epoch == epoch) {
			state->computeRootUsedMask = cached.usedMask;
			state->computeRootUsedMaskValid = cached.valid;
		} else {
			DX12RootSignatureSummary summary;
			bool maskValid = false;
			UINT64 usedMask = 0;
			if (DX12GetRootSignatureSummary(rootSignature, &summary) && summary.parsed) {
				for (const DX12RootParameterSummary &parameter : summary.parameters) {
					if (parameter.rootParameterIndex >= MaxRootParameters)
						continue;
					bool affectsPreSkinBindings =
						parameter.parameterType !=
							D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
					for (const DX12RootDescriptorRangeSummary &range : parameter.ranges) {
						if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ||
							range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
							range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
							affectsPreSkinBindings = true;
							break;
						}
					}
					if (affectsPreSkinBindings)
						usedMask |= 1ull << parameter.rootParameterIndex;
				}
				maskValid = true;
			}
			const UINT64 resolvedEpoch = gDX12RootSignatureEpoch.load(std::memory_order_acquire);
			if (resolvedEpoch == epoch)
				cached = {rootSignature, resolvedEpoch, usedMask, maskValid};
			state->computeRootUsedMask = usedMask;
			state->computeRootUsedMaskValid = maskValid;
		}
	}
	ClearComputeRootBindings(state);
	DX12RuntimeBumpAllRootBindingRevisions(
		&state->computeRootBindingRevisions);
	DX12RuntimeBumpComputeBindingSerial(state);
	DX12RuntimeBumpComputeDescriptorQuerySerial(state);
	DX12RuntimeBumpComputeDescriptorBindingVersion(state);
	DX12RuntimeBumpBindingQuerySerial(state);
	return true;
}

bool DX12CommandListRuntime::RememberGraphicsRootSignature(
	DX12SimulateContext *state,
	ID3D12RootSignature *rootSignature)
{
	if (!state)
		return true;
	bool firstObservation = false;
	if (auto *observed = state->srvObservations[0].Observe(DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed)))
		firstObservation = !std::exchange(observed->signature, true);
	if (state->graphicsRootSignature == rootSignature)
		return firstObservation;

	state->graphicsRootSignature = rootSignature;
	for (UINT64 m = state->graphicsRootTableValidMask; m; m &= m - 1)
		state->graphicsRootTables[std::countr_zero(m)].valid = false;
	for (UINT64 m = state->graphicsRootDescriptorValidMask; m; m &= m - 1)
		state->graphicsRootDescriptors[std::countr_zero(m)].valid = false;
	for (UINT64 m = state->graphicsRootConstantValidMask; m; m &= m - 1) {
		auto &c = state->graphicsRootConstants[std::countr_zero(m)];
		c.valid = false;
		c.rootParameterIndex = 0;
		c.maxSet = 0;
	}
	state->graphicsRootTableValidMask = 0;
	state->graphicsRootDescriptorValidMask = 0;
	state->graphicsRootConstantValidMask = 0;
	state->graphicsRootTableValidCount = 0;
	DX12RuntimeBumpGraphicsDescriptorQuerySerial(state);
	DX12RuntimeBumpAllRootBindingRevisions(
		&state->graphicsRootBindingRevisions);
	DX12RuntimeBumpBindingQuerySerial(state);
	DX12CommandListRuntime::InvalidateResolvedDrawPlan(state);
	return true;
}

bool DX12CommandListRuntime::RememberGraphicsRootSignature(
	ID3D12GraphicsCommandList *commandList,
	ID3D12RootSignature *rootSignature)
{
	if (!commandList)
		return true;

	DX12SimulateContext *state =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		return DX12CommandListRuntime::RememberGraphicsRootSignature(
			state, rootSignature);
	}

	DX12CommandListRuntimeShard &shard =
		DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	bool changed = true;
	if (it != shard.states.end()) {
		changed = DX12CommandListRuntime::RememberGraphicsRootSignature(
			&it->second, rootSignature);
	}
	ReleaseSRWLockExclusive(&shard.lock);
	return changed;
}

bool DX12CommandListRuntime::RememberComputeRootSignature(
	ID3D12GraphicsCommandList *commandList,
	ID3D12RootSignature *rootSignature)
{
	if (!commandList)
		return true;

	DX12SimulateContext *state =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		return DX12CommandListRuntime::RememberComputeRootSignature(
			state, rootSignature);
	}

	DX12CommandListRuntimeShard &shard =
		DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	bool changed = true;
	if (it != shard.states.end()) {
		changed = DX12CommandListRuntime::RememberComputeRootSignature(
			&it->second, rootSignature);
	}
	ReleaseSRWLockExclusive(&shard.lock);
	return changed;
}

bool DX12CommandListRuntime::RememberRootDescriptorTable(
	DX12SimulateContext *state,
	bool graphics,
	UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
{
	if (!state || rootParameterIndex >= MaxRootParameters)
		return true;
	const unsigned stage = graphics ? 0 : 1;
	bool firstObservation = false;
	if (auto *observed = state->srvObservations[stage].Observe(DX12HotPathState::srvPropertyEpoch[stage].load(std::memory_order_relaxed))) {
		const UINT64 bit = UINT64{1} << rootParameterIndex;
		firstObservation = !(observed->roots & bit);
		observed->roots |= bit;
	}
	if (DX12StoreCbv::enabled.load(std::memory_order_relaxed))
		DX12StoreCbv::Observe(*state, graphics, rootParameterIndex, baseDescriptor.ptr ? DX12StoreCbv::Table : 0);
	RootTableState &table = graphics ?
		state->graphicsRootTables[rootParameterIndex] :
		state->computeRootTables[rootParameterIndex];
	if (table.valid && table.baseDescriptor.ptr == baseDescriptor.ptr)
		return firstObservation;
	if (!table.valid) {
		if (graphics) {
			++state->graphicsRootTableValidCount;
			state->graphicsRootTableValidMask |= UINT64{1} << rootParameterIndex;
		} else {
			++state->computeRootTableValidCount;
			state->computeRootTableValidMask |= UINT64{1} << rootParameterIndex;
		}
	}
	// No zero-fill of the whole RootTableState here: the three plain fields are
	// all assigned on the next two lines, and DX12RuntimeResolveRootTable below
	// unconditionally invalidates the eleven runtime* fields. The struct
	// assignment that used to sit here wrote each of them twice.
	table.valid = true;
	table.rootParameterIndex = rootParameterIndex;
	table.baseDescriptor = baseDescriptor;
	// Fill the table's runtime heap fields at bind time from the cached heap
	// summary (pure arithmetic, no global lock). The dispatch path can then
	// compute descriptor slots without reverse-mapping the GPU handle.
	DX12RuntimeResolveRootTable(state, &table);
	if (!graphics) {
		state->computeBindingSerial++;
		if (!state->computeBindingSerial)
			state->computeBindingSerial = 1;
		// DXVK-style: mark this root parameter dirty instead of relying on
		// the global serial alone. The mask lets probe/collect skip bindings
		// that the current root signature does not use.
		state->computeRootDirtyMask |= 1ull << rootParameterIndex;
		const bool affectsDescriptorQueries =
			DX12RuntimeComputeDescriptorQueryUsesRoot(
				state, rootParameterIndex);
		if (affectsDescriptorQueries) {
			DX12RuntimeBumpComputeDescriptorQuerySerial(state);
			DX12RuntimeBumpComputeDescriptorBindingVersion(state);
		}
		DX12RuntimeBumpRootBindingRevision(
			&state->computeRootBindingRevisions, rootParameterIndex);
	} else {
		DX12RuntimeBumpGraphicsDescriptorQuerySerial(state);
		DX12RuntimeBumpRootBindingRevision(
			&state->graphicsRootBindingRevisions, rootParameterIndex);
	}
	DX12RuntimeBumpBindingQuerySerial(state);
	return true;
}

bool DX12CommandListRuntime::RememberRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList,
	bool graphics,
	UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
{
	if (!commandList)
		return true;

	DX12SimulateContext *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		return DX12CommandListRuntime::RememberRootDescriptorTable(
			state, graphics, rootParameterIndex, baseDescriptor);
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	bool changed = true;
	if (it != shard.states.end()) {
		changed = DX12CommandListRuntime::RememberRootDescriptorTable(
			&it->second, graphics, rootParameterIndex, baseDescriptor);
	}
	ReleaseSRWLockExclusive(&shard.lock);
	return changed;
}

void DX12CommandListRuntime::RememberGraphicsRootDescriptor(
	DX12SimulateContext *state,
	UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type,
	D3D12_GPU_VIRTUAL_ADDRESS address)
{
	if (!state || rootParameterIndex >= MaxRootParameters)
		return;

	if (type == D3D12_ROOT_PARAMETER_TYPE_SRV || type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
		if (auto *observed = state->srvObservations[0].Observe(DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed)))
			observed->roots |= UINT64{1} << rootParameterIndex;
	}
	if (type == D3D12_ROOT_PARAMETER_TYPE_CBV && DX12StoreCbv::enabled.load(std::memory_order_relaxed))
		DX12StoreCbv::Observe(*state, true, rootParameterIndex, DX12StoreCbv::UploadIdentity(address, 1));
	RootDescriptorState &descriptor =
		state->graphicsRootDescriptors[rootParameterIndex];
	const bool newValid = address != 0;
	if (descriptor.valid == newValid &&
		descriptor.rootParameterIndex == rootParameterIndex &&
		descriptor.type == type &&
		descriptor.address == address) {
		return;
	}

	descriptor.valid = newValid;
	if (newValid)
		state->graphicsRootDescriptorValidMask |= UINT64{1} << rootParameterIndex;
	else
		state->graphicsRootDescriptorValidMask &= ~(UINT64{1} << rootParameterIndex);
	descriptor.rootParameterIndex = rootParameterIndex;
	descriptor.type = type;
	descriptor.address = address;
	DX12RuntimeBumpGraphicsDescriptorQuerySerial(state);
	DX12RuntimeBumpRootBindingRevision(
		&state->graphicsRootBindingRevisions, rootParameterIndex);
	DX12RuntimeBumpBindingQuerySerial(state);
}

void DX12CommandListRuntime::RememberGraphicsRootDescriptor(
	ID3D12GraphicsCommandList *commandList,
	UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type,
	D3D12_GPU_VIRTUAL_ADDRESS address)
{
	if (!commandList)
		return;

	DX12SimulateContext *state =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		DX12CommandListRuntime::RememberGraphicsRootDescriptor(
			state, rootParameterIndex, type, address);
		return;
	}

	DX12CommandListRuntimeShard &shard =
		DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	if (it != shard.states.end()) {
		DX12CommandListRuntime::RememberGraphicsRootDescriptor(
			&it->second, rootParameterIndex, type, address);
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12CommandListRuntime::RememberComputeRootDescriptor(
	DX12SimulateContext *state,
	UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type,
	D3D12_GPU_VIRTUAL_ADDRESS address)
{
	if (!state || rootParameterIndex >= MaxRootParameters)
		return;

	if (state->unknownIndirectRoots)
		state->unknownIndirectRoots &= ~(UINT64{1} << rootParameterIndex);
	if (DX12HotPathState::HasAnyFlag(DX12HotPathState::HookWorkFlags, DX12HotPathState::FLAG_CUSTOM_COMPUTE)) {
		const UINT64 generation = DX12ModGetReloadGenerationFast();
		if (state->rootBufferGeneration != generation) {
			state->observedRootBuffers = 0;
			state->rootBufferGeneration = generation;
		}
		state->observedRootBuffers |= UINT64{1} << rootParameterIndex;
	}
	if (type == D3D12_ROOT_PARAMETER_TYPE_SRV || type == D3D12_ROOT_PARAMETER_TYPE_CBV || type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
		if (auto *observed = state->srvObservations[1].Observe(DX12HotPathState::srvPropertyEpoch[1].load(std::memory_order_relaxed)))
			observed->roots |= UINT64{1} << rootParameterIndex;
	}
	if (type == D3D12_ROOT_PARAMETER_TYPE_CBV && DX12StoreCbv::enabled.load(std::memory_order_relaxed))
		DX12StoreCbv::Observe(*state, false, rootParameterIndex, DX12StoreCbv::UploadIdentity(address, 1));
	RootDescriptorState &descriptor =
		state->computeRootDescriptors[rootParameterIndex];
	const bool newValid = address != 0;
	if (descriptor.valid == newValid &&
		descriptor.rootParameterIndex == rootParameterIndex &&
		descriptor.type == type &&
		descriptor.address == address) {
		return;
	}

	descriptor.valid = newValid;
	descriptor.rootParameterIndex = rootParameterIndex;
	descriptor.type = type;
	descriptor.address = address;
	const UINT64 bit = UINT64{1} << rootParameterIndex;
	if (newValid)
		state->computeRootDescriptorValidMask |= bit;
	else
		state->computeRootDescriptorValidMask &= ~bit;
	state->computeRootDirtyMask |= 1ull << rootParameterIndex;
	DX12RuntimeBumpComputeBindingSerial(state);
	if (DX12RuntimeComputeDescriptorQueryUsesRoot(
			state, rootParameterIndex))
		DX12RuntimeBumpComputeDescriptorQuerySerial(state);
	DX12RuntimeBumpRootBindingRevision(
		&state->computeRootBindingRevisions, rootParameterIndex);
	DX12RuntimeBumpBindingQuerySerial(state);
}

void DX12CommandListRuntime::RememberComputeRootDescriptor(
	ID3D12GraphicsCommandList *commandList,
	UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type,
	D3D12_GPU_VIRTUAL_ADDRESS address)
{
	if (!commandList)
		return;

	DX12SimulateContext *state =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		DX12CommandListRuntime::RememberComputeRootDescriptor(
			state, rootParameterIndex, type, address);
		return;
	}

	DX12CommandListRuntimeShard &shard =
		DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	if (it != shard.states.end()) {
		DX12CommandListRuntime::RememberComputeRootDescriptor(
			&it->second, rootParameterIndex, type, address);
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12CommandListRuntime::RememberGraphicsRoot32BitConstants(
	DX12SimulateContext *state,
	UINT rootParameterIndex,
	UINT destOffset,
	UINT count,
	const void *values)
{
	if (!state || rootParameterIndex >= MaxRootParameters)
		return;

	RootConstantsState &constants =
		state->graphicsRootConstants[rootParameterIndex];
	if (DX12BindingTracker::SetRootConstantsLocked(
			&constants, rootParameterIndex, destOffset, count, values)) {
		if (constants.valid)
			state->graphicsRootConstantValidMask |= UINT64{1} << rootParameterIndex;
		DX12RuntimeBumpBindingQuerySerial(state);
	}
}

void DX12CommandListRuntime::RememberGraphicsRoot32BitConstants(
	ID3D12GraphicsCommandList *commandList,
	UINT rootParameterIndex,
	UINT destOffset,
	UINT count,
	const void *values)
{
	if (!commandList)
		return;

	DX12SimulateContext *state =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		DX12CommandListRuntime::RememberGraphicsRoot32BitConstants(
			state, rootParameterIndex, destOffset, count, values);
		return;
	}

	DX12CommandListRuntimeShard &shard =
		DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	if (it != shard.states.end()) {
		DX12CommandListRuntime::RememberGraphicsRoot32BitConstants(
			&it->second, rootParameterIndex, destOffset, count, values);
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12CommandListRuntime::RememberComputeRoot32BitConstants(
	DX12SimulateContext *state,
	UINT rootParameterIndex,
	UINT destOffset,
	UINT count,
	const void *values)
{
	if (!state || rootParameterIndex >= MaxRootParameters)
		return;

	if (values && count && destOffset < 64 &&
		(state->unknownIndirectRoots || DX12HotPathState::HasAnyFlag(DX12HotPathState::HookWorkFlags,
			DX12HotPathState::FLAG_CUSTOM_COMPUTE | DX12HotPathState::FLAG_DISPATCH_BINDINGS))) {
		const UINT64 generation = DX12ModGetReloadGenerationFast();
		if (state->inlineWriteGeneration != generation) {
			state->inlineConstantWrites.fill(0);
			state->inlineWriteGeneration = generation;
		}
		const UINT words = (std::min)(count, 64u - destOffset);
		state->inlineConstantWrites[rootParameterIndex] |= (~UINT64{0} >> (64 - words)) << destOffset;
		if (state->unknownIndirectRoots & (UINT64{1} << rootParameterIndex)) {
			DX12RootSignatureSummary layout;
			if (DX12GetRootSignatureSummary(state->computeRootSignature, &layout) && rootParameterIndex < layout.parameters.size()) {
				const UINT required = layout.parameters[rootParameterIndex].num32BitValues;
				if (required && required <= 64) {
					const UINT64 mask = ~UINT64{0} >> (64 - required);
					if ((state->inlineConstantWrites[rootParameterIndex] & mask) == mask)
						state->unknownIndirectRoots &= ~(UINT64{1} << rootParameterIndex);
				}
			}
		}
	}

	RootConstantsState &constants =
		state->computeRootConstants[rootParameterIndex];
	if (DX12BindingTracker::SetRootConstantsLocked(
			&constants, rootParameterIndex, destOffset, count, values)) {
		if (constants.valid)
			state->computeRootConstantValidMask |= UINT64{1} << rootParameterIndex;
		state->computeRootDirtyMask |= 1ull << rootParameterIndex;
		DX12RuntimeBumpComputeBindingSerial(state);
		DX12RuntimeBumpBindingQuerySerial(state);
	}
}

void DX12CommandListRuntime::RememberComputeRoot32BitConstants(
	ID3D12GraphicsCommandList *commandList,
	UINT rootParameterIndex,
	UINT destOffset,
	UINT count,
	const void *values)
{
	if (!commandList)
		return;

	DX12SimulateContext *state =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		DX12CommandListRuntime::RememberComputeRoot32BitConstants(
			state, rootParameterIndex, destOffset, count, values);
		return;
	}

	DX12CommandListRuntimeShard &shard =
		DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	if (it != shard.states.end()) {
		DX12CommandListRuntime::RememberComputeRoot32BitConstants(
			&it->second, rootParameterIndex, destOffset, count, values);
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

bool DX12CommandListRuntime::GetDescriptorHeaps(
	ID3D12GraphicsCommandList *commandList,
	ID3D12DescriptorHeap **cbvSrvUavHeap,
	ID3D12DescriptorHeap **samplerHeap)
{
	if (cbvSrvUavHeap)
		*cbvSrvUavHeap = nullptr;
	if (samplerHeap)
		*samplerHeap = nullptr;
	if (!commandList)
		return false;

	DX12SimulateContext *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state) {
		if (cbvSrvUavHeap)
			*cbvSrvUavHeap = state->cbvSrvUavHeap;
		if (samplerHeap)
			*samplerHeap = state->samplerHeap;
		return true;
	}

	DX12CommandListRuntimeShard &shard = DX12CommandListRuntime::ShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	std::unordered_map<ID3D12GraphicsCommandList*, DX12SimulateContext>::iterator it =
		shard.states.find(commandList);
	bool found = false;
	if (it != shard.states.end()) {
		if (cbvSrvUavHeap)
			*cbvSrvUavHeap = it->second.cbvSrvUavHeap;
		if (samplerHeap)
			*samplerHeap = it->second.samplerHeap;
		found = true;
	}
	ReleaseSRWLockShared(&shard.lock);
	return found;
}


void DX12CommandListLifecycle::Register(
	ID3D12GraphicsCommandList *commandList,
	ID3D12PipelineState *initialState)
{
	if (!commandList)
		return;

	DX12CommandListRuntime::Register(commandList);
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList);
	if (tracking.trackBindings ||
	    DX12ModNeedsPreSkinningBindingTracking()) {
		const bool inserted = DX12BindingTracker::RegisterCommandList(commandList);
		if (inserted)
			DX12BindingTracker::ResetCommandList(commandList, initialState);
	}
}

void DX12CommandListLifecycle::Unregister(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	DX12ModForgetPreSkinOutputResizesForCommandList(commandList);
	DX12ModForgetPreSkinReplacementForCommandList(commandList);
	DX12ModDropPendingDrawSrvRestore(commandList);
	DX12ModForgetPendingPreSkinSubmissionsForCommandList(commandList);
	DX12ModForgetBundleMirrorSession(commandList);
	DX12BindingTracker::UnregisterCommandList(commandList);
	DX12HuntUnregisterCommandList(commandList);
	DX12CommandListRuntime::Unregister(commandList);
}

void DX12CommandListLifecycle::Reset(
	ID3D12GraphicsCommandList *commandList,
	ID3D12PipelineState *initialState)
{
	if (!commandList)
		return;

	DX12ModForgetPreSkinOutputResizesForCommandList(commandList);
	DX12ModForgetPreSkinReplacementForCommandList(commandList);
	DX12ModDropPendingDrawSrvRestore(commandList);
	DX12ModForgetPendingPreSkinSubmissionsForCommandList(commandList);
	DX12SimulateContext *state =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (state)
		state->recordingComputeResources.reset();
	DX12ModForgetBundleMirrorSession(commandList);
	const DX12CommandListTrackingState tracking =
		DX12CommandListRuntime::GetTrackingState(state);
	if (tracking.trackBindings ||
	    DX12ModNeedsPreSkinningBindingTracking()) {
		DX12_DIAG_QPC(begin);
		DX12BindingTracker::ResetCommandList(commandList, initialState);
		DX12_PROF_CPU_STAGE(
			"CommandListReset",
			"binding_tracker_reset",
			0,
			1,
			DX12_DIAG_ELAPSED_US(begin));
	}
	// DX12CommandListRuntime::Reset (invoked by the wrapper just before this
	// lifecycle pass) already ran RememberPipelineState with the same
	// initialState and fully reset the IA/static-template state; repeating
	// either here paid a second TLS lookup plus a redundant ~10KB IA rewrite
	// per command-list Reset. Only the IA epoch bump remains unique: it
	// invalidates IA-keyed caches from the previous recording.
	if (tracking.trackHuntIa || DX12ModHasActiveShaderOverrides()) {
		DX12_DIAG_QPC(begin);
		if (state)
			DX12CommandListRuntime::BumpIaEpoch(state);
		DX12_PROF_CPU_STAGE(
			"CommandListReset",
			"reset_ia",
			0,
			1,
			DX12_DIAG_ELAPSED_US(begin));
	}
	if (tracking.trackPsoState || tracking.trackHuntIa) {
		DX12_DIAG_QPC(begin);
		DX12HuntResetCommandList(commandList, initialState);
		DX12_PROF_CPU_STAGE(
			"CommandListReset",
			"hunt_reset",
			0,
			1,
			DX12_DIAG_ELAPSED_US(begin));
	}
}

void DX12CommandListLifecycle::ClearState(
	ID3D12GraphicsCommandList *commandList,
	ID3D12PipelineState *pipelineState)
{
	if (!commandList)
		return;

	// ClearState resets every binding including descriptor heaps: a deferred
	// draw-SRV restore refers to a binding session that no longer exists.
	// Drop it quietly; the shadow trackers are reset below.
	DX12ModDropPendingDrawSrvRestore(commandList);
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList);
	if (tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "clear_state");
	if (tracking.trackBindings || DX12ModNeedsPreSkinningBindingTracking())
		DX12BindingTracker::ResetCommandList(commandList, pipelineState);
	DX12CommandListRuntime::Reset(commandList, pipelineState);
	if (DX12HuntIsEnabled())
		DX12HuntResetCommandList(commandList, pipelineState);
}

void DX12CommandListLifecycle::InvalidateAfterExecuteBundle(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	// A bundle may leave root, descriptor, PSO and IA state in the parent, but
	// its independently recorded state cannot be reconstructed by the parent
	// tracker without replaying the bundle stream. Mark the parent unknown so a
	// later Mod never mirrors stale tables or matches stale IA/PSO state.
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList);
	if (tracking.trackBindings || DX12ModNeedsPreSkinningBindingTracking())
		DX12BindingTracker::ResetCommandList(commandList, nullptr);
	DX12CommandListRuntime::Reset(commandList, nullptr);
	if (tracking.trackPsoState || tracking.trackHuntIa)
		DX12HuntResetCommandList(commandList, nullptr);
}

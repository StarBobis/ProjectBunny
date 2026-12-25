#pragma once

// Simulate-context draw/compute templates and resolved runtime state.
// Split out of Core/DX12CommandState.h; include that umbrella header from existing code.
#include "../DX12Diagnostics.h"
#include "../../../common/DrawCallParameters.h"
#include "DX12CallerOutputs.h"
#include "DX12TextureTransitions.h"
#include "DX12BinaryPipeline.h"
#include "DX12IaHashCaches.h"
#include <functional>
#include <memory>
#include <unordered_map>

#include "DX12StoreCbv.h"

class DX12RecordingBufferSnapshots;
class DX12RecordingComputeResources;
class DX12DrawSrvPendingRestore;
struct DX12TextureView;

struct DX12DrawSrvPendingRestoreDeleter
{
	void operator()(DX12DrawSrvPendingRestore *ptr) const noexcept;
};

class DX12InlinePendingDrawSrvRestoreSlot
{
public:
	DX12InlinePendingDrawSrvRestoreSlot() = default;
	DX12InlinePendingDrawSrvRestoreSlot(const DX12InlinePendingDrawSrvRestoreSlot &) noexcept {}
	DX12InlinePendingDrawSrvRestoreSlot &operator=(const DX12InlinePendingDrawSrvRestoreSlot &other) noexcept
	{
		if (this != &other) {
			entry.reset();
			active = false;
		}
		return *this;
	}
	DX12InlinePendingDrawSrvRestoreSlot(DX12InlinePendingDrawSrvRestoreSlot &&other) noexcept
		: entry(std::move(other.entry)), active(other.active)
	{
		other.active = false;
	}
	DX12InlinePendingDrawSrvRestoreSlot &operator=(DX12InlinePendingDrawSrvRestoreSlot &&other) noexcept
	{
		if (this != &other) {
			entry = std::move(other.entry);
			active = other.active;
			other.active = false;
		}
		return *this;
	}

	std::unique_ptr<DX12DrawSrvPendingRestore, DX12DrawSrvPendingRestoreDeleter> entry;
	bool active = false;
};

class DX12SimulateContextDrawTemplate
{
public:
	static constexpr size_t DirectIaCandidateSetCount = 512;
	static constexpr size_t DirectIaCandidateWayCount = 8;
	static constexpr size_t ResidentDrawNegativeEntryCount = 128;
	static_assert((DirectIaCandidateSetCount & (DirectIaCandidateSetCount - 1)) == 0,
		"Direct IA candidate set count must be a power of two");
	static_assert((ResidentDrawNegativeEntryCount & (ResidentDrawNegativeEntryCount - 1)) == 0,
		"Resident draw negative entry count must be a power of two");

	class ResolvedPlanState
	{
	public:
		bool dirty = true;
		UINT64 invalidationSerial = 1;
	};

	class CachedIaHashBuildEntry
	{
	public:
		bool valid = false;
		bool hasState = false;
		DX12IaHashStateCacheKey key;
		DX12IaHashState state;
	};

	class DirectIaCandidateEntry
	{
	public:
		bool valid = false;
		bool hasCandidate = false;
		UINT64 age = 0;
		size_t tag = 0;
		DX12IaHashStateCacheKey iaKey;
		UINT instanceCount = 0;
		UINT firstInstance = 0;
	};

	class DirectIaCandidateCache
	{
	public:
		using Entries = std::array<DirectIaCandidateEntry,
			DirectIaCandidateSetCount * DirectIaCandidateWayCount>;

		DirectIaCandidateCache() = default;

		DirectIaCandidateCache(const DirectIaCandidateCache &)
		{
		}

		DirectIaCandidateCache &operator=(const DirectIaCandidateCache &other)
		{
			if (this != &other) {
				entries.reset();
				clock = 0;
			}
			return *this;
		}

		DirectIaCandidateCache(DirectIaCandidateCache &&) noexcept = default;
		DirectIaCandidateCache &operator=(DirectIaCandidateCache &&) noexcept = default;

		Entries *EnsureEntries()
		{
			if (!entries)
				entries = std::make_unique<Entries>();
			return entries.get();
		}

		std::unique_ptr<Entries> entries;
		UINT64 clock = 0;
	};

	class IaTargetPresenceEntry
	{
	public:
		bool valid = false;
		bool hasTarget = false;
		UINT64 iaEpoch = 0;
		UINT64 targetPlanFingerprint = 0;
		bool indexed = false;
	};

	// IA-state-level negative cache: when the compiled prefilter tables are
	// draw-count independent (gIaPrefilterCountSensitive == 0), "this IA state
	// has no override candidate" is a property of the bound buffer views alone
	// (DX11: hash saved at bind time, map lookup miss ends the draw). Caching it
	// here lets every draw that shares the same IA bindings skip the whole
	// per-draw candidate chain. Keyed on those views rather than on the IA
	// mutation epoch - see DX12IaStateNegativeSignature.
	DX12IaStateNegativeCache iaStateNegative;

	DX12IaHashStateCache iaHashStateCache;
	// Direct-target and full-target key prefixes. Resolved IA resources carry
	// their own content/lifetime generations; global epochs are only consulted
	// for unresolved fallback keys.
	std::array<DX12IaHashKeyPrefixCacheEntry, 2> iaHashKeyPrefixes;
	CachedIaHashBuildEntry lastDirectIaHashBuild;
	CachedIaHashBuildEntry lastFullIaHashBuild;
	// Candidate matching is separate from IA-state materialization. Entries are
	// keyed by the complete resolved IA identity plus the draw inputs that do not
	// belong to the IA hash state itself.
	DirectIaCandidateCache directIaCandidateCache;
	// IA target-presence checks depend only on the resident IA bindings, the
	// compiled target plan, and indexed mode. Keep both semantics separately:
	// direct checks consider descriptor targets while full checks do not.
	IaTargetPresenceEntry directIaTargetPresence;
	IaTargetPresenceEntry fullIaTargetPresence;
	// Exact direct-mapped resident cache: the common repeated negative draw is a
	// handful of integer comparisons, with no 32-slot scan or unordered lookup.
	std::array<DX12ResidentDrawNegativeEntry,
		ResidentDrawNegativeEntryCount> residentDrawNegativeCache;
	// Unlike IA caches, a resolved plan describes the current command-list
	// bindings and must never survive Reset or a graphics-state transition.
	ResolvedPlanState plan;
	// Bound-state draw-result cache: captures the full PSO/IA/descriptor
	// identity so repeated draws with unchanged state skip the entire
	// dynamic decision chain (IA hash, descriptor match, resource hash).
	DX12BoundDrawResultCache boundDrawResult;
};

class DX12ResolvedDrawRuntimeStateUtils
{
public:
	static void InvalidatePlan(DX12SimulateContextDrawTemplate *state);
};

class DX12SimulateContextComputeTemplate
{
public:
	bool bindingsValid = false;
	bool bindingsFoundAny = false;
	bool bindingsUseRootValues = false;
	UINT64 bindingsDescriptorVersion = 0;
	UINT64 bindingsDescriptorQuerySerial = 0;
	UINT64 bindingsHeapVersion = 0;
	UINT64 bindingsDependencyFingerprint = 0;
	ID3D12DescriptorHeap *bindingsHeap = nullptr;
	ID3D12RootSignature *bindingsRootSignature = nullptr;
	// Exact root-binding identity snapshot for cache validation. The game
	// re-binds compute root tables on every dispatch (and bumps
	// computeBindingSerial / root revisions), which made the previous
	// serial/revision validation miss on every dispatch and forced a full
	// binding re-collect per dispatch. Same root signature + same root
	// table/descriptor identities + same observed slot versions prove the
	// collected bindings are identical, so the cache hits across re-binds.
	std::array<UINT64, MaxRootParameters> bindingsRootIdentities;
	std::array<bool, MaxRootParameters> bindingsRootValid;
	std::vector<UINT> observedSlots;
	std::vector<UINT64> observedSlotVersions;
	std::vector<UINT64> observedSlotValueIds;
	// Content-addressed per-slot snapshot for cache validation across
	// descriptor-ring rotation: (root, offset-from-table-base, version,
	// valueId). Validation recomputes the current absolute slot from the
	// current table base, so the cache can hit when the game re-binds the
	// same descriptor values at a different ring location. This is the DX12
	// model - value identity is authoritative and the GPU handle / ring slot
	// is transient - instead of DX11's binding-slot identity.
	struct RuntimeObservedSlot
	{
		UINT root = 0;
		UINT offset = 0;
		UINT64 version = 0;
		UINT64 valueId = 0;
	};
	std::vector<RuntimeObservedSlot> bindingsObservedSlots;
	// Table GPU base pointer captured at store time. Validation may skip the
	// slot identity read when the heap lifetime and write version match and
	// every observed table still points at the same base. A moved table means
	// the ring rotated and the new slots must be re-validated even if no
	// descriptor write happened since the last check.
	std::array<UINT64, MaxRootParameters> bindingsRootTableBases = {};
	std::vector<DX12CurrentComputeUavBinding> uavs;
	std::vector<DX12CurrentComputeUavBinding> srvs;
	std::vector<DX12CurrentComputeUavBinding> cbvs;
	std::vector<DX12CurrentRootConstants> rootConstants;
	// Local lock-free probe verdict cache: (csHash, probeFingerprint,
	// reloadGeneration) -> applied + dispatch override. Recording is
	// single-threaded per command list and this template survives Reset, so
	// repeated dispatches across frames hit here instead of taking the
	// global mod lock + map lookup on every dispatch.
	struct LocalProbeCacheEntry
	{
		UINT64 reloadGeneration = 0;
		uint64_t csHash = 0;
		UINT64 fingerprint = 0;
		UINT64 bindingDependencyFingerprint = 0;
		UINT64 bufferContentGeneration = 0;
		UINT64 iaContentEpoch = 0;
		UINT64 bindingSerial = 0;
		bool applied = false;
		bool valid = false;
		bool handlingSkip = false;
		bool hasDispatch = false;
		UINT groupsX = 0;
		UINT groupsY = 0;
		UINT groupsZ = 0;
	};
	static constexpr size_t LocalProbeCacheCount = 32;
	std::array<LocalProbeCacheEntry, LocalProbeCacheCount> localProbeCache = {};

	static size_t LocalProbeCacheSlot(
		UINT64 fingerprint, uint64_t csHash)
	{
		return static_cast<size_t>(
			(fingerprint ^ (csHash * 0x9e3779b97f4a7c15ull)) &
			(LocalProbeCacheCount - 1));
	}

	UINT64 bindingFingerprintDependency = 0;
	UINT64 bindingFingerprint = 0;
	UINT64 probeBindingDependencyFingerprint = 0;
	UINT64 probeFingerprint = 0;
	uint64_t probeCsHash = 0;
	UINT64 probeReloadGeneration = 0;
	UINT64 probeBindingSerial = 0;
	UINT64 probeIaContentEpoch = 0;
	// Global buffer-content generation at probe time: per-list epochs miss
	// content rewritten in place via CopyDescriptors / Map by other lists,
	// which would otherwise let the negative probe cache hit with a stale
	// "no replacement" verdict and make PreSkin replacement flicker on/off.
	UINT64 probeBufferContentGeneration = 0;
	bool probeResultValid = false;
	bool probeApplied = false;
	bool probeDispatchHandlingSkip = false;
	bool probeDispatchHasDispatch = false;
	UINT probeGroupsX = 0;
	UINT probeGroupsY = 0;
	UINT probeGroupsZ = 0;
};

class DX12ResolvedDescriptorQueryRuntimeState
{
public:
	bool valid = false;
	bool foundAny = false;
	bool compute = false;
	bool usesRootRevisions = false;
	UINT rangeType = UINT_MAX;
	UINT64 heapVersion = 0;
	UINT64 descriptorQuerySerial = 0;
	ID3D12DescriptorHeap *bindingsHeap = nullptr;
	// Root-binding snapshot used for cache validation. Revisions/serial bump
	// on every re-bind even when the game binds the same descriptors again,
	// which forced a full re-collect on every draw in binding-churn games
	// (e.g. ZZZ rebinds per draw; heapVersion changes thousands of times per
	// frame). Instead validate the exact bound identity: the GPU handle of
	// each root table / root descriptor. Same identity + same observed slot
	// versions => the collected bindings are identical, so the cache can hit
	// across re-binds. Content changes of observed slots are caught by
	// observedSlotVersions below.
	ID3D12RootSignature *rootSignature = nullptr;
	std::array<UINT64, MaxRootParameters> rootBindingIdentities;
	std::array<bool, MaxRootParameters> rootBindingValid;
	std::vector<UINT> rootParameters;
	std::vector<UINT64> rootRevisions;
	std::vector<UINT> observedSlots;
	std::vector<UINT64> observedSlotVersions;
	std::vector<UINT64> observedSlotValueIds;
	std::vector<DX12CurrentComputeUavBinding> bindings;
};

class DX12ResolvedGraphicsSrvBinding
{
public:
	DX12CurrentShaderResourceBinding binding;
	uint32_t resourceHash = 0;
	uint32_t descriptorHash = 0;
};

class DX12GraphicsSrvCacheKey
{
public:
	ID3D12DescriptorHeap *heap = nullptr;
	UINT64 heapVersion = 0;
	UINT64 heapLifetimeSerial = 0;
	UINT64 textureHashGeneration = 0;
	UINT64 rootSerial = 0;
	UINT64 bufferRangeGeneration = 0;

	bool operator==(const DX12GraphicsSrvCacheKey &) const = default;
};

class DX12ResolvedGraphicsSrvRuntimeState
{
public:
	bool valid = false;
	DX12GraphicsSrvCacheKey key;
	std::vector<DX12ResolvedGraphicsSrvBinding> bindings;
};

struct DX12BoundSrvObservations {
	UINT64 epoch = 0;
	UINT64 roots = 0;
	bool signature = false, heap = false;

	DX12BoundSrvObservations *Observe(UINT64 current) {
		if (!(current & 1))
			return nullptr;
		if (epoch != current)
			*this = {current};
		return this;
	}

	bool HasSignature(UINT64 current) const {
		return (current & 1) && current == epoch && signature;
	}

	bool CanRead(UINT64 current, UINT root, bool rootDescriptor) const {
		return HasSignature(current) && (rootDescriptor || heap) &&
			root < 64 && (roots & (UINT64{1} << root));
	}
};

class DX12SimulateContext
{
public:
	struct ObservedBufferState
	{
		UINT64 resourceGeneration;
		D3D12_RESOURCE_STATES state;
	};

	// Reusable generation-stamped flat open-addressed hash table for observed
	// compute buffer barrier states. Lazily allocated on first insert so lists
	// that never observe compute buffer barriers pay zero heap allocations, and
	// Clear() is an O(1) generation increment with zero operator new/delete.
	class ObservedBufferStateTable
	{
	public:
		struct Entry
		{
			ID3D12Resource *first = nullptr;
			ObservedBufferState second = {};
			UINT32 generation = 0;
		};

		static constexpr size_t kInitialCapacity = 256;

		void InsertOrAssign(ID3D12Resource *key, const ObservedBufferState &value)
		{
			if (!key)
				return;
			if (mSlots.empty())
				mSlots.resize(kInitialCapacity);
			size_t mask = mSlots.size() - 1;
			size_t idx = HashKey(key) & mask;
			while (mSlots[idx].generation == mGeneration) {
				if (mSlots[idx].first == key) {
					mSlots[idx].second = value;
					return;
				}
				idx = (idx + 1) & mask;
			}
			if ((mCount + 1) * 10 > mSlots.size() * 7) {
				Grow(mSlots.size() * 2);
				mask = mSlots.size() - 1;
				idx = HashKey(key) & mask;
				while (mSlots[idx].generation == mGeneration)
					idx = (idx + 1) & mask;
			}
			mSlots[idx].first = key;
			mSlots[idx].second = value;
			mSlots[idx].generation = mGeneration;
			++mCount;
		}

		const ObservedBufferState *Find(ID3D12Resource *key) const noexcept
		{
			const Entry *entry = FindEntry(key);
			return entry ? &entry->second : nullptr;
		}

		bool Erase(ID3D12Resource *key) noexcept
		{
			if (!key || mCount == 0 || mSlots.empty())
				return false;
			const size_t mask = mSlots.size() - 1;
			size_t idx = HashKey(key) & mask;
			while (mSlots[idx].generation == mGeneration) {
				if (mSlots[idx].first == key) {
					size_t hole = idx;
					size_t cur = (hole + 1) & mask;
					while (mSlots[cur].generation == mGeneration) {
						const size_t ideal = HashKey(mSlots[cur].first) & mask;
						const size_t distCur = (cur - ideal) & mask;
						const size_t distHole = (hole - ideal) & mask;
						if (distHole < distCur) {
							mSlots[hole] = mSlots[cur];
							hole = cur;
						}
						cur = (cur + 1) & mask;
					}
					mSlots[hole].generation = 0;
					--mCount;
					return true;
				}
				idx = (idx + 1) & mask;
			}
			return false;
		}

		void Clear() noexcept
		{
			if (mCount == 0)
				return;
			mCount = 0;
			++mGeneration;
			if (mGeneration == 0) {
				for (Entry &slot : mSlots)
					slot.generation = 0;
				mGeneration = 1;
			}
		}

		template <class Fn>
		void ForEach(Fn &&fn) const
		{
			if (mCount == 0)
				return;
			for (const Entry &slot : mSlots) {
				if (slot.generation == mGeneration)
					fn(slot.first, slot.second);
			}
		}

		size_t Size() const noexcept { return mCount; }
		bool Empty() const noexcept { return mCount == 0; }
		bool Contains(ID3D12Resource *key) const noexcept { return FindEntry(key) != nullptr; }

		// Lightweight STL-compatible adapters for callers outside CommandState.
		const Entry *find(ID3D12Resource *key) const noexcept { return FindEntry(key); }
		static constexpr const Entry *end() noexcept { return nullptr; }
		size_t size() const noexcept { return mCount; }
		bool empty() const noexcept { return mCount == 0; }
		bool contains(ID3D12Resource *key) const noexcept { return FindEntry(key) != nullptr; }
		void clear() noexcept { Clear(); }
		bool erase(ID3D12Resource *key) noexcept { return Erase(key); }
		void insert_or_assign(ID3D12Resource *key, const ObservedBufferState &value)
		{
			InsertOrAssign(key, value);
		}

	private:
		static size_t HashKey(ID3D12Resource *key) noexcept
		{
			UINT64 v = static_cast<UINT64>(reinterpret_cast<uintptr_t>(key));
			v ^= v >> 33;
			v *= 0xff51afd7ed558ccdull;
			v ^= v >> 33;
			return static_cast<size_t>(v);
		}

		const Entry *FindEntry(ID3D12Resource *key) const noexcept
		{
			if (!key || mCount == 0 || mSlots.empty())
				return nullptr;
			const size_t mask = mSlots.size() - 1;
			size_t idx = HashKey(key) & mask;
			while (mSlots[idx].generation == mGeneration) {
				if (mSlots[idx].first == key)
					return &mSlots[idx];
				idx = (idx + 1) & mask;
			}
			return nullptr;
		}

		void Grow(size_t newCapacity)
		{
			std::vector<Entry> next(newCapacity);
			const size_t nextMask = newCapacity - 1;
			for (const Entry &slot : mSlots) {
				if (slot.generation != mGeneration)
					continue;
				size_t idx = HashKey(slot.first) & nextMask;
				while (next[idx].generation == 1)
					idx = (idx + 1) & nextMask;
				next[idx].first = slot.first;
				next[idx].second = slot.second;
				next[idx].generation = 1;
			}
			mSlots.swap(next);
			mGeneration = 1;
		}

		std::vector<Entry> mSlots;
		size_t mCount = 0;
		UINT32 mGeneration = 1;
	};

	ID3D12PipelineState *pipelineState = nullptr;
	std::array<float, 4> blendFactor{1.f, 1.f, 1.f, 1.f};
	// A direct wrapper starts at zero. A bundle inherits its parent's value
	// at execution, so it can only supply a known value after an explicit set.
	std::optional<std::array<UINT, 2>> stencilRefs;
	// Owned by a wrapped command-list object, across recordings and config reloads.
	std::optional<DrawDispatchNumbers> callNumbers;
	// Shadow the last valid RSSetViewports and RSSetScissorRects on the current recording.
	D3D12_VIEWPORT viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	UINT viewportCount = 0;
	D3D12_RECT scissorRects[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	UINT scissorRectCount = 0;
	struct DepthSnapshotState
	{
		ID3D12Resource *source = nullptr;
		std::wstring destination;
		std::shared_ptr<const DX12TextureView> view;
		UINT64 depthVersion = 0;
	};
	DepthSnapshotState depthSnapshot;
	UINT64 depthWriteVersion = 1;
	IUnknown *commandListIdentity = nullptr;
	bool independentComputeAllowed = true;
	bool inRenderPass = false;
	bool renderPassSuspends = false;
	UINT renderPassColorTargetCount = 0;
	D3D12_CPU_DESCRIPTOR_HANDLE renderPassFirstRtv{};
	D3D12_CPU_DESCRIPTOR_HANDLE renderPassDsv{};
	UINT omColorTargetCount = 0;
	UINT omRtvIncrement = 0;
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> omRtvs{};
	D3D12_CPU_DESCRIPTOR_HANDLE omDsv{};
	bool deferredPassResourcesResolved = false;
	std::array<ID3D12Resource *, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> deferredPassRtvResources{};
	ID3D12Resource *deferredPassDsvResource = nullptr;
	std::vector<std::function<void(ID3D12GraphicsCommandList *)>> deferredRenderPassDraws;

	bool HasDeferredPassTrackedTargets() const
	{
		if (!deferredPassResourcesResolved)
			return false;
		if (deferredPassDsvResource)
			return true;
		for (UINT i = 0; i < omColorTargetCount && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			if (deferredPassRtvResources[i])
				return true;
		}
		return false;
	}

	bool MatchesDeferredPassTargetResource(ID3D12Resource *res) const
	{
		if (!res || !deferredPassResourcesResolved)
			return false;
		if (res == deferredPassDsvResource)
			return true;
		for (UINT i = 0; i < omColorTargetCount && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			if (res == deferredPassRtvResources[i])
				return true;
		}
		return false;
	}

	bool MatchesOmRtvHandle(SIZE_T handlePtr) const
	{
		if (!handlePtr)
			return false;
		for (UINT i = 0; i < omColorTargetCount && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			if (omRtvs[i].ptr == handlePtr)
				return true;
		}
		return false;
	}
	bool hasDepthStencilBound = false;
	bool streamOutputTracked = false;
	UINT streamOutputMask = 0;
	D3D12_STREAM_OUTPUT_BUFFER_VIEW streamOutputViews[D3D12_SO_BUFFER_SLOT_COUNT] = {};
	std::unordered_map<D3D12_GPU_VIRTUAL_ADDRESS, D3D12_GPU_VIRTUAL_ADDRESS> soFilledSizeByBufferVa;
	std::shared_ptr<DX12RecordingBufferSnapshots> recordingBufferSnapshots;
	bool recordedGraphicsWork = false;
	std::shared_ptr<DX12StoreCbv::Recording> storeCbv;
	bool recordingClosed = false;
	std::shared_ptr<DX12RecordingComputeResources> recordingComputeResources;
	DX12CallerOutputs callerOutputs;
	// Reused barrier scratch storage avoids one allocation/free cycle per API call.
	std::vector<D3D12_RESOURCE_BARRIER> barrierScratch;
	ObservedBufferStateTable computeBufferStates;
	DX12TextureTransitions capturedTextureStates;
	UINT64 computeBufferStateGeneration = 0;
	volatile UINT64 computeBindingSerial = 0;
	DX12ActiveIaState ia;
	UINT64 iaEpoch = 1;
	UINT64 iaContentEpoch = 1;
	DX12SimulateContextDrawTemplate resolvedDraw;
	DX12CommandListTrackingCache trackingCache;

	ID3D12DescriptorHeap *cbvSrvUavHeap = nullptr;
	bool cbvSrvUavHeapHasReservedSlots = false;
	ID3D12DescriptorHeap *samplerHeap = nullptr;
	// Heap version at SetDescriptorHeaps. Consumers of live descriptor contents
	// use DX12GetDescriptorHeapVersion to observe later writes to the bound heap.
	UINT64 cbvSrvUavHeapVersion = 0;
	// Last raw SetDescriptorHeaps input. Lets CaptureDescriptorHeaps skip
	// redundant GetDesc resolution when the game re-binds the identical heap
	// set (the resident heap state already reflects it). Only recorded after
	// the resident state was actually updated, and cleared with the rest of
	// the context on command-list Reset.
	UINT lastSetHeapsCount = 0xFFFFFFFF;
	ID3D12DescriptorHeap *lastSetHeapsInput[2] = {};
	bool runtimeCbvSrvUavHeapResolved = false;
	bool runtimeCbvSrvUavPowerOfTwo = false;
	UINT runtimeCbvSrvUavIncrementShift = 0;
	DX12DescriptorHeapSummary runtimeCbvSrvUavHeap = {};
	bool runtimeSamplerHeapResolved = false;
	DX12DescriptorHeapSummary runtimeSamplerHeap = {};
	UINT64 bindingQuerySerial = 1;
	UINT64 graphicsDescriptorQuerySerial = 1;
	UINT64 computeDescriptorQuerySerial = 1;
	UINT64 computeDescriptorBindingVersion = 1;
	// DXVK-style per-root-parameter dirty tracking for compute bindings.
	// RememberComputeRoot*() sets the bit for the changed root parameter
	// instead of bumping one global serial; probe/collect paths clear the
	// mask after they consume it. This keeps "binding churn on unrelated root
	// parameters" from invalidating the whole compute binding cache, exactly
	// like DXVK's bindingsDirty bitmask vs bindingsUsed intersection.
	UINT64 computeRootDirtyMask = 0;
	// Root parameters this compute root signature actually exposes to the
	// shader (from the parsed root signature summary). Only dirty bits that
	// intersect this mask invalidate the binding cache.
	UINT64 computeRootUsedMask = 0;
	bool computeRootUsedMaskValid = false;
	std::array<UINT64, MaxRootParameters> graphicsRootBindingRevisions = {};
	std::array<UINT64, MaxRootParameters> computeRootBindingRevisions = {};
	UINT graphicsRootTableValidCount = 0;
	UINT computeRootTableValidCount = 0;
	static_assert(MaxRootParameters <= 64);
	UINT64 graphicsRootTableValidMask = 0;
	UINT64 graphicsRootDescriptorValidMask = 0;
	UINT64 graphicsRootConstantValidMask = 0;
	UINT64 computeRootTableValidMask = 0;
	UINT64 computeRootDescriptorValidMask = 0;
	UINT64 computeRootConstantValidMask = 0;
	ID3D12RootSignature *graphicsRootSignature = nullptr;
	ID3D12RootSignature *computeRootSignature = nullptr;
	RootTableState graphicsRootTables[MaxRootParameters] = {};
	RootTableState computeRootTables[MaxRootParameters] = {};
	RootDescriptorState graphicsRootDescriptors[MaxRootParameters] = {};
	RootDescriptorState computeRootDescriptors[MaxRootParameters] = {};
	RootConstantsState graphicsRootConstants[MaxRootParameters] = {};
	RootConstantsState computeRootConstants[MaxRootParameters] = {};
	// A mod can restore only words observed since tracking was enabled. A reload
	// or an indirect command may leave the old values in the diagnostic shadow.
	UINT64 rootBufferGeneration = 0, observedRootBuffers = 0;
	UINT64 unknownIndirectRoots = 0;
	DX12BoundSrvObservations srvObservations[2]{};
	UINT64 inlineLayoutGeneration = 0, inlineWriteGeneration = 0;
	std::array<UINT64, MaxRootParameters> inlineConstantWrites{};


	// Replacement PSO cache. First use may query global records; repeated use is direct.
	UINT64 pipelineBindingGeneration = 0;
	UINT64 pipelineShaderFixGeneration = 0;
	UINT64 pipelineRetirementVersion = 0;
	// The game PSO installed on this recording even when draw-plan tracking is idle.
	ID3D12PipelineState *boundGamePipeline = nullptr;
	std::shared_ptr<const DX12BinaryPipeline> boundReplacement;
	unsigned boundExplicitStages = 0;
	ID3D12CommandAllocator *recordingAllocator = nullptr;
	DX12RecordedPipelines *recordingPipelines = nullptr; // Owned by recordingAllocator until its next Reset.

	ID3D12PipelineState *GamePipeline() const
	{
		return boundGamePipeline ? boundGamePipeline : pipelineState;
	}

	ID3D12PipelineState *BoundPipeline() const
	{
		return boundReplacement ? boundReplacement->pipeline.Get() : GamePipeline();
	}

	// Compute shader hash cache, equivalent to DX11 current compute shader state.
	uint64_t cachedCsHash = 0;
	bool cachedCsHashValid = false;

	// Compiled per-PSO dispatch policy. Dispatch consumes this instead of
	// rediscovering non-candidate PreSkin state on every command.
	DX12SimulateContextDispatchExecutionTemplate dispatchDecision;

	// Compiled per-PSO draw policy. Draw consumes this instead of rediscovering
	// PSO shader override metadata on every command.
	DX12SimulateContextDrawExecutionTemplate drawDecision;

	// Plan fix A: lazy static-template IA application. The template's IA
	// replacement is applied once when the template first becomes active on
	// this command list and kept live until the PSO changes or the game
	// explicitly rebinds IA, instead of applying + restoring on every draw
	// (which also bumped iaEpoch every draw and defeated every IA-keyed
	// negative cache). staticTemplateSavedIa snapshots the IA state right
	// before the apply so the restore can put back the exact original views.
	std::shared_ptr<const DX12ModIaReplacement> staticTemplateReplacement;
	bool staticTemplateIaApplied = false;
	DX12ActiveIaState staticTemplateSavedIa;

	// Cached device pointer to eliminate per-draw AcquireModDevice QI overhead.
	// Set during Reset from the command list; device must outlive the command list
	// per DX12 spec (device -> command list is a parent-child relationship).
	ID3D12Device *device = nullptr;
	bool isBundle = false;
	// Last descriptor heap retained for PreSkin retirement on this command list
	// recording. Cleared on Reset/ClearState/Close so Track 3 can skip taking
	// gPreSkinRetireLock on draws 2..N of the same recording.
	ID3D12DescriptorHeap *lastRetainedPreSkinHeap = nullptr;

	DX12SimulateContextComputeTemplate resolvedCompute;
	// Resident descriptor-query results, keyed by descriptor-only serials so
	// unrelated root-constant churn does not invalidate SRV slot lookups.
	std::array<DX12ResolvedDescriptorQueryRuntimeState, 6> resolvedDescriptorQueries;
	DX12ResolvedGraphicsSrvRuntimeState resolvedGraphicsSrvs;
	// Inline per-command-list deferred draw-SRV restore slot. Lazily allocated
	// on first draw-SRV apply and reused in place across draws and resets to
	// avoid global shard locks and per-draw 4.6 KB allocations/copies.
	DX12InlinePendingDrawSrvRestoreSlot pendingDrawSrvRestore;
};

struct DX12BarrierResourceMeta
{
	UINT64 generation = 0;
	D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
};

void DX12ObserveComputeResourceBarriersWithMeta(
	DX12SimulateContext *state,
	UINT count,
	const D3D12_RESOURCE_BARRIER *barriers,
	const DX12BarrierResourceMeta *meta,
	UINT metaCount);

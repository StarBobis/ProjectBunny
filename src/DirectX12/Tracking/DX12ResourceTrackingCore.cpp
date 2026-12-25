// DX12ResourceTrackingCore: resource/descriptor tracking state, recording and invalidation.
// Split from DX12ResourceTracking.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <array>
#include <intrin.h>



SRWLOCK gResourceLock = SRWLOCK_INIT;
SRWLOCK gDescriptorLock = SRWLOCK_INIT;
std::shared_mutex gDescriptorHistoryLock;
std::vector<RootSignatureRecord> gRootSignatures;
static UINT64 gRootSignatureRegistrationGeneration = 0;
std::vector<std::shared_ptr<DescriptorHeapRecord>> gDescriptorHeaps;
std::atomic<uint64_t> gDescriptorHeapRetireGeneration{1};
std::vector<size_t> gFreeDescriptorHeapSlots;
std::unordered_map<ID3D12RootSignature*, size_t> gRootSignatureByPtr;
std::unordered_map<ID3D12DescriptorHeap*, size_t> gDescriptorHeapByPtr;
std::map<SIZE_T, size_t> gDescriptorHeapByCpuStart;
std::unordered_map<SIZE_T, DescriptorRecord> gDescriptorByCpuHandle;
std::vector<PsoRootRecord> gPsoRoots;
std::unordered_map<UINT64, size_t> gPsoRootByIndex;
std::vector<ResourceRecord> gResources;
std::vector<size_t> gFreeResourceSlots;
size_t gLiveResourceCount = 0;
static std::vector<std::unique_ptr<DX12ResourcePublishedState>> gResourcePublishedStates;
std::unordered_map<ID3D12Resource*, size_t> gResourceByPtr;
// Reverse ownership for gResourceByPtr. Resource invalidation used to scan
// every live pointer (roughly 20k in the target game) to find the one or two
// aliases for a released resource. Keep those aliases at their owning index
// so release is O(alias count), not O(all live resources).
static std::vector<std::vector<ID3D12Resource*>> gResourceAliasesByIndex;
std::map<UINT64, size_t> gBufferResourceByGpuVa;
std::map<UINT64, BufferResolveCacheEntry> gBufferResolveCache;
GpuVaWrapperShard gGpuVaWrapperShards[kGpuVaWrapperShardCount];
std::atomic<UINT64> gGpuVaWrapperSerial{1};
std::atomic<UINT64> gBufferResolveGeneration{1};
std::atomic<UINT64> gResourceIdentityGeneration{1};
std::atomic<UINT64> gDescriptorQuerySerial{1};
bool gCleanupRegistered = false;
UINT64 gResourcesRecordedFromCreate = 0;
static UINT64 gDescriptorEpoch = 0;
static UINT64 gDescriptorHistorySession = 0;
static UINT64 gDescriptorHistoryFirstEpoch = 0;

static constexpr size_t kResourceGenCacheSets = 1024;
static constexpr size_t kResourceGenCacheWays = 2;
struct alignas(64) ResourceGenEpochSlot
{
	std::atomic<UINT64> epoch{1};
};
static std::array<ResourceGenEpochSlot, kResourceGenCacheSets> gResourceGenEpochs;

static size_t ResourceGenSlot(ID3D12Resource *resource)
{
	const uintptr_t addr = reinterpret_cast<uintptr_t>(resource) >> 4;
	return static_cast<size_t>(addr ^ (addr >> 10) ^ (addr >> 20)) & (kResourceGenCacheSets - 1);
}

static void BumpResourceGenEpochLocked(ID3D12Resource *resource)
{
	if (resource)
		gResourceGenEpochs[ResourceGenSlot(resource)].epoch.fetch_add(1, std::memory_order_release);
}

static void BumpAllResourceGenEpochsLocked()
{
	for (auto &slot : gResourceGenEpochs)
		slot.epoch.fetch_add(1, std::memory_order_release);
}

struct TrackedResourceTlsEntry
{
	ID3D12Resource *resource = nullptr;
	UINT64 epoch = 0;
	UINT64 generation = 0;
	D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
	bool found = false;
	bool hasHeapType = false;
	bool gpuCopyMarked = false;
	UINT heapType = 0;
	UINT64 gpuVirtualAddress = 0;
	D3D12_RESOURCE_DESC desc = {};
};

struct TrackedResourceTlsSet
{
	TrackedResourceTlsEntry ways[kResourceGenCacheWays]{};
	uint8_t victim = 0;
};

static TrackedResourceTlsEntry &ResolveTrackedResourceTls(
	ID3D12Resource *resource, bool markGpuCopyWritten = false)
{
	static thread_local std::array<TrackedResourceTlsSet, kResourceGenCacheSets> tlsCache{};
	const size_t setIdx = ResourceGenSlot(resource);
	const auto &slotEpoch = gResourceGenEpochs[setIdx].epoch;
	const UINT64 epoch = slotEpoch.load(std::memory_order_acquire);
	TrackedResourceTlsSet &set = tlsCache[setIdx];
	if (set.ways[0].resource == resource && set.ways[0].epoch == epoch) {
		set.victim = 1;
		return set.ways[0];
	}
	if (set.ways[1].resource == resource && set.ways[1].epoch == epoch) {
		set.victim = 0;
		return set.ways[1];
	}

	TrackedResourceTlsEntry fresh{};
	fresh.resource = resource;
	AcquireSRWLockShared(&gResourceLock);
	const auto found = gResourceByPtr.find(resource);
	if (found != gResourceByPtr.end() && found->second < gResources.size()) {
		auto &record = gResources[found->second];
		if (record.resource) {
			fresh.found = true;
			fresh.generation = record.identityGeneration;
			fresh.dimension = record.desc.Dimension;
			fresh.desc = record.desc;
			fresh.gpuVirtualAddress = record.gpuVirtualAddress;
			fresh.heapType = static_cast<UINT>(record.heapType);
			fresh.hasHeapType = record.hasHeapType;
			const bool isDefaultBuffer =
				record.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
				record.hasHeapType && record.heapType == D3D12_HEAP_TYPE_DEFAULT;
			if (markGpuCopyWritten && isDefaultBuffer) {
				std::atomic_ref<uint32_t>(record.gpuCopyWritten).store(1u, std::memory_order_release);
				fresh.gpuCopyMarked = true;
			} else if (isDefaultBuffer) {
				fresh.gpuCopyMarked = std::atomic_ref<uint32_t>(
					record.gpuCopyWritten).load(std::memory_order_relaxed) != 0;
			}
		}
	}
	fresh.epoch = slotEpoch.load(std::memory_order_relaxed);
	ReleaseSRWLockShared(&gResourceLock);

	size_t wayIdx;
	if (!set.ways[0].resource || set.ways[0].epoch != fresh.epoch)
		wayIdx = 0;
	else if (!set.ways[1].resource || set.ways[1].epoch != fresh.epoch)
		wayIdx = 1;
	else
		wayIdx = set.victim & 1u;
	set.victim = static_cast<uint8_t>(wayIdx ^ 1u);
	set.ways[wayIdx] = fresh;
	return set.ways[wayIdx];
}

UINT64 DX12TrackedResourceGeneration(ID3D12Resource *resource, D3D12_RESOURCE_DIMENSION &dimension)
{
	dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
	if (!resource)
		return 0;
	const TrackedResourceTlsEntry &entry = ResolveTrackedResourceTls(resource);
	if (!entry.found)
		return 0;
	dimension = entry.dimension;
	return entry.generation;
}

bool DX12LookupTrackedResourceFast(
	ID3D12Resource *resource,
	D3D12_RESOURCE_DESC *outDesc,
	UINT64 *outGpuVa,
	UINT *outHeapType,
	bool *outHasHeapType,
	UINT64 *outGeneration)
{
	if (!resource)
		return false;
	const TrackedResourceTlsEntry &entry = ResolveTrackedResourceTls(resource);
	if (!entry.found)
		return false;
	if (outDesc)
		*outDesc = entry.desc;
	if (outGpuVa)
		*outGpuVa = entry.gpuVirtualAddress;
	if (outHeapType)
		*outHeapType = entry.heapType;
	if (outHasHeapType)
		*outHasHeapType = entry.hasHeapType;
	if (outGeneration)
		*outGeneration = entry.generation;
	return true;
}

UINT64 DX12TrackedBufferGeneration(ID3D12Resource *resource)
{
	D3D12_RESOURCE_DIMENSION dimension;
	const auto generation = DX12TrackedResourceGeneration(resource, dimension);
	return dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? generation : 0;
}

// A buffer is registered in every 1 MiB shard it spans (capped at 32 shards =
// 32 MiB): typical <=1 MiB buffers touch only 1 shard instead of up to 16, and
// large streaming/staging vertex buffers still resolve through the wrapper
// index without falling through to gResourceLock.
static constexpr UINT kMaxGpuVaWrapperShardSpan = 32;

void RegisterGpuVaWrapper(UINT64 gpuVa, void *wrapper, const ResourceRecord *record)
{
	if (!gpuVa || !wrapper || !record)
		return;
	UINT64 endVa = 0;
	if (record->gpuVirtualAddressRealEnd > gpuVa) {
		endVa = record->gpuVirtualAddressRealEnd;
	} else if (record->size) {
		endVa = (record->size <= UINT64_MAX - gpuVa) ? (gpuVa + record->size) : UINT64_MAX;
	} else {
		return;
	}
	GpuVaWrapperEntry entry{gpuVa, endVa, record,
		gGpuVaWrapperSerial.fetch_add(1, std::memory_order_relaxed)};
	UINT shard = GpuVaWrapperShardIndex(gpuVa);
	const UINT64 endInclusive = endVa - 1;
	const UINT lastShard = GpuVaWrapperShardIndex(endInclusive);
	UINT spanCount = 0;
	for (;;) {
		GpuVaWrapperShard &current = gGpuVaWrapperShards[shard];
		AcquireSRWLockExclusive(&current.lock);
		current.wrappers.emplace(entry, wrapper);
		const UINT64 prevMin = current.minStartVa.load(std::memory_order_relaxed);
		if (prevMin == 0 || entry.startVa < prevMin)
			current.minStartVa.store(entry.startVa, std::memory_order_release);
		const UINT64 prevMax = current.maxEndVa.load(std::memory_order_relaxed);
		if (entry.endVa > prevMax)
			current.maxEndVa.store(entry.endVa, std::memory_order_release);
		current.entryCount.store(
			static_cast<uint32_t>(current.wrappers.size()),
			std::memory_order_release);
		ReleaseSRWLockExclusive(&current.lock);
		++spanCount;
		if (shard == lastShard || spanCount >= kMaxGpuVaWrapperShardSpan)
			break;
		shard = (shard + 1) & (kGpuVaWrapperShardCount - 1);
	}
}

void UnregisterGpuVaWrapper(UINT64 gpuVa, void *wrapper, UINT64 size)
{
	if (!gpuVa || !wrapper)
		return;
	const UINT64 endVa = size ?
		((size <= UINT64_MAX - gpuVa) ? (gpuVa + size) : UINT64_MAX) : 0;
	UINT shard = GpuVaWrapperShardIndex(gpuVa);
	const UINT64 endInclusive = (size && size - 1 <= UINT64_MAX - gpuVa) ?
		(gpuVa + size - 1) : gpuVa;
	const UINT lastShard = size ?
		GpuVaWrapperShardIndex(endInclusive) :
		shard;
	UINT spanCount = 0;
	for (;;) {
		GpuVaWrapperShard &current = gGpuVaWrapperShards[shard];
		AcquireSRWLockExclusive(&current.lock);
		if (current.wrappers.erase(gpuVa, wrapper)) {
			const uint32_t newCount = static_cast<uint32_t>(current.wrappers.size());
			if (newCount == 0) {
				current.entryCount.store(0, std::memory_order_release);
				current.minStartVa.store(0, std::memory_order_release);
				current.maxEndVa.store(0, std::memory_order_release);
			} else {
				current.entryCount.store(newCount, std::memory_order_release);
				const UINT64 curMin = current.minStartVa.load(std::memory_order_relaxed);
				const UINT64 curMax = current.maxEndVa.load(std::memory_order_relaxed);
				if (gpuVa <= curMin || (endVa && endVa >= curMax)) {
					UINT64 newMin = 0;
					UINT64 newMax = 0;
					current.wrappers.ComputeBounds(&newMin, &newMax);
					current.minStartVa.store(newMin, std::memory_order_release);
					current.maxEndVa.store(newMax, std::memory_order_release);
				}
			}
		}
		ReleaseSRWLockExclusive(&current.lock);
		++spanCount;
		if (shard == lastShard || spanCount >= kMaxGpuVaWrapperShardSpan)
			break;
		shard = (shard + 1) & (kGpuVaWrapperShardCount - 1);
	}
}

// Resolve the GPU virtual address through the shard's compact sorted wrapper
// index.  startVa/endVa are checked inline (32B entries, zero pointer chasing
// on misses); only matching entries dereference the cached ResourceRecord.
bool DX12TryResolveFromGpuVaWrapper(
	UINT64 gpuVirtualAddress, UINT64 size, DX12BufferResourceSummary *summary, ID3D12Resource **retained)
{
	if (retained)
		*retained = nullptr;
	if (!summary || gpuVirtualAddress == 0)
		return false;

	*summary = DX12BufferResourceSummary();
	const UINT64 requestedEnd = gpuVirtualAddress + size;
	if (requestedEnd < gpuVirtualAddress)
		return false;

	GpuVaWrapperShard &shard = GpuVaWrapperShardFor(gpuVirtualAddress);
	if (shard.entryCount.load(std::memory_order_acquire) == 0)
		return false;
	const UINT64 minStart = shard.minStartVa.load(std::memory_order_acquire);
	const UINT64 maxEnd = shard.maxEndVa.load(std::memory_order_acquire);
	if (minStart == 0 || gpuVirtualAddress < minStart || gpuVirtualAddress >= maxEnd)
		return false;

	AcquireSRWLockShared(&shard.lock);
	const size_t count = shard.wrappers.size();
	const GpuVaWrapperEntry *data = shard.wrappers.data();
	const GpuVaWrapperEntry *bestEntry = nullptr;
	UINT64 bestSerial = 0;
	if (count > 0) {
		const size_t ub = shard.wrappers.upper_bound_index(gpuVirtualAddress);
		if (ub > 0) {
			if (shard.wrappers.is_disjoint()) {
				// Common case: non-overlapping buffers sorted by startVa.
				// Only the immediate predecessor can cover gpuVirtualAddress.
				const GpuVaWrapperEntry &e = data[ub - 1];
				if (gpuVirtualAddress < e.endVa && e.record && e.record->resource &&
					e.record->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
					bestEntry = &e;
				}
			} else {
				const UINT64 maxSpan = shard.wrappers.max_span();
				const UINT64 minStartCheck =
					(maxSpan && gpuVirtualAddress > maxSpan) ?
						(gpuVirtualAddress - maxSpan) : 0;
				for (size_t i = ub; i > 0; --i) {
					const GpuVaWrapperEntry &e = data[i - 1];
					if (e.startVa < minStartCheck)
						break;
					if (gpuVirtualAddress >= e.endVa)
						continue;
					const ResourceRecord *rec = e.record;
					if (!rec || !rec->resource ||
						rec->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
						continue;
					// VA reuse: a stale entry from a released resource can share
					// the same VA with the current resource.  The newest
					// registration wins so a lingering entry can never shadow
					// the live resource.
					if (e.serial >= bestSerial) {
						bestEntry = &e;
						bestSerial = e.serial;
					}
				}
			}
		}
	}
	const ResourceRecord *best = bestEntry ? bestEntry->record : nullptr;

	if (!best || (retained && !DX12ResourceSnapshotUtils::TryAddRef(best->resource))) {
		ReleaseSRWLockShared(&shard.lock);
		return false;
	}

	if (retained)
		*retained = best->resource;
	const UINT64 identityGeneration = std::atomic_ref<UINT64>(
		*const_cast<UINT64*>(&best->identityGeneration)).load(std::memory_order_acquire);
	DX12ResourcePublishedState *publishedState = identityGeneration ?
		std::atomic_ref<DX12ResourcePublishedState*>(
			*const_cast<DX12ResourcePublishedState**>(&best->publishedState))
			.load(std::memory_order_acquire) :
		nullptr;
	summary->resource = best->resource;
	summary->resourceGeneration = publishedState ? identityGeneration : 0;
	summary->publishedState = publishedState;
	summary->resourceDesc = best->desc;
	summary->hasResourceDesc = true;
	summary->resourceHeapType = best->hasHeapType ?
		static_cast<UINT>(best->heapType) : 0;
	summary->hasResourceHeapType = best->hasHeapType;
	summary->gpuVirtualAddress = best->gpuVirtualAddress;
	summary->resourceOffset = gpuVirtualAddress - best->gpuVirtualAddress;
	summary->viewSize = size;
	summary->currentState = best->hasCurrentState ?
		static_cast<UINT>(best->currentState) :
		static_cast<UINT>(D3D12_RESOURCE_STATE_COMMON);
	summary->hasCurrentState = best->hasCurrentState;
	summary->stateTrackedByBarrier = best->stateTrackedByBarrier;

	ReleaseSRWLockShared(&shard.lock);
	return true;
}

void DX12StoreCbv::MarkDefaultBufferGpuWritten(ID3D12Resource *resource)
{
	if (!resource)
		return;
	// Lock-free TLS fast path: skip gResourceLock for textures, non-DEFAULT
	// buffers, and already-marked DEFAULT buffers while still recording the
	// one-time write bit even before DX12StoreCbv::enabled turns on (e.g.
	// DEFAULT buffers populated prior to an F10 reload that adds `store =`).
	TrackedResourceTlsEntry &entry = ResolveTrackedResourceTls(resource, true);
	if (!entry.found ||
		entry.dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		!entry.hasHeapType || entry.heapType != D3D12_HEAP_TYPE_DEFAULT ||
		entry.gpuCopyMarked) {
		return;
	}
	AcquireSRWLockShared(&gResourceLock);
	const auto found = gResourceByPtr.find(resource);
	if (found != gResourceByPtr.end() && found->second < gResources.size()) {
		auto &record = gResources[found->second];
		if (record.identityGeneration == entry.generation &&
			record.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
			record.hasHeapType && record.heapType == D3D12_HEAP_TYPE_DEFAULT) {
			std::atomic_ref<uint32_t>(record.gpuCopyWritten).store(1u, std::memory_order_release);
			entry.gpuCopyMarked = true;
		}
	}
	ReleaseSRWLockShared(&gResourceLock);
}

UINT64 DX12StoreCbv::UploadIdentity(D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes)
{
	// Wrapper-local VA records do not carry the global creation identity or heap metadata.
	DX12BufferResourceSummary allocation;
	if (!address || !bytes || !DX12ResolveTrackedBufferResourceByGpuVa(address, bytes, &allocation) ||
		!allocation.hasResourceDesc || allocation.resourceOffset >= allocation.resourceDesc.Width ||
		bytes > allocation.resourceDesc.Width - allocation.resourceOffset || !allocation.hasResourceHeapType)
		return 0;
	if (allocation.resourceHeapType == D3D12_HEAP_TYPE_UPLOAD ||
		allocation.resourceHeapType == D3D12_HEAP_TYPE_GPU_UPLOAD)
		return allocation.resourceGeneration;
	if (allocation.resourceHeapType == D3D12_HEAP_TYPE_DEFAULT) {
		bool gpuWritten = false;
		AcquireSRWLockShared(&gResourceLock);
		const auto found = gResourceByPtr.find(allocation.resource);
		if (found != gResourceByPtr.end() && found->second < gResources.size()) {
			const auto &record = gResources[found->second];
			gpuWritten = record.identityGeneration == allocation.resourceGeneration &&
				!record.hasPlacedHeapRange &&
				std::atomic_ref<uint32_t>(const_cast<uint32_t &>(record.gpuCopyWritten)).load(std::memory_order_acquire) != 0;
		}
		ReleaseSRWLockShared(&gResourceLock);
		return gpuWritten ? allocation.resourceGeneration : 0;
	}
	return 0;
}

Microsoft::WRL::ComPtr<ID3D12Resource> DX12StoreCbv::AcquireBuffer(
	D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes, UINT64 identity, UINT64 &width, bool &isUpload, D3D12_RESOURCE_STATES &state)
{
	isUpload = false;
	state = D3D12_RESOURCE_STATE_COMMON;
	DX12BufferResourceSummary allocation;
	if (!DX12ResolveTrackedBufferResourceByGpuVa(address, bytes, &allocation) || allocation.resourceGeneration != identity)
		return {};
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	AcquireSRWLockShared(&gResourceLock);
	const auto found = gResourceByPtr.find(allocation.resource);
	if (found != gResourceByPtr.end() && found->second < gResources.size()) {
		const auto &record = gResources[found->second];
		// Placed allocation aliases can share the same VA while both objects are
		// live. A root CBV alone cannot identify their physical byte origin.
		const bool uploadHeap = record.hasHeapType &&
			(record.heapType == D3D12_HEAP_TYPE_UPLOAD || record.heapType == D3D12_HEAP_TYPE_GPU_UPLOAD);
		const bool writtenDefaultHeap = record.hasHeapType &&
			record.heapType == D3D12_HEAP_TYPE_DEFAULT &&
			std::atomic_ref<uint32_t>(const_cast<uint32_t &>(record.gpuCopyWritten)).load(std::memory_order_acquire) != 0;
		if (record.identityGeneration == identity && !record.hasPlacedHeapRange &&
			(uploadHeap || writtenDefaultHeap) &&
			address >= record.gpuVirtualAddress && address < record.gpuVirtualAddressRealEnd &&
			bytes <= record.gpuVirtualAddressRealEnd - address && DX12ResourceSnapshotUtils::TryAddRef(record.resource)) {
			width = record.desc.Width;
			isUpload = uploadHeap;
			state = record.hasCurrentState ? record.currentState : D3D12_RESOURCE_STATE_COMMON;
			resource.Attach(record.resource);
		}
	}
	ReleaseSRWLockShared(&gResourceLock);
	return resource;
}

Microsoft::WRL::ComPtr<ID3D12Resource> DX12StoreCbv::AcquireUpload(
	D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes, UINT64 identity, UINT64 &width)
{
	bool isUpload = false;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
	auto resource = AcquireBuffer(address, bytes, identity, width, isUpload, state);
	return isUpload ? resource : Microsoft::WRL::ComPtr<ID3D12Resource>{};
}

UINT64 gBufferResolveInvalidationEpoch = 0;
std::atomic<UINT64> gBufferResolveInvalidationEpochAtomic{0};
std::atomic<UINT64> gBufferResolveDestroyEpochAtomic{0};
DX12BufferResolveInvalidatedRange gBufferResolveInvalidatedRanges[kDX12BufferResolveInvalidationHistoryCapacity] = {};

// Canonical identity cache: avoids per-call COM QueryInterface overhead.
static std::unordered_map<ID3D12Resource*, ID3D12Resource*> gCanonicalCache;
static SRWLOCK gCanonicalCacheLock = SRWLOCK_INIT;

static DX12ResourcePublishedState *EnsureResourcePublishedStateLocked(size_t index)
{
	if (index >= gResourcePublishedStates.size())
		gResourcePublishedStates.resize(index + 1);
	if (!gResourcePublishedStates[index])
		gResourcePublishedStates[index] =
			std::make_unique<DX12ResourcePublishedState>();
	return gResourcePublishedStates[index].get();
}

static bool DescriptorHeapSlotOccupied(const DescriptorHeapRecord &heap, UINT slot)
{
	return slot < heap.occupied.size() && heap.occupied[slot] != 0;
}

static bool DescriptorHeapIsShaderVisible(const DescriptorHeapRecord &heap)
{
	return (heap.desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
}

static DescriptorRecord *DescriptorHeapSlot(DescriptorHeapRecord *heap, UINT slot)
{
	if (!heap || !DescriptorHeapSlotOccupied(*heap, slot) || slot >= heap->slots.size())
		return nullptr;
	return &heap->slots[slot];
}

static const DescriptorRecord *DescriptorHeapSlot(const DescriptorHeapRecord *heap, UINT slot)
{
	if (!heap || !DescriptorHeapSlotOccupied(*heap, slot) || slot >= heap->slots.size())
		return nullptr;
	return &heap->slots[slot];
}

static void ClearDescriptorHeapHistoryLocked(DescriptorHeapRecord &heap)
{
	for (auto &history : heap.slotHistory) {
		for (auto &record : history)
			ReleaseDescriptorRecordResources(&record);
	}
	heap.slotHistory.clear();
	heap.slotHistoryEpochs.clear();
}

DescriptorHeapRecord::~DescriptorHeapRecord()
{
	// The registry and all in-flight resolutions have given up ownership.
	for (size_t slot = 0; slot < occupied.size() && slot < slots.size(); ++slot)
		if (occupied[slot])
			ReleaseDescriptorRecordResources(&slots[slot]);
	ClearDescriptorHeapHistoryLocked(*this);
	chunkedSlots.ForEachOccupied([](uint32_t, DescriptorRecord &record) {
		ReleaseDescriptorRecordResources(&record);
	});
}

void InitializeDescriptorHeapRecord(DescriptorHeapRecord *record)
{
	if (!record || record->desc.NumDescriptors == 0)
		return;
	record->chunkedSlots.Initialize(record->desc.NumDescriptors);
	record->nativeTexture2DSrvs.Initialize(record->desc.NumDescriptors);
	record->hasNativeTexture2DSrvs.store(false, std::memory_order_relaxed);
	record->stateLocks = std::make_unique<DescriptorHeapRecord::StateLocks>(
		record->desc.NumDescriptors);
	DX12DescriptorSlotArrayUtils::SetLiveSlots(record, 0);
	DX12DescriptorHeapStateUtils::ResetVersion(record);
}

bool EnsureDescriptorHeapStorageLocked(DescriptorHeapRecord *record)
{
	if (!record || record->desc.NumDescriptors == 0)
		return false;
	DescriptorHeapRecord::StateLocks *stateLocks = record->stateLocks.get();
	if (stateLocks)
		stateLocks->LockAllExclusive();
	if (stateLocks && !stateLocks->IsActive()) {
		stateLocks->UnlockAllExclusive();
		return false;
	}
	if (!record->slots.empty()) {
		const bool ready = record->slots.size() == record->desc.NumDescriptors;
		if (stateLocks)
			stateLocks->UnlockAllExclusive();
		return ready;
	}
	// Allocate descriptor slots only after a real tracking need appears. Games
	// can create million-entry heaps during normal Mod mode; keeping only heap
	// boundaries until Mod/Dump needs the slots avoids turning capacity into CPU
	// work and memory pressure.
	//
	// The allocation itself (potentially MBs of DescriptorRecord) runs OUTSIDE
	// the all-shard lock: while it is in flight, other threads must not block
	// on every shard of this heap. A second thread may allocate concurrently;
	// the re-check below keeps exactly one result.
	const size_t slotCount = record->desc.NumDescriptors;
	if (stateLocks)
		stateLocks->UnlockAllExclusive();

	std::vector<DescriptorRecord> newSlots;
	std::vector<uint8_t> newOccupied;
	newSlots.resize(slotCount);
	newOccupied.assign(slotCount, 0);
	DX12_PROF_ADD_ITEMS("Desc.slotAllocations", 1);
	DX12_PROF_ADD_ITEMS("Desc.slotAllocationBytes",
		static_cast<LONG64>(slotCount * (sizeof(DescriptorRecord) + 1)));

	if (stateLocks)
		stateLocks->LockAllExclusive();
	if (stateLocks && !stateLocks->IsActive()) {
		stateLocks->UnlockAllExclusive();
		return false;
	}
	if (!record->slots.empty()) {
		const bool ready = record->slots.size() == record->desc.NumDescriptors;
		if (stateLocks)
			stateLocks->UnlockAllExclusive();
		return ready;
	}
	record->slots.swap(newSlots);
	record->occupied.swap(newOccupied);
	// Migrate the current chunked values into the dense adapter. The chunked
	// store is left intact: this materialization only runs under Dump/Hunt
	// tracking, where the lock-free chunked fast path is disabled, and keeping
	// the chunks alive removes any lifetime hazard for in-flight accesses.
	// Every access prefers the materialized vectors once they exist.
	size_t denseCount = 0;
	record->chunkedSlots.ForEachOccupied(
		[record, &denseCount](uint32_t slot, DescriptorRecord &value) {
			if (slot >= record->slots.size())
				return;
			DX12DescriptorSlotArrayUtils::CopyRecordValueForSlot(
				&record->slots[slot], value, value.cpuHandle);
			record->occupied[slot] = 1;
			value.staticReplacement.reset();
			++denseCount;
		});
	if (record->hasCompactNativePalette.load(std::memory_order_acquire)) {
		using CompactStore = DX12ChunkedDescriptorStore<NativePaletteBufferRecord>;
		record->compactNativePaletteSlots.ForEachOccupied(
			[record, &denseCount](uint32_t slot, const CompactStore::PackedSlot &packed) {
				if (slot >= record->slots.size() || record->occupied[slot])
					return;
				const SIZE_T cpuHandle = record->cpuStart +
					static_cast<SIZE_T>(slot) * static_cast<SIZE_T>(record->increment);
				CompactStore::UnpackToDescriptorRecord(packed, cpuHandle, &record->slots[slot]);
				record->occupied[slot] = 1;
				++denseCount;
			});
		record->hasCompactNativePalette.store(false, std::memory_order_release);
	}
	DX12DescriptorSlotArrayUtils::SetLiveSlots(
		record, static_cast<LONG64>(denseCount));
	// Publish dense readiness before releasing the all-shard lock so any
	// thread that acquires the flag can safely access slots/occupied.
	if (record->stateLocks)
		record->stateLocks->MarkMaterialized();
	if (stateLocks)
		stateLocks->UnlockAllExclusive();
	return true;
}

static bool EnsureDescriptorHeapHistoryLocked(DescriptorHeapRecord *record)
{
	if (!record || record->desc.NumDescriptors == 0)
		return false;
	if (record->slotHistory.empty())
		record->slotHistory.resize(record->desc.NumDescriptors);
	if (record->slotHistoryEpochs.empty())
		record->slotHistoryEpochs.resize(record->desc.NumDescriptors);
	return record->slotHistory.size() == record->desc.NumDescriptors &&
		record->slotHistoryEpochs.size() == record->desc.NumDescriptors;
}

static void AppendDescriptorHistoryLocked(DescriptorHeapRecord &heap, UINT slot,
	const DescriptorRecord *record, UINT64 epoch)
{
	if (!EnsureDescriptorHeapHistoryLocked(&heap) || slot >= heap.slotHistory.size())
		return;
	const bool covered = record && (record->kindId != DescriptorKind::CBV_ID || DX12StageGates::CompleteLogical());
	auto historical = covered ? *record : DescriptorRecord{};
	// History holds the same weak resource identities as the live slot.
	historical.ownsResource = false;
	historical.ownsCounterResource = false;
	historical.staticReplacement.reset();
	historical.cpuHandle = heap.cpuStart + static_cast<SIZE_T>(slot) * heap.increment;
	heap.slotHistory[slot].push_back(std::move(historical));
	heap.slotHistoryEpochs[slot].push_back(epoch);
}

static bool PrepareDescriptorHistorySessionLocked(DescriptorHeapRecord &heap, UINT64 session)
{
	if (session < gDescriptorHistorySession)
		return false;
	if (session != gDescriptorHistorySession) {
		gDescriptorHistorySession = session;
		gDescriptorHistoryFirstEpoch = ++gDescriptorEpoch;
	}
	if (heap.slotHistorySession != session) {
		ClearDescriptorHeapHistoryLocked(heap);
		heap.slotHistorySession = session;
	}
	return true;
}

std::unique_lock<std::shared_mutex> DX12CaptureDescriptorSlotChange(DescriptorHeapRecord &heap, UINT slot,
	const DescriptorRecord *previous, const DescriptorRecord *record)
{
	const auto session = DX12FrameAnalysisState::CapturingSessionFast();
	if (!session)
		return {};
	// Slot writers may already hold a heap shard lock. History readers resolve
	// the heap first, then take this lock without taking a shard lock.
	std::unique_lock historyLock(gDescriptorHistoryLock);
	if (heap.stateLocks && heap.stateLocks->IsActive() &&
			DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory() &&
			DX12FrameAnalysisState::CapturingSessionFast() == session &&
			PrepareDescriptorHistorySessionLocked(heap, session)) {
		// A writer may reach a heap before the Present thread primes it.
		// Keep the first observed value as the start of this capture.
		if (slot >= heap.slotHistory.size() || heap.slotHistory[slot].empty())
			AppendDescriptorHistoryLocked(heap, slot, previous, gDescriptorHistoryFirstEpoch);
		AppendDescriptorHistoryLocked(heap, slot, record, ++gDescriptorEpoch);
	}
	return historyLock;
}

static size_t DescriptorHeapHistoryEntriesLocked()
{
	size_t entries = 0;
	for (const auto &entry : gDescriptorHeaps) {
		if (!entry)
			continue;
		const DescriptorHeapRecord &heap = *entry;
		for (const std::vector<DescriptorRecord> &history : heap.slotHistory)
			entries += history.size();
	}
	return entries;
}

static void ClearCpuDescriptorLedgerLocked()
{
	for (std::unordered_map<SIZE_T, DescriptorRecord>::value_type &entry : gDescriptorByCpuHandle)
		ReleaseDescriptorRecordResources(&entry.second);
	gDescriptorByCpuHandle.clear();
	// gRuntimeDescriptorByCpuHandle removed - heap slots are the single source of truth
}


std::shared_ptr<DescriptorHeapRecord> InvalidateDescriptorHeapLocked(ID3D12DescriptorHeap *heap)
{
	if (!heap)
		return {};
	auto found = gDescriptorHeapByPtr.find(heap);
	if (found == gDescriptorHeapByPtr.end() || found->second >= gDescriptorHeaps.size())
		return {};
	const size_t heapIndex = found->second;
	const auto &entry = gDescriptorHeaps[heapIndex];
	if (!entry)
		return {};
	DescriptorHeapRecord &record = *entry;
	// TIMING-build scene-switch marker: game descriptor heaps are usually
	// torn down and rebuilt across a scene change. After this point every
	// (heap ptr, heapVersion)-keyed cache must re-validate against the new
	// heap - the version restarts at 1 on the recreated heap (ABA hazard).
	DX12_LOG("DX12SceneSwitchTrace",
		"stage=heap_invalidate,heap=%p,cpuStart=%llu,type=%u,"
		"numDescriptors=%u,shaderVisible=%u",
		heap,
		static_cast<unsigned long long>(record.cpuStart),
		static_cast<UINT>(record.desc.Type),
		record.desc.NumDescriptors,
		DescriptorHeapIsShaderVisible(record) ? 1u : 0u);
	if ((record.desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
		 record.desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) &&
		record.cpuStart && record.desc.NumDescriptors && record.increment) {
		DX12ForgetLightOutputViewsRange(
			record.cpuStart,
			record.cpuStart + SIZE_T(record.desc.NumDescriptors) * record.increment);
	}
	if (record.desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
		!record.gpuStart && record.cpuStart && record.desc.NumDescriptors && record.increment) {
		DX12ForgetPendingStaticTextureSrvRange(
			record.cpuStart,
			record.cpuStart + SIZE_T(record.desc.NumDescriptors) * record.increment);
	}
	const auto cpu = gDescriptorHeapByCpuStart.find(record.cpuStart);
	if (cpu != gDescriptorHeapByCpuStart.end() && cpu->second == heapIndex)
		gDescriptorHeapByCpuStart.erase(cpu);
	gDescriptorHeapByPtr.erase(found);
	DescriptorHeapRecord::StateLocks *stateLocks = record.stateLocks.get();
	if (stateLocks)
		stateLocks->LockAllExclusive();
	if (stateLocks)
		stateLocks->Deactivate();
	if (stateLocks)
		stateLocks->UnlockAllExclusive();
	// Older lock-free reads can still be using the sparse slot storage.
	gFreeDescriptorHeapSlots.push_back(heapIndex);
	gDescriptorHeapRetireGeneration.fetch_add(1, std::memory_order_release);
	BumpDescriptorQuerySerial();
	return std::move(gDescriptorHeaps[heapIndex]);
}

// Only addresses shared by placed aliases need a list of previous live owners.
static std::unordered_map<UINT64, std::vector<size_t>> gAliasedBufferResources;
std::atomic<size_t> gAliasedBufferAddressCount{0};

static void AssignBufferAddressLocked(UINT64 address, size_t index)
{
	auto [current, inserted] = gBufferResourceByGpuVa.try_emplace(address, index);
	if (inserted || current->second == index)
		return;
	auto &aliases = gAliasedBufferResources[address];
	std::erase(aliases, index);
	aliases.push_back(current->second);
	current->second = index;
	gAliasedBufferAddressCount.store(gAliasedBufferResources.size(), std::memory_order_relaxed);
}

static void RemoveBufferAddressLocked(UINT64 address, size_t index)
{
	const auto current = gBufferResourceByGpuVa.find(address);
	if (current == gBufferResourceByGpuVa.end())
		return;
	const auto aliases = gAliasedBufferResources.find(address);
	if (current->second == index) {
		if (aliases == gAliasedBufferResources.end()) {
			gBufferResourceByGpuVa.erase(current);
			return;
		}
		current->second = aliases->second.back();
		aliases->second.pop_back();
	} else if (aliases != gAliasedBufferResources.end()) {
		std::erase(aliases->second, index);
	}
	if (aliases != gAliasedBufferResources.end() && aliases->second.empty()) {
		gAliasedBufferResources.erase(aliases);
		gAliasedBufferAddressCount.store(gAliasedBufferResources.size(), std::memory_order_relaxed);
	}
}

bool DX12TryResolveAliasedBufferAtAddressLocked(
	UINT64 beginAddress, UINT64 gpuVirtualAddress, UINT64 size,
	DX12BufferResourceSummary *summary, UINT64 *resolvedBegin, UINT64 *resolvedEnd)
{
	if (!summary || gAliasedBufferResources.empty())
		return false;
	const auto aliases = gAliasedBufferResources.find(beginAddress);
	if (aliases == gAliasedBufferResources.end())
		return false;
	for (auto it = aliases->second.rbegin(); it != aliases->second.rend(); ++it) {
		if (*it >= gResources.size())
			continue;
		const ResourceRecord &resource = gResources[*it];
		if (!resource.resource ||
			resource.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
			resource.gpuVirtualAddress == 0 ||
			resource.size == 0)
			continue;
		const UINT64 begin = resource.gpuVirtualAddress;
		const UINT64 realEnd = resource.gpuVirtualAddressRealEnd ?
			resource.gpuVirtualAddressRealEnd : begin + resource.size;
		if (gpuVirtualAddress < begin || gpuVirtualAddress >= realEnd)
			continue;
		summary->resource = resource.resource;
		summary->resourceGeneration = resource.identityGeneration;
		summary->publishedState = resource.publishedState;
		summary->resourceDesc = resource.desc;
		summary->hasResourceDesc = true;
		summary->gpuVirtualAddress = resource.gpuVirtualAddress;
		summary->resourceOffset = gpuVirtualAddress - begin;
		const UINT64 available = realEnd - gpuVirtualAddress;
		summary->viewSize = size < available ? size : available;
		if (resource.hasHeapType) {
			summary->resourceHeapType = static_cast<UINT>(resource.heapType);
			summary->hasResourceHeapType = true;
		}
		summary->currentState = static_cast<UINT>(resource.currentState);
		summary->hasCurrentState = resource.hasCurrentState;
		summary->stateTrackedByBarrier = resource.stateTrackedByBarrier;
		if (resolvedBegin)
			*resolvedBegin = begin;
		if (resolvedEnd)
			*resolvedEnd = realEnd;
		return true;
	}
	return false;
}

void InvalidateResourceLocked(ID3D12Resource *resource)
{
	if (!resource)
		return;
	ID3D12Resource *canonical = CanonicalResource(resource);
	UnregisterCpuMappableResource(resource, canonical);
	auto found = gResourceByPtr.find(canonical);
	if (found == gResourceByPtr.end())
		found = gResourceByPtr.find(resource);
	if (found == gResourceByPtr.end() || found->second >= gResources.size()) {
		DX12InvalidateTextureHash(resource);
		DX12ForgetResourceHashContamination(resource);
		DX12DHashForgetResource(resource);
		DX12ForgetResourceContentGeneration(resource);
		if (canonical != resource) {
			DX12InvalidateTextureHash(canonical);
			DX12ForgetResourceHashContamination(canonical);
			DX12DHashForgetResource(canonical);
			DX12ForgetResourceContentGeneration(canonical);
		}
		return;
	}

	const size_t index = found->second;
	ResourceRecord &record = gResources[index];
	if (!record.resource)
		return;
	if (record.resource != resource && record.resource != canonical) {
		return;
	}
	ResourceRecord oldRecord = record;
	if (record.publishedState)
		record.publishedState->Invalidate();
	if (record.gpuVirtualAddress)
		RemoveBufferAddressLocked(record.gpuVirtualAddress, index);
	if (index < gResourceAliasesByIndex.size()) {
		for (ID3D12Resource *alias : gResourceAliasesByIndex[index]) {
			auto aliasFound = gResourceByPtr.find(alias);
			if (aliasFound != gResourceByPtr.end() &&
				aliasFound->second == index) {
				gResourceByPtr.erase(aliasFound);
				BumpResourceGenEpochLocked(alias);
			}
		}
		gResourceAliasesByIndex[index].clear();
	} else {
		// Compatibility fallback for records created before the reverse index.
		gResourceByPtr.erase(resource);
		BumpResourceGenEpochLocked(resource);
		if (canonical != resource) {
			gResourceByPtr.erase(canonical);
			BumpResourceGenEpochLocked(canonical);
		}
	}
	// Invalidate canonical cache entries for this resource
	AcquireSRWLockExclusive(&gCanonicalCacheLock);
	gCanonicalCache.erase(resource);
	if (canonical != resource)
		gCanonicalCache.erase(canonical);
	ReleaseSRWLockExclusive(&gCanonicalCacheLock);
	DX12InvalidateTextureHash(record.resource);
	DX12ForgetResourceHashContamination(record.resource);
	DX12DHashForgetResource(record.resource);
	DX12ModForgetCreatedResourceBehavior(record.resource);
	DX12ModForgetPreSkinActiveBaselineForResource(record.resource);
	// The resource is mid-destruction: drop its wanted-texture pin without a
	// Release (resourceDying=true; releasing would re-enter the destructor).
	DX12ReadbackForgetWantedTexture(record.resource, true);
	DX12InvalidateBufferContent(record.resource);
	DX12ForgetLightOutputViewsResource(record.resource);
	DX12ForgetResourceContentGeneration(record.resource);
	if (canonical != record.resource) {
		DX12InvalidateTextureHash(canonical);
		DX12ForgetResourceHashContamination(canonical);
		DX12DHashForgetResource(canonical);
		DX12ModForgetCreatedResourceBehavior(canonical);
		DX12ModForgetPreSkinActiveBaselineForResource(canonical);
	}
	if (canonical != record.resource)
		DX12ReadbackForgetWantedTexture(canonical, true);
	if (canonical != record.resource) {
		DX12InvalidateBufferContent(canonical);
		DX12ForgetLightOutputViewsResource(canonical);
		DX12ForgetResourceContentGeneration(canonical);
	}
	record = ResourceRecord();
	gFreeResourceSlots.push_back(index);
	if (gLiveResourceCount > 0)
		gLiveResourceCount--;
	// Diagnostic only: every caller-side cache keyed on the global buffer
	// resolve epoch (the IA view-hash slot memos and the IA-state negative
	// verdict) is invalidated by this bump whether or not any range its key
	// covers was touched, so its rate decides whether those caches need a
	// range-scoped validity test instead of the coarse epoch.
	const DX12BufferResolveCacheInvalidationStats invalidation =
		DX12BufferResolveCacheUtils::InvalidateResourceRangeChangeLocked(
			&oldRecord, nullptr);
	if (invalidation.rangeChanged)
		DX12_PROF_COUNT("Rm.BufferRangeInvalidations");
}

typedef HRESULT(WINAPI *PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER_LOCAL)(
	LPCVOID, SIZE_T, REFIID, void**);
typedef HRESULT(WINAPI *PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER_LOCAL)(
	LPCVOID, SIZE_T, REFIID, void**);

static HMODULE gD3D12ForDeserialization = nullptr;
static PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER_LOCAL gCreateRootSignatureDeserializer = nullptr;
static PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER_LOCAL gCreateVersionedRootSignatureDeserializer = nullptr;
UINT64 Fnv1a64(const void *data, size_t size)
{
	const uint8_t *bytes = static_cast<const uint8_t*>(data);
	UINT64 hash = 14695981039346656037ull;
	for (size_t i = 0; i < size; ++i) {
		hash ^= bytes[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

void ReleaseDescriptorRecordResources(DescriptorRecord *record)
{
	if (!record)
		return;
	if (record->ownsResource && record->resource)
		record->resource->Release();
	if (record->ownsCounterResource && record->counterResource)
		record->counterResource->Release();
	record->resource = nullptr;
	record->counterResource = nullptr;
	record->ownsResource = false;
	record->ownsCounterResource = false;
}

static void RetainDescriptorRecordResources(DescriptorRecord *record)
{
	if (!record)
		return;
	if (record->ownsResource && record->resource)
		record->resource->AddRef();
	if (record->ownsCounterResource && record->counterResource)
		record->counterResource->AddRef();
}

DescriptorRecord CloneDescriptorRecord(const DescriptorRecord &record)
{
	DescriptorRecord clone = record;
	RetainDescriptorRecordResources(&clone);
	return clone;
}

void PrepareDescriptorValueId(DescriptorRecord *record)
{
	if (!record)
		return;
	if (record->valueId == 0)
		record->valueId = DX12DescriptorValueHashUtils::HashRecord(*record);
}

D3D12_RESOURCE_DESC ResourceDescFromDesc1(const D3D12_RESOURCE_DESC1 *desc)
{
	D3D12_RESOURCE_DESC out = {};
	if (!desc)
		return out;
	out.Dimension = desc->Dimension;
	out.Alignment = desc->Alignment;
	out.Width = desc->Width;
	out.Height = desc->Height;
	out.DepthOrArraySize = desc->DepthOrArraySize;
	out.MipLevels = desc->MipLevels;
	out.Format = desc->Format;
	out.SampleDesc = desc->SampleDesc;
	out.Layout = desc->Layout;
	out.Flags = desc->Flags;
	return out;
}

void SetDescriptorKind(DescriptorRecord *record, UINT kindId)
{
	if (!record)
		return;
	record->kindId = kindId;
	switch (kindId) {
	case DescriptorKind::CBV_ID: record->kind = "CBV"; break;
	case DescriptorKind::SRV_ID: record->kind = "SRV"; break;
	case DescriptorKind::UAV_ID: record->kind = "UAV"; break;
	case DescriptorKind::RTV_ID: record->kind = "RTV"; break;
	case DescriptorKind::DSV_ID: record->kind = "DSV"; break;
	case DescriptorKind::Sampler_ID: record->kind = "Sampler"; break;
	default: record->kind.clear(); break;
	}
}

ID3D12Resource *CanonicalResource(ID3D12Resource *resource)
{
	if (!resource)
		return nullptr;

	// Fast path: cache lookup (shared lock)
	AcquireSRWLockShared(&gCanonicalCacheLock);
	std::unordered_map<ID3D12Resource*, ID3D12Resource*>::const_iterator it =
		gCanonicalCache.find(resource);
	if (it != gCanonicalCache.end()) {
		ID3D12Resource *canonical = it->second;
		ReleaseSRWLockShared(&gCanonicalCacheLock);
		return canonical;
	}
	ReleaseSRWLockShared(&gCanonicalCacheLock);

	// Slow path: QI + cache insert (exclusive lock)
	IUnknown *unknown = nullptr;
	if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&unknown))) && unknown) {
		ID3D12Resource *canonical = reinterpret_cast<ID3D12Resource*>(unknown);
		unknown->Release();

		AcquireSRWLockExclusive(&gCanonicalCacheLock);
		gCanonicalCache[resource] = canonical;
		ReleaseSRWLockExclusive(&gCanonicalCacheLock);

		return canonical;
	}
	return resource;
}

static size_t *FindTrackedResourceIndexLocked(ID3D12Resource *resource)
{
	if (!resource)
		return nullptr;

	ID3D12Resource *canonical = CanonicalResource(resource);
	auto found = gResourceByPtr.find(canonical);
	if (found == gResourceByPtr.end())
		found = gResourceByPtr.find(resource);
	if (found == gResourceByPtr.end())
		return nullptr;
	return &found->second;
}

void DX12LinkWrapperRecordIdentity(ID3D12Resource *resource, ResourceRecord *wrapperRecord)
{
	if (!resource || !wrapperRecord)
		return;
	ID3D12Resource *canonical = CanonicalResource(resource);
	AcquireSRWLockShared(&gResourceLock);
	auto found = gResourceByPtr.find(canonical);
	if (found == gResourceByPtr.end() && canonical != resource)
		found = gResourceByPtr.find(resource);
	if (found != gResourceByPtr.end() && found->second < gResources.size()) {
		const ResourceRecord &tracked = gResources[found->second];
		if (tracked.resource && tracked.identityGeneration && tracked.publishedState) {
			wrapperRecord->heapType = tracked.heapType;
			wrapperRecord->hasHeapType = tracked.hasHeapType;
			std::atomic_ref<DX12ResourcePublishedState*>(wrapperRecord->publishedState)
				.store(tracked.publishedState, std::memory_order_release);
			std::atomic_ref<UINT64>(wrapperRecord->identityGeneration)
				.store(tracked.identityGeneration, std::memory_order_release);
		}
	}
	ReleaseSRWLockShared(&gResourceLock);
}

void RecordResource(
	ID3D12Resource *resource,
	const D3D12_RESOURCE_DESC *desc,
	const D3D12_HEAP_PROPERTIES *heapProperties,
	const PlacedResourceInfo *placedInfo,
	D3D12_RESOURCE_STATES initialState)
{
	if (!resource)
		return;

	ResourceRecord record;
	record.resource = resource;
	record.desc = desc ? *desc : resource->GetDesc();
	const bool bufferResource = record.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
	const bool textureResource = IsTextureResourceDimension(record.desc.Dimension);
	if (!bufferResource && !textureResource)
		return;
	if (heapProperties) {
		record.heapType = heapProperties->Type;
		record.hasHeapType = true;
	}

	if (record.hasHeapType && record.heapType == D3D12_HEAP_TYPE_READBACK)
		return;

	DX12ObjectLifetimeTrackerUtils::InstallResourceReleaseTrackerIfMissing(resource);

	record.currentState = initialState;
	record.hasCurrentState = true;
	if (bufferResource) {
		record.gpuVirtualAddress = resource->GetGPUVirtualAddress();
		record.size = record.desc.Width;
		record.gpuVirtualAddressRealEnd = record.gpuVirtualAddress + record.size;
		record.gpuVirtualAddressOobEnd = record.gpuVirtualAddressRealEnd;
		if (record.gpuVirtualAddress == 0 && record.size > 0) {
			DX12FrameAnalysis::LogJsonFunc("TrackedBufferResourceZeroGpuVa",
				"\"resource\":\"%p\",\"size\":%llu,\"heapType\":%u,\"hasHeapType\":%u,\"dimension\":%u,\"format\":%u",
				resource,
				static_cast<unsigned long long>(record.size),
				record.hasHeapType ? static_cast<UINT>(record.heapType) : UINT_MAX,
				record.hasHeapType ? 1 : 0,
				static_cast<UINT>(record.desc.Dimension),
				static_cast<UINT>(record.desc.Format));
		}
		if (placedInfo && placedInfo->hasPlacedHeap)
			record.hasPlacedHeapRange = true;
		if (record.gpuVirtualAddress >= 0x10a4000000ull &&
			record.gpuVirtualAddress <= 0x10aaffffffull &&
			record.size >= 65536ull) {
			DX12FrameAnalysis::LogJsonFunc("TrackedBufferResourceRecorded",
				"\"resource\":\"%p\",\"gpuVa\":\"0x%llX\",\"size\":%llu,\"realEnd\":\"0x%llX\",\"oobEnd\":\"0x%llX\",\"heapType\":%u,\"hasPlacedHeap\":%u",
				resource,
				static_cast<unsigned long long>(record.gpuVirtualAddress),
				static_cast<unsigned long long>(record.size),
				static_cast<unsigned long long>(record.gpuVirtualAddressRealEnd),
				static_cast<unsigned long long>(record.gpuVirtualAddressOobEnd),
				record.hasHeapType ? static_cast<UINT>(record.heapType) : UINT_MAX,
				record.hasPlacedHeapRange ? 1 : 0);
		}
	}

	ID3D12Resource *canonical = CanonicalResource(resource);
	// Acquire any existing wrapper record outside gResourceLock so its COM
	// reference drops after the lock is released.
	DX12WrapperResourceRecord wrapper =
		(bufferResource || record.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) ?
		DX12AcquireWrapperResourceRecord(resource) : DX12WrapperResourceRecord{};
	AcquireSRWLockExclusive(&gResourceLock);
	auto found = gResourceByPtr.find(canonical);
	ResourceRecord oldRecord = {};
	bool hadOldRecord = false;
	if (found != gResourceByPtr.end()) {
		const size_t index = found->second;
		ResourceRecord &existing = gResources[found->second];
		oldRecord = existing;
		hadOldRecord = true;
		const bool sameIdentityRange =
			DX12BufferResolveCacheUtils::SameBufferRange(existing, record);
		record.identityGeneration = (sameIdentityRange && existing.identityGeneration) ?
			existing.identityGeneration :
			gResourceIdentityGeneration.fetch_add(
				1, std::memory_order_relaxed) + 1;
		record.publishedState = EnsureResourcePublishedStateLocked(index);
		if (existing.gpuVirtualAddress && (existing.gpuVirtualAddress != record.gpuVirtualAddress || !record.size))
			RemoveBufferAddressLocked(existing.gpuVirtualAddress, index);
		gResources[found->second] = record;
		// Replacing a record also changes the metadata seen through older
		// interface aliases, even when this call only used the canonical pointer.
		if (index < gResourceAliasesByIndex.size()) {
			for (auto *alias : gResourceAliasesByIndex[index])
				if (alias != resource && alias != canonical)
					BumpResourceGenEpochLocked(alias);
		}
		auto addAlias = [index](ID3D12Resource *alias) {
			if (!alias)
				return;
			gResourceByPtr[alias] = index;
			BumpResourceGenEpochLocked(alias);
			if (index >= gResourceAliasesByIndex.size())
				gResourceAliasesByIndex.resize(index + 1);
			auto &aliases = gResourceAliasesByIndex[index];
			if (std::find(aliases.begin(), aliases.end(), alias) == aliases.end())
				aliases.push_back(alias);
		};
		addAlias(resource);
		addAlias(canonical);
		if (record.gpuVirtualAddress && record.size) {
			AssignBufferAddressLocked(record.gpuVirtualAddress, index);
		}
		record.publishedState->Publish(record);
	} else {
		record.identityGeneration = gResourceIdentityGeneration.fetch_add(
			1, std::memory_order_relaxed) + 1;
		size_t index = 0;
		if (!gFreeResourceSlots.empty()) {
			index = gFreeResourceSlots.back();
			gFreeResourceSlots.pop_back();
			record.publishedState = EnsureResourcePublishedStateLocked(index);
			gResources[index] = record;
		} else {
			index = gResources.size();
			record.publishedState = EnsureResourcePublishedStateLocked(index);
			gResources.push_back(record);
		}
		gLiveResourceCount++;
		if (index >= gResourceAliasesByIndex.size())
			gResourceAliasesByIndex.resize(index + 1);
		auto addAlias = [index](ID3D12Resource *alias) {
			if (!alias)
				return;
			gResourceByPtr[alias] = index;
			BumpResourceGenEpochLocked(alias);
			auto &aliases = gResourceAliasesByIndex[index];
			if (std::find(aliases.begin(), aliases.end(), alias) == aliases.end())
				aliases.push_back(alias);
		};
		addAlias(resource);
		addAlias(canonical);
		if (record.gpuVirtualAddress && record.size) {
			AssignBufferAddressLocked(record.gpuVirtualAddress, index);
		}
		record.publishedState->Publish(record);
	}
	if (wrapper.record && record.identityGeneration && record.publishedState) {
		wrapper.record->heapType = record.heapType;
		wrapper.record->hasHeapType = record.hasHeapType;
		std::atomic_ref<DX12ResourcePublishedState*>(wrapper.record->publishedState)
			.store(record.publishedState, std::memory_order_release);
		std::atomic_ref<UINT64>(wrapper.record->identityGeneration)
			.store(record.identityGeneration, std::memory_order_release);
	}
	// See the release path above: this is the other producer of the global
	// resolve-epoch bumps that caller-side IA caches key on.
	const DX12BufferResolveCacheInvalidationStats invalidation =
		DX12BufferResolveCacheUtils::InvalidateResourceRangeChangeLocked(
			hadOldRecord ? &oldRecord : nullptr, &record);
	if (invalidation.rangeChanged)
		DX12_PROF_COUNT("Rm.BufferRangeInvalidations");
	gResourcesRecordedFromCreate++;
	ReleaseSRWLockExclusive(&gResourceLock);
}

void CleanupTrackedResources()
{
	DX12BindingCollectQueue::Stop();
	DX12ResourceCollectQueue::Stop();
	// DX12DescriptorCollectPipeline::Stop() removed - pipeline was dead code
	AcquireSRWLockExclusive(&gResourceLock);
	AcquireSRWLockExclusive(&gDescriptorLock);
	for (const auto &entry : gDescriptorHeaps) {
		if (!entry)
			continue;
		DescriptorHeapRecord &heap = *entry;
		DescriptorHeapRecord::StateLocks *stateLocks = heap.stateLocks.get();
		if (stateLocks)
			stateLocks->LockAllExclusive();
		if (stateLocks)
			stateLocks->Deactivate();
		if (stateLocks)
			stateLocks->UnlockAllExclusive();
	}
	decltype(gDescriptorHeaps) retired;
	retired.swap(gDescriptorHeaps);
	gDescriptorHeapRetireGeneration.fetch_add(1, std::memory_order_release);
	ClearCpuDescriptorLedgerLocked();
	gRootSignatures.clear();
	gFreeDescriptorHeapSlots.clear();
	gRootSignatureByPtr.clear();
	gDX12RootSignatureEpoch.fetch_add(1, std::memory_order_release);
	gDescriptorHeapByPtr.clear();
	gDescriptorHeapByCpuStart.clear();
	gPsoRoots.clear();
	gPsoRootByIndex.clear();
	for (std::unique_ptr<DX12ResourcePublishedState> &publishedState :
			gResourcePublishedStates) {
		if (publishedState)
			publishedState->Invalidate();
	}
	gResources.clear();
	gFreeResourceSlots.clear();
	gLiveResourceCount = 0;
	gResourceByPtr.clear();
	BumpAllResourceGenEpochsLocked();
	gResourceAliasesByIndex.clear();
	gBufferResourceByGpuVa.clear();
	gAliasedBufferResources.clear();
	gAliasedBufferAddressCount.store(0, std::memory_order_relaxed);
	DX12BufferResolveCacheUtils::InvalidateAllLocked("cleanup");
	ReleaseSRWLockExclusive(&gDescriptorLock);
	ReleaseSRWLockExclusive(&gResourceLock);
	DX12ClearPendingStaticTextureSrvs();
	DX12ClearPendingStripTextureCaptures();
	DX12ClearResourceContentGenerations();
	DX12DescriptorHeapShadowUtils::WaitForHeapReaders();
	retired.clear();
	AcquireSRWLockExclusive(&gCanonicalCacheLock);
	gCanonicalCache.clear();
	ReleaseSRWLockExclusive(&gCanonicalCacheLock);

	if (gD3D12ForDeserialization) {
		FreeLibrary(gD3D12ForDeserialization);
		gD3D12ForDeserialization = nullptr;
		gCreateRootSignatureDeserializer = nullptr;
		gCreateVersionedRootSignatureDeserializer = nullptr;
	}
}

static bool EnsureRootSignatureDeserializerFunctions()
{
	if (gCreateRootSignatureDeserializer || gCreateVersionedRootSignatureDeserializer)
		return true;

	if (!gD3D12ForDeserialization) {
		wchar_t path[MAX_PATH];
		if (GetSystemDirectoryW(path, MAX_PATH)) {
			PathAppendW(path, L"d3d12.dll");
			gD3D12ForDeserialization = LoadLibraryW(path);
		}
	}

	if (!gD3D12ForDeserialization)
		return false;

	gCreateRootSignatureDeserializer =
		reinterpret_cast<PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER_LOCAL>(
			GetProcAddress(gD3D12ForDeserialization, "D3D12CreateRootSignatureDeserializer"));
	gCreateVersionedRootSignatureDeserializer =
		reinterpret_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER_LOCAL>(
			GetProcAddress(gD3D12ForDeserialization, "D3D12CreateVersionedRootSignatureDeserializer"));
	return gCreateRootSignatureDeserializer || gCreateVersionedRootSignatureDeserializer;
}

static UINT RootSignatureVersionNumber(D3D_ROOT_SIGNATURE_VERSION version)
{
	switch (version) {
	case D3D_ROOT_SIGNATURE_VERSION_1_0:
		return 0x10;
	case D3D_ROOT_SIGNATURE_VERSION_1_1:
		return 0x11;
	case D3D_ROOT_SIGNATURE_VERSION_1_2:
		return 0x12;
	default:
		return static_cast<UINT>(version);
	}
}

static void RecordDescriptorRange(
	DX12RootParameterSummary *parameter, UINT rangeIndex,
	const D3D12_DESCRIPTOR_RANGE &range, UINT *appendOffset)
{
	if (!parameter || !appendOffset)
		return;

	DX12RootDescriptorRangeSummary summary;
	summary.rootParameterIndex = parameter->rootParameterIndex;
	summary.rangeIndex = rangeIndex;
	summary.rangeType = static_cast<UINT>(range.RangeType);
	summary.numDescriptors = range.NumDescriptors;
	summary.baseShaderRegister = range.BaseShaderRegister;
	summary.registerSpace = range.RegisterSpace;
	summary.shaderVisibility = parameter->shaderVisibility;
	if (range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
		summary.effectiveOffset = *appendOffset;
	else
		summary.effectiveOffset = range.OffsetInDescriptorsFromTableStart;

	if (range.NumDescriptors != UINT_MAX) {
		const UINT64 end = static_cast<UINT64>(summary.effectiveOffset) + range.NumDescriptors;
		*appendOffset = end > UINT_MAX ? UINT_MAX : static_cast<UINT>(end);
	}

	parameter->ranges.push_back(summary);
}

static void RecordDescriptorRange1(
	DX12RootParameterSummary *parameter, UINT rangeIndex,
	const D3D12_DESCRIPTOR_RANGE1 &range, UINT *appendOffset)
{
	if (!parameter || !appendOffset)
		return;

	DX12RootDescriptorRangeSummary summary;
	summary.rootParameterIndex = parameter->rootParameterIndex;
	summary.rangeIndex = rangeIndex;
	summary.rangeType = static_cast<UINT>(range.RangeType);
	summary.numDescriptors = range.NumDescriptors;
	summary.baseShaderRegister = range.BaseShaderRegister;
	summary.registerSpace = range.RegisterSpace;
	summary.flags = static_cast<UINT>(range.Flags);
	summary.shaderVisibility = parameter->shaderVisibility;
	if (range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
		summary.effectiveOffset = *appendOffset;
	else
		summary.effectiveOffset = range.OffsetInDescriptorsFromTableStart;

	if (range.NumDescriptors != UINT_MAX) {
		const UINT64 end = static_cast<UINT64>(summary.effectiveOffset) + range.NumDescriptors;
		*appendOffset = end > UINT_MAX ? UINT_MAX : static_cast<UINT>(end);
	}

	parameter->ranges.push_back(summary);
}

static void ParseRootParameter(
	RootSignatureRecord *record, UINT index, const D3D12_ROOT_PARAMETER &source)
{
	if (!record)
		return;

	DX12RootParameterSummary parameter;
	parameter.rootParameterIndex = index;
	parameter.parameterType = static_cast<UINT>(source.ParameterType);
	parameter.shaderVisibility = static_cast<UINT>(source.ShaderVisibility);
	switch (source.ParameterType) {
	case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
		UINT appendOffset = 0;
		for (UINT i = 0; i < source.DescriptorTable.NumDescriptorRanges; ++i)
			RecordDescriptorRange(&parameter, i, source.DescriptorTable.pDescriptorRanges[i], &appendOffset);
		break;
	}
	case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
		parameter.shaderRegister = source.Constants.ShaderRegister;
		parameter.registerSpace = source.Constants.RegisterSpace;
		parameter.num32BitValues = source.Constants.Num32BitValues;
		break;
	case D3D12_ROOT_PARAMETER_TYPE_CBV:
	case D3D12_ROOT_PARAMETER_TYPE_SRV:
	case D3D12_ROOT_PARAMETER_TYPE_UAV:
		parameter.shaderRegister = source.Descriptor.ShaderRegister;
		parameter.registerSpace = source.Descriptor.RegisterSpace;
		break;
	default:
		break;
	}
	record->parameters.push_back(std::move(parameter));
}

static void ParseRootParameter1(
	RootSignatureRecord *record, UINT index, const D3D12_ROOT_PARAMETER1 &source)
{
	if (!record)
		return;

	DX12RootParameterSummary parameter;
	parameter.rootParameterIndex = index;
	parameter.parameterType = static_cast<UINT>(source.ParameterType);
	parameter.shaderVisibility = static_cast<UINT>(source.ShaderVisibility);
	switch (source.ParameterType) {
	case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
		UINT appendOffset = 0;
		for (UINT i = 0; i < source.DescriptorTable.NumDescriptorRanges; ++i)
			RecordDescriptorRange1(&parameter, i, source.DescriptorTable.pDescriptorRanges[i], &appendOffset);
		break;
	}
	case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
		parameter.shaderRegister = source.Constants.ShaderRegister;
		parameter.registerSpace = source.Constants.RegisterSpace;
		parameter.num32BitValues = source.Constants.Num32BitValues;
		break;
	case D3D12_ROOT_PARAMETER_TYPE_CBV:
	case D3D12_ROOT_PARAMETER_TYPE_SRV:
	case D3D12_ROOT_PARAMETER_TYPE_UAV:
		parameter.shaderRegister = source.Descriptor.ShaderRegister;
		parameter.registerSpace = source.Descriptor.RegisterSpace;
		parameter.descriptorFlags = source.Descriptor.Flags;
		break;
	default:
		break;
	}
	record->parameters.push_back(std::move(parameter));
}

template<class Desc>
static void RecordRootLayout(RootSignatureRecord *record, const Desc &desc)
{
	record->flags = static_cast<UINT>(desc.Flags);
	record->parameters.reserve(desc.NumParameters);
	for (UINT i = 0; i < desc.NumParameters; ++i) {
		if constexpr (std::is_same_v<Desc, D3D12_ROOT_SIGNATURE_DESC>)
			ParseRootParameter(record, i, desc.pParameters[i]);
		else
			ParseRootParameter1(record, i, desc.pParameters[i]);
	}
	if (desc.NumStaticSamplers) {
		auto samplers = std::make_shared<std::vector<D3D12_STATIC_SAMPLER_DESC1>>(desc.NumStaticSamplers);
		for (UINT i = 0; i < desc.NumStaticSamplers; ++i) {
			const auto &sampler = desc.pStaticSamplers[i];
			static_assert(sizeof(D3D12_STATIC_SAMPLER_DESC) == offsetof(D3D12_STATIC_SAMPLER_DESC1, Flags));
			memcpy(&(*samplers)[i], &sampler, sizeof(sampler));
		}
		record->staticSamplers = std::move(samplers);
	}
	record->parsed = true;
}

void ParseRootSignatureBlob(RootSignatureRecord *record, const void *blob, SIZE_T blobLength)
{
	if (!record || !blob || blobLength == 0)
		return;
	if (!EnsureRootSignatureDeserializerFunctions())
		return;

	ID3D12VersionedRootSignatureDeserializer *versioned = nullptr;
	HRESULT hr = gCreateVersionedRootSignatureDeserializer ?
		gCreateVersionedRootSignatureDeserializer(blob, blobLength, IID_PPV_ARGS(&versioned)) :
		E_NOINTERFACE;
	if (SUCCEEDED(hr) && versioned) {
		const auto *desc = versioned->GetUnconvertedRootSignatureDesc();
		if (!desc || desc->Version != D3D_ROOT_SIGNATURE_VERSION_1_2) {
			hr = versioned->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc);
			if (FAILED(hr))
				hr = versioned->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_0, &desc);
		}
		if (SUCCEEDED(hr) && desc) {
			record->version = RootSignatureVersionNumber(desc->Version);
			if (desc->Version == D3D_ROOT_SIGNATURE_VERSION_1_2)
				RecordRootLayout(record, desc->Desc_1_2);
			else if (desc->Version == D3D_ROOT_SIGNATURE_VERSION_1_1)
				RecordRootLayout(record, desc->Desc_1_1);
			else
				RecordRootLayout(record, desc->Desc_1_0);
		}
		versioned->Release();
		return;
	}

	ID3D12RootSignatureDeserializer *legacy = nullptr;
	hr = gCreateRootSignatureDeserializer ?
		gCreateRootSignatureDeserializer(blob, blobLength, IID_PPV_ARGS(&legacy)) :
		E_NOINTERFACE;
	if (FAILED(hr) || !legacy)
		return;

	const D3D12_ROOT_SIGNATURE_DESC *desc = legacy->GetRootSignatureDesc();
	if (desc) {
		record->version = RootSignatureVersionNumber(D3D_ROOT_SIGNATURE_VERSION_1_0);
		RecordRootLayout(record, *desc);
	}
	legacy->Release();
}

void FillResourceInfo(DescriptorRecord *record, ID3D12Resource *resource)
{
	if (!record || !resource)
		return;

	record->resource = resource;
	AcquireSRWLockShared(&gResourceLock);
	size_t *index = FindTrackedResourceIndexLocked(resource);
	if (index && *index < gResources.size()) {
		const ResourceRecord &resourceRecord = gResources[*index];
		record->resourceDesc = resourceRecord.desc;
		record->hasResourceDesc = true;
		if (resourceRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			record->gpuVirtualAddress = resourceRecord.gpuVirtualAddress;
		if (resourceRecord.hasHeapType) {
			record->resourceHeapType = static_cast<UINT>(resourceRecord.heapType);
			record->hasResourceHeapType = true;
		}
		record->currentState = resourceRecord.currentState;
		record->hasCurrentState = resourceRecord.hasCurrentState;
		record->stateTrackedByBarrier = resourceRecord.stateTrackedByBarrier;
	}
	ReleaseSRWLockShared(&gResourceLock);
}

void FillResourcePointerInfo(DescriptorRecord *record, ID3D12Resource *resource)
{
	if (!record || !resource)
		return;

	record->resource = resource;
	if (DX12ResourceTrackingPolicyUtils::NeedsFullResourceMetadata()) {
		FillResourceInfo(record, resource);
	} else {
		const D3D12_RESOURCE_DESC desc = resource->GetDesc();
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
			record->resourceDesc = desc;
			record->hasResourceDesc = true;
			record->gpuVirtualAddress = resource->GetGPUVirtualAddress();
		}
	}
}

void CaptureDescriptorResourcePointer(DescriptorRecord *record, ID3D12Resource *resource)
{
	if (!record || !resource)
		return;
	// Descriptor creation already captures the descriptor value itself. Keep
	// only the resource identity on the caller thread and defer resource-desc /
	// state completion to query or dump time.
	record->resource = resource;
}

bool ResolveBufferByGpuVa(UINT64 gpuVa, UINT64 size, DescriptorRecord *record)
{
	if (!record || gpuVa == 0)
		return false;

	bool resolved = false;
	const UINT64 requestedEnd = gpuVa + size;
	if (requestedEnd < gpuVa)
		return false;

	AcquireSRWLockShared(&gResourceLock);
	auto foundBuffer = gBufferResourceByGpuVa.upper_bound(gpuVa);
	if (foundBuffer != gBufferResourceByGpuVa.begin()) {
		--foundBuffer;
		if (foundBuffer->second < gResources.size()) {
			const ResourceRecord &resource = gResources[foundBuffer->second];
			const UINT64 begin = resource.gpuVirtualAddress;
			const UINT64 realEnd = resource.gpuVirtualAddressRealEnd ?
				resource.gpuVirtualAddressRealEnd : begin + resource.size;
			const UINT64 oobEnd = resource.gpuVirtualAddressOobEnd ?
				resource.gpuVirtualAddressOobEnd : realEnd;
			if (resource.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
				begin == 0 || resource.size == 0 ||
				gpuVa < begin || gpuVa >= realEnd) {
				ReleaseSRWLockShared(&gResourceLock);
				return false;
			}
			record->resource = resource.resource;
			record->resourceOffset = gpuVa - begin;
			const UINT64 available = realEnd - gpuVa;
			record->viewSize = (available && size > available) ? available : size;
			record->gpuVirtualAddress = gpuVa;
			if (DX12ResourceTrackingPolicyUtils::NeedsFullResourceMetadata()) {
				record->resourceDesc = resource.desc;
				record->hasResourceDesc = true;
			}
			if (resource.hasHeapType) {
				record->resourceHeapType = static_cast<UINT>(resource.heapType);
				record->hasResourceHeapType = true;
			}
			record->currentState = resource.currentState;
			record->hasCurrentState = resource.hasCurrentState;
			record->stateTrackedByBarrier = resource.stateTrackedByBarrier;
			resolved = true;
		}
	}
	ReleaseSRWLockShared(&gResourceLock);
	return resolved;
}

static UINT DxgiFormatBytesPerElement(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R32G32B32A32_TYPELESS:
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32A32_SINT:
		return 16;
	case DXGI_FORMAT_R32G32B32_TYPELESS:
	case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_R32G32B32_UINT:
	case DXGI_FORMAT_R32G32B32_SINT:
		return 12;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R16G16B16A16_SNORM:
	case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R32G32_TYPELESS:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R32G32_SINT:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		return 8;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
	case DXGI_FORMAT_R10G10B10A2_UNORM:
	case DXGI_FORMAT_R10G10B10A2_UINT:
	case DXGI_FORMAT_R11G11B10_FLOAT:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_R16G16_TYPELESS:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_R16G16_UINT:
	case DXGI_FORMAT_R16G16_SNORM:
	case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R32_UINT:
	case DXGI_FORMAT_R32_SINT:
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
	case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
	case DXGI_FORMAT_R8G8_B8G8_UNORM:
	case DXGI_FORMAT_G8R8_G8B8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		return 4;
	case DXGI_FORMAT_R8G8_TYPELESS:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8G8_UINT:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R8G8_SINT:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
	case DXGI_FORMAT_R16_UINT:
	case DXGI_FORMAT_R16_SNORM:
	case DXGI_FORMAT_R16_SINT:
	case DXGI_FORMAT_B5G6R5_UNORM:
	case DXGI_FORMAT_B5G5R5A1_UNORM:
	case DXGI_FORMAT_B4G4R4A4_UNORM:
		return 2;
	case DXGI_FORMAT_R8_TYPELESS:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R8_UINT:
	case DXGI_FORMAT_R8_SNORM:
	case DXGI_FORMAT_R8_SINT:
	case DXGI_FORMAT_A8_UNORM:
		return 1;
	default:
		return 0;
	}
}

static UINT SrvBufferBytesPerElement(const D3D12_SHADER_RESOURCE_VIEW_DESC &desc)
{
	if (desc.Buffer.StructureByteStride)
		return desc.Buffer.StructureByteStride;
	if (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)
		return 4;
	return DxgiFormatBytesPerElement(desc.Format);
}

static UINT UavBufferBytesPerElement(const D3D12_UNORDERED_ACCESS_VIEW_DESC &desc)
{
	if (desc.Buffer.StructureByteStride)
		return desc.Buffer.StructureByteStride;
	if (desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW)
		return 4;
	return DxgiFormatBytesPerElement(desc.Format);
}

void FillSrvBufferView(DescriptorRecord *record)
{
	if (!record || !record->hasDesc ||
		record->srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
		return;

	const D3D12_BUFFER_SRV &buffer = record->srv.Buffer;
	const UINT bytesPerElement = SrvBufferBytesPerElement(record->srv);
	record->resourceOffset = buffer.FirstElement * bytesPerElement;
	record->viewSize = static_cast<UINT64>(buffer.NumElements) * bytesPerElement;
	if (record->viewSize == 0 && record->resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		record->viewSize = record->resourceDesc.Width > record->resourceOffset ?
			record->resourceDesc.Width - record->resourceOffset : 0;
}

void FillUavBufferView(DescriptorRecord *record)
{
	if (!record || !record->hasDesc ||
		record->uav.ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
		return;

	const D3D12_BUFFER_UAV &buffer = record->uav.Buffer;
	const UINT bytesPerElement = UavBufferBytesPerElement(record->uav);
	record->resourceOffset = buffer.FirstElement * bytesPerElement;
	record->viewSize = static_cast<UINT64>(buffer.NumElements) * bytesPerElement;
	if (record->viewSize == 0 && record->resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		record->viewSize = record->resourceDesc.Width > record->resourceOffset ?
			record->resourceDesc.Width - record->resourceOffset : 0;
}

static bool DescriptorSlotFromHeapLocked(
	size_t heapIndex, SIZE_T cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE *requiredType,
	DescriptorSlotLocation *location, UINT *slotsAvailable)
{
	if (heapIndex >= gDescriptorHeaps.size() || !gDescriptorHeaps[heapIndex] || !cpuHandle || !location)
		return false;
	DescriptorHeapRecord &heap = *gDescriptorHeaps[heapIndex];
	if ((requiredType && heap.desc.Type != *requiredType) ||
		heap.cpuStart == 0 || heap.increment == 0 || heap.desc.NumDescriptors == 0)
		return false;
	const SIZE_T begin = heap.cpuStart;
	const SIZE_T offset = cpuHandle >= begin ? cpuHandle - begin : 0;
	if (cpuHandle < begin || offset % heap.increment != 0)
		return false;
	const SIZE_T slot = offset / heap.increment;
	if (slot >= heap.desc.NumDescriptors || slot > UINT_MAX)
		return false;
	location->heapIndex = heapIndex;
	location->slot = static_cast<UINT>(slot);
	if (slotsAvailable)
		*slotsAvailable = heap.desc.NumDescriptors - location->slot;
	return true;
}

bool ResolveDescriptorSlotForCpuHandleLocked(
	SIZE_T cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE *requiredType,
	DescriptorSlotLocation *location, UINT *slotsAvailable)
{
	if (!cpuHandle || !location)
		return false;
	// One-entry TLS cache of the heap that resolved the previous handle:
	// games walk descriptors sequentially, so most lookups hit it directly.
	static thread_local size_t cachedHeapIndex = SIZE_MAX;
	if (DescriptorSlotFromHeapLocked(
			cachedHeapIndex, cpuHandle, requiredType, location, slotsAvailable))
		return true;
	auto heapByStart = gDescriptorHeapByCpuStart.upper_bound(cpuHandle);
	if (heapByStart == gDescriptorHeapByCpuStart.begin())
		return false;
	--heapByStart;
	if (DescriptorSlotFromHeapLocked(
			heapByStart->second, cpuHandle, requiredType, location, slotsAvailable)) {
		cachedHeapIndex = heapByStart->second;
		return true;
	}
	return false;
}


bool DescriptorValueUnchanged(SIZE_T cpuHandle, UINT64 valueId)
{
	if (!cpuHandle || valueId == 0)
		return false;

	DescriptorRecord current;
	if (DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(
			cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, &current))
		return current.valueId == valueId;

	AcquireSRWLockShared(&gDescriptorLock);
	const auto found = gDescriptorByCpuHandle.find(cpuHandle);
	const bool ledgerMatches = found != gDescriptorByCpuHandle.end() &&
		found->second.valueId == valueId;
	ReleaseSRWLockShared(&gDescriptorLock);
	return ledgerMatches;
}


void DX12StoreRootSignatureRecord(RootSignatureRecord record)
{
	AcquireSRWLockExclusive(&gDescriptorLock);
	if (++gRootSignatureRegistrationGeneration == 0)
		++gRootSignatureRegistrationGeneration;
	record.registrationGeneration = gRootSignatureRegistrationGeneration;
	const auto found = gRootSignatureByPtr.find(record.rootSignature);
	if (found != gRootSignatureByPtr.end()) {
		gRootSignatures[found->second] = std::move(record);
	} else {
		gRootSignatureByPtr[record.rootSignature] = gRootSignatures.size();
		gRootSignatures.push_back(std::move(record));
	}
	gDX12RootSignatureEpoch.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&gDescriptorLock);
}


void DX12RecordRootSignatureImmediate(
	ID3D12RootSignature *rootSignature,
	UINT nodeMask,
	const void *blob,
	SIZE_T blobLength)
{
	if (!rootSignature || !blob || blobLength == 0)
		return;

	RootSignatureRecord record;
	record.rootSignature = rootSignature;
	record.hash = Fnv1a64(blob, blobLength);
	record.size = blobLength;
	record.nodeMask = nodeMask;
	ParseRootSignatureBlob(&record, blob, blobLength);

	DX12StoreRootSignatureRecord(std::move(record));
}

void DX12PrimeDescriptorHistoryForHunting()
{
	// Ordinary Hunting reads the current chunked descriptors. Only prime a
	// capture that will consume historical values.
	if (!DX12HuntNeedsHotPath() || !DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory())
		return;
	const auto session = DX12FrameAnalysisState::CapturingSessionFast();
	if (!session)
		return;

	AcquireSRWLockExclusive(&gDescriptorLock);
	size_t occupied = 0;
	size_t primed = 0;
	for (const auto &entry : gDescriptorHeaps) {
		if (!entry)
			continue;
		DescriptorHeapRecord &heap = *entry;
		// Capture history uses the dense compatibility adapter.
		if (!EnsureDescriptorHeapStorageLocked(&heap))
			continue;
		DescriptorHeapRecord::StateLocks *stateLocks = heap.stateLocks.get();
		if (stateLocks)
			stateLocks->LockAllExclusive();
		if (stateLocks && !stateLocks->IsActive()) {
			stateLocks->UnlockAllExclusive();
			continue;
		}
		{
			std::lock_guard historyLock(gDescriptorHistoryLock);
			if (DX12FrameAnalysisState::CapturingSessionFast() == session &&
					PrepareDescriptorHistorySessionLocked(heap, session)) {
				const UINT slotCount = static_cast<UINT>(
					min(heap.slots.size(), heap.occupied.size()));
				for (UINT slot = 0; slot < slotCount; ++slot) {
					if (!DescriptorHeapSlotOccupied(heap, slot))
						continue;
					occupied++;
					if (slot < heap.slotHistory.size() && !heap.slotHistory[slot].empty())
						continue;
					const DescriptorRecord *record = DescriptorHeapSlot(&heap, slot);
					if (!record || (record->kindId == DescriptorKind::CBV_ID && !DX12StageGates::CompleteLogical()))
						continue;
					AppendDescriptorHistoryLocked(heap, slot, record, gDescriptorHistoryFirstEpoch);
					primed++;
				}
			}
		}
		if (stateLocks)
			stateLocks->UnlockAllExclusive();
	}
	{
		std::shared_lock historyLock(gDescriptorHistoryLock);
		DX12_LOG("DX12DescriptorHistoryPrime",
			"heaps=%zu,occupied=%zu,primed=%zu,epoch=%llu,historyEntries=%zu",
			gDescriptorHeaps.size(),
			occupied,
			primed,
			static_cast<unsigned long long>(gDescriptorEpoch),
			DescriptorHeapHistoryEntriesLocked());
	}
	ReleaseSRWLockExclusive(&gDescriptorLock);
}

UINT64 CurrentDescriptorEpoch()
{
	if (!DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory())
		return 0;
	const auto session = DX12FrameAnalysisState::CapturingSessionFast();
	if (!session)
		return 0;
	std::shared_lock historyLock(gDescriptorHistoryLock);
	if (session < gDescriptorHistorySession)
		return 0;
	return session > gDescriptorHistorySession ? gDescriptorEpoch + 1 : gDescriptorEpoch;
}

UINT64 CurrentDescriptorQuerySerial()
{
	return gDescriptorQuerySerial.load(std::memory_order_acquire);
}

namespace {

struct CachedHeapVersionEntry
{
	ID3D12DescriptorHeap *heap = nullptr;
	std::shared_ptr<const DX12DescriptorHeapVersion> version;
};

struct TlsRootSigCacheEntry
{
	ID3D12RootSignature *ptr = nullptr;
	UINT64 epoch = 0;
	std::shared_ptr<const DX12RootSignatureSummary> summary;
};

} // namespace

UINT64 DX12GetDescriptorHeapVersion(ID3D12DescriptorHeap *heap)
{
	if (!heap)
		return 0;

	// Draws reuse a small working set of descriptor heaps (primary 1M CBV/SRV/UAV
	// heap + sampler heap + temporary ring heaps). Keep 4 TLS entries so temporary
	// ring heaps do not evict the primary heap. Only the atomic version token is
	// retained; destruction sets kRetiredBit so load() returns 0 before address reuse.
	static constexpr size_t kCacheSize = 4;
	static thread_local std::array<CachedHeapVersionEntry, kCacheSize> cache{};
	static thread_local size_t nextVictim = 0;

	for (size_t i = 0; i < kCacheSize; ++i) {
		if (cache[i].heap == heap && cache[i].version) {
			const auto version = cache[i].version->Read();
			if (version) {
				if (i != 0)
					std::swap(cache[0], cache[i]);
				return version;
			}
			cache[i].heap = nullptr;
			cache[i].version.reset();
			break;
		}
	}

	UINT64 version = 0;
	std::shared_ptr<const DX12DescriptorHeapVersion> token;
	AcquireSRWLockShared(&gDescriptorLock);
	std::unordered_map<ID3D12DescriptorHeap*, size_t>::const_iterator found =
		gDescriptorHeapByPtr.find(heap);
	if (found != gDescriptorHeapByPtr.end() &&
		found->second < gDescriptorHeaps.size()) {
		const DescriptorHeapRecord &record = *gDescriptorHeaps[found->second];
		if (record.heap == heap && record.stateLocks) {
			token = record.stateLocks->VersionToken();
			version = token->Read();
		}
	}
	ReleaseSRWLockShared(&gDescriptorLock);
	if (token && version) {
		size_t slot = kCacheSize;
		for (size_t i = 0; i < kCacheSize; ++i) {
			if (!cache[i].heap) {
				slot = i;
				break;
			}
		}
		if (slot == kCacheSize)
			slot = 1 + (nextVictim++ % (kCacheSize - 1));
		cache[slot].heap = heap;
		cache[slot].version = std::move(token);
	}
	return version;
}

bool DX12GetDescriptorSlotVersions(
	ID3D12DescriptorHeap *heap,
	const UINT *slots,
	size_t count,
	UINT64 *versions)
{
	if (!heap || (!slots && count) || (!versions && count))
		return false;
	for (size_t index = 0; index < count; ++index)
		versions[index] = 0;
	if (!DX12StageGates::CompleteLogical())
		return false;

	bool foundHeap = false;
	AcquireSRWLockShared(&gDescriptorLock);
	std::unordered_map<ID3D12DescriptorHeap*, size_t>::const_iterator found =
		gDescriptorHeapByPtr.find(heap);
	if (found != gDescriptorHeapByPtr.end() &&
			found->second < gDescriptorHeaps.size()) {
		const DescriptorHeapRecord &record = *gDescriptorHeaps[found->second];
		if (record.heap == heap && record.stateLocks) {
			foundHeap = true;
			for (size_t index = 0; index < count; ++index) {
				if (slots[index] >= record.desc.NumDescriptors) {
					foundHeap = false;
					break;
				}
				versions[index] = record.stateLocks->ReadSlotVersion(slots[index]);
			}
		}
	}
	ReleaseSRWLockShared(&gDescriptorLock);
	return foundHeap;
}

bool DX12GetDescriptorSlotIdentities(
	ID3D12DescriptorHeap *heap,
	const UINT *slots,
	size_t count,
	UINT64 *versions,
	UINT64 *valueIds)
{
	if (!heap || (!slots && count) || (!versions && count) || (!valueIds && count))
		return false;
	for (size_t index = 0; index < count; ++index) {
		versions[index] = 0;
		valueIds[index] = 0;
	}
	if (!DX12StageGates::CompleteLogicalViews())
		return false;

	bool foundHeap = false;
	AcquireSRWLockShared(&gDescriptorLock);
	std::unordered_map<ID3D12DescriptorHeap*, size_t>::const_iterator found =
		gDescriptorHeapByPtr.find(heap);
	if (found != gDescriptorHeapByPtr.end() &&
			found->second < gDescriptorHeaps.size()) {
		const DescriptorHeapRecord &record = *gDescriptorHeaps[found->second];
		if (record.heap == heap && record.stateLocks) {
			foundHeap = true;
			for (size_t index = 0; index < count; ++index) {
				if (slots[index] >= record.desc.NumDescriptors) {
					foundHeap = false;
					break;
				}
				DescriptorHeapRecord::StateLocks::SlotIdentity identity;
				if (!record.stateLocks->ObserveSlotIdentity(slots[index], &identity)) {
					foundHeap = false;
					break;
				}
				versions[index] = identity.version;
				valueIds[index] = identity.valueId;
			}
		}
	}
	ReleaseSRWLockShared(&gDescriptorLock);
	return foundHeap;
}

void BumpDescriptorQuerySerial()
{
	UINT64 current = gDescriptorQuerySerial.load(std::memory_order_relaxed);
	for (;;) {
		UINT64 next = current == UINT64_MAX ? 1 : current + 1;
		if (gDescriptorQuerySerial.compare_exchange_weak(
				current,
				next,
				std::memory_order_release,
				std::memory_order_relaxed))
			return;
	}
}

void RecordRuntimeDescriptor(DescriptorRecord &&record)
{
	if (!record.cpuHandle) {
		ReleaseDescriptorRecordResources(&record);
		return;
	}
	DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(record.cpuHandle, std::move(record));
}

void DX12RecordPsoRootSignature(
	UINT64 psoIndex, const char *kind, ID3D12PipelineState *pipelineState,
	ID3D12RootSignature *rootSignature)
{
	// Hot-path dispatch decisions depend on PSO->root-signature identity. Keep
	// that mapping synchronous at PSO creation time instead of letting queue
	// latency leak into per-dispatch binding collection.
	DX12RecordPsoRootSignatureImmediate(psoIndex, kind, pipelineState, rootSignature);
}

void DX12RecordPsoRootSignatureImmediate(
	UINT64 psoIndex, const char *kind, ID3D12PipelineState *pipelineState,
	ID3D12RootSignature *rootSignature)
{
	PsoRootRecord record;
	record.psoIndex = psoIndex;
	record.kind = kind ? kind : "";
	record.pipelineState = pipelineState;
	record.rootSignature = rootSignature;

	AcquireSRWLockExclusive(&gDescriptorLock);
	auto found = gPsoRootByIndex.find(psoIndex);
	if (found != gPsoRootByIndex.end()) {
		gPsoRoots[found->second] = std::move(record);
	} else {
		gPsoRootByIndex[psoIndex] = gPsoRoots.size();
		gPsoRoots.push_back(std::move(record));
	}
	ReleaseSRWLockExclusive(&gDescriptorLock);
}
void DX12ForgetPsoRootSignature(UINT64 psoIndex, ID3D12PipelineState *pipeline)
{
	AcquireSRWLockExclusive(&gDescriptorLock);
	const auto entry = gPsoRootByIndex.find(psoIndex);
	if (entry != gPsoRootByIndex.end()) {
		const size_t slot = entry->second;
		if (gPsoRoots[slot].pipelineState == pipeline) {
			if (slot != gPsoRoots.size() - 1) {
				gPsoRoots[slot] = std::move(gPsoRoots.back());
				gPsoRootByIndex.find(gPsoRoots[slot].psoIndex)->second = slot;
			}
			gPsoRoots.pop_back();
			gPsoRootByIndex.erase(entry);
		}
	}
	ReleaseSRWLockExclusive(&gDescriptorLock);
}

void DX12RecordResourceBarrier(UINT numBarriers, const D3D12_RESOURCE_BARRIER *barriers)
{
	if (!DX12ResourceCollectQueue::EnqueueResourceBarriers(numBarriers, barriers, "DX12RecordResourceBarrier"))
		DX12RecordResourceBarrierImmediate(numBarriers, barriers);
}

void DX12RecordResourceBarrierImmediate(UINT numBarriers, const D3D12_RESOURCE_BARRIER *barriers)
{
	if (!barriers || numBarriers == 0)
		return;

	// Acquire wrapper references outside the batch lock. Most barrier batches
	// fit on the stack; all references outlive the lock and are released after it.
	std::array<DX12WrapperResourceRecord, 8> local;
	std::vector<DX12WrapperResourceRecord> overflow(numBarriers > local.size() ? numBarriers : 0);
	auto *wrappers = overflow.empty() ? local.data() : overflow.data();
	for (UINT i = 0; i < numBarriers; ++i) {
		if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barriers[i].Transition.pResource)
			wrappers[i] = DX12AcquireWrapperResourceRecord(barriers[i].Transition.pResource);
	}

	AcquireSRWLockExclusive(&gResourceLock);
	for (UINT i = 0; i < numBarriers; ++i) {
		const auto &barrier = barriers[i];
		if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !barrier.Transition.pResource)
			continue;
		ResourceRecord *wrapper = wrappers[i].record;
		ResourceRecord *physical = nullptr;
		// A capture retains the native texture and may outlive its application
		// wrapper. Keep the depth resource's native record current as well.
		if (!wrapper || (wrapper->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			const size_t *index = FindTrackedResourceIndexLocked(barrier.Transition.pResource);
			if (index && *index < gResources.size())
				physical = &gResources[*index];
		}
		const auto isMultiPlaneFormat = [](DXGI_FORMAT fmt) {
			switch (fmt) {
			case DXGI_FORMAT_R32G8X24_TYPELESS:
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
			case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
			case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
			case DXGI_FORMAT_R24G8_TYPELESS:
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
			case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
			case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			case DXGI_FORMAT_NV12:
			case DXGI_FORMAT_420_OPAQUE:
			case DXGI_FORMAT_NV11:
			case DXGI_FORMAT_P010:
			case DXGI_FORMAT_P016:
			case DXGI_FORMAT_P208:
			case DXGI_FORMAT_V208:
			case DXGI_FORMAT_V408:
				return true;
			default:
				return false;
			}
		};
		const auto updateState = [&](ResourceRecord *record) {
			if (!record)
				return;
			const bool singleSubresourceTexture =
				barrier.Transition.Subresource == 0 &&
				record->desc.MipLevels == 1 &&
				(record->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
					record->desc.DepthOrArraySize == 1) &&
				(record->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0 &&
				!isMultiPlaneFormat(record->desc.Format);
			record->hasCurrentState =
				barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
				(barrier.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
					record->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
					singleSubresourceTexture);
			if (record->hasCurrentState)
				record->currentState = barrier.Transition.StateAfter;
			record->stateTrackedByBarrier = true;
			if ((barrier.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
					barrier.Transition.Subresource == 0) &&
				record->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
				record->ObserveSubresource0(barrier.Flags, barrier.Transition.StateAfter);
			}
			DX12ResourcePublishedState *published =
				std::atomic_ref<DX12ResourcePublishedState*>(record->publishedState)
					.load(std::memory_order_acquire);
			if (published) {
				const UINT64 gen = std::atomic_ref<UINT64>(record->identityGeneration)
					.load(std::memory_order_relaxed);
				if (gen && published->identityGeneration.load(std::memory_order_relaxed) == gen)
					published->PublishState(*record);
			}
		};
		updateState(wrapper);
		updateState(physical);
	}
	ReleaseSRWLockExclusive(&gResourceLock);
}

// State query for the async readback pipeline (DX12AsyncContentReadback.inl).
// Returns the tracked current state of a resource from the same records the
// barrier recorder maintains. knownOut=false when no state is known (created
// before tracking was enabled, or never observed); barrierTrackedOut=true
// when the state came from an explicit ResourceBarrier transition (creation
// initialState alone cannot distinguish COMMON-promotion engines from
// explicit-state engines that never barriered this resource yet).
bool DX12GetResourceCurrentState(
	ID3D12Resource *resource,
	D3D12_RESOURCE_STATES *stateOut,
	bool *knownOut,
	bool *barrierTrackedOut)
{
	if (stateOut)
		*stateOut = D3D12_RESOURCE_STATE_COMMON;
	if (knownOut)
		*knownOut = false;
	if (barrierTrackedOut)
		*barrierTrackedOut = false;
	if (!resource)
		return false;

	auto wrapper = DX12AcquireWrapperResourceRecord(resource);
	AcquireSRWLockShared(&gResourceLock);
	const ResourceRecord *record = wrapper.record;
	// A wrapper with no barrier history can use the creation record. After a
	// partial transition the whole-resource state is unknown, including when
	// the creation record still contains the old initial state.
	if (!record || (!record->hasCurrentState && !record->stateTrackedByBarrier)) {
		const size_t *index = FindTrackedResourceIndexLocked(resource);
		record = index && *index < gResources.size() ? &gResources[*index] : nullptr;
	}
	const bool known = record && record->resource && record->hasCurrentState;
	if (known && stateOut)
		*stateOut = record->currentState;
	if (knownOut)
		*knownOut = known;
	if (barrierTrackedOut && record)
		*barrierTrackedOut = record->stateTrackedByBarrier;
	ReleaseSRWLockShared(&gResourceLock);
	return known;
}

bool DX12GetTextureSubresource0State(
	ID3D12Resource *resource,
	D3D12_RESOURCE_STATES *stateOut)
{
	if (stateOut)
		*stateOut = D3D12_RESOURCE_STATE_COMMON;
	if (!resource)
		return false;

	auto wrapper = DX12AcquireWrapperResourceRecord(resource);
	if (wrapper.record) {
		const uint32_t sub0 = std::atomic_ref<const uint32_t>(wrapper.record->trackedSubresource0State)
			.load(std::memory_order_relaxed);
		if (sub0 != ResourceRecord::Unobserved) {
			if (sub0 == ResourceRecord::SplitPending)
				return false;
			if (stateOut)
				*stateOut = static_cast<D3D12_RESOURCE_STATES>(sub0);
			return true;
		}
	}

	AcquireSRWLockShared(&gResourceLock);
	const size_t *index = FindTrackedResourceIndexLocked(resource);
	const ResourceRecord *physical = index && *index < gResources.size() ? &gResources[*index] : nullptr;
	if (physical) {
		const uint32_t sub0 = std::atomic_ref<const uint32_t>(physical->trackedSubresource0State)
			.load(std::memory_order_relaxed);
		if (sub0 != ResourceRecord::Unobserved) {
			ReleaseSRWLockShared(&gResourceLock);
			if (sub0 == ResourceRecord::SplitPending)
				return false;
			if (stateOut)
				*stateOut = static_cast<D3D12_RESOURCE_STATES>(sub0);
			return true;
		}
	}
	const ResourceRecord *record = (wrapper.record && wrapper.record->hasCurrentState) ? wrapper.record : physical;
	const bool known = record && record->resource && record->hasCurrentState;
	if (known && stateOut)
		*stateOut = record->currentState;
	ReleaseSRWLockShared(&gResourceLock);
	return known;
}

UINT64 DX12GetRootSignatureRegistrationGeneration(ID3D12RootSignature *rootSignature)
{
	if (!rootSignature)
		return 0;
	AcquireSRWLockShared(&gDescriptorLock);
	const auto found = gRootSignatureByPtr.find(rootSignature);
	const UINT64 generation = found != gRootSignatureByPtr.end() && found->second < gRootSignatures.size() ?
		gRootSignatures[found->second].registrationGeneration : 0;
	ReleaseSRWLockShared(&gDescriptorLock);
	return generation;
}


std::shared_ptr<const DX12RootSignatureSummary> DX12GetRootSignatureSummaryShared(
	ID3D12RootSignature *rootSignature)
{
	if (!rootSignature)
		return nullptr;

	static constexpr size_t kCacheSize = 32;
	static thread_local TlsRootSigCacheEntry tlsCache[kCacheSize];

	const UINT64 epoch = gDX12RootSignatureEpoch.load(std::memory_order_acquire);
	const size_t slot = ( (reinterpret_cast< uintptr_t >(rootSignature) >> 4) ^ (reinterpret_cast< uintptr_t >(rootSignature) >> 13) ) & (kCacheSize - 1);
	TlsRootSigCacheEntry &entry = tlsCache[slot];
	if (entry.ptr == rootSignature && entry.epoch == epoch)
		return entry.summary;

	AcquireSRWLockShared(&gDescriptorLock);
	const auto found = gRootSignatureByPtr.find(rootSignature);
	if (found == gRootSignatureByPtr.end() || found->second >= gRootSignatures.size()) {
		ReleaseSRWLockShared(&gDescriptorLock);
		return nullptr;
	}
	const RootSignatureRecord &record = gRootSignatures[found->second];
	auto sharedSummary = std::make_shared<DX12RootSignatureSummary>();
	sharedSummary->rootSignature = record.rootSignature;
	sharedSummary->hash = record.hash;
	sharedSummary->size = record.size;
	sharedSummary->nodeMask = record.nodeMask;
	sharedSummary->version = record.version;
	sharedSummary->registrationGeneration = record.registrationGeneration;
	sharedSummary->flags = record.flags;
	sharedSummary->parsed = record.parsed;
	sharedSummary->parameters = record.parameters;
	sharedSummary->staticSamplers = record.staticSamplers;
	ReleaseSRWLockShared(&gDescriptorLock);

	entry.ptr = rootSignature;
	entry.epoch = epoch;
	entry.summary = sharedSummary;
	return sharedSummary;
}

bool DX12GetRootSignatureSummary(
	ID3D12RootSignature *rootSignature, DX12RootSignatureSummary *summary)
{
	const auto shared = DX12GetRootSignatureSummaryShared(rootSignature);
	if (!shared || !summary)
		return false;
	*summary = *shared;
	return true;
}

bool DX12GetPsoRootSignature(UINT64 psoIndex, ID3D12RootSignature **rootSignature)
{
	if (!psoIndex || !rootSignature)
		return false;

	*rootSignature = nullptr;
	AcquireSRWLockShared(&gDescriptorLock);
	std::unordered_map<UINT64, size_t>::iterator found =
		gPsoRootByIndex.find(psoIndex);
	if (found == gPsoRootByIndex.end() ||
		found->second >= gPsoRoots.size() ||
		!gPsoRoots[found->second].rootSignature) {
		ReleaseSRWLockShared(&gDescriptorLock);
		return false;
	}
	*rootSignature = gPsoRoots[found->second].rootSignature;
	ReleaseSRWLockShared(&gDescriptorLock);
	return true;
}

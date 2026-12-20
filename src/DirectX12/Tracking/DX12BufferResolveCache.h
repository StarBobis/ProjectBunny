// GPU-VA buffer resolve cache, wrapper shards and stats.
// Split from DX12Tracking.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12ResourcePublishedState.h"
#include <algorithm>
#include <shared_mutex>
#include <utility>
#include <vector>
#include <wrl/client.h>

struct BufferResolveCacheEntry
{
	UINT64 begin = 0;
	UINT64 end = 0;
	DX12BufferResourceSummary summary = {};
};

struct DX12BufferResolveCacheInvalidationStats
{
	size_t removedEntries = 0;
	bool rangeChanged = false;
};

struct DX12BufferResolveInvalidatedRange
{
	std::atomic<UINT64> epoch{0};
	// A resource range replacement can invalidate both its old and new GPUVA
	// ranges in one epoch. Keep both instead of letting the second append
	// overwrite the first; a third range is conservatively coalesced by the
	// journal writer below.
	// Atomic fields allow lock-free seqlock-style negative cache validation
	// without data races; on x86-64 relaxed loads/stores compile to plain mov.
	std::atomic<UINT64> begin{0};
	std::atomic<UINT64> end{0};
	std::atomic<UINT64> secondBegin{0};
	std::atomic<UINT64> secondEnd{0};
};

constexpr size_t kDX12BufferResolveInvalidationHistoryCapacity = 4096;

struct PsoRootRecord
{
	UINT64 psoIndex = 0;
	std::string kind;
	ID3D12PipelineState *pipelineState = nullptr;
	ID3D12RootSignature *rootSignature = nullptr;
};

extern SRWLOCK gResourceLock;
extern SRWLOCK gDescriptorLock;
extern std::shared_mutex gDescriptorHistoryLock;
extern std::vector<RootSignatureRecord> gRootSignatures;
void DX12StoreRootSignatureRecord(RootSignatureRecord record);
extern std::vector<std::shared_ptr<DescriptorHeapRecord>> gDescriptorHeaps;
extern std::atomic<uint64_t> gDescriptorHeapRetireGeneration;
extern std::vector<size_t> gFreeDescriptorHeapSlots;
extern std::unordered_map<ID3D12RootSignature*, size_t> gRootSignatureByPtr;
extern std::unordered_map<ID3D12DescriptorHeap*, size_t> gDescriptorHeapByPtr;
extern std::map<SIZE_T, size_t> gDescriptorHeapByCpuStart;
// CPU ledger for descriptors without a tracked heap slot. FindLatestDescriptor
// looks in the heap first and falls back to this map.
extern std::unordered_map<SIZE_T, DescriptorRecord> gDescriptorByCpuHandle;
extern std::vector<PsoRootRecord> gPsoRoots;
extern std::unordered_map<UINT64, size_t> gPsoRootByIndex;
extern std::vector<ResourceRecord> gResources;
extern std::vector<size_t> gFreeResourceSlots;
extern size_t gLiveResourceCount;
extern std::unordered_map<ID3D12Resource*, size_t> gResourceByPtr;
extern std::map<UINT64, size_t> gBufferResourceByGpuVa;
extern std::map<UINT64, BufferResolveCacheEntry> gBufferResolveCache;
// Fast GPU VA -> ResourceWrapper index: compact sorted 32-byte entries
// (2 per 64B cache line) storing endVa inline so range checks never chase
// ResourceWrapper::mRecord on non-matching entries. Cold wrapper pointers live
// in a parallel vector touched only during Register/Unregister.
struct GpuVaWrapperEntry {
	UINT64 startVa;
	UINT64 endVa;
	const ResourceRecord *record;
	// Registration serial: a released resource's VA can be reused by a newer
	// resource while a lingering wrapper entry still exists.  Resolution
	// picks the newest registration so stale entries cannot shadow the
	// current resource.
	UINT64 serial;
};
// Compact flat sorted GPU VA -> GpuVaWrapperEntry table: avoids per-node
// RB-tree HeapAlloc/HeapFree churn on transient buffers, keeps each shard's
// hot scan array contiguous in L1 cache, and tracks disjointness + maxSpan
// so the common non-overlapping case checks only 1 entry while overlapping/
// nested buffers remain fully covered.
class GpuVaWrapperFlatMap
{
public:
	using value_type = GpuVaWrapperEntry;
	using container_type = std::vector<value_type>;

	bool empty() const { return entries_.empty(); }
	size_t size() const { return entries_.size(); }
	const GpuVaWrapperEntry *data() const { return entries_.data(); }
	const GpuVaWrapperEntry &operator[](size_t index) const { return entries_[index]; }
	void *wrapper_at(size_t index) const { return wrappers_[index]; }

	// Returns first index with entries_[idx].startVa > key (upper_bound).
	size_t upper_bound_index(UINT64 key) const
	{
		size_t lo = 0;
		size_t hi = entries_.size();
		while (lo < hi) {
			const size_t mid = lo + ((hi - lo) >> 1);
			if (entries_[mid].startVa <= key)
				lo = mid + 1;
			else
				hi = mid;
		}
		return lo;
	}

	void emplace(const GpuVaWrapperEntry &entry, void *wrapper)
	{
		const size_t pos = upper_bound_index(entry.startVa);
		entries_.emplace(entries_.begin() + static_cast<ptrdiff_t>(pos), entry);
		wrappers_.emplace(wrappers_.begin() + static_cast<ptrdiff_t>(pos), wrapper);
		const UINT64 span = entry.endVa > entry.startVa ? (entry.endVa - entry.startVa) : 0;
		if (span > maxSpan_)
			maxSpan_ = span;
		if (entries_.size() == 1) {
			disjoint_ = true;
		} else if (disjoint_) {
			if (pos > 0 && entries_[pos - 1].endVa > entry.startVa)
				disjoint_ = false;
			else if (pos + 1 < entries_.size() && entry.endVa > entries_[pos + 1].startVa)
				disjoint_ = false;
		}
	}

	bool erase(UINT64 startVa, void *wrapper)
	{
		const size_t endPos = upper_bound_index(startVa);
		for (size_t i = endPos; i > 0; --i) {
			const size_t idx = i - 1;
			if (entries_[idx].startVa != startVa)
				break;
			if (wrappers_[idx] == wrapper) {
				entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(idx));
				wrappers_.erase(wrappers_.begin() + static_cast<ptrdiff_t>(idx));
				if (entries_.size() <= 1) {
					disjoint_ = true;
					maxSpan_ = entries_.empty() ? 0 :
						(entries_[0].endVa > entries_[0].startVa ?
							entries_[0].endVa - entries_[0].startVa : 0);
				} else if (!disjoint_ && entries_.size() <= 64) {
					RecomputeMetadata();
				}
				return true;
			}
		}
		return false;
	}

	bool is_disjoint() const { return disjoint_; }
	UINT64 max_span() const { return maxSpan_; }

	void ComputeBounds(UINT64 *outMinStart, UINT64 *outMaxEnd) const
	{
		if (entries_.empty()) {
			*outMinStart = 0;
			*outMaxEnd = 0;
			return;
		}
		UINT64 minStart = entries_[0].startVa;
		UINT64 maxEnd = 0;
		for (const GpuVaWrapperEntry &e : entries_) {
			if (e.endVa > maxEnd)
				maxEnd = e.endVa;
		}
		*outMinStart = minStart;
		*outMaxEnd = maxEnd;
	}

private:
	void RecomputeMetadata()
	{
		bool disjoint = true;
		UINT64 prevMaxEnd = 0;
		UINT64 maxSpan = 0;
		for (const GpuVaWrapperEntry &e : entries_) {
			if (e.startVa < prevMaxEnd)
				disjoint = false;
			if (e.endVa > prevMaxEnd)
				prevMaxEnd = e.endVa;
			const UINT64 span = e.endVa > e.startVa ? (e.endVa - e.startVa) : 0;
			if (span > maxSpan)
				maxSpan = span;
		}
		disjoint_ = disjoint;
		maxSpan_ = maxSpan;
	}

	container_type entries_;
	std::vector<void*> wrappers_;
	UINT64 maxSpan_ = 0;
	bool disjoint_ = true;
};

// Sharded by VA (1 MiB granularity, 1024 shards = 1 GiB wrap period):
// typical <=1 MiB buffers touch only 1 shard (instead of up to 16), and a
// 32-shard span cap covers up to 32 MiB buffers without falling back to the
// global gResourceLock map.
static constexpr UINT kGpuVaWrapperShardShift = 20;
static constexpr UINT kGpuVaWrapperShardBits = 10;
static constexpr UINT kGpuVaWrapperShardCount = 1u << kGpuVaWrapperShardBits;
struct alignas(64) GpuVaWrapperShard {
	SRWLOCK lock = SRWLOCK_INIT;
	std::atomic<uint32_t> entryCount{0};
	std::atomic<UINT64> minStartVa{0};
	std::atomic<UINT64> maxEndVa{0};
	GpuVaWrapperFlatMap wrappers;
};
extern GpuVaWrapperShard gGpuVaWrapperShards[kGpuVaWrapperShardCount];
extern std::atomic<UINT64> gGpuVaWrapperSerial;
extern std::atomic<size_t> gAliasedBufferAddressCount;
bool DX12TryResolveAliasedBufferAtAddressLocked(
	UINT64 beginAddress, UINT64 gpuVirtualAddress, UINT64 size,
	DX12BufferResourceSummary *summary, UINT64 *resolvedBegin, UINT64 *resolvedEnd);
inline UINT GpuVaWrapperShardIndex(UINT64 gpuVa)
{
	return static_cast<UINT>(
		(gpuVa >> kGpuVaWrapperShardShift) & (kGpuVaWrapperShardCount - 1));
}
inline GpuVaWrapperShard &GpuVaWrapperShardFor(UINT64 gpuVa)
{
	return gGpuVaWrapperShards[GpuVaWrapperShardIndex(gpuVa)];
}
void RegisterGpuVaWrapper(UINT64 gpuVa, void *wrapper, const ResourceRecord *record);
void UnregisterGpuVaWrapper(UINT64 gpuVa, void *wrapper, UINT64 size);
void DX12LinkWrapperRecordIdentity(ID3D12Resource *resource, ResourceRecord *wrapperRecord);
void DX12ModForgetPreSkinActiveBaselineForResource(ID3D12Resource *resource);

// The COM reference keeps the wrapper's in-place record alive. Drop it after
// releasing resource/descriptor locks, since the last Release can destroy the wrapper.
struct DX12WrapperResourceRecord {
	Microsoft::WRL::ComPtr<IUnknown> owner;
	ResourceRecord *record = nullptr;
};
DX12WrapperResourceRecord DX12AcquireWrapperResourceRecord(ID3D12Resource *resource);
// Locked variants for Tracking TUs whose callers already hold gResourceLock
// (defined in DX12ResourceContentHashing.cpp).
bool DX12FillBufferSummaryFromRecordLocked(
	UINT64 gpuVirtualAddress, UINT64 size, DX12BufferResourceSummary *summary);
const char *DX12DiagnoseBufferResolveByGpuVaLocked(
	UINT64 gpuVirtualAddress, UINT64 size,
	UINT64 *nearestBegin, UINT64 *nearestEnd, UINT64 *nearestResource);
extern std::atomic<UINT64> gBufferResolveGeneration;
extern std::atomic<UINT64> gResourceIdentityGeneration;
extern std::atomic<UINT64> gDescriptorQuerySerial;
extern bool gCleanupRegistered;
extern UINT64 gResourcesRecordedFromCreate;
extern UINT64 gBufferResolveInvalidationEpoch;
extern std::atomic<UINT64> gBufferResolveInvalidationEpochAtomic;
extern std::atomic<UINT64> gBufferResolveDestroyEpochAtomic;
extern DX12BufferResolveInvalidatedRange gBufferResolveInvalidatedRanges[kDX12BufferResolveInvalidationHistoryCapacity];

class DX12BufferResolveCacheUtils
{
public:
static bool RangesOverlap(UINT64 beginA, UINT64 endA, UINT64 beginB, UINT64 endB)
{
	return beginA < endB && beginB < endA;
}

static UINT64 NormalizeRangeEnd(UINT64 begin, UINT64 end)
{
	if (end > begin)
		return end;
	return UINT64_MAX;
}

static bool SameBufferRange(const ResourceRecord &a, const ResourceRecord &b)
{
	return a.gpuVirtualAddress == b.gpuVirtualAddress &&
		a.size == b.size &&
		a.gpuVirtualAddressRealEnd == b.gpuVirtualAddressRealEnd &&
		a.gpuVirtualAddressOobEnd == b.gpuVirtualAddressOobEnd &&
		a.desc.Dimension == b.desc.Dimension;
}

static bool HasBufferRange(const ResourceRecord &record)
{
	return record.resource &&
		record.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
		record.gpuVirtualAddress != 0 &&
		record.size != 0;
}

static UINT64 RangeEnd(const ResourceRecord &record)
{
	if (record.gpuVirtualAddressRealEnd)
		return record.gpuVirtualAddressRealEnd;
	return record.gpuVirtualAddress + record.size;
}

static size_t PurgeRangeLocked(UINT64 begin, UINT64 end)
{
	if (!begin || end <= begin)
		return 0;

	size_t removed = 0;
	// gBufferResolveCache is keyed by entry begin address.
	// Entries overlapping [begin, end) must satisfy: key < end AND entry.end > begin.
	// Find the entry with the largest key that is <= begin, then iterate forward
	// until key >= end (entries starting at or past 'end' cannot overlap).
	std::map<UINT64, BufferResolveCacheEntry>::iterator it =
		gBufferResolveCache.lower_bound(begin);
	if (it != gBufferResolveCache.begin())
		--it;
	while (it != gBufferResolveCache.end() && it->first < end) {
		if (DX12BufferResolveCacheUtils::RangesOverlap(
				it->second.begin, it->second.end, begin, end)) {
			it = gBufferResolveCache.erase(it);
			removed++;
		} else {
			++it;
		}
	}
	return removed;
}

static void ResetInvalidatedRangeSlotLocked(UINT64 epoch)
{
	const size_t slot = static_cast<size_t>(
		epoch % static_cast<UINT64>(kDX12BufferResolveInvalidationHistoryCapacity));
	DX12BufferResolveInvalidatedRange &record = gBufferResolveInvalidatedRanges[slot];
	record.epoch.store(0, std::memory_order_release);
	std::atomic_thread_fence(std::memory_order_release);
	record.begin.store(0, std::memory_order_relaxed);
	record.end.store(0, std::memory_order_relaxed);
	record.secondBegin.store(0, std::memory_order_relaxed);
	record.secondEnd.store(0, std::memory_order_relaxed);
}

static void AppendInvalidatedRangeLocked(UINT64 epoch, UINT64 begin, UINT64 end)
{
	if (!epoch || !begin || end <= begin)
		return;
	const size_t slot = static_cast<size_t>(
		epoch % static_cast<UINT64>(kDX12BufferResolveInvalidationHistoryCapacity));
	DX12BufferResolveInvalidatedRange &record = gBufferResolveInvalidatedRanges[slot];
	const UINT64 curBegin = record.begin.load(std::memory_order_relaxed);
	const UINT64 curEnd = record.end.load(std::memory_order_relaxed);
	if (!curBegin) {
		record.begin.store(begin, std::memory_order_relaxed);
		record.end.store(end, std::memory_order_relaxed);
		return;
	}
	if (curBegin == begin && curEnd == end)
		return;
	const UINT64 curSecondBegin = record.secondBegin.load(std::memory_order_relaxed);
	if (!curSecondBegin) {
		record.secondBegin.store(begin, std::memory_order_relaxed);
		record.secondEnd.store(end, std::memory_order_relaxed);
		return;
	}
	// There are currently at most two appends per epoch (old range + new
	// range). If another producer is added later, merge conservatively rather
	// than silently dropping an invalidation.
	const UINT64 curSecondEnd = record.secondEnd.load(std::memory_order_relaxed);
	record.begin.store((std::min)(curBegin, begin), std::memory_order_relaxed);
	record.end.store((std::max)(curEnd, end), std::memory_order_relaxed);
	record.secondBegin.store((std::min)(curSecondBegin, begin), std::memory_order_relaxed);
	record.secondEnd.store((std::max)(curSecondEnd, end), std::memory_order_relaxed);
}

static UINT64 PrepareNextInvalidationEpochLocked()
{
	UINT64 nextEpoch = gBufferResolveInvalidationEpoch + 1;
	if (!nextEpoch)
		nextEpoch = 1;
	ResetInvalidatedRangeSlotLocked(nextEpoch);
	return nextEpoch;
}

static UINT64 PublishInvalidationEpochLocked(UINT64 nextEpoch, bool bumpDestroyEpoch = true)
{
	const size_t slot = static_cast<size_t>(
		nextEpoch % static_cast<UINT64>(kDX12BufferResolveInvalidationHistoryCapacity));
	gBufferResolveInvalidatedRanges[slot].epoch.store(nextEpoch, std::memory_order_release);
	gBufferResolveInvalidationEpoch = nextEpoch;
	if (bumpDestroyEpoch) {
		gBufferResolveDestroyEpochAtomic.fetch_add(1, std::memory_order_release);
	}
	gBufferResolveInvalidationEpochAtomic.store(
		gBufferResolveInvalidationEpoch, std::memory_order_release);
	gBufferResolveGeneration.fetch_add(1, std::memory_order_relaxed);
	return gBufferResolveInvalidationEpoch;
}

static bool RangeInvalidatedSinceLocked(UINT64 begin, UINT64 end, UINT64 sinceEpoch)
{
	if (!begin)
		return true;
	end = DX12BufferResolveCacheUtils::NormalizeRangeEnd(begin, end);
	const UINT64 currentEpoch = gBufferResolveInvalidationEpoch;
	if (sinceEpoch == currentEpoch)
		return false;
	if (sinceEpoch > currentEpoch)
		return true;
	if (currentEpoch - sinceEpoch >=
		static_cast<UINT64>(kDX12BufferResolveInvalidationHistoryCapacity)) {
		return true;
	}

	for (UINT64 epoch = sinceEpoch + 1; epoch <= currentEpoch; ++epoch) {
		const size_t slot = static_cast<size_t>(
			epoch % static_cast<UINT64>(kDX12BufferResolveInvalidationHistoryCapacity));
		const DX12BufferResolveInvalidatedRange &range = gBufferResolveInvalidatedRanges[slot];
		if (range.epoch.load(std::memory_order_relaxed) != epoch) {
			return true;
		}
		const UINT64 rBegin = range.begin.load(std::memory_order_relaxed);
		const UINT64 rEnd = range.end.load(std::memory_order_relaxed);
		const UINT64 rSecondBegin = range.secondBegin.load(std::memory_order_relaxed);
		const UINT64 rSecondEnd = range.secondEnd.load(std::memory_order_relaxed);
		if (DX12BufferResolveCacheUtils::RangesOverlap(
				begin, end, rBegin, rEnd) ||
			(rSecondBegin && DX12BufferResolveCacheUtils::RangesOverlap(
				begin, end, rSecondBegin, rSecondEnd)))
			return true;
	}
	return false;
}

static bool IsRangeInvalidatedSinceLockFree(
	UINT64 begin, UINT64 end, UINT64 sinceEpoch, UINT64 currentEpoch)
{
	if (!begin)
		return true;
	if (sinceEpoch == currentEpoch)
		return false;
	if (sinceEpoch > currentEpoch)
		return true;
	constexpr UINT64 kMaxLockFreeDelta = 128;
	const UINT64 delta = currentEpoch - sinceEpoch;
	if (delta > kMaxLockFreeDelta ||
		delta >= static_cast<UINT64>(kDX12BufferResolveInvalidationHistoryCapacity)) {
		return true;
	}
	end = DX12BufferResolveCacheUtils::NormalizeRangeEnd(begin, end);
	for (UINT64 epoch = sinceEpoch + 1; epoch <= currentEpoch; ++epoch) {
		const size_t slot = static_cast<size_t>(
			epoch % static_cast<UINT64>(kDX12BufferResolveInvalidationHistoryCapacity));
		const DX12BufferResolveInvalidatedRange &range = gBufferResolveInvalidatedRanges[slot];
		if (range.epoch.load(std::memory_order_acquire) != epoch)
			return true;
		const UINT64 rBegin = range.begin.load(std::memory_order_relaxed);
		const UINT64 rEnd = range.end.load(std::memory_order_relaxed);
		const UINT64 rSecondBegin = range.secondBegin.load(std::memory_order_relaxed);
		const UINT64 rSecondEnd = range.secondEnd.load(std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_acquire);
		if (range.epoch.load(std::memory_order_acquire) != epoch)
			return true;
		if ((rBegin && DX12BufferResolveCacheUtils::RangesOverlap(
				begin, end, rBegin, rEnd)) ||
			(rSecondBegin && DX12BufferResolveCacheUtils::RangesOverlap(
				begin, end, rSecondBegin, rSecondEnd)))
			return true;
	}
	return false;
}

static UINT64 BumpInvalidationEpochLocked(bool bumpDestroyEpoch = true)
{
	const UINT64 nextEpoch = DX12BufferResolveCacheUtils::PrepareNextInvalidationEpochLocked();
	return DX12BufferResolveCacheUtils::PublishInvalidationEpochLocked(nextEpoch, bumpDestroyEpoch);
}

static DX12BufferResolveCacheInvalidationStats InvalidateResourceRangeChangeLocked(
	const ResourceRecord *oldRecord,
	const ResourceRecord *newRecord)
{
	DX12BufferResolveCacheInvalidationStats stats;
	const bool oldHasRange = oldRecord && DX12BufferResolveCacheUtils::HasBufferRange(*oldRecord);
	const bool newHasRange = newRecord && DX12BufferResolveCacheUtils::HasBufferRange(*newRecord);
	if (oldHasRange && newHasRange &&
		DX12BufferResolveCacheUtils::SameBufferRange(*oldRecord, *newRecord)) {
		return stats;
	}

	stats.rangeChanged = oldHasRange || newHasRange;
	if (!stats.rangeChanged) {
		return stats;
	}

	if (oldHasRange)
		stats.removedEntries += DX12BufferResolveCacheUtils::PurgeRangeLocked(
			oldRecord->gpuVirtualAddress,
			DX12BufferResolveCacheUtils::RangeEnd(*oldRecord));
	if (newHasRange)
		stats.removedEntries += DX12BufferResolveCacheUtils::PurgeRangeLocked(
			newRecord->gpuVirtualAddress,
			DX12BufferResolveCacheUtils::RangeEnd(*newRecord));
	// A newly published range can invalidate an unresolved IA-hash memo even
	// when the shared resolve map had no entry to purge. Always publish the range
	// transition to the journal BEFORE publishing the new epoch atomic so
	// lock-free negative cache readers can skip unrelated buffer creations.
	// Only destruction or range replacement of an existing live buffer can
	// invalidate positive GPU-VA cache entries; pure creation only needs to
	// invalidate negative entries (via gBufferResolveInvalidationEpochAtomic).
	const UINT64 invalidationEpoch =
		DX12BufferResolveCacheUtils::PrepareNextInvalidationEpochLocked();
	if (oldHasRange)
		DX12BufferResolveCacheUtils::AppendInvalidatedRangeLocked(
			invalidationEpoch,
			oldRecord->gpuVirtualAddress,
			DX12BufferResolveCacheUtils::RangeEnd(*oldRecord));
	if (newHasRange)
		DX12BufferResolveCacheUtils::AppendInvalidatedRangeLocked(
			invalidationEpoch,
			newRecord->gpuVirtualAddress,
			DX12BufferResolveCacheUtils::RangeEnd(*newRecord));
	const bool bumpDestroyEpoch = oldHasRange || stats.removedEntries > 0 ||
		gAliasedBufferAddressCount.load(std::memory_order_relaxed) != 0;
	DX12BufferResolveCacheUtils::PublishInvalidationEpochLocked(invalidationEpoch, bumpDestroyEpoch);
	return stats;
}

static void InvalidateAllLocked(const char *reason)
{
	gBufferResolveCache.clear();
	const UINT64 invalidationEpoch =
		DX12BufferResolveCacheUtils::PrepareNextInvalidationEpochLocked();
	DX12BufferResolveCacheUtils::AppendInvalidatedRangeLocked(invalidationEpoch, 1, UINT64_MAX);
	DX12BufferResolveCacheUtils::PublishInvalidationEpochLocked(invalidationEpoch, true);
}
};

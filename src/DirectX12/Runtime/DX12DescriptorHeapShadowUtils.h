// Heap-slot shadow storage for runtime descriptors (replaces the CPU-handle hash map).
// Split from DX12Runtime.h; keep declarations in the layer that owns them.
#pragma once

#include "../DX12Tracking.h"
#include "Core/CommandState/DX12StoreCbv.h"
#include "../Config/DX12Config.h"
#include "DX12SubmitWakeTrace.h"
#include "MigotoCommandVmUtils.hpp"

// ---------------------------------------------------------------------------
// DX12DescriptorHeapShadowUtils
// ---------------------------------------------------------------------------
// Replaces the gRuntimeDescriptorByCpuHandle hash map with direct heap-slot
// array access. A shared structure lock keeps heap indexes stable while
// a lock owned by each heap record serializes descriptor slot operations.
//
// Key insight: gDescriptorHeaps[].slots[] is already a flat array indexed by
// descriptor heap offset.  The runtime hash map was an unnecessary duplicate
// layer that serialised all descriptor copy traffic through a single lock.
//
// This utility class operates synchronously (no async queues).  All methods
// are static; all data members are public (per project convention).


// Asymmetric RCU guard for lock-free raw DescriptorHeapRecord* lookups.
// Hot-path readers execute a single relaxed thread-local depth increment/decrement
// (zero atomic RMWs, zero shared_ptr control-block traffic). Cold-path heap
// retirement calls FlushProcessWriteBuffers() after bumping
// gDescriptorHeapRetireGeneration and waits for in-flight readers before
// releasing the retired DescriptorHeapRecord and its mirror immediately.
class DX12DescriptorHeapRcu
{
public:
	struct alignas(64) ReaderSlot
	{
		std::atomic<uint32_t> depth{0};
		DWORD tid = 0;
	};

	struct Registry
	{
		SRWLOCK lock = SRWLOCK_INIT;
		std::vector<std::shared_ptr<ReaderSlot>> readers;
	};

	static Registry &GetRegistry()
	{
		static Registry *instance = new Registry();
		return *instance;
	}

	struct ThreadRegistration
	{
		std::shared_ptr<ReaderSlot> slot;
		ReaderSlot *rawSlot = nullptr;
		std::vector<std::shared_ptr<DescriptorHeapRecord>> deferred;

		ThreadRegistration()
		{
			slot = std::make_shared<ReaderSlot>();
			slot->tid = GetCurrentThreadId();
			rawSlot = slot.get();
			auto &reg = GetRegistry();
			AcquireSRWLockExclusive(&reg.lock);
			reg.readers.push_back(slot);
			ReleaseSRWLockExclusive(&reg.lock);
		}

		~ThreadRegistration()
		{
			deferred.clear();
			auto &reg = GetRegistry();
			AcquireSRWLockExclusive(&reg.lock);
			std::erase(reg.readers, slot);
			ReleaseSRWLockExclusive(&reg.lock);
		}
	};

	static ThreadRegistration &CurrentThread()
	{
		static thread_local ThreadRegistration reg;
		return reg;
	}

	struct ReadGuard
	{
		ThreadRegistration &reg;
		uint32_t prevDepth;

		ReadGuard()
			: reg(CurrentThread()),
			  prevDepth(reg.rawSlot->depth.load(std::memory_order_relaxed))
		{
			reg.rawSlot->depth.store(prevDepth + 1, std::memory_order_relaxed);
			std::atomic_signal_fence(std::memory_order_seq_cst);
		}

		~ReadGuard()
		{
			std::atomic_signal_fence(std::memory_order_seq_cst);
			reg.rawSlot->depth.store(prevDepth, std::memory_order_relaxed);
			if (prevDepth == 0 && !reg.deferred.empty())
				reg.deferred.clear();
		}

		ReadGuard(const ReadGuard &) = delete;
		ReadGuard &operator=(const ReadGuard &) = delete;
	};

	static void SynchronizeAndRetire(std::shared_ptr<DescriptorHeapRecord> &&retired)
	{
		if (!retired)
			return;
		auto &self = CurrentThread();
		if (self.rawSlot->depth.load(std::memory_order_relaxed) != 0) {
			self.deferred.push_back(std::move(retired));
			return;
		}
		// Guarantee all cores see the incremented gDescriptorHeapRetireGeneration
		// and drain any prior reader depth writes before sampling reader slots.
		FlushProcessWriteBuffers();
		auto &reg = GetRegistry();
		const DWORD selfTid = self.rawSlot->tid;
		for (UINT spins = 0; ; ++spins) {
			bool busy = false;
			AcquireSRWLockShared(&reg.lock);
			for (const auto &reader : reg.readers) {
				if (reader && reader->tid != selfTid &&
					reader->depth.load(std::memory_order_acquire) != 0) {
					busy = true;
					break;
				}
			}
			ReleaseSRWLockShared(&reg.lock);
			if (!busy)
				break;
			if (spins < 64)
				YieldProcessor();
			else
				SwitchToThread();
		}
		retired.reset();
	}
};

class DX12DescriptorHeapShadowUtils
{
public:
	struct ResolvedHeapSlot
	{
		std::shared_ptr<DescriptorHeapRecord> heap;
		size_t heapIndex = 0;
		UINT slot = 0;
	};

	struct ResolvedHeapSlotRaw
	{
		DescriptorHeapRecord *heap = nullptr;
		size_t heapIndex = 0;
		UINT slot = 0;
	};

	struct FastHeapPodEntry
	{
		SIZE_T cpuStart = 0;
		UINT64 rangeBytes = 0;
		DescriptorHeapRecord *heap = nullptr;
		size_t heapIndex = 0;
		UINT increment = 0;
		UINT strideShift = 0;
		D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
		bool powerOfTwoStride = false;
	};

	struct FastHeapPodTlsCache
	{
		static constexpr size_t BigMruCount = 16;
		static constexpr size_t BucketCount = 256;
		static constexpr size_t BucketMask = BucketCount - 1;
		uint64_t retireGeneration = 0;
		UINT bigMruUsed = 0;
		// 1-slot last-hit fast check for sequential CBV/descriptor ring traffic.
		FastHeapPodEntry lastHit{};
		// 16 MRU slots hold all shader-visible and large (>256-slot) CPU staging
		// heaps without thrashing into gDescriptorLock.
		FastHeapPodEntry bigMru[BigMruCount]{};
		std::array<FastHeapPodEntry, BucketCount> buckets{};

		void SyncRetireGeneration()
		{
			const uint64_t current = gDescriptorHeapRetireGeneration.load(std::memory_order_acquire);
			if (retireGeneration == current)
				return;
			retireGeneration = current;
			lastHit = {};
			bigMruUsed = 0;
			for (size_t i = 0; i < BigMruCount; ++i)
				bigMru[i] = {};
			buckets.fill({});
		}

		static bool MatchEntry(const FastHeapPodEntry &e, SIZE_T cpuHandle,
			D3D12_DESCRIPTOR_HEAP_TYPE requiredType, ResolvedHeapSlotRaw *out)
		{
			if (!e.heap || cpuHandle < e.cpuStart)
				return false;
			const SIZE_T offset = cpuHandle - e.cpuStart;
			if (static_cast<UINT64>(offset) >= e.rangeBytes)
				return false;
			if (requiredType != D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES && e.type != requiredType)
				return false;
			out->heap = e.heap;
			out->heapIndex = e.heapIndex;
			out->slot = static_cast<UINT>(e.powerOfTwoStride ? (offset >> e.strideShift) : (offset / e.increment));
			return true;
		}

		bool Lookup(SIZE_T cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE requiredType, ResolvedHeapSlotRaw *out)
		{
			if (MatchEntry(lastHit, cpuHandle, requiredType, out))
				return true;
			for (UINT i = 0; i < bigMruUsed; ++i) {
				if (MatchEntry(bigMru[i], cpuHandle, requiredType, out)) {
					const FastHeapPodEntry hit = bigMru[i];
					if (i > 0) {
						for (UINT j = i; j > 0; --j)
							bigMru[j] = bigMru[j - 1];
						bigMru[0] = hit;
					}
					lastHit = hit;
					return true;
				}
			}
			const FastHeapPodEntry &bucket = buckets[(cpuHandle >> 13) & BucketMask];
			if (MatchEntry(bucket, cpuHandle, requiredType, out)) {
				lastHit = bucket;
				return true;
			}
			return false;
		}

		void Insert(SIZE_T cpuHandle, const ResolvedHeapSlot &owned)
		{
			if (!owned.heap)
				return;
			DescriptorHeapRecord *raw = owned.heap.get();
			FastHeapPodEntry entry{};
			entry.cpuStart = raw->cpuStart;
			entry.rangeBytes = static_cast<UINT64>(raw->increment) * static_cast<UINT64>(raw->desc.NumDescriptors);
			entry.heap = raw;
			entry.heapIndex = owned.heapIndex;
			entry.increment = raw->increment;
			entry.powerOfTwoStride = std::has_single_bit(raw->increment);
			entry.strideShift = std::countr_zero(raw->increment);
			entry.type = raw->desc.Type;
			lastHit = entry;
			if (raw->gpuStart != 0 || raw->desc.NumDescriptors > 256) {
				UINT existing = bigMruUsed;
				for (UINT i = 0; i < bigMruUsed; ++i) {
					if (bigMru[i].heap == raw) {
						existing = i;
						break;
					}
				}
				if (existing < bigMruUsed) {
					for (UINT j = existing; j > 0; --j)
						bigMru[j] = bigMru[j - 1];
					bigMru[0] = entry;
				} else {
					const UINT limit = bigMruUsed < BigMruCount ? bigMruUsed++ : static_cast<UINT>(BigMruCount - 1);
					for (UINT j = limit; j > 0; --j)
						bigMru[j] = bigMru[j - 1];
					bigMru[0] = entry;
				}
			} else {
				buckets[(cpuHandle >> 13) & BucketMask] = entry;
			}
		}
	};

	struct HeapResolveCacheEntry
	{
		std::weak_ptr<DescriptorHeapRecord> heap;
		size_t heapIndex = 0;
		SIZE_T cpuStart = 0;
		UINT increment = 0;
		UINT numDescriptors = 0;
		D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
	};

	struct HeapResolveTlsCache
	{
		// Descriptor creation/copy worker threads can rotate across considerably
		// more than eight CPU heaps. Keep the active heap working set thread-local
		// so handle resolution does not fall back to gDescriptorLock/map lookup.
		static constexpr size_t EntryCount = 32;
		std::array<HeapResolveCacheEntry, EntryCount> entries;
	};


	// CopyDescriptors API calls routinely carry dozens of single-slot ranges
	// into the same destination heap. Publishing each changed slot with
	// PublishValue also pays a fetch_add on the shared heap-wide invalidation
	// token, which is a contended RMW once several worker threads copy into
	// the same ring heap. Consumers only require that token to change once
	// per completed API call - the guarantee the multi-range path already
	// provides via CommitPublishedRange - so queue the touched heaps here and
	// let the caller commit each of them once after the range walk.
	struct HeapVersionCommitSetRaw
	{
		static constexpr size_t Capacity = 16;
		std::array<DescriptorHeapRecord *, Capacity> heaps{};
		size_t count = 0;

		void Add(DescriptorHeapRecord *heap)
		{
			if (!heap)
				return;
			for (size_t index = 0; index < count; ++index)
				if (heaps[index] == heap)
					return;
			if (count < Capacity) {
				heaps[count++] = heap;
				return;
			}
			DX12DescriptorHeapStateUtils::CommitPublishedRange(heap);
		}

		void CommitAll()
		{
			for (size_t index = 0; index < count; ++index)
				DX12DescriptorHeapStateUtils::CommitPublishedRange(heaps[index]);
			count = 0;
		}
	};

	struct HeapVersionCommitSet
	{
		static constexpr size_t Capacity = 16;
		std::array<std::shared_ptr<DescriptorHeapRecord>, Capacity> heaps;
		size_t count = 0;

		void Add(const std::shared_ptr<DescriptorHeapRecord> &heap)
		{
			if (!heap)
				return;
			for (size_t index = 0; index < count; ++index)
				if (heaps[index] == heap)
					return;
			if (count < Capacity) {
				heaps[count++] = heap;
				return;
			}
			// Overflow keeps correct (unbatched) semantics.
			DX12DescriptorHeapStateUtils::CommitPublishedRange(heap.get());
		}

		void CommitAll()
		{
			for (size_t index = 0; index < count; ++index) {
				DX12DescriptorHeapStateUtils::CommitPublishedRange(heaps[index].get());
				heaps[index].reset();
			}
			count = 0;
		}
	};

	// Descriptor handle increments are device constants per heap type
	// (ID3D12Device::GetDescriptorHandleIncrementSize). Cache them per type so
	// descriptor-copy bookkeeping never pays a COM call (multi-range copy path)
	// or a global-lock heap scan (fallback path) just to step CPU handles.
	// The registry is process-global (single-device assumption), so a global
	// per-type cache is consistent with gDescriptorHeaps.
	inline static std::atomic<UINT> sIncrementByType[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES] = {};
	inline static std::atomic<bool> sIncrementResolved[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES] = {};

	static UINT CachedIncrementForType(D3D12_DESCRIPTOR_HEAP_TYPE type)
	{
		if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES)
			return 0;
		if (sIncrementResolved[type].load(std::memory_order_acquire))
			return sIncrementByType[type].load(std::memory_order_relaxed);
		return 0;
	}

	static void CacheIncrementForType(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT increment)
	{
		if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES || !increment)
			return;
		if (sIncrementResolved[type].load(std::memory_order_acquire))
			return;
		sIncrementByType[type].store(increment, std::memory_order_relaxed);
		sIncrementResolved[type].store(true, std::memory_order_release);
	}

	// Global set-associative CPU-handle -> heap cache. The per-thread scan
	// cache holds only the last 32 heaps, but the target workload rotates
	// through ~100 descriptor heaps per frame; every TLS miss pays the global
	// lock plus an ordered-map lookup. The multiplicative hash scatters heap
	// bases across 4096 sets (consecutive handles of one heap map to
	// consecutive sets, so a heap never thrashes its own ways). Each way is
	// fully range-validated, so an aliased way degrades to a miss and can
	// never misattribute a handle to the wrong heap (heap CPU ranges are
	// disjoint). Each set protects the complete entry snapshot: aligned scalar
	// loads on x64 do not make a multi-field replacement atomic. A contended
	// try-lock is just a cache miss/skipped insertion, never a blocking wait;
	// retired heaps are still rejected through stateLocks->IsActive().
	static constexpr UINT HeapCacheSetCount = 4096;
	static constexpr UINT HeapCacheWayCount = 4;
	struct HeapCacheEntry
	{
		SIZE_T cpuStart = 0;
		UINT increment = 0;
		UINT numDescriptors = 0;
		D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
		size_t heapIndex = 0;
		std::weak_ptr<DescriptorHeapRecord> heap;
	};
	struct HeapCacheSet
	{
		SRWLOCK lock = SRWLOCK_INIT;
		HeapCacheEntry ways[HeapCacheWayCount];
		UINT insertCounter = 0;
	};
	inline static HeapCacheSet heapCache[HeapCacheSetCount] = {};

	static UINT HeapCacheSetIndex(SIZE_T cpuHandle)
	{
		// Knuth multiplicative hash of the handle's 16-byte-granular bits;
		// the top 12 bits select the set.
		const UINT64 mixed =
			(static_cast<UINT64>(cpuHandle) >> 4) * 0x9E3779B97F4A7C15ull;
		return static_cast<UINT>((mixed >> 52) & (HeapCacheSetCount - 1));
	}

	static bool HeapCacheLookup(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		ResolvedHeapSlot *out)
	{
		if (!out)
			return false;
		HeapCacheSet &set = heapCache[HeapCacheSetIndex(cpuHandle)];
		if (!TryAcquireSRWLockShared(&set.lock))
			return false;
		for (UINT way = 0; way < HeapCacheWayCount; ++way) {
			const HeapCacheEntry &entry = set.ways[way];
			if (entry.cpuStart == 0 || entry.increment == 0 ||
				(requiredType != D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES &&
					entry.type != requiredType) ||
				cpuHandle < entry.cpuStart)
				continue;
			const UINT64 rangeBytes = static_cast<UINT64>(entry.increment) *
				static_cast<UINT64>(entry.numDescriptors);
			if (static_cast<UINT64>(cpuHandle - entry.cpuStart) >= rangeBytes)
				continue;
			auto heap = entry.heap.lock();
			if (!heap || !heap->stateLocks || !heap->stateLocks->IsActive())
				continue;
			out->heap = std::move(heap);
			out->heapIndex = entry.heapIndex;
			out->slot = static_cast<UINT>(
				(cpuHandle - entry.cpuStart) / entry.increment);
			ReleaseSRWLockShared(&set.lock);
			return true;
		}
		ReleaseSRWLockShared(&set.lock);
		return false;
	}

	static void HeapCacheStore(
		SIZE_T cpuHandle,
		const ResolvedHeapSlot &resolved)
	{
		if (!resolved.heap)
			return;
		HeapCacheSet &set = heapCache[HeapCacheSetIndex(cpuHandle)];
		if (!TryAcquireSRWLockExclusive(&set.lock))
			return;
		HeapCacheEntry &entry =
			set.ways[set.insertCounter++ & (HeapCacheWayCount - 1)];
		entry.cpuStart = resolved.heap->cpuStart;
		entry.increment = resolved.heap->increment;
		entry.numDescriptors = resolved.heap->desc.NumDescriptors;
		entry.type = resolved.heap->desc.Type;
		entry.heapIndex = resolved.heapIndex;
		entry.heap = resolved.heap;
		ReleaseSRWLockExclusive(&set.lock);
	}

	static SRWLOCK *HeapLock(DescriptorHeapRecord *heap, UINT slot)
	{
		return heap && heap->stateLocks ?
			heap->stateLocks->LockForSlot(slot) : nullptr;
	}

	// Call while holding gDescriptorLock. Its reader lock keeps the owning
	// registry slot stable until the caller releases the descriptor shard.
	static SRWLOCK *HeapLock(size_t heapIndex, UINT slot)
	{
		if (heapIndex >= gDescriptorHeaps.size())
			return nullptr;
		return HeapLock(gDescriptorHeaps[heapIndex].get(), slot);
	}


	static void LockShared(size_t heapIndex, UINT slot)
	{
		SRWLOCK *lock = HeapLock(heapIndex, slot);
		if (lock)
			DX12_LOCK_ACQUIRE_SHARED(lock, "Lock.Desc.HeapShared");
	}

	static void UnlockShared(size_t heapIndex, UINT slot)
	{
		SRWLOCK *lock = HeapLock(heapIndex, slot);
		if (lock)
			ReleaseSRWLockShared(lock);
	}

	// ---- Handle -> slot resolution ----

	static bool ResolveHeapSlot(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		size_t *outHeapIndex,
		UINT *outSlot)
	{
		if (!cpuHandle || !outHeapIndex || !outSlot) {
			return false;
		}

		std::map<SIZE_T, size_t>::const_iterator heapByStart =
			gDescriptorHeapByCpuStart.upper_bound(cpuHandle);
		if (heapByStart == gDescriptorHeapByCpuStart.begin()) {
			return false;
		}
		--heapByStart;

		const size_t heapIndex = heapByStart->second;
		if (heapIndex >= gDescriptorHeaps.size() || !gDescriptorHeaps[heapIndex]) {
			return false;
		}

		const DescriptorHeapRecord &heap = *gDescriptorHeaps[heapIndex];
		if (heap.cpuStart == 0 || heap.increment == 0) {
			return false;
		}

		if (cpuHandle < heap.cpuStart) {
			return false;
		}

		const SIZE_T offset = cpuHandle - heap.cpuStart;
		const UINT slot = static_cast<UINT>(offset / heap.increment);
		if (slot >= heap.desc.NumDescriptors) {
			return false;
		}

		if (requiredType != D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES &&
			heap.desc.Type != requiredType) {
			return false;
		}

		*outHeapIndex = heapIndex;
		*outSlot = slot;
		return true;
	}

	static bool ResolveHeapSlotFast(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		ResolvedHeapSlot *out)
	{
		if (!cpuHandle || !out)
			return false;
		// Sequential-handle prediction: descriptor rings are usually written
		// with monotonically increasing handles, so the very next handle
		// resolves to the very next slot of the same heap. This skips the
		// 32-entry TLS scan for the dominant CBV/copy ring pattern. The memo
		// is refreshed on every successful resolve below and validated against
		// the same invariants the cache scan uses (activity, type, range).
		const SequentialResolveMemo &memo = sSequentialResolve;
		if (memo.handle != 0 && cpuHandle == memo.handle + memo.increment &&
		    memo.slot + 1 < memo.numDescriptors &&
		    (requiredType == D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES || memo.type == requiredType)) {
			auto heap = memo.heap.lock();
			if (heap && heap->stateLocks && heap->stateLocks->IsActive()) {
				out->heap = std::move(heap);
				out->heapIndex = memo.heapIndex;
				out->slot = memo.slot + 1;
				sSequentialResolve.handle = cpuHandle;
				sSequentialResolve.slot = out->slot;
				return true;
			}
		}
		static thread_local HeapResolveTlsCache cache;
		for (size_t index = 0; index < cache.entries.size(); ++index) {
			HeapResolveCacheEntry &entry = cache.entries[index];
			// Reject non-candidates using plain TLS data first. IsActive() is an
			// acquire atomic and was previously paid for every entry in the
			// 32-element cache, twice per descriptor copy.
			if (entry.cpuStart == 0 || entry.increment == 0 ||
				cpuHandle < entry.cpuStart ||
				(requiredType != D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES &&
					entry.type != requiredType))
				continue;
			const SIZE_T offset = cpuHandle - entry.cpuStart;
			const UINT64 rangeBytes = static_cast<UINT64>(entry.increment) *
				static_cast<UINT64>(entry.numDescriptors);
			if (static_cast<UINT64>(offset) >= rangeBytes)
				continue;
			auto heap = entry.heap.lock();
			if (!heap || !heap->stateLocks || !heap->stateLocks->IsActive())
				continue;
			const UINT64 slot = offset / entry.increment;
			out->heap = std::move(heap);
			out->heapIndex = entry.heapIndex;
			out->slot = static_cast<UINT>(slot);
			// Descriptor traffic normally alternates between one staging heap and
			// one shader-visible heap. Promote the hit so that pattern resolves in
			// one or two probes instead of scanning all cached heaps under /Od.
			// Entry 0/1 normally form the stable destination/source heap pair.
			// Swapping an index-1 hit made alternating CopyDescriptors traffic
			// exchange both cache records twice for every copied slot.
			if (index > 1)
				std::swap(cache.entries[0], cache.entries[index]);
			RememberSequentialResolve(cpuHandle, *out);
			return true;
		}

		// Second level: global set-associative cache shared by all threads.
		// Also insert into the TLS cache with an O(1) round-robin victim so
		// the scan cache keeps learning new heaps; a full shift-insert here
		// would cost a 32-entry memmove on every second-level hit.
		if (HeapCacheLookup(cpuHandle, requiredType, out)) {
			DX12_PROF_COUNT("Lock.Desc.HeapCacheHit");
			static thread_local UINT tlsVictim = 0;
			HeapResolveCacheEntry &victim = cache.entries[
				tlsVictim++ & (HeapResolveTlsCache::EntryCount - 1)];
			victim.heap = out->heap;
			victim.heapIndex = out->heapIndex;
			victim.cpuStart = out->heap->cpuStart;
			victim.increment = out->heap->increment;
			victim.numDescriptors = out->heap->desc.NumDescriptors;
			victim.type = out->heap->desc.Type;
			RememberSequentialResolve(cpuHandle, *out);
			return true;
		}

		DX12_PROF_COUNT("Desc.ResolveMiss");
		DX12_LOCK_ACQUIRE_SHARED(&gDescriptorLock, "Lock.Desc.GlobalShared");
		size_t heapIndex = 0;
		UINT slot = 0;
		if (!ResolveHeapSlot(cpuHandle, requiredType, &heapIndex, &slot)) {
			DX12_PROF_COUNT("Desc.ResolveFailure");
			ReleaseSRWLockShared(&gDescriptorLock);
			return false;
		}
		const auto &heap = gDescriptorHeaps[heapIndex];
		static_assert(HeapResolveTlsCache::EntryCount >= 2,
			"heap resolve cache needs one MRU and at least one victim");
		for (size_t index = HeapResolveTlsCache::EntryCount - 1;
				index > 0; --index)
			cache.entries[index] = cache.entries[index - 1];
		HeapResolveCacheEntry &entry = cache.entries[0];
		entry.heap = heap;
		entry.heapIndex = heapIndex;
		entry.cpuStart = heap->cpuStart;
		entry.increment = heap->increment;
		entry.numDescriptors = heap->desc.NumDescriptors;
		entry.type = heap->desc.Type;
		out->heap = heap;
		out->heapIndex = heapIndex;
		out->slot = slot;
		HeapCacheStore(cpuHandle, *out);
		ReleaseSRWLockShared(&gDescriptorLock);
		RememberSequentialResolve(cpuHandle, *out);
		return true;
	}

	// Caller MUST hold an active DX12DescriptorHeapRcu::ReadGuard for the
	// lifetime of `out->heap`.
	static bool ResolveHeapSlotFastRaw(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		ResolvedHeapSlotRaw *out)
	{
		if (!cpuHandle || !out)
			return false;
		static thread_local FastHeapPodTlsCache podCache;
		podCache.SyncRetireGeneration();
		if (podCache.Lookup(cpuHandle, requiredType, out))
			return true;
		ResolvedHeapSlot owned;
		if (!ResolveHeapSlotFast(cpuHandle, requiredType, &owned) || !owned.heap)
			return false;
		// Re-sync retire generation and verify heap is still active before
		// caching its raw pointer, preventing stale insertion across retire.
		podCache.SyncRetireGeneration();
		if (!owned.heap->stateLocks || !owned.heap->stateLocks->IsActive())
			return false;
		podCache.Insert(cpuHandle, owned);
		out->heap = owned.heap.get();
		out->heapIndex = owned.heapIndex;
		out->slot = owned.slot;
		return true;
	}

private:
	// Refresh the sequential-handle prediction memo from a fully validated
	// resolve. The memo does not keep retired stores alive; a successful
	// lookup takes ownership for the duration of the descriptor operation.
	struct SequentialResolveMemo
	{
		SIZE_T handle = 0;
		UINT slot = 0;
		UINT increment = 0;
		UINT numDescriptors = 0;
		D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
		size_t heapIndex = 0;
		std::weak_ptr<DescriptorHeapRecord> heap;
	};
	inline static thread_local SequentialResolveMemo sSequentialResolve;

	static void RememberSequentialResolve(
		SIZE_T cpuHandle, const ResolvedHeapSlot &resolved)
	{
		if (!resolved.heap)
			return;
		SequentialResolveMemo &memo = sSequentialResolve;
		memo.handle = cpuHandle;
		memo.slot = resolved.slot;
		memo.increment = resolved.heap->increment;
		memo.numDescriptors = resolved.heap->desc.NumDescriptors;
		memo.type = resolved.heap->desc.Type;
		memo.heapIndex = resolved.heapIndex;
		memo.heap = resolved.heap;
	}

public:

	static bool ResolveAndLockHeapSlot(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		bool exclusive,
		ResolvedHeapSlot *out)
	{
		if (!out)
			return false;
		for (UINT attempt = 0; attempt < 2; ++attempt) {
			ResolvedHeapSlot resolved;
			if (!ResolveHeapSlotFast(cpuHandle, requiredType, &resolved))
				return false;
			SRWLOCK *lock = HeapLock(resolved.heap.get(), resolved.slot);
			if (!lock)
				return false;
			if (exclusive)
				DX12_LOCK_ACQUIRE_EXCLUSIVE(lock, "Lock.Desc.HeapExclusive");
			else
				DX12_LOCK_ACQUIRE_SHARED(lock, "Lock.Desc.HeapShared");
			if (resolved.heap->stateLocks->IsActive()) {
				*out = resolved;
				return true;
			}
			if (exclusive)
				ReleaseSRWLockExclusive(lock);
			else
				ReleaseSRWLockShared(lock);
		}
		return false;
	}

	// Lock a slot which has already been resolved by the caller.  Creation hot
	// paths first consult the lock-free published identity and used to resolve
	// the same CPU handle a second time on every actual change.  Retiring a heap
	// is still handled safely by validating IsActive() after acquiring its shard.
	static bool LockResolvedHeapSlotExclusive(
		const ResolvedHeapSlot &resolved,
		ResolvedHeapSlot *out)
	{
		if (!out || !resolved.heap || !resolved.heap->stateLocks)
			return false;
		SRWLOCK *lock = HeapLock(resolved.heap.get(), resolved.slot);
		if (!lock)
			return false;
		DX12_LOCK_ACQUIRE_EXCLUSIVE(lock, "Lock.Desc.HeapExclusive");
		if (!resolved.heap->stateLocks->IsActive()) {
			ReleaseSRWLockExclusive(lock);
			return false;
		}
		*out = resolved;
		return true;
	}

	static void UnlockHeapSlot(const ResolvedHeapSlot &resolved, bool exclusive)
	{
		SRWLOCK *lock = HeapLock(resolved.heap.get(), resolved.slot);
		if (!lock)
			return;
		if (exclusive)
			ReleaseSRWLockExclusive(lock);
		else
			ReleaseSRWLockShared(lock);
	}

	// ---- Unified Descriptor State recording ----
	// Known heaps own their current values. The global CPU ledger is only a
	// compatibility Adapter for handles that cannot be assigned to a heap.
	// preResolved lets a caller that already resolved this handle - and already
	// ran the unchanged probe with this record's value id - hand both down.
	// RecordCreatedConstantBufferViewIfChanged does exactly that, and without
	// this the hottest creation path (the game re-creates CBVs into ring slots
	// thousands of times per frame) resolved the same handle and probed the same
	// published value twice per call.
	static bool RecordCreatedDescriptorIfChanged(
		DescriptorRecord &&record,
		const ResolvedHeapSlot *preResolved = nullptr,
		bool preResolvedKnownHeap = false)
	{
		if (!record.cpuHandle || record.valueId == 0) {
			ReleaseDescriptorRecordResources(&record);
			return false;
		}

		const SIZE_T cpuHandle = record.cpuHandle;
		ResolvedHeapSlot resolved;
		bool resolvedKnownHeap = false;
		if (preResolved) {
			resolved = *preResolved;
			resolvedKnownHeap = preResolvedKnownHeap;
		} else {
			resolvedKnownHeap = ResolveHeapSlotFast(
				cpuHandle,
				D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES,
				&resolved);
			if (DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorReuse) &&
				resolvedKnownHeap && resolved.heap && resolved.heap->stateLocks &&
				resolved.heap->stateLocks->PublishedSlotValueEquals(
					resolved.slot,
					record.valueId)) {
				ReleaseDescriptorRecordResources(&record);
				return false;
			}
		}
		// Chunked lock-free write: normal Mod mode keeps heaps unmaterialized,
		// so this path writes only the chunked store. This fast path is only enabled
		// outside Dump/Hunt tracking, where whole-heap materialization can
		// never run concurrently with chunked accesses. Chunk presence is
		// handled by StoreCurrentRecordIfChanged itself: a missing chunk
		// yields LockRequired and falls through to the locked allocation path.
		if (resolvedKnownHeap && resolved.heap &&
				!resolved.heap->IsMaterialized() &&
				resolved.heap->stateLocks &&
				resolved.heap->stateLocks->IsActive() &&
				!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess()) {
			DescriptorHeapRecord &heap = *resolved.heap;
			const DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult result =
				DX12DescriptorSlotArrayUtils::StoreCurrentRecordIfChanged(
					&heap, resolved.slot, record, cpuHandle, true);
			if (result ==
					DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Stored) {
				// A hunt/dump activation can materialize this heap while this
				// write is in flight (the mode gate above was still clean).
				// Redo under the shard lock so the materialized dense adapter
				// - now authoritative - holds the record, and publish
				// unconditionally; otherwise publish lock-free.
				if (!heap.IsMaterialized()) {
					DX12DescriptorHeapStateUtils::PublishValue(
						&heap, resolved.slot, record.valueId);
					ReleaseDescriptorRecordResources(&record);
					return true;
				}
				ResolvedHeapSlot locked;
				bool lockedKnownHeap =
					LockResolvedHeapSlotExclusive(resolved, &locked);
				if (!lockedKnownHeap)
					lockedKnownHeap = ResolveAndLockHeapSlot(
						cpuHandle,
						D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES,
						true,
						&locked);
				if (lockedKnownHeap) {
					DX12DescriptorSlotArrayUtils::StoreCurrentRecordIfChanged(
						locked.heap.get(), locked.slot, record, cpuHandle);
					DX12DescriptorHeapStateUtils::BumpVersion(
						locked.heap.get(), locked.slot);
					UnlockHeapSlot(locked, true);
					ReleaseDescriptorRecordResources(&record);
				} else {
					// Heap retired mid-write: keep the value reachable through
					// the CPU ledger, matching the slow-path fallback.
					WriteToCpuLedger(std::move(record));
				}
				return true;
			}
			if (result ==
					DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Unchanged) {
				ReleaseDescriptorRecordResources(&record);
				return false;
			}
			// LockRequired: fall through to the locked path. Races a chunk
			// first-touch only; chunks never disappear while the heap is
			// active.
		}
		ResolvedHeapSlot locked;
		bool lockedKnownHeap = resolvedKnownHeap &&
			LockResolvedHeapSlotExclusive(resolved, &locked);
		if (!lockedKnownHeap)
			lockedKnownHeap = ResolveAndLockHeapSlot(
				cpuHandle,
				D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES,
				true,
				&locked);
		if (!lockedKnownHeap) {
			WriteToCpuLedger(std::move(record));
			return true;
		}
		resolved = locked;

		DescriptorHeapRecord &heap = *resolved.heap;
		if (!heap.IsMaterialized())
			heap.chunkedSlots.EnsureChunkForSlot(resolved.slot);
		const bool changed =
			DX12DescriptorSlotArrayUtils::StoreCurrentRecordIfChanged(
				&heap, resolved.slot, record, cpuHandle) ==
				DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Stored;
		if (changed)
			DX12DescriptorHeapStateUtils::BumpVersion(&heap, resolved.slot);
		UnlockHeapSlot(resolved, true);

		ReleaseDescriptorRecordResources(&record);
		return changed;
	}

	// Keep CBV recording on the common descriptor path so slot updates,
	// deduplication, and heap-version invalidation have one implementation.
	template<bool Detail = false>
	static bool RecordCreatedConstantBufferViewIfChanged(
		const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
		D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor,
		const ResolvedHeapSlot &resolved,
		DX12SubmitWakeTrace::Ticket sample = {})
	{
		using namespace DX12SubmitWakeTrace;
		if (!desc || !destDescriptor.ptr)
			return false;

		const UINT64 identity = DX12StoreCbv::enabled.load(std::memory_order_relaxed) ?
			DX12StoreCbv::UploadIdentity(desc->BufferLocation, desc->SizeInBytes) : 0;
		UINT64 valueId;
		{
			DescriptorPart<Detail> part(sample, CpuStage::CbvHash);
			valueId = DX12DescriptorValueHashUtils::HashConstantBufferView(*desc, identity);
		}
		// Unchanged early-out without materializing the 264-byte record: the
		// game re-creates identical CBVs into ring slots thousands of times
		// per frame, and the published-value probe only needs the hash. The
		// caller shares the heap resolution with the physical mirror write.
		const bool resolvedKnownHeap = resolved.heap != nullptr;
		if (DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorReuse)) {
			DescriptorPart<Detail> part(sample, CpuStage::CbvVersionProbe);
			if (resolvedKnownHeap && resolved.heap->stateLocks &&
					resolved.heap->stateLocks->PublishedSlotValueEquals(resolved.slot, valueId))
				return false;
		}

		DescriptorPart<Detail> part(sample, CpuStage::CbvStore);
		DescriptorRecord record;
		SetDescriptorKind(&record, DescriptorKind::CBV_ID);
		record.valueId = valueId;
		record.cpuHandle = destDescriptor.ptr;
		record.cbv = *desc;
		record.viewResourceGeneration = identity;
		record.hasDesc = true;
		record.gpuVirtualAddress = desc->BufferLocation;
		record.viewSize = desc->SizeInBytes;
		return RecordCreatedDescriptorIfChanged(std::move(record), &resolved, resolvedKnownHeap);
	}

	static bool WriteDescriptorToSlot(
		SIZE_T cpuHandle,
		DescriptorRecord &&record)
	{
		ResolvedHeapSlot resolved;
		if (!ResolveHeapSlotFast(cpuHandle,
				D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, &resolved)) {
			return false;
		}
		DescriptorHeapRecord &heap = *resolved.heap;
		// Chunked lock-free write (normal Mod mode); see
		// RecordCreatedDescriptorIfChanged for the gating rationale. A missing
		// chunk yields LockRequired and falls through to the locked path.
		if (!heap.IsMaterialized() && heap.stateLocks &&
				heap.stateLocks->IsActive() &&
				!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess()) {
			const DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult result =
				DX12DescriptorSlotArrayUtils::StoreCurrentRecordIfChanged(
					&heap, resolved.slot, record, cpuHandle, true);
			if (result ==
					DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Stored &&
					!heap.IsMaterialized()) {
				DX12DescriptorHeapStateUtils::PublishValue(
					&heap, resolved.slot, record.valueId);
				ReleaseDescriptorRecordResources(&record);
				return true;
			}
			// Stored but a hunt/dump materialization landed mid-write, or the
			// slot was unchanged: fall through to the locked path, which
			// ensures the authoritative store receives the record and
			// publishes it.
		}

		if (!ResolveAndLockHeapSlot(cpuHandle,
				D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, true, &resolved)) {
			return false;
		}
		DescriptorHeapRecord &lockedHeap = *resolved.heap;
		if (!lockedHeap.IsMaterialized())
			lockedHeap.chunkedSlots.EnsureChunkForSlot(resolved.slot);

		const bool changed =
			DX12DescriptorSlotArrayUtils::StoreCurrentRecordIfChanged(
				&lockedHeap, resolved.slot, record, cpuHandle) ==
				DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Stored;
		if (changed)
			DX12DescriptorHeapStateUtils::BumpVersion(&lockedHeap, resolved.slot);
		else if (lockedHeap.IsMaterialized())
			// Raced a materialization after a lock-free chunk write: the dense
			// adapter already holds the record from the lock-free pass, but the
			// identity must be republished so readers see the new value.
			DX12DescriptorHeapStateUtils::BumpVersion(&lockedHeap, resolved.slot);

		UnlockHeapSlot(resolved, true);
		ReleaseDescriptorRecordResources(&record);
		return true;
	}

	static bool ReadDescriptorFromSlot(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		DescriptorRecord *outRecord)
	{
		if (!outRecord) {
			return false;
		}

		ResolvedHeapSlot resolved;
		if (!ResolveHeapSlotFast(cpuHandle, requiredType, &resolved))
			return false;
		DescriptorHeapRecord &heap = *resolved.heap;
		// Read the per-slot identity around the chunked descriptor copy.
		// Materialized records and capture-time lookups use the shard lock below.
		if (!heap.IsMaterialized() && heap.stateLocks &&
				!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess() &&
				heap.chunkedSlots.ChunkExists(resolved.slot)) {
			for (UINT attempt = 0; attempt < 4; ++attempt) {
				DescriptorHeapRecord::StateLocks::SlotIdentity before;
				if (!heap.stateLocks->ObserveSlotIdentity(
						resolved.slot, &before))
					break;
				DescriptorRecord record;
				const bool found =
					DX12DescriptorSlotArrayUtils::CopyCurrentRecord(
						heap, resolved.slot, &record, true);
				DescriptorHeapRecord::StateLocks::SlotIdentity after;
				if (heap.stateLocks->ObserveSlotIdentity(
						resolved.slot, &after) &&
						before.version == after.version) {
					if (found)
						*outRecord = std::move(record);
					return found;
				}
			}
			return false;
		}

		// Sparse heap or in-flight materialization: locked read path.
		if (!ResolveAndLockHeapSlot(
				cpuHandle, requiredType, false, &resolved))
			return false;
		const bool found =
			DX12DescriptorSlotArrayUtils::CopyCurrentRecord(
				*resolved.heap.get(), resolved.slot, outRecord);
		UnlockHeapSlot(resolved, false);
		return found;
	}

	// Lock-free RCU-guarded slot read with live-bit early out and no
	// shared_ptr refcount churn on the common chunked Mod-mode path.
	static bool ReadDescriptorFromSlotRaw(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		DescriptorRecord *outRecord)
	{
		if (!outRecord)
			return false;
		{
			DX12DescriptorHeapRcu::ReadGuard rcuGuard;
			ResolvedHeapSlotRaw resolved;
			if (!ResolveHeapSlotFastRaw(cpuHandle, requiredType, &resolved) || !resolved.heap)
				return false;
			DescriptorHeapRecord &heap = *resolved.heap;
			if (!heap.IsMaterialized() && heap.stateLocks && heap.stateLocks->IsActive() &&
					!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess()) {
				if (!DX12DescriptorSlotArrayUtils::HasAnyLiveSlotsFast(&heap))
					return false;
				if (heap.liveSlotBits && !heap.HasLiveSlotBit(resolved.slot))
					return false;
				if (!heap.chunkedSlots.ChunkExists(resolved.slot))
					return false;
				for (UINT attempt = 0; attempt < 4; ++attempt) {
					DescriptorHeapRecord::StateLocks::SlotIdentity before;
					if (!heap.stateLocks->ObserveSlotIdentity(resolved.slot, &before))
						break;
					DescriptorRecord record;
					const bool found = DX12DescriptorSlotArrayUtils::CopyCurrentRecord(
						heap, resolved.slot, &record, true);
					DescriptorHeapRecord::StateLocks::SlotIdentity after;
					if (heap.stateLocks->ObserveSlotIdentity(resolved.slot, &after) &&
							before.version == after.version) {
						if (found)
							*outRecord = std::move(record);
						return found;
					}
				}
				return false;
			}
		}
		return ReadDescriptorFromSlot(cpuHandle, requiredType, outRecord);
	}

	static bool CopyReadableDescriptors(const ResolvedHeapSlot &source, UINT count,
		D3D12_CPU_DESCRIPTOR_HANDLE dest)
	{
		auto *heap = source.heap.get();
		if (!heap || !heap->readable || !DX12StageGates::CompleteMirror())
			return false;
		return heap->readable->CopyTo(source.slot, count, dest,
			[heap](UINT index, D3D12_CONSTANT_BUFFER_VIEW_DESC *desc) {
				DescriptorRecord record;
				if (!heap->stateLocks || !heap->stateLocks->IsActive() ||
					!ReadDescriptorFromSlot(heap->cpuStart + SIZE_T(index) * heap->increment,
						D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &record) ||
					record.kindId != DescriptorKind::CBV_ID || !record.hasDesc ||
					!DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(record.cbv))
					return false;
				*desc = record.cbv;
				return true;
			});
	}

	// Variant for batched callers that already hold gDescriptorLock shared.
	static bool ReadDescriptorFromSlotLocked(
		SIZE_T cpuHandle,
		D3D12_DESCRIPTOR_HEAP_TYPE requiredType,
		DescriptorRecord *outRecord)
	{
		if (!outRecord)
			return false;
		size_t heapIndex = 0;
		UINT slot = 0;
		if (!ResolveHeapSlot(cpuHandle, requiredType, &heapIndex, &slot))
			return false;
		DescriptorHeapRecord &heap = *gDescriptorHeaps[heapIndex];
		// Chunked lock-free read (normal Mod mode); the caller already holds
		// gDescriptorLock shared, but the seqlock read itself needs no lock.
		if (!heap.IsMaterialized() && heap.stateLocks &&
				!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess() &&
				heap.chunkedSlots.ChunkExists(slot)) {
			for (UINT attempt = 0; attempt < 4; ++attempt) {
				DescriptorHeapRecord::StateLocks::SlotIdentity before;
				if (!heap.stateLocks->ObserveSlotIdentity(slot, &before))
					break;
				DescriptorRecord record;
				const bool found =
					DX12DescriptorSlotArrayUtils::CopyCurrentRecord(
						heap, slot, &record, true);
				DescriptorHeapRecord::StateLocks::SlotIdentity after;
				if (heap.stateLocks->ObserveSlotIdentity(slot, &after) &&
						before.version == after.version) {
					if (found)
						*outRecord = std::move(record);
					return found;
				}
			}
			return false;
		}
		LockShared(heapIndex, slot);
		const bool found =
			DX12DescriptorSlotArrayUtils::CopyCurrentRecord(
				heap, slot, outRecord);
		UnlockShared(heapIndex, slot);
		return found;
	}

	// ---- Copy range (heap-slot fast path + CPU ledger fallback) ----
	// ---- Find latest descriptor (2-tier lookup) ----

	static bool FindLatestDescriptor(
		SIZE_T cpuHandle,
		DescriptorRecord *outRecord)
	{
		if (!cpuHandle || !outRecord) {
			return false;
		}

		// Tier 1: try heap slot (per-heap shared lock)
		DescriptorRecord temp;
		if (ReadDescriptorFromSlot(cpuHandle,
				D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, &temp)) {
			*outRecord = CloneDescriptorRecord(temp);
			return true;
		}

		// Tier 2: try CPU ledger (global shared lock)
		DX12_LOCK_ACQUIRE_SHARED(&gDescriptorLock, "Lock.Desc.GlobalShared");
		std::unordered_map<SIZE_T, DescriptorRecord>::const_iterator found =
			gDescriptorByCpuHandle.find(cpuHandle);
		if (found != gDescriptorByCpuHandle.end()) {
			*outRecord = CloneDescriptorRecord(found->second);
			ReleaseSRWLockShared(&gDescriptorLock);
			return true;
		}
		ReleaseSRWLockShared(&gDescriptorLock);
		return false;
	}

	static bool EraseDescriptor(SIZE_T cpuHandle)
	{
		if (!cpuHandle)
			return false;
		ResolvedHeapSlot resolved;
		if (ResolveHeapSlotFast(cpuHandle,
				D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, &resolved)) {
			DescriptorHeapRecord &heap = *resolved.heap;
			DescriptorHeapRecord::StateLocks::SlotIdentity identity;
			if (heap.stateLocks && heap.stateLocks->ObserveSlotIdentity(resolved.slot, &identity) &&
					!identity.valueId)
				return false;
			const bool chunkedErase = !heap.IsMaterialized() && heap.stateLocks &&
				heap.stateLocks->IsActive() &&
				!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess() &&
				heap.chunkedSlots.ChunkExists(resolved.slot);
			if (chunkedErase) {
				const bool erased =
					DX12DescriptorSlotArrayUtils::EraseCurrentRecord(
						&heap, resolved.slot, true);
				// A hunt/dump materialization can land mid-erase; redo under
				// the shard lock so the dense adapter (now authoritative)
				// reflects the erase and republishes the identity.
				if (heap.IsMaterialized()) {
					ResolvedHeapSlot locked;
					if (LockResolvedHeapSlotExclusive(resolved, &locked)) {
						DX12DescriptorSlotArrayUtils::EraseCurrentRecord(
							locked.heap.get(), locked.slot);
						DX12DescriptorHeapStateUtils::BumpVersion(
							locked.heap.get(), locked.slot);
						UnlockHeapSlot(locked, true);
					}
				} else if (erased) {
					DX12DescriptorHeapStateUtils::PublishValue(&heap, resolved.slot, 0);
				}
				return erased;
			}
		}
		if (ResolveAndLockHeapSlot(cpuHandle,
				D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, true, &resolved)) {
			const bool erased = DX12DescriptorSlotArrayUtils::EraseCurrentRecord(
				resolved.heap.get(), resolved.slot);
			if (erased) {
				DX12DescriptorHeapStateUtils::BumpVersion(
					resolved.heap.get(), resolved.slot);
			}
			UnlockHeapSlot(resolved, true);
			return erased;
		}

		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gDescriptorLock, "Lock.Desc.GlobalExclusive");
		auto found = gDescriptorByCpuHandle.find(cpuHandle);
		if (found == gDescriptorByCpuHandle.end()) {
			ReleaseSRWLockExclusive(&gDescriptorLock);
			return false;
		}
		ReleaseDescriptorRecordResources(&found->second);
		gDescriptorByCpuHandle.erase(found);
		BumpDescriptorQuerySerial();
		ReleaseSRWLockExclusive(&gDescriptorLock);
		return true;
	}

	// ---- Serial number bump ----
	static void BumpDescriptorQuerySerial()
	{
		UINT64 current = gDescriptorQuerySerial.load(std::memory_order_relaxed);
		for (;;) {
			UINT64 next = (current == UINT64_MAX) ? 1 : current + 1;
			if (gDescriptorQuerySerial.compare_exchange_weak(
					current, next,
					std::memory_order_release,
					std::memory_order_relaxed)) {
				return;
			}
		}
	}

	// ---- CPU ledger fallback ----
	static void WriteToCpuLedger(DescriptorRecord &&record)
	{
		if (!record.cpuHandle) {
			ReleaseDescriptorRecordResources(&record);
			return;
		}

		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gDescriptorLock, "Lock.Desc.GlobalExclusive");
		std::unordered_map<SIZE_T, DescriptorRecord>::iterator found =
			gDescriptorByCpuHandle.find(record.cpuHandle);
		if (found != gDescriptorByCpuHandle.end()) {
			ReleaseDescriptorRecordResources(&found->second);
		}
		gDescriptorByCpuHandle[record.cpuHandle] = std::move(record);
		BumpDescriptorQuerySerial();
		ReleaseSRWLockExclusive(&gDescriptorLock);
	}
};



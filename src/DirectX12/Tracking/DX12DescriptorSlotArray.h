// Descriptor slot array storage and copy helpers.
// Split from DX12Tracking.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12DescriptorRecords.h"
#include "DX12FrameAnalysisTracking.h"
#include <bit>
#include <mutex>
#include <shared_mutex>

std::unique_lock<std::shared_mutex> DX12CaptureDescriptorSlotChange(DescriptorHeapRecord &heap, UINT slot,
	const DescriptorRecord *previous, const DescriptorRecord *record);

class DX12DescriptorHistoryWrite
{
public:
	DX12DescriptorHistoryWrite(DescriptorHeapRecord &heap, UINT slot,
		const DescriptorRecord *previous, const DescriptorRecord *record)
	{
		if (!DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory())
			return;
		lock = DX12CaptureDescriptorSlotChange(heap, slot, previous, record);
		if (lock.owns_lock() && previous)
			previousReplacement = previous->staticReplacement;
	}

private:
	// The overwritten view can release wrapped resources. Drop this reference
	// after the history lock is released.
	std::shared_ptr<const DX12TextureView> previousReplacement;
	std::unique_lock<std::shared_mutex> lock;
};

struct DescriptorSlotLocation
{
	size_t heapIndex = 0;
	UINT slot = 0;
};

class DX12DescriptorSlotArrayUtils
{
public:
static bool HasAnyLiveSlotsFast(const DescriptorHeapRecord *heap)
{
	if (!heap)
		return false;
	if (heap->liveSlotBits) {
		return std::atomic_ref<LONG>(*const_cast<LONG *>(&heap->hasEverHadLiveSlot))
			.load(std::memory_order_acquire) != 0;
	}
	return std::atomic_ref<LONG64>(*const_cast<LONG64 *>(&heap->liveSlots))
		.load(std::memory_order_relaxed) != 0;
}

static LONG64 ReadLiveSlots(const DescriptorHeapRecord *heap)
{
	if (!heap)
		return 0;
	if (heap->liveSlotBits) {
		if (!HasAnyLiveSlotsFast(heap))
			return 0;
		LONG64 count = 0;
		const UINT total = heap->liveSlotByteCount;
		const auto *bytes = heap->liveSlotBits.get();
		for (UINT i = 0; i < total; ++i)
			count += (bytes[i].load(std::memory_order_relaxed) != 0) ? 1 : 0;
		return count;
	}
	return std::atomic_ref<LONG64>(*const_cast<LONG64 *>(&heap->liveSlots))
		.load(std::memory_order_relaxed);
}

static void SetLiveSlots(DescriptorHeapRecord *heap, LONG64 value)
{
	if (!heap)
		return;
	InterlockedExchange64(&heap->liveSlots, value);
	if (value == 0) {
		if (heap->liveSlotBits) {
			const UINT total = heap->liveSlotByteCount;
			auto *bytes = heap->liveSlotBits.get();
			for (UINT i = 0; i < total; ++i)
				bytes[i].store(0, std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_release);
			std::atomic_ref<LONG>(*const_cast<LONG *>(&heap->hasEverHadLiveSlot))
				.store(0, std::memory_order_release);
		}
	}
}

static void IncrementLiveSlots(DescriptorHeapRecord *heap, UINT slot = UINT_MAX)
{
	if (!heap)
		return;
	if (slot != UINT_MAX && heap->liveSlotBits) {
		if (slot < heap->liveSlotByteCount &&
			heap->liveSlotBits[slot].load(std::memory_order_relaxed) == 0) {
			heap->liveSlotBits[slot].store(1, std::memory_order_release);
		}
		auto flag = std::atomic_ref<LONG>(*const_cast<LONG *>(&heap->hasEverHadLiveSlot));
		if (flag.load(std::memory_order_relaxed) == 0)
			flag.store(1, std::memory_order_release);
		return;
	}
	InterlockedIncrement64(&heap->liveSlots);
}

static void DecrementLiveSlots(DescriptorHeapRecord *heap, UINT slot = UINT_MAX)
{
	if (!heap)
		return;
	if (slot != UINT_MAX && heap->liveSlotBits) {
		if (slot < heap->liveSlotByteCount &&
			heap->liveSlotBits[slot].load(std::memory_order_relaxed) != 0) {
			heap->liveSlotBits[slot].store(0, std::memory_order_release);
		}
		return;
	}
	LONG64 current = ReadLiveSlots(heap);
	while (current > 0) {
		const LONG64 observed = InterlockedCompareExchange64(
			&heap->liveSlots, current - 1, current);
		if (observed == current)
			return;
		current = observed;
	}
}

static __declspec(noinline) void CopyDescriptorKindStringSlow(
	DescriptorRecord *dest, const DescriptorRecord &src)
{
	dest->kind = src.kind;
}

static __forceinline void CopyNativePalettePodForSlot(
	DescriptorRecord *dest, const DescriptorRecord &src, SIZE_T destCpuHandle)
{
	if (src.kindId == DescriptorKind::SRV_ID)
		dest->srv = src.srv;
	else
		dest->uav = src.uav;
	if (dest->kindId != src.kindId)
		CopyDescriptorKindStringSlow(dest, src);
	dest->kindId = src.kindId;
	dest->valueId = src.valueId;
	dest->viewResourceGeneration = src.viewResourceGeneration;
	dest->descriptorHuntHash = src.descriptorHuntHash;
	dest->cpuHandle = destCpuHandle;
	dest->resource = src.resource;
	dest->ownsResource = false;
	dest->counterResource = src.counterResource;
	dest->counterResourceGeneration = src.counterResourceGeneration;
	dest->ownsCounterResource = false;
	dest->hasResourceDesc = false;
	dest->hasResourceHeapType = false;
	dest->gpuVirtualAddress = 0;
	dest->resourceOffset = src.resourceOffset;
	dest->viewSize = src.viewSize;
	dest->hasCurrentState = false;
	dest->stateTrackedByBarrier = false;
	dest->hasDesc = src.hasDesc;
}

static void CopyNativePaletteRecordForSlot(
	DescriptorRecord *dest, const DescriptorRecord &src, SIZE_T destCpuHandle, bool destOccupied = true)
{
	if (!dest)
		return;
	// A static replacement owns the physical view, including when this
	// copy crosses a configuration reload. Keep the full record in that case.
	if (src.staticReplacement || (destOccupied && dest->staticReplacement)) {
		CopyRecordValueForSlot(dest, src, destCpuHandle);
		return;
	}
	if (src.kindId == DescriptorKind::SRV_ID)
		dest->srv = src.srv;
	else if (src.kindId == DescriptorKind::UAV_ID)
		dest->uav = src.uav;
	else {
		CopyRecordValueForSlot(dest, src, destCpuHandle);
		return;
	}
	if (dest->kindId != src.kindId)
		dest->kind = src.kind;
	dest->kindId = src.kindId;
	dest->valueId = src.valueId;
	dest->viewResourceGeneration = src.viewResourceGeneration;
	dest->descriptorHuntHash = src.descriptorHuntHash;
	dest->cpuHandle = destCpuHandle;
	dest->resource = src.resource;
	dest->ownsResource = false;
	dest->counterResource = src.counterResource;
	dest->counterResourceGeneration = src.counterResourceGeneration;
	dest->ownsCounterResource = false;
	dest->hasResourceDesc = false;
	dest->hasResourceHeapType = false;
	dest->gpuVirtualAddress = 0;
	dest->resourceOffset = src.resourceOffset;
	dest->viewSize = src.viewSize;
	dest->hasCurrentState = false;
	dest->stateTrackedByBarrier = false;
	dest->hasDesc = src.hasDesc;
}

static void CopyRecordValueForSlot(DescriptorRecord *dest, const DescriptorRecord &src, SIZE_T destCpuHandle)
{
	if (!dest)
		return;
	// Descriptor copies dominate some DX12 games. DescriptorRecord's generated
	// assignment unconditionally assigns std::string even though a slot almost
	// always keeps the same descriptor kind (especially CBV). Copy the POD-like
	// payload explicitly and only touch the string when its value really changes.
	//
	// Only the union member the record's kind actually names is written. The
	// record is 264 bytes per slot while the descriptor it mirrors is 32, and a
	// CBV needs 16 of the 72 union bytes, so the rest of the union is dead weight
	// on this path. Every reader selects the member by kindId - HashRecord does
	// the same to derive the value id - so bytes left untouched are never read.
	switch (src.kindId)
	{
	case DescriptorKind::CBV_ID: dest->cbv = src.cbv; break;
	case DescriptorKind::SRV_ID: dest->srv = src.srv; break;
	case DescriptorKind::UAV_ID: dest->uav = src.uav; break;
	case DescriptorKind::RTV_ID: dest->rtv = src.rtv; break;
	case DescriptorKind::DSV_ID: dest->dsv = src.dsv; break;
	case DescriptorKind::Sampler_ID: dest->sampler = src.sampler; break;
	default: static_cast<DX12DescriptorViewPayload &>(*dest) = src; break;
	}
	// kindId and kind are only ever written together (SetDescriptorKind), so an
	// equal kind id proves an equal string: deciding on the integer avoids a
	// std::string comparison - and the two string buffers it reads - on every
	// copied descriptor.
	if (dest->kindId != src.kindId)
		dest->kind = src.kind;
	dest->kindId = src.kindId;
	dest->valueId = src.valueId;
	if (dest->staticReplacement != src.staticReplacement)
		dest->staticReplacement = src.staticReplacement;
	dest->viewResourceGeneration = src.viewResourceGeneration;
	dest->descriptorHuntHash = src.descriptorHuntHash;
	dest->cpuHandle = destCpuHandle;
	dest->resource = src.resource;
	// Descriptor heap slots mirror descriptor values. Ownership stays with the
	// CPU descriptor ledger/resource tracker, so slot copies do not multiply
	// COM references.
	dest->ownsResource = false;
	dest->counterResource = src.counterResource;
	dest->counterResourceGeneration = src.counterResourceGeneration;
	dest->ownsCounterResource = false;
	dest->resourceDesc = src.resourceDesc;
	dest->hasResourceDesc = src.hasResourceDesc;
	dest->resourceHeapType = src.resourceHeapType;
	dest->hasResourceHeapType = src.hasResourceHeapType;
	dest->gpuVirtualAddress = src.gpuVirtualAddress;
	dest->resourceOffset = src.resourceOffset;
	dest->viewSize = src.viewSize;
	dest->currentState = src.currentState;
	dest->hasCurrentState = src.hasCurrentState;
	dest->stateTrackedByBarrier = src.stateTrackedByBarrier;
	dest->hasDesc = src.hasDesc;
}

static bool SameRecordValueAtSlot(const DescriptorRecord &dest, const DescriptorRecord &src, SIZE_T destCpuHandle)
{
	return src.valueId != 0 && dest.valueId == src.valueId &&
		dest.cpuHandle == destCpuHandle;
}

// Resolve the current descriptor and occupancy in one slot lookup.
struct CurrentSlotAccess
{
	DescriptorRecord *value = nullptr; // non-null when the storage exists
	// Reuse the occupancy address from this lookup when this same operation
	// changes it. It is not cached across calls or storage transitions.
	uint8_t *occupancy = nullptr;
	bool occupied = false;
};

static CurrentSlotAccess LoadCurrentSlotAccess(DescriptorHeapRecord &heap, UINT slot)
{
	CurrentSlotAccess access;
	if (!heap.slots.empty()) {
		if (slot < heap.slots.size() && slot < heap.occupied.size()) {
			access.value = &heap.slots[slot];
			access.occupancy = &heap.occupied[slot];
			access.occupied = *access.occupancy != 0;
		}
		return access;
	}
	DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *chunk =
		heap.chunkedSlots.ChunkForSlot(slot);
	if (chunk) {
		const uint32_t offset =
			slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
		access.value = &chunk->values[offset];
		access.occupancy = &chunk->occupied[offset];
		access.occupied = *access.occupancy != 0;
	}
	return access;
}

static CurrentSlotAccess LoadCurrentSlotAccess(const DescriptorHeapRecord &heap, UINT slot, bool chunkedOnly)
{
	CurrentSlotAccess access;
	if (!chunkedOnly && !heap.slots.empty()) {
		if (slot < heap.slots.size() && slot < heap.occupied.size()) {
			access.value = const_cast<DescriptorRecord*>(&heap.slots[slot]);
			access.occupancy = const_cast<uint8_t*>(&heap.occupied[slot]);
			access.occupied = *access.occupancy != 0;
		}
		return access;
	}
	const DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *chunk =
		heap.chunkedSlots.ChunkForSlot(slot);
	if (chunk) {
		const uint32_t offset =
			slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
		access.value = const_cast<DescriptorRecord*>(&chunk->values[offset]);
		access.occupancy = const_cast<uint8_t*>(&chunk->occupied[offset]);
		access.occupied = *access.occupancy != 0;
	}
	return access;
}

static bool CopyCurrentRecord(
	const DescriptorHeapRecord &heap, UINT slot, DescriptorRecord *record, bool chunkedOnly = false)
{
	if (!record)
		return false;
	const CurrentSlotAccess access = LoadCurrentSlotAccess(heap, slot, chunkedOnly);
	if (!access.occupied)
		return false;
	CopyRecordValueForSlot(record, *access.value, access.value->cpuHandle);
	return true;
}

// Store outcome: Stored/Unchanged when the storage was present and the record
// was handled; LockRequired when the destination chunk is not allocated yet
// and the caller must allocate it under the owning shard lock, then retry.
enum class StoreCurrentSlotResult
{
	Stored,
	Unchanged,
	LockRequired,
	Invalid
};

static __declspec(noinline) StoreCurrentSlotResult StoreCurrentRecordWithHistorySlow(
	DescriptorHeapRecord *heap,
	UINT slot,
	const CurrentSlotAccess &access,
	const DescriptorRecord &source,
	SIZE_T destCpuHandle)
{
	const DX12DescriptorHistoryWrite history(*heap, slot, access.occupied ? access.value : nullptr, &source);
	if (source.staticReplacement && !heap->hasStaticReplacement.load(std::memory_order_relaxed))
		heap->hasStaticReplacement.store(true, std::memory_order_release);
	CopyRecordValueForSlot(access.value, source, destCpuHandle);
	if (!access.occupied) {
		*access.occupancy = 1;
		IncrementLiveSlots(heap, slot);
	}
	return StoreCurrentSlotResult::Stored;
}

static StoreCurrentSlotResult StoreCurrentRecordIfChanged(
	DescriptorHeapRecord *heap,
	UINT slot,
	const DescriptorRecord &source,
	SIZE_T destCpuHandle,
	bool chunkedOnly = false)
{
	if (!heap || slot >= heap->desc.NumDescriptors)
		return StoreCurrentSlotResult::Invalid;
	// Resolve the slot storage exactly once: the individual accessors would
	// re-load the chunk pointer up to four times per slot (presence, pointer,
	// occupancy, then occupancy again on the write).
	const CurrentSlotAccess access = LoadCurrentSlotAccess(*heap, slot, chunkedOnly);
	if (!access.value)
		return StoreCurrentSlotResult::LockRequired;
	if (access.occupied &&
			SameRecordValueAtSlot(*access.value, source, destCpuHandle))
		return StoreCurrentSlotResult::Unchanged;
	if (DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory())
		return StoreCurrentRecordWithHistorySlow(heap, slot, access, source, destCpuHandle);
	if (source.staticReplacement && !heap->hasStaticReplacement.load(std::memory_order_relaxed))
		heap->hasStaticReplacement.store(true, std::memory_order_release);
	CopyRecordValueForSlot(access.value, source, destCpuHandle);
	if (!access.occupied) {
		*access.occupancy = 1;
		IncrementLiveSlots(heap, slot);
	}
	return StoreCurrentSlotResult::Stored;
}

enum class CopyCurrentSlotResult
{
	SourceMissingDestinationEmpty,
	SourceMissingDestinationErased,
	Changed,
	Unchanged,
	// Destination chunk is not allocated; the caller must take the
	// destination shard lock, allocate the chunk and retry the copy.
	LockRequired
};

static bool CanRecreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC &view)
{
	constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	constexpr UINT maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
	return view.BufferLocation && view.BufferLocation % alignment == 0 &&
		view.SizeInBytes && view.SizeInBytes <= maxBytes && view.SizeInBytes % alignment == 0;
}

static __declspec(noinline) CopyCurrentSlotResult CopyChunkedSlotWithHistorySlow(
	DescriptorHeapRecord *destHeap,
	UINT destSlot,
	const CurrentSlotAccess &dest,
	const DescriptorRecord &srcValue,
	SIZE_T destCpuHandle,
	bool nativePaletteOnly)
{
	const DX12DescriptorHistoryWrite history(*destHeap, destSlot, dest.occupied ? dest.value : nullptr, &srcValue);
	if (srcValue.staticReplacement && !destHeap->hasStaticReplacement.load(std::memory_order_relaxed))
		destHeap->hasStaticReplacement.store(true, std::memory_order_release);
	if (nativePaletteOnly)
		CopyNativePaletteRecordForSlot(dest.value, srcValue, destCpuHandle, dest.occupied);
	else
		CopyRecordValueForSlot(dest.value, srcValue, destCpuHandle);
	if (!dest.occupied) {
		*dest.occupancy = 1;
		IncrementLiveSlots(destHeap, destSlot);
	}
	return CopyCurrentSlotResult::Changed;
}

static __declspec(noinline) void CopyChunkedSlotSlow(
	DescriptorHeapRecord *destHeap,
	DescriptorRecord *destValue,
	const DescriptorRecord &srcValue,
	SIZE_T destCpuHandle,
	bool nativePaletteOnly,
	bool destOccupied)
{
	if (srcValue.staticReplacement && !destHeap->hasStaticReplacement.load(std::memory_order_relaxed))
		destHeap->hasStaticReplacement.store(true, std::memory_order_release);
	if (nativePaletteOnly)
		CopyNativePaletteRecordForSlot(destValue, srcValue, destCpuHandle, destOccupied);
	else
		CopyRecordValueForSlot(destValue, srcValue, destCpuHandle);
}

static CopyCurrentSlotResult CopyChunkedSlotIfChanged(
	DescriptorHeapRecord *destHeap,
	UINT destSlot,
	const DescriptorHeapRecord &srcHeap,
	UINT srcSlot,
	SIZE_T destCpuHandle,
	UINT64 *publishedValueId,
	UINT64 checkedSourceValueId,
	bool reusePublishedVersion,
	bool recordCbvs,
	bool nativePaletteOnly = false,
	const DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *knownSrcChunk = nullptr,
	DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *knownDstChunk = nullptr,
	bool *outDeferLiveSet = nullptr,
	bool *outDeferLiveClear = nullptr)
{
	if (publishedValueId)
		*publishedValueId = 0;
	if (outDeferLiveSet)
		*outDeferLiveSet = false;
	if (outDeferLiveClear)
		*outDeferLiveClear = false;
	if (!destHeap || destSlot >= destHeap->desc.NumDescriptors ||
			srcSlot >= srcHeap.desc.NumDescriptors) {
		return SourceMissingResult(destHeap, destSlot, knownDstChunk, outDeferLiveClear);
	}

	// Chunk-to-chunk direct copy: when both slots already have storage, copy the record
	// straight from the source slot to the destination slot in one pass. The
	// previous flow went through a temporary DescriptorRecord
	// (CopyCurrentRecord -> StoreCurrentRecordIfChanged), which paid the full
	// field copy twice per descriptor. This mirrors RenderDoc's single
	// dst.CopyFrom(src) per descriptor.
	constexpr uint32_t kChunkMask =
		DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1;
	CurrentSlotAccess src;
	if (knownSrcChunk) {
		const uint32_t sOff = srcSlot & kChunkMask;
		src.value = const_cast<DescriptorRecord *>(&knownSrcChunk->values[sOff]);
		src.occupancy = const_cast<uint8_t *>(&knownSrcChunk->occupied[sOff]);
		src.occupied = *src.occupancy != 0;
	} else {
		src = LoadCurrentSlotAccess(srcHeap, srcSlot, true);
	}
	if (!src.occupied || (!recordCbvs && src.value->kindId == DescriptorKind::CBV_ID))
		return SourceMissingResult(destHeap, destSlot, knownDstChunk, outDeferLiveClear);
	if (publishedValueId)
		*publishedValueId = src.value->valueId;

	// Every slot write uses the canonical CPU handle. An equal published value
	// means the destination record already matches without touching its storage.
	if (reusePublishedVersion && src.value->valueId != checkedSourceValueId && destHeap->stateLocks &&
			DX12DescriptorHeapStateUtils::NeedsSlotIdentity(destHeap) &&
			destHeap->stateLocks->PublishedSlotValueEquals(destSlot, src.value->valueId))
		return CopyCurrentSlotResult::Unchanged;

	CurrentSlotAccess dest;
	if (knownDstChunk) {
		const uint32_t dOff = destSlot & kChunkMask;
		dest.value = &knownDstChunk->values[dOff];
		dest.occupancy = &knownDstChunk->occupied[dOff];
		dest.occupied = *dest.occupancy != 0;
	} else {
		dest = LoadCurrentSlotAccess(*destHeap, destSlot, true);
	}
	if (!dest.value)
		return CopyCurrentSlotResult::LockRequired;
	if (dest.occupied &&
			SameRecordValueAtSlot(*dest.value, *src.value, destCpuHandle))
		return CopyCurrentSlotResult::Unchanged;
	if (DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory()) {
		return CopyChunkedSlotWithHistorySlow(
			destHeap, destSlot, dest, *src.value, destCpuHandle, nativePaletteOnly);
	}
	if (nativePaletteOnly &&
			!src.value->staticReplacement &&
			!destHeap->hasStaticReplacement.load(std::memory_order_relaxed) &&
			(src.value->kindId == DescriptorKind::SRV_ID ||
			 src.value->kindId == DescriptorKind::UAV_ID)) {
		CopyNativePalettePodForSlot(dest.value, *src.value, destCpuHandle);
	} else {
		CopyChunkedSlotSlow(
			destHeap, dest.value, *src.value, destCpuHandle, nativePaletteOnly, dest.occupied);
	}
	if (!dest.occupied) {
		*dest.occupancy = 1;
		if (outDeferLiveSet && destHeap->liveSlotBits)
			*outDeferLiveSet = true;
		else
			IncrementLiveSlots(destHeap, destSlot);
	}
	return CopyCurrentSlotResult::Changed;
}

static __declspec(noinline) bool EraseCurrentRecordSlow(
	DescriptorHeapRecord *heap,
	UINT slot,
	const CurrentSlotAccess &access)
{
	const DX12DescriptorHistoryWrite history(*heap, slot, access.value, nullptr);
	access.value->valueId = 0;
	access.value->kindId = 0;
	access.value->resource = nullptr;
	access.value->ownsResource = false;
	access.value->counterResource = nullptr;
	access.value->counterResourceGeneration = 0;
	access.value->ownsCounterResource = false;
	access.value->viewResourceGeneration = 0;
	access.value->descriptorHuntHash = 0;
	access.value->hasDesc = false;
	if (access.value->staticReplacement)
		access.value->staticReplacement.reset();
	*access.occupancy = 0;
	DecrementLiveSlots(heap, slot);
	return true;
}

static bool EraseCurrentRecord(
	DescriptorHeapRecord *heap,
	UINT slot,
	bool chunkedOnly = false,
	DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *knownChunk = nullptr,
	bool *outDeferLiveClear = nullptr)
{
	if (outDeferLiveClear)
		*outDeferLiveClear = false;
	if (!heap)
		return false;
	CurrentSlotAccess access;
	if (chunkedOnly && knownChunk) {
		const uint32_t off =
			slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
		access.value = &knownChunk->values[off];
		access.occupancy = &knownChunk->occupied[off];
		access.occupied = *access.occupancy != 0;
	} else {
		access = LoadCurrentSlotAccess(*heap, slot, chunkedOnly);
	}
	if (!access.occupied)
		return false;
	// Fast-path erase: when full descriptor history is disabled and this heap
	// has never stored a staticReplacement shared_ptr, clearing the 1-byte
	// occupancy flag + live bit is sufficient and avoids 2-3 cold DRAM misses
	// into the 270 MB DescriptorRecord payload array.
	if (!DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory() &&
			!heap->hasStaticReplacement.load(std::memory_order_acquire)) {
		*access.occupancy = 0;
		if (outDeferLiveClear && heap->liveSlotBits)
			*outDeferLiveClear = true;
		else
			DecrementLiveSlots(heap, slot);
		return true;
	}
	return EraseCurrentRecordSlow(heap, slot, access);
}

private:
static CopyCurrentSlotResult SourceMissingResult(
	DescriptorHeapRecord *destHeap,
	UINT destSlot,
	DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *knownDstChunk = nullptr,
	bool *outDeferLiveClear = nullptr)
{
	return EraseCurrentRecord(destHeap, destSlot, true, knownDstChunk, outDeferLiveClear) ?
		CopyCurrentSlotResult::SourceMissingDestinationErased :
		CopyCurrentSlotResult::SourceMissingDestinationEmpty;
}
};

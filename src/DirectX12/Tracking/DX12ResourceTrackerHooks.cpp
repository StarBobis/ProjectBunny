// DX12ResourceTrackerHooks: hook-runtime recording of created/copied resources and descriptors.
// Split from DX12ResourceTracking.cpp; implementation unit for its module.
#include "DX12SubmittedTextureLayouts.h"
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "Runtime/DX12SubmitWakeTrace.h"
#include "Core/DX12DirectDrawConfig.h"
#include <algorithm>
#include <chrono>
#include <bit>
#include <unordered_set>
#include <intrin.h>
#if DX12_TIMING_BUILD
#include <psapi.h>
#endif

using DX12StageGates::Enabled;
using DX12StageGates::Gate;



const D3D12_UNORDERED_ACCESS_VIEW_DESC *DX12ResourceTrackerHookRuntime::PrepareUavDesc(
	ID3D12Resource *resource,
	const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
	D3D12_UNORDERED_ACCESS_VIEW_DESC *storage,
	const char *source)
{
	if (!desc || !storage)
		return desc;
	*storage = *desc;
	return DX12ModAdjustUavDesc(resource, storage, source) ? storage : desc;
}

const D3D12_RESOURCE_DESC *DX12ResourceTrackerHookRuntime::PrepareResourceDesc(
	const D3D12_RESOURCE_DESC *desc,
	D3D12_RESOURCE_DESC *storage,
	const char *source)
{
	if (!desc || !storage)
		return desc;
	*storage = *desc;
	return DX12ModAdjustBufferResourceDesc(storage, source) ? storage : desc;
}

const D3D12_RESOURCE_DESC1 *DX12ResourceTrackerHookRuntime::PrepareResourceDesc1(
	const D3D12_RESOURCE_DESC1 *desc,
	D3D12_RESOURCE_DESC1 *storage,
	const char *source)
{
	if (!desc || !storage)
		return desc;
	*storage = *desc;
	return DX12ModAdjustBufferResourceDesc1(storage, source) ? storage : desc;
}

namespace {
constexpr GUID kResizedVlrBufferPrivateDataGuid =
	{0x6a9d41e3, 0x5c2b, 0x4f7a, {0x91, 0x3e, 0x84, 0x20, 0xd5, 0x7c, 0x19, 0x4b}};
thread_local UINT64 gLastPreparedResizedBufferWidth = 0;
} // namespace

const D3D12_RESOURCE_DESC *DX12ResourceTrackerHookRuntime::PrepareResourceDescForCreation(
	const D3D12_RESOURCE_DESC *desc,
	D3D12_RESOURCE_DESC *storage,
	UINT heapType,
	D3D12_HEAP_FLAGS heapFlags,
	const D3D12_CLEAR_VALUE *inClearValue,
	D3D12_CLEAR_VALUE *outClearValue,
	const D3D12_CLEAR_VALUE **clearValueOut,
	const char *source,
	DX12PreparedResourceCreation *preparedOut,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty)
{
	gLastPreparedResizedBufferWidth = 0;
	if (clearValueOut)
		*clearValueOut = inClearValue;
	if (preparedOut)
		*preparedOut = {};
	if (desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
		desc->Width <= UINT_MAX &&
		DX12DeviceConfig::RecordDepthStencilResolution(static_cast<UINT>(desc->Width), desc->Height)) {
		DX12SetTextureMatchResolution(static_cast<UINT>(desc->Width), desc->Height);
	}
	if (!desc || !storage || !DX12HasCreationResourceOverrides())
		return desc;
	*storage = *desc;
	DX12PreparedResourceCreation prepared{};
	const bool modified = DX12ModAdjustResourceDesc(
		storage, heapType, heapFlags, inClearValue, outClearValue,
		true, source, &prepared, cpuPageProperty);
	if (modified && storage->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && storage->Width > desc->Width)
		gLastPreparedResizedBufferWidth = storage->Width;
	if (preparedOut)
		*preparedOut = prepared;
	if (clearValueOut && prepared.clearValueModified && outClearValue)
		*clearValueOut = outClearValue;
	return modified ? storage : desc;
}

const D3D12_RESOURCE_DESC1 *DX12ResourceTrackerHookRuntime::PrepareResourceDesc1ForCreation(
	const D3D12_RESOURCE_DESC1 *desc,
	D3D12_RESOURCE_DESC1 *storage,
	UINT heapType,
	D3D12_HEAP_FLAGS heapFlags,
	const D3D12_CLEAR_VALUE *inClearValue,
	D3D12_CLEAR_VALUE *outClearValue,
	const D3D12_CLEAR_VALUE **clearValueOut,
	const char *source,
	DX12PreparedResourceCreation *preparedOut,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty)
{
	gLastPreparedResizedBufferWidth = 0;
	if (clearValueOut)
		*clearValueOut = inClearValue;
	if (preparedOut)
		*preparedOut = {};
	if (desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
		desc->Width <= UINT_MAX &&
		DX12DeviceConfig::RecordDepthStencilResolution(static_cast<UINT>(desc->Width), desc->Height)) {
		DX12SetTextureMatchResolution(static_cast<UINT>(desc->Width), desc->Height);
	}
	if (!desc || !storage || !DX12HasCreationResourceOverrides())
		return desc;
	*storage = *desc;
	DX12PreparedResourceCreation prepared{};
	const bool modified = DX12ModAdjustResourceDesc1(
		storage, heapType, heapFlags, inClearValue, outClearValue,
		true, source, &prepared, cpuPageProperty);
	if (modified && storage->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && storage->Width > desc->Width)
		gLastPreparedResizedBufferWidth = storage->Width;
	if (preparedOut)
		*preparedOut = prepared;
	if (clearValueOut && prepared.clearValueModified && outClearValue)
		*clearValueOut = outClearValue;
	return modified ? storage : desc;
}

bool DX12ResourceTrackerHookRuntime::ShouldRecordCreatedResource(const D3D12_RESOURCE_DESC *desc)
{
	// Buffers must always stay tracked for IA/buffer replacement, GPU-VA lookup,
	// and upload/readback content capture. Textures only need global resource
	// records when an active feature consumes texture identity through the
	// descriptor/runtime tracking path.
	if (DX12ResourceTrackingPolicyUtils::NeedsFullResourceMetadata())
		return true;
	if (!desc)
		return true;
	if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		return true;
	if (IsTextureResourceDimension(desc->Dimension))
		return DX12ResourceTrackingPolicyUtils::NeedsTextureResourceTracking();
	return false;
}

void DX12ResourceTrackerHookRuntime::RecordCreatedDescriptorHeap(
	HRESULT hr, ID3D12Device *device, const D3D12_DESCRIPTOR_HEAP_DESC *desc, void **heap)
{
	// Keep the heap identity resident so an F10 transition can start observing
	// writes on existing heaps. Slot data and native mirrors are allocated on demand.
	if (FAILED(hr)) {
#if DX12_TIMING_BUILD
		if (Enabled(Gate::DescriptorHeap) && hr == E_OUTOFMEMORY && desc) {
			MEMORYSTATUSEX memory{};
			memory.dwLength = sizeof(memory);
			PROCESS_MEMORY_COUNTERS_EX process{};
			process.cb = sizeof(process);
			const bool haveMemory = GlobalMemoryStatusEx(&memory);
			const bool haveProcess = K32GetProcessMemoryInfo(GetCurrentProcess(),
				reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&process), sizeof(process));
			UINT64 shadowHeaps = 0;
			UINT64 shadowSlots = 0;
			const bool haveShadows = TryAcquireSRWLockShared(&gDescriptorLock);
			if (haveShadows) {
				for (const auto &record : gDescriptorHeaps) {
					if (record && record->readable) {
						const auto footprint = record->readable->GetFootprint();
						shadowHeaps += footprint.heaps;
						shadowSlots += footprint.slots;
					}
				}
				ReleaseSRWLockShared(&gDescriptorLock);
			}
			DX12_LOG_FLUSH("DX12DescriptorHeapCreateFailed",
				"hr=0x%08lx,type=%u,numDescriptors=%u,flags=0x%x,nodeMask=0x%x,"
				"systemMemoryKnown=%u,availablePhysicalBytes=%llu,availableCommitBytes=%llu,"
				"processMemoryKnown=%u,privateBytes=%llu,workingSetBytes=%llu,"
				"shadowFootprintKnown=%u,shadowHeaps=%llu,shadowSlots=%llu",
				static_cast<unsigned long>(hr), static_cast<UINT>(desc->Type), desc->NumDescriptors,
				static_cast<UINT>(desc->Flags), desc->NodeMask,
				haveMemory ? 1u : 0u,
				static_cast<unsigned long long>(haveMemory ? memory.ullAvailPhys : 0),
				static_cast<unsigned long long>(haveMemory ? memory.ullAvailPageFile : 0),
				haveProcess ? 1u : 0u,
				static_cast<unsigned long long>(haveProcess ? process.PrivateUsage : 0),
				static_cast<unsigned long long>(haveProcess ? process.WorkingSetSize : 0),
				haveShadows ? 1u : 0u,
				static_cast<unsigned long long>(shadowHeaps),
				static_cast<unsigned long long>(shadowSlots));
		}
#endif
		return;
	}
	if (!device || !desc || !heap || !*heap)
		return;
	ID3D12DescriptorHeap *descriptorHeap = nullptr;
	if (FAILED(static_cast<IUnknown*>(*heap)->QueryInterface(IID_PPV_ARGS(&descriptorHeap))))
		return;

	const HRESULT trackerResult = DX12ObjectLifetimeTrackerUtils::InstallDescriptorHeapReleaseTracker(descriptorHeap);
	if (FAILED(trackerResult)) {
		DX12_LOG("DX12DescriptorHeapTracking", "event=release_tracker_failed,heap=%p,hr=0x%08lx",
			descriptorHeap, static_cast<unsigned long>(trackerResult));
		descriptorHeap->Release();
		return;
	}

	auto published = std::make_shared<DescriptorHeapRecord>();
	DescriptorHeapRecord &record = *published;
	record.heap = descriptorHeap;
	record.desc = *desc;
	record.cpuStart = descriptorHeap->GetCPUDescriptorHandleForHeapStart().ptr;
	record.gpuStart = (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
		? descriptorHeap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
	record.increment = device->GetDescriptorHandleIncrementSize(desc->Type);
	DX12DescriptorHeapShadowUtils::CacheIncrementForType(
		desc->Type, record.increment);
	if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && desc->NumDescriptors)
		record.EnsureLiveBlockCounts();
	if (record.gpuStart &&
		desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && desc->NumDescriptors)
		record.readable = std::make_unique<DX12CpuDescriptorPages>(
			device, record.increment, desc->NumDescriptors, desc->NodeMask);
	InitializeDescriptorHeapRecord(&record);
	descriptorHeap->Release();

	AcquireSRWLockExclusive(&gDescriptorLock);
	auto found = gDescriptorHeapByPtr.find(record.heap);
	const bool replacedSamePointer = found != gDescriptorHeapByPtr.end();
	std::shared_ptr<DescriptorHeapRecord> retired;
	if (replacedSamePointer)
		retired = InvalidateDescriptorHeapLocked(record.heap);
	// TIMING-build scene-switch marker: heap creation/destruction bounds a
	// scene change in the log, and a same-pointer recreate is the ABA hazard
	// every (heap ptr, heapVersion)-keyed cache is exposed to.
	DX12_LOG("DX12SceneSwitchTrace",
		"stage=heap_create,heap=%p,cpuStart=%llu,type=%u,numDescriptors=%u,"
		"flags=0x%x,replacedSamePtr=%d",
		record.heap,
		static_cast<unsigned long long>(record.cpuStart),
		static_cast<UINT>(record.desc.Type),
		record.desc.NumDescriptors,
		static_cast<UINT>(record.desc.Flags),
		replacedSamePointer ? 1 : 0);
	const size_t heapIndex = gFreeDescriptorHeapSlots.empty() ? gDescriptorHeaps.size() : gFreeDescriptorHeapSlots.back();
	if (heapIndex == gDescriptorHeaps.size()) {
		gDescriptorHeaps.push_back(published);
	} else {
		gFreeDescriptorHeapSlots.pop_back();
		gDescriptorHeaps[heapIndex] = published;
	}
	gDescriptorHeapByPtr[published->heap] = heapIndex;
	if (published->cpuStart)
		gDescriptorHeapByCpuStart[published->cpuStart] = heapIndex;
	BumpDescriptorQuerySerial();
	ReleaseSRWLockExclusive(&gDescriptorLock);
	if (retired)
		DX12DescriptorHeapShadowUtils::WaitForHeapReaders();
}

void DX12ResourceTrackerHookRuntime::RecordCreatedRootSignature(
	HRESULT hr, UINT nodeMask, const void *blob, SIZE_T blobLength, void **rootSignature)
{
	if (FAILED(hr) || !blob || !blobLength || !rootSignature || !*rootSignature)
		return;
	if ((DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed) || blobLength <= 64 * 1024) &&
		blobLength <= UINT_MAX) {
		Microsoft::WRL::ComPtr<ID3D12RootSignature> native;
		if (SUCCEEDED(static_cast<IUnknown *>(*rootSignature)->QueryInterface(IID_PPV_ARGS(&native))))
			native->SetPrivateData(DX12DirectDraw::NativeRootBlob, static_cast<UINT>(blobLength), blob);
	}

	// DX11 keeps shader metadata resident immediately after creation. Mirror that
	// behavior for DX12 root signatures so pre-skin dispatches never fall back to
	// descriptor-heap scans while waiting for an async parser to catch up.
	DX12RecordRootSignatureImmediate(
		static_cast<ID3D12RootSignature*>(*rootSignature),
		nodeMask,
		blob,
		blobLength);
}

template<class Writer>
static void WriteReadableView(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlot &slot, Writer write)
{
	if (slot.heap && slot.heap->readable)
		slot.heap->readable->Write(slot.slot, 1, [&](auto cpu, UINT, UINT, SIZE_T) { write(cpu); });
}

template<class Writer>
static void WriteReadableViewRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot, Writer write)
{
	if (slot.heap && slot.heap->readable)
		slot.heap->readable->Write(slot.slot, 1, [&](auto cpu, UINT, UINT, SIZE_T) { write(cpu); });
}

template<class Writer>
static void WriteReadableView(D3D12_CPU_DESCRIPTOR_HANDLE dest, Gate mirrorGate, Writer write)
{
	if (!Enabled(mirrorGate))
		return;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw slot;
	if (DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			dest.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &slot))
		WriteReadableViewRaw(slot, write);
}

static __forceinline bool NeedsNativeCbvTracking(uint64_t gates)
{
	if (gDX12IniNeedsNativeCbv.load(std::memory_order_relaxed))
		return true;
	if ((gates & DX12StageGates::Bit(DX12StageGates::Gate::DescriptorMirror)) == 0)
		return true;
	if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
		return true;
	constexpr UINT64 kCbvWorkMask =
		DX12HotPathState::FLAG_STORE_CBV |
		DX12HotPathState::FLAG_HUNT_ENABLED |
		DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE |
		DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE |
		DX12HotPathState::FLAG_LIVE_READBACK |
		DX12HotPathState::FLAG_SKIN_PROBE |
		DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS |
		DX12HotPathState::FLAG_AUTO_CHECK_COMPUTE |
		DX12HotPathState::FLAG_DUMP_USAGE;
	return (DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed) & kCbvWorkMask) != 0;
}

static void ClearNativeTexture2DSrvSlotRaw(DescriptorHeapRecord *heap, UINT slot)
{
	if (!heap || !heap->stateLocks || !heap->stateLocks->IsActive())
		return;
	if (!heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire))
		return;
	if (!heap->HasAnyNativeSlotBit(slot))
		return;
	auto *chunk = heap->nativeTexture2DSrvs.ChunkForSlot(slot);
	if (chunk) {
		const uint32_t off =
			slot & (DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ChunkSlots - 1);
		DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::EraseSlot(chunk->slots[off]);
	}
	heap->ClearNativeTex2DSrvBit(slot);
}

static void ClearNativeTexture2DSrvSlotRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot)
{
	ClearNativeTexture2DSrvSlotRaw(slot.heap, slot.slot);
}

static void StoreNativeTexture2DSrvSlotRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot,
	ID3D12Resource *resource,
	const ResourceRecord *resourceRecord,
	const D3D12_SHADER_RESOURCE_VIEW_DESC *desc)
{
	if (!slot.heap || !slot.heap->stateLocks || !slot.heap->stateLocks->IsActive())
		return;
	if (!resource || (desc &&
		((desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D &&
		  desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY) ||
		 (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
		  desc->Texture2DArray.FirstArraySlice != 0)))) {
		ClearNativeTexture2DSrvSlotRaw(slot.heap, slot.slot);
		return;
	}
	D3D12_RESOURCE_DESC resDesc{};
	UINT64 gen = 0;
	if (resourceRecord) {
		gen = std::atomic_ref<UINT64>(const_cast<UINT64 &>(resourceRecord->identityGeneration))
			.load(std::memory_order_acquire);
		if (gen)
			resDesc = resourceRecord->desc;
	}
	if (!gen) {
		if (!DX12LookupTrackedResourceFast(resource, &resDesc, nullptr, nullptr, nullptr, &gen) || !gen) {
			DX12ResourceCollectQueue::WaitForSubmittedSequence(
				DX12ResourceCollectQueue::LastSubmittedSequence(), "NativeTexture2DSrvIdentity");
			if (!DX12LookupTrackedResourceFast(resource, &resDesc, nullptr, nullptr, nullptr, &gen) || !gen) {
				ClearNativeTexture2DSrvSlotRaw(slot.heap, slot.slot);
				return;
			}
		}
	}
	if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		ClearNativeTexture2DSrvSlotRaw(slot.heap, slot.slot);
		return;
	}
	auto *chunk = slot.heap->nativeTexture2DSrvs.EnsureChunkForSlot(slot.slot);
	if (chunk) {
		using TexStore = DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>;
		const uint32_t off = slot.slot & (TexStore::ChunkSlots - 1);
		const auto packed = TexStore::PackFromDesc(resource, gen, resDesc, desc);
		TexStore::WritePackedSlot(chunk->slots[off], packed);
		slot.heap->SetNativeTex2DSrvBit(slot.slot);
		if (!slot.heap->hasNativeTexture2DSrvs.load(std::memory_order_relaxed))
			slot.heap->hasNativeTexture2DSrvs.store(true, std::memory_order_release);
	}
}

static void StoreNativeCbvSlotRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot,
	const D3D12_CONSTANT_BUFFER_VIEW_DESC &desc)
{
	if (!slot.heap || !slot.heap->stateLocks || !slot.heap->stateLocks->IsActive())
		return;
	auto *chunk = slot.heap->nativeTexture2DSrvs.EnsureChunkForSlot(slot.slot);
	if (chunk) {
		using TexStore = DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>;
		const uint32_t off = slot.slot & (TexStore::ChunkSlots - 1);
		const auto packed = TexStore::PackFromCbvDesc(desc);
		TexStore::WritePackedSlot(chunk->slots[off], packed);
		slot.heap->SetNativeCbvBit(slot.slot);
		if (!slot.heap->hasNativeTexture2DSrvs.load(std::memory_order_relaxed))
			slot.heap->hasNativeTexture2DSrvs.store(true, std::memory_order_release);
	}
}

static void CopyStagingNativeTexture2DSrvRangeRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &dest,
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &src,
	UINT count)
{
	using TexStore = DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>;
	if (!dest.heap || !src.heap || !count || !dest.heap->stateLocks || !src.heap->stateLocks ||
		!dest.heap->stateLocks->IsActive() || !src.heap->stateLocks->IsActive())
		return;
	if (dest.heap == src.heap && dest.slot == src.slot)
		return;
	const bool srcHas = src.heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire);
	bool dstHas = dest.heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire);
	if (!srcHas && !dstHas)
		return;
	const UINT maxSrc = src.slot < src.heap->desc.NumDescriptors ? src.heap->desc.NumDescriptors - src.slot : 0;
	const UINT maxDst = dest.slot < dest.heap->desc.NumDescriptors ? dest.heap->desc.NumDescriptors - dest.slot : 0;
	const UINT n = (std::min)(count, (std::min)(maxSrc, maxDst));
	if (!n)
		return;
	const bool includeCbv = NeedsNativeCbvTracking(DX12StageGates::effective.load(std::memory_order_relaxed));
	const uint8_t srcMaskByte = includeCbv ? 0x03u : DescriptorHeapRecord::kNativeSlotTex2DSrv;
	const uint64_t srcMask64 = includeCbv ? 0x0303030303030303ull : 0x0101010101010101ull;
	const bool srcAny = srcHas && src.heap->HasAnyNativeSlotInRange(src.slot, n, includeCbv);
	const bool dstAny = dstHas && dest.heap->HasAnyNativeSlotInRange(dest.slot, n, true);
	if (!srcAny && !dstAny)
		return;
	const auto *srcBytes = srcAny ? src.heap->nativeTex2DSrvBits.load(std::memory_order_acquire) : nullptr;
	const UINT srcByteCount = srcBytes ? src.heap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;
	auto *dstBytes = dstHas ? dest.heap->nativeTex2DSrvBits.load(std::memory_order_acquire) : nullptr;
	UINT dstByteCount = dstBytes ? dest.heap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;

	constexpr UINT kChunkSlots = TexStore::ChunkSlots;
	constexpr uint32_t kChunkMask = kChunkSlots - 1;
	UINT curSrcChunkIdx = UINT_MAX;
	const TexStore::Chunk *curSrcChunk = nullptr;
	UINT curDstChunkIdx = UINT_MAX;
	TexStore::Chunk *curDstChunk = nullptr;
	bool anyWrittenToDst = false;

	auto copyTexSlot = [&](UINT sSlot, UINT dSlot, bool sBit, bool dBit) {
		TexStore::PackedSlot copied{};
		bool hasSrc = false;
		if (sBit) {
			const UINT sChunkIdx = sSlot / kChunkSlots;
			if (sChunkIdx != curSrcChunkIdx) {
				curSrcChunkIdx = sChunkIdx;
				curSrcChunk = src.heap->nativeTexture2DSrvs.ChunkForSlot(sSlot);
			}
			hasSrc = curSrcChunk && TexStore::ReadSlotPackedLockFree(curSrcChunk->slots[sSlot & kChunkMask], &copied);
			if (hasSrc && !includeCbv && (copied.flagsAndOccupied & TexStore::kFlagIsCbv))
				hasSrc = false;
		}

		if (hasSrc) {
			const UINT dChunkIdx = dSlot / kChunkSlots;
			if (dChunkIdx != curDstChunkIdx || !curDstChunk) {
				curDstChunkIdx = dChunkIdx;
				curDstChunk = dest.heap->nativeTexture2DSrvs.EnsureChunkForSlot(dSlot);
			}
			if (curDstChunk) {
				TexStore::WritePackedSlot(curDstChunk->slots[dSlot & kChunkMask], copied);
				if (!dstBytes) {
					dstBytes = dest.heap->EnsureNativeTex2DSrvBits();
					dstByteCount = dstBytes ? dest.heap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;
				}
				const uint8_t dstKind = (copied.flagsAndOccupied & TexStore::kFlagIsCbv)
					? DescriptorHeapRecord::kNativeSlotCbv
					: DescriptorHeapRecord::kNativeSlotTex2DSrv;
				if (dstBytes && dSlot < dstByteCount &&
					dstBytes[dSlot].load(std::memory_order_relaxed) != dstKind)
					dstBytes[dSlot].store(dstKind, std::memory_order_release);
				anyWrittenToDst = true;
			}
		} else if (dBit) {
			const UINT dChunkIdx = dSlot / kChunkSlots;
			if (dChunkIdx != curDstChunkIdx) {
				curDstChunkIdx = dChunkIdx;
				curDstChunk = dest.heap->nativeTexture2DSrvs.ChunkForSlot(dSlot);
			}
			if (curDstChunk)
				TexStore::EraseSlot(curDstChunk->slots[dSlot & kChunkMask]);
			if (dstBytes && dSlot < dstByteCount &&
				dstBytes[dSlot].load(std::memory_order_relaxed) != 0)
				dstBytes[dSlot].store(0, std::memory_order_release);
		}
	};

	const bool reverse = (dest.heap == src.heap && dest.slot > src.slot && dest.slot < src.slot + n);
	for (UINT step = 0; step < n; ++step) {
		const UINT i = reverse ? (n - 1u - step) : step;
		const UINT sSlot = src.slot + i;
		const UINT dSlot = dest.slot + i;
		if (!reverse && i + 8u <= n &&
			(!srcBytes || sSlot + 8u <= srcByteCount) &&
			(!dstAny || !dstBytes || dSlot + 8u <= dstByteCount)) {
			uint64_t s8 = 0;
			uint64_t d8 = 0;
			if (srcBytes) {
				std::memcpy(&s8, srcBytes + sSlot, 8);
				s8 &= srcMask64;
			}
			if (dstAny && dstBytes)
				std::memcpy(&d8, dstBytes + dSlot, 8);
			uint64_t combined = s8 | d8;
			if (combined != 0) {
				std::atomic_thread_fence(std::memory_order_acquire);
				do {
					const UINT lane = static_cast<UINT>(std::countr_zero(combined) >> 3);
					const UINT laneShift = lane << 3;
					const bool sBit = ((s8 >> laneShift) & 0xFFu) != 0;
					const bool dBit = ((d8 >> laneShift) & 0xFFu) != 0;
					combined &= ~(0xFFull << laneShift);
					copyTexSlot(sSlot + lane, dSlot + lane, sBit, dBit);
				} while (combined != 0);
			}
			step += 7u;
			continue;
		}
		const bool sBit = srcBytes && sSlot < srcByteCount &&
			(srcBytes[sSlot].load(std::memory_order_acquire) & srcMaskByte) != 0;
		const bool dBit = dstAny && dstBytes && dSlot < dstByteCount &&
			dstBytes[dSlot].load(std::memory_order_acquire) != 0;
		if (!sBit && !dBit)
			continue;
		copyTexSlot(sSlot, dSlot, sBit, dBit);
	}
	if (anyWrittenToDst && !dstHas)
		dest.heap->hasNativeTexture2DSrvs.store(true, std::memory_order_release);
}

static void ForgetOverwrittenNativePaletteSlotRaw(
	D3D12_CPU_DESCRIPTOR_HANDLE dest, const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot,
	bool skipTex2DClear = false)
{
	if (!slot.heap)
		return;
	if (!skipTex2DClear && slot.heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire))
		ClearNativeTexture2DSrvSlotRaw(slot.heap, slot.slot);
	if (!DX12DescriptorSlotArrayUtils::HasAnyLiveSlotsFast(slot.heap))
		return;
	if (slot.heap->liveSlotBits && !slot.heap->HasLiveSlotBit(slot.slot))
		return;
	if (!slot.heap->IsMaterialized()) {
		const bool fastActive = slot.heap->stateLocks && slot.heap->stateLocks->IsActive() &&
			!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess();
		bool erased = false;
		if (fastActive && slot.heap->hasCompactNativePalette.load(std::memory_order_acquire)) {
			if (slot.heap->ClearCompactNativePaletteSlot(slot.slot)) {
				DX12DescriptorSlotArrayUtils::DecrementLiveSlots(slot.heap, slot.slot);
				erased = true;
			}
		}
		auto *chunk = slot.heap->chunkedSlots.ChunkForSlot(slot.slot);
		if (!chunk) {
			if (erased && DX12DescriptorHeapStateUtils::NeedsSlotIdentity(slot.heap))
				DX12DescriptorHeapStateUtils::PublishValue(slot.heap, slot.slot, 0);
			return;
		}
		if (fastActive) {
			if (DX12DescriptorSlotArrayUtils::EraseCurrentRecord(
					slot.heap, slot.slot, true, chunk))
				erased = true;
			if (!slot.heap->IsMaterialized()) {
				if (erased && DX12DescriptorHeapStateUtils::NeedsSlotIdentity(slot.heap))
					DX12DescriptorHeapStateUtils::PublishValue(slot.heap, slot.slot, 0);
				return;
			}
		}
	}
	DX12DescriptorHeapShadowUtils::EraseDescriptor(dest.ptr);
}

// Cold paths split out of RecordConstantBufferView so the NativePaletteViews=1
// CBV fast path keeps a tiny stack frame (no DescriptorRecord or 64B align).
static __declspec(noinline) void WriteMirrorConstantBufferViewSlow(
	ID3D12Device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &rawSlot)
{
	WriteReadableViewRaw(rawSlot, [&](auto cpu) { device->CreateConstantBufferView(desc, cpu); });
}

static __declspec(noinline) void ForgetOverwrittenConstantBufferSlotIfLive(
	D3D12_CPU_DESCRIPTOR_HANDLE dest,
	bool resolved,
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &rawSlot)
{
	if (!resolved || !rawSlot.heap ||
		(DX12DescriptorSlotArrayUtils::HasAnyLiveSlotsFast(rawSlot.heap) &&
		 (!rawSlot.heap->liveSlotBits || rawSlot.heap->HasLiveSlotBit(rawSlot.slot))))
		DX12ResourceTrackerHookRuntime::ForgetOverwrittenConstantBufferSlot(dest);
}

template<bool Detail>
static __declspec(noinline) void RecordConstantBufferViewLogical(
	ID3D12Device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE dest, bool mirror,
	const DX12SubmitWakeTrace::Ticket &sample)
{
	using namespace DX12SubmitWakeTrace;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlot slot;
	{
		DescriptorPart<Detail> part(sample, CpuStage::CbvResolve);
		DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(dest.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &slot);
	}
	if (desc && mirror && Enabled(Gate::MirrorDeferCbv) && slot.heap && slot.heap->readable &&
		DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(*desc)) {
		DX12DescriptorHeapShadowUtils::RecordCreatedConstantBufferViewIfChanged<Detail>(desc, dest, slot, sample);
		DescriptorPart<Detail> part(sample, CpuStage::CbvMirror);
		slot.heap->readable->DeferConstantBufferView(slot.slot);
		return;
	}
	if (mirror) {
		DescriptorPart<Detail> part(sample, CpuStage::CbvMirror);
		WriteReadableView(slot, [&](auto cpu) { device->CreateConstantBufferView(desc, cpu); });
	}
	if (desc)
		DX12DescriptorHeapShadowUtils::RecordCreatedConstantBufferViewIfChanged<Detail>(desc, dest, slot, sample);
	else {
		DescriptorPart<Detail> part(sample, CpuStage::CbvStore);
		DescriptorRecord record;
		SetDescriptorKind(&record, DescriptorKind::CBV_ID);
		record.cpuHandle = dest.ptr;
		record.cbv = {};
		record.valueId = DX12DescriptorValueHashUtils::HashConstantBufferView(record.cbv);
		DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record), &slot, slot.heap != nullptr);
	}
}

static void ForgetPendingStaticTextureSrvSlotWithHeap(
	SIZE_T destPtr, const DescriptorHeapRecord *heap, bool heapResolved);

template<bool Detail>
static void RecordConstantBufferView(ID3D12Device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE dest, const DX12SubmitWakeTrace::Ticket &sample)
{
	using namespace DX12SubmitWakeTrace;
	DescriptorPart<Detail> whole(sample, CpuStage::CbvDetail, true);
	// Single relaxed read of DX12StageGates::effective for the whole hot path.
	const uint64_t gates = DX12StageGates::effective.load(std::memory_order_relaxed);
	const bool mirror = (gates & DX12StageGates::Bit(Gate::MirrorCbv)) != 0;
	if ((gates & DX12StageGates::Bit(Gate::DescriptorCbv)) != 0) [[unlikely]] {
		DX12ForgetPendingStaticTextureSrvSlot(dest.ptr);
		RecordConstantBufferViewLogical<Detail>(device, desc, dest, mirror, sample);
		return;
	}
	const bool completeLogicalViews = (gates & DX12StageGates::LogicalViewsContinuous) != 0;
	const bool nativePalette = (gates & DX12StageGates::Bit(Gate::NativePaletteViews)) != 0;
	if (!mirror && !completeLogicalViews && !nativePalette) [[unlikely]] {
		DX12ForgetPendingStaticTextureSrvSlot(dest.ptr);
		return;
	}
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw rawSlot;
	const bool resolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
		dest.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &rawSlot);
	ForgetPendingStaticTextureSrvSlotWithHeap(dest.ptr, rawSlot.heap, resolved);
	if (mirror && resolved && rawSlot.heap && rawSlot.heap->readable) {
		DescriptorPart<Detail> part(sample, CpuStage::CbvMirror);
		if (desc && DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(*desc)) [[likely]] {
			rawSlot.heap->readable->DeferConstantBufferViewWithDesc(rawSlot.slot, *desc);
		} else {
			WriteMirrorConstantBufferViewSlow(device, desc, rawSlot);
		}
	}
	if (completeLogicalViews) [[unlikely]] {
		ForgetOverwrittenConstantBufferSlotIfLive(dest, resolved, rawSlot);
		return;
	}
	if (nativePalette && resolved && rawSlot.heap) {
		DescriptorHeapRecord *const heap = rawSlot.heap;
		bool needPaletteClear = false;
		if (DX12DescriptorSlotArrayUtils::HasAnyLiveSlotsFast(heap)) {
			needPaletteClear = !heap->liveSlotBits ||
				(rawSlot.slot < heap->liveSlotByteCount &&
				 heap->liveSlotBits[rawSlot.slot].load(std::memory_order_acquire) != 0);
		}
		if (desc && desc->BufferLocation != 0 && desc->SizeInBytes != 0 &&
			NeedsNativeCbvTracking(gates)) [[unlikely]] {
			StoreNativeCbvSlotRaw(rawSlot, *desc);
			if (needPaletteClear) [[unlikely]]
				ForgetOverwrittenNativePaletteSlotRaw(dest, rawSlot, true);
		} else {
			bool needTexClear = false;
			if (heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire)) {
				const auto *texBytes = heap->nativeTex2DSrvBits.load(std::memory_order_acquire);
				const UINT texCount = texBytes ? heap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;
				needTexClear = texBytes && rawSlot.slot < texCount &&
					texBytes[rawSlot.slot].load(std::memory_order_acquire) != 0;
			}
			if (needTexClear || needPaletteClear) [[unlikely]]
				ForgetOverwrittenNativePaletteSlotRaw(dest, rawSlot, !needTexClear);
		}
	}
}

void DX12ResourceTrackerHookRuntime::ForgetOverwrittenConstantBufferSlot(D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	DX12DescriptorHeapShadowUtils::EraseDescriptor(dest.ptr);
}

void DX12ResourceTrackerHookRuntime::ForgetOverwrittenNativePaletteSlot(D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw slot;
	if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			dest.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &slot) || !slot.heap)
		return;
	ForgetOverwrittenNativePaletteSlotRaw(dest, slot);
}

static void RecordNativePaletteSlotRaw(
	DescriptorRecord &&record,
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw *rawSlot)
{
	if (!record.viewResourceGeneration) {
		if (rawSlot && rawSlot->heap)
			ForgetOverwrittenNativePaletteSlotRaw({record.cpuHandle}, *rawSlot);
		else
			DX12ResourceTrackerHookRuntime::ForgetOverwrittenNativePaletteSlot({record.cpuHandle});
		ReleaseDescriptorRecordResources(&record);
		return;
	}
	if (rawSlot && rawSlot->heap &&
		rawSlot->heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire))
		ClearNativeTexture2DSrvSlotRaw(rawSlot->heap, rawSlot->slot);
	if (rawSlot && rawSlot->heap && !rawSlot->heap->IsMaterialized() &&
			rawSlot->heap->stateLocks && rawSlot->heap->stateLocks->IsActive() &&
			!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess()) {
		DescriptorHeapRecord *const heap = rawSlot->heap;
		const UINT slot = rawSlot->slot;
		if (heap->gpuStart == 0 &&
			!DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory() &&
			!DX12StageGates::CompleteLogicalViews()) {
			using CompactStore = DX12ChunkedDescriptorStore<NativePaletteBufferRecord>;
			CompactStore::PackedSlot packed{};
			if (CompactStore::PackFromDescriptorRecord(record, &packed)) {
				auto *compactChunk = heap->EnsureCompactNativePaletteChunk(slot);
				if (compactChunk) {
					const uint32_t off = slot & (CompactStore::ChunkSlots - 1);
					CompactStore::PackedSlot existing{};
					if (heap->liveSlotBits && heap->HasLiveSlotBit(slot) &&
						CompactStore::ReadSlotPackedLockFree(compactChunk->slots[off], &existing) &&
						CompactStore::MatchesPacked(existing, packed)) {
						ReleaseDescriptorRecordResources(&record);
						return;
					}
					CompactStore::WritePackedSlot(compactChunk->slots[off], packed);
					if (auto *legacyChunk = heap->chunkedSlots.ChunkForSlot(slot)) {
						const uint32_t lOff = slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
						if (heap->hasStaticReplacement.load(std::memory_order_acquire) &&
							legacyChunk->values[lOff].staticReplacement)
							legacyChunk->values[lOff].staticReplacement.reset();
						legacyChunk->occupied[lOff] = 0;
					}
					if (!heap->hasCompactNativePalette.load(std::memory_order_relaxed))
						heap->hasCompactNativePalette.store(true, std::memory_order_release);
					DX12DescriptorSlotArrayUtils::IncrementLiveSlots(heap, slot);
					ReleaseDescriptorRecordResources(&record);
					return;
				}
			}
		}
		if (heap->hasCompactNativePalette.load(std::memory_order_acquire))
			heap->ClearCompactNativePaletteSlot(slot);
		const auto result = DX12DescriptorSlotArrayUtils::StoreCurrentRecordIfChanged(
			heap, slot, record, record.cpuHandle, true);
		if (result == DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Stored &&
				!heap->IsMaterialized()) {
			if (DX12DescriptorHeapStateUtils::NeedsSlotIdentity(heap))
				DX12DescriptorHeapStateUtils::PublishValue(heap, slot, record.valueId);
			ReleaseDescriptorRecordResources(&record);
			return;
		}
		if (result == DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Unchanged) {
			ReleaseDescriptorRecordResources(&record);
			return;
		}
	}
	if (!DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(record.cpuHandle, std::move(record)))
		ReleaseDescriptorRecordResources(&record);
}

void DX12ResourceTrackerHookRuntime::RecordCreatedConstantBufferView(ID3D12Device *device,
	const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	const auto sample = DX12SubmitWakeTrace::BeginDescriptorSample();
	if (sample.traceId)
		RecordConstantBufferView<true>(device, desc, dest, sample);
	else
		RecordConstantBufferView<false>(device, desc, dest, {});
}

void DX12ResourceTrackerHookRuntime::RecordCreatedSamplerFeedbackView(
	ID3D12Device8 *device, ID3D12Resource *target, ID3D12Resource *feedback, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	DX12ForgetPendingStaticTextureSrvSlot(dest.ptr);
	WriteReadableView(dest, Gate::MirrorFeedback,
		[&](auto cpu) { device->CreateSamplerFeedbackUnorderedAccessView(target, feedback, cpu); });
	if (!Enabled(Gate::DescriptorFeedback)) {
		if (Enabled(Gate::NativePaletteViews))
			ForgetOverwrittenNativePaletteSlot(dest);
		return;
	}
	DescriptorRecord record;
	SetDescriptorKind(&record, DescriptorKind::UAV_ID);
	record.cpuHandle = dest.ptr;
	CaptureDescriptorResourcePointer(&record, feedback);
	record.valueId = DX12DescriptorValueHashUtils::HashSamplerFeedback(target, feedback);
	DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
}

static DescriptorRecord DescribeCreatedSrv(
	ID3D12Device *device,
	ID3D12Resource *resource,
	const ResourceRecord *resourceRecord,
	const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor, bool slotOnly = false)
{
	DescriptorRecord record;
	SetDescriptorKind(&record, DescriptorKind::SRV_ID);
	record.cpuHandle = destDescriptor.ptr;
	if (slotOnly)
		record.resource = resource;
	else
		CaptureDescriptorResourcePointer(&record, resource);
	if (desc) {
		record.srv = *desc;
		record.hasDesc = true;
		FillSrvBufferView(&record);
	}
	// Cache the draw-time hunt hash at write time (see
	// DX12ComputeDescriptorHuntHash); 0 disables the cache for this record.
	record.descriptorHuntHash = DX12ComputeDescriptorHuntHashWithRecord(
		device, record, resourceRecord, &record.viewResourceGeneration);
	PrepareDescriptorValueId(&record);
	return record;
}

namespace {
struct PendingStaticTextureSrvEntry {
	ID3D12Device *device = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE dest{};
	bool hasDesc = false;
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
};

struct PendingStaticTextureSrvState {
	static constexpr size_t MaxTrackedCpuHeaps = 32;
	std::atomic<bool> alive{true};
	std::atomic<size_t> count{0};
	// Even/odd seqlock protecting trackedCpuHeapCount/Overflow resets.
	std::atomic<uint64_t> epoch{0};
	std::atomic<uint32_t> trackedCpuHeapCount{0};
	std::atomic<bool> trackedCpuHeapOverflow{false};
	std::atomic<SIZE_T> trackedCpuHeapStarts[MaxTrackedCpuHeaps]{};
	SRWLOCK lock = SRWLOCK_INIT;
	std::unordered_map<ID3D12Resource*, std::vector<PendingStaticTextureSrvEntry>> byResource;
	std::unordered_map<SIZE_T, ID3D12Resource*> ownerByDest;

	~PendingStaticTextureSrvState()
	{
		alive.store(false, std::memory_order_release);
		count.store(0, std::memory_order_release);
	}
};

PendingStaticTextureSrvState gPendingStaticTextureSrv;

void ResetTrackedCpuHeapsLocked()
{
	const uint64_t seq = gPendingStaticTextureSrv.epoch.load(std::memory_order_relaxed);
	gPendingStaticTextureSrv.epoch.store(seq + 1u, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_release);
	gPendingStaticTextureSrv.trackedCpuHeapCount.store(0, std::memory_order_relaxed);
	gPendingStaticTextureSrv.trackedCpuHeapOverflow.store(false, std::memory_order_relaxed);
	gPendingStaticTextureSrv.epoch.store(seq + 2u, std::memory_order_release);
}

void TrackPendingStaticTextureCpuHeapLocked(const DescriptorHeapRecord *heap)
{
	if (gPendingStaticTextureSrv.trackedCpuHeapOverflow.load(std::memory_order_relaxed))
		return;
	if (!heap || !heap->cpuStart || heap->gpuStart) {
		gPendingStaticTextureSrv.trackedCpuHeapOverflow.store(true, std::memory_order_release);
		return;
	}
	const SIZE_T cpuStart = heap->cpuStart;
	const uint32_t n = gPendingStaticTextureSrv.trackedCpuHeapCount.load(std::memory_order_relaxed);
	for (uint32_t i = 0; i < n; ++i) {
		if (gPendingStaticTextureSrv.trackedCpuHeapStarts[i].load(std::memory_order_relaxed) == cpuStart)
			return;
	}
	if (n < PendingStaticTextureSrvState::MaxTrackedCpuHeaps) {
		gPendingStaticTextureSrv.trackedCpuHeapStarts[n].store(cpuStart, std::memory_order_relaxed);
		gPendingStaticTextureSrv.trackedCpuHeapCount.store(n + 1, std::memory_order_release);
	} else {
		gPendingStaticTextureSrv.trackedCpuHeapOverflow.store(true, std::memory_order_release);
	}
}

bool HeapMayHavePendingStaticTextureSrv(const DescriptorHeapRecord *heap)
{
	if (!heap || heap->gpuStart != 0)
		return false;
	const uint64_t e0 = gPendingStaticTextureSrv.epoch.load(std::memory_order_acquire);
	if ((e0 & 1u) != 0)
		return true;
	if (gPendingStaticTextureSrv.trackedCpuHeapOverflow.load(std::memory_order_acquire))
		return true;
	const uint32_t n = (std::min)(
		gPendingStaticTextureSrv.trackedCpuHeapCount.load(std::memory_order_acquire),
		static_cast<uint32_t>(PendingStaticTextureSrvState::MaxTrackedCpuHeaps));
	const SIZE_T cpuStart = heap->cpuStart;
	for (uint32_t i = 0; i < n; ++i) {
		if (gPendingStaticTextureSrv.trackedCpuHeapStarts[i].load(std::memory_order_relaxed) == cpuStart)
			return true;
	}
	std::atomic_thread_fence(std::memory_order_acquire);
	return gPendingStaticTextureSrv.epoch.load(std::memory_order_relaxed) != e0;
}

struct PropagatedPendingStaticTextureSrv {
	ID3D12Device *device = nullptr;
	ID3D12Resource *resource = nullptr;
	bool hasDesc = false;
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	D3D12_CPU_DESCRIPTOR_HANDLE dest{};
};

void ErasePendingStaticTextureSrvSlotLocked(SIZE_T destPtr)
{
	const auto ownerIt = gPendingStaticTextureSrv.ownerByDest.find(destPtr);
	if (ownerIt == gPendingStaticTextureSrv.ownerByDest.end())
		return;
	const auto resIt = gPendingStaticTextureSrv.byResource.find(ownerIt->second);
	if (resIt != gPendingStaticTextureSrv.byResource.end()) {
		auto &vec = resIt->second;
		vec.erase(std::remove_if(vec.begin(), vec.end(),
			[destPtr](const PendingStaticTextureSrvEntry &e) { return e.dest.ptr == destPtr; }),
			vec.end());
		if (vec.empty())
			gPendingStaticTextureSrv.byResource.erase(resIt);
	}
	gPendingStaticTextureSrv.ownerByDest.erase(ownerIt);
	const size_t remaining = gPendingStaticTextureSrv.byResource.size();
	if (remaining == 0 && gPendingStaticTextureSrv.ownerByDest.empty())
		ResetTrackedCpuHeapsLocked();
	gPendingStaticTextureSrv.count.store(remaining, std::memory_order_release);
}

void RecordPendingStaticTextureSrv(
	ID3D12Device *device,
	ID3D12Resource *resource,
	const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor,
	DescriptorHeapRecord *heap = nullptr)
{
	if (!device || !resource || !destDescriptor.ptr || !DX12HasStaticTextureReplacements() ||
		!gPendingStaticTextureSrv.alive.load(std::memory_order_acquire))
		return;
	uint32_t knownHash = 0;
	if (DX12TryGetTextureHash(resource, &knownHash)) {
		if (DX12HasStaticTextureReplacementHash(knownHash)) {
			(void)DX12ResourceTrackerHookRuntime::TryWriteStaticShaderResourceView(
				device, resource, desc, destDescriptor, knownHash);
		}
		ForgetPendingStaticTextureSrvSlotWithHeap(destDescriptor.ptr, heap, heap != nullptr);
		return;
	}
	bool recorded = false;
	AcquireSRWLockExclusive(&gPendingStaticTextureSrv.lock);
	if (gPendingStaticTextureSrv.alive.load(std::memory_order_relaxed)) {
		const auto prevOwnerIt = gPendingStaticTextureSrv.ownerByDest.find(destDescriptor.ptr);
		if (prevOwnerIt != gPendingStaticTextureSrv.ownerByDest.end() && prevOwnerIt->second != resource)
			ErasePendingStaticTextureSrvSlotLocked(destDescriptor.ptr);
		auto &entries = gPendingStaticTextureSrv.byResource[resource];
		bool updated = false;
		for (auto &entry : entries) {
			if (entry.dest.ptr == destDescriptor.ptr) {
				entry.device = device;
				entry.hasDesc = desc != nullptr;
				if (desc)
					entry.desc = *desc;
				updated = true;
				break;
			}
		}
		if (!updated && entries.size() < 16) {
			PendingStaticTextureSrvEntry entry{};
			entry.device = device;
			entry.dest = destDescriptor;
			entry.hasDesc = desc != nullptr;
			if (desc)
				entry.desc = *desc;
			entries.push_back(entry);
			DX12StaticTexDiag::totalSrvRecorded.fetch_add(1, std::memory_order_relaxed);
			recorded = true;
		} else if (updated) {
			recorded = true;
		}
		if (recorded) {
			gPendingStaticTextureSrv.ownerByDest[destDescriptor.ptr] = resource;
			TrackPendingStaticTextureCpuHeapLocked(heap);
		} else if (entries.empty()) {
			gPendingStaticTextureSrv.byResource.erase(resource);
		}
		gPendingStaticTextureSrv.count.store(gPendingStaticTextureSrv.byResource.size(), std::memory_order_release);
	}
	ReleaseSRWLockExclusive(&gPendingStaticTextureSrv.lock);
	if (recorded && DX12TryGetTextureHash(resource, &knownHash))
		DX12NotifyStaticTextureHashReady(resource, knownHash);
}

void PropagatePendingStaticTextureSrvCopySimple(
	UINT numDescriptors,
	D3D12_CPU_DESCRIPTOR_HANDLE destStart,
	D3D12_CPU_DESCRIPTOR_HANDLE srcStart,
	UINT increment)
{
	if (!numDescriptors || !increment || !DX12HasStaticTextureReplacements() ||
		!gPendingStaticTextureSrv.alive.load(std::memory_order_acquire) ||
		!gPendingStaticTextureSrv.count.load(std::memory_order_acquire))
		return;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw destRaw{};
	const bool destIsCpuStaging =
		DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			destStart.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &destRaw) &&
		destRaw.heap && !destRaw.heap->gpuStart;
	// Pending static texture SRVs only ever live on CPU-only staging heaps
	// (gpuStart == 0). Copies targeting a shader-visible heap can neither
	// propagate nor overwrite any pending entry.
	if (!destIsCpuStaging)
		return;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw srcRaw{};
	const bool srcResolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
		srcStart.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &srcRaw);
	const bool srcMayHavePending = !srcResolved || !srcRaw.heap || HeapMayHavePendingStaticTextureSrv(srcRaw.heap);
	const bool destMayHavePending = HeapMayHavePendingStaticTextureSrv(destRaw.heap);
	if (!srcMayHavePending && !destMayHavePending)
		return;
	std::vector<PropagatedPendingStaticTextureSrv> toRecord;
	std::vector<SIZE_T> toErase;
	AcquireSRWLockShared(&gPendingStaticTextureSrv.lock);
	if (!gPendingStaticTextureSrv.ownerByDest.empty()) {
		for (UINT i = 0; i < numDescriptors; ++i) {
			const SIZE_T srcPtr = srcStart.ptr + static_cast<SIZE_T>(i) * increment;
			const SIZE_T dstPtr = destStart.ptr + static_cast<SIZE_T>(i) * increment;
			const auto ownerIt = srcMayHavePending
				? gPendingStaticTextureSrv.ownerByDest.find(srcPtr)
				: gPendingStaticTextureSrv.ownerByDest.end();
			if (ownerIt == gPendingStaticTextureSrv.ownerByDest.end()) {
				if (destMayHavePending && gPendingStaticTextureSrv.ownerByDest.contains(dstPtr))
					toErase.push_back(dstPtr);
				continue;
			}
			const auto resIt = gPendingStaticTextureSrv.byResource.find(ownerIt->second);
			if (resIt == gPendingStaticTextureSrv.byResource.end()) {
				if (destMayHavePending && gPendingStaticTextureSrv.ownerByDest.contains(dstPtr))
					toErase.push_back(dstPtr);
				continue;
			}
			bool foundEntry = false;
			for (const auto &e : resIt->second) {
				if (e.dest.ptr == srcPtr) {
					toRecord.push_back({e.device, ownerIt->second, e.hasDesc, e.desc, {dstPtr}});
					foundEntry = true;
					break;
				}
			}
			if (!foundEntry && destMayHavePending && gPendingStaticTextureSrv.ownerByDest.contains(dstPtr))
				toErase.push_back(dstPtr);
		}
	}
	ReleaseSRWLockShared(&gPendingStaticTextureSrv.lock);
	if (!toErase.empty()) {
		AcquireSRWLockExclusive(&gPendingStaticTextureSrv.lock);
		if (gPendingStaticTextureSrv.alive.load(std::memory_order_relaxed)) {
			for (SIZE_T ptr : toErase)
				ErasePendingStaticTextureSrvSlotLocked(ptr);
		}
		ReleaseSRWLockExclusive(&gPendingStaticTextureSrv.lock);
	}
	for (const auto &p : toRecord)
		RecordPendingStaticTextureSrv(p.device, p.resource, p.hasDesc ? &p.desc : nullptr, p.dest, destRaw.heap);
}

void PropagatePendingStaticTextureSrvCopyRanges(
	UINT numDestDescriptorRanges,
	const D3D12_CPU_DESCRIPTOR_HANDLE *destDescriptorRangeStarts,
	const UINT *destDescriptorRangeSizes,
	UINT numSrcDescriptorRanges,
	const D3D12_CPU_DESCRIPTOR_HANDLE *srcDescriptorRangeStarts,
	const UINT *srcDescriptorRangeSizes,
	UINT increment)
{
	if (!increment || !destDescriptorRangeStarts || !srcDescriptorRangeStarts ||
		!DX12HasStaticTextureReplacements() ||
		!gPendingStaticTextureSrv.alive.load(std::memory_order_acquire) ||
		!gPendingStaticTextureSrv.count.load(std::memory_order_acquire))
		return;
	UINT destRange = 0, srcRange = 0, destOffset = 0, srcOffset = 0;
	while (destRange < numDestDescriptorRanges && srcRange < numSrcDescriptorRanges) {
		const UINT dSize = destDescriptorRangeSizes ? destDescriptorRangeSizes[destRange] : 1u;
		const UINT sSize = srcDescriptorRangeSizes ? srcDescriptorRangeSizes[srcRange] : 1u;
		if (!dSize) { ++destRange; continue; }
		if (!sSize) { ++srcRange; continue; }
		const UINT count = (std::min)(dSize - destOffset, sSize - srcOffset);
		D3D12_CPU_DESCRIPTOR_HANDLE dStart{ destDescriptorRangeStarts[destRange].ptr + static_cast<SIZE_T>(destOffset) * increment };
		D3D12_CPU_DESCRIPTOR_HANDLE sStart{ srcDescriptorRangeStarts[srcRange].ptr + static_cast<SIZE_T>(srcOffset) * increment };
		if (dStart.ptr != sStart.ptr)
			PropagatePendingStaticTextureSrvCopySimple(count, dStart, sStart, increment);
		destOffset += count;
		srcOffset += count;
		if (destOffset == dSize) { ++destRange; destOffset = 0; }
		if (srcOffset == sSize) { ++srcRange; srcOffset = 0; }
	}
}
} // namespace

static void ForgetPendingStaticTextureSrvSlotWithHeap(
	SIZE_T destPtr, const DescriptorHeapRecord *heap, bool heapResolved)
{
	if (!destPtr || !gPendingStaticTextureSrv.alive.load(std::memory_order_acquire) ||
		!gPendingStaticTextureSrv.count.load(std::memory_order_acquire))
		return;
	if (heapResolved && heap && !HeapMayHavePendingStaticTextureSrv(heap))
		return;
	DX12ForgetPendingStaticTextureSrvSlot(destPtr);
}

void DX12ForgetPendingStaticTextureSrvSlot(SIZE_T destPtr)
{
	if (!destPtr || !gPendingStaticTextureSrv.alive.load(std::memory_order_acquire) ||
		!gPendingStaticTextureSrv.count.load(std::memory_order_acquire))
		return;
	AcquireSRWLockExclusive(&gPendingStaticTextureSrv.lock);
	if (gPendingStaticTextureSrv.alive.load(std::memory_order_relaxed))
		ErasePendingStaticTextureSrvSlotLocked(destPtr);
	ReleaseSRWLockExclusive(&gPendingStaticTextureSrv.lock);
}

void DX12ForgetPendingStaticTextureSrvRange(SIZE_T cpuStart, SIZE_T cpuEnd)
{
	if (!cpuStart || cpuEnd <= cpuStart || !gPendingStaticTextureSrv.alive.load(std::memory_order_acquire) ||
		!gPendingStaticTextureSrv.count.load(std::memory_order_acquire))
		return;
	AcquireSRWLockExclusive(&gPendingStaticTextureSrv.lock);
	if (gPendingStaticTextureSrv.alive.load(std::memory_order_relaxed)) {
		std::vector<SIZE_T> toRemove;
		for (const auto &[destPtr, owner] : gPendingStaticTextureSrv.ownerByDest) {
			if (destPtr >= cpuStart && destPtr < cpuEnd)
				toRemove.push_back(destPtr);
		}
		for (SIZE_T ptr : toRemove)
			ErasePendingStaticTextureSrvSlotLocked(ptr);
	}
	ReleaseSRWLockExclusive(&gPendingStaticTextureSrv.lock);
}

void DX12ClearPendingStaticTextureSrvs()
{
	if (!gPendingStaticTextureSrv.alive.load(std::memory_order_acquire))
		return;
	AcquireSRWLockExclusive(&gPendingStaticTextureSrv.lock);
	if (gPendingStaticTextureSrv.alive.load(std::memory_order_relaxed)) {
		gPendingStaticTextureSrv.byResource.clear();
		gPendingStaticTextureSrv.ownerByDest.clear();
		ResetTrackedCpuHeapsLocked();
		gPendingStaticTextureSrv.count.store(0, std::memory_order_release);
	}
	ReleaseSRWLockExclusive(&gPendingStaticTextureSrv.lock);
}

void DX12ForgetPendingStaticTextureSrvs(ID3D12Resource *resource)
{
	if (!resource || !gPendingStaticTextureSrv.alive.load(std::memory_order_acquire) ||
		!gPendingStaticTextureSrv.count.load(std::memory_order_acquire))
		return;
	AcquireSRWLockExclusive(&gPendingStaticTextureSrv.lock);
	if (gPendingStaticTextureSrv.alive.load(std::memory_order_relaxed)) {
		const auto it = gPendingStaticTextureSrv.byResource.find(resource);
		if (it != gPendingStaticTextureSrv.byResource.end()) {
			for (const auto &entry : it->second) {
				const auto ownerIt = gPendingStaticTextureSrv.ownerByDest.find(entry.dest.ptr);
				if (ownerIt != gPendingStaticTextureSrv.ownerByDest.end() && ownerIt->second == resource)
					gPendingStaticTextureSrv.ownerByDest.erase(ownerIt);
			}
			gPendingStaticTextureSrv.byResource.erase(it);
			const size_t remaining = gPendingStaticTextureSrv.byResource.size();
			if (remaining == 0 && gPendingStaticTextureSrv.ownerByDest.empty())
				ResetTrackedCpuHeapsLocked();
			gPendingStaticTextureSrv.count.store(remaining, std::memory_order_release);
		}
	}
	ReleaseSRWLockExclusive(&gPendingStaticTextureSrv.lock);
}

void DX12NotifyStaticTextureHashReady(ID3D12Resource *resource, uint32_t hash)
{
	if (!resource || !hash ||
		!gPendingStaticTextureSrv.alive.load(std::memory_order_acquire) ||
		!gPendingStaticTextureSrv.count.load(std::memory_order_acquire))
		return;
	if (!DX12HasStaticTextureReplacements() || !DX12HasStaticTextureReplacementHash(hash)) {
		// This texture's content hash is now known and does not match any
		// static texture replacement. Drop its pending entries so unrelated
		// textures do not accumulate in gPendingStaticTextureSrv forever.
		DX12ForgetPendingStaticTextureSrvs(resource);
		return;
	}
	DX12StaticTexDiag::notifyHashMatches.fetch_add(1, std::memory_order_relaxed);
	std::vector<PendingStaticTextureSrvEntry> entries;
	AcquireSRWLockShared(&gPendingStaticTextureSrv.lock);
	const auto it = gPendingStaticTextureSrv.byResource.find(resource);
	if (it != gPendingStaticTextureSrv.byResource.end())
		entries = it->second;
	ReleaseSRWLockShared(&gPendingStaticTextureSrv.lock);
	DX12StaticTexDiag::notifyPendingSrvEntries.fetch_add(entries.size(), std::memory_order_relaxed);
	for (const auto &entry : entries) {
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlot resolvedSlot{};
		if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(
				entry.dest.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &resolvedSlot) ||
			!resolvedSlot.heap || resolvedSlot.heap->gpuStart ||
			!resolvedSlot.heap->stateLocks || !resolvedSlot.heap->stateLocks->IsActive()) {
			DX12ForgetPendingStaticTextureSrvSlot(entry.dest.ptr);
			continue;
		}
		bool stillOwned = false;
		AcquireSRWLockShared(&gPendingStaticTextureSrv.lock);
		if (gPendingStaticTextureSrv.alive.load(std::memory_order_relaxed)) {
			const auto ownerIt = gPendingStaticTextureSrv.ownerByDest.find(entry.dest.ptr);
			stillOwned = (ownerIt != gPendingStaticTextureSrv.ownerByDest.end() && ownerIt->second == resource);
		}
		ReleaseSRWLockShared(&gPendingStaticTextureSrv.lock);
		if (!stillOwned)
			continue;
		if (DX12ResourceTrackerHookRuntime::TryWriteStaticShaderResourceView(
				entry.device, resource, entry.hasDesc ? &entry.desc : nullptr, entry.dest, hash)) {
			DX12ForgetPendingStaticTextureSrvSlot(entry.dest.ptr);
		}
	}
}

void DX12RecordCreatedShaderResourceViewFast(
	ID3D12Device *device,
	ID3D12Resource *resource,
	const ResourceRecord *resourceRecord,
	const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	if (!Enabled(Gate::DescriptorSrv) && Enabled(Gate::NativePaletteViews)) {
		const bool mirror = Enabled(Gate::MirrorSrv);
		const bool isBufferSrv = resource && desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw rawSlot;
		const bool resolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			destDescriptor.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &rawSlot);
		if (mirror && resolved)
			WriteReadableViewRaw(rawSlot, [&](auto cpu) { device->CreateShaderResourceView(resource, desc, cpu); });
		if (!isBufferSrv) {
			if (resolved) {
				ForgetOverwrittenNativePaletteSlotRaw(destDescriptor, rawSlot, true);
				StoreNativeTexture2DSrvSlotRaw(rawSlot, resource, resourceRecord, desc);
				if (resource && DX12HasStaticTextureReplacements() && rawSlot.heap && !rawSlot.heap->gpuStart)
					RecordPendingStaticTextureSrv(device, resource, desc, destDescriptor, rawSlot.heap);
				else
					ForgetPendingStaticTextureSrvSlotWithHeap(destDescriptor.ptr, rawSlot.heap, true);
			} else {
				DX12ForgetPendingStaticTextureSrvSlot(destDescriptor.ptr);
			}
			return;
		}
		ForgetPendingStaticTextureSrvSlotWithHeap(destDescriptor.ptr, rawSlot.heap, resolved);
		RecordNativePaletteSlotRaw(
			DescribeCreatedSrv(device, resource, resourceRecord, desc, destDescriptor, true),
			resolved ? &rawSlot : nullptr);
		return;
	}
	DX12ForgetPendingStaticTextureSrvSlot(destDescriptor.ptr);
	WriteReadableView(destDescriptor, Gate::MirrorSrv,
		[&](auto cpu) { device->CreateShaderResourceView(resource, desc, cpu); });
	if (Enabled(Gate::DescriptorSrv))
		DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(
			DescribeCreatedSrv(device, resource, resourceRecord, desc, destDescriptor));
}

void DX12ResourceTrackerHookRuntime::RecordCreatedShaderResourceView(ID3D12Device *device,
	ID3D12Resource *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	DX12RecordCreatedShaderResourceViewFast(device, resource, nullptr, desc, destDescriptor);
}

static UINT64 StaticReplacementDescriptorValueId(
	UINT64 logicalValueId, UINT64 physicalIdentity)
{
	UINT64 value = logicalValueId ^ 0x9e3779b97f4a7c15ull;
	value ^= physicalIdentity + 0x517cc1b727220a95ull + (value << 6) +
		(value >> 2);
	value ^= value >> 30;
	value *= 0xbf58476d1ce4e5b9ull;
	value ^= value >> 27;
	value *= 0x94d049bb133111ebull;
	value ^= value >> 31;
	return value ? value : 1;
}

bool DX12ResourceTrackerHookRuntime::TryWriteStaticShaderResourceView(ID3D12Device *device,
	ID3D12Resource *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor, uint32_t knownTextureHash)
{
	if (!resource || !destDescriptor.ptr || !DX12HasStaticTextureReplacements())
		return false;
	uint32_t textureHash = knownTextureHash;
	if (!textureHash && !DX12TryGetTextureHash(resource, &textureHash))
		return false;

	auto record = DescribeCreatedSrv(device, resource, nullptr, desc, destDescriptor);
	record.staticReplacement = DX12ResolveStaticTextureReplacementSrv(device, textureHash, record);
	if (!record.staticReplacement)
		return false;
	const auto &physical = *record.staticReplacement;
	const auto write = [&](D3D12_CPU_DESCRIPTOR_HANDLE cpu) {
		device->CopyDescriptorsSimple(1, cpu, physical.cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	};
	WriteReadableView(destDescriptor, Gate::MirrorSrv, write);
	write(destDescriptor);
	DX12StaticTexDiag::srvRewritesApplied.fetch_add(1, std::memory_order_relaxed);
	DX12_LOG("DX12StaticTextureReplacement",
		"stage=applied,resource=%p,hash=%08x,dest=%llu,replacement=%p",
		record.resource, textureHash, static_cast<unsigned long long>(destDescriptor.ptr), physical.resource.Get());

	// Keep the physical replacement alive through copies and reloads.
	record.valueId = StaticReplacementDescriptorValueId(record.valueId, physical.identity);
	if (Enabled(Gate::DescriptorSrv))
		DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
	else if (Enabled(Gate::NativePaletteViews))
		DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(destDescriptor.ptr, std::move(record));
	if (gPendingStaticTextureSrv.count.load(std::memory_order_acquire) != 0) {
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw rawSlot{};
		const bool resolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			destDescriptor.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &rawSlot);
		ForgetPendingStaticTextureSrvSlotWithHeap(destDescriptor.ptr, rawSlot.heap, resolved);
	}
	return true;
}

void DX12RecordCreatedUnorderedAccessViewFast(
	ID3D12Device *device,
	ID3D12Resource *resource,
	const ResourceRecord *resourceRecord,
	ID3D12Resource *counterResource,
	const ResourceRecord *counterRecord,
	const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	auto resolveCounterGen = [&](ID3D12Resource *counter, const ResourceRecord *rec) -> UINT64 {
		if (!counter)
			return 0;
		if (rec) {
			const UINT64 gen = std::atomic_ref<UINT64>(const_cast<UINT64 &>(rec->identityGeneration))
				.load(std::memory_order_acquire);
			if (gen)
				return rec->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? gen : 0;
		}
		return DX12TrackedBufferGeneration(counter);
	};
	const bool paletteOnly = !Enabled(Gate::DescriptorUav) && Enabled(Gate::NativePaletteViews);
	if (paletteOnly) {
		const bool mirror = Enabled(Gate::MirrorUav);
		const bool isBufferUav = resource && desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw rawSlot;
		const bool resolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			destDescriptor.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &rawSlot);
		ForgetPendingStaticTextureSrvSlotWithHeap(destDescriptor.ptr, rawSlot.heap, resolved);
		if (mirror && resolved)
			WriteReadableViewRaw(rawSlot, [&](auto cpu) { device->CreateUnorderedAccessView(resource, counterResource, desc, cpu); });
		if (!isBufferUav) {
			if (resolved)
				ForgetOverwrittenNativePaletteSlotRaw(destDescriptor, rawSlot);
			return;
		}
		DescriptorRecord record;
		SetDescriptorKind(&record, DescriptorKind::UAV_ID);
		record.cpuHandle = destDescriptor.ptr;
		record.counterResource = counterResource;
		if (counterResource)
			record.counterResourceGeneration = resolveCounterGen(counterResource, counterRecord);
		record.resource = resource;
		record.ownsResource = false;
		record.uav = *desc;
		record.hasDesc = true;
		FillUavBufferView(&record);
		record.descriptorHuntHash = DX12ComputeDescriptorHuntHashWithRecord(
			device, record, resourceRecord, &record.viewResourceGeneration);
		PrepareDescriptorValueId(&record);
		RecordNativePaletteSlotRaw(std::move(record), resolved ? &rawSlot : nullptr);
		return;
	}
	DX12ForgetPendingStaticTextureSrvSlot(destDescriptor.ptr);
	WriteReadableView(destDescriptor, Gate::MirrorUav,
		[&](auto cpu) { device->CreateUnorderedAccessView(resource, counterResource, desc, cpu); });
	if (!Enabled(Gate::DescriptorUav))
		return;
	DescriptorRecord record;
	SetDescriptorKind(&record, DescriptorKind::UAV_ID);
	record.cpuHandle = destDescriptor.ptr;
	record.counterResource = counterResource;
	if (counterResource)
		record.counterResourceGeneration = resolveCounterGen(counterResource, counterRecord);
	CaptureDescriptorResourcePointer(&record, resource);
	if (desc) {
		record.uav = *desc;
		record.hasDesc = true;
		FillUavBufferView(&record);
	}
	// Cache the draw-time hunt hash at write time (see
	// DX12ComputeDescriptorHuntHash); 0 disables the cache for this record.
	record.descriptorHuntHash = DX12ComputeDescriptorHuntHashWithRecord(
		device, record, resourceRecord, &record.viewResourceGeneration);
	PrepareDescriptorValueId(&record);
	DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
}

void DX12ResourceTrackerHookRuntime::RecordCreatedUnorderedAccessView(
	ID3D12Device *device,
	ID3D12Resource *resource,
	ID3D12Resource *counterResource,
	const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	DX12RecordCreatedUnorderedAccessViewFast(
		device, resource, nullptr, counterResource, nullptr, desc, destDescriptor);
}

void DX12ResourceTrackerHookRuntime::RecordCreatedRenderTargetView(
	ID3D12Resource *resource,
	const D3D12_RENDER_TARGET_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	// A capture or reload can use views created at device startup. Preserve
	// their descriptions here; D3D12 cannot read them back from a CPU handle.
	DescriptorRecord record;
	SetDescriptorKind(&record, DescriptorKind::RTV_ID);
	record.cpuHandle = destDescriptor.ptr;
	CaptureDescriptorResourcePointer(&record, resource);
	if (desc) {
		record.rtv = *desc;
		record.hasDesc = true;
	}
	PrepareDescriptorValueId(&record);
	DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
}

void DX12ResourceTrackerHookRuntime::RecordCreatedDepthStencilView(
	ID3D12Resource *resource,
	const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	DescriptorRecord record;
	SetDescriptorKind(&record, DescriptorKind::DSV_ID);
	record.cpuHandle = destDescriptor.ptr;
	CaptureDescriptorResourcePointer(&record, resource);
	if (desc) {
		record.dsv = *desc;
		record.hasDesc = true;
	}
	PrepareDescriptorValueId(&record);
	DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
}

void DX12ResourceTrackerHookRuntime::RecordCreatedSampler(
	const D3D12_SAMPLER_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	if (!desc)
		return;
	D3D12_SAMPLER_DESC2 full{};
	static_assert(sizeof(*desc) == offsetof(D3D12_SAMPLER_DESC2, Flags));
	memcpy(&full, desc, sizeof(*desc));
	RecordCreatedSampler(&full, destDescriptor);
}

void DX12ResourceTrackerHookRuntime::RecordCreatedSampler(
	const D3D12_SAMPLER_DESC2 *desc, D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	if (!desc)
		return;
	DescriptorRecord record;
	SetDescriptorKind(&record, DescriptorKind::Sampler_ID);
	record.cpuHandle = destDescriptor.ptr;
	record.sampler = *desc;
	record.hasDesc = true;
	PrepareDescriptorValueId(&record);
	DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
}

// A game copy can scatter into multiple sparse CPU pages. Submit the same
// ranges to the driver together, with a bounded stack buffer.
struct ReadableDescriptorCopies
{
	static constexpr UINT Capacity = 64;
	D3D12_CPU_DESCRIPTOR_HANDLE destinations[Capacity], sources[Capacity];
	UINT destinationSizes[Capacity], sourceSizes[Capacity];
	UINT destinationCount = 0;
	UINT sourceCount = 0;
	SIZE_T previousBlock = 0;
	SIZE_T nextDestination = 0;
	const DescriptorHeapRecord *previousSourceHeap = nullptr;
	SIZE_T nextSource = 0;
	ID3D12Device *device = nullptr;

	template<bool Detail>
	void Flush(const DX12SubmitWakeTrace::Ticket &sample)
	{
		if (!sourceCount)
			return;
		DX12SubmitWakeTrace::DescriptorPart<Detail> part(sample, DX12SubmitWakeTrace::CpuStage::CopyMirrorDriver);
		if (sourceCount == 1 && destinationCount == 1)
			device->CopyDescriptorsSimple(sourceSizes[0], destinations[0], sources[0],
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		else
			device->CopyDescriptors(destinationCount, destinations, destinationSizes,
				sourceCount, sources, sourceSizes,
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		destinationCount = 0;
		sourceCount = 0;
	}

	template<bool Detail>
	void Add(ID3D12Device *owner, D3D12_CPU_DESCRIPTOR_HANDLE dest,
		D3D12_CPU_DESCRIPTOR_HANDLE source, UINT size, SIZE_T blockBase, UINT stride,
		const DescriptorHeapRecord *sourceHeap, const DX12SubmitWakeTrace::Ticket &sample)
	{
		if (sourceCount == Capacity || destinationCount == Capacity || (sourceCount && device != owner))
			Flush<Detail>(sample);
		device = owner;
		if (destinationCount && previousBlock == blockBase && dest.ptr == nextDestination) {
			destinationSizes[destinationCount - 1] += size;
		} else {
			destinations[destinationCount] = dest;
			destinationSizes[destinationCount++] = size;
		}
		previousBlock = blockBase;
		nextDestination = dest.ptr + SIZE_T(size) * stride;
		// The native API walks its source and destination ranges independently.
		// Keep a contiguous source run together even when its destinations scatter.
		if (sourceCount && sourceHeap && previousSourceHeap == sourceHeap && source.ptr == nextSource) {
			sourceSizes[sourceCount - 1] += size;
		} else {
			sources[sourceCount] = source;
			sourceSizes[sourceCount++] = size;
		}
		previousSourceHeap = sourceHeap;
		nextSource = source.ptr + SIZE_T(size) * stride;
	}
};

struct DescriptorCopyCounters
{
	LONG64 copiedDescriptors;
	LONG64 copiedBlocks;
	LONG64 skippedBlocks;
	LONG64 lockedBlocks;
	LONG64 directPathCalls;
	LONG64 changedCalls;
	LONG64 unchangedCalls;
	LONG64 lockedPathCalls;
	LONG64 ledgerFallbackCalls;

	void ResetCounters() noexcept
	{
		copiedDescriptors = 0;
		copiedBlocks = 0;
		skippedBlocks = 0;
		lockedBlocks = 0;
		directPathCalls = 0;
		changedCalls = 0;
		unchangedCalls = 0;
		lockedPathCalls = 0;
		ledgerFallbackCalls = 0;
	}
};

struct DescriptorCopyCounterBatch
{
	DescriptorCopyCounters counts{};
	LONG present = -1;
	unsigned calls = 0;

	__declspec(noinline) void FlushBuckets()
	{
		if (counts.copiedDescriptors) DX12DiagProf::AddItems("Desc.CopySlots", counts.copiedDescriptors);
		if (counts.copiedBlocks) DX12DiagProf::AddItems("Desc.CopyBlocks", counts.copiedBlocks);
		if (counts.skippedBlocks) DX12DiagProf::AddItems("Desc.CopyBlocksSkipped", counts.skippedBlocks);
		if (counts.lockedBlocks) DX12DiagProf::AddItems("Desc.CopyBlocksLocked", counts.lockedBlocks);
		if (counts.directPathCalls) DX12DiagProf::AddCalls("Rm.DescCopyDirectPath", counts.directPathCalls);
		if (counts.changedCalls) DX12DiagProf::AddCalls("Rm.DescCopyChanged", counts.changedCalls);
		if (counts.unchangedCalls) DX12DiagProf::AddCalls("Rm.DescCopyUnchanged", counts.unchangedCalls);
		if (counts.lockedPathCalls) DX12DiagProf::AddCalls("Rm.DescCopyLockedPath", counts.lockedPathCalls);
		if (counts.ledgerFallbackCalls) DX12DiagProf::AddCalls("Rm.DescCopyLedgerFallback", counts.ledgerFallbackCalls);
		counts.ResetCounters();
		calls = 0;
	}

	void Append(const DescriptorCopyCounters &call)
	{
		counts.copiedDescriptors += call.copiedDescriptors;
		counts.copiedBlocks += call.copiedBlocks;
		counts.skippedBlocks += call.skippedBlocks;
		counts.lockedBlocks += call.lockedBlocks;
		counts.directPathCalls += call.directPathCalls;
		counts.changedCalls += call.changedCalls;
		counts.unchangedCalls += call.unchangedCalls;
		counts.lockedPathCalls += call.lockedPathCalls;
		counts.ledgerFallbackCalls += call.ledgerFallbackCalls;

		// Keep TIMING/HUD counts while avoiding named bucket lookups for
		// each of the thousands of CopyDescriptors calls in a frame.
		const LONG current = DX12RuntimeState::GetPresentCount();
		if (++calls < 512 && current == present)
			return;
		present = current;
		FlushBuckets();
	}
};

struct DescriptorCopyCallScope : DescriptorCopyCounters
{
	// Keep every raw DescriptorHeapRecord* (including commitSet entries across
	// multi-heap CopyDescriptors calls) RCU-protected until CommitAll() returns.
	DX12DescriptorHeapShadowUtils::DescriptorHeapReadGuard callReadGuard{false};
	DX12DescriptorHeapShadowUtils::FastHeapPodTlsCache *podCache = nullptr;
	D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
	UINT increment = 0;
	UINT incrementShift = 0;
	bool incrementPow2 = false;
	ReadableDescriptorCopies readableCopies;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw source;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw destination;
	bool serializeSlots = false;
	bool recordLogical = true;
	bool recordMirror = true;
	bool reuseVersion = true;
	bool recordCbvs = true;
	bool nativePaletteOnly = false;
	DX12SubmitWakeTrace::Ticket sample;
	// Changed slots publish their own seqlock identities immediately (readers
	// rely on them), while the heap-wide invalidation token - which consumers
	// only require to change once per completed API call - is bumped once per
	// touched destination heap after the last block (see
	// HeapVersionCommitSet and PublishSlotIdentity).
	DX12DescriptorHeapShadowUtils::HeapVersionCommitSet commitSet;

	__forceinline void Begin()
	{
		callReadGuard.Acquire();
		podCache = &DX12DescriptorHeapShadowUtils::ThreadPodCache();
		podCache->SyncRetireGeneration();
	}
};

template<bool Detail, bool Counters>
static void FinishCopiedDescriptorCall(DescriptorCopyCallScope &scope)
{
	if constexpr (Counters) {
		static thread_local DescriptorCopyCounterBatch batch;
		batch.Append(scope);
	}
	if (scope.recordMirror)
		scope.readableCopies.Flush<Detail>(scope.sample);
	if (!scope.recordLogical)
		return;
	DX12SubmitWakeTrace::DescriptorPart<Detail> part(scope.sample, DX12SubmitWakeTrace::CpuStage::CopyCommit);
	scope.commitSet.CommitAll();
}

template<bool Detail, bool Counters>
static bool TryCopyCurrentDescriptorSlot(
	DescriptorCopyCallScope &scope, DescriptorHeapRecord *dest, UINT destSlot,
	const DescriptorHeapRecord &source, UINT srcSlot, SIZE_T destHandle,
	const DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *knownSrcChunk = nullptr,
	DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *knownDstChunk = nullptr,
	bool *outDestChanged = nullptr,
	bool *outDeferLiveSet = nullptr,
	bool *outDeferLiveClear = nullptr)
{
	using namespace DX12SubmitWakeTrace;
	using Result = DX12DescriptorSlotArrayUtils::CopyCurrentSlotResult;
	if (outDeferLiveSet)
		*outDeferLiveSet = false;
	if (outDeferLiveClear)
		*outDeferLiveClear = false;
	if constexpr (Counters)
		++scope.directPathCalls;
	DescriptorHeapRecord::StateLocks::SlotIdentity publishedSource;
	UINT64 checkedSourceValueId = 0;
	const bool destKnownEmpty = scope.nativePaletteOnly &&
		dest->liveSlotBits && !dest->HasLiveSlotBit(destSlot);
	const bool destHasIdentity = DX12DescriptorHeapStateUtils::NeedsSlotIdentity(dest);
	const bool srcHasIdentity = DX12DescriptorHeapStateUtils::NeedsSlotIdentity(&source);
	if (scope.reuseVersion && !destKnownEmpty && srcHasIdentity && destHasIdentity) {
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyVersionProbe);
		if (source.stateLocks->ObserveSlotIdentity(srcSlot, &publishedSource)) {
			checkedSourceValueId = publishedSource.valueId;
			DescriptorHeapRecord::StateLocks::SlotIdentity publishedDestination;
			const bool unchanged = checkedSourceValueId ?
				dest->stateLocks->PublishedSlotValueEquals(destSlot, checkedSourceValueId) :
				dest->stateLocks->ObserveSlotIdentity(destSlot, &publishedDestination) &&
					!publishedDestination.valueId;
			if (unchanged) {
				// Reuse the destination before accessing either descriptor record.
				if constexpr (Counters)
					++scope.unchangedCalls;
				return true;
			}
		}
	}
	UINT64 valueId = 0;
	Result result;
	{
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopySlotStore);
		result = DX12DescriptorSlotArrayUtils::CopyChunkedSlotIfChanged(
			dest, destSlot, source, srcSlot, destHandle, &valueId, checkedSourceValueId,
			scope.reuseVersion && !destKnownEmpty && destHasIdentity, scope.recordCbvs, scope.nativePaletteOnly,
			knownSrcChunk, knownDstChunk, outDeferLiveSet, outDeferLiveClear);
	}
	if (result == Result::LockRequired || source.IsMaterialized() || dest->IsMaterialized()) {
		if (outDeferLiveSet && *outDeferLiveSet) {
			DX12DescriptorSlotArrayUtils::IncrementLiveSlots(dest, destSlot);
			*outDeferLiveSet = false;
		}
		if (outDeferLiveClear && *outDeferLiveClear) {
			DX12DescriptorSlotArrayUtils::DecrementLiveSlots(dest, destSlot);
			*outDeferLiveClear = false;
		}
		return false;
	}
	if (result == Result::Changed || result == Result::SourceMissingDestinationErased) {
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyPublish);
		if constexpr (Counters)
			++scope.changedCalls;
		if (destHasIdentity) {
			DX12DescriptorHeapStateUtils::PublishRangeValue(dest, destSlot, valueId);
			if (outDestChanged)
				*outDestChanged = true;
			else
				scope.commitSet.Add(dest);
		}
	} else if constexpr (Counters) {
		++scope.unchangedCalls;
	}
	return true;
}

static bool PaletteRangeHasRecords(const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot, UINT count)
{
	if (!slot.heap || !count)
		return false;
	if (!DX12DescriptorSlotArrayUtils::HasAnyLiveSlotsFast(slot.heap))
		return false;
	if (slot.heap->liveSlotBits)
		return slot.heap->HasAnyLiveSlotBitInRange(slot.slot, count);
	constexpr UINT chunkSlots = DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots;
	if (!slot.heap->IsMaterialized() && count <= chunkSlots - slot.slot % chunkSlots) {
		if (!slot.heap->chunkedSlots.ChunkExists(slot.slot))
			return false;
		if (count != 1)
			return true;
	}
	if (count == 1 && slot.heap->stateLocks &&
		DX12DescriptorHeapStateUtils::NeedsSlotIdentity(slot.heap)) {
		DescriptorHeapRecord::StateLocks::SlotIdentity identity;
		if (slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &identity))
			return identity.valueId != 0;
	}
	return true;
}

// Records one already-expanded block of a descriptor copy: `numDescriptors`
// descriptors from `srcDescriptorRangeStart` to `destDescriptorRangeStart`.
// Everything per-block lives here by construction - the two heap resolutions,
// the activity/materialization verdicts derived from them (a heap can retire or
// materialize while the call is in flight), the chunk cursors, the reverse
// direction (a pointer comparison of this block's own handles) and the per-slot
// work.
template<bool Detail, bool Counters>
static void RecordCopiedDescriptorBlock(
	DescriptorCopyCallScope &scope,
	UINT numDescriptors,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptorRangeStart,
	D3D12_CPU_DESCRIPTOR_HANDLE srcDescriptorRangeStart)
{
	using namespace DX12SubmitWakeTrace;
	const UINT increment = scope.increment;
	if (!increment)
		return;
	if constexpr (Counters)
		scope.copiedDescriptors += numDescriptors;

	auto &source = scope.source;
	auto &destination = scope.destination;
	auto tryReuseHeapSlot = [&](DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot, SIZE_T handle) -> bool {
		const DescriptorHeapRecord *heap = slot.heap;
		if (!heap || handle < heap->cpuStart)
			return false;
		const SIZE_T offset = handle - heap->cpuStart;
		const UINT64 rangeBytes = static_cast<UINT64>(heap->desc.NumDescriptors) * static_cast<UINT64>(increment);
		if (static_cast<UINT64>(offset) >= rangeBytes)
			return false;
		slot.slot = static_cast<UINT>(scope.incrementPow2 ? (offset >> scope.incrementShift) : (offset / increment));
		return true;
	};
	bool destKnown, resolvedBoth;
	{
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyHeapResolve);
		destKnown = tryReuseHeapSlot(destination, destDescriptorRangeStart.ptr) ||
			DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRawHeld(
				*scope.podCache, destDescriptorRangeStart.ptr, scope.heapType, &destination);
		if (!destKnown)
			source = {};
		resolvedBoth = destKnown && (
			tryReuseHeapSlot(source, srcDescriptorRangeStart.ptr) ||
			DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRawHeld(
				*scope.podCache, srcDescriptorRangeStart.ptr, scope.heapType, &source));
	}
	if (auto *readable = destKnown && scope.recordMirror ? destination.heap->readable.get() : nullptr) {
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyMirrorSetup);
		const auto *sourceHeap = resolvedBoth && numDescriptors <= source.heap->desc.NumDescriptors - source.slot
			? source.heap : nullptr;
		// A staging slot may be overwritten or released as soon as the API call returns.
		readable->Write(destination.slot, numDescriptors,
			[&](D3D12_CPU_DESCRIPTOR_HANDLE dest, UINT offset, UINT count, SIZE_T blockBase) {
				scope.readableCopies.Add<Detail>(readable->Device(), dest,
					{srcDescriptorRangeStart.ptr + SIZE_T(offset) * increment}, count, blockBase, increment,
					sourceHeap, scope.sample);
			});
	}
	if (scope.nativePaletteOnly && resolvedBoth) {
		CopyStagingNativeTexture2DSrvRangeRaw(destination, source, numDescriptors);
	}
	if (!scope.recordLogical)
		return;
	if (scope.nativePaletteOnly &&
		(!destKnown || (!PaletteRangeHasRecords(source, numDescriptors) &&
			!PaletteRangeHasRecords(destination, numDescriptors))))
		return;
	// A failed resolve leaves that side at the default nullptr heap, so every
	// heap access below is guarded: the stateLocks test precedes its own
	// dereference, and the materialization flags are only read through a present
	// heap.
	const bool heapsActive = resolvedBoth &&
		source.heap->stateLocks && destination.heap->stateLocks &&
		source.heap->stateLocks->IsActive() &&
		destination.heap->stateLocks->IsActive();
	const bool sourceMaterialized =
		source.heap && source.heap->IsMaterialized();
	const bool destinationMaterialized =
		destination.heap && destination.heap->IsMaterialized();
	// Ordinary Hunting consumes current descriptors. Only capture needs to
	// guard the sparse store against capture-time materialization.
	// Both materialization atomics are read once per block, and the mode gate
	// once per call.
	const bool chunkFast = heapsActive &&
		!sourceMaterialized && !destinationMaterialized && !scope.serializeSlots;
	// Scattered CopyDescriptors commonly expands into single-slot blocks.
	// This path skips the range walk and its chunk-boundary bookkeeping.
	using CompactStore = DX12ChunkedDescriptorStore<NativePaletteBufferRecord>;
	const bool blockDstHasIdentity = DX12DescriptorHeapStateUtils::NeedsSlotIdentity(destination.heap);
	const bool blockDstUseCompact = scope.nativePaletteOnly && chunkFast &&
		destination.heap->gpuStart == 0 &&
		!DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory() &&
		!DX12StageGates::CompleteLogicalViews();
	bool blockDstHasCompact = scope.nativePaletteOnly && chunkFast &&
		destination.heap->hasCompactNativePalette.load(std::memory_order_acquire);
	const bool blockSrcHasCompact = scope.nativePaletteOnly && chunkFast &&
		source.heap->hasCompactNativePalette.load(std::memory_order_acquire);
	if (numDescriptors == 1 && chunkFast) {
		if (scope.nativePaletteOnly && source.heap->liveSlotBits &&
				!source.heap->HasLiveSlotBit(source.slot)) {
			bool erased = false;
			if (blockDstHasCompact && destination.heap->ClearCompactNativePaletteSlot(destination.slot)) {
				DX12DescriptorSlotArrayUtils::DecrementLiveSlots(destination.heap, destination.slot);
				erased = true;
			}
			auto *dstChunkPtr = destination.heap->chunkedSlots.ChunkForSlot(destination.slot);
			if (dstChunkPtr && DX12DescriptorSlotArrayUtils::EraseCurrentRecord(
					destination.heap, destination.slot, true, dstChunkPtr))
				erased = true;
			if (erased) {
				if (blockDstHasIdentity) {
					DX12DescriptorHeapStateUtils::PublishRangeValue(destination.heap, destination.slot, 0);
					scope.commitSet.Add(destination.heap);
				}
				if constexpr (Counters)
					++scope.changedCalls;
			}
			if (dstChunkPtr || blockDstHasCompact)
				return;
		} else if (blockSrcHasCompact) {
			CompactStore::PackedSlot copied{};
			if (source.heap->TryReadCompactNativePaletteLockFree(source.slot, &copied)) {
				if (blockDstUseCompact) {
					if (auto *dstCompactChunk = destination.heap->EnsureCompactNativePaletteChunk(destination.slot)) {
						const uint32_t dOff = destination.slot & (CompactStore::ChunkSlots - 1);
						CompactStore::WritePackedSlot(dstCompactChunk->slots[dOff], copied);
						if (auto *legacyDstChunk = destination.heap->chunkedSlots.ChunkForSlot(destination.slot)) {
							const uint32_t lOff = destination.slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
							if (destination.heap->hasStaticReplacement.load(std::memory_order_acquire) &&
								legacyDstChunk->values[lOff].staticReplacement)
								legacyDstChunk->values[lOff].staticReplacement.reset();
							legacyDstChunk->occupied[lOff] = 0;
						}
						if (!blockDstHasCompact)
							destination.heap->hasCompactNativePalette.store(true, std::memory_order_release);
						DX12DescriptorSlotArrayUtils::IncrementLiveSlots(destination.heap, destination.slot);
						if constexpr (Counters)
							++scope.changedCalls;
						return;
					}
				} else if (auto *dstChunkPtr = destination.heap->chunkedSlots.ChunkForSlot(destination.slot)) {
					const bool dstKnownEmpty = destination.heap->liveSlotBits &&
						!destination.heap->HasLiveSlotBit(destination.slot);
					if (scope.reuseVersion && !dstKnownEmpty && blockDstHasIdentity &&
						destination.heap->stateLocks->PublishedSlotValueEquals(destination.slot, copied.valueId)) {
						if constexpr (Counters)
							++scope.unchangedCalls;
						return;
					}
					const uint32_t dOff = destination.slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
					if (blockDstHasCompact)
						destination.heap->ClearCompactNativePaletteSlot(destination.slot);
					if (destination.heap->hasStaticReplacement.load(std::memory_order_acquire) &&
						dstChunkPtr->values[dOff].staticReplacement)
						dstChunkPtr->values[dOff].staticReplacement.reset();
					CompactStore::WriteToRecordFast(
						&dstChunkPtr->values[dOff], copied, destDescriptorRangeStart.ptr);
					if (!dstChunkPtr->occupied[dOff]) {
						dstChunkPtr->occupied[dOff] = 1;
						DX12DescriptorSlotArrayUtils::IncrementLiveSlots(destination.heap, destination.slot);
					}
					if (blockDstHasIdentity) {
						DX12DescriptorHeapStateUtils::PublishRangeValue(destination.heap, destination.slot, copied.valueId);
						scope.commitSet.Add(destination.heap);
					}
					if constexpr (Counters)
						++scope.changedCalls;
					return;
				}
			}
			const auto *srcChunkPtr = source.heap->chunkedSlots.ChunkForSlot(source.slot);
			auto *dstChunkPtr = destination.heap->chunkedSlots.ChunkForSlot(destination.slot);
			if (blockDstHasCompact && destination.heap->ClearCompactNativePaletteSlot(destination.slot)) {
				const uint32_t dOff = destination.slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
				if (!dstChunkPtr || !dstChunkPtr->occupied[dOff])
					DX12DescriptorSlotArrayUtils::DecrementLiveSlots(destination.heap, destination.slot);
			}
			if (srcChunkPtr && dstChunkPtr &&
				TryCopyCurrentDescriptorSlot<Detail, Counters>(scope, destination.heap, destination.slot,
					*source.heap, source.slot, destDescriptorRangeStart.ptr, srcChunkPtr, dstChunkPtr)) {
				return;
			}
		} else {
			const auto *srcChunkPtr = source.heap->chunkedSlots.ChunkForSlot(source.slot);
			auto *dstChunkPtr = destination.heap->chunkedSlots.ChunkForSlot(destination.slot);
			if (blockDstHasCompact && destination.heap->ClearCompactNativePaletteSlot(destination.slot)) {
				const uint32_t dOff = destination.slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
				if (!dstChunkPtr || !dstChunkPtr->occupied[dOff])
					DX12DescriptorSlotArrayUtils::DecrementLiveSlots(destination.heap, destination.slot);
			}
			if (srcChunkPtr && dstChunkPtr &&
				TryCopyCurrentDescriptorSlot<Detail, Counters>(scope, destination.heap, destination.slot,
					*source.heap, source.slot, destDescriptorRangeStart.ptr, srcChunkPtr, dstChunkPtr)) {
				return;
			}
		}
	}
	const bool reverse = destDescriptorRangeStart.ptr > srcDescriptorRangeStart.ptr;
	// Chunk pointers are cached per 4096-slot chunk boundary and forwarded
	// directly to CopyChunkedSlotIfChanged / EraseCurrentRecord so each slot
	// avoids redundant ChunkExists + ChunkForSlot atomic lookups.
	constexpr UINT kChunkSlots = DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots;
	constexpr UINT kCompactChunkSlots = CompactStore::ChunkSlots;
	constexpr uint32_t kCompactChunkMask = kCompactChunkSlots - 1;
	UINT curSrcChunk = UINT_MAX;
	UINT curDstChunk = UINT_MAX;
	const DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *curSrcChunkPtr = nullptr;
	DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *curDstChunkPtr = nullptr;
	UINT curSrcCompactChunk = UINT_MAX;
	UINT curDstCompactChunk = UINT_MAX;
	const CompactStore::Chunk *curSrcCompactChunkPtr = nullptr;
	CompactStore::Chunk *curDstCompactChunkPtr = nullptr;
	// Seeded with this block's own sample above: re-reading it at the first
	// chunk boundary would only repeat a load taken a few instructions earlier,
	// and only the chunk fast path - which already proved both heaps resolved -
	// consults the flag at all.
	bool curDstMaterialized = destinationMaterialized;
	bool blockDestChanged = false;
	// Block-level split of the locked fallback: Rm.DescCopyLockedPath counts
	// slots, while the per-block setup above only repeats once per block, so the
	// number that decides whether hoisting it pays off is how many blocks
	// needed the locked path at all.
	bool blockTookLockedPath = false;
	for (UINT n = 0; n < numDescriptors; ++n) {
		const UINT i = reverse ? numDescriptors - n - 1 : n;
		const SIZE_T srcHandle = srcDescriptorRangeStart.ptr +
			static_cast<SIZE_T>(i) * increment;
		const SIZE_T destHandle = destDescriptorRangeStart.ptr +
			static_cast<SIZE_T>(i) * increment;
		const UINT srcSlot = source.slot + i;
		const UINT dstSlot = destination.slot + i;
		bool srcLiveForPalette = true;
		if (scope.nativePaletteOnly && chunkFast) {
			srcLiveForPalette = !source.heap->liveSlotBits || source.heap->HasLiveSlotBit(srcSlot);
			const bool dstLive = !destination.heap->liveSlotBits || destination.heap->HasLiveSlotBit(dstSlot);
			if (!srcLiveForPalette && !dstLive)
				continue;
		}
		if (blockSrcHasCompact && srcLiveForPalette) {
			const UINT scIdx = srcSlot / kCompactChunkSlots;
			if (scIdx != curSrcCompactChunk) {
				curSrcCompactChunk = scIdx;
				curSrcCompactChunkPtr = source.heap->compactNativePaletteSlots.ChunkForSlot(srcSlot);
			}
		}
		if (blockDstHasCompact || (blockDstUseCompact && srcLiveForPalette && curSrcCompactChunkPtr)) {
			const UINT dcIdx = dstSlot / kCompactChunkSlots;
			if (dcIdx != curDstCompactChunk || (blockDstUseCompact && srcLiveForPalette && curSrcCompactChunkPtr && !curDstCompactChunkPtr)) {
				curDstCompactChunk = dcIdx;
				curDstCompactChunkPtr = (blockDstUseCompact && srcLiveForPalette && curSrcCompactChunkPtr)
					? destination.heap->EnsureCompactNativePaletteChunk(dstSlot)
					: destination.heap->compactNativePaletteSlots.ChunkForSlot(dstSlot);
			}
		}
		const UINT srcChunk = srcSlot / kChunkSlots;
		const UINT dstChunk = dstSlot / kChunkSlots;
		if (srcLiveForPalette && srcChunk != curSrcChunk) {
			curSrcChunk = srcChunk;
			curSrcChunkPtr = chunkFast ?
				source.heap->chunkedSlots.ChunkForSlot(srcSlot) : nullptr;
		}
		if (dstChunk != curDstChunk) {
			// Past the first boundary this must be a fresh read: a hunt/dump
			// materialization can land on the destination while this call is in
			// flight, and the dense adapter is then authoritative, so the
			// remaining slots must take the locked path. The chunkFast gate also
			// keeps the failed-resolve case (nullptr heap) out of the
			// dereference.
			if (curDstChunk != UINT_MAX)
				curDstMaterialized = chunkFast &&
					destination.heap->IsMaterialized();
			curDstChunk = dstChunk;
			curDstChunkPtr = chunkFast ?
				destination.heap->chunkedSlots.ChunkForSlot(dstSlot) : nullptr;
		}
		if (!srcLiveForPalette && chunkFast && !curDstMaterialized) {
			bool erased = false;
			if (curDstCompactChunkPtr && CompactStore::EraseSlot(curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask])) {
				DX12DescriptorSlotArrayUtils::DecrementLiveSlots(destination.heap, dstSlot);
				erased = true;
			}
			if (curDstChunkPtr && DX12DescriptorSlotArrayUtils::EraseCurrentRecord(
					destination.heap, dstSlot, true, curDstChunkPtr))
				erased = true;
			if (erased) {
				if (blockDstHasIdentity) {
					DX12DescriptorHeapStateUtils::PublishRangeValue(destination.heap, dstSlot, 0);
					blockDestChanged = true;
				}
				if constexpr (Counters)
					++scope.changedCalls;
			}
			continue;
		}
		if (blockSrcHasCompact && curSrcCompactChunkPtr && chunkFast && !curDstMaterialized) {
			CompactStore::PackedSlot copied{};
			if (CompactStore::ReadSlotPackedLockFree(curSrcCompactChunkPtr->slots[srcSlot & kCompactChunkMask], &copied)) {
				if (blockDstUseCompact && curDstCompactChunkPtr) {
					CompactStore::WritePackedSlot(curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask], copied);
					if (curDstChunkPtr) {
						const uint32_t lOff = dstSlot & (kChunkSlots - 1);
						if (destination.heap->hasStaticReplacement.load(std::memory_order_acquire) &&
							curDstChunkPtr->values[lOff].staticReplacement)
							curDstChunkPtr->values[lOff].staticReplacement.reset();
						curDstChunkPtr->occupied[lOff] = 0;
					}
					if (!blockDstHasCompact) {
						destination.heap->hasCompactNativePalette.store(true, std::memory_order_release);
						blockDstHasCompact = true;
					}
					DX12DescriptorSlotArrayUtils::IncrementLiveSlots(destination.heap, dstSlot);
					if constexpr (Counters)
						++scope.changedCalls;
					continue;
				}
				if (curDstChunkPtr) {
					const bool dstKnownEmpty = destination.heap->liveSlotBits &&
						!destination.heap->HasLiveSlotBit(dstSlot);
					if (scope.reuseVersion && !dstKnownEmpty && blockDstHasIdentity &&
						destination.heap->stateLocks->PublishedSlotValueEquals(dstSlot, copied.valueId)) {
						if constexpr (Counters)
							++scope.unchangedCalls;
						continue;
					}
					const uint32_t dOff = dstSlot & (kChunkSlots - 1);
					if (curDstCompactChunkPtr)
						CompactStore::EraseSlot(curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask]);
					if (destination.heap->hasStaticReplacement.load(std::memory_order_acquire) &&
						curDstChunkPtr->values[dOff].staticReplacement)
						curDstChunkPtr->values[dOff].staticReplacement.reset();
					CompactStore::WriteToRecordFast(&curDstChunkPtr->values[dOff], copied, destHandle);
					if (!curDstChunkPtr->occupied[dOff]) {
						curDstChunkPtr->occupied[dOff] = 1;
						DX12DescriptorSlotArrayUtils::IncrementLiveSlots(destination.heap, dstSlot);
					}
					if (blockDstHasIdentity) {
						DX12DescriptorHeapStateUtils::PublishRangeValue(destination.heap, dstSlot, copied.valueId);
						blockDestChanged = true;
					}
					if constexpr (Counters)
						++scope.changedCalls;
					continue;
				}
			}
		}
		if (blockDstHasCompact && curDstCompactChunkPtr && !curDstMaterialized &&
			CompactStore::EraseSlot(curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask])) {
			if (!curDstChunkPtr || !curDstChunkPtr->occupied[dstSlot & (kChunkSlots - 1)])
				DX12DescriptorSlotArrayUtils::DecrementLiveSlots(destination.heap, dstSlot);
		}
		const bool directCopy = chunkFast && curSrcChunkPtr && curDstChunkPtr && !curDstMaterialized;
		if (directCopy && TryCopyCurrentDescriptorSlot<Detail, Counters>(
				scope, destination.heap, dstSlot, *source.heap, srcSlot, destHandle,
				curSrcChunkPtr, curDstChunkPtr, &blockDestChanged))
			continue;
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyFallback);
		DescriptorRecord record;
		if (scope.nativePaletteOnly) {
			if (source.heap && DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(srcHandle, scope.heapType, &record))
				DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(destHandle, std::move(record));
			else if (PaletteRangeHasRecords({destination.heap, destination.heapIndex, dstSlot}, 1))
				DX12DescriptorHeapShadowUtils::EraseDescriptor(destHandle);
			continue;
		}
		if constexpr (Counters) {
			++scope.lockedPathCalls;
			blockTookLockedPath = true;
		}
		if (!DX12DescriptorHeapShadowUtils::FindLatestDescriptor(srcHandle, &record) ||
			(!scope.recordCbvs && record.kindId == DescriptorKind::CBV_ID)) {
			DX12DescriptorHeapShadowUtils::EraseDescriptor(destHandle);
			continue;
		}
		record.cpuHandle = destHandle;
		if (!DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(
				destHandle, std::move(record))) {
			// Global exclusive lock + map insert + a global CAS loop: counted
			// separately because a single fallback here costs more than the rest
			// of the call together.
			if constexpr (Counters)
				++scope.ledgerFallbackCalls;
			DX12DescriptorHeapShadowUtils::WriteToCpuLedger(std::move(record));
		}
	}
	if (blockDestChanged)
		scope.commitSet.Add(destination.heap);
	if constexpr (Counters) {
		if (blockTookLockedPath)
			++scope.lockedBlocks;
	}
	// The commit set spans the whole API call, not this block: the caller
	// commits after its last block.
}

// Coalesced fast path for the dominant CopyDescriptors shape: one contiguous
// destination range (numDestDescriptorRanges == 1 or contiguous dest starts)
// populated from multiple scattered source ranges. Resolves the destination
// heap ONCE, writes readable mirror blocks/tags ONCE per block boundary,
// hoists destination active/materialized/bitset/chunk state across all slots,
// commits bitset masks at most ONCE per 64-slot word, and adds the destination
// heap to commitSet at most ONCE.
template<bool Detail, bool Counters>
static bool TryRecordCopiedDescriptorsContiguousDest(
	DescriptorCopyCallScope &scope,
	D3D12_CPU_DESCRIPTOR_HANDLE destBaseHandle,
	UINT totalDestCount,
	UINT numSrcDescriptorRanges,
	const D3D12_CPU_DESCRIPTOR_HANDLE *srcDescriptorRangeStarts,
	const UINT *srcDescriptorRangeSizes)
{
	using namespace DX12SubmitWakeTrace;
	using TexStore = DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>;
	const UINT increment = scope.increment;
	if (!increment || !totalDestCount)
		return true;

	bool destKnown;
	{
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyHeapResolve);
		destKnown = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRawHeld(
			*scope.podCache, destBaseHandle.ptr, scope.heapType, &scope.destination);
	}
	if (!destKnown || !scope.destination.heap ||
		totalDestCount > scope.destination.heap->desc.NumDescriptors - scope.destination.slot)
		return false;

	DescriptorHeapRecord *const destHeap = scope.destination.heap;
	const UINT destBaseSlot = scope.destination.slot;
	auto &source = scope.source;

	DX12CpuDescriptorPages *const readable = scope.recordMirror ? destHeap->readable.get() : nullptr;
	DX12CpuDescriptorPages::ShadowBlockView shadowView{};
	bool directMirrorDone = false;
	if (readable) {
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyMirrorSetup);
		shadowView = readable->PrepareShadowBlock(destBaseSlot);
		if (destBaseSlot >= shadowView.blockStartSlot &&
			destBaseSlot < shadowView.blockEndSlot &&
			totalDestCount <= shadowView.blockEndSlot - destBaseSlot) {
			const UINT inBlock = destBaseSlot - shadowView.blockStartSlot;
			if (shadowView.base && readable->Device()) {
				const D3D12_CPU_DESCRIPTOR_HANDLE mirrorDest{
					shadowView.base + static_cast<SIZE_T>(inBlock) * increment};
				DescriptorPart<Detail> driverPart(scope.sample, CpuStage::CopyMirrorDriver);
				readable->Device()->CopyDescriptors(
					1, &mirrorDest, &totalDestCount,
					numSrcDescriptorRanges, srcDescriptorRangeStarts, srcDescriptorRangeSizes,
					D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			}
			readable->MarkShadowTags(shadowView.tags, inBlock, totalDestCount, shadowView.base);
			directMirrorDone = true;
		}
	}

	// Hoisted nativeTexture2DSrvs destination & source state across all source ranges.
	constexpr UINT kTexChunkSlots = TexStore::ChunkSlots;
	constexpr uint32_t kTexChunkMask = kTexChunkSlots - 1;
	const bool includeCbv = scope.nativePaletteOnly &&
		NeedsNativeCbvTracking(DX12StageGates::effective.load(std::memory_order_relaxed));
	const uint8_t srcTexMaskByte = includeCbv ? 0x03u : DescriptorHeapRecord::kNativeSlotTex2DSrv;
	const uint64_t srcTexMask64 = includeCbv ? 0x0303030303030303ull : 0x0101010101010101ull;
	bool dstHasTex2D = scope.nativePaletteOnly &&
		destHeap->hasNativeTexture2DSrvs.load(std::memory_order_acquire);
	const bool dstAnyTex2D = dstHasTex2D &&
		destHeap->HasAnyNativeSlotInRange(destBaseSlot, totalDestCount, true);
	auto *dstTexBytes = dstHasTex2D ? destHeap->nativeTex2DSrvBits.load(std::memory_order_acquire) : nullptr;
	UINT dstTexByteCount = dstTexBytes ? destHeap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;
	UINT curDstTexChunkIdx = UINT_MAX;
	TexStore::Chunk *curDstTexChunk = nullptr;
	bool dstTexWritten = false;

	const DescriptorHeapRecord *curSrcTexHeap = nullptr;
	bool curSrcTexHeapHas = false;
	const std::atomic<uint8_t> *curSrcTexBytes = nullptr;
	UINT curSrcTexByteCount = 0;
	UINT curSrcTexChunkIdx = UINT_MAX;
	const TexStore::Chunk *curSrcTexChunk = nullptr;

	// Hoisted logical descriptor destination & source state across all source ranges.
	using CompactStore = DX12ChunkedDescriptorStore<NativePaletteBufferRecord>;
	constexpr UINT kSlotChunkSlots =
		DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots;
	constexpr uint32_t kSlotChunkMask = kSlotChunkSlots - 1;
	constexpr UINT kCompactChunkSlots = CompactStore::ChunkSlots;
	constexpr uint32_t kCompactChunkMask = kCompactChunkSlots - 1;
	const bool destActive = destHeap->stateLocks && destHeap->stateLocks->IsActive();
	bool destMaterialized = destHeap->IsMaterialized();
	const bool destHasIdentity = DX12DescriptorHeapStateUtils::NeedsSlotIdentity(destHeap);
	const bool destUseCompact = scope.nativePaletteOnly && destHeap->gpuStart == 0 &&
		destActive && !destMaterialized && !scope.serializeSlots &&
		!DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory() &&
		!DX12StageGates::CompleteLogicalViews();
	bool dstHasCompact = scope.nativePaletteOnly &&
		destHeap->hasCompactNativePalette.load(std::memory_order_acquire);
	UINT curDstCompactChunkIdx = UINT_MAX;
	CompactStore::Chunk *curDstCompactChunkPtr = nullptr;
	const bool destAnyPalette = !scope.nativePaletteOnly ||
		PaletteRangeHasRecords(scope.destination, totalDestCount);
	const bool destFastEraseAllowed =
		!DX12ResourceTrackingPolicyUtils::NeedsFullDescriptorHistory() &&
		!destHeap->hasStaticReplacement.load(std::memory_order_acquire);
	auto *const dstLiveBytes = destHeap->liveSlotBits.get();
	const UINT dstLiveByteCount = destHeap->liveSlotByteCount;
	bool anyLiveSet = false;
	UINT curDstChunkIdx = UINT_MAX;
	DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *curDstChunkPtr = nullptr;
	bool destChanged = false;

	const DescriptorHeapRecord *curSrcLiveHeap = nullptr;
	const std::atomic<uint8_t> *curSrcLiveBytes = nullptr;
	UINT curSrcLiveByteCount = 0;
	UINT curSrcChunkIdx = UINT_MAX;
	const DX12ChunkedDescriptorStore<DescriptorRecord>::Chunk *curSrcChunkPtr = nullptr;
	bool curSrcHasCompact = false;
	UINT curSrcCompactChunkIdx = UINT_MAX;
	const CompactStore::Chunk *curSrcCompactChunkPtr = nullptr;

	auto setDstLiveByte = [&](UINT dSlot) {
		if (dstLiveBytes && dSlot < dstLiveByteCount) {
			if (dstLiveBytes[dSlot].load(std::memory_order_relaxed) == 0)
				dstLiveBytes[dSlot].store(1, std::memory_order_release);
			if (!anyLiveSet) {
				anyLiveSet = true;
				auto flag = std::atomic_ref<LONG>(*const_cast<LONG *>(&destHeap->hasEverHadLiveSlot));
				if (flag.load(std::memory_order_relaxed) == 0)
					flag.store(1, std::memory_order_release);
			}
		} else {
			DX12DescriptorSlotArrayUtils::IncrementLiveSlots(destHeap, dSlot);
		}
	};
	auto clearDstLiveByte = [&](UINT dSlot) {
		if (dstLiveBytes && dSlot < dstLiveByteCount) {
			if (dstLiveBytes[dSlot].load(std::memory_order_relaxed) != 0)
				dstLiveBytes[dSlot].store(0, std::memory_order_release);
		} else {
			DX12DescriptorSlotArrayUtils::DecrementLiveSlots(destHeap, dSlot);
		}
	};

	auto tryReuseSourceHeap = [&](SIZE_T handle) -> bool {
		const DescriptorHeapRecord *heap = source.heap;
		if (!heap || handle < heap->cpuStart)
			return false;
		const SIZE_T offset = handle - heap->cpuStart;
		const UINT64 rangeBytes = static_cast<UINT64>(heap->desc.NumDescriptors) * static_cast<UINT64>(increment);
		if (static_cast<UINT64>(offset) >= rangeBytes)
			return false;
		source.slot = static_cast<UINT>(
			scope.incrementPow2 ? (offset >> scope.incrementShift) : (offset / increment));
		return true;
	};

	UINT destOffset = 0;
	for (UINT srcRange = 0; srcRange < numSrcDescriptorRanges && destOffset < totalDestCount; ++srcRange) {
		const UINT rawSize = srcDescriptorRangeSizes ? srcDescriptorRangeSizes[srcRange] : 1u;
		if (!rawSize)
			continue;
		const UINT subCount = (std::min)(rawSize, totalDestCount - destOffset);
		const D3D12_CPU_DESCRIPTOR_HANDLE srcStart = srcDescriptorRangeStarts[srcRange];
		const UINT curDestSlot = destBaseSlot + destOffset;
		const SIZE_T curDestHandle = destBaseHandle.ptr + static_cast<SIZE_T>(destOffset) * increment;
		if (curDestHandle == srcStart.ptr) {
			if constexpr (Counters)
				++scope.skippedBlocks;
			destOffset += subCount;
			continue;
		}
		if constexpr (Counters) {
			scope.copiedDescriptors += subCount;
			++scope.copiedBlocks;
		}

		bool srcKnown;
		{
			DescriptorPart<Detail> part(scope.sample, CpuStage::CopyHeapResolve);
			srcKnown = tryReuseSourceHeap(srcStart.ptr) ||
				DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRawHeld(
					*scope.podCache, srcStart.ptr, scope.heapType, &source);
		}

		if (readable && !directMirrorDone) {
			DescriptorPart<Detail> part(scope.sample, CpuStage::CopyMirrorSetup);
			const auto *srcHeapForMirror =
				srcKnown && subCount <= source.heap->desc.NumDescriptors - source.slot
					? source.heap : nullptr;
			UINT mOff = 0;
			while (mOff < subCount) {
				const UINT s = curDestSlot + mOff;
				if (s < shadowView.blockStartSlot || s >= shadowView.blockEndSlot)
					shadowView = readable->PrepareShadowBlock(s);
				const UINT chunk = (std::min)(subCount - mOff, shadowView.blockEndSlot - s);
				const UINT inBlock = s - shadowView.blockStartSlot;
				if (shadowView.base) {
					scope.readableCopies.Add<Detail>(readable->Device(),
						{shadowView.base + static_cast<SIZE_T>(inBlock) * increment},
						{srcStart.ptr + static_cast<SIZE_T>(mOff) * increment},
						chunk, shadowView.base, increment, srcHeapForMirror, scope.sample);
				}
				readable->MarkShadowTags(shadowView.tags, inBlock, chunk, shadowView.base);
				mOff += chunk;
			}
		}

		if (scope.nativePaletteOnly && srcKnown && destActive &&
			source.heap->stateLocks && source.heap->stateLocks->IsActive()) {
			const bool selfCopyTex = (source.heap == destHeap);
			if (selfCopyTex) {
				curSrcTexHeap = source.heap;
				curSrcTexHeapHas = source.heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire) || dstTexWritten;
				curSrcTexBytes = curSrcTexHeapHas ? source.heap->nativeTex2DSrvBits.load(std::memory_order_acquire) : nullptr;
				curSrcTexByteCount = curSrcTexBytes ? source.heap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;
				curSrcTexChunkIdx = UINT_MAX;
				curSrcTexChunk = nullptr;
			} else if (source.heap != curSrcTexHeap) {
				curSrcTexHeap = source.heap;
				curSrcTexHeapHas = source.heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire);
				curSrcTexBytes = curSrcTexHeapHas ? source.heap->nativeTex2DSrvBits.load(std::memory_order_acquire) : nullptr;
				curSrcTexByteCount = curSrcTexBytes ? source.heap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;
				curSrcTexChunkIdx = UINT_MAX;
				curSrcTexChunk = nullptr;
			}
			if (curSrcTexHeapHas || dstAnyTex2D) {
				const UINT maxSrc = source.slot < source.heap->desc.NumDescriptors
					? source.heap->desc.NumDescriptors - source.slot : 0;
				const UINT nTex = (std::min)(subCount, maxSrc);
				const bool runTexLoop = nTex <= 8u ||
					(curSrcTexHeapHas && source.heap->HasAnyNativeSlotInRange(source.slot, nTex, includeCbv)) || dstAnyTex2D;
				if (runTexLoop) {
					auto copyTexSlot = [&](UINT sSlot, UINT dSlot, bool sBit, bool dBit) {
						TexStore::PackedSlot copied{};
						bool hasSrc = false;
						if (sBit) {
							const UINT sChunkIdx = sSlot / kTexChunkSlots;
							if (sChunkIdx != curSrcTexChunkIdx) {
								curSrcTexChunkIdx = sChunkIdx;
								curSrcTexChunk = source.heap->nativeTexture2DSrvs.ChunkForSlot(sSlot);
							}
							hasSrc = curSrcTexChunk &&
								TexStore::ReadSlotPackedLockFree(curSrcTexChunk->slots[sSlot & kTexChunkMask], &copied);
							if (hasSrc && !includeCbv && (copied.flagsAndOccupied & TexStore::kFlagIsCbv))
								hasSrc = false;
						}
						if (hasSrc) {
							const UINT dChunkIdx = dSlot / kTexChunkSlots;
							if (dChunkIdx != curDstTexChunkIdx || !curDstTexChunk) {
								curDstTexChunkIdx = dChunkIdx;
								curDstTexChunk = destHeap->nativeTexture2DSrvs.EnsureChunkForSlot(dSlot);
							}
							if (curDstTexChunk) {
								TexStore::WritePackedSlot(curDstTexChunk->slots[dSlot & kTexChunkMask], copied);
								if (!dstTexBytes) {
									dstTexBytes = destHeap->EnsureNativeTex2DSrvBits();
									dstTexByteCount = dstTexBytes ? destHeap->nativeTex2DSrvByteCount.load(std::memory_order_relaxed) : 0;
								}
								const uint8_t dstKind = (copied.flagsAndOccupied & TexStore::kFlagIsCbv)
									? DescriptorHeapRecord::kNativeSlotCbv
									: DescriptorHeapRecord::kNativeSlotTex2DSrv;
								if (dstTexBytes && dSlot < dstTexByteCount &&
									dstTexBytes[dSlot].load(std::memory_order_relaxed) != dstKind)
									dstTexBytes[dSlot].store(dstKind, std::memory_order_release);
								dstTexWritten = true;
							}
						} else if (dBit) {
							const UINT dChunkIdx = dSlot / kTexChunkSlots;
							if (dChunkIdx != curDstTexChunkIdx) {
								curDstTexChunkIdx = dChunkIdx;
								curDstTexChunk = destHeap->nativeTexture2DSrvs.ChunkForSlot(dSlot);
							}
							if (curDstTexChunk)
								TexStore::EraseSlot(curDstTexChunk->slots[dSlot & kTexChunkMask]);
							if (dstTexBytes && dSlot < dstTexByteCount &&
								dstTexBytes[dSlot].load(std::memory_order_relaxed) != 0)
								dstTexBytes[dSlot].store(0, std::memory_order_release);
						}
					};
					const bool reverseTex = (selfCopyTex &&
						curDestSlot > source.slot && curDestSlot < source.slot + nTex);
					for (UINT step = 0; step < nTex; ++step) {
						const UINT i = reverseTex ? (nTex - 1u - step) : step;
						const UINT sSlot = source.slot + i;
						const UINT dSlot = curDestSlot + i;
						if (!reverseTex && i + 8u <= nTex &&
							(!curSrcTexBytes || sSlot + 8u <= curSrcTexByteCount) &&
							(!dstAnyTex2D || !dstTexBytes || dSlot + 8u <= dstTexByteCount)) {
							uint64_t s8 = 0;
							uint64_t d8 = 0;
							if (curSrcTexBytes) {
								std::memcpy(&s8, curSrcTexBytes + sSlot, 8);
								s8 &= srcTexMask64;
							}
							if (dstAnyTex2D && dstTexBytes)
								std::memcpy(&d8, dstTexBytes + dSlot, 8);
							uint64_t combined = s8 | d8;
							if (combined != 0) {
								std::atomic_thread_fence(std::memory_order_acquire);
								do {
									const UINT lane = static_cast<UINT>(std::countr_zero(combined) >> 3);
									const UINT laneShift = lane << 3;
									const bool sBit = ((s8 >> laneShift) & 0xFFu) != 0;
									const bool dBit = ((d8 >> laneShift) & 0xFFu) != 0;
									combined &= ~(0xFFull << laneShift);
									copyTexSlot(sSlot + lane, dSlot + lane, sBit, dBit);
								} while (combined != 0);
							}
							step += 7u;
							continue;
						}
						const bool sBit = curSrcTexBytes && sSlot < curSrcTexByteCount &&
							(curSrcTexBytes[sSlot].load(std::memory_order_acquire) & srcTexMaskByte) != 0;
						const bool dBit = dstAnyTex2D && dstTexBytes && dSlot < dstTexByteCount &&
							dstTexBytes[dSlot].load(std::memory_order_acquire) != 0;
						if (!sBit && !dBit)
							continue;
						copyTexSlot(sSlot, dSlot, sBit, dBit);
					}
				}
			}
		}

		if (!scope.recordLogical) {
			destOffset += subCount;
			continue;
		}
		if (scope.nativePaletteOnly && !destAnyPalette &&
			(!srcKnown || !PaletteRangeHasRecords(source, subCount))) {
			destOffset += subCount;
			continue;
		}

		const bool srcActive = srcKnown && source.heap->stateLocks && source.heap->stateLocks->IsActive();
		const bool srcMaterialized = srcKnown && source.heap->IsMaterialized();
		const bool chunkFast = destActive && srcActive &&
			!srcMaterialized && !destMaterialized && !scope.serializeSlots;
		const bool selfCopyPalette = (srcKnown && source.heap == destHeap);
		if (selfCopyPalette) {
			curSrcLiveHeap = source.heap;
			curSrcLiveBytes = source.heap->liveSlotBits ? source.heap->liveSlotBits.get() : nullptr;
			curSrcLiveByteCount = source.heap->liveSlotByteCount;
			curSrcChunkIdx = UINT_MAX;
			curSrcChunkPtr = nullptr;
			curSrcHasCompact = scope.nativePaletteOnly &&
				(dstHasCompact || source.heap->hasCompactNativePalette.load(std::memory_order_acquire));
			curSrcCompactChunkIdx = UINT_MAX;
			curSrcCompactChunkPtr = nullptr;
		} else if (srcKnown && source.heap != curSrcLiveHeap) {
			curSrcLiveHeap = source.heap;
			curSrcLiveBytes = source.heap->liveSlotBits ? source.heap->liveSlotBits.get() : nullptr;
			curSrcLiveByteCount = source.heap->liveSlotByteCount;
			curSrcChunkIdx = UINT_MAX;
			curSrcChunkPtr = nullptr;
			curSrcHasCompact = scope.nativePaletteOnly &&
				source.heap->hasCompactNativePalette.load(std::memory_order_acquire);
			curSrcCompactChunkIdx = UINT_MAX;
			curSrcCompactChunkPtr = nullptr;
		} else if (!srcKnown) {
			curSrcLiveHeap = nullptr;
			curSrcLiveBytes = nullptr;
			curSrcLiveByteCount = 0;
			curSrcChunkIdx = UINT_MAX;
			curSrcChunkPtr = nullptr;
			curSrcHasCompact = false;
			curSrcCompactChunkIdx = UINT_MAX;
			curSrcCompactChunkPtr = nullptr;
		}
		const bool reverse = (curDestHandle > srcStart.ptr && selfCopyPalette);
		bool blockTookLockedPath = false;

		auto processPaletteSlot = [&](UINT i, bool srcLiveForPalette, bool dstLive) {
			const UINT dstSlot = curDestSlot + i;
			const UINT srcSlot = source.slot + i;
			if (chunkFast) {
				const UINT dstChunk = dstSlot / kSlotChunkSlots;
				if (dstChunk != curDstChunkIdx || (!curDstChunkPtr && !destUseCompact)) {
					if (curDstChunkIdx != UINT_MAX && dstChunk != curDstChunkIdx)
						destMaterialized = destHeap->IsMaterialized();
					curDstChunkIdx = dstChunk;
					curDstChunkPtr = !destMaterialized
						? destHeap->chunkedSlots.ChunkForSlot(dstSlot) : nullptr;
				}
				if (srcLiveForPalette) {
					if (curSrcHasCompact) {
						const UINT scIdx = srcSlot / kCompactChunkSlots;
						if (scIdx != curSrcCompactChunkIdx) {
							curSrcCompactChunkIdx = scIdx;
							curSrcCompactChunkPtr = source.heap->compactNativePaletteSlots.ChunkForSlot(srcSlot);
						}
					}
					const UINT srcChunk = srcSlot / kSlotChunkSlots;
					if (srcChunk != curSrcChunkIdx) {
						curSrcChunkIdx = srcChunk;
						curSrcChunkPtr = source.heap->chunkedSlots.ChunkForSlot(srcSlot);
					}
				}
				if (dstHasCompact || (destUseCompact && srcLiveForPalette && curSrcCompactChunkPtr)) {
					const UINT dcIdx = dstSlot / kCompactChunkSlots;
					if (dcIdx != curDstCompactChunkIdx || (destUseCompact && srcLiveForPalette && curSrcCompactChunkPtr && !curDstCompactChunkPtr)) {
						curDstCompactChunkIdx = dcIdx;
						curDstCompactChunkPtr = (destUseCompact && srcLiveForPalette && curSrcCompactChunkPtr && !destMaterialized)
							? destHeap->EnsureCompactNativePaletteChunk(dstSlot)
							: destHeap->compactNativePaletteSlots.ChunkForSlot(dstSlot);
					}
				}
			}
			if (!srcLiveForPalette && chunkFast && !destMaterialized) {
				bool erased = false;
				if (curDstCompactChunkPtr &&
					CompactStore::EraseSlot(curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask])) {
					erased = true;
					clearDstLiveByte(dstSlot);
				}
				if (curDstChunkPtr) {
					if (destFastEraseAllowed && dstLiveBytes) {
						const uint32_t dOff = dstSlot & kSlotChunkMask;
						if (curDstChunkPtr->occupied[dOff]) {
							curDstChunkPtr->occupied[dOff] = 0;
							if (!erased)
								clearDstLiveByte(dstSlot);
							erased = true;
						}
					} else if (DX12DescriptorSlotArrayUtils::EraseCurrentRecord(
							destHeap, dstSlot, true, curDstChunkPtr)) {
						erased = true;
					}
				}
				if (erased) {
					if (destHasIdentity) {
						DX12DescriptorHeapStateUtils::PublishRangeValue(destHeap, dstSlot, 0);
						destChanged = true;
					}
					if constexpr (Counters)
						++scope.changedCalls;
				}
				return;
			}
			const SIZE_T destHandle = curDestHandle + static_cast<SIZE_T>(i) * increment;
			if (chunkFast && curSrcHasCompact && curSrcCompactChunkPtr && !destMaterialized) {
				CompactStore::PackedSlot copied{};
				if (CompactStore::ReadSlotPackedLockFree(
						curSrcCompactChunkPtr->slots[srcSlot & kCompactChunkMask], &copied)) {
					if (destUseCompact && curDstCompactChunkPtr) {
						CompactStore::WritePackedSlot(
							curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask], copied);
						if (curDstChunkPtr) {
							const uint32_t lOff = dstSlot & kSlotChunkMask;
							if (destHeap->hasStaticReplacement.load(std::memory_order_acquire) &&
								curDstChunkPtr->values[lOff].staticReplacement)
								curDstChunkPtr->values[lOff].staticReplacement.reset();
							curDstChunkPtr->occupied[lOff] = 0;
						}
						if (!dstHasCompact) {
							destHeap->hasCompactNativePalette.store(true, std::memory_order_release);
							dstHasCompact = true;
						}
						setDstLiveByte(dstSlot);
						if constexpr (Counters)
							++scope.changedCalls;
						return;
					}
					if (curDstChunkPtr) {
						if (scope.reuseVersion && dstLive && destHasIdentity &&
							destHeap->stateLocks->PublishedSlotValueEquals(dstSlot, copied.valueId)) {
							if constexpr (Counters)
								++scope.unchangedCalls;
							return;
						}
						const uint32_t dOff = dstSlot & kSlotChunkMask;
						if (curDstCompactChunkPtr)
							CompactStore::EraseSlot(curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask]);
						if (destHeap->hasStaticReplacement.load(std::memory_order_acquire) &&
							curDstChunkPtr->values[dOff].staticReplacement)
							curDstChunkPtr->values[dOff].staticReplacement.reset();
						CompactStore::WriteToRecordFast(&curDstChunkPtr->values[dOff], copied, destHandle);
						if (!curDstChunkPtr->occupied[dOff]) {
							curDstChunkPtr->occupied[dOff] = 1;
							setDstLiveByte(dstSlot);
						}
						if (destHasIdentity) {
							DX12DescriptorHeapStateUtils::PublishRangeValue(destHeap, dstSlot, copied.valueId);
							destChanged = true;
						}
						if constexpr (Counters)
							++scope.changedCalls;
						return;
					}
				}
			}
			if (chunkFast && dstHasCompact && curDstCompactChunkPtr && !destMaterialized &&
				CompactStore::EraseSlot(curDstCompactChunkPtr->slots[dstSlot & kCompactChunkMask])) {
				if (!curDstChunkPtr || !curDstChunkPtr->occupied[dstSlot & kSlotChunkMask])
					clearDstLiveByte(dstSlot);
			}
			if (chunkFast && curSrcChunkPtr && curDstChunkPtr && !destMaterialized) {
				if (TryCopyCurrentDescriptorSlot<Detail, Counters>(
						scope, destHeap, dstSlot, *source.heap, srcSlot, destHandle,
						curSrcChunkPtr, curDstChunkPtr, &destChanged)) {
					return;
				}
			}

			if (anyLiveSet) {
				auto flag = std::atomic_ref<LONG>(*const_cast<LONG *>(&destHeap->hasEverHadLiveSlot));
				if (flag.load(std::memory_order_relaxed) == 0)
					flag.store(1, std::memory_order_release);
			}
			const SIZE_T srcHandle = srcStart.ptr + static_cast<SIZE_T>(i) * increment;
			DescriptorPart<Detail> part(scope.sample, CpuStage::CopyFallback);
			DescriptorRecord record;
			if (scope.nativePaletteOnly) {
				if (srcKnown && DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(srcHandle, scope.heapType, &record))
					DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(destHandle, std::move(record));
				else if (PaletteRangeHasRecords({destHeap, scope.destination.heapIndex, dstSlot}, 1))
					DX12DescriptorHeapShadowUtils::EraseDescriptor(destHandle);
				return;
			}
			if constexpr (Counters) {
				++scope.lockedPathCalls;
				blockTookLockedPath = true;
			}
			if (!DX12DescriptorHeapShadowUtils::FindLatestDescriptor(srcHandle, &record) ||
				(!scope.recordCbvs && record.kindId == DescriptorKind::CBV_ID)) {
				DX12DescriptorHeapShadowUtils::EraseDescriptor(destHandle);
				return;
			}
			record.cpuHandle = destHandle;
			if (!DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(destHandle, std::move(record))) {
				if constexpr (Counters)
					++scope.ledgerFallbackCalls;
				DX12DescriptorHeapShadowUtils::WriteToCpuLedger(std::move(record));
			}
		};

		for (UINT n = 0; n < subCount; ++n) {
			const UINT i = reverse ? (subCount - 1u - n) : n;
			const UINT dstSlot = curDestSlot + i;
			const UINT srcSlot = source.slot + i;
			bool srcLiveForPalette = true;
			bool dstLive = true;
			if (scope.nativePaletteOnly && chunkFast) {
				if (!reverse && i + 8u <= subCount &&
					curSrcLiveBytes && srcSlot + 8u <= curSrcLiveByteCount &&
					dstLiveBytes && dstSlot + 8u <= dstLiveByteCount) {
					uint64_t s8 = 0;
					uint64_t d8 = 0;
					std::memcpy(&s8, curSrcLiveBytes + srcSlot, 8);
					std::memcpy(&d8, dstLiveBytes + dstSlot, 8);
					uint64_t combined = s8 | d8;
					if (combined != 0) {
						std::atomic_thread_fence(std::memory_order_acquire);
						do {
							const UINT lane = static_cast<UINT>(std::countr_zero(combined) >> 3);
							const UINT laneShift = lane << 3;
							const bool sBit = ((s8 >> laneShift) & 0xFFu) != 0;
							const bool dBit = ((d8 >> laneShift) & 0xFFu) != 0;
							combined &= ~(0xFFull << laneShift);
							processPaletteSlot(i + lane, sBit, dBit);
						} while (combined != 0);
					}
					n += 7u;
					continue;
				}
				if (curSrcLiveBytes) {
					srcLiveForPalette = srcSlot < curSrcLiveByteCount &&
						curSrcLiveBytes[srcSlot].load(std::memory_order_acquire) != 0;
				}
				if (dstLiveBytes) {
					dstLive = dstSlot < dstLiveByteCount &&
						dstLiveBytes[dstSlot].load(std::memory_order_acquire) != 0;
				}
				if (!srcLiveForPalette && !dstLive)
					continue;
			}
			processPaletteSlot(i, srcLiveForPalette, dstLive);
		}
		if constexpr (Counters) {
			if (blockTookLockedPath)
				++scope.lockedBlocks;
		}
		destOffset += subCount;
	}

	if (dstTexWritten && !dstHasTex2D)
		destHeap->hasNativeTexture2DSrvs.store(true, std::memory_order_release);
	if (anyLiveSet) {
		auto flag = std::atomic_ref<LONG>(*const_cast<LONG *>(&destHeap->hasEverHadLiveSlot));
		if (flag.load(std::memory_order_relaxed) == 0)
			flag.store(1, std::memory_order_release);
	}
	if (readable) {
		const UINT mirrorCount = directMirrorDone ? totalDestCount : destOffset;
		if (mirrorCount > 0)
			readable->FinishShadowWriteRange(destBaseSlot, mirrorCount);
	}
	if (destChanged)
		scope.commitSet.Add(destHeap);
	FinishCopiedDescriptorCall<Detail, Counters>(scope);
	return true;
}

// One expanded run of descriptor copies: consecutive API range pairs whose
// destination and source both continue the previous pair, so the whole run is
// recorded as a single block. The game hands CopyDescriptors about eight
// single-descriptor ranges per call (measured: 3547 calls and 27961 blocks per
// frame, one descriptor each), which turned the per-block setup - two heap
// resolutions, four atomic reads, the commit set - into a per-descriptor cost.
struct DescriptorCopyRun
{
	UINT count = 0;
	D3D12_CPU_DESCRIPTOR_HANDLE dest = {};
	D3D12_CPU_DESCRIPTOR_HANDLE src = {};
};

// Records the pending run as one block and clears it. Desc.CopyBlocks counts
// these merged blocks, so the coalescing is self-measuring: the counter is the
// divisor of the per-block cost above.
template<bool Detail, bool Counters>
static void FlushDescriptorCopyRun(DescriptorCopyCallScope &scope, DescriptorCopyRun &run)
{
	if (!run.count)
		return;
	if constexpr (Counters)
		++scope.copiedBlocks;
	RecordCopiedDescriptorBlock<Detail, Counters>(scope, run.count, run.dest, run.src);
	run.count = 0;
}

template<bool Detail, bool Counters>
static void AppendDescriptorCopyRun(
	DescriptorCopyCallScope &scope, DescriptorCopyRun &run, UINT count,
	D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE src)
{
	const SIZE_T bytes = static_cast<SIZE_T>(run.count) * scope.increment;
	if (run.count && dest.ptr == run.dest.ptr + bytes && src.ptr == run.src.ptr + bytes) {
		run.count += count;
		return;
	}
	FlushDescriptorCopyRun<Detail, Counters>(scope, run);
	if (dest.ptr == src.ptr) {
		if constexpr (Counters)
			++scope.skippedBlocks;
		return;
	}
	run = {count, dest, src};
}

template<bool Detail, bool Counters>
static void RecordCopiedDescriptorsImpl(
	ID3D12Device *device,
	UINT numDestDescriptorRanges,
	const D3D12_CPU_DESCRIPTOR_HANDLE *destDescriptorRangeStarts,
	const UINT *destDescriptorRangeSizes,
	UINT numSrcDescriptorRanges,
	const D3D12_CPU_DESCRIPTOR_HANDLE *srcDescriptorRangeStarts,
	const UINT *srcDescriptorRangeSizes,
	D3D12_DESCRIPTOR_HEAP_TYPE descriptorHeapsType,
	const DX12SubmitWakeTrace::Ticket &sample)
{
	DX12SubmitWakeTrace::DescriptorPart<Detail> whole(sample, DX12SubmitWakeTrace::CpuStage::CopyDetail, true);
	if (!destDescriptorRangeStarts || !srcDescriptorRangeStarts)
		return;

	const bool nativePaletteOnly = DX12ResourceTrackingPolicyUtils::RecordsNativePaletteCopy(descriptorHeapsType);
	const bool recordLogical = nativePaletteOnly ||
		DX12ResourceTrackingPolicyUtils::RecordsLogicalCopy(descriptorHeapsType, false);
	const bool recordMirror = DX12ResourceTrackingPolicyUtils::RecordsMirrorCopy(descriptorHeapsType, false);
	if (!recordLogical && !recordMirror)
		return;
	UINT increment = DX12DescriptorHeapShadowUtils::CachedIncrementForType(
		descriptorHeapsType);
	if (!increment && device) {
		increment = device->GetDescriptorHandleIncrementSize(descriptorHeapsType);
		DX12DescriptorHeapShadowUtils::CacheIncrementForType(
			descriptorHeapsType, increment);
	}
	if (!increment)
		return;

	// Everything the expanded blocks share is prepared once here. Sampling the
	// mode gate per call matches this function's own entry gate below and the
	// contract every other gate in the shadow relies on: the mode can only turn
	// the lock-free chunk path off, and the per-block materialization reads
	// still gate that path, so a mid-call flip cannot be missed by more than the
	// blocks already in flight when it happens.
	DescriptorCopyCallScope scope;
	if constexpr (Counters)
		scope.ResetCounters();
	if constexpr (Detail)
		scope.sample = sample;
	scope.heapType = descriptorHeapsType;
	scope.nativePaletteOnly = nativePaletteOnly;
	scope.recordLogical = recordLogical;
	scope.recordMirror = recordMirror;
	scope.reuseVersion = nativePaletteOnly || Enabled(Gate::DescriptorReuse);
	scope.recordCbvs = Enabled(Gate::DescriptorCbv);
	scope.serializeSlots = DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess();
	UINT destRange = 0, srcRange = 0, destOffset = 0, srcOffset = 0;
	DescriptorCopyRun run;
	scope.Begin();
	// A cache hit already proved the increment was published; do not re-run
	// CacheIncrementForType's acquire probe for every descriptor-copy call.
	scope.increment = increment;
	scope.incrementPow2 = std::has_single_bit(increment);
	scope.incrementShift = std::countr_zero(increment);

	if (numSrcDescriptorRanges > 1) {
		D3D12_CPU_DESCRIPTOR_HANDLE contiguousDestStart{};
		UINT contiguousDestTotal = 0;
		bool isContiguousDest = false;
		if (numDestDescriptorRanges == 1) {
			contiguousDestStart = destDescriptorRangeStarts[0];
			contiguousDestTotal = destDescriptorRangeSizes ? destDescriptorRangeSizes[0] : 1u;
			isContiguousDest = (contiguousDestTotal > 1u);
		} else if (numDestDescriptorRanges > 1 && numDestDescriptorRanges <= 64) {
			UINT running = 0;
			bool haveStart = false;
			bool ok = true;
			for (UINT d = 0; d < numDestDescriptorRanges; ++d) {
				const UINT sz = destDescriptorRangeSizes ? destDescriptorRangeSizes[d] : 1u;
				if (!sz)
					continue;
				if (!haveStart) {
					contiguousDestStart = destDescriptorRangeStarts[d];
					haveStart = true;
				} else if (destDescriptorRangeStarts[d].ptr !=
					contiguousDestStart.ptr + static_cast<SIZE_T>(running) * increment) {
					ok = false;
					break;
				}
				running += sz;
			}
			if (ok && haveStart && running > 1u) {
				contiguousDestTotal = running;
				isContiguousDest = true;
			}
		}
		if (isContiguousDest &&
			TryRecordCopiedDescriptorsContiguousDest<Detail, Counters>(
				scope, contiguousDestStart, contiguousDestTotal,
				numSrcDescriptorRanges, srcDescriptorRangeStarts, srcDescriptorRangeSizes))
			return;
	}

	if (!destDescriptorRangeSizes && !srcDescriptorRangeSizes) {
		const UINT count = (std::min)(numDestDescriptorRanges, numSrcDescriptorRanges);
		for (UINT i = 0; i < count; ++i) {
			AppendDescriptorCopyRun<Detail, Counters>(scope, run, 1,
				destDescriptorRangeStarts[i], srcDescriptorRangeStarts[i]);
		}
		FlushDescriptorCopyRun<Detail, Counters>(scope, run);
		FinishCopiedDescriptorCall<Detail, Counters>(scope);
		return;
	}
	while (destRange < numDestDescriptorRanges && srcRange < numSrcDescriptorRanges) {
		const UINT destRangeSize = destDescriptorRangeSizes ? destDescriptorRangeSizes[destRange] : 1;
		const UINT srcRangeSize = srcDescriptorRangeSizes ? srcDescriptorRangeSizes[srcRange] : 1;
		if (!destRangeSize) {
			++destRange;
			continue;
		}
		if (!srcRangeSize) {
			++srcRange;
			continue;
		}
		const UINT count = min(destRangeSize - destOffset, srcRangeSize - srcOffset);
		D3D12_CPU_DESCRIPTOR_HANDLE dest = destDescriptorRangeStarts[destRange];
		D3D12_CPU_DESCRIPTOR_HANDLE src = srcDescriptorRangeStarts[srcRange];
		dest.ptr += static_cast<SIZE_T>(destOffset) * increment;
		src.ptr += static_cast<SIZE_T>(srcOffset) * increment;
		AppendDescriptorCopyRun<Detail, Counters>(scope, run, count, dest, src);
		destOffset += count;
		srcOffset += count;
		if (destOffset == destRangeSize) {
			++destRange;
			destOffset = 0;
		}
		if (srcOffset == srcRangeSize) {
			++srcRange;
			srcOffset = 0;
		}
	}
	FlushDescriptorCopyRun<Detail, Counters>(scope, run);
	// One tally and one heap-version commit for the whole API call, after its
	// last block.
	FinishCopiedDescriptorCall<Detail, Counters>(scope);
}

void DX12ResourceTrackerHookRuntime::RecordCopiedDescriptors(
	ID3D12Device *device,
	UINT numDestDescriptorRanges,
	const D3D12_CPU_DESCRIPTOR_HANDLE *destDescriptorRangeStarts,
	const UINT *destDescriptorRangeSizes,
	UINT numSrcDescriptorRanges,
	const D3D12_CPU_DESCRIPTOR_HANDLE *srcDescriptorRangeStarts,
	const UINT *srcDescriptorRangeSizes,
	D3D12_DESCRIPTOR_HEAP_TYPE descriptorHeapsType)
{
	if (descriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
		gPendingStaticTextureSrv.count.load(std::memory_order_acquire) != 0) {
		UINT inc = DX12DescriptorHeapShadowUtils::CachedIncrementForType(descriptorHeapsType);
		if (!inc && device)
			inc = device->GetDescriptorHandleIncrementSize(descriptorHeapsType);
		PropagatePendingStaticTextureSrvCopyRanges(
			numDestDescriptorRanges, destDescriptorRangeStarts, destDescriptorRangeSizes,
			numSrcDescriptorRanges, srcDescriptorRangeStarts, srcDescriptorRangeSizes, inc);
	}
	const auto sample = DX12SubmitWakeTrace::BeginDescriptorSample();
	const bool counters = DX12DiagProf::Enabled();
	if (sample.traceId && counters)
		RecordCopiedDescriptorsImpl<true, true>(device, numDestDescriptorRanges, destDescriptorRangeStarts,
			destDescriptorRangeSizes, numSrcDescriptorRanges, srcDescriptorRangeStarts, srcDescriptorRangeSizes,
			descriptorHeapsType, sample);
	else if (sample.traceId)
		RecordCopiedDescriptorsImpl<true, false>(device, numDestDescriptorRanges, destDescriptorRangeStarts,
			destDescriptorRangeSizes, numSrcDescriptorRanges, srcDescriptorRangeStarts, srcDescriptorRangeSizes,
			descriptorHeapsType, sample);
	else if (counters)
		RecordCopiedDescriptorsImpl<false, true>(device, numDestDescriptorRanges, destDescriptorRangeStarts,
			destDescriptorRangeSizes, numSrcDescriptorRanges, srcDescriptorRangeStarts, srcDescriptorRangeSizes,
			descriptorHeapsType, {});
	else
		RecordCopiedDescriptorsImpl<false, false>(device, numDestDescriptorRanges, destDescriptorRangeStarts,
			destDescriptorRangeSizes, numSrcDescriptorRanges, srcDescriptorRangeStarts, srcDescriptorRangeSizes,
			descriptorHeapsType, {});
}

void DX12ResourceTrackerHookRuntime::RecordCopiedDescriptorsSimple(
	UINT numDescriptors,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptorRangeStart,
	D3D12_CPU_DESCRIPTOR_HANDLE srcDescriptorRangeStart,
	D3D12_DESCRIPTOR_HEAP_TYPE descriptorHeapsType,
	UINT increment)
{
	if (!increment || !numDescriptors || destDescriptorRangeStart.ptr == srcDescriptorRangeStart.ptr)
		return;
	if (descriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && Enabled(Gate::NativePaletteViews)) {
		PropagatePendingStaticTextureSrvCopySimple(
			numDescriptors, destDescriptorRangeStart, srcDescriptorRangeStart, increment);
	}
	const bool nativePaletteOnly = DX12ResourceTrackingPolicyUtils::RecordsNativePaletteCopy(descriptorHeapsType);
	const bool recordLogical = nativePaletteOnly ||
		DX12ResourceTrackingPolicyUtils::RecordsLogicalCopy(descriptorHeapsType, true);
	const bool recordMirror = DX12ResourceTrackingPolicyUtils::RecordsMirrorCopy(descriptorHeapsType, true);
	if (!recordLogical && !recordMirror)
		return;
	// Single-block API call: the same per-call preparation, block recording and
	// single heap-version commit the multi-range path uses, with the range walk
	// reduced to this one block.
	DescriptorCopyCallScope scope;
	scope.heapType = descriptorHeapsType;
	scope.increment = increment;
	scope.incrementPow2 = std::has_single_bit(increment);
	scope.incrementShift = std::countr_zero(increment);
	scope.nativePaletteOnly = nativePaletteOnly;
	scope.recordLogical = recordLogical;
	scope.recordMirror = recordMirror;
	scope.reuseVersion = nativePaletteOnly || Enabled(Gate::DescriptorReuse);
	scope.recordCbvs = Enabled(Gate::DescriptorCbv);
	scope.serializeSlots = DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess();
	scope.Begin();
	if (DX12DiagProf::Enabled()) {
		scope.ResetCounters();
		RecordCopiedDescriptorBlock<false, true>(scope, numDescriptors, destDescriptorRangeStart, srcDescriptorRangeStart);
		FinishCopiedDescriptorCall<false, true>(scope);
	} else {
		RecordCopiedDescriptorBlock<false, false>(scope, numDescriptors, destDescriptorRangeStart, srcDescriptorRangeStart);
		FinishCopiedDescriptorCall<false, false>(scope);
	}
}

void DX12ResourceTrackerHookRuntime::RecordCopiedDescriptorsSimple(
	ID3D12Device *device,
	UINT numDescriptors,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptorRangeStart,
	D3D12_CPU_DESCRIPTOR_HANDLE srcDescriptorRangeStart,
	D3D12_DESCRIPTOR_HEAP_TYPE descriptorHeapsType)
{
	UINT increment =
		DX12DescriptorHeapShadowUtils::CachedIncrementForType(descriptorHeapsType);
	if (!increment && device) {
		increment = device->GetDescriptorHandleIncrementSize(descriptorHeapsType);
		if (increment) {
			DX12DescriptorHeapShadowUtils::CacheIncrementForType(
				descriptorHeapsType, increment);
		}
	}
	RecordCopiedDescriptorsSimple(
		numDescriptors,
		destDescriptorRangeStart,
		srcDescriptorRangeStart,
		descriptorHeapsType,
		increment);
}

void DX12ResourceTrackerHookRuntime::RecordCreatedResource(
	HRESULT hr,
	void **resource,
	const D3D12_RESOURCE_DESC *desc,
	const D3D12_HEAP_PROPERTIES *heapProperties,
	const PlacedResourceInfo *placedInfo,
	D3D12_RESOURCE_STATES initialState)
{
	const UINT64 resizedBufferWidth = std::exchange(gLastPreparedResizedBufferWidth, 0);
	if (SUCCEEDED(hr) && resource && *resource && desc &&
		desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
		resizedBufferWidth != 0 && desc->Width == resizedBufferWidth) {
		static_cast<ID3D12Resource *>(*resource)->SetPrivateData(
			kResizedVlrBufferPrivateDataGuid, sizeof(resizedBufferWidth), &resizedBufferWidth);
	}
	if (FAILED(hr) && resource && desc) {
		DX12_LOG("DX12CreateResource", "status=failed,hr=0x%08lx,dimension=%u,width=%llu,height=%u,flags=0x%x,placed=%d,heapOffset=%llu",
			static_cast<unsigned long>(hr), static_cast<unsigned>(desc->Dimension), desc->Width,
			desc->Height, static_cast<unsigned>(desc->Flags), placedInfo && placedInfo->hasPlacedHeap ? 1 : 0,
			placedInfo ? placedInfo->heapOffset : 0ull);
	}
	if (SUCCEEDED(hr) && resource && *resource && desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		DX12DHashMarkTextureCreated(static_cast<ID3D12Resource *>(*resource), desc);
	}
	const bool shouldTrack = !FAILED(hr) && resource && *resource && ShouldRecordCreatedResource(desc);
	if (!shouldTrack)
	{
		return;
	}
	ID3D12Resource *d3dResource = static_cast<ID3D12Resource*>(*resource);
	// DX11 keeps newly created mod-relevant resources visible to replacement
	// lookups immediately. Keep DX12 aligned in normal Mod mode and reserve the
	// async queue for the heavier dump/hunt metadata path.
	const bool useAsyncTracking =
		DX12ResourceTrackingPolicyUtils::NeedsFullResourceMetadata();
	if (!useAsyncTracking || !DX12ResourceCollectQueue::Enqueue(
			d3dResource,
			desc,
			heapProperties,
			placedInfo,
			initialState)) {
		RecordResource(d3dResource, desc, heapProperties, placedInfo, initialState);
	}
	// Install Map/Unmap hooks for buffer content capture
	// Covers ALL creation paths (CreateCommittedResource, CreatePlacedResource,
	// CreateReservedResource, and all _1/_2/_3 variants).
	InstallMapUnmapHooks(d3dResource);
}

PlacedResourceInfo DX12ResourceTrackerHookRuntime::MakePlacedResourceInfo(
	ID3D12Heap *heap, UINT64 heapOffset)
{
	PlacedResourceInfo info;
	if (!heap)
		return info;
	info.hasPlacedHeap = true;
	info.heapOffset = heapOffset;
	return info;
}

void DX12ResourceTrackerHookRuntime::RecordCreatedResource1(
	HRESULT hr,
	void **resource,
	const D3D12_RESOURCE_DESC1 *desc,
	const D3D12_HEAP_PROPERTIES *heapProperties,
	const PlacedResourceInfo *placedInfo,
	D3D12_RESOURCE_STATES initialState)
{
	D3D12_RESOURCE_DESC desc0 = ResourceDescFromDesc1(desc);
	RecordCreatedResource(hr, resource, desc ? &desc0 : nullptr, heapProperties, placedInfo, initialState);
}

void DX12ResourceTrackerHookRuntime::RecordCreatedResourceWithLayout(
	HRESULT hr,
	void **resource,
	const D3D12_RESOURCE_DESC *desc,
	const D3D12_HEAP_PROPERTIES *heapProperties,
	const PlacedResourceInfo *placedInfo,
	D3D12_BARRIER_LAYOUT initialLayout)
{
	if (SUCCEEDED(hr) && resource && *resource && desc)
		DX12SubmittedTextureLayouts::Created(static_cast<IUnknown *>(*resource), *desc, initialLayout,
			heapProperties != nullptr && placedInfo == nullptr);
	RecordCreatedResource(hr, resource, desc, heapProperties, placedInfo,
		DX12ResourceStateTracker::FromBarrierLayout(initialLayout));
}

void DX12ResourceTrackerHookRuntime::RecordCreatedResource1WithLayout(
	HRESULT hr,
	void **resource,
	const D3D12_RESOURCE_DESC1 *desc,
	const D3D12_HEAP_PROPERTIES *heapProperties,
	const PlacedResourceInfo *placedInfo,
	D3D12_BARRIER_LAYOUT initialLayout)
{
	D3D12_RESOURCE_DESC desc0 = ResourceDescFromDesc1(desc);
	RecordCreatedResourceWithLayout(hr, resource, desc ? &desc0 : nullptr, heapProperties, placedInfo, initialLayout);
}


void DX12ResourceTrackerHooks::Install(ID3D12Device *device)
{
	(void)device;

	if (!gCleanupRegistered) {
		atexit(CleanupTrackedResources);
		gCleanupRegistered = true;
		DX12BindingCollectQueue::Start();
		DX12ResourceCollectQueue::Start();
		DX12_LOG_TEXT("DX12 persistent resource and descriptor tracking enabled (wrapper mode)\n");
	}
}

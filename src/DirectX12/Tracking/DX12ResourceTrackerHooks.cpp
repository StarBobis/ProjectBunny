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

static void ClearNativeTexture2DSrvSlotRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot)
{
	if (!slot.heap || !slot.heap->stateLocks || !slot.heap->stateLocks->IsActive())
		return;
	if (!slot.heap->hasNativeTexture2DSrvs.load(std::memory_order_relaxed))
		return;
	auto *chunk = slot.heap->nativeTexture2DSrvs.ChunkForSlot(slot.slot);
	if (!chunk)
		return;
	const uint32_t off = slot.slot & (DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ChunkSlots - 1);
	SRWLOCK *lock = slot.heap->stateLocks->LockForSlot(slot.slot);
	AcquireSRWLockExclusive(lock);
	if (chunk->occupied[off]) {
		chunk->occupied[off] = 0;
		chunk->values[off] = {};
	}
	ReleaseSRWLockExclusive(lock);
}

static void StoreNativeTexture2DSrvSlotRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot,
	ID3D12Resource *resource,
	const D3D12_SHADER_RESOURCE_VIEW_DESC *desc)
{
	if (!slot.heap || !slot.heap->stateLocks || !slot.heap->stateLocks->IsActive())
		return;
	if (!resource || (desc && desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D)) {
		ClearNativeTexture2DSrvSlotRaw(slot);
		return;
	}
	D3D12_RESOURCE_DESC resDesc{};
	UINT64 gen = 0;
	if (!DX12LookupTrackedResourceFast(resource, &resDesc, nullptr, nullptr, nullptr, &gen) || !gen) {
		DX12ResourceCollectQueue::WaitForSubmittedSequence(
			DX12ResourceCollectQueue::LastSubmittedSequence(), "NativeTexture2DSrvIdentity");
		if (!DX12LookupTrackedResourceFast(resource, &resDesc, nullptr, nullptr, nullptr, &gen) || !gen) {
			ClearNativeTexture2DSrvSlotRaw(slot);
			return;
		}
	}
	if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		ClearNativeTexture2DSrvSlotRaw(slot);
		return;
	}
	SRWLOCK *lock = slot.heap->stateLocks->LockForSlot(slot.slot);
	AcquireSRWLockExclusive(lock);
	auto *chunk = slot.heap->nativeTexture2DSrvs.EnsureChunkForSlot(slot.slot);
	if (chunk) {
		const uint32_t off = slot.slot & (DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ChunkSlots - 1);
		NativeTexture2DSrvRecord rec{};
		rec.resource = resource;
		rec.resourceGeneration = gen;
		rec.viewFormat = desc ? desc->Format : resDesc.Format;
		rec.mostDetailedMip = static_cast<UINT16>(desc ? (std::min<UINT>)(desc->Texture2D.MostDetailedMip, 0xFFFFu) : 0u);
		rec.mipLevels = static_cast<UINT16>(desc ? (std::min<UINT>)(desc->Texture2D.MipLevels, 0xFFFFu) : resDesc.MipLevels);
		chunk->values[off] = rec;
		chunk->occupied[off] = 1;
		slot.heap->hasNativeTexture2DSrvs.store(true, std::memory_order_release);
	}
	ReleaseSRWLockExclusive(lock);
}

static void CopyStagingNativeTexture2DSrvRangeRaw(
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &dest,
	const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &src,
	UINT count)
{
	if (!dest.heap || !src.heap || !count || !dest.heap->stateLocks || !src.heap->stateLocks ||
		!dest.heap->stateLocks->IsActive() || !src.heap->stateLocks->IsActive())
		return;
	const bool srcHas = src.heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire);
	const bool dstHas = dest.heap->hasNativeTexture2DSrvs.load(std::memory_order_relaxed);
	if (!srcHas && !dstHas)
		return;
	const UINT maxSrc = src.slot < src.heap->desc.NumDescriptors ? src.heap->desc.NumDescriptors - src.slot : 0;
	const UINT maxDst = dest.slot < dest.heap->desc.NumDescriptors ? dest.heap->desc.NumDescriptors - dest.slot : 0;
	const UINT n = (std::min)(count, (std::min)(maxSrc, maxDst));
	for (UINT i = 0; i < n; ++i) {
		const UINT sSlot = src.slot + i;
		const UINT dSlot = dest.slot + i;
		NativeTexture2DSrvRecord copied{};
		bool hasSrc = false;
		if (srcHas) {
			if (const auto *sChunk = src.heap->nativeTexture2DSrvs.ChunkForSlot(sSlot)) {
				const uint32_t sOff = sSlot & (DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ChunkSlots - 1);
				SRWLOCK *sLock = src.heap->stateLocks->LockForSlot(sSlot);
				AcquireSRWLockShared(sLock);
				if (sChunk->occupied[sOff]) {
					copied = sChunk->values[sOff];
					hasSrc = true;
				}
				ReleaseSRWLockShared(sLock);
			}
		}
		if (hasSrc) {
			SRWLOCK *dLock = dest.heap->stateLocks->LockForSlot(dSlot);
			AcquireSRWLockExclusive(dLock);
			if (auto *dChunk = dest.heap->nativeTexture2DSrvs.EnsureChunkForSlot(dSlot)) {
				const uint32_t dOff = dSlot & (DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ChunkSlots - 1);
				dChunk->values[dOff] = copied;
				dChunk->occupied[dOff] = 1;
				dest.heap->hasNativeTexture2DSrvs.store(true, std::memory_order_release);
			}
			ReleaseSRWLockExclusive(dLock);
		} else if (dstHas) {
			DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw sub = dest;
			sub.slot = dSlot;
			ClearNativeTexture2DSrvSlotRaw(sub);
		}
	}
}

static void ForgetOverwrittenNativePaletteSlotRaw(
	D3D12_CPU_DESCRIPTOR_HANDLE dest, const DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw &slot)
{
	if (!slot.heap)
		return;
	ClearNativeTexture2DSrvSlotRaw(slot);
	if (!DX12DescriptorSlotArrayUtils::HasAnyLiveSlotsFast(slot.heap))
		return;
	if (slot.heap->liveSlotBits && !slot.heap->HasLiveSlotBit(slot.slot))
		return;
	if (!slot.heap->IsMaterialized()) {
		if (!slot.heap->chunkedSlots.ChunkExists(slot.slot))
			return;
		if (slot.heap->stateLocks && slot.heap->stateLocks->IsActive()) {
			DescriptorHeapRecord::StateLocks::SlotIdentity identity;
			if (slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &identity) &&
				identity.valueId == 0)
				return;
			if (!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess()) {
				if (DX12DescriptorSlotArrayUtils::EraseCurrentRecord(slot.heap, slot.slot, true))
					DX12DescriptorHeapStateUtils::PublishValue(slot.heap, slot.slot, 0);
				return;
			}
		}
	}
	DX12DescriptorHeapShadowUtils::EraseDescriptor(dest.ptr);
}

template<bool Detail>
static void RecordConstantBufferView(ID3D12Device *device, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE dest, const DX12SubmitWakeTrace::Ticket &sample)
{
	using namespace DX12SubmitWakeTrace;
	DescriptorPart<Detail> whole(sample, CpuStage::CbvDetail, true);
	const bool logical = Enabled(Gate::DescriptorCbv);
	const bool mirror = Enabled(Gate::MirrorCbv);
	if (!logical) {
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw rawSlot;
		const bool resolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			dest.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &rawSlot);
		if (mirror && resolved && rawSlot.heap && rawSlot.heap->readable) {
			DescriptorPart<Detail> part(sample, CpuStage::CbvMirror);
			if (desc && DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(*desc)) {
				rawSlot.heap->readable->DeferConstantBufferViewWithDesc(rawSlot.slot, *desc);
			} else {
				WriteReadableViewRaw(rawSlot, [&](auto cpu) { device->CreateConstantBufferView(desc, cpu); });
			}
		}
		if (DX12StageGates::CompleteLogicalViews())
			DX12ResourceTrackerHookRuntime::ForgetOverwrittenConstantBufferSlot(dest);
		else if (Enabled(Gate::NativePaletteViews) && resolved)
			ForgetOverwrittenNativePaletteSlotRaw(dest, rawSlot);
		return;
	}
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
	if (rawSlot)
		ClearNativeTexture2DSrvSlotRaw(*rawSlot);
	if (!record.viewResourceGeneration) {
		if (rawSlot && rawSlot->heap)
			ForgetOverwrittenNativePaletteSlotRaw({record.cpuHandle}, *rawSlot);
		else
			DX12ResourceTrackerHookRuntime::ForgetOverwrittenNativePaletteSlot({record.cpuHandle});
		ReleaseDescriptorRecordResources(&record);
		return;
	}
	if (rawSlot && rawSlot->heap && !rawSlot->heap->IsMaterialized() &&
			rawSlot->heap->stateLocks && rawSlot->heap->stateLocks->IsActive() &&
			!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess()) {
		const auto result = DX12DescriptorSlotArrayUtils::StoreCurrentRecordIfChanged(
			rawSlot->heap, rawSlot->slot, record, record.cpuHandle, true);
		if (result == DX12DescriptorSlotArrayUtils::StoreCurrentSlotResult::Stored &&
				!rawSlot->heap->IsMaterialized()) {
			DX12DescriptorHeapStateUtils::PublishValue(rawSlot->heap, rawSlot->slot, record.valueId);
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
	record.descriptorHuntHash = DX12ComputeDescriptorHuntHash(device, record, &record.viewResourceGeneration);
	PrepareDescriptorValueId(&record);
	return record;
}

void DX12ResourceTrackerHookRuntime::RecordCreatedShaderResourceView(ID3D12Device *device,
	ID3D12Resource *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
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
				ForgetOverwrittenNativePaletteSlotRaw(destDescriptor, rawSlot);
				StoreNativeTexture2DSrvSlotRaw(rawSlot, resource, desc);
			}
			return;
		}
		RecordNativePaletteSlotRaw(
			DescribeCreatedSrv(device, resource, desc, destDescriptor, true),
			resolved ? &rawSlot : nullptr);
		return;
	}
	WriteReadableView(destDescriptor, Gate::MirrorSrv,
		[&](auto cpu) { device->CreateShaderResourceView(resource, desc, cpu); });
	if (Enabled(Gate::DescriptorSrv))
		DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(
			DescribeCreatedSrv(device, resource, desc, destDescriptor));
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
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	if (!resource || !destDescriptor.ptr || !DX12HasStaticTextureReplacements())
		return false;
	uint32_t textureHash = 0;
	if (!DX12TryGetTextureHash(resource, &textureHash))
		return false;

	auto record = DescribeCreatedSrv(device, resource, desc, destDescriptor);
	record.staticReplacement = DX12ResolveStaticTextureReplacementSrv(device, textureHash, record);
	if (!record.staticReplacement)
		return false;
	const auto &physical = *record.staticReplacement;
	const auto write = [&](D3D12_CPU_DESCRIPTOR_HANDLE cpu) {
		device->CopyDescriptorsSimple(1, cpu, physical.cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	};
	WriteReadableView(destDescriptor, Gate::MirrorSrv, write);
	write(destDescriptor);
	DX12_LOG("DX12StaticTextureReplacement",
		"stage=applied,resource=%p,hash=%08x,dest=%llu,replacement=%p",
		record.resource, textureHash, static_cast<unsigned long long>(destDescriptor.ptr), physical.resource.Get());

	// Keep the physical replacement alive through copies and reloads.
	record.valueId = StaticReplacementDescriptorValueId(record.valueId, physical.identity);
	if (Enabled(Gate::DescriptorSrv))
		DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
	else if (Enabled(Gate::NativePaletteViews))
		DX12DescriptorHeapShadowUtils::WriteDescriptorToSlot(destDescriptor.ptr, std::move(record));
	return true;
}

void DX12ResourceTrackerHookRuntime::RecordCreatedUnorderedAccessView(
	ID3D12Device *device,
	ID3D12Resource *resource,
	ID3D12Resource *counterResource,
	const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
	const bool paletteOnly = !Enabled(Gate::DescriptorUav) && Enabled(Gate::NativePaletteViews);
	if (paletteOnly) {
		const bool mirror = Enabled(Gate::MirrorUav);
		const bool isBufferUav = resource && desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw rawSlot;
		const bool resolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			destDescriptor.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &rawSlot);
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
			record.counterResourceGeneration = DX12TrackedBufferGeneration(counterResource);
		record.resource = resource;
		record.ownsResource = false;
		record.uav = *desc;
		record.hasDesc = true;
		FillUavBufferView(&record);
		record.descriptorHuntHash = DX12ComputeDescriptorHuntHash(device, record, &record.viewResourceGeneration);
		PrepareDescriptorValueId(&record);
		RecordNativePaletteSlotRaw(std::move(record), resolved ? &rawSlot : nullptr);
		return;
	}
	WriteReadableView(destDescriptor, Gate::MirrorUav,
		[&](auto cpu) { device->CreateUnorderedAccessView(resource, counterResource, desc, cpu); });
	if (!Enabled(Gate::DescriptorUav))
		return;
	DescriptorRecord record;
	SetDescriptorKind(&record, DescriptorKind::UAV_ID);
	record.cpuHandle = destDescriptor.ptr;
	record.counterResource = counterResource;
	if (counterResource)
		record.counterResourceGeneration = DX12TrackedBufferGeneration(counterResource);
	CaptureDescriptorResourcePointer(&record, resource);
	if (desc) {
		record.uav = *desc;
		record.hasDesc = true;
		FillUavBufferView(&record);
	}
	// Cache the draw-time hunt hash at write time (see
	// DX12ComputeDescriptorHuntHash); 0 disables the cache for this record.
	record.descriptorHuntHash = DX12ComputeDescriptorHuntHash(device, record, &record.viewResourceGeneration);
	PrepareDescriptorValueId(&record);
	DX12DescriptorHeapShadowUtils::RecordCreatedDescriptorIfChanged(std::move(record));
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
	static constexpr UINT Capacity = 32;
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
	LONG64 copiedDescriptors = 0;
	LONG64 copiedBlocks = 0;
	LONG64 skippedBlocks = 0;
	LONG64 lockedBlocks = 0;
	LONG64 directPathCalls = 0;
	LONG64 changedCalls = 0;
	LONG64 unchangedCalls = 0;
	LONG64 lockedPathCalls = 0;
	LONG64 ledgerFallbackCalls = 0;
};

struct DescriptorCopyCounterBatch
{
	DescriptorCopyCounters counts;
	LONG present = -1;
	unsigned calls = 0;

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
		if (++calls < 64 && current == present)
			return;
		present = current;
		DX12DiagProf::AddItems("Desc.CopySlots", counts.copiedDescriptors);
		DX12DiagProf::AddItems("Desc.CopyBlocks", counts.copiedBlocks);
		DX12DiagProf::AddItems("Desc.CopyBlocksSkipped", counts.skippedBlocks);
		DX12DiagProf::AddItems("Desc.CopyBlocksLocked", counts.lockedBlocks);
		DX12DiagProf::AddCalls("Rm.DescCopyDirectPath", counts.directPathCalls);
		DX12DiagProf::AddCalls("Rm.DescCopyChanged", counts.changedCalls);
		DX12DiagProf::AddCalls("Rm.DescCopyUnchanged", counts.unchangedCalls);
		DX12DiagProf::AddCalls("Rm.DescCopyLockedPath", counts.lockedPathCalls);
		DX12DiagProf::AddCalls("Rm.DescCopyLedgerFallback", counts.ledgerFallbackCalls);
		counts = {};
		calls = 0;
	}
};

struct DescriptorCopyCallScope : DescriptorCopyCounters
{
	D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
	UINT increment = 0;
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
};

template<bool Detail, bool Counters>
static void FinishCopiedDescriptorCall(DescriptorCopyCallScope &scope)
{
	if constexpr (Counters) {
		static thread_local DescriptorCopyCounterBatch batch;
		batch.Append(scope);
	}
	scope.readableCopies.Flush<Detail>(scope.sample);
	if (!scope.recordLogical)
		return;
	DX12SubmitWakeTrace::DescriptorPart<Detail> part(scope.sample, DX12SubmitWakeTrace::CpuStage::CopyCommit);
	scope.commitSet.CommitAll();
}

template<bool Detail, bool Counters>
static bool TryCopyCurrentDescriptorSlot(
	DescriptorCopyCallScope &scope, DescriptorHeapRecord *dest, UINT destSlot,
	const DescriptorHeapRecord &source, UINT srcSlot, SIZE_T destHandle)
{
	using namespace DX12SubmitWakeTrace;
	using Result = DX12DescriptorSlotArrayUtils::CopyCurrentSlotResult;
	if constexpr (Counters)
		++scope.directPathCalls;
	DescriptorHeapRecord::StateLocks::SlotIdentity publishedSource;
	UINT64 checkedSourceValueId = 0;
	const bool destKnownEmpty = scope.nativePaletteOnly &&
		dest->liveSlotBits && !dest->HasLiveSlotBit(destSlot);
	if (scope.reuseVersion && !destKnownEmpty) {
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
			scope.reuseVersion && !destKnownEmpty, scope.recordCbvs, scope.nativePaletteOnly);
	}
	if (result == Result::LockRequired || source.IsMaterialized() || dest->IsMaterialized())
		return false;
	if (result == Result::Changed || result == Result::SourceMissingDestinationErased) {
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyPublish);
		if constexpr (Counters)
			++scope.changedCalls;
		DX12DescriptorHeapStateUtils::PublishRangeValue(dest, destSlot, valueId);
		scope.commitSet.Add(scope.destination.owned);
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
	if (count == 1 && slot.heap->stateLocks) {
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
	bool destKnown, resolvedBoth;
	{
		DescriptorPart<Detail> part(scope.sample, CpuStage::CopyHeapResolve);
		destKnown = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(destDescriptorRangeStart.ptr, scope.heapType, &destination);
		if (!destKnown)
			source = {};
		resolvedBoth = destKnown && DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(srcDescriptorRangeStart.ptr, scope.heapType, &source);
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
	if (numDescriptors == 1 && chunkFast) {
		if (scope.nativePaletteOnly && source.heap->liveSlotBits &&
				!source.heap->HasLiveSlotBit(source.slot)) {
			if (destination.heap->chunkedSlots.ChunkExists(destination.slot)) {
				if (DX12DescriptorSlotArrayUtils::EraseCurrentRecord(destination.heap, destination.slot, true)) {
					DX12DescriptorHeapStateUtils::PublishRangeValue(destination.heap, destination.slot, 0);
					scope.commitSet.Add(destination.owned);
					if constexpr (Counters)
						++scope.changedCalls;
				}
				return;
			}
		} else if (source.heap->chunkedSlots.ChunkExists(source.slot) &&
				destination.heap->chunkedSlots.ChunkExists(destination.slot) &&
				TryCopyCurrentDescriptorSlot<Detail, Counters>(scope, destination.heap, destination.slot,
					*source.heap, source.slot, destDescriptorRangeStart.ptr)) {
			return;
		}
	}
	const bool reverse = destDescriptorRangeStart.ptr > srcDescriptorRangeStart.ptr;
	// Chunk presence is cached per 4096-slot chunk boundary, so a contiguous
	// range pays two chunk-pointer loads per chunk instead of per slot.
	constexpr UINT kChunkSlots = DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots;
	UINT curSrcChunk = UINT_MAX;
	UINT curDstChunk = UINT_MAX;
	bool curSrcChunkOk = false;
	bool curDstChunkOk = false;
	// Seeded with this block's own sample above: re-reading it at the first
	// chunk boundary would only repeat a load taken a few instructions earlier,
	// and only the chunk fast path - which already proved both heaps resolved -
	// consults the flag at all.
	bool curDstMaterialized = destinationMaterialized;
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
		const UINT srcChunk = srcSlot / kChunkSlots;
		const UINT dstChunk = dstSlot / kChunkSlots;
		if (srcLiveForPalette && srcChunk != curSrcChunk) {
			curSrcChunk = srcChunk;
			curSrcChunkOk = chunkFast &&
				source.heap->chunkedSlots.ChunkExists(srcSlot);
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
			curDstChunkOk = chunkFast &&
				destination.heap->chunkedSlots.ChunkExists(dstSlot);
		}
		if (!srcLiveForPalette && chunkFast && curDstChunkOk && !curDstMaterialized) {
			if (DX12DescriptorSlotArrayUtils::EraseCurrentRecord(destination.heap, dstSlot, true)) {
				DX12DescriptorHeapStateUtils::PublishRangeValue(destination.heap, dstSlot, 0);
				scope.commitSet.Add(destination.owned);
				if constexpr (Counters)
					++scope.changedCalls;
			}
			continue;
		}
		const bool directCopy = chunkFast && curSrcChunkOk && curDstChunkOk && !curDstMaterialized;
		if (directCopy && TryCopyCurrentDescriptorSlot<Detail, Counters>(
				scope, destination.heap, dstSlot, *source.heap, srcSlot, destHandle))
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
	if constexpr (Counters) {
		if (blockTookLockedPath)
			++scope.lockedBlocks;
	}
	// The commit set spans the whole API call, not this block: the caller
	// commits after its last block.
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

	// Everything the expanded blocks share is prepared once here. Sampling the
	// mode gate per call matches this function's own entry gate below and the
	// contract every other gate in the shadow relies on: the mode can only turn
	// the lock-free chunk path off, and the per-block materialization reads
	// still gate that path, so a mid-call flip cannot be missed by more than the
	// blocks already in flight when it happens.
	DescriptorCopyCallScope scope;
	if constexpr (Detail)
		scope.sample = sample;
	scope.heapType = descriptorHeapsType;
	scope.nativePaletteOnly = DX12ResourceTrackingPolicyUtils::RecordsNativePaletteCopy(descriptorHeapsType);
	scope.recordLogical = scope.nativePaletteOnly ||
		DX12ResourceTrackingPolicyUtils::RecordsLogicalCopy(descriptorHeapsType, false);
	scope.recordMirror = DX12ResourceTrackingPolicyUtils::RecordsMirrorCopy(descriptorHeapsType, false);
	if (!scope.recordLogical && !scope.recordMirror)
		return;
	scope.reuseVersion = scope.nativePaletteOnly || Enabled(Gate::DescriptorReuse);
	scope.recordCbvs = Enabled(Gate::DescriptorCbv);

	scope.serializeSlots = DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess();
	UINT destRange = 0, srcRange = 0, destOffset = 0, srcOffset = 0;
	DescriptorCopyRun run;
	UINT increment = DX12DescriptorHeapShadowUtils::CachedIncrementForType(
		descriptorHeapsType);
	if (!increment && device) {
		increment = device->GetDescriptorHandleIncrementSize(descriptorHeapsType);
		DX12DescriptorHeapShadowUtils::CacheIncrementForType(
			descriptorHeapsType, increment);
	}
	if (!increment)
		return;
	// A cache hit already proved the increment was published; do not re-run
	// CacheIncrementForType's acquire probe for every descriptor-copy call.
	scope.increment = increment;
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
	if (!increment)
		return;
	// Single-block API call: the same per-call preparation, block recording and
	// single heap-version commit the multi-range path uses, with the range walk
	// reduced to this one block.
	DescriptorCopyCallScope scope;
	scope.heapType = descriptorHeapsType;
	scope.increment = increment;
	scope.nativePaletteOnly = DX12ResourceTrackingPolicyUtils::RecordsNativePaletteCopy(descriptorHeapsType);
	scope.recordLogical = scope.nativePaletteOnly ||
		DX12ResourceTrackingPolicyUtils::RecordsLogicalCopy(descriptorHeapsType, true);
	scope.recordMirror = DX12ResourceTrackingPolicyUtils::RecordsMirrorCopy(descriptorHeapsType, true);
	if (!scope.recordLogical && !scope.recordMirror)
		return;
	scope.reuseVersion = scope.nativePaletteOnly || Enabled(Gate::DescriptorReuse);
	scope.recordCbvs = Enabled(Gate::DescriptorCbv);
	scope.serializeSlots = DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess();
	if (DX12DiagProf::Enabled()) {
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

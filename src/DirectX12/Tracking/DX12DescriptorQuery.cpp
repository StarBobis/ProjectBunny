// DX12DescriptorQuery: descriptor summary, metadata snapshot and tracked-resource query API.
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
#include <intrin.h>



static void CompleteDescriptorSummaryResourceInfo(
	DX12DescriptorSummary *summary, bool resourceLockHeld, UINT64 *generation = nullptr,
	bool needCurrentState = true)
{
	if (!summary || !summary->resource)
		return;

	if (!resourceLockHeld && !needCurrentState) {
		D3D12_RESOURCE_DESC desc{};
		UINT64 gpuVa = 0;
		UINT heapType = 0;
		bool hasHeapType = false;
		UINT64 gen = 0;
		if (DX12LookupTrackedResourceFast(
				summary->resource, &desc, &gpuVa, &heapType, &hasHeapType, &gen)) {
			if (generation)
				*generation = gen;
			if (!summary->hasResourceDesc) {
				summary->resourceDesc = desc;
				summary->hasResourceDesc = true;
				if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
					summary->gpuVirtualAddress == 0)
					summary->gpuVirtualAddress = gpuVa;
			}
			if (!summary->hasResourceHeapType && hasHeapType) {
				summary->resourceHeapType = heapType;
				summary->hasResourceHeapType = true;
			}
		}
		return;
	}

	if (!resourceLockHeld)
		AcquireSRWLockShared(&gResourceLock);
	std::unordered_map<ID3D12Resource*, size_t>::iterator found =
		gResourceByPtr.find(summary->resource);
	if (found == gResourceByPtr.end() || found->second >= gResources.size()) {
		if (!resourceLockHeld)
			ReleaseSRWLockShared(&gResourceLock);
		return;
	}
	const ResourceRecord &resource = gResources[found->second];
	if (generation)
		*generation = resource.identityGeneration;
	if (!summary->hasResourceDesc) {
		summary->resourceDesc = resource.desc;
		summary->hasResourceDesc = true;
		if (summary->resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
			summary->gpuVirtualAddress == 0)
			summary->gpuVirtualAddress = resource.gpuVirtualAddress;
	}
	if (!summary->hasResourceHeapType && resource.hasHeapType) {
		summary->resourceHeapType = static_cast<UINT>(resource.heapType);
		summary->hasResourceHeapType = true;
	}
	if (!summary->hasCurrentState) {
		summary->currentState = static_cast<UINT>(resource.currentState);
		summary->hasCurrentState = resource.hasCurrentState;
		summary->stateTrackedByBarrier = resource.stateTrackedByBarrier;
	} else if (!summary->stateTrackedByBarrier && resource.stateTrackedByBarrier) {
		summary->currentState = static_cast<UINT>(resource.currentState);
		summary->hasCurrentState = resource.hasCurrentState;
		summary->stateTrackedByBarrier = true;
	}
	if (!resourceLockHeld)
		ReleaseSRWLockShared(&gResourceLock);
}

static bool CompleteDescriptorSummaryBufferGpuVaInfo(
	DX12DescriptorSummary *summary, UINT64 gpuVirtualAddress, UINT64 size,
	bool resourceLockHeld)
{
	if (!summary || summary->resource || gpuVirtualAddress == 0 || size == 0)
		return false;

	DX12BufferResourceSummary resource;
	const bool resolved = resourceLockHeld ?
		DX12FillBufferSummaryFromRecordLocked(gpuVirtualAddress, size, &resource) :
		DX12ResolveBufferResourceByGpuVa(gpuVirtualAddress, size, &resource);
	if (!resolved || !resource.resource || !resource.hasResourceDesc) {
		// CBV sizes are often aligned or stale relative to the currently tracked
		// resource extent. Resolve by address first, then clamp the view to the
		// known buffer range so hunting metadata can still dump the bytes that
		// actually exist.
		const bool addressResolved = resourceLockHeld ?
			DX12FillBufferSummaryFromRecordLocked(gpuVirtualAddress, 1, &resource) :
			DX12ResolveBufferResourceByGpuVa(gpuVirtualAddress, 1, &resource);
		if (!addressResolved || !resource.resource || !resource.hasResourceDesc)
			return false;
		if (resource.resourceDesc.Width > resource.resourceOffset) {
			const UINT64 available = resource.resourceDesc.Width - resource.resourceOffset;
			resource.viewSize = size < available ? size : available;
		}
	}

	summary->resource = resource.resource;
	summary->viewResourceGeneration = resource.resourceGeneration;
	summary->resourceDesc = resource.resourceDesc;
	summary->hasResourceDesc = resource.hasResourceDesc;
	summary->resourceHeapType = resource.resourceHeapType;
	summary->hasResourceHeapType = resource.hasResourceHeapType;
	summary->gpuVirtualAddress = gpuVirtualAddress;
	summary->resourceOffset = resource.resourceOffset;
	summary->viewSize = resource.viewSize ? resource.viewSize : size;
	summary->currentState = resource.currentState;
	summary->hasCurrentState = resource.hasCurrentState;
	summary->stateTrackedByBarrier = resource.stateTrackedByBarrier;
	return true;
}

static void FillDescriptorSummary(
	DX12DescriptorSummary *summary, const DescriptorRecord &record,
	bool completeResourceInfo = true, bool resourceLockHeld = false,
	bool completeBufferGpuVaInfo = true)
{
	if (!summary)
		return;

	summary->kind = record.kind;
	summary->cpuHandle = record.cpuHandle;
	summary->huntHash = record.descriptorHuntHash;
	summary->resource = record.resource;
	summary->viewResourceGeneration = record.viewResourceGeneration;
	summary->counterResource = record.counterResource;
	summary->resourceDesc = record.resourceDesc;
	summary->hasResourceDesc = record.hasResourceDesc;
	summary->resourceHeapType = record.resourceHeapType;
	summary->hasResourceHeapType = record.hasResourceHeapType;
	summary->gpuVirtualAddress = record.gpuVirtualAddress;
	summary->resourceOffset = record.resourceOffset;
	summary->viewSize = record.viewSize;
	summary->currentState = static_cast<UINT>(record.currentState);
	summary->hasCurrentState = record.hasCurrentState;
	summary->stateTrackedByBarrier = record.stateTrackedByBarrier;
	summary->hasDesc = record.hasDesc;
	if (completeResourceInfo)
		CompleteDescriptorSummaryResourceInfo(summary, resourceLockHeld);

	if (record.kindId == DescriptorKind::CBV_ID) {
		summary->cbvSize = record.cbv.SizeInBytes;
		summary->bufferViewOffset = summary->resourceOffset;
		summary->bufferViewBytes = summary->viewSize ? summary->viewSize : record.cbv.SizeInBytes;
		const UINT64 cbvGpuVa = record.cbv.BufferLocation ?
			record.cbv.BufferLocation : record.gpuVirtualAddress;
		const UINT64 cbvBytes = record.cbv.SizeInBytes ?
			record.cbv.SizeInBytes : record.viewSize;
		if (completeBufferGpuVaInfo && !summary->resource && cbvGpuVa && cbvBytes) {
			CompleteDescriptorSummaryBufferGpuVaInfo(
				summary, cbvGpuVa, cbvBytes, resourceLockHeld);
			summary->bufferViewOffset = summary->resourceOffset;
			summary->bufferViewBytes = summary->viewSize;
		}
	} else if (record.kindId == DescriptorKind::SRV_ID && record.hasDesc) {
		summary->srvDesc = record.srv;
		summary->hasSrvDesc = true;
		summary->viewFormat = static_cast<UINT>(record.srv.Format);
		summary->viewDimension = static_cast<UINT>(record.srv.ViewDimension);
		if (record.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
			summary->firstElement = record.srv.Buffer.FirstElement;
			summary->numElements = record.srv.Buffer.NumElements;
			summary->structureByteStride = record.srv.Buffer.StructureByteStride;
			summary->bufferViewRaw = (record.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
			summary->bufferViewOffset = record.resourceOffset;
			summary->bufferViewBytes = record.viewSize;
			if (summary->bufferViewBytes == 0 &&
					summary->hasResourceDesc &&
					summary->resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
					summary->resourceDesc.Width > summary->bufferViewOffset) {
				summary->bufferViewBytes =
					summary->resourceDesc.Width - summary->bufferViewOffset;
				if (summary->viewSize == 0)
					summary->viewSize = summary->bufferViewBytes;
			}
		}
	} else if (record.kindId == DescriptorKind::UAV_ID && record.hasDesc) {
		summary->viewFormat = static_cast<UINT>(record.uav.Format);
		summary->viewDimension = static_cast<UINT>(record.uav.ViewDimension);
		if (record.uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
			summary->firstElement = record.uav.Buffer.FirstElement;
			summary->numElements = record.uav.Buffer.NumElements;
			summary->structureByteStride = record.uav.Buffer.StructureByteStride;
			summary->bufferViewRaw = (record.uav.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
			summary->bufferViewOffset = record.resourceOffset;
			summary->bufferViewBytes = record.viewSize;
			if (summary->bufferViewBytes == 0 &&
					summary->hasResourceDesc &&
					summary->resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
					summary->resourceDesc.Width > summary->bufferViewOffset) {
				summary->bufferViewBytes =
					summary->resourceDesc.Width - summary->bufferViewOffset;
				if (summary->viewSize == 0)
					summary->viewSize = summary->bufferViewBytes;
			}
		}
	} else if (record.kindId == DescriptorKind::RTV_ID && record.hasDesc) {
		summary->viewFormat = static_cast<UINT>(record.rtv.Format);
		summary->viewDimension = static_cast<UINT>(record.rtv.ViewDimension);
	} else if (record.kindId == DescriptorKind::DSV_ID && record.hasDesc) {
		summary->viewFormat = static_cast<UINT>(record.dsv.Format);
		summary->viewDimension = static_cast<UINT>(record.dsv.ViewDimension);
	}
}

// Computes the draw-time hunt/override content hash at descriptor write
// time. It mirrors exactly what the draw prefilter would compute
// (DX12FindDescriptorSummaryByCpuHandle + DescriptorHuntHash), so the cached
// value is identical to a fresh computation while avoiding the per-draw
// device calls (CheckFeatureSupport / GetCopyableFootprints) that the
// fallback size calculation makes for every texture binding, every draw.
// Returns 0 when the record cannot be hashed deterministically (no resource,
// no view desc, CBV with unresolved buffer info); the draw path then
// recomputes as before.
uint32_t DX12ComputeDescriptorHuntHashWithRecord(
	ID3D12Device *device,
	const DescriptorRecord &record,
	const ResourceRecord *knownResource,
	UINT64 *resourceGeneration)
{
	if (resourceGeneration)
		*resourceGeneration = 0;
	if (!device || !record.resource || (!record.hasDesc && !resourceGeneration))
		return 0;
	DX12DescriptorSummary summary = {};
	FillDescriptorSummary(&summary, record, false, false, false);
	if (knownResource) {
		const UINT64 wrappedGen = std::atomic_ref<UINT64>(
			const_cast<UINT64 &>(knownResource->identityGeneration))
			.load(std::memory_order_acquire);
		if (wrappedGen) {
			if (resourceGeneration)
				*resourceGeneration = wrappedGen;
			if (!summary.hasResourceDesc) {
				summary.resourceDesc = knownResource->desc;
				summary.hasResourceDesc = true;
				if (knownResource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
					summary.gpuVirtualAddress == 0)
					summary.gpuVirtualAddress = knownResource->gpuVirtualAddress;
			}
			if (!summary.hasResourceHeapType && knownResource->hasHeapType) {
				summary.resourceHeapType = static_cast<UINT>(knownResource->heapType);
				summary.hasResourceHeapType = true;
			}
			return record.hasDesc ? DX12TextureHashUtils::DescriptorHuntHash(device, summary) : 0;
		}
	}
	CompleteDescriptorSummaryResourceInfo(&summary, false, resourceGeneration, false);
	if (resourceGeneration && !*resourceGeneration) {
		// The game can create a view before the worker registers its resource.
		// Resolve its identity before saving the descriptor or a later capture
		// cannot distinguish it from another resource at the same address.
		DX12ResourceCollectQueue::WaitForSubmittedSequence(
			DX12ResourceCollectQueue::LastSubmittedSequence(), "DescriptorResourceIdentity");
		CompleteDescriptorSummaryResourceInfo(&summary, false, resourceGeneration, false);
	}
	return record.hasDesc ? DX12TextureHashUtils::DescriptorHuntHash(device, summary) : 0;
}

uint32_t DX12ComputeDescriptorHuntHash(
	ID3D12Device *device, const DescriptorRecord &record, UINT64 *resourceGeneration)
{
	return DX12ComputeDescriptorHuntHashWithRecord(device, record, nullptr, resourceGeneration);
}

struct MetadataSnapshotCache
{
	bool enabled = false;
	bool populated = false;
	bool building = false;
	std::vector<DX12RootSignatureSummary> rootSignatures;
	std::vector<DX12DescriptorSummary> descriptors;
	std::vector<DX12PsoRootSummary> psoRoots;
	std::vector<DX12DescriptorHeapSummary> descriptorHeaps;
};

static thread_local MetadataSnapshotCache tMetadataSnapshotCache;

static void CopyCachedMetadataSnapshot(
	const MetadataSnapshotCache &cache,
	std::vector<DX12RootSignatureSummary> *rootSignatures,
	std::vector<DX12DescriptorSummary> *descriptors,
	std::vector<DX12PsoRootSummary> *psoRoots,
	std::vector<DX12DescriptorHeapSummary> *descriptorHeaps)
{
	if (rootSignatures)
		*rootSignatures = cache.rootSignatures;
	if (descriptors)
		*descriptors = cache.descriptors;
	if (psoRoots)
		*psoRoots = cache.psoRoots;
	if (descriptorHeaps)
		*descriptorHeaps = cache.descriptorHeaps;
}

static void BuildResourceMetadataSnapshot(
	std::vector<DX12RootSignatureSummary> *rootSignatures,
	std::vector<DX12DescriptorSummary> *descriptors,
	std::vector<DX12PsoRootSummary> *psoRoots,
	std::vector<DX12DescriptorHeapSummary> *descriptorHeaps);

void DX12BeginFrameAnalysisMetadataCache()
{
	tMetadataSnapshotCache = MetadataSnapshotCache();
	tMetadataSnapshotCache.enabled = true;
}

void DX12EndFrameAnalysisMetadataCache()
{
	tMetadataSnapshotCache = MetadataSnapshotCache();
}

void DX12GetResourceMetadataSnapshot(
	std::vector<DX12RootSignatureSummary> *rootSignatures,
	std::vector<DX12DescriptorSummary> *descriptors,
	std::vector<DX12PsoRootSummary> *psoRoots)
{
	DX12GetResourceMetadataSnapshot(rootSignatures, descriptors, psoRoots, nullptr);
}

void DX12GetResourceMetadataSnapshot(
	std::vector<DX12RootSignatureSummary> *rootSignatures,
	std::vector<DX12DescriptorSummary> *descriptors,
	std::vector<DX12PsoRootSummary> *psoRoots,
	std::vector<DX12DescriptorHeapSummary> *descriptorHeaps)
{
	// The unused descriptor snapshot drain path was removed.
	MetadataSnapshotCache &cache = tMetadataSnapshotCache;
	if (cache.enabled && !cache.building) {
		if (!cache.populated) {
			cache.building = true;
			// FrameAnalysis has several exporters that all need the same
			// descriptor inventory. Build it once per dump thread; per-export
			// million-slot rescans were the dominant F8 stall.
			BuildResourceMetadataSnapshot(
				&cache.rootSignatures, &cache.descriptors,
				&cache.psoRoots, &cache.descriptorHeaps);
			cache.building = false;
			cache.populated = true;
		}
		CopyCachedMetadataSnapshot(
			cache, rootSignatures, descriptors, psoRoots, descriptorHeaps);
		DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotCacheHit",
			"\"roots\":%zu,\"descriptors\":%zu,\"psoRoots\":%zu,\"heaps\":%zu,\"wantRoots\":%u,\"wantDescriptors\":%u,\"wantPsoRoots\":%u,\"wantHeaps\":%u",
			cache.rootSignatures.size(), cache.descriptors.size(),
			cache.psoRoots.size(), cache.descriptorHeaps.size(),
			rootSignatures ? 1 : 0,
			descriptors ? 1 : 0,
			psoRoots ? 1 : 0,
			descriptorHeaps ? 1 : 0);
		return;
	}

	BuildResourceMetadataSnapshot(rootSignatures, descriptors, psoRoots, descriptorHeaps);
}

static void BuildResourceMetadataSnapshot(
	std::vector<DX12RootSignatureSummary> *rootSignatures,
	std::vector<DX12DescriptorSummary> *descriptors,
	std::vector<DX12PsoRootSummary> *psoRoots,
	std::vector<DX12DescriptorHeapSummary> *descriptorHeaps)
{
	if (descriptors && !DX12StageGates::CompleteLogical()) {
		descriptors->clear();
		descriptors = nullptr;
	}
	AcquireSRWLockShared(&gResourceLock);
	// Snapshot pointers must remain stable while sparse heap maps can rehash.
	// This path is frame-analysis only, so take a coherent exclusive snapshot
	// instead of adding synchronization cost to normal Mod descriptor writes.
	AcquireSRWLockExclusive(&gDescriptorLock);
	std::vector<const DescriptorRecord*> liveDescriptors;
	std::vector<DescriptorRecord> heapDescriptors;
	std::unordered_set<SIZE_T> heapDescriptorHandles;
	size_t liveDescriptorCount = 0;
	for (const auto &entry : gDescriptorHeaps) {
		if (!entry)
			continue;
		const DescriptorHeapRecord &heap = *entry;
		liveDescriptorCount += static_cast<size_t>(
			DX12DescriptorSlotArrayUtils::ReadLiveSlots(&heap));
	}
	liveDescriptors.reserve(liveDescriptorCount + gDescriptorByCpuHandle.size());
	heapDescriptors.reserve(liveDescriptorCount);
	heapDescriptorHandles.reserve(liveDescriptorCount);
	for (const auto &entry : gDescriptorHeaps) {
		if (!entry)
			continue;
		DescriptorHeapRecord &heap = *entry;
		DescriptorHeapRecord::StateLocks *stateLocks = heap.stateLocks.get();
		if (stateLocks)
			stateLocks->LockAllExclusive();
		if (stateLocks && !stateLocks->IsActive()) {
			stateLocks->UnlockAllExclusive();
			continue;
		}
		// Chunked current values exist only before whole-heap materialization;
		// after it the dense vectors below are the authoritative snapshot.
		if (!heap.IsMaterialized()) {
			heap.chunkedSlots.ForEachOccupied(
				[&heapDescriptors, &heapDescriptorHandles](
					uint32_t slot, const DescriptorRecord &value) {
					heapDescriptors.push_back(DescriptorRecord());
					DX12DescriptorSlotArrayUtils::CopyRecordValueForSlot(
						&heapDescriptors.back(), value, value.cpuHandle);
					heapDescriptorHandles.insert(value.cpuHandle);
				});
		}
		if (heap.hasCompactNativePalette.load(std::memory_order_acquire)) {
			const SIZE_T baseCpu = heap.cpuStart;
			const UINT stride = heap.increment;
			heap.compactNativePaletteSlots.ForEachOccupied(
				[&heapDescriptors, &heapDescriptorHandles, baseCpu, stride](
					uint32_t slot,
					const DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::PackedSlot &packed) {
					const SIZE_T handle = baseCpu + static_cast<SIZE_T>(slot) * stride;
					if (heapDescriptorHandles.contains(handle))
						return;
					DescriptorRecord unpacked;
					DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::UnpackToDescriptorRecord(
						packed, handle, &unpacked);
					heapDescriptors.push_back(std::move(unpacked));
					heapDescriptorHandles.insert(handle);
				});
		}
		for (UINT slot = 0; slot < heap.occupied.size() && slot < heap.slots.size(); ++slot) {
			if (!heap.occupied[slot])
				continue;
			heapDescriptors.push_back(DescriptorRecord());
			DX12DescriptorSlotArrayUtils::CopyRecordValueForSlot(
				&heapDescriptors.back(), heap.slots[slot],
				heap.slots[slot].cpuHandle);
			heapDescriptorHandles.insert(heap.slots[slot].cpuHandle);
		}
		if (stateLocks)
			stateLocks->UnlockAllExclusive();
	}
	for (const DescriptorRecord &record : heapDescriptors)
		liveDescriptors.push_back(&record);
	for (const std::pair<const SIZE_T, DescriptorRecord> &entry : gDescriptorByCpuHandle) {
		if (heapDescriptorHandles.find(entry.first) != heapDescriptorHandles.end())
			continue;
		liveDescriptors.push_back(&entry.second);
	}

	size_t descriptorStateKnown = 0;
	size_t cbvDescriptors = 0;
	size_t srvDescriptors = 0;
	size_t uavDescriptors = 0;
	size_t rtvDescriptors = 0;
	size_t dsvDescriptors = 0;
	size_t textureDescriptors = 0;
	for (const DescriptorRecord *recordPtr : liveDescriptors) {
		const DescriptorRecord &record = *recordPtr;
		bool hasCurrentState = record.hasCurrentState;
		if (!hasCurrentState && record.resource) {
			std::unordered_map<ID3D12Resource*, size_t>::iterator foundResource =
				gResourceByPtr.find(record.resource);
			if (foundResource != gResourceByPtr.end() &&
				foundResource->second < gResources.size()) {
				hasCurrentState = gResources[foundResource->second].hasCurrentState;
			}
		}
		if (hasCurrentState)
			descriptorStateKnown++;
		D3D12_RESOURCE_DESC resourceDesc = record.resourceDesc;
		bool hasResourceDesc = record.hasResourceDesc;
		if (!hasResourceDesc && record.resource) {
			std::unordered_map<ID3D12Resource*, size_t>::iterator foundResource =
				gResourceByPtr.find(record.resource);
			if (foundResource != gResourceByPtr.end() &&
				foundResource->second < gResources.size()) {
				resourceDesc = gResources[foundResource->second].desc;
				hasResourceDesc = true;
			}
		}
		if (record.kindId == DescriptorKind::CBV_ID)
			cbvDescriptors++;
		else if (record.kindId == DescriptorKind::SRV_ID)
			srvDescriptors++;
		else if (record.kindId == DescriptorKind::UAV_ID)
			uavDescriptors++;
		else if (record.kindId == DescriptorKind::RTV_ID)
			rtvDescriptors++;
		else if (record.kindId == DescriptorKind::DSV_ID)
			dsvDescriptors++;
		if (hasResourceDesc &&
			resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
			textureDescriptors++;
	}
	DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotBegin",
		"\"roots\":%zu,\"descriptors\":%zu,\"descriptorStates\":%zu,"
		"\"resources\":%zu,\"resourceSlots\":%zu,\"resourcesFromCreate\":%llu,"
		"\"psoRoots\":%zu,\"heaps\":%zu,\"cbv\":%zu,\"srv\":%zu,\"uav\":%zu,\"rtv\":%zu,\"dsv\":%zu,\"texture\":%zu,\"wantRoots\":%u,\"wantDescriptors\":%u,\"wantPsoRoots\":%u,\"wantHeaps\":%u",
		gRootSignatures.size(), liveDescriptors.size(), descriptorStateKnown,
		gLiveResourceCount, gResources.size(),
		static_cast<unsigned long long>(gResourcesRecordedFromCreate),
		gPsoRoots.size(), gDescriptorHeaps.size(),
		cbvDescriptors, srvDescriptors, uavDescriptors, rtvDescriptors, dsvDescriptors,
		textureDescriptors,
		rootSignatures ? 1 : 0,
		descriptors ? 1 : 0,
		psoRoots ? 1 : 0,
		descriptorHeaps ? 1 : 0);
	DX12_LOG("DX12MetadataSnapshot",
		"descriptors=%zu,cbv=%zu,srv=%zu,uav=%zu,rtv=%zu,dsv=%zu,texture=%zu,resources=%zu,resourceSlots=%zu,heaps=%zu",
		liveDescriptors.size(), cbvDescriptors, srvDescriptors, uavDescriptors,
		rtvDescriptors, dsvDescriptors, textureDescriptors,
		gLiveResourceCount, gResources.size(), gDescriptorHeaps.size());

	if (rootSignatures) {
		rootSignatures->clear();
		rootSignatures->reserve(gRootSignatures.size());
		for (const RootSignatureRecord &record : gRootSignatures) {
			DX12RootSignatureSummary summary;
			summary.rootSignature = record.rootSignature;
			summary.hash = record.hash;
			summary.size = record.size;
			summary.nodeMask = record.nodeMask;
			summary.version = record.version;
			summary.registrationGeneration = record.registrationGeneration;
			summary.flags = record.flags;
			summary.parsed = record.parsed;
			summary.parameters = record.parameters;
			summary.staticSamplers = record.staticSamplers;
			rootSignatures->push_back(summary);
		}
		DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotCopied",
			"\"kind\":\"roots\",\"count\":%zu", rootSignatures->size());
	}

	if (descriptors) {
		descriptors->clear();
		descriptors->reserve(liveDescriptors.size());
		size_t copiedBufferDescriptors = 0;
		size_t copiedCbvBufferDescriptors = 0;
		size_t copiedSrvBufferDescriptors = 0;
		size_t copiedUavBufferDescriptors = 0;
		size_t copiedCbvUnresolvedGpuVaDescriptors = 0;
		size_t copiedCbvMissingGpuVaDescriptors = 0;
		size_t copiedCbvMissingSizeDescriptors = 0;
		size_t cbvResolvedByAddressOnly = 0;
		size_t cbvAfterRangeMisses = 0;
		size_t cbvNoLowerBufferMisses = 0;
		size_t cbvOtherResolveMisses = 0;
		size_t cbvResolveSamples = 0;
		for (const DescriptorRecord *recordPtr : liveDescriptors) {
			DX12DescriptorSummary summary;
			FillDescriptorSummary(&summary, *recordPtr, true, true);
			if (summary.hasResourceDesc &&
				summary.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				copiedBufferDescriptors++;
				if (summary.kind == DescriptorKind::CBV) {
					copiedCbvBufferDescriptors++;
					if (recordPtr->cbv.SizeInBytes && summary.viewSize &&
						summary.viewSize < recordPtr->cbv.SizeInBytes)
						cbvResolvedByAddressOnly++;
				}
				else if (summary.kind == DescriptorKind::SRV)
					copiedSrvBufferDescriptors++;
				else if (summary.kind == DescriptorKind::UAV)
					copiedUavBufferDescriptors++;
			} else if (summary.kind == DescriptorKind::CBV &&
					summary.gpuVirtualAddress && !summary.resource) {
				copiedCbvUnresolvedGpuVaDescriptors++;
				UINT64 nearestBegin = 0;
				UINT64 nearestEnd = 0;
				UINT64 nearestResource = 0;
				const UINT64 cbvSize = summary.cbvSize ? summary.cbvSize : summary.viewSize;
				const char *reason = DX12DiagnoseBufferResolveByGpuVaLocked(
					summary.gpuVirtualAddress, cbvSize ? cbvSize : 1,
					&nearestBegin, &nearestEnd, &nearestResource);
				if (!strcmp(reason, "after_range"))
					cbvAfterRangeMisses++;
				else if (!strcmp(reason, "no_lower_buffer"))
					cbvNoLowerBufferMisses++;
				else
					cbvOtherResolveMisses++;
				if (cbvResolveSamples < 16) {
					DX12FrameAnalysis::LogJsonFunc("CBVResolveMissSample",
						"\"gpuVa\":\"0x%llX\",\"size\":%llu,\"reason\":\"%s\",\"nearestBegin\":\"0x%llX\",\"nearestEnd\":\"0x%llX\",\"nearestResource\":\"0x%llX\",\"bufferIndexSize\":%zu,\"resourceSlots\":%zu",
						static_cast<unsigned long long>(summary.gpuVirtualAddress),
						static_cast<unsigned long long>(cbvSize),
						reason,
						static_cast<unsigned long long>(nearestBegin),
						static_cast<unsigned long long>(nearestEnd),
						static_cast<unsigned long long>(nearestResource),
						gBufferResourceByGpuVa.size(), gResources.size());
					cbvResolveSamples++;
				}
			} else if (summary.kind == DescriptorKind::CBV && !summary.gpuVirtualAddress) {
				copiedCbvMissingGpuVaDescriptors++;
			} else if (summary.kind == DescriptorKind::CBV && !summary.viewSize && !summary.cbvSize) {
				copiedCbvMissingSizeDescriptors++;
			}
			descriptors->push_back(summary);
		}
		DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotCopied",
			"\"kind\":\"descriptors\",\"count\":%zu", descriptors->size());
		DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotDescriptorResources",
			"\"descriptors\":%zu,\"buffer\":%zu,\"cbvBuffer\":%zu,\"srvBuffer\":%zu,\"uavBuffer\":%zu,\"cbvUnresolvedGpuVa\":%zu,\"cbvMissingGpuVa\":%zu,\"cbvMissingSize\":%zu,\"cbvResolvedByAddressOnly\":%zu,\"cbvAfterRangeMisses\":%zu,\"cbvNoLowerBufferMisses\":%zu,\"cbvOtherResolveMisses\":%zu,\"bufferIndexSize\":%zu",
			descriptors->size(), copiedBufferDescriptors,
			copiedCbvBufferDescriptors, copiedSrvBufferDescriptors,
			copiedUavBufferDescriptors, copiedCbvUnresolvedGpuVaDescriptors,
			copiedCbvMissingGpuVaDescriptors, copiedCbvMissingSizeDescriptors,
			cbvResolvedByAddressOnly, cbvAfterRangeMisses, cbvNoLowerBufferMisses,
			cbvOtherResolveMisses, gBufferResourceByGpuVa.size());
	}

	if (psoRoots) {
		psoRoots->clear();
		psoRoots->reserve(gPsoRoots.size());
		for (const PsoRootRecord &record : gPsoRoots) {
			DX12PsoRootSummary summary;
			summary.psoIndex = record.psoIndex;
			summary.kind = record.kind;
			summary.pipelineState = record.pipelineState;
			summary.rootSignature = record.rootSignature;
			psoRoots->push_back(summary);
		}
		DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotCopied",
			"\"kind\":\"psoRoots\",\"count\":%zu", psoRoots->size());
	}

	if (descriptorHeaps) {
		descriptorHeaps->clear();
		descriptorHeaps->reserve(gDescriptorHeaps.size());
		for (const auto &entry : gDescriptorHeaps) {
			if (!entry)
				continue;
			const DescriptorHeapRecord &record = *entry;
			DX12DescriptorHeapSummary summary;
			summary.heap = record.heap;
			summary.type = static_cast<UINT>(record.desc.Type);
			summary.numDescriptors = record.desc.NumDescriptors;
			summary.flags = static_cast<UINT>(record.desc.Flags);
			summary.nodeMask = record.desc.NodeMask;
			summary.cpuStart = record.cpuStart;
			summary.gpuStart = record.gpuStart;
			summary.increment = record.increment;
			descriptorHeaps->push_back(summary);
		}
		DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotCopied",
			"\"kind\":\"heaps\",\"count\":%zu", descriptorHeaps->size());
	}

	ReleaseSRWLockExclusive(&gDescriptorLock);
	ReleaseSRWLockShared(&gResourceLock);
	DX12FrameAnalysis::LogJsonFunc("MetadataSnapshotComplete", nullptr);
}

bool DX12FindDescriptorSummaryByCpuHandle(
	SIZE_T cpuHandle, DX12DescriptorSummary *summary)
{
	if (!DX12FindDescriptorSummaryByCpuHandleLight(cpuHandle, summary))
		return false;
	CompleteDescriptorSummaryResourceInfo(summary, false);
	if (summary->kind == DescriptorKind::CBV && !summary->resource) {
		const UINT64 cbvGpuVa = summary->gpuVirtualAddress;
		const UINT64 cbvBytes = summary->cbvSize ? summary->cbvSize : summary->viewSize;
		if (cbvGpuVa && cbvBytes) {
			CompleteDescriptorSummaryBufferGpuVaInfo(summary, cbvGpuVa, cbvBytes, false);
			summary->bufferViewOffset = summary->resourceOffset;
			summary->bufferViewBytes = summary->viewSize;
		}
	}
	return true;
}

bool DX12FindDescriptorSummaryByCpuHandleLight(
	SIZE_T cpuHandle, DX12DescriptorSummary *summary)
{
	if (!cpuHandle || !summary || !DX12StageGates::CompleteLogicalViews())
		return false;
	const bool includeCbvs = DX12StageGates::CompleteLogical();

	// Try heap slot via ShadowUtils first (per-heap lock, no global contention)
	DescriptorRecord shadowRecord;
	if (DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(cpuHandle,
			D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, &shadowRecord)) {
		if (!includeCbvs && shadowRecord.kindId == DescriptorKind::CBV_ID)
			return false;
		FillDescriptorSummary(summary, shadowRecord, false, false, false);
		return true;
	}
	AcquireSRWLockShared(&gDescriptorLock);
	if (DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlotLocked(
			cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES, &shadowRecord)) {
		const bool readable = includeCbvs || shadowRecord.kindId != DescriptorKind::CBV_ID;
		if (readable)
			FillDescriptorSummary(summary, shadowRecord, false, false, false);
		ReleaseSRWLockShared(&gDescriptorLock);
		return readable;
	}

	std::unordered_map<SIZE_T, DescriptorRecord>::iterator found =
		gDescriptorByCpuHandle.find(cpuHandle);
	if (found != gDescriptorByCpuHandle.end() &&
		(includeCbvs || found->second.kindId != DescriptorKind::CBV_ID)) {
		FillDescriptorSummary(summary, found->second, false, false, false);
		ReleaseSRWLockShared(&gDescriptorLock);
		return true;
	}

	ReleaseSRWLockShared(&gDescriptorLock);
	return false;
}

namespace {
struct NativePaletteSlotPod
{
	bool valid = false;
	UINT kindId = 0;
	SIZE_T cpuHandle = 0;
	uint32_t descriptorHuntHash = 0;
	ID3D12Resource *resource = nullptr;
	UINT64 viewResourceGeneration = 0;
	ID3D12Resource *counterResource = nullptr;
	D3D12_RESOURCE_DESC resourceDesc = {};
	bool hasResourceDesc = false;
	UINT resourceHeapType = 0;
	bool hasResourceHeapType = false;
	UINT64 gpuVirtualAddress = 0;
	UINT64 resourceOffset = 0;
	UINT64 viewSize = 0;
	D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
	bool hasCurrentState = false;
	bool stateTrackedByBarrier = false;
	bool hasDesc = false;
	DX12DescriptorViewPayload payload;
};

static std::string_view DescriptorKindNameFromId(UINT kindId)
{
	switch (kindId) {
	case DescriptorKind::CBV_ID: return DescriptorKind::CBV;
	case DescriptorKind::SRV_ID: return DescriptorKind::SRV;
	case DescriptorKind::UAV_ID: return DescriptorKind::UAV;
	case DescriptorKind::RTV_ID: return DescriptorKind::RTV;
	case DescriptorKind::DSV_ID: return DescriptorKind::DSV;
	case DescriptorKind::Sampler_ID: return DescriptorKind::Sampler;
	default: return {};
	}
}

static void ExtractNativePaletteSlotPod(
	const DescriptorRecord &src, UINT expectedKindId, NativePaletteSlotPod *out)
{
	out->valid = false;
	if (src.staticReplacement.get() != nullptr)
		return;
	const UINT kindId = src.kindId;
	if (expectedKindId != 0 && kindId != expectedKindId)
		return;
	if (!src.resource || !src.viewResourceGeneration)
		return;
	out->valid = true;
	out->kindId = kindId;
	out->cpuHandle = src.cpuHandle;
	out->descriptorHuntHash = src.descriptorHuntHash;
	out->resource = src.resource;
	out->viewResourceGeneration = src.viewResourceGeneration;
	out->counterResource = src.counterResource;
	out->hasResourceDesc = src.hasResourceDesc;
	if (out->hasResourceDesc)
		out->resourceDesc = src.resourceDesc;
	out->resourceHeapType = src.resourceHeapType;
	out->hasResourceHeapType = src.hasResourceHeapType;
	out->gpuVirtualAddress = src.gpuVirtualAddress;
	out->resourceOffset = src.resourceOffset;
	out->viewSize = src.viewSize;
	out->currentState = src.currentState;
	out->hasCurrentState = src.hasCurrentState;
	out->stateTrackedByBarrier = src.stateTrackedByBarrier;
	out->hasDesc = src.hasDesc;
	if (kindId == DescriptorKind::CBV_ID) {
		out->payload.cbv = src.cbv;
	} else if (kindId == DescriptorKind::SRV_ID && out->hasDesc) {
		out->payload.srv = src.srv;
	} else if (kindId == DescriptorKind::UAV_ID && out->hasDesc) {
		out->payload.uav = src.uav;
	} else if (kindId == DescriptorKind::RTV_ID && out->hasDesc) {
		out->payload.rtv = src.rtv;
	} else if (kindId == DescriptorKind::DSV_ID && out->hasDesc) {
		out->payload.dsv = src.dsv;
	}
}
}

bool DX12FindNativePaletteViewInHeap(
	DescriptorHeapRecord *heapRecord, UINT slot, SIZE_T cpuHandle,
	UINT expectedKindId, DX12DescriptorSummary *summary)
{
	if (!heapRecord || !summary || slot >= heapRecord->desc.NumDescriptors ||
		!heapRecord->stateLocks || !heapRecord->stateLocks->IsActive())
		return false;

	NativePaletteSlotPod pod{};
	bool readOk = false;
	if (!heapRecord->IsMaterialized() &&
		!DX12ResourceTrackingPolicyUtils::NeedsSerializedDescriptorAccess() &&
		DX12DescriptorHeapStateUtils::NeedsSlotIdentity(heapRecord)) {
		const auto *chunk = heapRecord->chunkedSlots.ChunkForSlot(slot);
		if (!chunk) {
			if (!heapRecord->IsMaterialized() &&
				!heapRecord->hasCompactNativePalette.load(std::memory_order_acquire))
				return false;
		} else {
			const uint32_t off = slot & (DX12ChunkedDescriptorStore<DescriptorRecord>::ChunkSlots - 1);
			for (UINT attempt = 0; attempt < 4; ++attempt) {
				DescriptorHeapRecord::StateLocks::SlotIdentity before;
				if (!heapRecord->stateLocks->ObserveSlotIdentity(slot, &before))
					break;
				const bool occupied = chunk->occupied[off] != 0;
				if (occupied)
					ExtractNativePaletteSlotPod(chunk->values[off], expectedKindId, &pod);
				else
					pod.valid = false;
				DescriptorHeapRecord::StateLocks::SlotIdentity after;
				if (heapRecord->stateLocks->ObserveSlotIdentity(slot, &after) &&
					before.version == after.version) {
					if (!occupied || !pod.valid) {
						if (!occupied && heapRecord->hasCompactNativePalette.load(std::memory_order_acquire))
							break;
						return false;
					}
					readOk = true;
					break;
				}
			}
			if (!readOk && !heapRecord->hasCompactNativePalette.load(std::memory_order_acquire))
				return false;
		}
	}

	if (!readOk && heapRecord->hasCompactNativePalette.load(std::memory_order_acquire)) {
		DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::PackedSlot packed{};
		if (heapRecord->TryReadCompactNativePaletteLockFree(slot, &packed)) {
			const bool isUav =
				(packed.flagsAndKind & DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::kFlagIsUav) != 0;
			const UINT kindId = isUav ? DescriptorKind::UAV_ID : DescriptorKind::SRV_ID;
			if (expectedKindId == 0 || kindId == expectedKindId) {
				const bool isRaw =
					(packed.flagsAndKind & DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::kFlagRaw) != 0;
				pod.valid = true;
				pod.kindId = kindId;
				pod.cpuHandle = cpuHandle;
				pod.descriptorHuntHash = packed.descriptorHuntHash;
				pod.resource = packed.resource;
				pod.viewResourceGeneration = packed.viewResourceGeneration;
				pod.resourceOffset = packed.resourceOffset;
				pod.viewSize = packed.viewSize;
				pod.hasDesc = true;
				if (isUav) {
					pod.payload.uav = {};
					pod.payload.uav.Format = static_cast<DXGI_FORMAT>(packed.viewFormat);
					pod.payload.uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
					pod.payload.uav.Buffer.FirstElement = packed.firstElement;
					pod.payload.uav.Buffer.NumElements = packed.numElements;
					pod.payload.uav.Buffer.StructureByteStride = packed.structureByteStride;
					pod.payload.uav.Buffer.Flags = isRaw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
				} else {
					pod.payload.srv = {};
					pod.payload.srv.Format = static_cast<DXGI_FORMAT>(packed.viewFormat);
					pod.payload.srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
					pod.payload.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					pod.payload.srv.Buffer.FirstElement = packed.firstElement;
					pod.payload.srv.Buffer.NumElements = packed.numElements;
					pod.payload.srv.Buffer.StructureByteStride = packed.structureByteStride;
					pod.payload.srv.Buffer.Flags = isRaw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
				}
				readOk = true;
			}
		}
	}

	if (!readOk) {
		SRWLOCK *lock = heapRecord->stateLocks->LockForSlot(slot);
		if (!lock)
			return false;
		DX12_LOCK_ACQUIRE_SHARED(lock, "Lock.Desc.HeapShared");
		if (heapRecord->stateLocks->IsActive()) {
			const auto access = DX12DescriptorSlotArrayUtils::LoadCurrentSlotAccess(*heapRecord, slot, false);
			if (access.occupied && access.value)
				ExtractNativePaletteSlotPod(*access.value, expectedKindId, &pod);
		}
		ReleaseSRWLockShared(lock);
		if (!pod.valid)
			return false;
	}

	summary->kind = DescriptorKindNameFromId(pod.kindId);
	summary->cpuHandle = pod.cpuHandle ? pod.cpuHandle : cpuHandle;
	summary->huntHash = pod.descriptorHuntHash;
	summary->resource = pod.resource;
	summary->viewResourceGeneration = pod.viewResourceGeneration;
	summary->counterResource = pod.counterResource;
	if (pod.hasResourceDesc)
		summary->resourceDesc = pod.resourceDesc;
	else
		summary->resourceDesc = {};
	summary->hasResourceDesc = pod.hasResourceDesc;
	summary->resourceHeapType = pod.resourceHeapType;
	summary->hasResourceHeapType = pod.hasResourceHeapType;
	summary->gpuVirtualAddress = pod.gpuVirtualAddress;
	summary->resourceOffset = pod.resourceOffset;
	summary->viewSize = pod.viewSize;
	summary->currentState = static_cast<UINT>(pod.currentState);
	summary->hasCurrentState = pod.hasCurrentState;
	summary->stateTrackedByBarrier = pod.stateTrackedByBarrier;
	summary->hasDesc = pod.hasDesc;
	summary->hasSrvDesc = false;
	summary->viewFormat = 0;
	summary->viewDimension = 0;
	summary->cbvSize = 0;
	summary->firstElement = 0;
	summary->numElements = 0;
	summary->structureByteStride = 0;
	summary->bufferViewRaw = false;
	summary->bufferViewOffset = 0;
	summary->bufferViewBytes = 0;

	if (!summary->resource)
		return false;
	{
		UINT64 generation = 0;
		D3D12_RESOURCE_DESC desc{};
		UINT64 gpuVa = 0;
		UINT heapType = 0;
		bool hasHeapType = false;
		if (!DX12LookupTrackedResourceFast(
				summary->resource, &desc, &gpuVa, &heapType, &hasHeapType, &generation) ||
			!generation || generation != pod.viewResourceGeneration) {
			return false;
		}
		if (!summary->hasResourceDesc) {
			summary->resourceDesc = desc;
			summary->hasResourceDesc = true;
			if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && summary->gpuVirtualAddress == 0)
				summary->gpuVirtualAddress = gpuVa;
		}
		if (!summary->hasResourceHeapType && hasHeapType) {
			summary->resourceHeapType = heapType;
			summary->hasResourceHeapType = true;
		}
	}

	if (pod.kindId == DescriptorKind::CBV_ID) {
		summary->cbvSize = pod.payload.cbv.SizeInBytes;
		summary->bufferViewOffset = summary->resourceOffset;
		summary->bufferViewBytes = summary->viewSize ? summary->viewSize : pod.payload.cbv.SizeInBytes;
	} else if (pod.kindId == DescriptorKind::SRV_ID && pod.hasDesc) {
		summary->srvDesc = pod.payload.srv;
		summary->hasSrvDesc = true;
		summary->viewFormat = static_cast<UINT>(pod.payload.srv.Format);
		summary->viewDimension = static_cast<UINT>(pod.payload.srv.ViewDimension);
		if (pod.payload.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
			summary->firstElement = pod.payload.srv.Buffer.FirstElement;
			summary->numElements = pod.payload.srv.Buffer.NumElements;
			summary->structureByteStride = pod.payload.srv.Buffer.StructureByteStride;
			summary->bufferViewRaw = (pod.payload.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
			summary->bufferViewOffset = pod.resourceOffset;
			summary->bufferViewBytes = pod.viewSize;
			if (summary->bufferViewBytes == 0 &&
				summary->hasResourceDesc &&
				summary->resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
				summary->resourceDesc.Width > summary->bufferViewOffset) {
				summary->bufferViewBytes = summary->resourceDesc.Width - summary->bufferViewOffset;
				if (summary->viewSize == 0)
					summary->viewSize = summary->bufferViewBytes;
			}
		}
	} else if (pod.kindId == DescriptorKind::UAV_ID && pod.hasDesc) {
		summary->viewFormat = static_cast<UINT>(pod.payload.uav.Format);
		summary->viewDimension = static_cast<UINT>(pod.payload.uav.ViewDimension);
		if (pod.payload.uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
			summary->firstElement = pod.payload.uav.Buffer.FirstElement;
			summary->numElements = pod.payload.uav.Buffer.NumElements;
			summary->structureByteStride = pod.payload.uav.Buffer.StructureByteStride;
			summary->bufferViewRaw = (pod.payload.uav.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
			summary->bufferViewOffset = pod.resourceOffset;
			summary->bufferViewBytes = pod.viewSize;
			if (summary->bufferViewBytes == 0 &&
				summary->hasResourceDesc &&
				summary->resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
				summary->resourceDesc.Width > summary->bufferViewOffset) {
				summary->bufferViewBytes = summary->resourceDesc.Width - summary->bufferViewOffset;
				if (summary->viewSize == 0)
					summary->viewSize = summary->bufferViewBytes;
			}
		}
	} else if (pod.kindId == DescriptorKind::RTV_ID && pod.hasDesc) {
		summary->viewFormat = static_cast<UINT>(pod.payload.rtv.Format);
		summary->viewDimension = static_cast<UINT>(pod.payload.rtv.ViewDimension);
	} else if (pod.kindId == DescriptorKind::DSV_ID && pod.hasDesc) {
		summary->viewFormat = static_cast<UINT>(pod.payload.dsv.Format);
		summary->viewDimension = static_cast<UINT>(pod.payload.dsv.ViewDimension);
	}
	return true;
}

bool DX12FindNativePaletteView(SIZE_T cpuHandle, DX12DescriptorSummary *summary)
{
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews))
		return DX12FindDescriptorSummaryByCpuHandle(cpuHandle, summary);
	if (!cpuHandle || !summary)
		return false;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw rawSlot;
	if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
			cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &rawSlot) || !rawSlot.heap)
		return false;
	return DX12FindNativePaletteViewInHeap(rawSlot.heap, rawSlot.slot, cpuHandle, 0, summary);
}

bool DX12FindNativeTexture2DSrv(SIZE_T cpuHandle, DX12DescriptorSummary *summary)
{
	if (!cpuHandle || !summary)
		return false;
	*summary = {};
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews)) {
		if (!DX12FindDescriptorSummaryByCpuHandle(cpuHandle, summary))
			return false;
		return summary->kind == DescriptorKind::SRV &&
			(summary->viewDimension == D3D12_SRV_DIMENSION_TEXTURE2D ||
			 summary->viewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) &&
			summary->resource != nullptr;
	}

	NativeTexture2DSrvRecord rec{};
	bool found = false;
	{
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw slot;
		if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
				cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &slot) || !slot.heap)
			return false;

		found = slot.heap->TryReadNativeTex2DSrvLockFree(slot.slot, &rec);
	}
	if (!found || !rec.resource || !rec.resourceGeneration)
		return false;

	D3D12_RESOURCE_DESC resDesc{};
	UINT heapType = 0;
	bool hasHeapType = false;
	UINT64 liveGen = 0;
	if (!DX12LookupTrackedResourceFast(
			rec.resource, &resDesc, nullptr, &heapType, &hasHeapType, &liveGen) ||
		!liveGen || liveGen != rec.resourceGeneration ||
		resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		return false;
	}

	summary->kind = DescriptorKind::SRV;
	summary->cpuHandle = cpuHandle;
	summary->resource = rec.resource;
	summary->viewResourceGeneration = rec.resourceGeneration;
	summary->resourceDesc = resDesc;
	summary->hasResourceDesc = true;
	summary->resourceHeapType = heapType;
	summary->hasResourceHeapType = hasHeapType;
	summary->hasDesc = true;
	summary->hasSrvDesc = true;
	const D3D12_SRV_DIMENSION viewDim = rec.isTex2DArray
		? D3D12_SRV_DIMENSION_TEXTURE2DARRAY
		: D3D12_SRV_DIMENSION_TEXTURE2D;
	summary->viewDimension = viewDim;
	summary->viewFormat = static_cast<UINT>(rec.viewFormat != DXGI_FORMAT_UNKNOWN ? rec.viewFormat : resDesc.Format);
	summary->srvDesc.Format = static_cast<DXGI_FORMAT>(summary->viewFormat);
	summary->srvDesc.ViewDimension = viewDim;
	summary->srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	const UINT remainingMips = resDesc.MipLevels > rec.mostDetailedMip
		? static_cast<UINT>(resDesc.MipLevels - rec.mostDetailedMip) : 1u;
	const UINT resolvedMipLevels = (rec.mipLevels && rec.mipLevels != 0xFFFFu)
		? (std::min)(static_cast<UINT>(rec.mipLevels), remainingMips)
		: remainingMips;
	if (rec.isTex2DArray) {
		summary->srvDesc.Texture2DArray.MostDetailedMip = rec.mostDetailedMip;
		summary->srvDesc.Texture2DArray.MipLevels = resolvedMipLevels;
		summary->srvDesc.Texture2DArray.FirstArraySlice = 0;
		summary->srvDesc.Texture2DArray.ArraySize = rec.arraySize ? rec.arraySize : resDesc.DepthOrArraySize;
		summary->srvDesc.Texture2DArray.PlaneSlice = 0;
		summary->srvDesc.Texture2DArray.ResourceMinLODClamp = 0.0f;
	} else {
		summary->srvDesc.Texture2D.MostDetailedMip = rec.mostDetailedMip;
		summary->srvDesc.Texture2D.MipLevels = resolvedMipLevels;
	}
	return true;
}

bool DX12FindNativeCbv(SIZE_T cpuHandle, DX12DescriptorSummary *summary)
{
	if (!cpuHandle || !summary)
		return false;
	*summary = {};
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews)) {
		if (!DX12FindDescriptorSummaryByCpuHandle(cpuHandle, summary))
			return false;
		return summary->kind == DescriptorKind::CBV;
	}

	NativeCbvRecord rec{};
	bool found = false;
	{
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw slot;
		if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
				cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &slot) || !slot.heap)
			return false;

		found = slot.heap->TryReadNativeCbvLockFree(slot.slot, &rec);
	}
	if (!found || !rec.bufferLocation || !rec.sizeInBytes)
		return false;

	summary->kind = DescriptorKind::CBV;
	summary->cpuHandle = cpuHandle;
	summary->gpuVirtualAddress = rec.bufferLocation;
	summary->viewSize = rec.sizeInBytes;
	summary->cbvSize = rec.sizeInBytes;
	summary->bufferViewBytes = rec.sizeInBytes;
	summary->hasDesc = true;
	CompleteDescriptorSummaryBufferGpuVaInfo(
		summary, rec.bufferLocation, rec.sizeInBytes, false);
	summary->bufferViewOffset = summary->resourceOffset;
	summary->bufferViewBytes = summary->viewSize ? summary->viewSize : rec.sizeInBytes;
	return true;
}

class DX12DescriptorQueryBatchUtils
{
public:
static bool FillLightSummaryLocked(SIZE_T cpuHandle, DX12DescriptorSummary *summary, bool includeCbvs)
{
	if (!cpuHandle || !summary)
		return false;

	DescriptorRecord shadowRecord;
	if (DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlotLocked(
			cpuHandle,
			D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES,
			&shadowRecord)) {
		if (!includeCbvs && shadowRecord.kindId == DescriptorKind::CBV_ID)
			return false;
		FillDescriptorSummary(summary, shadowRecord, false, false, false);
		return true;
	}

	std::unordered_map<SIZE_T, DescriptorRecord>::iterator found =
		gDescriptorByCpuHandle.find(cpuHandle);
	if (found != gDescriptorByCpuHandle.end() &&
		(includeCbvs || found->second.kindId != DescriptorKind::CBV_ID)) {
		FillDescriptorSummary(summary, found->second, false, false, false);
		return true;
	}

	return false;
}

static void CompleteResourceInfoForFoundSummaries(
	DX12DescriptorSummary *summaries, const uint8_t *found, size_t count)
{
	if (!summaries || !found || count == 0)
		return;

	AcquireSRWLockShared(&gResourceLock);
	for (size_t i = 0; i < count; ++i) {
		if (!found[i])
			continue;
		CompleteDescriptorSummaryResourceInfo(&summaries[i], true);
		const bool isCbv = summaries[i].kind == DescriptorKind::CBV;
		const UINT64 cbvGpuVa = summaries[i].gpuVirtualAddress;
		const UINT64 cbvBytes = summaries[i].cbvSize ? summaries[i].cbvSize : summaries[i].viewSize;
		if (isCbv && !summaries[i].resource && cbvGpuVa && cbvBytes) {
			CompleteDescriptorSummaryBufferGpuVaInfo(&summaries[i], cbvGpuVa, cbvBytes, true);
			summaries[i].bufferViewOffset = summaries[i].resourceOffset;
			summaries[i].bufferViewBytes = summaries[i].viewSize;
		}
	}
	ReleaseSRWLockShared(&gResourceLock);
}
};

class DX12DescriptorHeapQueryUtils
{
public:
static bool TryFillByPtrLocked(
	ID3D12DescriptorHeap *heap,
	DX12DescriptorHeapSummary *summary)
{
	if (!heap || !summary)
		return false;
	std::unordered_map<ID3D12DescriptorHeap*, size_t>::const_iterator found =
		gDescriptorHeapByPtr.find(heap);
	if (found == gDescriptorHeapByPtr.end() ||
		found->second >= gDescriptorHeaps.size()) {
		return false;
	}
	const DescriptorHeapRecord &record = *gDescriptorHeaps[found->second];
	if (record.heap != heap)
		return false;
	DX12DescriptorHeapStateUtils::FillSummary(record, summary);
	return true;
}

static bool TryFillByGpuHandleLocked(
	D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
	D3D12_DESCRIPTOR_HEAP_TYPE type,
	DX12DescriptorHeapSummary *summary)
{
	if (!gpuHandle.ptr || !summary)
		return false;
	for (const auto &entry : gDescriptorHeaps) {
		if (!entry)
			continue;
		const DescriptorHeapRecord &record = *entry;
		if (record.desc.Type != type || record.gpuStart == 0 || record.increment == 0)
			continue;
		const UINT64 begin = record.gpuStart;
		const UINT64 end = begin +
			static_cast<UINT64>(record.desc.NumDescriptors) * record.increment;
		if (gpuHandle.ptr < begin || gpuHandle.ptr >= end)
			continue;
		DX12DescriptorHeapStateUtils::FillSummary(record, summary);
		return true;
	}
	return false;
}

static bool TryFillByCpuHandleLocked(
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
	D3D12_DESCRIPTOR_HEAP_TYPE type,
	DX12DescriptorHeapSummary *summary)
{
	if (!cpuHandle.ptr || !summary)
		return false;
	for (const auto &entry : gDescriptorHeaps) {
		if (!entry)
			continue;
		const DescriptorHeapRecord &record = *entry;
		if (record.desc.Type != type || record.cpuStart == 0 || record.increment == 0)
			continue;
		const SIZE_T begin = record.cpuStart;
		const SIZE_T end = begin +
			static_cast<SIZE_T>(record.desc.NumDescriptors) * record.increment;
		if (cpuHandle.ptr < begin || cpuHandle.ptr >= end)
			continue;
		DX12DescriptorHeapStateUtils::FillSummary(record, summary);
		return true;
	}
	return false;
}
};

void DX12FindDescriptorSummariesByCpuHandle(
	const SIZE_T *cpuHandles, size_t count,
	DX12DescriptorSummary *summaries, uint8_t *found,
	bool completeResourceInfo)
{
	if (!cpuHandles || !summaries || !found || count == 0)
		return;

	memset(found, 0, count * sizeof(uint8_t));
	if (!DX12StageGates::CompleteLogicalViews())
		return;
	const bool includeCbvs = DX12StageGates::CompleteLogical();
	AcquireSRWLockShared(&gDescriptorLock);
	for (size_t i = 0; i < count; ++i) {
		summaries[i] = DX12DescriptorSummary();
		if (DX12DescriptorQueryBatchUtils::FillLightSummaryLocked(cpuHandles[i], &summaries[i], includeCbvs))
			found[i] = 1;
	}
	ReleaseSRWLockShared(&gDescriptorLock);

	if (completeResourceInfo)
		DX12DescriptorQueryBatchUtils::CompleteResourceInfoForFoundSummaries(
			summaries, found, count);
}

void DX12FindDescriptorSummariesByHeapSlot(
	ID3D12DescriptorHeap *heap,
	const UINT *slots,
	size_t count,
	DX12DescriptorSummary *summaries,
	uint8_t *found,
	bool completeResourceInfo)
{
	if (!heap || !slots || !summaries || !found || count == 0)
		return;

	memset(found, 0, count * sizeof(uint8_t));
	if (!DX12StageGates::CompleteLogicalViews())
		return;
	const bool includeCbvs = DX12StageGates::CompleteLogical();
	AcquireSRWLockShared(&gDescriptorLock);
	std::unordered_map<ID3D12DescriptorHeap*, size_t>::const_iterator heapIt =
		gDescriptorHeapByPtr.find(heap);
	if (heapIt != gDescriptorHeapByPtr.end() &&
			heapIt->second < gDescriptorHeaps.size()) {
		const size_t heapIndex = heapIt->second;
		DescriptorHeapRecord &record = *gDescriptorHeaps[heapIndex];
		if (record.heap == heap) {
		for (size_t i = 0; i < count; ++i) {
				summaries[i] = DX12DescriptorSummary();
				const UINT slot = slots[i];
				if (slot >= record.desc.NumDescriptors)
					continue;
				DescriptorRecord recordCopy;
				SRWLOCK *slotLock = DX12DescriptorHeapShadowUtils::HeapLock(heapIndex, slot);
				if (slotLock)
					DX12_LOCK_ACQUIRE_SHARED(slotLock, "Lock.Desc.heapShared");
				const bool copied = DX12DescriptorSlotArrayUtils::CopyCurrentRecord(record, slot, &recordCopy);
				if (slotLock)
					ReleaseSRWLockShared(slotLock);
				if (!copied || (!includeCbvs && recordCopy.kindId == DescriptorKind::CBV_ID))
					continue;
				FillDescriptorSummary(
					&summaries[i], recordCopy, false, false, false);
				found[i] = 1;
			}
		}
	}
	ReleaseSRWLockShared(&gDescriptorLock);

	if (completeResourceInfo)
		DX12DescriptorQueryBatchUtils::CompleteResourceInfoForFoundSummaries(
			summaries, found, count);
}

static bool FindDescriptorHistory(
	const DescriptorHeapRecord &heap, UINT slot, UINT64 epoch, const char *kind, DX12DescriptorSummary *summary)
{
	std::shared_lock historyLock(gDescriptorHistoryLock);
	if (slot >= heap.slotHistory.size() || slot >= heap.slotHistoryEpochs.size())
		return false;

	const auto &history = heap.slotHistory[slot];
	const auto &epochs = heap.slotHistoryEpochs[slot];
	if (epochs.empty())
		return false;
	const auto end = std::upper_bound(epochs.begin(), epochs.end(), epoch);
	for (size_t i = static_cast<size_t>(end - epochs.begin()); i > 0; --i) {
		const DescriptorRecord &record = history[i - 1];
		// An untracked overwrite hides earlier values of every kind.
		if (record.kind.empty())
			break;
		if (!kind || record.kind == kind) {
			FillDescriptorSummary(summary, record, false);
			return true;
		}
	}
	if (kind)
		return false;
	// Return the known absence so the caller cannot substitute the latest
	// value after an overwrite or before the slot's first captured write.
	*summary = {};
	return true;
}

static bool FindDescriptorSummaryAtEpoch(
	SIZE_T cpuHandle, UINT64 epoch, const char *kind, DX12DescriptorSummary *summary)
{
	if (!cpuHandle || !epoch || !summary)
		return false;

	AcquireSRWLockShared(&gDescriptorLock);
	DescriptorSlotLocation location = {};
	const bool found = ResolveDescriptorSlotForCpuHandleLocked(cpuHandle, nullptr, &location, nullptr) &&
		location.heapIndex < gDescriptorHeaps.size() &&
		gDescriptorHeaps[location.heapIndex] &&
		FindDescriptorHistory(*gDescriptorHeaps[location.heapIndex], location.slot, epoch, kind, summary);
	ReleaseSRWLockShared(&gDescriptorLock);
	if (found)
		CompleteDescriptorSummaryResourceInfo(summary, false);
	return found;
}

bool FindDescriptorSummaryByCpuHandleAtEpoch(
	SIZE_T cpuHandle, UINT64 epoch, DX12DescriptorSummary *summary)
{
	return FindDescriptorSummaryAtEpoch(cpuHandle, epoch, nullptr, summary);
}

bool FindDescriptorSummaryByCpuHandleAtEpochAndKind(
	SIZE_T cpuHandle, UINT64 epoch, const char *kind, DX12DescriptorSummary *summary)
{
	return kind && kind[0] && FindDescriptorSummaryAtEpoch(cpuHandle, epoch, kind, summary);
}

bool DX12FindDescriptorHeapByGpuHandle(
	D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE type,
	DX12DescriptorHeapSummary *summary)
{
	if (!gpuHandle.ptr || !summary)
		return false;

	AcquireSRWLockShared(&gDescriptorLock);
	const bool found = DX12DescriptorHeapQueryUtils::TryFillByGpuHandleLocked(
		gpuHandle, type, summary);
	ReleaseSRWLockShared(&gDescriptorLock);
	return found;
}

bool DX12FindDescriptorHeapByPtr(
	ID3D12DescriptorHeap *heap, DX12DescriptorHeapSummary *summary)
{
	if (!heap || !summary)
		return false;

	AcquireSRWLockShared(&gDescriptorLock);
	const bool found = DX12DescriptorHeapQueryUtils::TryFillByPtrLocked(
		heap, summary);
	ReleaseSRWLockShared(&gDescriptorLock);
	return found;
}

bool DX12FindDescriptorHeapByCpuHandle(
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE type,
	DX12DescriptorHeapSummary *summary)
{
	if (!cpuHandle.ptr || !summary)
		return false;

	AcquireSRWLockShared(&gDescriptorLock);
	const bool found = DX12DescriptorHeapQueryUtils::TryFillByCpuHandleLocked(
		cpuHandle, type, summary);
	ReleaseSRWLockShared(&gDescriptorLock);
	return found;
}

void DX12GetTrackedResourceSnapshot(std::vector<DX12ResourceSummary> *resources)
{
	if (!resources)
		return;

	resources->clear();
	AcquireSRWLockShared(&gResourceLock);
	resources->reserve(gLiveResourceCount);
	for (const ResourceRecord &record : gResources) {
		if (!record.resource)
			continue;
		DX12ResourceSummary summary;
		summary.resource = record.resource;
		summary.resourceDesc = record.desc;
		summary.hasResourceDesc = true;
		if (record.hasHeapType) {
			summary.resourceHeapType = static_cast<UINT>(record.heapType);
			summary.hasResourceHeapType = true;
		}
		summary.gpuVirtualAddress = record.gpuVirtualAddress;
		summary.size = record.size;
		summary.currentState = static_cast<UINT>(record.currentState);
		summary.hasCurrentState = record.hasCurrentState;
		summary.stateTrackedByBarrier = record.stateTrackedByBarrier;
		resources->push_back(summary);
	}
	ReleaseSRWLockShared(&gResourceLock);
}

// A volatile descriptor can name an object discarded before submission. Look up
// the captured native identity without invoking COM on an unregistered pointer.
ID3D12Resource *DX12AcquireTrackedViewResource(ID3D12Resource *resource, UINT64 generation)
{
	if (!resource || !generation)
		return nullptr;
	AcquireSRWLockShared(&gResourceLock);
	const auto found = gResourceByPtr.find(resource);
	const bool live = found != gResourceByPtr.end() && found->second < gResources.size() &&
		gResources[found->second].identityGeneration == generation && DX12ResourceSnapshotUtils::TryAddRef(resource);
	ReleaseSRWLockShared(&gResourceLock);
	return live ? resource : nullptr;
}

ID3D12Resource *DX12AcquireUniqueBufferAllocation(UINT64 address, DX12BufferResourceSummary &allocation, UINT64 bytes)
{
	if (!bytes || bytes > UINT64_MAX - address || !DX12ResolveTrackedBufferResourceByGpuVa(address, bytes, &allocation))
		return nullptr;
	AcquireSRWLockShared(&gResourceLock);
	const auto found = gResourceByPtr.find(allocation.resource);
	ID3D12Resource *resource = nullptr;
	if (found != gResourceByPtr.end() && found->second < gResources.size()) {
		const auto &record = gResources[found->second];
		// A placed allocation is identifiable only when the full binding range is unambiguous.
		if (record.identityGeneration == allocation.resourceGeneration &&
			address >= record.gpuVirtualAddress && address + bytes <= record.gpuVirtualAddressRealEnd &&
			(!record.hasPlacedHeapRange || std::ranges::none_of(gResources, [&](const ResourceRecord &other) {
				return other.resource && other.resource != record.resource && other.hasPlacedHeapRange &&
					other.gpuVirtualAddress < address + bytes && address < other.gpuVirtualAddressRealEnd;
			})) && DX12ResourceSnapshotUtils::TryAddRef(record.resource))
			resource = record.resource;
	}
	ReleaseSRWLockShared(&gResourceLock);
	return resource;
}

bool DX12FrameAnalysis::GetBoundBufferDescription(UINT64 address, ID3D12Resource *expectedResource,
	UINT64 expectedGeneration, UINT64 resourceIdentityLimit, D3D12_RESOURCE_DESC &desc)
{
	if (!expectedResource || !resourceIdentityLimit)
		return false;
	DX12BufferResourceSummary allocation;
	Microsoft::WRL::ComPtr<ID3D12Resource> live;
	live.Attach(DX12AcquireUniqueBufferAllocation(address, allocation));
	// The recorded VA or COM address can be reused before Present. Wrapper
	// summaries may lack a generation; the recording-time upper bound still applies.
	if (!live || live.Get() != expectedResource || allocation.resourceGeneration > resourceIdentityLimit ||
		(expectedGeneration && allocation.resourceGeneration != expectedGeneration))
		return false;
	desc = live->GetDesc();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width;
}

void DX12GetRetainedTrackedResourceSnapshot(std::vector<DX12ResourceSummary> *resources)
{
	if (!resources)
		return;

	resources->clear();
	AcquireSRWLockShared(&gResourceLock);
	resources->reserve(gLiveResourceCount);
	for (const ResourceRecord &record : gResources) {
		if (!record.resource)
			continue;
		if (!DX12ResourceSnapshotUtils::TryAddRef(record.resource))
			continue;
		DX12ResourceSummary summary;
		summary.resource = record.resource;
		summary.resourceDesc = record.desc;
		summary.hasResourceDesc = true;
		if (record.hasHeapType) {
			summary.resourceHeapType = static_cast<UINT>(record.heapType);
			summary.hasResourceHeapType = true;
		}
		summary.gpuVirtualAddress = record.gpuVirtualAddress;
		summary.size = record.size;
		summary.currentState = static_cast<UINT>(record.currentState);
		summary.hasCurrentState = record.hasCurrentState;
		summary.stateTrackedByBarrier = record.stateTrackedByBarrier;
		summary.retained = true;
		resources->push_back(summary);
	}
	ReleaseSRWLockShared(&gResourceLock);
}

void DX12ReleaseTrackedResourceSnapshot(std::vector<DX12ResourceSummary> *resources)
{
	if (!resources)
		return;
	for (DX12ResourceSummary &summary : *resources) {
		if (summary.retained && summary.resource)
			DX12ResourceSnapshotUtils::Release(summary.resource);
		summary.resource = nullptr;
		summary.retained = false;
	}
	resources->clear();
}

bool DX12RetainResource(ID3D12Resource *resource)
{
	return DX12ResourceSnapshotUtils::TryAddRef(resource);
}

void DX12ReleaseRetainedResource(ID3D12Resource *resource)
{
	DX12ResourceSnapshotUtils::Release(resource);
}

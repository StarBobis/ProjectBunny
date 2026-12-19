#pragma once

// Dump preparation (state snapshots) and prepare guard.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include "Tracking/DX12SubmittedTextureLayouts.h"
#include "DirectXTex/DirectXTex.h"
#include <d3d11.h>

class DX12ResourceDumpPrepare
{
public:
static bool ResourceNeedsBarrier(const DX12DescriptorSummary &descriptor)
{
	if (DX12ResourceStateTracker::HeapTypeAllowsDirectCopy(
			descriptor.resourceHeapType, descriptor.hasResourceHeapType))
		return false;
	return true;
}

static bool ResourceNeedsBarrier(const DX12BufferResourceSummary &resource)
{
	if (DX12ResourceStateTracker::HeapTypeAllowsDirectCopy(
			resource.resourceHeapType, resource.hasResourceHeapType))
		return false;
	return true;
}

static bool StateTrackingAllowsCopy(const DX12DescriptorSummary &descriptor)
{
	if (DX12ResourceStateTracker::HeapTypeAllowsDirectCopy(
			descriptor.resourceHeapType, descriptor.hasResourceHeapType))
		return true;
	return descriptor.hasCurrentState;
}

static bool StateTrackingAllowsCopy(const DX12BufferResourceSummary &resource)
{
	if (DX12ResourceStateTracker::HeapTypeAllowsDirectCopy(
			resource.resourceHeapType, resource.hasResourceHeapType))
		return true;
	return resource.hasCurrentState;
}


static bool CreateReadbackForTask(
	ID3D12Device *device, DumpTask *task,
	UINT64 *frameReadbackBytes)
{
	if (!device || !task)
		return false;

	if (task->copyBytes == 0) {
		task->skipNote = "copy_size_zero";
		return false;
	}

	// The bound DSV describes a view. The depth texture may have transitioned to
	// DEPTH_READ, shader access, or another state by the time the frame is dumped.
	if ((task->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
		!DX12SubmittedTextureLayouts::HasTextureHistory(task->source)) {
		if (!DX12GetResourceCurrentState(task->source, &task->sourceState, &task->stateKnown, nullptr)) {
			task->binding.descriptor.hasCurrentState = false;
			task->skipNote = "unknown_depth_resource_state";
			return false;
		}
		task->binding.descriptor.currentState = task->sourceState;
		task->binding.descriptor.hasCurrentState = task->stateKnown;
	}

	// Binding snapshots may omit heap metadata for an upload buffer.
	if (task->needsBarrier && task->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		D3D12_HEAP_PROPERTIES heap{};
		D3D12_HEAP_FLAGS flags{};
		if (SUCCEEDED(task->source->GetHeapProperties(&heap, &flags)) && heap.Type == D3D12_HEAP_TYPE_UPLOAD) {
			task->sourceState = D3D12_RESOURCE_STATE_GENERIC_READ;
			task->stateKnown = true;
			task->needsBarrier = false;
		}
	}

	D3D12_HEAP_PROPERTIES heapProps = {};
	heapProps.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC readbackDesc = {};
	readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	readbackDesc.Width = task->copyBytes;
	readbackDesc.Height = 1;
	readbackDesc.DepthOrArraySize = 1;
	readbackDesc.MipLevels = 1;
	readbackDesc.SampleDesc.Count = 1;
	readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	HRESULT hr = device->CreateCommittedResource(
		&heapProps, D3D12_HEAP_FLAG_NONE, &readbackDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&task->readback));
	if (FAILED(hr) || !task->readback) {
		task->skipNote = "readback_create_failed";
		return false;
	}

	if (task->needsMsaaResolve) {
		D3D12_HEAP_PROPERTIES defaultHeap = {};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC resolveDesc = task->desc;
		resolveDesc.Alignment = 0;
		resolveDesc.MipLevels = 1;
		resolveDesc.DepthOrArraySize = static_cast<UINT16>((std::max<size_t>)(1, task->textureLayouts.size()));
		resolveDesc.Format = task->resolveFormat;
		resolveDesc.SampleDesc.Count = 1;
		resolveDesc.SampleDesc.Quality = 0;
		resolveDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		resolveDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		hr = device->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &resolveDesc,
			D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&task->resolveTarget));
		if (FAILED(hr) || !task->resolveTarget) {
			task->readback->Release();
			task->readback = nullptr;
			task->skipNote = "msaa_resolve_target_create_failed";
			return false;
		}
	}

	if (frameReadbackBytes)
		*frameReadbackBytes += task->copyBytes;
	task->ready = true;
	return true;
}

static bool RetainTaskSource(DumpTask *task)
{
	if (!task || !task->source)
		return false;
	if (task->sourceRetained)
		return true;
	if (!DX12RetainResource(task->source)) {
		task->skipNote = "source_retain_failed";
		return false;
	}
	task->sourceRetained = true;
	return true;
}


static bool FillDescriptorDumpTask(
	ID3D12Device *device, const DX12FrameResourceBinding &binding, DumpTask *task)
{
	if (!device || !task || !DX12ResourceDumpPolicy::ShouldDumpBinding(binding))
		return false;

	task->sourceKind = DumpTaskSource::Descriptor;
	task->binding = binding;
	if (binding.rootDescriptor) {
		DX12BufferResourceSummary resource;
		if (!DX12ResolveBufferResourceByGpuVa(binding.gpuVirtualAddress, 1, &resource) ||
			!resource.resource || !resource.hasResourceDesc) {
			task->skipNote = "unresolved_root_cbv";
			return false;
		}
		task->source = resource.resource;
		task->desc = resource.resourceDesc;
		task->binding.hasDescriptor = true;
		task->binding.descriptor.kind = DX12ResourceDumpCore::RootDescriptorKindName(binding.rangeType);
		task->binding.descriptor.resource = resource.resource;
		task->binding.descriptor.viewResourceGeneration = resource.resourceGeneration;
		task->binding.descriptor.resourceDesc = resource.resourceDesc;
		task->binding.descriptor.hasResourceDesc = resource.hasResourceDesc;
		task->binding.descriptor.resourceHeapType = resource.resourceHeapType;
		task->binding.descriptor.hasResourceHeapType = resource.hasResourceHeapType;
		task->binding.descriptor.gpuVirtualAddress = resource.gpuVirtualAddress;
		task->binding.descriptor.resourceOffset = resource.resourceOffset;
		const UINT64 availableBytes = task->desc.Width > resource.resourceOffset ?
			task->desc.Width - resource.resourceOffset : 0;
		task->binding.descriptor.viewSize = availableBytes;
		task->binding.descriptor.currentState = resource.currentState;
		task->binding.descriptor.hasCurrentState = resource.hasCurrentState;
	} else {
		task->source = binding.descriptor.resource;
		task->desc = binding.descriptor.resourceDesc;
	}

	if (!task->source) {
		task->skipNote = "missing_resource_pointer";
		return false;
	}
	if (!DX12ResourceDumpSafetyUtils::ResourceDescLooksDumpable(task->desc)) {
		task->skipNote = "invalid_resource_desc";
		return false;
	}

	D3D12_RESOURCE_STATES liveState = D3D12_RESOURCE_STATE_COMMON;
	bool liveKnown = false;
	bool liveBarrierTracked = false;
	if (DX12GetResourceCurrentState(task->source, &liveState, &liveKnown, &liveBarrierTracked) &&
		liveKnown && (!task->binding.descriptor.hasCurrentState || liveBarrierTracked)) {
		task->binding.descriptor.currentState = static_cast<UINT>(liveState);
		task->binding.descriptor.hasCurrentState = true;
	}
	task->sourceState = task->binding.descriptor.hasCurrentState ?
		static_cast<D3D12_RESOURCE_STATES>(task->binding.descriptor.currentState) :
		DX12ResourceStateTracker::InferDescriptorSourceState(task->binding);
	task->stateKnown = StateTrackingAllowsCopy(task->binding.descriptor);
	task->needsBarrier = ResourceNeedsBarrier(task->binding.descriptor);
	if (!task->stateKnown) {
		// State unknown: COMMON is the only universally valid before-state guess.
		task->sourceState = D3D12_RESOURCE_STATE_COMMON;
	}

	if (IsTextureResourceDimension(task->desc.Dimension)) {
		D3D12_RESOURCE_DESC copyDesc = task->desc;
		if (task->desc.SampleDesc.Count > 1) {
			if (task->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
				task->skipNote = "multisampled_texture_not_supported";
				return false;
			}
			DXGI_FORMAT resolveFmt = DX12ResourceDumpDedupedNamingUtils::TextureFormatForTask(*task);
			if (DirectX::IsTypeless(resolveFmt)) {
				const DXGI_FORMAT unorm = DirectX::MakeTypelessUNORM(resolveFmt);
				resolveFmt = !DirectX::IsTypeless(unorm) ? unorm : DirectX::MakeTypelessFLOAT(resolveFmt);
			}
			D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport{};
			formatSupport.Format = resolveFmt;
			bool canResolve = false;
			if (resolveFmt != DXGI_FORMAT_UNKNOWN && !DirectX::IsTypeless(resolveFmt)) {
				__try {
					canResolve = SUCCEEDED(device->CheckFeatureSupport(
						D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport))) &&
						((formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE) != 0);
				}
				__except (EXCEPTION_EXECUTE_HANDLER) {
					canResolve = false;
				}
			}
			if (!canResolve) {
				task->skipNote = "multisampled_format_not_resolvable";
				return false;
			}
			task->needsMsaaResolve = true;
			task->resolveFormat = resolveFmt;
			copyDesc.Format = resolveFmt;
			copyDesc.MipLevels = 1;
			copyDesc.SampleDesc.Count = 1;
			copyDesc.SampleDesc.Quality = 0;
			copyDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		}
		UINT subresourceCount = 0;
		if (!DX12ResourceDumpSafetyUtils::TextureSubresourceCountForDump(
				copyDesc, &subresourceCount)) {
			task->skipNote = "invalid_texture_subresources";
			return false;
		}
		D3D12_FEATURE_DATA_FORMAT_INFO formatInfo = {};
		formatInfo.Format = copyDesc.Format;
		__try {
			if (SUCCEEDED(device->CheckFeatureSupport(
					D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo))) &&
				formatInfo.PlaneCount > 1) {
				const UINT64 planeSubresources =
					static_cast<UINT64>(subresourceCount) * formatInfo.PlaneCount;
				if (planeSubresources == 0 ||
						planeSubresources > DX12ResourceDumpSafetyUtils::MaxTextureSubresourcesForDump()) {
					task->skipNote = "too_many_texture_subresources";
					return false;
				}
				subresourceCount = static_cast<UINT>(planeSubresources);
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			task->skipNote = "format_info_exception";
			return false;
		}
		if (copyDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
			copyDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
			// Separate depth/stencil or video planes need format-specific packing.
			// Keep the first-surface export until that format is supported.
			if (task->dumpMipmaps && formatInfo.PlaneCount > 1 &&
					DX12ResourceDumpDedupedNamingUtils::HasMultipleSurfaces(*task)) {
				DX12FrameAnalysis::LogJsonFunc("TextureDumpTopSurface",
					"\"reason\":\"separate_planes\",\"format\":%u,\"planes\":%u",
					static_cast<UINT>(copyDesc.Format), formatInfo.PlaneCount);
				task->dumpMipmaps = false;
			}
		}
		if (!task->dumpMipmaps)
			subresourceCount = 1;
		task->textureLayouts.resize(subresourceCount);
		task->textureRows.resize(subresourceCount);
		task->textureRowSizes.resize(subresourceCount);
		// D3D12 copies planar formats as extra subresources; RenderDoc does
		// the same PlaneCount expansion before GetCopyableFootprints. Skipping
		// invalid footprints avoids recording command lists that fail at Close.
		__try {
			device->GetCopyableFootprints(&copyDesc, 0, subresourceCount, 0,
				task->textureLayouts.data(), task->textureRows.data(),
				task->textureRowSizes.data(), &task->copyBytes);
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			task->skipNote = "copyable_footprints_exception";
			return false;
		}
		if (task->copyBytes == UINT64_MAX) {
			task->skipNote = "copyable_footprints_failed";
			return false;
		}
		task->isTexture = true;
	} else if (task->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		task->sourceOffset = task->binding.descriptor.resourceOffset;
		task->copyBytes = task->binding.descriptor.viewSize ? task->binding.descriptor.viewSize : task->desc.Width;
		if (task->sourceOffset + task->copyBytes > task->desc.Width)
			task->copyBytes = task->desc.Width > task->sourceOffset ? task->desc.Width - task->sourceOffset : 0;
		task->isTexture = false;
	} else {
		task->skipNote = "unsupported_dimension";
		return false;
	}

	return true;
}

static bool FillIaDumpTask(const DX12FrameIaBufferBinding &buffer, DumpTask *task)
{
	if (!task)
		return false;

	DX12BufferResourceSummary resource = buffer.resource;
	bool resolved = buffer.resolved;
	if (!resolved || !resource.resource || !resource.hasResourceDesc) {
		resolved = DX12BindingFrameExport::ResolveIaBufferResourceSummary(
			buffer, &resource);
	}
	if (!resolved || !resource.resource || !resource.hasResourceDesc) {
		task->skipNote = "unresolved_gpu_va";
		return false;
	}

	task->sourceKind = DumpTaskSource::InputAssembler;
	task->iaBuffer = buffer;
	task->iaBuffer.resource = resource;
	task->iaBuffer.resolved = true;
	task->source = resource.resource;
	task->desc = resource.resourceDesc;
	if (task->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
		task->skipNote = "unsupported_dimension";
		return false;
	}
	// IA dumps now use full view granularity for both VB and IB. Draw-specific
	// slicing stays in log.jsonl so the same .buf can serve multiple draws.
	task->sourceOffset = task->iaBuffer.resource.resourceOffset;
	task->copyBytes = buffer.viewSize;
	if (task->sourceOffset + task->copyBytes > task->desc.Width)
		task->copyBytes = task->desc.Width > task->sourceOffset ? task->desc.Width - task->sourceOffset : 0;
	task->sourceState = task->iaBuffer.resource.hasCurrentState ?
		static_cast<D3D12_RESOURCE_STATES>(task->iaBuffer.resource.currentState) :
		DX12ResourceStateTracker::InferIaBufferSourceState(task->iaBuffer);
	task->stateKnown = StateTrackingAllowsCopy(task->iaBuffer.resource);
	task->needsBarrier = ResourceNeedsBarrier(task->iaBuffer.resource);
	if (!task->stateKnown)
		task->sourceState = D3D12_RESOURCE_STATE_COMMON;
	if (task->copyBytes == 0) {
		task->skipNote = "copy_size_zero";
		return false;
	}
	task->isTexture = false;
	return true;
}

static bool PrepareDescriptorTaskForCurrentMode(
	ID3D12Device *device, const DX12FrameResourceBinding &binding, DumpTask *task,
	UINT64 *frameReadbackBytes)
{
	if (!DX12RuntimeState::IsModMode() && !DX12RuntimeState::IsHuntingMode())
		return false;
	if (!FillDescriptorDumpTask(device, binding, task))
		return false;
	if (!RetainTaskSource(task))
		return false;
	return CreateReadbackForTask(device, task, frameReadbackBytes);
}


static bool PrepareIaBufferTaskForCurrentMode(
	ID3D12Device *device, const DX12FrameIaBufferBinding &buffer, DumpTask *task,
	UINT64 *frameReadbackBytes)
{
	if (!DX12RuntimeState::IsModMode() && !DX12RuntimeState::IsHuntingMode())
		return false;
	if (!device || !FillIaDumpTask(buffer, task))
		return false;
	if (!RetainTaskSource(task))
		return false;
	return CreateReadbackForTask(device, task, frameReadbackBytes);
}

static void ReleaseTask(DumpTask *task)
{
	if (!task)
		return;
	if (task->keepReadbackAlive)
		return;
	if (task->sourceRetained && task->source) {
		DX12ReleaseRetainedResource(task->source);
		task->sourceRetained = false;
	}
	if (task->readback) {
		task->readback->Release();
		task->readback = nullptr;
	}
	if (task->resolveTarget) {
		task->resolveTarget->Release();
		task->resolveTarget = nullptr;
	}
}

static void ReleaseTasks(std::vector<DumpTask> *tasks)
{
	if (!tasks)
		return;
	for (DumpTask &task : *tasks)
		ReleaseTask(&task);
}

static size_t CountCopiedTasks(const std::vector<DumpTask> &tasks)
{
	size_t copied = 0;
	for (const DumpTask &task : tasks) {
		if (task.copied)
			copied++;
	}
	return copied;
}


};

class DX12ResourceDumpPrepareGuardUtils
{
public:

};



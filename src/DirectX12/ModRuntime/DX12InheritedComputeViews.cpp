#include "DX12ModRuntimeInternal.h"
#include "DX12InheritedComputeViews.h"
#include "DX12ImmutableUploadAllocator.h"
#include <wrl/implements.h>

namespace {
using Microsoft::WRL::ComPtr;
constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
constexpr UINT pageSize = 4096;
ComPtr<ID3D12DescriptorHeap> page;
ID3D12Device *pageDevice = nullptr;
UINT used = 0;
DX12ImmutableUploadAllocator inlineUploads;

struct Dispatch {
	std::vector<DX12InheritedComputeView> views;
	DX12ComputeViewWrites writes;
};
struct Recording : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
	ComPtr<ID3D12Device> device;
	std::vector<Dispatch> dispatches;
};
std::mutex recordingsLock;
std::unordered_map<ID3D12CommandList *, ComPtr<Recording>> recordings;
std::atomic<size_t> recordingCount{0};

bool ReadView(D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_CONSTANT_BUFFER_VIEW_DESC &view)
{
	DescriptorRecord record;
	if (!DX12StageGates::CompleteLogical() ||
		!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(source.ptr, heapType, &record) ||
		record.kindId != DescriptorKind::CBV_ID)
		return false;
	if (record.cbv.BufferLocation && !DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(record.cbv))
		return false;
	view = record.cbv;
	return true;
}

DXGI_FORMAT SrvNumberType(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R8G8_UINT:
	case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		return DXGI_FORMAT_R32_UINT;
	case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
		return DXGI_FORMAT_R32_SINT;
	default:
		return DXGI_FORMAT_R32_FLOAT;
	}
}

D3D12_SRV_DIMENSION DefaultSrvDimension(const D3D12_RESOURCE_DESC &resource)
{
	const bool array = resource.DepthOrArraySize > 1;
	switch (resource.Dimension) {
	case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
		return array ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
	case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
		if (resource.SampleDesc.Count > 1)
			return array ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
		return array ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
	case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
		return D3D12_SRV_DIMENSION_TEXTURE3D;
	default:
		return D3D12_SRV_DIMENSION_UNKNOWN;
	}
}
}

D3D12_SHADER_RESOURCE_VIEW_DESC DX12ComputeSrvLayout::NullView() const
{
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.ViewDimension = dimension;
	desc.Format = nullFormat;
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	switch (dimension) {
	case D3D12_SRV_DIMENSION_BUFFER:
		desc.Buffer.NumElements = 1;
		desc.Buffer.StructureByteStride = nullFormat == DXGI_FORMAT_UNKNOWN ? (std::max)(4u, stride) : 0;
		desc.Buffer.Flags = nullFormat == DXGI_FORMAT_R32_TYPELESS ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
		break;
	case D3D12_SRV_DIMENSION_TEXTURE1D: desc.Texture1D.MipLevels = 1; break;
	case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: desc.Texture1DArray.MipLevels = desc.Texture1DArray.ArraySize = 1; break;
	case D3D12_SRV_DIMENSION_TEXTURE2D: desc.Texture2D.MipLevels = 1; break;
	case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: desc.Texture2DArray.MipLevels = desc.Texture2DArray.ArraySize = 1; break;
	case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: desc.Texture2DMSArray.ArraySize = 1; break;
	case D3D12_SRV_DIMENSION_TEXTURE3D: desc.Texture3D.MipLevels = 1; break;
	case D3D12_SRV_DIMENSION_TEXTURECUBE: desc.TextureCube.MipLevels = 1; break;
	case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: desc.TextureCubeArray.MipLevels = desc.TextureCubeArray.NumCubes = 1; break;
	default: break;
	}
	return desc;
}

bool DX12ComputeSrvLayout::Matches(const D3D12_SHADER_RESOURCE_VIEW_DESC &view) const
{
	if (view.ViewDimension != dimension)
		return false;
	if (dimension == D3D12_SRV_DIMENSION_BUFFER) {
		if (view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)
			return nullFormat == DXGI_FORMAT_R32_TYPELESS;
		if (view.Buffer.StructureByteStride)
			return nullFormat == DXGI_FORMAT_UNKNOWN && (!stride || stride == view.Buffer.StructureByteStride);
	}
	return view.Format != DXGI_FORMAT_UNKNOWN && SrvNumberType(view.Format) == nullFormat;
}

bool DX12WriteInheritedSrv(ID3D12Device *device, DX12InheritedComputeView &binding, const DX12ComputeViewWrites &writes, bool recording)
{
	using Shadow = DX12DescriptorHeapShadowUtils;
	Shadow::ResolvedHeapSlot slot;
	DescriptorHeapRecord::StateLocks::SlotIdentity identity;
	auto clear = [&] {
		if (recording && !binding.volatileDescriptor)
			return false;
		if (binding.srvVersion != 0) {
			const auto null = binding.srv.NullView();
			device->CreateShaderResourceView(nullptr, &null, binding.destination);
			binding.srvResource.Reset();
			binding.srvVersion = 0;
		}
		return true;
	};
	if (!DX12StageGates::CompleteLogical() || !DX12StageGates::CompleteMirror() ||
		!Shadow::ResolveHeapSlotFast(binding.source.ptr, heapType, &slot) || !slot.heap->stateLocks ||
		!slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &identity) || !identity.valueId)
		return clear();
	if (identity.version == binding.srvVersion)
		return true;
	DescriptorRecord record;
	if (!Shadow::ReadDescriptorFromSlot(binding.source.ptr, heapType, &record) ||
		record.kindId != DescriptorKind::SRV_ID || record.valueId != identity.valueId)
		return clear();
	ComPtr<ID3D12Resource> resource;
	auto view = record.srv;
	if (record.staticReplacement) {
		resource = record.staticReplacement->resource;
		view = record.staticReplacement->desc;
	} else if (record.resource) {
		if (std::ranges::find(writes.resources, record.resource) != writes.resources.end())
			return !recording && clear();
		resource.Attach(DX12AcquireTrackedViewResource(record.resource, record.srvResourceGeneration));
		if (!resource)
			return clear();
		if (!record.hasDesc) {
			const auto desc = resource->GetDesc();
			view.ViewDimension = DefaultSrvDimension(desc);
			view.Format = desc.Format;
		}
	}
	if (resource) {
		if (record.staticReplacement && std::ranges::find(writes.resources, resource.Get()) != writes.resources.end())
			return !recording && clear();
		if (binding.srv.sampleCount && resource->GetDesc().SampleDesc.Count != binding.srv.sampleCount)
			return clear();
		if (view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
			writes.Overlaps(resource->GetGPUVirtualAddress(), resource->GetDesc().Width))
			return !recording && clear();
	}
	if (!binding.srv.Matches(view) || !Shadow::CopyReadableDescriptors(slot, 1, binding.destination))
		return clear();
	DescriptorHeapRecord::StateLocks::SlotIdentity after;
	if (!slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &after) || identity.version != after.version) {
		binding.srvVersion = UINT64_MAX;
		return clear();
	}
	binding.srvResource = std::move(resource);
	binding.srvVersion = identity.version;
	return true;
}

bool DX12ComputeViewWrites::Overlaps(D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 bytes) const
{
	return address && bytes && std::ranges::any_of(buffers, [address, bytes](const Buffer &buffer) {
		return address < buffer.address ? buffer.address - address < bytes : address - buffer.address < buffer.bytes;
	});
}

const UINT *DX12ObservedComputeConstants(const DX12SimulateContext &state, const DX12RootParameterSummary &parameter,
	UINT64 generation, UINT64 requiredWords)
{
	const UINT count = parameter.num32BitValues;
	const UINT index = parameter.rootParameterIndex;
	if (index >= std::size(state.computeRootConstants) || !count || count > D3D12_MAX_ROOT_COST ||
		!state.computeRootConstants[index].valid || state.inlineWriteGeneration != generation)
		return nullptr;
	requiredWords &= ~UINT64{0} >> (64 - count);
	return (state.inlineConstantWrites[index] & requiredWords) == requiredWords ? state.computeRootConstants[index].values : nullptr;
}

bool DX12InheritedComputeViews::CanRestoreInlineRoots(DX12SimulateContext &state, UINT64 generation) const
{
	if (state.inlineLayoutGeneration == generation)
		return true;
	// F10 can enable tracking in the middle of a recording. A root unreferenced by
	// the Mod shader can still contain game data that switching signatures would lose.
	for (const auto &parameter : root.parameters)
		if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
			parameter.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
			!DX12ObservedComputeConstants(state, parameter, generation, ~UINT64{0}))
			return false;
	state.inlineLayoutGeneration = generation;
	return true;
}

bool DX12InheritedComputeViews::Resolve(ID3D12Device *device, DX12SimulateContext &state,
	D3D12_DESCRIPTOR_RANGE_TYPE type, UINT slot, UINT64 requiredWords, DX12InheritedComputeView &result, ComPtr<ID3D12Resource> &upload)
{
	auto *heap = state.cbvSrvUavHeap;
	if (!root.parsed && (!DX12GetRootSignatureSummary(state.computeRootSignature, &root) || !root.parsed))
		return false;
	for (const auto &parameter : root.parameters) {
		const UINT index = parameter.rootParameterIndex;
		if (parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL || index >= std::size(state.computeRootTables))
			continue;
		if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && !parameter.registerSpace && parameter.shaderRegister == slot) {
			const UINT64 generation = DX12ModGetReloadGenerationFast();
			const UINT *values = DX12ObservedComputeConstants(state, parameter, generation, requiredWords);
			if (!values || !CanRestoreInlineRoots(state, generation))
				return false;
			// Each recorded dispatch owns its immutable, zero-padded CBV window, even after F10.
			std::array<UINT, D3D12_MAX_ROOT_COST> snapshot{};
			static_assert(sizeof(snapshot) == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
			for (UINT word = 0; word < parameter.num32BitValues; ++word)
				if (state.inlineConstantWrites[index] & (UINT64{1} << word))
					snapshot[word] = values[word];
			result.view.SizeInBytes = sizeof(snapshot);
			return inlineUploads.Allocate(device, snapshot.data(), sizeof(snapshot), &upload, &result.view.BufferLocation);
		}
		const bool rootCbv = type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV;
		const bool rootSrv = type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_SRV;
		if ((rootCbv || rootSrv) && !parameter.registerSpace && parameter.shaderRegister == slot) {
			const auto &bound = state.computeRootDescriptors[index];
			if (!bound.valid || bound.type != parameter.parameterType ||
				state.rootBufferGeneration != DX12ModGetReloadGenerationFast() || !(state.observedRootBuffers & (UINT64{1} << index)))
				return false;
			result.rootAddress = bound.address;
			return true;
		}
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !heap || !DX12StageGates::CompleteLogical())
			continue;
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != type || range.registerSpace || slot < range.baseShaderRegister ||
				slot - range.baseShaderRegister >= range.numDescriptors)
				continue;
			const auto &bound = state.computeRootTables[parameter.rootParameterIndex];
			const auto start = heap->GetGPUDescriptorHandleForHeapStart().ptr;
			const UINT stride = device->GetDescriptorHandleIncrementSize(heapType);
			if (!bound.valid || !stride || bound.baseDescriptor.ptr < start || (bound.baseDescriptor.ptr - start) % stride)
				return false;
			const auto base = (bound.baseDescriptor.ptr - start) / stride;
			const auto reserved = DX12DirectDraw::GetLogicalHeapCount(heap);
			const UINT capacity = reserved ? reserved : heap->GetDesc().NumDescriptors;
			const UINT64 offset = UINT64(range.effectiveOffset) + (slot - range.baseShaderRegister);
			if (base >= capacity || offset >= capacity - base)
				return false;
			result.source.ptr = heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(base + offset) * stride;
			result.volatileDescriptor = root.version < 0x11 || (range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
			// Volatile ranges may be initialized for the first time after Close.
			return type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || ReadView(result.source, result.view) || result.volatileDescriptor;
		}
	}
	return false;
}

bool DX12AllocateInheritedComputeTable(ID3D12Device *device, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE &cpu,
	D3D12_GPU_DESCRIPTOR_HANDLE &gpu, UINT &stride, ID3D12DescriptorHeap *&heap)
{
	if (!count || count > pageSize)
		return false;
	if (pageDevice != device || !page || count > pageSize - used) {
		const D3D12_DESCRIPTOR_HEAP_DESC desc{heapType, pageSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		ComPtr<ID3D12DescriptorHeap> next;
		if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&next))))
			return false;
		page = std::move(next);
		pageDevice = device;
		used = 0;
	}
	stride = device->GetDescriptorHandleIncrementSize(heapType);
	heap = page.Get();
	cpu.ptr = heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(used) * stride;
	gpu.ptr = heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(used) * stride;
	used += count;
	return true;
}

void DX12ClearInheritedComputePage()
{
	inlineUploads.Reset();
	page.Reset();
	pageDevice = nullptr;
	used = 0;
}

bool DX12RecordLiveComputeViews(ID3D12GraphicsCommandList *list, ID3D12Device *device, std::vector<DX12InheritedComputeView> views, DX12ComputeViewWrites writes)
{
	if (views.empty())
		return true;
	std::lock_guard lock(recordingsLock);
	auto &recording = recordings[list];
	if (!recording) {
		recording = Microsoft::WRL::Make<Recording>();
		if (!recording) {
			recordings.erase(list);
			return false;
		}
		recording->device = device;
		DX12RetainRecordedPipelineObject(list, DX12CommandListRuntime::GetStatePtrFast(list), recording.Get());
	}
	recording->dispatches.push_back({std::move(views), std::move(writes)});
	recordingCount.store(recordings.size(), std::memory_order_release);
	return true;
}

void DX12ForgetLiveComputeViews(ID3D12CommandList *list)
{
	if (!recordingCount.load(std::memory_order_acquire))
		return;
	decltype(recordings)::node_type retired;
	{
		std::lock_guard lock(recordingsLock);
		retired = recordings.extract(list);
		recordingCount.store(recordings.size(), std::memory_order_release);
	}
}

void DX12RefreshLiveComputeViews(UINT count, ID3D12CommandList *const *lists)
{
	if (!lists || !recordingCount.load(std::memory_order_acquire))
		return;
	std::lock_guard lock(recordingsLock);
	for (UINT i = 0; i < count; ++i) {
		auto it = recordings.find(lists[i]);
		if (it == recordings.end())
			continue;
		for (auto &dispatch : it->second->dispatches) {
			for (auto &binding : dispatch.views) {
				if (binding.srv.dimension != D3D12_SRV_DIMENSION_UNKNOWN) {
					DX12WriteInheritedSrv(it->second->device.Get(), binding, dispatch.writes, false);
					continue;
				}
				D3D12_CONSTANT_BUFFER_VIEW_DESC next{};
				if (!ReadView(binding.source, next) || dispatch.writes.Overlaps(next.BufferLocation))
					next = {};
				// Leave a descriptor referenced by an earlier submission untouched
				// unless the application has actually changed the original binding.
				if (next.BufferLocation == binding.view.BufferLocation && next.SizeInBytes == binding.view.SizeInBytes)
					continue;
				it->second->device->CreateConstantBufferView(next.BufferLocation ? &next : nullptr, binding.destination);
				binding.view = next;
			}
		}
	}
}

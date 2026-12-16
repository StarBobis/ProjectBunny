#include "DX12CapturedTexture.h"
#include "Runtime/DX12IndirectCommand.h"
#include "DX12ModRuntimeInternal.h"
#include "DX12InheritedComputeViews.h"
#include "DX12UploadPageAllocator.h"
#include "DX12DispatchConstantBuffer.h"
#include <wrl/implements.h>

// Volatile counters and samplers can become usable or invalid after Close.
// The submission-time decision lives beside the
// dispatch arguments. Each recording has its own range through allocator reset.
class DX12ConditionalComputeDispatch {
public:
	Microsoft::WRL::ComPtr<ID3D12Resource> arguments;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	UINT64 offset = 0;
	UINT *count = nullptr;
	bool enabled = false;

	DX12ConditionalComputeDispatch() = default;
	DX12ConditionalComputeDispatch(const DX12ConditionalComputeDispatch &) = delete;
	DX12ConditionalComputeDispatch &operator=(const DX12ConditionalComputeDispatch &) = delete;
	~DX12ConditionalComputeDispatch() {
		if (count) {
			const SIZE_T start = static_cast<SIZE_T>(offset) + sizeof(D3D12_DISPATCH_ARGUMENTS);
			const D3D12_RANGE written{start, start + sizeof(UINT)};
			arguments->Unmap(0, &written);
		}
	}
	void SetEnabled(bool next) {
		if (enabled != next) {
			*count = next ? 1u : 0u;
			enabled = next;
		}
	}
};

namespace {
using Microsoft::WRL::ComPtr;
constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
struct DescriptorPage {
	ComPtr<ID3D12DescriptorHeap> heap;
	ID3D12Device *device = nullptr;
	UINT used = 0;
};
DescriptorPage resourcePage, samplerPage;
DX12UploadPageAllocator inlineUploads;
DX12UploadPageAllocator dispatchArguments;
ComPtr<ID3D12CommandSignature> dispatchSignature;
ID3D12Device *dispatchDevice = nullptr;

struct Dispatch {
	std::vector<DX12InheritedComputeView> views;
	std::vector<DX12InheritedComputeView> outputs;
	std::vector<DX12LiveComputeSampler> samplers;
	DX12ComputeViewAccess fixed;
	std::shared_ptr<DX12ConditionalComputeDispatch> conditional;
};
struct Recording : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
	ComPtr<ID3D12Device> device;
	std::vector<Dispatch> dispatches;
};
std::mutex recordingsLock;
std::unordered_map<ID3D12CommandList *, ComPtr<Recording>> recordings;
std::atomic<size_t> recordingCount{0};

// Called under recordingsLock.
ComPtr<ID3D12CommandSignature> DispatchSignatureLocked(ID3D12Device *device)
{
	if (dispatchDevice != device || !dispatchSignature) {
		auto signature = DX12IndirectCommand::CreateSignature(device, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, sizeof(D3D12_DISPATCH_ARGUMENTS));
		if (!signature)
			return {};
		dispatchSignature = std::move(signature);
		dispatchDevice = device;
	}
	return dispatchSignature;
}

// A second Map keeps the live count accessible after the allocator advances or F10 drops the page.
std::shared_ptr<DX12ConditionalComputeDispatch> MakeConditionalDispatch(ID3D12Device *device, const std::array<UINT, 3> &groups, bool enabled)
{
	auto signature = DispatchSignatureLocked(device);
	if (!signature)
		return {};
	auto command = std::make_shared<DX12ConditionalComputeDispatch>();
	const UINT words[]{groups[0], groups[1], groups[2], enabled ? 1u : 0u};
	D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	if (!dispatchArguments.Allocate(device, words, sizeof(words), &command->arguments, &address, sizeof(UINT)))
		return {};
	command->offset = address - command->arguments->GetGPUVirtualAddress();
	void *mapped = nullptr;
	const D3D12_RANGE noRead{};
	if (FAILED(command->arguments->Map(0, &noRead, &mapped)))
		return {};
	command->count = reinterpret_cast<UINT *>(static_cast<BYTE *>(mapped) + command->offset + sizeof(D3D12_DISPATCH_ARGUMENTS));
	command->enabled = enabled;
	command->signature = std::move(signature);
	return command;
}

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

}

DX12ComputeViewLayout DX12ComputeViewLayout::FromReflection(const D3D12_SHADER_INPUT_BIND_DESC &binding,
	bool structured, bool raw, bool counter)
{
	DX12ComputeViewLayout layout;
	layout.requiresCounter = counter;
	layout.dimension = static_cast<D3D12_SRV_DIMENSION>(binding.Dimension);
	layout.nullFormat = raw ? DXGI_FORMAT_R32_TYPELESS : structured ? DXGI_FORMAT_UNKNOWN :
		binding.ReturnType == D3D_RETURN_TYPE_UINT ? DXGI_FORMAT_R32_UINT :
		binding.ReturnType == D3D_RETURN_TYPE_SINT ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R32_FLOAT;
	if (structured && binding.NumSamples <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
		layout.stride = binding.NumSamples;
	if ((binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2DMS || binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY) &&
		binding.NumSamples != UINT_MAX)
		layout.sampleCount = binding.NumSamples;
	return layout;
}

D3D12_SHADER_RESOURCE_VIEW_DESC DX12ComputeViewLayout::NullView() const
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

D3D12_UNORDERED_ACCESS_VIEW_DESC DX12ComputeViewLayout::NullUav() const
{
	D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
	desc.ViewDimension = static_cast<D3D12_UAV_DIMENSION>(dimension);
	desc.Format = nullFormat;
	switch (desc.ViewDimension) {
	case D3D12_UAV_DIMENSION_BUFFER:
		desc.Buffer.NumElements = 1;
		desc.Buffer.StructureByteStride = nullFormat == DXGI_FORMAT_UNKNOWN ? (std::max)(4u, stride) : 0;
		desc.Buffer.Flags = nullFormat == DXGI_FORMAT_R32_TYPELESS ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
		break;
	case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: desc.Texture1DArray.ArraySize = 1; break;
	case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: desc.Texture2DArray.ArraySize = 1; break;
	case D3D12_UAV_DIMENSION_TEXTURE3D: desc.Texture3D.WSize = 1; break;
	default: break;
	}
	return desc;
}

bool DX12ComputeViewLayout::Matches(D3D12_SRV_DIMENSION viewDimension, DXGI_FORMAT format, UINT structureStride, bool raw) const
{
	if (viewDimension != dimension)
		return false;
	if (dimension == D3D12_SRV_DIMENSION_BUFFER) {
		if (raw)
			return nullFormat == DXGI_FORMAT_R32_TYPELESS;
		if (structureStride)
			return nullFormat == DXGI_FORMAT_UNKNOWN && (!stride || stride == structureStride);
	}
	return format != DXGI_FORMAT_UNKNOWN && SrvNumberType(format) == nullFormat;
}

bool DX12WriteInheritedSrv(ID3D12Device *device, DX12InheritedComputeView &binding, const DX12ComputeResourceSet &writes, bool recording)
{
	using Shadow = DX12DescriptorHeapShadowUtils;
	Shadow::ResolvedHeapSlot slot;
	DescriptorHeapRecord::StateLocks::SlotIdentity identity;
	auto clear = [&] {
		if (recording && !binding.volatileDescriptor)
			return false;
		if (binding.version != 0) {
			const auto null = binding.layout.NullView();
			device->CreateShaderResourceView(nullptr, &null, binding.destination);
			binding.resource.Reset();
			binding.version = 0;
		}
		return true;
	};
	if (!DX12StageGates::CompleteLogicalViews() || !DX12StageGates::CompleteMirror() ||
		!Shadow::ResolveHeapSlotFast(binding.source.ptr, heapType, &slot) || !slot.heap->stateLocks ||
		!slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &identity) || !identity.valueId)
		return clear();
	if (identity.version == binding.version)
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
		resource.Attach(DX12AcquireTrackedViewResource(record.resource, record.viewResourceGeneration));
		if (!resource)
			return clear();
		if (!record.hasDesc) {
			const auto desc = resource->GetDesc();
			view.ViewDimension = DX12DefaultTextureViewDimension(desc);
			view.Format = desc.Format;
		}
	}
	if (resource) {
		if (record.staticReplacement && std::ranges::find(writes.resources, resource.Get()) != writes.resources.end())
			return !recording && clear();
		if (binding.layout.sampleCount && resource->GetDesc().SampleDesc.Count != binding.layout.sampleCount)
			return clear();
		if (view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
			writes.Overlaps(resource->GetGPUVirtualAddress(), resource->GetDesc().Width))
			return !recording && clear();
	}
	const bool buffer = view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
	if (!binding.layout.Matches(view.ViewDimension, view.Format, buffer ? view.Buffer.StructureByteStride : 0,
		buffer && (view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)) || !Shadow::CopyReadableDescriptors(slot, 1, binding.destination))
		return clear();
	DescriptorHeapRecord::StateLocks::SlotIdentity after;
	if (!slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &after) || identity.version != after.version) {
		binding.version = UINT64_MAX;
		return clear();
	}
	binding.resource = std::move(resource);
	binding.version = identity.version;
	return true;
}

static bool WriteInheritedUav(ID3D12Device *device, DX12InheritedComputeView &binding, const DX12ComputeViewAccess &access, bool recording)
{
	using Shadow = DX12DescriptorHeapShadowUtils;
	auto clear = [&] {
		if (recording && !binding.volatileDescriptor)
			return false;
		if (binding.version != 0) {
			const auto null = binding.layout.NullUav();
			device->CreateUnorderedAccessView(nullptr, nullptr, &null, binding.destination);
			binding.resource.Reset();
			binding.counter.Reset();
			binding.counterAddress = 0;
			binding.version = 0;
		}
		return true;
	};
	const auto conflicts = [&](ID3D12Resource *resource, D3D12_GPU_VIRTUAL_ADDRESS counter) {
		return access.reads.Contains(resource) || access.writes.Contains(resource) ||
			access.reads.Overlaps(counter, sizeof(UINT)) || access.writes.Overlaps(counter, sizeof(UINT));
	};
	if (binding.rootAddress)
		return !conflicts(binding.resource.Get(), 0);
	Shadow::ResolvedHeapSlot slot;
	DescriptorHeapRecord::StateLocks::SlotIdentity identity;
	if (!DX12StageGates::CompleteLogicalViews() || !Shadow::ResolveHeapSlotFast(binding.source.ptr, heapType, &slot) ||
		!slot.heap->stateLocks || !slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &identity) || !identity.valueId)
		return clear();
	if (binding.version == identity.version)
		return !conflicts(binding.resource.Get(), binding.counterAddress) || (!recording && clear());
	DescriptorRecord record;
	if (!Shadow::ReadDescriptorFromSlot(binding.source.ptr, heapType, &record) || record.valueId != identity.valueId ||
		record.kindId != DescriptorKind::UAV_ID)
		return clear();
	ComPtr<ID3D12Resource> resource;
	auto view = record.uav;
	if (record.resource) {
		resource.Attach(DX12AcquireTrackedViewResource(record.resource, record.viewResourceGeneration));
		if (!resource)
			return clear();
		if (!record.hasDesc) {
			const auto desc = resource->GetDesc();
			view.ViewDimension = static_cast<D3D12_UAV_DIMENSION>(DX12DefaultTextureViewDimension(desc));
			view.Format = desc.Format;
		}
	}
	const bool buffer = view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
	if (!binding.layout.Matches(static_cast<D3D12_SRV_DIMENSION>(view.ViewDimension), view.Format,
		buffer ? view.Buffer.StructureByteStride : 0, buffer && (view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW)))
		return clear();
	ComPtr<ID3D12Resource> counter;
	D3D12_GPU_VIRTUAL_ADDRESS counterAddress = 0;
	if (binding.layout.requiresCounter) {
		if (!buffer || !resource || !record.hasDesc || !view.Buffer.StructureByteStride)
			return clear();
		counter.Attach(DX12AcquireTrackedViewResource(record.counterResource, record.counterResourceGeneration));
		if (!counter)
			return clear();
		const auto offset = view.Buffer.CounterOffsetInBytes;
		const auto width = counter->GetDesc().Width;
		if (offset % D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT || offset > width || width - offset < sizeof(UINT))
			return clear();
		counterAddress = counter->GetGPUVirtualAddress() + offset;
	} else if (buffer) {
		view.Buffer.CounterOffsetInBytes = 0;
	}
	if (conflicts(resource.Get(), counterAddress))
		return !recording && clear();
	device->CreateUnorderedAccessView(resource.Get(), counter.Get(), record.hasDesc ? &view : nullptr, binding.destination);
	binding.resource = std::move(resource);
	binding.counter = std::move(counter);
	binding.counterAddress = counterAddress;
	binding.version = identity.version;
	return true;
}

static void AddInheritedWrite(DX12ComputeResourceSet &writes, const DX12InheritedComputeView &view)
{
	writes.Add(view.resource.Get());
	if (view.counterAddress)
		writes.buffers.push_back({view.counterAddress, sizeof(UINT)});
}

static bool WriteInheritedUavs(ID3D12Device *device, std::vector<DX12InheritedComputeView> &outputs,
	const std::vector<DX12InheritedComputeView> &liveInputs, DX12ComputeViewAccess &fixed, bool recording)
{
	if (outputs.empty())
		return true;
	auto access = fixed;
	for (const auto &input : liveInputs)
		DX12AddInheritedRead(access.reads, input);
	for (auto &output : outputs) {
		if (!WriteInheritedUav(device, output, access, recording))
			return false;
		AddInheritedWrite(access.writes, output);
		if (recording && !output.volatileDescriptor)
			AddInheritedWrite(fixed.writes, output);
	}
	return true;
}

void DX12ComputeResourceSet::Add(ID3D12Resource *resource)
{
	if (!resource)
		return;
	resources.push_back(resource);
	const auto desc = resource->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		buffers.push_back({resource->GetGPUVirtualAddress(), desc.Width});
}

bool DX12ComputeResourceSet::Contains(ID3D12Resource *resource) const
{
	if (!resource)
		return false;
	if (std::ranges::find(resources, resource) != resources.end())
		return true;
	const auto desc = resource->GetDesc();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && Overlaps(resource->GetGPUVirtualAddress(), desc.Width);
}

void DX12AddInheritedRead(DX12ComputeResourceSet &reads, const DX12InheritedComputeView &view)
{
	reads.Add(view.resource.Get());
	if (view.view.BufferLocation)
		reads.buffers.push_back({view.view.BufferLocation, view.view.SizeInBytes});
}

bool DX12ComputeResourceSet::Overlaps(D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 bytes) const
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

const DX12RootSignatureSummary *DX12InheritedComputeViews::Root(const DX12SimulateContext &state)
{
	return root.parsed || (DX12GetRootSignatureSummary(state.computeRootSignature, &root) && root.parsed) ? &root : nullptr;
}

bool DX12BoundTableSource(ID3D12Device *device, const DX12SimulateContext &state,
	const DX12RootDescriptorRangeSummary &range, UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE &source, bool graphics)
{
	const bool sampler = range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
	auto *heap = sampler ? state.samplerHeap : state.cbvSrvUavHeap;
	const bool covered = range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ?
		DX12StageGates::CompleteLogical() : DX12StageGates::CompleteLogicalViews();
	if (!heap || range.rootParameterIndex >= std::size(state.computeRootTables) || !covered)
		return false;
	const auto &bound = graphics ? state.graphicsRootTables[range.rootParameterIndex] : state.computeRootTables[range.rootParameterIndex];
	const auto start = heap->GetGPUDescriptorHandleForHeapStart().ptr;
	const UINT stride = device->GetDescriptorHandleIncrementSize(sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : heapType);
	if (!bound.valid || !stride || bound.baseDescriptor.ptr < start || (bound.baseDescriptor.ptr - start) % stride)
		return false;
	const auto base = (bound.baseDescriptor.ptr - start) / stride;
	const auto reserved = sampler ? 0u : DX12DirectDraw::GetLogicalHeapCount(heap);
	const UINT capacity = reserved ? reserved : heap->GetDesc().NumDescriptors;
	const UINT64 offset = UINT64(range.effectiveOffset) + (slot - range.baseShaderRegister);
	if (base >= capacity || offset >= capacity - base)
		return false;
	source.ptr = heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(base + offset) * stride;
	return true;
}

bool DX12InheritedComputeViews::Resolve(ID3D12Device *device, DX12SimulateContext &state,
	D3D12_DESCRIPTOR_RANGE_TYPE type, UINT slot, UINT64 requiredWords, DX12InheritedComputeView &result, ComPtr<ID3D12Resource> &upload)
{
	if (!Root(state))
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
		const bool rootUav = type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_UAV;
		if ((rootCbv || rootSrv || rootUav) && !parameter.registerSpace && parameter.shaderRegister == slot) {
			const auto &bound = state.computeRootDescriptors[index];
			if (!bound.valid || bound.type != parameter.parameterType ||
				state.rootBufferGeneration != DX12ModGetReloadGenerationFast() || !(state.observedRootBuffers & (UINT64{1} << index)))
				return false;
			result.rootAddress = bound.address;
			return true;
		}
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			continue;
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != type || range.registerSpace || slot < range.baseShaderRegister ||
				slot - range.baseShaderRegister >= range.numDescriptors)
				continue;
			if (!DX12BoundTableSource(device, state, range, slot, result.source))
				return false;
			result.volatileDescriptor = root.version < 0x11 || (range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
			// Volatile ranges may be initialized for the first time after Close.
			return type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || ReadView(result.source, result.view) || result.volatileDescriptor;
		}
	}
	return false;
}

static std::mutex gInheritedComputePageMutex;

bool DX12AllocateInheritedComputeTable(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE &cpu,
	D3D12_GPU_DESCRIPTOR_HANDLE &gpu, UINT &stride, ID3D12DescriptorHeap *&heap,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> *outRetained)
{
	if (outRetained)
		outRetained->Reset();
	if (!device)
		return false;
	const bool sampler = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
	const UINT capacity = sampler ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE : 4096;
	if (!count || count > capacity)
		return false;
	std::lock_guard<std::mutex> pageLock(gInheritedComputePageMutex);
	auto &page = sampler ? samplerPage : resourcePage;
	if (page.device != device || !page.heap || count > capacity - page.used) {
		const D3D12_DESCRIPTOR_HEAP_DESC desc{type, capacity, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		ComPtr<ID3D12DescriptorHeap> next;
		if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&next))))
			return false;
		page = {std::move(next), device, 0};
	}
	stride = device->GetDescriptorHandleIncrementSize(type);
	heap = page.heap.Get();
	if (outRetained)
		*outRetained = page.heap;
	cpu.ptr = heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(page.used) * stride;
	gpu.ptr = heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(page.used) * stride;
	page.used += count;
	return true;
}

void DX12ClearInheritedComputePage()
{
	inlineUploads.Reset();
	{
		std::lock_guard<std::mutex> pageLock(gInheritedComputePageMutex);
		resourcePage = {};
		samplerPage = {};
	}
	std::lock_guard lock(recordingsLock);
	dispatchArguments.Reset();
	dispatchSignature.Reset();
	dispatchDevice = nullptr;
}

static bool CountersReady(const std::vector<DX12InheritedComputeView> &outputs)
{
	return std::ranges::all_of(outputs, [](const auto &view) { return !view.layout.requiresCounter || view.counter; });
}

bool DX12RecordInheritedComputeViews(ID3D12GraphicsCommandList *list, ID3D12Device *device,
	std::vector<DX12InheritedComputeView> inputs, std::vector<DX12InheritedComputeView> outputs,
	std::vector<DX12LiveComputeSampler> samplers, DX12ComputeViewAccess fixed, std::vector<D3D12_RESOURCE_BARRIER> &ordering, const std::array<UINT, 3> &groups,
	std::shared_ptr<DX12ConditionalComputeDispatch> &conditional)
{
	if (!WriteInheritedUavs(device, outputs, inputs, fixed, true))
		return false;
	// Order both sides of the injected dispatch. A volatile UAV can point to
	// a different resource when the game submits the same command list again.
	const bool volatileOutput = std::ranges::any_of(outputs, &DX12InheritedComputeView::volatileDescriptor);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	if (volatileOutput)
		ordering.push_back(barrier);
	const auto retainOutput = [&](ID3D12Resource *resource) {
		DX12RetainRecordedPipelineObject(list, DX12CommandListRuntime::GetStatePtrFast(list), resource);
		if (!volatileOutput) {
			barrier.UAV.pResource = resource;
			ordering.push_back(barrier);
		}
	};
	for (const auto &output : outputs) {
		if (output.volatileDescriptor || !output.resource)
			continue;
		retainOutput(output.resource.Get());
		if (output.counter && output.counter != output.resource)
			retainOutput(output.counter.Get());
	}
	std::erase_if(outputs, [](const auto &output) { return !output.volatileDescriptor; });
	if (inputs.empty() && outputs.empty() && samplers.empty())
		return true;
	std::lock_guard lock(recordingsLock);
	if (!samplers.empty() || std::ranges::any_of(outputs, [](const auto &view) { return view.layout.requiresCounter; })) {
		const bool ready = std::ranges::all_of(samplers, [](const auto &sampler) { return sampler.valueId != 0; });
		conditional = MakeConditionalDispatch(device, groups, ready && CountersReady(outputs));
		if (!conditional)
			return false;
	}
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
	recording->dispatches.push_back({std::move(inputs), std::move(outputs), std::move(samplers), std::move(fixed), conditional});
	recordingCount.store(recordings.size(), std::memory_order_release);
	return true;
}

ComPtr<ID3D12CommandSignature> DX12GetComputeDispatchSignature(ID3D12Device *device)
{
	std::lock_guard lock(recordingsLock);
	return DispatchSignatureLocked(device);
}

void DX12IssueCustomDispatch(ID3D12GraphicsCommandList *list, const std::array<UINT, 3> &groups,
	const std::shared_ptr<DX12ConditionalComputeDispatch> &conditional, const DX12GpuDispatchArguments *indirect)
{
	if (indirect) {
		auto *count = conditional ? conditional->arguments.Get() : nullptr;
		const UINT64 countOffset = conditional ? conditional->offset + sizeof(D3D12_DISPATCH_ARGUMENTS) : 0;
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::ExecuteIndirect, list, indirect->buffer.Get(), count, indirect->offset, countOffset, 0, 1);
		list->ExecuteIndirect(indirect->signature.Get(), 1, indirect->buffer.Get(), indirect->offset, count, countOffset);
	} else if (conditional)
		list->ExecuteIndirect(conditional->signature.Get(), 1, conditional->arguments.Get(), conditional->offset,
			conditional->arguments.Get(), conditional->offset + sizeof(D3D12_DISPATCH_ARGUMENTS));
	else
		list->Dispatch(groups[0], groups[1], groups[2]);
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
				if (binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN) {
					DX12WriteInheritedSrv(it->second->device.Get(), binding, dispatch.fixed.writes, false);
					continue;
				}
				D3D12_CONSTANT_BUFFER_VIEW_DESC next{};
				if (!ReadView(binding.source, next) || dispatch.fixed.writes.Overlaps(next.BufferLocation, next.SizeInBytes))
					next = {};
				// Leave a descriptor referenced by an earlier submission untouched
				// unless the application has actually changed the original binding.
				if (next.BufferLocation == binding.view.BufferLocation && next.SizeInBytes == binding.view.SizeInBytes)
					continue;
				it->second->device->CreateConstantBufferView(next.BufferLocation ? &next : nullptr, binding.destination);
				binding.view = next;
			}
			WriteInheritedUavs(it->second->device.Get(), dispatch.outputs, dispatch.views, dispatch.fixed, false);
			if (dispatch.conditional) {
				bool ready = CountersReady(dispatch.outputs);
				for (auto &sampler : dispatch.samplers)
					ready &= sampler.Refresh(it->second->device.Get());
				dispatch.conditional->SetEnabled(ready);
			}
		}
	}
}

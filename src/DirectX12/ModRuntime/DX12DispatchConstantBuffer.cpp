#include "DX12DispatchConstantBuffer.h"
#include "DX12ModRuntimeInternal.h"
#include "DX12DirectDrawSrv.h"
#include "Runtime/DX12IndirectCommand.h"
#include "DX12UploadPageAllocator.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
std::map<std::pair<ID3D12Device *, std::wstring>, ComPtr<ID3D12Resource>> uploads;

ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device *device, UINT64 size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = type;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = desc.MipLevels = desc.DepthOrArraySize = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = flags;
	ComPtr<ID3D12Resource> buffer;
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer))))
		return {};
	return buffer;
}

constexpr UINT maxInlineWords = D3D12_MAX_ROOT_COST;
using InlineWords = std::array<UINT, maxInlineWords>;
constexpr UINT dispatchBytes = sizeof(D3D12_DISPATCH_ARGUMENTS);
constexpr UINT maxArgumentBytes = sizeof(InlineWords) + dispatchBytes;

// The layout is fixed by the native root signature and the set of patched
// roots, always ordered as declared. Keep only the most recently used layout.
ComPtr<ID3D12RootSignature> cachedRoot;
UINT64 cachedRootMask = 0;
ComPtr<ID3D12CommandSignature> cachedSignature;
DX12UploadPageAllocator argumentUploads;

D3D12_RESOURCE_BARRIER BufferTransition(ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
	return barrier;
}

std::map<std::pair<ID3D12Device *, std::wstring>, InlineWords> inlineUploads;

ComPtr<ID3D12Resource> CreatePaddedUpload(ID3D12Device *device, const DX12ComputeBufferSnapshot *source, UINT64 offset, UINT bytes)
{
	auto buffer = CreateBuffer(device, maxBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	const D3D12_RANGE noRead{0, 0};
	void *dst = nullptr;
	if (!buffer || FAILED(buffer->Map(0, &noRead, &dst)))
		return {};
	if (source && bytes && !DX12ReadImmutableBufferBytes(*source, offset, bytes, dst)) {
		buffer->Unmap(0, &noRead);
		return {};
	}
	std::memset(static_cast<unsigned char *>(dst) + bytes, 0, maxBytes - bytes);
	buffer->Unmap(0, nullptr);
	return buffer;
}

// Only immutable, whole named uploads enter this cache. The empty key holds the
// device's zero buffer. Command lists retain their own references across F10.
ComPtr<ID3D12Resource> PaddedUpload(ID3D12Device *device, const std::wstring &name, const DX12ComputeBufferSnapshot *source, UINT bytes)
{
	const auto key = std::make_pair(device, name);
	if (auto found = uploads.find(key); found != uploads.end())
		return found->second;
	auto buffer = CreatePaddedUpload(device, source, 0, bytes);
	if (buffer)
		uploads.emplace(key, buffer);
	return buffer;
}
}

bool DX12ReadUploadBytes(ID3D12Resource *source, UINT64 offset, UINT bytes, void *destination)
{
	const auto desc = source->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset > desc.Width ||
		bytes > desc.Width - offset || offset > SIZE_MAX - bytes)
		return false;
	void *src = nullptr;
	const D3D12_RANGE range{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + bytes)};
	if (FAILED(source->Map(0, &range, &src)))
		return false;
	std::memcpy(destination, static_cast<const unsigned char *>(src) + offset, bytes);
	const D3D12_RANGE noWrite{0, 0};
	source->Unmap(0, &noWrite);
	return true;
}

bool DX12CanReadImmutableBufferBytes(const DX12ComputeBufferSnapshot &view)
{
	if (view.immutableCpuBytes)
		return true;
	if (!view.resource)
		return false;
	D3D12_HEAP_PROPERTIES props{};
	D3D12_HEAP_FLAGS flags{};
	return SUCCEEDED(view.resource->GetHeapProperties(&props, &flags)) &&
		(props.Type == D3D12_HEAP_TYPE_UPLOAD || props.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
		 props.Type == D3D12_HEAP_TYPE_READBACK);
}

bool DX12ReadImmutableBufferBytes(const DX12ComputeBufferSnapshot &view, UINT64 offset, UINT bytes, void *destination)
{
	if (!destination)
		return false;
	if (!bytes)
		return true;
	if (view.immutableCpuBytes) {
		const size_t total = view.immutableCpuBytes->size();
		if (offset > total || bytes > total - static_cast<size_t>(offset))
			return false;
		std::memcpy(destination, view.immutableCpuBytes->data() + static_cast<size_t>(offset), bytes);
		return true;
	}
	if (!view.resource || !DX12CanReadImmutableBufferBytes(view))
		return false;
	return DX12ReadUploadBytes(view.resource.Get(), offset, bytes, destination);
}

void DX12ClearDispatchConstantBuffers()
{
	uploads.clear();
	inlineUploads.clear();
	cachedSignature.Reset();
	cachedRoot.Reset();
	argumentUploads.Reset();
}

bool DX12ReadDispatchInlineConstants(ID3D12Device *device, const std::wstring &name,
	const DX12ComputeBufferSource &source, UINT *words, UINT count)
{
	const auto &view = source.view;
	if (!view.resource || !count || count > maxInlineWords || (!source.residentUpload && !view.immutableUpload))
		return false;
	if (!source.residentUpload || name.empty()) {
		const auto bytes = static_cast<UINT>((std::min)(view.byteWidth, UINT64{sizeof(UINT)} * count));
		return DX12ReadImmutableBufferBytes(view, view.resourceOffset, bytes, words);
	}
	const auto key = std::make_pair(device, name);
	auto it = inlineUploads.find(key);
	if (it == inlineUploads.end()) {
		InlineWords data{};
		const auto bytes = static_cast<UINT>((std::min)(view.byteWidth, UINT64{sizeof(data)}));
		if (!DX12ReadImmutableBufferBytes(view, view.resourceOffset, bytes, data.data()))
			return false;
		it = inlineUploads.emplace(key, data).first;
	}
	std::copy_n(it->second.data(), count, words);
	return true;
}

bool DX12DispatchBuffer::PrepareViewCopy(ID3D12Device *device, DX12ComputeBufferSource source, bool writable)
{
	buffer = CreateBuffer(device, source.view.byteWidth, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
		writable ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
	state = writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	copy = std::move(source);
	return buffer != nullptr;
}

bool DX12DispatchBuffer::PrepareConstant(ID3D12Device *device, const std::wstring &name,
	const DX12ComputeBufferSource &source, bool fullWindow, bool staticData)
{
	const auto &view = source.view;
	// DATA_STATIC requires the bytes to be ready when the CPU records the binding.
	if (staticData && view.resource && !source.residentUpload && !view.immutableUpload)
		return false;
	const UINT bytes = static_cast<UINT>((std::min)(view.byteWidth, UINT64{maxBytes}));
	if (view.resource) {
		const auto desc = view.resource->GetDesc();
		if (!bytes || desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || view.resourceOffset > desc.Width ||
			bytes > desc.Width - view.resourceOffset)
			return false;
	} else if (!name.empty()) {
		return false;
	}
	descriptor.SizeInBytes = fullWindow ? maxBytes : (bytes + alignment - 1) / alignment * alignment;
	if (!view.resource && !fullWindow)
		return true;
	if (view.resource && bytes == descriptor.SizeInBytes && view.resourceOffset % alignment == 0) {
		buffer = view.resource;
		state = source.state;
		descriptor.BufferLocation = buffer->GetGPUVirtualAddress() + view.resourceOffset;
	} else {
		const bool cpuReadable = !view.resource || DX12CanReadImmutableBufferBytes(view);
		if (!view.resource || (!name.empty() && source.residentUpload && cpuReadable && view.resourceOffset == 0 && bytes == view.resource->GetDesc().Width)) {
			buffer = PaddedUpload(device, name, view.resource ? &view : nullptr, bytes);
		} else if (cpuReadable && (source.residentUpload || view.immutableUpload || staticData)) {
			buffer = CreatePaddedUpload(device, &view, view.resourceOffset, bytes);
		} else if (staticData) {
			return false;
		} else {
			buffer = CreateBuffer(device, descriptor.SizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
			if (bytes < descriptor.SizeInBytes) {
				zero = PaddedUpload(device, {}, nullptr, 0);
				if (!zero)
					return false;
			}
			copy = source;
			copy.view.byteWidth = bytes;
			state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		}
		if (!buffer)
			return false;
		descriptor.BufferLocation = buffer->GetGPUVirtualAddress();
	}
	return descriptor.BufferLocation && descriptor.BufferLocation % alignment == 0;
}

std::shared_ptr<const DX12RootBufferBlit> DX12RootBufferBlit::ForDevice(ID3D12Device *device)
{
	if (!device)
		return nullptr;
	static std::mutex mutex;
	static std::weak_ptr<const DX12RootBufferBlit> cached;
	std::lock_guard lock(mutex);
	if (auto active = cached.lock(); active && active->owner.Get() == device)
		return active;

	static ComPtr<ID3DBlob> cbvBc, srvBc, uavBc;
	if (!cbvBc) {
		constexpr char cbvShader[] =
			"cbuffer Src : register(b0) { uint4 srcData[4096]; };"
			"RWByteAddressBuffer Dst : register(u0);"
			"cbuffer Info : register(b1) { uint srcBytes; uint paddedWords; };"
			"[numthreads(64, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {"
			"  uint idx = t.x;"
			"  if (idx >= paddedWords) return;"
			"  uint bytePos = idx * 4;"
			"  uint val = 0;"
			"  if (bytePos < srcBytes) {"
			"    uint4 row = srcData[idx >> 2];"
			"    uint lane = idx & 3;"
			"    val = lane == 0 ? row.x : (lane == 1 ? row.y : (lane == 2 ? row.z : row.w));"
			"    uint avail = srcBytes - bytePos;"
			"    if (avail < 4) val &= ((1u << (avail * 8)) - 1u);"
			"  }"
			"  Dst.Store(bytePos, val);"
			"}";
		if (FAILED(D3DCompile(cbvShader, sizeof(cbvShader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cbvBc, nullptr)))
			return nullptr;
	}
	if (!srvBc) {
		constexpr char srvShader[] =
			"ByteAddressBuffer Src : register(t0);"
			"RWByteAddressBuffer Dst : register(u0);"
			"cbuffer Info : register(b0) { uint words; };"
			"[numthreads(64, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {"
			"  if (t.x < words) Dst.Store(t.x * 4, Src.Load(t.x * 4));"
			"}";
		if (FAILED(D3DCompile(srvShader, sizeof(srvShader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &srvBc, nullptr)))
			return nullptr;
	}
	if (!uavBc) {
		constexpr char uavShader[] =
			"RWByteAddressBuffer Src : register(u0);"
			"RWByteAddressBuffer Dst : register(u1);"
			"cbuffer Info : register(b0) { uint words; };"
			"[numthreads(64, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {"
			"  if (t.x < words) Dst.Store(t.x * 4, Src.Load(t.x * 4));"
			"}";
		if (FAILED(D3DCompile(uavShader, sizeof(uavShader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &uavBc, nullptr)))
			return nullptr;
	}

	auto makePipeline = [&](const D3D12_ROOT_PARAMETER *params, UINT count, ID3DBlob *bc,
		ComPtr<ID3D12RootSignature> &outRoot, ComPtr<ID3D12PipelineState> &outPso) {
		const D3D12_ROOT_SIGNATURE_DESC rsDesc{ count, params };
		ComPtr<ID3DBlob> encoded;
		if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr)) ||
			FAILED(device->CreateRootSignature(0, encoded->GetBufferPointer(), encoded->GetBufferSize(), IID_PPV_ARGS(&outRoot))))
			return false;
		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = outRoot.Get();
		psoDesc.CS = { bc->GetBufferPointer(), bc->GetBufferSize() };
		return SUCCEEDED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&outPso)));
	};

	auto created = std::make_shared<DX12RootBufferBlit>();
	{
		D3D12_ROOT_PARAMETER params[3]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[0].Descriptor = { 0, 0 };
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[1].Descriptor = { 0, 0 };
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[2].Constants = { 1, 0, 2 };
		if (!makePipeline(params, 3, cbvBc.Get(), created->cbvRoot, created->cbvPipeline))
			return nullptr;
	}
	{
		D3D12_ROOT_PARAMETER params[3]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].Descriptor = { 0, 0 };
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[1].Descriptor = { 0, 0 };
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[2].Constants = { 0, 0, 1 };
		if (!makePipeline(params, 3, srvBc.Get(), created->srvRoot, created->srvPipeline))
			return nullptr;
	}
	{
		D3D12_ROOT_PARAMETER params[3]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[0].Descriptor = { 0, 0 };
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[1].Descriptor = { 1, 0 };
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[2].Constants = { 0, 0, 1 };
		if (!makePipeline(params, 3, uavBc.Get(), created->uavRoot, created->uavPipeline))
			return nullptr;
	}
	created->owner = device;
	cached = created;
	return created;
}

void DX12RootBufferBlit::BlitCbv(ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS srcAddress,
	ID3D12Resource *dstBuffer, UINT srcBytes, UINT paddedBytes) const
{
	const UINT paddedWords = paddedBytes / sizeof(UINT);
	if (!paddedWords)
		return;
	const UINT info[2]{ srcBytes, paddedWords };
	list->SetComputeRootSignature(cbvRoot.Get());
	list->SetPipelineState(cbvPipeline.Get());
	list->SetComputeRootConstantBufferView(0, srcAddress);
	list->SetComputeRootUnorderedAccessView(1, dstBuffer->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstants(2, 2, info, 0);
	list->Dispatch((paddedWords + 63) / 64, 1, 1);
}

void DX12RootBufferBlit::BlitSrv(ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS srcAddress,
	ID3D12Resource *dstBuffer, UINT bytes) const
{
	const UINT words = bytes / sizeof(UINT);
	if (!words)
		return;
	list->SetComputeRootSignature(srvRoot.Get());
	list->SetPipelineState(srvPipeline.Get());
	list->SetComputeRootShaderResourceView(0, srcAddress);
	list->SetComputeRootUnorderedAccessView(1, dstBuffer->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstants(2, 1, &words, 0);
	list->Dispatch((words + 63) / 64, 1, 1);
}

void DX12RootBufferBlit::BlitUav(ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS srcAddress,
	D3D12_GPU_VIRTUAL_ADDRESS dstAddress, UINT bytes) const
{
	const UINT words = bytes / sizeof(UINT);
	if (!words)
		return;
	list->SetComputeRootSignature(uavRoot.Get());
	list->SetPipelineState(uavPipeline.Get());
	list->SetComputeRootUnorderedAccessView(0, srcAddress);
	list->SetComputeRootUnorderedAccessView(1, dstAddress);
	list->SetComputeRoot32BitConstants(2, 1, &words, 0);
	list->Dispatch((words + 63) / 64, 1, 1);
}

bool DX12DispatchBuffer::PrepareRootCbvBlit(ID3D12Device *device, ComPtr<ID3D12Resource> sourceResource,
	D3D12_GPU_VIRTUAL_ADDRESS address, UINT srcBytes, UINT paddedBytes)
{
	if (!device || !sourceResource || !address || !srcBytes || !paddedBytes ||
		paddedBytes > maxBytes || (paddedBytes % alignment) != 0)
		return false;
	rootBlitter = DX12RootBufferBlit::ForDevice(device);
	if (!rootBlitter)
		return false;
	buffer = CreateBuffer(device, paddedBytes, D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	if (!buffer)
		return false;
	descriptor = { buffer->GetGPUVirtualAddress(), paddedBytes };
	state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
	rootBlit = DX12RootBlitMode::Cbv;
	rootBlitAddress = address;
	rootBlitBytes = srcBytes;
	copy.view.resource = std::move(sourceResource);
	copy.view.byteWidth = srcBytes;
	return true;
}

bool DX12DispatchBuffer::PrepareRootViewBlit(ID3D12Device *device, ComPtr<ID3D12Resource> sourceResource,
	D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes, bool writable)
{
	if (!device || !sourceResource || !address || !bytes || (bytes % sizeof(UINT)) != 0 ||
		(address % sizeof(UINT)) != 0)
		return false;
	rootBlitter = DX12RootBufferBlit::ForDevice(device);
	if (!rootBlitter)
		return false;
	buffer = CreateBuffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	if (!buffer)
		return false;
	state = writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	rootBlit = writable ? DX12RootBlitMode::Uav : DX12RootBlitMode::Srv;
	rootBlitAddress = address;
	rootBlitBytes = bytes;
	copy.view.resource = std::move(sourceResource);
	copy.view.byteWidth = bytes;
	return true;
}

void DX12DispatchBuffer::RecordCopy(ID3D12GraphicsCommandList *list) const
{
	if (rootBlit != DX12RootBlitMode::None && rootBlitter && buffer) {
		if (rootBlit == DX12RootBlitMode::Cbv) {
			rootBlitter->BlitCbv(list, rootBlitAddress, buffer.Get(), rootBlitBytes, descriptor.SizeInBytes);
		} else if (rootBlit == DX12RootBlitMode::Srv) {
			rootBlitter->BlitSrv(list, rootBlitAddress, buffer.Get(), rootBlitBytes);
		} else if (rootBlit == DX12RootBlitMode::Uav) {
			D3D12_RESOURCE_BARRIER preUav{};
			preUav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			preUav.UAV.pResource = copy.view.resource.Get();
			list->ResourceBarrier(1, &preUav);
			rootBlitter->BlitUav(list, rootBlitAddress, buffer->GetGPUVirtualAddress(), rootBlitBytes);
		}
		if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
			D3D12_RESOURCE_BARRIER uavOrder{};
			uavOrder.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			uavOrder.UAV.pResource = buffer.Get();
			list->ResourceBarrier(1, &uavOrder);
		} else {
			const auto barrier = BufferTransition(buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, state);
			list->ResourceBarrier(1, &barrier);
		}
		return;
	}
	if (!copy.view.resource)
		return;
	const bool transition = !(copy.state & D3D12_RESOURCE_STATE_COPY_SOURCE);
	D3D12_RESOURCE_BARRIER sourceBarrier{};
	sourceBarrier.Transition = {copy.view.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		copy.state, D3D12_RESOURCE_STATE_COPY_SOURCE};
	if (transition)
		list->ResourceBarrier(1, &sourceBarrier);
	list->CopyBufferRegion(buffer.Get(), 0, copy.view.resource.Get(), copy.view.resourceOffset, copy.view.byteWidth);
	if (zero)
		list->CopyBufferRegion(buffer.Get(), copy.view.byteWidth, zero.Get(), 0, descriptor.SizeInBytes - copy.view.byteWidth);
	std::swap(sourceBarrier.Transition.StateBefore, sourceBarrier.Transition.StateAfter);
	D3D12_RESOURCE_BARRIER after[2]{};
	after[0].Transition = {buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, state};
	after[1] = sourceBarrier;
	list->ResourceBarrier(transition ? 2 : 1, after);
}

void DX12DispatchBuffer::WriteBack(ID3D12GraphicsCommandList *list) const
{
	if (rootBlit == DX12RootBlitMode::Uav && rootBlitter && buffer) {
		D3D12_RESOURCE_BARRIER beforeWb{};
		beforeWb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		beforeWb.UAV.pResource = buffer.Get();
		list->ResourceBarrier(1, &beforeWb);
		rootBlitter->BlitUav(list, buffer->GetGPUVirtualAddress(), rootBlitAddress, rootBlitBytes);
		D3D12_RESOURCE_BARRIER afterWb{};
		afterWb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		afterWb.UAV.pResource = copy.view.resource.Get();
		list->ResourceBarrier(1, &afterWb);
		return;
	}
	const auto &view = copy.view;
	D3D12_RESOURCE_BARRIER barriers[]{
		BufferTransition(buffer.Get(), state, D3D12_RESOURCE_STATE_COPY_SOURCE),
		BufferTransition(view.resource.Get(), copy.state, D3D12_RESOURCE_STATE_COPY_DEST)};
	list->ResourceBarrier(2, barriers);
	list->CopyBufferRegion(view.resource.Get(), view.resourceOffset, buffer.Get(), 0, view.byteWidth);
	barriers[0] = BufferTransition(buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
	std::swap(barriers[1].Transition.StateBefore, barriers[1].Transition.StateAfter);
	list->ResourceBarrier(2, barriers);
}

static bool EnsureArgumentScratch(ID3D12Device *device, ComPtr<ID3D12Resource> &scratch)
{
	if (!scratch)
		scratch = CreateBuffer(device, maxArgumentBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
	return scratch != nullptr;
}

static void CopyArgumentBytes(ID3D12GraphicsCommandList *list, ID3D12Resource *destination,
	UINT offset, const DX12ComputeBufferSource &source, UINT64 bytes)
{
	auto *buffer = source.view.resource.Get();
	auto barrier = BufferTransition(buffer, source.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
	const bool transition = !(source.state & D3D12_RESOURCE_STATE_COPY_SOURCE);
	if (transition)
		list->ResourceBarrier(1, &barrier);
	list->CopyBufferRegion(destination, offset, buffer, source.view.resourceOffset, bytes);
	if (transition) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	}
}

std::shared_ptr<const DX12IndexedDrawBounds> DX12IndexedDrawBounds::ForDevice(ID3D12Device *device)
{
	static std::mutex mutex;
	// Recordings own their PSO and root for replay. The lookup must not keep a
	// retired game device alive after its last recording has been released.
	static std::weak_ptr<const DX12IndexedDrawBounds> cached;
	std::lock_guard lock(mutex);
	if (auto active = cached.lock(); active && active->owner.Get() == device)
		return active;
	static ComPtr<ID3DBlob> bytecode;
	if (!bytecode) {
		constexpr char shader[] =
			"RWByteAddressBuffer args : register(u0);"
			"cbuffer Bounds : register(b0) { uint offset; uint capacity; uint maxCount; uint countOffset; };"
			"bool Fits(uint record) {"
			"  uint count = args.Load(record); uint start = args.Load(record + 8);"
			"  return start <= capacity && count <= capacity - start;"
			"}"
			"[numthreads(64, 1, 1)] void main(uint3 thread : SV_DispatchThreadID) {"
			"  if (!countOffset) {"
			"    if (!thread.x) args.Store(offset + 20, Fits(offset) ? 1u : 0u);"
			"  } else if (thread.x < min(maxCount, args.Load(countOffset))) {"
			"    uint record = offset + thread.x * 20;"
			"    if (!Fits(record)) args.Store(record, 0);"
			"  }"
			"}";
		if (FAILED(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &bytecode, nullptr)))
			return nullptr;
	}
	D3D12_ROOT_PARAMETER params[2]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[1].Constants = {0, 0, 4};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{2, params};
	ComPtr<ID3DBlob> encoded;
	auto created = std::make_shared<DX12IndexedDrawBounds>();
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr)) ||
		FAILED(device->CreateRootSignature(0, encoded->GetBufferPointer(), encoded->GetBufferSize(), IID_PPV_ARGS(&created->root))))
		return nullptr;
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = created->root.Get();
	desc.CS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
	if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&created->pipeline))))
		return nullptr;
	created->owner = device;
	cached = created;
	return created;
}

void DX12IndexedDrawBounds::Record(ID3D12GraphicsCommandList *list, ID3D12Resource *page, UINT offset, UINT capacity,
	UINT maxCount, UINT countOffset) const
{
	const UINT constants[]{offset, capacity, maxCount, countOffset};
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootSignature(root.Get());
	list->SetComputeRootUnorderedAccessView(0, page->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstants(1, static_cast<UINT>(std::size(constants)), constants, 0);
	list->Dispatch((maxCount + 63) / 64, 1, 1);
}

std::shared_ptr<const DX12DrawAutoBuilder> DX12DrawAutoBuilder::ForDevice(ID3D12Device *device)
{
	static std::mutex mutex;
	static std::weak_ptr<const DX12DrawAutoBuilder> cached;
	std::lock_guard lock(mutex);
	if (auto active = cached.lock(); active && active->owner.Get() == device)
		return active;
	static ComPtr<ID3DBlob> bytecode;
	if (!bytecode) {
		constexpr char shader[] =
			"ByteAddressBuffer counter : register(t0);"
			"RWByteAddressBuffer args : register(u0);"
			"cbuffer Params : register(b0) { uint counterOffset; uint argsOffset; uint stride; uint maxVertices; };"
			"[numthreads(1, 1, 1)] void main() {"
			"  uint lo = counter.Load(counterOffset);"
			"  uint hi = counter.Load(counterOffset + 4);"
			"  uint verts = (stride > 0) ? (hi > 0 ? maxVertices : min(lo / stride, maxVertices)) : 0;"
			"  args.Store(argsOffset + 0, verts);"
			"  args.Store(argsOffset + 4, 1u);"
			"  args.Store(argsOffset + 8, 0u);"
			"  args.Store(argsOffset + 12, 0u);"
			"}";
		if (FAILED(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &bytecode, nullptr)))
			return nullptr;
	}
	D3D12_ROOT_PARAMETER params[3]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	params[0].Descriptor = {0, 0};
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	params[1].Descriptor = {0, 0};
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[2].Constants = {0, 0, 4};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{3, params};
	ComPtr<ID3DBlob> encoded;
	auto created = std::make_shared<DX12DrawAutoBuilder>();
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr)) ||
		FAILED(device->CreateRootSignature(0, encoded->GetBufferPointer(), encoded->GetBufferSize(), IID_PPV_ARGS(&created->root))))
		return nullptr;
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = created->root.Get();
	desc.CS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
	if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&created->pipeline))))
		return nullptr;
	created->owner = device;
	cached = created;
	return created;
}

void DX12DrawAutoBuilder::Record(ID3D12GraphicsCommandList *list, ID3D12Resource *counter, UINT64 counterOffset,
	ID3D12Resource *argsPage, UINT argsOffset, UINT stride, UINT maxVertices) const
{
	const UINT64 baseVa = counter->GetGPUVirtualAddress() + (counterOffset & ~3ull);
	const UINT subOffset = static_cast<UINT>(counterOffset & 3ull);
	const UINT constants[]{subOffset, argsOffset, stride, maxVertices};
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootSignature(root.Get());
	list->SetComputeRootShaderResourceView(0, baseVa);
	list->SetComputeRootUnorderedAccessView(1, argsPage->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstants(2, static_cast<UINT>(std::size(constants)), constants, 0);
	list->Dispatch(1, 1, 1);
}

bool DX12GpuDrawArgumentPage::Capture(ID3D12GraphicsCommandList *list,
	DX12ComputeBufferSource source, UINT byteOffset, UINT bytes, DX12IndirectCommand::Draw &draw, bool reserveCount)
{
	constexpr UINT pageSize = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	const UINT extraBytes = reserveCount ? sizeof(UINT) : 0;
	auto &view = source.view;
	if (!view.resource || !bytes || bytes > pageSize - extraBytes ||
		!DX12IndirectCommand::Fits(view.byteWidth, byteOffset, bytes))
		return false;
	// The same page also stores 64-bit GPU draw predicates.
	const UINT alignedBytes = (bytes + extraBytes + 7u) & ~7u;
	const auto desc = view.resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || view.resourceOffset > desc.Width ||
		view.byteWidth > desc.Width - view.resourceOffset)
		return false;
	if (!page || alignedBytes > pageSize - used) {
		ComPtr<ID3D12Device> device;
		if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
			return false;
		// Recycled pages need no transition because capture and validation restore the argument state.
		auto next = draw.bounds ? ComPtr<ID3D12Resource>{} : DX12AcquireRecordedDrawArgumentPage(device.Get(), list);
		if (!next)
			next = CreateBuffer(device.Get(), pageSize, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
				draw.bounds ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
		if (!next)
			return false;
		page = std::move(next);
		used = 0;
	}
	view.resourceOffset += byteOffset;
	auto barrier = BufferTransition(page.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
	list->ResourceBarrier(1, &barrier);
	CopyArgumentBytes(list, page.Get(), used, source, bytes);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(1, &barrier);
	draw.arguments = page;
	draw.offset = used;
	used += alignedBytes;
	return true;
}

bool DX12GpuDrawArgumentPage::AllocateUav(ID3D12GraphicsCommandList *list, UINT bytes, DX12IndirectCommand::Draw &draw)
{
	constexpr UINT pageSize = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	if (!bytes || bytes > pageSize)
		return false;
	const UINT alignedBytes = (bytes + 7u) & ~7u;
	const bool pageHasUav = page && (page->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
	if (!pageHasUav || alignedBytes > pageSize - used) {
		ComPtr<ID3D12Device> device;
		if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
			return false;
		auto next = CreateBuffer(device.Get(), pageSize, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (!next)
			return false;
		page = std::move(next);
		used = 0;
	}
	draw.arguments = page;
	draw.offset = used;
	used += alignedBytes;
	return true;
}

bool DX12GpuDispatchArguments::Prepare(ID3D12Device *device, DX12ComputeBufferSource source, UINT byteOffset,
	ComPtr<ID3D12Resource> &recordingScratch)
{
	auto &view = source.view;
	ComPtr<ID3D12Device> owner;
	if (!view.resource || !DX12IndirectCommand::Fits(view.byteWidth, byteOffset, dispatchBytes) || FAILED(view.resource->GetDevice(IID_PPV_ARGS(&owner))) ||
		owner.Get() != device)
		return false;
	const auto desc = view.resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || view.resourceOffset > desc.Width ||
		view.byteWidth > desc.Width - view.resourceOffset)
		return false;
	view.resourceOffset += byteOffset;
	if (source.state == D3D12_RESOURCE_STATE_GENERIC_READ && view.resourceOffset % sizeof(UINT) == 0) {
		buffer = view.resource;
		offset = view.resourceOffset;
		return true;
	}
	if (!EnsureArgumentScratch(device, recordingScratch))
		return false;
	buffer = recordingScratch;
	copy = std::move(source);
	return true;
}

void DX12GpuDispatchArguments::Record(ID3D12GraphicsCommandList *list) const
{
	if (copy.view.resource) {
		CopyArgumentBytes(list, buffer.Get(), 0, copy, dispatchBytes);
		const auto barrier = BufferTransition(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		list->ResourceBarrier(1, &barrier);
	}
}

void DX12GpuDispatchArguments::Restore(ID3D12GraphicsCommandList *list) const
{
	if (copy.view.resource) {
		const auto barrier = BufferTransition(buffer.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
		list->ResourceBarrier(1, &barrier);
	}
}

bool DX12IndirectConstantDispatch::Add(UINT root, UINT count, DX12ComputeBufferSource source)
{
	if (!count || root >= maxInlineWords || count > maxInlineWords - constantBytes / sizeof(UINT) || !source.view.resource)
		return false;
	const UINT blockBytes = count * sizeof(UINT);
	auto &view = source.view;
	view.byteWidth = (std::min)(view.byteWidth, UINT64{blockBytes});
	const auto desc = view.resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !view.byteWidth ||
		view.resourceOffset > desc.Width || view.byteWidth > desc.Width - view.resourceOffset)
		return false;
	constantBytes += blockBytes;
	maxPadding = (std::max)(maxPadding, blockBytes - static_cast<UINT>(view.byteWidth));
	inputs.push_back({root, count, std::move(source)});
	return true;
}

bool DX12IndirectConstantDispatch::Prepare(ID3D12Device *device, ID3D12RootSignature *root,
	const std::array<UINT, 3> &groups, ComPtr<ID3D12Resource> &recordingScratch)
{
	UINT64 mask = 0;
	for (const auto &input : inputs)
		mask |= UINT64{1} << input.root;
	if (cachedRoot.Get() != root || cachedRootMask != mask || !cachedSignature) {
		std::vector<D3D12_INDIRECT_ARGUMENT_DESC> layout(inputs.size() + 1);
		for (size_t i = 0; i < inputs.size(); ++i) {
			layout[i].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
			layout[i].Constant = {inputs[i].root, 0, inputs[i].count};
		}
		layout.back().Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
		const D3D12_COMMAND_SIGNATURE_DESC desc{constantBytes + dispatchBytes, static_cast<UINT>(layout.size()), layout.data()};
		ComPtr<ID3D12CommandSignature> created;
		if (FAILED(device->CreateCommandSignature(&desc, root, IID_PPV_ARGS(&created))))
			return false;
		cachedSignature = std::move(created);
		cachedRoot = root;
		cachedRootMask = mask;
	}
	signature = cachedSignature;
	if (!EnsureArgumentScratch(device, recordingScratch))
		return false;
	arguments = recordingScratch;
	std::array<UINT, 3 + maxInlineWords> templateWords{groups[0], groups[1], groups[2]};
	D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	if (!argumentUploads.Allocate(device, templateWords.data(), dispatchBytes + maxPadding, &upload, &address, sizeof(UINT)))
		return false;
	uploadOffset = address - upload->GetGPUVirtualAddress();
	return true;
}

void DX12IndirectConstantDispatch::RecordArguments(ID3D12GraphicsCommandList *list) const
{
	UINT offset = 0;
	for (const auto &input : inputs) {
		const auto &view = input.source.view;
		CopyArgumentBytes(list, arguments.Get(), offset, input.source, view.byteWidth);
		const UINT blockBytes = input.count * sizeof(UINT);
		if (view.byteWidth < blockBytes)
			list->CopyBufferRegion(arguments.Get(), offset + view.byteWidth, upload.Get(), uploadOffset + dispatchBytes,
				blockBytes - view.byteWidth);
		offset += blockBytes;
	}
	list->CopyBufferRegion(arguments.Get(), constantBytes, upload.Get(), uploadOffset, dispatchBytes);
	const auto barrier = BufferTransition(arguments.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
	list->ResourceBarrier(1, &barrier);
}

void DX12IndirectConstantDispatch::RestoreScratch(ID3D12GraphicsCommandList *list) const
{
	const auto barrier = BufferTransition(arguments.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
	list->ResourceBarrier(1, &barrier);
}

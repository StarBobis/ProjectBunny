#include "DX12DispatchConstantBuffer.h"
#include <algorithm>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
std::map<std::pair<ID3D12Device *, std::wstring>, ComPtr<ID3D12Resource>> uploads;

ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device *device, UINT size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = type;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = desc.MipLevels = desc.DepthOrArraySize = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> buffer;
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer))))
		return {};
	return buffer;
}

bool ReadUploadBytes(ID3D12Resource *source, UINT64 offset, UINT bytes, void *destination)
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

constexpr UINT maxInlineWords = D3D12_MAX_ROOT_COST;
using InlineWords = std::array<UINT, maxInlineWords>;
std::map<std::pair<ID3D12Device *, std::wstring>, InlineWords> inlineUploads;

ComPtr<ID3D12Resource> CreatePaddedUpload(ID3D12Device *device, ID3D12Resource *source, UINT64 offset, UINT bytes)
{
	auto buffer = CreateBuffer(device, maxBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	const D3D12_RANGE noRead{0, 0};
	void *dst = nullptr;
	if (!buffer || FAILED(buffer->Map(0, &noRead, &dst)))
		return {};
	if (source && !ReadUploadBytes(source, offset, bytes, dst)) {
		buffer->Unmap(0, &noRead);
		return {};
	}
	std::memset(static_cast<unsigned char *>(dst) + bytes, 0, maxBytes - bytes);
	buffer->Unmap(0, nullptr);
	return buffer;
}

// Only immutable, whole named uploads enter this cache. The empty key holds the
// device's zero buffer. Command lists retain their own references across F10.
ComPtr<ID3D12Resource> PaddedUpload(ID3D12Device *device, const std::wstring &name, ID3D12Resource *source, UINT bytes)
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

void DX12ClearDispatchConstantBuffers()
{
	uploads.clear();
	inlineUploads.clear();
}

bool DX12ReadDispatchInlineConstants(ID3D12Device *device, const std::wstring &name,
	const DX12ComputeBufferSource &source, UINT *words, UINT count)
{
	const auto &view = source.view;
	if (!view.resource || !count || count > maxInlineWords || (!source.residentUpload && !view.immutableUpload))
		return false;
	if (!source.residentUpload) {
		const auto bytes = static_cast<UINT>((std::min)(view.byteWidth, UINT64{sizeof(UINT)} * count));
		return ReadUploadBytes(view.resource.Get(), view.resourceOffset, bytes, words);
	}
	const auto key = std::make_pair(device, name);
	auto it = inlineUploads.find(key);
	if (it == inlineUploads.end()) {
		InlineWords data{};
		const auto bytes = static_cast<UINT>((std::min)(view.byteWidth, UINT64{sizeof(data)}));
		if (!ReadUploadBytes(view.resource.Get(), view.resourceOffset, bytes, data.data()))
			return false;
		it = inlineUploads.emplace(key, data).first;
	}
	std::copy_n(it->second.data(), count, words);
	return true;
}

bool DX12DispatchConstantBuffer::Prepare(ID3D12Device *device, const std::wstring &name,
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
		if (!view.resource || source.residentUpload) {
			buffer = PaddedUpload(device, name, view.resource.Get(), bytes);
		} else if (staticData) {
			buffer = CreatePaddedUpload(device, view.resource.Get(), view.resourceOffset, bytes);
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

void DX12DispatchConstantBuffer::RecordCopy(ID3D12GraphicsCommandList *list) const
{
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

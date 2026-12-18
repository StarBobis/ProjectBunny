#pragma once

#include "DX12CustomCompute.h"
#include <vector>

struct DX12ComputeBufferSource {
	DX12ComputeBufferSnapshot view;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	bool residentUpload = false;
};

// The caller must establish that this upload range is immutable.
bool DX12ReadUploadBytes(ID3D12Resource *source, UINT64 offset, UINT bytes, void *destination);
bool DX12CanReadImmutableBufferBytes(const DX12ComputeBufferSnapshot &view);
bool DX12ReadImmutableBufferBytes(const DX12ComputeBufferSnapshot &view, UINT64 offset, UINT bytes, void *destination);

// Reads the declared root window, applying the same short-input zero padding as a CBV.
// Called under gDX12ComputeBindingMutex, with a zero-initialized output range.
bool DX12ReadDispatchInlineConstants(ID3D12Device *device, const std::wstring &name,
	const DX12ComputeBufferSource &source, UINT *words, UINT count);

// Copies root CBV / SRV / UAV bytes via compute shaders that read/write the
// game buffer in its already-bound shader state, avoiding COPY_SOURCE barriers
// when the default-heap resource's exact state was not observed on this list.
class DX12RootBufferBlit {
public:
	static std::shared_ptr<const DX12RootBufferBlit> ForDevice(ID3D12Device *device);
	void BlitCbv(ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS srcAddress,
		ID3D12Resource *dstBuffer, UINT srcBytes, UINT paddedBytes) const;
	void BlitSrv(ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS srcAddress,
		ID3D12Resource *dstBuffer, UINT bytes) const;
	void BlitUav(ID3D12GraphicsCommandList *list, D3D12_GPU_VIRTUAL_ADDRESS srcAddress,
		D3D12_GPU_VIRTUAL_ADDRESS dstAddress, UINT bytes) const;

	Microsoft::WRL::ComPtr<ID3D12RootSignature> cbvRoot, srvRoot, uavRoot;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> cbvPipeline, srvPipeline, uavPipeline;
private:
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
};

enum class DX12RootBlitMode : unsigned char { None, Cbv, Srv, Uav };

// A table CBV may need zero padding and a structured view may need a new byte origin.
// Each replay reads the current game bytes and copies writable windows back after dispatch.
class DX12DispatchBuffer {
public:
	bool PrepareViewCopy(ID3D12Device *device, DX12ComputeBufferSource source, bool writable);
	bool PrepareConstant(ID3D12Device *device, const std::wstring &name, const DX12ComputeBufferSource &source,
		bool fullWindow, bool staticData);
	bool PrepareRootCbvBlit(ID3D12Device *device, Microsoft::WRL::ComPtr<ID3D12Resource> sourceResource,
		D3D12_GPU_VIRTUAL_ADDRESS address, UINT srcBytes, UINT paddedBytes);
	bool PrepareRootViewBlit(ID3D12Device *device, Microsoft::WRL::ComPtr<ID3D12Resource> sourceResource,
		D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes, bool writable);
	void RecordCopy(ID3D12GraphicsCommandList *list) const;
	void WriteBack(ID3D12GraphicsCommandList *list) const;
	D3D12_RESOURCE_STATES StagingResetState() const
	{
		return rootBlit != DX12RootBlitMode::None ?
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST;
	}

	Microsoft::WRL::ComPtr<ID3D12Resource> buffer, zero;
	D3D12_CONSTANT_BUFFER_VIEW_DESC descriptor{};
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_GENERIC_READ;
	DX12ComputeBufferSource copy;
	DX12RootBlitMode rootBlit = DX12RootBlitMode::None;
	D3D12_GPU_VIRTUAL_ADDRESS rootBlitAddress = 0;
	UINT rootBlitBytes = 0;
	std::shared_ptr<const DX12RootBufferBlit> rootBlitter;
};

namespace DX12IndirectCommand { struct Draw; }

class DX12IndexedDrawBounds {
public:
	static std::shared_ptr<const DX12IndexedDrawBounds> ForDevice(ID3D12Device *device);
	void Record(ID3D12GraphicsCommandList *list, ID3D12Resource *page, UINT offset, UINT capacity,
		UINT maxCount, UINT countOffset) const;

	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
private:
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
};

class DX12DrawAutoBuilder {
public:
	static std::shared_ptr<const DX12DrawAutoBuilder> ForDevice(ID3D12Device *device);
	void Record(ID3D12GraphicsCommandList *list, ID3D12Resource *counter, UINT64 counterOffset,
		ID3D12Resource *argsPage, UINT argsOffset, UINT stride, UINT maxVertices) const;

	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
private:
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
};

// Each deferred graphics draw owns a distinct window until the recorded list retires.
class DX12GpuDrawArgumentPage {
public:
	bool Capture(ID3D12GraphicsCommandList *list, DX12ComputeBufferSource source,
		UINT byteOffset, UINT bytes, DX12IndirectCommand::Draw &draw, bool reserveCount = false);
	bool AllocateUav(ID3D12GraphicsCommandList *list, UINT bytes, DX12IndirectCommand::Draw &draw);
private:
	Microsoft::WRL::ComPtr<ID3D12Resource> page;
	UINT used = 0;
};

// Preserve GPU-written arguments before the shader can overwrite their source.
class DX12GpuDispatchArguments {
public:
	bool Prepare(ID3D12Device *device, DX12ComputeBufferSource source, UINT byteOffset,
		Microsoft::WRL::ComPtr<ID3D12Resource> &recordingScratch);
	void Record(ID3D12GraphicsCommandList *list) const;
	void Restore(ID3D12GraphicsCommandList *list) const;

	Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
	UINT64 offset = 0;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	DX12ComputeBufferSource copy;
};

// Packed GPU constant blocks followed by the three dispatch dimensions.
class DX12IndirectConstantDispatch {
public:
	bool Add(UINT root, UINT count, DX12ComputeBufferSource source);
	bool Prepare(ID3D12Device *device, ID3D12RootSignature *root, const std::array<UINT, 3> &groups,
		Microsoft::WRL::ComPtr<ID3D12Resource> &recordingScratch);
	void RecordArguments(ID3D12GraphicsCommandList *list) const;
	void RestoreScratch(ID3D12GraphicsCommandList *list) const;

	struct Input {
		UINT root, count;
		DX12ComputeBufferSource source;
	};
	std::vector<Input> inputs;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	Microsoft::WRL::ComPtr<ID3D12Resource> arguments, upload;

private:
	UINT constantBytes = 0, maxPadding = 0;
	UINT64 uploadOffset = 0;
};

// Called under gDX12ComputeBindingMutex when the configuration is replaced.
void DX12ClearDispatchConstantBuffers();

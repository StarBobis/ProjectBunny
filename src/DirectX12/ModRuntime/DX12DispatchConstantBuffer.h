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

// Reads the declared root window, applying the same short-input zero padding as a CBV.
// Called under gDX12ComputeBindingMutex, with a zero-initialized output range.
bool DX12ReadDispatchInlineConstants(ID3D12Device *device, const std::wstring &name,
	const DX12ComputeBufferSource &source, UINT *words, UINT count);

// A table CBV may need zero padding and a structured view may need a new byte origin.
// Each replay reads the current game bytes and copies writable windows back after dispatch.
class DX12DispatchBuffer {
public:
	bool PrepareViewCopy(ID3D12Device *device, DX12ComputeBufferSource source, bool writable);
	bool PrepareConstant(ID3D12Device *device, const std::wstring &name, const DX12ComputeBufferSource &source,
		bool fullWindow, bool staticData);
	void RecordCopy(ID3D12GraphicsCommandList *list) const;
	void WriteBack(ID3D12GraphicsCommandList *list) const;

	Microsoft::WRL::ComPtr<ID3D12Resource> buffer, zero;
	D3D12_CONSTANT_BUFFER_VIEW_DESC descriptor{};
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_GENERIC_READ;
	DX12ComputeBufferSource copy;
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

// Each deferred graphics draw owns a distinct window until the recorded list retires.
class DX12GpuDrawArgumentPage {
public:
	bool Capture(ID3D12GraphicsCommandList *list, DX12ComputeBufferSource source,
		UINT byteOffset, UINT bytes, DX12IndirectCommand::Draw &draw, bool reserveCount = false);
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

#pragma once

#include "DX12CustomCompute.h"
#include <vector>

struct DX12ComputeBufferSource {
	DX12ComputeBufferSnapshot view;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	bool residentUpload = false;
};

// Reads the declared root window, applying the same short-input zero padding as a CBV.
// Called under gDX12ComputeBindingMutex, with a zero-initialized output range.
bool DX12ReadDispatchInlineConstants(ID3D12Device *device, const std::wstring &name,
	const DX12ComputeBufferSource &source, UINT *words, UINT count);

// A root CBV has no bounds. A table CBV has a rounded descriptor size.
// Keep every visible byte inside the source range or explicitly zero-filled.
class DX12DispatchConstantBuffer {
public:
	bool Prepare(ID3D12Device *device, const std::wstring &name, const DX12ComputeBufferSource &source,
		bool fullWindow, bool staticData);
	void RecordCopy(ID3D12GraphicsCommandList *list) const;

	Microsoft::WRL::ComPtr<ID3D12Resource> buffer, zero;
	D3D12_CONSTANT_BUFFER_VIEW_DESC descriptor{};
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_GENERIC_READ;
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

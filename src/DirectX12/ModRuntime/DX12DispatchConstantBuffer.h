#pragma once

#include "DX12CustomCompute.h"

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

// Called under gDX12ComputeBindingMutex when the configuration is replaced.
void DX12ClearDispatchConstantBuffers();

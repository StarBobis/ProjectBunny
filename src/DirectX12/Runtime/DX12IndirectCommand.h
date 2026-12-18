#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <memory>

class DX12IndexedDrawBounds;
class DX12DrawAutoBuilder;

namespace DX12IndirectCommand {
struct DrawAutoPrepare {
	Microsoft::WRL::ComPtr<ID3D12Resource> counterResource;
	UINT64 counterOffset = 0;
	D3D12_RESOURCE_STATES counterState = D3D12_RESOURCE_STATE_STREAM_OUT;
	UINT stride = 0;
	UINT maxVertices = 0;
	std::shared_ptr<const DX12DrawAutoBuilder> builder;
};

struct Draw {
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	Microsoft::WRL::ComPtr<ID3D12Resource> arguments;
	UINT offset = 0;
	UINT maxCount = 1;
	UINT countOffset = 0;
	std::shared_ptr<const DX12IndexedDrawBounds> bounds;
	std::shared_ptr<const DrawAutoPrepare> drawAuto;
	bool ValidateIndexRange(ID3D12GraphicsCommandList *list, UINT capacity) const;
	bool PrepareDrawAuto(ID3D12GraphicsCommandList *list) const;
	void Execute(ID3D12GraphicsCommandList *list) const;
};

inline bool Fits(UINT64 width, UINT64 offset, UINT bytes)
{
	return offset % sizeof(UINT) == 0 && offset <= width && bytes <= width - offset;
}

inline Microsoft::WRL::ComPtr<ID3D12CommandSignature> CreateSignature(ID3D12Device *device,
	D3D12_INDIRECT_ARGUMENT_TYPE type, UINT stride)
{
	const D3D12_INDIRECT_ARGUMENT_DESC argument{type};
	const D3D12_COMMAND_SIGNATURE_DESC desc{stride, 1, &argument};
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	if (FAILED(device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&signature))))
		return {};
	return signature;
}
}

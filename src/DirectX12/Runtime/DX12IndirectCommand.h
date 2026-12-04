#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <memory>

class DX12IndexedDrawBounds;

namespace DX12IndirectCommand {
struct Draw {
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	Microsoft::WRL::ComPtr<ID3D12Resource> arguments;
	UINT offset = 0;
	UINT maxCount = 1;
	UINT countOffset = 0;
	std::shared_ptr<const DX12IndexedDrawBounds> bounds;
	bool ValidateIndexRange(ID3D12GraphicsCommandList *list, UINT capacity) const;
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

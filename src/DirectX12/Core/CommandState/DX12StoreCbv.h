#pragma once

#include "../Models/DX12BindingModels.h"
#include <array>
#include <atomic>
#include <wrl/client.h>

class DX12SimulateContext;

namespace DX12StoreCbv {
inline std::atomic_bool enabled{};
inline constexpr UINT64 Table = UINT64_MAX;

// Allocated only for a recording that observes CBV Store operands. A zero
// entry means the register was never observed in this config generation.
struct Recording {
	UINT64 generation;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	std::array<UINT64, MaxRootParameters> graphics{}, compute{};
};

UINT64 UploadIdentity(D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes);
Microsoft::WRL::ComPtr<ID3D12Resource> AcquireUpload(D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes, UINT64 identity, UINT64 &width);
Microsoft::WRL::ComPtr<ID3D12Resource> AcquireBuffer(D3D12_GPU_VIRTUAL_ADDRESS address, UINT bytes, UINT64 identity, UINT64 &width, bool &isUpload, D3D12_RESOURCE_STATES &state);
void MarkDefaultBufferGpuWritten(ID3D12Resource *resource);
void ObserveHeap(DX12SimulateContext &state, ID3D12DescriptorHeap *heap);
void Observe(DX12SimulateContext &state, bool graphics, UINT rootIndex, UINT64 identity);
}

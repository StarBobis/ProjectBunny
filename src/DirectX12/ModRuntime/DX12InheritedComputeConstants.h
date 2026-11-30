#pragma once

#include "Core/DX12ModState.h"

struct DX12InheritedConstantView {
	D3D12_CPU_DESCRIPTOR_HANDLE source{}, destination{};
	D3D12_CONSTANT_BUFFER_VIEW_DESC view{};
	D3D12_GPU_VIRTUAL_ADDRESS rootAddress = 0;
	bool volatileDescriptor = false;
};

struct DX12ConstantViewWrites {
	struct Buffer { D3D12_GPU_VIRTUAL_ADDRESS address; UINT64 bytes; };
	std::vector<Buffer> buffers;
	bool Overlaps(D3D12_GPU_VIRTUAL_ADDRESS address) const;
};

class DX12InheritedComputeConstants {
public:
	bool Resolve(ID3D12Device *device, const DX12SimulateContext &state, UINT slot, DX12InheritedConstantView &result);

private:
	DX12RootSignatureSummary root;
};

// These tables may be refreshed and replayed after a fence or a config reload.
// Allocate append-only slots under gDX12ComputeBindingMutex and retain the page on the allocator.
bool DX12AllocateInheritedComputeTable(ID3D12Device *device, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE &cpu,
	D3D12_GPU_DESCRIPTOR_HANDLE &gpu, UINT &stride, ID3D12DescriptorHeap *&heap);
void DX12ClearInheritedComputePage();
void DX12RecordLiveConstantViews(ID3D12CommandList *list, ID3D12Device *device,
	std::vector<DX12InheritedConstantView> views, DX12ConstantViewWrites writes);

#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <vector>

// The exact replacement bytecode bound in this recording survives configuration reloads.
struct DX12BinaryPipeline {
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	std::vector<unsigned char> vertex;
	std::vector<unsigned char> pixel;
	UINT64 generation = 0;

	void ApplyGraphicsShaders(D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc) const
	{
		if (!vertex.empty())
			desc.VS = {vertex.data(), vertex.size()};
		if (!pixel.empty())
			desc.PS = {pixel.data(), pixel.size()};
	}
};

class DX12SimulateContext;
class DX12RecordedPipelines;
void DX12RetainRecordedPipeline(ID3D12GraphicsCommandList *list, DX12SimulateContext *state,
	ID3D12PipelineState *pipeline);
void DX12ReleaseAllocatorPipelines(ID3D12CommandAllocator *allocator);

#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <vector>

struct DX12GraphicsShaderField {
	const wchar_t *name;
	D3D12_SHADER_BYTECODE D3D12_GRAPHICS_PIPELINE_STATE_DESC::*bytecode;
};

inline constexpr std::array DX12GraphicsShaderFields{
	DX12GraphicsShaderField{L"vs", &D3D12_GRAPHICS_PIPELINE_STATE_DESC::VS},
	DX12GraphicsShaderField{L"hs", &D3D12_GRAPHICS_PIPELINE_STATE_DESC::HS},
	DX12GraphicsShaderField{L"ds", &D3D12_GRAPHICS_PIPELINE_STATE_DESC::DS},
	DX12GraphicsShaderField{L"gs", &D3D12_GRAPHICS_PIPELINE_STATE_DESC::GS},
	DX12GraphicsShaderField{L"ps", &D3D12_GRAPHICS_PIPELINE_STATE_DESC::PS}
};

// The exact replacement bytecode bound in this recording survives configuration reloads.
struct DX12BinaryPipeline {
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	std::array<std::vector<unsigned char>, DX12GraphicsShaderFields.size()> graphics;
	UINT64 generation = 0;

	void ApplyGraphicsShaders(D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc) const
	{
		for (size_t i = 0; i < graphics.size(); ++i) {
			const auto &bytes = graphics[i];
			if (!bytes.empty())
				desc.*DX12GraphicsShaderFields[i].bytecode = {bytes.data(), bytes.size()};
		}
	}
};

class DX12SimulateContext;
class DX12RecordedPipelines;
void DX12RetainRecordedPipelineObject(ID3D12GraphicsCommandList *list, DX12SimulateContext *state,
	IUnknown *pipeline);
void DX12ReleaseAllocatorPipelines(ID3D12CommandAllocator *allocator);

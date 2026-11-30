#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <vector>
#include <memory>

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

struct DX12FixedShader {
	UINT64 hash;
	// An accepted file identical to the game stage needs reload history but no bytecode copy.
	std::vector<unsigned char> bytes;
	bool fromRegex = false;
};

using DX12FixedShaderStages = std::array<std::shared_ptr<const DX12FixedShader>, DX12GraphicsShaderFields.size() + 1>;

// The exact replacement bytecode bound in this recording survives configuration reloads.
struct DX12BinaryPipeline {
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	DX12FixedShaderStages shaders;
	UINT64 generation = 0;

	void ApplyGraphicsShaders(D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc) const
	{
		for (size_t i = 0; i < DX12GraphicsShaderFields.size(); ++i) {
			if (const auto &shader = shaders[i]; shader && !shader->bytes.empty())
				desc.*DX12GraphicsShaderFields[i].bytecode = {shader->bytes.data(), shader->bytes.size()};
		}
	}
};

class DX12SimulateContext;
class DX12RecordedPipelines;
void DX12RetainRecordedPipelineObject(ID3D12GraphicsCommandList *list, DX12SimulateContext *state,
	IUnknown *pipeline);
void DX12ReleaseAllocatorPipelines(ID3D12CommandAllocator *allocator);

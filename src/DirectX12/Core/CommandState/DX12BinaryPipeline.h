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

enum class DX12ShaderFixSource : unsigned char { File, DxbcRegex, DxilRegex };

struct DX12FixedShader {
	UINT64 hash;
	// An accepted file identical to the game stage needs reload history but no bytecode copy.
	std::vector<unsigned char> bytes;
	DX12ShaderFixSource source = DX12ShaderFixSource::File;
	bool FromRegex() const { return source != DX12ShaderFixSource::File; }
};

// Low bits suppress regex commands for explicit files. The next six select
// matches against successfully replaced SM6 text for the actual driver PSO.
constexpr unsigned DX12BoundDxilRegexBit(size_t stage)
{
	return 1u << (DX12GraphicsShaderFields.size() + 1 + stage);
}

using DX12FixedShaderStages = std::array<std::shared_ptr<const DX12FixedShader>, DX12GraphicsShaderFields.size() + 1>;

// The exact replacement bytecode bound in this recording survives configuration reloads.
struct DX12BinaryPipeline {
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> augmentedRootSignature;
	UINT iniParamsRootParam = UINT_MAX;
	int iniParamsTableSlot = -1;
	bool iniParamsIsBuffer = false;
	bool iniParamsIsRootCbv = false;
	DX12FixedShaderStages shaders;
	UINT64 generation = 0;

	void ApplyGraphicsShaders(D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, uint8_t skipStageMask = 0) const
	{
		for (size_t i = 0; i < DX12GraphicsShaderFields.size(); ++i) {
			if (skipStageMask & (1u << i))
				continue;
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

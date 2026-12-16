#pragma once

// DX12CustomShaderPipeline.h - maps a DX12CustomShaderElementSpec onto the
// D3D12 root signature / pipeline state pieces a custom draw needs
// (phase 2.3, device-free half).
//
// Design:
//  * One shared root signature for every custom element: root parameter 0 is
//    a descriptor table of 128 SRVs (t0..t127, register space 0, all-stage
//    visibility) plus one static sampler at s0. Mod shaders address their
//    textures by absolute register (ps-t100 -> t100) and read the ini params
//    texture at the configured register, so a plain register
//    table reproduces DX11 binding exactly - no remapping needed.
//  * Pipeline state is assembled per element from its spec: shader blobs
//    (DX12CustomShaderCompile), blend slots, rasterizer overrides, topology
//    type and the draw target RTV format. Missing state keys use documented
//    defaults because a D3D12 PSO cannot merge the game's OM/RS state at
//    record time the way DX11 did (see the plan document).
//
// Serialization/building here is device-free; device-side creation + caching
// happens in the draw executor.

#include <Windows.h>
#include <d3d12.h>
#include <d3dcommon.h>

#include "DX12CustomShaderElement.h"

namespace Bunny {

// A legacy descriptor alone cannot identify overrides of extended stream fields.
struct DX12ExtendedPipelineOverrides {
	bool depthBias = false;
	bool multisampleEnable = false;
	bool stencilReadMask = false;
	bool stencilWriteMask = false;
	bool resetDepthBounds = false;
};

class DX12CustomShaderPipelineAssembler
{
public:
	// Register range of the shared root descriptor table (t0..t127).
	static constexpr UINT kTableBaseRegister = 0;
	static constexpr UINT kTableRegisterCount = migoto::ShaderResourceSlotCount;
	// Static sampler register (s0): mod shaders that Sample() rely on the
	// default linear clamp sampler the wrapper provided on DX11.
	static constexpr UINT kStaticSamplerRegister = 0;

	static HRESULT SerializeRootSignature(ID3DBlob **signature, ID3DBlob **errorBlob)
	{
		if (!signature)
			return E_INVALIDARG;
		*signature = nullptr;
		if (errorBlob)
			*errorBlob = nullptr;

		// Resolved lazily: the runtime never imports d3d12.dll (the loader
		// resolves its exports dynamically), so exported helpers are fetched
		// the same way here.
		static HMODULE sD3D12Module = LoadLibraryW(L"d3d12.dll");
		using SerializeRootSignatureFn = HRESULT(WINAPI *)(
			const D3D12_ROOT_SIGNATURE_DESC *,
			D3D_ROOT_SIGNATURE_VERSION,
			ID3DBlob **,
			ID3DBlob **);
		static SerializeRootSignatureFn sSerialize =
			sD3D12Module ?
				reinterpret_cast<SerializeRootSignatureFn>(
					GetProcAddress(sD3D12Module, "D3D12SerializeRootSignature")) :
				nullptr;
		if (!sSerialize)
			return E_NOINTERFACE;

		D3D12_DESCRIPTOR_RANGE range = {};
		range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		range.NumDescriptors = kTableRegisterCount;
		range.BaseShaderRegister = kTableBaseRegister;
		range.RegisterSpace = 0;
		range.OffsetInDescriptorsFromTableStart = 0;

		D3D12_ROOT_PARAMETER parameters[2] = {};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[0].DescriptorTable.NumDescriptorRanges = 1;
		parameters[0].DescriptorTable.pDescriptorRanges = &range;
		parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[1].Constants.ShaderRegister = 0;
		parameters[1].Constants.RegisterSpace = 0;
		parameters[1].Constants.Num32BitValues = 4;
		parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_STATIC_SAMPLER_DESC sampler = {};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.MipLODBias = 0.0f;
		sampler.MaxAnisotropy = 16;
		sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
		sampler.MinLOD = 0.0f;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = kStaticSamplerRegister;
		sampler.RegisterSpace = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_ROOT_SIGNATURE_DESC desc = {};
		desc.NumParameters = 1;
		desc.pParameters = parameters;
		desc.NumStaticSamplers = 1;
		desc.pStaticSamplers = &sampler;
		desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

		return sSerialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, signature, errorBlob);
	}

	static HRESULT SerializeRootSignatureWithConstants(ID3DBlob **signature, ID3DBlob **errorBlob)
	{
		if (!signature)
			return E_INVALIDARG;
		*signature = nullptr;
		if (errorBlob)
			*errorBlob = nullptr;

		// Resolved lazily: the runtime never imports d3d12.dll (the loader
		// resolves its exports dynamically), so exported helpers are fetched
		// the same way here.
		static HMODULE sD3D12Module = LoadLibraryW(L"d3d12.dll");
		using SerializeRootSignatureFn = HRESULT(WINAPI *)(
			const D3D12_ROOT_SIGNATURE_DESC *,
			D3D_ROOT_SIGNATURE_VERSION,
			ID3DBlob **,
			ID3DBlob **);
		static SerializeRootSignatureFn sSerialize =
			sD3D12Module ?
				reinterpret_cast<SerializeRootSignatureFn>(
					GetProcAddress(sD3D12Module, "D3D12SerializeRootSignature")) :
				nullptr;
		if (!sSerialize)
			return E_NOINTERFACE;

		D3D12_DESCRIPTOR_RANGE range = {};
		range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		range.NumDescriptors = kTableRegisterCount;
		range.BaseShaderRegister = kTableBaseRegister;
		range.RegisterSpace = 0;
		range.OffsetInDescriptorsFromTableStart = 0;

		D3D12_ROOT_PARAMETER parameters[2] = {};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[0].DescriptorTable.NumDescriptorRanges = 1;
		parameters[0].DescriptorTable.pDescriptorRanges = &range;
		parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[1].Constants.ShaderRegister = 0;
		parameters[1].Constants.RegisterSpace = 0;
		parameters[1].Constants.Num32BitValues = 4;
		parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_STATIC_SAMPLER_DESC sampler = {};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.MipLODBias = 0.0f;
		sampler.MaxAnisotropy = 16;
		sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
		sampler.MinLOD = 0.0f;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = kStaticSamplerRegister;
		sampler.RegisterSpace = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_ROOT_SIGNATURE_DESC desc = {};
		desc.NumParameters = 2;
		desc.pParameters = parameters;
		desc.NumStaticSamplers = 1;
		desc.pStaticSamplers = &sampler;
		desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

		return sSerialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, signature, errorBlob);
	}

	static D3D12_SHADER_BYTECODE ShaderByteCode(ID3DBlob *blob)
	{
		D3D12_SHADER_BYTECODE bytecode = {};
		if (blob) {
			bytecode.pShaderBytecode = blob->GetBufferPointer();
			bytecode.BytecodeLength = blob->GetBufferSize();
		}
		return bytecode;
	}

	// IASetPrimitiveTopology value (D3D12 shares the D3D11 numeric layout).
	static D3D12_PRIMITIVE_TOPOLOGY TopologyForBind(
		DX12CustomShaderTopology topology, unsigned patchControlPoints)
	{
		switch (topology) {
		case DX12CustomShaderTopology::PointList: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
		case DX12CustomShaderTopology::LineList: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
		case DX12CustomShaderTopology::LineStrip: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
		case DX12CustomShaderTopology::TriangleList: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		case DX12CustomShaderTopology::TriangleStrip: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
		case DX12CustomShaderTopology::LineListAdj: return D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
		case DX12CustomShaderTopology::LineStripAdj: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ;
		case DX12CustomShaderTopology::TriangleListAdj: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ;
		case DX12CustomShaderTopology::TriangleStripAdj: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
		case DX12CustomShaderTopology::PatchList: {
			// D3D patch lists span 1..32 control points; an out-of-range
			// count would wrap into an unrelated topology enum value.
			const unsigned points = patchControlPoints >= 1 && patchControlPoints <= 32 ?
				patchControlPoints : 1;
			return static_cast<D3D12_PRIMITIVE_TOPOLOGY>(
				D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + points - 1);
		}
		}
		return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	}

	// PSO primitive topology type.
	static D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyTypeForPso(
		DX12CustomShaderTopology topology)
	{
		switch (topology) {
		case DX12CustomShaderTopology::PointList: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
		case DX12CustomShaderTopology::LineList:
		case DX12CustomShaderTopology::LineStrip:
		case DX12CustomShaderTopology::LineListAdj:
		case DX12CustomShaderTopology::LineStripAdj: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
		case DX12CustomShaderTopology::PatchList: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
		default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		}
	}

	static D3D12_BLEND_OP MapBlendOp(DX12CustomShaderBlendOp op)
	{
		switch (op) {
		case DX12CustomShaderBlendOp::Subtract: return D3D12_BLEND_OP_SUBTRACT;
		case DX12CustomShaderBlendOp::RevSubtract: return D3D12_BLEND_OP_REV_SUBTRACT;
		case DX12CustomShaderBlendOp::Min: return D3D12_BLEND_OP_MIN;
		case DX12CustomShaderBlendOp::Max: return D3D12_BLEND_OP_MAX;
		case DX12CustomShaderBlendOp::Add: break;
		}
		return D3D12_BLEND_OP_ADD;
	}

	static D3D12_BLEND MapBlendFactor(DX12CustomShaderBlendFactor factor)
	{
		switch (factor) {
		case DX12CustomShaderBlendFactor::Zero: return D3D12_BLEND_ZERO;
		case DX12CustomShaderBlendFactor::One: return D3D12_BLEND_ONE;
		case DX12CustomShaderBlendFactor::SrcColor: return D3D12_BLEND_SRC_COLOR;
		case DX12CustomShaderBlendFactor::InvSrcColor: return D3D12_BLEND_INV_SRC_COLOR;
		case DX12CustomShaderBlendFactor::SrcAlpha: return D3D12_BLEND_SRC_ALPHA;
		case DX12CustomShaderBlendFactor::InvSrcAlpha: return D3D12_BLEND_INV_SRC_ALPHA;
		case DX12CustomShaderBlendFactor::DestAlpha: return D3D12_BLEND_DEST_ALPHA;
		case DX12CustomShaderBlendFactor::InvDestAlpha: return D3D12_BLEND_INV_DEST_ALPHA;
		case DX12CustomShaderBlendFactor::DestColor: return D3D12_BLEND_DEST_COLOR;
		case DX12CustomShaderBlendFactor::InvDestColor: return D3D12_BLEND_INV_DEST_COLOR;
		case DX12CustomShaderBlendFactor::SrcAlphaSat: return D3D12_BLEND_SRC_ALPHA_SAT;
		case DX12CustomShaderBlendFactor::BlendFactor: return D3D12_BLEND_BLEND_FACTOR;
		case DX12CustomShaderBlendFactor::InvBlendFactor: return D3D12_BLEND_INV_BLEND_FACTOR;
		case DX12CustomShaderBlendFactor::Src1Color: return D3D12_BLEND_SRC1_COLOR;
		case DX12CustomShaderBlendFactor::InvSrc1Color: return D3D12_BLEND_INV_SRC1_COLOR;
		case DX12CustomShaderBlendFactor::Src1Alpha: return D3D12_BLEND_SRC1_ALPHA;
		case DX12CustomShaderBlendFactor::InvSrc1Alpha: return D3D12_BLEND_INV_SRC1_ALPHA;
		}
		return D3D12_BLEND_ONE;
	}

	static D3D12_DEPTH_STENCIL_DESC DefaultCallerDepth(DXGI_FORMAT format)
	{
		D3D12_DEPTH_STENCIL_DESC depth{};
		depth.DepthEnable = format != DXGI_FORMAT_UNKNOWN;
		depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
		depth.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
		depth.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
		depth.FrontFace = depth.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
			D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
		return depth;
	}

	static bool MergeCallerDrawState(const DX12CustomShaderElementSpec &spec, D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc,
		DX12ExtendedPipelineOverrides *overrides = nullptr)
	{
		if ((!spec.callerGraphics && !spec.gameDrawBody) || spec.hasStage[5] ||
			(spec.callerGraphics && spec.hasStage[0]) || spec.hasStage[1] || spec.hasStage[2] || spec.hasStage[3])
			return false;
		// Rebinding a PSO resets any RSSetDepthBias values on the list. A stored
		// descriptor cannot supply the live values needed for inheritance or restore.
		if ((desc.Flags & D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS) &&
			(spec.depthBias || spec.depthBiasClamp || spec.slopeScaledDepthBias))
			return false;
		if (spec.hasFill)
			desc.RasterizerState.FillMode = spec.fill == DX12CustomShaderFill::Solid ?
				D3D12_FILL_MODE_SOLID : D3D12_FILL_MODE_WIREFRAME;
		if (spec.hasCull) {
			switch (spec.cull) {
			case DX12CustomShaderCull::None: desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; break;
			case DX12CustomShaderCull::Front: desc.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT; break;
			case DX12CustomShaderCull::Back: desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK; break;
			}
		}
		if (spec.hasFrontDirection)
			desc.RasterizerState.FrontCounterClockwise = !spec.frontClockwise;
		if (spec.depthClipEnable.has_value())
			desc.RasterizerState.DepthClipEnable = *spec.depthClipEnable;
		if (spec.multisampleEnable.has_value())
			desc.RasterizerState.MultisampleEnable = *spec.multisampleEnable;
		if (spec.antialiasedLineEnable.has_value())
			desc.RasterizerState.AntialiasedLineEnable = *spec.antialiasedLineEnable;
		if (spec.depthBias)
			desc.RasterizerState.DepthBias = *spec.depthBias;
		if (spec.depthBiasClamp)
			desc.RasterizerState.DepthBiasClamp = *spec.depthBiasClamp;
		if (spec.slopeScaledDepthBias)
			desc.RasterizerState.SlopeScaledDepthBias = *spec.slopeScaledDepthBias;
		if (spec.depthEnable.has_value())
			desc.DepthStencilState.DepthEnable = *spec.depthEnable;
		if (spec.stencilEnable.has_value())
			desc.DepthStencilState.StencilEnable = *spec.stencilEnable;
		if (spec.stencilReadMask)
			desc.DepthStencilState.StencilReadMask = *spec.stencilReadMask;
		if (spec.stencilWriteMask)
			desc.DepthStencilState.StencilWriteMask = *spec.stencilWriteMask;
		if (spec.stencilFront)
			desc.DepthStencilState.FrontFace = StencilFace(*spec.stencilFront);
		if (spec.stencilBack)
			desc.DepthStencilState.BackFace = StencilFace(*spec.stencilBack);
		if (spec.depthWriteAll.has_value())
			desc.DepthStencilState.DepthWriteMask = *spec.depthWriteAll ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
		if (spec.depthComparisonIndex)
			desc.DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(
				D3D12_COMPARISON_FUNC_NEVER + *spec.depthComparisonIndex);
		// With stencil enabled, DX11 rejects a zero comparison and binds the
		// null depth/stencil state. Other PSO state and the draw still apply.
		const bool resetDepth = spec.invalidStencilFace && desc.DepthStencilState.StencilEnable;
		if (resetDepth)
			desc.DepthStencilState = DefaultCallerDepth(desc.DSVFormat);
		else if (spec.depthEnable.value_or(false) || spec.stencilEnable.value_or(false))
			CompleteEnabledTests(desc.DepthStencilState);
		if (overrides) {
			overrides->depthBias |= spec.depthBias.has_value();
			overrides->multisampleEnable |= spec.multisampleEnable.has_value();
			overrides->stencilReadMask |= resetDepth || spec.stencilReadMask.has_value();
			overrides->stencilWriteMask |= resetDepth || spec.stencilWriteMask.has_value();
			overrides->resetDepthBounds |= resetDepth;
		}
		if (spec.alphaToCoverage.has_value())
			desc.BlendState.AlphaToCoverageEnable = *spec.alphaToCoverage;
		if (spec.sampleMask)
			desc.SampleMask = *spec.sampleMask;
		const auto isBlendableFormat = [](DXGI_FORMAT fmt) {
			switch (fmt) {
			case DXGI_FORMAT_UNKNOWN:
			case DXGI_FORMAT_R32G32B32A32_UINT:
			case DXGI_FORMAT_R32G32B32A32_SINT:
			case DXGI_FORMAT_R32G32B32_UINT:
			case DXGI_FORMAT_R32G32B32_SINT:
			case DXGI_FORMAT_R16G16B16A16_UINT:
			case DXGI_FORMAT_R16G16B16A16_SINT:
			case DXGI_FORMAT_R32G32_UINT:
			case DXGI_FORMAT_R32G32_SINT:
			case DXGI_FORMAT_R10G10B10A2_UINT:
			case DXGI_FORMAT_R8G8B8A8_UINT:
			case DXGI_FORMAT_R8G8B8A8_SINT:
			case DXGI_FORMAT_R16G16_UINT:
			case DXGI_FORMAT_R16G16_SINT:
			case DXGI_FORMAT_R32_UINT:
			case DXGI_FORMAT_R32_SINT:
			case DXGI_FORMAT_R8G8_UINT:
			case DXGI_FORMAT_R8G8_SINT:
			case DXGI_FORMAT_R16_UINT:
			case DXGI_FORMAT_R16_SINT:
			case DXGI_FORMAT_R8_UINT:
			case DXGI_FORMAT_R8_SINT:
				return false;
			default:
				return true;
			}
		};
		const auto applyBlendSlot = [&](D3D12_RENDER_TARGET_BLEND_DESC &target, const DX12CustomShaderBlendSlot &slot,
			bool disabled, bool hasAlpha, DXGI_FORMAT rtvFormat) {
			const bool wantEnable = slot.enabled && !disabled;
			if (wantEnable && !isBlendableFormat(rtvFormat)) {
				target.BlendEnable = FALSE;
				return;
			}
			target.BlendEnable = wantEnable;
			if (target.BlendEnable) {
				target.LogicOpEnable = FALSE;
				target.SrcBlend = MapBlendFactor(slot.src);
				target.DestBlend = MapBlendFactor(slot.dst);
				target.BlendOp = MapBlendOp(slot.op);
				if (hasAlpha || target.BlendOpAlpha == 0) {
					target.SrcBlendAlpha = MapBlendFactor(slot.alphaSrc);
					target.DestBlendAlpha = MapBlendFactor(slot.alphaDst);
					target.BlendOpAlpha = MapBlendOp(slot.alphaOp);
				}
			}
		};
		if (spec.hasBlend && !spec.blendSlots.empty()) {
			const auto &slot = spec.blendSlots.front();
			const bool wantEnable = slot.enabled && !spec.blendDisabled;
			if (wantEnable && !desc.BlendState.IndependentBlendEnable && desc.NumRenderTargets > 1) {
				for (UINT i = 1; i < desc.NumRenderTargets && i < 8; ++i) {
					if (!isBlendableFormat(desc.RTVFormats[i])) {
						for (UINT j = 1; j < 8; ++j)
							desc.BlendState.RenderTarget[j] = desc.BlendState.RenderTarget[0];
						desc.BlendState.IndependentBlendEnable = TRUE;
						break;
					}
				}
			}
			const UINT count = desc.BlendState.IndependentBlendEnable ? (std::min<UINT>)(desc.NumRenderTargets, 8u) : 1u;
			for (UINT i = 0; i < count; ++i) {
				const DXGI_FORMAT fmt = i < desc.NumRenderTargets ? desc.RTVFormats[i] : DXGI_FORMAT_R8G8B8A8_UNORM;
				applyBlendSlot(desc.BlendState.RenderTarget[i], slot, spec.blendDisabled, spec.hasAlphaBlend, fmt);
			}
		}
		if (spec.hasRtBlendOverride) {
			if (!desc.BlendState.IndependentBlendEnable) {
				for (UINT j = 1; j < 8; ++j)
					desc.BlendState.RenderTarget[j] = desc.BlendState.RenderTarget[0];
				desc.BlendState.IndependentBlendEnable = TRUE;
			}
			for (UINT i = 0; i < 8; ++i) {
				const auto &ov = spec.rtBlendOverrides[i];
				if (!ov.hasBlend)
					continue;
				const DXGI_FORMAT fmt = i < desc.NumRenderTargets ? desc.RTVFormats[i] : DXGI_FORMAT_R8G8B8A8_UNORM;
				applyBlendSlot(desc.BlendState.RenderTarget[i], ov.slot, ov.blendDisabled, ov.hasAlphaBlend, fmt);
			}
		}
		if (spec.rtWriteMaskOverrideMask) {
			if (!desc.BlendState.IndependentBlendEnable) {
				for (UINT j = 1; j < 8; ++j)
					desc.BlendState.RenderTarget[j] = desc.BlendState.RenderTarget[0];
				desc.BlendState.IndependentBlendEnable = TRUE;
			}
			for (UINT i = 0; i < 8; ++i) {
				if (spec.rtWriteMaskOverrideMask & (1u << i))
					desc.BlendState.RenderTarget[i].RenderTargetWriteMask = spec.rtWriteMasks[i];
			}
		}
		for (const auto &line : spec.stateLines) {
			const auto &key = line.first;
			if (key == L"topology") {
				// An independent VS/PS body has neither hull nor domain shaders.
				if (!spec.gameDrawBody || !spec.hasTopology || spec.topology == DX12CustomShaderTopology::PatchList)
					return false;
				desc.PrimitiveTopologyType = TopologyTypeForPso(spec.topology);
			} else if (key != L"scope" && key != L"fill" && key != L"cull" && key != L"front" &&
				key != L"depth_enable" && key != L"stencil_enable" && key != L"depth_write_mask" && key != L"depth_func" &&
				key != L"stencil_read_mask" && key != L"stencil_write_mask" &&
				key != L"stencil_front" && key != L"stencil_back" && key != L"stencil_ref" &&
				key != L"blend" && key != L"alpha" && key != L"alpha_to_coverage" && key != L"sample_mask" && key != L"depth_clip_enable" &&
				key != L"depth_bias" && key != L"depth_bias_clamp" && key != L"slope_scaled_depth_bias" &&
				key != L"multisample_enable" && key != L"antialiased_line_enable" &&
				!key.starts_with(L"blend_factor[") && !key.starts_with(L"blend[") && !key.starts_with(L"alpha[") &&
				!key.starts_with(L"write_mask[") && !key.starts_with(L"root_const[")) {
				return false;
			}
		}
		return true;
	}

	static void FillBlendDesc(
		const DX12CustomShaderElementSpec &spec, D3D12_BLEND_DESC *blend)
	{
		if (!blend)
			return;
		*blend = D3D12_BLEND_DESC();
		blend->AlphaToCoverageEnable = spec.alphaToCoverage.value_or(false);
		for (UINT i = 0; i < 8; ++i) {
			blend->RenderTarget[i].RenderTargetWriteMask =
				D3D12_COLOR_WRITE_ENABLE_ALL;
		}
		blend->IndependentBlendEnable = FALSE;

		const DX12CustomShaderBlendSlot *slot = nullptr;
		if (spec.hasRtBlendOverride && spec.rtBlendOverrides[0].hasBlend && !spec.rtBlendOverrides[0].blendDisabled)
			slot = &spec.rtBlendOverrides[0].slot;
		else if (!spec.blendDisabled && !spec.blendSlots.empty())
			slot = &spec.blendSlots[0];
		if (!slot || !slot->enabled)
			return; // blending disabled

		for (UINT i = 0; i < 8; ++i) {
			D3D12_RENDER_TARGET_BLEND_DESC &rt = blend->RenderTarget[i];
			rt.BlendEnable = TRUE;
			rt.LogicOpEnable = FALSE;
			rt.SrcBlend = MapBlendFactor(slot->src);
			rt.DestBlend = MapBlendFactor(slot->dst);
			rt.BlendOp = MapBlendOp(slot->op);
			rt.SrcBlendAlpha = MapBlendFactor(slot->alphaSrc);
			rt.DestBlendAlpha = MapBlendFactor(slot->alphaDst);
			rt.BlendOpAlpha = MapBlendOp(slot->alphaOp);
			rt.RenderTargetWriteMask = slot->writeMask;
		}
	}

	static void FillRasterizerDesc(
		const DX12CustomShaderElementSpec &spec, D3D12_RASTERIZER_DESC *rasterizer)
	{
		if (!rasterizer)
			return;
		*rasterizer = D3D12_RASTERIZER_DESC();
		rasterizer->FillMode = spec.hasFill && spec.fill == DX12CustomShaderFill::Wireframe ?
			D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
		switch (spec.cull) {
		case DX12CustomShaderCull::None: rasterizer->CullMode = D3D12_CULL_MODE_NONE; break;
		case DX12CustomShaderCull::Front: rasterizer->CullMode = D3D12_CULL_MODE_FRONT; break;
		case DX12CustomShaderCull::Back: default: rasterizer->CullMode = D3D12_CULL_MODE_BACK; break;
		}
		rasterizer->FrontCounterClockwise =
			spec.hasFrontDirection && !spec.frontClockwise ? TRUE : FALSE;
		rasterizer->DepthBias = spec.depthBias.value_or(0);
		rasterizer->DepthBiasClamp = spec.depthBiasClamp.value_or(0.0f);
		rasterizer->SlopeScaledDepthBias = spec.slopeScaledDepthBias.value_or(0.0f);
		rasterizer->DepthClipEnable = spec.depthClipEnable.value_or(true);
		rasterizer->MultisampleEnable = spec.multisampleEnable.value_or(false);
		rasterizer->AntialiasedLineEnable = spec.antialiasedLineEnable.value_or(false);
		rasterizer->ForcedSampleCount = 0;
		rasterizer->ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
	}

	static void FillDepthStencilDesc(D3D12_DEPTH_STENCIL_DESC *depth)
	{
		if (!depth)
			return;
		// Custom element draws target the back buffer without a depth
		// buffer; DX11 left depth handling to the game's merged state, and
		// the documented DX12 default for bb draws is off/off.
		*depth = D3D12_DEPTH_STENCIL_DESC();
		depth->DepthEnable = FALSE;
		depth->StencilEnable = FALSE;
	}

	// Fills a complete graphics pipeline description for the element; the
	// caller supplies the shader blobs (both may be null when the element
	// only overrides one stage - DX11 swapped stages independently and kept
	// the rest of the pipeline, which a fresh PSO cannot do; elements that
	// only override one stage are logged and skipped by the executor).
	static void FillGraphicsPipelineDesc(
		const DX12CustomShaderElementSpec &spec,
		DXGI_FORMAT rtvFormat,
		ID3DBlob *vsBlob,
		ID3DBlob *psBlob,
		D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc)
	{
		if (!desc)
			return;
		*desc = D3D12_GRAPHICS_PIPELINE_STATE_DESC();
		desc->pRootSignature = nullptr; // set by the device-side creator
		desc->VS = ShaderByteCode(vsBlob);
		desc->PS = ShaderByteCode(psBlob);
		FillBlendDesc(spec, &desc->BlendState);
		desc->SampleMask = spec.sampleMask.value_or(UINT_MAX);
		FillRasterizerDesc(spec, &desc->RasterizerState);
		FillDepthStencilDesc(&desc->DepthStencilState);
		desc->InputLayout = { nullptr, 0 };
		desc->PrimitiveTopologyType = TopologyTypeForPso(spec.topology);
		desc->NumRenderTargets = 1;
		desc->RTVFormats[0] = rtvFormat;
		for (UINT i = 1; i < 8; ++i)
			desc->RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
		desc->SampleDesc.Count = 1;
		desc->SampleDesc.Quality = 0;
	}

private:
	// Disabled tests may carry unchecked enum values in an otherwise valid
	// caller PSO. Complete only invalid fields when an override enables them.
	static void CompleteEnabledTests(D3D12_DEPTH_STENCIL_DESC &state)
	{
		const auto valid = [](D3D12_COMPARISON_FUNC value) {
			return value >= D3D12_COMPARISON_FUNC_NEVER && value <= D3D12_COMPARISON_FUNC_ALWAYS;
		};
		if (state.DepthEnable && !valid(state.DepthFunc))
			state.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
		if (!state.StencilEnable)
			return;
		for (auto *face : {&state.FrontFace, &state.BackFace}) {
			if (!valid(face->StencilFunc))
				face->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
			for (auto *op : {&face->StencilFailOp, &face->StencilDepthFailOp, &face->StencilPassOp})
				if (*op < D3D12_STENCIL_OP_KEEP || *op > D3D12_STENCIL_OP_DECR)
					*op = D3D12_STENCIL_OP_KEEP;
		}
	}

	static D3D12_DEPTH_STENCILOP_DESC StencilFace(const DX12CustomShaderStencilFace &face)
	{
		const auto op = [](unsigned index) { return static_cast<D3D12_STENCIL_OP>(D3D12_STENCIL_OP_KEEP + index); };
		return {op(face.stencilFail), op(face.depthFail), op(face.pass),
			static_cast<D3D12_COMPARISON_FUNC>(D3D12_COMPARISON_FUNC_NEVER + face.comparison)};
	}

	DX12CustomShaderPipelineAssembler() = delete;
};

} // namespace Bunny

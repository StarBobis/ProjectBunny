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
	bool renderTargetsChanged = false;
	bool streamOutputChanged = false;
};

struct DX12StandaloneRootLayout {
	bool extended = false;
	bool hasRootConstants = false;
	bool allowStreamOutput = false;
	bool allowInputLayout = true;
	DX12CustomShaderSamplerMode samplerMode = DX12CustomShaderSamplerMode::Default;
	// Descriptor table slots:
	// [0..127]  = space 0 SRVs t0..t127
	// [128..141] = space 0 CBVs b0..b13 (if hasCbv; b1..b13 when hasRootConstants)
	// [142..149] = space 0 UAVs u0..u7  (if hasUav)
	// Extra ranges for non-zero spaces (space > 0):
	struct ExtraRange {
		D3D12_DESCRIPTOR_RANGE_TYPE type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		UINT baseRegister = 0;
		UINT count = 0;
		UINT space = 0;
		UINT tableOffset = 0;
	};
	bool hasCbv = false;
	bool hasUav = false;
	UINT cbvBaseOffset = 128;
	UINT uavBaseOffset = 142;
	UINT totalDescriptors = 128;
	UINT samplerCount = 1;
	UINT declaredSamplerMask = 0;
	UINT comparisonSamplerMask = 0;
	std::vector<ExtraRange> extraRanges;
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

	static HRESULT SerializeSharedRootSignature(bool includeRootConstants, ID3DBlob **signature, ID3DBlob **errorBlob)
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
		desc.NumParameters = includeRootConstants ? 2u : 1u;
		desc.pParameters = parameters;
		desc.NumStaticSamplers = 1;
		desc.pStaticSamplers = &sampler;
		desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

		return sSerialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, signature, errorBlob);
	}

	static HRESULT SerializeRootSignature(ID3DBlob **signature, ID3DBlob **errorBlob)
	{
		return SerializeSharedRootSignature(false, signature, errorBlob);
	}

	static HRESULT SerializeRootSignatureWithConstants(ID3DBlob **signature, ID3DBlob **errorBlob)
	{
		return SerializeSharedRootSignature(true, signature, errorBlob);
	}

	static HRESULT SerializeCustomRootSignature(
		const DX12StandaloneRootLayout &layout, ID3DBlob **signature, ID3DBlob **errorBlob)
	{
		if (!signature)
			return E_INVALIDARG;
		*signature = nullptr;
		if (errorBlob)
			*errorBlob = nullptr;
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

		std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
		D3D12_DESCRIPTOR_RANGE srvRange{};
		srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		srvRange.NumDescriptors = kTableRegisterCount;
		srvRange.BaseShaderRegister = kTableBaseRegister;
		srvRange.RegisterSpace = 0;
		srvRange.OffsetInDescriptorsFromTableStart = 0;
		ranges.push_back(srvRange);

		if (layout.hasCbv) {
			D3D12_DESCRIPTOR_RANGE cbvRange{};
			cbvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
			// Root constants occupy b0 space 0 when active, so table CBVs cover b1..b13
			// while keeping descriptor slot (cbvBaseOffset + register) consistent.
			cbvRange.NumDescriptors = layout.hasRootConstants ? 13u : 14u;
			cbvRange.BaseShaderRegister = layout.hasRootConstants ? 1u : 0u;
			cbvRange.RegisterSpace = 0;
			cbvRange.OffsetInDescriptorsFromTableStart = layout.cbvBaseOffset + (layout.hasRootConstants ? 1u : 0u);
			ranges.push_back(cbvRange);
		}
		if (layout.hasUav) {
			D3D12_DESCRIPTOR_RANGE uavRange{};
			uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			uavRange.NumDescriptors = 8;
			uavRange.BaseShaderRegister = 0;
			uavRange.RegisterSpace = 0;
			uavRange.OffsetInDescriptorsFromTableStart = layout.uavBaseOffset;
			ranges.push_back(uavRange);
		}
		for (const auto &extra : layout.extraRanges) {
			D3D12_DESCRIPTOR_RANGE r{};
			r.RangeType = extra.type;
			r.NumDescriptors = extra.count;
			r.BaseShaderRegister = extra.baseRegister;
			r.RegisterSpace = extra.space;
			r.OffsetInDescriptorsFromTableStart = extra.tableOffset;
			ranges.push_back(r);
		}

		D3D12_ROOT_PARAMETER parameters[2]{};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[0].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(ranges.size());
		parameters[0].DescriptorTable.pDescriptorRanges = ranges.data();
		parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		UINT numParameters = 1;
		if (layout.hasRootConstants) {
			parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			parameters[1].Constants.ShaderRegister = 0;
			parameters[1].Constants.RegisterSpace = 0;
			parameters[1].Constants.Num32BitValues = 4;
			parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			numParameters = 2;
		}

		const UINT samplerCount = (std::max)(1u, (std::min)(16u, layout.samplerCount));
		const bool omitS0 = layout.samplerMode == DX12CustomShaderSamplerMode::Null &&
			(layout.declaredSamplerMask & 1u) == 0;
		const UINT startSampler = omitS0 ? 1u : 0u;
		std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
		if (samplerCount > startSampler)
			samplers.reserve(samplerCount - startSampler);
		for (UINT s = startSampler; s < samplerCount; ++s) {
			const bool comparison = (layout.comparisonSamplerMask & (1u << s)) != 0;
			const DX12CustomShaderSamplerMode slotMode =
				s == 0 ? layout.samplerMode : DX12CustomShaderSamplerMode::Default;
			D3D12_STATIC_SAMPLER_DESC sampler{};
			sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
			sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
			sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
			sampler.ComparisonFunc = comparison ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS;
			sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
			sampler.MinLOD = 0.0f;
			sampler.MaxLOD = D3D12_FLOAT32_MAX;
			switch (slotMode) {
			case DX12CustomShaderSamplerMode::Point:
				sampler.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
				sampler.MaxAnisotropy = 1;
				break;
			case DX12CustomShaderSamplerMode::Anisotropic:
				sampler.Filter = comparison ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
				sampler.MaxAnisotropy = 16;
				break;
			case DX12CustomShaderSamplerMode::Null:
				// Shader explicitly declares s0 while INI specifies sampler=null:
				// bind a deterministic point/border-black sampler so D3D12 PSO creation succeeds.
				sampler.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
				sampler.MaxAnisotropy = 1;
				sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
				sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
				sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
				sampler.MaxLOD = 0.0f;
				break;
			case DX12CustomShaderSamplerMode::Linear:
				sampler.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
				sampler.MaxAnisotropy = 1;
				break;
			case DX12CustomShaderSamplerMode::Default:
			default:
				sampler.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
				sampler.MaxAnisotropy = 16;
				break;
			}
			sampler.ShaderRegister = s;
			sampler.RegisterSpace = 0;
			sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			samplers.push_back(sampler);
		}

		D3D12_ROOT_SIGNATURE_DESC desc{};
		desc.NumParameters = numParameters;
		desc.pParameters = parameters;
		desc.NumStaticSamplers = static_cast<UINT>(samplers.size());
		desc.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
		desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
		if (layout.allowInputLayout)
			desc.Flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
		if (layout.allowStreamOutput)
			desc.Flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;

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

	static void ApplyBlendSlotOverride(
		const DX12CustomShaderBlendSlot &slot, bool hasBlend, bool blendDisabled, bool hasAlpha,
		std::optional<unsigned> writeMask, D3D12_RENDER_TARGET_BLEND_DESC &target)
	{
		if (hasBlend) {
			target.BlendEnable = slot.enabled && !blendDisabled;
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
		} else if (hasAlpha) {
			if (!target.BlendEnable) {
				target.BlendEnable = TRUE;
				target.LogicOpEnable = FALSE;
				if (target.BlendOp == 0) {
					target.SrcBlend = D3D12_BLEND_ONE;
					target.DestBlend = D3D12_BLEND_ZERO;
					target.BlendOp = D3D12_BLEND_OP_ADD;
				}
			}
			target.SrcBlendAlpha = MapBlendFactor(slot.alphaSrc);
			target.DestBlendAlpha = MapBlendFactor(slot.alphaDst);
			target.BlendOpAlpha = MapBlendOp(slot.alphaOp);
		} else if (writeMask.has_value() && !blendDisabled) {
			// Match DX11 ParseBlendRenderTarget: setting mask/mask[i] without
			// blend=disable implicitly enables BlendEnable with ONE/ZERO/ADD defaults.
			if (!target.BlendEnable) {
				target.BlendEnable = TRUE;
				target.LogicOpEnable = FALSE;
				if (target.BlendOp == 0) {
					target.SrcBlend = D3D12_BLEND_ONE;
					target.DestBlend = D3D12_BLEND_ZERO;
					target.BlendOp = D3D12_BLEND_OP_ADD;
				}
				if (target.BlendOpAlpha == 0) {
					target.SrcBlendAlpha = D3D12_BLEND_ONE;
					target.DestBlendAlpha = D3D12_BLEND_ZERO;
					target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
				}
			}
		}
		if (writeMask.has_value())
			target.RenderTargetWriteMask = static_cast<UINT8>(*writeMask & 0xFu);
	}

	static bool IsRecognizedCallerStateKey(const std::wstring &key)
	{
		unsigned rtIdx = 0;
		if (DX12CustomShaderElementParser::ParseRtIndexedKey(key, L"blend", &rtIdx) ||
			DX12CustomShaderElementParser::ParseRtIndexedKey(key, L"alpha", &rtIdx) ||
			DX12CustomShaderElementParser::ParseRtIndexedKey(key, L"mask", &rtIdx) ||
			key.starts_with(L"write_mask[") || key.starts_with(L"root_const["))
			return true;
		return key == L"scope" || key == L"fill" || key == L"cull" || key == L"front" ||
			key == L"depth_enable" || key == L"stencil_enable" || key == L"depth_write_mask" || key == L"depth_func" ||
			key == L"stencil_read_mask" || key == L"stencil_write_mask" ||
			key == L"stencil_front" || key == L"stencil_back" || key == L"stencil_ref" ||
			key == L"depth" || key == L"stencil" ||
			key == L"blend" || key == L"alpha" || key == L"mask" ||
			key == L"alpha_to_coverage" || key == L"independent_blend_enable" || key == L"sample_mask" ||
			key == L"depth_clip_enable" || key == L"depth_bias" || key == L"depth_bias_clamp" ||
			key == L"slope_scaled_depth_bias" || key == L"multisample_enable" || key == L"antialiased_line_enable" ||
			key == L"scissor_enable" || key == L"rasterizer_state_merge" || key == L"defer" ||
			key == L"ps_epilogue" || key == L"ps_aux_slots" ||
			[&]() {
				if (!key.starts_with(L"ps_aux") || key.size() < 7 || key.size() > 8)
					return false;
				const wchar_t *tail = key.c_str() + 6;
				if (tail[0] == L'0' && tail[1] != L'\0')
					return false;
				for (const wchar_t *p = tail; *p; ++p)
					if (*p < L'0' || *p > L'9') return false;
				return std::wcstoul(tail, nullptr, 10) < 16ul;
			}() ||
			key == L"blend_state_merge" || key == L"depth_stencil_state_merge" ||
			key == L"sampler" || key == L"flags" || key == L"so_decl" || key == L"stream_output" ||
			key == L"so_stride" || key == L"so_rasterized_stream" ||
			key == L"cache_on_iniparams" ||
			key == L"od" || (key.size() == 2 && key[0] == L'o' && key[1] >= L'0' && key[1] <= L'7') ||
			key.starts_with(L"blend_factor[");
	}

	static bool IsBlendableRtvFormat(DXGI_FORMAT fmt)
	{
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
	}

	// Guard against enabling blend on integer/non-blendable or unbound RT formats (D3D12 rejects PSO creation).
	static void SanitizeBlendStateForRenderTargets(D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc)
	{
		if (desc.BlendState.RenderTarget[0].BlendEnable &&
			!desc.BlendState.IndependentBlendEnable && desc.NumRenderTargets > 1) {
			for (UINT i = 1; i < desc.NumRenderTargets && i < 8; ++i) {
				if (!IsBlendableRtvFormat(desc.RTVFormats[i])) {
					for (UINT j = 1; j < 8; ++j)
						desc.BlendState.RenderTarget[j] = desc.BlendState.RenderTarget[0];
					desc.BlendState.IndependentBlendEnable = TRUE;
					break;
				}
			}
		}
		const UINT rtLimit = desc.BlendState.IndependentBlendEnable ? 8u : 1u;
		for (UINT i = 0; i < rtLimit; ++i) {
			const DXGI_FORMAT fmt = i < desc.NumRenderTargets ? desc.RTVFormats[i] : DXGI_FORMAT_UNKNOWN;
			if (desc.BlendState.RenderTarget[i].BlendEnable && !IsBlendableRtvFormat(fmt))
				desc.BlendState.RenderTarget[i].BlendEnable = FALSE;
		}
	}

	static bool MergeCallerDrawState(const DX12CustomShaderElementSpec &spec, D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc,
		DX12ExtendedPipelineOverrides *overrides = nullptr)
	{
		// Rebinding a PSO resets any RSSetDepthBias values on the list. A stored
		// descriptor cannot supply the live values needed for inheritance or restore.
		if ((desc.Flags & D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS) &&
			(spec.depthBias || spec.depthBiasClamp || spec.slopeScaledDepthBias))
			return false;
		const bool resetRasterizer = spec.rasterizerStateMerge.has_value() && !*spec.rasterizerStateMerge;
		if (resetRasterizer) {
			desc.RasterizerState = D3D12_RASTERIZER_DESC{};
			desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
			desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
			desc.RasterizerState.DepthClipEnable = TRUE;
		}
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
		const bool resetDepthState = spec.depthStencilStateMerge.has_value() && !*spec.depthStencilStateMerge;
		if (resetDepthState)
			desc.DepthStencilState = DefaultCallerDepth(desc.DSVFormat);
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
			overrides->depthBias |= resetRasterizer || spec.depthBias.has_value();
			overrides->multisampleEnable |= resetRasterizer || spec.multisampleEnable.has_value();
			overrides->stencilReadMask |= resetDepthState || resetDepth || spec.stencilReadMask.has_value();
			overrides->stencilWriteMask |= resetDepthState || resetDepth || spec.stencilWriteMask.has_value();
			overrides->resetDepthBounds |= resetDepthState || resetDepth;
		}
		const bool resetBlend = spec.blendStateMerge.has_value() && !*spec.blendStateMerge;
		if (resetBlend) {
			desc.BlendState = D3D12_BLEND_DESC{};
			for (UINT i = 0; i < 8; ++i) {
				desc.BlendState.RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
				desc.BlendState.RenderTarget[i].DestBlend = D3D12_BLEND_ZERO;
				desc.BlendState.RenderTarget[i].BlendOp = D3D12_BLEND_OP_ADD;
				desc.BlendState.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
				desc.BlendState.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ZERO;
				desc.BlendState.RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_ADD;
				desc.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			}
			desc.SampleMask = UINT_MAX;
		}
		if (spec.alphaToCoverage.has_value())
			desc.BlendState.AlphaToCoverageEnable = *spec.alphaToCoverage;
		if (spec.sampleMask)
			desc.SampleMask = *spec.sampleMask;
		if (spec.rtBlendOverrideMask != 0) {
			// When transitioning from non-independent to independent blend, mirror RT[0]
			// into RT[1..7] first so untouched render targets preserve caller behavior.
			if (!desc.BlendState.IndependentBlendEnable) {
				for (UINT i = 1; i < 8; ++i)
					desc.BlendState.RenderTarget[i] = desc.BlendState.RenderTarget[0];
				desc.BlendState.IndependentBlendEnable = TRUE;
			}
		}
		if (spec.independentBlendEnable.has_value())
			desc.BlendState.IndependentBlendEnable = *spec.independentBlendEnable ? TRUE : FALSE;
		if ((spec.hasBlend || spec.hasAlphaBlend || spec.allWriteMask.has_value()) &&
			(!spec.blendSlots.empty() || spec.allWriteMask.has_value())) {
			const DX12CustomShaderBlendSlot defaultSlot = spec.blendSlots.empty() ?
				DX12CustomShaderBlendSlot{} : spec.blendSlots.front();
			const UINT count = desc.BlendState.IndependentBlendEnable ?
				(std::max)(desc.NumRenderTargets, 1u) : 1u;
			for (UINT i = 0; i < count && i < 8; ++i) {
				ApplyBlendSlotOverride(defaultSlot, spec.hasBlend, spec.blendDisabled,
					spec.hasAlphaBlend, spec.allWriteMask, desc.BlendState.RenderTarget[i]);
			}
		}
		if (spec.rtBlendOverrideMask != 0) {
			for (UINT i = 0; i < 8; ++i) {
				if (!(spec.rtBlendOverrideMask & (1u << i)))
					continue;
				const auto &slot = spec.rtBlendSlots[i];
				ApplyBlendSlotOverride(slot, slot.hasBlend, slot.disabled, slot.hasAlpha,
					slot.hasWriteMask ? std::optional<unsigned>(slot.writeMask) : std::nullopt,
					desc.BlendState.RenderTarget[i]);
			}
		}
		SanitizeBlendStateForRenderTargets(desc);
		const bool hasTessellation = (spec.hasStage[1] && _wcsicmp(spec.stageFiles[1].c_str(), L"null") != 0) ||
			(spec.hasStage[2] && _wcsicmp(spec.stageFiles[2].c_str(), L"null") != 0) ||
			(desc.HS.BytecodeLength && (!spec.hasStage[1] || _wcsicmp(spec.stageFiles[1].c_str(), L"null") != 0)) ||
			(desc.DS.BytecodeLength && (!spec.hasStage[2] || _wcsicmp(spec.stageFiles[2].c_str(), L"null") != 0));
		for (const auto &line : spec.stateLines) {
			const auto &key = line.first;
			if (key == L"topology") {
				if (!spec.hasTopology)
					return false;
				if (spec.topology == DX12CustomShaderTopology::PatchList && !hasTessellation)
					return false;
				desc.PrimitiveTopologyType = TopologyTypeForPso(spec.topology);
			} else if (!IsRecognizedCallerStateKey(key)) {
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
		const UINT8 defaultMask = static_cast<UINT8>(spec.allWriteMask.value_or(D3D12_COLOR_WRITE_ENABLE_ALL) & 0xFu);
		for (UINT i = 0; i < 8; ++i) {
			blend->RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
			blend->RenderTarget[i].DestBlend = D3D12_BLEND_ZERO;
			blend->RenderTarget[i].BlendOp = D3D12_BLEND_OP_ADD;
			blend->RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
			blend->RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ZERO;
			blend->RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_ADD;
			blend->RenderTarget[i].RenderTargetWriteMask = defaultMask;
		}
		blend->IndependentBlendEnable = spec.independentBlendEnable.value_or(spec.rtBlendOverrideMask != 0) ? TRUE : FALSE;

		if ((spec.hasBlend || spec.hasAlphaBlend || spec.allWriteMask.has_value()) &&
			(!spec.blendSlots.empty() || spec.allWriteMask.has_value())) {
			const DX12CustomShaderBlendSlot defaultSlot = spec.blendSlots.empty() ?
				DX12CustomShaderBlendSlot{} : spec.blendSlots[0];
			for (UINT i = 0; i < 8; ++i) {
				ApplyBlendSlotOverride(defaultSlot, spec.hasBlend, spec.blendDisabled, spec.hasAlphaBlend,
					spec.allWriteMask, blend->RenderTarget[i]);
			}
		}
		if (spec.rtBlendOverrideMask != 0) {
			blend->IndependentBlendEnable = TRUE;
			for (UINT i = 0; i < 8; ++i) {
				if (!(spec.rtBlendOverrideMask & (1u << i)))
					continue;
				const auto &slot = spec.rtBlendSlots[i];
				ApplyBlendSlotOverride(slot, slot.hasBlend, slot.disabled, slot.hasAlpha,
					slot.hasWriteMask ? std::optional<unsigned>(slot.writeMask) : std::nullopt,
					blend->RenderTarget[i]);
			}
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

	static void ApplyStandaloneDepthStencil(
		const DX12CustomShaderElementSpec &spec, DXGI_FORMAT dsvFormat, D3D12_DEPTH_STENCIL_DESC &depth)
	{
		if (dsvFormat == DXGI_FORMAT_UNKNOWN)
			return;
		if (!spec.inlineGraphics || spec.depthEnable.has_value() || spec.stencilEnable.has_value())
			depth = DefaultCallerDepth(dsvFormat);
		if (spec.inlineGraphics && !spec.depthEnable.has_value()) {
			depth.DepthEnable = FALSE;
			depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		}
		if (spec.depthEnable.has_value())
			depth.DepthEnable = *spec.depthEnable;
		if (spec.depthWriteAll.has_value())
			depth.DepthWriteMask = *spec.depthWriteAll ?
				D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
		if (spec.depthComparisonIndex)
			depth.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(
				D3D12_COMPARISON_FUNC_NEVER + *spec.depthComparisonIndex);
		if (spec.stencilEnable.has_value())
			depth.StencilEnable = *spec.stencilEnable;
		if (spec.stencilReadMask)
			depth.StencilReadMask = *spec.stencilReadMask;
		if (spec.stencilWriteMask)
			depth.StencilWriteMask = *spec.stencilWriteMask;
		if (spec.stencilFront)
			depth.FrontFace = StencilFace(*spec.stencilFront);
		if (spec.stencilBack)
			depth.BackFace = StencilFace(*spec.stencilBack);
		if (spec.invalidStencilFace && depth.StencilEnable) {
			depth = DefaultCallerDepth(dsvFormat);
			if (spec.inlineGraphics && !spec.depthEnable.has_value()) {
				depth.DepthEnable = FALSE;
				depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
			}
		} else if (depth.DepthEnable || depth.StencilEnable) {
			CompleteEnabledTests(depth);
		}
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
		SanitizeBlendStateForRenderTargets(*desc);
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

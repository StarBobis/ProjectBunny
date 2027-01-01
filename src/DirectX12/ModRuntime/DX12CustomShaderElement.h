#pragma once

// DX12CustomShaderElement.h - load-time model of 3DMigoto [CustomShaderX]
// sections ("custom shader elements") for the DX12 runtime.
//
// DX11 treats such a section as a bundle of optional per-stage shader file
// overrides plus pipeline state overrides (blend / cull / topology / depth /
// stencil) around a command body that performs the actual draws
// (RunCustomShaderCommand::run in the DX11 CommandList.cpp). The DX12
// architecture already parses every [CustomShaderX] body into a plain
// CommandListConfig action stream, so this model is rebuilt from those same
// actions (SetShader / SetRenderState / control flow / Draw) - no second
// parser. It stays deliberately free of D3D12 types: the executor maps the
// enums below onto D3D12 structures at draw time, keeping the config layer
// independent of graphics objects (same rule as DX12Config.h).
//
// Phase-2 plan doc: docs/DX12_CustomShader_and_ConditionalBinding_Plan.md
// (stage 2.1: element semantics model).

#include <algorithm>
#include <cwchar>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <array>
#include <cmath>
#include <vector>

#include "Config/DX12Config.h"
#include "ConfiguredTextureSlots.h"
#include "IniHexMask.h"

namespace Bunny {

enum class DX12CustomShaderBlendOp
{
	Add,
	Subtract,
	RevSubtract,
	Min,
	Max
};

// Factor names mirror the DX11 token tables (IniHandler.cpp BlendFactors)
// without the D3D11_BLEND_ prefix; SRC_ALPHA_SAT maps to D3D12_BLEND_SRC_ALPHA_SAT.
enum class DX12CustomShaderBlendFactor
{
	Zero,
	One,
	SrcColor,
	InvSrcColor,
	SrcAlpha,
	InvSrcAlpha,
	DestAlpha,
	InvDestAlpha,
	DestColor,
	InvDestColor,
	SrcAlphaSat,
	BlendFactor,
	InvBlendFactor,
	Src1Color,
	InvSrc1Color,
	Src1Alpha,
	InvSrc1Alpha
};

enum class DX12CustomShaderFill
{
	Solid,
	Wireframe
};

enum class DX12CustomShaderCull
{
	None,
	Front,
	Back
};

enum class DX12CustomShaderTopology
{
	PointList,
	LineList,
	LineStrip,
	TriangleList,
	TriangleStrip,
	LineListAdj,
	LineStripAdj,
	TriangleListAdj,
	TriangleStripAdj,
	PatchList // control points stored in patchControlPoints
};

enum class DX12CustomShaderSamplerMode
{
	Default,
	Point,
	Linear,
	Anisotropic,
	Null
};

// One render target blend slot ("blend = op src dst" + optional separate
// "alpha = op src dst" + optional "mask = 0xF"), mirroring the DX11 RenderTarget blend descriptor.
class DX12CustomShaderBlendSlot
{
public:
	DX12CustomShaderBlendOp op = DX12CustomShaderBlendOp::Add;
	DX12CustomShaderBlendFactor src = DX12CustomShaderBlendFactor::One;
	DX12CustomShaderBlendFactor dst = DX12CustomShaderBlendFactor::Zero;
	DX12CustomShaderBlendOp alphaOp = DX12CustomShaderBlendOp::Add;
	DX12CustomShaderBlendFactor alphaSrc = DX12CustomShaderBlendFactor::One;
	DX12CustomShaderBlendFactor alphaDst = DX12CustomShaderBlendFactor::Zero;
	unsigned writeMask = 0xFu;
	bool enabled = false; // "blend = disable" or no blend key
	bool hasBlend = false;
	bool hasAlpha = false;
	bool hasWriteMask = false;
	bool disabled = false;
};

struct PhasedCommandList;
struct GameShaderDrawBody;

// Zero-based offsets from COMPARISON_NEVER and STENCIL_OP_KEEP.
struct DX12CustomShaderStencilFace {
	unsigned char comparison, pass, depthFail, stencilFail;
};

struct DX12CustomShaderCompileFlagEntry
{
	const wchar_t *name;
	uint32_t bit;
};

constexpr uint32_t kDX12StreamOutputNoRasterizedStream = 0xffffffffu;

namespace DX12CustomShaderCompileFlags {
constexpr uint32_t Debug = 1u << 0;
constexpr uint32_t SkipValidation = 1u << 1;
constexpr uint32_t SkipOptimization = 1u << 2;
constexpr uint32_t PackMatrixRowMajor = 1u << 3;
constexpr uint32_t PackMatrixColumnMajor = 1u << 4;
constexpr uint32_t PartialPrecision = 1u << 5;
constexpr uint32_t ForceVsSoftwareNoOpt = 1u << 6;
constexpr uint32_t ForcePsSoftwareNoOpt = 1u << 7;
constexpr uint32_t NoPreshader = 1u << 8;
constexpr uint32_t AvoidFlowControl = 1u << 9;
constexpr uint32_t PreferFlowControl = 1u << 10;
constexpr uint32_t EnableStrictness = 1u << 11;
constexpr uint32_t EnableBackwardsCompatibility = 1u << 12;
constexpr uint32_t IeeeStrictness = 1u << 13;
constexpr uint32_t OptimizationLevel0 = 1u << 14;
constexpr uint32_t OptimizationLevel1 = 0u;
constexpr uint32_t OptimizationLevel2 = (1u << 14) | (1u << 15);
constexpr uint32_t OptimizationLevel3 = 1u << 15;
constexpr uint32_t WarningsAreErrors = 1u << 18;
constexpr uint32_t ResourcesMayAlias = 1u << 19;
constexpr uint32_t EnableUnboundedDescriptorTables = 1u << 20;
constexpr uint32_t AllResourcesBound = 1u << 21;
} // namespace DX12CustomShaderCompileFlags

class DX12CustomShaderElementSpec
{
public:
	std::wstring section;         // namespaced section, matches CommandListMap keys
	std::wstring originalSection;
	std::wstring sourceDir;       // ini directory the section was loaded from
	std::wstring iniNamespace;
	std::shared_ptr<const PhasedCommandList> deferredPresetBody;
	std::shared_ptr<const GameShaderDrawBody> gameDrawBody;

	// Optional per-stage shader files (vs =/ps =/... lines as written).
	std::wstring stageFiles[6];   // order: vs, hs, ds, gs, ps, cs
	bool hasStage[6] = {};        // same order
	static constexpr size_t StageCount = 6;
	std::wstring psEpilogueFile;  // ps_epilogue = <.dxilp> for caller-scope SV_Target0 / Albedo splicing
	bool hasPsEpilogue = false;
	static constexpr size_t MaxPsAuxSlots = 16;
	std::array<std::wstring, MaxPsAuxSlots> psAuxResources{}; // ps_aux0..ps_aux15 -> t0..t15, space120
	std::array<int16_t, MaxPsAuxSlots> psAuxSourceSlots{
		-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
	}; // >= 0: dynamically forward from live pixel shader slot ps-t<M>
	uint16_t psAuxMask = 0;
	uint16_t psAuxClearMask = 0; // explicit ps_aux<N> = null clears overriding earlier stacked states

	// Rasterizer/OM overrides written on the element (only when a key was
	// present: DX11 merges missing keys against the game state at draw time;
	// the DX12 executor substitutes explicit, documented defaults).
	bool hasFill = false;
	DX12CustomShaderFill fill = DX12CustomShaderFill::Solid;
	bool hasCull = false;
	DX12CustomShaderCull cull = DX12CustomShaderCull::Back;
	bool hasFrontDirection = false;
	bool frontClockwise = false; // DX11 "front = Clockwise" default
	std::optional<bool> depthClipEnable;
	std::optional<bool> multisampleEnable;
	std::optional<bool> antialiasedLineEnable;
	std::optional<bool> scissorEnable;
	std::optional<bool> rasterizerStateMerge;
	std::optional<int> depthBias;
	std::optional<float> depthBiasClamp;
	std::optional<float> slopeScaledDepthBias;
	std::optional<bool> depthEnable;
	std::optional<bool> stencilEnable;
	std::optional<unsigned> stencilRef;
	std::optional<unsigned char> stencilReadMask;
	std::optional<unsigned char> stencilWriteMask;
	std::optional<DX12CustomShaderStencilFace> stencilFront, stencilBack;
	bool invalidStencilFace = false; // A missing face inherits. A malformed one can invalidate the state.
	std::optional<bool> depthWriteAll;
	std::optional<unsigned> depthComparisonIndex; // Offset from COMPARISON_NEVER in both APIs.
	bool hasTopology = false;
	DX12CustomShaderTopology topology = DX12CustomShaderTopology::TriangleList;
	unsigned patchControlPoints = 0;

	std::vector<DX12CustomShaderBlendSlot> blendSlots; // index 0 = all-RT default
	std::array<DX12CustomShaderBlendSlot, 8> rtBlendSlots{};
	unsigned rtBlendOverrideMask = 0; // bit i: blend[i]/alpha[i]/mask[i] explicitly set
	std::optional<unsigned> allWriteMask;
	bool hasBlend = false;
	bool blendDisabled = false; // "blend = disable"
	bool hasAlphaBlend = false;
	std::optional<bool> independentBlendEnable;
	std::optional<bool> blendStateMerge;
	std::optional<bool> depthStencilStateMerge;
	std::optional<bool> alphaToCoverage;
	bool callerGraphics = false;
	bool inlineGraphics = false;
	bool deferToRenderPassEnd = false;
	bool localComputeIniParams = false;
	bool cacheOnIniParams = false;
	std::vector<std::pair<uint16_t, uint16_t>> cacheIniParamRanges;
	int iniParamsRegister = migoto::DefaultIniParamsRegister;
	unsigned blendFactorMask = 0;
	std::array<float, 4> blendFactor{1.f, 1.f, 1.f, 1.f};
	uint8_t rootConstMask = 0;
	std::array<std::wstring, 4> rootConstExpressions{};
	std::optional<unsigned> sampleMask;
	DX12CustomShaderSamplerMode samplerMode = DX12CustomShaderSamplerMode::Default;
	bool hasSamplerOverride = false;
	std::optional<uint32_t> compileFlags;
	std::wstring streamOutputDecl;
	std::array<uint32_t, 4> streamOutputStrides{};
	uint32_t streamOutputStrideCount = 0;
	std::optional<uint32_t> streamOutputRasterizedStream;
	bool hasStreamOutputAssignment = false;

	bool HasStreamOutputConfig() const
	{
		return hasStreamOutputAssignment || !streamOutputDecl.empty() ||
			streamOutputStrideCount > 0 || streamOutputRasterizedStream.has_value();
	}

	// Every render-state line in key order (blend/cull/topology/depth/...),
	// kept verbatim so later pipeline keys (depth/stencil/sampler...) can be
	// interpreted without re-parsing the action stream.
	std::vector<std::pair<std::wstring, std::wstring>> stateLines;

	// oN render-target assignments in the body ("o0 = set_viewport bb").
	bool hasBackbufferTarget = false; // an oN value refers to the swap chain
	bool hasOutputAssignment = false;

	bool hasDrawCommand = false;   // body records Draw/DrawIndexed/...
	bool replaysCaller = false;
	bool hasControlFlow = false;   // body branches on VM state
	bool hasInvalidIaSlot = false; // body writes a VB slot outside D3D12 IA range (>= 32)

	bool IsComputeOnly(bool callerIsDispatch = false) const
	{
		if (!hasStage[5] || !_wcsicmp(stageFiles[5].c_str(), L"null") || hasDrawCommand || (replaysCaller && !callerIsDispatch))
			return false;
		for (size_t stage = 0; stage < 5; ++stage)
			if (hasStage[stage] && _wcsicmp(stageFiles[stage].c_str(), L"null"))
				return false;
		return true;
	}
};

class DX12CustomShaderElementParser
{
public:
	static bool IsCustomShaderSectionName(const std::wstring &namespacedSection)
	{
		return MigotoIniCommandListUtils::StartsWithI(namespacedSection, L"CustomShader") ||
			MigotoIniCommandListUtils::StartsWithI(namespacedSection, L"BuiltInCustomShader");
	}

	// Rebuilds an element spec from the parsed command-list actions of its
	// section. Returns false when the section carries no stage files and no
	// render state, i.e. it is an ordinary command list that happens to live
	// under the CustomShader prefix.
	static bool BuildSpec(const CommandListConfig &config, DX12CustomShaderElementSpec *out,
		const IniNumericParseContext &context = {})
	{
		if (!out)
			return false;
		*out = DX12CustomShaderElementSpec();
		out->section = config.section;
		out->originalSection = config.originalSection;
		out->sourceDir = config.sourceDir;
		out->iniNamespace = config.iniNamespace;

		bool anyState = false;
		for (const CommandListAction &action : config.actions) {
			switch (action.kind) {
			case CommandListActionKind::SetShader:
				if (AssignStageFile(action.key, action.value, out))
					anyState = true;
				break;
			case CommandListActionKind::SetRenderState:
			case CommandListActionKind::SetRenderTarget:
			case CommandListActionKind::SetDepthStencil:
				if (ApplyRenderStateLine(action.key, action.value, out))
					anyState = true;
				break;
			case CommandListActionKind::ControlFlow:
				out->hasControlFlow = true;
				break;
			case CommandListActionKind::Draw:
			case CommandListActionKind::DrawIndexed:
			case CommandListActionKind::DrawAuto:
			case CommandListActionKind::DrawAutoStreamOut:
			case CommandListActionKind::DrawIndexedAuto:
			case CommandListActionKind::DrawInstancedIndirect:
			case CommandListActionKind::DrawIndexedInstancedIndirect:
			case CommandListActionKind::DrawIndexedInstancedAuto:
			case CommandListActionKind::DrawIndexedFromCaller:
				out->hasDrawCommand = true;
				break;
			case CommandListActionKind::DrawFromCaller:
				out->replaysCaller = true;
				break;
			case CommandListActionKind::SetStreamOutput:
				out->hasStreamOutputAssignment = true;
				anyState = true;
				break;
			case CommandListActionKind::SetVertexBuffer:
				if (action.target.slot >= 32)
					out->hasInvalidIaSlot = true;
				break;
			case CommandListActionKind::Dispatch:
				break;
			default:
				break;
			}
		}
		// Like the DX11 CustomShader section lookup, the first nonempty declaration wins,
		// even when its contents are invalid.
		const auto firstSetting = [&](std::wstring_view key) {
			return std::find_if(out->stateLines.begin(), out->stateLines.end(),
				[key](const auto &line) { return line.first == key && !line.second.empty(); });
		};
		const auto enumSetting = [&](std::wstring_view key, std::wstring_view prefix = {}) {
			const auto line = firstSetting(key);
			if (line == out->stateLines.end())
				return std::wstring{};
			return NormalizeEnumToken(line->second, prefix);
		};
		const auto fill = enumSetting(L"fill", L"d3d11_fill_");
		out->hasFill = fill == L"solid" || fill == L"wireframe";
		if (fill == L"wireframe")
			out->fill = DX12CustomShaderFill::Wireframe;
		const auto cull = enumSetting(L"cull", L"d3d11_cull_");
		out->hasCull = cull == L"none" || cull == L"front" || cull == L"back";
		if (cull == L"front")
			out->cull = DX12CustomShaderCull::Front;
		else if (cull == L"none")
			out->cull = DX12CustomShaderCull::None;
		const auto front = enumSetting(L"front");
		out->hasFrontDirection = front == L"clockwise" || front == L"counterclockwise";
		out->frontClockwise = front == L"clockwise";
		const auto mask = firstSetting(L"sample_mask");
		if (mask != out->stateLines.end())
			out->sampleMask = migoto::ReadIniHexMask(mask->second);
		const auto readStencilMask = [&](std::wstring_view key) -> std::optional<unsigned char> {
			const auto line = firstSetting(key);
			if (line == out->stateLines.end())
				return std::nullopt;
			// DX11 assigns the hexadecimal UINT to a UINT8 descriptor field.
			if (const auto value = migoto::ReadIniHexMask(line->second))
				return static_cast<unsigned char>(*value);
			if (context.warnings)
				context.warnings->push_back(config.sourcePath + L" [" + config.section + L"] invalid " +
					line->first + L"=" + line->second);
			return std::nullopt;
		};
		out->stencilReadMask = readStencilMask(L"stencil_read_mask");
		out->stencilWriteMask = readStencilMask(L"stencil_write_mask");
		const auto readFace = [&](std::wstring_view key) -> std::optional<DX12CustomShaderStencilFace> {
			const auto line = firstSetting(key);
			if (line == out->stateLines.end())
				return std::nullopt;
			const auto face = ParseStencilFace(config, line->first, line->second, context);
			out->invalidStencilFace |= !face;
			return face;
		};
		out->stencilFront = readFace(L"stencil_front");
		out->stencilBack = readFace(L"stencil_back");
		const auto readBool = [&](std::wstring_view key) -> std::optional<bool> {
			const auto line = firstSetting(key);
			if (line == out->stateLines.end())
				return std::nullopt;
			return MigotoCommandVmUtils::ReadStaticIniBoolean(
				MigotoIniCommandListUtils::ToLower(line->second), out->iniNamespace, context.huntingMode, context.declarations);
		};
		// Keep random() calls in DX11 blend, depth/stencil and rasterizer order.
		out->alphaToCoverage = readBool(L"alpha_to_coverage");
		out->depthEnable = readBool(L"depth_enable");
		out->stencilEnable = readBool(L"stencil_enable");
		const auto reference = firstSetting(L"stencil_ref");
		if (reference != out->stateLines.end()) {
			out->stencilRef = MigotoCommandVmUtils::ReadStaticIniInteger(
				MigotoIniCommandListUtils::ToLower(reference->second), out->iniNamespace, context.huntingMode, context.declarations);
			if (!out->stencilRef && context.warnings)
				context.warnings->push_back(config.sourcePath + L" [" + config.section + L"] invalid stencil_ref=" + reference->second);
		}
		const auto writeMask = enumSetting(L"depth_write_mask", L"d3d11_depth_write_mask_");
		if (writeMask == L"zero" || writeMask == L"all")
			out->depthWriteAll = writeMask == L"all";
		const auto func = enumSetting(L"depth_func", L"d3d11_comparison_");
		const auto found = std::ranges::find(ComparisonNames, func);
		if (found != std::end(ComparisonNames))
			out->depthComparisonIndex = static_cast<unsigned>(found - std::begin(ComparisonNames));
		const auto bias = firstSetting(L"depth_bias");
		if (bias != out->stateLines.end())
			out->depthBias = MigotoCommandVmUtils::ReadStaticIniInteger(
				MigotoIniCommandListUtils::ToLower(bias->second), out->iniNamespace, context.huntingMode, context.declarations);
		const auto readFloat = [&](std::wstring_view key) -> std::optional<float> {
			const auto line = firstSetting(key);
			if (line == out->stateLines.end())
				return std::nullopt;
			return MigotoCommandVmUtils::ReadStaticIniFloat(
				MigotoIniCommandListUtils::ToLower(line->second), out->iniNamespace, context.huntingMode, context.declarations);
		};
		out->depthBiasClamp = readFloat(L"depth_bias_clamp");
		out->slopeScaledDepthBias = readFloat(L"slope_scaled_depth_bias");
		out->depthClipEnable = readBool(L"depth_clip_enable");
		out->multisampleEnable = readBool(L"multisample_enable");
		out->antialiasedLineEnable = readBool(L"antialiased_line_enable");
		out->scissorEnable = readBool(L"scissor_enable");
		out->rasterizerStateMerge = readBool(L"rasterizer_state_merge");
		out->blendStateMerge = readBool(L"blend_state_merge");
		out->depthStencilStateMerge = readBool(L"depth_stencil_state_merge");
		if (enumSetting(L"defer") == L"end_render_pass")
			out->deferToRenderPassEnd = true;
		if (const auto indep = readBool(L"independent_blend_enable"))
			out->independentBlendEnable = *indep;
		// Bare DX11-style depth/stencil shorthand if depth_enable/stencil_enable not set.
		if (!out->depthEnable.has_value()) {
			const auto d = enumSetting(L"depth");
			if (d == L"disable" || d == L"off" || d == L"false" || d == L"0")
				out->depthEnable = false;
			else if (d == L"enable" || d == L"on" || d == L"true" || d == L"1")
				out->depthEnable = true;
			else if (d == L"read_only" || d == L"zero") {
				out->depthEnable = true;
				if (!out->depthWriteAll.has_value())
					out->depthWriteAll = false;
			}
		}
		if (!out->stencilEnable.has_value()) {
			const auto s = enumSetting(L"stencil");
			if (s == L"disable" || s == L"off" || s == L"false" || s == L"0")
				out->stencilEnable = false;
			else if (s == L"enable" || s == L"on" || s == L"true" || s == L"1")
				out->stencilEnable = true;
		}
		const auto sampler = enumSetting(L"sampler");
		if (sampler == L"point_filter" || sampler == L"point") {
			out->samplerMode = DX12CustomShaderSamplerMode::Point;
			out->hasSamplerOverride = true;
		} else if (sampler == L"linear_filter" || sampler == L"linear") {
			out->samplerMode = DX12CustomShaderSamplerMode::Linear;
			out->hasSamplerOverride = true;
		} else if (sampler == L"anisotropic_filter" || sampler == L"anisotropic") {
			out->samplerMode = DX12CustomShaderSamplerMode::Anisotropic;
			out->hasSamplerOverride = true;
		} else if (sampler == L"null") {
			out->samplerMode = DX12CustomShaderSamplerMode::Null;
			out->hasSamplerOverride = true;
		}
		const auto flagsLine = firstSetting(L"flags");
		if (flagsLine != out->stateLines.end())
			out->compileFlags = ParseCompileFlags(config, flagsLine->second, context);
		const auto soLine = firstSetting(L"so_decl");
		if (soLine != out->stateLines.end())
			out->streamOutputDecl = soLine->second;
		else {
			const auto soAlt = firstSetting(L"stream_output");
			if (soAlt != out->stateLines.end())
				out->streamOutputDecl = soAlt->second;
		}
		const auto soStrideLine = firstSetting(L"so_stride");
		if (soStrideLine != out->stateLines.end())
			ParseStreamOutputStrides(config, soStrideLine->second, out, context);
		const auto soRasterLine = firstSetting(L"so_rasterized_stream");
		if (soRasterLine != out->stateLines.end())
			out->streamOutputRasterizedStream = ParseStreamOutputRasterizedStream(config, soRasterLine->second, out->iniNamespace, context);
		const bool anyStage = out->hasStage[0] || out->hasStage[1] || out->hasStage[2] ||
			out->hasStage[3] || out->hasStage[4] || out->hasStage[5];
		const bool anyMergeTrue = out->rasterizerStateMerge.value_or(false) ||
			out->blendStateMerge.value_or(false) || out->depthStencilStateMerge.value_or(false);
		const bool anyMergeExplicit = out->rasterizerStateMerge.has_value() ||
			out->blendStateMerge.has_value() || out->depthStencilStateMerge.has_value();
		if (anyMergeTrue || ((anyMergeExplicit || out->scissorEnable.has_value()) && !anyStage))
			out->callerGraphics = true;
		return anyState || out->hasFill || out->hasCull || out->hasFrontDirection ||
			out->alphaToCoverage.has_value() || out->scissorEnable.has_value() ||
			anyMergeExplicit || out->compileFlags.has_value() ||
			out->allWriteMask.has_value() || out->rtBlendOverrideMask != 0 ||
			out->hasSamplerOverride || out->HasStreamOutputConfig() ||
			out->cacheOnIniParams ||
			out->depthEnable.has_value() || out->stencilEnable.has_value() ||
			out->hasPsEpilogue || out->psAuxMask != 0 || out->psAuxClearMask != 0;
	}

	static void AddToRegistry(const CommandListConfig &config,
		std::unordered_map<std::wstring, DX12CustomShaderElementSpec> &registry,
		int iniParamsRegister, const IniNumericParseContext &context)
	{
		if (!IsCustomShaderSectionName(config.section))
			return;
		DX12CustomShaderElementSpec spec;
		if (BuildSpec(config, &spec, context)) {
			spec.iniParamsRegister = iniParamsRegister;
			registry[config.section] = std::move(spec);
		}
	}

	static void BuildRegistry(
		const CommandListMap &commandLists,
		std::unordered_map<std::wstring, DX12CustomShaderElementSpec> *registry,
		int iniParamsRegister = migoto::DefaultIniParamsRegister, const IniNumericParseContext &context = {})
	{
		if (!registry)
			return;
		registry->clear();
		for (const auto &item : commandLists)
			AddToRegistry(item.second, *registry, iniParamsRegister, context);
	}

	// -------------------------------------------------------------------
	// State text parsing. DX11 enum names accept their optional type prefix.
	// -------------------------------------------------------------------

	static std::optional<uint32_t> ParseCompileFlags(
		const CommandListConfig &config, const std::wstring &raw, const IniNumericParseContext &context)
	{
		static constexpr DX12CustomShaderCompileFlagEntry kFlags[] = {
			{ L"debug", DX12CustomShaderCompileFlags::Debug },
			{ L"skip_validation", DX12CustomShaderCompileFlags::SkipValidation },
			{ L"skip_optimization", DX12CustomShaderCompileFlags::SkipOptimization },
			{ L"pack_matrix_row_major", DX12CustomShaderCompileFlags::PackMatrixRowMajor },
			{ L"pack_matrix_column_major", DX12CustomShaderCompileFlags::PackMatrixColumnMajor },
			{ L"partial_precision", DX12CustomShaderCompileFlags::PartialPrecision },
			{ L"force_vs_software_no_opt", DX12CustomShaderCompileFlags::ForceVsSoftwareNoOpt },
			{ L"force_ps_software_no_opt", DX12CustomShaderCompileFlags::ForcePsSoftwareNoOpt },
			{ L"no_preshader", DX12CustomShaderCompileFlags::NoPreshader },
			{ L"avoid_flow_control", DX12CustomShaderCompileFlags::AvoidFlowControl },
			{ L"prefer_flow_control", DX12CustomShaderCompileFlags::PreferFlowControl },
			{ L"enable_strictness", DX12CustomShaderCompileFlags::EnableStrictness },
			{ L"enable_backwards_compatibility", DX12CustomShaderCompileFlags::EnableBackwardsCompatibility },
			{ L"ieee_strictness", DX12CustomShaderCompileFlags::IeeeStrictness },
			{ L"optimization_level0", DX12CustomShaderCompileFlags::OptimizationLevel0 },
			{ L"optimization_level1", DX12CustomShaderCompileFlags::OptimizationLevel1 },
			{ L"optimization_level2", DX12CustomShaderCompileFlags::OptimizationLevel2 },
			{ L"optimization_level3", DX12CustomShaderCompileFlags::OptimizationLevel3 },
			{ L"warnings_are_errors", DX12CustomShaderCompileFlags::WarningsAreErrors },
			{ L"resources_may_alias", DX12CustomShaderCompileFlags::ResourcesMayAlias },
			{ L"enable_unbounded_descriptor_tables", DX12CustomShaderCompileFlags::EnableUnboundedDescriptorTables },
			{ L"all_resources_bound", DX12CustomShaderCompileFlags::AllResourcesBound },
		};
		uint32_t mask = 0;
		bool anyValid = false;
		size_t pos = 0;
		while (pos < raw.size()) {
			while (pos < raw.size() && (iswspace(raw[pos]) || raw[pos] == L',' || raw[pos] == L'|'))
				++pos;
			if (pos >= raw.size())
				break;
			const size_t start = pos;
			while (pos < raw.size() && !iswspace(raw[pos]) && raw[pos] != L',' && raw[pos] != L'|')
				++pos;
			std::wstring token = MigotoIniCommandListUtils::ToLower(raw.substr(start, pos - start));
			if (token.starts_with(L"d3dcompile_"))
				token.erase(0, 11);
			bool matched = false;
			for (const auto &entry : kFlags) {
				if (token == entry.name) {
					mask |= entry.bit;
					matched = true;
					anyValid = true;
					break;
				}
			}
			if (!matched && context.warnings) {
				context.warnings->push_back(config.sourcePath + L" [" + config.section +
					L"] unrecognized flags token: " + raw.substr(start, pos - start));
			}
		}
		if (!anyValid)
			return std::nullopt;
		return mask;
	}

	static void ParseStreamOutputStrides(
		const CommandListConfig &config, const std::wstring &raw,
		DX12CustomShaderElementSpec *out, const IniNumericParseContext &context)
	{
		if (!out)
			return;
		size_t pos = 0;
		uint32_t count = 0;
		while (pos < raw.size()) {
			while (pos < raw.size() && (iswspace(raw[pos]) || raw[pos] == L',' || raw[pos] == L';'))
				++pos;
			if (pos >= raw.size())
				break;
			const size_t start = pos;
			while (pos < raw.size() && raw[pos] != L',' && raw[pos] != L';' && !iswspace(raw[pos]))
				++pos;
			const std::wstring token = IniDocumentText::Trim(raw.substr(start, pos - start));
			if (token.empty())
				continue;
			if (count >= 4) {
				if (context.warnings) {
					context.warnings->push_back(config.sourcePath + L" [" + config.section +
						L"] so_stride supports at most 4 buffer strides");
				}
				break;
			}
			const auto parsed = MigotoCommandVmUtils::ReadStaticIniInteger(
				MigotoIniCommandListUtils::ToLower(token), out->iniNamespace, context.huntingMode, context.declarations);
			if (!parsed || *parsed < 0 || *parsed > 2048) {
				if (context.warnings) {
					context.warnings->push_back(config.sourcePath + L" [" + config.section +
						L"] invalid so_stride=" + token);
				}
				return;
			}
			out->streamOutputStrides[count++] = static_cast<uint32_t>(*parsed);
		}
		out->streamOutputStrideCount = count;
	}

	static std::optional<uint32_t> ParseStreamOutputRasterizedStream(
		const CommandListConfig &config, const std::wstring &raw,
		const std::wstring &iniNamespace, const IniNumericParseContext &context)
	{
		const std::wstring lowered = MigotoIniCommandListUtils::ToLower(IniDocumentText::Trim(raw));
		if (lowered.empty())
			return std::nullopt;
		if (lowered == L"no_rasterized_stream" || lowered == L"none" ||
			lowered == L"d3d11_so_no_rasterized_stream" || lowered == L"d3d12_so_no_rasterized_stream" ||
			lowered == L"0xffffffff" || lowered == L"-1")
			return kDX12StreamOutputNoRasterizedStream;
		if (const auto parsed = MigotoCommandVmUtils::ReadStaticIniInteger(
				lowered, iniNamespace, context.huntingMode, context.declarations)) {
			if (*parsed >= 0 && *parsed <= 3)
				return static_cast<uint32_t>(*parsed);
			if (*parsed < 0)
				return kDX12StreamOutputNoRasterizedStream;
		}
		if (context.warnings) {
			context.warnings->push_back(config.sourcePath + L" [" + config.section +
				L"] invalid so_rasterized_stream=" + raw);
		}
		return std::nullopt;
	}

	static bool ParseBlendOpToken(const std::wstring &token, DX12CustomShaderBlendOp *out)
	{
		if (!out)
			return false;
		const auto t = NormalizeEnumToken(token, L"d3d11_blend_op_");
		if (t == L"add") { *out = DX12CustomShaderBlendOp::Add; return true; }
		if (t == L"subtract") { *out = DX12CustomShaderBlendOp::Subtract; return true; }
		if (t == L"rev_subtract") { *out = DX12CustomShaderBlendOp::RevSubtract; return true; }
		if (t == L"min") { *out = DX12CustomShaderBlendOp::Min; return true; }
		if (t == L"max") { *out = DX12CustomShaderBlendOp::Max; return true; }
		return false;
	}

	static bool ParseBlendFactorToken(const std::wstring &token, DX12CustomShaderBlendFactor *out)
	{
		if (!out)
			return false;
		const auto t = NormalizeEnumToken(token, L"d3d11_blend_");
		if (t == L"zero") { *out = DX12CustomShaderBlendFactor::Zero; return true; }
		if (t == L"one") { *out = DX12CustomShaderBlendFactor::One; return true; }
		if (t == L"src_color") { *out = DX12CustomShaderBlendFactor::SrcColor; return true; }
		if (t == L"inv_src_color") { *out = DX12CustomShaderBlendFactor::InvSrcColor; return true; }
		if (t == L"src_alpha") { *out = DX12CustomShaderBlendFactor::SrcAlpha; return true; }
		if (t == L"inv_src_alpha") { *out = DX12CustomShaderBlendFactor::InvSrcAlpha; return true; }
		if (t == L"dest_alpha") { *out = DX12CustomShaderBlendFactor::DestAlpha; return true; }
		if (t == L"inv_dest_alpha") { *out = DX12CustomShaderBlendFactor::InvDestAlpha; return true; }
		if (t == L"dest_color") { *out = DX12CustomShaderBlendFactor::DestColor; return true; }
		if (t == L"inv_dest_color") { *out = DX12CustomShaderBlendFactor::InvDestColor; return true; }
		if (t == L"src_alpha_sat") { *out = DX12CustomShaderBlendFactor::SrcAlphaSat; return true; }
		if (t == L"blend_factor") { *out = DX12CustomShaderBlendFactor::BlendFactor; return true; }
		if (t == L"inv_blend_factor") { *out = DX12CustomShaderBlendFactor::InvBlendFactor; return true; }
		if (t == L"src1_color") { *out = DX12CustomShaderBlendFactor::Src1Color; return true; }
		if (t == L"inv_src1_color") { *out = DX12CustomShaderBlendFactor::InvSrc1Color; return true; }
		if (t == L"src1_alpha") { *out = DX12CustomShaderBlendFactor::Src1Alpha; return true; }
		if (t == L"inv_src1_alpha") { *out = DX12CustomShaderBlendFactor::InvSrc1Alpha; return true; }
		return false;
	}

	// "blend = op src dst" (alpha channel falls back to ADD ONE ZERO unless
	// a separate "alpha =" line follows, mirroring DX11).
	static bool ParseBlendLine(
		const std::wstring &value, DX12CustomShaderBlendSlot *slot, bool *disabled)
	{
		if (!slot)
			return false;
		*slot = DX12CustomShaderBlendSlot();
		std::wstring text = MigotoIniCommandListUtils::Trim(value);
		if (disabled) {
			*disabled = MigotoIniCommandListUtils::EqualsI(text, L"disable");
			if (*disabled)
				return true;
		}
		std::vector<std::wstring> tokens = SplitTokens(text);
		if (tokens.size() < 3 || tokens.size() > 6)
			return false;
		DX12CustomShaderBlendOp op = DX12CustomShaderBlendOp::Add;
		DX12CustomShaderBlendFactor src = DX12CustomShaderBlendFactor::Zero;
		DX12CustomShaderBlendFactor dst = DX12CustomShaderBlendFactor::Zero;
		if (!ParseBlendOpToken(tokens[0], &op) ||
		    !ParseBlendFactorToken(tokens[1], &src) ||
		    !ParseBlendFactorToken(tokens[2], &dst))
			return false;
		slot->op = op;
		slot->src = src;
		slot->dst = dst;
		slot->enabled = true;
		// Optional "alpha_op alpha_src alpha_dst" suffix configures the alpha
		// channel of the same slot.
		if (tokens.size() >= 6) {
			if (!ParseBlendOpToken(tokens[3], &slot->alphaOp) ||
			    !ParseBlendFactorToken(tokens[4], &slot->alphaSrc) ||
			    !ParseBlendFactorToken(tokens[5], &slot->alphaDst))
				return false;
		}
		return true;
	}

	static bool ParseTopologyToken(
		const std::wstring &token, DX12CustomShaderTopology *out, unsigned *patchControlPoints)
	{
		if (!out)
			return false;
		const auto t = NormalizeEnumToken(token, L"d3d11_primitive_topology_");
		if (patchControlPoints)
			*patchControlPoints = 0;
		if (t == L"point_list") { *out = DX12CustomShaderTopology::PointList; return true; }
		if (t == L"line_list") { *out = DX12CustomShaderTopology::LineList; return true; }
		if (t == L"line_strip") { *out = DX12CustomShaderTopology::LineStrip; return true; }
		if (t == L"triangle_list") { *out = DX12CustomShaderTopology::TriangleList; return true; }
		if (t == L"triangle_strip") { *out = DX12CustomShaderTopology::TriangleStrip; return true; }
		if (t == L"line_list_adj") { *out = DX12CustomShaderTopology::LineListAdj; return true; }
		if (t == L"line_strip_adj") { *out = DX12CustomShaderTopology::LineStripAdj; return true; }
		if (t == L"triangle_list_adj") { *out = DX12CustomShaderTopology::TriangleListAdj; return true; }
		if (t == L"triangle_strip_adj") { *out = DX12CustomShaderTopology::TriangleStripAdj; return true; }
		// "N_control_point_patch_list" (DX11 token table, 1..32 control
		// points): the digit run precedes a fixed 25-char suffix.
		static constexpr wchar_t kPatchSuffix[] = L"_control_point_patch_list";
		constexpr size_t kPatchSuffixLength =
			(sizeof(kPatchSuffix) / sizeof(kPatchSuffix[0])) - 1;
		if (t.size() > kPatchSuffixLength &&
		    t.compare(t.size() - kPatchSuffixLength, kPatchSuffixLength, kPatchSuffix) == 0) {
			const std::wstring digits = t.substr(0, t.size() - kPatchSuffixLength);
			if (!digits.empty() && digits.find_first_not_of(L"0123456789") == std::wstring::npos) {
				*out = DX12CustomShaderTopology::PatchList;
				if (patchControlPoints)
					*patchControlPoints = std::wcstoul(digits.c_str(), nullptr, 10);
				return true;
			}
		}
		return false;
	}

	static bool ParseColorWriteMask(const std::wstring &value, unsigned *outMask)
	{
		if (!outMask)
			return false;
		const std::wstring trimmed = MigotoIniCommandListUtils::Trim(value);
		if (trimmed.empty())
			return false;
		if (const auto hex = migoto::ReadIniHexMask(trimmed)) {
			*outMask = (*hex) & 0xFu;
			return true;
		}
		std::wstring lowered = MigotoIniCommandListUtils::ToLower(trimmed);
		for (wchar_t &ch : lowered)
			if (ch == L'|' || ch == L',' || ch == L'+')
				ch = L' ';
		const auto tokens = SplitTokens(lowered);
		if (tokens.empty())
			return false;
		unsigned mask = 0;
		for (const auto &tok : tokens) {
			if (tok == L"all" || tok == L"rgba") mask |= 0xFu;
			else if (tok == L"none" || tok == L"0") mask |= 0x0u;
			else if (tok == L"r" || tok == L"red") mask |= 0x1u;
			else if (tok == L"g" || tok == L"green") mask |= 0x2u;
			else if (tok == L"b" || tok == L"blue") mask |= 0x4u;
			else if (tok == L"a" || tok == L"alpha") mask |= 0x8u;
			else return false;
		}
		*outMask = mask;
		return true;
	}

	static bool ParseRtIndexedKey(const std::wstring &key, std::wstring_view prefix, unsigned *rtIndexOut)
	{
		if (!key.starts_with(prefix))
			return false;
		const std::wstring_view tail(key.data() + prefix.size(), key.size() - prefix.size());
		if (tail.size() == 1 && tail[0] >= L'0' && tail[0] <= L'7') {
			*rtIndexOut = static_cast<unsigned>(tail[0] - L'0');
			return true;
		}
		if (tail.size() == 3 && tail[0] == L'[' && tail[1] >= L'0' && tail[1] <= L'7' && tail[2] == L']') {
			*rtIndexOut = static_cast<unsigned>(tail[1] - L'0');
			return true;
		}
		return false;
	}

private:
	static std::wstring NormalizeEnumToken(const std::wstring &token, std::wstring_view prefix)
	{
		auto name = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(token));
		if (!prefix.empty() && name.starts_with(prefix))
			name.erase(0, prefix.size());
		return name;
	}

	static constexpr std::wstring_view ComparisonNames[]{L"never", L"less", L"equal", L"less_equal",
		L"greater", L"not_equal", L"greater_equal", L"always"};

	static std::optional<DX12CustomShaderStencilFace> ParseStencilFace(const CommandListConfig &config,
		const std::wstring &key, const std::wstring &value, const IniNumericParseContext &context)
	{
		const auto warn = [&](const wchar_t *detail) {
			if (context.warnings)
				context.warnings->push_back(config.sourcePath + L" [" + config.section + L"] " + detail +
					L" " + key + L"=" + value);
		};
		// DX11 copies into MAX_PATH, then scans four 32-character buffers.
		// A fifth token is ignored. A missing field rejects the entire face.
		if (value.size() >= MAX_PATH)
			warn(L"truncated");
		const auto tokens = SplitTokens(MigotoIniCommandListUtils::ToLower(value.substr(0, MAX_PATH - 1)));
		if (tokens.size() < 4 || std::any_of(tokens.begin(), tokens.begin() + 4,
			[](const auto &token) { return token.size() >= 32; })) {
			warn(L"invalid stencil tuple");
			return std::nullopt;
		}
		const auto index = [&](std::wstring_view token, std::wstring_view prefix, const auto &names,
			const wchar_t *message) -> std::optional<unsigned char> {
			if (token.starts_with(prefix))
				token.remove_prefix(prefix.size());
			const auto found = std::ranges::find(names, token);
			if (found == std::end(names)) {
				warn(message);
				return std::nullopt;
			}
			return static_cast<unsigned char>(found - std::begin(names));
		};
		constexpr std::wstring_view operations[]{L"keep", L"zero", L"replace", L"incr_sat",
			L"decr_sat", L"invert", L"incr", L"decr"};
		const auto comparison = index(tokens[0], L"d3d11_comparison_", ComparisonNames, L"invalid comparison");
		const auto op = [&](size_t slot, const wchar_t *message) {
			return index(tokens[slot], L"d3d11_stencil_op_", operations, message).value_or(0); // DX11 defaults to KEEP.
		};
		const auto pass = op(1, L"invalid pass operation");
		const auto depthFail = op(2, L"invalid depth-fail operation");
		const auto stencilFail = op(3, L"invalid stencil-fail operation");
		// DX11 can leave a zero comparison enum. Avoid submitting an invalid PSO.
		if (!comparison)
			return std::nullopt;
		return DX12CustomShaderStencilFace{*comparison, pass, depthFail, stencilFail};
	}

	static std::vector<std::wstring> SplitTokens(const std::wstring &text)
	{
		std::vector<std::wstring> tokens;
		size_t start = 0;
		while (start <= text.size()) {
			const size_t space = text.find_first_of(L" \t\r\n", start);
			const std::wstring token = space == std::wstring::npos ?
				text.substr(start) : text.substr(start, space - start);
			if (!token.empty())
				tokens.push_back(token);
			if (space == std::wstring::npos)
				break;
			start = space + 1;
		}
		return tokens;
	}

	// Maps a SetShader action key onto the stage-file slot. Returns true when
	// the action declared a shader file for one of the six stages.
	static bool AssignStageFile(
		const std::wstring &key, const std::wstring &value, DX12CustomShaderElementSpec *out)
	{
		std::wstring stage = MigotoIniCommandListUtils::ToLower(
			MigotoIniCommandListUtils::Trim(key));
		size_t index = DX12CustomShaderElementSpec::StageCount;
		if (stage == L"vs") index = 0;
		else if (stage == L"hs") index = 1;
		else if (stage == L"ds") index = 2;
		else if (stage == L"gs") index = 3;
		else if (stage == L"ps") index = 4;
		else if (stage == L"cs") index = 5;
		if (index >= DX12CustomShaderElementSpec::StageCount)
			return false;
		if (MigotoIniCommandListUtils::Trim(value).empty())
			return false;
		out->stageFiles[index] = MigotoIniCommandListUtils::Trim(value);
		out->hasStage[index] = true;
		return true;
	}

	static bool ParsePsAuxIndex(const std::wstring &key, size_t *outSlot)
	{
		if (!key.starts_with(L"ps_aux") || key.size() < 7 || key.size() > 8)
			return false;
		const wchar_t *tail = key.c_str() + 6;
		if (tail[0] == L'0' && tail[1] != L'\0')
			return false;
		for (const wchar_t *p = tail; *p; ++p)
			if (*p < L'0' || *p > L'9') return false;
		const unsigned long idx = std::wcstoul(tail, nullptr, 10);
		if (idx >= DX12CustomShaderElementSpec::MaxPsAuxSlots)
			return false;
		if (outSlot)
			*outSlot = static_cast<size_t>(idx);
		return true;
	}

	static bool ParsePsAuxSourceSlot(std::wstring_view raw, bool requirePsPrefix, int16_t *outSlot)
	{
		std::wstring token = MigotoIniCommandListUtils::ToLower(
			MigotoIniCommandListUtils::Trim(std::wstring(raw)));
		if (token.starts_with(L"ref ") || token.starts_with(L"ref\t")) {
			token = MigotoIniCommandListUtils::Trim(token.substr(3));
		}
		bool hasPrefix = false;
		if (token.starts_with(L"ps-t")) {
			token.erase(0, 4);
			hasPrefix = true;
		} else if (requirePsPrefix) {
			return false;
		}
		if (token.empty())
			return false;
		for (wchar_t ch : token) {
			if (ch < L'0' || ch > L'9')
				return false;
		}
		wchar_t *end = nullptr;
		const unsigned long parsed = std::wcstoul(token.c_str(), &end, 10);
		if (end == token.c_str() || *end || parsed >= 128ul)
			return false;
		if (outSlot)
			*outSlot = static_cast<int16_t>(parsed);
		return hasPrefix || !requirePsPrefix;
	}

	static bool ApplyRenderStateLine(
		const std::wstring &key, const std::wstring &value, DX12CustomShaderElementSpec *out)
	{
		std::wstring k = MigotoIniCommandListUtils::ToLower(
			MigotoIniCommandListUtils::Trim(key));
		out->stateLines.emplace_back(k, MigotoIniCommandListUtils::Trim(value));
		if (k == L"fill" || k == L"cull" || k == L"front" || k == L"alpha_to_coverage")
			return false; // BuildSpec reads the first nonempty entry.
		if (k == L"scope") {
			const auto &val = out->stateLines.back().second;
			out->callerGraphics = !_wcsicmp(val.c_str(), L"caller");
			out->inlineGraphics = !_wcsicmp(val.c_str(), L"inline");
			return out->callerGraphics || out->inlineGraphics;
		}
		if (k == L"ps_epilogue") {
			const auto &val = out->stateLines.back().second;
			if (val.empty() || !_wcsicmp(val.c_str(), L"null"))
				return false;
			out->psEpilogueFile = val;
			out->hasPsEpilogue = true;
			if (!out->inlineGraphics)
				out->callerGraphics = true;
			return true;
		}
		if (size_t slot = 0; ParsePsAuxIndex(k, &slot)) {
			const auto &val = out->stateLines.back().second;
			const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << slot);
			if (val.empty() || !_wcsicmp(val.c_str(), L"null")) {
				out->psAuxResources[slot].clear();
				out->psAuxSourceSlots[slot] = -1;
				out->psAuxMask &= static_cast<uint16_t>(~bit);
				out->psAuxClearMask |= bit;
				out->callerGraphics = true;
				return true;
			}
			int16_t srcSlot = -1;
			if (ParsePsAuxSourceSlot(val, true, &srcSlot)) {
				out->psAuxResources[slot].clear();
				out->psAuxSourceSlots[slot] = srcSlot;
			} else {
				out->psAuxResources[slot] = val;
				out->psAuxSourceSlots[slot] = -1;
			}
			out->psAuxMask |= bit;
			out->psAuxClearMask &= static_cast<uint16_t>(~bit);
			out->callerGraphics = true;
			return true;
		}
		if (k == L"ps_aux_slots") {
			const auto &val = out->stateLines.back().second;
			if (val.empty() || !_wcsicmp(val.c_str(), L"null")) {
				for (size_t s = 0; s < DX12CustomShaderElementSpec::MaxPsAuxSlots; ++s) {
					out->psAuxResources[s].clear();
					out->psAuxSourceSlots[s] = -1;
				}
				out->psAuxMask = 0;
				out->psAuxClearMask = 0xFFFFu;
				out->callerGraphics = true;
				return true;
			}
			size_t slot = 0;
			size_t pos = 0;
			bool any = false;
			while (pos < val.size() && slot < DX12CustomShaderElementSpec::MaxPsAuxSlots) {
				while (pos < val.size() && (iswspace(val[pos]) || val[pos] == L','))
					++pos;
				if (pos >= val.size())
					break;
				const size_t start = pos;
				while (pos < val.size() && val[pos] != L',')
					++pos;
				const std::wstring_view chunk(val.data() + start, pos - start);
				std::wstring trimmedChunk = MigotoIniCommandListUtils::Trim(std::wstring(chunk));
				if (trimmedChunk.empty())
					continue;
				// Handle whitespace-separated tokens inside a chunk (e.g. "72 73" or "ref ps-t72 ref ps-t73").
				size_t tpos = 0;
				while (tpos < trimmedChunk.size() && slot < DX12CustomShaderElementSpec::MaxPsAuxSlots) {
					while (tpos < trimmedChunk.size() && iswspace(trimmedChunk[tpos]))
						++tpos;
					if (tpos >= trimmedChunk.size())
						break;
					const size_t tstart = tpos;
					while (tpos < trimmedChunk.size() && !iswspace(trimmedChunk[tpos]))
						++tpos;
					std::wstring tok = trimmedChunk.substr(tstart, tpos - tstart);
					if (!_wcsicmp(tok.c_str(), L"ref") && tpos < trimmedChunk.size()) {
						while (tpos < trimmedChunk.size() && iswspace(trimmedChunk[tpos]))
							++tpos;
						const size_t nstart = tpos;
						while (tpos < trimmedChunk.size() && !iswspace(trimmedChunk[tpos]))
							++tpos;
						tok.push_back(L' ');
						tok.append(trimmedChunk, nstart, tpos - nstart);
					}
					const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << slot);
					int16_t srcSlot = -1;
					if (!_wcsicmp(tok.c_str(), L"null")) {
						out->psAuxResources[slot].clear();
						out->psAuxSourceSlots[slot] = -1;
						out->psAuxMask &= static_cast<uint16_t>(~bit);
						out->psAuxClearMask |= bit;
						any = true;
					} else if (ParsePsAuxSourceSlot(tok, false, &srcSlot)) {
						out->psAuxResources[slot].clear();
						out->psAuxSourceSlots[slot] = srcSlot;
						out->psAuxMask |= bit;
						out->psAuxClearMask &= static_cast<uint16_t>(~bit);
						any = true;
					}
					++slot;
				}
			}
			if (any) {
				out->callerGraphics = true;
				return true;
			}
			return false;
		}
		if (k.starts_with(L"write_mask[") && k.size() == 13 && k[12] == L']' &&
			k[11] >= L'0' && k[11] <= L'7') {
			const unsigned rt = k[11] - L'0';
			const auto &text = out->stateLines.back().second;
			uint8_t mask = 0;
			if (!_wcsicmp(text.c_str(), L"all")) {
				mask = 0xFu;
			} else if (!_wcsicmp(text.c_str(), L"none") || text == L"0") {
				mask = 0u;
			} else {
				wchar_t *end = nullptr;
				const unsigned long parsed = std::wcstoul(text.c_str(), &end, 0);
				if (end == text.c_str() || *end || parsed > 0xFu)
					return false;
				mask = static_cast<uint8_t>(parsed);
			}
			auto &dst = out->rtBlendSlots[rt];
			dst.writeMask = mask;
			dst.hasWriteMask = true;
			out->rtBlendOverrideMask |= (1u << rt);
			return true;
		}
		if (k.starts_with(L"root_const[") && k.size() == 13 && k[12] == L']' &&
			k[11] >= L'0' && k[11] <= L'3') {
			const unsigned idx = k[11] - L'0';
			const auto &text = out->stateLines.back().second;
			if (text.empty())
				return false;
			out->rootConstExpressions[idx] = text;
			out->rootConstMask |= static_cast<uint8_t>(1u << idx);
			return true;
		}
		if (k == L"compute_ini_params") {
			out->localComputeIniParams = !_wcsicmp(out->stateLines.back().second.c_str(), L"local");
			return out->localComputeIniParams;
		}
		if (k == L"cache_on_iniparams") {
			const auto rawVal = MigotoIniCommandListUtils::ToLower(
				MigotoIniCommandListUtils::Trim(out->stateLines.back().second));
			out->cacheOnIniParams = false;
			out->cacheIniParamRanges.clear();
			if (rawVal.empty() || rawVal == L"0" || rawVal == L"false" || rawVal == L"off" || rawVal == L"disable")
				return false;
			if (rawVal == L"auto" || rawVal == L"all" || rawVal == L"1" || rawVal == L"true" || rawVal == L"on") {
				out->cacheOnIniParams = true;
				return true;
			}
			// Optional comma/space-separated register ranges, e.g. "88-115" or "0-3, 88-115".
			std::wstring normalized = rawVal;
			for (wchar_t &ch : normalized) {
				if (ch == L',' || ch == L';')
					ch = L' ';
			}
			for (const auto &tok : SplitTokens(normalized)) {
				const size_t dash = tok.find(L'-');
				const std::wstring loStr = dash == std::wstring::npos ? tok : tok.substr(0, dash);
				const std::wstring hiStr = dash == std::wstring::npos ? loStr : tok.substr(dash + 1);
				if (loStr.empty() || hiStr.empty() || !iswdigit(loStr[0]) || !iswdigit(hiStr[0])) {
					out->cacheIniParamRanges.clear();
					return false;
				}
				wchar_t *endA = nullptr;
				wchar_t *endB = nullptr;
				const unsigned long lo = std::wcstoul(loStr.c_str(), &endA, 10);
				const unsigned long hi = std::wcstoul(hiStr.c_str(), &endB, 10);
				if (!endA || *endA != L'\0' || !endB || *endB != L'\0') {
					out->cacheIniParamRanges.clear();
					return false;
				}
				if (lo <= hi && hi < 4096ul) {
					out->cacheIniParamRanges.emplace_back(
						static_cast<uint16_t>(lo), static_cast<uint16_t>(hi));
				}
			}
			out->cacheOnIniParams = !out->cacheIniParamRanges.empty();
			return out->cacheOnIniParams;
		}
		if (k == L"compute_native_inputs" || k == L"compute_recording_context" || k == L"compute_shared_uavs")
			return !out->stateLines.back().second.empty();
		if (k.starts_with(L"blend_factor[") && k.size() == 15 && k[14] == L']' &&
			k[13] >= L'0' && k[13] <= L'3') {
			const auto &text = out->stateLines.back().second;
			wchar_t *end = nullptr;
			const float factor = std::wcstof(text.c_str(), &end);
			if (end != text.c_str() && !*end && std::isfinite(factor)) {
				const unsigned component = k[13] - L'0';
				out->blendFactor[component] = factor;
				out->blendFactorMask |= 1u << component;
			}
			// Dynamic expressions (e.g. blend_factor[0] = $ttl_alpha) are evaluated
			// at draw time by DX12CommandListExecutor::ApplyDynamicBlendFactorRenderState.
			return !text.empty();
		}

		if (k == L"blend") {
			DX12CustomShaderBlendSlot slot;
			bool disabled = false;
			if (!ParseBlendLine(value, &slot, &disabled))
				return false;
			out->blendDisabled = disabled;
			if (out->blendSlots.empty()) {
				slot.hasBlend = true;
				slot.disabled = disabled;
				out->blendSlots.emplace_back(slot);
			} else {
				auto &dst = out->blendSlots[0];
				dst.op = slot.op;
				dst.src = slot.src;
				dst.dst = slot.dst;
				if (!dst.hasAlpha && slot.enabled) {
					dst.alphaOp = slot.alphaOp;
					dst.alphaSrc = slot.alphaSrc;
					dst.alphaDst = slot.alphaDst;
				}
				dst.enabled = !disabled;
				dst.disabled = disabled;
				dst.hasBlend = true;
			}
			out->hasBlend = true;
			return true;
		}
		unsigned rtIdx = 0;
		if (ParseRtIndexedKey(k, L"blend", &rtIdx)) {
			DX12CustomShaderBlendSlot parsed;
			bool disabled = false;
			if (!ParseBlendLine(value, &parsed, &disabled))
				return false;
			auto &dst = out->rtBlendSlots[rtIdx];
			dst.op = parsed.op;
			dst.src = parsed.src;
			dst.dst = parsed.dst;
			if (!dst.hasAlpha && parsed.enabled) {
				dst.alphaOp = parsed.alphaOp;
				dst.alphaSrc = parsed.alphaSrc;
				dst.alphaDst = parsed.alphaDst;
			}
			dst.enabled = !disabled;
			dst.disabled = disabled;
			dst.hasBlend = true;
			out->rtBlendOverrideMask |= (1u << rtIdx);
			return true;
		}
		if (k == L"alpha") {
			DX12CustomShaderBlendSlot slot;
			bool disabled = false;
			if (!ParseBlendLine(value, &slot, &disabled) || disabled)
				return false;
			if (out->blendSlots.empty()) {
				DX12CustomShaderBlendSlot defSlot;
				defSlot.enabled = true;
				out->blendSlots.emplace_back(defSlot);
			}
			out->blendSlots[0].alphaOp = slot.op;
			out->blendSlots[0].alphaSrc = slot.src;
			out->blendSlots[0].alphaDst = slot.dst;
			out->blendSlots[0].hasAlpha = true;
			out->hasAlphaBlend = true;
			return true;
		}
		if (ParseRtIndexedKey(k, L"alpha", &rtIdx)) {
			DX12CustomShaderBlendSlot parsed;
			bool disabled = false;
			if (!ParseBlendLine(value, &parsed, &disabled) || disabled)
				return false;
			auto &dst = out->rtBlendSlots[rtIdx];
			dst.alphaOp = parsed.op;
			dst.alphaSrc = parsed.src;
			dst.alphaDst = parsed.dst;
			dst.hasAlpha = true;
			if (!dst.hasBlend)
				dst.enabled = true;
			out->rtBlendOverrideMask |= (1u << rtIdx);
			return true;
		}
		if (k == L"mask") {
			unsigned writeMask = 0xFu;
			if (!ParseColorWriteMask(value, &writeMask))
				return false;
			out->allWriteMask = writeMask;
			if (!out->blendSlots.empty()) {
				out->blendSlots[0].writeMask = writeMask;
				out->blendSlots[0].hasWriteMask = true;
			}
			return true;
		}
		if (ParseRtIndexedKey(k, L"mask", &rtIdx)) {
			unsigned writeMask = 0xFu;
			if (!ParseColorWriteMask(value, &writeMask))
				return false;
			auto &dst = out->rtBlendSlots[rtIdx];
			dst.writeMask = writeMask;
			dst.hasWriteMask = true;
			out->rtBlendOverrideMask |= (1u << rtIdx);
			return true;
		}
		if (k == L"topology") {
			out->hasTopology = ParseTopologyToken(value, &out->topology, &out->patchControlPoints);
			return out->hasTopology;
		}
		if (k == L"od" || (k.size() == 2 && k[0] == L'o' && k[1] >= L'0' && k[1] <= L'7')) {
			// Render target assignment/copy directive. It is still executed
			// as a SetRenderState action at runtime; the spec only records
			// that the element targets the back buffer so the draw path can
			// prepare a bb RTV.
			std::wstring v = MigotoIniCommandListUtils::ToLower(
				MigotoIniCommandListUtils::Trim(value));
			if (v.find(L"bb") != std::wstring::npos)
				out->hasBackbufferTarget = true;
			out->hasOutputAssignment = true;
			return true;
		}
		// Other state keys (depth/stencil/sampler/blend[n]...) are stored in
		// stateLines verbatim for the executor to interpret; the spec does
		// not treat unknown-but-render-state lines as failures.
		return true;
	}
};

} // namespace Bunny

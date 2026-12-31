#include "DX12ModRuntimeInternal.h"
#include "DX12DerivedRootSignature.h"
#include "DX12ShaderFixFiles.h"
#include "DX12ShaderFixIndex.h"
#include <bit>

namespace {
constexpr size_t computeStage = DX12GraphicsShaderFields.size();

HRESULT CreatePipeline(const DX12StoredPso &source, DX12BinaryPipeline &result)
{
	result.pipeline.Reset();
	result.augmentedRootSignature.Reset();
	result.iniParamsRootParam = UINT_MAX;
	result.iniParamsTableSlot = -1;
	result.iniParamsIsBuffer = false;
	result.iniParamsIsRootCbv = false;
	const int configuredIniParams = gConfiguredIniParamsRegister.load(std::memory_order_relaxed);
	if (source.kind == DX12PsoKind::Compute) {
		const auto &shader = result.shaders[computeStage];
		if (!shader || shader->bytes.empty())
			return S_OK;
		auto desc = source.computeDesc;
		desc.CS = {shader->bytes.data(), shader->bytes.size()};
		desc.CachedPSO = {};
		UINT detectedReg = 0;
		bool isBuf = false;
		bool isRootCbv = false;
		if (DX12ShaderDetectIniParams(desc.CS.pShaderBytecode, desc.CS.BytecodeLength,
				configuredIniParams, &detectedReg, &isBuf, &isRootCbv)) {
			DX12AugmentedRootResult augmented;
			if (DX12AugmentRootSignature(source.device, desc.NodeMask, desc.pRootSignature,
					false, static_cast<int>(detectedReg), true, isBuf, true, augmented,
					false, 0, false, false, isRootCbv)) {
				desc.pRootSignature = augmented.rootSignature.Get();
				result.augmentedRootSignature = augmented.rootSignature;
				result.iniParamsRootParam = augmented.iniParamsRootParam;
				result.iniParamsTableSlot = augmented.iniParamsTableSlot;
				result.iniParamsIsBuffer = augmented.iniParamsIsBuffer;
				result.iniParamsIsRootCbv = augmented.iniParamsIsRootCbv;
			}
		}
		HRESULT hr = DX12DeviceHooks::CreateComputePipelineStateOriginal(source.device, &desc, IID_PPV_ARGS(&result.pipeline));
		if (FAILED(hr) && result.augmentedRootSignature) {
			result.augmentedRootSignature.Reset();
			result.iniParamsRootParam = UINT_MAX;
			result.iniParamsTableSlot = -1;
			result.iniParamsIsBuffer = false;
			result.iniParamsIsRootCbv = false;
			desc.pRootSignature = source.computeDesc.pRootSignature;
			hr = DX12DeviceHooks::CreateComputePipelineStateOriginal(source.device, &desc, IID_PPV_ARGS(&result.pipeline));
		}
		return hr;
	}
	if (std::none_of(result.shaders.begin(), result.shaders.end(),
			[](const auto &stage) { return stage && !stage->bytes.empty(); }))
		return S_OK;
	auto desc = source.graphicsDesc;
	result.ApplyGraphicsShaders(desc);
	desc.CachedPSO = {};
	UINT detectedReg = 0;
	bool isBuf = false;
	bool isRootCbv = false;
	bool wantsIniParams = false;
	for (size_t i = 0; i < DX12GraphicsShaderFields.size(); ++i) {
		const auto &bc = desc.*DX12GraphicsShaderFields[i].bytecode;
		UINT stageReg = 0;
		bool stageIsBuf = false;
		bool stageIsRootCbv = false;
		if (bc.pShaderBytecode && bc.BytecodeLength &&
			DX12ShaderDetectIniParams(bc.pShaderBytecode, bc.BytecodeLength, configuredIniParams,
				&stageReg, &stageIsBuf, &stageIsRootCbv)) {
			if (!wantsIniParams || (isBuf && !stageIsBuf)) {
				detectedReg = stageReg;
				isBuf = stageIsBuf;
				isRootCbv = stageIsRootCbv;
				wantsIniParams = true;
			}
		}
	}
	if (wantsIniParams) {
		DX12AugmentedRootResult augmented;
		if (DX12AugmentRootSignature(source.device, desc.NodeMask, desc.pRootSignature,
				false, static_cast<int>(detectedReg), true, isBuf, false, augmented,
				false, 0, false, false, isRootCbv)) {
			desc.pRootSignature = augmented.rootSignature.Get();
			result.augmentedRootSignature = augmented.rootSignature;
			result.iniParamsRootParam = augmented.iniParamsRootParam;
			result.iniParamsTableSlot = augmented.iniParamsTableSlot;
			result.iniParamsIsBuffer = augmented.iniParamsIsBuffer;
			result.iniParamsIsRootCbv = augmented.iniParamsIsRootCbv;
		}
	}
	HRESULT hr = DX12CreateDerivedGraphicsPipeline(source, desc, result.pipeline.GetAddressOf());
	if (FAILED(hr) && result.augmentedRootSignature) {
		result.augmentedRootSignature.Reset();
		result.iniParamsRootParam = UINT_MAX;
		result.iniParamsTableSlot = -1;
		result.iniParamsIsBuffer = false;
		result.iniParamsIsRootCbv = false;
		desc.pRootSignature = source.graphicsDesc.pRootSignature;
		hr = DX12CreateDerivedGraphicsPipeline(source, desc, result.pipeline.GetAddressOf());
	}
	return hr;
}

bool IncompatiblePipeline(HRESULT hr)
{
	return hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED;
}

using FixedShader = DX12FixedShaderStages::value_type;

bool SameBytecode(const FixedShader &a, const FixedShader &b)
{
	if (a == b)
		return true;
	if (a && b)
		return a->bytes == b->bytes;
	return a ? a->bytes.empty() : b->bytes.empty();
}

// An accepted file identical to the game bytecode has an empty byte vector.
// Preserve its reload history without testing the same native pipeline twice.
unsigned ChangedStages(const DX12FixedShaderStages &desired, const DX12FixedShaderStages &base)
{
	unsigned mask = 0;
	for (size_t i = 0; i < desired.size(); ++i) {
		const auto &a = desired[i];
		const auto &b = base[i];
		if (!SameBytecode(a, b))
			mask |= 1u << i;
	}
	return mask;
}

void SelectStages(const DX12FixedShaderStages &desired, const DX12FixedShaderStages &base,
	unsigned useBase, DX12FixedShaderStages &result)
{
	for (size_t i = 0; i < result.size(); ++i)
		result[i] = useBase & (1u << i) ? base[i] : desired[i];
}

// Only reached after a native validation failure. Test larger sets first:
// adjacent stages may change their interface and only link when tried together.
// The game has at most five replaceable graphics stages or one compute stage.
bool RecoverStages(const DX12StoredPso &source, const DX12FixedShaderStages &desired,
	const DX12BinaryPipeline &base, bool fullAlreadyRejected, DX12BinaryPipeline &result)
{
	const unsigned changed = ChangedStages(desired, base.shaders);
	const int firstCount = std::popcount(changed) - (fullAlreadyRejected ? 1 : 0);
	for (int count = firstCount; count > 0; --count) {
		for (unsigned keep = changed; keep; keep = (keep - 1) & changed) {
			if (std::popcount(keep) != count)
				continue;
			SelectStages(desired, base.shaders, changed & ~keep, result.shaders);
			const auto hr = CreatePipeline(source, result);
			if (SUCCEEDED(hr))
				return true;
			if (!IncompatiblePipeline(hr))
				return false;
		}
	}
	SelectStages(desired, base.shaders, changed, result.shaders);
	result.pipeline = base.pipeline;
	return true;
}

// An explicit file and a regex can both change a stage interface. Rank whole
// pipeline combinations so a replacement can link with its new adjacent stage.
struct PipelineChoice {
	DX12FixedShaderStages stages{};
	std::array<unsigned, 3> counts{}; // current explicit files, previous files, regex patches
};

bool RecoverWithRegex(const DX12StoredPso &source, const DX12PipelineShaderFiles &files,
	const DX12FixedShaderStages &desired, const DX12FixedShaderStages &previous,
	const DX12BinaryPipeline *history, DX12BinaryPipeline &result)
{
	std::vector<PipelineChoice> choices(1);
	for (size_t i = 0; i < desired.size(); ++i) {
		if (!desired[i])
			continue;
		const std::array<FixedShader, 4> alternatives{
			desired[i]->FromRegex() ? nullptr : desired[i], previous[i], files[i].regexPatch, nullptr};
		std::vector<PipelineChoice> next;
		for (size_t rank = 0; rank < alternatives.size(); ++rank) {
			const auto &stage = alternatives[rank];
			if (!stage && rank != alternatives.size() - 1)
				continue;
			if (std::any_of(alternatives.begin(), alternatives.begin() + rank,
				[&](const auto &prior) { return prior && SameBytecode(prior, stage); }))
				continue;
			for (const auto &choice : choices) {
				auto &added = next.emplace_back(choice);
				added.stages[i] = stage;
				if (stage)
					++added.counts[rank];
			}
		}
		choices.swap(next);
	}
	std::stable_sort(choices.begin(), choices.end(),
		[](const auto &a, const auto &b) { return a.counts > b.counts; });
	for (const auto &choice : choices) {
		if (choice.stages == desired)
			continue; // The driver already rejected this exact combination.
		result.shaders = choice.stages;
		if (history && history->pipeline && ChangedStages(choice.stages, history->shaders) == 0) {
			result.pipeline = history->pipeline;
			return true;
		}
		const auto hr = CreatePipeline(source, result);
		if (SUCCEEDED(hr))
			return true;
		if (!IncompatiblePipeline(hr))
			return false;
	}
	return false;
}
}

DX12ShaderFixResolution DX12CreateShaderFixPipeline(const DX12StoredPso &source, const DX12PipelineShaderFiles &files,
	const DX12ShaderFixOptions &options, const DX12BinaryPipeline *history, DX12BinaryPipeline &result, std::wstring &warning)
{
	for (size_t i = 0; i < files.size(); ++i) {
		if (files[i].stem.empty() && !files[i].regexPatch)
			continue;
		const auto &original = i == computeStage ? source.computeDesc.CS :
			source.graphicsDesc.*DX12GraphicsShaderFields[i].bytecode;
		if (!DX12ReadShaderFix(files[i], options, original, result.shaders[i]))
			return DX12ShaderFixResolution::Retry;
		if (!result.shaders[i])
			result.shaders[i] = files[i].regexPatch;
	}
	const auto hr = CreatePipeline(source, result);
	if (SUCCEEDED(hr))
		return DX12ShaderFixResolution::Ready;

	const auto desired = result.shaders;
	DX12FixedShaderStages previous{};
	bool hasRegexAlternative = false;
	for (size_t i = 0; i < files.size(); ++i) {
		if (desired[i] && !desired[i]->FromRegex()) {
			previous[i] = files[i].previous;
			hasRegexAlternative |= bool(files[i].regexPatch);
		}
	}
	const bool reuseNative = history && history->pipeline && ChangedStages(previous, history->shaders) == 0;
	const auto retry = reuseNative ? DX12ShaderFixResolution::RetryWithPrevious : DX12ShaderFixResolution::Retry;
	if (!IncompatiblePipeline(hr))
		return retry;

	DX12BinaryPipeline game;
	if (hasRegexAlternative) {
		if (!RecoverWithRegex(source, files, desired, previous, history, result))
			return retry;
	} else if (!reuseNative && ChangedStages(desired, previous) == 0) {
		if (!RecoverStages(source, desired, game, true, result))
			return retry;
	} else {
		// Deleting a linked partner can make the remaining historical stages
		// incompatible. Validate their combination before using it for rollback.
		DX12BinaryPipeline base;
		if (reuseNative) {
			base.shaders = previous;
			base.pipeline = history->pipeline;
		} else if (!RecoverStages(source, previous, game, false, base))
			return retry;
		if (!RecoverStages(source, desired, base, true, result))
			return retry;
	}

	wchar_t reason[64];
	swprintf_s(reason, L"ShaderFixes pipeline rejected (0x%08lx):", static_cast<unsigned long>(hr));
	warning = reason;
	const auto reverted = ChangedStages(desired, result.shaders);
	for (size_t i = 0; i < files.size(); ++i) {
		if (reverted & (1u << i)) {
			if (desired[i] && desired[i]->FromRegex()) {
				wchar_t name[48];
				swprintf_s(name, L" ShaderRegex %016llx-%ls", files[i].hash, DX12ShaderFixIndex::StageName(i));
				warning += name;
			} else
				warning += L" " + std::filesystem::path(files[i].stem).filename().wstring();
			if (result.shaders[i] && result.shaders[i]->FromRegex())
				warning += L" (ShaderRegex)";
			else
				warning += result.shaders[i] ? L" (previous)" : L" (game)";
		}
	}
	return DX12ShaderFixResolution::Ready;
}

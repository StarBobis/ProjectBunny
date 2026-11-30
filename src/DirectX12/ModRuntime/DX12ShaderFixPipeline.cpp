#include "DX12ModRuntimeInternal.h"
#include "DX12ShaderFixFiles.h"
#include "DX12ShaderFixIndex.h"
#include <bit>

namespace {
constexpr size_t computeStage = DX12GraphicsShaderFields.size();

HRESULT CreatePipeline(const DX12StoredPso &source, DX12BinaryPipeline &result)
{
	result.pipeline.Reset();
	if (source.kind == DX12PsoKind::Compute) {
		const auto &shader = result.shaders[computeStage];
		if (!shader || shader->bytes.empty())
			return S_OK;
		auto desc = source.computeDesc;
		desc.CS = {shader->bytes.data(), shader->bytes.size()};
		desc.CachedPSO = {};
		return DX12DeviceHooks::CreateComputePipelineStateOriginal(source.device, &desc, IID_PPV_ARGS(&result.pipeline));
	}
	if (std::none_of(result.shaders.begin(), result.shaders.end(),
			[](const auto &stage) { return stage && !stage->bytes.empty(); }))
		return S_OK;
	auto desc = source.graphicsDesc;
	result.ApplyGraphicsShaders(desc);
	desc.CachedPSO = {};
	return DX12CreateDerivedGraphicsPipeline(source, desc, result.pipeline.GetAddressOf());
}

bool IncompatiblePipeline(HRESULT hr)
{
	return hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED;
}

// An accepted file identical to the game bytecode has an empty byte vector.
// Preserve its reload history without testing the same native pipeline twice.
unsigned ChangedStages(const DX12FixedShaderStages &desired, const DX12FixedShaderStages &base)
{
	unsigned mask = 0;
	for (size_t i = 0; i < desired.size(); ++i) {
		const auto &a = desired[i];
		const auto &b = base[i];
		if (a == b)
			continue;
		const bool different = a && b ? a->bytes != b->bytes :
			(a && !a->bytes.empty()) || (b && !b->bytes.empty());
		if (different)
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
	for (size_t i = 0; i < files.size(); ++i) {
		if (desired[i] && !desired[i]->fromRegex)
			previous[i] = files[i].previous;
	}
	const bool reuseNative = history && history->pipeline && ChangedStages(previous, history->shaders) == 0;
	const auto retry = reuseNative ? DX12ShaderFixResolution::RetryWithPrevious : DX12ShaderFixResolution::Retry;
	if (!IncompatiblePipeline(hr))
		return retry;

	DX12BinaryPipeline game;
	if (!reuseNative && ChangedStages(desired, previous) == 0) {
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
			if (desired[i] && desired[i]->fromRegex) {
				wchar_t name[48];
				swprintf_s(name, L" ShaderRegex %016llx-%ls", files[i].hash, DX12ShaderFixIndex::StageName(i));
				warning += name;
			} else
				warning += L" " + std::filesystem::path(files[i].stem).filename().wstring();
			warning += result.shaders[i] && !result.shaders[i]->bytes.empty() ? L" (previous)" : L" (game)";
		}
	}
	return DX12ShaderFixResolution::Ready;
}

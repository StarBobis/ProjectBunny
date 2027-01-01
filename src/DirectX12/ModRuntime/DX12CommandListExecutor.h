#pragma once

#include "DX12CustomCompute.h"
#include "DX12DHashGpu.h"
#include "DX12DirectDrawSrv.h"
#include "../Core/Models/DX12ShaderStageAccess.h"

// Mod command-list execution: run a [CommandList] section's actions against the
// game's command list, resolving texture-override targets as it goes.
//
// This used to be a fragment spliced into ModRuntime/DX12ModRuntimeInternal.h
// at a fixed line, which meant it could only see the declarations that happened
// to precede that line. It now carries its own includes and can be read on its
// own.
#include "../Config/DX12Config.h"
#include "../DX12Core.h"
// The draw-pre filter caches values of type DX12TextureOverrideMatch, which the
// Runtime layer owns. This header is a mod-runtime/hook consumer, so reaching
// that layer is fine here; a Core header must not do the same.
#include "../Runtime/DX12ExecuteIndirectRuntime.h"
#include "DX12CustomShaderElementState.h"
#include "DX12CustomShaderRegisters.h"
#include "DX12DerivedRootSignature.h"
#include "DX12DrawSrvReplacementUtils.h"
#include "DX12DrawTextureCaptureUtils.h"
#include "DX12TextureOverrideMatching.h"

#include <algorithm>
#include <bit>
#include <string>
#include <unordered_set>
#include <vector>


// Entry points of this module, defined in DX12CommandListExecutor.cpp. They are
// declared here rather than in the mod-runtime internal header, so this header
// names its own interface instead of depending on its splice position.
void DX12DumpNamedResource(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, const Bunny::CommandListAction &action,
	MigotoCommandVmUtils::State *vm = nullptr, const DX12ThisTargetInfo *thisInfo = nullptr);

void DX12StoreBufferFloat(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, MigotoCommandVmUtils::State &vm,
	const Bunny::CommandListAction &action, const DX12ThisTargetInfo *thisInfo = nullptr,
	const DX12DispatchSlotMap *computeResources = nullptr, const DX12IaHashState *localIa = nullptr,
	const DX12ModIaReplacement::StreamOutputOverrideState *localSo = nullptr);

bool DX12ClearCommandTarget(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListAction &action, MigotoCommandVmUtils::State &vm,
	DX12CustomComputeSession &session, UINT64 generation,
	const DX12ModIaReplacement::OutputOverrideState *activeOutputOverride = nullptr,
	const DX12DispatchSlotMap *activeComputeResources = nullptr,
	const DX12ThisTargetInfo *thisInfo = nullptr,
	const DX12ModIaReplacement *activeReplacement = nullptr,
	const DX12ModIaReplacement::StreamOutputOverrideState *activeSoOverride = nullptr);

bool DX12LookupNamedBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session, DX12ComputeBufferSnapshot &outSnapshot);

void DX12ApplyFilterReferenceAction(
	const std::wstring &destName, const std::wstring &srcName, const std::wstring &iniNamespace);
bool DX12ResolveTextureMatchMetadata(
	const Bunny::TextureMatchCommand &tm, const std::wstring &iniNamespace,
	MigotoCommandVmUtils::State &vm, UINT64 generation, Bunny::ResourceFilterMetadata &outMeta);
bool DX12CollectDeclaredPixelSrvSlots(
	ID3D12GraphicsCommandList *list, uint64_t psHash, std::array<bool, 128> &outDeclared,
	bool *outFromReflection = nullptr);
bool DX12SnapshotObservedPixelSrv(
	ID3D12GraphicsCommandList *list, UINT slot, DX12TextureMatchSlotSnapshot &outSnapshot);

float DX12ReadBoundShaderFilter(ID3D12GraphicsCommandList *commandList, size_t stage);
float DX12ReadBoundShaderReflection(
	ID3D12GraphicsCommandList *commandList,
	Bunny::CommandListShaderStage stage,
	migoto::ShaderReflectionProperty property,
	int slot);

void DX12ResetPoolPerFrameLimits(const std::wstring &scopedPool, const std::wstring &fallbackPool);

bool DX12IsGeneralResourcePool(const Bunny::TexturePoolOperand &operand, UINT64 generation);

bool DX12ResolveGeneralPoolSlotName(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
	MigotoCommandVmUtils::State &vm, UINT64 generation, bool write, bool useRingIndex,
	std::wstring &outSlotResourceName, std::shared_ptr<Bunny::CommandFrameLimit> *outSlotLimit = nullptr);

bool DX12ResolveGeneralPoolRangeNames(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
	MigotoCommandVmUtils::State &vm, UINT64 generation, bool write,
	std::vector<std::wstring> &outSlotResourceNames,
	std::vector<std::shared_ptr<Bunny::CommandFrameLimit>> *outSlotLimits = nullptr,
	std::vector<size_t> *outPhysicalSlots = nullptr);

bool DX12ResolveFilePoolSingleForDump(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, MigotoCommandVmUtils::State &vm, UINT64 generation,
	std::shared_ptr<const DX12TextureView> &outView);

bool DX12ResolveFilePoolRangeForDump(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, MigotoCommandVmUtils::State &vm, UINT64 generation,
	std::vector<std::shared_ptr<const DX12TextureView>> &outViews,
	std::vector<size_t> *outPhysicalSlots = nullptr);

bool AppendResourceViewsForCommandList(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12IaHashState &iaState,
	const std::wstring &indexResource,
	const std::vector<DX12CompiledVertexResourceBinding> &vertexResources,
	DX12ModIaReplacement *replacement, const DX12CustomComputeSession *computeSession = nullptr);

bool ApplyPendingResourceViewsForCommandList(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12IaHashState &iaState,
	const std::vector<DX12PendingResourceViewRequest> &requests,
	DX12ModIaReplacement *replacement);

bool RunNamedCommandList(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	const std::wstring &name,
	DX12ModIaReplacement *replacement,
	std::vector<DX12PendingResourceViewRequest> *pendingResourceViews);

// Canonical native layout values in descriptor order. Empty means the game's layout.
using DX12CallerInputLayout = std::vector<std::pair<DXGI_FORMAT, UINT>>;

float DX12ReadBoundInputLayoutElement(
	ID3D12GraphicsCommandList *commandList,
	const DX12CallerInputLayout *activeLayout,
	const std::vector<migoto::InputLayoutElementOverride> *pending,
	unsigned vbSlot,
	std::wstring_view semantic,
	unsigned semanticIndex,
	bool isOffset);

void DX12UpdateCallerInputLayout(ID3D12PipelineState *pipeline, const DX12BinaryPipeline *binary,
	const std::vector<migoto::InputLayoutElementOverride> &pending, DX12CallerInputLayout &active,
	Microsoft::WRL::ComPtr<ID3D12PipelineState> &activePipeline);

struct DX12CallerTargetKey {
	bool hasRenderTargets = false;
	UINT numRenderTargets = 0;
	std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvFormats{};
	bool hasDepthTarget = false;
	DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
	bool hasStreamOutput = false;
	uint8_t revertStageMask = 0;

	auto operator<=>(const DX12CallerTargetKey &) const = default;
	bool Any() const { return hasRenderTargets || hasDepthTarget || hasStreamOutput || revertStageMask != 0; }
};

struct DX12CallerPipelineEntry {
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
	UINT iniParamsRootParam = UINT_MAX;
	int iniParamsTableSlot = -1;
	UINT auxSrvRootParam = UINT_MAX;
	UINT auxSrvCount = 0;
	bool iniParamsIsBuffer = false;
	bool iniParamsIsRootCbv = false;
	bool hasSamplerTableOverride = false;
	uint8_t samplerOverrideMode = 0;
	bool sampler0IsComparison = false;
};

DX12CallerPipelineEntry DX12ResolveCallerGraphicsPipelineFull(
	ID3D12PipelineState *pipeline, const DX12BinaryPipeline *binary,
	const std::vector<const Bunny::DX12CustomShaderElementSpec *> &states,
	const DX12CallerInputLayout &layout, const DX12CallerTargetKey *targetOverride = nullptr,
	UINT64 expectedGeneration = 0);

Microsoft::WRL::ComPtr<ID3D12PipelineState> DX12ResolveCallerGraphicsPipeline(
	ID3D12PipelineState *pipeline, const DX12BinaryPipeline *binary,
	const std::vector<const Bunny::DX12CustomShaderElementSpec *> &states,
	const DX12CallerInputLayout &layout, UINT64 expectedGeneration = 0);

// Look up one vertex-buffer slot in a recorded IA state. Defined in
// DX12TextureOverrideMatching.cpp; declared here because the executor resolves
// per-slot strides through it.
const DX12IaBufferHash *FindIaVertexSlot(
	const DX12IaHashState &iaState, uint32_t slot);


inline bool ApplyDx12CommandVmAction(MigotoCommandVmUtils::State &vm,
	const Bunny::CommandListAction &action, bool includePost,
	const Bunny::CommandFrameLimits *frameLimits = nullptr, std::optional<UINT64> generation = {})
{
	switch (action.kind) {
	case Bunny::CommandListActionKind::AnalyseOptions:
		if (vm.Active())
			DX12AnalysisOptions::Call::Trigger(action.args[0]);
		return true;
	case Bunny::CommandListActionKind::SignalPreset:
		if (vm.Active() && action.presetCommand)
			action.presetCommand->Run();
		return true;
	case Bunny::CommandListActionKind::ResetPerFrameLimit:
		if (vm.Active()) {
			if (action.commandList.starts_with(L"pool")) {
				DX12ResetPoolPerFrameLimits(action.commandList, action.value);
			} else if (auto *limit = Bunny::FindCommandFrameLimit(frameLimits, action.commandList, &action.value)) {
				limit->Reset();
			}
		}
		return true;
	case Bunny::CommandListActionKind::ControlFlow: {
		DX12_PROF_STAGE_SCOPE(ModVmEvaluateBranch);
		vm.ApplyControlFlow(action.rawLine.empty() ? action.key : action.rawLine, action.iniNamespace);
		return true;
	}
	case Bunny::CommandListActionKind::VariableAssignment:
		if (vm.Active()) {
			DX12_PROF_STAGE_SCOPE(ModVmAssignVariable);
			vm.Assign(action.key, action.value, action.iniNamespace);
		}
		return true;
	case Bunny::CommandListActionKind::PostVariableAssignment:
		if (includePost && vm.Active())
			vm.QueuePostAssign(action.key, action.value, action.iniNamespace, generation);
		return true;
	case Bunny::CommandListActionKind::LocalVariableAssignment:
		if (vm.Active()) {
			DX12_PROF_STAGE_SCOPE(ModVmAssignVariable);
			vm.DeclareLocal(action.key, action.value, action.iniNamespace);
		}
		return true;
	case Bunny::CommandListActionKind::SetShaderConstant:
		if (vm.Active())
			vm.AssignSymbol(action.key, action.value, action.iniNamespace);
		return true;
	case Bunny::CommandListActionKind::SetCommandListProxy:
		if (vm.Active()) {
			if (!Bunny::DX12CommandListProxyStore::Instance().Set(action.commandList, action.resource) &&
				!action.commandList.empty()) {
				DX12OverlayStatusState::SetWarning(
					(L"Cyclic command list reference rejected: " + action.commandList + L" = " + action.resource).c_str());
			}
		}
		return true;
	case Bunny::CommandListActionKind::SetFilterReference:
		if (vm.Active())
			DX12ApplyFilterReferenceAction(action.key, action.resource, action.iniNamespace);
		return true;
	default:
		return false;
	}
}

struct DX12FastDrawVarMemoEntry
{
	std::uint64_t fastRevision = 0;
	size_t slot = 0;
	std::wstring text;
	std::wstring iniNamespace;
};

inline bool ResolveDx12CommandArguments(MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action,
	std::array<uint32_t, 5> &args)
{
	args = std::to_array(action.args);
	static constexpr size_t kFastDrawVarMemoSlots = 32;
	static thread_local std::array<DX12FastDrawVarMemoEntry, kFastDrawVarMemoSlots> tlsDrawVarMemo;

	const bool noLocals = vm.localScopes.empty() && !vm.initializing;
	const auto *ft = noLocals ? MigotoCommandVmUtils::GetThreadFastTable() : nullptr;
	std::optional<MigotoCommandVmUtils::ExpressionContext> lazyContext;
	auto getContext = [&]() -> const MigotoCommandVmUtils::ExpressionContext & {
		if (!lazyContext)
			lazyContext.emplace(vm.Context(action.iniNamespace));
		return *lazyContext;
	};

	for (const auto &[index, text] : action.drawExpressions) {
		double value = 0.0;
		bool ok = true;
		if (text.size() > 1 && text.front() == L'$' && text.find(L'[') == std::wstring::npos &&
			migoto::VariableTokenEnd(text, 1, true) == text.size() &&
			std::none_of(text.begin(), text.end(), [](wchar_t c) { return c >= L'A' && c <= L'Z'; })) {
			bool resolvedFast = false;
			if (ft) {
				uint64_t h = 14695981039346656037ull;
				for (wchar_t ch : text) {
					h ^= static_cast<uint64_t>(ch);
					h *= 1099511628211ull;
				}
				for (wchar_t ch : action.iniNamespace) {
					h ^= static_cast<uint64_t>(ch);
					h *= 1099511628211ull;
				}
				const size_t memoIdx = static_cast<size_t>((h ^ (h >> 32)) & (kFastDrawVarMemoSlots - 1));
				auto &memo = tlsDrawVarMemo[memoIdx];
				if (memo.fastRevision == ft->revision &&
					memo.slot < ft->count &&
					memo.text == text &&
					memo.iniNamespace == action.iniNamespace) {
					value = std::trunc(ft->values[memo.slot].load(std::memory_order_relaxed));
					resolvedFast = true;
				} else {
					MigotoCommandVmUtils::CachedGlobalSlot tempSlot{};
					const size_t slotIdx = MigotoCommandVmUtils::ResolveFastSlot(
						*ft, text, action.iniNamespace, nullptr, tempSlot);
					if (slotIdx < ft->count) {
						memo.fastRevision = ft->revision;
						memo.slot = slotIdx;
						memo.text = text;
						memo.iniNamespace = action.iniNamespace;
						value = std::trunc(ft->values[slotIdx].load(std::memory_order_relaxed));
						resolvedFast = true;
					}
				}
			}
			if (!resolvedFast)
				value = std::trunc(MigotoCommandVmUtils::ReadPreparedUserVariable(getContext(), text, nullptr));
		} else {
			using Parser = MigotoCommandVmUtils::ExpressionParser;
			Parser parser(text, getContext(), Parser::Mode::Validated);
			value = std::trunc(parser.Parse());
			ok = parser.ok;
		}
		const bool baseVertex = action.IsBaseVertexArgument(index, action.argCount);
		if (!ok || !std::isfinite(value) || value < (baseVertex ? INT32_MIN : 0) ||
			value > (baseVertex ? static_cast<double>(INT32_MAX) : UINT32_MAX))
			return false;
		args[index] = static_cast<uint32_t>(static_cast<int64_t>(value));
	}
	return true;
}

inline bool ResolveDx12Draw(MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action, DX12ModIaReplacement::DrawCall &draw)
{
	if (action.drawExpressions.empty()) {
		draw = DX12ModIaReplacement::DrawCall::FromAction(action, action.args);
		return true;
	}
	std::array<uint32_t, 5> args;
	if (!ResolveDx12CommandArguments(vm, action, args))
		return false;
	draw = DX12ModIaReplacement::DrawCall::FromAction(action, args.data());
	return true;
}

inline bool ResolveDx12Dispatch(MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action,
	std::array<UINT, 3> &groups)
{
	std::array<uint32_t, 5> args;
	if (action.argCount != groups.size() || !ResolveDx12CommandArguments(vm, action, args))
		return false;
	std::copy_n(args.begin(), groups.size(), groups.begin());
	return std::all_of(groups.begin(), groups.end(), [](UINT n) { return n <= D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION; });
}

inline std::vector<float> SnapshotDx12ElementIniParams()
{
	using Registers = Bunny::DX12CustomShaderRegisters;
	if (Registers::ActiveIniParamsFloat4Count() <= Registers::kIniParamsFloat4Count) {
		std::vector<float> values(Registers::kIniParamsFloat4Count * 4, 0.0f);
		MigotoCommandVmUtils::CopyFastIniParams(values.data(), values.size());
		return values;
	}
	using Store = MigotoCommandVmUtils::VariableStore;
	std::lock_guard lock(Store::globalsMutex);
	const unsigned slots = Registers::RequiredSlotCountForGlobals(Store::current.values);
	std::vector<float> values(size_t(slots) * 4u, 0.0f);
	Registers::WriteGlobals(Store::current.values, values);
	return values;
}

struct DX12AssignedIaAllocation {
	UINT64 size = 0;
	Microsoft::WRL::ComPtr<ID3D12Resource> bound;
	D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_GENERIC_READ;
};

struct DX12PsHashTlsCacheEntry
{
	ID3D12PipelineState *pso = nullptr;
	UINT64 psHash = 0;
	bool hasPs = false;
	bool found = false;
};

struct DX12PsHashTlsCache
{
	static constexpr size_t kSlots = 256;
	static constexpr size_t kMask = kSlots - 1;
	UINT64 retirementVersion = 0;
	std::array<DX12PsHashTlsCacheEntry, kSlots> slots{};
};

inline bool DX12GetPipelineStatePsHashFast(
	ID3D12PipelineState *pso,
	UINT64 *outPsHash,
	bool *outHasPs)
{
	if (outPsHash)
		*outPsHash = 0;
	if (outHasPs)
		*outHasPs = false;
	if (!pso)
		return false;

	static thread_local DX12PsHashTlsCache tlsCache;

	const UINT64 retirement = DX12PipelineRetirementVersion();
	if (tlsCache.retirementVersion != retirement) {
		tlsCache.slots.fill({});
		tlsCache.retirementVersion = retirement;
	}
	const uintptr_t ptrVal = reinterpret_cast<uintptr_t>(pso);
	const size_t idx = ((ptrVal >> 4) ^ (ptrVal >> 12)) & DX12PsHashTlsCache::kMask;
	auto &slot = tlsCache.slots[idx];
	if (slot.pso == pso) {
		if (slot.found) {
			if (outPsHash)
				*outPsHash = slot.psHash;
			if (outHasPs)
				*outHasPs = slot.hasPs;
		}
		return slot.found;
	}
	DX12PsoShaderInfo info{};
	const bool found = DX12GetPipelineStateShaderInfo(pso, &info);
	if (found) {
		slot.pso = pso;
		slot.psHash = info.hasPS ? info.ps : 0;
		slot.hasPs = info.hasPS;
		slot.found = true;
		if (outPsHash)
			*outPsHash = slot.psHash;
		if (outHasPs)
			*outHasPs = slot.hasPs;
	}
	return found;
}

class DX12CommandListExecutorScratch
{
public:
	struct PixelSrvMetadata
	{
		UINT shaderRegister = 0;
		UINT format = DXGI_FORMAT_UNKNOWN;
		UINT64 width = 0;
		UINT height = 0;
		UINT mips = 0;
	};
	struct CachedGameBoundSrvProperty
	{
		uint32_t stage = 0;
		UINT slot = 0;
		uint32_t property = 0;
		UINT64 querySerial = 0;
		UINT64 heapVersion = 0;
		float value = 0.0f;
	};
	std::vector<PixelSrvMetadata> originalPixelSrvMetadata;
	std::vector<CachedGameBoundSrvProperty> gameBoundSrvProperties;
	std::vector<std::wstring_view> commandListStack;
	std::array<std::vector<float>, 17> computeIniParamsByDepth;
	std::vector<Bunny::CommandListTarget> descriptorTargetScratch;
	std::vector<DX12TextureOverrideMatch> targetMatchScratch;
	std::vector<DX12CurrentShaderResourceBinding> graphicsSrvBindings;
	std::vector<DX12ResolvedGraphicsSrvBinding> resolvedGraphicsSrvBindings;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12ResolvedGraphicsSrvBinding>,
		DX12TextureOverrideTargetCacheKeyHash> graphicsSrvBindingsByTarget;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> graphicsSrvTextureOverrideCache;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		DX12AssignedDescriptor,
		DX12TextureOverrideTargetCacheKeyHash> shaderResourceOverrideBindingsByTarget;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> targetTextureOverrideCache;
	std::unordered_map<
		std::wstring,
		std::wstring,
		CaseInsensitiveWStringHash,
		CaseInsensitiveWStringEqual> localResourceAliases;
	std::unordered_map<UINT, std::wstring> pixelShaderResourceNames;
	DX12IaHashState currentIaState;
	DX12DispatchSlotMap computeResources;
	MigotoCommandVmUtils::State vm;

	void Reset()
	{
		currentIaState.hasIndexBuffer = false;
		currentIaState.indexHash = 0;
		currentIaState.indexView = {};
		if (!currentIaState.vertexBuffers.empty())
			currentIaState.vertexBuffers.clear();
		if (!computeResources.empty())
			computeResources.clear();
		commandListStack.clear();
		descriptorTargetScratch.clear();
		targetMatchScratch.clear();
		graphicsSrvBindings.clear();
		resolvedGraphicsSrvBindings.clear();
		if (!graphicsSrvBindingsByTarget.empty())
			graphicsSrvBindingsByTarget.clear();
		if (!graphicsSrvTextureOverrideCache.empty())
			graphicsSrvTextureOverrideCache.clear();
		if (!shaderResourceOverrideBindingsByTarget.empty())
			shaderResourceOverrideBindingsByTarget.clear();
		originalPixelSrvMetadata.clear();
		gameBoundSrvProperties.clear();
		if (!targetTextureOverrideCache.empty())
			targetTextureOverrideCache.clear();
		if (!localResourceAliases.empty())
			localResourceAliases.clear();
		if (!pixelShaderResourceNames.empty())
			pixelShaderResourceNames.clear();
		vm.ClearLocalScopes();
		vm.branches.clear();
		vm.postAssignments.clear();
		vm.call = {};
		vm.callNumbers.reset();
		vm.huntingMode.reset();
		vm.initializing = nullptr;
		vm.resourceContext = nullptr;
		vm.drawContext = nullptr;
		vm.localIniParams = nullptr;
		vm.localIniParamSlots = 0;
		vm.computeDispatchSucceeded = false;
	}
};


class DX12CommandListExecutor
{
public:
	inline static thread_local DX12CommandListExecutorScratch ScratchPool[18] = {};
	inline static thread_local UINT ScratchDepth = 0;

	static DX12CommandListExecutorScratch *AcquireScratch(
		bool *pooled,
		std::unique_ptr<DX12CommandListExecutorScratch> *fallback)
	{
		if (ScratchDepth < ARRAYSIZE(ScratchPool)) {
			DX12CommandListExecutorScratch *scratch = &ScratchPool[ScratchDepth++];
			*pooled = true;
			return scratch;
		}
		// The normal pooled path must not construct the fallback's node-based
		// containers (MSVC allocates sentinels even for empty unordered maps).
		if (!*fallback) {
			*fallback = std::make_unique<DX12CommandListExecutorScratch>();
			(*fallback)->Reset();
		}
		*pooled = false;
		return fallback->get();
	}

	class CommandVmRunScope
	{
	public:
		MigotoCommandVmUtils::State *state = nullptr;
		size_t branchDepth = 0;
		size_t bodyBranchDepth = 0;
		size_t postStart = 0;
		bool flushPost = false;
		bool eagerLocal = false;
		UINT64 postGeneration = 0;
		float *previousIniParams = nullptr;
		unsigned previousIniParamSlots = 0;

		CommandVmRunScope(MigotoCommandVmUtils::State *vmState, bool flushPostAssignments,
			UINT64 generation = DX12ModGetReloadGenerationFast(), bool eagerLocalScope = false)
			: state(vmState),
			  flushPost(flushPostAssignments), eagerLocal(eagerLocalScope && !flushPostAssignments),
			  postGeneration(generation)
		{
			if (!state)
				return;
			branchDepth = state->branches.size();
			postStart = state->postAssignments.size();
			previousIniParams = state->localIniParams;
			previousIniParamSlots = state->localIniParamSlots;
			if (!eagerLocal) {
				// Defer materializing localScopes unordered_map until a `local` variable is actually declared.
				const bool active = state->Active();
				auto &frame = state->branches.emplace_back(active, active, active, state->localScopes.size());
				frame.section = true;
			} else {
				state->PushLocalScope();
			}
			bodyBranchDepth = state->branches.size();
		}

		~CommandVmRunScope()
		{
			if (!state)
				return;
			state->UnwindBranches(branchDepth);
			// An earlier closed scope cannot span this invocation's queue suffix.
			if (flushPost) {
				// The caller may have captured a pre local before it queued its first post.
				if (postGeneration == DX12ModGetReloadGenerationFast())
					state->FlushPostAssignments(postStart, false);
				else
					state->postAssignments.resize(postStart);
			} else if (eagerLocal) {
				state->PopLocalScope();
			}
			state->localIniParams = previousIniParams;
			state->localIniParamSlots = previousIniParamSlots;
		}
	};

	class BoolScope
	{
	public:
		BoolScope(bool *flag, bool value)
			: target(flag),
			  saved(flag ? *flag : false)
		{
			if (target)
				*target = value;
		}

		~BoolScope()
		{
			if (target)
				*target = saved;
		}

	private:
		bool *target = nullptr;
		bool saved = false;
	};

	class ThisMatchScope
	{
	public:
		ThisMatchScope(const DX12TextureOverrideMatch **slot, const DX12TextureOverrideMatch *next)
			: mSlot(slot),
			  mPrevious(slot ? *slot : nullptr)
		{
			if (mSlot)
				*mSlot = next;
		}

		~ThisMatchScope()
		{
			if (mSlot)
				*mSlot = mPrevious;
		}

	private:
		const DX12TextureOverrideMatch **mSlot = nullptr;
		const DX12TextureOverrideMatch *mPrevious = nullptr;
	};

	template<class T>
	class PointerScope
	{
	public:
		PointerScope(T **slot, T *next)
			: mSlot(slot),
			  mPrevious(slot ? *slot : nullptr)
		{
			if (mSlot)
				*mSlot = next;
		}

		~PointerScope()
		{
			if (mSlot)
				*mSlot = mPrevious;
		}

	private:
		T **mSlot = nullptr;
		T *mPrevious = nullptr;
	};

	class CallerGraphicsScope
	{
	public:
		CallerGraphicsScope(std::vector<const Bunny::DX12CustomShaderElementSpec *> &active,
			std::array<float, 4> &dynamicBlendFactor,
			unsigned &dynamicBlendFactorMask,
			const Bunny::DX12CustomShaderElementSpec *preResolvedSpec)
			: states(active),
			  previousSize(active.size()),
			  blendFactor(dynamicBlendFactor),
			  blendFactorMask(dynamicBlendFactorMask),
			  previousBlendFactor(dynamicBlendFactor),
			  previousBlendFactorMask(dynamicBlendFactorMask)
		{
			PushIfInlineCaller(preResolvedSpec);
		}

		CallerGraphicsScope(std::vector<const Bunny::DX12CustomShaderElementSpec *> &active,
			std::array<float, 4> &dynamicBlendFactor,
			unsigned &dynamicBlendFactorMask,
			const std::wstring &section)
			: states(active),
			  previousSize(active.size()),
			  blendFactor(dynamicBlendFactor),
			  blendFactorMask(dynamicBlendFactorMask),
			  previousBlendFactor(dynamicBlendFactor),
			  previousBlendFactorMask(dynamicBlendFactorMask)
		{
			if (!Bunny::DX12CustomShaderElementParser::IsCustomShaderSectionName(section))
				return;
			ownedSnapshot = gCustomShaderElementSnapshot.load(std::memory_order_acquire);
			if (!ownedSnapshot)
				return;
			const auto found = ownedSnapshot->find(section);
			if (found != ownedSnapshot->end())
				PushIfInlineCaller(&found->second);
		}

		~CallerGraphicsScope()
		{
			states.resize(previousSize);
			blendFactor = previousBlendFactor;
			blendFactorMask = previousBlendFactorMask;
		}

	private:
		void PushIfInlineCaller(const Bunny::DX12CustomShaderElementSpec *specPtr)
		{
			if (specPtr && !specPtr->IsComputeOnly()) {
				const auto &spec = *specPtr;
				const bool inlineCaller = !spec.hasInvalidIaSlot &&
					(spec.callerGraphics || !spec.hasStage[0] || !spec.hasStage[4] ||
					!_wcsicmp(spec.stageFiles[4].c_str(), L"null") ||
					spec.HasStreamOutputConfig() || spec.hasOutputAssignment || !spec.gameDrawBody);
				if (inlineCaller)
					states.push_back(&spec);
			}
		}

		std::vector<const Bunny::DX12CustomShaderElementSpec *> &states;
		size_t previousSize;
		std::array<float, 4> &blendFactor;
		unsigned &blendFactorMask;
		std::array<float, 4> previousBlendFactor;
		unsigned previousBlendFactorMask;
		std::shared_ptr<const DX12CustomShaderElementMap> ownedSnapshot;
	};

	DX12CommandListExecutor(
		ID3D12Device *device,
		ID3D12GraphicsCommandList *commandList,
		const DX12IaHashState &iaState,
		const DrawCallParameters &call,
		DX12ModIaReplacement *replacement,
		std::vector<DX12PendingResourceViewRequest> *pendingResourceViews = nullptr,
		std::optional<bool> hasPixelShader = std::nullopt)
		: mDevice(device),
		  mCommandList(commandList),
		  mReplacement(replacement),
		  mPendingResourceViews(pendingResourceViews),
		  mScratch(AcquireScratch(&mScratchPooled, &mFallbackScratch)),
		  mCurrentIaState(mScratch->currentIaState),
		  mCommandListStack(mScratch->commandListStack),
		  mDescriptorTargetScratch(mScratch->descriptorTargetScratch),
		  mTargetMatchScratch(mScratch->targetMatchScratch),
		  mGraphicsSrvBindings(mScratch->graphicsSrvBindings),
		  mResolvedGraphicsSrvBindings(mScratch->resolvedGraphicsSrvBindings),
		  mGraphicsSrvBindingsByTarget(mScratch->graphicsSrvBindingsByTarget),
		  mGraphicsSrvTextureOverrideCache(mScratch->graphicsSrvTextureOverrideCache),
		  mShaderResourceOverrideBindingsByTarget(mScratch->shaderResourceOverrideBindingsByTarget),
		  mTargetTextureOverrideCache(mScratch->targetTextureOverrideCache),
		  mLocalResourceAliases(mScratch->localResourceAliases),
		  mPixelShaderResourceNames(mScratch->pixelShaderResourceNames),
		  mComputeResources(mScratch->computeResources),
		  mVm(mScratch->vm)
	{
		mVm.call = call;
		if (call.type != DrawCall::Invalid)
			mVm.callNumbers = DX12CommandListRuntime::GetCallNumbers(mCommandList);
		mVm.resourceContext = this;
		mVm.shaderFilter = [](const void *context, size_t stage) {
			return DX12ReadBoundShaderFilter(static_cast<const DX12CommandListExecutor *>(context)->mCommandList, stage);
		};
		mVm.shaderReflection = [](const void *context, MigotoCommandVmUtils::SrvStage stage, migoto::ShaderReflectionProperty property, int slot) {
			return DX12ReadBoundShaderReflection(static_cast<const DX12CommandListExecutor *>(context)->mCommandList, stage, property, slot);
		};
		mVm.layoutElement = [](const void *context, unsigned vbSlot, std::wstring_view semantic, unsigned semanticIndex, bool isOffset) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			executor.BlockIndependentCache();
			return DX12ReadBoundInputLayoutElement(executor.mCommandList, &executor.mActiveLayout, &executor.mPendingLayout,
				vbSlot, semantic, semanticIndex, isOffset);
		};
		mVm.targetIdentity = [](const void *context, std::wstring_view targetName, std::wstring_view iniNamespace) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			if (!executor.AllowTargetIdentityForIndependentCache(targetName))
				executor.BlockIndependentCache();
			return executor.ReadTargetIdentity(targetName, iniNamespace);
		};
		mVm.regionHash = [](const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
			const migoto::BufferHashQuery &query, const DrawCallParameters *call) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			executor.BlockIndependentCache();
			return executor.ReadRegionHash(targetName, iniNamespace, query, call);
		};
		mVm.outputProperty = [](const void *context, std::wstring_view targetName, migoto::ResourceProperty property) {
			return static_cast<const DX12CommandListExecutor *>(context)->ReadOutputProperty(targetName, property);
		};
		mVm.hammingDistance = [](const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
			std::wstring_view argName, const DrawCallParameters *) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			executor.BlockIndependentCache();
			return executor.ReadHammingDistance(targetName, iniNamespace, argName);
		};
		mVm.drawContext = this;
		mVm.rtDimension = [](const void *context, bool height) {
			return static_cast<const DX12CommandListExecutor *>(context)->ReadRtDimension(height);
		};
		mVm.textureFilter = [](void *context, MigotoCommandVmUtils::SrvStage stage, unsigned slot, bool candidateOnly) {
			auto *executor = static_cast<DX12CommandListExecutor *>(context);
			const float result = executor->ReadTextureFilter(stage, slot, candidateOnly);
			if (!candidateOnly && executor->mAllowNullIdentityInCurrentExpr &&
				(stage == MigotoCommandVmUtils::SrvStage::Pixel ||
				 stage == MigotoCommandVmUtils::SrvStage::Vertex ||
				 stage == MigotoCommandVmUtils::SrvStage::Hull ||
				 stage == MigotoCommandVmUtils::SrvStage::Domain ||
				 stage == MigotoCommandVmUtils::SrvStage::Geometry)) {
				const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
				if (!executor->HasInDrawGraphicsSrvOverride(target)) {
					executor->RecordIndependentSrvProp(stage, slot, migoto::ResourceProperty::Identity,
						migoto::EqualFloatBits(result, -0.0f) ? 0.0f : 1.0f);
				}
			} else {
				executor->BlockIndependentCache();
			}
			return result;
		};
		mVm.targetTextureFilter = [](void *context, std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly) {
			auto *executor = static_cast<DX12CommandListExecutor *>(context);
			const bool allowOutputNull = !candidateOnly && executor->mAllowNullIdentityInCurrentExpr &&
				(MigotoCommandVmUtils::EqualsAsciiI(targetName, L"null") ||
				 (targetName.size() == 2 && MigotoCommandVmUtils::LowerAsciiFast(targetName[0]) == L'o' &&
				  (MigotoCommandVmUtils::LowerAsciiFast(targetName[1]) == L'd' ||
				   (targetName[1] >= L'0' && targetName[1] <= L'7'))));
			if (!allowOutputNull)
				executor->BlockIndependentCache();
			return executor->ReadTargetTextureFilter(targetName, iniNamespace, candidateOnly);
		};
		mVm.targetPoolIndex = [](const void *context, std::wstring_view targetName, std::wstring_view iniNamespace) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			executor.BlockIndependentCache();
			return executor.ReadTargetPoolIndex(targetName, iniNamespace);
		};
		mVm.drawHasOverride = [](void *context) {
			auto *executor = static_cast<DX12CommandListExecutor *>(context);
			executor->BlockIndependentCache();
			return executor->ReadDrawHasOverride();
		};
		mVm.pixelSrvProperty = [](void *context, unsigned slot, MigotoCommandVmUtils::PixelSrvProperty property) {
			return static_cast<DX12CommandListExecutor *>(context)->ReadOriginalPixelSrvProperty(slot, property);
		};
		mVm.iaProperty = [](const void *context, std::optional<unsigned> vertexSlot, migoto::ResourceProperty property, const DrawCallParameters &call) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			executor.BlockIndependentCache();
			return executor.ReadIaProperty(vertexSlot, property, call);
		};
		mVm.scissor = [](const void *context, unsigned slot, ParamOverrideType edge) {
			static_cast<const DX12CommandListExecutor *>(context)->BlockIndependentCache();
			return ReadGameScissor(static_cast<const DX12CommandListExecutor *>(context)->mCommandList, slot, edge);
		};
		mVm.boundProperty = [](const void *context, MigotoCommandVmUtils::SrvStage stage, unsigned slot, migoto::ResourceProperty property, migoto::BoundView view) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			if (view == migoto::BoundView::Srv)
				return executor.ReadBoundSrvProperty(stage, slot, property);
			executor.BlockIndependentCache();
			return DX12BoundCbvOrUavProperty(executor.mDevice, executor.mCommandList, stage, slot, property, view,
				executor.mComputeResources, executor.mComputeSession.get());
		};
		mVm.resourceDeclared = DX12NamedResourceDeclared;
		mVm.resourceProperty = [](const void *context, const std::wstring &name, std::wstring_view ns, migoto::ResourceProperty property) {
			const auto &executor = *static_cast<const DX12CommandListExecutor *>(context);
			return executor.ReadNamedResourceProperty(name, ns, property);
		};
		if (!mVm.call.PixelShaderHash && mCommandList &&
			hasPixelShader.value_or(true) &&
			call.type != DrawCall::Dispatch && call.type != DrawCall::DispatchIndirect) {
			const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
			UINT64 psHash = 0;
			bool hasPs = false;
			if (runtime && DX12GetPipelineStatePsHashFast(runtime->GamePipeline(), &psHash, &hasPs) && hasPs)
				mVm.call.PixelShaderHash = psHash;
		}
		mCurrentIaState.hasIndexBuffer = iaState.hasIndexBuffer;
		mCurrentIaState.indexHash = iaState.indexHash;
		mCurrentIaState.indexView = iaState.indexView;
		mCurrentIaState.vb0PreSkinProducerTag = iaState.vb0PreSkinProducerTag;
		mCurrentIaState.vertexBuffers.assign(iaState.vertexBuffers.begin(), iaState.vertexBuffers.end());
		if (mCommandListStack.capacity() < 8)
			mCommandListStack.reserve(8);
		if (mDescriptorTargetScratch.capacity() < 8)
			mDescriptorTargetScratch.reserve(8);
		if (mTargetMatchScratch.capacity() < 8)
			mTargetMatchScratch.reserve(8);
		if (mGraphicsSrvBindings.capacity() < 32)
			mGraphicsSrvBindings.reserve(32);
		if (mResolvedGraphicsSrvBindings.capacity() < 32)
			mResolvedGraphicsSrvBindings.reserve(32);
		if (mVm.branches.capacity() < 16)
			mVm.branches.reserve(16);
	}

	~DX12CommandListExecutor()
	{
		FlushAllSavedCallerSrvSlots();
		mScratch->Reset();
		if (mScratchPooled)
			--ScratchDepth;
	}

	void EnableGameShaderOverrides() { mGameShaderOverrides = true; }

	void SetExecutionMode(bool executeCommands, bool executeDrawActions)
	{
		mExecuteCommands = executeCommands;
		mExecuteDrawActions = executeDrawActions;
	}

	void SetSkipDirectDescriptorTargets(bool skip)
	{
		mSkipDirectDescriptorTargets = skip;
	}

	void AdoptDirectDescriptorPrefilterCache()
	{
		const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
		if (tlsDirectDescriptorPrefilterCache.matchesByTarget.empty())
			return;
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		if (!runtime || !tlsDirectDescriptorPrefilterCache.MatchesInvocation(
				reloadGeneration,
				mCommandList,
				runtime,
				GetGraphicsSrvCacheKey(*runtime, snapshot && snapshot->hasBufferDimensionRules),
				tlsDirectDescriptorPrefilterCache.targetPlanFingerprint,
				mVm.call.VertexCount,
				mVm.call.IndexCount,
				mVm.call.InstanceCount,
				mVm.call.FirstVertex,
				mVm.call.FirstIndex,
				mVm.call.FirstInstance)) {
			return;
		}
		for (const auto &entry : tlsDirectDescriptorPrefilterCache.matchesByTarget)
			mGraphicsSrvTextureOverrideCache[entry.first] = entry.second;
	}

	bool observedDescriptorTarget = false;
	bool observedDynamicCommandState = false;

	bool Changed() const
	{
		return mChanged;
	}

	void MarkExternalChange()
	{
		MarkChanged();
	}

	struct IndependentCacheDeps {
		struct GlobalEntry {
			size_t slot = 0;
			double value = 0.0;
		};
		struct SrvPropRead {
			uint32_t stage = 0;
			UINT slot = 0;
			uint32_t property = 0;
			float value = 0.0f;
		};
		struct ResourcePropRead {
			std::wstring name;
			std::wstring iniNamespace;
			uint32_t property = 0;
			bool hasValue = false;
			float value = 0.0f;
		};
		struct ShaderConstantWrite {
			std::wstring name;
			unsigned iniParamOffset = UINT_MAX;
			float value = 0.0f;
		};
		enum class TimeCmpOp : uint8_t { Eq = 0, Ne = 1, Lt = 2, Le = 3, Gt = 4, Ge = 5, StrictEq = 6, StrictNe = 7 };
		struct TimeGlobalCompare {
			size_t slot = 0;
			TimeCmpOp op = TimeCmpOp::Ne;
			bool result = false;
		};
		struct GlobalGlobalCompare {
			size_t lhsSlot = 0;
			size_t rhsSlot = 0;
			TimeCmpOp op = TimeCmpOp::Ne;
			bool result = false;
		};
		struct GlobalCopyWrite {
			size_t dstSlot = 0;
			size_t srcSlot = 0;
			double copiedValue = 0.0;
		};
		struct IniParamRead {
			unsigned offset = 0;
			float value = 0.0f;
		};
		struct CopyDescRt0Target {
			std::wstring name;
			ID3D12Resource *expectedResource = nullptr;
		};
		struct NamedDynamicResourceCheck {
			std::wstring name;
			ID3D12Resource *expectedResource = nullptr;
		};
		std::vector<GlobalEntry> readGlobals;
		std::vector<GlobalEntry> writtenGlobals;
		std::vector<size_t> writtenTimeGlobalSlots;
		std::vector<GlobalCopyWrite> writtenGlobalCopies;
		std::vector<TimeGlobalCompare> readTimeCompares;
		std::vector<GlobalGlobalCompare> readGlobalCompares;
		std::vector<IniParamRead> readIniParams;
		std::vector<ShaderConstantWrite> writtenShaderConstants;
		std::vector<SrvPropRead> readSrvProps;
		std::vector<ResourcePropRead> readResourceProps;
		std::vector<CopyDescRt0Target> copyDescRt0Targets;
		std::vector<NamedDynamicResourceCheck> readNamedDynamicResources;
		std::uint64_t fastRevision = 0;
		bool readOutputMetadata = false;
		bool blocked = false;
		int blockLine = 0;
		std::wstring blockDetail;

		bool HasCopyDescRt0Write(std::wstring_view scopedName) const
		{
			for (const auto &t : copyDescRt0Targets) {
				if (MigotoCommandVmUtils::EqualsAsciiI(t.name, scopedName))
					return true;
			}
			return false;
		}

		void RecordCopyDescRt0Write(const std::wstring &scopedName, ID3D12Resource *expectedResource)
		{
			for (auto &t : copyDescRt0Targets) {
				if (MigotoCommandVmUtils::EqualsAsciiI(t.name, scopedName)) {
					t.expectedResource = expectedResource;
					return;
				}
			}
			copyDescRt0Targets.push_back({ scopedName, expectedResource });
		}
	};

	void RecordNamedDynamicResourceRead(const std::wstring &resolvedName, ID3D12Resource *res)
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked || resolvedName.empty() || !res)
			return;
		if (mIndependentCacheDeps.HasCopyDescRt0Write(resolvedName))
			return;
		if (!DX12HasNamedCopyDescVariants(resolvedName))
			return;
		for (const auto &existing : mIndependentCacheDeps.readNamedDynamicResources) {
			if (MigotoCommandVmUtils::EqualsAsciiI(existing.name, resolvedName)) {
				if (existing.expectedResource != res)
					BlockIndependentCache(__LINE__, resolvedName);
				return;
			}
		}
		if (mIndependentCacheDeps.readNamedDynamicResources.size() >= 16) {
			BlockIndependentCache(__LINE__, resolvedName);
			return;
		}
		mIndependentCacheDeps.readNamedDynamicResources.push_back({ resolvedName, res });
	}

	void EnableIndependentCacheDepRecording()
	{
		mRecordIndependentCacheDeps = true;
		mIndependentCacheDeps = {};
		const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
		if (ft && ft->revision != 0)
			mIndependentCacheDeps.fastRevision = ft->revision;
		else
			BlockIndependentCache(__LINE__);
	}

	bool IndependentCacheBlocked() const
	{
		return mIndependentCacheDeps.blocked || mComputeSession != nullptr || !mSavedCallerSrvSlots.empty();
	}

	const IndependentCacheDeps &GetIndependentCacheDeps() const
	{
		return mIndependentCacheDeps;
	}

	void BlockIndependentCache(int line = __builtin_LINE(), std::wstring_view detail = {}) const
	{
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked) {
			mIndependentCacheDeps.blocked = true;
			mIndependentCacheDeps.blockLine = line;
			if (!detail.empty())
				mIndependentCacheDeps.blockDetail.assign(detail);
		}
	}

	void RecordIndependentGlobalReadSlot(size_t slot, double value) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		for (const size_t ts : mIndependentCacheDeps.writtenTimeGlobalSlots) {
			if (ts == slot) {
				BlockIndependentCache(__LINE__);
				return;
			}
		}
		for (size_t i = 0; i < mIndependentCacheDeps.writtenGlobalCopies.size(); ++i) {
			if (mIndependentCacheDeps.writtenGlobalCopies[i].dstSlot == slot) {
				const size_t srcSlot = mIndependentCacheDeps.writtenGlobalCopies[i].srcSlot;
				mIndependentCacheDeps.writtenGlobalCopies.erase(
					mIndependentCacheDeps.writtenGlobalCopies.begin() + static_cast<std::ptrdiff_t>(i));
				bool foundWrite = false;
				for (auto &w : mIndependentCacheDeps.writtenGlobals) {
					if (w.slot == slot) {
						w.value = value;
						foundWrite = true;
						break;
					}
				}
				if (!foundWrite)
					mIndependentCacheDeps.writtenGlobals.push_back({ slot, value });
				RecordIndependentGlobalReadSlot(srcSlot, value);
				return;
			}
		}
		for (const auto &w : mIndependentCacheDeps.writtenGlobals) {
			if (w.slot == slot)
				return; // First access was a write: internal temporary, not external read dep.
		}
		for (const auto &r : mIndependentCacheDeps.readGlobals) {
			if (r.slot == slot)
				return;
		}
		mIndependentCacheDeps.readGlobals.push_back({ slot, value });
	}

	void DemoteGlobalCopiesReadingSlot(size_t srcSlot)
	{
		bool demotedAny = false;
		double readVal = 0.0;
		for (size_t i = mIndependentCacheDeps.writtenGlobalCopies.size(); i-- > 0;) {
			const auto gc = mIndependentCacheDeps.writtenGlobalCopies[i];
			if (gc.srcSlot != srcSlot)
				continue;
			mIndependentCacheDeps.writtenGlobalCopies.erase(
				mIndependentCacheDeps.writtenGlobalCopies.begin() + static_cast<std::ptrdiff_t>(i));
			demotedAny = true;
			readVal = gc.copiedValue;
			bool foundWrite = false;
			for (auto &w : mIndependentCacheDeps.writtenGlobals) {
				if (w.slot == gc.dstSlot) {
					w.value = gc.copiedValue;
					foundWrite = true;
					break;
				}
			}
			if (!foundWrite)
				mIndependentCacheDeps.writtenGlobals.push_back({ gc.dstSlot, gc.copiedValue });
		}
		if (demotedAny)
			RecordIndependentGlobalReadSlot(srcSlot, readVal);
	}

	void RecordIndependentGlobalWriteSlot(size_t slot, double value)
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		DemoteGlobalCopiesReadingSlot(slot);
		if (mIndependentCacheDeps.blocked)
			return;
		std::erase(mIndependentCacheDeps.writtenTimeGlobalSlots, slot);
		std::erase_if(mIndependentCacheDeps.writtenGlobalCopies, [slot](const auto &gc) { return gc.dstSlot == slot; });
		for (auto &w : mIndependentCacheDeps.writtenGlobals) {
			if (w.slot == slot) {
				w.value = value;
				return;
			}
		}
		mIndependentCacheDeps.writtenGlobals.push_back({ slot, value });
	}

	void RecordIndependentTimeGlobalWriteSlot(size_t slot)
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		DemoteGlobalCopiesReadingSlot(slot);
		if (mIndependentCacheDeps.blocked)
			return;
		std::erase_if(mIndependentCacheDeps.writtenGlobals, [slot](const auto &w) { return w.slot == slot; });
		std::erase_if(mIndependentCacheDeps.writtenGlobalCopies, [slot](const auto &gc) { return gc.dstSlot == slot; });
		for (const size_t ts : mIndependentCacheDeps.writtenTimeGlobalSlots) {
			if (ts == slot)
				return;
		}
		mIndependentCacheDeps.writtenTimeGlobalSlots.push_back(slot);
	}

	void RecordIndependentGlobalCopyWrite(size_t dstSlot, size_t srcSlot, double copiedValue)
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		if (dstSlot == srcSlot)
			return;
		DemoteGlobalCopiesReadingSlot(dstSlot);
		if (mIndependentCacheDeps.blocked)
			return;
		std::erase_if(mIndependentCacheDeps.writtenGlobals, [dstSlot](const auto &w) { return w.slot == dstSlot; });
		std::erase(mIndependentCacheDeps.writtenTimeGlobalSlots, dstSlot);
		for (auto &gc : mIndependentCacheDeps.writtenGlobalCopies) {
			if (gc.dstSlot == dstSlot) {
				gc.srcSlot = srcSlot;
				gc.copiedValue = copiedValue;
				return;
			}
		}
		mIndependentCacheDeps.writtenGlobalCopies.push_back({ dstSlot, srcSlot, copiedValue });
	}

	bool IsGlobalSlotWrittenInDraw(size_t slot) const noexcept
	{
		for (const size_t ts : mIndependentCacheDeps.writtenTimeGlobalSlots) {
			if (ts == slot)
				return true;
		}
		for (const auto &gc : mIndependentCacheDeps.writtenGlobalCopies) {
			if (gc.dstSlot == slot)
				return true;
		}
		for (const auto &w : mIndependentCacheDeps.writtenGlobals) {
			if (w.slot == slot)
				return true;
		}
		return false;
	}

	void RecordIndependentIniParamRead(unsigned offset, float value) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		for (const auto &w : mIndependentCacheDeps.writtenShaderConstants) {
			if (w.iniParamOffset == offset)
				return; // Already overwritten in this draw.
		}
		for (const auto &r : mIndependentCacheDeps.readIniParams) {
			if (r.offset == offset)
				return;
		}
		mIndependentCacheDeps.readIniParams.push_back({ offset, value });
	}

	bool AllowTargetIdentityForIndependentCache(std::wstring_view targetName) const noexcept
	{
		if (!mRecordIndependentCacheDeps)
			return true;
		if (MigotoCommandVmUtils::EqualsAsciiI(targetName, L"null"))
			return true;
		if (!mAllowNullIdentityInCurrentExpr)
			return false;
		if (targetName.size() == 2 && MigotoCommandVmUtils::LowerAsciiFast(targetName[0]) == L'o') {
			const wchar_t c1 = MigotoCommandVmUtils::LowerAsciiFast(targetName[1]);
			if (c1 == L'd' || (c1 >= L'0' && c1 <= L'7'))
				return true;
		}
		if (targetName.size() > 4 && targetName[2] == L'-' &&
			MigotoCommandVmUtils::LowerAsciiFast(targetName[1]) == L's' &&
			MigotoCommandVmUtils::LowerAsciiFast(targetName[3]) == L't') {
			const wchar_t s0 = MigotoCommandVmUtils::LowerAsciiFast(targetName[0]);
			if (s0 == L'p' || s0 == L'v' || s0 == L'h' || s0 == L'd' || s0 == L'g')
				return true;
		}
		return false;
	}

	void RecordIndependentShaderConstantWrite(const std::wstring &name, float value, unsigned iniParamOffset = UINT_MAX)
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		for (auto &w : mIndependentCacheDeps.writtenShaderConstants) {
			if ((iniParamOffset != UINT_MAX && w.iniParamOffset == iniParamOffset) || w.name == name) {
				w.value = value;
				if (iniParamOffset != UINT_MAX)
					w.iniParamOffset = iniParamOffset;
				return;
			}
		}
		mIndependentCacheDeps.writtenShaderConstants.push_back({ name, iniParamOffset, value });
	}

	void RecordIndependentSrvProp(MigotoCommandVmUtils::SrvStage stage, UINT slot, migoto::ResourceProperty property, float value) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		if (property == migoto::ResourceProperty::Identity) {
			if (!mAllowNullIdentityInCurrentExpr) {
				BlockIndependentCache(__LINE__);
				return;
			}
			// Nullness-only check: collapse exact pointer identity to 0.0f vs 1.0f.
			value = (value == 0.0f) ? 0.0f : 1.0f;
		}
		const uint32_t stageKey = static_cast<uint32_t>(stage);
		const uint32_t propKey = static_cast<uint32_t>(property);
		for (const auto &entry : mIndependentCacheDeps.readSrvProps) {
			if (entry.stage == stageKey && entry.slot == slot && entry.property == propKey)
				return;
		}
		mIndependentCacheDeps.readSrvProps.push_back({ stageKey, slot, propKey, value });
	}

	void RecordIndependentResourceProp(const std::wstring &name, std::wstring_view iniNamespace, migoto::ResourceProperty property, std::optional<float> value) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		if (!mIndependentCacheDeps.copyDescRt0Targets.empty()) {
			const auto scoped = iniNamespace.empty()
				? name
				: Bunny::MigotoCommandListParserText::ResolveResourceReference(name, std::wstring(iniNamespace));
			if (mIndependentCacheDeps.HasCopyDescRt0Write(scoped))
				return;
		}
		if (property == migoto::ResourceProperty::Identity) {
			if (!mAllowNullIdentityInCurrentExpr) {
				BlockIndependentCache(__LINE__);
				return;
			}
			if (value.has_value())
				value = (*value == 0.0f) ? 0.0f : 1.0f;
		}
		if (mIndependentCacheDeps.readResourceProps.size() >= 256) {
			BlockIndependentCache(__LINE__);
			return;
		}
		const uint32_t propKey = static_cast<uint32_t>(property);
		for (const auto &entry : mIndependentCacheDeps.readResourceProps) {
			if (entry.property == propKey && entry.name == name && entry.iniNamespace == iniNamespace)
				return;
		}
		mIndependentCacheDeps.readResourceProps.push_back({ name, std::wstring(iniNamespace), propKey, value.has_value(), value.value_or(0.0f) });
	}

	static bool EvalTimeCompare(double t, double g, IndependentCacheDeps::TimeCmpOp op) noexcept
	{
		using Op = IndependentCacheDeps::TimeCmpOp;
		const float lf = static_cast<float>(t);
		const float rf = static_cast<float>(g);
		switch (op) {
		case Op::Eq: return lf == rf;
		case Op::Ne: return lf != rf;
		case Op::StrictEq: return migoto::EqualFloatBits(lf, rf);
		case Op::StrictNe: return !migoto::EqualFloatBits(lf, rf);
		case Op::Lt: return lf < rf;
		case Op::Le: return lf <= rf;
		case Op::Gt: return lf > rf;
		case Op::Ge: return lf >= rf;
		}
		return false;
	}

	bool RecordIndependentTimeCompare(std::wstring_view rawVar, std::wstring_view iniNamespace,
		IndependentCacheDeps::TimeCmpOp op) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return true;
		if (mIndependentCacheDeps.readTimeCompares.size() >= 64) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		std::wstring lower = MigotoCommandVmUtils::ToLowerFast(rawVar);
		if (lower.size() < 2 || lower.front() != L'$' || lower.find(L'[') != std::wstring::npos ||
			migoto::VariableTokenEnd(lower, 1, true) != lower.size()) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		const std::wstring *qualPtr = nullptr;
		if (lower[1] != L'\\' && !iniNamespace.empty()) {
			const auto &q = MigotoCommandVmUtils::NamespacedVariableTls(lower, iniNamespace);
			if (!q.empty())
				qualPtr = &q;
		}
		const auto ctx = mVm.Context(iniNamespace);
		if (MigotoCommandVmUtils::FindLocal(ctx, lower, qualPtr)) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
		if (!ft || ft->revision != mIndependentCacheDeps.fastRevision) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		MigotoCommandVmUtils::CachedGlobalSlot tmpSlot;
		const size_t idx = MigotoCommandVmUtils::ResolveFastSlot(*ft, lower, iniNamespace, qualPtr, tmpSlot);
		if (idx >= ft->count) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		if (IsGlobalSlotWrittenInDraw(idx)) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		const double nowTime = static_cast<double>(
			MigotoCommandVmUtils::frameTiming.load(std::memory_order_relaxed).time);
		const double curVal = ft->values[idx].load(std::memory_order_relaxed);
		const bool result = EvalTimeCompare(nowTime, curVal, op);
		for (const auto &existing : mIndependentCacheDeps.readTimeCompares) {
			if (existing.slot == idx && existing.op == op && existing.result == result)
				return true;
		}
		mIndependentCacheDeps.readTimeCompares.push_back({ idx, op, result });
		return true;
	}

	bool TryRecordIndependentGlobalCompare(std::wstring_view rawLhs, std::wstring_view rawRhs,
		std::wstring_view iniNamespace, IndependentCacheDeps::TimeCmpOp op) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return false;
		if (mIndependentCacheDeps.readGlobalCompares.size() >= 64)
			return false;
		auto resolveFast = [&](std::wstring_view raw, size_t &outSlot) -> bool {
			std::wstring lower = MigotoCommandVmUtils::ToLowerFast(raw);
			if (lower.size() < 2 || lower.front() != L'$' || lower.find(L'[') != std::wstring::npos ||
				migoto::VariableTokenEnd(lower, 1, true) != lower.size())
				return false;
			const std::wstring *qualPtr = nullptr;
			if (lower[1] != L'\\' && !iniNamespace.empty()) {
				const auto &q = MigotoCommandVmUtils::NamespacedVariableTls(lower, iniNamespace);
				if (!q.empty())
					qualPtr = &q;
			}
			const auto ctx = mVm.Context(iniNamespace);
			if (MigotoCommandVmUtils::FindLocal(ctx, lower, qualPtr))
				return false;
			const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
			if (!ft || ft->revision != mIndependentCacheDeps.fastRevision)
				return false;
			MigotoCommandVmUtils::CachedGlobalSlot tmpSlot;
			const size_t idx = MigotoCommandVmUtils::ResolveFastSlot(*ft, lower, iniNamespace, qualPtr, tmpSlot);
			if (idx >= ft->count || IsGlobalSlotWrittenInDraw(idx))
				return false;
			outSlot = idx;
			return true;
		};
		size_t lhsSlot = 0, rhsSlot = 0;
		if (!resolveFast(rawLhs, lhsSlot) || !resolveFast(rawRhs, rhsSlot))
			return false;
		const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
		const double lhsVal = ft->values[lhsSlot].load(std::memory_order_relaxed);
		const double rhsVal = ft->values[rhsSlot].load(std::memory_order_relaxed);
		const bool result = EvalTimeCompare(lhsVal, rhsVal, op);
		for (const auto &existing : mIndependentCacheDeps.readGlobalCompares) {
			if (existing.lhsSlot == lhsSlot && existing.rhsSlot == rhsSlot &&
				existing.op == op && existing.result == result)
				return true;
		}
		mIndependentCacheDeps.readGlobalCompares.push_back({ lhsSlot, rhsSlot, op, result });
		return true;
	}

	bool RecordIndependentGlobalReadName(std::wstring_view rawName, std::wstring_view iniNamespace) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return true;
		std::wstring lower = MigotoCommandVmUtils::ToLowerFast(rawName);
		if (lower.size() < 2 || lower.front() != L'$' || lower.find(L'[') != std::wstring::npos ||
			migoto::VariableTokenEnd(lower, 1, true) != lower.size()) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		const std::wstring *qualPtr = nullptr;
		if (lower[1] != L'\\' && !iniNamespace.empty()) {
			const auto &q = MigotoCommandVmUtils::NamespacedVariableTls(lower, iniNamespace);
			if (!q.empty())
				qualPtr = &q;
		}
		const auto ctx = mVm.Context(iniNamespace);
		if (MigotoCommandVmUtils::FindLocal(ctx, lower, qualPtr))
			return true; // Draw-local variable: its initializer/assignments are scanned within this execution.
		const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
		if (!ft || ft->revision != mIndependentCacheDeps.fastRevision) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		MigotoCommandVmUtils::CachedGlobalSlot tmpSlot;
		const size_t idx = MigotoCommandVmUtils::ResolveFastSlot(*ft, lower, iniNamespace, qualPtr, tmpSlot);
		if (idx >= ft->count) {
			BlockIndependentCache(__LINE__);
			return false;
		}
		RecordIndependentGlobalReadSlot(idx, ft->values[idx].load(std::memory_order_relaxed));
		return true;
	}

	bool ScanIndependentCacheExpr(std::wstring_view expr, std::wstring_view iniNamespace) const
	{
		mAllowNullIdentityInCurrentExpr = false;
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return true;
		bool sawNullIdentity = false;
		size_t i = 0;
		const size_t n = expr.size();
		auto skipWs = [&] {
			while (i < n && (expr[i] == L' ' || expr[i] == L'\t' || expr[i] == L'\r' || expr[i] == L'\n'))
				++i;
		};
		auto consumeStrictEqOp = [&]() -> bool {
			skipWs();
			if (i + 3 <= n && ((expr[i] == L'=' && expr[i + 1] == L'=' && expr[i + 2] == L'=') ||
				(expr[i] == L'!' && expr[i + 1] == L'=' && expr[i + 2] == L'='))) {
				i += 3;
				return true;
			}
			return false;
		};
		auto isDigitFast = [](wchar_t ch) noexcept -> bool {
			return ch >= L'0' && ch <= L'9';
		};
		auto isXDigitFast = [](wchar_t ch) noexcept -> bool {
			return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F');
		};
		auto isAlphaFast = [](wchar_t ch) noexcept -> bool {
			return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
		};
		auto isAlnumFast = [](wchar_t ch) noexcept -> bool {
			return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9');
		};
		auto isOpCharFast = [](wchar_t ch) noexcept -> bool {
			switch (ch) {
			case L'+': case L'-': case L'*': case L'/': case L'%':
			case L'=': case L'!': case L'<': case L'>': case L'|':
			case L'&': case L'^': case L'~': case L'(': case L')': case L',':
				return true;
			default:
				return false;
			}
		};
		auto consumeNullIdent = [&]() -> bool {
			skipWs();
			if (i + 4 <= n && MigotoCommandVmUtils::EqualsAsciiI(expr.substr(i, 4), L"null") &&
				(i + 4 == n || !(isAlnumFast(expr[i + 4]) || expr[i + 4] == L'_'))) {
				i += 4;
				return true;
			}
			return false;
		};
		auto isSafeTimeCmpBoundaryBefore = [&](size_t tokStart) -> bool {
			size_t p = tokStart;
			while (p > 0 && (expr[p - 1] == L' ' || expr[p - 1] == L'\t' || expr[p - 1] == L'\r' || expr[p - 1] == L'\n'))
				--p;
			if (p == 0)
				return true;
			const wchar_t prev = expr[p - 1];
			// Unary '!' binds tighter than relational/equality operators (!a == b parses as (!a) == b).
			return prev == L'(' || prev == L'&' || prev == L'|' || prev == L'^' || prev == L',';
		};
		auto isSafeTimeCmpBoundaryAfter = [&](size_t pos) -> bool {
			while (pos < n && (expr[pos] == L' ' || expr[pos] == L'\t' || expr[pos] == L'\r' || expr[pos] == L'\n'))
				++pos;
			if (pos >= n)
				return true;
			const wchar_t next = expr[pos];
			return next == L')' || next == L'&' || next == L'|' || next == L'^' || next == L',';
		};
		auto consumeCmpOpAt = [&](size_t &pos, IndependentCacheDeps::TimeCmpOp &outOp) -> bool {
			using Op = IndependentCacheDeps::TimeCmpOp;
			while (pos < n && (expr[pos] == L' ' || expr[pos] == L'\t' || expr[pos] == L'\r' || expr[pos] == L'\n'))
				++pos;
			if (pos + 3 <= n) {
				if (expr[pos] == L'=' && expr[pos + 1] == L'=' && expr[pos + 2] == L'=') {
					outOp = Op::StrictEq; pos += 3; return true;
				}
				if (expr[pos] == L'!' && expr[pos + 1] == L'=' && expr[pos + 2] == L'=') {
					outOp = Op::StrictNe; pos += 3; return true;
				}
			}
			if (pos + 2 <= n) {
				if (expr[pos] == L'=' && expr[pos + 1] == L'=') { outOp = Op::Eq; pos += 2; return true; }
				if (expr[pos] == L'!' && expr[pos + 1] == L'=') { outOp = Op::Ne; pos += 2; return true; }
				if (expr[pos] == L'<' && expr[pos + 1] == L'=') { outOp = Op::Le; pos += 2; return true; }
				if (expr[pos] == L'>' && expr[pos + 1] == L'=') { outOp = Op::Ge; pos += 2; return true; }
			}
			if (pos < n) {
				if (expr[pos] == L'<') { outOp = Op::Lt; ++pos; return true; }
				if (expr[pos] == L'>') { outOp = Op::Gt; ++pos; return true; }
			}
			return false;
		};
		while (i < n) {
			skipWs();
			if (i >= n)
				break;
			const wchar_t c = expr[i];
			if (isOpCharFast(c)) {
				++i;
				continue;
			}
			if (isDigitFast(c) || c == L'.') {
				if (c == L'0' && i + 1 < n && (expr[i + 1] == L'x' || expr[i + 1] == L'X')) {
					i += 2;
					while (i < n && isXDigitFast(expr[i]))
						++i;
				} else {
					while (i < n && (isDigitFast(expr[i]) || expr[i] == L'.'))
						++i;
					if (i < n && (expr[i] == L'e' || expr[i] == L'E')) {
						++i;
						if (i < n && (expr[i] == L'+' || expr[i] == L'-'))
							++i;
						while (i < n && isDigitFast(expr[i]))
							++i;
					}
				}
				continue;
			}
			if (c == L'$') {
				const size_t varStart = i;
				const size_t end = migoto::VariableTokenEnd(expr, i + 1, true);
				if (end <= i + 1 || (end < n && expr[end] == L'[')) {
					BlockIndependentCache(__LINE__);
					return false;
				}
				if (isSafeTimeCmpBoundaryBefore(varStart)) {
					size_t probe = end;
					IndependentCacheDeps::TimeCmpOp rawOp{};
					if (consumeCmpOpAt(probe, rawOp)) {
						while (probe < n && (expr[probe] == L' ' || expr[probe] == L'\t' || expr[probe] == L'\r' || expr[probe] == L'\n'))
							++probe;
						if (probe + 4 <= n && MigotoCommandVmUtils::EqualsAsciiI(expr.substr(probe, 4), L"time") &&
							(probe + 4 == n || !(isAlnumFast(expr[probe + 4]) || expr[probe + 4] == L'_')) &&
							isSafeTimeCmpBoundaryAfter(probe + 4)) {
							using Op = IndependentCacheDeps::TimeCmpOp;
							Op flipped = rawOp;
							if (rawOp == Op::Lt) flipped = Op::Gt;
							else if (rawOp == Op::Le) flipped = Op::Ge;
							else if (rawOp == Op::Gt) flipped = Op::Lt;
							else if (rawOp == Op::Ge) flipped = Op::Le;
							if (!RecordIndependentTimeCompare(expr.substr(varStart, end - varStart), iniNamespace, flipped))
								return false;
							i = probe + 4;
							continue;
						}
						if (probe < n && expr[probe] == L'$') {
							const size_t rhsEnd = migoto::VariableTokenEnd(expr, probe + 1, true);
							if (rhsEnd > probe + 1 && (rhsEnd == n || expr[rhsEnd] != L'[') &&
								isSafeTimeCmpBoundaryAfter(rhsEnd) &&
								TryRecordIndependentGlobalCompare(
									expr.substr(varStart, end - varStart),
									expr.substr(probe, rhsEnd - probe),
									iniNamespace, rawOp)) {
								i = rhsEnd;
								continue;
							}
						}
					}
				}
				if (!RecordIndependentGlobalReadName(expr.substr(i, end - i), iniNamespace))
					return false;
				i = end;
				continue;
			}
			if (isAlphaFast(c) || c == L'_') {
				const size_t start = i;
				while (i < n && (isAlnumFast(expr[i]) || expr[i] == L'_'))
					++i;
				const std::wstring_view ident = expr.substr(start, i - start);
				if (MigotoCommandVmUtils::EqualsAsciiI(ident, L"time") && isSafeTimeCmpBoundaryBefore(start)) {
					size_t probe = i;
					IndependentCacheDeps::TimeCmpOp cmpOp{};
					if (consumeCmpOpAt(probe, cmpOp)) {
						while (probe < n && (expr[probe] == L' ' || expr[probe] == L'\t' || expr[probe] == L'\r' || expr[probe] == L'\n'))
							++probe;
						if (probe < n && expr[probe] == L'$') {
							const size_t vEnd = migoto::VariableTokenEnd(expr, probe + 1, true);
							if (vEnd > probe + 1 && (vEnd == n || expr[vEnd] != L'[') && isSafeTimeCmpBoundaryAfter(vEnd)) {
								if (!RecordIndependentTimeCompare(expr.substr(probe, vEnd - probe), iniNamespace, cmpOp))
									return false;
								i = vEnd;
								continue;
							}
						}
					}
				}
				if (MigotoCommandVmUtils::EqualsAsciiI(ident, L"true") ||
					MigotoCommandVmUtils::EqualsAsciiI(ident, L"false") ||
					MigotoCommandVmUtils::EqualsAsciiI(ident, L"index_count") ||
					MigotoCommandVmUtils::EqualsAsciiI(ident, L"instance_count") ||
					MigotoCommandVmUtils::EqualsAsciiI(ident, L"first_index") ||
					MigotoCommandVmUtils::EqualsAsciiI(ident, L"first_vertex") ||
					MigotoCommandVmUtils::EqualsAsciiI(ident, L"first_instance") ||
					MigotoCommandVmUtils::StartsWithAsciiI(ident, L"dxgi_format_") ||
					MigotoCommandVmUtils::StartsWithAsciiI(ident, L"d3d11_bind_")) {
					continue;
				}
				if (MigotoCommandVmUtils::EqualsAsciiI(ident, L"draw_rt_count")) {
					skipWs();
					if (i + 1 >= n || expr[i] != L'(') {
						BlockIndependentCache(__LINE__);
						return false;
					}
					++i;
					skipWs();
					if (i >= n || expr[i] != L')') {
						BlockIndependentCache(__LINE__);
						return false;
					}
					++i;
					continue;
				}
				if (MigotoCommandVmUtils::EqualsAsciiI(ident, L"ps_declares_texture")) {
					skipWs();
					if (i >= n || expr[i] != L'(') {
						BlockIndependentCache(__LINE__);
						return false;
					}
					++i;
					skipWs();
					const size_t dStart = i;
					while (i < n && isDigitFast(expr[i]))
						++i;
					if (i == dStart) {
						BlockIndependentCache(__LINE__);
						return false;
					}
					skipWs();
					if (i >= n || expr[i] != L')') {
						BlockIndependentCache(__LINE__);
						return false;
					}
					++i;
					continue;
				}
				if (ident.size() == 2 && MigotoCommandVmUtils::LowerAsciiFast(ident[0]) == L'o') {
					const wchar_t o1 = MigotoCommandVmUtils::LowerAsciiFast(ident[1]);
					if (o1 == L'd' || (o1 >= L'0' && o1 <= L'7')) {
						skipWs();
						if (o1 == L'0' && i + 2 <= n && expr[i] == L'-' && expr[i + 1] == L'>') {
							i += 2;
							skipWs();
							const size_t pStart = i;
							while (i < n && (isAlnumFast(expr[i]) || expr[i] == L'_'))
								++i;
							const std::wstring_view prop = expr.substr(pStart, i - pStart);
							if (!MigotoCommandVmUtils::EqualsAsciiI(prop, L"width") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"height") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"format") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"mips") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"depth") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"array") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"array_size") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"sample_count") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"bind_flags")) {
								BlockIndependentCache(__LINE__);
								return false;
							}
							mIndependentCacheDeps.readOutputMetadata = true;
							continue;
						}
						if (isSafeTimeCmpBoundaryBefore(start) && consumeStrictEqOp() && consumeNullIdent() &&
							isSafeTimeCmpBoundaryAfter(i)) {
							mIndependentCacheDeps.readOutputMetadata = true;
							sawNullIdentity = true;
							continue;
						}
						BlockIndependentCache(__LINE__);
						return false;
					}
				}
				if (MigotoCommandVmUtils::EqualsAsciiI(ident, L"null")) {
					if (isSafeTimeCmpBoundaryBefore(start) && consumeStrictEqOp()) {
						skipWs();
						const size_t rStart = i;
						while (i < n && (isAlnumFast(expr[i]) || expr[i] == L'_'))
							++i;
						const std::wstring_view rIdent = expr.substr(rStart, i - rStart);
						if (rIdent.size() == 2 && MigotoCommandVmUtils::LowerAsciiFast(rIdent[0]) == L'o') {
							const wchar_t o1 = MigotoCommandVmUtils::LowerAsciiFast(rIdent[1]);
							if ((o1 == L'd' || (o1 >= L'0' && o1 <= L'7')) && isSafeTimeCmpBoundaryAfter(i)) {
								mIndependentCacheDeps.readOutputMetadata = true;
								sawNullIdentity = true;
								continue;
							}
						}
						if (rIdent.size() == 2 && MigotoCommandVmUtils::LowerAsciiFast(rIdent[1]) == L's') {
							const wchar_t s0 = MigotoCommandVmUtils::LowerAsciiFast(rIdent[0]);
							if ((s0 == L'p' || s0 == L'v' || s0 == L'h' || s0 == L'd' || s0 == L'g') &&
								i + 2 < n && expr[i] == L'-' && (expr[i + 1] == L't' || expr[i + 1] == L'T')) {
								i += 2;
								const size_t dStart = i;
								while (i < n && isDigitFast(expr[i]))
									++i;
								if (i > dStart && isSafeTimeCmpBoundaryAfter(i)) {
									sawNullIdentity = true;
									continue;
								}
							}
						}
					}
					BlockIndependentCache(__LINE__);
					return false;
				}
				if (ident.size() == 2 && MigotoCommandVmUtils::LowerAsciiFast(ident[1]) == L's') {
					const wchar_t s0 = MigotoCommandVmUtils::LowerAsciiFast(ident[0]);
					if (s0 == L'p' || s0 == L'v' || s0 == L'h' || s0 == L'd' || s0 == L'g') {
						if (i + 1 < n && expr[i] == L'-' && expr[i + 1] == L'>') {
							BlockIndependentCache(__LINE__);
							return false;
						}
						if (i + 1 >= n || expr[i] != L'-' || (expr[i + 1] != L't' && expr[i + 1] != L'T')) {
							// Bare shader filter index (e.g. ps == 2): constant for the keyed (boundPso, reloadGeneration).
							continue;
						}
						i += 2;
						const size_t dStart = i;
						while (i < n && isDigitFast(expr[i]))
							++i;
						if (i == dStart) {
							BlockIndependentCache(__LINE__);
							return false;
						}
						skipWs();
						if (i + 2 <= n && expr[i] == L'-' && expr[i + 1] == L'>') {
							i += 2;
							skipWs();
							const size_t pStart = i;
							while (i < n && (isAlnumFast(expr[i]) || expr[i] == L'_'))
								++i;
							const std::wstring_view prop = expr.substr(pStart, i - pStart);
							if (!MigotoCommandVmUtils::EqualsAsciiI(prop, L"width") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"height") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"format") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"mips") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"depth") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"array") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"array_size") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"sample_count") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"bind_flags") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"byte_size") &&
								!MigotoCommandVmUtils::EqualsAsciiI(prop, L"stride")) {
								BlockIndependentCache(__LINE__);
								return false;
							}
							continue;
						}
						if (isSafeTimeCmpBoundaryBefore(start) && consumeStrictEqOp() && consumeNullIdent() &&
							isSafeTimeCmpBoundaryAfter(i)) {
							sawNullIdentity = true;
							continue;
						}
						BlockIndependentCache(__LINE__);
						return false;
					}
				}
				if (MigotoCommandVmUtils::StartsWithAsciiI(ident, L"resource")) {
					while (i < n && (isAlnumFast(expr[i]) || expr[i] == L'_' || expr[i] == L'\\'))
						++i;
					skipWs();
					if (i + 2 > n || expr[i] != L'-' || expr[i + 1] != L'>') {
						BlockIndependentCache(__LINE__);
						return false;
					}
					i += 2;
					skipWs();
					const size_t pStart = i;
					while (i < n && (iswalnum(expr[i]) || expr[i] == L'_'))
						++i;
					const std::wstring_view prop = expr.substr(pStart, i - pStart);
					if (!MigotoCommandVmUtils::EqualsAsciiI(prop, L"width") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"height") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"format") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"mips") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"depth") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"array") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"array_size") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"sample_count") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"bind_flags") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"byte_size") &&
						!MigotoCommandVmUtils::EqualsAsciiI(prop, L"stride")) {
						BlockIndependentCache(__LINE__);
						return false;
					}
					continue;
				}
				if (!mVm.localIniParams && ident.size() >= 1 && ident.size() <= 8) {
					const wchar_t c0 = MigotoCommandVmUtils::LowerAsciiFast(ident[0]);
					if (c0 == L'x' || c0 == L'y' || c0 == L'z' || c0 == L'w') {
						wchar_t tmpReg[12];
						for (size_t k = 0; k < ident.size(); ++k)
							tmpReg[k] = MigotoCommandVmUtils::LowerAsciiFast(ident[k]);
						tmpReg[ident.size()] = L'\0';
						migoto::IniParameterName reg{};
						if (migoto::ParseIniParameterName(tmpReg, reg) && reg.index >= 0 && reg.index < 512) {
							const auto *iniTbl = MigotoCommandVmUtils::GetThreadFastIniParamsTable();
							if (!iniTbl) {
								BlockIndependentCache(__LINE__);
								return false;
							}
							const unsigned off = MigotoCommandVmUtils::IniParamComponentOffset(reg);
							const size_t wIdx = off >> 6;
							const std::uint64_t bit = std::uint64_t{1} << (off & 63u);
							const float val = (iniTbl->present[wIdx].load(std::memory_order_acquire) & bit)
								? iniTbl->values[off].load(std::memory_order_relaxed)
								: 0.0f;
							RecordIndependentIniParamRead(off, val);
							continue;
						}
					}
				}
				BlockIndependentCache(__LINE__);
				return false;
			}
			BlockIndependentCache(__LINE__);
			return false;
		}
		mAllowNullIdentityInCurrentExpr = sawNullIdentity;
		return true;
	}

	void RecordIndependentCacheControlFlow(
		const Bunny::CommandListAction &action,
		const DX12InterpretedTextureActionsPlan *plan = nullptr,
		size_t index = 0) const
	{
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked)
			return;
		const std::wstring_view raw = action.rawLine.empty()
			? std::wstring_view(action.key)
			: std::wstring_view(action.rawLine);
		const std::wstring_view trimmed = MigotoIniCommandListUtils::TrimView(raw);
		if (MigotoIniCommandListUtils::EqualsI(trimmed, L"endif") ||
			MigotoIniCommandListUtils::EqualsI(trimmed, L"else"))
			return;
		auto willEvalElif = [&]() -> bool {
			return mVm.HasControlBranch() &&
				mVm.branches.back().parentActive &&
				!mVm.branches.back().branchTaken;
		};
		std::wstring_view fallbackExpr;
		if (MigotoIniCommandListUtils::StartsWithI(trimmed, L"if ")) {
			if (!mVm.Active())
				return;
			fallbackExpr = trimmed.substr(3);
		} else if (MigotoIniCommandListUtils::StartsWithI(trimmed, L"elif ")) {
			if (!willEvalElif())
				return;
			fallbackExpr = trimmed.substr(5);
		} else if (MigotoIniCommandListUtils::StartsWithI(trimmed, L"else if ")) {
			if (!willEvalElif())
				return;
			fallbackExpr = trimmed.substr(8);
		} else {
			BlockIndependentCache(__LINE__);
			return;
		}
		if (plan && index < plan->conditions.size()) {
			if (!plan->conditions[index]) {
				BlockIndependentCache(__LINE__);
				return;
			}
			if (index < plan->conditionExpressions.size() && !plan->conditionExpressions[index].empty())
				ScanIndependentCacheExpr(plan->conditionExpressions[index], action.iniNamespace);
			return;
		}
		ScanIndependentCacheExpr(fallbackExpr, action.iniNamespace);
	}

	bool RunCommandListLinks(
		const Bunny::CommandListLinks &links, bool includePost, bool postOnly = false)
	{
		return RunCommandListLinks(links, 0, includePost, nullptr, postOnly);
	}

	bool RunNamedRootBothPhases(const std::wstring &name)
	{
		const auto *config = SnapshotCommandListConfig(name);
		if (!config)
			return true;
		if (config->frameLimit) {
			observedDynamicCommandState = true;
			if (!mExecuteCommands || !config->frameLimit->Enter()) {
				mVm.computeDispatchSucceeded = false;
				return true;
			}
		}
		bool computeCompleted = true;
		if (RunCustomCompute(*config, true, &computeCompleted))
			return computeCompleted;
		if (!EnterCommandList(config->section))
			return true;
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		const DX12InterpretedTextureActionsPlan *actionPlan = nullptr;
		if (snapshot) {
			const auto plan = snapshot->commandListActionPlans.find(config);
			if (plan != snapshot->commandListActionPlans.end())
				actionPlan = &plan->second;
		}
		if (!mDescriptorTextureOverrideCachePrebuilt && (!actionPlan || actionPlan->hasDescriptorChecks)) {
			CollectDescriptorCheckTargetsFromActions(config->actions);
			if (!mDescriptorTargetScratch.empty())
				PrimeDescriptorTextureOverrideCacheForTargets(&mDescriptorTargetScratch);
		}
		CommandVmRunScope vmScope(&mVm, true, mReloadGeneration);
		// Pre and post phases of a root section (such as mixed [Present]) are independent:
		// pre handling=abort stops pre while preserving locals for post; bare handling=abort stops both.
		RunCommandListActionPass(*config, actionPlan, 0, false, nullptr, false);
		bool postCompleted = true;
		if (!actionPlan || actionPlan->hasPostEligibleActions) {
			mVm.UnwindBranches(vmScope.bodyBranchDepth);
			postCompleted = RunCommandListActionPass(*config, actionPlan, 0, true, nullptr, true);
		}
		LeaveCommandList();
		return postCompleted;
	}

	// False propagates handling=abort to the caller of a nested run.
	static bool RunKeyCommandPhase(const std::wstring &name, bool post, unsigned depth = 0, IDXGISwapChain *swapChain = nullptr);

	bool RunShaderOverride(const Bunny::ShaderOverrideConfig &config)
	{
		if (!mReplacement)
			return true;
		if (DX12ProfilingHud::IsEnabled())
			DX12ProfilingHud::AddModOpShaderOverride();
		BoolScope directDescriptorSkipScope(
			&mSkipDirectDescriptorTargetsActive,
			mSkipDirectDescriptorTargets);
		for (const std::wstring &list : config.commandLists.post)
			mReplacement->AddPostCommandList(list);
		// A matched regex may inherit an abort from an earlier link on this
		// particular shader. The section-only cache predates that match.
		const std::shared_ptr<const DX12CompiledShaderOverridePlan> compiledPlan =
			config.drawAborts.Any() ? nullptr : GetCompiledShaderOverridePlan(config.section);
		if (compiledPlan && !compiledPlan->unsupported)
			return RunCompiledShaderOverridePlan(*compiledPlan);
		const bool hasSkipAction = std::any_of(config.actions.begin(), config.actions.end(),
			[](const Bunny::CommandListAction &action) {
				return action.kind == Bunny::CommandListActionKind::HandlingSkip;
			});
		if (config.handlingSkip && (config.drawAborts.Any() || !hasSkipAction))
			SetSkip();
		if (!RunCommandListLinks(config.commandLists, 0, false, nullptr))
			return false;
		return RunActions(config.actions, 0, false, nullptr);
	}

	void QueuePostTextureOverride(
		const DX12TextureOverrideMatch &match,
		const std::unordered_map<std::wstring, double> *savedLocals = nullptr,
		const std::unordered_map<std::wstring, std::unordered_map<std::wstring, double>> *savedChildLocals = nullptr)
	{
		if (mSuppressQueuedTextureOverridePost || !mReplacement || !match.config || !match.postRuntimeEffect)
			return;
		DX12ModIaReplacement::QueuedTextureOverridePost queued;
		queued.config = match.config;
		queued.hasThisSrvTarget = match.hasThisSrvTarget;
		queued.compute = match.compute;
		queued.thisSrvBinding = match.thisSrvBinding;
		queued.matchedHash = match.matchedHash;
		queued.resourceHash = match.resourceHash;
		queued.descriptorHash = match.descriptorHash;
		queued.thisTarget = match.thisTarget;
		queued.thisResource = match.thisResource;
		queued.thisFormat = match.thisFormat;
		queued.thisExtraBindFlags = match.thisExtraBindFlags;
		if (savedLocals && !savedLocals->empty())
			queued.savedLocals = *savedLocals;
		if (savedChildLocals && !savedChildLocals->empty())
			queued.savedChildLocals = *savedChildLocals;
		mReplacement->AddQueuedPostTextureOverride(queued);
	}

	bool RunQueuedPostTextureOverride(
		const DX12ModIaReplacement::QueuedTextureOverridePost &queued)
	{
		if (!queued.config)
			return true;

		const DX12CompiledTextureOverridePlan *compiledPlanView =
			GetCompiledTextureOverridePlanPtr(*queued.config);
		const bool compiledTextureOverride =
			compiledPlanView && !compiledPlanView->hasUnsupportedCommandActions;
		if (compiledTextureOverride) {
			if (compiledPlanView->hasPostCommandListPlan &&
				!ExecuteCompiledCommandListPlan(compiledPlanView->postCommandListPlan, 0, true))
				return false;
			return true;
		}

		DX12TextureOverrideMatch match;
		match.config = queued.config;
		match.preRuntimeEffect = true;
		match.postRuntimeEffect = true;
		match.hasThisSrvTarget = queued.hasThisSrvTarget;
		match.compute = queued.compute;
		match.thisSrvBinding = queued.thisSrvBinding;
		match.matchedHash = queued.matchedHash;
		match.resourceHash = queued.resourceHash;
		match.descriptorHash = queued.descriptorHash;
		match.thisTarget = queued.thisTarget;
		match.thisResource = queued.thisResource;
		match.thisFormat = queued.thisFormat;
		match.thisExtraBindFlags = queued.thisExtraBindFlags;
		ThisMatchScope thisScope(&mCurrentThisMatch, &match);
		const auto *prevChildSeed = std::exchange(
			mCurrentChildLocalsSeed,
			queued.savedChildLocals.empty() ? nullptr : &queued.savedChildLocals);
		bool postOk = true;
		if (!queued.config->actions.empty()) {
			const auto *seed = queued.savedLocals.empty() ? nullptr : &queued.savedLocals;
			if (!RunActions(queued.config->actions, 0, true, &match, nullptr, true, seed, nullptr))
				postOk = false;
		}
		if (postOk && !queued.config->commandLists.main.empty()) {
			Bunny::CommandListLinks inheritedLinks;
			inheritedLinks.main = queued.config->commandLists.main;
			if (!RunCommandListLinks(inheritedLinks, 0, true, &match, true))
				postOk = false;
		}
		if (postOk && !queued.config->commandLists.post.empty()) {
			Bunny::CommandListLinks postLinks;
			postLinks.main = queued.config->commandLists.post;
			if (!RunCommandListLinks(postLinks, 0, true, &match, false))
				postOk = false;
		}
		mCurrentChildLocalsSeed = prevChildSeed;
		return postOk;
	}

public:
	void MarkChanged()
	{
		mChanged = true;
	}

	void SetSkip()
	{
		if (mReplacement)
			mReplacement->skip = true;
	}

	bool ResolveDraw(const Bunny::CommandListAction &action, DX12ModIaReplacement::DrawCall &draw)
	{
		observedDynamicCommandState |= !action.drawExpressions.empty();
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked && !action.drawExpressions.empty()) {
			for (const auto &[idx, text] : action.drawExpressions) {
				if (!ScanIndependentCacheExpr(text, action.iniNamespace))
					break;
			}
		}
		return ResolveDx12Draw(mVm, action, draw);
	}

	void AppendDraw(const Bunny::CommandListAction &action)
	{
		DX12_PROF_STAGE_SCOPE(DrawModAppendDraw);
		DX12ModIaReplacement::DrawCall draw;
		if (!mReplacement || !ResolveDraw(action, draw))
			return;
		AppendOrderedDraw(std::move(draw));
	}

	void AppendIndirectDraw(const Bunny::CommandListAction &action)
	{
		observedDynamicCommandState = true;
		BlockIndependentCache();
		if (!mReplacement || mVm.call.type == DrawCall::Dispatch || mVm.call.type == DrawCall::DispatchIndirect)
			return;
		const bool indexed = action.kind == Bunny::CommandListActionKind::DrawIndexedInstancedIndirect;
		const bool counted = indexed && action.argCount == 2;
		std::array<uint32_t, 5> args;
		if (!mDevice || !mCommandList || (action.argCount != 1 && !counted) ||
			!ResolveDx12CommandArguments(mVm, action, args)) {
			mReplacement->indirectDrawPreparationFailed = true;
			return;
		}
		if (!mComputeSession)
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		DX12ModIaReplacement::DrawCall draw;
		draw.indexed = indexed;
		if (action.poolReference) {
			std::wstring slotName;
			if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
					mVm, mReloadGeneration, false, false, slotName)) {
				draw.indirect = DX12CaptureIndirectDraw(mDevice, mCommandList, *mComputeSession, slotName, args[0],
					indexed, counted ? std::optional<UINT>(args[1]) : std::nullopt);
			}
		} else if (action.sourceTarget) {
			Bunny::CommandListTarget srcTarget = *action.sourceTarget;
			bool slotOk = true;
			if (srcTarget.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				slotOk = DX12ResolveDynamicSlot(mVm, srcTarget, action.iniNamespace, &dynSlot);
				if (slotOk) {
					srcTarget.slot = dynSlot;
					srcTarget.slotExpression.clear();
				}
			}
			if (slotOk) {
				Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
				DX12ThisTargetInfo thisInfo{};
				std::wstring alias;
				const bool hasThis = srcTarget.kind == Bunny::CommandListTargetKind::This &&
					ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
				DX12ComputeBufferSnapshot snap;
				if (DX12ResolveIndirectSourceSlot(mDevice, mCommandList, mComputeSession.get(),
						&mComputeResources, srcTarget, hasThis ? &thisInfo : nullptr, snap)) {
					draw.indirect = DX12CaptureIndirectDrawFromSnapshot(mDevice, mCommandList, *mComputeSession,
						snap, args[0], indexed, counted ? std::optional<UINT>(args[1]) : std::nullopt);
				}
			}
		} else {
			draw.indirect = DX12CaptureIndirectDraw(mDevice, mCommandList, *mComputeSession, action.resource, args[0],
				indexed, counted ? std::optional<UINT>(args[1]) : std::nullopt);
		}
		if (!draw.indirect) {
			mReplacement->indirectDrawPreparationFailed = true;
			return;
		}
		AppendOrderedDraw(std::move(draw));
	}

	void AppendDrawAuto()
	{
		observedDynamicCommandState = true;
		BlockIndependentCache();
		if (!mReplacement || !mDevice || !mCommandList ||
			mVm.call.type == DrawCall::Dispatch || mVm.call.type == DrawCall::DispatchIndirect)
			return;
		D3D12_VERTEX_BUFFER_VIEW vb0{};
		bool hasVb0 = false;
		if (const auto *slot0 = FindIaVertexSlot(mCurrentIaState, 0); slot0 && slot0->vertexView.BufferLocation) {
			vb0 = slot0->vertexView;
			hasVb0 = true;
		} else if (const auto *st = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
			st && st->ia.hasVertexBuffer[0] && st->ia.vertexBuffers[0].BufferLocation) {
			vb0 = st->ia.vertexBuffers[0];
			hasVb0 = true;
		}
		if (!hasVb0 || !vb0.StrideInBytes || vb0.SizeInBytes < vb0.StrideInBytes)
			return;
		if (!mComputeSession)
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		DX12ModIaReplacement::DrawCall draw;
		draw.indexed = false;
		draw.explicitInstances = true;
		draw.instanceCount = 1;
		draw.firstInstance = 0;
		draw.indirect = DX12CaptureDrawAuto(mDevice, mCommandList, *mComputeSession,
			vb0.BufferLocation, vb0.SizeInBytes, vb0.StrideInBytes);
		if (!draw.indirect)
			return;
		AppendOrderedDraw(std::move(draw));
	}

	void ApplyGpuDrawGate(const Bunny::CommandListAction &action)
	{
		if (!mReplacement)
			return;
		observedDynamicCommandState = true;
		BlockIndependentCache();
		mReplacement->gpuDrawGate.emplace();
		if (mExecuteCommands && mComputeSession && mVm.computeDispatchSucceeded)
			*mReplacement->gpuDrawGate = DX12CaptureGpuDrawGate(mCommandList, *mComputeSession, action.resource);
		MarkChanged();
	}

	bool RunLinkedDrawList(const Bunny::CommandListAction &action, const Bunny::CommandListConfig &config,
		int depth, bool includePost, const DX12TextureOverrideMatch *thisMatch, bool postOnly = false)
	{
		if (!action.batchDraws || !mReplacement || includePost)
			return RunCommandList(config, depth, includePost, thisMatch, postOnly);
		const size_t first = mReplacement->draws.size();
		const size_t dispatchCount = mReplacement->dispatches.size();
		const bool previousDirectLayout = mUseDirectDrawLayout;
		if (action.preferDirectDrawBatch && DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) &&
			!DX12StageGates::CompleteLogicalViews())
			mUseDirectDrawLayout = true;
		const bool completed = RunCommandList(config, depth, includePost, thisMatch, postOnly);
		mUseDirectDrawLayout = previousDirectLayout;
		if (mComputeSession && std::any_of(mReplacement->draws.begin() + first, mReplacement->draws.end(),
			[](const auto &draw) { return bool(draw.indirect); }))
			return completed;
		if (action.preferDirectDrawBatch && mReplacement->draws.size() > first + 2 &&
			mReplacement->dispatches.size() == dispatchCount) {
			mReplacement->draws[first].directBatchDrawCount = mReplacement->draws.size() - first;
			return completed;
		}
		if (action.preferDirectDrawBatch && mReplacement->draws.size() == first + 1 &&
			mReplacement->dispatches.size() == dispatchCount && mReplacement->draws[first].indexed &&
			mReplacement->draws[first].fromCaller) {
			mReplacement->draws[first].preferDirectBatch = true;
			return completed;
		}
		if (mReplacement->draws.size() == first + 2 &&
			mReplacement->dispatches.size() == dispatchCount) {
			mReplacement->draws[first].batchWithNext = true;
			mReplacement->draws[first].preferDirectBatch = action.preferDirectDrawBatch;
		}
		return completed;
	}

	void FlushInputLayout()
	{
		if (mPendingLayout.empty())
			return;
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
		if (runtime && mReplacement)
			DX12UpdateCallerInputLayout(runtime->pipelineState, runtime->boundReplacement.get(), mPendingLayout, mActiveLayout,
				mActiveLayoutPipeline);
		mPendingLayout.clear();
	}

	DX12CallerTargetKey BuildCallerTargetKey(bool includeDepthFilterRevert = false) const
	{
		DX12CallerTargetKey key{};
		if (mStreamOutputOverride.Any())
			key.hasStreamOutput = true;
		if (mOutputOverride.rtMask != 0) {
			key.hasRenderTargets = true;
			UINT count = 0;
			for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
				if ((mOutputOverride.rtMask & (1u << slot)) && mOutputOverride.rts[slot].ptr) {
					key.rtvFormats[slot] = mOutputOverride.rtFormats[slot];
					count = slot + 1;
				}
			}
			key.numRenderTargets = count;
		}
		if (mOutputOverride.hasDepth) {
			key.hasDepthTarget = true;
			key.dsvFormat = mOutputOverride.dsv.ptr ? mOutputOverride.dsvFormat : DXGI_FORMAT_UNKNOWN;
		}
		if (includeDepthFilterRevert)
			key.revertStageMask = mDepthFilterRevertStageMask;
		return key;
	}

	void SetDepthFilterRevertStageMask(uint8_t mask)
	{
		mDepthFilterRevertStageMask = mask;
	}

	bool HasOriginalCallerPipelineWork() const
	{
		return !mCallerGraphicsStates.empty() || mOutputOverride.Any() || mStreamOutputOverride.Any() ||
			!mPendingLayout.empty() || !mActiveLayout.empty();
	}

	void ApplyCallerPipelineToDraw(DX12ModIaReplacement::DrawCall &draw,
		const std::vector<const Bunny::DX12CustomShaderElementSpec *> &states,
		bool isOriginalDraw = false)
	{
		const DX12CallerTargetKey targetKey = BuildCallerTargetKey(isOriginalDraw);
		const bool hasStates = !states.empty();
		if (!hasStates && !targetKey.Any())
			return;
		observedDynamicCommandState = true;
		for (const auto *state : states) {
			if (state->rasterizerStateMerge.has_value() && !*state->rasterizerStateMerge)
				draw.scissorEnable = state->scissorEnable.value_or(false);
			else if (state->scissorEnable.has_value())
				draw.scissorEnable = state->scissorEnable;
			if (state->deferToRenderPassEnd)
				draw.deferToRenderPassEnd = true;
			if (state->hasTopology)
				draw.callerTopology = Bunny::DX12CustomShaderPipelineAssembler::TopologyForBind(
					state->topology, state->patchControlPoints);
		}
		draw.requiresCallerPipeline = std::any_of(states.begin(), states.end(),
			[](const auto *state) {
				return state->hasStage[0] || state->hasStage[1] || state->hasStage[2] ||
					state->hasStage[3] || state->hasStage[4] || state->stencilRef.has_value() ||
					!state->streamOutputDecl.empty() || state->streamOutputStrideCount > 0 ||
					state->streamOutputRasterizedStream.has_value();
			});
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
		if (runtime) {
			const auto resolved = DX12ResolveCallerGraphicsPipelineFull(runtime->GamePipeline(),
				runtime->boundReplacement.get(), states, mActiveLayout,
				targetKey.Any() ? &targetKey : nullptr);
			if (resolved.pipeline) {
				draw.callerPipeline = resolved.pipeline;
				draw.callerRootSignature = resolved.rootSignature;
				draw.iniParamsRootParam = resolved.iniParamsRootParam;
				draw.iniParamsTableSlot = resolved.iniParamsTableSlot;
				draw.auxSrvRootParam = resolved.auxSrvRootParam;
				draw.auxSrvCount = resolved.auxSrvCount;
				draw.iniParamsIsBuffer = resolved.iniParamsIsBuffer;
				draw.iniParamsIsRootCbv = resolved.iniParamsIsRootCbv;
				draw.hasSamplerTableOverride = resolved.hasSamplerTableOverride;
				draw.samplerOverrideMode = resolved.samplerOverrideMode;
				draw.sampler0IsComparison = resolved.sampler0IsComparison;
				if (resolved.iniParamsRootParam != UINT_MAX || resolved.iniParamsTableSlot >= 0)
					draw.callerIniParams = SnapshotDx12ElementIniParams();
				if (resolved.auxSrvRootParam != UINT_MAX && resolved.auxSrvCount > 0) {
					PopulateCallerAuxSrvViews(states.data(), states.size(), resolved.auxSrvCount, draw.callerAuxSrvViews);
				}
				for (const auto *state : states) {
					if (state->blendStateMerge.has_value() && !*state->blendStateMerge) {
						for (unsigned i = 0; i < draw.blendFactor.size(); ++i) {
							draw.blendFactor[i] = (state->blendFactorMask & (1u << i)) ?
								state->blendFactor[i] : 0.0f;
						}
						draw.blendFactorMask = 0xFu;
					} else {
						for (unsigned i = 0; i < draw.blendFactor.size(); ++i) {
							if (state->blendFactorMask & (1u << i))
								draw.blendFactor[i] = state->blendFactor[i];
						}
						draw.blendFactorMask |= state->blendFactorMask;
					}
					if (state->depthStencilStateMerge.has_value() && !*state->depthStencilStateMerge)
						draw.stencilRef = state->stencilRef.value_or(0u);
					else if (state->stencilRef)
						draw.stencilRef = state->stencilRef;
				}
				if (mDynamicBlendFactorMask) {
					for (unsigned i = 0; i < draw.blendFactor.size(); ++i) {
						if (mDynamicBlendFactorMask & (1u << i))
							draw.blendFactor[i] = mDynamicBlendFactor[i];
					}
					draw.blendFactorMask |= mDynamicBlendFactorMask;
				}
			} else if (!draw.requiresCallerPipeline) {
				draw.callerPipeline = mActiveLayoutPipeline;
			}
		}
	}

	void PrepareOriginalDraw()
	{
		FlushAllSavedCallerSrvSlots();
		if (mReplacement) {
			if (mOutputOverride.Any())
				mReplacement->outputOverride = std::make_shared<const DX12ModIaReplacement::OutputOverrideState>(mOutputOverride);
			if (mStreamOutputOverride.Any())
				mReplacement->streamOutputOverride = std::make_shared<const DX12ModIaReplacement::StreamOutputOverrideState>(mStreamOutputOverride);
			if (mViewportOverride.has_value())
				mReplacement->viewportOverride = mViewportOverride;
			if (!mGraphicsRootCbvPatches.empty())
				mReplacement->graphicsRootCbvPatches = mGraphicsRootCbvPatches;
		}
		if (mReplacement && !mReplacement->skip) {
			FlushInputLayout();
			auto &draw = mReplacement->originalDraw;
			draw.callerPipeline = mActiveLayoutPipeline;
			draw.unbindRenderTargets = mUnbindRenderTargets;
			if (mOutputOverride.Any())
				draw.outputOverride = mReplacement->outputOverride;
			if (mStreamOutputOverride.Any())
				draw.streamOutputOverride = mReplacement->streamOutputOverride;
			if (mViewportOverride.has_value())
				draw.viewportOverride = mViewportOverride;
			if (!mGraphicsRootCbvPatches.empty())
				draw.graphicsRootCbvPatches = mGraphicsRootCbvPatches;
			if (!mCallerGraphicsStates.empty() || mOutputOverride.Any() || mStreamOutputOverride.Any() || mDepthFilterRevertStageMask != 0)
				ApplyCallerPipelineToDraw(draw, mCallerGraphicsStates, true);
			if (mOrderedGraphicsSrvPatches && !mOrderedGraphicsSrvPatches->empty()) {
				// With a single game draw the normal mirror path can consume the
				// final vector directly. Explicit draws keep their own snapshots.
				if (mReplacement->draws.empty() && mReplacement->drawSrvPatches.empty() && mOrderedGraphicsSrvPatches.use_count() == 1)
					mReplacement->drawSrvPatches = std::move(*mOrderedGraphicsSrvPatches);
				else
					draw.orderedSrvPatches = mOrderedGraphicsSrvPatches;
			}
		}
	}

	std::shared_ptr<const DX12ModIaReplacement::IaOverrideState> SnapshotCurrentIaOverride() const
	{
		auto state = std::make_shared<DX12ModIaReplacement::IaOverrideState>();
		if (!mReplacement)
			return state;
		state->hasIndexBuffer = mReplacement->hasIndexBuffer;
		state->indexBuffer = mReplacement->indexBuffer;
		state->vertexBufferStartSlot = mReplacement->vertexBufferStartSlot;
		state->vertexBuffers = mReplacement->vertexBuffers;
		state->nullVertexBufferMask = mReplacement->nullVertexBufferMask;
		for (const auto &barrier : mReplacement->uavIaBarriers) {
			if (!barrier.resource)
				continue;
			if (barrier.iaState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
				(barrier.iaState & (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))) {
				state->uavIaBarriers.push_back(barrier);
				continue;
			}
			const auto desc = barrier.resource->GetDesc();
			if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
				continue;
			const UINT64 baseVa = barrier.resource->GetGPUVirtualAddress();
			const UINT64 endVa = baseVa + desc.Width;
			bool referenced = state->hasIndexBuffer &&
				state->indexBuffer.BufferLocation >= baseVa &&
				state->indexBuffer.BufferLocation < endVa;
			if (!referenced) {
				for (const auto &vb : state->vertexBuffers) {
					if (vb.BufferLocation >= baseVa && vb.BufferLocation < endVa) {
						referenced = true;
						break;
					}
				}
			}
			if (referenced)
				state->uavIaBarriers.push_back(barrier);
		}
		return state;
	}

	void PrepareForIaMutation()
	{
		if (!mReplacement || mReplacement->draws.empty()) {
			mCurrentIaOverride.reset();
			return;
		}
		observedDynamicCommandState = true;
		if (!mReplacement->uavIaBarriers.empty() || !mGameVertexBuffers.empty())
			BlockIndependentCache();
		if (!mReplacement->hasPerDrawIaOverride) {
			if (mPendingResourceViews && !mPendingResourceViews->empty()) {
				mChanged |= ApplyPendingResourceViewsForCommandList(mDevice, mCommandList, mCurrentIaState,
					*mPendingResourceViews, mReplacement);
				mPendingResourceViews->clear();
			}
			const auto preSplit = SnapshotCurrentIaOverride();
			for (auto &existingDraw : mReplacement->draws) {
				if (!existingDraw.iaOverride)
					existingDraw.iaOverride = preSplit;
			}
			mReplacement->hasPerDrawIaOverride = true;
		}
		mCurrentIaOverride.reset();
	}

	void AppendOrderedDraw(DX12ModIaReplacement::DrawCall draw)
	{
		FlushInputLayout();
		draw.callerPipeline = mActiveLayoutPipeline;
		draw.unbindRenderTargets = mUnbindRenderTargets;
		if (mReplacement && mReplacement->hasPerDrawIaOverride) {
			if (!mCurrentIaOverride)
				mCurrentIaOverride = SnapshotCurrentIaOverride();
			draw.iaOverride = mCurrentIaOverride;
		}
		if (mOutputOverride.Any())
			draw.outputOverride = std::make_shared<const DX12ModIaReplacement::OutputOverrideState>(mOutputOverride);
		if (mStreamOutputOverride.Any())
			draw.streamOutputOverride = std::make_shared<const DX12ModIaReplacement::StreamOutputOverrideState>(mStreamOutputOverride);
		if (mViewportOverride.has_value())
			draw.viewportOverride = mViewportOverride;
		if (!mGraphicsRootCbvPatches.empty())
			draw.graphicsRootCbvPatches = mGraphicsRootCbvPatches;
		draw.orderedSrvPatches = mOrderedGraphicsSrvPatches;
		if (draw.orderedSrvPatches)
			observedDynamicCommandState = true;
		if (!mCallerGraphicsStates.empty() || mOutputOverride.Any() || mStreamOutputOverride.Any())
			ApplyCallerPipelineToDraw(draw, mCallerGraphicsStates);
		mReplacement->hasBeforeDraws |= draw.beforeOriginal;
		mReplacement->draws.push_back(std::move(draw));
		MarkChanged();
	}

	void AppendDispatch(const Bunny::CommandListAction &action)
	{
		if (!mReplacement)
			return;
		observedDynamicCommandState |= !action.drawExpressions.empty();
		BlockIndependentCache();
		std::array<UINT, 3> groups;
		if (!ResolveDx12Dispatch(mVm, action, groups))
			return;
		mReplacement->dispatches.push_back({groups[0], groups[1], groups[2]});
		MarkChanged();
	}

	void AppendIndirectDispatch(const Bunny::CommandListAction &action)
	{
		observedDynamicCommandState = true;
		if (!mReplacement || !mDevice || !mCommandList)
			return;
		std::array<uint32_t, 5> args{};
		if (action.argCount != 1 || !ResolveDx12CommandArguments(mVm, action, args))
			return;
		if (!mComputeSession)
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		std::shared_ptr<const DX12IndirectCommand::Draw> indirect;
		if (action.poolReference) {
			std::wstring slotName;
			if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
					mVm, mReloadGeneration, false, false, slotName)) {
				indirect = DX12CaptureIndirectDispatch(mDevice, mCommandList, *mComputeSession, slotName, args[0]);
			}
		} else if (action.sourceTarget) {
			Bunny::CommandListTarget srcTarget = *action.sourceTarget;
			bool slotOk = true;
			if (srcTarget.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				slotOk = DX12ResolveDynamicSlot(mVm, srcTarget, action.iniNamespace, &dynSlot);
				if (slotOk) {
					srcTarget.slot = dynSlot;
					srcTarget.slotExpression.clear();
				}
			}
			if (slotOk) {
				Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
				DX12ThisTargetInfo thisInfo{};
				std::wstring alias;
				const bool hasThis = srcTarget.kind == Bunny::CommandListTargetKind::This &&
					ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
				DX12ComputeBufferSnapshot snap;
				if (DX12ResolveIndirectSourceSlot(mDevice, mCommandList, mComputeSession.get(),
						&mComputeResources, srcTarget, hasThis ? &thisInfo : nullptr, snap)) {
					indirect = DX12CaptureIndirectDispatchFromSnapshot(mDevice, mCommandList, *mComputeSession, snap, args[0]);
				}
			}
		} else {
			const std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
			const std::wstring resolvedRes = ResolveLocalResourceAlias(stripped);
			if (!resolvedRes.empty())
				indirect = DX12CaptureIndirectDispatch(mDevice, mCommandList, *mComputeSession, resolvedRes, args[0]);
		}
		if (!indirect)
			return;
		DX12ModIaReplacement::DispatchCall call;
		call.indirect = std::move(indirect);
		mReplacement->dispatches.push_back(std::move(call));
		MarkChanged();
	}

	void AppendResourceViews(
		const std::wstring &indexResource,
		const std::vector<DX12CompiledVertexResourceBinding> &vertexResources)
	{
		const bool hasLocalAliases = !mLocalResourceAliases.empty();
		const bool hasAliases = gResourceAliases.HasAny();
		std::wstring resolvedIndex;
		auto resolveIaName = [&](const std::wstring &raw) -> std::wstring {
			std::wstring cur = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(raw);
			if (hasLocalAliases && !cur.empty()) {
				bool wasLocal = false;
				const auto local = ResolveLocalResourceAlias(cur, &wasLocal);
				if (wasLocal)
					cur = local;
			}
			if (hasAliases && !cur.empty())
				cur = gResourceAliases.Resolve(cur);
			return cur;
		};
		const std::wstring &effectiveIndex = !indexResource.empty() ?
			(resolvedIndex = resolveIaName(indexResource)) : indexResource;
		std::vector<DX12CompiledVertexResourceBinding> resolvedVertices;
		const std::vector<DX12CompiledVertexResourceBinding> *effectiveVertices = &vertexResources;
		if (!vertexResources.empty()) {
			resolvedVertices = vertexResources;
			for (auto &binding : resolvedVertices)
				binding.resource = resolveIaName(binding.resource);
			effectiveVertices = &resolvedVertices;
		}
		if (!effectiveIndex.empty() || !effectiveVertices->empty()) {
			InvalidateTargetCaches();
			PrepareForIaMutation();
		}
		ApplyIaStateResourceOverrides(effectiveIndex, *effectiveVertices);
		if (mPendingResourceViews && (!mReplacement || !mReplacement->hasPerDrawIaOverride)) {
			const auto hasSessionSnapshot = [this](const std::wstring &name) {
				if (!mComputeSession || mComputeSession->snapshots.empty() || name.empty())
					return false;
				const auto stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(name);
				const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(stripped) : stripped;
				const auto it = mComputeSession->snapshots.find(Bunny::IniDocumentText::ToLower(resolved));
				return it != mComputeSession->snapshots.end() && it->second.resource != nullptr;
			};
			const bool scoped = hasSessionSnapshot(effectiveIndex) ||
				std::any_of(effectiveVertices->begin(), effectiveVertices->end(), [&](const auto &binding) {
					return DX12FindComputeVertexBuffer(mCommandList, mComputeSession.get(), binding.resource) ||
						hasSessionSnapshot(binding.resource);
				});
			if (!scoped) {
				mPendingResourceViews->push_back({effectiveIndex, *effectiveVertices});
				return;
			}
			mChanged |= ApplyPendingResourceViewsForCommandList(mDevice, mCommandList, mCurrentIaState,
				*mPendingResourceViews, mReplacement);
			mPendingResourceViews->clear();
		}
		mChanged |= AppendResourceViewsForCommandList(
			mDevice, mCommandList, mCurrentIaState, effectiveIndex, *effectiveVertices, mReplacement, mComputeSession.get());
		if (mReplacement && !mReplacement->uavIaBarriers.empty())
			observedDynamicCommandState = true;
	}

	void ApplyIaStateResourceOverrides(
		const std::wstring &indexResource,
		const std::vector<DX12CompiledVertexResourceBinding> &vertexResources)
	{
		if (!mDevice)
			return;
		if (!indexResource.empty()) {
			if (MigotoIniCommandListUtils::EqualsI(indexResource, L"null")) {
				mCurrentIaState.hasIndexBuffer = false;
				mCurrentIaState.indexView = {};
				mCurrentIaState.indexHash = 0;
				std::erase_if(mAssignedIa, [](const auto &entry) { return !entry.first.has_value(); });
			} else {
				const auto resource = EnsureLoadedResourceForPreSkin(mDevice, indexResource);
				if (resource && resource->resource) {
					const auto fallback = mCurrentIaState.hasIndexBuffer && mCurrentIaState.indexView.Format != DXGI_FORMAT_UNKNOWN ?
						mCurrentIaState.indexView.Format : DXGI_FORMAT_R32_UINT;
					RememberIaAllocation(std::nullopt, indexResource, nullptr);
					mCurrentIaState.indexView = resource->IndexView(fallback);
					mCurrentIaState.hasIndexBuffer = true;
					// Computed lazily on demand if CheckTextureOverride = ib runs;
					// avoids ~240 unwrapped-device buffer hash lookups + gResourceLock scans/frame.
					mCurrentIaState.indexHash = 0;
				}
			}
		}

		for (const DX12CompiledVertexResourceBinding &item : vertexResources) {
			if (item.slot >= 32)
				continue;
			if (MigotoIniCommandListUtils::EqualsI(item.resource, L"null")) {
				std::erase_if(mCurrentIaState.vertexBuffers, [&](const DX12IaBufferHash &vb) { return vb.slot == item.slot; });
				std::erase_if(mAssignedIa, [&](const auto &entry) { return entry.first == item.slot; });
				continue;
			}
			const auto *written = DX12FindComputeVertexBuffer(mCommandList, mComputeSession.get(), item.resource);
			observedDynamicCommandState |= written != nullptr;
			if (written != nullptr)
				BlockIndependentCache();
			const auto resource = written ? DX12LoadedResourceRead{} : EnsureLoadedResourceForPreSkin(mDevice, item.resource);
			if (!written && (!resource || !resource->resource))
				continue;
			const auto *original = FindIaVertexSlot(mCurrentIaState, item.slot);
			const UINT bufferStride = written ?
				(written->view.format == DXGI_FORMAT_UNKNOWN ? written->view.stride : 0) : resource->stride;
			const UINT stride = bufferStride ? bufferStride : (original ? original->vertexView.StrideInBytes : 0);
			const UINT64 width = written ? written->view.byteWidth : resource->byteWidth;
			if (written && (!written->view.resource || !stride || width > UINT_MAX || width % stride))
				continue;
			auto *buffer = written ? written->view.resource.Get() : resource->resource;
			DX12IaBufferHash *existing = nullptr;
			for (DX12IaBufferHash &buffer : mCurrentIaState.vertexBuffers) {
				if (buffer.slot == item.slot) {
					existing = &buffer;
					break;
				}
			}
			DX12IaBufferHash created = {};
			if (!existing) {
				created.slot = item.slot;
				mCurrentIaState.vertexBuffers.push_back(created);
				existing = &mCurrentIaState.vertexBuffers.back();
			}
			RememberIaAllocation(item.slot, item.resource, written ? written->view.resource.Get() : nullptr,
				written ? written->state : D3D12_RESOURCE_STATE_GENERIC_READ);
			existing->slot = item.slot;
			existing->vertexView.BufferLocation = buffer->GetGPUVirtualAddress() + (written ? written->view.resourceOffset : 0);
			existing->vertexView.SizeInBytes = static_cast<UINT>(
				(std::min)(width, static_cast<UINT64>(UINT_MAX)));
			existing->vertexView.StrideInBytes = stride;
			existing->hash = 0;
		}
	}

	bool CurrentGraphicsSrvBindings(const Bunny::CommandListTarget &target,
		std::vector<DX12CurrentShaderResourceBinding> &bindings) const
	{
		const auto *state = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
		const auto epoch = DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed);
		if (!state || !state->srvObservations[0].HasSignature(epoch) || !state->srvObservations[0].heap)
			return false;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(mCommandList, false,
			D3D12_DESCRIPTOR_RANGE_TYPE_SRV, target.slot, 0, &bindings, DX12ShaderStageAccess(target.stage).second))
			return false;
		std::erase_if(bindings, [&](const auto &binding) {
			return !state->srvObservations[0].CanRead(epoch, binding.rootParameterIndex, false) ||
				!DescriptorBindingMatchesTarget(binding, target);
		});
		return !bindings.empty();
	}

	static const char *GraphicsSrvPatchSource(const Bunny::CommandListTarget &target)
	{
		switch (target.stage) {
		case Bunny::CommandListShaderStage::Vertex:   return "vs-t";
		case Bunny::CommandListShaderStage::Hull:     return "hs-t";
		case Bunny::CommandListShaderStage::Domain:   return "ds-t";
		case Bunny::CommandListShaderStage::Geometry: return "gs-t";
		case Bunny::CommandListShaderStage::Pixel:    return "ps-t";
		default:                                      return "cs-t";
		}
	}

	// A null assignment needs a real descriptor of the destination's type.
	void QueueGraphicsSrv(const Bunny::CommandListTarget &target, const std::wstring &name,
		const std::shared_ptr<const DX12TextureView> &view)
	{
		if (!mReplacement)
			return;
		std::vector<DX12CurrentShaderResourceBinding> native;
		if (!CurrentGraphicsSrvBindings(target, native))
			return;
		std::vector<DX12DrawSrvPatchRequest> requests;
		for (const auto &binding : native) {
			if (!DX12DrawSrvReplacementUtils::BindingCanBePatched(binding))
				continue;
			auto selected = view ? view : DX12DrawTextureCaptureUtils::NullView(mDevice, mCommandList,
				target, binding.hasDescriptor ? &binding.descriptor : nullptr, mReloadGeneration);
			DX12DrawSrvReplacementUtils::AddOrReplaceRequest(binding, selected, name, false, GraphicsSrvPatchSource(target), &requests);
		}
		if (!requests.empty())
			DX12DrawSrvReplacementUtils::QueueRequests(requests, &WritableOrderedSrvPatches());
	}

	void ApplySetViewportFromResource(ID3D12Resource *resource)
	{
		if (!resource)
			return;
		const auto desc = resource->GetDesc();
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width == 0)
			return;
		const float w = static_cast<float>(desc.Width);
		const float h = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1.0f : static_cast<float>((std::max)(UINT{1}, desc.Height));
		mViewportOverride = D3D12_VIEWPORT{ 0.0f, 0.0f, w, h, 0.0f, 1.0f };
		observedDynamicCommandState = true;
		MarkChanged();
	}

	bool ApplyGraphicsCbvSnapshot(
		const Bunny::CommandListTarget &target,
		const DX12ComputeBufferSnapshot &snap,
		const std::wstring &label)
	{
		if (!mDevice || !mCommandList || !mReplacement || !snap.resource || !snap.byteWidth)
			return false;
		if (target.kind != Bunny::CommandListTargetKind::ConstantBuffer || !Bunny::IsGraphicsShaderStage(target.stage))
			return false;
		const auto visibility = DX12ShaderStageAccess(target.stage).first;
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				mCommandList, false, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, target.slot, 0, &bindings,
				DX12ShaderStageAccess(target.stage).second))
			return false;
		const UINT alignedSize = static_cast<UINT>(((std::min)(snap.byteWidth, UINT64{D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16}) + 255u) & ~255ull);
		const auto desc = snap.resource->GetDesc();
		if (snap.resourceOffset % 256 != 0 || snap.resourceOffset >= desc.Width)
			return false;
		Microsoft::WRL::ComPtr<ID3D12Resource> backing = snap.resource;
		UINT64 cbOffset = snap.resourceOffset;
		D3D12_HEAP_PROPERTIES srcHeapProps{};
		const bool isUploadHeap =
			SUCCEEDED(snap.resource->GetHeapProperties(&srcHeapProps, nullptr)) &&
			srcHeapProps.Type == D3D12_HEAP_TYPE_UPLOAD;
		const bool needsTailPad = cbOffset + alignedSize > desc.Width;
		const bool needsStateCopy = !snap.immutableUpload && !isUploadHeap &&
			(snap.readState & D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) == 0;
		if (needsTailPad || needsStateCopy) {
			const UINT copyBytes = static_cast<UINT>((std::min)(snap.byteWidth, desc.Width - snap.resourceOffset));
			bool copiedCpu = false;
			Microsoft::WRL::ComPtr<ID3D12Resource> padded;
			if (snap.immutableUpload && needsTailPad) {
				// Tail-pad into an upload buffer when the static source buffer is shorter than the 256B-aligned CBV window.
				D3D12_HEAP_PROPERTIES upProps{ D3D12_HEAP_TYPE_UPLOAD };
				upProps.CreationNodeMask = upProps.VisibleNodeMask = 1;
				D3D12_RESOURCE_DESC upDesc{};
				upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				upDesc.Width = alignedSize;
				upDesc.Height = 1;
				upDesc.DepthOrArraySize = 1;
				upDesc.MipLevels = 1;
				upDesc.SampleDesc.Count = 1;
				upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				if (FAILED(mDevice->CreateCommittedResource(&upProps, D3D12_HEAP_FLAG_NONE, &upDesc,
						D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&padded))))
					return false;
				void *dst = nullptr;
				const D3D12_RANGE noRead{ 0, 0 };
				if (FAILED(padded->Map(0, &noRead, &dst)) || !dst)
					return false;
				std::memset(dst, 0, alignedSize);
				copiedCpu = DX12ReadImmutableBufferBytes(snap, snap.resourceOffset, copyBytes, dst);
				padded->Unmap(0, nullptr);
			}
			if (!copiedCpu) {
				// GPU-written (UAV / compute snapshot) or DEFAULT-heap buffer needing CBV state / 256B alignment:
				// copy on GPU into a dedicated 256B-aligned DEFAULT CBV buffer and restore source state.
				auto *nativeList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(mCommandList));
				auto *st = nativeList ? DX12CommandListRuntime::GetStatePtrFast(nativeList) : nullptr;
				if (!nativeList || (st && st->inRenderPass))
					return false;
				D3D12_HEAP_PROPERTIES defProps{ D3D12_HEAP_TYPE_DEFAULT };
				defProps.CreationNodeMask = defProps.VisibleNodeMask = 1;
				D3D12_RESOURCE_DESC defDesc{};
				defDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				defDesc.Width = alignedSize;
				defDesc.Height = 1;
				defDesc.DepthOrArraySize = 1;
				defDesc.MipLevels = 1;
				defDesc.SampleDesc.Count = 1;
				defDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				Microsoft::WRL::ComPtr<ID3D12Resource> defPadded;
				if (FAILED(mDevice->CreateCommittedResource(&defProps, D3D12_HEAP_FLAG_NONE, &defDesc,
						D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&defPadded))))
					return false;
				ID3D12Resource *srcRaw = DX12WrapperRuntimeUtils::UnwrapResource(snap.resource.Get());
				const D3D12_RESOURCE_STATES srcState = (snap.immutableUpload || isUploadHeap)
					? D3D12_RESOURCE_STATE_GENERIC_READ
					: snap.readState;
				const bool transitionSrc = !isUploadHeap && (srcState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
				DX12InternalReplayScope replay;
				if (transitionSrc) {
					D3D12_RESOURCE_BARRIER toCopy{};
					toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					toCopy.Transition = { srcRaw, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						srcState, D3D12_RESOURCE_STATE_COPY_SOURCE };
					nativeList->ResourceBarrier(1, &toCopy);
				}
				if (copyBytes > 0)
					nativeList->CopyBufferRegion(defPadded.Get(), 0, srcRaw, snap.resourceOffset, copyBytes);
				D3D12_RESOURCE_BARRIER afterBarriers[2]{};
				UINT afterCount = 0;
				afterBarriers[afterCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				afterBarriers[afterCount].Transition = { defPadded.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
					D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
				++afterCount;
				if (transitionSrc) {
					afterBarriers[afterCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					afterBarriers[afterCount].Transition = { srcRaw, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_COPY_SOURCE, srcState };
					++afterCount;
				}
				nativeList->ResourceBarrier(afterCount, afterBarriers);
				DX12RetainRecordedPipelineObject(nativeList, st, snap.resource.Get());
				padded = std::move(defPadded);
			}
			backing = std::move(padded);
			cbOffset = 0;
		}
		const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = backing->GetGPUVirtualAddress() + cbOffset;
		bool applied = false;
		std::vector<DX12DrawSrvPatchRequest> tableRequests;
		for (const auto &binding : bindings) {
			if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && binding.shaderVisibility != visibility)
				continue;
			if (binding.rootDescriptor) {
				auto it = std::find_if(mGraphicsRootCbvPatches.begin(), mGraphicsRootCbvPatches.end(),
					[&](const auto &p) { return p.rootParameterIndex == binding.rootParameterIndex; });
				if (it == mGraphicsRootCbvPatches.end()) {
					mGraphicsRootCbvPatches.push_back({ binding.rootParameterIndex, gpuVa, binding.gpuVirtualAddress, backing });
				} else {
					it->gpuVa = gpuVa;
					it->retainedResource = backing;
				}
				applied = true;
			} else if (DX12DrawSrvReplacementUtils::BindingCanBePatched(binding)) {
				Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
				if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(mDevice, heap.GetAddressOf()))
					continue;
				D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{ gpuVa, alignedSize };
				mDevice->CreateConstantBufferView(&cbvDesc, heap->GetCPUDescriptorHandleForHeapStart());
				D3D12_SHADER_RESOURCE_VIEW_DESC dummyDesc{};
				auto cbvView = std::make_shared<DX12TextureView>(mDevice, backing.Get(), dummyDesc, heap.Get(), 0);
				DX12DrawSrvReplacementUtils::AddOrReplaceRequest(binding, cbvView, label.empty() ? L"<cbv>" : label, false, "cbv", &tableRequests);
				applied = true;
			}
		}
		if (!tableRequests.empty())
			DX12DrawSrvReplacementUtils::QueueRequests(tableRequests, &WritableOrderedSrvPatches());
		if (applied) {
			observedDynamicCommandState = true;
			MarkChanged();
		}
		return applied;
	}

	bool ApplyGraphicsCbvNull(const Bunny::CommandListTarget &target)
	{
		if (!mDevice || !mCommandList || !mReplacement)
			return false;
		if (target.kind != Bunny::CommandListTargetKind::ConstantBuffer || !Bunny::IsGraphicsShaderStage(target.stage))
			return false;
		const auto visibility = DX12ShaderStageAccess(target.stage).first;
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				mCommandList, false, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, target.slot, 0, &bindings,
				DX12ShaderStageAccess(target.stage).second))
			return false;
		Microsoft::WRL::ComPtr<ID3D12Resource> zeroCbv;
		constexpr UINT64 kNullCbvBytes = 4096;
		auto ensureZeroCbv = [&]() -> ID3D12Resource * {
			if (zeroCbv)
				return zeroCbv.Get();
			D3D12_HEAP_PROPERTIES upProps{ D3D12_HEAP_TYPE_UPLOAD };
			upProps.CreationNodeMask = upProps.VisibleNodeMask = 1;
			D3D12_RESOURCE_DESC upDesc{};
			upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			upDesc.Width = kNullCbvBytes;
			upDesc.Height = 1;
			upDesc.DepthOrArraySize = 1;
			upDesc.MipLevels = 1;
			upDesc.SampleDesc.Count = 1;
			upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			if (FAILED(mDevice->CreateCommittedResource(&upProps, D3D12_HEAP_FLAG_NONE, &upDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&zeroCbv))))
				return nullptr;
			void *mapped = nullptr;
			if (SUCCEEDED(zeroCbv->Map(0, nullptr, &mapped)) && mapped) {
				std::memset(mapped, 0, static_cast<size_t>(kNullCbvBytes));
				zeroCbv->Unmap(0, nullptr);
			}
			return zeroCbv.Get();
		};
		bool applied = false;
		std::vector<DX12DrawSrvPatchRequest> tableRequests;
		for (const auto &binding : bindings) {
			if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && binding.shaderVisibility != visibility)
				continue;
			if (binding.rootDescriptor) {
				ID3D12Resource *zeroBuf = ensureZeroCbv();
				if (!zeroBuf)
					continue;
				const D3D12_GPU_VIRTUAL_ADDRESS zeroVa = zeroBuf->GetGPUVirtualAddress();
				auto it = std::find_if(mGraphicsRootCbvPatches.begin(), mGraphicsRootCbvPatches.end(),
					[&](const auto &p) { return p.rootParameterIndex == binding.rootParameterIndex && !p.isUav; });
				if (it == mGraphicsRootCbvPatches.end()) {
					mGraphicsRootCbvPatches.push_back({ binding.rootParameterIndex, zeroVa, binding.gpuVirtualAddress, zeroBuf, false });
				} else {
					it->gpuVa = zeroVa;
					it->retainedResource = zeroBuf;
				}
				applied = true;
			} else if (DX12DrawSrvReplacementUtils::BindingCanBePatched(binding)) {
				Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
				if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(mDevice, heap.GetAddressOf()))
					continue;
				mDevice->CreateConstantBufferView(nullptr, heap->GetCPUDescriptorHandleForHeapStart());
				D3D12_SHADER_RESOURCE_VIEW_DESC dummyDesc{};
				auto cbvView = std::make_shared<DX12TextureView>(mDevice, nullptr, dummyDesc, heap.Get(), 0);
				DX12DrawSrvReplacementUtils::AddOrReplaceRequest(binding, cbvView, L"null", false, "cbv", &tableRequests);
				applied = true;
			}
		}
		if (!tableRequests.empty())
			DX12DrawSrvReplacementUtils::QueueRequests(tableRequests, &WritableOrderedSrvPatches());
		if (applied) {
			observedDynamicCommandState = true;
			MarkChanged();
		}
		return applied;
	}

	bool ApplyGraphicsBufferSrvSnapshot(
		const Bunny::CommandListTarget &target,
		const DX12ComputeBufferSnapshot &snap,
		bool rawView,
		const std::wstring &label)
	{
		if (!mDevice || !mCommandList || !mReplacement || !snap.resource || !snap.byteWidth)
			return false;
		if (target.kind != Bunny::CommandListTargetKind::ShaderResource || !Bunny::IsGraphicsShaderStage(target.stage))
			return false;
		const bool useRaw = rawView || snap.rawView;
		const UINT stride = useRaw ? 4u : (snap.stride ? snap.stride : 4u);
		if (!stride || snap.resourceOffset % stride != 0)
			return false;
		const UINT elements = static_cast<UINT>((std::min)(snap.byteWidth / stride, UINT64{UINT_MAX}));
		if (!elements)
			return false;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(mDevice, heap.GetAddressOf()))
			return false;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Format = useRaw ? DXGI_FORMAT_R32_TYPELESS : snap.format;
		srvDesc.Buffer.FirstElement = snap.resourceOffset / stride;
		srvDesc.Buffer.NumElements = elements;
		srvDesc.Buffer.StructureByteStride = (!useRaw && snap.format == DXGI_FORMAT_UNKNOWN) ? stride : 0;
		srvDesc.Buffer.Flags = useRaw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
		mDevice->CreateShaderResourceView(snap.resource.Get(), &srvDesc, heap->GetCPUDescriptorHandleForHeapStart());
		auto view = std::make_shared<DX12TextureView>(mDevice, snap.resource.Get(), srvDesc, heap.Get(), 0);
		if (ID3D12Resource *rawSrvRes = DX12WrapperRuntimeUtils::UnwrapResource(snap.resource.Get());
			rawSrvRes && snap.readState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
			const D3D12_RESOURCE_STATES srvReadState = target.stage == Bunny::CommandListShaderStage::Pixel ?
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			mReplacement->RetainResource(rawSrvRes);
			mReplacement->AddUavIaBarrier(rawSrvRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srvReadState);
		}
		QueueGraphicsSrv(target, label.empty() ? L"<buf_srv>" : label, view);
		observedDynamicCommandState = true;
		MarkChanged();
		return true;
	}

	static bool BuildGraphicsTextureUavDesc(const D3D12_RESOURCE_DESC &desc, DXGI_FORMAT viewFormat,
		D3D12_UNORDERED_ACCESS_VIEW_DESC &outDesc)
	{
		outDesc = {};
		DXGI_FORMAT fmt = viewFormat != DXGI_FORMAT_UNKNOWN ? viewFormat : desc.Format;
		if (fmt == DXGI_FORMAT_UNKNOWN)
			return false;
		const DXGI_FORMAT typed = DX12TypelessToTypedRtvFormat(fmt);
		if (typed != DXGI_FORMAT_UNKNOWN)
			fmt = typed;
		outDesc.Format = fmt;
		switch (desc.Dimension) {
		case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
			if (desc.DepthOrArraySize > 1) {
				outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
				outDesc.Texture1DArray.MipSlice = 0;
				outDesc.Texture1DArray.FirstArraySlice = 0;
				outDesc.Texture1DArray.ArraySize = desc.DepthOrArraySize;
			} else {
				outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
				outDesc.Texture1D.MipSlice = 0;
			}
			return true;
		case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
			if (desc.SampleDesc.Count > 1)
				return false;
			if (desc.DepthOrArraySize > 1) {
				outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				outDesc.Texture2DArray.MipSlice = 0;
				outDesc.Texture2DArray.FirstArraySlice = 0;
				outDesc.Texture2DArray.ArraySize = desc.DepthOrArraySize;
				outDesc.Texture2DArray.PlaneSlice = 0;
			} else {
				outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				outDesc.Texture2D.MipSlice = 0;
				outDesc.Texture2D.PlaneSlice = 0;
			}
			return true;
		case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
			outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
			outDesc.Texture3D.MipSlice = 0;
			outDesc.Texture3D.FirstWSlice = 0;
			outDesc.Texture3D.WSize = desc.DepthOrArraySize;
			return true;
		default:
			return false;
		}
	}

	bool ApplyGraphicsUavNull(const Bunny::CommandListTarget &target)
	{
		if (!mDevice || !mCommandList || !mReplacement)
			return false;
		if (target.kind != Bunny::CommandListTargetKind::UnorderedAccessView || !Bunny::IsGraphicsShaderStage(target.stage))
			return false;
		const auto visibility = DX12ShaderStageAccess(target.stage).first;
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				mCommandList, false, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, target.slot, 0, &bindings,
				DX12ShaderStageAccess(target.stage).second))
			return false;
		bool applied = false;
		std::vector<DX12DrawSrvPatchRequest> tableRequests;
		for (const auto &binding : bindings) {
			if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && binding.shaderVisibility != visibility)
				continue;
			if (binding.rootDescriptor) {
				std::erase_if(mGraphicsRootCbvPatches, [&](const auto &p) {
					return p.rootParameterIndex == binding.rootParameterIndex && p.isUav;
				});
				continue;
			}
			if (!DX12DrawSrvReplacementUtils::BindingCanBePatched(binding))
				continue;
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
			if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(mDevice, heap.GetAddressOf()))
				continue;
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			if (binding.hasDescriptor && binding.descriptor.hasResourceDesc &&
				binding.descriptor.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
				BuildGraphicsTextureUavDesc(binding.descriptor.resourceDesc,
					static_cast<DXGI_FORMAT>(binding.descriptor.viewFormat), nullUav)) {
				// Matched the bound texture's UAV dimension/format for clean typed null descriptor.
			} else {
				nullUav.Format = DXGI_FORMAT_R32_TYPELESS;
				nullUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				nullUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
			}
			mDevice->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, heap->GetCPUDescriptorHandleForHeapStart());
			D3D12_SHADER_RESOURCE_VIEW_DESC dummyDesc{};
			auto uavView = std::make_shared<DX12TextureView>(mDevice, nullptr, dummyDesc, heap.Get(), 0);
			DX12DrawSrvReplacementUtils::AddOrReplaceRequest(binding, uavView, L"null", false, "uav", &tableRequests);
			applied = true;
		}
		if (!tableRequests.empty())
			DX12DrawSrvReplacementUtils::QueueRequests(tableRequests, &WritableOrderedSrvPatches());
		if (applied) {
			observedDynamicCommandState = true;
			MarkChanged();
		}
		return applied;
	}

	bool ApplyGraphicsUavBufferSnapshot(
		const Bunny::CommandListTarget &target,
		const DX12ComputeBufferSnapshot &snap,
		bool rawView,
		const std::wstring &label)
	{
		if (!mDevice || !mCommandList || !mReplacement || !snap.resource || !snap.byteWidth)
			return false;
		if (target.kind != Bunny::CommandListTargetKind::UnorderedAccessView || !Bunny::IsGraphicsShaderStage(target.stage))
			return false;
		ID3D12Resource *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(snap.resource.Get());
		if (!rawRes)
			return false;
		const auto resDesc = rawRes->GetDesc();
		if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
			!(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
			return false;
		const auto visibility = DX12ShaderStageAccess(target.stage).first;
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				mCommandList, false, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, target.slot, 0, &bindings,
				DX12ShaderStageAccess(target.stage).second))
			return false;
		const bool useRaw = rawView || snap.rawView;
		const UINT stride = useRaw ? 4u : (snap.structureStride ? snap.structureStride : (snap.stride ? snap.stride : 4u));
		if (!stride || snap.resourceOffset % stride != 0)
			return false;
		const UINT elements = static_cast<UINT>((std::min)(snap.byteWidth / stride, UINT64{UINT_MAX}));
		if (!elements)
			return false;
		const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = rawRes->GetGPUVirtualAddress() + snap.resourceOffset;
		bool applied = false;
		std::vector<DX12DrawSrvPatchRequest> tableRequests;
		for (const auto &binding : bindings) {
			if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && binding.shaderVisibility != visibility)
				continue;
			if (binding.rootDescriptor) {
				auto it = std::find_if(mGraphicsRootCbvPatches.begin(), mGraphicsRootCbvPatches.end(),
					[&](const auto &p) { return p.rootParameterIndex == binding.rootParameterIndex; });
				if (it == mGraphicsRootCbvPatches.end()) {
					mGraphicsRootCbvPatches.push_back({ binding.rootParameterIndex, gpuVa, binding.gpuVirtualAddress, rawRes, true });
				} else {
					it->gpuVa = gpuVa;
					it->retainedResource = rawRes;
					it->isUav = true;
				}
				applied = true;
			} else if (DX12DrawSrvReplacementUtils::BindingCanBePatched(binding)) {
				Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
				if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(mDevice, heap.GetAddressOf()))
					continue;
				D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				uavDesc.Format = useRaw ? DXGI_FORMAT_R32_TYPELESS : snap.format;
				uavDesc.Buffer.FirstElement = snap.resourceOffset / stride;
				uavDesc.Buffer.NumElements = elements;
				uavDesc.Buffer.StructureByteStride = (!useRaw && snap.format == DXGI_FORMAT_UNKNOWN) ? stride : 0;
				uavDesc.Buffer.Flags = useRaw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
				mDevice->CreateUnorderedAccessView(rawRes, nullptr, &uavDesc, heap->GetCPUDescriptorHandleForHeapStart());
				D3D12_SHADER_RESOURCE_VIEW_DESC dummyDesc{};
				auto uavView = std::make_shared<DX12TextureView>(mDevice, rawRes, dummyDesc, heap.Get(), 0);
				DX12DrawSrvReplacementUtils::AddOrReplaceRequest(binding, uavView, label.empty() ? L"<buf_uav>" : label, false, "uav", &tableRequests);
				applied = true;
			}
		}
		if (!tableRequests.empty())
			DX12DrawSrvReplacementUtils::QueueRequests(tableRequests, &WritableOrderedSrvPatches());
		if (applied) {
			mReplacement->RetainResource(rawRes);
			mReplacement->AddUavIaBarrier(rawRes, snap.readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			observedDynamicCommandState = true;
			MarkChanged();
		}
		return applied;
	}

	bool ApplyGraphicsUavTexture(
		const Bunny::CommandListTarget &target,
		ID3D12Resource *resource,
		DXGI_FORMAT viewFormat,
		D3D12_RESOURCE_STATES restingState,
		const std::wstring &label)
	{
		if (!mDevice || !mCommandList || !mReplacement || !resource)
			return false;
		if (target.kind != Bunny::CommandListTargetKind::UnorderedAccessView || !Bunny::IsGraphicsShaderStage(target.stage))
			return false;
		ID3D12Resource *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resource);
		if (!rawRes)
			return false;
		const auto resDesc = rawRes->GetDesc();
		if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
			!(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
			return false;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		if (!BuildGraphicsTextureUavDesc(resDesc, viewFormat, uavDesc))
			return false;
		const auto visibility = DX12ShaderStageAccess(target.stage).first;
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				mCommandList, false, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, target.slot, 0, &bindings,
				DX12ShaderStageAccess(target.stage).second))
			return false;
		bool applied = false;
		std::vector<DX12DrawSrvPatchRequest> tableRequests;
		for (const auto &binding : bindings) {
			if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && binding.shaderVisibility != visibility)
				continue;
			if (!DX12DrawSrvReplacementUtils::BindingCanBePatched(binding))
				continue;
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
			if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(mDevice, heap.GetAddressOf()))
				continue;
			mDevice->CreateUnorderedAccessView(rawRes, nullptr, &uavDesc, heap->GetCPUDescriptorHandleForHeapStart());
			D3D12_SHADER_RESOURCE_VIEW_DESC dummyDesc{};
			auto uavView = std::make_shared<DX12TextureView>(mDevice, rawRes, dummyDesc, heap.Get(), 0);
			DX12DrawSrvReplacementUtils::AddOrReplaceRequest(binding, uavView, label.empty() ? L"<tex_uav>" : label, false, "uav", &tableRequests);
			applied = true;
		}
		if (!tableRequests.empty())
			DX12DrawSrvReplacementUtils::QueueRequests(tableRequests, &WritableOrderedSrvPatches());
		if (applied) {
			mReplacement->RetainResource(rawRes);
			mReplacement->AddUavIaBarrier(rawRes, restingState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			observedDynamicCommandState = true;
			MarkChanged();
		}
		return applied;
	}

	bool ApplyGraphicsUavNamedResource(
		const Bunny::CommandListTarget &target,
		const std::wstring &resourceName,
		bool preserveSrvOnNull,
		bool rawView);

	bool ApplySetDescriptorResourceAction(
		const Bunny::CommandListTarget &target,
		const std::wstring &resourceName,
		bool preserveSrvOnNull = false,
		Bunny::ResourceCopyOptionFlags copyOptions = Bunny::ResourceCopyOptionFlags::None)
	{
		if ((target.kind != Bunny::CommandListTargetKind::ShaderResource &&
		     target.kind != Bunny::CommandListTargetKind::ConstantBuffer &&
		     target.kind != Bunny::CommandListTargetKind::UnorderedAccessView) ||
		    resourceName.empty()) {
			return false;
		}
		DX12_PROF_STAGE_SCOPE(DrawModSetDescriptorResource);
		const bool rawView = Bunny::HasCopyOption(copyOptions, Bunny::ResourceCopyOptionFlags::RawView);
		const bool noViewCache = Bunny::HasCopyOption(copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
		const bool setViewport = Bunny::HasCopyOption(copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport);
		if (noViewCache)
			DX12InvalidateLoadedResourceViews(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(resourceName));
		if (target.stage == Bunny::CommandListShaderStage::Compute) {
			BlockIndependentCache();
			const bool copyOpt = Bunny::HasCopyOption(copyOptions, Bunny::ResourceCopyOptionFlags::Copy) ||
				Bunny::HasCopyOption(copyOptions, Bunny::ResourceCopyOptionFlags::CopyDesc);
			observedDynamicCommandState |= preserveSrvOnNull || rawView || noViewCache || copyOpt;
			if (!RememberCustomComputeResource(target, resourceName, preserveSrvOnNull, rawView, {}, copyOptions))
				return true;
		}
		const DX12TextureOverrideTargetCacheKey cacheKey = {
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot
		};
		const bool graphicsCbv = target.kind == Bunny::CommandListTargetKind::ConstantBuffer &&
			Bunny::IsGraphicsShaderStage(target.stage);
		if (graphicsCbv) {
			BlockIndependentCache();
			const auto strippedCbv = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(resourceName);
			bool wasLocalCbv = false;
			const auto localCbv = ResolveLocalResourceAlias(strippedCbv, &wasLocalCbv);
			const auto ref = wasLocalCbv
				? (!MigotoIniCommandListUtils::EqualsI(localCbv, L"null")
					? DX12ComputeResourceRef::Capture(localCbv)
					: DX12ComputeResourceRef{ strippedCbv, L"null" })
				: DX12ComputeResourceRef::Capture(resourceName);
			const auto resolvedCbvName = (!MigotoIniCommandListUtils::EqualsI(ref.name, L"null") && gResourceAliases.HasAny())
				? gResourceAliases.Resolve(ref.name)
				: ref.name;
			if (!MigotoIniCommandListUtils::EqualsI(resolvedCbvName, L"null")) {
				DX12ComputeBufferSnapshot snap;
				bool haveSnap = false;
				bool nullMasked = false;
				if (mComputeSession) {
					if (const auto *written = DX12FindWrittenComputeBuffer(mComputeSession.get(), resolvedCbvName);
						written && written->view.resource) {
						snap = written->view;
						snap.readState = written->state;
						snap.immutableUpload = false;
						snap.immutableCpuBytes = nullptr;
						haveSnap = true;
					}
				}
				if (!haveSnap && DX12TryGetInputBufferSnapshot(mDevice, mCommandList, resolvedCbvName, mComputeSession.get(), snap, &nullMasked) && snap.resource) {
					haveSnap = true;
				}
				if (!haveSnap && !nullMasked) {
					if (const auto loaded = EnsureLoadedResourceForPreSkin(mDevice, resolvedCbvName); loaded && loaded->resource) {
						snap.resource = loaded->uavResource ? loaded->uavResource : loaded->resource;
						snap.byteWidth = loaded->uavResource ? loaded->uavByteWidth : loaded->byteWidth;
						snap.readState = loaded->uavResource ? loaded->uavState : D3D12_RESOURCE_STATE_GENERIC_READ;
						snap.immutableUpload = loaded->uavResource == nullptr;
						snap.immutableCpuBytes = loaded->uavResource ? nullptr : loaded->immutableCpuBytes;
						haveSnap = true;
					}
				}
				if (haveSnap) {
					ApplyGraphicsCbvSnapshot(target, snap, resolvedCbvName);
				} else if (preserveSrvOnNull) {
					return true;
				} else {
					ApplyGraphicsCbvNull(target);
				}
			} else if (preserveSrvOnNull && !MigotoIniCommandListUtils::EqualsI(ref.view, L"null")) {
				return true;
			} else {
				ApplyGraphicsCbvNull(target);
			}
		}
		const bool graphicsUav = target.kind == Bunny::CommandListTargetKind::UnorderedAccessView &&
			Bunny::IsGraphicsShaderStage(target.stage);
		bool appliedGraphicsUav = false;
		if (graphicsUav && mReplacement && mDevice && mCommandList) {
			appliedGraphicsUav = ApplyGraphicsUavNamedResource(target, resourceName, preserveSrvOnNull, rawView);
		}
		const bool graphicsSrv = target.kind == Bunny::CommandListTargetKind::ShaderResource &&
			Bunny::IsGraphicsShaderStage(target.stage);
		const bool uav = target.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
		if (graphicsSrv || uav)
			observedDynamicCommandState = true;
		if (mRecordIndependentCacheDeps && (rawView || noViewCache || setViewport || uav))
			BlockIndependentCache();
		// Reuse the CS slot captured above. An alias can be rebound by a concurrent command list.
		const bool slotUav = uav && mExecuteCommands && target.stage == Bunny::CommandListShaderStage::Compute;
		const bool resolveName = graphicsSrv || (uav && !slotUav);
		std::wstring resolvedStorage;
		std::wstring_view resolvedView = resourceName;
		bool useResolvedStorage = false;
		if (resolveName) {
			const std::wstring_view strippedView =
				Bunny::DX12ResourceAliasStore::BindingNameViewWithoutRefPrefix(resourceName);
			resolvedView = strippedView;
			const bool hasRefPrefix = strippedView.size() != resourceName.size() ||
				strippedView.data() != resourceName.data();
			const auto config = CommandExecutionRuntimeSnapshotTlsRef();
			if (config && config->hasDrawLocalAliases &&
				!strippedView.empty() && !MigotoIniCommandListUtils::EqualsI(strippedView, L"null") &&
				IsDrawLocalAliasFast(config.get(), strippedView)) {
				bool wasDrawLocal = false;
				std::wstring stripped(strippedView);
				const auto localResolved = ResolveLocalResourceAlias(stripped, &wasDrawLocal);
				if (wasDrawLocal) {
					if (!_wcsicmp(localResolved.c_str(), L"null")) {
						resolvedStorage = L"null";
					} else {
						const auto innerView = Bunny::DX12ResourceAliasStore::BindingNameViewWithoutRefPrefix(localResolved);
						std::wstring inner = (innerView.size() == localResolved.size() && innerView.data() == localResolved.data())
							? localResolved : std::wstring(innerView);
						resolvedStorage = gResourceAliases.HasAny() ? gResourceAliases.Resolve(inner) : std::move(inner);
					}
					useResolvedStorage = true;
				}
			}
			if (!useResolvedStorage) {
				if (gResourceAliases.HasAny()) {
					resolvedStorage = hasRefPrefix
						? gResourceAliases.Resolve(std::wstring(strippedView))
						: gResourceAliases.Resolve(resourceName);
					useResolvedStorage = true;
				} else if (hasRefPrefix) {
					resolvedStorage.assign(strippedView);
					useResolvedStorage = true;
				}
			}
		}
		const auto &source = slotUav ? mComputeResources.at({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, target.slot}).name :
			useResolvedStorage ? resolvedStorage : resourceName;
		if (mRecordIndependentCacheDeps && graphicsSrv &&
			(!_wcsicmp(source.c_str(), L"bb") || !_wcsicmp(source.c_str(), L"r_bb") ||
			 !_wcsicmp(source.c_str(), L"f_bb") || !_wcsicmp(source.c_str(), L"this") ||
			 !_wcsicmp(source.c_str(), L"iniparams") || !_wcsicmp(source.c_str(), L"cursor_mask") ||
			 !_wcsicmp(source.c_str(), L"cursor_color")))
			BlockIndependentCache();
		// Match ResolveBuffer: a copy is read-only and must not promote the hidden upload to a UAV.
		if (uav && mCommandList && DX12HasInputBufferSnapshot(mCommandList, source, mComputeSession.get()))
			return false;
		const auto discardSlotPatch = [&] {
			if (!graphicsSrv)
				return;
			const auto matches = [this, &target](const auto &p) {
				// An ordinary ALL table can still carry another stage's last write.
				if (p.binding.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
					p.layoutOnlyStage == D3D12_SHADER_VISIBILITY_ALL && p.source != GraphicsSrvPatchSource(target))
					return false;
				return OrderedPatchMatches(p, target);
			};
			if (mOrderedGraphicsSrvPatches && std::any_of(mOrderedGraphicsSrvPatches->begin(), mOrderedGraphicsSrvPatches->end(), matches))
				std::erase_if(WritableOrderedSrvPatches(), matches);
		};
		if (!mSavedCallerSrvSlots.empty()) {
			const std::wstring lowerSrc = MigotoCommandVmUtils::ToLowerFast(source);
			if (const auto *saved = FindSavedCallerSrvSlot(lowerSrc)) {
				if (graphicsSrv && !rawView && !setViewport && !preserveSrvOnNull &&
					saved->sourceTarget.kind == target.kind &&
					saved->sourceTarget.stage == target.stage &&
					saved->sourceTarget.slot == target.slot) {
					// Same-slot restore (e.g. ResourceT2 = ref ps-t2; ...; ps-t2 = ref ResourceT2):
					// restore either the saved in-draw patch or the caller's original SRV cleanly.
					discardSlotPatch();
					if (saved->hadInDrawOverride) {
						if (!saved->savedPatches.empty()) {
							auto &dstPatches = WritableOrderedSrvPatches();
							for (const auto &p : saved->savedPatches)
								dstPatches.push_back(p);
						}
						if (saved->savedAssignedBinding.has_value())
							mShaderResourceOverrideBindingsByTarget[cacheKey] = *saved->savedAssignedBinding;
						else
							mShaderResourceOverrideBindingsByTarget.erase(cacheKey);
						if (target.stage == Bunny::CommandListShaderStage::Pixel) {
							if (saved->savedPixelName.has_value())
								mPixelShaderResourceNames[target.slot] = *saved->savedPixelName;
							else
								mPixelShaderResourceNames.erase(target.slot);
						}
					} else {
						mShaderResourceOverrideBindingsByTarget.erase(cacheKey);
						if (target.stage == Bunny::CommandListShaderStage::Pixel)
							mPixelShaderResourceNames.erase(target.slot);
					}
					InvalidateGraphicsSrvBindingCaches();
					InvalidateTargetCaches();
					return true;
				}
				MaterializeSavedCallerSrvSlot(lowerSrc);
			}
		}
		const bool useLayoutDirectSrv = mUseDirectDrawLayout ||
			(!DX12StageGates::CompleteLogicalViews() &&
				(DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed) & 1u) != 0 &&
				(DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) ||
				 DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy)));
		const auto unbind = [&] {
			discardSlotPatch();
			if (useLayoutDirectSrv && mReplacement)
				DX12QueueDirectDrawTexture(mDevice, mCommandList, target, L"null", mReloadGeneration, mOrderedGraphicsSrvPatches);
			else
				QueueGraphicsSrv(target, L"null", {});
			mShaderResourceOverrideBindingsByTarget[cacheKey] = {};
			if (target.stage == Bunny::CommandListShaderStage::Pixel)
				mPixelShaderResourceNames[target.slot] = L"null";
			InvalidateGraphicsSrvBindingCaches();
			InvalidateTargetCaches();
		};
		if (graphicsSrv && !_wcsicmp(source.c_str(), L"null")) {
			// DX11 handles a literal EMPTY source before testing unless_null.
			if (!preserveSrvOnNull || MigotoIniCommandListUtils::EqualsI(resolvedView, L"null"))
				unbind();
			return true;
		}
		if (graphicsSrv && !rawView && !setViewport && useLayoutDirectSrv && mReplacement) {
			bool slotAbsentInRoot = false;
			const bool queued = DX12QueueDirectDrawTexture(mDevice, mCommandList, target, source,
				mReloadGeneration, mOrderedGraphicsSrvPatches, &slotAbsentInRoot);
			// A denied game stage (or a high UI register such as ps-t100 / ps-t127 absent
			// from the host 3D root signature) may still supply a logical input to a custom
			// shader element. Resolve that input through the ordinary assignment path.
			if (queued || (!slotAbsentInRoot && !DX12GraphicsSrvStageDenied(mCommandList, target.stage))) {
				if (!queued && preserveSrvOnNull)
					return false;
				if (!queued)
					discardSlotPatch();
				if (target.stage == Bunny::CommandListShaderStage::Pixel) {
					if (queued)
						mPixelShaderResourceNames[target.slot] = source;
					else
						mPixelShaderResourceNames.erase(target.slot);
				}
				if (mShaderResourceOverrideBindingsByTarget.erase(cacheKey)) {
					InvalidateGraphicsSrvBindingCaches();
					InvalidateTargetCaches();
				}
				return queued;
			}
		}
		auto tryBindGraphicsBufferSrv = [&](bool allowStaticLoaded) -> bool {
			if (!graphicsSrv)
				return false;
			const auto ref = DX12ComputeResourceRef::Capture(source);
			if (MigotoIniCommandListUtils::EqualsI(ref.name, L"null"))
				return false;
			DX12ComputeBufferSnapshot snap;
			bool haveSnap = false;
			if (mComputeSession && !mComputeSession->snapshots.empty()) {
				const auto key = MigotoCommandVmUtils::ToLowerFast(ref.name);
				if (const auto it = mComputeSession->snapshots.find(key); it != mComputeSession->snapshots.end() && it->second.resource) {
					snap = it->second;
					haveSnap = true;
				}
			}
			if (!haveSnap && allowStaticLoaded) {
				if (const auto loaded = EnsureLoadedResourceForPreSkin(mDevice, ref.name);
					loaded && (loaded->uavResource || loaded->resource) &&
					(rawView || (!loaded->drawSrvTextureResource && !loaded->primaryTextureView))) {
					ID3D12Resource *buf = loaded->uavResource ? loaded->uavResource : loaded->resource;
					if (buf && buf->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
						snap.resource = buf;
						snap.byteWidth = loaded->uavResource ? loaded->uavByteWidth : loaded->byteWidth;
						snap.stride = rawView ? 4u :
							(loaded->structureStride ? loaded->structureStride :
								(loaded->uavResource && loaded->uavStride ? loaded->uavStride : (loaded->stride ? loaded->stride : 4u)));
						snap.format = rawView ? DXGI_FORMAT_UNKNOWN :
							(loaded->uavResource && loaded->uavFormat != DXGI_FORMAT_UNKNOWN ? loaded->uavFormat : loaded->format);
						snap.rawView = rawView || (loaded->uavResource ? loaded->uavRaw : loaded->srvRaw);
						snap.immutableUpload = loaded->uavResource == nullptr;
						snap.immutableCpuBytes = loaded->uavResource ? nullptr : loaded->immutableCpuBytes;
						snap.readState = loaded->uavResource ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_GENERIC_READ;
						haveSnap = true;
					}
				}
			}
			return haveSnap && ApplyGraphicsBufferSrvSnapshot(target, snap, rawView, ref.name);
		};
		if (graphicsSrv && rawView && tryBindGraphicsBufferSrv(true))
			return true;
		DX12AssignedDescriptor assigned;
		std::wstring selectedName;
		if (!BuildResolvedDescriptorBindingsForResourceOverride(
				mDevice, mCommandList, target, source, assigned, &selectedName, graphicsSrv)) {
			if (graphicsSrv && tryBindGraphicsBufferSrv(!mCallerGraphicsStates.empty()))
				return true;
			if (graphicsSrv && !preserveSrvOnNull)
				unbind();
			return appliedGraphicsUav;
		}
		auto &stored = mShaderResourceOverrideBindingsByTarget[cacheKey];
		stored = std::move(assigned);
		if (graphicsSrv && stored.texture) {
			QueueGraphicsSrv(target, selectedName, stored.texture);
			if (setViewport && stored.texture->resource)
				ApplySetViewportFromResource(stored.texture->resource.Get());
		} else if (graphicsSrv) {
			// Bind GPU-written compute buffers or CustomShader structured/typed buffers;
			// plain game draws assigning a static buffer clear texture patches (logical SRV only).
			if (!tryBindGraphicsBufferSrv(!mCallerGraphicsStates.empty()))
				discardSlotPatch();
		}
		// UI-texture bookkeeping: pixel-stage shader-resource assignments in
		// the current run ("ps-t100 = ResourceFoo") are recorded by name so a
		// following custom element draw can reproduce DX11's "current SRV
		// bindings" semantics at record time.
		if (target.kind == Bunny::CommandListTargetKind::ShaderResource &&
		    target.stage == Bunny::CommandListShaderStage::Pixel)
			mPixelShaderResourceNames[target.slot] = resourceName;
		InvalidateGraphicsSrvBindingCaches();
		InvalidateTargetCaches();
		return true;
	}

	bool ApplySetGraphicsSrvView(
		const Bunny::CommandListTarget &target,
		const std::shared_ptr<const DX12TextureView> &view,
		const std::wstring &label,
		bool preserveOnNull = false)
	{
		if (target.kind != Bunny::CommandListTargetKind::ShaderResource || !Bunny::IsGraphicsShaderStage(target.stage))
			return false;
		observedDynamicCommandState = true;
		BlockIndependentCache();
		if (!view || !view->resource) {
			if (preserveOnNull)
				return false;
			return ApplySetDescriptorResourceAction(target, L"null", false);
		}
		const DX12TextureOverrideTargetCacheKey cacheKey = {
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot
		};
		DX12AssignedDescriptor assigned;
		assigned.texture = view;
		assigned.bindings.push_back(ResolveTextureViewBinding(target, *view));
		mShaderResourceOverrideBindingsByTarget[cacheKey] = std::move(assigned);
		QueueGraphicsSrv(target, label.empty() ? L"<view>" : label, view);
		if (target.stage == Bunny::CommandListShaderStage::Pixel)
			mPixelShaderResourceNames[target.slot] = label.empty() ? L"<view>" : label;
		InvalidateGraphicsSrvBindingCaches();
		InvalidateTargetCaches();
		MarkChanged();
		return true;
	}

	bool MatchTextureOverridesForResource(
		ID3D12Resource *resource,
		const DX12DescriptorSummary *summary,
		uint32_t hash,
		std::vector<DX12TextureOverrideMatch> *matches,
		uint32_t extraBindFlags = 0)
	{
		if (matches)
			matches->clear();
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		if (!snapshot)
			return false;
		D3D12_RESOURCE_DESC desc{};
		bool hasDesc = false;
		if (summary && summary->hasResourceDesc) {
			desc = summary->resourceDesc;
			hasDesc = true;
		} else if (resource) {
			desc = resource->GetDesc();
			hasDesc = true;
		}
		uint32_t candidateHashes[6]{};
		size_t candidateHashCount = 0;
		const auto pushCandidateHash = [&](uint32_t h) {
			if (h == 0)
				return;
			for (size_t i = 0; i < candidateHashCount; ++i) {
				if (candidateHashes[i] == h)
					return;
			}
			if (candidateHashCount < std::size(candidateHashes))
				candidateHashes[candidateHashCount++] = h;
		};
		pushCandidateHash(hash);
		if (summary && summary->huntHash)
			pushCandidateHash(summary->huntHash);
		if (resource) {
			uint32_t trackedHash = 0;
			if (DX12TryGetTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(resource), &trackedHash))
				pushCandidateHash(trackedHash);
		}
		if (hasDesc) {
			if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
				pushCandidateHash(DX12TextureHashUtils::Dx11StyleTexture2DDescHash(desc, 0));
			else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
				pushCandidateHash(DX12TextureHashUtils::Dx11StyleTexture1DDescHash(desc, 0));
			else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
				pushCandidateHash(DX12TextureHashUtils::Dx11StyleTexture3DDescHash(desc, 0));
			else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && resource) {
				const D3D12_GPU_VIRTUAL_ADDRESS va = resource->GetGPUVirtualAddress();
				if (va) {
					DX12BufferResourceSummary bufSummary{};
					const UINT64 queryBytes = (summary && summary->bufferViewBytes) ? summary->bufferViewBytes : desc.Width;
					if (DX12ResolveBufferResourceByGpuVa(va, queryBytes ? queryBytes : 1u, &bufSummary))
						pushCandidateHash(DX12HashBufferResourceView(&bufSummary, va, queryBytes ? queryBytes : 1u));
				}
			}
		}
		if (summary && summary->resource && summary->hasResourceDesc && mDevice)
			pushCandidateHash(DX12TextureHashUtils::DescriptorHuntHash(mDevice, *summary));
		const auto &call = mVm.call;
		const auto drawMatches = [&](const Bunny::TextureOverrideConfig &cfg) {
			return TextureOverrideMatchesDrawContext(cfg,
				call.VertexCount, call.IndexCount, call.InstanceCount,
				call.FirstVertex, call.FirstIndex, call.FirstInstance);
		};
		Bunny::TextureMatchViewContext viewCtx{};
		viewCtx.extraBindFlags |= extraBindFlags;
		if (summary) {
			if (summary->kind == DescriptorKind::SRV) {
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
				if (summary->viewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
					summary->viewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)
					viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::TextureCube);
				if (summary->viewDimension == D3D12_SRV_DIMENSION_BUFFER) {
					if (summary->bufferViewRaw)
						viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
					if (summary->structureByteStride) {
						viewCtx.structureByteStride = summary->structureByteStride;
						viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured);
					}
				}
			} else if (summary->kind == DescriptorKind::UAV) {
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
				if (summary->viewDimension == D3D12_UAV_DIMENSION_BUFFER ||
					(hasDesc && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
					if (summary->bufferViewRaw)
						viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
					if (summary->structureByteStride) {
						viewCtx.structureByteStride = summary->structureByteStride;
						viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured);
					}
					const UINT64 bytes = summary->bufferViewBytes ? summary->bufferViewBytes :
						(summary->viewSize ? summary->viewSize : (hasDesc ? desc.Width : 0));
					if (bytes > 0) {
						viewCtx.hasUavByteWidth = true;
						viewCtx.uavByteWidth = bytes;
					}
				}
			} else if (summary->kind == DescriptorKind::RTV) {
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
			} else if (summary->kind == DescriptorKind::DSV) {
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
			} else if (summary->kind == DescriptorKind::CBV) {
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER);
			}
		}
		std::vector<const Bunny::TextureOverrideConfig *> foundConfigs;
		std::unordered_set<std::wstring> seenSections;
		uint32_t matchedHash = candidateHashCount ? candidateHashes[0] : 0;
		for (size_t hi = 0; hi < candidateHashCount; ++hi) {
			const auto bucket = snapshot->textureOverridesByHash.find(candidateHashes[hi]);
			if (bucket != snapshot->textureOverridesByHash.end()) {
				for (const auto &triggered : bucket->second) {
					if (!triggered.config || !drawMatches(*triggered.config))
						continue;
					if (triggered.config->hasMatchUavBytes &&
						(!viewCtx.hasUavByteWidth || !triggered.config->MatchesUavBytes(viewCtx.uavByteWidth)))
						continue;
					if (!matches)
						return true;
					if (foundConfigs.empty())
						matchedHash = candidateHashes[hi];
					if (seenSections.insert(triggered.config->section).second)
						foundConfigs.push_back(triggered.config);
				}
			}
		}
		if (hasDesc && snapshot->hasAnyDimensionRules) {
			UINT heapType = D3D12_HEAP_TYPE_DEFAULT;
			if (summary && summary->hasResourceHeapType) {
				heapType = summary->resourceHeapType;
			} else if (resource) {
				D3D12_HEAP_PROPERTIES props{};
				if (SUCCEEDED(resource->GetHeapProperties(&props, nullptr)))
					heapType = static_cast<UINT>(props.Type);
			}
			Bunny::TextureDimensionMatch::Usage usages[2];
			const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(heapType, desc, usages);
			if (usageCount > 0) {
				const uint64_t resolution = DX12GetTextureMatchResolution();
				for (size_t u = 0; u < usageCount; ++u) {
					const auto &candidates = snapshot->textureOverridesByUsage[usages[u]];
					for (const auto &triggered : candidates) {
						if (!triggered.config || !triggered.config->dimensions)
							continue;
						if (!triggered.config->dimensions->Matches(desc, resolution, heapType, viewCtx))
							continue;
						if (!drawMatches(*triggered.config))
							continue;
						if (!matches)
							return true;
						if (seenSections.insert(triggered.config->section).second)
							foundConfigs.push_back(triggered.config);
					}
				}
			}
		}
		if (foundConfigs.empty())
			return false;
		std::stable_sort(foundConfigs.begin(), foundConfigs.end(), [](const auto *a, const auto *b) {
			if (bool(a->dimensions) != bool(b->dimensions))
				return !a->dimensions;
			if (a->matchPriority != b->matchPriority)
				return a->matchPriority < b->matchPriority;
			return a->section < b->section;
		});
		for (const auto *cfg : foundConfigs) {
			DX12TextureOverrideMatch m;
			m.config = cfg;
			m.preRuntimeEffect = true;
			m.postRuntimeEffect = true;
			m.matchedHash = matchedHash;
			m.descriptorHash = matchedHash;
			m.thisResource = resource;
			m.thisFormat = summary ? static_cast<DXGI_FORMAT>(summary->viewFormat) : DXGI_FORMAT_UNKNOWN;
			m.thisExtraBindFlags |= extraBindFlags;
			matches->push_back(std::move(m));
		}
		return !matches->empty();
	}

	// Pin a patch snapshot at a draw boundary. Assignments before the next
	// draw keep editing the same vector after the first copy-on-write.
	std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &WritableOrderedSrvPatches()
	{
		return DX12WriteDirectDrawPatches(mOrderedGraphicsSrvPatches);
	}

	// Apply a texture override to the descriptor that triggered its match.
	bool ApplySetThisResourceAction(
		const Bunny::CommandListAction &action,
		const DX12TextureOverrideMatch *thisMatch)
	{
		if (!mDevice || !mCommandList || !mReplacement || !thisMatch)
			return false;
		const bool plainNamed = !action.poolReference && !action.sourceTarget && !action.bufferRegion &&
			action.copyOptions == Bunny::ResourceCopyOptionFlags::None &&
			!action.resource.empty() && !MigotoIniCommandListUtils::EqualsI(action.resource, L"null");
		if (!thisMatch->thisTarget) {
			if (plainNamed && thisMatch->hasThisSrvTarget)
				return ApplySetThisResourceAction(action.resource, thisMatch);
			return false;
		}
		Bunny::CommandListAction routed = action;
		routed.target = *thisMatch->thisTarget;
		switch (routed.target.kind) {
		case Bunny::CommandListTargetKind::ShaderResource:
			routed.kind = Bunny::CommandListActionKind::SetShaderResource;
			ApplyDescriptorTargetAction(routed);
			return true;
		case Bunny::CommandListTargetKind::ConstantBuffer:
			routed.kind = Bunny::CommandListActionKind::SetConstantBuffer;
			ApplyDescriptorTargetAction(routed);
			return true;
		case Bunny::CommandListTargetKind::UnorderedAccessView:
			routed.kind = Bunny::CommandListActionKind::SetUnorderedAccessView;
			ApplyDescriptorTargetAction(routed);
			return true;
		case Bunny::CommandListTargetKind::RenderTarget:
			routed.kind = Bunny::CommandListActionKind::SetRenderTarget;
			ApplySetRenderTargetAction(routed);
			return true;
		case Bunny::CommandListTargetKind::DepthStencil:
			routed.kind = Bunny::CommandListActionKind::SetDepthStencil;
			ApplySetDepthStencilAction(routed);
			return true;
		case Bunny::CommandListTargetKind::StreamOutput:
			routed.kind = Bunny::CommandListActionKind::SetStreamOutput;
			ApplySetStreamOutputAction(routed);
			return true;
		case Bunny::CommandListTargetKind::IndexBuffer: {
			const bool preserveIa = routed.preserveIaOnNull || routed.preserveSrvOnNull;
			if (routed.bufferRegion) {
				ApplyIaRegionBinding(routed, std::nullopt);
			} else if (routed.sourceTarget) {
				routed.preserveIaOnNull = preserveIa;
				ApplyIaSourceTargetBinding(routed, std::nullopt);
			} else if (routed.poolReference) {
				std::wstring slotName;
				if (DX12ResolveGeneralPoolSlotName(routed.poolReference->source, routed.iniNamespace,
						mVm, mReloadGeneration, false, false, slotName)) {
					const std::wstring resolvedSlot = gResourceAliases.HasAny() ? gResourceAliases.Resolve(slotName) : slotName;
					const bool isNull = MigotoIniCommandListUtils::EqualsI(resolvedSlot, L"null") ||
						(preserveIa && !DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedSlot, mComputeSession.get()));
					if (!preserveIa || !isNull)
						AppendResourceViews(slotName, {});
				}
			} else if (!routed.resource.empty()) {
				const std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(routed.resource);
				const std::wstring resolvedRes = ResolveLocalResourceAlias(stripped);
				const bool skipNull = preserveIa &&
					(MigotoIniCommandListUtils::EqualsI(resolvedRes, L"null") ||
					 !DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedRes, mComputeSession.get()));
				if (!skipNull)
					AppendResourceViews(routed.resource, {});
			}
			return true;
		}
		case Bunny::CommandListTargetKind::VertexBuffer: {
			const uint32_t vbSlot = routed.target.slot;
			const bool preserveIa = routed.preserveIaOnNull || routed.preserveSrvOnNull;
			if (routed.bufferRegion) {
				ApplyIaRegionBinding(routed, vbSlot);
			} else if (routed.sourceTarget) {
				routed.preserveIaOnNull = preserveIa;
				ApplyIaSourceTargetBinding(routed, vbSlot);
			} else if (routed.poolReference) {
				std::wstring slotName;
				if (DX12ResolveGeneralPoolSlotName(routed.poolReference->source, routed.iniNamespace,
						mVm, mReloadGeneration, false, false, slotName)) {
					const std::wstring resolvedSlot = gResourceAliases.HasAny() ? gResourceAliases.Resolve(slotName) : slotName;
					const bool isNull = MigotoIniCommandListUtils::EqualsI(resolvedSlot, L"null") ||
						(preserveIa && !DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedSlot, mComputeSession.get()));
					if (!preserveIa || !isNull)
						AppendResourceViews(L"", {{ vbSlot, slotName }});
				}
			} else if (!routed.resource.empty()) {
				const std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(routed.resource);
				const std::wstring resolvedRes = ResolveLocalResourceAlias(stripped);
				const bool skipNull = preserveIa &&
					(MigotoIniCommandListUtils::EqualsI(resolvedRes, L"null") ||
					 !DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedRes, mComputeSession.get()));
				if (!skipNull)
					AppendResourceViews(L"", {{ vbSlot, routed.resource }});
			}
			return true;
		}
		default:
			return false;
		}
	}

	bool ApplySetThisResourceAction(
		const std::wstring &resourceName,
		const DX12TextureOverrideMatch *thisMatch)
	{
		if (!mDevice || !mCommandList || !mReplacement)
			return false;
		if (!thisMatch || resourceName.empty()) {
			DX12_LOG("DX12SetThisResourceDiag",
				"event=skipped_no_target resource=%S thisTarget=%d",
				resourceName.c_str(), thisMatch ? (thisMatch->hasThisSrvTarget ? 1 : 0) : -1);
			return false;
		}
		if (!thisMatch->hasThisSrvTarget) {
			if (thisMatch->thisTarget) {
				Bunny::CommandListAction synth;
				synth.kind = Bunny::CommandListActionKind::SetThisResource;
				synth.resource = resourceName;
				return ApplySetThisResourceAction(synth, thisMatch);
			}
			DX12_LOG("DX12SetThisResourceDiag",
				"event=skipped_no_target resource=%S thisTarget=0",
				resourceName.c_str());
			return false;
		}
		std::vector<DX12DrawSrvPatchRequest> requests;
		const UINT added = DX12DrawSrvReplacementUtils::AddThisRequestFromMatch(
			mDevice, mCommandList, thisMatch, resourceName, &requests);
		if (!added)
			return false;
		if (!DX12DrawSrvReplacementUtils::QueueRequests(
				requests,
				thisMatch->compute ? &mReplacement->drawSrvPatches : &WritableOrderedSrvPatches()))
			return false;
		DX12_LOG("DX12SetThisResourceDiag",
			"event=applied resource=%S",
			resourceName.c_str());
		MarkChanged();
		return true;
	}

	bool FindTargetTextureOverride(
		const Bunny::CommandListTarget &target,
		std::vector<DX12TextureOverrideMatch> *matches)
	{
		const DX12TextureOverrideTargetCacheKey cacheKey = {
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot
		};
		const bool descriptorTarget =
			target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
			target.kind == Bunny::CommandListTargetKind::ShaderResource ||
			target.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
		if (descriptorTarget)
			observedDescriptorTarget = true;

		auto cached = mTargetTextureOverrideCache.find(cacheKey);
		if (cached != mTargetTextureOverrideCache.end()) {
			if (matches)
				*matches = cached->second;
			return !cached->second.empty();
		}

		if (descriptorTarget) {
			auto overridden = mShaderResourceOverrideBindingsByTarget.find(cacheKey);
			auto descriptorCached = mGraphicsSrvTextureOverrideCache.find(cacheKey);
			if (descriptorCached != mGraphicsSrvTextureOverrideCache.end()) {
				mTargetTextureOverrideCache.emplace(cacheKey, descriptorCached->second);
				if (matches)
					*matches = descriptorCached->second;
				return !descriptorCached->second.empty();
			}
			if (!mGraphicsSrvTextureOverrideCacheResolved)
				BuildDescriptorTextureOverrideCache();
			descriptorCached = mGraphicsSrvTextureOverrideCache.find(cacheKey);
			if (descriptorCached != mGraphicsSrvTextureOverrideCache.end()) {
				mTargetTextureOverrideCache.emplace(cacheKey, descriptorCached->second);
				if (matches)
					*matches = descriptorCached->second;
				return !descriptorCached->second.empty();
			}
			if (overridden != mShaderResourceOverrideBindingsByTarget.end()) {
				mTargetTextureOverrideCache.emplace(
					cacheKey,
					std::vector<DX12TextureOverrideMatch>());
				return false;
			}
			if (mSkipDirectDescriptorTargetsActive)
				return false;
			observedDescriptorTarget = true;
			mTargetTextureOverrideCache.emplace(
				cacheKey,
				std::vector<DX12TextureOverrideMatch>());
			return false;
		}
		if (target.kind == Bunny::CommandListTargetKind::This) {
			Microsoft::WRL::ComPtr<ID3D12Resource> retained;
			DX12ThisTargetInfo thisInfo{};
			std::wstring targetAlias;
			if (!ResolveCurrentThisInfo(retained, thisInfo, targetAlias) || !retained)
				return false;
			DX12DescriptorSummary d{};
			d.resource = retained.Get();
			d.hasResourceDesc = true;
			d.resourceDesc = retained->GetDesc();
			d.viewFormat = static_cast<UINT>(thisInfo.viewFormat);
			if (d.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				d.bufferViewOffset = thisInfo.bufferOffset;
				d.bufferViewBytes = thisInfo.bufferBytes ? thisInfo.bufferBytes : d.resourceDesc.Width;
				d.viewSize = d.bufferViewBytes;
			}
			return MatchTextureOverridesForResource(
				retained.Get(), &d, thisInfo.huntHash, matches, thisInfo.extraBindFlags);
		}
		if (target.kind == Bunny::CommandListTargetKind::BackBuffer) {
			const auto bbSelect = static_cast<DX12BackBufferSelect>(target.slot);
			Microsoft::WRL::ComPtr<ID3D12Resource> bb;
			if (!DX12RuntimeState::AcquireCurrentBackBuffer(&bb, bbSelect) || !bb)
				return false;
			DX12DescriptorSummary d{};
			d.kind = DescriptorKind::RTV;
			d.resource = bb.Get();
			d.hasResourceDesc = true;
			d.resourceDesc = bb->GetDesc();
			d.viewFormat = static_cast<UINT>(d.resourceDesc.Format);
			const bool found = MatchTextureOverridesForResource(bb.Get(), &d, 0, matches);
			if (found && matches) {
				for (auto &m : *matches)
					m.thisExtraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
			}
			return found;
		}
		if (target.kind == Bunny::CommandListTargetKind::CursorMask ||
		    target.kind == Bunny::CommandListTargetKind::CursorColor) {
			const auto view = DX12DrawTextureCaptureUtils::CaptureCursor(
				mDevice, nullptr, target.kind == Bunny::CommandListTargetKind::CursorColor);
			if (!view || !view->resource)
				return false;
			DX12DescriptorSummary d{};
			d.kind = DescriptorKind::SRV;
			d.resource = view->resource.Get();
			d.hasResourceDesc = true;
			d.resourceDesc = view->resource->GetDesc();
			d.viewFormat = static_cast<UINT>(view->desc.Format);
			d.viewDimension = static_cast<UINT>(view->desc.ViewDimension);
			const bool found = MatchTextureOverridesForResource(view->resource.Get(), &d, 0, matches);
			if (found && matches) {
				for (auto &m : *matches)
					m.thisExtraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
			}
			return found;
		}
		if (target.kind == Bunny::CommandListTargetKind::IniParams) {
			const auto view = DX12DrawTextureCaptureUtils::CaptureIniParams(mDevice, nullptr, mReloadGeneration);
			if (!view || !view->resource)
				return false;
			DX12DescriptorSummary d{};
			d.kind = DescriptorKind::SRV;
			d.resource = view->resource.Get();
			d.hasResourceDesc = true;
			d.resourceDesc = view->resource->GetDesc();
			d.viewFormat = static_cast<UINT>(view->desc.Format);
			d.viewDimension = static_cast<UINT>(view->desc.ViewDimension);
			const bool found = MatchTextureOverridesForResource(view->resource.Get(), &d, 0, matches);
			if (found && matches) {
				for (auto &m : *matches)
					m.thisExtraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
			}
			return found;
		}
		if (target.kind == Bunny::CommandListTargetKind::RenderTarget ||
		    target.kind == Bunny::CommandListTargetKind::DepthStencil) {
			const bool isDepth = target.kind == Bunny::CommandListTargetKind::DepthStencil;
			const uint32_t extraBindFlags = static_cast<uint32_t>(
				isDepth ? CustomResourceBindFlags::DEPTH_STENCIL : CustomResourceBindFlags::RENDER_TARGET);
			const DX12ModIaReplacement::OutputOverrideState *activeOut = mOutputOverride.Any() ? &mOutputOverride :
				(mReplacement && mReplacement->outputOverride ? mReplacement->outputOverride.get() : nullptr);
			if (activeOut && isDepth && activeOut->hasDepth) {
				if (!activeOut->dsvResource)
					return false;
				DX12DescriptorSummary d{};
				d.kind = DescriptorKind::DSV;
				d.resource = activeOut->dsvResource.Get();
				d.hasResourceDesc = true;
				d.resourceDesc = d.resource->GetDesc();
				d.viewFormat = static_cast<UINT>(activeOut->dsvFormat);
				return MatchTextureOverridesForResource(d.resource, &d, 0, matches, extraBindFlags);
			}
			if (activeOut && !isDepth && target.slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT &&
				(activeOut->rtMask & (1u << target.slot))) {
				if (!activeOut->rtResources[target.slot])
					return false;
				DX12DescriptorSummary d{};
				d.kind = DescriptorKind::RTV;
				d.resource = activeOut->rtResources[target.slot].Get();
				d.hasResourceDesc = true;
				d.resourceDesc = d.resource->GetDesc();
				d.viewFormat = static_cast<UINT>(activeOut->rtFormats[target.slot]);
				return MatchTextureOverridesForResource(d.resource, &d, 0, matches, extraBindFlags);
			}
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
			const size_t idx = isDepth ?
				D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(target.slot);
			bool found = false;
			if (meta && idx < meta->size() && (*meta)[idx].tracked) {
				const auto &out = (*meta)[idx];
				ID3D12Resource *res = out.retainedResource ? out.retainedResource.get() : out.descriptor.resource;
				found = MatchTextureOverridesForResource(res, &out.descriptor, out.descriptor.huntHash, matches, extraBindFlags);
			}
			return found;
		}
		if (target.kind == Bunny::CommandListTargetKind::StreamOutput) {
			constexpr uint32_t soBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT);
			const DX12ModIaReplacement::StreamOutputOverrideState *activeSo = mStreamOutputOverride.Any() ? &mStreamOutputOverride :
				(mReplacement && mReplacement->streamOutputOverride ? mReplacement->streamOutputOverride.get() : nullptr);
			if (activeSo && target.slot < D3D12_SO_BUFFER_SLOT_COUNT &&
				(activeSo->slotMask & (1u << target.slot))) {
				if (!activeSo->resources[target.slot])
					return false;
				const auto &soView = activeSo->views[target.slot];
				ID3D12Resource *res = activeSo->resources[target.slot].Get();
				DX12DescriptorSummary d{};
				d.resource = res;
				d.hasResourceDesc = true;
				d.resourceDesc = res->GetDesc();
				const UINT64 viewBytes = soView.SizeInBytes ? soView.SizeInBytes : d.resourceDesc.Width;
				d.bufferViewBytes = viewBytes;
				d.viewSize = viewBytes;
				const D3D12_GPU_VIRTUAL_ADDRESS va = soView.BufferLocation ? soView.BufferLocation : res->GetGPUVirtualAddress();
				uint32_t hash = 0;
				if (va) {
					DX12BufferResourceSummary summary{};
					if (DX12ResolveBufferResourceByGpuVa(va, viewBytes ? viewBytes : 1u, &summary))
						hash = DX12HashBufferResourceView(&summary, va, viewBytes ? viewBytes : 1u);
				}
				return MatchTextureOverridesForResource(res, &d, hash, matches, soBindFlags);
			}
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			bool found = false;
			if (state && target.slot < D3D12_SO_BUFFER_SLOT_COUNT && state->streamOutputViews[target.slot].BufferLocation) {
				const auto &soView = state->streamOutputViews[target.slot];
				DX12BufferResourceSummary summary{};
				if (DX12ResolveBufferResourceByGpuVa(soView.BufferLocation, soView.SizeInBytes ? soView.SizeInBytes : 1u, &summary)) {
					DX12DescriptorSummary d{};
					d.resource = summary.resource;
					d.hasResourceDesc = summary.hasResourceDesc;
					d.resourceDesc = summary.resourceDesc;
					d.hasResourceHeapType = summary.hasResourceHeapType;
					d.resourceHeapType = summary.resourceHeapType;
					d.bufferViewBytes = soView.SizeInBytes ? soView.SizeInBytes : (summary.hasResourceDesc ? summary.resourceDesc.Width : 0);
					d.viewSize = d.bufferViewBytes;
					const uint32_t hash = DX12HashBufferResourceView(&summary, soView.BufferLocation,
						soView.SizeInBytes ? soView.SizeInBytes : 1u);
					found = MatchTextureOverridesForResource(summary.resource, &d, hash, matches, soBindFlags);
				}
			}
			return found;
		}
		if (target.kind == Bunny::CommandListTargetKind::IndexBuffer) {
			if (!mCurrentIaState.hasIndexBuffer && mCommandList) {
				if (const auto *st = DX12CommandListRuntime::GetStatePtrFast(mCommandList); st && st->ia.hasIndexBuffer) {
					mCurrentIaState.hasIndexBuffer = true;
					mCurrentIaState.indexView = st->ia.indexBuffer;
					mCurrentIaState.indexHash = st->ia.indexBufferHashValid ? st->ia.indexBufferHash : 0u;
				}
			}
			if (mCurrentIaState.hasIndexBuffer && !mCurrentIaState.indexHash &&
				mCurrentIaState.indexView.BufferLocation && mCurrentIaState.indexView.SizeInBytes) {
				mCurrentIaState.indexHash = DX12HashIaBufferContentView(
					mCurrentIaState.indexView.BufferLocation,
					mCurrentIaState.indexView.SizeInBytes,
					0,
					static_cast<UINT>(mCurrentIaState.indexView.Format),
					0);
			}
		} else if (target.kind == Bunny::CommandListTargetKind::VertexBuffer) {
			bool foundSlot = false;
			for (DX12IaBufferHash &vb : mCurrentIaState.vertexBuffers) {
				if (vb.slot == target.slot) {
					foundSlot = true;
					if (!vb.hash && vb.vertexView.BufferLocation && vb.vertexView.SizeInBytes) {
						vb.hash = DX12HashIaBufferContentView(
							vb.vertexView.BufferLocation,
							vb.vertexView.SizeInBytes,
							vb.vertexView.StrideInBytes,
							0,
							vb.slot);
					}
					break;
				}
			}
			if (!foundSlot && mCommandList && target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
				if (const auto *st = DX12CommandListRuntime::GetStatePtrFast(mCommandList); st && st->ia.hasVertexBuffer[target.slot]) {
					DX12IaBufferHash vb{};
					vb.slot = target.slot;
					vb.vertexView = st->ia.vertexBuffers[target.slot];
					vb.hash = st->ia.vertexBufferHashValid[target.slot] ? st->ia.vertexBufferHashes[target.slot] : 0u;
					if (!vb.hash && vb.vertexView.BufferLocation && vb.vertexView.SizeInBytes) {
						vb.hash = DX12HashIaBufferContentView(
							vb.vertexView.BufferLocation,
							vb.vertexView.SizeInBytes,
							vb.vertexView.StrideInBytes,
							0,
							vb.slot);
					}
					mCurrentIaState.vertexBuffers.push_back(vb);
				}
			}
		}
		const bool found = ::FindTargetTextureOverride(
			mCommandList, mCurrentIaState, target, mVm.call.VertexCount, mVm.call.IndexCount, mVm.call.InstanceCount,
			mVm.call.FirstVertex, mVm.call.FirstIndex, mVm.call.FirstInstance, matches,
			nullptr);
		mTargetTextureOverrideCache.emplace(
			cacheKey,
			matches ? *matches : std::vector<DX12TextureOverrideMatch>());
		return found;
	}

	bool RunTextureOverride(
		const DX12TextureOverrideMatch &match, int depth, bool includePost, bool postOnly = false,
		const std::unordered_map<std::wstring, double> *seedLocals = nullptr,
		std::unordered_map<std::wstring, double> *outSavedLocals = nullptr)
	{
		const Bunny::TextureOverrideConfig *config = match.config;
		if (!mReplacement || depth > static_cast<int>(Bunny::MaxCommandListDepth) || !config)
			return true;
		if (!includePost && DX12ProfilingHud::IsEnabled())
			DX12ProfilingHud::AddModOpTextureOverride();
		ThisMatchScope thisScope(&mCurrentThisMatch, &match);
		BoolScope directDescriptorSkipScope(
			&mSkipDirectDescriptorTargetsActive,
			false);

		const DX12CompiledTextureOverridePlan *compiledPlanView =
			GetCompiledTextureOverridePlanPtr(*config);
		const bool compiledTextureOverride =
			compiledPlanView && !compiledPlanView->hasUnsupportedCommandActions;
		if (includePost) {
			if (!match.postRuntimeEffect)
				return true;
			if (compiledTextureOverride) {
				if (compiledPlanView->hasPostCommandListPlan &&
					!ExecuteCompiledCommandListPlan(
						compiledPlanView->postCommandListPlan, depth + 1, true))
					return false;
			} else {
				const std::unordered_map<std::wstring, double> *effectiveSeedLocals = seedLocals;
				if (!effectiveSeedLocals && mDynamicTextureOverridePostLocalsRead && mDynamicTextureOverridePostLocalCursors) {
					if (const auto it = mDynamicTextureOverridePostLocalsRead->find(config);
						it != mDynamicTextureOverridePostLocalsRead->end()) {
						size_t &cursor = (*mDynamicTextureOverridePostLocalCursors)[config];
						if (cursor < it->second.size())
							effectiveSeedLocals = &it->second[cursor++];
					}
				}
				if (!config->actions.empty()) {
					if (!RunActions(config->actions, depth, true, &match, nullptr, true, effectiveSeedLocals, nullptr))
						return false;
				}
				if (!config->commandLists.main.empty()) {
					Bunny::CommandListLinks inheritedLinks;
					inheritedLinks.main = config->commandLists.main;
					if (!RunCommandListLinks(inheritedLinks, depth + 1, true, &match, true))
						return false;
				}
				for (const std::wstring &list : config->commandLists.post) {
					Bunny::CommandListLinks links;
					links.main.push_back(list);
					if (!RunCommandListLinks(links, depth + 1, true, &match, false))
						return false;
				}
			}
			return true;
		}

		if (!match.preRuntimeEffect) {
			QueuePostTextureOverride(match);
			return true;
		}

		std::unordered_map<std::wstring, double> preSavedLocals;
		std::unordered_map<std::wstring, std::unordered_map<std::wstring, double>> preSavedChildLocals;
		const bool capturePreLocals = match.postRuntimeEffect || outSavedLocals != nullptr;

		if (compiledTextureOverride) {
			bool compiledCompleted = true;
			if (compiledPlanView->hasPreCommandListPlan) {
				compiledCompleted = ExecuteCompiledCommandListPlan(
					compiledPlanView->preCommandListPlan, depth + 1, false);
			}
			if (compiledCompleted)
				compiledCompleted = RunCompiledTextureOverridePlan(*compiledPlanView, depth, includePost);
			QueuePostTextureOverride(match);
			if (!compiledCompleted)
				return false;
			if (!config->drawReplaceThisResource.empty())
				ApplySetThisResourceAction(config->drawReplaceThisResource, &match);
			return true;
		} else {
			if (mExecuteCommands) {
				for (const std::wstring &list : config->commandLists.pre) {
					Bunny::CommandListLinks links;
					links.main.push_back(list);
					if (!RunCommandListLinks(links, depth + 1, true, &match, false))
						return false;
				}
			}
#if DX12_TIMING_BUILD
			const bool traceAppendedDraws = mReplacement && DX12DiagLog::DebugEnabled();
			const size_t drawsBeforeAppend = traceAppendedDraws ? mReplacement->draws.size() : 0;
#endif
			DX12_DIAG_QPC(actionsBegin);
			auto *prevChildCapture = std::exchange(
				mCurrentChildLocalsCapture,
				capturePreLocals ? &preSavedChildLocals : nullptr);
			const bool actionsCompleted = RunActions(config->actions, depth, includePost, &match,
				compiledPlanView ? &compiledPlanView->interpretedActions : nullptr, postOnly,
				nullptr, capturePreLocals ? &preSavedLocals : nullptr);
			DX12_PROF_CPU_STAGE("DrawModTextureSection", "interpret_actions",
				compiledPlanView ? compiledPlanView->sectionId : 0, config->actions.size(),
				DX12_DIAG_ELAPSED_US(actionsBegin));
			if (actionsCompleted && mExecuteCommands) {
				for (const std::wstring &list : config->commandLists.main) {
					Bunny::CommandListLinks links;
					links.main.push_back(list);
					if (!RunCommandListLinks(links, depth + 1, false, &match)) {
						mCurrentChildLocalsCapture = prevChildCapture;
						if (outSavedLocals)
							*outSavedLocals = preSavedLocals;
						else if (mSuppressQueuedTextureOverridePost && mDynamicTextureOverridePostLocalsWrite && match.postRuntimeEffect)
							(*mDynamicTextureOverridePostLocalsWrite)[config].push_back(preSavedLocals);
						QueuePostTextureOverride(match,
							preSavedLocals.empty() ? nullptr : &preSavedLocals,
							preSavedChildLocals.empty() ? nullptr : &preSavedChildLocals);
						return false;
					}
				}
			}
			mCurrentChildLocalsCapture = prevChildCapture;
			if (outSavedLocals)
				*outSavedLocals = preSavedLocals;
			else if (mSuppressQueuedTextureOverridePost && mDynamicTextureOverridePostLocalsWrite && match.postRuntimeEffect)
				(*mDynamicTextureOverridePostLocalsWrite)[config].push_back(preSavedLocals);
			QueuePostTextureOverride(match,
				preSavedLocals.empty() ? nullptr : &preSavedLocals,
				preSavedChildLocals.empty() ? nullptr : &preSavedChildLocals);
			if (!actionsCompleted)
				return false;
#if DX12_TIMING_BUILD
			// TIMING-build trace: log every replacement draw this dynamic
			// (VM-executed) texture override appended, with the live
			// $swapkey0 value, so "which mesh variant was actually replayed"
			// is visible in d3d12_log.txt. Compiled out of Release builds.
			if (traceAppendedDraws) {
				auto context = mVm.Context(config->iniNamespace);
				const double swapkey0 = MigotoCommandVmUtils::LookupVariable(
					context, L"$swapkey0");
				for (size_t i = drawsBeforeAppend;
				     i < mReplacement->draws.size(); ++i) {
					const DX12ModIaReplacement::DrawCall &draw =
						mReplacement->draws[i];
					DX12_LOG_DEBUG("DX12IaReplayDiag",
						"event=append_draw section=%S indexed=%d count=%u start=%u base=%d swapkey0=%g",
						config->section.c_str(), draw.indexed ? 1 : 0,
						draw.count, draw.start, draw.baseVertex, swapkey0);
				}
			}
#endif
			if (!config->drawReplaceThisResource.empty())
				ApplySetThisResourceAction(config->drawReplaceThisResource, &match);
			return true;
		}
	}

	bool RunCompiledTextureOverridePlan(
		const DX12CompiledTextureOverridePlan &plan, int depth, bool includePost)
	{
		if (plan.hasMainActionPlan)
			return ExecuteCompiledCommandListPlan(plan.mainActionPlan, depth, includePost);
		AppendResourceViews(plan.indexResource, plan.vertexResources);
		const bool executeActions = mExecuteCommands || mExecuteDrawActions;
		if (executeActions && plan.handlingSkip)
			SetSkip();
		if (executeActions) {
			for (const DX12ModIaReplacement::DrawCall &draw : plan.draws) {
				AppendOrderedDraw(draw);
			}
			for (const DX12ModIaReplacement::DispatchCall &dispatch : plan.dispatches) {
				mReplacement->dispatches.push_back(dispatch);
				MarkChanged();
			}
		}
		return true;
	}

	bool RunCompiledShaderOverridePlan(const DX12CompiledShaderOverridePlan &plan)
	{
		if (plan.unsupported)
			return true;
		BoolScope directDescriptorSkipScope(
			&mSkipDirectDescriptorTargetsActive,
			mSkipDirectDescriptorTargets);
		if (mReplacement) {
			for (const std::wstring &list : plan.postCommandLists)
				mReplacement->AddPostCommandList(list);
		}
		return ExecuteCompiledCommandListPlan(plan.mainPlan, 0, false);
	}

	void CollectDescriptorCheckTargetsFromCompiledPlans(
		const std::vector<DX12CompiledShaderOverridePlan> &plans)
	{
		mDescriptorTargetScratch.clear();
		for (const DX12CompiledShaderOverridePlan &plan : plans) {
			if (!plan.mainPlan.hasDescriptorCheckTargets)
				continue;
			for (const Bunny::CommandListTarget &target :
				 plan.mainPlan.descriptorCheckTargets) {
				bool exists = false;
				for (const Bunny::CommandListTarget &existing :
					 mDescriptorTargetScratch) {
					if (existing.kind == target.kind &&
						existing.stage == target.stage &&
						existing.slot == target.slot) {
						exists = true;
						break;
					}
				}
				if (!exists)
					mDescriptorTargetScratch.push_back(target);
			}
		}
	}

	void BuildDescriptorTextureOverrideCacheForTargets(
		const std::vector<Bunny::CommandListTarget> *targets)
	{
		mGraphicsSrvTextureOverrideCacheResolved = true;
		mDescriptorTextureOverrideCachePrebuilt = true;
		mGraphicsSrvTextureOverrideCache.clear();
		if (!mCommandList)
			return;

		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		if (!snapshot)
			return;
		if (!HasPotentialResolvedDescriptorPrefilterCandidates(
				*snapshot,
				mVm.call.VertexCount,
				mVm.call.IndexCount))
			return;

		static thread_local std::vector<uint32_t> tlsAllowedSectionIds;
		CollectResolvedDescriptorPrefilterSectionIds(
			*snapshot,
			mVm.call.VertexCount,
			mVm.call.IndexCount,
			&tlsAllowedSectionIds);
		if (tlsAllowedSectionIds.empty())
			return;

		auto appendTarget = [this, &snapshot](const Bunny::CommandListTarget &target) {
			const DX12TextureOverrideTargetCacheKey cacheKey = {
				static_cast<uint32_t>(target.kind),
				static_cast<uint32_t>(target.stage),
				target.slot
			};
			std::vector<DX12ResolvedGraphicsSrvBinding> resolvedBindings;
			const auto *resolvedBindingsView = ResolveTargetBindings(*snapshot, target, cacheKey, resolvedBindings);
			if (!resolvedBindingsView || resolvedBindingsView->empty())
				return;

			std::vector<DX12TextureOverrideMatch> resolvedMatches;
			FindDescriptorTextureOverridesFromResolvedBindings(
				snapshot.get(),
				target,
				*resolvedBindingsView,
				mVm.call.VertexCount,
				mVm.call.IndexCount,
				mVm.call.InstanceCount,
				mVm.call.FirstVertex,
				mVm.call.FirstIndex,
				mVm.call.FirstInstance,
				&resolvedMatches);
			if (!resolvedMatches.empty())
				mGraphicsSrvTextureOverrideCache[cacheKey] = std::move(resolvedMatches);
		};

		if (targets) {
			if (targets->empty())
				return;
			for (const Bunny::CommandListTarget &target : *targets)
				appendTarget(target);
			return;
		}

		BuildDescriptorTextureOverrideCache();
	}

	void PrimeDescriptorTextureOverrideCacheForTargets(
		const std::vector<Bunny::CommandListTarget> *targets)
	{
		if (mDescriptorTextureOverrideCachePrebuilt)
			return;
		BuildDescriptorTextureOverrideCacheForTargets(targets);
	}

	void CollectDescriptorCheckTargetsFromActions(
		const std::vector<Bunny::CommandListAction> &actions)
	{
		mDescriptorTargetScratch.clear();
		for (const Bunny::CommandListAction &action : actions) {
			if (action.kind != Bunny::CommandListActionKind::CheckTextureOverride)
				continue;
			if (action.target.kind != Bunny::CommandListTargetKind::ConstantBuffer &&
				action.target.kind != Bunny::CommandListTargetKind::ShaderResource &&
				action.target.kind != Bunny::CommandListTargetKind::UnorderedAccessView)
				continue;
			bool exists = false;
			for (const Bunny::CommandListTarget &existing : mDescriptorTargetScratch) {
				if (existing.kind == action.target.kind &&
					existing.stage == action.target.stage &&
					existing.slot == action.target.slot) {
					exists = true;
					break;
				}
			}
			if (!exists)
				mDescriptorTargetScratch.push_back(action.target);
		}
	}

	bool RunCheckTextureOverrideTarget(
		const Bunny::CommandListTarget &target,
		int depth,
		bool includePost,
		bool explicitPostBoth = false)
	{
		mCheckedTextureOverrideSlots.insert(DX12TextureOverrideTargetCacheKey{
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot
		});
		if (!explicitPostBoth && !HasTextureOverrideRuntimeEffect(includePost))
			return true;
		if (explicitPostBoth && !HasTextureOverrideRuntimeEffect(false) && !HasTextureOverrideRuntimeEffect(true))
			return true;
		mTargetMatchScratch.clear();
		{
			DX12_PROF_STAGE_SCOPE(DrawTextureOverrideTargetLookup);
			if (!FindTargetTextureOverride(target, &mTargetMatchScratch))
				return true;
		}
		// Matched commands can check another target on this executor.
		// Keep the current matches alive while the nested check uses scratch.
		std::vector<DX12TextureOverrideMatch> matches;
		matches.swap(mTargetMatchScratch);
		DX12_PROF_STAGE_SCOPE(DrawTextureOverrideMatchedCommands);
		bool completed = true;
		if (explicitPostBoth) {
			// DX11 explicit pre/post checktextureoverride runs all matching pre lists, then all matching post lists at the call site.
			BoolScope suppressQueue(&mSuppressQueuedTextureOverridePost, true);
			std::vector<std::unordered_map<std::wstring, double>> perMatchLocals(matches.size());
			for (size_t mi = 0; mi < matches.size(); ++mi) {
				auto &match = matches[mi];
				if (!match.thisTarget)
					match.thisTarget = target;
				if (!RunTextureOverride(match, depth + 1, false, false, nullptr, &perMatchLocals[mi])) {
					completed = false;
					break;
				}
			}
			if (completed) {
				for (size_t mi = 0; mi < matches.size(); ++mi) {
					auto &match = matches[mi];
					if (!RunTextureOverride(match, depth + 1, true, true, &perMatchLocals[mi], nullptr)) {
						completed = false;
						break;
					}
				}
			}
		} else {
			for (DX12TextureOverrideMatch &match : matches) {
				if (!match.thisTarget)
					match.thisTarget = target;
				if (!RunTextureOverride(match, depth + 1, includePost, includePost)) {
					completed = false;
					break;
				}
			}
		}
		matches.swap(mTargetMatchScratch);
		return completed;
	}

	bool RunCompiledCommandListPlan(
		const std::wstring &name, int depth, bool includePost,
		bool *outCompleted = nullptr, bool knownNotCustomCompute = false)
	{
		if (outCompleted)
			*outCompleted = true;
		if (!mReplacement)
			return false;
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		if (!snapshot || snapshot->compiledCommandListPlans.empty())
			return false;
		const auto found = snapshot->compiledCommandListPlans.find(name);
		if (found == snapshot->compiledCommandListPlans.end() || !found->second)
			return false;
		const DX12CompiledCommandListPlan *plan = found->second.get();
		if (!knownNotCustomCompute && IsCustomComputeCommandList(name))
			return false;
		const bool preEff = HasCommandListRuntimeEffect(name, false);
		const bool postEff = includePost && HasCommandListRuntimeEffect(name, true);
		if (includePost ? (!preEff && !postEff) : !preEff)
			return false;
		if (!EnterCommandList(name))
			return true;
		bool completed = true;
		if (includePost) {
			if (preEff)
				completed = ExecuteCompiledCommandListPlan(*plan, depth, false, false);
			if (completed && postEff)
				completed = ExecuteCompiledCommandListPlan(*plan, depth, true, true);
		} else {
			completed = ExecuteCompiledCommandListPlan(*plan, depth, false, false);
		}
		if (outCompleted)
			*outCompleted = completed;
		LeaveCommandList();
		return true;
	}

	bool ExecuteCompiledCommandListPlan(
		const DX12CompiledCommandListPlan &plan, int depth, bool includePost, bool postOnly = false)
	{
		const bool executeActions = mReplacement && (mExecuteCommands || mExecuteDrawActions);
		if (plan.hasDescriptorCheckTargets && !plan.descriptorCheckTargets.empty())
			PrimeDescriptorTextureOverrideCacheForTargets(&plan.descriptorCheckTargets);
		if (!plan.ops.empty()) {
			for (const DX12CompiledCommandListPlan::Op &op : plan.ops) {
				if (postOnly && op.kind != DX12CompiledCommandListPlan::Op::Kind::CheckTextureOverride)
					continue;
				switch (op.kind) {
				case DX12CompiledCommandListPlan::Op::Kind::HandlingSkip:
					if (executeActions)
						SetSkip();
					break;
				case DX12CompiledCommandListPlan::Op::Kind::SetIndexBuffer:
					AppendResourceViews(
						op.resource,
						std::vector<DX12CompiledVertexResourceBinding>());
					break;
				case DX12CompiledCommandListPlan::Op::Kind::SetVertexBuffer:
					AppendResourceViews(
						L"",
						std::vector<DX12CompiledVertexResourceBinding>{
							{ op.target.slot, op.resource }});
					break;
				case DX12CompiledCommandListPlan::Op::Kind::SetShaderResource:
					ApplySetDescriptorResourceAction(op.target, op.resource, op.preserveSrvOnNull);
					break;
				case DX12CompiledCommandListPlan::Op::Kind::SetConstantBuffer:
					ApplySetDescriptorResourceAction(op.target, op.resource, op.preserveSrvOnNull);
					break;
				case DX12CompiledCommandListPlan::Op::Kind::SetUnorderedAccessView:
					ApplySetDescriptorResourceAction(op.target, op.resource, op.preserveSrvOnNull);
					break;
				case DX12CompiledCommandListPlan::Op::Kind::Draw:
					if (executeActions)
						AppendOrderedDraw(plan.draws[op.actionIndex]);
					break;
				case DX12CompiledCommandListPlan::Op::Kind::DrawAutoStreamOut:
					if (executeActions)
						AppendDrawAuto();
					break;
				case DX12CompiledCommandListPlan::Op::Kind::Dispatch:
					if (executeActions) {
						BlockIndependentCache();
						mReplacement->dispatches.push_back(plan.dispatches[op.actionIndex]);
						MarkChanged();
					}
					break;
				case DX12CompiledCommandListPlan::Op::Kind::CheckTextureOverride:
					if (!mExecuteCommands)
						break;
					BlockIndependentCache();
					if (!RunCheckTextureOverrideTarget(op.target, depth, includePost))
						return false;
					break;
				}
			}
			return true;
		}
		AppendResourceViews(plan.indexResource, plan.vertexResources);
		if (plan.handlingSkip)
			SetSkip();
		return true;
	}

	const std::vector<DX12CurrentShaderResourceBinding> *GetGraphicsSrvBindings()
	{
		if (!mCommandList)
			return nullptr;
		if (!mGraphicsSrvBindingsResolved) {
			mGraphicsSrvBindingsResolved = true;
			// DX11 draw-time matching consumes the current bound resources, not a
			// stripped patch layout. TextureOverride matching and draw SRV patching
			// therefore share the same fully resolved current SRV snapshot.
			DX12BindingTracker::GetCurrentShaderResourceBindings(
				mCommandList,
				false,
				D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
				&mGraphicsSrvBindings);
			for (const auto &overrideEntry : mShaderResourceOverrideBindingsByTarget) {
				const DX12TextureOverrideTargetCacheKey &key = overrideEntry.first;
				if (key.kind != static_cast<uint32_t>(Bunny::CommandListTargetKind::ShaderResource) ||
				    key.stage == static_cast<uint32_t>(Bunny::CommandListShaderStage::Compute)) {
					continue;
				}
				Bunny::CommandListTarget target;
				target.kind = Bunny::CommandListTargetKind::ShaderResource;
				target.stage = static_cast<Bunny::CommandListShaderStage>(key.stage);
				target.slot = key.slot;
				mGraphicsSrvBindings.erase(
					std::remove_if(
						mGraphicsSrvBindings.begin(),
						mGraphicsSrvBindings.end(),
						[&target](const DX12CurrentShaderResourceBinding &binding) {
							return DescriptorBindingMatchesTarget(binding, target);
						}),
					mGraphicsSrvBindings.end());
				for (const DX12ResolvedGraphicsSrvBinding &resolved : overrideEntry.second.bindings)
					mGraphicsSrvBindings.push_back(resolved.binding);
			}
		}
		return &mGraphicsSrvBindings;
	}

	bool ReadDrawHasOverride();
	float ReadTextureFilter(Bunny::CommandListShaderStage stage, unsigned slot, bool candidateOnly);
	float ReadTargetTextureFilter(std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly);
	float ReadRtDimension(bool height) const
	{
		if (mRecordIndependentCacheDeps)
			mIndependentCacheDeps.readOutputMetadata = true;
		if (mUnbindRenderTargets)
			return -1.0f;
		if ((mOutputOverride.rtMask & 1u) != 0)
			return DX12ReadBoundRtDimension(mCommandList, mOutputOverride.rtResources[0].Get(), true, height);
		const bool hasOverride = mReplacement && mReplacement->outputOverride &&
			(mReplacement->outputOverride->rtMask & 1u) != 0;
		ID3D12Resource *overrideRt0 = hasOverride ? mReplacement->outputOverride->rtResources[0].Get() : nullptr;
		return DX12ReadBoundRtDimension(mCommandList, overrideRt0, hasOverride, height);
	}
	float ReadTargetPoolIndex(std::wstring_view targetName, std::wstring_view iniNamespace) const
	{
		if (targetName.size() >= 8 && _wcsnicmp(targetName.data(), L"resource", 8) == 0) {
			const auto scoped = Bunny::MigotoCommandListParserText::ResolveResourceReference(
				std::wstring(targetName), std::wstring(iniNamespace));
			bool wasDrawLocal = false;
			const auto resolved = ResolveLocalResourceAlias(scoped, &wasDrawLocal);
			if (wasDrawLocal) {
				if (!resolved.empty() && resolved.front() == L'\x1f')
					return DX12EvaluateTargetPoolIndex(this, resolved, {});
				return -2.0f;
			}
		}
		return DX12EvaluateTargetPoolIndex(this, targetName, iniNamespace);
	}
	bool SlotHasDrawOverride(const DX12CommandExecutionRuntimeSnapshot &snapshot, const Bunny::CommandListTarget &target);
	const std::vector<DX12ResolvedGraphicsSrvBinding> *ResolveTargetBindings(
		const DX12CommandExecutionRuntimeSnapshot &snapshot, const Bunny::CommandListTarget &target,
		const DX12TextureOverrideTargetCacheKey &key, std::vector<DX12ResolvedGraphicsSrvBinding> &scratch);

	UINT64 ReadOriginalPixelSrvProperty(UINT slot, MigotoCommandVmUtils::PixelSrvProperty property)
	{
		using Property = MigotoCommandVmUtils::PixelSrvProperty;
		if (property == Property::ColorTargetCount || property == Property::DeclaredTexture) {
			if (!mDirectPassLayout) {
				const auto *runtime = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
				mDirectPassLayout = DX12GetDirectDrawPassLayout(runtime ? runtime->pipelineState : nullptr);
			}
			if (property == Property::ColorTargetCount)
				return mDirectPassLayout->colorTargets;
			return mDirectPassLayout->pixelReflected && slot < 64 && ((mDirectPassLayout->pixelTextures >> slot) & 1) != 0;
		}
		auto &cache = mScratch->originalPixelSrvMetadata;
		auto found = std::find_if(cache.begin(), cache.end(),
			[slot](const auto &entry) { return entry.shaderRegister == slot; });
		if (found == cache.end()) {
			DX12CommandListExecutorScratch::PixelSrvMetadata entry;
			entry.shaderRegister = slot;
			std::vector<DX12CurrentShaderResourceBinding> bindings;
			if (mCommandList && DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
					mCommandList, false, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, 0, &bindings)) {
				for (const auto &binding : bindings) {
					const auto &descriptor = binding.descriptor;
					if ((binding.shaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL &&
						binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL) || !binding.hasDescriptor ||
						!descriptor.resource || !descriptor.hasResourceDesc ||
						descriptor.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
						continue;
					const auto &texture = descriptor.resourceDesc;
					entry.format = descriptor.viewFormat ? descriptor.viewFormat : static_cast<UINT>(texture.Format);
					entry.width = texture.Width;
					entry.height = texture.Height;
					entry.mips = texture.MipLevels
						? texture.MipLevels
						: static_cast<UINT>(std::bit_width((std::max)(static_cast<unsigned>(texture.Width), texture.Height)));
					break;
				}
			}
			cache.push_back(entry);
			found = std::prev(cache.end());
		}
		switch (property) {
		case Property::Format: return found->format;
		case Property::Width: return found->width;
		case Property::Height: return found->height;
		case Property::Mips: return found->mips;
		case Property::DeclaredTexture:
		case Property::ColorTargetCount: break;
		}
		return 0;
	}

	const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &
	GetTextureOverrideRuntimeSnapshot()
	{
		if (!mTextureOverrideRuntimeSnapshotResolved) {
			mTextureOverrideRuntimeSnapshotResolved = true;
			mTextureOverrideRuntimeSnapshot = SnapshotCommandExecutionRuntimeShared();
		}
		return mTextureOverrideRuntimeSnapshot;
	}

	// A nested run and a reset must consult the same load generation as this executor's plans.
	const Bunny::CommandListConfig *SnapshotCommandListConfig(const std::wstring &name)
	{
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		if (!snapshot)
			return {};
		const bool inProxyDestinations = IsCommandListProxyDestFast(snapshot.get(), std::wstring_view(name));
		const bool proxyCandidate = Bunny::DX12CommandListProxyStore::Instance().HasAny() || inProxyDestinations;
		if (proxyCandidate) {
			const std::wstring resolved = Bunny::DX12CommandListProxyStore::Instance().ResolveSection(name);
			if (inProxyDestinations || resolved != name) {
				observedDynamicCommandState = true;
				BlockIndependentCache();
			}
			const auto found = snapshot->commandLists.find(resolved);
			return found == snapshot->commandLists.end() ? nullptr : found->second.get();
		}
		const auto found = snapshot->commandLists.find(name);
		return found == snapshot->commandLists.end() ? nullptr : found->second.get();
	}

	const Bunny::CommandListConfig *ResolveRunTarget(const Bunny::CommandListAction &action,
		const DX12InterpretedTextureActionsPlan *plan, size_t index)
	{
		if (plan && !plan->runTargets.empty() && plan->runTargets[index])
			return plan->runTargets[index].get();
		return SnapshotCommandListConfig(action.commandList);
	}

	struct TlsCompiledTextureOverridePlanEntry
	{
		UINT64 reloadGen = 0;
		const DX12CommandExecutionRuntimeSnapshot *snap = nullptr;
		const Bunny::TextureOverrideConfig *cfg = nullptr;
		const DX12CompiledTextureOverridePlan *plan = nullptr;
	};

	struct TlsPureSegCacheEntry
	{
		std::uint64_t fastRevision = 0;
		bool resolvable = false;
		bool initialized = false;
		std::vector<size_t> readSlots;
		std::vector<size_t> writeSlots;
		std::vector<double> lastReadVals;
		std::vector<double> lastWriteVals;
	};

	struct TlsPureSegCache
	{
		std::uint64_t fastRevision = 0;
		std::unordered_map<uint64_t, TlsPureSegCacheEntry> entries;
	};

	struct TlsRunListPlans
	{
		UINT64 reloadGen = 0;
		const DX12CommandExecutionRuntimeSnapshot *snap = nullptr;
		const Bunny::CommandListConfig *cfg = nullptr;
		const DX12CompiledCommandListPlan *compiledPlan = nullptr;
		const DX12InterpretedTextureActionsPlan *actionPlan = nullptr;
		bool preEffect = true;
		bool postEffect = true;
	};

	const DX12CompiledTextureOverridePlan *
	GetCompiledTextureOverridePlanPtr(const Bunny::TextureOverrideConfig &config)
	{
		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		if (!snapshot || snapshot->compiledTextureOverridePlans.empty())
			return nullptr;
		static constexpr size_t kSlots = 64;
		static thread_local std::array<TlsCompiledTextureOverridePlanEntry, kSlots> tlsCache{};
		const uintptr_t p = reinterpret_cast<uintptr_t>(&config);
		auto &slot = tlsCache[((p >> 4) ^ (p >> 11)) & (kSlots - 1)];
		if (slot.reloadGen == mReloadGeneration && slot.snap == snapshot.get() && slot.cfg == &config)
			return slot.plan;
		auto found = snapshot->compiledTextureOverridePlans.find(config.section);
		const DX12CompiledTextureOverridePlan *plan =
			found == snapshot->compiledTextureOverridePlans.end() ? nullptr : found->second.get();
		slot = { mReloadGeneration, snapshot.get(), &config, plan };
		return plan;
	}

	std::shared_ptr<const DX12CompiledTextureOverridePlan>
	GetCompiledTextureOverridePlan(const Bunny::TextureOverrideConfig &config)
	{
		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		if (!snapshot)
			return nullptr;
		auto found = snapshot->compiledTextureOverridePlans.find(config.section);
		return found == snapshot->compiledTextureOverridePlans.end() ?
			nullptr : found->second;
	}

	std::shared_ptr<const DX12CompiledShaderOverridePlan>
	GetCompiledShaderOverridePlan(const std::wstring &section)
	{
		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		if (!snapshot)
			return nullptr;
		auto found = snapshot->compiledShaderOverridePlans.find(section);
		return found == snapshot->compiledShaderOverridePlans.end() ?
			nullptr : found->second;
	}

	std::shared_ptr<const DX12CompiledCommandListPlan>
	GetCompiledCommandListPlan(const std::wstring &name)
	{
		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		if (!snapshot || snapshot->compiledCommandListPlans.empty())
			return nullptr;
		auto found = snapshot->compiledCommandListPlans.find(name);
		return found == snapshot->compiledCommandListPlans.end() ?
			nullptr : found->second;
	}

	bool HasTextureOverrideRuntimeEffect(bool includePost)
	{
		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		return !snapshot || (includePost ?
			snapshot->anyTextureOverridePostRuntimeEffect :
			snapshot->anyTextureOverridePreRuntimeEffect);
	}

	bool HasCommandListRuntimeEffect(const std::wstring &name, bool includePost)
	{
		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		return !snapshot || CommandListRuntimeEffectLocked(snapshot.get(), name, includePost);
	}

	static bool IsCustomComputeCommandList(const std::wstring &name)
	{
		if (!Bunny::DX12CustomShaderElementParser::IsCustomShaderSectionName(name))
			return false;
		const auto snapshot = gCustomShaderElementSnapshot.load(std::memory_order_acquire);
		if (!snapshot)
			return false;
		const auto found = snapshot->find(name);
		return found != snapshot->end() && found->second.IsComputeOnly();
	}

	bool RememberCustomComputeResource(const Bunny::CommandListTarget &target, const std::wstring &name,
		bool unlessNull, bool rawView = false, std::optional<DX12ComputeBufferSnapshot> directRegion = {},
		Bunny::ResourceCopyOptionFlags copyOptions = Bunny::ResourceCopyOptionFlags::None)
	{
		if (!mExecuteCommands)
			return true;
		const auto type = DescriptorRangeTypeForTarget(target.kind);
		if (directRegion) {
			DX12ComputeResourceRef ref;
			ref.directRegion = std::move(*directRegion);
			ref.rawView = rawView || ref.directRegion->rawView;
			mComputeResources.insert_or_assign({type, target.slot}, std::move(ref));
			return true;
		}
		const bool isCopyDesc = Bunny::HasCopyOption(copyOptions, Bunny::ResourceCopyOptionFlags::CopyDesc);
		const bool isCopy = Bunny::HasCopyOption(copyOptions, Bunny::ResourceCopyOptionFlags::Copy) || isCopyDesc;
		if (isCopy && type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && mDevice && mCommandList) {
			const auto stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(name);
			if (!stripped.empty() && _wcsicmp(stripped.c_str(), L"null") != 0) {
				if (!mComputeSession)
					mComputeSession = std::make_unique<DX12CustomComputeSession>();
				DX12ComputeBufferSnapshot copySnap;
				if (DX12PrepareComputeUavCopy(mDevice, mCommandList, target.slot, name, *mComputeSession, copySnap, isCopyDesc, rawView)) {
					DX12ComputeResourceRef ref;
					ref.directRegion = std::move(copySnap);
					ref.rawView = rawView || ref.directRegion->rawView;
					mComputeResources.insert_or_assign({type, target.slot}, std::move(ref));
					observedDynamicCommandState = true;
					return true;
				}
				if (unlessNull)
					return false;
			}
		}
		auto reference = DX12ComputeResourceRef::CaptureSlot(type, name, mDevice, mCommandList, mComputeSession.get(), unlessNull);
		if (!reference)
			return false;
		reference->rawView = rawView;
		mComputeResources.insert_or_assign({type, target.slot}, std::move(*reference));
		return true;
	}

	bool RememberCustomComputeTexture(const Bunny::CommandListTarget &target,
		std::shared_ptr<const DX12TextureView> view, bool unlessNull)
	{
		if (!mExecuteCommands)
			return true;
		if (target.kind != Bunny::CommandListTargetKind::ShaderResource)
			return false;
		if (view && view->resource) {
			DX12ComputeResourceRef ref;
			ref.texture = std::move(view);
			mComputeResources.insert_or_assign({ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, target.slot }, std::move(ref));
			observedDynamicCommandState = true;
			return true;
		}
		if (unlessNull)
			return false;
		return RememberCustomComputeResource(target, L"null", false);
	}

	const Bunny::DX12CustomShaderElementSpec *ActiveCustomComputeSpec() const
	{
		for (auto it = mCallerGraphicsStates.rbegin(); it != mCallerGraphicsStates.rend(); ++it) {
			if (*it && (*it)->hasStage[5] && _wcsicmp((*it)->stageFiles[5].c_str(), L"null") != 0)
				return *it;
		}
		return nullptr;
	}

	bool DispatchCustomShader(const Bunny::DX12CustomShaderElementSpec &spec, const std::array<UINT, 3> &groups,
		const float *localIniParams, UINT64 generation, const DX12NamedDispatchOffset *indirect = nullptr)
	{
		if (!mComputeSession)
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		return DX12RunCustomCompute(mDevice, mCommandList, spec, mComputeResources, groups, *mComputeSession,
			localIniParams, generation, indirect);
	}

	bool DispatchCustomShaderAction(const Bunny::DX12CustomShaderElementSpec &spec, const Bunny::CommandListAction &action,
		MigotoCommandVmUtils::State &vm, UINT64 generation)
	{
		if (action.kind == Bunny::CommandListActionKind::DispatchIndirect) {
			std::array<uint32_t, 5> args;
			if (action.argCount != 1 || !ResolveDx12CommandArguments(vm, action, args))
				return false;
			if (action.poolReference) {
				std::wstring slotName;
				if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
						vm, generation, false, false, slotName))
					return false;
				const DX12NamedDispatchOffset indirect{slotName, args[0]};
				return DispatchCustomShader(spec, {}, vm.localIniParams, generation, &indirect);
			}
			if (action.sourceTarget) {
				Bunny::CommandListTarget srcTarget = *action.sourceTarget;
				if (srcTarget.IsDynamicSlot()) {
					uint32_t dynSlot = 0;
					if (!DX12ResolveDynamicSlot(vm, srcTarget, action.iniNamespace, &dynSlot))
						return false;
					srcTarget.slot = dynSlot;
					srcTarget.slotExpression.clear();
				}
				Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
				DX12ThisTargetInfo thisInfo{};
				std::wstring alias;
				const bool hasThis = srcTarget.kind == Bunny::CommandListTargetKind::This &&
					ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
				DX12ComputeBufferSnapshot snap;
				if (!DX12ResolveIndirectSourceSlot(mDevice, mCommandList, mComputeSession.get(),
						&mComputeResources, srcTarget, hasThis ? &thisInfo : nullptr, snap))
					return false;
				const std::wstring emptyName;
				const DX12NamedDispatchOffset indirect{emptyName, args[0], std::move(snap)};
				return DispatchCustomShader(spec, {}, vm.localIniParams, generation, &indirect);
			}
			const DX12NamedDispatchOffset indirect{action.resource, args[0]};
			return DispatchCustomShader(spec, {}, vm.localIniParams, generation, &indirect);
		}
		std::array<UINT, 3> groups;
		return ResolveDx12Dispatch(vm, action, groups) && DispatchCustomShader(spec, groups, vm.localIniParams, generation);
	}

	bool CaptureComputeSourceBufferSnapshot(const Bunny::CommandListTarget &srcTarget, DX12ComputeBufferSnapshot &snap)
	{
		if (srcTarget.kind == Bunny::CommandListTargetKind::This) {
			Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
			DX12ThisTargetInfo thisInfo{};
			std::wstring thisAlias;
			return ResolveCurrentThisInfo(retainedThis, thisInfo, thisAlias) &&
				DX12ResolveIndirectSourceSlot(mDevice, mCommandList, mComputeSession.get(),
					&mComputeResources, srcTarget, &thisInfo, snap);
		}
		return DX12CaptureBoundSlotBufferSnapshot(
			mDevice, mCommandList, srcTarget, &mComputeResources, *mComputeSession, snap);
	}

	__declspec(noinline) bool RunCustomCompute(const Bunny::CommandListConfig &list, bool includePost, bool *outCompleted = nullptr,
		int depth = 0, const Bunny::DX12CustomShaderElementSpec *preResolvedSpec = nullptr, bool hasPreResolvedSpec = false)
	{
		if (outCompleted)
			*outCompleted = true;
		if (!hasPreResolvedSpec && !Bunny::DX12CustomShaderElementParser::IsCustomShaderSectionName(list.section))
			return false;
		const Bunny::DX12CustomShaderElementSpec *specPtr = preResolvedSpec;
		std::shared_ptr<const DX12CustomShaderElementMap> snapshot;
		if (!hasPreResolvedSpec) {
			snapshot = gCustomShaderElementSnapshot.load(std::memory_order_acquire);
			if (!snapshot)
				return false;
			const auto found = snapshot->find(list.section);
			if (found == snapshot->end())
				return false;
			specPtr = &found->second;
		}
		if (!specPtr || !specPtr->IsComputeOnly())
			return false;
		if (!mSavedCallerSrvSlots.empty())
			FlushAllSavedCallerSrvSlots();
		BlockIndependentCache();
		mVm.computeDispatchSucceeded = false;
		const auto generation = DX12ModGetReloadGenerationFast();
		if (!mExecuteCommands || !mDevice || !mCommandList || !EnterCommandList(list.section))
			return true;
		const auto savedComputeResources = mComputeResources;
		std::vector<float> uncachedIniParams;
		CommandVmRunScope vmScope(&mVm, true, mReloadGeneration);
		if (specPtr->localComputeIniParams) {
			const unsigned slots = Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
			const auto depth = mCommandListStack.size();
			auto &storage = mScratch->computeIniParamsByDepth;
			// A nested invocation retains its parent's pointer and zeros only its own storage.
			auto &localIniParams = depth && depth <= storage.size() ? storage[depth - 1] : uncachedIniParams;
			localIniParams.assign(slots * 4, 0.0f);
			mVm.localIniParams = localIniParams.data();
			mVm.localIniParamSlots = slots;
		} else {
			mVm.localIniParams = nullptr;
			mVm.localIniParamSlots = 0;
		}
		bool dispatched = false;
		bool complete = true;
		bool aborted = false;
		const DX12InterpretedTextureActionsPlan *actionPlan = nullptr;
		if (!DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::InterpretComputeActions)) {
			const auto &config = GetTextureOverrideRuntimeSnapshot();
			if (config) {
				const auto plan = config->commandListActionPlans.find(&list);
				if (plan != config->commandListActionPlans.end())
					actionPlan = &plan->second;
			}
		}
		const bool hasPostActions = std::any_of(list.actions.begin(), list.actions.end(),
			[](const Bunny::CommandListAction &action) {
				using Kind = Bunny::CommandListActionKind;
				using Phase = Bunny::CommandListActionPhase;
				if (action.phase == Phase::PostOnly || action.kind == Kind::PostVariableAssignment)
					return true;
				if (action.phase == Phase::PreOnly)
					return false;
				if (action.kind == Kind::HandlingAbort ||
					action.kind == Kind::CheckTextureOverride ||
					action.kind == Kind::SetCommandListProxy)
					return true;
				if (action.kind == Kind::Run && !Bunny::IsCustomShaderName(action.commandList))
					return true;
				return false;
			});
		const auto runPass = [&](bool postPass) -> bool {
			for (size_t index = 0; index < list.actions.size(); ++index) {
				const auto &action = list.actions[index];
				if (!ShouldRunActionInPass(action, postPass))
					continue;
				if (!postPass && actionPlan && actionPlan->ApplyComputeAction(mVm, index, action)) {
					observedDynamicCommandState = true;
					continue;
				}
				if (ApplyVmAction(action, postPass ? true : includePost, postPass) || !mVm.Active())
					continue;
				if (action.kind == Bunny::CommandListActionKind::HandlingAbort)
					return false;
				if (action.target.stage == Bunny::CommandListShaderStage::Compute &&
					(action.kind == Bunny::CommandListActionKind::SetShaderResource ||
					 action.kind == Bunny::CommandListActionKind::SetConstantBuffer ||
					 action.kind == Bunny::CommandListActionKind::SetUnorderedAccessView)) {
					const bool rawView = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView);
					if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache))
						DX12InvalidateLoadedResourceViews(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
					if (action.bufferRegion) {
						if (mDevice && mCommandList) {
							const auto &copy = *action.bufferRegion;
							auto context = mVm.Context(action.iniNamespace);
							context.requireDeclaredVariables = true;
							using Parser = MigotoCommandVmUtils::ExpressionParser;
							Parser start(copy.offset, context, Parser::Mode::Validated);
							Parser length(copy.length, context, Parser::Mode::Validated);
							const double offsetBytes = start.Parse();
							const double lengthBytes = length.Parse();
							if (const auto region = migoto::ReadBufferRegion(offsetBytes, lengthBytes); region && start.ok && length.ok) {
								if (!mComputeSession)
									mComputeSession = std::make_unique<DX12CustomComputeSession>();
								Bunny::CommandListTarget resolvedTarget = action.target;
								uint32_t resolvedSlot = resolvedTarget.slot;
								if (!resolvedTarget.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, resolvedTarget, action.iniNamespace, &resolvedSlot)) {
									resolvedTarget.slot = resolvedSlot;
									resolvedTarget.slotExpression.clear();
									std::wstring regionSrc = copy.source;
									bool srcResolved = true;
									if (copy.sourcePool) {
										srcResolved = DX12ResolveGeneralPoolSlotName(*copy.sourcePool, action.iniNamespace,
											mVm, generation, false, false, regionSrc);
									}
									Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
									DX12ThisTargetInfo thisInfo{};
									std::wstring thisAlias;
									ID3D12Resource *thisAlloc = nullptr;
									D3D12_RESOURCE_STATES thisState = D3D12_RESOURCE_STATE_GENERIC_READ;
									if (copy.sourceTarget.kind == Bunny::CommandListTargetKind::This) {
										if (ResolveCurrentThisInfo(retainedThis, thisInfo, thisAlias) && retainedThis) {
											thisAlloc = retainedThis.Get();
											thisState = thisInfo.hasFallbackState ? thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
										} else {
											srcResolved = false;
										}
									}
									DX12ComputeBufferSnapshot snap;
									const bool cbvAlign = resolvedTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer;
									if (srcResolved && DX12ResolveBufferRegionRef(mDevice, mCommandList, regionSrc, copy.sourceTarget, *region,
											cbvAlign, rawView || copy.IsRaw(), *mComputeSession, snap, nullptr, nullptr,
											thisAlloc, thisState, &mComputeResources))
										RememberCustomComputeResource(resolvedTarget, {}, action.preserveSrvOnNull, rawView || copy.IsRaw(), std::move(snap));
								}
							}
						}
					} else if (action.target.IsRange()) {
						uint32_t first = 0, count = 0;
						if (DX12ResolveSlotRange(mVm, action.target, action.iniNamespace, &first, &count)) {
							if (action.poolReference) {
								const auto &srcOp = action.poolReference->source;
								if (!srcOp.rangeEnd.empty()) {
									std::vector<std::wstring> srcNames;
									if (DX12ResolveGeneralPoolRangeNames(srcOp, action.iniNamespace,
											mVm, generation, false, srcNames) && srcNames.size() == count) {
										for (uint32_t i = 0; i < count; ++i) {
											Bunny::CommandListTarget slotTarget = action.target;
											slotTarget.slot = first + i;
											slotTarget.rangeStartExpression.clear();
											slotTarget.rangeEndExpression.clear();
											RememberCustomComputeResource(slotTarget, srcNames[i], action.preserveSrvOnNull, rawView, {}, action.copyOptions);
										}
									}
								} else {
									std::wstring slotName;
									if (DX12ResolveGeneralPoolSlotName(srcOp, action.iniNamespace, mVm, generation, false, false, slotName)) {
										for (uint32_t i = 0; i < count; ++i) {
											Bunny::CommandListTarget slotTarget = action.target;
											slotTarget.slot = first + i;
											slotTarget.rangeStartExpression.clear();
											slotTarget.rangeEndExpression.clear();
											RememberCustomComputeResource(slotTarget, slotName, action.preserveSrvOnNull, rawView, {}, action.copyOptions);
										}
									}
								}
							} else if (action.sourceTarget && action.sourceTarget->IsRange()) {
								uint32_t srcFirst = 0, srcCount = 0;
								if (DX12ResolveSlotRange(mVm, *action.sourceTarget, action.iniNamespace, &srcFirst, &srcCount) &&
									srcCount == count) {
									if (!mComputeSession)
										mComputeSession = std::make_unique<DX12CustomComputeSession>();
									std::vector<DX12ComputeBufferSnapshot> snaps(count);
									std::vector<bool> hasSnap(count, false);
									std::vector<std::shared_ptr<const DX12TextureView>> texViews(count);
									const bool allowTexture = action.target.kind == Bunny::CommandListTargetKind::ShaderResource;
									for (uint32_t i = 0; i < count; ++i) {
										Bunny::CommandListTarget s = *action.sourceTarget;
										s.slot = srcFirst + i;
										s.rangeStartExpression.clear();
										s.rangeEndExpression.clear();
										hasSnap[i] = DX12CaptureBoundSlotBufferSnapshot(
											mDevice, mCommandList, s, &mComputeResources, *mComputeSession, snaps[i]);
										if (!hasSnap[i] && allowTexture)
											ReadGraphicsTexture(s, texViews[i], action.sourceCopy, action.iniNamespace);
									}
									for (uint32_t i = 0; i < count; ++i) {
										Bunny::CommandListTarget slotTarget = action.target;
										slotTarget.slot = first + i;
										slotTarget.rangeStartExpression.clear();
										slotTarget.rangeEndExpression.clear();
										if (hasSnap[i]) {
											RememberCustomComputeResource(slotTarget, {}, action.preserveSrvOnNull, rawView || snaps[i].rawView, std::move(snaps[i]), action.copyOptions);
										} else if (texViews[i] && texViews[i]->resource) {
											RememberCustomComputeTexture(slotTarget, std::move(texViews[i]), action.preserveSrvOnNull);
										} else if (!action.preserveSrvOnNull) {
											if (allowTexture)
												RememberCustomComputeTexture(slotTarget, {}, false);
											else
												RememberCustomComputeResource(slotTarget, L"null", false, rawView, {}, action.copyOptions);
										}
									}
								}
							} else if (action.sourceTarget) {
								Bunny::CommandListTarget srcTarget = *action.sourceTarget;
								uint32_t srcSlot = srcTarget.slot;
								if (!srcTarget.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, srcTarget, action.iniNamespace, &srcSlot)) {
									srcTarget.slot = srcSlot;
									srcTarget.slotExpression.clear();
									if (!mComputeSession)
										mComputeSession = std::make_unique<DX12CustomComputeSession>();
									DX12ComputeBufferSnapshot snap;
									const bool hasSnap = CaptureComputeSourceBufferSnapshot(srcTarget, snap);
									std::shared_ptr<const DX12TextureView> texView;
									const bool allowTexture = action.target.kind == Bunny::CommandListTargetKind::ShaderResource;
									if (!hasSnap && allowTexture)
										ReadGraphicsTexture(srcTarget, texView, action.sourceCopy, action.iniNamespace);
									for (uint32_t i = 0; i < count; ++i) {
										Bunny::CommandListTarget slotTarget = action.target;
										slotTarget.slot = first + i;
										slotTarget.rangeStartExpression.clear();
										slotTarget.rangeEndExpression.clear();
										if (hasSnap) {
											RememberCustomComputeResource(slotTarget, {}, action.preserveSrvOnNull, rawView || snap.rawView, snap, action.copyOptions);
										} else if (texView && texView->resource) {
											RememberCustomComputeTexture(slotTarget, texView, action.preserveSrvOnNull);
										} else if (!action.preserveSrvOnNull) {
											if (allowTexture)
												RememberCustomComputeTexture(slotTarget, {}, false);
											else
												RememberCustomComputeResource(slotTarget, L"null", false, rawView, {}, action.copyOptions);
										}
									}
								}
							} else {
								for (uint32_t i = 0; i < count; ++i) {
									Bunny::CommandListTarget slotTarget = action.target;
									slotTarget.slot = first + i;
									slotTarget.rangeStartExpression.clear();
									slotTarget.rangeEndExpression.clear();
									RememberCustomComputeResource(slotTarget, action.resource, action.preserveSrvOnNull, rawView, {}, action.copyOptions);
								}
							}
						}
					} else if (action.poolReference) {
						std::wstring slotName;
						if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
								mVm, generation, false, false, slotName)) {
							Bunny::CommandListTarget resolvedTarget = action.target;
							uint32_t resolvedSlot = resolvedTarget.slot;
							if (!resolvedTarget.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, resolvedTarget, action.iniNamespace, &resolvedSlot)) {
								resolvedTarget.slot = resolvedSlot;
								resolvedTarget.slotExpression.clear();
								RememberCustomComputeResource(resolvedTarget, slotName, action.preserveSrvOnNull, rawView, {}, action.copyOptions);
							}
						}
					} else if (action.sourceTarget && !action.sourceTarget->IsRange()) {
						Bunny::CommandListTarget resolvedTarget = action.target;
						uint32_t resolvedSlot = resolvedTarget.slot;
						if (!resolvedTarget.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, resolvedTarget, action.iniNamespace, &resolvedSlot)) {
							resolvedTarget.slot = resolvedSlot;
							resolvedTarget.slotExpression.clear();
							Bunny::CommandListTarget srcTarget = *action.sourceTarget;
							uint32_t srcSlot = srcTarget.slot;
							if (!srcTarget.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, srcTarget, action.iniNamespace, &srcSlot)) {
								srcTarget.slot = srcSlot;
								srcTarget.slotExpression.clear();
								if (!mComputeSession)
									mComputeSession = std::make_unique<DX12CustomComputeSession>();
								DX12ComputeBufferSnapshot snap;
								if (CaptureComputeSourceBufferSnapshot(srcTarget, snap)) {
									RememberCustomComputeResource(resolvedTarget, {}, action.preserveSrvOnNull, rawView || snap.rawView, std::move(snap), action.copyOptions);
								} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::ShaderResource) {
									std::shared_ptr<const DX12TextureView> texView;
									ReadGraphicsTexture(srcTarget, texView, action.sourceCopy, action.iniNamespace);
									RememberCustomComputeTexture(resolvedTarget, std::move(texView), action.preserveSrvOnNull);
								} else if (!action.preserveSrvOnNull) {
									RememberCustomComputeResource(resolvedTarget, L"null", false, rawView, {}, action.copyOptions);
								}
							}
						}
					} else if (action.target.IsDynamicSlot()) {
						uint32_t dynSlot = 0;
						if (DX12ResolveDynamicSlot(mVm, action.target, action.iniNamespace, &dynSlot)) {
							Bunny::CommandListTarget slotTarget = action.target;
							slotTarget.slot = dynSlot;
							slotTarget.slotExpression.clear();
							RememberCustomComputeResource(slotTarget, action.resource, action.preserveSrvOnNull, rawView, {}, action.copyOptions);
						}
					} else {
						RememberCustomComputeResource(action.target, action.resource, action.preserveSrvOnNull, rawView, {}, action.copyOptions);
					}
				} else if (action.kind == Bunny::CommandListActionKind::HandlingSkip) {
					if (!postPass) {
						observedDynamicCommandState = true;
						SetSkip();
						MarkChanged();
					}
				} else if (action.kind == Bunny::CommandListActionKind::CheckTextureOverride) {
					if (mExecuteCommands) {
						observedDynamicCommandState = true;
						const bool explicitBoth = action.phase != Bunny::CommandListActionPhase::Default;
						if (!RunCheckTextureOverrideAction(action, depth + 1, postPass ? true : includePost, explicitBoth))
							return false;
					}
				} else if (action.kind == Bunny::CommandListActionKind::Run) {
					if (mExecuteCommands && !action.commandList.empty()) {
						observedDynamicCommandState = true;
						const bool explicitChild = action.phase != Bunny::CommandListActionPhase::Default;
						const bool childIncludePost = explicitChild ? true : (postPass ? true : includePost);
						Bunny::CommandListLinks childLinks;
						childLinks.main.push_back(action.commandList);
						if (!RunCommandListLinks(childLinks, depth + 1, childIncludePost, mCurrentThisMatch,
							explicitChild ? false : postPass))
							return false;
					}
				} else if (action.kind == Bunny::CommandListActionKind::ResourceAssignment) {
					ApplyResourceAssignment(action);
				} else if (action.kind == Bunny::CommandListActionKind::ClearUav) {
					ApplyUavClear(action, generation);
				} else if (action.kind == Bunny::CommandListActionKind::StoreBufferFloat) {
					observedDynamicCommandState = true;
					if (mExecuteCommands && mDevice && mCommandList) {
						Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
						DX12ThisTargetInfo thisInfo{};
						std::wstring alias;
						const bool hasThis = action.target.kind == Bunny::CommandListTargetKind::This &&
							ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
						DX12StoreBufferFloat(mDevice, mCommandList, mComputeSession.get(), generation, mVm, action,
							hasThis ? &thisInfo : nullptr, &mComputeResources, &mCurrentIaState, &mStreamOutputOverride);
					}
				} else if (action.kind == Bunny::CommandListActionKind::Dispatch || action.kind == Bunny::CommandListActionKind::DispatchIndirect) {
					if (DispatchCustomShaderAction(*specPtr, action, mVm, generation)) {
						dispatched = true;
						mChanged = true;
						observedDynamicCommandState = true;
					} else {
						complete = false;
						DX12_LOG("DX12CustomCompute", "status=dispatch_unavailable,section=%S", list.section.c_str());
					}
				}
			}
			return true;
		};
		if (!runPass(false))
			aborted = true;
		else if (hasPostActions) {
			mVm.UnwindBranches(vmScope.bodyBranchDepth);
			if (!runPass(true))
				aborted = true;
		}
		mComputeResources = savedComputeResources;
		mVm.computeDispatchSucceeded = !aborted && dispatched && complete;
		if (outCompleted)
			*outCompleted = !aborted;
		LeaveCommandList();
		return true;
	}

	// True when `section` names a custom shader element that owns both stage
	// files, i.e. a self-contained custom draw unit that must run through
	// the phase-2.4 element pipeline instead of the plain command list
	// machinery. Stage-less CustomShader-prefixed lists stay plain command
	// lists. Reads the published generation snapshot (lock free).
	static bool IsRegisteredCustomShaderElement(const std::wstring &section)
	{
		if (section.empty())
			return false;
		const std::shared_ptr<const DX12CustomShaderElementMap> snapshot =
			gCustomShaderElementSnapshot.load(std::memory_order_acquire);
		if (!snapshot)
			return false;
		auto found = snapshot->find(section);
		if (found == snapshot->end())
			return false;
		const Bunny::DX12CustomShaderElementSpec &spec = found->second;
		return !spec.callerGraphics && !spec.inlineGraphics && spec.hasStage[0] && spec.hasStage[4];
	}

	const std::vector<DX12ResolvedGraphicsSrvBinding> *GetResolvedGraphicsSrvBindings()
	{
		if (!mResolvedGraphicsSrvBindingsResolved) {
			mResolvedGraphicsSrvBindingsResolved = true;
			DX12SimulateContext *runtimeState =
				mCommandList ?
					DX12CommandListRuntime::GetStatePtrFast(mCommandList) :
					nullptr;
			const auto snapshot = GetTextureOverrideRuntimeSnapshot();
			const bool needHashes = snapshot && !snapshot->textureOverridesByHash.empty();
			// Logical replacements belong to this executor. Share only physical,
			// fully hashed bindings while the heap contents and root bindings agree.
			auto *cache = runtimeState && needHashes && mShaderResourceOverrideBindingsByTarget.empty() ?
				&runtimeState->resolvedGraphicsSrvs : nullptr;
			const auto before = cache ? GetGraphicsSrvCacheKey(*runtimeState, snapshot->hasBufferDimensionRules) : DX12GraphicsSrvCacheKey{};
			if (cache && cache->valid && cache->key == before) {
				mResolvedGraphicsSrvBindings = cache->bindings;
			} else if (const auto *bindings = GetGraphicsSrvBindings()) {
				ResolveGraphicsSrvBindings(needHashes, mCommandList, mDevice, *bindings, &mResolvedGraphicsSrvBindings);
				if (cache && GetGraphicsSrvCacheKey(*runtimeState, snapshot->hasBufferDimensionRules) == before) {
					cache->key = before;
					cache->bindings = mResolvedGraphicsSrvBindings;
					cache->valid = true;
				}
			}
		}
		return &mResolvedGraphicsSrvBindings;
	}

	const std::vector<DX12ResolvedGraphicsSrvBinding> *
	GetResolvedGraphicsSrvBindingsForTarget(const Bunny::CommandListTarget &target)
	{
		if (target.kind != Bunny::CommandListTargetKind::ShaderResource ||
		    !Bunny::IsGraphicsShaderStage(target.stage)) {
			return nullptr;
		}
		if (!mGraphicsSrvBindingsByTargetResolved) {
			mGraphicsSrvBindingsByTargetResolved = true;
			const std::vector<DX12ResolvedGraphicsSrvBinding> *resolvedBindings =
				GetResolvedGraphicsSrvBindings();
			if (resolvedBindings) {
				static constexpr Bunny::CommandListShaderStage kStages[] = {
					Bunny::CommandListShaderStage::Vertex,
					Bunny::CommandListShaderStage::Hull,
					Bunny::CommandListShaderStage::Domain,
					Bunny::CommandListShaderStage::Geometry,
					Bunny::CommandListShaderStage::Pixel,
				};
				for (const DX12ResolvedGraphicsSrvBinding &resolved : *resolvedBindings) {
					if (resolved.binding.registerSpace != 0)
						continue;
					for (const Bunny::CommandListShaderStage stage : kStages) {
						const auto vis = DX12ShaderStageAccess(stage).first;
						if (resolved.binding.shaderVisibility == vis ||
						    resolved.binding.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL) {
							mGraphicsSrvBindingsByTarget[DX12TextureOverrideTargetCacheKey{
								static_cast<uint32_t>(Bunny::CommandListTargetKind::ShaderResource),
								static_cast<uint32_t>(stage),
								resolved.binding.shaderRegister
							}].push_back(resolved);
						}
					}
				}
			}
		}
		const DX12TextureOverrideTargetCacheKey cacheKey = {
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot
		};
		auto found = mGraphicsSrvBindingsByTarget.find(cacheKey);
		return found == mGraphicsSrvBindingsByTarget.end() ?
			nullptr : &found->second;
	}

	void BuildDescriptorTextureOverrideCache()
	{
		mGraphicsSrvTextureOverrideCacheResolved = true;
		mGraphicsSrvTextureOverrideCache.clear();
		if (!mCommandList)
			return;

		const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &snapshot =
			GetTextureOverrideRuntimeSnapshot();
		if (!snapshot)
			return;
		if (!HasPotentialResolvedDescriptorPrefilterCandidates(
				*snapshot,
				mVm.call.VertexCount,
				mVm.call.IndexCount)) {
			return;
		}

		static thread_local std::vector<uint32_t> tlsAllowedSectionIds;
		CollectResolvedDescriptorPrefilterSectionIds(
			*snapshot,
			mVm.call.VertexCount,
			mVm.call.IndexCount,
			&tlsAllowedSectionIds);
		if (tlsAllowedSectionIds.empty())
			return;

		auto appendCurrentBindings = [this, &snapshot](
			D3D12_DESCRIPTOR_RANGE_TYPE rangeType,
			Bunny::CommandListTargetKind kind,
			bool compute) {
			if (kind == Bunny::CommandListTargetKind::ShaderResource && !compute) {
				const std::vector<DX12ResolvedGraphicsSrvBinding> *resolvedBindings =
					GetResolvedGraphicsSrvBindings();
				if (resolvedBindings && !resolvedBindings->empty()) {
					AppendResolvedBindingsToDescriptorTextureOverrideCache(
						snapshot.get(),
						*resolvedBindings,
						kind,
						false,
						tlsAllowedSectionIds,
						&mGraphicsSrvTextureOverrideCache);
				}
				return;
			}

			std::vector<DX12CurrentShaderResourceBinding> bindings;
			if (!DX12BindingTracker::GetCurrentShaderResourceBindings(
					mCommandList,
					compute,
					rangeType,
					&bindings) || bindings.empty()) {
				return;
			}

			std::vector<DX12ResolvedGraphicsSrvBinding> resolvedBindings;
			ResolveGraphicsSrvBindings(
				!snapshot->textureOverridesByHash.empty(), mCommandList,
				mDevice,
				bindings,
				&resolvedBindings);
			if (resolvedBindings.empty())
				return;
			AppendResolvedBindingsToDescriptorTextureOverrideCache(
				snapshot.get(),
				resolvedBindings,
				kind,
				compute,
				tlsAllowedSectionIds,
				&mGraphicsSrvTextureOverrideCache);
		};

		appendCurrentBindings(
			D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
			Bunny::CommandListTargetKind::ShaderResource,
			false);
		appendCurrentBindings(
			D3D12_DESCRIPTOR_RANGE_TYPE_CBV,
			Bunny::CommandListTargetKind::ConstantBuffer,
			false);
		appendCurrentBindings(
			D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
			Bunny::CommandListTargetKind::UnorderedAccessView,
			false);
		appendCurrentBindings(
			D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
			Bunny::CommandListTargetKind::ShaderResource,
			true);
		appendCurrentBindings(
			D3D12_DESCRIPTOR_RANGE_TYPE_CBV,
			Bunny::CommandListTargetKind::ConstantBuffer,
			true);
		appendCurrentBindings(
			D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
			Bunny::CommandListTargetKind::UnorderedAccessView,
			true);

		for (const auto &overrideEntry : mShaderResourceOverrideBindingsByTarget) {
			Bunny::CommandListTarget target;
			target.kind = static_cast<Bunny::CommandListTargetKind>(overrideEntry.first.kind);
			target.stage = static_cast<Bunny::CommandListShaderStage>(overrideEntry.first.stage);
			target.slot = overrideEntry.first.slot;
			std::vector<DX12TextureOverrideMatch> resolvedMatches;
			if (!overrideEntry.second.bindings.empty()) {
				FindDescriptorTextureOverridesFromResolvedBindings(
					snapshot.get(),
					target,
					overrideEntry.second.bindings,
					mVm.call.VertexCount,
					mVm.call.IndexCount,
					mVm.call.InstanceCount,
					mVm.call.FirstVertex,
					mVm.call.FirstIndex,
					mVm.call.FirstInstance,
					&resolvedMatches);
			}
			if (resolvedMatches.empty()) {
				mGraphicsSrvTextureOverrideCache.erase(overrideEntry.first);
				continue;
			}
			mGraphicsSrvTextureOverrideCache[overrideEntry.first] =
				std::move(resolvedMatches);
		}
	}

	void InvalidateTargetCaches()
	{
		mDescriptorTextureOverrideCachePrebuilt = false;
		mGraphicsSrvTextureOverrideCacheResolved = false;
		mGraphicsSrvTextureOverrideCache.clear();
		mTargetTextureOverrideCache.clear();
	}

	void InvalidateGraphicsSrvBindingCaches()
	{
		mGraphicsSrvBindingsResolved = false;
		mResolvedGraphicsSrvBindingsResolved = false;
		mGraphicsSrvBindingsByTargetResolved = false;
		mGraphicsSrvBindings.clear();
		mResolvedGraphicsSrvBindings.clear();
		mGraphicsSrvBindingsByTarget.clear();
	}

	// Phase 3 capture mode: "ResourceX = ref ps-tN"/"ref vs-tN" executed at
	// draw time snapshots the texture currently bound at that slot into the
	// placeholder resource X (live reference, see DX12DrawTextureCaptureUtils).
	bool OrderedPatchMatches(const DX12ModIaReplacement::DrawSrvTablePatch &patch,
		const Bunny::CommandListTarget &target) const
	{
		const auto stage = DX12ShaderStageAccess(target.stage).first;
		return !patch.compute && (patch.layoutOnlyStage == D3D12_SHADER_VISIBILITY_ALL || patch.layoutOnlyStage == stage) &&
			DescriptorBindingMatchesTarget(patch.binding, target) &&
			!DX12GraphicsSrvStageDenied(mCommandList, target.stage);
	}

	bool OrderedPatchReadable(const DX12ModIaReplacement::DrawSrvTablePatch &patch,
		const Bunny::CommandListTarget &target) const
	{
		// An ordinary ALL table has one physical patch but distinct logical
		// assignments per stage. Direct patches carry their own stage.
		return patch.textureView && (patch.binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL ||
			patch.layoutOnlyStage != D3D12_SHADER_VISIBILITY_ALL) && OrderedPatchMatches(patch, target);
	}

	const D3D12_VERTEX_BUFFER_VIEW *VertexViewForRegion(unsigned slot, ID3D12Resource *&allocation,
		D3D12_RESOURCE_STATES *allocationState = nullptr) const;
	const D3D12_INDEX_BUFFER_VIEW *IndexViewForRegion(ID3D12Resource *&allocation,
		D3D12_RESOURCE_STATES *allocationState = nullptr) const;
	float ReadIaProperty(std::optional<unsigned> vertexSlot, migoto::ResourceProperty property, const DrawCallParameters &call) const;
	static float ReadGameScissor(ID3D12GraphicsCommandList *list, unsigned slot, ParamOverrideType edge);
	static float ReadGameIaProperty(ID3D12GraphicsCommandList *list, std::optional<unsigned> vertexSlot,
		migoto::ResourceProperty property, const DrawCallParameters &call);

	float ReadBoundSrvProperty(MigotoCommandVmUtils::SrvStage stage, UINT slot, migoto::ResourceProperty property) const
	{
		if (stage == MigotoCommandVmUtils::SrvStage::Compute) {
			const auto found = mComputeResources.find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot});
			if (found != mComputeResources.end())
				return DX12AssignedComputeSrvProperty(mDevice, mCommandList, mComputeSession.get(), found->second, property);
			return DX12BoundSrvProperty(mCommandList, stage, slot, property);
		}
		const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
		if (mOrderedGraphicsSrvPatches) {
			for (const auto &patch : *mOrderedGraphicsSrvPatches) {
				if (OrderedPatchReadable(patch, target))
					return DX12ViewProperty(patch.textureView->resource.Get(), patch.textureView->desc.Format, property);
			}
		}
		const DX12TextureOverrideTargetCacheKey key{static_cast<uint32_t>(target.kind), static_cast<uint32_t>(target.stage), slot};
		const auto assigned = mShaderResourceOverrideBindingsByTarget.find(key);
		if (assigned != mShaderResourceOverrideBindingsByTarget.end()) {
			if (assigned->second.texture)
				return DX12ViewProperty(assigned->second.texture->resource.Get(), assigned->second.texture->desc.Format, property);
			if (assigned->second.bindings.empty())
				return (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
					0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
			const auto &descriptor = assigned->second.bindings.front().binding.descriptor;
			if (property == migoto::ResourceProperty::Identity)
				return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(descriptor.resource));
			if (property == migoto::ResourceProperty::BindFlags)
				return descriptor.resource ? static_cast<float>(DX12InferD3D11BindFlags(descriptor.resource,
					static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE))) : 0.0f;
			if (property == migoto::ResourceProperty::SourceStride)
				return ResourcePropertyResult::UNKNOWN;
			if (property == migoto::ResourceProperty::ByteSize)
				return ResourcePropertyResult::BufferSize(descriptor.resourceDesc.Width);
			if (property == migoto::ResourceProperty::Stride)
				return descriptor.structureByteStride ? static_cast<float>(descriptor.structureByteStride) : ResourcePropertyResult::UNKNOWN;
			if (property != migoto::ResourceProperty::Format)
				return ResourcePropertyResult::NOT_A_TEXTURE;
			const auto format = descriptor.viewFormat;
			return format ? static_cast<float>(format) : ResourcePropertyResult::UNKNOWN;
		}
		if (mScratch && mCommandList && (mRecordIndependentCacheDeps || !mVm.branches.empty() || !mVm.localScopes.empty())) {
			const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
			const UINT64 querySerial = runtime ? runtime->graphicsDescriptorQuerySerial : 0;
			if (querySerial != 0) {
				const UINT64 heapVersion = DX12GetDescriptorHeapVersion(runtime->cbvSrvUavHeap);
				const uint32_t stageKey = static_cast<uint32_t>(stage);
				const uint32_t propKey = static_cast<uint32_t>(property);
				auto &cache = mScratch->gameBoundSrvProperties;
				for (const auto &entry : cache) {
					if (entry.stage == stageKey && entry.slot == slot &&
						entry.property == propKey && entry.querySerial == querySerial &&
						entry.heapVersion == heapVersion) {
						if (mRecordIndependentCacheDeps)
							RecordIndependentSrvProp(stage, slot, property, entry.value);
						return entry.value;
					}
				}
				const float val = DX12BoundSrvProperty(mCommandList, stage, slot, property);
				cache.push_back({stageKey, slot, propKey, querySerial, heapVersion, val});
				if (mRecordIndependentCacheDeps)
					RecordIndependentSrvProp(stage, slot, property, val);
				return val;
			}
		}
		const float val = DX12BoundSrvProperty(mCommandList, stage, slot, property);
		if (mRecordIndependentCacheDeps)
			RecordIndependentSrvProp(stage, slot, property, val);
		return val;
	}

	static std::wstring FormatCommandListTargetName(const Bunny::CommandListTarget &target)
	{
		switch (target.kind) {
		case Bunny::CommandListTargetKind::IndexBuffer:
			return L"ib";
		case Bunny::CommandListTargetKind::VertexBuffer:
			return L"vb" + std::to_wstring(target.slot);
		case Bunny::CommandListTargetKind::RenderTarget:
			return L"o" + std::to_wstring(target.slot);
		case Bunny::CommandListTargetKind::DepthStencil:
			return L"od";
		case Bunny::CommandListTargetKind::StreamOutput:
			return L"so" + std::to_wstring(target.slot);
		case Bunny::CommandListTargetKind::ShaderResource:
		case Bunny::CommandListTargetKind::ConstantBuffer:
		case Bunny::CommandListTargetKind::UnorderedAccessView: {
			const wchar_t *stagePrefix = nullptr;
			switch (target.stage) {
			case Bunny::CommandListShaderStage::Vertex: stagePrefix = L"vs-"; break;
			case Bunny::CommandListShaderStage::Hull: stagePrefix = L"hs-"; break;
			case Bunny::CommandListShaderStage::Domain: stagePrefix = L"ds-"; break;
			case Bunny::CommandListShaderStage::Geometry: stagePrefix = L"gs-"; break;
			case Bunny::CommandListShaderStage::Pixel: stagePrefix = L"ps-"; break;
			case Bunny::CommandListShaderStage::Compute: stagePrefix = L"cs-"; break;
			default: return {};
			}
			const wchar_t *slotPrefix = target.kind == Bunny::CommandListTargetKind::ConstantBuffer ? L"cb" :
				(target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ? L"u" : L"t");
			return std::wstring(stagePrefix) + slotPrefix + std::to_wstring(target.slot);
		}
		case Bunny::CommandListTargetKind::BackBuffer:
			if (target.slot == static_cast<uint32_t>(DX12BackBufferSelect::Real))
				return L"r_bb";
			if (target.slot == static_cast<uint32_t>(DX12BackBufferSelect::Fake))
				return L"f_bb";
			return L"bb";
		case Bunny::CommandListTargetKind::CursorMask:
			return L"cursor_mask";
		case Bunny::CommandListTargetKind::CursorColor:
			return L"cursor_color";
		case Bunny::CommandListTargetKind::IniParams:
			return L"iniparams";
		default:
			return {};
		}
	}

	bool ResolveCurrentThisInfo(Microsoft::WRL::ComPtr<ID3D12Resource> &retained,
		DX12ThisTargetInfo &outInfo, std::wstring &outTargetAlias) const
	{
		outInfo = {};
		outTargetAlias.clear();
		if (!mCurrentThisMatch) {
			ID3D12Resource *indirectArg = DX12IndirectArgumentBufferScope::CurrentResource();
			if (!indirectArg)
				return false;
			retained = indirectArg;
			outInfo.resource = indirectArg;
			outInfo.fallbackState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
			outInfo.hasFallbackState = true;
			outInfo.bufferOffset = 0;
			outInfo.hasBufferOffset = true;
			D3D12_RESOURCE_DESC desc{};
			UINT64 gpuVa = 0;
			UINT heapType = static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT);
			bool hasHeap = false;
			if (!DX12LookupTrackedResourceFast(indirectArg, &desc, &gpuVa, &heapType, &hasHeap, nullptr)) {
				desc = indirectArg->GetDesc();
				if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
					gpuVa = indirectArg->GetGPUVirtualAddress();
			}
			outInfo.bufferBytes = desc.Width;
			if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				DX12BufferResourceSummary bufSummary{};
				if (gpuVa && DX12ResolveBufferResourceByGpuVa(gpuVa, desc.Width ? desc.Width : 1u, &bufSummary))
					outInfo.huntHash = DX12HashBufferResourceView(&bufSummary, gpuVa, desc.Width);
				if (!outInfo.huntHash)
					outInfo.huntHash = DX12TextureHashUtils::Dx11StyleBufferDescHash(desc, heapType, 0);
			}
			return true;
		}
		if (mCurrentThisMatch->thisTarget)
			outTargetAlias = FormatCommandListTargetName(*mCurrentThisMatch->thisTarget);
		if (mCurrentThisMatch->thisResource) {
			retained = mCurrentThisMatch->thisResource;
			outInfo.resource = retained.Get();
			outInfo.viewFormat = mCurrentThisMatch->thisFormat;
			outInfo.extraBindFlags = mCurrentThisMatch->thisExtraBindFlags;
			outInfo.huntHash = mCurrentThisMatch->matchedHash;
			if (mCurrentThisMatch->thisTarget &&
			    mCurrentThisMatch->thisTarget->kind == Bunny::CommandListTargetKind::BackBuffer) {
				D3D12_RESOURCE_STATES bbState = D3D12_RESOURCE_STATE_PRESENT;
				if (const auto *st = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr) {
					if (const auto meta = st->callerOutputs.Metadata()) {
						for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
							if ((*meta)[i].tracked && (*meta)[i].retainedResource.get() == retained.Get()) {
								bbState = D3D12_RESOURCE_STATE_RENDER_TARGET;
								break;
							}
						}
					}
				}
				outInfo.fallbackState = bbState;
				outInfo.hasFallbackState = true;
			} else if (mCurrentThisMatch->thisExtraBindFlags & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)) {
				outInfo.fallbackState = D3D12_RESOURCE_STATE_RENDER_TARGET;
				outInfo.hasFallbackState = true;
			} else if (mCurrentThisMatch->thisExtraBindFlags & static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL)) {
				outInfo.fallbackState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
				outInfo.hasFallbackState = true;
			} else if (mCurrentThisMatch->thisExtraBindFlags & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) {
				outInfo.fallbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				outInfo.hasFallbackState = true;
			}
			return true;
		}
		if (mCurrentThisMatch->hasThisSrvTarget) {
			const auto &b = mCurrentThisMatch->thisSrvBinding;
			const bool nonPixel = mCurrentThisMatch->compute ||
				(mCurrentThisMatch->thisTarget && mCurrentThisMatch->thisTarget->stage != Bunny::CommandListShaderStage::Pixel &&
				 mCurrentThisMatch->thisTarget->stage != Bunny::CommandListShaderStage::Unknown);
			if (b.rootDescriptor && b.gpuVirtualAddress) {
				DX12BufferResourceSummary alloc{};
				retained = DX12AcquireObservedBuffer(mDevice, mCommandList, b.gpuVirtualAddress, alloc);
				if (retained) {
					outInfo.resource = retained.Get();
					outInfo.bufferOffset = alloc.resourceOffset;
					outInfo.hasBufferOffset = true;
					outInfo.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
					outInfo.huntHash = mCurrentThisMatch->matchedHash;
					outInfo.fallbackState = nonPixel ?
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
					outInfo.hasFallbackState = true;
					return true;
				}
			} else if (b.hasDescriptor && b.descriptor.resource) {
				retained.Attach(DX12AcquireTrackedViewResource(b.descriptor.resource, b.descriptor.viewResourceGeneration));
				if (retained) {
					outInfo.resource = retained.Get();
					outInfo.viewFormat = static_cast<DXGI_FORMAT>(b.descriptor.viewFormat);
					outInfo.structureStride = b.descriptor.structureByteStride;
					outInfo.bufferOffset = b.descriptor.bufferViewOffset;
					outInfo.bufferBytes = b.descriptor.bufferViewBytes ? b.descriptor.bufferViewBytes : b.descriptor.viewSize;
					outInfo.hasBufferOffset = b.descriptor.hasResourceDesc &&
						b.descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
					outInfo.descriptorSummary = &b.descriptor;
					outInfo.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
					outInfo.huntHash = mCurrentThisMatch->matchedHash ? mCurrentThisMatch->matchedHash : b.descriptor.huntHash;
					outInfo.fallbackState = nonPixel ?
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
					outInfo.hasFallbackState = true;
					return true;
				}
			}
		}
		if (mCurrentThisMatch->thisTarget && mCommandList) {
			const auto &t = *mCurrentThisMatch->thisTarget;
			const auto *state = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
			if (t.kind == Bunny::CommandListTargetKind::RenderTarget || t.kind == Bunny::CommandListTargetKind::DepthStencil) {
				const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
				const bool isDepth = t.kind == Bunny::CommandListTargetKind::DepthStencil;
				const size_t idx = isDepth ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(t.slot);
				if (meta && idx < meta->size() && (*meta)[idx].tracked && (*meta)[idx].retainedResource) {
					retained = (*meta)[idx].retainedResource.get();
					outInfo.resource = retained.Get();
					outInfo.viewFormat = static_cast<DXGI_FORMAT>((*meta)[idx].descriptor.viewFormat);
					outInfo.extraBindFlags = static_cast<uint32_t>(isDepth ?
						CustomResourceBindFlags::DEPTH_STENCIL : CustomResourceBindFlags::RENDER_TARGET);
					outInfo.huntHash = mCurrentThisMatch->matchedHash;
					outInfo.fallbackState = isDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
					outInfo.hasFallbackState = true;
					return true;
				}
			} else if (t.kind == Bunny::CommandListTargetKind::IndexBuffer ||
				t.kind == Bunny::CommandListTargetKind::VertexBuffer ||
				t.kind == Bunny::CommandListTargetKind::StreamOutput) {
				UINT64 va = 0;
				UINT64 bytes = 0;
				D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_GENERIC_READ;
				if (t.kind == Bunny::CommandListTargetKind::IndexBuffer && mCurrentIaState.hasIndexBuffer) {
					va = mCurrentIaState.indexView.BufferLocation;
					bytes = mCurrentIaState.indexView.SizeInBytes;
					st = D3D12_RESOURCE_STATE_INDEX_BUFFER;
				} else if (t.kind == Bunny::CommandListTargetKind::VertexBuffer) {
					if (const auto *vb = FindIaVertexSlot(mCurrentIaState, t.slot)) {
						va = vb->vertexView.BufferLocation;
						bytes = vb->vertexView.SizeInBytes;
						st = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
					}
				} else if (t.kind == Bunny::CommandListTargetKind::StreamOutput && state && t.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
					va = state->streamOutputViews[t.slot].BufferLocation;
					bytes = state->streamOutputViews[t.slot].SizeInBytes;
					st = D3D12_RESOURCE_STATE_STREAM_OUT;
				}
				DX12BufferResourceSummary alloc{};
				if (va && (retained = DX12AcquireObservedBuffer(mDevice, mCommandList, va, alloc))) {
					outInfo.resource = retained.Get();
					outInfo.bufferOffset = alloc.resourceOffset;
					outInfo.bufferBytes = bytes;
					outInfo.hasBufferOffset = true;
					outInfo.huntHash = mCurrentThisMatch->matchedHash;
					outInfo.fallbackState = st;
					outInfo.hasFallbackState = true;
					return true;
				}
			}
		}
		return !outTargetAlias.empty();
	}

	static bool ParseUnsignedSuffixView(std::wstring_view text, size_t start, uint32_t *value) noexcept
	{
		if (!value || start >= text.size())
			return false;
		uint64_t parsed = 0;
		for (size_t i = start; i < text.size(); ++i) {
			const unsigned d = static_cast<unsigned>(text[i] - L'0');
			if (d > 9u)
				return false;
			parsed = parsed * 10u + d;
			if (parsed > UINT32_MAX)
				return false;
		}
		*value = static_cast<uint32_t>(parsed);
		return true;
	}

	float ReadOutputProperty(std::wstring_view targetName, migoto::ResourceProperty property) const
	{
		wchar_t stackLower[64];
		std::wstring heapLower;
		std::wstring_view key;
		if (targetName.size() < 64) {
			for (size_t i = 0; i < targetName.size(); ++i)
				stackLower[i] = MigotoCommandVmUtils::LowerAsciiFast(targetName[i]);
			key = std::wstring_view(stackLower, targetName.size());
		} else {
			heapLower = MigotoCommandVmUtils::ToLowerFast(targetName);
			key = heapLower;
		}
		if (key == L"this") {
			if (mRecordIndependentCacheDeps)
				BlockIndependentCache();
			Microsoft::WRL::ComPtr<ID3D12Resource> retained;
			DX12ThisTargetInfo thisInfo{};
			std::wstring targetAlias;
			const bool hasThis = ResolveCurrentThisInfo(retained, thisInfo, targetAlias);
			if (hasThis && !targetAlias.empty()) {
				if (targetAlias == L"ib")
					return ReadIaProperty(std::nullopt, property, mVm.call);
				if (targetAlias.size() > 2 && targetAlias.starts_with(L"vb")) {
					uint32_t slot = 0;
					if (ParseUnsignedSuffixView(targetAlias, 2, &slot))
						return ReadIaProperty(slot, property, mVm.call);
				}
				if (targetAlias.size() > 4 && targetAlias[2] == L'-') {
					const bool cbv = targetAlias.compare(3, 2, L"cb") == 0;
					const bool uav = targetAlias[3] == L'u';
					const auto stage = Bunny::ShaderStageFromInitial(targetAlias[0]);
					uint32_t slot = 0;
					if (stage != MigotoCommandVmUtils::SrvStage::Unknown &&
						ParseUnsignedSuffixView(targetAlias, cbv ? 5 : 4, &slot)) {
						if (!cbv && !uav)
							return ReadBoundSrvProperty(stage, slot, property);
						return DX12BoundCbvOrUavProperty(mDevice, mCommandList, stage, slot, property,
							cbv ? migoto::BoundView::Cbv : migoto::BoundView::Uav, mComputeResources, mComputeSession.get());
					}
				}
				return ReadOutputProperty(targetAlias, property);
			}
			return DX12EvaluateOutputProperty(mCommandList, key, property, hasThis ? &thisInfo : nullptr);
		}
		const DX12ModIaReplacement::OutputOverrideState *activeOut = mOutputOverride.Any() ? &mOutputOverride :
			(mReplacement && mReplacement->outputOverride ? mReplacement->outputOverride.get() : nullptr);
		if (activeOut) {
			const auto &out = *activeOut;
			if (key == L"od" && out.hasDepth) {
				ID3D12Resource *res = out.dsvResource.Get();
				if (property == migoto::ResourceProperty::BindFlags)
					return res ? static_cast<float>(DX12InferD3D11BindFlags(res, static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL))) : 0.0f;
				return DX12ViewProperty(res, DXGI_FORMAT_UNKNOWN, property);
			}
			uint32_t slot = 0;
			if (key.size() >= 2 && key[0] == L'o' && ParseUnsignedSuffixView(key, 1, &slot) &&
				slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT && (out.rtMask & (1u << slot))) {
				ID3D12Resource *res = out.rtResources[slot].Get();
				if (property == migoto::ResourceProperty::BindFlags)
					return res ? static_cast<float>(DX12InferD3D11BindFlags(res, static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET))) : 0.0f;
				return DX12ViewProperty(res, DXGI_FORMAT_UNKNOWN, property);
			}
		}
		const DX12ModIaReplacement::StreamOutputOverrideState *activeSo = mStreamOutputOverride.Any() ? &mStreamOutputOverride :
			(mReplacement && mReplacement->streamOutputOverride ? mReplacement->streamOutputOverride.get() : nullptr);
		if (activeSo && key.size() >= 3 && key.starts_with(L"so")) {
			const auto &so = *activeSo;
			uint32_t slot = 0;
			if (ParseUnsignedSuffixView(key, 2, &slot) &&
				slot < D3D12_SO_BUFFER_SLOT_COUNT && (so.slotMask & (1u << slot))) {
				ID3D12Resource *res = so.resources[slot].Get();
				if (property == migoto::ResourceProperty::BindFlags)
					return res ? static_cast<float>(DX12InferD3D11BindFlags(res, static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT))) : 0.0f;
				return DX12ViewProperty(res, DXGI_FORMAT_UNKNOWN, property);
			}
		}
		if (mRecordIndependentCacheDeps) {
			if (key == L"o0" && property != migoto::ResourceProperty::Identity)
				mIndependentCacheDeps.readOutputMetadata = true;
			else if (property == migoto::ResourceProperty::Identity && mAllowNullIdentityInCurrentExpr &&
				(key == L"od" || (key.size() == 2 && key[0] == L'o' && key[1] >= L'0' && key[1] <= L'7')))
				mIndependentCacheDeps.readOutputMetadata = true;
			else
				BlockIndependentCache();
		}
		return DX12EvaluateOutputProperty(mCommandList, targetName, property);
	}

	float ReadTargetIdentity(std::wstring_view targetName, std::wstring_view iniNamespace) const
	{
		wchar_t stackLower[64];
		std::wstring heapLower;
		std::wstring_view key;
		if (targetName.size() < 64) {
			for (size_t i = 0; i < targetName.size(); ++i)
				stackLower[i] = MigotoCommandVmUtils::LowerAsciiFast(targetName[i]);
			key = std::wstring_view(stackLower, targetName.size());
		} else {
			heapLower = MigotoCommandVmUtils::ToLowerFast(targetName);
			key = heapLower;
		}
		if (key == L"null")
			return 0.0f;
		if (key == L"this")
			return ReadOutputProperty(key, migoto::ResourceProperty::Identity);
		if (key == L"ib")
			return ReadIaProperty(std::nullopt, migoto::ResourceProperty::Identity, mVm.call);
		if (key.size() > 2 && key.starts_with(L"vb")) {
			uint32_t slot = 0;
			if (ParseUnsignedSuffixView(key, 2, &slot) && slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
				return ReadIaProperty(slot, migoto::ResourceProperty::Identity, mVm.call);
		}
		if (key.size() > 4 && key[2] == L'-' && key[3] == L't') {
			const auto stage = Bunny::ShaderStageFromInitial(key[0]);
			uint32_t slot = 0;
			if (stage != MigotoCommandVmUtils::SrvStage::Unknown && ParseUnsignedSuffixView(key, 4, &slot))
				return ReadBoundSrvProperty(stage, slot, migoto::ResourceProperty::Identity);
		}
		if (key == L"od" || (key.size() >= 2 && key[0] == L'o' && iswdigit(key[1])) ||
			(key.size() >= 3 && key.starts_with(L"so") && iswdigit(key[2])))
			return ReadOutputProperty(key, migoto::ResourceProperty::Identity);
		if (MigotoIniCommandListUtils::StartsWithI(key, L"resource")) {
			return ReadNamedResourceProperty(std::wstring(targetName), iniNamespace, migoto::ResourceProperty::Identity).value_or(0.0f);
		}
		return DX12EvaluateTargetIdentity(mDevice, mCommandList, mComputeSession.get(), &mComputeResources, targetName, iniNamespace);
	}

	float ReadRegionHash(std::wstring_view targetName, std::wstring_view iniNamespace,
		const migoto::BufferHashQuery &query, const DrawCallParameters *call) const
	{
		if (MigotoCommandVmUtils::EqualsAsciiI(targetName, L"this")) {
			Microsoft::WRL::ComPtr<ID3D12Resource> retained;
			DX12ThisTargetInfo thisInfo{};
			std::wstring targetAlias;
			const bool hasThis = ResolveCurrentThisInfo(retained, thisInfo, targetAlias);
			if (hasThis && !targetAlias.empty())
				return ReadRegionHash(targetAlias, iniNamespace, query, call);
			return DX12EvaluateBufferRegionOrSpatialHash(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
				L"this", iniNamespace, query, call ? call : &mVm.call, hasThis ? &thisInfo : nullptr);
		}
		return DX12EvaluateBufferRegionOrSpatialHash(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
			targetName, iniNamespace, query, call ? call : &mVm.call);
	}

	float ReadHammingDistance(std::wstring_view targetName, std::wstring_view iniNamespace,
		std::wstring_view argName) const
	{
		if (!mSavedCallerSrvSlots.empty())
			const_cast<DX12CommandListExecutor *>(this)->FlushAllSavedCallerSrvSlots();
		if (targetName.empty())
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		wchar_t stackLower[64];
		std::wstring heapLower;
		std::wstring_view key;
		if (targetName.size() < 64) {
			for (size_t i = 0; i < targetName.size(); ++i)
				stackLower[i] = MigotoCommandVmUtils::LowerAsciiFast(targetName[i]);
			key = std::wstring_view(stackLower, targetName.size());
		} else {
			heapLower = MigotoCommandVmUtils::ToLowerFast(targetName);
			key = heapLower;
		}
		if (key == L"null")
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		if (key == L"this") {
			if (mRecordIndependentCacheDeps)
				BlockIndependentCache();
			Microsoft::WRL::ComPtr<ID3D12Resource> retained;
			DX12ThisTargetInfo thisInfo{};
			std::wstring targetAlias;
			const bool hasThis = ResolveCurrentThisInfo(retained, thisInfo, targetAlias);
			if (hasThis && !targetAlias.empty())
				return ReadHammingDistance(targetAlias, iniNamespace, argName);
			return DX12EvaluateHammingDistance(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
				key, iniNamespace, argName, hasThis ? &thisInfo : nullptr);
		}
		// Check local graphics SRV overrides first so ps-t0 = ResourceX; ps-t0->HammingDistance(...) sees ResourceX.
		if (key.size() > 4 && key[2] == L'-' && key[3] == L't') {
			const auto stage = Bunny::ShaderStageFromInitial(key[0]);
			uint32_t slot = 0;
			if (Bunny::IsGraphicsShaderStage(stage) && ParseUnsignedSuffixView(key, 4, &slot)) {
				const Bunny::CommandListTarget target{ Bunny::CommandListTargetKind::ShaderResource, stage, slot };
				if (mOrderedGraphicsSrvPatches) {
					for (const auto &patch : *mOrderedGraphicsSrvPatches) {
						if (OrderedPatchReadable(patch, target)) {
							if (!patch.textureView || !patch.textureView->resource)
								return ResourcePropertyResult::RESOURCE_NOT_FOUND;
							return DX12EvaluateHammingDistanceForTexture(mDevice, patch.textureView->resource.Get(),
								patch.textureView->desc.Format, DX12ModTextureReadState, true, iniNamespace, argName);
						}
					}
				}
				const DX12TextureOverrideTargetCacheKey cacheKey{
					static_cast<uint32_t>(target.kind), static_cast<uint32_t>(target.stage), target.slot };
				if (const auto assigned = mShaderResourceOverrideBindingsByTarget.find(cacheKey);
					assigned != mShaderResourceOverrideBindingsByTarget.end()) {
					if (!assigned->second.texture || !assigned->second.texture->resource)
						return ResourcePropertyResult::RESOURCE_NOT_FOUND;
					return DX12EvaluateHammingDistanceForTexture(mDevice, assigned->second.texture->resource.Get(),
						assigned->second.texture->desc.Format, DX12ModTextureReadState, true, iniNamespace, argName);
				}
			}
		}
		// Check local render-target / depth-stencil overrides.
		const DX12ModIaReplacement::OutputOverrideState *activeOut = mOutputOverride.Any() ? &mOutputOverride :
			(mReplacement && mReplacement->outputOverride ? mReplacement->outputOverride.get() : nullptr);
		if (activeOut) {
			if (key == L"od" && activeOut->hasDepth) {
				if (!activeOut->dsvResource)
					return ResourcePropertyResult::RESOURCE_NOT_FOUND;
				return DX12EvaluateHammingDistanceForTexture(mDevice, activeOut->dsvResource.Get(),
					DXGI_FORMAT_UNKNOWN, activeOut->dsvRestoreState, true, iniNamespace, argName);
			}
			if (key.size() >= 2 && key[0] == L'o' && iswdigit(key[1])) {
				uint32_t slot = 0;
				if (ParseUnsignedSuffixView(key, 1, &slot) &&
					slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT &&
					(activeOut->rtMask & (1u << slot)) != 0) {
					auto *res = activeOut->rtResources[slot].Get();
					if (!res)
						return ResourcePropertyResult::RESOURCE_NOT_FOUND;
					return DX12EvaluateHammingDistanceForTexture(mDevice, res,
						DXGI_FORMAT_UNKNOWN, activeOut->rtRestoreStates[slot], true, iniNamespace, argName);
				}
			}
		}
		return DX12EvaluateHammingDistance(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
			targetName, iniNamespace, argName);
	}

	bool RunAutoCheckTextureSlots(bool compute)
	{
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		if (!snapshot)
			return true;
		const auto &slots = compute ? snapshot->autoCheckComputeSlots : snapshot->autoCheckGraphicsSlots;
		if (slots.empty())
			return true;
		for (const auto &target : slots) {
			if (mReplacement && mReplacement->skip)
				break;
			const DX12TextureOverrideTargetCacheKey key{
				static_cast<uint32_t>(target.kind),
				static_cast<uint32_t>(target.stage),
				target.slot
			};
			if (mCheckedTextureOverrideSlots.contains(key))
				continue;
			if (!RunCheckTextureOverrideTarget(target, 1, false, false))
				return false;
		}
		return true;
	}

	uint64_t ResolveCurrentPixelShaderHash() const
	{
		if (mVm.call.PixelShaderHash)
			return mVm.call.PixelShaderHash;
		if (mCommandList) {
			const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
			DX12PsoShaderInfo shaders{};
			if (runtime && DX12GetPipelineStateShaderInfo(runtime->pipelineState, &shaders) && shaders.hasPS)
				return shaders.ps;
		}
		return 0;
	}

	void SnapshotOriginalTextures()
	{
		if (!mReplacement || !mCommandList)
			return;
		observedDynamicCommandState = true;
		BlockIndependentCache();
		if (!mReplacement->textureMatchCache)
			mReplacement->textureMatchCache = std::make_shared<DX12TextureMatchCache>();
		auto &cache = *mReplacement->textureMatchCache;
		const uint64_t currentPsHash = ResolveCurrentPixelShaderHash();
		if (cache.snapshotActive && cache.psHash == currentPsHash && cache.reloadGeneration == mReloadGeneration)
			return;
		cache = DX12TextureMatchCache{};
		cache.psHash = currentPsHash;
		cache.reloadGeneration = mReloadGeneration;

		std::array<bool, 128> declared{};
		bool fromReflection = false;
		DX12CollectDeclaredPixelSrvSlots(mCommandList, currentPsHash, declared, &fromReflection);
		// Include any locally overridden PS SRV slots whenever shader reflection was unavailable.
		if (!fromReflection) {
			if (mOrderedGraphicsSrvPatches) {
				for (const auto &patch : *mOrderedGraphicsSrvPatches) {
					if (patch.binding.shaderRegister < 128 &&
						(patch.layoutOnlyStage == D3D12_SHADER_VISIBILITY_PIXEL ||
						 patch.binding.shaderVisibility == D3D12_SHADER_VISIBILITY_PIXEL ||
						 patch.binding.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL))
						declared[patch.binding.shaderRegister] = true;
				}
			}
			for (const auto &[k, v] : mShaderResourceOverrideBindingsByTarget) {
				if (k.kind == static_cast<uint32_t>(Bunny::CommandListTargetKind::ShaderResource) &&
					k.stage == static_cast<uint32_t>(Bunny::CommandListShaderStage::Pixel) &&
					k.slot < 128)
					declared[k.slot] = true;
			}
		}

		cache.declared = declared;
		cache.bestHammingDistance.fill(65);
		for (UINT slot = 0; slot < 128; ++slot) {
			if (!cache.declared[slot])
				continue;
			auto &snap = cache.slots[slot];
			snap = {};
			const Bunny::CommandListTarget target{
				Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, slot };
			bool capturedLocal = false;
			if (mOrderedGraphicsSrvPatches) {
				for (const auto &patch : *mOrderedGraphicsSrvPatches) {
					if (OrderedPatchReadable(patch, target)) {
						snap.wasLocalOverride = true;
						snap.localView = patch.textureView;
						snap.localLabel = patch.resourceName;
						if (patch.textureView && patch.textureView->resource) {
							snap.resource = patch.textureView->resource;
							snap.srvFormat = patch.textureView->desc.Format;
							snap.fallbackState = DX12ModTextureReadState;
							snap.hasFallbackState = true;
						} else {
							snap.wasNull = true;
						}
						capturedLocal = true;
						break;
					}
				}
			}
			if (!capturedLocal) {
				const DX12TextureOverrideTargetCacheKey cacheKey{
					static_cast<uint32_t>(target.kind), static_cast<uint32_t>(target.stage), slot };
				if (const auto assigned = mShaderResourceOverrideBindingsByTarget.find(cacheKey);
					assigned != mShaderResourceOverrideBindingsByTarget.end()) {
					snap.wasLocalOverride = true;
					snap.localView = assigned->second.texture;
					if (const auto nIt = mPixelShaderResourceNames.find(slot); nIt != mPixelShaderResourceNames.end())
						snap.localLabel = nIt->second;
					if (assigned->second.texture && assigned->second.texture->resource) {
						snap.resource = assigned->second.texture->resource;
						snap.srvFormat = assigned->second.texture->desc.Format;
						snap.fallbackState = DX12ModTextureReadState;
						snap.hasFallbackState = true;
					} else {
						snap.wasNull = true;
					}
					capturedLocal = true;
				}
			}
			if (!capturedLocal)
				DX12SnapshotObservedPixelSrv(mCommandList, slot, snap);
		}
		cache.snapshotActive = true;
	}

	void RestoreOriginalTextures()
	{
		if (!mReplacement || !mReplacement->textureMatchCache || !mReplacement->textureMatchCache->snapshotActive)
			return;
		observedDynamicCommandState = true;
		BlockIndependentCache();
		auto &cache = *mReplacement->textureMatchCache;
		const uint64_t currentPsHash = ResolveCurrentPixelShaderHash();
		if (cache.psHash != currentPsHash || cache.reloadGeneration != mReloadGeneration) {
			cache = DX12TextureMatchCache{};
			return;
		}
		observedDynamicCommandState = true;
		for (UINT slot = 0; slot < 128; ++slot) {
			if (!cache.declared[slot])
				continue;
			const Bunny::CommandListTarget target{
				Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, slot };
			const auto &snap = cache.slots[slot];
			if (snap.wasLocalOverride) {
				if (snap.localView && snap.localView->resource)
					ApplySetGraphicsSrvView(target, snap.localView, snap.localLabel, false);
				else
					ApplySetDescriptorResourceAction(target, L"null", false);
			} else {
				const auto matches = [this, &target](const auto &p) {
					if (p.binding.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
						p.layoutOnlyStage == D3D12_SHADER_VISIBILITY_ALL && p.source != GraphicsSrvPatchSource(target))
						return false;
					return OrderedPatchMatches(p, target);
				};
				if (mOrderedGraphicsSrvPatches &&
					std::any_of(mOrderedGraphicsSrvPatches->begin(), mOrderedGraphicsSrvPatches->end(), matches)) {
					std::erase_if(WritableOrderedSrvPatches(), matches);
					MarkChanged();
				}
				const DX12TextureOverrideTargetCacheKey cacheKey{
					static_cast<uint32_t>(target.kind), static_cast<uint32_t>(target.stage), slot };
				if (mShaderResourceOverrideBindingsByTarget.erase(cacheKey))
					MarkChanged();
				mPixelShaderResourceNames.erase(slot);
			}
		}
		cache.bestHammingDistance.fill(65);
		InvalidateGraphicsSrvBindingCaches();
		InvalidateTargetCaches();
	}

	void ApplyMatchTexturesAction(const Bunny::CommandListAction &action)
	{
		if (!action.textureMatch || !mDevice || !mCommandList || !mReplacement)
			return;
		if (!mSavedCallerSrvSlots.empty())
			FlushAllSavedCallerSrvSlots();
		observedDynamicCommandState = true;
		BlockIndependentCache();
		const auto &tm = *action.textureMatch;
		Bunny::ResourceFilterMetadata filterMeta;
		if (!DX12ResolveTextureMatchMetadata(tm, action.iniNamespace, mVm, mReloadGeneration, filterMeta))
			return;
		if (!filterMeta.dhashSet || !filterMeta.formatValid || !std::isfinite(filterMeta.confidence))
			return;
		const float confidence = std::clamp(filterMeta.confidence, 0.0f, 1.0f);
		const unsigned limit = static_cast<unsigned>((1.0 - static_cast<double>(confidence)) * 64.0);
		const DXGI_FORMAT requiredFormat = filterMeta.format == UINT32_MAX ?
			DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(filterMeta.format);

		SnapshotOriginalTextures();
		if (!mReplacement->textureMatchCache || !mReplacement->textureMatchCache->snapshotActive)
			return;
		auto &cache = *mReplacement->textureMatchCache;

		std::array<unsigned, 128> distances{};
		distances.fill(65);
		unsigned best = 65;
		const auto settings = DX12DHashGetSettings();
		for (UINT slot = 0; slot < 128; ++slot) {
			if (!cache.declared[slot])
				continue;
			const auto &snap = cache.slots[slot];
			if (!snap.resource)
				continue;
			const DXGI_FORMAT slotFmt = snap.srvFormat != DXGI_FORMAT_UNKNOWN ?
				snap.srvFormat : snap.resource->GetDesc().Format;
			if (requiredFormat != DXGI_FORMAT_UNKNOWN && slotFmt != requiredFormat)
				continue;
			uint64_t hash = 0;
			if (!DX12DHashGetForTexture(mDevice, snap.resource.Get(), snap.srvFormat,
					snap.fallbackState, snap.hasFallbackState, settings.mipSize, settings.allowRehash, &hash,
					snap.mostDetailedMip, snap.mipLevels))
				continue;
			const unsigned dist = migoto::HammingDistance64(filterMeta.dhash, hash);
			distances[slot] = dist;
			if (dist < best)
				best = dist;
		}
		if (best > limit)
			return;

		// Collect all eligible tied slots first so we only resolve the source once (matching DX11
		// and preventing side-effecting pool/self-slot sources from changing across tied slots).
		UINT matchedSlots[128]{};
		UINT matchedCount = 0;
		for (UINT slot = 0; slot < 128; ++slot) {
			if (distances[slot] == best && best <= cache.bestHammingDistance[slot])
				matchedSlots[matchedCount++] = slot;
		}
		if (matchedCount == 0)
			return;

		const bool wantSetViewport = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport);
		const bool wantNoViewCache = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
		const auto slotCopyOptions = static_cast<Bunny::ResourceCopyOptionFlags>(
			static_cast<uint32_t>(action.copyOptions) &
			~static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::NoViewCache));

		bool anyBound = false;
		ID3D12Resource *viewportResource = nullptr;

		if (action.poolReference) {
			if (DX12IsGeneralResourcePool(action.poolReference->source, mReloadGeneration)) {
				std::wstring slotName;
				const bool resolved = DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
					mVm, mReloadGeneration, false, false, slotName);
				if (resolved || !action.preserveSrvOnNull) {
					const std::wstring effectiveName = resolved ? slotName : L"null";
					if (wantNoViewCache && resolved && !slotName.empty())
						DX12InvalidateLoadedResourceViews(slotName);
					for (UINT i = 0; i < matchedCount; ++i) {
						const UINT slot = matchedSlots[i];
						const Bunny::CommandListTarget target{
							Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, slot };
						if (ApplySetDescriptorResourceAction(target, effectiveName, action.preserveSrvOnNull, slotCopyOptions)) {
							cache.bestHammingDistance[slot] = static_cast<uint8_t>(best);
							anyBound = true;
						}
					}
				}
			} else {
				std::shared_ptr<const DX12TextureView> single;
				std::wstring label;
				const bool read = ReadPoolSingleTextureView(action.poolReference->source, action.iniNamespace, single, &label);
				if (read || !action.preserveSrvOnNull) {
					if (single && single->resource)
						viewportResource = single->resource.Get();
					for (UINT i = 0; i < matchedCount; ++i) {
						const UINT slot = matchedSlots[i];
						const Bunny::CommandListTarget target{
							Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, slot };
						if (ApplySetGraphicsSrvView(target, single, label, action.preserveSrvOnNull)) {
							cache.bestHammingDistance[slot] = static_cast<uint8_t>(best);
							anyBound = true;
						}
					}
				}
			}
		} else if (action.sourceTarget) {
			std::shared_ptr<const DX12TextureView> single;
			const bool read = ReadGraphicsTexture(*action.sourceTarget, single, action.sourceCopy, action.iniNamespace);
			if (read || !action.preserveSrvOnNull) {
				if (single && single->resource)
					viewportResource = single->resource.Get();
				for (UINT i = 0; i < matchedCount; ++i) {
					const UINT slot = matchedSlots[i];
					const Bunny::CommandListTarget target{
						Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, slot };
					if (ApplySetGraphicsSrvView(target, single, action.value, action.preserveSrvOnNull)) {
						cache.bestHammingDistance[slot] = static_cast<uint8_t>(best);
						anyBound = true;
					}
				}
			}
		} else {
			const auto ref = DX12ComputeResourceRef::Capture(action.resource);
			if (!(action.preserveSrvOnNull && _wcsicmp(ref.view.c_str(), L"null") != 0 &&
				_wcsicmp(ref.name.c_str(), L"null") == 0)) {
				if (wantNoViewCache && !action.resource.empty()) {
					const std::wstring stripped = ResolveLocalResourceAlias(
						Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
					if (!stripped.empty() && !MigotoIniCommandListUtils::EqualsI(stripped, L"null"))
						DX12InvalidateLoadedResourceViews(stripped);
				}
				for (UINT i = 0; i < matchedCount; ++i) {
					const UINT slot = matchedSlots[i];
					const Bunny::CommandListTarget target{
						Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, slot };
					if (ApplySetDescriptorResourceAction(target, action.resource, action.preserveSrvOnNull, slotCopyOptions)) {
						cache.bestHammingDistance[slot] = static_cast<uint8_t>(best);
						anyBound = true;
					}
				}
			}
		}

		if (anyBound) {
			if (wantSetViewport && viewportResource)
				ApplySetViewportFromResource(viewportResource);
			MarkChanged();
		}
	}

	bool ReadGraphicsTexture(const Bunny::CommandListTarget &target, std::shared_ptr<const DX12TextureView> &view,
		bool copySpecial = false, const std::wstring &iniNamespace = {},
		const std::wstring *destinationName = nullptr)
	{
		Bunny::CommandListTarget resolved = target;
		if (resolved.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(mVm, resolved, iniNamespace, &dynSlot))
				return false;
			resolved.slot = dynSlot;
			resolved.slotExpression.clear();
		}
		if (resolved.kind == Bunny::CommandListTargetKind::IniParams) {
			view = DX12DrawTextureCaptureUtils::CaptureIniParams(mDevice, mCommandList, mReloadGeneration);
			return static_cast<bool>(view);
		}
		if (resolved.kind == Bunny::CommandListTargetKind::CursorMask ||
		    resolved.kind == Bunny::CommandListTargetKind::CursorColor) {
			view = DX12DrawTextureCaptureUtils::CaptureCursor(mDevice, mCommandList,
				resolved.kind == Bunny::CommandListTargetKind::CursorColor);
			return static_cast<bool>(view);
		}
		if (resolved.kind == Bunny::CommandListTargetKind::BackBuffer) {
			view = DX12DrawTextureCaptureUtils::ReadBackBuffer(mDevice, mCommandList, mReloadGeneration, copySpecial,
				static_cast<DX12BackBufferSelect>(resolved.slot), destinationName);
			return static_cast<bool>(view);
		}
		if (resolved.kind == Bunny::CommandListTargetKind::This) {
			Microsoft::WRL::ComPtr<ID3D12Resource> retained;
			DX12ThisTargetInfo thisInfo{};
			std::wstring targetAlias;
			if (!ResolveCurrentThisInfo(retained, thisInfo, targetAlias))
				return false;
			if (!targetAlias.empty()) {
				Bunny::CommandListTarget aliasTarget;
				if (Bunny::MigotoCommandListParser::ParseTarget(targetAlias, &aliasTarget, true, false) &&
					aliasTarget.kind != Bunny::CommandListTargetKind::This)
					return ReadGraphicsTexture(aliasTarget, view, copySpecial, iniNamespace, destinationName);
			}
			if (!retained || retained->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
				return false;
			DX12OutputDescriptor synth{};
			synth.tracked = true;
			auto *rawThis = DX12WrapperRuntimeUtils::UnwrapResource(retained.Get());
			if (!rawThis || !DX12RetainResource(rawThis))
				return false;
			synth.retainedResource.Attach(rawThis);
			synth.descriptor.viewFormat = static_cast<UINT>(thisInfo.viewFormat);
			const bool isDepth = (thisInfo.extraBindFlags & static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL)) != 0 ||
				((rawThis->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0);
			const std::optional<D3D12_RESOURCE_STATES> beforeOpt = thisInfo.hasFallbackState ?
				std::optional<D3D12_RESOURCE_STATES>(thisInfo.fallbackState) : std::nullopt;
			view = DX12DrawTextureCaptureUtils::ReadOutputTarget(
				mDevice, mCommandList, synth, isDepth, copySpecial, mReloadGeneration, beforeOpt, destinationName);
			return static_cast<bool>(view);
		}
		if (resolved.kind == Bunny::CommandListTargetKind::RenderTarget ||
		    resolved.kind == Bunny::CommandListTargetKind::DepthStencil) {
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
			const bool isDepth = resolved.kind == Bunny::CommandListTargetKind::DepthStencil;
			const size_t idx = isDepth ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(resolved.slot);
			if (!meta || idx >= meta->size() || !(*meta)[idx].tracked)
				return false;
			view = DX12DrawTextureCaptureUtils::ReadOutputTarget(mDevice, mCommandList, (*meta)[idx], isDepth, copySpecial, mReloadGeneration, std::nullopt, destinationName);
			return static_cast<bool>(view);
		}
		if (resolved.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
			(resolved.kind == Bunny::CommandListTargetKind::ShaderResource &&
			 resolved.stage == Bunny::CommandListShaderStage::Compute)) {
			const bool isCompute = resolved.stage == Bunny::CommandListShaderStage::Compute;
			const auto rangeType = resolved.kind == Bunny::CommandListTargetKind::UnorderedAccessView ?
				D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			if (isCompute) {
				if (const auto it = mComputeResources.find({ rangeType, resolved.slot }); it != mComputeResources.end()) {
					if (it->second.texture && it->second.texture->resource) {
						view = it->second.texture;
						return true;
					}
					if (!it->second.name.empty() && _wcsicmp(it->second.name.c_str(), L"null") != 0) {
						const auto resolvedName = gResourceAliases.HasAny() ? gResourceAliases.Resolve(it->second.name) : it->second.name;
						if (DX12DrawTextureCaptureUtils::ReadNamedView(mDevice, mCommandList, mComputeSession.get(), resolvedName, view) ==
							DX12NamedTextureResult::Resolved && view && view->resource)
							return true;
					}
					return false;
				}
			}
			const auto visibility = isCompute ? D3D12_SHADER_VISIBILITY_ALL : DX12ShaderStageAccess(resolved.stage).first;
			std::vector<DX12CurrentShaderResourceBinding> bindings;
			if (mCommandList && DX12BindingTracker::GetCurrentShaderResourceBindings(mCommandList, isCompute, rangeType, &bindings)) {
				for (const auto &b : bindings) {
					if (b.shaderRegister != resolved.slot || b.registerSpace != 0 ||
						(b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != visibility))
						continue;
					if (!b.hasDescriptor)
						continue;
					if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
						if (DX12DrawTextureCaptureUtils::ReadView(mDevice, b.descriptor.cpuHandle, view))
							return true;
					} else if (b.descriptor.resource && b.descriptor.hasResourceDesc &&
						b.descriptor.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
						Microsoft::WRL::ComPtr<ID3D12Resource> tracked;
						tracked.Attach(DX12AcquireTrackedViewResource(b.descriptor.resource, b.descriptor.viewResourceGeneration));
						ID3D12Resource *texRes = tracked ? tracked.Get() : b.descriptor.resource;
						if (texRes) {
							auto srvDesc = DX12DefaultTextureSrv(b.descriptor.resourceDesc);
							if (b.descriptor.viewFormat)
								srvDesc.Format = static_cast<DXGI_FORMAT>(b.descriptor.viewFormat);
							Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
							if (DX12DrawTextureSrvViewUtils::CreateSrvHeap(mDevice, heap.GetAddressOf())) {
								mDevice->CreateShaderResourceView(texRes, &srvDesc, heap->GetCPUDescriptorHandleForHeapStart());
								view = std::make_shared<DX12TextureView>(mDevice, texRes, srvDesc, heap.Get(),
									b.descriptor.viewResourceGeneration);
								return true;
							}
						}
					}
				}
			}
			return false;
		}
		if (mOrderedGraphicsSrvPatches) {
			for (const auto &patch : *mOrderedGraphicsSrvPatches) {
				if (OrderedPatchReadable(patch, resolved)) {
					view = patch.textureView;
					return true;
				}
			}
		}
		const DX12TextureOverrideTargetCacheKey key{static_cast<uint32_t>(resolved.kind),
			static_cast<uint32_t>(resolved.stage), resolved.slot};
		const auto assigned = mShaderResourceOverrideBindingsByTarget.find(key);
		if (assigned != mShaderResourceOverrideBindingsByTarget.end()) {
			view = assigned->second.texture;
			return view || assigned->second.bindings.empty();
		}
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!CurrentGraphicsSrvBindings(resolved, bindings))
			return false;
		for (const auto &binding : bindings) {
			if (binding.hasDescriptor &&
				DX12DrawTextureCaptureUtils::ReadView(mDevice, binding.descriptor.cpuHandle, view))
				return true;
		}
		return false;
	}

	void ClearNamedResourceBinding(const std::wstring &name)
	{
		if (name.empty())
			return;
		DX12DrawTextureCaptureUtils::Save(name, {}, mReloadGeneration);
		if (mComputeSession)
			mComputeSession->snapshots.erase(Bunny::IniDocumentText::ToLower(name));
		if (mCommandList)
			DX12ForgetRecordingBufferSnapshot(mCommandList, name, true);
	}

	bool TryAssignTexture(const Bunny::CommandListAction &action, Bunny::ResourceCopyAdmission &admission)
	{
		const auto source = DX12GraphicsTextureSource::Parse(action.value);
		if (!source)
			return false;
		std::shared_ptr<const DX12TextureView> view;
		uint32_t matchFormat = UINT32_MAX;
		const bool isCopyDesc = source->operation == DX12GraphicsTextureSource::Operation::CopyDesc;
		const bool specialTarget =
			source->target.kind == Bunny::CommandListTargetKind::IniParams ||
			source->target.kind == Bunny::CommandListTargetKind::CursorMask ||
			source->target.kind == Bunny::CommandListTargetKind::CursorColor ||
			source->target.kind == Bunny::CommandListTargetKind::BackBuffer ||
			source->target.kind == Bunny::CommandListTargetKind::RenderTarget ||
			source->target.kind == Bunny::CommandListTargetKind::DepthStencil ||
			source->target.kind == Bunny::CommandListTargetKind::This;
		const bool wantCopy = source->operation != DX12GraphicsTextureSource::Operation::Reference;
		if (!source->resource.empty()) {
			const auto name = Bunny::MigotoCommandListParserText::ResolveResourceReference(source->resource, action.iniNamespace);
			const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(name) : name;
			const auto result = DX12DrawTextureCaptureUtils::ReadNamedView(mDevice, mCommandList, mComputeSession.get(), resolved, view, &matchFormat, &name);
			if (result == DX12NamedTextureResult::OtherResource || result == DX12NamedTextureResult::Unavailable)
				return result == DX12NamedTextureResult::Unavailable; // Other resources use the buffer path.
		} else if (source->ReuseUnchanged() && source->target.kind == Bunny::CommandListTargetKind::DepthStencil) {
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
			constexpr size_t idx = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
			if (!meta || idx >= meta->size() || !(*meta)[idx].tracked) {
				if (!source->unlessNull && !admission.PreserveOnFailure())
					ClearNamedResourceBinding(action.resource);
				return true;
			}
			view = DX12DrawTextureCaptureUtils::ReadDepthTargetReusable(mDevice, mCommandList, (*meta)[idx], action.resource, mReloadGeneration);
			if (!view)
				return true;
		} else if (isCopyDesc && (source->target.kind == Bunny::CommandListTargetKind::RenderTarget ||
			source->target.kind == Bunny::CommandListTargetKind::DepthStencil)) {
			// copy_desc only needs the output resource descriptor (even if DENY_SHADER_RESOURCE is set).
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
			const bool isDepth = source->target.kind == Bunny::CommandListTargetKind::DepthStencil;
			uint32_t slotIdx = source->target.slot;
			if (!isDepth && source->target.IsDynamicSlot() &&
				!DX12ResolveDynamicSlot(mVm, source->target, action.iniNamespace, &slotIdx))
				return true;
			const size_t idx = isDepth ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(slotIdx);
			if (!meta || idx >= meta->size() || !(*meta)[idx].tracked || !(*meta)[idx].retainedResource) {
				if (!source->unlessNull && !admission.PreserveOnFailure())
					ClearNamedResourceBinding(action.resource);
				return true;
			}
			ID3D12Resource *srcRes = (*meta)[idx].retainedResource.get();
			const auto srcDesc = srcRes->GetDesc();
			auto srvDesc = DX12DefaultTextureSrv(srcDesc);
			if (!isDepth && (*meta)[idx].descriptor.viewFormat)
				srvDesc.Format = static_cast<DXGI_FORMAT>((*meta)[idx].descriptor.viewFormat);
			view = std::make_shared<DX12TextureView>(mDevice, srcRes, srvDesc, nullptr, 0);
		} else if (!ReadGraphicsTexture(source->target, view, wantCopy && !isCopyDesc && specialTarget, action.iniNamespace, &action.resource)) {
			// If a shader resource / UAV / this slot holds a buffer (not a texture), let ApplyResourceAssignment fall through to the buffer copy path.
			if (source->target.kind == Bunny::CommandListTargetKind::This) {
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				std::wstring alias;
				if (ResolveCurrentThisInfo(retained, thisInfo, alias) && retained &&
					retained->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
					return false;
			}
			if (source->target.kind == Bunny::CommandListTargetKind::ShaderResource ||
				source->target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
				Bunny::CommandListTarget probeTarget = source->target;
				uint32_t dynSlot = probeTarget.slot;
				if (!probeTarget.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, probeTarget, action.iniNamespace, &dynSlot)) {
					probeTarget.slot = dynSlot;
					probeTarget.slotExpression.clear();
					if (!mComputeSession)
						mComputeSession = std::make_unique<DX12CustomComputeSession>();
					DX12ComputeBufferSnapshot probeSnap;
					if (DX12CaptureBoundSlotBufferSnapshot(mDevice, mCommandList, probeTarget, &mComputeResources, *mComputeSession, probeSnap))
						return false;
				}
			}
			if (!source->unlessNull && !admission.PreserveOnFailure())
				ClearNamedResourceBinding(action.resource);
			DX12_LOG_DEBUG("DX12TextureCopy", "event=slot_unavailable source=%S", action.value.c_str());
			return true;
		}
		if ((!view || !view->resource) && source->unlessNull)
			return true;
		if (view && view->resource && !admission.Enter())
			return true;
		const bool needCopyCall = wantCopy && view && view->resource &&
			(isCopyDesc || !specialTarget || source->operation == DX12GraphicsTextureSource::Operation::ResolveMsaa);
		if (needCopyCall) {
			view = DX12DrawTextureCaptureUtils::Copy(mDevice, mCommandList, *view, mReloadGeneration, source->operation, &action.resource);
			if (!view) {
				DX12_LOG_DEBUG("DX12TextureCopy", "event=copy_unavailable source=%S", action.value.c_str());
				return true;
			}
		}
		const auto &name = action.resource;
		if (DX12DrawTextureCaptureUtils::Save(name, view, mReloadGeneration, matchFormat)) {
			if (mComputeSession)
				mComputeSession->snapshots.erase(Bunny::IniDocumentText::ToLower(name));
			DX12ForgetRecordingBufferSnapshot(mCommandList, name);
		}
		if (source->NoViewCache())
			DX12InvalidateLoadedResourceViews(name);
		if (source->SetViewport() && view && view->resource)
			ApplySetViewportFromResource(view->resource.Get());
		return true;
	}

	bool ReadPoolRangeTextureViews(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
		std::vector<std::shared_ptr<const DX12TextureView>> &outViews, std::vector<std::wstring> *outLabels = nullptr);
	bool WritePoolRangeTextureViews(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
		const std::vector<std::shared_ptr<const DX12TextureView>> &views, bool unlessNull);
	bool ReadPoolSingleTextureView(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
		std::shared_ptr<const DX12TextureView> &outView, std::wstring *outLabel = nullptr);
	bool WritePoolSingleTextureView(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
		const std::shared_ptr<const DX12TextureView> &view, bool unlessNull);

	static bool HasAliasOrTextureView(const std::wstring &name);
	bool CanUseDrawLocalSavedCallerSrv(const std::wstring &name) const;
	static bool AssignNamedReference(const Bunny::CommandListAction &action, ID3D12Device *device = nullptr,
		ID3D12GraphicsCommandList *list = nullptr, DX12CustomComputeSession *session = nullptr,
		std::optional<UINT64> generation = {}, Bunny::ResourceCopyAdmission *admission = nullptr,
		MigotoCommandVmUtils::State *vm = nullptr, bool *outCacheableAliasOnly = nullptr);

	void ApplyUavClear(const Bunny::CommandListAction &action, UINT64 generation,
		const DX12ThisTargetInfo *explicitThisInfo = nullptr)
	{
		observedDynamicCommandState = true;
		if (!mExecuteCommands || (!action.clearValues && !action.clearSpec) || !mDevice || !mCommandList) {
			if (mRecordIndependentCacheDeps)
				BlockIndependentCache();
			return;
		}
		const bool isGraphicsDrawContext = mReplacement && mExecuteDrawActions &&
			mVm.call.type != DrawCall::Dispatch && mVm.call.type != DrawCall::DispatchIndirect;
		const bool deferToPassEnd = std::any_of(mCallerGraphicsStates.begin(), mCallerGraphicsStates.end(),
			[](const auto *s) { return s && s->deferToRenderPassEnd; });
		if (isGraphicsDrawContext && (deferToPassEnd || !mReplacement->draws.empty()) &&
			!action.resource.empty() && (action.clearValues || action.clearSpec) &&
			!(action.clearSpec && action.clearSpec->hasRegion)) {
			const std::wstring stripped = ResolveLocalResourceAlias(
				Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
			D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
			if (!MigotoIniCommandListUtils::EqualsI(stripped, L"null") &&
				DX12EnsureNamedRenderTargetView(mDevice, stripped, res, rtv, heap, restoreState, true)) {
				if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked)
					RecordNamedDynamicResourceRead(gResourceAliases.Resolve(stripped), res.Get());
				auto op = std::make_shared<DX12ModIaReplacement::DrawCall::ClearRenderTargetOp>();
				op->resource = std::move(res);
				op->rtv = rtv;
				op->heap = std::move(heap);
				op->restoreState = restoreState;
				const auto &vals = action.clearSpec ? action.clearSpec->values : *action.clearValues;
				for (int i = 0; i < 4; ++i)
					op->color[i] = vals.floating[i];
				DX12ModIaReplacement::DrawCall draw;
				draw.beforeOriginal = action.beforeOriginalDraw;
				draw.explicitInstances = true;
				draw.instanceCount = 1;
				draw.deferToRenderPassEnd = deferToPassEnd;
				draw.clearRenderTarget = std::move(op);
				mReplacement->hasBeforeDraws |= draw.beforeOriginal;
				mReplacement->draws.push_back(std::move(draw));
				MarkChanged();
				return;
			}
		}
		if (mRecordIndependentCacheDeps)
			BlockIndependentCache();
		if (!mComputeSession)
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
		DX12ThisTargetInfo localThis{};
		const DX12ThisTargetInfo *thisPtr = explicitThisInfo;
		if (!thisPtr && action.target.kind == Bunny::CommandListTargetKind::This) {
			std::wstring alias;
			if (ResolveCurrentThisInfo(retainedThis, localThis, alias))
				thisPtr = &localThis;
		}
		if (DX12ClearCommandTarget(mDevice, mCommandList, action, mVm, *mComputeSession, generation,
				&mOutputOverride, &mComputeResources, thisPtr, mReplacement, &mStreamOutputOverride)) {
			mChanged = true;
			return;
		}
	}

	void ApplyResourceAssignment(const Bunny::CommandListAction &action)
	{
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		ApplyResourceAssignment(action, snapshot ? snapshot->frameLimits.get() : nullptr, mVm);
	}

	void ApplyIndexSample(const std::wstring &name, bool typed, bool reuse,
		Bunny::ResourceCopyAdmission &admission, const DrawCallParameters &call)
	{
		if (!mComputeSession)
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		if (call.type == DrawCall::DrawIndexedInstanced &&
			DX12CaptureCustomComputeIndices(mCommandList, name, call.FirstIndex, call.IndexCount,
				*mComputeSession, &admission, typed, reuse)) {
			mChanged = true;
		} else if (!admission.PreserveOnFailure()) {
			mComputeSession->snapshots.insert_or_assign(Bunny::IniDocumentText::ToLower(name), DX12ComputeBufferSnapshot{});
		}
	}

	void ApplyPlannedResourceAssignment(const Bunny::CommandListAction &action,
		const DX12InterpretedTextureActionsPlan *plan, size_t index)
	{
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		const auto *sample = plan && !plan->indexSamples.empty() && plan->indexSamples[index] ?
			&*plan->indexSamples[index] : nullptr;
		ApplyResourceAssignment(action, snapshot ? snapshot->frameLimits.get() : nullptr, mVm, sample);
	}

	void ApplyResourceAssignment(const Bunny::CommandListAction &action, const Bunny::CommandFrameLimits *limits,
		MigotoCommandVmUtils::State &vm, const DX12PreparedIndexSample *sample = nullptr)
	{
		if (action.kind != Bunny::CommandListActionKind::ResourceAssignment || action.value.empty())
			return;
		if (DX12ProfilingHud::IsEnabled())
			DX12ProfilingHud::AddModOpResourceCopy();
		DX12_PROF_STAGE_SCOPE(DrawModResourceAssignment);
		observedDynamicCommandState = true;
		Bunny::ResourceCopyAdmission admission(limits, action.resource);
		if (!mExecuteCommands)
			return;
		// Draw-local alias assignments (alias_scope = draw, e.g. Resource\PB\Diffuse = ref ...)
		// and pure global buffer-alias assignments (e.g. Resource_V4_CurIb = ref ResourceX,
		// tracked by DX12ResourceAliasStore::ScopedObserver) must not block IndependentDrawCache.
		if (!sample && !action.bufferRegion && !action.poolReference) {
			if (!action.sourceTarget) {
				if (!mSavedCallerSrvSlots.empty()) {
					const std::wstring lowerDst = MigotoCommandVmUtils::ToLowerFast(action.resource);
					if (MigotoIniCommandListUtils::EqualsI(action.value, L"null")) {
						if (EraseSavedCallerSrvSlot(lowerDst))
							return;
					} else {
						EraseSavedCallerSrvSlot(lowerDst);
						const auto strippedSrc = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.value);
						if (!strippedSrc.empty())
							MaterializeSavedCallerSrvSlot(MigotoCommandVmUtils::ToLowerFast(
								Bunny::MigotoCommandListParserText::ResolveResourceReference(strippedSrc, action.iniNamespace)));
					}
				}
				if (TryAssignDrawLocalAlias(action))
					return;
				bool cacheableAliasOnly = false;
				if (AssignNamedReference(action, mDevice, mCommandList, mComputeSession.get(),
						mReloadGeneration, &admission, &vm, &cacheableAliasOnly)) {
					if (!cacheableAliasOnly)
						BlockIndependentCache();
					return;
				}
				if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked && !admission.limit) {
					if (const auto texSrc = DX12GraphicsTextureSource::Parse(action.value);
						texSrc && texSrc->resource.empty() &&
						texSrc->operation == DX12GraphicsTextureSource::Operation::Reference &&
						!texSrc->unlessNull &&
						texSrc->target.kind == Bunny::CommandListTargetKind::ShaderResource &&
						Bunny::IsGraphicsShaderStage(texSrc->target.stage) &&
						!texSrc->target.IsDynamicSlot() && !texSrc->target.IsRange() &&
						CanUseDrawLocalSavedCallerSrv(action.resource)) {
						if (HasInDrawGraphicsSrvOverride(texSrc->target)) {
							DrawLocalSavedCallerSrv entry{};
							entry.originalName = action.resource;
							entry.sourceTarget = texSrc->target;
							entry.hadInDrawOverride = true;
							if (mOrderedGraphicsSrvPatches) {
								for (const auto &p : *mOrderedGraphicsSrvPatches) {
									if (OrderedPatchMatchesStageSlot(p, texSrc->target)) {
										entry.savedPatches.push_back(p);
										if (!entry.savedView && p.textureView && p.textureView->resource)
											entry.savedView = p.textureView;
									}
								}
							}
							const DX12TextureOverrideTargetCacheKey srcKey{
								static_cast<uint32_t>(texSrc->target.kind),
								static_cast<uint32_t>(texSrc->target.stage),
								texSrc->target.slot
							};
							if (const auto it = mShaderResourceOverrideBindingsByTarget.find(srcKey);
								it != mShaderResourceOverrideBindingsByTarget.end()) {
								entry.savedAssignedBinding = it->second;
								if (!entry.savedView && it->second.texture && it->second.texture->resource)
									entry.savedView = it->second.texture;
							}
							if (texSrc->target.stage == Bunny::CommandListShaderStage::Pixel) {
								if (const auto pit = mPixelShaderResourceNames.find(texSrc->target.slot);
									pit != mPixelShaderResourceNames.end())
									entry.savedPixelName = pit->second;
							}
							UpsertSavedCallerSrvSlot(MigotoCommandVmUtils::ToLowerFast(action.resource), std::move(entry));
							return;
						}
						std::shared_ptr<const DX12TextureView> savedView;
						const bool readTex = ReadGraphicsTexture(texSrc->target, savedView, false, action.iniNamespace, &action.resource);
						bool isBufferSlot = false;
						if (!readTex) {
							std::vector<DX12CurrentShaderResourceBinding> curBindings;
							if (CurrentGraphicsSrvBindings(texSrc->target, curBindings)) {
								for (const auto &b : curBindings) {
									if (b.hasDescriptor && b.descriptor.resource &&
										b.descriptor.resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
										isBufferSlot = true;
										break;
									}
								}
							}
						}
						if (!isBufferSlot) {
							DrawLocalSavedCallerSrv entry{};
							entry.originalName = action.resource;
							entry.sourceTarget = texSrc->target;
							entry.savedView = std::move(savedView);
							UpsertSavedCallerSrvSlot(MigotoCommandVmUtils::ToLowerFast(action.resource), std::move(entry));
							return;
						}
					}
				}
			}
		}
		if (!mSavedCallerSrvSlots.empty()) {
			FlushAllSavedCallerSrvSlots();
		}
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked && !admission.limit &&
			!sample && !action.bufferRegion && !action.poolReference) {
			if (const auto texSrc = DX12GraphicsTextureSource::Parse(action.value);
				texSrc && texSrc->resource.empty() &&
				texSrc->operation == DX12GraphicsTextureSource::Operation::CopyDesc &&
				!texSrc->unlessNull && !texSrc->NoViewCache() && !texSrc->SetViewport() &&
				texSrc->target.kind == Bunny::CommandListTargetKind::RenderTarget &&
				texSrc->target.slot == 0 && !texSrc->target.IsDynamicSlot() &&
				!IsDrawLocalAliasResource(Bunny::IniDocumentText::ToLower(action.resource))) {
				if (TryAssignTexture(action, admission)) {
					if (ID3D12Resource *activeRes = DX12GetNamedActiveTextureResource(action.resource);
						activeRes && DX12HasNamedCopyDescVariants(action.resource)) {
						mIndependentCacheDeps.RecordCopyDescRt0Write(action.resource, activeRes);
					} else {
						BlockIndependentCache(__LINE__, action.resource + L"=" + action.value);
					}
					return;
				}
			}
		}
		BlockIndependentCache(__LINE__, action.resource + L"=" + action.value);
		if (sample) {
			ApplyIndexSample(sample->destination, sample->typed, sample->reuse, admission, vm.call);
			return;
		}
		if (action.bufferRegion) {
			if (!mDevice || !mCommandList)
				return;
			const auto &copy = *action.bufferRegion;
			auto context = vm.Context(action.iniNamespace);
			context.requireDeclaredVariables = true;
			using Parser = MigotoCommandVmUtils::ExpressionParser;
			Parser start(copy.offset, context, Parser::Mode::Validated);
			Parser length(copy.length, context, Parser::Mode::Validated);
			const double offsetBytes = start.Parse();
			const double lengthBytes = length.Parse();
			const auto region = migoto::ReadBufferRegion(offsetBytes, lengthBytes);
			if (!region || !start.ok || !length.ok)
				return;
			if (!mComputeSession)
				mComputeSession = std::make_unique<DX12CustomComputeSession>();
			std::wstring dstName = action.resource;
			std::shared_ptr<Bunny::CommandFrameLimit> dstSlotLimit;
			if (copy.destPool) {
				if (!DX12ResolveGeneralPoolSlotName(*copy.destPool, action.iniNamespace, vm,
						mReloadGeneration, true, false, dstName, &dstSlotLimit))
					return;
			}
			Bunny::ResourceCopyAdmission slotAdm(dstSlotLimit.get());
			Bunny::ResourceCopyAdmission *effectiveAdm = copy.destPool ? &slotAdm : &admission;

			std::wstring srcName = copy.source;
			if (copy.sourcePool) {
				if (!DX12ResolveGeneralPoolSlotName(*copy.sourcePool, action.iniNamespace, vm,
						mReloadGeneration, false, false, srcName))
					return;
			}
			Bunny::CommandListTarget srcTarget = copy.sourceTarget.kind != Bunny::CommandListTargetKind::Unknown ?
				copy.sourceTarget : action.target;
			if (srcTarget.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				if (!DX12ResolveDynamicSlot(vm, srcTarget, action.iniNamespace, &dynSlot))
					return;
				srcTarget.slot = dynSlot;
				srcTarget.slotExpression.clear();
			}
			const D3D12_VERTEX_BUFFER_VIEW *vbView = nullptr;
			const D3D12_INDEX_BUFFER_VIEW *ibView = nullptr;
			ID3D12Resource *allocation = nullptr;
			D3D12_RESOURCE_STATES allocationState = D3D12_RESOURCE_STATE_GENERIC_READ;
			Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
			DX12ThisTargetInfo thisInfo{};
			std::wstring thisAlias;
			if (srcTarget.kind == Bunny::CommandListTargetKind::This) {
				if (!ResolveCurrentThisInfo(retainedThis, thisInfo, thisAlias) || !retainedThis)
					return;
				allocation = retainedThis.Get();
				allocationState = thisInfo.hasFallbackState ? thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::VertexBuffer)
				vbView = VertexViewForRegion(srcTarget.slot, allocation, &allocationState);
			else if (srcTarget.kind == Bunny::CommandListTargetKind::IndexBuffer)
				ibView = IndexViewForRegion(allocation, &allocationState);
			if (copy.IsReference()) {
				DX12ComputeBufferSnapshot snap;
				if (DX12ResolveBufferRegionRef(mDevice, mCommandList, srcName, srcTarget, *region,
						false, copy.IsRaw(), *mComputeSession, snap, vbView, ibView, allocation, allocationState, &mComputeResources)) {
					mChanged |= DX12StoreBufferRegionRef(mDevice, mCommandList, dstName, snap, *mComputeSession, effectiveAdm);
				}
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::This) {
				const auto desc = allocation->GetDesc();
				if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
					const D3D12_VERTEX_BUFFER_VIEW asVb{ allocation->GetGPUVirtualAddress(),
						static_cast<UINT>((std::min)(desc.Width, UINT64{ UINT_MAX })), 4u };
					mChanged |= DX12CopyCustomComputeVertexBuffer(mDevice, mCommandList, dstName,
						asVb, *mComputeSession, effectiveAdm, &*region, allocation, copy.IsCopyDesc(), allocationState);
				}
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::VertexBuffer) {
				if (vbView)
					mChanged |= DX12CopyCustomComputeVertexBuffer(mDevice, mCommandList, dstName,
						*vbView, *mComputeSession, effectiveAdm, &*region, allocation, copy.IsCopyDesc(), allocationState);
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::IndexBuffer) {
				if (ibView)
					mChanged |= DX12CopyCustomComputeIndexRegion(mDevice, mCommandList, dstName,
						*ibView, *region, *mComputeSession, effectiveAdm, allocation, copy.IsCopyDesc(), allocationState);
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
				mChanged |= DX12CopyCustomComputeConstantBuffer(mDevice, mCommandList, dstName,
					srcTarget.stage, srcTarget.slot, *mComputeSession, false, effectiveAdm, &*region, copy.IsCopyDesc());
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::ShaderResource ||
				srcTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
				mChanged |= DX12CopyBoundShaderSlotBuffer(mDevice, mCommandList, dstName,
					srcTarget, &mComputeResources, *mComputeSession, effectiveAdm, &*region, false, copy.IsCopyDesc());
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::StreamOutput) {
				const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
				if (runtime && srcTarget.slot < D3D12_SO_BUFFER_SLOT_COUNT && runtime->streamOutputViews[srcTarget.slot].BufferLocation) {
					const auto &soView = runtime->streamOutputViews[srcTarget.slot];
					const D3D12_VERTEX_BUFFER_VIEW asVb{ soView.BufferLocation, static_cast<UINT>((std::min)(soView.SizeInBytes, UINT64{UINT_MAX})), 4u };
					mChanged |= DX12CopyCustomComputeVertexBuffer(mDevice, mCommandList, dstName,
						asVb, *mComputeSession, effectiveAdm, &*region, nullptr, copy.IsCopyDesc());
				}
			} else {
				mChanged |= DX12CopyCustomComputeBuffer(mDevice, mCommandList, dstName, srcName,
					*mComputeSession, effectiveAdm, &*region, false, copy.IsCopyDesc());
			}
			if (copy.IsNoViewCache())
				DX12InvalidateLoadedResourceViews(dstName);
			return;
		}
		if (action.poolReference && action.sourceTarget) {
			const auto &ref = *action.poolReference;
			const auto &srcTarget = *action.sourceTarget;
			const bool isCopyDesc = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::CopyDesc);
			const bool isResolveMsaa = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::ResolveMsaa);
			if (!ref.destination.rangeEnd.empty() && srcTarget.IsRange()) {
				uint32_t first = 0, count = 0;
				if (!DX12ResolveSlotRange(vm, srcTarget, action.iniNamespace, &first, &count))
					return;
				const bool generalRange = DX12IsGeneralResourcePool(ref.destination, mReloadGeneration) ||
					srcTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
					srcTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
				if (generalRange) {
					std::vector<std::wstring> dstNames;
					std::vector<std::shared_ptr<Bunny::CommandFrameLimit>> dstLimits;
					if (!DX12ResolveGeneralPoolRangeNames(ref.destination, action.iniNamespace, vm,
							mReloadGeneration, true, dstNames, &dstLimits) || dstNames.size() != count)
						return;
					if (!mComputeSession)
						mComputeSession = std::make_unique<DX12CustomComputeSession>();
					for (uint32_t i = 0; i < count; ++i) {
						Bunny::CommandListTarget slotTarget = srcTarget;
						slotTarget.slot = first + i;
						slotTarget.rangeStartExpression.clear();
						slotTarget.rangeEndExpression.clear();
						Bunny::ResourceCopyAdmission slotAdm(dstLimits[i].get());
						bool slotAssigned = false;
						bool preserveOnCopyFailure = false;
						if (slotTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
							slotAssigned = DX12CopyCustomComputeConstantBuffer(
								mDevice, mCommandList, dstNames[i], slotTarget.stage, slotTarget.slot,
								*mComputeSession, false, &slotAdm, nullptr, isCopyDesc);
							mChanged |= slotAssigned;
						} else if (slotTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
							slotTarget.kind == Bunny::CommandListTargetKind::ShaderResource) {
							std::shared_ptr<const DX12TextureView> v;
							if (ReadGraphicsTexture(slotTarget, v, action.sourceCopy, action.iniNamespace) && v && v->resource) {
								if (action.sourceCopy || isCopyDesc || isResolveMsaa) {
									const auto op = isCopyDesc ? DX12GraphicsTextureSource::Operation::CopyDesc :
										(isResolveMsaa ? DX12GraphicsTextureSource::Operation::ResolveMsaa : DX12GraphicsTextureSource::Operation::Copy);
									v = DX12DrawTextureCaptureUtils::Copy(mDevice, mCommandList, *v, mReloadGeneration, op, &dstNames[i]);
									if (!v || !v->resource)
										preserveOnCopyFailure = true;
								}
								if (v && v->resource && slotAdm.Enter()) {
									DX12DrawTextureCaptureUtils::Save(dstNames[i], v, mReloadGeneration);
									slotAssigned = true;
								}
							} else {
								slotAssigned = DX12CopyBoundShaderSlotBuffer(
									mDevice, mCommandList, dstNames[i], slotTarget, &mComputeResources,
									*mComputeSession, &slotAdm, nullptr, false, isCopyDesc);
								mChanged |= slotAssigned;
							}
						}
						if (!slotAssigned && !preserveOnCopyFailure && !ref.unlessNull && !slotAdm.PreserveOnFailure())
							ClearNamedResourceBinding(dstNames[i]);
					}
					return;
				}
				std::vector<std::shared_ptr<const DX12TextureView>> views(count);
				for (uint32_t i = 0; i < count; ++i) {
					Bunny::CommandListTarget slotTarget = srcTarget;
					slotTarget.slot = first + i;
					slotTarget.rangeStartExpression.clear();
					slotTarget.rangeEndExpression.clear();
					std::shared_ptr<const DX12TextureView> v;
					if (ReadGraphicsTexture(slotTarget, v, action.sourceCopy, action.iniNamespace)) {
						if ((action.sourceCopy || isResolveMsaa) && v && v->resource &&
						    slotTarget.kind == Bunny::CommandListTargetKind::ShaderResource) {
							const auto op = isResolveMsaa ? DX12GraphicsTextureSource::Operation::ResolveMsaa :
								DX12GraphicsTextureSource::Operation::Copy;
							v = DX12DrawTextureCaptureUtils::Copy(mDevice, mCommandList, *v, mReloadGeneration, op);
						}
						views[i] = std::move(v);
					}
				}
				WritePoolRangeTextureViews(ref.destination, action.iniNamespace, views, ref.unlessNull);
				return;
			}
			if (ref.destination.rangeEnd.empty() && !srcTarget.IsRange()) {
				const bool generalDest = DX12IsGeneralResourcePool(ref.destination, mReloadGeneration) ||
					srcTarget.kind == Bunny::CommandListTargetKind::VertexBuffer ||
					srcTarget.kind == Bunny::CommandListTargetKind::IndexBuffer ||
					srcTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
					srcTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
					srcTarget.kind == Bunny::CommandListTargetKind::StreamOutput;
				if (generalDest) {
					std::wstring dstSlotName;
					std::shared_ptr<Bunny::CommandFrameLimit> slotLimit;
					if (!DX12ResolveGeneralPoolSlotName(ref.destination, action.iniNamespace, vm,
							mReloadGeneration, true, false, dstSlotName, &slotLimit))
						return;
					Bunny::ResourceCopyAdmission slotAdm(slotLimit.get());
					if (srcTarget.kind == Bunny::CommandListTargetKind::VertexBuffer ||
						srcTarget.kind == Bunny::CommandListTargetKind::IndexBuffer ||
						srcTarget.kind == Bunny::CommandListTargetKind::StreamOutput ||
						srcTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
						srcTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
						if (!mComputeSession)
							mComputeSession = std::make_unique<DX12CustomComputeSession>();
						Bunny::CommandListTarget resolvedTarget = srcTarget;
						if (resolvedTarget.IsDynamicSlot()) {
							uint32_t dynSlot = 0;
							if (!DX12ResolveDynamicSlot(vm, resolvedTarget, action.iniNamespace, &dynSlot))
								return;
							resolvedTarget.slot = dynSlot;
							resolvedTarget.slotExpression.clear();
						}
						bool slotCopied = false;
						if (resolvedTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
							slotCopied = DX12CopyCustomComputeConstantBuffer(
								mDevice, mCommandList, dstSlotName, resolvedTarget.stage, resolvedTarget.slot,
								*mComputeSession, false, &slotAdm, nullptr, isCopyDesc);
						} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
							bool copiedUav = false;
							if (resolvedTarget.stage == Bunny::CommandListShaderStage::Compute) {
								if (const auto boundIt = mComputeResources.find({ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, resolvedTarget.slot });
									boundIt != mComputeResources.end()) {
									copiedUav = DX12CopyCustomComputeSlot(mDevice, mCommandList, dstSlotName,
										boundIt->second, *mComputeSession, &slotAdm, false, isCopyDesc);
								}
							}
							if (!copiedUav) {
								copiedUav = DX12CopyBoundShaderSlotBuffer(mDevice, mCommandList, dstSlotName,
									resolvedTarget, &mComputeResources, *mComputeSession, &slotAdm, nullptr, false, isCopyDesc);
							}
							if (!copiedUav) {
								std::shared_ptr<const DX12TextureView> v;
								if (ReadGraphicsTexture(resolvedTarget, v, false, action.iniNamespace) && v && v->resource) {
									if (action.sourceCopy || isCopyDesc || isResolveMsaa) {
										const auto op = isCopyDesc ? DX12GraphicsTextureSource::Operation::CopyDesc :
											(isResolveMsaa ? DX12GraphicsTextureSource::Operation::ResolveMsaa : DX12GraphicsTextureSource::Operation::Copy);
										v = DX12DrawTextureCaptureUtils::Copy(mDevice, mCommandList, *v, mReloadGeneration, op, &dstSlotName);
									}
									if (v && v->resource && slotAdm.Enter()) {
										DX12DrawTextureCaptureUtils::Save(dstSlotName, v, mReloadGeneration);
										copiedUav = true;
									}
								}
							}
							slotCopied = copiedUav;
						} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::IndexBuffer) {
							const auto *runtime = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
							if (runtime && runtime->ia.hasIndexBuffer && runtime->ia.indexBuffer.BufferLocation) {
								slotCopied = DX12CopyCustomComputeIndexBuffer(
									mDevice, mCommandList, dstSlotName, runtime->ia.indexBuffer,
									*mComputeSession, &slotAdm, nullptr, isCopyDesc);
							}
						} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::StreamOutput) {
							const auto *runtime = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
							if (runtime && resolvedTarget.slot < D3D12_SO_BUFFER_SLOT_COUNT &&
								runtime->streamOutputViews[resolvedTarget.slot].BufferLocation) {
								const auto &soView = runtime->streamOutputViews[resolvedTarget.slot];
								const D3D12_VERTEX_BUFFER_VIEW asVb{ soView.BufferLocation,
									static_cast<UINT>((std::min)(soView.SizeInBytes, UINT64{ UINT_MAX })), 16u };
								slotCopied = DX12CopyCustomComputeVertexBuffer(
									mDevice, mCommandList, dstSlotName, asVb, *mComputeSession, &slotAdm, nullptr, nullptr, isCopyDesc);
							}
						} else {
							const auto *vertex = FindIaVertexSlot(mCurrentIaState, resolvedTarget.slot);
							const auto *view = vertex ? &vertex->vertexView : nullptr;
							if (!view && resolvedTarget.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
								const auto *runtime = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
								if (runtime && runtime->ia.hasVertexBuffer[resolvedTarget.slot])
									view = &runtime->ia.vertexBuffers[resolvedTarget.slot];
							}
							if (view)
								slotCopied = DX12CopyCustomComputeVertexBuffer(
									mDevice, mCommandList, dstSlotName, *view, *mComputeSession, &slotAdm, nullptr, nullptr, isCopyDesc);
						}
						mChanged |= slotCopied;
						if (!slotCopied && !ref.unlessNull && !slotAdm.PreserveOnFailure())
							ClearNamedResourceBinding(dstSlotName);
					} else {
						std::shared_ptr<const DX12TextureView> v;
						const bool specialCopy = srcTarget.kind != Bunny::CommandListTargetKind::ShaderResource;
						if (ReadGraphicsTexture(srcTarget, v, action.sourceCopy && specialCopy && !isResolveMsaa, action.iniNamespace, &dstSlotName)) {
							const bool hadBoundSource = v && v->resource;
							if (hadBoundSource && (action.sourceCopy || isCopyDesc || isResolveMsaa)) {
								const auto op = isCopyDesc ? DX12GraphicsTextureSource::Operation::CopyDesc :
									(isResolveMsaa ? DX12GraphicsTextureSource::Operation::ResolveMsaa : DX12GraphicsTextureSource::Operation::Copy);
								if (!specialCopy || isCopyDesc || isResolveMsaa)
									v = DX12DrawTextureCaptureUtils::Copy(mDevice, mCommandList, *v, mReloadGeneration, op, &dstSlotName);
							}
							if (!v || !v->resource) {
								if (!hadBoundSource && !ref.unlessNull && !slotAdm.PreserveOnFailure())
									ClearNamedResourceBinding(dstSlotName);
								return;
							}
							if (!slotAdm.Enter())
								return;
							DX12DrawTextureCaptureUtils::Save(dstSlotName, v, mReloadGeneration);
						} else {
							bool copiedSrvBuf = false;
							if (srcTarget.kind == Bunny::CommandListTargetKind::ShaderResource) {
								if (!mComputeSession)
									mComputeSession = std::make_unique<DX12CustomComputeSession>();
								Bunny::CommandListTarget resolvedTarget = srcTarget;
								uint32_t dynSlot = resolvedTarget.slot;
								if (!resolvedTarget.IsDynamicSlot() || DX12ResolveDynamicSlot(vm, resolvedTarget, action.iniNamespace, &dynSlot)) {
									resolvedTarget.slot = dynSlot;
									resolvedTarget.slotExpression.clear();
									copiedSrvBuf = DX12CopyBoundShaderSlotBuffer(mDevice, mCommandList, dstSlotName,
										resolvedTarget, &mComputeResources, *mComputeSession, &slotAdm, nullptr, false, isCopyDesc);
									mChanged |= copiedSrvBuf;
								}
							}
							if (!copiedSrvBuf && !ref.unlessNull && !slotAdm.PreserveOnFailure())
								ClearNamedResourceBinding(dstSlotName);
						}
					}
					return;
				}
				std::shared_ptr<const DX12TextureView> v;
				const bool specialCopy = srcTarget.kind != Bunny::CommandListTargetKind::ShaderResource;
				if (ReadGraphicsTexture(srcTarget, v, action.sourceCopy && specialCopy && !isCopyDesc && !isResolveMsaa, action.iniNamespace)) {
					const bool hadBoundSource = v && v->resource;
					if ((action.sourceCopy || isCopyDesc || isResolveMsaa) && (!specialCopy || isCopyDesc || isResolveMsaa) && hadBoundSource) {
						const auto op = isCopyDesc ? DX12GraphicsTextureSource::Operation::CopyDesc :
							(isResolveMsaa ? DX12GraphicsTextureSource::Operation::ResolveMsaa :
							 DX12GraphicsTextureSource::Operation::Copy);
						v = DX12DrawTextureCaptureUtils::Copy(mDevice, mCommandList, *v, mReloadGeneration, op);
						if (!v || !v->resource)
							return;
					}
				}
				WritePoolSingleTextureView(ref.destination, action.iniNamespace, v, ref.unlessNull);
				return;
			}
			return;
		}
		if (action.poolReference && !mComputeSession &&
			(action.poolReference->isCopy || action.poolReference->isCopyDesc || action.poolReference->isResolveMsaa))
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		if (TryAssignDrawLocalAlias(action) ||
			AssignNamedReference(action, mDevice, mCommandList, mComputeSession.get(), mReloadGeneration, &admission, &vm) ||
			TryAssignTexture(action, admission))
			return;
		const auto value = Bunny::IniDocumentText::Trim(action.value);
		const bool reuseIndexSample = !_wcsicmp(value.c_str(), L"sample ib typed reuse");
		const bool typedIndexSample = reuseIndexSample || !_wcsicmp(value.c_str(), L"sample ib typed");
		if (typedIndexSample || !_wcsicmp(value.c_str(), L"sample ib")) {
			ApplyIndexSample(Bunny::IniDocumentText::Trim(action.resource), typedIndexSample, reuseIndexSample, admission, vm.call);
			return;
		}
		if (MigotoIniCommandListUtils::StartsWithI(value, L"sample ")) {
			Bunny::CommandListTarget target;
			const auto *runtime = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			auto source = Bunny::IniDocumentText::Trim(value.substr(7));
			constexpr std::wstring_view reuseSuffix = L" reuse";
			const bool reuse = source.size() > reuseSuffix.size() &&
				!_wcsicmp(source.c_str() + source.size() - reuseSuffix.size(), reuseSuffix.data());
			if (reuse)
				source = Bunny::IniDocumentText::Trim(source.substr(0, source.size() - reuseSuffix.size()));
			UINT rows = 0;
			const auto suffix = source.find_first_of(L" \t");
			if (suffix != std::wstring::npos) {
				const auto count = Bunny::IniDocumentText::Trim(source.substr(suffix));
				if (!MigotoIniCommandListUtils::ParseUnsignedSuffix(count, 0, &rows) || !rows)
					return;
				source.resize(suffix);
			}
			if (!mExecuteCommands || !mDevice || !runtime ||
				!Bunny::MigotoCommandListParser::ParseTarget(source, &target) ||
				target.kind != Bunny::CommandListTargetKind::VertexBuffer || target.slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
				return;
			if (!mComputeSession)
				mComputeSession = std::make_unique<DX12CustomComputeSession>();
			const auto name = Bunny::IniDocumentText::Trim(action.resource);
			auto view = runtime->ia.vertexBuffers[target.slot];
			if (rows && view.StrideInBytes)
				view.SizeInBytes = rows <= view.SizeInBytes / view.StrideInBytes ? rows * view.StrideInBytes : 0;
			if (runtime->ia.hasVertexBuffer[target.slot] && DX12SampleCustomComputeVertexBuffer(
				mDevice, mCommandList, name, view, *mComputeSession, &admission, reuse)) {
				observedDynamicCommandState = true;
				mChanged = true;
			} else if (!admission.PreserveOnFailure()) {
				mComputeSession->snapshots.insert_or_assign(Bunny::IniDocumentText::ToLower(name), DX12ComputeBufferSnapshot{});
				DX12_PROF_COUNT("Rm.DirectDrawVertexStreamRejected");
			}
			return;
		}
		Bunny::ResourceCopyOptionFlags bufCopyFlags = Bunny::ResourceCopyOptionFlags::None;
		auto source = Bunny::MigotoCommandListParserText::StripCopyOptions(value, bufCopyFlags);
		const bool isCopyDesc = Bunny::HasCopyOption(bufCopyFlags, Bunny::ResourceCopyOptionFlags::CopyDesc);
		const bool explicitCopy = Bunny::HasCopyOption(bufCopyFlags, Bunny::ResourceCopyOptionFlags::Copy) || isCopyDesc;
		const bool explicitRef = Bunny::HasCopyOption(bufCopyFlags, Bunny::ResourceCopyOptionFlags::Reference);
		const bool keepOnFailure = Bunny::HasCopyOption(bufCopyFlags, Bunny::ResourceCopyOptionFlags::UnlessNull);
		const bool noViewCache = Bunny::HasCopyOption(bufCopyFlags, Bunny::ResourceCopyOptionFlags::NoViewCache);
		if (explicitCopy || explicitRef || MigotoIniCommandListUtils::StartsWithI(source, L"Resource")) {
			const auto name = Bunny::IniDocumentText::Trim(action.resource);
			constexpr std::wstring_view recordingPrefix = L"recording ";
			const bool recording = MigotoIniCommandListUtils::StartsWithI(source, L"recording ");
			if (recording)
				source = Bunny::IniDocumentText::Trim(source.substr(recordingPrefix.size()));
			constexpr std::wstring_view previousPrefix = L"previous ";
			const bool previousPalette = MigotoIniCommandListUtils::StartsWithI(source, L"previous palette ") ||
				MigotoIniCommandListUtils::StartsWithI(source, L"previous peer palette ");
			if (previousPalette)
				source = Bunny::IniDocumentText::Trim(source.substr(previousPrefix.size()));
			constexpr std::wstring_view peerPrefix = L"peer ";
			const bool peerPalette = MigotoIniCommandListUtils::StartsWithI(source, L"peer palette ");
			if (peerPalette)
				source = Bunny::IniDocumentText::Trim(source.substr(peerPrefix.size()));
			constexpr std::wstring_view palettePrefix = L"palette ";
			const bool palette = MigotoIniCommandListUtils::StartsWithI(source, palettePrefix.data());
			if (palette)
				source = Bunny::IniDocumentText::Trim(source.substr(palettePrefix.size()));
			Bunny::CommandListTarget target;
			const bool hasTarget = Bunny::MigotoCommandListParser::ParseTarget(source, &target, true, false);
			uint32_t resolvedSlot = target.slot;
			const bool validSlot = !hasTarget || !target.IsDynamicSlot() ||
				DX12ResolveDynamicSlot(vm, target, action.iniNamespace, &resolvedSlot);
			if (hasTarget && validSlot)
				target.slot = resolvedSlot;
			const bool copyVertex = hasTarget && validSlot && target.kind == Bunny::CommandListTargetKind::VertexBuffer;
			const bool copyIndex = hasTarget && validSlot && target.kind == Bunny::CommandListTargetKind::IndexBuffer;
			const bool copyConstant = hasTarget && validSlot && target.kind == Bunny::CommandListTargetKind::ConstantBuffer;
			const bool copyStreamOut = hasTarget && validSlot && target.kind == Bunny::CommandListTargetKind::StreamOutput;
			const bool copyUav = hasTarget && validSlot && target.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
			const bool copySrv = hasTarget && validSlot && target.kind == Bunny::CommandListTargetKind::ShaderResource;
			const bool copyThis = hasTarget && validSlot && target.kind == Bunny::CommandListTargetKind::This;
			const bool copyNamed = MigotoIniCommandListUtils::StartsWithI(source, L"Resource");
			if (mExecuteCommands && mDevice && mCommandList &&
				(palette ? copyVertex : (copyConstant || copyStreamOut || copyUav || copySrv || copyThis || copyIndex || copyNamed || (!recording && copyVertex)))) {
				if (!mComputeSession)
					mComputeSession = std::make_unique<DX12CustomComputeSession>();
				bool copied = false;
				if (explicitRef && !explicitCopy && !isCopyDesc && !palette && !copyNamed && !recording && hasTarget && validSlot) {
					DX12ComputeBufferSnapshot refSnap{};
					const D3D12_VERTEX_BUFFER_VIEW *vbPtr = nullptr;
					const D3D12_INDEX_BUFFER_VIEW *ibPtr = nullptr;
					D3D12_VERTEX_BUFFER_VIEW thisAsVb{};
					ID3D12Resource *boundAlloc = nullptr;
					D3D12_RESOURCE_STATES boundState = D3D12_RESOURCE_STATE_GENERIC_READ;
					Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
					if (copyThis) {
						DX12ThisTargetInfo thisInfo{};
						std::wstring alias;
						if (ResolveCurrentThisInfo(retainedThis, thisInfo, alias) && retainedThis &&
							retainedThis->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
							const auto desc = retainedThis->GetDesc();
							const UINT64 avail = thisInfo.bufferOffset < desc.Width ? desc.Width - thisInfo.bufferOffset : 0;
							const UINT64 sz = thisInfo.bufferBytes ? (std::min)(avail, thisInfo.bufferBytes) : avail;
							if (sz > 0) {
								thisAsVb = {
									retainedThis->GetGPUVirtualAddress() + thisInfo.bufferOffset,
									static_cast<UINT>((std::min)(sz, UINT64{ UINT_MAX })),
									thisInfo.structureStride ? thisInfo.structureStride : 4u
								};
								vbPtr = &thisAsVb;
								boundAlloc = retainedThis.Get();
								boundState = thisInfo.hasFallbackState ? thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
							}
						}
					} else if (copyVertex) {
						const auto *vertex = FindIaVertexSlot(mCurrentIaState, target.slot);
						vbPtr = vertex ? &vertex->vertexView : nullptr;
						if (!vbPtr && target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
							const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
							if (runtime && runtime->ia.hasVertexBuffer[target.slot])
								vbPtr = &runtime->ia.vertexBuffers[target.slot];
						}
					} else if (copyIndex) {
						ibPtr = mCurrentIaState.hasIndexBuffer ? &mCurrentIaState.indexView : nullptr;
						if (!ibPtr) {
							const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
							if (runtime && runtime->ia.hasIndexBuffer && runtime->ia.indexBuffer.BufferLocation)
								ibPtr = &runtime->ia.indexBuffer;
						}
					}
					if (DX12ResolveBufferFullRef(mDevice, mCommandList, {}, target, false, false,
							*mComputeSession, refSnap, vbPtr, ibPtr, boundAlloc, boundState, &mComputeResources)) {
						copied = DX12StoreBufferRegionRef(mDevice, mCommandList, name, refSnap, *mComputeSession, &admission);
					}
				} else if (copyThis) {
					Microsoft::WRL::ComPtr<ID3D12Resource> retained;
					DX12ThisTargetInfo thisInfo{};
					std::wstring alias;
					if (ResolveCurrentThisInfo(retained, thisInfo, alias) && retained &&
						retained->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
						const auto desc = retained->GetDesc();
						const UINT64 avail = thisInfo.bufferOffset < desc.Width ? desc.Width - thisInfo.bufferOffset : 0;
						const UINT64 sz = thisInfo.bufferBytes ? (std::min)(avail, thisInfo.bufferBytes) : avail;
						if (sz > 0) {
							const D3D12_VERTEX_BUFFER_VIEW asVb{
								retained->GetGPUVirtualAddress() + thisInfo.bufferOffset,
								static_cast<UINT>((std::min)(sz, UINT64{ UINT_MAX })),
								thisInfo.structureStride ? thisInfo.structureStride : 4u
							};
							const D3D12_RESOURCE_STATES st = thisInfo.hasFallbackState ?
								thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
							copied = DX12CopyCustomComputeVertexBuffer(mDevice, mCommandList, name, asVb,
								*mComputeSession, &admission, nullptr, retained.Get(), isCopyDesc, st);
						}
					}
				} else if (copyVertex) {
					const auto *vertex = FindIaVertexSlot(mCurrentIaState, target.slot);
					const auto *view = vertex ? &vertex->vertexView : nullptr;
					if (!view && target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
						const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
						if (runtime && runtime->ia.hasVertexBuffer[target.slot])
							view = &runtime->ia.vertexBuffers[target.slot];
					}
					if (view)
						copied = palette ? DX12CopyCustomComputeNativePalette(
							mDevice, mCommandList, name, *view, *mComputeSession, recording, previousPalette, &admission, peerPalette) :
							DX12CopyCustomComputeVertexBuffer(mDevice, mCommandList, name, *view, *mComputeSession, &admission, nullptr, nullptr, isCopyDesc);
				} else if (copyIndex) {
					const D3D12_INDEX_BUFFER_VIEW *ibView = mCurrentIaState.hasIndexBuffer ? &mCurrentIaState.indexView : nullptr;
					if (!ibView) {
						const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
						if (runtime && runtime->ia.hasIndexBuffer && runtime->ia.indexBuffer.BufferLocation)
							ibView = &runtime->ia.indexBuffer;
					}
					if (ibView && ibView->BufferLocation)
						copied = DX12CopyCustomComputeIndexBuffer(mDevice, mCommandList, name, *ibView,
							*mComputeSession, &admission, nullptr, isCopyDesc);
				} else if (copyStreamOut) {
					const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
					if (runtime && target.slot < D3D12_SO_BUFFER_SLOT_COUNT && runtime->streamOutputViews[target.slot].BufferLocation) {
						const auto &soView = runtime->streamOutputViews[target.slot];
						const D3D12_VERTEX_BUFFER_VIEW asVb{ soView.BufferLocation, static_cast<UINT>((std::min)(soView.SizeInBytes, UINT64{ UINT_MAX })), 16u };
						copied = DX12CopyCustomComputeVertexBuffer(mDevice, mCommandList, name, asVb, *mComputeSession, &admission, nullptr, nullptr, isCopyDesc);
					}
				} else if (copyUav) {
					if (target.stage == Bunny::CommandListShaderStage::Compute) {
						const auto boundIt = mComputeResources.find({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, target.slot});
						if (boundIt != mComputeResources.end()) {
							copied = DX12CopyCustomComputeSlot(mDevice, mCommandList, name, boundIt->second,
								*mComputeSession, &admission, recording, isCopyDesc);
						}
					}
					if (!copied) {
						copied = DX12CopyBoundShaderSlotBuffer(mDevice, mCommandList, name, target,
							&mComputeResources, *mComputeSession, &admission, nullptr, recording, isCopyDesc);
					}
				} else if (copySrv) {
					copied = DX12CopyBoundShaderSlotBuffer(mDevice, mCommandList, name, target,
						&mComputeResources, *mComputeSession, &admission, nullptr, recording, isCopyDesc);
				} else if (copyConstant) {
					copied = DX12CopyCustomComputeConstantBuffer(
						mDevice, mCommandList, name, target.stage, target.slot, *mComputeSession, recording, &admission, nullptr, isCopyDesc);
				} else {
					source = Bunny::MigotoCommandListParserText::ResolveResourceReference(source, action.iniNamespace);
					copied = DX12CopyCustomComputeBuffer(mDevice, mCommandList, name, source,
						*mComputeSession, &admission, nullptr, recording, isCopyDesc);
				}
				if (noViewCache)
					DX12InvalidateLoadedResourceViews(name);
				if (copied) {
					observedDynamicCommandState = true;
					mChanged = true;
					return;
				}
				if (admission.PreserveOnFailure())
					return;
				if (!keepOnFailure) {
					// Getters see a local failed copy. Clear the shared binding for unbound pipeline slots or a confirmed null/limited copy.
					if (copyNamed) {
						if (admission.limit || HasAliasOrTextureView(name)) {
							const auto terminal = gResourceAliases.Resolve(source);
							bool nullSource = false;
							if (DX12NamedBufferReferenceExists(mDevice, mCommandList, terminal, mComputeSession.get(), &nullSource))
								return;
							if (admission.limit || nullSource) {
								if (!DX12DrawTextureCaptureUtils::Save(name, {}, mReloadGeneration))
									return;
								DX12ForgetRecordingBufferSnapshot(mCommandList, name, true);
							}
						}
					} else {
						DX12DrawTextureCaptureUtils::Save(name, {}, mReloadGeneration);
						DX12ForgetRecordingBufferSnapshot(mCommandList, name, true);
					}
					mComputeSession->snapshots.insert_or_assign(Bunny::IniDocumentText::ToLower(name),
						DX12ComputeBufferSnapshot{});
					if (recording)
						DX12ForgetRecordingBufferSnapshot(mCommandList, name);
				}
			}
		}
		DX12_LOG("DX12ResourceAliasDiag", "event=unsupported_copy target=%S", action.value.c_str());
	}

	bool RecordInlineGraphicsElement(
		const Bunny::CommandListConfig &commandList,
		const Bunny::DX12CustomShaderElementSpec &spec)
	{
		const bool hasPs = spec.hasStage[4] && _wcsicmp(spec.stageFiles[4].c_str(), L"null") != 0;
		const bool allowDepthOnly = spec.depthEnable.value_or(false) || spec.stencilEnable.value_or(false);
		if (!mReplacement || !mExecuteCommands || !mExecuteDrawActions ||
		    !spec.inlineGraphics || !spec.hasStage[0] || (!hasPs && !allowDepthOnly))
			return false;
		observedDynamicCommandState = true;

		std::vector<std::pair<UINT, std::shared_ptr<const DX12TextureView>>> textureSlots;
		std::vector<std::pair<UINT, std::wstring>> bufferSrvSlots;
		std::vector<std::pair<UINT, std::wstring>> cbvSlots;
		std::vector<std::pair<UINT, std::wstring>> uavSlots;
		std::vector<std::pair<UINT, std::wstring>> vertexBuffers;
		std::wstring indexResource;
		std::optional<D3D12_VIEWPORT> activeViewportOverride = mViewportOverride;

		auto setSlotName = [&](std::vector<std::pair<UINT, std::wstring>> &vec, UINT slot, const std::wstring &name, bool preserveOnNull) {
			auto existing = std::find_if(vec.begin(), vec.end(),
				[slot](const auto &e) { return e.first == slot; });
			if (name.empty() || MigotoIniCommandListUtils::EqualsI(name, L"null")) {
				if (!preserveOnNull && existing != vec.end())
					vec.erase(existing);
				return;
			}
			if (existing != vec.end())
				existing->second = name;
			else
				vec.emplace_back(slot, name);
		};

		auto resolveNamedAction = [&](const Bunny::CommandListAction &action) -> std::wstring {
			if (action.poolReference) {
				std::wstring slotName;
				if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
						mVm, mReloadGeneration, false, false, slotName))
					return ResolveLocalResourceAlias(slotName);
				return {};
			}
			const std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
			if (stripped.empty() || MigotoIniCommandListUtils::EqualsI(stripped, L"null"))
				return L"null";
			return ResolveLocalResourceAlias(stripped);
		};

		auto setTextureSlot = [&](UINT slot, const std::wstring &resource, bool caller, bool overwrite, bool preserveOnNull, bool setVp) {
			if (resource.empty())
				return;
			auto existing = std::find_if(textureSlots.begin(), textureSlots.end(),
				[slot](const auto &e) { return e.first == slot; });
			if (existing != textureSlots.end() && !overwrite)
				return;
			const std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(resource);
			const std::wstring resolvedName = ResolveLocalResourceAlias(stripped);
			if (MigotoIniCommandListUtils::EqualsI(resolvedName, L"null")) {
				if (!preserveOnNull) {
					if (existing != textureSlots.end())
						textureSlots.erase(existing);
					setSlotName(bufferSrvSlots, slot, L"null", false);
				}
				return;
			}
			std::shared_ptr<const DX12TextureView> view;
			Bunny::CommandListTarget target;
			target.kind = Bunny::CommandListTargetKind::ShaderResource;
			target.stage = Bunny::CommandListShaderStage::Pixel;
			target.slot = slot;
			bool boundBuffer = false;
			std::wstring globalResolvedName;
			if (!caller || !ReadGraphicsTexture(target, view)) {
				const std::wstring globalResolved = (mRecordIndependentCacheDeps || gResourceAliases.HasAny())
					? gResourceAliases.Resolve(resolvedName) : resolvedName;
				globalResolvedName = globalResolved;
				if (!mSavedCallerSrvSlots.empty())
					MaterializeSavedCallerSrvSlot(MigotoCommandVmUtils::ToLowerFast(globalResolved));
				const auto namedRes = DX12DrawTextureCaptureUtils::ReadNamedView(
					mDevice, mCommandList, mComputeSession.get(), globalResolved, view);
				if (namedRes == DX12NamedTextureResult::OtherResource) {
					setSlotName(bufferSrvSlots, slot, globalResolved, preserveOnNull);
					if (existing != textureSlots.end())
						textureSlots.erase(existing);
					boundBuffer = true;
				} else if (!view) {
					view = DX12DdsTextureLoadUtils::LoadDrawTextureView(mDevice, mCommandList, resolvedName);
				}
			}
			if (boundBuffer)
				return;
			if (view) {
				if (view->isCopyDescTexture && view->resource && !globalResolvedName.empty())
					RecordNamedDynamicResourceRead(globalResolvedName, view->resource.Get());
				setSlotName(bufferSrvSlots, slot, L"null", false);
				if (existing != textureSlots.end())
					existing->second = view;
				else
					textureSlots.emplace_back(slot, view);
				if (setVp && view->resource) {
					const auto d = view->resource->GetDesc();
					if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && d.Width > 0) {
						activeViewportOverride = D3D12_VIEWPORT{
							0.0f, 0.0f, static_cast<float>(d.Width),
							d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1.0f : static_cast<float>((std::max)(UINT{1}, d.Height)),
							0.0f, 1.0f
						};
					}
				}
			} else if (!preserveOnNull && existing != textureSlots.end()) {
				textureSlots.erase(existing);
			}
		};

		for (const auto &entry : mPixelShaderResourceNames)
			setTextureSlot(entry.first, entry.second, true, false, true, false);

		CommandVmRunScope vmScope(&mVm, false, mReloadGeneration);
		const bool deferDraw = spec.deferToRenderPassEnd ||
			std::any_of(mCallerGraphicsStates.begin(), mCallerGraphicsStates.end(),
				[](const auto *s) { return s && s->deferToRenderPassEnd; });
		const bool disableScissor =
			(spec.scissorEnable.has_value() && !*spec.scissorEnable) ||
			(spec.rasterizerStateMerge.has_value() && !*spec.rasterizerStateMerge && !spec.scissorEnable.value_or(false));
		std::optional<UINT> resolvedStencilRef = spec.stencilRef;
		if (!resolvedStencilRef && spec.depthStencilStateMerge.has_value() && !*spec.depthStencilStateMerge)
			resolvedStencilRef = 0u;

		for (const Bunny::CommandListAction &action : commandList.actions) {
			if (action.phase == Bunny::CommandListActionPhase::PostOnly)
				continue;
			if (ApplyVmAction(action, false, false))
				continue;
			if (!mVm.Active())
				continue;
			if (action.kind == Bunny::CommandListActionKind::HandlingAbort)
				break;
			switch (action.kind) {
			case Bunny::CommandListActionKind::SetShaderResource:
				if (Bunny::IsGraphicsShaderStage(action.target.stage)) {
					const bool setVp = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport);
					if (action.poolReference) {
						std::wstring slotName;
						if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
								mVm, mReloadGeneration, false, false, slotName)) {
							setTextureSlot(action.target.slot, slotName, false, true, action.preserveSrvOnNull, setVp);
						} else {
							std::shared_ptr<const DX12TextureView> single;
							std::wstring label;
							if (ReadPoolSingleTextureView(action.poolReference->source, action.iniNamespace, single, &label) && single) {
								setSlotName(bufferSrvSlots, action.target.slot, L"null", false);
								auto existing = std::find_if(textureSlots.begin(), textureSlots.end(),
									[slot = action.target.slot](const auto &e) { return e.first == slot; });
								if (existing != textureSlots.end())
									existing->second = single;
								else
									textureSlots.emplace_back(action.target.slot, single);
							} else if (!action.preserveSrvOnNull) {
								std::erase_if(textureSlots, [slot = action.target.slot](const auto &e) { return e.first == slot; });
								setSlotName(bufferSrvSlots, action.target.slot, L"null", false);
							}
						}
					} else {
						setTextureSlot(action.target.slot, action.resource, false, true, action.preserveSrvOnNull, setVp);
					}
				}
				break;
			case Bunny::CommandListActionKind::SetConstantBuffer:
				if (Bunny::IsGraphicsShaderStage(action.target.stage) && action.target.slot < 14) {
					const std::wstring name = resolveNamedAction(action);
					setSlotName(cbvSlots, action.target.slot, name, action.preserveSrvOnNull);
				}
				break;
			case Bunny::CommandListActionKind::SetUnorderedAccessView:
				if (Bunny::IsGraphicsShaderStage(action.target.stage) && action.target.slot < 8) {
					const std::wstring name = resolveNamedAction(action);
					setSlotName(uavSlots, action.target.slot, name, action.preserveSrvOnNull);
				}
				break;
			case Bunny::CommandListActionKind::SetIndexBuffer: {
				const std::wstring name = resolveNamedAction(action);
				if (name.empty() || MigotoIniCommandListUtils::EqualsI(name, L"null")) {
					if (!action.preserveIaOnNull)
						indexResource.clear();
				} else {
					indexResource = name;
				}
				break;
			}
			case Bunny::CommandListActionKind::SetVertexBuffer:
				if (action.target.slot < 32) {
					const std::wstring name = resolveNamedAction(action);
					setSlotName(vertexBuffers, action.target.slot, name, action.preserveIaOnNull);
				}
				break;
			case Bunny::CommandListActionKind::Draw:
			case Bunny::CommandListActionKind::DrawIndexed:
			case Bunny::CommandListActionKind::DrawAuto:
			case Bunny::CommandListActionKind::DrawIndexedAuto:
			case Bunny::CommandListActionKind::DrawIndexedInstancedAuto:
			case Bunny::CommandListActionKind::DrawFromCaller:
			case Bunny::CommandListActionKind::DrawIndexedFromCaller: {
				DX12ModIaReplacement::DrawCall resolved;
				if (!ResolveDraw(action, resolved))
					break;
				UINT drawCount = resolved.count;
				UINT drawStart = resolved.start;
				INT drawBaseVertex = resolved.baseVertex;
				UINT drawInstances = resolved.explicitInstances ? resolved.instanceCount : 1;
				UINT drawFirstInstance = resolved.firstInstance;
				if (resolved.fromCaller) {
					drawCount = resolved.indexed ? mVm.call.IndexCount : mVm.call.VertexCount;
					drawStart = resolved.indexed ? mVm.call.FirstIndex : mVm.call.FirstVertex;
					drawBaseVertex = resolved.indexed ? static_cast<INT>(mVm.call.FirstVertex) : 0;
					drawInstances = mVm.call.InstanceCount ? mVm.call.InstanceCount : 1;
					drawFirstInstance = mVm.call.FirstInstance;
				} else if (resolved.autoCount) {
					drawCount = 0;
					auto resolveInlineAutoBuffer = [&](const std::wstring &name, bool isIndex) -> UINT {
						if (name.empty())
							return 0;
						DX12ComputeBufferSnapshot snap{};
						UINT64 bytes = 0;
						UINT stride = 0;
						DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
						if (DX12LookupNamedBufferSnapshot(mDevice, mCommandList, name, mComputeSession.get(), snap) && snap.resource) {
							bytes = snap.byteWidth ? snap.byteWidth : snap.resource->GetDesc().Width;
							stride = snap.stride ? snap.stride : snap.structureStride;
							fmt = snap.format;
						} else if (const auto loaded = EnsureLoadedResourceForPreSkin(mDevice, name);
								loaded && (loaded->uavResource || loaded->resource)) {
							const bool useUav = loaded->uavResource && loaded->uavByteWidth;
							bytes = useUav ? loaded->uavByteWidth : loaded->byteWidth;
							stride = useUav && loaded->uavStride ? loaded->uavStride :
								(loaded->structureStride ? loaded->structureStride : loaded->stride);
							fmt = useUav && loaded->uavFormat != DXGI_FORMAT_UNKNOWN ? loaded->uavFormat : loaded->format;
						}
						if (!bytes)
							return 0;
						if (isIndex) {
							const UINT elemBytes = (fmt == DXGI_FORMAT_R16_UINT || stride == 2u) ? 2u : 4u;
							return static_cast<UINT>(bytes / elemBytes);
						}
						if (!stride)
							stride = migoto::BufferBindingStride(0, fmt, static_cast<UINT>((std::min)(bytes, UINT64{UINT_MAX})));
						return stride ? static_cast<UINT>(bytes / stride) : 0u;
					};
					if (resolved.indexed) {
						if (!indexResource.empty()) {
							drawCount = resolveInlineAutoBuffer(indexResource, true);
						} else if (mCurrentIaState.hasIndexBuffer && mCurrentIaState.indexView.SizeInBytes) {
							const UINT elemBytes = mCurrentIaState.indexView.Format == DXGI_FORMAT_R16_UINT ? 2u : 4u;
							drawCount = mCurrentIaState.indexView.SizeInBytes / elemBytes;
						}
					} else {
						std::wstring vb0Name;
						for (const auto &[s, n] : vertexBuffers) {
							if (s == 0) {
								vb0Name = n;
								break;
							}
						}
						if (!vb0Name.empty()) {
							drawCount = resolveInlineAutoBuffer(vb0Name, false);
						} else if (const auto *vb0 = FindIaVertexSlot(mCurrentIaState, 0);
								vb0 && vb0->vertexView.SizeInBytes && vb0->vertexView.StrideInBytes) {
							drawCount = vb0->vertexView.SizeInBytes / vb0->vertexView.StrideInBytes;
						}
					}
					if (!resolved.explicitInstances) {
						drawInstances = mVm.call.InstanceCount ? mVm.call.InstanceCount : 1;
						drawFirstInstance = mVm.call.FirstInstance;
					}
				}
				if (!drawCount || !drawInstances)
					break;
				auto op = std::make_shared<DX12ModIaReplacement::DrawCall::InlineCustomDrawOp>();
				op->spec = spec;
				op->textureSlots = textureSlots;
				op->bufferSrvSlots = bufferSrvSlots;
				op->cbvSlots = cbvSlots;
				op->uavSlots = uavSlots;
				op->vertexBuffers = vertexBuffers;
				op->indexResource = indexResource;
				if (spec.iniParamsRegister >= 0)
					op->iniParams = SnapshotDx12ElementIniParams();
				for (unsigned i = 0; i < 4; ++i) {
					if (!(spec.rootConstMask & (1u << i)))
						continue;
					if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked)
						ScanIndependentCacheExpr(spec.rootConstExpressions[i], spec.iniNamespace);
					auto ctx = mVm.Context(spec.iniNamespace);
					MigotoCommandVmUtils::ExpressionParser parser(spec.rootConstExpressions[i], ctx,
						MigotoCommandVmUtils::ExpressionParser::Mode::Validated);
					const float val = parser.Parse();
					if (parser.ok && std::isfinite(val))
						op->rootConstants[i] = val;
				}
				op->indexed = resolved.indexed;
				op->drawCount = drawCount;
				op->drawStart = drawStart;
				op->baseVertex = drawBaseVertex;
				op->instanceCount = drawInstances;
				op->firstInstance = drawFirstInstance;
				op->disableScissor = disableScissor;
				op->stencilRef = resolvedStencilRef;
				if (const auto *rtState = DX12CommandListRuntime::GetStatePtrFast(mCommandList)) {
					if (rtState->viewportCount > 0) {
						op->hasRecordedViewport = true;
						op->recordedViewport = rtState->viewports[0];
					}
					if (rtState->scissorRectCount > 0) {
						op->hasRecordedScissor = true;
						op->recordedScissor = rtState->scissorRects[0];
					}
				}
				if (activeViewportOverride.has_value()) {
					op->hasRecordedViewport = true;
					op->recordedViewport = *activeViewportOverride;
				}
				DX12ModIaReplacement::DrawCall draw;
				draw.indexed = op->indexed;
				draw.explicitInstances = true;
				draw.instanceCount = op->instanceCount;
				draw.deferToRenderPassEnd = deferDraw;
				draw.inlineCustomDraw = std::move(op);
				mReplacement->draws.push_back(std::move(draw));
				MarkChanged();
				break;
			}
			default:
				break;
			}
		}
		return true;
	}

	bool PrepareGameShader(const Bunny::DX12CustomShaderElementSpec &spec);
	void RunDynamicDrawPhase(const Bunny::DynamicShaderDrawMatch &match, bool post);
	bool PrepareDeferredPresetDraw(const Bunny::PhasedCommandList &body, DX12ModIaReplacement::CustomElementRecord &record);

	static bool ShouldRunActionInPass(const Bunny::CommandListAction &action, bool postPass)
	{
		using Kind = Bunny::CommandListActionKind;
		using Phase = Bunny::CommandListActionPhase;
		if (action.kind == Kind::ControlFlow)
			return true;
		if (action.kind == Kind::PostVariableAssignment)
			return postPass;
		if (action.kind == Kind::HandlingAbort || action.kind == Kind::CheckTextureOverride ||
			action.kind == Kind::SetCommandListProxy)
			return postPass ? (action.phase != Phase::PreOnly) : (action.phase != Phase::PostOnly);
		if (action.kind == Kind::Run) {
			// A CustomShader runs both of its own halves once, by default in pre (DX11 parity).
			if (Bunny::IsCustomShaderName(action.commandList))
				return postPass ? (action.phase == Phase::PostOnly) : (action.phase != Phase::PostOnly);
			return postPass ? (action.phase != Phase::PreOnly) : (action.phase != Phase::PostOnly);
		}
		return postPass ? (action.phase == Phase::PostOnly) : (action.phase != Phase::PostOnly);
	}

	bool RunCommandListActionPass(
		const Bunny::CommandListConfig &commandList,
		const DX12InterpretedTextureActionsPlan *actionPlan,
		int depth,
		bool includePost,
		const DX12TextureOverrideMatch *thisMatch,
		bool postOnly)
	{
		static thread_local TlsPureSegCache tlsPureSegs;

		const bool usePureSegs = !postOnly && !mRecordIndependentCacheDeps &&
			actionPlan && !actionPlan->pureSegments.empty();
		const MigotoCommandVmUtils::FastGlobalTable *pureFt = usePureSegs
			? MigotoCommandVmUtils::GetThreadFastTable()
			: nullptr;
		if (pureFt && tlsPureSegs.fastRevision != pureFt->revision) {
			tlsPureSegs.entries.clear();
			tlsPureSegs.fastRevision = pureFt->revision;
		}
		size_t nextSegIdx = 0;
		TlsPureSegCacheEntry *recordingEntry = nullptr;
		size_t recordingEndIndex = 0;
		auto finishPureRecording = [&]() {
			if (!recordingEntry)
				return;
			if (pureFt && MigotoCommandVmUtils::GetThreadFastTable() == pureFt) {
				for (size_t k = 0; k < recordingEntry->writeSlots.size(); ++k)
					recordingEntry->lastWriteVals[k] = pureFt->values[recordingEntry->writeSlots[k]].load(std::memory_order_relaxed);
				recordingEntry->initialized = true;
			}
			recordingEntry = nullptr;
		};

		for (size_t index = 0; index < commandList.actions.size(); ++index) {
			if (recordingEntry && index >= recordingEndIndex)
				finishPureRecording();
			if (pureFt && nextSegIdx < actionPlan->pureSegments.size()) {
				const auto &segs = actionPlan->pureSegments;
				while (nextSegIdx < segs.size() && segs[nextSegIdx].startIndex < index)
					++nextSegIdx;
				if (nextSegIdx < segs.size() && index == segs[nextSegIdx].startIndex && mVm.branches.empty()) {
					bool localsEmpty = true;
					for (const auto &scope : mVm.localScopes) {
						if (!scope.empty()) {
							localsEmpty = false;
							break;
						}
					}
					if (localsEmpty) {
						const auto &seg = segs[nextSegIdx];
						const uint64_t segKey = (reinterpret_cast<uintptr_t>(actionPlan) * UINT64_C(0x9e3779b97f4a7c15)) ^
							static_cast<uint64_t>(nextSegIdx);
						auto &ce = tlsPureSegs.entries[segKey];
						if (ce.fastRevision != pureFt->revision) {
							ce.fastRevision = pureFt->revision;
							ce.resolvable = false;
							ce.initialized = false;
							ce.readSlots.clear();
							ce.writeSlots.clear();
							ce.lastReadVals.clear();
							ce.lastWriteVals.clear();
							auto resolveVar = [&](const DX12InterpretedTextureActionsPlan::PureVarRef &ref) -> size_t {
								if (!ref.qualifiedName.empty()) {
									if (const auto it = pureFt->indexByName.find(ref.qualifiedName); it != pureFt->indexByName.end())
										return it->second;
								}
								if (const auto it = pureFt->indexByName.find(ref.name); it != pureFt->indexByName.end())
									return it->second;
								return MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved;
							};
							bool ok = true;
							ce.readSlots.reserve(seg.readVars.size());
							for (const auto &r : seg.readVars) {
								const size_t s = resolveVar(r);
								if (s >= pureFt->count) { ok = false; break; }
								ce.readSlots.push_back(s);
							}
							if (ok) {
								ce.writeSlots.reserve(seg.writeVars.size());
								for (const auto &w : seg.writeVars) {
									const size_t s = resolveVar(w);
									if (s >= pureFt->count) { ok = false; break; }
									ce.writeSlots.push_back(s);
								}
							}
							if (ok) {
								std::sort(ce.readSlots.begin(), ce.readSlots.end());
								ce.readSlots.erase(std::unique(ce.readSlots.begin(), ce.readSlots.end()), ce.readSlots.end());
								std::sort(ce.writeSlots.begin(), ce.writeSlots.end());
								ce.writeSlots.erase(std::unique(ce.writeSlots.begin(), ce.writeSlots.end()), ce.writeSlots.end());
								ce.lastReadVals.resize(ce.readSlots.size(), 0.0);
								ce.lastWriteVals.resize(ce.writeSlots.size(), 0.0);
								ce.resolvable = true;
							}
						}
						++nextSegIdx;
						if (ce.resolvable) {
							if (ce.initialized) {
								bool allMatch = true;
								for (size_t k = 0; k < ce.readSlots.size(); ++k) {
									if (pureFt->values[ce.readSlots[k]].load(std::memory_order_relaxed) != ce.lastReadVals[k]) {
										allMatch = false;
										break;
									}
								}
								if (allMatch) {
									for (size_t k = 0; k < ce.writeSlots.size(); ++k) {
										if (pureFt->values[ce.writeSlots[k]].load(std::memory_order_relaxed) != ce.lastWriteVals[k]) {
											allMatch = false;
											break;
										}
									}
								}
								if (allMatch) {
									index = seg.endIndex - 1;
									continue;
								}
							}
							for (size_t k = 0; k < ce.readSlots.size(); ++k)
								ce.lastReadVals[k] = pureFt->values[ce.readSlots[k]].load(std::memory_order_relaxed);
							recordingEntry = &ce;
							recordingEndIndex = seg.endIndex;
						}
					}
				}
			}
			const auto &action = commandList.actions[index];
			if (postOnly && actionPlan && index < actionPlan->postSkipTargets.size() &&
				actionPlan->postSkipTargets[index] > index) {
				index = actionPlan->postSkipTargets[index] - 1;
				continue;
			}
			if (!ShouldRunActionInPass(action, postOnly))
				continue;
			if (!postOnly && mRecordIndependentCacheDeps && action.kind == Bunny::CommandListActionKind::ControlFlow)
				RecordIndependentCacheControlFlow(action, actionPlan, index);
			const bool vmHandled = ApplyRecordingCondition(actionPlan, index, action.iniNamespace) ||
				(!postOnly && ApplyPreparedAssignment(actionPlan, index, action.iniNamespace)) ||
				(!postOnly && ApplyPreparedParameter(actionPlan, index, action)) ||
				ApplyVmAction(action, includePost, postOnly);
			mAllowNullIdentityInCurrentExpr = false;
			if (vmHandled) {
				if (actionPlan && !actionPlan->inactiveBranchTargets.empty() && !mVm.Active() &&
						actionPlan->inactiveBranchTargets[index] > index)
					index = actionPlan->inactiveBranchTargets[index] - 1;
				continue;
			}
			if (!mVm.Active())
				continue;
			bool ok = true;
			if (action.kind == Bunny::CommandListActionKind::Run) {
				if (mExecuteCommands) {
					if (const auto *config = ResolveRunTarget(action, postOnly ? nullptr : actionPlan, index)) {
						const bool explicitChild = action.phase != Bunny::CommandListActionPhase::Default;
						const bool childIncludePost = explicitChild ? true : includePost;
						const bool childPostOnly = explicitChild ? false : postOnly;
						ok = RunLinkedDrawList(action, *config, depth + 1, childIncludePost, thisMatch, childPostOnly);
					}
				}
			} else {
				ok = ApplyDrawAction(action, depth, includePost, thisMatch, postOnly ? nullptr : actionPlan, index, postOnly);
			}
			if (!ok)
				return false;
		}
		finishPureRecording();
		return true;
	}

	__declspec(noinline) bool RunRegisteredCustomShaderElement(
		const Bunny::CommandListConfig &commandList, int depth,
		const DX12TextureOverrideMatch *thisMatch, bool &outFallthroughInline,
		const Bunny::DX12CustomShaderElementSpec *preResolvedSpec = nullptr)
	{
		outFallthroughInline = false;
		DX12MarkStage("element_record");
		std::shared_ptr<const DX12CustomShaderElementMap> snapshot;
		const Bunny::DX12CustomShaderElementSpec *spec = preResolvedSpec;
		if (!spec) {
			snapshot = gCustomShaderElementSnapshot.load(
				std::memory_order_acquire);
			if (snapshot) {
				auto found = snapshot->find(commandList.section);
				if (found != snapshot->end())
					spec = &found->second;
			}
		}
		bool recorded = false;
		if (mReplacement && spec) {
			if (!mSavedCallerSrvSlots.empty())
				FlushAllSavedCallerSrvSlots();
			BlockIndependentCache();
			if (mGameShaderOverrides) {
				observedDynamicCommandState = true;
				if (spec->gameDrawBody) {
					if (mExecuteCommands && mExecuteDrawActions)
						return PrepareGameShader(*spec);
					return true;
				}
				if (spec->hasInvalidIaSlot)
					return true;
				// Fall through to full inline command-list execution under CallerGraphicsScope
				// so VS+PS CustomShaders with SRV/CBV/UAV/IniParams/copy/dispatch actions never silently drop.
				outFallthroughInline = true;
				return true;
			}
			if (std::any_of(commandList.actions.begin(), commandList.actions.end(),
				[](const auto &action) { return Bunny::IsIndirectGraphicsDraw(action.kind); }))
				return true;
			const bool hasVmActions = std::any_of(commandList.actions.begin(), commandList.actions.end(),
				[](const auto &action) {
					using Kind = Bunny::CommandListActionKind;
					return action.kind == Kind::ControlFlow ||
						action.kind == Kind::VariableAssignment ||
						action.kind == Kind::PostVariableAssignment ||
						action.kind == Kind::LocalVariableAssignment ||
						action.kind == Kind::SetShaderConstant ||
						action.kind == Kind::HandlingAbort;
				});
			if (spec->deferredPresetBody || hasVmActions) {
				observedDynamicCommandState = true;
				if (!mExecuteCommands || !mExecuteDrawActions)
					return true;
			}
			std::vector<std::pair<UINT, std::shared_ptr<const DX12TextureView>>> activeSlots;
			auto setSlot = [&](UINT slot, const std::wstring &resource, bool caller, bool preserveOnNull) {
				auto existing = std::find_if(activeSlots.begin(), activeSlots.end(),
					[slot](const auto &e) { return e.first == slot; });
				if (resource.empty() || _wcsicmp(resource.c_str(), L"null") == 0) {
					if (!preserveOnNull) {
						if (existing != activeSlots.end())
							activeSlots.erase(existing);
						if (!caller)
							mPixelShaderResourceNames.erase(slot);
					}
					return;
				}
				std::shared_ptr<const DX12TextureView> view;
				Bunny::CommandListTarget target;
				target.kind = Bunny::CommandListTargetKind::ShaderResource;
				target.stage = Bunny::CommandListShaderStage::Pixel;
				target.slot = slot;
				if (!caller || !ReadGraphicsTexture(target, view))
					view = DX12DdsTextureLoadUtils::LoadDrawTextureView(mDevice, mCommandList, resource);
				if (existing != activeSlots.end())
					existing->second = std::move(view);
				else
					activeSlots.emplace_back(slot, std::move(view));
			};
			for (const auto &entry : mPixelShaderResourceNames)
				setSlot(entry.first, entry.second, true, false);
			if (spec->deferredPresetBody) {
				DX12ModIaReplacement::CustomElementRecord record;
				record.generation = DX12ModGetReloadGenerationFast();
				record.spec = *spec;
				for (const Bunny::CommandListAction &action : commandList.actions) {
					if (action.kind != Bunny::CommandListActionKind::SetShaderResource ||
					    action.target.stage != Bunny::CommandListShaderStage::Pixel)
						continue;
					setSlot(action.target.slot, action.resource, false, action.preserveSrvOnNull);
				}
				record.textureSlots = std::move(activeSlots);
				if (!PrepareDeferredPresetDraw(*spec->deferredPresetBody, record))
					return true;
				if ((spec->iniParamsRegister >= 0 || spec->cacheOnIniParams) && record.iniParams.empty())
					record.iniParams = SnapshotDx12ElementIniParams();
				mReplacement->AddCustomElementRecord(record);
				recorded = true;
			} else {
				const bool hasExplicitDraw = std::any_of(commandList.actions.begin(), commandList.actions.end(),
					[](const auto &action) {
						return action.kind == Bunny::CommandListActionKind::Draw ||
							action.kind == Bunny::CommandListActionKind::DrawIndexed ||
							Bunny::IsAutomaticDraw(action.kind);
					});
				bool aborted = false;
				CommandVmRunScope vmScope(&mVm, false, mReloadGeneration);
				for (const Bunny::CommandListAction &action : commandList.actions) {
					if (action.phase == Bunny::CommandListActionPhase::PostOnly)
						continue;
					if (ApplyVmAction(action, false, false))
						continue;
					if (!mVm.Active())
						continue;
					if (action.kind == Bunny::CommandListActionKind::HandlingAbort) {
						aborted = true;
						break;
					}
					if (action.kind == Bunny::CommandListActionKind::SetShaderResource &&
					    action.target.stage == Bunny::CommandListShaderStage::Pixel) {
						setSlot(action.target.slot, action.resource, false, action.preserveSrvOnNull);
						continue;
					}
					if (Bunny::IsAutomaticDraw(action.kind) ||
					    action.kind == Bunny::CommandListActionKind::DrawIndexed)
						return true;
					if (action.kind == Bunny::CommandListActionKind::Draw &&
					    action.argCount >= 2) {
						DX12ModIaReplacement::DrawCall draw;
						if (!ResolveDraw(action, draw))
							return true;
						DX12ModIaReplacement::CustomElementRecord drawRecord;
						drawRecord.generation = DX12ModGetReloadGenerationFast();
						drawRecord.spec = *spec;
						drawRecord.textureSlots = activeSlots;
						drawRecord.drawCount = draw.count;
						drawRecord.drawStart = draw.start;
						drawRecord.drawInstanceCount = draw.explicitInstances ? draw.instanceCount : 1;
						drawRecord.drawFirstInstance = draw.firstInstance;
						if (spec->iniParamsRegister >= 0 || spec->cacheOnIniParams)
							drawRecord.iniParams = SnapshotDx12ElementIniParams();
						mReplacement->AddCustomElementRecord(drawRecord);
						recorded = true;
					}
				}
				if (!hasExplicitDraw && !aborted) {
					DX12ModIaReplacement::CustomElementRecord drawRecord;
					drawRecord.generation = DX12ModGetReloadGenerationFast();
					drawRecord.spec = *spec;
					drawRecord.textureSlots = activeSlots;
					if (spec->iniParamsRegister >= 0 || spec->cacheOnIniParams)
						drawRecord.iniParams = SnapshotDx12ElementIniParams();
					mReplacement->AddCustomElementRecord(drawRecord);
					recorded = true;
				}
				if (!aborted) {
					mVm.UnwindBranches(vmScope.bodyBranchDepth);
					for (const Bunny::CommandListAction &action : commandList.actions) {
						if (action.kind == Bunny::CommandListActionKind::ControlFlow) {
							ApplyVmAction(action, false, true);
							continue;
						}
						if (action.kind != Bunny::CommandListActionKind::PostVariableAssignment &&
						    action.phase != Bunny::CommandListActionPhase::PostOnly)
							continue;
						if (!mVm.Active())
							continue;
						if (ApplyVmAction(action, false, true))
							continue;
						if (action.kind == Bunny::CommandListActionKind::SetShaderResource &&
						    action.target.stage == Bunny::CommandListShaderStage::Pixel) {
							setSlot(action.target.slot, action.resource, false, action.preserveSrvOnNull);
						}
					}
				}
			}
		}
		if (recorded)
			MarkChanged();
		DX12_LOG_FLUSH("DX12CustomShaderDiag",
			"event=element_deferred section=%S depth=%d recorded=%d spec=%d",
			commandList.section.c_str(), depth, recorded ? 1 : 0, spec ? 1 : 0);
		return true;
	}

	bool RunCommandList(
		const Bunny::CommandListConfig &commandList, int depth, bool includePost,
		const DX12TextureOverrideMatch *thisMatch, bool postOnly = false,
		bool skipCompiledPlanCheck = false)
	{
		DX12_PROF_STAGE_SCOPE(DrawModRunCommandList);
		if (!postOnly && DX12ProfilingHud::IsEnabled()) {
			if (Bunny::IsCustomShaderName(commandList.section))
				DX12ProfilingHud::AddModOpCustomShader();
			else
				DX12ProfilingHud::AddModOpCommandList();
		}
		DX12CommandListProfileScope commandListProfile(commandList.section, postOnly);
		if (commandList.frameLimit) {
			observedDynamicCommandState = true;
			if (!mExecuteCommands || !commandList.frameLimit->Enter()) {
				mVm.computeDispatchSucceeded = false;
				return true;
			}
		}
		const bool isCustomShaderSection =
			Bunny::DX12CustomShaderElementParser::IsCustomShaderSectionName(commandList.section);
		std::shared_ptr<const DX12CustomShaderElementMap> elemSnapshot;
		const Bunny::DX12CustomShaderElementSpec *customSpec = nullptr;
		if (isCustomShaderSection) {
			elemSnapshot = gCustomShaderElementSnapshot.load(std::memory_order_acquire);
			if (elemSnapshot) {
				const auto elemFound = elemSnapshot->find(commandList.section);
				if (elemFound != elemSnapshot->end())
					customSpec = &elemFound->second;
			}
		}
		bool computeCompleted = true;
		if (isCustomShaderSection &&
			RunCustomCompute(commandList, includePost, &computeCompleted, depth, customSpec, true))
			return computeCompleted;
		if (customSpec && mReplacement && mExecuteCommands && mExecuteDrawActions &&
			RecordInlineGraphicsElement(commandList, *customSpec))
			return true;
		const CallerGraphicsScope graphicsScope(
			mCallerGraphicsStates, mDynamicBlendFactor, mDynamicBlendFactorMask, customSpec);
#if DX12_TIMING_BUILD
		static thread_local LONG nextProfileLog = 0;
		const LONG present = DX12RuntimeState::GetPresentCount();
		if (present >= nextProfileLog && mVm.call.PixelShaderHash &&
			(DX12DiagProf::Enabled() || DX12DiagLog::DebugEnabled()) &&
			std::any_of(commandList.actions.begin(), commandList.actions.end(), [](const auto &action) {
				return action.kind == Bunny::CommandListActionKind::SetShaderResource &&
					action.target.stage == Bunny::CommandListShaderStage::Pixel;
			})) {
			nextProfileLog = present + 120;
			DX12_LOG("DX12TextureSlotProfile",
				"section=%S,present=%ld,ps=%016llx,drawType=%u,firstIndex=%u,indexCount=%u",
				commandList.section.c_str(), present, static_cast<unsigned long long>(mVm.call.PixelShaderHash),
				static_cast<unsigned>(mVm.call.type), mVm.call.FirstIndex, mVm.call.IndexCount);
		}
#endif
		if (customSpec && !customSpec->callerGraphics && !customSpec->inlineGraphics &&
			customSpec->hasStage[0] && customSpec->hasStage[4]) {
			bool fallthroughInline = false;
			const bool elemCompleted = RunRegisteredCustomShaderElement(
				commandList, depth, thisMatch, fallthroughInline, customSpec);
			if (!fallthroughInline)
				return elemCompleted;
		}
		// The config address identifies the immutable actions in this generation.
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		const DX12CompiledCommandListPlan *cachedCompiledPlan = nullptr;
		const DX12InterpretedTextureActionsPlan *actionPlan = nullptr;
		bool cachedPreEffect = true;
		bool cachedPostEffect = true;
		if (snapshot) {
			static constexpr size_t kSlots = 64;
			static thread_local std::array<TlsRunListPlans, kSlots> tlsRunPlans{};
			const uintptr_t p = reinterpret_cast<uintptr_t>(&commandList);
			auto &slot = tlsRunPlans[((p >> 4) ^ (p >> 11)) & (kSlots - 1)];
			if (slot.reloadGen == mReloadGeneration && slot.snap == snapshot.get() && slot.cfg == &commandList) {
				cachedCompiledPlan = slot.compiledPlan;
				actionPlan = slot.actionPlan;
				cachedPreEffect = slot.preEffect;
				cachedPostEffect = slot.postEffect;
			} else {
				if (!snapshot->compiledCommandListPlans.empty()) {
					const auto cIt = snapshot->compiledCommandListPlans.find(commandList.section);
					if (cIt != snapshot->compiledCommandListPlans.end())
						cachedCompiledPlan = cIt->second.get();
				}
				const auto plan = snapshot->commandListActionPlans.find(&commandList);
				if (plan != snapshot->commandListActionPlans.end())
					actionPlan = &plan->second;
				if (cachedCompiledPlan) {
					cachedPreEffect = CommandListRuntimeEffectLocked(snapshot.get(), commandList.section, false);
					cachedPostEffect = CommandListRuntimeEffectLocked(snapshot.get(), commandList.section, true);
				}
				slot = { mReloadGeneration, snapshot.get(), &commandList, cachedCompiledPlan, actionPlan, cachedPreEffect, cachedPostEffect };
			}
		}
		if (mReplacement && !postOnly && !skipCompiledPlanCheck && cachedCompiledPlan &&
			(includePost ? (cachedPreEffect || cachedPostEffect) : cachedPreEffect)) {
			if (!EnterCommandList(commandList.section))
				return true;
			bool planCompleted = true;
			if (includePost) {
				if (cachedPreEffect)
					planCompleted = ExecuteCompiledCommandListPlan(*cachedCompiledPlan, depth, false, false);
				if (planCompleted && cachedPostEffect)
					planCompleted = ExecuteCompiledCommandListPlan(*cachedCompiledPlan, depth, true, true);
			} else {
				planCompleted = ExecuteCompiledCommandListPlan(*cachedCompiledPlan, depth, false, false);
			}
			LeaveCommandList();
			return planCompleted;
		}
		if (!EnterCommandList(commandList.section))
			return true;
		if (postOnly && actionPlan && !actionPlan->hasPostEligibleActions) {
			LeaveCommandList();
			return true;
		}
		if (!mDescriptorTextureOverrideCachePrebuilt && (!actionPlan || actionPlan->hasDescriptorChecks)) {
			CollectDescriptorCheckTargetsFromActions(commandList.actions);
			if (!mDescriptorTargetScratch.empty())
				PrimeDescriptorTextureOverrideCacheForTargets(&mDescriptorTargetScratch);
		}
		const bool captureChildLocals = !postOnly && !includePost && mCurrentChildLocalsCapture != nullptr;
		const std::unordered_map<std::wstring, double> *seedChildLocals = nullptr;
		if (postOnly && mCurrentChildLocalsSeed) {
			if (const auto cit = mCurrentChildLocalsSeed->find(commandList.section); cit != mCurrentChildLocalsSeed->end())
				seedChildLocals = &cit->second;
		}
		CommandVmRunScope vmScope(&mVm, includePost, mReloadGeneration, captureChildLocals);
		if (seedChildLocals) {
			mVm.PushLocalScope();
			if (!mVm.branches.empty() && mVm.branches.back().section)
				++mVm.branches.back().localLayers;
			mVm.SeedTopLocalScope(*seedChildLocals);
		}
		bool completed = true;
		if (includePost && !postOnly) {
			// Explicit post call (e.g. post run = CommandListChild): run pre then post of child;
			// an abort in child pre skips child post and propagates to caller.
			completed = RunCommandListActionPass(commandList, actionPlan, depth, false, thisMatch, false);
			if (completed && (!actionPlan || actionPlan->hasPostEligibleActions)) {
				mVm.UnwindBranches(vmScope.bodyBranchDepth);
				completed = RunCommandListActionPass(commandList, actionPlan, depth, true, thisMatch, true);
			}
		} else {
			completed = RunCommandListActionPass(commandList, actionPlan, depth, includePost, thisMatch, postOnly);
		}
		if (captureChildLocals && !mVm.localScopes.empty() && !mVm.localScopes.back().empty())
			(*mCurrentChildLocalsCapture)[commandList.section] = mVm.localScopes.back();
		LeaveCommandList();
		return completed;
	}

	bool RunActions(
		const std::vector<Bunny::CommandListAction> &actions, int depth, bool includePost,
		const DX12TextureOverrideMatch *thisMatch,
		const DX12InterpretedTextureActionsPlan *plan = nullptr,
		bool postOnly = false,
		const std::unordered_map<std::wstring, double> *seedLocals = nullptr,
		std::unordered_map<std::wstring, double> *outSavedLocals = nullptr)
	{
		if (depth > static_cast<int>(Bunny::MaxCommandListDepth))
			return true;

		if (!mDescriptorTextureOverrideCachePrebuilt && (!plan || plan->hasDescriptorChecks)) {
			CollectDescriptorCheckTargetsFromActions(actions);
			if (!mDescriptorTargetScratch.empty())
				PrimeDescriptorTextureOverrideCacheForTargets(&mDescriptorTargetScratch);
		}
		const bool needsEagerLocals = (seedLocals && !seedLocals->empty()) || outSavedLocals != nullptr;
		CommandVmRunScope vmScope(&mVm, includePost && !postOnly, mReloadGeneration, needsEagerLocals);
		const size_t baseLocalDepth = mVm.localScopes.size();
		if (seedLocals && !seedLocals->empty() && !mVm.localScopes.empty())
			mVm.SeedTopLocalScope(*seedLocals);
		auto captureBranchLocals = [&]() {
			if (!outSavedLocals || postOnly || mVm.localScopes.size() <= baseLocalDepth)
				return;
			for (size_t d = baseLocalDepth; d < mVm.localScopes.size(); ++d) {
				for (const auto &[k, v] : mVm.localScopes[d])
					(*outSavedLocals)[k] = v;
			}
		};
		const size_t *inactiveBranchTargets = !postOnly && plan && plan->inactiveBranchTargets.size() == actions.size() ?
			plan->inactiveBranchTargets.data() : nullptr;
		const bool profileCommands = DX12ProfilingHud::IsCommandProfilingActive();
		size_t skippedActions = 0;
		bool completed = true;
		for (size_t index = 0; index < actions.size(); ++index) {
			const Bunny::CommandListAction &action = actions[index];
			if (!ShouldRunActionInPass(action, postOnly))
				continue;
			LARGE_INTEGER cmdStart{};
			if (profileCommands)
				QueryPerformanceCounter(&cmdStart);
			if (outSavedLocals && !postOnly && action.kind == Bunny::CommandListActionKind::ControlFlow)
				captureBranchLocals();
			if (!postOnly && mRecordIndependentCacheDeps && action.kind == Bunny::CommandListActionKind::ControlFlow)
				RecordIndependentCacheControlFlow(action, plan, index);
			const bool vmHandled = (!postOnly && ApplyRecordingCondition(plan, index, action.iniNamespace)) ||
				(!postOnly && ApplyPreparedAssignment(plan, index, action.iniNamespace)) ||
				(!postOnly && ApplyPreparedParameter(plan, index, action)) ||
				ApplyVmAction(action, includePost, postOnly);
			mAllowNullIdentityInCurrentExpr = false;
			if (vmHandled) {
				if (profileCommands) {
					const std::wstring_view secLabel =
						action.iniNamespace.empty() ? DX12CommandListProfileScope::CurrentSection() : std::wstring_view(action.iniNamespace);
					if (!action.rawLine.empty()) {
						DX12ProfilingHud::RecordCommandSample(secLabel, action.rawLine,
							DX12ProfilingHud::ElapsedUs(cmdStart), postOnly);
					} else if (!action.value.empty()) {
						const std::wstring line = action.key + L" = " + action.value;
						DX12ProfilingHud::RecordCommandSample(secLabel, line,
							DX12ProfilingHud::ElapsedUs(cmdStart), postOnly);
					} else {
						DX12ProfilingHud::RecordCommandSample(secLabel, action.key,
							DX12ProfilingHud::ElapsedUs(cmdStart), postOnly);
					}
				}
				// The VM has already recorded this branch's state. Nested actions
				// inside a false branch have no effects before its next delimiter.
				if (inactiveBranchTargets && action.kind == Bunny::CommandListActionKind::ControlFlow &&
						!mVm.Active() && inactiveBranchTargets[index] > index) {
					skippedActions += inactiveBranchTargets[index] - index - 1;
					index = inactiveBranchTargets[index] - 1;
				}
				continue;
			}
			if (!mVm.Active())
				continue;
			bool ok = true;
			if (action.kind == Bunny::CommandListActionKind::Run) {
				if (mExecuteCommands) {
					if (const auto *config = ResolveRunTarget(action, postOnly ? nullptr : plan, index)) {
						const bool explicitChild = action.phase != Bunny::CommandListActionPhase::Default;
						const bool childIncludePost = explicitChild ? true : includePost;
						const bool childPostOnly = explicitChild ? false : postOnly;
						ok = RunLinkedDrawList(action, *config, depth + 1, childIncludePost, thisMatch, childPostOnly);
					}
				}
			} else {
				ok = ApplyDrawAction(action, depth, includePost, thisMatch, postOnly ? nullptr : plan, index, postOnly);
			}
			if (profileCommands) {
				const std::wstring_view secLabel =
					action.iniNamespace.empty() ? DX12CommandListProfileScope::CurrentSection() : std::wstring_view(action.iniNamespace);
				if (!action.rawLine.empty()) {
					DX12ProfilingHud::RecordCommandSample(secLabel, action.rawLine,
						DX12ProfilingHud::ElapsedUs(cmdStart), postOnly);
				} else if (!action.value.empty()) {
					const std::wstring line = action.key + L" = " + action.value;
					DX12ProfilingHud::RecordCommandSample(secLabel, line,
						DX12ProfilingHud::ElapsedUs(cmdStart), postOnly);
				} else {
					DX12ProfilingHud::RecordCommandSample(secLabel, action.key,
						DX12ProfilingHud::ElapsedUs(cmdStart), postOnly);
				}
			}
			if (!ok) {
				completed = false;
				break;
			}
		}
		if (outSavedLocals && !postOnly && baseLocalDepth > 0 && baseLocalDepth <= mVm.localScopes.size()) {
			for (size_t d = baseLocalDepth - 1; d < mVm.localScopes.size(); ++d) {
				for (const auto &[k, v] : mVm.localScopes[d])
					(*outSavedLocals)[k] = v;
			}
		}
		DX12_PROF_ADD_ITEMS("Rm.DrawModSkippedInactiveActions", skippedActions);
		return completed;
	}

	__declspec(noinline) bool ApplyDrawAction(const Bunny::CommandListAction &action, int depth, bool includePost,
		const DX12TextureOverrideMatch *thisMatch, const DX12InterpretedTextureActionsPlan *plan = nullptr, size_t index = 0,
		bool postOnly = false)
	{
		const bool executeActions = mReplacement && (mExecuteCommands || mExecuteDrawActions);
		switch (action.kind) {
		case Bunny::CommandListActionKind::HandlingAbort:
			observedDynamicCommandState = true;
			return false;
		case Bunny::CommandListActionKind::Run: {
			if (!mExecuteCommands)
				break;
			const auto *config = ResolveRunTarget(action, plan, index);
			if (config) {
				const bool explicitChild = action.phase != Bunny::CommandListActionPhase::Default;
				const bool childIncludePost = explicitChild ? true : includePost;
				const bool childPostOnly = explicitChild ? false : postOnly;
				if (!RunLinkedDrawList(action, *config, depth + 1, childIncludePost, thisMatch, childPostOnly))
					return false;
			}
			break;
		}
		case Bunny::CommandListActionKind::CheckTextureOverride: {
			if (!mReplacement || !mExecuteCommands)
				break;
			const bool explicitBoth = action.phase != Bunny::CommandListActionPhase::Default;
			if (!RunCheckTextureOverrideAction(action, depth, includePost, explicitBoth))
				return false;
			break;
		}
		case Bunny::CommandListActionKind::HandlingSkip:
			if (executeActions)
				SetSkip();
			break;
		case Bunny::CommandListActionKind::SetIndexBuffer:
			if (mReplacement) {
				const bool noViewCache = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
				if (action.bufferRegion) {
					ApplyIaRegionBinding(action, std::nullopt);
				} else if (action.sourceTarget) {
					ApplyIaSourceTargetBinding(action, std::nullopt);
				} else if (action.poolReference) {
					std::wstring slotName;
					if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
							mVm, mReloadGeneration, false, false, slotName)) {
						const std::wstring resolvedSlot = gResourceAliases.HasAny() ? gResourceAliases.Resolve(slotName) : slotName;
						if (noViewCache && !resolvedSlot.empty())
							DX12InvalidateLoadedResourceViews(resolvedSlot);
						const bool isNull = MigotoIniCommandListUtils::EqualsI(resolvedSlot, L"null") ||
							(action.preserveIaOnNull && !DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedSlot, mComputeSession.get()));
						if (!action.preserveIaOnNull || !isNull)
							AppendResourceViews(slotName, std::vector<DX12CompiledVertexResourceBinding>());
					}
				} else {
					const std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
					const std::wstring resolvedRes = ResolveLocalResourceAlias(stripped);
					if (noViewCache && !resolvedRes.empty())
						DX12InvalidateLoadedResourceViews(resolvedRes);
					const bool isNullRes = MigotoIniCommandListUtils::EqualsI(resolvedRes, L"null");
					const bool exists = isNullRes || DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedRes, mComputeSession.get());
					if (!exists && !resolvedRes.empty()) {
						static std::mutex sWarnMutex;
						static std::unordered_set<std::wstring> sWarnedMissingIb;
						std::lock_guard warnLock(sWarnMutex);
						if (sWarnedMissingIb.insert(resolvedRes).second) {
							DX12_LOG("DX12IaBinding", "status=missing_index_buffer,resource=%S,raw=%S",
								resolvedRes.c_str(), action.resource.c_str());
						}
					}
					const bool skipNull = action.preserveIaOnNull && (isNullRes || !exists);
					if (!skipNull)
						AppendResourceViews(stripped, std::vector<DX12CompiledVertexResourceBinding>());
				}
			}
			break;
		case Bunny::CommandListActionKind::SetVertexBuffer:
			if (mReplacement) {
				const bool noViewCache = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
				uint32_t vbSlot = action.target.slot;
				if (action.target.IsDynamicSlot() &&
				    !DX12ResolveDynamicSlot(mVm, action.target, action.iniNamespace, &vbSlot))
					break;
				if (action.bufferRegion) {
					ApplyIaRegionBinding(action, vbSlot);
				} else if (action.sourceTarget) {
					ApplyIaSourceTargetBinding(action, vbSlot);
				} else if (action.poolReference) {
					std::wstring slotName;
					if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
							mVm, mReloadGeneration, false, false, slotName)) {
						const std::wstring resolvedSlot = gResourceAliases.HasAny() ? gResourceAliases.Resolve(slotName) : slotName;
						if (noViewCache && !resolvedSlot.empty())
							DX12InvalidateLoadedResourceViews(resolvedSlot);
						const bool isNull = MigotoIniCommandListUtils::EqualsI(resolvedSlot, L"null") ||
							(action.preserveIaOnNull && !DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedSlot, mComputeSession.get()));
						if (!action.preserveIaOnNull || !isNull)
							AppendResourceViews(L"", std::vector<DX12CompiledVertexResourceBinding>{{ vbSlot, slotName }});
					}
				} else {
					const std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
					const std::wstring resolvedRes = ResolveLocalResourceAlias(stripped);
					if (noViewCache && !resolvedRes.empty())
						DX12InvalidateLoadedResourceViews(resolvedRes);
					const bool skipNull = action.preserveIaOnNull &&
						(MigotoIniCommandListUtils::EqualsI(resolvedRes, L"null") ||
						 !DX12NamedBufferReferenceExists(mDevice, mCommandList, resolvedRes, mComputeSession.get()));
					if (!skipNull) {
						AppendResourceViews(
							L"", std::vector<DX12CompiledVertexResourceBinding>{
								{ vbSlot, stripped }});
					}
				}
			}
			break;
		case Bunny::CommandListActionKind::SetShaderResource:
		case Bunny::CommandListActionKind::SetConstantBuffer:
		case Bunny::CommandListActionKind::SetUnorderedAccessView:
			ApplyDescriptorTargetAction(action);
			break;
		case Bunny::CommandListActionKind::SetRenderTarget:
			ApplySetRenderTargetAction(action);
			break;
		case Bunny::CommandListActionKind::SetDepthStencil:
			ApplySetDepthStencilAction(action);
			break;
		case Bunny::CommandListActionKind::SetStreamOutput:
			ApplySetStreamOutputAction(action);
			break;
		case Bunny::CommandListActionKind::SetThisResource:
			if (mReplacement)
				ApplySetThisResourceAction(action, thisMatch);
			break;
		case Bunny::CommandListActionKind::ResourceAssignment:
			ApplyPlannedResourceAssignment(action, plan, index);
			break;
		case Bunny::CommandListActionKind::DrawAutoStreamOut:
			if (executeActions)
				AppendDrawAuto();
			break;
		case Bunny::CommandListActionKind::Draw:
		case Bunny::CommandListActionKind::DrawIndexed:
		case Bunny::CommandListActionKind::DrawAuto:
		case Bunny::CommandListActionKind::DrawIndexedAuto:
		case Bunny::CommandListActionKind::DrawIndexedInstancedAuto:
		case Bunny::CommandListActionKind::DrawFromCaller:
		case Bunny::CommandListActionKind::DrawIndexedFromCaller:
			if (executeActions)
				AppendDraw(action);
			break;
		case Bunny::CommandListActionKind::DrawInstancedIndirect:
		case Bunny::CommandListActionKind::DrawIndexedInstancedIndirect:
			if (executeActions)
				AppendIndirectDraw(action);
			break;
		case Bunny::CommandListActionKind::GpuDrawGate:
			if (executeActions)
				ApplyGpuDrawGate(action);
			break;
		case Bunny::CommandListActionKind::Dispatch:
			if (executeActions) {
				const Bunny::DX12CustomShaderElementSpec *activeCs = ActiveCustomComputeSpec();
				if (activeCs) {
					const bool ok = DispatchCustomShaderAction(*activeCs, action, mVm, mReloadGeneration);
					mVm.computeDispatchSucceeded = ok;
					observedDynamicCommandState = true;
					if (ok)
						MarkChanged();
				} else {
					AppendDispatch(action);
				}
			}
			break;
		case Bunny::CommandListActionKind::DispatchIndirect:
			if (executeActions) {
				const Bunny::DX12CustomShaderElementSpec *activeCs = ActiveCustomComputeSpec();
				if (activeCs) {
					const bool ok = DispatchCustomShaderAction(*activeCs, action, mVm, mReloadGeneration);
					mVm.computeDispatchSucceeded = ok;
					observedDynamicCommandState = true;
					if (ok)
						MarkChanged();
				} else {
					AppendIndirectDispatch(action);
				}
			}
			break;
		case Bunny::CommandListActionKind::SetRenderState:
			ApplyOutputNullRenderState(action);
			ApplyDynamicBlendFactorRenderState(action);
			break;
		case Bunny::CommandListActionKind::SnapshotOriginalTextures:
			if (mReplacement && mExecuteCommands)
				SnapshotOriginalTextures();
			break;
		case Bunny::CommandListActionKind::RestoreOriginalTextures:
			if (mReplacement && mExecuteCommands)
				RestoreOriginalTextures();
			break;
		case Bunny::CommandListActionKind::MatchTextures:
			if (mReplacement && mExecuteCommands)
				ApplyMatchTexturesAction(action);
			break;
		case Bunny::CommandListActionKind::ControlFlow:
		case Bunny::CommandListActionKind::VariableAssignment:
		case Bunny::CommandListActionKind::PostVariableAssignment:
		case Bunny::CommandListActionKind::LocalVariableAssignment:
		case Bunny::CommandListActionKind::SetShader:
		case Bunny::CommandListActionKind::SetShaderConstant:
		case Bunny::CommandListActionKind::SetCommandListProxy:
		case Bunny::CommandListActionKind::SetFilterReference:
		case Bunny::CommandListActionKind::DrawOverlay:
		case Bunny::CommandListActionKind::UpscalingSwitchBb:
			break;
		}
		return true;
	}

	bool ApplyRecordingCondition(const DX12InterpretedTextureActionsPlan *plan, size_t index,
		std::wstring_view iniNamespace)
	{
		if (!plan || plan->conditions.empty() || !plan->conditions[index])
			return false;
		DX12_PROF_STAGE_SCOPE(ModVmEvaluateBranch);
		const auto &action = plan->conditions[index];
		action->Apply(mVm, iniNamespace, true);
		observedDynamicCommandState = true;
		return true;
	}

	bool ApplyPreparedAssignment(const DX12InterpretedTextureActionsPlan *plan, size_t index,
		std::wstring_view iniNamespace)
	{
		if (!plan || plan->assignments.empty() || !plan->assignments[index])
			return false;
		observedDynamicCommandState = true;
		if (mVm.Active()) {
			DX12_PROF_STAGE_SCOPE(ModVmAssignVariable);
			const auto &assign = *plan->assignments[index];
			if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked) {
				const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
				if (!ft || ft->revision != mIndependentCacheDeps.fastRevision) {
					BlockIndependentCache();
					assign.Apply(mVm, iniNamespace);
					return true;
				}
				const auto ctx = mVm.Context(iniNamespace);
				size_t copySrcIdx = MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved;
				bool rhsIsGlobal = false;
				if (!assign.literal) {
					const std::wstring *rhsQual = assign.rhsQualifiedName.empty() ? nullptr : &assign.rhsQualifiedName;
					if (!MigotoCommandVmUtils::FindLocal(ctx, assign.rhsName, rhsQual)) {
						const size_t rhsIdx = MigotoCommandVmUtils::ResolveFastSlot(
							*ft, assign.rhsName, iniNamespace, rhsQual, assign.rhsSlotCache);
						if (rhsIdx >= ft->count) {
							BlockIndependentCache();
							assign.Apply(mVm, iniNamespace);
							return true;
						}
						rhsIsGlobal = true;
						copySrcIdx = rhsIdx;
					}
				}
				const std::wstring *lhsQual = assign.qualifiedName.empty() ? nullptr : &assign.qualifiedName;
				if (MigotoCommandVmUtils::FindLocal(ctx, assign.name, lhsQual)) {
					if (rhsIsGlobal)
						RecordIndependentGlobalReadSlot(copySrcIdx, ft->values[copySrcIdx].load(std::memory_order_relaxed));
					assign.Apply(mVm, iniNamespace);
					return true;
				}
				const size_t lhsIdx = MigotoCommandVmUtils::ResolveFastSlot(
					*ft, assign.name, iniNamespace, lhsQual, assign.lhsSlotCache);
				if (lhsIdx >= ft->count || (ft->flags[lhsIdx] & MigotoCommandVmUtils::FastGlobalTable::kLocked)) {
					BlockIndependentCache();
					assign.Apply(mVm, iniNamespace);
					return true;
				}
				const bool canRecordCopy = rhsIsGlobal &&
					!(ft->flags[lhsIdx] & MigotoCommandVmUtils::FastGlobalTable::kPersistent) &&
					!IsGlobalSlotWrittenInDraw(copySrcIdx);
				if (rhsIsGlobal && !canRecordCopy)
					RecordIndependentGlobalReadSlot(copySrcIdx, ft->values[copySrcIdx].load(std::memory_order_relaxed));
				const double oldVal = ft->values[lhsIdx].load(std::memory_order_relaxed);
				assign.Apply(mVm, iniNamespace);
				const auto *ftAfter = MigotoCommandVmUtils::GetThreadFastTable();
				if (!ftAfter || ftAfter->revision != mIndependentCacheDeps.fastRevision) {
					BlockIndependentCache();
					return true;
				}
				if (canRecordCopy) {
					const double copiedVal = ftAfter->values[lhsIdx].load(std::memory_order_relaxed);
					RecordIndependentGlobalCopyWrite(lhsIdx, copySrcIdx, copiedVal);
					return true;
				}
				const double newVal = ftAfter->values[lhsIdx].load(std::memory_order_relaxed);
				if ((ftAfter->flags[lhsIdx] & MigotoCommandVmUtils::FastGlobalTable::kPersistent) && oldVal != newVal) {
					BlockIndependentCache();
					return true;
				}
				RecordIndependentGlobalWriteSlot(lhsIdx, newVal);
				return true;
			}
			assign.Apply(mVm, iniNamespace);
		}
		return true;
	}

	bool ApplyPreparedParameter(const DX12InterpretedTextureActionsPlan *plan, size_t index,
		const Bunny::CommandListAction &action)
	{
		if (!plan || plan->parameters.empty() || !plan->parameters[index])
			return false;
		observedDynamicCommandState = true;
		if (!mVm.Active())
			return true;
		const auto &param = *plan->parameters[index];
		if (!mRecordIndependentCacheDeps || mIndependentCacheDeps.blocked) {
			param.Assign(mVm, action);
			return true;
		}
		const auto ctx = mVm.Context(action.iniNamespace);
		if (mVm.localIniParams || param.destinationOffset / 4 >= 512 ||
			MigotoCommandVmUtils::IsLockedGlobal(ctx, param.key)) {
			BlockIndependentCache();
			param.Assign(mVm, action);
			return true;
		}
		if (param.literal) {
			const float writtenFloat = *param.literal;
			const unsigned off = static_cast<unsigned>(param.destinationOffset);
			if (!MigotoCommandVmUtils::SetIniParamFast(off, writtenFloat))
				MigotoCommandVmUtils::SetScopedGlobal(ctx, param.key, writtenFloat);
			RecordIndependentShaderConstantWrite(param.key, writtenFloat, off);
			return true;
		}
		if (!param.sourceOffset && !param.variable.empty()) {
			const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
			if (!ft || ft->revision != mIndependentCacheDeps.fastRevision) {
				BlockIndependentCache();
				param.Assign(mVm, action);
				return true;
			}
			const std::wstring *qualPtr = param.qualifiedVariable.empty() ? nullptr : &param.qualifiedVariable;
			float writtenFloat = 0.0f;
			if (const auto *local = MigotoCommandVmUtils::FindLocal(ctx, param.variable, qualPtr)) {
				writtenFloat = static_cast<float>(*local);
			} else {
				const size_t slot = MigotoCommandVmUtils::ResolveFastSlot(
					*ft, param.variable, action.iniNamespace, qualPtr, param.variableSlotCache);
				if (slot >= ft->count) {
					BlockIndependentCache();
					param.Assign(mVm, action);
					return true;
				}
				const double val = ft->values[slot].load(std::memory_order_relaxed);
				RecordIndependentGlobalReadSlot(slot, val);
				writtenFloat = static_cast<float>(val);
			}
			const unsigned off = static_cast<unsigned>(param.destinationOffset);
			if (!MigotoCommandVmUtils::SetIniParamFast(off, writtenFloat))
				MigotoCommandVmUtils::SetScopedGlobal(ctx, param.key, writtenFloat);
			RecordIndependentShaderConstantWrite(param.key, writtenFloat, off);
			return true;
		}
		if (!ScanIndependentCacheExpr(action.value, action.iniNamespace)) {
			BlockIndependentCache();
			param.Assign(mVm, action);
			return true;
		}
		MigotoCommandVmUtils::ExpressionParser parser(action.value, ctx);
		const float writtenFloat = action.value.empty() ? 0.0f : parser.Parse();
		if (parser.RejectedPoolOperand()) {
			BlockIndependentCache();
			return true;
		}
		if (parser.BoundPools())
			BlockIndependentCache();
		const unsigned off = static_cast<unsigned>(param.destinationOffset);
		if (parser.BoundPools() || !MigotoCommandVmUtils::SetIniParamFast(off, writtenFloat))
			MigotoCommandVmUtils::SetScopedGlobal(ctx, param.key, writtenFloat, false, parser.BoundPools());
		if (!mIndependentCacheDeps.blocked)
			RecordIndependentShaderConstantWrite(param.key, writtenFloat, off);
		return true;
	}

	void ApplyOutputNullRenderState(const Bunny::CommandListAction &action)
	{
		if (!MigotoIniCommandListUtils::EqualsI(action.value, L"null"))
			return;
		const auto &k = action.key;
		uint32_t bit = 0;
		if (k == L"od")
			bit = 1u << 8;
		else if (k.size() == 2 && k[0] == L'o' && k[1] >= L'0' && k[1] <= L'7')
			bit = 1u << static_cast<uint32_t>(k[1] - L'0');
		else
			return;
		observedDynamicCommandState = true;
		mNullOutputMask |= bit;
		if (mNullOutputMask == 0x1FFu || (bit == 1u && mNullOutputMask)) {
			mUnbindRenderTargets = true;
			MarkChanged();
		}
	}

	void ApplyDynamicBlendFactorRenderState(const Bunny::CommandListAction &action)
	{
		const auto &k = action.key;
		if (!k.starts_with(L"blend_factor[") || k.size() != 15 || k[14] != L']' ||
			k[13] < L'0' || k[13] > L'3')
			return;
		using Parser = MigotoCommandVmUtils::ExpressionParser;
		Parser parser(action.value, mVm.Context(action.iniNamespace), Parser::Mode::Validated);
		const double value = parser.Parse();
		if (!parser.ok || !std::isfinite(value))
			return;
		const unsigned component = static_cast<unsigned>(k[13] - L'0');
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked) {
			ScanIndependentCacheExpr(action.value, action.iniNamespace);
			mAllowNullIdentityInCurrentExpr = false;
		}
		mDynamicBlendFactor[component] = static_cast<float>(value);
		mDynamicBlendFactorMask |= 1u << component;
		observedDynamicCommandState = true;
	}

	bool RunMatchedTextureOverrides(
		const std::vector<DX12TextureOverrideMatch> &matches,
		int depth,
		bool includePost,
		bool explicitPostBoth)
	{
		if (matches.empty())
			return true;
		if (explicitPostBoth) {
			BoolScope suppressQueue(&mSuppressQueuedTextureOverridePost, true);
			std::vector<std::unordered_map<std::wstring, double>> perMatchLocals(matches.size());
			for (size_t mi = 0; mi < matches.size(); ++mi) {
				if (!RunTextureOverride(matches[mi], depth + 1, false, false, nullptr, &perMatchLocals[mi]))
					return false;
			}
			for (size_t mi = 0; mi < matches.size(); ++mi) {
				if (!RunTextureOverride(matches[mi], depth + 1, true, true, &perMatchLocals[mi], nullptr))
					return false;
			}
			return true;
		}
		for (const auto &match : matches) {
			if (!RunTextureOverride(match, depth + 1, includePost, includePost))
				return false;
		}
		return true;
	}

	bool RunCheckTextureOverrideForNamedResource(
		const std::wstring &rawName,
		int depth,
		bool includePost,
		bool explicitPostBoth)
	{
		const std::wstring stripped = ResolveLocalResourceAlias(
			Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(rawName));
		if (stripped.empty() || MigotoIniCommandListUtils::EqualsI(stripped, L"null"))
			return true;
		const std::wstring resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(stripped) : stripped;
		Microsoft::WRL::ComPtr<ID3D12Resource> targetRes;
		DX12DescriptorSummary summary{};
		const DX12DescriptorSummary *summaryPtr = nullptr;
		uint32_t hash = 0;
		std::shared_ptr<const DX12TextureView> texView;
		if (DX12DrawTextureCaptureUtils::ReadNamedView(mDevice, mCommandList, mComputeSession.get(), resolved, texView) ==
			DX12NamedTextureResult::Resolved && texView && texView->resource) {
			targetRes = texView->resource;
			summary.resource = targetRes.Get();
			summary.hasResourceDesc = true;
			summary.resourceDesc = targetRes->GetDesc();
			summary.viewFormat = static_cast<UINT>(texView->desc.Format);
			summaryPtr = &summary;
		} else {
			DX12ComputeBufferSnapshot bufSnap;
			if (DX12LookupNamedBufferSnapshot(mDevice, mCommandList, resolved, mComputeSession.get(), bufSnap) &&
				bufSnap.resource) {
				targetRes = bufSnap.resource;
				summary.resource = targetRes.Get();
				summary.hasResourceDesc = true;
				summary.resourceDesc = targetRes->GetDesc();
				summary.viewFormat = static_cast<UINT>(bufSnap.format);
				summary.structureByteStride = bufSnap.structureStride ? bufSnap.structureStride : bufSnap.stride;
				summary.bufferViewOffset = bufSnap.resourceOffset;
				summary.bufferViewBytes = bufSnap.byteWidth;
				summaryPtr = &summary;
			}
			if (!targetRes) {
				if (const auto loaded = EnsureLoadedResourceForPreSkin(mDevice, resolved); loaded && loaded->resource) {
					targetRes = loaded->uavResource ? loaded->uavResource : loaded->resource;
					summary.resource = targetRes.Get();
					summary.hasResourceDesc = true;
					summary.resourceDesc = targetRes->GetDesc();
					summary.viewFormat = static_cast<UINT>(loaded->format);
					summary.structureByteStride = loaded->structureStride ? loaded->structureStride : loaded->stride;
					summaryPtr = &summary;
				}
			}
		}
		if (!targetRes)
			return true;
		if (summary.hasResourceDesc && summary.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
			const UINT64 queryBytes = summary.bufferViewBytes ? summary.bufferViewBytes : summary.resourceDesc.Width;
			const D3D12_GPU_VIRTUAL_ADDRESS va = targetRes->GetGPUVirtualAddress() + summary.bufferViewOffset;
			DX12BufferResourceSummary bufSummary{};
			if (va && DX12ResolveBufferResourceByGpuVa(va,
					static_cast<UINT>((std::min)(queryBytes, UINT64{UINT_MAX})), &bufSummary)) {
				hash = DX12HashBufferResourceView(&bufSummary, va,
					static_cast<UINT>((std::min)(queryBytes, UINT64{UINT_MAX})));
			}
		}
		std::vector<DX12TextureOverrideMatch> matches;
		if (!MatchTextureOverridesForResource(targetRes.Get(), summaryPtr, hash, &matches) || matches.empty())
			return true;
		return RunMatchedTextureOverrides(matches, depth, includePost, explicitPostBoth);
	}

	bool RunCheckTextureOverrideAction(
		const Bunny::CommandListAction &action,
		int depth,
		bool includePost,
		bool explicitPostBoth)
	{
		observedDynamicCommandState |= action.target.HasDynamicTarget();
		if (!mSavedCallerSrvSlots.empty())
			FlushAllSavedCallerSrvSlots();
		BlockIndependentCache();
		if (action.target.kind == Bunny::CommandListTargetKind::NamedResource) {
			return RunCheckTextureOverrideForNamedResource(action.resource, depth, includePost, explicitPostBoth);
		}
		if (action.target.kind == Bunny::CommandListTargetKind::PoolRange && action.poolReference) {
			const auto &op = action.poolReference->source;
			if (DX12IsGeneralResourcePool(op, mReloadGeneration)) {
				if (!op.rangeEnd.empty()) {
					std::vector<std::wstring> slotNames;
					if (!DX12ResolveGeneralPoolRangeNames(op, action.iniNamespace, mVm, mReloadGeneration, false, slotNames))
						return true;
					for (const std::wstring &slotName : slotNames) {
						if (!slotName.empty() && !RunCheckTextureOverrideForNamedResource(slotName, depth, includePost, explicitPostBoth))
							return false;
					}
					return true;
				}
				std::wstring slotName;
				if (DX12ResolveGeneralPoolSlotName(op, action.iniNamespace, mVm, mReloadGeneration, false, false, slotName) &&
					!slotName.empty()) {
					return RunCheckTextureOverrideForNamedResource(slotName, depth, includePost, explicitPostBoth);
				}
				return true;
			}
			std::vector<std::shared_ptr<const DX12TextureView>> views;
			if (!op.rangeEnd.empty()) {
				if (!ReadPoolRangeTextureViews(op, action.iniNamespace, views))
					return true;
			} else {
				std::shared_ptr<const DX12TextureView> single;
				if (!ReadPoolSingleTextureView(op, action.iniNamespace, single))
					return true;
				views.push_back(std::move(single));
			}
			for (const auto &v : views) {
				if (!v || !v->resource)
					continue;
				DX12DescriptorSummary summary{};
				summary.resource = v->resource.Get();
				summary.hasResourceDesc = true;
				summary.resourceDesc = v->resource->GetDesc();
				summary.viewFormat = static_cast<UINT>(v->desc.Format);
				std::vector<DX12TextureOverrideMatch> matches;
				if (!MatchTextureOverridesForResource(v->resource.Get(), &summary, 0, &matches) || matches.empty())
					continue;
				if (!RunMatchedTextureOverrides(matches, depth, includePost, explicitPostBoth))
					return false;
			}
			return true;
		}
		if (action.target.IsRange()) {
			uint32_t first = 0, count = 0;
			if (!DX12ResolveSlotRange(mVm, action.target, action.iniNamespace, &first, &count))
				return true;
			for (uint32_t i = 0; i < count; ++i) {
				Bunny::CommandListTarget slotTarget = action.target;
				slotTarget.slot = first + i;
				slotTarget.rangeStartExpression.clear();
				slotTarget.rangeEndExpression.clear();
				if (!RunCheckTextureOverrideTarget(slotTarget, depth, includePost, explicitPostBoth))
					return false;
			}
			return true;
		}
		if (action.target.IsDynamicSlot()) {
			uint32_t resolvedSlot = 0;
			if (!DX12ResolveDynamicSlot(mVm, action.target, action.iniNamespace, &resolvedSlot))
				return true;
			Bunny::CommandListTarget slotTarget = action.target;
			slotTarget.slot = resolvedSlot;
			slotTarget.slotExpression.clear();
			return RunCheckTextureOverrideTarget(slotTarget, depth, includePost, explicitPostBoth);
		}
		return RunCheckTextureOverrideTarget(action.target, depth, includePost, explicitPostBoth);
	}

	static bool IaSourceStateNeedsTransition(ID3D12Resource *resource, D3D12_RESOURCE_STATES state)
	{
		if (!resource)
			return false;
		if (state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
			state != D3D12_RESOURCE_STATE_STREAM_OUT &&
			state != D3D12_RESOURCE_STATE_COPY_DEST)
			return false;
		D3D12_HEAP_PROPERTIES hp{};
		if (SUCCEEDED(resource->GetHeapProperties(&hp, nullptr)) &&
			(hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_READBACK))
			return false;
		return true;
	}

	void RegisterIaSourceBarrier(ID3D12Resource *resource, D3D12_RESOURCE_STATES restingState,
		D3D12_RESOURCE_STATES iaState)
	{
		if (!mReplacement || !IaSourceStateNeedsTransition(resource, restingState))
			return;
		ID3D12Resource *raw = DX12WrapperRuntimeUtils::UnwrapResource(resource);
		if (!raw)
			return;
		for (auto &existing : mReplacement->uavIaBarriers) {
			if (existing.resource.Get() == raw) {
				existing.iaState |= iaState;
				return;
			}
		}
		mReplacement->uavIaBarriers.push_back(DX12ModIaReplacement::UavIaBarrier{ raw, restingState, iaState });
	}

	bool ApplyIaBufferView(D3D12_GPU_VIRTUAL_ADDRESS gpuVa, UINT64 byteWidth, UINT viewStride, DXGI_FORMAT viewFormat,
		ID3D12Resource *resource, D3D12_RESOURCE_STATES readState, std::optional<uint32_t> vbSlot)
	{
		if (!mReplacement || !gpuVa || !byteWidth)
			return false;
		if (mPendingResourceViews && !mPendingResourceViews->empty()) {
			mChanged |= ApplyPendingResourceViewsForCommandList(mDevice, mCommandList, mCurrentIaState,
				*mPendingResourceViews, mReplacement);
			mPendingResourceViews->clear();
		}
		InvalidateTargetCaches();
		PrepareForIaMutation();
		ID3D12Resource *rawRes = resource ? DX12WrapperRuntimeUtils::UnwrapResource(resource) : nullptr;
		if (!vbSlot) {
			ID3D12Resource *existingIbAlloc = nullptr;
			const auto *existingIb = IndexViewForRegion(existingIbAlloc);
			const auto fallback = (existingIb && existingIb->Format != DXGI_FORMAT_UNKNOWN) ?
				existingIb->Format :
				(mCurrentIaState.hasIndexBuffer && mCurrentIaState.indexView.Format != DXGI_FORMAT_UNKNOWN ?
					mCurrentIaState.indexView.Format :
					(viewStride == 2u ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT));
			const auto fmt = viewFormat == DXGI_FORMAT_R16_UINT || viewFormat == DXGI_FORMAT_R32_UINT ? viewFormat : fallback;
			mReplacement->indexBuffer = { gpuVa, static_cast<UINT>((std::min)(byteWidth, UINT64{UINT_MAX})), fmt };
			if (rawRes) {
				mReplacement->RetainResource(rawRes);
				RegisterIaSourceBarrier(rawRes, readState, D3D12_RESOURCE_STATE_INDEX_BUFFER);
				RememberIaAllocation(std::nullopt, L"", rawRes);
			}
			mReplacement->hasIndexBuffer = true;
			mCurrentIaState.indexView = mReplacement->indexBuffer;
			mCurrentIaState.hasIndexBuffer = true;
			MarkChanged();
			return true;
		}
		const uint32_t slot = *vbSlot;
		if (slot >= 32)
			return false;
		ID3D12Resource *existingVbAlloc = nullptr;
		const auto *existingVb = VertexViewForRegion(slot, existingVbAlloc);
		const auto *orig = FindIaVertexSlot(mCurrentIaState, slot);
		const UINT existingStride = (existingVb && existingVb->StrideInBytes) ? existingVb->StrideInBytes :
			(orig ? orig->vertexView.StrideInBytes : 0u);
		const UINT stride = viewStride ? viewStride : existingStride;
		if (!stride)
			return false;
		if (mReplacement->vertexBuffers.empty()) {
			mReplacement->vertexBufferStartSlot = slot;
			mReplacement->vertexBuffers.resize(1);
		} else if (slot < mReplacement->vertexBufferStartSlot ||
			slot >= mReplacement->vertexBufferStartSlot + mReplacement->vertexBuffers.size()) {
			const uint32_t newStart = (std::min)(mReplacement->vertexBufferStartSlot, slot);
			const uint32_t oldEnd = mReplacement->vertexBufferStartSlot + static_cast<uint32_t>(mReplacement->vertexBuffers.size()) - 1;
			const uint32_t newEnd = (std::max)(oldEnd, slot);
			if (newEnd - newStart >= 32)
				return false;
			std::vector<D3D12_VERTEX_BUFFER_VIEW> resized(newEnd - newStart + 1);
			for (size_t i = 0; i < mReplacement->vertexBuffers.size(); ++i)
				resized[mReplacement->vertexBufferStartSlot + i - newStart] = mReplacement->vertexBuffers[i];
			mReplacement->vertexBufferStartSlot = newStart;
			mReplacement->vertexBuffers.swap(resized);
		}
		D3D12_VERTEX_BUFFER_VIEW view{ gpuVa, static_cast<UINT>((std::min)(byteWidth, UINT64{UINT_MAX})), stride };
		mReplacement->vertexBuffers[slot - mReplacement->vertexBufferStartSlot] = view;
		mReplacement->nullVertexBufferMask &= ~(1u << slot);
		if (rawRes) {
			mReplacement->RetainResource(rawRes);
			RegisterIaSourceBarrier(rawRes, readState, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			RememberIaAllocation(slot, L"", rawRes);
		}
		DX12IaBufferHash *existing = nullptr;
		for (auto &vb : mCurrentIaState.vertexBuffers) {
			if (vb.slot == slot) {
				existing = &vb;
				break;
			}
		}
		if (!existing) {
			mCurrentIaState.vertexBuffers.push_back(DX12IaBufferHash{ slot });
			existing = &mCurrentIaState.vertexBuffers.back();
		}
		existing->vertexView = view;
		MarkChanged();
		return true;
	}

	bool ApplyIaBufferSnapshot(const DX12ComputeBufferSnapshot &snap, std::optional<uint32_t> vbSlot)
	{
		if (!snap.resource || !snap.byteWidth)
			return false;
		return ApplyIaBufferView(
			snap.resource->GetGPUVirtualAddress() + snap.resourceOffset,
			snap.byteWidth, snap.stride, snap.format, snap.resource.Get(), snap.readState, vbSlot);
	}

	void ApplyIaSourceTargetBinding(const Bunny::CommandListAction &action, std::optional<uint32_t> vbSlot)
	{
		if (!mReplacement || !action.sourceTarget)
			return;
		observedDynamicCommandState = true;
		Bunny::CommandListTarget src = *action.sourceTarget;
		if (src.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(mVm, src, action.iniNamespace, &dynSlot))
				return;
			src.slot = dynSlot;
			src.slotExpression.clear();
		}

		const auto unbindTarget = [&]() {
			if (action.preserveIaOnNull)
				return;
			if (!vbSlot)
				AppendResourceViews(L"null", std::vector<DX12CompiledVertexResourceBinding>());
			else
				AppendResourceViews(L"", std::vector<DX12CompiledVertexResourceBinding>{{ *vbSlot, L"null" }});
		};

		if (src.kind == Bunny::CommandListTargetKind::VertexBuffer) {
			ID3D12Resource *alloc = nullptr;
			D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			if (const auto *vb = VertexViewForRegion(src.slot, alloc, &st);
				vb && vb->BufferLocation && vb->SizeInBytes) {
				if (!alloc) {
					DX12BufferResourceSummary summary{};
					if (DX12ResolveTrackedBufferResourceByGpuVa(vb->BufferLocation, vb->SizeInBytes, &summary) && summary.resource)
						alloc = summary.resource;
				}
				if (ApplyIaBufferView(vb->BufferLocation, vb->SizeInBytes, vb->StrideInBytes, DXGI_FORMAT_UNKNOWN,
						alloc, st, vbSlot))
					return;
			}
			unbindTarget();
			return;
		}
		if (src.kind == Bunny::CommandListTargetKind::IndexBuffer) {
			ID3D12Resource *alloc = nullptr;
			D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_INDEX_BUFFER;
			if (const auto *ib = IndexViewForRegion(alloc, &st);
				ib && ib->BufferLocation && ib->SizeInBytes) {
				if (!alloc) {
					DX12BufferResourceSummary summary{};
					if (DX12ResolveTrackedBufferResourceByGpuVa(ib->BufferLocation, ib->SizeInBytes, &summary) && summary.resource)
						alloc = summary.resource;
				}
				const UINT ibStride = ib->Format == DXGI_FORMAT_R16_UINT ? 2u :
					(ib->Format == DXGI_FORMAT_R32_UINT ? 4u : 0u);
				if (ApplyIaBufferView(ib->BufferLocation, ib->SizeInBytes, ibStride, ib->Format,
						alloc, st, vbSlot))
					return;
			}
			unbindTarget();
			return;
		}
		if (src.kind == Bunny::CommandListTargetKind::StreamOutput && src.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
			if (mStreamOutputOverride.slotMask & (1u << src.slot)) {
				const auto &v = mStreamOutputOverride.views[src.slot];
				if (mStreamOutputOverride.resources[src.slot] && v.BufferLocation && v.SizeInBytes) {
					if (ApplyIaBufferView(v.BufferLocation, v.SizeInBytes, 0, DXGI_FORMAT_UNKNOWN,
							mStreamOutputOverride.resources[src.slot].Get(),
							mStreamOutputOverride.restoreStates[src.slot], vbSlot))
						return;
				}
				unbindTarget();
				return;
			}
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			if (state && state->streamOutputViews[src.slot].BufferLocation && state->streamOutputViews[src.slot].SizeInBytes) {
				const auto &v = state->streamOutputViews[src.slot];
				ID3D12Resource *alloc = nullptr;
				DX12BufferResourceSummary summary{};
				if (DX12ResolveTrackedBufferResourceByGpuVa(v.BufferLocation,
						static_cast<UINT>((std::min)(v.SizeInBytes, UINT64{UINT_MAX})), &summary) && summary.resource) {
					alloc = summary.resource;
				}
				D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_STREAM_OUT;
				if (alloc) {
					D3D12_RESOURCE_STATES tracked = st;
					bool known = false, barrierTracked = false;
					if (DX12GetResourceCurrentState(alloc, &tracked, &known, &barrierTracked) && known && barrierTracked)
						st = tracked;
				}
				if (ApplyIaBufferView(v.BufferLocation, v.SizeInBytes, 0, DXGI_FORMAT_UNKNOWN, alloc, st, vbSlot))
					return;
			}
			unbindTarget();
			return;
		}
		if (src.kind == Bunny::CommandListTargetKind::This) {
			Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
			DX12ThisTargetInfo thisInfo{};
			std::wstring alias;
			if (ResolveCurrentThisInfo(retainedThis, thisInfo, alias) && retainedThis &&
				retainedThis->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				const UINT64 w = retainedThis->GetDesc().Width;
				const UINT64 avail = thisInfo.bufferOffset < w ? (w - thisInfo.bufferOffset) : 0;
				const UINT64 bytes = thisInfo.bufferBytes ? (std::min)(avail, thisInfo.bufferBytes) : avail;
				const D3D12_RESOURCE_STATES st = thisInfo.hasFallbackState ?
					thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
				const UINT thisStride = thisInfo.structureStride;
				if (bytes && ApplyIaBufferView(retainedThis->GetGPUVirtualAddress() + thisInfo.bufferOffset,
						bytes, thisStride, thisInfo.viewFormat, retainedThis.Get(), st, vbSlot))
					return;
			}
			unbindTarget();
			return;
		}
		if (src.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
			src.kind == Bunny::CommandListTargetKind::ShaderResource ||
			src.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
			if (mDevice && mCommandList) {
				if (!mComputeSession)
					mComputeSession = std::make_unique<DX12CustomComputeSession>();
				DX12ComputeBufferSnapshot snap;
				if (DX12CaptureBoundSlotBufferSnapshot(mDevice, mCommandList, src, &mComputeResources, *mComputeSession, snap) &&
					snap.resource && snap.byteWidth) {
					// When binding a CBV/SRV/UAV to VB, prefer the caller VB stride if present unless
					// the source carries an explicit structured stride.
					if (vbSlot && !snap.structureStride) {
						ID3D12Resource *existingVbAlloc = nullptr;
						const auto *existingVb = VertexViewForRegion(*vbSlot, existingVbAlloc);
						const auto *origVb = FindIaVertexSlot(mCurrentIaState, *vbSlot);
						if ((existingVb && existingVb->StrideInBytes) || (origVb && origVb->vertexView.StrideInBytes))
							snap.stride = 0;
					}
					if (ApplyIaBufferSnapshot(snap, vbSlot))
						return;
				}
			}
			unbindTarget();
			return;
		}
		unbindTarget();
	}

	void ApplyIaRegionBinding(const Bunny::CommandListAction &action, std::optional<uint32_t> vbSlot)
	{
		if (!mDevice || !mCommandList || !mReplacement || !action.bufferRegion)
			return;
		observedDynamicCommandState = true;
		const auto &copy = *action.bufferRegion;
		auto context = mVm.Context(action.iniNamespace);
		context.requireDeclaredVariables = true;
		using Parser = MigotoCommandVmUtils::ExpressionParser;
		Parser start(copy.offset, context, Parser::Mode::Validated);
		Parser length(copy.length, context, Parser::Mode::Validated);
		const double offsetBytes = start.Parse();
		const double lengthBytes = length.Parse();
		const auto region = migoto::ReadBufferRegion(offsetBytes, lengthBytes);
		if (!region || !start.ok || !length.ok)
			return;
		if (!mComputeSession)
			mComputeSession = std::make_unique<DX12CustomComputeSession>();
		const D3D12_VERTEX_BUFFER_VIEW *vbView = nullptr;
		const D3D12_INDEX_BUFFER_VIEW *ibView = nullptr;
		ID3D12Resource *allocation = nullptr;
		D3D12_RESOURCE_STATES allocationState = D3D12_RESOURCE_STATE_GENERIC_READ;
		Bunny::CommandListTarget srcTarget = copy.sourceTarget;
		if (srcTarget.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(mVm, srcTarget, action.iniNamespace, &dynSlot))
				return;
			srcTarget.slot = dynSlot;
			srcTarget.slotExpression.clear();
		}
		std::wstring regionSrc = copy.source;
		if (copy.sourcePool) {
			if (!DX12ResolveGeneralPoolSlotName(*copy.sourcePool, action.iniNamespace, mVm,
					mReloadGeneration, false, false, regionSrc))
				return;
		}
		Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
		DX12ThisTargetInfo thisInfo{};
		std::wstring thisAlias;
		if (srcTarget.kind == Bunny::CommandListTargetKind::This) {
			if (!ResolveCurrentThisInfo(retainedThis, thisInfo, thisAlias) || !retainedThis)
				return;
			allocation = retainedThis.Get();
			allocationState = thisInfo.hasFallbackState ? thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
		} else if (srcTarget.kind == Bunny::CommandListTargetKind::VertexBuffer)
			vbView = VertexViewForRegion(srcTarget.slot, allocation, &allocationState);
		else if (srcTarget.kind == Bunny::CommandListTargetKind::IndexBuffer)
			ibView = IndexViewForRegion(allocation, &allocationState);
		DX12ComputeBufferSnapshot snap;
		if (!DX12ResolveBufferRegionRef(mDevice, mCommandList, regionSrc, srcTarget, *region,
				false, copy.IsRaw(), *mComputeSession, snap, vbView, ibView, allocation, allocationState, &mComputeResources) || !snap.resource)
			return;
		ApplyIaBufferSnapshot(snap, vbSlot);
	}

	void ApplyDescriptorTargetAction(const Bunny::CommandListAction &action)
	{
		const uint32_t nonRefCopyBits = static_cast<uint32_t>(action.copyOptions) &
			~(static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::Reference) |
			  static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::UnlessNull));
		observedDynamicCommandState |= action.target.HasDynamicTarget() || action.sourceTarget.has_value() ||
			action.poolReference != nullptr || action.bufferRegion != nullptr ||
			action.copyOptions != Bunny::ResourceCopyOptionFlags::None;
		if (mRecordIndependentCacheDeps && (action.target.HasDynamicTarget() || action.sourceTarget.has_value() ||
			action.poolReference != nullptr || action.bufferRegion != nullptr ||
			nonRefCopyBits != 0))
			BlockIndependentCache();
		if (action.bufferRegion) {
			if (!mDevice || !mCommandList)
				return;
			Bunny::CommandListTarget target = action.target;
			if (target.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				if (!DX12ResolveDynamicSlot(mVm, target, action.iniNamespace, &dynSlot))
					return;
				target.slot = dynSlot;
				target.slotExpression.clear();
			}
			const auto &copy = *action.bufferRegion;
			auto context = mVm.Context(action.iniNamespace);
			context.requireDeclaredVariables = true;
			using Parser = MigotoCommandVmUtils::ExpressionParser;
			Parser start(copy.offset, context, Parser::Mode::Validated);
			Parser length(copy.length, context, Parser::Mode::Validated);
			const double offsetBytes = start.Parse();
			const double lengthBytes = length.Parse();
			const auto region = migoto::ReadBufferRegion(offsetBytes, lengthBytes);
			if (!region || !start.ok || !length.ok)
				return;
			if (!mComputeSession)
				mComputeSession = std::make_unique<DX12CustomComputeSession>();
			Bunny::CommandListTarget srcTarget = copy.sourceTarget;
			if (srcTarget.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				if (!DX12ResolveDynamicSlot(mVm, srcTarget, action.iniNamespace, &dynSlot))
					return;
				srcTarget.slot = dynSlot;
				srcTarget.slotExpression.clear();
			}
			std::wstring regionSrc = copy.source;
			if (copy.sourcePool) {
				if (!DX12ResolveGeneralPoolSlotName(*copy.sourcePool, action.iniNamespace, mVm,
						mReloadGeneration, false, false, regionSrc))
					return;
			}
			const D3D12_VERTEX_BUFFER_VIEW *vbView = nullptr;
			const D3D12_INDEX_BUFFER_VIEW *ibView = nullptr;
			ID3D12Resource *allocation = nullptr;
			D3D12_RESOURCE_STATES allocationState = D3D12_RESOURCE_STATE_GENERIC_READ;
			Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
			DX12ThisTargetInfo thisInfo{};
			std::wstring thisAlias;
			if (srcTarget.kind == Bunny::CommandListTargetKind::This) {
				if (!ResolveCurrentThisInfo(retainedThis, thisInfo, thisAlias) || !retainedThis)
					return;
				allocation = retainedThis.Get();
				allocationState = thisInfo.hasFallbackState ? thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
			} else if (srcTarget.kind == Bunny::CommandListTargetKind::VertexBuffer)
				vbView = VertexViewForRegion(srcTarget.slot, allocation, &allocationState);
			else if (srcTarget.kind == Bunny::CommandListTargetKind::IndexBuffer)
				ibView = IndexViewForRegion(allocation, &allocationState);
			const bool rawView = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView) || copy.IsRaw();
			const bool cbvAlign = target.kind == Bunny::CommandListTargetKind::ConstantBuffer;
			DX12ComputeBufferSnapshot snap;
			if (!DX12ResolveBufferRegionRef(mDevice, mCommandList, regionSrc, srcTarget, *region,
					cbvAlign, rawView, *mComputeSession, snap, vbView, ibView, allocation, allocationState, &mComputeResources))
				return;
			if (target.stage == Bunny::CommandListShaderStage::Compute) {
				RememberCustomComputeResource(target, {}, action.preserveSrvOnNull, rawView, std::move(snap));
			} else if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
				ApplyGraphicsCbvSnapshot(target, snap, regionSrc);
			} else if (target.kind == Bunny::CommandListTargetKind::ShaderResource) {
				ApplyGraphicsBufferSrvSnapshot(target, snap, rawView, regionSrc);
			} else if (target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
				ApplyGraphicsUavBufferSnapshot(target, snap, rawView, regionSrc);
			}
			return;
		}
		// 1. Slot range destination (e.g., ps-t[0:3] / ps-cb[0:1] / cs-u[0:1] = ResourceX | null | ref PoolA[0:3] | ref vs-t[0:3])
		if (action.target.IsRange()) {
			uint32_t first = 0, count = 0;
			if (!DX12ResolveSlotRange(mVm, action.target, action.iniNamespace, &first, &count))
				return;
			const bool rawView = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView);
			const bool setViewport = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport);
			const bool noViewCache = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
			const bool bufferOrComputeRange =
				action.target.stage == Bunny::CommandListShaderStage::Compute ||
				action.target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
				action.target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
				(action.poolReference && DX12IsGeneralResourcePool(action.poolReference->source, mReloadGeneration));
			if (action.poolReference) {
				const auto &srcOp = action.poolReference->source;
				if (bufferOrComputeRange) {
					if (!srcOp.rangeEnd.empty()) {
						std::vector<std::wstring> srcNames;
						if (!DX12ResolveGeneralPoolRangeNames(srcOp, action.iniNamespace, mVm,
								mReloadGeneration, false, srcNames) || srcNames.size() != count)
							return;
						for (uint32_t i = 0; i < count; ++i) {
							if (noViewCache && !srcNames[i].empty())
								DX12InvalidateLoadedResourceViews(srcNames[i]);
							Bunny::CommandListTarget slotTarget = action.target;
							slotTarget.slot = first + i;
							slotTarget.rangeStartExpression.clear();
							slotTarget.rangeEndExpression.clear();
							ApplySetDescriptorResourceAction(slotTarget, srcNames[i], action.preserveSrvOnNull, action.copyOptions);
						}
						return;
					}
					std::wstring slotName;
					if (!DX12ResolveGeneralPoolSlotName(srcOp, action.iniNamespace, mVm, mReloadGeneration, false, false, slotName))
						return;
					if (noViewCache && !slotName.empty())
						DX12InvalidateLoadedResourceViews(slotName);
					for (uint32_t i = 0; i < count; ++i) {
						Bunny::CommandListTarget slotTarget = action.target;
						slotTarget.slot = first + i;
						slotTarget.rangeStartExpression.clear();
						slotTarget.rangeEndExpression.clear();
						ApplySetDescriptorResourceAction(slotTarget, slotName, action.preserveSrvOnNull, action.copyOptions);
					}
					return;
				}
				if (!srcOp.rangeEnd.empty()) {
					std::vector<std::shared_ptr<const DX12TextureView>> views;
					std::vector<std::wstring> labels;
					if (!ReadPoolRangeTextureViews(srcOp, action.iniNamespace, views, &labels) || views.size() != count)
						return;
					for (uint32_t i = 0; i < count; ++i) {
						Bunny::CommandListTarget slotTarget = action.target;
						slotTarget.slot = first + i;
						slotTarget.rangeStartExpression.clear();
						slotTarget.rangeEndExpression.clear();
						ApplySetGraphicsSrvView(slotTarget, views[i], labels[i], action.preserveSrvOnNull);
						if (setViewport && views[i] && views[i]->resource)
							ApplySetViewportFromResource(views[i]->resource.Get());
					}
					return;
				}
				std::shared_ptr<const DX12TextureView> single;
				std::wstring label;
				if (!ReadPoolSingleTextureView(srcOp, action.iniNamespace, single, &label))
					return;
				for (uint32_t i = 0; i < count; ++i) {
					Bunny::CommandListTarget slotTarget = action.target;
					slotTarget.slot = first + i;
					slotTarget.rangeStartExpression.clear();
					slotTarget.rangeEndExpression.clear();
					ApplySetGraphicsSrvView(slotTarget, single, label, action.preserveSrvOnNull);
				}
				if (setViewport && single && single->resource)
					ApplySetViewportFromResource(single->resource.Get());
				return;
			}
			if (action.sourceTarget) {
				const auto &src = *action.sourceTarget;
				const auto bindBufferSnap = [&](const Bunny::CommandListTarget &dstSlot, DX12ComputeBufferSnapshot snap) {
					if (!snap.resource || !snap.byteWidth)
						return;
					if (dstSlot.stage == Bunny::CommandListShaderStage::Compute)
						RememberCustomComputeResource(dstSlot, {}, action.preserveSrvOnNull, rawView || snap.rawView, std::move(snap), action.copyOptions);
					else if (dstSlot.kind == Bunny::CommandListTargetKind::ConstantBuffer)
						ApplyGraphicsCbvSnapshot(dstSlot, snap, action.value);
					else if (dstSlot.kind == Bunny::CommandListTargetKind::ShaderResource)
						ApplyGraphicsBufferSrvSnapshot(dstSlot, snap, rawView || snap.rawView, action.value);
					else if (dstSlot.kind == Bunny::CommandListTargetKind::UnorderedAccessView)
						ApplyGraphicsUavBufferSnapshot(dstSlot, snap, rawView || snap.rawView, action.value);
				};
				if (src.IsRange()) {
					uint32_t srcFirst = 0, srcCount = 0;
					if (!DX12ResolveSlotRange(mVm, src, action.iniNamespace, &srcFirst, &srcCount) || srcCount != count)
						return;
					if (bufferOrComputeRange || src.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
						src.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
						if (!mComputeSession)
							mComputeSession = std::make_unique<DX12CustomComputeSession>();
						std::vector<DX12ComputeBufferSnapshot> snaps(srcCount);
						std::vector<bool> hasSnap(srcCount, false);
						std::vector<std::shared_ptr<const DX12TextureView>> texViews(srcCount);
						const bool computeSrvDest = action.target.stage == Bunny::CommandListShaderStage::Compute &&
							action.target.kind == Bunny::CommandListTargetKind::ShaderResource;
						for (uint32_t i = 0; i < srcCount; ++i) {
							Bunny::CommandListTarget s = src;
							s.slot = srcFirst + i;
							s.rangeStartExpression.clear();
							s.rangeEndExpression.clear();
							hasSnap[i] = DX12CaptureBoundSlotBufferSnapshot(
								mDevice, mCommandList, s, &mComputeResources, *mComputeSession, snaps[i]);
							if (!hasSnap[i] && computeSrvDest)
								ReadGraphicsTexture(s, texViews[i], action.sourceCopy, action.iniNamespace);
						}
						for (uint32_t i = 0; i < count; ++i) {
							Bunny::CommandListTarget d = action.target;
							d.slot = first + i;
							d.rangeStartExpression.clear();
							d.rangeEndExpression.clear();
							if (hasSnap[i]) {
								bindBufferSnap(d, std::move(snaps[i]));
							} else if (texViews[i] && texViews[i]->resource) {
								RememberCustomComputeTexture(d, std::move(texViews[i]), action.preserveSrvOnNull);
							} else if (!action.preserveSrvOnNull) {
								if (computeSrvDest)
									RememberCustomComputeTexture(d, {}, false);
								else if (d.stage == Bunny::CommandListShaderStage::Compute)
									RememberCustomComputeResource(d, L"null", false, rawView, {}, action.copyOptions);
								else
									ApplySetDescriptorResourceAction(d, L"null", false, action.copyOptions);
							}
						}
						return;
					}
					// Snapshot all source views before writing so overlapping ranges work cleanly.
					std::vector<std::shared_ptr<const DX12TextureView>> views(srcCount);
					for (uint32_t i = 0; i < srcCount; ++i) {
						Bunny::CommandListTarget s = src;
						s.slot = srcFirst + i;
						s.rangeStartExpression.clear();
						s.rangeEndExpression.clear();
						ReadGraphicsTexture(s, views[i], action.sourceCopy, action.iniNamespace);
					}
					for (uint32_t i = 0; i < count; ++i) {
						Bunny::CommandListTarget d = action.target;
						d.slot = first + i;
						d.rangeStartExpression.clear();
						d.rangeEndExpression.clear();
						ApplySetGraphicsSrvView(d, views[i], action.value, action.preserveSrvOnNull);
						if (setViewport && views[i] && views[i]->resource)
							ApplySetViewportFromResource(views[i]->resource.Get());
					}
					return;
				}
				if (bufferOrComputeRange || src.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
					src.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
					if (!mComputeSession)
						mComputeSession = std::make_unique<DX12CustomComputeSession>();
					Bunny::CommandListTarget resolvedSrc = src;
					uint32_t srcSlot = resolvedSrc.slot;
					if (!resolvedSrc.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, resolvedSrc, action.iniNamespace, &srcSlot)) {
						resolvedSrc.slot = srcSlot;
						resolvedSrc.slotExpression.clear();
						DX12ComputeBufferSnapshot snap;
						if (DX12CaptureBoundSlotBufferSnapshot(mDevice, mCommandList, resolvedSrc, &mComputeResources, *mComputeSession, snap)) {
							for (uint32_t i = 0; i < count; ++i) {
								Bunny::CommandListTarget d = action.target;
								d.slot = first + i;
								d.rangeStartExpression.clear();
								d.rangeEndExpression.clear();
								bindBufferSnap(d, snap);
							}
						} else if (action.target.stage == Bunny::CommandListShaderStage::Compute &&
							action.target.kind == Bunny::CommandListTargetKind::ShaderResource) {
							std::shared_ptr<const DX12TextureView> singleTex;
							ReadGraphicsTexture(resolvedSrc, singleTex, action.sourceCopy, action.iniNamespace);
							for (uint32_t i = 0; i < count; ++i) {
								Bunny::CommandListTarget d = action.target;
								d.slot = first + i;
								d.rangeStartExpression.clear();
								d.rangeEndExpression.clear();
								RememberCustomComputeTexture(d, singleTex, action.preserveSrvOnNull);
							}
						} else if (!action.preserveSrvOnNull) {
							for (uint32_t i = 0; i < count; ++i) {
								Bunny::CommandListTarget d = action.target;
								d.slot = first + i;
								d.rangeStartExpression.clear();
								d.rangeEndExpression.clear();
								if (d.stage == Bunny::CommandListShaderStage::Compute)
									RememberCustomComputeResource(d, L"null", false, rawView, {}, action.copyOptions);
								else
									ApplySetDescriptorResourceAction(d, L"null", false, action.copyOptions);
							}
						}
					}
					return;
				}
				std::shared_ptr<const DX12TextureView> single;
				ReadGraphicsTexture(src, single, action.sourceCopy, action.iniNamespace);
				for (uint32_t i = 0; i < count; ++i) {
					Bunny::CommandListTarget d = action.target;
					d.slot = first + i;
					d.rangeStartExpression.clear();
					d.rangeEndExpression.clear();
					ApplySetGraphicsSrvView(d, single, action.value, action.preserveSrvOnNull);
				}
				if (setViewport && single && single->resource)
					ApplySetViewportFromResource(single->resource.Get());
				return;
			}
			for (uint32_t i = 0; i < count; ++i) {
				Bunny::CommandListTarget d = action.target;
				d.slot = first + i;
				d.rangeStartExpression.clear();
				d.rangeEndExpression.clear();
				ApplySetDescriptorResourceAction(d, action.resource, action.preserveSrvOnNull, action.copyOptions);
			}
			return;
		}
		// 2. Single fixed or dynamic slot
		Bunny::CommandListTarget target = action.target;
		if (target.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(mVm, target, action.iniNamespace, &dynSlot))
				return;
			target.slot = dynSlot;
			target.slotExpression.clear();
		}
		if (action.poolReference) {
			const bool routeAsNamedResource = target.stage == Bunny::CommandListShaderStage::Compute ||
				target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
				target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
				DX12IsGeneralResourcePool(action.poolReference->source, mReloadGeneration);
			if (routeAsNamedResource) {
				std::wstring slotName;
				if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
						mVm, mReloadGeneration, false, false, slotName))
					ApplySetDescriptorResourceAction(target, slotName, action.preserveSrvOnNull, action.copyOptions);
				return;
			}
			std::shared_ptr<const DX12TextureView> single;
			std::wstring label;
			if (ReadPoolSingleTextureView(action.poolReference->source, action.iniNamespace, single, &label)) {
				ApplySetGraphicsSrvView(target, single, label, action.preserveSrvOnNull);
				if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport) && single && single->resource)
					ApplySetViewportFromResource(single->resource.Get());
			}
			return;
		}
		if (action.sourceTarget) {
			const bool rawView = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView);
			const bool bufferTransfer = target.stage == Bunny::CommandListShaderStage::Compute ||
				target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
				target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
				action.sourceTarget->kind == Bunny::CommandListTargetKind::ConstantBuffer ||
				action.sourceTarget->kind == Bunny::CommandListTargetKind::UnorderedAccessView;
			if (bufferTransfer) {
				Bunny::CommandListTarget resolvedSrc = *action.sourceTarget;
				uint32_t srcSlot = resolvedSrc.slot;
				if (!resolvedSrc.IsDynamicSlot() || DX12ResolveDynamicSlot(mVm, resolvedSrc, action.iniNamespace, &srcSlot)) {
					resolvedSrc.slot = srcSlot;
					resolvedSrc.slotExpression.clear();
					if (!mComputeSession)
						mComputeSession = std::make_unique<DX12CustomComputeSession>();
					DX12ComputeBufferSnapshot snap;
					if (DX12CaptureBoundSlotBufferSnapshot(mDevice, mCommandList, resolvedSrc, &mComputeResources, *mComputeSession, snap)) {
						if (target.stage == Bunny::CommandListShaderStage::Compute)
							RememberCustomComputeResource(target, {}, action.preserveSrvOnNull, rawView || snap.rawView, std::move(snap), action.copyOptions);
						else if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer)
							ApplyGraphicsCbvSnapshot(target, snap, action.value);
						else if (target.kind == Bunny::CommandListTargetKind::ShaderResource)
							ApplyGraphicsBufferSrvSnapshot(target, snap, rawView || snap.rawView, action.value);
						else if (target.kind == Bunny::CommandListTargetKind::UnorderedAccessView)
							ApplyGraphicsUavBufferSnapshot(target, snap, rawView || snap.rawView, action.value);
						return;
					}
				}
			}
			if (target.stage == Bunny::CommandListShaderStage::Compute) {
				if (target.kind == Bunny::CommandListTargetKind::ShaderResource) {
					std::shared_ptr<const DX12TextureView> single;
					ReadGraphicsTexture(*action.sourceTarget, single, action.sourceCopy, action.iniNamespace);
					RememberCustomComputeTexture(target, std::move(single), action.preserveSrvOnNull);
				} else if (!action.preserveSrvOnNull) {
					RememberCustomComputeResource(target, L"null", false, rawView, {}, action.copyOptions);
				}
				return;
			}
			if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer && Bunny::IsGraphicsShaderStage(target.stage)) {
				if (!action.preserveSrvOnNull)
					ApplyGraphicsCbvNull(target);
				return;
			}
			if (target.kind == Bunny::CommandListTargetKind::UnorderedAccessView && Bunny::IsGraphicsShaderStage(target.stage)) {
				std::shared_ptr<const DX12TextureView> single;
				if (ReadGraphicsTexture(*action.sourceTarget, single, action.sourceCopy, action.iniNamespace) &&
					single && single->resource) {
					D3D12_RESOURCE_STATES restState = DX12ModTextureReadState;
					if (single->gameAllocation) {
						restState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
						if (const auto *st = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr) {
							D3D12_RESOURCE_STATES obs{};
							if (st->capturedTextureStates.Find(single->gameAllocation, 0, obs))
								restState = obs;
						}
					}
					if (ApplyGraphicsUavTexture(target, single->resource.Get(), single->desc.Format, restState, action.value))
						return;
				}
				if (!action.preserveSrvOnNull)
					ApplyGraphicsUavNull(target);
				return;
			}
			std::shared_ptr<const DX12TextureView> single;
			const bool read = ReadGraphicsTexture(*action.sourceTarget, single, action.sourceCopy, action.iniNamespace);
			if (read || !action.preserveSrvOnNull) {
				ApplySetGraphicsSrvView(target, single, action.value, action.preserveSrvOnNull);
				if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport) && single && single->resource)
					ApplySetViewportFromResource(single->resource.Get());
			}
			return;
		}
		ApplySetDescriptorResourceAction(target, action.resource, action.preserveSrvOnNull, action.copyOptions);
	}

	static DXGI_FORMAT DX12TypelessToTypedRtvFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
		case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
		case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
		default: return format;
		}
	}

	static DXGI_FORMAT DX12TypelessToTypedDsvFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
		case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
		case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
		default: return format;
		}
	}

	bool ResolveSourceTextureForOutput(
		const Bunny::CommandListTarget &rawSource,
		const std::wstring &iniNamespace,
		bool allowBackBuffer,
		Microsoft::WRL::ComPtr<ID3D12Resource> &outRes,
		D3D12_RESOURCE_STATES &outRestoreState,
		DXGI_FORMAT &outPreferredFormat)
	{
		outRes.Reset();
		outRestoreState = DX12ModTextureReadState;
		outPreferredFormat = DXGI_FORMAT_UNKNOWN;
		Bunny::CommandListTarget src = rawSource;
		if (src.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(mVm, src, iniNamespace, &dynSlot))
				return false;
			src.slot = dynSlot;
			src.slotExpression.clear();
		}
		const auto refineBarrierState = [](ID3D12Resource *res, D3D12_RESOURCE_STATES fallback) {
			D3D12_RESOURCE_STATES tracked = fallback;
			bool known = false, barrierTracked = false;
			if (res && DX12GetResourceCurrentState(res, &tracked, &known, &barrierTracked) && known && barrierTracked)
				return tracked;
			return fallback;
		};
		if (src.kind == Bunny::CommandListTargetKind::BackBuffer) {
			if (!allowBackBuffer)
				return false;
			if (!DX12RuntimeState::AcquireCurrentBackBuffer(&outRes, static_cast<DX12BackBufferSelect>(src.slot)) || !outRes)
				return false;
			outRestoreState = refineBarrierState(outRes.Get(), D3D12_RESOURCE_STATE_PRESENT);
			return true;
		}
		if (src.kind == Bunny::CommandListTargetKind::RenderTarget) {
			if (src.slot >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
				return false;
			if (mOutputOverride.rtMask & (1u << src.slot)) {
				if (!mOutputOverride.rtResources[src.slot])
					return false;
				outRes = mOutputOverride.rtResources[src.slot];
				outRestoreState = mOutputOverride.rtRestoreStates[src.slot];
				outPreferredFormat = mOutputOverride.rtFormats[src.slot];
				return true;
			}
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
			if (meta && src.slot < meta->size() && (*meta)[src.slot].tracked && (*meta)[src.slot].retainedResource) {
				outRes = (*meta)[src.slot].retainedResource.get();
				outPreferredFormat = static_cast<DXGI_FORMAT>((*meta)[src.slot].descriptor.viewFormat);
				outRestoreState = refineBarrierState(outRes.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
				return true;
			}
			return false;
		}
		if (src.kind == Bunny::CommandListTargetKind::DepthStencil) {
			if (mOutputOverride.hasDepth) {
				if (!mOutputOverride.dsvResource)
					return false;
				outRes = mOutputOverride.dsvResource;
				outRestoreState = mOutputOverride.dsvRestoreState;
				outPreferredFormat = mOutputOverride.dsvFormat;
				return true;
			}
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
			const size_t idx = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
			if (meta && idx < meta->size() && (*meta)[idx].tracked && (*meta)[idx].retainedResource) {
				outRes = (*meta)[idx].retainedResource.get();
				outPreferredFormat = static_cast<DXGI_FORMAT>((*meta)[idx].descriptor.viewFormat);
				outRestoreState = refineBarrierState(outRes.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
				return true;
			}
			return false;
		}
		if (src.kind == Bunny::CommandListTargetKind::This) {
			DX12ThisTargetInfo thisInfo{};
			std::wstring alias;
			if (!ResolveCurrentThisInfo(outRes, thisInfo, alias) || !outRes)
				return false;
			outRes = DX12WrapperRuntimeUtils::UnwrapResource(outRes.Get());
			outPreferredFormat = thisInfo.viewFormat;
			outRestoreState = refineBarrierState(outRes.Get(),
				thisInfo.hasFallbackState ? thisInfo.fallbackState : DX12ModTextureReadState);
			return outRes != nullptr;
		}
		if (src.kind == Bunny::CommandListTargetKind::ShaderResource ||
		    src.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
			std::shared_ptr<const DX12TextureView> view;
			if (!ReadGraphicsTexture(src, view, false, iniNamespace) || !view || !view->resource)
				return false;
			outRes = DX12WrapperRuntimeUtils::UnwrapResource(view->resource.Get());
			outPreferredFormat = view->desc.Format;
			const D3D12_RESOURCE_STATES fallback =
				src.kind == Bunny::CommandListTargetKind::UnorderedAccessView ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
				(src.stage == Bunny::CommandListShaderStage::Compute ?
					D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			outRestoreState = refineBarrierState(outRes.Get(), fallback);
			return true;
		}
		return false;
	}

	bool ResolveBufferSourceForStreamOutput(
		const Bunny::CommandListTarget &rawSource,
		const std::wstring &iniNamespace,
		Microsoft::WRL::ComPtr<ID3D12Resource> &outBuf,
		UINT64 &outBaseOffset,
		UINT64 &outTotalBytes,
		D3D12_RESOURCE_STATES &outRestoreState)
	{
		outBuf.Reset();
		outBaseOffset = 0;
		outTotalBytes = 0;
		outRestoreState = D3D12_RESOURCE_STATE_GENERIC_READ;
		Bunny::CommandListTarget src = rawSource;
		if (src.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(mVm, src, iniNamespace, &dynSlot))
				return false;
			src.slot = dynSlot;
			src.slotExpression.clear();
		}
		const auto refineState = [](ID3D12Resource *res, D3D12_RESOURCE_STATES fallback) {
			D3D12_RESOURCE_STATES tracked = fallback;
			bool known = false, barrierTracked = false;
			if (res && DX12GetResourceCurrentState(res, &tracked, &known, &barrierTracked) && known && barrierTracked)
				return tracked;
			return fallback;
		};
		if (src.kind == Bunny::CommandListTargetKind::VertexBuffer) {
			ID3D12Resource *alloc = nullptr;
			D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			if (const auto *vb = VertexViewForRegion(src.slot, alloc, &st); vb && vb->BufferLocation) {
				if (alloc) {
					outBuf = DX12WrapperRuntimeUtils::UnwrapResource(alloc);
					const UINT64 base = outBuf->GetGPUVirtualAddress();
					outBaseOffset = vb->BufferLocation >= base ? (vb->BufferLocation - base) : 0;
					const UINT64 avail = outBaseOffset < outBuf->GetDesc().Width ? outBuf->GetDesc().Width - outBaseOffset : 0;
					outTotalBytes = vb->SizeInBytes ? (std::min)(avail, UINT64(vb->SizeInBytes)) : avail;
					outRestoreState = refineState(outBuf.Get(), st);
					return outTotalBytes > 0;
				}
				DX12BufferResourceSummary summary{};
				if (DX12ResolveTrackedBufferResourceByGpuVa(vb->BufferLocation, vb->SizeInBytes ? vb->SizeInBytes : 1u, &summary) && summary.resource) {
					outBuf = DX12WrapperRuntimeUtils::UnwrapResource(summary.resource);
					outBaseOffset = summary.resourceOffset;
					const UINT64 w = summary.hasResourceDesc ? summary.resourceDesc.Width : outBuf->GetDesc().Width;
					const UINT64 avail = outBaseOffset < w ? w - outBaseOffset : 0;
					outTotalBytes = vb->SizeInBytes ? (std::min)(avail, UINT64(vb->SizeInBytes)) : avail;
					outRestoreState = refineState(outBuf.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
					return outTotalBytes > 0;
				}
			}
			return false;
		}
		if (src.kind == Bunny::CommandListTargetKind::IndexBuffer) {
			ID3D12Resource *alloc = nullptr;
			D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_INDEX_BUFFER;
			if (const auto *ib = IndexViewForRegion(alloc, &st); ib && ib->BufferLocation) {
				if (alloc) {
					outBuf = DX12WrapperRuntimeUtils::UnwrapResource(alloc);
					const UINT64 base = outBuf->GetGPUVirtualAddress();
					outBaseOffset = ib->BufferLocation >= base ? (ib->BufferLocation - base) : 0;
					const UINT64 avail = outBaseOffset < outBuf->GetDesc().Width ? outBuf->GetDesc().Width - outBaseOffset : 0;
					outTotalBytes = ib->SizeInBytes ? (std::min)(avail, UINT64(ib->SizeInBytes)) : avail;
					outRestoreState = refineState(outBuf.Get(), st);
					return outTotalBytes > 0;
				}
				DX12BufferResourceSummary summary{};
				if (DX12ResolveTrackedBufferResourceByGpuVa(ib->BufferLocation, ib->SizeInBytes ? ib->SizeInBytes : 1u, &summary) && summary.resource) {
					outBuf = DX12WrapperRuntimeUtils::UnwrapResource(summary.resource);
					outBaseOffset = summary.resourceOffset;
					const UINT64 w = summary.hasResourceDesc ? summary.resourceDesc.Width : outBuf->GetDesc().Width;
					const UINT64 avail = outBaseOffset < w ? w - outBaseOffset : 0;
					outTotalBytes = ib->SizeInBytes ? (std::min)(avail, UINT64(ib->SizeInBytes)) : avail;
					outRestoreState = refineState(outBuf.Get(), D3D12_RESOURCE_STATE_INDEX_BUFFER);
					return outTotalBytes > 0;
				}
			}
			return false;
		}
		if (src.kind == Bunny::CommandListTargetKind::StreamOutput && src.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
			if (mStreamOutputOverride.slotMask & (1u << src.slot)) {
				if (!mStreamOutputOverride.resources[src.slot] || !mStreamOutputOverride.views[src.slot].BufferLocation)
					return false;
				outBuf = DX12WrapperRuntimeUtils::UnwrapResource(mStreamOutputOverride.resources[src.slot].Get());
				const UINT64 base = outBuf->GetGPUVirtualAddress();
				outBaseOffset = mStreamOutputOverride.views[src.slot].BufferLocation >= base ?
					(mStreamOutputOverride.views[src.slot].BufferLocation - base) : 0;
				outTotalBytes = mStreamOutputOverride.views[src.slot].SizeInBytes;
				outRestoreState = mStreamOutputOverride.restoreStates[src.slot];
				return outTotalBytes > 0;
			}
			const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
			if (state && state->streamOutputViews[src.slot].BufferLocation) {
				const auto &v = state->streamOutputViews[src.slot];
				DX12BufferResourceSummary summary{};
				if (DX12ResolveTrackedBufferResourceByGpuVa(v.BufferLocation, v.SizeInBytes ? static_cast<UINT>((std::min)(v.SizeInBytes, UINT64{UINT_MAX})) : 1u, &summary) && summary.resource) {
					outBuf = DX12WrapperRuntimeUtils::UnwrapResource(summary.resource);
					outBaseOffset = summary.resourceOffset;
					const UINT64 w = summary.hasResourceDesc ? summary.resourceDesc.Width : outBuf->GetDesc().Width;
					const UINT64 avail = outBaseOffset < w ? w - outBaseOffset : 0;
					outTotalBytes = v.SizeInBytes ? (std::min)(avail, v.SizeInBytes) : avail;
					outRestoreState = refineState(outBuf.Get(), D3D12_RESOURCE_STATE_STREAM_OUT);
					return outTotalBytes > 0;
				}
			}
			return false;
		}
		if (src.kind == Bunny::CommandListTargetKind::This) {
			DX12ThisTargetInfo thisInfo{};
			std::wstring alias;
			if (!ResolveCurrentThisInfo(outBuf, thisInfo, alias) || !outBuf ||
				outBuf->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
				return false;
			outBuf = DX12WrapperRuntimeUtils::UnwrapResource(outBuf.Get());
			outBaseOffset = thisInfo.bufferOffset;
			const UINT64 w = outBuf->GetDesc().Width;
			const UINT64 avail = outBaseOffset < w ? w - outBaseOffset : 0;
			outTotalBytes = thisInfo.bufferBytes ? (std::min)(avail, thisInfo.bufferBytes) : avail;
			outRestoreState = refineState(outBuf.Get(),
				thisInfo.hasFallbackState ? thisInfo.fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ);
			return outTotalBytes > 0;
		}
		DX12ComputeBufferSnapshot snap;
		if (DX12ResolveIndirectSourceSlot(mDevice, mCommandList, mComputeSession.get(),
				&mComputeResources, src, nullptr, snap) && snap.resource && snap.byteWidth) {
			outBuf = DX12WrapperRuntimeUtils::UnwrapResource(snap.resource.Get());
			outBaseOffset = snap.resourceOffset;
			outTotalBytes = snap.byteWidth;
			outRestoreState = refineState(outBuf.Get(), snap.readState);
			return true;
		}
		return false;
	}

	void ApplySetRenderTargetAction(const Bunny::CommandListAction &action)
	{
		if (!mReplacement)
			return;
		if (!mSavedCallerSrvSlots.empty())
			FlushAllSavedCallerSrvSlots();
		observedDynamicCommandState = true;
		if (mRecordIndependentCacheDeps && (action.poolReference || action.target.IsDynamicSlot() ||
			Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport)))
			BlockIndependentCache();
		uint32_t slot = action.target.slot;
		if (action.target.IsDynamicSlot() &&
		    !DX12ResolveDynamicSlot(mVm, action.target, action.iniNamespace, &slot))
			return;
		if (slot >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
			return;
		const bool noViewCache = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
		if (action.sourceTarget) {
			if (!mDevice)
				return;
			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
			D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
			DXGI_FORMAT preferredFmt = DXGI_FORMAT_UNKNOWN;
			const bool ok = ResolveSourceTextureForOutput(*action.sourceTarget, action.iniNamespace, true,
				res, restoreState, preferredFmt) &&
				DX12CreateTypedRtvForResource(mDevice, res.Get(), rtv, heap, preferredFmt);
			if (!ok) {
				if (!action.preserveSrvOnNull) {
					mOutputOverride.rtMask |= (1u << slot);
					mOutputOverride.rts[slot] = {};
					mOutputOverride.rtResources[slot].Reset();
					mOutputOverride.rtFormats[slot] = DXGI_FORMAT_UNKNOWN;
					MarkChanged();
				}
				return;
			}
			mUnbindRenderTargets = false;
			mNullOutputMask &= ~(1u << slot);
			mOutputOverride.rtMask |= (1u << slot);
			mOutputOverride.rts[slot] = rtv;
			if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport))
				ApplySetViewportFromResource(res.Get());
			mOutputOverride.rtFormats[slot] = DX12TypelessToTypedRtvFormat(
				preferredFmt != DXGI_FORMAT_UNKNOWN ? preferredFmt : res->GetDesc().Format);
			mOutputOverride.rtResources[slot] = std::move(res);
			mOutputOverride.rtRestoreStates[slot] = restoreState;
			if (heap)
				mOutputOverride.retainedHeaps.push_back(std::move(heap));
			MarkChanged();
			return;
		}
		std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
		if (action.poolReference) {
			if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
					mVm, mReloadGeneration, false, false, stripped)) {
				if (!action.preserveSrvOnNull) {
					mOutputOverride.rtMask |= (1u << slot);
					mOutputOverride.rts[slot] = {};
					mOutputOverride.rtResources[slot].Reset();
					mOutputOverride.rtFormats[slot] = DXGI_FORMAT_UNKNOWN;
					MarkChanged();
				}
				return;
			}
		}
		stripped = ResolveLocalResourceAlias(stripped);
		if (MigotoIniCommandListUtils::EqualsI(stripped, L"caller") ||
		    MigotoIniCommandListUtils::EqualsI(stripped, L"default")) {
			mNullOutputMask &= ~(1u << slot);
			mOutputOverride.rtMask &= ~(1u << slot);
			mOutputOverride.rts[slot] = {};
			mOutputOverride.rtResources[slot].Reset();
			mOutputOverride.rtFormats[slot] = DXGI_FORMAT_UNKNOWN;
			mUnbindRenderTargets = false;
			MarkChanged();
			return;
		}
		if (MigotoIniCommandListUtils::EqualsI(stripped, L"null")) {
			mNullOutputMask |= (1u << slot);
			mOutputOverride.rtMask |= (1u << slot);
			mOutputOverride.rts[slot] = {};
			mOutputOverride.rtResources[slot].Reset();
			mOutputOverride.rtFormats[slot] = DXGI_FORMAT_UNKNOWN;
			if (mNullOutputMask == 0x1FFu)
				mUnbindRenderTargets = true;
			MarkChanged();
			return;
		}
		if (!mDevice)
			return;
		if (noViewCache && !stripped.empty()) {
			if (mRecordIndependentCacheDeps)
				BlockIndependentCache(__LINE__, stripped);
			DX12InvalidateLoadedResourceViews(stripped);
		}
		Microsoft::WRL::ComPtr<ID3D12Resource> res;
		D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
		if (!DX12EnsureNamedRenderTargetView(mDevice, stripped, res, rtv, heap, restoreState)) {
			if (!action.preserveSrvOnNull) {
				mOutputOverride.rtMask |= (1u << slot);
				mOutputOverride.rts[slot] = {};
				mOutputOverride.rtResources[slot].Reset();
				mOutputOverride.rtFormats[slot] = DXGI_FORMAT_UNKNOWN;
				MarkChanged();
			}
			return;
		}
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked)
			RecordNamedDynamicResourceRead(gResourceAliases.Resolve(stripped), res.Get());
		mUnbindRenderTargets = false;
		mNullOutputMask &= ~(1u << slot);
		mOutputOverride.rtMask |= (1u << slot);
		mOutputOverride.rts[slot] = rtv;
		if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport))
			ApplySetViewportFromResource(res.Get());
		mOutputOverride.rtFormats[slot] = res ? DX12TypelessToTypedRtvFormat(res->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
		mOutputOverride.rtResources[slot] = std::move(res);
		mOutputOverride.rtRestoreStates[slot] = restoreState;
		if (heap)
			mOutputOverride.retainedHeaps.push_back(std::move(heap));
		MarkChanged();
	}

	void ApplySetDepthStencilAction(const Bunny::CommandListAction &action)
	{
		if (!mReplacement)
			return;
		if (!mSavedCallerSrvSlots.empty())
			FlushAllSavedCallerSrvSlots();
		observedDynamicCommandState = true;
		if (mRecordIndependentCacheDeps && (action.sourceTarget || action.poolReference || action.target.IsDynamicSlot() ||
			Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport)))
			BlockIndependentCache();
		const bool noViewCache = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
		if (action.sourceTarget) {
			if (!mDevice)
				return;
			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
			D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
			DXGI_FORMAT preferredFmt = DXGI_FORMAT_UNKNOWN;
			const bool ok = ResolveSourceTextureForOutput(*action.sourceTarget, action.iniNamespace, false,
				res, restoreState, preferredFmt) &&
				DX12CreateTypedDsvForResource(mDevice, res.Get(), dsv, heap, preferredFmt);
			if (!ok) {
				if (!action.preserveSrvOnNull) {
					mOutputOverride.hasDepth = true;
					mOutputOverride.dsv = {};
					mOutputOverride.dsvResource.Reset();
					mOutputOverride.dsvFormat = DXGI_FORMAT_UNKNOWN;
					MarkChanged();
				}
				return;
			}
			mUnbindRenderTargets = false;
			mNullOutputMask &= ~(1u << 8);
			mOutputOverride.hasDepth = true;
			mOutputOverride.dsv = dsv;
			if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport))
				ApplySetViewportFromResource(res.Get());
			const bool preferredIsDepth =
				preferredFmt == DXGI_FORMAT_D16_UNORM || preferredFmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
				preferredFmt == DXGI_FORMAT_D32_FLOAT || preferredFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
			mOutputOverride.dsvFormat = preferredIsDepth ? preferredFmt :
				DX12TypelessToTypedDsvFormat(res->GetDesc().Format);
			mOutputOverride.dsvResource = std::move(res);
			mOutputOverride.dsvRestoreState = restoreState;
			if (heap)
				mOutputOverride.retainedHeaps.push_back(std::move(heap));
			MarkChanged();
			return;
		}
		std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
		if (action.poolReference) {
			if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
					mVm, mReloadGeneration, false, false, stripped)) {
				if (!action.preserveSrvOnNull) {
					mOutputOverride.hasDepth = true;
					mOutputOverride.dsv = {};
					mOutputOverride.dsvResource.Reset();
					mOutputOverride.dsvFormat = DXGI_FORMAT_UNKNOWN;
					MarkChanged();
				}
				return;
			}
		}
		stripped = ResolveLocalResourceAlias(stripped);
		if (MigotoIniCommandListUtils::EqualsI(stripped, L"caller") ||
		    MigotoIniCommandListUtils::EqualsI(stripped, L"default")) {
			mNullOutputMask &= ~(1u << 8);
			mOutputOverride.hasDepth = false;
			mOutputOverride.dsv = {};
			mOutputOverride.dsvResource.Reset();
			mOutputOverride.dsvFormat = DXGI_FORMAT_UNKNOWN;
			mUnbindRenderTargets = false;
			MarkChanged();
			return;
		}
		if (MigotoIniCommandListUtils::EqualsI(stripped, L"null")) {
			mNullOutputMask |= (1u << 8);
			mOutputOverride.hasDepth = true;
			mOutputOverride.dsv = {};
			mOutputOverride.dsvResource.Reset();
			mOutputOverride.dsvFormat = DXGI_FORMAT_UNKNOWN;
			if (mNullOutputMask == 0x1FFu)
				mUnbindRenderTargets = true;
			MarkChanged();
			return;
		}
		if (!mDevice)
			return;
		if (noViewCache && !stripped.empty()) {
			if (mRecordIndependentCacheDeps)
				BlockIndependentCache(__LINE__, stripped);
			DX12InvalidateLoadedResourceViews(stripped);
		}
		Microsoft::WRL::ComPtr<ID3D12Resource> res;
		D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
		if (!DX12EnsureNamedDepthStencilView(mDevice, stripped, res, dsv, heap, restoreState)) {
			if (!action.preserveSrvOnNull) {
				mOutputOverride.hasDepth = true;
				mOutputOverride.dsv = {};
				mOutputOverride.dsvResource.Reset();
				mOutputOverride.dsvFormat = DXGI_FORMAT_UNKNOWN;
				MarkChanged();
			}
			return;
		}
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked)
			RecordNamedDynamicResourceRead(gResourceAliases.Resolve(stripped), res.Get());
		mUnbindRenderTargets = false;
		mNullOutputMask &= ~(1u << 8);
		mOutputOverride.hasDepth = true;
		mOutputOverride.dsv = dsv;
		if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport))
			ApplySetViewportFromResource(res.Get());
		mOutputOverride.dsvFormat = res ? DX12TypelessToTypedDsvFormat(res->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
		mOutputOverride.dsvResource = std::move(res);
		mOutputOverride.dsvRestoreState = restoreState;
		if (heap)
			mOutputOverride.retainedHeaps.push_back(std::move(heap));
		MarkChanged();
	}

	void ApplySetStreamOutputAction(const Bunny::CommandListAction &action)
	{
		if (!mReplacement)
			return;
		observedDynamicCommandState = true;
		BlockIndependentCache();
		uint32_t slot = action.target.slot;
		if (action.target.IsDynamicSlot() &&
		    !DX12ResolveDynamicSlot(mVm, action.target, action.iniNamespace, &slot))
			return;
		if (slot >= D3D12_SO_BUFFER_SLOT_COUNT)
			return;
		const auto clearSlotIfNotPreserved = [&]() {
			if (!action.preserveSrvOnNull) {
				mStreamOutputOverride.slotMask |= (1u << slot);
				mStreamOutputOverride.views[slot] = {};
				mStreamOutputOverride.resources[slot].Reset();
				mStreamOutputOverride.counterResources[slot].Reset();
				MarkChanged();
			}
		};
		const bool noViewCache = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache);
		if (action.bufferRegion) {
			if (!mDevice)
				return;
			const auto &copy = *action.bufferRegion;
			auto context = mVm.Context(action.iniNamespace);
			context.requireDeclaredVariables = true;
			using Parser = MigotoCommandVmUtils::ExpressionParser;
			Parser start(copy.offset, context, Parser::Mode::Validated);
			Parser length(copy.length, context, Parser::Mode::Validated);
			const double offsetBytes = start.Parse();
			const double lengthBytes = length.Parse();
			const auto region = migoto::ReadBufferRegion(offsetBytes, lengthBytes);
			if (!region || !start.ok || !length.ok || (region->offset & 3u) != 0) {
				clearSlotIfNotPreserved();
				return;
			}
			Microsoft::WRL::ComPtr<ID3D12Resource> buf, counter;
			UINT64 baseOff = 0, totalBytes = 0;
			D3D12_RESOURCE_STATES restoreState = D3D12_RESOURCE_STATE_GENERIC_READ;
			bool resolved = false;
			if (copy.sourceTarget.kind != Bunny::CommandListTargetKind::Unknown) {
				resolved = ResolveBufferSourceForStreamOutput(copy.sourceTarget, action.iniNamespace,
					buf, baseOff, totalBytes, restoreState) &&
					DX12EnsureStreamOutputCounterForBuffer(mDevice, buf.Get(), counter);
			} else {
				std::wstring regionSrc = copy.source;
				if (copy.sourcePool && !DX12ResolveGeneralPoolSlotName(*copy.sourcePool, action.iniNamespace,
						mVm, mReloadGeneration, false, false, regionSrc)) {
					clearSlotIfNotPreserved();
					return;
				}
				regionSrc = ResolveLocalResourceAlias(regionSrc);
				if (noViewCache && !regionSrc.empty())
					DX12InvalidateLoadedResourceViews(regionSrc);
				resolved = DX12EnsureNamedStreamOutputBuffer(mDevice, regionSrc, buf, counter, totalBytes, restoreState);
			}
			if (!resolved || !buf || !counter || region->offset >= totalBytes) {
				clearSlotIfNotPreserved();
				return;
			}
			const UINT64 avail = totalBytes - region->offset;
			const UINT64 clampedLen = region->length ? (std::min)(avail, UINT64(region->length)) : avail;
			if (!clampedLen) {
				clearSlotIfNotPreserved();
				return;
			}
			mStreamOutputOverride.slotMask |= (1u << slot);
			mStreamOutputOverride.views[slot] = {
				buf->GetGPUVirtualAddress() + baseOff + region->offset, clampedLen, counter->GetGPUVirtualAddress() };
			mStreamOutputOverride.resources[slot] = std::move(buf);
			mStreamOutputOverride.counterResources[slot] = std::move(counter);
			mStreamOutputOverride.restoreStates[slot] = restoreState;
			MarkChanged();
			return;
		}
		if (action.sourceTarget) {
			if (!mDevice)
				return;
			Microsoft::WRL::ComPtr<ID3D12Resource> buf, counter;
			UINT64 baseOff = 0, totalBytes = 0;
			D3D12_RESOURCE_STATES restoreState = D3D12_RESOURCE_STATE_GENERIC_READ;
			if (!ResolveBufferSourceForStreamOutput(*action.sourceTarget, action.iniNamespace,
					buf, baseOff, totalBytes, restoreState) ||
				!DX12EnsureStreamOutputCounterForBuffer(mDevice, buf.Get(), counter)) {
				clearSlotIfNotPreserved();
				return;
			}
			mStreamOutputOverride.slotMask |= (1u << slot);
			mStreamOutputOverride.views[slot] = {
				buf->GetGPUVirtualAddress() + baseOff, totalBytes, counter->GetGPUVirtualAddress() };
			mStreamOutputOverride.resources[slot] = std::move(buf);
			mStreamOutputOverride.counterResources[slot] = std::move(counter);
			mStreamOutputOverride.restoreStates[slot] = restoreState;
			MarkChanged();
			return;
		}
		std::wstring stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
		if (action.poolReference) {
			if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
					mVm, mReloadGeneration, false, false, stripped)) {
				clearSlotIfNotPreserved();
				return;
			}
		}
		stripped = ResolveLocalResourceAlias(stripped);
		if (MigotoIniCommandListUtils::EqualsI(stripped, L"caller") ||
		    MigotoIniCommandListUtils::EqualsI(stripped, L"default")) {
			mStreamOutputOverride.slotMask &= ~(1u << slot);
			mStreamOutputOverride.views[slot] = {};
			mStreamOutputOverride.resources[slot].Reset();
			mStreamOutputOverride.counterResources[slot].Reset();
			MarkChanged();
			return;
		}
		if (MigotoIniCommandListUtils::EqualsI(stripped, L"null")) {
			mStreamOutputOverride.slotMask |= (1u << slot);
			mStreamOutputOverride.views[slot] = {};
			mStreamOutputOverride.resources[slot].Reset();
			mStreamOutputOverride.counterResources[slot].Reset();
			MarkChanged();
			return;
		}
		if (!mDevice)
			return;
		if (noViewCache && !stripped.empty())
			DX12InvalidateLoadedResourceViews(stripped);
		Microsoft::WRL::ComPtr<ID3D12Resource> buf, counter;
		UINT64 bytes = 0;
		D3D12_RESOURCE_STATES restoreState = D3D12_RESOURCE_STATE_GENERIC_READ;
		if (!DX12EnsureNamedStreamOutputBuffer(mDevice, stripped, buf, counter, bytes, restoreState)) {
			clearSlotIfNotPreserved();
			return;
		}
		mStreamOutputOverride.slotMask |= (1u << slot);
		mStreamOutputOverride.views[slot] = { buf->GetGPUVirtualAddress(), bytes, counter->GetGPUVirtualAddress() };
		mStreamOutputOverride.resources[slot] = std::move(buf);
		mStreamOutputOverride.counterResources[slot] = std::move(counter);
		mStreamOutputOverride.restoreStates[slot] = restoreState;
		MarkChanged();
	}

	bool ApplyVmAction(const Bunny::CommandListAction &action, bool includePost, bool immediatePost = false)
	{
		if (action.kind == Bunny::CommandListActionKind::PostVariableAssignment && immediatePost) {
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			if (mExecuteCommands && mVm.Active() && action.key.size() > 5) {
				const std::wstring target = Bunny::IniDocumentText::Trim(action.key.substr(5));
				if (target.starts_with(L"$"))
					mVm.Assign(target, action.value, action.iniNamespace);
				else
					mVm.AssignSymbol(target, action.value, action.iniNamespace);
			}
			return true;
		}
		if (action.kind == Bunny::CommandListActionKind::DrawOverlay) {
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			if (mExecuteCommands && mVm.Active()) {
				DX12SuppressAutoOverlayForCurrentPresent();
				if (mReplacement) {
					DX12ModIaReplacement::CustomElementRecord record;
					record.generation = mReloadGeneration;
					record.drawOverlayHere = true;
					mReplacement->AddCustomElementRecord(record);
					MarkChanged();
				}
			}
			return true;
		}
		if (action.kind == Bunny::CommandListActionKind::UpscalingSwitchBb) {
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			if (mExecuteCommands && mVm.Active())
				DX12DeviceConfig::SwitchBbToReal();
			return true;
		}
		if (action.kind == Bunny::CommandListActionKind::DumpResource) {
			if (!mSavedCallerSrvSlots.empty())
				FlushAllSavedCallerSrvSlots();
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			if (mExecuteCommands && mVm.Active() && DX12FrameAnalysisState::IsCapturing()) {
				Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
				DX12ThisTargetInfo thisInfo{};
				std::wstring alias;
				const bool hasThis = action.dump && action.dump->slotTarget.kind == Bunny::CommandListTargetKind::This &&
					ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
				DX12DumpNamedResource(mDevice, mCommandList, mComputeSession.get(), mReloadGeneration, action, &mVm,
					hasThis ? &thisInfo : nullptr);
			}
			return true;
		}
		if (action.kind == Bunny::CommandListActionKind::StoreBufferFloat) {
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			if (mExecuteCommands && mVm.Active()) {
				Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
				DX12ThisTargetInfo thisInfo{};
				std::wstring alias;
				const bool hasThis = action.target.kind == Bunny::CommandListTargetKind::This &&
					ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
				DX12StoreBufferFloat(mDevice, mCommandList, mComputeSession.get(), mReloadGeneration, mVm, action,
					hasThis ? &thisInfo : nullptr, &mComputeResources, &mCurrentIaState, &mStreamOutputOverride);
			}
			return true;
		}
		if (action.kind == Bunny::CommandListActionKind::ClearUav) {
			if (mVm.Active())
				ApplyUavClear(action, mReloadGeneration);
			return true;
		}
		if (action.kind == Bunny::CommandListActionKind::ResetPerFrameLimit) {
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
			if (mExecuteCommands && snapshot)
				ApplyDx12CommandVmAction(mVm, action, includePost, snapshot->frameLimits.get(), mReloadGeneration);
			return true;
		}
		if (action.kind == Bunny::CommandListActionKind::SetInputLayoutElement) {
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			if (!immediatePost && mReplacement && mCommandList && mVm.Active() && action.inputLayout) {
				using Parser = MigotoCommandVmUtils::ExpressionParser;
				Parser index(action.inputLayout->indexExpression, mVm.Context(action.iniNamespace), Parser::Mode::Validated);
				const double value = index.Parse();
				if (index.ok && migoto::IsInputLayoutIndex(value)) {
					auto &rule = mPendingLayout.emplace_back(action.inputLayout->element);
					rule.match.semantic_index = static_cast<UINT>(value);
				}
			}
			return true;
		}
		if ((action.kind == Bunny::CommandListActionKind::SignalPreset ||
			action.kind == Bunny::CommandListActionKind::AnalyseOptions ||
			action.kind == Bunny::CommandListActionKind::SetCommandListProxy ||
			action.kind == Bunny::CommandListActionKind::SetFilterReference) && !mExecuteCommands) {
			observedDynamicCommandState = true;
			if (mRecordIndependentCacheDeps && mVm.Active())
				BlockIndependentCache();
			return true;
		}
		if (mRecordIndependentCacheDeps && mVm.Active() &&
			action.kind != Bunny::CommandListActionKind::ControlFlow &&
			action.kind != Bunny::CommandListActionKind::VariableAssignment &&
			action.kind != Bunny::CommandListActionKind::LocalVariableAssignment &&
			action.kind != Bunny::CommandListActionKind::SetShaderConstant) {
			switch (action.kind) {
			case Bunny::CommandListActionKind::PostVariableAssignment:
			case Bunny::CommandListActionKind::SetCommandListProxy:
			case Bunny::CommandListActionKind::SetFilterReference:
			case Bunny::CommandListActionKind::SignalPreset:
			case Bunny::CommandListActionKind::AnalyseOptions:
			case Bunny::CommandListActionKind::ResetPerFrameLimit:
			case Bunny::CommandListActionKind::DrawOverlay:
			case Bunny::CommandListActionKind::UpscalingSwitchBb:
			case Bunny::CommandListActionKind::DumpResource:
			case Bunny::CommandListActionKind::StoreBufferFloat:
			case Bunny::CommandListActionKind::ClearUav:
			case Bunny::CommandListActionKind::SetInputLayoutElement:
				BlockIndependentCache();
				break;
			default:
				break;
			}
		}
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked &&
			action.kind == Bunny::CommandListActionKind::SetShaderConstant && mVm.Active()) {
			const std::wstring normalizedKey = MigotoCommandVmUtils::NormalizeVariableName(action.key);
			migoto::IniParameterName reg{};
			const auto ctx = mVm.Context(action.iniNamespace);
			if (mVm.localIniParams ||
				!migoto::ParseIniParameterName(normalizedKey.c_str(), reg) ||
				reg.index < 0 || reg.index >= 512 ||
				MigotoCommandVmUtils::IsLockedGlobal(ctx, normalizedKey) ||
				!ScanIndependentCacheExpr(action.value, action.iniNamespace)) {
				BlockIndependentCache();
			} else {
				MigotoCommandVmUtils::ExpressionParser parser(action.value, ctx);
				const float writtenFloat = action.value.empty() ? 0.0f : parser.Parse();
				if (parser.RejectedPoolOperand()) {
					BlockIndependentCache();
				} else {
					if (parser.BoundPools())
						BlockIndependentCache();
					const unsigned off = MigotoCommandVmUtils::IniParamComponentOffset(reg);
					if (parser.BoundPools() || !MigotoCommandVmUtils::SetIniParamFast(off, writtenFloat))
						MigotoCommandVmUtils::SetScopedGlobal(ctx, normalizedKey, writtenFloat, false, parser.BoundPools());
					if (!mIndependentCacheDeps.blocked)
						RecordIndependentShaderConstantWrite(normalizedKey, writtenFloat, off);
				}
				observedDynamicCommandState = true;
				return true;
			}
		}
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked &&
			action.kind == Bunny::CommandListActionKind::LocalVariableAssignment && mVm.Active()) {
			ScanIndependentCacheExpr(action.value, action.iniNamespace);
		}
		if (mRecordIndependentCacheDeps && !mIndependentCacheDeps.blocked &&
			action.kind == Bunny::CommandListActionKind::VariableAssignment && mVm.Active()) {
			std::wstring_view lhsView = MigotoIniCommandListUtils::TrimView(action.key);
			if (lhsView.size() > 4 && MigotoCommandVmUtils::StartsWithAsciiI(lhsView, L"pre "))
				lhsView = MigotoIniCommandListUtils::TrimView(lhsView.substr(4));
			std::wstring lhs = MigotoCommandVmUtils::ToLowerFast(lhsView);
			const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
			size_t lhsIdx = MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved;
			double oldVal = 0.0;
			bool trackWrite = false;
			bool trackTimeWrite = false;
			bool isLocalWrite = false;
			const std::wstring_view rhsTrim = MigotoIniCommandListUtils::TrimView(action.value);
			const bool isPureTimeRhs = MigotoCommandVmUtils::EqualsAsciiI(rhsTrim, L"time");
			if (ft && ft->revision == mIndependentCacheDeps.fastRevision &&
				lhs.size() > 1 && lhs.front() == L'$' && lhs.find(L'[') == std::wstring::npos &&
				migoto::ValidScalarVariableName(lhs) &&
				(isPureTimeRhs || ScanIndependentCacheExpr(action.value, action.iniNamespace))) {
				const std::wstring *qualPtr = (lhs[1] != L'\\' && !action.iniNamespace.empty())
					? &MigotoCommandVmUtils::NamespacedVariableTls(lhs, action.iniNamespace)
					: nullptr;
				const auto ctx = mVm.Context(action.iniNamespace);
				MigotoCommandVmUtils::CachedGlobalSlot tmpSlot;
				if (MigotoCommandVmUtils::FindLocal(ctx, lhs, qualPtr)) {
					if (!isPureTimeRhs)
						isLocalWrite = true;
				} else {
					lhsIdx = MigotoCommandVmUtils::ResolveFastSlot(*ft, lhs, action.iniNamespace, qualPtr, tmpSlot);
					if (lhsIdx < ft->count && !(ft->flags[lhsIdx] & MigotoCommandVmUtils::FastGlobalTable::kLocked)) {
						if (isPureTimeRhs) {
							if (!(ft->flags[lhsIdx] & MigotoCommandVmUtils::FastGlobalTable::kPersistent))
								trackTimeWrite = true;
						} else {
							oldVal = ft->values[lhsIdx].load(std::memory_order_relaxed);
							trackWrite = true;
						}
					}
				}
			}
			if (!trackWrite && !trackTimeWrite && !isLocalWrite)
				BlockIndependentCache();
			if (!ApplyDx12CommandVmAction(mVm, action, includePost, nullptr, mReloadGeneration))
				return false;
			if (trackTimeWrite) {
				RecordIndependentTimeGlobalWriteSlot(lhsIdx);
			} else if (trackWrite) {
				const auto *ftAfter = MigotoCommandVmUtils::GetThreadFastTable();
				if (!ftAfter || ftAfter->revision != mIndependentCacheDeps.fastRevision) {
					BlockIndependentCache();
				} else {
					const double newVal = ftAfter->values[lhsIdx].load(std::memory_order_relaxed);
					if ((ftAfter->flags[lhsIdx] & MigotoCommandVmUtils::FastGlobalTable::kPersistent) && oldVal != newVal)
						BlockIndependentCache();
					else
						RecordIndependentGlobalWriteSlot(lhsIdx, newVal);
				}
			}
			observedDynamicCommandState = true;
			return true;
		}
		if (!ApplyDx12CommandVmAction(mVm, action, includePost, nullptr, mReloadGeneration))
			return false;
		observedDynamicCommandState = true;
		return true;
	}

	bool RunCommandListLinks(
		const Bunny::CommandListLinks &links, int depth, bool includePost,
		const DX12TextureOverrideMatch *thisMatch, bool postOnly = false)
	{
		if (depth > static_cast<int>(Bunny::MaxCommandListDepth))
			return true;

		for (const std::wstring &list : links.pre) {
			if (!HasCommandListRuntimeEffect(list, false))
				continue;
			bool planCompleted = true;
			if (RunCompiledCommandListPlan(list, depth, false, &planCompleted)) {
				if (!planCompleted)
					return false;
				continue;
			}
			const auto *config = SnapshotCommandListConfig(list);
			if (config && !RunCommandList(*config, depth, false, thisMatch, false, config->section == list))
				return false;
		}
		for (const std::wstring &list : links.main) {
			if (!HasCommandListRuntimeEffect(list, includePost))
				continue;
			bool planCompleted = true;
			if (!postOnly && RunCompiledCommandListPlan(list, depth, includePost, &planCompleted)) {
				if (!planCompleted)
					return false;
				continue;
			}
			const auto *config = SnapshotCommandListConfig(list);
			if (config && !RunCommandList(*config, depth, includePost, thisMatch, postOnly,
				!postOnly && config->section == list))
				return false;
		}
		if (includePost) {
			for (const std::wstring &list : links.post) {
				if (!HasCommandListRuntimeEffect(list, true))
					continue;
				bool planCompleted = true;
				if (RunCompiledCommandListPlan(list, depth, true, &planCompleted)) {
					if (!planCompleted)
						return false;
					continue;
				}
				const auto *config = SnapshotCommandListConfig(list);
				if (config && !RunCommandList(*config, depth, true, thisMatch, false, config->section == list))
					return false;
			}
		}
		return true;
	}

	bool EnterCommandList(const std::wstring &name)
	{
		if (name.empty())
			return true;
		if (mCommandListStack.size() >= Bunny::MaxCommandListDepth) {
			DX12OverlayStatusState::SetWarning(
				(L"Command list recursion limit exceeded! Circular reference?\n - [" + name + L"]").c_str());
			return false;
		}
		mCommandListStack.push_back(std::wstring_view(name));
		return true;
	}

	void LeaveCommandList()
	{
		if (!mCommandListStack.empty())
			mCommandListStack.pop_back();
	}

	struct TlsCaseInsensitiveSetFilter {
		UINT64 reloadGen = 0;
		const DX12CommandExecutionRuntimeSnapshot *snapshot = nullptr;
		bool empty = true;
		size_t minLen = SIZE_MAX;
		size_t maxLen = 0;
		uint64_t lenBits = 0;
		uint64_t tailBloom = 0;

		static uint32_t TailSig(std::wstring_view s) noexcept
		{
			const size_t n = s.size();
			const uint32_t c1 = static_cast<uint32_t>(MigotoCommandVmUtils::LowerAsciiFast(s[n - 1]));
			const uint32_t c2 = n >= 2 ? static_cast<uint32_t>(MigotoCommandVmUtils::LowerAsciiFast(s[n - 2])) : 0u;
			return (c1 * 31u + c2) & 63u;
		}

		void Rebuild(
			UINT64 gen,
			const DX12CommandExecutionRuntimeSnapshot *snap,
			const std::unordered_set<std::wstring, CaseInsensitiveWStringHash, CaseInsensitiveWStringEqual> &set)
		{
			reloadGen = gen;
			snapshot = snap;
			empty = set.empty();
			minLen = SIZE_MAX;
			maxLen = 0;
			lenBits = 0;
			tailBloom = 0;
			for (const auto &k : set) {
				const size_t n = k.size();
				if (!n)
					continue;
				if (n < minLen) minLen = n;
				if (n > maxLen) maxLen = n;
				lenBits |= UINT64{1} << (n < 64 ? n : 63);
				tailBloom |= UINT64{1} << TailSig(k);
			}
		}

		bool MightContain(std::wstring_view s) const noexcept
		{
			if (empty)
				return false;
			const size_t n = s.size();
			if (n < minLen || n > maxLen)
				return false;
			if (!(lenBits & (UINT64{1} << (n < 64 ? n : 63))))
				return false;
			return (tailBloom & (UINT64{1} << TailSig(s))) != 0;
		}
	};

	bool IsDrawLocalAliasFast(const DX12CommandExecutionRuntimeSnapshot *snap, std::wstring_view name) const
	{
		if (!snap || !snap->hasDrawLocalAliases || name.empty())
			return false;
		static thread_local TlsCaseInsensitiveSetFilter tlsFilter;
		if (tlsFilter.reloadGen != mReloadGeneration || tlsFilter.snapshot != snap)
			tlsFilter.Rebuild(mReloadGeneration, snap, snap->drawLocalAliasKeys);
		if (!tlsFilter.MightContain(name))
			return false;
		return snap->drawLocalAliasKeys.contains(name);
	}

	bool IsCommandListProxyDestFast(const DX12CommandExecutionRuntimeSnapshot *snap, std::wstring_view name) const
	{
		if (!snap || snap->commandListProxyDestinations.empty() || name.empty())
			return false;
		static thread_local TlsCaseInsensitiveSetFilter tlsFilter;
		if (tlsFilter.reloadGen != mReloadGeneration || tlsFilter.snapshot != snap)
			tlsFilter.Rebuild(mReloadGeneration, snap, snap->commandListProxyDestinations);
		if (!tlsFilter.MightContain(name))
			return false;
		return snap->commandListProxyDestinations.contains(name);
	}

	bool IsDrawLocalAliasResource(const std::wstring &normalizedName) const
	{
		const auto config = CommandExecutionRuntimeSnapshotTlsRef();
		return IsDrawLocalAliasFast(config.get(), std::wstring_view(normalizedName));
	}

	struct CallerAuxSlotBinding {
		std::wstring name;
		std::wstring ns;
		int16_t srcSlot = -1;
	};

	void PopulateCallerAuxSrvViews(
		const Bunny::DX12CustomShaderElementSpec *const *states,
		size_t stateCount,
		UINT auxSrvCount,
		std::vector<std::shared_ptr<const DX12TextureView>> &outViews)
	{
		outViews.assign(auxSrvCount, nullptr);
		if (!auxSrvCount)
			return;
		std::array<CallerAuxSlotBinding, Bunny::DX12CustomShaderElementSpec::MaxPsAuxSlots> auxSpecs{};
		for (size_t i = 0; i < stateCount; ++i) {
			const auto *state = states[i];
			if (!state || (!state->psAuxMask && !state->psAuxClearMask))
				continue;
			for (size_t s = 0; s < Bunny::DX12CustomShaderElementSpec::MaxPsAuxSlots; ++s) {
				const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << s);
				if (state->psAuxClearMask & bit)
					auxSpecs[s] = {};
				if ((state->psAuxMask & bit) == 0)
					continue;
				if (state->psAuxSourceSlots[s] >= 0) {
					auxSpecs[s] = { {}, state->iniNamespace, state->psAuxSourceSlots[s] };
				} else if (!state->psAuxResources[s].empty()) {
					auxSpecs[s] = { state->psAuxResources[s], state->iniNamespace, -1 };
				}
			}
		}

		auto loadNamed = [&](const std::wstring &candidate) -> std::shared_ptr<const DX12TextureView> {
			if (candidate.empty() || !_wcsicmp(candidate.c_str(), L"null"))
				return {};
			if (!mSavedCallerSrvSlots.empty()) {
				const std::wstring lowerCand = MigotoCommandVmUtils::ToLowerFast(candidate);
				if (FindSavedCallerSrvSlot(lowerCand))
					MaterializeSavedCallerSrvSlot(lowerCand);
			}
			std::shared_ptr<const DX12TextureView> v;
			DX12DrawTextureCaptureUtils::ReadNamedView(
				mDevice, mCommandList, mComputeSession.get(), candidate, v);
			if (!v)
				v = DX12DdsTextureLoadUtils::LoadDrawTextureView(mDevice, mCommandList, candidate);
			return v;
		};

		auto resolveAuxResourceName = [&](std::wstring_view rawName, const std::wstring &ns) -> std::shared_ptr<const DX12TextureView> {
			const std::wstring_view strippedView =
				Bunny::DX12ResourceAliasStore::BindingNameViewWithoutRefPrefix(rawName);
			std::wstring current(strippedView);
			if (current.empty() || !_wcsicmp(current.c_str(), L"null"))
				return {};
			if (!ns.empty() && current.find(L'\\') == std::wstring::npos) {
				const std::wstring scoped =
					Bunny::MigotoCommandListParserText::ResolveResourceReference(current, ns);
				if (!scoped.empty()) {
					bool wasScopedLocal = false;
					const std::wstring scopedLocal = ResolveLocalResourceAlias(scoped, &wasScopedLocal);
					if (wasScopedLocal) {
						if (mRecordIndependentCacheDeps)
							BlockIndependentCache();
						if (scopedLocal.empty() || !_wcsicmp(scopedLocal.c_str(), L"null"))
							return {};
						current.assign(Bunny::DX12ResourceAliasStore::BindingNameViewWithoutRefPrefix(scopedLocal));
					} else {
						bool wasUnscopedLocal = false;
						const std::wstring unscopedLocal = ResolveLocalResourceAlias(current, &wasUnscopedLocal);
						if (wasUnscopedLocal) {
							if (mRecordIndependentCacheDeps)
								BlockIndependentCache();
							if (unscopedLocal.empty() || !_wcsicmp(unscopedLocal.c_str(), L"null"))
								return {};
							current.assign(Bunny::DX12ResourceAliasStore::BindingNameViewWithoutRefPrefix(unscopedLocal));
						} else {
							current = scoped;
						}
					}
				}
			} else {
				bool wasDrawLocal = false;
				const std::wstring localResolved = ResolveLocalResourceAlias(current, &wasDrawLocal);
				if (wasDrawLocal) {
					if (mRecordIndependentCacheDeps)
						BlockIndependentCache();
					if (localResolved.empty() || !_wcsicmp(localResolved.c_str(), L"null"))
						return {};
					current.assign(Bunny::DX12ResourceAliasStore::BindingNameViewWithoutRefPrefix(localResolved));
				}
			}
			if (current.empty() || !_wcsicmp(current.c_str(), L"null"))
				return {};
			const std::wstring globalResolved = (mRecordIndependentCacheDeps || gResourceAliases.HasAny())
				? gResourceAliases.Resolve(current) : current;
			auto view = loadNamed(globalResolved);
			if (!view && globalResolved.find(L'\\') == std::wstring::npos && !ns.empty()) {
				const std::wstring qualified =
					Bunny::MigotoCommandListParserText::ResolveResourceReference(globalResolved, ns);
				const std::wstring qualifiedGlobal = (mRecordIndependentCacheDeps || gResourceAliases.HasAny())
					? gResourceAliases.Resolve(qualified) : qualified;
				if (qualifiedGlobal != globalResolved)
					view = loadNamed(qualifiedGlobal);
			}
			if (!view && globalResolved != current)
				view = loadNamed(current);
			if (!view && current != strippedView)
				view = loadNamed(std::wstring(strippedView));
			return view;
		};

		std::shared_ptr<const DX12TextureView> fallbackZero;
		for (UINT s = 0; s < auxSrvCount; ++s) {
			std::shared_ptr<const DX12TextureView> view;
			if (s < auxSpecs.size()) {
				const auto &spec = auxSpecs[s];
				if (spec.srcSlot >= 0) {
					if (mRecordIndependentCacheDeps)
						BlockIndependentCache();
					const UINT srcSlot = static_cast<UINT>(spec.srcSlot);
					const DX12TextureOverrideTargetCacheKey cacheKey{
						static_cast<uint32_t>(Bunny::CommandListTargetKind::ShaderResource),
						static_cast<uint32_t>(Bunny::CommandListShaderStage::Pixel),
						srcSlot
					};
					if (const auto ovIt = mShaderResourceOverrideBindingsByTarget.find(cacheKey);
						ovIt != mShaderResourceOverrideBindingsByTarget.end()) {
						if (ovIt->second.texture && ovIt->second.texture->resource)
							view = ovIt->second.texture;
					} else if (const auto nameIt = mPixelShaderResourceNames.find(srcSlot);
						nameIt != mPixelShaderResourceNames.end() &&
						!nameIt->second.empty() &&
						_wcsicmp(nameIt->second.c_str(), L"null") != 0 &&
						nameIt->second != L"<view>") {
						view = resolveAuxResourceName(nameIt->second, spec.ns);
					}
				} else if (!spec.name.empty()) {
					view = resolveAuxResourceName(spec.name, spec.ns);
				}
			}
			if (!view) {
				if (!fallbackZero)
					fallbackZero = DX12GetOrCreateZeroBlack1x1TextureView(mDevice);
				view = fallbackZero;
			}
			outViews[s] = std::move(view);
		}
	}

	std::wstring ResolveLocalResourceAlias(const std::wstring &name, bool *wasDrawLocal = nullptr) const
	{
		if (wasDrawLocal)
			*wasDrawLocal = false;
		if (name.empty() || !_wcsicmp(name.c_str(), L"null"))
			return name;
		const auto config = CommandExecutionRuntimeSnapshotTlsRef();
		if (!config || !config->hasDrawLocalAliases)
			return name;
		if (!IsDrawLocalAliasFast(config.get(), std::wstring_view(name)))
			return name;
		std::wstring current = name;
		for (int depth = 0; depth < 8; ++depth) {
			if (depth > 0 && !IsDrawLocalAliasFast(config.get(), std::wstring_view(current)))
				return current;
			if (wasDrawLocal)
				*wasDrawLocal = true;
			const auto it = mLocalResourceAliases.find(std::wstring_view(current));
			if (it == mLocalResourceAliases.end() || it->second.empty())
				return L"null";
			current = it->second;
			if (!_wcsicmp(current.c_str(), L"null"))
				return L"null";
		}
		return current;
	}

	bool TryAssignDrawLocalAlias(const Bunny::CommandListAction &action)
	{
		if (action.poolReference)
			return false;
		const auto reference = action.preparedResourceReference ? action.preparedResourceReference :
			Bunny::MigotoCommandListParserText::PrepareNamedReference(action.resource, action.value, action.iniNamespace);
		if (!reference || !IsDrawLocalAliasResource(reference->normalizedName))
			return false;
		if (reference->target.empty()) {
			mLocalResourceAliases.erase(reference->normalizedName);
			return true;
		}
		auto resolved = ResolveLocalResourceAlias(reference->target);
		if (resolved.empty() || !_wcsicmp(resolved.c_str(), L"null")) {
			if (!reference->unlessNull)
				mLocalResourceAliases.erase(reference->normalizedName);
			return true;
		}
		if (reference->unlessNull && gResourceAliases.HasAny()) {
			BlockIndependentCache();
			const auto globalResolved = gResourceAliases.Resolve(resolved);
			if (globalResolved.empty() || !_wcsicmp(globalResolved.c_str(), L"null"))
				return true;
		}
		if (MigotoCommandVmUtils::EqualsAsciiI(resolved, reference->normalizedName))
			return true;
		mLocalResourceAliases[reference->normalizedName] = std::move(resolved);
		return true;
	}

	std::optional<float> ReadNamedResourceProperty(const std::wstring &name, std::wstring_view ns, migoto::ResourceProperty property) const
	{
		const auto scoped = Bunny::MigotoCommandListParserText::ResolveResourceReference(name, std::wstring(ns));
		if (!mSavedCallerSrvSlots.empty()) {
			const std::wstring lowerScoped = MigotoCommandVmUtils::ToLowerFast(scoped);
			if (FindSavedCallerSrvSlot(lowerScoped))
				const_cast<DX12CommandListExecutor *>(this)->MaterializeSavedCallerSrvSlot(lowerScoped);
		}
		bool wasDrawLocal = false;
		const auto resolved = ResolveLocalResourceAlias(scoped, &wasDrawLocal);
		if (wasDrawLocal) {
			if (resolved.empty() || !_wcsicmp(resolved.c_str(), L"null"))
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			const auto value = DX12ReadNamedResourceProperty(mDevice, mCommandList, mComputeSession.get(), resolved, {}, property);
			RecordIndependentResourceProp(resolved, {}, property, value);
			return value;
		}
		const auto value = DX12ReadNamedResourceProperty(mDevice, mCommandList, mComputeSession.get(), name, ns, property);
		RecordIndependentResourceProp(name, ns, property, value);
		return value;
	}

	struct DrawLocalSavedCallerSrv
	{
		std::wstring lowerKey;
		std::wstring originalName;
		Bunny::CommandListTarget sourceTarget;
		std::shared_ptr<const DX12TextureView> savedView;
		bool hadInDrawOverride = false;
		std::vector<DX12ModIaReplacement::DrawSrvTablePatch> savedPatches;
		std::optional<DX12AssignedDescriptor> savedAssignedBinding;
		std::optional<std::wstring> savedPixelName;
	};
	// Use std::vector (0 heap allocs when empty; typically 0..8 entries) instead of std::unordered_map.
	std::vector<DrawLocalSavedCallerSrv> mSavedCallerSrvSlots;

	const DrawLocalSavedCallerSrv *FindSavedCallerSrvSlot(std::wstring_view lowerName) const noexcept
	{
		for (const auto &entry : mSavedCallerSrvSlots) {
			if (entry.lowerKey == lowerName)
				return &entry;
		}
		return nullptr;
	}

	bool EraseSavedCallerSrvSlot(std::wstring_view lowerName) noexcept
	{
		for (size_t i = 0; i < mSavedCallerSrvSlots.size(); ++i) {
			if (mSavedCallerSrvSlots[i].lowerKey == lowerName) {
				mSavedCallerSrvSlots.erase(mSavedCallerSrvSlots.begin() + static_cast<std::ptrdiff_t>(i));
				return true;
			}
		}
		return false;
	}

	void UpsertSavedCallerSrvSlot(std::wstring lowerName, DrawLocalSavedCallerSrv entry)
	{
		entry.lowerKey = std::move(lowerName);
		for (auto &existing : mSavedCallerSrvSlots) {
			if (existing.lowerKey == entry.lowerKey) {
				existing = std::move(entry);
				return;
			}
		}
		mSavedCallerSrvSlots.push_back(std::move(entry));
	}

	bool OrderedPatchMatchesStageSlot(
		const DX12ModIaReplacement::DrawSrvTablePatch &p,
		const Bunny::CommandListTarget &target) const
	{
		if (p.binding.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
			p.layoutOnlyStage == D3D12_SHADER_VISIBILITY_ALL &&
			p.source != GraphicsSrvPatchSource(target))
			return false;
		return OrderedPatchMatches(p, target);
	}

	bool HasInDrawGraphicsSrvOverride(const Bunny::CommandListTarget &target) const
	{
		const DX12TextureOverrideTargetCacheKey key{
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot
		};
		if (mShaderResourceOverrideBindingsByTarget.find(key) != mShaderResourceOverrideBindingsByTarget.end())
			return true;
		if (mOrderedGraphicsSrvPatches) {
			for (const auto &p : *mOrderedGraphicsSrvPatches) {
				if (OrderedPatchMatchesStageSlot(p, target))
					return true;
			}
		}
		return false;
	}

	void MaterializeSavedCallerSrvSlot(std::wstring_view lowerName)
	{
		for (size_t i = 0; i < mSavedCallerSrvSlots.size(); ++i) {
			if (mSavedCallerSrvSlots[i].lowerKey != lowerName)
				continue;
			auto saved = std::move(mSavedCallerSrvSlots[i]);
			mSavedCallerSrvSlots.erase(mSavedCallerSrvSlots.begin() + static_cast<std::ptrdiff_t>(i));
			BlockIndependentCache();
			if (saved.savedView && saved.savedView->resource)
				DX12DrawTextureCaptureUtils::Save(saved.originalName, saved.savedView, mReloadGeneration);
			else
				ClearNamedResourceBinding(saved.originalName);
			return;
		}
	}

	void FlushAllSavedCallerSrvSlots()
	{
		if (mSavedCallerSrvSlots.empty())
			return;
		BlockIndependentCache();
		auto pending = std::move(mSavedCallerSrvSlots);
		mSavedCallerSrvSlots.clear();
		for (auto &saved : pending) {
			if (saved.savedView && saved.savedView->resource)
				DX12DrawTextureCaptureUtils::Save(saved.originalName, saved.savedView, mReloadGeneration);
			else
				ClearNamedResourceBinding(saved.originalName);
		}
	}

	ID3D12Device *mDevice = nullptr;
	ID3D12GraphicsCommandList *mCommandList = nullptr;
	// Replacement IA views start at the base of the selected Mod allocation.
	// Save its width at assignment; a later compute command may replace it.
	std::vector<std::pair<std::optional<unsigned>, DX12AssignedIaAllocation>> mAssignedIa;
	std::vector<DX12ModIaReplacement::GameVertexBinding> mGameVertexBuffers;
	void SetGameVertexBuffer(UINT slot, std::optional<DX12ComputeBufferSnapshot> snapshot, UINT &invalidSlots);
	void RememberIaAllocation(std::optional<unsigned> vertexSlot, const std::wstring &name, ID3D12Resource *written,
		D3D12_RESOURCE_STATES writtenState = D3D12_RESOURCE_STATE_GENERIC_READ);
	DX12ModIaReplacement *mReplacement = nullptr;
	std::vector<DX12PendingResourceViewRequest> *mPendingResourceViews = nullptr;
	bool mChanged = false;
	const UINT64 mReloadGeneration = DX12ModGetReloadGenerationFast();
	bool mExecuteCommands = true;
	bool mGameShaderOverrides = false;
	bool mExecuteDrawActions = true;
	bool mSkipDirectDescriptorTargets = false;
	bool mSkipDirectDescriptorTargetsActive = false;
	bool mSuppressQueuedTextureOverridePost = false;
	bool mUnbindRenderTargets = false;
	uint32_t mNullOutputMask = 0;
	DX12ModIaReplacement::OutputOverrideState mOutputOverride;
	DX12ModIaReplacement::StreamOutputOverrideState mStreamOutputOverride;
	std::shared_ptr<const DX12ModIaReplacement::IaOverrideState> mCurrentIaOverride;
	std::optional<D3D12_VIEWPORT> mViewportOverride;
	std::vector<DX12ModIaReplacement::GraphicsRootCbvPatch> mGraphicsRootCbvPatches;
	bool mDescriptorTextureOverrideCachePrebuilt = false;
	bool mGraphicsSrvBindingsResolved = false;
	bool mUseDirectDrawLayout = false;
	std::optional<DX12DirectDrawPassLayout> mDirectPassLayout;
	bool mResolvedGraphicsSrvBindingsResolved = false;
	bool mGraphicsSrvBindingsByTargetResolved = false;
	bool mGraphicsSrvTextureOverrideCacheResolved = false;
	bool mTextureOverrideRuntimeSnapshotResolved = false;
	std::unique_ptr<DX12CommandListExecutorScratch> mFallbackScratch;
	bool mScratchPooled = false;
	DX12CommandListExecutorScratch *mScratch = nullptr;
	DX12IaHashState &mCurrentIaState;
	std::vector<std::wstring_view> &mCommandListStack;
	std::vector<Bunny::CommandListTarget> &mDescriptorTargetScratch;
	std::vector<DX12TextureOverrideMatch> &mTargetMatchScratch;
	std::vector<DX12CurrentShaderResourceBinding> &mGraphicsSrvBindings;
	std::vector<DX12ResolvedGraphicsSrvBinding> &mResolvedGraphicsSrvBindings;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12ResolvedGraphicsSrvBinding>,
		DX12TextureOverrideTargetCacheKeyHash> &mGraphicsSrvBindingsByTarget;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> &mGraphicsSrvTextureOverrideCache;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		DX12AssignedDescriptor,
		DX12TextureOverrideTargetCacheKeyHash> &mShaderResourceOverrideBindingsByTarget;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> &mTargetTextureOverrideCache;
	std::unordered_map<
		std::wstring,
		std::wstring,
		CaseInsensitiveWStringHash,
		CaseInsensitiveWStringEqual> &mLocalResourceAliases;
	std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot>
		mTextureOverrideRuntimeSnapshot;
	// Current pixel shader-resource assignments by slot ("ps-t100 = X" seen
	// so far in this run), captured for custom element draws.
	std::unordered_map<UINT, std::wstring> &mPixelShaderResourceNames;
	DX12DispatchSlotMap &mComputeResources;
	std::unique_ptr<DX12CustomComputeSession> mComputeSession;
	std::vector<migoto::InputLayoutElementOverride> mPendingLayout;
	DX12CallerInputLayout mActiveLayout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> mActiveLayoutPipeline;
	std::vector<const Bunny::DX12CustomShaderElementSpec *> mCallerGraphicsStates;
	uint8_t mDepthFilterRevertStageMask = 0;
	std::array<float, 4> mDynamicBlendFactor{1.f, 1.f, 1.f, 1.f};
	unsigned mDynamicBlendFactorMask = 0;
	std::shared_ptr<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>> mOrderedGraphicsSrvPatches;
	std::unordered_set<
		DX12TextureOverrideTargetCacheKey,
		DX12TextureOverrideTargetCacheKeyHash> mCheckedTextureOverrideSlots;
	const DX12TextureOverrideMatch *mCurrentThisMatch = nullptr;
	std::unordered_map<std::wstring, std::unordered_map<std::wstring, double>> *mCurrentChildLocalsCapture = nullptr;
	const std::unordered_map<std::wstring, std::unordered_map<std::wstring, double>> *mCurrentChildLocalsSeed = nullptr;
	Bunny::TextureOverridePostLocalsMap *mDynamicTextureOverridePostLocalsWrite = nullptr;
	const Bunny::TextureOverridePostLocalsMap *mDynamicTextureOverridePostLocalsRead = nullptr;
	std::unordered_map<const Bunny::TextureOverrideConfig *, size_t> *mDynamicTextureOverridePostLocalCursors = nullptr;
	bool mRecordIndependentCacheDeps = false;
	mutable bool mAllowNullIdentityInCurrentExpr = false;
	mutable IndependentCacheDeps mIndependentCacheDeps;
	MigotoCommandVmUtils::State &mVm;
};

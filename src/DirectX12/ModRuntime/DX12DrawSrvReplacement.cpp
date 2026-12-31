// DX12DrawSrvReplacement.cpp: draw SRV replacement entry points.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"
#include "DX12DirectDrawSrv.h"
#include "Core/DX12DirectDrawConfig.h"

void DX12DrawSrvPendingRestoreDeleter::operator()(DX12DrawSrvPendingRestore *ptr) const noexcept
{
	if (!ptr)
		return;
	if (ptr->inlineActive) {
		ptr->inlineActive = false;
		DX12DrawSrvReplacementUtils::ReleasePendingRestoreEntry(ptr);
		DX12DrawSrvReplacementUtils::NotePendingRestoreCleared();
	}
	delete ptr;
}

static bool CommandListHasReservedDirectHeap(ID3D12GraphicsCommandList *commandList)
{
	if (!DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed))
		return false;
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(commandList);
	return runtime && runtime->cbvSrvUavHeapHasReservedSlots;
}

struct ScopedModDevice
{
	ID3D12Device *device = nullptr;
	bool owned = false;

	explicit ScopedModDevice(ID3D12GraphicsCommandList *commandList, const DX12SimulateContext *runtime = nullptr)
	{
		if (!runtime && commandList)
			runtime = DX12CommandListRuntime::GetStatePtrFast(commandList);
		ID3D12Device *cached = runtime ? runtime->device : nullptr;
		device = AcquireModDeviceFast(commandList, cached);
		owned = (device != nullptr && cached == nullptr);
	}
	~ScopedModDevice()
	{
		if (owned && device)
			device->Release();
	}
	ScopedModDevice(const ScopedModDevice &) = delete;
	ScopedModDevice &operator=(const ScopedModDevice &) = delete;
	explicit operator bool() const { return device != nullptr; }
};

// A mirror swaps heaps and restores every bound table, including untouched
// siblings. An F10 observation gap can leave one of those handles stale.
static bool PrepareDrawSrvMirror(ID3D12GraphicsCommandList *list, const DX12SimulateContext *state = nullptr)
{
	const auto epoch = DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed);
	if (!(epoch & 1))
		return true;
	if (!state)
		state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->graphicsRootTableValidMask)
		return true;
	const auto &observed = state->srvObservations[0];
	if (observed.HasSignature(epoch) && observed.heap && !(state->graphicsRootTableValidMask & ~observed.roots))
		return true;
	if (state->isBundle || (!state->device && list->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE))
		return true;
	// Preserve the failed-apply contract before resuming the original draw.
	DX12ModFlushDrawSrvReplacement(list);
	return false;
}

bool DX12ModApplyDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement,
	bool executeOriginalDraw)
{
	if (!commandList || !replacement || replacement->drawSrvPatches.empty() ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy))
		return false;
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!PrepareDrawSrvMirror(commandList, runtimeState))
		return false;
	ScopedModDevice device(commandList, runtimeState);
	if (!device)
		return false;
	const bool applied = DX12DrawSrvReplacementUtils::ApplyPending(
		device.device, commandList, replacement, executeOriginalDraw, runtimeState);
	if (applied && DX12ProfilingHud::IsEnabled())
		DX12ProfilingHud::AddModOpTextureOverride();
#if DX12_TIMING_BUILD
	if (applied && DX12DiagLog::DebugEnabled()) {
		for (const auto &patch : replacement->drawSrvPatches) {
			DX12_LOG("DX12DrawSrvReplacement",
				"stage=binding_applied,list=%p,source=%s,root=%u,slot=%u,space=%u,view_format=%u,resource=%S",
				commandList, patch.source.c_str(), patch.binding.rootParameterIndex,
				patch.binding.shaderRegister, patch.binding.registerSpace,
				static_cast<UINT>(patch.replacementViewFormat), patch.resourceName.c_str());
		}
	}
#endif
	return applied;
}

static void CollectOrderedDrawSrvPatches(
	const DX12ModIaReplacement &base,
	const DX12ModIaReplacement::DrawCall &draw,
	std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patches)
{
	patches = base.drawSrvPatches;
	if (draw.orderedSrvPatches) {
		for (const auto &patch : *draw.orderedSrvPatches) {
			const auto binding = DX12DrawSrvReplacementUtils::BindingKey(patch.binding, patch.compute);
			const auto existing = std::find_if(patches.begin(), patches.end(),
				[binding](const auto &candidate) {
					return DX12DrawSrvReplacementUtils::BindingKey(candidate.binding, candidate.compute) == binding;
				});
			if (existing == patches.end())
				patches.push_back(patch);
			else
				*existing = patch;
		}
	}
}

bool DX12ModApplyOrderedDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base,
	const DX12ModIaReplacement::DrawCall &draw,
	DX12ModIaReplacement::DrawSrvApplyState *applyState)
{
	DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::LegacyOrdered>();
	if (!commandList || !applyState ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy))
		return false;

	if (base.drawSrvPatches.empty()) {
		if (!draw.orderedSrvPatches || draw.orderedSrvPatches->empty())
			return false;
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (!PrepareDrawSrvMirror(commandList, runtimeState))
			return false;
		ScopedModDevice device(commandList, runtimeState);
		if (!device)
			return false;
		const std::span<const DX12ModIaReplacement::DrawSrvTablePatch> patchSpan(*draw.orderedSrvPatches);
		const bool applied = DX12DrawSrvReplacementUtils::ApplyPending(
			device.device, commandList, patchSpan, applyState, false, false, true, runtimeState,
			draw.auxSrvRootParam, draw.callerAuxSrvViews.empty() ? nullptr : &draw.callerAuxSrvViews);
#if DX12_TIMING_BUILD
		if (applied && DX12DiagLog::DebugEnabled()) {
			for (const auto &patch : patchSpan) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=binding_applied,list=%p,source=%s,root=%u,slot=%u,space=%u,view_format=%u,resource=%S",
					commandList, patch.source.c_str(), patch.binding.rootParameterIndex,
					patch.binding.shaderRegister, patch.binding.registerSpace,
					static_cast<UINT>(patch.replacementViewFormat), patch.resourceName.c_str());
			}
		}
#endif
		return applied;
	}

	static thread_local std::vector<DX12ModIaReplacement::DrawSrvTablePatch> tlsMergedPatches;
	CollectOrderedDrawSrvPatches(base, draw, tlsMergedPatches);
	if (tlsMergedPatches.empty())
		return false;
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!PrepareDrawSrvMirror(commandList, runtimeState)) {
		tlsMergedPatches.clear();
		return false;
	}
	ScopedModDevice device(commandList, runtimeState);
	if (!device) {
		tlsMergedPatches.clear();
		return false;
	}
	const bool applied = DX12DrawSrvReplacementUtils::ApplyPending(
		device.device, commandList,
		std::span<const DX12ModIaReplacement::DrawSrvTablePatch>(tlsMergedPatches),
		applyState, false, false, true, runtimeState,
		draw.auxSrvRootParam, draw.callerAuxSrvViews.empty() ? nullptr : &draw.callerAuxSrvViews);
#if DX12_TIMING_BUILD
	if (applied && DX12DiagLog::DebugEnabled()) {
		for (const auto &patch : tlsMergedPatches) {
			DX12_LOG("DX12DrawSrvReplacement",
				"stage=binding_applied,list=%p,source=%s,root=%u,slot=%u,space=%u,view_format=%u,resource=%S",
				commandList, patch.source.c_str(), patch.binding.rootParameterIndex,
				patch.binding.shaderRegister, patch.binding.registerSpace,
				static_cast<UINT>(patch.replacementViewFormat), patch.resourceName.c_str());
		}
	}
#endif
	tlsMergedPatches.clear();
	return applied;
}

bool DX12ModApplyOrderedDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base,
	const DX12ModIaReplacement::DrawCall &draw,
	DX12ModIaReplacement *state)
{
	if (!state)
		return false;
	return DX12ModApplyOrderedDrawSrvReplacement(
		commandList, base, draw, &state->drawSrvApplyState);
}

static bool CanBatchIndexedDraw(const DX12ModIaReplacement::DrawCall &draw)
{
	return draw.indexed && draw.count && !draw.autoCount && !draw.fromCaller &&
		!draw.requiresCallerPipeline && !draw.callerPipeline && !draw.blendFactorMask &&
		!draw.deferToRenderPassEnd && !draw.clearRenderTarget && !draw.inlineCustomDraw;
}

bool DX12ModPrepareOrderedDrawBatch(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, const DX12ModIaReplacement::DrawCall &first,
	const DX12ModIaReplacement::DrawCall &second, DX12OrderedDrawBatch &batch)
{
	const bool useDirect = first.preferDirectBatch && DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect);
	const bool useLegacy = DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy);
	if (!commandList || commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		(!useDirect && !useLegacy) || !CanBatchIndexedDraw(first) || !CanBatchIndexedDraw(second) ||
		(!first.orderedSrvPatches && !second.orderedSrvPatches))
		return false;
	const bool hasReservedDirectHeap = useDirect && CommandListHasReservedDirectHeap(commandList);
	if (useDirect && !hasReservedDirectHeap) {
		if (DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvStrict))
			return false;
		if (!useLegacy)
			return false;
		DX12_PROF_COUNT("Rm.DirectDrawSrvFallbacks");
	}
	if (!hasReservedDirectHeap && (!useLegacy || !PrepareDrawSrvMirror(commandList)))
		return false;
	ScopedModDevice device(commandList);
	if (!device)
		return false;
	static thread_local std::array<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>, 2> tlsPatches;
	CollectOrderedDrawSrvPatches(base, first, tlsPatches[0]);
	CollectOrderedDrawSrvPatches(base, second, tlsPatches[1]);
	auto clearPatches = [&]() {
		tlsPatches[0].clear();
		tlsPatches[1].clear();
	};
	if (hasReservedDirectHeap) {
		const std::array<DX12DirectDrawPatches, 2> directPatches{tlsPatches[0], tlsPatches[1]};
		if (DX12PrepareDirectDrawBatch(device.device, commandList, directPatches, batch)) {
			clearPatches();
			return true;
		}
		if (DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvStrict)) {
			clearPatches();
			return false;
		}
		if (useLegacy)
			DX12_PROF_COUNT("Rm.DirectDrawSrvFallbacks");
	}
	const bool prepared = useLegacy && PrepareDrawSrvMirror(commandList) &&
		DX12DrawSrvReplacementUtils::PrepareOrderedBatch(device.device, commandList, tlsPatches, batch);
	clearPatches();
	return prepared;
}

bool DX12ModPrepareDirectCallerDraw(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch)
{
	if (!commandList || commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || !draw.orderedSrvPatches ||
		draw.orderedSrvPatches->empty() || draw.requiresCallerPipeline || draw.callerPipeline || draw.blendFactorMask)
		return false;
	ScopedModDevice device(commandList);
	if (!device)
		return false;
	const std::array<DX12DirectDrawPatches, 1> patches{*draw.orderedSrvPatches};
	return DX12PrepareDirectDrawBatch(device.device, commandList, patches, batch);
}

bool DX12ModPrepareDirectDrawGroup(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, size_t first, size_t count, DX12OrderedDrawBatch &batch)
{
	if (!commandList || commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || count < 3 ||
		first > base.draws.size() || count > base.draws.size() - first)
		return false;
	ScopedModDevice device(commandList);
	if (!device)
		return false;
	std::vector<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>> merged;
	if (!base.drawSrvPatches.empty())
		merged.resize(count);
	std::vector<DX12DirectDrawPatches> patches(count);
	for (size_t index = 0; index < count; ++index) {
		const auto &draw = base.draws[first + index];
		if (!CanBatchIndexedDraw(draw) || !draw.orderedSrvPatches || draw.orderedSrvPatches->empty())
			return false;
		if (base.drawSrvPatches.empty()) {
			patches[index] = *draw.orderedSrvPatches;
		} else {
			CollectOrderedDrawSrvPatches(base, draw, merged[index]);
			patches[index] = merged[index];
		}
	}
	if (!DX12PrepareDirectDrawBatch(device.device, commandList, patches, batch))
		return false;
	DX12_PROF_COUNT("Rm.DirectDrawGroups");
	return true;
}

bool DX12ModPrepareDirectDrawRun(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, size_t first, size_t count, DX12OrderedDrawBatch &batch)
{
	if (!commandList || !CommandListHasReservedDirectHeap(commandList) ||
		commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || !count ||
		first > base.draws.size() || count > base.draws.size() - first)
		return false;
	ScopedModDevice device(commandList);
	if (!device)
		return false;
	std::vector<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>> merged;
	if (!base.drawSrvPatches.empty())
		merged.resize(count);
	std::array<DX12DirectDrawPatches, 32> stackPatches{};
	std::vector<DX12DirectDrawPatches> heapPatches;
	DX12DirectDrawPatches *patchesPtr = stackPatches.data();
	if (count > stackPatches.size()) {
		heapPatches.resize(count);
		patchesPtr = heapPatches.data();
	}
	bool anyPatch = false;
	for (size_t index = 0; index < count; ++index) {
		const auto &draw = base.draws[first + index];
		if (draw.requiresCallerPipeline || draw.callerPipeline || draw.blendFactorMask ||
			draw.deferToRenderPassEnd || draw.clearRenderTarget || draw.inlineCustomDraw)
			return false;
		if (base.drawSrvPatches.empty()) {
			if (draw.orderedSrvPatches && !draw.orderedSrvPatches->empty()) {
				patchesPtr[index] = *draw.orderedSrvPatches;
				anyPatch = true;
			}
		} else {
			CollectOrderedDrawSrvPatches(base, draw, merged[index]);
			patchesPtr[index] = merged[index];
			if (!merged[index].empty())
				anyPatch = true;
		}
	}
	if (!anyPatch)
		return false;
	if (!DX12PrepareDirectDrawBatch(device.device, commandList,
			std::span<const DX12DirectDrawPatches>(patchesPtr, count), batch))
		return false;
	DX12_PROF_COUNT("Rm.DirectDrawGroups");
	return true;
}

bool DX12ModPrepareDirectSinglePatchSet(ID3D12GraphicsCommandList *commandList,
	const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patchList, DX12OrderedDrawBatch &batch,
	ID3D12PipelineState *pipelineOverride)
{
	if (!commandList || !CommandListHasReservedDirectHeap(commandList) ||
		commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || patchList.empty())
		return false;
	ScopedModDevice device(commandList);
	if (!device)
		return false;
	const std::array<DX12DirectDrawPatches, 1> patches{patchList};
	return DX12PrepareDirectDrawBatch(device.device, commandList, patches, batch, pipelineOverride);
}

static bool DrawCompatibleWithDirectCallerPipeline(const DX12ModIaReplacement::DrawCall &draw)
{
	return !draw.callerRootSignature &&
		draw.graphicsRootCbvPatches.empty() &&
		!(draw.streamOutputOverride && draw.streamOutputOverride->Any());
}

bool DX12ModPrepareDirectOrderedDraw(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch)
{
	if (!commandList || !CommandListHasReservedDirectHeap(commandList) ||
		commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) ||
		!DrawCompatibleWithDirectCallerPipeline(draw))
		return false;
	ID3D12PipelineState *const pipelineOverride = draw.callerPipeline.Get();
	if (base.drawSrvPatches.empty()) {
		if (!draw.orderedSrvPatches || draw.orderedSrvPatches->empty())
			return false;
		return DX12ModPrepareDirectSinglePatchSet(commandList, *draw.orderedSrvPatches, batch, pipelineOverride);
	}
	std::vector<DX12ModIaReplacement::DrawSrvTablePatch> merged;
	CollectOrderedDrawSrvPatches(base, draw, merged);
	return DX12ModPrepareDirectSinglePatchSet(commandList, merged, batch, pipelineOverride);
}

bool DX12ModPrepareDeferredSrvBatch(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch)
{
	if (!commandList || commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return false;
	std::vector<DX12ModIaReplacement::DrawSrvTablePatch> merged;
	CollectOrderedDrawSrvPatches(base, draw, merged);
	if (merged.empty())
		return false;
	if (DrawCompatibleWithDirectCallerPipeline(draw) &&
		DX12ModPrepareDirectSinglePatchSet(commandList, merged, batch, draw.callerPipeline.Get()))
		return true;
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) ||
		!PrepareDrawSrvMirror(commandList))
		return false;
	ScopedModDevice device(commandList);
	if (!device)
		return false;
	std::array<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>, 2> patches{};
	patches[0] = std::move(merged);
	return DX12DrawSrvReplacementUtils::PrepareOrderedBatch(device.device, commandList, patches, batch);
}

bool DX12ModOrderedDrawBatchBindsPipeline(const DX12OrderedDrawBatch &batch)
{
	return batch.direct && DX12DirectDrawBatchBindsPipeline(*batch.direct);
}

void DX12ModBindOrderedDrawBatch(ID3D12GraphicsCommandList *commandList,
	const DX12OrderedDrawBatch &batch, size_t drawIndex)
{
	if (batch.direct) {
		DX12BindDirectDrawBatch(commandList, *batch.direct, drawIndex);
		return;
	}
	DX12DrawSrvReplacementUtils::BindOrderedBatch(commandList, batch, drawIndex);
}

void DX12ModRestoreOrderedDrawBatch(ID3D12GraphicsCommandList *commandList,
	const DX12OrderedDrawBatch &batch)
{
	if (batch.direct) {
		DX12RestoreDirectDrawBatch(commandList, *batch.direct);
		return;
	}
	DX12_PROF_STAGE_SCOPE(OrderedDrawRestore);
	DX12DrawSrvReplacementUtils::RestoreOriginalBindings(
		commandList, batch.originalBindings, true,
		batch.originalGraphicsTableMask, batch.originalComputeTableMask);
}


void DX12ModRestoreDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement::DrawSrvApplyState *applyState)
{
	DX12DrawSrvReplacementUtils::Restore(commandList, applyState);
}

void DX12ModRestoreDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement)
{
	DX12DrawSrvReplacementUtils::Restore(commandList, replacement);
}



void DX12ModFlushDrawSrvReplacement(ID3D12GraphicsCommandList *commandList)
{
	DX12DrawSrvReplacementUtils::FlushPendingRestore(commandList);
}





void DX12ModDropPendingDrawSrvRestore(ID3D12GraphicsCommandList *commandList)
{
	DX12DrawSrvReplacementUtils::DropPendingRestore(commandList);
}



bool DX12ModHasPendingDrawSrvRestore()
{
	// Plain volatile probe (same ordering argument as the pre-skin active
	// flag): a same-thread reader always observes its own writes in program
	// order, and a stale cross-thread value only changes how much work a
	// probe does, never its correctness.
	return InterlockedCompareExchange(&gDrawSrvPendingRestoreCount, 0, 0) != 0;
}

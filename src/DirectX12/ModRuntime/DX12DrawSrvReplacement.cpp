// DX12DrawSrvReplacement.cpp: draw SRV replacement entry points.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"
#include "DX12DirectDrawSrv.h"
#include "Core/DX12DirectDrawConfig.h"

static bool CommandListHasReservedDirectHeap(ID3D12GraphicsCommandList *commandList)
{
	if (!DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed))
		return false;
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(commandList);
	return runtime && runtime->cbvSrvUavHeapHasReservedSlots;
}

// A mirror swaps heaps and restores every bound table, including untouched
// siblings. An F10 observation gap can leave one of those handles stale.
static bool PrepareDrawSrvMirror(ID3D12GraphicsCommandList *list)
{
	const auto epoch = DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed);
	if (!(epoch & 1))
		return true;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->graphicsRootTableValidMask)
		return true;
	const auto &observed = state->srvObservations[0];
	if (observed.HasSignature(epoch) && observed.heap && !(state->graphicsRootTableValidMask & ~observed.roots))
		return true;
	if (list->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE)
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
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) ||
		!PrepareDrawSrvMirror(commandList))
		return false;
	ID3D12Device *device = AcquireModDevice(commandList);
	if (!device)
		return false;
	const bool applied = DX12DrawSrvReplacementUtils::ApplyPending(
		device, commandList, replacement, executeOriginalDraw);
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
	device->Release();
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
	DX12ModIaReplacement *state)
{
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy))
		return false;
	CollectOrderedDrawSrvPatches(base, draw, state->drawSrvPatches);
	return DX12ModApplyDrawSrvReplacement(commandList, state, true);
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
	ID3D12Device *device = AcquireModDevice(commandList);
	if (!device)
		return false;
	std::array<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>, 2> patches;
	CollectOrderedDrawSrvPatches(base, first, patches[0]);
	CollectOrderedDrawSrvPatches(base, second, patches[1]);
	if (useDirect) {
		const std::array<DX12DirectDrawPatches, 2> directPatches{patches[0], patches[1]};
		if (DX12PrepareDirectDrawBatch(device, commandList, directPatches, batch)) {
			device->Release();
			return true;
		}
		if (DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvStrict)) {
			device->Release();
			return false;
		}
		if (useLegacy)
			DX12_PROF_COUNT("Rm.DirectDrawSrvFallbacks");
	}
	const bool prepared = useLegacy && PrepareDrawSrvMirror(commandList) &&
		DX12DrawSrvReplacementUtils::PrepareOrderedBatch(device, commandList, patches, batch);
	device->Release();
	return prepared;
}

bool DX12ModPrepareDirectCallerDraw(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch)
{
	if (!commandList || commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || !draw.orderedSrvPatches ||
		draw.orderedSrvPatches->empty() || draw.requiresCallerPipeline || draw.callerPipeline || draw.blendFactorMask)
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	device.Attach(AcquireModDevice(commandList));
	if (!device)
		return false;
	const std::array<DX12DirectDrawPatches, 1> patches{*draw.orderedSrvPatches};
	return DX12PrepareDirectDrawBatch(device.Get(), commandList, patches, batch);
}

bool DX12ModPrepareDirectDrawGroup(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, size_t first, size_t count, DX12OrderedDrawBatch &batch)
{
	if (!commandList || commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || count < 3 ||
		first > base.draws.size() || count > base.draws.size() - first)
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	device.Attach(AcquireModDevice(commandList));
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
	if (!DX12PrepareDirectDrawBatch(device.Get(), commandList, patches, batch))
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
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	device.Attach(AcquireModDevice(commandList));
	if (!device)
		return false;
	std::vector<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>> merged;
	if (!base.drawSrvPatches.empty())
		merged.resize(count);
	std::vector<DX12DirectDrawPatches> patches(count);
	bool anyPatch = false;
	for (size_t index = 0; index < count; ++index) {
		const auto &draw = base.draws[first + index];
		if (draw.requiresCallerPipeline || draw.callerPipeline || draw.blendFactorMask ||
			draw.deferToRenderPassEnd || draw.clearRenderTarget || draw.inlineCustomDraw)
			return false;
		if (base.drawSrvPatches.empty()) {
			if (draw.orderedSrvPatches && !draw.orderedSrvPatches->empty()) {
				patches[index] = *draw.orderedSrvPatches;
				anyPatch = true;
			}
		} else {
			CollectOrderedDrawSrvPatches(base, draw, merged[index]);
			patches[index] = merged[index];
			if (!merged[index].empty())
				anyPatch = true;
		}
	}
	if (!anyPatch)
		return false;
	if (!DX12PrepareDirectDrawBatch(device.Get(), commandList, patches, batch))
		return false;
	DX12_PROF_COUNT("Rm.DirectDrawGroups");
	return true;
}

bool DX12ModPrepareDirectSinglePatchSet(ID3D12GraphicsCommandList *commandList,
	const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patchList, DX12OrderedDrawBatch &batch)
{
	if (!commandList || !CommandListHasReservedDirectHeap(commandList) ||
		commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || patchList.empty())
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	device.Attach(AcquireModDevice(commandList));
	if (!device)
		return false;
	const std::array<DX12DirectDrawPatches, 1> patches{patchList};
	return DX12PrepareDirectDrawBatch(device.Get(), commandList, patches, batch);
}

bool DX12ModPrepareDirectOrderedDraw(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch)
{
	if (!commandList || !CommandListHasReservedDirectHeap(commandList) ||
		commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) ||
		draw.requiresCallerPipeline || draw.callerPipeline || draw.blendFactorMask)
		return false;
	if (base.drawSrvPatches.empty()) {
		if (!draw.orderedSrvPatches || draw.orderedSrvPatches->empty())
			return false;
		return DX12ModPrepareDirectSinglePatchSet(commandList, *draw.orderedSrvPatches, batch);
	}
	std::vector<DX12ModIaReplacement::DrawSrvTablePatch> merged;
	CollectOrderedDrawSrvPatches(base, draw, merged);
	return DX12ModPrepareDirectSinglePatchSet(commandList, merged, batch);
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
	if (!draw.requiresCallerPipeline && !draw.callerPipeline && !draw.blendFactorMask &&
		DX12ModPrepareDirectSinglePatchSet(commandList, merged, batch))
		return true;
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy))
		return false;
	ID3D12Device *device = AcquireModDevice(commandList);
	if (!device)
		return false;
	std::array<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>, 2> patches{};
	patches[0] = std::move(merged);
	const bool prepared = PrepareDrawSrvMirror(commandList) &&
		DX12DrawSrvReplacementUtils::PrepareOrderedBatch(device, commandList, patches, batch);
	device->Release();
	return prepared;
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
	DX12DrawSrvReplacementUtils::RestoreOriginalBindings(commandList, batch.originalBindings, true);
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

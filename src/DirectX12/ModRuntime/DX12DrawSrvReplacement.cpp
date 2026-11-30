// DX12DrawSrvReplacement.cpp: draw SRV replacement entry points.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"



bool DX12ModApplyDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement,
	bool executeOriginalDraw)
{
	if (!commandList || !replacement || replacement->drawSrvPatches.empty() ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy))
		return false;
	ID3D12Device *device = AcquireModDevice(commandList);
	if (!device)
		return false;
	const bool applied = DX12DrawSrvReplacementUtils::ApplyPending(
		device, commandList, replacement, executeOriginalDraw);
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

bool DX12ModApplyOrderedDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base,
	const DX12ModIaReplacement::DrawCall &draw,
	DX12ModIaReplacement *state)
{
	state->drawSrvPatches = base.drawSrvPatches;
	if (draw.orderedSrvPatches) {
		for (const auto &patch : *draw.orderedSrvPatches) {
			const auto binding = DX12DrawSrvReplacementUtils::BindingKey(patch.binding, patch.compute);
			const auto existing = std::find_if(state->drawSrvPatches.begin(), state->drawSrvPatches.end(),
				[binding](const auto &candidate) {
					return DX12DrawSrvReplacementUtils::BindingKey(candidate.binding, candidate.compute) == binding;
				});
			if (existing == state->drawSrvPatches.end())
				state->drawSrvPatches.push_back(patch);
			else
				*existing = patch;
		}
	}
	return DX12ModApplyDrawSrvReplacement(commandList, state, true);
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



void DX12ModDropDrawSrvReplacementForHeapChange(ID3D12GraphicsCommandList *commandList)
{
	DX12DrawSrvReplacementUtils::DropPendingRestore(commandList);
}



void DX12ModForgetDrawSrvReplacementForCommandList(ID3D12GraphicsCommandList *commandList)
{
	DX12DrawSrvReplacementUtils::DropPendingRestore(commandList);
}



bool DX12ModHasPendingDrawSrvRestore()
{
	// Plain volatile probe (same ordering argument as the pre-skin active
	// flag): a same-thread reader always observes its own writes in program
	// order, and a stale cross-thread value only changes how much work a
	// probe does, never its correctness.
	return gDrawSrvPendingRestoreCount != 0;
}

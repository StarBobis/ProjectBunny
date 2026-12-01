#include "DX12ModRuntimeInternal.h"

Bunny::CpuCommandLists BuildKeyCommandLists(const Bunny::IniDocument &ini,
	const std::vector<Bunny::MigotoKeyBindingUtils::Binding> &bindings)
{
	std::vector<std::wstring> roots;
	for (const auto &binding : bindings)
		roots.insert(roots.end(), binding.runCommandLists.begin(), binding.runCommandLists.end());
	return Bunny::CompileCpuCommandLists(ini, std::move(roots));
}

bool DX12CommandListExecutor::RunKeyCommandPhase(const std::wstring &name, bool post, unsigned depth, IDXGISwapChain *swapChain)
{
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	return Bunny::RunCpuCommandPhase(gKeyCommandLists, name, post,
		[](const std::wstring &section) { return !IsRegisteredCustomShaderElement(section); },
		[&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) {
			const auto *snapshot = (action.kind == Bunny::CommandListActionKind::ResetPerFrameLimit ||
				action.kind == Bunny::CommandListActionKind::ResourceAssignment) ?
				LoadCommandExecutionRuntimeSnapshot() : nullptr;
			if (ApplyDx12CommandVmAction(vm, action, false, snapshot ? snapshot->frameLimits.get() : nullptr) || action.kind != Bunny::CommandListActionKind::ResourceAssignment)
				return;
			if (!device && swapChain && action.preparedResourceReference && !action.preparedResourceReference->target.empty())
				swapChain->GetDevice(IID_PPV_ARGS(&device));
			Bunny::ResourceCopyAdmission admission(snapshot ? snapshot->frameLimits.get() : nullptr, action.resource);
			if (!AssignNamedReference(action, device.Get(), nullptr, nullptr, {}, &admission))
				DX12_LOG("DX12ResourceAliasDiag", "event=unsupported_copy target=%S (no GPU context in Key)", action.value.c_str());
		}, depth);
}

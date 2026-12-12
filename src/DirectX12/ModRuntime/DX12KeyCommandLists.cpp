#include "DX12ModRuntimeInternal.h"

Bunny::CpuCommandLists BuildKeyCommandLists(const Bunny::IniDocument &ini,
	const std::vector<Bunny::MigotoKeyBindingUtils::Binding> &bindings, const Bunny::Presets &presets)
{
	std::vector<std::wstring> roots;
	for (const auto &binding : bindings)
		roots.insert(roots.end(), binding.runCommandLists.begin(), binding.runCommandLists.end());
	for (const auto &[name, preset] : presets)
		roots.insert(roots.end(), preset.binding.runCommandLists.begin(), preset.binding.runCommandLists.end());
	auto lists = Bunny::CompileCpuCommandLists(ini, std::move(roots), true);
	// Input and preset callbacks have no recording context. Do not run part
	// of a shader body or consume its allowance when its stages need a GPU.
	std::erase_if(lists, [](const auto &item) {
		if (!Bunny::IsCpuCustomShader(item.first))
			return false;
		const auto setsStage = [](const Bunny::CommandListAction &action) {
			return action.kind == Bunny::CommandListActionKind::SetShader;
		};
		return std::ranges::any_of(item.second.pre, setsStage) || std::ranges::any_of(item.second.post, setsStage);
	});
	for (auto &[name, list] : lists) {
		list.vm.resourceDeclared = DX12CpuResourceMatchFormatDeclared;
		list.vm.resourceProperty = DX12CpuResourceMatchFormat;
	}
	return lists;
}

bool DX12CommandListExecutor::RunKeyCommandPhase(const std::wstring &name, bool post, unsigned depth, IDXGISwapChain *swapChain)
{
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto *snapshot = LoadCommandExecutionRuntimeSnapshot();
	const auto *limits = snapshot ? snapshot->frameLimits.get() : nullptr;
	const auto runChild = [&](const Bunny::CommandListAction &action, bool childPost, const auto &run, MigotoCommandVmUtils::State &vm) {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, childPost, run, vm);
		const auto shader = Bunny::IniDocumentText::ToLower(action.commandList);
		if (!gKeyCommandLists.contains(shader))
			return true;
		auto *limit = Bunny::FindCommandFrameLimit(limits, shader);
		if (limit && !limit->Enter())
			return true;
		return run(false) && run(true);
	};
	return Bunny::RunCpuCommandPhase(gKeyCommandLists, name, post,
		[](const std::wstring &section) { return !IsRegisteredCustomShaderElement(section); },
		[&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) {
			if (ApplyDx12CommandVmAction(vm, action, false, limits) || action.kind != Bunny::CommandListActionKind::ResourceAssignment)
				return;
			const bool readsSource = action.poolReference ? !action.poolReference->source.name.empty() :
				action.preparedResourceReference && !action.preparedResourceReference->target.empty();
			if (!device && swapChain && readsSource) {
				const HRESULT hr = swapChain->GetDevice(IID_PPV_ARGS(&device));
				if (FAILED(hr) || !device) {
					device.Reset();
					DX12_LOG("DX12ResourceAliasDiag",
						"event=copy_device_unavailable,target=%S,phase=Key,hr=0x%08lx",
						action.value.c_str(), static_cast<unsigned long>(hr));
					return;
				}
			}
			Bunny::ResourceCopyAdmission admission(limits, action.resource);
			if (!AssignNamedReference(action, device.Get(), nullptr, nullptr, generation, &admission, &vm))
				DX12_LOG("DX12ResourceAliasDiag", "event=unsupported_copy target=%S phase=Key", action.value.c_str());
		}, depth, runChild);
}

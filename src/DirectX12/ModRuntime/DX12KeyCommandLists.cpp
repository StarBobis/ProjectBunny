#include "DX12ModRuntimeInternal.h"

Bunny::CpuCommandLists BuildKeyCommandLists(const Bunny::IniDocument &ini,
	const std::vector<Bunny::MigotoKeyBindingUtils::Binding> &bindings)
{
	std::vector<std::wstring> roots;
	for (const auto &binding : bindings)
		roots.insert(roots.end(), binding.runCommandLists.begin(), binding.runCommandLists.end());
	return Bunny::CompileCpuCommandLists(ini, std::move(roots));
}

bool DX12CommandListExecutor::RunKeyCommandPhase(const std::wstring &name, bool post, unsigned depth)
{
	return Bunny::RunCpuCommandPhase(gKeyCommandLists, name, post,
		[](const std::wstring &section) { return !IsRegisteredCustomShaderElement(section); },
		[](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) {
			if (!ApplyDx12CommandVmAction(vm, action, false) &&
				action.kind == Bunny::CommandListActionKind::ResourceAssignment && !RegisterResourceAlias(action))
				DX12_LOG("DX12ResourceAliasDiag", "event=unsupported_copy target=%S (no GPU context in Key)", action.value.c_str());
		}, depth);
}

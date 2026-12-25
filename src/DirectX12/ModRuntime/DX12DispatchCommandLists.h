#pragma once

#include "DX12CustomShaderElementState.h"

bool DX12CommandPhaseCurrent(UINT64 generation);
struct DX12IndirectDrawPlan;
class DX12PsoShaderInfo;
std::shared_ptr<const DX12IndirectDrawPlan> DX12CompileIndirectDrawPlanLocked(
	const std::vector<const Bunny::ShaderOverrideConfig *> &configs,
	const DX12PsoShaderInfo *shaderInfo = nullptr);
struct DX12DispatchPrograms;
std::shared_ptr<const DX12DispatchPrograms> DX12CompileDispatchPrograms(
	const Bunny::IniDocument &ini, const Bunny::ShaderOverrideMap &overrides,
	const Bunny::ShaderRegexMap &regexes, const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits, bool &computeRegexCommands, bool &usesResourceBindings,
	MigotoCommandVmUtils::GlobalVariables &declarations, const std::vector<std::wstring> &extraRoots = {});
void DX12CollectDispatchBindingProperties(const DX12DispatchPrograms &programs, unsigned &properties);
void DX12PublishDispatchProgramsLocked(std::shared_ptr<const DX12DispatchPrograms> programs);
bool DX12DispatchRegexHasCommandsLocked(const std::wstring &section);
struct DX12PreSkinComputeInvocation;
bool DX12RunNamedDispatchCommandList(
	ID3D12GraphicsCommandList *commandList, const std::wstring &commandListName, UINT64 generation,
	const std::array<UINT, 3> &groups, DX12PreSkinComputeInvocation &invocation);

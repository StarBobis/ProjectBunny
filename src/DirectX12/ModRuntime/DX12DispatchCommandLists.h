#pragma once

#include "DX12CustomShaderElementState.h"

struct DX12DispatchPrograms;
std::shared_ptr<const DX12DispatchPrograms> DX12CompileDispatchPrograms(
	const Bunny::IniDocument &ini, const Bunny::ShaderOverrideMap &overrides,
	const Bunny::ShaderRegexMap &regexes, const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CustomShaderFrameLimits> frameLimits, bool &computeRegexCommands, bool &usesResourceBindings);
void DX12PublishDispatchProgramsLocked(std::shared_ptr<const DX12DispatchPrograms> programs);
bool DX12DispatchRegexHasCommandsLocked(const std::wstring &section);

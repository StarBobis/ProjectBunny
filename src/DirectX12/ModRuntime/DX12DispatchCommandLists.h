#pragma once

#include "Config/DX12Config.h"

struct DX12DispatchPrograms;
std::shared_ptr<const DX12DispatchPrograms> DX12CompileDispatchPrograms(
	const Bunny::IniDocument &ini, const Bunny::ShaderOverrideMap &overrides,
	const Bunny::ShaderRegexMap &regexes, bool &computeRegexCommands);
void DX12PublishDispatchProgramsLocked(std::shared_ptr<const DX12DispatchPrograms> programs);
bool DX12DispatchRegexHasCommandsLocked(const std::wstring &section);

#pragma once

#include "Config/DX12Config.h"
#include "MigotoKeyBindingUtils.hpp"

namespace Bunny {

struct Preset {
	std::shared_ptr<migoto::PresetTriggerState> triggers = std::make_shared<migoto::PresetTriggerState>();
	MigotoKeyBindingUtils::Binding binding;
};

using Presets = std::map<std::wstring, Preset>;

Presets BindPresetCommands(IniDocument &ini, std::vector<std::wstring> &warnings);
void ReadPresetSettings(Presets &presets, const IniDocument &ini, std::vector<std::wstring> &warnings,
	unsigned huntingMode, MigotoCommandVmUtils::GlobalVariables &declarations);

template<class Run, class Clock>
void UpdatePresets(Presets &presets, MigotoKeyBindingUtils::FrameState &state, Run run, Clock clock)
{
	for (auto &[name, preset] : presets) {
		const bool requested = preset.triggers->Consume();
		auto &binding = preset.binding;
		if (requested == binding.active || (requested && !MigotoKeyBindingUtils::ConditionActive(binding)))
			continue;
		binding.active = requested;
		MigotoKeyBindingUtils::ScheduleVariables(binding, state, 0, !requested, requested, clock());
		if (!binding.runCommandLists.empty())
			run(binding.runCommandLists.front(), !requested);
	}
}

} // namespace Bunny

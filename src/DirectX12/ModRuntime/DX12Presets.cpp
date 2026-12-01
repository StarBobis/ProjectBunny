#include "DX12ModRuntimeInternal.h"

namespace Bunny {

// The same INI command can be compiled by the draw, Dispatch and Present
// executors. Keep a single signal identity across those copies and retain its
// original generation when a command list survives a reload.
Presets BindPresetCommands(IniDocument &ini, std::vector<std::wstring> &warnings)
{
	Presets presets;
	for (const auto &section : ini.Sections()) {
		if (MigotoIniCommandListUtils::StartsWithI(section.name, L"Preset"))
			presets.try_emplace(IniDocumentText::ToLower(section.name));
	}
	if (presets.empty())
		return presets;
	for (auto &section : ini.mSections) {
		for (auto &entry : section.entries) {
			if (!entry.hasEquals)
				continue;
			auto key = IniDocumentText::ToLower(entry.key);
			if (key.starts_with(L"post ") || key.starts_with(L"pre "))
				key = IniDocumentText::Trim(key.substr(key.find(L' ') + 1));
			if (key != L"preset" && key != L"exclude_preset")
				continue;
			const auto name = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
			const auto prefixed = L"preset" + name;
			auto found = presets.end();
			if (!entry.iniNamespace.empty()) {
				found = presets.find(IniDocumentText::ToLower(IniDocumentText::MakeNamespacedSectionName(prefixed, entry.iniNamespace)));
				if (found == presets.end() && name.starts_with(L"preset"))
					found = presets.find(IniDocumentText::ToLower(IniDocumentText::MakeNamespacedSectionName(name, entry.iniNamespace)));
			}
			if (found == presets.end())
				found = presets.find(prefixed);
			if (found == presets.end())
				found = presets.find(name);
			if (found == presets.end()) {
				warnings.push_back(section.name + L": unknown preset " + entry.value);
				continue;
			}
			entry.presetCommand = std::make_shared<PresetCommand>(found->second.triggers, key == L"exclude_preset");
		}
	}
	return presets;
}

void ReadPresetSettings(Presets &presets, const IniDocument &ini, std::vector<std::wstring> &warnings,
	unsigned huntingMode, MigotoCommandVmUtils::GlobalVariables &declarations)
{
	using Vm = MigotoCommandVmUtils;
	using Keys = MigotoKeyBindingUtils;
	for (auto &[name, preset] : presets) {
		const auto &section = *ini.FindSection(name.c_str());
		auto &binding = preset.binding;
		binding.section = name;
		auto setting = [&](const wchar_t *key) { return section.FindGlobalSetting(key); };
		auto value = [](const IniEntry &e) { return IniDocumentText::ToLower(IniDocumentText::Trim(e.value)); };

		std::map<std::wstring, Keys::VariableValues> targets;
		for (const auto &entry : section.entries) {
			if (!entry.hasEquals)
				continue;
			auto key = IniDocumentText::ToLower(entry.key);
			migoto::IniParameterName parameter;
			const bool iniParam = migoto::ParseIniParameterName(key.c_str(), parameter);
			if (!iniParam && !key.starts_with(L"$"))
				continue;
			if (setting(key.c_str()) != &entry)
				continue;
			Vm::ExpressionContext context;
			context.iniNamespace = entry.iniNamespace;
			context.initializing = &declarations;
			auto found = Vm::FindGlobal(declarations, key, entry.iniNamespace);
			if ((!iniParam && found == declarations.values.end()) || Vm::IsLockedGlobal(context, key)) {
				warnings.push_back(name + L": unavailable override target " + key);
				continue;
			}
			auto text = value(entry);
			float number;
			if (!migoto::ReadIniFloatLiteral(text.c_str(), number)) {
				const auto parsed = Vm::ReadStaticIniExpression(text, entry.iniNamespace, huntingMode, &declarations);
				if (!parsed) {
					warnings.push_back(name + L": invalid scalar " + entry.value);
					continue;
				}
				number = *parsed;
			}
			if (number == FLT_MAX)
				continue;
			auto target = iniParam ? Vm::NormalizeVariableName(key) : found->first;
			auto &variable = targets[target];
			variable.target = target;
			variable.fixedTarget = number;
		}
		for (auto &[target, variable] : targets)
			binding.variables.push_back(std::move(variable));

		for (auto key : {L"transition", L"release_transition", L"transition_type", L"release_transition_type"})
			if (const auto *entry = setting(key))
				Keys::ReadTransitions(binding, key, value(*entry), entry->iniNamespace, &warnings, huntingMode, &declarations);
		if (const auto *entry = setting(L"condition")) {
			auto text = value(*entry);
			if (text.size() >= MAX_PATH)
				text.resize(MAX_PATH - 1);
			bool usesWindow = false;
			if (Vm::ValidKeyCondition(text, entry->iniNamespace, usesWindow, &declarations)) {
				binding.condition = std::move(text);
				binding.conditionNamespace = entry->iniNamespace;
				if (usesWindow)
					declarations.referencedFrameVariable = true;
			} else {
				warnings.push_back(name + L": invalid condition " + entry->value);
			}
		}
		if (const auto *entry = setting(L"run")) {
			const auto command = value(*entry);
			auto child = IniDocumentText::MakeNamespacedSectionName(command, entry->iniNamespace);
			if (!ini.FindSection(child.c_str()))
				child = command;
			if ((command.starts_with(L"commandlist") || command.starts_with(L"builtincommandlist")) && ini.FindSection(child.c_str()))
				binding.runCommandLists.push_back(std::move(child));
			else
				warnings.push_back(name + L": unknown command list " + entry->value);
		}
		if (const auto *entry = setting(L"unique_triggers_required")) {
			const auto count = Vm::ReadStaticIniInteger(value(*entry), entry->iniNamespace, huntingMode, &declarations);
			if (count)
				preset.triggers->unique_triggers_required = static_cast<unsigned>(*count);
			else
				warnings.push_back(name + L": invalid unique_triggers_required " + entry->value);
		}
	}
}

} // namespace Bunny

// Only draw-triggered elements with preset commands need to retain both phases.
// The same parsed INI entries supply the signal identity to every executor.
void BindDeferredPresetBodies(const Bunny::IniDocument &ini, DX12CustomShaderElementMap &elements)
{
	std::vector<std::wstring> roots;
	for (const auto &[name, spec] : elements) {
		const auto *section = ini.FindSection(name.c_str());
		if (!spec.callerGraphics && spec.hasStage[0] && spec.hasStage[4] && section &&
			std::ranges::any_of(section->entries, [](const auto &entry) { return bool(entry.presetCommand); }))
			roots.push_back(name);
	}
	using Bodies = std::unordered_map<std::wstring, Bunny::PhasedCommandList>;
	auto bodies = Bunny::CompilePhasedCommandLists<Bodies>(ini, std::move(roots), true,
		[](const auto &) { return true; },
		[](const auto &action) { return action.kind != Bunny::CommandListActionKind::Run; });
	for (auto &[name, spec] : elements) {
		if (const auto found = bodies.find(Bunny::IniDocumentText::ToLower(name)); found != bodies.end()) {
			const auto isDraw = [](const auto &action) {
				using Kind = Bunny::CommandListActionKind;
				return action.kind == Kind::Draw || action.kind == Kind::DrawIndexed || Bunny::IsAutomaticDraw(action.kind) ||
					Bunny::IsIndirectGraphicsDraw(action.kind) ||
					action.kind == Kind::DrawFromCaller || action.kind == Kind::DrawIndexedFromCaller;
			};
			spec.hasDrawCommand |= std::ranges::any_of(found->second.pre, isDraw) || std::ranges::any_of(found->second.post, isDraw);
			spec.deferredPresetBody = std::make_shared<Bunny::PhasedCommandList>(found->second);
		}
	}
}

bool DX12CommandListExecutor::PrepareDeferredPresetDraw(const Bunny::PhasedCommandList &body,
	DX12ModIaReplacement::CustomElementRecord &record)
{
	using Kind = Bunny::CommandListActionKind;
	// The unphased game recorder already rejects indirect pre actions. The
	// deferred body also owns explicit post actions, including post-only draws.
	if (std::ranges::any_of(body.post, [](const auto &action) { return Bunny::IsIndirectGraphicsDraw(action.kind); }))
		return false;
	CommandVmRunScope scope(&mVm, false);
	bool drew = false;
	const auto runPhase = [&](const auto &actions) {
		for (const auto &action : actions) {
			if (action.kind == Kind::SignalPreset) {
				if (mVm.Active() && action.presetCommand)
					record.presetCommands.push_back(action.presetCommand);
			} else if (action.kind == Kind::ControlFlow || action.kind == Kind::LocalVariableAssignment) {
				ApplyDx12CommandVmAction(mVm, action, false);
			} else if (!mVm.Active()) {
				continue;
			} else if (action.kind == Kind::VariableAssignment) {
				const auto name = MigotoCommandVmUtils::ExtractVariableName(action.key);
				if (MigotoCommandVmUtils::FindLocal(mVm.Context(action.iniNamespace), name))
					mVm.Assign(action.key, action.value, action.iniNamespace);
			} else if (action.kind == Kind::HandlingAbort) {
				return false;
			} else if (!drew && action.kind == Kind::Draw) {
				DX12ModIaReplacement::DrawCall draw;
				if (ResolveDraw(action, draw) && draw.count && (!draw.explicitInstances || draw.instanceCount)) {
					record.drawCount = draw.count;
					record.drawStart = draw.start;
					record.drawInstanceCount = draw.explicitInstances ? draw.instanceCount : 1;
					record.drawFirstInstance = draw.firstInstance;
					drew = true;
				}
			}
		}
		return true;
	};
	const bool completed = runPhase(body.pre) && runPhase(body.post);
	return drew || (completed && !record.spec.hasDrawCommand);
}

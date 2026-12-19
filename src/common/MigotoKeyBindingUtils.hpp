#pragma once

#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <sstream>
#include <string>
#include <vector>
#include <type_traits>

#include "DirectX12/DX12Runtime.h"
#include "MigotoCommandVmUtils.hpp"
#include "MigotoInputCombination.h"
#include "IniKeyCycle.h"
#include "IniInputDelay.h"
#include "IniOverrideTransition.h"
#include <map>
#include <unordered_set>

namespace Bunny {

class MigotoKeyBindingUtils
{
public:
	enum class BindingType
	{
		Activate,
		Hold,
		Toggle,
		Cycle
	};

	struct OverrideStep
	{
		std::wstring expression;
		std::optional<float> fixed;

		bool Empty() const { return !fixed && expression.empty(); }

		float Value(const std::wstring &iniNamespace) const
		{
			if (fixed)
				return *fixed;
			MigotoCommandVmUtils::ExpressionContext context;
			context.iniNamespace = iniNamespace;
			return static_cast<float>(MigotoCommandVmUtils::EvaluateExpression(context, expression));
		}
	};

	class VariableValues
	{
	public:
		std::wstring name;
		std::wstring iniNamespace;
		std::vector<OverrideStep> values;
		std::wstring target;
		std::optional<float> savedValue;
	};

	class Trigger
	{
	public:
		std::wstring text;
		bool reverse = false;
		migoto::InputCombination combination;
		bool wasDown = false;
		bool physicalDown = false;
		bool injectedDown = false;
		bool deliveredDown = false;
		migoto::InputDelayState delayState;
	};

	struct TransitionSettings
	{
		std::vector<int> durations;
		std::vector<migoto::TransitionType> curves;

		size_t Count() const { return (std::max)(durations.size(), curves.size()); }
	};

	struct FrameState
	{
		struct IdleIndex
		{
			struct CondGuardVk
			{
				int vk = -1;
				std::wstring varName;
				std::wstring qualifiedName;
				size_t fastSlot = MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved;
			};
			const void *bindingsData = nullptr;
			size_t bindingsCount = 0;
			uintptr_t frontTriggers = 0;
			uintptr_t backTriggers = 0;
			std::uint64_t resolvedFastRevision = 0;
			bool built = false;
			bool hasUnguardedTrigger = false;
			bool anyTriggerActive = true;
			std::vector<int> guardVks;
			std::vector<CondGuardVk> condGuardVks;
		};

		std::map<std::wstring, migoto::OverrideTransitionValue> pending;
		std::map<std::wstring, migoto::OverrideSavedValue> saves;
		IdleIndex idleIndex;

		ULONGLONG lastTick = 0;

		ULONGLONG ObserveTime(ULONGLONG now)
		{
			// A deferred input sample can precede a transition already advanced by input injection.
			lastTick = (std::max)(lastTick, now);
			return lastTick;
		}

		float Target(const std::wstring &name) const
		{
			const auto it = pending.find(name);
			if (it != pending.end() && it->second.time != -1)
				return it->second.target;
			return static_cast<float>(MigotoCommandVmUtils::LookupVariable({}, name));
		}

		void Update(ULONGLONG now)
		{
			now = ObserveTime(now);
			for (auto it = pending.begin(); it != pending.end();) {
				auto &transition = it->second;
				MigotoCommandVmUtils::SetScopedGlobal({}, it->first, transition.Update(now));
				if (transition.time == -1)
					it = pending.erase(it);
				else
					++it;
			}
		}
	};

	class Binding
	{
	public:
		std::wstring section;
		std::wstring originalSection;
		std::wstring condition;
		std::wstring conditionNamespace;
		BindingType type = BindingType::Activate;
		migoto::InputDisableScope inputScope = migoto::InputDisableScope::ALL;
		std::vector<Trigger> triggers;
		std::vector<VariableValues> variables;
		std::vector<std::wstring> runCommandLists;
		bool active = false;
		migoto::KeyCycleCursor cycle;
		std::vector<std::wstring> cycleConditions;
		TransitionSettings press, release;
		migoto::InputDelays delays;
	};

	// Optional per-press diagnostic sink. Registered by the DX12 runtime in
	// diagnostic (TIMING) builds so that hotkey edges, condition gating and
	// the resulting variable state can be traced from d3d12_log.txt. A null
	// sink keeps production overhead at exactly zero.
	using KeyPressSink = void (*)(
		const wchar_t *section, const wchar_t *keyText, int type,
		const wchar_t *direction, const wchar_t *conditionText,
		int conditionActive, const wchar_t *variablesState);
	inline static KeyPressSink g_keyPressSink = nullptr;

	static void SetKeyPressSink(KeyPressSink sink)
	{
		g_keyPressSink = sink;
	}

	static void ParseSections(const IniDocument &ini, std::vector<Binding> *bindings,
		std::vector<std::wstring> *warnings = nullptr)
	{
		if (!bindings)
			return;
		*bindings = ReadIniParamOverrides(ini, warnings);
		ReadInputBindings(ini, *bindings, warnings);
	}

	// Like DX11, snapshot Key options and IniParams after global declarations and before Constants runs.
	static std::vector<Binding> ReadIniParamOverrides(const IniDocument &ini, std::vector<std::wstring> *warnings,
		std::optional<unsigned> huntingMode = {}, MigotoCommandVmUtils::GlobalVariables *declarations = nullptr)
	{
		std::vector<Binding> bindings;
		std::vector<const IniSection *> sections;
		for (const auto &section : ini.Sections()) {
			if (StartsWithI(section.name, L"Key"))
				sections.push_back(&section);
		}
		// DX11 registers listeners in case-insensitive section-name order.
		// A pre callback can change the condition of the next listener.
		std::sort(sections.begin(), sections.end(), [](const IniSection *a, const IniSection *b) {
			return _wcsicmp(a->name.c_str(), b->name.c_str()) < 0;
		});
		for (const auto *keySection : sections) {
			const auto &section = *keySection;
			if (!section.FindFirstSetting(L"key") && !section.FindFirstSetting(L"back")) {
				if (warnings)
					warnings->push_back(section.name + L": missing key");
				continue;
			}
			auto &binding = bindings.emplace_back();
			binding.section = section.name;
			binding.inputScope = section.inputScope;
			binding.originalSection = section.originalName.empty() ? section.name : section.originalName;
			if (const auto *type = section.FindFirstSetting(L"type")) {
				bool recognized = true;
				binding.type = ParseBindingType(type->value, &recognized);
				if (!recognized && warnings)
					warnings->push_back(section.name + L": unknown key type: " + type->value);
			}
			const auto delay = [&](const wchar_t *key) {
				return ReadStaticIntegerSetting(section.FindFirstSetting(key), huntingMode, declarations, warnings).value_or(0);
			};
			binding.delays = {delay(L"delay"), delay(L"release_delay")};
			if (binding.type == BindingType::Cycle) {
				const auto flag = [&](const wchar_t *key) {
					const auto *entry = section.FindFirstSetting(key);
					if (!entry)
						return true;
					const auto value = MigotoCommandVmUtils::ReadStaticIniBoolean(IniDocumentText::ToLower(entry->value),
						entry->iniNamespace, huntingMode, declarations);
					if (!value && warnings)
						warnings->push_back(section.name + L": invalid " + key + L": " + entry->value);
					return value.value_or(true);
				};
				binding.cycle.wrap = flag(L"wrap");
				binding.cycle.smart = flag(L"smart");
			}

			std::map<std::wstring, VariableValues> parameters;
			for (const auto &entry : section.entries) {
				migoto::IniParameterName parameter;
				if (!entry.hasEquals || !migoto::ParseIniParameterName(entry.key.c_str(), parameter))
					continue;
				const auto *setting = section.FindFirstSetting(entry.key.c_str());
				if (!setting)
					continue;
				const auto target = std::wstring(1, parameter.component) + std::to_wstring(parameter.index);
				const auto text = IniDocumentText::ToLower(IniDocumentText::Trim(setting->value));
				const bool cycle = binding.type == BindingType::Cycle;
				const auto fields = cycle ? SplitCommaValues(text) : std::vector<std::wstring>{text};
				std::vector<OverrideStep> steps;
				for (const auto &field : fields) {
					std::optional<float> number;
					if (cycle) {
						// DX11's cycle parser accepts the numeric prefix of a field.
						float value;
						if (swscanf_s(field.c_str(), L"%f", &value) == 1)
							number = value;
					} else {
						number = MigotoCommandVmUtils::ReadStaticIniFloat(field, setting->iniNamespace, huntingMode, declarations);
					}
					if (!number && !field.empty() && warnings)
						warnings->push_back(section.name + L": invalid " + entry.key + L"=" + field);
					if (number == FLT_MAX)
						number.reset();
					steps.push_back({{}, number});
				}
				if (!cycle && steps.front().Empty())
					continue;
				// Different spellings of a component share one transition and one saved value.
				auto &variable = parameters[target];
				variable.name = variable.target = target;
				variable.values = std::move(steps);
			}
			for (auto &[name, variable] : parameters)
				binding.variables.push_back(std::move(variable));
			for (auto key : {L"transition", L"release_transition", L"transition_type", L"release_transition_type"})
				if (const auto *entry = section.FindFirstSetting(key))
					ReadTransitions(binding, key, entry->value, entry->iniNamespace, warnings, huntingMode, declarations);
		}
		return bindings;
	}

	static void ReadInputBindings(const IniDocument &ini, std::vector<Binding> &bindings,
		std::vector<std::wstring> *warnings,
		MigotoCommandVmUtils::GlobalVariables *declaredGlobals = nullptr)
	{
		for (auto &binding : bindings) {
			const auto &section = *ini.FindSection(binding.section.c_str());
			bool haveCondition = false;
			bool usesWindowSnapshot = false;
			std::unordered_set<std::wstring> seenVariables;
			int frameVarMask = 0;
			for (const IniEntry &entry : section.entries) {
				if (!entry.hasEquals)
					continue;
				std::wstring key = IniDocumentText::ToLower(IniDocumentText::Trim(entry.key));
				std::wstring value = IniDocumentText::Trim(entry.value);
				if (key == L"condition") {
					if (haveCondition || value.empty())
						continue;
					haveCondition = true;
					binding.conditionNamespace = entry.iniNamespace;
					binding.condition = IniDocumentText::ToLower(value);
					auto validate = [&](std::wstring &condition) {
						if (!condition.empty() && !MigotoCommandVmUtils::ValidKeyCondition(condition, entry.iniNamespace, usesWindowSnapshot, declaredGlobals, &frameVarMask)) {
							if (warnings)
								warnings->push_back(section.name + L": invalid condition: " + condition);
							condition.clear();
						}
					};
					if (binding.type == BindingType::Cycle) {
						binding.cycleConditions = SplitCommaValues(binding.condition);
						for (auto &condition : binding.cycleConditions)
							validate(condition);
					} else {
						if (binding.condition.size() >= MAX_PATH) {
							if (warnings)
								warnings->push_back(section.name + L": condition exceeds MAX_PATH");
							binding.condition.resize(MAX_PATH - 1);
						}
						validate(binding.condition);
					}
					continue;
				}
				if (key == L"key" || key == L"back") {
					const bool reverse = key == L"back";
					if (reverse && binding.type != BindingType::Cycle)
						continue;
					Trigger trigger{value, reverse};
					if (!trigger.combination.Parse(value)) {
						if (warnings)
							warnings->push_back(section.name + L": invalid " + key + L": " + value);
					} else if (!trigger.combination.Empty()) {
						binding.triggers.push_back(std::move(trigger));
					}
					continue;
				}
				if (key == L"run") {
					if (section.FindFirstSetting(L"run") != &entry)
						continue;
					const bool cycle = binding.type == BindingType::Cycle;
					const auto values = cycle ? SplitCommaValues(value) : std::vector<std::wstring>{value};
					for (const auto &item : values) {
						const auto *child = FindRunCommandList(ini, item, entry.iniNamespace, true);
						if (!child && !item.empty() && warnings)
							warnings->push_back(binding.section + L": unknown command list " + item);
						if (child || cycle)
							binding.runCommandLists.push_back(child ? child->name : L"");
					}
					continue;
				}
				if (!key.empty() && key[0] == L'$') {
					VariableValues variable;
					variable.name = MigotoCommandVmUtils::ExtractVariableName(key);
					variable.iniNamespace = entry.iniNamespace;
					MigotoCommandVmUtils::ExpressionContext context;
					context.iniNamespace = variable.iniNamespace;
					context.initializing = declaredGlobals;
					if (MigotoCommandVmUtils::IsLockedGlobal(context, variable.name)) {
						if (warnings)
							warnings->push_back(binding.section + L": locked global cannot be modified by key binding: " + variable.name);
						continue;
					}
					if (declaredGlobals && !variable.name.empty() && !MigotoCommandVmUtils::IsDeclaredGlobal(context, variable.name)) {
						if (warnings)
							warnings->push_back(binding.section + L": undeclared variable " + variable.name);
					}
					variable.target = MigotoCommandVmUtils::ResolveGlobalName(variable.name, variable.iniNamespace);
					if (variable.name.empty() || !seenVariables.insert(variable.target).second)
						continue;
					if (binding.type == BindingType::Cycle) {
						for (auto &field : SplitCommaValues(value))
							variable.values.push_back({std::move(field), {}});
					} else {
						variable.values.push_back({value, {}});
					}
					binding.variables.push_back(std::move(variable));
					continue;
				}
			}

			auto &triggers = binding.triggers;
			if (!triggers.empty()) {
				if (usesWindowSnapshot)
					MigotoCommandVmUtils::VariableStore::frameVariableReferenced.fetch_or(
						frameVarMask ? frameVarMask : MigotoCommandVmUtils::kFrameVarAll, std::memory_order_release);
				// DX11 registers all cycle-back callbacks before forward callbacks.
				if (binding.type == BindingType::Cycle)
					std::stable_partition(triggers.begin(), triggers.end(), [](const Trigger &t) { return t.reverse; });
			}
		}
		std::erase_if(bindings, [](const Binding &binding) { return binding.triggers.empty(); });
	}

	template<class ReadKey>
	static bool ReadCombinedKey(migoto::VirtualKeySnapshot &keyboard, ReadKey read, int vk)
	{
		if (keyboard.Down(vk, read))
			return true;
		switch (vk) {
		case VK_CONTROL: return keyboard.Down(VK_LCONTROL, read) || keyboard.Down(VK_RCONTROL, read);
		case VK_SHIFT: return keyboard.Down(VK_LSHIFT, read) || keyboard.Down(VK_RSHIFT, read);
		case VK_MENU: return keyboard.Down(VK_LMENU, read) || keyboard.Down(VK_RMENU, read);
		default: return false;
		}
	}

	static bool IsModifierVk(int vk)
	{
		return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
			vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
			vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
			vk == VK_LWIN || vk == VK_RWIN;
	}

	static std::wstring NormalizeChordSeparators(const std::wstring &text)
	{
		std::wstring result;
		bool space = false;
		for (const auto c : text) {
			if (std::iswspace(c)) {
				space = true;
				continue;
			}
			if (space && !result.empty() && result.back() != L'>' && c != L'>')
				result += L' ';
			result += c;
			space = false;
		}
		return result;
	}

	// Returns a positive keyboard VK that MUST be down for this chord to be active,
	// preferring a non-modifier VK so held game modifiers do not wake the slow scan.
	// Returns -1 for pure-gamepad, inverted-only, or empty chords.
	static int FindGuardVk(const std::wstring &text)
	{
		if (text.empty())
			return -1;
		int preferred = -1;
		int fallback = -1;
		auto accept = [&](const wchar_t *token) -> bool {
			bool inverted = false;
			int vk = migoto::ParseKeyboardButton(token, inverted);
			const wchar_t *name = inverted ? token + 3 : token;
			if (vk < 0 && !_wcsnicmp(name, L"VK_", 3)) {
				name += 3;
				vk = ParseVKey(name);
			}
			if (vk < 0 && !_wcsicmp(name, L"esc"))
				vk = VK_ESCAPE;
			if (vk >= 0) {
				if (!inverted) {
					if (!IsModifierVk(vk) && preferred < 0)
						preferred = vk;
					if (fallback < 0)
						fallback = vk;
				}
				return true;
			}
			migoto::XInputButtonBinding pad;
			return pad.Parse(token);
		};
		if (!accept(text.c_str())) {
			preferred = -1;
			fallback = -1;
			if (!migoto::VisitInputChord(NormalizeChordSeparators(text).c_str(), accept))
				return -1;
		}
		return preferred >= 0 ? preferred : fallback;
	}

	// Extracts a required non-zero global variable from a top-level conjunction condition
	// (e.g. "$active == 1", "$active > 0", "$active == 1 && $menu == 1"). Returns false if
	// the condition has top-level `||` or no simple positive `$var` conjunct.
	static bool ExtractRequiredNonZeroGlobal(const std::wstring &condition, const std::wstring &iniNamespace,
		std::wstring &outName, std::wstring &outQualified)
	{
		if (condition.empty())
			return false;
		// Reject any top-level `||` or `!` wrapping the expression.
		int parenDepth = 0;
		std::vector<std::wstring_view> terms;
		size_t termStart = 0;
		for (size_t i = 0; i < condition.size(); ++i) {
			const wchar_t ch = condition[i];
			if (ch == L'(')
				++parenDepth;
			else if (ch == L')') {
				if (parenDepth == 0)
					return false;
				--parenDepth;
			} else if (parenDepth == 0 && i + 1 < condition.size()) {
				if (ch == L'|' && condition[i + 1] == L'|')
					return false;
				if (ch == L'&' && condition[i + 1] == L'&') {
					terms.push_back(std::wstring_view(condition).substr(termStart, i - termStart));
					++i;
					termStart = i + 1;
				}
			}
		}
		if (parenDepth != 0)
			return false;
		terms.push_back(std::wstring_view(condition).substr(termStart));

		auto trimView = [](std::wstring_view sv) {
			while (!sv.empty() && iswspace(sv.front()))
				sv.remove_prefix(1);
			while (!sv.empty() && iswspace(sv.back()))
				sv.remove_suffix(1);
			return sv;
		};
		for (auto term : terms) {
			term = trimView(term);
			while (term.size() >= 2 && term.front() == L'(' && term.back() == L')') {
				int d = 0;
				bool wrapsAll = true;
				for (size_t k = 0; k + 1 < term.size(); ++k) {
					if (term[k] == L'(') ++d;
					else if (term[k] == L')') --d;
					if (d == 0) { wrapsAll = false; break; }
				}
				if (!wrapsAll)
					break;
				term = trimView(term.substr(1, term.size() - 2));
			}
			if (term.size() < 2 || term.front() != L'$')
				continue;
			const size_t varEnd = migoto::VariableTokenEnd(term, 1, true);
			if (varEnd <= 1)
				continue;
			const std::wstring_view rest = trimView(term.substr(varEnd));
			bool requiresNonZero = false;
			if (rest.empty()) {
				requiresNonZero = true;
			} else if (rest.starts_with(L"==") || rest.starts_with(L"!=") || rest.starts_with(L">=") || rest.starts_with(L">")) {
				const size_t opLen = (rest.size() >= 2 && rest[1] == L'=') ? 2 : 1;
				const std::wstring_view rhs = trimView(rest.substr(opLen));
				float val = 0.0f;
				size_t numLen = 0;
				if (!rhs.empty() && (iswdigit(rhs.front()) || rhs.front() == L'.') &&
					migoto::ReadExpressionNumber(rhs, val, numLen, true) && numLen == rhs.size()) {
					if (rest.starts_with(L"=="))
						requiresNonZero = (val != 0.0f);
					else if (rest.starts_with(L"!="))
						requiresNonZero = (val == 0.0f);
					else if (rest.starts_with(L">="))
						requiresNonZero = (val > 0.0f);
					else if (rest.starts_with(L">"))
						requiresNonZero = (val >= 0.0f);
				}
			}
			if (requiresNonZero) {
				std::wstring lower = IniDocumentText::ToLower(std::wstring(term.substr(0, varEnd)));
				if (lower.find(L'[') != std::wstring::npos)
					continue;
				outName = lower;
				outQualified = (lower.size() > 1 && lower[1] != L'\\' && !iniNamespace.empty())
					? migoto::NamespacedVariable(lower, iniNamespace)
					: std::wstring{};
				return true;
			}
		}
		return false;
	}

	static void EnsureIdleIndex(const std::vector<Binding> &bindings, FrameState &state)
	{
		auto &idx = state.idleIndex;
		const uintptr_t frontTriggers = bindings.empty() ? 0 : reinterpret_cast<uintptr_t>(bindings.front().triggers.data());
		const uintptr_t backTriggers = bindings.empty() ? 0 : reinterpret_cast<uintptr_t>(bindings.back().triggers.data());
		if (idx.built && idx.bindingsData == bindings.data() && idx.bindingsCount == bindings.size() &&
			idx.frontTriggers == frontTriggers && idx.backTriggers == backTriggers)
			return;
		idx.bindingsData = bindings.data();
		idx.bindingsCount = bindings.size();
		idx.frontTriggers = frontTriggers;
		idx.backTriggers = backTriggers;
		idx.resolvedFastRevision = 0;
		idx.built = true;
		idx.hasUnguardedTrigger = false;
		idx.anyTriggerActive = false;
		idx.guardVks.clear();
		idx.condGuardVks.clear();
		for (const Binding &binding : bindings) {
			std::wstring condVar, condQual;
			// Delay-armed keys must start their press/release timer even while condition is false.
			const bool hasCondGuard =
				binding.delays.press == 0 && binding.delays.release == 0 &&
				ExtractRequiredNonZeroGlobal(binding.condition, binding.conditionNamespace, condVar, condQual);
			for (const Trigger &trigger : binding.triggers) {
				if (trigger.wasDown || trigger.physicalDown || trigger.injectedDown || trigger.deliveredDown)
					idx.anyTriggerActive = true;
				const int guard = FindGuardVk(trigger.text);
				if (guard < 0)
					idx.hasUnguardedTrigger = true;
				else if (!hasCondGuard)
					idx.guardVks.push_back(guard);
				else
					idx.condGuardVks.push_back({guard, condVar, condQual, MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved});
			}
		}
		std::sort(idx.guardVks.begin(), idx.guardVks.end());
		idx.guardVks.erase(std::unique(idx.guardVks.begin(), idx.guardVks.end()), idx.guardVks.end());
		// Remove conditional entries whose VK is already unconditionally polled.
		std::erase_if(idx.condGuardVks, [&](const auto &e) {
			return std::binary_search(idx.guardVks.begin(), idx.guardVks.end(), e.vk);
		});
		std::sort(idx.condGuardVks.begin(), idx.condGuardVks.end(), [](const auto &a, const auto &b) {
			return std::tie(a.vk, a.qualifiedName, a.varName) < std::tie(b.vk, b.qualifiedName, b.varName);
		});
		idx.condGuardVks.erase(std::unique(idx.condGuardVks.begin(), idx.condGuardVks.end(),
			[](const auto &a, const auto &b) {
				return a.vk == b.vk && a.varName == b.varName && a.qualifiedName == b.qualifiedName;
			}), idx.condGuardVks.end());
	}

	template <class ReadKey, class Run, class Clock = decltype(&GetTickCount64), class BeforeTransitions = std::nullptr_t>
	static void ProcessBindings(std::vector<Binding> &bindings, FrameState &state,
		ReadKey read, const migoto::XInputSnapshot &controllers, Run run, Clock clock = GetTickCount64,
		migoto::InputDisableScope blocked = migoto::InputDisableScope::NONE, BeforeTransitions beforeTransitions = nullptr,
		bool optimizeDispatch = true,
		const migoto::VirtualKeySnapshot *initialKeyboard = nullptr)
	{
		std::vector<const std::wstring *> post;
		if (!bindings.empty()) {
			EnsureIdleIndex(bindings, state);
			auto &idx = state.idleIndex;
			migoto::VirtualKeySnapshot keyboard = (optimizeDispatch && initialKeyboard) ? *initialKeyboard : migoto::VirtualKeySnapshot{};
			auto downKey = [&](int vk) {
				if (optimizeDispatch)
					return ReadCombinedKey(keyboard, read, vk);
				if (read(vk))
					return true;
				switch (vk) {
				case VK_CONTROL: return read(VK_LCONTROL) || read(VK_RCONTROL);
				case VK_SHIFT: return read(VK_LSHIFT) || read(VK_RSHIFT);
				case VK_MENU: return read(VK_LMENU) || read(VK_RMENU);
				default: return false;
				}
			};
			bool skipScan = optimizeDispatch && blocked == migoto::InputDisableScope::NONE &&
				!idx.hasUnguardedTrigger && !idx.anyTriggerActive;
			if (skipScan) {
				for (const int vk : idx.guardVks) {
					if (downKey(vk)) {
						skipScan = false;
						break;
					}
				}
				if (skipScan && !idx.condGuardVks.empty()) {
					const auto *ft = MigotoCommandVmUtils::GetThreadFastTable();
					if (ft && idx.resolvedFastRevision != ft->revision) {
						idx.resolvedFastRevision = ft->revision;
						for (auto &e : idx.condGuardVks) {
							e.fastSlot = MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved;
							if (!e.qualifiedName.empty()) {
								if (const auto it = ft->indexByName.find(e.qualifiedName); it != ft->indexByName.end())
									e.fastSlot = it->second;
							}
							if (e.fastSlot == MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved) {
								if (const auto it = ft->indexByName.find(e.varName); it != ft->indexByName.end())
									e.fastSlot = it->second;
							}
						}
					}
					for (const auto &e : idx.condGuardVks) {
						if (ft && e.fastSlot < ft->count &&
							ft->values[e.fastSlot].load(std::memory_order_relaxed) == 0.0)
							continue;
						if (downKey(e.vk)) {
							skipScan = false;
							break;
						}
					}
				}
			}
			if (!skipScan) {
				bool stillActive = false;
				for (Binding &binding : bindings) {
					if (migoto::InputBindingSuppressed(blocked, binding.inputScope)) {
						for (const Trigger &trigger : binding.triggers) {
							if (trigger.wasDown || trigger.physicalDown || trigger.injectedDown || trigger.deliveredDown) {
								stillActive = true;
								break;
							}
						}
						continue;
					}
					for (Trigger &trigger : binding.triggers) {
						trigger.physicalDown = trigger.combination.Active(downKey, controllers);
						const bool down = trigger.physicalDown || trigger.injectedDown;
						if (trigger.delayState.EventDue(down, trigger.wasDown, binding.delays, clock)) {
							trigger.deliveredDown = down;
							ApplyTrigger(binding, trigger, state, down, run, clock, post);
						}
						if (down || trigger.wasDown || trigger.deliveredDown)
							stillActive = true;
					}
				}
				idx.anyTriggerActive = stillActive;
			}
		}
		if constexpr (!std::is_same_v<BeforeTransitions, std::nullptr_t>)
			beforeTransitions();
		if (!state.pending.empty())
			state.Update(clock());
		for (const auto *command : post)
			run(*command, true);
	}

	template <class Run>
	static void InjectBinding(Binding &binding, Trigger &trigger, FrameState &state, bool pressed, Run run)
	{
		const bool down = pressed || trigger.physicalDown;
		trigger.injectedDown = pressed;
		state.idleIndex.anyTriggerActive = true;
		// Injection delivers an immediate edge. The next physical poll must
		// observe that delivery, including when both input sources are held.
		if (down == trigger.wasDown || !trigger.delayState.EventDue(down, trigger.wasDown, {}, GetTickCount64))
			return;
		trigger.deliveredDown = down;
		std::vector<const std::wstring *> post;
		ApplyTrigger(binding, trigger, state, down, run, GetTickCount64, post);
		if (!state.pending.empty())
			state.Update(GetTickCount64());
		for (const auto *command : post)
			run(*command, true);
	}

	template <class Run, class Clock>
	static void ApplyTrigger(Binding &binding, Trigger &trigger, FrameState &state, bool down, Run run, Clock clock,
		std::vector<const std::wstring *> &post)
	{
		if (!down && (binding.type != BindingType::Hold || !binding.active))
			return;
		if (binding.type == BindingType::Cycle && !SelectCycleStep(binding, state, trigger.reverse))
			return;
		const bool allowed = !down || ConditionActive(binding);
		if (allowed) {
			const bool releases = !down || (binding.type == BindingType::Toggle && binding.active);
			const bool saves = !binding.active && (binding.type == BindingType::Hold || binding.type == BindingType::Toggle);
			const size_t index = binding.type == BindingType::Cycle ? binding.cycle.index : 0;
			ScheduleVariables(binding, state, index, releases, saves, clock());
			binding.active = !releases;
			const auto &command = AtStep(binding.runCommandLists, index);
			if (!command.empty()) {
				run(command, releases);
				if (!releases && !saves)
					post.push_back(&command);
			}
		}
		if (down && g_keyPressSink)
			EmitKeyPressDiag(binding, trigger, allowed);
	}

	static bool StartsWithI(const std::wstring &value, const wchar_t *prefix)
	{
		return IniDocumentText::ToLower(value).rfind(IniDocumentText::ToLower(prefix), 0) == 0;
	}

	static const IniSection *FindRunCommandList(const IniDocument &ini, const std::wstring &reference,
		const std::wstring &iniNamespace, bool allowShorthand)
	{
		if (reference.empty())
			return nullptr;
		const bool builtin = StartsWithI(reference, L"BuiltInCommandList");
		if (!builtin && !allowShorthand && !StartsWithI(reference, L"CommandList"))
			return nullptr;
		const wchar_t *prefix = builtin ? L"BuiltInCommandList" : L"CommandList";
		const auto global = IniDocumentText::ResolveNamespacedSectionReference(reference, prefix, {});
		const auto local = IniDocumentText::ResolveNamespacedSectionReference(global, prefix, iniNamespace);
		if (local != global) {
			if (const auto *section = ini.FindSection(local.c_str()))
				return section;
		}
		return ini.FindSection(global.c_str());
	}

	static BindingType ParseBindingType(const std::wstring &value, bool *recognized = nullptr)
	{
		std::wstring type = IniDocumentText::ToLower(IniDocumentText::Trim(value));
		if (recognized)
			*recognized = true;
		if (type.empty() || type == L"activate")
			return BindingType::Activate;
		if (type == L"hold")
			return BindingType::Hold;
		if (type == L"toggle")
			return BindingType::Toggle;
		if (type == L"cycle")
			return BindingType::Cycle;
		if (recognized)
			*recognized = false;
		return BindingType::Activate;
	}

	static std::vector<std::wstring> SplitCommaValues(const std::wstring &value)
	{
		std::vector<std::wstring> values;
		size_t offset = 0;
		std::wstring_view field;
		while (migoto::NextKeyCycleField(std::wstring_view(value), offset, field))
			values.push_back(IniDocumentText::Trim(std::wstring(field)));
		return values;
	}

	static bool ConditionActive(const Binding &binding)
	{
		const auto &condition = CurrentCondition(binding);
		if (condition.empty())
			return true;
		MigotoCommandVmUtils::ExpressionContext context;
		context.iniNamespace = binding.conditionNamespace;
		context.iniEvaluation = MigotoCommandVmUtils::IniEvaluation::KeyCondition;
		const auto value = MigotoCommandVmUtils::EvaluateExpression(context, condition);
		return MigotoCommandVmUtils::Truthy(value);
	}

	static bool SelectCycleStep(Binding &binding, const FrameState &state, bool back)
	{
		const auto count = CycleValueCount(binding);
		if (binding.cycle.smart)
			binding.cycle.Resync(count, [&](size_t index) { return CycleStepMatches(binding, state, index); });
		return binding.cycle.Advance(count, back);
	}

	template<class T>
	static const T &AtStep(const std::vector<T> &values, size_t index)
	{
		static const T empty{};
		return values.empty() ? empty : values[(std::min)(index, values.size() - 1)];
	}

	static const std::wstring &CurrentCondition(const Binding &binding)
	{
		if (binding.type != BindingType::Cycle)
			return binding.condition;
		const auto index = binding.cycle.index == migoto::KeyCycleCursor::unset ? 0 : binding.cycle.index;
		return AtStep(binding.cycleConditions, index);
	}

	static void ReadTransitions(Binding &binding, const std::wstring &key, const std::wstring &text,
		const std::wstring &iniNamespace, std::vector<std::wstring> *warnings,
		std::optional<unsigned> huntingMode = {}, MigotoCommandVmUtils::GlobalVariables *declarations = nullptr)
	{
		auto &settings = key.starts_with(L"release_") ? binding.release : binding.press;
		const bool curve = key.ends_with(L"_type");
		const bool cycle = binding.type == BindingType::Cycle;
		const auto values = cycle ? SplitCommaValues(text) : std::vector<std::wstring>{text};
		if (curve)
			settings.curves.clear();
		else
			settings.durations.clear();
		for (const auto &field : values) {
			const auto value = IniDocumentText::ToLower(field);
			bool valid = true;
			if (curve) {
				const bool cosine = value == L"cosine";
				valid = cosine || value.empty() || value == L"linear";
				settings.curves.push_back(cosine ? migoto::TransitionType::COSINE : migoto::TransitionType::LINEAR);
			} else {
				int duration = 0;
				if (cycle) {
					// DX11 cycle fields use %i and accept a numeric prefix.
					wchar_t *end = nullptr;
					const long parsed = std::wcstol(value.c_str(), &end, 0);
					valid = value.empty() || end != value.c_str();
					duration = static_cast<int>(parsed);
				} else if (!value.empty()) {
					const auto number = MigotoCommandVmUtils::ReadStaticIniInteger(value, iniNamespace, huntingMode, declarations);
					valid = number.has_value();
					duration = number.value_or(0);
				}
				settings.durations.push_back(duration);
			}
			if (!valid && warnings)
				warnings->push_back(binding.section + L": invalid " + key + L": " + field);
		}
	}

	static void ScheduleVariables(Binding &binding, FrameState &state, size_t index, bool release, bool save, ULONGLONG now)
	{
		const auto &settings = release ? binding.release : binding.press;
		const int duration = settings.durations.empty() ? 0 : settings.durations[(std::min)(index, settings.durations.size() - 1)];
		const auto curve = settings.curves.empty() ? migoto::TransitionType::LINEAR : settings.curves[(std::min)(index, settings.curves.size() - 1)];
		for (auto &variable : binding.variables) {
			const auto &step = AtStep(variable.values, index);
			if (step.Empty() || MigotoCommandVmUtils::IsLockedGlobal({}, variable.target))
				continue;
			float target;
			if (release) {
				if (!variable.savedValue)
					continue;
				target = *variable.savedValue;
				variable.savedValue.reset();
				auto saved = state.saves.find(variable.target);
				if (saved != state.saves.end() && !saved->second.Restore(&target))
					state.saves.erase(saved);
			} else {
				if (save) {
					variable.savedValue = state.Target(variable.target);
					state.saves[variable.target].Save(*variable.savedValue);
				}
				target = step.Value(variable.iniNamespace);
			}
			const float current = static_cast<float>(MigotoCommandVmUtils::LookupVariable({}, variable.target));
			state.pending[variable.target].Schedule(current, target, now, duration, curve);
		}
	}

	static size_t CycleValueCount(const Binding &binding)
	{
		size_t count = (std::max)({binding.cycleConditions.size(), binding.press.Count(), binding.release.Count()});
		for (const VariableValues &variable : binding.variables) {
			if (variable.values.size() > count)
				count = variable.values.size();
		}
		if (binding.runCommandLists.size() > count)
			count = binding.runCommandLists.size();
		return count;
	}

	static bool CycleStepMatches(const Binding &binding, const FrameState &state, size_t index)
	{
		for (const auto &variable : binding.variables) {
			const auto &step = AtStep(variable.values, index);
			if (step.Empty())
				continue;
			const float expected = step.Value(variable.iniNamespace);
			if (state.Target(variable.target) != expected)
				return false;
		}
		return true;
	}

	static void EmitKeyPressDiag(const Binding &binding, const Trigger &trigger, bool conditionActive)
	{
		if (!g_keyPressSink)
			return;
		std::wostringstream variables;
		MigotoCommandVmUtils::ExpressionContext context;
		size_t written = 0;
		for (const VariableValues &variable : binding.variables) {
			if (variable.name.empty())
				continue;
			if (written)
				variables << L" ";
			context.iniNamespace = variable.iniNamespace;
			variables << variable.name << L"="
					  << MigotoCommandVmUtils::LookupVariable(context, variable.name);
			if (++written >= 32)
				break;
		}
		const std::wstring variablesState = variables.str();
		g_keyPressSink(
			binding.section.c_str(), trigger.text.c_str(),
			static_cast<int>(binding.type), trigger.reverse ? L"back" : L"forward",
			CurrentCondition(binding).c_str(), conditionActive ? 1 : 0,
			variablesState.c_str());
	}
};

} // namespace Bunny

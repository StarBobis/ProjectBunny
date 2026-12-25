#pragma once

#include "DX12Config.h"
#include "../Core/CommandFlow/DX12HuntListModels.h"
#include "../Core/CommandState/DX12FrameAnalysisState.h"
#include "../Runtime/DX12Mcp.h"
#include "IniHuntingMode.h"
#include "MigotoInputCombination.h"
#include "IniForegroundWindow.h"
#include "DX12FrameInput.h"
#include <algorithm>
#include <mutex>
#include <type_traits>
#include <vector>

enum class DX12UiActionBits : LONG64
{
	HuntToggle = 1ll << 0,
	HuntPreviousVS = 1ll << 1,
	HuntNextVS = 1ll << 2,
	HuntPreviousPS = 1ll << 3,
	HuntNextPS = 1ll << 4,
	HuntPreviousCS = 1ll << 5,
	HuntNextCS = 1ll << 6,
	HuntPreviousIB = 1ll << 7,
	HuntNextIB = 1ll << 8,
	HuntPreviousVB = 1ll << 9,
	HuntNextVB = 1ll << 10,
	// Profiling HUD. Deliberately outside the hunting gate below: the HUD is
	// useful with hunting off, and switching it on must not enable the heavy
	// tracking that hunting implies.
	ProfHudCycle = 1ll << 11,
	HuntReset = 1ll << 12,
	FrameAnalysis = 1ll << 13,
	ShaderDump = 1ll << 14,
	ModReload = 1ll << 15,
	ProfHudFreeze = 1ll << 16,
	HuntMarkVS = 1ll << 17,
	HuntMarkPS = 1ll << 18,
	HuntMarkCS = 1ll << 19,
	HuntMarkIB = 1ll << 20,
	HuntMarkVB = 1ll << 21,
	WipeUserConfig = 1ll << 22,
	InputToggled = 1ll << 23,
	Tune1Up = 1ll << 24,
	Tune1Down = 1ll << 25,
	Tune2Up = 1ll << 26,
	Tune2Down = 1ll << 27,
	Tune3Up = 1ll << 28,
	Tune3Down = 1ll << 29,
	Tune4Up = 1ll << 30,
	Tune4Down = 1ll << 31,
	HuntPreviousGS = 1ll << 32,
	HuntNextGS = 1ll << 33,
	HuntMarkGS = 1ll << 34,
	HuntPreviousDS = 1ll << 35,
	HuntNextDS = 1ll << 36,
	HuntMarkDS = 1ll << 37,
	HuntPreviousHS = 1ll << 38,
	HuntNextHS = 1ll << 39,
	HuntMarkHS = 1ll << 40,
	HuntPreviousRT = 1ll << 41,
	HuntNextRT = 1ll << 42,
	HuntMarkRT = 1ll << 43,
	HuntPreviousVBSlot = 1ll << 44,
	HuntNextVBSlot = 1ll << 45,
	HuntNextMarkingMode = 1ll << 46,
	ReloadFixes = 1ll << 47,
	ShowOriginalDown = 1ll << 48,
	ShowOriginalUp = 1ll << 49,
	ToggleFullScreen = 1ll << 50,
	ForceFullScreen = 1ll << 51,
	ModsToggle = 1ll << 52,
};

// Present polls these bindings even when hunting is off. Input edges survive
// reloading an unchanged binding. Newly assigned chords must first be released.
class DX12HuntingHotkeys
{
	struct BindingSpec
	{
		DX12UiActionBits action;
		const wchar_t *name;
		const wchar_t *fallback;
		bool repeatable;
		bool huntingOnly;
	};

	using Action = DX12UiActionBits;
	inline static constexpr BindingSpec specs[] = {
		{ Action::HuntToggle, L"toggle_hunting", L"no_modifiers no_VK_DECIMAL VK_NUMPAD0", false, false },
		{ Action::HuntPreviousPS, L"previous_pixelshader", L"no_modifiers no_VK_DECIMAL VK_NUMPAD1", true, true },
		{ Action::HuntNextPS, L"next_pixelshader", L"no_modifiers no_VK_DECIMAL VK_NUMPAD2", true, true },
		{ Action::HuntMarkPS, L"mark_pixelshader", L"no_modifiers no_VK_DECIMAL VK_NUMPAD3", false, true },
		{ Action::HuntPreviousVS, L"previous_vertexshader", L"no_modifiers no_VK_DECIMAL VK_NUMPAD4", true, true },
		{ Action::HuntNextVS, L"next_vertexshader", L"no_modifiers no_VK_DECIMAL VK_NUMPAD5", true, true },
		{ Action::HuntMarkVS, L"mark_vertexshader", L"no_modifiers no_VK_DECIMAL VK_NUMPAD6", false, true },
		{ Action::HuntPreviousIB, L"previous_indexbuffer", L"no_modifiers no_VK_DECIMAL VK_NUMPAD7", true, true },
		{ Action::HuntNextIB, L"next_indexbuffer", L"no_modifiers no_VK_DECIMAL VK_NUMPAD8", true, true },
		{ Action::HuntMarkIB, L"mark_indexbuffer", L"no_modifiers no_VK_DECIMAL VK_NUMPAD9", false, true },
		{ Action::HuntPreviousVB, L"previous_vertexbuffer", L"no_modifiers no_VK_DECIMAL VK_DIVIDE", true, true },
		{ Action::HuntNextVB, L"next_vertexbuffer", L"no_modifiers no_VK_DECIMAL VK_MULTIPLY", true, true },
		{ Action::HuntMarkVB, L"mark_vertexbuffer", L"no_modifiers no_VK_DECIMAL VK_SUBTRACT", false, true },
		{ Action::HuntPreviousCS, L"previous_computeshader", L"no_modifiers VK_DECIMAL VK_NUMPAD1", true, true },
		{ Action::HuntNextCS, L"next_computeshader", L"no_modifiers VK_DECIMAL VK_NUMPAD2", true, true },
		{ Action::HuntMarkCS, L"mark_computeshader", L"no_modifiers VK_DECIMAL VK_NUMPAD3", false, true },
		{ Action::HuntReset, L"done_hunting", L"no_modifiers no_VK_DECIMAL VK_ADD", false, true },
		{ Action::FrameAnalysis, L"analyse_frame", L"no_modifiers no_VK_DECIMAL VK_F8", false, false },
		{ Action::ShaderDump, nullptr, L"no_modifiers no_VK_DECIMAL VK_F9", false, false },
		{ Action::ProfHudCycle, L"monitor_performance", L"no_modifiers no_VK_DECIMAL VK_F11", false, false },
		{ Action::ProfHudFreeze, L"freeze_performance_monitor", L"no_modifiers no_VK_DECIMAL VK_F12", false, false },
		{ Action::ModReload, L"reload_config", L"no_modifiers no_VK_DECIMAL VK_F10", false, false },
		{ Action::ModsToggle, L"toggle_mods", L"no_modifiers no_VK_DECIMAL VK_F6", false, false },
		{ Action::WipeUserConfig, L"wipe_user_config", L"", false, false },
		{ Action::Tune1Up, L"tune1_up", L"", true, true },
		{ Action::Tune1Down, L"tune1_down", L"", true, true },
		{ Action::Tune2Up, L"tune2_up", L"", true, true },
		{ Action::Tune2Down, L"tune2_down", L"", true, true },
		{ Action::Tune3Up, L"tune3_up", L"", true, true },
		{ Action::Tune3Down, L"tune3_down", L"", true, true },
		{ Action::Tune4Up, L"tune4_up", L"", true, true },
		{ Action::Tune4Down, L"tune4_down", L"", true, true },
		{ Action::HuntPreviousGS, L"previous_geometryshader", L"", true, true },
		{ Action::HuntNextGS, L"next_geometryshader", L"", true, true },
		{ Action::HuntMarkGS, L"mark_geometryshader", L"", false, true },
		{ Action::HuntPreviousDS, L"previous_domainshader", L"", true, true },
		{ Action::HuntNextDS, L"next_domainshader", L"", true, true },
		{ Action::HuntMarkDS, L"mark_domainshader", L"", false, true },
		{ Action::HuntPreviousHS, L"previous_hullshader", L"", true, true },
		{ Action::HuntNextHS, L"next_hullshader", L"", true, true },
		{ Action::HuntMarkHS, L"mark_hullshader", L"", false, true },
		{ Action::HuntPreviousRT, L"previous_rendertarget", L"", true, true },
		{ Action::HuntNextRT, L"next_rendertarget", L"", true, true },
		{ Action::HuntMarkRT, L"mark_rendertarget", L"", false, true },
		{ Action::HuntPreviousVBSlot, L"previous_vertexbuffer_slot", L"", true, true },
		{ Action::HuntNextVBSlot, L"next_vertexbuffer_slot", L"", true, true },
		{ Action::HuntNextMarkingMode, L"next_marking_mode", L"", false, true },
		{ Action::ReloadFixes, L"reload_fixes", L"", false, false },
	};

	class Chord
	{
	public:
		migoto::InputCombination combination;
		bool down = false;
		bool waitForRelease = false;
		ULONGLONG lastTick = 0;

		template <class ReadKey>
		bool Pressed(ReadKey read, const migoto::XInputSnapshot &pads, ULONGLONG now,
			bool repeatable, std::optional<int> configuredRate)
		{
			if (combination.Empty())
				return false;
			if (waitForRelease) {
				waitForRelease = combination.Active(read, pads);
				return false;
			}
			const int rate = repeatable ? configuredRate.value_or(6) : 0;
			const bool repeatDue = migoto::InputRepeatDue(lastTick, now, rate);
			// DX11 throttles both press and release for an explicit repeat rate.
			// Older DX12 configs delivered fresh presses immediately.
			if (configuredRate && rate && !repeatDue)
				return false;
			const bool active = combination.Active(read, pads);
			const bool edge = active != down;
			down = active;
			if (!edge && !(active && repeatDue))
				return false;
			if (active || configuredRate)
				lastTick = now;
			return active;
		}
	};

public:
	class Bindings
	{
		friend class DX12HuntingHotkeys;
		std::array<Chord, std::size(specs)> chords;
		std::array<std::wstring, std::size(specs)> text;
		std::wstring toggleInputText;
		std::wstring showOriginalText;
		migoto::InputCombination showOriginal;
		std::wstring toggleFullScreenText;
		Chord toggleFullScreen;
		std::wstring forceFullScreenText;
		Chord forceFullScreen;
		std::optional<int> repeatRate;
		unsigned ports = 0;
		bool usesGuide = false;
		migoto::InputCombination toggleInput;
		migoto::InputDisableScope disableMode = migoto::InputDisableScope::MODS;
		bool initiallyEnabled = true;
		bool checkWindow = false;
		std::wstring additionalTitle;
	public:
		void ReadForegroundSettings(const Bunny::IniDocument &ini, std::vector<std::wstring> &warnings)
		{
			const auto *system = ini.FindSection(L"System");
			if (!system)
				return;
			const auto *check = system->FindGlobalSetting(L"check_foreground_window");
			const auto *title = system->FindGlobalSetting(L"additional_foreground_window");
			if (check) {
				const auto value = MigotoCommandVmUtils::ReadEarlyIniBoolean(check->value);
				checkWindow = value.value_or(false);
				if (!value)
					warnings.push_back(L"Invalid [System] check_foreground_window: " + check->value);
			}
			if (title) {
				additionalTitle = title->value.substr(0, MAX_PATH - 1);
				if (title->value.size() >= MAX_PATH)
					warnings.push_back(L"[System] additional_foreground_window exceeds MAX_PATH");
			}
		}

		void ReadInputSettings(const Bunny::IniDocument &ini, std::vector<std::wstring> &warnings, bool readInitial)
		{
			const auto *section = ini.FindSection(L"Input");
			if (!section)
				return;
			if (const auto *setting = readInitial ? section->FindGlobalSetting(L"input") : nullptr) {
				const auto flag = MigotoCommandVmUtils::ReadEarlyIniBoolean(setting->value);
				initiallyEnabled = flag.value_or(true);
				if (!flag)
					warnings.push_back(L"Invalid [Input] input: " + setting->value);
			}
			if (const auto *setting = section->FindGlobalSetting(L"input_disable_mode")) {
				if (!_wcsicmp(setting->value.c_str(), L"all"))
					disableMode = migoto::InputDisableScope::ALL;
				else if (_wcsicmp(setting->value.c_str(), L"mods"))
					warnings.push_back(L"Invalid [Input] input_disable_mode: " + setting->value);
			}
			if (const auto *setting = section->FindGlobalSetting(L"toggle_input")) {
				toggleInputText = setting->value.substr(0, MAX_PATH - 1);
				if (!toggleInput.Parse(toggleInputText))
					warnings.push_back(L"Invalid [Input] toggle_input: " + setting->value);
				IncludeDevices(toggleInput);
			}
			if (const auto *setting = section->FindGlobalSetting(L"optimize_hotkey_dispatch")) {
				const auto flag = MigotoCommandVmUtils::ReadEarlyIniBoolean(setting->value);
				optimizeHotkeyDispatch = flag.value_or(true);
				if (!flag)
					warnings.push_back(L"Invalid [Input] optimize_hotkey_dispatch: " + setting->value);
			}
		}

		void ReadDeviceSettings(const Bunny::IniDocument &ini, std::vector<std::wstring> &warnings)
		{
			const auto *section = ini.FindSection(L"Device");
			if (!section)
				return;
			if (const auto *setting = section->FindGlobalSetting(L"toggle_full_screen")) {
				toggleFullScreenText = setting->value.substr(0, MAX_PATH - 1);
				if (!toggleFullScreenText.empty()) {
					if (!toggleFullScreen.combination.Parse(toggleFullScreenText))
						warnings.push_back(L"Invalid [Device] toggle_full_screen: " + setting->value);
					IncludeDevices(toggleFullScreen.combination);
				}
			}
			if (const auto *setting = section->FindGlobalSetting(L"force_full_screen_on_key")) {
				forceFullScreenText = setting->value.substr(0, MAX_PATH - 1);
				if (!forceFullScreenText.empty()) {
					if (!forceFullScreen.combination.Parse(forceFullScreenText))
						warnings.push_back(L"Invalid [Device] force_full_screen_on_key: " + setting->value);
					IncludeDevices(forceFullScreen.combination);
				}
			}
		}

		void IncludeDevices(const migoto::InputCombination &combination)
		{
			ports |= combination.Ports();
			usesGuide |= combination.UsesGuide();
		}

		std::optional<unsigned> configuredMode;
		DX12AnalysisOptions::CaptureSettings capture;
		bool verboseOverlay = false;
		bool tuneEnable = false;
		float tuneStep = 1.0f;
		std::optional<DX12HuntMarkingMode> markingMode;
		uint32_t markingActions = DX12HuntMarkingAction::Default;
		std::optional<float> monitorPerformanceInterval;
		bool optimizeHotkeyDispatch = true;
		std::wstring overlayLanguage = L"auto";

		static std::optional<DX12HuntMarkingMode> ParseMarkingMode(const std::wstring &raw)
		{
			if (!_wcsicmp(raw.c_str(), L"skip")) return DX12HuntMarkingMode::Skip;
			if (!_wcsicmp(raw.c_str(), L"original")) return DX12HuntMarkingMode::Original;
			if (!_wcsicmp(raw.c_str(), L"pink")) return DX12HuntMarkingMode::Pink;
			if (!_wcsicmp(raw.c_str(), L"mono")) return DX12HuntMarkingMode::Mono;
			if (!_wcsicmp(raw.c_str(), L"zero")) return DX12HuntMarkingMode::Zero;
			return std::nullopt;
		}

		static uint32_t ParseMarkingActions(const std::wstring &raw, std::vector<std::wstring> &warnings)
		{
			uint32_t mask = DX12HuntMarkingAction::None;
			size_t pos = 0;
			while (pos < raw.size()) {
				while (pos < raw.size() && (iswspace(raw[pos]) || raw[pos] == L','))
					++pos;
				const size_t start = pos;
				while (pos < raw.size() && !iswspace(raw[pos]) && raw[pos] != L',')
					++pos;
				if (pos == start)
					break;
				const std::wstring tok = raw.substr(start, pos - start);
				if (!_wcsicmp(tok.c_str(), L"clipboard")) mask |= DX12HuntMarkingAction::Clipboard;
				else if (!_wcsicmp(tok.c_str(), L"hlsl")) mask |= DX12HuntMarkingAction::Hlsl;
				else if (!_wcsicmp(tok.c_str(), L"asm") || !_wcsicmp(tok.c_str(), L"assembly")) mask |= DX12HuntMarkingAction::Asm;
				else if (!_wcsicmp(tok.c_str(), L"regex") || !_wcsicmp(tok.c_str(), L"shaderregex")) mask |= DX12HuntMarkingAction::Regex;
				else if (!_wcsicmp(tok.c_str(), L"mono_snapshot")) mask |= DX12HuntMarkingAction::MonoSnapshot;
				else if (!_wcsicmp(tok.c_str(), L"snapshot_if_pink")) mask |= DX12HuntMarkingAction::SnapshotIfPink;
				else if (!_wcsicmp(tok.c_str(), L"none")) { /* explicit empty action set */ }
				else warnings.push_back(L"Invalid [Hunting] marking_actions token: " + tok);
			}
			return mask;
		}
		void ReadHuntingSettings(const Bunny::IniDocument &ini, std::vector<std::wstring> &warnings)
		{
			std::wstring text;
			const auto *hunting = ini.FindSection(L"Hunting");
			if (const auto *lang = hunting ? hunting->FindGlobalSetting(L"overlay_language") : nullptr) {
				const std::wstring trimmed = Bunny::IniDocumentText::Trim(lang->value);
				if (!trimmed.empty())
					overlayLanguage = trimmed;
			}
			if (const auto *interval = hunting ? hunting->FindGlobalSetting(L"monitor_performance_interval") : nullptr) {
				wchar_t *end = nullptr;
				const float parsed = std::wcstof(interval->value.c_str(), &end);
				if (end && end != interval->value.c_str() && *end == L'\0' && std::isfinite(parsed) && parsed > 0.0f)
					monitorPerformanceInterval = parsed;
				else
					warnings.push_back(L"Invalid [Hunting] monitor_performance_interval: " + interval->value);
			}
			if (const auto *mips = hunting ? hunting->FindGlobalSetting(L"dump_mips") : nullptr) {
				const auto enabled = MigotoCommandVmUtils::ReadEarlyIniBoolean(mips->value);
				capture.dumpMipmaps = enabled.value_or(true);
				if (!enabled)
					warnings.push_back(L"Invalid [Hunting] dump_mips: " + mips->value);
			}
			if (const auto *options = hunting ? hunting->FindGlobalSetting(L"analyse_options") : nullptr) {
				std::wstring unknown;
				capture.options = DX12AnalysisOptions::Parse(options->value, &unknown) & ~DX12AnalysisOptions::Persist;
				if (!unknown.empty())
					warnings.push_back(L"[Hunting] unsupported analyse_options token: " + unknown);
			}
			if (const auto *mode = hunting ? hunting->FindGlobalSetting(L"hunting") : nullptr) {
				const auto value = MigotoCommandVmUtils::ReadEarlyIniInteger(mode->value);
				configuredMode = static_cast<unsigned>(value.value_or(0));
				if (!value)
					warnings.push_back(L"Invalid [Hunting] hunting: " + mode->value);
			}
			const bool registerHunting = configuredMode != HUNTING_MODE_DISABLED;
			if (registerHunting && hunting) {
				if (const auto *verbose = hunting->FindGlobalSetting(L"verbose_overlay")) {
					const auto enabled = MigotoCommandVmUtils::ReadEarlyIniBoolean(verbose->value);
					verboseOverlay = enabled.value_or(false);
					if (!enabled)
						warnings.push_back(L"Invalid [Hunting] verbose_overlay: " + verbose->value);
				}
				if (const auto *tune = hunting->FindGlobalSetting(L"tune_enable")) {
					const auto enabled = MigotoCommandVmUtils::ReadEarlyIniBoolean(tune->value);
					tuneEnable = enabled.value_or(false);
					if (!enabled)
						warnings.push_back(L"Invalid [Hunting] tune_enable: " + tune->value);
				}
				if (const auto *step = hunting->FindGlobalSetting(L"tune_step")) {
					wchar_t *end = nullptr;
					const float parsed = std::wcstof(step->value.c_str(), &end);
					if (end && end != step->value.c_str() && *end == L'\0' && std::isfinite(parsed))
						tuneStep = parsed;
					else
						warnings.push_back(L"Invalid [Hunting] tune_step: " + step->value);
				}
				if (const auto *mm = hunting->FindGlobalSetting(L"marking_mode")) {
					const auto parsed = ParseMarkingMode(mm->value);
					if (parsed)
						markingMode = *parsed;
					else if (!mm->value.empty())
						warnings.push_back(L"Invalid [Hunting] marking_mode: " + mm->value);
				}
				if (const auto *ma = hunting->FindGlobalSetting(L"marking_actions")) {
					markingActions = ParseMarkingActions(ma->value, warnings);
				}
				if (registerHunting) {
					if (const auto *so = hunting->FindGlobalSetting(L"show_original")) {
						showOriginalText = so->value.substr(0, MAX_PATH - 1);
						if (!showOriginalText.empty()) {
							if (!showOriginal.Parse(showOriginalText))
								warnings.push_back(L"Invalid [Hunting] show_original: " + so->value);
							IncludeDevices(showOriginal);
						}
					}
				}
			}
			const auto *entry = registerHunting && hunting ? hunting->FindGlobalSetting(L"repeat_rate") : nullptr;
			if (entry) {
				if (const auto rate = MigotoCommandVmUtils::ReadEarlyIniInteger(entry->value, configuredMode))
					repeatRate = *rate;
				else
					warnings.push_back(L"Invalid [Hunting] repeat_rate: " + entry->value);
			}
			for (size_t i = 0; i < std::size(specs); ++i) {
				const auto &spec = specs[i];
				if (!registerHunting && spec.action != Action::ProfHudCycle && spec.action != Action::ProfHudFreeze &&
					spec.action != Action::ModReload && spec.action != Action::ModsToggle &&
					spec.action != Action::WipeUserConfig)
					continue;
				if (!spec.name || !ini.GetString(L"Hunting", spec.name, &text))
					text = spec.fallback;
				this->text[i] = text;
				auto &combination = chords[i].combination;
				if (!combination.Parse(text, spec.action == Action::WipeUserConfig) && spec.name)
					warnings.push_back(std::wstring(L"Invalid [Hunting] ") + spec.name + L": " + text);
				IncludeDevices(combination);
			}
		}
	};

	static Bindings Parse(const Bunny::IniDocument &ini, std::vector<std::wstring> &warnings)
	{
		Bindings bindings;
		bindings.ReadHuntingSettings(ini, warnings);
		bindings.ReadDeviceSettings(ini, warnings);
		return bindings;
	}

	static bool KeyDown(int vk) { return GetAsyncKeyState(vk) < 0; }

	template <class ReadKey>
	void Install(Bindings bindings, ReadKey read, migoto::XInputReader reader = nullptr, UINT64 generation = 0)
	{
		std::lock_guard lock(mutex);
		if (bindings.usesGuide && !reader)
			guide.Enable(LOAD_LIBRARY_SEARCH_SYSTEM32, [](const char *msg) { DX12_LOG("DX12Input", "%s", msg); });
		else
			guide.Disable();
		// Probe configured ports on installation, so binding a held controller
		// chord (especially wipe_user_config) cannot create a fresh press.
		controllerReader = reader ? reader : guide.read;
		controllers.Update(GetTickCount64() / 1000, bindings.ports, controllerReader, true);
		migoto::VirtualKeySnapshot snapshot;
		auto down = [&](int vk) { return snapshot.Down(vk, read); };
		for (size_t i = 0; i < bindings.chords.size(); ++i) {
			auto &updated = bindings.chords[i];
			auto &old = current.chords[i];
			if (updated.combination == old.combination)
				updated = std::move(old);
			else
				updated.waitForRelease = updated.combination.Active(down, controllers.snapshot);
		}
		if (bindings.toggleFullScreen.combination == current.toggleFullScreen.combination)
			bindings.toggleFullScreen = std::move(current.toggleFullScreen);
		else
			bindings.toggleFullScreen.waitForRelease = bindings.toggleFullScreen.combination.Active(down, controllers.snapshot);
		if (bindings.forceFullScreen.combination == current.forceFullScreen.combination)
			bindings.forceFullScreen = std::move(current.forceFullScreen);
		else
			bindings.forceFullScreen.waitForRelease = bindings.forceFullScreen.combination.Active(down, controllers.snapshot);
		// DX11 reload retains the last nonempty additional window title.
		if (bindings.additionalTitle.empty())
			bindings.additionalTitle = std::move(current.additionalTitle);
		if (!inputInitialized) {
			inputEnabled = bindings.initiallyEnabled;
			inputInitialized = true;
		}
		toggleDown = false; // Reload creates a fresh toggle listener in DX11.
		if (showOriginalDown && bindings.showOriginal != current.showOriginal) {
			showOriginalDown = false;
			DX12HuntSetShowOriginal(false);
		}
		bindingGeneration = generation;
		current = std::move(bindings);
	}

	static bool ConsumePresentSnapshot(migoto::VirtualKeySnapshot &out, LONG presentCount)
	{
		auto &slot = PresentSnapshotSlot();
		if (!slot.valid || presentCount <= 0 || slot.presentCount != presentCount)
			return false;
		out = slot.snapshot;
		slot.valid = false;
		return true;
	}

	template <class ReadKey>
	LONG64 Poll(ReadKey read, ULONGLONG now, std::optional<DX12FrameInput> *sample = nullptr,
		migoto::InputWindowSource windows = {})
	{
		if (sample)
			PresentSnapshotSlot().valid = false;
		std::lock_guard lock(mutex);
		if (!migoto::ForegroundAllowsInput(current.checkWindow, current.additionalTitle, windows)) {
			if (sample)
				sample->reset();
			return 0;
		}
		if (current.ports)
			controllers.Update(now / 1000, current.ports, controllerReader);
		migoto::VirtualKeySnapshot snapshot;
		auto down = [&](int vk) { return snapshot.Down(vk, read); };
		LONG64 actions = 0;
		if (!current.toggleInput.Empty()) {
			const bool pressed = current.toggleInput.Active(down, controllers.snapshot);
			if (pressed && !toggleDown) {
				inputEnabled = !inputEnabled;
				actions |= static_cast<LONG64>(Action::InputToggled);
			}
			toggleDown = pressed;
		}
		const auto blocked = inputEnabled ? migoto::InputDisableScope::NONE : current.disableMode;
		if (sample)
			sample->emplace(controllers.snapshot, bindingGeneration, blocked);
		if (migoto::InputBindingSuppressed(blocked, migoto::InputDisableScope::ALL)) {
			DX12FrameAnalysisState::SetAnalyseFrameHeld(false);
			if (showOriginalDown) {
				showOriginalDown = false;
				actions |= static_cast<LONG64>(Action::ShowOriginalUp);
			}
			return actions;
		}
		if (!current.showOriginal.Empty()) {
			const bool pressed = current.showOriginal.Active(down, controllers.snapshot);
			if (pressed != showOriginalDown) {
				showOriginalDown = pressed;
				actions |= static_cast<LONG64>(pressed ? Action::ShowOriginalDown : Action::ShowOriginalUp);
			}
		}
		// Skip polling hunting-only navigation/mark/tune chords on real Present
		// Win32 polls when hunting is off (unit-test key lambdas exercise all).
		bool isPresentWin32Poll = false;
		if constexpr (std::is_same_v<std::decay_t<ReadKey>, bool (*)(int)>)
			isPresentWin32Poll = (read == &DX12HuntingHotkeys::KeyDown);
		const bool huntEnabled = !isPresentWin32Poll || DX12HuntIsEnabled();
		if (!huntEnabled && wasHuntEnabled) {
			for (size_t i = 0; i < current.chords.size(); ++i) {
				if (specs[i].huntingOnly) {
					current.chords[i].down = false;
					current.chords[i].waitForRelease = false;
					current.chords[i].lastTick = 0;
				}
			}
		}
		wasHuntEnabled = huntEnabled;
		for (size_t i = 0; i < current.chords.size(); ++i) {
			if (!huntEnabled && specs[i].huntingOnly)
				continue;
			if (current.chords[i].Pressed(down, controllers.snapshot, now, specs[i].repeatable, current.repeatRate))
				actions |= static_cast<LONG64>(specs[i].action);
			if (specs[i].action == Action::FrameAnalysis)
				DX12FrameAnalysisState::SetAnalyseFrameHeld(current.chords[i].down);
		}
		if (current.toggleFullScreen.Pressed(down, controllers.snapshot, now, false, std::nullopt))
			actions |= static_cast<LONG64>(Action::ToggleFullScreen);
		if (current.forceFullScreen.Pressed(down, controllers.snapshot, now, false, std::nullopt))
			actions |= static_cast<LONG64>(Action::ForceFullScreen);
		if (sample) {
			if constexpr (std::is_same_v<std::decay_t<ReadKey>, bool (*)(int)>) {
				if (read == &DX12HuntingHotkeys::KeyDown) {
					auto &slot = PresentSnapshotSlot();
					slot.snapshot = snapshot;
					slot.presentCount = DX12RuntimeState::GetPresentCount();
					slot.valid = slot.presentCount > 0;
				}
			}
		}
		return actions;
	}

	DX12AnalysisOptions::CaptureSettings FrameCaptureSettings()
	{
		std::lock_guard lock(mutex);
		return current.capture;
	}

	bool NeedsInitialInputSetting()
	{
		std::lock_guard lock(mutex);
		return !inputInitialized;
	}

	bool OptimizeHotkeyDispatch()
	{
		std::lock_guard lock(mutex);
		return current.optimizeHotkeyDispatch;
	}

	bool ChecksForegroundWindow()
	{
		std::lock_guard lock(mutex);
		return current.checkWindow;
	}

	const wchar_t *InputStatus()
	{
		std::lock_guard lock(mutex);
		if (current.disableMode == migoto::InputDisableScope::ALL)
			return inputEnabled ? L"Enabled all key bindings" : L"Disabled all key bindings";
		return inputEnabled ? L"Enabled mods key bindings" : L"Disabled mods key bindings";
	}

	static LONG64 FindAction(std::wstring_view name)
	{
		const std::wstring key(name);
		for (const auto &spec : specs) {
			if (!_wcsicmp(key.c_str(), Name(spec)))
				return static_cast<LONG64>(spec.action);
		}
		if (!_wcsicmp(key.c_str(), L"toggle_input")) return static_cast<LONG64>(Action::InputToggled);
		if (!_wcsicmp(key.c_str(), L"F6")) return static_cast<LONG64>(Action::ModsToggle);
		if (!_wcsicmp(key.c_str(), L"show_original")) return static_cast<LONG64>(Action::ShowOriginalDown);
		if (!_wcsicmp(key.c_str(), L"toggle_full_screen")) return static_cast<LONG64>(Action::ToggleFullScreen);
		if (!_wcsicmp(key.c_str(), L"force_full_screen_on_key")) return static_cast<LONG64>(Action::ForceFullScreen);
		if (!_wcsicmp(key.c_str(), L"F8")) return static_cast<LONG64>(Action::FrameAnalysis);
		if (!_wcsicmp(key.c_str(), L"F9")) return static_cast<LONG64>(Action::ShaderDump);
		if (!_wcsicmp(key.c_str(), L"F10")) return static_cast<LONG64>(Action::ModReload);
		if (!_wcsicmp(key.c_str(), L"F11")) return static_cast<LONG64>(Action::ProfHudCycle);
		if (!_wcsicmp(key.c_str(), L"F12")) return static_cast<LONG64>(Action::ProfHudFreeze);
		return 0;
	}

	migoto::InputDisableScope RemoteScope()
	{
		std::lock_guard lock(mutex);
		// Named-pipe requests are explicit control calls. The physical key
		// poller still obeys the foreground policy.
		return inputEnabled ? migoto::InputDisableScope::NONE : current.disableMode;
	}

	void ToggleInput()
	{
		std::lock_guard lock(mutex);
		inputEnabled = !inputEnabled;
	}

	std::string Describe()
	{
		std::lock_guard lock(mutex);
		std::string result = "[{\"id\":\"toggle_input\",\"binding\":" + DX12Mcp::Quote(current.toggleInputText) + "}";
		result += ",{\"id\":\"show_original\",\"binding\":" + DX12Mcp::Quote(current.showOriginalText) + "}";
		for (size_t i = 0; i < std::size(specs); ++i) {
			result += ",{\"id\":" + DX12Mcp::Quote(Name(specs[i])) +
				",\"binding\":" + DX12Mcp::Quote(current.text[i]) + "}";
		}
		return result + "]";
	}

	static DX12HuntingHotkeys &Instance()
	{
		static DX12HuntingHotkeys hotkeys;
		return hotkeys;
	}

private:
	DX12HuntingHotkeys()
	{
		for (size_t i = 0; i < current.chords.size(); ++i) {
			current.text[i] = specs[i].fallback;
			current.chords[i].combination.Parse(specs[i].fallback, specs[i].action == Action::WipeUserConfig);
		}
	}
	static const wchar_t *Name(const BindingSpec &spec) { return spec.name ? spec.name : L"dump_shaders"; }

	struct ThreadPresentSnapshot
	{
		migoto::VirtualKeySnapshot snapshot;
		LONG presentCount = -1;
		bool valid = false;
	};

	static ThreadPresentSnapshot &PresentSnapshotSlot()
	{
		static thread_local ThreadPresentSnapshot slot;
		return slot;
	}

	std::mutex mutex;
	Bindings current;
	UINT64 bindingGeneration = 0;
	bool inputInitialized = false;
	bool inputEnabled = true;
	bool toggleDown = false;
	bool showOriginalDown = false;
	bool wasHuntEnabled = false;
	migoto::XInputPoller controllers;
	migoto::XInputGuideLibrary guide;
	migoto::XInputReader controllerReader = XInputGetState;
};

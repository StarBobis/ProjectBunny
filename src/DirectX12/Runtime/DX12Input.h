// Input handling for the overlay and hunting hotkeys.
// Split from DX12Runtime.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12Overlay.h"
#include "Config/DX12ShaderDirectory.h"
#include "DX12McpMonitor.h"

class DX12Input
{
public:
	inline static volatile LONG ReloadInProgress = 0;
	inline static std::atomic<int> LastReload{0};

	static bool ReloadConfiguration(DX12ModLoadReason reason, const wchar_t *mainConfigPath)
	{
		if (reason != DX12ModLoadReason::UserReload || !mainConfigPath || !*mainConfigPath)
			return DX12ModRuntimeReload(reason);

		Bunny::IniDocument ini;
		if (!ini.LoadFromFile(mainConfigPath)) {
			DX12OverlayStatusState::SetError(L"Unable to read the main configuration.");
			return false;
		}
		DX12StageGates::Configure(ini, DX12RuntimeState::IsHuntingHudOnly(), true);
		if (DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad)) {
			if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute))
				DX12ModRefreshRuntimeStateAfterReload();
			return DX12ModRuntimeReload(reason, mainConfigPath);
		}
		DX12SetShaderDumpDirectory(ini, mainConfigPath);
		DX12OverlayStatusState::SetTemporary(L"DX12 stage gates reloaded.", 3000);
		return true;
	}

	static void CompleteReload(DX12ModLoadReason reason = DX12ModLoadReason::UserReload,
		const wchar_t *mainConfigPath = nullptr)
	{
		DX12McpMonitor::Emit(DX12McpMonitor::Kind::Phase, "loading_config");
		const DWORD start = GetTickCount();
		DX12_LOG("DX12ModRuntimeReload", "\"status\":\"begin_sync\"");
		const bool ok = ReloadConfiguration(reason, mainConfigPath);
		const DWORD elapsed = GetTickCount() - start;
		DX12_LOG("DX12ModRuntimeReload",
			"\"status\":\"done_sync\",\"result\":\"%s\",\"elapsedMs\":%lu",
			ok ? "ok" : "failed", elapsed);
		DX12ModRefreshRuntimeStateAfterReload();
		if (ok)
			DX12DumpShaderUsageIfEnabled();
		DX12McpMonitor::Emit(ok ? DX12McpMonitor::Kind::Info : DX12McpMonitor::Kind::Warning,
			ok ? "config_reload_finished" : "config_reload_failed");
		DX12McpMonitor::Emit(DX12McpMonitor::Kind::Phase, "config_load_finished");
		LastReload.store(ok ? 1 : -1, std::memory_order_release);
		InterlockedExchange(&ReloadInProgress, 0);
	}

	static void RequestModReload(const wchar_t *mainConfigPath,
		DX12ModLoadReason reason = DX12ModLoadReason::UserReload)
	{
		if (reason == DX12ModLoadReason::WipeUserConfig &&
			!DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad)) {
			DX12OverlayStatusState::SetWarning(L"Mod loading is disabled by the active DX12 gates");
			return;
		}
		if (reason == DX12ModLoadReason::WipeUserConfig &&
			!DX12StageGates::Enabled(DX12StageGates::Gate::ModConstants)) {
			DX12OverlayStatusState::SetWarning(L"Mod settings execution is disabled by the active DX12 gates");
			return;
		}
		if (InterlockedCompareExchange(&ReloadInProgress, 1, 0) != 0) {
			DX12_LOG("DX12ModRuntimeReload", "\"status\":\"skipped\",\"reason\":\"already_running\"");
			DX12OverlayStatusState::SetWarning(L"Reload already running");
			return;
		}

		DX12OverlayStatusState::SetStatus(L"Reload running");
		// Keep DX11-style semantics: the reload and resident runtime refresh happen
		// as one operation instead of waiting for a later Present tick.
		CompleteReload(reason, mainConfigPath);
	}
};

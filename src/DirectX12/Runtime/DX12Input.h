// Input handling for the overlay and hunting hotkeys.
// Split from DX12Runtime.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12Overlay.h"
#include "DX12McpMonitor.h"

class DX12Input
{
public:
	inline static volatile LONG ReloadInProgress = 0;
	inline static std::atomic<int> LastReload{0};

	static void CompleteReload(DX12ModLoadReason reason = DX12ModLoadReason::UserReload)
	{
		DX12McpMonitor::Emit(DX12McpMonitor::Kind::Phase, "loading_config");
		const DWORD start = GetTickCount();
		DX12_LOG("DX12ModRuntimeReload", "\"status\":\"begin_sync\"");
		const bool ok = DX12ModRuntimeReload(reason);
		const DWORD elapsed = GetTickCount() - start;
		DX12_LOG("DX12ModRuntimeReload",
			"\"status\":\"done_sync\",\"result\":\"%s\",\"elapsedMs\":%lu",
			ok ? "ok" : "failed", elapsed);
		DX12ModRefreshRuntimeStateAfterReload();
		DX12McpMonitor::Emit(ok ? DX12McpMonitor::Kind::Info : DX12McpMonitor::Kind::Warning,
			ok ? "config_reload_finished" : "config_reload_failed");
		DX12McpMonitor::Emit(DX12McpMonitor::Kind::Phase, "config_load_finished");
		LastReload.store(ok ? 1 : -1, std::memory_order_release);
		InterlockedExchange(&ReloadInProgress, 0);
	}

	static void RequestModReload(DX12ModLoadReason reason = DX12ModLoadReason::UserReload)
	{
		if (InterlockedCompareExchange(&ReloadInProgress, 1, 0) != 0) {
			DX12_LOG("DX12ModRuntimeReload", "\"status\":\"skipped\",\"reason\":\"already_running\"");
			DX12OverlayStatusState::SetWarning(L"Reload already running");
			return;
		}

		DX12OverlayStatusState::SetStatus(L"Reload running");
		// Keep DX11-style semantics: the reload and resident runtime refresh happen
		// as one operation instead of waiting for a later Present tick.
		CompleteReload(reason);
	}
};

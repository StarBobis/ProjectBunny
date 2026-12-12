// DXGI/wait hooks, the DX12 runtime shell and UI actions.
// Split from DX12Resources.h; keep declarations in the layer that owns them.
#pragma once

#include "Config/DX12ShaderDirectory.h"

#include "DX12ResourceHookRuntime.h"
#include "../Runtime/DX12Mcp.h"
#include "../Runtime/DX12McpMonitor.h"
#include "../Config/DX12HuntingHotkeys.h"
#include "../Core/DX12Diagnostics.h"
#include "../Core/DX12DirectDrawConfig.h"
#include "../Core/DX12RecordingVariants.h"
#include "../Core/Diag/DX12CrashReport.h"

// Defined in ShaderTools/DX12NativeOverlay.cpp; the declaration also lives in
// DX12Resources.h, but this header must stay self-contained because it is
// included before that umbrella header in every TU.
void DX12NativeOverlayShutdown();
// Also ShaderTools/DX12NativeOverlay.cpp. Arms the one-shot permission that
// lets the skipAll fast path create the overlay's GPU objects, so the HUD
// hotkey works even when no mod is doing per-draw work.
void DX12NativeOverlayRequestInit();

class DXGIHooks
{
public:
	static void Install();
	static void Shutdown();
};

class DX12WaitHooks
{
public:
	static void Install();
	static void Shutdown();
};

// Keeps dbghelp symbol resolution offline. Some engines symbolize a native
// stack trace at moments like a DLSS frame-generation toggle; when the
// search path carries a srv*/symsrv* symbol-server token, symsrv+wininet
// blocks the calling thread on a network fetch (observed: render thread
// frozen inside wininet, game dead). These hooks strip network tokens from
// every search path handed to dbghelp; local symbol resolution is untouched.
class DX12DbgHelpHooks
{
public:
	static void Install();
	static void Shutdown();

	// Path-level guard: every search path handed to dbghelp is sanitized, and
	// a session created before this proxy loaded is rewritten.
	static void InstallDbgHelpHooks(HMODULE dbghelp);

	// Hard backstop: symsrv's retrieval exports are stubbed to fail fast, so
	// no symbol-server path - however and whenever it was configured - can
	// reach the network. Covers sessions created before this proxy loaded or
	// on handles we cannot see.
	static void InstallSymSrvHooks(HMODULE symsrv);

	// Walks the loaded-module list and applies both layers to every dbghelp
	// and symsrv copy found. LoadLibrary interception alone was not enough:
	// the engine's own dbghelp lives in the Windows Kits debuggers directory
	// and pulled its sibling symsrv in without passing through the hooked
	// kernel32 exports, so the stubs were never applied and the render thread
	// parked in wininet anyway. Also called from the freeze watchdog while
	// the game makes no progress - the only window in which a late load can
	// still be caught.
	static void Rescan();
};


class DX12Runtime
{
public:
	using LoadRealD3D12Fn = HMODULE (*)();

	inline static bool Initialized = false;
	inline static Bunny::MigotoConfig Config;
	inline static bool ConfigLoaded = false;
	inline static bool NativePassthrough = false;
	inline static std::atomic<bool> HuntingHudSetupPending{false};
	inline static LoadRealD3D12Fn LoadRealD3D12 = nullptr;

	static DWORD WINAPI WorkerThread(void*)
	{
		DX12_LOG_TEXT("DX12 worker thread started\n");
		if (LoadRealD3D12)
			LoadRealD3D12();

		for (int i = 0; i < 200; ++i) {
			DXGIHooks::Install();
#if DX12_TIMING_BUILD
			// Wait-object instrumentation hooks kernel32 exports process-wide;
			// it exists to attribute stall stacks in TIMING builds and must not
			// ship in normal Release (DX11 has no equivalent global wait hook).
			// Safe to install since Nektra now suspends all threads while
			// patching (DX12HookRegistry ctor), eliminating the torn-patch race
			// that previously corrupted waits (permanent 100ms timeout polling,
			// GPU pegged, flicker).
			DX12WaitHooks::Install();
#endif
			// dbghelp's offline guard ships in every build: a single LoadLibrary
			// hook installed here fires whenever the game (or a plugin) loads
			// dbghelp, no matter how late.
			DX12DbgHelpHooks::Install();
			Sleep(50);
		}

		return 0;
	}

	static void Initialize(HINSTANCE module, LoadRealD3D12Fn loadRealD3D12)
	{
		if (Initialized)
			return;
		Initialized = true;
		LoadRealD3D12 = loadRealD3D12;

		DX12McpMonitor::Attach();
		DX12McpMonitor::Emit(DX12McpMonitor::Kind::Phase, "runtime_initialize");
		DX12RuntimeState::SetModule(module);
		const std::wstring configPath = Bunny::MigotoConfigLocator::FindDefaultConfigPath(module);
		ConfigLoaded = Config.Load(configPath.c_str());
		if (ConfigLoaded)
			Config.Ini().GetBool(L"System", L"native_passthrough", &NativePassthrough);
		bool huntingHudOnly = false;
		if (ConfigLoaded && !NativePassthrough)
			Config.Ini().GetBool(L"System", L"hunting_hud_only", &huntingHudOnly);
		DX12RuntimeState::huntingHudOnly.store(huntingHudOnly, std::memory_order_relaxed);
		bool reserveDirectSRV = false;
		if (ConfigLoaded && !NativePassthrough)
			Config.Ini().GetBool(L"System", L"reserve_direct_draw_slots", &reserveDirectSRV);
		DX12DirectDraw::reserveSlotsAtCreation.store(reserveDirectSRV, std::memory_order_relaxed);
		DX12DirectDraw::nextHeapReservation.store(DX12DirectDraw::MinimumReservation, std::memory_order_relaxed);
		DX12StageGates::Configure(Config.Ini(), huntingHudOnly || NativePassthrough);
		int recordingVariants = 0;
		if (ConfigLoaded && !NativePassthrough)
			Config.Ini().GetInt(L"System", L"recording_variants", &recordingVariants);
		if (recordingVariants >= 0 && recordingVariants <= static_cast<int>(DX12RecordingVariants::allowedMask))
			DX12RecordingVariants::Set(static_cast<unsigned>(recordingVariants));
#if DX12_TIMING_BUILD
		DX12DiagLog::Open();
		if (!NativePassthrough) {
			// The tracked runtime parks the log writer before appending a crash report.
			DX12CrashReportInstall();
			DX12CrashReportSetLogQuiesce(&DX12DiagLog::QuiesceForCrash);
		}
#endif
		if (NativePassthrough) {
			DX12_LOG_FLUSH("DX12NativePassthrough", "\"mode\":\"native\",\"config\":\"%S\"", Config.Path().c_str());
			return;
		}
		DX12_LOG_TEXT(
			"\n*** 3DMigoto DX12 runtime initialized - build swapchain-boundary-v1+crash-code-v2+pso-owned-storage-v3 ***\n");

		DX12SetShaderDumpDirectory(Config.Ini(), ConfigLoaded ? Config.Path().c_str() : nullptr);
		if (ConfigLoaded) {
			bool mcp = false;
			bool backgroundTimings = false;
			int traceFrames = 0;
			Config.Ini().GetBool(L"System", L"mcp_enabled", &mcp);
			Config.Ini().GetBool(L"System", L"timing_background", &backgroundTimings);
			DX12DiagProf::SetBackgroundTimings(backgroundTimings);
			Config.Ini().GetInt(L"System", L"mcp_trace_startup_frames", &traceFrames);
			DX12Mcp::Configure(mcp, traceFrames > 0 && traceFrames <= 300 ? traceFrames : 0);
			DX12_LOG("DX12Config",
				"\"path\":\"%S\"",
				Config.Path().c_str());
			if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad)) {
				HuntingHudSetupPending.store(true, std::memory_order_release);
				DX12_LOG_FLUSH("DX12HuntingHudOnly", "status=scheduled,descriptor_tracking=%s",
					DX12StageGates::CompleteLogical() ? "full" : "partial_or_off");
			} else {
				DX12ModScheduleInitialLoad(Config.Path().c_str());
				DX12OverlayStatusState::SetStatus(L"DX12 mod load deferred until startup reload");
				DX12_LOG("DX12ModRuntimeDeferredLoad",
					"\"status\":\"scheduled\",\"path\":\"%S\"", Config.Path().c_str());
			}
		} else {
			DX12_LOG("DX12Config",
				"\"path\":\"%S\",\"status\":\"missing_or_invalid\",\"error\":\"%S\"",
				configPath.c_str(), Config.Error().c_str());
		}
		DX12HotPathState::Update();

		// Start persistent resource/descriptor tracking queue (wrapper mode)
		DX12ResourceTrackerHooks::Install(nullptr);

		// CreateThread requires a DWORD WINAPI thread entry. Keep the entry
		// as a class method so runtime startup state stays in one module.
		HANDLE thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
		if (thread)
			CloseHandle(thread);
	}

	static void PreparePresent()
	{
		if (DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad)) {
			DX12ModMaybeRunDeferredInitialLoad();
			return;
		}
		if (!HuntingHudSetupPending.load(std::memory_order_acquire) ||
			!HuntingHudSetupPending.exchange(false, std::memory_order_acq_rel))
			return;

		const auto &ini = Config.Ini();
		std::vector<std::wstring> warnings;
		auto keys = DX12HuntingHotkeys::Parse(ini, warnings);
		keys.ReadForegroundSettings(ini, warnings);
		keys.ReadInputSettings(ini, warnings, true);
		const auto hunting = keys.configuredMode;
		DX12HuntingHotkeys::Instance().Install(std::move(keys), DX12HuntingHotkeys::KeyDown);
		int hashLifetime = -1;
		ini.GetInt(L"Hunting", L"overlay_buffer_hash_lifetime", &hashLifetime);
		DX12HuntApplyConfiguration(hunting, hashLifetime);
		for (const auto &warning : warnings)
			DX12_LOG("DX12HuntingHudOnly", "warning=%S", warning.c_str());
		DX12HotPathState::Update();
		DX12_LOG_FLUSH("DX12HuntingHudOnly", "status=ready");
	}

	static void Shutdown()
	{
		DX12_LOG_TEXT("*** 3DMigoto DX12 runtime shutting down ***\n");
		if (NativePassthrough) {
			DX12DiagLog::Close();
			DX12McpMonitor::Detach();
			LoadRealD3D12 = nullptr;
			Initialized = false;
			return;
		}
		DX12Mcp::Close();
		DX12NativeOverlayShutdown();
#if DX12_TIMING_BUILD
		DX12WaitHooks::Shutdown();
#endif
		DX12DbgHelpHooks::Shutdown();
		DXGIHooks::Shutdown();
		DX12HookRegistry::UnhookAll();
		// Unconditional on the build mode: a non-TIMING build opens no log, but
		// it still starts the aggregation pump the first time the profiling HUD
		// is switched on, and that thread has to be joined here. Close() is a
		// no-op when neither the file nor the thread exists.
		DX12DiagLog::Close();
		LoadRealD3D12 = nullptr;
		Initialized = false;
		DX12McpMonitor::Detach();
	}
};

class DX12UiActions
{
public:
	inline static volatile LONG PendingActions = 0;

	template <class ReadKey>
	static std::optional<DX12FrameInput> PollKeyboard(ReadKey read, ULONGLONG now, migoto::InputWindowSource windows = {},
		bool skipInactiveHunting = false)
	{
		std::optional<DX12FrameInput> input;
		const LONG actions = DX12HuntingHotkeys::Instance().Poll(read, now, &input, windows, skipInactiveHunting);
		if (actions)
			InterlockedOr(&PendingActions, actions);
		return input;
	}

	static std::optional<DX12FrameInput> PollKeyboard()
	{
		const ULONGLONG now = GetTickCount64();
		static DWORD sLastInputTick = 0;
		static bool sLastAnyKeyDown = true;
		static ULONGLONG sLastFullPollMs = 0;
		static bool sHasInputTick = false;

		LASTINPUTINFO lii{ sizeof(LASTINPUTINFO), 0 };
		const bool gotLastInput = GetLastInputInfo(&lii) != FALSE;
		const bool modKeyWasDown = DX12HuntingHotkeys::ConsumeLiveModKeyDown();
		const bool idle = gotLastInput && sHasInputTick &&
			lii.dwTime == sLastInputTick &&
			!sLastAnyKeyDown && !modKeyWasDown &&
			(now - sLastFullPollMs) < 100;

		const bool skipInactiveHunting = !DX12HuntIsEnabled();
		if (idle) {
			auto input = PollKeyboard([](int) { return false; }, now, {}, skipInactiveHunting);
			if (input) {
				auto &kb = input->keyboard.emplace();
				kb.tick = now;
				kb.queried.set();
			}
			return input;
		}

		DX12KeyboardSample sharedSample{};
		sharedSample.tick = now;
		bool anyDown = false;
		auto cachedRead = [&](int vk) -> bool {
			if (static_cast<unsigned>(vk) < 256u) {
				if (sharedSample.queried.test(vk))
					return sharedSample.down.test(vk);
				const bool down = DX12HuntingHotkeys::KeyDown(vk);
				sharedSample.queried.set(vk, true);
				sharedSample.down.set(vk, down);
				if (down)
					anyDown = true;
				return down;
			}
			const bool down = DX12HuntingHotkeys::KeyDown(vk);
			if (down)
				anyDown = true;
			return down;
		};
		auto input = PollKeyboard(cachedRead, now, {}, skipInactiveHunting);
		if (input)
			input->keyboard = sharedSample;
		if (gotLastInput) {
			sLastInputTick = lii.dwTime;
			sHasInputTick = true;
		}
		sLastAnyKeyDown = anyDown;
		sLastFullPollMs = now;
		return input;
	}

	static bool Consume()
	{
		// Fast path: UI actions are rare (hotkeys / overlay requests only).
		// The previous code exchanged the shared flag on every present; a
		// plain volatile read keeps the common no-action frame lock-free.
		const LONG pending = PendingActions;
		if (!pending)
			return false;
		const LONG actions = InterlockedExchange(&PendingActions, 0);
		if (!actions)
			return false;
		Apply(actions);
		return true;
	}

	static void Apply(LONG actions)
	{
		if (HasAction(actions, DX12UiActionBits::InputToggled))
			DX12OverlayStatusState::SetTemporary(DX12HuntingHotkeys::Instance().InputStatus(), 1500);

		const bool huntToggleRequested = HasAction(actions, DX12UiActionBits::HuntToggle);

		if (huntToggleRequested)
			DX12HuntToggle();
		if (!huntToggleRequested && DX12HuntIsEnabled()) {
			if (HasAction(actions, DX12UiActionBits::HuntPreviousVS))
				DX12HuntPreviousVS();
			if (HasAction(actions, DX12UiActionBits::HuntNextVS))
				DX12HuntNextVS();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousPS))
				DX12HuntPreviousPS();
			if (HasAction(actions, DX12UiActionBits::HuntNextPS))
				DX12HuntNextPS();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousCS))
				DX12HuntPreviousCS();
			if (HasAction(actions, DX12UiActionBits::HuntNextCS))
				DX12HuntNextCS();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousIB))
				DX12HuntPreviousIB();
			if (HasAction(actions, DX12UiActionBits::HuntNextIB))
				DX12HuntNextIB();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousVB))
				DX12HuntPreviousVB();
			if (HasAction(actions, DX12UiActionBits::HuntNextVB))
				DX12HuntNextVB();
			if (HasAction(actions, DX12UiActionBits::HuntMarkVS))
				DX12HuntCopySelectedHash(HuntCopyTarget::VS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkPS))
				DX12HuntCopySelectedHash(HuntCopyTarget::PS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkCS))
				DX12HuntCopySelectedHash(HuntCopyTarget::CS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkIB))
				DX12HuntCopySelectedHash(HuntCopyTarget::IB);
			if (HasAction(actions, DX12UiActionBits::HuntMarkVB))
				DX12HuntCopySelectedHash(HuntCopyTarget::VB);
			if (HasAction(actions, DX12UiActionBits::HuntReset))
				DX12HuntResetSelection();
		}
		if (HasAction(actions, DX12UiActionBits::FrameAnalysis))
			RunFrameAnalysisRequest();
		if (HasAction(actions, DX12UiActionBits::ShaderDump))
			DX12RequestShaderDump();
		if (HasAction(actions, DX12UiActionBits::WipeUserConfig))
			DX12Input::RequestModReload(DX12Runtime::Config.Path().c_str(), DX12ModLoadReason::WipeUserConfig);
		else if (HasAction(actions, DX12UiActionBits::ModReload))
			DX12Input::RequestModReload(DX12Runtime::Config.Path().c_str());
		// Outside the hunting gate on purpose: the profiling HUD works with
		// hunting off, and it never touches the hot-path gates.
		if (HasAction(actions, DX12UiActionBits::ProfHudCycle))
			HandleProfilingHudCycle();
		if (HasAction(actions, DX12UiActionBits::ProfHudFreeze))
			HandleProfilingHudFreeze();
	}

	static void HandleProfilingHudCycle()
	{
		DX12ProfilingCycleMode();
		// Switching the HUD on has to be able to bring the overlay up even on
		// the skipAll fast path, which is the only path a session with no
		// per-draw mod work ever takes.
		if (DX12ProfilingHud::IsEnabled())
			DX12NativeOverlayRequestInit();
		DX12OverlayStatusState::SetTemporary(
			DX12ProfilingHudStatus(), 1500);
	}

	static void HandleProfilingHudFreeze()
	{
		if (!DX12ProfilingHud::IsEnabled())
			return;
		DX12ProfilingHud::ToggleFreeze();
		DX12OverlayStatusState::SetTemporary(
			DX12ProfilingHudStatus(), 1500);
	}

	// One transient notice line describing the HUD state, so the mode switch is
	// visible even while the report itself is frozen.
	static const wchar_t *DX12ProfilingHudStatus()
	{
		static wchar_t text[96];
		swprintf_s(text, L"Profiling HUD: %S%s",
			DX12ProfilingHud::ModeName(DX12ProfilingHud::GetMode()),
			DX12ProfilingHud::IsFrozen() ? L" (frozen)" : L"");
		return text;
	}

	static bool HasAction(LONG actions, DX12UiActionBits action)
	{
		return (actions & static_cast<LONG>(action)) != 0;
	}

	static bool RunFrameAnalysisRequest()
	{
		if (!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorHistory)) {
			DX12OverlayStatusState::SetWarning(L"Frame analysis requires continuous SRV/UAV views and descriptor history");
			return false;
		}
		DX12_LOG("DX12UiAction", "\"action\":\"FrameAnalysisRequest\"");
		if (DX12FrameAnalysis::IsActive() || DX12ShaderDumpIsBusy())
			return false;
		if (!DX12RuntimeState::IsHuntingMode()) {
			DX12_LOG("FrameAnalysisBeginFailed", "\"reason\":\"requires_hunting_mode\"");
			DX12OverlayStatusState::SetWarning(L"Enable Hunting before Frame Dump");
			return false;
		}
		if (DX12FrameAnalysis::Begin()) {
			DX12FrameAnalysis::LogJsonFunc("FrameAnalysisArmed", nullptr);
			DX12FrameAnalysis::RequestCapture();
			DX12OverlayStatusState::SetStatus(L"Frame analysis armed");
			return true;
		} else {
			DX12_LOG("FrameAnalysisBeginFailed", "\"reason\":\"create_directory_failed\"");
			DX12OverlayStatusState::SetError(L"Frame analysis failed: cannot create directory");
			return false;
		}
	}
};

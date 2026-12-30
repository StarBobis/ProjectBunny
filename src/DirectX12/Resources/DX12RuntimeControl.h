// DXGI/wait hooks, the DX12 runtime shell and UI actions.
// Split from DX12Resources.h; keep declarations in the layer that owns them.
#pragma once

#include "Config/DX12ShaderDirectory.h"

#include "DX12ResourceHookRuntime.h"
#include "SSMTPersistentSettings.h"
#include "../Runtime/DX12Mcp.h"
#include "../Runtime/DX12McpMonitor.h"
#include "../Config/DX12HuntingHotkeys.h"
#include "../Core/DX12Diagnostics.h"
#include "../Core/DX12Version.h"
#include "../Core/DX12DirectDrawConfig.h"
#include "../Core/DX12RecordingVariants.h"
#include "../Core/Diag/DX12CrashReport.h"
#include "../Core/Diag/DX12HooksLog.h"
#include "../Presentation/DX12DeviceWindowHooks.h"
#include "../Presentation/DX12HostedReShade.h"
#include "../Proxy/DX12LoadLibraryRedirect.h"
#include "../Proxy/DX12ExtraLibraries.h"

// Defined in ShaderTools/DX12NativeOverlay.cpp; the declaration also lives in
// DX12Resources.h, but this header must stay self-contained because it is
// included before that umbrella header in every TU.
void DX12NativeOverlayInvalidate(IDXGISwapChain *swapChain);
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
	using EnsureInitFn = void (*)();
	using WaitForDebuggerFn = void (*)(int level);

	inline static bool Initialized = false;
	inline static Bunny::MigotoConfig Config;
	inline static bool ConfigLoaded = false;
	inline static bool NativePassthrough = false;
	inline static std::atomic<bool> HuntingHudSetupPending{false};
	inline static std::atomic<bool> WorkerStarted{false};
	inline static std::atomic<bool> AtExitPersistRegistered{false};
	inline static std::atomic<WaitForDebuggerFn> WaitForDebuggerOverride{nullptr};
	inline static LoadRealD3D12Fn LoadRealD3D12 = nullptr;
	inline static EnsureInitFn EnsureDeferredInit = nullptr;

	// DX11 parity (IniHandler.cpp:4603-4608): load includes synchronously at
	// startup when config_initialization_delay < 0 OR skip_early_includes_load = 0.
	static bool ShouldLoadIncludesSynchronouslyAtStartup(
		std::optional<int> configInitDelaySeconds, bool skipEarlyIncludesLoad) noexcept
	{
		return (configInitDelaySeconds.has_value() && *configInitDelaySeconds < 0) ||
			!skipEarlyIncludesLoad;
	}

	// DX11 parity (HackerDXGI.cpp:256-261): unless config_initialization_delay < 0,
	// still schedule the delayed post-startup reload after the configured delay.
	static bool ShouldScheduleDeferredReload(std::optional<int> configInitDelaySeconds) noexcept
	{
		return !configInitDelaySeconds.has_value() || *configInitDelaySeconds >= 0;
	}

	static void HandleWaitForDebugger(int level)
	{
		if (level <= 0)
			return;
		if (WaitForDebuggerFn fn = WaitForDebuggerOverride.load(std::memory_order_acquire)) {
			fn(level);
			return;
		}
		while (!IsDebuggerPresent())
			Sleep(250);
		if (level > 1)
			__debugbreak();
	}

	static void OnNormalProcessExit()
	{
		if (Initialized && !NativePassthrough) {
			SSMTSettings::BeginExitSave();
			DX12ModSavePersistStateOnExit();
		}
	}

	static DX12DiagLog::Verbosity ResolveVerbosityFromDocument(const Bunny::IniDocument &ini)
	{
		std::wstring levelText;
		ini.GetGlobalString(L"Logging", L"log_level", &levelText);
		levelText = Bunny::IniDocumentText::Trim(levelText);

		std::optional<bool> callsOpt;
		bool callsVal = false;
		if (ini.GetGlobalBool(L"Logging", L"calls", &callsVal))
			callsOpt = callsVal;

		std::optional<bool> debugOpt;
		bool debugVal = false;
		if (ini.GetGlobalBool(L"Logging", L"debug", &debugVal))
			debugOpt = debugVal;

		return DX12DiagLog::ResolveVerbosity(levelText.c_str(), callsOpt, debugOpt);
	}

	static bool ShouldOpenHooksLog(const Bunny::IniDocument &ini)
	{
		std::wstring levelText;
		ini.GetGlobalString(L"Logging", L"log_level", &levelText);
		levelText = Bunny::IniDocumentText::Trim(levelText);
		if (!levelText.empty()) {
			if (!_wcsicmp(levelText.c_str(), L"disabled")) return false;
			if (!_wcsicmp(levelText.c_str(), L"warning"))  return false;
			if (!_wcsicmp(levelText.c_str(), L"info"))     return false;
			if (!_wcsicmp(levelText.c_str(), L"debug"))    return true;
		}
		bool callsVal = false;
		const bool hasCalls = ini.GetGlobalBool(L"Logging", L"calls", &callsVal);
		if (hasCalls && !callsVal)
			return false;
		bool debugVal = false;
		if (ini.GetGlobalBool(L"Logging", L"debug", &debugVal) && debugVal)
			return true;
		return ResolveVerbosityFromDocument(ini) == DX12DiagLog::Verbosity::DEBUG;
	}

	static void StartWorkerThread(EnsureInitFn ensureInit = nullptr)
	{
		if (ensureInit)
			EnsureDeferredInit = ensureInit;
		if (WorkerStarted.exchange(true, std::memory_order_acq_rel))
			return;
		HANDLE thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
		if (thread)
			CloseHandle(thread);
		else
			WorkerStarted.store(false, std::memory_order_release);
	}

	static DWORD WINAPI WorkerThread(void*)
	{
		if (EnsureDeferredInit)
			EnsureDeferredInit();
		if (NativePassthrough)
			return 0;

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
			Config.Ini().GetGlobalBool(L"System", L"native_passthrough", &NativePassthrough);
		bool huntingHudOnly = false;
		if (ConfigLoaded && !NativePassthrough)
			Config.Ini().GetGlobalBool(L"System", L"hunting_hud_only", &huntingHudOnly);
		DX12RuntimeState::huntingHudOnly.store(huntingHudOnly, std::memory_order_relaxed);
		bool reserveDirectSRV = false;
		if (ConfigLoaded && !NativePassthrough)
			Config.Ini().GetGlobalBool(L"System", L"reserve_direct_draw_slots", &reserveDirectSRV);
		DX12DirectDraw::reserveSlotsAtCreation.store(reserveDirectSRV, std::memory_order_relaxed);
		DX12DirectDraw::nextHeapReservation.store(DX12DirectDraw::MinimumReservation, std::memory_order_relaxed);
		DX12StageGates::Configure(Config.Ini(), huntingHudOnly || NativePassthrough);
		int recordingVariants = 0;
		if (ConfigLoaded && !NativePassthrough)
			Config.Ini().GetGlobalInt(L"System", L"recording_variants", &recordingVariants);
		if (recordingVariants >= 0 && recordingVariants <= static_cast<int>(DX12RecordingVariants::allowedMask))
			DX12RecordingVariants::Set(static_cast<unsigned>(recordingVariants));
		bool unbufferedLog = false;
		bool showWarnings = true;
		bool debugLocks = false;
		bool forceCpuAffinity = false;
		int waitForDebugger = 0;
		bool crashDumpEnabled = true;
		int legacyCrashHandler = 0;
		int dllInitDelayMs = 0;
		bool skipEarlyIncludesLoad = true;
		std::optional<int> configInitDelaySeconds;
		if (ConfigLoaded) {
			Config.Ini().GetGlobalBool(L"Logging", L"unbuffered", &unbufferedLog);
			Config.Ini().GetGlobalBool(L"Logging", L"show_warnings", &showWarnings);
			Config.Ini().GetGlobalBool(L"Logging", L"debug_locks", &debugLocks);
			Config.Ini().GetGlobalBool(L"Logging", L"force_cpu_affinity", &forceCpuAffinity);
			Config.Ini().GetGlobalInt(L"Logging", L"waitfordebugger", &waitForDebugger);
			Config.Ini().GetGlobalBool(L"Logging", L"crash_dump", &crashDumpEnabled);
			Config.Ini().GetGlobalInt(L"Logging", L"crash", &legacyCrashHandler);
			Config.Ini().GetGlobalInt(L"System", L"dll_initialization_delay", &dllInitDelayMs);
			Config.Ini().GetGlobalBool(L"System", L"skip_early_includes_load", &skipEarlyIncludesLoad);
			bool skipSwapChainWrap = false;
			if (Config.Ini().GetGlobalBool(L"System", L"skip_swapchain_wrap", &skipSwapChainWrap))
				DX12DeviceConfig::SetSkipSwapChainWrap(skipSwapChainWrap);
			int parsedConfigDelay = 0;
			if (Config.Ini().GetGlobalInt(L"System", L"config_initialization_delay", &parsedConfigDelay))
				configInitDelaySeconds = parsedConfigDelay;
		}
		DX12DiagLog::SetUnbuffered(unbufferedLog);
		DX12OverlayStatusState::SetShowWarnings(showWarnings);
		DX12HotPathState::debugLocks.store(debugLocks, std::memory_order_relaxed);
		DX12LockOrderChecker::SetEnabled(debugLocks);
		DX12LockOrderChecker::SetWarningCallback([](const char *msg) {
			if (!msg || !msg[0])
				return;
			const std::string backtrace = DX12LockOrderChecker::LastCycleBacktrace();
			if (!backtrace.empty())
				DX12_LOG_WARNING("DX12LockOrder", "\"message\":\"%s\",\"stack\":\"%s\"", msg, backtrace.c_str());
			else
				DX12_LOG_WARNING("DX12LockOrder", "\"message\":\"%s\"", msg);
			wchar_t wide[512] = {};
			if (MultiByteToWideChar(CP_UTF8, 0, msg, -1, wide, ARRAYSIZE(wide)) > 0)
				DX12OverlayStatusState::SetWarning(wide);
		});
		if (forceCpuAffinity)
			SetProcessAffinityMask(GetCurrentProcess(), 1);
		const auto startupVerbosity = ConfigLoaded
			? ResolveVerbosityFromDocument(Config.Ini())
			: DX12DiagLog::ResolveVerbosity(L"", std::nullopt, std::nullopt);
		if (ConfigLoaded)
			DX12DiagLog::ApplyVerbosity(startupVerbosity);
		else
			DX12DiagLog::ConfigureFromIni(nullptr);
		// Install crash reporting, logging, LoadLibrary redirect, and DXGI hooks
		// before waitfordebugger / dll_initialization_delay so startup faults and
		// early factory creation are always covered (matching DX11 order).
		if (!NativePassthrough) {
			if (legacyCrashHandler != 0) {
				// DX11 parity: [Logging] crash = 1 / 2 installs the legacy
				// 3DM-*.dmp / interactive handler and suppresses silent CrashDumps\.
				DX12CrashReportSetLogQuiesce(&DX12DiagLog::QuiesceForCrash);
				DX12CrashReportInstallLegacy(legacyCrashHandler);
			} else if (crashDumpEnabled) {
				// Works in both Release and TIMING builds; parks async log writer when active.
				DX12CrashReportInstall();
				DX12CrashReportSetLogQuiesce(&DX12DiagLog::QuiesceForCrash);
			}
		}
		if (!NativePassthrough && ConfigLoaded && ShouldOpenHooksLog(Config.Ini()))
			DX12HooksLog::OpenForModule(module);
		if (ConfigLoaded) {
			DX12LoadLibraryRedirect::ConfigureFromDocument(Config.Ini(), module);
			DX12ExtraLibraries::ConfigureFromDocument(Config.Ini(), module);
		} else {
			DX12LoadLibraryRedirect::Configure(DX12LoadLibraryRedirect::kDefaultMode, false);
		}
		if (!NativePassthrough && DX12LoadLibraryRedirect::EffectiveMode() > 1)
			DX12DbgHelpHooks::Install();
		if (!NativePassthrough && ConfigLoaded) {
			if (!DX12ExtraLibraries::ConfiguredPathsSnapshot().empty() && !GetModuleHandleW(L"dxgi.dll")) {
				// Preload System32\dxgi.dll outside the loader lock before extra_libraries
				// (such as OptiScaler.dll) run their DllMain GPU identification, and so
				// DXGIHooks::Install() below can chain CreateSwapChain* immediately.
				LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			}
			const size_t extraLoaded = DX12ExtraLibraries::LoadConfiguredLibraries();
			if (extraLoaded > 0 || DX12ExtraLibraries::FailedLoadCount() > 0) {
				DX12_LOG_WARNING_FLUSH("DX12ExtraLibraries",
					"event=startup_load,loaded=%zu,failed=%llu,blockedSelf=%llu",
					extraLoaded,
					static_cast<unsigned long long>(DX12ExtraLibraries::FailedLoadCount()),
					static_cast<unsigned long long>(DX12ExtraLibraries::BlockedSelfCount()));
			}
		}
		if (!NativePassthrough)
			DXGIHooks::Install();
		HandleWaitForDebugger(waitForDebugger);
		if (dllInitDelayMs > 0)
			Sleep(static_cast<DWORD>(dllInitDelayMs));
		DX12_LOG_WARNING_FLUSH("DX12Lifecycle",
			"event=init,version=%s,verbosity=%d,configLoaded=%d,nativePassthrough=%d,huntingHudOnly=%d,reserveSlots=%d,nativePalette=%d",
			MigotoDx12FileVersionString(),
			static_cast<int>(DX12DiagLog::GetVerbosity()),
			ConfigLoaded ? 1 : 0,
			NativePassthrough ? 1 : 0,
			huntingHudOnly ? 1 : 0,
			reserveDirectSRV ? 1 : 0,
			DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews) ? 1 : 0);
		if (NativePassthrough) {
			DX12_LOG_FLUSH("DX12NativePassthrough", "\"mode\":\"native\",\"config\":\"%S\"", Config.Path().c_str());
			return;
		}
		if (!AtExitPersistRegistered.exchange(true, std::memory_order_acq_rel)) {
			if (!SSMTSettings::ReserveExitFilenames())
				DX12_LOG("DX12UserConfig", "\"status\":\"exit_reservation_failed\"");
			std::atexit(&DX12Runtime::OnNormalProcessExit);
		}
		DX12_LOG_TEXT(
			"\n*** 3DMigoto DX12 runtime initialized - version %s (swapchain-boundary-v1+crash-code-v2+pso-owned-storage-v3) ***\n",
			MigotoDx12FileVersionString());

		if (ConfigLoaded) {
			const std::wstring conflictingIni =
				Bunny::MigotoConfigLocator::DetectConflictingConfigPath(Config.Path().c_str(), module);
			if (!conflictingIni.empty()) {
				const std::wstring warn = L"WARNING: Conflicting d3dx.ini detected: " + conflictingIni +
					L" (using " + Config.Path() + L")";
				DX12_LOG_WARNING("DX12Config", "\"warning\":\"%S\"", warn.c_str());
				DX12OverlayStatusState::SetWarning(warn.c_str());
			}
		}

		DX12SetShaderDumpDirectory(Config.Ini(), ConfigLoaded ? Config.Path().c_str() : nullptr,
			!DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad));
		if (ConfigLoaded) {
			DX12DeviceConfig::Apply(Bunny::ParseDeviceSettings(Config.Ini()));
			DX12DeviceWindowHooks::ApplyForCurrentConfig();
			bool mcp = false;
			bool backgroundTimings = false;
			int traceFrames = 0;
			Config.Ini().GetGlobalBool(L"System", L"mcp_enabled", &mcp);
			Config.Ini().GetGlobalBool(L"System", L"timing_background", &backgroundTimings);
			DX12DiagProf::SetBackgroundTimings(backgroundTimings);
			Config.Ini().GetGlobalInt(L"System", L"mcp_trace_startup_frames", &traceFrames);
			DX12Mcp::Configure(mcp, traceFrames > 0 && traceFrames <= 300 ? traceFrames : 0);
			DX12_LOG("DX12Config",
				"\"path\":\"%S\"",
				Config.Path().c_str());
			if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad)) {
				HuntingHudSetupPending.store(true, std::memory_order_release);
				DX12_LOG_FLUSH("DX12HuntingHudOnly", "status=scheduled,descriptor_tracking=%s",
					DX12StageGates::CompleteLogical() ? "full" : "partial_or_off");
			} else if (ShouldLoadIncludesSynchronouslyAtStartup(configInitDelaySeconds, skipEarlyIncludesLoad)) {
				// DX11 parity: load synchronously during initialization when
				// config_initialization_delay < 0 OR skip_early_includes_load = 0.
				std::wstring initStatus;
				bool initWarn = false;
				bool initErr = false;
				const bool loadedNow = DX12ModRuntimeLoad(
					Config.Path().c_str(), &initStatus, &initWarn, &initErr, DX12ModLoadReason::Initial);
				if (loadedNow) {
					DX12ModRefreshRuntimeStateAfterReload();
					if (!initStatus.empty()) {
						if (initErr)
							DX12OverlayStatusState::SetError(initStatus.c_str());
						else if (initWarn)
							DX12OverlayStatusState::SetWarning(initStatus.c_str());
						else
							DX12OverlayStatusState::SetStatus(initStatus.c_str());
					}
					DX12_LOG("DX12ModRuntimeImmediateLoad", "\"status\":\"ok\",\"path\":\"%S\"", Config.Path().c_str());
				}
				if (!loadedNow || ShouldScheduleDeferredReload(configInitDelaySeconds)) {
					DX12ModScheduleInitialLoad(Config.Path().c_str(), configInitDelaySeconds, skipEarlyIncludesLoad);
					if (!loadedNow)
						DX12_LOG_WARNING("DX12ModRuntimeImmediateLoad", "\"status\":\"failed_deferred\",\"path\":\"%S\"", Config.Path().c_str());
				}
			} else {
				DX12ModScheduleInitialLoad(Config.Path().c_str(), configInitDelaySeconds, skipEarlyIncludesLoad);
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

		StartWorkerThread();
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
		const bool verboseOverlay = keys.verboseOverlay;
		const bool tuneEnable = keys.tuneEnable;
		const float tuneStep = keys.tuneStep;
		const auto markingMode = keys.markingMode;
		const uint32_t markingActions = keys.markingActions;
		const auto perfInterval = keys.monitorPerformanceInterval;
		DX12HuntingHotkeys::Instance().Install(std::move(keys), DX12HuntingHotkeys::KeyDown);
		int hashLifetime = -1;
		ini.GetGlobalInt(L"Hunting", L"overlay_buffer_hash_lifetime", &hashLifetime);
		std::wstring regionOpt;
		if (hashLifetime < 0 && ini.GetGlobalString(L"Rendering", L"track_region_hashes", &regionOpt)) {
			if (MigotoCommandVmUtils::ReadEarlyIniBoolean(regionOpt).value_or(false))
				hashLifetime = 0;
		}
		DX12ProfilingHud::SetRefreshIntervalSeconds(perfInterval.value_or(0.0f));
		DX12HuntApplyConfiguration(hunting, hashLifetime, verboseOverlay, tuneEnable, tuneStep, markingMode, markingActions);
		for (const auto &warning : warnings)
			DX12_LOG("DX12HuntingHudOnly", "warning=%S", warning.c_str());
		DX12HotPathState::Update();
		DX12_LOG_FLUSH("DX12HuntingHudOnly", "status=ready");
	}

	static void Shutdown()
	{
		DX12_LOG_WARNING_FLUSH("DX12Lifecycle", "event=shutdown,presents=%ld", DX12RuntimeState::GetPresentCount());
		DX12_LOG_TEXT("*** 3DMigoto DX12 runtime shutting down ***\n");
		if (NativePassthrough) {
			DX12DiagLog::Close();
			DX12McpMonitor::Detach();
			LoadRealD3D12 = nullptr;
			EnsureDeferredInit = nullptr;
			WorkerStarted.store(false, std::memory_order_release);
			Initialized = false;
			return;
		}
		DX12Mcp::Close();
		DX12ShutdownActiveNamespacePreload();
		DX12NativeOverlayShutdown();
		DX12DeviceWindowHooks::Shutdown();
#if DX12_TIMING_BUILD
		DX12WaitHooks::Shutdown();
#endif
		DX12DbgHelpHooks::Shutdown();
		DXGIHooks::Shutdown();
		DX12HookRegistry::UnhookAll();
		DX12HooksLog::Close();
		DX12CrashReportShutdownStandbyWorker();
		// Unconditional on the build mode: a non-TIMING build opens no log, but
		// it still starts the aggregation pump the first time the profiling HUD
		// is switched on, and that thread has to be joined here. Close() is a
		// no-op when neither the file nor the thread exists.
		DX12DiagLog::Close();
		LoadRealD3D12 = nullptr;
		EnsureDeferredInit = nullptr;
		WorkerStarted.store(false, std::memory_order_release);
		Initialized = false;
		DX12McpMonitor::Detach();
	}
};

class DX12UiActions
{
public:
	inline static volatile LONG64 PendingActions = 0;

	template <class ReadKey>
	static std::optional<DX12FrameInput> PollKeyboard(ReadKey read, ULONGLONG now, migoto::InputWindowSource windows = {})
	{
		std::optional<DX12FrameInput> input;
		const LONG64 actions = DX12HuntingHotkeys::Instance().Poll(read, now, &input, windows);
		if (actions)
			InterlockedOr64(&PendingActions, actions);
		return input;
	}

	static std::optional<DX12FrameInput> PollKeyboard()
	{
		return PollKeyboard(DX12HuntingHotkeys::KeyDown, GetTickCount64());
	}

	static bool Consume()
	{
		// Fast path: UI actions are rare (hotkeys / overlay requests only).
		// The previous code exchanged the shared flag on every present; a
		// plain volatile read keeps the common no-action frame lock-free.
		const LONG64 pending = PendingActions;
		if (!pending)
			return false;
		const LONG64 actions = InterlockedExchange64(&PendingActions, 0);
		if (!actions)
			return false;
		Apply(actions);
		return true;
	}

	static void Apply(LONG64 actions)
	{
		if (HasAction(actions, DX12UiActionBits::InputToggled))
			DX12OverlayStatusState::SetTemporary(DX12HuntingHotkeys::Instance().InputStatus(), 1500);

		if (HasAction(actions, DX12UiActionBits::ShowOriginalDown))
			DX12HuntSetShowOriginal(true);
		if (HasAction(actions, DX12UiActionBits::ShowOriginalUp))
			DX12HuntSetShowOriginal(false);
		if (HasAction(actions, DX12UiActionBits::ReloadFixes))
			DX12ModReloadShaderFixesOnly();
		if (HasAction(actions, DX12UiActionBits::ToggleFullScreen)) {
			const int nextMode = DX12DeviceConfig::ToggleFullScreen();
			DX12_LOG("DX12Device", "\"event\":\"toggle_full_screen\",\"full_screen\":%d", nextMode);
			DX12OverlayStatusState::SetTemporary(
				nextMode > 0 ? L"Forced fullscreen enabled (next mode switch)" : L"Forced fullscreen disabled", 2000);
		}
		if (HasAction(actions, DX12UiActionBits::ForceFullScreen)) {
			IDXGISwapChain *activeSwapChain = nullptr;
			if (DX12RuntimeState::AcquireActiveSwapChain(&activeSwapChain) && activeSwapChain) {
				DX12HostedReShadeRuntime::Instance().ResetIfSwapChain(activeSwapChain);
				DX12NativeOverlayInvalidate(activeSwapChain);
				activeSwapChain->SetFullscreenState(TRUE, nullptr);
				const HRESULT resizeHr = activeSwapChain->ResizeBuffers(
					0, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
				if (SUCCEEDED(resizeHr)) {
					DXGI_SWAP_CHAIN_DESC desc{};
					if (SUCCEEDED(activeSwapChain->GetDesc(&desc)) &&
						desc.BufferDesc.Width > 0 && desc.BufferDesc.Height > 0) {
						if (!DX12DeviceConfig::HasFakeBackBuffersFor(activeSwapChain))
							DX12DeviceConfig::RecordSwapChainResolution(
								desc.BufferDesc.Width, desc.BufferDesc.Height, desc.OutputWindow);
						if (DX12DeviceConfig::GetResolutionFrom() != DX12GetResolutionFrom::DepthStencil)
							DX12SetTextureMatchResolution(desc.BufferDesc.Width, desc.BufferDesc.Height);
					}
				}
				activeSwapChain->Release();
			} else {
				DX12_LOG_WARNING("DX12Device", "\"event\":\"force_full_screen_on_key\",\"status\":\"no_swapchain\"");
				DX12OverlayStatusState::SetError(L"force_full_screen_on_key failed: no active swap chain");
			}
		}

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
			if (HasAction(actions, DX12UiActionBits::HuntPreviousGS))
				DX12HuntPreviousGS();
			if (HasAction(actions, DX12UiActionBits::HuntNextGS))
				DX12HuntNextGS();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousDS))
				DX12HuntPreviousDS();
			if (HasAction(actions, DX12UiActionBits::HuntNextDS))
				DX12HuntNextDS();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousHS))
				DX12HuntPreviousHS();
			if (HasAction(actions, DX12UiActionBits::HuntNextHS))
				DX12HuntNextHS();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousIB))
				DX12HuntPreviousIB();
			if (HasAction(actions, DX12UiActionBits::HuntNextIB))
				DX12HuntNextIB();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousVB))
				DX12HuntPreviousVB();
			if (HasAction(actions, DX12UiActionBits::HuntNextVB))
				DX12HuntNextVB();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousVBSlot))
				DX12HuntPreviousVBSlot();
			if (HasAction(actions, DX12UiActionBits::HuntNextVBSlot))
				DX12HuntNextVBSlot();
			if (HasAction(actions, DX12UiActionBits::HuntPreviousRT))
				DX12HuntPreviousRT();
			if (HasAction(actions, DX12UiActionBits::HuntNextRT))
				DX12HuntNextRT();
			if (HasAction(actions, DX12UiActionBits::HuntMarkVS))
				DX12HuntCopySelectedHash(HuntCopyTarget::VS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkPS))
				DX12HuntCopySelectedHash(HuntCopyTarget::PS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkCS))
				DX12HuntCopySelectedHash(HuntCopyTarget::CS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkGS))
				DX12HuntCopySelectedHash(HuntCopyTarget::GS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkDS))
				DX12HuntCopySelectedHash(HuntCopyTarget::DS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkHS))
				DX12HuntCopySelectedHash(HuntCopyTarget::HS);
			if (HasAction(actions, DX12UiActionBits::HuntMarkIB))
				DX12HuntCopySelectedHash(HuntCopyTarget::IB);
			if (HasAction(actions, DX12UiActionBits::HuntMarkVB))
				DX12HuntCopySelectedHash(HuntCopyTarget::VB);
			if (HasAction(actions, DX12UiActionBits::HuntMarkRT))
				DX12HuntCopySelectedHash(HuntCopyTarget::RT);
			if (HasAction(actions, DX12UiActionBits::HuntNextMarkingMode))
				DX12HuntNextMarkingMode();
			if (HasAction(actions, DX12UiActionBits::HuntReset))
				DX12HuntResetSelection();
			if (HasAction(actions, DX12UiActionBits::Tune1Up))
				DX12HuntTuneAdjust(0, 1);
			if (HasAction(actions, DX12UiActionBits::Tune1Down))
				DX12HuntTuneAdjust(0, -1);
			if (HasAction(actions, DX12UiActionBits::Tune2Up))
				DX12HuntTuneAdjust(1, 1);
			if (HasAction(actions, DX12UiActionBits::Tune2Down))
				DX12HuntTuneAdjust(1, -1);
			if (HasAction(actions, DX12UiActionBits::Tune3Up))
				DX12HuntTuneAdjust(2, 1);
			if (HasAction(actions, DX12UiActionBits::Tune3Down))
				DX12HuntTuneAdjust(2, -1);
			if (HasAction(actions, DX12UiActionBits::Tune4Up))
				DX12HuntTuneAdjust(3, 1);
			if (HasAction(actions, DX12UiActionBits::Tune4Down))
				DX12HuntTuneAdjust(3, -1);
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
		if (HasAction(actions, DX12UiActionBits::ModsToggle))
			HandleModsToggle();
	}

	static void HandleModsToggle()
	{
		const bool enabled = DX12RuntimeState::ToggleModsMasterEnabled();
		DX12ModRefreshRuntimeStateAfterReload();
		DX12NativeOverlayRequestInit();
		DX12OverlayStatusState::SetTemporary(
			enabled ? L"Mods: ON (F6)" : L"Mods: OFF (F6)", 2000);
		DX12_LOG("DX12UiAction", "\"action\":\"ModsToggle\",\"enabled\":%s",
			enabled ? "true" : "false");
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
		if (DX12ProfilingHud::IsFrozen() && DX12DiagLog::CanEmit(migoto::LogVerbosity::INFO)) {
			char snapshot[DX12ProfilingHud::kTextBytes] = {};
			const size_t len = DX12ProfilingHud::CopyCurrentReport(snapshot, sizeof(snapshot));
			if (len > 0) {
				std::string plain = DX12ProfilingHud::StripColumnMarkers(std::string_view(snapshot, len));
				if (!plain.empty()) {
					if (plain.back() != '\n')
						plain.push_back('\n');
					DX12_LOG_TEXT("*** Profiling HUD frozen (%s) ***\n",
						DX12ProfilingHud::ModeName(DX12ProfilingHud::GetMode()));
					DX12DiagLog::EnqueueRawBlock(plain.data(), plain.size());
				}
			}
		}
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

	static bool HasAction(LONG64 actions, DX12UiActionBits action)
	{
		return (actions & static_cast<LONG64>(action)) != 0;
	}

	static bool RunFrameAnalysisRequest(bool abortIfActive = true)
	{
		if (!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorHistory)) {
			DX12OverlayStatusState::SetWarning(L"Frame analysis requires continuous SRV/UAV views and descriptor history");
			return false;
		}
		DX12_LOG("DX12UiAction", "\"action\":\"FrameAnalysisRequest\"");
		if (DX12FrameAnalysis::IsActive()) {
			if (!abortIfActive)
				return false;
			DX12FrameAnalysis::LogJsonFunc("FrameAnalysisAborted", nullptr);
			DX12FrameAnalysis::End();
			DX12CaptureLedger::EndCapture();
			DX12CaptureLedger::Clear();
			DX12HotPathState::Update();
			DX12CommandListRuntime::BumpTrackingGeneration();
			DX12OverlayStatusState::SetTemporary(L"Frame analysis aborted", 2500);
			return false;
		}
		if (DX12ShaderDumpIsBusy())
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

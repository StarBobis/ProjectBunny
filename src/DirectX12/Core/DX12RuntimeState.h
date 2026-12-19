#pragma once

// Global DX12 runtime mode, module handle, and per-frame counter shards.
// Split out of Core/DX12Diagnostics.h; include that umbrella header from existing code.
#include "DX12CoreModels.h"
#include "DX12DeviceConfig.h"
#include "DX12StageGates.h"
#include "FrameClock.h"
#include <dxgi1_4.h>

enum class DX12RuntimeMode : LONG
{
	Mod = 0,
	Hunting = 1,
};

class DX12RuntimeState
{
public:
	inline static HINSTANCE module = nullptr;
	inline static std::atomic<LONG> presentCount{ 0 };
	inline static std::atomic<LONG> frameWorkItems{ 0 };
	inline static std::atomic<LONG> runtimeMode{ static_cast<LONG>(DX12RuntimeMode::Mod) };
	// Selected at startup. Shader/IA observation remains available without a
	// descriptor ledger or a loaded Mod runtime.
	inline static std::atomic<bool> huntingHudOnly{false};
	// Global runtime master switch toggled via F6 (toggle_mods). Keeps loaded
	// mod definitions and descriptor history intact while suspending all mod
	// execution, PreSkin redirects, and mod hotkeys.
	inline static std::atomic<bool> modsMasterEnabled{true};

	static bool IsHuntingHudOnly()
	{
		return huntingHudOnly.load(std::memory_order_relaxed);
	}

	static bool IsModsMasterEnabled()
	{
		return modsMasterEnabled.load(std::memory_order_relaxed);
	}

	static void SetModsMasterEnabled(bool enabled)
	{
		modsMasterEnabled.store(enabled, std::memory_order_relaxed);
	}

	static bool ToggleModsMasterEnabled()
	{
		bool expected = modsMasterEnabled.load(std::memory_order_relaxed);
		while (!modsMasterEnabled.compare_exchange_weak(
			expected, !expected, std::memory_order_acq_rel, std::memory_order_relaxed)) {
		}
		return !expected;
	}

	// Per-frame draw/dispatch counters feed diagnostics logs only. Sharded by
	// recording thread so the per-draw increment cannot ping-pong one cache
	// line across cores when the game records command lists from workers.
	struct alignas(64) FrameCounterShard
	{
		std::atomic<LONG> draws{ 0 };
		std::atomic<LONG> dispatches{ 0 };
	};
	static constexpr UINT FrameCounterShardCount = 64;
	inline static FrameCounterShard frameCounterShards[FrameCounterShardCount] = {};
	inline static std::atomic<UINT> frameCounterShardNext{ 0 };

	static void SetModule(HINSTANCE module)
	{
		DX12RuntimeState::module = module;
	}

	static HINSTANCE GetModule()
	{
		return module;
	}

	inline static SRWLOCK activeSwapChainLock = SRWLOCK_INIT;
	inline static IDXGISwapChain *activeSwapChain = nullptr;

	static void SetActiveSwapChain(IDXGISwapChain *swapChain)
	{
		AcquireSRWLockExclusive(&activeSwapChainLock);
		activeSwapChain = swapChain;
		ReleaseSRWLockExclusive(&activeSwapChainLock);
	}

	static void ClearActiveSwapChain(IDXGISwapChain *swapChain)
	{
		AcquireSRWLockExclusive(&activeSwapChainLock);
		if (activeSwapChain == swapChain)
			activeSwapChain = nullptr;
		ReleaseSRWLockExclusive(&activeSwapChainLock);
	}

	static bool AcquireActiveSwapChain(IDXGISwapChain **outChain)
	{
		if (!outChain)
			return false;
		*outChain = nullptr;
		AcquireSRWLockShared(&activeSwapChainLock);
		if (activeSwapChain) {
			activeSwapChain->AddRef();
			*outChain = activeSwapChain;
		}
		ReleaseSRWLockShared(&activeSwapChainLock);
		return *outChain != nullptr;
	}

	static bool AcquireCurrentBackBuffer(
		ID3D12Resource **outBuffer,
		DX12BackBufferSelect select = DX12BackBufferSelect::Active)
	{
		if (!outBuffer)
			return false;
		*outBuffer = nullptr;
		AcquireSRWLockShared(&activeSwapChainLock);
		IDXGISwapChain *chain = activeSwapChain;
		bool ok = false;
		if (chain) {
			UINT index = 0;
			IDXGISwapChain3 *chain3 = nullptr;
			if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain3))) && chain3) {
				index = chain3->GetCurrentBackBufferIndex();
				chain3->Release();
			}
			const bool wantFake =
				select == DX12BackBufferSelect::Fake ||
				(select == DX12BackBufferSelect::Active && DX12DeviceConfig::BbIsUpscalingBb());
			const UINT fakeIndex = wantFake ? DX12DeviceConfig::GetFakeBackBufferIndex(chain, index) : index;
			if (wantFake && DX12DeviceConfig::AcquireFakeBackBuffer(chain, fakeIndex, outBuffer)) {
				ok = true;
			} else {
				ok = SUCCEEDED(chain->GetBuffer(index, IID_PPV_ARGS(outBuffer))) && *outBuffer != nullptr;
			}
		}
		ReleaseSRWLockShared(&activeSwapChainLock);
		return ok;
	}

	static uint64_t BeginPresent(uint64_t ticks = migoto::GetSystemTicks());
	static LONG IncrementPresentCount(uint64_t ticks, UINT64 renderedSubmissionAtEntry = 0);

	static LONG GetPresentCount()
	{
		return presentCount.load(std::memory_order_acquire);
	}

	static void EnableRenderedRecordingClock()
	{
		renderedRecordingClock.store(true, std::memory_order_release);
	}

	static bool UsesRenderedRecordingClock()
	{
		return renderedRecordingClock.load(std::memory_order_acquire);
	}

	static void MarkRenderedSubmission()
	{
		renderedSubmission.fetch_add(1, std::memory_order_release);
	}

	static UINT64 RenderedSubmissionSerial()
	{
		return renderedSubmission.load(std::memory_order_acquire);
	}

	static uint64_t GetDepthSnapshotReuseHits()
	{
		return depthSnapshotReuseHits.load(std::memory_order_relaxed);
	}

	static void RecordDepthSnapshotReuseHit()
	{
		depthSnapshotReuseHits.fetch_add(1, std::memory_order_relaxed);
	}

	static void ResetDepthSnapshotReuseHits()
	{
		depthSnapshotReuseHits.store(0, std::memory_order_relaxed);
	}

	static LONG GetRenderedFrameCount()
	{
		return renderedFrameCount.load(std::memory_order_acquire);
	}

	// The rendered recording clock, its counters and the last submission already
	// presented are process-wide, and IncrementPresentCount compares against that last
	// submission. Turning the clock on for one run therefore has to hand back all four,
	// not just the flag, or the next run starts from a clock it never asked for.
	struct RenderedRecordingSnapshot
	{
		bool clock;
		UINT64 submission;
		LONG frameCount;
		uint64_t lastPresented;
	};

	static RenderedRecordingSnapshot SnapshotRenderedRecording();
	static void RestoreRenderedRecording(const RenderedRecordingSnapshot &snapshot);

	static DX12RuntimeMode GetRuntimeMode()
	{
		const LONG mode = runtimeMode.load(std::memory_order_relaxed);
		return mode == static_cast<LONG>(DX12RuntimeMode::Hunting) ?
			DX12RuntimeMode::Hunting : DX12RuntimeMode::Mod;
	}

	static void SetRuntimeMode(DX12RuntimeMode mode);

	static bool IsModMode()
	{
		return GetRuntimeMode() == DX12RuntimeMode::Mod;
	}

	static bool IsHuntingMode()
	{
		return GetRuntimeMode() == DX12RuntimeMode::Hunting;
	}

	static FrameCounterShard *FrameCounterShardForThread()
	{
		static thread_local FrameCounterShard *shard = nullptr;
		if (!shard) {
			const UINT index =
				frameCounterShardNext.fetch_add(1, std::memory_order_relaxed) %
				FrameCounterShardCount;
			shard = &frameCounterShards[index];
		}
		return shard;
	}

	// Frame work: anything the GAME recorded for a frame - a command list
	// submitted through our queue hook, or a draw/dispatch through our list
	// hook. The profiler's frame boundary reads this to answer "did a real game
	// frame happen since the last Present?", which is what separates a game
	// frame from a frame the renderer presented without the game advancing
	// (DLSS/FSR frame generation presents a generated frame through the same
	// swap chain between two real ones; counting those as frames halves every
	// per-frame number in the report).
	//
	// One process-wide counter rather than the per-thread shards below: the
	// frame boundary compares it across the whole process, and those shards are
	// consumed by the per-frame draw/dispatch report. Callers evaluate the
	// profiler gate themselves (see the DX12_PROF_* macros), so a session with
	// the HUD off never pays for the shared atomic here.
	static void CountFrameWork()
	{
		frameWorkItems.fetch_add(1, std::memory_order_relaxed);
	}

	static LONG FrameWorkItems()
	{
		return frameWorkItems.load(std::memory_order_relaxed);
	}

	static void IncrementFrameDraws()
	{
		FrameCounterShardForThread()->draws.fetch_add(1, std::memory_order_relaxed);
	}

	static void IncrementFrameDispatches()
	{
		FrameCounterShardForThread()->dispatches.fetch_add(1, std::memory_order_relaxed);
	}

	static void TakeFrameWork(LONG &draws, LONG &dispatches)
	{
		draws = 0;
		dispatches = 0;
		for (auto &shard : frameCounterShards) {
			draws += shard.draws.exchange(0, std::memory_order_relaxed);
			dispatches += shard.dispatches.exchange(0, std::memory_order_relaxed);
		}
	}

private:
	inline static std::atomic<bool> renderedRecordingClock{false};
	inline static std::atomic<UINT64> renderedSubmission{0};
	inline static std::atomic<uint64_t> depthSnapshotReuseHits{0};
	inline static std::atomic<LONG> renderedFrameCount{0};
};

class DX12InternalReplayState
{
public:
	static UINT &Depth()
	{
		static thread_local UINT depth = 0;
		return depth;
	}

	static void Enter()
	{
		++Depth();
	}

	static void Leave()
	{
		UINT &depth = Depth();
		if (depth)
			--depth;
	}

	static bool IsActive()
	{
		return Depth() != 0;
	}
};

class DX12InternalReplayScope
{
public:
	DX12InternalReplayScope() { DX12InternalReplayState::Enter(); }
	~DX12InternalReplayScope() { DX12InternalReplayState::Leave(); }
	DX12InternalReplayScope(const DX12InternalReplayScope&) = delete;
	DX12InternalReplayScope &operator=(const DX12InternalReplayScope&) = delete;
};

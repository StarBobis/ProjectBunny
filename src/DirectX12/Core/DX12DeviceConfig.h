#pragma once

// [Device] configuration, resolution source tracking, and upscaling backbuffer state.
// Cross-game DXGI / window control parity with DX11 [Device].

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <unordered_map>
#include <vector>

enum class DX12GetResolutionFrom : int
{
	Invalid = -1,
	SwapChain = 0,
	DepthStencil = 1,
};

enum class DX12BackBufferSelect : uint32_t
{
	Active = 0, // bb (fake when upscaling + explicit flip active, otherwise real)
	Real = 1,   // r_bb
	Fake = 2,   // f_bb
};

struct DX12DeviceSettings
{
	int width = -1;
	int height = -1;
	int refreshRate = -1;
	int fullScreen = -1;
	bool allowWindowCommands = false;
	DX12GetResolutionFrom getResolutionFrom = DX12GetResolutionFrom::Invalid;
	bool hideCursor = false;
	int upscaling = 0;
	int upscaleMode = 0;
	bool cursorUpscalingBypass = true;
	std::array<int, 10> filterRefreshRates = {};
	size_t filterRefreshRateCount = 0;
};

class DX12DeviceConfig
{
public:
	static void Apply(const DX12DeviceSettings &settings)
	{
		sWidth.store(settings.width, std::memory_order_release);
		sHeight.store(settings.height, std::memory_order_release);
		sRefreshRate.store(settings.refreshRate, std::memory_order_release);
		sFullScreen.store(settings.fullScreen, std::memory_order_release);
		sAllowWindowCommands.store(settings.allowWindowCommands, std::memory_order_release);
		const int prevResFrom = sGetResolutionFrom.exchange(
			static_cast<int>(settings.getResolutionFrom), std::memory_order_acq_rel);
		if (prevResFrom != static_cast<int>(settings.getResolutionFrom)) {
			sOverrideResWidth.store(0, std::memory_order_release);
			sOverrideResHeight.store(0, std::memory_order_release);
		}
		sHideCursor.store(settings.hideCursor, std::memory_order_release);
		sUpscaling.store(settings.upscaling, std::memory_order_release);
		sUpscaleMode.store(settings.upscaleMode, std::memory_order_release);
		sCursorUpscalingBypass.store(settings.cursorUpscalingBypass, std::memory_order_release);

		AcquireSRWLockExclusive(&sFilterLock);
		sFilterRefreshRates = settings.filterRefreshRates;
		sFilterRefreshRateCount = (std::min)(settings.filterRefreshRateCount, sFilterRefreshRates.size());
		sHasFilterRefreshRates.store(sFilterRefreshRateCount > 0, std::memory_order_release);
		ReleaseSRWLockExclusive(&sFilterLock);
	}

	static void Reset()
	{
		Apply(DX12DeviceSettings{});
		sSkipSwapChainWrap.store(false, std::memory_order_release);
		ClearRuntimeState();
	}

	static DX12DeviceSettings Snapshot()
	{
		DX12DeviceSettings out{};
		out.width = sWidth.load(std::memory_order_acquire);
		out.height = sHeight.load(std::memory_order_acquire);
		out.refreshRate = sRefreshRate.load(std::memory_order_acquire);
		out.fullScreen = sFullScreen.load(std::memory_order_acquire);
		out.allowWindowCommands = sAllowWindowCommands.load(std::memory_order_acquire);
		out.getResolutionFrom = static_cast<DX12GetResolutionFrom>(sGetResolutionFrom.load(std::memory_order_acquire));
		out.hideCursor = sHideCursor.load(std::memory_order_acquire);
		out.upscaling = sUpscaling.load(std::memory_order_acquire);
		out.upscaleMode = sUpscaleMode.load(std::memory_order_acquire);
		out.cursorUpscalingBypass = sCursorUpscalingBypass.load(std::memory_order_acquire);

		AcquireSRWLockShared(&sFilterLock);
		out.filterRefreshRates = sFilterRefreshRates;
		out.filterRefreshRateCount = sFilterRefreshRateCount;
		ReleaseSRWLockShared(&sFilterLock);
		return out;
	}

	static int Width() { return sWidth.load(std::memory_order_acquire); }
	static int Height() { return sHeight.load(std::memory_order_acquire); }
	static int RefreshRate() { return sRefreshRate.load(std::memory_order_acquire); }
	static int FullScreen() { return sFullScreen.load(std::memory_order_acquire); }
	static bool AllowWindowCommands() { return sAllowWindowCommands.load(std::memory_order_acquire); }
	static DX12GetResolutionFrom GetResolutionFrom()
	{
		return static_cast<DX12GetResolutionFrom>(sGetResolutionFrom.load(std::memory_order_acquire));
	}
	static bool HideCursor() { return sHideCursor.load(std::memory_order_acquire); }
	static int Upscaling() { return sUpscaling.load(std::memory_order_acquire); }
	static int UpscaleMode() { return sUpscaleMode.load(std::memory_order_acquire); }
	static bool CursorUpscalingBypass() { return sCursorUpscalingBypass.load(std::memory_order_acquire); }
	static bool HasFilterRefreshRates() { return sHasFilterRefreshRates.load(std::memory_order_acquire); }
	static bool SkipSwapChainWrap() { return sSkipSwapChainWrap.load(std::memory_order_acquire); }
	static void SetSkipSwapChainWrap(bool skip) { sSkipSwapChainWrap.store(skip, std::memory_order_release); }

	static bool NeedsOutputModeHook()
	{
		return HasFilterRefreshRates() || RefreshRate() >= 0 || Width() >= 0 || Height() >= 0;
	}

	static bool ShouldFilterRefreshRate(int hz)
	{
		if (!sHasFilterRefreshRates.load(std::memory_order_acquire))
			return false;
		AcquireSRWLockShared(&sFilterLock);
		bool allowed = (sFilterRefreshRateCount == 0);
		for (size_t i = 0; i < sFilterRefreshRateCount; ++i) {
			if (sFilterRefreshRates[i] == hz) {
				allowed = true;
				break;
			}
		}
		ReleaseSRWLockShared(&sFilterLock);
		return !allowed;
	}

	static int ToggleFullScreen()
	{
		int current = sFullScreen.load(std::memory_order_acquire);
		while (!sFullScreen.compare_exchange_weak(current, -current, std::memory_order_acq_rel)) {
		}
		return -current;
	}

	static void SetWindowHandle(HWND hwnd)
	{
		if (hwnd)
			sHwnd.store(hwnd, std::memory_order_release);
	}

	static HWND WindowHandle()
	{
		return sHwnd.load(std::memory_order_acquire);
	}

	static void SetGameInternalSize(UINT width, UINT height)
	{
		if (width > 0 && height > 0) {
			sGameInternalWidth.store(width, std::memory_order_release);
			sGameInternalHeight.store(height, std::memory_order_release);
		}
	}

	static UINT GameInternalWidth() { return sGameInternalWidth.load(std::memory_order_acquire); }
	static UINT GameInternalHeight() { return sGameInternalHeight.load(std::memory_order_acquire); }

	static void RecordSwapChainResolution(UINT width, UINT height, HWND hwnd = nullptr)
	{
		if (hwnd)
			SetWindowHandle(hwnd);
		if (width > 0 && height > 0)
			SetGameInternalSize(width, height);
		if (GetResolutionFrom() == DX12GetResolutionFrom::SwapChain && width > 0 && height > 0) {
			sOverrideResWidth.store(width, std::memory_order_release);
			sOverrideResHeight.store(height, std::memory_order_release);
		}
	}

	static bool CouldBePossibleResolution(UINT width, UINT height)
	{
		// DX11 parity (HackerDevice.cpp::heuristic_could_be_possible_resolution):
		// exclude tiny targets, square shadow/cube maps, and 4:1 ultra shadow maps.
		if (width < 640 || height < 480)
			return false;
		if (width == height)
			return false;
		if (static_cast<UINT64>(width) == static_cast<UINT64>(height) * 4ull)
			return false;
		return true;
	}

	static bool RecordDepthStencilResolution(UINT width, UINT height)
	{
		if (GetResolutionFrom() == DX12GetResolutionFrom::DepthStencil &&
			CouldBePossibleResolution(width, height)) {
			sOverrideResWidth.store(width, std::memory_order_release);
			sOverrideResHeight.store(height, std::memory_order_release);
			return true;
		}
		return false;
	}

	static bool TryGetOverrideResolution(UINT *width, UINT *height)
	{
		if (GetResolutionFrom() == DX12GetResolutionFrom::Invalid)
			return false;
		const UINT w = sOverrideResWidth.load(std::memory_order_acquire);
		const UINT h = sOverrideResHeight.load(std::memory_order_acquire);
		if (w == 0 || h == 0)
			return false;
		if (width)
			*width = w;
		if (height)
			*height = h;
		return true;
	}

	static void ClearRuntimeState()
	{
		sOverrideResWidth.store(0, std::memory_order_release);
		sOverrideResHeight.store(0, std::memory_order_release);
		sGameInternalWidth.store(0, std::memory_order_release);
		sGameInternalHeight.store(0, std::memory_order_release);
		sHwnd.store(nullptr, std::memory_order_release);
		sExplicitBbFlipUsed.store(false, std::memory_order_release);
		sBbIsUpscalingBb.store(false, std::memory_order_release);
		sUpscalingHooksArmed.store(true, std::memory_order_release);
	}

	static void SetExplicitBbFlipUsed(bool used)
	{
		sExplicitBbFlipUsed.store(used, std::memory_order_release);
	}

	static bool ExplicitBbFlipUsed()
	{
		return sExplicitBbFlipUsed.load(std::memory_order_acquire);
	}

	static void ResetBbIsUpscalingBbForFrame()
	{
		const bool active = (Upscaling() > 0) && ExplicitBbFlipUsed();
		sBbIsUpscalingBb.store(active, std::memory_order_release);
	}

	static void SwitchBbToReal()
	{
		sBbIsUpscalingBb.store(false, std::memory_order_release);
	}

	static bool BbIsUpscalingBb()
	{
		return sBbIsUpscalingBb.load(std::memory_order_acquire);
	}

	static void SetUpscalingHooksArmed(bool armed)
	{
		sUpscalingHooksArmed.store(armed, std::memory_order_release);
	}

	static bool UpscalingHooksArmed()
	{
		return sUpscalingHooksArmed.load(std::memory_order_acquire);
	}

	static void RegisterFakeBackBuffers(IDXGISwapChain *swapChain, const std::vector<ID3D12Resource*> &buffers)
	{
		if (!swapChain)
			return;
		std::vector<ID3D12Resource*> retained;
		retained.reserve(buffers.size());
		for (ID3D12Resource *res : buffers) {
			if (res)
				res->AddRef();
			retained.push_back(res);
		}
		std::vector<ID3D12Resource*> previous;
		AcquireSRWLockExclusive(&sFakeBbLock);
		auto &slot = sFakeBackBuffers[swapChain];
		previous.swap(slot);
		slot.swap(retained);
		sHasAnyFakeBackBuffers.store(!sFakeBackBuffers.empty(), std::memory_order_release);
		ReleaseSRWLockExclusive(&sFakeBbLock);
		for (ID3D12Resource *res : previous) {
			if (res)
				res->Release();
		}
	}

	static void UnregisterFakeBackBuffers(IDXGISwapChain *swapChain)
	{
		if (!swapChain)
			return;
		std::vector<ID3D12Resource*> previous;
		AcquireSRWLockExclusive(&sFakeBbLock);
		auto it = sFakeBackBuffers.find(swapChain);
		if (it != sFakeBackBuffers.end()) {
			previous.swap(it->second);
			sFakeBackBuffers.erase(it);
		}
		sFakeSwapChainActive.erase(swapChain);
		sFakeBackBufferIndices.erase(swapChain);
		sHasAnyFakeBackBuffers.store(!sFakeBackBuffers.empty(), std::memory_order_release);
		ReleaseSRWLockExclusive(&sFakeBbLock);
		for (ID3D12Resource *res : previous) {
			if (res)
				res->Release();
		}
	}

	static bool AcquireFakeBackBuffer(IDXGISwapChain *swapChain, UINT index, ID3D12Resource **outBuffer)
	{
		if (!outBuffer)
			return false;
		*outBuffer = nullptr;
		if (!swapChain || !sHasAnyFakeBackBuffers.load(std::memory_order_acquire))
			return false;
		AcquireSRWLockShared(&sFakeBbLock);
		auto it = sFakeBackBuffers.find(swapChain);
		if (it != sFakeBackBuffers.end() && !it->second.empty()) {
			ID3D12Resource *res = it->second[index < it->second.size() ? index : 0];
			if (res) {
				res->AddRef();
				*outBuffer = res;
			}
		}
		ReleaseSRWLockShared(&sFakeBbLock);
		return *outBuffer != nullptr;
	}

	static void SetFakeSwapChainActive(IDXGISwapChain *swapChain, bool active)
	{
		if (!swapChain)
			return;
		AcquireSRWLockExclusive(&sFakeBbLock);
		if (active)
			sFakeSwapChainActive[swapChain] = true;
		else
			sFakeSwapChainActive.erase(swapChain);
		ReleaseSRWLockExclusive(&sFakeBbLock);
	}

	static bool IsFakeSwapChainActive(IDXGISwapChain *swapChain)
	{
		if (!swapChain)
			return false;
		AcquireSRWLockShared(&sFakeBbLock);
		const auto it = sFakeSwapChainActive.find(swapChain);
		const bool active = (it != sFakeSwapChainActive.end() && it->second);
		ReleaseSRWLockShared(&sFakeBbLock);
		return active;
	}

	static bool HasFakeBackBuffersFor(IDXGISwapChain *swapChain)
	{
		if (!swapChain || !sHasAnyFakeBackBuffers.load(std::memory_order_acquire))
			return false;
		AcquireSRWLockShared(&sFakeBbLock);
		const auto it = sFakeBackBuffers.find(swapChain);
		const bool has = (it != sFakeBackBuffers.end() && !it->second.empty());
		ReleaseSRWLockShared(&sFakeBbLock);
		return has;
	}

	static void SetFakeBackBufferIndex(IDXGISwapChain *swapChain, UINT index)
	{
		if (!swapChain)
			return;
		AcquireSRWLockExclusive(&sFakeBbLock);
		sFakeBackBufferIndices[swapChain] = index;
		ReleaseSRWLockExclusive(&sFakeBbLock);
	}

	static UINT GetFakeBackBufferIndex(IDXGISwapChain *swapChain, UINT fallbackIndex)
	{
		if (!swapChain || !sHasAnyFakeBackBuffers.load(std::memory_order_acquire))
			return fallbackIndex;
		AcquireSRWLockShared(&sFakeBbLock);
		UINT resolved = fallbackIndex;
		if (const auto idxIt = sFakeBackBufferIndices.find(swapChain); idxIt != sFakeBackBufferIndices.end()) {
			resolved = idxIt->second;
		} else if (const auto bbIt = sFakeBackBuffers.find(swapChain);
			bbIt != sFakeBackBuffers.end() && !bbIt->second.empty()) {
			resolved = fallbackIndex % static_cast<UINT>(bbIt->second.size());
		}
		ReleaseSRWLockShared(&sFakeBbLock);
		return resolved;
	}

private:
	inline static std::atomic<int> sWidth{ -1 };
	inline static std::atomic<int> sHeight{ -1 };
	inline static std::atomic<int> sRefreshRate{ -1 };
	inline static std::atomic<int> sFullScreen{ -1 };
	inline static std::atomic<bool> sAllowWindowCommands{ false };
	inline static std::atomic<int> sGetResolutionFrom{ static_cast<int>(DX12GetResolutionFrom::Invalid) };
	inline static std::atomic<bool> sHideCursor{ false };
	inline static std::atomic<int> sUpscaling{ 0 };
	inline static std::atomic<int> sUpscaleMode{ 0 };
	inline static std::atomic<bool> sCursorUpscalingBypass{ true };
	inline static std::atomic<bool> sSkipSwapChainWrap{ false };
	inline static std::atomic<bool> sHasFilterRefreshRates{ false };
	inline static SRWLOCK sFilterLock = SRWLOCK_INIT;
	inline static std::array<int, 10> sFilterRefreshRates = {};
	inline static size_t sFilterRefreshRateCount = 0;

	inline static std::atomic<UINT> sOverrideResWidth{ 0 };
	inline static std::atomic<UINT> sOverrideResHeight{ 0 };
	inline static std::atomic<UINT> sGameInternalWidth{ 0 };
	inline static std::atomic<UINT> sGameInternalHeight{ 0 };
	inline static std::atomic<HWND> sHwnd{ nullptr };

	inline static std::atomic<bool> sExplicitBbFlipUsed{ false };
	inline static std::atomic<bool> sBbIsUpscalingBb{ false };
	inline static std::atomic<bool> sUpscalingHooksArmed{ true };

	inline static std::atomic<bool> sHasAnyFakeBackBuffers{ false };
	inline static SRWLOCK sFakeBbLock = SRWLOCK_INIT;
	inline static std::unordered_map<IDXGISwapChain*, std::vector<ID3D12Resource*>> sFakeBackBuffers;
	inline static std::unordered_map<IDXGISwapChain*, bool> sFakeSwapChainActive;
	inline static std::unordered_map<IDXGISwapChain*, UINT> sFakeBackBufferIndices;
};

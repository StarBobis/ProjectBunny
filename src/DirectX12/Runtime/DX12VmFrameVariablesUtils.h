// Migoto command-VM frame variable helpers.
// Split from DX12Runtime.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12FrameAnalysisManifest.h"

#include "../Core/Diag/DX12Diag.h"
#include "../Presentation/DX12DeviceWindowHooks.h"

#include "../../common/MigotoCommandVmUtils.hpp"
#include "../../common/EffectiveDpi.h"

// Frame-boundary breadcrumb DX12MarkStage is declared in Core/Diag/DX12Diag.h
// (TIMING: real store; RELEASE: inline no-op).

class DX12VmFrameVariablesUtils
{
public:
	class FrameSnapshot
	{
	public:
		HWND hwnd = nullptr;
		double windowWidth = 0.0;
		double windowHeight = 0.0;
		double resWidth = 0.0;
		double resHeight = 0.0;
		double rtWidth = 0.0;
		double rtHeight = 0.0;
		double cursorScreenX = 0.0;
		double cursorScreenY = 0.0;
		double cursorWindowX = 0.0;
		double cursorWindowY = 0.0;
		double cursorX = 0.0;
		double cursorY = 0.0;
		double cursorShowing = 0.0;
		double cursorHotspotX = 0.0;
		double cursorHotspotY = 0.0;
	};

	static void SetFallbackScreenSize(int width, int height)
	{
		if (width > 0 && (width < 640 || width > 15360))
			width = 1920;
		if (height > 0 && (height < 480 || height > 8640))
			height = 1080;
		fallbackScreenWidth.store(width, std::memory_order_relaxed);
		fallbackScreenHeight.store(height, std::memory_order_relaxed);
	}

	static int FallbackScreenWidth() { return fallbackScreenWidth.load(std::memory_order_relaxed); }
	static int FallbackScreenHeight() { return fallbackScreenHeight.load(std::memory_order_relaxed); }

	static unsigned ReadEffectiveDpi()
	{
		const auto dpi = sampledDpi.load(std::memory_order_relaxed);
		return dpi ? dpi : migoto::EffectiveDpiApi::System().Read(nullptr);
	}

	static bool ReadCursorShowing()
	{
		CURSORINFO cursorInfo = {};
		cursorInfo.cbSize = sizeof(cursorInfo);
		return DX12DeviceWindowHooks::GetCursorInfoBypass(&cursorInfo) &&
			((cursorInfo.flags & CURSOR_SHOWING) != 0);
	}

	struct AppliedCache
	{
		bool valid = false;
		std::uint64_t fastRevision = 0;
		int appliedMask = 0;
		FrameSnapshot snapshot{};
		IDXGISwapChain *lastSwapChain = nullptr;
		LONG lastPresent = -1;
		int lastPresentMask = 0;
	};

	inline static std::mutex sAppliedCacheMutex;
	inline static AppliedCache sAppliedCache;

	static void UpdateForSwapChain(IDXGISwapChain *swapChain, bool firstSample = false)
	{
		// DX11 evaluates frame variables lazily at match time. DX12 pre-collects
		// them at Present; when no command list references them, skip the whole
		// snapshot (swap-chain desc queries, cursor poll, ~20 global writes) so
		// the frame boundary only pays one relaxed load.
		const int referencedMask = MigotoCommandVmUtils::VariableStore::frameVariableReferenced.load(
			std::memory_order_acquire);
		if (!firstSample && !referencedMask)
			return;
		const int effectiveMask = firstSample ? MigotoCommandVmUtils::kFrameVarAll : referencedMask;
		const LONG curPresent = DX12RuntimeState::GetPresentCount();
		const std::uint64_t curRevision =
			MigotoCommandVmUtils::VariableStore::fastRevision.load(std::memory_order_acquire);
		if (!firstSample && swapChain && curPresent > 0) {
			std::lock_guard<std::mutex> lock(sAppliedCacheMutex);
			if (sAppliedCache.valid &&
				sAppliedCache.fastRevision == curRevision &&
				sAppliedCache.lastSwapChain == swapChain &&
				sAppliedCache.lastPresent == curPresent &&
				(sAppliedCache.lastPresentMask & effectiveMask) == effectiveMask)
				return;
		}
		DX12MarkStage("frame_var_collect");
		const bool needCursor = (effectiveMask & MigotoCommandVmUtils::kFrameVarCursor) != 0;
		FrameSnapshot frame;
		if (!CollectFrameSnapshot(swapChain, &frame, needCursor))
			return;
		if (firstSample || (effectiveMask & MigotoCommandVmUtils::kFrameVarOther) != 0) {
			static thread_local HWND lastDpiHwnd = nullptr;
			static thread_local LONG lastDpiPresent = -64;
			if (firstSample || frame.hwnd != lastDpiHwnd || (curPresent - lastDpiPresent) >= 16 || !sampledDpi.load(std::memory_order_relaxed)) {
				sampledDpi.store(migoto::EffectiveDpiApi::System().Read(frame.hwnd), std::memory_order_relaxed);
				lastDpiHwnd = frame.hwnd;
				lastDpiPresent = curPresent;
			}
		}
		DX12MarkStage("frame_var_apply");
		ApplyGlobalsCached(frame, effectiveMask, firstSample, swapChain, curPresent, curRevision);
	}

	static bool CollectFrameSnapshot(IDXGISwapChain *swapChain, FrameSnapshot *frame, bool includeCursor = true)
	{
		if (!frame)
			return false;
		*frame = FrameSnapshot();
		if (!swapChain)
			return false;

		DXGI_SWAP_CHAIN_DESC desc = {};
		if (FAILED(swapChain->GetDesc(&desc)))
			return false;

		frame->hwnd = desc.OutputWindow;
		frame->resWidth = PositiveDimension(desc.BufferDesc.Width);
		frame->resHeight = PositiveDimension(desc.BufferDesc.Height);

		CollectSwapChain1Size(swapChain, frame);
		CollectWindowSize(frame);
		{
			UINT overrideW = 0;
			UINT overrideH = 0;
			if (DX12DeviceConfig::TryGetOverrideResolution(&overrideW, &overrideH)) {
				frame->resWidth = PositiveDimension(overrideW);
				frame->resHeight = PositiveDimension(overrideH);
			}
		}

		frame->rtWidth = frame->resWidth > 0.0 ? frame->resWidth : frame->windowWidth;
		frame->rtHeight = frame->resHeight > 0.0 ? frame->resHeight : frame->windowHeight;
		frame->windowWidth = ResolveWindowWidth(*frame);
		frame->windowHeight = ResolveWindowHeight(*frame);

		if (frame->resWidth <= 0.0)
			frame->resWidth = frame->windowWidth;
		if (frame->resHeight <= 0.0)
			frame->resHeight = frame->windowHeight;
		if (frame->rtWidth <= 0.0)
			frame->rtWidth = frame->resWidth;
		if (frame->rtHeight <= 0.0)
			frame->rtHeight = frame->resHeight;

		if (includeCursor)
			CollectCursor(frame);
		return true;
	}

	static void ApplyGlobals(const FrameSnapshot &frame)
	{
		static const std::wstring kWindowWidth = L"window_width";
		static const std::wstring kWindowHeight = L"window_height";
		static const std::wstring kResWidth = L"res_width";
		static const std::wstring kResHeight = L"res_height";
		static const std::wstring kRtWidth = L"rt_width";
		static const std::wstring kRtHeight = L"rt_height";
		static const std::wstring kCursorScreenX = L"cursor_screen_x";
		static const std::wstring kCursorScreenY = L"cursor_screen_y";
		static const std::wstring kCursorWindowX = L"cursor_window_x";
		static const std::wstring kCursorWindowY = L"cursor_window_y";
		static const std::wstring kCursorX = L"cursor_x";
		static const std::wstring kCursorY = L"cursor_y";
		static const std::wstring kCursorShowing = L"cursor_showing";
		static const std::wstring kCursorVisible = L"cursor_visible";
		static const std::wstring kCursorHotspotX = L"cursor_hotspot_x";
		static const std::wstring kCursorHotspotY = L"cursor_hotspot_y";
		static const std::wstring kSli = L"sli";
		static const std::wstring kStereoActive = L"stereo_active";
		static const std::wstring kStereoAvailable = L"stereo_available";

		const std::pair<const std::wstring *, double> batch[19] = {
			{ &kWindowWidth, frame.windowWidth },
			{ &kWindowHeight, frame.windowHeight },
			{ &kResWidth, frame.resWidth },
			{ &kResHeight, frame.resHeight },
			{ &kRtWidth, frame.rtWidth },
			{ &kRtHeight, frame.rtHeight },
			{ &kCursorScreenX, frame.cursorScreenX },
			{ &kCursorScreenY, frame.cursorScreenY },
			{ &kCursorWindowX, frame.cursorWindowX },
			{ &kCursorWindowY, frame.cursorWindowY },
			{ &kCursorX, frame.cursorX },
			{ &kCursorY, frame.cursorY },
			{ &kCursorShowing, frame.cursorShowing },
			{ &kCursorVisible, frame.cursorShowing },
			{ &kCursorHotspotX, frame.cursorHotspotX },
			{ &kCursorHotspotY, frame.cursorHotspotY },
			{ &kSli, 0.0 },
			{ &kStereoActive, 0.0 },
			{ &kStereoAvailable, 0.0 },
		};
		MigotoCommandVmUtils::SetGlobalsBatchIfChanged(batch, 19);
	}

	static void ApplyGlobalsCached(const FrameSnapshot &frame, int effectiveMask, bool firstSample,
		IDXGISwapChain *swapChain = nullptr, LONG curPresent = -1, std::uint64_t snapshotRevision = 0)
	{
		static const std::wstring kWindowWidth = L"window_width";
		static const std::wstring kWindowHeight = L"window_height";
		static const std::wstring kResWidth = L"res_width";
		static const std::wstring kResHeight = L"res_height";
		static const std::wstring kRtWidth = L"rt_width";
		static const std::wstring kRtHeight = L"rt_height";
		static const std::wstring kCursorScreenX = L"cursor_screen_x";
		static const std::wstring kCursorScreenY = L"cursor_screen_y";
		static const std::wstring kCursorWindowX = L"cursor_window_x";
		static const std::wstring kCursorWindowY = L"cursor_window_y";
		static const std::wstring kCursorX = L"cursor_x";
		static const std::wstring kCursorY = L"cursor_y";
		static const std::wstring kCursorShowing = L"cursor_showing";
		static const std::wstring kCursorVisible = L"cursor_visible";
		static const std::wstring kCursorHotspotX = L"cursor_hotspot_x";
		static const std::wstring kCursorHotspotY = L"cursor_hotspot_y";
		static const std::wstring kSli = L"sli";
		static const std::wstring kStereoActive = L"stereo_active";
		static const std::wstring kStereoAvailable = L"stereo_available";

		std::pair<const std::wstring *, double> batch[19];
		size_t count = 0;
		auto emit = [&](const std::wstring *key, double value) {
			batch[count++] = { key, value };
		};

		const std::uint64_t curRevision = snapshotRevision ? snapshotRevision :
			MigotoCommandVmUtils::VariableStore::fastRevision.load(std::memory_order_acquire);
		{
			std::lock_guard<std::mutex> lock(sAppliedCacheMutex);
			AppliedCache &cache = sAppliedCache;
			const bool reset = !cache.valid || cache.fastRevision != curRevision || firstSample;
			if (reset) {
				cache.appliedMask = 0;
				cache.fastRevision = curRevision;
				cache.lastSwapChain = nullptr;
				cache.lastPresent = -1;
				cache.lastPresentMask = 0;
			}

			if (effectiveMask & MigotoCommandVmUtils::kFrameVarWindow) {
				const bool forceWindow = reset || !(cache.appliedMask & MigotoCommandVmUtils::kFrameVarWindow);
				if (forceWindow || frame.windowWidth != cache.snapshot.windowWidth)
					emit(&kWindowWidth, frame.windowWidth);
				if (forceWindow || frame.windowHeight != cache.snapshot.windowHeight)
					emit(&kWindowHeight, frame.windowHeight);
				if (forceWindow || frame.resWidth != cache.snapshot.resWidth)
					emit(&kResWidth, frame.resWidth);
				if (forceWindow || frame.resHeight != cache.snapshot.resHeight)
					emit(&kResHeight, frame.resHeight);
				if (forceWindow || frame.rtWidth != cache.snapshot.rtWidth)
					emit(&kRtWidth, frame.rtWidth);
				if (forceWindow || frame.rtHeight != cache.snapshot.rtHeight)
					emit(&kRtHeight, frame.rtHeight);
				cache.snapshot.windowWidth = frame.windowWidth;
				cache.snapshot.windowHeight = frame.windowHeight;
				cache.snapshot.resWidth = frame.resWidth;
				cache.snapshot.resHeight = frame.resHeight;
				cache.snapshot.rtWidth = frame.rtWidth;
				cache.snapshot.rtHeight = frame.rtHeight;
				cache.appliedMask |= MigotoCommandVmUtils::kFrameVarWindow;
			}

			if (effectiveMask & MigotoCommandVmUtils::kFrameVarCursor) {
				const bool forceCursor = reset || !(cache.appliedMask & MigotoCommandVmUtils::kFrameVarCursor);
				if (forceCursor || frame.cursorScreenX != cache.snapshot.cursorScreenX)
					emit(&kCursorScreenX, frame.cursorScreenX);
				if (forceCursor || frame.cursorScreenY != cache.snapshot.cursorScreenY)
					emit(&kCursorScreenY, frame.cursorScreenY);
				if (forceCursor || frame.cursorWindowX != cache.snapshot.cursorWindowX)
					emit(&kCursorWindowX, frame.cursorWindowX);
				if (forceCursor || frame.cursorWindowY != cache.snapshot.cursorWindowY)
					emit(&kCursorWindowY, frame.cursorWindowY);
				if (forceCursor || frame.cursorX != cache.snapshot.cursorX)
					emit(&kCursorX, frame.cursorX);
				if (forceCursor || frame.cursorY != cache.snapshot.cursorY)
					emit(&kCursorY, frame.cursorY);
				if (forceCursor || frame.cursorShowing != cache.snapshot.cursorShowing) {
					emit(&kCursorShowing, frame.cursorShowing);
					emit(&kCursorVisible, frame.cursorShowing);
				}
				if (forceCursor || frame.cursorHotspotX != cache.snapshot.cursorHotspotX)
					emit(&kCursorHotspotX, frame.cursorHotspotX);
				if (forceCursor || frame.cursorHotspotY != cache.snapshot.cursorHotspotY)
					emit(&kCursorHotspotY, frame.cursorHotspotY);
				cache.snapshot.cursorScreenX = frame.cursorScreenX;
				cache.snapshot.cursorScreenY = frame.cursorScreenY;
				cache.snapshot.cursorWindowX = frame.cursorWindowX;
				cache.snapshot.cursorWindowY = frame.cursorWindowY;
				cache.snapshot.cursorX = frame.cursorX;
				cache.snapshot.cursorY = frame.cursorY;
				cache.snapshot.cursorShowing = frame.cursorShowing;
				cache.snapshot.cursorHotspotX = frame.cursorHotspotX;
				cache.snapshot.cursorHotspotY = frame.cursorHotspotY;
				cache.appliedMask |= MigotoCommandVmUtils::kFrameVarCursor;
			}

			if ((effectiveMask & MigotoCommandVmUtils::kFrameVarOther) &&
				(reset || !(cache.appliedMask & MigotoCommandVmUtils::kFrameVarOther))) {
				emit(&kSli, 0.0);
				emit(&kStereoActive, 0.0);
				emit(&kStereoAvailable, 0.0);
				cache.appliedMask |= MigotoCommandVmUtils::kFrameVarOther;
			}

			cache.valid = true;
			if (swapChain && curPresent > 0) {
				if (cache.lastSwapChain == swapChain && cache.lastPresent == curPresent) {
					cache.lastPresentMask |= effectiveMask;
				} else {
					cache.lastSwapChain = swapChain;
					cache.lastPresent = curPresent;
					cache.lastPresentMask = effectiveMask;
				}
			}
		}
		if (count > 0)
			MigotoCommandVmUtils::SetGlobalsBatchIfChanged(batch, count);
	}

	static void CollectSwapChain1Size(IDXGISwapChain *swapChain, FrameSnapshot *frame)
	{
		if (!swapChain || !frame)
			return;

		IDXGISwapChain1 *swapChain1 = nullptr;
		if (FAILED(swapChain->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&swapChain1))) || !swapChain1)
			return;

		DXGI_SWAP_CHAIN_DESC1 desc1 = {};
		if (SUCCEEDED(swapChain1->GetDesc1(&desc1))) {
			if (desc1.Width > 0)
				frame->resWidth = PositiveDimension(desc1.Width);
			if (desc1.Height > 0)
				frame->resHeight = PositiveDimension(desc1.Height);
		}
		swapChain1->Release();
	}

	static void CollectWindowSize(FrameSnapshot *frame)
	{
		if (!frame || !frame->hwnd || !IsWindow(frame->hwnd))
			return;

		RECT client = {};
		if (!DX12DeviceWindowHooks::GetClientRectBypass(frame->hwnd, &client))
			return;

		frame->windowWidth = PositiveSignedDimension(client.right - client.left);
		frame->windowHeight = PositiveSignedDimension(client.bottom - client.top);
	}

	static void CollectCursor(FrameSnapshot *frame)
	{
		if (!frame)
			return;

		CURSORINFO cursorInfo = {};
		cursorInfo.cbSize = sizeof(cursorInfo);
		POINT screenPoint = {};
		if (DX12DeviceWindowHooks::GetCursorInfoBypass(&cursorInfo)) {
			screenPoint = cursorInfo.ptScreenPos;
			frame->cursorShowing = (cursorInfo.flags & CURSOR_SHOWING) ? 1.0 : 0.0;
			CollectCursorHotspot(cursorInfo.hCursor, frame);
		} else if (!GetCursorPos(&screenPoint)) {
			return;
		}

		frame->cursorScreenX = static_cast<double>(screenPoint.x);
		frame->cursorScreenY = static_cast<double>(screenPoint.y);

		POINT windowPoint = screenPoint;
		if (frame->hwnd && IsWindow(frame->hwnd) &&
			DX12DeviceWindowHooks::ScreenToClientBypass(frame->hwnd, &windowPoint)) {
			frame->cursorWindowX = static_cast<double>(windowPoint.x);
			frame->cursorWindowY = static_cast<double>(windowPoint.y);
		} else {
			frame->cursorWindowX = frame->cursorScreenX;
			frame->cursorWindowY = frame->cursorScreenY;
		}

		frame->cursorX = ResolveScaledCursor(
			frame->cursorWindowX, frame->cursorScreenX, frame->windowWidth);
		frame->cursorY = ResolveScaledCursor(
			frame->cursorWindowY, frame->cursorScreenY, frame->windowHeight);
	}

	static void CollectCursorHotspot(HCURSOR cursor, FrameSnapshot *frame)
	{
		if (!cursor || !frame)
			return;

		// The cursor handle and hotspot are stable for long periods. GetIconInfo
		// allocates two GDI bitmaps, so doing it on every Present is needlessly
		// expensive on the render thread.
		thread_local HCURSOR cachedCursor = nullptr;
		thread_local LONG cachedHotspotX = 0;
		thread_local LONG cachedHotspotY = 0;
		if (cursor == cachedCursor) {
			frame->cursorHotspotX = static_cast<double>(cachedHotspotX);
			frame->cursorHotspotY = static_cast<double>(cachedHotspotY);
			return;
		}

		ICONINFO iconInfo = {};
		if (!GetIconInfo(cursor, &iconInfo)) {
			cachedCursor = cursor;
			cachedHotspotX = 0;
			cachedHotspotY = 0;
			return;
		}
		cachedCursor = cursor;
		cachedHotspotX = static_cast<LONG>(iconInfo.xHotspot);
		cachedHotspotY = static_cast<LONG>(iconInfo.yHotspot);

		frame->cursorHotspotX = static_cast<double>(cachedHotspotX);
		frame->cursorHotspotY = static_cast<double>(cachedHotspotY);
		if (iconInfo.hbmMask)
			DeleteObject(iconInfo.hbmMask);
		if (iconInfo.hbmColor)
			DeleteObject(iconInfo.hbmColor);
	}

	static double ResolveWindowWidth(const FrameSnapshot &frame)
	{
		if (frame.windowWidth >= 640.0)
			return frame.windowWidth;
		if (frame.resWidth >= 640.0)
			return frame.resWidth;
		if (frame.rtWidth >= 640.0)
			return frame.rtWidth;
		const int configured = fallbackScreenWidth.load(std::memory_order_relaxed);
		if (configured >= 640)
			return static_cast<double>(configured);
		const double sys = PositiveSignedDimension(GetSystemMetrics(SM_CXSCREEN));
		return sys > 0.0 ? sys : 1920.0;
	}

	static double ResolveWindowHeight(const FrameSnapshot &frame)
	{
		if (frame.windowHeight >= 480.0)
			return frame.windowHeight;
		if (frame.resHeight >= 480.0)
			return frame.resHeight;
		if (frame.rtHeight >= 480.0)
			return frame.rtHeight;
		const int configured = fallbackScreenHeight.load(std::memory_order_relaxed);
		if (configured >= 480)
			return static_cast<double>(configured);
		const double sys = PositiveSignedDimension(GetSystemMetrics(SM_CYSCREEN));
		return sys > 0.0 ? sys : 1080.0;
	}

	static double ResolveScaledCursor(double windowCoord, double screenCoord, double dimension)
	{
		if (dimension <= 0.000001)
			return 0.0;

		double value = windowCoord / dimension;
		if (Abs(value) > 0.000001)
			return value;

		value = screenCoord / dimension;
		if (Abs(value) > 0.000001)
			return value;
		return 0.0;
	}

	static double PositiveDimension(UINT value)
	{
		return value > 0 ? static_cast<double>(value) : 0.0;
	}

	static double PositiveSignedDimension(LONG value)
	{
		return value > 0 ? static_cast<double>(value) : 0.0;
	}

	static double Abs(double value)
	{
		return value < 0.0 ? -value : value;
	}
private:
	inline static std::atomic<unsigned> sampledDpi{0};
	inline static std::atomic<int> fallbackScreenWidth{0};
	inline static std::atomic<int> fallbackScreenHeight{0};
};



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

	static void UpdateForSwapChain(IDXGISwapChain *swapChain, bool firstSample = false)
	{
		// DX11 evaluates frame variables lazily at match time. DX12 pre-collects
		// them at Present; when no command list references them, skip the whole
		// snapshot (swap-chain desc queries, cursor poll, ~20 global writes) so
		// the frame boundary only pays one relaxed load.
		if (!firstSample && !MigotoCommandVmUtils::VariableStore::frameVariableReferenced.load(
				std::memory_order_relaxed))
			return;
		DX12MarkStage("frame_var_collect");
		FrameSnapshot frame;
		if (!CollectFrameSnapshot(swapChain, &frame))
			return;
		sampledDpi.store(migoto::EffectiveDpiApi::System().Read(frame.hwnd), std::memory_order_relaxed);
		DX12MarkStage("frame_var_apply");
		ApplyGlobals(frame);
	}

	static bool CollectFrameSnapshot(IDXGISwapChain *swapChain, FrameSnapshot *frame)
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

		CollectCursor(frame);
		return true;
	}

	static void ApplyGlobals(const FrameSnapshot &frame)
	{
		// Keys are already normalized (lower-case literals); write only the
		// values that actually changed so a typical frame touches just the
		// cursor entries instead of re-inserting every key into the map.
		MigotoCommandVmUtils::SetGlobalIfChanged(L"window_width", frame.windowWidth);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"window_height", frame.windowHeight);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"res_width", frame.resWidth);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"res_height", frame.resHeight);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"rt_width", frame.rtWidth);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"rt_height", frame.rtHeight);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_screen_x", frame.cursorScreenX);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_screen_y", frame.cursorScreenY);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_window_x", frame.cursorWindowX);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_window_y", frame.cursorWindowY);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_x", frame.cursorX);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_y", frame.cursorY);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_showing", frame.cursorShowing);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_visible", frame.cursorShowing);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_hotspot_x", frame.cursorHotspotX);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"cursor_hotspot_y", frame.cursorHotspotY);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"sli", 0.0);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"stereo_active", 0.0);
		MigotoCommandVmUtils::SetGlobalIfChanged(L"stereo_available", 0.0);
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



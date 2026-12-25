#pragma once

// Shared [Device] swapchain creation overrides and upscaling plan helpers.
// Used by both FactoryWrapper::CreateSwapChain* and DXGIHooks native factory hooks.

#include "DX12DeviceWindowHooks.h"
#include "DX12WrapperNamespace.h"
#include "../Core/DX12DeviceConfig.h"

#include <dxgi1_6.h>

class DX12SwapChainCreateOverrides
{
public:
	struct UpscalingPlan
	{
		bool requested = false;
		bool wantFullscreen = false;
		UINT gameWidth = 0;
		UINT gameHeight = 0;
		UINT upscaleWidth = 0;
		UINT upscaleHeight = 0;
	};

	static void ApplyDeviceForceDisplayMode(DXGI_MODE_DESC *desc)
	{
		if (!desc)
			return;
		const int refresh = DX12DeviceConfig::RefreshRate();
		if (refresh >= 0) {
			desc->RefreshRate.Numerator = static_cast<UINT>(refresh);
			desc->RefreshRate.Denominator = 1;
		}
		const int w = DX12DeviceConfig::Width();
		if (w > 0)
			desc->Width = static_cast<UINT>(w);
		const int h = DX12DeviceConfig::Height();
		if (h > 0)
			desc->Height = static_cast<UINT>(h);
	}

	static DXGI_SWAP_CHAIN_DESC *PrepareCreateSwapChainDesc(
		DXGI_SWAP_CHAIN_DESC *pDesc, DXGI_SWAP_CHAIN_DESC &localDesc, UpscalingPlan &plan)
	{
		plan = {};
		if (!pDesc)
			return nullptr;
		localDesc = *pDesc;
		const bool origWindowed = localDesc.Windowed != FALSE;
		plan.gameWidth = localDesc.BufferDesc.Width;
		plan.gameHeight = localDesc.BufferDesc.Height;
		if ((!plan.gameWidth || !plan.gameHeight) && localDesc.OutputWindow && IsWindow(localDesc.OutputWindow)) {
			RECT client{};
			if (DX12DeviceWindowHooks::GetClientRectBypass(localDesc.OutputWindow, &client)) {
				if (!plan.gameWidth && client.right > client.left)
					plan.gameWidth = static_cast<UINT>(client.right - client.left);
				if (!plan.gameHeight && client.bottom > client.top)
					plan.gameHeight = static_cast<UINT>(client.bottom - client.top);
			}
		}
		DX12DeviceConfig::RecordSwapChainResolution(plan.gameWidth, plan.gameHeight, localDesc.OutputWindow);
		const int upscaling = DX12DeviceConfig::Upscaling();
		const int fullScreen = DX12DeviceConfig::FullScreen();
		if (fullScreen == 2 || upscaling > 0)
			DX12DeviceWindowHooks::InstallSetWindowPosHookIfNeeded();
		if (DX12DeviceConfig::HideCursor() || upscaling > 0)
			DX12DeviceWindowHooks::InstallMouseHooksIfNeeded(DX12DeviceConfig::HideCursor());
		if (upscaling > 0 && DX12DeviceConfig::Width() > 0 && DX12DeviceConfig::Height() > 0) {
			plan.requested = true;
			plan.wantFullscreen = (upscaling == 2) || !origWindowed;
			plan.upscaleWidth = static_cast<UINT>(DX12DeviceConfig::Width());
			plan.upscaleHeight = static_cast<UINT>(DX12DeviceConfig::Height());
			localDesc.Windowed = TRUE;
		} else if (fullScreen > 0) {
			localDesc.Windowed = FALSE;
		}
		ApplyDeviceForceDisplayMode(&localDesc.BufferDesc);
		return &localDesc;
	}

	static const DXGI_SWAP_CHAIN_DESC1 *PrepareCreateSwapChainForHwndDesc(
		HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
		const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
		DXGI_SWAP_CHAIN_DESC1 &localDesc1, DXGI_SWAP_CHAIN_FULLSCREEN_DESC &localFsDesc,
		const DXGI_SWAP_CHAIN_FULLSCREEN_DESC **outActiveFsDesc, UpscalingPlan &plan)
	{
		plan = {};
		if (outActiveFsDesc)
			*outActiveFsDesc = pFullscreenDesc;
		if (!pDesc)
			return nullptr;
		localDesc1 = *pDesc;
		const bool origWindowed = pFullscreenDesc ? (pFullscreenDesc->Windowed != FALSE) : TRUE;
		plan.gameWidth = localDesc1.Width;
		plan.gameHeight = localDesc1.Height;
		if ((!plan.gameWidth || !plan.gameHeight) && hWnd && IsWindow(hWnd)) {
			RECT client{};
			if (DX12DeviceWindowHooks::GetClientRectBypass(hWnd, &client)) {
				if (!plan.gameWidth && client.right > client.left)
					plan.gameWidth = static_cast<UINT>(client.right - client.left);
				if (!plan.gameHeight && client.bottom > client.top)
					plan.gameHeight = static_cast<UINT>(client.bottom - client.top);
			}
		}
		DX12DeviceConfig::RecordSwapChainResolution(plan.gameWidth, plan.gameHeight, hWnd);
		const int cfgW = DX12DeviceConfig::Width();
		const int cfgH = DX12DeviceConfig::Height();
		const int upscaling = DX12DeviceConfig::Upscaling();
		const int fullScreen = DX12DeviceConfig::FullScreen();
		const int refresh = DX12DeviceConfig::RefreshRate();
		if (fullScreen == 2 || upscaling > 0)
			DX12DeviceWindowHooks::InstallSetWindowPosHookIfNeeded();
		if (DX12DeviceConfig::HideCursor() || upscaling > 0)
			DX12DeviceWindowHooks::InstallMouseHooksIfNeeded(DX12DeviceConfig::HideCursor());
		if (cfgW > 0)
			localDesc1.Width = static_cast<UINT>(cfgW);
		if (cfgH > 0)
			localDesc1.Height = static_cast<UINT>(cfgH);
		if (upscaling > 0 && cfgW > 0 && cfgH > 0) {
			plan.requested = true;
			plan.wantFullscreen = (upscaling == 2) || !origWindowed;
			plan.upscaleWidth = static_cast<UINT>(cfgW);
			plan.upscaleHeight = static_cast<UINT>(cfgH);
		}
		if (outActiveFsDesc && (pFullscreenDesc || (fullScreen > 0 && !plan.requested) || refresh >= 0)) {
			if (pFullscreenDesc) {
				localFsDesc = *pFullscreenDesc;
			} else {
				localFsDesc = {};
				localFsDesc.Windowed = TRUE;
			}
			if (plan.requested)
				localFsDesc.Windowed = TRUE;
			else if (fullScreen > 0)
				localFsDesc.Windowed = FALSE;
			if (refresh >= 0) {
				localFsDesc.RefreshRate.Numerator = static_cast<UINT>(refresh);
				localFsDesc.RefreshRate.Denominator = 1;
			}
			*outActiveFsDesc = &localFsDesc;
		}
		return &localDesc1;
	}

	static const DXGI_SWAP_CHAIN_DESC1 *PrepareSimpleSwapChainDesc1(
		const DXGI_SWAP_CHAIN_DESC1 *pDesc, DXGI_SWAP_CHAIN_DESC1 &localDesc1)
	{
		if (!pDesc)
			return nullptr;
		localDesc1 = *pDesc;
		DX12DeviceConfig::RecordSwapChainResolution(localDesc1.Width, localDesc1.Height);
		if (DX12DeviceConfig::Width() > 0)
			localDesc1.Width = static_cast<UINT>(DX12DeviceConfig::Width());
		if (DX12DeviceConfig::Height() > 0)
			localDesc1.Height = static_cast<UINT>(DX12DeviceConfig::Height());
		return &localDesc1;
	}

	static void ApplyPostCreateUpscaling(IDXGISwapChain *wrappedSwapChain, const UpscalingPlan &plan)
	{
		if (plan.requested && wrappedSwapChain) {
			DX12Wrapper::ConfigureSwapChainUpscaling(
				wrappedSwapChain, plan.requested,
				plan.gameWidth, plan.gameHeight,
				plan.upscaleWidth, plan.upscaleHeight, plan.wantFullscreen);
		}
	}
};

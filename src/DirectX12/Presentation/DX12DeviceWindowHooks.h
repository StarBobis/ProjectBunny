#pragma once

// On-demand User32 hooks for [Device] full_screen=2, hide_cursor, and upscaling cursor scaling.
// Hooks are installed lazily via DX12HookRegistry only when requested by d3dx.ini.

#include <windows.h>

class DX12DeviceWindowHooks
{
public:
	static void ApplyForCurrentConfig();
	static void InstallSetWindowPosHookIfNeeded();
	static void InstallMouseHooksIfNeeded(bool hide);
	static void Shutdown();

	static BOOL GetCursorInfoBypass(PCURSORINFO pci);
	static BOOL ScreenToClientBypass(HWND hWnd, LPPOINT lpPoint);
	static BOOL GetClientRectBypass(HWND hWnd, LPRECT lpRect);

	static bool IsSetWindowPosHooked();
	static bool AreMouseHooksInstalled();
	static HCURSOR TrackedCursor();
};

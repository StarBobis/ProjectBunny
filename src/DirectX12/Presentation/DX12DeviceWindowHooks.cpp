#include "DX12DeviceWindowHooks.h"
#include "../Core/DX12DeviceConfig.h"
#include "../Core/Diag/DX12HooksLog.h"
#include <MinHook.h>

#include <atomic>
#include <mutex>
#include <vector>

namespace {

using FnSetWindowPos = BOOL(WINAPI *)(HWND, HWND, int, int, int, int, UINT);
using FnSetCursor = HCURSOR(WINAPI *)(HCURSOR);
using FnGetCursor = HCURSOR(WINAPI *)(void);
using FnGetCursorInfo = BOOL(WINAPI *)(PCURSORINFO);
using FnSetCursorPos = BOOL(WINAPI *)(int, int);
using FnGetCursorPos = BOOL(WINAPI *)(LPPOINT);
using FnScreenToClient = BOOL(WINAPI *)(HWND, LPPOINT);
using FnGetClientRect = BOOL(WINAPI *)(HWND, LPRECT);
using FnDefWindowProcA = LRESULT(WINAPI *)(HWND, UINT, WPARAM, LPARAM);
using FnDefWindowProcW = LRESULT(WINAPI *)(HWND, UINT, WPARAM, LPARAM);

std::mutex gWindowHookMutex;
std::atomic<bool> gSetWindowPosInstalled{ false };
std::atomic<bool> gMouseHooksInstalled{ false };

std::atomic<HCURSOR> gCurrentCursor{ nullptr };
std::atomic<HCURSOR> gInvisibleCursor{ nullptr };
std::vector<LPVOID> gInstalledMouseTargets;
LPVOID gInstalledSetWindowPosTarget = nullptr;

FnSetWindowPos gOrigSetWindowPos = nullptr;
FnSetCursor gOrigSetCursor = nullptr;
FnGetCursor gOrigGetCursor = nullptr;
FnGetCursorInfo gOrigGetCursorInfo = nullptr;
FnSetCursorPos gOrigSetCursorPos = nullptr;
FnGetCursorPos gOrigGetCursorPos = nullptr;
FnScreenToClient gOrigScreenToClient = nullptr;
FnGetClientRect gOrigGetClientRect = nullptr;
FnDefWindowProcA gOrigDefWindowProcA = nullptr;
FnDefWindowProcW gOrigDefWindowProcW = nullptr;

HCURSOR CreateInvisibleCursor()
{
	const int width = GetSystemMetrics(SM_CXCURSOR);
	const int height = GetSystemMetrics(SM_CYCURSOR);
	if (width <= 0 || height <= 0)
		return nullptr;
	const size_t pitch = ((static_cast<size_t>(width) + 31) / 32) * 4;
	const size_t size = pitch * static_cast<size_t>(height);
	std::vector<BYTE> andMask(size, 0xFF);
	std::vector<BYTE> xorMask(size, 0x00);
	return CreateCursor(GetModuleHandleW(nullptr), 0, 0, width, height, andMask.data(), xorMask.data());
}

LONG ScaleCoord(LONG value, LONG numerator, LONG denominator)
{
	if (!denominator)
		return value;
	return static_cast<LONG>(static_cast<long long>(value) * numerator / denominator);
}

bool GetUpscalingClientRect(RECT *rect)
{
	if (!rect || DX12DeviceConfig::Upscaling() <= 0)
		return false;
	const HWND hwnd = DX12DeviceConfig::WindowHandle();
	if (!hwnd)
		return false;
	FnGetClientRect orig = gOrigGetClientRect ? gOrigGetClientRect : &::GetClientRect;
	return orig(hwnd, rect) && rect->right > 0 && rect->bottom > 0;
}

BOOL WINAPI HookedSetWindowPos(
	HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags)
{
	if (DX12DeviceConfig::Upscaling() > 0) {
		const int targetW = DX12DeviceConfig::Width();
		const int targetH = DX12DeviceConfig::Height();
		if (cx != 0 && cy != 0 && targetW > 0 && targetH > 0) {
			cx = targetW;
			cy = targetH;
			X = 0;
			Y = 0;
		}
	} else if (DX12DeviceConfig::FullScreen() == 2) {
		return TRUE;
	}
	return gOrigSetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

HCURSOR WINAPI HookedSetCursor(HCURSOR hCursor)
{
	gCurrentCursor.store(hCursor, std::memory_order_relaxed);
	if (DX12DeviceConfig::HideCursor()) {
		if (HCURSOR invisible = gInvisibleCursor.load(std::memory_order_acquire))
			hCursor = invisible;
	}
	return gOrigSetCursor(hCursor);
}

HCURSOR WINAPI HookedGetCursor(void)
{
	if (DX12DeviceConfig::HideCursor())
		return gCurrentCursor.load(std::memory_order_relaxed);
	return gOrigGetCursor();
}

BOOL HideCursorGetCursorInfo(PCURSORINFO pci)
{
	FnGetCursorInfo orig = gOrigGetCursorInfo ? gOrigGetCursorInfo : &::GetCursorInfo;
	const BOOL ok = orig(pci);
	if (ok && pci && DX12DeviceConfig::HideCursor() && (pci->flags & CURSOR_SHOWING))
		pci->hCursor = gCurrentCursor.load(std::memory_order_relaxed);
	return ok;
}

BOOL WINAPI HookedGetCursorInfo(PCURSORINFO pci)
{
	const BOOL ok = HideCursorGetCursorInfo(pci);
	RECT client{};
	const UINT internalW = DX12DeviceConfig::GameInternalWidth();
	const UINT internalH = DX12DeviceConfig::GameInternalHeight();
	if (ok && pci && internalW && internalH && GetUpscalingClientRect(&client)) {
		pci->ptScreenPos.x = ScaleCoord(pci->ptScreenPos.x, static_cast<LONG>(internalW), client.right);
		pci->ptScreenPos.y = ScaleCoord(pci->ptScreenPos.y, static_cast<LONG>(internalH), client.bottom);
	}
	return ok;
}

BOOL WINAPI HookedScreenToClient(HWND hWnd, LPPOINT lpPoint)
{
	RECT client{};
	const UINT internalW = DX12DeviceConfig::GameInternalWidth();
	const UINT internalH = DX12DeviceConfig::GameInternalHeight();
	const bool translate = lpPoint && internalW && internalH && GetUpscalingClientRect(&client);
	if (translate) {
		lpPoint->x = ScaleCoord(lpPoint->x, client.right, static_cast<LONG>(internalW));
		lpPoint->y = ScaleCoord(lpPoint->y, client.bottom, static_cast<LONG>(internalH));
	}
	const BOOL ok = gOrigScreenToClient(hWnd, lpPoint);
	if (translate) {
		lpPoint->x = ScaleCoord(lpPoint->x, static_cast<LONG>(internalW), client.right);
		lpPoint->y = ScaleCoord(lpPoint->y, static_cast<LONG>(internalH), client.bottom);
	}
	return ok;
}

BOOL WINAPI HookedGetClientRect(HWND hWnd, LPRECT lpRect)
{
	const BOOL ok = gOrigGetClientRect(hWnd, lpRect);
	const UINT internalW = DX12DeviceConfig::GameInternalWidth();
	const UINT internalH = DX12DeviceConfig::GameInternalHeight();
	if (ok && lpRect && DX12DeviceConfig::UpscalingHooksArmed() &&
		DX12DeviceConfig::Upscaling() > 0 && internalW && internalH) {
		const HWND targetHwnd = DX12DeviceConfig::WindowHandle();
		if (!targetHwnd || hWnd == targetHwnd) {
			lpRect->right = static_cast<LONG>(internalW);
			lpRect->bottom = static_cast<LONG>(internalH);
		}
	}
	return ok;
}

BOOL WINAPI HookedGetCursorPos(LPPOINT lpPoint)
{
	const BOOL ok = gOrigGetCursorPos(lpPoint);
	RECT client{};
	const UINT internalW = DX12DeviceConfig::GameInternalWidth();
	const UINT internalH = DX12DeviceConfig::GameInternalHeight();
	if (ok && lpPoint && internalW && internalH && GetUpscalingClientRect(&client)) {
		lpPoint->x = ScaleCoord(lpPoint->x, static_cast<LONG>(internalW), client.right);
		lpPoint->y = ScaleCoord(lpPoint->y, static_cast<LONG>(internalH), client.bottom);
	}
	return ok;
}

BOOL WINAPI HookedSetCursorPos(int X, int Y)
{
	RECT client{};
	const UINT internalW = DX12DeviceConfig::GameInternalWidth();
	const UINT internalH = DX12DeviceConfig::GameInternalHeight();
	if (internalW && internalH && GetUpscalingClientRect(&client)) {
		X = ScaleCoord(X, client.right, static_cast<LONG>(internalW));
		Y = ScaleCoord(Y, client.bottom, static_cast<LONG>(internalH));
	}
	return gOrigSetCursorPos(X, Y);
}

template <bool IsUnicode, typename Fn>
LRESULT HandleDefWindowProc(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam, Fn orig)
{
	if (Msg == WM_SETCURSOR) {
		// DX11 parity (cursor.cpp:237-266): always give parent windows first
		// opportunity to handle WM_SETCURSOR, then route HTCLIENT through
		// ::SetCursor so HookedSetCursor tracks (and hides when HideCursor is on).
		if (HWND parent = GetAncestor(hWnd, GA_PARENT)) {
			const LRESULT ret = IsUnicode
				? SendMessageW(parent, Msg, wParam, lParam)
				: SendMessageA(parent, Msg, wParam, lParam);
			if (ret)
				return ret;
		}
		if (LOWORD(lParam) == HTCLIENT) {
			const ULONG_PTR classCursor = IsUnicode
				? GetClassLongPtrW(hWnd, GCLP_HCURSOR)
				: GetClassLongPtrA(hWnd, GCLP_HCURSOR);
			if (HCURSOR cursor = reinterpret_cast<HCURSOR>(classCursor))
				::SetCursor(cursor);
			return FALSE;
		}
	}
	return orig(hWnd, Msg, wParam, lParam);
}

LRESULT WINAPI HookedDefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
	return HandleDefWindowProc<false>(hWnd, Msg, wParam, lParam, gOrigDefWindowProcA);
}

LRESULT WINAPI HookedDefWindowProcW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
	return HandleDefWindowProc<true>(hWnd, Msg, wParam, lParam, gOrigDefWindowProcW);
}

bool EnsureMinHookInitialized()
{
	static bool initialized = false;
	if (initialized)
		return true;
	const MH_STATUS status = MH_Initialize();
	if (status == MH_OK || status == MH_ERROR_ALREADY_INITIALIZED) {
		initialized = true;
		return true;
	}
	return false;
}

bool HookUser32Export(
	HMODULE user32, const char *exportName, void **origOut, void *detour, LPVOID *targetOut = nullptr)
{
	if (!EnsureMinHookInitialized()) {
		DX12HooksLog::Write("ERROR", "MinHook init failed while preparing user32!%s", exportName ? exportName : "(null)");
		return false;
	}
	FARPROC target = GetProcAddress(user32, exportName);
	if (!target) {
		DX12HooksLog::Write("ERROR", "Failed to resolve user32!%s", exportName ? exportName : "(null)");
		return false;
	}
	const MH_STATUS created = MH_CreateHook(reinterpret_cast<LPVOID>(target), detour, origOut);
	if (created != MH_OK && created != MH_ERROR_ALREADY_CREATED) {
		DX12HooksLog::Write("ERROR", "Failed to create hook for user32!%s (status=%d)",
			exportName ? exportName : "(null)", static_cast<int>(created));
		return false;
	}
	const MH_STATUS enabled = MH_EnableHook(reinterpret_cast<LPVOID>(target));
	if (enabled != MH_OK && enabled != MH_ERROR_ENABLED) {
		MH_RemoveHook(reinterpret_cast<LPVOID>(target));
		DX12HooksLog::Write("ERROR", "Failed to enable hook for user32!%s (status=%d)",
			exportName ? exportName : "(null)", static_cast<int>(enabled));
		return false;
	}
	DX12HooksLog::Write("INFO", "Installed user32 hook %s target=%p trampoline=%p",
		exportName ? exportName : "(null)", reinterpret_cast<void*>(target), origOut ? *origOut : nullptr);
	if (targetOut)
		*targetOut = reinterpret_cast<LPVOID>(target);
	return true;
}

void RemoveHookTargets(std::vector<LPVOID> &targets)
{
	for (LPVOID target : targets) {
		if (!target)
			continue;
		MH_DisableHook(target);
		MH_RemoveHook(target);
	}
	targets.clear();
}

} // namespace

void DX12DeviceWindowHooks::ApplyForCurrentConfig()
{
	if (DX12DeviceConfig::FullScreen() == 2 || DX12DeviceConfig::Upscaling() > 0)
		InstallSetWindowPosHookIfNeeded();
	if (DX12DeviceConfig::HideCursor() || DX12DeviceConfig::Upscaling() > 0)
		InstallMouseHooksIfNeeded(DX12DeviceConfig::HideCursor());
}

void DX12DeviceWindowHooks::InstallSetWindowPosHookIfNeeded()
{
	if (gSetWindowPosInstalled.load(std::memory_order_acquire))
		return;
	std::lock_guard<std::mutex> lock(gWindowHookMutex);
	if (gSetWindowPosInstalled.load(std::memory_order_relaxed))
		return;
	HMODULE user32 = GetModuleHandleW(L"user32.dll");
	if (!user32)
		user32 = LoadLibraryW(L"user32.dll");
	if (!user32)
		return;
	LPVOID target = nullptr;
	if (HookUser32Export(user32, "SetWindowPos",
			reinterpret_cast<void**>(&gOrigSetWindowPos),
			reinterpret_cast<void*>(&HookedSetWindowPos), &target)) {
		gInstalledSetWindowPosTarget = target;
		gSetWindowPosInstalled.store(true, std::memory_order_release);
	}
}

void DX12DeviceWindowHooks::InstallMouseHooksIfNeeded(bool hide)
{
	if (gMouseHooksInstalled.load(std::memory_order_acquire)) {
		if (hide) {
			if (HCURSOR invisible = gInvisibleCursor.load(std::memory_order_acquire)) {
				if (gOrigSetCursor)
					gOrigSetCursor(invisible);
			}
		}
		return;
	}
	std::lock_guard<std::mutex> lock(gWindowHookMutex);
	if (gMouseHooksInstalled.load(std::memory_order_relaxed))
		return;
	HCURSOR invisible = gInvisibleCursor.load(std::memory_order_acquire);
	if (!invisible) {
		invisible = CreateInvisibleCursor();
		if (!invisible)
			return;
		gInvisibleCursor.store(invisible, std::memory_order_release);
	}
	gCurrentCursor.store(::GetCursor(), std::memory_order_relaxed);

	HMODULE user32 = GetModuleHandleW(L"user32.dll");
	if (!user32)
		user32 = LoadLibraryW(L"user32.dll");
	if (!user32)
		return;

	std::vector<LPVOID> installed;
	installed.reserve(9);
	auto installOne = [&](const char *name, void **origOut, void *detour) -> bool {
		LPVOID target = nullptr;
		if (!HookUser32Export(user32, name, origOut, detour, &target))
			return false;
		installed.push_back(target);
		return true;
	};

	const bool ok =
		installOne("SetCursor", reinterpret_cast<void**>(&gOrigSetCursor), reinterpret_cast<void*>(&HookedSetCursor)) &&
		installOne("GetCursor", reinterpret_cast<void**>(&gOrigGetCursor), reinterpret_cast<void*>(&HookedGetCursor)) &&
		installOne("GetCursorInfo", reinterpret_cast<void**>(&gOrigGetCursorInfo), reinterpret_cast<void*>(&HookedGetCursorInfo)) &&
		installOne("DefWindowProcA", reinterpret_cast<void**>(&gOrigDefWindowProcA), reinterpret_cast<void*>(&HookedDefWindowProcA)) &&
		installOne("DefWindowProcW", reinterpret_cast<void**>(&gOrigDefWindowProcW), reinterpret_cast<void*>(&HookedDefWindowProcW)) &&
		installOne("SetCursorPos", reinterpret_cast<void**>(&gOrigSetCursorPos), reinterpret_cast<void*>(&HookedSetCursorPos)) &&
		installOne("GetCursorPos", reinterpret_cast<void**>(&gOrigGetCursorPos), reinterpret_cast<void*>(&HookedGetCursorPos)) &&
		installOne("ScreenToClient", reinterpret_cast<void**>(&gOrigScreenToClient), reinterpret_cast<void*>(&HookedScreenToClient)) &&
		installOne("GetClientRect", reinterpret_cast<void**>(&gOrigGetClientRect), reinterpret_cast<void*>(&HookedGetClientRect));
	if (ok) {
		gInstalledMouseTargets = std::move(installed);
		gMouseHooksInstalled.store(true, std::memory_order_release);
		DX12HooksLog::Write("INFO", "Installed %zu user32 mouse/cursor hooks", gInstalledMouseTargets.size());
		if (hide && gOrigSetCursor)
			gOrigSetCursor(invisible);
	} else {
		// Transactional rollback: never leave partially installed hooks behind.
		DX12HooksLog::Write("ERROR", "Rolling back %zu partially installed user32 mouse/cursor hooks", installed.size());
		RemoveHookTargets(installed);
		gOrigSetCursor = nullptr;
		gOrigGetCursor = nullptr;
		gOrigGetCursorInfo = nullptr;
		gOrigDefWindowProcA = nullptr;
		gOrigDefWindowProcW = nullptr;
		gOrigSetCursorPos = nullptr;
		gOrigGetCursorPos = nullptr;
		gOrigScreenToClient = nullptr;
		gOrigGetClientRect = nullptr;
	}
}

void DX12DeviceWindowHooks::Shutdown()
{
	std::lock_guard<std::mutex> lock(gWindowHookMutex);
	if (gMouseHooksInstalled.exchange(false, std::memory_order_acq_rel)) {
		const size_t removed = gInstalledMouseTargets.size();
		RemoveHookTargets(gInstalledMouseTargets);
		DX12HooksLog::Write("INFO", "Removed %zu user32 mouse/cursor hooks", removed);
		gOrigSetCursor = nullptr;
		gOrigGetCursor = nullptr;
		gOrigGetCursorInfo = nullptr;
		gOrigDefWindowProcA = nullptr;
		gOrigDefWindowProcW = nullptr;
		gOrigSetCursorPos = nullptr;
		gOrigGetCursorPos = nullptr;
		gOrigScreenToClient = nullptr;
		gOrigGetClientRect = nullptr;
	}
	if (gSetWindowPosInstalled.exchange(false, std::memory_order_acq_rel)) {
		if (gInstalledSetWindowPosTarget) {
			MH_DisableHook(gInstalledSetWindowPosTarget);
			MH_RemoveHook(gInstalledSetWindowPosTarget);
			gInstalledSetWindowPosTarget = nullptr;
			DX12HooksLog::Write("INFO", "Removed user32 SetWindowPos hook");
		}
		gOrigSetWindowPos = nullptr;
	}
	if (HCURSOR invisible = gInvisibleCursor.exchange(nullptr, std::memory_order_acq_rel))
		DestroyCursor(invisible);
}

BOOL DX12DeviceWindowHooks::GetCursorInfoBypass(PCURSORINFO pci)
{
	if (DX12DeviceConfig::CursorUpscalingBypass())
		return HideCursorGetCursorInfo(pci);
	return ::GetCursorInfo(pci);
}

BOOL DX12DeviceWindowHooks::ScreenToClientBypass(HWND hWnd, LPPOINT lpPoint)
{
	if (DX12DeviceConfig::CursorUpscalingBypass() && gOrigScreenToClient)
		return gOrigScreenToClient(hWnd, lpPoint);
	return ::ScreenToClient(hWnd, lpPoint);
}

BOOL DX12DeviceWindowHooks::GetClientRectBypass(HWND hWnd, LPRECT lpRect)
{
	if (DX12DeviceConfig::CursorUpscalingBypass() && gOrigGetClientRect)
		return gOrigGetClientRect(hWnd, lpRect);
	return ::GetClientRect(hWnd, lpRect);
}

bool DX12DeviceWindowHooks::IsSetWindowPosHooked()
{
	return gSetWindowPosInstalled.load(std::memory_order_acquire);
}

bool DX12DeviceWindowHooks::AreMouseHooksInstalled()
{
	return gMouseHooksInstalled.load(std::memory_order_acquire);
}

HCURSOR DX12DeviceWindowHooks::TrackedCursor()
{
	return gCurrentCursor.load(std::memory_order_relaxed);
}

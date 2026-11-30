#pragma once

#include <windows.h>
#include <shellscalingapi.h>

namespace migoto {

struct EffectiveDpiApi {
    using MonitorDpi = HRESULT (WINAPI *)(HMONITOR, MONITOR_DPI_TYPE, UINT *, UINT *);
    using ProcessAwareness = HRESULT (WINAPI *)(HANDLE, PROCESS_DPI_AWARENESS *);
    using ThreadContext = DPI_AWARENESS_CONTEXT (WINAPI *)(DPI_AWARENESS_CONTEXT);

    MonitorDpi monitorDpi{};
    ProcessAwareness processAwareness{};
    ThreadContext threadContext{};

    static const EffectiveDpiApi &System()
    {
        // Keep Win7 loadable. The DLL owns these function pointers for its lifetime.
        static const EffectiveDpiApi api = [] {
            EffectiveDpiApi result;
            if (HMODULE shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                result.monitorDpi = reinterpret_cast<MonitorDpi>(GetProcAddress(shcore, "GetDpiForMonitor"));
                result.processAwareness = reinterpret_cast<ProcessAwareness>(GetProcAddress(shcore, "GetProcessDpiAwareness"));
            }
            if (HMODULE user32 = GetModuleHandleW(L"user32.dll"))
                result.threadContext = reinterpret_cast<ThreadContext>(GetProcAddress(user32, "SetThreadDpiAwarenessContext"));
            return result;
        }();
        return api;
    }

    UINT Read(HWND window) const
    {
        if (!monitorDpi)
            return 96;
        const HMONITOR monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
                                        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        const auto previous = threadContext ? threadContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE) : nullptr;
        UINT x = 0, y = 0;
        const HRESULT result = monitorDpi(monitor, MDT_EFFECTIVE_DPI, &x, &y);
        if (previous)
            threadContext(previous);
        return SUCCEEDED(result) && x >= 96 ? x : 96;
    }
};

} // namespace migoto

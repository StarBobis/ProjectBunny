#include "SSMTBridge.h"
#include "log.h"

#include <Windows.h>

#include <atomic>
#include <cstdint>

namespace {

using OnD3D11ReadyFn = void(__cdecl*)(
    ID3D11Device*,
    ID3D11DeviceContext*,
    IDXGISwapChain*);

using OnPresentFn = void(__cdecl*)(
    ID3D11Device*,
    ID3D11DeviceContext*,
    IDXGISwapChain*,
    UINT,
    UINT);

constexpr const wchar_t* kPluginHostModuleName = L"SSMT-PluginHost.dll";
constexpr const char* kReadyExportName = "SSMTPluginHost_OnD3D11Ready";
constexpr const char* kPresentExportName = "SSMTPluginHost_OnPresent";
constexpr uint32_t kPresentLookupRetryInterval = 300;

std::atomic<OnPresentFn> gCachedPresentCallback{nullptr};
std::atomic<uint32_t> gPresentLookupCounter{0};
std::atomic<bool> gReadyLoggedMissing{false};
std::atomic<bool> gReadyLoggedResolved{false};
std::atomic<bool> gPresentLoggedResolved{false};

HMODULE FindPluginHostModule()
{
    return GetModuleHandleW(kPluginHostModuleName);
}

OnD3D11ReadyFn ResolveReadyCallback()
{
    const HMODULE pluginHost = FindPluginHostModule();
    if (!pluginHost) {
        if (!gReadyLoggedMissing.exchange(true, std::memory_order_acq_rel)) {
            LogInfo("[SSMTBridge] %S is not loaded yet; D3D11 ready notification skipped.\n",
                kPluginHostModuleName);
        }
        return nullptr;
    }

    auto callback = reinterpret_cast<OnD3D11ReadyFn>(
        GetProcAddress(pluginHost, kReadyExportName));
    if (!callback) {
        if (!gReadyLoggedMissing.exchange(true, std::memory_order_acq_rel)) {
            LogInfo("[SSMTBridge] %S loaded at %p without export %s.\n",
                kPluginHostModuleName, pluginHost, kReadyExportName);
        }
        return nullptr;
    }

    if (!gReadyLoggedResolved.exchange(true, std::memory_order_acq_rel)) {
        LogInfo("[SSMTBridge] Resolved %s in %S at %p.\n",
            kReadyExportName, kPluginHostModuleName, reinterpret_cast<void*>(callback));
    }

    return callback;
}

OnPresentFn ResolvePresentCallback()
{
    if (auto cached = gCachedPresentCallback.load(std::memory_order_acquire))
        return cached;

    const uint32_t attempt = gPresentLookupCounter.fetch_add(1, std::memory_order_relaxed);
    if (attempt % kPresentLookupRetryInterval != 0)
        return nullptr;

    const HMODULE pluginHost = FindPluginHostModule();
    if (!pluginHost)
        return nullptr;

    auto callback = reinterpret_cast<OnPresentFn>(
        GetProcAddress(pluginHost, kPresentExportName));
    if (!callback)
        return nullptr;

    gCachedPresentCallback.store(callback, std::memory_order_release);
    if (!gPresentLoggedResolved.exchange(true, std::memory_order_acq_rel)) {
        LogInfo("[SSMTBridge] Resolved %s in %S at %p.\n",
            kPresentExportName, kPluginHostModuleName, reinterpret_cast<void*>(callback));
    }

    return callback;
}

} // namespace

void SSMTBridge::NotifyD3D11Ready(
    ID3D11Device* device,
    ID3D11DeviceContext* immediateContext,
    IDXGISwapChain* swapChain)
{
    if (!device || !immediateContext || !swapChain)
        return;

    auto callback = ResolveReadyCallback();
    if (!callback)
        return;

    LogInfo("[SSMTBridge] Dispatching %s (device=%p, context=%p, swapChain=%p).\n",
        kReadyExportName, device, immediateContext, swapChain);

    callback(device, immediateContext, swapChain);
}

void SSMTBridge::NotifyPresent(
    ID3D11Device* device,
    ID3D11DeviceContext* immediateContext,
    IDXGISwapChain* swapChain,
    UINT syncInterval,
    UINT flags)
{
    if (!device || !immediateContext || !swapChain)
        return;

    auto callback = ResolvePresentCallback();
    if (!callback)
        return;

    callback(device, immediateContext, swapChain, syncInterval, flags);
}

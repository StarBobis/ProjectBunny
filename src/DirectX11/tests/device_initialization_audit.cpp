#include "lock.h"
#include "slot_range_test_support.h"
#include "util.h"
#include <new>
#include <thread>
#include <utility>
#include <wct.h>

void test_dx11_overlay_lifecycle_regression();

namespace {
using namespace dx11_slot_test;
class InitializationRuntime {
public:
    HMODULE module = nullptr;
    InitializationRuntime()
    {
        module = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        require_batch(module != nullptr, "F005: load actual native runtime");
    }
    ~InitializationRuntime() { FreeLibrary(module); }
};
class PoisonedDeviceFixture {
    InitializationRuntime runtime;
    ComPtr<ID3D11DeviceContext1> context;
public:
    HackerDevice* device = nullptr;
    PoisonedDeviceFixture()
    {
        const auto create = reinterpret_cast<decltype(&D3D11CreateDevice)>(GetProcAddress(runtime.module, "D3D11CreateDevice"));
        require_batch(create != nullptr, "F005: resolve real device creation");
        ComPtr<ID3D11Device> base; ComPtr<ID3D11DeviceContext> immediate;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        require_batch(SUCCEEDED(create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
            &base, nullptr, &immediate)), "F005: actual WARP constructor dependencies");
        ComPtr<ID3D11Device1> native;
        require_batch(SUCCEEDED(base.As(&native)) && SUCCEEDED(immediate.As(&context)), "F005: native versioned interfaces");
        base.Reset(); immediate.Reset();
        static_assert(alignof(HackerDevice) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__, "update poisoned storage alignment");
        std::unique_ptr<void, void(*)(void*)> storage(::operator new(sizeof(HackerDevice)), [](void* memory) { ::operator delete(memory); });
        std::memset(storage.get(), 0xa5, sizeof(HackerDevice));
        device = new (storage.get()) HackerDevice(native.Get(), context.Get());
        storage.release(); native.Detach(); // Transfer the normal native device reference to its wrapper.
    }
    ~PoisonedDeviceFixture() { context.Reset(); if (device) device->Release(); }
};
}

void test_dx11_device_initialization_regression()
{
    {
        PoisonedDeviceFixture fixture;
        require_batch(fixture.device->GetHackerContext() == nullptr && fixture.device->GetHackerSwapChain() == nullptr,
            "F005: real constructor initializes both pointers even when heap storage is nonzero");
    }
    test_dx11_overlay_lifecycle_regression();
}

void test_dx11_frame_analysis_lock_order()
{
    BatchDevice device;
    std::unique_ptr<void, decltype(&CloseThreadWaitChainSession)> wait_chain(
        OpenThreadWaitChainSession(0, nullptr), CloseThreadWaitChainSession);
    require_batch(wait_chain != nullptr, "Frame analysis: open native wait chain session");

    const auto saved_hunting = std::exchange(G->hunting, 1);
    const auto saved_marking = std::exchange(G->marking_mode, MarkingMode::PINK);
    auto* saved_shader = std::exchange(G->mPinkingShader, nullptr);
    auto saved_parameters = std::move(G->iniParams);
    const auto saved_parameter_count = std::exchange(G->iniParamsReserved, 0);

    std::thread initializer;
    bool waiting_for_analysis = false;
    bool can_create_staging_buffer = false;
    {
        // Hold the same outer lock as FrameAnalysisAfterDraw. Wait for the real
        // device initializer to reach shader cleanup before probing its other lock.
        CriticalSectionGuard(&G->mCriticalSection);
        initializer = std::thread([&] { device.device->Create3DMigotoResources(); });
        const DWORD initializer_id = GetThreadId(initializer.native_handle());
        const DWORD analysis_id = GetCurrentThreadId();
        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (GetTickCount64() < deadline && WaitForSingleObject(initializer.native_handle(), 0) == WAIT_TIMEOUT) {
            WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT]{};
            DWORD count = WCT_MAX_NODE_COUNT;
            BOOL cycle = FALSE;
            if (GetThreadWaitChain(wait_chain.get(), 0, 0, initializer_id, &count, nodes, &cycle) &&
                count >= 3 && nodes[1].ObjectType == WctCriticalSectionType &&
                nodes[2].ObjectType == WctThreadType && nodes[2].ThreadObject.ThreadId == analysis_id) {
                waiting_for_analysis = true;
                can_create_staging_buffer = TryEnterCriticalSection(&resource_creation_mode_lock) != FALSE;
                if (can_create_staging_buffer)
                    LeaveCriticalSection(&resource_creation_mode_lock);
                break;
            }
            Sleep(1);
        }
    }
    initializer.join();

    ComPtr<ID3D11PixelShader> shader;
    shader.Attach(std::exchange(G->mPinkingShader, saved_shader));
    G->hunting = saved_hunting;
    G->marking_mode = saved_marking;
    G->iniParams = std::move(saved_parameters);
    G->iniParamsReserved = saved_parameter_count;
    require_batch(waiting_for_analysis, "Frame analysis: pink shader registration actually waits for the analysis lock");
    require_batch(can_create_staging_buffer, "Frame analysis: device initialization must release the resource creation lock before shader registration");
    require_batch(shader != nullptr, "Frame analysis: initialization still publishes the WARP pink shader");
}

#include "SlotCache.h"
#include "profiling.h"
#include "slot_range_test_support.h"
#include <d3d10.h>
#include <d3dcompiler.h>
#include <thread>

namespace {
using namespace dx11_slot_test;

class CacheTestSettings {
    const bool optimized = G->mod_runtime_optimizations.exchange(true);
    const bool analysis = G->analyse_frame;
    const bool debug = gLogDebug;
    const bool fixes = G->fix_enabled;
    const int hunting = G->hunting;
    const Profiling::Mode mode = Profiling::mode.exchange(Profiling::Mode::SUMMARY);
public:
    CacheTestSettings()
    {
        G->analyse_frame = gLogDebug = false;
        G->fix_enabled = true;
        G->hunting = HUNTING_MODE_DISABLED;
    }
    ~CacheTestSettings()
    {
        G->mod_runtime_optimizations = optimized;
        G->analyse_frame = analysis;
        gLogDebug = debug;
        G->fix_enabled = fixes;
        G->hunting = hunting;
        Profiling::mode = mode;
    }
};

ComPtr<ID3D11Texture2D> render_texture(BatchDevice& gpu)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 4;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex;
    require_batch(SUCCEEDED(gpu.native->CreateTexture2D(&desc, nullptr, &tex)), "cache: create dual-use texture");
    return tex;
}

ULONG observed_refs(IUnknown* object)
{
    const ULONG refs = object->AddRef();
    object->Release();
    return refs;
}

void test_srv_scope(BatchDevice& gpu)
{
    const auto tex = render_texture(gpu);
    const auto view = srv(gpu, tex.Get());
    const auto other = srv(gpu, texture(gpu, 0xffffffff).Get());
    const ULONG baseline = observed_refs(view.Get());
    auto* input = view.Get();
    auto* second = other.Get();
    ComPtr<ID3D11RenderTargetView> rtv;
    require_batch(SUCCEEDED(gpu.native->CreateRenderTargetView(tex.Get(), nullptr, &rtv)), "cache: create real RTV");
    const unsigned calls = Profiling::shader_resource_bind_calls;
    const unsigned bound = Profiling::shader_resource_slots_bound;
    {
        SlotCache cache(gpu.context.Get());
        for (wchar_t stage : std::wstring_view(L"vhdgpc")) {
            set_slot(gpu, stage, 125, second);
            cache.SetShaderResources(stage, 124, 1, &input);
            cache.SetShaderResources(stage, 126, 1, &second);
            cache.SetShaderResources(stage, 127, 1, &input);
            require_batch(!get_slot(gpu, stage, 124), "cache: bindings wait until flush");
            require_batch(observed_refs(input) > baseline, "cache: unflushed bindings retain their SRV");
        }
        cache.Flush();
        require_batch(Profiling::shader_resource_bind_calls == calls + 12 &&
            Profiling::shader_resource_slots_bound == bound + 18,
            "cache: six stages each issue two real contiguous runs, without writing the gap");
        for (wchar_t stage : std::wstring_view(L"vhdgpc")) {
            require_batch(get_slot(gpu, stage, 124).Get() == input && get_slot(gpu, stage, 125).Get() == second &&
                get_slot(gpu, stage, 126).Get() == second && get_slot(gpu, stage, 127).Get() == input,
                "cache: six stages retain sparse and last-slot bindings");
        }
        ComPtr<ID3D11ShaderResourceView> read;
        cache.GetShaderResources(L'p', 127, 1, &read);
        require_batch(read.Get() == input, "cache: confirmed WARP SRV before output bind");
        cache.SetShaderResources(L'p', 127, 1, &input);
        cache.Flush();
        require_batch(Profiling::shader_resource_bind_calls == calls + 12, "cache: confirmed unchanged SRV costs zero binds");
        cache.SetShaderResources(L'p', 123, 1, &input);
        cache.OnOutputsChanged();
        require_batch(get_slot(gpu, L'p', 123).Get() == input, "cache: pending inputs publish before the output setter");
        gpu.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        cache.GetShaderResources(L'p', 127, 1, read.ReleaseAndGetAddressOf());
        require_batch(!read && !get_slot(gpu, L'p', 127), "cache: real output bind invalidates cached SRV");
        cache.SetShaderResources(L'p', 127, 1, &input);
        cache.GetShaderResources(L'p', 127, 1, read.ReleaseAndGetAddressOf());
        require_batch(!read, "cache: pending input overlapping an existing output reads back the actual dropped bind");

        cache.OnOutputsChanged();
        gpu.context->OMSetRenderTargets(0, nullptr, nullptr);
        const unsigned stale_calls = Profiling::shader_resource_bind_calls;
        cache.SetShaderResources(L'p', 126, 1, &second);
        cache.SetShaderResources(L'p', 127, 1, &input);
        require_batch(Profiling::shader_resource_bind_calls == stale_calls, "cache: stale SRVs wait for the batch");
        cache.Flush();
        require_batch(Profiling::shader_resource_bind_calls == stale_calls + 1 &&
            get_slot(gpu, L'p', 127).Get() == input, "cache: rebind both adjacent SRVs after output removal");
        cache.Barrier();
        set_slot(gpu, L'p', 127, second);
        cache.GetShaderResources(L'p', 127, 1, read.ReleaseAndGetAddressOf());
        require_batch(read.Get() == second, "cache: barrier observes external context updates");
        cache.SetShaderResources(L'p', 0, 1, &input);
    }
    require_batch(get_slot(gpu, L'p', 0).Get() == input, "cache: scope exit publishes pending writes");
    gpu.context->ClearState();
    gpu.context->Flush();
    require_batch(observed_refs(view.Get()) == baseline, "cache: repeated reads, scope exit and unbind balance SRV references");
}

void test_constant_buffers(BatchDevice& gpu)
{
    const auto cb = buffer(gpu, 2048, D3D11_BIND_CONSTANT_BUFFER);
    auto* input = cb.Get();
    SlotCache cache(gpu.context.Get());
    const unsigned calls = Profiling::constant_buffer_bind_calls;
    const unsigned bound = Profiling::constant_buffer_slots_bound;
    cache.SetConstantBuffers(L'c', 12, 1, &input, nullptr, nullptr);
    cache.SetConstantBuffers(L'c', 13, 1, &input, nullptr, nullptr);
    cache.Flush();
    UINT first = 0, count = 0;
    require_batch(Profiling::constant_buffer_bind_calls == calls + 1 &&
        Profiling::constant_buffer_slots_bound == bound + 2 &&
        get_cb(gpu, L'c', 13, first, count).Get() == input, "cache: two adjacent whole CBs reach the last valid slot in one call");
    UINT requested_first = 16, requested_count = 32;
    gpu.context->VSSetConstantBuffers1(2, 1, &input, &requested_first, &requested_count);
    UINT native_first = 0, native_count = 0;
    const auto expected = get_cb(gpu, L'v', 2, native_first, native_count);
    cache.SetConstantBuffers(L'v', 3, 1, &input, &requested_first, &requested_count);
    ComPtr<ID3D11Buffer> actual;
    cache.GetConstantBuffers(L'v', 3, 1, &actual, &first, &count);
    require_batch(actual.Get() == expected.Get() && first == native_first && count == native_count,
        "cache: pending window captures the same buffer and 16-byte constant units as native WARP");
    UINT offset_only = UINT_MAX;
    cache.GetConstantBuffers(L'v', 3, 1, nullptr, &offset_only, nullptr);
    require_batch(offset_only == native_first, "cache: a metadata-only CB read returns the native start constant");

}

// WARP may remove a device on an invalid bind. Each variant needs a fresh
// device so one failure cannot mask the result of the other call.
auto invalid_constant_buffer_result(bool cached)
{
    BatchDevice gpu;
    const auto valid = buffer(gpu, 2048, D3D11_BIND_CONSTANT_BUFFER);
    const auto invalid = buffer(gpu, 2048, D3D11_BIND_VERTEX_BUFFER);
    ID3D11Buffer* mixed[] = {valid.Get(), invalid.Get()};
    if (cached) {
        SlotCache cache(gpu.context.Get());
        const unsigned before = Profiling::constant_buffer_bind_calls;
        const unsigned slots = Profiling::constant_buffer_slots_bound;
        cache.SetConstantBuffers(L'g', 0, 2, mixed, nullptr, nullptr);
        require_batch(Profiling::constant_buffer_bind_calls == before + 1 &&
            Profiling::constant_buffer_slots_bound == slots + 2, "cache: uncertain mixed CB bind immediately submits the full native array");
    } else {
        gpu.context->GSSetConstantBuffers(0, 2, mixed);
    }
    std::array<std::tuple<UINT, UINT, UINT>, 2> bindings{};
    for (UINT i = 0; i < bindings.size(); ++i) {
        UINT first = 0, count = 0;
        const auto actual = get_cb(gpu, L'g', i, first, count);
        const UINT identity = actual.Get() == valid.Get() ? 1 : actual.Get() == invalid.Get() ? 2 : 0;
        require_batch(identity || !actual, "cache: rejected CB bind returned an unexpected resource");
        bindings[i] = {identity, first, count};
    }
    return std::make_pair(gpu.native->GetDeviceRemovedReason(), bindings);
}

class ProbeAndFail final : public CommandListCommand {
    ID3D11Resource* expected;
public:
    bool observed = false;
    explicit ProbeAndFail(ID3D11Resource* value) : expected(value) {}
    void run(CommandListState* state) override
    {
        ComPtr<ID3D11ShaderResourceView> view;
        state->mOrigContext1->PSGetShaderResources(9, 1, &view);
        ComPtr<ID3D11Resource> resource;
        if (view) view->GetResource(&resource);
        observed = resource.Get() == expected;
        throw std::runtime_error("stop after observing native binding");
    }
};

void test_command_list_scope(BatchDevice& gpu, ID3D11Resource* a, ID3D11Resource* b)
{
    CommandList output_only;
    append(output_only, L"o0", L"null");
    std::unique_ptr<SlotCache> cache;
    RunCommandListInScope(gpu.device, gpu.wrapper.get(), &output_only, nullptr, false, cache);
    require_batch(!cache, "cache: output-only command list avoids allocating slot storage");

    CommandList commands;
    append(commands, L"ps-t9", L"ref resourceslotcache_a");
    append(commands, L"ps-t10", L"ref resourceslotcache_b");
    const unsigned before = Profiling::shader_resource_bind_calls;
    RunCommandList(gpu.device, gpu.wrapper.get(), &commands, nullptr, false);
    require_batch(Profiling::shader_resource_bind_calls == before + 1 &&
        bound_resource(gpu, L'p', 9).Get() == a && bound_resource(gpu, L'p', 10).Get() == b,
        "cache: parsed standalone INI writes issue one native call on scope exit");

    auto probe = std::make_shared<ProbeAndFail>(a);
    commands.commands.push_back(probe);
    append(commands, L"ps-t9", L"ref resourceslotcache_b");
    set_slot(gpu, L'p', 9, nullptr);
    bool propagated = false;
    try { RunCommandList(gpu.device, gpu.wrapper.get(), &commands, nullptr, false); }
    catch (const std::runtime_error&) { propagated = true; }
    require_batch(propagated && probe->observed && bound_resource(gpu, L'p', 9).Get() == a,
        "cache: an unknown command sees the published prefix and its exception skips subsequent writes");
}

void test_multithreaded_context(BatchDevice& gpu, ID3D11Resource* a, ID3D11Resource* b)
{
    ComPtr<ID3D10Multithread> threading;
    require_batch(SUCCEEDED(gpu.context.As(&threading)), "cache: WARP exposes immediate-context thread protection");
    CommandList first, next;
    append(first, L"ps-t12", L"ref resourceslotcache_a");
    append(next, L"ps-t13", L"ref resourceslotcache_a");
    const auto second_view = srv(gpu, b);
    set_slot(gpu, L'p', 12, nullptr);
    const BOOL prior = threading->SetMultithreadProtected(TRUE);
    std::unique_ptr<SlotCache> cache;
    RunCommandListInScope(gpu.device, gpu.wrapper.get(), &first, nullptr, false, cache);
    bool prefix_visible = false;
    std::thread worker([&] {
        prefix_visible = bound_resource(gpu, L'p', 12).Get() == a;
        set_slot(gpu, L'p', 12, second_view.Get());
    });
    worker.join();
    RunCommandListInScope(gpu.device, gpu.wrapper.get(), &next, nullptr, false, cache);
    cache.reset();
    threading->SetMultithreadProtected(prior);
    require_batch(prefix_visible && bound_resource(gpu, L'p', 12).Get() == b &&
        bound_resource(gpu, L'p', 13).Get() == a, "cache: protected context exposes earlier commands and preserves another thread's bind");
}

class NestedListOnRelease final : public IUnknown {
    ULONG refs = 1;
    BatchDevice& gpu;
    CommandList& list;
public:
    bool armed = false, completed = false;
    NestedListOnRelease(BatchDevice& gpu, CommandList& list) : gpu(gpu), list(list) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --refs;
        // The test keeps one reference. WARP drops the other when the SRV dies.
        if (left == 1 && std::exchange(armed, false)) {
            try {
                RunCommandList(gpu.device, gpu.wrapper.get(), &list, nullptr, false);
                completed = true;
            } catch (...) {}
        }
        if (!left) delete this;
        return left;
    }
};

void test_reentrant_command_list(BatchDevice& gpu, ID3D11Resource* a, ID3D11Resource* b)
{
    static const GUID callback_id = {0xa85dc0bc, 0x749e, 0x4dc0, {0x8a, 0x84, 0x2d, 0x23, 0xa5, 0xc5, 0x31, 0x04}};
    CommandList outer, inner;
    append(outer, L"ps-t31", L"ref resourceslotcache_b");
    append(outer, L"ps-t29", L"null");
    append(outer, L"ps-t30", L"ref resourceslotcache_a");
    append(inner, L"ps-t32", L"ref ps-t31");
    ComPtr<NestedListOnRelease> callback;
    callback.Attach(new NestedListOnRelease(gpu, inner));
    auto cache = std::make_unique<SlotCache>(gpu.context.Get());
    {
        const auto unique_texture = render_texture(gpu);
        auto transient = srv(gpu, unique_texture.Get());
        require_batch(SUCCEEDED(transient->SetPrivateDataInterface(callback_id, callback.Get())),
            "cache: attach nested command list to a real WARP view");
        cache->SetShaderResources(L'p', 29, 1, transient.GetAddressOf());
    }
    callback->armed = true;
    RunCommandListInScope(gpu.device, gpu.wrapper.get(), &outer, nullptr, false, cache);
    const bool ran_in_outer_list = callback->completed;
    callback->armed = false;
    cache.reset();
    require_batch(ran_in_outer_list && !get_slot(gpu, L'p', 29) &&
        bound_resource(gpu, L'p', 30).Get() == a && bound_resource(gpu, L'p', 32).Get() == b,
        "cache: same-thread WARP release reenters a separate list, observes the pending prefix and resumes the outer list");
}

ComPtr<ID3DBlob> compile_shader(const char* source, const char* profile)
{
    ComPtr<ID3DBlob> code;
    require_batch(SUCCEEDED(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr,
        "main", profile, 0, 0, &code, nullptr)), "cache: compile WARP draw shaders");
    return code;
}

class ShaderRule {
    ID3D11DeviceChild* shader;
    UINT64 hash;
    ShaderOverrideMap::node_type old_rule;
public:
    explicit ShaderRule(ID3D11DeviceChild* value) : shader(value), hash(G->mShaders.at(shader)),
        old_rule(G->mShaderOverrideMap.extract(hash)) {}
    ShaderOverride& get() { return G->mShaderOverrideMap[hash]; }
    ~ShaderRule()
    {
        G->mShaderOverrideMap.erase(hash);
        if (!old_rule.empty()) G->mShaderOverrideMap.insert(std::move(old_rule));
        CleanupShaderMaps(shader);
    }
};

void test_draw_scope(BatchDevice& gpu)
{
    const auto vs_code = compile_shader(
        "float4 main(uint id:SV_VertexID):SV_Position {"
        "return float4(float2((id<<1)&2,id&2)*float2(2,-2)+float2(-1,1),0,1);}", "vs_5_0");
    const auto ps_code = compile_shader(
        "Texture2D<float4> a:register(t34);Texture2D<float4> b:register(t35);"
        "float4 main():SV_Target {return a.Load(int3(0,0,0))+b.Load(int3(0,0,0));}", "ps_5_0");
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    require_batch(SUCCEEDED(gpu.device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs)) &&
        SUCCEEDED(gpu.device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps)),
        "cache: create both shaders through the wrapper");
    ShaderRule vertex(vs.Get()), pixel(ps.Get());
    append(vertex.get().command_list, L"ps-t34", L"ref resourceslotcache_a");
    append(pixel.get().command_list, L"ps-t35", L"ref resourceslotcache_b");
    append(vertex.get().post_command_list, L"ps-t34", L"null");
    append(pixel.get().post_command_list, L"ps-t35", L"null");
    gpu.wrapper->VSSetShader(vs.Get(), nullptr, 0);
    gpu.wrapper->PSSetShader(ps.Get(), nullptr, 0);
    gpu.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D11_VIEWPORT viewport{0, 0, 4, 4, 0, 1};
    gpu.context->RSSetViewports(1, &viewport);
    const auto target = render_texture(gpu);
    ComPtr<ID3D11RenderTargetView> rtv;
    require_batch(SUCCEEDED(gpu.native->CreateRenderTargetView(target.Get(), nullptr, &rtv)), "cache: create draw output");
    gpu.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    const FLOAT clear[4]{};
    for (bool optimized : {false, true}) {
        G->mod_runtime_optimizations = optimized;
        gpu.context->ClearRenderTargetView(rtv.Get(), clear);
        const unsigned before = Profiling::shader_resource_bind_calls;
        gpu.wrapper->Draw(3, 0);
        const unsigned calls = Profiling::shader_resource_bind_calls - before;
        require_pixels(gpu, target.Get(), 0xff000a05);
        require_batch(!get_slot(gpu, L'p', 34) && !get_slot(gpu, L'p', 35), "cache: post phases unbind both inputs");
        require_batch(calls == (optimized ? 2u : 4u),
            "cache: adjacent pre and post binds from separate shader overrides coalesce once per phase");
        std::fprintf(stderr, "SlotCache WARP Draw: optimized=%u, 4 requested slots, %u native bind calls\n", optimized, calls);
    }
    gpu.context->ClearState();
}
} // namespace

void test_dx11_slot_cache_regression()
{
    CacheTestSettings settings;
    BatchDevice gpu;
    test_srv_scope(gpu);
    test_constant_buffers(gpu);
    Registry registry;
    const auto a = texture(gpu, 0xff000005), b = texture(gpu, 0xff000a00);
    registry.resource(L"resourceslotcache_a", gpu, a.Get());
    registry.resource(L"resourceslotcache_b", gpu, b.Get());
    test_command_list_scope(gpu, a.Get(), b.Get());
    test_multithreaded_context(gpu, a.Get(), b.Get());
    test_reentrant_command_list(gpu, a.Get(), b.Get());
    test_draw_scope(gpu);
    const auto native_result = invalid_constant_buffer_result(false);
    require_batch(invalid_constant_buffer_result(true) == native_result,
        "cache: invalid CB array matches native device status, slot values and window metadata");
}

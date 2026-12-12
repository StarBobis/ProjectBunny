#include "SlotCache.h"

#include <algorithm>
#include <exception>
#include <string_view>
#include <d3d10.h>

#include "Overlay.h"
#include "profiling.h"

namespace {

constexpr std::wstring_view stage_letters = L"vhdgpc";
constexpr std::array get_srv = {&ID3D11DeviceContext::VSGetShaderResources, &ID3D11DeviceContext::HSGetShaderResources,
    &ID3D11DeviceContext::DSGetShaderResources, &ID3D11DeviceContext::GSGetShaderResources,
    &ID3D11DeviceContext::PSGetShaderResources, &ID3D11DeviceContext::CSGetShaderResources};
constexpr std::array set_srv = {&ID3D11DeviceContext::VSSetShaderResources, &ID3D11DeviceContext::HSSetShaderResources,
    &ID3D11DeviceContext::DSSetShaderResources, &ID3D11DeviceContext::GSSetShaderResources,
    &ID3D11DeviceContext::PSSetShaderResources, &ID3D11DeviceContext::CSSetShaderResources};
constexpr std::array get_cb = {&ID3D11DeviceContext1::VSGetConstantBuffers1, &ID3D11DeviceContext1::HSGetConstantBuffers1,
    &ID3D11DeviceContext1::DSGetConstantBuffers1, &ID3D11DeviceContext1::GSGetConstantBuffers1,
    &ID3D11DeviceContext1::PSGetConstantBuffers1, &ID3D11DeviceContext1::CSGetConstantBuffers1};
constexpr std::array set_cb = {&ID3D11DeviceContext::VSSetConstantBuffers, &ID3D11DeviceContext::HSSetConstantBuffers,
    &ID3D11DeviceContext::DSSetConstantBuffers, &ID3D11DeviceContext::GSSetConstantBuffers,
    &ID3D11DeviceContext::PSSetConstantBuffers, &ID3D11DeviceContext::CSSetConstantBuffers};
constexpr std::array set_cb_window = {&ID3D11DeviceContext1::VSSetConstantBuffers1, &ID3D11DeviceContext1::HSSetConstantBuffers1,
    &ID3D11DeviceContext1::DSSetConstantBuffers1, &ID3D11DeviceContext1::GSSetConstantBuffers1,
    &ID3D11DeviceContext1::PSSetConstantBuffers1, &ID3D11DeviceContext1::CSSetConstantBuffers1};

void LogUnknownStage(wchar_t stage)
{
    LogOverlayW(LOG_DIRE, L"BUG: Unknown shader type: \"%lc\"\n", stage);
}

template <size_t SlotCount>
bool InRange(size_t stage, UINT first, UINT count)
{
    return stage < stage_letters.size() && first <= SlotCount && count <= SlotCount - first;
}

template <size_t Size>
bool Intersects(const std::bitset<Size>& mask, UINT first, UINT count)
{
    for (UINT slot = first; slot < first + count; ++slot)
        if (mask[slot])
            return true;
    return false;
}

template <typename Predicate, typename Function>
void ForRuns(UINT first, UINT end, Predicate matches, Function run)
{
    while (first < end) {
        if (!matches(first)) {
            ++first;
            continue;
        }
        UINT last = first + 1;
        while (last < end && matches(last))
            ++last;
        run(first, last);
        first = last;
    }
}

} // namespace

namespace dx11_slots {

void GetShaderResources(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView** views)
{
    const auto index = stage_letters.find(stage);
    if (index == stage_letters.npos) {
        if (views) std::fill_n(views, count, nullptr);
        return LogUnknownStage(stage);
    }
    (context->*get_srv[index])(first, count, views);
}

void SetShaderResources(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView* const* views)
{
    const auto index = stage_letters.find(stage);
    if (index == stage_letters.npos)
        return LogUnknownStage(stage);
    (context->*set_srv[index])(first, count, views);
    Profiling::RecordShaderResourceBind(count);
}

void GetConstantBuffers(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11Buffer** buffers, UINT* offsets, UINT* sizes)
{
    const auto index = stage_letters.find(stage);
    if (index == stage_letters.npos) {
        if (buffers) std::fill_n(buffers, count, nullptr);
        if (offsets) std::fill_n(offsets, count, 0u);
        if (sizes) std::fill_n(sizes, count, 0u);
        return LogUnknownStage(stage);
    }
    (context->*get_cb[index])(first, count, buffers, offsets, sizes);
}

void SetConstantBuffers(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11Buffer* const* buffers, const UINT* offsets, const UINT* sizes)
{
    const auto index = stage_letters.find(stage);
    if (index == stage_letters.npos)
        return LogUnknownStage(stage);
    if (sizes || offsets)
        (context->*set_cb_window[index])(first, count, buffers, offsets, sizes);
    else
        (context->*set_cb[index])(first, count, buffers);
    Profiling::RecordConstantBufferBind(count);
}

} // namespace dx11_slots

SlotCache::~SlotCache()
{
    Flush();
}

bool SlotCache::CanUseContext(ID3D11DeviceContext1* context)
{
    if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return false;
    Microsoft::WRL::ComPtr<ID3D10Multithread> multithread;
    return SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(multithread.GetAddressOf()))) &&
        !multithread->GetMultithreadProtected();
}

SlotCache::Stage& SlotCache::GetStage(size_t index)
{
    auto& stage = stages[index];
    if (!stage)
        stage.emplace();
    if (stage->output_generation != output_generation) {
        // D3D11 may have unbound a view when it became an output. A later
        // request for that same view must queue a fresh bind for the next flush.
        for (UINT slot = 0; slot < srv_count; ++slot)
            if (stage->srv_known[slot] || stage->srv_written[slot])
                stage->srv[slot].Reset();
        stage->srv_known.reset();
        stage->srv_written.reset();
        stage->output_generation = output_generation;
    }
    return *stage;
}

void SlotCache::GetShaderResources(wchar_t stage, UINT first, UINT count, ID3D11ShaderResourceView** views)
{
    const auto index = stage_letters.find(stage);
    if (!InRange<srv_count>(index, first, count) || (count && !views)) {
        Flush();
        return dx11_slots::GetShaderResources(context, stage, first, count, views);
    }
    auto& slots = GetStage(index);
    if (Intersects(slots.srv_pending, first, count))
        FlushShaderResources(stage, slots);

    ForRuns(first, first + count, [&](UINT slot) { return !slots.srv_known[slot]; }, [&](UINT begin, UINT end) {
        ID3D11ShaderResourceView* native[srv_count]{};
        const auto generation = reentry_generation;
        dx11_slots::GetShaderResources(context, stage, begin, end - begin, native);
        for (UINT slot = begin; slot < end; ++slot) {
            slots.srv[slot].Attach(native[slot - begin]);
            slots.srv_known.set(slot, generation == reentry_generation);
            slots.srv_written.reset(slot);
        }
    });
    for (UINT i = 0; i < count; ++i)
        slots.srv[first + i].CopyTo(views + i);
}

void SlotCache::SetShaderResources(wchar_t stage, UINT first, UINT count, ID3D11ShaderResourceView* const* views)
{
    const auto index = stage_letters.find(stage);
    if (!InRange<srv_count>(index, first, count) || (count && !views) ||
        (count && std::any_of(views, views + count, [this](auto* view) { return view && !OwnsResource(view); }))) {
        Barrier();
        return dx11_slots::SetShaderResources(context, stage, first, count, views);
    }
    auto& slots = GetStage(index);
    for (UINT i = 0; i < count; ++i) {
        const UINT slot = first + i;
        if ((slots.srv_known[slot] || slots.srv_pending[slot] || slots.srv_written[slot]) && slots.srv[slot].Get() == views[i])
            continue;
        slots.srv[slot] = views[i];
        slots.srv_known.reset(slot);
        slots.srv_written.reset(slot);
        slots.srv_pending.set(slot);
        pending = true;
    }
}

void SlotCache::GetConstantBuffers(wchar_t stage, UINT first, UINT count, ID3D11Buffer** buffers, UINT* offsets, UINT* sizes)
{
    const auto index = stage_letters.find(stage);
    if (!InRange<cb_count>(index, first, count)) {
        Flush();
        return dx11_slots::GetConstantBuffers(context, stage, first, count, buffers, offsets, sizes);
    }
    auto& slots = GetStage(index);
    if (Intersects(slots.cb_pending, first, count))
        FlushConstantBuffers(stage, slots);

    ForRuns(first, first + count, [&](UINT slot) { return !slots.cb_known[slot]; }, [&](UINT begin, UINT end) {
        ID3D11Buffer* native[cb_count]{};
        UINT native_offsets[cb_count]{}, native_sizes[cb_count]{};
        const auto generation = reentry_generation;
        dx11_slots::GetConstantBuffers(context, stage, begin, end - begin, native, native_offsets, native_sizes);
        for (UINT slot = begin; slot < end; ++slot) {
            auto& value = slots.cb[slot];
            value.buffer.Attach(native[slot - begin]);
            value.offset = native_offsets[slot - begin];
            value.size = native_sizes[slot - begin];
            value.window = true;
            slots.cb_known.set(slot, generation == reentry_generation);
            slots.cb_written.reset(slot);
        }
    });
    for (UINT i = 0; i < count; ++i) {
        const auto& value = slots.cb[first + i];
        if (buffers) value.buffer.CopyTo(buffers + i);
        if (offsets) offsets[i] = value.offset;
        if (sizes) sizes[i] = value.size;
    }
}

bool SlotCache::OwnsResource(ID3D11DeviceChild* resource)
{
    if (!device)
        context->GetDevice(device.GetAddressOf());
    Microsoft::WRL::ComPtr<ID3D11Device> owner;
    resource->GetDevice(owner.GetAddressOf());
    return owner.Get() == device.Get();
}

bool SlotCache::CanQueueConstantBuffers(UINT count, ID3D11Buffer* const* buffers, const UINT* offsets, const UINT* sizes)
{
    if (!device)
        context->GetDevice(device.GetAddressOf());
    if (sizes && !supports_windows) {
        D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
        supports_windows = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options,
            sizeof(options))) && options.ConstantBufferOffsetting;
    }
    if (sizes && !*supports_windows)
        return false;
    for (UINT i = 0; i < count; ++i) {
        auto* buffer = buffers[i];
        if (sizes && (offsets[i] % 16 != 0 || sizes[i] % 16 != 0 || !sizes[i] ||
            sizes[i] > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT))
            return false;
        if (!buffer)
            continue;
        D3D11_RESOURCE_DIMENSION type;
        buffer->GetType(&type);
        if (type != D3D11_RESOURCE_DIMENSION_BUFFER)
            return false;
        if (!OwnsResource(buffer))
            return false;
        D3D11_BUFFER_DESC desc;
        buffer->GetDesc(&desc);
        if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ||
            (sizes && UINT64(offsets[i]) + sizes[i] > desc.ByteWidth / 16))
            return false;
    }
    return true;
}

void SlotCache::SetConstantBuffers(wchar_t stage, UINT first, UINT count, ID3D11Buffer* const* buffers,
    const UINT* offsets, const UINT* sizes)
{
    const auto index = stage_letters.find(stage);
    if (!InRange<cb_count>(index, first, count) || (count && !buffers) ||
        ((offsets == nullptr) != (sizes == nullptr)) || !CanQueueConstantBuffers(count, buffers, offsets, sizes)) {
        Barrier();
        return dx11_slots::SetConstantBuffers(context, stage, first, count, buffers, offsets, sizes);
    }
    auto& slots = GetStage(index);
    for (UINT i = 0; i < count; ++i) {
        const UINT slot = first + i;
        auto& value = slots.cb[slot];
        if ((slots.cb_known[slot] || slots.cb_pending[slot] || slots.cb_written[slot]) &&
            value.buffer.Get() == buffers[i] && value.window == (sizes != nullptr) &&
            (!sizes || (value.offset == offsets[i] && value.size == sizes[i])))
            continue;
        value.buffer = buffers[i];
        value.window = sizes != nullptr;
        value.offset = offsets ? offsets[i] : 0;
        value.size = sizes ? sizes[i] : 0;
        slots.cb_known.reset(slot);
        slots.cb_written.reset(slot);
        slots.cb_pending.set(slot);
        pending = true;
    }
}

void SlotCache::FlushShaderResources(wchar_t stage, Stage& slots)
{
    if (slots.srv_pending.none())
        return;
    ForRuns(0, srv_count, [&](UINT slot) { return slots.srv_pending[slot]; }, [&](UINT first, UINT end) {
        ID3D11ShaderResourceView* views[srv_count];
        for (UINT slot = first; slot < end; ++slot) {
            views[slot - first] = slots.srv[slot].Get();
            slots.srv_pending.reset(slot);
            slots.srv_written.set(slot);
        }
        // Retire this run before the API call. A hook can re-enter and
        // publish the remaining prefix while this call is in flight.
        dx11_slots::SetShaderResources(context, stage, first, end - first, views);
    });
}

void SlotCache::FlushConstantBuffers(wchar_t stage, Stage& slots)
{
    if (slots.cb_pending.none())
        return;
    for (UINT first = 0; first < cb_count;) {
        if (!slots.cb_pending[first]) {
            ++first;
            continue;
        }
        const bool window = slots.cb[first].window;
        UINT end = first + 1;
        while (end < cb_count && slots.cb_pending[end] && slots.cb[end].window == window)
            ++end;
        ID3D11Buffer* buffers[cb_count];
        UINT offsets[cb_count], sizes[cb_count];
        for (UINT slot = first; slot < end; ++slot) {
            const auto& value = slots.cb[slot];
            buffers[slot - first] = value.buffer.Get();
            offsets[slot - first] = value.offset;
            sizes[slot - first] = value.size;
            slots.cb_pending.reset(slot);
            slots.cb_written.set(slot);
        }
        dx11_slots::SetConstantBuffers(context, stage, first, end - first, buffers,
            window ? offsets : nullptr, window ? sizes : nullptr);
        first = end;
    }
}

void SlotCache::Flush()
{
    if (!pending)
        return;
    for (size_t i = 0; i < stages.size(); ++i) {
        if (auto& stage = stages[i]) {
            FlushShaderResources(stage_letters[i], *stage);
            FlushConstantBuffers(stage_letters[i], *stage);
        }
    }
    pending = false;
}

void SlotCache::Barrier()
{
    Flush();
    discarding = true;
    for (auto& stage : stages)
        stage.reset();
    discarding = false;
}

void SlotCache::OnReentry()
{
    if (discarding)
        return;
    Flush();
    ++reentry_generation;
    // A native getter or setter may still be using the stage's arrays.
    // Forget its snapshots without releasing the in-flight API arguments.
    for (auto& stage : stages) {
        if (stage) {
            stage->srv_known.reset();
            stage->srv_written.reset();
            stage->cb_known.reset();
            stage->cb_written.reset();
        }
    }
}

void SlotCache::OnOutputsChanged()
{
    Flush();
    if (++output_generation == 0)
        Barrier();
}

thread_local SlotCacheRunScope* SlotCacheRunScope::active = nullptr;

SlotCacheRunScope::SlotCacheRunScope(ID3D11DeviceContext1* context, std::unique_ptr<SlotCache>* owner,
    bool standalone) : previous(active), context(context), owner(owner), standalone(standalone)
{
    for (auto* run = previous; run; run = run->previous) {
        if (run->context != context)
            continue;
        if (run->owner != owner && run->owner && *run->owner)
            (*run->owner)->OnReentry();
        break;
    }
    active = this;
}

SlotCacheRunScope::~SlotCacheRunScope()
{
    if (owner && *owner && (standalone || std::uncaught_exceptions()))
        (*owner)->Barrier();
    active = previous;
}

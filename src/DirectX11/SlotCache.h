#pragma once

#include <array>
#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>

#include <d3d11_1.h>
#include <wrl/client.h>

namespace dx11_slots {

void GetShaderResources(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView** views);
void SetShaderResources(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView* const* views);
void GetConstantBuffers(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11Buffer** buffers, UINT* offsets, UINT* sizes);
void SetConstantBuffers(ID3D11DeviceContext1* context, wchar_t stage, UINT first, UINT count,
    ID3D11Buffer* const* buffers, const UINT* offsets, const UINT* sizes);

} // namespace dx11_slots

// Owned by one command-list execution scope and bound to its immediate context.
// Pending binds own their resources. Reads only cache values confirmed by D3D11.
class SlotCache {
public:
    explicit SlotCache(ID3D11DeviceContext1* context) : context(context) {}
    ~SlotCache();

    SlotCache(const SlotCache&) = delete;
    SlotCache& operator=(const SlotCache&) = delete;

    void GetShaderResources(wchar_t stage, UINT first, UINT count, ID3D11ShaderResourceView** views);
    void SetShaderResources(wchar_t stage, UINT first, UINT count, ID3D11ShaderResourceView* const* views);
    void GetConstantBuffers(wchar_t stage, UINT first, UINT count, ID3D11Buffer** buffers, UINT* offsets, UINT* sizes);
    void SetConstantBuffers(wchar_t stage, UINT first, UINT count, ID3D11Buffer* const* buffers,
        const UINT* offsets, const UINT* sizes);

    void Flush();
    void Barrier();
    void OnReentry();
    static bool CanUseContext(ID3D11DeviceContext1* context);
    // Call before an output bind to publish pending inputs, then distrust SRV snapshots.
    void OnOutputsChanged();

private:
    static constexpr UINT srv_count = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    static constexpr UINT cb_count = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;

    struct ConstantBuffer {
        Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
        UINT offset = 0;
        UINT size = 0;
        bool window = false;
    };

    struct Stage {
        std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, srv_count> srv;
        std::array<ConstantBuffer, cb_count> cb;
        std::bitset<srv_count> srv_known, srv_pending, srv_written;
        std::bitset<cb_count> cb_known, cb_pending, cb_written;
        unsigned output_generation = 0;
    };

    Stage& GetStage(size_t index);
    bool OwnsResource(ID3D11DeviceChild* resource);
    bool CanQueueConstantBuffers(UINT count, ID3D11Buffer* const* buffers, const UINT* offsets, const UINT* sizes);
    void FlushShaderResources(wchar_t stage, Stage& slots);
    void FlushConstantBuffers(wchar_t stage, Stage& slots);

    ID3D11DeviceContext1* const context;
    std::array<std::optional<Stage>, 6> stages;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    std::optional<bool> supports_windows;
    unsigned output_generation = 0;
    uint64_t reentry_generation = 0;
    bool pending = false;
    bool discarding = false;
};

// Draw phases and command lists can enter each other through API or COM callbacks.
// A distinct owner on the same context must see the enclosing owner's prefix.
class SlotCacheRunScope {
public:
    SlotCacheRunScope(ID3D11DeviceContext1* context, std::unique_ptr<SlotCache>* owner, bool standalone = false);
    ~SlotCacheRunScope();
    SlotCacheRunScope(const SlotCacheRunScope&) = delete;
    SlotCacheRunScope& operator=(const SlotCacheRunScope&) = delete;
private:
    static thread_local SlotCacheRunScope* active;
    SlotCacheRunScope* const previous;
    ID3D11DeviceContext1* const context;
    std::unique_ptr<SlotCache>* const owner;
    const bool standalone;
};

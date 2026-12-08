#include "slot_range_test_support.h"

namespace {

void test_pool_range_copies(dx11_slot_test::BatchDevice& device, dx11_slot_test::Registry& registry)
{
    using namespace dx11_slot_test;
    auto& source = registry.pool(L"poolrangesrc", device, PoolIndexType::RING, 5);
    auto& target = registry.pool(L"poolrangedst", device, PoolIndexType::RING, 5);
    auto& alias = registry.pool(L"poolrangealias", device, PoolIndexType::RING, 1);
    require_batch(alias.SetSourcePool(&source), "pool range: use the resolved pool for size and overlap");
    const std::array<UINT, 5> colours{{0xff110000, 0xff220000, 0xff330000, 0xff440000, 0xff550000}};
    std::array<ComPtr<ID3D11Texture2D>, colours.size()> inputs;
    auto slot = [](CustomResourcePool& pool, unsigned index) {
        return pool.GetResource(static_cast<float>(index), false, true, false);
    };
    for (unsigned i = 0; i < inputs.size(); ++i) {
        inputs[i] = texture(device, colours[i]);
        assign(device, slot(source, i), inputs[i].Get(), nullptr, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    }

    CommandList copy;
    append(copy, L"poolrangedst[-1:0]", L"poolrangealias[1:2]");
    execute(copy, device);
    auto* copied = slot(target, 4);
    ComPtr<ID3D11Resource> first_copy(copied->resource);
    require_batch(first_copy && first_copy.Get() != inputs[1].Get(), "pool range: default creates an independent copy");
    require_pixels(device, first_copy.Get(), colours[1]);
    require_pixels(device, slot(target, 0)->resource, colours[2]);
    assign(device, slot(source, 1), inputs[0].Get(), nullptr, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    execute(copy, device);
    require_batch(copied->resource == first_copy.Get(), "pool range: repeated copies reuse the element allocation");
    require_pixels(device, copied->resource, colours[0]);
    assign(device, slot(source, 1), inputs[1].Get(), nullptr, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM);

    scalar(device, L"poolrangealias[1:3]", L"ref poolrangesrc[0:2]");
    for (unsigned i = 0; i < 3; ++i)
        require_batch(slot(source, i + 1)->resource == inputs[i].Get(), "pool range: overlap through an alias copies backwards");
    scalar(device, L"poolrangesrc[0:2]", L"ref poolrangealias[1:3]");
    for (unsigned i = 0; i < 3; ++i)
        require_batch(slot(source, i)->resource == inputs[i].Get(), "pool range: overlap in the other direction copies forwards");

    scalar(device, L"poolrangesrc[1:5]", L"ref poolrangealias[0:4]");
    scalar(device, L"poolrangesrc[0:2]", L"ref poolrangealias[0:1]");
    scalar(device, L"poolrangesrc[0:4]", L"ref poolrangealias[0.9:5.5]");
    for (unsigned i = 0; i < 3; ++i)
        require_batch(slot(source, i)->resource == inputs[i].Get(), "pool range: invalid ranges leave destinations intact");
    scalar(device, L"poolrangesrc[2]", L"null");
    scalar(device, L"poolrangedst[0:0]", L"ref poolrangesrc[2:2] unless_null");
    require_pixels(device, slot(target, 0)->resource, colours[2]);
    scalar(device, L"poolrangedst[0:0]", L"ref poolrangesrc[2:2]");
    require_batch(slot(target, 0)->is_null, "pool range: unguarded null source clears the target");
}

}

void test_dx11_round8_pool_regression()
{
    using namespace dx11_slot_test;
    BatchDevice device;
    Registry registry;
    D3D11_TEXTURE3D_DESC description{};
    description.Width = 8;
    description.Height = 4;
    description.Depth = 2;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture3D> texture;
    require_batch(SUCCEEDED(device.native->CreateTexture3D(&description, nullptr, &texture)),
        "round8 pool: native 3D source exists");
    auto& source = registry.resource(L"resourceround8volume", device, texture.Get(), description.Format);
    auto& target = registry.resource(L"resourceround8depth", device);
    target.bind_flags = D3D11_BIND_SHADER_RESOURCE;
    target.override_height = 4;
    target.override_depth = 3;
    scalar(device, target.name, L"copy_desc " + source.name);
    require_batch(target.resource != nullptr, "round8 pool: overridden 3D allocation exists");
    ComPtr<ID3D11Texture3D> result;
    require_batch(SUCCEEDED(target.resource->QueryInterface(IID_PPV_ARGS(&result))),
        "round8 pool: allocation remains a 3D texture");
    D3D11_TEXTURE3D_DESC actual{};
    result->GetDesc(&actual);
    require_batch(actual.Height == 4 && actual.Depth == 3,
        "round8 pool: depth override changes depth and preserves configured height");
    test_pool_range_copies(device, registry);
}

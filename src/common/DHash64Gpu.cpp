#include "DHash64Gpu.h"
#include "DHash64Shader.h"
#include "DxgiFormatInfo.h"
#include <d3dcompiler.h>
#include <cstring>
#include <algorithm>

using Microsoft::WRL::ComPtr;
namespace {
bool SameDHashDevice(ID3D11Device* a, ID3D11Device* b)
{
    if (!a || !b) return false;
    ComPtr<IUnknown> left, right;
    return SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&left))) &&
        SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&right))) && left.Get() == right.Get();
}

class ScopedDHashCSState final {
    ID3D11DeviceContext* context;
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES]{};
    UINT count = D3D11_SHADER_MAX_INTERFACES;
public:
    explicit ScopedDHashCSState(ID3D11DeviceContext* context) : context(context)
    {
        context->CSGetShader(&shader, instances, &count);
        context->CSGetShaderResources(0, 1, &srv);
        context->CSGetSamplers(0, 1, &sampler);
        context->CSGetUnorderedAccessViews(0, 1, &uav);
    }
    ~ScopedDHashCSState()
    {
        ID3D11ShaderResourceView* no_srv = nullptr;
        ID3D11UnorderedAccessView* no_uav = nullptr;
        context->CSSetShaderResources(0, 1, &no_srv);
        context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        context->CSSetShader(shader.Get(), instances, count);
        ID3D11SamplerState* old_sampler = sampler.Get();
        ID3D11UnorderedAccessView* old_uav = uav.Get();
        ID3D11ShaderResourceView* old_srv = srv.Get();
        context->CSSetSamplers(0, 1, &old_sampler);
        // nullptr preserves an append/consume UAV's existing hidden counter.
        context->CSSetUnorderedAccessViews(0, 1, &old_uav, nullptr);
        context->CSSetShaderResources(0, 1, &old_srv);
        for (auto* instance : instances) if (instance) instance->Release();
    }
    ScopedDHashCSState(const ScopedDHashCSState&) = delete;
    ScopedDHashCSState& operator=(const ScopedDHashCSState&) = delete;
};
} // namespace

void DHash64Gpu::Reset() noexcept
{
    initialized = false;
    mStagingBuffer.Reset(); mOutputUAV.Reset(); mOutputBuffer.Reset();
    mSampler.Reset(); mComputeShader.Reset(); mOrigDevice1.Reset();
}

HRESULT DHash64Gpu::Initialize(ID3D11Device* device)
{
    if (!device) return E_INVALIDARG;
    if (initialized) return SameDHashDevice(device, mOrigDevice1.Get()) ? S_FALSE : E_INVALIDARG;
    Reset();
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return E_NOTIMPL;
    mOrigDevice1 = device;
    ComPtr<ID3DBlob> code, errors;
    HRESULT hr = D3DCompile(migoto::kDHash64ComputeShaderHlsl.data(), migoto::kDHash64ComputeShaderHlsl.size(),
        "DHash64CS.hlsl", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0, &code, &errors);
    if (SUCCEEDED(hr)) hr = device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &mComputeShader);
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.MaxAnisotropy = 1;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
    sampler.MaxLOD = 0;
    if (SUCCEEDED(hr)) hr = device->CreateSamplerState(&sampler, &mSampler);
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = 2 * sizeof(uint32_t); buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    buffer.StructureByteStride = sizeof(uint32_t);
    if (SUCCEEDED(hr)) hr = device->CreateBuffer(&buffer, nullptr, &mOutputBuffer);
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; uav.Buffer.NumElements = 2;
    if (SUCCEEDED(hr)) hr = device->CreateUnorderedAccessView(mOutputBuffer.Get(), &uav, &mOutputUAV);
    buffer.Usage = D3D11_USAGE_STAGING; buffer.BindFlags = 0;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    buffer.MiscFlags = buffer.StructureByteStride = 0;
    if (SUCCEEDED(hr)) hr = device->CreateBuffer(&buffer, nullptr, &mStagingBuffer);
    if (FAILED(hr)) { Reset(); return hr; }
    initialized = true;
    return S_OK;
}

HRESULT DHash64Gpu::ComputeHash(ID3D11DeviceContext* context, ID3D11Texture2D* texture,
    UINT mipLevel, DXGI_FORMAT format, uint64_t& outHash)
{
    outHash = 0;
    if (!initialized) return E_UNEXPECTED;
    if (!context || !texture || format == DXGI_FORMAT_UNKNOWN) return E_INVALIDARG;
    if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return E_INVALIDARG;
    ComPtr<ID3D11Device> context_device, texture_device;
    context->GetDevice(&context_device); texture->GetDevice(&texture_device);
    if (!SameDHashDevice(mOrigDevice1.Get(), context_device.Get()) ||
        !SameDHashDevice(mOrigDevice1.Get(), texture_device.Get())) return E_INVALIDARG;
    D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
    if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || !desc.MipLevels ||
        mipLevel >= desc.MipLevels || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return E_INVALIDARG;
    UINT support = 0;
    HRESULT hr = mOrigDevice1->CheckFormatSupport(format, &support);
    if (FAILED(hr)) return hr;
    if (!(support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) || !(support & D3D11_FORMAT_SUPPORT_TEXTURE2D)) return E_INVALIDARG;

    // Sampling the application's texture directly could silently unbind an
    // alias from any CS UAV or OM output slot. Copy just the selected mip into
    // private storage, so no other pipeline stage is changed by binding it.
    const auto layout = migoto::ComputeDHashSnapshotLayout(
        desc.Width, desc.Height, mipLevel, migoto::IsBlockCompressedFormat(desc.Format));
    D3D11_TEXTURE2D_DESC sample_desc = desc;
    sample_desc.Width = static_cast<UINT>(layout.width);
    sample_desc.Height = layout.height;
    const UINT sample_mip = layout.sampleMip;
    sample_desc.MipLevels = layout.mipLevels;
    sample_desc.ArraySize = 1;
    sample_desc.Usage = D3D11_USAGE_DEFAULT;
    sample_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sample_desc.CPUAccessFlags = sample_desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> snapshot;
    hr = mOrigDevice1->CreateTexture2D(&sample_desc, nullptr, &snapshot);
    if (FAILED(hr)) return hr;
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = format; view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MostDetailedMip = sample_mip;
    view.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> input;
    hr = mOrigDevice1->CreateShaderResourceView(snapshot.Get(), &view, &input);
    if (FAILED(hr)) return hr;
    context->CopySubresourceRegion(snapshot.Get(), sample_mip, 0, 0, 0, texture,
        D3D11CalcSubresource(mipLevel, 0, desc.MipLevels), nullptr);
    {
        ScopedDHashCSState saved(context);
        ID3D11ShaderResourceView* input_view = input.Get();
        ID3D11SamplerState* sampler = mSampler.Get();
        ID3D11UnorderedAccessView* output = mOutputUAV.Get();
        context->CSSetShader(mComputeShader.Get(), nullptr, 0);
        context->CSSetShaderResources(0, 1, &input_view);
        context->CSSetSamplers(0, 1, &sampler);
        context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
        context->Dispatch(1, 1, 1);
    }
    context->CopyResource(mStagingBuffer.Get(), mOutputBuffer.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(mStagingBuffer.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return hr;
    uint32_t words[2]{};
    std::memcpy(words, mapped.pData, sizeof(words));
    context->Unmap(mStagingBuffer.Get(), 0);
    outHash = migoto::PackDHashWords(words[0], words[1]);
    return S_OK;
}

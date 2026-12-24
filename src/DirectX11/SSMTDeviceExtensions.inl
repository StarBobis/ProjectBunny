// Trailing COM methods forward extended D3D11.2-11.5 capabilities while
// keeping resource creation, UAV expansion, and context acquisition wrapped.

void STDMETHODCALLTYPE HackerDevice::GetImmediateContext2(ID3D11DeviceContext2 **ppImmediateContext)
{
    if (!ppImmediateContext) return;
    *ppImmediateContext = nullptr;
    ID3D11DeviceContext* context = nullptr;
    GetImmediateContext(&context);
    if (context) {
        context->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
        context->Release();
    }
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDeferredContext2(UINT ContextFlags, ID3D11DeviceContext2 **ppDeferredContext)
{
    if (!mExtendedDevice2) {
        if (ppDeferredContext) *ppDeferredContext = nullptr;
        return E_NOINTERFACE;
    }
    if (!ppDeferredContext)
        return mExtendedDevice2->CreateDeferredContext2(ContextFlags, nullptr);
    *ppDeferredContext = nullptr;
    ID3D11DeviceContext2* context = nullptr;
    HRESULT hr = mExtendedDevice2->CreateDeferredContext2(ContextFlags, &context);
    if (FAILED(hr) || !context) return hr;
    auto* wrapped = HackerContextFactory(mRealOrigDevice1, context);
    if (!wrapped) {
        *ppDeferredContext = context;
        return hr;
    }
    wrapped->SetHackerDevice(this);
    wrapped->Bind3DMigotoResources();
    if (G->enable_hooks & EnableHooks::DEFERRED_CONTEXTS) {
        wrapped->HookContext();
        *ppDeferredContext = context;
    } else {
        *ppDeferredContext = wrapped;
    }
    return hr;
}

void STDMETHODCALLTYPE HackerDevice::GetResourceTiling(
    ID3D11Resource *pTiledResource,
    UINT *pNumTilesForEntireResource,
    D3D11_PACKED_MIP_DESC *pPackedMipDesc,
    D3D11_TILE_SHAPE *pStandardTileShapeForNonPackedMips,
    UINT *pNumSubresourceTilings,
    UINT FirstSubresourceTilingToGet,
    D3D11_SUBRESOURCE_TILING *pSubresourceTilingsForNonPackedMips)
{
    if (mExtendedDevice2)
        mExtendedDevice2->GetResourceTiling(
            pTiledResource, pNumTilesForEntireResource, pPackedMipDesc,
            pStandardTileShapeForNonPackedMips, pNumSubresourceTilings,
            FirstSubresourceTilingToGet, pSubresourceTilingsForNonPackedMips);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CheckMultisampleQualityLevels1(
    DXGI_FORMAT Format, UINT SampleCount, UINT Flags, UINT *pNumQualityLevels)
{
    return mExtendedDevice2
        ? mExtendedDevice2->CheckMultisampleQualityLevels1(Format, SampleCount, Flags, pNumQualityLevels)
        : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateTexture2D1(
    const D3D11_TEXTURE2D_DESC1 *pDesc1,
    const D3D11_SUBRESOURCE_DATA *pInitialData,
    ID3D11Texture2D1 **ppTexture2D)
{
    if (!mExtendedDevice3) return E_NOINTERFACE;
    if (!pDesc1) return mExtendedDevice3->CreateTexture2D1(pDesc1, pInitialData, ppTexture2D);
    D3D11_TEXTURE2D_DESC desc;
    memcpy(&desc, pDesc1, sizeof(desc));
    ID3D11Texture2D* texture = nullptr;
    const HRESULT hr = CreateTexture2DImpl(&desc, pInitialData, ppTexture2D ? &texture : nullptr, pDesc1);
    if (ppTexture2D) *ppTexture2D = static_cast<ID3D11Texture2D1*>(texture);
    return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateTexture3D1(
    const D3D11_TEXTURE3D_DESC1 *pDesc1,
    const D3D11_SUBRESOURCE_DATA *pInitialData,
    ID3D11Texture3D1 **ppTexture3D)
{
    if (!mExtendedDevice3) return E_NOINTERFACE;
    if (!pDesc1) return mExtendedDevice3->CreateTexture3D1(pDesc1, pInitialData, ppTexture3D);
    D3D11_TEXTURE3D_DESC desc;
    memcpy(&desc, pDesc1, sizeof(desc));
    ID3D11Texture3D* texture = nullptr;
    const HRESULT hr = CreateTexture3DImpl(&desc, pInitialData, ppTexture3D ? &texture : nullptr, pDesc1);
    if (ppTexture3D) *ppTexture3D = static_cast<ID3D11Texture3D1*>(texture);
    return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateRasterizerState2(
    const D3D11_RASTERIZER_DESC2 *pRasterizerDesc, ID3D11RasterizerState2 **ppRasterizerState)
{
    return mExtendedDevice3
        ? mExtendedDevice3->CreateRasterizerState2(pRasterizerDesc, ppRasterizerState)
        : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateShaderResourceView1(
    ID3D11Resource *pResource,
    const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc1,
    ID3D11ShaderResourceView1 **ppSRView1)
{
    return mExtendedDevice3
        ? mExtendedDevice3->CreateShaderResourceView1(pResource, pDesc1, ppSRView1)
        : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateUnorderedAccessView1(
    ID3D11Resource *pResource,
    const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc1,
    ID3D11UnorderedAccessView1 **ppUAView1)
{
    if (!mExtendedDevice3) return E_NOINTERFACE;
    if (pDesc1) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC1 desc = *pDesc1;
        override_buffer_uav_desc(pResource, &desc);
        return mExtendedDevice3->CreateUnorderedAccessView1(pResource, &desc, ppUAView1);
    }
    return mExtendedDevice3->CreateUnorderedAccessView1(pResource, pDesc1, ppUAView1);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateRenderTargetView1(
    ID3D11Resource *pResource,
    const D3D11_RENDER_TARGET_VIEW_DESC1 *pDesc1,
    ID3D11RenderTargetView1 **ppRTView1)
{
    return mExtendedDevice3
        ? mExtendedDevice3->CreateRenderTargetView1(pResource, pDesc1, ppRTView1)
        : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateQuery1(
    const D3D11_QUERY_DESC1 *pQueryDesc1, ID3D11Query1 **ppQuery1)
{
    return mExtendedDevice3
        ? mExtendedDevice3->CreateQuery1(pQueryDesc1, ppQuery1)
        : E_NOINTERFACE;
}

void STDMETHODCALLTYPE HackerDevice::GetImmediateContext3(ID3D11DeviceContext3 **ppImmediateContext)
{
    if (!ppImmediateContext) return;
    *ppImmediateContext = nullptr;
    ID3D11DeviceContext* context = nullptr;
    GetImmediateContext(&context);
    if (context) {
        context->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
        context->Release();
    }
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDeferredContext3(UINT ContextFlags, ID3D11DeviceContext3 **ppDeferredContext)
{
    if (!mExtendedDevice3) {
        if (ppDeferredContext) *ppDeferredContext = nullptr;
        return E_NOINTERFACE;
    }
    if (!ppDeferredContext)
        return mExtendedDevice3->CreateDeferredContext3(ContextFlags, nullptr);
    *ppDeferredContext = nullptr;
    ID3D11DeviceContext3* context = nullptr;
    HRESULT hr = mExtendedDevice3->CreateDeferredContext3(ContextFlags, &context);
    if (FAILED(hr) || !context) return hr;
    auto* wrapped = HackerContextFactory(mRealOrigDevice1, context);
    if (!wrapped) {
        *ppDeferredContext = context;
        return hr;
    }
    wrapped->SetHackerDevice(this);
    wrapped->Bind3DMigotoResources();
    if (G->enable_hooks & EnableHooks::DEFERRED_CONTEXTS) {
        wrapped->HookContext();
        *ppDeferredContext = context;
    } else {
        *ppDeferredContext = wrapped;
    }
    return hr;
}

void STDMETHODCALLTYPE HackerDevice::WriteToSubresource(
    ID3D11Resource *pDstResource, UINT DstSubresource, const D3D11_BOX *pDstBox,
    const void *pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch)
{
    if (mExtendedDevice3)
        mExtendedDevice3->WriteToSubresource(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
}

void STDMETHODCALLTYPE HackerDevice::ReadFromSubresource(
    void *pDstData, UINT DstRowPitch, UINT DstDepthPitch,
    ID3D11Resource *pSrcResource, UINT SrcSubresource, const D3D11_BOX *pSrcBox)
{
    if (mExtendedDevice3)
        mExtendedDevice3->ReadFromSubresource(pDstData, DstRowPitch, DstDepthPitch, pSrcResource, SrcSubresource, pSrcBox);
}

HRESULT STDMETHODCALLTYPE HackerDevice::RegisterDeviceRemovedEvent(HANDLE hEvent, DWORD *pdwCookie)
{
    return mExtendedDevice4
        ? mExtendedDevice4->RegisterDeviceRemovedEvent(hEvent, pdwCookie)
        : E_NOINTERFACE;
}

void STDMETHODCALLTYPE HackerDevice::UnregisterDeviceRemoved(DWORD dwCookie)
{
    if (mExtendedDevice4)
        mExtendedDevice4->UnregisterDeviceRemoved(dwCookie);
}

HRESULT STDMETHODCALLTYPE HackerDevice::OpenSharedFence(HANDLE hFence, REFIID ReturnedInterface, void **ppFence)
{
    return mExtendedDevice5
        ? mExtendedDevice5->OpenSharedFence(hFence, ReturnedInterface, ppFence)
        : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateFence(UINT64 InitialValue, D3D11_FENCE_FLAG Flags, REFIID ReturnedInterface, void **ppFence)
{
    return mExtendedDevice5
        ? mExtendedDevice5->CreateFence(InitialValue, Flags, ReturnedInterface, ppFence)
        : E_NOINTERFACE;
}

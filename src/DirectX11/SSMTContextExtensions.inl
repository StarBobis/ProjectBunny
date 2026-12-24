// Trailing COM methods forward extended D3D11.2-11.4 capabilities while
// inherited Draw and binding methods stay on HackerContext.

HRESULT STDMETHODCALLTYPE HackerContext::UpdateTileMappings(
    ID3D11Resource *pTiledResource, UINT NumTiledResourceRegions,
    const D3D11_TILED_RESOURCE_COORDINATE *pTiledResourceRegionStartCoordinates,
    const D3D11_TILE_REGION_SIZE *pTiledResourceRegionSizes,
    ID3D11Buffer *pTilePool, UINT NumRanges, const UINT *pRangeFlags,
    const UINT *pTilePoolStartOffsets, const UINT *pRangeTileCounts, UINT Flags)
{
    return mExtendedContext2
        ? mExtendedContext2->UpdateTileMappings(
            pTiledResource, NumTiledResourceRegions,
            pTiledResourceRegionStartCoordinates, pTiledResourceRegionSizes,
            pTilePool, NumRanges, pRangeFlags,
            pTilePoolStartOffsets, pRangeTileCounts, Flags)
        : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE HackerContext::CopyTileMappings(
    ID3D11Resource *pDestTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE *pDestRegionStartCoordinate,
    ID3D11Resource *pSourceTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE *pSourceRegionStartCoordinate,
    const D3D11_TILE_REGION_SIZE *pTileRegionSize, UINT Flags)
{
    return mExtendedContext2
        ? mExtendedContext2->CopyTileMappings(
            pDestTiledResource, pDestRegionStartCoordinate,
            pSourceTiledResource, pSourceRegionStartCoordinate,
            pTileRegionSize, Flags)
        : E_NOINTERFACE;
}

void STDMETHODCALLTYPE HackerContext::CopyTiles(
    ID3D11Resource *pTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE *pTileRegionStartCoordinate,
    const D3D11_TILE_REGION_SIZE *pTileRegionSize,
    ID3D11Buffer *pBuffer, UINT64 BufferStartOffsetInBytes, UINT Flags)
{
    if (mExtendedContext2)
        mExtendedContext2->CopyTiles(
            pTiledResource, pTileRegionStartCoordinate, pTileRegionSize,
            pBuffer, BufferStartOffsetInBytes, Flags);
}

void STDMETHODCALLTYPE HackerContext::UpdateTiles(
    ID3D11Resource *pDestTiledResource,
    const D3D11_TILED_RESOURCE_COORDINATE *pDestTileRegionStartCoordinate,
    const D3D11_TILE_REGION_SIZE *pDestTileRegionSize,
    const void *pSourceTileData, UINT Flags)
{
    if (mExtendedContext2)
        mExtendedContext2->UpdateTiles(
            pDestTiledResource, pDestTileRegionStartCoordinate, pDestTileRegionSize,
            pSourceTileData, Flags);
}

HRESULT STDMETHODCALLTYPE HackerContext::ResizeTilePool(ID3D11Buffer *pTilePool, UINT64 NewSizeInBytes)
{
    return mExtendedContext2
        ? mExtendedContext2->ResizeTilePool(pTilePool, NewSizeInBytes)
        : E_NOINTERFACE;
}

void STDMETHODCALLTYPE HackerContext::TiledResourceBarrier(
    ID3D11DeviceChild *pTiledResourceOrViewAccessBeforeBarrier,
    ID3D11DeviceChild *pTiledResourceOrViewAccessAfterBarrier)
{
    if (mExtendedContext2)
        mExtendedContext2->TiledResourceBarrier(
            pTiledResourceOrViewAccessBeforeBarrier, pTiledResourceOrViewAccessAfterBarrier);
}

BOOL STDMETHODCALLTYPE HackerContext::IsAnnotationEnabled(void)
{
    return mExtendedContext2 ? mExtendedContext2->IsAnnotationEnabled() : FALSE;
}

void STDMETHODCALLTYPE HackerContext::SetMarkerInt(LPCWSTR pLabel, INT Data)
{
    if (mExtendedContext2)
        mExtendedContext2->SetMarkerInt(pLabel, Data);
}

void STDMETHODCALLTYPE HackerContext::BeginEventInt(LPCWSTR pLabel, INT Data)
{
    if (mExtendedContext2)
        mExtendedContext2->BeginEventInt(pLabel, Data);
}

void STDMETHODCALLTYPE HackerContext::EndEvent(void)
{
    if (mExtendedContext2)
        mExtendedContext2->EndEvent();
}

void STDMETHODCALLTYPE HackerContext::Flush1(D3D11_CONTEXT_TYPE ContextType, HANDLE hEvent)
{
    if (mExtendedContext3)
        mExtendedContext3->Flush1(ContextType, hEvent);
}

void STDMETHODCALLTYPE HackerContext::SetHardwareProtectionState(BOOL HwProtectionEnable)
{
    if (mExtendedContext3)
        mExtendedContext3->SetHardwareProtectionState(HwProtectionEnable);
}

void STDMETHODCALLTYPE HackerContext::GetHardwareProtectionState(BOOL *pHwProtectionEnable)
{
    if (mExtendedContext3)
        mExtendedContext3->GetHardwareProtectionState(pHwProtectionEnable);
}

HRESULT STDMETHODCALLTYPE HackerContext::Signal(ID3D11Fence *pFence, UINT64 Value)
{
    return mExtendedContext4 ? mExtendedContext4->Signal(pFence, Value) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE HackerContext::Wait(ID3D11Fence *pFence, UINT64 Value)
{
    return mExtendedContext4 ? mExtendedContext4->Wait(pFence, Value) : E_NOINTERFACE;
}

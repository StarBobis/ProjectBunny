#pragma once

#include <dxgi1_5.h>
#include <memory>

#include "HackerDevice.h"
#include "HackerContext.h"
#include "Overlay.h"


// Forward references required because of circular references from the
// other 'Hacker' objects.

class HackerDevice;
class HackerContext;
class Overlay;
struct SSMTFrameActionTarget;
struct SSMTFrameActionGroup;


void InstallSetWindowPosHook();

// -----------------------------------------------------------------------------
class HackerSwapChain : public IDXGISwapChain4
{
protected:
	IDXGISwapChain1 *mOrigSwapChain1;
	std::shared_ptr<SSMTFrameActionGroup> mFrameActionGroup;
	std::shared_ptr<SSMTFrameActionTarget> mFrameActionTarget;
	HackerDevice *mHackerDevice;
	HackerContext *mHackerContext;

public:
	HackerSwapChain(IDXGISwapChain1 *pSwapChain, HackerDevice *pDevice, HackerContext *pContext);
	virtual ~HackerSwapChain();
	
	IDXGISwapChain1* GetOrigSwapChain1();
	void DrawFrameOverlay();
	void RegisterFrameActionOwner(bool device_was_wrapped);
	Overlay *mOverlay;


	/** IUnknown **/

	HRESULT STDMETHODCALLTYPE QueryInterface(
		/* [in] */ REFIID riid,
		/* [iid_is][out] */ _COM_Outptr_ void __RPC_FAR *__RPC_FAR *ppvObject);

	ULONG STDMETHODCALLTYPE AddRef(void);

	ULONG STDMETHODCALLTYPE Release(void);


	/** IDXGIObject **/

	HRESULT STDMETHODCALLTYPE SetPrivateData(
		/* [annotation][in] */
		_In_  REFGUID Name,
		/* [in] */ UINT DataSize,
		/* [annotation][in] */
		_In_reads_bytes_(DataSize)  const void *pData);

	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(
		/* [annotation][in] */
		_In_  REFGUID Name,
		/* [annotation][in] */
		_In_  const IUnknown *pUnknown);

	HRESULT STDMETHODCALLTYPE GetPrivateData(
		/* [annotation][in] */
		_In_  REFGUID Name,
		/* [annotation][out][in] */
		_Inout_  UINT *pDataSize,
		/* [annotation][out] */
		_Out_writes_bytes_(*pDataSize)  void *pData);

	HRESULT STDMETHODCALLTYPE GetParent(
		/* [annotation][in] */
		_In_  REFIID riid,
		/* [annotation][retval][out] */
		_Out_  void **ppParent);


	/** IDXGIDeviceSubObject **/

	HRESULT STDMETHODCALLTYPE GetDevice(
		/* [annotation][in] */
		_In_  REFIID riid,
		/* [annotation][retval][out] */
		_Out_  void **ppDevice);


	/** IDXGISwapChain **/

	HRESULT STDMETHODCALLTYPE Present(
		/* [in] */ UINT SyncInterval,
		/* [in] */ UINT Flags);

	HRESULT STDMETHODCALLTYPE GetBuffer(
		/* [in] */ UINT Buffer,
		/* [annotation][in] */
		_In_  REFIID riid,
		/* [annotation][out][in] */
		_Out_  void **ppSurface);

	HRESULT STDMETHODCALLTYPE SetFullscreenState(
		/* [in] */ BOOL Fullscreen,
		/* [annotation][in] */
		_In_opt_  IDXGIOutput *pTarget);

	HRESULT STDMETHODCALLTYPE GetFullscreenState(
		/* [annotation][out] */
		_Out_opt_  BOOL *pFullscreen,
		/* [annotation][out] */
		_Out_opt_  IDXGIOutput **ppTarget);

	HRESULT STDMETHODCALLTYPE GetDesc(
		/* [annotation][out] */
		_Out_  DXGI_SWAP_CHAIN_DESC *pDesc);

	HRESULT STDMETHODCALLTYPE ResizeBuffers(
		/* [in] */ UINT BufferCount,
		/* [in] */ UINT Width,
		/* [in] */ UINT Height,
		/* [in] */ DXGI_FORMAT NewFormat,
		/* [in] */ UINT SwapChainFlags);

	HRESULT STDMETHODCALLTYPE ResizeTarget(
		/* [annotation][in] */
		_In_  const DXGI_MODE_DESC *pNewTargetParameters);

	HRESULT STDMETHODCALLTYPE GetContainingOutput(
		/* [annotation][out] */
		_Out_  IDXGIOutput **ppOutput);

	HRESULT STDMETHODCALLTYPE GetFrameStatistics(
		/* [annotation][out] */
		_Out_  DXGI_FRAME_STATISTICS *pStats);

	HRESULT STDMETHODCALLTYPE GetLastPresentCount(
		/* [annotation][out] */
		_Out_  UINT *pLastPresentCount);
        

	/** IDXGISwapChain1 **/

	HRESULT STDMETHODCALLTYPE GetDesc1(
		/* [annotation][out] */
		_Out_  DXGI_SWAP_CHAIN_DESC1 *pDesc);

	HRESULT STDMETHODCALLTYPE GetFullscreenDesc(
		/* [annotation][out] */
		_Out_  DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc);

	HRESULT STDMETHODCALLTYPE GetHwnd(
		/* [annotation][out] */
		_Out_  HWND *pHwnd);

	HRESULT STDMETHODCALLTYPE GetCoreWindow(
		/* [annotation][in] */
		_In_  REFIID refiid,
		/* [annotation][out] */
		_Out_  void **ppUnk);

	HRESULT STDMETHODCALLTYPE Present1(
		/* [in] */ UINT SyncInterval,
		/* [in] */ UINT PresentFlags,
		/* [annotation][in] */
		_In_  const DXGI_PRESENT_PARAMETERS *pPresentParameters);

	BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported(void);

	HRESULT STDMETHODCALLTYPE GetRestrictToOutput(
		/* [annotation][out] */
		_Out_  IDXGIOutput **ppRestrictToOutput);

	HRESULT STDMETHODCALLTYPE SetBackgroundColor(
		/* [annotation][in] */
		_In_  const DXGI_RGBA *pColor);

	HRESULT STDMETHODCALLTYPE GetBackgroundColor(
		/* [annotation][out] */
		_Out_  DXGI_RGBA *pColor);

	HRESULT STDMETHODCALLTYPE SetRotation(
		/* [annotation][in] */
		_In_  DXGI_MODE_ROTATION Rotation);

	HRESULT STDMETHODCALLTYPE GetRotation(
		/* [annotation][out] */
		_Out_  DXGI_MODE_ROTATION *pRotation);

	/** IDXGISwapChain2 **/
	HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override;
	HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *width, UINT *height) override;
	HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override;
	HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *latency) override;
	HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
	HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override;
	HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override;

	/** IDXGISwapChain3 **/
	UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
	HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE colorSpace, UINT *support) override;
	HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE colorSpace) override;
	HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format,
		UINT flags, const UINT *nodeMasks, IUnknown *const *queues) override;

	/** IDXGISwapChain4 **/
	HRESULT STDMETHODCALLTYPE SetHDRMetaData(
		_In_ DXGI_HDR_METADATA_TYPE Type,
		_In_ UINT Size,
		_In_reads_opt_(Size) void *pMetaData) override;
};


// -----------------------------------------------------------------------------

class HackerUpscalingSwapChain : public HackerSwapChain
{
private:
	IDXGISwapChain1 *mFakeSwapChain1;
	ID3D11Texture2D *mFakeBackBuffer;

	UINT mWidth;
	UINT mHeight;

public:
	HackerUpscalingSwapChain(IDXGISwapChain1 *pSwapChain, HackerDevice *pHackerDevice, HackerContext *pHackerContext,
		IDXGISwapChain1 *pFakeSwapChain1, ID3D11Texture2D *pFakeBackBuffer,
		UINT newWidth, UINT newHeight);
	~HackerUpscalingSwapChain() override;

	// Creates the fake backing resource before the upscaling wrapper exists.
	// On success exactly one of *ppFakeSwapChain1 / *ppFakeBackBuffer is
	// non-null (mode 1 / mode 0 respectively).  On failure both are null and
	// the caller must fall back to a plain HackerSwapChain instead of handing
	// a half-initialised upscaling object to the game.  Public because
	// wrap_swap_chain() is a free function.
	static HRESULT CreateFakeSwapChain(IDXGISwapChain1 *pOrigSwapChain,
		HackerDevice *pHackerDevice, DXGI_SWAP_CHAIN_DESC *pFakeSwapChainDesc,
		IDXGISwapChain1 **ppFakeSwapChain1, ID3D11Texture2D **ppFakeBackBuffer);

	STDMETHOD(GetBuffer)(THIS_
		/* [in] */ UINT Buffer,
		/* [annotation][in] */
		_In_  REFIID riid,
		/* [annotation][out][in] */
		_Out_  void **ppSurface);

	STDMETHOD(SetFullscreenState)(THIS_
		/* [in] */ BOOL Fullscreen,
		/* [annotation][in] */
		_In_opt_  IDXGIOutput *pTarget);

	STDMETHOD(GetDesc)(THIS_
		/* [annotation][out] */
		_Out_  DXGI_SWAP_CHAIN_DESC *pDesc);

	STDMETHOD(ResizeBuffers)(THIS_
		/* [in] */ UINT BufferCount,
		/* [in] */ UINT Width,
		/* [in] */ UINT Height,
		/* [in] */ DXGI_FORMAT NewFormat,
		/* [in] */ UINT SwapChainFlags);

	STDMETHOD(ResizeTarget)(THIS_
		/* [annotation][in] */
		_In_  const DXGI_MODE_DESC *pNewTargetParameters);

};

void ForceDisplayMode(DXGI_MODE_DESC *BufferDesc);

// This Overlay class is to encapsulate all the on-screen drawing code,
// including creating and using the DirectXTK code.

#include "Overlay.h"
#include "SSMTOverlayText.h"

#include <DirectXColors.h>
//#include <StrSafe.h>

#include "SimpleMath.h"
#include "SpriteBatch.h"

#include "log.h"
#include "version.h"
#include "D3D11Wrapper.h"
#include "DX11ResourceIds.h"
#include "Globals.h"
#include "profiling.h"

#include "HackerDevice.h"
#include "HackerContext.h"

#include <algorithm>
#include <stdexcept>
#include <atomic>
#include <string_view>

#define MAX_SIMULTANEOUS_NOTICES 10

static std::atomic_bool has_notice{false};
static unsigned notice_cleared_frame = 0;

static class Notices
{
public:
	std::vector<OverlayNotice> notices[NUM_LOG_LEVELS];
	CRITICAL_SECTION lock;

	Notices()
	{
		InitializeCriticalSectionPretty(&lock);
	}

	~Notices()
	{
		DeleteCriticalSection(&lock);
	}
} notices;

struct LogLevelParams {
	DirectX::XMVECTORF32 colour;
	DWORD duration;
	bool hide_in_release;
	std::unique_ptr<OverlayTextFont> Overlay::*font;
};

struct LogLevelParams log_levels[] = {
	{ DirectX::Colors::Red,       20000, false, &Overlay::mFontNotifications }, // DIRE
	{ DirectX::Colors::OrangeRed, 10000, false, &Overlay::mFontNotifications }, // WARNING
	{ DirectX::Colors::OrangeRed, 10000, false, &Overlay::mFontProfiling     }, // WARNING_MONOSPACE
	{ DirectX::Colors::Orange,     5000, false, &Overlay::mFontNotifications }, // NOTICE
	{ DirectX::Colors::LimeGreen,  2000, false, &Overlay::mFontNotifications }, // INFO
};

// Side note: Not really stoked with C++ string handling.  There are like 4 or
// 5 different ways to do things, all partly compatible, none a clear winner in
// terms of simplicity and clarity.  Generally speaking we'd want to use C++
// wstring and string, but there are no good output formatters.  Maybe the 
// newer iostream based pieces, but we'd still need to convert.
//
// The philosophy here and in other files, is to use whatever the API that we
// are using wants.  In this case it's a wchar_t* for DrawString, so we'll not
// do a lot of conversions and different formats, we'll just use wchar_t and its
// formatters.
//
// In particular, we also want to avoid 5 different libraries for string handling,
// Microsoft has way too many variants.  We'll use the regular C library from
// the standard c runtime, but use the _s safe versions.

// Max expected on-screen string size, used for buffer safe calls.
const int maxstring = 1024;


Overlay::Overlay(HackerDevice *pDevice, HackerContext *pContext, IDXGISwapChain *pSwapChain)
{
	LogInfo("Overlay::Overlay created for %p\n", pSwapChain);
	LogInfo("  on HackerDevice: %p, HackerContext: %p\n", pDevice, pContext);

	// Drawing environment for this swap chain. This is the game environment.
	// These should specifically avoid Hacker* objects, to avoid object
	// callbacks or other problems. We just want to draw here, nothing tricky.
	mHackerDevice = pDevice;
	mHackerContext = pContext;
	mOrigSwapChain = pSwapChain;

	// Must use trampoline context to prevent 3DMigoto hunting its own overlay:
	mOrigDevice = mHackerDevice->GetPassThroughOrigDevice1();
	mOrigContext = pContext->GetPassThroughOrigContext1();

	// We are actively using the Device and Context, so we need to make
	// sure they do not get Released without us.  This happened in FFXIV.
	//
	// We do not hold a reference on the swap chain, as that would prevent
	// the swap chain from being released until the overlay is deleted, but
	// the overlay will not be deleted until the swap chain is released,
	// and since the overlay also holds references to the device and
	// context this would prevent everything from being released. So long
	// as the overlay exists we know the swap chain hasn't been released
	// yet, so this is safe.
	//
	// Alternatively, we could forgo holding pointers to these at all,
	// since we can always get access to the device and immediate context
	// via SwapChain->GetParent(ID3D11Device) and GetImmediateContext(),
	// but that would mean extra calls in a fast path.
	//
	// Note that the swap chain itself also holds references to these two
	// now, so this is technically unecessary, but since the overlay code
	// still accesses these it is more safer to leave this in place (more
	// resistant to code changes in the swap chain breaking this).

	mFont = std::make_unique<OverlayTextFont>(mOrigDevice, L"Consolas", 40.0f, true);
	mFontNotifications = std::make_unique<OverlayTextFont>(mOrigDevice, L"Microsoft YaHei UI", 18.0f);
	mFontProfiling = std::make_unique<OverlayTextFont>(mOrigDevice, L"Consolas", 14.0f);
	const HRSRC fontResource = FindResourceW(migoto_handle, MAKEINTRESOURCEW(IDR_COURIERSMALL), MAKEINTRESOURCEW(SPRITEFONT));
	if (fontResource) {
		const auto* fontData = static_cast<const uint8_t*>(LockResource(LoadResource(migoto_handle, fontResource)));
		if (fontData) {
			try {
				mSummaryAtlas = std::make_unique<DirectX::SpriteFont>(mOrigDevice, fontData,
					SizeofResource(migoto_handle, fontResource));
				mSummaryAtlas->SetDefaultCharacter(L'?');
			} catch (const std::exception& error) {
				mSummaryAtlas.reset();
				LogInfo("Performance summary font load failed: %s\n", error.what());
			}
		}
	}

	mSpriteBatch.reset(new DirectX::SpriteBatch(mOrigContext));

	// For dark background behind notification text, following
	// https://github.com/Microsoft/DirectXTK/wiki/Simple-rendering
	mStates.reset(new DirectX::CommonStates(mOrigDevice));
	mEffect.reset(new DirectX::BasicEffect(mOrigDevice));

	void const *shaderByteCode;
	size_t byteCodeLength;

	mEffect->SetVertexColorEnabled(true);
	mEffect->GetVertexShaderBytecode(&shaderByteCode, &byteCodeLength);

	HRESULT hr = mOrigDevice->CreateInputLayout(DirectX::VertexPositionColor::InputElements,
			DirectX::VertexPositionColor::InputElementCount,
			shaderByteCode, byteCodeLength,
			mInputLayout.ReleaseAndGetAddressOf());
	if (FAILED(hr))
		throw std::runtime_error("CreateInputLayout failed");

	mPrimitiveBatch.reset(new DirectX::PrimitiveBatch<DirectX::VertexPositionColor>(mOrigContext));
	mHackerDevice->AddRef();
	mHackerContext->AddRef();
}

Overlay::~Overlay()
{
	LogInfo("Overlay::~Overlay deleted for SwapChain %p\n", mOrigSwapChain);
	// We Release the same interface we called AddRef on, and we use the
	// Hacker interfaces to make sure that our cleanup code is run if this
	// is the last reference.
	mFont.reset(); mFontNotifications.reset(); mFontProfiling.reset();
	mSummaryAtlas.reset();
	mPrimitiveBatch.reset(); mEffect.reset(); mStates.reset(); mSpriteBatch.reset();
	mInputLayout.Reset();
	mHackerContext->Release();
	mHackerDevice->Release();
}


// -----------------------------------------------------------------------------

using namespace DirectX::SimpleMath;

// Expected to be called at DXGI::Present() to be the last thing drawn.

// Notes:
	//1) Active PS location(probably x / N format)
	//2) Active VS location(x / N format)
	//3) Error state of reload(syntax errors go red or something)
	//4) Duplicate Mark(maybe yellow text for location, red if Decompile failed)

	//Maybe:
	//5) Other state, like show_original active.
	//6) Active toggle override.


// We need to save off everything that DirectTK will clobber and
// restore it before returning to the application. This is necessary
// to prevent rendering issues in some games like The Long Dark, and
// helps avoid introducing pipeline errors in other games like The
// Witcher 3.
// Only saving and restoring the first RenderTarget, as the only one
// we change for drawing overlay.

void Overlay::SaveState()
{
	memset(&state, 0, sizeof(state));

	save_om_state(mOrigContext, &state.om_state);
	state.RSNumViewPorts = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	mOrigContext->RSGetViewports(&state.RSNumViewPorts, state.pViewPorts);

	mOrigContext->OMGetBlendState(&state.pBlendState, state.BlendFactor, &state.SampleMask);
	mOrigContext->OMGetDepthStencilState(&state.pDepthStencilState, &state.StencilRef);
	mOrigContext->RSGetState(&state.pRasterizerState);
	mOrigContext->PSGetSamplers(0, 1, state.samplers);
	mOrigContext->IAGetPrimitiveTopology(&state.topology);
	mOrigContext->IAGetInputLayout(&state.pInputLayout);
	mOrigContext->VSGetShader(&state.pVertexShader, state.pVSClassInstances, &state.VSNumClassInstances);
	mOrigContext->PSGetShader(&state.pPixelShader, state.pPSClassInstances, &state.PSNumClassInstances);
	mOrigContext->IAGetVertexBuffers(0, 1, state.pVertexBuffers, state.Strides, state.Offsets);
	mOrigContext->IAGetIndexBuffer(&state.IndexBuffer, &state.Format, &state.Offset);
	mOrigContext->VSGetConstantBuffers(0, 1, state.pVSConstantBuffers);
	mOrigContext->PSGetConstantBuffers(0, 1, state.pPSConstantBuffers);
	mOrigContext->PSGetShaderResources(0, 1, state.pShaderResourceViews);
}

void Overlay::RestoreState()
{
	unsigned i;

	restore_om_state(mOrigContext, &state.om_state);

	mOrigContext->RSSetViewports(state.RSNumViewPorts, state.pViewPorts);

	mOrigContext->OMSetBlendState(state.pBlendState, state.BlendFactor, state.SampleMask);
	if (state.pBlendState)
		state.pBlendState->Release();

	mOrigContext->OMSetDepthStencilState(state.pDepthStencilState, state.StencilRef);
	if (state.pDepthStencilState)
		state.pDepthStencilState->Release();

	mOrigContext->RSSetState(state.pRasterizerState);
	if (state.pRasterizerState)
		state.pRasterizerState->Release();

	mOrigContext->PSSetSamplers(0, 1, state.samplers);
	if (state.samplers[0])
		state.samplers[0]->Release();

	mOrigContext->IASetPrimitiveTopology(state.topology);

	mOrigContext->IASetInputLayout(state.pInputLayout);
	if (state.pInputLayout)
		state.pInputLayout->Release();

	mOrigContext->VSSetShader(state.pVertexShader, state.pVSClassInstances, state.VSNumClassInstances);
	if (state.pVertexShader)
		state.pVertexShader->Release();
	for (i = 0; i < state.VSNumClassInstances; i++)
		state.pVSClassInstances[i]->Release();

	mOrigContext->PSSetShader(state.pPixelShader, state.pPSClassInstances, state.PSNumClassInstances);
	if (state.pPixelShader)
		state.pPixelShader->Release();
	for (i = 0; i < state.PSNumClassInstances; i++)
		state.pPSClassInstances[i]->Release();

	mOrigContext->IASetVertexBuffers(0, 1, state.pVertexBuffers, state.Strides, state.Offsets);
	if (state.pVertexBuffers[0])
		state.pVertexBuffers[0]->Release();

	mOrigContext->IASetIndexBuffer(state.IndexBuffer, state.Format, state.Offset);
	if (state.IndexBuffer)
		state.IndexBuffer->Release();

	mOrigContext->VSSetConstantBuffers(0, 1, state.pVSConstantBuffers);
	if (state.pVSConstantBuffers[0])
		state.pVSConstantBuffers[0]->Release();

	mOrigContext->PSSetConstantBuffers(0, 1, state.pPSConstantBuffers);
	if (state.pPSConstantBuffers[0])
		state.pPSConstantBuffers[0]->Release();

	mOrigContext->PSSetShaderResources(0, 1, state.pShaderResourceViews);
	if (state.pShaderResourceViews[0])
		state.pShaderResourceViews[0]->Release();
}

#ifdef NTDDI_WIN10
#include <d3d11on12.h>
#include <dxgi1_4.h>
static ID3D11Texture2D* get_11on12_backbuffer(ID3D11Device *mOrigDevice, IDXGISwapChain *mOrigSwapChain)
{
	ID3D12Resource *d3d12_bb = NULL;
	ID3D11Texture2D *d3d11_bb = NULL;
	ID3D11On12Device *d3d11on12_dev = NULL;
	IDXGISwapChain3 *swap_chain_3 = NULL;
	D3D11_RESOURCE_FLAGS flags = { D3D11_BIND_RENDER_TARGET };
	UINT bb_idx;
	HRESULT hr;

	if (FAILED(mOrigDevice->QueryInterface(IID_ID3D11On12Device, (void**)&d3d11on12_dev)))
		return NULL;
	LogDebug("  ID3D11On12Device: %p\n", d3d11on12_dev);

	// In D3D12 we need to make sure we are writing to the correct back
	// buffer for the current frame, and failing to do this will lead to a
	// DXGI_ERROR_ACCESS_DENIED. This differs from DX11 where index 0
	// always points to the current back buffer. We need the SwapChain3
	// interface to determine which back buffer is currently active:
	if (FAILED(mOrigSwapChain->QueryInterface(IID_IDXGISwapChain3, (void**)&swap_chain_3)))
		goto out;
	bb_idx = swap_chain_3->GetCurrentBackBufferIndex();
	LogDebug("  Current Back Buffer Index: %i\n", bb_idx);

	if (FAILED(mOrigSwapChain->GetBuffer(bb_idx, IID_ID3D12Resource, (void**)&d3d12_bb)))
		goto out;
	LogDebug("  ID3D12Resource: %p\n", d3d12_bb);

	// At the moment I'm creating a wrapped resource every frame, though
	// the 11on12 sample code does this once for every back buffer index
	// and uses AcquireWrappedResources() instead each frame. The sample
	// code also doesn't cope with resizing swap chains on alt+enter, so
	// I'm not at all confident that following it to the letter would work.
	// We know holding a reference to a back buffer will prevent alt+enter
	// from working - maybe Acquire gets around that, but I don't trust it.
	//
	// I'm specifying RT -> PRESENT state transitions here, which follows
	// the 11to12 sample code, but I don't think this is strictly correct -
	// surely the game should have already transitioned the back buffer to
	// the PRESENT state before calling Present(), in which case shouldn't
	// our in state be PRESENT, not RT? However, while both cases seem to
	// work just fine, in Fifa 2018 the debug layer seems to indicate both
	// are wrong - RT->PRESENT says the barrier doesn't match the current
	// resource state of RT, and PRESENT->PRESENT says it doesn't match the
	// previous barrier transitioning it to RT.
	//
	// ... I don't even ...
	//
	// ... What? ...
	//
	// ... That doesn't make sense!!! Maybe they have a game bug and left
	// it as RT by mistake, but that still doesn't make sense!!! I'm either
	// misinterpreting one of the debug messages or I'm missing something.
	//
	// AFAICT there's no way to query the current "state" to answer this
	// correctly, because despite the name there is actually no "state"
	// anywhere outside of the debug layer. D3D11 tracked this stuff and
	// automatically submitted the correct memory barrier type to the GPU,
	// but DX12 saves some CPU cycles and doesn't track anything, leaving
	// it up to the application to know which barrier to use, and the
	// "state transition" is really just a way to assist an inexperienced
	// developer in choosing the right one (that's actually kind of clever
	// - memory barriers are really easy to mess up and not realise) - so,
	// this isn't a state transition at all, it's a memory barrier.
	//
	// Okay, so it's a memory barrier - knowing that, what would be the
	// safest thing to do? Well, if the game already transitioned to
	// PRESENT, then they already did a memory barrier of their own, and so
	// long as we do another after we finish writing to the back buffer it
	// should be fine, and shouldn't matter if we start writing to it now
	// without another barrier to transition it back to RT. If the game
	// didn't transition it to PRESENT, and the last barrier they did left
	// it as RT, then (they have a bug) it won't matter if we start writing
	// to it immediately as is, but we should still do a memory barrier
	// once we are finished. Ok, either way I don't think it actually
	// matters unless they have done something very weird and we need a
	// different barrier altogether, or I haven't considered some subtlty -
	// let's go with RT->PRESENT for now and see how it goes in practice:
	hr = d3d11on12_dev->CreateWrappedResource(d3d12_bb, &flags,
			D3D12_RESOURCE_STATE_RENDER_TARGET, /* in "state" */
			D3D12_RESOURCE_STATE_PRESENT, /* out "state" */
			IID_ID3D11Texture2D, (void**)&d3d11_bb);
	LogDebug("  ID3D11Texture2D: %p, result: 0x%x\n", d3d11_bb, hr);

out:
	if (d3d12_bb)
		d3d12_bb->Release();
	if (swap_chain_3)
		swap_chain_3->Release();
	if (d3d11on12_dev)
		d3d11on12_dev->Release();

	return d3d11_bb;
}

static void flush_d3d11on12(ID3D11Device *mOrigDevice, ID3D11DeviceContext *mOrigContext)
{
	ID3D11On12Device *d3d11on12_dev = NULL;

	if (FAILED(mOrigDevice->QueryInterface(IID_ID3D11On12Device, (void**)&d3d11on12_dev)))
		return;

	// We need to tell 11on12 to release the resources it is wrapping,
	// otherwise it will still hold a reference to the back buffer which
	// will prevent alt+enter from working. This should also transition the
	// D3D12 resource state from RENDER_TARGET to PRESENT. We haven't
	// bothered keeping our own reference to the back buffer, so just have
	// it release all of them - that should be fine unless the game or
	// another overlay is also using 11on12 and for some reason did not
	// release a resource and isn't expecting to have to re-acquire it:
	d3d11on12_dev->ReleaseWrappedResources(NULL, 0);
	d3d11on12_dev->Release();

	// D3D11 Immediate context must be flushed before any further D3D12
	// work can be performed. This should be done as late as possible to
	// ensure no commands are queued up, and in particular needs to be done
	// after we have released any references to the back buffer, including
	// unbinding it from the pipeline, and after ReleaseWrappedResources(),
	// since all the releases can be delayed:
	mOrigContext->Flush();
}

#else

static ID3D11Texture2D* get_11on12_backbuffer(ID3D11Device *mOrigDevice, IDXGISwapChain *mOrigSwapChain)
{
	return NULL;
}

static void flush_d3d11on12(ID3D11Device *mOrigDevice, ID3D11DeviceContext *mOrigContext)
{
}

#endif

// We can't trust the game to have a proper drawing environment for DirectXTK.
//
// For two games we know of (Batman Arkham Knight and Project Cars) we were not
// getting an overlay, because apparently the rendertarget was left in an odd
// state.  This adds an init to be certain that the rendertarget is the backbuffer
// so that the overlay is drawn. 

HRESULT Overlay::InitDrawState()
{
	HRESULT hr;

	ID3D11Texture2D *pBackBuffer;
	hr = mOrigSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (LPVOID*)&pBackBuffer);
	if (FAILED(hr)) {
		// The back buffer doesn't support the D3D11 Texture2D
		// interface. Maybe this is DX12 - if we have been built with
		// the Win 10 SDK we can handle that via 11On12:
		pBackBuffer = get_11on12_backbuffer(mOrigDevice, mOrigSwapChain);
		if (!pBackBuffer)
			return hr;
	}

	// By doing this every frame, we are always up to date with correct size,
	// and we need the address of the BackBuffer anyway, so this is low cost.
	D3D11_TEXTURE2D_DESC description;
	pBackBuffer->GetDesc(&description);
	mResolution = DirectX::XMUINT2(description.Width, description.Height);

	// use the back buffer address to create the render target
	ID3D11RenderTargetView *backbuffer;
	hr = mOrigDevice->CreateRenderTargetView(pBackBuffer, NULL, &backbuffer);

	pBackBuffer->Release();

	if (FAILED(hr))
		return hr;

	// set the first render target as the back buffer, with no stencil
	mOrigContext->OMSetRenderTargets(1, &backbuffer, NULL);

	// Holding onto a view of the back buffer can cause a crash on
	// ResizeBuffers, so it is very important we release it here - it will
	// still have a reference so long as it is bound to the pipeline -
	// i.e. until RestoreState() unbinds it. Holding onto this view caused
	// a crash in Mass Effect Andromeda when toggling full screen if the
	// hunting overlay had ever been displayed since launch.
	backbuffer->Release();

	// Make sure there is at least one open viewport for DirectXTK to use.
	D3D11_VIEWPORT openView = CD3D11_VIEWPORT(0.0, 0.0, float(mResolution.x), float(mResolution.y));
	mOrigContext->RSSetViewports(1, &openView);

	return S_OK;
}

void Overlay::DrawRectangle(float x, float y, float w, float h, float r, float g, float b, float opacity)
{
	DirectX::XMVECTORF32 colour = {r, g, b, opacity};

	mOrigContext->OMSetBlendState(mStates->AlphaBlend(), nullptr, 0xFFFFFFFF);
	mOrigContext->OMSetDepthStencilState(mStates->DepthNone(), 0);
	mOrigContext->RSSetState(mStates->CullNone());

	// Use pixel coordinates to match SpriteBatch:
	Matrix proj = Matrix::CreateScale(2.0f / mResolution.x, -2.0f / mResolution.y, 1)
		* Matrix::CreateTranslation(-1, 1, 0);
	mEffect->SetProjection(proj);

	// This call will change VS + PS + constant buffer state:
	mEffect->Apply(mOrigContext);

	mOrigContext->IASetInputLayout(mInputLayout.Get());

	mPrimitiveBatch->Begin();

	// DirectXTK is using 0,1,2 0,2,3, so layout the vectors clockwise:
	DirectX::VertexPositionColor v1(Vector3(x  , y  , 0), colour);
	DirectX::VertexPositionColor v2(Vector3(x+w, y  , 0), colour);
	DirectX::VertexPositionColor v3(Vector3(x+w, y+h, 0), colour);
	DirectX::VertexPositionColor v4(Vector3(x  , y+h, 0), colour);

	mPrimitiveBatch->DrawQuad(v1, v2, v3, v4);

	mPrimitiveBatch->End();
}

void Overlay::DrawOutlinedString(OverlayTextFont *font, wchar_t const *text, DirectX::XMFLOAT2 const &position, DirectX::FXMVECTOR color)
{
	font->DrawString(mSpriteBatch.get(), text, position + Vector2(-1, 0), DirectX::Colors::Black);
	font->DrawString(mSpriteBatch.get(), text, position + Vector2( 1, 0), DirectX::Colors::Black);
	font->DrawString(mSpriteBatch.get(), text, position + Vector2( 0,-1), DirectX::Colors::Black);
	font->DrawString(mSpriteBatch.get(), text, position + Vector2( 0, 1), DirectX::Colors::Black);
	font->DrawString(mSpriteBatch.get(), text, position, color);
}

// -----------------------------------------------------------------------------

// The active shader will show where we are in each list. / 0 / 0 will mean that we are not 
// actively searching. 

static void AppendShaderText(wchar_t *fullLine, wchar_t *type, int pos, size_t size)
{
	bool vb = type && type[0] == L'V' && type[1] == L'B';
	if (size == 0 && (!vb))
		return;

	// The position is zero based, so we'll make it +1 for the humans.
	if (size != 0 && ++pos == 0)
		size = 0;
	else if (pos < 0)
		pos = 0;

	// Format: "VS:1/15"
	wchar_t append[maxstring];
	swprintf_s(append, maxstring, L"%ls:%d/%Iu ", type, pos, size);

	wcscat_s(fullLine, maxstring, append);
}


// We also want to show the count of active vertex, pixel, compute, geometry, domain, hull
// shaders, that are active in the frame.  Any that have a zero count will be stripped, to
// keep it from being too busy looking.

static void CreateShaderCountString(wchar_t *counts)
{
	wcscpy_s(counts, maxstring, L"");
	// The order here more or less follows how important these are for
	// shaderhacking. VS and PS are the absolute most important, CS is
	// pretty important, GS and DS show up from time to time and HS is not
	// important at all since we have never needed to fix one.
	AppendShaderText(counts, L"VS", G->mSelectedVertexShaderPos, G->mVisitedVertexShaders.size());
	AppendShaderText(counts, L"PS", G->mSelectedPixelShaderPos, G->mVisitedPixelShaders.size());
	AppendShaderText(counts, L"CS", G->mSelectedComputeShaderPos, G->mVisitedComputeShaders.size());
	AppendShaderText(counts, L"GS", G->mSelectedGeometryShaderPos, G->mVisitedGeometryShaders.size());
	AppendShaderText(counts, L"DS", G->mSelectedDomainShaderPos, G->mVisitedDomainShaders.size());
	AppendShaderText(counts, L"HS", G->mSelectedHullShaderPos, G->mVisitedHullShaders.size());
	if (G->mSelectedVertexBuffer != -1 || G->gSelectedVertexBufferSlotId != -1) {
		wchar_t osdString[maxstring];
		swprintf_s(osdString, maxstring, (G->gSelectedVertexBufferSlotId == -1) ? L"VB" : L"VB%u", G->gSelectedVertexBufferSlotId);
		AppendShaderText(counts, osdString, G->mSelectedVertexBufferPos, G->mVisitedVertexBuffers.size());
	}
	if (G->mSelectedIndexBuffer != -1)
		AppendShaderText(counts, L"IB", G->mSelectedIndexBufferPos, G->mVisitedIndexBuffers.size());
	if (G->mSelectedRenderTarget != (ID3D11Resource *)-1)
		AppendShaderText(counts, L"RT", G->mSelectedRenderTargetPos, G->mVisitedRenderTargets.size());
}


// Need to convert from the current selection, mSelectedVertexShader as hash, and
// find the OriginalShaderInfo that matches.  This is a linear search instead of a
// hash lookup, because we don't have the ID3D11DeviceChild*.

static bool FindInfoText(wchar_t *info, UINT64 selectedShader)
{
	for each (pair<ID3D11DeviceChild *, OriginalShaderInfo> loaded in G->mReloadedShaders)
	{
		if ((loaded.second.hash == selectedShader) && !loaded.second.infoText.empty())
		{
			// We now use wcsncat_s instead of wcscat_s here,
			// because the later will terminate us if the resulting
			// string would overflow the destination buffer (or
			// fail with EINVAL if we change the parameter
			// validation so it doesn't terminate us). wcsncat_s
			// has a _TRUNCATE option that tells it to fill up as
			// much of the buffer as possible without overflowing
			// and will still NULL terminate the resulting string,
			// which will work fine for this case since that will
			// be more than we can fit on the screen anyway.
			// wcsncat would also work, but its count field is
			// silly (maxstring-strlen(info)-1) and VS complains.
			//
			// Skip past first two characters, which will always be //
			wcsncat_s(info, maxstring, loaded.second.infoText.c_str() + 2, _TRUNCATE);
			return true;
		}
	}
	return false;
}

std::wstring FormatSet(const std::set<uint32_t>& s, const std::wstring& sep, const uint32_t def)
{
	if (s.empty())
		return std::to_wstring(def);

	std::wstring result;
	bool first = true;

	for (uint32_t v : s)
	{
		if (!first)
			result += sep;

		result += std::to_wstring(v);
		first = false;
	}

	return result;
}

// This is for a line of text as info about the currently selected shader.
// The line is pulled out of the header of the HLSL text file, and can be
// anything. Since there can be multiple shaders selected, VS and PS and HS for
// example, we'll show one line for each, but only those that are present
// in ShaderFixes and have something other than a blank line at the top.

void Overlay::DrawShaderInfoLine(char *type, UINT64 selectedShader, float *y, bool shader)
{
	if (*y >= mResolution.y)
		return;

	wchar_t osdString[maxstring];
	Vector2 strSize;
	Vector2 textPosition;
	float x = 0;

	if (shader) {
		if (selectedShader == -1)
			return;

		if (G->verbose_overlay)
			swprintf_s(osdString, maxstring, L"%S %016llx:", type, selectedShader);
		else
			swprintf_s(osdString, maxstring, L"%S:", type);

		if (!FindInfoText(osdString, selectedShader) && !G->verbose_overlay)
			return;
	} else {
		if (selectedShader == 0xffffffff || !G->verbose_overlay)
			return;

		DrawCallInfo* drawInfo;

		if (strcmp(type, "VB") == 0) {
			drawInfo = &G->gSelectedVertexBufferDrawInfo;
			uint32_t fallback_slot_id = G->gSelectedVertexBufferSlotId >= 0 ? G->gSelectedVertexBufferSlotId : 0;
			swprintf_s(osdString, maxstring, L"%S%s %08llx", type, FormatSet(G->gVisitedVertexBufferSlotIds, L"/", fallback_slot_id).c_str(), selectedShader);
		} else {
			drawInfo = &G->gSelectedIndexBufferDrawInfo;
			swprintf_s(osdString, maxstring, L"%S %08llx", type, selectedShader);
		}

		size_t len = wcslen(osdString);

		if (drawInfo->IndexCount)
			swprintf_s(osdString + len, maxstring - len, L" (IndexCount: %u, FirstIndex: %u)", drawInfo->IndexCount, drawInfo->FirstIndex);
		else if (drawInfo->VertexCount)
			swprintf_s(osdString + len, maxstring - len, L" (VertexCount: %u, FirstVertex: %u)", drawInfo->VertexCount, drawInfo->FirstVertex);
	}

	strSize = mFont->MeasureString(osdString);

	if (!G->verbose_overlay)
		x = max(float(mResolution.x - strSize.x) / 2, 0);

	textPosition = Vector2(x, *y);
	*y += strSize.y;
	DrawOutlinedString(mFont.get(), osdString, textPosition, DirectX::Colors::LimeGreen);
}

void Overlay::DrawShaderInfoLines(float *y)
{
	// Order is the same as the pipeline... Not quite the same as the count
	// summary line, which is sorted by "the order in which we added them"
	// (which to be fair, is pretty much their order of importance for our
	// purposes). Since these only show up while hunting, it is better to
	// have them reflect the actual order that they are run in. The summary
	// line can stay in order of importance since it is always shown.
	DrawShaderInfoLine("VB", G->mSelectedVertexBuffer, y, false);
	DrawShaderInfoLine("IB", G->mSelectedIndexBuffer, y, false);
	DrawShaderInfoLine("VS", G->mSelectedVertexShader, y, true);
	DrawShaderInfoLine("HS", G->mSelectedHullShader, y, true);
	DrawShaderInfoLine("DS", G->mSelectedDomainShader, y, true);
	DrawShaderInfoLine("GS", G->mSelectedGeometryShader, y, true);
	DrawShaderInfoLine("PS", G->mSelectedPixelShader, y, true);
	DrawShaderInfoLine("CS", G->mSelectedComputeShader, y, true);
	// FIXME? This one is stored as a handle, not a hash:
	if (G->mSelectedRenderTarget != (ID3D11Resource *)-1)
		DrawShaderInfoLine("RT", GetOrigResourceHash(G->mSelectedRenderTarget), y, false);
}

void Overlay::DrawNotices(float *y)
{
	std::vector<OverlayNotice>::iterator notice;
	DWORD time = GetTickCount();
	Vector2 textPosition;
	Vector2 strSize;
	int level, displayed = 0;

	std::vector<std::pair<int, std::wstring>> visible;
    {
	CriticalSectionLockGuard notice_lock(&notices.lock, __FUNCTION__, __LINE__);

	has_notice = false;
	for (level = 0; level < NUM_LOG_LEVELS; level++) {
		if (log_levels[level].hide_in_release && G->hunting == HUNTING_MODE_DISABLED)
			continue;

		for (notice = notices.notices[level].begin(); notice != notices.notices[level].end() && displayed < MAX_SIMULTANEOUS_NOTICES; ) {
			if (!notice->timestamp) {
				// Set the timestamp on the first present call
				// that we display the message after it was
				// issued. Means messages won't be missed if
				// they exceed the maximum we can display
				// simultaneously, and helps combat messages
				// disappearing too quickly if there have been
				// no present calls for a while after they were
				// issued.
				notice->timestamp = time;
			} else if ((time - notice->timestamp) > log_levels[level].duration) {
				notice = notices.notices[level].erase(notice);
				continue;
			}

			const bool use_chinese = SSMTOverlayText::UseChinese();
			visible.emplace_back(level, (use_chinese && !notice->chinese.empty()) ? notice->chinese : notice->message);

			has_notice = true;
			notice++;
			displayed++;
		}
	}


    }
    for (const auto& item : visible) {
        auto* font = (this->*log_levels[item.first].font).get();
        strSize = font->MeasureString(item.second.c_str());
        DrawRectangle(0, *y, strSize.x + 3, strSize.y, 0, 0, 0, 0.75);
        font->DrawString(mSpriteBatch.get(), item.second.c_str(), Vector2(0, *y), log_levels[item.first].colour);
        *y += strSize.y + 5;
    }

}

static constexpr size_t maxProfilingRows = 48;

static std::wstring ProfilingReportPreview(std::wstring_view report)
{
	constexpr size_t maxLineLength = 240;
	std::wstring visible;
	for (size_t row = 0; row < maxProfilingRows && !report.empty(); ++row) {
		const auto newline = report.find(L'\n');
		auto line = report.substr(0, newline);
		if (row) visible.push_back(L'\n');
		if (line.size() > maxLineLength) {
			line = line.substr(0, maxLineLength - 1);
			if (line.back() >= 0xd800 && line.back() <= 0xdbff) line.remove_suffix(1);
			visible.append(line);
			visible.push_back(L'\x2026');
		} else {
			visible.append(line);
		}
		if (newline == std::wstring_view::npos) break;
		report.remove_prefix(newline + 1);
	}
	return visible;
}

void Overlay::DrawProfiling(float y, std::wstring& visible, bool wrap, bool summary)
{
	if (!wrap) {
		constexpr float rowHeight = 18.0f;
		const float rowsOnScreen = (static_cast<float>(mResolution.y) - y) / rowHeight;
		const auto rows = static_cast<size_t>((std::clamp)(rowsOnScreen, 0.0f, static_cast<float>(maxProfilingRows)));
		if (!rows) return;
		size_t line = 0;
		for (size_t row = 0; row < rows; ++row) {
			line = visible.find(L'\n', line);
			if (line == std::wstring::npos) break;
			++line;
		}
		if (line != std::wstring::npos) visible.resize(line - 1);
	}
	if (visible.empty()) return;
	// Summary numbers change on every refresh. Draw ASCII from the resident
	// atlas so a new snapshot does not rasterize and upload a panel texture.
	if (summary && mSummaryAtlas && std::all_of(visible.begin(), visible.end(), [](wchar_t c) {
		return (c >= L' ' && c <= L'~') || c == L'\n' || c == L'\r';
	})) {
		const Vector2 size = mSummaryAtlas->MeasureString(visible.c_str());
		if (size.x + 3 <= mResolution.x) {
			DrawRectangle(0, y, size.x + 3, size.y, 0, 0, 0, 0.75);
			mSummaryAtlas->DrawString(mSpriteBatch.get(), visible.c_str(), Vector2(0, y), DirectX::Colors::Goldenrod);
			return;
		}
	}

	Vector2 strSize = mFontProfiling->MeasureString(visible.c_str(), wrap);
	DrawRectangle(0, y, strSize.x + 3, strSize.y, 0, 0, 0, 0.75);

	mFontProfiling->DrawString(mSpriteBatch.get(), visible.c_str(), Vector2(0, y), DirectX::Colors::Goldenrod, wrap);
}

static void CreateInfoString(wchar_t* info, bool chinese)
{
	const wchar_t* marking_mode;
	marking_mode = lookup_enum_name(MarkingModeNames, G->marking_mode);

	swprintf_s(info, maxstring, SSMTOverlayText::HuntingFormat(chinese), marking_mode);
}

void Overlay::DrawOverlay(void)
{
	std::wstring profilingText;
	bool wrapProfilingText = true;
	bool profilingSummary = false;
	if (Profiling::mode != Profiling::Mode::NONE) {
		// A command list can draw the overlay while holding the global lock.
		// Take the snapshot before acquiring drawMutex to keep that lock order.
		CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
		const auto mode = Profiling::mode.load(std::memory_order_relaxed);
		if (mode != Profiling::Mode::NONE) {
			Profiling::update_txt();
			profilingSummary = mode == Profiling::Mode::SUMMARY;
			wrapProfilingText = mode != Profiling::Mode::TOP_COMMANDS && mode != Profiling::Mode::TOP_COMMAND_LISTS;
			// DrawTextW measures its entire input before clipping the texture.
			profilingText = wrapProfilingText ? Profiling::text : ProfilingReportPreview(Profiling::text);
		}
	}

    std::lock_guard<std::mutex> drawGuard(drawMutex);
	Profiling::State profiling_state;
	HRESULT hr;

	if (G->hunting != HUNTING_MODE_ENABLED && !has_notice && Profiling::mode == Profiling::Mode::NONE)
		return;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	// Since some games did not like having us change their drawing state from
	// SpriteBatch, we now save and restore all state information for the GPU
	// around our drawing.  
	SaveState();
	try {
		hr = InitDrawState();
		if (FAILED(hr))
			goto fail_restore;

		mFont->SetViewport(mResolution.x, mResolution.y);
		mFontNotifications->SetViewport(mResolution.x, mResolution.y);
		mFontProfiling->SetViewport(mResolution.x, mResolution.y);
		mSpriteBatch->Begin();
		{
			wchar_t osdString[maxstring];
			Vector2 strSize;
			Vector2 textPosition;
			float y = 10.0f;

			if (G->hunting == HUNTING_MODE_ENABLED) {
				// Top of screen
				CreateShaderCountString(osdString);
				strSize = mFont->MeasureString(osdString);
				textPosition = Vector2(float(mResolution.x - strSize.x) / 2, y);
				DrawOutlinedString(mFont.get(), osdString, textPosition, DirectX::Colors::LimeGreen);
				y += strSize.y;

				DrawShaderInfoLines(&y);

				// Bottom of screen
				CreateInfoString(osdString, SSMTOverlayText::UseChinese());
				strSize = mFont->MeasureString(osdString);
				const float bottomY = (std::max)(y, float(mResolution.y) - strSize.y - 10);
				if (bottomY < mResolution.y) {
					textPosition = Vector2(float(mResolution.x - strSize.x) / 2, bottomY);
					DrawOutlinedString(mFont.get(), osdString, textPosition, DirectX::Colors::LimeGreen);
				}
			}

			if (has_notice)
				DrawNotices(&y);

			if (!profilingText.empty())
				DrawProfiling(y, profilingText, wrapProfilingText, profilingSummary);
		}
		mSpriteBatch->End();
	}
    catch (const std::exception& error) {
        LogInfo("Overlay rendering failed: %s\n", error.what());
        // SpriteBatch has no cancel API. End any active batch before the next frame.
        try { mSpriteBatch->End(); } catch (...) {}
    }
fail_restore:
	RestoreState();

	flush_d3d11on12(mOrigDevice, mOrigContext);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::overlay_overhead);
}

OverlayNotice::OverlayNotice(std::wstring message, std::wstring chinese) :
	message(std::move(message)),
	chinese(std::move(chinese)),
	timestamp(0)
{
}

void ClearNotices()
{
	int level;

	if (notice_cleared_frame == G->frame_no)
		return;

	EnterCriticalSectionPretty(&notices.lock);

	for (level = 0; level < NUM_LOG_LEVELS; level++)
		notices.notices[level].clear();

	notice_cleared_frame = G->frame_no;
	has_notice = false;

	LeaveCriticalSection(&notices.lock);
}

std::vector<std::wstring> GetOverlayNoticeMessages(LogLevel level)
{
    std::vector<std::wstring> messages;
    if (level < 0 || level >= NUM_LOG_LEVELS)
        return messages;
    CriticalSectionLockGuard lock(&notices.lock, __FUNCTION__, __LINE__);
    messages.reserve(notices.notices[level].size());
    for (const auto& notice : notices.notices[level])
        messages.push_back(notice.message);
    return messages;
}

void LogOverlayW(LogLevel level, const wchar_t *fmt, ...)
{
    const bool show_overlay_message = level == LOG_INFO || G->gShowWarnings;
    if (!show_overlay_message && !Dx11LogEnabled(LogVerbosity::WARNING))
        return;

	va_list ap;

	va_start(ap, fmt);
    va_list file_args;
    va_copy(file_args, ap);
    vLogWarningW(fmt, file_args);
    va_end(file_args);
    if (!show_overlay_message) { va_end(ap); return; }

	auto message = SSMTOverlayText::Format(fmt, ap);

	EnterCriticalSectionPretty(&notices.lock);

	notices.notices[level].emplace_back(std::move(message.english), std::move(message.chinese));
	has_notice = true;

	LeaveCriticalSection(&notices.lock);

	va_end(ap);
}

// UTF-8 version of the above. The renderer uses UTF-16 strings, so we
// need to convert it to that, but we can't just convert the format and hand it
// to LogOverlayW, because that would reverse the meaning of %s and %S in the
// format string. Instead we do our own vLogInfo and _vsnprintf_s to handle the
// format string correctly and convert the result to a wide string.
void LogOverlay(LogLevel level, const char *fmt, ...)
{
    const bool show_overlay_message = level == LOG_INFO || G->gShowWarnings;
    if (!show_overlay_message && !Dx11LogEnabled(LogVerbosity::WARNING))
        return;

	va_list ap;

	va_start(ap, fmt);
    va_list file_args;
    va_copy(file_args, ap);
    vLogWarning(fmt, file_args);
    va_end(file_args);
    if (!show_overlay_message) { va_end(ap); return; }

	if (!log_levels[level].hide_in_release || G->hunting) {
		auto message = SSMTOverlayText::Format(fmt, ap);

		EnterCriticalSectionPretty(&notices.lock);

		notices.notices[level].emplace_back(std::move(message.english), std::move(message.chinese));
		has_notice = true;

		LeaveCriticalSection(&notices.lock);
	}

	va_end(ap);
}

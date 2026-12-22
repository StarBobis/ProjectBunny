// DXGI hook callbacks, signatures, slot types and hook state.
// Split from DX12Presentation.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12WrapperRuntimeUtils.h"

class DXGIHookCallbacks
{
public:
	static HRESULT WINAPI HookedCreateDXGIFactory(REFIID riid, void **factory);
	static HRESULT WINAPI HookedCreateDXGIFactory1(REFIID riid, void **factory);
	static HRESULT WINAPI HookedCreateDXGIFactory2(UINT flags, REFIID riid, void **factory);

	static HRESULT STDMETHODCALLTYPE HookedNativeCreateSwapChain(
		IDXGIFactory *self, IUnknown *pDevice, DXGI_SWAP_CHAIN_DESC *pDesc, IDXGISwapChain **ppSwapChain);
	static HRESULT STDMETHODCALLTYPE HookedNativeCreateSwapChainForHwnd(
		IDXGIFactory2 *self, IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
		const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
		IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain);
	static HRESULT STDMETHODCALLTYPE HookedNativeCreateSwapChainForCoreWindow(
		IDXGIFactory2 *self, IUnknown *pDevice, IUnknown *pWindow, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
		IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain);
	static HRESULT STDMETHODCALLTYPE HookedNativeCreateSwapChainForComposition(
		IDXGIFactory2 *self, IUnknown *pDevice, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
		IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain);
};


class DXGIHookSignatures
{
public:
	using CreateDXGIFactory = HRESULT(WINAPI *)(REFIID, void**);
	using CreateDXGIFactory2 = HRESULT(WINAPI *)(UINT, REFIID, void**);
	using NativeCreateSwapChain = HRESULT(STDMETHODCALLTYPE *)(
		IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
	using NativeCreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE *)(
		IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
		const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
	using NativeCreateSwapChainForCoreWindow = HRESULT(STDMETHODCALLTYPE *)(
		IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
		IDXGIOutput*, IDXGISwapChain1**);
	using NativeCreateSwapChainForComposition = HRESULT(STDMETHODCALLTYPE *)(
		IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
		IDXGIOutput*, IDXGISwapChain1**);
};


class DXGIHookState
{
public:
	inline static bool HookAttempted = false;
	inline static SRWLOCK HookLock = SRWLOCK_INIT;
	inline static DXGIHookSignatures::CreateDXGIFactory OrigCreateDXGIFactory = nullptr;
	inline static DXGIHookSignatures::CreateDXGIFactory OrigCreateDXGIFactory1 = nullptr;
	inline static DXGIHookSignatures::CreateDXGIFactory2 OrigCreateDXGIFactory2 = nullptr;

	inline static DXGIHookSignatures::NativeCreateSwapChain OrigNativeCreateSwapChain = nullptr;
	inline static DXGIHookSignatures::NativeCreateSwapChainForHwnd OrigNativeCreateSwapChainForHwnd = nullptr;
	inline static DXGIHookSignatures::NativeCreateSwapChainForCoreWindow OrigNativeCreateSwapChainForCoreWindow = nullptr;
	inline static DXGIHookSignatures::NativeCreateSwapChainForComposition OrigNativeCreateSwapChainForComposition = nullptr;

	static int &NativeSwapChainBypassDepth() noexcept
	{
		static thread_local int depth = 0;
		return depth;
	}

	static bool IsNativeSwapChainHookBypassed() noexcept
	{
		return NativeSwapChainBypassDepth() > 0;
	}

	class NativeSwapChainBypassScope
	{
	public:
		NativeSwapChainBypassScope() noexcept { ++NativeSwapChainBypassDepth(); }
		~NativeSwapChainBypassScope() noexcept { --NativeSwapChainBypassDepth(); }
		NativeSwapChainBypassScope(const NativeSwapChainBypassScope&) = delete;
		NativeSwapChainBypassScope &operator=(const NativeSwapChainBypassScope&) = delete;
	};
};

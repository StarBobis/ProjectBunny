// DXGIHooks: CreateDXGIFactory* export hooks and bootstrap.
// Split from DX12Wrapper.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "DX12SwapChainQueues.h"
#include "DX12SwapChainOverrides.h"
#include "../Proxy/DX12ExtraLibraries.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <d3d12sdklayers.h>
#include <intrin.h>

HRESULT WINAPI DXGIHookCallbacks::HookedCreateDXGIFactory(REFIID riid, void **factory)
{
	if (DX12Runtime::EnsureDeferredInit)
		DX12Runtime::EnsureDeferredInit();
	HRESULT hr = DXGIHookState::OrigCreateDXGIFactory ?
		DXGIHookState::OrigCreateDXGIFactory(riid, factory) : DXGI_ERROR_INVALID_CALL;
	DX12_LOG("CreateDXGIFactory",
		"riid=%p,hr=0x%lx,factory=%p",
		&riid, hr, factory ? *factory : nullptr);
	if (SUCCEEDED(hr))
		DX12Wrapper::WrapDXGIFactoryResult(riid, factory);
	return hr;
}

HRESULT WINAPI DXGIHookCallbacks::HookedCreateDXGIFactory1(REFIID riid, void **factory)
{
	if (DX12Runtime::EnsureDeferredInit)
		DX12Runtime::EnsureDeferredInit();
	HRESULT hr = DXGIHookState::OrigCreateDXGIFactory1 ?
		DXGIHookState::OrigCreateDXGIFactory1(riid, factory) : DXGI_ERROR_INVALID_CALL;
	DX12_LOG("CreateDXGIFactory1",
		"riid=%p,hr=0x%lx,factory=%p",
		&riid, hr, factory ? *factory : nullptr);
	if (SUCCEEDED(hr))
		DX12Wrapper::WrapDXGIFactoryResult(riid, factory);
	return hr;
}

HRESULT WINAPI DXGIHookCallbacks::HookedCreateDXGIFactory2(UINT flags, REFIID riid, void **factory)
{
	if (DX12Runtime::EnsureDeferredInit)
		DX12Runtime::EnsureDeferredInit();
	HRESULT hr = DXGIHookState::OrigCreateDXGIFactory2 ?
		DXGIHookState::OrigCreateDXGIFactory2(flags, riid, factory) : DXGI_ERROR_INVALID_CALL;
	DX12_LOG("CreateDXGIFactory2",
		"flags=0x%x,riid=%p,hr=0x%lx,factory=%p",
		flags, &riid, hr, factory ? *factory : nullptr);
	if (SUCCEEDED(hr))
		DX12Wrapper::WrapDXGIFactoryResult(riid, factory);
	return hr;
}

namespace
{
	constexpr size_t kIdxgiFactorySlotCreateSwapChain = 10;
	constexpr size_t kIdxgiFactory2SlotCreateSwapChainForHwnd = 15;
	constexpr size_t kIdxgiFactory2SlotCreateSwapChainForCoreWindow = 16;
	constexpr size_t kIdxgiFactory2SlotCreateSwapChainForComposition = 24;

	bool IsAllowedSwapChainHookModule(void *address, HMODULE dxgiModule, const char **matchedNameOut) noexcept
	{
		if (matchedNameOut)
			*matchedNameOut = "unknown";
		if (!address)
			return false;
		HMODULE actualModule = nullptr;
		if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(address), &actualModule) || !actualModule)
			return false;
		if (dxgiModule && actualModule == dxgiModule) {
			if (matchedNameOut)
				*matchedNameOut = "dxgi.dll";
			return true;
		}
		HMODULE slInterposer = GetModuleHandleW(L"sl.interposer.dll");
		if (slInterposer && actualModule == slInterposer) {
			if (matchedNameOut)
				*matchedNameOut = "sl.interposer.dll";
			return true;
		}
		if (DX12ExtraLibraries::IsAllowedSwapChainOwnerAddress(address, matchedNameOut)) {
			return true;
		}
		return false;
	}

	void WrapSwapChainFromNativeFactoryHook(
		const char *apiName,
		IUnknown *originalDevice,
		IUnknown *unwrappedDevice,
		bool wasWrappedQueue,
		REFIID riid,
		void **swapChain)
	{
		if (!wasWrappedQueue || !swapChain || !*swapChain)
			return;
		DX12SwapChainQueues::Bind(static_cast<IDXGISwapChain*>(*swapChain), 0, unwrappedDevice);
		const bool wrapped = DX12Wrapper::WrapDXGISwapChainResult(riid, swapChain);
		DX12_LOG_WARNING_FLUSH("DX12SwapChainBoundary",
			"threadId=%lu,api=%s,queue=%p,nativeQueue=%p,swapchain=%p,mode=%s,modInterception=%s",
			GetCurrentThreadId(),
			apiName ? apiName : "native",
			originalDevice,
			unwrappedDevice,
			*swapChain,
			wrapped ? "wrapped_native_factory_hook" : "wrap_failed_native_factory_hook",
			wrapped ? "active" : "unavailable_on_this_swapchain");
	}

	void InstallNativeFactorySwapChainHooks(HMODULE dxgi)
	{
		if (!dxgi)
			return;

		IDXGIFactory2 *tempFactory2 = nullptr;
		HRESULT hr = E_FAIL;
		if (DXGIHookState::OrigCreateDXGIFactory2) {
			hr = DXGIHookState::OrigCreateDXGIFactory2(0, IID_PPV_ARGS(&tempFactory2));
		}
		if ((FAILED(hr) || !tempFactory2) && DXGIHookState::OrigCreateDXGIFactory1) {
			IDXGIFactory1 *tempFactory1 = nullptr;
			hr = DXGIHookState::OrigCreateDXGIFactory1(IID_PPV_ARGS(&tempFactory1));
			if (SUCCEEDED(hr) && tempFactory1) {
				hr = tempFactory1->QueryInterface(IID_PPV_ARGS(&tempFactory2));
				tempFactory1->Release();
			}
		}
		if (FAILED(hr) || !tempFactory2) {
			DX12_LOG_WARNING("DXGINativeFactoryHooks", "event=temp_factory_failed,hr=0x%lx", static_cast<unsigned long>(hr));
			return;
		}

		void **vtable = *reinterpret_cast<void***>(tempFactory2);
		void *fnCreateSwapChain = vtable ? vtable[kIdxgiFactorySlotCreateSwapChain] : nullptr;
		void *fnCreateSwapChainForHwnd = vtable ? vtable[kIdxgiFactory2SlotCreateSwapChainForHwnd] : nullptr;
		void *fnCreateSwapChainForCoreWindow = vtable ? vtable[kIdxgiFactory2SlotCreateSwapChainForCoreWindow] : nullptr;
		void *fnCreateSwapChainForComposition = vtable ? vtable[kIdxgiFactory2SlotCreateSwapChainForComposition] : nullptr;
		tempFactory2->Release();

		auto hookSlotIfAllowed = [dxgi](void *target, void **original, void *hook, const char *name) {
			if (!target)
				return;
			const char *ownerName = "unknown";
			if (!IsAllowedSwapChainHookModule(target, dxgi, &ownerName)) {
				DX12_LOG_WARNING("DXGINativeFactoryHooks",
					"event=skip_foreign_vtable_slot,name=%s,target=%p", name, target);
				return;
			}
			const DWORD status = DX12HookRegistry::HookFunction(original, target, hook, name);
			DX12_LOG_WARNING_FLUSH("DXGINativeFactoryHooks",
				"event=hook_vtable_slot,name=%s,owner=%s,target=%p,status=0x%lx",
				name, ownerName, target, static_cast<unsigned long>(status));
		};

		hookSlotIfAllowed(
			fnCreateSwapChain,
			reinterpret_cast<void**>(&DXGIHookState::OrigNativeCreateSwapChain),
			reinterpret_cast<void*>(&DXGIHookCallbacks::HookedNativeCreateSwapChain),
			"IDXGIFactory::CreateSwapChain");
		hookSlotIfAllowed(
			fnCreateSwapChainForHwnd,
			reinterpret_cast<void**>(&DXGIHookState::OrigNativeCreateSwapChainForHwnd),
			reinterpret_cast<void*>(&DXGIHookCallbacks::HookedNativeCreateSwapChainForHwnd),
			"IDXGIFactory2::CreateSwapChainForHwnd");
		hookSlotIfAllowed(
			fnCreateSwapChainForCoreWindow,
			reinterpret_cast<void**>(&DXGIHookState::OrigNativeCreateSwapChainForCoreWindow),
			reinterpret_cast<void*>(&DXGIHookCallbacks::HookedNativeCreateSwapChainForCoreWindow),
			"IDXGIFactory2::CreateSwapChainForCoreWindow");
		hookSlotIfAllowed(
			fnCreateSwapChainForComposition,
			reinterpret_cast<void**>(&DXGIHookState::OrigNativeCreateSwapChainForComposition),
			reinterpret_cast<void*>(&DXGIHookCallbacks::HookedNativeCreateSwapChainForComposition),
			"IDXGIFactory2::CreateSwapChainForComposition");
	}
}

HRESULT STDMETHODCALLTYPE DXGIHookCallbacks::HookedNativeCreateSwapChain(
	IDXGIFactory *self, IUnknown *pDevice, DXGI_SWAP_CHAIN_DESC *pDesc, IDXGISwapChain **ppSwapChain)
{
	if (!DXGIHookState::OrigNativeCreateSwapChain)
		return DXGI_ERROR_INVALID_CALL;
	if (DXGIHookState::IsNativeSwapChainHookBypassed() || DX12Runtime::NativePassthrough)
		return DXGIHookState::OrigNativeCreateSwapChain(self, pDevice, pDesc, ppSwapChain);

	IUnknown *unwrappedDevice = DX12Wrapper::Unwrap(pDevice);
	const bool wasWrappedQueue = (pDevice && unwrappedDevice != pDevice);
	if (!wasWrappedQueue)
		return DXGIHookState::OrigNativeCreateSwapChain(self, pDevice, pDesc, ppSwapChain);
	if (DX12DeviceConfig::SkipSwapChainWrap()) {
		DXGIHookState::NativeSwapChainBypassScope bypass;
		return DXGIHookState::OrigNativeCreateSwapChain(self, unwrappedDevice, pDesc, ppSwapChain);
	}

	DXGIHookState::NativeSwapChainBypassScope bypass;
	DX12MarkStage("native_swapchain_create_enter");
	DXGI_SWAP_CHAIN_DESC localDesc{};
	DX12SwapChainCreateOverrides::UpscalingPlan plan{};
	DXGI_SWAP_CHAIN_DESC *activeDesc =
		DX12SwapChainCreateOverrides::PrepareCreateSwapChainDesc(pDesc, localDesc, plan);
	DX12_LOG_FLUSH("DX12SwapChainCreate",
		"api=NativeCreateSwapChain,threadId=%lu,factory=%p,queue=%p,nativeQueue=%p,hwnd=%p,width=%u,height=%u,format=%u,buffers=%u,flags=0x%x",
		GetCurrentThreadId(), self, pDevice, unwrappedDevice,
		activeDesc ? activeDesc->OutputWindow : nullptr,
		activeDesc ? activeDesc->BufferDesc.Width : 0,
		activeDesc ? activeDesc->BufferDesc.Height : 0,
		activeDesc ? static_cast<unsigned>(activeDesc->BufferDesc.Format) : 0,
		activeDesc ? activeDesc->BufferCount : 0,
		activeDesc ? activeDesc->Flags : 0);
	const HRESULT hr = DXGIHookState::OrigNativeCreateSwapChain(self, unwrappedDevice, activeDesc, ppSwapChain);
	DX12MarkStage("native_swapchain_create_leave");
	DX12_LOG_WARNING_FLUSH("DX12SwapChainCreate",
		"event=result,api=NativeCreateSwapChain,threadId=%lu,hr=0x%lx,swapchain=%p",
		GetCurrentThreadId(), static_cast<unsigned long>(hr),
		(SUCCEEDED(hr) && ppSwapChain) ? *ppSwapChain : nullptr);
	if (SUCCEEDED(hr)) {
		WrapSwapChainFromNativeFactoryHook(
			"NativeCreateSwapChain", pDevice, unwrappedDevice, wasWrappedQueue,
			__uuidof(IDXGISwapChain), reinterpret_cast<void**>(ppSwapChain));
		if (ppSwapChain && *ppSwapChain)
			DX12SwapChainCreateOverrides::ApplyPostCreateUpscaling(*ppSwapChain, plan);
	}
	return hr;
}

HRESULT STDMETHODCALLTYPE DXGIHookCallbacks::HookedNativeCreateSwapChainForHwnd(
	IDXGIFactory2 *self, IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
	const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
	IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain)
{
	if (!DXGIHookState::OrigNativeCreateSwapChainForHwnd)
		return DXGI_ERROR_INVALID_CALL;
	if (DXGIHookState::IsNativeSwapChainHookBypassed() || DX12Runtime::NativePassthrough) {
		return DXGIHookState::OrigNativeCreateSwapChainForHwnd(
			self, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
	}

	IUnknown *unwrappedDevice = DX12Wrapper::Unwrap(pDevice);
	const bool wasWrappedQueue = (pDevice && unwrappedDevice != pDevice);
	if (!wasWrappedQueue) {
		return DXGIHookState::OrigNativeCreateSwapChainForHwnd(
			self, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
	}
	if (DX12DeviceConfig::SkipSwapChainWrap()) {
		DXGIHookState::NativeSwapChainBypassScope bypass;
		IDXGIOutput *unwrappedOut = reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput));
		return DXGIHookState::OrigNativeCreateSwapChainForHwnd(
			self, unwrappedDevice, hWnd, pDesc, pFullscreenDesc, unwrappedOut, ppSwapChain);
	}

	DXGIHookState::NativeSwapChainBypassScope bypass;
	DX12MarkStage("native_swapchain_hwnd_enter");
	DXGI_SWAP_CHAIN_DESC1 localDesc1{};
	DXGI_SWAP_CHAIN_FULLSCREEN_DESC localFsDesc{};
	const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *activeFsDesc = pFullscreenDesc;
	DX12SwapChainCreateOverrides::UpscalingPlan plan{};
	const DXGI_SWAP_CHAIN_DESC1 *activeDesc1 =
		DX12SwapChainCreateOverrides::PrepareCreateSwapChainForHwndDesc(
			hWnd, pDesc, pFullscreenDesc, localDesc1, localFsDesc, &activeFsDesc, plan);
	DX12_LOG_FLUSH("DX12SwapChainCreate",
		"api=NativeCreateSwapChainForHwnd,threadId=%lu,factory=%p,queue=%p,nativeQueue=%p,hwnd=%p,width=%u,height=%u,format=%u,buffers=%u,flags=0x%x,swapEffect=%u",
		GetCurrentThreadId(), self, pDevice, unwrappedDevice, hWnd,
		activeDesc1 ? activeDesc1->Width : 0,
		activeDesc1 ? activeDesc1->Height : 0,
		activeDesc1 ? static_cast<unsigned>(activeDesc1->Format) : 0,
		activeDesc1 ? activeDesc1->BufferCount : 0,
		activeDesc1 ? activeDesc1->Flags : 0,
		activeDesc1 ? static_cast<unsigned>(activeDesc1->SwapEffect) : 0);
	IDXGIOutput *unwrappedOutput = reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput));
	const HRESULT hr = DXGIHookState::OrigNativeCreateSwapChainForHwnd(
		self, unwrappedDevice, hWnd, activeDesc1, activeFsDesc, unwrappedOutput, ppSwapChain);
	DX12MarkStage("native_swapchain_hwnd_leave");
	DX12_LOG_WARNING_FLUSH("DX12SwapChainCreate",
		"event=result,api=NativeCreateSwapChainForHwnd,threadId=%lu,hwnd=%p,hr=0x%lx,swapchain=%p",
		GetCurrentThreadId(), hWnd, static_cast<unsigned long>(hr),
		(SUCCEEDED(hr) && ppSwapChain) ? *ppSwapChain : nullptr);
	if (SUCCEEDED(hr)) {
		WrapSwapChainFromNativeFactoryHook(
			"NativeCreateSwapChainForHwnd", pDevice, unwrappedDevice, wasWrappedQueue,
			__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(ppSwapChain));
		if (ppSwapChain && *ppSwapChain)
			DX12SwapChainCreateOverrides::ApplyPostCreateUpscaling(*ppSwapChain, plan);
	}
	return hr;
}

HRESULT STDMETHODCALLTYPE DXGIHookCallbacks::HookedNativeCreateSwapChainForCoreWindow(
	IDXGIFactory2 *self, IUnknown *pDevice, IUnknown *pWindow, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
	IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain)
{
	if (!DXGIHookState::OrigNativeCreateSwapChainForCoreWindow)
		return DXGI_ERROR_INVALID_CALL;
	if (DXGIHookState::IsNativeSwapChainHookBypassed() || DX12Runtime::NativePassthrough) {
		return DXGIHookState::OrigNativeCreateSwapChainForCoreWindow(
			self, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
	}

	IUnknown *unwrappedDevice = DX12Wrapper::Unwrap(pDevice);
	const bool wasWrappedQueue = (pDevice && unwrappedDevice != pDevice);
	if (!wasWrappedQueue) {
		return DXGIHookState::OrigNativeCreateSwapChainForCoreWindow(
			self, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
	}
	if (DX12DeviceConfig::SkipSwapChainWrap()) {
		DXGIHookState::NativeSwapChainBypassScope bypass;
		IDXGIOutput *unwrappedOut = reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput));
		return DXGIHookState::OrigNativeCreateSwapChainForCoreWindow(
			self, unwrappedDevice, pWindow, pDesc, unwrappedOut, ppSwapChain);
	}

	DXGIHookState::NativeSwapChainBypassScope bypass;
	DXGI_SWAP_CHAIN_DESC1 localDesc1{};
	const DXGI_SWAP_CHAIN_DESC1 *activeDesc1 =
		DX12SwapChainCreateOverrides::PrepareSimpleSwapChainDesc1(pDesc, localDesc1);
	IDXGIOutput *unwrappedOutput = reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput));
	const HRESULT hr = DXGIHookState::OrigNativeCreateSwapChainForCoreWindow(
		self, unwrappedDevice, pWindow, activeDesc1, unwrappedOutput, ppSwapChain);
	if (SUCCEEDED(hr)) {
		WrapSwapChainFromNativeFactoryHook(
			"NativeCreateSwapChainForCoreWindow", pDevice, unwrappedDevice, wasWrappedQueue,
			__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(ppSwapChain));
	}
	return hr;
}

HRESULT STDMETHODCALLTYPE DXGIHookCallbacks::HookedNativeCreateSwapChainForComposition(
	IDXGIFactory2 *self, IUnknown *pDevice, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
	IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain)
{
	if (!DXGIHookState::OrigNativeCreateSwapChainForComposition)
		return DXGI_ERROR_INVALID_CALL;
	if (DXGIHookState::IsNativeSwapChainHookBypassed() || DX12Runtime::NativePassthrough) {
		return DXGIHookState::OrigNativeCreateSwapChainForComposition(
			self, pDevice, pDesc, pRestrictToOutput, ppSwapChain);
	}

	IUnknown *unwrappedDevice = DX12Wrapper::Unwrap(pDevice);
	const bool wasWrappedQueue = (pDevice && unwrappedDevice != pDevice);
	if (!wasWrappedQueue) {
		return DXGIHookState::OrigNativeCreateSwapChainForComposition(
			self, pDevice, pDesc, pRestrictToOutput, ppSwapChain);
	}
	if (DX12DeviceConfig::SkipSwapChainWrap()) {
		DXGIHookState::NativeSwapChainBypassScope bypass;
		IDXGIOutput *unwrappedOut = reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput));
		return DXGIHookState::OrigNativeCreateSwapChainForComposition(
			self, unwrappedDevice, pDesc, unwrappedOut, ppSwapChain);
	}

	DXGIHookState::NativeSwapChainBypassScope bypass;
	DXGI_SWAP_CHAIN_DESC1 localDesc1{};
	const DXGI_SWAP_CHAIN_DESC1 *activeDesc1 =
		DX12SwapChainCreateOverrides::PrepareSimpleSwapChainDesc1(pDesc, localDesc1);
	IDXGIOutput *unwrappedOutput = reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput));
	const HRESULT hr = DXGIHookState::OrigNativeCreateSwapChainForComposition(
		self, unwrappedDevice, activeDesc1, unwrappedOutput, ppSwapChain);
	if (SUCCEEDED(hr)) {
		WrapSwapChainFromNativeFactoryHook(
			"NativeCreateSwapChainForComposition", pDevice, unwrappedDevice, wasWrappedQueue,
			__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(ppSwapChain));
	}
	return hr;
}

void DXGIHooks::Install()
{
	AcquireSRWLockExclusive(&DXGIHookState::HookLock);
	if (DXGIHookState::HookAttempted) {
		ReleaseSRWLockExclusive(&DXGIHookState::HookLock);
		return;
	}
	DXGIHookState::HookAttempted = true;
	ReleaseSRWLockExclusive(&DXGIHookState::HookLock);

	HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
	if (!dxgi) {
		static volatile LONG deferredLogs = 0;
		if (InterlockedIncrement(&deferredLogs) <= 4)
			DX12_LOG_TEXT("dxgi.dll is not loaded yet; DXGI wrapper bootstrap deferred\n");
		AcquireSRWLockExclusive(&DXGIHookState::HookLock);
		DXGIHookState::HookAttempted = false;
		ReleaseSRWLockExclusive(&DXGIHookState::HookLock);
		return;
	}

	DX12HookManager::InstallExportHook(dxgi, "CreateDXGIFactory",
		reinterpret_cast<void**>(&DXGIHookState::OrigCreateDXGIFactory), DXGIHookCallbacks::HookedCreateDXGIFactory);
	DX12HookManager::InstallExportHook(dxgi, "CreateDXGIFactory1",
		reinterpret_cast<void**>(&DXGIHookState::OrigCreateDXGIFactory1), DXGIHookCallbacks::HookedCreateDXGIFactory1);
	DX12HookManager::InstallExportHook(dxgi, "CreateDXGIFactory2",
		reinterpret_cast<void**>(&DXGIHookState::OrigCreateDXGIFactory2), DXGIHookCallbacks::HookedCreateDXGIFactory2);
	InstallNativeFactorySwapChainHooks(dxgi);
}

void DXGIHooks::Shutdown()
{
}


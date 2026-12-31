#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "DX12LoadLibraryRedirect.h"
#include "DX12ExtraLibraries.h"
#include <Shlwapi.h>
#include <intrin.h>
#include <algorithm>
#include <crtdbg.h>
#include <stdlib.h>

static std::atomic<bool> gD3D12ProxyRuntimeInitialized{false};
static std::atomic<bool> gDeferredInitPending{false};
static INIT_ONCE gDeferredInitOnce = INIT_ONCE_STATIC_INIT;
static HINSTANCE gDeferredProxyModule = nullptr;
static wchar_t gDeferredProxyPath[MAX_PATH] = {};
static wchar_t gDeferredProcessPath[MAX_PATH] = {};
static wchar_t gDeferredReason[256] = {};
static SRWLOCK gD3D12ProxyLoadLock = SRWLOCK_INIT;

static BOOL CALLBACK RunDeferredProxyInit(PINIT_ONCE, PVOID, PVOID*)
{
	HINSTANCE module = gDeferredProxyModule;
	if (!module)
		return TRUE;
	D3D12ProxyRuntime::Initialize(module);
	DX12_LOG_FLUSH("DX12Bootstrap",
		"event=attach,threadId=%lu,proxy=\"%S\",process=\"%S\",reason=\"%S\"",
		GetCurrentThreadId(), gDeferredProxyPath, gDeferredProcessPath, gDeferredReason);
	gDeferredInitPending.store(false, std::memory_order_release);
	return TRUE;
}

FARPROC D3D12ProxyRuntime::GetRealProc(const char *name)
{
	HMODULE module = D3D12ProxyRuntime::LoadRealD3D12();
	if (!module)
		return nullptr;

	FARPROC proc = GetProcAddress(module, name);
	if (!proc)
		DX12_LOG_TEXT("Failed to resolve real d3d12 export %s, error=%lu\n", name, GetLastError());
	return proc;
}

FARPROC D3D12ProxyRuntime::GetRealProc(WORD ordinal)
{
	HMODULE module = D3D12ProxyRuntime::LoadRealD3D12();
	if (!module)
		return nullptr;

	FARPROC proc = GetProcAddress(module, MAKEINTRESOURCEA(ordinal));
	if (!proc)
		DX12_LOG_TEXT("Failed to resolve real d3d12 ordinal %u, error=%lu\n", ordinal, GetLastError());
	return proc;
}

UINT_PTR D3D12ProxyRuntime::CallRealProc(const char *name,
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	FARPROC proc = GetRealProc(name);
	if (!proc)
		return static_cast<UINT_PTR>(E_FAIL);

	return reinterpret_cast<D3D12ProxySignatures::Generic>(proc)(a1, a2, a3, a4, a5, a6, a7, a8);
}

UINT_PTR D3D12ProxyRuntime::CallRealProc(WORD ordinal,
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	FARPROC proc = GetRealProc(ordinal);
	if (!proc)
		return static_cast<UINT_PTR>(E_FAIL);

	return reinterpret_cast<D3D12ProxySignatures::Generic>(proc)(a1, a2, a3, a4, a5, a6, a7, a8);
}

HMODULE D3D12ProxyRuntime::LoadRealD3D12()
{
	EnsureInitialized();
	AcquireSRWLockExclusive(&gD3D12ProxyLoadLock);
	if (D3D12ProxyState::RealD3D12) {
		HMODULE module = D3D12ProxyState::RealD3D12;
		ReleaseSRWLockExclusive(&gD3D12ProxyLoadLock);
		return module;
	}

	wchar_t selfPath[MAX_PATH] = {};
	HMODULE selfModule = DX12RuntimeState::GetModule();
	if (!selfModule) {
		GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&D3D12ProxyRuntime::LoadRealD3D12), &selfModule);
	}
	if (selfModule)
		GetModuleFileNameW(selfModule, selfPath, MAX_PATH);

	std::wstring targetPath;
	bool usedCustom = false;
	bool blockedSelf = false;
	if (!ResolveTargetPath(selfPath, nullptr, &targetPath, &usedCustom, &blockedSelf)) {
		ReleaseSRWLockExclusive(&gD3D12ProxyLoadLock);
		return nullptr;
	}
	if (blockedSelf) {
		DX12_LOG_WARNING("D3D12Proxy", "\"event\":\"proxy_d3d12_self_blocked\"");
	}

	HMODULE module = nullptr;
	{
		// Never let our own LoadLibraryExW redirect bounce LoadRealD3D12 back to ourselves.
		DX12LoadLibraryRedirectSuppressScope suppressRedirect;
		module = LoadLibraryW(targetPath.c_str());
		if (module && selfModule && module == selfModule) {
			FreeLibrary(module);
			module = nullptr;
			DX12_LOG_WARNING("D3D12Proxy", "\"event\":\"proxy_d3d12_self_handle_blocked\"");
		}
		if (!module && usedCustom) {
			wchar_t fallbackPath[MAX_PATH] = {};
			if (GetSystemDirectoryW(fallbackPath, MAX_PATH)) {
				PathAppendW(fallbackPath, L"d3d12.dll");
				module = LoadLibraryW(fallbackPath);
				targetPath = fallbackPath;
			}
		}
	}
	if (!module) {
		DX12_LOG_TEXT("Failed to load real d3d12.dll from %S, error=%lu\n", targetPath.c_str(), GetLastError());
		ReleaseSRWLockExclusive(&gD3D12ProxyLoadLock);
		return nullptr;
	}

	D3D12ProxyState::OrigCreateDevice = reinterpret_cast<D3D12ProxySignatures::CreateDevice>(
		GetProcAddress(module, "D3D12CreateDevice"));
	D3D12ProxyState::OrigGetDebugInterface = reinterpret_cast<D3D12ProxySignatures::GetDebugInterface>(
		GetProcAddress(module, "D3D12GetDebugInterface"));
	D3D12ProxyState::OrigSerializeRootSignature = reinterpret_cast<D3D12ProxySignatures::SerializeRootSignature>(
		GetProcAddress(module, "D3D12SerializeRootSignature"));
	D3D12ProxyState::OrigCreateRootSignatureDeserializer =
		reinterpret_cast<D3D12ProxySignatures::CreateRootSignatureDeserializer>(
			GetProcAddress(module, "D3D12CreateRootSignatureDeserializer"));
	D3D12ProxyState::OrigSerializeVersionedRootSignature =
		reinterpret_cast<D3D12ProxySignatures::SerializeVersionedRootSignature>(
		GetProcAddress(module, "D3D12SerializeVersionedRootSignature"));
	D3D12ProxyState::OrigCreateVersionedRootSignatureDeserializer =
		reinterpret_cast<D3D12ProxySignatures::CreateVersionedRootSignatureDeserializer>(
			GetProcAddress(module, "D3D12CreateVersionedRootSignatureDeserializer"));
	D3D12ProxyState::OrigEnableExperimentalFeatures =
		reinterpret_cast<D3D12ProxySignatures::EnableExperimentalFeatures>(
		GetProcAddress(module, "D3D12EnableExperimentalFeatures"));
	D3D12ProxyState::OrigGetInterface = reinterpret_cast<D3D12ProxySignatures::GetInterface>(
		GetProcAddress(module, "D3D12GetInterface"));
	D3D12ProxyState::RealD3D12 = module;

	DX12_LOG_TEXT("Loaded real d3d12.dll: %p\n", D3D12ProxyState::RealD3D12);
	ReleaseSRWLockExclusive(&gD3D12ProxyLoadLock);
	return module;
}

void D3D12ProxyRuntime::DeferInitialize(
	HINSTANCE module, const wchar_t *proxyPath, const wchar_t *processPath, const wchar_t *reason)
{
	gDeferredProxyModule = module;
	wcsncpy_s(gDeferredProxyPath, ARRAYSIZE(gDeferredProxyPath), proxyPath ? proxyPath : L"", _TRUNCATE);
	wcsncpy_s(gDeferredProcessPath, ARRAYSIZE(gDeferredProcessPath), processPath ? processPath : L"", _TRUNCATE);
	wcsncpy_s(gDeferredReason, ARRAYSIZE(gDeferredReason), reason ? reason : L"", _TRUNCATE);
	gDeferredInitOnce = INIT_ONCE_STATIC_INIT;
	DX12Runtime::EnsureDeferredInit = module ? &D3D12ProxyRuntime::EnsureInitialized : nullptr;
	gDeferredInitPending.store(module != nullptr, std::memory_order_release);
}

void D3D12ProxyRuntime::EnsureInitialized()
{
	if (gD3D12ProxyRuntimeInitialized.load(std::memory_order_acquire))
		return;
	if (!gDeferredInitPending.load(std::memory_order_acquire))
		return;
	static thread_local bool tInEnsureInit = false;
	if (tInEnsureInit)
		return;
	tInEnsureInit = true;
	InitOnceExecuteOnce(&gDeferredInitOnce, RunDeferredProxyInit, nullptr, nullptr);
	tInEnsureInit = false;
}

bool D3D12ProxyRuntime::IsDeferredInitPending() noexcept
{
	return gDeferredInitPending.load(std::memory_order_acquire);
}

void D3D12ProxyRuntime::Initialize(HINSTANCE module)
{
	DX12Runtime::Initialize(module, D3D12ProxyRuntime::LoadRealD3D12);
	gD3D12ProxyRuntimeInitialized.store(true, std::memory_order_release);
	gDeferredInitPending.store(false, std::memory_order_release);
}

void D3D12ProxyRuntime::Shutdown()
{
	gDeferredInitPending.store(false, std::memory_order_release);
	DX12Runtime::Shutdown();
	UnloadRealD3D12();
	gD3D12ProxyRuntimeInitialized.store(false, std::memory_order_release);
}

void D3D12ProxyRuntime::UnloadRealD3D12()
{
	AcquireSRWLockExclusive(&gD3D12ProxyLoadLock);
	if (D3D12ProxyState::RealD3D12) {
		FreeLibrary(D3D12ProxyState::RealD3D12);
		D3D12ProxyState::RealD3D12 = nullptr;
	}
	ReleaseSRWLockExclusive(&gD3D12ProxyLoadLock);
}

extern "C" HRESULT WINAPI D3D12CreateDevice(
	IUnknown *adapter, D3D_FEATURE_LEVEL minimumFeatureLevel, REFIID riid, void **device)
{
	try {
		DX12_PROF_CREATE_SCOPE(ProxyDeviceCreate, Original);
		const void *callerAddr = _ReturnAddress();
		const bool isMainAppCaller = DX12ExtraLibraries::IsMainApplicationCaller(callerAddr);
		const bool leavePrivateUnwrapped =
			!isMainAppCaller && DX12ExtraLibraries::ShouldLeaveCreatedDeviceUnwrappedForCaller(callerAddr);
		DX12ExtraLibraries::MainDeviceCreateScope mainCreateScope(isMainAppCaller);

		D3D12ProxyRuntime::LoadRealD3D12();
		if (!D3D12ProxyState::OrigCreateDevice) {
			if (device)
				*device = nullptr;
			return E_FAIL;
		}
		DX12_LOG_FLUSH("D3D12CreateDevice",
			"event=enter,threadId=%lu,adapter=%p,minFeature=0x%x,outputRequested=%s",
			GetCurrentThreadId(), adapter, minimumFeatureLevel, device ? "true" : "false");
		HRESULT hr = D3D12ProxyState::OrigCreateDevice(
			DX12Wrapper::Unwrap(adapter), minimumFeatureLevel, riid, device);
		void *nativeDevice = SUCCEEDED(hr) && device ? *device : nullptr;
		const bool wrapped = SUCCEEDED(hr) && !DX12Runtime::NativePassthrough && !leavePrivateUnwrapped &&
			DX12Wrapper::WrapD3D12DeviceResult(riid, device);
		if (wrapped && device && *device)
			DX12ExtraLibraries::NotifyPrimaryDeviceWrapped();
		DX12_LOG_WARNING_FLUSH("D3D12CreateDevice",
			"event=leave,threadId=%lu,hr=0x%lx,native=%p,returned=%p,wrapped=%s,privateHelperBypass=%s",
			GetCurrentThreadId(), hr, nativeDevice, SUCCEEDED(hr) && device ? *device : nullptr,
			wrapped ? "true" : "false", leavePrivateUnwrapped ? "true" : "false");
		return hr;
	} catch (...) {
		if (device)
			*device = nullptr;
		return E_FAIL;
	}
}

extern "C" HRESULT WINAPI D3D12GetDebugInterface(REFIID riid, void **debug)
{
	try {
		DX12_PROF_CREATE_SCOPE(ProxyMisc, Original);
		D3D12ProxyRuntime::LoadRealD3D12();
		if (!D3D12ProxyState::OrigGetDebugInterface) {
			if (debug)
				*debug = nullptr;
			return E_FAIL;
		}
		HRESULT hr = D3D12ProxyState::OrigGetDebugInterface(riid, debug);
		DX12_LOG("D3D12GetDebugInterface",
			"hr=0x%lx,debug=%p", hr, debug ? *debug : nullptr);
		if (SUCCEEDED(hr) && !DX12Runtime::NativePassthrough)
			DX12Wrapper::WrapD3D12DebugInterfaceResult(riid, debug);
		return hr;
	} catch (...) {
		if (debug)
			*debug = nullptr;
		return E_FAIL;
	}
}

extern "C" HRESULT WINAPI D3D12SerializeRootSignature(
	const D3D12_ROOT_SIGNATURE_DESC *desc, D3D_ROOT_SIGNATURE_VERSION version,
	ID3DBlob **blob, ID3DBlob **errorBlob)
{
	DX12_PROF_CREATE_SCOPE(RootSignatureSerializeProxy, Original);
	D3D12ProxyRuntime::LoadRealD3D12();
	if (!D3D12ProxyState::OrigSerializeRootSignature)
		return E_FAIL;
	HRESULT hr = D3D12ProxyState::OrigSerializeRootSignature(desc, version, blob, errorBlob);
	DX12_LOG("D3D12SerializeRootSignature",
		"version=%u,hr=0x%lx", static_cast<UINT>(version), hr);
	return hr;
}

extern "C" HRESULT WINAPI D3D12CreateRootSignatureDeserializer(
	LPCVOID srcData, SIZE_T srcDataSize, REFIID riid, void **rootSignatureDeserializer)
{
	DX12_PROF_CREATE_SCOPE(ProxyMisc, Original);
	D3D12ProxyRuntime::LoadRealD3D12();
	if (!D3D12ProxyState::OrigCreateRootSignatureDeserializer)
		return E_FAIL;
	HRESULT hr = D3D12ProxyState::OrigCreateRootSignatureDeserializer(
		srcData, srcDataSize, riid, rootSignatureDeserializer);
	DX12_LOG("D3D12CreateRootSignatureDeserializer",
		"size=%llu,hr=0x%lx,object=%p",
		static_cast<unsigned long long>(srcDataSize), hr,
		rootSignatureDeserializer ? *rootSignatureDeserializer : nullptr);
	return hr;
}

extern "C" HRESULT WINAPI D3D12SerializeVersionedRootSignature(
	const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc, ID3DBlob **blob, ID3DBlob **errorBlob)
{
	DX12_PROF_CREATE_SCOPE(RootSignatureSerializeProxy, Original);
	D3D12ProxyRuntime::LoadRealD3D12();
	if (!D3D12ProxyState::OrigSerializeVersionedRootSignature)
		return E_FAIL;
	HRESULT hr = D3D12ProxyState::OrigSerializeVersionedRootSignature(desc, blob, errorBlob);
	DX12_LOG("D3D12SerializeVersionedRootSignature", "hr=0x%lx", hr);
	return hr;
}

extern "C" HRESULT WINAPI D3D12CreateVersionedRootSignatureDeserializer(
	LPCVOID srcData, SIZE_T srcDataSize, REFIID riid, void **rootSignatureDeserializer)
{
	DX12_PROF_CREATE_SCOPE(ProxyMisc, Original);
	D3D12ProxyRuntime::LoadRealD3D12();
	if (!D3D12ProxyState::OrigCreateVersionedRootSignatureDeserializer)
		return E_FAIL;
	HRESULT hr = D3D12ProxyState::OrigCreateVersionedRootSignatureDeserializer(
		srcData, srcDataSize, riid, rootSignatureDeserializer);
	DX12_LOG("D3D12CreateVersionedRootSignatureDeserializer",
		"size=%llu,hr=0x%lx,object=%p",
		static_cast<unsigned long long>(srcDataSize), hr,
		rootSignatureDeserializer ? *rootSignatureDeserializer : nullptr);
	return hr;
}

extern "C" HRESULT WINAPI D3D12EnableExperimentalFeatures(
	UINT numFeatures, const IID *featureIIDs, void *configurationStructs, UINT *configurationStructSizes)
{
	DX12_PROF_CREATE_SCOPE(ProxyMisc, Original);
	D3D12ProxyRuntime::LoadRealD3D12();
	if (!D3D12ProxyState::OrigEnableExperimentalFeatures)
		return E_FAIL;
	HRESULT hr = D3D12ProxyState::OrigEnableExperimentalFeatures(
		numFeatures, featureIIDs, configurationStructs, configurationStructSizes);
	DX12_LOG("D3D12EnableExperimentalFeatures",
		"features=%u,hr=0x%lx", numFeatures, hr);
	return hr;
}

extern "C" HRESULT WINAPI D3D12GetInterface(REFCLSID clsid, REFIID riid, void **object)
{
	try {
		DX12_PROF_CREATE_SCOPE(ProxyMisc, Original);
		D3D12ProxyRuntime::LoadRealD3D12();
		if (!D3D12ProxyState::OrigGetInterface) {
			if (object)
				*object = nullptr;
			return E_NOINTERFACE;
		}
		HRESULT hr = D3D12ProxyState::OrigGetInterface(clsid, riid, object);
		DX12_LOG("D3D12GetInterface",
			"clsid=%p,riid=%p,hr=0x%lx,object=%p",
			&clsid, &riid, hr, object ? *object : nullptr);
		if (SUCCEEDED(hr) && !DX12Runtime::NativePassthrough &&
			!DX12Wrapper::WrapD3D12DeviceFactoryResult(riid, object))
			DX12Wrapper::WrapD3D12AuxiliaryResult(riid, object);
		return hr;
	} catch (...) {
		if (object)
			*object = nullptr;
		return E_FAIL;
	}
}

extern "C" UINT_PTR WINAPI D3D12Ordinal99(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc(static_cast<WORD>(99), a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI SetAppCompatStringPointer(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("SetAppCompatStringPointer", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI D3D12CoreCreateLayeredDevice(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("D3D12CoreCreateLayeredDevice", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI D3D12CoreGetLayeredDeviceSize(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("D3D12CoreGetLayeredDeviceSize", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI D3D12CoreRegisterLayers(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("D3D12CoreRegisterLayers", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI D3D12DeviceRemovedExtendedData(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("D3D12DeviceRemovedExtendedData", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI D3D12PIXEventsReplaceBlock(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("D3D12PIXEventsReplaceBlock", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI D3D12PIXGetThreadInfo(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("D3D12PIXGetThreadInfo", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" UINT_PTR WINAPI D3D12PIXNotifyWakeFromFenceSignal(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("D3D12PIXNotifyWakeFromFenceSignal", a1, a2, a3, a4, a5, a6, a7, a8);
}

extern "C" void WINAPI D3D12PIXReportCounter(PCWSTR name, float value)
{
	FARPROC proc = D3D12ProxyRuntime::GetRealProc("D3D12PIXReportCounter");
	if (!proc)
		return;
	using ReportCounterFn = void(WINAPI *)(PCWSTR, float);
	reinterpret_cast<ReportCounterFn>(proc)(name, value);
}

extern "C" UINT_PTR WINAPI GetBehaviorValue(
	UINT_PTR a1, UINT_PTR a2, UINT_PTR a3, UINT_PTR a4,
	UINT_PTR a5, UINT_PTR a6, UINT_PTR a7, UINT_PTR a8)
{
	return D3D12ProxyRuntime::CallRealProc("GetBehaviorValue", a1, a2, a3, a4, a5, a6, a7, a8);
}

namespace
{
	// Only redirect the executable's creation entry points. Process-wide export
	// detours would also wrap Streamline's private devices and reintroduce hook
	// chain conflicts. Fixed storage keeps attach/detach free of allocation.
	struct D3D12ImportRedirect
	{
		void **slot = nullptr;
		void *original = nullptr;
		void *replacement = nullptr;
	};
	D3D12ImportRedirect gImportRedirects[64] = {};
	size_t gImportRedirectCount = 0;

	bool ImageRangeValid(DWORD rva, size_t bytes, DWORD imageSize)
	{
		return rva < imageSize && bytes <= imageSize - rva;
	}

	const char *ImageString(BYTE *base, DWORD rva, DWORD imageSize)
	{
		if (!ImageRangeValid(rva, 1, imageSize))
			return nullptr;
		const char *text = reinterpret_cast<const char*>(base + rva);
		return memchr(text, '\0', imageSize - rva) ? text : nullptr;
	}

	void *CreationImportTarget(BYTE *base, ULONGLONG lookup, DWORD imageSize)
	{
		if (IMAGE_SNAP_BY_ORDINAL64(lookup)) {
			switch (IMAGE_ORDINAL64(lookup)) {
			case 101: return reinterpret_cast<void*>(&D3D12CreateDevice);
			case 102: return reinterpret_cast<void*>(&D3D12GetDebugInterface);
			case 110: return reinterpret_cast<void*>(&D3D12GetInterface);
			default: return nullptr;
			}
		}
		if (lookup > MAXDWORD - sizeof(WORD))
			return nullptr;
		const char *name = ImageString(base, static_cast<DWORD>(lookup) + sizeof(WORD), imageSize);
		if (!name)
			return nullptr;
		if (strcmp(name, "D3D12CreateDevice") == 0)
			return reinterpret_cast<void*>(&D3D12CreateDevice);
		if (strcmp(name, "D3D12GetDebugInterface") == 0)
			return reinterpret_cast<void*>(&D3D12GetDebugInterface);
		if (strcmp(name, "D3D12GetInterface") == 0)
			return reinterpret_cast<void*>(&D3D12GetInterface);
		return nullptr;
	}

	void RedirectMainD3D12Imports()
	{
		BYTE *base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
		if (!base)
			return;
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0)
			return;
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
			return;
		const DWORD size = nt->OptionalHeader.SizeOfImage;
		if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT)
			return;
		const auto directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!directory.VirtualAddress || !ImageRangeValid(directory.VirtualAddress, directory.Size, size))
			return;
		wchar_t systemPath[MAX_PATH] = {};
		if (!GetSystemDirectoryW(systemPath, ARRAYSIZE(systemPath)) || !PathAppendW(systemPath, L"d3d12.dll"))
			return;
		HMODULE systemD3D12 = GetModuleHandleW(systemPath);
		if (!systemD3D12)
			return;
		const auto *imports = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
		for (size_t i = 0; i < directory.Size / sizeof(*imports) && imports[i].Name; ++i) {
			const auto &entry = imports[i];
			const char *name = ImageString(base, entry.Name, size);
			if (!name || _stricmp(name, "d3d12.dll") != 0)
				continue;
			// With no lookup table, a bound IAT contains addresses, not import
			// names. Never guess which entry point an arbitrary address denotes.
			if (!entry.OriginalFirstThunk || !entry.FirstThunk)
				continue;
			for (size_t index = 0; ; ++index) {
				const size_t offset = index * sizeof(IMAGE_THUNK_DATA64);
				if (!ImageRangeValid(entry.OriginalFirstThunk, offset + sizeof(IMAGE_THUNK_DATA64), size) ||
					!ImageRangeValid(entry.FirstThunk, offset + sizeof(IMAGE_THUNK_DATA64), size))
					break;
				const auto *lookup = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + entry.OriginalFirstThunk);
				if (!lookup[index].u1.AddressOfData)
					break;
				void *target = CreationImportTarget(base, lookup[index].u1.AddressOfData, size);
				if (!target)
					continue;
				void **slot = reinterpret_cast<void**>(base + entry.FirstThunk + offset);
				if (*slot == target)
					continue; // Already bound to our proxy by the Windows loader.
				const ULONGLONG importLookup = lookup[index].u1.AddressOfData;
				const char *importName = IMAGE_SNAP_BY_ORDINAL64(importLookup) ?
					MAKEINTRESOURCEA(IMAGE_ORDINAL64(importLookup)) :
					ImageString(base, static_cast<DWORD>(importLookup) + sizeof(WORD), size);
				void *expected = reinterpret_cast<void*>(GetProcAddress(systemD3D12, importName));
				if (*slot != expected) {
					DX12_LOG_FLUSH("DX12ImportRedirect", "event=foreign_hook_preserved,slot=%p,current=%p", slot, *slot);
					continue;
				}
				if (gImportRedirectCount == ARRAYSIZE(gImportRedirects))
					break;
				DWORD protection = 0;
				if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) {
					DX12_LOG_FLUSH("DX12ImportRedirect", "event=protect_failed,error=%lu", GetLastError());
					continue;
				}
				void *original = InterlockedCompareExchangePointer(slot, target, expected);
				const bool installed = original == expected;
				if (installed)
					gImportRedirects[gImportRedirectCount++] = {slot, original, target};
				DWORD ignored = 0;
				const BOOL restored = VirtualProtect(slot, sizeof(*slot), protection, &ignored);
				if (!installed) {
					DX12_LOG_FLUSH("DX12ImportRedirect", "event=concurrent_hook_preserved,slot=%p", slot);
					continue;
				}
				DX12_LOG_FLUSH("DX12ImportRedirect",
					"event=installed,slot=%p,original=%p,target=%p,byOrdinal=%s,protectionRestored=%s",
					slot, original, target, IMAGE_SNAP_BY_ORDINAL64(lookup[index].u1.Ordinal) ? "true" : "false",
					restored ? "true" : "false");
			}
		}
		DX12_LOG_FLUSH("DX12ImportRedirect", "event=complete,count=%llu,scope=main_executable_creation_imports",
			static_cast<unsigned long long>(gImportRedirectCount));
	}

	void RestoreMainD3D12Imports()
	{
		// A transient protection failure keeps its record for one more pass.
		for (unsigned pass = 0; pass != 2 && gImportRedirectCount != 0; ++pass) {
			for (size_t index = gImportRedirectCount; index != 0; --index) {
				auto &entry = gImportRedirects[index - 1];
				DWORD protection = 0;
				if (!VirtualProtect(entry.slot, sizeof(*entry.slot), PAGE_READWRITE, &protection)) {
					DX12_LOG_FLUSH("DX12ImportRedirect", "event=restore_protect_failed,slot=%p,error=%lu",
						entry.slot, GetLastError());
					continue;
				}
				// Preserve any newer hook that already replaced this redirect.
				InterlockedCompareExchangePointer(entry.slot, entry.original, entry.replacement);
				DWORD ignored = 0;
				VirtualProtect(entry.slot, sizeof(*entry.slot), protection, &ignored);
				entry = {};
			}
			const auto end = std::remove_if(gImportRedirects, gImportRedirects + gImportRedirectCount,
				[](const D3D12ImportRedirect &entry) { return entry.slot == nullptr; });
			gImportRedirectCount = static_cast<size_t>(end - gImportRedirects);
		}
	}

	// Pre-Streamline main-thread bootstrap for [System] extra_libraries:
	// Engine/app modules load d3d12.dll shortly before dxgi.dll and interposers
	// (e.g. sl.interposer.dll -> sl.common.dll -> sl.dlss.dll). Background
	// WorkerThread initialization can race against the main thread and load
	// extra_libraries after interposers are already in memory. Redirecting
	// main-exe / engine LoadLibrary* IAT slots in DllMain catches the very next
	// LoadLibrary* call outside the Loader Lock and runs EnsureInitialized()
	// synchronously before downstream graphics middleware loads.
	struct BootstrapImportRedirect
	{
		HMODULE module = nullptr;
		void **slot = nullptr;
		void *original = nullptr;
		void *replacement = nullptr;
	};
	BootstrapImportRedirect gLoadLibBootstrapRedirects[32] = {};
	size_t gLoadLibBootstrapCount = 0;
	SRWLOCK gLoadLibBootstrapLock = SRWLOCK_INIT;
	INIT_ONCE gLoadLibBootstrapOnce = INIT_ONCE_STATIC_INIT;

	using FnLoadLibraryW = HMODULE (WINAPI *)(LPCWSTR);
	using FnLoadLibraryA = HMODULE (WINAPI *)(LPCSTR);
	using FnLoadLibraryExW = HMODULE (WINAPI *)(LPCWSTR, HANDLE, DWORD);
	using FnLoadLibraryExA = HMODULE (WINAPI *)(LPCSTR, HANDLE, DWORD);

	FnLoadLibraryW gOrigBootstrapLoadLibraryW = nullptr;
	FnLoadLibraryA gOrigBootstrapLoadLibraryA = nullptr;
	FnLoadLibraryExW gOrigBootstrapLoadLibraryExW = nullptr;
	FnLoadLibraryExA gOrigBootstrapLoadLibraryExA = nullptr;

	void RestoreEarlyLoadLibraryBootstrap()
	{
		BootstrapImportRedirect pending[ARRAYSIZE(gLoadLibBootstrapRedirects)] = {};
		size_t count = 0;
		AcquireSRWLockExclusive(&gLoadLibBootstrapLock);
		count = gLoadLibBootstrapCount;
		for (size_t i = 0; i < count; ++i) {
			pending[i] = gLoadLibBootstrapRedirects[i];
			gLoadLibBootstrapRedirects[i] = {};
		}
		gLoadLibBootstrapCount = 0;
		ReleaseSRWLockExclusive(&gLoadLibBootstrapLock);

		for (size_t index = count; index != 0; --index) {
			const auto &entry = pending[index - 1];
			if (!entry.slot)
				continue;
			// Verify the target module is still mapped at entry.slot (avoids
			// touching unmapped memory if a secondary module unloaded early).
			HMODULE owner = nullptr;
			if (entry.module && (!GetModuleHandleExW(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(entry.slot), &owner) || owner != entry.module)) {
				continue;
			}
			DWORD protection = 0;
			if (VirtualProtect(entry.slot, sizeof(*entry.slot), PAGE_READWRITE, &protection)) {
				InterlockedCompareExchangePointer(entry.slot, entry.original, entry.replacement);
				DWORD ignored = 0;
				VirtualProtect(entry.slot, sizeof(*entry.slot), protection, &ignored);
			}
		}
	}

	BOOL CALLBACK ExecuteEarlyLoadLibraryBootstrapOnce(PINIT_ONCE, PVOID, PVOID*)
	{
		RestoreEarlyLoadLibraryBootstrap();
		D3D12ProxyRuntime::EnsureInitialized();
		return TRUE;
	}

	void TriggerEarlyLoadLibraryBootstrap()
	{
		static thread_local bool tInBootstrap = false;
		if (tInBootstrap)
			return;
		tInBootstrap = true;
		InitOnceExecuteOnce(&gLoadLibBootstrapOnce, ExecuteEarlyLoadLibraryBootstrapOnce, nullptr, nullptr);
		tInBootstrap = false;
	}

	HMODULE WINAPI BootstrapLoadLibraryW(LPCWSTR lpLibFileName)
	{
		TriggerEarlyLoadLibraryBootstrap();
		return gOrigBootstrapLoadLibraryW ? gOrigBootstrapLoadLibraryW(lpLibFileName) : LoadLibraryW(lpLibFileName);
	}

	HMODULE WINAPI BootstrapLoadLibraryA(LPCSTR lpLibFileName)
	{
		TriggerEarlyLoadLibraryBootstrap();
		return gOrigBootstrapLoadLibraryA ? gOrigBootstrapLoadLibraryA(lpLibFileName) : LoadLibraryA(lpLibFileName);
	}

	HMODULE WINAPI BootstrapLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
	{
		TriggerEarlyLoadLibraryBootstrap();
		return gOrigBootstrapLoadLibraryExW ? gOrigBootstrapLoadLibraryExW(lpLibFileName, hFile, dwFlags) : LoadLibraryExW(lpLibFileName, hFile, dwFlags);
	}

	HMODULE WINAPI BootstrapLoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
	{
		TriggerEarlyLoadLibraryBootstrap();
		return gOrigBootstrapLoadLibraryExA ? gOrigBootstrapLoadLibraryExA(lpLibFileName, hFile, dwFlags) : LoadLibraryExA(lpLibFileName, hFile, dwFlags);
	}

	bool HasConfiguredExtraLibrariesLite(const wchar_t *configPath)
	{
		if (!configPath || !configPath[0])
			return false;
		HANDLE file = CreateFileW(configPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return false;
		LARGE_INTEGER fullSize{};
		bool found = false;
		constexpr LONGLONG kMaxLiteIniBytes = 4LL * 1024 * 1024;
		if (GetFileSizeEx(file, &fullSize) && fullSize.QuadPart > 0 && fullSize.QuadPart <= kMaxLiteIniBytes) {
			const DWORD fileSize = static_cast<DWORD>(fullSize.QuadPart);
			char *buf = new (std::nothrow) char[static_cast<size_t>(fileSize) + 1];
			if (buf) {
				DWORD bytesRead = 0;
				if (ReadFile(file, buf, fileSize, &bytesRead, nullptr) && bytesRead > 0) {
					buf[bytesRead] = '\0';
					const char *cursor = buf;
					if (bytesRead >= 3 &&
						static_cast<unsigned char>(cursor[0]) == 0xEF &&
						static_cast<unsigned char>(cursor[1]) == 0xBB &&
						static_cast<unsigned char>(cursor[2]) == 0xBF) {
						cursor += 3;
					}
					while (const char *section = find_ini_section_lite(cursor, "system")) {
						char val[1024] = {};
						if (find_ini_setting_lite(section, "extra_libraries", val, sizeof(val))) {
							for (const char *p = val; *p; ++p) {
								if (*p != ' ' && *p != '\t' && *p != ';' && *p != '"') {
									found = true;
									break;
								}
							}
							if (found)
								break;
						}
						cursor = section;
					}
				}
				delete [] buf;
			}
		}
		CloseHandle(file);
		return found;
	}

	bool IsLoaderImportDescriptorName(const char *dllName)
	{
		if (!dllName)
			return false;
		return _stricmp(dllName, "kernel32.dll") == 0 ||
			_stricmp(dllName, "kernelbase.dll") == 0 ||
			_strnicmp(dllName, "api-ms-win-core-libraryloader-", 30) == 0;
	}

	void RedirectModuleLoadLibraryImports(HMODULE targetMod)
	{
		BYTE *base = reinterpret_cast<BYTE*>(targetMod);
		if (!base)
			return;
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0)
			return;
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
			return;
		const DWORD size = nt->OptionalHeader.SizeOfImage;
		if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT)
			return;
		const auto directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!directory.VirtualAddress || !ImageRangeValid(directory.VirtualAddress, directory.Size, size))
			return;

		const auto *imports = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
		for (size_t i = 0; i < directory.Size / sizeof(*imports) && imports[i].Name; ++i) {
			const auto &entry = imports[i];
			const char *dllName = ImageString(base, entry.Name, size);
			if (!IsLoaderImportDescriptorName(dllName))
				continue;
			if (!entry.OriginalFirstThunk || !entry.FirstThunk)
				continue;

			for (size_t index = 0; ; ++index) {
				const size_t offset = index * sizeof(IMAGE_THUNK_DATA64);
				if (!ImageRangeValid(entry.OriginalFirstThunk, offset + sizeof(IMAGE_THUNK_DATA64), size) ||
					!ImageRangeValid(entry.FirstThunk, offset + sizeof(IMAGE_THUNK_DATA64), size))
					break;
				const auto *lookup = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + entry.OriginalFirstThunk);
				if (!lookup[index].u1.AddressOfData)
					break;
				if (IMAGE_SNAP_BY_ORDINAL64(lookup[index].u1.AddressOfData))
					continue;
				if (lookup[index].u1.AddressOfData > MAXDWORD - sizeof(WORD))
					continue;
				const char *fnName = ImageString(base, static_cast<DWORD>(lookup[index].u1.AddressOfData) + sizeof(WORD), size);
				if (!fnName)
					continue;

				void *replacement = nullptr;
				void **origStore = nullptr;
				if (strcmp(fnName, "LoadLibraryW") == 0) {
					replacement = reinterpret_cast<void*>(&BootstrapLoadLibraryW);
					origStore = reinterpret_cast<void**>(&gOrigBootstrapLoadLibraryW);
				} else if (strcmp(fnName, "LoadLibraryA") == 0) {
					replacement = reinterpret_cast<void*>(&BootstrapLoadLibraryA);
					origStore = reinterpret_cast<void**>(&gOrigBootstrapLoadLibraryA);
				} else if (strcmp(fnName, "LoadLibraryExW") == 0) {
					replacement = reinterpret_cast<void*>(&BootstrapLoadLibraryExW);
					origStore = reinterpret_cast<void**>(&gOrigBootstrapLoadLibraryExW);
				} else if (strcmp(fnName, "LoadLibraryExA") == 0) {
					replacement = reinterpret_cast<void*>(&BootstrapLoadLibraryExA);
					origStore = reinterpret_cast<void**>(&gOrigBootstrapLoadLibraryExA);
				} else {
					continue;
				}

				if (gLoadLibBootstrapCount >= ARRAYSIZE(gLoadLibBootstrapRedirects))
					return;

				void **slot = reinterpret_cast<void**>(base + entry.FirstThunk + offset);
				void *current = *slot;
				if (!current || current == replacement)
					continue;

				if (!*origStore)
					*origStore = current;

				DWORD protection = 0;
				if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection))
					continue;
				void *prev = InterlockedCompareExchangePointer(slot, replacement, current);
				if (prev == current)
					gLoadLibBootstrapRedirects[gLoadLibBootstrapCount++] = {targetMod, slot, current, replacement};
				DWORD ignored = 0;
				VirtualProtect(slot, sizeof(*slot), protection, &ignored);
			}
		}
	}

	void RedirectEarlyLoadLibraryBootstrap()
	{
		HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
		HMODULE mainExe = GetModuleHandleW(nullptr);
		HMODULE unityPlayer = GetModuleHandleW(L"UnityPlayer.dll");
		if (kernel32) {
			gOrigBootstrapLoadLibraryW = reinterpret_cast<FnLoadLibraryW>(GetProcAddress(kernel32, "LoadLibraryW"));
			gOrigBootstrapLoadLibraryA = reinterpret_cast<FnLoadLibraryA>(GetProcAddress(kernel32, "LoadLibraryA"));
			gOrigBootstrapLoadLibraryExW = reinterpret_cast<FnLoadLibraryExW>(GetProcAddress(kernel32, "LoadLibraryExW"));
			gOrigBootstrapLoadLibraryExA = reinterpret_cast<FnLoadLibraryExA>(GetProcAddress(kernel32, "LoadLibraryExA"));
		}
		// Hold gLoadLibBootstrapLock while patching slots so concurrent game
		// threads hitting an early slot wait until all redirects are recorded
		// before RestoreEarlyLoadLibraryBootstrap snapshots the table.
		// Lock order is strictly LoaderLock -> gLoadLibBootstrapLock; Restore
		// releases gLoadLibBootstrapLock before touching loader-lock APIs.
		AcquireSRWLockExclusive(&gLoadLibBootstrapLock);
		RedirectModuleLoadLibraryImports(mainExe);
		if (unityPlayer)
			RedirectModuleLoadLibraryImports(unityPlayer);
		ReleaseSRWLockExclusive(&gLoadLibBootstrapLock);
	}
}

extern "C" LRESULT CALLBACK CBTProc(_In_ int nCode, _In_ WPARAM wParam, _In_ LPARAM lParam)
{
	return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID lpvReserved)
{
	switch (reason) {
	case DLL_PROCESS_ATTACH:
	{
		D3D12ProcessGateDecision decision;
		DisableThreadLibraryCalls(module);

		decision = D3D12ProcessGateUtils::Evaluate(module);
		D3D12ProcessGateUtils::DebugDecision(decision);
		if (decision.role == D3D12ProcessGateRoleReject) {
			// Match DX11 verify_intended_target: reject unintended processes so
			// check_target_even_without_loader and target filtering unload us
			// immediately instead of locking the DLL into unrelated tasks.
			DX12Runtime::NativePassthrough = true;
			return FALSE;
		}
		if (decision.role == D3D12ProcessGateRoleBootstrapOnly) {
			// Global CBT hook injection / loader / rundll32 profile helper:
			// keep CBTProc callable, but do not initialize D3D12 hooks.
			DX12Runtime::NativePassthrough = true;
			break;
		}

		// Pin our DLL handle (matching DX11) so an injector exiting early cannot
		// unload us while hooks or deferred initialization are active.
		HMODULE pinned = nullptr;
		GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			reinterpret_cast<LPCWSTR>(&DllMain), &pinned);

		// Defer heavy runtime initialization (config parse, waitfordebugger,
		// dll_initialization_delay, MinHook user32 hooks, sync mod load) out of
		// the Windows loader lock into first D3D12/DXGI API entry or worker wake.
		const bool passthroughHint = D3D12ProcessGateUtils::ReadNativePassthroughLite(decision.configPath);
		DX12Runtime::NativePassthrough = passthroughHint;
		D3D12ProxyRuntime::DeferInitialize(module, decision.modulePath, decision.processPath, decision.reason);
		if (!passthroughHint) {
			RedirectMainD3D12Imports();
			if (HasConfiguredExtraLibrariesLite(decision.configPath))
				RedirectEarlyLoadLibraryBootstrap();
			DX12Runtime::StartWorkerThread(&D3D12ProxyRuntime::EnsureInitialized);
		}
		break;
	}
	case DLL_PROCESS_DETACH:
		if (!lpvReserved && !DX12Runtime::NativePassthrough) {
			RestoreEarlyLoadLibraryBootstrap();
			RestoreMainD3D12Imports();
		}
		if (gD3D12ProxyRuntimeInitialized.load(std::memory_order_acquire)) {
			// Avoid persist file I/O under the Windows loader lock when the
			// process is terminating (lpvReserved != nullptr); normal exit
			// flushes via atexit & periodic autosave, and explicit FreeLibrary
			// flushes safely here.
			if (!lpvReserved) {
				if (!DX12Runtime::NativePassthrough)
					DX12Wrapper::Shutdown();
				D3D12ProxyRuntime::Shutdown();
			} else {
				gD3D12ProxyRuntimeInitialized.store(false, std::memory_order_release);
			}
		}
		break;
	}
	return TRUE;
}

// Device factory, DXGI factory and swap chain wrappers.
// Split from DX12Wrapper.cpp; COM wrapper class definitions (inline).
#pragma once

#include "DX12WrapperCore.h"
#include "DX12SwapChainQueues.h"
#include "DX12DeviceWindowHooks.h"
#include "../Core/DX12DeviceConfig.h"
#include <dxgi1_6.h>
#include <algorithm>
#include <vector>

namespace DX12WrapperDetail
{
	inline void ApplyDeviceForceDisplayMode(DXGI_MODE_DESC *desc)
	{
		if (!desc)
			return;
		const int refresh = DX12DeviceConfig::RefreshRate();
		if (refresh >= 0) {
			desc->RefreshRate.Numerator = static_cast<UINT>(refresh);
			desc->RefreshRate.Denominator = 1;
		}
		const int w = DX12DeviceConfig::Width();
		if (w > 0)
			desc->Width = static_cast<UINT>(w);
		const int h = DX12DeviceConfig::Height();
		if (h > 0)
			desc->Height = static_cast<UINT>(h);
	}

	inline void ApplyDeviceForceDisplayMode1(DXGI_MODE_DESC1 *desc)
	{
		if (!desc)
			return;
		const int refresh = DX12DeviceConfig::RefreshRate();
		if (refresh >= 0) {
			desc->RefreshRate.Numerator = static_cast<UINT>(refresh);
			desc->RefreshRate.Denominator = 1;
		}
		const int w = DX12DeviceConfig::Width();
		if (w > 0)
			desc->Width = static_cast<UINT>(w);
		const int h = DX12DeviceConfig::Height();
		if (h > 0)
			desc->Height = static_cast<UINT>(h);
	}

	template <typename TMode>
	inline void FilterModeListByRefreshRate(std::vector<TMode> &modes)
	{
		if (!DX12DeviceConfig::HasFilterRefreshRates())
			return;
		modes.erase(std::remove_if(modes.begin(), modes.end(), [](const TMode &mode) {
			if (mode.RefreshRate.Denominator == 0)
				return false;
			const int hz = static_cast<int>(mode.RefreshRate.Numerator / mode.RefreshRate.Denominator);
			return DX12DeviceConfig::ShouldFilterRefreshRate(hz);
		}), modes.end());
	}

	inline bool IsDxgiOutputWrapperIid(REFIID riid)
	{
		return
			IsEqualIID(riid, __uuidof(IDXGIObject)) ||
			IsEqualIID(riid, __uuidof(IDXGIOutput)) ||
			IsEqualIID(riid, __uuidof(IDXGIOutput1)) ||
			IsEqualIID(riid, __uuidof(IDXGIOutput2)) ||
			IsEqualIID(riid, __uuidof(IDXGIOutput3)) ||
			IsEqualIID(riid, __uuidof(IDXGIOutput4)) ||
			IsEqualIID(riid, __uuidof(IDXGIOutput5)) ||
			IsEqualIID(riid, __uuidof(IDXGIOutput6));
	}

	inline bool IsDxgiAdapterWrapperIid(REFIID riid)
	{
		return
			IsEqualIID(riid, __uuidof(IDXGIObject)) ||
			IsEqualIID(riid, __uuidof(IDXGIAdapter)) ||
			IsEqualIID(riid, __uuidof(IDXGIAdapter1)) ||
			IsEqualIID(riid, __uuidof(IDXGIAdapter2)) ||
			IsEqualIID(riid, __uuidof(IDXGIAdapter3)) ||
			IsEqualIID(riid, __uuidof(IDXGIAdapter4));
	}

	class DxgiOutputWrapper final : public IDXGIOutput6, public WrapperBase
	{
	public:
		explicit DxgiOutputWrapper(IDXGIOutput *output)
			: WrapperBase(output)
		{
			mOutput = output;
			RegisterWrapperPointer(static_cast<IDXGIObject*>(this));
			RegisterWrapperPointer(static_cast<IDXGIOutput*>(this));
			RegisterWrapperPointer(static_cast<IDXGIOutput1*>(this));
			RegisterWrapperPointer(static_cast<IDXGIOutput2*>(this));
			RegisterWrapperPointer(static_cast<IDXGIOutput3*>(this));
			RegisterWrapperPointer(static_cast<IDXGIOutput4*>(this));
			RegisterWrapperPointer(static_cast<IDXGIOutput5*>(this));
			RegisterWrapperPointer(static_cast<IDXGIOutput6*>(this));
		}

		void *GetOutputWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IDXGIOutput6)))
				return static_cast<IDXGIOutput6*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIOutput5)))
				return static_cast<IDXGIOutput5*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIOutput4)))
				return static_cast<IDXGIOutput4*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIOutput3)))
				return static_cast<IDXGIOutput3*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIOutput2)))
				return static_cast<IDXGIOutput2*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIOutput1)))
				return static_cast<IDXGIOutput1*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIOutput)))
				return static_cast<IDXGIOutput*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIObject)))
				return static_cast<IDXGIObject*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mOutput, riid, IsDxgiOutputWrapperIid)) {
				*ppvObject = GetOutputWrapperInterface(riid);
				if (*ppvObject) {
					AddRef();
					return S_OK;
				}
			}
			return mOutput->QueryInterface(riid, ppvObject);
		}

		ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++mRefCount); }
		ULONG STDMETHODCALLTYPE Release() override { return ReleaseWithRegistry(mRefCount); }
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) override { return mOutput->SetPrivateData(Name, DataSize, pData); }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) override { return mOutput->SetPrivateDataInterface(Name, pUnknown); }
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) override { return mOutput->GetPrivateData(Name, pDataSize, pData); }
		HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override { return mOutput->GetParent(riid, ppParent); }
		HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC *pDesc) override { return mOutput->GetDesc(pDesc); }

		HRESULT STDMETHODCALLTYPE GetDisplayModeList(
			DXGI_FORMAT EnumFormat, UINT Flags, UINT *pNumModes, DXGI_MODE_DESC *pDesc) override
		{
			if (!DX12DeviceConfig::HasFilterRefreshRates() || !pNumModes)
				return mOutput->GetDisplayModeList(EnumFormat, Flags, pNumModes, pDesc);
			UINT total = 0;
			HRESULT hr = mOutput->GetDisplayModeList(EnumFormat, Flags, &total, nullptr);
			if (FAILED(hr))
				return hr;
			std::vector<DXGI_MODE_DESC> modes(total);
			if (total > 0) {
				hr = mOutput->GetDisplayModeList(EnumFormat, Flags, &total, modes.data());
				if (FAILED(hr))
					return hr;
				modes.resize(total);
				FilterModeListByRefreshRate(modes);
			}
			if (!pDesc) {
				*pNumModes = static_cast<UINT>(modes.size());
				return S_OK;
			}
			const UINT capacity = *pNumModes;
			const UINT count = static_cast<UINT>(modes.size());
			const UINT copyCount = (std::min)(capacity, count);
			for (UINT i = 0; i < copyCount; ++i)
				pDesc[i] = modes[i];
			*pNumModes = copyCount;
			return count > capacity ? DXGI_ERROR_MORE_DATA : S_OK;
		}

		HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(
			const DXGI_MODE_DESC *pModeToMatch, DXGI_MODE_DESC *pClosestMatch, IUnknown *pConcernedDevice) override
		{
			HRESULT hr = mOutput->FindClosestMatchingMode(
				pModeToMatch, pClosestMatch, DX12Wrapper::Unwrap(pConcernedDevice));
			if (SUCCEEDED(hr) && pClosestMatch)
				ApplyDeviceForceDisplayMode(pClosestMatch);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE WaitForVBlank() override { return mOutput->WaitForVBlank(); }
		HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown *pDevice, BOOL Exclusive) override { return mOutput->TakeOwnership(DX12Wrapper::Unwrap(pDevice), Exclusive); }
		void STDMETHODCALLTYPE ReleaseOwnership() override { mOutput->ReleaseOwnership(); }
		HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *pGammaCaps) override { return mOutput->GetGammaControlCapabilities(pGammaCaps); }
		HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL *pArray) override { return mOutput->SetGammaControl(pArray); }
		HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL *pArray) override { return mOutput->GetGammaControl(pArray); }
		HRESULT STDMETHODCALLTYPE SetDisplaySurface(IDXGISurface *pScanoutSurface) override { return mOutput->SetDisplaySurface(pScanoutSurface); }
		HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData(IDXGISurface *pDestination) override { return mOutput->GetDisplaySurfaceData(pDestination); }
		HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *pStats) override { return mOutput->GetFrameStatistics(pStats); }

		HRESULT STDMETHODCALLTYPE GetDisplayModeList1(
			DXGI_FORMAT EnumFormat, UINT Flags, UINT *pNumModes, DXGI_MODE_DESC1 *pDesc) override
		{
			IDXGIOutput1 *out1 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out1));
			if (FAILED(hr))
				return hr;
			if (!DX12DeviceConfig::HasFilterRefreshRates() || !pNumModes) {
				hr = out1->GetDisplayModeList1(EnumFormat, Flags, pNumModes, pDesc);
				out1->Release();
				return hr;
			}
			UINT total = 0;
			hr = out1->GetDisplayModeList1(EnumFormat, Flags, &total, nullptr);
			if (FAILED(hr)) {
				out1->Release();
				return hr;
			}
			std::vector<DXGI_MODE_DESC1> modes(total);
			if (total > 0) {
				hr = out1->GetDisplayModeList1(EnumFormat, Flags, &total, modes.data());
				if (FAILED(hr)) {
					out1->Release();
					return hr;
				}
				modes.resize(total);
				FilterModeListByRefreshRate(modes);
			}
			out1->Release();
			if (!pDesc) {
				*pNumModes = static_cast<UINT>(modes.size());
				return S_OK;
			}
			const UINT capacity = *pNumModes;
			const UINT count = static_cast<UINT>(modes.size());
			const UINT copyCount = (std::min)(capacity, count);
			for (UINT i = 0; i < copyCount; ++i)
				pDesc[i] = modes[i];
			*pNumModes = copyCount;
			return count > capacity ? DXGI_ERROR_MORE_DATA : S_OK;
		}

		HRESULT STDMETHODCALLTYPE FindClosestMatchingMode1(
			const DXGI_MODE_DESC1 *pModeToMatch, DXGI_MODE_DESC1 *pClosestMatch, IUnknown *pConcernedDevice) override
		{
			IDXGIOutput1 *out1 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out1));
			if (FAILED(hr))
				return hr;
			hr = out1->FindClosestMatchingMode1(
				pModeToMatch, pClosestMatch, DX12Wrapper::Unwrap(pConcernedDevice));
			out1->Release();
			if (SUCCEEDED(hr) && pClosestMatch)
				ApplyDeviceForceDisplayMode1(pClosestMatch);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData1(IDXGIResource *pDestination) override
		{
			IDXGIOutput1 *out1 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out1));
			if (FAILED(hr))
				return hr;
			hr = out1->GetDisplaySurfaceData1(pDestination);
			out1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE DuplicateOutput(IUnknown *pDevice, IDXGIOutputDuplication **ppOutputDuplication) override
		{
			IDXGIOutput1 *out1 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out1));
			if (FAILED(hr))
				return hr;
			hr = out1->DuplicateOutput(DX12Wrapper::Unwrap(pDevice), ppOutputDuplication);
			out1->Release();
			return hr;
		}

		BOOL STDMETHODCALLTYPE SupportsOverlays() override
		{
			IDXGIOutput2 *out2 = nullptr;
			if (FAILED(mOutput->QueryInterface(IID_PPV_ARGS(&out2))))
				return FALSE;
			BOOL res = out2->SupportsOverlays();
			out2->Release();
			return res;
		}

		HRESULT STDMETHODCALLTYPE CheckOverlaySupport(DXGI_FORMAT EnumFormat, IUnknown *pConcernedDevice, UINT *pFlags) override
		{
			IDXGIOutput3 *out3 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out3));
			if (FAILED(hr))
				return hr;
			hr = out3->CheckOverlaySupport(EnumFormat, DX12Wrapper::Unwrap(pConcernedDevice), pFlags);
			out3->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE CheckOverlayColorSpaceSupport(
			DXGI_FORMAT Format, DXGI_COLOR_SPACE_TYPE ColorSpace, IUnknown *pConcernedDevice, UINT *pFlags) override
		{
			IDXGIOutput4 *out4 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out4));
			if (FAILED(hr))
				return hr;
			hr = out4->CheckOverlayColorSpaceSupport(Format, ColorSpace, DX12Wrapper::Unwrap(pConcernedDevice), pFlags);
			out4->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE DuplicateOutput1(
			IUnknown *pDevice, UINT Flags, UINT SupportedFormatsCount,
			const DXGI_FORMAT *pSupportedFormats, IDXGIOutputDuplication **ppOutputDuplication) override
		{
			IDXGIOutput5 *out5 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out5));
			if (FAILED(hr))
				return hr;
			hr = out5->DuplicateOutput1(
				DX12Wrapper::Unwrap(pDevice), Flags, SupportedFormatsCount, pSupportedFormats, ppOutputDuplication);
			out5->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_OUTPUT_DESC1 *pDesc) override
		{
			IDXGIOutput6 *out6 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out6));
			if (FAILED(hr))
				return hr;
			hr = out6->GetDesc1(pDesc);
			out6->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE CheckHardwareCompositionSupport(UINT *pFlags) override
		{
			IDXGIOutput6 *out6 = nullptr;
			HRESULT hr = mOutput->QueryInterface(IID_PPV_ARGS(&out6));
			if (FAILED(hr))
				return hr;
			hr = out6->CheckHardwareCompositionSupport(pFlags);
			out6->Release();
			return hr;
		}

	public:
		std::atomic<long> mRefCount{ 1 };
		IDXGIOutput *mOutput = nullptr;
	};

	inline bool TryWrapDxgiOutput(REFIID riid, void **output)
	{
		if (!output || !*output || (!IsEqualIID(riid, __uuidof(IUnknown)) && !IsDxgiOutputWrapperIid(riid)))
			return false;
		return TryWrapDeviceChild<DxgiOutputWrapper, IDXGIOutput>(
			riid, output,
			[](DxgiOutputWrapper *wrapper, REFIID interfaceIid) {
				return wrapper->GetOutputWrapperInterface(interfaceIid);
			});
	}

	class DxgiAdapterWrapper final : public IDXGIAdapter4, public WrapperBase
	{
	public:
		explicit DxgiAdapterWrapper(IDXGIAdapter *adapter)
			: WrapperBase(adapter)
		{
			mAdapter = adapter;
			RegisterWrapperPointer(static_cast<IDXGIObject*>(this));
			RegisterWrapperPointer(static_cast<IDXGIAdapter*>(this));
			RegisterWrapperPointer(static_cast<IDXGIAdapter1*>(this));
			RegisterWrapperPointer(static_cast<IDXGIAdapter2*>(this));
			RegisterWrapperPointer(static_cast<IDXGIAdapter3*>(this));
			RegisterWrapperPointer(static_cast<IDXGIAdapter4*>(this));
		}

		void *GetAdapterWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IDXGIAdapter4)))
				return static_cast<IDXGIAdapter4*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIAdapter3)))
				return static_cast<IDXGIAdapter3*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIAdapter2)))
				return static_cast<IDXGIAdapter2*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIAdapter1)))
				return static_cast<IDXGIAdapter1*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIAdapter)))
				return static_cast<IDXGIAdapter*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIObject)))
				return static_cast<IDXGIObject*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mAdapter, riid, IsDxgiAdapterWrapperIid)) {
				*ppvObject = GetAdapterWrapperInterface(riid);
				if (*ppvObject) {
					AddRef();
					return S_OK;
				}
			}
			return mAdapter->QueryInterface(riid, ppvObject);
		}

		ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++mRefCount); }
		ULONG STDMETHODCALLTYPE Release() override { return ReleaseWithRegistry(mRefCount); }
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) override { return mAdapter->SetPrivateData(Name, DataSize, pData); }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) override { return mAdapter->SetPrivateDataInterface(Name, pUnknown); }
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) override { return mAdapter->GetPrivateData(Name, pDataSize, pData); }

		HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override
		{
			HRESULT hr = mAdapter->GetParent(riid, ppParent);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapDXGIFactoryResult(riid, ppParent);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE EnumOutputs(UINT Output, IDXGIOutput **ppOutput) override
		{
			HRESULT hr = mAdapter->EnumOutputs(Output, ppOutput);
			if (SUCCEEDED(hr) && ppOutput && *ppOutput && DX12DeviceConfig::NeedsOutputModeHook())
				TryWrapDxgiOutput(__uuidof(IDXGIOutput), reinterpret_cast<void**>(ppOutput));
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC *pDesc) override { return mAdapter->GetDesc(pDesc); }
		HRESULT STDMETHODCALLTYPE CheckInterfaceSupport(REFGUID InterfaceName, LARGE_INTEGER *pUMDVersion) override { return mAdapter->CheckInterfaceSupport(InterfaceName, pUMDVersion); }

		HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1 *pDesc) override
		{
			IDXGIAdapter1 *a1 = nullptr;
			HRESULT hr = mAdapter->QueryInterface(IID_PPV_ARGS(&a1));
			if (FAILED(hr)) return hr;
			hr = a1->GetDesc1(pDesc);
			a1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetDesc2(DXGI_ADAPTER_DESC2 *pDesc) override
		{
			IDXGIAdapter2 *a2 = nullptr;
			HRESULT hr = mAdapter->QueryInterface(IID_PPV_ARGS(&a2));
			if (FAILED(hr)) return hr;
			hr = a2->GetDesc2(pDesc);
			a2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE RegisterHardwareContentProtectionTeardownStatusEvent(HANDLE hEvent, DWORD *pdwCookie) override
		{
			IDXGIAdapter3 *a3 = nullptr;
			HRESULT hr = mAdapter->QueryInterface(IID_PPV_ARGS(&a3));
			if (FAILED(hr)) return hr;
			hr = a3->RegisterHardwareContentProtectionTeardownStatusEvent(hEvent, pdwCookie);
			a3->Release();
			return hr;
		}

		void STDMETHODCALLTYPE UnregisterHardwareContentProtectionTeardownStatus(DWORD dwCookie) override
		{
			IDXGIAdapter3 *a3 = nullptr;
			if (SUCCEEDED(mAdapter->QueryInterface(IID_PPV_ARGS(&a3)))) {
				a3->UnregisterHardwareContentProtectionTeardownStatus(dwCookie);
				a3->Release();
			}
		}

		HRESULT STDMETHODCALLTYPE QueryVideoMemoryInfo(UINT NodeIndex, DXGI_MEMORY_SEGMENT_GROUP MemorySegmentGroup, DXGI_QUERY_VIDEO_MEMORY_INFO *pVideoMemoryInfo) override
		{
			IDXGIAdapter3 *a3 = nullptr;
			HRESULT hr = mAdapter->QueryInterface(IID_PPV_ARGS(&a3));
			if (FAILED(hr)) return hr;
			hr = a3->QueryVideoMemoryInfo(NodeIndex, MemorySegmentGroup, pVideoMemoryInfo);
			a3->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetVideoMemoryReservation(UINT NodeIndex, DXGI_MEMORY_SEGMENT_GROUP MemorySegmentGroup, UINT64 Reservation) override
		{
			IDXGIAdapter3 *a3 = nullptr;
			HRESULT hr = mAdapter->QueryInterface(IID_PPV_ARGS(&a3));
			if (FAILED(hr)) return hr;
			hr = a3->SetVideoMemoryReservation(NodeIndex, MemorySegmentGroup, Reservation);
			a3->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE RegisterVideoMemoryBudgetChangeNotificationEvent(HANDLE hEvent, DWORD *pdwCookie) override
		{
			IDXGIAdapter3 *a3 = nullptr;
			HRESULT hr = mAdapter->QueryInterface(IID_PPV_ARGS(&a3));
			if (FAILED(hr)) return hr;
			hr = a3->RegisterVideoMemoryBudgetChangeNotificationEvent(hEvent, pdwCookie);
			a3->Release();
			return hr;
		}

		void STDMETHODCALLTYPE UnregisterVideoMemoryBudgetChangeNotification(DWORD dwCookie) override
		{
			IDXGIAdapter3 *a3 = nullptr;
			if (SUCCEEDED(mAdapter->QueryInterface(IID_PPV_ARGS(&a3)))) {
				a3->UnregisterVideoMemoryBudgetChangeNotification(dwCookie);
				a3->Release();
			}
		}

		HRESULT STDMETHODCALLTYPE GetDesc3(DXGI_ADAPTER_DESC3 *pDesc) override
		{
			IDXGIAdapter4 *a4 = nullptr;
			HRESULT hr = mAdapter->QueryInterface(IID_PPV_ARGS(&a4));
			if (FAILED(hr)) return hr;
			hr = a4->GetDesc3(pDesc);
			a4->Release();
			return hr;
		}

	public:
		std::atomic<long> mRefCount{ 1 };
		IDXGIAdapter *mAdapter = nullptr;
	};

	inline bool TryWrapDxgiAdapter(REFIID riid, void **adapter)
	{
		if (!adapter || !*adapter || (!IsEqualIID(riid, __uuidof(IUnknown)) && !IsDxgiAdapterWrapperIid(riid)))
			return false;
		return TryWrapDeviceChild<DxgiAdapterWrapper, IDXGIAdapter>(
			riid, adapter,
			[](DxgiAdapterWrapper *wrapper, REFIID interfaceIid) {
				return wrapper->GetAdapterWrapperInterface(interfaceIid);
			});
	}

	class SwapChainWrapper;

	class DeviceFactoryWrapper final : public ID3D12DeviceFactory, public WrapperBase
	{
	public:
		explicit DeviceFactoryWrapper(ID3D12DeviceFactory *factory)
			: WrapperBase(factory)
		{
			mFactory = factory;
			RegisterWrapperPointer(static_cast<ID3D12DeviceFactory*>(this));
			DX12_LOG("DX12Wrapper",
				"kind=device_factory,stage=create,wrapper=%p,object=%p",
				this, factory);
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;

			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mFactory, riid, IsD3D12DeviceFactoryIid)) {
				*ppvObject = static_cast<ID3D12DeviceFactory*>(this);
				AddRef();
				return S_OK;
			}

			HRESULT hr = mFactory->QueryInterface(riid, ppvObject);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapD3D12DeviceFactoryResult(riid, ppvObject);
			return hr;
		}

		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return static_cast<ULONG>(++mRefCount);
		}

		ULONG STDMETHODCALLTYPE Release() override
		{
			return ReleaseWithRegistry(mRefCount);
		}

		HRESULT STDMETHODCALLTYPE InitializeFromGlobalState() override
		{
			return mFactory->InitializeFromGlobalState();
		}

		HRESULT STDMETHODCALLTYPE ApplyToGlobalState() override
		{
			return mFactory->ApplyToGlobalState();
		}

		HRESULT STDMETHODCALLTYPE SetFlags(D3D12_DEVICE_FACTORY_FLAGS flags) override
		{
			return mFactory->SetFlags(flags);
		}

		D3D12_DEVICE_FACTORY_FLAGS STDMETHODCALLTYPE GetFlags() override
		{
			return mFactory->GetFlags();
		}

		HRESULT STDMETHODCALLTYPE GetConfigurationInterface(REFCLSID clsid, REFIID iid, void **ppv) override
		{
			return mFactory->GetConfigurationInterface(clsid, iid, ppv);
		}

		HRESULT STDMETHODCALLTYPE EnableExperimentalFeatures(
			UINT numFeatures, const IID *iids, void *configurationStructs, UINT *configurationStructSizes) override
		{
			return mFactory->EnableExperimentalFeatures(
				numFeatures, iids, configurationStructs, configurationStructSizes);
		}

		HRESULT STDMETHODCALLTYPE CreateDevice(
			IUnknown *adapter, D3D_FEATURE_LEVEL featureLevel, REFIID riid, void **ppvDevice) override
		{
			HRESULT hr = mFactory->CreateDevice(
				DX12Wrapper::Unwrap(adapter), featureLevel, riid, ppvDevice);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapD3D12DeviceResult(riid, ppvDevice);
			return hr;
		}

	public:
		std::atomic<long> mRefCount{1};
		ID3D12DeviceFactory *mFactory = nullptr;
	};

class FactoryWrapper final : public IDXGIFactory7, public WrapperBase
	{
	public:
		explicit FactoryWrapper(IDXGIFactory *factory)
			: WrapperBase(factory)
		{
			mFactory = factory;
			RegisterWrapperPointer(static_cast<IDXGIObject*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory1*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory2*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory3*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory4*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory5*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory6*>(this));
			RegisterWrapperPointer(static_cast<IDXGIFactory7*>(this));
			DX12_LOG("DX12Wrapper",
				"kind=factory,stage=create,wrapper=%p,object=%p",
				this, factory);
		}

		HRESULT QueryFactory1(IDXGIFactory1 **factory)
		{
			return mFactory->QueryInterface(IID_PPV_ARGS(factory));
		}

		HRESULT QueryFactory2(IDXGIFactory2 **factory)
		{
			return mFactory->QueryInterface(IID_PPV_ARGS(factory));
		}

		HRESULT QueryFactory3(IDXGIFactory3 **factory)
		{
			return mFactory->QueryInterface(IID_PPV_ARGS(factory));
		}

		HRESULT QueryFactory4(IDXGIFactory4 **factory)
		{
			return mFactory->QueryInterface(IID_PPV_ARGS(factory));
		}

		HRESULT QueryFactory5(IDXGIFactory5 **factory)
		{
			return mFactory->QueryInterface(IID_PPV_ARGS(factory));
		}

		HRESULT QueryFactory6(IDXGIFactory6 **factory)
		{
			return mFactory->QueryInterface(IID_PPV_ARGS(factory));
		}

		HRESULT QueryFactory7(IDXGIFactory7 **factory)
		{
			return mFactory->QueryInterface(IID_PPV_ARGS(factory));
		}

		void *GetFactoryWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IDXGIFactory7)))
				return static_cast<IDXGIFactory7*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIFactory6)))
				return static_cast<IDXGIFactory6*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIFactory5)))
				return static_cast<IDXGIFactory5*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIFactory4)))
				return static_cast<IDXGIFactory4*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIFactory3)))
				return static_cast<IDXGIFactory3*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIFactory2)))
				return static_cast<IDXGIFactory2*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIFactory1)))
				return static_cast<IDXGIFactory1*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIFactory)))
				return static_cast<IDXGIFactory*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIObject)))
				return static_cast<IDXGIObject*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;

			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mFactory, riid, IsDxgiFactoryWrapperIid)) {
				*ppvObject = GetFactoryWrapperInterface(riid);
				if (*ppvObject) {
					AddRef();
					return S_OK;
				}
			}

			HRESULT hr = mFactory->QueryInterface(riid, ppvObject);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapDXGIFactoryResult(riid, ppvObject);
			return hr;
		}

		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return static_cast<ULONG>(++mRefCount);
		}

		ULONG STDMETHODCALLTYPE Release() override
		{
			return ReleaseWithRegistry(mRefCount);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) override
		{
			return mFactory->SetPrivateData(Name, DataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) override
		{
			return mFactory->SetPrivateDataInterface(Name, pUnknown);
		}

		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) override
		{
			return mFactory->GetPrivateData(Name, pDataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override
		{
			HRESULT hr = mFactory->GetParent(riid, ppParent);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapDXGIFactoryResult(riid, ppParent);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE EnumAdapters(UINT Adapter, IDXGIAdapter **ppAdapter) override
		{
			HRESULT hr = mFactory->EnumAdapters(Adapter, ppAdapter);
			if (SUCCEEDED(hr) && ppAdapter && *ppAdapter && DX12DeviceConfig::NeedsOutputModeHook())
				TryWrapDxgiAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(ppAdapter));
			return hr;
		}

		HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND WindowHandle, UINT Flags) override
		{
			if (DX12DeviceConfig::AllowWindowCommands() && Flags)
				Flags = 0;
			return mFactory->MakeWindowAssociation(WindowHandle, Flags);
		}

		HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND *pWindowHandle) override
		{
			return mFactory->GetWindowAssociation(pWindowHandle);
		}

		static void WrapCreatedSwapChain(IUnknown *device, REFIID riid, void **swapChain)
		{
			if (!swapChain || !*swapChain)
				return;
			// A CBT-loaded proxy may miss D3D12CreateDevice entirely. A native
			// queue means its caller still uses native devices/command lists:
			// returning a ResourceWrapper from GetBuffer would send our layout
			// straight into the driver (WoLong startup RTV crash). Keep that
			// entire swapchain native, including GetDevice and subsequent QI.
			const bool wrappedQueue = device && DX12Wrapper::Unwrap(device) != device;
			if (wrappedQueue)
				DX12SwapChainQueues::Bind(static_cast<IDXGISwapChain*>(*swapChain), 0, DX12Wrapper::Unwrap(device));
			const bool wrapped = wrappedQueue && DX12Wrapper::WrapDXGISwapChainResult(riid, swapChain);
			DX12_LOG_WARNING_FLUSH("DX12SwapChainBoundary",
				"threadId=%lu,queue=%p,swapchain=%p,mode=%s,modInterception=%s",
				GetCurrentThreadId(), device, *swapChain,
				wrapped ? "wrapped" : (wrappedQueue ? "wrap_failed" : "native_passthrough"),
				wrapped ? "active" : "unavailable_on_this_swapchain");
			if (!wrappedQueue && !DXGIHookState::IsNativeSwapChainHookBypassed()) {
				DX12_LOG_WARNING_FLUSH("DX12BootstrapWarning",
					"reason=unwrapped_swapchain_queue,action=load_proxy_before_device_creation,"
					"note=DLL_loaded_does_not_mean_D3D12_device_intercepted");
			}
		}

		static void ConfigureUpscalingIfRequested(
			IDXGISwapChain *wrappedSwapChain, bool upscalingRequested,
			UINT gameWidth, UINT gameHeight, UINT upscaleWidth, UINT upscaleHeight, bool wantFullscreen);

		HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown *pDevice, DXGI_SWAP_CHAIN_DESC *pDesc, IDXGISwapChain **ppSwapChain) override
		{
			if (DX12DeviceConfig::SkipSwapChainWrap()) {
				DX12_LOG("DX12SwapChainCreate", "api=CreateSwapChain,mode=skip_swapchain_wrap");
				DXGIHookState::NativeSwapChainBypassScope bypass;
				return mFactory->CreateSwapChain(DX12Wrapper::Unwrap(pDevice), pDesc, ppSwapChain);
			}
			DXGI_SWAP_CHAIN_DESC localDesc{};
			DXGI_SWAP_CHAIN_DESC *activeDesc = pDesc;
			bool upscalingRequested = false;
			bool wantFullscreen = false;
			UINT gameWidth = 0;
			UINT gameHeight = 0;
			UINT upscaleWidth = 0;
			UINT upscaleHeight = 0;
			if (pDesc) {
				localDesc = *pDesc;
				activeDesc = &localDesc;
				const bool origWindowed = localDesc.Windowed != FALSE;
				gameWidth = localDesc.BufferDesc.Width;
				gameHeight = localDesc.BufferDesc.Height;
				if ((!gameWidth || !gameHeight) && localDesc.OutputWindow && IsWindow(localDesc.OutputWindow)) {
					RECT client{};
					if (DX12DeviceWindowHooks::GetClientRectBypass(localDesc.OutputWindow, &client)) {
						if (!gameWidth && client.right > client.left)
							gameWidth = static_cast<UINT>(client.right - client.left);
						if (!gameHeight && client.bottom > client.top)
							gameHeight = static_cast<UINT>(client.bottom - client.top);
					}
				}
				DX12DeviceConfig::RecordSwapChainResolution(gameWidth, gameHeight, localDesc.OutputWindow);
				const int upscaling = DX12DeviceConfig::Upscaling();
				const int fullScreen = DX12DeviceConfig::FullScreen();
				if (fullScreen == 2 || upscaling > 0)
					DX12DeviceWindowHooks::InstallSetWindowPosHookIfNeeded();
				if (DX12DeviceConfig::HideCursor() || upscaling > 0)
					DX12DeviceWindowHooks::InstallMouseHooksIfNeeded(DX12DeviceConfig::HideCursor());
				if (upscaling > 0 && DX12DeviceConfig::Width() > 0 && DX12DeviceConfig::Height() > 0) {
					upscalingRequested = true;
					wantFullscreen = (upscaling == 2) || !origWindowed;
					upscaleWidth = static_cast<UINT>(DX12DeviceConfig::Width());
					upscaleHeight = static_cast<UINT>(DX12DeviceConfig::Height());
					localDesc.Windowed = TRUE;
				} else if (fullScreen > 0) {
					localDesc.Windowed = FALSE;
				}
				ApplyDeviceForceDisplayMode(&localDesc.BufferDesc);
			}
			HRESULT hr = E_FAIL;
			{
				DXGIHookState::NativeSwapChainBypassScope bypass;
				hr = mFactory->CreateSwapChain(DX12Wrapper::Unwrap(pDevice), activeDesc, ppSwapChain);
			}
			if (SUCCEEDED(hr)) {
				WrapCreatedSwapChain(pDevice, __uuidof(IDXGISwapChain), reinterpret_cast<void**>(ppSwapChain));
				if (ppSwapChain && *ppSwapChain)
					ConfigureUpscalingIfRequested(*ppSwapChain, upscalingRequested, gameWidth, gameHeight, upscaleWidth, upscaleHeight, wantFullscreen);
			}
			return hr;
		}

		HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE Module, IDXGIAdapter **ppAdapter) override
		{
			return mFactory->CreateSoftwareAdapter(Module, ppAdapter);
		}

		HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT Adapter, IDXGIAdapter1 **ppAdapter) override
		{
			IDXGIFactory1 *factory1 = nullptr;
			HRESULT hr = QueryFactory1(&factory1);
			if (FAILED(hr))
				return hr;
			hr = factory1->EnumAdapters1(Adapter, ppAdapter);
			factory1->Release();
			if (SUCCEEDED(hr) && ppAdapter && *ppAdapter && DX12DeviceConfig::NeedsOutputModeHook())
				TryWrapDxgiAdapter(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(ppAdapter));
			return hr;
		}

		BOOL STDMETHODCALLTYPE IsCurrent() override
		{
			IDXGIFactory1 *factory1 = nullptr;
			if (FAILED(QueryFactory1(&factory1)))
				return FALSE;
			BOOL current = factory1->IsCurrent();
			factory1->Release();
			return current;
		}

		BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override
		{
			IDXGIFactory2 *factory2 = nullptr;
			if (FAILED(QueryFactory2(&factory2)))
				return FALSE;
			BOOL enabled = factory2->IsWindowedStereoEnabled();
			factory2->Release();
			return enabled;
		}

		HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(
			IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
			IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			// Dialect flags matter here: frame generation recreates the swap
			// chain with the frame-latency waitable object, and a stall inside
			// this call has no other trace in the log - the wrapper's own
			// "kind=swapchain,stage=create" line only prints after the driver
			// returns. One line per creation names the flags and the size.
			DX12MarkStage("swapchain_create_enter");
			DX12_LOG("DX12SwapChainCreate",
				"\"api\":\"CreateSwapChainForHwnd\",\"hwnd\":\"%p\",\"width\":%u,\"height\":%u,"
				"\"format\":%u,\"buffers\":%u,\"sampleCount\":%u,\"flags\":\"0x%x\",\"swapEffect\":%u",
				hWnd, pDesc ? pDesc->Width : 0, pDesc ? pDesc->Height : 0,
				pDesc ? static_cast<unsigned>(pDesc->Format) : 0,
				pDesc ? pDesc->BufferCount : 0,
				pDesc ? pDesc->SampleDesc.Count : 0,
				pDesc ? pDesc->Flags : 0,
				pDesc ? static_cast<unsigned>(pDesc->SwapEffect) : 0);
			if (DX12DeviceConfig::SkipSwapChainWrap()) {
				DX12_LOG("DX12SwapChainCreate", "api=CreateSwapChainForHwnd,mode=skip_swapchain_wrap");
				HRESULT skipHr = E_FAIL;
				{
					DXGIHookState::NativeSwapChainBypassScope bypass;
					skipHr = factory2->CreateSwapChainForHwnd(
						DX12Wrapper::Unwrap(pDevice), hWnd, pDesc, pFullscreenDesc,
						reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput)), ppSwapChain);
				}
				factory2->Release();
				return skipHr;
			}
			DXGI_SWAP_CHAIN_DESC1 localDesc1{};
			const DXGI_SWAP_CHAIN_DESC1 *activeDesc1 = pDesc;
			DXGI_SWAP_CHAIN_FULLSCREEN_DESC localFsDesc{};
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *activeFsDesc = pFullscreenDesc;
			bool upscalingRequested = false;
			bool wantFullscreen = false;
			UINT gameWidth = 0;
			UINT gameHeight = 0;
			UINT upscaleWidth = 0;
			UINT upscaleHeight = 0;
			if (pDesc) {
				localDesc1 = *pDesc;
				activeDesc1 = &localDesc1;
				const bool origWindowed = pFullscreenDesc ? (pFullscreenDesc->Windowed != FALSE) : TRUE;
				gameWidth = localDesc1.Width;
				gameHeight = localDesc1.Height;
				if ((!gameWidth || !gameHeight) && hWnd && IsWindow(hWnd)) {
					RECT client{};
					if (DX12DeviceWindowHooks::GetClientRectBypass(hWnd, &client)) {
						if (!gameWidth && client.right > client.left)
							gameWidth = static_cast<UINT>(client.right - client.left);
						if (!gameHeight && client.bottom > client.top)
							gameHeight = static_cast<UINT>(client.bottom - client.top);
					}
				}
				DX12DeviceConfig::RecordSwapChainResolution(gameWidth, gameHeight, hWnd);
				const int cfgW = DX12DeviceConfig::Width();
				const int cfgH = DX12DeviceConfig::Height();
				const int upscaling = DX12DeviceConfig::Upscaling();
				const int fullScreen = DX12DeviceConfig::FullScreen();
				const int refresh = DX12DeviceConfig::RefreshRate();
				if (fullScreen == 2 || upscaling > 0)
					DX12DeviceWindowHooks::InstallSetWindowPosHookIfNeeded();
				if (DX12DeviceConfig::HideCursor() || upscaling > 0)
					DX12DeviceWindowHooks::InstallMouseHooksIfNeeded(DX12DeviceConfig::HideCursor());
				if (cfgW > 0)
					localDesc1.Width = static_cast<UINT>(cfgW);
				if (cfgH > 0)
					localDesc1.Height = static_cast<UINT>(cfgH);
				if (upscaling > 0 && cfgW > 0 && cfgH > 0) {
					upscalingRequested = true;
					wantFullscreen = (upscaling == 2) || !origWindowed;
					upscaleWidth = static_cast<UINT>(cfgW);
					upscaleHeight = static_cast<UINT>(cfgH);
				}
				if (pFullscreenDesc || (fullScreen > 0 && !upscalingRequested) || refresh >= 0) {
					if (pFullscreenDesc) {
						localFsDesc = *pFullscreenDesc;
					} else {
						localFsDesc.Windowed = TRUE;
					}
					if (upscalingRequested)
						localFsDesc.Windowed = TRUE;
					else if (fullScreen > 0)
						localFsDesc.Windowed = FALSE;
					if (refresh >= 0) {
						localFsDesc.RefreshRate.Numerator = static_cast<UINT>(refresh);
						localFsDesc.RefreshRate.Denominator = 1;
					}
					activeFsDesc = &localFsDesc;
				}
			}
			{
				DXGIHookState::NativeSwapChainBypassScope bypass;
				hr = factory2->CreateSwapChainForHwnd(
					DX12Wrapper::Unwrap(pDevice), hWnd, activeDesc1, activeFsDesc,
					reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput)), ppSwapChain);
			}
			DX12MarkStage("swapchain_create_leave");
			DX12_LOG_WARNING_FLUSH("DX12SwapChainCreate",
				"\"event\":\"result\",\"api\":\"CreateSwapChainForHwnd\",\"hwnd\":\"%p\",\"hr\":\"0x%lx\",\"swapchain\":\"%p\"",
				hWnd, hr, SUCCEEDED(hr) && ppSwapChain ? *ppSwapChain : nullptr);
			if (SUCCEEDED(hr)) {
				DX12MarkStage("swapchain_wrap_call");
				WrapCreatedSwapChain(pDevice, __uuidof(IDXGISwapChain1), reinterpret_cast<void**>(ppSwapChain));
				if (ppSwapChain && *ppSwapChain)
					ConfigureUpscalingIfRequested(*ppSwapChain, upscalingRequested, gameWidth, gameHeight, upscaleWidth, upscaleHeight, wantFullscreen);
			}
			DX12MarkStage("swapchain_factory_release");
			factory2->Release();
			DX12MarkStage("swapchain_create_return");
			return hr;
		}

		HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(
			IUnknown *pDevice, IUnknown *pWindow, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
			IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			if (DX12DeviceConfig::SkipSwapChainWrap()) {
				DX12_LOG("DX12SwapChainCreate", "api=CreateSwapChainForCoreWindow,mode=skip_swapchain_wrap");
				{
					DXGIHookState::NativeSwapChainBypassScope bypass;
					hr = factory2->CreateSwapChainForCoreWindow(
						DX12Wrapper::Unwrap(pDevice), pWindow, pDesc,
						reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput)), ppSwapChain);
				}
				factory2->Release();
				return hr;
			}
			DXGI_SWAP_CHAIN_DESC1 localDesc1{};
			const DXGI_SWAP_CHAIN_DESC1 *activeDesc1 = pDesc;
			if (pDesc) {
				localDesc1 = *pDesc;
				activeDesc1 = &localDesc1;
				DX12DeviceConfig::RecordSwapChainResolution(localDesc1.Width, localDesc1.Height);
				if (DX12DeviceConfig::Width() > 0)
					localDesc1.Width = static_cast<UINT>(DX12DeviceConfig::Width());
				if (DX12DeviceConfig::Height() > 0)
					localDesc1.Height = static_cast<UINT>(DX12DeviceConfig::Height());
			}
			{
				DXGIHookState::NativeSwapChainBypassScope bypass;
				hr = factory2->CreateSwapChainForCoreWindow(
					DX12Wrapper::Unwrap(pDevice), pWindow, activeDesc1,
					reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput)), ppSwapChain);
			}
			if (SUCCEEDED(hr))
				WrapCreatedSwapChain(pDevice, __uuidof(IDXGISwapChain1), reinterpret_cast<void**>(ppSwapChain));
			factory2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE hResource, LUID *pLuid) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			hr = factory2->GetSharedResourceAdapterLuid(hResource, pLuid);
			factory2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND WindowHandle, UINT wMsg, DWORD *pdwCookie) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			hr = factory2->RegisterStereoStatusWindow(WindowHandle, wMsg, pdwCookie);
			factory2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE hEvent, DWORD *pdwCookie) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			hr = factory2->RegisterStereoStatusEvent(hEvent, pdwCookie);
			factory2->Release();
			return hr;
		}

		void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD dwCookie) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			if (SUCCEEDED(QueryFactory2(&factory2))) {
				factory2->UnregisterStereoStatus(dwCookie);
				factory2->Release();
			}
		}

		HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND WindowHandle, UINT wMsg, DWORD *pdwCookie) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			hr = factory2->RegisterOcclusionStatusWindow(WindowHandle, wMsg, pdwCookie);
			factory2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE hEvent, DWORD *pdwCookie) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			hr = factory2->RegisterOcclusionStatusEvent(hEvent, pdwCookie);
			factory2->Release();
			return hr;
		}

		void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD dwCookie) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			if (SUCCEEDED(QueryFactory2(&factory2))) {
				factory2->UnregisterOcclusionStatus(dwCookie);
				factory2->Release();
			}
		}

		HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(
			IUnknown *pDevice, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
			IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) override
		{
			IDXGIFactory2 *factory2 = nullptr;
			HRESULT hr = QueryFactory2(&factory2);
			if (FAILED(hr))
				return hr;
			if (DX12DeviceConfig::SkipSwapChainWrap()) {
				DX12_LOG("DX12SwapChainCreate", "api=CreateSwapChainForComposition,mode=skip_swapchain_wrap");
				{
					DXGIHookState::NativeSwapChainBypassScope bypass;
					hr = factory2->CreateSwapChainForComposition(
						DX12Wrapper::Unwrap(pDevice), pDesc,
						reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput)), ppSwapChain);
				}
				factory2->Release();
				return hr;
			}
			DXGI_SWAP_CHAIN_DESC1 localDesc1{};
			const DXGI_SWAP_CHAIN_DESC1 *activeDesc1 = pDesc;
			if (pDesc) {
				localDesc1 = *pDesc;
				activeDesc1 = &localDesc1;
				DX12DeviceConfig::RecordSwapChainResolution(localDesc1.Width, localDesc1.Height);
				if (DX12DeviceConfig::Width() > 0)
					localDesc1.Width = static_cast<UINT>(DX12DeviceConfig::Width());
				if (DX12DeviceConfig::Height() > 0)
					localDesc1.Height = static_cast<UINT>(DX12DeviceConfig::Height());
			}
			{
				DXGIHookState::NativeSwapChainBypassScope bypass;
				hr = factory2->CreateSwapChainForComposition(
					DX12Wrapper::Unwrap(pDevice), activeDesc1,
					reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pRestrictToOutput)), ppSwapChain);
			}
			if (SUCCEEDED(hr))
				WrapCreatedSwapChain(pDevice, __uuidof(IDXGISwapChain1), reinterpret_cast<void**>(ppSwapChain));
			factory2->Release();
			return hr;
		}

		UINT STDMETHODCALLTYPE GetCreationFlags() override
		{
			IDXGIFactory3 *factory3 = nullptr;
			if (FAILED(QueryFactory3(&factory3)))
				return 0;
			UINT flags = factory3->GetCreationFlags();
			factory3->Release();
			return flags;
		}

		HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID AdapterLuid, REFIID riid, void **ppvAdapter) override
		{
			IDXGIFactory4 *factory4 = nullptr;
			HRESULT hr = QueryFactory4(&factory4);
			if (FAILED(hr))
				return hr;
			hr = factory4->EnumAdapterByLuid(AdapterLuid, riid, ppvAdapter);
			factory4->Release();
			if (SUCCEEDED(hr) && ppvAdapter && *ppvAdapter && DX12DeviceConfig::NeedsOutputModeHook())
				TryWrapDxgiAdapter(riid, ppvAdapter);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID riid, void **ppvAdapter) override
		{
			IDXGIFactory4 *factory4 = nullptr;
			HRESULT hr = QueryFactory4(&factory4);
			if (FAILED(hr))
				return hr;
			hr = factory4->EnumWarpAdapter(riid, ppvAdapter);
			factory4->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE CheckFeatureSupport(
			DXGI_FEATURE Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize) override
		{
			IDXGIFactory5 *factory5 = nullptr;
			HRESULT hr = QueryFactory5(&factory5);
			if (FAILED(hr))
				return hr;
			hr = factory5->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize);
			factory5->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(
			UINT Adapter, DXGI_GPU_PREFERENCE GpuPreference, REFIID riid, void **ppvAdapter) override
		{
			IDXGIFactory6 *factory6 = nullptr;
			HRESULT hr = QueryFactory6(&factory6);
			if (FAILED(hr))
				return hr;
			hr = factory6->EnumAdapterByGpuPreference(Adapter, GpuPreference, riid, ppvAdapter);
			factory6->Release();
			if (SUCCEEDED(hr) && ppvAdapter && *ppvAdapter && DX12DeviceConfig::NeedsOutputModeHook())
				TryWrapDxgiAdapter(riid, ppvAdapter);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE hEvent, DWORD *pdwCookie) override
		{
			IDXGIFactory7 *factory7 = nullptr;
			HRESULT hr = QueryFactory7(&factory7);
			if (FAILED(hr))
				return hr;
			hr = factory7->RegisterAdaptersChangedEvent(hEvent, pdwCookie);
			factory7->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD dwCookie) override
		{
			IDXGIFactory7 *factory7 = nullptr;
			HRESULT hr = QueryFactory7(&factory7);
			if (FAILED(hr))
				return hr;
			hr = factory7->UnregisterAdaptersChangedEvent(dwCookie);
			factory7->Release();
			return hr;
		}

	public:
		std::atomic<long> mRefCount{1};
		IDXGIFactory *mFactory = nullptr;
	};

	class SwapChainWrapper final : public IDXGISwapChain4, public WrapperBase
	{
	public:
		explicit SwapChainWrapper(IDXGISwapChain *swapChain)
			: WrapperBase(swapChain)
		{
			mSwapChain = swapChain;
			// Present1 is a per-frame hot path. Keep the native v1 interface
			// for the lifetime of the wrapper instead of querying it on every
			// call (the wrapper itself already guarantees this interface).
			if (mSwapChain) {
				mSwapChain->QueryInterface(IID_PPV_ARGS(&mSwapChain1));
				mSwapChain->QueryInterface(IID_PPV_ARGS(&mSwapChain2));
				mSwapChain->QueryInterface(IID_PPV_ARGS(&mSwapChain3));
				mSwapChain->QueryInterface(IID_PPV_ARGS(&mSwapChain4));
			}
			RegisterWrapperPointer(static_cast<IDXGIObject*>(this));
			RegisterWrapperPointer(static_cast<IDXGIDeviceSubObject*>(this));
			RegisterWrapperPointer(static_cast<IDXGISwapChain*>(this));
			RegisterWrapperPointer(static_cast<IDXGISwapChain1*>(this));
			RegisterWrapperPointer(static_cast<IDXGISwapChain2*>(this));
			RegisterWrapperPointer(static_cast<IDXGISwapChain3*>(this));
			RegisterWrapperPointer(static_cast<IDXGISwapChain4*>(this));
			AttachSelfSentinel(static_cast<IDXGIObject*>(swapChain));
			DX12_LOG("DX12Wrapper",
				"kind=swapchain,stage=create,wrapper=%p,object=%p",
				this, swapChain);
		}

		~SwapChainWrapper()
		{
			DX12HostedReShadeRuntime::Instance().ResetIfSwapChain(mSwapChain);
			// Release fake upscaling backbuffers before tearing down the swapchain.
			ReleaseFakeBackBuffers();
			// The overlay caches a native QI reference and back buffers. Release
			// them before our own references: otherwise the old flip chain stays
			// attached to the HWND and DLSS FG recreation fails with E_ACCESSDENIED.
			DX12NativeOverlayInvalidate(mSwapChain);
			// Release the frame-lifecycle owner before WrapperBase releases the
			// native object so a genuine game swapchain recreation can be selected.
			DXGIHookRuntime::ForgetSwapChain(mSwapChain);
			if (mSwapChain1) {
				mSwapChain1->Release();
				mSwapChain1 = nullptr;
			}
			if (mSwapChain2) {
				mSwapChain2->Release();
				mSwapChain2 = nullptr;
			}
			if (mSwapChain3) {
				mSwapChain3->Release();
				mSwapChain3 = nullptr;
			}
			if (mSwapChain4) {
				mSwapChain4->Release();
				mSwapChain4 = nullptr;
			}
		}

		HRESULT QuerySwapChain1(IDXGISwapChain1 **swapChain)
		{
			if (!swapChain)
				return E_POINTER;
			*swapChain = nullptr;
			if (!mSwapChain1)
				return E_NOINTERFACE;
			mSwapChain1->AddRef();
			*swapChain = mSwapChain1;
			return S_OK;
		}

		HRESULT QuerySwapChain2(IDXGISwapChain2 **swapChain)
		{
			if (!swapChain)
				return E_POINTER;
			*swapChain = nullptr;
			if (!mSwapChain2)
				return E_NOINTERFACE;
			mSwapChain2->AddRef();
			*swapChain = mSwapChain2;
			return S_OK;
		}

		HRESULT QuerySwapChain3(IDXGISwapChain3 **swapChain)
		{
			if (!swapChain)
				return E_POINTER;
			*swapChain = nullptr;
			if (!mSwapChain3)
				return E_NOINTERFACE;
			mSwapChain3->AddRef();
			*swapChain = mSwapChain3;
			return S_OK;
		}

		HRESULT QuerySwapChain4(IDXGISwapChain4 **swapChain)
		{
			if (!swapChain)
				return E_POINTER;
			*swapChain = nullptr;
			if (!mSwapChain4)
				return E_NOINTERFACE;
			mSwapChain4->AddRef();
			*swapChain = mSwapChain4;
			return S_OK;
		}

		void *GetSwapChainWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IDXGISwapChain4)))
				return static_cast<IDXGISwapChain4*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGISwapChain3)))
				return static_cast<IDXGISwapChain3*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGISwapChain2)))
				return static_cast<IDXGISwapChain2*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGISwapChain1)))
				return static_cast<IDXGISwapChain1*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGISwapChain)))
				return static_cast<IDXGISwapChain*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIDeviceSubObject)))
				return static_cast<IDXGIDeviceSubObject*>(this);
			if (IsEqualIID(riid, __uuidof(IDXGIObject)))
				return static_cast<IDXGIObject*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;

			if (IsEqualIID(riid, IID_DX12PassThroughObject)) {
				if (!mSwapChain)
					return E_NOINTERFACE;
				mSwapChain->AddRef();
				*ppvObject = mSwapChain;
				return S_OK;
			}

			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mSwapChain, riid, IsDxgiSwapChainWrapperIid)) {
				*ppvObject = GetSwapChainWrapperInterface(riid);
				if (*ppvObject) {
					AddRef();
					return S_OK;
				}
			}

			HRESULT hr = mSwapChain->QueryInterface(riid, ppvObject);
			if (SUCCEEDED(hr) && !DX12Wrapper::WrapDXGISwapChainResult(riid, ppvObject))
				TryWrapKnownD3D12Result(riid, ppvObject);
			return hr;
		}

		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return static_cast<ULONG>(++mRefCount);
		}

		ULONG STDMETHODCALLTYPE Release() override
		{
			return ReleaseWithRegistry(mRefCount);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) override
		{
			return mSwapChain->SetPrivateData(Name, DataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) override
		{
			return mSwapChain->SetPrivateDataInterface(Name, pUnknown);
		}

		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) override
		{
			return mSwapChain->GetPrivateData(Name, pDataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override
		{
			HRESULT hr = mSwapChain->GetParent(riid, ppParent);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapDXGIFactoryResult(riid, ppParent);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppDevice) override
		{
			HRESULT hr = mSwapChain->GetDevice(riid, ppDevice);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapD3D12DeviceResult(riid, ppDevice);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override
		{
			const HRESULT hr = DX12WrapperRuntimeUtils::Present(mSwapChain, SyncInterval, Flags);
			if (SUCCEEDED(hr) && mUpscalingActive && mFakeSwapChain &&
				!(Flags & DXGI_PRESENT_TEST) && hr != DXGI_STATUS_OCCLUDED) {
				mFakeSwapChain->Present(0, 0);
				DX12DeviceConfig::SetFakeBackBufferIndex(mSwapChain, mFakeSwapChain->GetCurrentBackBufferIndex());
			}
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void **ppSurface) override
		{
			if (mUpscalingActive && Buffer < mFakeBackBuffers.size() && mFakeBackBuffers[Buffer]) {
				HRESULT hr = mFakeBackBuffers[Buffer]->QueryInterface(riid, ppSurface);
				if (SUCCEEDED(hr) && ppSurface && *ppSurface)
					DX12Wrapper::WrapD3D12ResourceResult(riid, ppSurface);
				return hr;
			}
			HRESULT hr = mSwapChain->GetBuffer(Buffer, riid, ppSurface);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapD3D12ResourceResult(riid, ppSurface);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget) override
		{
			IDXGIOutput *nativeTarget = reinterpret_cast<IDXGIOutput*>(DX12Wrapper::Unwrap(pTarget));
			if (mUpscalingActive) {
				BOOL currentFullscreen = FALSE;
				IDXGIOutput *currentTarget = nullptr;
				mSwapChain->GetFullscreenState(&currentFullscreen, &currentTarget);
				if (currentTarget)
					currentTarget->Release();
				if (currentFullscreen && Fullscreen)
					return S_OK;
				if (DX12DeviceConfig::Upscaling() == 2)
					Fullscreen = TRUE;
			} else if (DX12DeviceConfig::FullScreen() > 0) {
				if (DX12DeviceConfig::FullScreen() == 2)
					DX12DeviceWindowHooks::InstallSetWindowPosHookIfNeeded();
				Fullscreen = TRUE;
			}
			return mSwapChain->SetFullscreenState(Fullscreen, nativeTarget);
		}

		HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget) override
		{
			return mSwapChain->GetFullscreenState(pFullscreen, ppTarget);
		}

		HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *pDesc) override
		{
			HRESULT hr = mSwapChain->GetDesc(pDesc);
			if (SUCCEEDED(hr) && pDesc && mUpscalingActive && mGameWidth > 0 && mGameHeight > 0) {
				pDesc->BufferDesc.Width = mGameWidth;
				pDesc->BufferDesc.Height = mGameHeight;
			}
			return hr;
		}

		HRESULT STDMETHODCALLTYPE ResizeBuffers(
			UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override
		{
			DX12HostedReShadeRuntime::Instance().ResetIfSwapChain(mSwapChain);
			const UINT effectiveW = Width > 0 ? Width : mGameWidth;
			const UINT effectiveH = Height > 0 ? Height : mGameHeight;
			if (effectiveW > 0 && effectiveH > 0)
				DX12DeviceConfig::RecordSwapChainResolution(effectiveW, effectiveH);
			if (mUpscalingActive) {
				if (!DX12InternalReplayState::IsActive())
					DX12NativeOverlayInvalidate(mSwapChain);
				const UINT targetCount = BufferCount > 0 ? BufferCount : static_cast<UINT>(mFakeBackBuffers.size());
				const DXGI_FORMAT targetFmt = NewFormat != DXGI_FORMAT_UNKNOWN ? NewFormat : mFakeFormat;
				const HRESULT hr = RecreateFakeBackBuffers(targetCount, effectiveW, effectiveH, targetFmt);
				if (FAILED(hr)) {
					RollbackUpscalingState();
				} else if (effectiveW > 0 && effectiveH > 0 &&
					DX12DeviceConfig::GetResolutionFrom() != DX12GetResolutionFrom::DepthStencil) {
					DX12SetTextureMatchResolution(effectiveW, effectiveH);
				}
				return hr;
			}
			return DX12WrapperRuntimeUtils::ResizeBuffers(
				mSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
		}

		HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *pNewTargetParameters) override
		{
			if (!pNewTargetParameters)
				return mSwapChain->ResizeTarget(nullptr);
			DXGI_MODE_DESC mode = *pNewTargetParameters;
			if (mUpscalingActive) {
				if (mode.Width > 0 && mode.Height > 0)
					DX12DeviceConfig::SetGameInternalSize(mode.Width, mode.Height);
				if (DX12DeviceConfig::Upscaling() == 2 && mUpscaleWidth > 0 && mUpscaleHeight > 0) {
					DEVMODEW dm{};
					dm.dmSize = sizeof(dm);
					dm.dmPelsWidth = mUpscaleWidth;
					dm.dmPelsHeight = mUpscaleHeight;
					dm.dmBitsPerPel = 32;
					dm.dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT;
					const LONG res = ChangeDisplaySettingsExW(nullptr, &dm, nullptr, CDS_FULLSCREEN, nullptr);
					return res == DISP_CHANGE_SUCCESSFUL ? S_OK : DXGI_ERROR_INVALID_CALL;
				}
				if (mUpscaleWidth > 0)
					mode.Width = mUpscaleWidth;
				if (mUpscaleHeight > 0)
					mode.Height = mUpscaleHeight;
				ApplyDeviceForceDisplayMode(&mode);
				DX12DeviceConfig::SetUpscalingHooksArmed(false);
				const HRESULT hr = mSwapChain->ResizeTarget(&mode);
				DX12DeviceConfig::SetUpscalingHooksArmed(true);
				return hr;
			}
			ApplyDeviceForceDisplayMode(&mode);
			return mSwapChain->ResizeTarget(&mode);
		}

		HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **ppOutput) override
		{
			HRESULT hr = mSwapChain->GetContainingOutput(ppOutput);
			if (SUCCEEDED(hr) && ppOutput && *ppOutput && DX12DeviceConfig::NeedsOutputModeHook())
				TryWrapDxgiOutput(__uuidof(IDXGIOutput), reinterpret_cast<void**>(ppOutput));
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *pStats) override
		{
			return mSwapChain->GetFrameStatistics(pStats);
		}

		HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *pLastPresentCount) override
		{
			return mSwapChain->GetLastPresentCount(pLastPresentCount);
		}

		HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->GetDesc1(pDesc);
			swapChain1->Release();
			if (SUCCEEDED(hr) && pDesc && mUpscalingActive && mGameWidth > 0 && mGameHeight > 0) {
				pDesc->Width = mGameWidth;
				pDesc->Height = mGameHeight;
			}
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->GetFullscreenDesc(pDesc);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetHwnd(HWND *pHwnd) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->GetHwnd(pHwnd);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void **ppUnk) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->GetCoreWindow(refiid, ppUnk);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE Present1(
			UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) override
		{
			if (!mSwapChain1)
				return DXGI_ERROR_UNSUPPORTED;
			const HRESULT hr = DX12WrapperRuntimeUtils::Present1(
				mSwapChain1, SyncInterval, PresentFlags, pPresentParameters);
			if (SUCCEEDED(hr) && mUpscalingActive && mFakeSwapChain &&
				!(PresentFlags & DXGI_PRESENT_TEST) && hr != DXGI_STATUS_OCCLUDED) {
				mFakeSwapChain->Present(0, 0);
				DX12DeviceConfig::SetFakeBackBufferIndex(mSwapChain, mFakeSwapChain->GetCurrentBackBufferIndex());
			}
			return hr;
		}

		BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			if (FAILED(QuerySwapChain1(&swapChain1)))
				return FALSE;
			BOOL supported = swapChain1->IsTemporaryMonoSupported();
			swapChain1->Release();
			return supported;
		}

		HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **ppRestrictToOutput) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->GetRestrictToOutput(ppRestrictToOutput);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *pColor) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->SetBackgroundColor(pColor);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *pColor) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->GetBackgroundColor(pColor);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->SetRotation(Rotation);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *pRotation) override
		{
			IDXGISwapChain1 *swapChain1 = nullptr;
			HRESULT hr = QuerySwapChain1(&swapChain1);
			if (FAILED(hr))
				return hr;
			hr = swapChain1->GetRotation(pRotation);
			swapChain1->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override
		{
			IDXGISwapChain2 *swapChain2 = nullptr;
			HRESULT hr = QuerySwapChain2(&swapChain2);
			if (FAILED(hr))
				return hr;
			hr = swapChain2->SetSourceSize(Width, Height);
			swapChain2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *pWidth, UINT *pHeight) override
		{
			IDXGISwapChain2 *swapChain2 = nullptr;
			HRESULT hr = QuerySwapChain2(&swapChain2);
			if (FAILED(hr))
				return hr;
			hr = swapChain2->GetSourceSize(pWidth, pHeight);
			swapChain2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override
		{
			IDXGISwapChain2 *swapChain2 = nullptr;
			HRESULT hr = QuerySwapChain2(&swapChain2);
			if (FAILED(hr))
				return hr;
			hr = swapChain2->SetMaximumFrameLatency(MaxLatency);
			swapChain2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *pMaxLatency) override
		{
			IDXGISwapChain2 *swapChain2 = nullptr;
			HRESULT hr = QuerySwapChain2(&swapChain2);
			if (FAILED(hr))
				return hr;
			hr = swapChain2->GetMaximumFrameLatency(pMaxLatency);
			swapChain2->Release();
			return hr;
		}

		HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
		{
			IDXGISwapChain2 *swapChain2 = nullptr;
			if (FAILED(QuerySwapChain2(&swapChain2)))
				return nullptr;
			HANDLE handle = swapChain2->GetFrameLatencyWaitableObject();
			// The engine blocks its render thread on this handle. Frame
			// generation re-creates the swap chain, so the handle changes with
			// it - and a stall on a handle that no longer belongs to the live
			// swap chain is invisible in a stack dump (the wait is a plain
			// WaitForMultipleObjects). One line per call pairs the handle with
			// the swap chain identity so the next freeze can be matched against
			// the Present that follows.
			DX12_LOG_FLUSH("DX12FrameLatency",
				"\"event\":\"get_waitable\",\"swapchain\":\"%p\",\"handle\":\"%p\"",
				mSwapChain, handle);
			DX12_DIAG_REGISTER_FRAME_LATENCY_WAITABLE(mSwapChain, handle);
			swapChain2->Release();
			return handle;
		}

		HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *pMatrix) override
		{
			IDXGISwapChain2 *swapChain2 = nullptr;
			HRESULT hr = QuerySwapChain2(&swapChain2);
			if (FAILED(hr))
				return hr;
			hr = swapChain2->SetMatrixTransform(pMatrix);
			swapChain2->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *pMatrix) override
		{
			IDXGISwapChain2 *swapChain2 = nullptr;
			HRESULT hr = QuerySwapChain2(&swapChain2);
			if (FAILED(hr))
				return hr;
			hr = swapChain2->GetMatrixTransform(pMatrix);
			swapChain2->Release();
			return hr;
		}

		UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
		{
			if (mUpscalingActive && mFakeSwapChain) {
				const UINT fakeIndex = mFakeSwapChain->GetCurrentBackBufferIndex();
				DX12DeviceConfig::SetFakeBackBufferIndex(mSwapChain, fakeIndex);
				return fakeIndex;
			}
			IDXGISwapChain3 *swapChain3 = nullptr;
			if (FAILED(QuerySwapChain3(&swapChain3)))
				return 0;
			UINT index = swapChain3->GetCurrentBackBufferIndex();
			swapChain3->Release();
			if (mUpscalingActive && !mFakeBackBuffers.empty())
				index %= static_cast<UINT>(mFakeBackBuffers.size());
			return index;
		}

		HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(
			DXGI_COLOR_SPACE_TYPE ColorSpace, UINT *pColorSpaceSupport) override
		{
			IDXGISwapChain3 *swapChain3 = nullptr;
			HRESULT hr = QuerySwapChain3(&swapChain3);
			if (FAILED(hr))
				return hr;
			hr = swapChain3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
			swapChain3->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override
		{
			IDXGISwapChain3 *swapChain3 = nullptr;
			HRESULT hr = QuerySwapChain3(&swapChain3);
			if (FAILED(hr))
				return hr;
			hr = swapChain3->SetColorSpace1(ColorSpace);
			swapChain3->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE ResizeBuffers1(
			UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
			UINT SwapChainFlags, const UINT *pCreationNodeMask, IUnknown *const *ppPresentQueue) override
		{
			IDXGISwapChain3 *swapChain3 = nullptr;
			HRESULT hr = QuerySwapChain3(&swapChain3);
			if (FAILED(hr))
				return hr;
			// Same contract as the plain ResizeBuffers path: the swap chain
			// pointer and the buffer indices survive the resize, so the cached
			// back-buffer view must be dropped or the next overlay draw binds a
			// descriptor of a destroyed buffer.
			if (!DX12InternalReplayState::IsActive()) {
				DX12HostedReShadeRuntime::Instance().ResetIfSwapChain(mSwapChain);
				DX12NativeOverlayInvalidate(mSwapChain);
			}
			const UINT effectiveW = Width > 0 ? Width : mGameWidth;
			const UINT effectiveH = Height > 0 ? Height : mGameHeight;
			if (effectiveW > 0 && effectiveH > 0)
				DX12DeviceConfig::RecordSwapChainResolution(effectiveW, effectiveH);
			if (mUpscalingActive) {
				const UINT targetCount = BufferCount > 0 ? BufferCount : static_cast<UINT>(mFakeBackBuffers.size());
				const DXGI_FORMAT targetFmt = Format != DXGI_FORMAT_UNKNOWN ? Format : mFakeFormat;
				hr = RecreateFakeBackBuffers(targetCount, effectiveW, effectiveH, targetFmt);
				if (FAILED(hr)) {
					RollbackUpscalingState();
				} else if (effectiveW > 0 && effectiveH > 0 &&
					DX12DeviceConfig::GetResolutionFrom() != DX12GetResolutionFrom::DepthStencil) {
					DX12SetTextureMatchResolution(effectiveW, effectiveH);
				}
				swapChain3->Release();
				return hr;
			}
			std::vector<IUnknown*> unwrappedQueues;
			IUnknown *const *activeQueues = ppPresentQueue;
			UINT queueCount = BufferCount;
			if (ppPresentQueue && !queueCount) {
				DXGI_SWAP_CHAIN_DESC1 desc = {};
				if (SUCCEEDED(swapChain3->GetDesc1(&desc)))
					queueCount = desc.BufferCount;
			}
			if (ppPresentQueue && queueCount) {
				unwrappedQueues.resize(queueCount);
				for (UINT i = 0; i < queueCount; ++i)
					unwrappedQueues[i] = DX12Wrapper::Unwrap(ppPresentQueue[i]);
				activeQueues = unwrappedQueues.data();
			}
			hr = swapChain3->ResizeBuffers1(
				BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, activeQueues);
			if (SUCCEEDED(hr))
				DXGIHookRuntime::UpdateTextureMatchResolution(mSwapChain);
			if (SUCCEEDED(hr) && ppPresentQueue) {
				for (UINT i = 0; i < queueCount; ++i)
					DX12SwapChainQueues::Bind(mSwapChain, i + 1, activeQueues[i]);
				for (UINT i = queueCount; i < DXGI_MAX_SWAP_CHAIN_BUFFERS; ++i)
					mSwapChain->SetPrivateDataInterface(DX12SwapChainQueues::Key(i + 1), nullptr);
			}
			swapChain3->Release();
			return hr;
		}

		HRESULT STDMETHODCALLTYPE SetHDRMetaData(
			DXGI_HDR_METADATA_TYPE Type, UINT Size, void *pMetaData) override
		{
			IDXGISwapChain4 *swapChain4 = nullptr;
			HRESULT hr = QuerySwapChain4(&swapChain4);
			if (FAILED(hr))
				return hr;
			hr = swapChain4->SetHDRMetaData(Type, Size, pMetaData);
			swapChain4->Release();
			return hr;
		}

		void RollbackUpscalingState()
		{
			mGameWidth = 0;
			mGameHeight = 0;
			mUpscaleWidth = 0;
			mUpscaleHeight = 0;
			mFakeFormat = DXGI_FORMAT_UNKNOWN;
			mUpscalingActive = false;
			ReleaseFakeBackBuffers();
			DX12DeviceConfig::ResetBbIsUpscalingBbForFrame();
		}

		bool EnableUpscaling(
			UINT gameWidth, UINT gameHeight, UINT upscaleWidth, UINT upscaleHeight, bool wantFullscreen = false)
		{
			if (!mSwapChain || !gameWidth || !gameHeight)
				return false;
			DXGI_SWAP_CHAIN_DESC desc{};
			if (FAILED(mSwapChain->GetDesc(&desc)))
				return false;
			const UINT count = desc.BufferCount ? desc.BufferCount : 2;
			const DXGI_FORMAT format = desc.BufferDesc.Format != DXGI_FORMAT_UNKNOWN
				? desc.BufferDesc.Format : DXGI_FORMAT_R8G8B8A8_UNORM;
			mUpscaleWidth = upscaleWidth;
			mUpscaleHeight = upscaleHeight;
			if (FAILED(RecreateFakeBackBuffers(count, gameWidth, gameHeight, format))) {
				RollbackUpscalingState();
				return false;
			}
			mUpscalingActive = true;
			DX12DeviceConfig::ResetBbIsUpscalingBbForFrame();
			if (wantFullscreen || DX12DeviceConfig::Upscaling() == 2)
				mSwapChain->SetFullscreenState(TRUE, nullptr);
			return true;
		}

		bool TryCreateSecondarySwapChain(
			UINT count, UINT width, UINT height, DXGI_FORMAT format,
			std::vector<ID3D12Resource*> &outBuffers,
			IDXGISwapChain3 **outSwapChain, HWND *outWindow)
		{
			if (!mSwapChain || !outSwapChain || !outWindow)
				return false;
			*outSwapChain = nullptr;
			*outWindow = nullptr;
			outBuffers.clear();

			ID3D12CommandQueue *queue = DX12SwapChainQueues::Acquire(mSwapChain);
			if (!queue)
				return false;
			IDXGIFactory4 *factory4 = nullptr;
			if (FAILED(mSwapChain->GetParent(IID_PPV_ARGS(&factory4))) || !factory4) {
				queue->Release();
				return false;
			}

			static ATOM sFakeClassAtom = 0;
			if (!sFakeClassAtom) {
				WNDCLASSEXW wc{};
				wc.cbSize = sizeof(wc);
				wc.lpfnWndProc = DefWindowProcW;
				wc.hInstance = GetModuleHandleW(nullptr);
				wc.lpszClassName = L"DX12MigotoFakeSwapChainWnd";
				sFakeClassAtom = RegisterClassExW(&wc);
				if (!sFakeClassAtom && GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
					sFakeClassAtom = 1;
			}

			HWND dummyHwnd = CreateWindowExW(
				0, L"DX12MigotoFakeSwapChainWnd", L"", WS_POPUP,
				0, 0, static_cast<int>(width), static_cast<int>(height),
				nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			if (!dummyHwnd) {
				factory4->Release();
				queue->Release();
				return false;
			}

			DXGI_SWAP_CHAIN_DESC1 scDesc{};
			scDesc.Width = width;
			scDesc.Height = height;
			scDesc.Format = format;
			scDesc.Stereo = FALSE;
			scDesc.SampleDesc.Count = 1;
			scDesc.SampleDesc.Quality = 0;
			scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			scDesc.BufferCount = count < 2 ? 2 : count;
			scDesc.Scaling = DXGI_SCALING_STRETCH;
			scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			scDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
			scDesc.Flags = 0;

			IDXGISwapChain1 *sc1 = nullptr;
			HRESULT hr = factory4->CreateSwapChainForHwnd(queue, dummyHwnd, &scDesc, nullptr, nullptr, &sc1);
			factory4->Release();
			queue->Release();
			if (FAILED(hr) || !sc1) {
				DestroyWindow(dummyHwnd);
				return false;
			}
			IDXGISwapChain3 *sc3 = nullptr;
			hr = sc1->QueryInterface(IID_PPV_ARGS(&sc3));
			sc1->Release();
			if (FAILED(hr) || !sc3) {
				DestroyWindow(dummyHwnd);
				return false;
			}

			outBuffers.reserve(scDesc.BufferCount);
			for (UINT i = 0; i < scDesc.BufferCount; ++i) {
				ID3D12Resource *buf = nullptr;
				hr = sc3->GetBuffer(i, IID_PPV_ARGS(&buf));
				if (FAILED(hr) || !buf) {
					for (ID3D12Resource *r : outBuffers)
						r->Release();
					outBuffers.clear();
					sc3->Release();
					DestroyWindow(dummyHwnd);
					return false;
				}
				outBuffers.push_back(buf);
			}
			*outSwapChain = sc3;
			*outWindow = dummyHwnd;
			return true;
		}

		HRESULT RecreateFakeBackBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format)
		{
			if (!mSwapChain || !count || !width || !height ||
				format == DXGI_FORMAT_UNKNOWN ||
				width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
				height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
				return E_INVALIDARG;

			if (DX12DeviceConfig::UpscaleMode() == 1) {
				const UINT scCount = count < 2 ? 2 : count;
				if (mFakeSwapChain) {
					// Release all back-buffer references before ResizeBuffers (DXGI requirement).
					DX12DeviceConfig::UnregisterFakeBackBuffers(mSwapChain);
					for (ID3D12Resource *r : mFakeBackBuffers) {
						if (r)
							r->Release();
					}
					mFakeBackBuffers.clear();
					const HRESULT resizeHr = mFakeSwapChain->ResizeBuffers(scCount, width, height, format, 0);
					if (SUCCEEDED(resizeHr)) {
						std::vector<ID3D12Resource*> resized;
						resized.reserve(scCount);
						bool ok = true;
						for (UINT i = 0; i < scCount; ++i) {
							ID3D12Resource *buf = nullptr;
							if (FAILED(mFakeSwapChain->GetBuffer(i, IID_PPV_ARGS(&buf))) || !buf) {
								ok = false;
								break;
							}
							resized.push_back(buf);
						}
						if (ok) {
							mFakeBackBuffers = std::move(resized);
							mGameWidth = width;
							mGameHeight = height;
							mFakeFormat = format;
							DX12DeviceConfig::RegisterFakeBackBuffers(mSwapChain, mFakeBackBuffers);
							DX12DeviceConfig::SetFakeSwapChainActive(mSwapChain, true);
							DX12DeviceConfig::SetFakeBackBufferIndex(mSwapChain, mFakeSwapChain->GetCurrentBackBufferIndex());
							return S_OK;
						}
						for (ID3D12Resource *r : resized)
							r->Release();
					}
					// In-place ResizeBuffers failed — tear down secondary swap chain and recreate.
					ReleaseFakeBackBuffers();
				} else {
					ReleaseFakeBackBuffers();
				}
				std::vector<ID3D12Resource*> secondaryBuffers;
				IDXGISwapChain3 *secondarySc = nullptr;
				HWND secondaryHwnd = nullptr;
				if (TryCreateSecondarySwapChain(scCount, width, height, format, secondaryBuffers, &secondarySc, &secondaryHwnd)) {
					mFakeSwapChain = secondarySc;
					mFakeWindow = secondaryHwnd;
					mFakeBackBuffers = std::move(secondaryBuffers);
					mGameWidth = width;
					mGameHeight = height;
					mFakeFormat = format;
					DX12DeviceConfig::RegisterFakeBackBuffers(mSwapChain, mFakeBackBuffers);
					DX12DeviceConfig::SetFakeSwapChainActive(mSwapChain, true);
					DX12DeviceConfig::SetFakeBackBufferIndex(mSwapChain, mFakeSwapChain->GetCurrentBackBufferIndex());
					return S_OK;
				}
				// Graceful fallback to upscale_mode = 0 fake textures if secondary swap chain fails.
			}

			ID3D12Device *nativeDevice = nullptr;
			HRESULT hr = mSwapChain->GetDevice(IID_PPV_ARGS(&nativeDevice));
			if (FAILED(hr) || !nativeDevice)
				return FAILED(hr) ? hr : E_FAIL;

			D3D12_HEAP_PROPERTIES hp{};
			hp.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC rd{};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			rd.Width = width;
			rd.Height = height;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.Format = format;
			rd.SampleDesc.Count = 1;
			rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

			std::vector<ID3D12Resource*> created;
			created.reserve(count);
			for (UINT i = 0; i < count; ++i) {
				ID3D12Resource *tex = nullptr;
				hr = nativeDevice->CreateCommittedResource(
					&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PRESENT,
					nullptr, IID_PPV_ARGS(&tex));
				if (FAILED(hr) || !tex) {
					for (ID3D12Resource *r : created)
						r->Release();
					nativeDevice->Release();
					return FAILED(hr) ? hr : E_FAIL;
				}
				created.push_back(tex);
			}
			nativeDevice->Release();

			ReleaseFakeBackBuffers();
			mFakeBackBuffers = std::move(created);
			mGameWidth = width;
			mGameHeight = height;
			mFakeFormat = format;
			DX12DeviceConfig::RegisterFakeBackBuffers(mSwapChain, mFakeBackBuffers);
			DX12DeviceConfig::SetFakeSwapChainActive(mSwapChain, false);
			return S_OK;
		}

		void ReleaseFakeBackBuffers()
		{
			if (mSwapChain)
				DX12DeviceConfig::UnregisterFakeBackBuffers(mSwapChain);
			for (ID3D12Resource *r : mFakeBackBuffers) {
				if (r)
					r->Release();
			}
			mFakeBackBuffers.clear();
			if (mFakeSwapChain) {
				mFakeSwapChain->Release();
				mFakeSwapChain = nullptr;
			}
			if (mFakeWindow) {
				DestroyWindow(mFakeWindow);
				mFakeWindow = nullptr;
			}
		}

	public:
		std::atomic<long> mRefCount{1};
		IDXGISwapChain *mSwapChain = nullptr;
		IDXGISwapChain1 *mSwapChain1 = nullptr;
		IDXGISwapChain2 *mSwapChain2 = nullptr;
		IDXGISwapChain3 *mSwapChain3 = nullptr;
		IDXGISwapChain4 *mSwapChain4 = nullptr;
		IDXGISwapChain3 *mFakeSwapChain = nullptr;
		HWND mFakeWindow = nullptr;
		bool mUpscalingActive = false;
		UINT mGameWidth = 0;
		UINT mGameHeight = 0;
		UINT mUpscaleWidth = 0;
		UINT mUpscaleHeight = 0;
		DXGI_FORMAT mFakeFormat = DXGI_FORMAT_UNKNOWN;
		std::vector<ID3D12Resource*> mFakeBackBuffers;
	};

	inline void FactoryWrapper::ConfigureUpscalingIfRequested(
		IDXGISwapChain *wrappedSwapChain, bool upscalingRequested,
		UINT gameWidth, UINT gameHeight, UINT upscaleWidth, UINT upscaleHeight, bool wantFullscreen)
	{
		if (!upscalingRequested || !wrappedSwapChain)
			return;
		WrapperBase *base = WrapperBase::FindByWrapperPointer(wrappedSwapChain);
		ScopedWrapperReference ref(base);
		if (auto *sc = dynamic_cast<SwapChainWrapper*>(base))
			sc->EnableUpscaling(gameWidth, gameHeight, upscaleWidth, upscaleHeight, wantFullscreen);
	}

	class SwapChainAssistantWrapper final : public ID3D12SwapChainAssistant, public WrapperBase
	{
	public:
		explicit SwapChainAssistantWrapper(ID3D12SwapChainAssistant *assistant)
			: WrapperBase(assistant, false)
		{
			mAssistant = assistant;
			RegisterWrapperPointer(static_cast<ID3D12SwapChainAssistant*>(this));
			DX12_LOG("DX12Wrapper",
				"kind=swap_chain_assistant,stage=create,wrapper=%p,object=%p",
				this, assistant);
		}

		void *GetAuxiliaryWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) ||
				IsEqualIID(riid, __uuidof(ID3D12SwapChainAssistant)))
				return static_cast<ID3D12SwapChainAssistant*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;

			if (IsEqualIID(riid, __uuidof(IUnknown)) ||
				IsSupportedWrapperIid(mAssistant, riid, IsD3D12SwapChainAssistantIid)) {
				*ppvObject = static_cast<ID3D12SwapChainAssistant*>(this);
				AddRef();
				return S_OK;
			}

			HRESULT hr = mAssistant->QueryInterface(riid, ppvObject);
			if (SUCCEEDED(hr) && !DX12Wrapper::WrapDXGISwapChainResult(riid, ppvObject))
				TryWrapKnownD3D12Result(riid, ppvObject);
			return hr;
		}

		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return static_cast<ULONG>(++mRefCount);
		}

		ULONG STDMETHODCALLTYPE Release() override
		{
			return ReleaseWithRegistry(mRefCount);
		}

		LUID STDMETHODCALLTYPE GetLUID() override
		{
			return mAssistant->GetLUID();
		}

		HRESULT STDMETHODCALLTYPE GetSwapChainObject(REFIID riid, void **ppv) override
		{
			HRESULT hr = mAssistant->GetSwapChainObject(riid, ppv);
			if (SUCCEEDED(hr) && ppv && *ppv && !DX12Wrapper::WrapDXGISwapChainResult(riid, ppv))
				TryWrapKnownD3D12Result(riid, ppv);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE GetCurrentResourceAndCommandQueue(
			REFIID riidResource, void **ppvResource,
			REFIID riidQueue, void **ppvQueue) override
		{
			HRESULT hr = mAssistant->GetCurrentResourceAndCommandQueue(
				riidResource, ppvResource, riidQueue, ppvQueue);
			if (SUCCEEDED(hr)) {
				if (ppvResource && *ppvResource)
					DX12Wrapper::WrapD3D12ResourceResult(riidResource, ppvResource);
				if (ppvQueue && *ppvQueue)
					DX12Wrapper::WrapD3D12DeviceResult(riidQueue, ppvQueue);
			}
			return hr;
		}

		HRESULT STDMETHODCALLTYPE InsertImplicitSync() override
		{
			return mAssistant->InsertImplicitSync();
		}

	public:
		std::atomic<long> mRefCount{1};
		ID3D12SwapChainAssistant *mAssistant = nullptr;
	};


} // namespace DX12WrapperDetail

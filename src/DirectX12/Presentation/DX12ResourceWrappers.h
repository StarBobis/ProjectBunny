// Resource and heap wrappers (incl. IA hash cache entry).
// Split from DX12Wrapper.cpp; COM wrapper class definitions (inline).
#pragma once

#include <cstring>

#include "DX12WrapperCore.h"

namespace DX12WrapperDetail
{

	class ResourceWrapper final : public ID3D12Resource2, public WrapperBase
	{
	public:
		explicit ResourceWrapper(ID3D12Resource *resource)
			: WrapperBase(resource)
		{
			mResource = resource;
			if (!interfaceTable.load(std::memory_order_relaxed))
				interfaceTable.store(GetInterfaceTable(static_cast<ID3D12Resource *>(this)), std::memory_order_release);
			RegisterWrapperPointer(static_cast<ID3D12Object*>(this));
			RegisterWrapperPointer(static_cast<ID3D12DeviceChild*>(this));
			RegisterWrapperPointer(static_cast<ID3D12Pageable*>(this));
			RegisterWrapperPointer(static_cast<ID3D12Resource*>(this));
			RegisterWrapperPointer(static_cast<ID3D12Resource1*>(this));
			RegisterWrapperPointer(static_cast<ID3D12Resource2*>(this));

			// Cache the resource record eagerly so GPU VA lookups can
			// resolve through the sorted gGpuVaWrappers vector instead of
			// the pointer-chasing std::map gBufferResourceByGpuVa.
			mRecord.resource = mResource;
			mRecord.desc = mResource->GetDesc();
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed)) {
				D3D12_HEAP_PROPERTIES properties{};
				D3D12_HEAP_FLAGS flags{};
				mResource->GetHeapProperties(&properties, &flags);
				DX12Mcp::Record(DX12Mcp::Operation::Create, nullptr, mResource, nullptr, 0, 0,
					mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? mRecord.desc.Width : 0,
					mRecord.desc.Dimension, properties.Type, mRecord.desc.Format);
			}
			if (mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				mRecord.gpuVirtualAddress =
					mResource->GetGPUVirtualAddress();
				mRecord.size = mRecord.desc.Width;
				mRecord.gpuVirtualAddressRealEnd =
					mRecord.gpuVirtualAddress + mRecord.size;
				mRecord.gpuVirtualAddressOobEnd =
					mRecord.gpuVirtualAddressRealEnd;
				if (mRecord.gpuVirtualAddress && mRecord.size) {
					DX12LinkWrapperRecordIdentity(mResource, &mRecord);
					RegisterGpuVaWrapper(
						mRecord.gpuVirtualAddress,
						static_cast<void*>(this),
						&mRecord);
					mVaRegistered = true;
				}
			} else if (mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
				DX12LinkWrapperRecordIdentity(mResource, &mRecord);
			}
		}

		~ResourceWrapper()
		{
			if (mResource)
				UnregisterResource();
		}

		void UnregisterResource()
		{
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::Record(DX12Mcp::Operation::Destroy, nullptr, mResource);
			if (mVaRegistered) {
				UnregisterGpuVaWrapper(
					mRecord.gpuVirtualAddress,
					static_cast<void*>(this),
					mRecord.size);
				mVaRegistered = false;
			}
		}

		HRESULT QueryResource1(ID3D12Resource1 **resource)
		{
			return mResource->QueryInterface(IID_PPV_ARGS(resource));
		}

		HRESULT QueryResource2(ID3D12Resource2 **resource)
		{
			return mResource->QueryInterface(IID_PPV_ARGS(resource));
		}

		void *GetResourceWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(ID3D12Resource2)))
				return static_cast<ID3D12Resource2*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12Resource1)))
				return static_cast<ID3D12Resource1*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12Resource)))
				return static_cast<ID3D12Resource*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12Pageable)))
				return static_cast<ID3D12Pageable*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12DeviceChild)))
				return static_cast<ID3D12DeviceChild*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12Object)))
				return static_cast<ID3D12Object*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;
			HRESULT unwrapHr = E_NOINTERFACE;
			if (TryHandleReShadeUnwrappedObject(mResource, riid, ppvObject, unwrapHr))
				return unwrapHr;
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mResource, riid, IsD3D12ResourceWrapperIid)) {
				*ppvObject = GetResourceWrapperInterface(riid);
				if (*ppvObject) {
					AddRef();
					return S_OK;
				}
			}
			HRESULT hr = mResource->QueryInterface(riid, ppvObject);
			if (SUCCEEDED(hr))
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

		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override
		{
			return mResource->GetPrivateData(guid, pDataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override
		{
			return mResource->SetPrivateData(guid, DataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override
		{
			return mResource->SetPrivateDataInterface(guid, pData);
		}

		HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override
		{
			return mResource->SetName(Name);
		}

		HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppvDevice) override
		{
			HRESULT hr = mResource->GetDevice(riid, ppvDevice);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapD3D12DeviceResult(riid, ppvDevice);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) override
		{
			DX12_PROF_CREATE_SCOPE(ResourceMapWrapper, Original);
			// Route through the tracker so buffer content capture keeps
			// working in wrapper mode (no inline Map/Unmap code patch).
			const HRESULT hr = DX12ResourceTrackerHookRuntime::WrappedResourceMap(
				mResource, Subresource, pReadRange, ppData);
			if (SUCCEEDED(hr) && DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::Record(DX12Mcp::Operation::Map, nullptr, mResource, nullptr,
					0, 0, 0, Subresource, pReadRange != nullptr);
			return hr;
		}

		void STDMETHODCALLTYPE Unmap(UINT Subresource, const D3D12_RANGE *pWrittenRange) override
		{
			DX12_PROF_CREATE_SCOPE(ResourceUnmapWrapper, Original);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed) &&
				(!pWrittenRange || pWrittenRange->End > pWrittenRange->Begin)) {
				const UINT64 offset = pWrittenRange ? pWrittenRange->Begin : 0;
				const UINT64 bytes = pWrittenRange ? pWrittenRange->End - pWrittenRange->Begin :
					(mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? mRecord.desc.Width : 0);
				DX12Mcp::Record(DX12Mcp::Operation::Unmap, nullptr, mResource, nullptr,
					offset, 0, bytes, Subresource, pWrittenRange != nullptr);
			}
			DX12ResourceTrackerHookRuntime::WrappedResourceUnmap(
				mResource, Subresource, pWrittenRange, mRecord.desc.Width, _ReturnAddress());
			if ((!pWrittenRange || pWrittenRange->End > pWrittenRange->Begin) &&
				(mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				 mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
				DX12MarkResourceHashContaminated(
					mResource, Subresource, nullptr, 0, DX12HashContaminationMap, false);
				if (mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
					DX12DHashMarkSubresourceUpdatedEx(mResource, Subresource, true);
			}
		}

		D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override
		{
			return mRecord.desc;
		}

		D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override
		{
			// Buffer GPU VAs are immutable for the resource's lifetime and
			// cached in the constructor, so the hot path is one load instead
			// of a virtual call into the driver. A buffer whose VA was still
			// zero (e.g. a reserved/tiled resource) falls back to the live
			// query; non-buffer resources report zero as before.
			if (mRecord.gpuVirtualAddress)
				return mRecord.gpuVirtualAddress;
			if (mRecord.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
				return 0;
			return mResource->GetGPUVirtualAddress();
		}

		HRESULT STDMETHODCALLTYPE WriteToSubresource(
			UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData,
			UINT SrcRowPitch, UINT SrcDepthPitch) override
		{
			DX12_PROF_CREATE_SCOPE(ResourceReadWriteWrapper, Original);
			HRESULT hr = mResource->WriteToSubresource(
				DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
			if (SUCCEEDED(hr) && pSrcData) {
				if (DX12Mcp::Tracing.load(std::memory_order_relaxed)) {
					const bool buffer = mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
					const UINT64 bytes = !buffer ? 0 : pDstBox ?
						pDstBox->right - pDstBox->left : mRecord.desc.Width;
					DX12Mcp::Record(DX12Mcp::Operation::WriteSubresource, nullptr, mResource, nullptr,
						buffer && pDstBox ? pDstBox->left : 0, 0, bytes,
						DstSubresource, SrcRowPitch, SrcDepthPitch, pSrcData);
				}
				const D3D12_RESOURCE_DESC desc = mRecord.desc;
				if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
				    DstSubresource == 0) {
					UINT64 offset = 0;
					UINT64 bytes = desc.Width;
					if (pDstBox) {
						offset = pDstBox->left;
						bytes = pDstBox->right > pDstBox->left ?
							static_cast<UINT64>(pDstBox->right - pDstBox->left) : 0;
					}
					if (bytes != 0) {
						DX12CacheBufferContentRange(
							mResource,
							offset,
							pSrcData,
							static_cast<size_t>(bytes));
						if (DX12FrameAnalysisState::IsCapturing() &&
							(DX12AnalysisOptions::ActiveOptionsFast() & DX12AnalysisOptions::DumpOnUpdate)) {
							DX12FrameAnalysis::WriteImmediateUpdateBuffer(
								L"update", mResource, pSrcData, bytes, DX12AnalysisOptions::ActiveOptionsFast());
						}
					} else {
						DX12InvalidateBufferContent(mResource);
					}
				} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
					desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
					desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
					bool isPartialBox = false;
					if (pDstBox) {
						const UINT mips = desc.MipLevels ? desc.MipLevels : 1u;
						const UINT mip = DstSubresource % mips;
						const UINT mipW = (std::max)(1u, static_cast<UINT>(desc.Width >> (std::min)(mip, 31u)));
						const UINT mipH = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1u :
							(std::max)(1u, desc.Height >> (std::min)(mip, 31u));
						const UINT mipD = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
							(std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize) >> (std::min)(mip, 31u)) : 1u;
						isPartialBox = (pDstBox->left != 0 || pDstBox->top != 0 || pDstBox->front != 0 ||
							pDstBox->right != mipW || pDstBox->bottom != mipH || pDstBox->back != mipD);
					}
					DX12DHashMarkSubresourceUpdatedEx(mResource, DstSubresource, !isPartialBox);
					DX12MarkResourceHashContaminated(
						mResource, DstSubresource, nullptr, 0, DX12HashContaminationUpdate, isPartialBox);
					if (DstSubresource == 0) {
						const UINT64 flags = DX12HotPathState::HookWorkFlags;
						if (DX12HotPathState::NeedsTextureHashTracking(flags)) {
							const int trackUpdates = DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed);
							if (trackUpdates == 1 || !DX12HasCachedTextureHash(mResource)) {
								if (!pDstBox) {
									const UINT width = static_cast<UINT>(desc.Width);
									const UINT64 rowBytes = DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, width);
									const UINT rowCount = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ?
										1u : DX12TextureHashUtils::Texture2DTopMipRowCount(desc.Format, desc.Height);
									const UINT64 rowPitch = SrcRowPitch ? static_cast<UINT64>(SrcRowPitch) : rowBytes;
									const UINT64 slicePitch = SrcDepthPitch ? static_cast<UINT64>(SrcDepthPitch) :
										rowPitch * rowCount;
									uint32_t hash = 0;
									uint32_t dataHash = 0;
									uint32_t legacyDataHash = 0;
									const bool wantDx11HashCompat =
										desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
										(DX12HasStaticTextureReplacements() || DX12HasDynamicTextureOverrideHashes());
									if (DX12TextureHashUtils::TextureTopMipHashFromLayout(
										desc, static_cast<const uint8_t *>(pSrcData),
										rowPitch, slicePitch, rowBytes, rowCount, &hash,
										wantDx11HashCompat ? &dataHash : nullptr,
										wantDx11HashCompat ? &legacyDataHash : nullptr)) {
										if (wantDx11HashCompat) {
											hash = DX12TextureHashUtils::ResolveDx11StyleTexture2DHashVariant(
												desc, hash, dataHash, legacyDataHash, DX12HasAnyTextureOverrideHash);
										}
										DX12CacheTextureHash(mResource, hash, &desc, "write_to_subresource");
									} else {
										DX12InvalidateTextureHash(mResource);
									}
								} else {
									DX12InvalidateTextureHash(mResource);
								}
							}
						}
						if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
							DX12FrameAnalysisState::IsCapturing() &&
							(DX12AnalysisOptions::ActiveOptionsFast() & DX12AnalysisOptions::DumpOnUpdate)) {
							DX12FrameAnalysis::WriteImmediateUpdateTexture(
								L"update", mResource, desc, pSrcData, SrcRowPitch, DX12AnalysisOptions::ActiveOptionsFast());
						}
					}
				}
			}
			return hr;
		}

		HRESULT STDMETHODCALLTYPE ReadFromSubresource(
			void *pDstData, UINT DstRowPitch, UINT DstDepthPitch, UINT SrcSubresource,
			const D3D12_BOX *pSrcBox) override
		{
			DX12_PROF_CREATE_SCOPE(ResourceReadWriteWrapper, Original);
			if (DX12HasDenyCpuReadOverrides() && DX12ModShouldDenyCpuRead(mResource))
				return E_ACCESSDENIED;
			return mResource->ReadFromSubresource(
				pDstData, DstRowPitch, DstDepthPitch, SrcSubresource, pSrcBox);
		}

		HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS *pHeapFlags) override
		{
			DX12_PROF_CREATE_SCOPE(ResourceQueryWrapper, Original);
			return mResource->GetHeapProperties(pHeapProperties, pHeapFlags);
		}

		HRESULT STDMETHODCALLTYPE GetProtectedResourceSession(REFIID riid, void **ppProtectedSession) override
		{
			DX12_PROF_CREATE_SCOPE(ResourceQueryWrapper, Original);
			ID3D12Resource1 *resource1 = nullptr;
			HRESULT hr = QueryResource1(&resource1);
			if (FAILED(hr))
				return hr;
			hr = resource1->GetProtectedResourceSession(riid, ppProtectedSession);
			if (SUCCEEDED(hr) && ppProtectedSession && *ppProtectedSession)
				DX12Wrapper::WrapD3D12DeviceResult(riid, ppProtectedSession);
			resource1->Release();
			return hr;
		}

		D3D12_RESOURCE_DESC1 STDMETHODCALLTYPE GetDesc1() override
		{
			DX12_PROF_CREATE_SCOPE(ResourceQueryWrapper, Original);
			ID3D12Resource2 *resource2 = nullptr;
			if (FAILED(QueryResource2(&resource2)))
				return D3D12_RESOURCE_DESC1();
			D3D12_RESOURCE_DESC1 desc = resource2->GetDesc1();
			resource2->Release();
			return desc;
		}

	public:
		std::atomic<long> mRefCount{1};
		ID3D12Resource *mResource = nullptr;
		ResourceRecord mRecord = {};
		bool mVaRegistered = false;


		ResourceRecord *GetResourceRecord() override { return &mRecord; }

		static const void *InterfaceTable()
		{
			return interfaceTable.load(std::memory_order_acquire);
		}

		static ID3D12Resource *TryUnwrapWithTable(ID3D12Resource *resource, const void *table)
		{
			if (!resource || !table || GetInterfaceTable(resource) != table)
				return nullptr;
			return static_cast<ResourceWrapper *>(resource)->mResource;
		}

		static ID3D12Resource *TryUnwrapBarrierTransitionWithTable(
			ID3D12Resource *resource,
			const void *table,
			UINT subresource,
			D3D12_RESOURCE_BARRIER_FLAGS flags,
			D3D12_RESOURCE_STATES stateAfter)
		{
			if (!resource || !table || GetInterfaceTable(resource) != table)
				return nullptr;
			auto *wrapper = static_cast<ResourceWrapper *>(resource);
			if ((subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || subresource == 0) &&
				wrapper->mRecord.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
				!(wrapper->mRecord.desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
					D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
				wrapper->mRecord.ObserveSubresource0(flags, stateAfter);
			}
			return wrapper->mResource;
		}

		static const ResourceRecord *TryGetRecord(ID3D12Resource *resource, ID3D12Resource **outRaw)
		{
			const void *table = interfaceTable.load(std::memory_order_acquire);
			if (!resource || !table || GetInterfaceTable(resource) != table)
				return nullptr;
			auto *wrapper = static_cast<ResourceWrapper *>(resource);
			if (outRaw)
				*outRaw = wrapper->mResource;
			return &wrapper->mRecord;
		}

		static ID3D12Resource *TryUnwrap(ID3D12Resource *resource)
		{
			const void *table = interfaceTable.load(std::memory_order_acquire);
			if (!resource || !table || GetInterfaceTable(resource) != table)
				return nullptr;
			// Only this final wrapper publishes its ID3D12Resource interface table.
			// The caller already owns the resource reference for the barrier.
			return static_cast<ResourceWrapper *>(resource)->mResource;
		}

	private:
		static const void *GetInterfaceTable(ID3D12Resource *resource)
		{
			// A Windows COM interface starts with its method-table pointer.
			const void *table;
			std::memcpy(&table, resource, sizeof(table));
			return table;
		}

		inline static std::atomic<const void *> interfaceTable{nullptr};
	};

	class HeapWrapper final : public ID3D12Heap, public WrapperBase
	{
	public:
		explicit HeapWrapper(ID3D12Heap *heap)
			: WrapperBase(heap)
		{
			mHeap = heap;
			RegisterWrapperPointer(static_cast<ID3D12Object*>(this));
			RegisterWrapperPointer(static_cast<ID3D12DeviceChild*>(this));
			RegisterWrapperPointer(static_cast<ID3D12Pageable*>(this));
			RegisterWrapperPointer(static_cast<ID3D12Heap*>(this));
			DX12_LOG("DX12Wrapper",
				"kind=heap,stage=create,wrapper=%p,object=%p",
				this, heap);
		}

		void *GetHeapWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(ID3D12Heap)))
				return static_cast<ID3D12Heap*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12Pageable)))
				return static_cast<ID3D12Pageable*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12DeviceChild)))
				return static_cast<ID3D12DeviceChild*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12Object)))
				return static_cast<ID3D12Object*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;
			HRESULT unwrapHr = E_NOINTERFACE;
			if (TryHandleReShadeUnwrappedObject(mHeap, riid, ppvObject, unwrapHr))
				return unwrapHr;
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mHeap, riid, IsD3D12HeapWrapperIid)) {
				*ppvObject = GetHeapWrapperInterface(riid);
				if (*ppvObject) {
					AddRef();
					return S_OK;
				}
			}
			HRESULT hr = mHeap->QueryInterface(riid, ppvObject);
			if (SUCCEEDED(hr))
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

		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override
		{
			return mHeap->GetPrivateData(guid, pDataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override
		{
			return mHeap->SetPrivateData(guid, DataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override
		{
			return mHeap->SetPrivateDataInterface(guid, pData);
		}

		HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override
		{
			return mHeap->SetName(Name);
		}

		HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppvDevice) override
		{
			HRESULT hr = mHeap->GetDevice(riid, ppvDevice);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapD3D12DeviceResult(riid, ppvDevice);
			return hr;
		}

		D3D12_HEAP_DESC STDMETHODCALLTYPE GetDesc() override
		{
			return mHeap->GetDesc();
		}

	public:
		std::atomic<long> mRefCount{1};
		ID3D12Heap *mHeap = nullptr;
	};


} // namespace DX12WrapperDetail

// DX12WrapperApi: DX12Wrapper namespace wrap/unwrap entry points and global forwarding functions.
// Split from DX12Wrapper.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <d3d12sdklayers.h>
#include <intrin.h>
#include "DX12DebugWrappers.h"
#include "DX12FactoryWrappers.h"
#include "DX12DeviceWrapper.h"

using namespace DX12WrapperDetail;

namespace DX12Wrapper
{
bool WrapD3D12DeviceResult(REFIID riid, void **device)
	{
		if (!device || !*device)
			return false;

		if (IsEqualIID(riid, __uuidof(IUnknown))) {
			if (DeviceWrapper::TryWrapCommandAllocator(__uuidof(ID3D12CommandAllocator), device))
				return true;
			if (DeviceWrapper::TryWrapFence(__uuidof(ID3D12Fence), device))
				return true;
			if (DeviceWrapper::TryWrapDescriptorHeap(__uuidof(ID3D12DescriptorHeap), device))
				return true;
			if (DeviceWrapper::TryWrapResource(__uuidof(ID3D12Resource), device))
				return true;
			if (DeviceWrapper::TryWrapHeap(__uuidof(ID3D12Heap), device))
				return true;
			if (DeviceWrapper::TryWrapPipelineState(__uuidof(ID3D12PipelineState), device))
				return true;
			if (DeviceWrapper::TryWrapRootSignature(__uuidof(ID3D12RootSignature), device))
				return true;
			if (DeviceWrapper::TryWrapQueryHeap(__uuidof(ID3D12QueryHeap), device))
				return true;
			if (DeviceWrapper::TryWrapCommandSignature(__uuidof(ID3D12CommandSignature), device))
				return true;
			if (DeviceWrapper::TryWrapLifetimeTracker(__uuidof(ID3D12LifetimeTracker), device))
				return true;
			if (DeviceWrapper::TryWrapProtectedResourceSession(__uuidof(ID3D12ProtectedResourceSession), device))
				return true;
			if (DeviceWrapper::TryWrapMetaCommand(__uuidof(ID3D12MetaCommand), device))
				return true;
			if (DeviceWrapper::TryWrapStateObject(__uuidof(ID3D12StateObject), device))
				return true;
			if (DeviceWrapper::TryWrapPipelineLibrary(__uuidof(ID3D12PipelineLibrary), device))
				return true;
			if (DeviceWrapper::TryWrapShaderCacheSession(__uuidof(ID3D12ShaderCacheSession), device))
				return true;
			if (DeviceWrapper::TryWrapCommandQueue(__uuidof(ID3D12CommandQueue), device))
				return true;
			if (DeviceWrapper::TryWrapGraphicsCommandList(__uuidof(ID3D12GraphicsCommandList), device))
				return true;
		}

		if (DeviceWrapper::TryWrapCommandAllocator(riid, device))
			return true;

		if (DeviceWrapper::TryWrapFence(riid, device))
			return true;

		if (DeviceWrapper::TryWrapDescriptorHeap(riid, device))
			return true;

		if (DeviceWrapper::TryWrapResource(riid, device))
			return true;

		if (DeviceWrapper::TryWrapHeap(riid, device))
			return true;

		if (DeviceWrapper::TryWrapPipelineState(riid, device))
			return true;

		if (DeviceWrapper::TryWrapRootSignature(riid, device))
			return true;

		if (DeviceWrapper::TryWrapQueryHeap(riid, device))
			return true;

		if (DeviceWrapper::TryWrapCommandSignature(riid, device))
			return true;

		if (DeviceWrapper::TryWrapLifetimeTracker(riid, device))
			return true;

		if (DeviceWrapper::TryWrapProtectedResourceSession(riid, device))
			return true;

		if (DeviceWrapper::TryWrapMetaCommand(riid, device))
			return true;

		if (DeviceWrapper::TryWrapStateObject(riid, device))
			return true;

		if (DeviceWrapper::TryWrapPipelineLibrary(riid, device))
			return true;

		if (DeviceWrapper::TryWrapShaderCacheSession(riid, device))
			return true;

		if (DeviceWrapper::TryWrapCommandQueue(riid, device))
			return true;

		if (DeviceWrapper::TryWrapGraphicsCommandList(riid, device))
			return true;

		if (!IsD3D12DeviceIid(riid) && !IsEqualIID(riid, __uuidof(IUnknown)))
			return false;

		return TryWrapDeviceChild<D3D12DeviceWrapper, ID3D12Device>(
			riid, device,
			[](D3D12DeviceWrapper *wrapper, REFIID interfaceIid) {
				return wrapper->GetDeviceWrapperInterface(interfaceIid);
			});
	}

	bool WrapD3D12FenceResult(REFIID riid, void **fence)
	{
		return DeviceWrapper::TryWrapFence(riid, fence);
	}

	bool WrapD3D12ResourceResult(REFIID riid, void **resource)
	{
		return DeviceWrapper::TryWrapResource(riid, resource);
	}

	bool WrapD3D12PipelineStateResult(REFIID riid, void **pipelineState)
	{
		return DeviceWrapper::TryWrapPipelineState(riid, pipelineState);
	}

	bool WrapD3D12DebugInterfaceResult(REFIID riid, void **object)
	{
		if (!object || !*object ||
			(!IsD3D12DebugInterfaceIid(riid) && !IsD3D12DredSettingsIid(riid) && !IsEqualIID(riid, __uuidof(IUnknown))))
			return false;

		if (IsEqualIID(riid, __uuidof(IUnknown))) {
			if (TryWrapAuxiliaryAs<DebugInterfaceWrapper, IUnknown>(__uuidof(ID3D12Debug), object))
				return true;
			if (TryWrapAuxiliaryAs<DredSettingsWrapper, ID3D12DeviceRemovedExtendedDataSettings>(
				__uuidof(ID3D12DeviceRemovedExtendedDataSettings), object))
				return true;
			return false;
		}

		if (IsD3D12DebugInterfaceIid(riid))
			return TryWrapAuxiliaryAs<DebugInterfaceWrapper, IUnknown>(riid, object);

		if (IsD3D12DredSettingsIid(riid))
			return TryWrapAuxiliaryAs<DredSettingsWrapper, ID3D12DeviceRemovedExtendedDataSettings>(riid, object);

		return false;
	}

	bool WrapD3D12AuxiliaryResult(REFIID riid, void **object)
	{
		if (!object || !*object)
			return false;

		if (IsEqualIID(riid, __uuidof(IUnknown))) {
			if (!SupportsAnyD3D12AuxiliaryInterface(static_cast<IUnknown*>(*object)))
				return false;
			if (TryWrapAuxiliaryAs<DebugInterfaceWrapper, IUnknown>(__uuidof(ID3D12Debug), object))
				return true;
			if (TryWrapAuxiliaryAs<DredSettingsWrapper, ID3D12DeviceRemovedExtendedDataSettings>(
				__uuidof(ID3D12DeviceRemovedExtendedDataSettings), object))
				return true;
			if (TryWrapAuxiliaryAs<DredDataWrapper, ID3D12DeviceRemovedExtendedData>(
				__uuidof(ID3D12DeviceRemovedExtendedData), object))
				return true;
			if (TryWrapAuxiliaryAs<ToolsWrapper, ID3D12Tools>(__uuidof(ID3D12Tools), object))
				return true;
			if (TryWrapAuxiliaryAs<SDKConfigurationWrapper, ID3D12SDKConfiguration>(
				__uuidof(ID3D12SDKConfiguration), object))
				return true;
			if (TryWrapAuxiliaryAs<InfoQueueWrapper, ID3D12InfoQueue>(__uuidof(ID3D12InfoQueue), object))
				return true;
			if (TryWrapAuxiliaryAs<DebugDeviceWrapper, ID3D12DebugDevice>(__uuidof(ID3D12DebugDevice), object))
				return true;
			if (TryWrapAuxiliaryAs<DebugCommandQueueWrapper, ID3D12DebugCommandQueue>(
				__uuidof(ID3D12DebugCommandQueue), object))
				return true;
			if (TryWrapAuxiliaryAs<DebugCommandListWrapper, ID3D12DebugCommandList>(
				__uuidof(ID3D12DebugCommandList), object))
				return true;
			if (TryWrapAuxiliaryAs<SharingContractWrapper, ID3D12SharingContract>(
				__uuidof(ID3D12SharingContract), object))
				return true;
			if (TryWrapAuxiliaryAs<ManualWriteTrackingResourceWrapper, ID3D12ManualWriteTrackingResource>(
				__uuidof(ID3D12ManualWriteTrackingResource), object))
				return true;
			return false;
		}

		if (!IsD3D12AuxiliaryIid(riid))
			return false;

		if (IsD3D12DebugInterfaceIid(riid))
			return TryWrapAuxiliaryAs<DebugInterfaceWrapper, IUnknown>(riid, object);
		if (IsD3D12DredSettingsIid(riid))
			return TryWrapAuxiliaryAs<DredSettingsWrapper, ID3D12DeviceRemovedExtendedDataSettings>(riid, object);
		if (IsD3D12DredDataIid(riid))
			return TryWrapAuxiliaryAs<DredDataWrapper, ID3D12DeviceRemovedExtendedData>(riid, object);
		if (IsD3D12ToolsIid(riid))
			return TryWrapAuxiliaryAs<ToolsWrapper, ID3D12Tools>(riid, object);
		if (IsD3D12SDKConfigurationIid(riid))
			return TryWrapAuxiliaryAs<SDKConfigurationWrapper, ID3D12SDKConfiguration>(riid, object);
		if (IsD3D12InfoQueueIid(riid))
			return TryWrapAuxiliaryAs<InfoQueueWrapper, ID3D12InfoQueue>(riid, object);
		if (IsD3D12DebugDeviceIid(riid))
			return TryWrapAuxiliaryAs<DebugDeviceWrapper, ID3D12DebugDevice>(riid, object);
		if (IsD3D12DebugCommandQueueIid(riid))
			return TryWrapAuxiliaryAs<DebugCommandQueueWrapper, ID3D12DebugCommandQueue>(riid, object);
		if (IsD3D12DebugCommandListIid(riid))
			return TryWrapAuxiliaryAs<DebugCommandListWrapper, ID3D12DebugCommandList>(riid, object);
		if (IsD3D12SharingContractIid(riid))
			return TryWrapAuxiliaryAs<SharingContractWrapper, ID3D12SharingContract>(riid, object);
		if (IsD3D12ManualWriteTrackingResourceIid(riid))
			return TryWrapAuxiliaryAs<ManualWriteTrackingResourceWrapper, ID3D12ManualWriteTrackingResource>(riid, object);

		return false;
	}

	bool WrapD3D12DeviceFactoryResult(REFIID riid, void **object)
	{
		if (!object || !*object || (!IsEqualIID(riid, __uuidof(ID3D12DeviceFactory)) && !IsEqualIID(riid, __uuidof(IUnknown))))
			return false;

		ID3D12DeviceFactory *factory = nullptr;
		IUnknown *originalObject = static_cast<IUnknown*>(*object);
		if (FAILED(static_cast<IUnknown*>(*object)->QueryInterface(IID_PPV_ARGS(&factory))))
			return false;

		ID3D12DeviceFactory *wrappedFactory = nullptr;
		bool ok = WrapExisting<DeviceFactoryWrapper, ID3D12DeviceFactory, ID3D12DeviceFactory>(factory, &wrappedFactory);
		factory->Release();
		if (ok) {
			*object = wrappedFactory;
			originalObject->Release();
		}
		return ok;
	}

	bool WrapDXGIFactoryResult(REFIID riid, void **factory)
	{
		if (!factory || !*factory || (!IsDxgiFactoryIid(riid) && !IsEqualIID(riid, __uuidof(IUnknown))))
			return false;

		return TryWrapDeviceChild<FactoryWrapper, IDXGIFactory>(
			riid, factory,
			[](FactoryWrapper *wrapper, REFIID interfaceIid) {
				return wrapper->GetFactoryWrapperInterface(interfaceIid);
			});
	}

	bool WrapDXGISwapChainResult(REFIID riid, void **swapChain)
	{
		if (!swapChain || !*swapChain || (!IsDxgiSwapChainIid(riid) && !IsEqualIID(riid, __uuidof(IUnknown))))
			return false;

		// Breadcrumb inside the wrapping sequence. The frame-generation swap
		// chain re-creation stalls *after* CreateSwapChainForHwnd returns, and
		// the stall dump shows no thread inside this DLL while it does - so the
		// exact step matters more than the call. WrapDXGISwapChainResult is on
		// that path for every creation route.
		DX12MarkStage("swapchain_wrap_enter");
		const bool wrapped = TryWrapDeviceChild<SwapChainWrapper, IDXGISwapChain>(
			riid, swapChain,
			[](SwapChainWrapper *wrapper, REFIID interfaceIid) {
				return wrapper->GetSwapChainWrapperInterface(interfaceIid);
			});
		DX12MarkStage("swapchain_wrap_leave");
		return wrapped;
	}

	IUnknown *Unwrap(IUnknown *object)
	{
		return WrapperBase::UnwrapObject(object);
	}

	ID3D12Resource *UnwrapResource(ID3D12Resource *resource)
	{
		if (auto *native = ResourceWrapper::TryUnwrap(resource))
			return native;
		return static_cast<ID3D12Resource *>(WrapperBase::UnwrapObject(resource));
	}

	ID3D12PipelineState *UnwrapPipelineState(ID3D12PipelineState *pipelineState)
	{
		if (auto *native = PipelineStateWrapper::TryUnwrap(pipelineState))
			return native;
		return static_cast<ID3D12PipelineState *>(WrapperBase::UnwrapObject(pipelineState));
	}

	ID3D12RootSignature *UnwrapRootSignature(ID3D12RootSignature *rootSignature)
	{
		if (auto *native = RootSignatureWrapper::TryUnwrap(rootSignature))
			return native;
		return static_cast<ID3D12RootSignature *>(WrapperBase::UnwrapObject(rootSignature));
	}

	ID3D12DescriptorHeap *UnwrapDescriptorHeap(ID3D12DescriptorHeap *heap)
	{
		if (auto *native = DescriptorHeapWrapper::TryUnwrap(heap))
			return native;
		return static_cast<ID3D12DescriptorHeap *>(WrapperBase::UnwrapObject(heap));
	}

	ID3D12CommandList *UnwrapCommandList(ID3D12CommandList *commandList)
	{
		if (auto *native = GraphicsCommandListWrapper::TryUnwrap(commandList))
			return native;
		return static_cast<ID3D12CommandList *>(WrapperBase::UnwrapObject(commandList));
	}

	ID3D12Resource *UnwrapBarrierResource(ID3D12Resource *resource)
	{
		if (!DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::LookupBarrierResources))
			if (auto *native = ResourceWrapper::TryUnwrap(resource))
				return native;
		return static_cast<ID3D12Resource *>(WrapperBase::UnwrapObject(resource));
	}

	void UnwrapResourceBarrierArray(
		const D3D12_RESOURCE_BARRIER *source,
		UINT count,
		std::vector<D3D12_RESOURCE_BARRIER> *storage,
		const D3D12_RESOURCE_BARRIER **result)
	{
		if (!result)
			return;
		*result = source;
		if (!source || !storage || !count)
			return;
		const void *resourceVtable =
			DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::LookupBarrierResources)
				? nullptr : ResourceWrapper::InterfaceTable();
		auto unwrapFast = [resourceVtable](ID3D12Resource *res) -> ID3D12Resource * {
			if (!res)
				return nullptr;
			if (auto *native = ResourceWrapper::TryUnwrapWithTable(res, resourceVtable))
				return native;
			return static_cast<ID3D12Resource *>(WrapperBase::UnwrapObject(res));
		};
		for (UINT i = 0; i < count; ++i) {
			const D3D12_RESOURCE_BARRIER &b = source[i];
			D3D12_RESOURCE_BARRIER translated;
			bool changed = false;
			switch (b.Type) {
			case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION: {
				ID3D12Resource *r = unwrapFast(b.Transition.pResource);
				if (r != b.Transition.pResource) {
					translated = b;
					translated.Transition.pResource = r;
					changed = true;
				}
				break;
			}
			case D3D12_RESOURCE_BARRIER_TYPE_ALIASING: {
				ID3D12Resource *before = unwrapFast(b.Aliasing.pResourceBefore);
				ID3D12Resource *after = unwrapFast(b.Aliasing.pResourceAfter);
				if (before != b.Aliasing.pResourceBefore || after != b.Aliasing.pResourceAfter) {
					translated = b;
					translated.Aliasing.pResourceBefore = before;
					translated.Aliasing.pResourceAfter = after;
					changed = true;
				}
				break;
			}
			case D3D12_RESOURCE_BARRIER_TYPE_UAV: {
				ID3D12Resource *r = unwrapFast(b.UAV.pResource);
				if (r != b.UAV.pResource) {
					translated = b;
					translated.UAV.pResource = r;
					changed = true;
				}
				break;
			}
			default:
				break;
			}
			if (!changed)
				continue;
			storage->resize(count);
			D3D12_RESOURCE_BARRIER *dst = storage->data();
			if (i)
				std::memcpy(dst, source, static_cast<size_t>(i) * sizeof(D3D12_RESOURCE_BARRIER));
			dst[i] = translated;
			for (UINT j = i + 1; j < count; ++j) {
				D3D12_RESOURCE_BARRIER cur = source[j];
				switch (cur.Type) {
				case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
					cur.Transition.pResource = unwrapFast(cur.Transition.pResource);
					break;
				case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
					cur.Aliasing.pResourceBefore = unwrapFast(cur.Aliasing.pResourceBefore);
					cur.Aliasing.pResourceAfter = unwrapFast(cur.Aliasing.pResourceAfter);
					break;
				case D3D12_RESOURCE_BARRIER_TYPE_UAV:
					cur.UAV.pResource = unwrapFast(cur.UAV.pResource);
					break;
				default:
					break;
				}
				dst[j] = cur;
			}
			*result = dst;
			return;
		}
	}

void Shutdown()
{
	DX12_LOG("DX12Wrapper", "stage=shutdown");
}

static ResourceWrapper *FindWrapperCoveringGpuVaInShard(
	GpuVaWrapperShard &shard, UINT64 gpuVa)
{
	if (!gpuVa)
		return nullptr;
	auto it = shard.wrappers.lower_bound(gpuVa);
	if (it != shard.wrappers.begin() &&
		(it == shard.wrappers.end() || it->first > gpuVa))
		--it;
	// VA reuse: a released resource's VA can be reused by a newer resource
	// while the released wrapper is still registered.  IA hashes cached on
	// the stale wrapper would then be served for the live resource, which
	// breaks [TextureOverride] hash matching (wrong mesh / flickering).
	// Pick the newest registration so cache lookups always hit the wrapper
	// that owns the current resource at this VA.
	ResourceWrapper *best = nullptr;
	UINT64 bestSerial = 0;
	for (; it != shard.wrappers.end() && it->first <= gpuVa; ++it) {
		const ResourceRecord *rec = it->second.record;
		if (!rec || !rec->resource)
			continue;
		if (rec->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			continue;
		const UINT64 end = rec->gpuVirtualAddressRealEnd;
		if (end > rec->gpuVirtualAddress && gpuVa < end &&
		    it->second.serial >= bestSerial) {
			best = static_cast<ResourceWrapper*>(it->second.wrapper);
			bestSerial = it->second.serial;
		}
	}
	return best;
}

} // namespace DX12Wrapper

DX12WrapperResourceRecord DX12AcquireWrapperResourceRecord(ID3D12Resource *resource)
{
	DX12WrapperResourceRecord result;
	// Barrier hooks unwrap first. FindByIdentity retains the primary wrapper
	// interface under the registry lock; transfer that reference to the reader.
	if (auto *wrapper = DX12WrapperDetail::WrapperBase::FindByIdentity(resource)) {
		result.owner.Attach(wrapper->mWrapperPointers.front());
		result.record = wrapper->GetResourceRecord();
	}
	return result;
}

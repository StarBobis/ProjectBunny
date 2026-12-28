#include "Presentation/DX12PipelineWrappers.h"
#include <functional>

namespace {

// Exercise the real registry, wrapper and address lookup without a device.
template<class Interface>
class AuditLifetimeChild : public Interface
{
public:
	ULONG refs = 1;

	ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
	ULONG STDMETHODCALLTYPE Release() override { return --refs; }
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **result) override
	{
		if (!result)
			return E_POINTER;
		*result = nullptr;
		if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Object) &&
			iid != __uuidof(ID3D12DeviceChild) && iid != __uuidof(Interface))
			return E_NOINTERFACE;
		*result = static_cast<Interface*>(this);
		AddRef();
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
};

class AuditLifetimeTracker final : public AuditLifetimeChild<ID3D12LifetimeTracker>
{
public:
	std::function<HRESULT(ID3D12DeviceChild*)> destroy;
	HRESULT STDMETHODCALLTYPE DestroyOwnedObject(ID3D12DeviceChild *child) override { return destroy(child); }
};

class AuditLifetimeBuffer final : public AuditLifetimeChild<ID3D12Resource>
{
public:
	UINT64 width = 4096;
	D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0x1fff00; }
	D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override
	{
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = width;
		return desc;
	}
	HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_NOTIMPL; }
	void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
	HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override { return E_NOTIMPL; }
};

void TestLifetimeTracker()
{
	using DX12WrapperDetail::LifetimeTrackerWrapper;
	using DX12WrapperDetail::ResourceWrapper;
	const auto registered = [](IUnknown *object, IUnknown *expected) {
		auto *found = DX12WrapperDetail::WrapperBase::FindByIdentity(object);
		DX12WrapperDetail::ScopedWrapperReference release(found);
		return found == dynamic_cast<DX12WrapperDetail::WrapperBase*>(expected);
	};
	AuditLifetimeTracker native, second;
	AuditLifetimeBuffer first;
	LifetimeTrackerWrapper tracker(&native);
	ComPtr<ID3D12Resource> held, replacement;
	ComPtr<ID3D12LifetimeTracker> sibling;
	held.Attach(new ResourceWrapper(&first));
	sibling.Attach(new LifetimeTrackerWrapper(&second));
	tracker.TrackOwnedWrapper(held.Get());
	tracker.TrackOwnedWrapper(sibling.Get());
	auto *weak = sibling.Get();
	sibling.Reset();
	const ULONG liveRefs = first.refs;
	const auto va = first.GetGPUVirtualAddress();
	DX12BufferResourceSummary summary;
	native.destroy = [&](ID3D12DeviceChild *child) {
		return child == &first ? E_ACCESSDENIED : child ? E_INVALIDARG : E_ABORT;
	};
	Require(tracker.DestroyOwnedObject(&native) == E_INVALIDARG &&
		tracker.DestroyOwnedObject(held.Get()) == E_ACCESSDENIED &&
		tracker.DestroyOwnedObject(nullptr) == E_ABORT && first.refs == liveRefs &&
		registered(&first, held.Get()) && registered(&second, weak) &&
		DX12TryResolveFromGpuVaWrapper(va + 512, 1, &summary) && summary.resource == &first &&
		DX12Wrapper::Unwrap(held.Get()) == &first && DX12Wrapper::Unwrap(weak) == &second,
		"failed destruction preserves ownership and permits retry");

	const auto generation = DX12WrapperDetail::gWrapperRegistryGeneration.load();
	native.destroy = [&](ID3D12DeviceChild *child) {
		Require(child == &first && first.refs == liveRefs, "drop temporary identity before native destruction");
		// Simulate reentrant registration of a new child at the same address.
		first.refs = 1;
		first.width = 256;
		Require(DX12WrapperDetail::gWrapperRegistryGeneration.load() != generation, "invalidate native IID cache");
		Require(registered(&first, nullptr), "do not resurrect the retiring wrapper by native address");
		replacement.Attach(new ResourceWrapper(&first));
		tracker.TrackOwnedWrapper(replacement.Get());
		return S_OK;
	};
	Require(tracker.DestroyOwnedObject(held.Get()) == S_OK &&
		registered(&first, replacement.Get()) &&
		DX12Wrapper::Unwrap(held.Get()) == held.Get() && DX12Wrapper::Unwrap(replacement.Get()) == &first &&
		DX12Wrapper::Unwrap(weak) == &second, "retire only the old wrapper");
	const auto *record = ResourceWrapper::TryGetRecord(held.Get(), nullptr);
	Require(!DX12TryResolveFromGpuVaWrapper(va + 512, 1, &summary) &&
		!ResourceWrapper::TryUnwrap(held.Get()) && record && !record->resource,
		"retire the old buffer across shards even with an outstanding reference");
	held.Reset();
	Require(first.refs == liveRefs && DX12TryResolveFromGpuVaWrapper(va, 1, &summary) &&
		summary.resourceDesc.Width == first.width, "last external release must not touch the replacement");

	native.destroy = [&](ID3D12DeviceChild *child) {
		Require(!child, "forward the null argument");
		return S_OK;
	};
	const ULONG siblingRefs = second.refs;
	Require(tracker.DestroyOwnedObject(nullptr) == S_OK &&
		!DX12TryResolveFromGpuVaWrapper(va, 1, &summary) &&
		DX12Wrapper::Unwrap(replacement.Get()) == replacement.Get() &&
		tracker.mOwnedWrappers.empty(), "retire the complete original set");
	replacement.Reset();
	Require(first.refs == liveRefs && second.refs == siblingRefs, "no native releases after destruction");
	puts("PASS lifetime tracker failure, retry, reentrant address reuse, buffer VA retirement and final releases");
}

} // namespace

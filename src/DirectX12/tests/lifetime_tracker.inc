#include "Presentation/DX12PipelineWrappers.h"
#include <functional>

namespace {

// A tracker is itself a device child. Use the same stub for both roles so
// the real wrapper registry and ownership paths can run without a device.
class AuditLifetimeTracker final : public ID3D12LifetimeTracker
{
public:
	ULONG refs = 1;
	std::function<HRESULT(ID3D12DeviceChild*)> destroy;

	ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
	ULONG STDMETHODCALLTYPE Release() override { return --refs; }
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **result) override
	{
		if (!result)
			return E_POINTER;
		*result = nullptr;
		if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Object) &&
			iid != __uuidof(ID3D12DeviceChild) && iid != __uuidof(ID3D12LifetimeTracker))
			return E_NOINTERFACE;
		*result = static_cast<ID3D12LifetimeTracker*>(this);
		AddRef();
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE DestroyOwnedObject(ID3D12DeviceChild *child) override { return destroy(child); }
};

void TestLifetimeTracker()
{
	using DX12WrapperDetail::LifetimeTrackerWrapper;
	const auto registered = [](IUnknown *object, ID3D12LifetimeTracker *expected) {
		auto *found = DX12WrapperDetail::WrapperBase::FindByIdentity(object);
		DX12WrapperDetail::ScopedWrapperReference release(found);
		return found == dynamic_cast<DX12WrapperDetail::WrapperBase*>(expected);
	};
	AuditLifetimeTracker native, first, second;
	LifetimeTrackerWrapper tracker(&native);
	ComPtr<ID3D12LifetimeTracker> held, sibling, replacement;
	held.Attach(new LifetimeTrackerWrapper(&first));
	sibling.Attach(new LifetimeTrackerWrapper(&second));
	tracker.TrackOwnedWrapper(held.Get());
	tracker.TrackOwnedWrapper(sibling.Get());
	auto *weak = sibling.Get();
	sibling.Reset();
	const ULONG liveRefs = first.refs;
	native.destroy = [&](ID3D12DeviceChild *child) {
		return child == &first ? E_ACCESSDENIED : child ? E_INVALIDARG : E_ABORT;
	};
	Require(tracker.DestroyOwnedObject(&native) == E_INVALIDARG &&
		tracker.DestroyOwnedObject(held.Get()) == E_ACCESSDENIED &&
		tracker.DestroyOwnedObject(nullptr) == E_ABORT && first.refs == liveRefs &&
		registered(&first, held.Get()) && registered(&second, weak) &&
		DX12Wrapper::Unwrap(held.Get()) == &first && DX12Wrapper::Unwrap(weak) == &second,
		"failed destruction preserves ownership and permits retry");

	native.destroy = [&](ID3D12DeviceChild *child) {
		Require(child == &first && first.refs == liveRefs, "drop temporary identity before native destruction");
		// Simulate reentrant registration of a new child at the same address.
		first.refs = 1;
		Require(registered(&first, nullptr), "do not resurrect the retiring wrapper by native address");
		replacement.Attach(new LifetimeTrackerWrapper(&first));
		tracker.TrackOwnedWrapper(replacement.Get());
		return S_OK;
	};
	Require(tracker.DestroyOwnedObject(held.Get()) == S_OK &&
		registered(&first, replacement.Get()) &&
		DX12Wrapper::Unwrap(held.Get()) == held.Get() && DX12Wrapper::Unwrap(replacement.Get()) == &first &&
		DX12Wrapper::Unwrap(weak) == &second, "retire only the old wrapper");
	held.Reset();
	Require(first.refs == liveRefs, "last external release must not touch the replacement");

	native.destroy = [&](ID3D12DeviceChild *child) {
		Require(!child, "forward the null argument");
		return S_OK;
	};
	const ULONG siblingRefs = second.refs;
	Require(tracker.DestroyOwnedObject(nullptr) == S_OK &&
		DX12Wrapper::Unwrap(replacement.Get()) == replacement.Get() &&
		tracker.mOwnedWrappers.empty(), "retire the complete original set");
	replacement.Reset();
	Require(first.refs == liveRefs && second.refs == siblingRefs, "no native releases after destruction");
	puts("PASS lifetime tracker failure, retry, reentrant address reuse and final releases");
}

} // namespace

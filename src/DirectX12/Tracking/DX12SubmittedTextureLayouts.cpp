#include "DX12SubmittedTextureLayouts.h"

#include <wrl/implements.h>
#include <atomic>
#include <mutex>
#include <vector>

namespace DX12SubmittedTextureLayouts {
namespace {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using PrivateObject = Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown>;

constexpr GUID deviceKey{0x591693f4, 0x00ee, 0x4dcd, {0xb2, 0x5a, 0x82, 0xa1, 0x8f, 0x0e, 0xbe, 0x73}};
constexpr GUID queueKey{0xa44bed4a, 0x23b4, 0x41af, {0xa9, 0x4d, 0x5a, 0x2d, 0x1a, 0xfb, 0x44, 0x71}};
constexpr GUID textureKey{0xb508b161, 0x59b3, 0x4272, {0xaa, 0xf6, 0x5a, 0x9e, 0xfc, 0x55, 0x9d, 0x14}};
constexpr GUID journalKey{0x9d252d71, 0x738f, 0x4ef0, {0xa4, 0x80, 0x93, 0xf1, 0x94, 0xc2, 0x75, 0x7c}};

// This lock orders CPU submissions with a dump's query-and-submit transaction. It never protects a GPU wait.
std::recursive_mutex submitLock;
std::atomic<bool> hasEnhancedTextures{};
std::atomic<bool> lostIdentity{};
UINT64 nextQueue = 0;
#ifdef PROJECTBUNNY_DX12_AUDIT
std::atomic<UINT64> scopes{}, listReads{}, recordingLocks{}, signalRetries{}, queueWaits{}, slowHandoffs{};
std::atomic<unsigned> failSignals{};
#endif

constexpr ULONGLONG CopyHandoffBudgetMs = 100;

HRESULT SignalCopyFence(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value)
{
#ifdef PROJECTBUNNY_DX12_AUDIT
	unsigned remaining = failSignals.load(std::memory_order_relaxed);
	while (remaining) {
		if (failSignals.compare_exchange_weak(remaining, remaining - 1, std::memory_order_relaxed))
			return E_FAIL;
	}
#endif
	return queue->Signal(fence, value);
}

struct DeviceHistory final : PrivateObject {
	std::atomic<UINT64> firstQueue{};
	std::atomic<bool> enhanced{};
	UINT64 opaqueSubmissions = 0;
	std::atomic<bool> multipleQueues{};
	bool foreignList = false;
	ComPtr<ID3D12Fence> dumpFence;
	ComPtr<ID3D12Fence> copyFence;
	ComPtr<ID3D12CommandQueue> unsignaledQueue;
	UINT64 copyValue = 0;
};

struct QueueIdentity final : PrivateObject {
	ComPtr<DeviceHistory> device;
	UINT64 id = 0;
	UINT64 waitedValue = 0;
	std::atomic<bool> observed{};

	void Observe()
	{
		if (!device || observed.load(std::memory_order_acquire))
			return;
		UINT64 first = 0;
		if (!device->firstQueue.compare_exchange_strong(first, id) && first != id)
			device->multipleQueues.store(true, std::memory_order_release);
		observed.store(true, std::memory_order_release);
	}
};

struct Texture final : PrivateObject {
	State state{Kind::Untracked};
	ComPtr<DeviceHistory> device;
	UINT64 epoch = 0;
	bool eligible = false;
	UINT mipCount = 0, arraySize = 0, planeCount = 0;

	bool CoversAll(const D3D12_BARRIER_SUBRESOURCE_RANGE &range) const
	{
		if (range.IndexOrFirstMipLevel == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
			return true;
		if (range.IndexOrFirstMipLevel != 0)
			return false;
		if (!range.NumMipLevels)
			return mipCount == 1 && arraySize == 1 && planeCount == 1;
		return range.NumMipLevels == mipCount && !range.FirstArraySlice && range.NumArraySlices == arraySize &&
			!range.FirstPlane && planeCount && range.NumPlanes == planeCount;
	}
};

struct Change {
	ComPtr<Texture> texture;
	State after;
};

struct Journal final : PrivateObject {
	std::vector<Change> changes;
	ComPtr<DeviceHistory> device;
	std::atomic<bool> closed{};

	void Add(ComPtr<Texture> texture, State after)
	{
		// Preserve order across wildcard aliasing barriers. The recording retains CPU identity only.
		if (!changes.empty() && changes.back().texture == texture)
			changes.back().after = after;
		else
			changes.push_back({std::move(texture), after});
	}
};

template<class T>
ComPtr<T> Get(ID3D12Object *object, REFGUID key)
{
	ComPtr<T> result;
	UINT bytes = sizeof(T *);
	if (object)
		object->GetPrivateData(key, &bytes, result.GetAddressOf());
	return result;
}

template<class T>
ComPtr<T> Install(ID3D12Object *object, REFGUID key)
{
	auto item = Make<T>();
	if (!item || FAILED(object->SetPrivateDataInterface(key, item.Get()))) {
		lostIdentity.store(true, std::memory_order_release);
		return {};
	}
	return item;
}

ComPtr<DeviceHistory> History(ID3D12DeviceChild *child)
{
	ComPtr<ID3D12Device> device;
	if (FAILED(child->GetDevice(IID_PPV_ARGS(&device)))) {
		lostIdentity.store(true, std::memory_order_release);
		return {};
	}
	auto history = Get<DeviceHistory>(device.Get(), deviceKey);
	return history ? history : Install<DeviceHistory>(device.Get(), deviceKey);
}

ComPtr<QueueIdentity> Queue(ID3D12CommandQueue *queue)
{
	auto stamp = Get<QueueIdentity>(queue, queueKey);
	if (!stamp && queue) {
		stamp = Install<QueueIdentity>(queue, queueKey);
		if (stamp) {
			stamp->device = History(queue);
			stamp->id = ++nextQueue;
		}
	}
	return stamp;
}

bool Removed(ID3D12CommandQueue *queue)
{
	ComPtr<ID3D12Device> device;
	return FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->GetDeviceRemovedReason());
}

void Retire(DeviceHistory &device)
{
	if (device.copyFence && device.copyValue && (device.copyFence->GetCompletedValue() >= device.copyValue ||
		(device.dumpFence && device.dumpFence->GetCompletedValue() >= 1))) {
		device.unsignaledQueue.Reset();
		device.copyFence.Reset();
		device.dumpFence.Reset();
	}
}

State EnhancedState(D3D12_BARRIER_LAYOUT layout)
{
	// COMMON can enter the legacy promotion/decay model implicitly. Do not infer its later layout.
	if (layout == D3D12_BARRIER_LAYOUT_COMMON || layout == D3D12_BARRIER_LAYOUT_UNDEFINED)
		return {};
	return {Kind::Enhanced, D3D12_RESOURCE_STATE_COMMON, layout};
}
}

#ifdef PROJECTBUNNY_DX12_AUDIT
Activity GetActivity()
{
	return {scopes.load(), listReads.load(), recordingLocks.load(),
		signalRetries.load(), queueWaits.load(), slowHandoffs.load()};
}
void FailNextCopySignals(unsigned count) { failSignals.store(count); }
void FailNextCopySignal() { FailNextCopySignals(1); }
#endif

void QueueUse::Attach(ID3D12CommandQueue *queue)
{
	std::lock_guard guard(submitLock);
	identity = Queue(queue);
}

void QueueUse::Observe() const
{
	if (auto *stamp = static_cast<QueueIdentity *>(identity.Get()))
		stamp->Observe();
}

bool HasTextureHistory(ID3D12Resource *resource)
{
	return hasEnhancedTextures.load(std::memory_order_acquire) && Get<Texture>(resource, textureKey);
}

bool NeedsSubmission(ID3D12CommandQueue *queue)
{
	if (!hasEnhancedTextures.load(std::memory_order_acquire))
		return false;
	const auto stamp = Get<QueueIdentity>(queue, queueKey);
	return !stamp || !stamp->device || stamp->device->enhanced.load(std::memory_order_acquire);
}

SubmissionScope::SubmissionScope()
{
	submitLock.lock();
#ifdef PROJECTBUNNY_DX12_AUDIT
	++scopes;
#endif
}
SubmissionScope::~SubmissionScope() { submitLock.unlock(); }

State SubmissionScope::Lookup(ID3D12CommandQueue *queue, ID3D12Resource *resource) const
{
	if (!queue || !resource)
		return {};
	if (!hasEnhancedTextures.load(std::memory_order_acquire))
		return {Kind::Untracked};
	if (lostIdentity.load(std::memory_order_acquire))
		return {};
	const auto stamp = Get<QueueIdentity>(queue, queueKey);
	if (stamp && stamp->device && !stamp->device->enhanced.load(std::memory_order_acquire))
		return {Kind::Untracked};
	const auto texture = Get<Texture>(resource, textureKey);
	if (!texture)
		return stamp && stamp->device && !stamp->device->foreignList ? State{Kind::Untracked} : State{};
	if (!stamp || !stamp->device || stamp->device->multipleQueues || stamp->device->firstQueue != stamp->id ||
		queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	if (texture->state.kind == Kind::Untracked)
		return stamp->device->foreignList ? State{} : texture->state;
	if (!texture->eligible || texture->device != stamp->device || texture->epoch != stamp->device->opaqueSubmissions)
		return {};
	return texture->state;
}

bool SubmissionScope::PrepareCopy(ID3D12CommandQueue *queue) const
{
	const auto stamp = Get<QueueIdentity>(queue, queueKey);
	if (!stamp || !stamp->device || stamp->device->firstQueue != stamp->id || stamp->device->multipleQueues)
		return false;
	auto &device = *stamp->device.Get();
	prepared = device.copyFence;
	if (!prepared) {
		ComPtr<ID3D12Device> owner;
		if (FAILED(queue->GetDevice(IID_PPV_ARGS(&owner))) ||
			FAILED(owner->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&prepared))))
			return false;
	}
	preparedOn = queue;
	return true;
}

HRESULT SubmissionScope::CopySubmitted(ID3D12CommandQueue *queue, UINT64 *ticket) const
{
	const auto stamp = Get<QueueIdentity>(queue, queueKey);
	if (!stamp || !stamp->device || preparedOn != queue || !prepared)
		return E_UNEXPECTED;
	auto &device = *stamp->device.Get();
	device.dumpFence.Reset();
	device.copyFence = std::move(prepared);
	preparedOn = nullptr;
	++device.copyValue;
	if (ticket)
		*ticket = device.copyValue;
	const HRESULT hr = SignalCopyFence(queue, device.copyFence.Get(), device.copyValue);
	device.unsignaledQueue = FAILED(hr) ? queue : nullptr;
	return hr;
}

void RecordDumpFence(ID3D12CommandQueue *queue, UINT64 ticket, ID3D12Fence *fence)
{
	if (!ticket || !fence)
		return;
	std::lock_guard guard(submitLock);
	const auto stamp = Get<QueueIdentity>(queue, queueKey);
	if (stamp && stamp->device && stamp->device->unsignaledQueue.Get() == queue &&
		stamp->device->copyValue == ticket) {
		stamp->device->dumpFence = fence;
		stamp->device->unsignaledQueue.Reset();
	}
}

void RetireCopies(ID3D12CommandQueue *queue, UINT64 completedTicket)
{
	std::lock_guard guard(submitLock);
	const auto stamp = Get<QueueIdentity>(queue, queueKey);
	if (!stamp || !stamp->device)
		return;
	auto &device = *stamp->device.Get();
	if (device.firstQueue == stamp->id && device.copyFence && completedTicket && completedTicket == device.copyValue) {
		// An independent F8 signal followed this exact copy, even if our signal failed.
		device.unsignaledQueue.Reset();
		device.copyFence.Reset();
		device.dumpFence.Reset();
	} else {
		Retire(device);
	}
}

void SubmissionScope::BeforeSubmit(ID3D12CommandQueue *queue) const
{
	const auto stamp = Queue(queue);
	if (!stamp || !stamp->device)
		return;
	auto &device = *stamp->device.Get();
	stamp->Observe();
	if (device.firstQueue == stamp->id)
		return;
	// A second queue can legally issue simultaneous reads without its own barrier. Order it after our layout restoration.
	const ULONGLONG start = GetTickCount64();
	bool slow = false;
	while (device.copyFence && device.copyValue > stamp->waitedValue) {
		Retire(device);
		if (!device.copyFence)
			break;
		if (!device.dumpFence && device.unsignaledQueue &&
			SUCCEEDED(SignalCopyFence(device.unsignaledQueue.Get(), device.copyFence.Get(), device.copyValue))) {
			device.unsignaledQueue.Reset();
#ifdef PROJECTBUNNY_DX12_AUDIT
			++signalRetries;
#endif
		}
		auto *readyFence = device.dumpFence ? device.dumpFence.Get() :
			(device.unsignaledQueue ? nullptr : device.copyFence.Get());
		const UINT64 readyValue = device.dumpFence ? 1 : device.copyValue;
		if (readyFence && SUCCEEDED(queue->Wait(readyFence, readyValue))) {
			stamp->waitedValue = device.copyValue;
#ifdef PROJECTBUNNY_DX12_AUDIT
			++queueWaits;
#endif
			break;
		}
		if (Removed(queue)) {
			device.copyFence.Reset();
			device.dumpFence.Reset();
			device.unsignaledQueue.Reset();
			break;
		}
		if (!slow && GetTickCount64() - start >= CopyHandoffBudgetMs) {
			slow = true;
#ifdef PROJECTBUNNY_DX12_AUDIT
			++slowHandoffs;
#endif
			OutputDebugStringA("DX12SubmittedTextureLayouts: awaiting copy completion after failed hand-off\n");
		}
		// Let the dump thread publish its independent fence or retire the ticket.
		submitLock.unlock();
		Sleep(slow ? 16 : 1);
		submitLock.lock();
	}
}

void SubmissionScope::Submitted(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists) const
{
	if (!queue || !count)
		return;
	const auto stamp = Queue(queue);
	if (!stamp || !stamp->device)
		return;
	auto &device = *stamp->device.Get();
	stamp->Observe();
	for (UINT i = 0; i < count; ++i) {
		#ifdef PROJECTBUNNY_DX12_AUDIT
		++listReads;
#endif
		const auto journal = Get<Journal>(lists ? lists[i] : nullptr, journalKey);
		if (!journal || !journal->closed) {
			device.foreignList = true;
			++device.opaqueSubmissions;
			continue;
		}
		for (const auto &change : journal->changes) {
			if (!change.texture) {
				++device.opaqueSubmissions;
				continue;
			}
			change.texture->state = change.after;
			change.texture->epoch = device.opaqueSubmissions;
		}
	}
}

void Created(IUnknown *createdObject, const D3D12_RESOURCE_DESC &desc, D3D12_BARRIER_LAYOUT layout, bool committed)
{
	if (!createdObject || desc.Dimension <= D3D12_RESOURCE_DIMENSION_BUFFER)
		return;
	std::lock_guard guard(submitLock);
	hasEnhancedTextures.store(true, std::memory_order_release);
	ComPtr<ID3D12Resource> physical;
	if (FAILED(createdObject->QueryInterface(IID_PPV_ARGS(&physical)))) {
		lostIdentity.store(true, std::memory_order_release);
		return;
	}
	auto *resource = physical.Get();
	auto texture = Install<Texture>(resource, textureKey);
	if (!texture)
		return;
	texture->device = History(resource);
	if (texture->device)
		texture->device->enhanced.store(true, std::memory_order_release);
	texture->state = EnhancedState(layout);
	texture->epoch = texture->device ? texture->device->opaqueSubmissions : 0;
	D3D12_HEAP_PROPERTIES heap{};
	D3D12_HEAP_FLAGS flags{};
	texture->eligible = committed && !(desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
		D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER)) && SUCCEEDED(resource->GetHeapProperties(&heap, &flags)) &&
		heap.Type == D3D12_HEAP_TYPE_DEFAULT && !(flags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER |
			D3D12_HEAP_FLAG_HARDWARE_PROTECTED));
	if (texture->eligible) {
		const auto actual = resource->GetDesc();
		texture->mipCount = actual.MipLevels;
		texture->arraySize = actual.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : actual.DepthOrArraySize;
		ComPtr<ID3D12Device> device;
		D3D12_FEATURE_DATA_FORMAT_INFO info{actual.Format};
		if (SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(&device))) &&
			SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))))
			texture->planeCount = info.PlaneCount;
	}
}

void Recording::Attach(ID3D12GraphicsCommandList *list)
{
	std::lock_guard guard(submitLock);
	auto batch = Get<Journal>(list, journalKey);
	if (!batch) {
		batch = Install<Journal>(list, journalKey);
		if (batch)
			batch->device = History(list);
	}
	journal = std::move(batch);
}

void Recording::Reset()
{
	if (auto *batch = static_cast<Journal *>(journal.Get())) {
		if (!batch->device || !batch->device->enhanced.load(std::memory_order_acquire)) {
			batch->closed.store(false, std::memory_order_release);
			return;
		}
		std::lock_guard guard(submitLock);
#ifdef PROJECTBUNNY_DX12_AUDIT
		++recordingLocks;
#endif
		batch->closed = false;
		batch->changes.clear();
	}
}

void Recording::Close(HRESULT result)
{
	if (auto *batch = static_cast<Journal *>(journal.Get()))
		batch->closed.store(SUCCEEDED(result), std::memory_order_release);
}

void Recording::Legacy(UINT count, const D3D12_RESOURCE_BARRIER *barriers)
{
	auto *batch = static_cast<Journal *>(journal.Get());
	if (!batch || !batch->device || !batch->device->enhanced.load(std::memory_order_acquire) || !barriers)
		return;
	for (UINT i = 0; i < count; ++i) {
		const auto &barrier = barriers[i];
		if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
			const auto &transition = barrier.Transition;
			auto texture = Get<Texture>(transition.pResource, textureKey);
			if (!texture)
				continue;
			const bool whole = transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
				(!transition.Subresource && texture->mipCount == 1 && texture->arraySize == 1 && texture->planeCount == 1);
			State after{};
			if (whole && !barrier.Flags && transition.StateAfter != D3D12_RESOURCE_STATE_COMMON)
				after = {Kind::Legacy, transition.StateAfter};
			batch->Add(std::move(texture), after);
		} else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
			if (!barrier.Aliasing.pResourceBefore || !barrier.Aliasing.pResourceAfter) {
				batch->Add({}, {});
			} else {
				for (auto *resource : {barrier.Aliasing.pResourceBefore, barrier.Aliasing.pResourceAfter})
					if (auto texture = Get<Texture>(resource, textureKey))
						batch->Add(std::move(texture), {});
			}
		}
	}
}

void Recording::Enhanced(UINT count, const D3D12_BARRIER_GROUP *groups)
{
	auto *batch = static_cast<Journal *>(journal.Get());
	if (!groups || !batch)
		return;
	for (UINT g = 0; g < count; ++g) {
		const auto &group = groups[g];
		if (group.Type != D3D12_BARRIER_TYPE_TEXTURE || !group.pTextureBarriers)
			continue;
		if (batch->device)
			batch->device->enhanced.store(true, std::memory_order_release);
		hasEnhancedTextures.store(true, std::memory_order_release);
		for (UINT i = 0; i < group.NumBarriers; ++i) {
			const auto &barrier = group.pTextureBarriers[i];
			if (!barrier.pResource)
				continue;
			auto texture = Get<Texture>(barrier.pResource, textureKey);
			if (!texture) {
				// Without creation provenance we cannot rule out heap aliasing or external access.
				std::lock_guard guard(submitLock);
				texture = Get<Texture>(barrier.pResource, textureKey);
				if (!texture)
					texture = Install<Texture>(barrier.pResource, textureKey);
			}
			if (!texture)
				continue;
			State after{};
			if (texture->eligible && texture->CoversAll(barrier.Subresources) &&
				barrier.SyncBefore != D3D12_BARRIER_SYNC_SPLIT && barrier.SyncAfter != D3D12_BARRIER_SYNC_SPLIT &&
				barrier.Flags == D3D12_TEXTURE_BARRIER_FLAG_NONE)
				after = EnhancedState(barrier.LayoutAfter);
			batch->Add(std::move(texture), after);
		}
	}
}
} // namespace DX12SubmittedTextureLayouts

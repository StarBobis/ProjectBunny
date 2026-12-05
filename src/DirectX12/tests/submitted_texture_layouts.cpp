#include "../Tracking/DX12SubmittedTextureLayouts.h"
#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <cstring>
#include <vector>
#include <cstdio>
#include <stdexcept>
#include <source_location>
#include <future>

namespace {
namespace Layout = DX12SubmittedTextureLayouts;
using Microsoft::WRL::ComPtr;
void Check(bool ok, const char *message)
{
	if (!ok) throw std::runtime_error(message);
}
void Hr(HRESULT hr, std::source_location where = std::source_location::current())
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "D3D12 HRESULT 0x%08lx at line %u\n",
			static_cast<unsigned long>(hr), static_cast<unsigned>(where.line()));
		throw std::runtime_error("D3D12 call failed");
	}
}

class Queue {
public:
	ComPtr<ID3D12CommandQueue> native;
	Layout::QueueUse usage;
	explicit Queue(ID3D12Device *device)
	{
		D3D12_COMMAND_QUEUE_DESC desc{};
		Hr(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&native)));
		usage.Attach(native.Get());
	}
	void Drain(ID3D12Device *device)
	{
		ComPtr<ID3D12Fence> done;
		Hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
		Hr(native->Signal(done.Get(), 1));
		Hr(done->SetEventOnCompletion(1, nullptr));
	}
	void Submit(ID3D12CommandList *list)
	{
		usage.Observe();
		if (Layout::NeedsSubmission(native.Get())) {
			Layout::SubmissionScope scope;
			scope.BeforeSubmit(native.Get());
			native->ExecuteCommandLists(1, &list);
			scope.Submitted(native.Get(), 1, &list);
		} else {
			native->ExecuteCommandLists(1, &list);
		}
	}
};

class List {
public:
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList7> native;
	Layout::Recording changes;
	explicit List(ID3D12Device *device)
	{
		Hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
		Hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&native)));
		changes.Attach(native.Get());
	}
	void Close() { const HRESULT hr = native->Close(); changes.Close(hr); Hr(hr); }
	void Reset() { Hr(native->Reset(allocator.Get(), nullptr)); changes.Reset(); }
	void Transition(ID3D12Resource *resource, D3D12_BARRIER_LAYOUT before, D3D12_BARRIER_LAYOUT after,
		UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_BARRIER_SYNC syncBefore = D3D12_BARRIER_SYNC_ALL,
		D3D12_BARRIER_SYNC syncAfter = D3D12_BARRIER_SYNC_ALL)
	{
		D3D12_TEXTURE_BARRIER barrier{};
		barrier.pResource = resource;
		barrier.SyncBefore = syncBefore;
		barrier.SyncAfter = syncAfter;
		barrier.AccessBefore = barrier.AccessAfter = D3D12_BARRIER_ACCESS_COMMON;
		barrier.LayoutBefore = before;
		barrier.LayoutAfter = after;
		barrier.Subresources.IndexOrFirstMipLevel = subresource;
		D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_TEXTURE, 1};
		group.pTextureBarriers = &barrier;
		changes.Enhanced(1, &group);
		native->Barrier(1, &group);
	}
};

void CheckMessages(ID3D12Device *device)
{
	ComPtr<ID3D12InfoQueue> info;
	if (FAILED(device->QueryInterface(IID_PPV_ARGS(&info))))
		return;
	for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
		SIZE_T bytes = 0;
		Hr(info->GetMessage(i, nullptr, &bytes));
		std::vector<unsigned char> storage(bytes);
		auto *message = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
		Hr(info->GetMessage(i, message, &bytes));
		Check(message->Severity > D3D12_MESSAGE_SEVERITY_ERROR, message->pDescription);
	}
	std::puts("D3D12 debug layer checked");
}

void Run(bool preexistingQueue)
{
	ComPtr<ID3D12Debug> debug;
	if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
		debug->EnableDebugLayer();
	ComPtr<IDXGIFactory4> factory;
	ComPtr<IDXGIAdapter> warp;
	ComPtr<ID3D12Device10> device;
	Hr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
	Hr(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)));
	Hr(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
	Queue first(device.Get());
	List list(device.Get()), secondList(device.Get());
	auto state = [&](ID3D12Resource *texture) { return Layout::SubmissionScope{}.Lookup(first.native.Get(), texture); };
	D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC1 desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = desc.Height = 64;
	desc.DepthOrArraySize = desc.SampleDesc.Count = 1;
	desc.MipLevels = 2;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> ordinary;
	Hr(device->CreateCommittedResource2(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
		nullptr, nullptr, IID_PPV_ARGS(&ordinary)));
	const auto before = Layout::GetActivity();
	for (int i = 0; i < 64; ++i) {
		list.Close();
		first.Submit(list.native.Get());
		list.Reset();
	}
	if (preexistingQueue) {
		Queue other(device.Get());
		secondList.Close();
		other.Submit(secondList.native.Get());
		other.Drain(device.Get());
	}
	const auto cold = Layout::GetActivity();
	Check(cold.scopes == before.scopes && cold.listReads == before.listReads && cold.recordingLocks == before.recordingLocks,
		"legacy recording and submission acquired layout locks or read list attachments");
	Check(!Layout::HasTextureHistory(ordinary.Get()) && state(ordinary.Get()).kind == Layout::Kind::Untracked, "ordinary legacy texture lost its previous capture path");
	D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof(options))) || !options.EnhancedBarriersSupported) {
		first.Drain(device.Get());
		std::puts("SKIP enhanced barriers unsupported by WARP");
		return;
	}
	constexpr auto common = D3D12_BARRIER_LAYOUT_COMMON;
	constexpr auto target = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
	constexpr auto source = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
	ComPtr<ID3D12Resource> texture;
	Hr(device->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc, common, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&texture)));
	Layout::Created(texture.Get(), texture->GetDesc(), common, true);
	Check(Layout::HasTextureHistory(texture.Get()), "enhanced texture is missing its capture-time identity");
	list.Transition(texture.Get(), common, target);
	list.Close();
	Check(state(texture.Get()).kind == Layout::Kind::Unsafe, "unsubmitted enhancement changed physical layout");
	first.Submit(list.native.Get());
	if (preexistingQueue) {
		Check(state(texture.Get()).kind == Layout::Kind::Unsafe, "an earlier unmarked queue submission was forgotten at activation");
		first.Drain(device.Get());
		CheckMessages(device.Get());
		return;
	}
	Check(state(texture.Get()).layout == target, "submitted full transition not published");
	secondList.Transition(texture.Get(), target, source);
	secondList.Close();
	secondList.Reset();
	secondList.Close();
	first.Submit(secondList.native.Get());
	Check(state(texture.Get()).layout == target, "discarded recording affected submitted layout");

	list.Reset();
	list.Transition(texture.Get(), target, source, 0);
	list.Close();
	first.Submit(list.native.Get());
	Check(state(texture.Get()).kind == Layout::Kind::Unsafe, "partial transition reported a uniform layout");
	list.Reset();
	list.Transition(texture.Get(), target, source, 1);
	list.Transition(texture.Get(), source, target);
	list.Close();
	first.Submit(list.native.Get());
	Check(state(texture.Get()).layout == target, "whole-resource transition did not restore proof");

	list.Reset();
	list.Transition(texture.Get(), target, common);
	D3D12_RESOURCE_BARRIER legacy{};
	legacy.Transition = {texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
	list.changes.Legacy(1, &legacy);
	list.native->ResourceBarrier(1, &legacy);
	list.Close();
	first.Submit(list.native.Get());
	Check(state(texture.Get()).kind == Layout::Kind::Legacy && state(texture.Get()).legacy == D3D12_RESOURCE_STATE_COPY_SOURCE,
		"submitted switch through COMMON did not publish legacy state");
	list.Reset();
	std::swap(legacy.Transition.StateBefore, legacy.Transition.StateAfter);
	list.changes.Legacy(1, &legacy);
	list.native->ResourceBarrier(1, &legacy);
	list.Transition(texture.Get(), common, target);
	list.Close();
	first.Submit(list.native.Get());
	list.Reset();
	list.Transition(texture.Get(), target, source);
	list.Transition(texture.Get(), source, target);
	list.Close();
	first.Submit(list.native.Get());
	first.Drain(device.Get());
	first.Submit(list.native.Get());
	Check(state(texture.Get()).layout == target, "replaying a closed layout journal lost the final transition");

	list.Reset();
	list.Transition(texture.Get(), target, source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_SPLIT);
	list.Transition(texture.Get(), target, source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_BARRIER_SYNC_SPLIT, D3D12_BARRIER_SYNC_ALL);
	list.Close();
	first.Submit(list.native.Get());
	Check(state(texture.Get()).kind == Layout::Kind::Unsafe, "a split barrier pair was mistaken for a proven full transition");
	list.Reset();
	list.Transition(texture.Get(), source, target);
	list.Close();
	first.Submit(list.native.Get());
	Check(state(texture.Get()).layout == target, "a complete transition did not recover from a split pair");
	list.Reset();
	D3D12_RESOURCE_BARRIER alias{};
	alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
	list.changes.Legacy(1, &alias);
	list.native->ResourceBarrier(1, &alias);
	list.Close();
	first.Submit(list.native.Get());
	Check(state(texture.Get()).kind == Layout::Kind::Unsafe, "a wildcard aliasing barrier preserved stale layout evidence");
	list.Reset();
	list.Transition(texture.Get(), target, source);
	list.Close();
	first.Submit(list.native.Get());
	Check(state(texture.Get()).layout == source, "a later full barrier did not re-establish the layout after aliasing");

	ComPtr<ID3D12Fence> gate, done;
	Hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
	first.Drain(device.Get());
	List foreign(device.Get());
	foreign.Close();
	Hr(first.native->Wait(gate.Get(), 1));
	UINT64 ticket = 0;
	{
		Layout::SubmissionScope scope;
		Check(scope.PrepareCopy(first.native.Get()), "prepare the independent F8 fence");
		ID3D12CommandList *empty = secondList.native.Get();
		first.native->ExecuteCommandLists(1, &empty);
		Layout::FailNextCopySignal();
		Check(FAILED(scope.CopySubmitted(first.native.Get(), &ticket)) && ticket, "failed copy signal lost its ticket");
	}
	Queue second(device.Get());
	const auto preHandoff = Layout::GetActivity();
	second.Submit(foreign.native.Get());
	const auto handoff = Layout::GetActivity();
	Check(handoff.signalRetries == preHandoff.signalRetries + 1 && handoff.queueWaits == preHandoff.queueWaits + 1,
		"unrelated first use of another queue did not retry Signal and order its GPU work");
	Hr(second.native->Signal(done.Get(), 1));
	Check(done->GetCompletedValue() == 0 && state(texture.Get()).kind == Layout::Kind::Unsafe,
		"an outstanding F8 was bypassed or the second queue left false ownership evidence");
	Hr(gate->Signal(1));
	Hr(done->SetEventOnCompletion(1, nullptr));
	Layout::RetireCopies(first.native.Get(), ticket);
	Hr(device->GetDeviceRemovedReason());
	CheckMessages(device.Get());
}

void RunHandoffTimeout()
{
	// This queue synchronization test needs no enhanced barrier interfaces.
	ComPtr<IDXGIFactory4> factory;
	ComPtr<IDXGIAdapter> warp;
	ComPtr<ID3D12Device> device;
	Hr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
	Hr(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)));
	Hr(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
	Queue first(device.Get()), second(device.Get());
	ComPtr<ID3D12Fence> gate, backup, finished;
	Hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&backup)));
	Hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&finished)));
	Hr(first.native->Wait(gate.Get(), 1));
	UINT64 ticket = 0;
	{
		Layout::SubmissionScope scope;
		scope.BeforeSubmit(first.native.Get());
		Check(scope.PrepareCopy(first.native.Get()), "prepare the independent copy fence");
		Layout::FailNextCopySignals(10000);
		Check(FAILED(scope.CopySubmitted(first.native.Get(), &ticket)) && ticket, "failed copy signal lost its ticket");
	}

	Hr(first.native->Signal(backup.Get(), 1));
	const auto before = Layout::GetActivity();
	auto submit = std::async(std::launch::async, [&] {
		Layout::SubmissionScope scope;
		scope.BeforeSubmit(second.native.Get());
		Hr(second.native->Signal(finished.Get(), 1));
	});
	const auto start = GetTickCount64();
	while (Layout::GetActivity().slowHandoffs == before.slowHandoffs && GetTickCount64() - start < 2000)
		Sleep(1);
	Layout::RecordDumpFence(first.native.Get(), ticket + 1, backup.Get());
	const bool held = submit.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout;
	Layout::RecordDumpFence(first.native.Get(), ticket, backup.Get());
	const bool submitted = submit.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
	const bool ordered = finished->GetCompletedValue() == 0;
	Hr(gate->Signal(1));
	Layout::FailNextCopySignals(0);
	submit.get();
	second.Drain(device.Get());
	Layout::RetireCopies(first.native.Get(), ticket);
	Check(held && submitted && ordered && finished->GetCompletedValue() == 1 &&
		Layout::GetActivity().queueWaits == before.queueWaits + 1,
		"the matching backup fence releases the CPU while the second queue stays ordered");
	Hr(device->GetDeviceRemovedReason());
	CheckMessages(device.Get());
}
}

int main(int argc, char **argv)
{
	try {
		if (argc == 2 && !std::strcmp(argv[1], "--handoff-timeout"))
			RunHandoffTimeout();
		else
			Run(argc == 2 && !std::strcmp(argv[1], "--preexisting-queue"));
		std::puts("PASS submitted texture layout tracking");
		return 0;
	} catch (const std::exception &e) {
		std::fprintf(stderr, "%s\n", e.what());
		return 1;
	}
}

#include "DX12Presentation.h"
#include "Runtime/DX12GpuTimeline.h"
#include "Runtime/DX12Mcp.h"

#include <algorithm>
#include <array>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

namespace DX12GpuTimeline
{
using Microsoft::WRL::ComPtr;
std::atomic<unsigned> Active{0};
std::atomic<unsigned> TaggedLists{0};

struct Entry
{
	Kind kind;
	UINT64 a, b, c;
	std::wstring label;
};

struct Recording
{
	ComPtr<ID3D12QueryHeap> heap;
	std::vector<Entry> entries;
	unsigned id;
	std::atomic<LONGLONG> closedAt{0};
};

namespace
{
constexpr UINT EntriesPerList = 4096;
constexpr UINT MaxEntries = 32768;
constexpr UINT MaxPackets = 256;
constexpr UINT PageSize = 32;

struct ListSlice
{
	ID3D12CommandList *list;
	RecordingPtr recording;
	UINT firstTick = 0;
};

struct Packet
{
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<ID3D12Fence> completion;
	ComPtr<ID3D12QueryHeap> heap;
	ComPtr<ID3D12Resource> result;
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> begin;
	ComPtr<ID3D12GraphicsCommandList> end;
	std::vector<ListSlice> lists;
	unsigned id = 0, packet = 0;
	UINT tickCount = 2, submittedLists = 0, timedLists = 0;
	long present = 0;
	Kind kind = Kind::Packet;
	D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	UINT64 gpuOrigin = 0, cpuOrigin = 0, frequency = 0;
	LONGLONG cpuReady = 0, cpuBegin = 0, cpuEnd = 0;
	LONGLONG latestListClose = 0;
	const void *waitFence = nullptr;
	UINT64 waitValue = 0, completedBefore = 0;
	HRESULT callResult = S_OK;
	bool marked = false, signaled = false;
};

struct Row
{
	unsigned packet, ordinal;
	Kind kind;
	const void *queue, *list, *fence;
	D3D12_COMMAND_LIST_TYPE type;
	LONG present;
	LONGLONG cpuReady, cpuBegin, cpuEnd;
	LONGLONG latestListClose;
	UINT closedLists;
	UINT64 beginTick, endTick, beginQpc, endQpc, frequency;
	UINT64 a, b, c;
	std::wstring label;
};

std::mutex gate;
std::unordered_map<ID3D12CommandList *, RecordingPtr> recordings;
std::deque<Packet> pending;
std::vector<Row> rows;
thread_local Scope *activeScope = nullptr;
std::atomic<unsigned> PendingCount{0};
std::atomic<unsigned> EntriesSeen{0};
std::atomic<unsigned> DroppedEntries{0};
std::atomic<bool> MeasureWaits{false};
unsigned captureId = 0, framesLeft = 0, packets = 0, submitting = 0;
#ifdef PROJECTBUNNY_DX12_AUDIT
std::atomic<bool> failNextSignal{false};
#endif
unsigned droppedPackets = 0, lostPackets = 0, untrackedLists = 0;

LONGLONG Now()
{
	LARGE_INTEGER value{};
	QueryPerformanceCounter(&value);
	return value.QuadPart;
}

UINT64 QpcFrequency()
{
	static const auto frequency = [] {
		LARGE_INTEGER value{};
		QueryPerformanceFrequency(&value);
		return static_cast<UINT64>(value.QuadPart);
	}();
	return frequency;
}

UINT64 ToQpc(const Packet &packet, UINT64 tick)
{
	if (!packet.cpuOrigin || !packet.frequency)
		return 0;
	const auto offset = (static_cast<long double>(tick) - packet.gpuOrigin) * QpcFrequency() / packet.frequency;
	return static_cast<UINT64>(packet.cpuOrigin + offset);
}

const char *Name(Kind kind)
{
	switch (kind) {
	case Kind::Packet: return "ExecuteCommandLists";
	case Kind::QueueWait: return "QueueWait";
	case Kind::Draw: return "DrawInstanced";
	case Kind::DrawIndexed: return "DrawIndexedInstanced";
	case Kind::Dispatch: return "Dispatch";
	case Kind::CopyBuffer: return "CopyBufferRegion";
	case Kind::CopyTexture: return "CopyTextureRegion";
	case Kind::CopyResource: return "CopyResource";
	case Kind::CopyTiles: return "CopyTiles";
	case Kind::Resolve: return "ResolveSubresource";
	case Kind::Barrier: return "ResourceBarrier";
	case Kind::EnhancedBarrier: return "Barrier";
	case Kind::ClearColor: return "ClearRenderTargetView";
	case Kind::ClearDepth: return "ClearDepthStencilView";
	case Kind::ClearUav: return "ClearUnorderedAccessView";
	case Kind::Discard: return "DiscardResource";
	case Kind::ExecuteIndirect: return "ExecuteIndirect";
	case Kind::ExecuteBundle: return "ExecuteBundle";
	case Kind::WriteImmediate: return "WriteBufferImmediate";
	case Kind::BuildAcceleration: return "BuildRaytracingAccelerationStructure";
	case Kind::EmitAccelerationInfo: return "EmitRaytracingAccelerationStructurePostbuildInfo";
	case Kind::CopyAcceleration: return "CopyRaytracingAccelerationStructure";
	case Kind::DispatchRays: return "DispatchRays";
	case Kind::DispatchMesh: return "DispatchMesh";
	case Kind::DispatchGraph: return "DispatchGraph";
	case Kind::ModDispatch: return "ModDispatch";
	case Kind::ModIndexSample: return "ModIndexSample";
	case Kind::ModVertexSample: return "ModVertexSample";
	case Kind::ModGateCopy: return "ModGateCopy";
	case Kind::ModDraw: return "ModDraw";
	}
	return "unknown";
}

bool HeapType(ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type, D3D12_QUERY_HEAP_TYPE &out)
{
	if (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
		out = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		return true;
	}
	if (type != D3D12_COMMAND_LIST_TYPE_COPY)
		return false;
	D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) ||
		!options.CopyQueueTimestampQueriesSupported)
		return false;
	out = D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP;
	return true;
}

bool MakeReadback(ID3D12Device *device, UINT count, UINT node, ID3D12Resource **result)
{
	D3D12_HEAP_PROPERTIES props{};
	props.Type = D3D12_HEAP_TYPE_READBACK;
	props.CreationNodeMask = props.VisibleNodeMask = node ? node : 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = UINT64(count) * sizeof(UINT64);
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	return SUCCEEDED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(result)));
}

void AddRow(const Packet &packet, Kind kind, const void *list, unsigned ordinal,
	const UINT64 *ticks, UINT64 a, UINT64 b, UINT64 c, std::wstring_view label = {})
{
	if (!ticks[0] || ticks[1] < ticks[0] || rows.size() >= MaxEntries + MaxPackets) {
		++lostPackets;
		return;
	}
	rows.push_back({packet.packet, ordinal, kind, packet.queue.Get(), list, packet.waitFence,
		packet.type, packet.present, packet.cpuReady, packet.cpuBegin, packet.cpuEnd,
		kind == Kind::Packet ? packet.latestListClose : 0,
		kind == Kind::Packet ? static_cast<UINT>(packet.lists.size()) : 0, ticks[0], ticks[1],
		ToQpc(packet, ticks[0]), ToQpc(packet, ticks[1]), packet.frequency, a, b, c, std::wstring(label)});
}

void Publish(const Packet &packet)
{
	if (!packet.marked || packet.id != captureId)
		return;
	D3D12_RANGE range{0, SIZE_T(packet.tickCount) * sizeof(UINT64)};
	void *mapped = nullptr;
	if (FAILED(packet.result->Map(0, &range, &mapped))) {
		++lostPackets;
		return;
	}
	const auto *ticks = static_cast<const UINT64 *>(mapped);
	if (packet.kind == Kind::QueueWait) {
		AddRow(packet, packet.kind, nullptr, 0, ticks, packet.waitValue,
			packet.completedBefore, static_cast<UINT>(packet.callResult));
	} else {
		AddRow(packet, Kind::Packet, nullptr, 0, ticks, packet.submittedLists, packet.timedLists, 0);
		for (const auto &slice : packet.lists) {
			if (!slice.firstTick)
				continue;
			unsigned ordinal = 0;
			for (const auto &entry : slice.recording->entries) {
				const UINT64 *span = ticks + slice.firstTick + ordinal * 2;
				AddRow(packet, entry.kind, slice.list, ++ordinal, span, entry.a, entry.b, entry.c, entry.label);
			}
		}
	}
	const D3D12_RANGE readOnly{0, 0};
	packet.result->Unmap(0, &readOnly);
}

bool SignalCompletion(Packet &packet)
{
#ifdef PROJECTBUNNY_DX12_AUDIT
	if (failNextSignal.exchange(false))
		return false;
#endif
	if (!packet.device && FAILED(packet.queue->GetDevice(IID_PPV_ARGS(&packet.device))))
		return false;
	if (!packet.completion && FAILED(packet.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&packet.completion))))
		return false;
	return SUCCEEDED(packet.queue->Signal(packet.completion.Get(), 1));
}

void PollLocked()
{
	std::erase_if(pending, [](Packet &packet) {
		if (!packet.signaled)
			packet.signaled = SignalCompletion(packet);
		const UINT64 complete = packet.signaled ? packet.completion->GetCompletedValue() : 0;
		if (complete == UINT64_MAX || (!packet.signaled && packet.device && FAILED(packet.device->GetDeviceRemovedReason()))) {
			++lostPackets;
			return true;
		}
		if (!complete)
			return false;
		Publish(packet);
		return true;
	});
	PendingCount.store(static_cast<unsigned>(pending.size()), std::memory_order_relaxed);
}

// A submitter owns the capture generation until its GPU work has been
// transferred to pending, including the interval spent inside the driver.
class PacketReservation
{
public:
	PacketReservation(Packet &packet, unsigned id)
	{
		if (!id)
			return;
		std::lock_guard lock(gate);
		if (id != Active.load(std::memory_order_relaxed) || packets == MaxPackets) {
			++droppedPackets;
			return;
		}
		packet.id = id;
		packet.packet = ++packets;
		++submitting;
		reserved = true;
	}
	~PacketReservation()
	{
		if (reserved) {
			std::lock_guard lock(gate);
			--submitting;
		}
	}
	PacketReservation(const PacketReservation &) = delete;
	PacketReservation &operator=(const PacketReservation &) = delete;
	explicit operator bool() const { return reserved; }
private:
	bool reserved = false;
};

bool PrepareMarkers(Packet &packet)
{
	const auto desc = packet.queue->GetDesc();
	packet.type = desc.Type;
	D3D12_QUERY_HEAP_TYPE heapType;
	if (!packet.device || !packet.completion || !HeapType(packet.device.Get(), desc.Type, heapType) ||
		FAILED(packet.queue->GetTimestampFrequency(&packet.frequency)) || !packet.frequency)
		return false;
	if (FAILED(packet.queue->GetClockCalibration(&packet.gpuOrigin, &packet.cpuOrigin)))
		packet.cpuOrigin = 0;

	for (auto &slice : packet.lists) {
		if (slice.recording->id != packet.id)
			continue;
		slice.firstTick = packet.tickCount;
		packet.tickCount += static_cast<UINT>(slice.recording->entries.size()) * 2;
		++packet.timedLists;
	}
	const D3D12_QUERY_HEAP_DESC query{heapType, 2, desc.NodeMask};
	auto *device = packet.device.Get();
	if (FAILED(device->CreateQueryHeap(&query, IID_PPV_ARGS(&packet.heap))) ||
		!MakeReadback(device, packet.tickCount, desc.NodeMask, packet.result.GetAddressOf()) ||
		FAILED(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&packet.allocator))) ||
		FAILED(device->CreateCommandList(desc.NodeMask, desc.Type, packet.allocator.Get(), nullptr,
			IID_PPV_ARGS(&packet.begin))))
		return false;
	packet.begin->EndQuery(packet.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
	if (FAILED(packet.begin->Close()) ||
		FAILED(device->CreateCommandList(desc.NodeMask, desc.Type, packet.allocator.Get(), nullptr,
			IID_PPV_ARGS(&packet.end))))
		return false;
	packet.end->EndQuery(packet.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
	packet.end->ResolveQueryData(packet.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, packet.result.Get(), 0);
	// Resolve outside the game's command lists, where predication and render
	// passes cannot suppress it. Each execution gets its own readback storage.
	for (const auto &slice : packet.lists) {
		if (slice.firstTick)
			packet.end->ResolveQueryData(slice.recording->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0,
				static_cast<UINT>(slice.recording->entries.size()) * 2, packet.result.Get(),
				UINT64(slice.firstTick) * sizeof(UINT64));
	}
	return SUCCEEDED(packet.end->Close());
}

void OpenPacket(Packet &packet, ID3D12CommandQueue *queue)
{
	packet.queue = queue;
	packet.present = DX12RuntimeState::GetPresentCount();
	if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&packet.device))) && packet.device)
		packet.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&packet.completion));
}

void RetainUntilDone(Packet packet)
{
	packet.signaled = SignalCompletion(packet);
	std::lock_guard lock(gate);
	if (packet.marked && packet.id == captureId)
		untrackedLists += packet.submittedLists - packet.timedLists;
	pending.push_back(std::move(packet));
	PendingCount.store(static_cast<unsigned>(pending.size()), std::memory_order_relaxed);
}

bool HasCaptureWorkLocked()
{
	// Old command lists can still replay their recorded queries while a
	// new capture begins. Their keep-alive fences do not produce new rows.
	return submitting || std::any_of(pending.begin(), pending.end(), [](const Packet &p) {
		return p.marked && p.id == captureId;
	});
}

std::string StatusLocked()
{
	const auto phase = Active.load(std::memory_order_relaxed) ? "recording" :
		(HasCaptureWorkLocked() ? "draining" : (captureId ? "complete" : "idle"));
	return "{\"trace_id\":" + std::to_string(captureId) + ",\"state\":" + DX12Mcp::Quote(phase) +
		",\"frames_remaining\":" + std::to_string(framesLeft) + ",\"rows\":" + std::to_string(rows.size()) +
		",\"pending\":" + std::to_string(pending.size()) + ",\"packets\":" + std::to_string(packets) +
		",\"untimed_lists\":" + std::to_string(untrackedLists) + ",\"dropped_packets\":" + std::to_string(droppedPackets) +
		",\"invalid_results\":" + std::to_string(lostPackets) + ",\"skipped_entries\":" +
		std::to_string(DroppedEntries.load(std::memory_order_relaxed)) + ",\"qpc_frequency\":" + std::to_string(QpcFrequency()) + "}";
}
}

void Scope::Begin(unsigned id, RecordingPtr &state, ID3D12GraphicsCommandList *raw, ID3D12Device *device,
	bool suitable, Kind kind, UINT64 a, UINT64 b, UINT64 c)
{
	if (!suitable || !raw || !device || EntriesSeen.fetch_add(1, std::memory_order_relaxed) >= MaxEntries) {
		DroppedEntries.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	if (!state) {
		D3D12_QUERY_HEAP_TYPE type;
		if (device->GetNodeCount() != 1 || !HeapType(device, raw->GetType(), type)) {
			DroppedEntries.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		auto value = std::make_shared<Recording>();
		value->id = id;
		const D3D12_QUERY_HEAP_DESC desc{type, EntriesPerList * 2, 0};
		if (FAILED(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&value->heap)))) {
			DroppedEntries.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		value->entries.reserve(EntriesPerList);
		{
			std::lock_guard lock(gate);
			recordings[raw] = value;
			TaggedLists.store(static_cast<unsigned>(recordings.size()), std::memory_order_relaxed);
		}
		state = std::move(value);
	}
	if (state->id != id) {
		DroppedEntries.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	BeginEntry(*state, raw, kind, {}, a, b, c);
}

void Scope::BeginNested(unsigned id, ID3D12GraphicsCommandList *raw, Kind kind, std::wstring_view label,
	UINT64 a, UINT64 b, UINT64 c)
{
	if (!activeScope || activeScope->list != raw || activeScope->recording->id != id)
		return;
	if (EntriesSeen.fetch_add(1, std::memory_order_relaxed) >= MaxEntries) {
		DroppedEntries.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	BeginEntry(*activeScope->recording, raw, kind, label, a, b, c);
}

void Scope::BeginEntry(Recording &state, ID3D12GraphicsCommandList *raw, Kind kind, std::wstring_view label,
	UINT64 a, UINT64 b, UINT64 c)
{
	if (state.entries.size() == EntriesPerList) {
		DroppedEntries.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	const UINT index = static_cast<UINT>(state.entries.size()) * 2;
	state.entries.push_back({kind, a, b, c, std::wstring(label)});
	list = raw;
	recording = &state;
	last = index + 1;
	parent = activeScope;
	activeScope = this;
	list->EndQuery(recording->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
}

void Scope::End()
{
	list->EndQuery(recording->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, last);
	activeScope = parent;
}

void Seal(const RecordingPtr &recording, HRESULT result)
{
	if (recording)
		recording->closedAt.store(SUCCEEDED(result) ? Now() : 0, std::memory_order_release);
}

void Forget(ID3D12CommandList *list)
{
	if (!TaggedLists.load(std::memory_order_relaxed))
		return;
	RecordingPtr old;
	{
		std::lock_guard lock(gate);
		auto it = recordings.find(list);
		if (it == recordings.end())
			return;
		old = std::move(it->second);
		recordings.erase(it);
		TaggedLists.store(static_cast<unsigned>(recordings.size()), std::memory_order_relaxed);
	}
}

void Execute(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists, ExecuteFn execute)
{
	const unsigned id = Active.load(std::memory_order_relaxed);
	Packet packet;
	if (id)
		packet.cpuReady = Now();
	if (lists && TaggedLists.load(std::memory_order_relaxed)) {
		std::lock_guard lock(gate);
		for (UINT i = 0; i < count; ++i) {
			const auto it = recordings.find(lists[i]);
			if (it == recordings.end())
				continue;
			const auto closed = it->second->closedAt.load(std::memory_order_acquire);
			if (!closed)
				continue;
			packet.lists.push_back({lists[i], it->second});
			packet.latestListClose = (std::max)(packet.latestListClose, closed);
		}
	}
	const PacketReservation needsMarkers(packet, count && lists ? id : 0);
	if (!needsMarkers && packet.lists.empty()) {
		execute(queue, count, lists);
		return;
	}
	OpenPacket(packet, queue);
	packet.submittedLists = count;
	if (needsMarkers && PrepareMarkers(packet)) {
		std::vector<ID3D12CommandList *> group;
		group.reserve(static_cast<size_t>(count) + 2);
		group.push_back(packet.begin.Get());
		group.insert(group.end(), lists, lists + count);
		group.push_back(packet.end.Get());
		packet.cpuBegin = Now();
		execute(queue, static_cast<UINT>(group.size()), group.data());
		packet.cpuEnd = Now();
		packet.marked = true;
	} else {
		execute(queue, count, lists);
		if (needsMarkers) {
			std::lock_guard lock(gate);
			++droppedPackets;
		}
		if (packet.lists.empty())
			return;
	}
	RetainUntilDone(std::move(packet));
}

HRESULT Wait(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value, WaitFn original)
{
	const auto forward = [&] { return original ? original(queue, fence, value) : queue->Wait(fence, value); };
	const unsigned id = Active.load(std::memory_order_relaxed);
	if (!id || !MeasureWaits.load(std::memory_order_relaxed) || !fence)
		return forward();
	Packet packet;
	packet.cpuReady = Now();
	const PacketReservation reservation(packet, id);
	if (!reservation)
		return forward();
	OpenPacket(packet, queue);
	if (!PrepareMarkers(packet)) {
		{
			std::lock_guard lock(gate);
			++droppedPackets;
		}
		return forward();
	}
	packet.kind = Kind::QueueWait;
	packet.waitFence = fence;
	packet.waitValue = value;
	packet.completedBefore = fence->GetCompletedValue();
	ID3D12CommandList *begin = packet.begin.Get();
	queue->ExecuteCommandLists(1, &begin);
	packet.cpuBegin = Now();
	const HRESULT result = forward();
	packet.cpuEnd = Now();
	packet.callResult = result;
	ID3D12CommandList *end = packet.end.Get();
	queue->ExecuteCommandLists(1, &end);
	packet.marked = true;
	RetainUntilDone(std::move(packet));
	return result;
}

#ifdef PROJECTBUNNY_DX12_AUDIT
void FailNextSignalForAudit() { failNextSignal.store(true); }
unsigned PendingForAudit() { return PendingCount.load(); }
#endif

void Stop()
{
	std::lock_guard lock(gate);
	framesLeft = 0;
	Active.store(0, std::memory_order_release);
}

void Tick()
{
	if (!Active.load(std::memory_order_relaxed) && !PendingCount.load(std::memory_order_relaxed))
		return;
	std::lock_guard lock(gate);
	PollLocked();
	if (framesLeft && --framesLeft == 0)
		Active.store(0, std::memory_order_release);
}

std::string Arm(unsigned frames, bool waits)
{
	if (!frames || frames > 4)
		return DX12Mcp::Error("Expected between 1 and 4 Presents.");
	std::lock_guard lock(gate);
	PollLocked();
	if (Active.load(std::memory_order_relaxed) || HasCaptureWorkLocked())
		return DX12Mcp::Error("Wait for the existing GPU timeline to finish.");
	if (++captureId == 0)
		++captureId;
	rows.clear();
	rows.reserve(MaxEntries + MaxPackets);
	packets = droppedPackets = lostPackets = untrackedLists = 0;
	framesLeft = frames;
	EntriesSeen.store(0, std::memory_order_relaxed);
	DroppedEntries.store(0, std::memory_order_relaxed);
	MeasureWaits.store(waits, std::memory_order_relaxed);
	Active.store(captureId, std::memory_order_release);
	return StatusLocked();
}

std::string Status(bool stop)
{
	std::lock_guard lock(gate);
	if (stop) {
		framesLeft = 0;
		Active.store(0, std::memory_order_release);
	}
	PollLocked();
	return StatusLocked();
}

std::string Read(unsigned id, unsigned offset)
{
	std::lock_guard lock(gate);
	PollLocked();
	if (!id || id != captureId || offset > rows.size())
		return DX12Mcp::Error("Unknown GPU timeline ID or invalid row offset.");
	const size_t end = (std::min)(static_cast<size_t>(offset) + PageSize, rows.size());
	std::string result = "{\"next_offset\":" + std::to_string(end) +
		",\"total\":" + std::to_string(rows.size()) + ",\"items\":[";
	for (size_t i = offset; i < end; ++i) {
		const auto &row = rows[i];
		if (i != offset)
			result += ',';
		result += "{\"packet\":" + std::to_string(row.packet) + ",\"entry\":" + std::to_string(row.ordinal) +
			",\"kind\":" + DX12Mcp::Quote(Name(row.kind)) + ",\"queue\":" + DX12Mcp::Pointer(row.queue) +
			",\"queue_type\":" + std::to_string(static_cast<unsigned>(row.type)) + ",\"list\":" + DX12Mcp::Pointer(row.list) +
			",\"fence\":" + DX12Mcp::Pointer(row.fence) + ",\"present\":" + std::to_string(row.present) +
			",\"cpu_ready_qpc\":" + std::to_string(row.cpuReady) +
			",\"cpu_begin_qpc\":" + std::to_string(row.cpuBegin) + ",\"cpu_end_qpc\":" + std::to_string(row.cpuEnd) +
			",\"gpu_begin_qpc\":" + std::to_string(row.beginQpc) + ",\"gpu_end_qpc\":" + std::to_string(row.endQpc) +
			",\"gpu_begin_ticks\":" + std::to_string(row.beginTick) + ",\"gpu_end_ticks\":" + std::to_string(row.endTick) +
			",\"gpu_frequency\":" + std::to_string(row.frequency) +
			",\"args\":[" + std::to_string(row.a) + "," + std::to_string(row.b) + "," + std::to_string(row.c) + "]";
		if (row.kind == Kind::Packet)
			result += ",\"cpu_latest_list_close_qpc\":" + std::to_string(row.latestListClose) +
				",\"observed_list_closes\":" + std::to_string(row.closedLists);
		if (!row.label.empty())
			result += ",\"label\":" + DX12Mcp::Quote(row.label);
		result += '}';
	}
	return result + "]}";
}
}

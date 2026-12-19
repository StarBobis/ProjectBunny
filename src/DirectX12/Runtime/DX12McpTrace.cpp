#include "Runtime/DX12Mcp.h"

#include <d3d12.h>
#include <algorithm>
#include <array>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace DX12Mcp
{
std::atomic<bool> Tracing{false};

namespace
{
constexpr unsigned MaxEvents = 32768;
constexpr unsigned MaxSample = 4096;
constexpr unsigned MaxSamples = 128;
constexpr unsigned PageEvents = 64;

struct Event
{
	Operation operation;
	const void *list;
	const void *resource;
	const void *source;
	UINT64 offset, sourceOffset, size, arg0, arg1, arg2;
	UINT64 qpc = 0;
	DWORD thread = 0;
	unsigned submission = 0;
	unsigned sample = 0;
	uint32_t indexHash = 0;
	std::array<void *, 12> stack{};
	USHORT stackSize = 0;
};

std::mutex traceLock;
std::vector<Event> events;
std::vector<std::vector<char>> samples;
std::unordered_map<const void *, std::vector<unsigned>> recordings;
UINT64 traceId = 0;
unsigned remainingFrames = 0;
UINT64 dropped = 0;
UINT64 droppedSamples = 0;
bool collectStacks = false;
bool collectSamples = false;
TraceFilter activeFilter{};
const char *state = "idle";

std::string SymbolizeFrame(void *address)
{
	if (!address)
		return "0x0";
	HMODULE mod = nullptr;
	if (GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			static_cast<LPCSTR>(address), &mod) && mod) {
		char path[MAX_PATH] = {};
		const DWORD len = GetModuleFileNameA(mod, path, MAX_PATH);
		if (len > 0 && len < MAX_PATH) {
			const char *base = path;
			for (const char *p = path; *p; ++p) {
				if (*p == '\\' || *p == '/')
					base = p + 1;
			}
			const uintptr_t offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(mod);
			char buf[320];
			sprintf_s(buf, "%s+0x%llx", base, static_cast<unsigned long long>(offset));
			return buf;
		}
	}
	char buf[32];
	sprintf_s(buf, "0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address)));
	return buf;
}

bool MatchesActiveFilter(
	Operation operation, const void *resource, const void *source, UINT64 arg0, uint32_t indexHash)
{
	if (activeFilter.hasOperation && operation != activeFilter.operation)
		return false;
	if (activeFilter.resource && resource != activeFilter.resource && source != activeFilter.resource)
		return false;
	if (activeFilter.indexHash && indexHash != activeFilter.indexHash)
		return false;
	if (activeFilter.shader && arg0 != activeFilter.shader)
		return false;
	return true;
}

const char *Name(Operation operation)
{
	switch (operation) {
	case Operation::Create: return "create";
	case Operation::Destroy: return "destroy";
	case Operation::Map: return "map";
	case Operation::Unmap: return "unmap";
	case Operation::UploadSample: return "upload_sample";
	case Operation::WriteSubresource: return "write_subresource";
	case Operation::CopyBuffer: return "copy_buffer";
	case Operation::CopyResource: return "copy_resource";
	case Operation::CopyTexture: return "copy_texture";
	case Operation::Draw: return "draw";
	case Operation::DrawIndexed: return "draw_indexed";
	case Operation::Dispatch: return "dispatch";
	case Operation::ExecuteIndirect: return "execute_indirect";
	case Operation::DispatchMesh: return "dispatch_mesh";
	case Operation::ExecuteBundle: return "execute_bundle";
	case Operation::Reset: return "reset";
	case Operation::Submit: return "submit";
	case Operation::Signal: return "signal";
	case Operation::Wait: return "wait";
	case Operation::DispatchRays: return "dispatch_rays";
	case Operation::Transition: return "transition";
	case Operation::Pipeline: return "pipeline";
	case Operation::RenderTargets: return "render_targets";
	case Operation::BeginPass: return "begin_render_pass";
	case Operation::EndPass: return "end_render_pass";
	case Operation::ClearColor: return "clear_color";
	case Operation::ClearDepth: return "clear_depth";
	}
	return "unknown";
}

unsigned Append(Event event)
{
	if (events.size() == MaxEvents) {
		++dropped;
		return 0;
	}
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	event.qpc = now.QuadPart;
	event.thread = GetCurrentThreadId();
	events.push_back(event);
	return static_cast<unsigned>(events.size());
}

std::string StatusLocked()
{
	LARGE_INTEGER frequency{};
	QueryPerformanceFrequency(&frequency);
	return "{\"trace_id\":" + std::to_string(traceId) + ",\"state\":" + Quote(state) +
		",\"frames_remaining\":" + std::to_string(remainingFrames) +
		",\"events\":" + std::to_string(events.size()) + ",\"dropped\":" + std::to_string(dropped) +
		",\"dropped_samples\":" + std::to_string(droppedSamples) +
		",\"qpc_frequency\":" + std::to_string(frequency.QuadPart) + "}";
}

void StopLocked(const char *reason)
{
	Tracing.store(false, std::memory_order_release);
	remainingFrames = 0;
	recordings.clear();
	state = reason;
}

std::string DescribeEvent(const Event &event, unsigned id)
{
	std::string result = "{\"event\":" + std::to_string(id) + ",\"kind\":" + Quote(Name(event.operation)) +
		",\"command_list\":" + Pointer(event.list) + ",\"resource\":" + Pointer(event.resource) +
		",\"source\":" + Pointer(event.source) + ",\"offset\":" + std::to_string(event.offset) +
		",\"source_offset\":" + std::to_string(event.sourceOffset) + ",\"bytes\":" + std::to_string(event.size) +
		",\"args\":[" + std::to_string(event.arg0) + "," + std::to_string(event.arg1) + "," +
		std::to_string(event.arg2) + "],\"qpc\":" + std::to_string(event.qpc) +
		",\"thread\":" + std::to_string(event.thread) + ",\"submission\":" + std::to_string(event.submission) +
		",\"sample_bytes\":" + std::to_string(event.sample ? samples[event.sample - 1].size() : 0) +
		",\"stack\":[";
	for (USHORT i = 0; i < event.stackSize; ++i) {
		if (i)
			result += ',';
		result += Pointer(event.stack[i]);
	}
	result += "],\"stack_symbols\":[";
	for (USHORT i = 0; i < event.stackSize; ++i) {
		if (i)
			result += ',';
		result += Quote(SymbolizeFrame(event.stack[i]));
	}
	result += ']';
	if (event.indexHash) {
		char hash[9];
		sprintf_s(hash, "%08x", event.indexHash);
		result += ",\"ib_hash\":" + Quote(hash);
	}
	return result + "}";
}
}

void Record(Operation operation, const void *list, const void *resource, const void *source,
	UINT64 offset, UINT64 sourceOffset, UINT64 size, UINT64 arg0, UINT64 arg1, UINT64 arg2, const void *sample,
	uint32_t indexHash)
{
	std::lock_guard lock(traceLock);
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	if (!MatchesActiveFilter(operation, resource, source, arg0, indexHash))
		return;
	if (events.size() == MaxEvents) {
		++dropped;
		return;
	}
	Event event{operation, list, resource, source, offset, sourceOffset, size, arg0, arg1, arg2};
	event.indexHash = indexHash;
	if (collectStacks && !list) {
		event.stackSize = CaptureStackBackTrace(1, static_cast<DWORD>(event.stack.size()),
			event.stack.data(), nullptr);
	}
	if (collectSamples && sample && size) {
		if (samples.size() < MaxSamples) {
			auto *first = static_cast<const char *>(sample);
			samples.emplace_back(first, first + (std::min)(size, UINT64{MaxSample}));
			event.sample = static_cast<unsigned>(samples.size());
		} else {
			++droppedSamples;
		}
	}
	const unsigned id = Append(event);
	if (list && id)
		recordings[list].push_back(id);
}

void ForgetList(ID3D12CommandList *list)
{
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	std::lock_guard lock(traceLock);
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	recordings.erase(list);
	Append({Operation::Reset, list});
}

void Submit(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists)
{
	if (!Tracing.load(std::memory_order_relaxed) || !lists)
		return;
	std::lock_guard lock(traceLock);
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	for (UINT i = 0; i < count; ++i) {
		const unsigned submission = Append({Operation::Submit, lists[i], queue, nullptr, 0, 0, 0, i, count});
		if (!submission)
			break;
		const auto it = recordings.find(lists[i]);
		if (it == recordings.end())
			continue;
		for (unsigned id : it->second) {
			Event executed = events[id - 1];
			executed.submission = submission;
			// Retain recording QPC/thread so the list can be correlated with
			// CPU activity separately from the submit marker.
			if (events.size() == MaxEvents) {
				++dropped;
				break;
			}
			events.push_back(executed);
		}
	}
}

void TickTrace()
{
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	std::lock_guard lock(traceLock);
	if (remainingFrames && --remainingFrames == 0)
		StopLocked("complete");
}

std::string ArmTrace(unsigned frames, bool stacks, bool wantSamples)
{
	return ArmTrace(frames, stacks, wantSamples, TraceFilter{});
}

std::string ArmTrace(unsigned frames, bool stacks, bool wantSamples, const TraceFilter &filter)
{
	std::lock_guard lock(traceLock);
	if (Tracing.load(std::memory_order_relaxed))
		return Error("A resource trace is already running.");
	if (!frames || frames > 300)
		return Error("Expected between 1 and 300 Presents.");
	events.clear();
	samples.clear();
	recordings.clear();
	events.reserve(MaxEvents);
	++traceId;
	remainingFrames = frames;
	dropped = droppedSamples = 0;
	collectStacks = stacks;
	collectSamples = wantSamples;
	activeFilter = filter;
	state = "recording";
	Tracing.store(true, std::memory_order_release);
	return StatusLocked();
}

std::string TraceStatus()
{
	std::lock_guard lock(traceLock);
	return StatusLocked();
}

std::string StopTrace()
{
	std::lock_guard lock(traceLock);
	if (Tracing.load(std::memory_order_relaxed))
		StopLocked("cancelled");
	return StatusLocked();
}

std::string TraceEvents(UINT64 id, unsigned offset)
{
	std::lock_guard lock(traceLock);
	if (!id || id != traceId || offset > events.size())
		return Error("Unknown trace ID or event offset.");
	const auto end = (std::min)(events.size(), size_t{offset} + PageEvents);
	std::string result = "{\"trace_id\":" + std::to_string(id) + ",\"total\":" + std::to_string(events.size()) +
		",\"next_offset\":" + std::to_string(end) + ",\"events\":[";
	for (auto i = size_t{offset}; i < end; ++i) {
		if (i != offset)
			result += ',';
		result += DescribeEvent(events[i], static_cast<unsigned>(i + 1));
	}
	return result + "]}";
}

std::string TraceEvent(UINT64 id, unsigned event)
{
	std::lock_guard lock(traceLock);
	if (!id || id != traceId || !event || event > events.size())
		return Error("Unknown trace or event ID.");
	return DescribeEvent(events[event - 1], event);
}

std::string TraceChain(UINT64 id, unsigned event)
{
	std::lock_guard lock(traceLock);
	if (!id || id != traceId || !event || event > events.size())
		return Error("Unknown trace or event ID.");
	// Walk backwards from the anchor event to collect causal lineage edges
	// (shared resource / source buffers and command-list submission parents).
	constexpr size_t kMaxChainNodes = 64;
	std::vector<unsigned> queue;
	std::unordered_map<unsigned, bool> seen;
	std::vector<std::pair<unsigned, unsigned>> edges; // producer -> consumer
	queue.push_back(event);
	seen[event] = true;

	for (size_t cursor = 0; cursor < queue.size() && seen.size() < kMaxChainNodes; ++cursor) {
		const unsigned curId = queue[cursor];
		const Event &cur = events[curId - 1];
		const void *wantedA = cur.source;
		const void *wantedB = cur.resource;
		const void *wantedList = cur.list;

		auto linkIfNew = [&](unsigned producerId) {
			edges.emplace_back(producerId, curId);
			if (seen.size() < kMaxChainNodes && seen.emplace(producerId, true).second)
				queue.push_back(producerId);
		};

		bool foundSource = (wantedA == nullptr);
		bool foundResource = (wantedB == nullptr);
		bool foundListOrigin = (wantedList == nullptr || cur.submission == 0);

		for (unsigned prev = curId - 1; prev >= 1 && (!foundSource || !foundResource || !foundListOrigin); --prev) {
			const Event &cand = events[prev - 1];
			if (!foundSource && wantedA && cand.resource == wantedA) {
				foundSource = true;
				linkIfNew(prev);
			} else if (!foundResource && wantedB && cand.resource == wantedB && cand.operation != Operation::Submit) {
				foundResource = true;
				linkIfNew(prev);
			} else if (!foundListOrigin && cur.submission == prev) {
				foundListOrigin = true;
				linkIfNew(prev);
			}
		}
	}

	std::sort(queue.begin(), queue.end());
	std::string out = "{\"trace_id\":" + std::to_string(id) +
		",\"anchor\":" + std::to_string(event) + ",\"nodes\":[";
	for (size_t i = 0; i < queue.size(); ++i) {
		if (i)
			out += ',';
		out += DescribeEvent(events[queue[i] - 1], queue[i]);
	}
	out += "],\"edges\":[";
	for (size_t i = 0; i < edges.size(); ++i) {
		if (i)
			out += ',';
		out += "{\"from\":" + std::to_string(edges[i].first) +
			",\"to\":" + std::to_string(edges[i].second) + "}";
	}
	return out + "]}";
}

std::string TraceBytes(UINT64 id, unsigned event)
{
	std::lock_guard lock(traceLock);
	if (!id || id != traceId || !event || event > events.size())
		return Error("Unknown trace or event ID.");
	const auto sample = events[event - 1].sample;
	if (!sample)
		return Error("No CPU upload sample was recorded for this event.");
	const auto &bytes = samples[sample - 1];
	return "B" + std::string(bytes.begin(), bytes.end());
}
}

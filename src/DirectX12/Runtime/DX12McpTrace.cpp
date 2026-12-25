#include "DX12Presentation.h"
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
	UINT64 vs = 0;
	UINT64 ps = 0;
	UINT64 cs = 0;
	std::vector<const void *> reads;
	std::vector<const void *> writes;
	std::array<void *, 12> stack{};
	USHORT stackSize = 0;
	unsigned lineageId = 0;
	unsigned visibleEventId = 0;
};

std::mutex traceLock;
std::vector<Event> events;
std::vector<Event> lineageEvents;
std::vector<std::vector<char>> samples;
std::unordered_map<const void *, std::vector<unsigned>> recordings;
std::unordered_map<const void *, std::vector<unsigned>> lineageRecordings;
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

void PushUniquePointer(std::vector<const void *> &vec, const void *ptr)
{
	if (!ptr)
		return;
	if (std::find(vec.begin(), vec.end(), ptr) == vec.end())
		vec.push_back(ptr);
}

std::string Hex64(UINT64 value)
{
	char text[17];
	sprintf_s(text, "%016llx", static_cast<unsigned long long>(value));
	return Quote(text);
}

bool ContainsPointer(const std::vector<const void *> &vec, const void *ptr)
{
	return ptr && std::find(vec.begin(), vec.end(), ptr) != vec.end();
}

bool MatchesActiveFilter(
	Operation operation, const void *resource, const void *source, UINT64 arg0, uint32_t indexHash,
	UINT64 vs = 0, UINT64 ps = 0, UINT64 cs = 0,
	const std::vector<const void *> *reads = nullptr,
	const std::vector<const void *> *writes = nullptr)
{
	if (activeFilter.hasOperation && operation != activeFilter.operation)
		return false;
	if (activeFilter.resource) {
		const bool directMatch = (resource == activeFilter.resource || source == activeFilter.resource);
		const bool readMatch = reads && ContainsPointer(*reads, activeFilter.resource);
		const bool writeMatch = writes && ContainsPointer(*writes, activeFilter.resource);
		if (!directMatch && !readMatch && !writeMatch)
			return false;
	}
	if (activeFilter.indexHash && indexHash != activeFilter.indexHash)
		return false;
	if (activeFilter.shader) {
		const bool shaderMatch =
			(vs && vs == activeFilter.shader) ||
			(ps && ps == activeFilter.shader) ||
			(cs && cs == activeFilter.shader) ||
			(!vs && !ps && !cs && arg0 == activeFilter.shader);
		if (!shaderMatch)
			return false;
	}
	return true;
}

bool IsProducerOperation(Operation op)
{
	switch (op) {
	case Operation::Create:
	case Operation::Map:
	case Operation::Unmap:
	case Operation::UploadSample:
	case Operation::WriteSubresource:
	case Operation::CopyBuffer:
	case Operation::CopyResource:
	case Operation::CopyTexture:
	case Operation::Draw:
	case Operation::DrawIndexed:
	case Operation::Dispatch:
	case Operation::ExecuteIndirect:
	case Operation::DispatchMesh:
	case Operation::DispatchRays:
	case Operation::ClearColor:
	case Operation::ClearDepth:
		return true;
	default:
		return false;
	}
}

bool EventProducesResource(const Event &cand, const void *ptr)
{
	if (!ptr || !IsProducerOperation(cand.operation))
		return false;
	if (ContainsPointer(cand.writes, ptr))
		return true;
	if (cand.operation == Operation::Draw || cand.operation == Operation::DrawIndexed ||
		cand.operation == Operation::Dispatch || cand.operation == Operation::ExecuteIndirect) {
		return cand.writes.empty() && cand.resource == ptr;
	}
	return cand.resource == ptr;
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

bool HasActiveFilter()
{
	return activeFilter.hasOperation || activeFilter.resource != nullptr ||
		activeFilter.indexHash != 0 || activeFilter.shader != 0;
}

unsigned AppendLineage(Event event)
{
	if (lineageEvents.size() == MaxEvents)
		return 0;
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	event.qpc = now.QuadPart;
	event.thread = GetCurrentThreadId();
	lineageEvents.push_back(std::move(event));
	return static_cast<unsigned>(lineageEvents.size());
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
	lineageRecordings.clear();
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
	if (event.vs)
		result += ",\"vs\":" + Hex64(event.vs);
	if (event.ps)
		result += ",\"ps\":" + Hex64(event.ps);
	if (event.cs)
		result += ",\"cs\":" + Hex64(event.cs);
	if (!event.reads.empty()) {
		result += ",\"reads\":[";
		for (size_t i = 0; i < event.reads.size(); ++i) {
			if (i)
				result += ',';
			result += Pointer(event.reads[i]);
		}
		result += ']';
	}
	if (!event.writes.empty()) {
		result += ",\"writes\":[";
		for (size_t i = 0; i < event.writes.size(); ++i) {
			if (i)
				result += ',';
			result += Pointer(event.writes[i]);
		}
		result += ']';
	}
	return result + "}";
}
}

void RecordCall(Operation operation, ID3D12GraphicsCommandList *list, const DX12SimulateContext &runtime,
	UINT64 offset, UINT64 sourceOffset, UINT64 arg0, UINT64 arg1, UINT64 arg2,
	const void *resource, const void *source, uint32_t indexHash, bool isComputeIndirect)
{
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	DX12PsoShaderInfo shaders{};
	DX12GetPipelineStateShaderInfo(runtime.GamePipeline(), &shaders);
	const UINT64 vs = shaders.hasVS ? shaders.vs : 0;
	const UINT64 ps = shaders.hasPS ? shaders.ps : 0;
	const UINT64 cs = shaders.hasCS ? shaders.cs : 0;

	const bool isCompute = (operation == Operation::Dispatch) ||
		(operation == Operation::ExecuteIndirect && isComputeIndirect);
	std::vector<const void *> reads;
	std::vector<const void *> writes;

	if (operation == Operation::ExecuteIndirect) {
		PushUniquePointer(reads, resource);
		PushUniquePointer(reads, source);
	}
	if (!isCompute) {
		if (runtime.ia.hasIndexBuffer && runtime.ia.indexBuffer.BufferLocation) {
			DX12BufferResourceSummary summary{};
			const UINT64 sz = runtime.ia.indexBuffer.SizeInBytes ? runtime.ia.indexBuffer.SizeInBytes : 1;
			if (DX12ResolveBufferResourceByGpuVa(runtime.ia.indexBuffer.BufferLocation, sz, &summary))
				PushUniquePointer(reads, summary.resource);
		}
		for (unsigned slot = 0; slot < MaxVertexBufferSlots; ++slot) {
			if (!runtime.ia.hasVertexBuffer[slot] || !runtime.ia.vertexBuffers[slot].BufferLocation)
				continue;
			DX12BufferResourceSummary summary{};
			const UINT64 sz = runtime.ia.vertexBuffers[slot].SizeInBytes ? runtime.ia.vertexBuffers[slot].SizeInBytes : 1;
			if (DX12ResolveBufferResourceByGpuVa(runtime.ia.vertexBuffers[slot].BufferLocation, sz, &summary))
				PushUniquePointer(reads, summary.resource);
		}
		for (unsigned slot = 0; slot < D3D12_SO_BUFFER_SLOT_COUNT; ++slot) {
			if ((runtime.streamOutputMask & (1u << slot)) == 0 || !runtime.streamOutputViews[slot].BufferLocation)
				continue;
			DX12BufferResourceSummary summary{};
			const UINT64 sz = runtime.streamOutputViews[slot].SizeInBytes ? runtime.streamOutputViews[slot].SizeInBytes : 1;
			if (DX12ResolveBufferResourceByGpuVa(runtime.streamOutputViews[slot].BufferLocation, sz, &summary))
				PushUniquePointer(writes, summary.resource);
		}
		if (const auto &meta = runtime.callerOutputs.Metadata()) {
			for (size_t i = 0; i < meta->size(); ++i) {
				if ((*meta)[i].tracked && (*meta)[i].descriptor.resource)
					PushUniquePointer(writes, (*meta)[i].descriptor.resource);
			}
		}
	}
	if (list) {
		const D3D12_DESCRIPTOR_RANGE_TYPE types[3] = {
			D3D12_DESCRIPTOR_RANGE_TYPE_CBV,
			D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
			D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
		};
		for (D3D12_DESCRIPTOR_RANGE_TYPE rangeType : types) {
			std::vector<DX12CurrentShaderResourceBinding> bindings;
			DX12BindingTracker::GetCurrentShaderResourceBindings(list, isCompute, rangeType, &bindings);
			for (const auto &item : bindings) {
				const void *res = item.hasDescriptor ? item.descriptor.resource : nullptr;
				if (!res) {
					const UINT64 addr = item.gpuVirtualAddress ? item.gpuVirtualAddress : item.descriptor.gpuVirtualAddress;
					const UINT64 bytes = item.descriptor.bufferViewBytes ? item.descriptor.bufferViewBytes :
						(item.descriptor.cbvSize ? item.descriptor.cbvSize : item.descriptor.viewSize);
					if (addr) {
						DX12BufferResourceSummary summary{};
						if (DX12ResolveBufferResourceByGpuVa(addr, bytes ? bytes : 1, &summary))
							res = summary.resource;
					}
				}
				if (!res)
					continue;
				PushUniquePointer(reads, res);
				if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
					PushUniquePointer(writes, res);
			}
		}
	}

	std::lock_guard lock(traceLock);
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	const bool filtered = HasActiveFilter();
	const bool matched = MatchesActiveFilter(operation, resource, source, arg0, indexHash, vs, ps, cs, &reads, &writes);
	if (!filtered && !matched)
		return;
	Event event{operation, list, resource, source, offset, sourceOffset, 0, arg0, arg1, arg2};
	event.indexHash = indexHash;
	event.vs = vs;
	event.ps = ps;
	event.cs = cs;
	event.reads = std::move(reads);
	event.writes = std::move(writes);
	unsigned linId = 0;
	if (filtered) {
		linId = AppendLineage(event);
		if (list && linId)
			lineageRecordings[list].push_back(linId);
	}
	if (!matched)
		return;
	if (events.size() == MaxEvents) {
		++dropped;
		return;
	}
	event.lineageId = linId;
	const unsigned id = Append(std::move(event));
	if (linId && id)
		lineageEvents[linId - 1].visibleEventId = id;
	if (list && id)
		recordings[list].push_back(id);
}

void RecordModDispatch(ID3D12GraphicsCommandList *list, ID3D12PipelineState *pipeline,
	const UINT groups[3], const std::vector<const void *> &reads,
	const std::vector<const void *> &writes)
{
	if (!Tracing.load(std::memory_order_relaxed) || !groups)
		return;
	DX12PsoShaderInfo shaders{};
	if (pipeline)
		DX12GetPipelineStateShaderInfo(pipeline, &shaders);
	const UINT64 cs = shaders.hasCS ? shaders.cs : 0;
	std::lock_guard lock(traceLock);
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	const bool filtered = HasActiveFilter();
	const bool matched = MatchesActiveFilter(Operation::Dispatch, nullptr, nullptr, groups[0], 0, 0, 0, cs, &reads, &writes);
	if (!filtered && !matched)
		return;
	Event event{Operation::Dispatch, list, nullptr, nullptr, 0, 0, 0, groups[0], groups[1], groups[2]};
	event.cs = cs;
	event.reads = reads;
	event.writes = writes;
	unsigned linId = 0;
	if (filtered) {
		linId = AppendLineage(event);
		if (list && linId)
			lineageRecordings[list].push_back(linId);
	}
	if (!matched)
		return;
	if (events.size() == MaxEvents) {
		++dropped;
		return;
	}
	event.lineageId = linId;
	const unsigned id = Append(std::move(event));
	if (linId && id)
		lineageEvents[linId - 1].visibleEventId = id;
	if (list && id)
		recordings[list].push_back(id);
}

void Record(Operation operation, const void *list, const void *resource, const void *source,
	UINT64 offset, UINT64 sourceOffset, UINT64 size, UINT64 arg0, UINT64 arg1, UINT64 arg2, const void *sample,
	uint32_t indexHash)
{
	std::lock_guard lock(traceLock);
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	const bool filtered = HasActiveFilter();
	const bool matched = MatchesActiveFilter(operation, resource, source, arg0, indexHash);
	if (!filtered && !matched)
		return;
	Event event{operation, list, resource, source, offset, sourceOffset, size, arg0, arg1, arg2};
	event.indexHash = indexHash;
	if (matched && collectStacks && !list) {
		event.stackSize = CaptureStackBackTrace(1, static_cast<DWORD>(event.stack.size()),
			event.stack.data(), nullptr);
	}
	if (matched && collectSamples && sample && size) {
		if (samples.size() < MaxSamples) {
			auto *first = static_cast<const char *>(sample);
			samples.emplace_back(first, first + (std::min)(size, UINT64{MaxSample}));
			event.sample = static_cast<unsigned>(samples.size());
		} else {
			++droppedSamples;
		}
	}
	unsigned linId = 0;
	if (filtered) {
		linId = AppendLineage(event);
		if (list && linId)
			lineageRecordings[list].push_back(linId);
	}
	if (!matched)
		return;
	if (events.size() == MaxEvents) {
		++dropped;
		return;
	}
	event.lineageId = linId;
	const unsigned id = Append(event);
	if (linId && id)
		lineageEvents[linId - 1].visibleEventId = id;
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
	lineageRecordings.erase(list);
	if (HasActiveFilter())
		AppendLineage({Operation::Reset, list});
	Append({Operation::Reset, list});
}

void Submit(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists)
{
	if (!Tracing.load(std::memory_order_relaxed) || !lists)
		return;
	std::lock_guard lock(traceLock);
	if (!Tracing.load(std::memory_order_relaxed))
		return;
	const bool filtered = HasActiveFilter();
	for (UINT i = 0; i < count; ++i) {
		unsigned linSub = 0;
		if (filtered) {
			linSub = AppendLineage({Operation::Submit, lists[i], queue, nullptr, 0, 0, 0, i, count});
			if (linSub) {
				const auto lit = lineageRecordings.find(lists[i]);
				if (lit != lineageRecordings.end()) {
					for (unsigned lid : lit->second) {
						if (lineageEvents.size() == MaxEvents)
							break;
						Event executed = lineageEvents[lid - 1];
						executed.submission = linSub;
						executed.visibleEventId = 0;
						lineageEvents.push_back(std::move(executed));
					}
				}
			}
		}
		const unsigned submission = Append({Operation::Submit, lists[i], queue, nullptr, 0, 0, 0, i, count});
		if (!submission)
			break;
		if (linSub) {
			events[submission - 1].lineageId = linSub;
			lineageEvents[linSub - 1].visibleEventId = submission;
		}
		const auto it = recordings.find(lists[i]);
		if (it == recordings.end())
			continue;
		size_t linSearchStart = linSub;
		for (unsigned id : it->second) {
			Event executed = events[id - 1];
			executed.submission = submission;
			unsigned execLinId = 0;
			if (linSub && executed.lineageId) {
				const auto lit = lineageRecordings.find(lists[i]);
				if (lit != lineageRecordings.end()) {
					for (size_t k = 0; k < lit->second.size(); ++k) {
						if (lit->second[k] == executed.lineageId && linSearchStart + k < lineageEvents.size()) {
							execLinId = static_cast<unsigned>(linSearchStart + k + 1);
							break;
						}
					}
				}
			}
			executed.lineageId = execLinId;
			// Retain recording QPC/thread so the list can be correlated with
			// CPU activity separately from the submit marker.
			if (events.size() == MaxEvents) {
				++dropped;
				break;
			}
			events.push_back(executed);
			if (execLinId)
				lineageEvents[execLinId - 1].visibleEventId = static_cast<unsigned>(events.size());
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
	lineageEvents.clear();
	samples.clear();
	recordings.clear();
	lineageRecordings.clear();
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
	// across CPU uploads, copies, UAV/SO/RT producers, Draw/Dispatch consumers,
	// and command-list submission parents. When TRACE_ARM filtered out upstream
	// producers, walk lineageEvents so causal chains remain intact while keeping
	// TRACE_LIST strictly filtered.
	const bool useLineage = !lineageEvents.empty() &&
		events[event - 1].lineageId != 0 &&
		events[event - 1].lineageId <= lineageEvents.size();
	const std::vector<Event> &pool = useLineage ? lineageEvents : events;
	const unsigned anchorIdx = useLineage ? events[event - 1].lineageId : event;
	const unsigned externalBase = static_cast<unsigned>(events.size());
	auto publicIdFor = [&](unsigned poolId) -> unsigned {
		if (!useLineage)
			return poolId;
		const unsigned vis = pool[poolId - 1].visibleEventId;
		return vis ? vis : (externalBase + poolId);
	};

	constexpr size_t kMaxChainNodes = 64;
	std::vector<unsigned> queue;
	std::unordered_map<unsigned, bool> seen;
	std::vector<std::pair<unsigned, unsigned>> edges; // producer -> consumer (pool IDs)
	queue.push_back(anchorIdx);
	seen[anchorIdx] = true;

	auto addEdge = [&](unsigned producerId, unsigned consumerId) {
		for (const auto &existing : edges) {
			if (existing.first == producerId && existing.second == consumerId)
				return;
		}
		edges.emplace_back(producerId, consumerId);
		if (seen.size() < kMaxChainNodes && seen.emplace(producerId, true).second)
			queue.push_back(producerId);
	};

	for (size_t cursor = 0; cursor < queue.size() && seen.size() < kMaxChainNodes; ++cursor) {
		const unsigned curId = queue[cursor];
		const Event &cur = pool[curId - 1];
		std::vector<const void *> wantedResources;
		PushUniquePointer(wantedResources, cur.source);
		for (const void *r : cur.reads)
			PushUniquePointer(wantedResources, r);
		if (cur.operation != Operation::Submit && cur.operation != Operation::Create)
			PushUniquePointer(wantedResources, cur.resource);

		std::vector<bool> found(wantedResources.size(), false);
		size_t remainingWanted = wantedResources.size();
		bool foundListOrigin = (cur.list == nullptr || cur.submission == 0);

		for (unsigned prev = curId - 1; prev >= 1 && (remainingWanted > 0 || !foundListOrigin); --prev) {
			const Event &cand = pool[prev - 1];
			if (!foundListOrigin && cur.submission == prev) {
				foundListOrigin = true;
				addEdge(prev, curId);
				continue;
			}
			// Keep recording-stream vs submitted-stream causality consistent:
			// a submitted GPU event matches prior submitted GPU events or CPU events
			// (list == nullptr), while a recording-time event matches recording or CPU events.
			if (cur.submission != 0 && cand.list != nullptr && cand.submission == 0)
				continue;
			if (cur.submission == 0 && cand.submission != 0)
				continue;
			if (!remainingWanted)
				continue;
			for (size_t wi = 0; wi < wantedResources.size(); ++wi) {
				if (found[wi])
					continue;
				if (EventProducesResource(cand, wantedResources[wi])) {
					found[wi] = true;
					--remainingWanted;
					addEdge(prev, curId);
				}
			}
		}
	}

	std::sort(queue.begin(), queue.end());
	std::string out = "{\"trace_id\":" + std::to_string(id) +
		",\"anchor\":" + std::to_string(event) + ",\"nodes\":[";
	for (size_t i = 0; i < queue.size(); ++i) {
		if (i)
			out += ',';
		out += DescribeEvent(pool[queue[i] - 1], publicIdFor(queue[i]));
	}
	out += "],\"edges\":[";
	for (size_t i = 0; i < edges.size(); ++i) {
		if (i)
			out += ',';
		out += "{\"from\":" + std::to_string(publicIdFor(edges[i].first)) +
			",\"to\":" + std::to_string(publicIdFor(edges[i].second)) + "}";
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

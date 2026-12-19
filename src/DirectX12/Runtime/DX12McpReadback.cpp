#include "DX12Presentation.h"
#include "Runtime/DX12Mcp.h"
#include "Runtime/DX12McpReadback.h"
#include "DirectX11/DHash64Gpu.h"

#include <algorithm>
#include <mutex>

namespace DX12Mcp
{
using Microsoft::WRL::ComPtr;
std::atomic<UINT64> LiveCaptureId{0};

namespace
{
constexpr unsigned MaxBytes = 16 * 1024 * 1024;

struct LiveJob
{
	UINT64 id = 0;
	LiveSelector selector;
	const char *state = "idle";
	const char *reason = "";
	ULONGLONG expiresAt = 0;
	unsigned framesRemaining = 0;
	unsigned matches = 0;
	unsigned published = 0;
	const void *commandList = nullptr;
	const void *resource = nullptr;
	UINT64 offset = 0;
	UINT64 gpuAddress = 0;
	UINT64 length = 0;
	UINT64 pso = 0;
	DX12PsoShaderInfo shaders;
	unsigned mip = 0;
	unsigned slot = 0;
	std::string bytes[2];
	std::string dhash;
};

std::mutex liveLock;
std::atomic<bool> pending{false};
LiveJob job;

bool InFlight()
{
	return job.id && (job.state == std::string_view("searching") ||
		job.state == std::string_view("recorded") || job.state == std::string_view("submitted"));
}

std::string Hex(UINT64 value)
{
	char text[17];
	sprintf_s(text, "%016llx", static_cast<unsigned long long>(value));
	return Quote(text);
}

std::string Describe()
{
	return "{\"capture_id\":" + std::to_string(job.id) + ",\"state\":" + Quote(job.state) +
		",\"reason\":" + Quote(job.reason) + ",\"matches\":" + std::to_string(job.matches) +
		",\"frames_remaining\":" + std::to_string(job.framesRemaining) +
		",\"command_list\":" + Pointer(job.commandList) + ",\"resource\":" + Pointer(job.resource) +
		",\"gpu_address\":" + Hex(job.gpuAddress) + ",\"offset\":" + std::to_string(job.offset) + ",\"length\":" + std::to_string(job.length) +
		",\"before_bytes\":" + std::to_string(job.bytes[0].size()) +
		",\"after_bytes\":" + std::to_string(job.bytes[1].size()) + ",\"pso\":" + std::to_string(job.pso) +
		",\"vs\":" + (job.shaders.hasVS ? Hex(job.shaders.vs) : "null") +
		",\"ps\":" + (job.shaders.hasPS ? Hex(job.shaders.ps) : "null") +
		",\"cs\":" + (job.shaders.hasCS ? Hex(job.shaders.cs) : "null") +
		",\"slot\":" + std::to_string(job.slot) +
		",\"mip\":" + std::to_string(job.mip) + ",\"dhash\":" + (job.dhash.empty() ? "null" : job.dhash) + "}";
}

void ResetJob(const LiveSelector &selector)
{
	const UINT64 id = job.id + 1;
	job = {};
	job.id = id;
	job.selector = selector;
	job.expiresAt = GetTickCount64() + 30000;
	job.framesRemaining = selector.frames;
	job.state = "searching";
	pending.store(true, std::memory_order_release);
}

bool Retain(ID3D12Resource *resource, LiveSource &source)
{
	if (!DX12RetainResource(resource))
		return false;
	source.resource.Attach(resource);
	return true;
}

bool HeapAllowsCopy(ID3D12Resource *resource, D3D12_HEAP_TYPE &type)
{
	D3D12_HEAP_PROPERTIES heap{};
	D3D12_HEAP_FLAGS flags{};
	if (FAILED(resource->GetHeapProperties(&heap, &flags)) ||
		(flags & (D3D12_HEAP_FLAG_HARDWARE_PROTECTED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)))
		return false;
	type = heap.Type;
	return type == D3D12_HEAP_TYPE_DEFAULT || type == D3D12_HEAP_TYPE_UPLOAD ||
		type == D3D12_HEAP_TYPE_GPU_UPLOAD;
}

bool BufferRange(UINT64 address, UINT64 viewSize, const LiveSelector &selector, LiveSource &source)
{
	DX12BufferResourceSummary summary{};
	if (!address || !DX12ResolveBufferResourceByGpuVa(address, viewSize ? viewSize : 1, &summary) ||
		summary.resourceOffset >= summary.resourceDesc.Width)
		return false;
	const UINT64 available = summary.resourceDesc.Width - summary.resourceOffset;
	const UINT64 size = viewSize ? (std::min)(viewSize, available) : available;
	if (selector.offset >= size || (selector.resource && selector.resource != summary.resource) ||
		!Retain(summary.resource, source))
		return false;
	source.offset = summary.resourceOffset + selector.offset;
	source.bytes = selector.length ? (std::min)(UINT64{selector.length}, size - selector.offset) : size - selector.offset;
	return true;
}

bool MatchShader(const LiveSelector &selector, const DX12PsoShaderInfo &shaders)
{
	return !selector.shader || (shaders.hasVS && shaders.vs == selector.shader) ||
		(shaders.hasPS && shaders.ps == selector.shader) || (shaders.hasCS && shaders.cs == selector.shader);
}

const char *FindBinding(ID3D12GraphicsCommandList *list, const DX12SimulateContext &runtime,
	const LiveSelector &selector, Call call, unsigned count, unsigned first, LiveSource &source,
	ID3D12Resource *indirectArgumentBuffer = nullptr, UINT64 indirectArgumentOffset = 0)
{
	if (selector.binding == Binding::Indirect) {
		if (call != Call::ExecuteIndirect || !indirectArgumentBuffer)
			return "no_binding";
		const D3D12_RESOURCE_DESC desc = indirectArgumentBuffer->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || indirectArgumentOffset >= desc.Width)
			return "buffer_range_unresolved";
		const UINT64 available = desc.Width - indirectArgumentOffset;
		if (selector.offset >= available || (selector.resource && selector.resource != indirectArgumentBuffer) ||
			!Retain(indirectArgumentBuffer, source))
			return "buffer_range_unresolved";
		source.offset = indirectArgumentOffset + selector.offset;
		source.bytes = selector.length
			? (std::min)(UINT64{ selector.length }, available - selector.offset)
			: (available - selector.offset);
		return nullptr;
	}
	if (selector.binding == Binding::So) {
		if (call == Call::Dispatch || selector.slot >= D3D12_SO_BUFFER_SLOT_COUNT ||
			(runtime.streamOutputMask & (1u << selector.slot)) == 0)
			return "no_binding";
		const D3D12_STREAM_OUTPUT_BUFFER_VIEW &so = runtime.streamOutputViews[selector.slot];
		return BufferRange(so.BufferLocation, so.SizeInBytes, selector, source) ? nullptr : "buffer_range_unresolved";
	}
	if (selector.binding == Binding::Ib) {
		const auto &ia = runtime.ia;
		if (call != Call::DrawIndexed || !ia.hasIndexBuffer)
			return "no_binding";
		UINT64 address = ia.indexBuffer.BufferLocation, size = ia.indexBuffer.SizeInBytes;
		if (selector.indexedRange) {
			const unsigned stride = ia.indexBuffer.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
			if (!count || UINT64{first} * stride + UINT64{count} * stride > size)
				return "invalid_index_range";
			address += UINT64{first} * stride;
			size = UINT64{count} * stride;
		}
		return BufferRange(address, size, selector, source) ? nullptr : "buffer_range_unresolved";
	}
	if (selector.binding == Binding::Vb) {
		const auto &ia = runtime.ia;
		if (call == Call::Dispatch || selector.slot >= MaxVertexBufferSlots || !ia.hasVertexBuffer[selector.slot])
			return "no_binding";
		const auto &vb = ia.vertexBuffers[selector.slot];
		return BufferRange(vb.BufferLocation, vb.SizeInBytes, selector, source) ? nullptr : "buffer_range_unresolved";
	}
	const auto type = selector.binding == Binding::Cbv ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
		selector.binding == Binding::Uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	// The register-specific query targets graphics fast paths. The general
	// query also resolves compute root descriptors and descriptor tables.
	DX12BindingTracker::GetCurrentShaderResourceBindings(list, call == Call::Dispatch, type, &bindings);
	const DX12CurrentShaderResourceBinding *match = nullptr;
	auto slotMatches = [&](unsigned reg) {
		if (selector.slots.empty())
			return reg == selector.slot;
		return std::find(selector.slots.begin(), selector.slots.end(), reg) != selector.slots.end();
	};
	for (const auto &item : bindings) {
		if (!slotMatches(item.shaderRegister) || item.registerSpace != selector.space)
			continue;
		if (selector.resource && item.descriptor.resource != selector.resource &&
			!item.rootDescriptor)
			continue;
		if (match) {
			// When multi-slot TEXTURE_DHASH is armed, pick the lowest matching slot cleanly.
			if (!selector.slots.empty() && selector.binding == Binding::Texture) {
				if (item.shaderRegister < match->shaderRegister)
					match = &item;
				continue;
			}
			// Graphics can expose the exact same view in VS and PS tables.
			// Treat those bindings as aliases only when their byte ranges agree.
			const auto &first = match->descriptor;
			const auto &second = item.descriptor;
			if (selector.binding != Binding::Cbv || !match->hasDescriptor || !item.hasDescriptor ||
				!first.gpuVirtualAddress || first.gpuVirtualAddress != second.gpuVirtualAddress ||
				first.resource != second.resource || first.resourceOffset != second.resourceOffset ||
				first.cbvSize != second.cbvSize)
				return "ambiguous_binding";
			continue;
		}
		match = &item;
	}
	if (!match)
		return "no_binding";
	source.matchedSlot = match->shaderRegister;
	const auto &descriptor = match->descriptor;
	if (selector.binding == Binding::Texture) {
		if (!match->hasDescriptor || !Retain(descriptor.resource, source))
			return "unsupported_texture_view";
		const auto desc = source.resource->GetDesc();
		auto srv = descriptor.srvDesc;
		if (!descriptor.hasSrvDesc) {
			srv.Format = desc.Format;
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Texture2D.MipLevels = desc.MipLevels;
		}
		const unsigned base = srv.Texture2D.MostDetailedMip;
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
			desc.SampleDesc.Count != 1 || base >= desc.MipLevels || srv.Texture2D.PlaneSlice ||
			srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D || srv.Format == DXGI_FORMAT_UNKNOWN ||
			(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
			!srv.Texture2D.MipLevels || srv.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
			return "unsupported_texture_view";
		const unsigned last = base + (std::min)(srv.Texture2D.MipLevels, unsigned{desc.MipLevels} - base) - 1;
		unsigned mip = selector.mipMin ? last : base;
		while (mip > base && ((std::min)(desc.Width, UINT64{desc.Height}) >> mip) < selector.mipMin)
			--mip;
		source.subresource = mip;
		source.sampleFormat = srv.Format;
		return nullptr;
	}
	const UINT64 address = match->gpuVirtualAddress ? match->gpuVirtualAddress : descriptor.gpuVirtualAddress;
	const UINT64 viewSize = descriptor.bufferViewBytes ? descriptor.bufferViewBytes :
		(descriptor.cbvSize ? descriptor.cbvSize : descriptor.viewSize);
	if (address && BufferRange(address, viewSize, selector, source))
		return nullptr;
	if (!match->hasDescriptor || !descriptor.hasResourceDesc ||
		descriptor.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		!descriptor.bufferViewBytes || selector.offset >= descriptor.bufferViewBytes ||
		!Retain(descriptor.resource, source))
		return "buffer_range_unresolved";
	source.offset = descriptor.bufferViewOffset + selector.offset;
	const auto remaining = descriptor.bufferViewBytes - selector.offset;
	source.bytes = selector.length ? (std::min)(UINT64{selector.length}, remaining) : remaining;
	return nullptr;
}

class DHashWorker
{
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	DHash64Gpu shader;

public:
	bool Calculate(const void *data, DXGI_FORMAT format, UINT width, UINT height, UINT pitch, UINT64 &hash)
	{
		if (!device) {
			wchar_t path[MAX_PATH]{};
			const UINT n = GetSystemDirectoryW(path, ARRAYSIZE(path));
			if (!n || n >= ARRAYSIZE(path) || wcscat_s(path, L"\\d3d11.dll"))
				return false;
			static const HMODULE module = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			auto create = reinterpret_cast<decltype(&D3D11CreateDevice)>(
				module ? GetProcAddress(module, "D3D11CreateDevice") : nullptr);
			if (!create || FAILED(create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
				D3D11_SDK_VERSION, &device, nullptr, &context)))
				return false;
		}
		if (!shader.IsInitialized() && FAILED(shader.Initialize(device.Get())))
			return false;
		const D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, format, {1, 0},
			D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
		const D3D11_SUBRESOURCE_DATA upload{data, pitch, 0};
		ComPtr<ID3D11Texture2D> texture;
		return SUCCEEDED(device->CreateTexture2D(&desc, &upload, &texture)) &&
			SUCCEEDED(shader.ComputeHash(context.Get(), texture.Get(), 0, format, hash));
	}
};
}

ReadbackRecording::ReadbackRecording() { Reset(); }

void ReadbackRecording::Reset()
{
	id = LiveCaptureId.load(std::memory_order_relaxed);
	transitions.clear();
	unknown = false;
}

void ReadbackRecording::Observe(const D3D12_RESOURCE_BARRIER &barrier)
{
	if (!id || id != LiveCaptureId.load(std::memory_order_relaxed) || unknown)
		return;
	if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
		Invalidate();
		return;
	}
	if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
		return;
	const auto &transition = barrier.Transition;
	auto existing = std::find_if(transitions.begin(), transitions.end(), [&](const Transition &item) {
		return item.resource == transition.pResource && item.subresource == transition.Subresource;
	});
	if (existing != transitions.end())
		transitions.erase(existing);
	if (transitions.size() == 8192) {
		Invalidate();
		return;
	}
	transitions.push_back({transition.pResource, transition.Subresource, transition.StateAfter,
		barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY});
}

void ReadbackRecording::Invalidate()
{
	if (id)
		unknown = true;
}

bool ReadbackRecording::TryState(UINT64 request, ID3D12Resource *resource, UINT subresource,
	D3D12_RESOURCE_STATES &state) const
{
	if (!IsFresh(request))
		return false;
	for (auto it = transitions.rbegin(); it != transitions.rend(); ++it) {
		if (it->resource != resource ||
			(it->subresource != subresource && it->subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
			continue;
		state = it->after;
		return it->known;
	}
	return false;
}

LiveCall::LiveCall(ID3D12GraphicsCommandList *target, const DX12SimulateContext &runtime,
	const ReadbackRecording &recording, Call call, unsigned count, unsigned first, bool allowed,
	ID3D12Resource *indirectArgumentBuffer, UINT64 indirectArgumentOffset)
{
	const UINT64 id = LiveCaptureId.load(std::memory_order_acquire);
	if (!id)
		return;
	LiveSelector selector;
	{
		std::lock_guard lock(liveLock);
		if (id != job.id || LiveCaptureId.load(std::memory_order_relaxed) != id)
			return;
		selector = job.selector;
	}
	if (selector.call != call || (selector.commandList && selector.commandList != target) ||
		(selector.elementCount && selector.elementCount != count))
		return;
	if (selector.ibHash) {
		if (!runtime.ia.hasIndexBuffer)
			return;
		const uint32_t boundIbHash = DX12HashIaBufferContentView(
			runtime.ia.indexBuffer.BufferLocation,
			runtime.ia.indexBuffer.SizeInBytes,
			0,
			static_cast<UINT>(runtime.ia.indexBuffer.Format),
			0);
		if (boundIbHash != selector.ibHash)
			return;
	}
	DX12PsoShaderInfo shaders{};
	if (!DX12GetPipelineStateShaderInfo(runtime.pipelineState, &shaders) && selector.shader)
		return;
	if (!MatchShader(selector, shaders))
		return;
	const char *failure = nullptr;
	if (!recording.IsFresh(id))
		failure = "recording_state_unavailable";
	else if (!allowed || target->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE)
		failure = "copy_forbidden_in_recording";
	else
		failure = FindBinding(target, runtime, selector, call, count, first, source,
			indirectArgumentBuffer, indirectArgumentOffset);
	D3D12_HEAP_TYPE heap{};
	if (!failure && !HeapAllowsCopy(source.resource.Get(), heap))
		failure = "unsupported_heap";
	if (!failure && heap != D3D12_HEAP_TYPE_UPLOAD && heap != D3D12_HEAP_TYPE_GPU_UPLOAD &&
		!recording.TryState(id, source.resource.Get(), source.subresource, source.state))
		failure = "source_state_unobserved";
	if (!failure && heap == D3D12_HEAP_TYPE_DEFAULT && source.state == D3D12_RESOURCE_STATE_COMMON)
		failure = "source_uses_implicit_promotion";
	if (!failure && (heap == D3D12_HEAP_TYPE_UPLOAD || heap == D3D12_HEAP_TYPE_GPU_UPLOAD))
		source.state = D3D12_RESOURCE_STATE_GENERIC_READ;
	{
		std::lock_guard lock(liveLock);
		if (id != job.id || LiveCaptureId.load(std::memory_order_relaxed) != id)
			return;
		if (failure) {
			job.reason = failure;
			return;
		}
		if (++job.matches < selector.ordinal)
			return;
		job.state = "recorded";
		job.reason = "";
		job.commandList = target;
		job.resource = source.resource.Get();
		job.offset = source.offset;
		job.gpuAddress = source.sampleFormat == DXGI_FORMAT_UNKNOWN ?
			source.resource->GetGPUVirtualAddress() + source.offset : 0;
		job.length = source.bytes;
		job.pso = shaders.psoIndex;
		job.shaders = shaders;
		job.slot = source.matchedSlot;
		job.mip = source.subresource;
		LiveCaptureId.store(0, std::memory_order_release);
	}
	list = target;
	request = id;
	after = selector.after;
	if (selector.before && !RecordLiveCopy(list, source, {id, ReadPhase::Before})) {
		LiveFail(id, "could_not_record_before_copy");
		after = false;
	}
}

LiveCall::~LiveCall()
{
	if (after && LiveWantsResult(request) && !RecordLiveCopy(list, source, {request, ReadPhase::After}))
		LiveFail(request, "could_not_record_after_copy");
}

std::string LiveArm(const LiveSelector &selector)
{
	if (!DX12StageGates::CompleteLogical() &&
		selector.binding != Binding::Ib && selector.binding != Binding::Vb &&
		selector.binding != Binding::So && selector.binding != Binding::Indirect)
		return Error("This binding requires descriptor tracking. IB, VB, SO, and indirect capture are available.");
	std::lock_guard lock(liveLock);
	if (InFlight())
		return Error("A live GPU capture is already in flight.");
	if (!selector.frames || selector.frames > 300 || !selector.ordinal || selector.length > MaxBytes ||
		(!selector.before && !selector.after))
		return Error("Invalid capture window, ordinal, byte count or phase.");
	ResetJob(selector);
	LiveCaptureId.store(job.id, std::memory_order_release);
	return Describe();
}

std::string LiveReadBuffer(UINT64 address, unsigned bytes)
{
	if (!address || !bytes || bytes > MaxBytes)
		return Error("Expected a tracked GPU address and a byte count from 1 to 16777216.");
	LiveSelector selector;
	selector.length = bytes;
	selector.before = false;
	UINT64 id;
	{
		std::lock_guard lock(liveLock);
		if (InFlight())
			return Error("A live GPU capture is already in flight.");
		ResetJob(selector);
		id = job.id;
		job.state = "recorded";
	}
	LiveSource source;
	ComPtr<ID3D12CommandQueue> queue;
	queue.Attach(DX12CommandQueueState::Acquire());
	ComPtr<ID3D12Device> device, resourceDevice;
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	D3D12_HEAP_TYPE heap{};
	if (!BufferRange(address, bytes, selector, source) || source.bytes != bytes)
		LiveFail(id, "buffer_range_unresolved");
	else if (!HeapAllowsCopy(source.resource.Get(), heap))
		LiveFail(id, "unsupported_heap");
	else if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) ||
		FAILED(source.resource->GetDevice(IID_PPV_ARGS(&resourceDevice))) || resourceDevice.Get() != device.Get())
		LiveFail(id, "direct_queue_unavailable");
	else if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
		FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
		LiveFail(id, "readback_list_creation_failed");
	else {
		// Buffers decay at ExecuteCommandLists boundaries. A fresh direct list
		// copy promotes COMMON; upload heaps remain in GENERIC_READ.
		source.state = heap == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_GENERIC_READ;
		if (!RecordLiveCopy(list.Get(), source, {id, ReadPhase::After}, allocator.Get()) || FAILED(list->Close()))
			LiveFail(id, "could_not_record_copy");
		else {
			{
				std::lock_guard lock(liveLock);
				job.resource = source.resource.Get();
				job.offset = source.offset;
				job.gpuAddress = address;
				job.length = source.bytes;
			}
			ID3D12CommandList *batch[]{list.Get()};
			DX12ReadbackExecute(queue.Get(), 1, batch, DX12WrapperRuntimeUtils::DirectQueueExecuteCommandLists);
		}
		DX12ReadbackForgetRecording(list.Get());
	}
	return LiveStatus(id);
}

std::string LiveStatus(UINT64 id)
{
	std::lock_guard lock(liveLock);
	return id && id == job.id ? Describe() : Error("Unknown live capture ID.");
}

std::string LiveCancel(UINT64 id)
{
	std::lock_guard lock(liveLock);
	if (!id || id != job.id)
		return Error("Unknown live capture ID.");
	if (InFlight()) {
		LiveCaptureId.store(0, std::memory_order_release);
		job.state = "cancelled";
		pending.store(false, std::memory_order_release);
	}
	return Describe();
}

std::string LiveBytes(UINT64 id, ReadPhase phase, unsigned offset, unsigned length)
{
	std::lock_guard lock(liveLock);
	if (!id || id != job.id || job.state != std::string_view("ready"))
		return Error("Live capture is not ready or the ID has expired.");
	const auto &data = job.bytes[static_cast<unsigned>(phase)];
	if (data.empty() || offset > data.size() || !length || length > 60 * 1024)
		return Error("This phase has no bytes or the requested byte range is invalid.");
	return "B" + data.substr(offset, length);
}

void LivePresent()
{
	if (!pending.load(std::memory_order_relaxed))
		return;
	std::lock_guard lock(liveLock);
	if (!InFlight())
		return;
	if ((job.state == std::string_view("searching") && job.framesRemaining && --job.framesRemaining == 0) ||
		GetTickCount64() >= job.expiresAt) {
		if (!*job.reason)
			job.reason = job.state == std::string_view("searching") ? "no_matching_call" : "copy_not_completed";
		job.state = "timeout";
		pending.store(false, std::memory_order_release);
		LiveCaptureId.store(0, std::memory_order_release);
	}
}

void LiveStop()
{
	std::lock_guard lock(liveLock);
	if (InFlight())
		job.state = "cancelled";
	pending.store(false, std::memory_order_release);
	LiveCaptureId.store(0, std::memory_order_release);
}

void LiveSubmitted(LiveCopy copy)
{
	std::lock_guard lock(liveLock);
	if (copy.id == job.id && job.state == std::string_view("recorded"))
		job.state = "submitted";
}

bool LiveWantsResult(UINT64 id)
{
	std::lock_guard lock(liveLock);
	return id && id == job.id && InFlight();
}

void LivePublish(LiveCopy copy, const void *data, size_t size, DXGI_FORMAT format, UINT width, UINT height, UINT rowPitch)
{
	UINT64 hash = 0;
	if (format != DXGI_FORMAT_UNKNOWN) {
		static thread_local DHashWorker worker;
		if (!worker.Calculate(data, format, width, height, rowPitch, hash)) {
			LiveFail(copy.id, "dhash_sampling_failed");
			return;
		}
	}
	std::lock_guard lock(liveLock);
	if (copy.id != job.id || !InFlight())
		return;
	if (format == DXGI_FORMAT_UNKNOWN)
		job.bytes[static_cast<unsigned>(copy.phase)].assign(static_cast<const char *>(data), size);
	else
		job.dhash = Hex(hash);
	job.published |= 1u << static_cast<unsigned>(copy.phase);
	const unsigned expected = (job.selector.before ? 1u : 0u) | (job.selector.after ? 2u : 0u);
	if ((job.published & expected) == expected) {
		job.state = "ready";
		pending.store(false, std::memory_order_release);
	}
}

void LiveFail(UINT64 id, const char *reason)
{
	std::lock_guard lock(liveLock);
	if (id == job.id && InFlight()) {
		LiveCaptureId.store(0, std::memory_order_release);
		job.state = "failed";
		pending.store(false, std::memory_order_release);
		job.reason = reason;
	}
}
}

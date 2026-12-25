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
constexpr unsigned kMultiSlotPhaseBase = 0x1000u;

struct TextureSlotResult
{
	unsigned slot = 0;
	unsigned mip = 0;
	UINT64 width = 0;
	UINT height = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	const void *resource = nullptr;
	std::string state;
	const char *reason = "";
	std::string dhash;
	bool completed = false;
};

struct QueuedTextureSlot
{
	size_t resultIndex = 0;
	LiveSource source;
};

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
	unsigned pendingMultiSlots = 0;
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
	std::string callSource;
	std::string drawSummary;
	std::vector<TextureSlotResult> slotResults;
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

std::string Hex32(uint32_t value)
{
	char text[9];
	sprintf_s(text, "%08x", static_cast<unsigned>(value));
	return Quote(text);
}

const char *CallName(Call call)
{
	switch (call) {
	case Call::Draw: return "draw";
	case Call::DrawIndexed: return "draw_indexed";
	case Call::Dispatch: return "dispatch";
	case Call::ExecuteIndirect: return "execute_indirect";
	}
	return "unknown";
}

std::string Describe()
{
	std::string out = "{\"capture_id\":" + std::to_string(job.id) + ",\"state\":" + Quote(job.state) +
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
		",\"mip\":" + std::to_string(job.mip) + ",\"dhash\":" + (job.dhash.empty() ? "null" : job.dhash) +
		",\"source\":" + (job.callSource.empty() ? "null" : Quote(job.callSource));
	if (!job.drawSummary.empty()) {
		out += ",\"draw\":";
		out += job.drawSummary;
	}
	if (!job.slotResults.empty()) {
		out += ",\"slots\":[";
		for (size_t i = 0; i < job.slotResults.size(); ++i) {
			const auto &entry = job.slotResults[i];
			if (i)
				out += ',';
			out += "{\"slot\":" + std::to_string(entry.slot) +
				",\"state\":" + Quote(entry.state);
			if (entry.resource) {
				out += ",\"mip\":" + std::to_string(entry.mip) +
					",\"width\":" + std::to_string(entry.width) +
					",\"height\":" + std::to_string(entry.height) +
					",\"format\":" + std::to_string(static_cast<unsigned>(entry.format)) +
					",\"resource\":" + Pointer(entry.resource) +
					",\"dhash\":" + (entry.dhash.empty() ? "null" : entry.dhash);
			}
			if (entry.reason && *entry.reason)
				out += ",\"reason\":" + Quote(entry.reason);
			out += '}';
		}
		out += ']';
	}
	out += '}';
	return out;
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

bool StageVisibilityMatches(StageFilter stage, UINT shaderVisibility)
{
	if (stage == StageFilter::Any || stage == StageFilter::Cs)
		return true;
	if (shaderVisibility == D3D12_SHADER_VISIBILITY_ALL)
		return true;
	switch (stage) {
	case StageFilter::Vs: return shaderVisibility == D3D12_SHADER_VISIBILITY_VERTEX;
	case StageFilter::Hs: return shaderVisibility == D3D12_SHADER_VISIBILITY_HULL;
	case StageFilter::Ds: return shaderVisibility == D3D12_SHADER_VISIBILITY_DOMAIN;
	case StageFilter::Gs: return shaderVisibility == D3D12_SHADER_VISIBILITY_GEOMETRY;
	case StageFilter::Ps: return shaderVisibility == D3D12_SHADER_VISIBILITY_PIXEL;
	default: return true;
	}
}

bool MatchShader(const LiveSelector &selector, const DX12PsoShaderInfo &shaders)
{
	if (!selector.shader)
		return true;
	switch (selector.stageFilter) {
	case StageFilter::Vs:
		return shaders.hasVS && shaders.vs == selector.shader;
	case StageFilter::Hs:
		return shaders.extraGraphics && shaders.extraGraphics->hull.hash == selector.shader;
	case StageFilter::Ds:
		return shaders.extraGraphics && shaders.extraGraphics->domain.hash == selector.shader;
	case StageFilter::Gs:
		return shaders.extraGraphics && shaders.extraGraphics->geometry.hash == selector.shader;
	case StageFilter::Ps:
		return shaders.hasPS && shaders.ps == selector.shader;
	case StageFilter::Cs:
		return shaders.hasCS && shaders.cs == selector.shader;
	case StageFilter::Any:
	default:
		return (shaders.hasVS && shaders.vs == selector.shader) ||
			(shaders.hasPS && shaders.ps == selector.shader) ||
			(shaders.hasCS && shaders.cs == selector.shader) ||
			(shaders.extraGraphics && (
				shaders.extraGraphics->hull.hash == selector.shader ||
				shaders.extraGraphics->domain.hash == selector.shader ||
				shaders.extraGraphics->geometry.hash == selector.shader));
	}
}

const char *PrepareTextureViewSource(const DX12CurrentShaderResourceBinding &match, const LiveSelector &selector,
	LiveSource &source, UINT64 *widthOut = nullptr, UINT *heightOut = nullptr, DXGI_FORMAT *formatOut = nullptr)
{
	const auto &descriptor = match.descriptor;
	if (!match.hasDescriptor || !Retain(descriptor.resource, source))
		return "unsupported_texture_view";
	const auto desc = source.resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		source.resource.Reset();
		return "not_texture2d";
	}
	auto srv = descriptor.srvDesc;
	if (!descriptor.hasSrvDesc) {
		srv.Format = desc.Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = desc.MipLevels;
	}
	const unsigned base = srv.Texture2D.MostDetailedMip;
	if (desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1 || base >= desc.MipLevels ||
		srv.Texture2D.PlaneSlice || srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		srv.Format == DXGI_FORMAT_UNKNOWN || (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
		!srv.Texture2D.MipLevels || srv.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) {
		source.resource.Reset();
		return "unsupported_texture_view";
	}
	const unsigned last = base + (std::min)(srv.Texture2D.MipLevels, unsigned{desc.MipLevels} - base) - 1;
	unsigned mip = selector.mipMin ? last : base;
	while (mip > base && ((std::min)(desc.Width, UINT64{desc.Height}) >> mip) < selector.mipMin)
		--mip;
	source.matchedSlot = match.shaderRegister;
	source.subresource = mip;
	source.sampleFormat = srv.Format;
	if (widthOut)
		*widthOut = desc.Width;
	if (heightOut)
		*heightOut = desc.Height;
	if (formatOut)
		*formatOut = srv.Format;
	return nullptr;
}

const char *ValidateSourceHeapAndState(const ReadbackRecording &recording, UINT64 id,
	Binding binding, LiveSource &source,
	D3D12_RESOURCE_STATES *afterStateOut = nullptr, bool *afterFromCommonOut = nullptr)
{
	source.transitionFromCommon = false;
	if (afterStateOut)
		*afterStateOut = D3D12_RESOURCE_STATE_COMMON;
	if (afterFromCommonOut)
		*afterFromCommonOut = false;

	D3D12_HEAP_TYPE heap{};
	if (!HeapAllowsCopy(source.resource.Get(), heap))
		return "unsupported_heap";
	if (heap == D3D12_HEAP_TYPE_UPLOAD || heap == D3D12_HEAP_TYPE_GPU_UPLOAD) {
		source.state = D3D12_RESOURCE_STATE_GENERIC_READ;
		if (afterStateOut)
			*afterStateOut = D3D12_RESOURCE_STATE_GENERIC_READ;
		return nullptr;
	}

	const D3D12_RESOURCE_DESC desc = source.resource->GetDesc();
	const bool isBuffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
	const bool isReadOnlyBuffer = isBuffer && (binding == Binding::Ib || binding == Binding::Vb ||
		binding == Binding::Cbv || binding == Binding::Srv || binding == Binding::Indirect);

	if (recording.TryState(id, source.resource.Get(), source.subresource, source.state)) {
		if (source.state == D3D12_RESOURCE_STATE_COMMON) {
			// Explicitly transitioned to COMMON on this command list: bracket
			// the pre-call copy with COMMON <-> COPY_SOURCE so textures and
			// writable buffers remain in COMMON for the game's implicit promotion.
			source.transitionFromCommon = true;
			if (afterStateOut) {
				if (binding == Binding::Uav)
					*afterStateOut = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				else if (binding == Binding::So)
					*afterStateOut = D3D12_RESOURCE_STATE_STREAM_OUT;
				else
					*afterStateOut = D3D12_RESOURCE_STATE_COMMON;
			}
			if (afterFromCommonOut)
				*afterFromCommonOut = false;
			return nullptr;
		}
		if (afterStateOut)
			*afterStateOut = source.state;
		return nullptr;
	}

	// Default-heap buffers decay to COMMON across ExecuteCommandLists boundaries
	// and allow additive implicit read-state promotion to COPY_SOURCE without a barrier.
	if (isReadOnlyBuffer) {
		source.state = D3D12_RESOURCE_STATE_COMMON;
		source.transitionFromCommon = false;
		if (afterStateOut)
			*afterStateOut = D3D12_RESOURCE_STATE_COMMON;
		return nullptr;
	}
	// Static read-only default-heap textures (no RT/DS/UAV flags) uploaded on an
	// earlier command list have no transition inside this command list; consult
	// the global state tracker so TEXTURE_DHASH / SRV readback transitions safely.
	const bool isReadOnlyTexture = !isBuffer &&
		(binding == Binding::Texture || binding == Binding::Srv) &&
		(desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
			D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
			D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) == 0;
	if (isReadOnlyTexture) {
		D3D12_RESOURCE_STATES trackedState = D3D12_RESOURCE_STATE_COMMON;
		bool known = false;
		if (source.subresource == 0 && DX12GetTextureSubresource0State(source.resource.Get(), &trackedState)) {
			known = true;
		} else {
			DX12GetResourceCurrentState(source.resource.Get(), &trackedState, &known, nullptr);
		}
		if (known && (trackedState == D3D12_RESOURCE_STATE_COMMON ||
			(trackedState & (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
				D3D12_RESOURCE_STATE_COPY_SOURCE)) != 0)) {
			source.state = trackedState;
			source.transitionFromCommon = (trackedState == D3D12_RESOURCE_STATE_COMMON);
			if (afterStateOut)
				*afterStateOut = trackedState;
			return nullptr;
		}
	}
	return "source_state_unobserved";
}

bool MatchBindingHash(const DX12SimulateContext &runtime, const LiveSelector &selector,
	const LiveSource &source, Call call)
{
	if (!selector.bufferHash)
		return true;
	if (!source.resource)
		return false;
	if (selector.binding == Binding::Texture) {
		uint32_t texHash = 0;
		return DX12TryGetTextureHash(source.resource.Get(), &texHash) && texHash == selector.bufferHash;
	}
	if (selector.binding == Binding::Ib && call == Call::DrawIndexed && runtime.ia.hasIndexBuffer) {
		const auto &ib = runtime.ia.indexBuffer;
		if (DX12HashIaBufferContentView(ib.BufferLocation, ib.SizeInBytes, 0, static_cast<UINT>(ib.Format), 0) ==
			selector.bufferHash)
			return true;
		const UINT64 sliceAddr = source.resource->GetGPUVirtualAddress() + source.offset;
		if (DX12HashIaBufferContentView(sliceAddr, source.bytes, 0, static_cast<UINT>(ib.Format), 0) ==
			selector.bufferHash)
			return true;
	}
	if (selector.binding == Binding::Vb && call != Call::Dispatch &&
		selector.slot < MaxVertexBufferSlots && runtime.ia.hasVertexBuffer[selector.slot]) {
		const auto &vb = runtime.ia.vertexBuffers[selector.slot];
		if (DX12HashIaBufferContentView(vb.BufferLocation, vb.SizeInBytes, vb.StrideInBytes, 0, selector.slot) ==
			selector.bufferHash)
			return true;
		if (DX12HashIaBufferContentView(vb.BufferLocation, vb.SizeInBytes, 0, 0, 0) == selector.bufferHash)
			return true;
	}
	const D3D12_RESOURCE_DESC desc = source.resource->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		const UINT64 baseVa = source.resource->GetGPUVirtualAddress();
		if (baseVa) {
			if (source.bytes && DX12HashIaBufferContentView(baseVa + source.offset, source.bytes, 0, 0, 0) ==
				selector.bufferHash)
				return true;
			if (DX12HashIaBufferContentView(baseVa, desc.Width, 0, 0, 0) == selector.bufferHash)
				return true;
			uint32_t contentCrc = 0;
			if (source.bytes && DX12ComputeOrCachedBufferRegionCrc32c(baseVa, source.offset, source.bytes, &contentCrc) &&
				contentCrc == selector.bufferHash)
				return true;
			if (DX12ComputeOrCachedBufferRegionCrc32c(baseVa, 0, desc.Width, &contentCrc) &&
				contentCrc == selector.bufferHash)
				return true;
		}
	}
	return false;
}

std::string BuildDrawCaptureSummary(ID3D12GraphicsCommandList *target, const DX12SimulateContext &runtime,
	Call call, unsigned count, unsigned first, bool isModCall,
	ID3D12Resource *indirectArgumentBuffer, UINT64 indirectArgumentOffset,
	uint32_t requiredHash, bool &hashMatched)
{
	hashMatched = (requiredHash == 0);
	const bool isCompute = (call == Call::Dispatch);
	std::string out = "{\"call\":" + Quote(CallName(call)) +
		",\"source\":" + Quote(isModCall ? "mod" : "game") +
		",\"count\":" + std::to_string(count) +
		",\"first\":" + std::to_string(first);

	// Index buffer
	out += ",\"ib\":";
	if (!isCompute && runtime.ia.hasIndexBuffer) {
		const auto &ib = runtime.ia.indexBuffer;
		DX12BufferResourceSummary summary{};
		const bool resolved = ib.BufferLocation &&
			DX12ResolveBufferResourceByGpuVa(ib.BufferLocation, ib.SizeInBytes ? ib.SizeInBytes : 1, &summary);
		const uint32_t h = DX12HashIaBufferContentView(
			ib.BufferLocation, ib.SizeInBytes, 0, static_cast<UINT>(ib.Format), 0);
		uint32_t crc = 0;
		const bool hasCrc = ib.BufferLocation && ib.SizeInBytes &&
			DX12ComputeOrCachedBufferRegionCrc32c(ib.BufferLocation, 0, ib.SizeInBytes, &crc);
		if (requiredHash && (h == requiredHash || (hasCrc && crc == requiredHash)))
			hashMatched = true;
		out += "{\"resource\":" + Pointer(resolved ? summary.resource : nullptr) +
			",\"gpu_address\":" + Hex(ib.BufferLocation) +
			",\"bytes\":" + std::to_string(ib.SizeInBytes) +
			",\"format\":" + std::to_string(static_cast<unsigned>(ib.Format)) +
			",\"hash\":" + (h ? Hex32(h) : "null") + "}";
	} else {
		out += "null";
	}

	// Vertex buffers
	out += ",\"vbs\":[";
	bool anyVb = false;
	if (!isCompute) {
		for (unsigned slot = 0; slot < MaxVertexBufferSlots; ++slot) {
			if (!runtime.ia.hasVertexBuffer[slot])
				continue;
			const auto &vb = runtime.ia.vertexBuffers[slot];
			DX12BufferResourceSummary summary{};
			const bool resolved = vb.BufferLocation &&
				DX12ResolveBufferResourceByGpuVa(vb.BufferLocation, vb.SizeInBytes ? vb.SizeInBytes : 1, &summary);
			const uint32_t h = DX12HashIaBufferContentView(
				vb.BufferLocation, vb.SizeInBytes, vb.StrideInBytes, 0, slot);
			const uint32_t rawH = DX12HashIaBufferContentView(vb.BufferLocation, vb.SizeInBytes, 0, 0, 0);
			if (requiredHash && (h == requiredHash || rawH == requiredHash))
				hashMatched = true;
			if (anyVb)
				out += ',';
			anyVb = true;
			out += "{\"slot\":" + std::to_string(slot) +
				",\"resource\":" + Pointer(resolved ? summary.resource : nullptr) +
				",\"gpu_address\":" + Hex(vb.BufferLocation) +
				",\"bytes\":" + std::to_string(vb.SizeInBytes) +
				",\"stride\":" + std::to_string(vb.StrideInBytes) +
				",\"hash\":" + (h ? Hex32(h) : "null") + "}";
		}
	}
	out += ']';

	// Stream-output buffers
	out += ",\"sos\":[";
	bool anySo = false;
	if (!isCompute) {
		for (unsigned slot = 0; slot < D3D12_SO_BUFFER_SLOT_COUNT; ++slot) {
			if ((runtime.streamOutputMask & (1u << slot)) == 0)
				continue;
			const auto &so = runtime.streamOutputViews[slot];
			DX12BufferResourceSummary summary{};
			const bool resolved = so.BufferLocation &&
				DX12ResolveBufferResourceByGpuVa(so.BufferLocation, so.SizeInBytes ? so.SizeInBytes : 1, &summary);
			const uint32_t h = so.BufferLocation ?
				DX12HashIaBufferContentView(so.BufferLocation, so.SizeInBytes, 0, 0, 0) : 0;
			if (requiredHash && h == requiredHash)
				hashMatched = true;
			if (anySo)
				out += ',';
			anySo = true;
			out += "{\"slot\":" + std::to_string(slot) +
				",\"resource\":" + Pointer(resolved ? summary.resource : nullptr) +
				",\"gpu_address\":" + Hex(so.BufferLocation) +
				",\"bytes\":" + std::to_string(so.SizeInBytes) +
				",\"hash\":" + (h ? Hex32(h) : "null") + "}";
		}
	}
	out += ']';

	// Indirect argument buffer
	out += ",\"indirect\":";
	if (call == Call::ExecuteIndirect && indirectArgumentBuffer) {
		const D3D12_RESOURCE_DESC desc = indirectArgumentBuffer->GetDesc();
		const UINT64 baseVa = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ?
			indirectArgumentBuffer->GetGPUVirtualAddress() : 0;
		const uint32_t h = baseVa ? DX12HashIaBufferContentView(baseVa, desc.Width, 0, 0, 0) : 0;
		if (requiredHash && h == requiredHash)
			hashMatched = true;
		out += "{\"resource\":" + Pointer(indirectArgumentBuffer) +
			",\"offset\":" + std::to_string(indirectArgumentOffset) +
			",\"hash\":" + (h ? Hex32(h) : "null") + "}";
	} else {
		out += "null";
	}

	// Tracked CBV/SRV/UAV bindings (bounded to avoid huge pipe payloads)
	out += ",\"bindings\":[";
	bool anyBind = false;
	const std::pair<D3D12_DESCRIPTOR_RANGE_TYPE, const char *> rangeKinds[] = {
		{ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, "cbv" },
		{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, "srv" },
		{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, "uav" },
	};
	for (const auto &[rangeType, kindName] : rangeKinds) {
		std::vector<DX12CurrentShaderResourceBinding> list;
		DX12BindingTracker::GetCurrentShaderResourceBindings(target, isCompute, rangeType, &list);
		for (const auto &item : list) {
			if (out.size() > 16384)
				break;
			const UINT64 addr = item.gpuVirtualAddress ? item.gpuVirtualAddress : item.descriptor.gpuVirtualAddress;
			const UINT64 bytes = item.descriptor.bufferViewBytes ? item.descriptor.bufferViewBytes :
				(item.descriptor.cbvSize ? item.descriptor.cbvSize : item.descriptor.viewSize);
			ID3D12Resource *res = item.hasDescriptor ? item.descriptor.resource : nullptr;
			if (!res && addr) {
				DX12BufferResourceSummary summary{};
				if (DX12ResolveBufferResourceByGpuVa(addr, bytes ? bytes : 1, &summary))
					res = summary.resource;
			}
			uint32_t h = 0;
			if (addr && bytes)
				h = DX12HashIaBufferContentView(addr, bytes, 0, 0, 0);
			else if (res && rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
				DX12TryGetTextureHash(res, &h);
			if (requiredHash && h && h == requiredHash)
				hashMatched = true;
			if (anyBind)
				out += ',';
			anyBind = true;
			out += "{\"type\":" + Quote(kindName) +
				",\"slot\":" + std::to_string(item.shaderRegister) +
				",\"space\":" + std::to_string(item.registerSpace) +
				",\"resource\":" + Pointer(res) +
				",\"gpu_address\":" + Hex(addr) +
				",\"bytes\":" + std::to_string(bytes) +
				",\"hash\":" + (h ? Hex32(h) : "null") + "}";
		}
	}
	out += "]}";
	return out;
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
		if (call != Call::Dispatch && !StageVisibilityMatches(selector.stageFilter, item.shaderVisibility))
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
		const char *texErr = PrepareTextureViewSource(*match, selector, source);
		return texErr ? "unsupported_texture_view" : nullptr;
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
	const bool isModCall = DX12InternalReplayState::IsActive();
	if ((selector.sourceFilter == SourceFilter::Game && isModCall) ||
		(selector.sourceFilter == SourceFilter::Mod && !isModCall))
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
	if (!DX12GetPipelineStateShaderInfo(runtime.GamePipeline(), &shaders) && selector.shader)
		return;
	if (!MatchShader(selector, shaders))
		return;
	if (selector.binding == Binding::Draw) {
		bool hashMatched = true;
		std::string summary = BuildDrawCaptureSummary(target, runtime, call, count, first, isModCall,
			indirectArgumentBuffer, indirectArgumentOffset, selector.bufferHash, hashMatched);
		if (!hashMatched)
			return;
		std::lock_guard lock(liveLock);
		if (id != job.id || LiveCaptureId.load(std::memory_order_relaxed) != id)
			return;
		if (++job.matches < selector.ordinal)
			return;
		job.state = "ready";
		job.reason = "";
		job.commandList = target;
		job.pso = shaders.psoIndex;
		job.shaders = shaders;
		job.callSource = isModCall ? "mod" : "game";
		job.drawSummary = std::move(summary);
		pending.store(false, std::memory_order_release);
		LiveCaptureId.store(0, std::memory_order_release);
		return;
	}
	const char *failure = nullptr;
	if (!recording.IsFresh(id))
		failure = "recording_state_unavailable";
	else if (!allowed || target->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE)
		failure = "copy_forbidden_in_recording";
	if (!failure && selector.binding == Binding::Texture && !selector.slots.empty()) {
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		DX12BindingTracker::GetCurrentShaderResourceBindings(
			target, call == Call::Dispatch, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, &bindings);
		std::vector<unsigned> uniqueSlots;
		uniqueSlots.reserve(selector.slots.size());
		for (unsigned reqSlot : selector.slots) {
			if (std::find(uniqueSlots.begin(), uniqueSlots.end(), reqSlot) == uniqueSlots.end())
				uniqueSlots.push_back(reqSlot);
		}
		std::vector<TextureSlotResult> slotResults;
		slotResults.reserve(uniqueSlots.size());
		std::vector<QueuedTextureSlot> queuedSlots;
		queuedSlots.reserve(uniqueSlots.size());
		unsigned boundSlots = 0;
		const char *firstSlotFailure = nullptr;
		for (unsigned reqSlot : uniqueSlots) {
			TextureSlotResult entry;
			entry.slot = reqSlot;
			const DX12CurrentShaderResourceBinding *slotMatch = nullptr;
			for (const auto &item : bindings) {
				if (item.shaderRegister != reqSlot || item.registerSpace != selector.space)
					continue;
				if (call != Call::Dispatch && !StageVisibilityMatches(selector.stageFilter, item.shaderVisibility))
					continue;
				if (selector.resource && item.descriptor.resource != selector.resource && !item.rootDescriptor)
					continue;
				slotMatch = &item;
				if (item.hasDescriptor && item.descriptor.resource)
					break;
			}
			if (!slotMatch) {
				entry.state = "unbound";
				entry.completed = true;
				slotResults.push_back(std::move(entry));
				continue;
			}
			++boundSlots;
			LiveSource slotSource;
			UINT64 texWidth = 0;
			UINT texHeight = 0;
			DXGI_FORMAT texFormat = DXGI_FORMAT_UNKNOWN;
			const char *slotErr = PrepareTextureViewSource(*slotMatch, selector, slotSource, &texWidth, &texHeight, &texFormat);
			if (slotErr) {
				entry.state = (std::string_view(slotErr) == "not_texture2d") ? "not_texture2d" : "unavailable";
				entry.reason = slotErr;
				entry.completed = true;
				if (!firstSlotFailure)
					firstSlotFailure = slotErr;
				slotResults.push_back(std::move(entry));
				continue;
			}
			entry.mip = slotSource.subresource;
			entry.width = texWidth;
			entry.height = texHeight;
			entry.format = texFormat;
			entry.resource = slotSource.resource.Get();
			const char *stateErr = ValidateSourceHeapAndState(recording, id, Binding::Texture, slotSource);
			if (stateErr) {
				entry.state = "unavailable";
				entry.reason = stateErr;
				entry.completed = true;
				if (!firstSlotFailure)
					firstSlotFailure = stateErr;
				slotResults.push_back(std::move(entry));
				continue;
			}
			entry.state = "pending";
			entry.completed = false;
			const size_t resultIndex = slotResults.size();
			slotResults.push_back(std::move(entry));
			queuedSlots.push_back({resultIndex, std::move(slotSource)});
		}
		if (boundSlots == 0)
			failure = "no_binding";
		else if (queuedSlots.empty())
			failure = firstSlotFailure ? firstSlotFailure : "unsupported_texture_view";
		size_t primaryQueuedIdx = 0;
		for (size_t i = 1; i < queuedSlots.size(); ++i) {
			if (slotResults[queuedSlots[i].resultIndex].slot < slotResults[queuedSlots[primaryQueuedIdx].resultIndex].slot)
				primaryQueuedIdx = i;
		}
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
			const auto &primary = slotResults[queuedSlots[primaryQueuedIdx].resultIndex];
			job.state = "recorded";
			job.reason = "";
			job.commandList = target;
			job.resource = primary.resource;
			job.offset = 0;
			job.gpuAddress = 0;
			job.length = 0;
			job.pso = shaders.psoIndex;
			job.shaders = shaders;
			job.slot = primary.slot;
			job.mip = primary.mip;
			job.callSource = isModCall ? "mod" : "game";
			job.slotResults = std::move(slotResults);
			job.pendingMultiSlots = static_cast<unsigned>(queuedSlots.size());
			LiveCaptureId.store(0, std::memory_order_release);
		}
		unsigned recordedCount = 0;
		bool primaryRecorded = false;
		size_t firstRecordedResultIdx = SIZE_MAX;
		for (size_t i = 0; i < queuedSlots.size(); ++i) {
			const size_t resultIndex = queuedSlots[i].resultIndex;
			const auto phase = static_cast<ReadPhase>(kMultiSlotPhaseBase + static_cast<unsigned>(resultIndex));
			if (RecordLiveCopy(target, queuedSlots[i].source, {id, phase})) {
				++recordedCount;
				if (i == primaryQueuedIdx)
					primaryRecorded = true;
				if (firstRecordedResultIdx == SIZE_MAX ||
					queuedSlots[i].source.matchedSlot < queuedSlots[firstRecordedResultIdx].source.matchedSlot) {
					firstRecordedResultIdx = i;
				}
			} else {
				std::lock_guard lock(liveLock);
				if (id == job.id && resultIndex < job.slotResults.size()) {
					job.slotResults[resultIndex].state = "unavailable";
					job.slotResults[resultIndex].reason = "could_not_record_copy";
					job.slotResults[resultIndex].completed = true;
					if (job.pendingMultiSlots > 0)
						--job.pendingMultiSlots;
				}
			}
		}
		if (recordedCount == 0) {
			LiveFail(id, "could_not_record_before_copy");
		} else if (!primaryRecorded && firstRecordedResultIdx != SIZE_MAX) {
			std::lock_guard lock(liveLock);
			if (id == job.id) {
				const size_t rIdx = queuedSlots[firstRecordedResultIdx].resultIndex;
				if (rIdx < job.slotResults.size()) {
					job.slot = job.slotResults[rIdx].slot;
					job.mip = job.slotResults[rIdx].mip;
					job.resource = job.slotResults[rIdx].resource;
				}
			}
		}
		return;
	}
	if (!failure)
		failure = FindBinding(target, runtime, selector, call, count, first, source,
			indirectArgumentBuffer, indirectArgumentOffset);
	if (!failure && selector.bufferHash && !MatchBindingHash(runtime, selector, source, call))
		return;
	if (!failure)
		failure = ValidateSourceHeapAndState(recording, id, selector.binding, source,
			&afterState, &afterTransitionFromCommon);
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
		job.callSource = isModCall ? "mod" : "game";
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
	if (after && LiveWantsResult(request)) {
		source.state = afterState;
		source.transitionFromCommon = afterTransitionFromCommon;
		if (!RecordLiveCopy(list, source, {request, ReadPhase::After}))
			LiveFail(request, "could_not_record_after_copy");
	}
}

std::string LiveArm(const LiveSelector &selector)
{
	if (!DX12StageGates::CompleteLogical() &&
		selector.binding != Binding::Ib && selector.binding != Binding::Vb &&
		selector.binding != Binding::So && selector.binding != Binding::Indirect &&
		selector.binding != Binding::Draw)
		return Error("This binding requires descriptor tracking. IB, VB, SO, indirect, and draw capture are available.");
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
	const unsigned phaseRaw = static_cast<unsigned>(copy.phase);
	if (phaseRaw >= kMultiSlotPhaseBase) {
		const size_t idx = phaseRaw - kMultiSlotPhaseBase;
		UINT64 hash = 0;
		bool ok = false;
		if (format != DXGI_FORMAT_UNKNOWN) {
			static thread_local DHashWorker worker;
			ok = worker.Calculate(data, format, width, height, rowPitch, hash);
		}
		std::lock_guard lock(liveLock);
		if (copy.id != job.id || !InFlight() || idx >= job.slotResults.size())
			return;
		auto &entry = job.slotResults[idx];
		if (entry.completed)
			return;
		entry.completed = true;
		if (ok) {
			entry.dhash = Hex(hash);
			entry.state = "ready";
			entry.reason = "";
			if (entry.slot == job.slot || job.dhash.empty())
				job.dhash = entry.dhash;
		} else {
			entry.state = "unavailable";
			entry.reason = "dhash_sampling_failed";
		}
		if (job.pendingMultiSlots > 0)
			--job.pendingMultiSlots;
		if (job.pendingMultiSlots == 0) {
			job.state = "ready";
			pending.store(false, std::memory_order_release);
		}
		return;
	}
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

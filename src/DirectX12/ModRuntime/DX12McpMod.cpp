#include "DX12ModRuntimeInternal.h"
#include "Runtime/DX12Mcp.h"
#include "Config/DX12HuntingHotkeys.h"
#include "Presentation/DX12WrapperRuntimeUtils.h"
#include "Tracking/DX12CommandQueueExecution.h"

namespace DX12Mcp
{
namespace
{
using Bindings = Bunny::MigotoKeyBindingUtils;

class SharedModLock
{
public:
	SharedModLock() { AcquireSRWLockShared(&gModLock); }
	~SharedModLock() { ReleaseSRWLockShared(&gModLock); }
	SharedModLock(const SharedModLock &) = delete;
	SharedModLock &operator=(const SharedModLock &) = delete;
};

template <class Describe>
std::string Page(size_t count, unsigned offset, Describe describe)
{
	std::string result = "{\"items\":[";
	size_t end = (std::min)(size_t{offset}, count);
	for (const size_t limit = (std::min)(count, end + 24); end < limit; ++end) {
		auto item = describe(end);
		if (result.size() + item.size() > 48 * 1024) {
			if (end == offset)
				return Error("Item exceeds the response limit.");
			break;
		}
		if (end != offset)
			result += ',';
		result += item;
	}
	return result + "],\"total\":" + std::to_string(count) +
		",\"next_offset\":" + std::to_string(end) + "}";
}

template <class Map, class Describe>
std::string MapPage(const Map &map, unsigned offset, Describe describe)
{
	std::vector<std::wstring_view> names;
	names.reserve(map.size());
	for (const auto &[name, value] : map)
		names.emplace_back(name);
	std::sort(names.begin(), names.end());
	return Page(names.size(), offset, [&](size_t i) {
		return describe(map.at(std::wstring(names[i])));
	});
}
}

std::string ModHotkeys(unsigned offset)
{
	std::unique_lock lock(gKeyFrameMutex, std::try_to_lock);
	if (!lock)
		return Error("The mod key configuration is busy.");
	return Page(gKeyBindings.size(), offset, [](size_t i) {
		const auto &binding = gKeyBindings[i];
		std::string result = "{\"id\":" + Quote(binding.section) +
			",\"name\":" + Quote(binding.originalSection) +
			",\"active\":" + (binding.active ? "true" : "false") +
			",\"cycle_index\":" + std::to_string(binding.cycle.index) + ",\"triggers\":[";
		for (size_t j = 0; j < binding.triggers.size(); ++j) {
			const auto &trigger = binding.triggers[j];
			if (j)
				result += ',';
			result += "{\"binding\":" + Quote(trigger.text) + ",\"reverse\":" +
				(trigger.reverse ? "true" : "false") + "}";
		}
		return result + "]}";
	});
}

std::string ModKey(std::wstring_view id, unsigned index, std::string_view phase, IDXGISwapChain *swapChain)
{
	if (phase != "press" && phase != "release" && phase != "tap")
		return Error("Expected tap, press or release.");
	std::unique_lock lock(gKeyFrameMutex, std::try_to_lock);
	if (!lock)
		return Error("The mod key configuration is busy.");
	const auto scope = DX12HuntingHotkeys::Instance().RemoteScope();
	const auto name = Bunny::IniDocumentText::ToLower(std::wstring(id));
	for (auto &binding : gKeyBindings) {
		if (Bunny::IniDocumentText::ToLower(binding.section) != name)
			continue;
		if (index >= binding.triggers.size())
			return Error("Unknown trigger index.");
		auto &trigger = binding.triggers[index];
		const bool releaseHeldKey = phase == "release" && trigger.injectedDown;
		if (!releaseHeldKey && migoto::InputBindingSuppressed(scope, binding.inputScope))
			return Error("The current input settings block this action.");
		if (phase == "tap" && trigger.injectedDown)
			return Error("Release this trigger before tapping it.");
		auto run = [swapChain](const std::wstring &list, bool post) {
			DX12CommandListExecutor::RunKeyCommandPhase(list, post, 0, swapChain);
		};
		if (phase != "release")
			Bindings::InjectBinding(binding, trigger, gKeyFrame, true, run);
		if (phase != "press")
			Bindings::InjectBinding(binding, trigger, gKeyFrame, false, run);
		return "{\"id\":" + Quote(binding.section) + ",\"active\":" +
			(binding.active ? "true" : "false") + ",\"cycle_index\":" + std::to_string(binding.cycle.index) + "}";
	}
	return Error("Unknown action ID. List active hotkeys first.");
}

std::string CommandLists(unsigned offset)
{
	SharedModLock lock;
	return MapPage(gCommandLists, offset, [](const Bunny::CommandListConfig &list) {
		return "{\"name\":" + Quote(list.section) + ",\"original_name\":" + Quote(list.originalSection) +
			",\"actions\":" + std::to_string(list.actions.size()) + "}";
	});
}

std::string CommandList(std::wstring_view name, unsigned offset)
{
	SharedModLock lock;
	const auto it = gCommandLists.find(std::wstring(name));
	if (it == gCommandLists.end())
		return Error("Unknown command list. List available names first.");
	const auto &list = it->second;
	return "{\"name\":" + Quote(list.section) + ",\"source\":" + Quote(list.sourcePath) +
		",\"actions\":" + Page(list.actions.size(), offset, [&](size_t i) {
			const auto &action = list.actions[i];
			return "{\"index\":" + std::to_string(i) + ",\"key\":" + Quote(action.key) +
				",\"value\":" + Quote(action.value) + ",\"line\":" + Quote(action.rawLine) + "}";
		}) + "}";
}

std::string ModResources(unsigned offset)
{
	SharedModLock lock;
	return MapPage(gModResources, offset, [](const Bunny::ResourceConfig &resource) {
		const auto it = gLoadedResources.find(resource.section);
		const auto *loaded = it != gLoadedResources.end() ? &it->second : nullptr;
		return "{\"name\":" + Quote(resource.section) + ",\"type\":" + Quote(resource.type) +
			",\"format\":" + Quote(resource.format) + ",\"stride\":" + std::to_string(resource.stride) +
			",\"resource\":" + Pointer(loaded ? loaded->resource : nullptr) +
			",\"bytes\":" + std::to_string(loaded ? loaded->byteWidth : resource.byteWidth) + "}";
	});
}

std::string CustomBuffer(std::wstring_view name, UINT64 offset, unsigned length)
{
	SharedModLock lock;
	const auto it = gLoadedResources.find(std::wstring(name));
	if (it == gLoadedResources.end() || !it->second.resource)
		return Error("The mod resource is not initialized.");
	const auto &resource = it->second;
	const auto desc = resource.resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset >= desc.Width || !length || length > 60 * 1024)
		return Error("Expected a buffer and a valid byte range.");
	const UINT64 size = (std::min)(desc.Width - offset, UINT64{length});
	const uint8_t *bytes = nullptr;
	size_t available = 0;
	if (!DX12TryGetBufferContent(resource.resource->GetGPUVirtualAddress() + offset, size, &bytes, &available) ||
		available < size)
		return Error("Current bytes are absent from the CPU content cache. Use a captured binding for GPU readback.");
	return "B" + std::string(reinterpret_cast<const char *>(bytes), static_cast<size_t>(size));
}

std::string Customs(unsigned offset)
{
	SharedModLock lock;
	std::vector<std::wstring_view> names;
	names.reserve(gModResources.size());
	for (const auto &[name, cfg] : gModResources)
		names.push_back(name);
	std::sort(names.begin(), names.end());
	const size_t total = names.size();
	size_t end = (std::min)(size_t{ offset }, total);
	std::string out = "{\"total\":" + std::to_string(total) + ",\"resources\":[";
	for (const size_t limit = (std::min)(total, end + 48); end < limit; ++end) {
		if (end != offset)
			out += ',';
		out += Quote(names[end]);
	}
	return out + "],\"next_offset\":" + std::to_string(end) + "}";
}

static bool ReadbackGpuBufferRange(ID3D12Resource *resource, UINT64 offset, UINT64 size, std::string &outBytes)
{
	outBytes.clear();
	if (!resource || !size)
		return false;
	ID3D12Resource *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	if (!rawRes)
		return false;
	D3D12_HEAP_PROPERTIES heapProps{};
	D3D12_HEAP_FLAGS heapFlags{};
	if (FAILED(rawRes->GetHeapProperties(&heapProps, &heapFlags)))
		return false;
	if (heapFlags & (D3D12_HEAP_FLAG_HARDWARE_PROTECTED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER))
		return false;

	// UPLOAD / READBACK heaps can be mapped directly without scheduling a GPU copy.
	if (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD || heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
		D3D12_RANGE readRange{ static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + size) };
		void *mapped = nullptr;
		if (SUCCEEDED(rawRes->Map(0, &readRange, &mapped)) && mapped) {
			outBytes.assign(static_cast<const char *>(mapped) + offset, static_cast<size_t>(size));
			D3D12_RANGE emptyRange{ 0, 0 };
			rawRes->Unmap(0, &emptyRange);
			return true;
		}
	}

	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (FAILED(rawRes->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return false;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
	queue.Attach(DX12CommandQueueState::Acquire());
	if (!queue)
		return false;
	ID3D12CommandQueue *rawQueue = static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(queue.Get()));
	if (!rawQueue)
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> qDevice;
	if (FAILED(rawQueue->GetDevice(IID_PPV_ARGS(&qDevice))) ||
		static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(qDevice.Get())) != device.Get())
		return false;

	D3D12_HEAP_PROPERTIES rbHeap{};
	rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = size;
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<ID3D12Resource> readback;
	if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) || !readback)
		return false;

	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
	Microsoft::WRL::ComPtr<ID3D12Fence> fence;
	if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
		FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
		FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
		return false;

	// Default-heap buffers decay to COMMON at ExecuteCommandLists boundaries
	// and implicitly promote to COPY_SOURCE for CopyBufferRegion.
	list->CopyBufferRegion(readback.Get(), 0, rawRes, offset, size);
	if (FAILED(list->Close()))
		return false;

	HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!ev)
		return false;
	bool signaled = false;
	{
		DX12InternalReplayScope replay;
		DX12UploadChannelWaitOnQueue(rawQueue);
		ID3D12CommandList *lists[1] = { list.Get() };
		rawQueue->ExecuteCommandLists(1, lists);
		signaled = SUCCEEDED(rawQueue->Signal(fence.Get(), 1));
	}
	bool ok = false;
	if (signaled && (fence->GetCompletedValue() >= 1 ||
			(SUCCEEDED(fence->SetEventOnCompletion(1, ev)) && WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0))) {
		D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(size) };
		void *mapped = nullptr;
		if (SUCCEEDED(readback->Map(0, &readRange, &mapped)) && mapped) {
			outBytes.assign(static_cast<const char *>(mapped), static_cast<size_t>(size));
			D3D12_RANGE emptyRange{ 0, 0 };
			readback->Unmap(0, &emptyRange);
			ok = true;
		}
	}
	CloseHandle(ev);
	return ok;
}

std::string Custom(std::wstring_view name, UINT64 offset, unsigned length)
{
	auto protocolError = [](std::string_view code, std::string_view message) {
		return "{\"error_code\":" + Quote(code) + ",\"error\":" + Quote(message) + "}";
	};
	Microsoft::WRL::ComPtr<ID3D12Resource> retainedResource;
	UINT64 size = 0;
	{
		SharedModLock lock;
		const auto declaredIt = std::find_if(gModResources.begin(), gModResources.end(),
			[&](const auto &entry) { return _wcsicmp(entry.first.c_str(), std::wstring(name).c_str()) == 0; });
		if (declaredIt == gModResources.end())
			return protocolError("CUSTOM_RESOURCE_NOT_FOUND", "No loaded Resource section has this name.");
		const auto loadedIt = gLoadedResources.find(declaredIt->first);
		ID3D12Resource *liveBuffer = nullptr;
		bool preferGpuReadback = false;
		if (loadedIt != gLoadedResources.end()) {
			const auto &resource = loadedIt->second;
			if (resource.uavResource) {
				liveBuffer = resource.uavResource;
				preferGpuReadback = true;
			} else if (resource.soBuffer) {
				liveBuffer = resource.soBuffer;
				preferGpuReadback = true;
			} else if (resource.resource) {
				liveBuffer = resource.resource;
			} else if (resource.srvResource) {
				liveBuffer = resource.srvResource;
			}
		}
		if (!liveBuffer)
			return protocolError("CUSTOM_RESOURCE_UNINITIALIZED", "Resource declaration has no initialized instance.");
		const auto desc = liveBuffer->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			return protocolError("CUSTOM_RESOURCE_NOT_BUFFER", "Live resource is not a D3D12 buffer.");
		if (offset >= desc.Width || !length || length > 60 * 1024)
			return protocolError("CUSTOM_RANGE_INVALID", "Expected a valid buffer byte range.");
		size = (std::min)(desc.Width - offset, UINT64{ length });
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
			preferGpuReadback = true;
		const uint8_t *bytes = nullptr;
		size_t available = 0;
		if (!preferGpuReadback &&
			DX12TryGetBufferContent(liveBuffer->GetGPUVirtualAddress() + offset, size, &bytes, &available) &&
			available >= size) {
			return "B" + std::string(reinterpret_cast<const char *>(bytes), static_cast<size_t>(size));
		}
		retainedResource = liveBuffer;
	}
	// Fallback: GPU staging readback for default-heap / UAV buffers absent from CPU cache.
	std::string gpuBytes;
	if (ReadbackGpuBufferRange(retainedResource.Get(), offset, size, gpuBytes))
		return "B" + gpuBytes;
	return protocolError("CUSTOM_RESOURCE_CPU_UNAVAILABLE",
		"Current bytes are absent from the CPU content cache and GPU staging readback failed.");
}
}

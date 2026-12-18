#include "DX12ModRuntimeInternal.h"
#include "Runtime/DX12Mcp.h"
#include "Config/DX12HuntingHotkeys.h"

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

std::string Custom(std::wstring_view name, UINT64 offset, unsigned length)
{
	SharedModLock lock;
	auto protocolError = [](std::string_view code, std::string_view message) {
		return "{\"error_code\":" + Quote(code) + ",\"error\":" + Quote(message) + "}";
	};
	const auto declaredIt = std::find_if(gModResources.begin(), gModResources.end(),
		[&](const auto &entry) { return _wcsicmp(entry.first.c_str(), std::wstring(name).c_str()) == 0; });
	if (declaredIt == gModResources.end())
		return protocolError("CUSTOM_RESOURCE_NOT_FOUND", "No loaded Resource section has this name.");
	const auto loadedIt = gLoadedResources.find(declaredIt->first);
	if (loadedIt == gLoadedResources.end() || !loadedIt->second.resource)
		return protocolError("CUSTOM_RESOURCE_UNINITIALIZED", "Resource declaration has no initialized instance.");
	const auto &resource = loadedIt->second;
	const auto desc = resource.resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return protocolError("CUSTOM_RESOURCE_NOT_BUFFER", "Live resource is not a D3D12 buffer.");
	if (offset >= desc.Width || !length || length > 60 * 1024)
		return protocolError("CUSTOM_RANGE_INVALID", "Expected a valid buffer byte range.");
	const UINT64 size = (std::min)(desc.Width - offset, UINT64{ length });
	const uint8_t *bytes = nullptr;
	size_t available = 0;
	if (!DX12TryGetBufferContent(resource.resource->GetGPUVirtualAddress() + offset, size, &bytes, &available) ||
		available < size)
		return protocolError("CUSTOM_RESOURCE_CPU_UNAVAILABLE",
			"Current bytes are absent from the CPU content cache; use LIVE_ARM for GPU readback.");
	return "B" + std::string(reinterpret_cast<const char *>(bytes), static_cast<size_t>(size));
}
}

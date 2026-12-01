#include "../Core/CommandState/DX12AnalysisOptions.h"
#include <atomic>
#include <mutex>
#include <utility>

namespace DX12AnalysisOptions {
namespace {
std::mutex selectionMutex;
std::uint64_t activeSession = 0;
// No explicit persistent mask. The capture uses the settings sampled at its start.
constexpr unsigned InheritSettings = ~0u;
std::atomic<unsigned> persistent = InheritSettings;
Selection recording;
}

unsigned Selection::Options(std::uint64_t draw, std::uint64_t dispatch) const
{
	const auto &calls = masks[dispatch != 0];
	const auto found = calls.find(dispatch ? dispatch : draw);
	return found == calls.end() ? settings.options : found->second;
}

void Reset(std::uint64_t session, CaptureSettings settings)
{
	std::lock_guard lock(selectionMutex);
	recording = {};
	recording.settings = settings;
	persistent.store(InheritSettings, std::memory_order_relaxed);
	activeSession = session;
}

void EndCapture()
{
	std::lock_guard lock(selectionMutex);
	activeSession = 0;
}

Selection Snapshot()
{
	std::lock_guard lock(selectionMutex);
	return recording;
}

Call::Call() : parent(std::exchange(current, this)) {}

Call::~Call()
{
	current = parent;
	// Calls inheriting the capture settings need neither an entry nor the selection lock.
	if (!id || (!oneShot && persistent.load(std::memory_order_relaxed) == InheritSettings))
		return;
	std::lock_guard lock(selectionMutex);
	const auto mask = oneShot.value_or(persistent.load(std::memory_order_relaxed));
	if (activeSession == session && mask != InheritSettings && mask != recording.settings.options)
		recording.masks[dispatch].emplace(id, mask);
}

void Call::Bind(std::uint64_t session, std::uint64_t id, bool dispatch)
{
	if (current) {
		current->session = session;
		current->id = id;
		current->dispatch = dispatch;
	}
}

void Call::Trigger(unsigned options)
{
	if (!current || !current->id)
		return;
	if (options & Persist) {
		std::lock_guard lock(selectionMutex);
		if (activeSession == current->session) {
			const auto mask = options & ~Persist;
			persistent.store(mask == recording.settings.options ? InheritSettings : mask, std::memory_order_relaxed);
		}
	} else {
		current->oneShot = current->oneShot.value_or(0) | options;
	}
}
} // namespace DX12AnalysisOptions

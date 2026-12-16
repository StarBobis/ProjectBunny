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
std::atomic<unsigned> activeDefaultOptions = 0;
std::atomic<bool> captureActiveFast = false;
Selection recording;
}

unsigned Selection::Options(std::uint64_t draw, std::uint64_t dispatch) const
{
	const auto &calls = masks[dispatch != 0];
	const auto found = calls.find(dispatch ? dispatch : draw);
	return found == calls.end() ? settings.options : found->second;
}

bool Selection::AnyHasFlag(unsigned flag) const
{
	if (settings.options & flag)
		return true;
	for (const auto &map : masks) {
		for (const auto &[id, mask] : map) {
			if (mask & flag)
				return true;
		}
	}
	return false;
}

void Reset(std::uint64_t session, CaptureSettings settings)
{
	std::lock_guard lock(selectionMutex);
	recording = {};
	recording.settings = settings;
	persistent.store(InheritSettings, std::memory_order_relaxed);
	activeDefaultOptions.store(session ? settings.options : 0u, std::memory_order_release);
	captureActiveFast.store(session != 0, std::memory_order_release);
	activeSession = session;
}

void EndCapture()
{
	std::lock_guard lock(selectionMutex);
	activeSession = 0;
	captureActiveFast.store(false, std::memory_order_release);
	activeDefaultOptions.store(0u, std::memory_order_release);
}

Selection Snapshot()
{
	std::lock_guard lock(selectionMutex);
	return recording;
}

unsigned ActiveOptionsFast()
{
	if (!captureActiveFast.load(std::memory_order_acquire))
		return 0u;
	const unsigned p = persistent.load(std::memory_order_acquire);
	return p == InheritSettings ? activeDefaultOptions.load(std::memory_order_acquire) : p;
}

unsigned CurrentCallOptionsFast()
{
	if (const auto oneShot = Call::CurrentOneShot())
		return *oneShot;
	return ActiveOptionsFast();
}

Call::Call() : parent(std::exchange(current, this)) {}

Call::~Call()
{
	current = parent;
	if (!id)
		return;
	// Use the same option sample for fast rejection and recording this call.
	const unsigned mask = oneShot ? *oneShot : persistent.load(std::memory_order_relaxed);
	if (mask == InheritSettings)
		return;
	std::lock_guard lock(selectionMutex);
	if (activeSession == session && mask != recording.settings.options)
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
			persistent.store(mask == recording.settings.options ? InheritSettings : mask, std::memory_order_release);
		}
	} else {
		current->oneShot = current->oneShot.value_or(0) | options;
	}
}

std::optional<unsigned> Call::CurrentOneShot()
{
	return current ? current->oneShot : std::nullopt;
}
} // namespace DX12AnalysisOptions

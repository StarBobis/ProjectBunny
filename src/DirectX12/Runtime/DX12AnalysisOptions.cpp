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
std::atomic<bool> pendingOneShotValid = false;
std::atomic<unsigned> pendingOneShot = 0;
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
	pendingOneShotValid.store(false, std::memory_order_relaxed);
	pendingOneShot.store(0u, std::memory_order_relaxed);
	activeDefaultOptions.store(session ? settings.options : 0u, std::memory_order_release);
	captureActiveFast.store(session != 0, std::memory_order_release);
	activeSession = session;
}

void EndCapture()
{
	std::lock_guard lock(selectionMutex);
	activeSession = 0;
	captureActiveFast.store(false, std::memory_order_release);
	pendingOneShotValid.store(false, std::memory_order_release);
	pendingOneShot.store(0u, std::memory_order_release);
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
	if (captureActiveFast.load(std::memory_order_acquire) &&
		pendingOneShotValid.load(std::memory_order_acquire)) {
		return pendingOneShot.load(std::memory_order_acquire);
	}
	return ActiveOptionsFast();
}

Call::Call() : parent(std::exchange(current, this))
{
	if (!parent && pendingOneShotValid.load(std::memory_order_acquire)) {
		std::lock_guard lock(selectionMutex);
		if (activeSession && pendingOneShotValid.exchange(false, std::memory_order_acq_rel))
			oneShot = pendingOneShot.exchange(0u, std::memory_order_acq_rel);
	}
}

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
	if (!captureActiveFast.load(std::memory_order_acquire))
		return;
	if (options & Persist) {
		std::lock_guard lock(selectionMutex);
		if (!activeSession || (current && current->session && activeSession != current->session))
			return;
		const auto mask = options & ~Persist;
		persistent.store(mask == recording.settings.options ? InheritSettings : mask, std::memory_order_release);
		return;
	}
	if (current) {
		if (current->session) {
			std::lock_guard lock(selectionMutex);
			if (activeSession != current->session)
				return;
		}
		current->oneShot = current->oneShot.value_or(0) | options;
		return;
	}
	// Triggered outside a Draw/Dispatch (e.g. [Present], [Constants], [Clear*], [Key*]):
	// stage as a pending one-shot consumed by the next Draw/Dispatch/ExecuteIndirect (DX11 parity).
	std::lock_guard lock(selectionMutex);
	if (!activeSession)
		return;
	const unsigned merged = pendingOneShotValid.load(std::memory_order_relaxed)
		? (pendingOneShot.load(std::memory_order_relaxed) | options)
		: options;
	pendingOneShot.store(merged, std::memory_order_relaxed);
	pendingOneShotValid.store(true, std::memory_order_release);
}

std::optional<unsigned> Call::CurrentOneShot()
{
	for (const Call *c = current; c; c = c->parent) {
		if (c->oneShot)
			return c->oneShot;
	}
	return std::nullopt;
}
} // namespace DX12AnalysisOptions

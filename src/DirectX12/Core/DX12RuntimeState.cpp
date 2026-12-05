#include "DX12RuntimeState.h"
#include "Diag/DX12Diag.h"
#include "ExpressionFunctions.h"
#include "FrameRate.h"
#include "MigotoCommandVmUtils.hpp"

namespace {
const uint64_t launchTicks = migoto::GetSystemTicks();
uint64_t previousTicks = launchTicks;
UINT64 lastPresentedRenderSubmission = 0;
FPSCounter frameRate;
std::mutex frameTimingMutex;
}

uint64_t DX12RuntimeState::BeginPresent(uint64_t ticks)
{
	std::lock_guard lock(frameTimingMutex);
	const auto frame = static_cast<uint32_t>(GetPresentCount());
	frameRate.Update(ticks);
	SeedExpressionRandom(frame, static_cast<uint32_t>(ticks));
	MigotoCommandVmUtils::frameTiming.store({
		migoto::SecondsBetween(launchTicks, ticks), migoto::SecondsBetween(previousTicks, ticks),
		frameRate.GetFPS(), static_cast<float>(frame)}, std::memory_order_release);
	previousTicks = ticks;
	return ticks;
}

LONG DX12RuntimeState::IncrementPresentCount(uint64_t ticks, UINT64 renderedSubmissionAtEntry)
{
	std::lock_guard lock(frameTimingMutex);
	const auto frame = static_cast<uint32_t>(presentCount.load(std::memory_order_relaxed)) + 1u;
	auto sample = MigotoCommandVmUtils::frameTiming.load(std::memory_order_relaxed);
	sample.frameNumber = static_cast<float>(frame);
	SeedExpressionRandom(frame, static_cast<uint32_t>(ticks));
	MigotoCommandVmUtils::frameTiming.store(sample, std::memory_order_release);
	// Synthetic or compute-only Presents can land between graphics producers
	// and their consumers. Only a newer graphics submission ends a render epoch.
	if (renderedSubmissionAtEntry > lastPresentedRenderSubmission) {
		lastPresentedRenderSubmission = renderedSubmissionAtEntry;
		const auto rendered = static_cast<uint32_t>(renderedFrameCount.load(std::memory_order_relaxed)) + 1u;
		renderedFrameCount.store(static_cast<LONG>(rendered), std::memory_order_release);
	}
	// Draw workers that claim the next frame must see its sample and seed.
	presentCount.store(static_cast<LONG>(frame), std::memory_order_release);
	return static_cast<LONG>(frame);
}

DX12RuntimeState::RenderedRecordingSnapshot DX12RuntimeState::SnapshotRenderedRecording()
{
	std::lock_guard lock(frameTimingMutex);
	return {
		renderedRecordingClock.load(std::memory_order_acquire),
		renderedSubmission.load(std::memory_order_acquire),
		renderedFrameCount.load(std::memory_order_acquire),
		lastPresentedRenderSubmission};
}

void DX12RuntimeState::RestoreRenderedRecording(const RenderedRecordingSnapshot &snapshot)
{
	std::lock_guard lock(frameTimingMutex);
	renderedSubmission.store(snapshot.submission, std::memory_order_release);
	renderedFrameCount.store(snapshot.frameCount, std::memory_order_release);
	lastPresentedRenderSubmission = snapshot.lastPresented;
	renderedRecordingClock.store(snapshot.clock, std::memory_order_release);
}

// Runtime mode transitions are logged through the unified diagnostics facade,
// which cannot be included from DX12RuntimeState.h (the diagnostics header
// itself depends on the runtime state), so this one definition lives out of
// line. In non-TIMING builds the log call compiles to nothing.

void DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode mode)
{
	const LONG value = mode == DX12RuntimeMode::Hunting ?
		static_cast<LONG>(DX12RuntimeMode::Hunting) :
		static_cast<LONG>(DX12RuntimeMode::Mod);
	const LONG old = runtimeMode.exchange(value);
	if (old != value) {
		DX12_LOG("DX12RuntimeMode",
			"\"mode\":\"%s\"",
			mode == DX12RuntimeMode::Hunting ? "Hunting" : "Mod");
	}
}

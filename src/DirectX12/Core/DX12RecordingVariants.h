#pragma once

#include <atomic>
#include <cstdint>

namespace DX12RecordingVariants
{
enum class Option : unsigned {
	PreparedVariables = 1,
	NativeBindings = 2,
	BarrierUnwrap = 4,
	ModVariant = 8,
	BarrierBatchProbe = 16,
	WrapperPointerCache = 32,
	RepeatRecordingWork = 64,
	InterpretComputeActions = 128,
	ReinsertBufferState = 256,
	InterpretGroupedConditions = 512,
	LookupBarrierResources = 1024,
};

inline constexpr unsigned modVisibleMask = 15;
inline constexpr unsigned allowedMask = 2047;
inline std::atomic<uint64_t> state{0};

inline uint64_t State() { return state.load(std::memory_order_acquire); }
inline unsigned Mask() { return static_cast<unsigned>(State()) & allowedMask; }
inline unsigned ModVisibleMask() { return Mask() & modVisibleMask; }
inline bool Enabled(Option option) { return (Mask() & static_cast<unsigned>(option)) != 0; }

inline bool UseBarrierBatchProbe(unsigned mask)
{
	return (mask & (static_cast<unsigned>(Option::BarrierUnwrap) |
		static_cast<unsigned>(Option::BarrierBatchProbe))) != 0;
}

inline bool UseWrapperPointerCache(unsigned mask)
{
	return (mask & (static_cast<unsigned>(Option::BarrierUnwrap) |
		static_cast<unsigned>(Option::WrapperPointerCache))) != 0;
}

inline void Set(unsigned mask)
{
	uint64_t current = state.load(std::memory_order_relaxed);
	uint64_t next;
	do {
		next = ((current & ~uint64_t{allowedMask}) + allowedMask + 1) | (mask & allowedMask);
	} while (!state.compare_exchange_weak(current, next, std::memory_order_release, std::memory_order_relaxed));
}
}

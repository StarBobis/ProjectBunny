#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

// The recording side only increments. Present, key commands and constants
// read the process totals much less frequently. Give each writer one stable
// cache line for the DLL lifetime, including after that thread exits. The
// fallback keeps working even with more than LaneCount distinct writers.
// Counters retain the original unsigned 32-bit wrap and relaxed visibility.
template<std::uint32_t LaneCount>
class DX12RecordingCounters
{
	static_assert(LaneCount > 0 && LaneCount < UINT32_MAX);
public:
	enum Diagnostic : unsigned {
		DirectBatches, DerivedBatches, ScopedAttempts, ScopedSuccess, LegacyOrdered, IndependentHits,
		IndependentStores, MetricCount
	};
	using Metrics = std::array<std::uint64_t, MetricCount>;

private:
	struct alignas(64) Lane
	{
		std::atomic<std::uint32_t> draw{0};
		std::atomic<std::uint32_t> dispatch{0};
		std::array<std::atomic<std::uint64_t>, MetricCount> metrics{};
	};

	static_assert(sizeof(Lane) == 64);
	inline static constinit std::array<Lane, LaneCount> lanes{};
	inline static constinit Lane overflow{};
	inline static constinit std::atomic<std::uint32_t> used{0};
	inline static thread_local constinit Lane *local = nullptr;

	static Lane *Claim() noexcept
	{
		auto index = used.load(std::memory_order_relaxed);
		while (index < LaneCount) {
			if (used.compare_exchange_weak(index, index + 1, std::memory_order_relaxed))
				return &lanes[index];
		}
		return &overflow;
	}

	static Lane *Writer() noexcept
	{
		if (!local) [[unlikely]]
			local = Claim();
		return local;
	}

	template<class T>
	static void Count(Lane *slot, std::atomic<T> &counter) noexcept
	{
		if (slot == &overflow) [[unlikely]] {
			counter.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		// No callbacks or shared writers between these two operations.
		counter.store(counter.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
	}

public:
	static void Draw() noexcept { auto *s = Writer(); Count(s, s->draw); }
	static void Dispatch() noexcept { auto *s = Writer(); Count(s, s->dispatch); }
	template<Diagnostic Id>
	static void Mark() noexcept
	{
		static_assert(Id < MetricCount);
		auto *s = Writer();
		Count(s, s->metrics[Id]);
	}

	// Only diagnostic readers synchronize. A reset advances the sample
	// boundary without writing to any live writer's counter.
	static Metrics ReadMetrics(bool reset)
	{
		static std::mutex readers;
		static Metrics baseline{};
		std::lock_guard guard(readers);
		Metrics totals{};
		const auto end = used.load(std::memory_order_relaxed);
		for (std::uint32_t i = 0; i <= end; ++i) {
			const auto &source = (i == end) ? overflow : lanes[i];
			for (unsigned j = 0; j < MetricCount; ++j)
				totals[j] += source.metrics[j].load(std::memory_order_relaxed);
		}
		Metrics result{};
		for (unsigned j = 0; j < MetricCount; ++j)
			result[j] = totals[j] - baseline[j];
		if (reset)
			baseline = totals;
		return result;
	}

	struct Totals
	{
		std::uint32_t draw = 0;
		std::uint32_t dispatch = 0;
	};

	static Totals Read() noexcept
	{
		const auto end = used.load(std::memory_order_relaxed);
		Totals totals{};
		for (std::uint32_t i = 0; i < end; ++i) {
			totals.draw += lanes[i].draw.load(std::memory_order_relaxed);
			totals.dispatch += lanes[i].dispatch.load(std::memory_order_relaxed);
		}
		if (end == LaneCount) {
			totals.draw += overflow.draw.load(std::memory_order_relaxed);
			totals.dispatch += overflow.dispatch.load(std::memory_order_relaxed);
		}
		return totals;
	}
};

using DX12GlobalRecordingCounters = DX12RecordingCounters<128>;

// CPU only. Check disjoint writers, thread exit, shared overflow and concurrent diagnostic resets.
#include "../Core/CommandState/DX12RecordingCounters.h"
#include <array>
#include <latch>
#include <thread>
#include <vector>

template<unsigned Lines>
static bool CheckCounters()
{
	using C = DX12RecordingCounters<Lines>;
	constexpr unsigned workers = 8, passes = 3, steps = 24000;
	typename C::Metrics consumed{};
	auto collect = [&] {
		const auto sample = C::ReadMetrics(true);
		for (unsigned i = 0; i < C::MetricCount; ++i)
			consumed[i] += sample[i];
	};
	for (unsigned pass = 1; pass <= passes; ++pass) {
		std::latch start(workers + 1);
		std::atomic<unsigned> done{0};
		std::vector<std::jthread> pool;
		for (unsigned i = 0; i < workers; ++i) {
			pool.emplace_back([&] {
				start.arrive_and_wait();
				for (unsigned j = 0; j < steps; ++j) {
					C::Draw();
					C::template Mark<C::IndependentHits>();
					if (j % 3 == 0) {
						C::Dispatch();
						C::template Mark<C::DirectBatches>();
						C::template Mark<C::DerivedBatches>();
						C::template Mark<C::ScopedAttempts>();
						C::template Mark<C::ScopedSuccess>();
						C::template Mark<C::LegacyOrdered>();
						C::template Mark<C::IndependentStores>();
					}
				}
				done.fetch_add(1, std::memory_order_release);
			});
		}
		auto previous = C::Read();
		start.arrive_and_wait();
		while (done.load(std::memory_order_acquire) != workers) {
			const auto now = C::Read();
			if (now.draw < previous.draw || now.dispatch < previous.dispatch)
				return false;
			previous = now;
			collect();
			std::this_thread::yield();
		}
		pool.clear();
		const auto tail = C::ReadMetrics(false);
		if (tail != C::ReadMetrics(false))
			return false;
		collect();
		const auto total = C::Read();
		const auto expected = pass * workers * steps;
		if (total.draw != expected || total.dispatch != expected / 3)
			return false;
		for (unsigned i = 0; i < C::MetricCount; ++i) {
			if (consumed[i] != (i == C::IndependentHits ? expected : expected / 3))
				return false;
		}
	}
	return C::ReadMetrics(false) == typename C::Metrics{};
}

int main()
{
	return CheckCounters<128>() && CheckCounters<2>() ? 0 : 1;
}

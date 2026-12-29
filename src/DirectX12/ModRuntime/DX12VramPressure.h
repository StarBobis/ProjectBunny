#pragma once

#include <cstdint>

struct DX12VramPressure {
	uint64_t bytesToFree = 0;
	bool critical = false;
	bool ampleHeadroom = false;

	bool NeedsMoreBytes(uint64_t evictedBytes, uint64_t softCapExcess) const noexcept
	{
		return evictedBytes < bytesToFree || evictedBytes < softCapExcess;
	}
};

// Keep the query throttle separate from the last good diagnostic counters.
// A failed query uses its interval but contributes no memory pressure.
class DX12VramPressureCache {
	static constexpr uint64_t QueryIntervalMs = 5000;
	uint64_t queryTickMs = 0;
	bool queried = false;
	DX12VramPressure pressure;

public:
	bool QueryDue(uint64_t now) const noexcept
	{
		return !queried || now < queryTickMs || now - queryTickMs >= QueryIntervalMs;
	}

	void Record(uint64_t now, bool success, uint64_t usage, uint64_t budget) noexcept
	{
		queried = true;
		queryTickMs = now;
		pressure = {};
		if (!success || !budget)
			return;
		pressure.ampleHeadroom = usage < (budget * 70 / 100);
		const uint64_t target = budget * 78 / 100;
		if (usage >= target) {
			// Equality triggers pressure too. Stop after the first positive-size eviction.
			pressure.bytesToFree = usage == target ? 1 : usage - target;
			pressure.critical = usage >= budget * 86 / 100;
		}
	}

	DX12VramPressure Read(uint64_t now) const noexcept
	{
		return QueryDue(now) ? DX12VramPressure{} : pressure;
	}
};

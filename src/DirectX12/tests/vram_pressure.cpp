#include "../ModRuntime/DX12VramPressure.h"

#include <cstdio>
#include <cstdlib>

static void Check(bool condition, const char *message)
{
	if (!condition) {
		std::fprintf(stderr, "%s\n", message);
		std::exit(1);
	}
}

int main()
{
	constexpr uint64_t budget = 128ull << 20;
	constexpr uint64_t ampleLimit = budget * 70 / 100;
	constexpr uint64_t target = budget * 78 / 100;
	constexpr uint64_t critical = budget * 86 / 100;
	DX12VramPressureCache cache;
	Check(cache.QueryDue(0), "no initial query");
	cache.Record(0, true, ampleLimit - 1, budget);
	Check(cache.Read(0).ampleHeadroom && !cache.Read(0).NeedsMoreBytes(0, 0), "ample headroom below 70%");
	cache.Record(0, true, ampleLimit, budget);
	Check(!cache.Read(0).ampleHeadroom && !cache.Read(0).NeedsMoreBytes(0, 0), "moderate band at 70%");
	cache.Record(0, true, target - 1, budget);
	Check(!cache.Read(0).ampleHeadroom && !cache.Read(0).NeedsMoreBytes(0, 0), "pressure below 78%");
	for (uint64_t usage = target; usage <= target + 1; ++usage) {
		cache.Record(100, true, usage, budget);
		const auto p = cache.Read(100);
		Check(!p.critical && p.NeedsMoreBytes(0, 0) && !p.NeedsMoreBytes(1, 0), "unbounded 78% target");
		Check(p.NeedsMoreBytes(1, 2) && !p.NeedsMoreBytes(2, 2), "soft cap ignored");
	}
	cache.Record(100, true, critical - 1, budget);
	Check(!cache.Read(100).critical, "premature critical pressure");
	cache.Record(100, true, critical, budget);
	Check(cache.Read(100).critical && cache.Read(100).bytesToFree == critical - target, "86% target");

	// A missed write lock leaves the sample usable only until its deadline.
	// A missed read lock at the deadline leaves a retry due.
	Check(!cache.QueryDue(5099) && cache.Read(5099).critical, "fresh sample lost");
	Check(cache.QueryDue(5100) && !cache.Read(5100).bytesToFree, "expired sample reused");
	Check(cache.QueryDue(99) && !cache.Read(99).critical, "clock rollback");
	cache.Record(5100, false, critical, budget);
	const auto failed = cache.Read(5101);
	Check(!failed.ampleHeadroom && !failed.critical && !failed.NeedsMoreBytes(0, 0) && failed.NeedsMoreBytes(0, 1), "failed refresh");
	Check(!cache.QueryDue(10099) && cache.QueryDue(10100), "failed query throttle");
	cache.Record(10100, true, critical, 0);
	Check(!cache.Read(10101).bytesToFree, "zero budget accepted");
	cache.Record(15100, true, critical, budget);
	Check(cache.Read(15100).critical, "pressure did not recover");
	cache = {}; // An eviction forces a fresh query at the next scan.
	Check(cache.QueryDue(15101) && !cache.Read(15101).bytesToFree, "consumed sample reused");
	return 0;
}

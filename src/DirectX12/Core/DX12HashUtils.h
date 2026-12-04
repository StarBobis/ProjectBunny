#pragma once

#include <cstdint>

constexpr uint64_t HashCombine64(uint64_t hash, uint64_t value)
{
	return hash ^ (value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2));
}

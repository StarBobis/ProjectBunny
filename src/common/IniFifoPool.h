#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace migoto {

struct FifoPoolSelection {
	std::size_t index;
	std::uint32_t key;
	bool claimed;
};

// A FIFO UID is the complete IEEE-754 representation, including signed zero and NaN payloads.
template<class Find>
std::optional<FifoPoolSelection> SelectFifoPoolSlot(float id, std::size_t size, std::size_t &lastReplacement,
	bool allocateMissing, Find find)
{
	static_assert(sizeof(id) == sizeof(std::uint32_t));
	std::uint32_t key;
	std::memcpy(&key, &id, sizeof(key));
	std::size_t index;
	if (find(key, index))
		return FifoPoolSelection{index, key, false};
	if (!size || !allocateMissing)
		return {};
	lastReplacement = (lastReplacement + 1) % size;
	return FifoPoolSelection{lastReplacement, key, true};
}

}

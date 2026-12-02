#pragma once

#include <cmath>
#include <cstddef>
#include <optional>

namespace migoto {

inline std::optional<std::size_t> RingPoolSlot(float id, std::size_t size)
{
	if (!size || !std::isfinite(id))
		return {};
	const double count = static_cast<double>(size);
	const double wrapped = std::fmod(std::trunc(static_cast<double>(id)), count);
	return static_cast<std::size_t>(wrapped < 0 ? wrapped + count : wrapped);
}

}

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace migoto {

struct BufferRegion {
	std::uint32_t offset;
	std::uint32_t length;

	constexpr std::uint32_t ClippedCopyLength(std::uint64_t sourceBytes, std::uint64_t destinationBytes) const
	{
		if (offset >= sourceBytes)
			return 0;
		return static_cast<std::uint32_t>((std::min)({std::uint64_t{length}, sourceBytes - offset, destinationBytes}));
	}
};

inline std::optional<BufferRegion> ReadBufferRegion(double offset, double length)
{
	if (!std::isfinite(offset) || offset < 0 || offset > UINT32_MAX ||
		!std::isfinite(length) || length < 1 || length > UINT32_MAX)
		return {};
	return BufferRegion{static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(length)};
}

} // namespace migoto

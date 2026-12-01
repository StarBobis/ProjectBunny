#pragma once

#include <cmath>
#include <cstdint>
#include <optional>

namespace migoto {

// Store addresses floats in the backing buffer, independently of its view.
inline std::optional<uint64_t> StoreByteOffset(double index)
{
	if (!std::isfinite(index) || index < 0 || index > UINT32_MAX)
		return {};
	return static_cast<uint64_t>(index) * sizeof(float);
}

} // namespace migoto

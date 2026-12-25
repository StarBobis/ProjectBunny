#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace migoto {

// Validates that [data, data + size) is a raw DXBC container (used by both FXC
// SM4/5 DXBC and DXC SM6 DXIL). Rejects foreign fork shader-cache wrappers
// (e.g. leading 24-byte metadata headers before the DXBC magic) and truncated
// or corrupt cache files so the runtime cleanly recompiles from HLSL source.
inline bool IsValidDxbcContainer(const void *data, size_t size) noexcept
{
	if (!data || size < 32 || size > 0xffffffffu)
		return false;

	const auto *bytes = static_cast<const uint8_t *>(data);
	if (bytes[0] != 'D' || bytes[1] != 'X' || bytes[2] != 'B' || bytes[3] != 'C')
		return false;

	uint32_t declaredSize = 0;
	uint32_t chunkCount = 0;
	std::memcpy(&declaredSize, bytes + 24, sizeof(declaredSize));
	std::memcpy(&chunkCount, bytes + 28, sizeof(chunkCount));

	if (declaredSize != static_cast<uint32_t>(size))
		return false;

	const size_t maxChunks = (size - 32) / sizeof(uint32_t);
	if (chunkCount > maxChunks)
		return false;

	const size_t tableEnd = 32 + static_cast<size_t>(chunkCount) * sizeof(uint32_t);
	for (uint32_t i = 0; i < chunkCount; ++i) {
		uint32_t chunkOffset = 0;
		std::memcpy(&chunkOffset, bytes + 32 + static_cast<size_t>(i) * sizeof(uint32_t), sizeof(chunkOffset));
		if (chunkOffset < tableEnd || static_cast<size_t>(chunkOffset) + 8 > size)
			return false;
		uint32_t chunkSize = 0;
		std::memcpy(&chunkSize, bytes + chunkOffset + 4, sizeof(chunkSize));
		if (static_cast<size_t>(chunkSize) > size - (static_cast<size_t>(chunkOffset) + 8))
			return false;
	}

	return true;
}

} // namespace migoto

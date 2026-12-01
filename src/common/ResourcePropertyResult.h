#pragma once

#include <cstdint>

namespace ResourcePropertyResult {
	constexpr float UNKNOWN             = -1.0f;
	constexpr float RESOURCE_NOT_FOUND  = -2.0f;
	constexpr float NOT_A_BUFFER        = -3.0f;
	constexpr float NOT_A_TEXTURE       = -4.0f;

	constexpr float BufferSize(std::uint64_t bytes)
	{
		return bytes ? static_cast<float>(bytes) : UNKNOWN;
	}
}

namespace migoto {
enum class ResourceProperty { Width, Height, ArraySize, MipLevels, Format, ByteSize };
}

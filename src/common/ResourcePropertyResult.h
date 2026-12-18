#pragma once

#include <cstdint>
#include "DxgiFormatSize.h"

namespace ResourcePropertyResult {
	constexpr float UNKNOWN             = -1.0f;
	constexpr float RESOURCE_NOT_FOUND  = -2.0f;
	constexpr float NOT_A_BUFFER        = -3.0f;
	constexpr float NOT_A_TEXTURE       = -4.0f;

	constexpr unsigned ConstantBufferStride = 16;

	constexpr std::uint32_t DeclaredStride(std::uint32_t stride, DXGI_FORMAT format)
	{
		if (stride != UINT32_MAX || format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_FORCE_UINT)
			return stride;
		return migoto::DxgiFormatSize(format);
	}

	constexpr float BufferSize(std::uint64_t bytes)
	{
		return bytes ? static_cast<float>(bytes) : UNKNOWN;
	}
}

namespace migoto {
enum class BoundView { Srv, Cbv, Uav };
enum class ResourceProperty {
	Width, Height, ArraySize, MipLevels, Format, ByteSize, Stride, Offset, MatchFormat,
	BindFlags, SourceStride, Identity
};
enum class ShaderReflectionProperty {
	CbMask, CbType, CbSize, CbFirstSlot, CbLastSlot, CbSlotCount,
	SrvMask, SrvType, SrvStride, SrvDimension, SrvFirstSlot, SrvLastSlot, SrvSlotCount
};
enum class BufferRegionHashKind { RegionHash, SpatialHash };
struct BufferHashQuery {
	BufferRegionHashKind kind = BufferRegionHashKind::RegionHash;
	double args[4] = {};
	bool hasRegion = false;
	double regionOffset = 0.0;
	double regionLength = 0.0;
};
enum class FilterProperty : std::uint8_t { Identity = 0, Format = 1, Confidence = 2 };

inline unsigned HammingDistance64(std::uint64_t a, std::uint64_t b)
{
	if ((a == 0) != (b == 0))
		return 64u;
	unsigned distance = 0;
	for (std::uint64_t bits = a ^ b; bits; bits &= bits - 1)
		++distance;
	return distance;
}
}

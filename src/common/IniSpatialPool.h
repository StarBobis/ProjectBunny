#pragma once

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace migoto {

// Spatial hash layout: [X:12][Y:8][Z:12], matching DX11's 4096 x 256 x 4096 toroidal grid.
inline constexpr uint32_t SpatialXSize = 4096;
inline constexpr uint32_t SpatialYSize = 256;
inline constexpr uint32_t SpatialZSize = 4096;

struct SpatialGridPos {
	uint32_t x = 0;
	uint32_t y = 0;
	uint32_t z = 0;
};

inline uint32_t FloatToUInt32Bits(float value) noexcept
{
	uint32_t bits = 0;
	std::memcpy(&bits, &value, sizeof(bits));
	return bits;
}

inline float UInt32BitsToFloat(uint32_t bits) noexcept
{
	float value = 0.0f;
	std::memcpy(&value, &bits, sizeof(value));
	return value;
}

inline uint32_t WorldToSpatialCell(float value, float cellSize, uint32_t axisSize) noexcept
{
	// Match DX11's float-division contract for rounded cell boundaries.
	const float quotient = value / cellSize;
	double cell = std::floor(static_cast<double>(quotient));
	if (cell >= INT32_MIN && cell <= INT32_MAX)
		return static_cast<uint32_t>(static_cast<int32_t>(cell)) & (axisSize - 1);
	cell = std::floor(static_cast<double>(value) / cellSize);
	double wrapped = std::fmod(cell, static_cast<double>(axisSize));
	if (wrapped < 0.0)
		wrapped += axisSize;
	return static_cast<uint32_t>(wrapped);
}

inline uint32_t PackSpatialCellCoords(float x, float y, float z, float cellSize) noexcept
{
	if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
		!std::isfinite(cellSize) || cellSize <= 0.0f)
		return 0;
	return (WorldToSpatialCell(x, cellSize, SpatialXSize) << 20) |
		(WorldToSpatialCell(y, cellSize, SpatialYSize) << 12) |
		WorldToSpatialCell(z, cellSize, SpatialZSize);
}

inline SpatialGridPos UnpackSpatialCellCoords(uint32_t packed) noexcept
{
	return { (packed >> 20) & 4095u, (packed >> 12) & 255u, packed & 4095u };
}

inline uint32_t SpatialAxisDistance(uint32_t a, uint32_t b, uint32_t size) noexcept
{
	const uint32_t distance = a > b ? a - b : b - a;
	return (std::min)(distance, size - distance);
}

inline uint32_t SpatialDistanceChebyshev(const SpatialGridPos &a, const SpatialGridPos &b) noexcept
{
	return (std::max)(SpatialAxisDistance(a.x, b.x, SpatialXSize),
		(std::max)(SpatialAxisDistance(a.y, b.y, SpatialYSize),
			SpatialAxisDistance(a.z, b.z, SpatialZSize)));
}

inline uint32_t GetSpatialReuseRadius(uint32_t radius, float frameTime) noexcept
{
	// The 12/8/12 toroidal grid has maximum Chebyshev distance 2048.
	if (!radius || !std::isfinite(frameTime) || frameTime <= 0.0f)
		return 0;
	const double scaled = static_cast<double>(radius) * static_cast<double>(frameTime) * 120.0;
	if (!std::isfinite(scaled) || scaled >= 2048.0)
		return 2048;
	const float frameScale = frameTime * 120.0f;
	return static_cast<uint32_t>(std::ceil(static_cast<double>(radius * frameScale)));
}

} // namespace migoto

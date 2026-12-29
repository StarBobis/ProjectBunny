#pragma once

// Pure overflow-safe DXBC/DXIL container shader-model parser shared by DX11
// and DX12 (C++20). No D3D11/D3D12/DXGI dependencies live here so both the
// DX11 (F-201) and DX12 (F-201b) standalone audit executables exercise the
// exact production implementation.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace migoto
{
enum class ScanOrder
{
	FirstToLast,
	LastToFirst,
};

struct DxbcChunkView
{
	uint32_t fourCC = 0;
	size_t offset = 0;
	const uint8_t *bytes = nullptr;
};

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) noexcept
{
	return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
		(static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
		(static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
		(static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

// `offset` is size_t and checked via subtraction so wrapping uint32/size_t
// offsets cannot bypass the container length check.
inline bool ReadU32LE(const uint8_t *data, size_t size, size_t offset, uint32_t *value) noexcept
{
	if (!data || !value || offset > size || size - offset < sizeof(uint32_t))
		return false;
	std::memcpy(value, data + offset, sizeof(uint32_t));
	return true;
}

inline const char *ShaderKindPrefix(uint32_t kind, const char *unknownPrefix = nullptr) noexcept
{
	switch (kind) {
	case 0:
		return "ps";
	case 1:
		return "vs";
	case 2:
		return "gs";
	case 3:
		return "hs";
	case 4:
		return "ds";
	case 5:
		return "cs";
	default:
		return unknownPrefix;
	}
}

inline bool FormatShaderModel(
	uint32_t kind,
	uint32_t major,
	uint32_t minor,
	std::string *model,
	const char *unknownPrefix = nullptr)
{
	if (!model)
		return false;
	const char *prefix = ShaderKindPrefix(kind, unknownPrefix);
	if (!prefix)
		return false;
	char text[16] = {};
	std::snprintf(text, sizeof(text), "%s_%u_%u", prefix, major, minor);
	*model = text;
	return true;
}

// Chunk offsets are read from the container as uint32_t. The header-fit test
// subtracts (`offset > size || size - offset < minChunkBytes`) rather than
// adding (`offset + minChunkBytes > size`), preventing 32-bit wrap bypasses
// such as 0xffffffff + 12 == 11 (F-201 / F-201b).
inline bool FindDxbcChunk(
	const void *data,
	size_t size,
	uint32_t fourCCA,
	uint32_t fourCCB,
	size_t minChunkBytes,
	ScanOrder order,
	DxbcChunkView *outChunk) noexcept
{
	if (!data || size < 32 || !outChunk)
		return false;

	const auto *bytes = static_cast<const uint8_t *>(data);
	if (std::memcmp(bytes, "DXBC", 4) != 0)
		return false;

	uint32_t chunkCount = 0;
	if (!ReadU32LE(bytes, size, 28, &chunkCount))
		return false;
	if (chunkCount == 0 || chunkCount > (size - 32) / sizeof(uint32_t))
		return false;

	const size_t requiredBytes = (std::max<size_t>)(minChunkBytes, sizeof(uint32_t));
	for (size_t step = 0; step < chunkCount; ++step) {
		const size_t index = (order == ScanOrder::LastToFirst) ? (chunkCount - 1 - step) : step;
		uint32_t chunkOffset = 0;
		if (!ReadU32LE(bytes, size, 32 + sizeof(uint32_t) * index, &chunkOffset))
			return false;
		const size_t offset = chunkOffset;
		if (offset > size || size - offset < requiredBytes)
			continue;
		uint32_t chunkFourCC = 0;
		std::memcpy(&chunkFourCC, bytes + offset, sizeof(chunkFourCC));
		if (chunkFourCC != fourCCA && chunkFourCC != fourCCB)
			continue;
		outChunk->fourCC = chunkFourCC;
		outChunk->offset = offset;
		outChunk->bytes = bytes + offset;
		return true;
	}
	return false;
}

inline bool GetDxbcShaderModel(
	const void *data,
	size_t size,
	std::string *model,
	ScanOrder order = ScanOrder::FirstToLast,
	const char *unknownPrefix = nullptr)
{
	if (!model)
		return false;
	DxbcChunkView chunk{};
	if (!FindDxbcChunk(
			data,
			size,
			MakeFourCC('S', 'H', 'D', 'R'),
			MakeFourCC('S', 'H', 'E', 'X'),
			12,
			order,
			&chunk)) {
		return false;
	}
	uint32_t versionToken = 0;
	if (!ReadU32LE(static_cast<const uint8_t *>(data), size, chunk.offset + 8, &versionToken))
		return false;
	const uint32_t kind = (versionToken >> 16) & 0xffffu;
	const uint32_t major = (versionToken >> 4) & 0xfu;
	const uint32_t minor = versionToken & 0xfu;
	return FormatShaderModel(kind, major, minor, model, unknownPrefix);
}

inline bool GetDxilShaderModel(
	const void *data,
	size_t size,
	std::string *model,
	ScanOrder order = ScanOrder::FirstToLast,
	const char *unknownPrefix = nullptr)
{
	if (!model)
		return false;
	DxbcChunkView chunk{};
	if (!FindDxbcChunk(
			data,
			size,
			MakeFourCC('D', 'X', 'I', 'L'),
			MakeFourCC('D', 'X', 'I', 'L'),
			16,
			order,
			&chunk)) {
		return false;
	}
	uint32_t programVersion = 0;
	if (!ReadU32LE(static_cast<const uint8_t *>(data), size, chunk.offset + 8, &programVersion))
		return false;
	const uint32_t kind = (programVersion >> 16) & 0xffffu;
	const uint32_t major = (programVersion >> 4) & 0xfu;
	const uint32_t minor = programVersion & 0xfu;
	return FormatShaderModel(kind, major, minor, model, unknownPrefix);
}

// DXIL chunk wins over legacy DXBC code chunk when both are present.
inline bool GetShaderModel(
	const void *data,
	size_t size,
	std::string *model,
	ScanOrder order = ScanOrder::FirstToLast,
	const char *unknownPrefix = nullptr)
{
	return GetDxilShaderModel(data, size, model, order, unknownPrefix) ||
		GetDxbcShaderModel(data, size, model, order, unknownPrefix);
}
} // namespace migoto

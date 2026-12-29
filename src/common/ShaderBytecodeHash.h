#pragma once

// Shared overflow-safe shader bytecode hashing helpers for DX11 and DX12 (C++20).
// Preserves both DX11's historical FNV-0/1 shader hash (zero seed, multiply-then-xor)
// and DX12's FNV-1a shader hash (offset basis 14695981039346656037, xor-then-multiply),
// while sharing the subtraction-safe DXBC chunk whitelist CRC32C hasher and embedded
// digest reader.

#include "DxbcShaderModel.h"
#include "crc32c.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <intrin.h>

namespace migoto
{
enum class ShaderHashType
{
	Fnv,
	Embedded,
	Bytecode,
};

enum class ShaderFnvVariant
{
	Fnv0Legacy, // Historical 3Dmigoto DX11 fnv_64_buf: seed 0, multiply-then-xor
	Fnv1a,      // Standard 64-bit FNV-1a used by DX12
};

inline uint64_t HashShaderFnv0Legacy(const void *data, size_t size) noexcept
{
	if (!data || size == 0)
		return 0;
	const auto *bytes = static_cast<const unsigned char *>(data);
	uint64_t hash = 0;
	for (size_t i = 0; i < size; ++i) {
		hash *= 0x100000001b3ull;
		hash ^= static_cast<uint64_t>(bytes[i]);
	}
	return hash;
}

inline uint64_t HashShaderFnv1a(const void *data, size_t size) noexcept
{
	constexpr uint64_t kFnv1aOffsetBasis = 14695981039346656037ull;
	if (!data || size == 0)
		return kFnv1aOffsetBasis;
	const auto *bytes = static_cast<const unsigned char *>(data);
	uint64_t hash = kFnv1aOffsetBasis;
	for (size_t i = 0; i < size; ++i) {
		hash ^= bytes[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

inline uint64_t HashShaderFnv(const void *data, size_t size, ShaderFnvVariant variant) noexcept
{
	return variant == ShaderFnvVariant::Fnv0Legacy
		? HashShaderFnv0Legacy(data, size)
		: HashShaderFnv1a(data, size);
}

inline constexpr bool IsWhitelistedShaderBytecodeChunk(uint32_t fourCC, bool includeDxil) noexcept
{
	return fourCC == MakeFourCC('S', 'H', 'D', 'R') ||
		fourCC == MakeFourCC('S', 'H', 'E', 'X') ||
		fourCC == MakeFourCC('I', 'S', 'G', 'N') ||
		fourCC == MakeFourCC('I', 'S', 'G', '1') ||
		fourCC == MakeFourCC('P', 'C', 'S', 'G') ||
		fourCC == MakeFourCC('P', 'S', 'G', '1') ||
		fourCC == MakeFourCC('O', 'S', 'G', 'N') ||
		fourCC == MakeFourCC('O', 'S', 'G', '5') ||
		fourCC == MakeFourCC('O', 'S', 'G', '1') ||
		(includeDxil && fourCC == MakeFourCC('D', 'X', 'I', 'L'));
}

inline uint32_t HashShaderBytecodeChunks(const uint8_t *bytes, size_t size, bool includeDxil) noexcept
{
	if (!bytes || size < 32 || std::memcmp(bytes, "DXBC", 4) != 0)
		return 0;

	uint32_t chunkCount = 0;
	if (!ReadU32LE(bytes, size, 28, &chunkCount))
		return 0;
	if (chunkCount > (size - 32) / sizeof(uint32_t))
		return 0;

	uint32_t hash = 0;
	for (uint32_t i = 0; i < chunkCount; ++i) {
		uint32_t chunkOffset = 0;
		if (!ReadU32LE(bytes, size, 32 + sizeof(uint32_t) * i, &chunkOffset))
			return 0;
		const size_t offset = chunkOffset;
		if (offset > size || size - offset < 8)
			return 0;
		uint32_t chunkFourCC = 0;
		uint32_t chunkSize = 0;
		std::memcpy(&chunkFourCC, bytes + offset, sizeof(chunkFourCC));
		if (!ReadU32LE(bytes, size, offset + 4, &chunkSize))
			return 0;
		if (chunkSize > size - offset - 8)
			return 0;
		if (IsWhitelistedShaderBytecodeChunk(chunkFourCC, includeDxil))
			hash = crc32c_append(hash, bytes + offset + 8, chunkSize);
	}
	return hash;
}

inline uint64_t ComputeShaderHash(
	const void *data,
	size_t size,
	ShaderHashType mode,
	ShaderFnvVariant fnvVariant,
	bool includeDxil,
	bool requireDxbcMagicForEmbedded = true,
	ShaderHashType *outEffectiveMode = nullptr) noexcept
{
	auto fallbackFnv = [&]() noexcept -> uint64_t {
		if (outEffectiveMode)
			*outEffectiveMode = ShaderHashType::Fnv;
		return HashShaderFnv(data, size, fnvVariant);
	};

	if (!data || size < 32 || mode == ShaderHashType::Fnv)
		return fallbackFnv();

	const auto *bytes = static_cast<const uint8_t *>(data);
	if (mode == ShaderHashType::Embedded) {
		if (requireDxbcMagicForEmbedded && std::memcmp(bytes, "DXBC", 4) != 0)
			return fallbackFnv();
		uint32_t h0 = 0;
		uint32_t h1 = 0;
		std::memcpy(&h0, bytes + 4, sizeof(h0));
		std::memcpy(&h1, bytes + 8, sizeof(h1));
		if (outEffectiveMode)
			*outEffectiveMode = ShaderHashType::Embedded;
		return _byteswap_uint64(static_cast<uint64_t>(h0) | (static_cast<uint64_t>(h1) << 32));
	}

	if (mode == ShaderHashType::Bytecode) {
		const uint32_t chunkHash = HashShaderBytecodeChunks(bytes, size, includeDxil);
		if (chunkHash != 0) {
			if (outEffectiveMode)
				*outEffectiveMode = ShaderHashType::Bytecode;
			return static_cast<uint64_t>(chunkHash);
		}
		return fallbackFnv();
	}

	return fallbackFnv();
}
} // namespace migoto

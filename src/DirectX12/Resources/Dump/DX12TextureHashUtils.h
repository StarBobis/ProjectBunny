#pragma once

// Texture content hashing utilities.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include "../Config/DX12ShaderDirectory.h"
#include <d3d11.h>

class DX12TextureHashUtils
{
public:
	static bool IsBlockCompressedFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_BC1_TYPELESS:
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC2_TYPELESS:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_TYPELESS:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC4_TYPELESS:
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
		case DXGI_FORMAT_BC5_TYPELESS:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
		case DXGI_FORMAT_BC6H_TYPELESS:
		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
		case DXGI_FORMAT_BC7_TYPELESS:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return true;
		default:
			return false;
		}
	}

	static uint32_t BitsPerPixel(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_UINT:
		case DXGI_FORMAT_R32G32B32A32_SINT:
			return 128;
		case DXGI_FORMAT_R32G32B32_TYPELESS:
		case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R32G32B32_UINT:
		case DXGI_FORMAT_R32G32B32_SINT:
			return 96;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_UINT:
		case DXGI_FORMAT_R16G16B16A16_SNORM:
		case DXGI_FORMAT_R16G16B16A16_SINT:
		case DXGI_FORMAT_R32G32_TYPELESS:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32_UINT:
		case DXGI_FORMAT_R32G32_SINT:
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		case DXGI_FORMAT_Y416:
		case DXGI_FORMAT_Y210:
		case DXGI_FORMAT_Y216:
			return 64;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_UINT:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UINT:
		case DXGI_FORMAT_R8G8B8A8_SNORM:
		case DXGI_FORMAT_R8G8B8A8_SINT:
		case DXGI_FORMAT_R16G16_TYPELESS:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16_UINT:
		case DXGI_FORMAT_R16G16_SNORM:
		case DXGI_FORMAT_R16G16_SINT:
		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_UINT:
		case DXGI_FORMAT_R32_SINT:
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
		case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
		case DXGI_FORMAT_R8G8_B8G8_UNORM:
		case DXGI_FORMAT_G8R8_G8B8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_TYPELESS:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_AYUV:
		case DXGI_FORMAT_Y410:
		case DXGI_FORMAT_YUY2:
			return 32;
		case DXGI_FORMAT_P010:
		case DXGI_FORMAT_P016:
			return 24;
		case DXGI_FORMAT_R8G8_TYPELESS:
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8_UINT:
		case DXGI_FORMAT_R8G8_SNORM:
		case DXGI_FORMAT_R8G8_SINT:
		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_UINT:
		case DXGI_FORMAT_R16_SNORM:
		case DXGI_FORMAT_R16_SINT:
		case DXGI_FORMAT_B5G6R5_UNORM:
		case DXGI_FORMAT_B5G5R5A1_UNORM:
		case DXGI_FORMAT_B4G4R4A4_UNORM:
			return 16;
		case DXGI_FORMAT_NV12:
		case DXGI_FORMAT_420_OPAQUE:
		case DXGI_FORMAT_NV11:
			return 12;
		case DXGI_FORMAT_R8_TYPELESS:
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8_UINT:
		case DXGI_FORMAT_R8_SNORM:
		case DXGI_FORMAT_R8_SINT:
		case DXGI_FORMAT_A8_UNORM:
		case DXGI_FORMAT_AI44:
		case DXGI_FORMAT_IA44:
		case DXGI_FORMAT_P8:
			return 8;
		case DXGI_FORMAT_R1_UNORM:
			return 1;
		case DXGI_FORMAT_BC1_TYPELESS:
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC4_TYPELESS:
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
			return 4;
		case DXGI_FORMAT_BC2_TYPELESS:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_TYPELESS:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC5_TYPELESS:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
		case DXGI_FORMAT_BC6H_TYPELESS:
		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
		case DXGI_FORMAT_BC7_TYPELESS:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return 8;
		default:
			return 0;
		}
	}

	static UINT Texture2DTopMipRowCount(DXGI_FORMAT format, UINT height)
	{
		if (!height)
			return 0;
		if (IsBlockCompressedFormat(format))
			return (std::max<UINT>)(1, (height + 3) / 4);
		return height;
	}

	static UINT64 Texture2DTopMipRowBytes(DXGI_FORMAT format, UINT width)
	{
		if (!width)
			return 0;
		if (IsBlockCompressedFormat(format)) {
			const uint32_t bpp = BitsPerPixel(format);
			const UINT blockBytes = bpp == 4 ? 8 : 16;
			const UINT blocksWide = (std::max<UINT>)(1, (width + 3) / 4);
			return static_cast<UINT64>(blocksWide) * blockBytes;
		}
		const uint32_t bpp = BitsPerPixel(format);
		if (!bpp)
			return 0;
		return (static_cast<UINT64>(width) * bpp + 7) / 8;
	}

	static bool Texture2DTopMipHashFromRows(
		const D3D12_RESOURCE_DESC &desc,
		const uint8_t *base,
		UINT64 sourceRowPitch,
		UINT64 sourceRowBytes,
		UINT64 sourceRowCount,
		uint32_t *hashOut,
		uint32_t *dataHashOut = nullptr,
		uint32_t *legacyDataHashOut = nullptr)
	{
		if (!hashOut)
			return false;
		*hashOut = 0;
		if (dataHashOut)
			*dataHashOut = 0;
		if (legacyDataHashOut)
			*legacyDataHashOut = 0;
		if (!base || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
			return false;
		if (desc.Width > UINT_MAX)
			return false;
		const UINT width = static_cast<UINT>(desc.Width);
		const UINT rowCount = Texture2DTopMipRowCount(desc.Format, desc.Height);
		const UINT64 rowBytes = Texture2DTopMipRowBytes(desc.Format, width);
		if (!rowCount || !rowBytes)
			return false;
		if (sourceRowCount < rowCount || sourceRowBytes < rowBytes || sourceRowPitch < rowBytes)
			return false;

		uint32_t dataHash = 0;
		uint32_t legacyDataHash = 0;
		const UINT64 totalBytes = static_cast<UINT64>(rowCount) * rowBytes;
		const UINT arraySize = desc.DepthOrArraySize ? static_cast<UINT>(desc.DepthOrArraySize) : 1u;
		const UINT64 legacyLength = static_cast<UINT64>(width) * desc.Height * arraySize;
		const bool hasLegacyTruncation = legacyLength > 0 && legacyLength < totalBytes;
		UINT64 byteBudget = totalBytes;
		if (DX12GetTextureHashVersion() == 0 && hasLegacyTruncation)
			byteBudget = legacyLength;
		const bool trackLegacySeparately =
			legacyDataHashOut != nullptr && DX12GetTextureHashVersion() != 0 && hasLegacyTruncation;
		UINT64 remaining = byteBudget;
		UINT64 legacyRemaining = legacyLength;
		for (UINT row = 0; row < rowCount && remaining > 0; ++row) {
			const uint8_t *src = base + static_cast<size_t>(row) * sourceRowPitch;
			const size_t chunk = static_cast<size_t>((std::min)(remaining, rowBytes));
			if (trackLegacySeparately && legacyRemaining > 0) {
				const size_t legacyChunk = static_cast<size_t>((std::min)(legacyRemaining, static_cast<UINT64>(chunk)));
				legacyDataHash = crc32c_append(legacyDataHash, src, legacyChunk);
				legacyRemaining -= legacyChunk;
			}
			dataHash = crc32c_append(dataHash, src, chunk);
			remaining -= chunk;
		}
		if (dataHashOut)
			*dataHashOut = dataHash;
		if (legacyDataHashOut)
			*legacyDataHashOut = trackLegacySeparately ? legacyDataHash : dataHash;
		uint32_t hash = Dx11StyleTexture2DDescHash(desc, dataHash);
		*hashOut = hash;
		return true;
	}

	static uint32_t Dx11StyleTexture2DDescHashWithVariant(
		const D3D12_RESOURCE_DESC &desc,
		uint32_t dataHash,
		DXGI_FORMAT overrideFormat,
		D3D11_USAGE overrideUsage)
	{
		D3D11_TEXTURE2D_DESC dx11Desc = {};
		if (!FillD3D11Texture2DDesc(desc, &dx11Desc))
			return 0;
		dx11Desc.Format = overrideFormat;
		dx11Desc.Usage = overrideUsage;
		AdjustForConstResolution(&dx11Desc.Width, &dx11Desc.Height);
		return crc32c_append(
			dataHash,
			reinterpret_cast<const uint8_t*>(&dx11Desc),
			sizeof(dx11Desc));
	}

	template <typename Predicate>
	static uint32_t ResolveDx11StyleTexture2DHashVariant(
		const D3D12_RESOURCE_DESC &desc,
		uint32_t canonicalHash,
		uint32_t dataHash,
		uint32_t legacyDataHash,
		Predicate &&hasOverride)
	{
		if (hasOverride(canonicalHash))
			return canonicalHash;
		uint32_t dataHashes[2] = { legacyDataHash, 0u };
		size_t dataHashCount = legacyDataHash ? 1u : 0u;
		if (dataHash && dataHash != legacyDataHash)
			dataHashes[dataHashCount++] = dataHash;
		DXGI_FORMAT fmts[3] = { desc.Format, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN };
		size_t fmtCount = 1u;
		const DXGI_FORMAT srgbFmt = MakeSrgbFormat(desc.Format);
		if (srgbFmt != desc.Format && srgbFmt != DXGI_FORMAT_UNKNOWN)
			fmts[fmtCount++] = srgbFmt;
		const DXGI_FORMAT unormFmt = MakeUnormFormat(desc.Format);
		if (unormFmt != desc.Format && unormFmt != srgbFmt && unormFmt != DXGI_FORMAT_UNKNOWN)
			fmts[fmtCount++] = unormFmt;
		constexpr D3D11_USAGE usages[2] = { D3D11_USAGE_DEFAULT, D3D11_USAGE_IMMUTABLE };
		for (size_t di = 0; di < dataHashCount; ++di) {
			for (size_t fi = 0; fi < fmtCount; ++fi) {
				for (D3D11_USAGE u : usages) {
					const uint32_t vh = Dx11StyleTexture2DDescHashWithVariant(desc, dataHashes[di], fmts[fi], u);
					if (vh && vh != canonicalHash && hasOverride(vh))
						return vh;
				}
			}
		}
		return canonicalHash;
	}

	static bool Texture1DTopMipHashFromRows(
		const D3D12_RESOURCE_DESC &desc,
		const uint8_t *base,
		UINT64 sourceRowBytes,
		uint32_t *hashOut)
	{
		if (!hashOut)
			return false;
		*hashOut = 0;
		if (!base || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc.Width > UINT_MAX)
			return false;
		const UINT width = static_cast<UINT>(desc.Width);
		const UINT64 rowBytes = Texture2DTopMipRowBytes(desc.Format, width);
		if (!rowBytes || sourceRowBytes < rowBytes)
			return false;
		uint32_t hash = crc32c_append(0, base, static_cast<size_t>(rowBytes));
		hash = Dx11StyleTexture1DDescHash(desc, hash);
		*hashOut = hash;
		return hash != 0;
	}

	static bool Texture3DTopMipHashFromSlices(
		const D3D12_RESOURCE_DESC &desc,
		const uint8_t *base,
		UINT64 sourceRowPitch,
		UINT64 sourceSlicePitch,
		UINT64 sourceRowBytes,
		UINT64 sourceRowCount,
		uint32_t *hashOut)
	{
		if (!hashOut)
			return false;
		*hashOut = 0;
		if (!base || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D || desc.Width > UINT_MAX)
			return false;
		const UINT width = static_cast<UINT>(desc.Width);
		const UINT depth = desc.DepthOrArraySize ? static_cast<UINT>(desc.DepthOrArraySize) : 1u;
		const UINT rowCount = Texture2DTopMipRowCount(desc.Format, desc.Height);
		const UINT64 rowBytes = Texture2DTopMipRowBytes(desc.Format, width);
		if (!rowCount || !rowBytes || !depth)
			return false;
		if (sourceRowCount < rowCount || sourceRowBytes < rowBytes || sourceRowPitch < rowBytes)
			return false;
		const UINT64 minSlicePitch = static_cast<UINT64>(rowCount) * sourceRowPitch;
		const UINT64 slicePitch = sourceSlicePitch >= minSlicePitch ? sourceSlicePitch : minSlicePitch;
		uint32_t hash = 0;
		const UINT64 totalBytes = static_cast<UINT64>(depth) * static_cast<UINT64>(rowCount) * rowBytes;
		UINT64 byteBudget = totalBytes;
		if (DX12GetTextureHashVersion() == 0) {
			// Match DX11 CalcTexture3DDataHash v1.2 legacy byte budget truncation.
			const UINT64 legacyLength = static_cast<UINT64>(width) * desc.Height * depth;
			if (legacyLength > 0 && legacyLength < byteBudget)
				byteBudget = legacyLength;
		}
		UINT64 remaining = byteBudget;
		for (UINT z = 0; z < depth && remaining > 0; ++z) {
			const uint8_t *sliceBase = base + static_cast<size_t>(z) * slicePitch;
			for (UINT row = 0; row < rowCount && remaining > 0; ++row) {
				const uint8_t *src = sliceBase + static_cast<size_t>(row) * sourceRowPitch;
				const size_t chunk = static_cast<size_t>((std::min)(remaining, rowBytes));
				hash = crc32c_append(hash, src, chunk);
				remaining -= chunk;
			}
		}
		hash = Dx11StyleTexture3DDescHash(desc, hash);
		*hashOut = hash;
		return hash != 0;
	}

	static bool TextureTopMipHashFromLayout(
		const D3D12_RESOURCE_DESC &desc,
		const uint8_t *base,
		UINT64 sourceRowPitch,
		UINT64 sourceSlicePitch,
		UINT64 sourceRowBytes,
		UINT64 sourceRowCount,
		uint32_t *hashOut,
		uint32_t *dataHashOut = nullptr,
		uint32_t *legacyDataHashOut = nullptr)
	{
		if (dataHashOut)
			*dataHashOut = 0;
		if (legacyDataHashOut)
			*legacyDataHashOut = 0;
		switch (desc.Dimension) {
		case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
			return Texture1DTopMipHashFromRows(desc, base, sourceRowBytes, hashOut);
		case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
			return Texture2DTopMipHashFromRows(desc, base, sourceRowPitch, sourceRowBytes, sourceRowCount, hashOut, dataHashOut, legacyDataHashOut);
		case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
			return Texture3DTopMipHashFromSlices(
				desc, base, sourceRowPitch, sourceSlicePitch, sourceRowBytes, sourceRowCount, hashOut);
		default:
			if (hashOut)
				*hashOut = 0;
			return false;
		}
	}

	static bool Texture2DTopMipHashFromPlacedFootprint(
		const D3D12_RESOURCE_DESC &desc,
		const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &layout,
		UINT rowCount,
		UINT64 rowBytes,
		const void *mappedData,
		uint32_t *hashOut)
	{
		if (!mappedData)
			return false;
		const uint8_t *base =
			static_cast<const uint8_t*>(mappedData) + layout.Offset;
		return Texture2DTopMipHashFromRows(
			desc, base, layout.Footprint.RowPitch, rowBytes, rowCount, hashOut);
	}

	// Result cache for TextureCopyableBytes. The device calls it makes
	// (CheckFeatureSupport + GetCopyableFootprints) cost ~10-20us each and
	// are pure functions of the (immutable) resource desc; the same descs are
	// hit repeatedly by the write-time hunt hash and by the draw-time
	// fallback. A 128-bit desc fingerprint makes aliasing negligible, and a
	// mismatch only degrades to a recompute, never a wrong value.
	struct CopyableBytesCacheEntry
	{
		UINT64 keyA = 0;
		UINT64 keyB = 0;
		UINT64 value = 0;
	};
	static constexpr UINT CopyableBytesCacheCount = 128;
	inline static CopyableBytesCacheEntry sCopyableBytesCache[CopyableBytesCacheCount] = {};

	static void CopyableBytesKey(
		const D3D12_RESOURCE_DESC &desc, UINT subresources, UINT64 *keyA, UINT64 *keyB)
	{
		const UINT64 a =
			(static_cast<UINT64>(desc.Dimension) << 56) |
			(static_cast<UINT64>(desc.Format) << 40) |
			(static_cast<UINT64>(desc.SampleDesc.Count) << 24) |
			(static_cast<UINT64>(desc.SampleDesc.Quality) << 8) |
			(static_cast<UINT64>(desc.Layout) & 0xFF);
		const UINT64 b =
			(static_cast<UINT64>(desc.Alignment) << 32) |
			(static_cast<UINT64>(desc.Flags) & 0xFFFFFFFFull);
		*keyA = a ^ (desc.Width * 0x9E3779B97F4A7C15ull) ^
			(static_cast<UINT64>(desc.MipLevels) << 32) ^
			static_cast<UINT64>(subresources);
		*keyB = b ^ (desc.Height * 0xC2B2AE3D27D4EB4Full) ^
			(static_cast<UINT64>(desc.DepthOrArraySize) * 0x165667B19E3779F9ull);
	}

	static UINT64 TextureCopyableBytes(ID3D12Device *device, const D3D12_RESOURCE_DESC &desc)
	{
		if (!device)
			return 0;
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
		    desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		    desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
			return 0;
		if (desc.SampleDesc.Count > 1)
			return 0;
		UINT subresources = static_cast<UINT>(desc.MipLevels ? desc.MipLevels : 1);
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
			subresources *= static_cast<UINT>(desc.DepthOrArraySize ? desc.DepthOrArraySize : 1);
		if (!subresources)
			return 0;
		UINT64 keyA = 0;
		UINT64 keyB = 0;
		CopyableBytesKey(desc, subresources, &keyA, &keyB);
		const UINT cacheIndex = static_cast<UINT>(
			(keyA ^ (keyB >> 7)) & (CopyableBytesCacheCount - 1));
		CopyableBytesCacheEntry &cached = sCopyableBytesCache[cacheIndex];
		if (cached.keyA == keyA && cached.keyB == keyB)
			return cached.value;
		D3D12_FEATURE_DATA_FORMAT_INFO formatInfo = {};
		formatInfo.Format = desc.Format;
		__try {
			if (SUCCEEDED(device->CheckFeatureSupport(
					D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo))) &&
			    formatInfo.PlaneCount > 1) {
				const UINT64 planeSubresources =
					static_cast<UINT64>(subresources) * formatInfo.PlaneCount;
				if (planeSubresources == 0 || planeSubresources > static_cast<UINT64>(UINT_MAX))
					return 0;
				subresources = static_cast<UINT>(planeSubresources);
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			return 0;
		}
		UINT64 copyBytes = 0;
		__try {
			device->GetCopyableFootprints(
				&desc, 0, subresources, 0, nullptr, nullptr, nullptr, &copyBytes);
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			return 0;
		}
		const UINT64 result = copyBytes == UINT64_MAX ? 0 : copyBytes;
		cached.keyA = keyA;
		cached.keyB = keyB;
		cached.value = result;
		return result;
	}

	static UINT64 DescriptorTextureHashFallbackSize(
		ID3D12Device *device,
		const DX12DescriptorSummary &descriptor)
	{
		if (!descriptor.hasResourceDesc)
			return descriptor.viewSize;
		const D3D12_RESOURCE_DESC &desc = descriptor.resourceDesc;
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
		    desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
		    desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
			const UINT64 copyBytes = TextureCopyableBytes(device, desc);
			if (copyBytes)
				return copyBytes;
		}
		return descriptor.viewSize;
	}

	static uint32_t DescriptorHuntHash(
		ID3D12Device *device,
		const DX12CurrentShaderResourceBinding &binding)
	{
		const DX12DescriptorSummary &descriptor = binding.descriptor;
		const UINT64 fallbackGpuVa = descriptor.gpuVirtualAddress ?
			descriptor.gpuVirtualAddress : binding.gpuVirtualAddress;
		const UINT64 fallbackSize =
			DescriptorTextureHashFallbackSize(device, descriptor);
		return DX12HashDescriptorBufferView(
			binding.hasDescriptor ? &descriptor : nullptr,
			fallbackGpuVa,
			fallbackSize);
	}

	// Summary-based variant used at descriptor write time so the content hash
	// (and its fallback-size device calls) is computed once per Create*View
	// instead of once per draw per binding.
	static uint32_t DescriptorHuntHash(
		ID3D12Device *device,
		const DX12DescriptorSummary &descriptor)
	{
		const UINT64 fallbackSize =
			DescriptorTextureHashFallbackSize(device, descriptor);
		return DX12HashDescriptorBufferView(
			&descriptor, descriptor.gpuVirtualAddress, fallbackSize);
	}

	static void AdjustForConstResolution(UINT *hashWidth, UINT *hashHeight)
	{
		if (!hashWidth || !hashHeight)
			return;
		const DX12GetResolutionFrom source = DX12DeviceConfig::GetResolutionFrom();
		if (source == DX12GetResolutionFrom::Invalid)
			return;
		UINT resWidthU = 0;
		UINT resHeightU = 0;
		if (!DX12DeviceConfig::TryGetOverrideResolution(&resWidthU, &resHeightU)) {
			if (source != DX12GetResolutionFrom::SwapChain)
				return;
			const UINT64 resolution = DX12GetTextureMatchResolution();
			resWidthU = static_cast<UINT>(resolution >> 32);
			resHeightU = static_cast<UINT>(resolution & 0xFFFFFFFFu);
		}
		const UINT64 resWidth = resWidthU;
		const UINT64 resHeight = resHeightU;
		if (!resWidth || !resHeight)
			return;
		const UINT64 width = *hashWidth;
		const UINT64 height = *hashHeight;
		if (width == resWidth && height == resHeight) {
			*hashWidth = 'SRES';
			*hashHeight = 'SRES';
		} else if (width == resWidth * 2 && height == resHeight * 2) {
			*hashWidth = 'SR*2';
			*hashHeight = 'SR*2';
		} else if (width == resWidth * 4 && height == resHeight * 4) {
			*hashWidth = 'SR*4';
			*hashHeight = 'SR*4';
		} else if (width == resWidth * 8 && height == resHeight * 8) {
			*hashWidth = 'SR*8';
			*hashHeight = 'SR*8';
		} else if (width == resWidth / 2 && height == resHeight / 2) {
			*hashWidth = 'SR/2';
			*hashHeight = 'SR/2';
		}
	}

	static bool FillD3D11BufferDesc(
		const D3D12_RESOURCE_DESC &desc,
		UINT heapType,
		D3D11_BUFFER_DESC *outDesc)
	{
		if (!outDesc || desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width > UINT_MAX)
			return false;
		D3D11_BUFFER_DESC dx11Desc = {};
		dx11Desc.ByteWidth = static_cast<UINT>(desc.Width);
		if (heapType == static_cast<UINT>(D3D12_HEAP_TYPE_UPLOAD) ||
			heapType == static_cast<UINT>(D3D12_HEAP_TYPE_GPU_UPLOAD)) {
			dx11Desc.Usage = D3D11_USAGE_DYNAMIC;
			dx11Desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		} else if (heapType == static_cast<UINT>(D3D12_HEAP_TYPE_READBACK)) {
			dx11Desc.Usage = D3D11_USAGE_STAGING;
			dx11Desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		} else {
			dx11Desc.Usage = D3D11_USAGE_DEFAULT;
			dx11Desc.CPUAccessFlags = 0;
		}
		if (heapType != static_cast<UINT>(D3D12_HEAP_TYPE_READBACK)) {
			if ((desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0)
				dx11Desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
			if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
				dx11Desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		}
		dx11Desc.MiscFlags = 0;
		dx11Desc.StructureByteStride = 0;
		*outDesc = dx11Desc;
		return true;
	}

	static uint32_t Dx11StyleBufferDescHash(
		const D3D12_RESOURCE_DESC &desc,
		UINT heapType,
		uint32_t initialHash)
	{
		D3D11_BUFFER_DESC dx11Desc = {};
		if (!FillD3D11BufferDesc(desc, heapType, &dx11Desc))
			return 0;
		return crc32c_append(
			initialHash,
			reinterpret_cast<const uint8_t*>(&dx11Desc),
			sizeof(dx11Desc));
	}

	static bool FillD3D11Texture1DDesc(
		const D3D12_RESOURCE_DESC &desc,
		D3D11_TEXTURE1D_DESC *outDesc)
	{
		if (!outDesc || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D)
			return false;
		D3D11_TEXTURE1D_DESC dx11Desc = {};
		dx11Desc.Width = static_cast<UINT>(desc.Width);
		dx11Desc.MipLevels = desc.MipLevels;
		dx11Desc.ArraySize = desc.DepthOrArraySize;
		dx11Desc.Format = desc.Format;
		dx11Desc.Usage = D3D11_USAGE_DEFAULT;
		dx11Desc.BindFlags = (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 ?
			D3D11_BIND_SHADER_RESOURCE : 0u;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		dx11Desc.CPUAccessFlags = 0;
		dx11Desc.MiscFlags = 0;
		*outDesc = dx11Desc;
		return true;
	}

	static uint32_t Dx11StyleTexture1DDescHash(
		const D3D12_RESOURCE_DESC &desc,
		uint32_t initialHash)
	{
		D3D11_TEXTURE1D_DESC dx11Desc = {};
		if (!FillD3D11Texture1DDesc(desc, &dx11Desc))
			return 0;
		return crc32c_append(
			initialHash,
			reinterpret_cast<const uint8_t*>(&dx11Desc),
			sizeof(dx11Desc));
	}

	static bool FillD3D11Texture3DDesc(
		const D3D12_RESOURCE_DESC &desc,
		D3D11_TEXTURE3D_DESC *outDesc)
	{
		if (!outDesc || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
			return false;
		D3D11_TEXTURE3D_DESC dx11Desc = {};
		dx11Desc.Width = static_cast<UINT>(desc.Width);
		dx11Desc.Height = desc.Height;
		dx11Desc.Depth = desc.DepthOrArraySize;
		dx11Desc.MipLevels = desc.MipLevels;
		dx11Desc.Format = desc.Format;
		dx11Desc.Usage = D3D11_USAGE_DEFAULT;
		dx11Desc.BindFlags = (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 ?
			D3D11_BIND_SHADER_RESOURCE : 0u;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		dx11Desc.CPUAccessFlags = 0;
		dx11Desc.MiscFlags = 0;
		*outDesc = dx11Desc;
		return true;
	}

	static uint32_t Dx11StyleTexture3DDescHash(
		const D3D12_RESOURCE_DESC &desc,
		uint32_t initialHash)
	{
		D3D11_TEXTURE3D_DESC dx11Desc = {};
		if (!FillD3D11Texture3DDesc(desc, &dx11Desc))
			return 0;
		AdjustForConstResolution(&dx11Desc.Width, &dx11Desc.Height);
		return crc32c_append(
			initialHash,
			reinterpret_cast<const uint8_t*>(&dx11Desc),
			sizeof(dx11Desc));
	}

	static bool FillD3D11Texture2DDesc(
		const D3D12_RESOURCE_DESC &desc,
		D3D11_TEXTURE2D_DESC *outDesc)
	{
		if (!outDesc)
			return false;
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
			return false;
		D3D11_TEXTURE2D_DESC dx11Desc = {};
		dx11Desc.Width = static_cast<UINT>(desc.Width);
		dx11Desc.Height = desc.Height;
		dx11Desc.MipLevels = desc.MipLevels;
		dx11Desc.ArraySize = desc.DepthOrArraySize;
		dx11Desc.Format = desc.Format;
		dx11Desc.SampleDesc = desc.SampleDesc;
		dx11Desc.Usage = D3D11_USAGE_DEFAULT;
		dx11Desc.BindFlags = (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 ?
			D3D11_BIND_SHADER_RESOURCE : 0u;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
			dx11Desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		dx11Desc.CPUAccessFlags = 0;
		dx11Desc.MiscFlags = 0;
		*outDesc = dx11Desc;
		return true;
	}

	static uint32_t Dx11StyleTexture2DDescHash(
		const D3D12_RESOURCE_DESC &desc,
		uint32_t initialHash)
	{
		D3D11_TEXTURE2D_DESC dx11Desc = {};
		if (!FillD3D11Texture2DDesc(desc, &dx11Desc))
			return 0;
		AdjustForConstResolution(&dx11Desc.Width, &dx11Desc.Height);
		return crc32c_append(
			initialHash,
			reinterpret_cast<const uint8_t*>(&dx11Desc),
			sizeof(dx11Desc));
	}

	static bool IsSrgbFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return true;
		default:
			return false;
		}
	}

	static DXGI_FORMAT MakeSrgbFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_TYPELESS:
			return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_TYPELESS:
			return DXGI_FORMAT_BC1_UNORM_SRGB;
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_TYPELESS:
			return DXGI_FORMAT_BC2_UNORM_SRGB;
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_TYPELESS:
			return DXGI_FORMAT_BC3_UNORM_SRGB;
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_TYPELESS:
			return DXGI_FORMAT_BC7_UNORM_SRGB;
		default:
			return format;
		}
	}

	static DXGI_FORMAT MakeUnormFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_TYPELESS:
			return DXGI_FORMAT_B8G8R8X8_UNORM;
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC1_TYPELESS:
			return DXGI_FORMAT_BC1_UNORM;
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC2_TYPELESS:
			return DXGI_FORMAT_BC2_UNORM;
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC3_TYPELESS:
			return DXGI_FORMAT_BC3_UNORM;
		case DXGI_FORMAT_BC7_UNORM_SRGB:
		case DXGI_FORMAT_BC7_TYPELESS:
			return DXGI_FORMAT_BC7_UNORM;
		default:
			return format;
		}
	}

	static bool FormatsDifferOnlyBySrgb(DXGI_FORMAT lhs, DXGI_FORMAT rhs)
	{
		return MakeUnormFormat(lhs) == MakeUnormFormat(rhs);
	}

	static DXGI_FORMAT CompatibleReplacementSrvFormat(
		DXGI_FORMAT replacementResourceFormat,
		DXGI_FORMAT originalViewFormat)
	{
		if (originalViewFormat == DXGI_FORMAT_UNKNOWN)
			return replacementResourceFormat;
		if (replacementResourceFormat == originalViewFormat)
			return replacementResourceFormat;
		if (FormatsDifferOnlyBySrgb(replacementResourceFormat, originalViewFormat)) {
			return IsSrgbFormat(originalViewFormat) ?
				MakeSrgbFormat(replacementResourceFormat) :
				MakeUnormFormat(replacementResourceFormat);
		}
		return replacementResourceFormat;
	}
};



#pragma once

// Static DXIL/DXBC shader resource binding reflection (PSV0 + RDEF).
// Pure C++ container parser with zero external DLL dependencies (no dxcompiler.dll
// or d3dcompiler_47.dll needed). Parsed once per unique shader hash at PSO creation.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "DX12ShaderModelParse.h"

namespace dx12_shader_reflection {

enum class BindingClass : uint8_t
{
	Unknown = 0,
	CBV,
	SRV,
	UAV,
	Sampler
};

enum class ResourceKind : uint8_t
{
	Unknown = 0,
	Texture1D,
	Texture2D,
	Texture2DMS,
	Texture3D,
	TextureCube,
	Texture1DArray,
	Texture2DArray,
	Texture2DMSArray,
	TextureCubeArray,
	TypedBuffer,
	RawBuffer,
	StructuredBuffer,
	CBuffer,
	Sampler,
	TBuffer,
	RTAccelerationStructure,
	FeedbackTexture2D,
	FeedbackTexture2DArray
};

struct ResourceBinding
{
	BindingClass bindingClass = BindingClass::Unknown;
	ResourceKind kind = ResourceKind::Unknown;
	uint32_t space = 0;
	uint32_t reg = 0;
	// 0 indicates an unbounded descriptor range (PSV0 UpperBound == 0xFFFFFFFF).
	uint32_t count = 1;
};

struct ShaderResourceLayout
{
	std::string source; // "psv0", "rdef", or ""
	std::vector<ResourceBinding> bindings;

	// Space-0 fast bitmasks for registers 0..63.
	uint64_t srvTexture2dMask = 0;
	uint64_t srvTextureMask = 0;
	uint64_t srvBufferMask = 0;
	uint64_t uavBufferMask = 0;
	uint64_t cbvMask = 0;

	bool HasSrvTexture2d(uint32_t slot) const
	{
		return slot < 64 && (srvTexture2dMask & (uint64_t{1} << slot)) != 0;
	}

	bool HasSrvTexture(uint32_t slot) const
	{
		return slot < 64 && (srvTextureMask & (uint64_t{1} << slot)) != 0;
	}

	bool HasSrvBuffer(uint32_t slot) const
	{
		return slot < 64 && (srvBufferMask & (uint64_t{1} << slot)) != 0;
	}

	const ResourceBinding *FindBinding(BindingClass cls, uint32_t slot, uint32_t space = 0) const
	{
		for (const auto &b : bindings) {
			if (b.bindingClass != cls || b.space != space)
				continue;
			if (slot < b.reg)
				continue;
			if (b.count == 0 || slot - b.reg < b.count)
				return &b;
		}
		return nullptr;
	}
};

inline const char *BindingClassName(BindingClass cls)
{
	switch (cls) {
	case BindingClass::CBV:     return "CBV";
	case BindingClass::SRV:     return "SRV";
	case BindingClass::UAV:     return "UAV";
	case BindingClass::Sampler: return "Sampler";
	default:                    return "Unknown";
	}
}

inline const char *ResourceKindName(ResourceKind kind)
{
	switch (kind) {
	case ResourceKind::Texture1D:               return "Texture1D";
	case ResourceKind::Texture2D:               return "Texture2D";
	case ResourceKind::Texture2DMS:             return "Texture2DMS";
	case ResourceKind::Texture3D:               return "Texture3D";
	case ResourceKind::TextureCube:             return "TextureCube";
	case ResourceKind::Texture1DArray:          return "Texture1DArray";
	case ResourceKind::Texture2DArray:          return "Texture2DArray";
	case ResourceKind::Texture2DMSArray:        return "Texture2DMSArray";
	case ResourceKind::TextureCubeArray:        return "TextureCubeArray";
	case ResourceKind::TypedBuffer:             return "TypedBuffer";
	case ResourceKind::RawBuffer:               return "RawBuffer";
	case ResourceKind::StructuredBuffer:        return "StructuredBuffer";
	case ResourceKind::CBuffer:                 return "CBuffer";
	case ResourceKind::Sampler:                 return "Sampler";
	case ResourceKind::TBuffer:                 return "TBuffer";
	case ResourceKind::RTAccelerationStructure: return "RTAccelerationStructure";
	case ResourceKind::FeedbackTexture2D:       return "FeedbackTexture2D";
	case ResourceKind::FeedbackTexture2DArray:  return "FeedbackTexture2DArray";
	default:                                    return "Unknown";
	}
}

inline bool IsTexture2dKind(ResourceKind kind)
{
	return kind == ResourceKind::Texture2D || kind == ResourceKind::Texture2DMS;
}

inline bool IsAnyTextureKind(ResourceKind kind)
{
	switch (kind) {
	case ResourceKind::Texture1D:
	case ResourceKind::Texture2D:
	case ResourceKind::Texture2DMS:
	case ResourceKind::Texture3D:
	case ResourceKind::TextureCube:
	case ResourceKind::Texture1DArray:
	case ResourceKind::Texture2DArray:
	case ResourceKind::Texture2DMSArray:
	case ResourceKind::TextureCubeArray:
		return true;
	default:
		return false;
	}
}

inline bool IsBufferKind(ResourceKind kind)
{
	return kind == ResourceKind::TypedBuffer ||
		kind == ResourceKind::RawBuffer ||
		kind == ResourceKind::StructuredBuffer ||
		kind == ResourceKind::TBuffer;
}

inline void PopulateLayoutMasks(ShaderResourceLayout &layout)
{
	layout.srvTexture2dMask = 0;
	layout.srvTextureMask = 0;
	layout.srvBufferMask = 0;
	layout.uavBufferMask = 0;
	layout.cbvMask = 0;

	for (const auto &b : layout.bindings) {
		if (b.space != 0 || b.reg >= 64)
			continue;
		const uint32_t limit = b.count == 0 ? 64u :
			(b.reg + b.count < b.reg || b.reg + b.count > 64u ? 64u : b.reg + b.count);
		uint64_t bits = 0;
		for (uint32_t r = b.reg; r < limit; ++r)
			bits |= uint64_t{1} << r;

		if (b.bindingClass == BindingClass::SRV) {
			if (IsTexture2dKind(b.kind))
				layout.srvTexture2dMask |= bits;
			if (IsAnyTextureKind(b.kind))
				layout.srvTextureMask |= bits;
			if (IsBufferKind(b.kind))
				layout.srvBufferMask |= bits;
		} else if (b.bindingClass == BindingClass::UAV) {
			if (IsBufferKind(b.kind))
				layout.uavBufferMask |= bits;
		} else if (b.bindingClass == BindingClass::CBV) {
			layout.cbvMask |= bits;
		}
	}
}

namespace detail {

inline bool FindDxbcChunk(
	const uint8_t *bytes, size_t size, uint32_t targetFourCC,
	const uint8_t **payloadOut, size_t *payloadSizeOut)
{
	if (!bytes || size < 32 || std::memcmp(bytes, "DXBC", 4) != 0)
		return false;
	uint32_t chunkCount = 0;
	if (!dx12_shader_parse::ReadU32LE(bytes, size, 28, &chunkCount))
		return false;
	// Guard against absurdly large chunk counts in malformed blobs.
	if (chunkCount > (size - 32) / sizeof(uint32_t))
		return false;

	for (uint32_t i = 0; i < chunkCount; ++i) {
		uint32_t chunkOffset = 0;
		if (!dx12_shader_parse::ReadU32LE(bytes, size, 32 + sizeof(uint32_t) * i, &chunkOffset))
			return false;
		if (chunkOffset > size || size - chunkOffset < 8)
			continue;
		uint32_t fourCC = 0;
		uint32_t chunkSize = 0;
		std::memcpy(&fourCC, bytes + chunkOffset, sizeof(fourCC));
		std::memcpy(&chunkSize, bytes + chunkOffset + 4, sizeof(chunkSize));
		if (fourCC != targetFourCC)
			continue;
		const size_t dataOffset = static_cast<size_t>(chunkOffset) + 8;
		if (chunkSize > size - dataOffset)
			return false;
		*payloadOut = bytes + dataOffset;
		*payloadSizeOut = chunkSize;
		return true;
	}
	return false;
}

inline BindingClass MapPsvResourceType(uint32_t resType)
{
	// DXC DxilPipelineStateValidation.h PSVResourceType:
	// 1=Sampler, 2=CBV, 3=SRVTyped, 4=SRVRaw, 5=SRVStructured,
	// 6=UAVTyped, 7=UAVRaw, 8=UAVStructured, 9=UAVStructuredWithCounter
	switch (resType) {
	case 1: return BindingClass::Sampler;
	case 2: return BindingClass::CBV;
	case 3:
	case 4:
	case 5: return BindingClass::SRV;
	case 6:
	case 7:
	case 8:
	case 9: return BindingClass::UAV;
	default: return BindingClass::Unknown;
	}
}

inline ResourceKind FallbackKindFromPsvType(uint32_t resType)
{
	switch (resType) {
	case 1: return ResourceKind::Sampler;
	case 2: return ResourceKind::CBuffer;
	case 4:
	case 7: return ResourceKind::RawBuffer;
	case 5:
	case 8:
	case 9: return ResourceKind::StructuredBuffer;
	default: return ResourceKind::Unknown;
	}
}

inline ResourceKind MapPsvResourceKind(uint32_t resKind)
{
	// DXC DXIL::ResourceKind (PSVResourceBindInfo1::ResKind): 1..18.
	if (resKind >= 1 && resKind <= static_cast<uint32_t>(ResourceKind::FeedbackTexture2DArray))
		return static_cast<ResourceKind>(resKind);
	return ResourceKind::Unknown;
}

inline bool ParsePsv0Payload(
	const uint8_t *payload, size_t size, ShaderResourceLayout *out, bool *hasKindField)
{
	if (!payload || size < 8 || !out)
		return false;
	uint32_t runtimeInfoSize = 0;
	if (!dx12_shader_parse::ReadU32LE(payload, size, 0, &runtimeInfoSize))
		return false;
	if (runtimeInfoSize > size - 4)
		return false;
	const size_t resHeaderOffset = static_cast<size_t>(4) + runtimeInfoSize;
	uint32_t resourceCount = 0;
	if (!dx12_shader_parse::ReadU32LE(payload, size, resHeaderOffset, &resourceCount))
		return false;

	out->bindings.clear();
	out->source = "psv0";
	if (hasKindField)
		*hasKindField = false;

	if (resourceCount == 0) {
		if (hasKindField)
			*hasKindField = true;
		PopulateLayoutMasks(*out);
		return true;
	}

	uint32_t bindInfoSize = 0;
	if (!dx12_shader_parse::ReadU32LE(payload, size, resHeaderOffset + 4, &bindInfoSize))
		return false;
	if (bindInfoSize < 16)
		return false;
	const size_t arrayOffset = resHeaderOffset + 8;
	if (arrayOffset > size)
		return false;
	const size_t available = size - arrayOffset;
	if (resourceCount > available / bindInfoSize)
		return false;

	const bool hasV1 = bindInfoSize >= 24;
	if (hasKindField)
		*hasKindField = hasV1;
	out->bindings.reserve(resourceCount);

	for (uint32_t i = 0; i < resourceCount; ++i) {
		const size_t entryOff = arrayOffset + static_cast<size_t>(i) * bindInfoSize;
		uint32_t resType = 0, space = 0, lower = 0, upper = 0;
		if (!dx12_shader_parse::ReadU32LE(payload, size, entryOff + 0, &resType) ||
			!dx12_shader_parse::ReadU32LE(payload, size, entryOff + 4, &space) ||
			!dx12_shader_parse::ReadU32LE(payload, size, entryOff + 8, &lower) ||
			!dx12_shader_parse::ReadU32LE(payload, size, entryOff + 12, &upper))
			return false;

		ResourceBinding b{};
		b.bindingClass = MapPsvResourceType(resType);
		if (b.bindingClass == BindingClass::Unknown)
			continue;
		b.space = space;
		b.reg = lower;
		if (upper == 0xFFFFFFFFu) {
			b.count = 0;
		} else if (upper >= lower) {
			const uint64_t span = static_cast<uint64_t>(upper) - static_cast<uint64_t>(lower) + 1ull;
			b.count = span > 0xFFFFFFFFull ? 0u : static_cast<uint32_t>(span);
		} else {
			b.count = 1;
		}

		if (hasV1) {
			uint32_t resKind = 0;
			dx12_shader_parse::ReadU32LE(payload, size, entryOff + 16, &resKind);
			b.kind = MapPsvResourceKind(resKind);
		}
		if (b.kind == ResourceKind::Unknown)
			b.kind = FallbackKindFromPsvType(resType);

		out->bindings.push_back(b);
	}
	PopulateLayoutMasks(*out);
	return true;
}

inline ResourceKind MapRdefDimension(uint32_t inputType, uint32_t dim)
{
	// D3D_SHADER_INPUT_TYPE
	if (inputType == 0) return ResourceKind::CBuffer;
	if (inputType == 1) return ResourceKind::TBuffer;
	if (inputType == 3) return ResourceKind::Sampler;
	if (inputType == 5 || inputType == 6 || inputType == 9 || inputType == 10 || inputType == 11)
		return ResourceKind::StructuredBuffer;
	if (inputType == 7 || inputType == 8)
		return ResourceKind::RawBuffer;

	// D3D_SRV_DIMENSION for typed SRV (2) / typed UAV (4)
	switch (dim) {
	case 1:  return ResourceKind::TypedBuffer;       // D3D_SRV_DIMENSION_BUFFER
	case 2:  return ResourceKind::Texture1D;         // D3D_SRV_DIMENSION_TEXTURE1D
	case 3:  return ResourceKind::Texture1DArray;    // D3D_SRV_DIMENSION_TEXTURE1DARRAY
	case 4:  return ResourceKind::Texture2D;         // D3D_SRV_DIMENSION_TEXTURE2D
	case 5:  return ResourceKind::Texture2DArray;    // D3D_SRV_DIMENSION_TEXTURE2DARRAY
	case 6:  return ResourceKind::Texture2DMS;       // D3D_SRV_DIMENSION_TEXTURE2DMS
	case 7:  return ResourceKind::Texture2DMSArray;  // D3D_SRV_DIMENSION_TEXTURE2DMSARRAY
	case 8:  return ResourceKind::Texture3D;         // D3D_SRV_DIMENSION_TEXTURE3D
	case 9:  return ResourceKind::TextureCube;       // D3D_SRV_DIMENSION_TEXTURECUBE
	case 10: return ResourceKind::TextureCubeArray;  // D3D_SRV_DIMENSION_TEXTURECUBEARRAY
	case 11: return ResourceKind::RawBuffer;         // D3D_SRV_DIMENSION_BUFFEREX
	default: return ResourceKind::Unknown;
	}
}

inline BindingClass MapRdefInputType(uint32_t inputType)
{
	switch (inputType) {
	case 0: return BindingClass::CBV;
	case 1:
	case 2:
	case 5:
	case 7: return BindingClass::SRV;
	case 3: return BindingClass::Sampler;
	case 4:
	case 6:
	case 8:
	case 9:
	case 10:
	case 11: return BindingClass::UAV;
	default: return BindingClass::Unknown;
	}
}

inline bool ParseRdefPayload(const uint8_t *payload, size_t size, ShaderResourceLayout *out)
{
	if (!payload || size < 28 || !out)
		return false;
	uint32_t resCount = 0, resOffset = 0, versionAndType = 0;
	if (!dx12_shader_parse::ReadU32LE(payload, size, 8, &resCount) ||
		!dx12_shader_parse::ReadU32LE(payload, size, 12, &resOffset) ||
		!dx12_shader_parse::ReadU32LE(payload, size, 16, &versionAndType))
		return false;

	const uint32_t major = (versionAndType >> 8) & 0xFFu;
	const uint32_t minor = versionAndType & 0xFFu;
	const bool isSm51OrNewer = (major > 5) || (major == 5 && minor >= 1);
	const size_t entrySize = isSm51OrNewer ? 40u : 32u;

	out->bindings.clear();
	out->source = "rdef";
	if (resCount == 0) {
		PopulateLayoutMasks(*out);
		return true;
	}
	if (resOffset > size || resCount > (size - resOffset) / entrySize)
		return false;

	out->bindings.reserve(resCount);
	for (uint32_t i = 0; i < resCount; ++i) {
		const size_t off = static_cast<size_t>(resOffset) + static_cast<size_t>(i) * entrySize;
		uint32_t inputType = 0, dim = 0, bindPoint = 0, bindCount = 0;
		if (!dx12_shader_parse::ReadU32LE(payload, size, off + 4, &inputType) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 12, &dim) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 20, &bindPoint) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 24, &bindCount))
			return false;
		uint32_t space = 0;
		if (isSm51OrNewer)
			dx12_shader_parse::ReadU32LE(payload, size, off + 32, &space);

		ResourceBinding b{};
		b.bindingClass = MapRdefInputType(inputType);
		if (b.bindingClass == BindingClass::Unknown)
			continue;
		b.kind = MapRdefDimension(inputType, dim);
		b.space = space;
		b.reg = bindPoint;
		b.count = bindCount; // 0 = unbounded in SM5.1
		out->bindings.push_back(b);
	}
	PopulateLayoutMasks(*out);
	return true;
}

} // namespace detail

inline bool ParseShaderResourceLayout(const void *data, size_t size, ShaderResourceLayout *out)
{
	if (!data || size < 32 || !out)
		return false;
	const auto *bytes = static_cast<const uint8_t *>(data);

	ShaderResourceLayout psvLayout;
	bool psvOk = false;
	bool psvHasKind = false;
	const uint8_t *psvPayload = nullptr;
	size_t psvSize = 0;
	if (detail::FindDxbcChunk(bytes, size, dx12_shader_parse::MakeFourCC('P', 'S', 'V', '0'),
		&psvPayload, &psvSize)) {
		psvOk = detail::ParsePsv0Payload(psvPayload, psvSize, &psvLayout, &psvHasKind);
	}
	if (psvOk && psvHasKind) {
		*out = std::move(psvLayout);
		return true;
	}

	ShaderResourceLayout rdefLayout;
	const uint8_t *rdefPayload = nullptr;
	size_t rdefSize = 0;
	if (detail::FindDxbcChunk(bytes, size, dx12_shader_parse::MakeFourCC('R', 'D', 'E', 'F'),
		&rdefPayload, &rdefSize) &&
		detail::ParseRdefPayload(rdefPayload, rdefSize, &rdefLayout)) {
		*out = std::move(rdefLayout);
		return true;
	}

	if (psvOk) {
		*out = std::move(psvLayout);
		return true;
	}
	return false;
}

} // namespace dx12_shader_reflection

// Process-wide shader reflection cache (populated once per unique shader hash at PSO creation).
void DX12RegisterShaderResourceLayout(uint64_t shaderHash, const void *bytecode, size_t bytecodeLength);
std::shared_ptr<const dx12_shader_reflection::ShaderResourceLayout> DX12GetShaderResourceLayout(uint64_t shaderHash);

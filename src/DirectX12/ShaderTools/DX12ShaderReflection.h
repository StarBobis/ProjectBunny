#pragma once

// Static DXIL/DXBC shader resource binding reflection (PSV0 + RDEF).
// Pure C++ container parser with zero external DLL dependencies (no dxcompiler.dll
// or d3dcompiler_47.dll needed). Parsed once per unique shader hash at PSO creation.

#include <array>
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

enum class CbAccessType : uint8_t
{
	None = 0,
	ImmediateIndexed = 1,
	DynamicIndexed = 2
};

enum class SrvBindingType : uint8_t
{
	None = 0,
	Typed = 1,
	Structured = 2,
	Raw = 3
};

struct CbSlotInfo
{
	CbAccessType type = CbAccessType::None;
	uint32_t sizeInFloat4s = 0;
};

struct SrvSlotInfo
{
	SrvBindingType type = SrvBindingType::None;
	uint32_t stride = 0;
	uint32_t dimension = 0; // D3D_SRV_DIMENSION
};

struct SlotRangeSummary
{
	uint32_t first = 0;
	uint32_t last = 0;
	uint32_t count = 0;

	void Include(uint32_t slot)
	{
		if (count == 0) {
			first = slot;
			last = slot;
		} else {
			if (slot < first) first = slot;
			if (slot > last) last = slot;
		}
		++count;
	}
};

struct ShaderResourceLayout
{
	std::string source; // "psv0", "rdef", "dxbc", or ""
	std::vector<ResourceBinding> bindings;

	// Space-0 fast bitmasks for registers 0..63.
	uint64_t srvTexture2dMask = 0;
	uint64_t srvTextureMask = 0;
	uint64_t srvBufferMask = 0;
	uint64_t uavBufferMask = 0;
	uint64_t cbvMask = 0;

	// Per-slot DX11-compatible reflection metadata (space 0, CB 0..13, SRV 0..127).
	std::array<CbSlotInfo, 14> cbSlots{};
	std::array<SrvSlotInfo, 128> srvSlots{};
	SlotRangeSummary cbRange{};
	SlotRangeSummary srvRange{};
	bool hasDetailedSlotBindings = false;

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

inline uint32_t ResourceKindToSrvDimension(ResourceKind kind)
{
	switch (kind) {
	case ResourceKind::TypedBuffer:
	case ResourceKind::StructuredBuffer:
	case ResourceKind::TBuffer:          return 1u;  // D3D_SRV_DIMENSION_BUFFER
	case ResourceKind::Texture1D:        return 2u;  // D3D_SRV_DIMENSION_TEXTURE1D
	case ResourceKind::Texture1DArray:   return 3u;  // D3D_SRV_DIMENSION_TEXTURE1DARRAY
	case ResourceKind::Texture2D:        return 4u;  // D3D_SRV_DIMENSION_TEXTURE2D
	case ResourceKind::Texture2DArray:   return 5u;  // D3D_SRV_DIMENSION_TEXTURE2DARRAY
	case ResourceKind::Texture2DMS:      return 6u;  // D3D_SRV_DIMENSION_TEXTURE2DMS
	case ResourceKind::Texture2DMSArray: return 7u;  // D3D_SRV_DIMENSION_TEXTURE2DMSARRAY
	case ResourceKind::Texture3D:        return 8u;  // D3D_SRV_DIMENSION_TEXTURE3D
	case ResourceKind::TextureCube:      return 9u;  // D3D_SRV_DIMENSION_TEXTURECUBE
	case ResourceKind::TextureCubeArray: return 10u; // D3D_SRV_DIMENSION_TEXTURECUBEARRAY
	case ResourceKind::RawBuffer:        return 11u; // D3D_SRV_DIMENSION_BUFFEREX
	default:                             return 0u;  // D3D_SRV_DIMENSION_UNKNOWN
	}
}

inline void FinalizeSlotSummaries(ShaderResourceLayout &layout)
{
	layout.cbRange = {};
	layout.srvRange = {};
	for (uint32_t slot = 0; slot < layout.cbSlots.size(); ++slot) {
		if (layout.cbSlots[slot].type != CbAccessType::None)
			layout.cbRange.Include(slot);
	}
	for (uint32_t slot = 0; slot < layout.srvSlots.size(); ++slot) {
		if (layout.srvSlots[slot].type != SrvBindingType::None)
			layout.srvRange.Include(slot);
	}
}

inline void PopulateFallbackSlotBindingsFromBindings(ShaderResourceLayout &layout)
{
	for (const auto &b : layout.bindings) {
		if (b.space != 0)
			continue;
		if (b.bindingClass == BindingClass::CBV) {
			const uint32_t count = b.count == 0 ? 1u : b.count;
			for (uint32_t i = 0; i < count && b.reg + i < layout.cbSlots.size(); ++i) {
				auto &slot = layout.cbSlots[b.reg + i];
				if (slot.type == CbAccessType::None)
					slot.type = CbAccessType::ImmediateIndexed;
			}
		} else if (b.bindingClass == BindingClass::SRV) {
			const uint32_t count = b.count == 0 ? 1u : b.count;
			for (uint32_t i = 0; i < count && b.reg + i < layout.srvSlots.size(); ++i) {
				auto &slot = layout.srvSlots[b.reg + i];
				if (slot.type == SrvBindingType::None) {
					if (b.kind == ResourceKind::RawBuffer)
						slot.type = SrvBindingType::Raw;
					else if (b.kind == ResourceKind::StructuredBuffer)
						slot.type = SrvBindingType::Structured;
					else
						slot.type = SrvBindingType::Typed;
				}
				if (slot.dimension == 0)
					slot.dimension = ResourceKindToSrvDimension(b.kind);
			}
		}
	}
	layout.hasDetailedSlotBindings = true;
	FinalizeSlotSummaries(layout);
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

inline uint32_t DxbcDimensionToSrvDimension(uint32_t dxbcDim)
{
	switch (dxbcDim) {
	case 1:  return 1u;  // BUFFER -> D3D_SRV_DIMENSION_BUFFER
	case 2:  return 2u;  // TEXTURE1D -> D3D_SRV_DIMENSION_TEXTURE1D
	case 3:  return 4u;  // TEXTURE2D -> D3D_SRV_DIMENSION_TEXTURE2D
	case 4:  return 6u;  // TEXTURE2DMS -> D3D_SRV_DIMENSION_TEXTURE2DMS
	case 5:  return 8u;  // TEXTURE3D -> D3D_SRV_DIMENSION_TEXTURE3D
	case 6:  return 9u;  // TEXTURECUBE -> D3D_SRV_DIMENSION_TEXTURECUBE
	case 7:  return 3u;  // TEXTURE1DARRAY -> D3D_SRV_DIMENSION_TEXTURE1DARRAY
	case 8:  return 5u;  // TEXTURE2DARRAY -> D3D_SRV_DIMENSION_TEXTURE2DARRAY
	case 9:  return 7u;  // TEXTURE2DMSARRAY -> D3D_SRV_DIMENSION_TEXTURE2DMSARRAY
	case 10: return 10u; // TEXTURECUBEARRAY -> D3D_SRV_DIMENSION_TEXTURECUBEARRAY
	case 11: return 11u; // RAW_BUFFER -> D3D_SRV_DIMENSION_BUFFEREX
	case 12: return 1u;  // STRUCTURED_BUFFER -> D3D_SRV_DIMENSION_BUFFER
	default: return 0u;
	}
}

inline ResourceKind DxbcDimensionToResourceKind(uint32_t dxbcDim)
{
	switch (dxbcDim) {
	case 1:  return ResourceKind::TypedBuffer;
	case 2:  return ResourceKind::Texture1D;
	case 3:  return ResourceKind::Texture2D;
	case 4:  return ResourceKind::Texture2DMS;
	case 5:  return ResourceKind::Texture3D;
	case 6:  return ResourceKind::TextureCube;
	case 7:  return ResourceKind::Texture1DArray;
	case 8:  return ResourceKind::Texture2DArray;
	case 9:  return ResourceKind::Texture2DMSArray;
	case 10: return ResourceKind::TextureCubeArray;
	case 11: return ResourceKind::RawBuffer;
	case 12: return ResourceKind::StructuredBuffer;
	default: return ResourceKind::Unknown;
	}
}

inline bool ParseDxbcProgramSlotBindings(const uint8_t *payload, size_t size, ShaderResourceLayout *out)
{
	if (!payload || size < 8 || (size % 4) != 0 || !out)
		return false;
	uint32_t version = 0, wordCount = 0;
	if (!dx12_shader_parse::ReadU32LE(payload, size, 0, &version) ||
		!dx12_shader_parse::ReadU32LE(payload, size, 4, &wordCount))
		return false;
	const uint32_t major = (version >> 4) & 0xFu;
	const uint32_t minor = version & 0xFu;
	if (!((major == 4 && minor <= 1) || (major == 5 && minor <= 1)))
		return false;
	const bool isSm51 = (major == 5 && minor == 1);
	if (wordCount < 2 || wordCount > size / 4)
		return false;

	auto readWord = [&](size_t idx, uint32_t &val) -> bool {
		if (idx >= wordCount)
			return false;
		std::memcpy(&val, payload + idx * 4, sizeof(val));
		return true;
	};

	std::array<CbSlotInfo, 14> cbSlots{};
	std::array<SrvSlotInfo, 128> srvSlots{};
	std::vector<ResourceBinding> fallbackBindings;
	const bool collectBindings = out->bindings.empty();
	size_t cursor = 2;
	while (cursor < wordCount) {
		uint32_t token = 0;
		if (!readWord(cursor, token))
			return false;
		const uint32_t opcode = token & 0x7FFu;
		uint32_t length = (token >> 24) & 0x7Fu;
		if (opcode == 53u) { // D3D10_SB_OPCODE_CUSTOMDATA
			if (!readWord(cursor + 1, length) || length < 2 || length > wordCount - cursor)
				return false;
			cursor += length;
			continue;
		}
		if (!length || length > wordCount - cursor)
			return false;
		const bool isCb = (opcode == 89u);          // D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER
		const bool isTyped = (opcode == 88u);       // D3D10_SB_OPCODE_DCL_RESOURCE
		const bool isRaw = (opcode == 161u);        // D3D11_SB_OPCODE_DCL_RESOURCE_RAW
		const bool isStructured = (opcode == 162u); // D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED
		const bool isUavTyped = (opcode == 156u);   // D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED
		const bool isUavRaw = (opcode == 157u);     // D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_RAW
		const bool isUavStruct = (opcode == 158u);  // D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED
		const bool isUav = isUavTyped || isUavRaw || isUavStruct;
		if (isCb || isTyped || isRaw || isStructured || (collectBindings && isUav)) {
			size_t opPos = cursor + 1;
			const size_t instEnd = cursor + length;
			uint32_t ext = token;
			while (ext & 0x80000000u) {
				if (opPos >= instEnd || !readWord(opPos++, ext))
					return false;
			}
			uint32_t operand = 0;
			if (opPos >= instEnd || !readWord(opPos++, operand))
				return false;
			ext = operand;
			while (ext & 0x80000000u) {
				if (opPos >= instEnd || !readWord(opPos++, ext))
					return false;
			}
			const uint32_t opType = (operand >> 12) & 0xFFu;
			const uint32_t dims = (operand >> 20) & 0x3u;
			const uint32_t rep0 = (operand >> 22) & 0x7u;
			const uint32_t rep1 = (operand >> 25) & 0x7u;
			const uint32_t rep2 = (operand >> 28) & 0x7u;
			const uint32_t expectedOpType = isCb ? 8u : (isUav ? 30u : 7u);
			uint32_t lowerBound = 0;
			uint32_t upperBound = 0;
			uint32_t extra = 0;
			uint32_t space = 0;
			if (isSm51) {
				if (opType != expectedOpType || dims != 3u || rep0 != 0u || rep1 != 0u || rep2 != 0u)
					return false;
				uint32_t rangeId = 0;
				if (opPos >= instEnd || !readWord(opPos++, rangeId) ||
					opPos >= instEnd || !readWord(opPos++, lowerBound) ||
					opPos >= instEnd || !readWord(opPos++, upperBound))
					return false;
				if (isCb || isStructured || isTyped || isUavTyped || isUavStruct) {
					if (opPos >= instEnd || !readWord(opPos++, extra))
						return false;
				}
				if (opPos >= instEnd || !readWord(opPos++, space))
					return false;
			} else {
				const uint32_t expectedDims = isCb ? 2u : 1u;
				if (opType != expectedOpType || dims != expectedDims || rep0 != 0u || (isCb && rep1 != 0u))
					return false;
				if (opPos >= instEnd || !readWord(opPos++, lowerBound))
					return false;
				upperBound = lowerBound;
				if (isCb || isStructured || isTyped || isUavTyped || isUavStruct) {
					if (opPos >= instEnd || !readWord(opPos++, extra))
						return false;
				}
			}

			const uint32_t bindCount = (upperBound == 0xFFFFFFFFu) ? 0u :
				(upperBound >= lowerBound ? (upperBound - lowerBound + 1u) : 1u);
			const uint32_t slotSpan = (upperBound == 0xFFFFFFFFu) ? 1u : bindCount;

			if (collectBindings) {
				ResourceBinding b{};
				b.space = space;
				b.reg = lowerBound;
				b.count = bindCount;
				if (isCb) {
					b.bindingClass = BindingClass::CBV;
					b.kind = ResourceKind::CBuffer;
				} else if (isUav) {
					b.bindingClass = BindingClass::UAV;
					b.kind = isUavRaw ? ResourceKind::RawBuffer :
						(isUavStruct ? ResourceKind::StructuredBuffer :
							DxbcDimensionToResourceKind((token >> 11) & 0x1Fu));
				} else {
					b.bindingClass = BindingClass::SRV;
					b.kind = isRaw ? ResourceKind::RawBuffer :
						(isStructured ? ResourceKind::StructuredBuffer :
							DxbcDimensionToResourceKind((token >> 11) & 0x1Fu));
				}
				fallbackBindings.push_back(b);
			}

			if (space == 0 && isCb) {
				const CbAccessType accessType = ((token >> 11) & 1u) ?
					CbAccessType::DynamicIndexed : CbAccessType::ImmediateIndexed;
				if (!isSm51 && lowerBound >= cbSlots.size())
					return false;
				for (uint32_t k = 0; k < slotSpan && lowerBound + k < cbSlots.size(); ++k) {
					cbSlots[lowerBound + k].sizeInFloat4s = extra;
					cbSlots[lowerBound + k].type = accessType;
				}
			} else if (space == 0 && !isUav) {
				const SrvBindingType srvType = isTyped ? SrvBindingType::Typed :
					(isRaw ? SrvBindingType::Raw : SrvBindingType::Structured);
				const uint32_t srvDim = isTyped ?
					DxbcDimensionToSrvDimension((token >> 11) & 0x1Fu) :
					(isRaw ? 11u : 1u);
				if (srvDim == 0)
					return false;
				if (!isSm51 && lowerBound >= srvSlots.size())
					return false;
				for (uint32_t k = 0; k < slotSpan && lowerBound + k < srvSlots.size(); ++k) {
					srvSlots[lowerBound + k].type = srvType;
					srvSlots[lowerBound + k].dimension = srvDim;
					srvSlots[lowerBound + k].stride = isStructured ? extra : 0u;
				}
			}
		}
		cursor += length;
	}
	if (cursor != wordCount)
		return false;
	if (collectBindings && !fallbackBindings.empty()) {
		out->bindings = std::move(fallbackBindings);
		PopulateLayoutMasks(*out);
	}
	out->cbSlots = cbSlots;
	out->srvSlots = srvSlots;
	out->hasDetailedSlotBindings = true;
	FinalizeSlotSummaries(*out);
	return true;
}

struct DxilCbRangeInfo
{
	uint32_t space = 0;
	uint32_t lowerBound = 0;
	uint32_t span = 1;
};

inline std::string_view TakeDxilMetadataToken(std::string_view &args)
{
	while (!args.empty() && (args.front() == ' ' || args.front() == '\t'))
		args.remove_prefix(1);
	size_t depth = 0;
	bool quoted = false;
	bool escaped = false;
	for (size_t i = 0; i < args.size(); ++i) {
		const char ch = args[i];
		if (escaped) {
			escaped = false;
		} else if (quoted && ch == '\\') {
			escaped = true;
		} else if (ch == '"') {
			quoted = !quoted;
		} else if (!quoted) {
			if (ch == '{' || ch == '<' || ch == '(' || ch == '[') {
				++depth;
			} else if (ch == '}' || ch == '>' || ch == ')' || ch == ']') {
				if (depth > 0)
					--depth;
			} else if (ch == ',' && depth == 0) {
				const auto tok = args.substr(0, i);
				args.remove_prefix(i + 1);
				while (!args.empty() && (args.front() == ' ' || args.front() == '\t'))
					args.remove_prefix(1);
				return tok;
			}
		}
	}
	const auto tok = args;
	args = {};
	return tok;
}

inline bool ParseDxilIntOperand(std::string_view tok, uint32_t *out)
{
	if (!out)
		return false;
	while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t'))
		tok.remove_prefix(1);
	if (tok.starts_with("i32 "))
		tok.remove_prefix(4);
	else if (tok.starts_with("i8 "))
		tok.remove_prefix(3);
	while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t'))
		tok.remove_prefix(1);
	if (tok.empty())
		return false;
	bool negative = false;
	if (tok.front() == '-') {
		negative = true;
		tok.remove_prefix(1);
	}
	if (tok.empty() || tok.front() < '0' || tok.front() > '9')
		return false;
	uint64_t val = 0;
	for (char c : tok) {
		if (c < '0' || c > '9')
			break;
		val = val * 10u + static_cast<uint64_t>(c - '0');
	}
	*out = negative ? static_cast<uint32_t>(0u - static_cast<uint32_t>(val)) : static_cast<uint32_t>(val);
	return true;
}

inline bool SupplementDxilSlotDetailsFromListing(std::string_view listing, ShaderResourceLayout *out)
{
	if (listing.empty() || !out)
		return false;

	std::vector<std::pair<std::string_view, std::string_view>> mdList;
	mdList.reserve(64);
	std::string_view scan = listing;
	while (!scan.empty()) {
		const size_t eol = scan.find_first_of("\r\n");
		std::string_view line = scan.substr(0, eol);
		scan.remove_prefix(eol == std::string_view::npos ? scan.size() : eol + 1);
		while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
			line.remove_suffix(1);
		if (line.starts_with('!') && line.ends_with('}')) {
			const size_t eq = line.find(" = !{");
			if (eq != std::string_view::npos)
				mdList.emplace_back(line.substr(0, eq), line.substr(eq + 5, line.size() - eq - 6));
		}
	}
	auto findMd = [&](std::string_view key) -> std::string_view {
		for (const auto &[k, v] : mdList) {
			if (k == key)
				return v;
		}
		return {};
	};

	const std::string_view resRoot = findMd("!dx.resources");
	if (resRoot.empty())
		return false;
	std::string_view resTuple = findMd(resRoot);
	if (resTuple.empty())
		return false;

	const std::string_view srvGroupKey = TakeDxilMetadataToken(resTuple);
	const std::string_view uavGroupKey = TakeDxilMetadataToken(resTuple);
	(void)uavGroupKey;
	const std::string_view cbvGroupKey = TakeDxilMetadataToken(resTuple);

	bool changed = false;

	// Parse SRVs (group 0): populate missing structured strides, types, and dimensions for space 0.
	if (!srvGroupKey.empty() && srvGroupKey != "null") {
		std::string_view entries = findMd(srvGroupKey);
		while (!entries.empty()) {
			const std::string_view entryKey = TakeDxilMetadataToken(entries);
			std::string_view rec = findMd(entryKey);
			if (rec.empty())
				continue;
			const auto rangeIdTok = TakeDxilMetadataToken(rec);
			const auto typeTok = TakeDxilMetadataToken(rec);
			const auto nameTok = TakeDxilMetadataToken(rec);
			const auto spaceTok = TakeDxilMetadataToken(rec);
			const auto lbTok = TakeDxilMetadataToken(rec);
			const auto sizeTok = TakeDxilMetadataToken(rec);
			const auto kindTok = TakeDxilMetadataToken(rec);
			(void)rangeIdTok; (void)typeTok; (void)nameTok;
			uint32_t space = 0, lb = 0, rangeSize = 1, resKindVal = 0;
			if (!ParseDxilIntOperand(spaceTok, &space) ||
				!ParseDxilIntOperand(lbTok, &lb) ||
				!ParseDxilIntOperand(sizeTok, &rangeSize) ||
				!ParseDxilIntOperand(kindTok, &resKindVal))
				continue;
			std::string_view lastOp;
			while (!rec.empty())
				lastOp = TakeDxilMetadataToken(rec);
			uint32_t stride = 0;
			if (!lastOp.empty() && lastOp != "null") {
				std::string_view props = findMd(lastOp);
				while (!props.empty()) {
					const auto tag = TakeDxilMetadataToken(props);
					const auto val = TakeDxilMetadataToken(props);
					uint32_t tagNum = 0, valNum = 0;
					if (ParseDxilIntOperand(tag, &tagNum) && tagNum == 1u &&
						ParseDxilIntOperand(val, &valNum)) {
						stride = valNum;
					}
				}
			}
			if (space != 0)
				continue;
			const ResourceKind kind = MapPsvResourceKind(resKindVal);
			const uint32_t span = (rangeSize == 0 || rangeSize == 0xFFFFFFFFu) ? 1u : rangeSize;
			const SrvBindingType srvType = kind == ResourceKind::StructuredBuffer ? SrvBindingType::Structured :
				(kind == ResourceKind::RawBuffer ? SrvBindingType::Raw : SrvBindingType::Typed);
			const uint32_t srvDim = ResourceKindToSrvDimension(kind);
			for (uint32_t k = 0; k < span && lb + k < out->srvSlots.size(); ++k) {
				auto &slot = out->srvSlots[lb + k];
				if (slot.type == SrvBindingType::None)
					slot.type = srvType;
				if (slot.dimension == 0 && srvDim != 0)
					slot.dimension = srvDim;
				if (slot.stride == 0 && stride != 0)
					slot.stride = stride;
				changed = true;
			}
		}
	}

	// Parse CBVs (group 2): populate missing sizeInFloat4s and map rangeId -> slot span.
	std::vector<std::pair<uint32_t, DxilCbRangeInfo>> cbByRangeId;
	if (!cbvGroupKey.empty() && cbvGroupKey != "null") {
		std::string_view entries = findMd(cbvGroupKey);
		while (!entries.empty()) {
			const std::string_view entryKey = TakeDxilMetadataToken(entries);
			std::string_view rec = findMd(entryKey);
			if (rec.empty())
				continue;
			const auto rangeIdTok = TakeDxilMetadataToken(rec);
			const auto typeTok = TakeDxilMetadataToken(rec);
			const auto nameTok = TakeDxilMetadataToken(rec);
			const auto spaceTok = TakeDxilMetadataToken(rec);
			const auto lbTok = TakeDxilMetadataToken(rec);
			const auto rangeSizeTok = TakeDxilMetadataToken(rec);
			const auto byteSizeTok = TakeDxilMetadataToken(rec);
			(void)typeTok; (void)nameTok;
			uint32_t rangeId = 0, space = 0, lb = 0, rangeSize = 1, byteSize = 0;
			if (!ParseDxilIntOperand(rangeIdTok, &rangeId) ||
				!ParseDxilIntOperand(spaceTok, &space) ||
				!ParseDxilIntOperand(lbTok, &lb) ||
				!ParseDxilIntOperand(rangeSizeTok, &rangeSize) ||
				!ParseDxilIntOperand(byteSizeTok, &byteSize))
				continue;
			const uint32_t span = (rangeSize == 0 || rangeSize == 0xFFFFFFFFu) ? 1u : rangeSize;
			cbByRangeId.push_back({ rangeId, DxilCbRangeInfo{ space, lb, span } });
			if (space != 0)
				continue;
			const uint32_t float4s = (byteSize + 15u) / 16u;
			for (uint32_t k = 0; k < span && lb + k < out->cbSlots.size(); ++k) {
				auto &slot = out->cbSlots[lb + k];
				if (slot.type == CbAccessType::None)
					slot.type = CbAccessType::ImmediateIndexed;
				if (slot.sizeInFloat4s == 0 && float4s > 0)
					slot.sizeInFloat4s = float4s;
				changed = true;
			}
		}
	}

	// Scan IR instructions to distinguish DynamicIndexed vs ImmediateIndexed CBVs.
	if (!cbByRangeId.empty()) {
		std::vector<std::pair<std::string_view, DxilCbRangeInfo>> handleToCb;
		auto findHandleCb = [&](std::string_view ssaName) -> const DxilCbRangeInfo * {
			for (const auto &[k, v] : handleToCb) {
				if (k == ssaName)
					return &v;
			}
			return nullptr;
		};
		auto markDynamic = [&](const DxilCbRangeInfo &info) {
			if (info.space != 0)
				return;
			for (uint32_t k = 0; k < info.span && info.lowerBound + k < out->cbSlots.size(); ++k) {
				out->cbSlots[info.lowerBound + k].type = CbAccessType::DynamicIndexed;
				changed = true;
			}
		};

		std::string_view ir = listing;
		while (!ir.empty()) {
			const size_t eol = ir.find_first_of("\r\n");
			std::string_view line = ir.substr(0, eol);
			ir.remove_prefix(eol == std::string_view::npos ? ir.size() : eol + 1);
			while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
				line.remove_prefix(1);
			if (line.empty() || line.front() == ';' || line.front() == '!')
				continue;

			const size_t eq = line.find(" = ");
			const std::string_view lhs = (eq != std::string_view::npos) ? line.substr(0, eq) : std::string_view{};
			if (!lhs.empty() && line.find("@dx.op.createHandle(") != std::string_view::npos) {
				const size_t lp = line.find("@dx.op.createHandle(");
				const size_t rp = line.rfind(')');
				if (rp > lp + 20) {
					std::string_view args = line.substr(lp + 20, rp - lp - 20);
					const auto opTok = TakeDxilMetadataToken(args);
					const auto clsTok = TakeDxilMetadataToken(args);
					const auto idTok = TakeDxilMetadataToken(args);
					(void)opTok;
					uint32_t cls = 0, rangeId = 0;
					if (ParseDxilIntOperand(clsTok, &cls) && cls == 2u &&
						ParseDxilIntOperand(idTok, &rangeId)) {
						for (const auto &[rid, info] : cbByRangeId) {
							if (rid == rangeId) {
								handleToCb.push_back({ lhs, info });
								break;
							}
						}
					}
				}
			} else if (!lhs.empty() && line.find("@dx.op.createHandleFromBinding(") != std::string_view::npos) {
				const size_t lbBrace = line.find("%dx.types.ResBind {");
				const size_t rbBrace = (lbBrace != std::string_view::npos) ? line.find('}', lbBrace) : std::string_view::npos;
				if (lbBrace != std::string_view::npos && rbBrace != std::string_view::npos && rbBrace > lbBrace + 19) {
					std::string_view bindArgs = line.substr(lbBrace + 19, rbBrace - lbBrace - 19);
					const auto lbTok = TakeDxilMetadataToken(bindArgs);
					const auto ubTok = TakeDxilMetadataToken(bindArgs);
					const auto spaceTok = TakeDxilMetadataToken(bindArgs);
					const auto clsTok = TakeDxilMetadataToken(bindArgs);
					uint32_t lb = 0, ub = 0, space = 0, cls = 0;
					if (ParseDxilIntOperand(lbTok, &lb) &&
						ParseDxilIntOperand(ubTok, &ub) &&
						ParseDxilIntOperand(spaceTok, &space) &&
						ParseDxilIntOperand(clsTok, &cls) && cls == 2u) {
						const uint32_t span = (ub == 0xFFFFFFFFu || ub < lb) ? 1u : (ub - lb + 1u);
						handleToCb.push_back({ lhs, DxilCbRangeInfo{ space, lb, span } });
					}
				}
			} else if (!lhs.empty() && line.find("@dx.op.annotateHandle(") != std::string_view::npos) {
				const size_t lp = line.find("@dx.op.annotateHandle(");
				const size_t rp = line.rfind(')');
				if (rp > lp + 22) {
					std::string_view args = line.substr(lp + 22, rp - lp - 22);
					const auto opTok = TakeDxilMetadataToken(args);
					std::string_view handleTok = TakeDxilMetadataToken(args);
					(void)opTok;
					const size_t pct = handleTok.find('%');
					if (pct != std::string_view::npos) {
						// Skip "%dx.types.Handle " prefix to get the SSA handle name
						const size_t sp = handleTok.find(' ', pct);
						if (sp != std::string_view::npos) {
							handleTok.remove_prefix(sp + 1);
							while (!handleTok.empty() && handleTok.front() == ' ')
								handleTok.remove_prefix(1);
							if (const auto *found = findHandleCb(handleTok))
								handleToCb.push_back({ lhs, *found });
						}
					}
				}
			} else if (line.find("@dx.op.cbufferLoad") != std::string_view::npos) {
				const size_t lp = line.find('(', line.find("@dx.op.cbufferLoad"));
				const size_t rp = line.rfind(')');
				if (lp != std::string_view::npos && rp != std::string_view::npos && rp > lp + 1) {
					std::string_view args = line.substr(lp + 1, rp - lp - 1);
					const auto opTok = TakeDxilMetadataToken(args);
					std::string_view handleTok = TakeDxilMetadataToken(args);
					std::string_view idxTok = TakeDxilMetadataToken(args);
					(void)opTok;
					if (idxTok.starts_with("i32 "))
						idxTok.remove_prefix(4);
					while (!idxTok.empty() && idxTok.front() == ' ')
						idxTok.remove_prefix(1);
					if (!idxTok.empty() && idxTok.front() == '%') {
						const size_t sp = handleTok.rfind(' ');
						if (sp != std::string_view::npos)
							handleTok.remove_prefix(sp + 1);
						if (const auto *found = findHandleCb(handleTok))
							markDynamic(*found);
					}
				}
			}
		}
	}

	if (changed) {
		out->hasDetailedSlotBindings = true;
		FinalizeSlotSummaries(*out);
	}
	return changed;
}

inline std::string_view ReadRdefCString(const uint8_t *payload, size_t size, uint32_t offset)
{
	if (!payload || offset >= size)
		return {};
	const char *start = reinterpret_cast<const char *>(payload + offset);
	const size_t maxLen = size - offset;
	const void *nul = std::memchr(start, '\0', maxLen);
	return nul ? std::string_view(start, static_cast<const char *>(nul) - start) : std::string_view{};
}

inline void SupplementSlotDetailsFromRdef(const uint8_t *payload, size_t size, ShaderResourceLayout *out)
{
	if (!payload || size < 28 || !out)
		return;
	uint32_t cbCount = 0, cbOffset = 0, resCount = 0, resOffset = 0, versionAndType = 0;
	if (!dx12_shader_parse::ReadU32LE(payload, size, 0, &cbCount) ||
		!dx12_shader_parse::ReadU32LE(payload, size, 4, &cbOffset) ||
		!dx12_shader_parse::ReadU32LE(payload, size, 8, &resCount) ||
		!dx12_shader_parse::ReadU32LE(payload, size, 12, &resOffset) ||
		!dx12_shader_parse::ReadU32LE(payload, size, 16, &versionAndType))
		return;

	const uint32_t major = (versionAndType >> 8) & 0xFFu;
	const uint32_t minor = versionAndType & 0xFFu;
	const bool isSm51OrNewer = (major > 5) || (major == 5 && minor >= 1);
	const size_t entrySize = isSm51OrNewer ? 40u : 32u;
	if (resCount == 0 || resOffset > size || resCount > (size - resOffset) / entrySize)
		return;

	const bool validCbTable = cbCount > 0 && cbOffset <= size && cbCount <= (size - cbOffset) / 24u;
	auto findCbSizeInFloat4s = [&](std::string_view name) -> uint32_t {
		if (!validCbTable || name.empty())
			return 0u;
		for (uint32_t c = 0; c < cbCount; ++c) {
			const size_t cOff = static_cast<size_t>(cbOffset) + static_cast<size_t>(c) * 24u;
			uint32_t cNameOff = 0, cByteSize = 0;
			if (!dx12_shader_parse::ReadU32LE(payload, size, cOff + 0, &cNameOff) ||
				!dx12_shader_parse::ReadU32LE(payload, size, cOff + 12, &cByteSize))
				continue;
			if (ReadRdefCString(payload, size, cNameOff) == name)
				return (cByteSize + 15u) / 16u;
		}
		return 0u;
	};

	for (uint32_t i = 0; i < resCount; ++i) {
		const size_t off = static_cast<size_t>(resOffset) + static_cast<size_t>(i) * entrySize;
		uint32_t nameOff = 0, inputType = 0, dim = 0, numSamples = 0, bindPoint = 0, bindCount = 0;
		if (!dx12_shader_parse::ReadU32LE(payload, size, off + 0, &nameOff) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 4, &inputType) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 12, &dim) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 16, &numSamples) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 20, &bindPoint) ||
			!dx12_shader_parse::ReadU32LE(payload, size, off + 24, &bindCount))
			continue;
		uint32_t space = 0;
		if (isSm51OrNewer)
			dx12_shader_parse::ReadU32LE(payload, size, off + 32, &space);
		if (space != 0)
			continue;
		const uint32_t span = bindCount == 0 ? 1u : bindCount;
		if (inputType == 0) { // CBuffer
			const uint32_t float4s = findCbSizeInFloat4s(ReadRdefCString(payload, size, nameOff));
			for (uint32_t k = 0; k < span && bindPoint + k < out->cbSlots.size(); ++k) {
				auto &slot = out->cbSlots[bindPoint + k];
				if (slot.type == CbAccessType::None)
					slot.type = CbAccessType::ImmediateIndexed;
				if (slot.sizeInFloat4s == 0 && float4s > 0)
					slot.sizeInFloat4s = float4s;
			}
		} else if (inputType == 1 || inputType == 2 || inputType == 5 || inputType == 7) {
			const SrvBindingType srvType = inputType == 5 ? SrvBindingType::Structured :
				(inputType == 7 ? SrvBindingType::Raw : SrvBindingType::Typed);
			const uint32_t srvDim = inputType == 7 ? 11u : (inputType == 5 ? 1u : dim);
			const uint32_t stride = inputType == 5 ? numSamples : 0u;
			for (uint32_t k = 0; k < span && bindPoint + k < out->srvSlots.size(); ++k) {
				auto &slot = out->srvSlots[bindPoint + k];
				if (slot.type == SrvBindingType::None)
					slot.type = srvType;
				if (slot.dimension == 0 && srvDim != 0)
					slot.dimension = srvDim;
				if (slot.stride == 0 && stride != 0)
					slot.stride = stride;
			}
		}
	}
	out->hasDetailedSlotBindings = true;
	FinalizeSlotSummaries(*out);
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
	} else {
		ShaderResourceLayout rdefLayout;
		const uint8_t *rdefPayload = nullptr;
		size_t rdefSize = 0;
		if (detail::FindDxbcChunk(bytes, size, dx12_shader_parse::MakeFourCC('R', 'D', 'E', 'F'),
			&rdefPayload, &rdefSize) &&
			detail::ParseRdefPayload(rdefPayload, rdefSize, &rdefLayout)) {
			*out = std::move(rdefLayout);
		} else if (psvOk) {
			*out = std::move(psvLayout);
		} else {
			*out = {};
		}
	}

	// Parse exact DXBC SHDR/SHEX slot declarations when present (SM4/SM5.0),
	// then supplement CB sizes & structured buffer strides from RDEF (SM5.1/SM6 DXIL)
	// and fall back to PSV0/RDEF bindings so all reflection getters work across DXBC & DXIL.
	const uint8_t *progPayload = nullptr;
	size_t progSize = 0;
	bool parsedDxbcSlots = false;
	if (detail::FindDxbcChunk(bytes, size, dx12_shader_parse::MakeFourCC('S', 'H', 'E', 'X'), &progPayload, &progSize) ||
		detail::FindDxbcChunk(bytes, size, dx12_shader_parse::MakeFourCC('S', 'H', 'D', 'R'), &progPayload, &progSize)) {
		parsedDxbcSlots = detail::ParseDxbcProgramSlotBindings(progPayload, progSize, out);
		if (parsedDxbcSlots && out->source.empty())
			out->source = "dxbc";
	}
	if (!parsedDxbcSlots) {
		const uint8_t *rdefPayload = nullptr;
		size_t rdefSize = 0;
		if (detail::FindDxbcChunk(bytes, size, dx12_shader_parse::MakeFourCC('R', 'D', 'E', 'F'), &rdefPayload, &rdefSize))
			detail::SupplementSlotDetailsFromRdef(rdefPayload, rdefSize, out);
		if (!out->bindings.empty())
			PopulateFallbackSlotBindingsFromBindings(*out);
	}
	return !out->source.empty() || out->hasDetailedSlotBindings;
}

} // namespace dx12_shader_reflection

// Process-wide shader reflection cache (populated once per unique shader hash at PSO creation).
void DX12RegisterShaderResourceLayout(uint64_t shaderHash, const void *bytecode, size_t bytecodeLength);
std::shared_ptr<const dx12_shader_reflection::ShaderResourceLayout> DX12GetShaderResourceLayout(uint64_t shaderHash);

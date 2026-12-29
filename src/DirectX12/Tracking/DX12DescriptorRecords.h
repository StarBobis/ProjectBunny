// Descriptor value records, pools and heap state utils.
// Split from DX12Tracking.h; keep declarations in the layer that owns them.
#pragma once

#include "Core/ModState/DX12TextureView.h"
#include "DX12DescriptorHeapShard.h"
#include "DX12CpuDescriptorPages.h"
#include <cstring>

struct RootSignatureRecord
{
	ID3D12RootSignature *rootSignature = nullptr;
	UINT64 hash = 0;
	SIZE_T size = 0;
	UINT nodeMask = 0;
	UINT version = 0; // Serialized D3D root signature format.
	UINT64 registrationGeneration = 0;
	UINT flags = 0;
	bool parsed = false;
	std::vector<DX12RootParameterSummary> parameters;
	std::shared_ptr<const std::vector<D3D12_STATIC_SAMPLER_DESC1>> staticSamplers;
};

class DX12DescriptorViewPayload
{
public:
	union
	{
		D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
		D3D12_RENDER_TARGET_VIEW_DESC rtv;
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
		D3D12_SAMPLER_DESC2 sampler;
	};

	DX12DescriptorViewPayload()
	{
		memset(this, 0, sizeof(*this));
	}

	DX12DescriptorViewPayload(const DX12DescriptorViewPayload &other)
	{
		memcpy(this, &other, sizeof(*this));
	}

	DX12DescriptorViewPayload &operator=(const DX12DescriptorViewPayload &other)
	{
		if (this != &other)
			memcpy(this, &other, sizeof(*this));
		return *this;
	}
};

struct DescriptorRecord : public DX12DescriptorViewPayload
{
	std::string kind;
	UINT kindId = 0;
	UINT64 valueId = 0;
	// Physical descriptor bytes may have been replaced while this record keeps
	// the game's original logical resource for matching and diagnostics.
	std::shared_ptr<const DX12TextureView> staticReplacement;
	UINT64 viewResourceGeneration = 0;
	// Draw-time hunt/override content hash, computed once at write time
	// (Create*View) and reused by the draw prefilter. 0 = not cached (the
	// draw path then recomputes, so a missed cache is always safe).
	uint32_t descriptorHuntHash = 0;
	SIZE_T cpuHandle = 0;
	ID3D12Resource *resource = nullptr;
	bool ownsResource = false;
	ID3D12Resource *counterResource = nullptr;
	UINT64 counterResourceGeneration = 0;
	bool ownsCounterResource = false;
	D3D12_RESOURCE_DESC resourceDesc = {};
	bool hasResourceDesc = false;
	UINT resourceHeapType = 0;
	bool hasResourceHeapType = false;
	UINT64 gpuVirtualAddress = 0;
	UINT64 resourceOffset = 0;
	UINT64 viewSize = 0;
	D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
	bool hasCurrentState = false;
	bool stateTrackedByBarrier = false;
	bool hasDesc = false;
};

class DX12DescriptorValueHashUtils
{
private:
	static constexpr UINT64 Mix(UINT64 value)
	{
		value ^= value >> 30;
		value *= 0xbf58476d1ce4e5b9ull;
		value ^= value >> 27;
		value *= 0x94d049bb133111ebull;
		value ^= value >> 31;
		return value;
	}

	static void Append(UINT64 *hash, const void *data, size_t size)
	{
		const uint8_t *bytes = static_cast<const uint8_t*>(data);
		for (size_t i = 0; i < size; ++i) {
			*hash ^= bytes[i];
			*hash *= 1099511628211ull;
		}
	}

	static UINT64 Finish(UINT64 hash)
	{
		return hash ? hash : 1;
	}

public:
	static UINT64 HashRecord(const DescriptorRecord &record)
	{
		// CBVs contain only BufferLocation and SizeInBytes. They account for
		// tens of thousands of descriptor writes per frame, so avoid feeding
		// their duplicated fields through the Debug /Od byte-at-a-time path.
		if (record.kindId == DescriptorKind::CBV_ID && record.hasDesc)
			return HashConstantBufferView(record.cbv, record.viewResourceGeneration);
		UINT64 hash = 14695981039346656037ull;
		Append(&hash, &record.kindId, sizeof(record.kindId));
		Append(&hash, &record.resource, sizeof(record.resource));
		Append(&hash, &record.counterResource, sizeof(record.counterResource));
		Append(&hash, &record.gpuVirtualAddress, sizeof(record.gpuVirtualAddress));
		Append(&hash, &record.resourceOffset, sizeof(record.resourceOffset));
		Append(&hash, &record.viewSize, sizeof(record.viewSize));
		Append(&hash, &record.hasDesc, sizeof(record.hasDesc));
		if (record.kindId == DescriptorKind::CBV_ID)
			Append(&hash, &record.cbv, sizeof(record.cbv));
		else if (record.kindId == DescriptorKind::SRV_ID) {
			Append(&hash, &record.srv, sizeof(record.srv));
			Append(&hash, &record.viewResourceGeneration, sizeof(record.viewResourceGeneration));
		}
		else if (record.kindId == DescriptorKind::UAV_ID) {
			Append(&hash, &record.uav, sizeof(record.uav));
			Append(&hash, &record.viewResourceGeneration, sizeof(record.viewResourceGeneration));
			if (record.counterResource)
				Append(&hash, &record.counterResourceGeneration, sizeof(record.counterResourceGeneration));
		}
		else if (record.kindId == DescriptorKind::RTV_ID)
			Append(&hash, &record.rtv, sizeof(record.rtv));
		else if (record.kindId == DescriptorKind::DSV_ID)
			Append(&hash, &record.dsv, sizeof(record.dsv));
		else if (record.kindId == DescriptorKind::Sampler_ID)
			Append(&hash, &record.sampler, sizeof(record.sampler));
		return Finish(hash);
	}

	static UINT64 HashSamplerFeedback(ID3D12Resource *target, ID3D12Resource *feedback)
	{
		UINT64 hash = 0x53414d5046454544ull;
		Append(&hash, &target, sizeof(target));
		Append(&hash, &feedback, sizeof(feedback));
		return Finish(hash);
	}

	static UINT64 HashConstantBufferView(
		const D3D12_CONSTANT_BUFFER_VIEW_DESC &desc, UINT64 identity = 0)
	{
		constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		constexpr UINT entries = 1 + D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16 / alignment;
		constexpr UINT64 salt = 0x9e3779b97f4a7c15ull;
		// The aligned size component has only 257 possible values. Keep the
		// exact hash for every descriptor, including values outside that range.
		static constexpr auto sizes = [] {
			std::array<UINT64, entries> values{};
			for (UINT i = 0; i < values.size(); ++i)
				values[i] = Mix(static_cast<UINT64>(i * alignment) ^ salt);
			return values;
		}();
		const UINT sizeIndex = desc.SizeInBytes / alignment;
		const UINT64 location = Mix(
			desc.BufferLocation ^ 0x4342565f49445f31ull);
		const UINT64 size = sizeIndex < sizes.size() && desc.SizeInBytes % alignment == 0
			? sizes[sizeIndex] : Mix(static_cast<UINT64>(desc.SizeInBytes) ^ salt);
		return Finish(location ^ size ^ (identity ? Mix(identity) : 0));
	}
};

struct NativeTexture2DSrvRecord
{
	ID3D12Resource *resource = nullptr;
	UINT64 resourceGeneration = 0;
	DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
	UINT16 mostDetailedMip = 0;
	UINT16 mipLevels = 0;
	UINT32 width = 0;
	UINT32 height = 0;
	UINT16 arraySize = 0;
	UINT8 resMipLevels = 0;
	D3D12_RESOURCE_FLAGS resFlags = D3D12_RESOURCE_FLAG_NONE;
	bool hasResourceDims = false;
	bool isTex2DArray = false;
};

struct NativeCbvRecord
{
	D3D12_GPU_VIRTUAL_ADDRESS bufferLocation = 0;
	UINT sizeInBytes = 0;
};

template <>
struct DX12ChunkedStoreHasSeqlock<NativeTexture2DSrvRecord> : std::true_type {};

// Compact 32-byte AoS chunk specialization for NativeTexture2DSrvRecord.
// Keeps seq, occupancy, flags, resource pointer, generation, viewFormat, mips,
// and resource dimensions inside ONE half-cache-line (32B, alignas(32)) instead
// of three separate SoA arrays across distant memory pages.
template <>
class DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>
{
public:
	static constexpr uint32_t ChunkSlots = 4096;
	static_assert((ChunkSlots & (ChunkSlots - 1)) == 0,
		"descriptor chunk slot count must be a power of two");

	static constexpr uint8_t kFlagOccupied = 1u << 0;
	static constexpr uint8_t kFlagHasResourceDims = 1u << 1;
	static constexpr uint8_t kFlagAllowRT = 1u << 2;
	static constexpr uint8_t kFlagAllowDS = 1u << 3;
	static constexpr uint8_t kFlagAllowUA = 1u << 4;
	static constexpr uint8_t kFlagDenySR = 1u << 5;
	static constexpr uint8_t kFlagIsTex2DArray = 1u << 6;
	static constexpr uint8_t kFlagIsCbv = 1u << 7;
	static constexpr D3D12_RESOURCE_FLAGS kPackableResFlags =
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
		D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
		D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;

	struct alignas(32) Slot
	{
		ID3D12Resource *resource = nullptr;
		UINT64 resourceGeneration = 0;
		std::atomic<uint32_t> seq{0};
		UINT16 width = 0;
		UINT16 height = 0;
		UINT16 viewFormat = 0;
		UINT16 arraySize = 0;
		UINT8 mostDetailedMip = 0;
		UINT8 mipLevels = 0;
		UINT8 resMipLevels = 0;
		UINT8 flagsAndOccupied = 0;
	};
	static_assert(sizeof(Slot) == 32, "NativeTexture2DSrv Slot must be 32 bytes");

	struct PackedSlot
	{
		ID3D12Resource *resource = nullptr;
		UINT64 resourceGeneration = 0;
		UINT16 width = 0;
		UINT16 height = 0;
		UINT16 viewFormat = 0;
		UINT16 arraySize = 0;
		UINT8 mostDetailedMip = 0;
		UINT8 mipLevels = 0;
		UINT8 resMipLevels = 0;
		UINT8 flagsAndOccupied = 0;
	};

	struct Chunk
	{
		std::array<Slot, ChunkSlots> slots;
	};

	static __forceinline PackedSlot PackFromDesc(
		ID3D12Resource *resource,
		UINT64 generation,
		const D3D12_RESOURCE_DESC &resDesc,
		const D3D12_SHADER_RESOURCE_VIEW_DESC *desc)
	{
		const DXGI_FORMAT resolvedViewFormat =
			(desc && desc->Format != DXGI_FORMAT_UNKNOWN) ? desc->Format : resDesc.Format;
		const bool isTex2DArray = desc
			? (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
			: (resDesc.DepthOrArraySize > 1u);
		const UINT rawMostDetailedMip = !desc ? 0u :
			(isTex2DArray ? desc->Texture2DArray.MostDetailedMip : desc->Texture2D.MostDetailedMip);
		const UINT rawMipLevels = !desc ? resDesc.MipLevels :
			(isTex2DArray ? desc->Texture2DArray.MipLevels : desc->Texture2D.MipLevels);
		const UINT rawArraySize = (desc && isTex2DArray &&
			desc->Texture2DArray.ArraySize && desc->Texture2DArray.ArraySize != UINT_MAX)
			? desc->Texture2DArray.ArraySize
			: resDesc.DepthOrArraySize;
		const bool dimsPackable =
			resDesc.Width <= 65534ull &&
			resDesc.Height <= 65534u &&
			rawArraySize <= 65534u &&
			resDesc.MipLevels <= 255u &&
			rawMostDetailedMip <= 255u &&
			(rawMipLevels <= 254u || rawMipLevels == UINT_MAX) &&
			static_cast<UINT>(resolvedViewFormat) <= 65534u &&
			(resDesc.Flags & ~kPackableResFlags) == 0;

		PackedSlot packed{};
		packed.resource = resource;
		packed.resourceGeneration = generation;
		packed.width = resDesc.Width <= 65534ull ? static_cast<UINT16>(resDesc.Width) : 0xFFFFu;
		packed.height = resDesc.Height <= 65534u ? static_cast<UINT16>(resDesc.Height) : 0xFFFFu;
		packed.viewFormat = static_cast<UINT>(resolvedViewFormat) <= 65534u
			? static_cast<UINT16>(resolvedViewFormat) : 0xFFFFu;
		packed.arraySize = rawArraySize <= 65534u
			? static_cast<UINT16>(rawArraySize) : 0xFFFFu;
		packed.mostDetailedMip = rawMostDetailedMip <= 255u
			? static_cast<UINT8>(rawMostDetailedMip) : 0xFFu;
		packed.mipLevels = rawMipLevels <= 254u
			? static_cast<UINT8>(rawMipLevels) : 0xFFu;
		packed.resMipLevels = resDesc.MipLevels <= 255u
			? static_cast<UINT8>(resDesc.MipLevels) : 0xFFu;
		uint8_t flags = kFlagOccupied;
		if (isTex2DArray)
			flags |= kFlagIsTex2DArray;
		if (dimsPackable) {
			flags |= kFlagHasResourceDims;
			if (resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
				flags |= kFlagAllowRT;
			if (resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
				flags |= kFlagAllowDS;
			if (resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
				flags |= kFlagAllowUA;
			if (resDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
				flags |= kFlagDenySR;
		}
		packed.flagsAndOccupied = flags;
		return packed;
	}

	static __forceinline PackedSlot PackFromCbvDesc(
		const D3D12_CONSTANT_BUFFER_VIEW_DESC &desc)
	{
		PackedSlot packed{};
		packed.resource = nullptr;
		packed.resourceGeneration = desc.BufferLocation;
		packed.width = static_cast<UINT16>(desc.SizeInBytes & 0xFFFFu);
		packed.height = static_cast<UINT16>((desc.SizeInBytes >> 16) & 0xFFFFu);
		packed.flagsAndOccupied = kFlagOccupied | kFlagIsCbv;
		return packed;
	}

	static __forceinline void WritePackedSlot(Slot &slot, const PackedSlot &packed)
	{
		const uint32_t s = slot.seq.load(std::memory_order_relaxed);
		slot.seq.store(s + 1u, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		slot.resource = packed.resource;
		slot.resourceGeneration = packed.resourceGeneration;
		slot.width = packed.width;
		slot.height = packed.height;
		slot.viewFormat = packed.viewFormat;
		slot.arraySize = packed.arraySize;
		slot.mostDetailedMip = packed.mostDetailedMip;
		slot.mipLevels = packed.mipLevels;
		slot.resMipLevels = packed.resMipLevels;
		slot.flagsAndOccupied = packed.flagsAndOccupied;
		slot.seq.store(s + 2u, std::memory_order_release);
	}

	static __forceinline void EraseSlot(Slot &slot)
	{
		if (slot.flagsAndOccupied & kFlagOccupied) {
			const uint32_t s = slot.seq.load(std::memory_order_relaxed);
			slot.seq.store(s + 1u, std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_release);
			slot.flagsAndOccupied = 0;
			slot.seq.store(s + 2u, std::memory_order_release);
		}
	}

	static __forceinline bool ReadSlotPackedLockFree(const Slot &slot, PackedSlot *outPacked)
	{
		for (UINT attempt = 0; attempt < 32; ++attempt) {
			const uint32_t s1 = slot.seq.load(std::memory_order_acquire);
			if (s1 & 1u) {
				if (attempt < 8)
					YieldProcessor();
				else
					SwitchToThread();
				continue;
			}
			const uint8_t flags = slot.flagsAndOccupied;
			PackedSlot tmp{};
			if (flags & kFlagOccupied) {
				tmp.resource = slot.resource;
				tmp.resourceGeneration = slot.resourceGeneration;
				tmp.width = slot.width;
				tmp.height = slot.height;
				tmp.viewFormat = slot.viewFormat;
				tmp.arraySize = slot.arraySize;
				tmp.mostDetailedMip = slot.mostDetailedMip;
				tmp.mipLevels = slot.mipLevels;
				tmp.resMipLevels = slot.resMipLevels;
				tmp.flagsAndOccupied = flags;
			}
			std::atomic_thread_fence(std::memory_order_acquire);
			const uint32_t s2 = slot.seq.load(std::memory_order_relaxed);
			if (s1 == s2) {
				if (!(flags & kFlagOccupied))
					return false;
				if (!(flags & kFlagIsCbv) && !tmp.resource)
					return false;
				*outPacked = tmp;
				return true;
			}
			if (attempt >= 8)
				SwitchToThread();
		}
		return false;
	}

	static __forceinline bool ReadSlotLockFree(const Slot &slot, NativeTexture2DSrvRecord *outRec)
	{
		PackedSlot packed{};
		if (!ReadSlotPackedLockFree(slot, &packed))
			return false;
		if (packed.flagsAndOccupied & kFlagIsCbv)
			return false;
		outRec->resource = packed.resource;
		outRec->resourceGeneration = packed.resourceGeneration;
		outRec->viewFormat = (packed.viewFormat == 0xFFFFu)
			? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(packed.viewFormat);
		outRec->mostDetailedMip = packed.mostDetailedMip;
		outRec->mipLevels = (packed.mipLevels == 0xFFu) ? 0xFFFFu : packed.mipLevels;
		outRec->isTex2DArray = (packed.flagsAndOccupied & kFlagIsTex2DArray) != 0;
		const bool hasDims = (packed.flagsAndOccupied & kFlagHasResourceDims) != 0;
		outRec->hasResourceDims = hasDims;
		if (hasDims) {
			outRec->width = packed.width;
			outRec->height = packed.height;
			outRec->arraySize = packed.arraySize;
			outRec->resMipLevels = packed.resMipLevels;
			D3D12_RESOURCE_FLAGS rf = D3D12_RESOURCE_FLAG_NONE;
			if (packed.flagsAndOccupied & kFlagAllowRT)
				rf |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			if (packed.flagsAndOccupied & kFlagAllowDS)
				rf |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
			if (packed.flagsAndOccupied & kFlagAllowUA)
				rf |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if (packed.flagsAndOccupied & kFlagDenySR)
				rf |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
			outRec->resFlags = rf;
		} else {
			outRec->width = 0;
			outRec->height = 0;
			outRec->arraySize = (packed.arraySize == 0xFFFFu) ? 0u : packed.arraySize;
			outRec->resMipLevels = 0;
			outRec->resFlags = D3D12_RESOURCE_FLAG_NONE;
		}
		return true;
	}

	static __forceinline bool ReadCbvSlotLockFree(const Slot &slot, NativeCbvRecord *outRec)
	{
		PackedSlot packed{};
		if (!ReadSlotPackedLockFree(slot, &packed))
			return false;
		if (!(packed.flagsAndOccupied & kFlagIsCbv))
			return false;
		outRec->bufferLocation = packed.resourceGeneration;
		outRec->sizeInBytes = static_cast<UINT>(packed.width) |
			(static_cast<UINT>(packed.height) << 16);
		return outRec->bufferLocation != 0 && outRec->sizeInBytes != 0;
	}

	DX12ChunkedDescriptorStore() = default;
	DX12ChunkedDescriptorStore(const DX12ChunkedDescriptorStore &) = delete;
	DX12ChunkedDescriptorStore &operator=(const DX12ChunkedDescriptorStore &) = delete;

	DX12ChunkedDescriptorStore(DX12ChunkedDescriptorStore &&other) noexcept
	{
		MoveFrom(std::move(other));
	}

	DX12ChunkedDescriptorStore &operator=(DX12ChunkedDescriptorStore &&other) noexcept
	{
		if (this == &other)
			return *this;
		Reset();
		MoveFrom(std::move(other));
		return *this;
	}

	~DX12ChunkedDescriptorStore()
	{
		Reset();
	}

	void Initialize(uint32_t maxSlots)
	{
		Reset();
		maxSlots_ = maxSlots;
		chunkCount_ = maxSlots == 0 ? 0 : static_cast<uint32_t>(
			(static_cast<uint64_t>(maxSlots) + ChunkSlots - 1) / ChunkSlots);
		if (chunkCount_ == 0)
			return;
		chunks_ = std::make_unique<std::atomic<Chunk *>[]>(chunkCount_);
		for (uint32_t index = 0; index < chunkCount_; ++index)
			chunks_[index].store(nullptr, std::memory_order_relaxed);
	}

	Chunk *EnsureChunkForSlot(uint32_t slot)
	{
		if (!chunks_ || slot >= maxSlots_)
			return nullptr;
		std::atomic<Chunk *> &cell = chunks_[slot / ChunkSlots];
		Chunk *chunk = cell.load(std::memory_order_acquire);
		if (chunk)
			return chunk;

		Chunk *candidate = new Chunk();
		Chunk *expected = nullptr;
		if (cell.compare_exchange_strong(
				expected, candidate,
				std::memory_order_release,
				std::memory_order_acquire))
			return candidate;
		delete candidate;
		return expected;
	}

	Chunk *ChunkForSlot(uint32_t slot)
	{
		return const_cast<Chunk *>(
			static_cast<const DX12ChunkedDescriptorStore *>(this)->ChunkForSlot(slot));
	}

	const Chunk *ChunkForSlot(uint32_t slot) const
	{
		if (!chunks_ || slot >= maxSlots_)
			return nullptr;
		return chunks_[slot / ChunkSlots].load(std::memory_order_acquire);
	}

	bool ChunkExists(uint32_t slot) const
	{
		return ChunkForSlot(slot) != nullptr;
	}

	void Reset()
	{
		if (!chunks_)
			return;
		for (uint32_t index = 0; index < chunkCount_; ++index) {
			Chunk *chunk = chunks_[index].exchange(nullptr, std::memory_order_acq_rel);
			delete chunk;
		}
		chunks_.reset();
		chunkCount_ = 0;
		maxSlots_ = 0;
	}

private:
	void MoveFrom(DX12ChunkedDescriptorStore &&other)
	{
		chunks_ = std::move(other.chunks_);
		chunkCount_ = other.chunkCount_;
		maxSlots_ = other.maxSlots_;
		other.chunkCount_ = 0;
		other.maxSlots_ = 0;
	}

	std::unique_ptr<std::atomic<Chunk *>[]> chunks_;
	uint32_t chunkCount_ = 0;
	uint32_t maxSlots_ = 0;
};

struct NativePaletteBufferRecord
{
	UINT64 valueId = 0;
	ID3D12Resource *resource = nullptr;
	UINT64 viewResourceGeneration = 0;
	UINT64 firstElement = 0;
	UINT64 resourceOffset = 0;
	UINT64 viewSize = 0;
	UINT32 numElements = 0;
	uint32_t descriptorHuntHash = 0;
	UINT16 structureByteStride = 0;
	uint8_t viewFormat = 0;
	uint8_t flagsAndKind = 0;
};

template <>
struct DX12ChunkedStoreHasSeqlock<NativePaletteBufferRecord> : std::true_type {};

// Compact 64-byte AoS chunk specialization for Buffer SRV/UAV descriptors on
// CPU-only staging heaps in NativePalette mode. Fits every live field + seq
// inside ONE 64-byte cache line (256 KB per 4096-slot chunk vs 1.18 MB for
// DescriptorRecord) so Create/Copy/Overwrite touch 1 cache line instead of 5.
template <>
class DX12ChunkedDescriptorStore<NativePaletteBufferRecord>
{
public:
	static constexpr uint32_t ChunkSlots = 4096;
	static_assert((ChunkSlots & (ChunkSlots - 1)) == 0,
		"descriptor chunk slot count must be a power of two");

	static constexpr uint8_t kFlagOccupied = 1u << 0;
	static constexpr uint8_t kFlagIsUav = 1u << 1;
	static constexpr uint8_t kFlagRaw = 1u << 2;

	struct alignas(64) Slot
	{
		UINT64 valueId = 0;
		ID3D12Resource *resource = nullptr;
		UINT64 viewResourceGeneration = 0;
		UINT64 firstElement = 0;
		UINT64 resourceOffset = 0;
		UINT64 viewSize = 0;
		UINT32 numElements = 0;
		uint32_t descriptorHuntHash = 0;
		UINT16 structureByteStride = 0;
		uint8_t viewFormat = 0;
		uint8_t flagsAndKind = 0;
		std::atomic<uint32_t> seq{0};
	};
	static_assert(sizeof(Slot) == 64, "NativePaletteBufferRecord Slot must be 64 bytes");

	struct PackedSlot
	{
		UINT64 valueId = 0;
		ID3D12Resource *resource = nullptr;
		UINT64 viewResourceGeneration = 0;
		UINT64 firstElement = 0;
		UINT64 resourceOffset = 0;
		UINT64 viewSize = 0;
		UINT32 numElements = 0;
		uint32_t descriptorHuntHash = 0;
		UINT16 structureByteStride = 0;
		uint8_t viewFormat = 0;
		uint8_t flagsAndKind = 0;
	};

	struct Chunk
	{
		std::array<Slot, ChunkSlots> slots;
	};

	static __forceinline bool PackFromDescriptorRecord(
		const DescriptorRecord &rec, PackedSlot *out)
	{
		if (!out || !rec.hasDesc || !rec.resource || !rec.viewResourceGeneration ||
			!rec.valueId || rec.staticReplacement.get() != nullptr)
			return false;
		if (rec.kindId == DescriptorKind::SRV_ID) {
			if (rec.srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER ||
				rec.srv.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING ||
				(rec.srv.Buffer.Flags & ~D3D12_BUFFER_SRV_FLAG_RAW) != 0 ||
				rec.srv.Buffer.StructureByteStride > 0xFFFFu ||
				static_cast<UINT>(rec.srv.Format) > 0xFFu)
				return false;
			out->valueId = rec.valueId;
			out->resource = rec.resource;
			out->viewResourceGeneration = rec.viewResourceGeneration;
			out->firstElement = rec.srv.Buffer.FirstElement;
			out->resourceOffset = rec.resourceOffset;
			out->viewSize = rec.viewSize;
			out->numElements = rec.srv.Buffer.NumElements;
			out->descriptorHuntHash = rec.descriptorHuntHash;
			out->structureByteStride = static_cast<UINT16>(rec.srv.Buffer.StructureByteStride);
			out->viewFormat = static_cast<uint8_t>(rec.srv.Format);
			out->flagsAndKind = static_cast<uint8_t>(
				kFlagOccupied | ((rec.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? kFlagRaw : 0u));
			return true;
		}
		if (rec.kindId == DescriptorKind::UAV_ID) {
			if (rec.uav.ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
				rec.counterResource != nullptr ||
				rec.uav.Buffer.CounterOffsetInBytes != 0 ||
				(rec.uav.Buffer.Flags & ~D3D12_BUFFER_UAV_FLAG_RAW) != 0 ||
				rec.uav.Buffer.StructureByteStride > 0xFFFFu ||
				static_cast<UINT>(rec.uav.Format) > 0xFFu)
				return false;
			out->valueId = rec.valueId;
			out->resource = rec.resource;
			out->viewResourceGeneration = rec.viewResourceGeneration;
			out->firstElement = rec.uav.Buffer.FirstElement;
			out->resourceOffset = rec.resourceOffset;
			out->viewSize = rec.viewSize;
			out->numElements = rec.uav.Buffer.NumElements;
			out->descriptorHuntHash = rec.descriptorHuntHash;
			out->structureByteStride = static_cast<UINT16>(rec.uav.Buffer.StructureByteStride);
			out->viewFormat = static_cast<uint8_t>(rec.uav.Format);
			out->flagsAndKind = static_cast<uint8_t>(
				kFlagOccupied | kFlagIsUav |
				((rec.uav.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ? kFlagRaw : 0u));
			return true;
		}
		return false;
	}

	static __forceinline bool MatchesPacked(const PackedSlot &a, const PackedSlot &b)
	{
		return a.flagsAndKind == b.flagsAndKind &&
			a.valueId == b.valueId &&
			a.resource == b.resource &&
			a.viewResourceGeneration == b.viewResourceGeneration;
	}

	static __declspec(noinline) void AssignKindSlow(DescriptorRecord *dest, bool isUav)
	{
		dest->kind.assign(isUav ? DescriptorKind::UAV : DescriptorKind::SRV);
	}

	static __forceinline void WriteToRecordFast(
		DescriptorRecord *dest, const PackedSlot &src, SIZE_T destCpuHandle)
	{
		const bool isUav = (src.flagsAndKind & kFlagIsUav) != 0;
		const bool isRaw = (src.flagsAndKind & kFlagRaw) != 0;
		const UINT targetKindId = isUav ? DescriptorKind::UAV_ID : DescriptorKind::SRV_ID;
		if (dest->kindId != targetKindId)
			AssignKindSlow(dest, isUav);
		dest->kindId = targetKindId;
		if (isUav) {
			dest->uav.Format = static_cast<DXGI_FORMAT>(src.viewFormat);
			dest->uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			dest->uav.Buffer.FirstElement = src.firstElement;
			dest->uav.Buffer.NumElements = src.numElements;
			dest->uav.Buffer.StructureByteStride = src.structureByteStride;
			dest->uav.Buffer.CounterOffsetInBytes = 0;
			dest->uav.Buffer.Flags = isRaw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
		} else {
			dest->srv.Format = static_cast<DXGI_FORMAT>(src.viewFormat);
			dest->srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			dest->srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			dest->srv.Buffer.FirstElement = src.firstElement;
			dest->srv.Buffer.NumElements = src.numElements;
			dest->srv.Buffer.StructureByteStride = src.structureByteStride;
			dest->srv.Buffer.Flags = isRaw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
		}
		dest->valueId = src.valueId;
		dest->viewResourceGeneration = src.viewResourceGeneration;
		dest->descriptorHuntHash = src.descriptorHuntHash;
		dest->cpuHandle = destCpuHandle;
		dest->resource = src.resource;
		dest->ownsResource = false;
		dest->counterResource = nullptr;
		dest->counterResourceGeneration = 0;
		dest->ownsCounterResource = false;
		dest->hasResourceDesc = false;
		dest->hasResourceHeapType = false;
		dest->gpuVirtualAddress = 0;
		dest->resourceOffset = src.resourceOffset;
		dest->viewSize = src.viewSize;
		dest->hasCurrentState = false;
		dest->stateTrackedByBarrier = false;
		dest->hasDesc = true;
	}

	static __forceinline void UnpackToDescriptorRecord(
		const PackedSlot &src, SIZE_T cpuHandle, DescriptorRecord *out)
	{
		*out = DescriptorRecord();
		WriteToRecordFast(out, src, cpuHandle);
	}

	static __forceinline void WritePackedSlot(Slot &slot, const PackedSlot &packed)
	{
		const uint32_t s = slot.seq.load(std::memory_order_relaxed);
		slot.seq.store(s + 1u, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		slot.valueId = packed.valueId;
		slot.resource = packed.resource;
		slot.viewResourceGeneration = packed.viewResourceGeneration;
		slot.firstElement = packed.firstElement;
		slot.resourceOffset = packed.resourceOffset;
		slot.viewSize = packed.viewSize;
		slot.numElements = packed.numElements;
		slot.descriptorHuntHash = packed.descriptorHuntHash;
		slot.structureByteStride = packed.structureByteStride;
		slot.viewFormat = packed.viewFormat;
		slot.flagsAndKind = packed.flagsAndKind;
		slot.seq.store(s + 2u, std::memory_order_release);
	}

	static __forceinline bool EraseSlot(Slot &slot)
	{
		if ((slot.flagsAndKind & kFlagOccupied) == 0)
			return false;
		const uint32_t s = slot.seq.load(std::memory_order_relaxed);
		slot.seq.store(s + 1u, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		slot.flagsAndKind = 0;
		slot.seq.store(s + 2u, std::memory_order_release);
		return true;
	}

	static __forceinline bool ReadSlotPackedLockFree(const Slot &slot, PackedSlot *outPacked)
	{
		for (UINT attempt = 0; attempt < 32; ++attempt) {
			const uint32_t s1 = slot.seq.load(std::memory_order_acquire);
			if (s1 & 1u) {
				if (attempt < 8)
					YieldProcessor();
				else
					SwitchToThread();
				continue;
			}
			const uint8_t flags = slot.flagsAndKind;
			PackedSlot tmp{};
			if (flags & kFlagOccupied) {
				tmp.valueId = slot.valueId;
				tmp.resource = slot.resource;
				tmp.viewResourceGeneration = slot.viewResourceGeneration;
				tmp.firstElement = slot.firstElement;
				tmp.resourceOffset = slot.resourceOffset;
				tmp.viewSize = slot.viewSize;
				tmp.numElements = slot.numElements;
				tmp.descriptorHuntHash = slot.descriptorHuntHash;
				tmp.structureByteStride = slot.structureByteStride;
				tmp.viewFormat = slot.viewFormat;
				tmp.flagsAndKind = flags;
			}
			std::atomic_thread_fence(std::memory_order_acquire);
			const uint32_t s2 = slot.seq.load(std::memory_order_relaxed);
			if (s1 == s2) {
				if (!(flags & kFlagOccupied) || !tmp.resource)
					return false;
				*outPacked = tmp;
				return true;
			}
			if (attempt >= 8)
				SwitchToThread();
		}
		return false;
	}

	DX12ChunkedDescriptorStore() = default;
	DX12ChunkedDescriptorStore(const DX12ChunkedDescriptorStore &) = delete;
	DX12ChunkedDescriptorStore &operator=(const DX12ChunkedDescriptorStore &) = delete;

	DX12ChunkedDescriptorStore(DX12ChunkedDescriptorStore &&other) noexcept
	{
		MoveFrom(std::move(other));
	}

	DX12ChunkedDescriptorStore &operator=(DX12ChunkedDescriptorStore &&other) noexcept
	{
		if (this == &other)
			return *this;
		Reset();
		MoveFrom(std::move(other));
		return *this;
	}

	~DX12ChunkedDescriptorStore()
	{
		Reset();
	}

	bool IsInitialized() const
	{
		return initialized_.load(std::memory_order_acquire);
	}

	void Initialize(uint32_t maxSlots)
	{
		Reset();
		maxSlots_ = maxSlots;
		chunkCount_ = maxSlots == 0 ? 0 : static_cast<uint32_t>(
			(static_cast<uint64_t>(maxSlots) + ChunkSlots - 1) / ChunkSlots);
		if (chunkCount_ > 0) {
			chunks_ = std::make_unique<std::atomic<Chunk *>[]>(chunkCount_);
			for (uint32_t index = 0; index < chunkCount_; ++index)
				chunks_[index].store(nullptr, std::memory_order_relaxed);
		}
		initialized_.store(true, std::memory_order_release);
	}

	Chunk *EnsureChunkForSlot(uint32_t slot)
	{
		if (!initialized_.load(std::memory_order_acquire) || !chunks_ || slot >= maxSlots_)
			return nullptr;
		std::atomic<Chunk *> &cell = chunks_[slot / ChunkSlots];
		Chunk *chunk = cell.load(std::memory_order_acquire);
		if (chunk)
			return chunk;

		Chunk *candidate = new Chunk();
		Chunk *expected = nullptr;
		if (cell.compare_exchange_strong(
				expected, candidate,
				std::memory_order_release,
				std::memory_order_acquire))
			return candidate;
		delete candidate;
		return expected;
	}

	Chunk *ChunkForSlot(uint32_t slot)
	{
		return const_cast<Chunk *>(
			static_cast<const DX12ChunkedDescriptorStore *>(this)->ChunkForSlot(slot));
	}

	const Chunk *ChunkForSlot(uint32_t slot) const
	{
		if (!initialized_.load(std::memory_order_acquire) || !chunks_ || slot >= maxSlots_)
			return nullptr;
		return chunks_[slot / ChunkSlots].load(std::memory_order_acquire);
	}

	bool ChunkExists(uint32_t slot) const
	{
		return ChunkForSlot(slot) != nullptr;
	}

	template <typename Visitor>
	void ForEachOccupied(Visitor visitor) const
	{
		if (!initialized_.load(std::memory_order_acquire) || !chunks_)
			return;
		for (uint32_t chunkIndex = 0; chunkIndex < chunkCount_; ++chunkIndex) {
			const Chunk *chunk = chunks_[chunkIndex].load(std::memory_order_acquire);
			if (!chunk)
				continue;
			const uint32_t firstSlot = chunkIndex * ChunkSlots;
			const uint32_t slotsInChunk = firstSlot + ChunkSlots <= maxSlots_ ?
				ChunkSlots : maxSlots_ - firstSlot;
			for (uint32_t offset = 0; offset < slotsInChunk; ++offset) {
				PackedSlot packed{};
				if (ReadSlotPackedLockFree(chunk->slots[offset], &packed))
					visitor(firstSlot + offset, packed);
			}
		}
	}

	void Reset()
	{
		initialized_.store(false, std::memory_order_release);
		if (!chunks_)
			return;
		for (uint32_t index = 0; index < chunkCount_; ++index) {
			Chunk *chunk = chunks_[index].exchange(nullptr, std::memory_order_acq_rel);
			delete chunk;
		}
		chunks_.reset();
		chunkCount_ = 0;
		maxSlots_ = 0;
	}

private:
	void MoveFrom(DX12ChunkedDescriptorStore &&other)
	{
		chunks_ = std::move(other.chunks_);
		chunkCount_ = other.chunkCount_;
		maxSlots_ = other.maxSlots_;
		initialized_.store(other.initialized_.load(std::memory_order_relaxed), std::memory_order_release);
		other.chunkCount_ = 0;
		other.maxSlots_ = 0;
		other.initialized_.store(false, std::memory_order_relaxed);
	}

	std::unique_ptr<std::atomic<Chunk *>[]> chunks_;
	std::atomic<bool> initialized_{false};
	uint32_t chunkCount_ = 0;
	uint32_t maxSlots_ = 0;
};

// Normal Mod mode stores one DescriptorRecord per occupied slot directly in the
// heap's chunked dense store. Descriptor copies then move the record with a
// plain field copy (mirroring RenderDoc's dst.CopyFrom(src)) instead of
// duplicating an immutable value node per copy.
struct DescriptorHeapRecord
{
	~DescriptorHeapRecord();

	ID3D12DescriptorHeap *heap = nullptr;
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	SIZE_T cpuStart = 0;
	UINT64 gpuStart = 0;
	UINT increment = 0;
	// 64 shard locks: descriptor writes are short and command recording
	// normally has only a handful of producer threads, while sequential
	// descriptor rings touch a different stripe for virtually every slot.
	using StateLocks = DX12DescriptorHeapShardState<64>;
	// Lock striping follows the heap record when gDescriptorHeaps grows or
	// reuses a slot. Sequential descriptor slots land in different shards.
	std::unique_ptr<StateLocks> stateLocks;
	std::unique_ptr<DX12CpuDescriptorPages> readable;
	// Chunked dense current-value storage: the primary store in normal Mod
	// mode. Chunk bodies are allocated lazily, so multi-million-slot heaps
	// only pay for the regions the game actually writes.
	DX12ChunkedDescriptorStore<DescriptorRecord> chunkedSlots;
	// Texture2D identities follow descriptor copies even when only palette buffers
	// participate in the logical descriptor store.
	DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord> nativeTexture2DSrvs;
	std::atomic<bool> hasNativeTexture2DSrvs{false};
	// Compact 64-byte AoS store for Buffer SRV/UAV descriptors on CPU staging
	// heaps in NativePalette mode. Lazily initialized on first write.
	mutable SRWLOCK compactNativePaletteInitLock = SRWLOCK_INIT;
	DX12ChunkedDescriptorStore<NativePaletteBufferRecord> compactNativePaletteSlots;
	std::atomic<bool> hasCompactNativePalette{false};
	// Set to true once any slot in this heap stores a non-null staticReplacement,
	// allowing EraseCurrentRecord to skip touching the 270 MB slot payload array
	// on normal heaps that never hold static texture replacements.
	std::atomic<bool> hasStaticReplacement{false};
	// Lazy 1-byte-per-slot occupancy array for nativeTexture2DSrvs. Non-tex2D
	// heaps allocate 0 bytes; tex2D heaps use plain release/acquire byte stores
	// and loads (zero hardware `lock` instructions) to skip SRWLOCK + chunk
	// lookup whenever a slot or range has no native Texture2D SRV entries.
	static_assert(sizeof(std::atomic<uint8_t>) == 1,
		"atomic<uint8_t> must be 1 byte for byte-array occupancy scans");
	mutable SRWLOCK nativeTex2DSrvBitsLock = SRWLOCK_INIT;
	std::unique_ptr<std::atomic<uint8_t>[]> nativeTex2DSrvBitsStorage;
	std::atomic<std::atomic<uint8_t> *> nativeTex2DSrvBits{nullptr};
	std::atomic<UINT> nativeTex2DSrvByteCount{0};
	// Whole-heap dense compatibility adapter, materialized only when
	// Dump/Hunt tracking needs the full descriptor history. The chunked store
	// stays alive (and stale) after materialization; every access prefers the
	// materialized vectors once they exist.
	std::vector<DescriptorRecord> slots;
	std::vector<uint8_t> occupied;
	std::vector<std::vector<DescriptorRecord>> slotHistory;
	std::vector<std::vector<UINT64>> slotHistoryEpochs;
	UINT64 slotHistorySession = 0;
	volatile LONG64 liveSlots = 0;
	volatile LONG hasEverHadLiveSlot = 0;
	std::unique_ptr<std::atomic<uint8_t>[]> liveSlotBits;
	UINT liveSlotByteCount = 0;

	void EnsureLiveBlockCounts()
	{
		if (liveSlotByteCount || !desc.NumDescriptors)
			return;
		const UINT count = desc.NumDescriptors;
		liveSlotBits = std::make_unique<std::atomic<uint8_t>[]>(count);
		std::memset(liveSlotBits.get(), 0, count);
		liveSlotByteCount = count;
	}

	bool HasLiveSlotBit(UINT slot) const
	{
		if (!liveSlotBits || slot >= liveSlotByteCount)
			return false;
		return liveSlotBits[slot].load(std::memory_order_acquire) != 0;
	}

	bool HasAnyLiveSlotBitInRange(UINT startSlot, UINT count) const
	{
		if (!liveSlotBits || !count || startSlot >= desc.NumDescriptors || startSlot >= liveSlotByteCount)
			return false;
		UINT clampedCount = (count > desc.NumDescriptors - startSlot)
			? (desc.NumDescriptors - startSlot)
			: count;
		const UINT maxAvail = liveSlotByteCount - startSlot;
		if (clampedCount > maxAvail)
			clampedCount = maxAvail;
		if (clampedCount == 1u)
			return liveSlotBits[startSlot].load(std::memory_order_acquire) != 0;
		const bool found = std::memchr(liveSlotBits.get() + startSlot, 1, clampedCount) != nullptr;
		if (found)
			std::atomic_thread_fence(std::memory_order_acquire);
		return found;
	}

	std::atomic<uint8_t> *EnsureNativeTex2DSrvBits()
	{
		if (auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire))
			return bytes;
		if (!desc.NumDescriptors)
			return nullptr;
		AcquireSRWLockExclusive(&nativeTex2DSrvBitsLock);
		auto *bytes = nativeTex2DSrvBits.load(std::memory_order_relaxed);
		if (!bytes) {
			const UINT count = desc.NumDescriptors;
			nativeTex2DSrvBitsStorage = std::make_unique<std::atomic<uint8_t>[]>(count);
			std::memset(nativeTex2DSrvBitsStorage.get(), 0, count);
			nativeTex2DSrvByteCount.store(count, std::memory_order_relaxed);
			bytes = nativeTex2DSrvBitsStorage.get();
			nativeTex2DSrvBits.store(bytes, std::memory_order_release);
		}
		ReleaseSRWLockExclusive(&nativeTex2DSrvBitsLock);
		return bytes;
	}

	static constexpr uint8_t kNativeSlotEmpty = 0;
	static constexpr uint8_t kNativeSlotTex2DSrv = 1;
	static constexpr uint8_t kNativeSlotCbv = 2;

	void SetNativeTex2DSrvBit(UINT slot)
	{
		if (slot >= desc.NumDescriptors)
			return;
		auto *bytes = EnsureNativeTex2DSrvBits();
		if (!bytes || slot >= nativeTex2DSrvByteCount.load(std::memory_order_relaxed))
			return;
		if (bytes[slot].load(std::memory_order_relaxed) != kNativeSlotTex2DSrv)
			bytes[slot].store(kNativeSlotTex2DSrv, std::memory_order_release);
	}

	void SetNativeCbvBit(UINT slot)
	{
		if (slot >= desc.NumDescriptors)
			return;
		auto *bytes = EnsureNativeTex2DSrvBits();
		if (!bytes || slot >= nativeTex2DSrvByteCount.load(std::memory_order_relaxed))
			return;
		if (bytes[slot].load(std::memory_order_relaxed) != kNativeSlotCbv)
			bytes[slot].store(kNativeSlotCbv, std::memory_order_release);
	}

	void ClearNativeTex2DSrvBit(UINT slot)
	{
		auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire);
		if (!bytes || slot >= nativeTex2DSrvByteCount.load(std::memory_order_relaxed))
			return;
		if (bytes[slot].load(std::memory_order_relaxed) != kNativeSlotEmpty)
			bytes[slot].store(kNativeSlotEmpty, std::memory_order_release);
	}

	bool HasNativeTex2DSrvBit(UINT slot) const
	{
		const auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire);
		if (!bytes || slot >= nativeTex2DSrvByteCount.load(std::memory_order_relaxed))
			return false;
		return bytes[slot].load(std::memory_order_acquire) == kNativeSlotTex2DSrv;
	}

	bool HasNativeCbvBit(UINT slot) const
	{
		const auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire);
		if (!bytes || slot >= nativeTex2DSrvByteCount.load(std::memory_order_relaxed))
			return false;
		return bytes[slot].load(std::memory_order_acquire) == kNativeSlotCbv;
	}

	bool HasAnyNativeSlotBit(UINT slot) const
	{
		const auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire);
		if (!bytes || slot >= nativeTex2DSrvByteCount.load(std::memory_order_relaxed))
			return false;
		return bytes[slot].load(std::memory_order_acquire) != kNativeSlotEmpty;
	}

	bool HasAnyNativeTex2DSrvBitInRange(UINT startSlot, UINT count) const
	{
		const auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire);
		if (!bytes || !count || startSlot >= desc.NumDescriptors)
			return false;
		const UINT byteCount = nativeTex2DSrvByteCount.load(std::memory_order_relaxed);
		if (startSlot >= byteCount)
			return false;
		UINT clampedCount = (count > desc.NumDescriptors - startSlot)
			? (desc.NumDescriptors - startSlot)
			: count;
		const UINT maxAvail = byteCount - startSlot;
		if (clampedCount > maxAvail)
			clampedCount = maxAvail;
		if (clampedCount == 1u)
			return bytes[startSlot].load(std::memory_order_acquire) == kNativeSlotTex2DSrv;
		const bool found = std::memchr(bytes + startSlot, kNativeSlotTex2DSrv, clampedCount) != nullptr;
		if (found)
			std::atomic_thread_fence(std::memory_order_acquire);
		return found;
	}

	bool HasAnyNativeCbvBitInRange(UINT startSlot, UINT count) const
	{
		const auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire);
		if (!bytes || !count || startSlot >= desc.NumDescriptors)
			return false;
		const UINT byteCount = nativeTex2DSrvByteCount.load(std::memory_order_relaxed);
		if (startSlot >= byteCount)
			return false;
		UINT clampedCount = (count > desc.NumDescriptors - startSlot)
			? (desc.NumDescriptors - startSlot)
			: count;
		const UINT maxAvail = byteCount - startSlot;
		if (clampedCount > maxAvail)
			clampedCount = maxAvail;
		if (clampedCount == 1u)
			return bytes[startSlot].load(std::memory_order_acquire) == kNativeSlotCbv;
		const bool found = std::memchr(bytes + startSlot, kNativeSlotCbv, clampedCount) != nullptr;
		if (found)
			std::atomic_thread_fence(std::memory_order_acquire);
		return found;
	}

	bool HasAnyNativeSlotInRange(UINT startSlot, UINT count, bool includeCbv) const
	{
		if (!includeCbv)
			return HasAnyNativeTex2DSrvBitInRange(startSlot, count);
		const auto *bytes = nativeTex2DSrvBits.load(std::memory_order_acquire);
		if (!bytes || !count || startSlot >= desc.NumDescriptors)
			return false;
		const UINT byteCount = nativeTex2DSrvByteCount.load(std::memory_order_relaxed);
		if (startSlot >= byteCount)
			return false;
		UINT clampedCount = (count > desc.NumDescriptors - startSlot)
			? (desc.NumDescriptors - startSlot)
			: count;
		const UINT maxAvail = byteCount - startSlot;
		if (clampedCount > maxAvail)
			clampedCount = maxAvail;
		if (clampedCount == 1u)
			return bytes[startSlot].load(std::memory_order_acquire) != kNativeSlotEmpty;
		const bool found =
			std::memchr(bytes + startSlot, kNativeSlotTex2DSrv, clampedCount) != nullptr ||
			std::memchr(bytes + startSlot, kNativeSlotCbv, clampedCount) != nullptr;
		if (found)
			std::atomic_thread_fence(std::memory_order_acquire);
		return found;
	}

	bool TryReadNativeTex2DSrvLockFreeUnchecked(UINT slot, NativeTexture2DSrvRecord *outRec) const
	{
		if (!outRec)
			return false;
		const auto *chunk = nativeTexture2DSrvs.ChunkForSlot(slot);
		if (!chunk)
			return false;
		const uint32_t off =
			slot & (DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ChunkSlots - 1);
		return DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ReadSlotLockFree(
			chunk->slots[off], outRec);
	}

	bool TryReadNativeTex2DSrvLockFree(UINT slot, NativeTexture2DSrvRecord *outRec) const
	{
		if (!outRec || !stateLocks || !stateLocks->IsActive() ||
			!hasNativeTexture2DSrvs.load(std::memory_order_acquire))
			return false;
		if (!HasNativeTex2DSrvBit(slot))
			return false;
		return TryReadNativeTex2DSrvLockFreeUnchecked(slot, outRec);
	}

	bool TryReadNativeCbvLockFree(UINT slot, NativeCbvRecord *outRec) const
	{
		if (!outRec || !stateLocks || !stateLocks->IsActive() ||
			!hasNativeTexture2DSrvs.load(std::memory_order_acquire))
			return false;
		if (!HasNativeCbvBit(slot))
			return false;
		const auto *chunk = nativeTexture2DSrvs.ChunkForSlot(slot);
		if (!chunk)
			return false;
		const uint32_t off =
			slot & (DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ChunkSlots - 1);
		return DX12ChunkedDescriptorStore<NativeTexture2DSrvRecord>::ReadCbvSlotLockFree(
			chunk->slots[off], outRec);
	}

	DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::Chunk *EnsureCompactNativePaletteChunk(UINT slot)
	{
		if (!desc.NumDescriptors || slot >= desc.NumDescriptors)
			return nullptr;
		if (!compactNativePaletteSlots.IsInitialized()) {
			AcquireSRWLockExclusive(&compactNativePaletteInitLock);
			if (!compactNativePaletteSlots.IsInitialized())
				compactNativePaletteSlots.Initialize(desc.NumDescriptors);
			ReleaseSRWLockExclusive(&compactNativePaletteInitLock);
		}
		return compactNativePaletteSlots.EnsureChunkForSlot(slot);
	}

	bool ClearCompactNativePaletteSlot(UINT slot)
	{
		if (!hasCompactNativePalette.load(std::memory_order_acquire))
			return false;
		auto *chunk = compactNativePaletteSlots.ChunkForSlot(slot);
		if (!chunk)
			return false;
		const uint32_t off =
			slot & (DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::ChunkSlots - 1);
		return DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::EraseSlot(chunk->slots[off]);
	}

	bool TryReadCompactNativePaletteLockFree(
		UINT slot,
		DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::PackedSlot *outPacked) const
	{
		if (!outPacked || !hasCompactNativePalette.load(std::memory_order_acquire))
			return false;
		const auto *chunk = compactNativePaletteSlots.ChunkForSlot(slot);
		if (!chunk)
			return false;
		const uint32_t off =
			slot & (DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::ChunkSlots - 1);
		return DX12ChunkedDescriptorStore<NativePaletteBufferRecord>::ReadSlotPackedLockFree(
			chunk->slots[off], outPacked);
	}

	bool IsMaterialized() const
	{
		return stateLocks && stateLocks->IsMaterialized();
	}
};

class DX12DescriptorHeapStateUtils
{
public:
static __forceinline bool NeedsHeapVersion(const DescriptorHeapRecord *record)
{
	if (!record)
		return false;
	return record->gpuStart != 0 ||
		DX12StageGates::CompleteLogicalViews() ||
		DX12ResourceTrackingPolicyUtils::NeedsDumpOrHuntingTracking();
}

static __forceinline bool NeedsSlotIdentity(const DescriptorHeapRecord *record)
{
	if (!record)
		return false;
	return record->gpuStart != 0 ||
		DX12StageGates::CompleteLogicalViews() ||
		DX12ResourceTrackingPolicyUtils::NeedsDumpOrHuntingTracking();
}

static void ResetVersion(DescriptorHeapRecord *record)
{
	if (!record || !record->stateLocks)
		return;
	record->stateLocks->ResetVersions();
}

static void BumpVersion(DescriptorHeapRecord *record, UINT slot)
{
	if (!record || !record->stateLocks || !NeedsSlotIdentity(record))
		return;
	UINT64 valueId = 0;
	if (record->IsMaterialized()) {
		if (slot < record->slots.size() && slot < record->occupied.size() && record->occupied[slot])
			valueId = record->slots[slot].valueId;
	} else {
		const DescriptorRecord *value = record->chunkedSlots.Find(slot);
		if (value)
			valueId = value->valueId;
	}
	record->stateLocks->PublishSlotValue(slot, valueId);
}

// Copy hot paths already have the authoritative source identity in hand.  Do
// not look the destination up again after every copy merely to publish the
// value that was just stored.
static void PublishValue(DescriptorHeapRecord *record, UINT slot, UINT64 valueId)
{
	if (record && record->stateLocks && NeedsSlotIdentity(record))
		record->stateLocks->PublishSlotValue(slot, valueId);
}

static void PublishRangeValue(
	DescriptorHeapRecord *record, UINT slot, UINT64 valueId)
{
	if (record && record->stateLocks && NeedsSlotIdentity(record))
		record->stateLocks->PublishSlotIdentity(slot, valueId);
}

static void CommitPublishedRange(DescriptorHeapRecord *record)
{
	if (record && record->stateLocks && NeedsHeapVersion(record))
		record->stateLocks->BumpHeapVersion();
}

static UINT64 ReadVersion(const DescriptorHeapRecord &record)
{
	return record.stateLocks ? record.stateLocks->ReadVersion() : 0;
}

static void FillSummary(const DescriptorHeapRecord &record, DX12DescriptorHeapSummary *summary)
{
	if (!summary)
		return;
	summary->heap = record.heap;
	summary->type = static_cast<UINT>(record.desc.Type);
	summary->numDescriptors = record.desc.NumDescriptors;
	summary->flags = static_cast<UINT>(record.desc.Flags);
	summary->nodeMask = record.desc.NodeMask;
	summary->cpuStart = record.cpuStart;
	summary->gpuStart = record.gpuStart;
	summary->increment = record.increment;
	summary->version = ReadVersion(record);
}
};

struct ResourceRecord;
void DX12RecordCreatedShaderResourceViewFast(
	ID3D12Device *device,
	ID3D12Resource *resource,
	const ResourceRecord *resourceRecord,
	const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor);
void DX12RecordCreatedUnorderedAccessViewFast(
	ID3D12Device *device,
	ID3D12Resource *resource,
	const ResourceRecord *resourceRecord,
	ID3D12Resource *counterResource,
	const ResourceRecord *counterRecord,
	const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
	D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor);
uint32_t DX12ComputeDescriptorHuntHashWithRecord(
	ID3D12Device *device,
	const DescriptorRecord &record,
	const ResourceRecord *knownResource,
	UINT64 *resourceGeneration);


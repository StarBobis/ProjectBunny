#pragma once

#include <d3d12.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>
#include <mutex>
#include <wrl/client.h>
#include "../Core/DX12HashUtils.h"

// D3D12 permits a shader-visible descriptor heap as a copy destination only.
// Keep a unified per-slot mirror table per block:
//   tag == 0: empty
//   tag == 1: provenance CPU descriptor handle from a non-shader-visible heap (zero driver CopyDescriptors!)
//   tag == 2: deferred CBV with inline D3D12_CONSTANT_BUFFER_VIEW_DESC
//   tag == 3: direct opaque shadow descriptor written to block.heap
//   tag == 4: legacy deferred CBV (resolved via readConstantBufferView callback)
//   tag == 5: lost (block heap allocation failed)
class DX12CpuDescriptorPages
{
	static constexpr UINT MinBlockSize = 256;
	static constexpr UINT MaxBlocks = 32;

	static constexpr UINT32 TagEmpty = 0;
	static constexpr UINT32 TagProvenance = 1;
	static constexpr UINT32 TagInlineCbv = 2;
	static constexpr UINT32 TagShadow = 3;
	static constexpr UINT32 TagLegacyDeferredCbv = 4;
	static constexpr UINT32 TagLost = 5;

	struct MirrorSlot
	{
		UINT64 a = 0;
		UINT32 b = 0;
		UINT32 tag = TagEmpty;
	};

	struct Block
	{
		std::mutex creation;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		std::atomic<SIZE_T> base = 0;
		std::unique_ptr<MirrorSlot[]> slotStorage;
		std::atomic<MirrorSlot *> slots = nullptr;
	};

	ID3D12Device *device;
	const UINT increment;
	const UINT capacity;
	const UINT nodeMask;
	const UINT blockSize;
	const UINT blockShift;
	const UINT blockMask;
	const UINT numBlocks;
	std::unique_ptr<Block[]> blocks;
	// Compact flat array of per-block MirrorSlot* pointers (256B = 4 cache lines)
	// so EnsureSlots avoids striding across 120B Block mutex structs on 1M+ writes/s.
	std::atomic<MirrorSlot *> fastSlots[MaxBlocks]{};
	std::atomic<bool> anyWritten = false;

	// One token per 64 slots, allocated and issued lazily only when a consumer
	// queries PhysicalWriteFingerprint to cache a cloned PreSkin table.
	inline static std::atomic<uint64_t> nextWriteVersion{1};
	mutable std::mutex writeVersionMutex;
	mutable std::unique_ptr<std::atomic<uint64_t>[]> writeVersionsStorage;
	mutable std::atomic<std::atomic<uint64_t> *> writeVersionsPtr = nullptr;

	static UINT BlockSizeFor(UINT slots)
	{
		const UINT minimum = slots ? (slots - 1) / MaxBlocks + 1 : 1u;
		return (std::max)(MinBlockSize, std::bit_ceil(minimum));
	}

	std::atomic<uint64_t> *EnsureWriteVersions() const
	{
		if (auto *wv = writeVersionsPtr.load(std::memory_order_acquire))
			return wv;
		if (!capacity)
			return nullptr;
		std::lock_guard lock(writeVersionMutex);
		if (!writeVersionsStorage) {
			const UINT words = (capacity - 1) / 64 + 1;
			writeVersionsStorage = std::make_unique<std::atomic<uint64_t>[]>(words);
			for (UINT i = 0; i < words; ++i)
				writeVersionsStorage[i].store(0, std::memory_order_relaxed);
			writeVersionsPtr.store(writeVersionsStorage.get(), std::memory_order_release);
		}
		return writeVersionsPtr.load(std::memory_order_relaxed);
	}

	void InvalidateWriteVersionRange(UINT slot, UINT count)
	{
		auto *wv = writeVersionsPtr.load(std::memory_order_acquire);
		if (!wv || !count)
			return;
		const UINT first = slot >> 6;
		const UINT last = (slot + count - 1) >> 6;
		for (UINT word = first; word <= last; ++word) {
			if (wv[word].load(std::memory_order_relaxed))
				wv[word].store(0, std::memory_order_release);
		}
	}

	MirrorSlot *EnsureSlotsSlow(UINT index)
	{
		if (!anyWritten.load(std::memory_order_relaxed))
			anyWritten.store(true, std::memory_order_release);
		Block &block = blocks[index];
		if (auto *s = block.slots.load(std::memory_order_acquire)) {
			fastSlots[index].store(s, std::memory_order_release);
			return s;
		}
		std::lock_guard lock(block.creation);
		if (!block.slotStorage) {
			const UINT count = (std::min)(blockSize, capacity - (index << blockShift));
			block.slotStorage = std::make_unique<MirrorSlot[]>(count);
			block.slots.store(block.slotStorage.get(), std::memory_order_release);
		}
		MirrorSlot *s = block.slots.load(std::memory_order_relaxed);
		fastSlots[index].store(s, std::memory_order_release);
		return s;
	}

	MirrorSlot *EnsureSlots(UINT index)
	{
		if (auto *s = fastSlots[index].load(std::memory_order_acquire))
			return s;
		return EnsureSlotsSlow(index);
	}

	SIZE_T EnsureBlock(UINT index)
	{
		Block &block = blocks[index];
		if (auto base = block.base.load(std::memory_order_acquire))
			return base;
		std::lock_guard lock(block.creation);
		if (!block.heap) {
			D3D12_DESCRIPTOR_HEAP_DESC desc{};
			desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			desc.NumDescriptors = (std::min)(blockSize, capacity - (index << blockShift));
			desc.NodeMask = nodeMask;
			if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&block.heap))))
				return 0;
			block.base.store(block.heap->GetCPUDescriptorHandleForHeapStart().ptr, std::memory_order_release);
		}
		return block.base.load(std::memory_order_relaxed);
	}

public:
	struct Footprint
	{
		UINT heaps = 0;
		UINT slots = 0;
	};

	DX12CpuDescriptorPages(ID3D12Device *owner, UINT stride, UINT slots, UINT node)
		: device(owner), increment(stride), capacity(slots), nodeMask(node),
		  blockSize(BlockSizeFor(slots)), blockShift(std::countr_zero(blockSize)),
		  blockMask(blockSize - 1),
		  numBlocks(slots ? ((slots - 1) >> std::countr_zero(BlockSizeFor(slots))) + 1 : 0),
		  blocks(numBlocks ? std::make_unique<Block[]>(numBlocks) : nullptr) {}

	ID3D12Device *Device() const { return device; }

	// Opaque copies can change physical bytes even when the logical view ID
	// is unchanged. Each invalidated word receives a fresh process-wide token
	// on observation, including after the application recreates a heap.
	uint64_t PhysicalWriteFingerprint(UINT slot, UINT count) const
	{
		if (!count || slot >= capacity || count > capacity - slot ||
			!anyWritten.load(std::memory_order_acquire))
			return 0;
		auto *wv = EnsureWriteVersions();
		if (!wv)
			return 0;
		uint64_t hash = 0;
		const UINT last = (slot + count - 1) / 64;
		for (UINT word = slot / 64; word <= last; ++word) {
			auto &entry = wv[word];
			uint64_t version = entry.load(std::memory_order_acquire);
			if (!version) {
				const auto fresh = nextWriteVersion.fetch_add(1, std::memory_order_relaxed);
				if (entry.compare_exchange_strong(version, fresh, std::memory_order_acq_rel))
					version = fresh;
			}
			hash = HashCombine64(hash, version);
		}
		return hash ? hash : 1;
	}

	void DeferConstantBufferView(UINT slot)
	{
		if (slot >= capacity)
			return;
		if (auto *s = EnsureSlots(slot >> blockShift)) {
			MirrorSlot &entry = s[slot & blockMask];
			entry.a = 0;
			entry.b = 0;
			entry.tag = TagLegacyDeferredCbv;
		}
		InvalidateWriteVersionRange(slot, 1);
	}

	void DeferConstantBufferViewWithDesc(UINT slot, const D3D12_CONSTANT_BUFFER_VIEW_DESC &desc)
	{
		if (slot >= capacity)
			return;
		if (auto *s = EnsureSlots(slot >> blockShift)) {
			MirrorSlot &entry = s[slot & blockMask];
			entry.a = desc.BufferLocation;
			entry.b = desc.SizeInBytes;
			entry.tag = TagInlineCbv;
		}
		InvalidateWriteVersionRange(slot, 1);
	}

	void RecordProvenanceRange(UINT slot, UINT count, SIZE_T srcCpuStart, UINT srcIncrement)
	{
		if (slot >= capacity || count > capacity - slot || !count)
			return;
		UINT offset = 0;
		while (offset < count) {
			const UINT current = slot + offset;
			const UINT inBlock = current & blockMask;
			const UINT n = (std::min)(count - offset, blockSize - inBlock);
			if (auto *s = EnsureSlots(current >> blockShift)) {
				SIZE_T src = srcCpuStart + static_cast<SIZE_T>(offset) * srcIncrement;
				for (UINT i = 0; i < n; ++i, src += srcIncrement) {
					MirrorSlot &entry = s[inBlock + i];
					entry.a = src;
					entry.b = 0;
					entry.tag = TagProvenance;
				}
			}
			offset += n;
		}
		InvalidateWriteVersionRange(slot, count);
	}

	Footprint GetFootprint() const
	{
		Footprint result;
		if (!blocks)
			return result;
		for (UINT slot = 0; slot < capacity;) {
			const UINT count = (std::min)(blockSize, capacity - slot);
			if (blocks[slot >> blockShift].base.load(std::memory_order_acquire)) {
				++result.heaps;
				result.slots += count;
			}
			slot += count;
		}
		return result;
	}

	template<class Writer>
	void Write(UINT slot, UINT count, Writer write)
	{
		if (slot >= capacity || count > capacity - slot || !count)
			return;
		if (count == 1) {
			const UINT blk = slot >> blockShift;
			const SIZE_T base = EnsureBlock(blk);
			if (base)
				write(D3D12_CPU_DESCRIPTOR_HANDLE{base + (slot & blockMask) * SIZE_T(increment)}, 0, 1, base);
			if (auto *s = EnsureSlots(blk)) {
				MirrorSlot &entry = s[slot & blockMask];
				entry.a = 0;
				entry.b = 0;
				entry.tag = base ? TagShadow : TagLost;
			}
			InvalidateWriteVersionRange(slot, 1);
			return;
		}
		UINT offset = 0;
		while (offset < count) {
			const UINT current = slot + offset;
			const UINT blk = current >> blockShift;
			const UINT inBlock = current & blockMask;
			const UINT n = (std::min)(count - offset, blockSize - inBlock);
			const SIZE_T base = EnsureBlock(blk);
			if (base)
				write(D3D12_CPU_DESCRIPTOR_HANDLE{base + inBlock * SIZE_T(increment)}, offset, n, base);
			if (auto *s = EnsureSlots(blk)) {
				const UINT32 tag = base ? TagShadow : TagLost;
				for (UINT i = 0; i < n; ++i) {
					MirrorSlot &entry = s[inBlock + i];
					entry.a = 0;
					entry.b = 0;
					entry.tag = tag;
				}
			}
			offset += n;
		}
		InvalidateWriteVersionRange(slot, count);
	}

	template<class ReadConstantBufferView>
	bool CopyTo(UINT slot, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
		ReadConstantBufferView readConstantBufferView) const
	{
		if (slot >= capacity || count > capacity - slot)
			return false;
		if (!blocks)
			return true;
		UINT offset = 0;
		while (offset < count) {
			const UINT current = slot + offset;
			const UINT blk = current >> blockShift;
			const UINT inBlock = current & blockMask;
			const UINT n = (std::min)(count - offset, blockSize - inBlock);
			const MirrorSlot *s = fastSlots[blk].load(std::memory_order_acquire);
			if (!s) {
				offset += n;
				continue;
			}
			const SIZE_T base = blocks[blk].base.load(std::memory_order_acquire);
			UINT i = 0;
			while (i < n) {
				const MirrorSlot &entry = s[inBlock + i];
				const UINT32 tag = entry.tag;
				if (tag == TagEmpty) {
					++i;
					continue;
				}
				if (tag == TagLost)
					return false;
				if (tag == TagInlineCbv) {
					D3D12_CONSTANT_BUFFER_VIEW_DESC desc{entry.a, entry.b};
					device->CreateConstantBufferView(&desc,
						{dest.ptr + static_cast<SIZE_T>(offset + i) * increment});
					++i;
					continue;
				}
				if (tag == TagLegacyDeferredCbv) {
					D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
					if (!readConstantBufferView(current + i, &desc))
						return false;
					device->CreateConstantBufferView(&desc,
						{dest.ptr + static_cast<SIZE_T>(offset + i) * increment});
					++i;
					continue;
				}
				if (tag == TagProvenance) {
					const SIZE_T startSrc = static_cast<SIZE_T>(entry.a);
					UINT run = 1;
					while (i + run < n && s[inBlock + i + run].tag == TagProvenance &&
						static_cast<SIZE_T>(s[inBlock + i + run].a) == startSrc + static_cast<SIZE_T>(run) * increment) {
						++run;
					}
					device->CopyDescriptorsSimple(run,
						{dest.ptr + static_cast<SIZE_T>(offset + i) * increment},
						{startSrc}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
					i += run;
					continue;
				}
				if (tag == TagShadow) {
					if (!base)
						return false;
					UINT run = 1;
					while (i + run < n && s[inBlock + i + run].tag == TagShadow)
						++run;
					device->CopyDescriptorsSimple(run,
						{dest.ptr + static_cast<SIZE_T>(offset + i) * increment},
						{base + static_cast<SIZE_T>(inBlock + i) * increment},
						D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
					i += run;
					continue;
				}
				++i;
			}
			offset += n;
		}
		return true;
	}

	bool CopyTo(UINT slot, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest) const
	{
		return CopyTo(slot, count, dest, [](UINT, D3D12_CONSTANT_BUFFER_VIEW_DESC *) { return false; });
	}
};

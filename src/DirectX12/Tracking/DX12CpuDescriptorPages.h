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
//   tag == 2: deferred CBV with inline D3D12_CONSTANT_BUFFER_VIEW_DESC
//   tag == 3: direct opaque shadow descriptor written to block.heap
//   tag == 4: legacy deferred CBV (resolved via readConstantBufferView callback)
//   tag == 5: lost (block heap allocation failed)
class DX12CpuDescriptorPages
{
	static constexpr UINT MinBlockSize = 256;
	static constexpr UINT MaxBlocks = 32;

	static constexpr uint8_t TagEmpty = 0;
	static constexpr uint8_t TagInlineCbv = 2;
	static constexpr uint8_t TagShadow = 3;
	static constexpr uint8_t TagLegacyDeferredCbv = 4;
	static constexpr uint8_t TagLost = 5;

	struct InlineCbvDesc
	{
		UINT64 bufferLocation = 0;
		UINT32 sizeInBytes = 0;
	};

	struct Block
	{
		std::mutex creation;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		std::atomic<SIZE_T> base = 0;
		std::unique_ptr<uint8_t[]> tagStorage;
		std::atomic<uint8_t *> tags = nullptr;
		std::unique_ptr<InlineCbvDesc[]> cbvStorage;
		std::atomic<InlineCbvDesc *> cbvs = nullptr;
	};

	// Hot read-only / rarely-mutated metadata packed into the first 64B cache line
	// so DeferConstantBufferViewWithDesc and Write check capacity, blockShift,
	// blockMask, and writeVersionsPtr from a single L1 line.
	ID3D12Device *device;
	const UINT increment;
	const UINT capacity;
	const UINT nodeMask;
	const UINT blockSize;
	const UINT blockShift;
	const UINT blockMask;
	const UINT numBlocks;
	mutable std::atomic<std::atomic<uint64_t> *> writeVersionsPtr = nullptr;
	mutable std::atomic<std::atomic<uint64_t> *> writeVersionActiveBitsPtr = nullptr;
	std::atomic<bool> anyWritten = false;
	std::unique_ptr<Block[]> blocks;
	// Coalesced per-block fast pointers (32B = half cache line per block) so
	// EnsureBlock/EnsureTags/EnsureCbvs hit one cache line instead of striding
	// across three separate 256B arrays or 120B Block mutex structs.
	struct alignas(32) FastBlock
	{
		std::atomic<SIZE_T> base{0};
		std::atomic<uint8_t *> tags{nullptr};
		std::atomic<InlineCbvDesc *> cbvs{nullptr};
	};
	static_assert(sizeof(FastBlock) == 32, "FastBlock should pack into 32 bytes");
	FastBlock fastBlocks[MaxBlocks]{};

	// One token per 64 slots, allocated and issued lazily only when a consumer
	// queries PhysicalWriteFingerprint to cache a cloned PreSkin table.
	// writeVersionActiveBits tracks which 64-slot words currently hold a non-zero
	// token in a ~2 KB L1-resident bitset so 99% of descriptor writes never touch
	// the 125 KB writeVersionsStorage array.
	inline static std::atomic<uint64_t> nextWriteVersion{1};
	mutable std::mutex writeVersionMutex;
	mutable std::unique_ptr<std::atomic<uint64_t>[]> writeVersionsStorage;
	mutable std::unique_ptr<std::atomic<uint64_t>[]> writeVersionActiveBitsStorage;
	mutable std::atomic<UINT> writeVersionActiveWordCount = 0;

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
			const UINT activeWords = (words + 63u) >> 6;
			writeVersionsStorage = std::make_unique<std::atomic<uint64_t>[]>(words);
			for (UINT i = 0; i < words; ++i)
				writeVersionsStorage[i].store(0, std::memory_order_relaxed);
			writeVersionActiveBitsStorage = std::make_unique<std::atomic<uint64_t>[]>(activeWords);
			for (UINT i = 0; i < activeWords; ++i)
				writeVersionActiveBitsStorage[i].store(0, std::memory_order_relaxed);
			writeVersionActiveWordCount.store(activeWords, std::memory_order_relaxed);
			writeVersionActiveBitsPtr.store(
				writeVersionActiveBitsStorage.get(), std::memory_order_release);
			writeVersionsPtr.store(writeVersionsStorage.get(), std::memory_order_release);
		}
		return writeVersionsPtr.load(std::memory_order_relaxed);
	}

	__forceinline void InvalidateWriteVersionRange(UINT slot, UINT count)
	{
		auto *wv = writeVersionsPtr.load(std::memory_order_acquire);
		if (!wv || !count)
			return;
		auto *activeBits = writeVersionActiveBitsPtr.load(std::memory_order_relaxed);
		if (count == 1) {
			const UINT word = slot >> 6;
			if (!activeBits) {
				if (wv[word].load(std::memory_order_relaxed))
					wv[word].store(0, std::memory_order_release);
				return;
			}
			const UINT bw = word >> 6;
			const uint64_t bitMask = 1ull << (word & 63u);
			if ((activeBits[bw].load(std::memory_order_acquire) & bitMask) == 0)
				return;
			activeBits[bw].fetch_and(~bitMask, std::memory_order_acq_rel);
			if (wv[word].load(std::memory_order_relaxed))
				wv[word].store(0, std::memory_order_release);
			return;
		}
		const UINT first = slot >> 6;
		const UINT last = (slot + count - 1) >> 6;
		if (!activeBits) {
			for (UINT word = first; word <= last; ++word) {
				if (wv[word].load(std::memory_order_relaxed))
					wv[word].store(0, std::memory_order_release);
			}
			return;
		}
		const UINT firstBitWord = first >> 6;
		const UINT lastBitWord = last >> 6;
		for (UINT bw = firstBitWord; bw <= lastBitWord; ++bw) {
			const UINT lo = (bw == firstBitWord) ? (first & 63u) : 0u;
			const UINT hi = (bw == lastBitWord) ? (last & 63u) : 63u;
			const uint64_t rangeMask = (~0ull << lo) & (~0ull >> (63u - hi));
			if ((activeBits[bw].load(std::memory_order_acquire) & rangeMask) == 0)
				continue;
			uint64_t cleared =
				activeBits[bw].fetch_and(~rangeMask, std::memory_order_acq_rel) & rangeMask;
			while (cleared) {
				const UINT bit = static_cast<UINT>(std::countr_zero(cleared));
				const UINT word = (bw << 6) + bit;
				if (wv[word].load(std::memory_order_relaxed))
					wv[word].store(0, std::memory_order_release);
				cleared &= cleared - 1;
			}
		}
	}

	__declspec(noinline) uint8_t *EnsureTagsSlow(UINT index)
	{
		if (!anyWritten.load(std::memory_order_relaxed))
			anyWritten.store(true, std::memory_order_release);
		Block &block = blocks[index];
		if (auto *t = block.tags.load(std::memory_order_acquire)) {
			fastBlocks[index].tags.store(t, std::memory_order_release);
			return t;
		}
		std::lock_guard lock(block.creation);
		if (!block.tagStorage) {
			const UINT count = (std::min)(blockSize, capacity - (index << blockShift));
			block.tagStorage = std::make_unique<uint8_t[]>(count);
			uint8_t *t = block.tagStorage.get();
			block.tags.store(t, std::memory_order_release);
			fastBlocks[index].tags.store(t, std::memory_order_release);
			return t;
		}
		uint8_t *t = block.tags.load(std::memory_order_relaxed);
		fastBlocks[index].tags.store(t, std::memory_order_release);
		return t;
	}

	__forceinline uint8_t *EnsureTags(UINT index)
	{
		if (auto *t = fastBlocks[index].tags.load(std::memory_order_acquire))
			return t;
		return EnsureTagsSlow(index);
	}

	__declspec(noinline) InlineCbvDesc *EnsureCbvsSlow(UINT index)
	{
		Block &block = blocks[index];
		if (auto *c = block.cbvs.load(std::memory_order_acquire)) {
			fastBlocks[index].cbvs.store(c, std::memory_order_release);
			return c;
		}
		std::lock_guard lock(block.creation);
		if (!block.cbvStorage) {
			const UINT count = (std::min)(blockSize, capacity - (index << blockShift));
			block.cbvStorage = std::make_unique<InlineCbvDesc[]>(count);
			InlineCbvDesc *c = block.cbvStorage.get();
			block.cbvs.store(c, std::memory_order_release);
			fastBlocks[index].cbvs.store(c, std::memory_order_release);
			return c;
		}
		InlineCbvDesc *c = block.cbvs.load(std::memory_order_relaxed);
		fastBlocks[index].cbvs.store(c, std::memory_order_release);
		return c;
	}

	__forceinline InlineCbvDesc *EnsureCbvs(UINT index)
	{
		if (auto *c = fastBlocks[index].cbvs.load(std::memory_order_acquire))
			return c;
		return EnsureCbvsSlow(index);
	}

	__declspec(noinline) SIZE_T EnsureBlockSlow(UINT index)
	{
		Block &block = blocks[index];
		if (auto base = block.base.load(std::memory_order_acquire)) {
			fastBlocks[index].base.store(base, std::memory_order_release);
			return base;
		}
		std::lock_guard lock(block.creation);
		if (!block.heap) {
			D3D12_DESCRIPTOR_HEAP_DESC desc{};
			desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			desc.NumDescriptors = (std::min)(blockSize, capacity - (index << blockShift));
			desc.NodeMask = nodeMask;
			if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&block.heap))))
				return 0;
			const SIZE_T base = block.heap->GetCPUDescriptorHandleForHeapStart().ptr;
			block.base.store(base, std::memory_order_release);
			fastBlocks[index].base.store(base, std::memory_order_release);
			return base;
		}
		const SIZE_T base = block.base.load(std::memory_order_relaxed);
		fastBlocks[index].base.store(base, std::memory_order_release);
		return base;
	}

	__forceinline SIZE_T EnsureBlock(UINT index)
	{
		if (auto base = fastBlocks[index].base.load(std::memory_order_acquire))
			return base;
		return EnsureBlockSlow(index);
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
		auto *activeBits = writeVersionActiveBitsPtr.load(std::memory_order_acquire);
		uint64_t hash = 0;
		const UINT last = (slot + count - 1) >> 6;
		for (UINT word = slot >> 6; word <= last; ++word) {
			auto &entry = wv[word];
			uint64_t version = entry.load(std::memory_order_acquire);
			if (!version) {
				const UINT bitWord = word >> 6;
				const uint64_t bitMask = 1ull << (word & 63u);
				for (;;) {
					if (activeBits)
						activeBits[bitWord].fetch_or(bitMask, std::memory_order_acq_rel);
					const auto fresh = nextWriteVersion.fetch_add(1, std::memory_order_relaxed);
					uint64_t expected = 0;
					if (entry.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) {
						version = fresh;
					} else {
						version = expected;
					}
					if (!activeBits || (activeBits[bitWord].load(std::memory_order_acquire) & bitMask) != 0)
						break;
					// A concurrent invalidation cleared activeBits after our fetch_or;
					// re-assert activeBits and advance to a fresh token so any writer that
					// skipped during the zero-bit window cannot leave a stale token live.
					activeBits[bitWord].fetch_or(bitMask, std::memory_order_acq_rel);
					const auto newer = nextWriteVersion.fetch_add(1, std::memory_order_relaxed);
					uint64_t cur = version;
					if (entry.compare_exchange_strong(cur, newer, std::memory_order_acq_rel))
						version = newer;
					else if (cur != 0)
						version = cur;
					else
						continue;
					if ((activeBits[bitWord].load(std::memory_order_acquire) & bitMask) != 0)
						break;
				}
			}
			hash = HashCombine64(hash, version);
		}
		return hash ? hash : 1;
	}

	void DeferConstantBufferView(UINT slot)
	{
		if (slot >= capacity)
			return;
		if (auto *t = EnsureTags(slot >> blockShift)) {
			uint8_t &tagRef = t[slot & blockMask];
			if (tagRef != TagLegacyDeferredCbv)
				tagRef = TagLegacyDeferredCbv;
		}
		InvalidateWriteVersionRange(slot, 1);
	}

	void DeferConstantBufferViewWithDesc(UINT slot, const D3D12_CONSTANT_BUFFER_VIEW_DESC &desc)
	{
		if (slot >= capacity) [[unlikely]]
			return;
		const UINT blk = slot >> blockShift;
		const UINT inBlock = slot & blockMask;
		FastBlock &fb = fastBlocks[blk];
		uint8_t *t = fb.tags.load(std::memory_order_acquire);
		InlineCbvDesc *c = fb.cbvs.load(std::memory_order_acquire);
		if (!t) [[unlikely]]
			t = EnsureTagsSlow(blk);
		if (!c) [[unlikely]]
			c = EnsureCbvsSlow(blk);
		if (c && t) [[likely]] {
			const uint8_t prevTag = t[inBlock];
			InlineCbvDesc &entry = c[inBlock];
			if (prevTag == TagInlineCbv &&
				entry.bufferLocation == desc.BufferLocation &&
				entry.sizeInBytes == desc.SizeInBytes)
				return;
			entry.bufferLocation = desc.BufferLocation;
			entry.sizeInBytes = desc.SizeInBytes;
			if (prevTag != TagInlineCbv)
				t[inBlock] = TagInlineCbv;
		}
		InvalidateWriteVersionRange(slot, 1);
	}

	struct ShadowBlockView
	{
		SIZE_T base = 0;
		uint8_t *tags = nullptr;
		UINT blockStartSlot = 0;
		UINT blockEndSlot = 0;
	};

	__forceinline ShadowBlockView PrepareShadowBlock(UINT slot)
	{
		ShadowBlockView view{};
		if (slot >= capacity)
			return view;
		const UINT blk = slot >> blockShift;
		view.base = EnsureBlock(blk);
		view.tags = EnsureTags(blk);
		view.blockStartSlot = blk << blockShift;
		view.blockEndSlot = (std::min)(capacity, view.blockStartSlot + blockSize);
		return view;
	}

	__forceinline void MarkShadowTags(uint8_t *tags, UINT inBlockStart, UINT count, SIZE_T base)
	{
		if (!tags || !count)
			return;
		const uint8_t tag = base ? TagShadow : TagLost;
		for (UINT i = 0; i < count; ++i) {
			uint8_t &tagRef = tags[inBlockStart + i];
			if (tagRef != tag)
				tagRef = tag;
		}
	}

	__forceinline void FinishShadowWriteRange(UINT slot, UINT count)
	{
		if (slot < capacity && count && count <= capacity - slot)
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
			if (auto *t = EnsureTags(blk)) {
				const uint8_t tag = base ? TagShadow : TagLost;
				uint8_t &tagRef = t[slot & blockMask];
				if (tagRef != tag)
					tagRef = tag;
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
			if (auto *t = EnsureTags(blk)) {
				const uint8_t tag = base ? TagShadow : TagLost;
				for (UINT i = 0; i < n; ++i) {
					uint8_t &tagRef = t[inBlock + i];
					if (tagRef != tag)
						tagRef = tag;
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
			const uint8_t *t = fastBlocks[blk].tags.load(std::memory_order_acquire);
			if (!t) {
				offset += n;
				continue;
			}
			SIZE_T base = fastBlocks[blk].base.load(std::memory_order_acquire);
			if (!base)
				base = blocks[blk].base.load(std::memory_order_acquire);
			const InlineCbvDesc *cbvs = nullptr;
			UINT i = 0;
			while (i < n) {
				const uint8_t tag = t[inBlock + i];
				if (tag == TagEmpty) {
					++i;
					continue;
				}
				if (tag == TagLost)
					return false;
				if (tag == TagInlineCbv) {
					if (!cbvs) {
						cbvs = fastBlocks[blk].cbvs.load(std::memory_order_acquire);
						if (!cbvs)
							cbvs = blocks[blk].cbvs.load(std::memory_order_acquire);
						if (!cbvs)
							return false;
					}
					const InlineCbvDesc &entry = cbvs[inBlock + i];
					D3D12_CONSTANT_BUFFER_VIEW_DESC desc{entry.bufferLocation, entry.sizeInBytes};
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
				if (tag == TagShadow) {
					if (!base)
						return false;
					UINT run = 1;
					while (i + run < n && t[inBlock + i + run] == TagShadow)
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

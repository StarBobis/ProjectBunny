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
// Keep opaque descriptors in sparse CPU heaps. CBVs with a complete native
// view can instead be recreated from the current logical record on demand.
class DX12CpuDescriptorPages
{
	static constexpr UINT MinBlockSize = 256;
	static constexpr UINT MaxBlocks = 32;
	struct Block
	{
		std::mutex creation;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		std::atomic<SIZE_T> base = 0;
		std::unique_ptr<D3D12_CONSTANT_BUFFER_VIEW_DESC[]> cbvDescStorage;
		std::atomic<D3D12_CONSTANT_BUFFER_VIEW_DESC *> cbvDescs = nullptr;
	};

	ID3D12Device *device;
	const UINT increment;
	const UINT capacity;
	const UINT nodeMask;
	const UINT blockSize;
	const UINT blockShift;
	const UINT blockMask;
	std::mutex initialization;
	std::atomic<bool> initialized{false};
	std::unique_ptr<Block[]> blocks;
	std::unique_ptr<std::atomic<uint64_t>[]> written;
	// Rewriting a slot clears its lost bit after a successful mirror write.
	std::unique_ptr<std::atomic<uint64_t>[]> lost;
	std::unique_ptr<std::atomic<uint64_t>[]> deferredCbv;
	// One token per 64 slots, issued only when a consumer caches a copy.
	inline static std::atomic<uint64_t> nextWriteVersion{1};
	std::unique_ptr<std::atomic<uint64_t>[]> writeVersions;

	void EnsureStorage()
	{
		if (initialized.load(std::memory_order_acquire))
			return;
		std::lock_guard lock(initialization);
		if (initialized.load(std::memory_order_relaxed))
			return;
		const UINT words = capacity ? (capacity - 1) / 64 + 1 : 0;
		blocks = std::make_unique<Block[]>(capacity ? ((capacity - 1) >> blockShift) + 1 : 0);
		written = std::make_unique<std::atomic<uint64_t>[]>(words);
		lost = std::make_unique<std::atomic<uint64_t>[]>(words);
		deferredCbv = std::make_unique<std::atomic<uint64_t>[]>(words);
		writeVersions = std::make_unique<std::atomic<uint64_t>[]>(words);
		initialized.store(true, std::memory_order_release);
	}

	// Keep sparse allocation but cap native heap objects per application
	// heap. Allocating one native heap per 256 slots costs thousands of
	// driver allocations for common million-descriptor bindless heaps.
	static UINT BlockSizeFor(UINT slots)
	{
		const UINT minimum = slots ? (slots - 1) / MaxBlocks + 1 : 1u;
		return (std::max)(MinBlockSize, std::bit_ceil(minimum));
	}

	static uint64_t Mask(UINT bit, UINT count)
	{
		return (UINT64_MAX >> (64 - count)) << bit;
	}

	void InvalidateWriteVersion(UINT word)
	{
		if (writeVersions[word].load(std::memory_order_relaxed))
			writeVersions[word].store(0, std::memory_order_release);
	}

	void MarkWritten(UINT word, uint64_t mask, bool copied)
	{
		if (!copied) {
			lost[word].fetch_or(mask, std::memory_order_release);
		} else {
			if ((written[word].load(std::memory_order_relaxed) & mask) != mask)
				written[word].fetch_or(mask, std::memory_order_release);
			if (lost[word].load(std::memory_order_relaxed) & mask)
				lost[word].fetch_and(~mask, std::memory_order_release);
		}
		if (deferredCbv[word].load(std::memory_order_relaxed) & mask)
			deferredCbv[word].fetch_and(~mask, std::memory_order_release);
		InvalidateWriteVersion(word);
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

	D3D12_CONSTANT_BUFFER_VIEW_DESC *EnsureCbvDescs(UINT index)
	{
		Block &block = blocks[index];
		if (auto *descs = block.cbvDescs.load(std::memory_order_acquire))
			return descs;
		std::lock_guard lock(block.creation);
		if (!block.cbvDescStorage) {
			const UINT count = (std::min)(blockSize, capacity - (index << blockShift));
			block.cbvDescStorage = std::make_unique<D3D12_CONSTANT_BUFFER_VIEW_DESC[]>(count);
			block.cbvDescs.store(block.cbvDescStorage.get(), std::memory_order_release);
		}
		return block.cbvDescs.load(std::memory_order_relaxed);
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
		  blockMask(blockSize - 1) {}

	ID3D12Device *Device() const { return device; }

	// Opaque copies can change physical bytes even when the logical view ID
	// is unchanged. Each invalidated word receives a fresh process-wide token
	// on observation, including after the application recreates a heap.
	uint64_t PhysicalWriteFingerprint(UINT slot, UINT count) const
	{
		if (!count || slot >= capacity || count > capacity - slot ||
			!initialized.load(std::memory_order_acquire))
			return 0;
		uint64_t hash = 0;
		const UINT last = (slot + count - 1) / 64;
		for (UINT word = slot / 64; word <= last; ++word) {
			auto &entry = writeVersions[word];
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
		EnsureStorage();
		const UINT word = slot / 64;
		const uint64_t mask = UINT64_C(1) << (slot % 64);
		if (!(deferredCbv[word].load(std::memory_order_relaxed) & mask))
			deferredCbv[word].fetch_or(mask, std::memory_order_release);
		InvalidateWriteVersion(word);
	}

	void DeferConstantBufferViewWithDesc(UINT slot, const D3D12_CONSTANT_BUFFER_VIEW_DESC &desc)
	{
		if (slot >= capacity)
			return;
		EnsureStorage();
		if (auto *descs = EnsureCbvDescs(slot >> blockShift))
			descs[slot & blockMask] = desc;
		const UINT word = slot / 64;
		const uint64_t mask = UINT64_C(1) << (slot % 64);
		if (!(deferredCbv[word].load(std::memory_order_relaxed) & mask))
			deferredCbv[word].fetch_or(mask, std::memory_order_release);
	}

	Footprint GetFootprint() const
	{
		Footprint result;
		if (!initialized.load(std::memory_order_acquire))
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

	// All writers operate on the application's destination range. D3D12
	// requires synchronization for overlapping writes; disjoint slots may
	// be updated by independent recording threads.
	template<class Writer>
	void Write(UINT slot, UINT count, Writer write)
	{
		if (slot >= capacity || count > capacity - slot)
			return;
		EnsureStorage();
		if (count == 1) {
			const SIZE_T base = EnsureBlock(slot >> blockShift);
			if (base)
				write(D3D12_CPU_DESCRIPTOR_HANDLE{base + (slot & blockMask) * SIZE_T(increment)}, 0, 1, base);
			MarkWritten(slot / 64, UINT64_C(1) << (slot % 64), base != 0);
			return;
		}
		UINT offset = 0;
		while (offset < count) {
			const UINT current = slot + offset;
			const UINT inBlock = current & blockMask;
			const UINT n = (std::min)(count - offset, blockSize - inBlock);
			const SIZE_T base = EnsureBlock(current >> blockShift);
			if (base)
				write(D3D12_CPU_DESCRIPTOR_HANDLE{base + inBlock * SIZE_T(increment)}, offset, n, base);
			for (UINT i = current; i < current + n;) {
				const UINT bit = i % 64;
				const UINT bits = (std::min)(n - (i - current), 64 - bit);
				const auto mask = Mask(bit, bits);
				MarkWritten(i / 64, mask, base != 0);
				i += bits;
			}
			offset += n;
		}
	}

	template<class ReadConstantBufferView>
	bool CopyTo(UINT slot, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
		ReadConstantBufferView readConstantBufferView) const
	{
		if (slot >= capacity || count > capacity - slot)
			return false;
		if (!initialized.load(std::memory_order_acquire))
			return true;
		UINT offset = 0;
		while (offset < count) {
			const UINT current = slot + offset;
			const UINT inBlock = current & blockMask;
			const UINT word = current / 64;
			const UINT bit = current % 64;
			const UINT n = (std::min)(count - offset, 64 - bit);
			const uint64_t mask = Mask(bit, n);
			const uint64_t cbvs = deferredCbv[word].load(std::memory_order_acquire) & mask;
			const uint64_t opaque = mask & ~cbvs;
			if (lost[word].load(std::memory_order_acquire) & opaque)
				return false;
			uint64_t deferred = cbvs >> bit;
			if (deferred) {
				const auto *inlineDescs = blocks[current >> blockShift].cbvDescs.load(std::memory_order_acquire);
				while (deferred) {
					const UINT index = std::countr_zero(deferred);
					D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
					if (inlineDescs)
						desc = inlineDescs[(current + index) & blockMask];
					else if (!readConstantBufferView(current + index, &desc))
						return false;
					device->CreateConstantBufferView(&desc,
						{dest.ptr + (offset + index) * SIZE_T(increment)});
					deferred &= deferred - 1;
				}
			}
			uint64_t valid = (written[word].load(std::memory_order_acquire) & opaque) >> bit;
			const SIZE_T base = blocks[current >> blockShift].base.load(std::memory_order_acquire);
			while (valid) {
				const UINT start = std::countr_zero(valid);
				const UINT length = std::countr_one(valid >> start);
				device->CopyDescriptorsSimple(length, {dest.ptr + (offset + start) * SIZE_T(increment)},
					{base + (inBlock + start) * SIZE_T(increment)}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				valid &= ~Mask(start, length);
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

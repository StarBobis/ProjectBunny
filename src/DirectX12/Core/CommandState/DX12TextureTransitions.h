#pragma once

#include <d3d12.h>
#include <atomic>
#include <vector>

// Explicit legacy states in this recording only. An allocation identity
// survives pointer reuse, and an all-subresources transition supersedes all
// earlier exceptions for that allocation.
//
// Backed by two generation-reused flat open-addressed hash tables (an
// all-subresources table for the common case and a lazily allocated
// per-subresource table) stamped with a monotonic sequence number so
// ALL_SUBRESOURCES supersedes older per-subresource entries in O(1) without
// scanning or erasing, and Clear() is an O(1) generation increment with zero
// heap frees.
class DX12TextureTransitions {
public:
	inline static std::atomic<bool> enabled{false};

	void Clear() noexcept
	{
		if (mAllCount == 0 && mSubCount == 0)
			return;
		mAllCount = 0;
		mSubCount = 0;
		++mGeneration;
		if (mGeneration == 0) {
			for (AllEntry &slot : mAllSlots)
				slot.generation = 0;
			for (SubEntry &slot : mSubSlots)
				slot.generation = 0;
			mGeneration = 1;
		}
	}

	void Observe(UINT64 allocation, const D3D12_RESOURCE_TRANSITION_BARRIER &transition, bool pending);
	bool Find(UINT64 allocation, UINT subresource, D3D12_RESOURCE_STATES &state) const;

private:
	struct AllEntry {
		UINT64 allocation = 0;
		UINT64 seq = 0;
		D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
		UINT32 generation = 0;
	};

	struct SubEntry {
		UINT64 allocation = 0;
		UINT64 seq = 0;
		UINT subresource = 0;
		D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
		UINT32 generation = 0;
	};

	static constexpr size_t kInitialAllCapacity = 256;
	static constexpr size_t kInitialSubCapacity = 128;

	static size_t HashAllocation(UINT64 allocation) noexcept
	{
		UINT64 v = allocation;
		v ^= v >> 33;
		v *= 0xff51afd7ed558ccdull;
		v ^= v >> 33;
		return static_cast<size_t>(v);
	}

	static size_t HashAllocationSub(UINT64 allocation, UINT subresource) noexcept
	{
		UINT64 v = allocation ^ (static_cast<UINT64>(subresource) * 0x9e3779b97f4a7c15ull);
		v ^= v >> 33;
		v *= 0xff51afd7ed558ccdull;
		v ^= v >> 33;
		return static_cast<size_t>(v);
	}

	void InsertOrAssignAll(UINT64 allocation, D3D12_RESOURCE_STATES state, UINT64 seq);
	void InsertOrAssignSub(UINT64 allocation, UINT subresource, D3D12_RESOURCE_STATES state, UINT64 seq);
	const AllEntry *FindAll(UINT64 allocation) const noexcept;
	const SubEntry *FindSub(UINT64 allocation, UINT subresource) const noexcept;
	void GrowAll(size_t newCapacity);
	void GrowSub(size_t newCapacity);

	std::vector<AllEntry> mAllSlots;
	std::vector<SubEntry> mSubSlots;
	size_t mAllCount = 0;
	size_t mSubCount = 0;
	UINT64 mSeq = 0;
	UINT32 mGeneration = 1;
};

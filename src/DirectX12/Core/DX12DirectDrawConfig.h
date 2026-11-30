#pragma once

#include <d3d12.h>
#include <atomic>

namespace DX12DirectDraw
{
inline std::atomic<bool> reserveSlotsAtCreation{false};
inline constexpr UINT MinimumReservation = 64;
inline constexpr UINT MaximumReservation = 4096;
inline std::atomic<UINT> nextHeapReservation{MinimumReservation};
inline constexpr GUID LogicalHeapCount{0x823016ad, 0x87fa, 0x4799, {0x9b, 0x28, 0x50, 0x20, 0x96, 0x58, 0xd1, 0x8e}};
inline constexpr GUID NativeRootBlob{0xe8e00a5b, 0xd06e, 0x4857, {0xaf, 0xad, 0xf4, 0x74, 0xdb, 0x61, 0x40, 0xe3}};
#ifdef PROJECTBUNNY_DX12_AUDIT
inline std::atomic<UINT> auditedBatches{0};
inline std::atomic<UINT> auditedSlotWrites{0};
inline std::atomic<UINT> auditedVertexSampleCopies{0};
#endif

inline UINT GetLogicalHeapCount(ID3D12DescriptorHeap *heap)
{
	UINT count = 0;
	UINT bytes = sizeof(count);
	return heap && SUCCEEDED(heap->GetPrivateData(LogicalHeapCount, &bytes, &count)) && bytes == sizeof(count)
		? count : 0;
}

inline void ObserveReservationUse(UINT used)
{
	UINT budget = nextHeapReservation.load(std::memory_order_relaxed);
	while (budget < MaximumReservation && used > budget / 2) {
		const UINT larger = budget * 2;
		if (nextHeapReservation.compare_exchange_weak(budget, larger, std::memory_order_relaxed))
			budget = larger;
	}
}

inline UINT ReservationForHeap(ID3D12Device *device, UINT count)
{
	constexpr UINT minimumLimit = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1;
	const UINT requested = nextHeapReservation.load(std::memory_order_relaxed);
	if (count <= minimumLimit - requested)
		return requested;
	if (count > minimumLimit)
		return 0;
	// Tier 3 advertises at least one million slots. The original heap
	// creation path retries the game's capacity if the driver declines more.
	D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
	if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
		options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3)
		return requested;
	return minimumLimit - count;
}
}

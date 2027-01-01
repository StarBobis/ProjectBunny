#pragma once

#include <atomic>
#include <d3d12.h>
#include <wrl/client.h>

// One immutable CPU descriptor and the texture it addresses. Bindings can
// share it across alias changes, recapture and configuration reload.
struct DX12TextureView {
	inline static std::atomic<UINT64> nextIdentity{1};
	const UINT64 identity = nextIdentity.fetch_add(1, std::memory_order_relaxed);
	ID3D12Device *device = nullptr; // Owned by the resource and descriptor heap.
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	// Only a file loader's full, immutable view can supply command-dump pixels.
	// References keep the exact upload alive across reassignment of the source name.
	Microsoft::WRL::ComPtr<ID3D12Resource> fileUpload;
	bool isFileTexture = false;
	bool isPersistentRwTexture = false;
	bool isCopyDescTexture = false;
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	UINT64 gameAllocation = 0; // File uploads have no game barriers.
	mutable UINT64 lastUsedPresent = 0;

	__forceinline void TouchLastUsedPresent(UINT64 present) const noexcept
	{
		auto ref = std::atomic_ref<UINT64>(lastUsedPresent);
		if (ref.load(std::memory_order_relaxed) != present)
			ref.store(present, std::memory_order_relaxed);
	}

	__forceinline UINT64 ReadLastUsedPresent() const noexcept
	{
		return std::atomic_ref<UINT64>(lastUsedPresent).load(std::memory_order_relaxed);
	}

	DX12TextureView() = default;
	DX12TextureView(ID3D12Device *owner, ID3D12Resource *texture, const D3D12_SHADER_RESOURCE_VIEW_DESC &view,
		ID3D12DescriptorHeap *storage, UINT64 allocation)
		: device(owner), resource(texture), desc(view), heap(storage),
		  cpu(storage ? storage->GetCPUDescriptorHandleForHeapStart() : D3D12_CPU_DESCRIPTOR_HANDLE{}), gameAllocation(allocation) {}
};

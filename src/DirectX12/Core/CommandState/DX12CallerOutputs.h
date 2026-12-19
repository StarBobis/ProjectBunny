#pragma once

#include "../Models/DX12PsoModels.h"
#include <array>
#include <atomic>
#include <memory>
#include <wrl/client.h>

// Zero keeps descriptor copying off for mods that never redirect caller output.
inline std::atomic<UINT64> gDX12CallerOutputGeneration{0};

void DX12RecordLightOutputView(ID3D12Resource *resource, DXGI_FORMAT viewFormat, bool isDsv,
	D3D12_CPU_DESCRIPTOR_HANDLE dest);
void DX12CopyLightOutputViewsSimple(ID3D12Device *device, UINT count,
	D3D12_CPU_DESCRIPTOR_HANDLE destStart, D3D12_CPU_DESCRIPTOR_HANDLE srcStart,
	D3D12_DESCRIPTOR_HEAP_TYPE type);
void DX12CopyLightOutputViews(ID3D12Device *device,
	UINT numDstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE *dstStarts, const UINT *dstSizes,
	UINT numSrcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE *srcStarts, const UINT *srcSizes,
	D3D12_DESCRIPTOR_HEAP_TYPE type);
void DX12ForgetLightOutputViewsRange(SIZE_T cpuStart, SIZE_T cpuEnd);
void DX12ForgetLightOutputViewsResource(ID3D12Resource *resource);
bool DX12LookupLightOutputView(SIZE_T cpuHandle, DX12DescriptorSummary *outSummary);

struct DX12OutputViews
{
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> colors{};
	UINT colorCount = 0;
	D3D12_CPU_DESCRIPTOR_HANDLE depth{};

	void Bind(ID3D12GraphicsCommandList *list) const;
};

bool DX12RetainResource(ID3D12Resource *resource);
void DX12ReleaseRetainedResource(ID3D12Resource *resource);

// Zero-allocation COM/resource lifetime holder replacing std::shared_ptr with
// custom deleter in DX12OutputDescriptor (avoids up to 9 heap control-block
// alloc/free cycles per OMSetRenderTargets call).
class DX12RetainedResourceHandle
{
public:
	DX12RetainedResourceHandle() = default;
	~DX12RetainedResourceHandle() { reset(); }

	DX12RetainedResourceHandle(const DX12RetainedResourceHandle &other)
	{
		if (other.mResource && DX12RetainResource(other.mResource))
			mResource = other.mResource;
	}

	DX12RetainedResourceHandle &operator=(const DX12RetainedResourceHandle &other)
	{
		if (this != &other) {
			ID3D12Resource *next = nullptr;
			if (other.mResource && DX12RetainResource(other.mResource))
				next = other.mResource;
			reset();
			mResource = next;
		}
		return *this;
	}

	DX12RetainedResourceHandle(DX12RetainedResourceHandle &&other) noexcept
		: mResource(other.mResource)
	{
		other.mResource = nullptr;
	}

	DX12RetainedResourceHandle &operator=(DX12RetainedResourceHandle &&other) noexcept
	{
		if (this != &other) {
			reset();
			mResource = other.mResource;
			other.mResource = nullptr;
		}
		return *this;
	}

	// Takes ownership of an already-retained reference from DX12RetainResource.
	void Attach(ID3D12Resource *resource) noexcept
	{
		if (mResource)
			DX12ReleaseRetainedResource(mResource);
		mResource = resource;
	}

	void reset() noexcept
	{
		if (mResource) {
			DX12ReleaseRetainedResource(mResource);
			mResource = nullptr;
		}
	}

	ID3D12Resource *get() const noexcept { return mResource; }
	ID3D12Resource *operator->() const noexcept { return mResource; }
	explicit operator bool() const noexcept { return mResource != nullptr; }

private:
	ID3D12Resource *mResource = nullptr;
};

struct DX12OutputDescriptor
{
	D3D12_CPU_DESCRIPTOR_HANDLE source{};
	DX12DescriptorSummary descriptor;
	DX12RetainedResourceHandle retainedResource;
	bool tracked = false;
};

using DX12OutputMetadata = std::array<DX12OutputDescriptor, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1>;

class DX12CallerOutputs
{
public:
	void Remember(ID3D12Device *device, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE *colors,
		bool contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE *depth, UINT64 generation, bool captureMetadata);
	void Invalidate();
	const DX12OutputViews *RestorableViews(UINT64 generation) const;
	const std::shared_ptr<const DX12OutputMetadata> &Metadata() const { return metadata; }
	bool HasMetadata() const noexcept { return metadata != nullptr; }
	bool HasSavedViews() const noexcept { return restoreGeneration != 0; }

private:
	bool EnsureHeap(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT size,
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &heap);

	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> colorHeap;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> depthHeap;
	UINT colorIncrement = 0;
	UINT64 restoreGeneration = 0;
	DX12OutputViews saved;
	std::shared_ptr<const DX12OutputMetadata> metadata;
	// Reusable metadata backing storage. Invalidate() always clears all
	// retainedResource handles so backbuffers are never pinned across Close()
	// or swapchain resize, while keeping the control block allocated for reuse
	// whenever no async collect-queue task holds a reference (use_count() == 1).
	std::shared_ptr<DX12OutputMetadata> metadataReusable;
};

class DX12CallerOutputScope
{
public:
	DX12CallerOutputScope(ID3D12GraphicsCommandList *list, const DX12CallerOutputs &caller,
		UINT64 generation, const DX12OutputViews &redirected);
	~DX12CallerOutputScope();
	DX12CallerOutputScope(const DX12CallerOutputScope &) = delete;
	DX12CallerOutputScope &operator=(const DX12CallerOutputScope &) = delete;
	explicit operator bool() const { return original != nullptr; }

private:
	ID3D12GraphicsCommandList *commandList;
	const DX12OutputViews *original = nullptr;
};

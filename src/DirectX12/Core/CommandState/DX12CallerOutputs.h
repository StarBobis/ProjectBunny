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

struct DX12OutputDescriptor
{
	D3D12_CPU_DESCRIPTOR_HANDLE source{};
	DX12DescriptorSummary descriptor;
	std::shared_ptr<ID3D12Resource> retainedResource;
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

private:
	bool EnsureHeap(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT size,
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &heap);

	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> colorHeap;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> depthHeap;
	UINT colorIncrement = 0;
	UINT64 restoreGeneration = 0;
	DX12OutputViews saved;
	std::shared_ptr<const DX12OutputMetadata> metadata;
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

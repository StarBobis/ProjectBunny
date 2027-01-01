#pragma once

#include <memory>
#include <span>
#include <vector>

using DX12DirectDrawPatches = std::span<const DX12ModIaReplacement::DrawSrvTablePatch>;
using DX12DirectDrawPatchList = std::vector<DX12ModIaReplacement::DrawSrvTablePatch>;

std::shared_ptr<DX12DirectDrawPatchList> DX12AcquireDirectDrawPatchList(
	const DX12DirectDrawPatchList *copyFrom = nullptr);

inline DX12DirectDrawPatchList &DX12WriteDirectDrawPatches(std::shared_ptr<DX12DirectDrawPatchList> &patches)
{
	if (!patches)
		patches = DX12AcquireDirectDrawPatchList(nullptr);
	else if (patches.use_count() != 1)
		patches = DX12AcquireDirectDrawPatchList(patches.get());
	return *patches;
}
struct DX12DirectDrawPassLayout
{
	UINT colorTargets = UINT_MAX;
	UINT depthFormat = DXGI_FORMAT_UNKNOWN;
	UINT depthWrite = D3D12_DEPTH_WRITE_MASK_ZERO;
	UINT64 pixelTextures = 0;
	bool pixelReflected = false;
};

DX12DirectDrawPassLayout DX12GetDirectDrawPassLayout(ID3D12PipelineState *pipeline);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12SampleDrawVertexRows(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, const D3D12_VERTEX_BUFFER_VIEW &view);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12SampleDrawIndices(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT firstIndex, UINT indexCount);
void DX12ResetRecordedStreamBuffers(ID3D12CommandAllocator *allocator);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12AcquireRecordedComputeBuffer(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT64 bytes);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12AcquireRecordedDrawArgumentPage(ID3D12Device *device,
	ID3D12GraphicsCommandList *list);
bool DX12GraphicsSrvStageDenied(ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage);
bool DX12QueueDirectDrawTexture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const Bunny::CommandListTarget &target, const std::wstring &resourceName, UINT64 generation,
	std::shared_ptr<DX12DirectDrawPatchList> &patches, bool *outSlotAbsentInRoot = nullptr);
bool DX12PrepareDirectDrawBatch(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	std::span<const DX12DirectDrawPatches> patches,
	DX12OrderedDrawBatch &batch,
	ID3D12PipelineState *pipelineOverride = nullptr);
bool DX12PrepareDirectDrawRunForIndices(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, std::span<const size_t> drawIndices,
	DX12OrderedDrawBatch &batch,
	ID3D12PipelineState *pipelineOverride = nullptr,
	bool allowPipelineScope = false);
bool DX12DirectDrawBatchBindsPipeline(const DX12DirectDrawBatch &batch);
void DX12BindDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch, size_t draw);
void DX12RestoreDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch);
bool DX12AcquireReservedSrvBlock(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12SimulateContext *runtime, ID3D12DescriptorHeap *heap,
	std::span<const std::shared_ptr<const DX12TextureView>> views,
	D3D12_GPU_DESCRIPTOR_HANDLE &outHandle);
#ifdef PROJECTBUNNY_DX12_AUDIT
std::span<const D3D12_GPU_DESCRIPTOR_HANDLE> DX12AuditDirectDrawRows(
	const DX12DirectDrawBatch &batch, size_t &reused);
void DX12AuditStoreDirectDrawPatch(std::shared_ptr<DX12DirectDrawPatchList> &patches,
	DX12ModIaReplacement::DrawSrvTablePatch patch);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12AuditAcquireRecordedStreamBuffer(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT64 bytes);
bool DX12AuditResolveDirectSrvSlot(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	ID3D12DescriptorHeap *heap, const DX12ModIaReplacement::DrawSrvTablePatch &patch,
	D3D12_GPU_DESCRIPTOR_HANDLE &handle);
#endif

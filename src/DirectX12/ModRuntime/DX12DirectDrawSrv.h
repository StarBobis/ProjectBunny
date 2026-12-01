#pragma once

#include <span>

using DX12DirectDrawPatches = std::span<const DX12ModIaReplacement::DrawSrvTablePatch>;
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
bool DX12QueueDirectDrawTexture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const Bunny::CommandListTarget &target, const std::wstring &resourceName, UINT64 generation,
	std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patches);
bool DX12PrepareDirectDrawBatch(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	std::span<const DX12DirectDrawPatches> patches,
	DX12OrderedDrawBatch &batch);
void DX12BindDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch, size_t draw);
void DX12RestoreDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch);

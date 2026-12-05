#pragma once

#include <atomic>
#include <d3d12.h>

// Address-keyed thread caches observe retirement even when Release runs on a different thread.
inline std::atomic<UINT64> DX12PipelineRetirementGeneration{1};

inline UINT64 DX12PipelineRetirementVersion()
{
	return DX12PipelineRetirementGeneration.load(std::memory_order_acquire);
}

bool DX12TrackPipelineLifetimeLocked(ID3D12PipelineState *pipeline, UINT64 index);
void DX12CollectRetiredPipelines();
void DX12DiscardUntrackedPipeline(ID3D12PipelineState *pipeline, UINT64 index);
bool DX12ForgetPipelineShaderInfo(ID3D12PipelineState *pipeline, UINT64 index);
void DX12ForgetPsoRootSignature(UINT64 psoIndex, ID3D12PipelineState *pipeline);
UINT64 DX12GetPipelineIndex(ID3D12PipelineState *pipeline);
void DX12ForgetDirectDrawVariants(ID3D12PipelineState *pipeline, UINT64 lastIndex);

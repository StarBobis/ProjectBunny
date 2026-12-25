// DX12Wrapper namespace entry points (proxy/present bootstrap).
// Split from DX12Presentation.h; keep declarations in the layer that owns them.
#pragma once

#include "../DX12Resources.h"
#include "../Config/DX12Config.h"

namespace DX12Wrapper
{
	bool WrapD3D12DeviceResult(REFIID riid, void **device);
	bool WrapD3D12FenceResult(REFIID riid, void **fence);
	bool WrapD3D12ResourceResult(REFIID riid, void **resource);
	bool WrapD3D12PipelineStateResult(REFIID riid, void **pipelineState);
	bool WrapD3D12DebugInterfaceResult(REFIID riid, void **object);
	bool WrapD3D12AuxiliaryResult(REFIID riid, void **object);
	bool WrapD3D12DeviceFactoryResult(REFIID riid, void **object);
	bool WrapDXGIFactoryResult(REFIID riid, void **factory);
	bool WrapDXGISwapChainResult(REFIID riid, void **swapChain);
	void ConfigureSwapChainUpscaling(
		IDXGISwapChain *wrappedSwapChain, bool upscalingRequested,
		UINT gameWidth, UINT gameHeight, UINT upscaleWidth, UINT upscaleHeight, bool wantFullscreen);
	IUnknown *Unwrap(IUnknown *object);
	ID3D12Resource *UnwrapResource(ID3D12Resource *resource);
	ID3D12PipelineState *UnwrapPipelineState(ID3D12PipelineState *pipelineState);
	ID3D12RootSignature *UnwrapRootSignature(ID3D12RootSignature *rootSignature);
	ID3D12DescriptorHeap *UnwrapDescriptorHeap(ID3D12DescriptorHeap *heap);
	ID3D12CommandList *UnwrapCommandList(ID3D12CommandList *commandList);
	ID3D12Resource *UnwrapBarrierResource(ID3D12Resource *resource);
	void UnwrapResourceBarrierArray(
		const D3D12_RESOURCE_BARRIER *source,
		UINT count,
		std::vector<D3D12_RESOURCE_BARRIER> *storage,
		const D3D12_RESOURCE_BARRIER **result);
	void Shutdown();
}



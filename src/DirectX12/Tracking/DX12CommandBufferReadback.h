#pragma once

#include <d3d12.h>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// F8 owns the ticket until the manifest is finished. Recorded command lists keep
// a weak ticket and retain their staging pages across every legal execution.
struct DX12CommandBufferReadback
{
	enum class Phase { Recorded, Submitted, Ready, Skipped };
	enum class IndirectKind : uint8_t { None, Draw, DrawIndexed, Dispatch, Count };
	std::mutex lock;
	std::condition_variable changed;
	Phase phase = Phase::Recorded;
	const char *reason = nullptr;
	std::vector<uint8_t> bytes;
	UINT64 generation = 0;
	UINT64 occurrence = 0;
	std::wstring label;
	std::wstring filePrefix;
	unsigned formats = 0;
	UINT stride = 0;
	IndirectKind indirectKind = IndirectKind::None;
	UINT indirectArgsOffset = 0;
	bool isTexture = false;
	bool ignoreReloadGeneration = false;
	D3D12_RESOURCE_DESC textureDesc = {};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT textureFootprint = {};
	UINT textureRows = 0;
	UINT64 textureRowBytes = 0;
};

void DX12RecordCommandBufferReadback(ID3D12GraphicsCommandList *list, ID3D12Resource *source,
	D3D12_RESOURCE_STATES state, UINT64 offset, UINT64 bytes, const std::shared_ptr<DX12CommandBufferReadback> &job);

inline void DX12RecordCommandBufferReadback(ID3D12GraphicsCommandList *list, ID3D12Resource *source,
	D3D12_RESOURCE_STATES state, UINT64 bytes, const std::shared_ptr<DX12CommandBufferReadback> &job)
{
	DX12RecordCommandBufferReadback(list, source, state, 0, bytes, job);
}

void DX12RecordCommandTextureReadback(ID3D12GraphicsCommandList *list, ID3D12Resource *source,
	D3D12_RESOURCE_STATES state, UINT subresource, const std::shared_ptr<DX12CommandBufferReadback> &job);

void DX12FlushDeferredRenderPassReadbacks(ID3D12GraphicsCommandList *list);
void DX12DiscardDeferredRenderPassReadbacks(ID3D12GraphicsCommandList *list, const char *reason);

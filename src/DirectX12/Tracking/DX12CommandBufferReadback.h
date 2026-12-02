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
	std::mutex lock;
	std::condition_variable changed;
	Phase phase = Phase::Recorded;
	const char *reason = nullptr;
	std::vector<uint8_t> bytes;
	UINT64 generation = 0;
	UINT64 occurrence = 0;
	std::wstring label;
	unsigned formats = 0;
	UINT stride = 0;
};

void DX12RecordCommandBufferReadback(ID3D12GraphicsCommandList *list, ID3D12Resource *source,
	D3D12_RESOURCE_STATES state, UINT64 bytes, const std::shared_ptr<DX12CommandBufferReadback> &job);

#pragma once

#include <d3d12.h>
#include <atomic>
#include <unordered_map>
#include <utility>
#include <vector>

// Explicit legacy states in this recording only. An allocation identity
// survives pointer reuse, and an all-subresources transition supersedes all
// earlier exceptions for that allocation.
class DX12TextureTransitions {
public:
	inline static std::atomic<bool> enabled{false};
	DX12TextureTransitions() = default;
	DX12TextureTransitions(const DX12TextureTransitions &other) : states(other.states) {}
	DX12TextureTransitions &operator=(const DX12TextureTransitions &other)
	{
		if (this != &other) {
			states = other.states;
			lastAllocation = 0;
			lastEntry = nullptr;
		}
		return *this;
	}
	DX12TextureTransitions(DX12TextureTransitions &&other) noexcept : states(std::move(other.states))
	{
		other.lastAllocation = 0;
		other.lastEntry = nullptr;
	}
	DX12TextureTransitions &operator=(DX12TextureTransitions &&other) noexcept
	{
		if (this != &other) {
			states = std::move(other.states);
			lastAllocation = 0;
			lastEntry = nullptr;
			other.lastAllocation = 0;
			other.lastEntry = nullptr;
		}
		return *this;
	}
	void Clear()
	{
		states.clear();
		lastAllocation = 0;
		lastEntry = nullptr;
	}
	void Observe(UINT64 allocation, const D3D12_RESOURCE_TRANSITION_BARRIER &transition, bool pending);
	bool Find(UINT64 allocation, UINT subresource, D3D12_RESOURCE_STATES &state) const;

private:
	struct Entry {
		D3D12_RESOURCE_STATES allState = D3D12_RESOURCE_STATE_COMMON;
		bool hasAll = false;
		std::vector<std::pair<UINT, D3D12_RESOURCE_STATES>> subresources;
	};
	std::unordered_map<UINT64, Entry> states;
	UINT64 lastAllocation = 0;
	Entry *lastEntry = nullptr;
};

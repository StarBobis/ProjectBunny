#pragma once

#include <d3d12.h>
#include <atomic>
#include <map>

// Explicit legacy states in this recording only. An allocation identity
// survives pointer reuse, and an all-subresources transition supersedes all
// earlier exceptions for that allocation.
class DX12TextureTransitions {
public:
	inline static std::atomic<bool> enabled{false};
	void Clear() { states.clear(); }
	void Observe(UINT64 allocation, const D3D12_RESOURCE_TRANSITION_BARRIER &transition, bool pending);
	bool Find(UINT64 allocation, UINT subresource, D3D12_RESOURCE_STATES &state) const;

private:
	std::map<std::pair<UINT64, UINT>, D3D12_RESOURCE_STATES> states;
};

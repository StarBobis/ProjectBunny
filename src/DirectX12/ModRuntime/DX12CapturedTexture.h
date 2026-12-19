#pragma once

#include "Core/CommandState/DX12TextureTransitions.h"
#include <map>
#include <optional>
#include <vector>

// File textures and owned snapshots can be sampled and copied without changing their shared read state.
inline constexpr auto DX12ModTextureReadState = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;

struct DX12CapturedTextureRange {
	UINT64 allocation = 0;
	UINT mipCount = 0, sliceCount = 0, firstSubresource = 0, sliceStride = 0;

	bool Set(const D3D12_RESOURCE_DESC &resource, const D3D12_SHADER_RESOURCE_VIEW_DESC &view, UINT64 gameAllocation);
	bool OverlapsUav(const D3D12_RESOURCE_DESC &resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC *view) const;
};

class DX12CapturedTextureReads {
public:
	bool Add(const DX12TextureTransitions &observed, ID3D12Resource *resource, const DX12CapturedTextureRange &range,
		D3D12_COMMAND_LIST_TYPE type, std::optional<D3D12_RESOURCE_STATES> fallbackState = std::nullopt);
	void Append(std::vector<D3D12_RESOURCE_BARRIER> &before, std::vector<D3D12_RESOURCE_BARRIER> &after) const;

private:
	std::map<std::pair<UINT64, UINT>, D3D12_RESOURCE_BARRIER> transitions;
};

D3D12_SRV_DIMENSION DX12DefaultTextureViewDimension(const D3D12_RESOURCE_DESC &resource);
D3D12_SHADER_RESOURCE_VIEW_DESC DX12DefaultTextureSrv(const D3D12_RESOURCE_DESC &resource);

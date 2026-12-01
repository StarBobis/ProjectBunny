#pragma once

#include <d3d12.h>
#include <string>
#include <vector>

struct DX12DdsSubresourceInfo {
	UINT64 rowBytes = 0;
	UINT64 numRows = 0;
	UINT64 dataOffset = 0;
	UINT depth = 1;
};

struct DX12DdsTextureInfo {
	D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	UINT width = 0, height = 0;
	UINT depth = 1, arraySize = 1, mipLevels = 1;
	bool cube = false;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	std::vector<DX12DdsSubresourceInfo> subresources;

	void SetSrgb(bool srgb);
	bool Parse(const std::vector<unsigned char> &bytes, std::string &reason);
	D3D12_SHADER_RESOURCE_VIEW_DESC View() const;
};

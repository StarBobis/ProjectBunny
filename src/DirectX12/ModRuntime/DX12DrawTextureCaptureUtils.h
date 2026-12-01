#pragma once

#include <d3d12.h>
#include <string>
#include <memory>

struct DX12TextureView;

// A graphics ref assignment captures the live SRV at the table slot.
class DX12DrawTextureCaptureUtils
{
public:
	static bool CaptureTextureToLoadedResource(ID3D12Device *device, const std::wstring &name, SIZE_T cpuHandle, UINT64 generation);
	static bool Save(const std::wstring &name, const std::shared_ptr<const DX12TextureView> &view, UINT64 generation);
};

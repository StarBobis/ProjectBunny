#pragma once

#include <d3d12.h>
#include <string>

// A graphics ref assignment captures the live SRV at the table slot.
class DX12DrawTextureCaptureUtils
{
public:
	static bool CaptureTextureToLoadedResource(ID3D12Device *device, const std::wstring &name, SIZE_T cpuHandle);
};

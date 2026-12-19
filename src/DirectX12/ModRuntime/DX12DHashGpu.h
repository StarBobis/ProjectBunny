#pragma once

#include <d3d12.h>
#include <cstdint>

enum class DX12DHashReadPolicy
{
	Cached = 0,
	Live = 1,
};

struct DX12DHashSettings
{
	UINT mipSize = 256;
	bool allowRehash = false;
};

void DX12DHashSetSettings(UINT mipSize, bool allowRehash);
DX12DHashSettings DX12DHashGetSettings();
void DX12DHashClearCache();
void DX12DHashInvalidateCachedHashes();
void DX12DHashResetDeviceContext();

// Compute or retrieve cached 64-bit perceptual dHash (DX11-bit-exact GPU shader)
// for a single-slice, non-MSAA Texture2D.
bool DX12DHashGetForTexture(
	ID3D12Device *device,
	ID3D12Resource *texture,
	DXGI_FORMAT srvFormat,
	D3D12_RESOURCE_STATES fallbackState,
	bool hasFallbackState,
	UINT preferMipSize,
	bool allowRehash,
	uint64_t *outHash,
	UINT mostDetailedMip = 0,
	UINT mipLevels = UINT_MAX,
	DX12DHashReadPolicy readPolicy = DX12DHashReadPolicy::Cached);

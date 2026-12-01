#pragma once

#include <d3d12.h>
#include <string>
#include <memory>

struct DX12TextureView;
class DX12DescriptorSummary;
namespace Bunny { class CommandListTarget; }

// A graphics ref assignment captures the live SRV at the table slot.
class DX12DrawTextureCaptureUtils
{
public:
	static std::shared_ptr<const DX12TextureView> NullView(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const Bunny::CommandListTarget &target, const DX12DescriptorSummary *native, UINT64 generation);
	static void ClearNullViewsLocked();
	static bool CaptureTextureToLoadedResource(ID3D12Device *device, const std::wstring &name, SIZE_T cpuHandle, UINT64 generation, bool unlessNull);
	static bool Save(const std::wstring &name, const std::shared_ptr<const DX12TextureView> &view, UINT64 generation, bool unlessNull = false);
};

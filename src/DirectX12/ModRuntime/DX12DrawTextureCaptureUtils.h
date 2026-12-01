#pragma once

#include <d3d12.h>
#include <string>
#include <memory>
#include <optional>
#include "Config/DX12Config.h"

struct DX12TextureView;
class DX12DescriptorSummary;
struct DX12GraphicsTextureSource {
	Bunny::CommandListTarget target;
	bool copy = false;
	bool unlessNull = false;
	static std::optional<DX12GraphicsTextureSource> Parse(const std::wstring &value);
};
class DX12DrawTextureCaptureUtils
{
public:
	static std::shared_ptr<const DX12TextureView> NullView(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const Bunny::CommandListTarget &target, const DX12DescriptorSummary *native, UINT64 generation);
	static void ClearNullViewsLocked();
	static bool ReadView(ID3D12Device *device, SIZE_T cpuHandle, std::shared_ptr<const DX12TextureView> &view);
	static std::shared_ptr<const DX12TextureView> Copy(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const DX12TextureView &source, UINT64 generation);
	static bool Save(const std::wstring &name, const std::shared_ptr<const DX12TextureView> &view, UINT64 generation);
};

#pragma once

#include "../Core/Diag/DX12Diag.h"
#include "../Core/ModState/DX12LoadedResourceState.h"
#include "DX12DrawTextureSrvViewUtils.h"


// A graphics ref assignment pins the tracked allocation and its exact SRV.
// Recapture publishes the new view only after construction succeeds.
class DX12DrawTextureCaptureUtils
{
public:
	static bool CaptureTextureToLoadedResource(
		ID3D12Device *device,
		const std::wstring &name,
		const DX12DescriptorSummary &source)
	{
		if (!device || name.empty() || !source.resource || !source.hasResourceDesc ||
			source.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			return false;
		const auto generation = DX12ModGetReloadGenerationFast();
		Microsoft::WRL::ComPtr<ID3D12Resource> texture;
		texture.Attach(DX12AcquireTrackedViewResource(source.resource, source.viewResourceGeneration));
		if (!texture)
			return false;
		const auto physical = texture->GetDesc();
		const auto view = source.hasSrvDesc ? source.srvDesc : DX12DefaultTextureSrv(physical);
		DX12CapturedTextureRange range;
		if (view.Format == DXGI_FORMAT_UNKNOWN || !range.Set(physical, view, source.viewResourceGeneration))
			return false;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
			return false;
		const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
		device->CreateShaderResourceView(texture.Get(), source.hasSrvDesc ? &view : nullptr, cpu);

		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
		if (generation != DX12ModGetReloadGenerationFast()) {
			ReleaseSRWLockExclusive(&gModLock);
			return false;
		}
		auto &entry = gLoadedResources[name];
		ReleaseLoadedResourceObjects(&entry);
		entry = DX12LoadedResource();
		entry.name = name;
		entry.path = L"<captured>";
		entry.drawSrvWidth = static_cast<UINT>(physical.Width);
		entry.drawSrvHeight = physical.Height;
		entry.drawSrvMipLevels = physical.MipLevels;
		entry.drawSrvFormat = view.Format;
		entry.drawSrvDimension = view.ViewDimension;
		entry.capturedTexture = range;
		entry.drawSrvTextureResource = texture.Detach();
		entry.drawSrvHeap = heap.Detach();
		entry.drawSrvCpu = cpu;
		ReleaseSRWLockExclusive(&gModLock);

		DX12_LOG("DX12ResourceAliasDiag",
			"event=capture_saved name=%S resource=%p format=%u width=%u height=%u mips=%u",
			name.c_str(), source.resource, static_cast<UINT>(view.Format), static_cast<UINT>(physical.Width),
			physical.Height, physical.MipLevels);
		return true;
	}
};

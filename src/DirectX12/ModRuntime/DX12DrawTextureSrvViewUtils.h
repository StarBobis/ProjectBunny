#pragma once

// SRV view construction for draw-time texture replacement: build a view that
// reproduces the game's original SRV contract on top of one of our replacement
// resources.
//
// This used to be a fragment spliced into ModRuntime/DX12ModRuntimeInternal.h
// at a fixed line, which meant it could only see the declarations that happened
// to precede that line. It now carries its own includes and can be read on its
// own; Core/DX12ModState.h pulls it in for existing callers.
#include "../Core/DX12CommandFlow.h"
#include "../Core/ModState/DX12LoadedResourceState.h"
#include "../Resources/Dump/DX12TextureHashUtils.h"

#include <algorithm>


class DX12DrawTextureSrvViewUtils
{
public:
	static bool CreateSrvHeap(
		ID3D12Device *device,
		ID3D12DescriptorHeap **heap)
	{
		if (!device || !heap)
			return false;
		*heap = nullptr;
		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc = {};
		srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		srvHeapDesc.NumDescriptors = 1;
		srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		HRESULT hr = device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(heap));
		return SUCCEEDED(hr) && *heap;
	}

	static UINT64 HashSrvDesc(const D3D12_SHADER_RESOURCE_VIEW_DESC &desc)
	{
		// The application need not initialize the unused bytes of the SRV union.
		// They must not create new CPU heaps for an identical physical view.
		UINT64 hash = 1469598103934665603ull;
		const auto append = [&](const auto &field) {
			const auto *bytes = reinterpret_cast<const unsigned char *>(&field);
			for (size_t i = 0; i < sizeof(field); ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ull;
		};
		append(desc.Format);
		append(desc.ViewDimension);
		append(desc.Shader4ComponentMapping);
		switch (desc.ViewDimension) {
		case D3D12_SRV_DIMENSION_TEXTURE2D: append(desc.Texture2D); break;
		case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: append(desc.Texture2DArray); break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS: break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: append(desc.Texture2DMSArray); break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE: append(desc.TextureCube); break;
		case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: append(desc.TextureCubeArray); break;
		default: return 0;
		}
		return hash ? hash : 1;
	}

	static UINT ClampMipLevels(UINT requested, UINT mostDetailedMip, UINT mipLevels)
	{
		if (!mipLevels || mostDetailedMip >= mipLevels)
			return 1;
		const UINT available = mipLevels - mostDetailedMip;
		if (!requested || requested == UINT_MAX)
			return available;
		return (std::min)(requested, available);
	}

	static D3D12_SHADER_RESOURCE_VIEW_DESC BuildFallbackTexture2DSrvDesc(
		DX12LoadedResource *resource,
		DXGI_FORMAT format)
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = resource ? resource->drawSrvMipLevels : 1;
		srvDesc.Texture2D.PlaneSlice = 0;
		srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
		return srvDesc;
	}

	static DXGI_FORMAT InferViewFormatFromDescriptor(
		const DX12DescriptorSummary &descriptor)
	{
		const DXGI_FORMAT viewFormat =
			static_cast<DXGI_FORMAT>(descriptor.viewFormat);
		if (viewFormat != DXGI_FORMAT_UNKNOWN)
			return viewFormat;
		if (descriptor.hasResourceDesc &&
		    descriptor.resourceDesc.Format != DXGI_FORMAT_UNKNOWN)
			return descriptor.resourceDesc.Format;
		return DXGI_FORMAT_UNKNOWN;
	}

	// File textures and captured texture resources are 2D. Use the union member
	// selected by the shader view: FirstArraySlice occupies the same offset as
	// PlaneSlice in a plain Texture2D view.
	static bool BuildViewContractSrvDesc(DX12LoadedResource *resource, const DX12DescriptorSummary &original,
		D3D12_SHADER_RESOURCE_VIEW_DESC *out, bool *fallback)
	{
		if (!resource || !resource->drawSrvTextureResource || !out)
			return false;
		const auto physical = resource->drawSrvTextureResource->GetDesc();
		const auto &game = original.hasResourceDesc ? original.resourceDesc : physical;
		if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
			game.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || game.SampleDesc.Count != physical.SampleDesc.Count)
			return false;
		auto view = original.hasSrvDesc ? original.srvDesc : D3D12_SHADER_RESOURCE_VIEW_DESC{};
		if (fallback)
			*fallback = !original.hasSrvDesc;
		if (!original.hasSrvDesc) {
			const bool array = game.DepthOrArraySize > 1;
			if (game.SampleDesc.Count > 1) {
				view.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
				if (array)
					view.Texture2DMSArray.ArraySize = game.DepthOrArraySize;
			} else if (array) {
				view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
				view.Texture2DArray.ArraySize = game.DepthOrArraySize;
				view.Texture2DArray.MipLevels = game.MipLevels;
			} else {
				view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				view.Texture2D.MipLevels = game.MipLevels;
			}
		}
		const auto mips = [&](auto &range) {
			range.MostDetailedMip = (std::min)(range.MostDetailedMip, UINT(physical.MipLevels - 1));
			range.MipLevels = ClampMipLevels(range.MipLevels, range.MostDetailedMip, physical.MipLevels);
		};
		const auto slices = [&](UINT first, UINT &count) {
			if (first >= physical.DepthOrArraySize || !count)
				return false;
			count = (std::min)(count, UINT(physical.DepthOrArraySize) - first);
			return true;
		};
		switch (view.ViewDimension) {
		case D3D12_SRV_DIMENSION_TEXTURE2D:
			if (physical.DepthOrArraySize != 1 || physical.SampleDesc.Count != 1)
				return false;
			mips(view.Texture2D);
			view.Texture2D.PlaneSlice = 0;
			break;
		case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
			if (physical.SampleDesc.Count != 1 || !slices(view.Texture2DArray.FirstArraySlice, view.Texture2DArray.ArraySize))
				return false;
			mips(view.Texture2DArray);
			view.Texture2DArray.PlaneSlice = 0;
			break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS:
			if (physical.DepthOrArraySize != 1 || physical.SampleDesc.Count <= 1)
				return false;
			break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
			if (physical.SampleDesc.Count <= 1 || !slices(view.Texture2DMSArray.FirstArraySlice, view.Texture2DMSArray.ArraySize))
				return false;
			break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE:
			if (physical.SampleDesc.Count != 1 || physical.DepthOrArraySize < 6 || physical.Height != physical.Width)
				return false;
			mips(view.TextureCube);
			break;
		case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
			auto &cube = view.TextureCubeArray;
			if (physical.SampleDesc.Count != 1 || physical.Height != physical.Width ||
				cube.First2DArrayFace >= physical.DepthOrArraySize)
				return false;
			cube.NumCubes = (std::min)(cube.NumCubes, (physical.DepthOrArraySize - cube.First2DArrayFace) / 6);
			if (!cube.NumCubes)
				return false;
			mips(cube);
			break;
		}
		default:
			return false;
		}
		view.Format = DX12TextureHashUtils::CompatibleReplacementSrvFormat(resource->drawSrvFormat, InferViewFormatFromDescriptor(original));
		if (view.Format == DXGI_FORMAT_UNKNOWN)
			view.Format = resource->drawSrvFormat;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		*out = view;
		return true;
	}

	static void CreateTexture2DSrv(
		ID3D12Device *device,
		DX12LoadedResource *resource,
		DXGI_FORMAT format,
		D3D12_CPU_DESCRIPTOR_HANDLE cpu)
	{
		if (!device || !resource || !resource->drawSrvTextureResource || !cpu.ptr)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = resource->drawSrvMipLevels;
		srvDesc.Texture2D.PlaneSlice = 0;
		srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
		device->CreateShaderResourceView(
			resource->drawSrvTextureResource, &srvDesc, cpu);
	}

	static void CreateSrvFromDesc(
		ID3D12Device *device,
		DX12LoadedResource *resource,
		const D3D12_SHADER_RESOURCE_VIEW_DESC &srvDesc,
		D3D12_CPU_DESCRIPTOR_HANDLE cpu)
	{
		if (!device || !resource || !resource->drawSrvTextureResource || !cpu.ptr)
			return;
		device->CreateShaderResourceView(
			resource->drawSrvTextureResource, &srvDesc, cpu);
	}

	static D3D12_CPU_DESCRIPTOR_HANDLE EnsureCompatibleSrv(
		ID3D12Device *device,
		DX12LoadedResource *resource,
		const DX12DescriptorSummary &originalDescriptor,
		DXGI_FORMAT *createdFormat)
	{
		D3D12_CPU_DESCRIPTOR_HANDLE empty = {};
		if (!device || !resource || !resource->drawSrvTextureResource)
			return empty;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		bool fallback = false;
		if (!BuildViewContractSrvDesc(resource, originalDescriptor, &srvDesc, &fallback))
			return resource->drawSrvCpu;
		if (createdFormat)
			*createdFormat = srvDesc.Format;
		if (!fallback &&
		    srvDesc.Format == resource->drawSrvFormat &&
		    srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
		    srvDesc.Shader4ComponentMapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING &&
		    srvDesc.Texture2D.MostDetailedMip == 0 &&
		    srvDesc.Texture2D.MipLevels == resource->drawSrvMipLevels &&
		    srvDesc.Texture2D.PlaneSlice == 0 &&
		    srvDesc.Texture2D.ResourceMinLODClamp == 0 &&
		    resource->drawSrvCpu.ptr)
			return resource->drawSrvCpu;
		const UINT64 key = HashSrvDesc(srvDesc);
		std::map<UINT64, D3D12_CPU_DESCRIPTOR_HANDLE>::iterator cpuIt =
			resource->drawSrvCompatibleCpus.find(key);
		if (cpuIt != resource->drawSrvCompatibleCpus.end())
			return cpuIt->second;
		ID3D12DescriptorHeap *heap = nullptr;
		if (!CreateSrvHeap(device, &heap))
			return resource->drawSrvCpu;
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
		CreateSrvFromDesc(device, resource, srvDesc, cpu);
		resource->drawSrvCompatibleHeaps[key] = heap;
		resource->drawSrvCompatibleCpus[key] = cpu;
		DX12_LOG("DX12DrawSrvReplacement",
			"stage=view_contract_srv_created,resource=%S,resourceFormat=%u,originalViewFormat=%u,srvFormat=%u,viewDimension=%u,mipStart=%u,mips=%u,componentMapping=%u,fallback=%s,cpu=0x%zx",
			resource->name.c_str(),
			static_cast<UINT>(resource->drawSrvFormat),
			originalDescriptor.viewFormat,
			static_cast<UINT>(srvDesc.Format),
			static_cast<UINT>(srvDesc.ViewDimension),
			srvDesc.Texture2D.MostDetailedMip,
			srvDesc.Texture2D.MipLevels,
			srvDesc.Shader4ComponentMapping,
			fallback ? "true" : "false",
			cpu.ptr);
		return cpu;
	}
};

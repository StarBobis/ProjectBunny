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

	// Game 2D texture overrides use the union member
	// selected by the shader view: FirstArraySlice occupies the same offset as
	// PlaneSlice in a plain Texture2D view.
	static bool BuildViewContractSrvDesc(DX12LoadedResource *resource, const DX12DescriptorSummary &original,
		D3D12_SHADER_RESOURCE_VIEW_DESC *out, bool *fallback)
	{
		if (!resource || !resource->drawSrvTextureResource || !out)
			return false;
		const auto physical = resource->drawSrvTextureResource->GetDesc();
		const auto &game = original.hasResourceDesc ? original.resourceDesc : physical;
		const bool validDim =
			physical.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
			physical.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
			physical.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		if (!validDim || game.Dimension != physical.Dimension || game.SampleDesc.Count != physical.SampleDesc.Count)
			return false;
		auto view = original.hasSrvDesc ? original.srvDesc : D3D12_SHADER_RESOURCE_VIEW_DESC{};
		if (fallback)
			*fallback = !original.hasSrvDesc;
		if (!original.hasSrvDesc) {
			if (physical.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
				if (game.DepthOrArraySize > 1) {
					view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
					view.Texture1DArray.ArraySize = game.DepthOrArraySize;
					view.Texture1DArray.MipLevels = game.MipLevels;
				} else {
					view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
					view.Texture1D.MipLevels = game.MipLevels;
				}
			} else if (physical.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
				view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
				view.Texture3D.MipLevels = game.MipLevels;
			} else {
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
		case D3D12_SRV_DIMENSION_TEXTURE1D:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || physical.DepthOrArraySize != 1)
				return false;
			mips(view.Texture1D);
			break;
		case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
				!slices(view.Texture1DArray.FirstArraySlice, view.Texture1DArray.ArraySize))
				return false;
			mips(view.Texture1DArray);
			break;
		case D3D12_SRV_DIMENSION_TEXTURE3D:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
				return false;
			mips(view.Texture3D);
			break;
		case D3D12_SRV_DIMENSION_TEXTURE2D:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				physical.DepthOrArraySize != 1 || physical.SampleDesc.Count != 1)
				return false;
			mips(view.Texture2D);
			view.Texture2D.PlaneSlice = 0;
			break;
		case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				physical.SampleDesc.Count != 1 || !slices(view.Texture2DArray.FirstArraySlice, view.Texture2DArray.ArraySize))
				return false;
			mips(view.Texture2DArray);
			view.Texture2DArray.PlaneSlice = 0;
			break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				physical.DepthOrArraySize != 1 || physical.SampleDesc.Count <= 1)
				return false;
			break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				physical.SampleDesc.Count <= 1 || !slices(view.Texture2DMSArray.FirstArraySlice, view.Texture2DMSArray.ArraySize))
				return false;
			break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE:
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				physical.SampleDesc.Count != 1 || physical.DepthOrArraySize < 6 || physical.Height != physical.Width)
				return false;
			mips(view.TextureCube);
			break;
		case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
			auto &cube = view.TextureCubeArray;
			if (physical.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				physical.SampleDesc.Count != 1 || physical.Height != physical.Width ||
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
		// File textures have a typed allocation selected by the loader. Preserve
		// its transfer function when borrowing the game's slice and mip range.
		view.Format = resource->capturedTexture.allocation ?
			DX12TextureHashUtils::CompatibleReplacementSrvFormat(resource->drawSrvFormat, InferViewFormatFromDescriptor(original)) :
			resource->drawSrvFormat;
		if (view.Format == DXGI_FORMAT_UNKNOWN)
			view.Format = resource->drawSrvFormat;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		*out = view;
		return true;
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

};

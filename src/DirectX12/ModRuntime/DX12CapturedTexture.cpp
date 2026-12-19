#include "DX12CapturedTexture.h"

D3D12_SRV_DIMENSION DX12DefaultTextureViewDimension(const D3D12_RESOURCE_DESC &resource)
{
	const bool array = resource.DepthOrArraySize > 1;
	switch (resource.Dimension) {
	case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return array ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
	case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
		if (resource.SampleDesc.Count > 1)
			return array ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
		return array ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
	case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return D3D12_SRV_DIMENSION_TEXTURE3D;
	default: return D3D12_SRV_DIMENSION_UNKNOWN;
	}
}

D3D12_SHADER_RESOURCE_VIEW_DESC DX12DefaultTextureSrv(const D3D12_RESOURCE_DESC &resource)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.ViewDimension = DX12DefaultTextureViewDimension(resource);
	view.Format = resource.Format;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	switch (view.ViewDimension) {
	case D3D12_SRV_DIMENSION_TEXTURE1D: view.Texture1D.MipLevels = resource.MipLevels; break;
	case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: view.Texture1DArray = {0, resource.MipLevels, 0, resource.DepthOrArraySize}; break;
	case D3D12_SRV_DIMENSION_TEXTURE2D: view.Texture2D.MipLevels = resource.MipLevels; break;
	case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: view.Texture2DArray = {0, resource.MipLevels, 0, resource.DepthOrArraySize}; break;
	case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: view.Texture2DMSArray.ArraySize = resource.DepthOrArraySize; break;
	case D3D12_SRV_DIMENSION_TEXTURE3D: view.Texture3D.MipLevels = resource.MipLevels; break;
	default: break;
	}
	return view;
}

bool DX12CapturedTextureRange::Set(const D3D12_RESOURCE_DESC &resource, const D3D12_SHADER_RESOURCE_VIEW_DESC &view,
	UINT64 gameAllocation)
{
	const UINT slices = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : resource.DepthOrArraySize;
	UINT mip = 0, mips = 1, slice = 0, count = 1;
	UINT plane = view.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || view.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ? 1 : 0;
	const auto mipRange = [&](const auto &v) { mip = v.MostDetailedMip; mips = v.MipLevels; };
	const auto arrayRange = [&](const auto &v) { slice = v.FirstArraySlice; count = v.ArraySize; };
	switch (view.ViewDimension) {
	case D3D12_SRV_DIMENSION_TEXTURE1D: mipRange(view.Texture1D); break;
	case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: mipRange(view.Texture1DArray); arrayRange(view.Texture1DArray); break;
	case D3D12_SRV_DIMENSION_TEXTURE2D: mipRange(view.Texture2D); plane = view.Texture2D.PlaneSlice; break;
	case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
		mipRange(view.Texture2DArray); arrayRange(view.Texture2DArray); plane = view.Texture2DArray.PlaneSlice; break;
	case D3D12_SRV_DIMENSION_TEXTURE2DMS: break;
	case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: arrayRange(view.Texture2DMSArray); break;
	case D3D12_SRV_DIMENSION_TEXTURE3D: mipRange(view.Texture3D); break;
	case D3D12_SRV_DIMENSION_TEXTURECUBE: mipRange(view.TextureCube); count = 6; break;
	case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
		mipRange(view.TextureCubeArray);
		slice = view.TextureCubeArray.First2DArrayFace;
		if (slice >= slices)
			return false;
		count = view.TextureCubeArray.NumCubes == UINT_MAX ? (slices - slice) / 6 : view.TextureCubeArray.NumCubes;
		if (count > (slices - slice) / 6)
			return false;
		count *= 6;
		break;
	default: return false;
	}
	if (mip >= resource.MipLevels || slice >= slices)
		return false;
	if (mips == UINT_MAX) mips = resource.MipLevels - mip;
	if (count == UINT_MAX) count = slices - slice;
	if (!mips || !count || mips > resource.MipLevels - mip || count > slices - slice)
		return false;
	*this = {gameAllocation, mips, count, mip + (slice + plane * slices) * resource.MipLevels, resource.MipLevels};
	return true;
}

bool DX12CapturedTextureRange::OverlapsUav(const D3D12_RESOURCE_DESC &resource,
	const D3D12_UNORDERED_ACCESS_VIEW_DESC *view) const
{
	const UINT slices = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : resource.DepthOrArraySize;
	UINT mip = 0, firstSlice = 0, count = slices, plane = 0;
	if (view) {
		switch (view->ViewDimension) {
		case D3D12_UAV_DIMENSION_TEXTURE1D:
			mip = view->Texture1D.MipSlice;
			count = 1;
			break;
		case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
			mip = view->Texture1DArray.MipSlice;
			firstSlice = view->Texture1DArray.FirstArraySlice;
			count = view->Texture1DArray.ArraySize;
			break;
		case D3D12_UAV_DIMENSION_TEXTURE2D:
			mip = view->Texture2D.MipSlice;
			count = 1;
			plane = view->Texture2D.PlaneSlice;
			break;
		case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
			mip = view->Texture2DArray.MipSlice;
			plane = view->Texture2DArray.PlaneSlice;
			firstSlice = view->Texture2DArray.FirstArraySlice;
			count = view->Texture2DArray.ArraySize;
			break;
		case D3D12_UAV_DIMENSION_TEXTURE3D: mip = view->Texture3D.MipSlice; break;
		default: return true;
		}
	}
	if (!sliceStride || firstSlice >= slices)
		return true;
	count = (std::min)(count, slices - firstSlice);
	const UINT firstMip = firstSubresource % sliceStride;
	const UINT readFirstSlice = firstSubresource / sliceStride;
	const UINT writeFirstSlice = plane * slices + firstSlice;
	return mip >= firstMip && mip - firstMip < mipCount &&
		readFirstSlice < writeFirstSlice + count && writeFirstSlice < readFirstSlice + sliceCount;
}

bool DX12CapturedTextureReads::Add(const DX12TextureTransitions &observed, ID3D12Resource *resource,
	const DX12CapturedTextureRange &range, D3D12_COMMAND_LIST_TYPE type,
	std::optional<D3D12_RESOURCE_STATES> fallbackState)
{
	constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	constexpr UINT computeStates = read | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_SOURCE |
		D3D12_RESOURCE_STATE_COPY_DEST;
	for (UINT slice = 0; slice < range.sliceCount; ++slice) {
		for (UINT mip = 0; mip < range.mipCount; ++mip) {
			const UINT sub = range.firstSubresource + slice * range.sliceStride + mip;
			D3D12_RESOURCE_STATES state;
			if (!observed.Find(range.allocation, sub, state)) {
				if (!fallbackState)
					return false;
				state = *fallbackState;
			}
			if ((state & read) || state == D3D12_RESOURCE_STATE_COMMON)
				continue;
			if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE && (UINT(state) & ~computeStates))
				return false;
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Transition = {resource, sub, state, read};
			transitions.try_emplace({range.allocation, sub}, barrier);
		}
	}
	return range.allocation && range.mipCount && range.sliceCount;
}

void DX12CapturedTextureReads::Append(std::vector<D3D12_RESOURCE_BARRIER> &before, std::vector<D3D12_RESOURCE_BARRIER> &after) const
{
	for (auto &[key, transition] : transitions) {
		before.push_back(transition);
		auto &restore = after.emplace_back(transition);
		std::swap(restore.Transition.StateBefore, restore.Transition.StateAfter);
	}
}

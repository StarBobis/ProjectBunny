#include "DX12DdsLayout.h"
#include <bit>
#include <cassert>
#include <wincodec.h>
#include <wrl/client.h>
#include "DirectXTK/Src/LoaderHelpers.h"

namespace {
using namespace DirectX;

bool ReadDimensions(const DDS_HEADER &header, DX12DdsTextureInfo &info)
{
	info.width = header.width;
	info.height = header.height;
	info.mipLevels = (std::max)(1u, header.mipMapCount);
	const bool volume = (header.flags & DDS_HEADER_FLAGS_VOLUME) != 0;
	if ((header.ddspf.flags & DDS_FOURCC) && header.ddspf.fourCC == MAKEFOURCC('D','X','1','0')) {
		// LoadTextureDataFromMemory has checked the size of the extension.
		const auto &ext = *reinterpret_cast<const DDS_HEADER_DXT10 *>(&header + 1);
		info.dimension = static_cast<D3D12_RESOURCE_DIMENSION>(ext.resourceDimension);
		info.format = ext.dxgiFormat;
		info.arraySize = ext.arraySize;
		info.cube = (ext.miscFlag & DDS_RESOURCE_MISC_TEXTURECUBE) != 0;
	} else {
		info.format = LoaderHelpers::GetDXGIFormat(header.ddspf);
		// Some legacy 8-bit files omit the channel mask.
		if (info.format == DXGI_FORMAT_UNKNOWN && header.ddspf.RGBBitCount == 8) {
			if (header.ddspf.flags & DDS_LUMINANCE)
				info.format = DXGI_FORMAT_R8_UNORM;
			else if (header.ddspf.flags & DDS_ALPHA)
				info.format = DXGI_FORMAT_A8_UNORM;
		}
		info.cube = (header.caps2 & DDS_CUBEMAP) != 0;
		if (info.cube && (header.caps2 & DDS_CUBEMAP_ALLFACES) != DDS_CUBEMAP_ALLFACES)
			return false;
		if (volume)
			info.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	}
	if (info.cube) {
		if (info.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || info.width != info.height ||
			info.arraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION / 6)
			return false;
		info.arraySize *= 6;
	}
	switch (info.dimension) {
	case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
		if ((header.flags & DDS_HEIGHT) && info.height != 1)
			return false;
		info.height = 1;
		if (info.width > D3D12_REQ_TEXTURE1D_U_DIMENSION || info.arraySize > D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION)
			return false;
		break;
	case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
		if (info.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || info.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
			info.arraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION || header.depth > 1)
			return false;
		break;
	case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
		info.depth = header.depth;
		if (!volume || info.arraySize != 1 ||
			(std::max)({info.width, info.height, info.depth}) > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION)
			return false;
		break;
	default:
		return false;
	}
	return info.width && info.height && info.depth && info.arraySize &&
		info.mipLevels <= static_cast<UINT>(std::bit_width((std::max)({info.width, info.height, info.depth})));
}
}

bool DX12DdsTextureInfo::Parse(const std::vector<unsigned char> &bytes, std::string &reason)
{
	using namespace DirectX;
	*this = {};
	UINT32 magic = 0;
	if (bytes.size() >= sizeof(magic))
		memcpy(&magic, bytes.data(), sizeof(magic));
	if (magic != DDS_MAGIC) {
		reason = "not_dds";
		return false;
	}
	const DDS_HEADER *header = nullptr;
	const uint8_t *pixels = nullptr;
	size_t remaining = 0;
	if (FAILED(LoaderHelpers::LoadTextureDataFromMemory(bytes.data(), bytes.size(), &header, &pixels, &remaining)) ||
		!ReadDimensions(*header, *this)) {
		reason = "invalid_dds_layout";
		return false;
	}
	format = LoaderHelpers::EnsureNotTypeless(format);
	size_t offset = static_cast<size_t>(pixels - bytes.data());
	subresources.reserve(size_t(arraySize) * mipLevels);
	for (UINT item = 0; item < arraySize; ++item) {
		for (UINT mip = 0; mip < mipLevels; ++mip) {
			size_t sliceBytes = 0, rowBytes = 0, rows = 0;
			const UINT slices = (std::max)(1u, depth >> mip);
			if (FAILED(LoaderHelpers::GetSurfaceInfo((std::max)(1u, width >> mip), (std::max)(1u, height >> mip),
				format, &sliceBytes, &rowBytes, &rows)) || !sliceBytes || !rowBytes || !rows) {
				reason = "unsupported_format";
				return false;
			}
			if (sliceBytes > remaining / slices) {
				reason = "truncated_data";
				return false;
			}
			subresources.push_back({rowBytes, rows, offset, slices});
			offset += sliceBytes * slices;
			remaining -= sliceBytes * slices;
		}
	}
	return true;
}

void DX12DdsTextureInfo::SetSrgb(bool srgb)
{
	format = srgb ? DirectX::LoaderHelpers::MakeSRGB(format) : DirectX::LoaderHelpers::MakeLinear(format);
}

D3D12_SHADER_RESOURCE_VIEW_DESC DX12DdsTextureInfo::View() const
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = format;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	if (cube && arraySize > 6) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
		view.TextureCubeArray = {0, mipLevels, 0, arraySize / 6};
	} else if (cube) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		view.TextureCube.MipLevels = mipLevels;
	} else if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
		view.Texture3D.MipLevels = mipLevels;
	} else if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && arraySize > 1) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
		view.Texture1DArray = {0, mipLevels, 0, arraySize};
	} else if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
		view.Texture1D.MipLevels = mipLevels;
	} else if (arraySize > 1) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		view.Texture2DArray = {0, mipLevels, 0, arraySize};
	} else {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = mipLevels;
	}
	return view;
}

#pragma once

// Deduped dump file naming helpers.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include <d3d11.h>

class DX12ResourceDumpDedupedNamingUtils
{
public:
	static const wchar_t *ExtensionForTask(const DumpTask &task)
	{
		return task.isTexture ? L"dds" : L"buf";
	}

	static DXGI_FORMAT TextureFormatForTask(const DumpTask &task)
	{
		if (task.needsMsaaResolve && task.resolveFormat != DXGI_FORMAT_UNKNOWN)
			return task.resolveFormat;
		UINT viewFormat = 0;
		if (task.sourceKind == DumpTaskSource::Output &&
				task.outputBinding.hasDescriptor &&
				task.outputBinding.descriptor.viewFormat) {
			viewFormat = task.outputBinding.descriptor.viewFormat;
		} else if (task.binding.hasDescriptor && task.binding.descriptor.viewFormat) {
			viewFormat = task.binding.descriptor.viewFormat;
		}
		return viewFormat ? static_cast<DXGI_FORMAT>(viewFormat) : task.desc.Format;
	}

	static bool HasMultipleSurfaces(const DumpTask &task)
	{
		if (task.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
			return task.desc.MipLevels > 1;
		return task.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
			(task.desc.MipLevels > 1 || task.desc.DepthOrArraySize > 1);
	}

	static bool IsCube(const DumpTask &task)
	{
		const auto &descriptor = task.binding.descriptor;
		return task.sourceKind != DumpTaskSource::Output && descriptor.hasSrvDesc &&
			(descriptor.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
			 descriptor.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) &&
			task.desc.Width == task.desc.Height && task.desc.DepthOrArraySize % 6 == 0;
	}

	static const wchar_t *TextureFormatName(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_UNKNOWN: return L"DXGI_FORMAT_UNKNOWN";
		case DXGI_FORMAT_R32G32B32A32_TYPELESS: return L"DXGI_FORMAT_R32G32B32A32_TYPELESS";
		case DXGI_FORMAT_R32G32B32A32_FLOAT: return L"DXGI_FORMAT_R32G32B32A32_FLOAT";
		case DXGI_FORMAT_R32G32B32A32_UINT: return L"DXGI_FORMAT_R32G32B32A32_UINT";
		case DXGI_FORMAT_R32G32B32A32_SINT: return L"DXGI_FORMAT_R32G32B32A32_SINT";
		case DXGI_FORMAT_R32G32B32_TYPELESS: return L"DXGI_FORMAT_R32G32B32_TYPELESS";
		case DXGI_FORMAT_R32G32B32_FLOAT: return L"DXGI_FORMAT_R32G32B32_FLOAT";
		case DXGI_FORMAT_R32G32B32_UINT: return L"DXGI_FORMAT_R32G32B32_UINT";
		case DXGI_FORMAT_R32G32B32_SINT: return L"DXGI_FORMAT_R32G32B32_SINT";
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return L"DXGI_FORMAT_R16G16B16A16_TYPELESS";
		case DXGI_FORMAT_R16G16B16A16_FLOAT: return L"DXGI_FORMAT_R16G16B16A16_FLOAT";
		case DXGI_FORMAT_R16G16B16A16_UNORM: return L"DXGI_FORMAT_R16G16B16A16_UNORM";
		case DXGI_FORMAT_R16G16B16A16_UINT: return L"DXGI_FORMAT_R16G16B16A16_UINT";
		case DXGI_FORMAT_R16G16B16A16_SNORM: return L"DXGI_FORMAT_R16G16B16A16_SNORM";
		case DXGI_FORMAT_R16G16B16A16_SINT: return L"DXGI_FORMAT_R16G16B16A16_SINT";
		case DXGI_FORMAT_R32G32_TYPELESS: return L"DXGI_FORMAT_R32G32_TYPELESS";
		case DXGI_FORMAT_R32G32_FLOAT: return L"DXGI_FORMAT_R32G32_FLOAT";
		case DXGI_FORMAT_R32G32_UINT: return L"DXGI_FORMAT_R32G32_UINT";
		case DXGI_FORMAT_R32G32_SINT: return L"DXGI_FORMAT_R32G32_SINT";
		case DXGI_FORMAT_R32G8X24_TYPELESS: return L"DXGI_FORMAT_R32G8X24_TYPELESS";
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return L"DXGI_FORMAT_D32_FLOAT_S8X24_UINT";
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return L"DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS";
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: return L"DXGI_FORMAT_X32_TYPELESS_G8X24_UINT";
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return L"DXGI_FORMAT_R10G10B10A2_TYPELESS";
		case DXGI_FORMAT_R10G10B10A2_UNORM: return L"DXGI_FORMAT_R10G10B10A2_UNORM";
		case DXGI_FORMAT_R10G10B10A2_UINT: return L"DXGI_FORMAT_R10G10B10A2_UINT";
		case DXGI_FORMAT_R11G11B10_FLOAT: return L"DXGI_FORMAT_R11G11B10_FLOAT";
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: return L"DXGI_FORMAT_R8G8B8A8_TYPELESS";
		case DXGI_FORMAT_R8G8B8A8_UNORM: return L"DXGI_FORMAT_R8G8B8A8_UNORM";
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return L"DXGI_FORMAT_R8G8B8A8_UNORM_SRGB";
		case DXGI_FORMAT_R8G8B8A8_UINT: return L"DXGI_FORMAT_R8G8B8A8_UINT";
		case DXGI_FORMAT_R8G8B8A8_SNORM: return L"DXGI_FORMAT_R8G8B8A8_SNORM";
		case DXGI_FORMAT_R8G8B8A8_SINT: return L"DXGI_FORMAT_R8G8B8A8_SINT";
		case DXGI_FORMAT_R16G16_TYPELESS: return L"DXGI_FORMAT_R16G16_TYPELESS";
		case DXGI_FORMAT_R16G16_FLOAT: return L"DXGI_FORMAT_R16G16_FLOAT";
		case DXGI_FORMAT_R16G16_UNORM: return L"DXGI_FORMAT_R16G16_UNORM";
		case DXGI_FORMAT_R16G16_UINT: return L"DXGI_FORMAT_R16G16_UINT";
		case DXGI_FORMAT_R16G16_SNORM: return L"DXGI_FORMAT_R16G16_SNORM";
		case DXGI_FORMAT_R16G16_SINT: return L"DXGI_FORMAT_R16G16_SINT";
		case DXGI_FORMAT_R32_TYPELESS: return L"DXGI_FORMAT_R32_TYPELESS";
		case DXGI_FORMAT_D32_FLOAT: return L"DXGI_FORMAT_D32_FLOAT";
		case DXGI_FORMAT_R32_FLOAT: return L"DXGI_FORMAT_R32_FLOAT";
		case DXGI_FORMAT_R32_UINT: return L"DXGI_FORMAT_R32_UINT";
		case DXGI_FORMAT_R32_SINT: return L"DXGI_FORMAT_R32_SINT";
		case DXGI_FORMAT_R24G8_TYPELESS: return L"DXGI_FORMAT_R24G8_TYPELESS";
		case DXGI_FORMAT_D24_UNORM_S8_UINT: return L"DXGI_FORMAT_D24_UNORM_S8_UINT";
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return L"DXGI_FORMAT_R24_UNORM_X8_TYPELESS";
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT: return L"DXGI_FORMAT_X24_TYPELESS_G8_UINT";
		case DXGI_FORMAT_R8G8_TYPELESS: return L"DXGI_FORMAT_R8G8_TYPELESS";
		case DXGI_FORMAT_R8G8_UNORM: return L"DXGI_FORMAT_R8G8_UNORM";
		case DXGI_FORMAT_R8G8_UINT: return L"DXGI_FORMAT_R8G8_UINT";
		case DXGI_FORMAT_R8G8_SNORM: return L"DXGI_FORMAT_R8G8_SNORM";
		case DXGI_FORMAT_R8G8_SINT: return L"DXGI_FORMAT_R8G8_SINT";
		case DXGI_FORMAT_R16_TYPELESS: return L"DXGI_FORMAT_R16_TYPELESS";
		case DXGI_FORMAT_R16_FLOAT: return L"DXGI_FORMAT_R16_FLOAT";
		case DXGI_FORMAT_D16_UNORM: return L"DXGI_FORMAT_D16_UNORM";
		case DXGI_FORMAT_R16_UNORM: return L"DXGI_FORMAT_R16_UNORM";
		case DXGI_FORMAT_R16_UINT: return L"DXGI_FORMAT_R16_UINT";
		case DXGI_FORMAT_R16_SNORM: return L"DXGI_FORMAT_R16_SNORM";
		case DXGI_FORMAT_R16_SINT: return L"DXGI_FORMAT_R16_SINT";
		case DXGI_FORMAT_R8_TYPELESS: return L"DXGI_FORMAT_R8_TYPELESS";
		case DXGI_FORMAT_R8_UNORM: return L"DXGI_FORMAT_R8_UNORM";
		case DXGI_FORMAT_R8_UINT: return L"DXGI_FORMAT_R8_UINT";
		case DXGI_FORMAT_R8_SNORM: return L"DXGI_FORMAT_R8_SNORM";
		case DXGI_FORMAT_R8_SINT: return L"DXGI_FORMAT_R8_SINT";
		case DXGI_FORMAT_A8_UNORM: return L"DXGI_FORMAT_A8_UNORM";
		case DXGI_FORMAT_R1_UNORM: return L"DXGI_FORMAT_R1_UNORM";
		case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return L"DXGI_FORMAT_R9G9B9E5_SHAREDEXP";
		case DXGI_FORMAT_R8G8_B8G8_UNORM: return L"DXGI_FORMAT_R8G8_B8G8_UNORM";
		case DXGI_FORMAT_G8R8_G8B8_UNORM: return L"DXGI_FORMAT_G8R8_G8B8_UNORM";
		case DXGI_FORMAT_BC1_TYPELESS: return L"DXGI_FORMAT_BC1_TYPELESS";
		case DXGI_FORMAT_BC1_UNORM: return L"DXGI_FORMAT_BC1_UNORM";
		case DXGI_FORMAT_BC1_UNORM_SRGB: return L"DXGI_FORMAT_BC1_UNORM_SRGB";
		case DXGI_FORMAT_BC2_TYPELESS: return L"DXGI_FORMAT_BC2_TYPELESS";
		case DXGI_FORMAT_BC2_UNORM: return L"DXGI_FORMAT_BC2_UNORM";
		case DXGI_FORMAT_BC2_UNORM_SRGB: return L"DXGI_FORMAT_BC2_UNORM_SRGB";
		case DXGI_FORMAT_BC3_TYPELESS: return L"DXGI_FORMAT_BC3_TYPELESS";
		case DXGI_FORMAT_BC3_UNORM: return L"DXGI_FORMAT_BC3_UNORM";
		case DXGI_FORMAT_BC3_UNORM_SRGB: return L"DXGI_FORMAT_BC3_UNORM_SRGB";
		case DXGI_FORMAT_BC4_TYPELESS: return L"DXGI_FORMAT_BC4_TYPELESS";
		case DXGI_FORMAT_BC4_UNORM: return L"DXGI_FORMAT_BC4_UNORM";
		case DXGI_FORMAT_BC4_SNORM: return L"DXGI_FORMAT_BC4_SNORM";
		case DXGI_FORMAT_BC5_TYPELESS: return L"DXGI_FORMAT_BC5_TYPELESS";
		case DXGI_FORMAT_BC5_UNORM: return L"DXGI_FORMAT_BC5_UNORM";
		case DXGI_FORMAT_BC5_SNORM: return L"DXGI_FORMAT_BC5_SNORM";
		case DXGI_FORMAT_B5G6R5_UNORM: return L"DXGI_FORMAT_B5G6R5_UNORM";
		case DXGI_FORMAT_B5G5R5A1_UNORM: return L"DXGI_FORMAT_B5G5R5A1_UNORM";
		case DXGI_FORMAT_B8G8R8A8_UNORM: return L"DXGI_FORMAT_B8G8R8A8_UNORM";
		case DXGI_FORMAT_B8G8R8X8_UNORM: return L"DXGI_FORMAT_B8G8R8X8_UNORM";
		case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM: return L"DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM";
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: return L"DXGI_FORMAT_B8G8R8A8_TYPELESS";
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return L"DXGI_FORMAT_B8G8R8A8_UNORM_SRGB";
		case DXGI_FORMAT_B8G8R8X8_TYPELESS: return L"DXGI_FORMAT_B8G8R8X8_TYPELESS";
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return L"DXGI_FORMAT_B8G8R8X8_UNORM_SRGB";
		case DXGI_FORMAT_BC6H_TYPELESS: return L"DXGI_FORMAT_BC6H_TYPELESS";
		case DXGI_FORMAT_BC6H_UF16: return L"DXGI_FORMAT_BC6H_UF16";
		case DXGI_FORMAT_BC6H_SF16: return L"DXGI_FORMAT_BC6H_SF16";
		case DXGI_FORMAT_BC7_TYPELESS: return L"DXGI_FORMAT_BC7_TYPELESS";
		case DXGI_FORMAT_BC7_UNORM: return L"DXGI_FORMAT_BC7_UNORM";
		case DXGI_FORMAT_BC7_UNORM_SRGB: return L"DXGI_FORMAT_BC7_UNORM_SRGB";
		case DXGI_FORMAT_AYUV: return L"DXGI_FORMAT_AYUV";
		case DXGI_FORMAT_Y410: return L"DXGI_FORMAT_Y410";
		case DXGI_FORMAT_Y416: return L"DXGI_FORMAT_Y416";
		case DXGI_FORMAT_NV12: return L"DXGI_FORMAT_NV12";
		case DXGI_FORMAT_P010: return L"DXGI_FORMAT_P010";
		case DXGI_FORMAT_P016: return L"DXGI_FORMAT_P016";
		case DXGI_FORMAT_420_OPAQUE: return L"DXGI_FORMAT_420_OPAQUE";
		case DXGI_FORMAT_YUY2: return L"DXGI_FORMAT_YUY2";
		case DXGI_FORMAT_Y210: return L"DXGI_FORMAT_Y210";
		case DXGI_FORMAT_Y216: return L"DXGI_FORMAT_Y216";
		case DXGI_FORMAT_NV11: return L"DXGI_FORMAT_NV11";
		case DXGI_FORMAT_AI44: return L"DXGI_FORMAT_AI44";
		case DXGI_FORMAT_IA44: return L"DXGI_FORMAT_IA44";
		case DXGI_FORMAT_P8: return L"DXGI_FORMAT_P8";
		case DXGI_FORMAT_A8P8: return L"DXGI_FORMAT_A8P8";
		case DXGI_FORMAT_B4G4R4A4_UNORM: return L"DXGI_FORMAT_B4G4R4A4_UNORM";
		default:
			return nullptr;
		}
	}

	static void BuildTextureFormatName(DXGI_FORMAT format, wchar_t *name, size_t nameCount)
	{
		if (!name || nameCount == 0)
			return;
		const wchar_t *formatName = TextureFormatName(format);
		if (formatName)
			wcsncpy_s(name, nameCount, formatName, _TRUNCATE);
		else
			swprintf_s(name, nameCount, L"DXGI_FORMAT_%u", static_cast<UINT>(format));
	}

	static void BuildDedupedFileName(
		const DumpTask &task, uint32_t huntHash, uint32_t fileHash,
		wchar_t *fileName, size_t fileNameCount)
	{
		if (!fileName || fileNameCount == 0)
			return;
		fileName[0] = L'\0';

		const wchar_t *extension = ExtensionForTask(task);
		if (task.isTexture) {
			wchar_t formatName[96];
			BuildTextureFormatName(TextureFormatForTask(task), formatName, ARRAYSIZE(formatName));
			const wchar_t *surfaces = !HasMultipleSurfaces(task) ? L"" :
				!task.dumpMipmaps ? L"-top" : IsCube(task) ? L"-cube" : L"-full";
			swprintf_s(fileName, fileNameCount, L"%08x_%08x-%s%s.%s",
				static_cast<UINT>(huntHash),
				static_cast<UINT>(fileHash),
				formatName, surfaces,
				extension);
			return;
		}
		swprintf_s(fileName, fileNameCount, L"%08x.%s", static_cast<UINT>(fileHash), extension);
	}
};



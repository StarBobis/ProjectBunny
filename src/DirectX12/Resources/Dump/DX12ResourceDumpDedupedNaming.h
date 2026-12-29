#pragma once

// Deduped dump file naming helpers.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include "DxgiFormatInfo.h"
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

	static void BuildTextureFormatName(DXGI_FORMAT format, wchar_t *name, size_t nameCount)
	{
		migoto::WriteWideDxgiFormatName(format, name, nameCount);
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



#pragma once

// Dump output file writer.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include <d3d11.h>
#include <array>
#include <cstddef>
#include <cstring>
#include "../../Core/CommandState/DX12AnalysisBufferFormats.h"

class DX12ResourceDumpFileWriter
{
public:

static bool IsBlockCompressedFormat(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_BC1_TYPELESS:
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC2_TYPELESS:
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_TYPELESS:
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC4_TYPELESS:
	case DXGI_FORMAT_BC4_UNORM:
	case DXGI_FORMAT_BC4_SNORM:
	case DXGI_FORMAT_BC5_TYPELESS:
	case DXGI_FORMAT_BC5_UNORM:
	case DXGI_FORMAT_BC5_SNORM:
	case DXGI_FORMAT_BC6H_TYPELESS:
	case DXGI_FORMAT_BC6H_UF16:
	case DXGI_FORMAT_BC6H_SF16:
	case DXGI_FORMAT_BC7_TYPELESS:
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
		return true;
	default:
		return false;
	}
}

static uint32_t BitsPerPixel(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R32G32B32A32_TYPELESS:
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32A32_SINT:
		return 128;
	case DXGI_FORMAT_R32G32B32_TYPELESS:
	case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_R32G32B32_UINT:
	case DXGI_FORMAT_R32G32B32_SINT:
		return 96;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R16G16B16A16_SNORM:
	case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R32G32_TYPELESS:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R32G32_SINT:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
	case DXGI_FORMAT_Y416:
	case DXGI_FORMAT_Y210:
	case DXGI_FORMAT_Y216:
		return 64;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
	case DXGI_FORMAT_R10G10B10A2_UNORM:
	case DXGI_FORMAT_R10G10B10A2_UINT:
	case DXGI_FORMAT_R11G11B10_FLOAT:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_R16G16_TYPELESS:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_R16G16_UINT:
	case DXGI_FORMAT_R16G16_SNORM:
	case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R32_UINT:
	case DXGI_FORMAT_R32_SINT:
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
	case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
	case DXGI_FORMAT_R8G8_B8G8_UNORM:
	case DXGI_FORMAT_G8R8_G8B8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
	case DXGI_FORMAT_AYUV:
	case DXGI_FORMAT_Y410:
	case DXGI_FORMAT_YUY2:
		return 32;
	case DXGI_FORMAT_P010:
	case DXGI_FORMAT_P016:
		return 24;
	case DXGI_FORMAT_R8G8_TYPELESS:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8G8_UINT:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R8G8_SINT:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
	case DXGI_FORMAT_R16_UINT:
	case DXGI_FORMAT_R16_SNORM:
	case DXGI_FORMAT_R16_SINT:
	case DXGI_FORMAT_B5G6R5_UNORM:
	case DXGI_FORMAT_B5G5R5A1_UNORM:
	case DXGI_FORMAT_B4G4R4A4_UNORM:
		return 16;
	case DXGI_FORMAT_NV12:
	case DXGI_FORMAT_420_OPAQUE:
	case DXGI_FORMAT_NV11:
		return 12;
	case DXGI_FORMAT_R8_TYPELESS:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R8_UINT:
	case DXGI_FORMAT_R8_SNORM:
	case DXGI_FORMAT_R8_SINT:
	case DXGI_FORMAT_A8_UNORM:
	case DXGI_FORMAT_AI44:
	case DXGI_FORMAT_IA44:
	case DXGI_FORMAT_P8:
		return 8;
	case DXGI_FORMAT_R1_UNORM:
		return 1;
	case DXGI_FORMAT_BC1_TYPELESS:
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC4_TYPELESS:
	case DXGI_FORMAT_BC4_UNORM:
	case DXGI_FORMAT_BC4_SNORM:
		return 4;
	case DXGI_FORMAT_BC2_TYPELESS:
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_TYPELESS:
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC5_TYPELESS:
	case DXGI_FORMAT_BC5_UNORM:
	case DXGI_FORMAT_BC5_SNORM:
	case DXGI_FORMAT_BC6H_TYPELESS:
	case DXGI_FORMAT_BC6H_UF16:
	case DXGI_FORMAT_BC6H_SF16:
	case DXGI_FORMAT_BC7_TYPELESS:
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
		return 8;
	default:
		return 0;
	}
}

static bool WriteTextureDDSFile(FILE *file, const DumpTask &task, const void *mappedData)
{
	return DX12ResourceDumpDdsUtils::WriteTexture2DFile(file, task, mappedData);
}

static bool WriteBufferFileData(FILE *file, const DumpTask &task, const void *mappedData)
{
	if (!file || !mappedData)
		return false;
	const uint8_t *src = static_cast<const uint8_t*>(mappedData) + task.readbackOffset;
	const size_t copyBytes = static_cast<size_t>(task.copyBytes);
	if (copyBytes && fwrite(src, 1, copyBytes, file) != copyBytes)
		return false;
	return ferror(file) == 0;
}

static bool WriteBufferTextFile(const wchar_t *path, const DumpTask &task, const void *mappedData)
{
	if (!path || !mappedData || task.isTexture)
		return false;

	FILE *file = _wfsopen(path, L"w", _SH_DENYNO);
	if (!file)
		return false;

	bool ok = DX12ResourceDumpBufferTextUtils::WriteBufferTextFile(file, task, mappedData);
	if (ferror(file))
		ok = false;
	if (fflush(file) != 0)
		ok = false;
	if (fclose(file) != 0)
		ok = false;
	return ok;
}

static uint32_t HashDumpTaskData(const DumpTask &task, const void *mappedData)
{
	// Preserve the original CRC layout for zero-padded descriptors. GetDesc()
	// supplies the field values, but its ABI padding can vary between calls.
	using Desc = D3D12_RESOURCE_DESC;
	const Desc &desc = task.desc;
	std::array<uint8_t, sizeof(Desc)> bytes{};
	const auto put = [&](size_t offset, const auto &value) {
		std::memcpy(bytes.data() + offset, &value, sizeof(value));
	};
	put(offsetof(Desc, Dimension), desc.Dimension);
	put(offsetof(Desc, Alignment), desc.Alignment);
	put(offsetof(Desc, Width), desc.Width);
	put(offsetof(Desc, Height), desc.Height);
	put(offsetof(Desc, DepthOrArraySize), desc.DepthOrArraySize);
	put(offsetof(Desc, MipLevels), desc.MipLevels);
	put(offsetof(Desc, Format), desc.Format);
	put(offsetof(Desc, SampleDesc) + offsetof(DXGI_SAMPLE_DESC, Count), desc.SampleDesc.Count);
	put(offsetof(Desc, SampleDesc) + offsetof(DXGI_SAMPLE_DESC, Quality), desc.SampleDesc.Quality);
	put(offsetof(Desc, Layout), desc.Layout);
	put(offsetof(Desc, Flags), desc.Flags);
	uint32_t hash = DX12ResourceDumpCore::HashBytes(0, bytes.data(), bytes.size());
	hash = DX12ResourceDumpCore::HashBytes(hash, &task.sourceOffset, sizeof(task.sourceOffset));
	hash = DX12ResourceDumpCore::HashBytes(hash, &task.copyBytes, sizeof(task.copyBytes));
	hash = DX12ResourceDumpCore::HashBytes(hash, &task.isTexture, sizeof(task.isTexture));

	if (task.isTexture) {
		const uint8_t *mapped = static_cast<const uint8_t*>(mappedData);
		const size_t count = task.dumpMipmaps ? task.textureLayouts.size() : (std::min)(size_t{1}, task.textureLayouts.size());
		for (size_t subresource = 0; subresource < count; ++subresource) {
			const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &layout = task.textureLayouts[subresource];
			hash = DX12ResourceDumpCore::HashBytes(hash, &layout.Footprint.RowPitch, sizeof(layout.Footprint.RowPitch));
			hash = DX12ResourceDumpCore::HashBytes(hash, &task.textureRows[subresource], sizeof(task.textureRows[subresource]));
			hash = DX12ResourceDumpCore::HashBytes(hash, &task.textureRowSizes[subresource], sizeof(task.textureRowSizes[subresource]));
			const uint8_t *base = mapped + layout.Offset;
			for (UINT row = 0; row < task.textureRows[subresource]; ++row) {
				const uint8_t *src = base + static_cast<size_t>(row) * layout.Footprint.RowPitch;
				hash = DX12ResourceDumpCore::HashBytes(hash, src, static_cast<size_t>(task.textureRowSizes[subresource]));
			}
		}
		return hash;
	}

	const uint8_t *src = static_cast<const uint8_t*>(mappedData) + task.readbackOffset;
	return DX12ResourceDumpCore::HashBytes(hash, src, static_cast<size_t>(task.copyBytes));
}

static bool UpdateTextureContentHashFromMappedData(DumpTask *task, const void *mappedData)
{
	if (!task || !mappedData || !task->isTexture)
		return false;
	if (task->hasContentHash && task->contentHash)
		return true;

	uint32_t hash = 0;
	const bool hasTopMipLayout =
		task->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		!task->textureLayouts.empty() &&
		!task->textureRows.empty() &&
		!task->textureRowSizes.empty();
	if (hasTopMipLayout) {
		DX12TextureHashUtils::Texture2DTopMipHashFromPlacedFootprint(
			task->desc,
			task->textureLayouts[0],
			task->textureRows[0],
			task->textureRowSizes[0],
			mappedData,
			&hash);
	}
	if (!hash && DX12TryGetTextureHash(task->source, &hash)) {
		task->contentHash = hash;
		task->hasContentHash = true;
		return true;
	}
	if (!hash) {
		return false;
	}

	task->contentHash = hash;
	task->hasContentHash = true;
	DX12CacheTextureHash(task->source, hash, &task->desc, "dump_readback");
	return true;
}

static uint32_t HuntHashForTask(const DumpTask &task)
{
	if (!task.isTexture)
		return 0;
	if (task.hasContentHash && task.contentHash)
		return task.contentHash;
	uint32_t cachedHash = 0;
	if (DX12TryGetTextureHash(task.source, &cachedHash))
		return cachedHash;
	if (task.sourceKind == DumpTaskSource::Output) {
		DX12FrameResourceBinding outputBinding =
			DX12ResourceDumpCore::ResourceBindingFromOutputBinding(task.outputBinding);
		return DX12ResourceDumpNaming::DescriptorHuntHash(outputBinding, task.copyBytes);
	}
	if (task.sourceKind == DumpTaskSource::InputAssembler)
		return 0;
	return DX12ResourceDumpNaming::DescriptorHuntHash(task.binding, task.copyBytes);
}

// The raw bytes are shared. Text interpretation also depends on the bound view
// and (for IA) the draw range and immutable PSO input layout.
static std::wstring TextView(const DumpTask &task)
{
	wchar_t view[160];
	if (task.sourceKind == DumpTaskSource::InputAssembler) {
		const auto &ia = task.iaBuffer;
		if (ia.role == IaBufferRole::IB) {
			swprintf_s(view, L"ib-%u-%u-%u-%u", ia.format, ia.topology, ia.drawStartIndex, ia.drawIndexCount);
		} else {
			swprintf_s(view, L"vb%u-%llu-%u-%u-%u-%u-%u-%u", ia.slot, ia.inputLayout.psoIndex,
				ia.stride, ia.topology, ia.drawStartIndex, ia.drawIndexCount, ia.drawStartInstance, ia.drawInstanceCount);
		}
	} else {
		using Text = DX12ResourceDumpBufferTextUtils;
		swprintf_s(view, L"%c%d-%u", Text::BindingIsConstantBuffer(task) ? L'c' : L'b',
			Text::GenericBufferIndex(task), Text::GenericBufferStride(task));
	}
	return view;
}

using TextViews = std::unordered_map<uint32_t, std::wstring>;

static bool WritePrimaryFile(const wchar_t *path, const DumpTask &task, const void *mapped)
{
	if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
		return true;
	FILE *file = _wfsopen(path, L"wb", _SH_DENYNO);
	if (!file)
		return false;
	bool ok = task.isTexture ? WriteTextureDDSFile(file, task, mapped) : WriteBufferFileData(file, task, mapped);
	if (ferror(file) || fflush(file) != 0)
		ok = false;
	if (fclose(file) != 0)
		ok = false;
	if (!ok)
		DeleteFileW(path);
	return ok;
}

static void WriteBindingFiles(const std::wstring &directory, const std::wstring &primaryName,
	uint32_t fileHash, DumpTask &task, const void *mapped, TextViews &textViews, bool &primaryReady)
{
	using namespace DX12AnalysisOptions;
	task.skipNote = nullptr;
	if (task.isTexture || (task.bufferFormats & Binary)) {
		if (!primaryReady)
			primaryReady = WritePrimaryFile((directory + primaryName).c_str(), task, mapped);
		if (primaryReady)
			task.primaryFile = primaryName;
		else
			task.skipNote = "primary_file_write_failed";
	}
	if (!task.isTexture && (task.bufferFormats & Text)) {
		std::wstring view = TextView(task);
		auto [first, inserted] = textViews.try_emplace(fileHash, view);
		std::wstring name = primaryName.substr(0, primaryName.rfind(L'.'));
		if (!inserted && first->second != view)
			name += L"-" + view;
		name += L".txt";
		const auto path = directory + name;
		if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES &&
				!WriteBufferTextFile(path.c_str(), task, mapped)) {
			DeleteFileW(path.c_str());
			task.skipNote = "buffer_text_write_failed";
			return;
		}
		task.textFile = name;
		if (task.primaryFile.empty())
			task.primaryFile = name;
	}
}

static void WriteMappedBindings(const wchar_t *dedupeDir, DumpTask &task,
	const std::vector<DumpTask *> &aliases, const void *mapped, TextViews &textViews)
{
	UpdateTextureContentHashFromMappedData(&task, mapped);
	const uint32_t fileHash = HashDumpTaskData(task, mapped);
	wchar_t name[MAX_PATH];
	using Naming = DX12ResourceDumpDedupedNamingUtils;
	const uint32_t huntHash = HuntHashForTask(task);
	Naming::BuildDedupedFileName(task, huntHash, fileHash, name, ARRAYSIZE(name));
	const std::wstring directory = std::wstring(dedupeDir) + L"\\";
	bool primaryReady = false;
	WriteBindingFiles(directory, name, fileHash, task, mapped, textViews, primaryReady);
	for (DumpTask *alias : aliases) {
		alias->readbackOffset = task.readbackOffset;
		// Hunting can share one GPU readback across typed, array and cube views.
		if (task.isTexture && (Naming::TextureFormatForTask(task) != Naming::TextureFormatForTask(*alias) ||
				Naming::IsCube(task) != Naming::IsCube(*alias))) {
			wchar_t aliasName[MAX_PATH];
			Naming::BuildDedupedFileName(*alias, huntHash, fileHash, aliasName, ARRAYSIZE(aliasName));
			bool aliasReady = false;
			WriteBindingFiles(directory, aliasName, fileHash, *alias, mapped, textViews, aliasReady);
		} else {
			WriteBindingFiles(directory, name, fileHash, *alias, mapped, textViews, primaryReady);
		}
	}
}

static bool MapAndWriteTask(const wchar_t *dedupeDir, DumpTask *task,
	const std::vector<DumpTask *> &aliases, TextViews &textViews)
{
	bool ok = false;
	__try {
		void *mapped = nullptr;
		D3D12_RANGE range = { static_cast<SIZE_T>(task->readbackOffset),
			static_cast<SIZE_T>(task->readbackOffset + task->copyBytes) };
		ID3D12Resource *mapResource = task->directMap ? task->source : task->readback;
		if (!mapResource) {
			task->skipNote = task->directMap ? "missing_direct_resource" : "missing_readback";
			DX12FrameAnalysis::LogJsonFunc("ResourceMapWriteSkipped",
				"\"reason\":\"%s\",\"sourceKind\":\"%s\",\"source\":\"%p\",\"readback\":\"%p\",\"direct\":%u,\"offset\":%llu,\"bytes\":%llu",
				task->skipNote,
				DX12ResourceDumpCore::DumpTaskSourceName(task->sourceKind),
				task->source, task->readback, task->directMap ? 1 : 0,
				static_cast<unsigned long long>(task->readbackOffset),
				static_cast<unsigned long long>(task->copyBytes));
			return false;
		}
		const HRESULT hr = mapResource->Map(0, &range, &mapped);
		if (SUCCEEDED(hr) && mapped) {
			__try {
				WriteMappedBindings(dedupeDir, *task, aliases, mapped, textViews);
				ok = !task->primaryFile.empty();
			}
			__finally {
				D3D12_RANGE emptyRange = { 0, 0 };
				mapResource->Unmap(0, &emptyRange);
			}
		} else {
			task->skipNote = "map_failed";
			DX12FrameAnalysis::LogJsonFunc("ResourceMapWriteSkipped",
				"\"reason\":\"map_failed\",\"hr\":\"0x%lx\",\"sourceKind\":\"%s\",\"source\":\"%p\",\"readback\":\"%p\",\"direct\":%u,\"offset\":%llu,\"bytes\":%llu",
				hr,
				DX12ResourceDumpCore::DumpTaskSourceName(task->sourceKind),
				task->source, task->readback, task->directMap ? 1 : 0,
				static_cast<unsigned long long>(task->readbackOffset),
				static_cast<unsigned long long>(task->copyBytes));
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		task->skipNote = "map_or_write_exception";
		DX12FrameAnalysis::LogJsonFunc("ResourceMapWriteSkipped",
			"\"exception\":\"0x%lx\",\"source\":\"%p\",\"readback\":\"%p\",\"direct\":%u,\"offset\":%llu,\"bytes\":%llu",
			GetExceptionCode(), task->source, task->readback, task->directMap ? 1 : 0,
			static_cast<unsigned long long>(task->readbackOffset),
			static_cast<unsigned long long>(task->copyBytes));
		ok = false;
	}
	return ok;
}


};



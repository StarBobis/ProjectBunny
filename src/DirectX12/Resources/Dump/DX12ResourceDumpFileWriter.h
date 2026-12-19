#pragma once

// Dump output file writer.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include <Shlwapi.h>
#include <shobjidl.h>
#include <d3d11.h>
#include <array>
#include <cstddef>
#include <cstring>
#include "../../Core/CommandState/DX12AnalysisBufferFormats.h"

class DX12ResourceDumpFileWriter
{
public:
class ShellLinkComScope
{
	HRESULT hr = E_FAIL;
public:
	ShellLinkComScope() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
	~ShellLinkComScope()
	{
		if (hr == S_OK || hr == S_FALSE)
			CoUninitialize();
	}
	explicit operator bool() const { return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE; }
	ShellLinkComScope(const ShellLinkComScope &) = delete;
	ShellLinkComScope &operator=(const ShellLinkComScope &) = delete;
};

static bool WriteTextureDDSFile(FILE *file, const DumpTask &task, const void *mappedData)
{
	return DX12ResourceDumpDdsUtils::WriteTextureFile(file, task, mappedData);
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
			const UINT depthSlices = task.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
				(std::max)(1u, layout.Footprint.Depth) : 1u;
			const size_t slicePitch = static_cast<size_t>(task.textureRows[subresource]) * layout.Footprint.RowPitch;
			const uint8_t *base = mapped + layout.Offset;
			for (UINT z = 0; z < depthSlices; ++z) {
				const uint8_t *sliceBase = base + static_cast<size_t>(z) * slicePitch;
				for (UINT row = 0; row < task.textureRows[subresource]; ++row) {
					const uint8_t *src = sliceBase + static_cast<size_t>(row) * layout.Footprint.RowPitch;
					hash = DX12ResourceDumpCore::HashBytes(hash, src, static_cast<size_t>(task.textureRowSizes[subresource]));
				}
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
		D3D12_RESOURCE_DESC hashDesc = task->desc;
		if (task->needsMsaaResolve) {
			hashDesc.SampleDesc.Count = 1;
			hashDesc.SampleDesc.Quality = 0;
			hashDesc.Format = task->resolveFormat;
		}
		DX12TextureHashUtils::Texture2DTopMipHashFromPlacedFootprint(
			hashDesc,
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
	task.jpegFile.clear();
	if (task.isTexture) {
		const unsigned texFmt = task.textureFormats ? task.textureFormats : Fmt2dDds;
		const bool wantAuto = (texFmt & Fmt2dAuto) != 0;
		const bool wantJpeg = wantAuto || (texFmt & Fmt2dJps) != 0;
		const bool wantDds = (texFmt & Fmt2dDds) != 0;
		const auto dot = primaryName.rfind(L'.');
		const std::wstring stem = dot != std::wstring::npos ? primaryName.substr(0, dot) : primaryName;
		bool jpegOk = false;
		if (wantJpeg) {
			const std::wstring jpgName = stem + L".jpg";
			jpegOk = DX12FrameAnalysis::WriteTaskJpegFile((directory + jpgName).c_str(), task, mapped);
			if (jpegOk)
				task.jpegFile = jpgName;
		}
		const bool needDds = wantDds || (wantAuto && !jpegOk);
		if (needDds) {
			if (!primaryReady)
				primaryReady = WritePrimaryFile((directory + primaryName).c_str(), task, mapped);
			if (primaryReady)
				task.primaryFile = primaryName;
			else
				task.skipNote = "primary_file_write_failed";
		} else if (jpegOk) {
			task.primaryFile = task.jpegFile;
		} else {
			task.skipNote = "jpeg_encode_failed";
		}
		return;
	}
	if (task.bufferFormats & Binary) {
		if (!primaryReady)
			primaryReady = WritePrimaryFile((directory + primaryName).c_str(), task, mapped);
		if (primaryReady)
			task.primaryFile = primaryName;
		else
			task.skipNote = "primary_file_write_failed";
	}
	if (task.bufferFormats & Text) {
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

static bool ComputeMaxVertexCountFromIndexBytes(
	const void *ibData, UINT64 ibBytes, UINT format,
	UINT startIndex, UINT indexCount, INT baseVertex, UINT *outVertexCount)
{
	if (!ibData || !ibBytes || !indexCount || !outVertexCount)
		return false;
	if (format == DXGI_FORMAT_R16_UINT) {
		const UINT elemCount = static_cast<UINT>(ibBytes / sizeof(uint16_t));
		if (startIndex >= elemCount)
			return false;
		const UINT end = (std::min<UINT>)(elemCount, startIndex + indexCount);
		if (end <= startIndex)
			return false;
		const auto *indices = static_cast<const uint16_t *>(ibData);
		UINT maxVert = 0;
		bool any = false;
		for (UINT i = startIndex; i < end; ++i) {
			const int64_t idx = static_cast<int64_t>(indices[i]) + (baseVertex < 0 ? static_cast<int64_t>(baseVertex) : 0ll);
			if (idx >= 0) {
				const UINT uIdx = static_cast<UINT>(idx);
				if (!any || uIdx > maxVert)
					maxVert = uIdx;
				any = true;
			}
		}
		if (!any)
			return false;
		*outVertexCount = maxVert + 1u;
		return true;
	}
	if (format == DXGI_FORMAT_R32_UINT) {
		const UINT elemCount = static_cast<UINT>(ibBytes / sizeof(uint32_t));
		if (startIndex >= elemCount)
			return false;
		const UINT end = (std::min<UINT>)(elemCount, startIndex + indexCount);
		if (end <= startIndex)
			return false;
		const auto *indices = static_cast<const uint32_t *>(ibData);
		UINT maxVert = 0;
		bool any = false;
		for (UINT i = startIndex; i < end; ++i) {
			const int64_t idx = static_cast<int64_t>(indices[i]) + (baseVertex < 0 ? static_cast<int64_t>(baseVertex) : 0ll);
			if (idx >= 0) {
				const UINT uIdx = static_cast<UINT>(idx);
				if (!any || uIdx > maxVert)
					maxVert = uIdx;
				any = true;
			}
		}
		if (!any)
			return false;
		*outVertexCount = maxVert + 1u;
		return true;
	}
	return false;
}

static bool RotateDedupedFileInPlace(const std::wstring &dedupePath)
{
	// Clone the deduped target to a fresh inode and atomically replace the
	// deduped path so existing hardlinks stay valid while the new inode starts
	// with link count 1 (matches DX11's NTFS 1024-hardlink rotation).
	const std::wstring tmpPath = dedupePath + L".hlrot.tmp";
	DeleteFileW(tmpPath.c_str());
	if (!CopyFileW(dedupePath.c_str(), tmpPath.c_str(), FALSE))
		return false;
	if (!MoveFileExW(tmpPath.c_str(), dedupePath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileW(tmpPath.c_str());
		return false;
	}
	return true;
}

static bool RotateWhenNearingHardLinkLimit(const std::wstring &dedupePath, DWORD hardlinkLimit)
{
	if (!hardlinkLimit)
		return false;
	HANDLE fh = CreateFileW(dedupePath.c_str(), 0,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (fh == INVALID_HANDLE_VALUE)
		return false;
	BY_HANDLE_FILE_INFORMATION info{};
	const BOOL gotInfo = GetFileInformationByHandle(fh, &info);
	CloseHandle(fh);
	if (!gotInfo || info.nNumberOfLinks < hardlinkLimit)
		return false;
	return RotateDedupedFileInPlace(dedupePath);
}

static bool CreateShortcutLink(const std::wstring &linkPath, const std::wstring &dedupePath)
{
	ShellLinkComScope com;
	if (!com)
		return false;
	Microsoft::WRL::ComPtr<IShellLinkW> psl;
	HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&psl));
	if (FAILED(hr) || !psl)
		return false;
	psl->SetPath(dedupePath.c_str());
	Microsoft::WRL::ComPtr<IPersistFile> ppf;
	hr = psl.As(&ppf);
	if (FAILED(hr) || !ppf)
		return false;
	const std::wstring lnkPath = linkPath + L".lnk";
	hr = ppf->Save(lnkPath.c_str(), TRUE);
	return SUCCEEDED(hr);
}

static const char *CreateDedupedFileLink(
	const std::wstring &linkPath, const std::wstring &dedupePath, bool useSymlink,
	DWORD hardlinkLimit = 1020, bool allowHardlink = true)
{
	if (linkPath.empty() || dedupePath.empty())
		return nullptr;
	if (GetFileAttributesW(dedupePath.c_str()) == INVALID_FILE_ATTRIBUTES)
		return nullptr;
	if (GetFileAttributesW(linkPath.c_str()) != INVALID_FILE_ATTRIBUTES)
		return "exists";
	if (useSymlink) {
		wchar_t relativePath[MAX_PATH] = {};
		const wchar_t *target = dedupePath.c_str();
		if (PathRelativePathToW(relativePath, linkPath.c_str(), 0, dedupePath.c_str(), 0) && relativePath[0])
			target = relativePath;
		if (CreateSymbolicLinkW(linkPath.c_str(), target, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
			return "symlink";
	}
	if (allowHardlink) {
		const bool preRotated = RotateWhenNearingHardLinkLimit(dedupePath, hardlinkLimit);
		if (CreateHardLinkW(linkPath.c_str(), dedupePath.c_str(), nullptr))
			return preRotated ? "hardlink_rotated" : "hardlink";
		if (GetLastError() == ERROR_TOO_MANY_LINKS && RotateDedupedFileInPlace(dedupePath)) {
			if (CreateHardLinkW(linkPath.c_str(), dedupePath.c_str(), nullptr))
				return "hardlink_rotated";
		}
	}
	if (CreateShortcutLink(linkPath, dedupePath))
		return "shortcut";
	if (CopyFileW(dedupePath.c_str(), linkPath.c_str(), TRUE))
		return "copy";
	return nullptr;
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



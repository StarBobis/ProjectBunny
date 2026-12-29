// DX12ShaderDump: shader/PSO recording tables, disassembly and dump thread.
// Split from DX12ShaderTools.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "Tracking/DX12CommandBufferReadback.h"
#include "DX12Runtime.h"
#include "Config/DX12ShaderDirectory.h"
#include "Config/DX12HuntingHotkeys.h"
#include "ComScope.h"
#include "StagedFile.h"
#include "DxgiFormatNames.h"
#include <wrl/wrappers/corewrappers.h>
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "Presentation/DX12SwapChainQueues.h"
#include "DX12ShaderModelParse.h"
#include "DX12DxbcDisassembly.h"
#include "DX12ShaderReflection.h"
#include "DX12DxilDisassembly.h"
#include "DX12HlslDecompile.h"
#include "ShaderDirectory.h"
#include <mutex>
#include "Core/Models/DX12PipelineStream.h"

#include <Windows.h>
#include <Shlwapi.h>
#include <CommCtrl.h>
#include <dwmapi.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <iterator>
#include <new>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>


struct ShaderRecord
{
	UINT64 catalogId = 0;
	std::string stage;
	uint64_t hash = 0;
	std::vector<uint8_t> bytecode;
	UINT64 firstPsoIndex = 0;
	UINT64 useCount = 0;
};

struct PsoRecord
{
	std::string kind;
	UINT64 index = 0;
	std::vector<std::string> shaders;
};

struct ShaderRuntimeUsageRecord
{
	std::map<std::pair<std::string, uint32_t>, std::set<uint32_t>> bindings;
	std::set<uint32_t> renderTargets;
	std::set<uint32_t> depthTargets;
};

struct ResourceUsageSummaryRecord
{
	uint32_t hash = 0;
	uint32_t origHash = 0;
	bool contaminated = false;
	D3D12_RESOURCE_DESC desc{};
};

static SRWLOCK gDumpLock = SRWLOCK_INIT;
static SRWLOCK gUsageLock = SRWLOCK_INIT;
static std::unordered_map<uint64_t, ShaderRuntimeUsageRecord> gRuntimeUsageByShader;
static std::map<std::string, std::map<uint32_t, ResourceUsageSummaryRecord>> gResourceUsageSummaries;
static std::unordered_map<std::string, ShaderRecord> gShaders;
static std::unordered_map<UINT64, std::string> gShaderKeyByCatalogId;
static UINT64 gNextShaderCatalogId = 1;
static std::vector<PsoRecord> gPsos;
static std::unordered_map<ID3D12PipelineState*, DX12PsoShaderInfo> gPsoShaderInfo;
static std::unordered_map<UINT64, DX12PsoShaderSummary> gPsoShaderSummaryByIndex;
static std::unordered_map<UINT64, DX12PsoInputLayoutInfo> gPsoInputLayoutByIndex;
static UINT64 gPsoSerial = 0;
enum class ShaderDumpPhase { Idle, Requested, Capturing, Ready, Running };
static std::atomic<ShaderDumpPhase> gShaderDumpPhase{ShaderDumpPhase::Idle};
static std::wstring gRequestedShaderDirectory;
static bool gRequestedPatchCbOffsets = false;

typedef HRESULT(WINAPI *PFN_D3D_DISASSEMBLE)(
	LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**);

static HMODULE gD3DCompiler = nullptr;
static PFN_D3D_DISASSEMBLE gD3DDisassemble = nullptr;

// Shader-model container parsing lives in DX12ShaderModelParse.h: pure C++,
// no D3D12 dependency, so the F-201b audit binary exercises the same rules.
static bool ShaderHasChunk(const std::vector<uint8_t> &bytecode, uint32_t fourCC)
{
	if (bytecode.size() < 32 || memcmp(bytecode.data(), "DXBC", 4))
		return false;

	uint32_t chunkCount = 0;
	if (!dx12_shader_parse::ReadU32LE(bytecode.data(), bytecode.size(), 28, &chunkCount))
		return false;

	for (uint32_t i = 0; i < chunkCount; ++i) {
		uint32_t chunkOffset = 0;
		if (!dx12_shader_parse::ReadU32LE(bytecode.data(), bytecode.size(), 32 + sizeof(uint32_t) * i, &chunkOffset))
			return false;
		if (chunkOffset + sizeof(uint32_t) > bytecode.size())
			continue;
		uint32_t chunkFourCC = 0;
		memcpy(&chunkFourCC, bytecode.data() + chunkOffset, sizeof(chunkFourCC));
		if (chunkFourCC == fourCC)
			return true;
	}

	return false;
}

static bool GetShaderModel(const D3D12_SHADER_BYTECODE &bytecode, std::string *model)
{
	if (!bytecode.pShaderBytecode || bytecode.BytecodeLength == 0 || !model)
		return false;
	return dx12_shader_parse::GetShaderModelFromBytes(
		bytecode.pShaderBytecode, bytecode.BytecodeLength, model);
}

static bool ShaderIsDXIL(const ShaderRecord &record)
{
	return ShaderHasChunk(record.bytecode, dx12_shader_parse::MakeFourCC('D', 'X', 'I', 'L'));
}

static std::string MakeShaderKey(const char *stage, uint64_t hash)
{
	char key[64];
	sprintf_s(key, "%s_%016llx", stage, static_cast<unsigned long long>(hash));
	return key;
}

static void RecordPsoShaderSummaryLocked(const DX12PsoShaderInfo &info)
{
	gPsoShaderSummaryByIndex[info.psoIndex] = info;
}

static UINT AlignInputElementOffset(UINT offset, DXGI_FORMAT format)
{
	const UINT alignment = DX12PsoInputLayoutUtils::FormatAlignment(format);
	if (!alignment || offset % alignment == 0)
		return offset;
	return offset + alignment - (offset % alignment);
}

static void RecordPsoInputLayoutLocked(
	UINT64 psoIndex, const D3D12_INPUT_LAYOUT_DESC &inputLayout)
{
	DX12PsoInputLayoutInfo layout;
	layout.psoIndex = psoIndex;
	if (!psoIndex || !inputLayout.pInputElementDescs || !inputLayout.NumElements) {
		gPsoInputLayoutByIndex[psoIndex] = layout;
		return;
	}

	UINT slotOffsets[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
	layout.elements.reserve(inputLayout.NumElements);
	for (UINT i = 0; i < inputLayout.NumElements; ++i) {
		const D3D12_INPUT_ELEMENT_DESC &src = inputLayout.pInputElementDescs[i];
		DX12PsoInputElementInfo dst;
		dst.semanticName = src.SemanticName ? src.SemanticName : "";
		dst.semanticIndex = src.SemanticIndex;
		dst.format = src.Format;
		dst.inputSlot = src.InputSlot;
		dst.alignedByteOffset = src.AlignedByteOffset;
		dst.appendAlignedElement = src.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT;
		dst.inputSlotClass = src.InputSlotClass;
		dst.instanceDataStepRate = src.InstanceDataStepRate;

		const bool validSlot = src.InputSlot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
		if (dst.appendAlignedElement)
			dst.resolvedByteOffset = validSlot ? AlignInputElementOffset(slotOffsets[src.InputSlot], src.Format) : 0;
		else
			dst.resolvedByteOffset = src.AlignedByteOffset;

		const UINT size = DX12PsoInputLayoutUtils::FormatSize(src.Format);
		if (validSlot && size)
			slotOffsets[src.InputSlot] = dst.resolvedByteOffset + size;
		layout.elements.push_back(std::move(dst));
	}
	gPsoInputLayoutByIndex[psoIndex] = std::move(layout);
}

template<class Write>
static bool PublishNewDumpFile(const std::wstring &name, const wchar_t *mode, const Write &write, bool &skipped, UINT64 session = 0, UINT64 generation = 0)
{
	migoto::StagedFile staged;
	FILE *file = nullptr;
	if (staged.Open(&file, name, _wfopen_s, mode))
		return false;
	const bool complete = write(file) && !ferror(file);
	if (fclose(file) || !complete)
		return false;
	// Order the atomic rename against F8 cancellation and F10. Formatting and
	// flushing a large text dump do not hold either runtime lock.
	if (generation)
		AcquireSRWLockShared(&gModLock);
	if (session)
		AcquireSRWLockShared(&DX12FrameAnalysisState::lock);
	const bool current = (!session || (DX12FrameAnalysisState::active && DX12FrameAnalysisState::captureId == session)) &&
		(!generation || DX12ModGetReloadGenerationFast() == generation);
	const auto error = current ? staged.PublishNew(name) : ERROR_CANCELLED;
	if (session)
		ReleaseSRWLockShared(&DX12FrameAnalysisState::lock);
	if (generation)
		ReleaseSRWLockShared(&gModLock);
	skipped = error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS;
	return error == ERROR_SUCCESS || skipped;
}

static std::wstring CommandDumpBase(const wchar_t *directory, UINT64 number, const std::wstring &label,
	const wchar_t *customPrefix = nullptr)
{
	const wchar_t *tag = (customPrefix && customPrefix[0]) ? customPrefix : L"cmd";
	wchar_t prefix[64];
	if (DX12FrameAnalysisState::IsHoldMode()) {
		swprintf_s(prefix, L"%u.%ls-%06llu-",
			DX12FrameAnalysisState::CurrentFrameNumber(), tag, static_cast<unsigned long long>(number));
	} else {
		swprintf_s(prefix, L"%ls-%06llu-", tag, static_cast<unsigned long long>(number));
	}
	std::wstring base = std::wstring(directory) + L"\\" + prefix;
	// Leave room for the temporary suffix used by StagedFile. Retain the
	// occurrence number even when the authored section/target exceeds MAX_PATH.
	base += base.size() + label.size() + 40 < MAX_PATH ? label : L"...";
	return base;
}

static bool WriteResourceDescription(FILE *file, const D3D12_RESOURCE_DESC &desc, UINT stride)
{
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		if (fprintf(file, "type=Buffer byte_width=%llu stride=%u", desc.Width, stride) < 0)
			return false;
	} else {
		const char *type = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? "Texture1D" :
			(desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? "Texture3D" : "Texture2D");
		if (fprintf(file, "type=%s width=%llu height=%u mips=%u array=%u format=\"%s\" "
			"format_id=%u msaa=%u msaa_quality=%u", type, desc.Width, desc.Height,
			UINT(desc.MipLevels), UINT(desc.DepthOrArraySize), TexFormatStr(desc.Format), UINT(desc.Format),
			desc.SampleDesc.Count, desc.SampleDesc.Quality) < 0)
			return false;
	}
	return fprintf(file, " alignment=%llu layout=%u flags=0x%x\n", desc.Alignment, UINT(desc.Layout), UINT(desc.Flags)) > 0;
}

bool DX12FrameAnalysis::WriteBoundDescription(const std::wstring &path, const D3D12_RESOURCE_DESC &desc, UINT64 captureId)
{
	bool exists = false;
	return PublishNewDumpFile(path, L"wx", [&](FILE *file) {
		return WriteResourceDescription(file, desc, 0);
	}, exists, captureId) && !exists;
}

bool DX12FrameAnalysis::WriteCommandDescription(const wchar_t *directory, UINT64 number, const std::wstring &label,
	const D3D12_RESOURCE_DESC &desc, UINT stride, UINT64 captureId, UINT64 generation, const wchar_t *prefix)
{
	const auto name = CommandDumpBase(directory, number, label, prefix) + L".dsc";
	bool skipped = false;
	return PublishNewDumpFile(name, L"wx", [&](FILE *file) {
		return WriteResourceDescription(file, desc, stride);
	}, skipped, captureId, generation) && !skipped;
}

static bool WriteCommandJpeg(FILE *file, const DumpTask &task, const void *mapped)
{
	// DX11 previews subresource zero. D3D12 can omit the last row's padding
	// from the mapped range, so give WIC only the bytes through its last pixel.
	if (!file || !mapped || task.textureLayouts.empty() || task.textureRows.empty() || task.textureRowSizes.empty())
		return false;
	const auto &layout = task.textureLayouts.front();
	const UINT pitch = layout.Footprint.RowPitch;
	const UINT64 rowBytes = task.textureRowSizes.front();
	const auto &desc = task.desc;
	const DXGI_FORMAT format = DX12ResourceDumpDedupedNamingUtils::TextureFormatForTask(task);
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || DirectX::IsCompressed(format) ||
		DirectX::IsTypeless(format) || !desc.Height || task.textureRows.front() != desc.Height ||
		!rowBytes || rowBytes > pitch)
		return false;
	const UINT64 bytes = UINT64(desc.Height - 1) * pitch + rowBytes;
	if (layout.Offset > task.copyBytes || bytes > task.copyBytes - layout.Offset || bytes > UINT_MAX)
		return false;
	ComScope apartment;
	if (!apartment)
		return false;
	const DirectX::Image image{static_cast<size_t>(desc.Width), desc.Height, format, pitch,
		static_cast<size_t>(bytes), const_cast<uint8_t *>(static_cast<const uint8_t *>(mapped) + layout.Offset)};
	DirectX::Blob jpeg;
	return SUCCEEDED(DirectX::SaveToWICMemory(image, DirectX::WIC_FLAGS_NONE,
		DirectX::GetWICCodec(DirectX::WIC_CODEC_JPEG), jpeg)) && jpeg.GetBufferSize() &&
		fwrite(jpeg.GetBufferPointer(), 1, jpeg.GetBufferSize(), file) == jpeg.GetBufferSize();
}

bool DX12FrameAnalysis::WriteTaskJpegFile(const wchar_t *path, const DumpTask &task, const void *mappedData)
{
	if (!path || !mappedData || !task.isTexture)
		return false;
	if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
		return true;
	FILE *file = _wfsopen(path, L"wb", _SH_DENYNO);
	if (!file)
		return false;
	bool ok = WriteCommandJpeg(file, task, mappedData);
	if (ferror(file) || fflush(file) != 0)
		ok = false;
	if (fclose(file) != 0)
		ok = false;
	if (!ok)
		DeleteFileW(path);
	return ok;
}

static bool ReadbackFileTextureSubresources(
	const DX12TextureView &texture,
	const DumpTask &task,
	Microsoft::WRL::ComPtr<ID3D12Resource> &readbackOut)
{
	readbackOut.Reset();
	if (!texture.isFileTexture || !texture.resource || !texture.device ||
		!task.copyBytes || task.textureLayouts.empty())
		return false;
	auto *rawDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(texture.device));
	auto *rawResource = DX12WrapperRuntimeUtils::UnwrapResource(texture.resource.Get());
	if (!rawDevice || !rawResource || FAILED(rawDevice->GetDeviceRemovedReason()))
		return false;

	Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
	queue.Attach(DX12CommandQueueState::Acquire());
	if (queue) {
		Microsoft::WRL::ComPtr<ID3D12Device> queueDevice;
		if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
			FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDevice))) ||
			DX12Wrapper::Unwrap(queueDevice.Get()) != rawDevice)
			queue.Reset();
	}
	if (!queue) {
		D3D12_COMMAND_QUEUE_DESC queueDesc{};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (FAILED(rawDevice->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
			return false;
	}

	D3D12_HEAP_PROPERTIES readbackHeap{};
	readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
	readbackHeap.CreationNodeMask = 1;
	readbackHeap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC readbackDesc{};
	readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	readbackDesc.Width = (std::max)(UINT64{256}, task.copyBytes);
	readbackDesc.Height = 1;
	readbackDesc.DepthOrArraySize = 1;
	readbackDesc.MipLevels = 1;
	readbackDesc.SampleDesc.Count = 1;
	readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	Microsoft::WRL::ComPtr<ID3D12Resource> readback;
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> copyList;
	Microsoft::WRL::ComPtr<ID3D12Fence> fence;
	if (FAILED(rawDevice->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
		FAILED(rawDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
		FAILED(rawDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(&copyList))) ||
		FAILED(rawDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
		return false;

	HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!eventHandle)
		return false;

	// Resident file textures rest permanently in ALL_SHADER_RESOURCE | COPY_SOURCE,
	// so CopyTextureRegion requires no state transition once the upload channel finishes.
	{
		DX12InternalReplayScope replay;
		for (UINT subresource = 0; subresource < static_cast<UINT>(task.textureLayouts.size()); ++subresource) {
			D3D12_TEXTURE_COPY_LOCATION src{};
			src.pResource = rawResource;
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			src.SubresourceIndex = subresource;
			D3D12_TEXTURE_COPY_LOCATION dst{};
			dst.pResource = readback.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			dst.PlacedFootprint = task.textureLayouts[subresource];
			copyList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		}
		if (FAILED(copyList->Close())) {
			CloseHandle(eventHandle);
			return false;
		}
		DX12UploadChannelWaitOnQueue(queue.Get());
		ID3D12CommandList *lists[] = {copyList.Get()};
		queue->ExecuteCommandLists(1, lists);
		if (FAILED(queue->Signal(fence.Get(), 1))) {
			CloseHandle(eventHandle);
			return false;
		}
	}

	bool completed = fence->GetCompletedValue() >= 1 && fence->GetCompletedValue() != UINT64_MAX;
	if (!completed && SUCCEEDED(fence->SetEventOnCompletion(1, eventHandle))) {
		WaitForSingleObject(eventHandle, 5000);
		const UINT64 value = fence->GetCompletedValue();
		completed = value != UINT64_MAX && value >= 1;
	}
	CloseHandle(eventHandle);
	if (!completed)
		return false;

	readbackOut = std::move(readback);
	return true;
}

bool DX12FrameAnalysis::WriteCommandTexture(const wchar_t *directory, UINT64 number, const std::wstring &label,
	unsigned formats, const DX12TextureView &texture, UINT64 captureId, UINT64 generation)
{
	const bool fallback = (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_AUTO)) != 0;
	const bool jpeg = fallback || (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_JPS));
	const bool dds = (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_DDS)) != 0;
	DumpTask task;
	task.isTexture = true;
	task.desc = texture.resource->GetDesc();
	task.binding.descriptor.hasSrvDesc = true;
	task.binding.descriptor.srvDesc = texture.desc;
	task.dumpMipmaps = (dds || fallback) && DX12HuntingHotkeys::Instance().FrameCaptureSettings().dumpMipmaps;
	const UINT count = task.dumpMipmaps ? UINT(task.desc.DepthOrArraySize) * task.desc.MipLevels : 1;
	task.textureLayouts.resize(count);
	task.textureRows.resize(count);
	task.textureRowSizes.resize(count);
	texture.device->GetCopyableFootprints(&task.desc, 0, count, 0, task.textureLayouts.data(),
		task.textureRows.data(), task.textureRowSizes.data(), &task.copyBytes);
	if (!task.copyBytes || task.copyBytes > SIZE_MAX)
		return false;

	Microsoft::WRL::ComPtr<ID3D12Resource> readbackSource;
	ID3D12Resource *cpuSource = texture.fileUpload.Get();
	if (!cpuSource) {
		if (!ReadbackFileTextureSubresources(texture, task, readbackSource))
			return false;
		cpuSource = readbackSource.Get();
	}
	if (!cpuSource || task.copyBytes > cpuSource->GetDesc().Width)
		return false;

	const auto base = CommandDumpBase(directory, number, label);
	const D3D12_RANGE read{0, static_cast<SIZE_T>(task.copyBytes)}, noWrite{};
	void *mapped = nullptr;
	if (FAILED(cpuSource->Map(0, &read, &mapped)))
		return false;
	const auto write = [&](const wchar_t *extension, const auto &encode) {
		bool skipped = false;
		return PublishNewDumpFile(base + extension, L"wbx", [&](FILE *file) {
			return encode(file, task, mapped);
		}, skipped, captureId, generation) && !skipped;
	};
	const bool jpegOk = !jpeg || write(L".jpg", WriteCommandJpeg);
	// Explicit "jpg dds" requests both files even if the JPEG encoder fails.
	const bool needDds = dds || (fallback && !jpegOk);
	const bool ddsOk = !needDds || write(L".dds", DX12ResourceDumpDdsUtils::WriteTextureFile);
	cpuSource->Unmap(0, &noWrite);
	return (jpegOk || fallback) && ddsOk;
}

bool DX12FrameAnalysis::WriteCommandTextureReadback(const wchar_t *directory, UINT64 number, const std::wstring &label,
	unsigned formats, const D3D12_RESOURCE_DESC &desc, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint,
	UINT rows, UINT64 rowBytes, const void *data, UINT64 bytes, UINT64 captureId, UINT64 generation,
	const wchar_t *prefix)
{
	if (!directory || !data || !bytes)
		return false;
	const bool fallback = (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_AUTO)) != 0;
	const bool jpeg = fallback || (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_JPS)) != 0;
	const bool dds = (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_DDS)) != 0 || (!jpeg && !fallback);
	DumpTask task;
	task.isTexture = true;
	task.desc = desc;
	task.desc.MipLevels = 1;
	task.desc.DepthOrArraySize = 1;
	task.dumpMipmaps = false;
	task.copyBytes = bytes;
	task.textureLayouts.push_back(footprint);
	task.textureRows.push_back(rows);
	task.textureRowSizes.push_back(rowBytes);

	const auto base = CommandDumpBase(directory, number, label, prefix);
	const auto write = [&](const wchar_t *extension, const auto &encode) {
		bool skipped = false;
		return PublishNewDumpFile(base + extension, L"wbx", [&](FILE *file) {
			return encode(file, task, data);
		}, skipped, captureId, generation) && !skipped;
	};
	const bool jpegOk = !jpeg || write(L".jpg", WriteCommandJpeg);
	const bool needDds = dds || (fallback && !jpegOk);
	const bool ddsOk = !needDds || write(L".dds", DX12ResourceDumpDdsUtils::WriteTextureFile);
	return (jpegOk || fallback) && ddsOk;
}

void DX12FrameAnalysis::LogCommandDumpSkip(const wchar_t *directory, UINT64 number, const std::wstring &label, const char *reason, UINT64 captureId)
{
	char fields[4096];
	sprintf_s(fields, "\"func\":\"CommandDumpSkipped\",\"occurrence\":%llu,\"reason\":\"%s\"", number, reason);
	DX12JsonUtils::AppendWStringField(fields, sizeof(fields), "target", label.c_str());
	DX12FrameAnalysisState::LogJsonFields(fields, directory, captureId);
}

static bool WriteIndirectBufferTextFile(FILE *file, const void *data, UINT64 bytes, UINT stride,
	DX12CommandBufferReadback::IndirectKind kind, UINT argsOffset)
{
	if (!file || !data)
		return false;
	const auto *base = static_cast<const uint8_t *>(data);
	if (kind == DX12CommandBufferReadback::IndirectKind::Count) {
		if (bytes < sizeof(UINT))
			return false;
		UINT count = 0;
		memcpy(&count, base, sizeof(count));
		return fprintf(file, "command count: %u\n", count) > 0;
	}
	UINT terminalSize = 0;
	switch (kind) {
	case DX12CommandBufferReadback::IndirectKind::DrawIndexed:
		terminalSize = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
		break;
	case DX12CommandBufferReadback::IndirectKind::Draw:
		terminalSize = sizeof(D3D12_DRAW_ARGUMENTS);
		break;
	case DX12CommandBufferReadback::IndirectKind::Dispatch:
		terminalSize = sizeof(D3D12_DISPATCH_ARGUMENTS);
		break;
	default:
		return false;
	}
	const UINT recordStride = stride >= argsOffset + terminalSize ? stride : (argsOffset + terminalSize);
	if (bytes < static_cast<UINT64>(argsOffset) + terminalSize)
		return false;
	const UINT64 recordCount = bytes >= recordStride ? (bytes / recordStride) : 1u;
	for (UINT64 i = 0; i < recordCount; ++i) {
		const UINT64 offset = i * recordStride + argsOffset;
		if (offset + terminalSize > bytes)
			break;
		if (recordCount > 1 && fprintf(file, "[command %llu]\n", static_cast<unsigned long long>(i)) <= 0)
			return false;
		if (kind == DX12CommandBufferReadback::IndirectKind::DrawIndexed) {
			D3D12_DRAW_INDEXED_ARGUMENTS args{};
			memcpy(&args, base + offset, sizeof(args));
			if (fprintf(file,
					"index count per instance: %u\ninstance count: %u\n"
					"first index: %u\nbase vertex: %d\nfirst instance: %u\n",
					args.IndexCountPerInstance, args.InstanceCount,
					args.StartIndexLocation, args.BaseVertexLocation,
					args.StartInstanceLocation) <= 0)
				return false;
		} else if (kind == DX12CommandBufferReadback::IndirectKind::Draw) {
			D3D12_DRAW_ARGUMENTS args{};
			memcpy(&args, base + offset, sizeof(args));
			if (fprintf(file,
					"vertex count per instance: %u\ninstance count: %u\n"
					"first vertex: %u\nfirst instance: %u\n",
					args.VertexCountPerInstance, args.InstanceCount,
					args.StartVertexLocation, args.StartInstanceLocation) <= 0)
				return false;
		} else if (kind == DX12CommandBufferReadback::IndirectKind::Dispatch) {
			D3D12_DISPATCH_ARGUMENTS args{};
			memcpy(&args, base + offset, sizeof(args));
			if (fprintf(file,
					"thread group count X: %u\nthread group count Y: %u\n"
					"thread group count Z: %u\n",
					args.ThreadGroupCountX, args.ThreadGroupCountY,
					args.ThreadGroupCountZ) <= 0)
				return false;
		}
	}
	return true;
}

bool DX12FrameAnalysis::WriteCommandBuffer(const wchar_t *directory, UINT64 number, const std::wstring &label,
	unsigned formats, const void *data, UINT64 bytes, UINT stride, UINT64 captureId, UINT64 generation,
	const wchar_t *prefix, uint8_t indirectKind, UINT indirectArgsOffset)
{
	const auto base = CommandDumpBase(directory, number, label, prefix);
	DumpTask task;
	task.sourceKind = DumpTaskSource::Resource;
	task.copyBytes = bytes;
	task.binding.descriptor.structureByteStride = stride;
	const auto parsedIndirectKind = static_cast<DX12CommandBufferReadback::IndirectKind>(indirectKind);
	const auto write = [&](bool asText) {
		const auto name = base + (asText ? L".txt" : L".buf");
		bool skipped = false;
		return PublishNewDumpFile(name, asText ? L"wx" : L"wbx", [&](FILE *file) {
			if (!asText)
				return DX12ResourceDumpFileWriter::WriteBufferFileData(file, task, data);
			if (parsedIndirectKind != DX12CommandBufferReadback::IndirectKind::None &&
				WriteIndirectBufferTextFile(file, data, bytes, stride, parsedIndirectKind, indirectArgsOffset))
				return true;
			return DX12ResourceDumpBufferTextUtils::WriteBufferTextFile(file, task, data);
		}, skipped, captureId, generation) && !skipped;
	};
	const bool binaryOk = !(formats & DX12AnalysisOptions::Binary) || write(false);
	const bool textOk = !(formats & DX12AnalysisOptions::Text) || write(true);
	return binaryOk && textOk;
}

static bool LinkImmediateUpdateIntoDeduped(
	const wchar_t *directory, const std::wstring &linkPath, const std::wstring &dedupedName,
	bool shareDeduped, bool useSymlink, const auto &writeCanonicalFile)
{
	if (!directory || !directory[0] || linkPath.empty() || dedupedName.empty())
		return false;
	wchar_t dedupeDirBuf[MAX_PATH]{};
	if (!DX12ResourceDumpCore::GetDedupedDirectory(directory, shareDeduped, dedupeDirBuf, ARRAYSIZE(dedupeDirBuf)))
		return false;
	const std::wstring dedupePath = std::wstring(dedupeDirBuf) + L"\\" + dedupedName;
	if (GetFileAttributesW(dedupePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
		if (!writeCanonicalFile(dedupePath))
			return false;
	}
	return DX12ResourceDumpFileWriter::CreateDedupedFileLink(linkPath, dedupePath, useSymlink) != nullptr;
}

bool DX12FrameAnalysis::WriteImmediateUpdateBuffer(const wchar_t *prefix, const void *resourcePtr,
	const void *data, UINT64 bytes, unsigned options)
{
	if (!prefix || !data || !bytes || bytes > (64ull << 20))
		return false;
	wchar_t directory[MAX_PATH];
	UINT64 number = 0, captureId = 0;
	if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
		return false;
	const uint32_t hash = DX12ResourceDumpCore::HashBytes(0, data, static_cast<size_t>(bytes));
	wchar_t label[96];
	swprintf_s(label, L"%08x@%p", hash, resourcePtr);
	unsigned formats = options & (DX12AnalysisOptions::BothFormats | DX12AnalysisOptions::Description);
	if (!(formats & DX12AnalysisOptions::BothFormats))
		formats |= DX12AnalysisOptions::BothFormats;
	const bool shareDeduped = (options & DX12AnalysisOptions::ShareDeduped) != 0;
	const bool useSymlink = (options & DX12AnalysisOptions::Symlink) != 0;
	const bool dedupeLinks = shareDeduped || useSymlink;
	bool ok = false;
	if (dedupeLinks) {
		const auto base = CommandDumpBase(directory, number, label, prefix);
		wchar_t hashStem[32];
		swprintf_s(hashStem, L"%08x", hash);
		DumpTask task;
		task.sourceKind = DumpTaskSource::Resource;
		task.copyBytes = bytes;
		const auto emitKind = [&](bool asText) {
			const wchar_t *ext = asText ? L".txt" : L".buf";
			return LinkImmediateUpdateIntoDeduped(
				directory, base + ext, std::wstring(hashStem) + ext, shareDeduped, useSymlink,
				[&](const std::wstring &targetPath) {
					bool skipped = false;
					return PublishNewDumpFile(targetPath, asText ? L"wx" : L"wbx", [&](FILE *file) {
						return asText
							? DX12ResourceDumpBufferTextUtils::WriteBufferTextFile(file, task, data)
							: DX12ResourceDumpFileWriter::WriteBufferFileData(file, task, data);
					}, skipped, captureId, 0) || skipped;
				});
		};
		const bool binaryOk = !(formats & DX12AnalysisOptions::Binary) || emitKind(false);
		const bool textOk = !(formats & DX12AnalysisOptions::Text) || emitKind(true);
		ok = binaryOk && textOk;
	} else {
		ok = WriteCommandBuffer(directory, number, label, formats, data, bytes, 0, captureId, 0, prefix);
	}
	if (options & DX12AnalysisOptions::Description) {
		D3D12_RESOURCE_DESC bufDesc{};
		bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bufDesc.Width = bytes;
		bufDesc.Height = 1;
		bufDesc.DepthOrArraySize = 1;
		bufDesc.MipLevels = 1;
		bufDesc.SampleDesc.Count = 1;
		bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		WriteCommandDescription(directory, number, label, bufDesc, 0, captureId, 0, prefix);
	}
	if (ok) {
		char fields[512];
		sprintf_s(fields, "\"func\":\"DumpOn%S\",\"occurrence\":%llu,\"resource\":\"%p\",\"hash\":\"%08x\",\"bytes\":%llu",
			prefix, static_cast<unsigned long long>(number), resourcePtr, hash, static_cast<unsigned long long>(bytes));
		DX12FrameAnalysisState::LogJsonFields(fields, directory, captureId);
	}
	return ok;
}

bool DX12FrameAnalysis::WriteImmediateUpdateTexture(const wchar_t *prefix, const void *resourcePtr,
	const D3D12_RESOURCE_DESC &desc, const void *srcData, UINT srcRowPitch, unsigned options)
{
	if (!prefix || !srcData || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
		!desc.Width || !desc.Height || !srcRowPitch)
		return false;
	const UINT64 rowBytes = DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, static_cast<UINT>(desc.Width));
	if (!rowBytes || rowBytes > srcRowPitch)
		return false;
	const UINT64 totalBytes = static_cast<UINT64>(desc.Height - 1) * srcRowPitch + rowBytes;
	if (!totalBytes || totalBytes > (64ull << 20))
		return false;
	wchar_t directory[MAX_PATH];
	UINT64 number = 0, captureId = 0;
	if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
		return false;
	const uint32_t hash = DX12ResourceDumpCore::HashBytes(0, srcData, static_cast<size_t>(totalBytes));
	wchar_t label[96];
	swprintf_s(label, L"%08x@%p", hash, resourcePtr);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	fp.Offset = 0;
	fp.Footprint.Format = desc.Format;
	fp.Footprint.Width = static_cast<UINT>(desc.Width);
	fp.Footprint.Height = desc.Height;
	fp.Footprint.Depth = 1;
	fp.Footprint.RowPitch = srcRowPitch;
	unsigned formats = migoto::DefaultFrameAnalysisFormats(options, false, FrameAnalysisOptions::FMT_2D_DDS);
	const bool dedupeLinks = (options & (DX12AnalysisOptions::ShareDeduped | DX12AnalysisOptions::Symlink)) != 0;
	const bool useSymlink = (options & DX12AnalysisOptions::Symlink) != 0;
	bool ok = false;
	if (dedupeLinks) {
		const bool fallback = (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_AUTO)) != 0;
		const bool jpeg = fallback || (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_JPS)) != 0;
		const bool dds = (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_DDS)) != 0 || (!jpeg && !fallback);
		DumpTask task;
		task.isTexture = true;
		task.desc = desc;
		task.desc.MipLevels = 1;
		task.desc.DepthOrArraySize = 1;
		task.dumpMipmaps = false;
		task.copyBytes = totalBytes;
		task.textureLayouts.push_back(fp);
		task.textureRows.push_back(desc.Height);
		task.textureRowSizes.push_back(rowBytes);
		const auto base = CommandDumpBase(directory, number, label, prefix);
		wchar_t hashStem[32];
		swprintf_s(hashStem, L"%08x", hash);
		const auto emitTex = [&](const wchar_t *ext, const auto &encode) {
			const bool shareDeduped = (options & DX12AnalysisOptions::ShareDeduped) != 0;
			return LinkImmediateUpdateIntoDeduped(
				directory, base + ext, std::wstring(hashStem) + ext, shareDeduped, useSymlink,
				[&](const std::wstring &targetPath) {
					bool skipped = false;
					return PublishNewDumpFile(targetPath, L"wbx", [&](FILE *file) {
						return encode(file, task, srcData);
					}, skipped, captureId, 0) || skipped;
				});
		};
		const bool jpegOk = !jpeg || emitTex(L".jpg", WriteCommandJpeg);
		const bool needDds = dds || (fallback && !jpegOk);
		const bool ddsOk = !needDds || emitTex(L".dds", DX12ResourceDumpDdsUtils::WriteTextureFile);
		ok = (jpegOk || fallback) && ddsOk;
	} else {
		ok = WriteCommandTextureReadback(directory, number, label, formats, desc, fp,
			desc.Height, rowBytes, srcData, totalBytes, captureId, 0, prefix);
	}
	if (options & DX12AnalysisOptions::Description)
		WriteCommandDescription(directory, number, label, desc, 0, captureId, 0, prefix);
	if (ok) {
		char fields[512];
		sprintf_s(fields, "\"func\":\"DumpOn%S\",\"occurrence\":%llu,\"resource\":\"%p\",\"hash\":\"%08x\",\"bytes\":%llu",
			prefix, static_cast<unsigned long long>(number), resourcePtr, hash, static_cast<unsigned long long>(totalBytes));
		DX12FrameAnalysisState::LogJsonFields(fields, directory, captureId);
	}
	return ok;
}

static void RecordShaderLocked(
	const D3D12_SHADER_BYTECODE &bytecode, const char *stage,
	UINT64 psoIndex, PsoRecord &pso, DX12PsoShaderInfo &info,
	std::shared_ptr<DX12TessellationAndGeometryShaders> *extra = nullptr,
	std::vector<ShaderRecord> *newlyAdded = nullptr)
{
	if (!bytecode.pShaderBytecode || bytecode.BytecodeLength == 0)
		return;

	const uint64_t hash = DX12ModHashShaderBytecode(bytecode.pShaderBytecode, bytecode.BytecodeLength);
	std::string key = MakeShaderKey(stage, hash);
	pso.shaders.push_back(key);
	std::string *model = nullptr;
	if (!strcmp(stage, "vs")) {
		info.hasVS = true;
		info.vs = hash;
		model = &info.vsModel;
	} else if (!strcmp(stage, "ps")) {
		info.hasPS = true;
		info.ps = hash;
		model = &info.psModel;
	} else if (!strcmp(stage, "cs")) {
		info.hasCS = true;
		info.cs = hash;
		model = &info.csModel;
	} else if (extra) {
		DX12ShaderIdentity DX12TessellationAndGeometryShaders::*member = nullptr;
		if (!strcmp(stage, "hs"))
			member = &DX12TessellationAndGeometryShaders::hull;
		else if (!strcmp(stage, "ds"))
			member = &DX12TessellationAndGeometryShaders::domain;
		else if (!strcmp(stage, "gs"))
			member = &DX12TessellationAndGeometryShaders::geometry;
		if (member) {
			if (!*extra)
				*extra = std::make_shared<DX12TessellationAndGeometryShaders>();
			auto &entry = (**extra).*member;
			entry.hash = hash;
			model = &entry.model;
		}
	}
	if (model)
		GetShaderModel(bytecode, model);

	auto it = gShaders.find(key);
	if (it == gShaders.end()) {
		ShaderRecord record;
		record.catalogId = gNextShaderCatalogId++;
		record.stage = stage;
		record.hash = hash;
		record.bytecode.resize(bytecode.BytecodeLength);
		memcpy(record.bytecode.data(), bytecode.pShaderBytecode, bytecode.BytecodeLength);
		record.firstPsoIndex = psoIndex;
		record.useCount = 1;
		DX12RegisterShaderResourceLayout(hash, bytecode.pShaderBytecode, bytecode.BytecodeLength);
		const UINT64 assignedCatalogId = record.catalogId;
		auto inserted = gShaders.emplace(key, std::move(record));
		gShaderKeyByCatalogId[assignedCatalogId] = key;
		if (newlyAdded)
			newlyAdded->push_back(inserted.first->second);
	} else {
		it->second.useCount++;
		if (newlyAdded &&
			(it->second.bytecode.size() != bytecode.BytecodeLength ||
			 memcmp(it->second.bytecode.data(), bytecode.pShaderBytecode, bytecode.BytecodeLength) != 0)) {
			ShaderRecord collision;
			collision.stage = stage;
			collision.hash = hash;
			collision.bytecode.resize(bytecode.BytecodeLength);
			memcpy(collision.bytecode.data(), bytecode.pShaderBytecode, bytecode.BytecodeLength);
			collision.firstPsoIndex = psoIndex;
			collision.useCount = 1;
			newlyAdded->push_back(std::move(collision));
		}
	}
}

static std::filesystem::path ShaderDumpPath(const wchar_t *dir, const ShaderRecord &shader, const wchar_t *suffix)
{
	wchar_t name[48];
	swprintf_s(name, L"%016llx-%S%ls", static_cast<unsigned long long>(shader.hash), shader.stage.c_str(), suffix);
	return std::filesystem::path(dir) / name;
}

// Publish the completed dump only if F10 or the user has not installed a fix.
static bool WriteNewDumpFile(const std::filesystem::path &path, const void *data, size_t size, bool &skipped)
{
	return PublishNewDumpFile(path.native(), L"wbx", [&](FILE *file) {
		return fwrite(data, 1, size, file) == size;
	}, skipped);
}

static bool HaveDumpFile(const std::filesystem::path &path)
{
	const auto attributes = GetFileAttributesW(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static bool FileMatchesBytes(const std::filesystem::path &path, const std::vector<uint8_t> &expected)
{
	FILE *file = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
	if (!file)
		return false;
	fseek(file, 0, SEEK_END);
	const long size = ftell(file);
	fseek(file, 0, SEEK_SET);
	if (size < 0 || static_cast<size_t>(size) != expected.size()) {
		fclose(file);
		return false;
	}
	if (expected.empty()) {
		fclose(file);
		return true;
	}
	std::vector<uint8_t> disk(expected.size());
	const size_t read = fread(disk.data(), 1, disk.size(), file);
	fclose(file);
	return read == disk.size() && memcmp(disk.data(), expected.data(), disk.size()) == 0;
}

static bool WriteShaderFile(const wchar_t *dir, const ShaderRecord &record, bool &skipped)
{
	// Match DX11 ExportOrigBinary: if <hash>-<stage>.bin exists with different bytes
	// (a hash collision), disambiguate as _1.bin, _2.bin, ... instead of dropping it.
	for (int collisionIndex = 0; collisionIndex < 1000; ++collisionIndex) {
		std::filesystem::path path;
		if (collisionIndex == 0) {
			path = ShaderDumpPath(dir, record, L".bin");
		} else {
			wchar_t suffix[32];
			swprintf_s(suffix, L"_%d.bin", collisionIndex);
			path = ShaderDumpPath(dir, record, suffix);
		}
		if (HaveDumpFile(path)) {
			if (FileMatchesBytes(path, record.bytecode)) {
				skipped = true;
				return true;
			}
			continue;
		}
		bool raceSkipped = false;
		const bool ok = WriteNewDumpFile(path, record.bytecode.data(), record.bytecode.size(), raceSkipped);
		if (!raceSkipped) {
			skipped = false;
			return ok;
		}
		if (FileMatchesBytes(path, record.bytecode)) {
			skipped = true;
			return true;
		}
	}
	skipped = false;
	return false;
}

static bool EnsureD3DDisassemble()
{
	if (gD3DDisassemble)
		return true;

	if (!gD3DCompiler) {
		wchar_t path[MAX_PATH];
		if (GetSystemDirectoryW(path, MAX_PATH)) {
			PathAppendW(path, L"d3dcompiler_47.dll");
			gD3DCompiler = LoadLibraryW(path);
		}
		if (!gD3DCompiler)
			gD3DCompiler = LoadLibraryW(L"d3dcompiler_47.dll");
	}

	if (!gD3DCompiler) {
		DX12_LOG_TEXT("Failed to load d3dcompiler_47.dll for shader disassembly, error=%lu\n",
			GetLastError());
		return false;
	}

	gD3DDisassemble = reinterpret_cast<PFN_D3D_DISASSEMBLE>(
		GetProcAddress(gD3DCompiler, "D3DDisassemble"));
	if (!gD3DDisassemble) {
		DX12_LOG_TEXT("Failed to find D3DDisassemble in d3dcompiler_47.dll\n");
		return false;
	}

	return true;
}

DxcCreateInstanceProc DX12DxilToolFactory(bool signingValidator)
{
	static std::mutex mutex;
	static HMODULE module = nullptr;
	static DxcCreateInstanceProc create = nullptr;
	static HMODULE signer = nullptr;
	static DxcCreateInstanceProc sign = nullptr;
	const std::lock_guard lock(mutex);
	if (!module) {
		const wchar_t *sdkPath =
			L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64\\dxcompiler.dll";
		if (PathFileExistsW(sdkPath))
			module = LoadLibraryW(sdkPath);
		if (!module)
			module = LoadLibraryW(L"dxcompiler.dll");
		if (!module) {
			const auto bundled = migoto::ResolveShaderDirectory(DX12RuntimeState::GetModule(), L"dxcompiler.dll");
			module = LoadLibraryW(bundled.c_str());
		}
	}
	if (module && !create)
		create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance"));
	if (!signingValidator || !create)
		return create;
	// A game's DLL search path can contain a different DXC pair. Sign with
	// the dxil.dll beside the renderer/assembler that produced the module.
	if (!signer) {
		const auto paired = migoto::ResolveShaderDirectory(module, L"dxil.dll");
		signer = LoadLibraryW(paired.c_str());
	}
	if (signer && !sign)
		sign = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(signer, "DxcCreateInstance"));
	return sign;
}

static bool IsProcessDllShutdownInProgress() noexcept
{
	using Fn = BOOLEAN(NTAPI *)(void);
	static const Fn fn = []() noexcept -> Fn {
		HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		return ntdll ? reinterpret_cast<Fn>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
	}();
	return fn && fn() != FALSE;
}

struct ThreadLocalDxilCompiler
{
	Microsoft::WRL::ComPtr<IDxcCompiler3> compiler;
	~ThreadLocalDxilCompiler()
	{
		// During ExitProcess / LdrShutdownProcess, dxcompiler.dll (loaded on
		// demand after the proxy) can detach before the proxy's TLS destructors
		// run. Detach without COM Release during process teardown while still
		// releasing normally when worker threads exit during gameplay.
		if (IsProcessDllShutdownInProgress())
			(void)compiler.Detach();
	}
};

static IDxcCompiler3 *DxilDisassembler()
{
	static thread_local ThreadLocalDxilCompiler tlsCompiler;
	if (!tlsCompiler.compiler) {
		const auto create = DX12DxilToolFactory();
		if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&tlsCompiler.compiler))))
			return nullptr;
	}
	return tlsCompiler.compiler.Get();
}

static bool WriteDXBCDisassemblyFile(const std::filesystem::path &path, const ShaderRecord &record,
	bool patchCbOffsets, bool &skipped, bool showCustomData = true)
{
	const auto writeAnnotated = [&](bool expandCustomData) {
		auto bytecode = record.bytecode;
		std::vector<uint8_t> listing;
		return DX12DisassembleDxbc(bytecode, listing, {patchCbOffsets, expandCustomData}) &&
			WriteNewDumpFile(path, listing.data(), listing.size(), skipped);
	};
	if (patchCbOffsets)
		return writeAnnotated(showCustomData);
	if (!EnsureD3DDisassemble())
		return false;

	Microsoft::WRL::ComPtr<ID3DBlob> disassembly;
	const UINT flags = D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS | D3D_DISASM_DISABLE_DEBUG_INFO;
	HRESULT hr = gD3DDisassemble(
		record.bytecode.data(), record.bytecode.size(), flags, nullptr, &disassembly);
	if (FAILED(hr) || !disassembly) {
		DX12_LOG_TEXT("D3DDisassemble failed for %016llx-%s.bin hr=0x%lx\n",
			static_cast<unsigned long long>(record.hash), record.stage.c_str(), hr);
		return false;
	}

	const std::string_view text(static_cast<const char *>(disassembly->GetBufferPointer()), disassembly->GetBufferSize());
	const bool written = (showCustomData && text.find("undecipherable custom data") != text.npos) ?
		writeAnnotated(true) : WriteNewDumpFile(path, text.data(), text.size(), skipped);
	return written;
}

Microsoft::WRL::ComPtr<IDxcBlobUtf8> DX12DisassembleDxil(std::span<const uint8_t> bytecode)
{
	if (bytecode.empty())
		return {};
	auto *compiler = DxilDisassembler();
	if (!compiler)
		return {};
	const DxcBuffer buffer{bytecode.data(), bytecode.size(), DXC_CP_ACP};
	Microsoft::WRL::ComPtr<IDxcResult> result;
	HRESULT hr = compiler->Disassemble(&buffer, IID_PPV_ARGS(&result));
	HRESULT status = E_FAIL;
	Microsoft::WRL::ComPtr<IDxcBlobUtf8> text;
	if (SUCCEEDED(hr) && result) {
		hr = result->GetStatus(&status);
		if (SUCCEEDED(hr) && SUCCEEDED(status))
			hr = result->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&text), nullptr);
	}
	if (FAILED(hr) || !text || !text->GetStringLength()) {
		DX12_LOG_TEXT("DXIL disassembly failed hr=0x%lx status=0x%lx\n", hr, status);
		return {};
	}
	return text;
}

std::string_view DX12DxilDisassemblerVersion()
{
	// Cache only the revision. A failed factory call must remain retryable.
	static std::atomic<const std::string *> cached{nullptr};
	if (const auto *known = cached.load(std::memory_order_acquire))
		return *known;
	auto *compiler = DxilDisassembler();
	if (!compiler)
		return {};
	// Text formatting can change with DXC. Use persistent matches only when
	// the actual renderer identifies its build; otherwise keep process-local results.
	static const std::string revision = [&compiler] {
		Microsoft::WRL::ComPtr<IDxcVersionInfo2> version;
		UINT32 major = 0, minor = 0, count = 0, flags = 0;
		char *commit = nullptr;
		std::string key;
		if (SUCCEEDED(compiler->QueryInterface(IID_PPV_ARGS(&version))) &&
			SUCCEEDED(version->GetVersion(&major, &minor)) && SUCCEEDED(version->GetFlags(&flags)) &&
			SUCCEEDED(version->GetCommitInfo(&count, &commit)) && commit && *commit) {
			key = std::to_string(major) + "." + std::to_string(minor) + "/" + std::to_string(count) + "/" + commit + "/" + std::to_string(flags);
		}
		CoTaskMemFree(commit);
		return key;
	}();
	cached.store(&revision, std::memory_order_release);
	return revision;
}

static bool WriteShaderDisassemblyFileWithSuffix(const wchar_t *dir, const ShaderRecord &record,
	const wchar_t *suffix, bool patchCbOffsets, bool &skipped, bool showCustomData = true)
{
	const auto path = ShaderDumpPath(dir, record, suffix);
	skipped = HaveDumpFile(path);
	if (skipped)
		return true;
	if (ShaderIsDXIL(record)) {
		const auto text = DX12DisassembleDxil(record.bytecode);
		if (!text) {
			DX12_LOG_TEXT("DXIL listing unavailable for %016llx-%s.bin\n",
				static_cast<unsigned long long>(record.hash), record.stage.c_str());
			return false;
		}
		return WriteNewDumpFile(path, text->GetStringPointer(), text->GetStringLength(), skipped);
	}
	return WriteDXBCDisassemblyFile(path, record, patchCbOffsets, skipped, showCustomData);
}

static bool WriteShaderDisassemblyFile(const wchar_t *dir, const ShaderRecord &record, bool patchCbOffsets, bool &skipped)
{
	return WriteShaderDisassemblyFileWithSuffix(dir, record, L".asm.txt", patchCbOffsets, skipped);
}

static bool WriteShaderHlslFile(const wchar_t *dir, const ShaderRecord &record,
	const DX12ShaderExportConfig &config, const std::wstring &overrideDir, bool &skipped)
{
	skipped = false;
	if (config.exportHlsl <= 0 || ShaderIsDXIL(record))
		return false;
	if (!overrideDir.empty() && HaveDumpFile(ShaderDumpPath(overrideDir.c_str(), record, L"_bad.txt"))) {
		skipped = true;
		return true;
	}
	const auto path = ShaderDumpPath(dir, record, L"_replace.txt");
	skipped = HaveDumpFile(path);
	if (skipped)
		return true;
	DX12HlslDecompileOptions opts;
	opts.exportLevel = config.exportHlsl;
	opts.iniParamsRegister = config.iniParamsRegister;
	opts.patchCbOffsets = config.patchCbOffsets;
	opts.showCustomData = config.disassembleUndecipherableCustomData;
	opts.overrideShaderModel = DX12ModGetShaderOverrideModel(record.hash);
	opts.sourcePath = path.native();
	opts.includeMode = config.includeMode;
	opts.autoFix = config.autoFix;
	std::string hlsl;
	std::string diagnostics;
	if (!DX12DecompileDxbcToHlsl(record.bytecode, opts, hlsl, nullptr, &diagnostics)) {
		if (!diagnostics.empty())
			DX12_LOG_TEXT("HLSL decompile skipped for %016llx-%s: %s\n",
				static_cast<unsigned long long>(record.hash), record.stage.c_str(), diagnostics.c_str());
		return false;
	}
	return WriteNewDumpFile(path, hlsl.data(), hlsl.size(), skipped);
}

static void AutoExportNewShaders(const std::vector<ShaderRecord> &shaders, const DX12ShaderExportConfig &config)
{
	if (shaders.empty() || config.cacheDirectory.empty())
		return;
	if (!config.exportBinary && !config.exportShaders && config.exportHlsl <= 0)
		return;
	std::error_code dirError;
	std::filesystem::create_directories(config.cacheDirectory, dirError);
	if (dirError)
		return;
	const std::wstring overrideDir = DX12GetShaderFixesDirectory();
	for (const ShaderRecord &shader : shaders) {
		bool skipped = false;
		if (config.exportBinary)
			WriteShaderFile(config.cacheDirectory.c_str(), shader, skipped);
		if (config.exportShaders)
			WriteShaderDisassemblyFileWithSuffix(config.cacheDirectory.c_str(), shader, L".txt",
				config.patchCbOffsets, skipped, config.disassembleUndecipherableCustomData);
		if (config.exportHlsl >= 1)
			WriteShaderHlslFile(config.cacheDirectory.c_str(), shader, config, overrideDir, skipped);
	}
}

struct ShaderAnalysisRecord
{
	ShaderRecord shader;
	bool dxil = false;
	size_t asmSize = 0;
	UINT cbuffers = 0;
	UINT textures = 0;
	UINT samplers = 0;
	UINT uavs = 0;
	UINT samples = 0;
	UINT textureLoads = 0;
	UINT rawBufferLoads = 0;
	UINT cbufferLoads = 0;
	UINT storeOutputs = 0;
	bool hasDiscard = false;
	bool writesDepth = false;
	std::string tags;
};

struct StageAnalysisStats
{
	UINT shaders = 0;
	UINT dxil = 0;
	UINT dxbc = 0;
	UINT sampled = 0;
	UINT uav = 0;
	UINT discard = 0;
	UINT depth = 0;
	size_t bytecodeBytes = 0;
	size_t asmBytes = 0;
};

static bool ReadTextFile(const wchar_t *path, std::string *text)
{
	if (!text)
		return false;

	const std::unique_ptr<FILE, decltype(&fclose)> file(_wfsopen(path, L"rb", _SH_DENYNO), fclose);
	if (!file || fseek(file.get(), 0, SEEK_END) != 0)
		return false;

	const long size = ftell(file.get());
	if (size < 0 || fseek(file.get(), 0, SEEK_SET) != 0)
		return false;

	std::string bytes(static_cast<size_t>(size), '\0');
	const size_t read = fread(bytes.data(), 1, bytes.size(), file.get());
	if (read != bytes.size() || ferror(file.get())) {
		DX12_LOG("DX12ShaderAnalysis", "event=asm_short_read,path=%S,expected=%zu,read=%zu",
			path, bytes.size(), read);
		return false;
	}
	*text = std::move(bytes);
	return true;
}

static std::string LowerAscii(const std::string &text)
{
	std::string lower = text;
	for (char &ch : lower) {
		if (ch >= 'A' && ch <= 'Z')
			ch = static_cast<char>(ch - 'A' + 'a');
	}
	return lower;
}

static UINT CountSubstring(const std::string &text, const char *needle)
{
	if (!needle || !needle[0])
		return 0;

	UINT count = 0;
	size_t pos = 0;
	const size_t needleLen = strlen(needle);
	while ((pos = text.find(needle, pos)) != std::string::npos) {
		count++;
		pos += needleLen;
	}
	return count;
}

static UINT CountResourceBindingRows(const std::string &lowerText, const char *kind)
{
	UINT count = 0;
	bool inBindings = false;
	size_t pos = 0;
	while (pos < lowerText.size()) {
		size_t end = lowerText.find('\n', pos);
		if (end == std::string::npos)
			end = lowerText.size();
		std::string line = lowerText.substr(pos, end - pos);

		if (line.find("resource bindings:") != std::string::npos)
			inBindings = true;
		else if (inBindings && line.find(kind) != std::string::npos)
			count++;

		pos = end + 1;
	}
	return count;
}

static void AppendTag(std::string *tags, const char *tag)
{
	if (!tags || !tag || !tag[0])
		return;
	if (!tags->empty())
		*tags += "|";
	*tags += tag;
}

static void BuildShaderAnalysisRecord(
	const wchar_t *dir, const ShaderRecord &shader, ShaderAnalysisRecord *analysis)
{
	if (!analysis)
		return;

	analysis->shader = shader;
	analysis->dxil = ShaderIsDXIL(shader);

	const auto asmPath = ShaderDumpPath(dir, shader, L".asm.txt");

	std::string text;
	if (!ReadTextFile(asmPath.c_str(), &text)) {
		AppendTag(&analysis->tags, "asm-read-failed");
		return;
	}
	analysis->asmSize = text.size();

	std::string lower = LowerAscii(text);
	analysis->cbuffers = CountResourceBindingRows(lower, " cbuffer ");
	analysis->textures = CountResourceBindingRows(lower, " texture ");
	analysis->samplers = CountResourceBindingRows(lower, " sampler ");
	analysis->uavs =
		CountResourceBindingRows(lower, " uav ") +
		CountResourceBindingRows(lower, " rw") +
		CountSubstring(lower, "dx.op.bufferstore") +
		CountSubstring(lower, "dx.op.texturestore");
	analysis->samples =
		CountSubstring(lower, "dx.op.sample") +
		CountSubstring(lower, "\nsample") +
		CountSubstring(lower, "\nsample_l") +
		CountSubstring(lower, "\nsample_d");
	analysis->textureLoads =
		CountSubstring(lower, "dx.op.textureload") +
		CountSubstring(lower, "\nld ");
	analysis->rawBufferLoads = CountSubstring(lower, "dx.op.rawbufferload");
	analysis->cbufferLoads =
		CountSubstring(lower, "dx.op.cbufferload") +
		CountSubstring(lower, "cbufferloadlegacy");
	analysis->storeOutputs =
		CountSubstring(lower, "dx.op.storeoutput") +
		CountSubstring(lower, "\nmov o");
	analysis->hasDiscard =
		lower.find("dx.op.discard") != std::string::npos ||
		lower.find("\ndiscard") != std::string::npos;
	analysis->writesDepth =
		lower.find("sv_depth") != std::string::npos ||
		lower.find("depthoutput=1") != std::string::npos;

	AppendTag(&analysis->tags, analysis->dxil ? "dxil" : "dxbc");
	AppendTag(&analysis->tags, shader.stage.c_str());
	if (analysis->samples)
		AppendTag(&analysis->tags, "samples-texture");
	if (analysis->textureLoads || analysis->rawBufferLoads)
		AppendTag(&analysis->tags, "loads-resource");
	if (analysis->cbufferLoads || analysis->cbuffers)
		AppendTag(&analysis->tags, "uses-cbuffer");
	if (analysis->uavs)
		AppendTag(&analysis->tags, "writes-uav");
	if (analysis->storeOutputs)
		AppendTag(&analysis->tags, "writes-output");
	if (analysis->hasDiscard)
		AppendTag(&analysis->tags, "discard");
	if (analysis->writesDepth)
		AppendTag(&analysis->tags, "depth");
	if (lower.find("canvas") != std::string::npos || lower.find("atlas_texture") != std::string::npos)
		AppendTag(&analysis->tags, "ui-canvas-candidate");
	if (analysis->asmSize > 100000)
		AppendTag(&analysis->tags, "large");
}

static int StageIndex(const std::string &stage)
{
	if (stage == "vs")
		return 0;
	if (stage == "ps")
		return 1;
	if (stage == "cs")
		return 2;
	return 3;
}

static void WriteShaderAnalysisFile(
	const wchar_t *dir, const std::vector<ShaderRecord> &shaders,
	const std::vector<PsoRecord> &psos)
{
	std::vector<ShaderAnalysisRecord> analyses;
	analyses.reserve(shaders.size());
	for (const ShaderRecord &shader : shaders) {
		ShaderAnalysisRecord analysis;
		BuildShaderAnalysisRecord(dir, shader, &analysis);
		analyses.push_back(std::move(analysis));
	}

	std::sort(analyses.begin(), analyses.end(),
		[](const ShaderAnalysisRecord &a, const ShaderAnalysisRecord &b) {
			int stageA = StageIndex(a.shader.stage);
			int stageB = StageIndex(b.shader.stage);
			if (stageA != stageB)
				return stageA < stageB;
			return a.shader.hash < b.shader.hash;
		});

	StageAnalysisStats stageStats[4] = {};
	UINT dxilCount = 0;
	UINT dxbcCount = 0;
	UINT sampledCount = 0;
	UINT uavCount = 0;
	UINT discardCount = 0;
	UINT depthCount = 0;
	for (const ShaderAnalysisRecord &analysis : analyses) {
		int idx = StageIndex(analysis.shader.stage);
		if (idx < 0 || idx > 3)
			idx = 3;
		StageAnalysisStats &stats = stageStats[idx];
		stats.shaders++;
		stats.bytecodeBytes += analysis.shader.bytecode.size();
		stats.asmBytes += analysis.asmSize;
		if (analysis.dxil) {
			stats.dxil++;
			dxilCount++;
		} else {
			stats.dxbc++;
			dxbcCount++;
		}
		if (analysis.samples) {
			stats.sampled++;
			sampledCount++;
		}
		if (analysis.uavs) {
			stats.uav++;
			uavCount++;
		}
		if (analysis.hasDiscard) {
			stats.discard++;
			discardCount++;
		}
		if (analysis.writesDepth) {
			stats.depth++;
			depthCount++;
		}
	}

	const auto path = std::filesystem::path(dir) / L"ShaderAnalysis.txt";
	FILE *file = _wfsopen(path.c_str(), L"w", _SH_DENYNO);
	if (!file)
		return;

	fprintf(file, "DX12 Shader Analysis\n");
	fprintf(file, "====================\n");
	fprintf(file, "shaders=%zu psos=%zu dxil=%u dxbc=%u sampled=%u uav=%u discard=%u depth=%u\n\n",
		analyses.size(), psos.size(), dxilCount, dxbcCount,
		sampledCount, uavCount, discardCount, depthCount);

	const char *stageNames[] = { "vs", "ps", "cs", "other" };
	fprintf(file, "Stage Summary\n");
	fprintf(file, "stage,shaders,dxil,dxbc,bytecode_bytes,asm_bytes,sampled,uav,discard,depth\n");
	for (int i = 0; i < 4; ++i) {
		const StageAnalysisStats &stats = stageStats[i];
		if (!stats.shaders)
			continue;
		fprintf(file, "%s,%u,%u,%u,%zu,%zu,%u,%u,%u,%u\n",
			stageNames[i], stats.shaders, stats.dxil, stats.dxbc,
			stats.bytecodeBytes, stats.asmBytes, stats.sampled,
			stats.uav, stats.discard, stats.depth);
	}

	std::vector<ShaderAnalysisRecord> bySize = analyses;
	std::sort(bySize.begin(), bySize.end(),
		[](const ShaderAnalysisRecord &a, const ShaderAnalysisRecord &b) {
			return a.asmSize > b.asmSize;
		});

	fprintf(file, "\nLargest ASM Files\n");
	fprintf(file, "hash,stage,asm_size,bytecode_size,tags\n");
	for (size_t i = 0; i < bySize.size() && i < 20; ++i) {
		const ShaderAnalysisRecord &analysis = bySize[i];
		fprintf(file, "%016llx,%s,%zu,%zu,%s\n",
			static_cast<unsigned long long>(analysis.shader.hash),
			analysis.shader.stage.c_str(),
			analysis.asmSize,
			analysis.shader.bytecode.size(),
			analysis.tags.c_str());
	}

	fprintf(file, "\nShader Details\n");
	fprintf(file,
		"hash,stage,container,size,asm_size,uses,first_pso,cbuffers,textures,samplers,uavs,"
		"samples,texture_loads,raw_buffer_loads,cbuffer_loads,store_outputs,discard,depth,tags,file,asm_file\n");
	for (const ShaderAnalysisRecord &analysis : analyses) {
		fprintf(file,
			"%016llx,%s,%s,%zu,%zu,%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s,%016llx-%s.bin,%016llx-%s.asm.txt\n",
			static_cast<unsigned long long>(analysis.shader.hash),
			analysis.shader.stage.c_str(),
			analysis.dxil ? "dxil" : "dxbc",
			analysis.shader.bytecode.size(),
			analysis.asmSize,
			static_cast<unsigned long long>(analysis.shader.useCount),
			static_cast<unsigned long long>(analysis.shader.firstPsoIndex),
			analysis.cbuffers,
			analysis.textures,
			analysis.samplers,
			analysis.uavs,
			analysis.samples,
			analysis.textureLoads,
			analysis.rawBufferLoads,
			analysis.cbufferLoads,
			analysis.storeOutputs,
			analysis.hasDiscard ? 1 : 0,
			analysis.writesDepth ? 1 : 0,
			analysis.tags.c_str(),
			static_cast<unsigned long long>(analysis.shader.hash),
			analysis.shader.stage.c_str(),
			static_cast<unsigned long long>(analysis.shader.hash),
			analysis.shader.stage.c_str());
	}
	fclose(file);

	{
		char name[512];
		DX12JsonUtils::EscapeWString(name, sizeof(name), path.c_str());
		DX12FrameAnalysis::LogJsonFunc("ShaderAnalysisWritten", "\"path\":%s,\"entries\":%zu", name, analyses.size());
	}
}

static bool WritePsoResourceSummaryFile(
	const wchar_t *dir, const std::vector<ShaderRecord> &shaders,
	const std::vector<PsoRecord> &psos)
{
	if (!dir)
		return false;

	std::unordered_map<std::string, ShaderAnalysisRecord> analysesByKey;
	analysesByKey.reserve(shaders.size());
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryBuildShaderAnalyses",
		"\"shaders\":%zu", shaders.size());
	for (const ShaderRecord &shader : shaders) {
		ShaderAnalysisRecord analysis;
		BuildShaderAnalysisRecord(dir, shader, &analysis);
		analysesByKey.emplace(MakeShaderKey(shader.stage.c_str(), shader.hash), std::move(analysis));
	}
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryShaderAnalysesReady",
		"\"entries\":%zu", analysesByKey.size());

	std::vector<DX12RootSignatureSummary> rootSignatures;
	std::vector<DX12DescriptorSummary> descriptors;
	std::vector<DX12PsoRootSummary> psoRoots;
	DX12GetResourceMetadataSnapshot(&rootSignatures, &descriptors, &psoRoots);
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryMetadataReady",
		"\"roots\":%zu,\"descriptors\":%zu,\"psoRoots\":%zu",
		rootSignatures.size(), descriptors.size(), psoRoots.size());

	std::unordered_map<ID3D12RootSignature*, DX12RootSignatureSummary> rootsByPtr;
	rootsByPtr.reserve(rootSignatures.size());
	for (const DX12RootSignatureSummary &root : rootSignatures) {
		if (root.rootSignature && rootsByPtr.find(root.rootSignature) == rootsByPtr.end())
			rootsByPtr.emplace(root.rootSignature, root);
	}

	std::unordered_map<UINT64, DX12PsoRootSummary> psoRootsByIndex;
	psoRootsByIndex.reserve(psoRoots.size());
	for (const DX12PsoRootSummary &root : psoRoots)
		psoRootsByIndex[root.psoIndex] = root;
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryLookupReady",
		"\"roots\":%zu,\"psoRoots\":%zu",
		rootsByPtr.size(), psoRootsByIndex.size());

	UINT64 totalCBV = 0;
	UINT64 totalSRV = 0;
	UINT64 totalUAV = 0;
	UINT64 totalRTV = 0;
	UINT64 totalDSV = 0;
	UINT64 totalSampler = 0;
	UINT64 totalTexture2D = 0;
	UINT64 totalBuffer = 0;
	for (const DX12DescriptorSummary &descriptor : descriptors) {
		if (descriptor.kind == "CBV")
			totalCBV++;
		else if (descriptor.kind == "SRV")
			totalSRV++;
		else if (descriptor.kind == "UAV")
			totalUAV++;
		else if (descriptor.kind == "RTV")
			totalRTV++;
		else if (descriptor.kind == "DSV")
			totalDSV++;
		else if (descriptor.kind == "Sampler")
			totalSampler++;

		if (descriptor.hasResourceDesc) {
			if (descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
				totalTexture2D++;
			else if (descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
				totalBuffer++;
		}
	}
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryDescriptorInventory",
		"\"cbv\":%llu,\"srv\":%llu,\"uav\":%llu,\"rtv\":%llu,\"dsv\":%llu,\"sampler\":%llu,\"texture2d\":%llu,\"buffer\":%llu",
		static_cast<unsigned long long>(totalCBV),
		static_cast<unsigned long long>(totalSRV),
		static_cast<unsigned long long>(totalUAV),
		static_cast<unsigned long long>(totalRTV),
		static_cast<unsigned long long>(totalDSV),
		static_cast<unsigned long long>(totalSampler),
		static_cast<unsigned long long>(totalTexture2D),
		static_cast<unsigned long long>(totalBuffer));

	const auto path = std::filesystem::path(dir) / L"PsoResourceSummaryDX12.txt";
	FILE *file = _wfsopen(path.c_str(), L"w", _SH_DENYNO);
	if (!file)
		return false;
	char name[512];
	DX12JsonUtils::EscapeWString(name, sizeof(name), path.c_str());
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryFileOpened", "\"path\":%s", name);

	fprintf(file, "DX12 PSO Resource Summary\n");
	fprintf(file, "=========================\n");
	fprintf(file,
		"psos=%zu shaders=%zu root_signatures=%zu descriptors=%zu cbv=%llu srv=%llu uav=%llu rtv=%llu dsv=%llu sampler=%llu texture2d=%llu buffer=%llu\n\n",
		psos.size(),
		shaders.size(),
		rootSignatures.size(),
		descriptors.size(),
		static_cast<unsigned long long>(totalCBV),
		static_cast<unsigned long long>(totalSRV),
		static_cast<unsigned long long>(totalUAV),
		static_cast<unsigned long long>(totalRTV),
		static_cast<unsigned long long>(totalDSV),
		static_cast<unsigned long long>(totalSampler),
		static_cast<unsigned long long>(totalTexture2D),
		static_cast<unsigned long long>(totalBuffer));

	fprintf(file, "PSO Summary\n");
	fprintf(file,
		"pso,kind,pipeline_state,root_signature,root_hash,root_size,shaders,shader_tags,cbuffers,textures,samplers,uavs,samples,texture_loads,raw_buffer_loads,cbuffer_loads,store_outputs,discard,depth,candidate\n");

	size_t psoRows = 0;
	for (const PsoRecord &pso : psos) {
		DX12PsoRootSummary psoRoot;
		auto psoRootIt = psoRootsByIndex.find(pso.index);
		if (psoRootIt != psoRootsByIndex.end())
			psoRoot = psoRootIt->second;

		DX12RootSignatureSummary root;
		auto rootIt = rootsByPtr.find(psoRoot.rootSignature);
		if (rootIt != rootsByPtr.end())
			root = rootIt->second;

		UINT cbuffers = 0;
		UINT textures = 0;
		UINT samplers = 0;
		UINT uavs = 0;
		UINT samples = 0;
		UINT textureLoads = 0;
		UINT rawBufferLoads = 0;
		UINT cbufferLoads = 0;
		UINT storeOutputs = 0;
		bool hasDiscard = false;
		bool writesDepth = false;
		bool hasVS = false;
		bool hasPS = false;
		bool hasCS = false;
		bool hasUiTag = false;
		bool hasLarge = false;
		std::string shaderList;
		std::string tagList;
		std::unordered_set<std::string> uniqueTags;

		for (size_t i = 0; i < pso.shaders.size(); ++i) {
			if (i)
				shaderList += ";";
			shaderList += pso.shaders[i];

			auto analysisIt = analysesByKey.find(pso.shaders[i]);
			if (analysisIt == analysesByKey.end())
				continue;
			const ShaderAnalysisRecord &analysis = analysisIt->second;
			cbuffers += analysis.cbuffers;
			textures += analysis.textures;
			samplers += analysis.samplers;
			uavs += analysis.uavs;
			samples += analysis.samples;
			textureLoads += analysis.textureLoads;
			rawBufferLoads += analysis.rawBufferLoads;
			cbufferLoads += analysis.cbufferLoads;
			storeOutputs += analysis.storeOutputs;
			hasDiscard = hasDiscard || analysis.hasDiscard;
			writesDepth = writesDepth || analysis.writesDepth;
			hasVS = hasVS || analysis.shader.stage == "vs";
			hasPS = hasPS || analysis.shader.stage == "ps";
			hasCS = hasCS || analysis.shader.stage == "cs";
			hasUiTag = hasUiTag || analysis.tags.find("ui-canvas-candidate") != std::string::npos;
			hasLarge = hasLarge || analysis.tags.find("large") != std::string::npos;

			size_t tagStart = 0;
			while (tagStart < analysis.tags.size()) {
				size_t tagEnd = analysis.tags.find('|', tagStart);
				if (tagEnd == std::string::npos)
					tagEnd = analysis.tags.size();
				std::string tag = analysis.tags.substr(tagStart, tagEnd - tagStart);
				if (!tag.empty() && uniqueTags.insert(tag).second) {
					if (!tagList.empty())
						tagList += "|";
					tagList += tag;
				}
				tagStart = tagEnd + 1;
			}
		}

		const char *candidate = "other";
		if (hasCS)
			candidate = "compute";
		else if (hasUiTag)
			candidate = "ui-candidate";
		else if (hasPS && (samples || textureLoads))
			candidate = hasDiscard ? "alpha/material-candidate" : "material/postprocess-candidate";
		else if (hasVS && hasPS)
			candidate = "draw-candidate";
		else if (hasLarge)
			candidate = "large-shader-candidate";

		fprintf(file,
			"%llu,%s,%p,%p,%016llx,%zu,%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s\n",
			static_cast<unsigned long long>(pso.index),
			pso.kind.c_str(),
			psoRoot.pipelineState,
			psoRoot.rootSignature,
			static_cast<unsigned long long>(root.hash),
			root.size,
			shaderList.c_str(),
			tagList.c_str(),
			cbuffers,
			textures,
			samplers,
			uavs,
			samples,
			textureLoads,
			rawBufferLoads,
			cbufferLoads,
			storeOutputs,
			hasDiscard ? 1 : 0,
			writesDepth ? 1 : 0,
			candidate);
		psoRows++;
	}
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryRowsWritten",
		"\"rows\":%zu", psoRows);

	fprintf(file, "\nRoot Signature Usage\n");
	fprintf(file, "root_signature,root_hash,root_size,pso_count,first_pso\n");
	std::unordered_map<ID3D12RootSignature*, UINT> rootUseCount;
	std::unordered_map<ID3D12RootSignature*, UINT64> rootFirstPso;
	for (const DX12PsoRootSummary &psoRoot : psoRoots) {
		rootUseCount[psoRoot.rootSignature]++;
		auto firstIt = rootFirstPso.find(psoRoot.rootSignature);
		if (firstIt == rootFirstPso.end() || psoRoot.psoIndex < firstIt->second)
			rootFirstPso[psoRoot.rootSignature] = psoRoot.psoIndex;
	}
	for (const auto &item : rootUseCount) {
		DX12RootSignatureSummary root;
		auto rootIt = rootsByPtr.find(item.first);
		if (rootIt != rootsByPtr.end())
			root = rootIt->second;
		fprintf(file, "%p,%016llx,%zu,%u,%llu\n",
			item.first,
			static_cast<unsigned long long>(root.hash),
			root.size,
			item.second,
			static_cast<unsigned long long>(rootFirstPso[item.first]));
	}
	DX12FrameAnalysis::LogJsonFunc("PsoSummaryRootUsageWritten",
		"\"rows\":%zu", rootUseCount.size());

	fprintf(file, "\nDescriptor Inventory\n");
	fprintf(file, "kind,count\n");
	fprintf(file, "CBV,%llu\n", static_cast<unsigned long long>(totalCBV));
	fprintf(file, "SRV,%llu\n", static_cast<unsigned long long>(totalSRV));
	fprintf(file, "UAV,%llu\n", static_cast<unsigned long long>(totalUAV));
	fprintf(file, "RTV,%llu\n", static_cast<unsigned long long>(totalRTV));
	fprintf(file, "DSV,%llu\n", static_cast<unsigned long long>(totalDSV));
	fprintf(file, "Sampler,%llu\n", static_cast<unsigned long long>(totalSampler));

	const bool written = !ferror(file);
	if (fclose(file) || !written)
		return false;
	DX12FrameAnalysis::LogJsonFunc("PsoResourceSummaryWritten",
		"\"path\":%s,\"psos\":%zu,\"roots\":%zu,\"descriptors\":%zu",
		name, psos.size(), rootSignatures.size(), descriptors.size());
	return true;
}

static bool TryWritePsoResourceSummaryFile(
	const wchar_t *dir, const std::vector<ShaderRecord> &shaders,
	const std::vector<PsoRecord> &psos)
{
	bool ok = true;
	__try {
		ok = WritePsoResourceSummaryFile(dir, shaders, psos);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
		DX12_LOG_TEXT("PSO resource summary skipped after exception=0x%lx\n",
			GetExceptionCode());
	}
	return ok;
}

static DX12FrameAnalysisDumpResult TryDumpBindingTrace(const wchar_t *dir)
{
	DX12FrameAnalysisDumpResult result;
	if (!dir) {
		result.reason = "missing_directory";
		return result;
	}
	__try {
		result = DX12BindingFrameExport::WriteBindingTrace();
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		const DWORD exceptionCode = GetExceptionCode();
		result.ok = false;
		result.failed = 1;
		result.reason = "exception";
		DX12FrameAnalysis::LogJsonFunc("BindingTraceException",
			"\"exception\":\"0x%lx\",\"reason\":\"binding_trace_calls\"",
			exceptionCode);
		DX12_LOG_TEXT("Binding trace skipped after exception=0x%lx\n",
			exceptionCode);
	}
	return result;
}

static DX12FrameAnalysisDumpResult TryDumpCurrentFrameResources(const wchar_t *dir, UINT64 captureId)
{
	DX12FrameAnalysisDumpResult result;
	__try {
		result = DX12ResourceDump::DumpCurrentFrameResources(dir, captureId);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		const DWORD exceptionCode = GetExceptionCode();
		result.ok = false;
		result.failed = 1;
		result.reason = "exception";
		DX12FrameAnalysis::LogJsonFunc("ResourceDumpException",
			"\"exception\":\"0x%lx\",\"reason\":\"current_frame_resource_files\"",
			exceptionCode);
		DX12_LOG_TEXT("Current-frame resource files skipped after exception=0x%lx\n",
			exceptionCode);
	}
	return result;
}

static const char *PipelineStateStreamShaderStage(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type)
{
	switch (type) {
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
		return "vs";
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
		return "ps";
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
		return "ds";
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
		return "hs";
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
		return "gs";
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
		return "cs";
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
		return "as";
	case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
		return "ms";
	default:
		return nullptr;
	}
}


bool DX12RecordGraphicsPipelineState(
	ID3D12PipelineState *pipelineState, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc)
{
	if (!desc)
		return false;
	DX12CollectRetiredPipelines();

	const DX12ShaderExportConfig exportConfig = DX12GetShaderExportConfig();
	const bool wantsAutoExport = !exportConfig.cacheDirectory.empty() &&
		(exportConfig.exportBinary || exportConfig.exportShaders || exportConfig.exportHlsl >= 1);
	std::vector<ShaderRecord> newlyAdded;
	std::vector<ShaderRecord> *collect = wantsAutoExport ? &newlyAdded : nullptr;

	AcquireSRWLockExclusive(&gDumpLock);
	UINT64 psoIndex = ++gPsoSerial;
	PsoRecord pso;
	DX12PsoShaderInfo info = {};
	std::shared_ptr<DX12TessellationAndGeometryShaders> extra;
	info.psoIndex = psoIndex;
	pso.kind = "graphics";
	pso.index = psoIndex;
	DX12RecordPsoRootSignature(psoIndex, pso.kind.c_str(), pipelineState, desc->pRootSignature);
	RecordShaderLocked(desc->VS, "vs", psoIndex, pso, info, nullptr, collect);
	RecordShaderLocked(desc->PS, "ps", psoIndex, pso, info, nullptr, collect);
	RecordShaderLocked(desc->DS, "ds", psoIndex, pso, info, &extra, collect);
	RecordShaderLocked(desc->HS, "hs", psoIndex, pso, info, &extra, collect);
	RecordShaderLocked(desc->GS, "gs", psoIndex, pso, info, &extra, collect);
	info.extraGraphics = std::move(extra);
	RecordPsoInputLayoutLocked(psoIndex, desc->InputLayout);
	const size_t shadersInPso = pso.shaders.size();
	gPsos.push_back(std::move(pso));
	RecordPsoShaderSummaryLocked(info);
	const bool tracked = DX12TrackPipelineLifetimeLocked(pipelineState, psoIndex);
	if (pipelineState)
		gPsoShaderInfo[pipelineState] = info;
	UINT64 shaderCount = gShaders.size();
	UINT64 psoCount = gPsos.size();
	ReleaseSRWLockExclusive(&gDumpLock);
	if (!tracked)
		DX12DiscardUntrackedPipeline(pipelineState, psoIndex);
	if (!newlyAdded.empty())
		AutoExportNewShaders(newlyAdded, exportConfig);

	DX12FrameAnalysis::LogJsonFunc("ID3D12Device::CreateGraphicsPipelineState",
		"\"pso\":%llu,\"shaders\":%llu,\"cachedShaders\":%llu,\"cachedPsos\":%llu",
		static_cast<unsigned long long>(psoIndex),
		static_cast<unsigned long long>(shadersInPso),
		static_cast<unsigned long long>(shaderCount),
		static_cast<unsigned long long>(psoCount));
	if (!DX12ShaderDumpIsBusy())
		DX12OverlayStatusState::SetStatusOnce(L"3DMigoto DX12 hook alive | cached shaders ready");
	return tracked;
}

bool DX12RecordComputePipelineState(
	ID3D12PipelineState *pipelineState, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc)
{
	if (!desc)
		return false;
	DX12CollectRetiredPipelines();

	const DX12ShaderExportConfig exportConfig = DX12GetShaderExportConfig();
	const bool wantsAutoExport = !exportConfig.cacheDirectory.empty() &&
		(exportConfig.exportBinary || exportConfig.exportShaders || exportConfig.exportHlsl >= 1);
	std::vector<ShaderRecord> newlyAdded;
	std::vector<ShaderRecord> *collect = wantsAutoExport ? &newlyAdded : nullptr;

	AcquireSRWLockExclusive(&gDumpLock);
	UINT64 psoIndex = ++gPsoSerial;
	PsoRecord pso;
	DX12PsoShaderInfo info = {};
	info.psoIndex = psoIndex;
	pso.kind = "compute";
	pso.index = psoIndex;
	DX12RecordPsoRootSignature(psoIndex, pso.kind.c_str(), pipelineState, desc->pRootSignature);
	RecordShaderLocked(desc->CS, "cs", psoIndex, pso, info, nullptr, collect);
	gPsos.push_back(std::move(pso));
	RecordPsoShaderSummaryLocked(info);
	const bool tracked = DX12TrackPipelineLifetimeLocked(pipelineState, psoIndex);
	if (pipelineState)
		gPsoShaderInfo[pipelineState] = info;
	UINT64 shaderCount = gShaders.size();
	UINT64 psoCount = gPsos.size();
	ReleaseSRWLockExclusive(&gDumpLock);
	if (!tracked)
		DX12DiscardUntrackedPipeline(pipelineState, psoIndex);
	if (!newlyAdded.empty())
		AutoExportNewShaders(newlyAdded, exportConfig);

	DX12FrameAnalysis::LogJsonFunc("ID3D12Device::CreateComputePipelineState",
		"\"pso\":%llu,\"cachedShaders\":%llu,\"cachedPsos\":%llu",
		static_cast<unsigned long long>(psoIndex),
		static_cast<unsigned long long>(shaderCount),
		static_cast<unsigned long long>(psoCount));
	if (!DX12ShaderDumpIsBusy())
		DX12OverlayStatusState::SetStatusOnce(L"3DMigoto DX12 hook alive | cached shaders ready");
	return tracked;
}

void DX12RecordPipelineStateStream(
	ID3D12PipelineState *pipelineState, const D3D12_PIPELINE_STATE_STREAM_DESC *desc)
{
	if (!desc || !desc->pPipelineStateSubobjectStream || desc->SizeInBytes == 0)
		return;

	DX12CollectRetiredPipelines();
	const DX12ShaderExportConfig exportConfig = DX12GetShaderExportConfig();
	const bool wantsAutoExport = !exportConfig.cacheDirectory.empty() &&
		(exportConfig.exportBinary || exportConfig.exportShaders || exportConfig.exportHlsl >= 1);
	std::vector<ShaderRecord> newlyAdded;
	std::vector<ShaderRecord> *collect = wantsAutoExport ? &newlyAdded : nullptr;

	const uint8_t *stream = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
	size_t offset = 0;
	size_t shadersInPso = 0;

	AcquireSRWLockExclusive(&gDumpLock);
	UINT64 psoIndex = ++gPsoSerial;
	PsoRecord pso;
	DX12PsoShaderInfo info = {};
	std::shared_ptr<DX12TessellationAndGeometryShaders> extra;
	info.psoIndex = psoIndex;
	pso.kind = "stream";
	pso.index = psoIndex;
	ID3D12RootSignature *rootSignature = nullptr;
	D3D12_INPUT_LAYOUT_DESC inputLayout = {};
	bool hasInputLayout = false;

	while (offset < desc->SizeInBytes) {
		dx12stream::Subobject item;
		if (!dx12stream::ReadSubobject(*desc, offset, item)) {
			DX12FrameAnalysis::LogJsonFunc("PipelineStateStreamParseStopped",
				"\"pso\":%llu,\"type\":%d,\"offset\":%zu,\"size\":%zu",
				static_cast<unsigned long long>(psoIndex), static_cast<int>(item.type),
				offset, desc->SizeInBytes);
			break;
		}

		const auto type = item.type;
		const auto payloadOffset = item.payload;
		const char *stage = PipelineStateStreamShaderStage(type);
		if (stage) {
			const D3D12_SHADER_BYTECODE *bytecode =
				reinterpret_cast<const D3D12_SHADER_BYTECODE*>(stream + payloadOffset);
			RecordShaderLocked(*bytecode, stage, psoIndex, pso, info, &extra, collect);
		} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
			rootSignature = *reinterpret_cast<ID3D12RootSignature *const*>(stream + payloadOffset);
		} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
			inputLayout = *reinterpret_cast<const D3D12_INPUT_LAYOUT_DESC*>(stream + payloadOffset);
			hasInputLayout = true;
		}

		offset = item.next;
	}

	info.extraGraphics = std::move(extra);
	shadersInPso = pso.shaders.size();
	DX12RecordPsoRootSignature(psoIndex, pso.kind.c_str(), pipelineState, rootSignature);
	if (hasInputLayout)
		RecordPsoInputLayoutLocked(psoIndex, inputLayout);
	else
		RecordPsoInputLayoutLocked(psoIndex, D3D12_INPUT_LAYOUT_DESC());
	gPsos.push_back(std::move(pso));
	RecordPsoShaderSummaryLocked(info);
	const bool tracked = DX12TrackPipelineLifetimeLocked(pipelineState, psoIndex);
	if (pipelineState)
		gPsoShaderInfo[pipelineState] = info;
	UINT64 shaderCount = gShaders.size();
	UINT64 psoCount = gPsos.size();
	ReleaseSRWLockExclusive(&gDumpLock);
	if (!tracked)
		DX12DiscardUntrackedPipeline(pipelineState, psoIndex);
	if (!newlyAdded.empty())
		AutoExportNewShaders(newlyAdded, exportConfig);

	if (tracked)
		dx12stream::RecordModPipeline(pipelineState, *desc);

	DX12FrameAnalysis::LogJsonFunc("ID3D12Device2::CreatePipelineState",
		"\"pso\":%llu,\"shaders\":%llu,\"cachedShaders\":%llu,\"cachedPsos\":%llu",
		static_cast<unsigned long long>(psoIndex),
		static_cast<unsigned long long>(shadersInPso),
		static_cast<unsigned long long>(shaderCount),
		static_cast<unsigned long long>(psoCount));
	if (!DX12ShaderDumpIsBusy())
		DX12OverlayStatusState::SetStatusOnce(L"3DMigoto DX12 hook alive | cached shaders ready");
}

bool DX12ForgetPipelineShaderInfo(ID3D12PipelineState *pipeline, UINT64 index)
{
	AcquireSRWLockExclusive(&gDumpLock);
	auto it = gPsoShaderInfo.find(pipeline);
	const bool current = it != gPsoShaderInfo.end() && it->second.psoIndex == index;
	if (current)
		gPsoShaderInfo.erase(it);
	ReleaseSRWLockExclusive(&gDumpLock);
	return current;
}

UINT64 DX12GetPipelineIndex(ID3D12PipelineState *pipeline)
{
	AcquireSRWLockShared(&gDumpLock);
	const auto it = gPsoShaderInfo.find(pipeline);
	const UINT64 index = it != gPsoShaderInfo.end() ? it->second.psoIndex : 0;
	ReleaseSRWLockShared(&gDumpLock);
	return index;
}

std::vector<uint8_t> DX12CopyOriginalShaderBytecode(const char *stage, UINT64 hash)
{
	const auto key = MakeShaderKey(stage, hash);
	const auto lock = Microsoft::WRL::Wrappers::SRWLock::LockShared(&gDumpLock);
	if (const auto found = gShaders.find(key); found != gShaders.end())
		return found->second.bytecode;
	return {};
}

bool DX12GetPipelineStateShaderInfo(ID3D12PipelineState *pipelineState, DX12PsoShaderInfo *info)
{
	if (!pipelineState || !info)
		return false;

	AcquireSRWLockShared(&gDumpLock);
	auto it = gPsoShaderInfo.find(pipelineState);
	if (it == gPsoShaderInfo.end()) {
		ReleaseSRWLockShared(&gDumpLock);
		return false;
	}
	*info = it->second;
	ReleaseSRWLockShared(&gDumpLock);
	return true;
}

bool DX12GetPsoShaderSummary(UINT64 psoIndex, DX12PsoShaderSummary *summary)
{
	if (!psoIndex || !summary)
		return false;

	AcquireSRWLockShared(&gDumpLock);
	auto it = gPsoShaderSummaryByIndex.find(psoIndex);
	if (it == gPsoShaderSummaryByIndex.end()) {
		ReleaseSRWLockShared(&gDumpLock);
		return false;
	}
	*summary = it->second;
	ReleaseSRWLockShared(&gDumpLock);
	return true;
}

bool DX12GetPsoInputLayout(UINT64 psoIndex, DX12PsoInputLayoutInfo *layout)
{
	if (!psoIndex || !layout)
		return false;

	AcquireSRWLockShared(&gDumpLock);
	auto it = gPsoInputLayoutByIndex.find(psoIndex);
	if (it == gPsoInputLayoutByIndex.end()) {
		ReleaseSRWLockShared(&gDumpLock);
		return false;
	}
	*layout = it->second;
	ReleaseSRWLockShared(&gDumpLock);
	return true;
}


static void SnapshotShadersAndPsos(std::vector<ShaderRecord> *shaders, std::vector<PsoRecord> *psos)
{
	if (!shaders || !psos)
		return;

	AcquireSRWLockShared(&gDumpLock);
	*psos = gPsos;
	shaders->clear();
	shaders->reserve(gShaders.size());
	for (const auto &item : gShaders)
		shaders->push_back(item.second);
	ReleaseSRWLockShared(&gDumpLock);
}

static void SnapshotFrameShadersAndPsos(
	const std::vector<DX12PsoShaderInfo> &frameInfos,
	std::vector<ShaderRecord> *shaders, std::vector<PsoRecord> *psos)
{
	if (!shaders || !psos)
		return;

	shaders->clear();
	psos->clear();
	std::unordered_set<UINT64> framePsoIndexes;
	std::unordered_set<std::string> shaderKeys;
	for (const auto &info : frameInfos) {
		framePsoIndexes.insert(info.psoIndex);
		info.VisitGraphics([&](const char *stage, UINT64 hash, const std::string &) {
			shaderKeys.insert(MakeShaderKey(stage, hash));
		});
		if (info.hasCS)
			shaderKeys.insert(MakeShaderKey("cs", info.cs));
	}

	AcquireSRWLockShared(&gDumpLock);
	for (const PsoRecord &pso : gPsos) {
		if (framePsoIndexes.find(pso.index) == framePsoIndexes.end())
			continue;
		psos->push_back(pso);
		for (const std::string &key : pso.shaders)
			shaderKeys.insert(key);
	}

	shaders->reserve(shaderKeys.size());
	for (const std::string &key : shaderKeys) {
		auto it = gShaders.find(key);
		if (it != gShaders.end())
			shaders->push_back(it->second);
	}

	ReleaseSRWLockShared(&gDumpLock);
}

static void WriteShaderUsageFiles(
	const wchar_t *dir, const std::vector<ShaderRecord> &shaders,
	const std::vector<PsoRecord> &psos)
{
	const auto usagePath = std::filesystem::path(dir) / L"ShaderUsage.txt";
	FILE *usage = _wfsopen(usagePath.c_str(), L"w", _SH_DENYNO);
	if (usage) {
		fprintf(usage, "hash,stage,size,uses,first_pso,file,asm_file\n");
		for (const ShaderRecord &shader : shaders) {
			fprintf(usage, "%016llx,%s,%zu,%llu,%llu,%016llx-%s.bin,%016llx-%s.asm.txt\n",
				static_cast<unsigned long long>(shader.hash),
				shader.stage.c_str(),
				shader.bytecode.size(),
				static_cast<unsigned long long>(shader.useCount),
				static_cast<unsigned long long>(shader.firstPsoIndex),
				static_cast<unsigned long long>(shader.hash),
				shader.stage.c_str(),
				static_cast<unsigned long long>(shader.hash),
				shader.stage.c_str());
		}
		fclose(usage);
	}

	const auto psoPath = std::filesystem::path(dir) / L"pso_log.txt";
	FILE *psoLog = _wfsopen(psoPath.c_str(), L"w", _SH_DENYNO);
	if (psoLog) {
		for (const PsoRecord &pso : psos) {
			fprintf(psoLog, "pso=%llu kind=%s shaders=",
				static_cast<unsigned long long>(pso.index), pso.kind.c_str());
			for (size_t i = 0; i < pso.shaders.size(); ++i)
				fprintf(psoLog, "%s%s", i ? ";" : "", pso.shaders[i].c_str());
			fprintf(psoLog, "\n");
		}
		fclose(psoLog);
	}
}

static const char *UsageXmlTagForStage(const std::string &stage)
{
	if (stage == "vs")
		return "VertexShader";
	if (stage == "hs")
		return "HullShader";
	if (stage == "ds")
		return "DomainShader";
	if (stage == "gs")
		return "GeometryShader";
	if (stage == "ps")
		return "PixelShader";
	if (stage == "cs")
		return "ComputeShader";
	return nullptr;
}

void DX12RecordShaderRuntimeUsage(uint64_t shaderHash, const char *bindPrefix, uint32_t slot, uint32_t resourceHash)
{
	if (!shaderHash || !bindPrefix || !*bindPrefix || !resourceHash)
		return;
	AcquireSRWLockExclusive(&gUsageLock);
	gRuntimeUsageByShader[shaderHash].bindings[{ std::string(bindPrefix), slot }].insert(resourceHash);
	ReleaseSRWLockExclusive(&gUsageLock);
}

void DX12RecordShaderOutputUsage(uint64_t shaderHash, bool isDepth, uint32_t resourceHash)
{
	if (!shaderHash || !resourceHash)
		return;
	AcquireSRWLockExclusive(&gUsageLock);
	auto &rec = gRuntimeUsageByShader[shaderHash];
	if (isDepth)
		rec.depthTargets.insert(resourceHash);
	else
		rec.renderTargets.insert(resourceHash);
	ReleaseSRWLockExclusive(&gUsageLock);
}

void DX12RecordResourceUsageSummary(
	const char *tag, uint32_t resourceHash, uint32_t origHash, bool contaminated, const D3D12_RESOURCE_DESC &desc)
{
	if (!tag || !*tag || !resourceHash)
		return;
	AcquireSRWLockExclusive(&gUsageLock);
	auto &rec = gResourceUsageSummaries[std::string(tag)][resourceHash];
	rec.hash = resourceHash;
	if (origHash)
		rec.origHash = origHash;
	rec.contaminated = rec.contaminated || contaminated;
	if (desc.Width)
		rec.desc = desc;
	ReleaseSRWLockExclusive(&gUsageLock);
}

void DX12ClearShaderRuntimeUsage()
{
	AcquireSRWLockExclusive(&gUsageLock);
	gRuntimeUsageByShader.clear();
	gResourceUsageSummaries.clear();
	ReleaseSRWLockExclusive(&gUsageLock);
}

static size_t CollectUsageShadersForVisibility(
	const DX12PsoShaderInfo &info, bool isCompute, UINT visibility, uint64_t outHashes[6])
{
	size_t count = 0;
	if (isCompute) {
		if (info.hasCS && info.cs)
			outHashes[count++] = info.cs;
		return count;
	}
	const bool all = (visibility == D3D12_SHADER_VISIBILITY_ALL);
	if ((all || visibility == D3D12_SHADER_VISIBILITY_VERTEX) && info.hasVS && info.vs)
		outHashes[count++] = info.vs;
	if ((all || visibility == D3D12_SHADER_VISIBILITY_PIXEL) && info.hasPS && info.ps)
		outHashes[count++] = info.ps;
	if (info.extraGraphics) {
		if ((all || visibility == D3D12_SHADER_VISIBILITY_HULL) && info.extraGraphics->hull.hash)
			outHashes[count++] = info.extraGraphics->hull.hash;
		if ((all || visibility == D3D12_SHADER_VISIBILITY_DOMAIN) && info.extraGraphics->domain.hash)
			outHashes[count++] = info.extraGraphics->domain.hash;
		if ((all || visibility == D3D12_SHADER_VISIBILITY_GEOMETRY) && info.extraGraphics->geometry.hash)
			outHashes[count++] = info.extraGraphics->geometry.hash;
	}
	return count;
}

static uint32_t ComputeFallbackResourceDescHash(const D3D12_RESOURCE_DESC &desc, UINT heapType)
{
	switch (desc.Dimension) {
	case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
		return DX12TextureHashUtils::Dx11StyleTexture1DDescHash(desc, 0);
	case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
		return DX12TextureHashUtils::Dx11StyleTexture2DDescHash(desc, 0);
	case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
		return DX12TextureHashUtils::Dx11StyleTexture3DDescHash(desc, 0);
	case D3D12_RESOURCE_DIMENSION_BUFFER:
		return DX12TextureHashUtils::Dx11StyleBufferDescHash(desc, heapType, 0);
	default:
		return 0;
	}
}

static uint32_t ResolveUsageDescriptorHashAndMeta(
	ID3D12Device *device,
	const DX12DescriptorSummary &summary,
	uint32_t *outOrigHash,
	bool *outContaminated,
	D3D12_RESOURCE_DESC *outDesc)
{
	if (outOrigHash)
		*outOrigHash = 0;
	if (outContaminated)
		*outContaminated = false;
	D3D12_RESOURCE_DESC desc{};
	UINT heapType = static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT);
	if (summary.hasResourceDesc) {
		desc = summary.resourceDesc;
		if (summary.hasResourceHeapType)
			heapType = summary.resourceHeapType;
	} else if (summary.resource) {
		UINT trackedHeap = 0;
		bool hasHeap = false;
		if (DX12LookupTrackedResourceFast(summary.resource, &desc, nullptr, &trackedHeap, &hasHeap, nullptr)) {
			if (hasHeap)
				heapType = trackedHeap;
		} else {
			desc = summary.resource->GetDesc();
		}
	}
	if (outDesc)
		*outDesc = desc;

	uint32_t resHash = 0;
	const bool isTexture = summary.resource &&
		(desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
		 desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
		 desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
	if (isTexture) {
		DX12TryGetTextureHash(summary.resource, &resHash);
		if (!resHash && summary.huntHash)
			resHash = summary.huntHash;
		if (!resHash)
			resHash = ComputeFallbackResourceDescHash(desc, heapType);
		if (!resHash && device)
			resHash = DX12TextureHashUtils::DescriptorHuntHash(device, summary);
	} else {
		if (summary.huntHash)
			resHash = summary.huntHash;
		if (!resHash) {
			const UINT64 fallbackSize = summary.viewSize ? summary.viewSize : desc.Width;
			resHash = DX12HashDescriptorBufferView(&summary, summary.gpuVirtualAddress, fallbackSize);
		}
		if (!resHash && desc.Width)
			resHash = ComputeFallbackResourceDescHash(desc, heapType);
	}
	if (summary.resource) {
		uint32_t contFlags = 0;
		bool cont = false;
		uint32_t origHash = 0;
		if (DX12GetResourceHashContamination(summary.resource, &contFlags, &cont, &origHash)) {
			if (outContaminated)
				*outContaminated = cont;
			if (outOrigHash)
				*outOrigHash = origHash;
		}
	}
	return resHash;
}

static void RecordSingleOutputUsage(
	ID3D12Device *device,
	const uint64_t *stageHashes,
	size_t stageCount,
	SIZE_T cpuHandlePtr,
	const DX12DescriptorSummary *preResolvedSummary,
	bool isDepth)
{
	if (!stageCount)
		return;
	DX12DescriptorSummary summary{};
	bool found = false;
	if (preResolvedSummary && (preResolvedSummary->resource || preResolvedSummary->hasResourceDesc)) {
		summary = *preResolvedSummary;
		found = true;
	} else if (cpuHandlePtr) {
		found = DX12FindDescriptorSummaryByCpuHandle(cpuHandlePtr, &summary) ||
			DX12LookupLightOutputView(cpuHandlePtr, &summary);
	}
	if (!found)
		return;
	uint32_t origHash = 0;
	bool cont = false;
	D3D12_RESOURCE_DESC desc{};
	const uint32_t resHash = ResolveUsageDescriptorHashAndMeta(device, summary, &origHash, &cont, &desc);
	if (!resHash)
		return;
	for (size_t s = 0; s < stageCount; ++s)
		DX12RecordShaderOutputUsage(stageHashes[s], isDepth, resHash);
	DX12RecordResourceUsageSummary(isDepth ? "DepthTarget" : "RenderTarget", resHash, origHash, cont, desc);
}

void DX12RecordDrawOrDispatchRuntimeUsage(
	ID3D12GraphicsCommandList *commandList, DX12SimulateContext *state, bool isCompute)
{
	if (!commandList || !DX12HotPathState::dumpUsageActive.load(std::memory_order_relaxed))
		return;
	if (!state)
		state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!state)
		return;

	ID3D12PipelineState *pso = state->GamePipeline();
	DX12PsoShaderInfo shaderInfo{};
	if (!pso || !DX12GetPipelineStateShaderInfo(pso, &shaderInfo))
		return;

	uint64_t allStageHashes[6]{};
	const size_t allStageCount = CollectUsageShadersForVisibility(
		shaderInfo, isCompute, D3D12_SHADER_VISIBILITY_ALL, allStageHashes);
	if (!allStageCount)
		return;

	ID3D12RootSignature *rootSig = isCompute ? state->computeRootSignature : state->graphicsRootSignature;
	DX12RootSignatureSummary rootSummary{};
	if (rootSig && DX12GetRootSignatureSummary(rootSig, &rootSummary) && rootSummary.parsed) {
		const RootDescriptorState *rootDescs = isCompute ? state->computeRootDescriptors : state->graphicsRootDescriptors;
		const RootTableState *rootTables = isCompute ? state->computeRootTables : state->graphicsRootTables;

		UINT64 heapGpuStart = 0;
		SIZE_T heapCpuStart = 0;
		UINT heapIncrement = 0;
		UINT heapNumDescriptors = 0;
		bool hasBoundHeap = false;
		if (state->runtimeCbvSrvUavHeapResolved && state->runtimeCbvSrvUavHeap.increment) {
			heapGpuStart = state->runtimeCbvSrvUavHeap.gpuStart;
			heapCpuStart = state->runtimeCbvSrvUavHeap.cpuStart;
			heapIncrement = state->runtimeCbvSrvUavHeap.increment;
			heapNumDescriptors = state->runtimeCbvSrvUavHeap.numDescriptors;
			hasBoundHeap = true;
		} else if (state->cbvSrvUavHeap && state->device) {
			heapGpuStart = state->cbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart().ptr;
			heapCpuStart = state->cbvSrvUavHeap->GetCPUDescriptorHandleForHeapStart().ptr;
			heapIncrement = state->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			heapNumDescriptors = state->cbvSrvUavHeap->GetDesc().NumDescriptors;
			hasBoundHeap = (heapIncrement != 0);
		}

		for (const auto &param : rootSummary.parameters) {
			if (param.rootParameterIndex >= MaxRootParameters)
				continue;
			uint64_t visShaders[6]{};
			const size_t visCount = CollectUsageShadersForVisibility(
				shaderInfo, isCompute, param.shaderVisibility, visShaders);
			if (!visCount)
				continue;

			if (param.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
				param.parameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
				param.parameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
				const RootDescriptorState &rd = rootDescs[param.rootParameterIndex];
				if (!rd.valid || !rd.address)
					continue;
				const char *prefix = param.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? "cb" :
					(param.parameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? "t" : "u");
				const char *summaryTag = (param.parameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) ? "UAV" : "Register";
				DX12BufferResourceSummary bufSummary{};
				const bool resolved = DX12ResolveBufferResourceByGpuVa(rd.address, 1, &bufSummary);
				const D3D12_RESOURCE_DESC desc = (resolved && bufSummary.hasResourceDesc) ?
					bufSummary.resourceDesc : D3D12_RESOURCE_DESC{};
				const uint32_t resHash = DX12HashBufferResourceView(
					resolved ? &bufSummary : nullptr, rd.address, desc.Width);
				if (!resHash)
					continue;
				uint32_t contFlags = 0, origHash = 0;
				bool cont = false;
				if (resolved && bufSummary.resource)
					DX12GetResourceHashContamination(bufSummary.resource, &contFlags, &cont, &origHash);
				for (size_t s = 0; s < visCount; ++s)
					DX12RecordShaderRuntimeUsage(visShaders[s], prefix, param.shaderRegister, resHash);
				DX12RecordResourceUsageSummary(summaryTag, resHash, origHash, cont, desc);
				continue;
			}

			if (param.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || param.ranges.empty())
				continue;
			if (param.ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
				continue;

			const RootTableState &rt = rootTables[param.rootParameterIndex];
			if (!rt.valid || !rt.baseDescriptor.ptr)
				continue;

			SIZE_T tableCpuBase = 0;
			UINT64 tableBaseIndex = 0;
			UINT tableIncrement = 0;
			UINT tableHeapCap = 0;
			if (rt.runtimeHeapResolved && rt.runtimeTableCpuStart && rt.runtimeHeapIncrement) {
				tableCpuBase = rt.runtimeTableCpuStart;
				tableBaseIndex = rt.runtimeTableBaseIndex;
				tableIncrement = rt.runtimeHeapIncrement;
				tableHeapCap = rt.runtimeHeapNumDescriptors;
			} else if (hasBoundHeap && rt.baseDescriptor.ptr >= heapGpuStart &&
				(rt.baseDescriptor.ptr - heapGpuStart) % heapIncrement == 0) {
				tableBaseIndex = (rt.baseDescriptor.ptr - heapGpuStart) / heapIncrement;
				tableCpuBase = heapCpuStart + SIZE_T(tableBaseIndex) * heapIncrement;
				tableIncrement = heapIncrement;
				tableHeapCap = heapNumDescriptors;
			} else {
				DX12DescriptorHeapSummary heapSum{};
				if (DX12FindDescriptorHeapByGpuHandle(rt.baseDescriptor, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &heapSum) &&
					heapSum.increment && rt.baseDescriptor.ptr >= heapSum.gpuStart) {
					tableBaseIndex = (rt.baseDescriptor.ptr - heapSum.gpuStart) / heapSum.increment;
					tableCpuBase = heapSum.cpuStart + SIZE_T(tableBaseIndex) * heapSum.increment;
					tableIncrement = heapSum.increment;
					tableHeapCap = heapSum.numDescriptors;
				}
			}
			if (!tableCpuBase || !tableIncrement || tableBaseIndex >= tableHeapCap)
				continue;

			for (const auto &range : param.ranges) {
				if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
					continue;
				const char *prefix = range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? "cb" :
					(range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "t" : "u");
				const char *summaryTag = (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) ? "UAV" : "Register";
				const UINT64 avail = (tableHeapCap > tableBaseIndex + range.effectiveOffset) ?
					(tableHeapCap - tableBaseIndex - range.effectiveOffset) : 0;
				const UINT cap = (range.numDescriptors == UINT_MAX) ? 64u : range.numDescriptors;
				const UINT count = static_cast<UINT>((std::min<UINT64>)(cap, avail));
				for (UINT i = 0; i < count; ++i) {
					const SIZE_T cpuHandle = tableCpuBase + SIZE_T(range.effectiveOffset + i) * tableIncrement;
					DX12DescriptorSummary descSum{};
					if (!DX12FindDescriptorSummaryByCpuHandle(cpuHandle, &descSum))
						continue;
					uint32_t origHash = 0;
					bool cont = false;
					D3D12_RESOURCE_DESC desc{};
					const uint32_t resHash = ResolveUsageDescriptorHashAndMeta(
						state->device, descSum, &origHash, &cont, &desc);
					if (!resHash)
						continue;
					const uint32_t slot = range.baseShaderRegister + i;
					for (size_t s = 0; s < visCount; ++s)
						DX12RecordShaderRuntimeUsage(visShaders[s], prefix, slot, resHash);
					DX12RecordResourceUsageSummary(summaryTag, resHash, origHash, cont, desc);
				}
			}
		}
	}

	if (!isCompute) {
		if (state->inRenderPass) {
			if (const auto &meta = state->callerOutputs.Metadata()) {
				for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
					const DX12OutputDescriptor &out = (*meta)[i];
					if (out.source.ptr || out.tracked) {
						RecordSingleOutputUsage(state->device, allStageHashes, allStageCount,
							out.source.ptr, out.tracked ? &out.descriptor : nullptr, false);
					}
				}
				const DX12OutputDescriptor &dsvOut = (*meta)[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
				if (dsvOut.source.ptr || dsvOut.tracked) {
					RecordSingleOutputUsage(state->device, allStageHashes, allStageCount,
						dsvOut.source.ptr, dsvOut.tracked ? &dsvOut.descriptor : nullptr, true);
				}
			} else {
				if (state->renderPassColorTargetCount > 0 && state->renderPassFirstRtv.ptr) {
					RecordSingleOutputUsage(state->device, allStageHashes, allStageCount,
						state->renderPassFirstRtv.ptr, nullptr, false);
				}
				if (state->renderPassDsv.ptr) {
					RecordSingleOutputUsage(state->device, allStageHashes, allStageCount,
						state->renderPassDsv.ptr, nullptr, true);
				}
			}
		} else {
			const UINT rtCount = (std::min<UINT>)(state->omColorTargetCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
			for (UINT i = 0; i < rtCount; ++i) {
				if (state->omRtvs[i].ptr) {
					RecordSingleOutputUsage(state->device, allStageHashes, allStageCount,
						state->omRtvs[i].ptr, nullptr, false);
				}
			}
			if (state->omDsv.ptr) {
				RecordSingleOutputUsage(state->device, allStageHashes, allStageCount,
					state->omDsv.ptr, nullptr, true);
			}
		}
	}
}

void DX12RecordCopySourceRuntimeUsage(ID3D12Resource *srcResource)
{
	if (!srcResource || !DX12HotPathState::dumpUsageActive.load(std::memory_order_relaxed))
		return;
	ID3D12Resource *rawSrc = DX12WrapperRuntimeUtils::UnwrapResource(srcResource);
	if (!rawSrc)
		return;

	D3D12_RESOURCE_DESC desc{};
	UINT64 gpuVa = 0;
	UINT heapType = static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT);
	bool hasHeap = false;
	if (!DX12LookupTrackedResourceFast(rawSrc, &desc, &gpuVa, &heapType, &hasHeap, nullptr)) {
		desc = rawSrc->GetDesc();
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			gpuVa = rawSrc->GetGPUVirtualAddress();
	}

	uint32_t resHash = 0;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		DX12BufferResourceSummary bufSummary{};
		if (gpuVa && DX12ResolveBufferResourceByGpuVa(gpuVa, desc.Width ? desc.Width : 1, &bufSummary))
			resHash = DX12HashBufferResourceView(&bufSummary, gpuVa, desc.Width);
		if (!resHash)
			resHash = ComputeFallbackResourceDescHash(desc, heapType);
	} else {
		DX12TryGetTextureHash(rawSrc, &resHash);
		if (!resHash)
			resHash = ComputeFallbackResourceDescHash(desc, heapType);
	}
	if (!resHash)
		return;

	uint32_t contFlags = 0, origHash = 0;
	bool cont = false;
	DX12GetResourceHashContamination(rawSrc, &contFlags, &cont, &origHash);
	DX12RecordResourceUsageSummary("CopySource", resHash, origHash, cont, desc);
}

std::vector<uint64_t> DX12GetShaderPeerHashes(const char *stage, uint64_t hash)
{
	std::vector<uint64_t> result;
	if (!stage || !*stage || !hash)
		return result;
	const std::string targetKey = MakeShaderKey(stage, hash);
	std::set<uint64_t> peers;
	AcquireSRWLockShared(&gDumpLock);
	for (const PsoRecord &pso : gPsos) {
		if (pso.shaders.size() < 2)
			continue;
		if (std::find(pso.shaders.begin(), pso.shaders.end(), targetKey) == pso.shaders.end())
			continue;
		for (const std::string &other : pso.shaders) {
			if (other == targetKey)
				continue;
			if (const auto it = gShaders.find(other); it != gShaders.end() && it->second.hash)
				peers.insert(it->second.hash);
		}
	}
	ReleaseSRWLockShared(&gDumpLock);
	result.assign(peers.begin(), peers.end());
	return result;
}

static bool WriteShaderUsageXmlFile(const std::wstring &dir)
{
	if (dir.empty())
		return false;
	std::error_code dirError;
	std::filesystem::create_directories(dir, dirError);
	if (dirError)
		return false;

	std::vector<ShaderRecord> shaders;
	std::vector<PsoRecord> psos;
	SnapshotShadersAndPsos(&shaders, &psos);

	std::unordered_map<uint64_t, ShaderRuntimeUsageRecord> runtimeUsage;
	std::map<std::string, std::map<uint32_t, ResourceUsageSummaryRecord>> resourceSummaries;
	AcquireSRWLockShared(&gUsageLock);
	runtimeUsage = gRuntimeUsageByShader;
	resourceSummaries = gResourceUsageSummaries;
	ReleaseSRWLockShared(&gUsageLock);

	std::unordered_map<std::string, uint64_t> hashByKey;
	hashByKey.reserve(shaders.size());
	for (const ShaderRecord &shader : shaders)
		hashByKey.emplace(MakeShaderKey(shader.stage.c_str(), shader.hash), shader.hash);

	std::unordered_map<std::string, std::set<uint64_t>> peersByKey;
	for (const PsoRecord &pso : psos) {
		if (pso.shaders.size() < 2)
			continue;
		for (const std::string &key : pso.shaders) {
			auto &peers = peersByKey[key];
			for (const std::string &other : pso.shaders) {
				if (other == key)
					continue;
				if (const auto found = hashByKey.find(other); found != hashByKey.end())
					peers.insert(found->second);
			}
		}
	}

	const auto path = (std::filesystem::path(dir) / L"ShaderUsage.txt").native();
	migoto::StagedFile staged;
	FILE *file = nullptr;
	if (staged.Open(&file, path, _wfopen_s, L"wbx") != 0)
		return false;

	const char *stages[] = {"vs", "hs", "ds", "gs", "ps", "cs"};
	for (const char *stage : stages) {
		std::vector<const ShaderRecord *> stageShaders;
		for (const ShaderRecord &shader : shaders) {
			if (shader.stage == stage)
				stageShaders.push_back(&shader);
		}
		std::sort(stageShaders.begin(), stageShaders.end(),
			[](const ShaderRecord *a, const ShaderRecord *b) { return a->hash < b->hash; });
		const char *tag = UsageXmlTagForStage(stage);
		for (const ShaderRecord *shader : stageShaders) {
			fprintf(file, "<%s hash=\"%016llx\" uses=\"%llu\" first_pso=\"%llu\">\n",
				tag, static_cast<unsigned long long>(shader->hash),
				static_cast<unsigned long long>(shader->useCount),
				static_cast<unsigned long long>(shader->firstPsoIndex));
			const std::string key = MakeShaderKey(shader->stage.c_str(), shader->hash);
			if (const auto peerIt = peersByKey.find(key); peerIt != peersByKey.end() && !peerIt->second.empty()) {
				fprintf(file, "  <PeerShaders>");
				for (uint64_t peerHash : peerIt->second)
					fprintf(file, "%016llx ", static_cast<unsigned long long>(peerHash));
				fprintf(file, "</PeerShaders>\n");
			}
			const auto usageIt = runtimeUsage.find(shader->hash);
			std::set<std::pair<std::string, uint32_t>> emittedSlots;
			if (const auto layout = DX12GetShaderResourceLayout(shader->hash)) {
				for (const auto &binding : layout->bindings) {
					const char *elem = binding.bindingClass == dx12_shader_reflection::BindingClass::UAV ? "UAV" : "Register";
					const char *prefix = binding.bindingClass == dx12_shader_reflection::BindingClass::CBV ? "cb" :
						binding.bindingClass == dx12_shader_reflection::BindingClass::SRV ? "t" :
						binding.bindingClass == dx12_shader_reflection::BindingClass::UAV ? "u" : "s";
					const std::pair<std::string, uint32_t> slotKey{ prefix, binding.reg };
					if (usageIt != runtimeUsage.end()) {
						if (const auto bIt = usageIt->second.bindings.find(slotKey);
							bIt != usageIt->second.bindings.end() && !bIt->second.empty()) {
							emittedSlots.insert(slotKey);
							fprintf(file, "  <%s id=\"%s%u\" space=\"%u\" count=\"%u\">",
								elem, prefix, binding.reg, binding.space, binding.count);
							for (uint32_t h : bIt->second)
								fprintf(file, "%08x ", h);
							fprintf(file, "</%s>\n", elem);
							continue;
						}
					}
					fprintf(file, "  <%s id=\"%s%u\" space=\"%u\" count=\"%u\"/>\n",
						elem, prefix, binding.reg, binding.space, binding.count);
				}
			}
			if (usageIt != runtimeUsage.end()) {
				for (const auto &[slotKey, hashes] : usageIt->second.bindings) {
					if (hashes.empty() || emittedSlots.contains(slotKey))
						continue;
					const char *elem = slotKey.first == "u" ? "UAV" : "Register";
					fprintf(file, "  <%s id=\"%s%u\">", elem, slotKey.first.c_str(), slotKey.second);
					for (uint32_t h : hashes)
						fprintf(file, "%08x ", h);
					fprintf(file, "</%s>\n", elem);
				}
				if (!usageIt->second.renderTargets.empty()) {
					fprintf(file, "  <RenderTarget>");
					for (uint32_t h : usageIt->second.renderTargets)
						fprintf(file, "%08x ", h);
					fprintf(file, "</RenderTarget>\n");
				}
				if (!usageIt->second.depthTargets.empty()) {
					fprintf(file, "  <DepthTarget>");
					for (uint32_t h : usageIt->second.depthTargets)
						fprintf(file, "%08x ", h);
					fprintf(file, "</DepthTarget>\n");
				}
			}
			fprintf(file, "</%s>\n", tag);
		}
	}

	// DX11 parity: 5 resource summary sections (RenderTarget, DepthTarget, UAV, Register, CopySource)
	// carrying orig_hash, hash_contaminated, and physical resource metadata.
	const char *resourceTags[] = { "RenderTarget", "DepthTarget", "UAV", "Register", "CopySource" };
	for (const char *resTag : resourceTags) {
		const auto catIt = resourceSummaries.find(resTag);
		if (catIt == resourceSummaries.end() || catIt->second.empty())
			continue;
		for (const auto &[resHash, rec] : catIt->second) {
			fprintf(file, "<%s hash=\"%08x\"", resTag, resHash);
			if (rec.origHash && rec.origHash != resHash)
				fprintf(file, " orig_hash=\"%08x\"", rec.origHash);
			if (rec.contaminated)
				fprintf(file, " hash_contaminated=\"true\"");
			if (rec.desc.Width) {
				if (rec.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
					fprintf(file, " type=\"Buffer\" byte_width=\"%llu\"",
						static_cast<unsigned long long>(rec.desc.Width));
				} else {
					const char *dimName = rec.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? "Texture1D" :
						(rec.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? "Texture3D" : "Texture2D");
					fprintf(file, " type=\"%s\" width=\"%llu\" height=\"%u\" mips=\"%u\" array=\"%u\" format=\"%s\"",
						dimName, static_cast<unsigned long long>(rec.desc.Width), rec.desc.Height,
						static_cast<unsigned>(rec.desc.MipLevels), static_cast<unsigned>(rec.desc.DepthOrArraySize),
						TexFormatStr(rec.desc.Format));
				}
			}
			fprintf(file, "/>\n");
		}
	}

	const bool ok = !ferror(file);
	if (fclose(file) != 0 || !ok)
		return false;
	return staged.Replace(path) == ERROR_SUCCESS;
}

bool DX12DumpShaderUsageToDirectory(const wchar_t *dir)
{
	if (!dir || !*dir)
		return false;
	return WriteShaderUsageXmlFile(std::wstring(dir));
}

bool DX12DumpShaderUsageIfEnabled(const wchar_t *overrideDir)
{
	const DX12ShaderExportConfig config = DX12GetShaderExportConfig();
	if (!config.dumpUsage)
		return false;
	std::wstring dir = (overrideDir && *overrideDir) ? std::wstring(overrideDir) : DX12GetShaderFixesDirectory();
	if (dir.empty())
		dir = config.cacheDirectory;
	return WriteShaderUsageXmlFile(dir);
}

UINT64 DX12FrameAnalysis::EndCapture(UINT64 expected)
{
	const UINT64 session = DX12FrameAnalysisState::EndCapture(expected);
	if (session) {
		const UINT holdFrames = DX12FrameAnalysisState::ConsumeCompletedHoldFrames();
		if (holdFrames > 0) {
			wchar_t notice[128];
			swprintf_s(notice, L"Frame analysis hold mode ended after %u complete frames", holdFrames);
			DX12OverlayStatusState::SetTemporary(notice, 4000);
			DX12_LOG_TEXT("Frame analysis hold mode ended after %u complete frames\n", holdFrames);
		}
	}
	return session;
}

void DX12DumpFrameAnalysis(UINT64 session)
{
	wchar_t dir[MAX_PATH];
	UINT64 captureId = 0;
	if (!DX12FrameAnalysisState::GetPath(dir, ARRAYSIZE(dir), &captureId)) {
		DX12_LOG_TEXT("Failed to resolve DX12 frame analysis directory\n");
		DX12OverlayStatusState::SetStatus(L"F8 frame analysis failed: cannot create directory");
		return;
	}

	if (session != captureId || !DX12FrameAnalysisState::IsCurrent(session))
		return;
	DX12OverlayStatusState::SetStatus(L"F8 frame analysis dumping");

	std::vector<ShaderRecord> shaders;
	std::vector<PsoRecord> psos;
	SnapshotShadersAndPsos(&shaders, &psos);

	DX12_LOG("FrameAnalysisDumpBegin",
		"\"shaders\":%zu,\"psos\":%zu", shaders.size(), psos.size());
	{
		char fields[2160] = "";
		if (DX12JsonUtils::AppendWStringField(fields, sizeof(fields), "dir", dir) &&
		    DX12JsonUtils::AppendRawField(fields, sizeof(fields), "shaders", std::to_string(shaders.size()).c_str()) &&
		    DX12JsonUtils::AppendRawField(fields, sizeof(fields), "psos", std::to_string(psos.size()).c_str())) {
			DX12FrameAnalysis::LogJsonFunc("FrameAnalysisSummary", "%s", fields + 1);
		} else {
			DX12FrameAnalysis::LogJsonFunc("FrameAnalysisSummary",
				"\"shaders\":%zu,\"psos\":%zu,\"dirOmitted\":true", shaders.size(), psos.size());
		}
	}
	DX12BeginFrameAnalysisMetadataCache();
	DX12FrameAnalysisDumpResult bindingTrace;
	DX12FrameAnalysisDumpResult resourceTable;
	DX12FrameAnalysisDumpResult metadata;
	DX12FrameAnalysisDumpResult resourceFiles;
	bool psoSummaryOk = false;
	{
		DX12FrameAnalysis::LogJsonFunc("FrameAnalysisSummarySkipped",
			"\"bindingTrace\":0,\"resourceTable\":1,\"resourceMetadata\":1,\"psoResourceSummary\":1");
		bindingTrace = TryDumpBindingTrace(dir);
		resourceFiles = TryDumpCurrentFrameResources(dir, captureId);
	}
	DX12EndFrameAnalysisMetadataCache();
	DX12FrameAnalysis::FinishCommandReadbacks(dir, captureId);
	DX12DumpShaderUsageToDirectory(dir);
	DX12DumpShaderUsageIfEnabled();

	DX12OverlayStatusState::SetStatus(L"F8 frame analysis complete");
	DX12_LOG("FrameAnalysisDumpComplete",
		"\"shaders\":%zu,\"psos\":%zu,\"bindingTrace\":%u,\"resourceTable\":%u,\"metadata\":%u,\"psoSummary\":%u,\"resourceFiles\":%u,\"resourceFilesRan\":%u,\"resourceFilesCompletedWithoutFailures\":%u,\"bindingTraceWritten\":%zu,\"resourceTableWritten\":%zu,\"metadataWritten\":%zu,\"resourceFilesWritten\":%zu,\"resourceFilesSkipped\":%zu,\"resourceFilesFailed\":%zu",
		shaders.size(), psos.size(),
		bindingTrace.ok ? 1 : 0,
		resourceTable.ok ? 1 : 0,
		metadata.ok ? 1 : 0,
		psoSummaryOk ? 1 : 0,
		resourceFiles.ok ? 1 : 0,
		(resourceFiles.written || resourceFiles.skipped || resourceFiles.failed) ? 1 : 0,
		resourceFiles.ok ? 1 : 0,
		bindingTrace.written,
		resourceTable.written,
		metadata.written,
		resourceFiles.written,
		resourceFiles.skipped,
		resourceFiles.failed);
	DX12FrameAnalysis::LogCaptureFunc(captureId, "FrameAnalysisComplete",
		"\"shaders\":%zu,\"psos\":%zu,\"bindingTrace\":%u,\"resourceTable\":%u,\"metadata\":%u,\"psoSummary\":%u,\"resourceFiles\":%u,\"resourceFilesRan\":%u,\"resourceFilesCompletedWithoutFailures\":%u,\"bindingTraceWritten\":%zu,\"resourceTableWritten\":%zu,\"metadataWritten\":%zu,\"resourceFilesWritten\":%zu,\"resourceFilesSkipped\":%zu,\"resourceFilesFailed\":%zu",
		shaders.size(), psos.size(),
		bindingTrace.ok ? 1 : 0,
		resourceTable.ok ? 1 : 0,
		metadata.ok ? 1 : 0,
		psoSummaryOk ? 1 : 0,
		resourceFiles.ok ? 1 : 0,
		(resourceFiles.written || resourceFiles.skipped || resourceFiles.failed) ? 1 : 0,
		resourceFiles.ok ? 1 : 0,
		bindingTrace.written,
		resourceTable.written,
		metadata.written,
		resourceFiles.written,
		resourceFiles.skipped,
		resourceFiles.failed);
}

static void DX12DumpShaderRecords(
	const std::vector<ShaderRecord> &shaders, const std::vector<PsoRecord> &psos,
	const wchar_t *statusPrefix, const wchar_t *dir, bool patchCbOffsets)
{
	if (!*dir) {
		DX12OverlayStatusState::SetStatus(L"F9 shader dump disabled: override_directory is empty");
		return;
	}
	std::error_code error;
	std::filesystem::create_directories(dir, error);
	if (error) {
		DX12_LOG_TEXT("Cannot create F9 shader directory %S: error=%d\n", dir, error.value());
		DX12OverlayStatusState::SetStatus(L"F9 shader dump failed: cannot create shader directory");
		return;
	}

	DX12OverlayStatusState::SetStatus(L"F9 shader dump running");
	DX12_LOG_TEXT("F9 shader dump begin: dir=%S shaders=%zu psos=%zu mode=%S\n",
		dir, shaders.size(), psos.size(), statusPrefix ? statusPrefix : L"frame");

	const DX12ShaderExportConfig exportConfig = DX12GetShaderExportConfig();
	const std::wstring overrideDir(dir);
	UINT writtenShaders = 0;
	UINT writtenDisassembly = 0;
	UINT skippedShaders = 0;
	UINT skippedDisassembly = 0;
	for (const ShaderRecord &shader : shaders) {
		bool skipped = false;
		if (WriteShaderFile(dir, shader, skipped)) {
			if (skipped)
				skippedShaders++;
			else
				writtenShaders++;
		}
		skipped = false;
		if (WriteShaderDisassemblyFile(dir, shader, patchCbOffsets, skipped)) {
			if (skipped)
				skippedDisassembly++;
			else
				writtenDisassembly++;
		}
		if (exportConfig.exportHlsl >= 1) {
			bool hlslSkipped = false;
			DX12ShaderExportConfig f9Export = exportConfig;
			f9Export.patchCbOffsets = patchCbOffsets;
			WriteShaderHlslFile(dir, shader, f9Export, overrideDir, hlslSkipped);
		}
	}

	WriteShaderUsageFiles(dir, shaders, psos);
	WriteShaderAnalysisFile(dir, shaders, psos);
	bool psoSummaryOk = TryWritePsoResourceSummaryFile(dir, shaders, psos);

	wchar_t status[160];
	swprintf_s(status, L"F9 %s complete: %u bin / %u asm, PSO summary %s",
		statusPrefix ? statusPrefix : L"frame", writtenShaders, writtenDisassembly,
		psoSummaryOk ? L"ok" : L"failed");
	DX12OverlayStatusState::SetStatus(status);
	DX12_LOG_TEXT("F9 shader dump complete: dir=%S shaders=%u/%zu skippedShaders=%u asm=%u/%zu skippedAsm=%u psos=%zu psoSummary=%u\n",
		dir, writtenShaders, shaders.size(), skippedShaders,
		writtenDisassembly, shaders.size(), skippedDisassembly, psos.size(),
		psoSummaryOk ? 1 : 0);
}

struct ShaderDumpThreadArgs
{
	std::wstring directory;
	bool patchCbOffsets = false;
	std::vector<ShaderRecord> shaders;
	std::vector<PsoRecord> psos;
};

static void FinishShaderDump()
{
	gShaderDumpPhase.store(ShaderDumpPhase::Idle);
	DX12HotPathState::Update();
}

static DWORD WINAPI DX12ShaderDumpThreadProc(void *param)
{
	ShaderDumpThreadArgs *args = static_cast<ShaderDumpThreadArgs*>(param);
	__try {
		if (args)
			DX12DumpShaderRecords(args->shaders, args->psos, L"frame shaders", args->directory.c_str(), args->patchCbOffsets);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		DX12_LOG_TEXT("F9 shader dump failed after exception=0x%lx\n", GetExceptionCode());
		DX12OverlayStatusState::SetStatus(L"F9 shader dump failed");
	}
	delete args;
	FinishShaderDump();
	return 0;
}

void DX12RequestShaderDump()
{
	bool patchCbOffsets = false;
	auto directory = DX12GetShaderFixesDirectory(&patchCbOffsets);
	if (directory.empty()) {
		DX12OverlayStatusState::SetStatus(L"F9 shader dump disabled: override_directory is empty");
		return;
	}
	// Serialize requesters while publishing the path together with the request.
	// Only the winning capture consumes this path, before the phase returns to Idle.
	AcquireSRWLockExclusive(&gDumpLock);
	const bool available = gShaderDumpPhase.load() == ShaderDumpPhase::Idle;
	if (available) {
		gRequestedShaderDirectory.swap(directory);
		gRequestedPatchCbOffsets = patchCbOffsets;
		gShaderDumpPhase.store(ShaderDumpPhase::Requested);
	}
	ReleaseSRWLockExclusive(&gDumpLock);
	if (!available) {
		DX12OverlayStatusState::SetStatus(L"F9 shader dump still running");
		return;
	}
	DX12HotPathState::Update();
	DX12OverlayStatusState::SetStatus(L"F9 armed: waiting for next frame");
}

bool DX12ShaderDumpIsCaptureRequested()
{
	return gShaderDumpPhase.load() == ShaderDumpPhase::Requested;
}

void DX12ShaderDumpBeginCapture()
{
	auto expected = ShaderDumpPhase::Requested;
	if (gShaderDumpPhase.compare_exchange_strong(expected, ShaderDumpPhase::Capturing)) {
		DX12HotPathState::Update();
		DX12OverlayStatusState::SetStatus(L"F9 capturing next frame shaders");
	}
}

bool DX12ShaderDumpEndCapture()
{
	auto expected = ShaderDumpPhase::Capturing;
	if (gShaderDumpPhase.load(std::memory_order_relaxed) != expected ||
		!gShaderDumpPhase.compare_exchange_strong(expected, ShaderDumpPhase::Ready))
		return false;
	DX12HotPathState::Update();
	return true;
}

bool DX12ShaderDumpIsCapturingFrame()
{
	return gShaderDumpPhase.load() == ShaderDumpPhase::Capturing;
}

bool DX12ShaderDumpIsBusy()
{
	return gShaderDumpPhase.load() != ShaderDumpPhase::Idle;
}

void DX12DumpCapturedFrameShaders()
{
	auto expected = ShaderDumpPhase::Ready;
	if (!gShaderDumpPhase.compare_exchange_strong(expected, ShaderDumpPhase::Running))
		return;

	std::vector<DX12PsoShaderInfo> frameInfos;
	DX12BindingFrameExport::GetCurrentFrameShaderInfos(&frameInfos);
	ShaderDumpThreadArgs *args = new (std::nothrow) ShaderDumpThreadArgs();
	if (!args) {
		FinishShaderDump();
		DX12OverlayStatusState::SetStatus(L"F9 shader dump failed: out of memory");
		return;
	}
	args->directory.swap(gRequestedShaderDirectory);
	args->patchCbOffsets = gRequestedPatchCbOffsets;
	SnapshotFrameShadersAndPsos(frameInfos, &args->shaders, &args->psos);
	DX12_LOG_TEXT("F9 captured frame shaders: framePsos=%zu shaders=%zu psos=%zu\n",
		frameInfos.size(), args->shaders.size(), args->psos.size());
	if (args->shaders.empty() && args->psos.empty()) {
		delete args;
		FinishShaderDump();
		DX12OverlayStatusState::SetStatus(L"F9 not ready: no frame shaders captured");
		return;
	}
	DX12OverlayStatusState::SetStatus(L"F9 dumping captured frame shaders");

	HANDLE thread = CreateThread(nullptr, 0, DX12ShaderDumpThreadProc, args, 0, nullptr);
	if (!thread) {
		FinishShaderDump();
		delete args;
		DX12_LOG_TEXT("F9 shader dump failed: CreateThread error=%lu\n", GetLastError());
		DX12OverlayStatusState::SetStatus(L"F9 shader dump failed: cannot start thread");
		return;
	}
	CloseHandle(thread);
}

static void TouchPathLastWriteTime(const std::wstring &path, bool isDirectory)
{
	if (path.empty())
		return;
	const DWORD flags = isDirectory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL;
	HANDLE handle = CreateFileW(
		path.c_str(), FILE_WRITE_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, flags, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
		return;
	FILETIME now{};
	GetSystemTimeAsFileTime(&now);
	SetFileTime(handle, nullptr, nullptr, &now);
	CloseHandle(handle);
}

static bool BuildDisassemblyText(const ShaderRecord &record, bool patchCbOffsets, std::string &outText)
{
	outText.clear();
	if (record.bytecode.empty())
		return false;
	if (ShaderIsDXIL(record)) {
		const auto text = DX12DisassembleDxil(record.bytecode);
		if (!text || !text->GetStringLength())
			return false;
		outText.assign(text->GetStringPointer(), text->GetStringLength());
		return true;
	}
	if (patchCbOffsets) {
		auto bytecode = record.bytecode;
		std::vector<uint8_t> listing;
		if (DX12DisassembleDxbc(bytecode, listing, { true, true })) {
			outText.assign(reinterpret_cast<const char *>(listing.data()), listing.size());
			return !outText.empty();
		}
	}
	if (!EnsureD3DDisassemble())
		return false;
	Microsoft::WRL::ComPtr<ID3DBlob> disassembly;
	const UINT flags = D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS | D3D_DISASM_DISABLE_DEBUG_INFO;
	if (FAILED(gD3DDisassemble(record.bytecode.data(), record.bytecode.size(), flags, nullptr, &disassembly)) ||
		!disassembly || !disassembly->GetBufferSize())
		return false;
	const char *ptr = static_cast<const char *>(disassembly->GetBufferPointer());
	size_t len = disassembly->GetBufferSize();
	while (len > 0 && ptr[len - 1] == '\0')
		--len;
	outText.assign(ptr, len);
	if (outText.find("undecipherable custom data") != std::string::npos) {
		auto bytecode = record.bytecode;
		std::vector<uint8_t> listing;
		if (DX12DisassembleDxbc(bytecode, listing, { patchCbOffsets, true }))
			outText.assign(reinterpret_cast<const char *>(listing.data()), listing.size());
	}
	return !outText.empty();
}

static bool CompileTestDecompiledHlsl(
	const std::string &hlsl, const std::string &model, std::string &outErrors)
{
	outErrors.clear();
	if (hlsl.empty() || model.empty()) {
		outErrors = "empty HLSL source or shader model";
		return false;
	}
	Microsoft::WRL::ComPtr<ID3DBlob> compiled;
	Microsoft::WRL::ComPtr<ID3DBlob> errors;
	const HRESULT hr = D3DCompile(
		hlsl.data(), hlsl.size(), nullptr, nullptr, nullptr,
		"main", model.c_str(), D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compiled, &errors);
	if (errors && errors->GetBufferSize() > 1) {
		const char *ptr = static_cast<const char *>(errors->GetBufferPointer());
		size_t len = errors->GetBufferSize();
		while (len > 0 && ptr[len - 1] == '\0')
			--len;
		outErrors.assign(ptr, len);
	}
	return SUCCEEDED(hr) && compiled && compiled->GetBufferSize() > 0;
}

bool DX12HuntCheckShaderAlreadyDumped(const char *stage, UINT64 hash, std::wstring *outSummary)
{
	if (outSummary)
		outSummary->clear();
	if (!stage || !*stage || !hash)
		return false;
	const std::wstring dir = DX12GetShaderFixesDirectory();
	if (dir.empty())
		return false;
	ShaderRecord stub;
	stub.stage = stage;
	stub.hash = hash;
	const std::wstring replaceTxtPath = ShaderDumpPath(dir.c_str(), stub, L"_replace.txt");
	const std::wstring asmTxtPath = ShaderDumpPath(dir.c_str(), stub, L".txt");
	std::vector<std::wstring> existingTxt;
	if (HaveDumpFile(replaceTxtPath))
		existingTxt.push_back(replaceTxtPath);
	if (HaveDumpFile(asmTxtPath))
		existingTxt.push_back(asmTxtPath);
	if (!existingTxt.empty()) {
		for (const auto &existing : existingTxt)
			TouchPathLastWriteTime(existing, false);
		TouchPathLastWriteTime(dir, true);
		if (existingTxt.size() > 1) {
			wchar_t warnBuf[256];
			swprintf_s(warnBuf,
				L"Conflicting ShaderFixes files exist for %016llx-%S (.txt and _replace.txt)",
				static_cast<unsigned long long>(hash), stage);
			DX12OverlayStatusState::SetWarning(warnBuf);
			DX12_LOG("DX12HuntDumpConflict", "hash=%016llx,stage=%s,count=%zu",
				static_cast<unsigned long long>(hash), stage, existingTxt.size());
			if (outSummary)
				*outSummary = L"conflict: multiple ShaderFixes files";
		} else if (outSummary) {
			*outSummary = L"already exists in ShaderFixes";
		}
		return true;
	}

	const std::wstring replaceBinPath = ShaderDumpPath(dir.c_str(), stub, L"_replace.bin");
	const std::wstring asmBinPath = ShaderDumpPath(dir.c_str(), stub, L".bin");
	const bool hasReplaceBin = HaveDumpFile(replaceBinPath);
	const bool hasAsmBin = HaveDumpFile(asmBinPath);
	if (hasReplaceBin || hasAsmBin) {
		const std::wstring &binPath = hasReplaceBin ? replaceBinPath : asmBinPath;
		wchar_t warnBuf[320];
		swprintf_s(warnBuf, L"Cached shader found without matching .txt: %ls",
			std::filesystem::path(binPath).filename().c_str());
		DX12OverlayStatusState::SetWarning(warnBuf);
		DX12_LOG("DX12HuntDumpBinOnly", "hash=%016llx,stage=%s,path=%S",
			static_cast<unsigned long long>(hash), stage, binPath.c_str());
		if (outSummary)
			*outSummary = L"cached .bin exists without .txt";
		return true;
	}
	return false;
}

bool DX12HuntDumpMarkedShader(const char *stage, UINT64 hash, uint32_t markingActions, std::wstring *outSummary)
{
	if (outSummary)
		outSummary->clear();
	if (!stage || !*stage || !hash || !(markingActions & DX12HuntMarkingAction::DumpMask))
		return false;

	bool patchCbOffsets = false;
	std::wstring dir = DX12GetShaderFixesDirectory(&patchCbOffsets);
	if (dir.empty()) {
		if (outSummary)
			*outSummary = L"override_directory is empty";
		return false;
	}
	std::error_code dirError;
	std::filesystem::create_directories(dir, dirError);
	if (dirError) {
		if (outSummary)
			*outSummary = L"failed to create ShaderFixes directory";
		return false;
	}

	ShaderRecord record;
	{
		AcquireSRWLockShared(&gDumpLock);
		const auto it = gShaders.find(MakeShaderKey(stage, hash));
		if (it != gShaders.end())
			record = it->second;
		ReleaseSRWLockShared(&gDumpLock);
	}
	if (record.bytecode.empty()) {
		if (outSummary)
			*outSummary = L"shader bytecode not found";
		return false;
	}

	// DX11 shader_already_dumped parity: check all existing .txt and .bin fix
	// variants for this shader, touch existing .txt mtimes + ShaderFixes dir,
	// and warn on conflicting files or orphan .bin caches.
	if (DX12HuntCheckShaderAlreadyDumped(stage, hash, outSummary))
		return true;

	bool wroteAny = false;
	bool skipped = false;
	const bool isDxil = ShaderIsDXIL(record);
	const bool wantAsm = (markingActions & DX12HuntMarkingAction::Asm) != 0;
	const bool wantHlsl = (markingActions & DX12HuntMarkingAction::Hlsl) != 0;
	const bool wantRegex = (markingActions & DX12HuntMarkingAction::Regex) != 0;

	// 1. marking_actions = regex: dump patched ShaderRegex ASM with // MANUALLY DUMPED header + RDEF comments.
	if (wantRegex) {
		std::vector<uint8_t> patchedBytes;
		if (DX12ModFindShaderRegexPatchBytes(hash, patchedBytes) && !patchedBytes.empty()) {
			ShaderRecord patchedRec = record;
			patchedRec.bytecode = std::move(patchedBytes);
			std::string listing;
			if (!isDxil) {
				auto bytesCopy = patchedRec.bytecode;
				std::vector<uint8_t> annotated;
				if (DX12DisassembleDxbc(bytesCopy, annotated, { patchCbOffsets, true }) && !annotated.empty())
					listing.assign(reinterpret_cast<const char *>(annotated.data()), annotated.size());
			}
			if (listing.empty())
				BuildDisassemblyText(patchedRec, patchCbOffsets, listing);
			if (!listing.empty()) {
				std::wstring regexInfo;
				std::string header = "// MANUALLY DUMPED";
				if (DX12ModLookupShaderRegexInfoText(hash, &regexInfo) && !regexInfo.empty()) {
					header += " (";
					for (wchar_t ch : regexInfo)
						header.push_back(ch >= 32 && ch < 127 ? static_cast<char>(ch) : '?');
					header += ")";
				}
				header += "\n";
				header += listing;
				const auto path = ShaderDumpPath(dir.c_str(), record, L".txt");
				if (WriteNewDumpFile(path, header.data(), header.size(), skipped))
					wroteAny = true;
			}
		}
	}

	// 2. marking_actions = hlsl (with DX11 compile-test + ASM fallback when wantAsm is also set).
	std::string failedHlslSource;
	std::string failedHlslErrors;
	if (!wroteAny && wantHlsl && !isDxil) {
		DX12ShaderExportConfig cfg = DX12GetShaderExportConfig();
		DX12HlslDecompileOptions opts;
		// Always append Original ASM comments on marking_actions=hlsl (DX11 parity).
		opts.exportLevel = (std::max)(cfg.exportHlsl, 2);
		opts.iniParamsRegister = cfg.iniParamsRegister;
		opts.patchCbOffsets = patchCbOffsets;
		opts.showCustomData = cfg.disassembleUndecipherableCustomData;
		opts.overrideShaderModel = DX12ModGetShaderOverrideModel(record.hash);
		const auto replacePath = ShaderDumpPath(dir.c_str(), record, L"_replace.txt");
		opts.sourcePath = replacePath.native();
		opts.includeMode = cfg.includeMode;
		opts.autoFix = cfg.autoFix;

		std::string hlsl;
		std::string model;
		std::string diag;
		const bool decompiled = DX12DecompileDxbcToHlsl(record.bytecode, opts, hlsl, &model, &diag);
		bool compileOk = false;
		if (decompiled && !hlsl.empty()) {
			const std::string effectiveModel = !opts.overrideShaderModel.empty() ? opts.overrideShaderModel : model;
			compileOk = CompileTestDecompiledHlsl(hlsl, effectiveModel, failedHlslErrors);
		} else {
			failedHlslErrors = diag.empty() ? "HLSL decompilation failed" : diag;
		}

		if (decompiled && (compileOk || !wantAsm)) {
			if (!compileOk && !failedHlslErrors.empty() &&
				hlsl.find("/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ HLSL errors") == std::string::npos) {
				hlsl.append("\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ HLSL errors ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
				hlsl.append(failedHlslErrors);
				hlsl.append("\n~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
			}
			if (WriteNewDumpFile(replacePath, hlsl.data(), hlsl.size(), skipped))
				wroteAny = true;
		} else if (wantAsm) {
			failedHlslSource = std::move(hlsl);
			DeleteFileW(replacePath.c_str());
			DX12OverlayStatusState::PostNotice(
				DX12OverlayNoticeSeverity::Notice,
				L"HLSL decompilation failed. Falling back to assembly",
				4000);
		}
	}

	// 3. marking_actions = asm (or DXIL / HLSL failure fallback).
	if (!wroteAny && (wantAsm || (wantRegex && !wantHlsl) || (wantHlsl && isDxil))) {
		std::string asmListing;
		if (BuildDisassemblyText(record, patchCbOffsets, asmListing)) {
			if (!failedHlslErrors.empty()) {
				asmListing.append("\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ HLSL errors ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
				asmListing.append(failedHlslErrors);
				asmListing.append("\n~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
			}
			if (!failedHlslSource.empty()) {
				asmListing.append("\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ Failed HLSL ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
				asmListing.append(failedHlslSource);
				asmListing.append("\n~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
			}
			const auto asmPath = ShaderDumpPath(dir.c_str(), record, L".txt");
			if (WriteNewDumpFile(asmPath, asmListing.data(), asmListing.size(), skipped))
				wroteAny = true;
		}
	}

	// 4. Immediately unlink active ShaderRegex and live-reload ShaderFixes so the
	// newly dumped shader fix is active without requiring a manual F10.
	if (wroteAny && !skipped) {
		if (DX12ModUnlinkShaderRegexForHash(hash)) {
			DX12OverlayStatusState::SetWarning(
				L"NOTICE: ShaderRegex command lists were dropped from the ShaderOverride");
		}
		DX12ModReloadShaderFixesOnly(true);
	}

	if (outSummary) {
		if (wroteAny)
			*outSummary = skipped ? L"already exists in ShaderFixes" : L"dumped to ShaderFixes";
		else
			*outSummary = L"dump failed";
	}
	return wroteAny;
}

bool DX12HuntWriteSnapshotJpeg(IDXGISwapChain *swapChain, const std::wstring &fullPath)
{
	if (!swapChain || fullPath.empty())
		return false;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
	queue.Attach(DX12SwapChainQueues::Acquire(swapChain));
	if (!queue)
		return false;

	UINT backIndex = 0;
	Microsoft::WRL::ComPtr<IDXGISwapChain3> chain3;
	if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&chain3))) && chain3)
		backIndex = chain3->GetCurrentBackBufferIndex();
	Microsoft::WRL::ComPtr<ID3D12Resource> backBuffer;
	if (FAILED(swapChain->GetBuffer(backIndex, IID_PPV_ARGS(&backBuffer))) || !backBuffer)
		return false;

	ID3D12Resource *rawBack = DX12WrapperRuntimeUtils::UnwrapResource(backBuffer.Get());
	ID3D12CommandQueue *rawQueue = static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(queue.Get()));
	if (!rawBack || !rawQueue)
		return false;

	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (FAILED(rawBack->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return false;
	const D3D12_RESOURCE_DESC desc = rawBack->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width == 0 || desc.Height == 0)
		return false;

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT numRows = 0;
	UINT64 rowSize = 0;
	UINT64 totalBytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalBytes);
	if (!totalBytes || totalBytes > SIZE_MAX)
		return false;

	D3D12_HEAP_PROPERTIES readbackHeap{};
	readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC bufDesc{};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = totalBytes;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	Microsoft::WRL::ComPtr<ID3D12Resource> readback;
	if (FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
		return false;
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdList;
	Microsoft::WRL::ComPtr<ID3D12Fence> fence;
	if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
		FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&cmdList))) ||
		FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
		return false;

	D3D12_RESOURCE_BARRIER toCopy{};
	toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	toCopy.Transition = { rawBack, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE };
	cmdList->ResourceBarrier(1, &toCopy);

	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = readback.Get();
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dstLoc.PlacedFootprint = footprint;
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = rawBack;
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	srcLoc.SubresourceIndex = 0;
	cmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

	std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
	cmdList->ResourceBarrier(1, &toCopy);
	if (FAILED(cmdList->Close()))
		return false;

	{
		DX12InternalReplayScope replay;
		ID3D12CommandList *lists[1] = { cmdList.Get() };
		rawQueue->ExecuteCommandLists(1, lists);
		if (FAILED(rawQueue->Signal(fence.Get(), 1)))
			return false;
	}
	if (fence->GetCompletedValue() < 1) {
		HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!evt)
			return false;
		const HRESULT hr = fence->SetEventOnCompletion(1, evt);
		if (SUCCEEDED(hr))
			WaitForSingleObject(evt, 5000);
		CloseHandle(evt);
		if (FAILED(hr) || fence->GetCompletedValue() < 1)
			return false;
	}

	const D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(totalBytes) };
	const D3D12_RANGE noWrite{};
	void *mapped = nullptr;
	if (FAILED(readback->Map(0, &readRange, &mapped)) || !mapped)
		return false;

	bool ok = false;
	{
		ComScope apartment;
		if (apartment) {
			const UINT64 pitch = footprint.Footprint.RowPitch;
			const UINT64 sliceBytes = UINT64(desc.Height - 1) * pitch + rowSize;
			if (footprint.Offset + sliceBytes <= totalBytes && sliceBytes <= UINT_MAX) {
				const DirectX::Image image{ static_cast<size_t>(desc.Width), desc.Height, desc.Format,
					static_cast<size_t>(pitch), static_cast<size_t>(sliceBytes),
					static_cast<uint8_t *>(mapped) + footprint.Offset };
				DirectX::Blob jpeg;
				if (SUCCEEDED(DirectX::SaveToWICMemory(image, DirectX::WIC_FLAGS_NONE,
						DirectX::GetWICCodec(DirectX::WIC_CODEC_JPEG), jpeg)) && jpeg.GetBufferSize()) {
					std::error_code dirError;
					const auto parent = std::filesystem::path(fullPath).parent_path();
					if (!parent.empty())
						std::filesystem::create_directories(parent, dirError);
					migoto::StagedFile staged;
					FILE *file = nullptr;
					if (staged.Open(&file, fullPath, _wfopen_s, L"wbx") == 0) {
						const bool written = fwrite(jpeg.GetBufferPointer(), 1, jpeg.GetBufferSize(), file) == jpeg.GetBufferSize();
						if (fclose(file) == 0 && written)
							ok = (staged.Replace(fullPath) == ERROR_SUCCESS);
					}
				}
			}
		}
	}
	readback->Unmap(0, &noWrite);
	return ok;
}

namespace DX12Mcp
{
struct DX12McpShaderCatalogEntry
{
	UINT64 id = 0;
	std::string key;
	std::string stage;
	uint64_t hash = 0;
	UINT64 firstPsoIndex = 0;
	UINT64 useCount = 0;
	size_t bytes = 0;
	std::string model;
};

std::string Shaders(unsigned offset)
{
	std::vector<DX12McpShaderCatalogEntry> sorted;
	AcquireSRWLockShared(&gDumpLock);
	sorted.reserve(gShaders.size());
	for (const auto &[key, rec] : gShaders) {
		DX12McpShaderCatalogEntry e;
		e.id = rec.catalogId;
		e.key = key;
		e.stage = rec.stage;
		e.hash = rec.hash;
		e.firstPsoIndex = rec.firstPsoIndex;
		e.useCount = rec.useCount;
		e.bytes = rec.bytecode.size();
		if (!rec.bytecode.empty()) {
			D3D12_SHADER_BYTECODE bc{ rec.bytecode.data(), rec.bytecode.size() };
			GetShaderModel(bc, &e.model);
		}
		sorted.push_back(std::move(e));
	}
	ReleaseSRWLockShared(&gDumpLock);

	std::sort(sorted.begin(), sorted.end(),
		[](const DX12McpShaderCatalogEntry &a, const DX12McpShaderCatalogEntry &b) {
			return a.id < b.id;
		});

	const size_t total = sorted.size();
	size_t end = (std::min)(size_t{ offset }, total);
	std::string out = "{\"total\":" + std::to_string(total) + ",\"shaders\":[";
	for (const size_t limit = (std::min)(total, end + 48); end < limit; ++end) {
		const DX12McpShaderCatalogEntry &e = sorted[end];
		char hashHex[17] = {};
		sprintf_s(hashHex, "%016llx", static_cast<unsigned long long>(e.hash));
		std::string item = "{\"shader_id\":" + std::to_string(e.id) +
			",\"stage\":" + Quote(e.stage) +
			",\"hash\":" + Quote(hashHex) +
			",\"model\":" + Quote(e.model) +
			",\"first_pso\":" + std::to_string(e.firstPsoIndex) +
			",\"uses\":" + std::to_string(e.useCount) +
			",\"bytes\":" + std::to_string(e.bytes) + "}";
		if (out.size() + item.size() > 48 * 1024)
			break;
		if (end != offset)
			out += ',';
		out += item;
	}
	return out + "],\"next_offset\":" + std::to_string(end) + "}";
}

std::string Shader(UINT64 id)
{
	if (id == 0)
		return Error("Unknown shader id.");
	ShaderRecord rec;
	bool found = false;
	AcquireSRWLockShared(&gDumpLock);
	const auto keyIt = gShaderKeyByCatalogId.find(id);
	if (keyIt != gShaderKeyByCatalogId.end()) {
		const auto shaderIt = gShaders.find(keyIt->second);
		if (shaderIt != gShaders.end()) {
			rec = shaderIt->second;
			found = true;
		}
	}
	ReleaseSRWLockShared(&gDumpLock);
	if (!found)
		return Error("Unknown shader id.");
	std::string model;
	if (!rec.bytecode.empty()) {
		D3D12_SHADER_BYTECODE bc{ rec.bytecode.data(), rec.bytecode.size() };
		GetShaderModel(bc, &model);
	}
	char hashHex[17] = {};
	sprintf_s(hashHex, "%016llx", static_cast<unsigned long long>(rec.hash));
	// Encode bytecode preview as lowercase hex (capped to stay under pipe budget).
	constexpr char kHex[] = "0123456789abcdef";
	const size_t maxEncodedBytes = (std::min)(rec.bytecode.size(), size_t{ 20 * 1024 });
	std::string hexBytes;
	hexBytes.reserve(maxEncodedBytes * 2);
	for (size_t i = 0; i < maxEncodedBytes; ++i) {
		const uint8_t b = rec.bytecode[i];
		hexBytes.push_back(kHex[b >> 4]);
		hexBytes.push_back(kHex[b & 0x0f]);
	}
	return "{\"shader_id\":" + std::to_string(id) +
		",\"stage\":" + Quote(rec.stage) +
		",\"hash\":" + Quote(hashHex) +
		",\"model\":" + Quote(model) +
		",\"first_pso\":" + std::to_string(rec.firstPsoIndex) +
		",\"uses\":" + std::to_string(rec.useCount) +
		",\"bytes\":" + std::to_string(rec.bytecode.size()) +
		",\"bytecode_hex\":" + Quote(hexBytes) +
		",\"truncated\":" + (maxEncodedBytes < rec.bytecode.size() ? "true" : "false") + "}";
}

std::string ShaderBytes(UINT64 id, unsigned offset, unsigned length)
{
	if (id == 0)
		return Error("Unknown shader id.");
	if (!length || length > 60 * 1024)
		return Error("Requested shader byte chunk length must be between 1 and 61440.");
	std::string chunk;
	bool found = false;
	bool outOfRange = false;
	AcquireSRWLockShared(&gDumpLock);
	const auto keyIt = gShaderKeyByCatalogId.find(id);
	if (keyIt != gShaderKeyByCatalogId.end()) {
		const auto shaderIt = gShaders.find(keyIt->second);
		if (shaderIt != gShaders.end()) {
			found = true;
			const auto &bytecode = shaderIt->second.bytecode;
			if (offset > bytecode.size()) {
				outOfRange = true;
			} else {
				const size_t avail = bytecode.size() - offset;
				const size_t take = (std::min)(avail, static_cast<size_t>(length));
				chunk.assign(reinterpret_cast<const char *>(bytecode.data() + offset), take);
			}
		}
	}
	ReleaseSRWLockShared(&gDumpLock);
	if (!found)
		return Error("Unknown shader id.");
	if (outOfRange)
		return Error("Shader byte offset exceeds shader bytecode length.");
	return "B" + chunk;
}
} // namespace DX12Mcp

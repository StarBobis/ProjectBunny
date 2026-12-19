// Frame analysis, resource state tracker and tracking policy.
// Split from DX12Tracking.h; keep declarations in the layer that owns them.
#pragma once

#include "DX12DescriptorArena.h"

struct DX12TextureView;
class DumpTask;

class DX12FrameAnalysis
{
public:
	static bool Begin()
	{
		return DX12FrameAnalysisState::Begin();
	}

	static void End(UINT64 session = 0)
	{
		DX12FrameAnalysisState::End(session);
	}

	static void RequestCapture()
	{
		DX12FrameAnalysisState::RequestCapture();
		DX12HotPathState::Update();
	}

	static void BeginCapture()
	{
		DX12FrameAnalysisState::BeginCapture();
		DX12HotPathState::Update();
	}

	static UINT64 EndCapture(UINT64 expected = 0)
	{
		return DX12FrameAnalysisState::EndCapture(expected);
	}

	static bool IsActive()
	{
		return DX12FrameAnalysisState::IsActive();
	}

	static bool IsCaptureRequested()
	{
		return DX12FrameAnalysisState::IsCaptureRequested();
	}

	static bool IsCapturing()
	{
		return DX12FrameAnalysisState::IsCapturing();
	}

	static void LogCommandDumpSkip(const wchar_t *directory, UINT64 number, const std::wstring &label, const char *reason, UINT64 captureId);
	static void FinishCommandReadbacks(const wchar_t *directory, UINT64 captureId);
	static bool WriteCommandBuffer(const wchar_t *directory, UINT64 number, const std::wstring &label,
		unsigned formats, const void *data, UINT64 bytes, UINT stride, UINT64 captureId, UINT64 generation,
		const wchar_t *prefix = nullptr, uint8_t indirectKind = 0, UINT indirectArgsOffset = 0);
	static bool WriteCommandTexture(const wchar_t *directory, UINT64 number, const std::wstring &label,
		unsigned formats, const DX12TextureView &texture, UINT64 captureId, UINT64 generation);
	static bool WriteCommandTextureReadback(const wchar_t *directory, UINT64 number, const std::wstring &label,
		unsigned formats, const D3D12_RESOURCE_DESC &desc, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint,
		UINT rows, UINT64 rowBytes, const void *data, UINT64 bytes, UINT64 captureId, UINT64 generation,
		const wchar_t *prefix = nullptr);
	static bool WriteTaskJpegFile(const wchar_t *path, const DumpTask &task, const void *mappedData);
	static bool WriteImmediateUpdateBuffer(const wchar_t *prefix, const void *resourcePtr,
		const void *data, UINT64 bytes, unsigned options);
	static bool WriteImmediateUpdateTexture(const wchar_t *prefix, const void *resourcePtr,
		const D3D12_RESOURCE_DESC &desc, const void *srcData, UINT srcRowPitch, unsigned options);
	static bool WriteBoundDescription(const std::wstring &path, const D3D12_RESOURCE_DESC &desc, UINT64 captureId);
	static bool GetBoundBufferDescription(UINT64 address, ID3D12Resource *expectedResource,
		UINT64 expectedGeneration, UINT64 resourceIdentityLimit, D3D12_RESOURCE_DESC &desc);
	static bool WriteCommandDescription(const wchar_t *directory, UINT64 number, const std::wstring &label,
		const D3D12_RESOURCE_DESC &desc, UINT stride, UINT64 captureId, UINT64 generation,
		const wchar_t *prefix = nullptr);

	static bool GetPath(wchar_t *path, size_t pathCount)
	{
		return DX12FrameAnalysisState::GetPath(path, pathCount);
	}


	static void LogInfo(const char *fmt, ...)
	{
		va_list args;
		char buffer[1024];
		char fields[4096];

		if (!IsActive())
			return;

		va_start(args, fmt);
		vsnprintf(buffer, sizeof(buffer), fmt, args);
		va_end(args);

		strcpy_s(fields, sizeof(fields), "\"func\":\"LogInfo\"");
		DX12JsonUtils::AppendLogFieldsFromText(fields, sizeof(fields), buffer);
		LogJsonFields(fields);
	}

	static void LogCaptureFuncV(UINT64 session, const char *func, const char *fmt, va_list args)
	{
		if (!IsActive())
			return;

		char funcJson[512];
		char extra[4096];
		char fields[sizeof(funcJson) + sizeof(extra) + sizeof("\"func\":,") - 2];
		DX12JsonUtils::EscapeString(funcJson, sizeof(funcJson), func ? func : "Unknown");
		extra[0] = '\0';

		if (fmt && fmt[0]) {
			const int written = vsnprintf(extra, sizeof(extra), fmt, args);
			if (written < 0 || static_cast<size_t>(written) >= sizeof(extra))
				strcpy_s(extra, "\"extraTruncated\":true");
		}

		if (extra[0])
			sprintf_s(fields, sizeof(fields), "\"func\":%s,%s", funcJson, extra);
		else
			sprintf_s(fields, sizeof(fields), "\"func\":%s", funcJson);
		DX12FrameAnalysisState::LogJsonFields(fields, nullptr, session);
	}

	static void LogCaptureFunc(UINT64 session, const char *func, const char *fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		LogCaptureFuncV(session, func, fmt, args);
		va_end(args);
	}

	static void LogJsonFunc(const char *func, const char *fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		LogCaptureFuncV(0, func, fmt, args);
		va_end(args);
	}

	static void LogJsonFields(const char *fields)
	{
		DX12FrameAnalysisState::LogJsonFields(fields);
	}
};


class DX12ResourceStateTracker
{
public:
	// Microsoft documents ResourceBarrier as the explicit D3D12 transition
	// mechanism. These inference helpers are only used when no observed state
	// is available from creation or barrier tracking.
	static D3D12_RESOURCE_STATES FromBarrierLayout(D3D12_BARRIER_LAYOUT layout)
	{
		switch (layout) {
		case D3D12_BARRIER_LAYOUT_COMMON:
			return D3D12_RESOURCE_STATE_COMMON;
		case D3D12_BARRIER_LAYOUT_GENERIC_READ:
			return D3D12_RESOURCE_STATE_GENERIC_READ;
		case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
			return D3D12_RESOURCE_STATE_RENDER_TARGET;
		case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
			return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
			return D3D12_RESOURCE_STATE_DEPTH_WRITE;
		case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ:
			return D3D12_RESOURCE_STATE_DEPTH_READ;
		case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
			return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		case D3D12_BARRIER_LAYOUT_COPY_SOURCE:
			return D3D12_RESOURCE_STATE_COPY_SOURCE;
		case D3D12_BARRIER_LAYOUT_COPY_DEST:
			return D3D12_RESOURCE_STATE_COPY_DEST;
		case D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE:
			return D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
		case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
			return D3D12_RESOURCE_STATE_RESOLVE_DEST;
		default:
			return D3D12_RESOURCE_STATE_COMMON;
		}
	}

	static D3D12_RESOURCE_STATES InferDescriptorSourceState(const DX12FrameResourceBinding &binding)
	{
		if (binding.descriptor.kind == DescriptorKind::CBV)
			return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		if (binding.descriptor.kind == DescriptorKind::UAV)
			return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		if (binding.descriptor.kind == DescriptorKind::RTV)
			return D3D12_RESOURCE_STATE_RENDER_TARGET;
		if (binding.descriptor.kind == DescriptorKind::DSV)
			return D3D12_RESOURCE_STATE_DEPTH_WRITE;
		return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	}

	static D3D12_RESOURCE_STATES InferIaBufferSourceState(const DX12FrameIaBufferBinding &buffer)
	{
		if (buffer.role == IaBufferRole::IB)
			return D3D12_RESOURCE_STATE_INDEX_BUFFER;
		return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
	}

	static bool HeapTypeAllowsDirectCopy(UINT heapType, bool hasHeapType)
	{
		return hasHeapType &&
			(heapType == D3D12_HEAP_TYPE_UPLOAD || heapType == D3D12_HEAP_TYPE_READBACK);
	}
};


struct PlacedResourceInfo
{
	bool hasPlacedHeap = false;
	UINT64 heapOffset = 0;
};

bool DX12ModHasActiveShaderOverrides();
bool DX12ModHasActiveTextureOverrides();
bool DX12ModHasConfiguredTextureOverrides();
bool DX12ModNeedsPresentReplacement();
bool DX12ModNeedsPreSkinningUavProbe();
bool DX12ModNeedsShaderDescriptorTracking();
bool DX12ShaderDumpIsCaptureRequested();
bool DX12ShaderDumpIsCapturingFrame();
bool DX12ShaderDumpIsBusy();
bool DX12HuntNeedsHotPath();

class DX12ResourceTrackingPolicyUtils
{
public:
	static bool NeedsFrameDumpTracking()
	{
		return DX12FrameAnalysisState::IsActive();
	}

	static bool NeedsShaderDumpTracking()
	{
		return DX12ShaderDumpIsBusy();
	}

	static bool NeedsDumpOrHuntingTracking()
	{
		return DX12HuntNeedsHotPath() ||
			NeedsFrameDumpTracking() ||
			NeedsShaderDumpTracking();
	}

	static bool RecordsLogicalCopy(D3D12_DESCRIPTOR_HEAP_TYPE type, bool simple)
	{
		using namespace DX12StageGates;
		return Enabled(simple ? Gate::DescriptorCopySimple : Gate::DescriptorCopyRanges) &&
			(type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
				type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
				NeedsDumpOrHuntingTracking());
	}

	static bool RecordsMirrorCopy(D3D12_DESCRIPTOR_HEAP_TYPE type, bool simple)
	{
		using namespace DX12StageGates;
		return type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
			Enabled(simple ? Gate::MirrorCopySimple : Gate::MirrorCopyRanges);
	}

	static bool NeedsDescriptorCopyTracking(D3D12_DESCRIPTOR_HEAP_TYPE type, bool simple = false)
	{
		return RecordsLogicalCopy(type, simple) || RecordsMirrorCopy(type, simple);
	}

	static bool RecordsNativePaletteCopy(D3D12_DESCRIPTOR_HEAP_TYPE type)
	{
		return type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
			DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews);
	}

	static bool NeedsIaContentTracking()
	{
		// Only intercept upload-buffer Map/Unmap writes when an active
		// consumer actually reads CPU buffer content (data cache / HashRegion /
		// SpatialHash, track_region_hashes, static IA replacement staleness checks,
		// native IA buffer regions, live readback, or MCP trace upload sampling).
		const UINT64 flags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
		return DX12HotPathState::HasAnyFlag(
			flags,
			DX12HotPathState::FLAG_BUFFER_CONTENT_CONSUMER |
			DX12HotPathState::FLAG_IA_BUFFER_REGION |
			DX12HotPathState::FLAG_LIVE_READBACK) ||
			DX12GetDataCacheBindFlags() != DX12DataCacheBindFlags::None ||
			DX12HasStaticIaReplacements() ||
			DX12HotPathState::trackRegionHashes.load(std::memory_order_relaxed) ||
			DX12Mcp::Tracing.load(std::memory_order_relaxed);
	}

	static bool NeedsFullDescriptorHistory()
	{
		return DX12FrameAnalysisState::IsCapturing() &&
			DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorHistory);
	}

	static bool NeedsSerializedDescriptorAccess()
	{
		return NeedsFrameDumpTracking() || NeedsShaderDumpTracking();
	}

	static bool NeedsFullResourceMetadata()
	{
		return NeedsDumpOrHuntingTracking();
	}

	static bool NeedsTextureResourceTracking()
	{
		return true;
	}

};

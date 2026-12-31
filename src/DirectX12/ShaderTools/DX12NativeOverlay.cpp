// DX12NativeOverlay: DX11-style in-game green text, drawn into the back
// buffer right before Present. Split from DX12ShaderTools.cpp; implementation
// unit for its module.
//
// Design boundary: the text is visible exactly while hunting is enabled
// (Numpad 0 toggles both as one indivisible state) plus a short-lived
// transient notice line (reload/shader-dump feedback). When hunting is off
// and no notice is alive this module does zero GPU work, so a hidden overlay
// can never keep burning tracking or rendering resources.
//
// It is also never called from the Present skipAll fast path: hunting always
// clears skipAll, so the text still draws on the normal path, while the fast
// path stays free of GPU object creation and queue submissions.
//
// Rendering reuses the mod runtime's present-overlay channel (mod-owned
// command list submitted on the game's direct queue before the original
// Present) and its back-buffer RTV cache, so submission ordering matches the
// [Present] custom-element replay; the text is recorded after it and stays
// on top. Glyphs come from a GDI-rasterized monospace font atlas (no font
// files, no embedded blobs), drawn as alpha-blended quads.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12CustomShaderDevice.h"
#include "ModRuntime/DX12DerivedRootSignature.h"
#include "ShaderTools/DX12DxilPsEpilogue.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <mutex>
#include <unordered_map>
#include <vector>

class DX12InGameTextOverlay
{
public:
	static DX12InGameTextOverlay *ForDevice(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		DX12InGameTextOverlay *&slot = Instances()[device];
		if (!slot)
			slot = new DX12InGameTextOverlay(device);
		return slot && slot->mDevice ? slot : nullptr;
	}

	static void ClearAll()
	{
		std::lock_guard<std::mutex> lock(Mutex());
		for (auto &entry : Instances())
			delete entry.second;
		Instances().clear();
	}

	// Looks up an existing instance without creating one. The skipAll fast path
	// uses this: it may not allocate, so a device that has never drawn overlay
	// text simply reports "not ready" and the HUD appears on the next frame
	// that takes the normal path.
	static DX12InGameTextOverlay *FindDevice(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		auto it = Instances().find(device);
		return it == Instances().end() ? nullptr : it->second;
	}

	// One-time preparation, and it MUST run before the caller acquires the
	// shared overlay channel: the font atlas upload needs a command list of its
	// own, and taking a channel slot while the composer holds the recording
	// lock would deadlock on it.
	bool Prepare(
		IDXGISwapChain *swapChain, ID3D12CommandQueue *queue, DXGI_FORMAT format)
	{
		if (!swapChain || !queue || !mDevice)
			return false;
		if (!EnsurePipeline(format))
			return false;
		return EnsureFontTexture(swapChain, queue);
	}

	// Records one frame of overlay geometry into an already-open command list.
	// The caller owns the channel, the back-buffer barrier and the submission,
	// so every overlay source in a frame lands in ONE command list and ONE
	// ExecuteCommandLists. Returns the index count to draw, 0 when this frame
	// has nothing visible.
	//
	// Cost shape: the geometry is only rebuilt and re-uploaded when the content
	// actually changes. Every input that can move a vertex folds into one
	// content key, and while that key matches what is already in the upload
	// heap the whole layout stage - and the fence check that guards the ring
	// slot - is skipped. The profiling report changes once per interval, so in
	// practice this is a handful of frames per second.
	UINT Record(
		ID3D12GraphicsCommandList *commandList,
		IDXGISwapChain *swapChain,
		ID3D12CommandQueue *queue,
		D3D12_CPU_DESCRIPTOR_HANDLE rtv,
		DXGI_FORMAT format, UINT width, UINT height,
		const wchar_t *text, bool hunting,
		const std::vector<DX12OverlayNotice> &notices)
	{
		(void)swapChain;
		(void)queue;
		(void)format;
		if (!commandList || !mDevice)
			return 0;
		if (!rtv.ptr || width == 0 || height == 0)
			return 0;
		if (!Ready())
			return 0;
		std::lock_guard<std::mutex> renderLock(mRenderLock);
		mBackW = static_cast<float>(width);
		mBackH = static_cast<float>(height);

		const UINT64 reportVersion = DX12ProfilingHud::CurrentVersion();
		const bool hudEnabled = DX12ProfilingHud::IsEnabled();
		if (hudEnabled && reportVersion != mHudTextVersion) {
			size_t length = 0;
			if (DX12ProfilingHud::AcquireLatest(
				&mHudTextVersion, mHudReport, sizeof(mHudReport), &length)) {
				mHudReportLength = length;
				IndexReport(mHudReport, mHudReportLength);
			}
		}
		const char *report = mHudReport;
		const size_t reportLength = hudEnabled ? mHudReportLength : 0;

		const UINT64 contentKey = ContentKey(
			text, hunting, notices, reportVersion, width, height);
		if (contentKey != mRenderedContentKey) {
			mVertices.clear();
			const UINT indexCount = BuildVertices(
				text, hunting, notices, report, reportLength);
			if (indexCount) {
				void *vertexData = AcquireVertexSlot();
				if (!vertexData) {
					const LONG present = DX12RuntimeState::GetPresentCount();
					const LONG skippedFor = present - mSlotBusyLogPresent;
					if (skippedFor >= kSkipLogFrames) {
						mSlotBusyLogPresent = present;
						DX12_LOG_FLUSH("DX12InGameTextOverlay",
							"event=skip_frame reason=vertex_slot_busy frames=%ld",
							static_cast<long>(skippedFor));
					}
					return 0;
				}
				mRenderedVertexBytes = static_cast<UINT>(
					mVertices.size() * sizeof(TextVertex));
				memcpy(vertexData, mVertices.data(), mRenderedVertexBytes);
				mRenderedSlot = mVertexCursor;
				mRenderedBuildId = mBuildId;
				mRenderedIndexCount = indexCount;
				mRenderedContentKey = contentKey;
			} else {
				mRenderedIndexCount = 0;
				mRenderedBuildId = mBuildId;
				mRenderedContentKey = contentKey;
			}
		}
		if (!mRenderedIndexCount)
			return 0;

		FlushPendingGlyphUploads(commandList);

		ID3D12DescriptorHeap *heaps[] = { mSrvHeap };
		commandList->SetDescriptorHeaps(1, heaps);
		commandList->SetGraphicsRootSignature(mRootSignature);
		commandList->SetGraphicsRootDescriptorTable(
			0, mSrvHeap->GetGPUDescriptorHandleForHeapStart());
		// The pixel-to-NDC scale, two root constants: cheaper than a constant
		// buffer and it keeps the cached geometry resolution independent.
		const float invHalf[2] = {
			2.0f / mBackW,
			2.0f / mBackH,
		};
		commandList->SetGraphicsRoot32BitConstants(1, 2, invHalf, 0);
		commandList->SetPipelineState(mPipeline);
		commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		D3D12_VERTEX_BUFFER_VIEW vbv = {};
		vbv.BufferLocation = mVertexBuffer->GetGPUVirtualAddress() +
			static_cast<UINT64>(mRenderedSlot) * kVertexSlotBytes;
		vbv.StrideInBytes = sizeof(TextVertex);
		vbv.SizeInBytes = static_cast<UINT>(mRenderedVertexBytes);
		commandList->IASetVertexBuffers(0, 1, &vbv);

		D3D12_INDEX_BUFFER_VIEW ibv = {};
		ibv.BufferLocation = mIndexBuffer->GetGPUVirtualAddress();
		ibv.Format = DXGI_FORMAT_R16_UINT;
		ibv.SizeInBytes = static_cast<UINT>(kMaxChars * 6 * sizeof(uint16_t));
		commandList->IASetIndexBuffer(&ibv);

		commandList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		D3D12_VIEWPORT viewport = {};
		viewport.Width = mBackW;
		viewport.Height = mBackH;
		viewport.MaxDepth = 1.0f;
		commandList->RSSetViewports(1, &viewport);
		D3D12_RECT scissor = {};
		scissor.right = static_cast<LONG>(width);
		scissor.bottom = static_cast<LONG>(height);
		commandList->RSSetScissorRects(1, &scissor);
		commandList->DrawIndexedInstanced(mRenderedIndexCount, 1, 0, 0, 0);

		if (!mFirstFrameLogged) {
			mFirstFrameLogged = true;
			DX12_LOG_FLUSH("DX12InGameTextOverlay",
				"event=first_frame_drawn backBuffer=%ux%u quads=%u indexCount=%u slot=%u",
				width, height,
				static_cast<UINT>(mRenderedIndexCount / 6), mRenderedIndexCount,
				mRenderedSlot);
		}
		return mRenderedIndexCount;
	}

	// Called by the composer right after it submits the list this object
	// recorded into. The slot is re-tagged on EVERY submission, not just the
	// ones that rewrote it: the tag has to describe the newest GPU work
	// reading that memory, or AcquireVertexSlot could hand out a slot a later
	// submission is still drawing from.
	void OnSubmitted(ID3D12CommandQueue *queue)
	{
		if (!queue || !mRenderedIndexCount || !mFence)
			return;
		const UINT64 value = ++mFenceCounter;
		const UINT64 tagged = SUCCEEDED(queue->Signal(mFence, value)) ? value : UINT64_MAX;
		mSlotFenceValues[mRenderedSlot] = tagged;
		for (UINT s = 0; s < kDynamicSlotCount; ++s) {
			if (mDynamicSlotBuildId[s] == mRenderedBuildId)
				mDynamicSlotFence[s] = tagged;
		}
	}

	// True when the frame has anything to draw at all. Read by the composer
	// before it acquires a command list, so a frame with no overlay content
	// costs two atomic reads and no recording work.
	static bool HasContent(bool hunting, bool hasNotice)
	{
		return hunting || hasNotice || DX12ProfilingHud::IsEnabled();
	}

	// True once the GPU objects exist. The skipAll fast path uses this to avoid
	// creating a device, a PSO or a heap from inside the fast path - which is
	// what used to stall startup.
	bool Ready() const
	{
		return mDevice && mRootSignature && mPipeline && mFontTextureReady &&
			mVertexBuffer && mIndexBuffer && mSrvHeap;
	}

#if defined(PROJECTBUNNY_DX12_AUDIT)
	bool ProbeH752ForAudit(
		ID3D12CommandQueue *queue,
		ID3D12GraphicsCommandList *commandList,
		D3D12_CPU_DESCRIPTOR_HANDLE rtv,
		DXGI_FORMAT format,
		const wchar_t *monoCjkNotice,
		float *outCellW,
		float *outMonoCjkWidth,
		UINT *outDynamicQuads,
		UINT *outQuestionQuads,
		UINT *outOverlappingNoticeQuads,
		UINT *outDrawnIndices)
	{
		if (!queue || !commandList || !mDevice || !monoCjkNotice)
			return false;
		if (!EnsurePipeline(format))
			return false;
		if (!EnsureFontTexture(nullptr, queue))
			return false;

		DX12OverlayNotice notice;
		notice.severity = DX12OverlayNoticeSeverity::WarningMonospace;
		notice.text = monoCjkNotice;
		notice.color = DX12OverlayStatusState::DefaultColorForSeverity(notice.severity);
		notice.durationMs = 10000;
		notice.monospace = true;
		std::vector<DX12OverlayNotice> notices;
		notices.push_back(notice);

		{
			std::lock_guard<std::mutex> renderLock(mRenderLock);
			mRenderedContentKey = 0;
			mHudTextVersion = 0;
		}
		const UINT drawn = Record(
			commandList, nullptr, queue, rtv, format, 1920, 1080,
			L"", false, notices);

		std::lock_guard<std::mutex> renderLock(mRenderLock);
		if (outCellW)
			*outCellW = mCellW;
		if (outMonoCjkWidth)
			*outMonoCjkWidth = MeasureLineWidth(monoCjkNotice, wcslen(monoCjkNotice), true);
		if (outDrawnIndices)
			*outDrawnIndices = drawn;

		const float asciiVMax = (static_cast<float>(kAsciiAtlasRows) * mCellH) / static_cast<float>(mAtlasH);
		float qU0 = 0.0f, qV0 = 0.0f, qU1 = 0.0f, qV1 = 0.0f;
		GlyphUv(static_cast<UINT>(L'?' - kFirstGlyph), &qU0, &qV0, &qU1, &qV1);

		UINT dynamicQuads = 0;
		UINT questionQuads = 0;
		UINT overlappingNoticeQuads = 0;
		const size_t quadCount = mVertices.size() / 4;
		bool havePrevGlyph = false;
		float prevY = 0.0f;
		float prevX1 = 0.0f;
		for (size_t q = 0; q < quadCount; ++q) {
			const TextVertex &v0 = mVertices[q * 4 + 0];
			const TextVertex &v2 = mVertices[q * 4 + 2];
			const bool isSolid = (v0.u == v2.u && v0.v == v2.v);
			if (isSolid) {
				havePrevGlyph = false;
				continue;
			}
			if (v0.v >= asciiVMax - 1e-4f)
				++dynamicQuads;
			if (v0.u >= qU0 - 1e-4f && v2.u <= qU1 + 1e-4f &&
				v0.v >= qV0 - 1e-4f && v2.v <= qV1 + 1e-4f) {
				++questionQuads;
			}
			const float dy = v0.y >= prevY ? (v0.y - prevY) : (prevY - v0.y);
			if (havePrevGlyph && dy < 0.5f) {
				if (v0.x < prevX1 - 0.5f)
					++overlappingNoticeQuads;
			}
			havePrevGlyph = true;
			prevY = v0.y;
			prevX1 = v2.x;
		}
		if (outDynamicQuads)
			*outDynamicQuads = dynamicQuads;
		if (outQuestionQuads)
			*outQuestionQuads = questionQuads;
		if (outOverlappingNoticeQuads)
			*outOverlappingNoticeQuads = overlappingNoticeQuads;
		return drawn > 0;
	}
#endif

private:
	struct TextVertex
	{
		float x, y;
		float u, v;
		float r, g, b, a;
	};

	// One quad per character of one frame's overlay text. The profiling report
	// is by far the largest producer: three columns of up to ~100 characters over
	// up to 70 rows plus the title is a little over 21000 glyphs, so this has to
	// stay clear of DX12ProfilingLayout::kMaxReportChars or the tail of the
	// report would be silently dropped by EmitQuad. The 16-bit index buffer below
	// is the hard ceiling: raising this past 16384 needs 32-bit indices, which is
	// also what a full 1080p panel would need (the report budget is sized so the
	// row count falls instead).
	static constexpr size_t kMaxChars = 15360;
	// Slot count is GPU-latency headroom only: every slot is rewritten strictly
	// after its previous submission retired (AcquireVertexSlot drops the frame
	// otherwise), so extra slots trade upload-heap bytes for fewer dropped text
	// frames while the GPU is behind. With content-generation caching a slot is
	// only rewritten when the text actually changed, so the ring is rarely
	// exercised at all - and it now holds four times the geometry it used to,
	// which is why four slots is the better trade than six.
	static constexpr UINT kVertexSlotCount = 4;
	static constexpr UINT kVertexSlotBytes = kMaxChars * 4 * sizeof(TextVertex);
	// The index buffer is 16-bit, and each quad consumes four vertices: the
	// highest index emitted is kMaxChars*4-1, so the buffer overflows the
	// moment this cap reaches 16384.
	static_assert(kMaxChars < 16384, "16-bit indices cannot address this many quads");
	// A failed one-time font build is retried only after this cool-down, so a
	// persistent failure cannot rebuild the GDI atlas every single frame.
	static constexpr LONG kFontRetryFrames = 600;
	// Cool-down value that never elapses: used once the upload may already be
	// referenced by submitted GPU work.
	static constexpr LONG kFontNoRetry = 0x7fffffff;
	// Recurring skip diagnostics repeat at most once per this many frames.
	static constexpr LONG kSkipLogFrames = 600;
	static constexpr float kTextMarginX = 8.0f;
	static constexpr float kTextMarginY = 8.0f;
	static constexpr float kLineGap = 2.0f;
	static constexpr float kHuntGreen[4] = { 0.45f, 1.0f, 0.45f, 1.0f };
	static constexpr float kHuntDim[4] = { 0.35f, 0.8f, 0.35f, 1.0f };

	static constexpr wchar_t kFirstGlyph = 32;
	static constexpr UINT kGlyphCount = 95; // printable ASCII 32..126
	static constexpr UINT kAtlasCols = 16;
	static constexpr UINT kAsciiAtlasRows = (kGlyphCount + kAtlasCols - 1) / kAtlasCols; // 6 rows
	static constexpr UINT kDynamicAtlasRows = 58; // 58 rows * 8 double-wide slots = 464 dynamic Unicode/CJK slots
	static constexpr UINT kAtlasRows = kAsciiAtlasRows + kDynamicAtlasRows; // 64 rows total
	static constexpr UINT kDynamicCols = kAtlasCols / 2;
	static constexpr UINT kDynamicSlotCount = kDynamicAtlasRows * kDynamicCols;
	static constexpr UINT kSolidCell = kGlyphCount; // first free cell (row 5, col 15)
	static_assert(kSolidCell < kAsciiAtlasRows * kAtlasCols,
		"the solid-quad cell must exist inside the ASCII atlas grid");
	static constexpr float kOutlineColor[4] = { 0.0f, 0.0f, 0.0f, 0.92f };
	static constexpr float kNoticePadding = 2.0f;

	struct DynamicGlyphEntry
	{
		UINT slot = 0;
		UINT pxX = 0;
		UINT pxY = 0;
		float advanceW = 0.0f;
	};

	struct PendingGlyphUpload
	{
		UINT pxX = 0;
		UINT pxY = 0;
		UINT width = 0;
		UINT height = 0;
	};
	// HUD panel geometry. All of it is derived from the layout constants in
	// DX12ProfilingHud.h - font scale, row gap and column x fractions - so the
	// on-screen result is described in exactly one place.
	static constexpr float kHudFontScale = DX12ProfilingLayout::kHudFontScale;
	static constexpr float kHudRowGap = DX12ProfilingLayout::kHudRowGapPx;
	static constexpr float kHudBackdropAlpha = 0.75f;
	static constexpr float kHudPadding = 4.0f;
	static constexpr float kHudColor[4] = { 0.93f, 0.79f, 0.30f, 1.0f }; // goldenrod
	static constexpr float kHudBackdrop[4] = { 0.0f, 0.0f, 0.0f, kHudBackdropAlpha };
	// Rows one report may carry; the formatter's own budget, restated here so
	// the row index below cannot be overrun by a longer block.
	static constexpr int kHudMaxReportRows = DX12ProfilingLayout::kMaxReportLines;
	// Column segments one row may carry - the report's column count.
	static constexpr int kHudRowSegments = DX12ProfilingLayout::kColumnCount;
	// Fraction of the screen height held back for the hunting text while
	// hunting is on. The panel is drawn first and the hunting text starts below
	// it - including two lines pinned to the bottom edge - so without a reserve
	// a full-height report would both push that text off the screen and print
	// the pinned lines on top of the report's last rows. Set this to 0.0f to
	// give the profiling HUD the whole screen even while hunting, accepting
	// that the hunting text then has nowhere to go; save profiling screenshots
	// with hunting off and this never matters.
	static constexpr float kHudHuntReserveFrac = 0.30f;

	// One screen row's worth of a report line: the text of up to one segment
	// per column, each with the column it belongs to. Segment text points into
	// mHudReport, so it stays valid until the next report is published.
	struct HudSegment
	{
		const char *text = nullptr;
		size_t length = 0;
		int column = 0;
		bool fullWidth = false;
	};

	struct HudRow
	{
		HudSegment segment[kHudRowSegments];
		int segments = 0;
	};

	explicit DX12InGameTextOverlay(ID3D12Device *device)
		: mDevice(device)
	{
		mVertices.reserve(kMaxChars * 4);
	}

	~DX12InGameTextOverlay()
	{
		if (mVertexBuffer) {
			mVertexBuffer->Unmap(0, nullptr);
			mVertexBuffer->Release();
		}
		if (mIndexBuffer) {
			mIndexBuffer->Unmap(0, nullptr);
			mIndexBuffer->Release();
		}
		if (mFontUploadBuffer) {
			if (mFontUploadData)
				mFontUploadBuffer->Unmap(0, nullptr);
			mFontUploadBuffer->Release();
		}
		if (mDynamicBitmap)
			DeleteObject(mDynamicBitmap);
		if (mDynamicFont)
			DeleteObject(mDynamicFont);
		if (mDynamicDc)
			DeleteDC(mDynamicDc);
		if (mFontTexture)
			mFontTexture->Release();
		if (mSrvHeap)
			mSrvHeap->Release();
		if (mPipeline)
			mPipeline->Release();
		if (mRootSignature)
			mRootSignature->Release();
		if (mFence)
			mFence->Release();
	}

	static std::mutex &Mutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	static std::unordered_map<ID3D12Device *, DX12InGameTextOverlay *> &Instances()
	{
		static std::unordered_map<ID3D12Device *, DX12InGameTextOverlay *> instances;
		return instances;
	}

	static void ResourceTransition(
		ID3D12GraphicsCommandList *commandList, ID3D12Resource *resource,
		D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
	{
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = resource;
		barrier.Transition.StateBefore = before;
		barrier.Transition.StateAfter = after;
		commandList->ResourceBarrier(1, &barrier);
	}

	static void ColorFromRef(COLORREF color, float out[4])
	{
		out[0] = GetRValue(color) / 255.0f;
		out[1] = GetGValue(color) / 255.0f;
		out[2] = GetBValue(color) / 255.0f;
		out[3] = 1.0f;
	}

	// ------------------------------------------------------------------
	// One-time GPU object setup (root signature, shaders, index buffer,
	// vertex ring, fence). The font atlas upload needs a command list and is
	// handled separately by EnsureFontTexture.
	// ------------------------------------------------------------------
	bool EnsureBaseObjects()
	{
		if (mRootSignature)
			return !mInitFailed;
		if (mInitFailed)
			return false;

		D3D12_DESCRIPTOR_RANGE range = {};
		range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		range.NumDescriptors = 1;
		range.BaseShaderRegister = 0;
		range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
		// Two floats of root constants carry the pixel-to-NDC scale. Baking the
		// back-buffer size into the vertices instead (as this used to) makes
		// every cached vertex blob invalid on a resize; with the transform in
		// the shader the geometry is resolution independent, which is what lets
		// an unchanged report be re-submitted without re-uploading anything.
		D3D12_ROOT_PARAMETER parameters[2] = {};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[0].DescriptorTable.NumDescriptorRanges = 1;
		parameters[0].DescriptorTable.pDescriptorRanges = &range;
		parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[1].Constants.ShaderRegister = 0;
		parameters[1].Constants.RegisterSpace = 0;
		parameters[1].Constants.Num32BitValues = 2;
		parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		D3D12_STATIC_SAMPLER_DESC sampler = {};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.ShaderRegister = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC desc = {};
		desc.NumParameters = ARRAYSIZE(parameters);
		desc.pParameters = parameters;
		desc.NumStaticSamplers = 1;
		desc.pStaticSamplers = &sampler;
		desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

		ID3DBlob *serialized = nullptr;
		ID3DBlob *error = nullptr;
		HRESULT hr = D3D12SerializeRootSignature(
			&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &error);
		if (error)
			error->Release();
		if (FAILED(hr)) {
			if (serialized)
				serialized->Release();
			return FailInit("root_signature_serialize");
		}
		hr = mDevice->CreateRootSignature(
			0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
			IID_PPV_ARGS(&mRootSignature));
		serialized->Release();
		if (FAILED(hr))
			return FailInit("root_signature_create");

		static const char kShaderSource[] = R"(
cbuffer HudParams : register(b0)
{
	// (2/backBufferWidth, 2/backBufferHeight)
	float2 invHalfSize;
};
struct VSIn {
	float2 pos : POSITION;
	float2 uv : TEXCOORD0;
	float4 col : COLOR0;
};
struct PSIn {
	float4 pos : SV_POSITION;
	float2 uv : TEXCOORD0;
	float4 col : COLOR0;
};
PSIn VSMain(VSIn input)
{
	PSIn output;
	// Vertices arrive in pixels; the flip to NDC happens here so the geometry
	// stays valid across a back-buffer resize.
	output.pos = float4(input.pos.x * invHalfSize.x - 1.0f,
	                    1.0f - input.pos.y * invHalfSize.y, 0.0f, 1.0f);
	output.uv = input.uv;
	output.col = input.col;
	return output;
}
Texture2D<float> fontTexture : register(t0);
SamplerState fontSampler : register(s0);
float4 PSMain(PSIn input) : SV_TARGET
{
	float alpha = fontTexture.Sample(fontSampler, input.uv);
	return float4(input.col.rgb, input.col.a * alpha);
}
)";
		ID3DBlob *vs = nullptr;
		ID3DBlob *ps = nullptr;
		hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr,
			nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs, &error);
		if (error) {
			DX12_LOG_FLUSH("DX12InGameTextOverlay", "event=shader_compile_error stage=vs error=%s",
				static_cast<const char *>(error->GetBufferPointer()));
			error->Release();
		}
		if (FAILED(hr))
			return FailInit("vs_compile");
		hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr,
			nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps, &error);
		if (error) {
			DX12_LOG_FLUSH("DX12InGameTextOverlay", "event=shader_compile_error stage=ps error=%s",
				static_cast<const char *>(error->GetBufferPointer()));
			error->Release();
		}
		if (FAILED(hr)) {
			vs->Release();
			return FailInit("ps_compile");
		}
		mShaderVS.assign(
			static_cast<const uint8_t *>(vs->GetBufferPointer()),
			static_cast<const uint8_t *>(vs->GetBufferPointer()) + vs->GetBufferSize());
		mShaderPS.assign(
			static_cast<const uint8_t *>(ps->GetBufferPointer()),
			static_cast<const uint8_t *>(ps->GetBufferPointer()) + ps->GetBufferSize());
		vs->Release();
		ps->Release();

		// Static quad index buffer shared by every slot.
		D3D12_HEAP_PROPERTIES uploadHeap = {};
		uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC bufferDesc = {};
		bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bufferDesc.Height = 1;
		bufferDesc.DepthOrArraySize = 1;
		bufferDesc.MipLevels = 1;
		bufferDesc.SampleDesc.Count = 1;
		bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		bufferDesc.Width = kMaxChars * 6 * sizeof(uint16_t);
		hr = mDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mIndexBuffer));
		if (FAILED(hr))
			return FailInit("index_buffer_create");
		uint16_t *indices = nullptr;
		if (FAILED(mIndexBuffer->Map(0, nullptr, reinterpret_cast<void **>(&indices))))
			return FailInit("index_buffer_map");
		for (size_t i = 0; i < kMaxChars; ++i) {
			const uint16_t base = static_cast<uint16_t>(i * 4);
			indices[i * 6 + 0] = base + 0;
			indices[i * 6 + 1] = base + 1;
			indices[i * 6 + 2] = base + 2;
			indices[i * 6 + 3] = base + 0;
			indices[i * 6 + 4] = base + 2;
			indices[i * 6 + 5] = base + 3;
		}

		bufferDesc.Width = static_cast<UINT64>(kVertexSlotBytes) * kVertexSlotCount;
		hr = mDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mVertexBuffer));
		if (FAILED(hr))
			return FailInit("vertex_buffer_create");
		if (FAILED(mVertexBuffer->Map(0, nullptr, &mVertexData)))
			return FailInit("vertex_buffer_map");

		hr = mDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mFence));
		if (FAILED(hr))
			return FailInit("fence_create");

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.NumDescriptors = 1;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		hr = mDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mSrvHeap));
		if (FAILED(hr))
			return FailInit("srv_heap_create");
		return true;
	}

	bool FailInit(const char *stage)
	{
		DX12_LOG_FLUSH("DX12InGameTextOverlay", "event=init_failed stage=%s", stage);
		mInitFailed = true;
		return false;
	}

	// Recreates the PSO when the back buffer format changed (or on first
	// use). Everything else is format independent.
	bool EnsurePipeline(DXGI_FORMAT format)
	{
		if (!EnsureBaseObjects())
			return false;
		if (mPipeline && mPipelineFormat == format)
			return true;
		if (mPipeline) {
			mPipeline->Release();
			mPipeline = nullptr;
		}

		D3D12_INPUT_ELEMENT_DESC layout[] = {
			{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
				D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8,
				D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16,
				D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		};
		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
		desc.pRootSignature = mRootSignature;
		desc.VS.pShaderBytecode = mShaderVS.data();
		desc.VS.BytecodeLength = mShaderVS.size();
		desc.PS.pShaderBytecode = mShaderPS.data();
		desc.PS.BytecodeLength = mShaderPS.size();
		desc.InputLayout.pInputElementDescs = layout;
		desc.InputLayout.NumElements = ARRAYSIZE(layout);
		desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		desc.BlendState.RenderTarget[0].BlendEnable = TRUE;
		desc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
		desc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
		desc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
		desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
		desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
		desc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
		desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		desc.DepthStencilState.DepthEnable = FALSE;
		desc.DepthStencilState.StencilEnable = FALSE;
		desc.SampleMask = UINT_MAX;
		desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		desc.NumRenderTargets = 1;
		desc.RTVFormats[0] = format;
		desc.SampleDesc.Count = 1;
		HRESULT hr = mDevice->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&mPipeline));
		if (FAILED(hr)) {
			DX12_LOG_FLUSH("DX12InGameTextOverlay",
				"event=pipeline_create_failed format=%d hr=0x%lx",
				static_cast<int>(format), hr);
			return false;
		}
		mPipelineFormat = format;
		if (!mPipelineLogged) {
			mPipelineLogged = true;
			DX12_LOG_FLUSH("DX12InGameTextOverlay",
				"event=pipeline_ready format=%d pso=%p", static_cast<int>(format),
				static_cast<void *>(mPipeline));
		}
		return true;
	}

	// Rasterizes the printable ASCII range with GDI into an R8 alpha atlas.
	// No font files or embedded blobs: Consolas is guaranteed on any Windows
	// that can run a DX12 game, and GDI gives clean antialiased glyphs.
	bool BuildFontAtlas(std::vector<uint8_t> *alpha)
	{
		HDC screen = GetDC(nullptr);
		HDC hdc = CreateCompatibleDC(screen);
		ReleaseDC(nullptr, screen);
		if (!hdc)
			return false;
		HFONT font = CreateFontW(
			-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
			FIXED_PITCH | FF_MODERN, L"Consolas");
		if (!font) {
			DeleteDC(hdc);
			return false;
		}
		HGDIOBJ oldFont = SelectObject(hdc, font);
		TEXTMETRICW metrics = {};
		GetTextMetricsW(hdc, &metrics);
		mCellW = static_cast<float>(metrics.tmAveCharWidth);
		mCellH = static_cast<float>(metrics.tmHeight + metrics.tmExternalLeading);
		const UINT cellW = static_cast<UINT>(mCellW);
		const UINT cellH = static_cast<UINT>(mCellH);
		const UINT atlasW = cellW * kAtlasCols;
		const UINT atlasH = cellH * kAtlasRows;
		mDynCellW = cellW * 2;
		mDynCellH = cellH;

		BITMAPINFO bmi = {};
		bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
		bmi.bmiHeader.biWidth = static_cast<LONG>(atlasW);
		bmi.bmiHeader.biHeight = -static_cast<LONG>(atlasH); // top-down
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		void *bits = nullptr;
		HBITMAP bitmap = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
		if (!bitmap || !bits) {
			SelectObject(hdc, oldFont);
			DeleteObject(font);
			DeleteDC(hdc);
			return false;
		}
		HGDIOBJ oldBitmap = SelectObject(hdc, bitmap);
		HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
		RECT fill = { 0, 0, static_cast<LONG>(atlasW), static_cast<LONG>(atlasH) };
		FillRect(hdc, &fill, black);
		SetTextColor(hdc, RGB(255, 255, 255));
		SetBkMode(hdc, TRANSPARENT);

		for (UINT glyph = 0; glyph < kGlyphCount; ++glyph) {
			const wchar_t ch = static_cast<wchar_t>(kFirstGlyph + glyph);
			const UINT col = glyph % kAtlasCols;
			const UINT row = glyph / kAtlasCols;
			RECT cell = {
				static_cast<LONG>(col * cellW), static_cast<LONG>(row * cellH),
				static_cast<LONG>((col + 1) * cellW), static_cast<LONG>((row + 1) * cellH)
			};
			ExtTextOutW(hdc, cell.left, cell.top, ETO_CLIPPED, &cell, &ch, 1, nullptr);
		}

		alpha->resize(static_cast<size_t>(atlasW) * atlasH);
		const uint8_t *pixels = static_cast<const uint8_t *>(bits);
		for (size_t i = 0; i < alpha->size(); ++i)
			(*alpha)[i] = pixels[i * 4 + 2]; // white text: any channel works

		// The one cell the glyph range does not use is filled opaque white and
		// reserved for solid quads (the HUD backdrop). Filling it here rather
		// than adding a second pipeline means a rectangle costs one vertex
		// quad and no state of its own.
		const UINT solidCol = kSolidCell % kAtlasCols;
		const UINT solidRow = kSolidCell / kAtlasCols;
		for (UINT row = solidRow * cellH; row < (solidRow + 1) * cellH; ++row) {
			uint8_t *dst = alpha->data() + static_cast<size_t>(row) * atlasW +
				solidCol * cellW;
			memset(dst, 255, cellW);
		}

		mAtlasW = atlasW;
		mAtlasH = atlasH;
		SelectObject(hdc, oldBitmap);
		DeleteObject(bitmap);
		SelectObject(hdc, oldFont);
		DeleteObject(font);
		DeleteDC(hdc);
		return true;
	}

	// One-time font atlas upload on the render thread with the game queue
	// available. The SRV is published after successful queue submission, a failed
	// attempt is cooled down instead of being rebuilt every frame, and the
	// upload buffer is owned by the object because the GPU reads it.
	bool EnsureFontTexture(IDXGISwapChain *swapChain, ID3D12CommandQueue *queue)
	{
		(void)swapChain;
		if (mFontTextureReady)
			return true;
		if (!queue)
			return false;
		const LONG present = DX12RuntimeState::GetPresentCount();
		if (mFontInitFailed && present < mFontRetryPresent)
			return false;

		std::vector<uint8_t> alpha;
		if (!BuildFontAtlas(&alpha))
			return FailFontTexture("build_atlas", true);

		D3D12_HEAP_PROPERTIES defaultHeap = {};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC textureDesc = {};
		textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		textureDesc.Width = mAtlasW;
		textureDesc.Height = mAtlasH;
		textureDesc.DepthOrArraySize = 1;
		textureDesc.MipLevels = 1;
		textureDesc.Format = DXGI_FORMAT_R8_UNORM;
		textureDesc.SampleDesc.Count = 1;
		HRESULT hr = mDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mFontTexture));
		if (FAILED(hr)) {
			mFontTexture = nullptr;
			return FailFontTexture("texture_create", true);
		}

		const UINT rowPitch = (mAtlasW + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) &
			~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
		const UINT64 uploadBytes = static_cast<UINT64>(rowPitch) * mAtlasH;
		D3D12_HEAP_PROPERTIES uploadHeap = {};
		uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC bufferDesc = {};
		bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bufferDesc.Width = uploadBytes;
		bufferDesc.Height = 1;
		bufferDesc.DepthOrArraySize = 1;
		bufferDesc.MipLevels = 1;
		bufferDesc.SampleDesc.Count = 1;
		bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ID3D12Resource *upload = nullptr;
		hr = mDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload));
		if (FAILED(hr))
			return FailFontTexture("upload_create", true);
		uint8_t *mapped = nullptr;
		if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void **>(&mapped)))) {
			upload->Release();
			return FailFontTexture("upload_map", true);
		}
		for (UINT row = 0; row < mAtlasH; ++row)
			memcpy(mapped + static_cast<size_t>(row) * rowPitch,
				alpha.data() + static_cast<size_t>(row) * mAtlasW, mAtlasW);
		// Keep mFontUploadBuffer persistently mapped for on-demand Unicode/CJK glyph uploads.
		if (mFontUploadBuffer) {
			if (mFontUploadData)
				mFontUploadBuffer->Unmap(0, nullptr);
			mFontUploadBuffer->Release();
		}
		mFontUploadBuffer = upload;
		mFontUploadData = mapped;
		mFontUploadRowPitch = rowPitch;
		mDynamicGlyphs.clear();
		mPendingGlyphUploads.clear();
		mNextDynamicSlot = 0;
		memset(mDynamicSlotBuildId, 0, sizeof(mDynamicSlotBuildId));
		memset(mDynamicSlotFence, 0, sizeof(mDynamicSlotFence));

		Bunny::DX12PresentOverlayChannel *channel =
			Bunny::DX12PresentOverlayChannel::ForDevice(mDevice);
		if (!channel)
			return FailFontTexture("channel_unavailable", true);
		Bunny::DX12PresentOverlayChannel::RecordScope recordScope(channel);
		ID3D12GraphicsCommandList *commandList = channel->BeginRecord(false);
		if (!commandList)
			return FailFontTexture(channel->LastFailure(), true);
		D3D12_TEXTURE_COPY_LOCATION dst = {};
		dst.pResource = mFontTexture;
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION src = {};
		src.pResource = upload;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = 0;
		src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8_UNORM;
		src.PlacedFootprint.Footprint.Width = mAtlasW;
		src.PlacedFootprint.Footprint.Height = mAtlasH;
		src.PlacedFootprint.Footprint.Depth = 1;
		src.PlacedFootprint.Footprint.RowPitch = rowPitch;
		commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		ResourceTransition(commandList, mFontTexture,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		// Past this point the texture may already be referenced by submitted
		// GPU work, so it is never released early: a failure keeps it and
		// stops retrying rather than risking work against freed memory.
		if (!channel->Submit(queue))
			return FailFontTexture(channel->LastFailure(), false);

		// The channel orders every subsequent overlay draw after this upload,
		// including a handoff to another presentation queue. Creating the CPU
		// descriptor needs no GPU completion; the upload stays owned here.
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = DXGI_FORMAT_R8_UNORM;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		mDevice->CreateShaderResourceView(
			mFontTexture, &srvDesc, mSrvHeap->GetCPUDescriptorHandleForHeapStart());
		mFontTextureReady = true;
		mFontInitFailed = false;
		DX12_LOG_FLUSH("DX12InGameTextOverlay",
			"event=font_atlas_ready atlas=%ux%u cell=%ux%u",
			mAtlasW, mAtlasH,
			static_cast<UINT>(mCellW), static_cast<UINT>(mCellH));
		return true;
	}

	// `dropTexture` is false only once the copy may have reached the GPU: the
	// half-built texture is then kept (a retry could otherwise race in-flight
	// work) and no further attempt is made, because reaching this state means
	// the queue or the device is already unusable.
	bool FailFontTexture(const char *stage, bool dropTexture)
	{
		if (dropTexture && mFontTexture) {
			mFontTexture->Release();
			mFontTexture = nullptr;
		}
		mFontTextureReady = false;
		mFontInitFailed = true;
		mFontRetryPresent = dropTexture ?
			DX12RuntimeState::GetPresentCount() + kFontRetryFrames : kFontNoRetry;
		DX12_LOG_FLUSH("DX12InGameTextOverlay",
			"event=font_atlas_failed stage=%s retry=%s",
			stage, dropTexture ? "cooldown" : "never");
		return false;
	}

	// Returns the next writable vertex slot after its previous submission
	// retired, or nullptr when that slot is still in flight: overwriting
	// memory the GPU is reading is worse than dropping one text frame.
	void *AcquireVertexSlot()
	{
		const UINT64 completed = mFence->GetCompletedValue();
		for (UINT i = 1; i <= kVertexSlotCount; ++i) {
			const UINT next = (mVertexCursor + i) % kVertexSlotCount;
			if (mSlotFenceValues[next] > completed)
				continue;
			mVertexCursor = next;
			return static_cast<uint8_t *>(mVertexData) +
				static_cast<size_t>(next) * kVertexSlotBytes;
		}
		return nullptr;
	}

	// ------------------------------------------------------------------
	// Text layout: monospace cells emitted in *pixel* space. The vertex shader
	// applies the pixel-to-NDC scale from a root constant, so the geometry is
	// resolution independent and an unchanged report can be re-submitted
	// without touching the upload heap.
	// ------------------------------------------------------------------
	void GlyphUv(UINT cell, float *u0, float *v0, float *u1, float *v1) const
	{
		const UINT col = cell % kAtlasCols;
		const UINT row = cell / kAtlasCols;
		const float atlasW = static_cast<float>(mAtlasW);
		const float atlasH = static_cast<float>(mAtlasH);
		*u0 = (col * mCellW) / atlasW;
		*v0 = (row * mCellH) / atlasH;
		*u1 = ((col + 1) * mCellW) / atlasW;
		*v1 = ((row + 1) * mCellH) / atlasH;
	}

	void EmitQuad(float px, float py, float w, float h, UINT cell, const float color[4])
	{
		if (mVertices.size() + 4 > kMaxChars * 4)
			return;
		float u0 = 0.0f;
		float v0 = 0.0f;
		float u1 = 0.0f;
		float v1 = 0.0f;
		GlyphUv(cell, &u0, &v0, &u1, &v1);
		EmitQuadUv(px, py, w, h, u0, v0, u1, v1, color);
	}

	void EmitQuadUv(
		float px, float py, float w, float h,
		float u0, float v0, float u1, float v1, const float color[4])
	{
		if (mVertices.size() + 4 > kMaxChars * 4)
			return;
		const float x1 = px + w;
		const float y1 = py + h;
		mVertices.push_back({ px, py, u0, v0, color[0], color[1], color[2], color[3] });
		mVertices.push_back({ x1, py, u1, v0, color[0], color[1], color[2], color[3] });
		mVertices.push_back({ x1, y1, u1, v1, color[0], color[1], color[2], color[3] });
		mVertices.push_back({ px, y1, u0, v1, color[0], color[1], color[2], color[3] });
	}

	bool EnsureDynamicGdiResources()
	{
		if (mDynamicDc && mDynamicFont && mDynamicBitmap && mDynamicBits)
			return true;
		if (!mDynCellW || !mDynCellH)
			return false;
		HDC screen = GetDC(nullptr);
		mDynamicDc = CreateCompatibleDC(screen);
		ReleaseDC(nullptr, screen);
		if (!mDynamicDc)
			return false;
		mDynamicFont = CreateFontW(
			-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
			DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
		if (!mDynamicFont) {
			mDynamicFont = CreateFontW(
				-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
				OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
				DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
		}
		if (!mDynamicFont)
			return false;
		BITMAPINFO bmi = {};
		bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
		bmi.bmiHeader.biWidth = static_cast<LONG>(mDynCellW);
		bmi.bmiHeader.biHeight = -static_cast<LONG>(mDynCellH);
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		mDynamicBitmap = CreateDIBSection(mDynamicDc, &bmi, DIB_RGB_COLORS, &mDynamicBits, nullptr, 0);
		if (!mDynamicBitmap || !mDynamicBits)
			return false;
		SelectObject(mDynamicDc, mDynamicBitmap);
		SelectObject(mDynamicDc, mDynamicFont);
		SetTextColor(mDynamicDc, RGB(255, 255, 255));
		SetBkMode(mDynamicDc, TRANSPARENT);
		return true;
	}

	const DynamicGlyphEntry *ResolveDynamicGlyph(wchar_t ch)
	{
		auto it = mDynamicGlyphs.find(ch);
		if (it != mDynamicGlyphs.end()) {
			mDynamicSlotBuildId[it->second.slot] = mBuildId;
			return &it->second;
		}
		if (!mFontUploadData || !mDynCellW || !mDynCellH || !EnsureDynamicGdiResources())
			return nullptr;
		const UINT64 completedFence = mFence ? mFence->GetCompletedValue() : UINT64_MAX;
		UINT slot = UINT_MAX;
		for (UINT probe = 0; probe < kDynamicSlotCount; ++probe) {
			const UINT candidate = (mNextDynamicSlot + probe) % kDynamicSlotCount;
			if (mDynamicSlotBuildId[candidate] == mBuildId)
				continue;
			if (mDynamicSlotFence[candidate] > completedFence)
				continue;
			slot = candidate;
			break;
		}
		if (slot == UINT_MAX)
			return nullptr;
		mNextDynamicSlot = (slot + 1) % kDynamicSlotCount;
		for (auto evictIt = mDynamicGlyphs.begin(); evictIt != mDynamicGlyphs.end(); ++evictIt) {
			if (evictIt->second.slot == slot) {
				mDynamicGlyphs.erase(evictIt);
				break;
			}
		}

		HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
		RECT fill = { 0, 0, static_cast<LONG>(mDynCellW), static_cast<LONG>(mDynCellH) };
		FillRect(mDynamicDc, &fill, black);
		SIZE extent = {};
		GetTextExtentPoint32W(mDynamicDc, &ch, 1, &extent);
		ExtTextOutW(mDynamicDc, 0, 0, ETO_CLIPPED, &fill, &ch, 1, nullptr);

		const UINT dynCol = slot % kDynamicCols;
		const UINT dynRow = slot / kDynamicCols;
		const UINT pxX = dynCol * mDynCellW;
		const UINT pxY = (kAsciiAtlasRows + dynRow) * mDynCellH;
		const uint8_t *pixels = static_cast<const uint8_t *>(mDynamicBits);
		for (UINT row = 0; row < mDynCellH; ++row) {
			uint8_t *dst = mFontUploadData + static_cast<size_t>(pxY + row) * mFontUploadRowPitch + pxX;
			const uint8_t *src = pixels + static_cast<size_t>(row) * mDynCellW * 4;
			for (UINT col = 0; col < mDynCellW; ++col)
				dst[col] = src[col * 4 + 2];
		}

		DynamicGlyphEntry entry;
		entry.slot = slot;
		entry.pxX = pxX;
		entry.pxY = pxY;
		float adv = static_cast<float>(extent.cx > 0 ? extent.cx : static_cast<LONG>(mCellW));
		if (adv < mCellW)
			adv = mCellW;
		if (adv > static_cast<float>(mDynCellW))
			adv = static_cast<float>(mDynCellW);
		entry.advanceW = adv;

		mDynamicSlotBuildId[slot] = mBuildId;
		mPendingGlyphUploads.push_back({ pxX, pxY, mDynCellW, mDynCellH });
		auto [inserted, _] = mDynamicGlyphs.emplace(ch, entry);
		return &inserted->second;
	}

	void FlushPendingGlyphUploads(ID3D12GraphicsCommandList *commandList)
	{
		if (mPendingGlyphUploads.empty() || !mFontTexture || !mFontUploadBuffer || !commandList)
			return;
		ResourceTransition(commandList, mFontTexture,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_TEXTURE_COPY_LOCATION dst = {};
		dst.pResource = mFontTexture;
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION src = {};
		src.pResource = mFontUploadBuffer;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = 0;
		src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8_UNORM;
		src.PlacedFootprint.Footprint.Width = mAtlasW;
		src.PlacedFootprint.Footprint.Height = mAtlasH;
		src.PlacedFootprint.Footprint.Depth = 1;
		src.PlacedFootprint.Footprint.RowPitch = mFontUploadRowPitch;
		for (const PendingGlyphUpload &tile : mPendingGlyphUploads) {
			D3D12_BOX box = {};
			box.left = tile.pxX;
			box.top = tile.pxY;
			box.front = 0;
			box.right = tile.pxX + tile.width;
			box.bottom = tile.pxY + tile.height;
			box.back = 1;
			commandList->CopyTextureRegion(&dst, tile.pxX, tile.pxY, 0, &src, &box);
		}
		ResourceTransition(commandList, mFontTexture,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		mPendingGlyphUploads.clear();
	}

	float EmitChar(wchar_t ch, float px, float py, const float color[4])
	{
		if (ch >= kFirstGlyph && ch < kFirstGlyph + kGlyphCount) {
			EmitQuad(px, py, mCellW, mCellH,
				static_cast<UINT>(ch - kFirstGlyph), color);
			return mCellW;
		}
		if (ch >= 127) {
			if (const DynamicGlyphEntry *dyn = ResolveDynamicGlyph(ch)) {
				const float atlasW = static_cast<float>(mAtlasW);
				const float atlasH = static_cast<float>(mAtlasH);
				const float u0 = static_cast<float>(dyn->pxX) / atlasW;
				const float v0 = static_cast<float>(dyn->pxY) / atlasH;
				const float u1 = static_cast<float>(dyn->pxX + mDynCellW) / atlasW;
				const float v1 = static_cast<float>(dyn->pxY + mDynCellH) / atlasH;
				EmitQuadUv(px, py, static_cast<float>(mDynCellW), static_cast<float>(mDynCellH),
					u0, v0, u1, v1, color);
				return dyn->advanceW;
			}
		}
		EmitQuad(px, py, mCellW, mCellH,
			static_cast<UINT>(L'?' - kFirstGlyph), color);
		return mCellW;
	}

	float MeasureCharWidth(wchar_t ch, bool monospace)
	{
		if (ch >= kFirstGlyph && ch < kFirstGlyph + kGlyphCount)
			return mCellW;
		if (ch >= 127) {
			const DynamicGlyphEntry *dyn = ResolveDynamicGlyph(ch);
			if (!dyn)
				return mCellW;
			if (monospace)
				return dyn->advanceW > mCellW * 1.1f ? (mCellW * 2.0f) : mCellW;
			return dyn->advanceW;
		}
		return mCellW;
	}

	float MeasureLineWidth(const wchar_t *line, size_t length, bool monospace = false)
	{
		float total = 0.0f;
		for (size_t i = 0; i < length; ++i)
			total += MeasureCharWidth(line[i], monospace);
		return total;
	}

	// A glyph drawn at a fraction of its atlas cell. The HUD uses this to fit
	// three columns of rows on screen; the hunting text keeps the unscaled
	// path above, so its appearance is unchanged.
	//
	// The half-texel UV inset matters: a quad smaller than its cell would
	// otherwise let the bilinear tap at the cell edge reach the next glyph in
	// the atlas row and print a sliver of it.
	float EmitCharScaled(wchar_t ch, float px, float py, float scale, const float color[4])
	{
		if (ch >= kFirstGlyph && ch < kFirstGlyph + kGlyphCount) {
			float u0 = 0.0f;
			float v0 = 0.0f;
			float u1 = 0.0f;
			float v1 = 0.0f;
			GlyphUv(static_cast<UINT>(ch - kFirstGlyph), &u0, &v0, &u1, &v1);
			if (scale < 1.0f) {
				const float du = 0.5f / static_cast<float>(mAtlasW);
				const float dv = 0.5f / static_cast<float>(mAtlasH);
				u0 += du;
				u1 -= du;
				v0 += dv;
				v1 -= dv;
			}
			EmitQuadUv(px, py, mCellW * scale, mCellH * scale,
				u0, v0, u1, v1, color);
			return mCellW * scale;
		}
		if (ch >= 127) {
			if (const DynamicGlyphEntry *dyn = ResolveDynamicGlyph(ch)) {
				const float atlasW = static_cast<float>(mAtlasW);
				const float atlasH = static_cast<float>(mAtlasH);
				float u0 = static_cast<float>(dyn->pxX) / atlasW;
				float v0 = static_cast<float>(dyn->pxY) / atlasH;
				float u1 = static_cast<float>(dyn->pxX + mDynCellW) / atlasW;
				float v1 = static_cast<float>(dyn->pxY + mDynCellH) / atlasH;
				if (scale < 1.0f) {
					const float du = 0.5f / atlasW;
					const float dv = 0.5f / atlasH;
					u0 += du;
					u1 -= du;
					v0 += dv;
					v1 -= dv;
				}
				EmitQuadUv(px, py,
					static_cast<float>(mDynCellW) * scale,
					static_cast<float>(mDynCellH) * scale,
					u0, v0, u1, v1, color);
				const float monoAdv = dyn->advanceW > mCellW * 1.1f ? (mCellW * 2.0f) : mCellW;
				return monoAdv * scale;
			}
		}
		float u0 = 0.0f;
		float v0 = 0.0f;
		float u1 = 0.0f;
		float v1 = 0.0f;
		GlyphUv(static_cast<UINT>(L'?' - kFirstGlyph), &u0, &v0, &u1, &v1);
		if (scale < 1.0f) {
			const float du = 0.5f / static_cast<float>(mAtlasW);
			const float dv = 0.5f / static_cast<float>(mAtlasH);
			u0 += du;
			u1 -= du;
			v0 += dv;
			v1 -= dv;
		}
		EmitQuadUv(px, py, mCellW * scale, mCellH * scale,
			u0, v0, u1, v1, color);
		return mCellW * scale;
	}

	// A filled rectangle. All four corners sample the *centre* of the reserved
	// white cell, so linear filtering cannot pull a neighbouring glyph in and
	// the rectangle needs no second pipeline, root signature or blend state.
	void EmitSolid(float px, float py, float w, float h, const float color[4])
	{
		if (mVertices.size() + 4 > kMaxChars * 4)
			return;
		const UINT col = kSolidCell % kAtlasCols;
		const UINT row = kSolidCell / kAtlasCols;
		const float u = (col + 0.5f) * mCellW / static_cast<float>(mAtlasW);
		const float v = (row + 0.5f) * mCellH / static_cast<float>(mAtlasH);
		const float x1 = px + w;
		const float y1 = py + h;
		mVertices.push_back({ px, py, u, v, color[0], color[1], color[2], color[3] });
		mVertices.push_back({ x1, py, u, v, color[0], color[1], color[2], color[3] });
		mVertices.push_back({ x1, y1, u, v, color[0], color[1], color[2], color[3] });
		mVertices.push_back({ px, y1, u, v, color[0], color[1], color[2], color[3] });
	}

	void EmitLine(const wchar_t *line, size_t length, float px, float py, const float color[4], bool monospace = false)
	{
		float cursorX = px;
		for (size_t i = 0; i < length; ++i) {
			const float adv = EmitChar(line[i], cursorX, py, color);
			if (monospace)
				cursorX += (line[i] >= 127 && adv > mCellW * 1.1f) ? (mCellW * 2.0f) : mCellW;
			else
				cursorX += adv;
		}
	}

	void EmitLineOutlined(const wchar_t *line, size_t length, float px, float py, const float color[4])
	{
		EmitLine(line, length, px + 1.0f, py + 1.0f, kOutlineColor);
		EmitLine(line, length, px, py, color);
	}

	// Emits a UTF-8 profiling HUD segment, taking the fast ASCII path when all
	// bytes are < 0x80 and routing multi-byte Unicode/CJK through the dynamic
	// glyph atlas while clipping cleanly by visual width.
	void EmitUtf8Line(
		const char *text, size_t length, float px, float py,
		float maxWidth, float scale, const float color[4])
	{
		if (!text || length == 0)
			return;
		const float maxX = maxWidth > 0.0f ? (px + maxWidth + 0.01f) : 0.0f;
		bool hasNonAscii = false;
		for (size_t i = 0; i < length; ++i) {
			if (static_cast<unsigned char>(text[i]) >= 0x80) {
				hasNonAscii = true;
				break;
			}
		}
		float cursorX = px;
		if (!hasNonAscii) {
			const float cellW = mCellW * scale;
			for (size_t i = 0; i < length; ++i) {
				if (maxWidth > 0.0f && cursorX + cellW > maxX)
					break;
				cursorX += EmitCharScaled(
					static_cast<wchar_t>(static_cast<unsigned char>(text[i])),
					cursorX, py, scale, color);
			}
			return;
		}
		wchar_t stackBuf[256];
		std::wstring heapBuf;
		const wchar_t *wptr = nullptr;
		int wlen = MultiByteToWideChar(
			CP_UTF8, 0, text, static_cast<int>(length),
			stackBuf, static_cast<int>(ARRAYSIZE(stackBuf)));
		if (wlen > 0) {
			wptr = stackBuf;
		} else if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
			const int needed = MultiByteToWideChar(
				CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0);
			if (needed > 0) {
				heapBuf.resize(static_cast<size_t>(needed));
				wlen = MultiByteToWideChar(
					CP_UTF8, 0, text, static_cast<int>(length),
					heapBuf.data(), needed);
				if (wlen > 0)
					wptr = heapBuf.data();
			}
		}
		if (!wptr || wlen <= 0)
			return;
		for (int i = 0; i < wlen; ++i) {
			const float adv = MeasureCharWidth(wptr[i], true) * scale;
			if (maxWidth > 0.0f && cursorX + adv > maxX)
				break;
			cursorX += EmitCharScaled(wptr[i], cursorX, py, scale, color);
		}
	}

	float EmitLineCentered(const wchar_t *line, float py, const float color[4], bool outlined = false)
	{
		const size_t length = line ? wcslen(line) : 0;
		const float width = MeasureLineWidth(line, length);
		float px = (mBackW - width) * 0.5f;
		if (px < kTextMarginX)
			px = kTextMarginX;
		if (outlined)
			EmitLineOutlined(line, length, px, py, color);
		else
			EmitLine(line, length, px, py, color);
		return py + mCellH + kLineGap;
	}

	float EmitLinesCentered(const wchar_t *text, float py, const float color[4], bool outlined = false)
	{
		for (const wchar_t *line = text; line && *line;) {
			const wchar_t *end = wcschr(line, L'\n');
			const size_t length = end ? static_cast<size_t>(end - line) : wcslen(line);
			const float width = MeasureLineWidth(line, length);
			float px = (mBackW - width) * 0.5f;
			if (px < kTextMarginX)
				px = kTextMarginX;
			if (outlined)
				EmitLineOutlined(line, length, px, py, color);
			else
				EmitLine(line, length, px, py, color);
			py += mCellH + kLineGap;
			line = end ? end + 1 : nullptr;
		}
		return py;
	}

	float EmitLinesLeft(const wchar_t *text, float py, const float color[4], float px = kTextMarginX)
	{
		for (const wchar_t *line = text; line && *line;) {
			const wchar_t *end = wcschr(line, L'\n');
			const size_t length = end ? static_cast<size_t>(end - line) : wcslen(line);
			EmitLine(line, length, px, py, color);
			py += mCellH + kLineGap;
			line = end ? end + 1 : nullptr;
		}
		return py;
	}

	void WrapNoticeText(
		const std::wstring &text, float maxWidth, bool monospace,
		std::vector<std::wstring> &outLines, float &maxLineWidth)
	{
		const float limit = (std::max)(maxWidth, mCellW * 4.0f);
		for (const wchar_t *line = text.c_str(); line && *line;) {
			const wchar_t *end = wcschr(line, L'\n');
			const size_t rawLen = end ? static_cast<size_t>(end - line) : wcslen(line);
			size_t pos = 0;
			if (rawLen == 0) {
				outLines.emplace_back();
			}
			while (pos < rawLen) {
				float width = 0.0f;
				size_t count = 0;
				size_t lastBreak = 0;
				while (pos + count < rawLen) {
					const wchar_t ch = line[pos + count];
					const float cw = MeasureCharWidth(ch, monospace);
					if (count > 0 && width + cw > limit)
						break;
					width += cw;
					++count;
					if (ch == L' ' || ch == L'\t' || ch == L'/' || ch == L'\\')
						lastBreak = count;
				}
				size_t take = count;
				if (pos + count < rawLen && lastBreak > 0) {
					take = lastBreak;
					width = MeasureLineWidth(line + pos, take, monospace);
				}
				if (take == 0)
					take = 1;
				size_t trimmed = take;
				while (trimmed > 0 && (line[pos + trimmed - 1] == L' ' || line[pos + trimmed - 1] == L'\t'))
					--trimmed;
				outLines.emplace_back(line + pos, trimmed);
				const float actualW = MeasureLineWidth(line + pos, trimmed, monospace);
				if (actualW > maxLineWidth)
					maxLineWidth = actualW;
				pos += take;
				while (pos < rawLen && (line[pos] == L' ' || line[pos] == L'\t'))
					++pos;
			}
			line = end ? end + 1 : nullptr;
		}
	}

	float EmitNoticeStack(const std::vector<DX12OverlayNotice> &notices, float py)
	{
		if (notices.empty())
			return py;
		const bool allowWrap = mBackW >= 200.0f;
		const float maxNoticeW = (std::max)(mCellW * 8.0f, mBackW - 2.0f * kTextMarginX);
		std::vector<std::vector<std::wstring>> wrappedByNotice(notices.size());
		float maxWidth = 0.0f;
		size_t totalLines = 0;
		for (size_t i = 0; i < notices.size(); ++i) {
			const std::wstring displayText =
				DX12OverlayStatusState::LocalizeNoticeForDisplay(notices[i].text.c_str());
			if (allowWrap) {
				WrapNoticeText(displayText, maxNoticeW, notices[i].monospace, wrappedByNotice[i], maxWidth);
			} else {
				for (const wchar_t *line = displayText.c_str(); line && *line;) {
					const wchar_t *end = wcschr(line, L'\n');
					const size_t len = end ? static_cast<size_t>(end - line) : wcslen(line);
					const float w = MeasureLineWidth(line, len, notices[i].monospace);
					if (w > maxWidth)
						maxWidth = w;
					wrappedByNotice[i].emplace_back(line, len);
					line = end ? end + 1 : nullptr;
				}
			}
			totalLines += wrappedByNotice[i].size();
		}
		if (totalLines == 0)
			return py;
		const float boxX = (std::max)(0.0f, kTextMarginX - kNoticePadding);
		const float boxY = (std::max)(0.0f, py - kNoticePadding);
		const float boxW = (std::min)(maxWidth + 2.0f * kNoticePadding, mBackW - boxX - kNoticePadding);
		const float boxH = static_cast<float>(totalLines) * (mCellH + kLineGap) - kLineGap + 2.0f * kNoticePadding;
		EmitSolid(boxX, boxY, boxW, boxH, kHudBackdrop);
		float textY = py;
		for (size_t i = 0; i < notices.size(); ++i) {
			float color4[4];
			ColorFromRef(notices[i].color, color4);
			for (const std::wstring &wline : wrappedByNotice[i]) {
				EmitLine(wline.c_str(), wline.size(), kTextMarginX, textY, color4, notices[i].monospace);
				textY += mCellH + kLineGap;
			}
		}
		return boxY + boxH + kLineGap;
	}

	// ------------------------------------------------------------------
	// Profiling panel: the full-screen three-column report.
	//
	// Every report line carries the column it belongs to as a leading marker
	// byte (DX12ProfilingLayout::kColumnMark + index); a line without one is a
	// full-width title. Columns start at fixed fractions of the usable width,
	// so 1080p, 1440p and ultrawide differ only in how many characters fit and
	// never in where a column begins.
	//
	// Rows that do not fit above the bottom margin are dropped here rather
	// than left to the formatter's row budget: the formatter cannot know the
	// back-buffer height, and a report cut off by the screen edge would hide
	// whole columns. The backdrop height uses a grow-only high-water mark for
	// the current view, so a report that gains or loses a row between intervals
	// cannot make the centred hunting text below it drift.
	// ------------------------------------------------------------------
	float EmitProfilingPanel(
		const char *report, size_t reportLength, float topY, bool hunting)
	{
		if (!report || !reportLength)
			return topY;

		// The high-water mark belongs to one view: a new view starts from its
		// own height instead of inheriting the previous one's.
		const LONG mode = static_cast<LONG>(DX12ProfilingHud::GetMode());
		if (mode != mHudRowPadMode) {
			mHudRowPadMode = mode;
			mHudRowPad = 0;
		}

		const float cellH = mCellH * kHudFontScale;
		const float cellW = mCellW * kHudFontScale;
		const float lineH = cellH + kHudRowGap;
		const float panelBottom = hunting
			? topY + (mBackH - 2.0f * kTextMarginY) * (1.0f - kHudHuntReserveFrac)
			: mBackH - kTextMarginY;
		const int maxRows = static_cast<int>(
			(panelBottom - topY - 2.0f * kHudPadding) / lineH);
		// Row count comes from the row index built when the report was
		// published (a trailing newline ends the last row instead of starting
		// an empty one).
		const int rows = mHudReportRows;
		if (rows <= 0 || maxRows <= 0)
			return topY;
		if (rows > mHudRowPad)
			mHudRowPad = rows;
		if (mHudRowPad > maxRows)
			mHudRowPad = maxRows;

		const float usable = mBackW - 2.0f * kTextMarginX;
		const float textX = kTextMarginX + kHudPadding;
		const float panelH = mHudRowPad * lineH + 2.0f * kHudPadding;
		EmitSolid(kTextMarginX, topY, usable, panelH, kHudBackdrop);

		// Tell the writer what this screen holds before drawing what it already
		// wrote. The render thread is the only side that knows the back-buffer
		// size and the rasterised cell metrics, and the writer is the only side
		// that can shorten a row before it is drawn; one measurement per change
		// replaces the resolution both sides used to assume - which is how three
		// columns ended up overlapping a 1280x720 window formatted for 1920.
		PublishHudBudget(maxRows, usable, textX, cellW);

		const int visible = rows < maxRows ? rows : maxRows;
		const float textTop = topY + kHudPadding;
		for (int row = 0; row < visible; ++row) {
			const HudRow &content = mHudReportRow[row];
			const float y = textTop + row * lineH;
			for (int segment = 0; segment < content.segments; ++segment) {
				const HudSegment &piece = content.segment[segment];
				// Clipped to the column's visual width (or full panel width for
				// unmarked title / TopCommandLists / TopCommands lines).
				const float maxW = piece.fullWidth
					? (usable - 2.0f * kHudPadding)
					: (static_cast<float>(mHudColumnChars[piece.column]) * cellW);
				const float startX = piece.fullWidth
					? textX
					: (textX + usable * DX12ProfilingLayout::kColumnX[piece.column]);
				EmitUtf8Line(piece.text, piece.length,
					startX, y, maxW, kHudFontScale, kHudColor);
			}
		}
		return topY + panelH;
	}

	// Measures the budget the writer formats against, and publishes it when the
	// measurement changed. The column counts are kept locally as well because the
	// draw loop clips with them on every frame, while the publish itself costs
	// one comparison in the steady state.
	void PublishHudBudget(int rows, float usable, float textX, float cellW)
	{
		DX12ProfilingBudget budget;
		budget.rows = rows;
		budget.lineChars = static_cast<int>((usable - 2.0f * kHudPadding) / cellW);
		for (int column = 0; column < DX12ProfilingLayout::kColumnCount; ++column) {
			const float x = textX + usable * DX12ProfilingLayout::kColumnX[column];
			const float nextX = column + 1 < DX12ProfilingLayout::kColumnCount
				? textX + usable * DX12ProfilingLayout::kColumnX[column + 1]
				: textX + usable;
			// One cell of gap: a column that ends exactly where the next one
			// starts reads as a single run-on line.
			const int chars = static_cast<int>((nextX - x - cellW) / cellW);
			budget.columnChars[column] = chars;
			mHudColumnChars[column] = chars > 0 ? chars : 0;
		}
		if (!BudgetChanged(budget))
			return;
		mHudBudget = budget;
		mHudBudgetLive = true;
		DX12ProfilingHud::PublishBudget(budget);
	}

	bool BudgetChanged(const DX12ProfilingBudget &budget) const
	{
		if (!mHudBudgetLive || budget.rows != mHudBudget.rows ||
		    budget.lineChars != mHudBudget.lineChars)
			return true;
		for (int column = 0; column < DX12ProfilingLayout::kColumnCount; ++column) {
			if (budget.columnChars[column] != mHudBudget.columnChars[column])
				return true;
		}
		return false;
	}

	// Splits the report once per change into rows of column segments, dropping
	// the marker bytes from the text itself: scanning the block per frame would
	// be wasted work on a render thread, and the block only changes when the
	// writer publishes.
	void IndexReport(const char *report, size_t reportLength)
	{
		mHudReportRows = 0;
		const char *line = report;
		while (line && *line && mHudReportRows < kHudMaxReportRows) {
			const size_t offset = static_cast<size_t>(line - report);
			const char *end = static_cast<const char *>(
				memchr(line, '\n', reportLength - offset));
			const char *cursor = line;
			const char *lineEnd = end ? end : report + reportLength;
			HudRow &row = mHudReportRow[mHudReportRows++];
			row.segments = 0;
			while (cursor < lineEnd && row.segments < kHudRowSegments) {
				int column = 0;
				bool hasMarker = false;
				if (static_cast<unsigned char>(*cursor) >=
						DX12ProfilingLayout::kColumnMark &&
					static_cast<unsigned char>(*cursor) <
						DX12ProfilingLayout::kColumnMark +
							DX12ProfilingLayout::kColumnCount) {
					column = static_cast<int>(
						static_cast<unsigned char>(*cursor) -
						DX12ProfilingLayout::kColumnMark);
					hasMarker = true;
					++cursor;
				}
				const char *next = cursor;
				while (next < lineEnd &&
					(static_cast<unsigned char>(*next) <
						DX12ProfilingLayout::kColumnMark ||
						static_cast<unsigned char>(*next) >=
							DX12ProfilingLayout::kColumnMark +
								DX12ProfilingLayout::kColumnCount))
					++next;
				HudSegment &segment = row.segment[row.segments++];
				segment.text = cursor;
				segment.length = static_cast<size_t>(next - cursor);
				segment.column = column;
				segment.fullWidth = !hasMarker;
				cursor = next;
			}
			if (!end)
				break;
			line = end + 1;
		}
	}

	// ------------------------------------------------------------------
	// Content identity. Everything that can move a vertex folds into one key:
	// when the key matches what is already in the upload heap nothing is
	// rebuilt, nothing is uploaded and the ring slot stays untouched.
	// ------------------------------------------------------------------
	static UINT64 HashText(const wchar_t *text)
	{
		UINT64 hash = 1469598103934665603ull; // FNV-1a
		for (; text && *text; ++text) {
			hash ^= static_cast<UINT64>(static_cast<UINT16>(*text));
			hash *= 1099511628211ull;
		}
		return hash;
	}

	static UINT64 Mix(UINT64 hash, UINT64 value)
	{
		hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		return hash;
	}

	UINT64 ContentKey(
		const wchar_t *text, bool hunting,
		const std::vector<DX12OverlayNotice> &notices,
		UINT64 reportVersion, UINT width, UINT height) const
	{
		UINT64 key = HashText(text);
		key = Mix(key, hunting ? 1u : 0u);
		key = Mix(key, SSMTOverlayText::UseChinese() ? 1u : 0u);
		if (hunting)
			key = Mix(key, static_cast<UINT64>(DX12HuntGetMarkingMode()) + 1u);
		key = Mix(key, static_cast<UINT64>(notices.size()));
		for (const DX12OverlayNotice &n : notices) {
			key = Mix(key, HashText(n.text.c_str()));
			key = Mix(key, static_cast<UINT64>(n.color));
			key = Mix(key, n.monospace ? 1u : 0u);
		}
		key = Mix(key, DX12ProfilingHud::IsEnabled() ? reportVersion + 1 : 0);
		key = Mix(key, (static_cast<UINT64>(width) << 32) | height);
		key = Mix(key, static_cast<UINT64>(mHudRowPad));
		return key;
	}

	// Emits the whole frame's geometry and returns the index count to draw.
	UINT BuildVertices(
		const wchar_t *text, bool hunting,
		const std::vector<DX12OverlayNotice> &notices,
		const char *report, size_t reportLength)
	{
		++mBuildId;
		float y = kTextMarginY;

		if (reportLength)
			y = EmitProfilingPanel(report, reportLength, kTextMarginY, hunting);

		if (hunting) {
			if (y > kTextMarginY)
				y += kLineGap;
			y = EmitLinesCentered(text, y, kHuntGreen, true);
			if (!notices.empty())
				y = EmitNoticeStack(notices, y + kLineGap);
			wchar_t huntBanner[160];
			const bool zh = SSMTOverlayText::UseChinese();
			if (zh) {
				swprintf_s(huntBanner, L"着色器 Hunting 模式（DX12 | 标记方式：%ls）",
					DX12HuntMarkingModeName(DX12HuntGetMarkingMode()));
			} else {
				swprintf_s(huntBanner, L"Shader Hunting Mode (DX12) | Mode: %ls",
					DX12HuntMarkingModeName(DX12HuntGetMarkingMode()));
			}
			EmitLineCentered(huntBanner,
				mBackH - 2.0f * (mCellH + kLineGap) - kTextMarginY, kHuntGreen, true);
			EmitLineCentered(
				zh
					? L"Num0 开关 | 1/2 4/5 7/8 / * 切换 PS/VS/IB/VB | 3 6 9 - 复制哈希 | "
					  L".+1/2/3 CS | Num+ 清除 | F8 帧分析 F9 导出 F10 重载 | F11 性能"
					: L"Num0 off | 1/2 4/5 7/8 / * prev/next PS VS IB VB | 3 6 9 - copy hash | "
					  L".+1/2/3 CS | Num+ done | F8 frame F9 shaders F10 reload | F11 profiling",
				mBackH - (mCellH + kLineGap) - kTextMarginY, kHuntDim, true);
		} else if (!notices.empty()) {
			if (y > kTextMarginY)
				y += kLineGap;
			EmitNoticeStack(notices, y);
		}

		return mVertices.empty()
			? 0u
			: static_cast<UINT>(mVertices.size() / 4 * 6);
	}

	ID3D12Device *mDevice = nullptr;
	ID3D12RootSignature *mRootSignature = nullptr;
	ID3D12PipelineState *mPipeline = nullptr;
	ID3D12Resource *mVertexBuffer = nullptr;
	ID3D12Resource *mIndexBuffer = nullptr;
	// Kept alive for the object's lifetime on purpose: the atlas copy reads it
	// on the GPU, so it must outlive the submission that retired the fence.
	ID3D12Resource *mFontUploadBuffer = nullptr;
	uint8_t *mFontUploadData = nullptr;
	UINT mFontUploadRowPitch = 0;
	ID3D12Resource *mFontTexture = nullptr;
	HDC mDynamicDc = nullptr;
	HFONT mDynamicFont = nullptr;
	HBITMAP mDynamicBitmap = nullptr;
	void *mDynamicBits = nullptr;
	UINT mDynCellW = 0;
	UINT mDynCellH = 0;
	UINT mNextDynamicSlot = 0;
	UINT64 mBuildId = 0;
	UINT64 mRenderedBuildId = 0;
	UINT64 mDynamicSlotBuildId[kDynamicSlotCount] = {};
	UINT64 mDynamicSlotFence[kDynamicSlotCount] = {};
	std::unordered_map<wchar_t, DynamicGlyphEntry> mDynamicGlyphs;
	std::vector<PendingGlyphUpload> mPendingGlyphUploads;
	ID3D12DescriptorHeap *mSrvHeap = nullptr;
	ID3D12Fence *mFence = nullptr;
	void *mVertexData = nullptr;
	std::vector<uint8_t> mShaderVS;
	std::vector<uint8_t> mShaderPS;
	std::vector<TextVertex> mVertices;
	DXGI_FORMAT mPipelineFormat = DXGI_FORMAT_UNKNOWN;
	UINT mVertexCursor = 0;
	UINT64 mFenceCounter = 0;
	UINT64 mSlotFenceValues[kVertexSlotCount] = {};
	bool mInitFailed = false;
	// True only once the SRV exists; mFontTexture alone means "upload started".
	bool mFontTextureReady = false;
	bool mFontInitFailed = false;
	LONG mFontRetryPresent = 0;
	bool mPipelineLogged = false;
	bool mFirstFrameLogged = false;
	LONG mSlotBusyLogPresent = 0;
	float mCellW = 0.0f;
	float mCellH = 0.0f;
	UINT mAtlasW = 0;
	UINT mAtlasH = 0;
	float mBackW = 0.0f;
	float mBackH = 0.0f;
	// Last published profiling report plus its row index. Written only when the
	// writer publishes, read on every frame the panel is drawn.
	char mHudReport[DX12ProfilingHud::kTextBytes] = {};
	size_t mHudReportLength = 0;
	HudRow mHudReportRow[kHudMaxReportRows];
	int mHudReportRows = 0;
	// The screen budget the writer formats against, plus the per-column
	// character counts the draw loop clips with. Republished only when the
	// measurement changes.
	DX12ProfilingBudget mHudBudget;
	bool mHudBudgetLive = false;
	int mHudColumnChars[DX12ProfilingLayout::kColumnCount] = {};

	// --- frame-to-frame reuse -------------------------------------------
	// The key of the geometry currently sitting in the upload heap, the slot
	// that holds it and how much of it to draw. While a frame's key matches,
	// the layout pass and the upload are skipped and only the draw is
	// re-recorded - which is what makes an idle HUD nearly free.
	UINT64 mRenderedContentKey = 0;
	UINT mRenderedSlot = 0;
	UINT mRenderedIndexCount = 0;
	UINT mRenderedVertexBytes = 0;
	// Version of the report currently held in mReport, so a frame that changes
	// for some other reason (hunting toggled, notice posted) does not re-copy
	// the profiling text.
	UINT64 mHudTextVersion = 0;
	// Grow-only backdrop height for the current view.
	int mHudRowPad = 0;
	LONG mHudRowPadMode = -1;
	// A title may present from more than one thread; the frame is serialised
	// on this so the ring, the layout vector and the cursor stay consistent.
	std::mutex mRenderLock;
};

// ---------------------------------------------------------------------------
// Module entry points.
//
// The overlay no longer submits anything itself: every overlay source in a
// frame is recorded into the one command list DX12PresentOverlayCompose owns,
// so a frame costs a single ExecuteCommandLists instead of one per source.
// ---------------------------------------------------------------------------

bool DX12NativeOverlayHasContent()
{
	const bool hunting = DX12HuntIsEnabled();
	const bool hasNotice = DX12OverlayStatusState::HasActiveNotices();
	return DX12InGameTextOverlay::HasContent(hunting, hasNotice);
}

// Prepares the overlay's GPU objects and font atlas. MUST be called before the
// composer acquires the shared channel: the atlas upload takes a channel slot
// of its own, and doing that while the recording lock is held would deadlock.
bool DX12NativeOverlayPrepare(
	IDXGISwapChain *swapChain, ID3D12CommandQueue *queue, DXGI_FORMAT format)
{
	if (!swapChain || !queue)
		return false;
	ID3D12Device *device = nullptr;
	if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return false;
	DX12InGameTextOverlay *overlay = DX12InGameTextOverlay::ForDevice(device);
	device->Release(); // the instance borrows the device, cache-lifetime owned
	return overlay && overlay->Prepare(swapChain, queue, format);
}

// Records the overlay text into `commandList`, which the caller has already
// opened and will submit. Returns the index count drawn (0 = nothing visible).
UINT DX12NativeOverlayRecord(
	ID3D12GraphicsCommandList *commandList,
	IDXGISwapChain *swapChain,
	ID3D12CommandQueue *queue,
	D3D12_CPU_DESCRIPTOR_HANDLE rtv,
	DXGI_FORMAT format,
	UINT width,
	UINT height)
{
	if (!commandList || !swapChain || !queue)
		return 0;

	const bool hunting = DX12HuntIsEnabled();
	std::vector<DX12OverlayNotice> notices;
	const bool hasNotice = DX12OverlayStatusState::CollectActiveNotices(notices);
	if (!DX12InGameTextOverlay::HasContent(hunting, hasNotice))
		return 0;

	DX12MarkStage("hunt_overlay_begin");

	ID3D12Device *device = nullptr;
	if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return 0;
	DX12InGameTextOverlay *overlay = DX12InGameTextOverlay::FindDevice(device);
	device->Release(); // the instance borrows the device, cache-lifetime owned
	if (!overlay)
		return 0;

	wchar_t text[1024] = {};
	if (hunting)
		DX12HuntComposeOverlayText(text, ARRAYSIZE(text));

	const UINT drawn = overlay->Record(
		commandList, swapChain, queue, rtv, format, width, height,
		text, hunting, notices);
	DX12MarkStage("hunt_overlay_done");
	return drawn;
}

#if defined(PROJECTBUNNY_DX12_AUDIT)
bool DX12NativeOverlayRasterizeGlyphForAudit(
	wchar_t ch, UINT *outWidth, UINT *outHeight, UINT *outNonZeroPixels)
{
	HDC screen = GetDC(nullptr);
	HDC dc = CreateCompatibleDC(screen);
	ReleaseDC(nullptr, screen);
	if (!dc)
		return false;
	HFONT font = CreateFontW(
		-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
		DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
	if (!font) {
		DeleteDC(dc);
		return false;
	}
	HGDIOBJ oldFont = SelectObject(dc, font);
	TEXTMETRICW tm = {};
	GetTextMetricsW(dc, &tm);
	const UINT w = static_cast<UINT>(tm.tmAveCharWidth > 0 ? tm.tmAveCharWidth * 2 : 16);
	const UINT h = static_cast<UINT>(tm.tmHeight + tm.tmExternalLeading > 0 ? tm.tmHeight + tm.tmExternalLeading : 16);
	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
	bmi.bmiHeader.biWidth = static_cast<LONG>(w);
	bmi.bmiHeader.biHeight = -static_cast<LONG>(h);
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	void *bits = nullptr;
	HBITMAP bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (!bmp || !bits) {
		SelectObject(dc, oldFont);
		DeleteObject(font);
		DeleteDC(dc);
		return false;
	}
	HGDIOBJ oldBmp = SelectObject(dc, bmp);
	RECT fill = { 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
	FillRect(dc, &fill, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
	SetTextColor(dc, RGB(255, 255, 255));
	SetBkMode(dc, TRANSPARENT);
	ExtTextOutW(dc, 0, 0, ETO_CLIPPED, &fill, &ch, 1, nullptr);
	const uint8_t *px = static_cast<const uint8_t *>(bits);
	UINT nonZero = 0;
	for (UINT i = 0; i < w * h; ++i) {
		if (px[i * 4 + 2] > 0)
			++nonZero;
	}
	if (outWidth)
		*outWidth = w;
	if (outHeight)
		*outHeight = h;
	if (outNonZeroPixels)
		*outNonZeroPixels = nonZero;
	SelectObject(dc, oldBmp);
	DeleteObject(bmp);
	SelectObject(dc, oldFont);
	DeleteObject(font);
	DeleteDC(dc);
	return true;
}

bool DX12NativeOverlayProbeH752ForAudit(
	ID3D12Device *device,
	ID3D12CommandQueue *queue,
	ID3D12GraphicsCommandList *commandList,
	D3D12_CPU_DESCRIPTOR_HANDLE rtv,
	DXGI_FORMAT format,
	const wchar_t *monoCjkNotice,
	float *outCellW,
	float *outMonoCjkWidth,
	UINT *outDynamicQuads,
	UINT *outQuestionQuads,
	UINT *outOverlappingNoticeQuads,
	UINT *outDrawnIndices)
{
	if (!device || !queue || !commandList)
		return false;
	DX12InGameTextOverlay *overlay = DX12InGameTextOverlay::ForDevice(device);
	if (!overlay)
		return false;
	return overlay->ProbeH752ForAudit(
		queue, commandList, rtv, format, monoCjkNotice,
		outCellW, outMonoCjkWidth, outDynamicQuads, outQuestionQuads,
		outOverlappingNoticeQuads, outDrawnIndices);
}
#endif

void DX12NativeOverlayOnSubmitted(IDXGISwapChain *swapChain, ID3D12CommandQueue *queue)
{
	if (!swapChain || !queue)
		return;
	ID3D12Device *device = nullptr;
	if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return;
	DX12InGameTextOverlay *overlay = DX12InGameTextOverlay::ForDevice(device);
	device->Release();
	if (overlay)
		overlay->OnSubmitted(queue);
}

// One-shot permission for the skipAll fast path to create the overlay's GPU
// objects, plus the frame count past which an ini-enabled HUD may arm itself.
//
// The fast path is barred from creating GPU objects (root signature, runtime
// shader compile, PSO, heaps, and a font-atlas upload)
// because doing that during the first frames of a session is what used to stall
// startup. Two things therefore have to be true before it may:
//   - a hotkey press, which by definition happens well past startup, or
//   - the session is demonstrably running (kFastPathInitMinPresents presents
//     served, the same order as the default config-initialisation delay), which
//     covers an ini-configured HUD in a session whose mod does no per-draw work
//     and so never leaves the fast path.
namespace
{
	constexpr LONG kFastPathInitMinPresents = 120;
	std::atomic<LONG> gFastPathInitRequested{ 0 };
}

void DX12NativeOverlayRequestInit()
{
	gFastPathInitRequested.store(1, std::memory_order_relaxed);
}

// True once the overlay's GPU objects exist and its font atlas is uploaded.
// The skipAll fast path uses this to draw the HUD without creating a device, a
// PSO, a heap or a queue submission from inside the fast path - except in the
// two cases above, where nothing else would ever create them.
bool DX12NativeOverlayReady(IDXGISwapChain *swapChain)
{
	if (!swapChain)
		return false;
	if (!DX12NativeOverlayHasContent())
		return false;
	ID3D12Device *device = nullptr;
	if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return false;

	bool mayInitialize =
		gFastPathInitRequested.load(std::memory_order_relaxed) != 0;
	if (!mayInitialize && DX12ProfilingHud::IsEnabled())
		mayInitialize = DX12RuntimeState::GetPresentCount() >=
			kFastPathInitMinPresents;

	DX12InGameTextOverlay *overlay = mayInitialize
		? DX12InGameTextOverlay::ForDevice(device)
		: DX12InGameTextOverlay::FindDevice(device);
	device->Release();
	if (!overlay)
		return false;
	if (overlay->Ready()) {
		// Spent: from here on the fast path only ever draws.
		gFastPathInitRequested.store(0, std::memory_order_relaxed);
		return true;
	}
	// Keep the request armed so the next frame finishes the job. If that frame
	// takes the normal path instead, it initialises there and clears the flag.
	return false;
}

void DX12NativeOverlayInvalidate(IDXGISwapChain *swapChain)
{
	// Resize and destruction both retire the chain's cached references before
	// DXGI sees the operation. Also covers the mod [Present] overlay, which
	// shares this cache with the text overlay.
	std::lock_guard lock(Bunny::DX12PresentOverlayChannel::ComposeMutex());
	Bunny::DX12CustomShaderSurfaceCache::InvalidateChain(swapChain);
}

void DX12NativeOverlayShutdown()
{
	// Explicit DLL teardown can follow an in-flight Present. Only retired
	// resources may be released here; never wait under the loader lock.
	std::unique_lock lock(Bunny::DX12PresentOverlayChannel::ComposeMutex(), std::try_to_lock);
	if (lock && Bunny::DX12PresentOverlayChannel::AllRetired()) {
		Bunny::DX12CustomShaderSurfaceCache::ClearAll();
		Bunny::DX12CustomShaderTableHeap::ClearAll();
		Bunny::DX12CustomShaderPipelineCache::ClearAll();
		Bunny::DX12IniParamsTexture::ClearAll();
		DX12ClearDerivedRootSignatures();
		DX12ClearDxilPsEpilogueCache();
		DX12InGameTextOverlay::ClearAll();
		Bunny::DX12PresentOverlayChannel::ClearAll();
	}
}

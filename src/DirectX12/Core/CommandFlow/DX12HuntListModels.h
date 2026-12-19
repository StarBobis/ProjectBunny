#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

struct IDXGISwapChain;

// Hunt selection declarations. Split out of Core/DX12CommandFlow.h; include
// that umbrella header from existing code.
#include "../DX12HotPath.h"

// The hunt categories the keyboard matrix can navigate and copy hashes from.
enum class HuntCopyTarget
{
	None,
	VS,
	PS,
	CS,
	GS,
	DS,
	HS,
	IB,
	VB,
	RT
};

enum class DX12HuntMarkingMode : uint32_t
{
	Skip = 0,
	Original = 1,
	Pink = 2,
	Mono = 3,
	Zero = 4,
	Count = 5
};

namespace DX12HuntMarkingAction
{
	constexpr uint32_t None           = 0u;
	constexpr uint32_t Clipboard      = 1u << 0;
	constexpr uint32_t Hlsl           = 1u << 1;
	constexpr uint32_t Asm            = 1u << 2;
	constexpr uint32_t Regex          = 1u << 3;
	constexpr uint32_t DumpMask       = Hlsl | Asm | Regex;
	constexpr uint32_t MonoSnapshot   = 1u << 4;
	constexpr uint32_t SnapshotIfPink = 1u << 6;
	constexpr uint32_t Default        = Clipboard | Hlsl;
}

enum class DX12HuntDrawAction : uint32_t
{
	Normal = 0,
	Skip = 1,
	Original = 2,
	Pink = 3,
	Zero = 4
};

void DX12HuntResetCommandList(ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState);
void DX12HuntUnregisterCommandList(ID3D12GraphicsCommandList *commandList);
void DX12HuntObservePipelineState(ID3D12PipelineState *pipelineState);
void DX12HuntRecordDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex);
void DX12HuntPublishCommandList(ID3D12GraphicsCommandList *commandList);
void DX12HuntRecordDispatch(ID3D12GraphicsCommandList *commandList);
bool DX12HuntShouldSkipDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex);
bool DX12HuntShouldSkipDispatch(ID3D12GraphicsCommandList *commandList);
DX12HuntDrawAction DX12HuntGetDrawAction(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex);
DX12HuntDrawAction DX12HuntGetDispatchAction(ID3D12GraphicsCommandList *commandList);
unsigned DX12HuntGetMode();
void DX12HuntApplyConfiguration(
	std::optional<unsigned> configured, int bufferHashLifetime = -1,
	bool verboseOverlay = false, bool tuneEnable = false, float tuneStep = 1.0f,
	std::optional<DX12HuntMarkingMode> markingMode = std::nullopt,
	uint32_t markingActions = DX12HuntMarkingAction::Default);
bool DX12HuntIsEnabled();
bool DX12HuntNeedsHotPath();
bool DX12HuntTracksRenderTargets();
bool DX12HuntVerboseOverlay();
bool DX12HuntTuneEnabled();
float DX12HuntGetTuneValue(unsigned index);
void DX12HuntTuneAdjust(unsigned index, int delta);
DX12HuntMarkingMode DX12HuntGetMarkingMode();
void DX12HuntSetMarkingMode(DX12HuntMarkingMode mode);
void DX12HuntNextMarkingMode();
const wchar_t *DX12HuntMarkingModeName(DX12HuntMarkingMode mode);
uint32_t DX12HuntGetMarkingActions();
void DX12HuntSetMarkingActions(uint32_t actions);
void DX12HuntSetShowOriginal(bool showOriginal);
bool DX12HuntIsShowingOriginal();
void DX12HuntToggle();
void DX12HuntOnPresent();
bool DX12HuntCheckBufferTimeout(ULONGLONG nowTick = 0);
void DX12HuntCapturePendingSnapshot(IDXGISwapChain *swapChain);
void DX12HuntPreviousVS();
void DX12HuntNextVS();
void DX12HuntPreviousPS();
void DX12HuntNextPS();
void DX12HuntPreviousCS();
void DX12HuntNextCS();
void DX12HuntPreviousGS();
void DX12HuntNextGS();
void DX12HuntPreviousDS();
void DX12HuntNextDS();
void DX12HuntPreviousHS();
void DX12HuntNextHS();
void DX12HuntPreviousIB();
void DX12HuntNextIB();
void DX12HuntPreviousVB();
void DX12HuntNextVB();
void DX12HuntPreviousVBSlot();
void DX12HuntNextVBSlot();
int DX12HuntGetSelectedVBSlot();
void DX12HuntPreviousRT();
void DX12HuntNextRT();
void DX12HuntCopySelectedHash(HuntCopyTarget target);
std::wstring DX12HuntGetLastMarkedHash();
std::string DX12HuntGetLastMarkLog();
void DX12HuntClearShaderInfoCache();
bool DX12HuntHasPendingSnapshot();
void DX12HuntResetSelection();
// Composes the DX11-style green hunting text (counts, selected hashes,
// per-frame counters) drawn inside the game window while hunting is on.
void DX12HuntComposeOverlayText(wchar_t *buffer, size_t bufferCount);

// Helpers implemented in ShaderDump / ModRuntime for marking_actions, marking_mode PSOs, and reload_fixes.
bool DX12HuntCheckShaderAlreadyDumped(const char *stage, UINT64 hash, std::wstring *outSummary = nullptr);
bool DX12HuntDumpMarkedShader(const char *stage, UINT64 hash, uint32_t markingActions, std::wstring *outSummary = nullptr);
bool DX12HuntWriteSnapshotJpeg(IDXGISwapChain *swapChain, const std::wstring &fullPath);
bool DX12ModFindShaderRegexPatchBytes(UINT64 hash, std::vector<uint8_t> &outBytes);
bool DX12ModLookupShaderRegexInfoText(UINT64 hash, std::wstring *outInfoText);
bool DX12ModUnlinkShaderRegexForHash(UINT64 hash);
ID3D12PipelineState *DX12ModGetHuntMarkingPipeline(ID3D12PipelineState *gamePso, DX12HuntMarkingMode mode);
void DX12ModClearHuntMarkingPipelines();
bool DX12ModReloadShaderFixesOnly(bool quietStatus = false);
std::string DX12HuntQueryTargetJson(std::string_view target, unsigned offset);

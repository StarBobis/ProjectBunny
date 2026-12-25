#pragma once

#include "DX12CommandFlow.h"
#include "Config/DX12FrameInput.h"
#include <functional>
#include <optional>

// Mod replacement interfaces, pre-skin state, and resource-runtime APIs.
// Umbrella header: class definitions were split into per-responsibility
// headers under Core/ModState; free-function declarations stay here and the
// includes below sit exactly where the classes used to be declared.


namespace Bunny {
class TextureOverrideConfig;
}

enum class DX12ModLoadReason { Initial, UserReload, WipeUserConfig };

bool DX12ModRuntimeLoad(
	const wchar_t *configPath,
	std::wstring *statusMessage = nullptr,
	bool *hasWarnings = nullptr,
	bool *hasErrors = nullptr,
	DX12ModLoadReason reason = DX12ModLoadReason::Initial,
	migoto::XInputReader controllerReader = nullptr);
bool DX12ModRuntimeReload(DX12ModLoadReason reason = DX12ModLoadReason::UserReload,
	const wchar_t *mainConfigPath = nullptr);
// Flushes hotkey/command-list changes to the persist file (d3dx_user.ini) on
// the way out, mirroring DX11's DestroyDLL() -> SavePersistentSettings(). Safe
// to call when no mod config was ever loaded or nothing changed; it only reads
// already-initialized runtime state, so DLL_PROCESS_DETACH can call it before
// tearing the wrappers down.
void DX12ModSavePersistStateOnExit();
void DX12ModRefreshRuntimeStateAfterReload();
uint64_t DX12ModHashShaderBytecode(const void *data, size_t size);
bool DX12ModHasActiveShaderOverrides();
bool DX12ModHasShaderFixes();
bool DX12ModCompileDrawDecision(
	ID3D12PipelineState *pipelineState,
	DX12CompiledDrawDecision *decision, unsigned explicitStages);
std::shared_ptr<const DX12DispatchCommandPlan> DX12ModCompileDispatchCommands(
	ID3D12PipelineState *pipeline, const DX12PsoShaderInfo &shader, bool &unconditionalSkip);
using DX12NativeDispatch = void(STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList *, UINT, UINT, UINT);
using DX12BoundDispatch = std::function<void(UINT, UINT, UINT)>;
using DX12GameDispatch = std::function<void(const DX12BoundDispatch *)>;
void DX12RunDispatchCommands(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	unsigned explicitStages, UINT x, UINT y, UINT z, DX12NativeDispatch issueCommand, const DX12GameDispatch &issueGame);
void DX12RunIndirectDrawCommands(const DX12IndirectDrawPlan &plan, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, DrawCall type, UINT64 argumentOffset, const std::function<void()> &issueGame);
void DX12RunIndirectDispatchCommands(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, UINT64 argumentOffset, const std::function<void()> &issueGame);
bool DX12ModNeedsShaderDescriptorTracking();
bool DX12ModGetPipelineStateSkipFlags(
	ID3D12PipelineState *pipelineState,
	const DX12PsoShaderInfo *shaderInfo,
	bool *skipDraw,
	bool *skipDispatch);
UINT64 DX12ModGetReloadGeneration();
UINT64 DX12ModGetReloadGenerationFast();
UINT64 DX12ModGetShaderFixGenerationFast();
UINT64 DX12ModGetPreSkinActiveGenerationFast();
// Identity of the sampled active pre-skin SECTION SET, which moves only when
// that set's membership moves - unlike the generation above, which also follows
// the per-Present clear and refill of the active producer map. Verdicts that
// read only section membership must key on this one.
UINT64 DX12ModGetPreSkinSectionSetGenerationFast();
bool DX12ModHasActiveTextureOverrides();
bool DX12ModHasConfiguredTextureOverrides();
bool DX12ModNeedsPresentReplacement();
bool DX12ModNeedsPreSkinningUavProbe();
bool DX12ModNeedsPreSkinningBindingTracking();
bool DX12ModNeedsCommandListSubmissionNotifications();
void DX12ModRunPresentMaintenance();
void DX12ModRetirePresentResources();
bool DX12ModMayNeedPreSkinIaViewExpansion(
	const D3D12_VERTEX_BUFFER_VIEW *views, const bool *hasViews, UINT count);
bool DX12ModShouldProbePreSkinningForCs(uint64_t computeShaderHash);
bool DX12ModTryCapturePaletteOnly(
	ID3D12GraphicsCommandList *commandList, uint64_t computeShaderHash, const std::array<UINT, 3> &groups, bool *skipOriginalDispatch);
bool DX12ModShouldTrackPreSkinBindingsForCs(uint64_t computeShaderHash);
class DX12PreSkinDispatchOverride;
void DX12ModStoreCachedPreSkinningUavMatch(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 computeBindingSerial,
	UINT64 bindingDependencyFingerprint,
	bool matched,
	const DX12PreSkinDispatchOverride *dispatchOverride = nullptr);

#include "ModState/DX12ModIaReplacement.h"
inline constexpr size_t kIndependentIndexedDrawRangeWords = 128; // 8192-bit 2-hash bloom filter
inline std::atomic<bool> gHasIndependentIndexedDrawRanges{false};
inline std::array<std::atomic<UINT64>, kIndependentIndexedDrawRangeWords> gIndependentIndexedDrawRanges{};
inline UINT DX12IndependentIndexedDrawRangeSlot(UINT first, UINT count)
{
	UINT hash = (first * 0x9e3779b1u) ^ (count * 0x85ebca6bu);
	hash ^= hash >> 13;
	return hash & (static_cast<UINT>(kIndependentIndexedDrawRangeWords * 64u) - 1u);
}
inline UINT DX12IndependentIndexedDrawRangeSlot2(UINT /*first*/, UINT count)
{
	UINT hash = (count * 0xc2b2ae35u) ^ 0x27d4eb2fu;
	hash ^= hash >> 16;
	hash *= 0x85ebca6bu;
	hash ^= hash >> 13;
	return hash & (static_cast<UINT>(kIndependentIndexedDrawRangeWords * 64u) - 1u);
}
inline bool DX12ModMayHaveIndependentIndexedDraw(UINT first, UINT count)
{
	if (!gHasIndependentIndexedDrawRanges.load(std::memory_order_relaxed))
		return false;
	const UINT slot1 = DX12IndependentIndexedDrawRangeSlot(first, count);
	if ((gIndependentIndexedDrawRanges[slot1 >> 6].load(std::memory_order_relaxed) &
			(UINT64{1} << (slot1 & 63u))) == 0)
		return false;
	const UINT slot2 = DX12IndependentIndexedDrawRangeSlot2(first, count);
	return (gIndependentIndexedDrawRanges[slot2 >> 6].load(std::memory_order_relaxed) &
		(UINT64{1} << (slot2 & 63u))) != 0;
}
bool DX12ModPrepareIndependentIndexedDraw(ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const DrawCallParameters &call,
	DX12ModIaReplacement *&replacementOut);
void DX12ModReleaseIndependentDrawTransientRefs();
bool DX12ModPrepareAutoCheckDrawReplacement(ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const DrawCallParameters &call,
	DX12ModIaReplacement *replacement, DX12IaHashState *outIa = nullptr);

bool DX12ModPrepareShaderOverrideReplacement(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState,
	bool hasActiveShaderOverrides,
	const DX12IaHashState &iaState,
	const DrawCallParameters &call,
	const DX12CompiledDrawDecision &decision,
	DX12ModIaReplacement *replacement,
	bool &evaluatedDynamicCommands,
	bool allowNegativeCache = true,
	ID3D12Device *cachedDevice = nullptr,
	bool skipDirectDescriptorTargets = false,
	std::shared_ptr<const DX12ModIaReplacement> *generatedStaticReplacement = nullptr);
std::shared_ptr<const DX12ModIaReplacement> DX12ModFindStaticReplacementSnapshotForPso(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration);
bool DX12ModApplyDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement,
	bool executeOriginalDraw);
bool DX12ModApplyOrderedDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base,
	const DX12ModIaReplacement::DrawCall &draw,
	DX12ModIaReplacement *state);
bool DX12ModPrepareOrderedDrawBatch(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, const DX12ModIaReplacement::DrawCall &first,
	const DX12ModIaReplacement::DrawCall &second, DX12OrderedDrawBatch &batch);
bool DX12ModPrepareDirectCallerDraw(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch);
bool DX12ModPrepareDirectDrawGroup(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, size_t first, size_t count, DX12OrderedDrawBatch &batch);
bool DX12ModPrepareDirectDrawRun(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, size_t first, size_t count, DX12OrderedDrawBatch &batch);
bool DX12ModPrepareDirectSinglePatchSet(ID3D12GraphicsCommandList *commandList,
	const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patches, DX12OrderedDrawBatch &batch,
	ID3D12PipelineState *pipelineOverride = nullptr);
bool DX12ModPrepareDirectOrderedDraw(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch);
bool DX12ModPrepareDeferredSrvBatch(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, const DX12ModIaReplacement::DrawCall &draw, DX12OrderedDrawBatch &batch);
bool DX12ModOrderedDrawBatchBindsPipeline(const DX12OrderedDrawBatch &batch);
void DX12ModBindOrderedDrawBatch(ID3D12GraphicsCommandList *commandList,
	const DX12OrderedDrawBatch &batch, size_t drawIndex);
void DX12ModRestoreOrderedDrawBatch(ID3D12GraphicsCommandList *commandList,
	const DX12OrderedDrawBatch &batch);
namespace DX12PerfDiag {
	inline std::atomic<UINT64> directBatches{0};
	inline std::atomic<UINT64> directDerivedBatches{0};
	inline std::atomic<UINT64> directScopedAttempts{0};
	inline std::atomic<UINT64> directScopedSuccess{0};
	inline std::atomic<UINT64> legacyOrderedCalls{0};
	inline std::atomic<UINT64> indepCacheHits{0};
	inline std::atomic<UINT64> indepCacheStores{0};
	inline std::atomic<UINT64> indepCacheValidFails{0};
	inline std::atomic<UINT64> indepCacheRebindFails{0};
	inline std::atomic<UINT64> indepCacheBlocked{0};
	inline std::atomic<UINT64> indepCacheOuterSkip{0};
	inline std::atomic<UINT64> indepCacheLastBlockLine{0};
	inline std::atomic<UINT64> indepCacheLastSkipMask{0};
	inline std::atomic<UINT64> variantBuildFailHr{0};
	inline std::atomic<UINT64> variantBuildFailStage{0};
	inline std::atomic<UINT64> variantBuildFailReg{0};
	inline std::atomic<UINT64> variantBuildFailTypeDim{0};
}
std::string DX12ModDirectDrawDiagJson(bool reset);
bool DX12ModHasAnyDirectIaTextureOverrideCandidate(
	const DX12IaHashState &iaState,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance);
bool DX12ModHasAnyDirectDescriptorTextureOverrideCandidate(
	ID3D12GraphicsCommandList *commandList,
	const DX12IaHashTargetPlan &targetPlan,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance);
bool DX12ModHasAnyPotentialDirectIaTextureOverrideCandidate(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance);
// DX11-style IA-state-level negative check (draw-arg independent; only valid
// when the compiled prefilter tables are not count-sensitive).
void DX12ModBuildIaStateNegativeHashSnapshot(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	DX12IaStateNegativeHashSnapshot *snapshot);
// Dictionary-only proof for a freshly validated snapshot; no verdict cache or
// active-section query is needed when none of its hashes has indexed candidates.
bool DX12ModIaSnapshotDefinitelyAbsent(const DX12IaStateNegativeHashSnapshot &hashes);
bool DX12ModIaStateDefinitelyHasNoCandidate(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	const DX12IaStateNegativeHashSnapshot *precomputedHashes = nullptr);
bool DX12ModIaPrefilterCountSensitive();
void DX12ModRunPostShaderOverrideReplacement(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState,
	const DX12IaHashState &iaState,
	const DrawCallParameters &call,
	DX12ModIaReplacement *replacement);
void DX12ModRestoreDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement);
// Deferred draw-SRV restore (lazy heap switch): Restore performs only the
// logical shadow restore and leaves the patched mirror heap bound on the
// list. Flush replays the GPU-side restore before a command that observes
// descriptor-heap state. Discard the pending restore when a heap rebind or
// command-list teardown supersedes the mirrored binding state.
void DX12ModFlushDrawSrvReplacement(ID3D12GraphicsCommandList *commandList);
void DX12ModDropPendingDrawSrvRestore(ID3D12GraphicsCommandList *commandList);
bool DX12ModHasPendingDrawSrvRestore();
// Bundle draw-SRV replacement (DX12BundleSrvMirror.h): record-time rewrite
// of descriptor-table binds / SetDescriptorHeaps inside bundles, and the
// ExecuteBundle parent replay that binds the bundle's mirror session heap.
void DX12ModRewriteBundleRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList, bool graphics,
	UINT rootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE *baseDescriptor);
void DX12ModRewriteBundleDescriptorHeaps(
	ID3D12GraphicsCommandList *commandList, UINT numHeaps,
	ID3D12DescriptorHeap **heaps);
bool DX12ModApplyBundleMirrorForExecuteBundle(
	ID3D12GraphicsCommandList *parent, ID3D12GraphicsCommandList *bundle);
void DX12ModRestoreBundleMirrorAfterExecuteBundle(
	ID3D12GraphicsCommandList *parent, ID3D12GraphicsCommandList *bundle);
void DX12ModForgetBundleMirrorSession(ID3D12GraphicsCommandList *commandList);
void DX12ModClearIaReplacementRuntimeCaches();
void DX12ModRecordGraphicsPipelineState(
	ID3D12Device *device, ID3D12PipelineState *pipelineState,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc);
void DX12ModRecordComputePipelineState(
	ID3D12Device *device, ID3D12PipelineState *pipelineState,
	const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc);
std::shared_ptr<const DX12BinaryPipeline> DX12ModGetReplacementPipelineState(
	ID3D12PipelineState *pipelineState, bool *retryBinding = nullptr, unsigned *explicitStages = nullptr);
#include "ModState/DX12PreSkinDispatchOverride.h"
bool DX12ModGetCachedPreSkinProbeResult(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 bindingHash,
	UINT64 bindingDependencyFingerprint,
	DX12PreSkinProbeCacheEntry *result);
uint64_t DX12ModMakePreSkinNegativeMatchKey(
	uint64_t computeShaderHash,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs);
bool DX12ModTestPreSkinNegativeMatch(uint64_t key);
void DX12ModStorePreSkinNegativeMatch(uint64_t key);
bool MayMatchPreSkinStickyMatch(
	uint64_t csHash,
	const std::vector<DX12CurrentComputeUavBinding> &uavs);
bool DX12ModApplyPreSkinningUavReplacement(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	MigotoCommandVmUtils::State &vm,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	UINT *originalVertexCount = nullptr,
	UINT *overrideVertexCount = nullptr,
	DX12PreSkinDispatchOverride *dispatchOverride = nullptr,
	ID3D12Device *cachedDevice = nullptr,
	UINT64 bindingFingerprint = 0,
	UINT64 bindingDependencyFingerprint = 0,
	bool *matchPhaseMiss = nullptr);
void DX12ModRestorePreSkinningUavReplacement(ID3D12GraphicsCommandList *commandList);
void DX12ModNotifyCommandListsSubmitted(
	ID3D12CommandQueue *queue, UINT numCommandLists, ID3D12CommandList *const *commandLists);
bool DX12ModHasPresets();
void DX12ModBeginFrame(IDXGISwapChain *swapChain, const std::optional<DX12FrameInput> &input, bool keysProcessed = false);
void DX12ModCaptureFrameKeyboard(std::optional<DX12FrameInput> &input, bool (*readKey)(int) = nullptr);
void DX12ModProcessIdleFrameKeys(IDXGISwapChain *swapChain, const std::optional<DX12FrameInput> &input);
bool DX12ModPresentReplacementPendingForCurrentPresent();
bool DX12ModPreparePresentReplacement(
	ID3D12GraphicsCommandList *commandList, DX12ModIaReplacement *replacement);
// Parks the custom shader element invocations recorded while the [Present]
// command list ran (phase 2.4). The replay itself happens at Present time.
bool DX12ModHasDrawTriggeredPresentPresets();
bool DX12ModQueuePresentCustomElements(
	ID3D12GraphicsCommandList *commandList, DX12ModIaReplacement *replacement);
// Composes and submits EVERY overlay source for one frame in a single
// command list on the game's direct queue, right before the original Present
// call (the DX11 [Present] semantic: after the game's rendering, before
// present). Sources, in record order: the parked [Present] custom elements,
// then the in-game text (hunting, transient notices, profiling HUD).
//
// One list, one barrier pair, one ExecuteCommandLists - the profiling HUD
// therefore costs a few extra vertices in a draw that was already happening
// rather than a submission of its own.
struct DX12PresentCall {
	bool settlePresetsAfterOverlay = false;
	bool overlayDrawn = false;
	uint64_t generation = 0;
	std::wstring indexResource;
	std::vector<std::pair<UINT, std::wstring>> vertexBuffers;
	std::vector<std::pair<UINT, std::shared_ptr<const DX12TextureView>>> pixelTextures;
	std::vector<std::pair<UINT, std::wstring>> bufferSrvSlots;
	std::vector<std::pair<UINT, std::wstring>> constantBuffers;
	std::vector<std::pair<UINT, std::wstring>> uavBuffers;
	std::array<std::wstring, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets;
	UINT renderTargetMask = 0;
	std::wstring depthTarget;
	bool hasDepthTarget = false;
	std::array<std::wstring, D3D12_SO_BUFFER_SLOT_COUNT> streamOutputs;
	UINT streamOutputMask = 0;
};

// Per-frame suppression when `special = draw_3dmigoto_overlay` already drew the
// native overlay during this Present cycle (matches DX11 G->suppress_overlay).
inline std::atomic<LONG> gDX12SuppressedAutoOverlayFrame{ -1 };

inline void DX12SuppressAutoOverlayForCurrentPresent()
{
	gDX12SuppressedAutoOverlayFrame.store(DX12RuntimeState::GetPresentCount(), std::memory_order_release);
}

inline bool DX12IsAutoOverlaySuppressedForCurrentPresent()
{
	return gDX12SuppressedAutoOverlayFrame.load(std::memory_order_acquire) == DX12RuntimeState::GetPresentCount();
}

// True when the pre-phase already submitted the frame's overlay.
bool DX12ModRunPresentPhase(IDXGISwapChain *swapChain, DX12PresentCall &call, bool post);
bool DX12PresentOverlayCompose(IDXGISwapChain *swapChain,
	std::vector<DX12ModIaReplacement::CustomElementRecord> records = {}, bool includeHud = true);
bool DX12ModExecuteInlineCustomDraw(
	ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement::DrawCall::InlineCustomDrawOp &op);
// Tracks the game's direct command queue from the ExecuteCommandLists
// wrapper so the overlay submit lands on the same queue the game renders to.
void DX12ModOnQueueSubmit();
struct DX12PreparedResourceCreation
{
	bool descModified = false;
	bool clearValueModified = false;
	bool denyCpuRead = false;
	bool expandRegionCopy = false;
};

bool DX12ModAdjustBufferResourceDesc(D3D12_RESOURCE_DESC *desc, const char *source);
bool DX12ModAdjustBufferResourceDesc1(D3D12_RESOURCE_DESC1 *desc, const char *source);
bool DX12ModAdjustResourceDesc(
	D3D12_RESOURCE_DESC *desc,
	UINT heapType,
	D3D12_HEAP_FLAGS heapFlags,
	const D3D12_CLEAR_VALUE *inClearValue,
	D3D12_CLEAR_VALUE *outClearValue,
	bool consumeIteration,
	const char *source,
	DX12PreparedResourceCreation *outResult = nullptr,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN);
bool DX12ModAdjustResourceDesc1(
	D3D12_RESOURCE_DESC1 *desc,
	UINT heapType,
	D3D12_HEAP_FLAGS heapFlags,
	const D3D12_CLEAR_VALUE *inClearValue,
	D3D12_CLEAR_VALUE *outClearValue,
	bool consumeIteration,
	const char *source,
	DX12PreparedResourceCreation *outResult = nullptr,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN);
void DX12ModRecordCreatedResourceBehavior(
	ID3D12Resource *resource, bool denyCpuRead, bool expandRegionCopy);
void DX12ModForgetCreatedResourceBehavior(ID3D12Resource *resource);
bool DX12ModShouldDenyCpuRead(ID3D12Resource *resource);
bool DX12ModExpandRegionCopyBox(
	ID3D12Resource *dstResource, UINT dstSubresource,
	ID3D12Resource *srcResource, UINT srcSubresource,
	const D3D12_BOX &srcBox, UINT *outDstX, D3D12_BOX *outBox);
bool DX12ModAdjustUavDesc(
	ID3D12Resource *resource, D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, const char *source);
bool DX12ModResolveExpandedPreSkinBufferWidth(
	ID3D12Resource *resource, UINT vertexStride, UINT64 *outputByteWidth);

// PreSkin DynamicUAV lifetime contract:
// - the GPU-VA publish map is only a fast, frame-local producer handoff;
// - the resize cache is the durable, fence-tracked owner across Present/FG;
// - every returned binding retains its vertex resource until Clear().
// A consumer command list may be recorded after Present has cleared the publish
// map, so callers must preserve the cache fallback below.
#include "ModState/DX12PreSkinOutputResizeBinding.h"
bool DX12ModResolvePreSkinOutputResizeCacheByGpuVa(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa, DX12PreSkinOutputResizeBinding *binding);
void DX12ModRegisterPreSkinOutputResize(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource, ID3D12Resource *resizedResource,
	UINT64 originalByteWidth, UINT64 resizedByteWidth, UINT stride,
	uint64_t producerTag = 0);
// Publish the resize mapping before the skinning dispatch executes instead of
// at restore time. Shadow/draw lists recorded concurrently (or before this
// dispatch on another list) resolve IA views during recording; if the mapping
// is only registered after the dispatch, those draws miss it and render the
// un-skinned original buffer - the shadow-mismatch flicker. Registering early
// is safe: the mapping is a VA alias (contents are written by the dispatch
// before any dependent draw on the same list), and re-registration with equal
// content is a no-op that does not bump the generation.
void DX12ModPublishPreSkinOutputResizeEarly(
	ID3D12GraphicsCommandList *commandList);
bool DX12ModResolvePreSkinOutputResizeByGpuVa(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa, DX12PreSkinOutputResizeBinding *binding);
bool DX12ModHasPreSkinOutputResizeBindings();
// Cheap hint that the fence-owned resize cache holds at least one entry. The
// publish map above is frame-local (cleared by Present); the IA replay gate
// uses this to keep resolving through the cache for consumers recorded on the
// other side of that boundary.
bool DX12ModHasPreSkinOutputResizeCacheEntries();
// True while *any* pre-skin IA redirect target exists: a published resize
// binding, a fence-owned resize cache entry, an active pre-skin output extent,
// or a target the VA-range gates cannot enumerate. Conservative by
// construction - it may report true with nothing left to redirect, but never
// false while a redirect is still possible - so the IA bind gate can use one
// lock-free load to skip the whole redirect walk when pre-skin output resizing
// is not in play.
bool DX12ModHasPreSkinIaRedirectTargets();
// True while a redirect target exists that the VA-range tests cannot rule out:
// the durable per-resource expansion tag written by DX12ModAdjustUavDesc is
// only honored while a vertex limit raise is configured and cannot be
// enumerated by VA range, and an active output whose backing extent could not
// be published is likewise unknown. Same conservative contract as above; the
// IA bind gate must fall back to it when neither range set covers a bind.
bool DX12ModHasUnenumerablePreSkinRedirectTargets();
// VA-range test over the published output-resize mappings (frame-local publish
// map plus the fence-owned cache extents): true when at least one of the bound
// views points inside a range DX12ModResolvePreSkinOutputResizeByGpuVa could
// retarget. A superset of what that resolver can match, never a subset.
bool DX12ModMayNeedPreSkinOutputResizeRedirect(
	const D3D12_VERTEX_BUFFER_VIEW *views, const bool *hasViews, UINT count);
bool DX12ModMayNeedPreSkinIaRedirectForViews(
	const D3D12_VERTEX_BUFFER_VIEW *views, UINT count);
UINT64 DX12ModGetPreSkinOutputResizeGeneration();
void DX12ModForgetPreSkinOutputResizesForCommandList(
	ID3D12GraphicsCommandList *commandList);
void DX12ModForgetPreSkinReplacementForCommandList(
	ID3D12GraphicsCommandList *commandList);
void DX12ModRecordNativePaletteCopy(ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *destination, UINT64 destinationOffset,
	ID3D12Resource *source, UINT64 sourceOffset, UINT64 size);
void DX12ModForgetPendingPreSkinSubmissionsForCommandList(
	ID3D12GraphicsCommandList *commandList);
void DX12ModAbandonPreSkinOutputResizeCacheUses(
	ID3D12GraphicsCommandList *commandList);
void DX12ModTrackPreSkinOutputResizeCacheUse(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *vertexResource);
void DX12ModClearPreSkinOutputResizeMap();


#include "ModState/DX12PreSkinPlanUtils.h"
#include "ModState/DX12CompiledPlans.h"
#include "ModState/DX12CommandRuntimeSnapshot.h"
#include "ModState/DX12ModRuntimeState.h"
#include "ModState/DX12LoadedResourceState.h"
#include "ModState/DX12DrawSrvMirrorState.h"


void DX12RecordPsoRootSignature(
	UINT64 psoIndex, const char *kind, ID3D12PipelineState *pipelineState,
	ID3D12RootSignature *rootSignature);
void DX12RecordResourceBarrier(UINT numBarriers, const D3D12_RESOURCE_BARRIER *barriers);
void DX12RecordResourceBarrierImmediate(UINT numBarriers, const D3D12_RESOURCE_BARRIER *barriers);
bool DX12ResolveBufferResourceByGpuVa(
	UINT64 gpuVirtualAddress, UINT64 size, DX12BufferResourceSummary *summary);
// Returns the allocation generation and heap metadata from the resource tracker.
bool DX12ResolveTrackedBufferResourceByGpuVa(
	UINT64 gpuVirtualAddress, UINT64 size, DX12BufferResourceSummary *summary);
UINT64 DX12TrackedResourceGeneration(ID3D12Resource *resource, D3D12_RESOURCE_DIMENSION &dimension);
UINT64 DX12TrackedBufferGeneration(ID3D12Resource *resource);
bool DX12LookupTrackedResourceFast(
	ID3D12Resource *resource,
	D3D12_RESOURCE_DESC *outDesc,
	UINT64 *outGpuVa,
	UINT *outHeapType,
	bool *outHasHeapType,
	UINT64 *outGeneration);
// Fast path: try GPU VA → ResourceWrapper lookup (sorted vector) before
// falling back to the full gBufferResourceByGpuVa std::map search.
bool DX12TryResolveFromGpuVaWrapper(
	UINT64 gpuVirtualAddress, UINT64 size, DX12BufferResourceSummary *summary, ID3D12Resource **retained = nullptr);
const char *DX12DiagnoseBufferResolveByGpuVa(
	UINT64 gpuVirtualAddress, UINT64 size,
	UINT64 *nearestBegin, UINT64 *nearestEnd, UINT64 *nearestResource);
uint32_t DX12HashBufferResourceView(
	const DX12BufferResourceSummary *summary, UINT64 fallbackGpuVirtualAddress,
	UINT64 fallbackSize);
uint32_t DX12HashBufferView(
	const DX12BufferResourceSummary *summary, UINT64 fallbackGpuVirtualAddress,
	UINT64 fallbackSize, UINT stride, UINT format, UINT slot);
uint32_t DX12HashIaBufferContentView(
	UINT64 gpuVirtualAddress, UINT64 size, UINT stride, UINT format, UINT slot);
uint32_t DX12HashIaBufferCanonicalFallback(
	UINT64 viewSize, UINT stride, UINT format, UINT slot);
bool DX12CacheBufferContent(ID3D12Resource *resource, const void *data, size_t dataSize);
bool DX12CacheBufferContentRange(
	ID3D12Resource *resource, UINT64 resourceOffset, const void *data, size_t dataSize);
bool DX12CopyBufferContentRange(
	ID3D12Resource *dstResource,
	UINT64 dstOffset,
	ID3D12Resource *srcResource,
	UINT64 srcOffset,
	UINT64 numBytes);
bool DX12CopyBufferContent(
	ID3D12Resource *dstResource,
	ID3D12Resource *srcResource);
bool DX12TryGetBufferContent(UINT64 gpuVirtualAddress, UINT64 size, const uint8_t **data, size_t *dataSize);
bool DX12ReadCachedBufferBytes(ID3D12Resource *resource, UINT64 offset, size_t size, void *outData);
void DX12ClearBufferContentCache();
bool DX12TryGetCachedBufferRegionCrc32c(
	ID3D12Resource *resource, UINT64 offset, UINT64 size, uint32_t *outCrc);
void DX12StoreCachedBufferRegionCrc32c(
	ID3D12Resource *resource, UINT64 offset, UINT64 size, uint32_t crc);
void DX12ClearBufferRegionCrcCache();
namespace DX12DataCacheBindFlags {
	constexpr uint32_t None            = 0x0;
	constexpr uint32_t VertexBuffer    = 0x1;
	constexpr uint32_t IndexBuffer     = 0x2;
	constexpr uint32_t ConstantBuffer  = 0x4;
	constexpr uint32_t ShaderResource  = 0x8;
	constexpr uint32_t StreamOutput    = 0x10;
	constexpr uint32_t UnorderedAccess = 0x20;
	constexpr uint32_t All             = 0x3F;
}
uint32_t DX12GetDataCacheBindFlags();
void DX12SetDataCacheBindFlags(uint32_t flags);
UINT64 DX12GetBufferContentGenerationForResource(ID3D12Resource *resource);
void DX12InvalidateBufferContentRange(
	ID3D12Resource *resource, UINT64 offset, UINT64 size);
void DX12InvalidateBufferContent(ID3D12Resource *resource);
bool DX12HasAnyCachedBufferContent();
bool DX12CacheTextureHash(
	ID3D12Resource *resource, uint32_t hash, const D3D12_RESOURCE_DESC *desc, const char *source);
bool DX12TryGetTextureHash(ID3D12Resource *resource, uint32_t *hash);
bool DX12HasCachedTextureHash(ID3D12Resource *resource);
// Descriptor match caches depend on both published content hashes and the
// primary swap chain dimensions used by res_width / res_height.
UINT64 DX12GetTextureMatchGeneration();
UINT64 DX12GetTextureMatchResolution();
void DX12SetTextureMatchResolution(UINT width, UINT height);
void DX12InvalidateTextureHash(ID3D12Resource *resource);
void DX12SetReadbackPending(ID3D12Resource *resource, bool texture, bool begin);

enum DX12HashContaminationFlags : uint32_t
{
	DX12HashContaminationNone = 0,
	DX12HashContaminationMap = 1u << 0,            // 'M'
	DX12HashContaminationUpdate = 1u << 1,         // 'U'
	DX12HashContaminationCopy = 1u << 2,           // 'C'
	DX12HashContaminationCopySubresource = 1u << 3 // 'S'
};
void DX12MarkResourceHashContaminated(
	ID3D12Resource *dst, UINT dstSubresource,
	ID3D12Resource *src, UINT srcSubresource,
	uint32_t flagBit, bool isPartial);
bool DX12GetResourceHashContamination(
	ID3D12Resource *resource,
	uint32_t *outFlags,
	bool *outContaminated,
	uint32_t *outOrigHash = nullptr);
std::string DX12FormatHashContaminationTag(uint32_t flags, bool contaminated);
void DX12ForgetResourceHashContamination(ID3D12Resource *resource);
bool DX12ComputeOrCachedBufferRegionCrc32c(
	UINT64 gpuVirtualAddress, UINT64 byteOffset, UINT64 byteSize, uint32_t *outCrc);

// ---------------------------------------------------------------------------
// Asynchronous publication of command-list-local snapshots.
//
// Record snapshots beside the producing GPU operation. The native queue
// signals after executing the owning command lists; publication is asynchronous.
void DX12ReadbackRecordBuffer(ID3D12GraphicsCommandList *list, ID3D12Resource *target,
	UINT64 targetOffset, ID3D12Resource *source, UINT64 sourceOffset, UINT64 size);
void DX12ReadbackRecordTexture(ID3D12GraphicsCommandList *list, ID3D12Resource *target,
	ID3D12Resource *source);
void DX12ReadbackRecordTextureCopy(ID3D12GraphicsCommandList *list, ID3D12Resource *target,
	UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *source, const D3D12_BOX *box);
void DX12MarkTextureHashWanted(ID3D12Resource *texture);
void DX12ReadbackForgetWantedTexture(ID3D12Resource *resource, bool resourceDying);
void DX12ReadbackForwardBarriers(ID3D12GraphicsCommandList *list, UINT count,
	const D3D12_RESOURCE_BARRIER *barriers,
	void (STDMETHODCALLTYPE *original)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*));
void DX12ReadbackForwardEnhancedBarriers(ID3D12GraphicsCommandList *owner, ID3D12GraphicsCommandList7 *list, UINT count,
	const D3D12_BARRIER_GROUP *groups);
void DX12RefreshLiveComputeViews(UINT count, ID3D12CommandList *const *lists);
void DX12ForgetLiveComputeViews(ID3D12CommandList *list);
void DX12RecordGameShaderPresets(ID3D12GraphicsCommandList *list, const std::vector<std::shared_ptr<const Bunny::PresetCommand>> &commands);
void DX12ReadbackForgetRecording(ID3D12CommandList *list);
void DX12ReadbackExecute(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists,
	void (STDMETHODCALLTYPE *execute)(ID3D12CommandQueue*, UINT, ID3D12CommandList *const *));
bool DX12ReadbackAwaitingPublication();
bool DX12ReadbackRetirementPending();
void DX12ReadbackPublishReady();

// Runtime perceptual dHash cache tracking hooks (implemented in ModRuntime/DX12DHashGpu.cpp).
bool DX12DHashIsActive();
void DX12DHashSetActive(bool active);
void DX12DHashMarkTextureCreated(ID3D12Resource *resource, const D3D12_RESOURCE_DESC *desc = nullptr);
void DX12DHashMarkSubresourceUpdated(ID3D12Resource *resource, UINT subresource);
void DX12DHashMarkSubresourceUpdatedEx(ID3D12Resource *resource, UINT subresource, bool fullSubresource);
void DX12DHashMarkAllSubresourcesUpdated(ID3D12Resource *resource);
void DX12DHashForgetResource(ID3D12Resource *resource);
void DX12DHashRecordCommandListUpdate(
	ID3D12GraphicsCommandList *list, ID3D12Resource *dst, UINT subresource, bool fullSubresource);
void DX12DHashRecordCommandListCopy(
	ID3D12GraphicsCommandList *list, ID3D12Resource *dst, ID3D12Resource *src);
void DX12DHashRecordCommandListCopyRegion(
	ID3D12GraphicsCommandList *list,
	ID3D12Resource *dst, UINT dstSubresource, UINT dstX, UINT dstY, UINT dstZ,
	ID3D12Resource *src, UINT srcSubresource, bool srcIsPlacedFootprint,
	const D3D12_BOX *srcBox, UINT srcFootprintWidth = 0, UINT srcFootprintHeight = 0);
void DX12DHashRecordCommandListResolve(
	ID3D12GraphicsCommandList *list,
	ID3D12Resource *dst, UINT dstSubresource,
	ID3D12Resource *src, UINT srcSubresource);
void DX12DHashRecordCommandListClearAll(
	ID3D12GraphicsCommandList *list, ID3D12Resource *dst);
void DX12DHashResetCommandList(ID3D12GraphicsCommandList *list);
void DX12DHashForgetCommandList(ID3D12CommandList *list);
void DX12DHashCommitSubmittedCommandLists(
	UINT numCommandLists, ID3D12CommandList *const *commandLists);
bool DX12DHashGetUploadStateSnapshot(
	ID3D12Resource *resource, uint64_t *outResourceGen, std::vector<uint64_t> *outSubresourceGens);

// ---------------------------------------------------------------------------
// Async upload channel (ring of allocators, no per-upload CPU wait).
// The game's queue waits on the upload fence at its next ExecuteCommandLists
// instead of the caller blocking on WaitForSingleObject per upload.
bool DX12UploadChannelHasPendingWork();
void DX12UploadChannelWaitOnQueue(ID3D12CommandQueue *queue);
void DX12UploadChannelDrainCompleted();

// Resource state query for the readback pipeline: returns the tracked current
// state of a resource (from creation initialState and recorded transitions).
// knownOut=false when no state is tracked; barrierTrackedOut=true when the
// state was observed from an explicit ResourceBarrier transition.
bool DX12GetResourceCurrentState(
	ID3D12Resource *resource,
	D3D12_RESOURCE_STATES *stateOut,
	bool *knownOut,
	bool *barrierTrackedOut);
bool DX12GetTextureSubresource0State(
	ID3D12Resource *resource,
	D3D12_RESOURCE_STATES *stateOut);

// Write-time static texture replacement (plan step 3.1). Implemented in the
// mod TU (ModRuntime/DX12LoadedResources.cpp) and consumed by the tracking TU descriptor
// hooks; this TU (resource queries) provides the texture hash cache the
// resolution is keyed on.
struct DescriptorRecord;
struct DX12TextureView;
std::shared_ptr<const DX12TextureView> DX12ResolveStaticTextureReplacementSrv(
	ID3D12Device *device, uint32_t originalHash, const DescriptorRecord &source);
bool DX12HasStaticTextureReplacementHash(uint32_t originalHash);
bool DX12HasDynamicTextureOverrideHashes();
bool DX12HasAnyTextureOverrideHash(uint32_t originalHash);
void DX12NotifyStaticTextureHashReady(ID3D12Resource *resource, uint32_t hash);
void DX12ForgetPendingStaticTextureSrvs(ID3D12Resource *resource);
void DX12ForgetPendingStaticTextureSrvSlot(SIZE_T destPtr);
void DX12ForgetPendingStaticTextureSrvRange(SIZE_T cpuStart, SIZE_T cpuEnd);
void DX12ClearPendingStaticTextureSrvs();
void DX12ForgetPendingStripTextureCapture(ID3D12Resource *resource);
void DX12ClearPendingStripTextureCaptures();
void DX12ForgetResourceContentGeneration(const void *resourceIdentity);
void DX12ClearResourceContentGenerations();

namespace DX12StaticTexDiag {
inline std::atomic<UINT64> totalSrvRecorded{0};
inline std::atomic<UINT64> readbackAllocBytes{0};
inline std::atomic<UINT64> notifyHashMatches{0};
inline std::atomic<UINT64> notifyPendingSrvEntries{0};
inline std::atomic<UINT64> srvRewritesApplied{0};
inline std::atomic<UINT64> dynHashMatches{0};
inline std::atomic<UINT64> pendingStripsActive{0};
} // namespace DX12StaticTexDiag
// True when every descriptor-relevant hashed texture override is an
// unconditional static replacement; gates the draw-path descriptor skip.
bool DX12StaticTextureReplacementAllDescriptorOverridesStatic();

// Write-time static replacement gates. The flags live here rather than in the
// mod-runtime internals because the readers are the hook, wrapper and
// presentation units (DX12ResourceTrackerHooks, DX12IaReplacement,
// DX12WrapperRuntimeUtils), which reach this header through DX12Core.h but
// must not pull the 4.8k-line DX12ModRuntimeInternal.h in to compare a flag
// against zero. Declaration and definition share one file here, so the read is
// a plain inline load at every call site: no caller pays a call for it, and a
// build without LTCG cannot turn it back into one.
//
// Atomic rather than volatile because the config thread publishes them while
// hook threads read them; relaxed loads and release stores are sufficient. The
// flag is only a cheap gate over the snapshot table, and correctness is
// carried by the reload generation bumped alongside every publish, so a stale
// read costs a recomputation and never a wrong result.
inline std::atomic<int> gHasStaticTextureReplacements{0};
inline std::atomic<int> gHasStaticIaReplacements{0};
inline std::atomic<bool> gHasAnyPreSkinIaRedirectTargets{false};
inline std::atomic<UINT64> gPreSkinRedirectMinVa{UINT64_MAX};
inline std::atomic<UINT64> gPreSkinRedirectMaxVa{0};
inline std::atomic<UINT64> gPreSkinRedirectPageBloom{0};
inline std::atomic<bool> gPreSkinRedirectHasUnbounded{false};
inline std::atomic<UINT32> gPreSkinRedirectBoundsSeq{0};
inline std::atomic<int> gHasCreationResourceOverrides{0};
inline std::atomic<int> gHasDenyCpuReadOverrides{0};
inline std::atomic<int> gHasExpandRegionCopyOverrides{0};
inline std::atomic<size_t> gDX12ReadbackWantedCount{0};
inline std::atomic<UINT64> gDX12RootSignatureEpoch{1};

inline bool DX12HasCreationResourceOverrides()
{
	return gHasCreationResourceOverrides.load(std::memory_order_relaxed) != 0;
}

inline bool DX12HasDenyCpuReadOverrides()
{
	return gHasDenyCpuReadOverrides.load(std::memory_order_relaxed) != 0;
}

inline bool DX12HasExpandRegionCopyOverrides()
{
	return gHasExpandRegionCopyOverrides.load(std::memory_order_relaxed) != 0;
}

inline bool DX12ReadbackHasWantedResources()
{
	return gDX12ReadbackWantedCount.load(std::memory_order_acquire) != 0;
}

// Cheap gate so descriptor-copy hot paths can skip all patch work when no
// static replacement table is active.
inline bool DX12HasStaticTextureReplacements()
{
	return gHasStaticTextureReplacements.load(std::memory_order_relaxed) != 0 &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModStaticSrv);
}

// Bind-time static IA replacement (plan step 3.2). Same gating idea for the
// IASet bind hot path.
inline bool DX12HasStaticIaReplacements()
{
	return gHasStaticIaReplacements.load(std::memory_order_relaxed) != 0 &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModStaticIa);
}
// Resolves the static geometry replacement for a bound IB/VB content hash.
// Fills the replacement view the same way the draw-time path does; returns
// false when there is no static replacement so the caller binds the
// original view unchanged.
bool DX12ResolveStaticIaReplacement(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList, DX12SimulateContext *state,
	bool indexBuffer,
	UINT vertexSlot,
	uint32_t contentHash,
	const D3D12_INDEX_BUFFER_VIEW *originalIndexView,
	D3D12_INDEX_BUFFER_VIEW *outIndexView,
	const D3D12_VERTEX_BUFFER_VIEW *originalVertexView,
	D3D12_VERTEX_BUFFER_VIEW *outVertexView);
UINT64 DX12GetIaHashContentGeneration();
UINT64 DX12GetIaHashResolveGeneration();
uint32_t DX12HashDescriptorBufferView(
	const DX12DescriptorSummary *descriptor, UINT64 fallbackGpuVirtualAddress,
	UINT64 fallbackSize);
uint32_t DX12ComputeDescriptorHuntHash(
	ID3D12Device *device, const DescriptorRecord &record, UINT64 *resourceGeneration = nullptr);
UINT64 DX12GetRootSignatureRegistrationGeneration(ID3D12RootSignature *rootSignature);
bool DX12GetRootSignatureSummary(
	ID3D12RootSignature *rootSignature, DX12RootSignatureSummary *summary);
std::shared_ptr<const DX12RootSignatureSummary> DX12GetRootSignatureSummaryShared(
	ID3D12RootSignature *rootSignature);
bool DX12GetPsoRootSignature(UINT64 psoIndex, ID3D12RootSignature **rootSignature);
void DX12GetResourceMetadataSnapshot(
	std::vector<DX12RootSignatureSummary> *rootSignatures,
	std::vector<DX12DescriptorSummary> *descriptors,
	std::vector<DX12PsoRootSummary> *psoRoots);
void DX12GetResourceMetadataSnapshot(
	std::vector<DX12RootSignatureSummary> *rootSignatures,
	std::vector<DX12DescriptorSummary> *descriptors,
	std::vector<DX12PsoRootSummary> *psoRoots,
	std::vector<DX12DescriptorHeapSummary> *descriptorHeaps);
void DX12GetTrackedResourceSnapshot(std::vector<DX12ResourceSummary> *resources);
ID3D12Resource *DX12AcquireUniqueBufferAllocation(UINT64 address, DX12BufferResourceSummary &allocation, UINT64 bytes = 1);
ID3D12Resource *DX12AcquireTrackedViewResource(ID3D12Resource *resource, UINT64 generation);
void DX12GetRetainedTrackedResourceSnapshot(std::vector<DX12ResourceSummary> *resources);
void DX12ReleaseTrackedResourceSnapshot(std::vector<DX12ResourceSummary> *resources);
bool DX12RetainResource(ID3D12Resource *resource);
void DX12ReleaseRetainedResource(ID3D12Resource *resource);
bool DX12FindDescriptorSummaryByCpuHandle(
	SIZE_T cpuHandle, DX12DescriptorSummary *summary);
bool DX12FindNativePaletteView(SIZE_T cpuHandle, DX12DescriptorSummary *summary);
bool DX12FindNativeTexture2DSrv(SIZE_T cpuHandle, DX12DescriptorSummary *summary);
bool DX12FindNativeCbv(SIZE_T cpuHandle, DX12DescriptorSummary *summary);
bool DX12FindDescriptorSummaryByCpuHandleLight(
	SIZE_T cpuHandle, DX12DescriptorSummary *summary);
void DX12FindDescriptorSummariesByCpuHandle(
	const SIZE_T *cpuHandles, size_t count,
	DX12DescriptorSummary *summaries, uint8_t *found,
	bool completeResourceInfo = true);
void DX12FindDescriptorSummariesByHeapSlot(
	ID3D12DescriptorHeap *heap,
	const UINT *slots,
	size_t count,
	DX12DescriptorSummary *summaries,
	uint8_t *found,
	bool completeResourceInfo = true);
UINT64 CurrentDescriptorEpoch();
UINT64 CurrentDescriptorQuerySerial();
UINT64 DX12GetDescriptorHeapVersion(ID3D12DescriptorHeap *heap);
bool DX12GetDescriptorSlotVersions(
	ID3D12DescriptorHeap *heap,
	const UINT *slots,
	size_t count,
	UINT64 *versions);
bool DX12GetDescriptorSlotIdentities(
	ID3D12DescriptorHeap *heap,
	const UINT *slots,
	size_t count,
	UINT64 *versions,
	UINT64 *valueIds);
bool FindDescriptorSummaryByCpuHandleAtEpoch(
	SIZE_T cpuHandle, UINT64 epoch, DX12DescriptorSummary *summary);
bool FindDescriptorSummaryByCpuHandleAtEpochAndKind(
	SIZE_T cpuHandle, UINT64 epoch, const char *kind, DX12DescriptorSummary *summary);
void DX12PrimeDescriptorHistoryForHunting();
bool DX12FindDescriptorHeapByPtr(
	ID3D12DescriptorHeap *heap, DX12DescriptorHeapSummary *summary);
bool DX12FindDescriptorHeapByGpuHandle(
	D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE type,
	DX12DescriptorHeapSummary *summary);
bool DX12FindDescriptorHeapByCpuHandle(
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE type,
	DX12DescriptorHeapSummary *summary);
void DX12BeginFrameAnalysisMetadataCache();
void DX12EndFrameAnalysisMetadataCache();


bool DX12RecordGraphicsPipelineState(
	ID3D12PipelineState *pipelineState, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc);
bool DX12RecordComputePipelineState(
	ID3D12PipelineState *pipelineState, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc);
void DX12RecordPipelineStateStream(
	ID3D12PipelineState *pipelineState, const D3D12_PIPELINE_STATE_STREAM_DESC *desc);
bool DX12GetPipelineStateShaderInfo(ID3D12PipelineState *pipelineState, DX12PsoShaderInfo *info);
std::vector<uint8_t> DX12CopyOriginalShaderBytecode(const char *stage, UINT64 hash);
bool DX12GetPsoShaderSummary(UINT64 psoIndex, DX12PsoShaderSummary *summary);
bool DX12GetPsoInputLayout(UINT64 psoIndex, DX12PsoInputLayoutInfo *layout);
void DX12DumpFrameAnalysis(UINT64 session);
void DX12RequestShaderDump();
bool DX12ShaderDumpIsCaptureRequested();
void DX12ShaderDumpBeginCapture();
bool DX12ShaderDumpEndCapture();
bool DX12ShaderDumpIsCapturingFrame();
bool DX12ShaderDumpIsBusy();
void DX12DumpCapturedFrameShaders();

// The outer timing probe was unified into Core/Diag/DX12Diag.h.


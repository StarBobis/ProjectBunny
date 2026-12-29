// DX12CommandListExecutor.cpp: command list execution entry points, frame begin and present replacement.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"
#include "DX12InheritedComputeViews.h"
#include "DX12PoolResources.h"
#include <tlhelp32.h>
#include "IaBufferElementCount.h"
#include "IniSpatialPool.h"
#include "../Presentation/DX12SwapChainQueues.h"
// Wrapper identity registry lock (DX12WrapperDetail::gWrapperLock), probed by
// the freeze watchdog: a hang inside wrapper lookup (UnwrapResource and
// friends) holds it and is otherwise invisible to the mod-side lock probes.
#include "../Presentation/DX12WrapperCore.h"
#include "../ShaderTools/DX12ShaderReflection.h"
#include "DX12DHashGpu.h"
#include "DX12InheritedComputeViews.h"


// IA views carry the format/stride directly. Allocation size and base offset
// are resolved only for the two properties that need the resource identity.
static float IaViewProperty(D3D12_GPU_VIRTUAL_ADDRESS address, UINT stride, DXGI_FORMAT indexFormat,
	bool index, migoto::ResourceProperty property, const DrawCallParameters &call, std::optional<UINT64> ownedSize,
	ID3D12Resource *knownResource = nullptr)
{
	using Property = migoto::ResourceProperty;
	if (!address) {
		if (property == Property::BindFlags || property == Property::Identity)
			return 0.0f;
		if (property == Property::SourceStride)
			return ResourcePropertyResult::UNKNOWN;
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	switch (property) {
	case Property::SourceStride:
		return ResourcePropertyResult::UNKNOWN;
	case Property::Identity: {
		if (knownResource)
			return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(knownResource));
		DX12BufferResourceSummary allocation;
		if (DX12ResolveBufferResourceByGpuVa(address, 1, &allocation) && allocation.resource)
			return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(allocation.resource));
		return 0.0f;
	}
	case Property::BindFlags: {
		const uint32_t slotFlag = static_cast<uint32_t>(index ? CustomResourceBindFlags::INDEX_BUFFER : CustomResourceBindFlags::VERTEX_BUFFER);
		if (knownResource)
			return static_cast<float>(DX12InferD3D11BindFlags(knownResource, slotFlag));
		DX12BufferResourceSummary allocation;
		if (DX12ResolveBufferResourceByGpuVa(address, 1, &allocation) && allocation.resource)
			return static_cast<float>(DX12InferD3D11BindFlags(allocation.resource, slotFlag));
		return static_cast<float>(slotFlag);
	}
	case Property::Format:
		return index && indexFormat != DXGI_FORMAT_UNKNOWN ? static_cast<float>(indexFormat) : ResourcePropertyResult::UNKNOWN;
	case Property::Stride:
		return stride ? static_cast<float>(stride) : ResourcePropertyResult::UNKNOWN;
	case Property::ByteSize:
	case Property::Offset: {
		UINT bytes = 0;
		if (!ownedSize) {
			DX12BufferResourceSummary allocation;
			if (!DX12ResolveBufferResourceByGpuVa(address, 1, &allocation) || !allocation.hasResourceDesc)
				return ResourcePropertyResult::UNKNOWN;
			ownedSize = allocation.resourceDesc.Width;
			bytes = static_cast<UINT>(allocation.resourceOffset);
		}
		if (property == Property::ByteSize)
			return ResourcePropertyResult::BufferSize(*ownedSize);
		return static_cast<float>(index ? migoto::IndexRegionOffset(bytes, call.FirstIndex, indexFormat) :
			migoto::VertexRegionOffset(bytes, call.FirstVertex, stride));
	}
	default:
		return ResourcePropertyResult::NOT_A_TEXTURE;
	}
}

static float IaViewProperty(const D3D12_INDEX_BUFFER_VIEW &view, migoto::ResourceProperty property,
	const DrawCallParameters &call, std::optional<UINT64> ownedSize = {}, ID3D12Resource *knownResource = nullptr)
{
	return IaViewProperty(view.BufferLocation, migoto::DxgiFormatSize(view.Format), view.Format, true, property, call, ownedSize, knownResource);
}

static float IaViewProperty(const D3D12_VERTEX_BUFFER_VIEW &view, migoto::ResourceProperty property,
	const DrawCallParameters &call, std::optional<UINT64> ownedSize = {}, ID3D12Resource *knownResource = nullptr)
{
	return IaViewProperty(view.BufferLocation, view.StrideInBytes, DXGI_FORMAT_UNKNOWN, false, property, call, ownedSize, knownResource);
}

float DX12CommandListExecutor::ReadGameScissor(ID3D12GraphicsCommandList *list, unsigned slot, ParamOverrideType edge)
{
	static_assert(migoto::ScissorRectCount == D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	if (!state || slot >= state->scissorRectCount)
		return 0;
	const auto &rect = state->scissorRects[slot];
	switch (edge) {
	case ParamOverrideType::SCISSOR_LEFT: return static_cast<float>(rect.left);
	case ParamOverrideType::SCISSOR_TOP: return static_cast<float>(rect.top);
	case ParamOverrideType::SCISSOR_RIGHT: return static_cast<float>(rect.right);
	case ParamOverrideType::SCISSOR_BOTTOM: return static_cast<float>(rect.bottom);
	default: return 0;
	}
}

static const DX12ActiveIaState *ObservedGameIa(ID3D12GraphicsCommandList *list)
{
	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	const auto epoch = DX12HotPathState::iaPropertyEpoch.load(std::memory_order_relaxed);
	return state && (epoch & 1) && state->ia.propertyEpoch == epoch ? &state->ia : nullptr;
}

static const D3D12_VERTEX_BUFFER_VIEW *ObservedVertexView(const DX12ActiveIaState &ia, unsigned slot)
{
	if (slot >= std::size(ia.vertexBuffers) || !(ia.observedPropertySlots & (UINT64{1} << slot)) || !ia.hasVertexBuffer[slot])
		return nullptr;
	return &ia.vertexBuffers[slot];
}

static const D3D12_INDEX_BUFFER_VIEW *ObservedIndexView(const DX12ActiveIaState *ia)
{
	return ia && (ia->observedPropertySlots & DX12ActiveIaState::IndexPropertyBit) && ia->hasIndexBuffer ? &ia->indexBuffer : nullptr;
}

const D3D12_INDEX_BUFFER_VIEW *DX12CommandListExecutor::IndexViewForRegion(
	ID3D12Resource *&allocation, D3D12_RESOURCE_STATES *allocationState) const
{
	for (const auto &[slot, source] : mAssignedIa) {
		if (!slot) {
			allocation = source.bound.Get();
			if (allocationState)
				*allocationState = source.readState;
			return mCurrentIaState.hasIndexBuffer ? &mCurrentIaState.indexView : nullptr;
		}
	}
	return ObservedIndexView(ObservedGameIa(mCommandList));
}

bool DX12CommandListExecutor::ApplyGraphicsUavNamedResource(
	const Bunny::CommandListTarget &target,
	const std::wstring &resourceName,
	bool preserveSrvOnNull,
	bool rawView)
{
	const auto stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(resourceName);
	bool wasLocal = false;
	const auto localResolved = ResolveLocalResourceAlias(stripped, &wasLocal);
	const auto ref = wasLocal
		? (!MigotoIniCommandListUtils::EqualsI(localResolved, L"null")
			? DX12ComputeResourceRef::Capture(localResolved)
			: DX12ComputeResourceRef{ stripped, L"null" })
		: DX12ComputeResourceRef::Capture(resourceName);
	if (MigotoIniCommandListUtils::EqualsI(ref.name, L"null")) {
		if (!preserveSrvOnNull || MigotoIniCommandListUtils::EqualsI(ref.view, L"null"))
			ApplyGraphicsUavNull(target);
		return true;
	}
	if (mComputeSession) {
		const auto key = Bunny::IniDocumentText::ToLower(ref.name);
		if (const auto it = mComputeSession->snapshots.find(key);
			it != mComputeSession->snapshots.end() && it->second.resource &&
			(it->second.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
			if (ApplyGraphicsUavBufferSnapshot(target, it->second, rawView || it->second.rawView, ref.name))
				return true;
		}
	}
	{
		std::shared_ptr<const DX12TextureView> rwTexView;
		EnsurePersistentRwTexture(mDevice, ref.name, &rwTexView);
		if (rwTexView && rwTexView->resource) {
			if (ApplyGraphicsUavTexture(target, rwTexView->resource.Get(), rwTexView->desc.Format,
					DX12ModTextureReadState, ref.name))
				return true;
		}
	}
	{
		DX12ComputeBufferSnapshot snap;
		bool haveBuf = false;
		{
			if (const auto loaded = EnsureLoadedResourceForPreSkin(mDevice, ref.name);
				loaded && loaded->resource && loaded->allowBufferUav) {
				if (EnsureResourceUavLocked(mDevice, mCommandList, loaded.Get(), loaded->stride, 0, true,
						nullptr, loaded->format, rawView || loaded->allowRawBuffer) &&
					loaded->uavResource && loaded->uavByteWidth) {
					snap.resource = loaded->uavResource;
					snap.byteWidth = loaded->uavByteWidth;
					snap.stride = loaded->uavStride ? loaded->uavStride : 4u;
					snap.structureStride = (!loaded->uavRaw && loaded->uavFormat == DXGI_FORMAT_UNKNOWN) ? snap.stride : 0u;
					snap.format = loaded->uavFormat;
					snap.rawView = loaded->uavRaw;
					snap.readState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
					haveBuf = true;
				}
			}
		}
		if (haveBuf && snap.resource) {
			DX12MarkLoadedUavWritePending(mCommandList, snap.resource.Get());
			if (ApplyGraphicsUavBufferSnapshot(target, snap, rawView || snap.rawView, ref.name))
				return true;
		}
	}
	if (!preserveSrvOnNull)
		ApplyGraphicsUavNull(target);
	return false;
}

const D3D12_VERTEX_BUFFER_VIEW *DX12CommandListExecutor::VertexViewForRegion(
	unsigned slot, ID3D12Resource *&allocation, D3D12_RESOURCE_STATES *allocationState) const
{
	const auto local = std::ranges::find(mGameVertexBuffers, slot, &DX12ModIaReplacement::GameVertexBinding::slot);
	if (local != mGameVertexBuffers.end()) {
		allocation = local->resource.Get();
		if (allocationState)
			*allocationState = local->readState;
		return &local->view;
	}
	for (const auto &entry : mAssignedIa)
		if (entry.first == slot) {
			allocation = entry.second.bound.Get();
			if (allocationState)
				*allocationState = entry.second.readState;
			const auto *vertex = FindIaVertexSlot(mCurrentIaState, slot);
			return vertex ? &vertex->vertexView : nullptr;
		}
	const auto *ia = ObservedGameIa(mCommandList);
	return ia ? ObservedVertexView(*ia, slot) : nullptr;
}

float DX12CommandListExecutor::ReadGameIaProperty(ID3D12GraphicsCommandList *list, std::optional<unsigned> vertexSlot,
	migoto::ResourceProperty property, const DrawCallParameters &call)
{
	const float missingValue = (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
		0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto *ia = ObservedGameIa(list);
	if (!ia)
		return missingValue;
	if (vertexSlot) {
		if (const auto *view = ObservedVertexView(*ia, *vertexSlot))
			return IaViewProperty(*view, property, call);
	} else if (const auto *view = ObservedIndexView(ia)) {
		return IaViewProperty(*view, property, call);
	}
	return missingValue;
}

float DX12CommandListExecutor::ReadIaProperty(std::optional<unsigned> vertexSlot, migoto::ResourceProperty property,
	const DrawCallParameters &call) const
{
	if (vertexSlot && !mGameVertexBuffers.empty()) {
		const auto local = std::ranges::find(mGameVertexBuffers, *vertexSlot, &DX12ModIaReplacement::GameVertexBinding::slot);
		if (local != mGameVertexBuffers.end())
			return IaViewProperty(local->view, property, call, local->view.SizeInBytes, local->resource.Get());
	}
	for (const auto &[slot, allocation] : mAssignedIa) {
		if (slot != vertexSlot)
			continue;
		if (!slot)
			return IaViewProperty(mCurrentIaState.indexView, property, call, allocation.size, allocation.bound.Get());
		if (const auto *view = FindIaVertexSlot(mCurrentIaState, *slot))
			return IaViewProperty(view->vertexView, property, call, allocation.size, allocation.bound.Get());
	}
	return ReadGameIaProperty(mCommandList, vertexSlot, property, call);
}

#if DX12_TIMING_BUILD
#include "../Core/Diag/DX12WatchdogUnwind.h"

// Frame-boundary breadcrumb. Everything that can block a user-visible freeze
// lives inside DX12ModBeginFrame (the tail of the Present wrapper on the game's
// present thread), so when the game stops dead the last stage marker left
// behind names the blocking call exactly. Written with a relaxed store and
// never formatted unless a marker is requested: no allocation, no lock, no log
// traffic, so it cannot perturb the timing it measures.
namespace
{
	std::atomic<const char *> gFrameBoundaryStage{ nullptr };
}

// The header declares this as an inline no-op outside TIMING builds, and this
// whole block is TIMING-only, so the signature stays identical either way.
void DX12MarkStage(const char *stage)
{
	gFrameBoundaryStage.store(stage, std::memory_order_relaxed);
}

// Reads the breadcrumb back for a one-line diagnostic. A frozen process stops
// emitting, so the marker is reported at the START of every frame boundary:
// the line printed by frame N+1 names the stage frame N died in.
void DX12LogFrameBoundaryStage()
{
	const char *stage = gFrameBoundaryStage.load(std::memory_order_relaxed);
	DX12_LOG("DX12KeyDiag",
		"event=frame_stage present=%ld stage=%s",
		DX12RuntimeState::GetPresentCount(), stage ? stage : "unknown");
}


namespace
{
	void MarkFrameBoundaryStage(const char *stage)
	{
		DX12MarkStage(stage);
	}
}
#else
namespace
{
	void MarkFrameBoundaryStage(const char *) {}
}
#endif


#if DX12_TIMING_BUILD
// Freeze watchdog (TIMING builds only). When the present counter stops
// advancing, the game is either deadlocked on one of the mod locks or
// stalled inside a driver/GPU wait - and the frozen thread never publishes
// its TLS log buffer, so the log alone cannot name the blocking call. This
// thread detects the stall externally and dumps the frame-boundary stage
// marker plus non-blocking probes of every lock the mod runtime can wait on
// (TryAcquire only: the probes themselves can never deadlock). The first
// report lands ~1.5s into the stall and repeats while it persists.
// Declared here so DX12ModBeginFrame can arm it; defined below once the
// pending-overlay statics exist.
class DX12FreezeWatchdog
{
public:
	static void Start();

private:
	static constexpr ULONGLONG kReportAfterStallMs = 1500;
	// Stall age at which the first report also snapshots every thread's
	// native stack. The lock probes name a held lock but cannot see a
	// thread parked inside a driver/NGX call; the stack can.
	static constexpr ULONGLONG kStackCaptureAfterStallMs = 1500;

	inline static volatile LONG sStarted = 0;
	// One snapshot per stall: armed by the first report, re-armed when the
	// present counter advances so a later, distinct freeze captures again.
	inline static volatile LONG sStacksCaptured = 0;

	static DWORD WINAPI ThreadProc(void *parameter);
	static const char *ProbeSrwLock(SRWLOCK *lock);
	static const char *ProbeMutex(std::mutex *mutex);
	static void Report(LONG present, ULONGLONG stalledMs);
	static void CaptureThreadStacks();
};
#endif


bool TextureOverrideMatchCsSatisfied(
	const Bunny::TextureOverrideConfig &config,
	const std::unordered_set<std::wstring> &activePreSkinSections)
{
	if (!config.hasCsHash)
		return true;
	if (activePreSkinSections.empty())
		return false;
	return activePreSkinSections.find(config.section) != activePreSkinSections.end();
}


bool TextureOverrideDependsOnActivePreSkin(
	const Bunny::TextureOverrideConfig &config)
{
	return config.hasCsHash;
}


const std::unordered_set<std::wstring> &EmptyActivePreSkinSections()
{
	static const std::unordered_set<std::wstring> empty;
	return empty;
}


bool IaCandidateIndexesDependOnActivePreSkin(
	const std::vector<size_t> &candidateIndexes)
{
	for (size_t index : candidateIndexes) {
		if (index >= gIaTextureOverrides.size())
			continue;
		const DX12IaTextureOverrideCandidate &candidate = gIaTextureOverrides[index];
		if (candidate.config &&
		    TextureOverrideDependsOnActivePreSkin(*candidate.config))
			return true;
	}
	return false;
}


bool IaTriggeredCandidatesDependOnActivePreSkin(
	const std::vector<DX12TriggeredTextureOverride> &candidateTriggers)
{
	for (const DX12TriggeredTextureOverride &triggered : candidateTriggers) {
		if (triggered.config &&
		    TextureOverrideDependsOnActivePreSkin(*triggered.config))
			return true;
	}
	return false;
}


bool DX12ModHasPresets()
{
	return gHasPresets.load(std::memory_order_acquire);
}

void DX12ModBeginFrame(IDXGISwapChain *swapChain, const std::optional<DX12FrameInput> &input, bool keysProcessed)
{
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute) ||
		!DX12RuntimeState::IsModsMasterEnabled())
		return;
	DX12PrewarmNativeGpuPalettePool(swapChain);
#if DX12_TIMING_BUILD
	// Arm the freeze watchdog with the first frame boundary; cheap no-op
	// afterwards (single interlocked check per frame).
	DX12FreezeWatchdog::Start();
#endif
	// Report the stage the PREVIOUS frame boundary died in, before overwriting
	// the marker below. A frozen process stops emitting here, so the last line
	// this prints is the frame that never finished - without it the breadcrumb
	// is invisible, because nothing runs after the block to read it back.
	if (DX12DiagProf::Enabled() || DX12DiagLog::DebugEnabled())
		DX12LogFrameBoundaryStage();
	MarkFrameBoundaryStage("begin_frame");
	// Frame-variable collection (window/cursor snapshot + ~20 global writes
	// per frame) only matters when command lists can actually read the
	// variables; skip the whole snapshot when the mod has none.
	if ((!keysProcessed || (!gHasKeyBindings.load(std::memory_order_relaxed) && !DX12ModHasPresets())) &&
		(gHasCommandLists.load(std::memory_order_relaxed) || gHasKeyBindings.load(std::memory_order_relaxed)))
		DX12VmFrameVariablesUtils::UpdateForSwapChain(swapChain);
	MarkFrameBoundaryStage("key_bindings");
	if (!keysProcessed)
		ProcessDx12KeyBindingsForFrame(swapChain, input);
	MarkFrameBoundaryStage("pre_skin_clear");

	std::vector<ID3D12Resource*> releasePreSkinResources;
	// Without pre-skin candidates there is no active-producer set to clear
	// and no idle tracking to maintain: skip the per-frame exclusive lock
	// entirely instead of serializing recording threads on it for nothing.
	if (gHasPreSkinTextureOverrideCandidates != 0 &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModPreskinProbe)) {
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinLock, "Lock.preSkinExclusive");
		MarkFrameBoundaryStage("pre_skin_clear_locked");
		// Track idle frames: if no active pre-skin overrides existed last frame, count idle.
		// If pre-skin was actively matching, reset idle counter immediately.
		if (gActivePreSkinTextureOverrides.empty()) {
			LONG idle = InterlockedIncrement(&gPreSkinBindingIdleFrames);
			if (idle > kPreSkinBindingIdleMax)
				InterlockedExchange(&gPreSkinBindingIdleFrames, kPreSkinBindingIdleMax);
		} else {
			InterlockedExchange(&gPreSkinBindingIdleFrames, 0);
		}
		ClearActivePreSkinTextureOverridesLocked(&releasePreSkinResources);
		ReleaseSRWLockExclusive(&gPreSkinLock);
	}
	MarkFrameBoundaryStage("pre_skin_release");
	ReleaseMovedPreSkinResources(&releasePreSkinResources);

	// Preload pre-skin replacement resources once per mod generation so the
	// first match does not pay synchronous file I/O + resource creation on
	// the command-recording thread. Loading is spread across frames (a fixed
	// batch per Present) so a large mod cannot freeze a single frame; the
	// generation is only marked complete when the batch loop finishes.
	{
		static UINT64 sPreSkinResourcesPreloadedGeneration = 0;
		static UINT64 sOutputResizePreloadGeneration = 0;
		static LONG sOutputResizePreloadIdleFrames = 0;
		static UINT sOutputResizePreloadFrameBudget = 0;
		const UINT64 preloadGeneration = DX12ModGetReloadGenerationFast();
		const bool preloadPreSkin = gHasPreSkinTextureOverrideCandidates != 0 &&
			DX12StageGates::Enabled(DX12StageGates::Gate::ModPreskinPreload);
		if (preloadPreSkin &&
			sPreSkinResourcesPreloadedGeneration != preloadGeneration)
		{
			ID3D12Device *preloadDevice = nullptr;
			if (swapChain &&
				SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&preloadDevice))) &&
				preloadDevice)
			{
				MarkFrameBoundaryStage("preload_resources");
				if (PreloadPreSkinReplacementResources(preloadDevice))
					sPreSkinResourcesPreloadedGeneration = preloadGeneration;
				preloadDevice->Release();
			}
		}
		if (preloadPreSkin)
		{
			if (sOutputResizePreloadGeneration != preloadGeneration)
			{
				sOutputResizePreloadGeneration = preloadGeneration;
				sOutputResizePreloadIdleFrames = 0;
				sOutputResizePreloadFrameBudget = 0;
			}
			// Idle-frame gate plus a hard frame budget: progress-based
			// re-arming alone could keep the preload loop alive indefinitely
			// when new tracked resources keep appearing, charging the frame
			// boundary with a full resource scan every Present.
			if (sOutputResizePreloadIdleFrames < 30 &&
			    sOutputResizePreloadFrameBudget < 120)
			{
				++sOutputResizePreloadFrameBudget;
				ID3D12Device *preloadDevice = nullptr;
				if (swapChain &&
					SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&preloadDevice))) &&
					preloadDevice)
				{
					MarkFrameBoundaryStage("preload_output_resize");
					const bool progress =
						PreloadPreSkinOutputResizeCache(preloadDevice);
					sOutputResizePreloadIdleFrames =
						progress ? 0 : sOutputResizePreloadIdleFrames + 1;
					preloadDevice->Release();
				}
			}
		}
	}

	MarkFrameBoundaryStage("done");
}


bool DX12ModPreparePresentReplacement(
	ID3D12GraphicsCommandList *commandList, DX12ModIaReplacement *replacement)
{
	if (!commandList || !replacement)
		return false;
	if (!DX12ModNeedsPresentReplacement())
		return false;

	DX12MarkStage("prepare_present_enter");
	const LONG present = DX12RuntimeState::GetPresentCount();
	if (ReadAcquire(&gPresentCommandListExecutedPresent) == present)
		return false;
	for (;;) {
		const LONG observed = ReadAcquire(&gPresentCommandListExecutedPresent);
		if (observed == present)
			return false;
		if (InterlockedCompareExchange(
			    &gPresentCommandListExecutedPresent, present, observed) == observed)
			break;
	}

	const auto *rtState = DX12CommandListRuntime::GetStatePtrFast(commandList);
	ID3D12Device *const cachedDev = rtState ? rtState->device : nullptr;
	ID3D12Device *device = AcquireModDeviceFast(commandList, cachedDev);
	if (!device) {
		DX12_LOG_FLUSH("DX12PresentDiag",
			"event=prepare_skip reason=no_device present=%ld", present);
		InterlockedCompareExchange(&gPresentCommandListExecutedPresent, present - 1, present);
		return false;
	}
	const auto releaseDevice = [&]() {
		if (!cachedDev && device)
			device->Release();
	};

	DX12MarkStage("prepare_run_named");
	std::vector<DX12PendingResourceViewRequest> pendingResourceViews;
	bool changed = RunNamedCommandList(
		device, commandList, L"Present", replacement, &pendingResourceViews);
	if (!pendingResourceViews.empty() && !DX12StageGates::Enabled(DX12StageGates::Gate::ModResourceViews)) {
		releaseDevice();
		return false;
	}
	DX12MarkStage("prepare_run_named_done");
	DX12IaHashState emptyIa = EmptyIaHashState();
	changed |= ApplyPendingResourceViewsForCommandList(
		device, commandList, emptyIa, pendingResourceViews, replacement);
	releaseDevice();
	// Custom element records are work too: a [Present] list that only
	// records elements (this UI panel mod does exactly that) never marks the
	// replacement changed, and without them the element replay below would
	// be gated off entirely.
	const bool hasWork = changed || !replacement->customElementRecords.empty();
	DX12_LOG_FLUSH_DEBUG("DX12PresentDiag",
		"event=prepare_ran present=%ld changed=%d elementRecords=%zu",
		present, changed ? 1 : 0, replacement->customElementRecords.size());
	DX12MarkStage("prepare_present_leave");
	return hasWork;
}


// Custom shader element invocations recorded while the [Present] command
// list ran (phase 2.4). Recording happens at the first intercepted draw of
// the frame (the VM must run where a game list is being recorded), but the
// replay must land at Present time - the DX11 runtime executes [Present]
// after the game's rendering, and drawing earlier would both race the back
// buffer's PRESENT state and be overdrawn by the game's own frame. Records
// are therefore parked here and replayed by DX12PresentOverlayCompose,
// called from the Present wrapper right before the original Present.
class DX12PendingPresentOverlay
{
public:
	std::vector<DX12ModIaReplacement::CustomElementRecord> records;
	ID3D12Device *device = nullptr; // AddRef'd while parked

	void Reset()
	{
		records.clear();
		if (device) {
			device->Release();
			device = nullptr;
		}
	}
};

static std::mutex sPendingPresentOverlayLock;
static DX12PendingPresentOverlay sPendingPresentOverlay;

void DX12ModOnQueueSubmit()
{
#if DX12_TIMING_BUILD
	DX12FreezeWatchdog::Start();
#endif
}

#if DX12_TIMING_BUILD
void DX12FreezeWatchdog::Start()
{
	if (InterlockedCompareExchange(&sStarted, 1, 0) != 0)
		return;
	HANDLE thread = CreateThread(
		nullptr, 0, &DX12FreezeWatchdog::ThreadProc, nullptr, 0, nullptr);
	if (thread)
		CloseHandle(thread);
}

DWORD WINAPI DX12FreezeWatchdog::ThreadProc(void *)
{
	LONG lastPresent = -1;
	ULONGLONG lastAdvanceTick = GetTickCount64();
	for (;;) {
		Sleep(250);
		const LONG present = DX12RuntimeState::GetPresentCount();
		const ULONGLONG now = GetTickCount64();
		if (present != lastPresent) {
			lastPresent = present;
			lastAdvanceTick = now;
			InterlockedExchange(&sStacksCaptured, 0);
			continue;
		}
		const ULONGLONG stalledMs = now - lastAdvanceTick;
		if (stalledMs < kReportAfterStallMs)
			continue;
		// Symbol resolution is the one stall this watchdog can still disarm:
		// a dbghelp/symsrv copy that loaded after the install-time sweep and is
		// now fetching a PDB over the network is invisible to every lock probe.
		// Re-sweeping costs one module snapshot and installs the retrieval
		// stubs that turn that fetch into an immediate store miss.
		DX12DbgHelpHooks::Rescan();
		Report(present, stalledMs);
		// Keep re-reporting while the stall persists: a lock that is
		// released between reports shows up as a state transition.
		Sleep(static_cast<DWORD>(kReportAfterStallMs));
	}
	return 0;
}

const char *DX12FreezeWatchdog::ProbeSrwLock(SRWLOCK *lock)
{
	if (TryAcquireSRWLockExclusive(lock)) {
		ReleaseSRWLockExclusive(lock);
		return "free";
	}
	return "HELD";
}

const char *DX12FreezeWatchdog::ProbeMutex(std::mutex *mutex)
{
	if (mutex->try_lock()) {
		mutex->unlock();
		return "free";
	}
	return "HELD";
}

static void LogRemovedDeviceBreadcrumbs(ID3D12Device *device, HRESULT removedReason, LONG present)
{
	Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
	const HRESULT query = device->QueryInterface(IID_PPV_ARGS(&dred));
	if (FAILED(query)) {
		DX12_LOG_FLUSH("DX12Dred", "present=%ld,removed=0x%lx,query=0x%lx",
			present, static_cast<unsigned long>(removedReason), static_cast<unsigned long>(query));
		return;
	}
	D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs{};
	D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
	const HRESULT breadcrumbResult = dred->GetAutoBreadcrumbsOutput1(&breadcrumbs);
	const HRESULT faultResult = dred->GetPageFaultAllocationOutput1(&fault);
	DX12_LOG_FLUSH("DX12Dred",
		"present=%ld,removed=0x%lx,breadcrumbs=0x%lx,pageFault=0x%lx,pageFaultVa=0x%llx",
		present, static_cast<unsigned long>(removedReason), static_cast<unsigned long>(breadcrumbResult),
		static_cast<unsigned long>(faultResult), static_cast<unsigned long long>(fault.PageFaultVA));
	if (FAILED(breadcrumbResult))
		return;
	UINT examined = 0;
	UINT logged = 0;
	for (const auto *node = breadcrumbs.pHeadAutoBreadcrumbNode;
			node && examined < 256 && logged < 8; node = node->pNext, ++examined) {
		if (!node->pLastBreadcrumbValue || !node->BreadcrumbCount)
			continue;
		const UINT completed = *node->pLastBreadcrumbValue;
		if (completed >= node->BreadcrumbCount)
			continue;
		const UINT nextOperation = node->pCommandHistory ? static_cast<UINT>(node->pCommandHistory[completed]) : UINT_MAX;
		DX12_LOG_FLUSH("DX12Dred", "event=incomplete_list,queue=%p,list=%p,completed=%u,total=%u,nextOperation=%u",
			node->pCommandQueue, node->pCommandList, completed, node->BreadcrumbCount, nextOperation);
		++logged;
	}
}

void DX12FreezeWatchdog::Report(LONG present, ULONGLONG stalledMs)
{
	const char *stage = gFrameBoundaryStage.load(std::memory_order_relaxed);
	const LONG executedPresent =
		InterlockedCompareExchange(&gPresentCommandListExecutedPresent, 0, 0);
	const UINT64 uploadCompleted =
		DX12DdsTextureLoadUtils::s_uploadFence ?
			DX12DdsTextureLoadUtils::s_uploadFence->GetCompletedValue() : 0;
	const char *overlayLock = "HELD";
	size_t overlayRecords = 0;
	if (sPendingPresentOverlayLock.try_lock()) {
		overlayRecords = sPendingPresentOverlay.records.size();
		sPendingPresentOverlayLock.unlock();
		overlayLock = "free";
	}
	// Device removal state: a stalled present count is explained far better by
	// "the device is gone" (0x887a0005 removed / 0x887a0006 hung / 0x887a0007
	// reset) than by any proxy-side counter, and it separates a driver/GPU TDR
	// from a submission the proxy swallowed. Queried through the tracked game
	// queue, the only device handle the proxy has before the first Present.
	char removedReasonText[24] = "n/a";
	ID3D12CommandQueue *watchdogQueue = DX12CommandQueueState::Acquire();
	if (watchdogQueue) {
		ID3D12Device *watchdogDevice = nullptr;
		if (SUCCEEDED(watchdogQueue->GetDevice(IID_PPV_ARGS(&watchdogDevice))) &&
		    watchdogDevice) {
			const HRESULT removedReason = watchdogDevice->GetDeviceRemovedReason();
			snprintf(removedReasonText, sizeof(removedReasonText), "0x%lx",
				static_cast<unsigned long>(removedReason));
			static LONG dredReportedPresent = -1; // Only the watchdog thread calls Report.
			if (FAILED(removedReason) && dredReportedPresent != present) {
				dredReportedPresent = present;
				LogRemovedDeviceBreadcrumbs(watchdogDevice, removedReason, present);
			}
			watchdogDevice->Release();
		}
		watchdogQueue->Release();
	}
	DX12_LOG_FLUSH("DX12FreezeWatchdog",
		"event=stall present=%ld executedPresent=%ld stalledMs=%llu stage=%s "
		"skipAll=%ld hookFlags=0x%llx uploadPending=%d uploadPendingFence=%llu uploadCompleted=%llu "
		"gameQueue=%d deviceRemovedReason=%s overlayRecords=%zu",
		present,
		executedPresent,
		static_cast<unsigned long long>(stalledMs),
		stage ? stage : "unknown",
		static_cast<long>(DX12HotPathState::skipAll.load()),
		static_cast<unsigned long long>(
			DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed)),
		DX12DdsTextureLoadUtils::s_uploadHasPending.load(
			std::memory_order_acquire) ? 1 : 0,
		static_cast<unsigned long long>(
			DX12DdsTextureLoadUtils::s_uploadPendingFenceValue),
		static_cast<unsigned long long>(uploadCompleted),
		watchdogQueue ? 1 : 0,
		removedReasonText,
		overlayRecords);
	DX12_LOG_FLUSH("DX12FreezeWatchdog",
		"event=locks mod=%s preskin=%s upload=%s vmGlobals=%s overlay=%s "
		"descriptor=%s wrapper=%s",
		ProbeSrwLock(&gModLock),
		ProbeSrwLock(&gPreSkinLock),
		ProbeSrwLock(&DX12DdsTextureLoadUtils::s_uploadLock),
		ProbeMutex(&MigotoCommandVmUtils::VariableStore::globalsMutex),
		overlayLock,
		ProbeSrwLock(&gDescriptorLock),
		ProbeSrwLock(&DX12WrapperDetail::gWrapperLock));
	if ((stalledMs >= kStackCaptureAfterStallMs &&
	     InterlockedCompareExchange(&sStacksCaptured, 1, 0) == 0) ||
	    (stalledMs >= 6000 &&
	     InterlockedCompareExchange(&sStacksCaptured, 2, 1) == 1))
		CaptureThreadStacks();
}

namespace
{
	constexpr unsigned int kSnapshotMaxFrames = 32;
	// ZZZ fans out well past a hundred job-worker threads; the cap must
	// clear all of them or the one thread that matters (the render thread,
	// created early but enumerated in creation order behind hordes of
	// workers) never gets captured.
	constexpr unsigned int kSnapshotMaxThreads = 256;
	constexpr unsigned int kSnapshotMaxModules = 512;

	// Module table built from a toolhelp module snapshot. Address resolution
	// runs while target threads are suspended, so it must not touch the
	// loader lock - a suspended thread may be holding it. A kernel snapshot
	// plus a plain sorted array keeps the whole probe lock-free.
	struct SnapshotModule
	{
		unsigned long long base = 0;
		unsigned long long end = 0;
		char path[MAX_PATH] = {};
	};

	struct SnapshotFrame
	{
		void *address = nullptr;
		unsigned long long moduleBase = 0;
		unsigned long long moduleOffset = 0;
		char module[256] = {};
	};

	struct SnapshotThreadStack
	{
		unsigned long threadId = 0;
		unsigned int frameCount = 0;
		DWORD unwindException = 0;
		SnapshotFrame frames[kSnapshotMaxFrames];
	};

	// Static storage: the watchdog is a single thread and captures at most
	// once per stall, so no synchronization is needed around these buffers.
	SnapshotModule sSnapshotModules[kSnapshotMaxModules];
	SnapshotThreadStack sSnapshotStacks[kSnapshotMaxThreads];

	unsigned int BuildModuleTable()
	{
		const unsigned long processId = GetCurrentProcessId();
		HANDLE snapshot = CreateToolhelp32Snapshot(
			TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, processId);
		unsigned int count = 0;
		if (snapshot == INVALID_HANDLE_VALUE)
			return 0;
		MODULEENTRY32W entry = {};
		entry.dwSize = sizeof(entry);
		if (Module32FirstW(snapshot, &entry)) {
			do {
				if (count >= kSnapshotMaxModules)
					break;
				SnapshotModule &module = sSnapshotModules[count++];
				module.base = reinterpret_cast<unsigned long long>(entry.modBaseAddr);
				module.end = module.base + entry.modBaseSize;
				WideCharToMultiByte(CP_ACP, 0, entry.szExePath, -1,
					module.path, MAX_PATH, nullptr, nullptr);
			} while (Module32NextW(snapshot, &entry));
		}
		CloseHandle(snapshot);
		// Enumeration order is load order, not base address order; the
		// binary search below requires ascending bases. Nearly sorted input
		// makes insertion sort linear and dependency-free.
		for (unsigned int i = 1; i < count; ++i) {
			SnapshotModule value = sSnapshotModules[i];
			unsigned int j = i;
			while (j > 0 && sSnapshotModules[j - 1].base > value.base) {
				sSnapshotModules[j] = sSnapshotModules[j - 1];
				--j;
			}
			sSnapshotModules[j] = value;
		}
		return count;
	}

	// Resolves an address against the snapshot table; leaves the frame's
	// module fields empty for addresses outside every module (jit, stubs).
	void ResolveFrameModule(SnapshotFrame &frame,
		const SnapshotModule *modules, unsigned int moduleCount)
	{
		const unsigned long long address =
			reinterpret_cast<unsigned long long>(frame.address);
		int low = 0;
		int high = static_cast<int>(moduleCount) - 1;
		while (low <= high) {
			const int mid = low + (high - low) / 2;
			const SnapshotModule &module = modules[mid];
			if (address < module.base) {
				high = mid - 1;
			} else if (address >= module.end) {
				low = mid + 1;
			} else {
				frame.moduleBase = module.base;
				frame.moduleOffset = address - module.base;
				strncpy_s(frame.module, module.path, _TRUNCATE);
				return;
			}
		}
	}

#if defined(_M_X64)
	// Keep the recorded prefix when the suspended thread cannot be unwound.
	void UnwindSuspendedThread(CONTEXT &context, SnapshotThreadStack &stack,
		const SnapshotModule *modules, unsigned int moduleCount)
	{
		stack.frameCount = 0;
		stack.unwindException = 0;
		while (context.Rip && stack.frameCount < kSnapshotMaxFrames) {
			SnapshotFrame &frame = stack.frames[stack.frameCount++];
			frame = {};
			frame.address = reinterpret_cast<void *>(context.Rip);
			ResolveFrameModule(frame, modules, moduleCount);
			if (!frame.moduleBase)
				break;
			const auto stackPointer = context.Rsp;
			const auto step = DX12TryUnwindWatchdogFrame(context);
			stack.unwindException = step.exception;
			if (!step.advanced || context.Rsp <= stackPointer)
				break;
		}
	}
#endif
}

void DX12FreezeWatchdog::CaptureThreadStacks()
{
#if defined(_M_X64)
	const unsigned long processId = GetCurrentProcessId();
	const unsigned int moduleCount = BuildModuleTable();

	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, processId);
	if (snapshot == INVALID_HANDLE_VALUE)
		return;
	const unsigned long selfThreadId = GetCurrentThreadId();
	const unsigned long writerThreadId = DX12DiagLog::WriterThreadId();
	unsigned int stackCount = 0;
	unsigned int seenCount = 0;
	unsigned int skippedCount = 0;
	THREADENTRY32 entry = {};
	entry.dwSize = sizeof(entry);
	if (Thread32First(snapshot, &entry)) {
		do {
			if (entry.th32OwnerProcessID != processId ||
			    entry.th32ThreadID == selfThreadId ||
			    entry.th32ThreadID == writerThreadId)
				continue;
			++seenCount;
			if (stackCount >= kSnapshotMaxThreads) {
				++skippedCount;
				continue;
			}
			HANDLE thread = OpenThread(
				THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME |
					THREAD_GET_CONTEXT,
				FALSE, entry.th32ThreadID);
			if (!thread)
				continue;
			// Suspend exactly once and resume exactly once: the count we
			// added is ours to remove, whatever the thread was doing.
			if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
				CONTEXT context = {};
				context.ContextFlags = CONTEXT_FULL;
				if (GetThreadContext(thread, &context)) {
					SnapshotThreadStack &stack = sSnapshotStacks[stackCount];
					stack.threadId = entry.th32ThreadID;
					UnwindSuspendedThread(context, stack, sSnapshotModules, moduleCount);
					++stackCount;
				}
				ResumeThread(thread);
			}
			CloseHandle(thread);
		} while (Thread32Next(snapshot, &entry));
	}
	CloseHandle(snapshot);

	// Everything is suspended-and-resumed before the first log line: the
	// logger may need threads (the writer, lock holders) that a suspended
	// snapshot would otherwise starve.
	DX12_LOG_FLUSH("DX12ThreadStackSummary",
		"\"captured\":%u,\"seen\":%u,\"skipped\":%u,\"modules\":%u",
		stackCount, seenCount, skippedCount, moduleCount);
	for (unsigned int i = 0; i < stackCount; ++i) {
		const SnapshotThreadStack &stack = sSnapshotStacks[i];
		if (stack.unwindException) {
			DX12_LOG_FLUSH("DX12ThreadStackTruncated",
				"threadId=%lu,frames=%u,exception=0x%08lx",
				stack.threadId, stack.frameCount, stack.unwindException);
		}
		for (unsigned int f = 0; f < stack.frameCount; ++f) {
			const SnapshotFrame &frame = stack.frames[f];
			DX12_LOG_FLUSH("DX12ThreadStack",
				"\"threadId\":%lu,\"frame\":%u,\"address\":\"%p\","
				"\"module\":\"%s\",\"moduleBase\":\"0x%llx\","
				"\"moduleOffset\":\"0x%llx\"",
				stack.threadId, f, frame.address, frame.module,
				frame.moduleBase, frame.moduleOffset);
		}
	}
#endif
}
#endif

bool DX12ModQueuePresentCustomElements(
	ID3D12GraphicsCommandList *commandList, DX12ModIaReplacement *replacement)
{
	if (!commandList || !replacement)
		return false;
	if (replacement->customElementRecords.empty())
		return false;

	DX12MarkStage("overlay_queue_enter");
	ID3D12Device *device = AcquireModDeviceFast(commandList, nullptr);
	if (!device)
		return false;

	std::lock_guard<std::mutex> lock(sPendingPresentOverlayLock);
	sPendingPresentOverlay.Reset();
	sPendingPresentOverlay.records.swap(replacement->customElementRecords);
	sPendingPresentOverlay.device = device; // adopts the reference
	DX12_LOG_FLUSH_DEBUG("DX12PresentDiag",
		"event=overlay_queued records=%zu",
		sPendingPresentOverlay.records.size());
	DX12MarkStage("overlay_queue_leave");
	return true;
}

namespace
{
	std::atomic<UINT64> sCustomShaderCacheGeneration{0};

	std::atomic<bool> sHasRetiredOverlayBindings{false};

	void UpdateCustomShaderGeneration()
	{
		const UINT64 generation = DX12ModGetReloadGenerationFast();
		const bool reload = generation != sCustomShaderCacheGeneration.load(std::memory_order_acquire);
		if (reload || sHasRetiredOverlayBindings.load(std::memory_order_acquire)) {
			const bool pending = Bunny::DX12PresentOverlayChannel::RetireModBindings(reload);
			sHasRetiredOverlayBindings.store(pending, std::memory_order_release);
			sCustomShaderCacheGeneration.store(generation, std::memory_order_release);
		}
	}

	// Moves the queued [Present] elements out of the hand-off slot. Returns
	// false when the mod has nothing waiting, which is the usual case outside a
	// mod that uses [Present] elements.
	bool TakePendingPresentOverlay(
		IDXGISwapChain *chain,
		std::vector<DX12ModIaReplacement::CustomElementRecord> *records,
		ID3D12Device **device)
	{
		std::unique_lock lock(sPendingPresentOverlayLock);
		if (sPendingPresentOverlay.records.empty())
			return false;
		if (sPendingPresentOverlay.records.front().generation != DX12ModGetReloadGenerationFast()) {
			sPendingPresentOverlay.Reset();
			return false;
		}
		ID3D12Device *chainDevice = nullptr;
		if (FAILED(chain->GetDevice(IID_PPV_ARGS(&chainDevice))))
			return false;
		// A second device can present first. Keep these records for their
		// own device so descriptors and allocators stay on the same adapter.
		if (DX12Wrapper::Unwrap(sPendingPresentOverlay.device) != DX12Wrapper::Unwrap(chainDevice)) {
			lock.unlock();
			chainDevice->Release();
			return false;
		}
		records->swap(sPendingPresentOverlay.records);
		auto *recordedDevice = std::exchange(sPendingPresentOverlay.device, nullptr);
		lock.unlock();
		recordedDevice->Release();
		*device = chainDevice;
		return true;
	}

	void TransitionBackBuffer(
		ID3D12GraphicsCommandList *commandList, ID3D12Resource *backBuffer,
		D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
	{
		if (!commandList || !backBuffer)
			return;
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = backBuffer;
		barrier.Transition.StateBefore = before;
		barrier.Transition.StateAfter = after;
		commandList->ResourceBarrier(1, &barrier);
	}
}

// Also runs on idle primary presents after the last mod or HUD is disabled.
void DX12ModRetirePresentResources()
{
	if (sCustomShaderCacheGeneration.load(std::memory_order_acquire) != DX12ModGetReloadGenerationFast() ||
		sHasRetiredOverlayBindings.load(std::memory_order_acquire)) {
		std::unique_lock lock(Bunny::DX12PresentOverlayChannel::ComposeMutex(), std::try_to_lock);
		if (!lock)
			return;
		UpdateCustomShaderGeneration();
		if (sHasRetiredOverlayBindings.load(std::memory_order_acquire))
			return;
	}
	// The same submitted list may read scene-owned textures as well as its index buffer.
	RetireExpiredLoadedResources();
}

namespace {

struct ResolvedGraphicsBufferRead {
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	UINT64 byteOffset = 0;
	UINT64 byteWidth = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_GENERIC_READ;
	bool isUpload = false;
};

bool ResolveGraphicsNamedBufferForRead(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	Bunny::DX12PresentOverlayChannel *channel,
	const std::wstring &rawName,
	ResolvedGraphicsBufferRead &out)
{
	out = {};
	if (!device || rawName.empty() || !_wcsicmp(rawName.c_str(), L"null"))
		return false;
	DX12ComputeBufferSnapshot snap{};
	if (DX12LookupNamedBufferSnapshot(device, commandList, rawName, nullptr, snap) && snap.resource) {
		out.resource = snap.resource;
		out.byteOffset = snap.resourceOffset;
		const UINT64 totalW = snap.resource->GetDesc().Width;
		out.byteWidth = snap.byteWidth ? snap.byteWidth : (totalW > snap.resourceOffset ? totalW - snap.resourceOffset : 0);
		out.format = snap.format;
		out.state = (snap.immutableUpload || snap.immutableCpuBytes) ? D3D12_RESOURCE_STATE_GENERIC_READ : snap.readState;
		out.isUpload = snap.immutableUpload;
	} else if (const auto loaded = EnsureLoadedResourceForPreSkin(device, rawName)) {
		if (loaded->uavResource && loaded->uavByteWidth) {
			out.resource = loaded->uavResource;
			out.byteWidth = loaded->uavByteWidth;
			out.format = loaded->uavFormat != DXGI_FORMAT_UNKNOWN ? loaded->uavFormat : loaded->format;
			out.state = loaded->uavState != D3D12_RESOURCE_STATE_COPY_DEST ?
				loaded->uavState : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		} else if (loaded->srvResource && loaded->srvByteWidth) {
			out.resource = loaded->srvResource;
			out.byteWidth = loaded->srvByteWidth;
			out.format = loaded->format;
			out.state = D3D12_RESOURCE_STATE_GENERIC_READ;
		} else if (loaded->resource && loaded->byteWidth) {
			out.resource = loaded->resource;
			out.byteWidth = loaded->byteWidth;
			out.format = loaded->format;
			out.state = D3D12_RESOURCE_STATE_GENERIC_READ;
		}
	}
	if (!out.resource && channel) {
		const auto &input = channel->ResolveInputBuffer(rawName);
		if (input.resource) {
			out.resource = input.resource;
			out.byteWidth = input.resource->GetDesc().Width;
			out.format = input.index.Format;
			out.state = D3D12_RESOURCE_STATE_GENERIC_READ;
		}
	}
	if (!out.resource || !out.byteWidth)
		return false;
	D3D12_HEAP_PROPERTIES hp{};
	if (SUCCEEDED(out.resource->GetHeapProperties(&hp, nullptr)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD)
		out.isUpload = true;
	return true;
}

bool IsTypedBufferFormatCompatibleWithReturnType(DXGI_FORMAT fmt, uint8_t returnType)
{
	if (fmt == DXGI_FORMAT_UNKNOWN || migoto::DxgiFormatSize(fmt) == 0)
		return false;
	switch (fmt) {
	case DXGI_FORMAT_R32G32B32A32_TYPELESS:
	case DXGI_FORMAT_R32G32B32_TYPELESS:
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
	case DXGI_FORMAT_R32G32_TYPELESS:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R16G16_TYPELESS:
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_R8G8_TYPELESS:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R8_TYPELESS:
		return false;
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32_UINT:
	case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R10G10B10A2_UINT:
	case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R16G16_UINT:
	case DXGI_FORMAT_R32_UINT:
	case DXGI_FORMAT_R8G8_UINT:
	case DXGI_FORMAT_R16_UINT:
	case DXGI_FORMAT_R8_UINT:
		return returnType == D3D_RETURN_TYPE_UINT;
	case DXGI_FORMAT_R32G32B32A32_SINT:
	case DXGI_FORMAT_R32G32B32_SINT:
	case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R32G32_SINT:
	case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R32_SINT:
	case DXGI_FORMAT_R8G8_SINT:
	case DXGI_FORMAT_R16_SINT:
	case DXGI_FORMAT_R8_SINT:
		return returnType == D3D_RETURN_TYPE_SINT;
	default:
		return returnType != D3D_RETURN_TYPE_UINT && returnType != D3D_RETURN_TYPE_SINT;
	}
}

D3D12_SHADER_RESOURCE_VIEW_DESC MakeGraphicsBufferSrvDesc(
	const Bunny::DX12CustomShaderPipelineCache::ReflectedBufferSrvSlot &reflected,
	DXGI_FORMAT resourceFormat,
	UINT64 byteOffset,
	UINT64 byteWidth,
	bool isNull)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	if (reflected.kind == 3) { // Raw ByteAddressBuffer
		desc.Format = DXGI_FORMAT_R32_TYPELESS;
		desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		if (!isNull) {
			desc.Buffer.FirstElement = byteOffset / 4u;
			desc.Buffer.NumElements = static_cast<UINT>((std::min)(byteWidth / 4u, UINT64{UINT_MAX}));
		}
	} else if (reflected.kind == 2) { // StructuredBuffer<T>
		const UINT stride = reflected.stride ? reflected.stride : 4u;
		desc.Format = DXGI_FORMAT_UNKNOWN;
		desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
		desc.Buffer.StructureByteStride = stride;
		if (!isNull && stride > 0) {
			desc.Buffer.FirstElement = byteOffset / stride;
			desc.Buffer.NumElements = static_cast<UINT>((std::min)(byteWidth / stride, UINT64{UINT_MAX}));
		}
	} else { // Typed Buffer<T>
		const DXGI_FORMAT fmt = (!isNull && IsTypedBufferFormatCompatibleWithReturnType(resourceFormat, reflected.returnType)) ?
			resourceFormat :
			Bunny::DX12CustomShaderPipelineCache::FallbackTypedBufferFormat(reflected.returnType, reflected.numComponents);
		const UINT elemSize = (std::max)(1u, migoto::DxgiFormatSize(fmt));
		desc.Format = fmt;
		desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
		if (!isNull) {
			desc.Buffer.FirstElement = byteOffset / elemSize;
			desc.Buffer.NumElements = static_cast<UINT>((std::min)(byteWidth / elemSize, UINT64{UINT_MAX}));
		}
	}
	return desc;
}

void WriteGraphicsBufferSrvs(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	Bunny::DX12PresentOverlayChannel *channel,
	D3D12_CPU_DESCRIPTOR_HANDLE tableBaseCpu,
	UINT descriptorIncrement,
	const std::vector<Bunny::DX12CustomShaderPipelineCache::ReflectedBufferSrvSlot> &reflectedSlots,
	const std::vector<std::pair<UINT, std::wstring>> &boundBufferSrvs,
	const std::vector<ID3D12Resource *> &activeUavOutputs,
	bool allowTransitions,
	std::vector<D3D12_RESOURCE_BARRIER> &enterBarriers,
	std::vector<D3D12_RESOURCE_BARRIER> &exitBarriers,
	const std::function<void(ID3D12Resource *)> &retainResource)
{
	if (reflectedSlots.empty())
		return;
	constexpr UINT kMaxSlots = Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount;
	// 1. Initialize every shader-declared buffer SRV register with a matching null BUFFER SRV
	//    so unbound buffer registers never retain a default TEXTURE2D descriptor.
	for (const auto &refSlot : reflectedSlots) {
		if (refSlot.slot >= kMaxSlots)
			continue;
		const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeGraphicsBufferSrvDesc(
			refSlot, DXGI_FORMAT_UNKNOWN, 0, 0, true);
		D3D12_CPU_DESCRIPTOR_HANDLE dst{ tableBaseCpu.ptr + SIZE_T(refSlot.slot) * descriptorIncrement };
		device->CreateShaderResourceView(nullptr, &nullSrv, dst);
	}
	if (boundBufferSrvs.empty())
		return;

	constexpr D3D12_RESOURCE_STATES kSrvRead =
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	std::vector<ID3D12Resource *> transitioned;
	for (const auto &[slot, name] : boundBufferSrvs) {
		if (slot >= kMaxSlots || name.empty())
			continue;
		const auto refIt = std::find_if(reflectedSlots.begin(), reflectedSlots.end(),
			[slot](const auto &e) { return e.slot == slot; });
		if (refIt == reflectedSlots.end())
			continue;
		ResolvedGraphicsBufferRead resolved{};
		if (!ResolveGraphicsNamedBufferForRead(device, commandList, channel, name, resolved))
			continue;
		const D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = MakeGraphicsBufferSrvDesc(
			*refIt, resolved.format, resolved.byteOffset, resolved.byteWidth, false);
		if (srvDesc.Buffer.NumElements == 0)
			continue;
		D3D12_CPU_DESCRIPTOR_HANDLE dst{ tableBaseCpu.ptr + SIZE_T(slot) * descriptorIncrement };
		device->CreateShaderResourceView(resolved.resource.Get(), &srvDesc, dst);
		if (retainResource)
			retainResource(resolved.resource.Get());

		if (allowTransitions && !resolved.isUpload && resolved.state != D3D12_RESOURCE_STATE_COMMON &&
			(resolved.state & kSrvRead) != kSrvRead) {
			ID3D12Resource *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resolved.resource.Get());
			const bool alsoBoundAsUav = std::any_of(activeUavOutputs.begin(), activeUavOutputs.end(),
				[rawRes](ID3D12Resource *u) { return DX12WrapperRuntimeUtils::UnwrapResource(u) == rawRes; });
			if (rawRes && !alsoBoundAsUav &&
				std::find(transitioned.begin(), transitioned.end(), rawRes) == transitioned.end()) {
				transitioned.push_back(rawRes);
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { rawRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, resolved.state, kSrvRead };
				enterBarriers.push_back(b);
				std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
				exitBarriers.push_back(b);
			}
		}
	}
}

} // namespace

// Replays the queued [Present] custom elements into an already-open list. The
// caller owns the back-buffer barrier, the descriptor-heap state and the
// submission, so every overlay source in a frame shares one list.
bool DX12ModRecordPresentOverlay(
	ID3D12GraphicsCommandList *commandList, Bunny::DX12PresentOverlayChannel &channel,
	ID3D12Device *device,
	D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv,
	DXGI_FORMAT backBufferFormat,
	UINT backBufferWidth,
	UINT backBufferHeight,
	const std::vector<DX12ModIaReplacement::CustomElementRecord> &records,
	std::vector<const Bunny::PresetCommand *> &submittedSignals,
	const std::function<UINT()> &recordInlineOverlay = {})
{
	if (!commandList || !device || !backBufferRtv.ptr)
		return false;

	const bool hasCustomElements = std::ranges::any_of(records,
		[](const auto &record) { return !record.drawOverlayHere; });
	Bunny::DX12CustomShaderTableHeap *tableHeap = nullptr;
	Bunny::DX12IniParamsTexture *iniParamsTexture = nullptr;
	ID3D12RootSignature *rootSignature = nullptr;
	const UINT slotIndex = channel.RecordingSlot();
	if (hasCustomElements) {
		tableHeap = Bunny::DX12CustomShaderTableHeap::ForDevice(device);
		iniParamsTexture = Bunny::DX12IniParamsTexture::ForDevice(device);
		rootSignature = Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device);
		if (!tableHeap || !iniParamsTexture || !rootSignature)
			return false;
		if (!tableHeap->BeginPresent(slotIndex))
			return false;
		iniParamsTexture->BeginPresent(slotIndex);
	}

	bool anyDrawn = false;
	UINT previousVertexSlots = 0;
	for (const DX12ModIaReplacement::CustomElementRecord &record : records) {
		if (record.drawOverlayHere) {
			if (recordInlineOverlay && recordInlineOverlay() != 0)
				anyDrawn = true;
			continue;
		}
		const Bunny::DX12CustomShaderElementSpec &spec = record.spec;
		const bool hasStreamOutput = (record.streamOutputOverride && record.streamOutputOverride->Any()) ||
			spec.HasStreamOutputConfig();
		const bool hasDepthOutput = record.outputOverride && record.outputOverride->hasDepth &&
			record.outputOverride->dsv.ptr != 0;
		const bool hasPs = spec.hasStage[4] && _wcsicmp(spec.stageFiles[4].c_str(), L"null") != 0;
		if (!spec.hasStage[0] || !_wcsicmp(spec.stageFiles[0].c_str(), L"null") ||
			(!hasPs && !hasStreamOutput && !hasDepthOutput)) {
			DX12_LOG("DX12CustomShaderDiag",
				"event=replay_skip reason=invalid_spec");
			continue;
		}
		D3D12_INDEX_BUFFER_VIEW indexView{};
		const UINT vertices = channel.BindVertexBuffers(commandList, record.vertexBuffers, previousVertexSlots);
		UINT count = record.drawCount;
		UINT availableIndices = 0;
		if (!record.indexResource.empty()) {
			indexView = channel.ResolveInputBuffer(record.indexResource).index;
			availableIndices = migoto::IndexCount(indexView.SizeInBytes, 0, indexView.Format);
			if (record.autoCount)
				count = availableIndices;
			if (!indexView.BufferLocation || (record.indirectResource.empty() &&
				(!count || record.drawStart > availableIndices || count > availableIndices - record.drawStart)))
				continue;
		} else if (record.autoCount) {
			count = vertices;
			if (!count)
				continue;
		}
		Bunny::DX12PresentOverlayChannel::IndirectDraw indirect;
		if (!record.indirectResource.empty() && !channel.PrepareIndirectDraw(record.indirectResource,
			record.indirectOffset, indexView.BufferLocation != 0, availableIndices, !record.presetCommands.empty(), indirect))
			continue;
		// Compute target RT/DSV formats for PSO creation.
		UINT numRenderTargets = hasPs ? 1u : 0u;
		std::array<DXGI_FORMAT, 8> rtvFormats{};
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> rtvHandles{};
		if (hasPs) {
			rtvFormats[0] = backBufferFormat;
			rtvHandles[0] = backBufferRtv;
		}
		DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
		D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle{};
		if (record.outputOverride && record.outputOverride->Any()) {
			const auto &ov = *record.outputOverride;
			if (ov.rtMask != 0) {
				numRenderTargets = 0;
				for (UINT s = 0; s < 8; ++s) {
					if (ov.rtMask & (1u << s)) {
						rtvHandles[s] = ov.rts[s];
						rtvFormats[s] = ov.rts[s].ptr ? ov.rtFormats[s] : DXGI_FORMAT_UNKNOWN;
					}
					if (rtvHandles[s].ptr)
						numRenderTargets = s + 1;
				}
				const D3D12_CPU_DESCRIPTOR_HANDLE nullRtv = tableHeap->NullRtvHandle();
				for (UINT s = 0; s < numRenderTargets; ++s) {
					if (!rtvHandles[s].ptr) {
						rtvHandles[s] = nullRtv;
						rtvFormats[s] = DXGI_FORMAT_UNKNOWN;
					}
				}
			}
			if (ov.hasDepth) {
				dsvHandle = ov.dsv;
				dsvFormat = ov.dsv.ptr ? ov.dsvFormat : DXGI_FORMAT_UNKNOWN;
			}
		}

		const UINT64 presentReloadGen = DX12ModGetReloadGenerationFast();
		bool usePresentBakeCache = spec.cacheOnIniParams && !indirect.signature &&
			((record.outputOverride && record.outputOverride->Any()) ||
			 (record.streamOutputOverride && record.streamOutputOverride->Any()));
		uint64_t presentBakeWorkSig = 0;
		std::vector<DX12BakeCacheResourceSlot> presentBakeSlots;
		if (usePresentBakeCache) {
			bool hasPersistentTarget = false;
			if (record.outputOverride && record.outputOverride->Any()) {
				const auto &ov = *record.outputOverride;
				for (UINT s = 0; s < 8; ++s) {
					if (!(ov.rtMask & (1u << s)) || !ov.rtResources[s])
						continue;
					if (ov.rtRestoreStates[s] == D3D12_RESOURCE_STATE_PRESENT) {
						usePresentBakeCache = false;
						break;
					}
					hasPersistentTarget = true;
					presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
						static_cast<uint16_t>(0x1000u | s), true, ov.rtResources[s].Get(), static_cast<uint64_t>(ov.rtFormats[s])
					});
				}
				if (usePresentBakeCache && ov.hasDepth && ov.dsvResource) {
					hasPersistentTarget = true;
					presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
						0x1008u, true, ov.dsvResource.Get(), static_cast<uint64_t>(ov.dsvFormat)
					});
				}
			}
			if (usePresentBakeCache && record.streamOutputOverride && record.streamOutputOverride->Any()) {
				const auto &so = *record.streamOutputOverride;
				for (UINT s = 0; s < D3D12_SO_BUFFER_SLOT_COUNT; ++s) {
					if ((so.slotMask & (1u << s)) && so.resources[s]) {
						hasPersistentTarget = true;
						presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
							static_cast<uint16_t>(0x1100u | s), true, so.resources[s].Get(), so.views[s].SizeInBytes
						});
					}
				}
			}
			if (!hasPersistentTarget)
				usePresentBakeCache = false;
			if (usePresentBakeCache) {
				for (const auto &[slot, name] : record.uavSlots) {
					if (slot >= 8 || name.empty())
						continue;
					const auto loaded = EnsureLoadedResourceForPreSkin(device, name);
					if (loaded && EnsureResourceUavLocked(device, commandList, loaded.Get(), loaded->stride, 0, true,
							nullptr, loaded->format, loaded->allowRawBuffer) && loaded->uavResource) {
						presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
							static_cast<uint16_t>(0x2000u | slot), true, loaded->uavResource, loaded->uavByteWidth
						});
					}
				}
				for (const auto &[slot, view] : record.textureSlots) {
					if (view && view->resource) {
						presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
							static_cast<uint16_t>(0x3000u | (slot & 0x0FFFu)), false, view->resource.Get(),
							static_cast<uint64_t>(view->desc.Format)
						});
					}
				}
				for (const auto &[slot, name] : record.bufferSrvSlots) {
					ResolvedGraphicsBufferRead resBuf{};
					if (ResolveGraphicsNamedBufferForRead(device, commandList, &channel, name, resBuf)) {
						presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
							static_cast<uint16_t>(0x3800u | (slot & 0x07FFu)), false, resBuf.resource.Get(),
							(resBuf.byteOffset << 32) ^ resBuf.byteWidth
						});
					}
				}
				for (const auto &[slot, name] : record.cbvSlots) {
					ResolvedGraphicsBufferRead resBuf{};
					if (ResolveGraphicsNamedBufferForRead(device, commandList, &channel, name, resBuf)) {
						presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
							static_cast<uint16_t>(0x4000u | (slot & 0x0FFFu)), false, resBuf.resource.Get(),
							(resBuf.byteOffset << 32) ^ resBuf.byteWidth
						});
					}
				}
				for (const auto &[slot, name] : record.vertexBuffers) {
					ResolvedGraphicsBufferRead resBuf{};
					if (ResolveGraphicsNamedBufferForRead(device, commandList, &channel, name, resBuf)) {
						presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
							static_cast<uint16_t>(0x5000u | (slot & 0x0FFFu)), false, resBuf.resource.Get(),
							(resBuf.byteOffset << 32) ^ resBuf.byteWidth
						});
					}
				}
				if (!record.indexResource.empty()) {
					ResolvedGraphicsBufferRead resBuf{};
					if (ResolveGraphicsNamedBufferForRead(device, commandList, &channel, record.indexResource, resBuf)) {
						presentBakeSlots.push_back(DX12BakeCacheResourceSlot{
							0x5FFFu, false, resBuf.resource.Get(), (resBuf.byteOffset << 32) ^ resBuf.byteWidth
						});
					}
				}
				auto mixBake = [](uint64_t &h, uint64_t v) {
					h ^= v;
					h *= 1099511628211ull;
				};
				presentBakeWorkSig = 14695981039346656037ull;
				mixBake(presentBakeWorkSig, count);
				mixBake(presentBakeWorkSig, record.drawInstanceCount);
				mixBake(presentBakeWorkSig, record.drawStart);
				mixBake(presentBakeWorkSig, static_cast<uint64_t>(record.baseVertex));
				mixBake(presentBakeWorkSig, record.drawFirstInstance);
				mixBake(presentBakeWorkSig, indexView.BufferLocation ? 1ull : 0ull);
				mixBake(presentBakeWorkSig, numRenderTargets);
				mixBake(presentBakeWorkSig, spec.blendFactorMask);
				mixBake(presentBakeWorkSig, spec.stencilRef.value_or(0u));
				if (spec.blendFactorMask) {
					for (float bf : spec.blendFactor) {
						uint32_t bits = 0;
						std::memcpy(&bits, &bf, sizeof(bits));
						mixBake(presentBakeWorkSig, bits);
					}
				}
				if (DX12MatchIniParamsBakeCache(device, presentReloadGen, spec.section, presentBakeWorkSig,
						spec.cacheIniParamRanges, record.iniParams.data(), record.iniParams.size(), presentBakeSlots)) {
					DX12_PROF_COUNT("PresentOverlayBakeCacheHit");
					continue;
				}
			}
		}

		// Per-element table region + ini-params upload region (shared ordinal).
		UINT elementIndex = 0;
		if (!tableHeap->AcquireElementRegion(&elementIndex)) {
			DX12_LOG("DX12CustomShaderDiag",
				"event=replay_skip reason=element_capacity_exceeded section=%S",
				spec.section.c_str());
			break;
		}
		const auto pipeline =
			Bunny::DX12CustomShaderPipelineCache::EnsurePipelineEx(
				device, spec, numRenderTargets, rtvFormats, dsvFormat, hasStreamOutput);
		if (!pipeline.state) {
			DX12_LOG_FLUSH("DX12CustomShaderDiag",
				"event=replay_skip reason=pipeline_unavailable section=%S format=%d",
				spec.section.c_str(), static_cast<int>(rtvFormats[0]));
			continue;
		}

		const int registerIndex = spec.iniParamsRegister;
		const bool hasParams = registerIndex >= 0 &&
			static_cast<size_t>(registerIndex) < pipeline.floatTextures1D.size() &&
			pipeline.floatTextures1D.test(registerIndex);
		if (hasParams && !iniParamsTexture->UpdateAndUpload(
			    commandList, slotIndex,
			    elementIndex, record.iniParams.data(),
			    static_cast<UINT>(record.iniParams.size() / 4u))) {
			DX12_LOG("DX12CustomShaderDiag",
				"event=replay_skip reason=ini_params_upload_failed section=%S",
				spec.section.c_str());
			continue;
		}

		ID3D12DescriptorHeap *boundHeap = tableHeap->Heap();
		D3D12_GPU_DESCRIPTOR_HANDLE boundTableGpu{};
		ID3D12RootSignature *activeRoot = pipeline.rootSignature ? pipeline.rootSignature : rootSignature;
		std::vector<D3D12_RESOURCE_BARRIER> enterBarriers, exitBarriers;
		std::vector<ID3D12Resource *> presentUavWritten;

		const bool inFixedHeap =
			elementIndex < Bunny::DX12CustomShaderRegisters::kMaxCustomElementsPerFrame;
		const bool useDynamicHeap = !inFixedHeap ||
			!pipeline.bufferSrvs.empty() ||
			(pipeline.rootLayout.extended &&
			 pipeline.rootLayout.totalDescriptors > Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount);
		if (useDynamicHeap) {
			D3D12_CPU_DESCRIPTOR_HANDLE extCpu{};
			D3D12_GPU_DESCRIPTOR_HANDLE extGpu{};
			UINT extInc = 0;
			ID3D12DescriptorHeap *extHeap = nullptr;
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> retainedExtHeap;
			const UINT totalDescs = (std::max)(
				pipeline.rootLayout.totalDescriptors,
				Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount);
			if (!DX12AllocateInheritedComputeTable(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
					totalDescs, extCpu, extGpu, extInc, extHeap, &retainedExtHeap))
				continue;
			channel.RetainObject(retainedExtHeap.Get());
			tableHeap->FillTableAt(extCpu, pipeline.floatTextures1D, registerIndex,
				hasParams ? iniParamsTexture->SrvCpuHandle() : D3D12_CPU_DESCRIPTOR_HANDLE{});
			for (const auto &[slot, view] : record.textureSlots) {
				if (!view || view->device != device || slot >= Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount)
					continue;
				D3D12_CPU_DESCRIPTOR_HANDLE dst{ extCpu.ptr + SIZE_T(slot) * extInc };
				device->CopyDescriptorsSimple(1, dst, view->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				if (view->resource)
					channel.RetainTexture(view->resource.Get());
			}
			if (pipeline.rootLayout.hasCbv) {
				for (UINT s = 0; s < 14; ++s) {
					D3D12_CPU_DESCRIPTOR_HANDLE dst{ extCpu.ptr + SIZE_T(pipeline.rootLayout.cbvBaseOffset + s) * extInc };
					device->CreateConstantBufferView(nullptr, dst);
				}
				for (const auto &[slot, name] : record.cbvSlots) {
					if (slot >= 14 || name.empty())
						continue;
					Microsoft::WRL::ComPtr<ID3D12Resource> srcRes;
					std::shared_ptr<const std::vector<unsigned char>> cpuBytes;
					D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_GENERIC_READ;
					{
						DX12ComputeBufferSnapshot snap{};
						if (DX12LookupNamedBufferSnapshot(device, commandList, name, nullptr, snap) && snap.resource) {
							srcRes = snap.resource;
							cpuBytes = snap.immutableCpuBytes;
							srcState = snap.readState;
						}
					}
					if (!srcRes) {
						const std::wstring resolvedName = gResourceAliases.HasAny() ? gResourceAliases.Resolve(name) : name;
						AcquireSRWLockShared(&gModLock);
						auto found = gLoadedResources.find(resolvedName);
						if (found == gLoadedResources.end()) {
							found = std::find_if(gLoadedResources.begin(), gLoadedResources.end(),
								[&](const auto &item) { return !_wcsicmp(item.first.c_str(), resolvedName.c_str()); });
						}
						if (found != gLoadedResources.end() && found->second.uavResource && found->second.uavByteWidth) {
							srcRes = found->second.uavResource;
							srcState = found->second.uavState != D3D12_RESOURCE_STATE_COPY_DEST ?
								found->second.uavState : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
						}
						ReleaseSRWLockShared(&gModLock);
					}
					if (!srcRes) {
						const auto &input = channel.ResolveInputBuffer(name);
						srcRes = input.resource;
						cpuBytes = input.immutableCpuBytes;
					}
					if (!srcRes)
						continue;
					const UINT64 rawSize = srcRes->GetDesc().Width;
					const UINT alignedSize = static_cast<UINT>((std::min)(UINT64{65536},
						((rawSize + 255u) & ~UINT64{255})));
					if (alignedSize == 0)
						continue;
					Microsoft::WRL::ComPtr<ID3D12Resource> cbvRes = srcRes;
					const bool needsStage = rawSize < alignedSize ||
						(srcState != D3D12_RESOURCE_STATE_GENERIC_READ &&
						 srcState != D3D12_RESOURCE_STATE_COMMON &&
						 (srcState & D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) == 0);
					if (needsStage) {
						const UINT64 copyBytes = (std::min)(rawSize, UINT64{alignedSize});
						D3D12_RESOURCE_DESC stageDesc{};
						stageDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
						stageDesc.Width = alignedSize;
						stageDesc.Height = 1;
						stageDesc.DepthOrArraySize = 1;
						stageDesc.MipLevels = 1;
						stageDesc.SampleDesc.Count = 1;
						stageDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
						D3D12_HEAP_PROPERTIES srcHeap{};
						const bool srcIsUpload = SUCCEEDED(srcRes->GetHeapProperties(&srcHeap, nullptr)) &&
							srcHeap.Type == D3D12_HEAP_TYPE_UPLOAD;
						if ((cpuBytes && !cpuBytes->empty()) || srcIsUpload) {
							D3D12_HEAP_PROPERTIES upHeap{};
							upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
							Microsoft::WRL::ComPtr<ID3D12Resource> staged;
							if (FAILED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &stageDesc,
									D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staged))) || !staged)
								continue;
							void *dstPtr = nullptr;
							if (FAILED(staged->Map(0, nullptr, &dstPtr)) || !dstPtr)
								continue;
							std::memset(dstPtr, 0, alignedSize);
							if (cpuBytes && !cpuBytes->empty()) {
								std::memcpy(dstPtr, cpuBytes->data(),
									(std::min)(static_cast<size_t>(copyBytes), cpuBytes->size()));
							} else {
								void *srcPtr = nullptr;
								const D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(copyBytes) };
								if (SUCCEEDED(srcRes->Map(0, &readRange, &srcPtr)) && srcPtr) {
									std::memcpy(dstPtr, srcPtr, static_cast<size_t>(copyBytes));
									const D3D12_RANGE noWrite{ 0, 0 };
									srcRes->Unmap(0, &noWrite);
								}
							}
							staged->Unmap(0, nullptr);
							cbvRes = std::move(staged);
						} else {
							D3D12_HEAP_PROPERTIES defHeap{};
							defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
							Microsoft::WRL::ComPtr<ID3D12Resource> staged;
							if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &stageDesc,
									D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&staged))) || !staged)
								continue;
							const bool needSrcBarrier = (srcState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0 &&
								srcState != D3D12_RESOURCE_STATE_COMMON;
							if (needSrcBarrier) {
								D3D12_RESOURCE_BARRIER sb{};
								sb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
								sb.Transition = { srcRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
									srcState, D3D12_RESOURCE_STATE_COPY_SOURCE };
								commandList->ResourceBarrier(1, &sb);
							}
							commandList->CopyBufferRegion(staged.Get(), 0, srcRes.Get(), 0, copyBytes);
							D3D12_RESOURCE_BARRIER postBarriers[2]{};
							UINT postCount = 0;
							postBarriers[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
							postBarriers[postCount].Transition = { staged.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
								D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
							++postCount;
							if (needSrcBarrier) {
								postBarriers[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
								postBarriers[postCount].Transition = { srcRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
									D3D12_RESOURCE_STATE_COPY_SOURCE, srcState };
								++postCount;
							}
							commandList->ResourceBarrier(postCount, postBarriers);
							channel.RetainTexture(srcRes.Get());
							cbvRes = std::move(staged);
						}
					}
					D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{ cbvRes->GetGPUVirtualAddress(), alignedSize };
					D3D12_CPU_DESCRIPTOR_HANDLE dst{ extCpu.ptr + SIZE_T(pipeline.rootLayout.cbvBaseOffset + slot) * extInc };
					device->CreateConstantBufferView(&cbv, dst);
					channel.RetainTexture(cbvRes.Get());
				}
			}
			if (pipeline.rootLayout.hasUav) {
				D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
				nullUav.Format = DXGI_FORMAT_R32_TYPELESS;
				nullUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				nullUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
				for (UINT s = 0; s < 8; ++s) {
					D3D12_CPU_DESCRIPTOR_HANDLE dst{ extCpu.ptr + SIZE_T(pipeline.rootLayout.uavBaseOffset + s) * extInc };
					device->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, dst);
				}
				for (const auto &[slot, name] : record.uavSlots) {
					if (slot >= 8 || name.empty())
						continue;
					const auto loaded = EnsureLoadedResourceForPreSkin(device, name);
					if (!loaded)
						continue;
					if (EnsureResourceUavLocked(device, commandList, loaded.Get(), loaded->stride, 0, true,
							nullptr, loaded->format, loaded->allowRawBuffer) && loaded->uavResource && loaded->uavCpu.ptr) {
						D3D12_CPU_DESCRIPTOR_HANDLE dst{ extCpu.ptr + SIZE_T(pipeline.rootLayout.uavBaseOffset + slot) * extInc };
						device->CopyDescriptorsSimple(1, dst, loaded->uavCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
						channel.RetainTexture(loaded->uavResource);
						presentUavWritten.push_back(loaded->uavResource);
					}
				}
			}
			WriteGraphicsBufferSrvs(
				device, commandList, &channel, extCpu, extInc,
				pipeline.bufferSrvs, record.bufferSrvSlots, presentUavWritten, true,
				enterBarriers, exitBarriers,
				[&](ID3D12Resource *res) {
					if (res)
						channel.RetainTexture(res);
				});
			for (const auto &extra : pipeline.rootLayout.extraRanges) {
				for (UINT i = 0; i < extra.count; ++i) {
					D3D12_CPU_DESCRIPTOR_HANDLE dst{ extCpu.ptr + SIZE_T(extra.tableOffset + i) * extInc };
					if (extra.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
						device->CreateConstantBufferView(nullptr, dst);
					} else if (extra.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
						D3D12_UNORDERED_ACCESS_VIEW_DESC nu{};
						nu.Format = DXGI_FORMAT_R32_TYPELESS;
						nu.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
						nu.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
						device->CreateUnorderedAccessView(nullptr, nullptr, &nu, dst);
					} else {
						D3D12_SHADER_RESOURCE_VIEW_DESC ns{};
						ns.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
						ns.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
						ns.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
						ns.Texture2D.MipLevels = 1;
						device->CreateShaderResourceView(nullptr, &ns, dst);
					}
				}
			}
			boundHeap = extHeap;
			boundTableGpu = extGpu;
		} else {
			tableHeap->FillDefault(pipeline.floatTextures1D, registerIndex,
				hasParams ? iniParamsTexture->SrvCpuHandle() : D3D12_CPU_DESCRIPTOR_HANDLE{});
			for (const auto &[slot, view] : record.textureSlots) {
				if (!view || view->device != device)
					continue;
				tableHeap->CopySrv(slot, view->cpu);
				if (view->resource)
					channel.RetainTexture(view->resource.Get());
			}
			boundHeap = tableHeap->Heap();
			boundTableGpu = tableHeap->GpuStart();
		}

		// Transition custom RT/DSV/SO/GPU-indirect resources as needed.
		if (record.outputOverride && record.outputOverride->Any()) {
			const auto &ov = *record.outputOverride;
			for (UINT s = 0; s < 8; ++s) {
				if ((ov.rtMask & (1u << s)) && ov.rtResources[s]) {
					channel.RetainTexture(ov.rtResources[s].Get());
					if (ov.rtRestoreStates[s] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { ov.rtResources[s].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
							ov.rtRestoreStates[s], D3D12_RESOURCE_STATE_RENDER_TARGET };
						enterBarriers.push_back(b);
						std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
						exitBarriers.push_back(b);
					}
				}
			}
			if (ov.hasDepth && ov.dsvResource) {
				channel.RetainTexture(ov.dsvResource.Get());
				if (ov.dsvRestoreState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
					D3D12_RESOURCE_BARRIER b{};
					b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					b.Transition = { ov.dsvResource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						ov.dsvRestoreState, D3D12_RESOURCE_STATE_DEPTH_WRITE };
					enterBarriers.push_back(b);
					std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
					exitBarriers.push_back(b);
				}
			}
		}
		if (record.streamOutputOverride && record.streamOutputOverride->Any()) {
			const auto &ov = *record.streamOutputOverride;
			for (UINT s = 0; s < D3D12_SO_BUFFER_SLOT_COUNT; ++s) {
				if (!(ov.slotMask & (1u << s)) || !ov.resources[s])
					continue;
				channel.RetainTexture(ov.resources[s].Get());
				if (ov.counterResources[s])
					channel.RetainTexture(ov.counterResources[s].Get());
				if (ov.restoreStates[s] != D3D12_RESOURCE_STATE_STREAM_OUT) {
					D3D12_RESOURCE_BARRIER b{};
					b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					b.Transition = { ov.resources[s].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						ov.restoreStates[s], D3D12_RESOURCE_STATE_STREAM_OUT };
					enterBarriers.push_back(b);
					std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
					exitBarriers.push_back(b);
				}
			}
		}
		if (indirect.signature && indirect.needsStateTransition && indirect.arguments) {
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { DX12WrapperRuntimeUtils::UnwrapResource(indirect.arguments),
				D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, indirect.gpuRestoreState,
				D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT };
			enterBarriers.push_back(b);
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			exitBarriers.push_back(b);
		}
		if (!enterBarriers.empty())
			commandList->ResourceBarrier(static_cast<UINT>(enterBarriers.size()), enterBarriers.data());

		ID3D12DescriptorHeap *heaps[1] = { boundHeap };
		commandList->SetDescriptorHeaps(1, heaps);
		commandList->SetGraphicsRootSignature(activeRoot);
		commandList->SetGraphicsRootDescriptorTable(0, boundTableGpu);
		commandList->SetPipelineState(pipeline.state);
		constexpr float kDefaultBlendFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		commandList->OMSetBlendFactor(spec.blendFactorMask ? spec.blendFactor.data() : kDefaultBlendFactor);
		commandList->OMSetStencilRef(spec.stencilRef.value_or(0u));
		const D3D12_PRIMITIVE_TOPOLOGY topology =
			Bunny::DX12CustomShaderPipelineAssembler::TopologyForBind(
				spec.topology, spec.patchControlPoints);
		commandList->IASetPrimitiveTopology(topology);
		if (numRenderTargets > 0 || dsvHandle.ptr)
			commandList->OMSetRenderTargets(numRenderTargets, numRenderTargets ? rtvHandles.data() : nullptr,
				FALSE, dsvHandle.ptr ? &dsvHandle : nullptr);
		else
			commandList->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		if (record.streamOutputOverride && record.streamOutputOverride->Any())
			commandList->SOSetTargets(0, D3D12_SO_BUFFER_SLOT_COUNT, record.streamOutputOverride->views.data());
		D3D12_VIEWPORT viewport = {};
		UINT vpW = backBufferWidth, vpH = backBufferHeight;
		if (record.outputOverride) {
			ID3D12Resource *vpRes = nullptr;
			for (UINT s = 0; s < 8; ++s) {
				if (record.outputOverride->rtResources[s]) {
					vpRes = record.outputOverride->rtResources[s].Get();
					break;
				}
			}
			if (!vpRes && record.outputOverride->dsvResource)
				vpRes = record.outputOverride->dsvResource.Get();
			if (vpRes) {
				const auto d = vpRes->GetDesc();
				vpW = static_cast<UINT>(d.Width);
				vpH = d.Height;
			}
		}
		viewport.Width = static_cast<float>(vpW);
		viewport.Height = static_cast<float>(vpH);
		viewport.MaxDepth = 1.0f;
		commandList->RSSetViewports(1, &viewport);
		D3D12_RECT scissor = {};
		scissor.right = static_cast<LONG>(vpW);
		scissor.bottom = static_cast<LONG>(vpH);
		commandList->RSSetScissorRects(1, &scissor);
		if (indexView.BufferLocation)
			commandList->IASetIndexBuffer(&indexView);
		if (indirect.signature) {
			DX12InternalReplayScope replay;
			auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
			native->ExecuteIndirect(DX12WrapperRuntimeUtils::UnwrapCommandSignature(indirect.signature), 1,
				DX12WrapperRuntimeUtils::UnwrapResource(indirect.arguments), indirect.argumentOffset, nullptr, 0);
		} else if (indexView.BufferLocation) {
			commandList->DrawIndexedInstanced(count, record.drawInstanceCount, record.drawStart, record.baseVertex, record.drawFirstInstance);
		} else {
			commandList->DrawInstanced(count, record.drawInstanceCount, record.drawStart, record.drawFirstInstance);
		}
		if (record.streamOutputOverride && record.streamOutputOverride->Any()) {
			const std::array<D3D12_STREAM_OUTPUT_BUFFER_VIEW, D3D12_SO_BUFFER_SLOT_COUNT> emptySo{};
			commandList->SOSetTargets(0, D3D12_SO_BUFFER_SLOT_COUNT, emptySo.data());
		}
		if (!exitBarriers.empty())
			commandList->ResourceBarrier(static_cast<UINT>(exitBarriers.size()), exitBarriers.data());
		if (record.outputOverride && record.outputOverride->Any()) {
			const auto &ov = *record.outputOverride;
			for (UINT s = 0; s < 8; ++s) {
				if ((ov.rtMask & (1u << s)) && ov.rtResources[s] &&
					ov.rtRestoreStates[s] != D3D12_RESOURCE_STATE_PRESENT) {
					DX12BumpResourceContentGeneration(ov.rtResources[s].Get());
				}
			}
			if (ov.hasDepth && ov.dsvResource)
				DX12BumpResourceContentGeneration(ov.dsvResource.Get());
		}
		if (record.streamOutputOverride && record.streamOutputOverride->Any()) {
			const auto &so = *record.streamOutputOverride;
			for (UINT s = 0; s < D3D12_SO_BUFFER_SLOT_COUNT; ++s) {
				if ((so.slotMask & (1u << s)) && so.resources[s])
					DX12BumpResourceContentGeneration(so.resources[s].Get());
			}
		}
		for (ID3D12Resource *uavRes : presentUavWritten)
			DX12BumpResourceContentGeneration(uavRes);
		if (usePresentBakeCache) {
			DX12CommitIniParamsBakeCache(device, presentReloadGen, spec.section, presentBakeWorkSig,
				spec.cacheIniParamRanges, record.iniParams.data(), record.iniParams.size(), presentBakeSlots);
		}
		anyDrawn = true;
		if (indirect.hasWork)
			for (const auto &command : record.presetCommands)
				submittedSignals.push_back(command.get());
		const DXGI_FORMAT loggedFormat = (record.outputOverride && record.outputOverride->Any() && numRenderTargets > 0)
			? rtvFormats[0] : backBufferFormat;
		DX12_LOG_FLUSH("DX12CustomShaderDiag",
			"event=element_drawn section=%S w=%u h=%u format=%d textures=%zu",
			spec.section.c_str(), vpW, vpH,
			static_cast<int>(loggedFormat), record.textureSlots.size());
	}
	return anyDrawn;
}

float DX12PresentIaProperty(ID3D12Device *device, const std::wstring &name, bool vertex, migoto::ResourceProperty property,
	const DrawCallParameters &call)
{
	if (!device || name.empty())
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	std::lock_guard lock(Bunny::DX12PresentOverlayChannel::ComposeMutex());
	UpdateCustomShaderGeneration();
	auto *channel = Bunny::DX12PresentOverlayChannel::ForDevice(device);
	if (!channel)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto &buffer = channel->ResolveInputBuffer(name);
	if (!buffer.resource)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const UINT64 bytes = property == migoto::ResourceProperty::ByteSize ? buffer.resource->GetDesc().Width : 0;
	return vertex ? IaViewProperty(buffer.vertex, property, call, bytes) : IaViewProperty(buffer.index, property, call, bytes);
}

// Composes every overlay source for one frame into a single command list and
// submits it exactly once, bracketed by one back-buffer barrier pair.
//
// Before this existed each source took its own slot on the shared channel, so a
// frame with a mod [Present] element and hunting text cost two
// ExecuteCommandLists calls and transitioned the back buffer twice. The
// profiling HUD now rides along for the cost of a few more vertices in a draw
// that was already happening.
bool DX12PresentOverlayCompose(IDXGISwapChain *swapChain,
	std::vector<DX12ModIaReplacement::CustomElementRecord> records, bool includeHud)
{
	if (!swapChain)
		return false;
	DX12MarkStage("overlay_begin");

	// Present can run concurrently for different swap chains. Generation retirement
	// and preparation must finish before another composer selects a cache slot.
	std::lock_guard composeLock(Bunny::DX12PresentOverlayChannel::ComposeMutex());
	UpdateCustomShaderGeneration();

	ID3D12Device *modDevice = nullptr;
	const bool hasModOverlay = !records.empty() || (includeHud &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModPresent) &&
		TakePendingPresentOverlay(swapChain, &records, &modDevice));
	const bool hasInlineOverlay = std::ranges::any_of(records,
		[](const auto &record) { return record.drawOverlayHere; });
	const bool hasOverlayText = (includeHud || hasInlineOverlay) && DX12NativeOverlayHasContent();
	if (!hasModOverlay && !hasOverlayText) {
		if (modDevice)
			modDevice->Release();
		return false;
	}

	ID3D12Device *device = modDevice;
	if (!device) {
		if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device))) || !device)
			return false;
	}
	ID3D12CommandQueue *queue = DX12SwapChainQueues::Acquire(swapChain);
	Bunny::DX12CustomShaderSurfaceCache *surfaceCache =
		Bunny::DX12CustomShaderSurfaceCache::ForDevice(device);
	Bunny::DX12PresentOverlayChannel *channel =
		Bunny::DX12PresentOverlayChannel::ForDevice(device);

	D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT width = 0;
	UINT height = 0;
	ID3D12Resource *backBuffer = nullptr;
	const bool hasTarget = surfaceCache &&
		surfaceCache->EnsureBackBufferView(swapChain, &rtv, &format, &width, &height, &backBuffer);

	bool submitted = false;
	if (!queue || !channel || !hasTarget || !backBuffer) {
		DX12_LOG_FLUSH("DX12CustomShaderDiag",
			"event=replay_skip reason=overlay_channel_unavailable queue=%d channel=%d target=%d",
			queue ? 1 : 0, channel ? 1 : 0, hasTarget ? 1 : 0);
	} else {
		// Prepare the text overlay BEFORE taking the channel's recording lock.
		// Its one-time font atlas upload needs a channel slot of its own, and a
		// nested acquisition of the same non-recursive lock would deadlock.
		const bool textReady = hasOverlayText &&
			DX12NativeOverlayPrepare(swapChain, queue, format);

		// Hold the channel's recording lock across BeginRecord..Submit: the
		// channel hands out a list and closes whichever slot its cursor points
		// at, so a second recording thread in between would close the wrong
		// slot.
		Bunny::DX12PresentOverlayChannel::RecordScope recordScope(channel);
		ID3D12GraphicsCommandList *commandList = channel->BeginRecord(hasModOverlay);
		if (!commandList) {
			if (!hasModOverlay && !strcmp(channel->LastFailure(), "slot_in_flight"))
				DX12_PROF_COUNT("Rm.OverlayHudSlotInFlight");
			else
				DX12_LOG_FLUSH("DX12CustomShaderDiag",
					"event=replay_skip reason=overlay_begin_record_failed detail=%s",
					channel->LastFailure());
		} else {
			// The back buffer sits in PRESENT state at this point; one barrier
			// pair brackets every source recorded below.
			TransitionBackBuffer(commandList, backBuffer,
				D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);

			bool anyDrawn = false;
			bool inlineOverlayDrawn = false;
			UINT overlayIndices = 0u;
			std::vector<const Bunny::PresetCommand *> submittedSignals;
			if (hasModOverlay) {
				auto recordInline = [&]() -> UINT {
					inlineOverlayDrawn = true;
					if (!textReady)
						return 0u;
					DX12_DIAG_QPC(inlineTextBegin);
					const UINT drawn = DX12NativeOverlayRecord(
						commandList, swapChain, queue, rtv, format, width, height);
					DX12_PROF_ADD_US("Present.overlay_text_record", DX12_DIAG_ELAPSED_US(inlineTextBegin));
					overlayIndices += drawn;
					return drawn;
				};
				anyDrawn |= DX12ModRecordPresentOverlay(
					commandList, *channel, device, rtv, format,
					width, height, records, submittedSignals, recordInline);
			}
			// Only the text/HUD record is timed separately: it is the part that
			// does per-frame work of its own (a content-key compare, and a
			// re-layout when the report moved), whereas everything else here is
			// either a one-off or the mod's own replay. Being able to subtract
			// it is what makes the HUD's cost auditable.
			if (!inlineOverlayDrawn && includeHud) {
				DX12_DIAG_QPC(textBegin);
				const UINT tailIndices = textReady
					? DX12NativeOverlayRecord(
						commandList, swapChain, queue, rtv, format, width, height)
					: 0u;
				DX12_PROF_ADD_US("Present.overlay_text_record", DX12_DIAG_ELAPSED_US(textBegin));
				overlayIndices += tailIndices;
				anyDrawn |= tailIndices != 0;
			}

			TransitionBackBuffer(commandList, backBuffer,
				D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);

			if (anyDrawn) {
				DX12MarkStage("overlay_channel_submit");
				DX12UploadChannelWaitOnQueue(queue);
				submitted = channel->Submit(queue);
				if (submitted) {
					ID3D12CommandList *submittedList = commandList;
					DX12ModNotifyCommandListsSubmitted(queue, 1, &submittedList);
					for (const auto *command : submittedSignals)
						command->Run();
				} else {
					DX12ModForgetPendingPreSkinSubmissionsForCommandList(commandList);
				}
				// Only the text overlay owns a fence, and only its own draw
				// reads the vertex slot: tag it after the submission that
				// actually recorded that draw. The tag has to describe the
				// newest GPU work reading that memory.
				if (submitted && overlayIndices)
					DX12NativeOverlayOnSubmitted(swapChain, queue);
			} else {
				commandList->Close();
				DX12ModForgetPendingPreSkinSubmissionsForCommandList(commandList);
			}
		}
	}

	DX12_LOG_FLUSH_DEBUG("DX12PresentDiag",
		"event=overlay_submit records=%zu text=%d submitted=%d",
		records.size(), hasOverlayText ? 1 : 0, submitted ? 1 : 0);
	DX12MarkStage("overlay_submit_done");
	if (backBuffer)
		backBuffer->Release();
	if (queue)
		queue->Release();
	if (device)
		device->Release();
	return submitted;
}


bool DX12ModPresentReplacementPendingForCurrentPresent()
{
	if (gHasPresentRuntimeEffect == 0)
		return false;
	const LONG present = DX12RuntimeState::GetPresentCount();
	// Plain volatile probe: the value is only meaningful to the recording
	// thread and is published with interlocked ops, so a LOCK CMPXCHG here
	// (once per Draw while a Present mod is active) buys nothing.
	if (gPresentCommandListExecutedPresent == present)
		return false;
	return DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute) &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModPresent) &&
		DX12RuntimeState::IsModsMasterEnabled();
}


DX12TextureOverrideLookupCacheKey MakeIaTextureOverrideLookupCacheKey(
	const Bunny::CommandListTarget &target, uint32_t hash,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	UINT64 preSkinGeneration,
	const DX12TextureOverrideDrawKeyUsage &usage)
{
	DX12TextureOverrideLookupCacheKey key = {};
	key.reloadGeneration = gReloadGeneration;
	key.preSkinGeneration = preSkinGeneration;
	key.targetKind = static_cast<uint32_t>(target.kind);
	key.shaderStage = static_cast<uint32_t>(target.stage);
	key.slot = target.slot;
	key.hash = hash;
	key.vertexCount = usage.useVertexCount ? vertexCount : 0;
	key.indexCount = usage.useIndexCount ? indexCount : 0;
	key.instanceCount = usage.useInstanceCount ? instanceCount : 0;
	key.firstVertex = usage.useFirstVertex ? firstVertex : 0;
	key.firstIndex = usage.useFirstIndex ? firstIndex : 0;
	key.firstInstance = usage.useFirstInstance ? firstInstance : 0;
	return key;
}


void ReleaseIaResourceViewSnapshot(DX12IaResourceViewSnapshot *snapshot)
{
	if (!snapshot || !snapshot->resource)
		return;
	if (snapshot->retained)
		snapshot->resource->Release();
	snapshot->resource = nullptr;
	snapshot->retained = false;
}


void AddRefIaResourceViewSnapshot(DX12IaResourceViewSnapshot *snapshot)
{
	if (!snapshot || !snapshot->resource || snapshot->retained)
		return;
	snapshot->resource->AddRef();
	snapshot->retained = true;
}


static ID3D12Resource *SelectIaAllocation(const DX12LoadedResource &resource)
{
	if (resource.uavResource && resource.uavByteWidth)
		return resource.uavResource;
	if (resource.srvResource && resource.srvByteWidth > resource.byteWidth)
		return resource.srvResource;
	if (resource.resource)
		return resource.resource;
	return nullptr;
}

void DX12CommandListExecutor::RememberIaAllocation(std::optional<unsigned> vertexSlot, const std::wstring &name,
	ID3D12Resource *written, D3D12_RESOURCE_STATES writtenState)
{
	if (!(DX12HotPathState::iaPropertyEpoch.load(std::memory_order_relaxed) & 1))
		return;
	DX12AssignedIaAllocation assigned;
	if (written) {
		assigned.size = written->GetDesc().Width;
		assigned.readState = writtenState;
		if (gHasNativeIaRegions)
			assigned.bound = written;
	} else {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto it = gLoadedResources.find(name);
		if (it != gLoadedResources.end()) {
			if (auto *resource = SelectIaAllocation(it->second)) {
				assigned.size = resource->GetDesc().Width;
				const bool isPersistentUav = it->second.uavResource && resource == it->second.uavResource;
				assigned.readState = isPersistentUav ? it->second.uavState : D3D12_RESOURCE_STATE_GENERIC_READ;
				if (gHasNativeIaRegions)
					assigned.bound = resource;
			}
		}
		ReleaseSRWLockShared(&gModLock);
	}
	if (!assigned.size)
		return;
	for (auto &[slot, source] : mAssignedIa) {
		if (slot == vertexSlot) {
			source = std::move(assigned);
			return;
		}
	}
	mAssignedIa.emplace_back(vertexSlot, std::move(assigned));
}

static void SnapshotIaResourceViewMetadata(
	const DX12LoadedResource &resource, DX12IaResourceViewSnapshot *snapshot)
{
	// Resolve the selected resource's width under the same lock as its pointer.
	// Keep the existing UAV/SRV alias precedence and UINT saturation rules.
	snapshot->byteWidth = IaViewByteWidthForResource(resource, snapshot->resource);
	if (resource.uavResource && snapshot->resource == resource.uavResource) {
		snapshot->stride = resource.uavStride ? resource.uavStride : resource.stride;
		snapshot->format = resource.uavFormat != DXGI_FORMAT_UNKNOWN ? resource.uavFormat : resource.format;
		snapshot->isPersistentUav = true;
		snapshot->stateBefore = resource.uavState;
		snapshot->transitionToIa = false;
	} else {
		snapshot->stride = resource.stride;
		snapshot->format = resource.format;
		snapshot->isPersistentUav = false;
	}
}


static void SnapshotIaResourceViewReadOnlyLocked(
	const DX12LoadedResource &resource, DX12IaResourceViewSnapshot *snapshot)
{
	ReleaseIaResourceViewSnapshot(snapshot);
	snapshot->resource = SelectIaAllocation(resource);
	if (snapshot->resource)
		SnapshotIaResourceViewMetadata(resource, snapshot);
}


void SnapshotIaResourceViewForCommandList(
	const std::wstring &name, DX12IaResourceViewSnapshot *snapshot)
{
	if (!snapshot)
		return;
	// Fast path: most IA replacement resources are plain buffers whose
	// snapshot is a pure read. A shared lock lets concurrent recording
	// threads resolve them in parallel instead of serializing every modded
	// draw on the global exclusive gModLock (a DX11-style single-thread
	// pattern; DX12 resolves resource metadata without a global write lock).
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto loaded = gLoadedResources.find(name);
	if (loaded != gLoadedResources.end())
		SnapshotIaResourceViewReadOnlyLocked(loaded->second, snapshot);
	ReleaseSRWLockShared(&gModLock);
}


UINT IaViewByteWidthForResource(const DX12LoadedResource &resource, ID3D12Resource *iaResource)
{
	UINT64 byteWidth = resource.byteWidth;
	if (resource.uavResource && iaResource == resource.uavResource && resource.uavByteWidth)
		byteWidth = resource.uavByteWidth;
	else if (resource.srvResource && iaResource == resource.srvResource && resource.srvByteWidth)
		byteWidth = resource.srvByteWidth;
	return static_cast<UINT>((std::min)(byteWidth, static_cast<UINT64>(UINT_MAX)));
}

void ApplyIaResourceBarriers(
	ID3D12GraphicsCommandList *commandList, const DX12IaResourceViewSnapshot &snapshot,
	bool indexBuffer)
{
	if (!commandList || !snapshot.resource)
		return;
	if (snapshot.transitionToIa) {
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = snapshot.resource;
		barrier.Transition.StateBefore = snapshot.stateBefore;
		barrier.Transition.StateAfter = indexBuffer ?
			D3D12_RESOURCE_STATE_INDEX_BUFFER :
			D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		commandList->ResourceBarrier(1, &barrier);
	}
}


const std::vector<DX12ResolvedGraphicsSrvBinding> *DX12CommandListExecutor::ResolveTargetBindings(
	const DX12CommandExecutionRuntimeSnapshot &snapshot, const Bunny::CommandListTarget &target,
	const DX12TextureOverrideTargetCacheKey &key, std::vector<DX12ResolvedGraphicsSrvBinding> &scratch)
{
	const auto overridden = mShaderResourceOverrideBindingsByTarget.find(key);
	if (overridden != mShaderResourceOverrideBindingsByTarget.end())
		return &overridden->second.bindings;
	if (target.kind == Bunny::CommandListTargetKind::ShaderResource &&
		Bunny::IsGraphicsShaderStage(target.stage))
		return GetResolvedGraphicsSrvBindingsForTarget(target);

	std::vector<DX12CurrentShaderResourceBinding> bindings;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(mCommandList,
			target.stage == Bunny::CommandListShaderStage::Compute, DescriptorRangeTypeForTarget(target.kind),
			target.slot, 0, &bindings) || bindings.empty())
		return nullptr;
	ResolveGraphicsSrvBindings(!snapshot.textureOverridesByHash.empty(), mCommandList, mDevice, bindings, &scratch);
	return &scratch;
}

float DX12CommandListExecutor::ReadTextureFilter(Bunny::CommandListShaderStage stage, unsigned slot, bool candidateOnly)
{
	observedDynamicCommandState = true;
	const auto &call = mVm.call;
	const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
	if (!mCommandList || !snapshot)
		return candidateOnly ? 0.0f : -0.0f;
	if (stage == Bunny::CommandListShaderStage::Compute) {
		const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
		const DX12TextureFilterQuery query{*snapshot, target, call, candidateOnly};
		if (const auto found = mComputeResources.find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot});
			found != mComputeResources.end()) {
			return query.Observed(mDevice, mCommandList, &found->second, mComputeSession.get(), mReloadGeneration);
		}
		return query.Observed(mDevice, mCommandList);
	}
	if (call.type == DrawCall::Invalid || call.type == DrawCall::Dispatch || call.type == DrawCall::DispatchIndirect)
		return candidateOnly ? 0.0f : -0.0f;

	const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
	const DX12TextureFilterQuery query{*snapshot, target, call, candidateOnly};
	const DX12TextureOverrideTargetCacheKey key{static_cast<UINT>(target.kind), static_cast<UINT>(stage), slot};
	const auto assigned = mShaderResourceOverrideBindingsByTarget.find(key);
	if (assigned != mShaderResourceOverrideBindingsByTarget.end()) {
		// Logical assignments remain available to custom shaders even when
		// the game's root signature denies the stage.
		if (DX12GraphicsSrvStageDenied(mCommandList, stage))
			return query.Unbound();
		return query.Resolved(assigned->second.bindings);
	}
	if (mOrderedGraphicsSrvPatches) {
		// Direct batches can retain a replacement without a logical descriptor.
		for (const auto &patch : *mOrderedGraphicsSrvPatches) {
			if (!OrderedPatchReadable(patch, target))
				continue;
			if (!patch.textureView->resource)
				return query.Unbound();
			return query.Resolved({ResolveTextureViewBinding(target, *patch.textureView)});
		}
	}
	return query.Observed(mDevice, mCommandList);
}

float DX12CommandListExecutor::ReadTargetTextureFilter(std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly)
{
	observedDynamicCommandState = true;
	const float unbound = candidateOnly ? 0.0f : -0.0f;
	if (targetName.empty())
		return unbound;
	wchar_t stackLower[64];
	std::wstring heapLower;
	std::wstring_view key;
	if (targetName.size() < 64) {
		for (size_t i = 0; i < targetName.size(); ++i)
			stackLower[i] = MigotoCommandVmUtils::LowerAsciiFast(targetName[i]);
		key = std::wstring_view(stackLower, targetName.size());
	} else {
		heapLower = MigotoCommandVmUtils::ToLowerFast(targetName);
		key = heapLower;
	}
	if (key == L"null")
		return unbound;
	if (key == L"this") {
		Microsoft::WRL::ComPtr<ID3D12Resource> retained;
		DX12ThisTargetInfo thisInfo{};
		std::wstring targetAlias;
		const bool hasThis = ResolveCurrentThisInfo(retained, thisInfo, targetAlias);
		if (!hasThis)
			return unbound;
		if (!targetAlias.empty())
			return ReadTargetTextureFilter(targetAlias, iniNamespace, candidateOnly);
		return DX12EvaluateTargetTextureFilter(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
			key, iniNamespace, mVm.call, candidateOnly, &thisInfo);
	}
	if (key.size() > 4 && key[2] == L'-' && key[3] == L't') {
		const auto stage = Bunny::ShaderStageFromInitial(key[0]);
		uint32_t slot = 0;
		if (stage != Bunny::CommandListShaderStage::Unknown && ParseUnsignedSuffixView(key, 4, &slot))
			return ReadTextureFilter(stage, slot, candidateOnly);
	}
	if (key == L"ib" || (key.size() > 2 && key.starts_with(L"vb"))) {
		const bool isIb = key == L"ib";
		uint32_t slot = 0;
		if (!isIb && (!ParseUnsignedSuffixView(key, 2, &slot) || slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT))
			return unbound;
		bool bound = false;
		if (isIb) {
			bound = mCurrentIaState.hasIndexBuffer && mCurrentIaState.indexView.BufferLocation != 0;
			if (!bound) {
				if (const auto *ia = ObservedGameIa(mCommandList);
					ia && ia->hasIndexBuffer && ia->indexBuffer.BufferLocation != 0) {
					mCurrentIaState.hasIndexBuffer = true;
					mCurrentIaState.indexView = ia->indexBuffer;
					mCurrentIaState.indexHash = DX12HashIaBufferContentView(
						ia->indexBuffer.BufferLocation, ia->indexBuffer.SizeInBytes, 0,
						static_cast<UINT>(ia->indexBuffer.Format), 0);
					bound = true;
				}
			}
		} else {
			if (const auto *v = FindIaVertexSlot(mCurrentIaState, slot); v && v->vertexView.BufferLocation)
				bound = true;
			if (!bound) {
				if (const auto *ia = ObservedGameIa(mCommandList);
					ia && ia->hasVertexBuffer[slot] && ia->vertexBuffers[slot].BufferLocation != 0) {
					DX12IaBufferHash entry{};
					entry.slot = slot;
					entry.vertexView = ia->vertexBuffers[slot];
					entry.hash = DX12HashIaBufferContentView(
						entry.vertexView.BufferLocation, entry.vertexView.SizeInBytes,
						entry.vertexView.StrideInBytes, DXGI_FORMAT_UNKNOWN, slot);
					mCurrentIaState.vertexBuffers.push_back(entry);
					bound = true;
				}
			}
		}
		if (!bound)
			return unbound;
		const Bunny::CommandListTarget target{
			isIb ? Bunny::CommandListTargetKind::IndexBuffer : Bunny::CommandListTargetKind::VertexBuffer,
			Bunny::CommandListShaderStage::Unknown,
			isIb ? 0u : slot
		};
		std::vector<DX12TextureOverrideMatch> matches;
		if (!FindTargetTextureOverride(target, &matches) || matches.empty())
			return 0.0f;
		if (candidateOnly)
			return 1.0f;
		const auto later = [](const Bunny::TextureOverrideConfig &left, const Bunny::TextureOverrideConfig &right) {
			if (bool(left.dimensions) != bool(right.dimensions))
				return bool(left.dimensions);
			if (left.matchPriority != right.matchPriority)
				return left.matchPriority > right.matchPriority;
			return left.section > right.section;
		};
		const Bunny::TextureOverrideConfig *selected = nullptr;
		for (const auto &match : matches) {
			if (!match.config || match.config->filterIndex == migoto::UnsetShaderFilterIndex)
				continue;
			if (!selected || later(*match.config, *selected))
				selected = match.config;
		}
		return migoto::MatchedShaderFilterValue(selected ? selected->filterIndex : migoto::UnsetShaderFilterIndex);
	}
	const DX12ModIaReplacement::OutputOverrideState *activeOut = mOutputOverride.Any() ? &mOutputOverride :
		(mReplacement && mReplacement->outputOverride ? mReplacement->outputOverride.get() : nullptr);
	if (activeOut) {
		const auto &out = *activeOut;
		if (key == L"od" && out.hasDepth) {
			if (!out.dsvResource)
				return unbound;
			DX12ThisTargetInfo info{};
			info.resource = out.dsvResource.Get();
			info.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
			return DX12EvaluateTargetTextureFilter(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
				L"this", iniNamespace, mVm.call, candidateOnly, &info);
		}
		uint32_t slot = 0;
		if (key.size() >= 2 && key[0] == L'o' && ParseUnsignedSuffixView(key, 1, &slot) &&
			slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT && (out.rtMask & (1u << slot))) {
			if (!out.rtResources[slot])
				return unbound;
			DX12ThisTargetInfo info{};
			info.resource = out.rtResources[slot].Get();
			info.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
			return DX12EvaluateTargetTextureFilter(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
				L"this", iniNamespace, mVm.call, candidateOnly, &info);
		}
	}
	const DX12ModIaReplacement::StreamOutputOverrideState *activeSo = mStreamOutputOverride.Any() ? &mStreamOutputOverride :
		(mReplacement && mReplacement->streamOutputOverride ? mReplacement->streamOutputOverride.get() : nullptr);
	if (activeSo && key.size() >= 3 && key.starts_with(L"so")) {
		const auto &so = *activeSo;
		uint32_t slot = 0;
		if (ParseUnsignedSuffixView(key, 2, &slot) &&
			slot < D3D12_SO_BUFFER_SLOT_COUNT && (so.slotMask & (1u << slot))) {
			if (!so.resources[slot])
				return unbound;
			DX12ThisTargetInfo info{};
			info.resource = so.resources[slot].Get();
			info.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT);
			return DX12EvaluateTargetTextureFilter(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
				L"this", iniNamespace, mVm.call, candidateOnly, &info);
		}
	}
	if (MigotoIniCommandListUtils::StartsWithI(key, L"resource")) {
		const auto scoped = Bunny::MigotoCommandListParserText::ResolveResourceReference(
			std::wstring(targetName), std::wstring(iniNamespace));
		if (!mSavedCallerSrvSlots.empty())
			MaterializeSavedCallerSrvSlot(MigotoCommandVmUtils::ToLowerFast(scoped));
		bool wasDrawLocal = false;
		const auto resolved = ResolveLocalResourceAlias(scoped, &wasDrawLocal);
		if (wasDrawLocal) {
			if (resolved.empty() || !_wcsicmp(resolved.c_str(), L"null"))
				return unbound;
			return DX12EvaluateTargetTextureFilter(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
				resolved, {}, mVm.call, candidateOnly);
		}
	}
	return DX12EvaluateTargetTextureFilter(mDevice, mCommandList, mComputeSession.get(), &mComputeResources,
		targetName, iniNamespace, mVm.call, candidateOnly);
}

bool DX12CommandListExecutor::ReadDrawHasOverride()
{
	observedDynamicCommandState = true;
	if (!mCommandList || !mReplacement)
		return true;
	auto &memo = mReplacement->drawHasOverride;
	if (!memo) {
		const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
		memo = !snapshot || snapshot->drawOverrideGate.slots.empty() ||
			(!snapshot->textureOverridesBySectionId.empty() &&
			 std::any_of(snapshot->drawOverrideGate.slots.begin(), snapshot->drawOverrideGate.slots.end(),
				[&](const auto &target) { return SlotHasDrawOverride(*snapshot, target); }));
	}
	return *memo;
}

bool DX12CommandListExecutor::SlotHasDrawOverride(const DX12CommandExecutionRuntimeSnapshot &snapshot, const Bunny::CommandListTarget &target)
{
	const auto &call = mVm.call;
	if (target.kind == Bunny::CommandListTargetKind::ShaderResource) {
		const DX12TextureOverrideTargetCacheKey key{static_cast<UINT>(target.kind), static_cast<UINT>(target.stage), target.slot};
		std::vector<DX12ResolvedGraphicsSrvBinding> scratch;
		const auto *bindings = ResolveTargetBindings(snapshot, target, key, scratch);
		return bindings && FindDescriptorTextureOverridesFromResolvedBindings(&snapshot, target, *bindings,
			call.VertexCount, call.IndexCount, call.InstanceCount, call.FirstVertex, call.FirstIndex, call.FirstInstance, nullptr);
	}
	if (target.kind == Bunny::CommandListTargetKind::RenderTarget ||
		target.kind == Bunny::CommandListTargetKind::DepthStencil) {
		const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
		const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
		const size_t idx = target.kind == Bunny::CommandListTargetKind::DepthStencil ?
			D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(target.slot);
		if (!meta || idx >= meta->size() || !(*meta)[idx].tracked)
			return false;
		const auto &out = (*meta)[idx];
		return MatchTextureOverridesForResource(out.retainedResource.get(), &out.descriptor, out.descriptor.huntHash, nullptr);
	}
	auto resolveBufferWithHeap = [](D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 bytes, DX12BufferResourceSummary *summary) -> bool {
		const UINT64 queryBytes = bytes ? bytes : 1u;
		if (!DX12ResolveTrackedBufferResourceByGpuVa(va, queryBytes, summary) &&
			!DX12ResolveBufferResourceByGpuVa(va, queryBytes, summary))
			return false;
		if (!summary->hasResourceHeapType && summary->resource) {
			D3D12_HEAP_PROPERTIES hp{};
			if (SUCCEEDED(summary->resource->GetHeapProperties(&hp, nullptr))) {
				summary->resourceHeapType = static_cast<UINT>(hp.Type);
				summary->hasResourceHeapType = true;
			}
		}
		return true;
	};
	if (target.kind == Bunny::CommandListTargetKind::StreamOutput) {
		const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
		if (!state || target.slot >= D3D12_SO_BUFFER_SLOT_COUNT || !state->streamOutputViews[target.slot].BufferLocation)
			return false;
		const auto &soView = state->streamOutputViews[target.slot];
		DX12BufferResourceSummary summary{};
		if (!resolveBufferWithHeap(soView.BufferLocation, soView.SizeInBytes, &summary))
			return false;
		DX12DescriptorSummary d{};
		d.resource = summary.resource;
		d.hasResourceDesc = summary.hasResourceDesc;
		d.resourceDesc = summary.resourceDesc;
		d.hasResourceHeapType = summary.hasResourceHeapType;
		d.resourceHeapType = summary.resourceHeapType;
		const uint32_t hash = DX12HashBufferResourceView(&summary, soView.BufferLocation, soView.SizeInBytes ? soView.SizeInBytes : 1u);
		return MatchTextureOverridesForResource(summary.resource, &d, hash, nullptr);
	}
	if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
		target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		const auto rangeType = target.kind == Bunny::CommandListTargetKind::ConstantBuffer ?
			D3D12_DESCRIPTOR_RANGE_TYPE_CBV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		const auto *state = mCommandList ? DX12CommandListRuntime::GetStatePtrFast(mCommandList) : nullptr;
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		const auto *binding = DX12FindObservedBinding(mCommandList, target.stage, target.slot, rangeType, state, bindings);
		if (!binding)
			return false;
		if (binding->rootDescriptor && binding->gpuVirtualAddress) {
			DX12BufferResourceSummary summary{};
			if (!resolveBufferWithHeap(binding->gpuVirtualAddress, 1, &summary))
				return false;
			DX12DescriptorSummary d{};
			d.resource = summary.resource;
			d.hasResourceDesc = summary.hasResourceDesc;
			d.resourceDesc = summary.resourceDesc;
			d.hasResourceHeapType = summary.hasResourceHeapType;
			d.resourceHeapType = summary.resourceHeapType;
			const uint32_t hash = DX12HashBufferResourceView(&summary, binding->gpuVirtualAddress, summary.viewSize);
			return MatchTextureOverridesForResource(summary.resource, &d, hash, nullptr);
		}
		if (binding->hasDescriptor) {
			if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer && binding->descriptor.gpuVirtualAddress) {
				DX12BufferResourceSummary summary{};
				if (!resolveBufferWithHeap(binding->descriptor.gpuVirtualAddress, binding->descriptor.cbvSize, &summary))
					return false;
				DX12DescriptorSummary d{};
				d.resource = summary.resource;
				d.hasResourceDesc = summary.hasResourceDesc;
				d.resourceDesc = summary.resourceDesc;
				d.hasResourceHeapType = summary.hasResourceHeapType;
				d.resourceHeapType = summary.resourceHeapType;
				const uint32_t hash = DX12HashBufferResourceView(&summary, binding->descriptor.gpuVirtualAddress, binding->descriptor.cbvSize);
				return MatchTextureOverridesForResource(summary.resource, &d, hash, nullptr);
			}
			const auto &d = binding->descriptor;
			uint32_t hash = d.huntHash;
			if (!hash && d.resource && d.hasResourceDesc)
				hash = DX12TextureHashUtils::DescriptorHuntHash(mDevice, d);
			return MatchTextureOverridesForResource(d.resource, &d, hash, nullptr);
		}
		return false;
	}

	// The gate checks the bound resource even if its matching override has no IA action.
	auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
	auto *ia = runtime ? &runtime->ia : nullptr;
	uint32_t hash = 0;
	D3D12_GPU_VIRTUAL_ADDRESS boundVa = 0;
	UINT boundSize = 0;
	if (target.kind == Bunny::CommandListTargetKind::IndexBuffer) {
		if (snapshot.drawOverrideGate.regionHashes)
			return mCurrentIaState.hasIndexBuffer ? bool(mCurrentIaState.indexView.BufferLocation) :
				ia && ia->hasIndexBuffer && ia->indexBuffer.BufferLocation;
		if (mCurrentIaState.hasIndexBuffer) {
			boundVa = mCurrentIaState.indexView.BufferLocation;
			boundSize = mCurrentIaState.indexView.SizeInBytes;
		} else if (ia && ia->hasIndexBuffer) {
			boundVa = ia->indexBuffer.BufferLocation;
			boundSize = ia->indexBuffer.SizeInBytes;
		}
		if (mCurrentIaState.hasIndexBuffer && !mCurrentIaState.indexHash) {
			const auto &view = mCurrentIaState.indexView;
			hash = DX12HashIaBufferContentView(view.BufferLocation, view.SizeInBytes, 0, view.Format, 0);
		} else {
			hash = mCurrentIaState.hasIndexBuffer ? mCurrentIaState.indexHash :
				DX12CommandListRuntime::GetOrBuildCachedIndexViewHash(ia);
		}
	} else {
		const auto *vertex = FindIaVertexSlot(mCurrentIaState, target.slot);
		if (snapshot.drawOverrideGate.regionHashes)
			return vertex ? bool(vertex->vertexView.BufferLocation) :
				ia && ia->hasVertexBuffer[target.slot] && ia->vertexBuffers[target.slot].BufferLocation;
		if (vertex) {
			boundVa = vertex->vertexView.BufferLocation;
			boundSize = vertex->vertexView.SizeInBytes;
		} else if (ia && target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT && ia->hasVertexBuffer[target.slot]) {
			boundVa = ia->vertexBuffers[target.slot].BufferLocation;
			boundSize = ia->vertexBuffers[target.slot].SizeInBytes;
		}
		if (vertex && !vertex->hash) {
			const auto &view = vertex->vertexView;
			hash = DX12HashIaBufferContentView(view.BufferLocation, view.SizeInBytes, view.StrideInBytes, 0, target.slot);
		} else {
			hash = vertex ? vertex->hash : DX12CommandListRuntime::GetOrBuildCachedVertexViewHash(ia, target.slot);
		}
	}
	const uint64_t vb0PreSkinTag = mCurrentIaState.vb0PreSkinProducerTag ?
		mCurrentIaState.vb0PreSkinProducerTag : (ia ? ia->vb0PreSkinProducerTag : 0);
	const std::unordered_set<std::wstring> *activePreSkinSections = nullptr;
	const auto matchCsOk = [&](const Bunny::TextureOverrideConfig &cfg) {
		if (!DX12ModTextureOverrideMatchesPreSkinIdentity(cfg, vb0PreSkinTag))
			return false;
		if (!cfg.hasCsHash)
			return true;
		if (!activePreSkinSections)
			activePreSkinSections = &GetActivePreSkinSectionsSnapshot();
		return TextureOverrideMatchCsSatisfied(cfg, *activePreSkinSections);
	};
	if (hash) {
		const auto bucket = snapshot.textureOverridesByHash.find(hash);
		if (bucket != snapshot.textureOverridesByHash.end() &&
			std::any_of(bucket->second.begin(), bucket->second.end(), [&](const auto &candidate) {
				return candidate.config && matchCsOk(*candidate.config) &&
					TextureOverrideMatchesDrawContext(*candidate.config, call.VertexCount, call.IndexCount,
						call.InstanceCount, call.FirstVertex, call.FirstIndex, call.FirstInstance);
			}))
			return true;
	}
	if (snapshot.hasBufferDimensionRules && boundVa) {
		DX12BufferResourceSummary summary{};
		if (resolveBufferWithHeap(boundVa, boundSize, &summary) && summary.hasResourceDesc) {
			const UINT heapType = summary.hasResourceHeapType ?
				summary.resourceHeapType : static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT);
			Bunny::TextureDimensionMatch::Usage usages[2];
			const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(
				heapType, summary.resourceDesc, usages);
			if (usageCount > 0) {
				Bunny::TextureMatchViewContext viewCtx{};
				if (target.kind == Bunny::CommandListTargetKind::IndexBuffer) {
					viewCtx.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::INDEX_BUFFER);
					const DXGI_FORMAT fmt = mCurrentIaState.hasIndexBuffer ?
						mCurrentIaState.indexView.Format : (ia ? ia->indexBuffer.Format : DXGI_FORMAT_UNKNOWN);
					viewCtx.structureByteStride = fmt == DXGI_FORMAT_R16_UINT ? 2u :
						(fmt == DXGI_FORMAT_R32_UINT ? 4u : 0u);
				} else {
					viewCtx.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::VERTEX_BUFFER);
					if (const auto *v = FindIaVertexSlot(mCurrentIaState, target.slot))
						viewCtx.structureByteStride = v->vertexView.StrideInBytes;
					else if (ia && target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT && ia->hasVertexBuffer[target.slot])
						viewCtx.structureByteStride = ia->vertexBuffers[target.slot].StrideInBytes;
				}
				const uint64_t resolution = DX12GetTextureMatchResolution();
				for (size_t u = 0; u < usageCount; ++u) {
					const auto &candidates = snapshot.textureOverridesByUsage[usages[u]];
					for (const auto &candidate : candidates) {
						if (!candidate.config || !candidate.config->dimensions)
							continue;
						if (!matchCsOk(*candidate.config))
							continue;
						if (candidate.config->dimensions->Matches(summary.resourceDesc, resolution, heapType, viewCtx) &&
							TextureOverrideMatchesDrawContext(*candidate.config, call.VertexCount, call.IndexCount,
								call.InstanceCount, call.FirstVertex, call.FirstIndex, call.FirstInstance))
							return true;
					}
				}
			}
		}
	}
	return false;
}

bool AppendResourceViewsForCommandList(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList, const DX12IaHashState &iaState,
	const std::wstring &indexResource,
	const std::vector<DX12CompiledVertexResourceBinding> &vertexResources,
	DX12ModIaReplacement *replacement, const DX12CustomComputeSession *computeSession)
{
	if (!device || !commandList || !replacement)
		return false;

	if (!indexResource.empty() && !MigotoIniCommandListUtils::EqualsI(indexResource, L"null"))
		EnsureLoadedResourceForCommandList(device, indexResource);
	for (const auto &item : vertexResources) {
		if (!MigotoIniCommandListUtils::EqualsI(item.resource, L"null") &&
			!DX12FindComputeVertexBuffer(commandList, computeSession, item.resource))
			EnsureLoadedResourceForCommandList(device, item.resource);
	}

	bool changed = false;
	if (!indexResource.empty()) {
		if (MigotoIniCommandListUtils::EqualsI(indexResource, L"null")) {
			replacement->indexBuffer = {};
			replacement->hasIndexBuffer = true;
			changed = true;
		} else {
			DX12IaResourceViewSnapshot snapshot;
			UINT64 byteOffset = 0;
			const DX12ComputeBufferSnapshot *sessionSnap = nullptr;
			if (computeSession && !computeSession->snapshots.empty()) {
				const auto stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(indexResource);
				const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(stripped) : stripped;
				const auto key = MigotoCommandVmUtils::ToLowerFast(resolved);
				if (const auto it = computeSession->snapshots.find(key); it != computeSession->snapshots.end() && it->second.resource)
					sessionSnap = &it->second;
			}
			if (sessionSnap) {
				snapshot.resource = sessionSnap->resource.Get();
				AddRefIaResourceViewSnapshot(&snapshot);
				byteOffset = sessionSnap->resourceOffset;
				snapshot.byteWidth = static_cast<UINT>((std::min)(sessionSnap->byteWidth, UINT64{UINT_MAX}));
				snapshot.format = sessionSnap->format;
				snapshot.stateBefore = sessionSnap->immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : sessionSnap->readState;
				snapshot.transitionToIa = !sessionSnap->immutableUpload && !(snapshot.stateBefore & D3D12_RESOURCE_STATE_INDEX_BUFFER);
			} else {
				DX12LoadedResourceSnapshotReadScope scope;
				SnapshotIaResourceViewForCommandList(indexResource, &snapshot);
				AddRefIaResourceViewSnapshot(&snapshot);
			}
			if (snapshot.resource) {
				if (snapshot.isPersistentUav) {
					replacement->AddUavIaBarrier(
						snapshot.resource, snapshot.stateBefore, D3D12_RESOURCE_STATE_INDEX_BUFFER);
				} else {
					ApplyIaResourceBarriers(commandList, snapshot, true);
					if (snapshot.transitionToIa)
						DX12NoteCopyBufferStateOnList(commandList, snapshot.resource, D3D12_RESOURCE_STATE_INDEX_BUFFER);
				}
				replacement->indexBuffer.BufferLocation = snapshot.resource->GetGPUVirtualAddress() + byteOffset;
				replacement->indexBuffer.SizeInBytes =
					snapshot.byteWidth;
				replacement->indexBuffer.Format =
					snapshot.format == DXGI_FORMAT_R16_UINT ||
					snapshot.format == DXGI_FORMAT_R32_UINT ?
					snapshot.format :
					(iaState.hasIndexBuffer && iaState.indexView.Format != DXGI_FORMAT_UNKNOWN ?
						iaState.indexView.Format : DXGI_FORMAT_R32_UINT);
				replacement->RetainResource(snapshot.resource);
				replacement->hasIndexBuffer = true;
				changed = true;
			}
			ReleaseIaResourceViewSnapshot(&snapshot);
		}
	}

	if (!vertexResources.empty()) {
		uint32_t minSlot = vertexResources.front().slot;
		uint32_t maxSlot = vertexResources.back().slot;
		if (maxSlot >= minSlot && maxSlot - minSlot < 32) {
			if (replacement->vertexBuffers.empty() ||
			    minSlot < replacement->vertexBufferStartSlot ||
			    maxSlot >= replacement->vertexBufferStartSlot + replacement->vertexBuffers.size()) {
				uint32_t oldStart = replacement->vertexBuffers.empty() ?
					minSlot : replacement->vertexBufferStartSlot;
				uint32_t oldEnd = replacement->vertexBuffers.empty() ?
					maxSlot : replacement->vertexBufferStartSlot +
						static_cast<uint32_t>(replacement->vertexBuffers.size()) - 1;
				uint32_t newStart = (std::min)(oldStart, minSlot);
				uint32_t newEnd = (std::max)(oldEnd, maxSlot);
				if (newEnd - newStart >= 32)
					return changed;

				std::vector<D3D12_VERTEX_BUFFER_VIEW> resized(newEnd - newStart + 1);
				for (size_t i = 0; i < replacement->vertexBuffers.size(); ++i) {
					uint32_t slot = replacement->vertexBufferStartSlot + static_cast<uint32_t>(i);
					resized[slot - newStart] = replacement->vertexBuffers[i];
				}
				replacement->vertexBufferStartSlot = newStart;
				replacement->vertexBuffers.swap(resized);
			}

			for (const auto &item : vertexResources) {
				if (item.slot >= 32)
					continue;
				if (MigotoIniCommandListUtils::EqualsI(item.resource, L"null")) {
					replacement->vertexBuffers[item.slot - replacement->vertexBufferStartSlot] = {};
					replacement->nullVertexBufferMask |= (1u << item.slot);
					changed = true;
					continue;
				}
				DX12IaResourceViewSnapshot snapshot;
				const DX12IaBufferHash *sourceSlot = FindIaVertexSlot(iaState, item.slot);
				UINT64 byteOffset = 0;
				if (auto *written = DX12FindComputeVertexBuffer(commandList, computeSession, item.resource)) {
					const UINT bufferStride = written->view.format == DXGI_FORMAT_UNKNOWN ? written->view.stride : 0;
					const UINT stride = bufferStride ? bufferStride : (sourceSlot ? sourceSlot->vertexView.StrideInBytes : 0);
					if (!written->view.resource || !stride || written->view.byteWidth > UINT_MAX || written->view.byteWidth % stride)
						continue;
					snapshot.resource = written->view.resource.Get();
					byteOffset = written->view.resourceOffset;
					snapshot.byteWidth = static_cast<UINT>(written->view.byteWidth);
					snapshot.stride = stride;
					snapshot.stateBefore = written->state;
					snapshot.transitionToIa = written->state != D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
					written->state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
				} else if (computeSession && !computeSession->snapshots.empty()) {
					const auto stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(item.resource);
					const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(stripped) : stripped;
					const auto snapKey = MigotoCommandVmUtils::ToLowerFast(resolved);
					const auto snapIt = computeSession->snapshots.find(snapKey);
					if (snapIt != computeSession->snapshots.end() && snapIt->second.resource) {
						const auto &snap = snapIt->second;
						const UINT stride = snap.stride ? snap.stride : (sourceSlot ? sourceSlot->vertexView.StrideInBytes : 0);
						if (!stride || snap.byteWidth > UINT_MAX)
							continue;
						snapshot.resource = snap.resource.Get();
						AddRefIaResourceViewSnapshot(&snapshot);
						byteOffset = snap.resourceOffset;
						snapshot.byteWidth = static_cast<UINT>(snap.byteWidth);
						snapshot.stride = stride;
						snapshot.stateBefore = snap.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : snap.readState;
						snapshot.transitionToIa = !snap.immutableUpload && !(snapshot.stateBefore & D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
					} else {
						DX12LoadedResourceSnapshotReadScope scope;
						SnapshotIaResourceViewForCommandList(item.resource, &snapshot);
						AddRefIaResourceViewSnapshot(&snapshot);
					}
				} else {
					DX12LoadedResourceSnapshotReadScope scope;
					SnapshotIaResourceViewForCommandList(item.resource, &snapshot);
					AddRefIaResourceViewSnapshot(&snapshot);
				}
				if (!snapshot.resource) {
					ReleaseIaResourceViewSnapshot(&snapshot);
					continue;
				}
				if (snapshot.isPersistentUav) {
					replacement->AddUavIaBarrier(
						snapshot.resource, snapshot.stateBefore, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
				} else {
					ApplyIaResourceBarriers(commandList, snapshot, false);
					if (snapshot.transitionToIa)
						DX12NoteCopyBufferStateOnList(commandList, snapshot.resource, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
				}
				D3D12_VERTEX_BUFFER_VIEW &view =
					replacement->vertexBuffers[item.slot - replacement->vertexBufferStartSlot];
				view.BufferLocation = snapshot.resource->GetGPUVirtualAddress() + byteOffset;
				view.SizeInBytes = snapshot.byteWidth;
				view.StrideInBytes = snapshot.stride ? snapshot.stride :
					(sourceSlot ? sourceSlot->vertexView.StrideInBytes : 0);
				replacement->nullVertexBufferMask &= ~(1u << item.slot);
				replacement->RetainResource(snapshot.resource);
								changed = true;
				ReleaseIaResourceViewSnapshot(&snapshot);
			}
		}
	}
	return changed;
}


bool ApplyPendingResourceViewsForCommandList(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12IaHashState &iaState,
	const std::vector<DX12PendingResourceViewRequest> &requests,
	DX12ModIaReplacement *replacement)
{
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModResourceViews))
		return false;
	bool changed = false;
	for (const DX12PendingResourceViewRequest &request : requests) {
		changed |= AppendResourceViewsForCommandList(
			device, commandList, iaState,
			request.indexResource, request.vertexResources, replacement);
	}
	return changed;
}


bool CommandListRuntimeEffectLocked(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const std::wstring &name)
{
	if (!snapshot)
		return true;
	auto it = snapshot->commandListRuntimeEffect.find(name);
	return it == snapshot->commandListRuntimeEffect.end() || it->second;
}


bool CommandListRuntimeEffectLocked(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const std::wstring &name,
	bool includePost)
{
	if (!snapshot)
		return true;
	const auto &effects = includePost ?
		snapshot->commandListPostRuntimeEffect :
		snapshot->commandListPreRuntimeEffect;
	if (!effects.empty()) {
		auto it = effects.find(name);
		return it == effects.end() || it->second;
	}
	return CommandListRuntimeEffectLocked(snapshot, name);
}



bool CommandListRuntimeEffect(
	const std::wstring &name, bool includePost)
{
	return CommandListRuntimeEffectLocked(
		LoadCommandExecutionRuntimeSnapshot(), name, includePost);
}


void AppendResolvedDescriptorPrefilterSectionIds(
	const std::vector<DX12TriggeredTextureOverride> &source,
	std::vector<uint32_t> *sectionIds)
{
	if (!sectionIds)
		return;
	for (const DX12TriggeredTextureOverride &triggered : source) {
		if (!triggered.config || !triggered.sectionId)
			continue;
		sectionIds->push_back(triggered.sectionId);
	}
}


bool HasPotentialResolvedDescriptorPrefilterCandidates(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t vertexCount,
	uint32_t indexCount)
{
	if (!snapshot.textureOverridesWithoutDrawContext.empty() ||
	    !snapshot.textureOverridesGenericDrawContext.empty())
		return true;
	if (indexCount) {
		auto indexed = snapshot.textureOverridesByIndexCount.find(indexCount);
		if (indexed != snapshot.textureOverridesByIndexCount.end() && !indexed->second.empty())
			return true;
	}
	if (vertexCount) {
		auto vertex = snapshot.textureOverridesByVertexCount.find(vertexCount);
		if (vertex != snapshot.textureOverridesByVertexCount.end() && !vertex->second.empty())
			return true;
	}
	return false;
}


void CollectResolvedDescriptorPrefilterSectionIds(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t vertexCount,
	uint32_t indexCount,
	std::vector<uint32_t> *sectionIds)
{
	if (!sectionIds)
		return;
	const auto indexed = (indexCount && !snapshot.textureOverridesByIndexCount.empty())
		? snapshot.textureOverridesByIndexCount.find(indexCount)
		: snapshot.textureOverridesByIndexCount.end();
	const auto vertex = (vertexCount && !snapshot.textureOverridesByVertexCount.empty())
		? snapshot.textureOverridesByVertexCount.find(vertexCount)
		: snapshot.textureOverridesByVertexCount.end();
	if (indexed == snapshot.textureOverridesByIndexCount.end() &&
		vertex == snapshot.textureOverridesByVertexCount.end()) {
		*sectionIds = snapshot.baseDescriptorPrefilterSectionIds;
		return;
	}
	*sectionIds = snapshot.baseDescriptorPrefilterSectionIds;
	if (indexed != snapshot.textureOverridesByIndexCount.end())
		AppendResolvedDescriptorPrefilterSectionIds(indexed->second, sectionIds);
	if (vertex != snapshot.textureOverridesByVertexCount.end())
		AppendResolvedDescriptorPrefilterSectionIds(vertex->second, sectionIds);
	std::sort(sectionIds->begin(), sectionIds->end());
	sectionIds->erase(std::unique(sectionIds->begin(), sectionIds->end()), sectionIds->end());
}


DX12IaHashState EmptyIaHashState()
{
	DX12IaHashState state = {};
	return state;
}


static void CurrentPoolFrameTiming(uint32_t &frameNo, float &frameTime)
{
	const auto timing = MigotoCommandVmUtils::frameTiming.load(std::memory_order_acquire);
	frameNo = timing.frameNumber >= 0.0f ? static_cast<uint32_t>(timing.frameNumber) : 0u;
	frameTime = timing.frameTime;
}

static Bunny::FileTexturePool *FindPoolRootLocked(const std::wstring &scopedPool, const std::wstring &name,
	UINT64 generation, std::wstring *outRootName = nullptr)
{
	if (generation != gReloadGeneration)
		return nullptr;
	auto found = gFileTexturePools.find(scopedPool);
	if (found == gFileTexturePools.end())
		found = gFileTexturePools.find(name);
	if (found == gFileTexturePools.end() || !found->second)
		return nullptr;
	auto *root = found->second->ResolveRoot();
	if (outRootName && root)
		*outRootName = root->name.empty() ? found->first : root->name;
	return root;
}

void DX12ResetPoolPerFrameLimits(const std::wstring &scopedPool, const std::wstring &fallbackPool)
{
	AcquireSRWLockExclusive(&gModLock);
	auto found = gFileTexturePools.find(scopedPool);
	if (found == gFileTexturePools.end())
		found = gFileTexturePools.find(fallbackPool);
	if (found != gFileTexturePools.end() && found->second) {
		if (auto *root = found->second->ResolveRoot())
			root->ResetAllSlotLimits();
	}
	ReleaseSRWLockExclusive(&gModLock);
}

bool DX12IsGeneralResourcePool(const Bunny::TexturePoolOperand &operand, UINT64 generation)
{
	if (operand.scopedPool.empty())
		return false;
	AcquireSRWLockShared(&gModLock);
	const auto *root = FindPoolRootLocked(operand.scopedPool, operand.name, generation);
	const bool general = root && !root->IsFileTextureTemplate();
	ReleaseSRWLockShared(&gModLock);
	return general;
}

bool DX12ResolveGeneralPoolSlotName(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
	MigotoCommandVmUtils::State &vm, UINT64 generation, bool write, bool physical,
	std::wstring &outResourceName, std::shared_ptr<Bunny::CommandFrameLimit> *outSlotLimit)
{
	outResourceName.clear();
	if (outSlotLimit)
		outSlotLimit->reset();
	if (operand.scopedPool.empty()) {
		outResourceName = operand.name;
		return !outResourceName.empty();
	}
	std::optional<size_t> staticSlot = operand.staticSlot;
	float id = 0.0f;
	if (!staticSlot) {
		auto context = vm.Context(iniNamespace);
		context.requireDeclaredVariables = true;
		using Parser = MigotoCommandVmUtils::ExpressionParser;
		Parser parser(operand.index, context, Parser::Mode::Validated);
		id = parser.Parse();
		if (!parser.ok)
			return false;
	}
	uint32_t frameNo = 0;
	float frameTime = 0.0f;
	CurrentPoolFrameTiming(frameNo, frameTime);
	AcquireSRWLockExclusive(&gModLock);
	std::wstring rootName;
	auto *root = FindPoolRootLocked(operand.scopedPool, operand.name, generation, &rootName);
	if (!root || !root->size) {
		ReleaseSRWLockExclusive(&gModLock);
		return false;
	}
	std::optional<size_t> slot = staticSlot;
	if (slot) {
		root->ExpireElements(frameNo);
		if (*slot >= root->size) {
			ReleaseSRWLockExclusive(&gModLock);
			return false;
		}
		root->PostponeExpiration(*slot, write, frameNo);
	} else {
		slot = root->SelectSlot(id, write, physical, frameNo, frameTime);
	}
	if (!slot) {
		if (write || !root->UsesMissingTemplate(id, physical, frameTime)) {
			ReleaseSRWLockExclusive(&gModLock);
			return false;
		}
		outResourceName = L"\x1f" + rootName + L"[template]";
		RegisterTexturePoolDefaultLocked(outResourceName, root->resource);
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	if (write) {
		root->SwitchElementType(*slot, Bunny::PoolElementType::Resource);
		if (root->IsFileTextureTemplate()) {
			if (const auto vit = root->views.find(*slot); vit != root->views.end())
				vit->second.Clear(root->resource.matchFormat);
		}
	}
	outResourceName = L"\x1f" + rootName + L"[" + std::to_wstring(*slot) + L"]";
	RegisterTexturePoolDefaultLocked(outResourceName, root->resource);
	if (outSlotLimit)
		*outSlotLimit = root->SlotFrameLimit(*slot);
	ReleaseSRWLockExclusive(&gModLock);
	return true;
}

static void ApplyPoolDirective(const Bunny::TexturePoolReference &ref, UINT64 generation)
{
	AcquireSRWLockExclusive(&gModLock);
	if (generation != gReloadGeneration) {
		ReleaseSRWLockExclusive(&gModLock);
		return;
	}
	auto findDirect = [&](const Bunny::TexturePoolOperand &op) -> std::shared_ptr<Bunny::FileTexturePool> {
		if (auto it = gFileTexturePools.find(op.scopedPool); it != gFileTexturePools.end())
			return it->second;
		if (auto it = gFileTexturePools.find(op.name); it != gFileTexturePools.end())
			return it->second;
		return {};
	};
	auto dst = findDirect(ref.destination);
	if (dst) {
		if (ref.directive == Bunny::PoolDirectiveKind::ResetPool) {
			dst->ResetPool(false);
		} else if (ref.directive == Bunny::PoolDirectiveKind::SetProxy) {
			if (auto src = findDirect(ref.source)) {
				src->PropagateFlags(dst->resource.bindFlagsMask, dst->resource.miscFlagsMask, nullptr);
				dst->SetSourcePool(src);
			}
		} else if (ref.directive == Bunny::PoolDirectiveKind::CopyMetadata) {
			if (auto src = findDirect(ref.source); src && src->ResolveRoot() != dst.get()) {
				dst->CopyMetadataFrom(*src);
				// Refresh a previously queried fallback declaration. DX11 keeps
				// instantiated resources and physical slots across metadata copies.
				const auto fallback = gModResources.find(L"\x1f" + dst->name + L"[template]");
				if (fallback != gModResources.end()) {
					fallback->second = dst->resource;
					fallback->second.name = fallback->second.section = fallback->first;
				}
			}
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
}

static std::optional<std::wstring> AccessTexturePoolSlot(const std::wstring &poolName, std::optional<size_t> slot,
	float id, bool write, std::shared_ptr<const DX12TextureView> &view, uint32_t &matchFormat, UINT64 generation, bool physical = false)
{
	std::shared_ptr<const DX12TextureView> retired;
	std::wstring file;
	uint32_t frameNo = 0;
	float frameTime = 0.0f;
	CurrentPoolFrameTiming(frameNo, frameTime);
	AcquireSRWLockExclusive(&gModLock);
	if (generation != gReloadGeneration) {
		ReleaseSRWLockExclusive(&gModLock);
		return {};
	}
	auto poolIt = gFileTexturePools.find(poolName);
	if (poolIt == gFileTexturePools.end() || !poolIt->second) {
		ReleaseSRWLockExclusive(&gModLock);
		return {};
	}
	auto &pool = *poolIt->second->ResolveRoot();
	const std::wstring rootName = pool.name.empty() ? poolName : pool.name;
	if (!slot)
		slot = pool.SelectSlot(id, write, physical, frameNo, frameTime);
	else {
		pool.ExpireElements(frameNo);
		if (*slot < pool.size)
			pool.PostponeExpiration(*slot, write, frameNo);
		else
			slot.reset();
	}
	if (write) {
		if (!slot) {
			ReleaseSRWLockExclusive(&gModLock);
			return {};
		}
		if (auto limit = pool.SlotFrameLimit(*slot); limit && !limit->Enter()) {
			ReleaseSRWLockExclusive(&gModLock);
			return {};
		}
		pool.SwitchElementType(*slot, Bunny::PoolElementType::Resource);
		const bool broadcast = pool.broadcast && pool.BroadcastReaches(*slot);
		auto &element = pool.views[*slot];
		if (physical) {
			element.physicalDestination = true;
			if (pool.staticDestinations)
				pool.staticDestinations->insert(*slot);
		}
		if (!physical || view || element.published || element.readTemplate || broadcast) {
			if (element.published)
				retired = std::move(*element.published);
			if (view) {
				element.published = view;
				element.matchFormat = matchFormat;
			} else
				element.Clear(broadcast ? pool.broadcastMatchFormat : pool.resource.matchFormat);
		}
	} else if (const auto *published = pool.ReadSlot(slot, matchFormat)) {
		view = *published;
	} else {
		if (!slot && !pool.UsesMissingTemplate(id, physical, frameTime)) {
			ReleaseSRWLockExclusive(&gModLock);
			return {};
		}
		if (slot)
			pool.views[*slot].readTemplate = true;
		file = L"\x1f" + rootName + L"[" + (slot ? std::to_wstring(*slot) : L"template") + L"]";
		RegisterTexturePoolDefaultLocked(file, pool.resource);
	}
	ReleaseSRWLockExclusive(&gModLock);
	return file;
}

static void ApplyWholeTexturePool(const Bunny::TexturePoolReference &ref, std::shared_ptr<const DX12TextureView> view,
	uint32_t matchFormat, UINT64 generation)
{
	std::vector<std::shared_ptr<const DX12TextureView>> retired;
	const auto &operand = ref.destination;
	AcquireSRWLockExclusive(&gModLock);
	auto *root = FindPoolRootLocked(operand.scopedPool, operand.name, generation);
	if (root) {
		auto &pool = *root;
		const bool reset = ref.source.name.empty();
		const bool preserve = !reset && ref.unlessNull && !view;
		for (auto &[index, element] : pool.views) {
			const bool reachable = pool.BroadcastReaches(index);
			if (!reset && !reachable)
				continue;
			const bool marked = pool.staticDestinations ? pool.staticDestinations->contains(index) :
				element.published.has_value() || element.physicalDestination;
			if (reset && !marked && !(reachable && pool.allDestinations))
				continue;
			if (!preserve) {
				if (element.published && *element.published)
					retired.push_back(std::move(*element.published));
				if (!reset && view)
					element.published.reset(); // The common broadcast owns the replacement.
				else if (element.readTemplate || element.published || (reachable && pool.broadcast))
					element.Clear(reachable && pool.broadcast ? pool.broadcastMatchFormat : pool.resource.matchFormat);
			}
			if (reset && pool.resetElementType)
				element.physicalDestination = false;
		}
		if (!preserve && (view || pool.broadcast)) {
			if (pool.broadcast && *pool.broadcast)
				retired.push_back(std::move(*pool.broadcast));
			if (view)
				pool.broadcastMatchFormat = matchFormat;
			pool.broadcast = std::move(view);
		}
		if (!reset)
			pool.allDestinations = true;
		else if (pool.resetElementType) {
			pool.allDestinations = false;
			if (pool.staticDestinations)
				pool.staticDestinations->clear();
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
}

static std::optional<std::wstring> ResolveTexturePoolOperand(const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, MigotoCommandVmUtils::State &vm, UINT64 generation, bool write,
	std::shared_ptr<const DX12TextureView> &view, uint32_t &matchFormat)
{
	if (operand.scopedPool.empty())
		return operand.name;
	AcquireSRWLockShared(&gModLock);
	std::wstring poolName;
	const auto *root = FindPoolRootLocked(operand.scopedPool, operand.name, generation, &poolName);
	const auto size = root ? root->size : 0;
	const bool keyed = root && (root->indexType == Bunny::PoolIndexType::Fifo || root->indexType == Bunny::PoolIndexType::Spatial);
	ReleaseSRWLockShared(&gModLock);
	if (!size)
		return {};
	auto slot = operand.staticSlot;
	float id = 0;
	if (!slot) {
		auto context = vm.Context(iniNamespace);
		context.requireDeclaredVariables = true;
		using Parser = MigotoCommandVmUtils::ExpressionParser;
		Parser parser(operand.index, context, Parser::Mode::Validated);
		id = parser.Parse();
		if (!parser.ok)
			return {};
		if (!keyed) {
			slot = migoto::RingPoolSlot(id, size);
			if (!slot)
				return std::wstring{};
		}
	}
	if (write && view && !keyed) {
		DX12CapturedTextureRange range;
		if (!view->resource || view->desc.Format == DXGI_FORMAT_UNKNOWN ||
			!range.Set(view->resource->GetDesc(), view->desc, view->gameAllocation))
			return {};
	}
	return AccessTexturePoolSlot(poolName, slot, id, write, view, matchFormat, generation);
}

struct TexturePoolRange {
	std::wstring name;
	uint32_t capacity;
	uint32_t first;
	uint32_t count;

	size_t PhysicalSlot(uint32_t offset) const
	{
		const size_t position = (uint64_t(first) + offset) % capacity;
		return *migoto::RingPoolSlot(static_cast<float>(position), capacity);
	}
};

static std::optional<TexturePoolRange> ResolveTexturePoolRange(const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, MigotoCommandVmUtils::State &vm, UINT64 generation)
{
	TexturePoolRange range{};
	AcquireSRWLockShared(&gModLock);
	std::wstring rootName;
	const auto *root = FindPoolRootLocked(operand.scopedPool, operand.name, generation, &rootName);
	if (root) {
		range.name = rootName;
		range.capacity = root->size;
	}
	ReleaseSRWLockShared(&gModLock);
	if (!range.capacity)
		return {};
	auto context = vm.Context(iniNamespace);
	context.requireDeclaredVariables = true;
	using Parser = MigotoCommandVmUtils::ExpressionParser;
	Parser first(operand.index, context, Parser::Mode::Validated);
	const double start = first.Parse();
	Parser last(operand.rangeEnd, context, Parser::Mode::Validated);
	const double end = last.Parse();
	const double count = std::trunc(end) - std::trunc(start) + 1;
	if (!first.ok || !last.ok || !std::isfinite(start) || !std::isfinite(end) || end < start ||
		end - start >= range.capacity || count < 1 || count > range.capacity)
		return {};
	range.first = static_cast<uint32_t>(*migoto::RingPoolSlot(static_cast<float>(start), range.capacity));
	range.count = static_cast<uint32_t>(count);
	return range;
}

static void CopyGeneralPoolSlot(const std::wstring &dstName, const std::wstring &srcName,
	bool isCopy, bool isCopyDesc, bool unlessNull, ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12CustomComputeSession *session, UINT64 generation, Bunny::ResourceCopyAdmission *admission,
	bool isResolveMsaa = false)
{
	if (dstName.empty())
		return;
	if (srcName.empty()) {
		// Null assignment binds an explicit null alias and clears GPU/snapshot backing for this slot.
		gResourceAliases.Add(dstName, L"null");
		AcquireSRWLockExclusive(&gModLock);
		if (const auto lit = gLoadedResources.find(dstName); lit != gLoadedResources.end()) {
			ReleaseLoadedResourceObjects(&lit->second);
			gLoadedResources.erase(lit);
		}
		ReleaseSRWLockExclusive(&gModLock);
		if (session)
			session->snapshots.erase(Bunny::IniDocumentText::ToLower(dstName));
		DX12ForgetRecordingBufferSnapshot(list, dstName);
		return;
	}
	// Check if source is a texture view first
	std::shared_ptr<const DX12TextureView> texView;
	uint32_t matchFormat = UINT32_MAX;
	const std::wstring resolvedSrc = gResourceAliases.Resolve(srcName);
	const auto texResult = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, resolvedSrc, texView, &matchFormat, &srcName);
	if (texResult == DX12NamedTextureResult::Resolved) {
		if (!texView && unlessNull)
			return;
		if (texView && (isCopy || isCopyDesc || isResolveMsaa) && device && list) {
			const auto op = isCopyDesc ? DX12GraphicsTextureSource::Operation::CopyDesc :
				(isResolveMsaa ? DX12GraphicsTextureSource::Operation::ResolveMsaa : DX12GraphicsTextureSource::Operation::Copy);
			texView = DX12DrawTextureCaptureUtils::Copy(device, list, *texView, generation, op, &dstName);
			if (!texView)
				return;
		}
		if (texView && admission && !admission->Enter())
			return;
		gResourceAliases.Remove(dstName);
		DX12DrawTextureCaptureUtils::Save(dstName, texView, generation, matchFormat);
		DX12ForgetRecordingBufferSnapshot(list, dstName);
		return;
	}
	if ((isCopy || isCopyDesc) && device && list && session) {
		// RecordBufferSnapshot removes the alias only after the copy succeeds.
		DX12CopyCustomComputeBuffer(device, list, dstName, resolvedSrc, *session, admission, nullptr, false, isCopyDesc);
		return;
	}
	if (admission && !admission->Enter())
		return;
	DX12ForgetRecordingBufferSnapshot(list, dstName);
	gResourceAliases.Add(dstName, resolvedSrc);
}

bool DX12ResolveGeneralPoolRangeNames(const Bunny::TexturePoolOperand &operand, const std::wstring &iniNamespace,
	MigotoCommandVmUtils::State &vm, UINT64 generation, bool write,
	std::vector<std::wstring> &outResourceNames,
	std::vector<std::shared_ptr<Bunny::CommandFrameLimit>> *outSlotLimits,
	std::vector<size_t> *outPhysicalSlots)
{
	outResourceNames.clear();
	if (outSlotLimits)
		outSlotLimits->clear();
	if (outPhysicalSlots)
		outPhysicalSlots->clear();
	const auto range = ResolveTexturePoolRange(operand, iniNamespace, vm, generation);
	if (!range)
		return false;
	uint32_t frameNo = 0;
	float frameTime = 0.0f;
	CurrentPoolFrameTiming(frameNo, frameTime);
	outResourceNames.resize(range->count);
	if (outSlotLimits)
		outSlotLimits->resize(range->count);
	if (outPhysicalSlots)
		outPhysicalSlots->resize(range->count);
	AcquireSRWLockExclusive(&gModLock);
	auto *root = FindPoolRootLocked(range->name, range->name, generation);
	if (!root || !root->size) {
		ReleaseSRWLockExclusive(&gModLock);
		outResourceNames.clear();
		if (outSlotLimits)
			outSlotLimits->clear();
		if (outPhysicalSlots)
			outPhysicalSlots->clear();
		return false;
	}
	root->ExpireElements(frameNo);
	for (uint32_t i = 0; i < range->count; ++i) {
		const size_t physSlot = range->PhysicalSlot(i);
		root->PostponeExpiration(physSlot, write, frameNo);
		if (write)
			root->SwitchElementType(physSlot, Bunny::PoolElementType::Resource);
		const std::wstring slotName = L"\x1f" + range->name + L"[" + std::to_wstring(physSlot) + L"]";
		RegisterTexturePoolDefaultLocked(slotName, root->resource);
		outResourceNames[i] = slotName;
		if (outSlotLimits)
			(*outSlotLimits)[i] = root->SlotFrameLimit(physSlot);
		if (outPhysicalSlots)
			(*outPhysicalSlots)[i] = physSlot;
	}
	ReleaseSRWLockExclusive(&gModLock);
	return true;
}

bool DX12ResolveFilePoolSingleForDump(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, MigotoCommandVmUtils::State &vm, UINT64 generation,
	std::shared_ptr<const DX12TextureView> &outView)
{
	outView.reset();
	uint32_t matchFormat = UINT32_MAX;
	const auto source = ResolveTexturePoolOperand(operand, iniNamespace, vm, generation, false, outView, matchFormat);
	if (!source)
		return false;
	if (!source->empty()) {
		const auto resolved = gResourceAliases.Resolve(*source);
		const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, resolved, outView);
		if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
			outView.reset();
	}
	if (outView && device && outView->device != device)
		outView.reset();
	return outView && outView->resource;
}

bool DX12ResolveFilePoolRangeForDump(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, MigotoCommandVmUtils::State &vm, UINT64 generation,
	std::vector<std::shared_ptr<const DX12TextureView>> &outViews,
	std::vector<size_t> *outPhysicalSlots)
{
	outViews.clear();
	if (outPhysicalSlots)
		outPhysicalSlots->clear();
	const auto range = ResolveTexturePoolRange(operand, iniNamespace, vm, generation);
	if (!range)
		return false;
	outViews.resize(range->count);
	if (outPhysicalSlots)
		outPhysicalSlots->resize(range->count);
	for (uint32_t i = 0; i < range->count; ++i) {
		const size_t physSlot = range->PhysicalSlot(i);
		if (outPhysicalSlots)
			(*outPhysicalSlots)[i] = physSlot;
		std::shared_ptr<const DX12TextureView> view;
		uint32_t matchFormat = UINT32_MAX;
		const auto file = AccessTexturePoolSlot(range->name, physSlot, 0.0f, false, view, matchFormat, generation, true);
		if (!file)
			return false;
		if (!file->empty()) {
			const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, *file, view);
			if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
				view.reset();
		}
		if (view && device && view->device != device)
			view.reset();
		outViews[i] = std::move(view);
	}
	return true;
}

static void ApplyWholeGeneralPool(const Bunny::TexturePoolReference &ref, const std::wstring &iniNamespace,
	MigotoCommandVmUtils::State &vm, ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12CustomComputeSession *session, UINT64 generation)
{
	std::wstring srcName;
	if (!ref.source.name.empty()) {
		if (!DX12ResolveGeneralPoolSlotName(ref.source, iniNamespace, vm, generation, false, false, srcName))
			return;
	}
	uint32_t frameNo = 0;
	float frameTime = 0.0f;
	CurrentPoolFrameTiming(frameNo, frameTime);
	std::wstring rootName;
	std::vector<std::wstring> dstSlotNames;
	std::vector<std::shared_ptr<Bunny::CommandFrameLimit>> slotLimits;
	AcquireSRWLockExclusive(&gModLock);
	auto *root = FindPoolRootLocked(ref.destination.scopedPool, ref.destination.name, generation, &rootName);
	if (root && root->size) {
		root->ExpireElements(frameNo);
		dstSlotNames.reserve(root->size);
		slotLimits.reserve(root->size);
		for (size_t i = 0; i < root->size; ++i) {
			if (!srcName.empty() && !root->BroadcastReaches(i))
				continue;
			root->PostponeExpiration(i, true, frameNo);
			root->SwitchElementType(i, Bunny::PoolElementType::Resource);
			const std::wstring slotRes = L"\x1f" + rootName + L"[" + std::to_wstring(i) + L"]";
			RegisterTexturePoolDefaultLocked(slotRes, root->resource);
			dstSlotNames.push_back(slotRes);
			slotLimits.push_back(root->SlotFrameLimit(i));
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
	for (size_t i = 0; i < dstSlotNames.size(); ++i) {
		Bunny::ResourceCopyAdmission slotAdm(slotLimits[i].get());
		CopyGeneralPoolSlot(dstSlotNames[i], srcName, ref.isCopy, ref.isCopyDesc, ref.unlessNull,
			device, list, session, generation, &slotAdm, ref.isResolveMsaa);
	}
}

static void CopyTexturePoolRange(const Bunny::CommandListAction &action, MigotoCommandVmUtils::State &vm,
	ID3D12Device *device, ID3D12GraphicsCommandList *list, DX12CustomComputeSession *session, UINT64 generation)
{
	const auto &ref = *action.poolReference;
	const auto source = ResolveTexturePoolRange(ref.source, action.iniNamespace, vm, generation);
	if (!source)
		return;
	const auto destination = ResolveTexturePoolRange(ref.destination, action.iniNamespace, vm, generation);
	if (!destination || source->count != destination->count)
		return;
	const bool general = DX12IsGeneralResourcePool(ref.source, generation) ||
		DX12IsGeneralResourcePool(ref.destination, generation) || ref.isCopy || ref.isCopyDesc || ref.isResolveMsaa;
	bool reverse = false;
	if (source->name == destination->name) {
		const auto distance = (uint64_t(destination->first) + source->capacity - source->first) % source->capacity;
		reverse = distance < source->count;
		if (!distance || (reverse && source->capacity - distance < source->count))
			return;
	}
	if (general) {
		uint32_t frameNo = 0;
		float frameTime = 0.0f;
		CurrentPoolFrameTiming(frameNo, frameTime);
		for (uint32_t i = 0; i < source->count; ++i) {
			const auto idx = reverse ? source->count - 1 - i : i;
			const size_t srcSlot = source->PhysicalSlot(idx);
			const size_t dstSlot = destination->PhysicalSlot(idx);
			std::wstring srcResName, dstResName;
			std::shared_ptr<Bunny::CommandFrameLimit> slotLimit;
			std::shared_ptr<const DX12TextureView> srcFilePoolView;
			uint32_t srcMatchFormat = UINT32_MAX;
			bool hasSrcFilePoolView = false;
			bool dstIsFileTex = false;
			AcquireSRWLockExclusive(&gModLock);
			auto *srcPool = FindPoolRootLocked(source->name, source->name, generation);
			auto *dstPool = FindPoolRootLocked(destination->name, destination->name, generation);
			if (srcPool && dstPool) {
				srcPool->ExpireElements(frameNo);
				dstPool->ExpireElements(frameNo);
				srcPool->PostponeExpiration(srcSlot, false, frameNo);
				dstPool->PostponeExpiration(dstSlot, true, frameNo);
				dstPool->SwitchElementType(dstSlot, Bunny::PoolElementType::Resource);
				dstIsFileTex = dstPool->IsFileTextureTemplate();
				if (srcPool->IsFileTextureTemplate()) {
					if (const auto *published = srcPool->ReadSlot(srcSlot, srcMatchFormat)) {
						srcFilePoolView = *published;
						hasSrcFilePoolView = true;
					}
				}
				srcResName = L"\x1f" + source->name + L"[" + std::to_wstring(srcSlot) + L"]";
				dstResName = L"\x1f" + destination->name + L"[" + std::to_wstring(dstSlot) + L"]";
				RegisterTexturePoolDefaultLocked(srcResName, srcPool->resource);
				RegisterTexturePoolDefaultLocked(dstResName, dstPool->resource);
				slotLimit = dstPool->SlotFrameLimit(dstSlot);
			}
			ReleaseSRWLockExclusive(&gModLock);
			if (srcResName.empty() || dstResName.empty())
				continue;
			Bunny::ResourceCopyAdmission slotAdm(slotLimit.get());
			if (hasSrcFilePoolView) {
				auto texView = srcFilePoolView;
				if ((!texView || !texView->resource) && ref.unlessNull)
					continue;
				if (texView && texView->resource && (ref.isCopy || ref.isCopyDesc || ref.isResolveMsaa) && device && list) {
					const auto op = ref.isCopyDesc ? DX12GraphicsTextureSource::Operation::CopyDesc :
						(ref.isResolveMsaa ? DX12GraphicsTextureSource::Operation::ResolveMsaa : DX12GraphicsTextureSource::Operation::Copy);
					texView = DX12DrawTextureCaptureUtils::Copy(device, list, *texView, generation, op, &dstResName);
					if (!texView)
						continue;
				}
				if (texView && texView->resource && !slotAdm.Enter())
					continue;
				if (dstIsFileTex) {
					AccessTexturePoolSlot(destination->name, dstSlot, 0, true, texView, srcMatchFormat, generation, true);
					gResourceAliases.Remove(dstResName);
					DX12ForgetRecordingBufferSnapshot(list, dstResName, true);
				} else {
					gResourceAliases.Remove(dstResName);
					DX12DrawTextureCaptureUtils::Save(dstResName, texView, generation, srcMatchFormat);
					DX12ForgetRecordingBufferSnapshot(list, dstResName, true);
				}
				continue;
			}
			CopyGeneralPoolSlot(dstResName, srcResName, ref.isCopy, ref.isCopyDesc, ref.unlessNull,
				device, list, session, generation, &slotAdm, ref.isResolveMsaa);
			if (dstIsFileTex) {
				std::shared_ptr<const DX12TextureView> copiedView;
				uint32_t copiedFmt = UINT32_MAX;
				const auto resolvedDst = gResourceAliases.HasAny() ? gResourceAliases.Resolve(dstResName) : dstResName;
				if (DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, resolvedDst, copiedView, &copiedFmt) ==
					DX12NamedTextureResult::Resolved && copiedView && copiedView->resource) {
					AccessTexturePoolSlot(destination->name, dstSlot, 0, true, copiedView, copiedFmt, generation, true);
				}
			}
		}
		return;
	}
	for (uint32_t i = 0; i < source->count; ++i) {
		const auto index = reverse ? source->count - 1 - i : i;
		std::shared_ptr<const DX12TextureView> view;
		uint32_t matchFormat = UINT32_MAX;
		const auto file = AccessTexturePoolSlot(source->name, source->PhysicalSlot(index), 0, false, view, matchFormat, generation, true);
		if (!file)
			return;
		if (!file->empty()) {
			const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, *file, view);
			if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
				continue;
		}
		if ((view && device && view->device != device) || (!view && ref.unlessNull))
			continue;
		if (!AccessTexturePoolSlot(destination->name, destination->PhysicalSlot(index), 0, true, view, matchFormat, generation, true))
			return;
	}
}

bool DX12CommandListExecutor::ReadPoolRangeTextureViews(const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, std::vector<std::shared_ptr<const DX12TextureView>> &outViews,
	std::vector<std::wstring> *outLabels)
{
	outViews.clear();
	if (outLabels)
		outLabels->clear();
	if (DX12IsGeneralResourcePool(operand, mReloadGeneration)) {
		std::vector<std::wstring> slotNames;
		if (!DX12ResolveGeneralPoolRangeNames(operand, iniNamespace, mVm, mReloadGeneration, false, slotNames))
			return false;
		outViews.resize(slotNames.size());
		if (outLabels)
			outLabels->resize(slotNames.size());
		for (size_t i = 0; i < slotNames.size(); ++i) {
			std::shared_ptr<const DX12TextureView> view;
			const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(slotNames[i]) : slotNames[i];
			const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(mDevice, mCommandList, mComputeSession.get(), resolved, view);
			if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
				view.reset();
			if (view && mDevice && view->device != mDevice)
				view.reset();
			outViews[i] = std::move(view);
			if (outLabels)
				(*outLabels)[i] = slotNames[i];
		}
		return true;
	}
	const auto range = ResolveTexturePoolRange(operand, iniNamespace, mVm, mReloadGeneration);
	if (!range)
		return false;
	outViews.resize(range->count);
	if (outLabels)
		outLabels->resize(range->count);
	for (uint32_t i = 0; i < range->count; ++i) {
		std::shared_ptr<const DX12TextureView> view;
		uint32_t matchFormat = UINT32_MAX;
		const auto file = AccessTexturePoolSlot(range->name, range->PhysicalSlot(i), 0, false, view, matchFormat, mReloadGeneration, true);
		if (!file)
			return false;
		if (!file->empty()) {
			const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(mDevice, mCommandList, mComputeSession.get(), *file, view);
			if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
				view.reset();
		}
		if (view && mDevice && view->device != mDevice)
			view.reset();
		outViews[i] = std::move(view);
		if (outLabels)
			(*outLabels)[i] = file->empty() ? range->name : *file;
	}
	return true;
}

bool DX12CommandListExecutor::WritePoolRangeTextureViews(const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, const std::vector<std::shared_ptr<const DX12TextureView>> &views, bool unlessNull)
{
	if (DX12IsGeneralResourcePool(operand, mReloadGeneration)) {
		std::vector<std::wstring> slotNames;
		std::vector<std::shared_ptr<Bunny::CommandFrameLimit>> slotLimits;
		if (!DX12ResolveGeneralPoolRangeNames(operand, iniNamespace, mVm, mReloadGeneration, true, slotNames, &slotLimits) ||
			slotNames.size() != views.size())
			return false;
		for (size_t i = 0; i < slotNames.size(); ++i) {
			auto view = views[i];
			if ((!view || !view->resource) && unlessNull)
				continue;
			if (view && mDevice && view->device != mDevice)
				continue;
			Bunny::ResourceCopyAdmission slotAdm(i < slotLimits.size() ? slotLimits[i].get() : nullptr);
			if (view && view->resource) {
				if (!slotAdm.Enter())
					continue;
				gResourceAliases.Remove(slotNames[i]);
				DX12DrawTextureCaptureUtils::Save(slotNames[i], view, mReloadGeneration);
				DX12ForgetRecordingBufferSnapshot(mCommandList, slotNames[i], true);
			} else if (!slotAdm.PreserveOnFailure()) {
				ClearNamedResourceBinding(slotNames[i]);
			}
		}
		return true;
	}
	const auto range = ResolveTexturePoolRange(operand, iniNamespace, mVm, mReloadGeneration);
	if (!range || range->count != views.size())
		return false;
	for (uint32_t i = 0; i < range->count; ++i) {
		auto view = views[i];
		if ((!view || !view->resource) && unlessNull)
			continue;
		if (view && mDevice && view->device != mDevice)
			continue;
		uint32_t matchFormat = UINT32_MAX;
		if (!AccessTexturePoolSlot(range->name, range->PhysicalSlot(i), 0, true, view, matchFormat, mReloadGeneration, true))
			return false;
	}
	return true;
}

bool DX12CommandListExecutor::ReadPoolSingleTextureView(const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, std::shared_ptr<const DX12TextureView> &outView, std::wstring *outLabel)
{
	outView.reset();
	if (DX12IsGeneralResourcePool(operand, mReloadGeneration)) {
		std::wstring slotName;
		if (!DX12ResolveGeneralPoolSlotName(operand, iniNamespace, mVm, mReloadGeneration, false, false, slotName))
			return false;
		const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(slotName) : slotName;
		const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(mDevice, mCommandList, mComputeSession.get(), resolved, outView);
		if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
			outView.reset();
		if (outView && mDevice && outView->device != mDevice)
			outView.reset();
		if (outLabel)
			*outLabel = slotName;
		return true;
	}
	uint32_t matchFormat = UINT32_MAX;
	const auto source = ResolveTexturePoolOperand(operand, iniNamespace, mVm, mReloadGeneration, false, outView, matchFormat);
	if (!source)
		return false;
	if (!source->empty()) {
		const auto resolved = gResourceAliases.Resolve(*source);
		const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(mDevice, mCommandList, mComputeSession.get(), resolved, outView);
		if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
			outView.reset();
	}
	if (outView && mDevice && outView->device != mDevice)
		outView.reset();
	if (outLabel)
		*outLabel = source->empty() ? operand.name : *source;
	return true;
}

bool DX12CommandListExecutor::WritePoolSingleTextureView(const Bunny::TexturePoolOperand &operand,
	const std::wstring &iniNamespace, const std::shared_ptr<const DX12TextureView> &view, bool unlessNull)
{
	if ((!view || !view->resource) && unlessNull)
		return true;
	if (DX12IsGeneralResourcePool(operand, mReloadGeneration)) {
		std::wstring slotName;
		std::shared_ptr<Bunny::CommandFrameLimit> slotLimit;
		if (!DX12ResolveGeneralPoolSlotName(operand, iniNamespace, mVm, mReloadGeneration, true, false, slotName, &slotLimit))
			return false;
		Bunny::ResourceCopyAdmission slotAdm(slotLimit.get());
		if (view && view->resource && !slotAdm.Enter())
			return true;
		DX12DrawTextureCaptureUtils::Save(slotName, view, mReloadGeneration);
		return true;
	}
	auto copyView = view;
	uint32_t matchFormat = UINT32_MAX;
	const auto dest = ResolveTexturePoolOperand(operand, iniNamespace, mVm, mReloadGeneration, true, copyView, matchFormat);
	return static_cast<bool>(dest);
}

static void ApplyTexturePoolReference(const Bunny::CommandListAction &action, MigotoCommandVmUtils::State &vm,
	ID3D12Device *device, ID3D12GraphicsCommandList *list, DX12CustomComputeSession *session,
	UINT64 generation, Bunny::ResourceCopyAdmission *admission)
{
	const auto &ref = *action.poolReference;
	if (ref.directive != Bunny::PoolDirectiveKind::None) {
		ApplyPoolDirective(ref, generation);
		return;
	}
	if (!ref.destination.rangeEnd.empty()) {
		CopyTexturePoolRange(action, vm, device, list, session, generation);
		return;
	}
	const bool generalOp = DX12IsGeneralResourcePool(ref.destination, generation) ||
		DX12IsGeneralResourcePool(ref.source, generation) || ref.isCopy || ref.isCopyDesc || ref.isResolveMsaa;
	if (generalOp && ref.destination.allSlots) {
		ApplyWholeGeneralPool(ref, action.iniNamespace, vm, device, list, session, generation);
		return;
	}
	if (generalOp && !ref.destination.allSlots) {
		std::wstring srcName;
		if (!ref.source.name.empty()) {
			if (!DX12ResolveGeneralPoolSlotName(ref.source, action.iniNamespace, vm, generation, false, false, srcName))
				return;
		}
		std::wstring dstName;
		std::shared_ptr<Bunny::CommandFrameLimit> slotLimit;
		if (!DX12ResolveGeneralPoolSlotName(ref.destination, action.iniNamespace, vm, generation, true, false, dstName, &slotLimit))
			return;
		Bunny::ResourceCopyAdmission slotAdm(slotLimit.get());
		Bunny::ResourceCopyAdmission *effectiveAdm = !ref.destination.scopedPool.empty() ? &slotAdm : admission;
		CopyGeneralPoolSlot(dstName, srcName, ref.isCopy, ref.isCopyDesc, ref.unlessNull,
			device, list, session, generation, effectiveAdm, ref.isResolveMsaa);
		return;
	}
	std::shared_ptr<const DX12TextureView> view;
	uint32_t matchFormat = UINT32_MAX;
	const auto source = ResolveTexturePoolOperand(ref.source, action.iniNamespace, vm, generation, false, view, matchFormat);
	if (!source || (view && device && view->device != device))
		return;
	if (!source->empty()) {
		const auto name = gResourceAliases.Resolve(*source);
		const auto state = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, name, view,
			ref.source.scopedPool.empty() ? &matchFormat : nullptr, &*source);
		if (state == DX12NamedTextureResult::OtherResource || state == DX12NamedTextureResult::Unavailable)
			return;
	}
	if (ref.destination.allSlots) {
		ApplyWholeTexturePool(ref, std::move(view), matchFormat, generation);
		return;
	}
	if (!view && ref.unlessNull && !ref.source.name.empty())
		return;
	const auto destination = ResolveTexturePoolOperand(ref.destination, action.iniNamespace, vm, generation, true, view, matchFormat);
	if (!destination || destination->empty())
		return;
	if (view && admission && !admission->Enter())
		return;
	if (!DX12DrawTextureCaptureUtils::Save(*destination, view, generation, matchFormat))
		return;
	const auto normalized = Bunny::IniDocumentText::ToLower(*destination);
	if (session)
		session->snapshots.erase(normalized);
	if (list)
		DX12ForgetRecordingBufferSnapshot(list, normalized, true);
}

bool DX12CommandListExecutor::HasAliasOrTextureView(const std::wstring &name)
{
	if (gResourceAliases.HasAny() && gResourceAliases.Resolve(name) != name)
		return true;
	// Saving a texture pins its current view and removes the name from the alias table.
	AcquireSRWLockShared(&gModLock);
	const auto found = gLoadedResources.find(name);
	const bool pinned = found != gLoadedResources.end() && found->second.primaryTextureView;
	ReleaseSRWLockShared(&gModLock);
	return pinned;
}

bool DX12CommandListExecutor::CanUseDrawLocalSavedCallerSrv(const std::wstring &name) const
{
	if (name.empty())
		return false;
	if (gResourceAliases.HasAny() && gResourceAliases.Resolve(name) != name)
		return false;
	if (mCommandList && DX12HasInputBufferSnapshot(mCommandList, name, mComputeSession.get()))
		return false;
	AcquireSRWLockShared(&gModLock);
	bool ok = true;
	if (const auto loaded = gLoadedResources.find(name); loaded != gLoadedResources.end()) {
		const auto &r = loaded->second;
		if (r.primaryTextureView || r.drawSrvTextureResource || r.resource ||
			r.uavResource || r.srvResource || r.soBuffer)
			ok = false;
	}
	if (ok) {
		if (const auto cfgIt = gModResources.find(name); cfgIt != gModResources.end()) {
			const auto &c = cfgIt->second;
			if (!c.filename.empty() || !c.data.empty() || !c.type.empty() ||
				c.hasByteWidth || c.hasStride || c.hasArraySize || c.recordingComputeResource)
				ok = false;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return ok;
}

// A named texture reference keeps the current view even if the source name is rebound.
bool DX12CommandListExecutor::AssignNamedReference(const Bunny::CommandListAction &action, ID3D12Device *device,
	ID3D12GraphicsCommandList *list, DX12CustomComputeSession *session, std::optional<UINT64> generation,
	Bunny::ResourceCopyAdmission *admission, MigotoCommandVmUtils::State *vm, bool *outCacheableAliasOnly)
{
	if (outCacheableAliasOnly)
		*outCacheableAliasOnly = false;
	const auto current = generation.value_or(DX12ModGetReloadGenerationFast());
	if (action.poolReference) {
		if (!vm)
			return false;
		ApplyTexturePoolReference(action, *vm, device, list, session, current, admission);
		return true;
	}
	const auto reference = action.preparedResourceReference ? action.preparedResourceReference :
		Bunny::MigotoCommandListParserText::PrepareNamedReference(action.resource, action.value, action.iniNamespace);
	if (!reference)
		return false;
	const bool clear = reference->target.empty();
	const auto name = clear ? std::wstring{} : gResourceAliases.Resolve(reference->target);
	std::shared_ptr<const DX12TextureView> view;
	uint32_t matchFormat = UINT32_MAX;
	const auto result = clear ? DX12NamedTextureResult::Resolved :
		DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, name, view, &matchFormat, &reference->target);
	if (result == DX12NamedTextureResult::Unavailable)
		return true;
	bool cacheableAliasOnly = false;
	if (result != DX12NamedTextureResult::OtherResource) {
		if (!clear && !view && reference->unlessNull)
			return true;
		if (view && view->resource && admission && !admission->Enter())
			return true;
		if (!DX12DrawTextureCaptureUtils::Save(action.resource, view, current, matchFormat))
			return true;
	} else {
		// Unlimited aliases retain their lazy binding. A limited destination must distinguish
		// a real buffer from an empty source before it claims an assignment.
		const bool limited = admission && admission->limit;
		const bool checkSource = limited || (device && list && HasAliasOrTextureView(action.resource));
		bool nullSource = false;
		const bool available = checkSource && DX12NamedBufferReferenceExists(device, list, name, session, &nullSource);
		// An undeclared source cannot replace an existing binding. A live transient buffer needs no section.
		if (checkSource && !limited && !available && !nullSource && !DX12NamedResourceDeclared(nullptr, name, {}, false))
			return true;
		const bool exists = limited ? available : !nullSource &&
			(!reference->unlessNull || (list && DX12CustomComputeBufferSnapshotSize(list, name, session)) ||
			 (session && !session->writtenTextures.empty() && session->writtenTextures.contains(MigotoCommandVmUtils::ToLowerFast(name))) ||
			 EnsureLoadedResourceForCommandList(device, name));
		if (!exists) {
			if (reference->unlessNull) {
				if (outCacheableAliasOnly && !limited)
					*outCacheableAliasOnly = true;
				return true;
			}
			if (!DX12DrawTextureCaptureUtils::Save(action.resource, {}, current))
				return true;
		} else {
			if (limited && !admission->Enter())
				return true;
			// A self-reference keeps the current binding and its snapshot after quota admission.
			if (!_wcsicmp(reference->target.c_str(), action.resource.c_str())) {
				if (outCacheableAliasOnly && !limited)
					*outCacheableAliasOnly = true;
				return true;
			}
			const auto properties = DX12MatchFormatSnapshot();
			const bool publishFormat = properties &&
				(checkSource ? available : DX12NamedBufferReferenceExists(device, list, name, session));
			if (publishFormat)
				matchFormat = DX12NamedMatchFormat(device, list, session, reference->target);
			AcquireSRWLockExclusive(&gModLock);
			if (current != gReloadGeneration || (publishFormat && gResourceAliases.Resolve(reference->target) != name)) {
				ReleaseSRWLockExclusive(&gModLock);
				return true;
			}
			gResourceAliases.AddNormalized(reference->normalizedName, reference->target);
			if (publishFormat) {
				Bunny::DX12ResourceAliasStore::RecordObserverMatchFormat(reference->normalizedName, matchFormat);
				properties->SetMatchFormat(reference->normalizedName, matchFormat);
			}
			ReleaseSRWLockExclusive(&gModLock);
			if (!limited)
				cacheableAliasOnly = true;
		}
	}
	bool erasedSnapshot = false;
	if (session && !session->snapshots.empty())
		erasedSnapshot |= session->snapshots.erase(reference->normalizedName) != 0;
	if (list)
		erasedSnapshot |= DX12ForgetRecordingBufferSnapshot(list, reference->normalizedName, true);
	if (outCacheableAliasOnly)
		*outCacheableAliasOnly = cacheableAliasOnly && !erasedSnapshot;
	return true;
}

// Run a named command list against the supplied recording and replacement state.
bool RunNamedCommandList(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	const std::wstring &name,
	DX12ModIaReplacement *replacement,
	std::vector<DX12PendingResourceViewRequest> *pendingResourceViews)
{
	if (!device || !commandList || !replacement)
		return false;
	if (!CommandListRuntimeEffect(name, true)) {
		DX12_LOG_FLUSH_DEBUG("DX12PresentDiag",
			"event=run_named_skip name=%S reason=no_runtime_effect", name.c_str());
		return false;
	}

	DX12_LOG_FLUSH_DEBUG("DX12PresentDiag",
		"event=run_named_enter name=%S", name.c_str());
	DX12MarkStage("run_named_list");
	DX12IaHashState emptyIa = EmptyIaHashState();
	DX12CommandListExecutor executor(
		device, commandList, emptyIa, {},
		replacement, pendingResourceViews);
	executor.RunNamedRootBothPhases(name);
#if DX12_TIMING_BUILD
	if (DX12DiagLog::DebugEnabled()) {
		const MigotoCommandVmUtils::ExpressionContext vmProbeContext;
		DX12_LOG_FLUSH("DX12PresentDiag",
			"event=run_named name=%S changed=%d vm_menu=%.3f vm_draw=%.3f vm_ts=%.3f",
			name.c_str(), executor.Changed() ? 1 : 0,
			MigotoCommandVmUtils::LookupVariable(vmProbeContext, L"$ssmtui_menu"),
			MigotoCommandVmUtils::LookupVariable(vmProbeContext, L"$ssmtui_draw"),
			MigotoCommandVmUtils::LookupVariable(vmProbeContext, L"$ssmtui_ts"));
	}
#endif
	return executor.Changed();
}


#if DX12_TIMING_BUILD
// TIMING-build key diagnostics: one line per hotkey press edge (with the
// condition verdict) plus a frame-boundary snapshot of $active0/$swapkey0
// whenever either changes, so hotkey gating questions are answerable from
// d3d12_log.txt. Compiled out of regular Release builds.
static void DX12KeyPressDiagSink(
	const wchar_t *section, const wchar_t *keyText, int type,
	const wchar_t *direction, const wchar_t *conditionText,
	int conditionActive, const wchar_t *variablesState)
{
	DX12MarkStage("key_press_sink");
	DX12_LOG("DX12KeyDiag",
		"event=press section=%S key=%S type=%d direction=%S conditionText=%S condition=%d vars=%S",
		section ? section : L"", keyText ? keyText : L"", type,
		direction ? direction : L"", conditionText ? conditionText : L"",
		conditionActive, variablesState ? variablesState : L"");
}

static void DX12TraceFrameKeyVariables()
{
	static double lastActive0 = -1.0;
	static double lastSwapkey0 = -1.0;
	static LONG framesSinceLastTrace = 0;
	MigotoCommandVmUtils::ExpressionContext context;
	const double active0 =
		MigotoCommandVmUtils::LookupVariable(context, L"$active0");
	const double swapkey0 =
		MigotoCommandVmUtils::LookupVariable(context, L"$swapkey0");
	++framesSinceLastTrace;
	// Log when either value changes or roughly every 4 seconds so steady
	// states stay visible in the log.
	if (active0 == lastActive0 && swapkey0 == lastSwapkey0 &&
	    framesSinceLastTrace < 240)
		return;
	framesSinceLastTrace = 0;
	lastActive0 = active0;
	lastSwapkey0 = swapkey0;
	DX12_LOG("DX12KeyDiag",
		"event=frame_vars active0=%g swapkey0=%g", active0, swapkey0);
}
#endif


void DX12ModCaptureFrameKeyboard(std::optional<DX12FrameInput> &input, bool (*readKey)(int))
{
	if (!input)
		return;
	std::lock_guard lock(gKeyFrameMutex);
	if (input->generation != gReloadGeneration)
		return;
	auto &sample = input->keyboard.emplace();
	sample.tick = GetTickCount64();
	if (!readKey)
		readKey = DX12HuntingHotkeys::KeyDown;
	migoto::VirtualKeySnapshot keyboard;
	const auto observe = [&](int vk) {
		const bool down = readKey(vk);
		if (static_cast<unsigned>(vk) < sample.down.size())
			sample.down.set(vk, down);
		return down;
	};
	const auto down = [&](int vk) { return Bunny::MigotoKeyBindingUtils::ReadCombinedKey(keyboard, observe, vk); };
	for (const auto &binding : gKeyBindings)
		if (!migoto::InputBindingSuppressed(input->blocked, binding.inputScope))
			for (const auto &trigger : binding.triggers)
				trigger.combination.Active(down, input->controllers);
}

void DX12ModProcessIdleFrameKeys(IDXGISwapChain *swapChain, const std::optional<DX12FrameInput> &input)
{
	DX12UploadChannelDrainCompleted();
	if (!DX12RuntimeState::IsModsMasterEnabled())
		return;
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModKeys)) {
		if (MigotoCommandVmUtils::PersistDirty())
			DX12UserConfigSave::TickAutosave();
		return;
	}
	if (gHasKeyBindings.load(std::memory_order_acquire) || DX12ModHasPresets())
		DX12VmFrameVariablesUtils::UpdateForSwapChain(swapChain);
	else if (!MigotoCommandVmUtils::PersistDirty())
		return;
	ProcessDx12KeyBindingsForFrame(swapChain, input);
}

void ProcessDx12KeyBindingsForFrame(IDXGISwapChain *swapChain, const std::optional<DX12FrameInput> &input)
{
	DX12UploadChannelDrainCompleted();
	if (!DX12RuntimeState::IsModsMasterEnabled())
		return;
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModKeys)) {
		if (MigotoCommandVmUtils::PersistDirty())
			DX12UserConfigSave::TickAutosave();
		return;
	}
#if DX12_TIMING_BUILD
	// Register the key diagnostics sink lazily on the first frame so it is
	// armed after the log file is already open.
	{
		static const bool registered = []() {
			Bunny::MigotoKeyBindingUtils::SetKeyPressSink(DX12KeyPressDiagSink);
			return true;
		}();
		(void)registered;
	}
#endif
	{
		std::unique_lock lock(gKeyFrameMutex, std::defer_lock);
		if (DX12ModHasPresets())
			lock.lock(); // Each real Present must consume its signals, even during input injection.
		if ((lock || lock.try_lock()) && gLoaded) {
			MarkFrameBoundaryStage("key_bindings_locked");
			const auto run = [swapChain](const std::wstring &name, bool post) {
				DX12CommandListExecutor::RunKeyCommandPhase(name, post, 0, swapChain);
			};
			const auto sampled = input && input->generation == gReloadGeneration && input->keyboard ? &*input->keyboard : nullptr;
			const auto clock = [sampled] { return gKeyFrame.ObserveTime(sampled ? sampled->tick : GetTickCount64()); };
			const auto keyDown = [sampled](int vk) {
				return sampled ? (static_cast<unsigned>(vk) < sampled->down.size() && sampled->down.test(vk)) : DX12HuntingHotkeys::KeyDown(vk);
			};
			const auto presets = [&] { Bunny::UpdatePresets(gPresets, gKeyFrame, run, clock); };
			if (input && input->generation == gReloadGeneration) {
				migoto::VirtualKeySnapshot preSeeded;
				const bool hasPreSeeded = !sampled &&
					DX12HuntingHotkeys::ConsumePresentSnapshot(preSeeded, DX12RuntimeState::GetPresentCount());
				Bunny::MigotoKeyBindingUtils::ProcessBindings(gKeyBindings, gKeyFrame, keyDown, input->controllers,
					run, clock, input->blocked, presets,
					DX12HuntingHotkeys::Instance().OptimizeHotkeyDispatch(),
					hasPreSeeded ? &preSeeded : nullptr);
			} else {
				// Blocked or pre-reload input cannot deliver edges. Presets and transitions still advance.
				presets();
				if (!gKeyFrame.pending.empty())
					gKeyFrame.Update(clock());
			}
			MarkFrameBoundaryStage("key_bindings_done");
		}
	}
	MarkFrameBoundaryStage("key_actions_done");
	// Writes triggered by command lists (UI panels, shader overrides) also land
	// in the global table during this frame, so the flush belongs at the frame
	// boundary - the same place DX11's Present hook autosaves from.
	DX12UserConfigSave::TickAutosave();
	MarkFrameBoundaryStage("user_config_autosave_done");
#if DX12_TIMING_BUILD
	DX12TraceFrameKeyVariables();
#endif
	MarkFrameBoundaryStage("key_vars_traced");
}


void AppendShaderOverrideForHashLocked(
	uint64_t hash, std::vector<const Bunny::ShaderOverrideConfig*> *configs,
	std::unordered_set<std::wstring> *seen)
{
	if (!hash || !configs || !seen)
		return;
	auto it = gShaderOverrides.find(hash);
	if (it == gShaderOverrides.end())
		return;
	if (!seen->insert(it->second.section).second)
		return;
	configs->push_back(&it->second);
}

bool DX12ModExecuteInlineCustomDraw(
	ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement::DrawCall::InlineCustomDrawOp &op)
{
	if (!commandList || !op.drawCount || !op.instanceCount)
		return false;
	auto *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!state)
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (FAILED(commandList->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return false;

	const bool inRenderPass = state->inRenderPass;
	const UINT64 generation = gDX12CallerOutputGeneration.load(std::memory_order_acquire);
	const DX12OutputViews *callerViews = (!inRenderPass && generation) ? state->callerOutputs.RestorableViews(generation) : nullptr;
	DX12OutputViews fallbackViews{};
	if (!inRenderPass && (!callerViews || (callerViews->colorCount == 0 && !callerViews->depth.ptr)) &&
		(state->omColorTargetCount > 0 || state->omDsv.ptr)) {
		fallbackViews.colorCount = (std::min<UINT>)(state->omColorTargetCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
		for (UINT i = 0; i < fallbackViews.colorCount; ++i)
			fallbackViews.colors[i] = state->omRtvs[i];
		fallbackViews.depth = state->omDsv;
		callerViews = &fallbackViews;
	}
	if (inRenderPass) {
		if (state->renderPassColorTargetCount == 0 && !state->hasDepthStencilBound)
			return false;
	} else if (!callerViews || (callerViews->colorCount == 0 && !callerViews->depth.ptr)) {
		return false;
	}

	auto *tableHeap = Bunny::DX12CustomShaderTableHeap::ForDevice(device.Get());
	if (!tableHeap)
		return false;

	const auto makeTypedDsvFormat = [](DXGI_FORMAT fmt) -> DXGI_FORMAT {
		switch (fmt) {
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
		case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
		case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		default: return fmt;
		}
	};

	const auto meta = state->callerOutputs.Metadata();
	bool hasGamePsoDesc = false;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gamePsoDesc{};
	if (ID3D12PipelineState *pso = state->GamePipeline()) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		auto found = gPsoRecords.find(pso);
		if (found != gPsoRecords.end() && found->second.kind == DX12PsoKind::Graphics) {
			gamePsoDesc = found->second.graphicsDesc;
			hasGamePsoDesc = true;
		}
		ReleaseSRWLockShared(&gModLock);
	}

	UINT numRenderTargets = 0;
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> rtvHandles{};
	std::array<DXGI_FORMAT, 8> rtvFormats{};
	rtvFormats.fill(DXGI_FORMAT_UNKNOWN);
	D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle{};
	DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
	UINT fallbackWidth = 0;
	UINT fallbackHeight = 0;

	auto resolveOutputSlot = [&](UINT slot, SIZE_T handlePtr, bool isDsv) -> DXGI_FORMAT {
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
		const size_t metaIdx = isDsv ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : slot;
		if (meta && metaIdx < meta->size() && (*meta)[metaIdx].tracked) {
			const auto &m = (*meta)[metaIdx];
			if (m.descriptor.viewFormat)
				fmt = static_cast<DXGI_FORMAT>(m.descriptor.viewFormat);
			if (m.retainedResource) {
				const auto desc = m.retainedResource->GetDesc();
				if (fmt == DXGI_FORMAT_UNKNOWN)
					fmt = isDsv ? makeTypedDsvFormat(desc.Format) : Bunny::DX12CustomShaderSurfaceCache::MakeTypedRtvFormat(desc.Format);
				if (fallbackWidth == 0 && desc.Width > 0) {
					fallbackWidth = static_cast<UINT>(desc.Width);
					fallbackHeight = desc.Height;
				}
			}
		}
		if ((fmt == DXGI_FORMAT_UNKNOWN || fallbackWidth == 0) && handlePtr) {
			DX12DescriptorSummary lightSummary{};
			const char *wantKind = isDsv ? "DSV" : "RTV";
			if (DX12LookupLightOutputView(handlePtr, &lightSummary) && lightSummary.kind == wantKind) {
				if (fmt == DXGI_FORMAT_UNKNOWN && lightSummary.viewFormat != 0)
					fmt = static_cast<DXGI_FORMAT>(lightSummary.viewFormat);
				if (lightSummary.resource && DX12RetainResource(lightSummary.resource)) {
					const auto desc = lightSummary.resource->GetDesc();
					if (fmt == DXGI_FORMAT_UNKNOWN)
						fmt = isDsv ? makeTypedDsvFormat(desc.Format) : Bunny::DX12CustomShaderSurfaceCache::MakeTypedRtvFormat(desc.Format);
					if (fallbackWidth == 0 && desc.Width > 0) {
						fallbackWidth = static_cast<UINT>(desc.Width);
						fallbackHeight = desc.Height;
					}
					DX12ReleaseRetainedResource(lightSummary.resource);
				}
			}
		}
		if (fmt == DXGI_FORMAT_UNKNOWN && hasGamePsoDesc) {
			if (isDsv)
				fmt = gamePsoDesc.DSVFormat;
			else if (slot < gamePsoDesc.NumRenderTargets)
				fmt = gamePsoDesc.RTVFormats[slot];
		}
		return fmt;
	};

	if (inRenderPass) {
		numRenderTargets = (std::min<UINT>)(state->renderPassColorTargetCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
		for (UINT s = 0; s < numRenderTargets; ++s) {
			const SIZE_T handlePtr = (s == 0) ? state->renderPassFirstRtv.ptr : 0;
			rtvFormats[s] = resolveOutputSlot(s, handlePtr, false);
			if (rtvFormats[s] == DXGI_FORMAT_UNKNOWN && s == 0)
				rtvFormats[s] = DXGI_FORMAT_R16G16B16A16_FLOAT;
		}
		if (state->hasDepthStencilBound)
			dsvFormat = resolveOutputSlot(0, state->renderPassDsv.ptr, true);
	} else {
		const UINT rawCount = (std::min<UINT>)(callerViews->colorCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
		for (UINT s = 0; s < rawCount; ++s) {
			rtvHandles[s] = callerViews->colors[s];
			if (rtvHandles[s].ptr) {
				rtvFormats[s] = resolveOutputSlot(s, rtvHandles[s].ptr, false);
				if (rtvFormats[s] == DXGI_FORMAT_UNKNOWN)
					rtvFormats[s] = DXGI_FORMAT_R16G16B16A16_FLOAT;
				numRenderTargets = s + 1;
			}
		}
		const D3D12_CPU_DESCRIPTOR_HANDLE nullRtv = tableHeap->NullRtvHandle();
		for (UINT s = 0; s < numRenderTargets; ++s) {
			if (!rtvHandles[s].ptr) {
				rtvHandles[s] = nullRtv;
				rtvFormats[s] = DXGI_FORMAT_UNKNOWN;
			}
		}
		if (callerViews->depth.ptr) {
			dsvHandle = callerViews->depth;
			dsvFormat = resolveOutputSlot(0, dsvHandle.ptr, true);
		}
	}

	const auto pipeline = Bunny::DX12CustomShaderPipelineCache::EnsurePipelineEx(
		device.Get(), op.spec, numRenderTargets, rtvFormats, dsvFormat, op.spec.HasStreamOutputConfig());
	ID3D12RootSignature *sharedRootSignature = pipeline.rootLayout.hasRootConstants
		? Bunny::DX12CustomShaderPipelineCache::EnsureRootSignatureWithConstants(device.Get())
		: Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device.Get());
	ID3D12RootSignature *rootSignature = pipeline.rootSignature ? pipeline.rootSignature : sharedRootSignature;
	if (!rootSignature || !pipeline.state) {
		DX12_LOG_FLUSH("DX12InlineCustomDraw",
			"status=pipeline_unavailable section=%S numRts=%u rt0=%d dsv=%d",
			op.spec.section.c_str(), numRenderTargets, static_cast<int>(rtvFormats[0]), static_cast<int>(dsvFormat));
		return false;
	}
	const D3D12_CPU_DESCRIPTOR_HANDLE defaultSrv = tableHeap->Default2DSrv();
	if (!defaultSrv.ptr)
		return false;

	constexpr UINT kSlots = Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount;
	const UINT totalDescriptors = (pipeline.rootLayout.extended && pipeline.rootLayout.totalDescriptors > kSlots)
		? pipeline.rootLayout.totalDescriptors : kSlots;
	D3D12_CPU_DESCRIPTOR_HANDLE visibleCpu{};
	D3D12_GPU_DESCRIPTOR_HANDLE visibleGpu{};
	ID3D12DescriptorHeap *visibleHeap = nullptr;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> retainedVisibleHeap;
	UINT increment = 0;
	if (!DX12AllocateInheritedComputeTable(
			device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, totalDescriptors,
			visibleCpu, visibleGpu, increment, visibleHeap, &retainedVisibleHeap) || !visibleHeap) {
		return false;
	}

	DX12ModFlushDrawSrvReplacement(commandList);
	DX12InternalReplayScope replay;

	// Upload transient per-draw IniParams Texture1D when referenced by the inline shader.
	const int registerIndex = op.spec.iniParamsRegister;
	const bool hasParams = registerIndex >= 0 &&
		static_cast<size_t>(registerIndex) < pipeline.floatTextures1D.size() &&
		pipeline.floatTextures1D.test(registerIndex) &&
		!op.iniParams.empty();
	D3D12_CPU_DESCRIPTOR_HANDLE iniParamsCpu{};
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> iniSrvHeap;
	if (hasParams) {
		const UINT iniWidth = (std::max)(
			Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count(),
			static_cast<UINT>((std::min)(op.iniParams.size() / 4u, size_t{Bunny::DX12CustomShaderRegisters::kMaxIniParamsFloat4Count})));
		const UINT iniBytes = iniWidth * 16u;
		D3D12_RESOURCE_DESC texDesc{};
		texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		texDesc.Width = iniWidth;
		texDesc.Height = 1;
		texDesc.DepthOrArraySize = 1;
		texDesc.MipLevels = 1;
		texDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		texDesc.SampleDesc.Count = 1;
		texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

		Microsoft::WRL::ComPtr<ID3D12Resource> iniTex;
		bool iniReady = false;
		if (!inRenderPass) {
			D3D12_HEAP_PROPERTIES defHeap{};
			defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
			if (SUCCEEDED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&iniTex))) && iniTex) {
				D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
				UINT numRows = 0;
				UINT64 rowBytes = 0, totalBytes = 0;
				device->GetCopyableFootprints(&texDesc, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);
				D3D12_HEAP_PROPERTIES upHeap{};
				upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
				D3D12_RESOURCE_DESC upDesc{};
				upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				upDesc.Width = totalBytes;
				upDesc.Height = 1;
				upDesc.DepthOrArraySize = 1;
				upDesc.MipLevels = 1;
				upDesc.SampleDesc.Count = 1;
				upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				Microsoft::WRL::ComPtr<ID3D12Resource> upBuf;
				if (SUCCEEDED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
						D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf))) && upBuf) {
					void *mapped = nullptr;
					if (SUCCEEDED(upBuf->Map(0, nullptr, &mapped)) && mapped) {
						std::memset(mapped, 0, static_cast<size_t>(totalBytes));
						std::memcpy(mapped, op.iniParams.data(),
							(std::min)(static_cast<size_t>(iniBytes), op.iniParams.size() * sizeof(float)));
						upBuf->Unmap(0, nullptr);
						D3D12_TEXTURE_COPY_LOCATION srcLoc{ upBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
						srcLoc.PlacedFootprint = fp;
						D3D12_TEXTURE_COPY_LOCATION dstLoc{ iniTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
						commandList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { iniTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
							D3D12_RESOURCE_STATE_COPY_DEST,
							D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
						commandList->ResourceBarrier(1, &b);
						DX12RetainRecordedPipelineObject(commandList, state, upBuf.Get());
						DX12RetainRecordedPipelineObject(commandList, state, iniTex.Get());
						iniReady = true;
					}
				}
			}
		} else {
			D3D12_HEAP_PROPERTIES custHeap = device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_UPLOAD);
			if (SUCCEEDED(device->CreateCommittedResource(&custHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
					D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
					nullptr, IID_PPV_ARGS(&iniTex))) && iniTex) {
				std::vector<float> padded(size_t(iniWidth) * 4u, 0.0f);
				std::memcpy(padded.data(), op.iniParams.data(),
					(std::min)(padded.size(), op.iniParams.size()) * sizeof(float));
				const D3D12_RANGE emptyRead{ 0, 0 };
				if (SUCCEEDED(iniTex->Map(0, &emptyRead, nullptr))) {
					const HRESULT writeHr = iniTex->WriteToSubresource(0, nullptr, padded.data(), iniBytes, iniBytes);
					iniTex->Unmap(0, nullptr);
					if (SUCCEEDED(writeHr)) {
						DX12RetainRecordedPipelineObject(commandList, state, iniTex.Get());
						iniReady = true;
					}
				}
			}
		}
		if (iniReady && iniTex) {
			D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			if (SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&iniSrvHeap))) && iniSrvHeap) {
				iniParamsCpu = iniSrvHeap->GetCPUDescriptorHandleForHeapStart();
				D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
				srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srvDesc.Texture1D.MipLevels = 1;
				device->CreateShaderResourceView(iniTex.Get(), &srvDesc, iniParamsCpu);
				DX12RetainRecordedPipelineObject(commandList, state, iniSrvHeap.Get());
			}
		}
	}

	tableHeap->FillTableAt(visibleCpu, pipeline.floatTextures1D, registerIndex, iniParamsCpu);
	for (const auto &[slot, view] : op.textureSlots) {
		if (!view || !view->cpu.ptr || slot >= kSlots)
			continue;
		D3D12_CPU_DESCRIPTOR_HANDLE dst{ visibleCpu.ptr + SIZE_T(slot) * increment };
		device->CopyDescriptorsSimple(1, dst, view->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		if (view->resource)
			DX12RetainRecordedPipelineObject(commandList, state, view->resource.Get());
		if (view->heap)
			DX12RetainRecordedPipelineObject(commandList, state, view->heap.Get());
	}

	std::vector<ID3D12Resource *> uavResourcesWritten;
	if (totalDescriptors > kSlots) {
		if (pipeline.rootLayout.hasCbv) {
			for (UINT s = 0; s < 14; ++s) {
				D3D12_CPU_DESCRIPTOR_HANDLE dst{ visibleCpu.ptr + SIZE_T(pipeline.rootLayout.cbvBaseOffset + s) * increment };
				device->CreateConstantBufferView(nullptr, dst);
			}
			for (const auto &[slot, name] : op.cbvSlots) {
				if (slot >= 14 || name.empty() || (slot == 0 && pipeline.rootLayout.hasRootConstants))
					continue;
				Microsoft::WRL::ComPtr<ID3D12Resource> srcRes;
				std::shared_ptr<const std::vector<unsigned char>> cpuBytes;
				D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_GENERIC_READ;
				{
					DX12ComputeBufferSnapshot snap{};
					if (DX12LookupNamedBufferSnapshot(device.Get(), commandList, name, nullptr, snap) && snap.resource) {
						srcRes = snap.resource;
						cpuBytes = snap.immutableCpuBytes;
						srcState = snap.readState;
					}
				}
				if (!srcRes) {
					const auto loaded = EnsureLoadedResourceForPreSkin(device.Get(), name);
					if (loaded) {
						if (loaded->uavResource && loaded->uavByteWidth) {
							srcRes = loaded->uavResource;
							srcState = loaded->uavState != D3D12_RESOURCE_STATE_COPY_DEST ?
								loaded->uavState : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
						} else if (loaded->resource) {
							srcRes = loaded->resource;
							cpuBytes = loaded->immutableCpuBytes;
						}
					}
				}
				if (!srcRes)
					continue;
				const UINT64 rawSize = srcRes->GetDesc().Width;
				const UINT alignedSize = static_cast<UINT>((std::min)(UINT64{65536}, ((rawSize + 255u) & ~UINT64{255})));
				if (alignedSize == 0)
					continue;
				Microsoft::WRL::ComPtr<ID3D12Resource> cbvRes = srcRes;
				const bool needsStage = rawSize < alignedSize ||
					(srcState != D3D12_RESOURCE_STATE_GENERIC_READ &&
					 srcState != D3D12_RESOURCE_STATE_COMMON &&
					 (srcState & D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) == 0);
				if (needsStage) {
					const UINT64 copyBytes = (std::min)(rawSize, UINT64{alignedSize});
					D3D12_RESOURCE_DESC stageDesc{};
					stageDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
					stageDesc.Width = alignedSize;
					stageDesc.Height = 1;
					stageDesc.DepthOrArraySize = 1;
					stageDesc.MipLevels = 1;
					stageDesc.SampleDesc.Count = 1;
					stageDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
					D3D12_HEAP_PROPERTIES srcHeap{};
					const bool srcIsUpload = SUCCEEDED(srcRes->GetHeapProperties(&srcHeap, nullptr)) &&
						srcHeap.Type == D3D12_HEAP_TYPE_UPLOAD;
					if ((cpuBytes && !cpuBytes->empty()) || srcIsUpload) {
						D3D12_HEAP_PROPERTIES upHeap{};
						upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
						Microsoft::WRL::ComPtr<ID3D12Resource> staged;
						if (FAILED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &stageDesc,
								D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staged))) || !staged)
							continue;
						void *dstPtr = nullptr;
						if (FAILED(staged->Map(0, nullptr, &dstPtr)) || !dstPtr)
							continue;
						std::memset(dstPtr, 0, alignedSize);
						if (cpuBytes && !cpuBytes->empty()) {
							std::memcpy(dstPtr, cpuBytes->data(),
								(std::min)(static_cast<size_t>(copyBytes), cpuBytes->size()));
						} else {
							void *srcPtr = nullptr;
							const D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(copyBytes) };
							if (SUCCEEDED(srcRes->Map(0, &readRange, &srcPtr)) && srcPtr) {
								std::memcpy(dstPtr, srcPtr, static_cast<size_t>(copyBytes));
								const D3D12_RANGE noWrite{ 0, 0 };
								srcRes->Unmap(0, &noWrite);
							}
						}
						staged->Unmap(0, nullptr);
						cbvRes = std::move(staged);
					} else if (!inRenderPass) {
						D3D12_HEAP_PROPERTIES defHeap{};
						defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
						Microsoft::WRL::ComPtr<ID3D12Resource> staged;
						if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &stageDesc,
								D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&staged))) || !staged)
							continue;
						const bool needSrcBarrier = (srcState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0 &&
							srcState != D3D12_RESOURCE_STATE_COMMON;
						if (needSrcBarrier) {
							D3D12_RESOURCE_BARRIER sb{};
							sb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
							sb.Transition = { srcRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
								srcState, D3D12_RESOURCE_STATE_COPY_SOURCE };
							commandList->ResourceBarrier(1, &sb);
						}
						commandList->CopyBufferRegion(staged.Get(), 0, srcRes.Get(), 0, copyBytes);
						D3D12_RESOURCE_BARRIER postBarriers[2]{};
						UINT postCount = 0;
						postBarriers[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						postBarriers[postCount].Transition = { staged.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
							D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
						++postCount;
						if (needSrcBarrier) {
							postBarriers[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
							postBarriers[postCount].Transition = { srcRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
								D3D12_RESOURCE_STATE_COPY_SOURCE, srcState };
							++postCount;
						}
						commandList->ResourceBarrier(postCount, postBarriers);
						DX12RetainRecordedPipelineObject(commandList, state, srcRes.Get());
						cbvRes = std::move(staged);
					} else {
						continue;
					}
				}
				D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{ cbvRes->GetGPUVirtualAddress(), alignedSize };
				D3D12_CPU_DESCRIPTOR_HANDLE dst{ visibleCpu.ptr + SIZE_T(pipeline.rootLayout.cbvBaseOffset + slot) * increment };
				device->CreateConstantBufferView(&cbv, dst);
				DX12RetainRecordedPipelineObject(commandList, state, cbvRes.Get());
			}
		}
		if (pipeline.rootLayout.hasUav) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = DXGI_FORMAT_R32_TYPELESS;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			nullUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
			for (UINT s = 0; s < 8; ++s) {
				D3D12_CPU_DESCRIPTOR_HANDLE dst{ visibleCpu.ptr + SIZE_T(pipeline.rootLayout.uavBaseOffset + s) * increment };
				device->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, dst);
			}
			for (const auto &[slot, name] : op.uavSlots) {
				if (slot >= 8 || name.empty())
					continue;
				const auto loaded = EnsureLoadedResourceForPreSkin(device.Get(), name);
				if (!loaded)
					continue;
				if (EnsureResourceUavLocked(device.Get(), commandList, loaded.Get(), loaded->stride, 0, true,
						nullptr, loaded->format, loaded->allowRawBuffer) && loaded->uavResource && loaded->uavCpu.ptr) {
					D3D12_CPU_DESCRIPTOR_HANDLE dst{ visibleCpu.ptr + SIZE_T(pipeline.rootLayout.uavBaseOffset + slot) * increment };
					device->CopyDescriptorsSimple(1, dst, loaded->uavCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
					DX12RetainRecordedPipelineObject(commandList, state, loaded->uavResource);
					if (loaded->uavHeap)
						DX12RetainRecordedPipelineObject(commandList, state, loaded->uavHeap);
					uavResourcesWritten.push_back(loaded->uavResource);
				}
			}
		}
		for (const auto &extra : pipeline.rootLayout.extraRanges) {
			for (UINT i = 0; i < extra.count; ++i) {
				D3D12_CPU_DESCRIPTOR_HANDLE dst{ visibleCpu.ptr + SIZE_T(extra.tableOffset + i) * increment };
				if (extra.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
					device->CreateConstantBufferView(nullptr, dst);
				} else if (extra.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
					D3D12_UNORDERED_ACCESS_VIEW_DESC nu{};
					nu.Format = DXGI_FORMAT_R32_TYPELESS;
					nu.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
					nu.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
					device->CreateUnorderedAccessView(nullptr, nullptr, &nu, dst);
				} else {
					D3D12_SHADER_RESOURCE_VIEW_DESC ns{};
					ns.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
					ns.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					ns.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					ns.Texture2D.MipLevels = 1;
					device->CreateShaderResourceView(nullptr, &ns, dst);
				}
			}
		}
	}
	DX12RetainRecordedPipelineObject(commandList, state, visibleHeap);
	DX12RetainRecordedPipelineObject(commandList, state, pipeline.state);
	DX12RetainRecordedPipelineObject(commandList, state, rootSignature);

	// Optional IA bindings (ib / vbN) and Buffer SRVs for inline draws.
	std::vector<D3D12_RESOURCE_BARRIER> srvEnterBarriers;
	std::vector<D3D12_RESOURCE_BARRIER> iaExitBarriers;
	WriteGraphicsBufferSrvs(
		device.Get(), commandList, nullptr, visibleCpu, increment,
		pipeline.bufferSrvs, op.bufferSrvSlots, uavResourcesWritten, !inRenderPass,
		srvEnterBarriers, iaExitBarriers,
		[&](ID3D12Resource *res) {
			if (res)
				DX12RetainRecordedPipelineObject(commandList, state, res);
		});
	if (!srvEnterBarriers.empty())
		commandList->ResourceBarrier(static_cast<UINT>(srvEnterBarriers.size()), srvEnterBarriers.data());
	bool restoreIb = false;
	UINT32 restoreVbMask = 0;
	auto resolveInlineIaBuffer = [&](const std::wstring &name, bool isIndex,
			Microsoft::WRL::ComPtr<ID3D12Resource> &outRes, UINT64 &outBytes, UINT &outStride,
			DXGI_FORMAT &outFormat, D3D12_RESOURCE_STATES &outState) -> bool {
		if (name.empty())
			return false;
		DX12ComputeBufferSnapshot snap{};
		if (DX12LookupNamedBufferSnapshot(device.Get(), commandList, name, nullptr, snap) && snap.resource) {
			outRes = snap.resource;
			outBytes = snap.byteWidth ? snap.byteWidth : snap.resource->GetDesc().Width;
			outStride = snap.stride ? snap.stride : (snap.structureStride ? snap.structureStride : 4u);
			outFormat = snap.format;
			outState = snap.readState;
			return outBytes > 0;
		}
		if (const auto loaded = EnsureLoadedResourceForPreSkin(device.Get(), name);
			loaded && (loaded->uavResource || loaded->resource)) {
			const bool useUav = loaded->uavResource && loaded->uavByteWidth;
			outRes = useUav ? loaded->uavResource : loaded->resource;
			outBytes = useUav ? loaded->uavByteWidth : loaded->byteWidth;
			outStride = useUav && loaded->uavStride ? loaded->uavStride :
				(loaded->structureStride ? loaded->structureStride : (loaded->stride ? loaded->stride : 0u));
			outFormat = useUav && loaded->uavFormat != DXGI_FORMAT_UNKNOWN ? loaded->uavFormat : loaded->format;
			outState = useUav ? (loaded->uavState != D3D12_RESOURCE_STATE_COPY_DEST ?
				loaded->uavState : D3D12_RESOURCE_STATE_UNORDERED_ACCESS) : D3D12_RESOURCE_STATE_GENERIC_READ;
			if (!outStride && !isIndex)
				outStride = migoto::BufferBindingStride(0, outFormat, static_cast<UINT>((std::min)(outBytes, UINT64{UINT_MAX})));
			return outRes && outBytes > 0;
		}
		return false;
	};
	if (!op.indexResource.empty()) {
		Microsoft::WRL::ComPtr<ID3D12Resource> ibRes;
		UINT64 ibBytes = 0;
		UINT ibStride = 0;
		DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
		D3D12_RESOURCE_STATES ibState = D3D12_RESOURCE_STATE_GENERIC_READ;
		if (resolveInlineIaBuffer(op.indexResource, true, ibRes, ibBytes, ibStride, ibFmt, ibState)) {
			if (!inRenderPass && ibState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { ibRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDEX_BUFFER };
				commandList->ResourceBarrier(1, &b);
				std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
				iaExitBarriers.push_back(b);
			}
			const DXGI_FORMAT idxFormat = (ibFmt == DXGI_FORMAT_R16_UINT || ibFmt == DXGI_FORMAT_R32_UINT) ?
				ibFmt : (ibStride == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT);
			const D3D12_INDEX_BUFFER_VIEW ibv{
				ibRes->GetGPUVirtualAddress(),
				static_cast<UINT>((std::min)(ibBytes, UINT64{UINT_MAX})),
				idxFormat
			};
			commandList->IASetIndexBuffer(&ibv);
			DX12RetainRecordedPipelineObject(commandList, state, ibRes.Get());
			restoreIb = true;
		}
	}
	for (const auto &[slot, name] : op.vertexBuffers) {
		if (slot >= 32 || name.empty())
			continue;
		Microsoft::WRL::ComPtr<ID3D12Resource> vbRes;
		UINT64 vbBytes = 0;
		UINT vbStride = 0;
		DXGI_FORMAT vbFmt = DXGI_FORMAT_UNKNOWN;
		D3D12_RESOURCE_STATES vbState = D3D12_RESOURCE_STATE_GENERIC_READ;
		if (resolveInlineIaBuffer(name, false, vbRes, vbBytes, vbStride, vbFmt, vbState) && vbStride > 0) {
			if (!inRenderPass && vbState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { vbRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
				commandList->ResourceBarrier(1, &b);
				std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
				iaExitBarriers.push_back(b);
			}
			const D3D12_VERTEX_BUFFER_VIEW vbv{
				vbRes->GetGPUVirtualAddress(),
				static_cast<UINT>((std::min)(vbBytes, UINT64{UINT_MAX})),
				vbStride
			};
			commandList->IASetVertexBuffers(slot, 1, &vbv);
			DX12RetainRecordedPipelineObject(commandList, state, vbRes.Get());
			restoreVbMask |= (1u << slot);
		}
	}

	ID3D12DescriptorHeap *bindHeaps[1] = { visibleHeap };
	commandList->SetDescriptorHeaps(1, bindHeaps);
	commandList->SetGraphicsRootSignature(rootSignature);
	commandList->SetGraphicsRootDescriptorTable(0, visibleGpu);
	if (pipeline.rootLayout.hasRootConstants)
		commandList->SetGraphicsRoot32BitConstants(1, 4, op.rootConstants, 0);
	commandList->SetPipelineState(pipeline.state);
	const D3D12_PRIMITIVE_TOPOLOGY topology =
		Bunny::DX12CustomShaderPipelineAssembler::TopologyForBind(
			op.spec.topology, op.spec.patchControlPoints);
	commandList->IASetPrimitiveTopology(topology);
	if (!inRenderPass) {
		commandList->OMSetRenderTargets(
			numRenderTargets,
			numRenderTargets > 0 ? rtvHandles.data() : nullptr,
			FALSE,
			dsvHandle.ptr ? &dsvHandle : nullptr);
	}
	const bool resetBlendFactor = op.spec.blendStateMerge.has_value() && !*op.spec.blendStateMerge;
	const bool overrideBlendFactor = op.spec.blendFactorMask != 0 || resetBlendFactor;
	if (overrideBlendFactor) {
		auto factor = resetBlendFactor ? std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f } : state->blendFactor;
		for (unsigned i = 0; i < factor.size(); ++i) {
			if (op.spec.blendFactorMask & (1u << i))
				factor[i] = op.spec.blendFactor[i];
		}
		commandList->OMSetBlendFactor(factor.data());
	}
	if (op.stencilRef.has_value())
		commandList->OMSetStencilRef(*op.stencilRef);

	if (op.hasRecordedViewport)
		commandList->RSSetViewports(1, &op.recordedViewport);
	const bool globalDisableScissor = DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed);
	const bool forceWideScissor = op.disableScissor || (globalDisableScissor && !op.spec.scissorEnable.value_or(false));
	const bool setFallbackVp = (!op.hasRecordedViewport && state->viewportCount == 0 && fallbackWidth > 0 && fallbackHeight > 0);
	if (setFallbackVp) {
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(fallbackWidth), static_cast<float>(fallbackHeight), 0.0f, 1.0f };
		commandList->RSSetViewports(1, &vp);
	}
	if (forceWideScissor) {
		const D3D12_RECT wideSc{ 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
		commandList->RSSetScissorRects(1, &wideSc);
	} else if (op.spec.scissorEnable.value_or(false) && state->scissorRectCount > 0) {
		const UINT scCount = (std::min)(state->scissorRectCount,
			static_cast<UINT>(D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE));
		commandList->RSSetScissorRects(scCount, state->scissorRects);
	} else if (op.hasRecordedScissor) {
		commandList->RSSetScissorRects(1, &op.recordedScissor);
	} else if (setFallbackVp) {
		const D3D12_RECT sc{ 0, 0, static_cast<LONG>(fallbackWidth), static_cast<LONG>(fallbackHeight) };
		commandList->RSSetScissorRects(1, &sc);
	}

	if (op.indexed)
		commandList->DrawIndexedInstanced(op.drawCount, op.instanceCount, op.drawStart, op.baseVertex, op.firstInstance);
	else
		commandList->DrawInstanced(op.drawCount, op.instanceCount, op.drawStart, op.firstInstance);

	if (!uavResourcesWritten.empty() && !inRenderPass) {
		std::vector<D3D12_RESOURCE_BARRIER> uavBarriers;
		uavBarriers.reserve(uavResourcesWritten.size());
		for (ID3D12Resource *uavRes : uavResourcesWritten) {
			D3D12_RESOURCE_BARRIER ub{};
			ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			ub.UAV.pResource = uavRes;
			uavBarriers.push_back(ub);
		}
		commandList->ResourceBarrier(static_cast<UINT>(uavBarriers.size()), uavBarriers.data());
	}
	for (ID3D12Resource *uavRes : uavResourcesWritten)
		DX12BumpResourceContentGeneration(uavRes);
	if (!iaExitBarriers.empty())
		commandList->ResourceBarrier(static_cast<UINT>(iaExitBarriers.size()), iaExitBarriers.data());

	// Restore caller render targets, viewport/scissor, blend factor, stencil ref, IA, pipeline, topology, heaps, and root bindings.
	if (!inRenderPass)
		callerViews->Bind(commandList);
	if (overrideBlendFactor)
		commandList->OMSetBlendFactor(state->blendFactor.data());
	if (op.stencilRef.has_value())
		commandList->OMSetStencilRef(state->stencilRefs ? (*state->stencilRefs)[0] : 0u);
	if (restoreIb && state->ia.hasIndexBuffer)
		commandList->IASetIndexBuffer(&state->ia.indexBuffer);
	if (restoreVbMask) {
		for (UINT s = 0; s < 32; ++s) {
			if ((restoreVbMask & (1u << s)) && state->ia.hasVertexBuffer[s])
				commandList->IASetVertexBuffers(s, 1, &state->ia.vertexBuffers[s]);
		}
	}
	if ((op.hasRecordedViewport || setFallbackVp) && state->viewportCount > 0)
		commandList->RSSetViewports(state->viewportCount, state->viewports);
	if (globalDisableScissor) {
		const UINT scCount = (std::max)(1u, (std::min)(state->scissorRectCount,
			static_cast<UINT>(D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)));
		std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> wideRects{};
		for (UINT i = 0; i < scCount; ++i)
			wideRects[i] = { 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
		commandList->RSSetScissorRects(scCount, wideRects.data());
	} else if ((forceWideScissor || op.hasRecordedScissor || setFallbackVp) && state->scissorRectCount > 0) {
		commandList->RSSetScissorRects(state->scissorRectCount, state->scissorRects);
	}
	if (ID3D12PipelineState *boundPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(state->BoundPipeline()))
		commandList->SetPipelineState(boundPso);
	if (state->ia.primitiveTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)
		commandList->IASetPrimitiveTopology(state->ia.primitiveTopology);
	ID3D12DescriptorHeap *origCbvHeap = DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(state->cbvSrvUavHeap);
	ID3D12DescriptorHeap *origSampHeap = DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(state->samplerHeap);
	if (origCbvHeap || origSampHeap) {
		ID3D12DescriptorHeap *origHeaps[2]{};
		UINT heapCount = 0;
		if (origCbvHeap)
			origHeaps[heapCount++] = origCbvHeap;
		if (origSampHeap)
			origHeaps[heapCount++] = origSampHeap;
		commandList->SetDescriptorHeaps(heapCount, origHeaps);
	}
	if (ID3D12RootSignature *origRootSig = DX12WrapperRuntimeUtils::UnwrapRootSignature(state->graphicsRootSignature)) {
		commandList->SetGraphicsRootSignature(origRootSig);
		DX12RootSignatureSummary rsSummary;
		const bool hasSummary = DX12GetRootSignatureSummary(origRootSig, &rsSummary) && rsSummary.parsed;
		static std::atomic<unsigned> sGuardLogCount{0};
		for (UINT r = 0; r < static_cast<UINT>(std::size(state->graphicsRootTables)); ++r) {
			if (state->graphicsRootTableValidMask & (UINT64{1} << r)) {
				const auto &table = state->graphicsRootTables[r];
				if (table.valid && table.baseDescriptor.ptr) {
					bool ok = true;
					if (hasSummary) {
						if (table.rootParameterIndex >= rsSummary.parameters.size() ||
							rsSummary.parameters[table.rootParameterIndex].parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
							ok = false;
						} else {
							const auto &ranges = rsSummary.parameters[table.rootParameterIndex].ranges;
							const bool isSampler = !ranges.empty() && ranges[0].rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
							if (isSampler ? (origSampHeap == nullptr) : (origCbvHeap == nullptr))
								ok = false;
						}
					} else if (!origCbvHeap && !origSampHeap) {
						ok = false;
					}
					if (ok) {
						commandList->SetGraphicsRootDescriptorTable(table.rootParameterIndex, table.baseDescriptor);
					} else if (sGuardLogCount.fetch_add(1, std::memory_order_relaxed) < 20) {
						DX12_LOG_FLUSH("DX12InlineRestoreGuard",
							"skip=table r=%u param=%u rs=%p hasSummary=%d params=%zu cbvHeap=%p sampHeap=%p gpu=0x%llx",
							r, table.rootParameterIndex, origRootSig, hasSummary ? 1 : 0,
							rsSummary.parameters.size(), origCbvHeap, origSampHeap,
							static_cast<unsigned long long>(table.baseDescriptor.ptr));
					}
				}
			}
			if (state->graphicsRootDescriptorValidMask & (UINT64{1} << r)) {
				const auto &descriptor = state->graphicsRootDescriptors[r];
				if (descriptor.valid) {
					const bool paramOk = !hasSummary ||
						(descriptor.rootParameterIndex < rsSummary.parameters.size() &&
						 rsSummary.parameters[descriptor.rootParameterIndex].parameterType == static_cast<UINT>(descriptor.type));
					if (paramOk) {
						if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
							commandList->SetGraphicsRootConstantBufferView(descriptor.rootParameterIndex, descriptor.address);
						else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_SRV)
							commandList->SetGraphicsRootShaderResourceView(descriptor.rootParameterIndex, descriptor.address);
						else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_UAV)
							commandList->SetGraphicsRootUnorderedAccessView(descriptor.rootParameterIndex, descriptor.address);
					}
				}
			}
			if (state->graphicsRootConstantValidMask & (UINT64{1} << r)) {
				const auto &constants = state->graphicsRootConstants[r];
				if (constants.valid) {
					const bool paramOk = !hasSummary ||
						(constants.rootParameterIndex < rsSummary.parameters.size() &&
						 rsSummary.parameters[constants.rootParameterIndex].parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS);
					if (paramOk) {
						UINT maxWords = (std::min<UINT>)(constants.maxSet,
							static_cast<UINT>(std::size(constants.values)));
						if (hasSummary) {
							maxWords = (std::min<UINT>)(maxWords,
								rsSummary.parameters[constants.rootParameterIndex].num32BitValues);
						}
						for (UINT begin = 0; begin < maxWords;) {
							if (!constants.valueValid[begin]) {
								++begin;
								continue;
							}
							UINT end = begin + 1;
							while (end < maxWords && constants.valueValid[end])
								++end;
							commandList->SetGraphicsRoot32BitConstants(constants.rootParameterIndex, end - begin,
								constants.values + begin, begin);
							begin = end;
						}
					}
				}
			}
		}
	}
	return true;
}

void DX12ApplyFilterReferenceAction(
	const std::wstring &destName, const std::wstring &srcName, const std::wstring &iniNamespace)
{
	AcquireSRWLockExclusive(&gModLock);
	const auto dst = Bunny::FindResourceFilterInMap(gResourceFilters, destName, iniNamespace);
	if (dst) {
		if (srcName.empty() || !_wcsicmp(srcName.c_str(), L"null")) {
			dst->SetSource(nullptr);
		} else if (const auto src = Bunny::FindResourceFilterInMap(gResourceFilters, srcName, iniNamespace)) {
			dst->SetSource(src);
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
}

static Bunny::ResourceFilterMetadata FilterMetadataFromResourceConfig(const Bunny::ResourceConfig &cfg)
{
	Bunny::ResourceFilterMetadata meta;
	meta.dhash = cfg.matchDhash;
	meta.dhashSet = cfg.hasMatchDhash;
	meta.format = cfg.matchFormat;
	meta.formatValid = cfg.matchFormatValid;
	meta.confidence = cfg.matchConfidence;
	return meta;
}

bool DX12ResolveTextureMatchMetadata(
	const Bunny::TextureMatchCommand &tm, const std::wstring &iniNamespace,
	MigotoCommandVmUtils::State &vm, UINT64 generation, Bunny::ResourceFilterMetadata &outMeta)
{
	outMeta = {};
	if (!tm.filterName.empty()) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto filter = Bunny::FindResourceFilterInMap(gResourceFilters, tm.filterName, iniNamespace);
		const bool ok = static_cast<bool>(filter);
		if (ok)
			outMeta = filter->Resolve().metadata;
		ReleaseSRWLockShared(&gModLock);
		return ok;
	}
	if (tm.matchPool) {
		if (DX12IsGeneralResourcePool(*tm.matchPool, generation)) {
			std::wstring slotName;
			if (!DX12ResolveGeneralPoolSlotName(*tm.matchPool, iniNamespace, vm, generation, false, false, slotName))
				return false;
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			const auto it = gModResources.find(slotName);
			const bool ok = it != gModResources.end();
			if (ok)
				outMeta = FilterMetadataFromResourceConfig(it->second);
			ReleaseSRWLockShared(&gModLock);
			return ok;
		}
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto *root = FindPoolRootLocked(tm.matchPool->scopedPool, tm.matchPool->name, generation);
		const bool ok = root != nullptr;
		if (ok)
			outMeta = FilterMetadataFromResourceConfig(root->resource);
		ReleaseSRWLockShared(&gModLock);
		return ok;
	}
	if (!tm.resourceName.empty()) {
		const std::wstring resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(tm.resourceName) : tm.resourceName;
		if (resolved.empty() || !_wcsicmp(resolved.c_str(), L"null"))
			return false;
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto it = gModResources.find(resolved);
		const bool ok = it != gModResources.end();
		if (ok)
			outMeta = FilterMetadataFromResourceConfig(it->second);
		ReleaseSRWLockShared(&gModLock);
		return ok;
	}
	return false;
}

bool DX12CollectDeclaredPixelSrvSlots(
	ID3D12GraphicsCommandList *list, uint64_t psHash, std::array<bool, 128> &outDeclared,
	bool *outFromReflection)
{
	if (outFromReflection)
		*outFromReflection = false;
	outDeclared.fill(false);
	if (!psHash && list) {
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
		DX12PsoShaderInfo shaders{};
		if (runtime && DX12GetPipelineStateShaderInfo(runtime->pipelineState, &shaders) && shaders.hasPS)
			psHash = shaders.ps;
	}
	if (psHash) {
		if (const auto layout = DX12GetShaderResourceLayout(psHash); layout && layout->srvRange.count > 0) {
			bool any = false;
			const size_t limit = (std::min)(outDeclared.size(), layout->srvSlots.size());
			for (size_t slot = 0; slot < limit; ++slot) {
				if (layout->srvSlots[slot].type != dx12_shader_reflection::SrvBindingType::None) {
					outDeclared[slot] = true;
					any = true;
				}
			}
			if (any) {
				if (outFromReflection)
					*outFromReflection = true;
				return true;
			}
		}
	}
	if (!list)
		return false;
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindings(list, false, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, &bindings))
		return false;
	bool any = false;
	for (const auto &b : bindings) {
		if (b.registerSpace != 0 || b.shaderRegister >= outDeclared.size())
			continue;
		if (b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
			b.shaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL)
			continue;
		outDeclared[b.shaderRegister] = true;
		any = true;
	}
	return any;
}

bool DX12SnapshotObservedPixelSrv(
	ID3D12GraphicsCommandList *list, UINT slot, DX12TextureMatchSlotSnapshot &outSnapshot)
{
	outSnapshot = {};
	if (!list || slot >= 128) {
		outSnapshot.wasNull = true;
		return false;
	}
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	const auto *binding = DX12FindObservedBinding(list, Bunny::CommandListShaderStage::Pixel,
		slot, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, state, bindings);
	if (!binding || binding->rootDescriptor || !binding->hasDescriptor) {
		outSnapshot.wasNull = true;
		return false;
	}
	DescriptorRecord record;
	if (DX12DescriptorHeapShadowUtils::FindLatestDescriptor(binding->descriptor.cpuHandle, &record)) {
		if (record.kindId == DescriptorKind::SRV_ID) {
			if (record.staticReplacement && record.staticReplacement->resource) {
				outSnapshot.resource = record.staticReplacement->resource;
				outSnapshot.srvFormat = record.staticReplacement->desc.Format;
				outSnapshot.fallbackState = DX12ModTextureReadState;
				outSnapshot.hasFallbackState = true;
			} else {
				outSnapshot.resource.Attach(DX12AcquireTrackedViewResource(record.resource, record.viewResourceGeneration));
				outSnapshot.srvFormat = record.hasDesc ? record.srv.Format : DXGI_FORMAT_UNKNOWN;
				if (record.hasDesc && record.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
					outSnapshot.mostDetailedMip = record.srv.Texture2D.MostDetailedMip;
					outSnapshot.mipLevels = record.srv.Texture2D.MipLevels;
				}
				outSnapshot.fallbackState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
				outSnapshot.hasFallbackState = true;
			}
		}
		ReleaseDescriptorRecordResources(&record);
	} else if (DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews)) {
		DX12DescriptorSummary nativeDesc{};
		if (binding->descriptor.hasResourceDesc &&
			binding->descriptor.viewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
			binding->descriptor.resource) {
			nativeDesc = binding->descriptor;
		} else {
			DX12FindNativeTexture2DSrv(binding->descriptor.cpuHandle, &nativeDesc);
		}
		if (nativeDesc.resource) {
			outSnapshot.resource.Attach(
				DX12AcquireTrackedViewResource(nativeDesc.resource, nativeDesc.viewResourceGeneration));
			outSnapshot.srvFormat = nativeDesc.viewFormat != 0
				? static_cast<DXGI_FORMAT>(nativeDesc.viewFormat)
				: (nativeDesc.hasResourceDesc ? nativeDesc.resourceDesc.Format : DXGI_FORMAT_UNKNOWN);
			outSnapshot.fallbackState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			outSnapshot.hasFallbackState = true;
		}
	}
	if (!outSnapshot.resource) {
		outSnapshot.wasNull = true;
		return false;
	}
	return true;
}

DX12ImmediatePresentGpuRunner::DX12ImmediatePresentGpuRunner(IDXGISwapChain *swapChain, UINT64 generation)
	: mSwapChain(swapChain), mGeneration(generation)
{
}

DX12ImmediatePresentGpuRunner::~DX12ImmediatePresentGpuRunner()
{
	Flush(true);
}

IDXGISwapChain *DX12ImmediatePresentGpuRunner::ActiveSwapChain()
{
	if (mSwapChain)
		return mSwapChain;
	if (!mFallbackSwapChain)
		DX12RuntimeState::AcquireActiveSwapChain(&mFallbackSwapChain);
	return mFallbackSwapChain.Get();
}

ID3D12Device *DX12ImmediatePresentGpuRunner::EnsureDevice()
{
	if (mDevice)
		return mDevice.Get();
	IDXGISwapChain *chain = ActiveSwapChain();
	if (!chain)
		return nullptr;
	Microsoft::WRL::ComPtr<ID3D12Device> dev;
	if (FAILED(chain->GetDevice(IID_PPV_ARGS(&dev))) || !dev)
		return nullptr;
	if (auto *rawDev = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(dev.Get())))
		mDevice = rawDev;
	return mDevice.Get();
}

DX12CommandListExecutor *DX12ImmediatePresentGpuRunner::EnsureExecutor(const DrawCallParameters &call)
{
	if (mRecording && mExecutor)
		return mExecutor.get();
	IDXGISwapChain *chain = ActiveSwapChain();
	ID3D12Device *device = EnsureDevice();
	if (!chain || !device)
		return nullptr;
	if (!mQueue) {
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> acquired;
		acquired.Attach(DX12SwapChainQueues::Acquire(chain));
		if (!acquired)
			return nullptr;
		if (auto *rawQueue = static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(acquired.Get())))
			mQueue = rawQueue;
		if (!mQueue)
			return nullptr;
	}
	mComposeLock = std::unique_lock<std::mutex>(Bunny::DX12PresentOverlayChannel::ComposeMutex());
	mChannel = Bunny::DX12PresentOverlayChannel::ForDevice(device);
	if (!mChannel) {
		mComposeLock.unlock();
		return nullptr;
	}
	mRecordScope = std::make_unique<Bunny::DX12PresentOverlayChannel::RecordScope>(mChannel);
	mList = mChannel->BeginRecord(true);
	if (!mList) {
		mRecordScope.reset();
		mComposeLock.unlock();
		return nullptr;
	}
	DX12CommandListRuntime::Register(mList);
	DX12CommandListRuntime::Reset(mList, nullptr);
	if (auto *st = DX12CommandListRuntime::GetStatePtrFast(mList)) {
		st->recordingClosed = false;
		st->independentComputeAllowed = true;
	}
	mReplacement = DX12ModIaReplacement();
	mExecutor = std::make_unique<DX12CommandListExecutor>(device, mList, mEmptyIa, call, &mReplacement, nullptr);
	mExecutor->SetExecutionMode(true, true);
	mRecording = true;
	return mExecutor.get();
}

bool DX12ImmediatePresentGpuRunner::Flush(bool waitForGpu)
{
	if (!mRecording)
		return false;
	bool submitted = false;
	if (mList && mChannel && mQueue) {
		if (auto *st = DX12CommandListRuntime::GetStatePtrFast(mList)) {
			if (st->recordingComputeResources)
				DX12FinishRecordingComputeResources(mList, *st->recordingComputeResources);
			st->recordingClosed = true;
			st->storeCbv.reset();
			st->callerOutputs.Invalidate();
		}
		DX12UploadChannelWaitOnQueue(mQueue.Get());
		submitted = mChannel->Submit(mQueue.Get());
		if (submitted) {
			ID3D12CommandList *submittedList = mList;
			DX12ModNotifyCommandListsSubmitted(mQueue.Get(), 1, &submittedList);
			if (waitForGpu)
				mChannel->WaitForLastSubmit();
		} else {
			DX12ModForgetPendingPreSkinSubmissionsForCommandList(mList);
		}
	}
	mExecutor.reset();
	mList = nullptr;
	mRecordScope.reset();
	if (mComposeLock.owns_lock())
		mComposeLock.unlock();
	mRecording = false;
	return submitted;
}

void DX12NotifyDeviceDestroyed(ID3D12Device *device)
{
	if (!device)
		return;
	DX12ClearDerivedRootSignaturesForDevice(device);
	Bunny::DX12IniParamsTexture::RemoveDevice(device);
}

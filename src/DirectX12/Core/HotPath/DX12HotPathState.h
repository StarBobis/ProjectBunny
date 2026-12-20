#pragma once

#include "Runtime/DX12Mcp.h"

// Hot-path feature gate flags and shared hot-path runtime state.
// Split out of Core/DX12HotPath.h; include that umbrella header from existing code.
#include "../DX12CommandState.h"
#include "../DX12StageGates.h"

enum DX12ModHotPathFlagBits : UINT32
{
	DX12_MOD_HOT_SHADER_OVERRIDES = 1u << 0,
	DX12_MOD_HOT_PRESENT_REPLACEMENT = 1u << 1,
	DX12_MOD_HOT_PRE_SKIN_PROBE = 1u << 2,
	DX12_MOD_HOT_PRE_SKIN_BINDING_TRACK = 1u << 3,
	DX12_MOD_HOT_SHADER_DESCRIPTOR_TRACK = 1u << 4,
	DX12_MOD_HOT_IA_RESIDENT_STATE = 1u << 5,
	DX12_MOD_HOT_DRAW_SRV_SLOT_REPLACEMENT = 1u << 6,
	DX12_MOD_HOT_CUSTOM_COMPUTE = 1u << 7,
	DX12_MOD_HOT_DISPATCH_BINDINGS = 1u << 8,
	DX12_MOD_HOT_TEXTURE_CAPTURE = 1u << 9,
	DX12_MOD_HOT_STORE_CBV = 1u << 10,
	DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY = 1u << 11,
	DX12_MOD_HOT_COMPUTE_SRV_PROPERTY = 1u << 12,
	DX12_MOD_HOT_IA_PROPERTY = 1u << 13,
	DX12_MOD_HOT_IA_BUFFER_REGION = 1u << 14,
	DX12_MOD_HOT_TEXTURE_FILTER_HASH = 1u << 15,
	DX12_MOD_HOT_GRAPHICS_SRV_TABLE = 1u << 16
};
UINT32 DX12ModGetHotPathFlags();
inline volatile LONG gHasActivePreSkinReplacement = 0;
inline std::atomic<size_t> gDX12CachedTextureHashCount{0};

inline bool DX12HasAnyCachedTextureHashes()
{
	return gDX12CachedTextureHashCount.load(std::memory_order_acquire) != 0;
}
bool DX12HasEagerTextureHashOverrides();
bool DX12HasActiveTextureHashConsumer();
uint32_t DX12GetDataCacheBindFlags();
bool DX12HasActiveStaticIaReplacements();

inline bool DX12HasActivePreSkinReplacement()
{
	return std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasActivePreSkinReplacement))
		.load(std::memory_order_relaxed) != 0;
}
// Owned by the draw-SRV deferred restore (DX12DrawSrvReplacementUtils.h):
// true while any command list has a patched mirror heap still bound. Read by
// SourceState::Capture so the published HookWorkFlags word keeps the
// pending-restore bit across Update() republishes.

class DX12HotPathState
{
public:
	inline static std::atomic<LONG> skipAll{ 1 };
	inline static std::atomic<LONG> skipBindings{ 1 };
	inline static std::atomic<LONG> skipGraphicsBindings{ 1 };
	inline static std::atomic<LONG> stateMask{ -1 };
	inline static std::atomic<UINT64> loggedHookWorkFlags{ UINT64_MAX };
	inline static std::atomic<bool> augmentedRootActive{ false };
	inline static std::atomic<bool> rasterizerDisableScissor{ false };
	inline static std::atomic<bool> trackImplicitIndexBuffers{ false };
	inline static std::atomic<int> trackTextureUpdates{ 1 };
	inline static std::atomic<bool> trackRegionHashes{ false };
	inline static std::atomic<bool> autoCheckGraphicsActive{ false };
	inline static std::atomic<bool> autoCheckComputeActive{ false };
	inline static std::atomic<bool> dumpUsageActive{ false };
	inline static std::atomic<bool> debugLocks{ false };

	// Hook entry points read their work flags from this shared word.
	// Update publishes it from Present-time frame actions and state transitions.
	inline static std::atomic<UINT64> HookWorkFlags{ 0 };

	// Serializes capture+publish in Update(). Update() runs concurrently on
	// the Present thread, input-thread toggles (hunt/dump) and render-thread
	// state transitions; without this, two Updates that captured different
	// source states can interleave the individual atomic stores below and
	// publish a torn combination (e.g. skipAll=1 with a HookWorkFlags word
	// still requesting hunt work), or let a stale capture overwrite a newer
	// publish (lost update) until the next transition re-publishes.
	// Cold path only: contended at most once per frame transition.
	inline static SRWLOCK updateLock = SRWLOCK_INIT;

	// Individual work bits.
	static constexpr UINT64 FLAG_NEEDS_MOD_WORK          = 1ull << 0;
	static constexpr UINT64 FLAG_HUNT_ENABLED            = 1ull << 1;
	static constexpr UINT64 FLAG_FRAME_ANALYSIS_ACTIVE   = 1ull << 2;
	static constexpr UINT64 FLAG_SHADER_DUMP_ACTIVE      = 1ull << 3;
	static constexpr UINT64 FLAG_PRE_SKIN_PROBE          = 1ull << 4;
	static constexpr UINT64 FLAG_PRE_SKIN_BINDING_TRACK  = 1ull << 5;
	static constexpr UINT64 FLAG_SHADER_OVERRIDES         = 1ull << 6;
	static constexpr UINT64 FLAG_PRESENT_REPLACEMENT      = 1ull << 7;
	static constexpr UINT64 FLAG_IA_RESIDENT_STATE        = 1ull << 8;
	static constexpr UINT64 FLAG_SHADER_DESCRIPTOR_TRACK  = 1ull << 9;
	static constexpr UINT64 FLAG_DRAW_SRV_SLOT_REPLACEMENT = 1ull << 10;
	// A draw-SRV deferred restore is pending on some command list (patched
	// mirror heap still bound). Not mod work by itself; it only forces the
	// draw/dispatch fast paths into the hook so the deferred restore flushes
	// before the next heap-observing command. The pending table owns this bit;
	// Update() preserves it while publishing the other work flags.
	static constexpr UINT64 FLAG_DRAWSRV_PENDING_RESTORE = 1ull << 11;
	static constexpr UINT64 FLAG_LIVE_READBACK = 1ull << 12;
	static constexpr UINT64 FLAG_CUSTOM_COMPUTE = 1ull << 13;
	static constexpr UINT64 FLAG_DISPATCH_BINDINGS = 1ull << 14;
	static constexpr UINT64 FLAG_TEXTURE_CAPTURE = 1ull << 15;
	static constexpr UINT64 FLAG_STORE_CBV = 1ull << 16;
	static constexpr UINT64 FLAG_GRAPHICS_SRV_PROPERTY = 1ull << 17;
	static constexpr UINT64 FLAG_COMPUTE_SRV_PROPERTY = 1ull << 18;
	static constexpr UINT64 FLAG_IA_PROPERTY = 1ull << 19;
	static constexpr UINT64 FLAG_IA_BUFFER_REGION = 1ull << 20;
	static constexpr UINT64 FLAG_TEXTURE_FILTER_HASH = 1ull << 21;
	static constexpr UINT64 FLAG_GRAPHICS_SRV_TABLE = 1ull << 22;
	static constexpr UINT64 FLAG_SKIN_PROBE = 1ull << 23;
	static constexpr UINT64 FLAG_AUGMENTED_ROOT = 1ull << 24;
	static constexpr UINT64 FLAG_AUTO_CHECK_GRAPHICS = 1ull << 25;
	static constexpr UINT64 FLAG_AUTO_CHECK_COMPUTE = 1ull << 26;
	static constexpr UINT64 FLAG_DUMP_USAGE = 1ull << 27;
	static constexpr UINT64 FLAG_BUFFER_CONTENT_CONSUMER = 1ull << 28;
	// Odd epochs mean that the stage has been observed continuously since its last activation.
	inline static std::atomic<UINT64> iaPropertyEpoch{};
	inline static std::atomic<UINT64> srvPropertyEpoch[2]{};

	// Combined masks allow one branch for draw or dispatch hook work.
	static constexpr UINT64 MASK_DRAW_WORK =
		FLAG_NEEDS_MOD_WORK | FLAG_HUNT_ENABLED |
		FLAG_FRAME_ANALYSIS_ACTIVE | FLAG_SHADER_DUMP_ACTIVE | FLAG_AUGMENTED_ROOT |
		FLAG_AUTO_CHECK_GRAPHICS | FLAG_DUMP_USAGE;
	static constexpr UINT64 MASK_DISPATCH_WORK =
		FLAG_SHADER_OVERRIDES | FLAG_PRE_SKIN_PROBE |
		FLAG_HUNT_ENABLED | FLAG_FRAME_ANALYSIS_ACTIVE |
		FLAG_SHADER_DUMP_ACTIVE | FLAG_AUGMENTED_ROOT |
		FLAG_AUTO_CHECK_COMPUTE | FLAG_DUMP_USAGE;

	class SourceState
	{
	public:
		bool huntEnabled = false;
		bool frameAnalysisActive = false;
		bool shaderDumpActive = false;
		bool shaderOverrides = false;
		bool presentReplacement = false;
		bool preSkinProbe = false;
		bool preSkinBindingTrack = false;
		bool shaderDescriptorTrack = false;
		bool iaResidentState = false;
		bool drawSrvSlotReplacement = false;
		bool liveReadback = false;
		bool skinProbe = false;
		bool customCompute = false;
		bool iaBufferRegion = false;
		bool dispatchBindings = false;
		bool textureCapture = false;
		bool textureFilterHash = false;
		bool storeCbv = false;
		bool graphicsSrvProperty = false, computeSrvProperty = false, iaProperty = false;
		bool graphicsSrvTable = false;
		bool augmentedRoot = false;
		bool autoCheckGraphics = false;
		bool autoCheckCompute = false;
		bool dumpUsage = false;
		bool trackImplicitIb = false;
		bool bufferContentConsumer = false;

		static SourceState Capture()
		{
			SourceState state;
			state.huntEnabled = DX12HuntNeedsHotPath();
			state.frameAnalysisActive = DX12FrameAnalysisState::IsActive();
			state.shaderDumpActive = DX12ShaderDumpIsBusy();
			const UINT32 modFlags = DX12ModGetHotPathFlags();
			state.shaderOverrides =
				(modFlags & DX12_MOD_HOT_SHADER_OVERRIDES) != 0;
			state.presentReplacement =
				(modFlags & DX12_MOD_HOT_PRESENT_REPLACEMENT) != 0;
			state.preSkinProbe =
				(modFlags & DX12_MOD_HOT_PRE_SKIN_PROBE) != 0;
			state.preSkinBindingTrack =
				(modFlags & DX12_MOD_HOT_PRE_SKIN_BINDING_TRACK) != 0;
			state.shaderDescriptorTrack =
				(modFlags & DX12_MOD_HOT_SHADER_DESCRIPTOR_TRACK) != 0;
			state.iaResidentState =
				(modFlags & DX12_MOD_HOT_IA_RESIDENT_STATE) != 0;
			state.drawSrvSlotReplacement =
				(modFlags & DX12_MOD_HOT_DRAW_SRV_SLOT_REPLACEMENT) != 0;
			state.liveReadback = DX12Mcp::LiveCaptureId.load(std::memory_order_relaxed) != 0 ||
				DX12Mcp::Tracing.load(std::memory_order_relaxed);
			state.skinProbe = DX12Mcp::SkinProbeActive.load(std::memory_order_relaxed);
			state.customCompute = (modFlags & DX12_MOD_HOT_CUSTOM_COMPUTE) != 0;
			state.iaBufferRegion = (modFlags & DX12_MOD_HOT_IA_BUFFER_REGION) != 0;
			state.dispatchBindings = (modFlags & DX12_MOD_HOT_DISPATCH_BINDINGS) != 0;
			state.iaProperty = (modFlags & DX12_MOD_HOT_IA_PROPERTY) != 0;
			state.graphicsSrvProperty = (modFlags & DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY) != 0;
			state.graphicsSrvTable = (modFlags & DX12_MOD_HOT_GRAPHICS_SRV_TABLE) != 0;
			state.computeSrvProperty = (modFlags & DX12_MOD_HOT_COMPUTE_SRV_PROPERTY) != 0;
			state.textureCapture = (modFlags & DX12_MOD_HOT_TEXTURE_CAPTURE) != 0;
			state.textureFilterHash = (modFlags & DX12_MOD_HOT_TEXTURE_FILTER_HASH) != 0;
			state.storeCbv = (modFlags & DX12_MOD_HOT_STORE_CBV) != 0;
			state.augmentedRoot = DX12HotPathState::augmentedRootActive.load(std::memory_order_relaxed);
			state.autoCheckGraphics = DX12HotPathState::autoCheckGraphicsActive.load(std::memory_order_relaxed);
			state.autoCheckCompute = DX12HotPathState::autoCheckComputeActive.load(std::memory_order_relaxed);
			state.dumpUsage = DX12HotPathState::dumpUsageActive.load(std::memory_order_relaxed);
			state.trackImplicitIb = DX12HotPathState::trackImplicitIndexBuffers.load(std::memory_order_relaxed);
			if (state.trackImplicitIb)
				state.iaResidentState = true;
			state.bufferContentConsumer =
				DX12GetDataCacheBindFlags() != 0 ||
				DX12HasActiveStaticIaReplacements();
			return state;
		}

		UINT64 BuildHookWorkFlags() const
		{
			UINT64 flags = 0;
			if (NeedsModDrawWork())
				flags |= FLAG_NEEDS_MOD_WORK;
			if (shaderOverrides)
				flags |= FLAG_SHADER_OVERRIDES;
			if (presentReplacement)
				flags |= FLAG_PRESENT_REPLACEMENT;
			if (huntEnabled)
				flags |= FLAG_HUNT_ENABLED;
			if (frameAnalysisActive)
				flags |= FLAG_FRAME_ANALYSIS_ACTIVE;
			if (shaderDumpActive)
				flags |= FLAG_SHADER_DUMP_ACTIVE;
			if (preSkinProbe)
				flags |= FLAG_PRE_SKIN_PROBE;
			if (preSkinBindingTrack)
				flags |= FLAG_PRE_SKIN_BINDING_TRACK;
			if (iaProperty)
				flags |= FLAG_IA_PROPERTY;
			if (iaResidentState)
				flags |= FLAG_IA_RESIDENT_STATE;
			if (shaderDescriptorTrack)
				flags |= FLAG_SHADER_DESCRIPTOR_TRACK;
			if (drawSrvSlotReplacement)
				flags |= FLAG_DRAW_SRV_SLOT_REPLACEMENT;
			if (liveReadback)
				flags |= FLAG_LIVE_READBACK;
			if (skinProbe)
				flags |= FLAG_SKIN_PROBE;
			if (customCompute)
				flags |= FLAG_CUSTOM_COMPUTE;
			if (iaBufferRegion)
				flags |= FLAG_IA_BUFFER_REGION;
			if (dispatchBindings)
				flags |= FLAG_DISPATCH_BINDINGS;
			if (graphicsSrvProperty)
				flags |= FLAG_GRAPHICS_SRV_PROPERTY;
			if (computeSrvProperty)
				flags |= FLAG_COMPUTE_SRV_PROPERTY;
			if (textureCapture)
				flags |= FLAG_TEXTURE_CAPTURE;
			if (textureFilterHash)
				flags |= FLAG_TEXTURE_FILTER_HASH;
			if (storeCbv)
				flags |= FLAG_STORE_CBV;
			if (augmentedRoot)
				flags |= FLAG_AUGMENTED_ROOT;
			if (autoCheckGraphics)
				flags |= FLAG_AUTO_CHECK_GRAPHICS;
			if (autoCheckCompute)
				flags |= FLAG_AUTO_CHECK_COMPUTE;
			if (dumpUsage)
				flags |= FLAG_DUMP_USAGE;
			if (bufferContentConsumer)
				flags |= FLAG_BUFFER_CONTENT_CONSUMER;
			// Nested writes and refs may use a table already tracked for another
			// feature. They must not enable new hooks or native descriptor getters.
			if (graphicsSrvProperty || drawSrvSlotReplacement || textureCapture ||
				(graphicsSrvTable && NeedsGraphicsBindingState() && NeedsGraphicsResidentDescriptorState(flags)))
				flags |= FLAG_GRAPHICS_SRV_TABLE;
			return flags;
		}

		bool NeedsHeavyTracking() const
		{
			return huntEnabled || frameAnalysisActive || shaderDumpActive;
		}

		bool NeedsRecordWork() const
		{
			return liveReadback || skinProbe || huntEnabled || presentReplacement || customCompute || textureCapture || storeCbv || iaProperty || augmentedRoot || autoCheckCompute || dumpUsage || NeedsModDrawWork();
		}

		bool NeedsModDrawWork() const
		{
			return shaderOverrides ||
				shaderDescriptorTrack ||
				iaResidentState ||
				drawSrvSlotReplacement ||
				autoCheckGraphics;
		}

		bool NeedsBindingState() const
		{
			// Pre-skin keeps its compute bindings resident in the lightweight
			// runtime snapshot and no longer needs the full tracked-binding path.
			return NeedsHeavyTracking();
		}

		bool NeedsGraphicsBindingState() const
		{
			return NeedsHeavyTracking() || liveReadback || skinProbe || shaderDescriptorTrack || customCompute || dispatchBindings || textureCapture || storeCbv || graphicsSrvProperty ||
				drawSrvSlotReplacement || augmentedRoot || autoCheckGraphics || dumpUsage;
		}

		const char *ModeName() const
		{
			return huntEnabled ? "Hunting" : "Mod";
		}
	};

	static bool HasAnyFlag(UINT64 flags, UINT64 mask)
	{
		return (flags & mask) != 0;
	}

	static bool NeedsResidentIaState(UINT64 flags)
	{
		return HasAnyFlag(flags, FLAG_HUNT_ENABLED | FLAG_IA_RESIDENT_STATE | FLAG_IA_PROPERTY | FLAG_LIVE_READBACK | FLAG_SKIN_PROBE);
	}

	static bool NeedsGraphicsResidentDescriptorState(UINT64 flags)
	{
		return HasAnyFlag(
			flags,
			FLAG_DRAW_SRV_SLOT_REPLACEMENT |
			FLAG_SHADER_DESCRIPTOR_TRACK | FLAG_GRAPHICS_SRV_PROPERTY |
			FLAG_CUSTOM_COMPUTE | FLAG_DISPATCH_BINDINGS | FLAG_TEXTURE_CAPTURE |
			FLAG_STORE_CBV | FLAG_LIVE_READBACK | FLAG_SKIN_PROBE |
			FLAG_AUGMENTED_ROOT |
			FLAG_AUTO_CHECK_GRAPHICS |
			FLAG_FRAME_ANALYSIS_ACTIVE |
			FLAG_SHADER_DUMP_ACTIVE |
			FLAG_DUMP_USAGE);
	}

	static bool NeedsGraphicsResidentRootDescriptorState(UINT64 flags)
	{
		// Descriptor-triggered Mod matching can still query graphics root
		// descriptors from the lightweight runtime snapshot, but draw-time SRV
		// table patching does not need them.
		return HasAnyFlag(
			flags,
			FLAG_SHADER_DESCRIPTOR_TRACK | FLAG_GRAPHICS_SRV_PROPERTY |
			FLAG_STORE_CBV | FLAG_LIVE_READBACK |
			FLAG_AUGMENTED_ROOT |
			FLAG_FRAME_ANALYSIS_ACTIVE |
			FLAG_SHADER_DUMP_ACTIVE |
			FLAG_DUMP_USAGE);
	}

	static bool NeedsGraphicsResidentRootValueState(UINT64 flags)
	{
		// DX11-style Mod matching for graphics texture replacement only needs the
		// live descriptor heaps/tables/root signature. Outside capture/debug, the
		// only graphics root values that still matter are root descriptors for
		// descriptor-triggered Mod lookups; root constants remain capture-only
		// unless an augmented root signature must replay them.
		return HasAnyFlag(
			flags,
			FLAG_AUGMENTED_ROOT |
			FLAG_FRAME_ANALYSIS_ACTIVE |
			FLAG_SHADER_DUMP_ACTIVE);
	}

	static bool NeedsGraphicsTrackedBindingCapture(UINT64 flags)
	{
		return HasAnyFlag(
			flags,
			FLAG_FRAME_ANALYSIS_ACTIVE |
			FLAG_SHADER_DUMP_ACTIVE);
	}

	static bool NeedsComputeResidentDescriptorState(UINT64 flags)
	{
		return HasAnyFlag(
			flags,
			FLAG_STORE_CBV | FLAG_LIVE_READBACK | FLAG_SKIN_PROBE |
			FLAG_CUSTOM_COMPUTE | FLAG_DISPATCH_BINDINGS | FLAG_COMPUTE_SRV_PROPERTY |
			FLAG_PRE_SKIN_PROBE |
			FLAG_PRE_SKIN_BINDING_TRACK |
			FLAG_AUGMENTED_ROOT |
			FLAG_AUTO_CHECK_COMPUTE |
			FLAG_FRAME_ANALYSIS_ACTIVE |
			FLAG_SHADER_DUMP_ACTIVE |
			FLAG_DUMP_USAGE);
	}

	static bool NeedsAnyResidentDescriptorState(UINT64 flags)
	{
		return NeedsGraphicsResidentDescriptorState(flags) ||
			NeedsComputeResidentDescriptorState(flags);
	}


	static bool NeedsPreSkinComputeBinding(UINT64 flags)
	{
		return HasAnyFlag(flags, FLAG_PRE_SKIN_PROBE | FLAG_PRE_SKIN_BINDING_TRACK);
	}

	static bool NeedsPreSkinProbe(UINT64 flags)
	{
		return HasAnyFlag(flags, FLAG_PRE_SKIN_PROBE);
	}

	static bool NeedsIaBufferContentTracking(UINT64 flags)
	{
		// DX12HashIaBufferContentView is metadata-only and does not read
		// gBufferContentByResource, so FLAG_IA_RESIDENT_STATE alone must not
		// queue duplicate GPU->CPU readback copies on every CopyBufferRegion /
		// CopyResource. Gate strictly on real buffer-content consumers.
		if (HasAnyFlag(
			flags,
			FLAG_BUFFER_CONTENT_CONSUMER |
			FLAG_IA_BUFFER_REGION |
			FLAG_HUNT_ENABLED |
			FLAG_FRAME_ANALYSIS_ACTIVE |
			FLAG_SHADER_DUMP_ACTIVE |
			FLAG_LIVE_READBACK))
			return true;
		return trackRegionHashes.load(std::memory_order_relaxed) ||
			DX12Mcp::Tracing.load(std::memory_order_relaxed);
	}

	static bool NeedsTextureHashTracking(UINT64 flags)
	{
		// Only maintain the resource-content hash cache on copy paths when a
		// consumer can actually read it. Generic shader overrides and PreSkin
		// probing do not consume this cache. IA resident tracking only consumes
		// buffer hashes through its separate gate. Including any of them here
		// queues a top-mip GPU readback for every streamed texture upload.
		if (HasAnyFlag(
			flags,
			FLAG_HUNT_ENABLED |
			FLAG_FRAME_ANALYSIS_ACTIVE |
			FLAG_SHADER_DUMP_ACTIVE |
			FLAG_SHADER_DESCRIPTOR_TRACK |
			FLAG_TEXTURE_FILTER_HASH |
			FLAG_SKIN_PROBE |
			FLAG_AUTO_CHECK_COMPUTE |
			FLAG_DUMP_USAGE))
			return true;
		if (DX12HasEagerTextureHashOverrides())
			return true;
		// With logical descriptors off, fixed slots use root layout and
		// Mod resources. Even with logical descriptors on, fixed-slot
		// replacements only need copy tracking when a texture hash is wanted
		// on demand or an existing cached hash must be invalidated.
		return HasAnyFlag(flags, FLAG_DRAW_SRV_SLOT_REPLACEMENT) &&
			DX12StageGates::CompleteLogicalViews() &&
			DX12HasActiveTextureHashConsumer();
	}

	static bool NeedsBindingEventRecording(UINT64 flags)
	{
		return HasAnyFlag(
			flags,
			FLAG_FRAME_ANALYSIS_ACTIVE | FLAG_SHADER_DUMP_ACTIVE);
	}

	static void Update()
	{
		AcquireSRWLockExclusive(&updateLock);
		const SourceState source = SourceState::Capture();

		// As in DX11, skipAll controls draw, state, and copy hooks.
		// PreSkin only needs dispatch hooks and compute binding tracking;
		// skipBindings and the dispatch-specific check handle that case.
		const LONG skipAll =
			(source.NeedsHeavyTracking() || source.NeedsRecordWork()) ? 0 : 1;
		const LONG skipBindings = source.NeedsBindingState() ? 0 : 1;
		const LONG skipGraphicsBindings =
			source.NeedsGraphicsBindingState() ? 0 : 1;
		// No trackResourceMetadata gate: NeedsBindingState() is defined as
		// NeedsHeavyTracking(), so that bit was always the exact complement of
		// skipBindings - it carried no information, yet it cost a load, a store
		// and a comparison on every Present.
		const UINT64 sourceFlags = source.BuildHookWorkFlags();
		UINT64 previousWord = HookWorkFlags.load(std::memory_order_relaxed);

		// Source-state fingerprint short-circuit. The published gates are a
		// deterministic function of the captured source (flags encode every
		// source bit), so when the published values already match there is
		// nothing to do. Present calls Update() several times per frame and
		// input-thread toggles race it; without this every redundant call
		// re-stored each gate, re-ran the exchanges below and re-logged, and a
		// mask flip additionally bumped the tracking generation (invalidating
		// every command list TLS cache for the next frame).
		if (DX12HotPathState::skipAll.load(std::memory_order_relaxed) == skipAll &&
			DX12HotPathState::skipBindings.load(std::memory_order_relaxed) == skipBindings &&
			DX12HotPathState::skipGraphicsBindings.load(std::memory_order_relaxed) == skipGraphicsBindings &&
			(previousWord & ~FLAG_DRAWSRV_PENDING_RESTORE) == sourceFlags) {
			ReleaseSRWLockExclusive(&updateLock);
			return;
		}

		// These atomics are independent hot-path gates. Hook threads can tolerate
		// observing the previous frame's gate briefly, so no acquire/release
		// ordering is needed and a full fence is avoided on every refresh.
		DX12HotPathState::skipAll.store(skipAll, std::memory_order_relaxed);
		DX12HotPathState::skipBindings.store(skipBindings, std::memory_order_relaxed);
		DX12HotPathState::skipGraphicsBindings.store(skipGraphicsBindings, std::memory_order_relaxed);
		const UINT64 changedFlags = sourceFlags ^ (previousWord & ~FLAG_DRAWSRV_PENDING_RESTORE);
		if (changedFlags & FLAG_IA_PROPERTY)
			iaPropertyEpoch.fetch_add(1, std::memory_order_relaxed);
		// Direct replacements track tables even when logical view getters are off.
		// Switching getter mode also invalidates root descriptors that table-only
		// tracking did not observe.
		if (changedFlags & FLAG_GRAPHICS_SRV_TABLE)
			srvPropertyEpoch[0].fetch_add(1, std::memory_order_relaxed);
		else if (changedFlags & FLAG_GRAPHICS_SRV_PROPERTY)
			srvPropertyEpoch[0].fetch_add(2, std::memory_order_relaxed);
		if (changedFlags & FLAG_COMPUTE_SRV_PROPERTY)
			srvPropertyEpoch[1].fetch_add(1, std::memory_order_relaxed);
		UINT64 flags;
		do {
			flags = sourceFlags | (previousWord & FLAG_DRAWSRV_PENDING_RESTORE);
		} while (!HookWorkFlags.compare_exchange_weak(previousWord, flags, std::memory_order_relaxed));
		// Display mirror for the profiling HUD's header line, which cannot
		// include this header (this file reaches DX12Diag through
		// DX12CommandState, so DX12Diag cannot reach back). It is written only
		// where the word itself is written - that is, only when the state
		// actually changed - and nothing in the hot path reads it.
		DX12ProfilingHud::PublishHookWorkFlags(flags);

		const LONG mask =
			(skipAll ? 1 : 0) |
			(skipBindings ? 2 : 0) |
			(skipGraphicsBindings ? 4 : 0);
		const LONG previousMask = stateMask.exchange(mask, std::memory_order_relaxed);
		const UINT64 previousFlags = loggedHookWorkFlags.exchange(flags, std::memory_order_relaxed);
		if (previousMask != mask) {
			// Command lists cache binding-capture decisions. Mode or capture-state
			// changes must invalidate that cache, otherwise Hunting can keep using
			// a Mod-era "do not track bindings" decision and lose SRV texture tables.
			DX12CommandListRuntime::BumpTrackingGeneration();
		}
		if (previousMask != mask || previousFlags != flags) {
			DX12_LOG("DX12HotPathState",
				"\"mode\":\"%s\",\"flags\":\"0x%llx\",\"skipAll\":%ld,"
				"\"skipBindings\":%ld,\"skipGraphicsBindings\":%ld,"
				"\"hunt\":%s,\"frameAnalysis\":%s,"
				"\"shaderDump\":%s,\"shaderOverrides\":%s,\"preSkinProbe\":%s,"
				"\"preSkinBindingTrack\":%s,\"iaResidentState\":%s,"
				"\"shaderDescriptorTrack\":%s,\"drawSrvSlotReplacement\":%s",
				source.ModeName(),
				static_cast<unsigned long long>(flags),
				skipAll, skipBindings, skipGraphicsBindings,
				source.huntEnabled ? "true" : "false",
				source.frameAnalysisActive ? "true" : "false",
				source.shaderDumpActive ? "true" : "false",
				source.shaderOverrides ? "true" : "false",
				source.preSkinProbe ? "true" : "false",
				source.preSkinBindingTrack ? "true" : "false",
			source.iaResidentState ? "true" : "false",
				source.shaderDescriptorTrack ? "true" : "false",
				source.drawSrvSlotReplacement ? "true" : "false");
		}
		ReleaseSRWLockExclusive(&updateLock);
	}

};

#pragma once

// ============================================================================
// DX12ProfilingText - the writer thread's report formatter.
//
// Turns one aggregation window into the ASCII block the on-screen HUD draws.
// It runs only on the writer thread, never inside a frame, and touches nothing
// but the plain data handed to it - so it has no dependency on DX12Diag.h and
// the profiler header can include it without a cycle.
//
// The text is pure ASCII because the overlay's glyph atlas covers 32..126
// only; producing wide characters here would just force a conversion on the
// render thread.
//
// Views:
//   Snapshot - the default. One screenshot has to be enough to see what is
//              slow, so it is laid out as three columns side by side: the
//              time table on the left, the hit-rate counters in the middle,
//              and the spike/frame block on the right. Rows are tagged with a
//              column marker byte (see DX12ProfilingLayout::kColumnMark) that
//              the overlay turns into an x offset, which is what keeps the
//              layout resolution independent.
//   Compact/Summary/Top/Sections/Counters - the earlier single-column views,
//              kept because they are still handy for one specific question and
//              because the mode numbers keep working across the switch.
//
// Unit rule, applied everywhere a duration is printed:
//   < 1000us -> "123 us" (integer),  >= 1000us -> "1.23 ms".
// Frame wall times are always milliseconds.
// ============================================================================

#include "DX12ProfilingHud.h"

#include <algorithm>
#include <initializer_list>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// One aggregation window's derived numbers, computed once per summary and
// shared by both sinks - the log's frame-timeline line and the on-screen
// report - so the two can never disagree, and so counters with reset side
// effects (the per-frame draw/dispatch shards) are consumed exactly once.
struct DX12ProfilingWindow
{
	// Identify the frame the window closed on.
	const char *api = nullptr;
	void *swapChain = nullptr;
	LONG hr = 0;

	// Game frames in the window: presents that opened a frame, i.e. presents
	// the game recorded frame work for. A present the renderer produced
	// without the game advancing (frame generation) is not one of them and
	// lands in extraPresents instead, because this count is the denominator of
	// the whole report: counting generated presents would halve every
	// per-frame number while the measured code did not change.
	LONG frames = 0;
	// Presents in the window that opened no game frame - frame generation's
	// interpolated present. Display-only: it says how much of what the screen
	// showed this window came from frame generation rather than from a frame
	// the profiler measured.
	LONG extraPresents = 0;
	LONG present = 0;
	LONG frameDraws = 0;
	LONG frameDispatches = 0;
	LONG droppedFrameSummaries = 0;
	// The hook work the frames in this window actually did. Mirrored from
	// DX12HotPathState::HookWorkFlags; display only.
	UINT64 hookWorkFlags = 0;

	// Summed interval between the window's game frames. It is what WindowMs()
	// reports, and the divisor every rate on screen is taken over - the report
	// no longer derives anything per frame, precisely because this number is the
	// engine's to change.
	LONG64 frameIntervalUs = 0;
	LONG64 lastGameFrameIntervalUs = 0;
	LONG64 frameWallUs = 0;
	LONG64 outsidePresentUs = 0;
	LONG64 presentWallUs = 0;
	LONG64 maxFrameWallUs = 0;
	LONG64 maxPresentWallUs = 0;

	LONG64 presentKnownUs = 0;
	LONG64 presentOriginalUs = 0;
	LONG64 presentPostOriginalRuntimeUs = 0;
	LONG64 presentModBeginFrameUs = 0;
	LONG64 presentProfilingFlushUs = 0;
	LONG64 presentConsumeUiActionsUs = 0;
	LONG64 presentFrameCountersUs = 0;
	LONG64 presentCaptureBookkeepingUs = 0;
	LONG64 presentCaptureCompleteUs = 0;
	LONG64 presentHotPathUpdateUs = 0;
	LONG64 presentOverlayTextUs = 0;
	LONG64 presentWallMinusKnownUs = 0;
	LONG64 presentEnterCalls = 0;
	LONG64 presentLeaveCalls = 0;

	LONG64 queueExecuteStageSamples = 0;
	LONG64 queueWallCalls = 0;
	LONG64 queueWallCommandLists = 0;
	LONG64 queueEstimatedTotalUs = 0;
	LONG64 queueWrapperTotalUs = 0;
	LONG64 queueFlowTotalUs = 0;
	LONG64 queueOriginalUs = 0;
	LONG64 queueNotifyUs = 0;
	LONG64 queueRegisterUs = 0;
	LONG64 queueUnwrapUs = 0;
	LONG64 queueRebuildWorkFlagsUs = 0;
	LONG64 queueFenceCalls = 0;
	LONG64 queueSignalUs = 0;
	LONG64 queueWaitUs = 0;

	LONG64 fenceCalls = 0;
	LONG64 fenceTotalUs = 0;
	LONG64 eventWaitCalls = 0;
	LONG64 eventWaitTotalUs = 0;
	LONG64 systemWaitCalls = 0;
	LONG64 systemWaitTotalUs = 0;

	LONG64 workerTaskCalls = 0;
	LONG64 workerTaskUs = 0;
	LONG64 workerWaitCalls = 0;
	LONG64 workerWaitUs = 0;
	LONG64 workerIdleWaitUs = 0;
	LONG64 workerDrainWaitUs = 0;

	// The two totals the header publishes, both over the same rows the left
	// table ranks (no sub-keyed CPU-stage rows, no zero-time rows, the game's
	// own Present/Wait excluded):
	//
	//   ourAllUs  - every row's full time. This is the historical "SUM ours"
	//               and it stays on screen as the upper bound, because a
	//               nested scope is counted once by its own row and again by
	//               every row enclosing it.
	//   ourRootUs - only the samples taken at the top of the instrumented call
	//               tree (Bucket::rootUs), so each interval is counted exactly
	//               once. This is OUR TOTAL.
	//
	// Blocked time is in ourAllUs (those rows are on screen) but never in
	// ourRootUs: a worker thread sleeping for a task and a wait on a fence cost
	// wall time without costing CPU, and adding them to a total that answers
	// "how much of the frame did our hooks eat" would drown the answer.
	LONG64 ourRootUs = 0;
	LONG64 ourAllUs = 0;
	LONG ourRootRows = 0;
	LONG ourAllRows = 0;

	// How long the window lasted, in milliseconds: the summed present-to-present
	// interval of the frames it holds. It is the divisor of every rate the
	// report prints, and it is deliberately the window's own wall clock rather
	// than a frame count: the engine - and a frame generation toggle - decides
	// how long a frame is, so a frame count is not a unit a cost can be quoted
	// in and still compared with another session.
	double WindowMs() const
	{
		return static_cast<double>(frameIntervalUs) / 1000.0;
	}
};

// A flattened bucket. The profiler's own Bucket carries a sub-key and a kind
// that the report never shows, so the formatter takes this instead and stays
// independent of the profiler's layout.
struct DX12ProfilingRow
{
	const char *name = nullptr;
	LONG64 calls = 0;
	LONG64 totalUs = 0;
	LONG64 maxUs = 0;
	LONG64 items = 0;
	// Time accumulated at the top of the instrumented call tree. Zero means
	// every sample of this row was taken inside another instrumented scope, so
	// it is already part of its parent's total - the HUD marks those rows.
	LONG64 rootUs = 0;
};

// One non-zero failure counter, while the middle column ranks them. A
// file-scope type because the project bans types declared inside functions.
struct DX12ProfilingFailureRow
{
	const char *label = nullptr;
	LONG64 calls = 0;
};

// Which buckets the report treats as ours. Defined once, here, because both
// sinks use it: the report formatter to decide which rows the table lists, the
// profiler's window builder to sum the two totals - and a second copy of these
// rules is exactly how an on-screen number and a logged one start disagreeing.
struct DX12ProfilingClassify
{
	// Work that is the game's or the OS's, seen from inside our hooks: the
	// game's own Present, the waits it performs, and the game's real
	// ExecuteCommandLists. It happens with or without this DLL loaded, so it is
	// kept out of the time table, out of the spike ranking and out of both
	// totals. It stays visible in the frame block of the right column.
	static bool ObservedOnly(const char *name)
	{
		if (!name)
			return true;
		if (!strcmp(name, "Present.original_present") ||
			!strcmp(name, "Present.original_present_skip") ||
			!strcmp(name, "Wait.system") ||
			!strcmp(name, "Wait.event"))
			return true;
		// The game's real ExecuteCommandLists, executed from inside our hook.
		if (!strncmp(name, "Queue.original", 14))
			return true;
		// Driver work timed from inside one of our wrappers: the paired
		// "<api>.Original" scope of every Create.*Wrapper is the call that goes
		// into the driver (CopyDescriptors, CreateHeap, CreateCommittedResource),
		// and WrapperLifetime.DriverRelease is the Release cascade a wrapper's
		// destructor triggers. Both are real time on the frame, but they are not
		// ours to optimise - and reading them as ours is what sent this session
		// after a global lock that turned out not to be the cost.
		const size_t length = strlen(name);
		static const char kOriginalSuffix[] = ".Original";
		constexpr size_t kOriginalLength = sizeof(kOriginalSuffix) - 1;
		if (length > kOriginalLength &&
			!strcmp(name + length - kOriginalLength, kOriginalSuffix))
			return true;
		return strstr(name, "WrapperLifetime.DriverRelease") != nullptr;
	}

	// Time a thread spent blocked rather than working: our own worker threads
	// idling for a task, and the wait buckets. Real wall time, no CPU - and on
	// a session where the collect queue has nothing to do, Worker.wait.idle
	// alone would cover a whole frame and make OUR TOTAL read ~100% no matter
	// what our code costs.
	static bool WaitOnly(const char *name)
	{
		if (!name)
			return false;
		return !strncmp(name, "Wait.", 5) || !strncmp(name, "Worker.wait", 11);
	}

	// A row that may contribute to OUR TOTAL.
};

// Every counter the report names, in the order the fields are defined. The
// table below is the single place a bucket name is written down, so a rename
// in the profiler shows up as a field that never matches rather than as a
// wrong number.
enum class DX12ProfilingField : int
{
	// IA negative cache.
	IaNegCacheHit = 0,
	IaNegVerdictRuns,
	IaNegVerdictNegative,
	IaNegVerdictGated,
	IaDictionaryReject,
	// Pre-skin verdict layers.
	PreSkinVerdictDispatchHits,
	PreSkinVerdictEarlyHits,
	PreSkinVerdictResidentHits,
	PreSkinVerdictTemplateHits,
	PreSkinVerdictTemplateFingerprintHits,
	PreSkinVerdictGeometryHits,
	PreSkinVerdictKeyMatches,
	PreSkinVerdictBindingStateInvalid,
	PreSkinVerdictIdentityProbeRuns,
	PreSkinVerdictIdentityProbeHits,
	PreSkinPlanCacheLookups,
	PreSkinPlanCacheNegativeHits,
	// Pre-skin binding store.
	PreSkinBindingCacheCalls,
	PreSkinBindingCacheHits,
	PreSkinBindingCacheMisses,
	PreSkinBindingCacheStores,
	PreSkinStoreCommitted,
	PreSkinStoreStillInvalidAfterCollect,
	PreSkinValidatePass,
	// Descriptor copy.
	DescCopyChanged,
	DescCopyUnchanged,
	DescCopyDirectPath,
	DescCopyLockedPath,
	DescriptorHeapChanged,
	DescResolveFailure,
	DescHeapCacheHit,
	DescCopySlots,
	DescCopyBlocks,
	// Draw/dispatch fast paths.
	FastForward,
	DrawNoopFastPathAttempts,
	DrawNoopFastPathForwarded,
	DrawNoopFastPathNonNoopDecision,
	IaBindFastPath,
	IaBindSlowPath,
	IaPreSkinRedirectGated,
	PreSkinRedirectNegMiss,
	PreSkinRedirectNegHit,
	PreSkinRedirectViewNegHit,
	// Frame block (right column). Present.original_present and the wait
	// buckets are the game's own cost, observed rather than spent by us; the
	// queue buckets are the ExecuteCommandLists wrapper.
	PresentOriginalPresent,
	PresentOverlayText,
	PresentProfilingFlush,
	WaitSystem,
	WaitEvent,
	FenceOp,
	QueueWrapperTotal,
	QueueWait,
	QueueSignal,
	// Pre-skin failure counters. Listed only while non-zero: a healthy session
	// would otherwise spend a dozen rows saying nothing.
	PreSkinStoreNoSnapshot,
	PreSkinStoreNotStable,
	PreSkinStoreRuntimeDescriptorsUnstable,
	PreSkinStoreObservedSlotsInvalid,
	PreSkinValidateNoBindings,
	PreSkinValidateHeap,
	PreSkinValidateRootSignature,
	PreSkinValidateRootDescriptor,
	PreSkinValidateConstants,
	PreSkinValidateSlotCountMismatch,
	PreSkinValidateNoObservedHeap,
	PreSkinValidateTableUnresolved,
	PreSkinValidateSlotOutOfRange,
	PreSkinValidateHeapRecordUnresolved,
	PreSkinValidateSlotIdentityUnreadable,
	PreSkinValidateSlotValueId,
	PreSkinValidateSlotVersion,
	PreSkinValidateSerialChurn,
	PreSkinValidateNoContext,
	PreSkinValidateNoSerial,
	// The "no snapshot" guard split by why there is no snapshot: never
	// collected (nothing to reuse, the collector is the only way forward) or
	// collected and then rejected as invalid (the live bindings moved).
	PreSkinValidateNoBindingsNeverCollected,
	PreSkinValidateNoBindingsInvalidated,
	// The heap-record resolve's cache-miss fallback: a slot whose set-
	// associative entry is gone is not a dangling record, and counting the
	// fallback separately keeps the two distinguishable.
	PreSkinValidateHeapRecordCacheMiss,
	// Which term of the resident-snapshot validator rejected it, and which of
	// the three ways the binding-identity probe can fail. The snapshot
	// validator is the gate in front of the zero-work verdict path, so the
	// largest counter here names the term that decides whether a dispatch pays
	// for a full binding collection. PreSkinValidateRootDescriptor already
	// exists above and is now recorded on the "the snapshot recorded this root
	// and it is gone" branch specifically.
	PreSkinValidateRootAddedUnobserved,
	PreSkinValidateConstantsInvalid,
	PreSkinValidateConstantsMaxSet,
	PreSkinValidateConstantsValues,
	PreSkinValidateConstantsAdded,
	PreSkinIdentityProbeNoState,
	PreSkinIdentityProbeStateMismatch,
	// Which term of the Execute-level negative-verdict guard rejected reuse.
	// Exactly one of these fires per rejected dispatch, so the largest one is
	// the term that decides whether the zero-cost verdict path is reachable.
	ExecVerdictBlockedCsHashZero,
	ExecVerdictBlockedProbeNotValid,
	ExecVerdictBlockedProbeApplied,
	ExecVerdictBlockedEpoch,
	ExecVerdictBlockedBindings,
	ExecVerdictBlockedIdentityProbe,
	ExecVerdictBlockedFingerprint,

	Count,
};

struct DX12ProfilingFieldDef
{
	const char *name;    // exact bucket name as recorded by the profiler
	const char *label;   // short label used on screen
	DX12ProfilingField id;
	bool failureOnly;    // only listed while non-zero
};

struct DX12ProfilingFieldValue
{
	LONG64 calls = 0;
	LONG64 items = 0;
	LONG64 totalUs = 0;
	LONG64 maxUs = 0;
};

// The bucket names the Snapshot view reads. Every string here was checked
// against a DX12_PROF_* call site; a name that no longer exists simply reads
// zero and is called out in the HUD's own documentation as a stale entry.
inline constexpr DX12ProfilingFieldDef kDX12ProfilingFields[] = {
	{ "Rm.IaNegCacheHit", "IaNegCacheHit", DX12ProfilingField::IaNegCacheHit, false },
	{ "Rm.IaNegVerdictRuns", "IaNegVerdictRuns", DX12ProfilingField::IaNegVerdictRuns, false },
	{ "Rm.IaNegVerdictNegative", "IaNegVerdictNegative", DX12ProfilingField::IaNegVerdictNegative, false },
	{ "Rm.IaNegVerdictGated", "IaNegVerdictGated", DX12ProfilingField::IaNegVerdictGated, false },
	{ "Rm.IaDictionaryReject", "IaDictionaryReject", DX12ProfilingField::IaDictionaryReject, false },

	{ "Rm.PreSkinVerdictDispatchHits", "VerdictDispatchHits", DX12ProfilingField::PreSkinVerdictDispatchHits, false },
	{ "Rm.PreSkinVerdictEarlyHits", "VerdictEarlyHits", DX12ProfilingField::PreSkinVerdictEarlyHits, false },
	{ "Rm.PreSkinVerdictResidentHits", "VerdictResidentHits", DX12ProfilingField::PreSkinVerdictResidentHits, false },
	{ "Rm.PreSkinVerdictTemplateHits", "VerdictTemplateHits", DX12ProfilingField::PreSkinVerdictTemplateHits, false },
	{ "Rm.PreSkinVerdictTemplateFingerprintHits", "VerdictTemplateFpHits", DX12ProfilingField::PreSkinVerdictTemplateFingerprintHits, false },
	{ "Rm.PreSkinVerdictGeometryHits", "VerdictGeometryHits", DX12ProfilingField::PreSkinVerdictGeometryHits, false },
	{ "Rm.PreSkinVerdictKeyMatches", "VerdictKeyMatches", DX12ProfilingField::PreSkinVerdictKeyMatches, false },
	{ "Rm.PreSkinVerdictBindingStateInvalid", "VerdictBindingInvalid", DX12ProfilingField::PreSkinVerdictBindingStateInvalid, false },
	{ "Rm.PreSkinVerdictIdentityProbeRuns", "IdentityProbeRuns", DX12ProfilingField::PreSkinVerdictIdentityProbeRuns, false },
	{ "Rm.PreSkinVerdictIdentityProbeHits", "IdentityProbeHits", DX12ProfilingField::PreSkinVerdictIdentityProbeHits, false },
	{ "Rm.PreSkinPlanCacheLookups", "PlanCacheLookups", DX12ProfilingField::PreSkinPlanCacheLookups, false },
	{ "Rm.PreSkinPlanCacheNegativeHits", "PlanCacheNegHits", DX12ProfilingField::PreSkinPlanCacheNegativeHits, false },

	{ "Rm.PreSkinBindingCacheCalls", "BindingCacheCalls", DX12ProfilingField::PreSkinBindingCacheCalls, false },
	{ "Rm.PreSkinBindingCacheHits", "BindingCacheHits", DX12ProfilingField::PreSkinBindingCacheHits, false },
	{ "Rm.PreSkinBindingCacheMisses", "BindingCacheMisses", DX12ProfilingField::PreSkinBindingCacheMisses, false },
	{ "Rm.PreSkinBindingCacheStores", "BindingCacheStores", DX12ProfilingField::PreSkinBindingCacheStores, false },
	{ "Rm.PreSkinStoreCommitted", "StoreCommitted", DX12ProfilingField::PreSkinStoreCommitted, false },
	{ "Rm.PreSkinStoreStillInvalidAfterCollect", "StoreStillInvalidAfter", DX12ProfilingField::PreSkinStoreStillInvalidAfterCollect, false },
	{ "Rm.PreSkinValidatePass", "StoreValidatePass", DX12ProfilingField::PreSkinValidatePass, false },

	{ "Rm.DescCopyChanged", "DescCopyChanged", DX12ProfilingField::DescCopyChanged, false },
	{ "Rm.DescCopyUnchanged", "DescCopyUnchanged", DX12ProfilingField::DescCopyUnchanged, false },
	{ "Rm.DescCopyDirectPath", "DescCopyDirectPath", DX12ProfilingField::DescCopyDirectPath, false },
	{ "Rm.DescCopyLockedPath", "DescCopyLockedPath", DX12ProfilingField::DescCopyLockedPath, false },
	{ "Rm.DescriptorHeapChanged", "DescriptorHeapChanged", DX12ProfilingField::DescriptorHeapChanged, false },
	{ "Desc.ResolveFailure", "Desc.ResolveFailure", DX12ProfilingField::DescResolveFailure, false },
	{ "Lock.Desc.HeapCacheHit", "Lock.HeapCacheHit", DX12ProfilingField::DescHeapCacheHit, false },
	{ "Desc.CopySlots", "Desc.CopySlots(items)", DX12ProfilingField::DescCopySlots, false },
	{ "Desc.CopyBlocks", "Desc.CopyBlocks(items)", DX12ProfilingField::DescCopyBlocks, false },

	{ "FastForward", "FastForward", DX12ProfilingField::FastForward, false },
	{ "Rm.DrawNoopFastPathAttempts", "DrawNoopFastPathAttempts", DX12ProfilingField::DrawNoopFastPathAttempts, false },
	{ "Rm.DrawNoopFastPathForwarded", "DrawNoopFastPathForwarded", DX12ProfilingField::DrawNoopFastPathForwarded, false },
	{ "Rm.DrawNoopFastPathNonNoopDecision", "DrawNoopNonNoopDecision", DX12ProfilingField::DrawNoopFastPathNonNoopDecision, false },
	{ "Rm.IaBindFastPath", "IaBindFastPath", DX12ProfilingField::IaBindFastPath, false },
	{ "Rm.IaBindSlowPath", "IaBindSlowPath", DX12ProfilingField::IaBindSlowPath, false },
	{ "Rm.IaPreSkinRedirectGated", "IaPreSkinRedirectGated", DX12ProfilingField::IaPreSkinRedirectGated, false },
	{ "Rm.PreSkinRedirectNegMiss", "PreSkinRedirectNegMiss", DX12ProfilingField::PreSkinRedirectNegMiss, false },
	{ "Rm.PreSkinRedirectNegHit", "PreSkinRedirectNegHit", DX12ProfilingField::PreSkinRedirectNegHit, false },
	{ "Rm.PreSkinRedirectViewNegHit", "PreSkinRedirectViewNegHit", DX12ProfilingField::PreSkinRedirectViewNegHit, false },

	{ "Present.original_present", "Present.original", DX12ProfilingField::PresentOriginalPresent, false },
	{ "Present.overlay_text_record", "HUD text record", DX12ProfilingField::PresentOverlayText, false },
	{ "Present.profiling_and_hotpath_flush", "profiling flush", DX12ProfilingField::PresentProfilingFlush, false },
	{ "Wait.system", "Wait.system", DX12ProfilingField::WaitSystem, false },
	{ "Wait.event", "Wait.event", DX12ProfilingField::WaitEvent, false },
	{ "Fence.op", "Fence.op", DX12ProfilingField::FenceOp, false },
	{ "Queue.wrapper_total", "ExecuteCmdLists", DX12ProfilingField::QueueWrapperTotal, false },
	{ "Api.QueueWait", "Api.QueueWait", DX12ProfilingField::QueueWait, false },
	{ "Api.QueueSignal", "Api.QueueSignal", DX12ProfilingField::QueueSignal, false },

	{ "Rm.PreSkinStoreNoSnapshot", "StoreNoSnapshot", DX12ProfilingField::PreSkinStoreNoSnapshot, true },
	{ "Rm.PreSkinStoreNotStable", "StoreNotStable", DX12ProfilingField::PreSkinStoreNotStable, true },
	{ "Rm.PreSkinStoreRuntimeDescriptorsUnstable", "StoreRuntimeDescUnstable", DX12ProfilingField::PreSkinStoreRuntimeDescriptorsUnstable, true },
	{ "Rm.PreSkinStoreObservedSlotsInvalid", "StoreObservedSlotsInvalid", DX12ProfilingField::PreSkinStoreObservedSlotsInvalid, true },
	{ "Rm.PreSkinValidateNoBindings", "ValidNoBindings", DX12ProfilingField::PreSkinValidateNoBindings, true },
	{ "Rm.PreSkinValidateHeap", "ValidHeap", DX12ProfilingField::PreSkinValidateHeap, true },
	{ "Rm.PreSkinValidateRootSignature", "ValidRootSignature", DX12ProfilingField::PreSkinValidateRootSignature, true },
	{ "Rm.PreSkinValidateRootDescriptor", "ValidRootDescriptor", DX12ProfilingField::PreSkinValidateRootDescriptor, true },
	{ "Rm.PreSkinValidateConstants", "ValidConstants", DX12ProfilingField::PreSkinValidateConstants, true },
	{ "Rm.PreSkinValidateSlotCountMismatch", "ValidSlotCountMismatch", DX12ProfilingField::PreSkinValidateSlotCountMismatch, true },
	{ "Rm.PreSkinValidateNoObservedHeap", "ValidNoObservedHeap", DX12ProfilingField::PreSkinValidateNoObservedHeap, true },
	{ "Rm.PreSkinValidateTableUnresolved", "ValidTableUnresolved", DX12ProfilingField::PreSkinValidateTableUnresolved, true },
	{ "Rm.PreSkinValidateSlotOutOfRange", "ValidSlotOutOfRange", DX12ProfilingField::PreSkinValidateSlotOutOfRange, true },
	{ "Rm.PreSkinValidateHeapRecordUnresolved", "ValidHeapRecordUnresolved", DX12ProfilingField::PreSkinValidateHeapRecordUnresolved, true },
	{ "Rm.PreSkinValidateSlotIdentityUnreadable", "ValidSlotIdentityUnreadable", DX12ProfilingField::PreSkinValidateSlotIdentityUnreadable, true },
	{ "Rm.PreSkinValidateSlotValueId", "ValidSlotValueId", DX12ProfilingField::PreSkinValidateSlotValueId, true },
	{ "Rm.PreSkinValidateSlotVersion", "ValidSlotVersion", DX12ProfilingField::PreSkinValidateSlotVersion, true },
	{ "Rm.PreSkinValidateSerialChurn", "ValidSerialChurn", DX12ProfilingField::PreSkinValidateSerialChurn, true },
	{ "Rm.PreSkinValidateNoContext", "ValidNoContext", DX12ProfilingField::PreSkinValidateNoContext, true },
	{ "Rm.PreSkinValidateNoSerial", "ValidNoSerial", DX12ProfilingField::PreSkinValidateNoSerial, true },
	{ "Rm.PreSkinValidateNoBindingsNeverCollected", "ValidNoSnapshotYet", DX12ProfilingField::PreSkinValidateNoBindingsNeverCollected, true },
	{ "Rm.PreSkinValidateNoBindingsInvalidated", "ValidSnapshotInvalid", DX12ProfilingField::PreSkinValidateNoBindingsInvalidated, true },
	{ "Rm.PreSkinValidateHeapRecordCacheMiss", "ValidHeapRecordCacheMiss", DX12ProfilingField::PreSkinValidateHeapRecordCacheMiss, true },

	// The resident-snapshot validator's own terms, plus the identity probe's
	// three failure modes. Failure-only, so the rows that appear are the ones
	// currently blocking the zero-work verdict path.
	{ "Rm.PreSkinValidateRootAddedUnobserved", "ValidRootAddedUnobserved", DX12ProfilingField::PreSkinValidateRootAddedUnobserved, true },
	{ "Rm.PreSkinValidateConstantsInvalid", "ValidConstantsInvalid", DX12ProfilingField::PreSkinValidateConstantsInvalid, true },
	{ "Rm.PreSkinValidateConstantsMaxSet", "ValidConstantsMaxSet", DX12ProfilingField::PreSkinValidateConstantsMaxSet, true },
	{ "Rm.PreSkinValidateConstantsValues", "ValidConstantsValues", DX12ProfilingField::PreSkinValidateConstantsValues, true },
	{ "Rm.PreSkinValidateConstantsAdded", "ValidConstantsAdded", DX12ProfilingField::PreSkinValidateConstantsAdded, true },
	{ "Rm.PreSkinIdentityProbeNoState", "IdentityProbeNoState", DX12ProfilingField::PreSkinIdentityProbeNoState, true },
	{ "Rm.PreSkinIdentityProbeStateMismatch", "IdentityProbeStateMismatch", DX12ProfilingField::PreSkinIdentityProbeStateMismatch, true },

	// The Execute-level verdict guard's rejection reasons. Failure-only: a
	// healthy window shows none of them, and the one that does appear is the
	// answer to "why is the zero-cost verdict path never taken".
	{ "Rm.ExecVerdictBlockedCsHashZero", "ExecVerdictNoCsHash", DX12ProfilingField::ExecVerdictBlockedCsHashZero, true },
	{ "Rm.ExecVerdictBlockedProbeNotValid", "ExecVerdictNoProbe", DX12ProfilingField::ExecVerdictBlockedProbeNotValid, true },
	{ "Rm.ExecVerdictBlockedProbeApplied", "ExecVerdictApplied", DX12ProfilingField::ExecVerdictBlockedProbeApplied, true },
	{ "Rm.ExecVerdictBlockedEpoch", "ExecVerdictEpoch", DX12ProfilingField::ExecVerdictBlockedEpoch, true },
	{ "Rm.ExecVerdictBlockedBindings", "ExecVerdictBindings", DX12ProfilingField::ExecVerdictBlockedBindings, true },
	{ "Rm.ExecVerdictBlockedIdentityProbe", "ExecVerdictIdentity", DX12ProfilingField::ExecVerdictBlockedIdentityProbe, true },
	{ "Rm.ExecVerdictBlockedFingerprint", "ExecVerdictFingerprint", DX12ProfilingField::ExecVerdictBlockedFingerprint, true },
};

// How many rows of the table above are failure counters. The middle column
// ranks them, so it needs one slot per candidate; deriving the count from the
// table means a new failure counter cannot silently overflow that ranking.
inline constexpr int CountFailureFields()
{
	int count = 0;
	for (const DX12ProfilingFieldDef &def : kDX12ProfilingFields) {
		if (def.failureOnly)
			++count;
	}
	return count;
}

inline constexpr int kDX12ProfilingFailureFieldCount = CountFailureFields();

// One window's worth of the counters above, filled in a single pass over the
// ranked rows. Matching is a first-character test followed by strcmp against
// ~60 names, run once per published report on the writer thread - the cost is
// bounded and off the frame path, which is why it does not need a hash table.
struct DX12ProfilingFields
{
	DX12ProfilingFieldValue value[static_cast<int>(DX12ProfilingField::Count)] = {};

	void Fill(const DX12ProfilingRow *rows, UINT rowCount)
	{
		for (UINT row = 0; row < rowCount; ++row) {
			const char *name = rows[row].name;
			if (!name)
				continue;
			for (const DX12ProfilingFieldDef &def : kDX12ProfilingFields) {
				if (def.name[0] != name[0] || strcmp(def.name, name) != 0)
					continue;
				DX12ProfilingFieldValue &slot =
					value[static_cast<int>(def.id)];
				slot.calls = rows[row].calls;
				slot.items = rows[row].items;
				slot.totalUs = rows[row].totalUs;
				slot.maxUs = rows[row].maxUs;
				break;
			}
		}
	}

	const DX12ProfilingFieldValue &Get(DX12ProfilingField id) const
	{
		return value[static_cast<int>(id)];
	}
};

class DX12ProfilingText
{
public:
	// Widest name field a ranked row uses; RowNameWidth() lowers it on a screen
	// too narrow to spend this much on a name.
	static constexpr int kRowNameWidth = 30;

	// Returns the number of bytes written (excluding the terminator). The
	// result always fits `capacity` and is always NUL-terminated.
	static size_t Format(
		char *out, size_t capacity, DX12ProfilingHud::Mode mode,
		const DX12ProfilingWindow &window,
		const DX12ProfilingRow *rows, UINT rowCount,
		const DX12ProfilingCommandEntry *commandLists = nullptr, UINT commandListCount = 0,
		const DX12ProfilingCommandEntry *commands = nullptr, UINT commandCount = 0);

private:
	using Layout = DX12ProfilingLayout;

	struct RejectionReason
	{
		const char *label;
		DX12ProfilingField id;
	};

	// --- the report buffer ---------------------------------------------------
	struct Emitter
	{
		char *out;
		size_t capacity;
		size_t used;
		// Characters one full-width line may carry, from the measured budget.
		int lineChars;

		void Line(const char *fmt, ...);
		void ColumnSegment(int column, const char *text);
		void Newline();
		void Append(const char *text, size_t length);
		bool Full() const { return used + 2 >= capacity; }
	};

	// --- one staged column ---------------------------------------------------
	// Every page builds its columns independently and interleaves them
	// afterwards, so a column that runs out of content stops contributing to a
	// row instead of shifting the ones below it. Lines are staged, not streamed,
	// and each column carries its own row cap and measured text width.
	struct Column
	{
		// Sized for the whole report rather than for one column's cap: the
		// per-column cap lives in `capacity`, the measured width in `maxChars`,
		// and the difference costs a few kilobytes of writer-thread stack.
		char text[Layout::kMaxReportLines][Layout::kMaxColumnChars + 1];
		int capacity;
		int maxChars;
		int count = 0;

		Column(int maxRows, int chars) : capacity(maxRows),
			maxChars(chars > 0 && chars <= Layout::kMaxColumnChars
				? chars : Layout::kMaxColumnChars) {}

		void Line(const char *fmt, ...);
		int Room() const { return capacity - count; }
		bool Full() const { return count >= capacity; }
	};

	// --- unit formatting -----------------------------------------------------
	// "123 us" below a millisecond, "1.23 ms" from there up. Every duration in
	// the report goes through one of these, so the rule cannot drift between
	// columns.
	static void FormatUs(char *out, size_t capacity, LONG64 us);
	// The same rule, compact ("252us" / "8.64ms"), for rows that also carry a
	// bucket name.
	static void FormatUsCompact(char *out, size_t capacity, LONG64 us);
	// A cost rate: total microseconds over the window's own milliseconds, i.e.
	// what the bucket costs per second of wall clock. It is the one duration
	// form that does not move with the frame budget - see BuildTimeTable.
	static void FormatUsRate(
		char *out, size_t capacity, LONG64 totalUs, double windowMs);
	// A call rate: what the row does per second of wall clock. Same reasoning as
	// FormatUsRate - it is the frame-rate-independent form of a call count.
	static void FormatRate(
		char *out, size_t capacity, LONG64 count, double windowMs);
	// "name=12.3%": a numerator's share of its denominator as one string, so
	// no two rows can format the same ratio differently. A non-zero ratio below
	// 1% keeps two decimals - a resolution failure at 0.02% must not print as
	// "0.0%", which reads as none.
	static void FormatShare(
		char *out, size_t capacity, const char *label,
		LONG64 numerator, LONG64 denominator);
	static double Percent(LONG64 numerator, LONG64 denominator);
	static bool Flagged(LONG64 maxUs) { return maxUs >= 1000; }

	// A bucket that measures the game rather than this mod stays visible in the
	// right column's frame block but is kept out of the time table and out of
	// the spike ranking. See DX12ProfilingClassify, which both sinks share.
	static bool ObservedOnly(const char *name)
	{
		return DX12ProfilingClassify::ObservedOnly(name);
	}
	static bool StartsWith(const char *name, const char *prefix);

	// --- one screen's worth of report ---------------------------------------
	// The measured budget plus the row count that fits both the screen and the
	// report's character ceiling. Every page takes one of these, which is why no
	// page can lay itself out for a screen it is not drawn on.
	struct Page
	{
		DX12ProfilingBudget budget;
		int rows = 0;

		int ColumnChars(int column) const
		{
			return column >= 0 && column < Layout::kColumnCount
				? budget.columnChars[column] : 0;
		}
	};

	static void FormatOverview(
		Emitter &e, const Page &page, const DX12ProfilingWindow &window,
		const DX12ProfilingRow *rows, UINT rowCount);
	static void FormatBuckets(
		Emitter &e, const Page &page, const DX12ProfilingWindow &window,
		const DX12ProfilingRow *rows, UINT rowCount);
	static void FormatCounters(
		Emitter &e, const Page &page, const DX12ProfilingWindow &window,
		const DX12ProfilingRow *rows, UINT rowCount);
	static void FormatTopCommandEntries(
		Emitter &e, const Page &page, const DX12ProfilingWindow &window,
		const char *heading, const DX12ProfilingCommandEntry *entries, UINT entryCount,
		bool isCommandList = true);
	static void FormatCtoWarning(
		Emitter &e, const Page &page, const DX12ProfilingWindow &window);

	static void BuildTimeTable(
		Column &column, const DX12ProfilingWindow &window,
		const DX12ProfilingRow *rows, UINT rowCount, UINT *shownRows);
	static void BuildStageOverview(
		Column &column, const DX12ProfilingWindow &window,
		const DX12ProfilingRow *rows, UINT rowCount);
	static void BuildRatioColumn(
		Column &column, const DX12ProfilingWindow &window,
		const DX12ProfilingFields &fields);
	static void BuildFrameColumn(
		Column &column, const DX12ProfilingWindow &window,
		const DX12ProfilingRow *rows, UINT rowCount,
		const DX12ProfilingFields &fields);
	static UINT SelectByMax(
		const DX12ProfilingRow *rows, UINT rowCount,
		const DX12ProfilingRow **top, UINT topCapacity);

	// Row flags. Both are two characters wide so a row can carry either, both
	// or neither without the columns drifting.
	static void RowFlags(char *out, size_t capacity, const DX12ProfilingRow &row);
	// "name <us/s> <calls/s> <max> <flags>": the ranked-row format the Buckets
	// and Counters pages share, so one bucket cannot be printed two ways on one
	// screen. Every number is frame-rate independent - see BuildTimeTable.
	static void CountRow(char *out, size_t capacity, const DX12ProfilingRow &row,
		double windowMs, int width);
	// "name <calls>/s <max> <flags>": the same idea for the Rm.* verification
	// counters, whose per-second number is a rate rather than a cost.
	static void CounterRow(char *out, size_t capacity, const DX12ProfilingRow &row,
		double windowMs, int width);
	// Characters a ranked row can spend on its name, given the column budget the
	// render thread measured. The name is what shrinks when the screen is narrow;
	// the numbers never do.
	static int RowNameWidth(int width);

	// Page furniture. Every page starts with the same title block, so a
	// screenshot says which page, which build and which window it is.
	static void PageTitle(Emitter &e, const DX12ProfilingWindow &window);
	static void OverviewTitle(
		Emitter &e, const DX12ProfilingWindow &window, UINT shownRows);
	static void OverviewLegend(Emitter &e);
	static void UnitsLegend(Emitter &e);

	// Writes three staged columns as interleaved rows: screen row `r` carries
	// row `r` of each column, and a column that runs out simply stops
	// contributing to that row.
	static void EmitColumns(
		Emitter &e, const Column *left, const Column *middle, const Column *right);
	static size_t CopyDomainOf(const char *name, char *out, size_t capacity);
	static const char *DomainOf(const char *name);
	static size_t Utf8Step(const char *s, size_t len, int *outCells);
	static void FormatUtf8Field(char *out, size_t outCap, const char *src, int widthCells);
};

inline size_t DX12ProfilingText::Utf8Step(const char *s, size_t len, int *outCells)
{
	if (!s || len == 0) {
		if (outCells)
			*outCells = 0;
		return 0;
	}
	const unsigned char b0 = static_cast<unsigned char>(s[0]);
	if (b0 < 0x80) {
		if (outCells)
			*outCells = (b0 == '\n' || b0 == '\r') ? 0 : 1;
		return 1;
	}
	uint32_t cp = 0;
	size_t step = 1;
	if ((b0 & 0xE0) == 0xC0 && len >= 2 &&
		(static_cast<unsigned char>(s[1]) & 0xC0) == 0x80) {
		cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[1]) & 0x3Fu);
		step = 2;
	} else if ((b0 & 0xF0) == 0xE0 && len >= 3 &&
		(static_cast<unsigned char>(s[1]) & 0xC0) == 0x80 &&
		(static_cast<unsigned char>(s[2]) & 0xC0) == 0x80) {
		cp = ((b0 & 0x0Fu) << 12) |
			((static_cast<unsigned char>(s[1]) & 0x3Fu) << 6) |
			(static_cast<unsigned char>(s[2]) & 0x3Fu);
		step = 3;
	} else if ((b0 & 0xF8) == 0xF0 && len >= 4 &&
		(static_cast<unsigned char>(s[1]) & 0xC0) == 0x80 &&
		(static_cast<unsigned char>(s[2]) & 0xC0) == 0x80 &&
		(static_cast<unsigned char>(s[3]) & 0xC0) == 0x80) {
		cp = ((b0 & 0x07u) << 18) |
			((static_cast<unsigned char>(s[1]) & 0x3Fu) << 12) |
			((static_cast<unsigned char>(s[2]) & 0x3Fu) << 6) |
			(static_cast<unsigned char>(s[3]) & 0x3Fu);
		step = 4;
	}
	const bool wide =
		(cp >= 0x1100u && cp <= 0x115Fu) ||
		(cp >= 0x2E80u && cp <= 0x9FFFu) ||
		(cp >= 0xAC00u && cp <= 0xD7A3u) ||
		(cp >= 0xF900u && cp <= 0xFAFFu) ||
		(cp >= 0xFE10u && cp <= 0xFE6Fu) ||
		(cp >= 0xFF00u && cp <= 0xFF60u) ||
		(cp >= 0xFFE0u && cp <= 0xFFE6u) ||
		(cp >= 0x1F300u && cp <= 0x1FAFFu) ||
		(cp >= 0x20000u && cp <= 0x3FFFDu);
	if (outCells)
		*outCells = wide ? 2 : 1;
	return step;
}

inline void DX12ProfilingText::FormatUtf8Field(
	char *out, size_t outCap, const char *src, int widthCells)
{
	if (!out || outCap == 0)
		return;
	if (!src || !src[0])
		src = "?";
	const size_t srcLen = strlen(src);
	size_t inPos = 0;
	size_t outPos = 0;
	int cells = 0;
	while (inPos < srcLen) {
		int stepCells = 0;
		const size_t step = Utf8Step(src + inPos, srcLen - inPos, &stepCells);
		if (step == 0)
			break;
		if (widthCells > 0 && cells + stepCells > widthCells)
			break;
		if (outPos + step >= outCap)
			break;
		memcpy(out + outPos, src + inPos, step);
		outPos += step;
		inPos += step;
		cells += stepCells;
	}
	while (cells < widthCells && outPos + 1 < outCap) {
		out[outPos++] = ' ';
		++cells;
	}
	out[outPos] = '\0';
}

// ----------------------------------------------------------------------------
// Emitter / Column plumbing.
// ----------------------------------------------------------------------------
inline void DX12ProfilingText::Emitter::Append(const char *text, size_t length)
{
	if (!text || !length || Full())
		return;
	size_t room = capacity - used - 1;
	if (length > room)
		length = room;
	memcpy(out + used, text, length);
	used += length;
	out[used] = '\0';
}

inline void DX12ProfilingText::Emitter::Line(const char *fmt, ...)
{
	if (Full())
		return;
	char buffer[512];
	va_list args;
	va_start(args, fmt);
	const int written = _vsnprintf_s(
		buffer, sizeof(buffer), _TRUNCATE, fmt, args);
	va_end(args);
	if (written <= 0)
		return;
	size_t length = static_cast<size_t>(written);
	// Cut, not wrapped: a full-width line longer than the screen would run off
	// its right edge with no sign that anything was lost, so it is cut at the
	// measured display-cell width on a UTF-8 codepoint boundary.
	if (lineChars > 0) {
		size_t pos = 0;
		int cells = 0;
		size_t cutPos = 0;
		bool exceeded = false;
		while (pos < length) {
			int stepCells = 0;
			const size_t step = Utf8Step(buffer + pos, length - pos, &stepCells);
			if (step == 0)
				break;
			if (cells + stepCells > lineChars) {
				exceeded = true;
				break;
			}
			cells += stepCells;
			pos += step;
			cutPos = pos;
		}
		if (exceeded && cutPos + 3 <= sizeof(buffer)) {
			buffer[cutPos] = '>';
			buffer[cutPos + 1] = '\n';
			buffer[cutPos + 2] = '\0';
			length = cutPos + 2;
		}
	}
	Append(buffer, length);
}

// One screen row carries up to three column segments, each introduced by a
// marker byte: the glyph atlas covers printable ASCII only, so a control byte
// can never be mistaken for text and the overlay can place a segment without
// parsing the words in it. A row with no marker is a full-width title.
inline void DX12ProfilingText::Emitter::ColumnSegment(int column, const char *text)
{
	if (Full() || !text)
		return;
	const char marker = static_cast<char>(Layout::kColumnMark + column);
	Append(&marker, 1);
	Append(text, strlen(text));
}

inline void DX12ProfilingText::Emitter::Newline()
{
	Append("\n", 1);
}

inline void DX12ProfilingText::Column::Line(const char *fmt, ...)
{
	if (Full())
		return;
	va_list args;
	va_start(args, fmt);
	// A staged line is exactly one screen row: the renderer splits the report by
	// newline and interleaves the columns row by row, so a newline inside a
	// staged line would push every row of that column down by one and break the
	// alignment of the whole page. Stripped rather than documented because that
	// failure looks like a layout bug three functions away.
	const int written = _vsnprintf_s(
		text[count], static_cast<size_t>(maxChars) + 1, _TRUNCATE, fmt, args);
	va_end(args);
	if (written < 0 && maxChars > 0) {
		// A cut line says so where it was cut: a number that lost its tail must
		// not read as a number that was never there.
		text[count][maxChars - 1] = '>';
		text[count][maxChars] = '\0';
	} else {
		size_t length = strlen(text[count]);
		while (length > 0 && (text[count][length - 1] == '\n' ||
			text[count][length - 1] == '\r')) {
			text[count][--length] = '\0';
		}
	}
	++count;
}

// ----------------------------------------------------------------------------
// Unit formatting.
// ----------------------------------------------------------------------------
inline void DX12ProfilingText::FormatUs(char *out, size_t capacity, LONG64 us)
{
	if (us <= 0) {
		_snprintf_s(out, capacity, _TRUNCATE, "0 us");
		return;
	}
	if (us < 1000) {
		_snprintf_s(out, capacity, _TRUNCATE, "%lld us",
			static_cast<long long>(us));
		return;
	}
	_snprintf_s(out, capacity, _TRUNCATE, "%.2f ms", static_cast<double>(us) / 1000.0);
}

// The same rule without the space, for the ranked rows: there the unit has to
// share the line with a name that is longer than any number on it.
inline void DX12ProfilingText::FormatUsCompact(char *out, size_t capacity, LONG64 us)
{
	if (us <= 0) {
		_snprintf_s(out, capacity, _TRUNCATE, "0us");
		return;
	}
	if (us < 1000) {
		_snprintf_s(out, capacity, _TRUNCATE, "%lldus", static_cast<long long>(us));
		return;
	}
	_snprintf_s(out, capacity, _TRUNCATE, "%.2fms", static_cast<double>(us) / 1000.0);
}

// Cost rate: how much wall time this bucket cost per second of the window's
// own elapsed time. Independent of the frame rate, because it never divides by
// a frame count - which is exactly what makes it usable to compare a session
// running at 30fps with one running at 60fps.
inline void DX12ProfilingText::FormatUsRate(
	char *out, size_t capacity, LONG64 totalUs, double windowMs)
{
	if (totalUs <= 0 || windowMs <= 0.0) {
		_snprintf_s(out, capacity, _TRUNCATE, "0us");
		return;
	}
	const double perSecond = static_cast<double>(totalUs) / (windowMs / 1000.0);
	if (perSecond < 1000.0) {
		_snprintf_s(out, capacity, _TRUNCATE, "%.0fus", perSecond);
		return;
	}
	if (perSecond < 1000000.0) {
		_snprintf_s(out, capacity, _TRUNCATE, "%.2fms", perSecond / 1000.0);
		return;
	}
	_snprintf_s(out, capacity, _TRUNCATE, "%.3fs", perSecond / 1000000.0);
}

inline void DX12ProfilingText::FormatShare(
	char *out, size_t capacity, const char *label,
	LONG64 numerator, LONG64 denominator)
{
	const double percent = Percent(numerator, denominator);
	_snprintf_s(out, capacity, _TRUNCATE,
		numerator > 0 && percent < 1.0 ? "%s=%.2f%%" : "%s=%.1f%%",
		label ? label : "share", percent);
}

// A call rate, the count counterpart of FormatUsRate: calls per second of the
// window's own elapsed time. Never divided by a frame count, so a row that does
// the same work per second reports the same rate whether the renderer is
// presenting 30 or 120 frames in that second.
inline void DX12ProfilingText::FormatRate(
	char *out, size_t capacity, LONG64 count, double windowMs)
{
	if (count <= 0 || windowMs <= 0.0) {
		_snprintf_s(out, capacity, _TRUNCATE, "0/s");
		return;
	}
	const double perSecond = static_cast<double>(count) / (windowMs / 1000.0);
	if (perSecond < 1000.0) {
		_snprintf_s(out, capacity, _TRUNCATE, "%.1f/s", perSecond);
		return;
	}
	if (perSecond < 1000000.0) {
		_snprintf_s(out, capacity, _TRUNCATE, "%.2fk/s", perSecond / 1000.0);
		return;
	}
	_snprintf_s(out, capacity, _TRUNCATE, "%.2fM/s", perSecond / 1000000.0);
}

inline double DX12ProfilingText::Percent(LONG64 numerator, LONG64 denominator)
{
	return denominator > 0
		? 100.0 * static_cast<double>(numerator) /
			static_cast<double>(denominator)
		: 0.0;
}

inline bool DX12ProfilingText::StartsWith(const char *name, const char *prefix)
{
	if (!name || !prefix)
		return false;
	return strncmp(name, prefix, strlen(prefix)) == 0;
}

// ----------------------------------------------------------------------------
// Snapshot: left column, the time table.
// ----------------------------------------------------------------------------
// Row flags, in the two characters every row ends with: "!" for a single call
// that reached a millisecond, "~" for a row that is entirely nested - every
// sample of it was taken inside another row, so it is visible but contributes
// nothing to OUR TOTAL. A row can be both, which is why they are two fixed
// positions rather than a trailing suffix.
inline void DX12ProfilingText::RowFlags(
	char *out, size_t capacity, const DX12ProfilingRow &row)
{
	if (!out || capacity < 3)
		return;
	out[0] = Flagged(row.maxUs) ? '!' : ' ';
	out[1] = (row.totalUs > 0 && row.rootUs <= 0) ? '~' : ' ';
	out[2] = '\0';
}

inline void DX12ProfilingText::BuildStageOverview(
	Column &column, const DX12ProfilingWindow &window,
	const DX12ProfilingRow *rows, UINT rowCount)
{
	const int nameWidth = std::clamp(column.maxChars - 28, 8, 21);
	column.Line("FRAME STAGES (CPU wall time)");
	column.Line("%-*s %8s %8s %8s", nameWidth,
		"Stage", "calls/fr", "ms/fr", "us/call");
	const double frames = static_cast<double>(window.frames);
	auto stage = [&](const char *label, std::initializer_list<const char *> names) {
		LONG64 calls = 0;
		LONG64 totalUs = 0;
		for (const char *name : names) {
			for (UINT i = 0; i < rowCount; ++i) {
				if (rows[i].name && strcmp(rows[i].name, name) == 0) {
					calls += rows[i].calls;
					totalUs += rows[i].totalUs;
				}
			}
		}
		if (frames <= 0.0 || calls <= 0) {
			column.Line("%-*.*s %8s %8s %8s", nameWidth, nameWidth, label, "-", "-", "-");
			return;
		}
		column.Line("%-*.*s %8.1f %8.3f %8.2f", nameWidth, nameWidth, label,
			static_cast<double>(calls) / frames,
			static_cast<double>(totalUs) / (frames * 1000.0),
			static_cast<double>(totalUs) / static_cast<double>(calls));
	};

	stage("Graphics draw", {"Api.DrawInstanced", "Api.DrawIndexedInstanced"});
	stage("Compute dispatch", {"Api.Dispatch"});
	stage("Indirect execution", {"Api.ExecuteIndirect"});
	stage("Queue submit", {"Api.ExecuteCommandLists"});
	stage("Present", {"Present.original_present", "Present.original_present_skip"});
	stage("Mesh, rays & graphs", {"Stage.DispatchMesh", "Stage.DispatchRays", "Stage.DispatchGraph"});
	stage("IA bind", {"Api.IASetIndexBuffer", "Api.IASetVertexBuffers", "Api.IASetPrimitiveTopology"});
	stage("Pipeline state", {"Api.SetPipelineState"});
	stage("Graphics roots", {"Api.SetGraphicsRootSignature", "Api.SetGraphicsRootConstants",
		"Api.SetGraphicsRootDescriptor", "Api.SetGraphicsRootDescriptorTable"});
	stage("Compute roots", {"Api.SetComputeRootSignature", "Api.SetComputeRootConstants",
		"Api.SetComputeRootDescriptor", "Api.SetComputeRootDescriptorTable"});
	stage("Descriptor heaps", {"Api.SetDescriptorHeaps"});
	stage("Resource barriers", {"Api.ResourceBarrier"});
	stage("Copies & resolves", {"Api.CopyBufferRegion", "Api.CopyTextureRegion",
		"Api.CopyResource", "Api.CopyTiles", "Api.ResolveSubresource"});
	stage("List reset & close", {"Api.ResetCommandList", "Api.CloseCommandList"});
	stage("Draw hook", {"Stage.DrawHook"});
	stage("Dispatch hook", {"Stage.DispatchHook"});
	stage("Queue wait & signal", {"Api.QueueWait", "Api.QueueSignal"});
	stage("System wait", {"Wait.system"});
	stage("Overlay text", {"Present.overlay_text", "Present.overlay_text_record"});
}

inline void DX12ProfilingText::BuildTimeTable(
	Column &column, const DX12ProfilingWindow &window,
	const DX12ProfilingRow *rows, UINT rowCount, UINT *shownRows)
{
	// Four rows are reserved before the loop: the column header, the SUM line
	// (totals plus their share of the window's wall time), the "... more rows"
	// note and the row count. Two more are held back as slack so a footer can
	// never be the row that falls off the column.
	const int budget = column.Room() - 6;
	// Nothing on this table divides by the window's frame count. "us/call" is
	// what one call costs, "calls/s" and "us/s" are rates against the window's
	// own wall clock, and "max" is a single sample. The per-frame form this
	// replaced ("ms/frame", "calls/fr") moved with the frame budget the engine
	// is running at, so the same code read half as expensive in any session
	// whose frames were half as long - which is what a frame generation toggle
	// does to the reading, and what made the numbers impossible to compare
	// across sessions.
	column.Line("%-*.*s %8s %9s %9s %8s %s",
		kRowNameWidth, kRowNameWidth, "bucket", "us/call", "calls/s",
		"us/s", "max", "f");

	*shownRows = 0;
	UINT hidden = 0;
	for (UINT i = 0; i < rowCount; ++i) {
		const DX12ProfilingRow &row = rows[i];
		if (row.totalUs <= 0 || ObservedOnly(row.name))
			continue;
		if (static_cast<int>(*shownRows) >= budget) {
			++hidden;
			continue;
		}
		char usPerCall[16] = {};
		char calls[16] = {};
		char rate[16] = {};
		char peak[16] = {};
		char flags[4] = {};
		FormatUs(usPerCall, sizeof(usPerCall),
			row.calls > 0 ? row.totalUs / row.calls : 0);
		FormatRate(calls, sizeof(calls), row.calls, window.WindowMs());
		FormatUsRate(rate, sizeof(rate), row.totalUs, window.WindowMs());
		FormatUs(peak, sizeof(peak), row.maxUs);
		RowFlags(flags, sizeof(flags), row);
		// Every number on the row is frame-rate independent: cost per call, call
		// rate, cost rate, and a window maximum. Nothing here divides by the
		// window's frame count, so the same code reads the same whether the
		// renderer presented 30 frames or 120 with frame generation in between.
		column.Line("%-*.*s %8s %9s %9s %8s %s",
			kRowNameWidth, kRowNameWidth, row.name ? row.name : "?",
			usPerCall, calls, rate, peak, flags);
		++*shownRows;
	}

	if (hidden)
		column.Line("  ... +%u more rows, ranked by us/s", hidden);

	if (window.ourAllRows <= 0) {
		column.Line("  (this window recorded no timed buckets)");
		return;
	}

	// The two totals, plus the share of the window's wall time each one took.
	// The share is the frame-rate-independent replacement for the old "of
	// frameWall" percentage: it is the same arithmetic, but it is stated against
	// wall clock instead of against a frame budget the engine is free to move.
	char root[16] = {};
	char all[16] = {};
	char rootRate[16] = {};
	char allRate[16] = {};
	FormatUsRate(rootRate, sizeof(rootRate), window.ourRootUs, window.WindowMs());
	FormatUsRate(allRate, sizeof(allRate), window.ourAllUs, window.WindowMs());
	const double windowUs = window.WindowMs() * 1000.0;
	_snprintf_s(root, sizeof(root), _TRUNCATE, "%.1f%%",
		windowUs > 0.0
			? 100.0 * static_cast<double>(window.ourRootUs) / windowUs : 0.0);
	_snprintf_s(all, sizeof(all), _TRUNCATE, "%.1f%%",
		windowUs > 0.0
			? 100.0 * static_cast<double>(window.ourAllUs) / windowUs : 0.0);
	column.Line("SUM ours root %s of wall (%s/s) | all %s (%s/s)",
		root, rootRate, all, allRate);
	column.Line("  rows  root %ld, all %ld, shown %u",
		static_cast<long>(window.ourRootRows),
		static_cast<long>(window.ourAllRows),
		*shownRows);
}

// A "label  value/f  extra" row. `count` is whichever of the bucket's two
// counters the caller means: calls for the COUNT/ADD_US counters, items for
// the ADD_ITEMS ones (Desc.CopySlots, Desc.CopyBlocks).
//
// Every numerator/denominator pair this column has is printed as a percentage
// on the row that carries the numerator, and always through FormatShare, so a
// hit rate reads the same way wherever it appears. The denominator is named in
// the label ("of runs", "of calls", "of stores", "of verdicts") rather than
// left to the reader to infer from which row happens to sit above.
inline void DX12ProfilingText::BuildRatioColumn(
	Column &column, const DX12ProfilingWindow &window,
	const DX12ProfilingFields &fields)
{
	// 26 + 1 + 10 + 1 + 38 = 76, the column budget. Labels longer than 26 are
	// truncated rather than allowed to push the value out of its field.
	constexpr int kLabel = 26;

	// Counts are rates against the window's wall clock, never per frame: this
	// column exists to answer "how often does this gate fire", and how often it
	// fires per frame answers a different question every time the frame budget
	// moves. The ratios beside them are unaffected either way, because a
	// numerator and its denominator move together.
	auto row = [&](const char *label, LONG64 count, const char *extra) {
		char rate[16] = {};
		FormatRate(rate, sizeof(rate), count, window.WindowMs());
		column.Line("%-*.*s %10s %s", kLabel, kLabel, label, rate,
			extra ? extra : "");
	};
	auto field = [&](DX12ProfilingField id) -> const DX12ProfilingFieldValue & {
		return fields.Get(id);
	};
	auto share = [](char *out, size_t capacity, const char *label,
			LONG64 numerator, LONG64 denominator) {
		FormatShare(out, capacity, label, numerator, denominator);
	};
	// Same ratio with the denominator spelled out after it: "hit=78.3% of
	// (hit+runs)". Every ratio in this column names its denominator, because
	// which row happens to sit above is not a definition.
	auto shareOf = [](char *out, size_t capacity, const char *label,
			LONG64 numerator, LONG64 denominator, const char *of) {
		char ratio[24] = {};
		FormatShare(ratio, sizeof(ratio), label, numerator, denominator);
		_snprintf_s(out, capacity, _TRUNCATE, "%s %s", ratio, of);
	};

	column.Line("RATIOS / COUNTS   (every count is a rate per second of wall, "
		"window %.0f ms)", window.WindowMs());

	column.Line("-- IA dictionary / fallback cache --");
	{
		const DX12ProfilingFieldValue &hit = field(DX12ProfilingField::IaNegCacheHit);
		const DX12ProfilingFieldValue &runs = field(DX12ProfilingField::IaNegVerdictRuns);
		const DX12ProfilingFieldValue &negative = field(DX12ProfilingField::IaNegVerdictNegative);
		const DX12ProfilingFieldValue &gated = field(DX12ProfilingField::IaNegVerdictGated);
		char extra[48] = {};
		const auto &dictionary = field(DX12ProfilingField::IaDictionaryReject);
		shareOf(extra, sizeof(extra), "reject", dictionary.calls,
			dictionary.calls + hit.calls + runs.calls, "of probes");
		row("IaDictionaryReject", dictionary.calls, extra);
		shareOf(extra, sizeof(extra), "hit", hit.calls, hit.calls + runs.calls,
			"of (hit+runs)");
		row("IaNegCacheHit", hit.calls, extra);
		row("IaNegVerdictRuns", runs.calls, "");
		shareOf(extra, sizeof(extra), "neg", negative.calls, runs.calls, "of runs");
		row("IaNegVerdictNegative", negative.calls, extra);
		shareOf(extra, sizeof(extra), "gated", gated.calls, runs.calls, "of runs");
		row("IaNegVerdictGated", gated.calls, extra);
	}

	column.Line("-- PreSkin verdict --");
	{
		// VerdictDispatchHits is the whole verdict path; the seven layer hits
		// below it should add up to roughly this, so each one is shown as its
		// share of it. A layer whose share grows is the layer carrying the
		// traffic.
		const LONG64 verdicts = field(DX12ProfilingField::PreSkinVerdictDispatchHits).calls;
		auto verdictRow = [&](const char *label, DX12ProfilingField id,
				const char *extraLabel, LONG64 extraNumerator) {
			char text[48] = {};
			share(text, sizeof(text), "share", field(id).calls, verdicts);
			if (extraLabel) {
				char more[24] = {};
				share(more, sizeof(more), extraLabel, extraNumerator, field(id).calls);
				const size_t used = strlen(text);
				_snprintf_s(text + used, sizeof(text) - used, _TRUNCATE, " %s", more);
			}
			row(label, field(id).calls, text);
		};
		const char *const labels[] = {
			"VerdictDispatchHits", "VerdictEarlyHits",
			"VerdictResidentHits", "VerdictTemplateHits", "VerdictTemplateFpHits",
		};
		const DX12ProfilingField ids[] = {
			DX12ProfilingField::PreSkinVerdictDispatchHits,
			DX12ProfilingField::PreSkinVerdictEarlyHits,
			DX12ProfilingField::PreSkinVerdictResidentHits,
			DX12ProfilingField::PreSkinVerdictTemplateHits,
			DX12ProfilingField::PreSkinVerdictTemplateFingerprintHits,
		};
		static_assert(ARRAYSIZE(labels) == ARRAYSIZE(ids),
			"PreSkin verdict labels and profiling field ids must match 1:1");
		for (size_t i = 0; i < ARRAYSIZE(ids); ++i)
			verdictRow(labels[i], ids[i], nullptr, 0);
		// The one verdict layer with a second denominator of its own: how many
		// of the draws that matched a verdict key actually hit geometry.
		verdictRow("VerdictGeometryHits", DX12ProfilingField::PreSkinVerdictGeometryHits,
			"geom/key", field(DX12ProfilingField::PreSkinVerdictKeyMatches).calls);
		verdictRow("VerdictKeyMatches", DX12ProfilingField::PreSkinVerdictKeyMatches,
			nullptr, 0);
		verdictRow("VerdictBindingInvalid",
			DX12ProfilingField::PreSkinVerdictBindingStateInvalid, nullptr, 0);
	}

	{
		const DX12ProfilingFieldValue &probeRuns = field(DX12ProfilingField::PreSkinVerdictIdentityProbeRuns);
		const DX12ProfilingFieldValue &probeHits = field(DX12ProfilingField::PreSkinVerdictIdentityProbeHits);
		char extra[48] = {};
		share(extra, sizeof(extra), "hits/runs", probeHits.calls, probeRuns.calls);
		row("IdentityProbeRuns", probeRuns.calls, "");
		row("IdentityProbeHits", probeHits.calls, extra);
	}
	{
		const DX12ProfilingFieldValue &lookups = field(DX12ProfilingField::PreSkinPlanCacheLookups);
		const DX12ProfilingFieldValue &negHits = field(DX12ProfilingField::PreSkinPlanCacheNegativeHits);
		char extra[48] = {};
		char hitShare[24] = {};
		char negRate[16] = {};
		share(hitShare, sizeof(hitShare), "negHit", negHits.calls, lookups.calls);
		FormatRate(negRate, sizeof(negRate), negHits.calls, window.WindowMs());
		_snprintf_s(extra, sizeof(extra), _TRUNCATE, "%s of lookups (%s)",
			hitShare, negRate);
		row("PlanCacheLookups", lookups.calls, extra);
	}
	// Which term of the Execute-level verdict guard rejected the reuse, ranked
	// by how often it fired: the top row is the reason the zero-cost verdict
	// path is not being taken, and every row below it is a consequence.
	{
		const RejectionReason reasons[] = {
			{ "ExecVerdictNoCsHash", DX12ProfilingField::ExecVerdictBlockedCsHashZero },
			{ "ExecVerdictNoProbe", DX12ProfilingField::ExecVerdictBlockedProbeNotValid },
			{ "ExecVerdictApplied", DX12ProfilingField::ExecVerdictBlockedProbeApplied },
			{ "ExecVerdictEpoch", DX12ProfilingField::ExecVerdictBlockedEpoch },
			{ "ExecVerdictBindings", DX12ProfilingField::ExecVerdictBlockedBindings },
			{ "ExecVerdictIdentity", DX12ProfilingField::ExecVerdictBlockedIdentityProbe },
			{ "ExecVerdictFingerprint", DX12ProfilingField::ExecVerdictBlockedFingerprint },
		};
		LONG64 total = 0;
		for (const RejectionReason &reason : reasons)
			total += field(reason.id).calls;
		if (total > 0) {
			column.Line("-- Exec verdict rejected by --");
			for (const RejectionReason &reason : reasons) {
				const LONG64 calls = field(reason.id).calls;
				if (!calls)
					continue;
				char extra[32] = {};
				share(extra, sizeof(extra), "share", calls, total);
				row(reason.label, calls, extra);
			}
		}
	}

	column.Line("-- PreSkin store --");
	{
		const DX12ProfilingFieldValue &calls = field(DX12ProfilingField::PreSkinBindingCacheCalls);
		const DX12ProfilingFieldValue &hits = field(DX12ProfilingField::PreSkinBindingCacheHits);
		const DX12ProfilingFieldValue &misses = field(DX12ProfilingField::PreSkinBindingCacheMisses);
		const DX12ProfilingFieldValue &stores = field(DX12ProfilingField::PreSkinBindingCacheStores);
		const DX12ProfilingFieldValue &committed = field(DX12ProfilingField::PreSkinStoreCommitted);
		const DX12ProfilingFieldValue &stillInvalid =
			field(DX12ProfilingField::PreSkinStoreStillInvalidAfterCollect);
		const DX12ProfilingFieldValue &validatePass = field(DX12ProfilingField::PreSkinValidatePass);
		char extra[48] = {};
		share(extra, sizeof(extra), "Stores/Calls", stores.calls, calls.calls);
		row("BindingCacheCalls", calls.calls, extra);
		shareOf(extra, sizeof(extra), "hit", hits.calls, calls.calls, "of calls");
		row("BindingCacheHits", hits.calls, extra);
		shareOf(extra, sizeof(extra), "miss", misses.calls, calls.calls, "of calls");
		row("BindingCacheMisses", misses.calls, extra);
		shareOf(extra, sizeof(extra), "committed", committed.calls, stores.calls,
			"of stores");
		row("BindingCacheStores", stores.calls, extra);
		row("StoreCommitted", committed.calls, "");
		shareOf(extra, sizeof(extra), "stillInvalid", stillInvalid.calls, stores.calls,
			"of stores");
		row("StoreStillInvalidAfter", stillInvalid.calls, extra);
		shareOf(extra, sizeof(extra), "passed", validatePass.calls, stores.calls,
			"of stores");
		row("StoreValidatePass", validatePass.calls, extra);
	}
	// Failures: non-zero only, ranked by how often they happen. A healthy
	// session must not spend a dozen rows saying nothing, and the rows it does
	// get must be the ones that are actually firing - the table's own order is
	// store-then-validate, which says nothing about severity.
	{
		DX12ProfilingFailureRow ranked[kDX12ProfilingFailureFieldCount] = {};
		int nonZero = 0;
		int zero = 0;
		for (const DX12ProfilingFieldDef &def : kDX12ProfilingFields) {
			if (!def.failureOnly)
				continue;
			const LONG64 calls = fields.Get(def.id).calls;
			if (!calls) {
				++zero;
				continue;
			}
			int at = nonZero++;
			while (at > 0 && ranked[at - 1].calls < calls) {
				ranked[at] = ranked[at - 1];
				--at;
			}
			ranked[at].label = def.label;
			ranked[at].calls = calls;
		}

		const int shown = nonZero < Layout::kPreSkinFailureRows
			? nonZero : Layout::kPreSkinFailureRows;
		for (int i = 0; i < shown; ++i)
			row(ranked[i].label, ranked[i].calls, "<-- FAILURE");
		if (!nonZero)
			column.Line("  store/validate failures: none this window");
		else if (nonZero > shown)
			column.Line("  (+%d more non-zero, past the top-%d cut)",
				nonZero - shown, Layout::kPreSkinFailureRows);
		if (nonZero && zero)
			column.Line("  (+%d more failure counters, all zero)", zero);
	}

	column.Line("-- descriptor copy --");
	{
		const DX12ProfilingFieldValue &changed = field(DX12ProfilingField::DescCopyChanged);
		const DX12ProfilingFieldValue &unchanged = field(DX12ProfilingField::DescCopyUnchanged);
		const DX12ProfilingFieldValue &direct = field(DX12ProfilingField::DescCopyDirectPath);
		const DX12ProfilingFieldValue &locked = field(DX12ProfilingField::DescCopyLockedPath);
		const DX12ProfilingFieldValue &slots = field(DX12ProfilingField::DescCopySlots);
		const DX12ProfilingFieldValue &blocks = field(DX12ProfilingField::DescCopyBlocks);
		const DX12ProfilingFieldValue &heapChanged = field(DX12ProfilingField::DescriptorHeapChanged);
		const DX12ProfilingFieldValue &resolveFailure = field(DX12ProfilingField::DescResolveFailure);
		const LONG64 copyCalls = changed.calls + unchanged.calls;
		char extra[48] = {};
		share(extra, sizeof(extra), "changed/(ch+un)", changed.calls, copyCalls);
		row("DescCopyChanged", changed.calls, extra);
		shareOf(extra, sizeof(extra), "unchanged", unchanged.calls, copyCalls,
			"of copies");
		row("DescCopyUnchanged", unchanged.calls, extra);
		{
			char directShare[24] = {};
			char lockedRate[16] = {};
			shareOf(directShare, sizeof(directShare), "direct", direct.calls, copyCalls,
				"of copies");
			FormatRate(lockedRate, sizeof(lockedRate), locked.calls, window.WindowMs());
			_snprintf_s(extra, sizeof(extra), _TRUNCATE, "%s locked=%s",
				directShare, lockedRate);
			row("DescCopyDirectPath", direct.calls, extra);
		}
		row("DescCopyLockedPath", locked.calls, "");
		{
			char failShare[24] = {};
			char failureRate[16] = {};
			share(failShare, sizeof(failShare), "fail", resolveFailure.calls, heapChanged.calls);
			FormatRate(failureRate, sizeof(failureRate), resolveFailure.calls,
				window.WindowMs());
			_snprintf_s(extra, sizeof(extra), _TRUNCATE, "ResolveFailure=%s (%s)",
				failureRate, failShare);
			row("DescriptorHeapChanged", heapChanged.calls, extra);
		}
		row("Lock.HeapCacheHit",
			field(DX12ProfilingField::DescHeapCacheHit).calls, "");
		{
			_snprintf_s(extra, sizeof(extra), _TRUNCATE, "slots/copy=%.1f",
				copyCalls > 0 ? static_cast<double>(slots.items) /
					static_cast<double>(copyCalls) : 0.0);
			row("Desc.CopySlots(items)", slots.items, extra);
		}
		_snprintf_s(extra, sizeof(extra), _TRUNCATE, "blocks/call=%.2f",
			copyCalls > 0 ? static_cast<double>(blocks.items) /
				static_cast<double>(copyCalls) : 0.0);
		row("Desc.CopyBlocks(items)", blocks.items, extra);
	}

	column.Line("-- draw / dispatch fast path --");
	row("FastForward", field(DX12ProfilingField::FastForward).calls, "");
	{
		const DX12ProfilingFieldValue &attempts = field(DX12ProfilingField::DrawNoopFastPathAttempts);
		const DX12ProfilingFieldValue &forwarded = field(DX12ProfilingField::DrawNoopFastPathForwarded);
		const DX12ProfilingFieldValue &nonNoop =
			field(DX12ProfilingField::DrawNoopFastPathNonNoopDecision);
		char extra[48] = {};
		share(extra, sizeof(extra), "forwarded", forwarded.calls, attempts.calls);
		row("DrawNoopFastPathAttempts", attempts.calls, "");
		row("DrawNoopFastPathForwarded", forwarded.calls, extra);
		share(extra, sizeof(extra), "nonNoop", nonNoop.calls, attempts.calls);
		row("DrawNoopNonNoopDecision", nonNoop.calls, extra);
	}
	{
		const DX12ProfilingFieldValue &fast = field(DX12ProfilingField::IaBindFastPath);
		const DX12ProfilingFieldValue &slow = field(DX12ProfilingField::IaBindSlowPath);
		const LONG64 iaBinds = fast.calls + slow.calls;
		char extra[48] = {};
		share(extra, sizeof(extra), "fast", fast.calls, iaBinds);
		row("IaBindFastPath", fast.calls, extra);
		row("IaBindSlowPath", slow.calls, "");
		share(extra, sizeof(extra), "gated",
			field(DX12ProfilingField::IaPreSkinRedirectGated).calls, iaBinds);
		row("IaPreSkinRedirectGated",
			field(DX12ProfilingField::IaPreSkinRedirectGated).calls, extra);
	}
	{
		const DX12ProfilingFieldValue &miss = field(DX12ProfilingField::PreSkinRedirectNegMiss);
		const DX12ProfilingFieldValue &hit = field(DX12ProfilingField::PreSkinRedirectNegHit);
		const DX12ProfilingFieldValue &view = field(DX12ProfilingField::PreSkinRedirectViewNegHit);
		const LONG64 decisions = miss.calls + hit.calls + view.calls;
		char extra[48] = {};
		share(extra, sizeof(extra), "negHit/(hit+miss)", hit.calls, hit.calls + miss.calls);
		row("PreSkinRedirectNegHit", hit.calls, extra);
		row("PreSkinRedirectNegMiss", miss.calls, "");
		share(extra, sizeof(extra), "view", view.calls, decisions);
		row("PreSkinRedirectViewNegHit", view.calls, extra);
	}
}

// ----------------------------------------------------------------------------
// Snapshot: right column, spikes and frame health.
// ----------------------------------------------------------------------------
// Top-N by max, insertion into a fixed array: the rows arrive ranked by total
// time, which says nothing about which one spiked once.
inline UINT DX12ProfilingText::SelectByMax(
	const DX12ProfilingRow *rows, UINT rowCount,
	const DX12ProfilingRow **top, UINT topCapacity)
{
	if (!top || !topCapacity)
		return 0;
	UINT count = 0;
	for (UINT i = 0; i < rowCount; ++i) {
		const DX12ProfilingRow &row = rows[i];
		if (row.maxUs <= 0 || ObservedOnly(row.name))
			continue;
		if (count == topCapacity && top[count - 1]->maxUs >= row.maxUs)
			continue;
		UINT at = count < topCapacity ? count++ : count - 1;
		while (at > 0 && top[at - 1]->maxUs < row.maxUs) {
			top[at] = top[at - 1];
			--at;
		}
		top[at] = &row;
	}
	return count;
}

inline void DX12ProfilingText::BuildFrameColumn(
	Column &column, const DX12ProfilingWindow &window,
	const DX12ProfilingRow *rows, UINT rowCount,
	const DX12ProfilingFields &fields)
{
	// The window is counted in frames (DX12ProfilingHud::kWindowFrames), and a
	// fallback reports a shorter one only when the session is too slow to reach
	// it - so the header states the count it actually got and the elapsed time,
	// which is everything needed to read a window maximum. The frames are game
	// frames: a present that opened no frame (frame generation) is not one.
	column.Line("SPIKES / RATES   (window %ld of %ld game frames, %.0f ms wall)",
		static_cast<long>(window.frames),
		static_cast<long>(DX12ProfilingHud::kWindowFrames),
		window.WindowMs());

	column.Line("-- top by max (ours) --");
	column.Line("%-*.*s %9s %9s %s", kRowNameWidth, kRowNameWidth, "bucket", "max",
		"calls/s", "f");
	const DX12ProfilingRow *top[Layout::kTopN] = {};
	const UINT topCount = SelectByMax(rows, rowCount, top, Layout::kTopN);
	for (UINT i = 0; i < topCount; ++i) {
		char peak[16] = {};
		char calls[16] = {};
		char flags[4] = {};
		FormatUs(peak, sizeof(peak), top[i]->maxUs);
		FormatRate(calls, sizeof(calls), top[i]->calls, window.WindowMs());
		RowFlags(flags, sizeof(flags), *top[i]);
		column.Line("%-*.*s %9s %9s %s", kRowNameWidth, kRowNameWidth,
			top[i]->name ? top[i]->name : "?", peak, calls, flags);
	}
	if (!topCount)
		column.Line("  (nothing timed in this window)");

	column.Line("-- present & waits (rates, not per frame) --");
	{
		char text[64] = {};
		// Every line below is a rate against the window's wall clock or a single
		// sample. The per-frame form these replaced moved with the frame budget:
		// the same present cost read half as large in a session whose frames
		// were half as long, which is exactly what frame generation does.
		char frameWallRate[16] = {};
		FormatUsRate(frameWallRate, sizeof(frameWallRate), window.frameWallUs,
			window.WindowMs());
		_snprintf_s(text, sizeof(text), _TRUNCATE,
			"%s/s of wall  (max %.2f ms in one frame)",
			frameWallRate, static_cast<double>(window.maxFrameWallUs) / 1000.0);
		column.Line("%-19.19s %s", "frameWall", text);

		char outsideRate[16] = {};
		FormatUsRate(outsideRate, sizeof(outsideRate), window.outsidePresentUs,
			window.WindowMs());
		column.Line("%-19.19s %s/s  (the game's own time)", "outsidePresent",
			outsideRate);

		char presentRate[16] = {};
		FormatUsRate(presentRate, sizeof(presentRate), window.presentWallUs,
			window.WindowMs());
		_snprintf_s(text, sizeof(text), _TRUNCATE, "%s/s  max %.2f ms  (this hook)",
			presentRate, static_cast<double>(window.maxPresentWallUs) / 1000.0);
		column.Line("%-19.19s %s", "Present (hook wall)", text);

		const DX12ProfilingFieldValue &original =
			fields.Get(DX12ProfilingField::PresentOriginalPresent);
		char originalRate[16] = {};
		FormatUsRate(originalRate, sizeof(originalRate), original.totalUs,
			window.WindowMs());
		_snprintf_s(text, sizeof(text), _TRUNCATE,
			"%s/s  max %.2f ms  game's own Present", originalRate,
			static_cast<double>(original.maxUs) / 1000.0);
		column.Line("%-19.19s %s", "Present.original", text);

		auto waitLine = [&](const char *label, DX12ProfilingField id,
				const char *note) {
			const DX12ProfilingFieldValue &value = fields.Get(id);
			char rate[16] = {};
			FormatRate(rate, sizeof(rate), value.calls, window.WindowMs());
			_snprintf_s(text, sizeof(text), _TRUNCATE, "%s  max %.2f ms  %s",
				rate, static_cast<double>(value.maxUs) / 1000.0, note);
			column.Line("%-19.19s %s", label, text);
		};
		waitLine("Wait.system", DX12ProfilingField::WaitSystem, "game's wait");
		waitLine("Wait.event", DX12ProfilingField::WaitEvent, "game's wait");
		waitLine("Fence.op", DX12ProfilingField::FenceOp, "ours");

		{
			const DX12ProfilingFieldValue &queue =
				fields.Get(DX12ProfilingField::QueueWrapperTotal);
			char rate[16] = {};
			char lists[16] = {};
			FormatRate(rate, sizeof(rate), queue.calls, window.WindowMs());
			FormatRate(lists, sizeof(lists), queue.items, window.WindowMs());
			_snprintf_s(text, sizeof(text), _TRUNCATE,
				"%s  lists %s  max %.2f ms", rate, lists,
				static_cast<double>(queue.maxUs) / 1000.0);
			column.Line("%-19.19s %s", "ExecuteCmdLists", text);
		}
		waitLine("Api.QueueWait", DX12ProfilingField::QueueWait, "ours");
		waitLine("Api.QueueSignal", DX12ProfilingField::QueueSignal, "ours");

		const DX12ProfilingFieldValue &hud = fields.Get(DX12ProfilingField::PresentOverlayText);
		const DX12ProfilingFieldValue &flush = fields.Get(DX12ProfilingField::PresentProfilingFlush);
		char hudRate[16] = {};
		char flushRate[16] = {};
		FormatUsRate(hudRate, sizeof(hudRate), hud.totalUs, window.WindowMs());
		FormatUsRate(flushRate, sizeof(flushRate), flush.totalUs, window.WindowMs());
		_snprintf_s(text, sizeof(text), _TRUNCATE,
			"%s/s  max %.2f ms  (this panel)", hudRate,
			static_cast<double>(hud.maxUs) / 1000.0);
		column.Line("%-19.19s %s", "HUD text record", text);

		_snprintf_s(text, sizeof(text), _TRUNCATE,
			"%s/s  max %.2f ms  (collector)", flushRate,
			static_cast<double>(flush.maxUs) / 1000.0);
		column.Line("%-19.19s %s", "profiling flush", text);

		if (window.droppedFrameSummaries)
			column.Line("%-19.19s %ld  <-- window is incomplete",
				"dropped summaries",
				static_cast<long>(window.droppedFrameSummaries));
	}
}

// ----------------------------------------------------------------------------
// Page furniture.
//
// The title is the part of a screenshot that has to survive being read hours
// later: which page it is, which build produced it, and which window it
// describes. Every page starts with it, which is why no page has to be
// recognised by remembering which columns it had.
// ----------------------------------------------------------------------------
// Page furniture.
//
// The title is the part of a screenshot that has to survive being read hours
// later: which page it is, which build produced it, and which window it
// describes. Every page starts with it, and it is kept inside one screen line -
// a title that gets cut is a title that hides the field the reader needs.
// ----------------------------------------------------------------------------
inline void DX12ProfilingText::PageTitle(
	Emitter &e, const DX12ProfilingWindow &window)
{
	const DX12ProfilingHud::Mode mode = DX12ProfilingHud::GetMode();
	// Identify the measurement window so the rates can be read against its
	// elapsed wall time.
	e.Line("== page %d/%d %s == build %s | window %ld game frames / %.0f ms wall"
		" | last present=%ld (+%ld generated presents) | flags=0x%llx | F11 next\n",
		DX12ProfilingHud::PageNumber(mode), DX12ProfilingHud::kPageCount,
		DX12ProfilingHud::ModeName(mode), kDX12BuildStamp.text,
		static_cast<long>(window.frames), window.WindowMs(),
		static_cast<long>(window.present), static_cast<long>(window.extraPresents),
		static_cast<unsigned long long>(window.hookWorkFlags));
}

// The two lines that make a window auditable: what our scopes add up to, and
// the wall time they have to fit into. Every duration here is a rate against
// the window's own elapsed time or a raw maximum, never a per-frame average -
// see BuildTimeTable for why.
inline void DX12ProfilingText::OverviewTitle(
	Emitter &e, const DX12ProfilingWindow &window, UINT shownRows)
{
	char latest[32] = {};
	char average[16] = {};
	if (window.lastGameFrameIntervalUs > 0) {
		const double interval = static_cast<double>(window.lastGameFrameIntervalUs);
		_snprintf_s(latest, sizeof(latest), _TRUNCATE, "%.1f (%.2f ms)", 1000000.0 / interval, interval / 1000.0);
	} else {
		strcpy_s(latest, "-");
	}
	if (window.frames > 0 && window.WindowMs() > 0.0)
		_snprintf_s(average, sizeof(average), _TRUNCATE, "%.1f",
			static_cast<double>(window.frames) * 1000.0 / window.WindowMs());
	else
		strcpy_s(average, "-");
	e.Line("GAME FPS %s | window avg %s | stage times are CPU wall samples and can overlap\n",
		latest, average);

	char ours[16] = {};
	char all[16] = {};
	char frameWall[16] = {};
	char outside[16] = {};
	char present[16] = {};
	char unknown[16] = {};
	char draws[16] = {};
	char dispatches[16] = {};
	FormatUsRate(ours, sizeof(ours), window.ourRootUs, window.WindowMs());
	FormatUsRate(all, sizeof(all), window.ourAllUs, window.WindowMs());
	FormatUsRate(frameWall, sizeof(frameWall), window.frameWallUs, window.WindowMs());
	FormatUsRate(outside, sizeof(outside), window.outsidePresentUs, window.WindowMs());
	FormatUsRate(present, sizeof(present), window.presentWallUs, window.WindowMs());
	FormatUsRate(unknown, sizeof(unknown), window.presentWallMinusKnownUs,
		window.WindowMs());
	FormatRate(draws, sizeof(draws), window.frameDraws, window.WindowMs());
	FormatRate(dispatches, sizeof(dispatches), window.frameDispatches,
		window.WindowMs());

	// Share of the window's wall time, which is the frame-rate-independent form
	// of the old "of frameWall" percentage: same arithmetic, stated against the
	// clock instead of against a frame budget the engine is free to move.
	const double windowUs = window.WindowMs() * 1000.0;
	const double rootPct = windowUs > 0.0
		? 100.0 * static_cast<double>(window.ourRootUs) / windowUs : 0.0;
	const double allPct = windowUs > 0.0
		? 100.0 * static_cast<double>(window.ourAllUs) / windowUs : 0.0;

	e.Line("OUR TOTAL=%s/s (%.1f%% of wall, %ld/%ld rows) | ALL BUCKETS=%s/s "
		"(%.1f%%, double counted) | draws %s dispatch %s%s\n",
		ours, rootPct,
		static_cast<long>(window.ourRootRows), static_cast<long>(window.ourAllRows),
		all, allPct, draws, dispatches,
		window.droppedFrameSummaries ? " | DROPPED FRAMES" : "");
	e.Line("frameWall=%s/s (max %.2f ms) | outsidePresent=%s/s | Present hook=%s/s "
		"(unknown %s/s) | rows %u/%ld%s\n",
		frameWall, static_cast<double>(window.maxFrameWallUs) / 1000.0,
		outside, present, unknown,
		shownRows, static_cast<long>(window.ourAllRows),
		window.ourRootUs > window.outsidePresentUs
			? "  <-- root > outside: duplicate or parallel work" : "");
}

inline void DX12ProfilingText::OverviewLegend(Emitter &e)
{
	UnitsLegend(e);
	e.Line("Frame stages use game frames. '-' indicates no samples. Ranked buckets use elapsed wall time.\n");
}

inline void DX12ProfilingText::UnitsLegend(Emitter &e)
{
	// Explain the rate and peak columns used by the ranked bucket pages.
	e.Line("units: <1000us -> us, >=1000us -> x.xx ms | us/call = per call | "
		"calls/s & us/s = rates against the window's wall clock | "
		"max = worst single sample | ! max >= 1ms | ~ nested | > cut\n");
}

// ----------------------------------------------------------------------------
// Ranked rows.
//
// Same numbers, two shapes: a duration first (the Buckets page, which ranks by
// cost) or a rate first (the Rm.* counters, which are about how often a gate
// fires). Both are sized against the column budget the render thread measured,
// and what gives way on a narrow screen is the name field - never a number.
// ----------------------------------------------------------------------------
inline int DX12ProfilingText::RowNameWidth(int width)
{
	// " " + per-frame + calls + peak + flags is 24 columns with the compact
	// units; the name gets the rest, between a readable floor and the ceiling
	// that keeps every page's rows aligned.
	int nameWidth = width - 24;
	if (nameWidth > kRowNameWidth)
		nameWidth = kRowNameWidth;
	if (nameWidth < 12)
		nameWidth = 12;
	return nameWidth;
}

inline void DX12ProfilingText::CountRow(char *out, size_t capacity,
	const DX12ProfilingRow &row, double windowMs, int width)
{
	if (!out || capacity < 8)
		return;
	char rate[16] = {};
	char calls[16] = {};
	char maxUs[16] = {};
	char flags[4] = {};
	FormatUsRate(rate, sizeof(rate), row.totalUs, windowMs);
	FormatRate(calls, sizeof(calls), row.calls, windowMs);
	FormatUsCompact(maxUs, sizeof(maxUs), row.maxUs);
	RowFlags(flags, sizeof(flags), row);
	const int nameWidth = RowNameWidth(width);
	_snprintf_s(out, capacity, _TRUNCATE, "%-*.*s %8s %9s %6s %s",
		nameWidth, nameWidth, row.name ? row.name : "?",
		rate, calls, maxUs, flags);
}

inline void DX12ProfilingText::CounterRow(char *out, size_t capacity,
	const DX12ProfilingRow &row, double windowMs, int width)
{
	if (!out || capacity < 8)
		return;
	char calls[16] = {};
	char maxUs[16] = {};
	char flags[4] = {};
	FormatRate(calls, sizeof(calls), row.calls, windowMs);
	FormatUsCompact(maxUs, sizeof(maxUs), row.maxUs);
	RowFlags(flags, sizeof(flags), row);
	const int nameWidth = RowNameWidth(width);
	_snprintf_s(out, capacity, _TRUNCATE, "%-*.*s %10s %6s %s",
		nameWidth, nameWidth, row.name ? row.name : "?",
		calls, maxUs, flags);
}

inline void DX12ProfilingText::EmitColumns(
	Emitter &e, const Column *left, const Column *middle, const Column *right)
{
	const Column *columns[Layout::kColumnCount] = { left, middle, right };
	int total = left->count > middle->count ? left->count : middle->count;
	if (right->count > total)
		total = right->count;
	for (int row = 0; row < total; ++row) {
		for (int column = 0; column < Layout::kColumnCount; ++column) {
			if (row >= columns[column]->count)
				continue;
			e.ColumnSegment(column, columns[column]->text[row]);
		}
		e.Newline();
	}
}

// ----------------------------------------------------------------------------
// Page 1: where the frame went.
//
// Left ranks the scopes we time, middle answers "what share of the frame is
// each domain", right carries the work that happens once per Present. This is
// the page a screenshot is taken from: it answers "is the mod the reason this
// frame is slow" without opening the log.
// ----------------------------------------------------------------------------
inline void DX12ProfilingText::FormatOverview(
	Emitter &e, const Page &page, const DX12ProfilingWindow &window,
	const DX12ProfilingRow *rows, UINT rowCount)
{
	DX12ProfilingFields fields;
	fields.Fill(rows, rowCount);

	// Staged rather than streamed: the columns have different lengths, and
	// staging is what lets a column that runs out stop contributing instead of
	// shifting the rows below it.
	Column left(page.rows, page.ColumnChars(0));
	Column middle(page.rows, page.ColumnChars(1));
	Column right(page.rows, page.ColumnChars(2));
	UINT shownRows = 0;
	BuildStageOverview(left, window, rows, rowCount);
	BuildTimeTable(left, window, rows, rowCount, &shownRows);
	BuildRatioColumn(middle, window, fields);
	BuildFrameColumn(right, window, rows, rowCount, fields);

	PageTitle(e, window);
	OverviewTitle(e, window, shownRows);
	OverviewLegend(e);
	EmitColumns(e, &left, &middle, &right);
}

// ----------------------------------------------------------------------------
// Page 2: every bucket, ranked.
//
// The whole table on one screen, cut into three equal runs rather than dealt out
// round-robin: column 0 holds the most expensive buckets, and reading down a
// column and on to the next keeps the ranking monotone. A section header is
// emitted where the domain changes inside a column, not once per domain - the
// ranking is global, so a domain's rows are not adjacent.
// ----------------------------------------------------------------------------
inline void DX12ProfilingText::FormatBuckets(
	Emitter &e, const Page &page, const DX12ProfilingWindow &window,
	const DX12ProfilingRow *rows, UINT rowCount)
{
	PageTitle(e, window);
	UnitsLegend(e);

	Column left(page.rows, page.ColumnChars(0));
	Column middle(page.rows, page.ColumnChars(1));
	Column right(page.rows, page.ColumnChars(2));
	Column *columns[Layout::kColumnCount] = { &left, &middle, &right };

	const int perColumn = page.rows > 0 ? page.rows : 1;
	const UINT capacity = static_cast<UINT>(perColumn) *
		static_cast<UINT>(Layout::kColumnCount);
	const UINT total = rowCount < capacity ? rowCount : capacity;
	char openDomain[Layout::kColumnCount][64] = {};
	for (UINT i = 0; i < total; ++i) {
		const int index = static_cast<int>(i) / perColumn;
		if (index >= Layout::kColumnCount)
			break;
		Column &target = *columns[index];
		if (target.Full())
			continue;
		char domain[64] = {};
		if (CopyDomainOf(rows[i].name, domain, sizeof(domain)) > 0 &&
			strcmp(domain, openDomain[index]) != 0) {
			if (target.Room() > 1) {
				target.Line("%s", domain);
				strncpy_s(openDomain[index], sizeof(openDomain[index]), domain, _TRUNCATE);
			}
		}
		char line[192] = {};
		CountRow(line, sizeof(line), rows[i], window.WindowMs(), target.maxChars);
		target.Line("%s", line);
	}

	EmitColumns(e, &left, &middle, &right);
}

// ----------------------------------------------------------------------------
// Page 3: counters and the once-per-present costs.
//
// Left is what the present path costs besides the buckets, middle is the
// counters that carry item counts (bytes, slots, descriptors) plus the plain
// window tallies, right is the Rm.* verification counters - the ones that say
// whether a replacement gate is doing its job - ranked by how often they fire
// rather than by how much time they took. Every number on the page is a rate
// against the window's wall clock.
// ----------------------------------------------------------------------------
inline void DX12ProfilingText::FormatCounters(
	Emitter &e, const Page &page, const DX12ProfilingWindow &window,
	const DX12ProfilingRow *rows, UINT rowCount)
{
	PageTitle(e, window);
	UnitsLegend(e);

	Column left(page.rows, page.ColumnChars(0));
	Column middle(page.rows, page.ColumnChars(1));
	Column right(page.rows, page.ColumnChars(2));

	// Every duration and every count below is a rate against the window's wall
	// clock (or a per-call average), never a per-frame figure. This page used to
	// be the "one-shot per frame" list; per frame is what made it unreadable
	// across sessions, because the frame budget is the engine's to change.
	{
		char total[16] = {}, original[16] = {}, hud[16] = {};
		FormatUsRate(total, sizeof(total), window.presentWallUs, window.WindowMs());
		FormatUsRate(original, sizeof(original), window.presentOriginalUs, window.WindowMs());
		FormatUsRate(hud, sizeof(hud), window.presentOverlayTextUs, window.WindowMs());
		left.Line("per second of wall");
		left.Line("present %10s | original %10s", total, original);
		left.Line("                          hud %10s", hud);
	}
	{
		char capture[16] = {}, uiAct[16] = {}, counters[16] = {}, postRun[16] = {};
		FormatUsRate(capture, sizeof(capture),
			window.presentCaptureBookkeepingUs, window.WindowMs());
		FormatUsRate(uiAct, sizeof(uiAct),
			window.presentConsumeUiActionsUs, window.WindowMs());
		FormatUsRate(counters, sizeof(counters),
			window.presentFrameCountersUs, window.WindowMs());
		FormatUsRate(postRun, sizeof(postRun),
			window.presentPostOriginalRuntimeUs, window.WindowMs());
		left.Line("        capture %10s | uiAct %10s", capture, uiAct);
		left.Line("        counters %9s | postRun %9s", counters, postRun);
	}
	{
		char modBegin[16] = {}, unexplained[16] = {};
		FormatUsRate(modBegin, sizeof(modBegin),
			window.presentModBeginFrameUs, window.WindowMs());
		FormatUsRate(unexplained, sizeof(unexplained),
			window.presentWallMinusKnownUs, window.WindowMs());
		left.Line("        modBegin %9s | unexplained %9s", modBegin, unexplained);
	}
	{
		char total[16] = {}, signal[16] = {}, wait[16] = {}, original[16] = {};
		FormatUsRate(total, sizeof(total), window.queueEstimatedTotalUs, window.WindowMs());
		FormatUsRate(signal, sizeof(signal), window.queueSignalUs, window.WindowMs());
		FormatUsRate(wait, sizeof(wait), window.queueWaitUs, window.WindowMs());
		FormatUsRate(original, sizeof(original), window.queueOriginalUs, window.WindowMs());
		char calls[16] = {}, lists[16] = {};
		FormatRate(calls, sizeof(calls), window.queueWallCalls, window.WindowMs());
		FormatRate(lists, sizeof(lists), window.queueWallCommandLists, window.WindowMs());
		left.Line("queue   %10s | signal %10s", total, signal);
		left.Line("        wait %10s | original %10s", wait, original);
		left.Line("        calls %10s | lists %10s", calls, lists);
	}
	{
		char fences[16] = {}, events[16] = {}, sys[16] = {};
		char fenceCalls[16] = {}, eventCalls[16] = {}, sysCalls[16] = {};
		FormatUsRate(fences, sizeof(fences), window.fenceTotalUs, window.WindowMs());
		FormatUsRate(events, sizeof(events), window.eventWaitTotalUs, window.WindowMs());
		FormatUsRate(sys, sizeof(sys), window.systemWaitTotalUs, window.WindowMs());
		FormatRate(fenceCalls, sizeof(fenceCalls), window.fenceCalls, window.WindowMs());
		FormatRate(eventCalls, sizeof(eventCalls), window.eventWaitCalls, window.WindowMs());
		FormatRate(sysCalls, sizeof(sysCalls), window.systemWaitCalls, window.WindowMs());
		left.Line("fences  %10s calls | %10s", fenceCalls, fences);
		left.Line("eventW  %10s calls | %10s", eventCalls, events);
		// Not our locks: the game's own thread waits, shown so a frame that is
		// slow because a worker sat on a wait is not read as our cost.
		left.Line("sysW    %10s calls | %10s  (thread waits)", sysCalls, sys);
	}
	{
		char tasks[16] = {}, idle[16] = {}, drain[16] = {};
		char taskCalls[16] = {};
		FormatUsRate(tasks, sizeof(tasks), window.workerTaskUs, window.WindowMs());
		FormatUsRate(idle, sizeof(idle), window.workerIdleWaitUs, window.WindowMs());
		FormatUsRate(drain, sizeof(drain), window.workerDrainWaitUs, window.WindowMs());
		FormatRate(taskCalls, sizeof(taskCalls), window.workerTaskCalls, window.WindowMs());
		left.Line("worker  %10s tasks | %10s", taskCalls, tasks);
		left.Line("        idle %10s | drain %10s", idle, drain);
	}
	{
		char flush[16] = {}, frameWall[16] = {}, outside[16] = {};
		FormatUsRate(flush, sizeof(flush),
			window.presentProfilingFlushUs + window.presentFrameCountersUs,
			window.WindowMs());
		FormatUsRate(frameWall, sizeof(frameWall), window.frameWallUs, window.WindowMs());
		FormatUsRate(outside, sizeof(outside), window.outsidePresentUs, window.WindowMs());
		left.Line("frame   wall %10s | outside %10s", frameWall, outside);
		left.Line("timing  %10s/s of wall (this report is not free)", flush);
	}

	const int nameWidth = RowNameWidth(middle.maxChars);
	middle.Line("window tallies (rates per second of wall)");
	{
		char draws[16] = {}, dispatches[16] = {}, lists[16] = {}, samples[16] = {};
		FormatRate(draws, sizeof(draws), window.frameDraws, window.WindowMs());
		FormatRate(dispatches, sizeof(dispatches), window.frameDispatches, window.WindowMs());
		FormatRate(lists, sizeof(lists), window.queueWallCommandLists, window.WindowMs());
		FormatRate(samples, sizeof(samples), window.queueExecuteStageSamples,
			window.WindowMs());
		middle.Line("draws %s | dispatches %s | lists %s", draws, dispatches, lists);
		middle.Line("queue stage samples %s", samples);
	}
	middle.Line("present enter %lld | leave %lld",
		static_cast<long long>(window.presentEnterCalls),
		static_cast<long long>(window.presentLeaveCalls));
	middle.Line("worker idle waits %lld | dropped summaries %ld",
		static_cast<long long>(window.workerWaitCalls),
		static_cast<long>(window.droppedFrameSummaries));
	{
		const DX12ProfilingModSummary mod = DX12ProfilingHud::SnapshotModSummary();
		middle.Line("mod ops: so=%lld to=%lld cs=%lld cl=%lld copy=%lld post_cto=%lld",
			static_cast<long long>(mod.shaderOverrideRuns),
			static_cast<long long>(mod.textureOverrideRuns),
			static_cast<long long>(mod.customShaderRuns),
			static_cast<long long>(mod.commandListRuns),
			static_cast<long long>(mod.resourceCopyRuns),
			static_cast<long long>(mod.implicitPostCtoCount));
	}
	middle.Line("counters with items (ranked by items)");
	middle.Line("%-*.*s %10s %10s", nameWidth, nameWidth, "counter", "items/s", "calls/s");
	// `rows` arrives ranked by total time, but this column is about item counts -
	// bytes, slots, lists, descriptors - so it selects the buckets that carry one
	// and ranks them by it. Without that it would just restate page 2.
	static constexpr UINT kMaxSelected = 64;
	const DX12ProfilingRow *selected[kMaxSelected] = {};
	UINT selectedCount = 0;
	for (UINT i = 0; i < rowCount && selectedCount < kMaxSelected; ++i) {
		if (rows[i].items)
			selected[selectedCount++] = &rows[i];
	}
	std::sort(selected, selected + selectedCount,
		[](const DX12ProfilingRow *lhs, const DX12ProfilingRow *rhs) {
			return lhs->items > rhs->items;
		});
	if (!selectedCount)
		middle.Line("  (this window recorded no item counts)");
	for (UINT i = 0; i < selectedCount && !middle.Full(); ++i) {
		char items[16] = {};
		char calls[16] = {};
		FormatRate(items, sizeof(items), selected[i]->items, window.WindowMs());
		FormatRate(calls, sizeof(calls), selected[i]->calls, window.WindowMs());
		middle.Line("%-*.*s %10s %10s", nameWidth, nameWidth,
			selected[i]->name ? selected[i]->name : "?", items, calls);
	}

	right.Line("verification counters (Rm.*, ranked by calls)");
	right.Line("%-*.*s %10s %6s", nameWidth, nameWidth, "counter", "calls/s", "max");
	selectedCount = 0;
	for (UINT i = 0; i < rowCount && selectedCount < kMaxSelected; ++i) {
		if (rows[i].name && StartsWith(rows[i].name, "Rm."))
			selected[selectedCount++] = &rows[i];
	}
	std::sort(selected, selected + selectedCount,
		[](const DX12ProfilingRow *lhs, const DX12ProfilingRow *rhs) {
			return lhs->calls > rhs->calls;
		});
	if (!selectedCount)
		right.Line("  (no Rm.* counter fired in this window)");
	for (UINT i = 0; i < selectedCount && !right.Full(); ++i) {
		char line[192] = {};
		CounterRow(line, sizeof(line), *selected[i], window.WindowMs(), right.maxChars);
		right.Line("%s", line);
	}

	EmitColumns(e, &left, &middle, &right);
}

inline void DX12ProfilingText::FormatTopCommandEntries(
	Emitter &e, const Page &page, const DX12ProfilingWindow &window,
	const char *heading, const DX12ProfilingCommandEntry *entries, UINT entryCount,
	bool isCommandList)
{
	PageTitle(e, window);
	UnitsLegend(e);

	e.Line("%s (ranked by total time)\n", heading ? heading : "Top commands");
	if (!entries || entryCount == 0) {
		e.Line("  (no command samples recorded in this window)\n");
		return;
	}

	const UINT maxRows = static_cast<UINT>(page.rows > 2 ? page.rows - 2 : 1);
	const UINT total = entryCount < maxRows ? entryCount : maxRows;
	// Full-width lines so long command list / INI command labels are not chopped to a narrow 1/3 column.
	constexpr int kMetricsChars = 33; // " %8s %8s %7s %6s"
	const int nameW = e.lineChars > kMetricsChars + 12
		? (e.lineChars - kMetricsChars < 110 ? e.lineChars - kMetricsChars : 110)
		: 12;
	if (isCommandList) {
		e.Line("%-*.*s %8s %8s %7s %6s\n", nameW, nameW, "section", "incl/s", "excl/s", "calls/s", "max");
	} else {
		e.Line("%-*.*s %8s %8s %7s %6s\n", nameW, nameW, "command", "pre/s", "post/s", "calls/s", "max");
	}
	for (UINT i = 0; i < total && !e.Full(); ++i) {
		const DX12ProfilingCommandEntry &entry = entries[i];
		char nameBuf[384] = {};
		FormatUtf8Field(nameBuf, sizeof(nameBuf),
			entry.label.empty() ? "?" : entry.label.c_str(), nameW);
		char colA[16] = {};
		char colB[16] = {};
		char rateCalls[16] = {};
		char maxUs[16] = {};
		if (isCommandList) {
			FormatUsRate(colA, sizeof(colA), entry.totalUs, window.WindowMs());
			FormatUsRate(colB, sizeof(colB), entry.exclusiveUs, window.WindowMs());
		} else {
			FormatUsRate(colA, sizeof(colA), entry.preTotalUs, window.WindowMs());
			FormatUsRate(colB, sizeof(colB), entry.postTotalUs, window.WindowMs());
		}
		FormatRate(rateCalls, sizeof(rateCalls), entry.calls, window.WindowMs());
		FormatUsCompact(maxUs, sizeof(maxUs), entry.maxUs);
		e.Line("%s %8s %8s %7s %6s\n",
			nameBuf, colA, colB, rateCalls, maxUs);
	}
}


inline void DX12ProfilingText::FormatCtoWarning(
	Emitter &e, const Page &page, const DX12ProfilingWindow &window)
{
	PageTitle(e, window);
	UnitsLegend(e);

	const DX12ProfilingModSummary mod = DX12ProfilingHud::SnapshotModSummary();
	e.Line("CTO Warning (post [TextureOverride] commands) | implicit_post_cto=%lld\n",
		static_cast<long long>(mod.implicitPostCtoCount));
	e.Line("Mod op summary: shader_overrides=%lld texture_overrides=%lld custom_shaders=%lld command_lists=%lld copies=%lld\n",
		static_cast<long long>(mod.shaderOverrideRuns),
		static_cast<long long>(mod.textureOverrideRuns),
		static_cast<long long>(mod.customShaderRuns),
		static_cast<long long>(mod.commandListRuns),
		static_cast<long long>(mod.resourceCopyRuns));

	std::vector<std::string> warnings;
	DX12ProfilingHud::CopyCtoWarnings(warnings);
	if (warnings.empty()) {
		e.Line("  (no commands prevented optimising out implicit post checktextureoverrides)\n");
		return;
	}
	e.Line("The following commands prevented optimising out all implicit post checktextureoverrides:\n");
	const UINT maxRows = static_cast<UINT>(page.rows > 3 ? page.rows - 3 : 1);
	for (UINT i = 0; i < warnings.size() && i < maxRows && !e.Full(); ++i)
		e.Line("  %s\n", warnings[i].c_str());
}

// Domain of a bucket name: the prefix up to the first dot, which is what the
// section headers on page 2 group by. Names without a dot are plain scopes.
inline size_t DX12ProfilingText::CopyDomainOf(const char *name, char *out, size_t capacity)
{
	if (!out || capacity == 0)
		return 0;
	out[0] = '\0';
	if (!name) {
		strncpy_s(out, capacity, "(scope)", _TRUNCATE);
		return strlen(out);
	}
	const char *dot = strchr(name, '.');
	if (!dot || dot == name) {
		strncpy_s(out, capacity, "(scope)", _TRUNCATE);
		return strlen(out);
	}
	const size_t prefixLen = static_cast<size_t>(dot - name);
	const size_t copyLen = prefixLen < (capacity - 1) ? prefixLen : (capacity - 1);
	memcpy(out, name, copyLen);
	out[copyLen] = '\0';
	return copyLen;
}

inline const char *DX12ProfilingText::DomainOf(const char *name)
{
	thread_local char tlsDomain[64] = {};
	CopyDomainOf(name, tlsDomain, sizeof(tlsDomain));
	return tlsDomain;
}

inline size_t DX12ProfilingText::Format(
	char *out, size_t capacity, DX12ProfilingHud::Mode mode,
	const DX12ProfilingWindow &window,
	const DX12ProfilingRow *rows, UINT rowCount,
	const DX12ProfilingCommandEntry *commandLists, UINT commandListCount,
	const DX12ProfilingCommandEntry *commands, UINT commandCount)
{
	if (!out || capacity < 64)
		return 0;
	out[0] = '\0';

	// The render thread measures the screen it draws on; formatting against a
	// guessed resolution is what put three columns on top of each other on a
	// 1280x720 window and pushed a third of the rows below the bottom edge.
	const DX12ProfilingBudget budget = DX12ProfilingHud::GetBudget();

	// Rows each column may carry: the screen's budget, further bounded by the
	// report's character ceiling, so a dense page asks for fewer rows instead of
	// having the overlay drop the glyphs its ring cannot hold.
	Page page;
	page.budget = budget;
	int perRowChars = Layout::kColumnCount; // one marker byte per segment
	for (int column = 0; column < Layout::kColumnCount; ++column)
		perRowChars += page.ColumnChars(column);
	const size_t titleChars = static_cast<size_t>(Layout::kTitleLines) *
		static_cast<size_t>(budget.lineChars);
	const size_t columnsChars = Layout::kMaxReportChars > titleChars
		? Layout::kMaxReportChars - titleChars : 0;
	const int rowsByChars = static_cast<int>(
		columnsChars / static_cast<size_t>(perRowChars > 0 ? perRowChars : 1));
	int rowCap = budget.rows;
	if (rowCap > rowsByChars)
		rowCap = rowsByChars;
	if (rowCap < 1)
		rowCap = 1;
	page.rows = rowCap;

	// One report is one published block, and the ceiling is what keeps it inside
	// the overlay's glyph ring. It is a hard cap on the bytes, not on the text:
	// page.rows above already made every page fit it.
	if (capacity > Layout::kMaxReportChars + 1)
		capacity = Layout::kMaxReportChars + 1;
	Emitter e{ out, capacity, 0, budget.lineChars };

	switch (mode) {
	case DX12ProfilingHud::Mode::Overview:
		FormatOverview(e, page, window, rows, rowCount);
		break;
	case DX12ProfilingHud::Mode::Buckets:
		FormatBuckets(e, page, window, rows, rowCount);
		break;
	case DX12ProfilingHud::Mode::Counters:
		FormatCounters(e, page, window, rows, rowCount);
		break;
	case DX12ProfilingHud::Mode::TopCommandLists:
		FormatTopCommandEntries(e, page, window, "Top CommandLists", commandLists, commandListCount, true);
		break;
	case DX12ProfilingHud::Mode::TopCommands:
		FormatTopCommandEntries(e, page, window, "Top Commands", commands, commandCount, false);
		break;
	case DX12ProfilingHud::Mode::CtoWarning:
		FormatCtoWarning(e, page, window);
		break;
	default:
		return 0;
	}
	return e.used;
}

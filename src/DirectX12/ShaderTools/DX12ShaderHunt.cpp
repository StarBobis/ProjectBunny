// DX12ShaderHunt: hunt state, stage/IA navigation and skip logic.
// Split from DX12ShaderTools.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "IniHuntingMode.h"
#include <mutex>
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"

#include <Windows.h>
#include <Shlwapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <new>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>



struct StageSelection
{
	std::set<UINT64> visited;
	UINT64 selectedHash = 0;
	size_t selected = 0;
	bool armed = false;
};

struct IaVisit
{
	uint32_t viewHash = 0;
	UINT64 lastSubmittedPresent = 0;
};

struct IaSelection
{
	std::map<uint32_t, IaVisit> active;
	uint32_t selectedHash = 0;
	size_t selectedPosition = 0;
};

struct HuntIaBuffer
{
	const char *role = "";
	D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
	UINT size = 0;
	UINT stride = 0;
	UINT slot = 0;
	UINT format = 0;
	bool valid = false;
};

struct HuntCommandListVisits
{
	std::set<UINT64> vs;
	std::set<UINT64> ps;
	std::set<UINT64> cs;
	std::map<uint32_t, uint32_t> ib;
	std::map<uint32_t, uint32_t> vb;
};

static SRWLOCK gHuntLock = SRWLOCK_INIT;
static std::atomic<unsigned> gHuntingMode{HUNTING_MODE_DISABLED};
static std::mutex gHuntingModeMutex;
static bool gHuntingKeysEnabled = true; // protected by gHuntingModeMutex
// Sharded per-list visit accumulators. DX11 assumed single-threaded
// recording, so one global map + one global lock worked; under DX12 every
// recording thread's every draw queued on the single gHuntLock. Visits are
// keyed by command list and each access targets exactly one list, so shard
// the map by list pointer: record paths only take their shard's lock,
// cutting cross-thread contention to same-shard collisions (1/64).
static constexpr size_t kHuntVisitsShardCount = 64;
struct HuntVisitsShard
{
	SRWLOCK lock = SRWLOCK_INIT;
	std::unordered_map<ID3D12GraphicsCommandList*, HuntCommandListVisits> entries;
};
static HuntVisitsShard gHuntVisitsShards[kHuntVisitsShardCount];

static HuntVisitsShard &HuntVisitsShardFor(ID3D12GraphicsCommandList *commandList)
{
	const UINT_PTR key = reinterpret_cast<UINT_PTR>(commandList);
	return gHuntVisitsShards[(key >> 4) % kHuntVisitsShardCount];
}

static StageSelection gVS;
static StageSelection gPS;
static StageSelection gCS;
static IaSelection gIB;
static IaSelection gVB;
static std::atomic<HuntCopyTarget> gSearchTarget{HuntCopyTarget::None};
static int gPendingDirection = 0; // protected by gHuntLock
static UINT64 gPresentFrames = 0;
static int gBufferHashLifetime = -1;
static UINT64 gLastOverlayStatsFrame = 0;
static std::atomic<bool> gVerboseOverlay{false};
static std::atomic<bool> gTuneEnabled{false};
static float gTuneStep = 1.0f;
static float gTuneValues[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

static HuntIaBuffer MakeIaView(
	const char *role, UINT slot, UINT64 gpuVa, UINT size, UINT stride, UINT format)
{
	HuntIaBuffer buffer;
	buffer.role = role ? role : "";
	buffer.slot = slot;
	if (!gpuVa || !size)
		return buffer;

	buffer.gpuVa = gpuVa;
	buffer.size = size;
	buffer.stride = stride;
	buffer.format = format;
	buffer.valid = true;
	return buffer;
}
static UINT64 SelectedHashLocked(const StageSelection &stage)
{
	return stage.selectedHash;
}

static void AddVisitedLocked(StageSelection &stage, UINT64 hash)
{
	if (!hash)
		return;
	const bool inserted = stage.visited.insert(hash).second;
	if (inserted && stage.armed && hash < stage.selectedHash)
		++stage.selected;
	DX12_PROF_COUNT("Rm.HuntVisitedWrite");
}

static uint32_t IaSelectionHash(const HuntIaBuffer &buffer, uint32_t *viewHash = nullptr)
{
	DX12BufferResourceSummary summary;
	if (!buffer.valid || !DX12ResolveBufferResourceByGpuVa(buffer.gpuVa, buffer.size, &summary))
		return 0;
	// Match the underlying buffer layout across frame copies and ring views.
	// Physical resource identities rotate even when the Hunting hash agrees.
	const uint32_t selectionHash = DX12HashIaBufferContentView(summary.gpuVirtualAddress,
		buffer.size, buffer.stride, buffer.format, 0);
	if (viewHash && selectionHash) {
		// The UI and clipboard still need a hash that matches the actual view.
		*viewHash = summary.gpuVirtualAddress == buffer.gpuVa && buffer.slot == 0 ?
			selectionHash : DX12HashIaBufferContentView(
				buffer.gpuVa, buffer.size, buffer.stride, buffer.format, buffer.slot);
	}
	return selectionHash;
}

static void ExpireInactiveIaLocked(IaSelection &selection)
{
	// The first Present accounts for the frame that submitted the buffer.
	const UINT64 retained = static_cast<UINT64>(gBufferHashLifetime) + 1;
	const size_t removed = std::erase_if(selection.active, [retained](const auto &entry) {
		return gPresentFrames - entry.second.lastSubmittedPresent > retained;
	});
	if (!removed || !selection.selectedPosition)
		return;
	const auto selected = selection.active.find(selection.selectedHash);
	if (selected == selection.active.end()) {
		selection.selectedHash = 0;
		selection.selectedPosition = 0;
	} else {
		selection.selectedPosition = static_cast<size_t>(std::distance(selection.active.begin(), selected)) + 1;
	}
}

static void PublishIaVisitsLocked(IaSelection &selection, const std::map<uint32_t, uint32_t> &visits)
{
	for (const auto &[selectionHash, viewHash] : visits) {
		const auto [item, inserted] = selection.active.try_emplace(selectionHash, IaVisit{viewHash, gPresentFrames});
		item->second.lastSubmittedPresent = gPresentFrames;
		if (inserted && selection.selectedPosition && selectionHash < selection.selectedHash)
			++selection.selectedPosition;
		DX12_PROF_COUNT("Rm.HuntVisitedWrite");
	}
}

static void SetSearchTargetLocked(HuntCopyTarget target)
{
	if (gSearchTarget.load(std::memory_order_relaxed) == target)
		return;
	gVS = StageSelection();
	gPS = StageSelection();
	gCS = StageSelection();
	gIB = IaSelection();
	gVB = IaSelection();
	gPendingDirection = 0;
	gSearchTarget.store(target, std::memory_order_release);
}

static size_t DisplayIndexLocked(const StageSelection &stage)
{
	return stage.armed && !stage.visited.empty() ? stage.selected + 1 : 0;
}

static size_t DisplayIndexLocked(const IaSelection &selection)
{
	return selection.selectedPosition;
}

static uint32_t SelectedIaHashLocked(const IaSelection &selection)
{
	auto it = selection.active.find(selection.selectedHash);
	return it != selection.active.end() ? it->second.viewHash : 0;
}

static void AdvanceStage(StageSelection &stage, HuntCopyTarget target, const char *stageName, int delta)
{
	if (!DX12HuntIsEnabled())
		return;

	size_t selected = 0;
	size_t count = 0;
	UINT64 hash = 0;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	SetSearchTargetLocked(target);
	if (!stage.visited.empty()) {
		const size_t size = stage.visited.size();
		auto current = stage.visited.find(stage.selectedHash);
		if (!stage.armed || current == stage.visited.end()) {
			stage.selected = delta < 0 ? size - 1 : 0;
			current = delta < 0 ? std::prev(stage.visited.end()) : stage.visited.begin();
		} else if (delta < 0) {
			stage.selected = (stage.selected + size - 1) % size;
			current = current == stage.visited.begin() ?
				std::prev(stage.visited.end()) : std::prev(current);
		} else {
			stage.selected = (stage.selected + 1) % size;
			if (++current == stage.visited.end())
				current = stage.visited.begin();
		}
		stage.selectedHash = *current;
		stage.armed = true;
		gPendingDirection = 0;
	} else {
		gPendingDirection = delta;
	}
	selected = DisplayIndexLocked(stage);
	count = stage.visited.size();
	hash = SelectedHashLocked(stage);
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntSelect",
		"target=%s,selected=%zu,count=%zu,hash=%016llx",
		stageName, selected, count, static_cast<unsigned long long>(hash));
}

static void AdvanceIa(IaSelection &selection, HuntCopyTarget target, const char *stageName, int delta)
{
	if (!DX12HuntIsEnabled())
		return;

	size_t selected = 0;
	size_t count = 0;
	uint32_t hash = 0;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	SetSearchTargetLocked(target);
	if (!selection.active.empty()) {
		auto it = selection.active.find(selection.selectedHash);
		if (it == selection.active.end()) {
			it = delta < 0 ? std::prev(selection.active.end()) : selection.active.begin();
		} else if (delta < 0) {
			it = it == selection.active.begin() ? std::prev(selection.active.end()) : std::prev(it);
		} else {
			++it;
			if (it == selection.active.end())
				it = selection.active.begin();
		}
		selection.selectedHash = it->first;
		selection.selectedPosition = static_cast<size_t>(std::distance(selection.active.begin(), it)) + 1;
		gPendingDirection = 0;
	} else {
		gPendingDirection = delta;
	}
	selected = DisplayIndexLocked(selection);
	count = selection.active.size();
	hash = SelectedIaHashLocked(selection);
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntSelect",
		"target=%s,selected=%zu,count=%zu,hash=%08x",
		stageName, selected, count, hash);
}

static HuntIaBuffer HuntIndexView(const DX12ActiveIaState &ia)
{
	if (!ia.hasIndexBuffer)
		return {};
	const auto &view = ia.indexBuffer;
	return MakeIaView("IB", 0, view.BufferLocation, view.SizeInBytes, 0,
		static_cast<UINT>(view.Format));
}

static HuntIaBuffer HuntVertexView(const DX12ActiveIaState &ia, UINT slot)
{
	if (!ia.hasVertexBuffer[slot])
		return {};
	const auto &view = ia.vertexBuffers[slot];
	return MakeIaView("VB", slot, view.BufferLocation, view.SizeInBytes, view.StrideInBytes, 0);
}


static bool PsoShouldSkip(ID3D12PipelineState *pipelineState, bool dispatch, UINT64 vs, UINT64 ps, UINT64 cs)
{
	DX12PsoShaderInfo info = {};
	if (!pipelineState || !DX12GetPipelineStateShaderInfo(pipelineState, &info))
		return false;

	if (dispatch)
		return cs && info.hasCS && info.cs == cs;

	return (vs && info.hasVS && info.vs == vs) ||
		(ps && info.hasPS && info.ps == ps);
}

void DX12HuntResetCommandList(ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState)
{
	if (!DX12HuntIsEnabled() || !commandList)
		return;

	(void)pipelineState;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&shard.lock);
		return;
	}
	shard.entries.erase(commandList);
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12HuntUnregisterCommandList(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	bool removed = false;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	auto it = shard.entries.find(commandList);
	if (it != shard.entries.end()) {
		shard.entries.erase(it);
		removed = true;
	}
	ReleaseSRWLockExclusive(&shard.lock);

	if (removed) {
		DX12_LOG("DX12ShaderHunt",
			"stage=unregister_command_list,commandList=%p",
			commandList);
	}
}

void DX12HuntObservePipelineState(ID3D12PipelineState *pipelineState)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() ||
		(target != HuntCopyTarget::VS && target != HuntCopyTarget::PS && target != HuntCopyTarget::CS))
		return;
	DX12PsoShaderInfo info = {};
	if (!pipelineState || !DX12GetPipelineStateShaderInfo(pipelineState, &info))
		return;
	AcquireSRWLockExclusive(&gHuntLock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_relaxed) == target) {
		if (target == HuntCopyTarget::VS)
			AddVisitedLocked(gVS, info.hasVS ? info.vs : 0);
		else if (target == HuntCopyTarget::PS)
			AddVisitedLocked(gPS, info.hasPS ? info.ps : 0);
		else
			AddVisitedLocked(gCS, info.hasCS ? info.cs : 0);
	}
	ReleaseSRWLockExclusive(&gHuntLock);
}

void DX12HuntRecordDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() || !commandList ||
		target == HuntCopyTarget::None || target == HuntCopyTarget::CS ||
		(target == HuntCopyTarget::IB && !indexed))
		return;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtimeState)
		return;

	UINT64 shaderHash = 0;
	uint32_t ibSelection = 0;
	uint32_t ibHash = 0;
	std::array<std::pair<uint32_t, uint32_t>, ARRAYSIZE(runtimeState->ia.vertexBuffers)> vbHashes;
	UINT vbCount = 0;
	if (target == HuntCopyTarget::IB) {
		ibSelection = IaSelectionHash(HuntIndexView(runtimeState->ia), &ibHash);
	} else if (target == HuntCopyTarget::VB) {
		for (UINT slot = 0; slot < ARRAYSIZE(runtimeState->ia.vertexBuffers); ++slot) {
			if (!runtimeState->ia.hasVertexBuffer[slot])
				continue;
			uint32_t hash = 0;
			const uint32_t selection = IaSelectionHash(HuntVertexView(runtimeState->ia, slot), &hash);
			if (hash)
				vbHashes[vbCount++] = {selection, hash};
		}
	} else {
		DX12PsoShaderInfo info = {};
		if (runtimeState->pipelineState && DX12GetPipelineStateShaderInfo(runtimeState->pipelineState, &info))
			shaderHash = target == HuntCopyTarget::VS ? (info.hasVS ? info.vs : 0) : (info.hasPS ? info.ps : 0);
	}
	if (!shaderHash && !ibHash && !vbCount)
		return;

	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_acquire) == target) {
		HuntCommandListVisits &visits = shard.entries[commandList];
		if (shaderHash)
			(target == HuntCopyTarget::VS ? visits.vs : visits.ps).insert(shaderHash);
		if (ibHash)
			visits.ib.try_emplace(ibSelection, ibHash);
		for (UINT i = 0; i < vbCount; ++i) {
			const auto &[selection, hash] = vbHashes[i];
			visits.vb.try_emplace(selection, hash);
		}
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12HuntPublishCommandList(ID3D12GraphicsCommandList *commandList)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() || !commandList || target == HuntCopyTarget::None)
		return;

	// Read this list's accumulated visits under its shard lock, then merge
	// into the global selections under gHuntLock. The two locks are never
	// held together (shard first, release, then global), so there is no
	// lock-order inversion against the record paths or the toggle clear.
	HuntCommandListVisits visits;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	auto it = shard.entries.find(commandList);
	if (it != shard.entries.end())
		visits = it->second;
	ReleaseSRWLockShared(&shard.lock);
	AcquireSRWLockExclusive(&gHuntLock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_relaxed) == target) {
		switch (target) {
		case HuntCopyTarget::VS:
			for (UINT64 hash : visits.vs) AddVisitedLocked(gVS, hash);
			break;
		case HuntCopyTarget::PS:
			for (UINT64 hash : visits.ps) AddVisitedLocked(gPS, hash);
			break;
		case HuntCopyTarget::CS:
			for (UINT64 hash : visits.cs) AddVisitedLocked(gCS, hash);
			break;
		case HuntCopyTarget::IB: PublishIaVisitsLocked(gIB, visits.ib); break;
		case HuntCopyTarget::VB: PublishIaVisitsLocked(gVB, visits.vb); break;
		default: break;
		}
	}
	ReleaseSRWLockExclusive(&gHuntLock);
}

void DX12HuntRecordDispatch(ID3D12GraphicsCommandList *commandList)
{
	if (!DX12HuntIsEnabled() || !commandList ||
		gSearchTarget.load(std::memory_order_acquire) != HuntCopyTarget::CS)
		return;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	ID3D12PipelineState *pipelineState = runtimeState ? runtimeState->pipelineState : nullptr;
	DX12PsoShaderInfo info = {};
	const bool hasInfo = pipelineState &&
		DX12GetPipelineStateShaderInfo(pipelineState, &info);

	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_acquire) == HuntCopyTarget::CS) {
		HuntCommandListVisits &visits = shard.entries[commandList];
		if (hasInfo && info.hasCS)
			visits.cs.insert(info.cs);
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

bool DX12HuntShouldSkipDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!commandList || !DX12HuntIsEnabled() || target == HuntCopyTarget::None ||
		target == HuntCopyTarget::CS || (target == HuntCopyTarget::IB && !indexed))
		return false;

	UINT64 selected = 0;
	AcquireSRWLockShared(&gHuntLock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_relaxed) == target) {
		switch (target) {
		case HuntCopyTarget::VS: selected = gVS.armed ? SelectedHashLocked(gVS) : 0; break;
		case HuntCopyTarget::PS: selected = gPS.armed ? SelectedHashLocked(gPS) : 0; break;
		case HuntCopyTarget::IB: selected = gIB.selectedHash; break;
		case HuntCopyTarget::VB: selected = gVB.selectedHash; break;
		default: break;
		}
	}
	ReleaseSRWLockShared(&gHuntLock);
	if (!selected)
		return false;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtimeState)
		return false;
	if (target == HuntCopyTarget::IB)
		return IaSelectionHash(HuntIndexView(runtimeState->ia)) == selected;
	if (target == HuntCopyTarget::VB) {
		for (UINT slot = 0; slot < ARRAYSIZE(runtimeState->ia.vertexBuffers); ++slot) {
			if (runtimeState->ia.hasVertexBuffer[slot] &&
				IaSelectionHash(HuntVertexView(runtimeState->ia, slot)) == selected)
				return true;
		}
		return false;
	}
	return PsoShouldSkip(runtimeState->pipelineState, false,
		target == HuntCopyTarget::VS ? selected : 0,
		target == HuntCopyTarget::PS ? selected : 0, 0);
}

bool DX12HuntShouldSkipDispatch(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList || !DX12HuntIsEnabled() ||
		gSearchTarget.load(std::memory_order_acquire) != HuntCopyTarget::CS)
		return false;
	UINT64 selectedCS = 0;
	AcquireSRWLockShared(&gHuntLock);
	if (DX12HuntIsEnabled() && gCS.armed &&
		gSearchTarget.load(std::memory_order_relaxed) == HuntCopyTarget::CS)
		selectedCS = SelectedHashLocked(gCS);
	ReleaseSRWLockShared(&gHuntLock);
	if (!selectedCS)
		return false;
	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	return runtimeState && PsoShouldSkip(runtimeState->pipelineState, true, 0, 0, selectedCS);
}

unsigned DX12HuntGetMode()
{
	return gHuntingMode.load(std::memory_order_acquire);
}

bool DX12HuntIsEnabled()
{
	return DX12HuntGetMode() == HUNTING_MODE_ENABLED;
}

bool DX12HuntNeedsHotPath()
{
	return DX12HuntIsEnabled();
}

static void SetHuntingModeLocked(unsigned next)
{
	const bool enabled = next == HUNTING_MODE_ENABLED;
	if (enabled == DX12HuntIsEnabled()) {
		gHuntingMode.store(next, std::memory_order_release);
		return;
	}
	size_t oldIa = 0;
	size_t oldIB = 0;
	size_t oldVB = 0;

	if (enabled) {
		for (HuntVisitsShard &visitsShard : gHuntVisitsShards) {
			AcquireSRWLockExclusive(&visitsShard.lock);
			oldIa += visitsShard.entries.size();
			visitsShard.entries.clear();
			ReleaseSRWLockExclusive(&visitsShard.lock);
		}
		AcquireSRWLockExclusive(&gHuntLock);
		oldIB = gIB.active.size();
		oldVB = gVB.active.size();
		gVS = StageSelection();
		gPS = StageSelection();
		gCS = StageSelection();
		gIB = IaSelection();
		gVB = IaSelection();
		gPendingDirection = 0;
		gSearchTarget.store(HuntCopyTarget::None, std::memory_order_release);
		gLastOverlayStatsFrame = gPresentFrames;
		ReleaseSRWLockExclusive(&gHuntLock);
		gHuntingMode.store(next, std::memory_order_release);
		DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode::Hunting);
	} else {
		gHuntingMode.store(next, std::memory_order_release);
		DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode::Mod);
	}

	DX12_LOG("DX12HuntToggle",
		"stage=state,enabled=%s,oldIa=%zu,oldIb=%zu,oldVb=%zu",
		enabled ? "true" : "false", oldIa, oldIB, oldVB);
	DX12HotPathState::Update();
	DX12_LOG("DX12HuntToggle",
		"stage=hotpath_update,enabled=%s",
		enabled ? "true" : "false");
	if (enabled) {
		DX12CommandListRuntime::BumpTrackingGeneration();
		DX12_LOG("DX12HuntToggle", "stage=bump_generation,enabled=true");
	}
	DX12_LOG_TEXT("DX12 hunting toggled %s\n", enabled ? "on" : "off");
}

void DX12HuntToggle()
{
	std::lock_guard lock(gHuntingModeMutex);
	if (gHuntingKeysEnabled)
		SetHuntingModeLocked(migoto::ToggledHuntingMode(DX12HuntGetMode()));
}

void DX12HuntApplyConfiguration(
	std::optional<unsigned> configured, int bufferHashLifetime,
	bool verboseOverlay, bool tuneEnable, float tuneStep)
{
	std::lock_guard lock(gHuntingModeMutex);
	AcquireSRWLockExclusive(&gHuntLock);
	gBufferHashLifetime = bufferHashLifetime;
	gTuneStep = std::isfinite(tuneStep) ? tuneStep : 1.0f;
	ReleaseSRWLockExclusive(&gHuntLock);
	gVerboseOverlay.store(verboseOverlay, std::memory_order_relaxed);
	gTuneEnabled.store(tuneEnable, std::memory_order_relaxed);
	gHuntingKeysEnabled = !configured || *configured != HUNTING_MODE_DISABLED;
	SetHuntingModeLocked(migoto::LoadedHuntingMode(configured.value_or(DX12HuntGetMode())));
}

bool DX12HuntVerboseOverlay()
{
	return gVerboseOverlay.load(std::memory_order_relaxed);
}

bool DX12HuntTuneEnabled()
{
	return gTuneEnabled.load(std::memory_order_relaxed);
}

float DX12HuntGetTuneValue(unsigned index)
{
	if (index >= 4)
		return 0.0f;
	AcquireSRWLockShared(&gHuntLock);
	const float value = gTuneValues[index];
	ReleaseSRWLockShared(&gHuntLock);
	return value;
}

void DX12HuntTuneAdjust(unsigned index, int delta)
{
	if (index >= 4 || !DX12HuntIsEnabled() || !gTuneEnabled.load(std::memory_order_relaxed))
		return;
	AcquireSRWLockExclusive(&gHuntLock);
	gTuneValues[index] += static_cast<float>(delta) * gTuneStep;
	const float updated = gTuneValues[index];
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntTune", "index=%u,value=%.6f", index + 1, updated);
	wchar_t status[96];
	swprintf_s(status, L"Value %u tuned to %.4g", index + 1, updated);
	DX12OverlayStatusState::SetStatus(status);
}


static void FinishPendingHuntSelection(StageSelection &stage)
{
	if (stage.visited.empty())
		return;
	stage.selected = gPendingDirection < 0 ? stage.visited.size() - 1 : 0;
	stage.selectedHash = gPendingDirection < 0 ? *stage.visited.rbegin() : *stage.visited.begin();
	stage.armed = true;
	gPendingDirection = 0;
}

static void FinishPendingHuntSelection(IaSelection &selection)
{
	if (selection.active.empty())
		return;
	const auto it = gPendingDirection < 0 ? std::prev(selection.active.end()) : selection.active.begin();
	selection.selectedHash = it->first;
	selection.selectedPosition = gPendingDirection < 0 ? selection.active.size() : 1;
	gPendingDirection = 0;
}

void DX12HuntOnPresent()
{
	if (!DX12HuntIsEnabled()) {
		return;
	}

	size_t ibCount = 0;
	size_t vbCount = 0;
	bool shouldLog = false;
	AcquireSRWLockExclusive(&gHuntLock);
	gPresentFrames++;
	if (gBufferHashLifetime >= 0) {
		ExpireInactiveIaLocked(gIB);
		ExpireInactiveIaLocked(gVB);
	}
	if (gPendingDirection) {
		switch (gSearchTarget.load(std::memory_order_relaxed)) {
		case HuntCopyTarget::VS: FinishPendingHuntSelection(gVS); break;
		case HuntCopyTarget::PS: FinishPendingHuntSelection(gPS); break;
		case HuntCopyTarget::CS: FinishPendingHuntSelection(gCS); break;
		case HuntCopyTarget::IB: FinishPendingHuntSelection(gIB); break;
		case HuntCopyTarget::VB: FinishPendingHuntSelection(gVB); break;
		default: break;
		}
	}
	ibCount = gIB.active.size();
	vbCount = gVB.active.size();
	if (gPresentFrames - gLastOverlayStatsFrame >= 120) {
		gLastOverlayStatsFrame = gPresentFrames;
		shouldLog = true;
	}
	ReleaseSRWLockExclusive(&gHuntLock);

	if (shouldLog)
		DX12_LOG("DX12HuntIaStats",
			"frame=%llu,ib=%zu,vb=%zu",
			static_cast<unsigned long long>(gPresentFrames), ibCount, vbCount);
}

void DX12HuntPreviousVS() { AdvanceStage(gVS, HuntCopyTarget::VS, "VS", -1); }
void DX12HuntNextVS() { AdvanceStage(gVS, HuntCopyTarget::VS, "VS", 1); }
void DX12HuntPreviousPS() { AdvanceStage(gPS, HuntCopyTarget::PS, "PS", -1); }
void DX12HuntNextPS() { AdvanceStage(gPS, HuntCopyTarget::PS, "PS", 1); }
void DX12HuntPreviousCS() { AdvanceStage(gCS, HuntCopyTarget::CS, "CS", -1); }
void DX12HuntNextCS() { AdvanceStage(gCS, HuntCopyTarget::CS, "CS", 1); }
void DX12HuntPreviousIB() { AdvanceIa(gIB, HuntCopyTarget::IB, "IB", -1); }
void DX12HuntNextIB() { AdvanceIa(gIB, HuntCopyTarget::IB, "IB", 1); }
void DX12HuntPreviousVB() { AdvanceIa(gVB, HuntCopyTarget::VB, "VB", -1); }
void DX12HuntNextVB() { AdvanceIa(gVB, HuntCopyTarget::VB, "VB", 1); }

static bool CopyWideTextToClipboard(const wchar_t *text)
{
	if (!text || !text[0])
		return false;
	if (!OpenClipboard(nullptr))
		return false;
	EmptyClipboard();
	const size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!memory) {
		CloseClipboard();
		return false;
	}
	void *locked = GlobalLock(memory);
	if (!locked) {
		GlobalFree(memory);
		CloseClipboard();
		return false;
	}
	memcpy(locked, text, bytes);
	GlobalUnlock(memory);
	if (!SetClipboardData(CF_UNICODETEXT, memory)) {
		GlobalFree(memory);
		CloseClipboard();
		return false;
	}
	CloseClipboard();
	return true;
}

static const wchar_t *CopyTargetName(HuntCopyTarget target)
{
	switch (target) {
	case HuntCopyTarget::VS:
		return L"VS";
	case HuntCopyTarget::PS:
		return L"PS";
	case HuntCopyTarget::CS:
		return L"CS";
	case HuntCopyTarget::IB:
		return L"IB";
	case HuntCopyTarget::VB:
		return L"VB";
	default:
		return L"";
	}
}

void DX12HuntCopySelectedHash(HuntCopyTarget target)
{
	if (!DX12HuntIsEnabled())
		return;

	wchar_t text[32] = {};

	AcquireSRWLockShared(&gHuntLock);
	switch (target) {
	case HuntCopyTarget::VS:
		if (gVS.armed)
			swprintf_s(text, L"%016llx",
				static_cast<unsigned long long>(SelectedHashLocked(gVS)));
		break;
	case HuntCopyTarget::PS:
		if (gPS.armed)
			swprintf_s(text, L"%016llx",
				static_cast<unsigned long long>(SelectedHashLocked(gPS)));
		break;
	case HuntCopyTarget::CS:
		if (gCS.armed)
			swprintf_s(text, L"%016llx",
				static_cast<unsigned long long>(SelectedHashLocked(gCS)));
		break;
	case HuntCopyTarget::IB:
		if (gIB.selectedHash)
			swprintf_s(text, L"%08x", SelectedIaHashLocked(gIB));
		break;
	case HuntCopyTarget::VB:
		if (gVB.selectedHash)
			swprintf_s(text, L"%08x", SelectedIaHashLocked(gVB));
		break;
	default:
		break;
	}
	ReleaseSRWLockShared(&gHuntLock);

	if (!text[0] || wcspbrk(text, L"123456789abcdefABCDEF") == nullptr) {
		DX12OverlayStatusState::SetWarning(L"DX12 hunting: no selected hash to copy");
		return;
	}

	wchar_t status[128];
	if (CopyWideTextToClipboard(text))
		swprintf_s(status, L"Copied %ls hash %ls", CopyTargetName(target), text);
	else
		swprintf_s(status, L"Copy %ls hash failed", CopyTargetName(target));
	DX12OverlayStatusState::SetStatus(status);
}

void DX12HuntResetSelection()
{
	if (!DX12HuntIsEnabled())
		return;

	AcquireSRWLockExclusive(&gHuntLock);
	SetSearchTargetLocked(HuntCopyTarget::None);
	ReleaseSRWLockExclusive(&gHuntLock);

	DX12OverlayStatusState::SetStatus(L"DX12 hunting selection reset");
}

void DX12HuntComposeOverlayText(wchar_t *buffer, size_t bufferCount)
{
	if (!buffer || !bufferCount)
		return;
	buffer[0] = 0;
	if (!DX12HuntIsEnabled())
		return;

	AcquireSRWLockShared(&gHuntLock);
	const UINT64 vs = SelectedHashLocked(gVS);
	const UINT64 ps = SelectedHashLocked(gPS);
	const UINT64 cs = SelectedHashLocked(gCS);
	const uint32_t ib = SelectedIaHashLocked(gIB);
	const uint32_t vb = SelectedIaHashLocked(gVB);

	// Line 1: per-category position/total (DX11 top line). A zero position
	// means the category is visited but not armed.
	size_t offset = 0;
	offset += swprintf_s(buffer + offset, bufferCount - offset,
		L"VS:%zu/%zu  PS:%zu/%zu  CS:%zu/%zu  IB:%zu/%zu  VB:%zu/%zu",
		DisplayIndexLocked(gVS), gVS.visited.size(),
		DisplayIndexLocked(gPS), gPS.visited.size(),
		DisplayIndexLocked(gCS), gCS.visited.size(),
		DisplayIndexLocked(gIB), gIB.active.size(),
		DisplayIndexLocked(gVB), gVB.active.size());

	// Line 2: the armed selections with their hashes (DX11 info lines).
	bool anyArmed = gVS.armed || gPS.armed || gCS.armed ||
		gIB.selectedHash || gVB.selectedHash;
	if (anyArmed) {
		offset += swprintf_s(buffer + offset, bufferCount - offset, L"\n");
		bool first = true;
		if (gVS.armed) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"VS %016llx", static_cast<unsigned long long>(vs));
			first = false;
		}
		if (gPS.armed) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsPS %016llx", first ? L"" : L"   ",
				static_cast<unsigned long long>(ps));
			first = false;
		}
		if (gCS.armed) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsCS %016llx", first ? L"" : L"   ",
				static_cast<unsigned long long>(cs));
			first = false;
		}
		if (gIB.selectedHash) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsIB %08x", first ? L"" : L"   ", ib);
			first = false;
		}
		if (gVB.selectedHash) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsVB %08x", first ? L"" : L"   ", vb);
		}
	}
	if (gVerboseOverlay.load(std::memory_order_relaxed) && offset + 2 < bufferCount) {
		offset += swprintf_s(buffer + offset, bufferCount - offset,
			L"\nMode: skip  Frame:%llu", static_cast<unsigned long long>(gPresentFrames));
		if (gTuneEnabled.load(std::memory_order_relaxed) && offset + 2 < bufferCount) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"  Tune:[%.3g, %.3g, %.3g, %.3g]",
				gTuneValues[0], gTuneValues[1], gTuneValues[2], gTuneValues[3]);
		}
	}
	ReleaseSRWLockShared(&gHuntLock);
}

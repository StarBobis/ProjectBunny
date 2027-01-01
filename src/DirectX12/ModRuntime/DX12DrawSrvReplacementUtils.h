#pragma once

// Draw-time SRV replacement: build a plan from the game's bound graphics tables,
// mirror the patched tables into a private shader-visible heap, and restore
// lazily.
//
// This used to be a fragment spliced into ModRuntime/DX12ModRuntimeInternal.h at
// a fixed line, which meant it could only see the declarations that happened to
// precede that line. The state it operates on now lives in
// Core/ModState/DX12DrawSrvMirrorState.h, and the bundle entry points it calls
// are declared below, so it no longer depends on its splice position.

// The deferred-restore state (DX12DrawSrvPendingRestore / its shards) and the
// persistent mirror cache (DX12DrawSrvMirrorCacheEntry and its maps) are
// declared in Core/ModState/DX12DrawSrvMirrorState.h, reached through this
// include. They used to be defined here, which forced every other reader of
// that state to be spliced in after this file.
#include "../Core/DX12DirectDrawConfig.h"
#include "../DX12Core.h"
#include "DX12DdsTextureLoadUtils.h"

#include <array>
#include <atomic>
#include <bit>
#include <span>


// Bundle draw-SRV replacement entry points, defined in
// ModRuntime/DX12BundleSrvMirror.cpp. Declared here because ApplyPending and
// Restore below branch to them on bundle lists: the bundle mirror needs the
// session state and the plan types this file defines, so the two headers
// reference each other and neither can simply include the other. A declaration
// is all this file needs.
bool DX12ModApplyDrawSrvReplacementBundle(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement,
	bool executeOriginalDraw);
void DX12ModRestoreDrawSrvReplacementBundle(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement);


class DX12DrawSrvPatchRequest
{
public:
	DX12CurrentShaderResourceBinding binding;
	std::shared_ptr<const DX12TextureView> view;
	std::wstring resourceName;
	bool compute = false;
	const char *source = "";
};


class DX12DrawSrvPatchTable
{
public:
	bool compute = false;
	bool sampler = false;
	bool hasPatch = false;
	UINT rootParameterIndex = 0;
	SIZE_T cpuStart = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = {};
	ID3D12DescriptorHeap *heap = nullptr;
	UINT increment = 0;
	UINT count = 0;
	UINT tempOffset = 0;
	UINT allocOffset = 0;
	UINT heapNumDescriptors = 0;
	// Source-heap content version at plan time. Descriptor contents are not
	// covered by the rest of the plan fingerprint; a game CopyDescriptors
	// into the same table location between two draws must not reuse the
	// stale mirror.
	UINT64 heapVersion = 0;
	// Base slot index in source heap and per-table physical write fingerprint
	// (when readable pages are available) for intra-ring sibling table reuse.
	UINT baseSlot = UINT_MAX;
	UINT64 physVersion = 0;
	// Already-mirrored GPU handle in the active ring heap when this unpatched
	// sibling table is reused from pendingRestore->ringSiblingTables.
	D3D12_GPU_DESCRIPTOR_HANDLE reusedRingGpu = {};
};


class DX12DrawSrvRootPlanTemplate
{
public:
	bool valid = false;
	bool sampler = false;
	bool dynamicCount = false;
	UINT fixedCount = 0;
};


class DX12DrawSrvSignaturePlanTemplate
{
public:
	ID3D12RootSignature *rootSignature = nullptr;
	UINT64 rootSignatureHash = 0;
	DX12DrawSrvRootPlanTemplate roots[MaxRootParameters] = {};
};


// TLS negative-cache entry for the flush probe (same contract as the
// pre-skin restore probe): recording is single-threaded per command list,
// so (list, shard generation) exactly proves "no pending entry for this
// list" and keeps the per-draw cost at two loads while a restore is pending
// anywhere in the process.
class DX12DrawSrvTlsNoPendingRestore
{
public:
	ID3D12GraphicsCommandList *commandList = nullptr;
	UINT64 generation = 0;
};


// TLS fast-path entry for the signature plan resolve: the same root
// signature repeats across draws, so a thread-local snapshot serves the
// common case with a pointer compare instead of the shared cache lock +
// hash lookup (the previous DX11-style global table cost two locked ops and
// a map probe per draw, serializing parallel recording threads).
class DX12DrawSrvTlsSignaturePlanEntry
{
public:
	ID3D12RootSignature *rootSignature = nullptr;
	UINT64 rootSignatureHash = 0;
	DX12DrawSrvSignaturePlanTemplate plan;
};


inline std::atomic<size_t> gDrawSrvMirrorCacheSize{0};


class DX12DrawSrvReplacementUtils
{
public:
	struct TlsPhysicalTableState
	{
		ID3D12GraphicsCommandList *commandList = nullptr;
		ID3D12DescriptorHeap *patchHeap = nullptr;
		ID3D12DescriptorHeap *samplerHeap = nullptr;
		UINT64 planFingerprint = 0;
		UINT64 reloadGeneration = 0;
		UINT64 graphicsMask = 0;
		UINT64 computeMask = 0;
		std::array<D3D12_GPU_DESCRIPTOR_HANDLE, MaxRootParameters> graphicsTables{};
		std::array<D3D12_GPU_DESCRIPTOR_HANDLE, MaxRootParameters> computeTables{};
	};

	static TlsPhysicalTableState &PhysicalTableStateTls()
	{
		static thread_local TlsPhysicalTableState state;
		return state;
	}

	static void InvalidatePhysicalTableState(ID3D12GraphicsCommandList *commandList)
	{
		auto &phys = PhysicalTableStateTls();
		if (!commandList || phys.commandList == commandList)
			phys.commandList = nullptr;
	}

	// Normal Mod mode (when trackBindings == false) does not need to overwrite
	// runtimeState with temporary mirror heaps/tables during the draw bracket:
	// runtimeState already holds the game's original bindings, avoiding 6x
	// gDescriptorLock + 2x GetPrivateData + root-table wipe/repopulate per draw.
	static bool NeedsRuntimeHeapSync(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState)
	{
		if (!runtimeState)
			return true;
		(void)commandList;
		return DX12CommandListRuntime::GetTrackingState(runtimeState).trackBindings;
	}

	static bool CopyReadableDescriptorsRaw(
		DescriptorHeapRecord *heap,
		UINT startSlot,
		UINT count,
		D3D12_CPU_DESCRIPTOR_HANDLE dest)
	{
		if (!heap || !heap->readable || !DX12StageGates::CompleteMirror())
			return false;
		return heap->readable->CopyTo(startSlot, count, dest,
			[heap](UINT index, D3D12_CONSTANT_BUFFER_VIEW_DESC *desc) {
				DescriptorRecord record;
				if (!heap->stateLocks || !heap->stateLocks->IsActive() ||
					!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(
						heap->cpuStart + SIZE_T(index) * heap->increment,
						D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &record) ||
					record.kindId != DescriptorKind::CBV_ID || !record.hasDesc ||
					!DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(record.cbv))
					return false;
				*desc = record.cbv;
				return true;
			});
	}

	static void SyncDescriptorHeaps(
		ID3D12GraphicsCommandList *commandList,
		ID3D12DescriptorHeap *cbvSrvUavHeap,
		ID3D12DescriptorHeap *samplerHeap,
		DX12SimulateContext *runtimeState = nullptr)
	{
		if (!commandList)
			return;
		if (!runtimeState)
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (runtimeState) {
			DX12CommandListRuntime::SetDescriptorHeaps(
				runtimeState, cbvSrvUavHeap, samplerHeap);
		} else {
			DX12CommandListRuntime::SetDescriptorHeaps(
				commandList, cbvSrvUavHeap, samplerHeap);
		}
		const bool trackBindings = runtimeState
			? DX12CommandListRuntime::GetTrackingState(runtimeState).trackBindings
			: DX12CommandListRuntime::GetTrackingState(commandList).trackBindings;
		if (trackBindings) {
			ID3D12DescriptorHeap *heaps[2] = {};
			UINT heapCount = 0;
			if (cbvSrvUavHeap)
				heaps[heapCount++] = cbvSrvUavHeap;
			if (samplerHeap)
				heaps[heapCount++] = samplerHeap;
			DX12BindingTracker::SetDescriptorHeaps(
				commandList, heapCount, heapCount ? heaps : nullptr);
		}
	}

	static void SyncRootDescriptorTable(
		ID3D12GraphicsCommandList *commandList,
		bool compute,
		UINT rootParameterIndex,
		D3D12_GPU_DESCRIPTOR_HANDLE table,
		DX12SimulateContext *runtimeState = nullptr)
	{
		if (!commandList)
			return;
		if (!runtimeState)
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (runtimeState) {
			DX12CommandListRuntime::RememberRootDescriptorTable(
				runtimeState, !compute, rootParameterIndex, table);
		} else {
			DX12CommandListRuntime::RememberRootDescriptorTable(
				commandList, !compute, rootParameterIndex, table);
		}
		const bool trackBindings = runtimeState
			? DX12CommandListRuntime::GetTrackingState(runtimeState).trackBindings
			: DX12CommandListRuntime::GetTrackingState(commandList).trackBindings;
		if (trackBindings) {
			if (compute) {
				DX12BindingTracker::SetComputeRootDescriptorTable(
					commandList, rootParameterIndex, table);
			} else {
				DX12BindingTracker::SetGraphicsRootDescriptorTable(
					commandList, rootParameterIndex, table);
			}
		}
	}

	static void CaptureBindingSnapshotFromRuntime(
		const DX12SimulateContext &rt,
		DX12DrawSrvBindingSnapshot &out,
		UINT64 *graphicsMaskOut = nullptr,
		UINT64 *computeMaskOut = nullptr)
	{
		out.cbvSrvUavHeap = rt.cbvSrvUavHeap;
		out.samplerHeap = rt.samplerHeap;
		const UINT64 gMask = rt.graphicsRootTableValidMask;
		const UINT64 cMask = rt.computeRootTableValidMask;
		out.graphicsTableValidCount = static_cast<UINT>(std::popcount(gMask));
		out.computeTableValidCount = static_cast<UINT>(std::popcount(cMask));
		if (!graphicsMaskOut)
			memset(out.graphicsTables, 0, sizeof(out.graphicsTables));
		for (UINT64 m = gMask; m; m &= m - 1) {
			const UINT root = static_cast<UINT>(std::countr_zero(m));
			out.graphicsTables[root].valid = true;
			out.graphicsTables[root].baseDescriptor =
				rt.graphicsRootTables[root].baseDescriptor;
		}
		if (!computeMaskOut)
			memset(out.computeTables, 0, sizeof(out.computeTables));
		for (UINT64 m = cMask; m; m &= m - 1) {
			const UINT root = static_cast<UINT>(std::countr_zero(m));
			out.computeTables[root].valid = true;
			out.computeTables[root].baseDescriptor =
				rt.computeRootTables[root].baseDescriptor;
		}
		if (graphicsMaskOut)
			*graphicsMaskOut = gMask;
		if (computeMaskOut)
			*computeMaskOut = cMask;
	}

	static void CaptureBindingSnapshotFromFallback(
		const CommandListBindingState &snapshot,
		DX12DrawSrvBindingSnapshot &out,
		UINT64 *graphicsMaskOut = nullptr,
		UINT64 *computeMaskOut = nullptr)
	{
		out.CaptureFrom(snapshot);
		UINT64 gMask = 0;
		UINT64 cMask = 0;
		for (UINT root = 0; root < MaxRootParameters; ++root) {
			if (snapshot.graphicsTables[root].valid)
				gMask |= (UINT64{1} << root);
			if (snapshot.computeTables[root].valid)
				cMask |= (UINT64{1} << root);
		}
		if (graphicsMaskOut)
			*graphicsMaskOut = gMask;
		if (computeMaskOut)
			*computeMaskOut = cMask;
	}

	// -- deferred-restore pending table -------------------------------------

	// Count transitions can arrive from different shards. If an opposite
	// transition overtook the flag write, publish the current state again.
	static void PublishPendingRestoreFlag(bool pending)
	{
		constexpr UINT64 bit = DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE;
		for (;;) {
			if (pending)
				DX12HotPathState::HookWorkFlags.fetch_or(bit, std::memory_order_relaxed);
			else
				DX12HotPathState::HookWorkFlags.fetch_and(~bit, std::memory_order_relaxed);
			const bool current = DX12ModHasPendingDrawSrvRestore();
			if (current == pending)
				return;
			pending = current;
		}
	}

	static void NotePendingRestorePublished()
	{
		if (InterlockedIncrement(&gDrawSrvPendingRestoreCount) == 1)
			PublishPendingRestoreFlag(true);
	}

	static void NotePendingRestoreCleared()
	{
		if (InterlockedDecrement(&gDrawSrvPendingRestoreCount) == 0)
			PublishPendingRestoreFlag(false);
	}

	static void ReleasePendingRestoreEntry(DX12DrawSrvPendingRestore *entry)
	{
		if (!entry)
			return;
		if (entry->cbvSrvUavHeap)
			entry->cbvSrvUavHeap->Release();
		if (entry->samplerHeap)
			entry->samplerHeap->Release();
		entry->cbvSrvUavHeap = nullptr;
		entry->samplerHeap = nullptr;
	}

	static DX12DrawSrvPendingRestore *EnsureInlinePendingRestore(
		DX12SimulateContext *runtimeState)
	{
		if (!runtimeState)
			return nullptr;
		if (!runtimeState->pendingDrawSrvRestore.entry) {
			runtimeState->pendingDrawSrvRestore.entry.reset(
				new DX12DrawSrvPendingRestore());
		}
		return runtimeState->pendingDrawSrvRestore.entry.get();
	}

	static void UpdatePendingRestoreHeaps(
		DX12DrawSrvPendingRestore *entry,
		ID3D12DescriptorHeap *newCbvHeap,
		ID3D12DescriptorHeap *newSamplerHeap)
	{
		if (!entry)
			return;
		if (entry->cbvSrvUavHeap != newCbvHeap) {
			if (newCbvHeap)
				newCbvHeap->AddRef();
			if (entry->cbvSrvUavHeap)
				entry->cbvSrvUavHeap->Release();
			entry->cbvSrvUavHeap = newCbvHeap;
		}
		if (entry->samplerHeap != newSamplerHeap) {
			if (newSamplerHeap)
				newSamplerHeap->AddRef();
			if (entry->samplerHeap)
				entry->samplerHeap->Release();
			entry->samplerHeap = newSamplerHeap;
		}
	}

	static void ClearInlinePendingRestoreState(DX12SimulateContext *runtimeState)
	{
		if (!runtimeState)
			return;
		auto &slot = runtimeState->pendingDrawSrvRestore;
		DX12DrawSrvPendingRestore *entry = slot.entry.get();
		slot.active = false;
		if (!entry)
			return;
		entry->inlineActive = false;
		entry->borrowedByApply = false;
		entry->patchHeap = nullptr;
		entry->planFingerprint = 0;
		entry->reloadGeneration = 0;
		entry->recentPlanCount = 0;
		entry->recentPlanWriteIdx = 0;
		entry->originalGraphicsTableMask = 0;
		entry->originalComputeTableMask = 0;
		entry->ringSiblingHeap = nullptr;
		entry->ringSiblingLastGpuBase = 0;
		entry->ringSiblingCount = 0;
		entry->ringSiblingWriteIdx = 0;
		ReleasePendingRestoreEntry(entry);
	}

	static void RestoreLogicalBindings(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		const DX12DrawSrvBindingSnapshot &snapshot,
		UINT64 graphicsMask,
		UINT64 computeMask)
	{
		SyncDescriptorHeaps(
			commandList, snapshot.cbvSrvUavHeap, snapshot.samplerHeap, runtimeState);
		if (snapshot.graphicsTableValidCount) {
			if (graphicsMask) {
				for (UINT64 m = graphicsMask; m; m &= m - 1) {
					const UINT root = static_cast<UINT>(std::countr_zero(m));
					SyncRootDescriptorTable(
						commandList, false, root,
						snapshot.graphicsTables[root].baseDescriptor, runtimeState);
				}
			} else {
				UINT remaining = snapshot.graphicsTableValidCount;
				for (UINT root = 0; root < MaxRootParameters && remaining; ++root) {
					if (snapshot.graphicsTables[root].valid) {
						SyncRootDescriptorTable(
							commandList, false, root,
							snapshot.graphicsTables[root].baseDescriptor, runtimeState);
						--remaining;
					}
				}
			}
		}
		if (snapshot.computeTableValidCount) {
			if (computeMask) {
				for (UINT64 m = computeMask; m; m &= m - 1) {
					const UINT root = static_cast<UINT>(std::countr_zero(m));
					SyncRootDescriptorTable(
						commandList, true, root,
						snapshot.computeTables[root].baseDescriptor, runtimeState);
				}
			} else {
				UINT remaining = snapshot.computeTableValidCount;
				for (UINT root = 0; root < MaxRootParameters && remaining; ++root) {
					if (snapshot.computeTables[root].valid) {
						SyncRootDescriptorTable(
							commandList, true, root,
							snapshot.computeTables[root].baseDescriptor, runtimeState);
						--remaining;
					}
				}
			}
		}
	}

	static constexpr UINT kHighChurnSourceHeapThreshold = 65536;

	static bool SourceTablesUseHighChurnHeap(
		const std::vector<DX12DrawSrvPatchTable> &tables)
	{
		for (const DX12DrawSrvPatchTable &table : tables) {
			if (!table.sampler &&
					table.heapNumDescriptors >= kHighChurnSourceHeapThreshold)
				return true;
		}
		return false;
	}

	// FNV-1a over everything that determines the physical state an Apply
	// emits: bound heaps, root signatures, the mirrored table set and the
	// patch set. Descriptor *contents* behind the table handles are covered
	// coarsely through each table's source-heap version: any
	// CopyDescriptors into that heap between two draws invalidates the
	// reuse, closing the stale-mirror window the deferred restore used to
	// have when the game rewrote a table in place without a binding
	// mutation in between.
	static UINT64 ComputePlanFingerprint(
		ID3D12DescriptorHeap *cbvSrvUavHeap,
		ID3D12DescriptorHeap *samplerHeap,
		ID3D12RootSignature *graphicsRootSignature,
		ID3D12RootSignature *computeRootSignature,
		const std::vector<DX12DrawSrvPatchTable> &tables,
		std::span<const DX12ModIaReplacement::DrawSrvTablePatch> patches,
		UINT auxSrvRootParam = UINT_MAX,
		const std::vector<std::shared_ptr<const DX12TextureView>> *auxSrvViews = nullptr)
	{
		UINT64 hash = 14695981039346656037ull;
		auto append = [&hash](UINT64 value) noexcept {
			hash = HashCombine64(hash, value);
		};
		append(reinterpret_cast<UINT64>(cbvSrvUavHeap));
		append(reinterpret_cast<UINT64>(samplerHeap));
		append(reinterpret_cast<UINT64>(graphicsRootSignature));
		append(reinterpret_cast<UINT64>(computeRootSignature));
		for (const DX12DrawSrvPatchTable &table : tables) {
			append(table.compute ? 1ull : 0ull);
			append(table.sampler ? 1ull : 0ull);
			append(table.rootParameterIndex);
			append(table.gpuStart.ptr);
			append(table.count);
			append(table.heapVersion);
		}
		for (const DX12ModIaReplacement::DrawSrvTablePatch &patch : patches) {
			append(patch.compute ? 1ull : 0ull);
			append(patch.binding.rootParameterIndex);
			append(patch.binding.descriptorOffset);
			append(patch.textureView ? patch.textureView->identity : patch.replacementCpu.ptr);
			append(static_cast<UINT64>(patch.replacementViewFormat));
		}
		if (auxSrvRootParam != UINT_MAX && auxSrvViews && !auxSrvViews->empty()) {
			append(0xA0535256ull);
			append(auxSrvRootParam);
			append(static_cast<UINT64>(auxSrvViews->size()));
			for (const auto &v : *auxSrvViews)
				append(v ? (v->identity ? v->identity : v->cpu.ptr) : 0ull);
		}
		return hash;
	}

	static UINT64 ComputePlanFingerprint(
		const CommandListBindingState &snapshot,
		const std::vector<DX12DrawSrvPatchTable> &tables,
		const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patches)
	{
		return ComputePlanFingerprint(
			snapshot.cbvSrvUavHeap,
			snapshot.samplerHeap,
			snapshot.graphicsRootSignature,
			snapshot.computeRootSignature,
			tables,
			patches);
	}

	// Moves any pending entry for this list out of the shard map without
	// emitting GPU commands. Returns true when an entry was taken.
	static bool TakePendingRestore(
		ID3D12GraphicsCommandList *commandList,
		DX12DrawSrvPendingRestore *entryOut)
	{
		if (!commandList || !entryOut || gDrawSrvPendingRestoreCount == 0)
			return false;
		bool taken = false;
		DX12DrawSrvPendingRestoreShard &shard =
			DrawSrvPendingRestoreShardFor(commandList);
		AcquireSRWLockExclusive(&shard.lock);
		auto it = shard.entries.find(commandList);
		if (it != shard.entries.end()) {
			*entryOut = std::move(it->second);
			shard.entries.erase(it);
			shard.mutationGeneration.fetch_add(1, std::memory_order_release);
			taken = true;
		}
		ReleaseSRWLockExclusive(&shard.lock);
		if (taken)
			NotePendingRestoreCleared();
		return taken;
	}

	static void PutBackPendingRestore(
		ID3D12GraphicsCommandList *commandList,
		DX12DrawSrvPendingRestore &&entry)
	{
		if (!commandList)
			return;
		DX12DrawSrvPendingRestoreShard &shard =
			DrawSrvPendingRestoreShardFor(commandList);
		AcquireSRWLockExclusive(&shard.lock);
		shard.entries[commandList] = std::move(entry);
		shard.mutationGeneration.fetch_add(1, std::memory_order_release);
		ReleaseSRWLockExclusive(&shard.lock);
		NotePendingRestorePublished();
	}

	static void DeferPendingRestore(
		ID3D12GraphicsCommandList *commandList,
		DX12ModIaReplacement::DrawSrvApplyState *applyState)
	{
		if (!commandList || !applyState)
			return;
		DX12DrawSrvPendingRestore entry;
		entry.planFingerprint = applyState->planFingerprint;
		entry.reloadGeneration = applyState->reloadGeneration;
		entry.patchHeap = applyState->patchHeap;
		entry.originalGraphicsTableMask = applyState->originalGraphicsTableMask;
		entry.originalComputeTableMask = applyState->originalComputeTableMask;
		const UINT copyCount = (std::min)(applyState->recentPlanCount,
			DX12ModIaReplacement::DrawSrvApplyState::kMaxRecentRingPlans);
		entry.recentPlanCount = copyCount;
		entry.recentPlanWriteIdx = applyState->recentPlanWriteIdx;
		for (UINT i = 0; i < copyCount; ++i)
			entry.recentPlans[i] = applyState->recentPlans[i];
		entry.cbvSrvUavHeap = applyState->originalBindings.cbvSrvUavHeap;
		entry.samplerHeap = applyState->originalBindings.samplerHeap;
		if (entry.cbvSrvUavHeap)
			entry.cbvSrvUavHeap->AddRef();
		if (entry.samplerHeap)
			entry.samplerHeap->AddRef();
		entry.originalBindings = std::move(applyState->originalBindings);
		PutBackPendingRestore(commandList, std::move(entry));
	}

	// Physical half of the deferred restore: rebind the game's heaps and root
	// tables exactly like the stock Restore did, then release the entry.
	static void FlushPendingRestore(ID3D12GraphicsCommandList *commandList)
	{
		if (!commandList || gDrawSrvPendingRestoreCount == 0)
			return;

		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (runtimeState) {
			auto &slot = runtimeState->pendingDrawSrvRestore;
			if (!slot.active)
				return;
			DX12DrawSrvPendingRestore *entry = slot.entry.get();
			if (!entry || entry->borrowedByApply)
				return;
			DX12_DIAG_QPC(flushBegin);
			slot.active = false;
			entry->inlineActive = false;
			NotePendingRestoreCleared();

			RestoreOriginalBindings(
				commandList,
				entry->originalBindings,
				false,
				entry->originalGraphicsTableMask,
				entry->originalComputeTableMask);
			DX12_PROF_CPU_STAGE(
				"DrawSrv",
				"flush_deferred_restore",
				0,
				static_cast<LONG64>(static_cast<size_t>(entry->originalBindings.graphicsTableValidCount) +
					entry->originalBindings.computeTableValidCount),
				DX12_DIAG_ELAPSED_US(flushBegin));
			ClearInlinePendingRestoreState(runtimeState);
			return;
		}

		thread_local DX12DrawSrvTlsNoPendingRestore tlsNoPendingRestore;
		DX12DrawSrvPendingRestoreShard &shard =
			DrawSrvPendingRestoreShardFor(commandList);
		const UINT64 mutationGeneration =
			shard.mutationGeneration.load(std::memory_order_acquire);
		if (tlsNoPendingRestore.commandList == commandList &&
			tlsNoPendingRestore.generation == mutationGeneration)
			return;

		DX12_DIAG_QPC(flushBegin);
		DX12DrawSrvPendingRestore entry;
		bool found = false;
		bool borrowed = false;
		AcquireSRWLockExclusive(&shard.lock);
		auto it = shard.entries.find(commandList);
		if (it != shard.entries.end()) {
			if (it->second.borrowedByApply) {
				borrowed = true;
			} else {
				entry = std::move(it->second);
				shard.entries.erase(it);
				shard.mutationGeneration.fetch_add(1, std::memory_order_release);
				found = true;
			}
		}
		ReleaseSRWLockExclusive(&shard.lock);
		if (found)
			NotePendingRestoreCleared();

		// Re-read after any mutation so a negative entry stays valid for
		// exactly the state just observed. A borrowed entry must never be
		// cached: it becomes flushable again once the in-flight draw
		// restores, with no generation bump on that transition.
		if (!found && !borrowed) {
			tlsNoPendingRestore.commandList = commandList;
			tlsNoPendingRestore.generation =
				shard.mutationGeneration.load(std::memory_order_relaxed);
		}
		if (!found)
			return;

		RestoreOriginalBindings(
			commandList,
			entry.originalBindings,
			false,
			entry.originalGraphicsTableMask,
			entry.originalComputeTableMask);
		DX12_PROF_CPU_STAGE(
			"DrawSrv",
			"flush_deferred_restore",
			0,
			static_cast<LONG64>(static_cast<size_t>(entry.originalBindings.graphicsTableValidCount) +
				entry.originalBindings.computeTableValidCount),
			DX12_DIAG_ELAPSED_US(flushBegin));
		ReleasePendingRestoreEntry(&entry);
	}

	static void RestoreOriginalBindings(ID3D12GraphicsCommandList *commandList,
		const DX12DrawSrvBindingSnapshot &snapshot, bool orderedBatch = false,
		UINT64 graphicsMask = 0, UINT64 computeMask = 0)
	{
		DX12InternalReplayScope internalReplay;
		InvalidatePhysicalTableState(commandList);
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		const bool syncRuntime = NeedsRuntimeHeapSync(commandList, runtimeState);
		ID3D12DescriptorHeap *heaps[2] = {};
		UINT heapCount = 0;
		if (snapshot.cbvSrvUavHeap)
			heaps[heapCount++] = snapshot.cbvSrvUavHeap;
		if (snapshot.samplerHeap)
			heaps[heapCount++] = snapshot.samplerHeap;
		{
			DX12DiagProf::Scope timing(orderedBatch ? "Stage.OrderedDrawRestoreDescriptorHeaps" :
				"Stage.DrawSrvRestoreDescriptorHeaps");
			commandList->SetDescriptorHeaps(heapCount, heapCount ? heaps : nullptr);
			if (syncRuntime)
				SyncDescriptorHeaps(commandList, snapshot.cbvSrvUavHeap, snapshot.samplerHeap, runtimeState);
		}
		DX12DiagProf::Scope timing(orderedBatch ? "Stage.OrderedDrawRestoreTables" : "Stage.DrawSrvRestoreTables");
		if (snapshot.graphicsTableValidCount) {
			if (graphicsMask) {
				for (UINT64 m = graphicsMask; m; m &= m - 1) {
					const UINT root = static_cast<UINT>(std::countr_zero(m));
					commandList->SetGraphicsRootDescriptorTable(
						root, snapshot.graphicsTables[root].baseDescriptor);
					if (syncRuntime) {
						SyncRootDescriptorTable(
							commandList, false, root,
							snapshot.graphicsTables[root].baseDescriptor, runtimeState);
					}
				}
			} else {
				UINT remaining = snapshot.graphicsTableValidCount;
				for (UINT root = 0; root < MaxRootParameters && remaining; ++root) {
					if (snapshot.graphicsTables[root].valid) {
						commandList->SetGraphicsRootDescriptorTable(
							root, snapshot.graphicsTables[root].baseDescriptor);
						if (syncRuntime) {
							SyncRootDescriptorTable(
								commandList, false, root,
								snapshot.graphicsTables[root].baseDescriptor, runtimeState);
						}
						--remaining;
					}
				}
			}
		}
		if (snapshot.computeTableValidCount) {
			if (computeMask) {
				for (UINT64 m = computeMask; m; m &= m - 1) {
					const UINT root = static_cast<UINT>(std::countr_zero(m));
					commandList->SetComputeRootDescriptorTable(
						root, snapshot.computeTables[root].baseDescriptor);
					if (syncRuntime) {
						SyncRootDescriptorTable(
							commandList, true, root,
							snapshot.computeTables[root].baseDescriptor, runtimeState);
					}
				}
			} else {
				UINT remaining = snapshot.computeTableValidCount;
				for (UINT root = 0; root < MaxRootParameters && remaining; ++root) {
					if (snapshot.computeTables[root].valid) {
						commandList->SetComputeRootDescriptorTable(
							root, snapshot.computeTables[root].baseDescriptor);
						if (syncRuntime) {
							SyncRootDescriptorTable(
								commandList, true, root,
								snapshot.computeTables[root].baseDescriptor, runtimeState);
						}
						--remaining;
					}
				}
			}
		}
	}

	// Quiet half of the deferred restore: drop the pending entry without
	// emitting GPU commands. Used when the game re-establishes heap state
	// itself (SetDescriptorHeaps) or the recording session ends
	// (Reset/Unregister/ClearState); the shadow trackers were already
	// logically restored at defer time.
	static void DropPendingRestore(ID3D12GraphicsCommandList *commandList)
	{
		InvalidatePhysicalTableState(commandList);
		if (!commandList || gDrawSrvPendingRestoreCount == 0)
			return;
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (runtimeState) {
			if (!runtimeState->pendingDrawSrvRestore.active)
				return;
			ClearInlinePendingRestoreState(runtimeState);
			NotePendingRestoreCleared();
			return;
		}
		DX12DrawSrvPendingRestoreShard &shard =
			DrawSrvPendingRestoreShardFor(commandList);
		DX12DrawSrvPendingRestore entry;
		bool dropped = false;
		AcquireSRWLockExclusive(&shard.lock);
		auto it = shard.entries.find(commandList);
		if (it != shard.entries.end()) {
			entry = std::move(it->second);
			shard.entries.erase(it);
			shard.mutationGeneration.fetch_add(1, std::memory_order_release);
			dropped = true;
		}
		ReleaseSRWLockExclusive(&shard.lock);
		if (!dropped)
			return;
		NotePendingRestoreCleared();
		ReleasePendingRestoreEntry(&entry);
	}

	// A borrowed mirror survived its draw: make the pending entry flushable
	// again. No generation bump - the entry never left the map, and flush
	// probes never publish a negative cache entry for a borrowed one.
	static void ReleaseBorrowedPendingMirror(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState = nullptr)
	{
		if (!commandList || gDrawSrvPendingRestoreCount == 0)
			return;
		if (!runtimeState)
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (runtimeState) {
			auto &slot = runtimeState->pendingDrawSrvRestore;
			if (slot.active && slot.entry && slot.entry->borrowedByApply)
				slot.entry->borrowedByApply = false;
			return;
		}
		DX12DrawSrvPendingRestoreShard &shard =
			DrawSrvPendingRestoreShardFor(commandList);
		AcquireSRWLockExclusive(&shard.lock);
		auto it = shard.entries.find(commandList);
		if (it != shard.entries.end() && it->second.borrowedByApply)
			it->second.borrowedByApply = false;
		ReleaseSRWLockExclusive(&shard.lock);
	}

// -- persistent mirror cache -------------------------------------------

static void ClearDrawSrvMirrorCacheLocked()
{
for (auto &item : gDrawSrvMirrorCache)
item.second.Clear();
gDrawSrvMirrorCache.clear();
gDrawSrvMirrorCacheSize.store(0, std::memory_order_release);
}

// Runtime-reset boundary (config reload / device teardown): drop every
// cached mirror and all promotion sightings.
static void ClearDrawSrvMirrorCache()
{
AcquireSRWLockExclusive(&gDrawSrvMirrorCacheLock);
ClearDrawSrvMirrorCacheLocked();
gDrawSrvMirrorPlanSightings.clear();
gDrawSrvMirrorCacheGeneration = DX12ModGetReloadGenerationFast();
ReleaseSRWLockExclusive(&gDrawSrvMirrorCacheLock);
}

static bool TryGetDrawSrvMirrorCache(
UINT64 reloadGeneration,
UINT64 planFingerprint,
size_t tableCount,
ID3D12DescriptorHeap **heapOut,
std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> *tablesOut)
{
if (heapOut)
*heapOut = nullptr;
if (tablesOut)
tablesOut->clear();
if (!planFingerprint || !heapOut || !tablesOut)
return false;
if (gDrawSrvMirrorCacheSize.load(std::memory_order_acquire) == 0)
return false;

AcquireSRWLockShared(&gDrawSrvMirrorCacheLock);
const bool generationMatches =
gDrawSrvMirrorCacheGeneration == reloadGeneration;
bool found = false;
if (generationMatches)
{
auto it = gDrawSrvMirrorCache.find(planFingerprint);
if (it != gDrawSrvMirrorCache.end() &&
it->second.heap &&
it->second.tables.size() == tableCount)
{
it->second.heap->AddRef();
*heapOut = it->second.heap;
*tablesOut = it->second.tables;
found = true;
}
}
ReleaseSRWLockShared(&gDrawSrvMirrorCacheLock);
if (found)
return true;

if (!generationMatches)
{
AcquireSRWLockExclusive(&gDrawSrvMirrorCacheLock);
if (gDrawSrvMirrorCacheGeneration != reloadGeneration)
{
ClearDrawSrvMirrorCacheLocked();
gDrawSrvMirrorPlanSightings.clear();
gDrawSrvMirrorCacheGeneration = reloadGeneration;
}
ReleaseSRWLockExclusive(&gDrawSrvMirrorCacheLock);
}
return false;
}

static void StoreDrawSrvMirrorCache(
	UINT64 reloadGeneration,
	UINT64 planFingerprint,
	ID3D12DescriptorHeap *heap,
	const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> &tables)
{
	if (!heap || !planFingerprint || tables.empty())
		return;

	ID3D12DescriptorHeap *retired = nullptr;
	AcquireSRWLockExclusive(&gDrawSrvMirrorCacheLock);
	if (gDrawSrvMirrorCacheGeneration != reloadGeneration) {
		ClearDrawSrvMirrorCacheLocked();
		gDrawSrvMirrorPlanSightings.clear();
		gDrawSrvMirrorCacheGeneration = reloadGeneration;
	}
	if (gDrawSrvMirrorCache.size() >= MaxDrawSrvMirrorCacheEntries &&
			!gDrawSrvMirrorCache.contains(planFingerprint)) {
		const auto oldest = std::min_element(gDrawSrvMirrorCache.begin(), gDrawSrvMirrorCache.end(),
			[](const auto &left, const auto &right) {
				return left.second.insertionOrder < right.second.insertionOrder;
			});
		retired = oldest->second.heap;
		gDrawSrvMirrorCache.erase(oldest);
	}
	DX12DrawSrvMirrorCacheEntry &entry = gDrawSrvMirrorCache[planFingerprint];
	if (entry.heap)
		retired = entry.heap;
	heap->AddRef();
	entry.heap = heap;
	entry.tables = tables;
	entry.insertionOrder = ++gDrawSrvMirrorInsertionOrder;
	gDrawSrvMirrorCacheSize.store(gDrawSrvMirrorCache.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&gDrawSrvMirrorCacheLock);
	if (retired)
		retired->Release();
}

// A dedicated heap pays off when the same source contents survive a frame
// boundary. Repeats within one frame continue using the descriptor ring.
static UINT NoteDrawSrvMirrorPlanSighting(
	UINT64 reloadGeneration, UINT64 planFingerprint, LONG present)
{
	if (!planFingerprint)
		return 0;
	AcquireSRWLockExclusive(&gDrawSrvMirrorCacheLock);
	if (gDrawSrvMirrorCacheGeneration != reloadGeneration) {
		ClearDrawSrvMirrorCacheLocked();
		gDrawSrvMirrorPlanSightings.clear();
		gDrawSrvMirrorCacheGeneration = reloadGeneration;
	}
	if (gDrawSrvMirrorPlanSightings.size() >= MaxDrawSrvMirrorPlanSightings &&
			!gDrawSrvMirrorPlanSightings.contains(planFingerprint))
		gDrawSrvMirrorPlanSightings.clear();
	DX12DrawSrvMirrorPlanSighting &sighting = gDrawSrvMirrorPlanSightings[planFingerprint];
	if (sighting.framesSeen < DrawSrvMirrorPromotionSightings &&
			(!sighting.framesSeen || sighting.lastPresent != present)) {
		sighting.lastPresent = present;
		++sighting.framesSeen;
	}
	const UINT sightings = sighting.framesSeen;
	ReleaseSRWLockExclusive(&gDrawSrvMirrorCacheLock);
	return sightings;
}
	static DX12DrawSrvSignaturePlanTemplate BuildSignaturePlanTemplate(
		const DX12RootSignatureSummary &rootSignature)
	{
		DX12DrawSrvSignaturePlanTemplate plan;
		plan.rootSignature = rootSignature.rootSignature;
		plan.rootSignatureHash = rootSignature.hash;
		for (const DX12RootParameterSummary &parameter :
				rootSignature.parameters) {
			if (parameter.rootParameterIndex >= MaxRootParameters)
				continue;
			DX12DrawSrvRootPlanTemplate &rootPlan =
				plan.roots[parameter.rootParameterIndex];
			if (parameter.parameterType !=
					D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
					parameter.ranges.empty()) {
				rootPlan = DX12DrawSrvRootPlanTemplate();
				continue;
			}
			bool hasSampler = false;
			bool hasResource = false;
			bool dynamicCount = false;
			UINT64 fixedCount = 0;
			for (const DX12RootDescriptorRangeSummary &range :
					parameter.ranges) {
				if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
					hasSampler = true;
				else
					hasResource = true;
				if (range.numDescriptors == UINT_MAX) {
					dynamicCount = true;
					continue;
				}
				const UINT64 count =
					static_cast<UINT64>(range.effectiveOffset) + range.numDescriptors;
				fixedCount = (std::max)(fixedCount, count);
			}
			if (hasSampler == hasResource)
				continue;
			rootPlan.valid = dynamicCount || fixedCount != 0;
			rootPlan.sampler = hasSampler;
			rootPlan.dynamicCount = dynamicCount;
			rootPlan.fixedCount = fixedCount > UINT_MAX ?
				UINT_MAX : static_cast<UINT>(fixedCount);
		}
		return plan;
	}

	static const DX12DrawSrvSignaturePlanTemplate *GetSignaturePlanTemplatePtr(
		const DX12RootSignatureSummary &rootSignature)
	{
		if (!rootSignature.rootSignature)
			return nullptr;

		static constexpr size_t kTlsCacheSize = 16;
		static thread_local std::array<DX12DrawSrvTlsSignaturePlanEntry, kTlsCacheSize> tlsCache{};
		const uintptr_t ptrBits = reinterpret_cast<uintptr_t>(rootSignature.rootSignature);
		const size_t slot = ((ptrBits >> 4) ^ (ptrBits >> 12)) & (kTlsCacheSize - 1);
		DX12DrawSrvTlsSignaturePlanEntry &tls = tlsCache[slot];
		if (tls.rootSignature == rootSignature.rootSignature &&
		    tls.rootSignatureHash == rootSignature.hash) {
			return &tls.plan;
		}

		static SRWLOCK s_planCacheLock = SRWLOCK_INIT;
		static std::unordered_map<ID3D12RootSignature*,
			DX12DrawSrvSignaturePlanTemplate> s_planCache;

		AcquireSRWLockShared(&s_planCacheLock);
		auto found = s_planCache.find(rootSignature.rootSignature);
		if (found != s_planCache.end() &&
		    found->second.rootSignatureHash == rootSignature.hash) {
			tls.plan = found->second;
			ReleaseSRWLockShared(&s_planCacheLock);
			tls.rootSignature = rootSignature.rootSignature;
			tls.rootSignatureHash = rootSignature.hash;
			return &tls.plan;
		}
		ReleaseSRWLockShared(&s_planCacheLock);

		DX12DrawSrvSignaturePlanTemplate built =
			DX12DrawSrvReplacementUtils::BuildSignaturePlanTemplate(
				rootSignature);

		AcquireSRWLockExclusive(&s_planCacheLock);
		s_planCache[rootSignature.rootSignature] = built;
		ReleaseSRWLockExclusive(&s_planCacheLock);

		tls.rootSignature = rootSignature.rootSignature;
		tls.rootSignatureHash = rootSignature.hash;
		tls.plan = built;
		return &tls.plan;
	}

	static bool GetSignaturePlanTemplate(
		const DX12RootSignatureSummary &rootSignature,
		DX12DrawSrvSignaturePlanTemplate *plan)
	{
		if (!plan)
			return false;
		const DX12DrawSrvSignaturePlanTemplate *cached =
			GetSignaturePlanTemplatePtr(rootSignature);
		if (!cached)
			return false;
		*plan = *cached;
		return true;
	}

	static bool BindingCanBePatched(const DX12CurrentShaderResourceBinding &binding)
	{
		return !binding.rootDescriptor &&
			binding.tableCpuStart != 0 &&
			binding.tableGpuStart.ptr != 0 &&
			binding.descriptorIncrement != 0 &&
			binding.tableHeap != nullptr;
	}

	static uint64_t BindingKey(const DX12CurrentShaderResourceBinding &binding, bool compute)
	{
		uint64_t key = compute ? 0x9ae16a3b2f90404full : 0xc3a5c85c97cb3127ull;
		key ^= static_cast<uint64_t>(binding.rootParameterIndex) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
		key ^= static_cast<uint64_t>(binding.descriptorOffset) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
		key ^= static_cast<uint64_t>(binding.tableGpuStart.ptr) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
		return key;
	}

	static void AddOrReplaceRequest(const DX12CurrentShaderResourceBinding &binding,
		const std::shared_ptr<const DX12TextureView> &view, const std::wstring &name, bool compute,
		const char *source, std::vector<DX12DrawSrvPatchRequest> *requests)
	{
		if (!requests || !view || !BindingCanBePatched(binding))
			return;
		const uint64_t key = BindingKey(binding, compute);
		const auto found = std::find_if(requests->begin(), requests->end(), [&](const auto &request) {
			return BindingKey(request.binding, request.compute) == key;
		});
		auto &request = found == requests->end() ? requests->emplace_back() : *found;
		request.binding = binding;
		request.view = view;
		request.resourceName = name;
		request.compute = compute;
		request.source = source ? source : "";
	}


	static UINT AddThisRequestFromMatch(
		ID3D12Device *device,
		ID3D12GraphicsCommandList *commandList,
		const DX12TextureOverrideMatch *match,
		const std::wstring &resourceName,
		std::vector<DX12DrawSrvPatchRequest> *requests)
	{
		if (!device || !commandList || !requests || resourceName.empty())
			return 0;
		if (!match || !match->hasThisSrvTarget) {
			DX12_LOG("DX12DrawSrvReplacement",
				"stage=slot_patch_fail,source=this,reason=no_this_target,resource=%S",
				resourceName.c_str());
			return 0;
		}
		std::wstring selectedName;
		const auto resource = DX12DdsTextureLoadUtils::LoadDrawTextureView(
			device, commandList, resourceName, &selectedName);
		if (!resource)
			return 0;
		DX12DrawSrvReplacementUtils::AddOrReplaceRequest(
			match->thisSrvBinding, resource, selectedName, match->compute, "this", requests);
		return 1;
	}

	static bool QueueRequests(
		const std::vector<DX12DrawSrvPatchRequest> &requests,
		std::vector<DX12ModIaReplacement::DrawSrvTablePatch> *patches)
	{
		if (!patches || requests.empty())
			return false;
		for (const DX12DrawSrvPatchRequest &request : requests) {
			if (!request.view)
				continue;
			const uint64_t key = BindingKey(request.binding, request.compute);
			DX12ModIaReplacement::DrawSrvTablePatch *queued = nullptr;
			for (DX12ModIaReplacement::DrawSrvTablePatch &existing :
					*patches) {
				if (BindingKey(existing.binding, existing.compute) == key) {
					queued = &existing;
					break;
				}
			}
			if (!queued) {
				patches->push_back(
					DX12ModIaReplacement::DrawSrvTablePatch());
				queued = &patches->back();
			}
			queued->binding = request.binding;
			queued->textureView = request.view;
			queued->replacementCpu = request.view->cpu;
			queued->replacementViewFormat = request.view->desc.Format;
			queued->resourceName = request.resourceName;
			queued->source = request.source ? request.source : "";
			queued->compute = request.compute;
			queued->rootParameterIndex = request.binding.rootParameterIndex;
			queued->originalTable = request.binding.tableGpuStart;
		}
		if (patches->empty()) {
			// TIMING-build diagnostic: matching produced requests but every one
			// was dropped (null resource or null replacement descriptor). The
			// draw then executes unmodified with no other log line.
			DX12_LOG("DX12DrawSrvReplacement",
				"stage=queue_empty,requests=%zu", requests.size());
			return false;
		}
		return true;
	}

	static bool QueueRequests(const std::vector<DX12DrawSrvPatchRequest> &requests,
		DX12ModIaReplacement *replacement)
	{
		return replacement && QueueRequests(requests, &replacement->drawSrvPatches);
	}

	static bool ResolveTableHeap(
		const RootTableState &table,
		D3D12_DESCRIPTOR_HEAP_TYPE type,
		DX12DescriptorHeapSummary *heap)
	{
		if (!heap || !table.valid)
			return false;
		*heap = DX12DescriptorHeapSummary();
		if (table.runtimeHeapResolved &&
				table.runtimeHeapType == static_cast<UINT>(type) &&
				table.runtimeHeapIncrement && table.runtimeHeapGpuStart) {
			heap->heap = table.runtimeHeap;
			heap->type = table.runtimeHeapType;
			heap->numDescriptors = table.runtimeHeapNumDescriptors;
			heap->cpuStart = table.runtimeHeapCpuStart;
			heap->gpuStart = table.runtimeHeapGpuStart;
			heap->increment = table.runtimeHeapIncrement;
			return true;
		}
		return DX12FindDescriptorHeapByGpuHandle(
			table.baseDescriptor, type, heap) && heap->increment != 0;
	}

	static UINT DescriptorCountForTable(
		const DX12RootParameterSummary &parameter,
		const DX12DescriptorHeapSummary &heap,
		UINT64 tableBaseIndex,
		D3D12_DESCRIPTOR_HEAP_TYPE type)
	{
		UINT64 required = 0;
		for (const DX12RootDescriptorRangeSummary &range : parameter.ranges) {
			const bool sampler =
				range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
			if (sampler != (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER))
				continue;
			const UINT64 first = tableBaseIndex + range.effectiveOffset;
			if (first >= heap.numDescriptors)
				continue;
			const UINT64 available = heap.numDescriptors - first;
			const UINT64 declared = range.numDescriptors == UINT_MAX ?
				available : range.numDescriptors;
			const UINT64 count = (std::min)(declared, available);
			required = (std::max)(required,
				static_cast<UINT64>(range.effectiveOffset) + count);
		}
		return required > UINT_MAX ? UINT_MAX : static_cast<UINT>(required);
	}

	static const DX12RootParameterSummary *FindRootParameterSummary(
		const DX12RootSignatureSummary &rootSignature,
		UINT rootParameterIndex)
	{
		for (const DX12RootParameterSummary &candidate :
				rootSignature.parameters) {
			if (candidate.rootParameterIndex == rootParameterIndex)
				return &candidate;
		}
		return nullptr;
	}

	static bool ResolvePatchTableLocation(
		ID3D12DescriptorHeap *boundHeap,
		const RootTableState &state,
		D3D12_DESCRIPTOR_HEAP_TYPE type,
		DX12DescriptorHeapSummary *heap,
		UINT64 *tableBaseIndex,
		SIZE_T *tableCpuStart)
	{
		if (!heap || !tableBaseIndex || !tableCpuStart || !state.valid)
			return false;
		*heap = DX12DescriptorHeapSummary();
		*tableBaseIndex = 0;
		*tableCpuStart = 0;

		if (state.runtimeHeapResolved &&
		    state.runtimeHeapType == static_cast<UINT>(type) &&
		    state.runtimeHeapIncrement != 0 &&
		    state.runtimeHeap != nullptr &&
		    state.runtimeHeap == boundHeap &&
		    state.runtimeTableBaseIndex < state.runtimeHeapNumDescriptors) {
			heap->heap = state.runtimeHeap;
			heap->type = state.runtimeHeapType;
			heap->numDescriptors = state.runtimeHeapNumDescriptors;
			heap->cpuStart = state.runtimeHeapCpuStart;
			heap->gpuStart = state.runtimeHeapGpuStart;
			heap->increment = state.runtimeHeapIncrement;
			heap->version = state.runtimeHeapVersion;
			*tableBaseIndex = state.runtimeTableBaseIndex;
			*tableCpuStart = state.runtimeTableCpuStart;
			return true;
		}

		if (!ResolveTableHeap(state, type, heap) ||
		    !boundHeap ||
		    heap->heap != boundHeap ||
		    !heap->cpuStart ||
		    state.baseDescriptor.ptr < heap->gpuStart) {
			return false;
		}
		const UINT64 tableDelta = state.baseDescriptor.ptr - heap->gpuStart;
		if (tableDelta % heap->increment != 0)
			return false;
		*tableBaseIndex = tableDelta / heap->increment;
		if (*tableBaseIndex >= heap->numDescriptors)
			return false;
		*tableCpuStart =
			heap->cpuStart +
			static_cast<SIZE_T>(*tableBaseIndex) * heap->increment;
		return true;
	}

	static bool ResolvePatchTableLocation(
		const CommandListBindingState &snapshot,
		const RootTableState &state,
		D3D12_DESCRIPTOR_HEAP_TYPE type,
		DX12DescriptorHeapSummary *heap,
		UINT64 *tableBaseIndex,
		SIZE_T *tableCpuStart)
	{
		ID3D12DescriptorHeap *boundHeap =
			type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ?
				snapshot.samplerHeap : snapshot.cbvSrvUavHeap;
		return ResolvePatchTableLocation(
			boundHeap, state, type, heap, tableBaseIndex, tableCpuStart);
	}

	static bool RequestMatchesSrvLayout(
		const DX12ModIaReplacement::DrawSrvTablePatch &request,
		const DX12RootSignatureSummary &rootSignature)
	{
		const D3D12_DESCRIPTOR_RANGE_TYPE expectedType =
			request.source == "cbv" ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
			request.source == "uav" ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV :
			D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		for (const DX12RootParameterSummary &parameter :
				rootSignature.parameters) {
			if (parameter.rootParameterIndex != request.binding.rootParameterIndex ||
					parameter.parameterType !=
						D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
				continue;
			for (const DX12RootDescriptorRangeSummary &range : parameter.ranges) {
				if (range.rangeType != expectedType ||
						request.binding.descriptorOffset < range.effectiveOffset)
					continue;
				const UINT64 relative = static_cast<UINT64>(
					request.binding.descriptorOffset - range.effectiveOffset);
				if (range.numDescriptors != UINT_MAX &&
						relative >= range.numDescriptors)
					continue;
				const UINT64 shaderRegister =
					static_cast<UINT64>(range.baseShaderRegister) + relative;
				if (shaderRegister > UINT_MAX ||
						static_cast<UINT>(shaderRegister) !=
							request.binding.shaderRegister ||
						range.registerSpace != request.binding.registerSpace ||
						(request.binding.rangeIndex != UINT_MAX &&
							range.rangeIndex != request.binding.rangeIndex))
					continue;
				return true;
			}
			return false;
		}
		return false;
	}

	static bool AppendPatchTableForRoot(
		ID3D12DescriptorHeap *cbvSrvUavHeap,
		ID3D12DescriptorHeap *samplerHeap,
		const RootTableState &state,
		UINT root,
		const DX12RootSignatureSummary &rootSignature,
		const DX12DrawSrvSignaturePlanTemplate &cachedPlan,
		bool compute,
		std::vector<DX12DrawSrvPatchTable> *tables,
		UINT *totalDescriptors)
	{
		// Mirrors land in the pre-skin descriptor ring, whose offsets are
		// rewound once GPU references drain; the old 65536 hard refusal made
		// bindless / large-table root signatures permanently ineligible for
		// texture replacement (IA geometry replacement took another path and
		// kept working). Cap at the ring's own maximum instead: oversized
		// mirrors degrade to ring churn, not to a silently missing mod.
		static constexpr UINT MaxMirroredDescriptors =
			PreSkinDescriptorRingMaximumCapacity;
		const DX12DrawSrvRootPlanTemplate &rootPlan = cachedPlan.roots[root];
		if (!rootPlan.valid)
			return false;
		const D3D12_DESCRIPTOR_HEAP_TYPE type = rootPlan.sampler ?
			D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER :
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		ID3D12DescriptorHeap *boundHeap =
			rootPlan.sampler ? samplerHeap : cbvSrvUavHeap;
		DX12DescriptorHeapSummary heap = {};
		UINT64 tableBaseIndex = 0;
		SIZE_T tableCpuStart = 0;
		if (!ResolvePatchTableLocation(
				boundHeap, state, type,
				&heap, &tableBaseIndex, &tableCpuStart)) {
			return false;
		}
		UINT count = 0;
		if (rootPlan.dynamicCount) {
			const DX12RootParameterSummary *parameter =
				DX12DrawSrvReplacementUtils::FindRootParameterSummary(
					rootSignature, root);
			if (!parameter)
				return false;
			count = DescriptorCountForTable(
				*parameter, heap, tableBaseIndex, type);
		} else if (tableBaseIndex < heap.numDescriptors) {
			const UINT64 available = heap.numDescriptors - tableBaseIndex;
			const UINT64 clampedCount = (std::min)(
				static_cast<UINT64>(rootPlan.fixedCount),
				available);
			count = clampedCount > UINT_MAX ?
				UINT_MAX : static_cast<UINT>(clampedCount);
		}
		if (!count)
			return false;
		DX12DrawSrvPatchTable table;
		table.compute = compute;
		table.rootParameterIndex = root;
		table.sampler = rootPlan.sampler;
		table.cpuStart = tableCpuStart;
		table.gpuStart = state.baseDescriptor;
		table.heap = heap.heap;
		table.increment = heap.increment;
		table.count = count;
		table.heapNumDescriptors = heap.numDescriptors;
		table.heapVersion = heap.version;
		if (!rootPlan.sampler) {
			if (*totalDescriptors > MaxMirroredDescriptors ||
					count > MaxMirroredDescriptors - *totalDescriptors) {
				return false;
			}
			table.tempOffset = *totalDescriptors;
			table.allocOffset = *totalDescriptors;
			*totalDescriptors += count;
		}
		tables->push_back(table);
		return true;
	}

	static bool AppendPatchTables(
		const DX12SimulateContext &rt,
		const DX12RootSignatureSummary &rootSignature,
		bool compute,
		std::vector<DX12DrawSrvPatchTable> *tables,
		UINT *totalDescriptors)
	{
		if (!tables || !totalDescriptors)
			return false;
		const DX12DrawSrvSignaturePlanTemplate *cachedPlan =
			DX12DrawSrvReplacementUtils::GetSignaturePlanTemplatePtr(rootSignature);
		if (!cachedPlan)
			return false;
		const UINT64 validMask = compute ?
			rt.computeRootTableValidMask : rt.graphicsRootTableValidMask;
		const RootTableState *rootTables = compute ?
			rt.computeRootTables : rt.graphicsRootTables;
		for (UINT64 m = validMask; m; m &= m - 1) {
			const UINT root = static_cast<UINT>(std::countr_zero(m));
			if (!AppendPatchTableForRoot(
					rt.cbvSrvUavHeap, rt.samplerHeap, rootTables[root], root,
					rootSignature, *cachedPlan, compute, tables, totalDescriptors)) {
				return false;
			}
		}
		return true;
	}

	static bool AppendPatchTables(
		const CommandListBindingState &snapshot,
		const DX12RootSignatureSummary &rootSignature,
		bool compute,
		std::vector<DX12DrawSrvPatchTable> *tables,
		UINT *totalDescriptors)
	{
		if (!tables || !totalDescriptors)
			return false;
		const DX12DrawSrvSignaturePlanTemplate *cachedPlan =
			DX12DrawSrvReplacementUtils::GetSignaturePlanTemplatePtr(rootSignature);
		if (!cachedPlan)
			return false;
		const RootTableState *rootTables = compute ?
			snapshot.computeTables : snapshot.graphicsTables;
		for (UINT root = 0; root < MaxRootParameters; ++root) {
			if (!rootTables[root].valid)
				continue;
			if (!AppendPatchTableForRoot(
					snapshot.cbvSrvUavHeap, snapshot.samplerHeap, rootTables[root], root,
					rootSignature, *cachedPlan, compute, tables, totalDescriptors)) {
				return false;
			}
		}
		return true;
	}

	// Descriptor contents are read by the GPU at execution time, not captured by
	// Draw*. Mirror every active graphics table into a command-list-lived heap,
	// patch that mirror, and temporarily bind it for the draw. This prevents the
	// game's descriptor ring from overwriting the replacement before submission.
	static void RetainPatchTextures(ID3D12GraphicsCommandList *list,
		std::span<const DX12ModIaReplacement::DrawSrvTablePatch> patches,
		DX12SimulateContext *state = nullptr)
	{
		if (!state)
			state = DX12CommandListRuntime::GetStatePtrFast(list);
		for (const auto &patch : patches)
			if (patch.textureView && patch.textureView->resource)
				DX12RetainRecordedPipelineObject(list, state, patch.textureView->resource.Get());
	}

	static bool PrepareOrderedBatch(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
		const std::array<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>, 2> &patches,
		DX12OrderedDrawBatch &batch)
	{
		DX12_PROF_STAGE_SCOPE(DrawSrvPrepareOrderedBatch);
		FlushPendingRestore(commandList);
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		static thread_local CommandListBindingState fallbackSnapshot;
		ID3D12RootSignature *graphicsRootSigPtr = nullptr;
		ID3D12RootSignature *computeRootSigPtr = nullptr;
		ID3D12DescriptorHeap *sourceCbvHeap = nullptr;
		ID3D12DescriptorHeap *sourceSamplerHeap = nullptr;
		std::shared_ptr<const DX12RootSignatureSummary> rootSignature;
		{
			DX12_PROF_STAGE_SCOPE(OrderedDrawSnapshotBindings);
			if (runtimeState) {
				graphicsRootSigPtr = runtimeState->graphicsRootSignature;
				computeRootSigPtr = runtimeState->computeRootSignature;
				sourceCbvHeap = runtimeState->cbvSrvUavHeap;
				sourceSamplerHeap = runtimeState->samplerHeap;
			} else {
				if (!DX12BindingTracker::SnapshotBindingState(commandList, &fallbackSnapshot))
					return false;
				graphicsRootSigPtr = fallbackSnapshot.graphicsRootSignature;
				computeRootSigPtr = fallbackSnapshot.computeRootSignature;
				sourceCbvHeap = fallbackSnapshot.cbvSrvUavHeap;
				sourceSamplerHeap = fallbackSnapshot.samplerHeap;
			}
			if (!graphicsRootSigPtr)
				return false;
			rootSignature = DX12GetRootSignatureSummaryShared(graphicsRootSigPtr);
			if (!rootSignature)
				return false;
		}

		static thread_local std::vector<DX12DrawSrvPatchTable> tlsTables;
		tlsTables.clear();
		auto &tables = tlsTables;
		UINT total = 0;
		const bool appended = runtimeState
			? AppendPatchTables(*runtimeState, *rootSignature, false, &tables, &total)
			: AppendPatchTables(fallbackSnapshot, *rootSignature, false, &tables, &total);
		if (!appended || !total)
			return false;
		const UINT64 sourceVersion = DX12GetDescriptorHeapVersion(sourceCbvHeap);
		for (auto &table : tables) {
			if (!table.sampler)
				table.heapVersion = sourceVersion;
		}
		const auto matches = [](const auto &patch, const DX12DrawSrvPatchTable &table) {
			return !table.sampler && !patch.compute &&
				patch.binding.rootParameterIndex == table.rootParameterIndex &&
				patch.binding.tableGpuStart.ptr == table.gpuStart.ptr &&
				patch.binding.descriptorOffset < table.count;
		};
		for (const auto &variant : patches) {
			for (const auto &patch : variant) {
				if (!patch.replacementCpu.ptr || patch.compute || !RequestMatchesSrvLayout(patch, *rootSignature) ||
					std::none_of(tables.begin(), tables.end(), [&](const auto &table) { return matches(patch, table); }))
					return false;
			}
		}

		static thread_local std::vector<UINT> tlsSecondOffsets;
		tlsSecondOffsets.clear();
		auto &secondOffsets = tlsSecondOffsets;
		secondOffsets.reserve(tables.size());
		const auto samePatch = [](const auto &a, const auto &b) {
			return a.binding.descriptorOffset == b.binding.descriptorOffset &&
				a.replacementCpu.ptr == b.replacementCpu.ptr && a.replacementViewFormat == b.replacementViewFormat;
		};
		for (const auto &table : tables) {
			// Unchanged roots share a single table within the prepared pair.
			const auto covered = [&](const auto &left, const auto &right) {
				return std::all_of(left.begin(), left.end(), [&](const auto &patch) {
					return !matches(patch, table) || std::any_of(right.begin(), right.end(), [&](const auto &other) {
						return matches(other, table) && samePatch(patch, other);
					});
				});
			};
			if (covered(patches[0], patches[1]) && covered(patches[1], patches[0])) {
				secondOffsets.push_back(table.tempOffset);
			} else {
				if (table.count > PreSkinDescriptorRingMaximumCapacity - total)
					return false;
				secondOffsets.push_back(total);
				total += table.count;
			}
		}
		const UINT64 generation = DX12ModGetReloadGenerationFast();
		const UINT64 fingerprint =
			ComputePlanFingerprint(sourceCbvHeap, sourceSamplerHeap, graphicsRootSigPtr, computeRootSigPtr, tables, patches[0]) *
			UINT64_C(0x9e3779b97f4a7c15) ^
			ComputePlanFingerprint(sourceCbvHeap, sourceSamplerHeap, graphicsRootSigPtr, computeRootSigPtr, tables, patches[1]) ^
			UINT64_C(0x7220426174636832);
		static thread_local std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> tlsHandles;
		tlsHandles.clear();
		auto &handles = tlsHandles;
		ID3D12DescriptorHeap *heap = nullptr;
		const bool sourceHeapIsHighChurn = SourceTablesUseHighChurnHeap(tables);
		if (sourceVersion && !sourceHeapIsHighChurn &&
				TryGetDrawSrvMirrorCache(generation, fingerprint, tables.size() * 2, &heap, &handles)) {
			RetainPreSkinDescriptorHeapForCommandList(commandList, heap);
			heap->Release();
			DX12_PROF_COUNT("Rm.OrderedDrawBatchCacheHits");
		} else {
			D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
			D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
			UINT stride = 0;
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dedicated;
			constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			if (sourceVersion && !sourceHeapIsHighChurn &&
				NoteDrawSrvMirrorPlanSighting(generation, fingerprint, DX12RuntimeState::GetPresentCount()) >=
				DrawSrvMirrorPromotionSightings) {
				const D3D12_DESCRIPTOR_HEAP_DESC desc{type, total, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
				device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&dedicated));
			}
			if (dedicated) {
				heap = dedicated.Get();
				cpu = heap->GetCPUDescriptorHandleForHeapStart();
				gpu = heap->GetGPUDescriptorHandleForHeapStart();
				stride = device->GetDescriptorHandleIncrementSize(type);
			} else if (!EnsurePreSkinDescriptorRingLocked(device, commandList, total, &cpu, &gpu, &stride, &heap)) {
				return false;
			}
			DX12InternalReplayScope internalReplay;
			static thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> tlsDestinations;
			static thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> tlsSources;
			tlsDestinations.clear();
			tlsSources.clear();
			auto &destinations = tlsDestinations;
			auto &sources = tlsSources;
			handles.reserve(tables.size() * 2);
			for (size_t variant = 0; variant < patches.size(); ++variant) {
				for (size_t i = 0; i < tables.size(); ++i) {
					const auto &table = tables[i];
					if (table.sampler) {
						handles.push_back(table.gpuStart);
						continue;
					}
					const UINT offset = variant == 0 ? table.tempOffset : secondOffsets[i];
					handles.push_back({gpu.ptr + UINT64(offset) * stride});
					if (variant != 0 && offset == table.tempOffset)
						continue;
					DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw source;
					const D3D12_CPU_DESCRIPTOR_HANDLE dest{cpu.ptr + SIZE_T(offset) * stride};
					{
						DX12_PROF_STAGE_SCOPE(OrderedDrawCopyReadableDescriptors);
						if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(table.cpuStart, type, &source) ||
							!source.heap || source.heap->heap != table.heap ||
							!CopyReadableDescriptorsRaw(source.heap, source.slot, table.count, dest))
							return false;
					}
					for (const auto &patch : patches[variant]) {
						if (matches(patch, table)) {
							destinations.push_back({dest.ptr + SIZE_T(patch.binding.descriptorOffset) * stride});
							sources.push_back(patch.replacementCpu);
						}
					}
				}
			}
			if (!destinations.empty()) {
				DX12_PROF_STAGE_SCOPE(OrderedDrawCopyPatchDescriptors);
				device->CopyDescriptors(static_cast<UINT>(destinations.size()), destinations.data(), nullptr,
					static_cast<UINT>(sources.size()), sources.data(), nullptr, type);
			}
			if (dedicated) {
				RetainPreSkinDescriptorHeapForCommandList(commandList, heap);
				if (sourceVersion == DX12GetDescriptorHeapVersion(sourceCbvHeap))
					StoreDrawSrvMirrorCache(generation, fingerprint, heap, handles);
			}
			DX12_PROF_COUNT("Rm.OrderedDrawBatchBuilds");
		}
		if (runtimeState) {
			CaptureBindingSnapshotFromRuntime(*runtimeState, batch.originalBindings,
				&batch.originalGraphicsTableMask, &batch.originalComputeTableMask);
		} else {
			CaptureBindingSnapshotFromFallback(fallbackSnapshot, batch.originalBindings,
				&batch.originalGraphicsTableMask, &batch.originalComputeTableMask);
		}
		batch.roots.clear();
		batch.roots.reserve(tables.size());
		for (const auto &table : tables)
			batch.roots.push_back(table.rootParameterIndex);
		const auto halfway = handles.begin() + tables.size();
		batch.tables[0].assign(handles.begin(), halfway);
		batch.tables[1].assign(halfway, handles.end());
		batch.heap = heap;
		for (const auto &variant : patches)
			RetainPatchTextures(commandList, variant, runtimeState);
		return true;
	}

	static void BindOrderedBatch(ID3D12GraphicsCommandList *commandList,
		const DX12OrderedDrawBatch &batch, size_t drawIndex)
	{
		DX12_PROF_STAGE_SCOPE(OrderedDrawBind);
		DX12InternalReplayScope internalReplay;
		InvalidatePhysicalTableState(commandList);
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		const bool syncRuntime = NeedsRuntimeHeapSync(commandList, runtimeState);
		if (drawIndex == 0) {
			DX12_PROF_STAGE_SCOPE(OrderedDrawSetDescriptorHeaps);
			ID3D12DescriptorHeap *heaps[]{batch.heap, batch.originalBindings.samplerHeap};
			commandList->SetDescriptorHeaps(heaps[1] ? 2 : 1, heaps);
			if (syncRuntime)
				SyncDescriptorHeaps(commandList, heaps[0], heaps[1], runtimeState);
		}
		DX12_PROF_STAGE_SCOPE(OrderedDrawBindTables);
		for (size_t i = 0; i < batch.roots.size(); ++i) {
			const auto handle = batch.tables[drawIndex][i];
			if (drawIndex == 0 || handle.ptr != batch.tables[0][i].ptr) {
				commandList->SetGraphicsRootDescriptorTable(batch.roots[i], handle);
				if (syncRuntime)
					SyncRootDescriptorTable(commandList, false, batch.roots[i], handle, runtimeState);
			}
		}
	}

	static bool ApplyPending(
		ID3D12Device *device,
		ID3D12GraphicsCommandList *commandList,
		std::span<const DX12ModIaReplacement::DrawSrvTablePatch> patches,
		DX12ModIaReplacement::DrawSrvApplyState *applyState,
		bool hasDraws,
		bool hasDispatches,
		bool executeOriginalDraw,
		DX12SimulateContext *runtimeState = nullptr,
		UINT auxSrvRootParam = UINT_MAX,
		const std::vector<std::shared_ptr<const DX12TextureView>> *auxSrvViews = nullptr)
	{
		DX12_DIAG_QPC(applyBegin);
		const bool hasAuxSrv = (auxSrvRootParam != UINT_MAX) && auxSrvViews && !auxSrvViews->empty();
		const UINT auxSrvCount = hasAuxSrv ? static_cast<UINT>(auxSrvViews->size()) : 0u;
		if (!device || !commandList || !applyState || patches.empty())
			return false;
		if (applyState->applied) {
			DX12_LOG("DX12DrawSrvReplacement",
				"stage=table_patch_fail,reason=already_applied");
			return false;
		}
		if (!runtimeState)
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		const bool isBundle = runtimeState
			? (runtimeState->isBundle ||
				(!runtimeState->device && commandList->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE))
			: (commandList->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE);
		if (isBundle) {
			DX12ModIaReplacement bundleTemp;
			bundleTemp.drawSrvPatches.assign(patches.begin(), patches.end());
			const bool bundleApplied = DX12ModApplyDrawSrvReplacementBundle(
				device, commandList, &bundleTemp, executeOriginalDraw || hasDraws);
			if (bundleApplied)
				*applyState = std::move(bundleTemp.drawSrvApplyState);
			return bundleApplied;
		}
		// Inspect any deferred restore for this list up front. When runtimeState
		// is present (normal wrapped command lists), mutate the inline entry in
		// place with zero shard locks and zero 4.6 KB copies. Only bare lists
		// without a DX12SimulateContext fall back to the global sharded map.
		// On every failure path below, existingPending is still untouched and is
		// flushed so the original draw never executes against a stale mirror.
		std::unique_ptr<DX12DrawSrvPendingRestore> fallbackTakenPending;
		DX12DrawSrvPendingRestore *existingPending = nullptr;
		bool hadPending = false;
		if (runtimeState) {
			auto &inlineSlot = runtimeState->pendingDrawSrvRestore;
			if (inlineSlot.active && inlineSlot.entry) {
				hadPending = true;
				existingPending = inlineSlot.entry.get();
			}
		} else if (gDrawSrvPendingRestoreCount != 0) {
			fallbackTakenPending = std::make_unique<DX12DrawSrvPendingRestore>();
			hadPending = TakePendingRestore(commandList, fallbackTakenPending.get());
			if (hadPending)
				existingPending = fallbackTakenPending.get();
			else
				fallbackTakenPending.reset();
		}
		auto failWithPendingRestore = [&]() {
			if (applyState)
				applyState->ResetForDraw();
			if (hadPending) {
				if (runtimeState) {
					FlushPendingRestore(commandList);
				} else if (fallbackTakenPending) {
					PutBackPendingRestore(commandList, std::move(*fallbackTakenPending));
					fallbackTakenPending.reset();
					FlushPendingRestore(commandList);
				}
			}
			return false;
		};
		auto releaseFallbackPending = [&]() {
			if (fallbackTakenPending) {
				ReleasePendingRestoreEntry(fallbackTakenPending.get());
				fallbackTakenPending.reset();
			}
		};
		DX12_DIAG_QPC(planBegin);
		static thread_local CommandListBindingState fallbackSnapshot;
		ID3D12DescriptorHeap *originalCbvHeap = nullptr;
		ID3D12DescriptorHeap *originalSamplerHeap = nullptr;
		ID3D12RootSignature *graphicsRootSigPtr = nullptr;
		ID3D12RootSignature *computeRootSigPtr = nullptr;
		UINT graphicsTableValidCount = 0;
		UINT computeTableValidCount = 0;
		if (runtimeState) {
			originalCbvHeap = runtimeState->cbvSrvUavHeap;
			originalSamplerHeap = runtimeState->samplerHeap;
			graphicsRootSigPtr = runtimeState->graphicsRootSignature;
			computeRootSigPtr = runtimeState->computeRootSignature;
			graphicsTableValidCount = runtimeState->graphicsRootTableValidCount;
			computeTableValidCount = runtimeState->computeRootTableValidCount;
		} else {
			if (!DX12BindingTracker::SnapshotBindingState(commandList, &fallbackSnapshot)) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=binding_snapshot");
				return failWithPendingRestore();
			}
			originalCbvHeap = fallbackSnapshot.cbvSrvUavHeap;
			originalSamplerHeap = fallbackSnapshot.samplerHeap;
			graphicsRootSigPtr = fallbackSnapshot.graphicsRootSignature;
			computeRootSigPtr = fallbackSnapshot.computeRootSignature;
			graphicsTableValidCount = fallbackSnapshot.graphicsTableValidCount;
			computeTableValidCount = fallbackSnapshot.computeTableValidCount;
		}
		bool needsGraphicsTables = executeOriginalDraw || hasDraws;
		bool needsComputeTables = hasDispatches;
		for (const DX12ModIaReplacement::DrawSrvTablePatch &request : patches) {
			if (request.compute)
				needsComputeTables = true;
			else
				needsGraphicsTables = true;
		}
		static thread_local std::vector<DX12DrawSrvPatchTable> tlsTables;
		tlsTables.clear();
		auto &tables = tlsTables;
		UINT totalDescriptors = 0;
		std::shared_ptr<const DX12RootSignatureSummary> graphicsRootSignature;
		std::shared_ptr<const DX12RootSignatureSummary> computeRootSignature;
		if (needsGraphicsTables && graphicsTableValidCount) {
			graphicsRootSignature = graphicsRootSigPtr
				? DX12GetRootSignatureSummaryShared(graphicsRootSigPtr)
				: nullptr;
			const bool appended = graphicsRootSignature && (runtimeState
				? AppendPatchTables(*runtimeState, *graphicsRootSignature, false, &tables, &totalDescriptors)
				: AppendPatchTables(fallbackSnapshot, *graphicsRootSignature, false, &tables, &totalDescriptors));
			if (!appended) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=graphics_root_signature");
				return failWithPendingRestore();
			}
		}
		if (needsComputeTables && computeTableValidCount) {
			computeRootSignature = computeRootSigPtr
				? DX12GetRootSignatureSummaryShared(computeRootSigPtr)
				: nullptr;
			const bool appended = computeRootSignature && (runtimeState
				? AppendPatchTables(*runtimeState, *computeRootSignature, true, &tables, &totalDescriptors)
				: AppendPatchTables(fallbackSnapshot, *computeRootSignature, true, &tables, &totalDescriptors));
			if (!appended) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=compute_root_signature");
				return failWithPendingRestore();
			}
		}
		if (tables.empty() || !totalDescriptors) {
			DX12_LOG("DX12DrawSrvReplacement",
				"stage=table_patch_fail,reason=table_plan");
			return failWithPendingRestore();
		}
		for (const DX12ModIaReplacement::DrawSrvTablePatch &request : patches) {
			const DX12RootSignatureSummary *requestRootSignature =
				request.compute ? computeRootSignature.get() : graphicsRootSignature.get();
			if (!requestRootSignature ||
					!RequestMatchesSrvLayout(request, *requestRootSignature)) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=request_layout,bindSpace=%s,"
					"root=%u,range=%u,slot=%u,space=%u,offset=%u",
					request.compute ? "compute" : "graphics",
					request.binding.rootParameterIndex,
					request.binding.rangeIndex,
					request.binding.shaderRegister,
					request.binding.registerSpace,
					request.binding.descriptorOffset);
				return failWithPendingRestore();
			}
			bool found = false;
			for (DX12DrawSrvPatchTable &table : tables) {
				if (table.sampler ||
						table.compute != request.compute ||
						table.rootParameterIndex != request.binding.rootParameterIndex ||
						table.gpuStart.ptr != request.binding.tableGpuStart.ptr)
					continue;
				if (request.binding.descriptorOffset >= table.count)
					return failWithPendingRestore();
				table.hasPatch = true;
				found = true;
				break;
			}
			if (!found || !request.replacementCpu.ptr) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=request_table,root=%u,offset=%u",
					request.binding.rootParameterIndex,
					request.binding.descriptorOffset);
				return failWithPendingRestore();
			}
		}
		DX12_PROF_CPU_STAGE(
			"DrawSrv",
			"build_mirror_plan",
			0,
			static_cast<LONG64>(totalDescriptors),
			DX12_DIAG_ELAPSED_US(planBegin));

		// Deferred-restore reuse: a pending entry whose plan fingerprint
		// matches this draw means the previous patched draw's mirror heap and
		// patched tables are still bound on this list - any game command that
		// could have changed that physical state would have flushed or dropped
		// the entry. The draw executes with exactly that state: emit nothing,
		// skip the mirror copy, the heap switch and every root-table rebind.
		// All textures in the matching plan were already retained on this list.
		const UINT64 planFingerprint = ComputePlanFingerprint(
			originalCbvHeap, originalSamplerHeap, graphicsRootSigPtr, computeRootSigPtr,
			tables, patches, auxSrvRootParam, auxSrvViews);
		const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
		if (!hasAuxSrv && hadPending &&
				existingPending->planFingerprint == planFingerprint &&
				existingPending->reloadGeneration == reloadGeneration &&
				existingPending->patchHeap) {
			ID3D12DescriptorHeap *patchHeap = existingPending->patchHeap;
			existingPending->borrowedByApply = true;
			if (!runtimeState) {
				PutBackPendingRestore(commandList, std::move(*fallbackTakenPending));
				fallbackTakenPending.reset();
			}
			applyState->applied = true;
			applyState->borrowedPendingMirror = true;
			applyState->patchHeap = patchHeap;
			applyState->planFingerprint = planFingerprint;
			applyState->reloadGeneration = reloadGeneration;
			DX12_PROF_CPU_STAGE(
				"DrawSrv",
				"reuse_deferred_mirror",
				0,
				static_cast<LONG64>(totalDescriptors),
				DX12_DIAG_ELAPSED_US(applyBegin));
			return true;
		}

		// Commit helper invoked only once the apply cannot fail (and before any
		// command-list or shadow-tracker mutation). On the inline path it writes
		// directly into runtimeState->pendingDrawSrvRestore with zero shard locks,
		// zero 4.6 KB copies, and zero atomic flips between consecutive draws.
		auto commitPendingTarget = [&](
			ID3D12DescriptorHeap *newPatchHeap,
			bool preserveRecentAndSiblings) -> DX12DrawSrvPendingRestore * {
			if (runtimeState) {
				DX12DrawSrvPendingRestore *target =
					EnsureInlinePendingRestore(runtimeState);
				if (!preserveRecentAndSiblings) {
					target->recentPlanCount = 0;
					target->recentPlanWriteIdx = 0;
					target->ringSiblingHeap = nullptr;
					target->ringSiblingLastGpuBase = 0;
					target->ringSiblingCount = 0;
					target->ringSiblingWriteIdx = 0;
				}
				CaptureBindingSnapshotFromRuntime(
					*runtimeState,
					target->originalBindings,
					&target->originalGraphicsTableMask,
					&target->originalComputeTableMask);
				UpdatePendingRestoreHeaps(
					target, originalCbvHeap, originalSamplerHeap);
				target->patchHeap = newPatchHeap;
				target->planFingerprint = planFingerprint;
				target->reloadGeneration = reloadGeneration;
				target->borrowedByApply = true;
				if (!hadPending) {
					runtimeState->pendingDrawSrvRestore.active = true;
					target->inlineActive = true;
					NotePendingRestorePublished();
				}
				return target;
			}
			CaptureBindingSnapshotFromFallback(
				fallbackSnapshot,
				applyState->originalBindings,
				&applyState->originalGraphicsTableMask,
				&applyState->originalComputeTableMask);
			return nullptr;
		};

		// Carry forward intra-recording ring mirror slices across consecutive
		// patched sub-draws (e.g. RabbitFX alternating Mask -> Diffuse -> Glow
		// across 15-20 sub-meshes on the same command list). Any intervening
		// game command or heap reset drops/flushes existingPending, invalidating
		// recentPlans automatically.
		if (hadPending && existingPending->reloadGeneration == reloadGeneration) {
			const UINT copyCount = (std::min)(existingPending->recentPlanCount,
				DX12ModIaReplacement::DrawSrvApplyState::kMaxRecentRingPlans);
			if (!runtimeState) {
				applyState->recentPlanCount = copyCount;
				applyState->recentPlanWriteIdx = existingPending->recentPlanWriteIdx;
				for (UINT i = 0; i < copyCount; ++i)
					applyState->recentPlans[i] = existingPending->recentPlans[i];
			}
			if (tables.size() <= existingPending->recentPlans[0].tableGpus.size()) {
				for (UINT rpIdx = 0; rpIdx < copyCount; ++rpIdx) {
					const auto &rp = existingPending->recentPlans[rpIdx];
					if (rp.planFingerprint == planFingerprint &&
						rp.patchHeap != nullptr &&
						rp.tableCount == tables.size() &&
						(!hasAuxSrv || (rp.auxSrvRootParam == auxSrvRootParam && rp.auxTableGpu.ptr != 0))) {
						ID3D12DescriptorHeap *const prevPatchHeap = existingPending->patchHeap;
						ID3D12DescriptorHeap *const prevSamplerHeap = existingPending->samplerHeap;
						const UINT64 prevPlanFp = existingPending->planFingerprint;
						ID3D12DescriptorHeap *const rpPatchHeap = rp.patchHeap;
						commitPendingTarget(rpPatchHeap, true);
						applyState->patchHeap = rpPatchHeap;
						applyState->planFingerprint = planFingerprint;
						applyState->reloadGeneration = reloadGeneration;
						DX12InternalReplayScope internalReplay;
						const bool syncRuntime = NeedsRuntimeHeapSync(commandList, runtimeState);
						const bool needSetHeaps =
							prevPatchHeap != rpPatchHeap || prevSamplerHeap != originalSamplerHeap;
						auto &phys = PhysicalTableStateTls();
						const bool physMatches = !needSetHeaps &&
							phys.commandList == commandList &&
							phys.patchHeap == rpPatchHeap &&
							phys.samplerHeap == originalSamplerHeap &&
							phys.planFingerprint == prevPlanFp &&
							phys.reloadGeneration == reloadGeneration;
						if (needSetHeaps) {
							ID3D12DescriptorHeap *heaps[2] = { rpPatchHeap, originalSamplerHeap };
							commandList->SetDescriptorHeaps(originalSamplerHeap ? 2 : 1, heaps);
						}
						if (!physMatches) {
							phys.commandList = commandList;
							phys.patchHeap = rpPatchHeap;
							phys.samplerHeap = originalSamplerHeap;
							phys.reloadGeneration = reloadGeneration;
							phys.graphicsMask = 0;
							phys.computeMask = 0;
						}
						phys.planFingerprint = planFingerprint;
						if (syncRuntime)
							SyncDescriptorHeaps(commandList, rpPatchHeap, originalSamplerHeap, runtimeState);
						for (size_t index = 0; index < tables.size(); ++index) {
							const DX12DrawSrvPatchTable &table = tables[index];
							const D3D12_GPU_DESCRIPTOR_HANDLE tableGpu =
								table.sampler ? table.gpuStart : rp.tableGpus[index];
							const UINT root = table.rootParameterIndex;
							bool skipBind = false;
							if (root < MaxRootParameters) {
								const UINT64 bit = UINT64{1} << root;
								if (table.compute) {
									if (physMatches && (phys.computeMask & bit) && phys.computeTables[root].ptr == tableGpu.ptr)
										skipBind = true;
									else {
										phys.computeMask |= bit;
										phys.computeTables[root] = tableGpu;
									}
								} else {
									if (physMatches && (phys.graphicsMask & bit) && phys.graphicsTables[root].ptr == tableGpu.ptr)
										skipBind = true;
									else {
										phys.graphicsMask |= bit;
										phys.graphicsTables[root] = tableGpu;
									}
								}
							}
							if (!skipBind) {
								if (table.compute)
									commandList->SetComputeRootDescriptorTable(root, tableGpu);
								else
									commandList->SetGraphicsRootDescriptorTable(root, tableGpu);
							}
							if (syncRuntime) {
								SyncRootDescriptorTable(
									commandList, table.compute, root, tableGpu, runtimeState);
							}
						}
						if (hasAuxSrv && rp.auxTableGpu.ptr != 0) {
							bool skipAuxBind = false;
							if (auxSrvRootParam < MaxRootParameters) {
								const UINT64 bit = UINT64{1} << auxSrvRootParam;
								if (physMatches && (phys.graphicsMask & bit) && phys.graphicsTables[auxSrvRootParam].ptr == rp.auxTableGpu.ptr)
									skipAuxBind = true;
								else {
									phys.graphicsMask |= bit;
									phys.graphicsTables[auxSrvRootParam] = rp.auxTableGpu;
								}
							}
							if (!skipAuxBind)
								commandList->SetGraphicsRootDescriptorTable(auxSrvRootParam, rp.auxTableGpu);
						}
						applyState->applied = true;
						applyState->borrowedPendingMirror = false;
						releaseFallbackPending();
						return true;
					}
				}
			}
		}

		RetainPatchTextures(commandList, patches, runtimeState);
		if (hasAuxSrv) {
			for (const auto &v : *auxSrvViews) {
				if (v) {
					if (v->resource)
						DX12RetainRecordedPipelineObject(commandList, runtimeState, v->resource.Get());
					if (v->heap)
						DX12RetainRecordedPipelineObject(commandList, runtimeState, v->heap.Get());
				}
			}
		}

		const bool sourceHeapIsHighChurn = SourceTablesUseHighChurnHeap(tables);

		// Persistent mirror reuse: an earlier apply already mirrored and patched
		// exactly this plan into a dedicated heap (the fingerprint covers every
		// source heap's content version, so an identical fingerprint means the
		// source descriptors are unchanged). Rebind it and skip the ring
		// allocation plus both descriptor copy batches; restore is unchanged.
		static thread_local std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> tlsCachedTables;
		tlsCachedTables.clear();
		ID3D12DescriptorHeap *cachedHeap = nullptr;
		const size_t expectedCacheTableCount = tables.size() + (hasAuxSrv ? 1u : 0u);
		if (!sourceHeapIsHighChurn &&
				TryGetDrawSrvMirrorCache(
					reloadGeneration, planFingerprint, expectedCacheTableCount,
					&cachedHeap, &tlsCachedTables)) {
			const bool keepRecent = hadPending && existingPending->reloadGeneration == reloadGeneration;
			ID3D12DescriptorHeap *const prevPatchHeap = hadPending ? existingPending->patchHeap : nullptr;
			ID3D12DescriptorHeap *const prevSamplerHeap = hadPending ? existingPending->samplerHeap : nullptr;
			const UINT64 prevPlanFp = hadPending ? existingPending->planFingerprint : 0;
			DX12DrawSrvPendingRestore *targetPending = commitPendingTarget(cachedHeap, keepRecent);
			if (targetPending) {
				targetPending->ringSiblingHeap = nullptr;
				targetPending->ringSiblingLastGpuBase = 0;
				targetPending->ringSiblingCount = 0;
				targetPending->ringSiblingWriteIdx = 0;
			}
			applyState->patchHeap = cachedHeap;
			applyState->planFingerprint = planFingerprint;
			applyState->reloadGeneration = reloadGeneration;
			DX12InternalReplayScope internalReplay;
			const bool syncRuntime = NeedsRuntimeHeapSync(commandList, runtimeState);
			const bool needSetHeaps = !hadPending ||
				prevPatchHeap != cachedHeap ||
				prevSamplerHeap != originalSamplerHeap;
			auto &phys = PhysicalTableStateTls();
			const bool physMatches = hadPending && !needSetHeaps &&
				phys.commandList == commandList &&
				phys.patchHeap == cachedHeap &&
				phys.samplerHeap == originalSamplerHeap &&
				phys.planFingerprint == prevPlanFp &&
				phys.reloadGeneration == reloadGeneration;
			if (needSetHeaps) {
				ID3D12DescriptorHeap *heaps[2] = { cachedHeap, originalSamplerHeap };
				commandList->SetDescriptorHeaps(originalSamplerHeap ? 2 : 1, heaps);
			}
			if (!physMatches) {
				phys.commandList = commandList;
				phys.patchHeap = cachedHeap;
				phys.samplerHeap = originalSamplerHeap;
				phys.reloadGeneration = reloadGeneration;
				phys.graphicsMask = 0;
				phys.computeMask = 0;
			}
			phys.planFingerprint = planFingerprint;
			if (syncRuntime)
				SyncDescriptorHeaps(commandList, cachedHeap, originalSamplerHeap, runtimeState);
			for (size_t index = 0; index < tables.size(); ++index) {
				const DX12DrawSrvPatchTable &table = tables[index];
				const D3D12_GPU_DESCRIPTOR_HANDLE tableGpu =
					table.sampler ? table.gpuStart : tlsCachedTables[index];
				const UINT root = table.rootParameterIndex;
				bool skipBind = false;
				if (root < MaxRootParameters) {
					const UINT64 bit = UINT64{1} << root;
					if (table.compute) {
						if (physMatches && (phys.computeMask & bit) && phys.computeTables[root].ptr == tableGpu.ptr)
							skipBind = true;
						else {
							phys.computeMask |= bit;
							phys.computeTables[root] = tableGpu;
						}
					} else {
						if (physMatches && (phys.graphicsMask & bit) && phys.graphicsTables[root].ptr == tableGpu.ptr)
							skipBind = true;
						else {
							phys.graphicsMask |= bit;
							phys.graphicsTables[root] = tableGpu;
						}
					}
				}
				if (!skipBind) {
					if (table.compute)
						commandList->SetComputeRootDescriptorTable(root, tableGpu);
					else
						commandList->SetGraphicsRootDescriptorTable(root, tableGpu);
				}
				if (syncRuntime) {
					SyncRootDescriptorTable(
						commandList, table.compute, root, tableGpu, runtimeState);
				}
			}
			if (hasAuxSrv && tlsCachedTables.size() > tables.size() && tlsCachedTables[tables.size()].ptr != 0) {
				const D3D12_GPU_DESCRIPTOR_HANDLE cachedAuxGpu = tlsCachedTables[tables.size()];
				bool skipAuxBind = false;
				if (auxSrvRootParam < MaxRootParameters) {
					const UINT64 bit = UINT64{1} << auxSrvRootParam;
					if (physMatches && (phys.graphicsMask & bit) && phys.graphicsTables[auxSrvRootParam].ptr == cachedAuxGpu.ptr)
						skipAuxBind = true;
					else {
						phys.graphicsMask |= bit;
						phys.graphicsTables[auxSrvRootParam] = cachedAuxGpu;
					}
				}
				if (!skipAuxBind)
					commandList->SetGraphicsRootDescriptorTable(auxSrvRootParam, cachedAuxGpu);
			}
			RetainPreSkinDescriptorHeapForCommandList(commandList, cachedHeap);
			cachedHeap->Release();
			applyState->applied = true;
			applyState->borrowedPendingMirror = false;
			DX12_PROF_CPU_STAGE(
				"DrawSrv",
				"reuse_persistent_mirror",
				0,
				static_cast<LONG64>(totalDescriptors),
				DX12_DIAG_ELAPSED_US(applyBegin));
			releaseFallbackPending();
			return true;
		}
		D3D12_CPU_DESCRIPTOR_HANDLE tempCpuBase = {};
		D3D12_GPU_DESCRIPTOR_HANDLE tempGpuBase = {};
		UINT tempIncrement = 0;
		ID3D12DescriptorHeap *tempHeap = nullptr;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dedicatedHeap;
		DX12_DIAG_QPC(allocateBegin);
		if (!sourceHeapIsHighChurn &&
				NoteDrawSrvMirrorPlanSighting(reloadGeneration, planFingerprint,
					DX12RuntimeState::GetPresentCount()) >=
				DrawSrvMirrorPromotionSightings) {
			DX12_PROF_STAGE_SCOPE(DrawSrvCreateDedicatedMirrorHeap);
			const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
				totalDescriptors + auxSrvCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
			device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&dedicatedHeap));
		}
		// Resolve the source CBV/SRV/UAV heap once via lock-free RCU raw slot lookup:
		// reused both for per-table PhysicalWriteFingerprint sibling matching and
		// for CopyReadableDescriptorsRaw below (avoiding per-table weak_ptr locks).
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw resolvedSourceHeap{};
		bool resolvedSourceHeapValid = false;
		for (const DX12DrawSrvPatchTable &table : tables) {
			if (table.sampler)
				continue;
			if (DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
					table.cpuStart, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &resolvedSourceHeap) &&
				resolvedSourceHeap.heap && resolvedSourceHeap.heap->heap == table.heap &&
				resolvedSourceHeap.heap->increment != 0) {
				resolvedSourceHeapValid = true;
			}
			break;
		}
		bool liveSourceHeapVersionQueried = false;
		UINT64 liveSourceHeapVersion = 0;
		auto getLiveSourceHeapVersion = [&]() -> UINT64 {
			if (!liveSourceHeapVersionQueried) {
				liveSourceHeapVersionQueried = true;
				liveSourceHeapVersion = originalCbvHeap
					? DX12GetDescriptorHeapVersion(originalCbvHeap)
					: 0;
			}
			return liveSourceHeapVersion;
		};
		auto tableSiblingVersion = [&](DX12DrawSrvPatchTable &table) -> UINT64 {
			if (table.physVersion != 0)
				return table.physVersion;
			if (resolvedSourceHeapValid && table.heap == resolvedSourceHeap.heap->heap &&
				table.cpuStart >= resolvedSourceHeap.heap->cpuStart) {
				const UINT baseSlot = static_cast<UINT>(
					(table.cpuStart - resolvedSourceHeap.heap->cpuStart) / resolvedSourceHeap.heap->increment);
				table.baseSlot = baseSlot;
				if (resolvedSourceHeap.heap->readable) {
					const UINT64 fp = resolvedSourceHeap.heap->readable->PhysicalWriteFingerprint(baseSlot, table.count);
					if (fp != 0) {
						table.physVersion = fp | (UINT64{1} << 63);
						return table.physVersion;
					}
				}
			}
			const UINT64 v = getLiveSourceHeapVersion() & ~(UINT64{1} << 63);
			table.physVersion = v;
			return v;
		};
		bool ringSiblingCacheReset = false;
		D3D12_GPU_DESCRIPTOR_HANDLE auxTableGpu = {};
		auto writeAuxSrvsAt = [&](UINT auxOffset) {
			if (!hasAuxSrv)
				return;
			D3D12_SHADER_RESOURCE_VIEW_DESC nullAuxSrv{};
			nullAuxSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			nullAuxSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullAuxSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullAuxSrv.Texture2D.MipLevels = 1;
			for (UINT k = 0; k < auxSrvCount; ++k) {
				D3D12_CPU_DESCRIPTOR_HANDLE dst{
					tempCpuBase.ptr + static_cast<SIZE_T>(auxOffset + k) * tempIncrement };
				const auto &v = (*auxSrvViews)[k];
				if (v && v->cpu.ptr)
					device->CopyDescriptorsSimple(1, dst, v->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				else
					device->CreateShaderResourceView(nullptr, &nullAuxSrv, dst);
			}
			auxTableGpu.ptr = tempGpuBase.ptr + static_cast<UINT64>(auxOffset) * tempIncrement;
		};
		if (dedicatedHeap) {
			tempHeap = dedicatedHeap.Get();
			tempCpuBase = tempHeap->GetCPUDescriptorHandleForHeapStart();
			tempGpuBase = tempHeap->GetGPUDescriptorHandleForHeapStart();
			tempIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			writeAuxSrvsAt(totalDescriptors);
		} else {
			// Intra-ring unchanged sibling table reuse: if an earlier ring draw
			// on this same command list already mirrored an unpatched sibling
			// root table into the same live ring heap at the same physical write
			// fingerprint (or fallback source heap version), reuse its GPU handle
			// directly without allocating ring slots or copying descriptors.
			UINT auxRingOffset = totalDescriptors;
			UINT ringAllocDescriptors = totalDescriptors + auxSrvCount;
			ID3D12DescriptorHeap *candidateRingHeap = nullptr;
			UINT64 candidateLastGpuBase = 0;
			bool anySiblingReused = false;
			if (runtimeState && hadPending &&
					existingPending->reloadGeneration == reloadGeneration &&
					existingPending->ringSiblingHeap &&
					existingPending->ringSiblingCount > 0) {
				candidateRingHeap = existingPending->ringSiblingHeap;
				candidateLastGpuBase = existingPending->ringSiblingLastGpuBase;
				const UINT siblingCount = (std::min)(
					existingPending->ringSiblingCount,
					DX12DrawSrvPendingRestore::kMaxRingSiblingTables);
				UINT reducedAlloc = 0;
				for (DX12DrawSrvPatchTable &table : tables) {
					if (table.sampler)
						continue;
					if (!table.hasPatch) {
						const UINT64 sibVer = tableSiblingVersion(table);
						if (sibVer != 0) {
							for (UINT s = 0; s < siblingCount; ++s) {
								const DX12DrawSrvRingSiblingTable &cached =
									existingPending->ringSiblingTables[s];
								if (cached.compute == table.compute &&
										cached.rootParameterIndex == table.rootParameterIndex &&
										cached.sourceHeap == table.heap &&
										cached.gameGpuStart == table.gpuStart.ptr &&
										cached.count == table.count &&
										cached.sourceHeapVersion == sibVer &&
										cached.mirroredGpuStart.ptr != 0) {
									table.reusedRingGpu = cached.mirroredGpuStart;
									anySiblingReused = true;
									break;
								}
							}
						}
					}
					if (table.reusedRingGpu.ptr == 0) {
						table.allocOffset = reducedAlloc;
						reducedAlloc += table.count;
					}
				}
				if (anySiblingReused && reducedAlloc > 0) {
					auxRingOffset = reducedAlloc;
					ringAllocDescriptors = reducedAlloc + auxSrvCount;
				} else if (anySiblingReused) {
					anySiblingReused = false;
					for (DX12DrawSrvPatchTable &table : tables) {
						table.reusedRingGpu = {};
						table.allocOffset = table.tempOffset;
					}
				}
			}
			DX12_PROF_STAGE_SCOPE(DrawSrvAllocateMirrorRingRange);
			if (!EnsurePreSkinDescriptorRingLocked(device, commandList, ringAllocDescriptors,
					&tempCpuBase, &tempGpuBase, &tempIncrement, &tempHeap)) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=descriptor_ring,count=%u",
					ringAllocDescriptors);
				return failWithPendingRestore();
			}
			// If the ring switched heaps or wrapped on this draw, reused handles
			// from the previous ring heap are no longer in tempHeap: discard them
			// and allocate a fresh full slice in the new ring heap.
			if (anySiblingReused &&
					(tempHeap != candidateRingHeap || tempGpuBase.ptr < candidateLastGpuBase)) {
				ringSiblingCacheReset = true;
				for (DX12DrawSrvPatchTable &table : tables) {
					table.reusedRingGpu = {};
					table.allocOffset = table.tempOffset;
				}
				auxRingOffset = totalDescriptors;
				if (!EnsurePreSkinDescriptorRingLocked(device, commandList, totalDescriptors + auxSrvCount,
						&tempCpuBase, &tempGpuBase, &tempIncrement, &tempHeap)) {
					DX12_LOG("DX12DrawSrvReplacement",
						"stage=table_patch_fail,reason=descriptor_ring,count=%u",
						totalDescriptors + auxSrvCount);
					return failWithPendingRestore();
				}
			}
			writeAuxSrvsAt(auxRingOffset);
		}
		DX12_PROF_CPU_STAGE(
			"DrawSrv",
			"allocate_mirror_range",
			0,
			static_cast<LONG64>(totalDescriptors),
			DX12_DIAG_ELAPSED_US(allocateBegin));

		DX12InternalReplayScope internalReplay;
		DX12_DIAG_QPC(copyBegin);
		// D3D12 does not allow a shader-visible heap as a copy source. The
		// tracker preserves native staging copies and complete CBV records.
		for (DX12DrawSrvPatchTable &table : tables) {
			if (table.sampler || table.reusedRingGpu.ptr != 0)
				continue;
			const D3D12_CPU_DESCRIPTOR_HANDLE destination{
				tempCpuBase.ptr + static_cast<SIZE_T>(table.allocOffset) * tempIncrement};
			bool copied = false;
			if (resolvedSourceHeapValid && table.heap == resolvedSourceHeap.heap->heap &&
				table.cpuStart >= resolvedSourceHeap.heap->cpuStart) {
				if (table.baseSlot == UINT_MAX) {
					table.baseSlot = static_cast<UINT>(
						(table.cpuStart - resolvedSourceHeap.heap->cpuStart) / resolvedSourceHeap.heap->increment);
				}
				copied = CopyReadableDescriptorsRaw(
					resolvedSourceHeap.heap, table.baseSlot, table.count, destination);
			} else {
				DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw source;
				if (DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(table.cpuStart,
						D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &source) &&
					source.heap && source.heap->heap == table.heap) {
					copied = CopyReadableDescriptorsRaw(
						source.heap, source.slot, table.count, destination);
				}
			}
			if (!copied) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=source_mirror,root=%u,count=%u",
					table.rootParameterIndex, table.count);
				return failWithPendingRestore();
			}
		}
		static thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> tlsCopyDestStarts;
		static thread_local std::vector<UINT> tlsCopyDestSizes;
		static thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> tlsCopySrcStarts;
		static thread_local std::vector<UINT> tlsCopySrcSizes;
		std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> &copyDestStarts = tlsCopyDestStarts;
		std::vector<UINT> &copyDestSizes = tlsCopyDestSizes;
		std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> &copySrcStarts = tlsCopySrcStarts;
		std::vector<UINT> &copySrcSizes = tlsCopySrcSizes;
		copyDestStarts.clear();
		copyDestSizes.clear();
		copySrcStarts.clear();
		copySrcSizes.clear();
		for (const DX12ModIaReplacement::DrawSrvTablePatch &request : patches) {
			for (const DX12DrawSrvPatchTable &table : tables) {
				if (table.sampler ||
						table.compute != request.compute ||
						table.rootParameterIndex != request.binding.rootParameterIndex ||
						table.gpuStart.ptr != request.binding.tableGpuStart.ptr)
					continue;
				D3D12_CPU_DESCRIPTOR_HANDLE destination = tempCpuBase;
				destination.ptr += static_cast<SIZE_T>(
					table.allocOffset + request.binding.descriptorOffset) * tempIncrement;
				copyDestStarts.push_back(destination);
				copyDestSizes.push_back(1);
				copySrcStarts.push_back(request.replacementCpu);
				copySrcSizes.push_back(1);
				break;
			}
		}
		// Flush after the mirror batch so patched slots still overwrite the
		// mirrored originals, exactly like the sequential calls did.
		if (!copyDestStarts.empty()) {
			device->CopyDescriptors(
				static_cast<UINT>(copyDestStarts.size()), copyDestStarts.data(),
				copyDestSizes.data(),
				static_cast<UINT>(copySrcStarts.size()), copySrcStarts.data(),
				copySrcSizes.data(),
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		}
		DX12_PROF_CPU_STAGE(
			"DrawSrv",
			"copy_mirror_descriptors",
			0,
			static_cast<LONG64>(totalDescriptors),
			DX12_DIAG_ELAPSED_US(copyBegin));

		// Commit point: all failable steps succeeded. Persist the authoritative
		// restore snapshot before issuing any command-list state mutation.
		const bool needSetHeaps = !hadPending ||
			existingPending->patchHeap != tempHeap ||
			existingPending->samplerHeap != originalSamplerHeap;
		const UINT64 prevPlanFp = hadPending ? existingPending->planFingerprint : 0;
		const bool keepRecentAndSiblings = hadPending &&
			existingPending->reloadGeneration == reloadGeneration;
		DX12DrawSrvPendingRestore *targetPending =
			commitPendingTarget(tempHeap, keepRecentAndSiblings);
		applyState->patchHeap = tempHeap;
		applyState->planFingerprint = planFingerprint;
		applyState->reloadGeneration = reloadGeneration;
		applyState->applied = true;
		applyState->borrowedPendingMirror = false;

		DX12_DIAG_QPC(bindBegin);
		const bool syncRuntime = NeedsRuntimeHeapSync(commandList, runtimeState);
		auto &phys = PhysicalTableStateTls();
		const bool physMatches = hadPending && !needSetHeaps &&
			phys.commandList == commandList &&
			phys.patchHeap == tempHeap &&
			phys.samplerHeap == originalSamplerHeap &&
			phys.planFingerprint == prevPlanFp &&
			phys.reloadGeneration == reloadGeneration;
		if (needSetHeaps) {
			ID3D12DescriptorHeap *heaps[2] = { tempHeap, originalSamplerHeap };
			commandList->SetDescriptorHeaps(originalSamplerHeap ? 2 : 1, heaps);
		}
		if (!physMatches) {
			phys.commandList = commandList;
			phys.patchHeap = tempHeap;
			phys.samplerHeap = originalSamplerHeap;
			phys.reloadGeneration = reloadGeneration;
			phys.graphicsMask = 0;
			phys.computeMask = 0;
		}
		phys.planFingerprint = planFingerprint;
		if (syncRuntime)
			SyncDescriptorHeaps(commandList, tempHeap, originalSamplerHeap, runtimeState);
		constexpr UINT kRecentCap =
			DX12ModIaReplacement::DrawSrvApplyState::kMaxRecentRingPlans;
		const bool recordRecentRingPlan = !dedicatedHeap &&
			tables.size() <= applyState->recentPlans[0].tableGpus.size();
		DX12ModIaReplacement::DrawSrvRecentRingPlan *recentSlotPtr = nullptr;
		UINT recentWriteSlot = 0;
		if (recordRecentRingPlan) {
			if (targetPending) {
				recentWriteSlot = targetPending->recentPlanWriteIdx % kRecentCap;
				recentSlotPtr = &targetPending->recentPlans[recentWriteSlot];
			} else {
				recentWriteSlot = applyState->recentPlanWriteIdx % kRecentCap;
				recentSlotPtr = &applyState->recentPlans[recentWriteSlot];
			}
			recentSlotPtr->planFingerprint = planFingerprint;
			recentSlotPtr->patchHeap = tempHeap;
			recentSlotPtr->tableCount = static_cast<UINT>(tables.size());
			recentSlotPtr->auxSrvRootParam = hasAuxSrv ? auxSrvRootParam : UINT_MAX;
			recentSlotPtr->auxTableGpu = hasAuxSrv ? auxTableGpu : D3D12_GPU_DESCRIPTOR_HANDLE{};
		}
		const bool canRecordSiblings = targetPending && !dedicatedHeap;
		if (targetPending) {
			if (dedicatedHeap) {
				targetPending->ringSiblingHeap = nullptr;
				targetPending->ringSiblingLastGpuBase = 0;
				targetPending->ringSiblingCount = 0;
				targetPending->ringSiblingWriteIdx = 0;
			} else {
				if (ringSiblingCacheReset ||
						targetPending->ringSiblingHeap != tempHeap ||
						tempGpuBase.ptr < targetPending->ringSiblingLastGpuBase) {
					targetPending->ringSiblingHeap = tempHeap;
					targetPending->ringSiblingCount = 0;
					targetPending->ringSiblingWriteIdx = 0;
				}
				targetPending->ringSiblingLastGpuBase = tempGpuBase.ptr;
			}
		}
		for (size_t index = 0; index < tables.size(); ++index) {
			DX12DrawSrvPatchTable &table = tables[index];
			D3D12_GPU_DESCRIPTOR_HANDLE tableGpu = table.gpuStart;
			if (!table.sampler) {
				if (table.reusedRingGpu.ptr != 0) {
					tableGpu = table.reusedRingGpu;
				} else {
					tableGpu = tempGpuBase;
					tableGpu.ptr += static_cast<UINT64>(table.allocOffset) * tempIncrement;
					if (canRecordSiblings && !table.hasPatch) {
						const UINT64 sibVer = tableSiblingVersion(table);
						if (sibVer != 0) {
							constexpr UINT kSibCap =
								DX12DrawSrvPendingRestore::kMaxRingSiblingTables;
							DX12DrawSrvRingSiblingTable *slot = nullptr;
							for (UINT s = 0; s < targetPending->ringSiblingCount; ++s) {
								DX12DrawSrvRingSiblingTable &existing =
									targetPending->ringSiblingTables[s];
								if (existing.compute == table.compute &&
										existing.rootParameterIndex == table.rootParameterIndex &&
										existing.sourceHeap == table.heap &&
										existing.gameGpuStart == table.gpuStart.ptr &&
										existing.count == table.count) {
									slot = &existing;
									break;
								}
							}
							if (!slot) {
								const UINT writeIdx = targetPending->ringSiblingWriteIdx % kSibCap;
								slot = &targetPending->ringSiblingTables[writeIdx];
								targetPending->ringSiblingWriteIdx = (writeIdx + 1) % kSibCap;
								if (targetPending->ringSiblingCount < kSibCap)
									++targetPending->ringSiblingCount;
							}
							slot->sourceHeap = table.heap;
							slot->gameGpuStart = table.gpuStart.ptr;
							slot->sourceHeapVersion = sibVer;
							slot->rootParameterIndex = table.rootParameterIndex;
							slot->count = table.count;
							slot->compute = table.compute;
							slot->mirroredGpuStart = tableGpu;
						}
					}
				}
			}
			if (recentSlotPtr)
				recentSlotPtr->tableGpus[index] = tableGpu;
			const UINT root = table.rootParameterIndex;
			bool skipBind = false;
			if (root < MaxRootParameters) {
				const UINT64 bit = UINT64{1} << root;
				if (table.compute) {
					if (physMatches && (phys.computeMask & bit) && phys.computeTables[root].ptr == tableGpu.ptr)
						skipBind = true;
					else {
						phys.computeMask |= bit;
						phys.computeTables[root] = tableGpu;
					}
				} else {
					if (physMatches && (phys.graphicsMask & bit) && phys.graphicsTables[root].ptr == tableGpu.ptr)
						skipBind = true;
					else {
						phys.graphicsMask |= bit;
						phys.graphicsTables[root] = tableGpu;
					}
				}
			}
			if (!skipBind) {
				if (table.compute)
					commandList->SetComputeRootDescriptorTable(root, tableGpu);
				else
					commandList->SetGraphicsRootDescriptorTable(root, tableGpu);
			}
			if (syncRuntime) {
				SyncRootDescriptorTable(
					commandList, table.compute, root, tableGpu, runtimeState);
			}
		}
		if (hasAuxSrv && auxTableGpu.ptr != 0) {
			commandList->SetGraphicsRootDescriptorTable(auxSrvRootParam, auxTableGpu);
			if (auxSrvRootParam < MaxRootParameters) {
				phys.graphicsMask |= (UINT64{1} << auxSrvRootParam);
				phys.graphicsTables[auxSrvRootParam] = auxTableGpu;
			}
		}
		if (recordRecentRingPlan) {
			if (targetPending) {
				targetPending->recentPlanWriteIdx = (recentWriteSlot + 1) % kRecentCap;
				if (targetPending->recentPlanCount < kRecentCap)
					++targetPending->recentPlanCount;
			} else {
				applyState->recentPlanWriteIdx = (recentWriteSlot + 1) % kRecentCap;
				if (applyState->recentPlanCount < kRecentCap)
					++applyState->recentPlanCount;
			}
		}
		DX12_PROF_CPU_STAGE(
			"DrawSrv",
			"bind_mirror_tables",
			0,
			static_cast<LONG64>(tables.size()),
			DX12_DIAG_ELAPSED_US(bindBegin));
		DX12_PROF_CPU_STAGE(
			"DrawSrv",
			"apply_total",
			0,
			static_cast<LONG64>(totalDescriptors),
			DX12_DIAG_ELAPSED_US(applyBegin));
		if (dedicatedHeap) {
			tlsCachedTables.clear();
			tlsCachedTables.reserve(tables.size() + (hasAuxSrv ? 1u : 0u));
			for (const DX12DrawSrvPatchTable &table : tables) {
				D3D12_GPU_DESCRIPTOR_HANDLE gpu = table.gpuStart;
				if (!table.sampler)
					gpu.ptr = tempGpuBase.ptr + static_cast<UINT64>(table.allocOffset) * tempIncrement;
				tlsCachedTables.push_back(gpu);
			}
			if (hasAuxSrv)
				tlsCachedTables.push_back(auxTableGpu);
			RetainPreSkinDescriptorHeapForCommandList(commandList, tempHeap);
			StoreDrawSrvMirrorCache(reloadGeneration, planFingerprint, tempHeap, tlsCachedTables);
		}
		releaseFallbackPending();
		return true;
	}

	static bool ApplyPending(
		ID3D12Device *device,
		ID3D12GraphicsCommandList *commandList,
		DX12ModIaReplacement *replacement,
		bool executeOriginalDraw,
		DX12SimulateContext *runtimeState = nullptr)
	{
		if (!device || !commandList || !replacement ||
				replacement->drawSrvPatches.empty())
			return false;
		if (!runtimeState)
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		const bool isBundle = runtimeState
			? (runtimeState->isBundle ||
				(!runtimeState->device && commandList->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE))
			: (commandList->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE);
		if (isBundle) {
			if (replacement->drawSrvApplyState.applied) {
				DX12_LOG("DX12DrawSrvReplacement",
					"stage=table_patch_fail,reason=already_applied");
				return false;
			}
			// Bundles cannot swap heaps themselves: mirror into the bundle's
			// session heap instead; the ExecuteBundle parent replay binds it.
			return DX12ModApplyDrawSrvReplacementBundle(
				device, commandList, replacement, executeOriginalDraw);
		}
		return ApplyPending(
			device, commandList,
			std::span<const DX12ModIaReplacement::DrawSrvTablePatch>(replacement->drawSrvPatches),
			&replacement->drawSrvApplyState,
			!replacement->draws.empty(),
			!replacement->dispatches.empty(),
			executeOriginalDraw,
			runtimeState);
	}

	static void Restore(
		ID3D12GraphicsCommandList *commandList,
		DX12ModIaReplacement::DrawSrvApplyState *applyState)
	{
		DX12_DIAG_QPC(restoreBegin);
		if (!applyState)
			return;
		DX12ModIaReplacement::DrawSrvApplyState &state = *applyState;
		if (state.bundleMode) {
			DX12ModIaReplacement bundleTemp;
			bundleTemp.drawSrvApplyState = std::move(state);
			DX12ModRestoreDrawSrvReplacementBundle(commandList, &bundleTemp);
			state.ResetForDraw();
			return;
		}
		if (!commandList || !state.applied || !state.patchHeap) {
			state.ResetForDraw();
			return;
		}
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (state.borrowedPendingMirror) {
			// This draw reused the still-bound deferred mirror: nothing was
			// emitted for it, so there is nothing to undo. Release the
			// borrow; the pending entry stays live for the next draw.
			ReleaseBorrowedPendingMirror(commandList, runtimeState);
			state.ResetForDraw();
			return;
		}
		// Logical restore only: the shadow trackers return to the game's
		// bindings immediately, while the GPU-side heap/table restore stays
		// deferred. On the inline path the pending entry already lives in
		// runtimeState->pendingDrawSrvRestore with borrowedByApply == true, so
		// clearing that flag makes it flushable with zero copies or locks.
		if (runtimeState && runtimeState->pendingDrawSrvRestore.active &&
				runtimeState->pendingDrawSrvRestore.entry &&
				runtimeState->pendingDrawSrvRestore.entry->borrowedByApply) {
			DX12DrawSrvPendingRestore *inlineEntry =
				runtimeState->pendingDrawSrvRestore.entry.get();
			if (NeedsRuntimeHeapSync(commandList, runtimeState)) {
				RestoreLogicalBindings(
					commandList,
					runtimeState,
					inlineEntry->originalBindings,
					inlineEntry->originalGraphicsTableMask,
					inlineEntry->originalComputeTableMask);
			}
			DX12_PROF_CPU_STAGE(
				"DrawSrv",
				"restore_logical",
				0,
				static_cast<LONG64>(
					static_cast<size_t>(inlineEntry->originalBindings.graphicsTableValidCount) +
					inlineEntry->originalBindings.computeTableValidCount),
				DX12_DIAG_ELAPSED_US(restoreBegin));
			inlineEntry->borrowedByApply = false;
			state.ResetForDraw();
			return;
		}
		if (NeedsRuntimeHeapSync(commandList, runtimeState)) {
			RestoreLogicalBindings(
				commandList,
				runtimeState,
				state.originalBindings,
				state.originalGraphicsTableMask,
				state.originalComputeTableMask);
		}
		DX12_PROF_CPU_STAGE(
			"DrawSrv",
			"restore_logical",
			0,
			static_cast<LONG64>(static_cast<size_t>(state.originalBindings.graphicsTableValidCount) +
				state.originalBindings.computeTableValidCount),
			DX12_DIAG_ELAPSED_US(restoreBegin));
		DeferPendingRestore(commandList, &state);
		// The payload was moved into the pending entry above, so only the
		// markers need clearing (see DrawSrvApplyState::ResetForDraw).
		state.ResetForDraw();
	}

	static void Restore(
		ID3D12GraphicsCommandList *commandList,
		DX12ModIaReplacement *replacement)
	{
		if (!replacement)
			return;
		if (replacement->drawSrvApplyState.bundleMode) {
			// Bundle apply: rebind the session mirrors immediately (no
			// deferred restore exists on bundle lists).
			DX12ModRestoreDrawSrvReplacementBundle(commandList, replacement);
			return;
		}
		Restore(commandList, &replacement->drawSrvApplyState);
		replacement->drawSrvPatches.clear();
	}
};

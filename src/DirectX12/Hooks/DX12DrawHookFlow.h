#pragma once

// Draw hook flow.
// Split out of DX12Hooks.h; include that umbrella header from existing code.

#include "../Config/DX12ShaderDirectory.h"
#include "../Core/CommandState/DX12AnalysisOptions.h"
#include "../DX12Core.h"

#include "Nektra/NktHookLib.h"
#include "util_min.h"
#include "crc32c.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <thread>

bool DX12ModPrepareIndependentIndexedDraw(ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const DrawCallParameters &call,
	DX12ModIaReplacement *&replacementOut, bool *matchedIndependentNoEffectOut);
void DX12ModReleaseIndependentDrawTransientRefs();

class DX12DrawHookFlow
{
public:
	static bool CanForwardBoundIndexedDraw(
		const DX12SimulateContext *state, UINT64 flags, UINT count, UINT first)
	{
		if (!state || !count || !state->ia.indexCandidateAbsent ||
			(state->boundReplacement && state->boundReplacement->augmentedRootSignature) ||
			DX12ModMayHaveIndependentIndexedDraw(first, count))
			return false;
		constexpr UINT64 blocked = DX12HotPathState::FLAG_HUNT_ENABLED |
			DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE | DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE |
			DX12HotPathState::FLAG_LIVE_READBACK |
			DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE | DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS |
			DX12HotPathState::FLAG_DUMP_USAGE;
		if ((flags & blocked) || !(flags & DX12HotPathState::FLAG_SHADER_OVERRIDES) ||
			DX12FrameAnalysisState::IsCaptureRequested() || DX12IaReplacementDrawScope::IsExecuting())
			return false;
		if ((flags & DX12HotPathState::FLAG_PRESENT_REPLACEMENT) &&
			DX12ModPresentReplacementPendingForCurrentPresent())
			return false;
		if (DX12HotPathState::trackImplicitIndexBuffers.load(std::memory_order_relaxed) &&
			state->ia.hasIndexBuffer && !state->ia.indexBufferExplicit)
			return false;

		const auto &ia = state->ia;
		const auto &decision = state->drawDecision;
		if (!decision.indexedDrawCandidates || decision.indexedDrawCandidates->empty() || decision.staticReplacementReady ||
			decision.pipelineState != state->pipelineState ||
			decision.reloadGeneration != ia.indexCandidateReloadGeneration ||
			decision.reloadGeneration != DX12ModGetReloadGenerationFast() ||
			state->staticTemplateIaApplied || ia.indexBufferStaticReplaced || ia.vertexBufferStaticReplacedMask ||
			!ia.hasIndexBuffer || !ia.indexBufferHashValid || ia.indexBufferHash != ia.indexCandidateHash ||
			ia.indexBufferHashResolveGeneration != DX12GetIaHashResolveGeneration())
			return false;

		if (first)
			return false;
		const auto format = ia.indexBuffer.Format;
		if (format != DXGI_FORMAT_R16_UINT && format != DXGI_FORMAT_R32_UINT)
			return false;
		return UINT64(count) * DX12IaRegion::IndexFormatStride(format) == ia.indexBuffer.SizeInBytes;
	}

	// Per-PSO noop fast path for the command-list wrapper: when the compiled
	// draw decision proves the current PSO can never match any override, the
	// draw can be forwarded without entering the generic draw interpreter.
	// This is exactly the interpreter-internal NoopNeverMatches forward, minus
	// the entry tax (flag re-reads, telemetry counts, decision validation).
	// Safe only when no per-draw bookkeeping can apply, hence the gates:
	//   - hunt / frame analysis / shader dump need per-draw recording;
	//   - shader descriptor tracking and live readback need binding events;
	//   - redirected static IA / template IA bindings need the restore checks
	//     the interpreter performs before forwarding;
	//   - a pending present replacement must be recorded first;
	//   - a capture request that has not activated yet must not miss draws.
	// The decision itself is validated exactly like
	// precompiledDecisionStillCurrent (PSO, reload generation, globals).
	template <typename Fn>
	static bool TryForwardNoopDraw(
		DX12SimulateContext *runtimeState,
		UINT64 drawFlags,
		Fn &&executeOriginal,
		bool indexed = true)
	{
		if (!runtimeState || (runtimeState->boundReplacement && runtimeState->boundReplacement->augmentedRootSignature))
			return false;
		// A pending deferred draw-SRV restore must flush before any draw; the
		// generic path routes through the draw executor, which flushes.
		if (drawFlags & DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE)
			return false;
		if (drawFlags & (DX12HotPathState::FLAG_HUNT_ENABLED |
				DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE |
				DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE |
				DX12HotPathState::FLAG_SHADER_DESCRIPTOR_TRACK |
				DX12HotPathState::FLAG_LIVE_READBACK |
				DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS |
				DX12HotPathState::FLAG_DUMP_USAGE))
			return false;
		if (DX12FrameAnalysisState::IsCaptureRequested())
			return false;
		const DX12ActiveIaState &ia = runtimeState->ia;
		if (DX12HotPathState::trackImplicitIndexBuffers.load(std::memory_order_relaxed) &&
			indexed && ia.hasIndexBuffer && !ia.indexBufferExplicit)
			return false;
		if (ia.indexBufferStaticReplaced || ia.vertexBufferStaticReplacedMask)
			return false;
		if (runtimeState->staticTemplateIaApplied)
			return false;
		if ((drawFlags & DX12HotPathState::FLAG_PRESENT_REPLACEMENT) &&
				DX12ModPresentReplacementPendingForCurrentPresent())
			return false;
		const DX12CompiledDrawDecision &decision = runtimeState->drawDecision;
		if (!decision.resolved ||
				decision.pipelineState != runtimeState->pipelineState)
			return false;
		const bool noopForDraw =
			decision.kind == DX12CompiledDrawDecisionKind::NoopNeverMatches ||
			(decision.kind == DX12CompiledDrawDecisionKind::NeedsIaHash &&
				decision.indexedDrawCandidates && !decision.staticReplacementReady &&
				((!indexed && !ia.hasIndexBuffer) || decision.indexedDrawCandidates->empty()));
		if (!noopForDraw)
			return false;
		if (decision.reloadGeneration != DX12ModGetReloadGenerationFast())
			return false;
		const bool activeShaderOverrides =
			(drawFlags & DX12HotPathState::FLAG_SHADER_OVERRIDES) != 0;
		if (decision.hasActiveShaderOverrides != activeShaderOverrides)
			return false;
		// Keep frame-draw accounting identical to the interpreter path
		// (needsModWork is necessarily set when this fast path is reached).
		// The verbose per-frame counter log that consumed the frame shards was
		// retired with the unified diagnostics refactor, so the increment is
		// gone as well.
		executeOriginal();
		return true;
	}

	static void ExecuteHook(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		UINT64 flagsWord = DX12HotPathState::HookWorkFlags)
	{
		if (!(flagsWord & (DX12HotPathState::MASK_DRAW_WORK |
			DX12HotPathState::FLAG_PRESENT_REPLACEMENT | DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))) {
			DX12_PROF_COUNT("FastForward");
			DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
			return;
		}
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12DrawHookFlow::ExecuteHook(commandList, runtimeState, draw, callbacks, flagsWord);
	}

	static void ExecuteHook(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		const DX12IaDrawInvocation &draw,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		UINT64 flagsWord = DX12HotPathState::HookWorkFlags)
	{
		DX12_PROF_STAGE_SCOPE(DrawHook);
		const bool needsModWork = (flagsWord & DX12HotPathState::FLAG_NEEDS_MOD_WORK) != 0;
		const bool huntEnabled = (flagsWord & DX12HotPathState::FLAG_HUNT_ENABLED) != 0;
		const bool frameCapturePendingOrActive =
			DX12FrameAnalysisState::CapturesDraws();
		const DX12CompiledDrawDecision *residentDrawDecision = nullptr;

		// DX11-style resident PSO rejection: when shader overrides are the only
		// draw-driven feature for this PSO, a state proven unable to match must
		// not enter the generic draw interpreter (counters, logging, IA keys, or
		// cache layers). Reload generation keeps the shortcut conservative across
		// hot reloads while still allowing global resident descriptor/IA features
		// to coexist with the fast reject.
		DX12IaReplacementExecutor::ExecutePendingPresentBeforeFastReject(
			commandList, runtimeState, callbacks, flagsWord);
		DX12_PROF_FRAME_DRAW();

		if (DX12IaReplacementDrawScope::IsExecuting()) {
			DX12_PROF_COUNT("FastForward");
			DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
			return;
		}

		// [Rendering] track_implicit_index_buffers: re-bind a previously set IB
		// when an indexed draw reuses it without an explicit IASetIndexBuffer.
		if (runtimeState && DX12HotPathState::trackImplicitIndexBuffers.load(std::memory_order_relaxed)) {
			if (draw.indexed && draw.indexCount > 0 &&
				runtimeState->ia.hasIndexBuffer && !runtimeState->ia.indexBufferExplicit) {
				runtimeState->resolvedDraw.boundDrawResult.valid = false;
				DX12InternalReplayScope replay;
				if (callbacks.setIndexBuffer)
					callbacks.setIndexBuffer(commandList, &runtimeState->ia.indexBuffer);
				else
					commandList->IASetIndexBuffer(&runtimeState->ia.indexBuffer);
			}
			runtimeState->ia.indexBufferExplicit = false;
		}
		if ((flagsWord & DX12HotPathState::FLAG_DUMP_USAGE) &&
			!DX12InternalReplayState::IsActive() && !draw.indirectIssuer) {
			DX12RecordDrawOrDispatchRuntimeUsage(commandList, runtimeState, false);
		}

		if (DX12HuntIsShowingOriginal() ||
			(!DX12RuntimeState::IsModsMasterEnabled() && !frameCapturePendingOrActive)) {
			if (huntEnabled && DX12HuntIsEnabled())
				RecordHuntDraw(commandList, draw);
			ExecuteHuntDrawAction(commandList, runtimeState, draw, callbacks, DX12HuntDrawAction::Original);
			return;
		}

		// A compiled NoopNeverMatches decision is a PSO-level proof that no
		// draw on this PSO can reach an override.  Keep that decision at the
		// SetPipelineState/draw boundary instead of paying the DX11-style
		// generic draw interpreter for every draw in the main scene.  Preserve
		// the two static-IA restore checks from HandleDrawOverrides before
		// forwarding: they are normally no-ops, but a PSO switch can require one
		// restore before this non-matching draw is recorded. Hunt/capture paths
		// retain their per-draw bookkeeping below.
		if (needsModWork) {
			DX12_PROF_COUNT("Rm.DrawNoopFastPathAttempts");
			if (huntEnabled) {
				DX12_PROF_COUNT("Rm.DrawNoopFastPathHuntBlocked");
			} else if (frameCapturePendingOrActive) {
				DX12_PROF_COUNT("Rm.DrawNoopFastPathCaptureBlocked");
			} else if (flagsWord & DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE) {
				DX12_PROF_COUNT("Rm.DrawNoopFastPathShaderDumpBlocked");
			} else if (!runtimeState) {
				DX12_PROF_COUNT("Rm.DrawNoopFastPathNoRuntime");
			} else if (!(flagsWord & DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS) &&
				(!draw.indexed || !DX12ModMayHaveIndependentIndexedDraw(draw.firstIndex, draw.indexCount))) {
				const bool activeShaderOverrides =
					(flagsWord & DX12HotPathState::FLAG_SHADER_OVERRIDES) != 0;
				const DX12CompiledDrawDecision *decision =
					DX12CommandListRuntime::EnsureDrawDecision(
						runtimeState, activeShaderOverrides);
				residentDrawDecision = decision;
				if (!decision) {
					DX12_PROF_COUNT("Rm.DrawNoopFastPathNoDecision");
				} else if (decision->kind == DX12CompiledDrawDecisionKind::NoopNeverMatches) {
					// The generic draw path performs this watchdog before matching.
					// For a PSO-proven Noop draw it is only needed immediately before
					// forwarding, avoiding a duplicate check on every non-noop draw.
					DX12IaReplacementExecutor::RestoreStaleStaticIaBindings(
						commandList, runtimeState, callbacks);
					if (runtimeState->staticTemplateIaApplied) {
						DX12IaReplacementExecutor::RestoreStaticTemplateIa(
							commandList, runtimeState, callbacks);
					}
					DX12_PROF_COUNT("Rm.DrawNoopFastPathForwarded");
					DX12_PROF_COUNT("FastForward");
					DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
					return;
				} else {
					DX12_PROF_COUNT("Rm.DrawNoopFastPathNonNoopDecision");
				}
			}
		}

		if (DX12HotPathState::skipBindings && huntEnabled && !needsModWork) {
			DX12_PROF_COUNT("FastForward");
			RecordHuntDraw(commandList, draw);
			const auto huntAction = GetHuntDrawAction(commandList, draw);
			if (huntAction != DX12HuntDrawAction::Normal) {
				ExecuteHuntDrawAction(commandList, runtimeState, draw, callbacks, huntAction);
				return;
			}
			DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
			return;
		}

		const bool shouldRecordBindingEvents =
			DX12HotPathState::NeedsBindingEventRecording(flagsWord) &&
			(runtimeState ?
				DX12CommandListRuntime::GetTrackingState(runtimeState).recordBindingEvents :
				DX12CommandListStateCapture::ShouldRecordBindingEvents());
		std::optional<DX12AnalysisOptions::Call> analysisCall;
		if ((flagsWord & DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE) && DX12FrameAnalysisState::IsCapturing())
			analysisCall.emplace();
		if (shouldRecordBindingEvents)
			RecordBindingDraw(commandList, draw);
		if (huntEnabled) {
			// Keep bindings active while Hunting suppresses or marks their draws.
			RecordHuntDraw(commandList, draw);
			const auto huntAction = GetHuntDrawAction(commandList, draw);
			if (huntAction != DX12HuntDrawAction::Normal) {
				if ((huntAction == DX12HuntDrawAction::Pink || huntAction == DX12HuntDrawAction::Zero) &&
					needsModWork) {
					DX12SimulateContext *state = runtimeState ? runtimeState :
						DX12CommandListRuntime::GetStatePtrFast(commandList);
					ID3D12PipelineState *gamePso = state ?
						(state->boundGamePipeline ? state->boundGamePipeline : state->pipelineState) : nullptr;
					const DX12HuntMarkingMode markMode = huntAction == DX12HuntDrawAction::Pink ?
						DX12HuntMarkingMode::Pink : DX12HuntMarkingMode::Zero;
					ID3D12PipelineState *markPso = DX12ModGetHuntMarkingPipeline(gamePso, markMode);
					if (!markPso)
						return;
					ID3D12PipelineState *restorePso = state ? state->BoundPipeline() : gamePso;
					DX12RetainRecordedPipelineObject(commandList, state, markPso);
					{
						DX12InternalReplayScope replay;
						commandList->SetPipelineState(markPso);
					}
					{
						DX12HuntActiveMarkingScope markingScope(markMode, markPso);
						DX12DrawHookFlow::Execute(
							commandList, draw, runtimeState, callbacks, residentDrawDecision, flagsWord);
					}
					if (restorePso) {
						DX12InternalReplayScope replay;
						commandList->SetPipelineState(restorePso);
					}
					return;
				}
				if (huntAction == DX12HuntDrawAction::Skip && needsModWork) {
					DX12HuntActiveMarkingScope skipScope(DX12HuntMarkingMode::Skip, nullptr);
					DX12DrawHookFlow::Execute(
						commandList, draw, runtimeState, callbacks, residentDrawDecision, flagsWord);
					return;
				}
				if (huntAction != DX12HuntDrawAction::Skip && analysisCall &&
					(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
					DX12FrameAnalysisClearBoundTargets(commandList, runtimeState, false);
				}
				ExecuteHuntDrawAction(commandList, runtimeState, draw, callbacks, huntAction);
				return;
			}
		}
		if (!needsModWork) {
			if (analysisCall &&
				(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
				DX12FrameAnalysisClearBoundTargets(commandList, runtimeState, false);
			}
			DX12_PROF_COUNT("FastForward");
			DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
			return;
		}

		DX12DrawHookFlow::Execute(
			commandList, draw, runtimeState, callbacks, residentDrawDecision, flagsWord);
	}

	static void Execute(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw,
		const DX12SimulateContext *runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		const DX12CompiledDrawDecision *residentDrawDecision = nullptr,
		UINT64 flagsWord = DX12HotPathState::HookWorkFlags)
	{
		if (runtimeState &&
		    (flagsWord & DX12HotPathState::FLAG_PRESENT_REPLACEMENT))
			DX12IaReplacementExecutor::ExecutePresent(commandList, *runtimeState, callbacks);
		const DX12CompiledDrawDecision *decision = nullptr;
		if (runtimeState) {
			const bool activeShaderOverrides =
				(flagsWord & DX12HotPathState::FLAG_SHADER_OVERRIDES) != 0;
			decision = residentDrawDecision;
			if (!decision) {
				if (runtimeState->drawDecision.resolved &&
					runtimeState->drawDecision.pipelineState == runtimeState->pipelineState &&
					runtimeState->drawDecision.reloadGeneration == DX12ModGetReloadGenerationFast() &&
					runtimeState->drawDecision.hasActiveShaderOverrides == activeShaderOverrides) {
					decision = &runtimeState->drawDecision;
				} else {
					decision = DX12CommandListRuntime::EnsureDrawDecision(
						const_cast<DX12SimulateContext *>(runtimeState), activeShaderOverrides);
				}
			}
		}
		const bool psoAllowsIndependentIndexedFastPath =
			!(flagsWord & (DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS |
				DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE)) &&
			(!decision || !decision->hasShaderOverrides ||
				(decision->directTextureChecksOnly &&
				 !decision->hasShaderOverrideSkip &&
				 !decision->indirectDraw &&
				 decision->directTargetPlan.requireIndexBuffer &&
				 !decision->directTargetPlan.requireAllIaBuffers &&
				 decision->directTargetPlan.requireVertexBufferMask == 0 &&
				 !decision->directTargetPlan.hasDescriptorTargets));
		bool matchedIndependentNoEffect = false;
		if (runtimeState && draw.indexed && psoAllowsIndependentIndexedFastPath &&
			DX12ModMayHaveIndependentIndexedDraw(draw.firstIndex, draw.indexCount)) {
			DX12ModIaReplacement *replacement = nullptr;
			if (DX12ModPrepareIndependentIndexedDraw(
					commandList, *runtimeState, draw.Parameters(), replacement, &matchedIndependentNoEffect)) {
				if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawApply) ||
					!replacement ||
					(!DX12IaReplacementExecutor::TryExecuteFixedIndexed(commandList, draw, *replacement, *runtimeState, callbacks) &&
					 !DX12IaReplacementExecutor::ApplyAndExecute(commandList, draw, {}, replacement, *runtimeState, callbacks))) {
					if ((flagsWord & DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE) &&
						DX12FrameAnalysisState::IsCapturing() &&
						(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
						DX12FrameAnalysisClearBoundTargets(
							commandList, const_cast<DX12SimulateContext *>(runtimeState), false);
					}
					DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
				}
				DX12ModReleaseIndependentDrawTransientRefs();
				return;
			}
		}
		if (runtimeState) {
			bool noNonIndependentIbMatch = false;
			if (matchedIndependentNoEffect && decision &&
				decision->kind == DX12CompiledDrawDecisionKind::NeedsIaHash &&
				decision->indexedDrawCandidates && !decision->staticReplacementReady &&
				!decision->hasShaderOverrideSkip && !decision->indirectDraw &&
				!DX12HotPathState::trackRegionHashes.load(std::memory_order_relaxed) &&
				draw.firstIndex == 0 &&
				runtimeState->ia.hasIndexBuffer && runtimeState->ia.indexBufferHashValid &&
				runtimeState->ia.indexBufferHashResolveGeneration == DX12GetIaHashResolveGeneration()) {
				const auto ibFormat = runtimeState->ia.indexBuffer.Format;
				const bool fullIbCovered =
					(ibFormat == DXGI_FORMAT_R16_UINT || ibFormat == DXGI_FORMAT_R32_UINT) &&
					UINT64(draw.indexCount) * DX12IaRegion::IndexFormatStride(ibFormat) ==
						runtimeState->ia.indexBuffer.SizeInBytes;
				const auto &snap = CommandExecutionRuntimeSnapshotTlsRef();
				if (fullIbCovered && snap && !snap->hasBufferDimensionRules) {
					const auto &cands = *decision->indexedDrawCandidates;
					noNonIndependentIbMatch = !std::binary_search(
						cands.begin(), cands.end(), runtimeState->ia.indexBufferHash);
				}
			}
			const bool skipOverrides = decision &&
				!(flagsWord & (DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE |
					DX12HotPathState::FLAG_HUNT_ENABLED |
					DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE |
					DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE |
					DX12HotPathState::FLAG_SHADER_DESCRIPTOR_TRACK |
					DX12HotPathState::FLAG_LIVE_READBACK |
					DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS)) &&
				!runtimeState->ia.indexBufferStaticReplaced &&
				!runtimeState->ia.vertexBufferStaticReplacedMask &&
				!runtimeState->staticTemplateIaApplied &&
				(decision->kind == DX12CompiledDrawDecisionKind::NoopNeverMatches ||
					(decision->kind == DX12CompiledDrawDecisionKind::NeedsIaHash &&
						decision->indexedDrawCandidates && !decision->staticReplacementReady &&
						((!draw.indexed && !runtimeState->ia.hasIndexBuffer) ||
							decision->indexedDrawCandidates->empty() || noNonIndependentIbMatch)));
			if (!skipOverrides &&
				DX12IaReplacementExecutor::HandleDrawOverrides(
					commandList, draw, *runtimeState, callbacks,
					decision, flagsWord))
				return;
		}
		if ((flagsWord & DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE) &&
			DX12FrameAnalysisState::IsCapturing() &&
			(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
			DX12FrameAnalysisClearBoundTargets(
				commandList, const_cast<DX12SimulateContext *>(runtimeState), false);
		}
		DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
	}

	static DX12HuntDrawAction GetHuntDrawAction(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw)
	{
		return DX12HuntGetDrawAction(
			commandList, draw.indexed,
			draw.indexed ? 0 : draw.vertexCount,
			draw.indexed ? draw.indexCount : 0,
			draw.indexed ? 0 : draw.firstVertex,
			draw.indexed ? draw.firstIndex : 0,
			draw.indexed ? draw.baseVertex : 0);
	}

	static void ExecuteHuntDrawAction(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		const DX12IaDrawInvocation &draw,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		DX12HuntDrawAction action)
	{
		if (action == DX12HuntDrawAction::Skip)
			return;
		DX12SimulateContext *state = runtimeState ? runtimeState :
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (action == DX12HuntDrawAction::Original) {
			ID3D12PipelineState *restorePso = nullptr;
			if (state && state->boundReplacement && state->boundGamePipeline) {
				restorePso = state->BoundPipeline();
				DX12InternalReplayScope replay;
				commandList->SetPipelineState(state->boundGamePipeline);
			}
			DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw, false);
			if (restorePso) {
				DX12InternalReplayScope replay;
				commandList->SetPipelineState(restorePso);
			}
			return;
		}
		if (action == DX12HuntDrawAction::Pink || action == DX12HuntDrawAction::Zero) {
			ID3D12PipelineState *gamePso = state ?
				(state->boundGamePipeline ? state->boundGamePipeline : state->pipelineState) : nullptr;
			ID3D12PipelineState *markPso = DX12ModGetHuntMarkingPipeline(
				gamePso, action == DX12HuntDrawAction::Pink ? DX12HuntMarkingMode::Pink : DX12HuntMarkingMode::Zero);
			if (!markPso)
				return; // Fallback to skip when a marking PSO cannot be derived (e.g. depth-only pass).
			ID3D12PipelineState *restorePso = state ? state->BoundPipeline() : gamePso;
			DX12RetainRecordedPipelineObject(commandList, state, markPso);
			{
				DX12InternalReplayScope replay;
				commandList->SetPipelineState(markPso);
			}
			DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw, false);
			if (restorePso) {
				DX12InternalReplayScope replay;
				commandList->SetPipelineState(restorePso);
			}
			return;
		}
		DX12IaReplacementDrawExecutor(commandList, callbacks).ExecuteOriginalDraw(draw);
	}

	static bool ShouldSkipHuntDraw(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw)
	{
		return DX12HuntShouldSkipDraw(
			commandList, draw.indexed,
			draw.indexed ? 0 : draw.vertexCount,
			draw.indexed ? draw.indexCount : 0,
			draw.indexed ? 0 : draw.firstVertex,
			draw.indexed ? draw.firstIndex : 0,
			draw.indexed ? draw.baseVertex : 0);
	}

	static void RecordHuntDraw(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw)
	{
		DX12HuntRecordDraw(
			commandList, draw.indexed,
			draw.indexed ? 0 : draw.vertexCount,
			draw.indexed ? draw.indexCount : 0,
			draw.indexed ? 0 : draw.firstVertex,
			draw.indexed ? draw.firstIndex : 0,
			draw.indexed ? draw.baseVertex : 0);
	}

	static void RecordBindingDraw(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw)
	{
		if (draw.indexed) {
			DX12BindingTracker::RecordDrawIndexedInstanced(
				commandList, draw.indexCount, draw.instanceCount,
				draw.firstIndex, draw.baseVertex, draw.firstInstance);
			return;
		}
		DX12BindingTracker::RecordDrawInstanced(
			commandList, draw.vertexCount, draw.instanceCount,
			draw.firstVertex, draw.firstInstance);
	}
};

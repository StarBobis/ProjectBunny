#pragma once

// IA replacement executors, buffer-view utils, redirect utils, PSO fast-reject.
// Split out of DX12Hooks.h; include that umbrella header from existing code.

#include "../DX12Core.h"
#include "../ModRuntime/DX12DerivedRootSignature.h"
#include "../ModRuntime/DX12DirectDrawSrv.h"
#include "Config/DX12CpuCommandLists.h"
#include "Runtime/DX12IndirectCommand.h"
#include "Runtime/DX12GpuTimeline.h"

#include "Nektra/NktHookLib.h"
#include "util_min.h"
#include "crc32c.h"
#include "IaBufferElementCount.h"

#include <d3dcompiler.h>

#include <climits>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <thread>

// Frame-boundary breadcrumb DX12MarkStage is declared in Core/Diag/DX12Diag.h
// (TIMING: real store; RELEASE: inline no-op).

bool DX12ModResolvePreSkinOutputResizeByGpuVaWithSummary(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa,
	const DX12BufferResourceSummary *preResolvedOwner,
	bool hasPreResolvedOwner,
	DX12PreSkinOutputResizeBinding *binding);

class DX12IaReplacementDrawScope
{
public:
	DX12IaReplacementDrawScope()
	{
		++Depth();
	}

	~DX12IaReplacementDrawScope()
	{
		--Depth();
	}

	static bool IsExecuting()
	{
		return Depth() > 0;
	}

	static int &Depth()
	{
		static thread_local int depth = 0;
		return depth;
	}
};

// Active hunting marking PSO scope (Pink / Zero) carried across mod overrides
// so ShaderOverride/TextureOverride mesh & draw replacements render with the
// marking PS just like DX11 (without binding ShaderFix augmented roots).
class DX12HuntActiveMarkingScope
{
public:
	DX12HuntActiveMarkingScope(DX12HuntMarkingMode mode, ID3D12PipelineState *pso)
		: prevActive(sActive), prevSkipping(sSkipping), prevMode(sMode), prevPso(sPso)
	{
		sActive = (pso != nullptr);
		sSkipping = (mode == DX12HuntMarkingMode::Skip && pso == nullptr);
		sMode = mode;
		sPso = pso;
	}

	~DX12HuntActiveMarkingScope()
	{
		sActive = prevActive;
		sSkipping = prevSkipping;
		sMode = prevMode;
		sPso = prevPso;
	}

	DX12HuntActiveMarkingScope(const DX12HuntActiveMarkingScope &) = delete;
	DX12HuntActiveMarkingScope &operator=(const DX12HuntActiveMarkingScope &) = delete;

	static bool Active() { return sActive; }
	static bool IsSkippingDraw() { return sSkipping; }
	static DX12HuntMarkingMode Mode() { return sMode; }
	static ID3D12PipelineState *Pipeline() { return sPso; }

private:
	inline static thread_local bool sActive = false;
	inline static thread_local bool sSkipping = false;
	inline static thread_local DX12HuntMarkingMode sMode = DX12HuntMarkingMode::Skip;
	inline static thread_local ID3D12PipelineState *sPso = nullptr;
	bool prevActive = false;
	bool prevSkipping = false;
	DX12HuntMarkingMode prevMode = DX12HuntMarkingMode::Skip;
	ID3D12PipelineState *prevPso = nullptr;
};


class DX12IaCommandSignatures
{
public:
	using DrawInstanced = void(STDMETHODCALLTYPE *)(
		ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
	using DrawIndexedInstanced = void(STDMETHODCALLTYPE *)(
		ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
	using Dispatch = void(STDMETHODCALLTYPE *)(
		ID3D12GraphicsCommandList*, UINT, UINT, UINT);
	using SetIndexBuffer = void(STDMETHODCALLTYPE *)(
		ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
	using SetVertexBuffers = void(STDMETHODCALLTYPE *)(
		ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
};

class DX12IaReplacementExecutorCallbacks
{
public:
	DX12IaCommandSignatures::DrawInstanced drawInstanced = nullptr;
	DX12IaCommandSignatures::DrawIndexedInstanced drawIndexedInstanced = nullptr;
	DX12IaCommandSignatures::Dispatch dispatch = nullptr;
	DX12IaCommandSignatures::SetIndexBuffer setIndexBuffer = nullptr;
	DX12IaCommandSignatures::SetVertexBuffers setVertexBuffers = nullptr;
	void (*recordReplacementDraw)(bool indexed) = nullptr;
	void (*recordReplacementDispatch)() = nullptr;
};


class DX12IaBufferViewUtils
{
public:
	static bool IsVertexBufferBound(const D3D12_VERTEX_BUFFER_VIEW &view)
	{
		return view.BufferLocation != 0 && view.SizeInBytes != 0;
	}
};

// The stencil reference is dynamic OM state, independent of the PSO. A
// temporary shared reference must also restore an asymmetric caller pair.
class DX12StencilReferenceScope
{
public:
	bool Bind(ID3D12GraphicsCommandList *list, const std::optional<std::array<UINT, 2>> &current, UINT reference)
	{
		if (!current)
			return false;
		original = *current;
		if (original[0] == reference && original[1] == reference)
			return true;
		if (original[0] != original[1] && FAILED(list->QueryInterface(IID_PPV_ARGS(&extended))))
			return false;
		commandList = list;
		list->OMSetStencilRef(reference);
		return true;
	}

	~DX12StencilReferenceScope()
	{
		if (extended)
			extended->OMSetFrontAndBackStencilRef(original[0], original[1]);
		else if (commandList)
			commandList->OMSetStencilRef(original[0]);
	}

private:
	ID3D12GraphicsCommandList *commandList = nullptr;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList8> extended;
	std::array<UINT, 2> original{};
};

void DX12ZeroStreamOutputCounter(ID3D12GraphicsCommandList *list, ID3D12Resource *counter);

struct DX12RootDescriptorRestore
{
	UINT rootParameterIndex = 0;
	D3D12_GPU_VIRTUAL_ADDRESS originalGpuVa = 0;
	bool isUav = false;
};

class DX12CallerPipelineScope
{
public:
	DX12CallerPipelineScope(ID3D12GraphicsCommandList *list, const DX12ModIaReplacement::DrawCall &draw,
		D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED,
		const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> *activeSrvPatches = nullptr,
		bool deferAuxSrvToLegacy = false)
		: DX12CallerPipelineScope(list, draw.callerPipeline.Get(), &draw, topology, activeSrvPatches, deferAuxSrvToLegacy)
	{
	}

	DX12CallerPipelineScope(ID3D12GraphicsCommandList *list, ID3D12PipelineState *pipeline,
		const DX12ModIaReplacement::DrawCall *draw = nullptr, D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED,
		const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> *activeSrvPatches = nullptr,
		bool deferAuxSrvToLegacy = false)
		: commandList(list)
	{
		const D3D12_PRIMITIVE_TOPOLOGY effectiveTopology =
			topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ? topology :
			(draw ? draw->callerTopology : D3D_PRIMITIVE_TOPOLOGY_UNDEFINED);
		const bool hasAugmentedRoot = draw && draw->callerRootSignature != nullptr;
		const bool hasDynamicState = hasAugmentedRoot || effectiveTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ||
			(draw && (draw->scissorEnable.has_value() || draw->unbindRenderTargets ||
			draw->viewportOverride.has_value() || !draw->graphicsRootCbvPatches.empty() ||
			(draw->outputOverride && draw->outputOverride->Any()) ||
			(draw->streamOutputOverride && draw->streamOutputOverride->Any())));
		if (!pipeline && !hasDynamicState)
			return;
		auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
		if (!state)
			return;
		if (pipeline && !state->GamePipeline())
			return;
		DX12InternalReplayScope replay;
		const bool huntMarking = DX12HuntActiveMarkingScope::Active();
		if (hasAugmentedRoot && !huntMarking) {
			std::vector<DX12AugmentedTableSrvPatch> tableSrvPatches;
			if (activeSrvPatches && !activeSrvPatches->empty()) {
				tableSrvPatches.reserve(activeSrvPatches->size());
				for (const auto &p : *activeSrvPatches) {
					if (p.compute || p.binding.rootDescriptor)
						continue;
					if (!p.replacementCpu.ptr && !p.textureView)
						continue;
					DX12AugmentedTableSrvPatch entry{};
					entry.rootParameterIndex = p.binding.rootParameterIndex;
					entry.descriptorOffset = p.binding.descriptorOffset;
					entry.cpuHandle = p.replacementCpu;
					entry.textureView = p.textureView;
					tableSrvPatches.push_back(std::move(entry));
				}
			}
			augmentedRoot.emplace();
			if (!augmentedRoot->Bind(list, *state, draw->callerRootSignature.Get(),
					draw->iniParamsRootParam, draw->iniParamsIsBuffer, false,
					draw->callerIniParams.empty() ? nullptr : draw->callerIniParams.data(),
					draw->iniParamsTableSlot, draw->hasSamplerTableOverride,
					draw->samplerOverrideMode, draw->sampler0IsComparison,
					tableSrvPatches.empty() ? nullptr : &tableSrvPatches,
					draw->iniParamsIsRootCbv,
					draw->auxSrvRootParam,
					draw->callerAuxSrvViews.empty() ? nullptr : &draw->callerAuxSrvViews,
					deferAuxSrvToLegacy)) {
				augmentedRoot.reset();
				return;
			}
		}
		if (pipeline) {
			if (draw && draw->stencilRef && !stencil.Bind(list, state->stencilRefs, *draw->stencilRef)) {
				augmentedRoot.reset();
				return;
			}
			ID3D12PipelineState *effectivePipeline = pipeline;
			if (huntMarking) {
				ID3D12PipelineState *derived = DX12ModGetHuntMarkingPipeline(pipeline, DX12HuntActiveMarkingScope::Mode());
				effectivePipeline = derived ? derived : DX12HuntActiveMarkingScope::Pipeline();
				original = DX12HuntActiveMarkingScope::Pipeline();
			} else {
				original = state->BoundPipeline();
			}
			if (effectivePipeline && effectivePipeline != original) {
				list->SetPipelineState(effectivePipeline);
				DX12RetainRecordedPipelineObject(list, state, effectivePipeline);
			} else {
				original = nullptr;
			}
			if (draw && draw->blendFactorMask) {
				originalFactor = state->blendFactor;
				auto factor = *originalFactor;
				for (unsigned i = 0; i < factor.size(); ++i) {
					if (draw->blendFactorMask & (1u << i))
						factor[i] = draw->blendFactor[i];
				}
				list->OMSetBlendFactor(factor.data());
			}
		}
		if (effectiveTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED && effectiveTopology != state->ia.primitiveTopology) {
			originalTopology = state->ia.primitiveTopology;
			list->IASetPrimitiveTopology(effectiveTopology);
		}
		if (draw && draw->viewportOverride.has_value()) {
			originalViewportCount = state->viewportCount;
			if (originalViewportCount > 0) {
				const UINT copyCount = (std::min)(originalViewportCount, static_cast<UINT>(originalViewports.size()));
				std::copy_n(state->viewports, copyCount, originalViewports.begin());
				originalViewportCount = copyCount;
			}
			list->RSSetViewports(1, &*draw->viewportOverride);
			restoreViewports = true;
		}
		if (draw && !draw->graphicsRootCbvPatches.empty()) {
			for (const auto &patch : draw->graphicsRootCbvPatches) {
				if (patch.retainedResource)
					DX12RetainRecordedPipelineObject(list, state, patch.retainedResource.Get());
				if (patch.isUav)
					list->SetGraphicsRootUnorderedAccessView(patch.rootParameterIndex, patch.gpuVa);
				else
					list->SetGraphicsRootConstantBufferView(patch.rootParameterIndex, patch.gpuVa);
				if (patch.originalGpuVa)
					restoreRootCbvs.push_back({ patch.rootParameterIndex, patch.originalGpuVa, patch.isUav });
			}
		}
		if (draw && draw->scissorEnable.has_value()) {
			originalScissorCount = state->scissorRectCount;
			if (originalScissorCount > 0) {
				const UINT copyCount = (std::min)(originalScissorCount, static_cast<UINT>(originalScissors.size()));
				std::copy_n(state->scissorRects, copyCount, originalScissors.begin());
				originalScissorCount = copyCount;
			}
			if (!*draw->scissorEnable) {
				std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> wide{};
				const UINT count = (std::max)(1u, originalScissorCount);
				for (UINT i = 0; i < count; ++i)
					wide[i] = { 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
				list->RSSetScissorRects(count, wide.data());
				restoreScissors = !DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed);
			} else if (originalScissorCount > 0) {
				list->RSSetScissorRects(originalScissorCount, originalScissors.data());
				if (DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed)) {
					restoreScissors = true;
					restoreWideScissors = true;
				}
			}
		}
		if (draw && (draw->unbindRenderTargets || (draw->outputOverride && draw->outputOverride->Any()))) {
			const UINT64 generation = gDX12CallerOutputGeneration.load(std::memory_order_acquire);
			const DX12OutputViews *callerViews = generation ? state->callerOutputs.RestorableViews(generation) : nullptr;
			DX12OutputViews fallbackViews{};
			if (!callerViews && !state->inRenderPass && (state->omColorTargetCount > 0 || state->hasDepthStencilBound)) {
				fallbackViews.colorCount = (std::min<UINT>)(state->omColorTargetCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
				for (UINT i = 0; i < fallbackViews.colorCount; ++i)
					fallbackViews.colors[i] = state->omRtvs[i];
				if (state->hasDepthStencilBound)
					fallbackViews.depth = state->omDsv;
			}
			DX12OutputViews merged = callerViews ? *callerViews : fallbackViews;
			if (draw->unbindRenderTargets) {
				merged.colorCount = 0;
				merged.colors = {};
				merged.depth = {};
			}
			if (draw->outputOverride && draw->outputOverride->Any()) {
				const auto &ov = *draw->outputOverride;
				for (const auto &heap : ov.retainedHeaps)
					if (heap)
						DX12RetainRecordedPipelineObject(list, state, heap.Get());
				for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
					if (!(ov.rtMask & (1u << slot)))
						continue;
					merged.colors[slot] = ov.rts[slot];
					if (ov.rts[slot].ptr && slot + 1 > merged.colorCount)
						merged.colorCount = slot + 1;
					if (ov.rtResources[slot]) {
						DX12RetainRecordedPipelineObject(list, state, ov.rtResources[slot].Get());
						if (ov.rtRestoreStates[slot] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
							D3D12_RESOURCE_BARRIER b{};
							b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
							b.Transition = { ov.rtResources[slot].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
								ov.rtRestoreStates[slot], D3D12_RESOURCE_STATE_RENDER_TARGET };
							enterBarriers.push_back(b);
							std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
							exitBarriers.push_back(b);
						}
					}
				}
				while (merged.colorCount > 0 && !merged.colors[merged.colorCount - 1].ptr)
					--merged.colorCount;
				// D3D12 requires every handle in [0, colorCount) to be non-null; drop trailing if an interior slot became null.
				for (UINT slot = 0; slot < merged.colorCount; ++slot) {
					if (!merged.colors[slot].ptr) {
						merged.colorCount = slot;
						break;
					}
				}
				if (ov.hasDepth) {
					merged.depth = ov.dsv;
					if (ov.dsvResource) {
						DX12RetainRecordedPipelineObject(list, state, ov.dsvResource.Get());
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
			}
			if (!enterBarriers.empty()) {
				list->ResourceBarrier(static_cast<UINT>(enterBarriers.size()), enterBarriers.data());
				enterBarriers.clear();
			}
			if (callerViews) {
				outputScope.emplace(list, state->callerOutputs, generation, merged);
			} else {
				merged.Bind(list);
				if (!state->inRenderPass)
					restoreFallbackOutputs = fallbackViews;
			}
		}
		if (draw && draw->streamOutputOverride && draw->streamOutputOverride->Any()) {
			const auto &ov = *draw->streamOutputOverride;
			std::copy_n(state->streamOutputViews, D3D12_SO_BUFFER_SLOT_COUNT, originalSoViews.begin());
			auto mergedSo = originalSoViews;
			for (UINT slot = 0; slot < D3D12_SO_BUFFER_SLOT_COUNT; ++slot) {
				if (!(ov.slotMask & (1u << slot)))
					continue;
				mergedSo[slot] = ov.views[slot];
				if (ov.resources[slot]) {
					DX12RetainRecordedPipelineObject(list, state, ov.resources[slot].Get());
					if (ov.restoreStates[slot] != D3D12_RESOURCE_STATE_STREAM_OUT) {
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { ov.resources[slot].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
							ov.restoreStates[slot], D3D12_RESOURCE_STATE_STREAM_OUT };
						enterBarriers.push_back(b);
						std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
						exitBarriers.push_back(b);
					}
				}
				if (ov.counterResources[slot]) {
					DX12RetainRecordedPipelineObject(list, state, ov.counterResources[slot].Get());
					if (!state->inRenderPass)
						DX12ZeroStreamOutputCounter(list, ov.counterResources[slot].Get());
				}
				if (ov.views[slot].BufferLocation && ov.views[slot].BufferFilledSizeLocation)
					state->soFilledSizeByBufferVa[ov.views[slot].BufferLocation] = ov.views[slot].BufferFilledSizeLocation;
			}
			if (!enterBarriers.empty()) {
				list->ResourceBarrier(static_cast<UINT>(enterBarriers.size()), enterBarriers.data());
				enterBarriers.clear();
			}
			list->SOSetTargets(0, D3D12_SO_BUFFER_SLOT_COUNT, mergedSo.data());
			restoreStreamOutput = true;
		}
		active = true;
	}

	~DX12CallerPipelineScope()
	{
		if (!active)
			return;
		DX12InternalReplayScope replay;
		if (restoreStreamOutput)
			commandList->SOSetTargets(0, D3D12_SO_BUFFER_SLOT_COUNT, originalSoViews.data());
		if (outputScope)
			outputScope.reset();
		else if (restoreFallbackOutputs)
			restoreFallbackOutputs->Bind(commandList);
		if (!exitBarriers.empty())
			commandList->ResourceBarrier(static_cast<UINT>(exitBarriers.size()), exitBarriers.data());
		for (const auto &r : restoreRootCbvs) {
			if (r.isUav)
				commandList->SetGraphicsRootUnorderedAccessView(r.rootParameterIndex, r.originalGpuVa);
			else
				commandList->SetGraphicsRootConstantBufferView(r.rootParameterIndex, r.originalGpuVa);
		}
		if (restoreViewports && originalViewportCount > 0)
			commandList->RSSetViewports(originalViewportCount, originalViewports.data());
		if (restoreScissors && originalScissorCount > 0) {
			if (restoreWideScissors) {
				std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> wide{};
				for (UINT i = 0; i < originalScissorCount; ++i)
					wide[i] = { 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
				commandList->RSSetScissorRects(originalScissorCount, wide.data());
			} else {
				commandList->RSSetScissorRects(originalScissorCount, originalScissors.data());
			}
		}
		if (originalFactor)
			commandList->OMSetBlendFactor(originalFactor->data());
		if (originalTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)
			commandList->IASetPrimitiveTopology(originalTopology);
		if (original)
			commandList->SetPipelineState(original);
		augmentedRoot.reset();
	}
	explicit operator bool() const { return active; }

	bool BindDeferredAuxSrvsFallback(const DX12ModIaReplacement::DrawCall &draw)
	{
		if (draw.auxSrvRootParam == UINT_MAX || draw.callerAuxSrvViews.empty())
			return true;
		if (!active || !augmentedRoot || !commandList)
			return false;
		auto *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (!state)
			return false;
		DX12InternalReplayScope replay;
		augmentedRoot.reset();
		augmentedRoot.emplace();
		if (!augmentedRoot->Bind(commandList, *state, draw.callerRootSignature.Get(),
				draw.iniParamsRootParam, draw.iniParamsIsBuffer, false,
				draw.callerIniParams.empty() ? nullptr : draw.callerIniParams.data(),
				draw.iniParamsTableSlot, draw.hasSamplerTableOverride,
				draw.samplerOverrideMode, draw.sampler0IsComparison,
				nullptr, draw.iniParamsIsRootCbv,
				draw.auxSrvRootParam, &draw.callerAuxSrvViews, false)) {
			augmentedRoot.reset();
			return false;
		}
		for (const auto &patch : draw.graphicsRootCbvPatches) {
			if (patch.isUav)
				commandList->SetGraphicsRootUnorderedAccessView(patch.rootParameterIndex, patch.gpuVa);
			else
				commandList->SetGraphicsRootConstantBufferView(patch.rootParameterIndex, patch.gpuVa);
		}
		return true;
	}

private:
	ID3D12GraphicsCommandList *commandList;
	bool active = false;
	std::optional<DX12AugmentedRootBindScope> augmentedRoot;
	ID3D12PipelineState *original = nullptr;
	D3D12_PRIMITIVE_TOPOLOGY originalTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	std::optional<std::array<float, 4>> originalFactor;
	DX12StencilReferenceScope stencil;
	UINT originalScissorCount = 0;
	std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> originalScissors{};
	bool restoreScissors = false;
	bool restoreWideScissors = false;
	UINT originalViewportCount = 0;
	std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> originalViewports{};
	bool restoreViewports = false;
	std::vector<DX12RootDescriptorRestore> restoreRootCbvs;
	std::optional<DX12CallerOutputScope> outputScope;
	std::optional<DX12OutputViews> restoreFallbackOutputs;
	std::array<D3D12_STREAM_OUTPUT_BUFFER_VIEW, D3D12_SO_BUFFER_SLOT_COUNT> originalSoViews{};
	bool restoreStreamOutput = false;
	std::vector<D3D12_RESOURCE_BARRIER> enterBarriers;
	std::vector<D3D12_RESOURCE_BARRIER> exitBarriers;
};

class DX12IaReplacementDrawExecutor
{
public:
	ID3D12GraphicsCommandList *commandList = nullptr;
	const DX12IaReplacementExecutorCallbacks *callbacks = nullptr;

	DX12IaReplacementDrawExecutor() = default;

	DX12IaReplacementDrawExecutor(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaReplacementExecutorCallbacks &callbacks)
		: commandList(commandList),
		  callbacks(&callbacks)
	{
	}

	void ExecuteOriginalDraw(const DX12IaDrawInvocation &draw, bool useShaderFixRoot = true) const
	{
		if (!commandList || !callbacks)
			return;
		// A deferred draw-SRV restore may still have a patched mirror heap
		// bound on this list; the original draw must observe the game's own
		// bindings. No-op probe when nothing is pending (and after a
		// successful ApplyPending, which supersedes or borrows the entry).
		DX12ModFlushDrawSrvReplacement(commandList);
		if (DX12HuntActiveMarkingScope::IsSkippingDraw())
			return;
		DX12ShaderFixRootOrFallbackScope shaderFixRoot;
		if (auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList)) {
			++st->depthWriteVersion;
			if (!shaderFixRoot.BindForBoundReplacement(commandList, st, false, useShaderFixRoot))
				return;
		}

		if (draw.indirectIssuer && *draw.indirectIssuer) {
			(*draw.indirectIssuer)();
			return;
		}

		if (draw.indexed) {
			if (callbacks->drawIndexedInstanced) {
				callbacks->drawIndexedInstanced(commandList, draw.indexCount, draw.instanceCount,
					draw.firstIndex, draw.baseVertex, draw.firstInstance);
			}
			return;
		}

		if (callbacks->drawInstanced) {
			callbacks->drawInstanced(commandList, draw.vertexCount, draw.instanceCount,
				draw.firstVertex, draw.firstInstance);
		}
	}

	// DX12 buffer views already exclude the byte offset encoded in BufferLocation.
	static UINT VertexCount(const D3D12_VERTEX_BUFFER_VIEW *view)
	{
		return view && view->BufferLocation ? migoto::BufferElementCount(view->SizeInBytes, 0, view->StrideInBytes) : 0;
	}

	static UINT IndexCount(const D3D12_INDEX_BUFFER_VIEW *view)
	{
		return view && view->BufferLocation ? migoto::IndexCount(view->SizeInBytes, 0, view->Format) : 0;
	}

	static void ApplyUavIaBarriers(
		ID3D12GraphicsCommandList *commandList,
		const std::vector<DX12ModIaReplacement::UavIaBarrier> &barriers,
		bool toIa)
	{
		if (!commandList || barriers.empty())
			return;
		if (const auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList); st && st->inRenderPass)
			return;
		std::vector<D3D12_RESOURCE_BARRIER> transitions;
		transitions.reserve(barriers.size() * 2);
		for (const auto &entry : barriers) {
			if (!entry.resource)
				continue;
			if (!toIa && entry.iaState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
				D3D12_RESOURCE_BARRIER uav{};
				uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
				uav.UAV.pResource = entry.resource.Get();
				transitions.push_back(uav);
			}
			if (entry.restingState == entry.iaState)
				continue;
			D3D12_RESOURCE_BARRIER b = {};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = entry.resource.Get();
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = toIa ? entry.restingState : entry.iaState;
			b.Transition.StateAfter = toIa ? entry.iaState : entry.restingState;
			transitions.push_back(b);
		}
		if (!transitions.empty())
			commandList->ResourceBarrier(static_cast<UINT>(transitions.size()), transitions.data());
	}

	static void ApplyIaOverrideViews(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaReplacementExecutorCallbacks *callbacks,
		const DX12ModIaReplacement::IaOverrideState &state)
	{
		if (!commandList || !callbacks)
			return;
		ApplyUavIaBarriers(commandList, state.uavIaBarriers, true);
		if (state.hasIndexBuffer && callbacks->setIndexBuffer) {
			const D3D12_INDEX_BUFFER_VIEW *ibPtr = state.indexBuffer.BufferLocation ? &state.indexBuffer : nullptr;
			DX12CommandListRuntime::RememberIndexBuffer(commandList, ibPtr);
			callbacks->setIndexBuffer(commandList, ibPtr);
		}
		if ((!state.vertexBuffers.empty() || state.nullVertexBufferMask != 0) && callbacks->setVertexBuffers) {
			const UINT count = static_cast<UINT>(state.vertexBuffers.size());
			UINT runStart = 0;
			while (runStart < count) {
				while (runStart < count &&
				       !DX12IaBufferViewUtils::IsVertexBufferBound(state.vertexBuffers[runStart]))
					++runStart;
				if (runStart >= count)
					break;
				UINT runEnd = runStart + 1;
				while (runEnd < count &&
				       DX12IaBufferViewUtils::IsVertexBufferBound(state.vertexBuffers[runEnd]))
					++runEnd;
				const UINT slot = state.vertexBufferStartSlot + runStart;
				const UINT runCount = runEnd - runStart;
				const D3D12_VERTEX_BUFFER_VIEW *views = state.vertexBuffers.data() + runStart;
				DX12CommandListRuntime::RememberVertexBuffers(commandList, slot, runCount, views);
				callbacks->setVertexBuffers(commandList, slot, runCount, views);
				runStart = runEnd;
			}
			for (uint32_t mask = state.nullVertexBufferMask; mask; mask &= mask - 1) {
				const UINT slot = static_cast<UINT>(std::countr_zero(mask));
				const D3D12_VERTEX_BUFFER_VIEW emptyView{};
				DX12CommandListRuntime::RememberVertexBuffers(commandList, slot, 1, &emptyView);
				callbacks->setVertexBuffers(commandList, slot, 1, &emptyView);
			}
		}
	}

	static void RestoreIaOverrideViews(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaReplacementExecutorCallbacks *callbacks,
		const DX12ModIaReplacement::IaOverrideState &state,
		const DX12ActiveIaState &originalState)
	{
		if (!commandList || !callbacks)
			return;
		if (state.hasIndexBuffer && callbacks->setIndexBuffer) {
			DX12CommandListRuntime::RememberIndexBuffer(commandList,
				originalState.hasIndexBuffer ? &originalState.indexBuffer : nullptr);
			callbacks->setIndexBuffer(commandList,
				originalState.hasIndexBuffer ? &originalState.indexBuffer : nullptr);
		}
		if ((!state.vertexBuffers.empty() || state.nullVertexBufferMask != 0) && callbacks->setVertexBuffers) {
			D3D12_VERTEX_BUFFER_VIEW restore[32] = {};
			const UINT start = state.vertexBufferStartSlot;
			const UINT maxCount = start < ARRAYSIZE(restore) ? (ARRAYSIZE(restore) - start) : 0u;
			const UINT count = (std::min)(static_cast<UINT>(state.vertexBuffers.size()), maxCount);
			if (count > 0) {
				for (UINT i = 0; i < count; ++i)
					restore[i] = originalState.hasVertexBuffer[start + i] ?
						originalState.vertexBuffers[start + i] : D3D12_VERTEX_BUFFER_VIEW();
				DX12CommandListRuntime::RememberVertexBuffers(commandList, start, count, restore);
				callbacks->setVertexBuffers(commandList, start, count, restore);
			}
			for (uint32_t mask = state.nullVertexBufferMask; mask; mask &= mask - 1) {
				const UINT slot = static_cast<UINT>(std::countr_zero(mask));
				if (slot >= ARRAYSIZE(originalState.vertexBuffers))
					continue;
				if (count > 0 && slot >= start && slot < start + count)
					continue;
				const D3D12_VERTEX_BUFFER_VIEW origView = originalState.hasVertexBuffer[slot] ?
					originalState.vertexBuffers[slot] : D3D12_VERTEX_BUFFER_VIEW();
				DX12CommandListRuntime::RememberVertexBuffers(commandList, slot, 1, &origView);
				callbacks->setVertexBuffers(commandList, slot, 1, &origView);
			}
		}
		ApplyUavIaBarriers(commandList, state.uavIaBarriers, false);
	}

	UINT AutomaticDrawCount(bool indexed, const DX12ModIaReplacement &replacement,
		const DX12ActiveIaState &activeIa,
		const DX12ModIaReplacement::IaOverrideState *iaOverride = nullptr) const
	{
		if (indexed) {
			const D3D12_INDEX_BUFFER_VIEW *view = activeIa.hasIndexBuffer ? &activeIa.indexBuffer : nullptr;
			if (iaOverride) {
				if (iaOverride->hasIndexBuffer && callbacks->setIndexBuffer)
					view = &iaOverride->indexBuffer;
			} else if (replacement.hasIndexBuffer && callbacks->setIndexBuffer) {
				view = &replacement.indexBuffer;
			}
			return IndexCount(view);
		}
		const D3D12_VERTEX_BUFFER_VIEW *view = activeIa.hasVertexBuffer[0] ? &activeIa.vertexBuffers[0] : nullptr;
		if (iaOverride) {
			if (iaOverride->vertexBufferStartSlot == 0 && !iaOverride->vertexBuffers.empty() &&
				callbacks->setVertexBuffers && DX12IaBufferViewUtils::IsVertexBufferBound(iaOverride->vertexBuffers.front()))
				view = &iaOverride->vertexBuffers.front();
		} else if (replacement.vertexBufferStartSlot == 0 && !replacement.vertexBuffers.empty() &&
			callbacks->setVertexBuffers && DX12IaBufferViewUtils::IsVertexBufferBound(replacement.vertexBuffers.front())) {
			view = &replacement.vertexBuffers.front();
		}
		return VertexCount(view);
	}

	bool ExecuteGameDraw(const DX12ModIaReplacement::GameShaderDraw &draw, DX12SimulateContext &state, UINT64 observedSlots) const
	{
		const auto &ia = state.ia;
		UINT count = draw.count;
		if (draw.indexed) {
			if (!callbacks->drawIndexedInstanced)
				return false;
			if (draw.indexResource && (!(observedSlots & DX12ActiveIaState::IndexPropertyBit) || !callbacks->setIndexBuffer))
				return false;
			if (!draw.indexResource && !ia.hasIndexBuffer)
				return false;
			const auto &ib = draw.indexResource ? draw.indexView : ia.indexBuffer;
			const UINT available = IndexCount(&ib);
			if (draw.autoCount) {
				if (!(observedSlots & DX12ActiveIaState::IndexPropertyBit))
					return false;
				count = available;
			}
			if (!count || draw.start > available || count > available - draw.start)
				return false;
		} else if (!callbacks->drawInstanced) {
			return false;
		} else if (draw.autoCount) {
			if (!(observedSlots & 1))
				return false;
			const auto *view = ia.hasVertexBuffer[0] ? &ia.vertexBuffers[0] : nullptr;
			const auto local = std::ranges::find(draw.vertexBuffers, 0u, &DX12ModIaReplacement::GameVertexBinding::slot);
			if (local != draw.vertexBuffers.end())
				view = &local->view;
			count = VertexCount(view);
			if (!count)
				return false;
		}
		// Validate the entire set before touching a slot, including slots currently known empty.
		for (const auto &binding : draw.vertexBuffers)
			if (!callbacks->setVertexBuffers || !(observedSlots & (UINT64{1} << binding.slot)))
				return false;
		for (const auto &binding : draw.vertexBuffers) {
			if (binding.resource)
				DX12RetainRecordedPipelineObject(commandList, &state, binding.resource.Get());
			callbacks->setVertexBuffers(commandList, binding.slot, 1, binding.resource ? &binding.view : nullptr);
		}
		if (draw.indexed) {
			if (draw.indexResource) {
				DX12RetainRecordedPipelineObject(commandList, &state, draw.indexResource.Get());
				callbacks->setIndexBuffer(commandList, &draw.indexView);
			}
			callbacks->drawIndexedInstanced(commandList, count, draw.instanceCount, draw.start, draw.baseVertex, draw.firstInstance);
			if (draw.indexResource)
				callbacks->setIndexBuffer(commandList, ia.hasIndexBuffer ? &ia.indexBuffer : nullptr);
		} else {
			callbacks->drawInstanced(commandList, count, draw.instanceCount, draw.start, draw.firstInstance);
		}
		// Native callbacks leave the tracked effective views intact, including an outer override.
		for (const auto &binding : draw.vertexBuffers)
			callbacks->setVertexBuffers(commandList, binding.slot, 1, ia.hasVertexBuffer[binding.slot] ? &ia.vertexBuffers[binding.slot] : nullptr);
		return true;
	}

	void ExecuteGameShaders(DX12ModIaReplacement &replacement) const
	{
		ExecuteGameShaders(replacement, [](size_t) {});
	}

	template<class BeforeShader>
	void ExecuteGameShaders(DX12ModIaReplacement &replacement, const BeforeShader &beforeShader) const
	{
		if (DX12HuntActiveMarkingScope::IsSkippingDraw()) {
			replacement.gameShaders.clear();
			return;
		}
		auto *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
		if (!state) {
			replacement.gameShaders.clear();
			return;
		}
		const auto &ia = state->ia;
		const auto epoch = DX12HotPathState::iaPropertyEpoch.load(std::memory_order_relaxed);
		const UINT64 observedSlots = (epoch & 1) && ia.propertyEpoch == epoch ? ia.observedPropertySlots : 0;
		const DX12IaReplacementDrawScope replacementDrawScope;
		for (const auto &shader : replacement.gameShaders) {
			beforeShader(shader.precedingDraws);
			if (!shader.draws.empty() && shader.draws.front().callerRootSignature)
				DX12ModFlushDrawSrvReplacement(commandList);
			const DX12CallerPipelineScope pipeline(commandList, shader.draws.front(), shader.topology);
			if (!pipeline)
				continue;
			bool issued = false;
			for (const auto &draw : shader.draws)
				issued |= ExecuteGameDraw(draw, *state, observedSlots);
			if (issued && !shader.presets.empty())
				DX12RecordGameShaderPresets(commandList, shader.presets);
		}
		replacement.gameShaders.clear();
	}

	void ExecuteDispatches(const DX12ModIaReplacement &replacement) const
	{
		const DX12IaReplacementDrawScope replacementDrawScope;
		for (const auto &dispatch : replacement.dispatches) {
			if (dispatch.indirect) {
				const auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList);
				ID3D12PipelineState *activePso = st ? st->GamePipeline() : nullptr;
				DX12PsoShaderInfo psoInfo{};
				if (activePso && (!DX12GetPipelineStateShaderInfo(activePso, &psoInfo) || !psoInfo.hasCS))
					continue;
				if (callbacks->recordReplacementDispatch)
					callbacks->recordReplacementDispatch();
				dispatch.indirect->Execute(commandList);
				continue;
			}
			if (!dispatch.groupsX || !dispatch.groupsY || !dispatch.groupsZ || !callbacks->dispatch)
				continue;
			if (callbacks->recordReplacementDispatch)
				callbacks->recordReplacementDispatch();
			callbacks->dispatch(commandList, dispatch.groupsX, dispatch.groupsY, dispatch.groupsZ);
		}
	}

	void ExecuteDynamicDraws(DX12ModIaReplacement &replacement, const DX12ActiveIaState &activeIa,
		const DX12IaDrawInvocation &originalDraw, bool orderedSrvPatches) const
	{
		size_t next = 0;
		const auto through = [&](size_t end) {
			if (next < end)
				ExecuteReplacementDraws(replacement, activeIa, &originalDraw, orderedSrvPatches, false, next, end);
			next = end;
		};
		if (!replacement.gameShaders.empty())
			ExecuteGameShaders(replacement, through);
		through(replacement.draws.size());
		replacement.draws.clear();
	}

	static bool SameOutputOverride(
		const DX12ModIaReplacement::OutputOverrideState *a,
		const DX12ModIaReplacement::OutputOverrideState *b)
	{
		if (a == b)
			return true;
		if (!a || !b)
			return false;
		if (a->rtMask != b->rtMask || a->hasDepth != b->hasDepth)
			return false;
		for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
			if (!(a->rtMask & (1u << slot)))
				continue;
			if (a->rts[slot].ptr != b->rts[slot].ptr ||
				a->rtResources[slot].Get() != b->rtResources[slot].Get() ||
				a->rtFormats[slot] != b->rtFormats[slot] ||
				a->rtRestoreStates[slot] != b->rtRestoreStates[slot])
				return false;
		}
		if (a->hasDepth) {
			if (a->dsv.ptr != b->dsv.ptr ||
				a->dsvResource.Get() != b->dsvResource.Get() ||
				a->dsvFormat != b->dsvFormat ||
				a->dsvRestoreState != b->dsvRestoreState)
				return false;
		}
		if (a->retainedHeaps.size() != b->retainedHeaps.size())
			return false;
		for (size_t i = 0; i < a->retainedHeaps.size(); ++i) {
			if (a->retainedHeaps[i].Get() != b->retainedHeaps[i].Get())
				return false;
		}
		return true;
	}

	static bool SameOffscreenRtTarget(
		const DX12ModIaReplacement::OutputOverrideState &a,
		const DX12ModIaReplacement::OutputOverrideState &b)
	{
		if (a.rtMask != b.rtMask || !a.rtMask)
			return false;
		for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
			if (!(a.rtMask & (1u << slot)))
				continue;
			if (a.rts[slot].ptr != b.rts[slot].ptr ||
				a.rtResources[slot].Get() != b.rtResources[slot].Get())
				return false;
		}
		return true;
	}

	static bool HasAllActiveRtResources(const DX12ModIaReplacement::OutputOverrideState &ov)
	{
		if (!ov.rtMask)
			return false;
		for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
			if ((ov.rtMask & (1u << slot)) && !ov.rtResources[slot])
				return false;
		}
		return true;
	}

	static bool ResourceMatchesOutputOverride(
		const ID3D12Resource *res, const DX12ModIaReplacement::OutputOverrideState &ov)
	{
		if (!res)
			return false;
		for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
			if ((ov.rtMask & (1u << slot)) && ov.rtResources[slot].Get() == res)
				return true;
		}
		return ov.hasDepth && ov.dsvResource.Get() == res;
	}

	static bool OutputOverridesShareAnyResource(
		const DX12ModIaReplacement::OutputOverrideState &a,
		const DX12ModIaReplacement::OutputOverrideState &b)
	{
		for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
			if (!(a.rtMask & (1u << slot)))
				continue;
			if (ResourceMatchesOutputOverride(a.rtResources[slot].Get(), b))
				return true;
		}
		return false;
	}

	static bool SrvPatchListReferencesOutput(
		const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patches,
		const DX12ModIaReplacement::OutputOverrideState &ov)
	{
		for (const auto &patch : patches) {
			if (patch.textureView && patch.textureView->resource &&
				ResourceMatchesOutputOverride(patch.textureView->resource.Get(), ov))
				return true;
		}
		return false;
	}

	static bool SameGraphicsRootCbvPatches(
		const std::vector<DX12ModIaReplacement::GraphicsRootCbvPatch> &a,
		const std::vector<DX12ModIaReplacement::GraphicsRootCbvPatch> &b)
	{
		if (a.empty() && b.empty())
			return true;
		if (a.size() != b.size())
			return false;
		for (size_t i = 0; i < a.size(); ++i) {
			if (a[i].rootParameterIndex != b[i].rootParameterIndex ||
				a[i].gpuVa != b[i].gpuVa ||
				a[i].originalGpuVa != b[i].originalGpuVa ||
				a[i].isUav != b[i].isUav ||
				a[i].retainedResource.Get() != b[i].retainedResource.Get())
				return false;
		}
		return true;
	}

	static bool SameViewportOverride(
		const std::optional<D3D12_VIEWPORT> &a,
		const std::optional<D3D12_VIEWPORT> &b)
	{
		if (a.has_value() != b.has_value())
			return false;
		if (!a)
			return true;
		return a->TopLeftX == b->TopLeftX && a->TopLeftY == b->TopLeftY &&
			a->Width == b->Width && a->Height == b->Height &&
			a->MinDepth == b->MinDepth && a->MaxDepth == b->MaxDepth;
	}

	static bool SameBlendFactor(
		const DX12ModIaReplacement::DrawCall &a,
		const DX12ModIaReplacement::DrawCall &b)
	{
		if (a.blendFactorMask != b.blendFactorMask)
			return false;
		for (unsigned i = 0; i < a.blendFactor.size(); ++i) {
			if ((a.blendFactorMask & (1u << i)) && a.blendFactor[i] != b.blendFactor[i])
				return false;
		}
		return true;
	}

	static bool SameDrawSrvPatch(
		const DX12ModIaReplacement::DrawSrvTablePatch &a,
		const DX12ModIaReplacement::DrawSrvTablePatch &b)
	{
		return a.binding.tableHeap == b.binding.tableHeap &&
			a.binding.rootParameterIndex == b.binding.rootParameterIndex &&
			a.binding.rangeIndex == b.binding.rangeIndex &&
			a.binding.descriptorOffset == b.binding.descriptorOffset &&
			a.binding.shaderRegister == b.binding.shaderRegister &&
			a.binding.registerSpace == b.binding.registerSpace &&
			a.binding.tableGpuStart.ptr == b.binding.tableGpuStart.ptr &&
			a.binding.tableCpuStart == b.binding.tableCpuStart &&
			a.binding.descriptorIncrement == b.binding.descriptorIncrement &&
			a.binding.shaderVisibility == b.binding.shaderVisibility &&
			a.binding.rootDescriptor == b.binding.rootDescriptor &&
			a.binding.gpuVirtualAddress == b.binding.gpuVirtualAddress &&
			a.textureView.get() == b.textureView.get() &&
			a.replacementCpu.ptr == b.replacementCpu.ptr &&
			a.replacementViewFormat == b.replacementViewFormat &&
			a.layoutOnlyStage == b.layoutOnlyStage &&
			a.compute == b.compute;
	}

	static bool SameOrderedSrvPatches(
		const DX12ModIaReplacement::DrawCall &a,
		const DX12ModIaReplacement::DrawCall &b)
	{
		if (a.orderedSrvPatches.get() == b.orderedSrvPatches.get())
			return true;
		if (!a.orderedSrvPatches || !b.orderedSrvPatches)
			return false;
		if (a.orderedSrvPatches->size() != b.orderedSrvPatches->size())
			return false;
		for (size_t i = 0; i < a.orderedSrvPatches->size(); ++i) {
			if (!SameDrawSrvPatch((*a.orderedSrvPatches)[i], (*b.orderedSrvPatches)[i]))
				return false;
		}
		return true;
	}

	static bool HasPipelineScopeState(const DX12ModIaReplacement::DrawCall &draw)
	{
		return draw.callerPipeline != nullptr || draw.callerRootSignature != nullptr ||
			draw.callerTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ||
			draw.scissorEnable.has_value() || draw.unbindRenderTargets ||
			draw.viewportOverride.has_value() || !draw.graphicsRootCbvPatches.empty() ||
			(draw.outputOverride && draw.outputOverride->Any()) ||
			(draw.streamOutputOverride && draw.streamOutputOverride->Any());
	}

	static bool IsPipelineScopeCoalesceEligible(const DX12ModIaReplacement::DrawCall &draw)
	{
		return !draw.clearRenderTarget && !draw.inlineCustomDraw && !draw.deferToRenderPassEnd &&
			!draw.indirect && !draw.unbindRenderTargets && !draw.callerRootSignature &&
			(!draw.streamOutputOverride || !draw.streamOutputOverride->Any());
	}

	static bool CanCoalescePipelineScope(
		const DX12ModIaReplacement::DrawCall &a,
		const DX12ModIaReplacement::DrawCall &b)
	{
		if (!IsPipelineScopeCoalesceEligible(a) || !IsPipelineScopeCoalesceEligible(b))
			return false;
		return a.requiresCallerPipeline == b.requiresCallerPipeline &&
			a.callerPipeline.Get() == b.callerPipeline.Get() &&
			a.callerTopology == b.callerTopology &&
			SameBlendFactor(a, b) &&
			a.stencilRef == b.stencilRef &&
			a.scissorEnable == b.scissorEnable &&
			SameViewportOverride(a.viewportOverride, b.viewportOverride) &&
			SameGraphicsRootCbvPatches(a.graphicsRootCbvPatches, b.graphicsRootCbvPatches) &&
			a.iaOverride.get() == b.iaOverride.get() &&
			SameOutputOverride(a.outputOverride.get(), b.outputOverride.get());
	}

	static bool IsColorOnlyOffscreenCandidate(const DX12ModIaReplacement::DrawCall &draw)
	{
		return !draw.clearRenderTarget && !draw.inlineCustomDraw && !draw.deferToRenderPassEnd &&
			!draw.indirect && !draw.unbindRenderTargets &&
			(!draw.streamOutputOverride || !draw.streamOutputOverride->Any()) &&
			draw.outputOverride && draw.outputOverride->Any() && !draw.outputOverride->hasDepth &&
			HasAllActiveRtResources(*draw.outputOverride);
	}

	struct OffscreenGroup
	{
		const DX12ModIaReplacement::OutputOverrideState *rep = nullptr;
		size_t count = 0;
		size_t firstSegPos = 0;
		size_t lastSegPos = 0;
		size_t clearSegPos = SIZE_MAX;
		size_t clearCount = 0;
		bool eligible = true;
	};

	// Safe generic tail-batching for color-only offscreen outputOverride draws
	// (e.g. RFXCaptureGlow writing to RFXGlow while reusing the game depth buffer).
	// Note on depth-write state: derived callerPipeline PSOs are cached in
	// DX12StoredPso::callerPipelines rather than gPsoRecords, and
	// DX12GetDirectDrawPassLayout defaults to DEPTH_WRITE_MASK_ZERO on lookup miss.
	// Therefore this pass gates on !outputOverride->hasDepth + RT-to-SRV hazard
	// checks + shared-RT checks + clearRenderTarget ordering, assuming color-only
	// offscreen capture passes leave depth writes disabled (as RFXCaptureGlow does).
	// If a later main-RT draw writes depth to a pixel overlapping an earlier deferred
	// offscreen draw, the deferred draw will test against that newer depth value.
	static void BuildSegmentExecutionOrder(
		const DX12ModIaReplacement &replacement,
		const std::vector<size_t> &segIndices,
		std::vector<size_t> &outOrder)
	{
		outOrder.clear();
		const size_t n = segIndices.size();
		if (n < 3) {
			outOrder.assign(segIndices.begin(), segIndices.end());
			return;
		}
		static thread_local std::vector<OffscreenGroup> tlGroups;
		static thread_local std::vector<int> tlGroupOf;
		static thread_local std::vector<uint8_t> tlClearConsumed;
		tlGroups.clear();
		tlGroupOf.assign(n, -1);
		tlClearConsumed.assign(n, 0);

		for (size_t segPos = 0; segPos < n; ++segPos) {
			const auto &d = replacement.draws[segIndices[segPos]];
			if (d.clearRenderTarget || !IsColorOnlyOffscreenCandidate(d))
				continue;
			int found = -1;
			for (size_t g = 0; g < tlGroups.size(); ++g) {
				if (SameOffscreenRtTarget(*tlGroups[g].rep, *d.outputOverride)) {
					found = static_cast<int>(g);
					break;
				}
			}
			if (found >= 0) {
				auto &grp = tlGroups[static_cast<size_t>(found)];
				++grp.count;
				grp.lastSegPos = segPos;
				tlGroupOf[segPos] = found;
			} else {
				OffscreenGroup grp;
				grp.rep = d.outputOverride.get();
				grp.count = 1;
				grp.firstSegPos = segPos;
				grp.lastSegPos = segPos;
				tlGroupOf[segPos] = static_cast<int>(tlGroups.size());
				tlGroups.push_back(grp);
			}
		}

		bool anyCandidate = false;
		for (auto &grp : tlGroups) {
			if (grp.count < 2) {
				grp.eligible = false;
				continue;
			}
			anyCandidate = true;
		}
		if (!anyCandidate) {
			outOrder.assign(segIndices.begin(), segIndices.end());
			return;
		}

		// Validate interleaving, RT-to-SRV hazards, and shared-RT conflicts.
		for (size_t g = 0; g < tlGroups.size(); ++g) {
			auto &grp = tlGroups[g];
			if (!grp.eligible)
				continue;
			if (!replacement.drawSrvPatches.empty() &&
				SrvPatchListReferencesOutput(replacement.drawSrvPatches, *grp.rep)) {
				grp.eligible = false;
				continue;
			}
			bool hasInterleaved = false;
			for (size_t segPos = 0; segPos < n; ++segPos) {
				const auto &d = replacement.draws[segIndices[segPos]];
				if (d.orderedSrvPatches && !d.orderedSrvPatches->empty() &&
					SrvPatchListReferencesOutput(*d.orderedSrvPatches, *grp.rep)) {
					grp.eligible = false;
					break;
				}
				if (d.clearRenderTarget)
					continue;
				if (tlGroupOf[segPos] != static_cast<int>(g)) {
					if (segPos > grp.firstSegPos && segPos < grp.lastSegPos)
						hasInterleaved = true;
					if (d.outputOverride && d.outputOverride->Any() &&
						OutputOverridesShareAnyResource(*grp.rep, *d.outputOverride)) {
						// Another group writes an overlapping RT resource; mark ineligible
						// if it's not itself an eligible candidate group (pairwise check below).
						const int otherG = tlGroupOf[segPos];
						if (otherG < 0 || !tlGroups[static_cast<size_t>(otherG)].eligible) {
							grp.eligible = false;
							break;
						}
					}
				}
			}
			if (!hasInterleaved)
				grp.eligible = false;
		}

		// Pairwise RT-resource disjointness among eligible groups.
		for (size_t g1 = 0; g1 < tlGroups.size(); ++g1) {
			if (!tlGroups[g1].eligible)
				continue;
			for (size_t g2 = g1 + 1; g2 < tlGroups.size(); ++g2) {
				if (!tlGroups[g2].eligible)
					continue;
				if (OutputOverridesShareAnyResource(*tlGroups[g1].rep, *tlGroups[g2].rep)) {
					tlGroups[g1].eligible = false;
					tlGroups[g2].eligible = false;
				}
			}
		}

		// Assign clearRenderTarget ops that precede their target group's first draw.
		// Any clear that cannot be cleanly paired with an eligible group disables reordering
		// for this segment to preserve exact clear/draw ordering.
		for (size_t segPos = 0; segPos < n; ++segPos) {
			const auto &d = replacement.draws[segIndices[segPos]];
			if (!d.clearRenderTarget)
				continue;
			ID3D12Resource *res = d.clearRenderTarget->resource.Get();
			if (!res) {
				outOrder.assign(segIndices.begin(), segIndices.end());
				return;
			}
			int matchedGroup = -1;
			size_t matchCount = 0;
			for (size_t g = 0; g < tlGroups.size(); ++g) {
				if (!tlGroups[g].eligible)
					continue;
				if (ResourceMatchesOutputOverride(res, *tlGroups[g].rep)) {
					matchedGroup = static_cast<int>(g);
					++matchCount;
				}
			}
			if (matchCount != 1) {
				outOrder.assign(segIndices.begin(), segIndices.end());
				return;
			}
			auto &grp = tlGroups[static_cast<size_t>(matchedGroup)];
			if (grp.clearCount > 0 || segPos >= grp.firstSegPos) {
				outOrder.assign(segIndices.begin(), segIndices.end());
				return;
			}
			grp.clearSegPos = segPos;
			grp.clearCount = 1;
			tlClearConsumed[segPos] = 1;
		}

		bool anyEligible = false;
		for (const auto &grp : tlGroups) {
			if (grp.eligible) {
				anyEligible = true;
				break;
			}
		}
		if (!anyEligible) {
			outOrder.assign(segIndices.begin(), segIndices.end());
			return;
		}

		outOrder.reserve(n);
		for (size_t segPos = 0; segPos < n; ++segPos) {
			if (tlClearConsumed[segPos])
				continue;
			const int g = tlGroupOf[segPos];
			if (g >= 0 && tlGroups[static_cast<size_t>(g)].eligible)
				continue;
			outOrder.push_back(segIndices[segPos]);
		}
		for (size_t g = 0; g < tlGroups.size(); ++g) {
			const auto &grp = tlGroups[g];
			if (!grp.eligible)
				continue;
			if (grp.clearSegPos != SIZE_MAX)
				outOrder.push_back(segIndices[grp.clearSegPos]);
			for (size_t segPos = 0; segPos < n; ++segPos) {
				if (tlGroupOf[segPos] == static_cast<int>(g))
					outOrder.push_back(segIndices[segPos]);
			}
		}
	}

	bool ResolveDrawArgs(
		const DX12ModIaReplacement::DrawCall &draw,
		const DX12ModIaReplacement &replacement,
		const DX12ActiveIaState &activeIa,
		const DX12IaDrawInvocation *originalDraw,
		bool fromCallerIndirect,
		UINT &count,
		UINT &start,
		INT &baseVertex) const
	{
		count = draw.count;
		start = draw.start;
		baseVertex = draw.baseVertex;
		if (draw.fromCaller) {
			if (!originalDraw)
				return false;
			if (!fromCallerIndirect) {
				if (draw.indexed) {
					count = originalDraw->indexCount;
					start = originalDraw->firstIndex;
					baseVertex = originalDraw->baseVertex;
				} else {
					count = originalDraw->vertexCount;
					start = originalDraw->firstVertex;
				}
				if (!count)
					return false;
			}
		} else if (draw.autoCount) {
			if (!draw.explicitInstances && !originalDraw)
				return false;
			count = AutomaticDrawCount(draw.indexed, replacement, activeIa, draw.iaOverride.get());
			if (!count)
				return false;
		} else {
			if (!draw.count && !draw.explicitInstances && !draw.indirect)
				return false;
		}
		return true;
	}

	void IssueIndexed(UINT count, UINT instances, UINT start, INT base, UINT firstInstance) const
	{
		if (callbacks->recordReplacementDraw)
			callbacks->recordReplacementDraw(true);
		callbacks->drawIndexedInstanced(commandList, count, instances, start, base, firstInstance);
	}

	void ExecuteReplacementDraws(
		const DX12ModIaReplacement &replacement,
		const DX12ActiveIaState &activeIa, const DX12IaDrawInvocation *originalDraw,
		bool orderedSrvPatches = false, bool beforeOriginal = false, size_t first = 0, size_t end = SIZE_MAX) const
	{
		if (!commandList || !callbacks)
			return;
		// Same deferred-restore guard as ExecuteOriginalDraw: replacement
		// work recorded without a successful ApplyPending (e.g. a failed
		// apply with handling=skip) must not execute against the stale
		// patched mirror. Probe is a no-op after a successful apply.
		DX12ModFlushDrawSrvReplacement(commandList);

		if (!beforeOriginal && end == SIZE_MAX)
			ExecuteDispatches(replacement);
		if (DX12HuntActiveMarkingScope::IsSkippingDraw())
			return;

		std::optional<DX12OrderedDrawBatch> batch;
		std::optional<DX12ModIaReplacement::DrawSrvApplyState> srvStateSlot;
		size_t batchFirstPos = 0;
		size_t batchLastPos = 0;
		const DX12ModIaReplacement::IaOverrideState *activeIaOverride = nullptr;
		const size_t last = (std::min)(end, replacement.draws.size());
		const DX12GpuTimeline::Scope gpu(commandList, DX12GpuTimeline::Kind::ModDraw, L"replacement draws",
			originalDraw ? originalDraw->indexCount : 0, first < last ? last - first : 0);

		const auto ensureDeferredOmPassResolved = [](DX12SimulateContext *st) {
			if (!st->inRenderPass && !st->deferredPassResourcesResolved) {
				st->deferredPassResourcesResolved = true;
				st->deferredPassRtvResources = {};
				st->deferredPassDsvResource = nullptr;
				constexpr size_t kHandleSlots = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1;
				std::array<SIZE_T, kHandleSlots> handles{};
				const UINT rtCount = (std::min<UINT>)(st->omColorTargetCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
				for (UINT i = 0; i < rtCount; ++i)
					handles[i] = st->omRtvs[i].ptr;
				handles[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = st->omDsv.ptr;
				std::array<DX12DescriptorSummary, kHandleSlots> summaries{};
				std::array<uint8_t, kHandleSlots> found{};
				DX12FindDescriptorSummariesByCpuHandle(handles.data(), handles.size(), summaries.data(), found.data());
				for (size_t i = 0; i < handles.size(); ++i) {
					if (!found[i] && handles[i] && DX12LookupLightOutputView(handles[i], &summaries[i]))
						found[i] = 1;
				}
				for (UINT i = 0; i < rtCount; ++i) {
					if (found[i] && summaries[i].kind == "RTV")
						st->deferredPassRtvResources[i] = summaries[i].resource;
				}
				if (found[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] &&
					summaries[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT].kind == "DSV") {
					st->deferredPassDsvResource = summaries[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT].resource;
				}
			}
		};

		const auto issueOneDraw = [&](const DX12ModIaReplacement::DrawCall &draw,
			bool fromCallerIndirect, UINT count, UINT start, INT baseVertex, bool directGroupDraw) {
			const UINT instanceCount = draw.explicitInstances ? draw.instanceCount : (originalDraw ? originalDraw->instanceCount : 0);
			const UINT firstInstance = draw.explicitInstances ? draw.firstInstance : (originalDraw ? originalDraw->firstInstance : 0);
			if (draw.indirect) {
				if (callbacks->recordReplacementDraw)
					callbacks->recordReplacementDraw(draw.indexed);
				draw.indirect->Execute(commandList);
			} else if (fromCallerIndirect) {
				if (callbacks->recordReplacementDraw)
					callbacks->recordReplacementDraw(draw.indexed);
				(*originalDraw->indirectIssuer)();
			} else if (draw.indexed) {
				if (callbacks->drawIndexedInstanced) {
					if (directGroupDraw)
						DX12_PROF_COUNT("Rm.DirectDrawGroupDraws");
					IssueIndexed(count, instanceCount, start, baseVertex, firstInstance);
				}
			} else if (callbacks->drawInstanced) {
				if (callbacks->recordReplacementDraw)
					callbacks->recordReplacementDraw(false);
				callbacks->drawInstanced(
					commandList, count, instanceCount, start, firstInstance);
			}
		};

		const auto executeOrderSlice = [&](const std::vector<size_t> &order, bool allowDirectBatchHints, size_t *skipExtraOut) {
			const auto *directRt = DX12CommandListRuntime::GetStatePtrFast(commandList);
			const bool canDirectDraw =
				DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) &&
				DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed) &&
				directRt && directRt->cbvSrvUavHeapHasReservedSlots;
			size_t effectiveOrderSize = allowDirectBatchHints ? (std::min<size_t>)(order.size(), 1) : order.size();
			for (size_t pos = 0; pos < effectiveOrderSize; ++pos) {
				const size_t index = order[pos];
				const auto &draw = replacement.draws[index];
				if (draw.beforeOriginal != beforeOriginal)
					continue;
				if (draw.clearRenderTarget) {
					const auto &op = *draw.clearRenderTarget;
					if (op.resource && op.rtv.ptr) {
						auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList);
						if (st && st->inRenderPass) {
							// ClearRenderTargetView and ResourceBarrier are invalid inside BeginRenderPass..EndRenderPass.
							continue;
						}
						if (st) {
							DX12RetainRecordedPipelineObject(commandList, st, op.resource.Get());
							if (op.heap)
								DX12RetainRecordedPipelineObject(commandList, st, op.heap.Get());
						}
						if (draw.deferToRenderPassEnd && st && !st->inRenderPass && st->omColorTargetCount > 0) {
							ensureDeferredOmPassResolved(st);
							auto clearOp = draw.clearRenderTarget;
							st->deferredRenderPassDraws.push_back([clearOp](ID3D12GraphicsCommandList *list) {
								D3D12_RESOURCE_BARRIER b{};
								b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
								b.Transition = { clearOp->resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
									clearOp->restoreState, D3D12_RESOURCE_STATE_RENDER_TARGET };
								if (clearOp->restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET)
									list->ResourceBarrier(1, &b);
								list->ClearRenderTargetView(clearOp->rtv, clearOp->color, 0, nullptr);
								if (clearOp->restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
									std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
									list->ResourceBarrier(1, &b);
								}
							});
							continue;
						}
						DX12InternalReplayScope replay;
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { op.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
							op.restoreState, D3D12_RESOURCE_STATE_RENDER_TARGET };
						if (op.restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET)
							commandList->ResourceBarrier(1, &b);
						commandList->ClearRenderTargetView(op.rtv, op.color, 0, nullptr);
						if (op.restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
							std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
							commandList->ResourceBarrier(1, &b);
						}
					}
					continue;
				}
				if (draw.inlineCustomDraw) {
					if (draw.deferToRenderPassEnd) {
						if (auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList);
							st && (st->inRenderPass ? st->renderPassColorTargetCount > 0 : st->omColorTargetCount > 0)) {
							ensureDeferredOmPassResolved(st);
							for (const auto &[slot, view] : draw.inlineCustomDraw->textureSlots) {
								if (view && view->resource)
									DX12RetainRecordedPipelineObject(commandList, st, view->resource.Get());
								if (view && view->heap)
									DX12RetainRecordedPipelineObject(commandList, st, view->heap.Get());
							}
							auto inlineOp = draw.inlineCustomDraw;
							st->deferredRenderPassDraws.push_back([inlineOp](ID3D12GraphicsCommandList *list) {
								DX12ModExecuteInlineCustomDraw(list, *inlineOp);
							});
							continue;
						}
					}
					DX12ModExecuteInlineCustomDraw(commandList, *draw.inlineCustomDraw);
					continue;
				}
				if (draw.indirect && draw.indexed &&
					!draw.indirect->ValidateIndexRange(commandList, AutomaticDrawCount(true, replacement, activeIa, draw.iaOverride.get())))
					continue;
				if (draw.indirect && draw.indirect->drawAuto &&
					!draw.indirect->PrepareDrawAuto(commandList))
					continue;
				UINT count = 0;
				UINT start = 0;
				INT baseVertex = 0;
				const bool fromCallerIndirect = draw.fromCaller && originalDraw &&
					originalDraw->indirectIssuer && *originalDraw->indirectIssuer;
				if (!ResolveDrawArgs(draw, replacement, activeIa, originalDraw, fromCallerIndirect, count, start, baseVertex))
					continue;

				if (replacement.hasPerDrawIaOverride && draw.iaOverride.get() != activeIaOverride) {
					if (activeIaOverride)
						RestoreIaOverrideViews(commandList, callbacks, *activeIaOverride, activeIa);
					activeIaOverride = draw.iaOverride.get();
					if (activeIaOverride)
						ApplyIaOverrideViews(commandList, callbacks, *activeIaOverride);
				}

				if (draw.deferToRenderPassEnd && !draw.indirect && !fromCallerIndirect) {
					auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList);
					const bool needsCallerIniParams =
						draw.callerRootSignature &&
						(draw.iniParamsRootParam != UINT_MAX || draw.iniParamsTableSlot >= 0 || draw.hasSamplerTableOverride);
					const bool needsReplacementIniParams =
						!draw.callerPipeline && st && st->boundReplacement &&
						st->boundReplacement->augmentedRootSignature &&
						(st->boundReplacement->iniParamsRootParam != UINT_MAX ||
						 st->boundReplacement->iniParamsTableSlot >= 0);
					const bool canDefer = st &&
						(st->inRenderPass ? st->renderPassColorTargetCount > 0 : st->omColorTargetCount > 0) &&
						!needsCallerIniParams && !needsReplacementIniParams;
					if (canDefer) {
						ensureDeferredOmPassResolved(st);
						const UINT instanceCount = draw.explicitInstances ? draw.instanceCount : (originalDraw ? originalDraw->instanceCount : 0);
						const UINT firstInstance = draw.explicitInstances ? draw.firstInstance : (originalDraw ? originalDraw->firstInstance : 0);
						ID3D12PipelineState *pso = draw.callerPipeline ? draw.callerPipeline.Get() : st->BoundPipeline();
						if (!pso || (draw.requiresCallerPipeline && !draw.callerPipeline))
							continue;
						DX12RetainRecordedPipelineObject(commandList, st, pso);
						ID3D12RootSignature *rootSig =
							draw.callerRootSignature
								? draw.callerRootSignature.Get()
								: ((!draw.callerPipeline && st->boundReplacement && st->boundReplacement->augmentedRootSignature)
									? st->boundReplacement->augmentedRootSignature.Get()
									: st->graphicsRootSignature);
						if (rootSig)
							DX12RetainRecordedPipelineObject(commandList, st, rootSig);
						ID3D12DescriptorHeap *cbvHeap = st->cbvSrvUavHeap;
						ID3D12DescriptorHeap *sampHeap = st->samplerHeap;
						if (cbvHeap)
							DX12RetainRecordedPipelineObject(commandList, st, cbvHeap);
						if (sampHeap)
							DX12RetainRecordedPipelineObject(commandList, st, sampHeap);
						for (const auto &patch : draw.graphicsRootCbvPatches) {
							if (patch.retainedResource)
								DX12RetainRecordedPipelineObject(commandList, st, patch.retainedResource.Get());
						}
						const auto outputOverride = draw.outputOverride;
						const bool unbindRts = draw.unbindRenderTargets;
						if (outputOverride && outputOverride->Any()) {
							for (const auto &heap : outputOverride->retainedHeaps) {
								if (heap)
									DX12RetainRecordedPipelineObject(commandList, st, heap.Get());
							}
							for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
								if ((outputOverride->rtMask & (1u << slot)) && outputOverride->rtResources[slot])
									DX12RetainRecordedPipelineObject(commandList, st, outputOverride->rtResources[slot].Get());
							}
							if (outputOverride->hasDepth && outputOverride->dsvResource)
								DX12RetainRecordedPipelineObject(commandList, st, outputOverride->dsvResource.Get());
						}
						const auto uavBarriers = activeIaOverride ? activeIaOverride->uavIaBarriers : replacement.uavIaBarriers;
						for (const auto &b : uavBarriers) {
							if (b.resource)
								DX12RetainRecordedPipelineObject(commandList, st, b.resource.Get());
						}
						std::shared_ptr<DX12OrderedDrawBatch> deferredSrvBatch;
						if (orderedSrvPatches &&
							((draw.orderedSrvPatches && !draw.orderedSrvPatches->empty()) || !replacement.drawSrvPatches.empty())) {
							auto prepared = std::make_shared<DX12OrderedDrawBatch>();
							if (DX12ModPrepareDeferredSrvBatch(commandList, replacement, draw, *prepared))
								deferredSrvBatch = std::move(prepared);
						}
						const UINT64 tableMask = st->graphicsRootTableValidMask;
						const UINT64 descMask = st->graphicsRootDescriptorValidMask;
						const UINT64 constMask = st->graphicsRootConstantValidMask;
						std::array<D3D12_GPU_DESCRIPTOR_HANDLE, MaxRootParameters> rootTables{};
						for (UINT r = 0; r < MaxRootParameters; ++r) {
							if (tableMask & (UINT64{1} << r))
								rootTables[r] = st->graphicsRootTables[r].baseDescriptor;
						}
						std::array<RootDescriptorState, MaxRootParameters> rootDescs{};
						for (UINT r = 0; r < MaxRootParameters; ++r) {
							if (descMask & (UINT64{1} << r))
								rootDescs[r] = st->graphicsRootDescriptors[r];
						}
						std::array<RootConstantsState, MaxRootParameters> rootConsts{};
						for (UINT r = 0; r < MaxRootParameters; ++r) {
							if (constMask & (UINT64{1} << r))
								rootConsts[r] = st->graphicsRootConstants[r];
						}
						const auto cbvPatches = draw.graphicsRootCbvPatches;
						auto blendFactor = st->blendFactor;
						for (unsigned i = 0; i < blendFactor.size(); ++i) {
							if (draw.blendFactorMask & (1u << i))
								blendFactor[i] = draw.blendFactor[i];
						}
						std::optional<UINT> stencilRef = draw.stencilRef;
						if (!stencilRef && st->stencilRefs)
							stencilRef = (*st->stencilRefs)[0];
						const UINT vpCount = (std::min)(st->viewportCount, static_cast<UINT>(D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE));
						std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
						if (draw.viewportOverride.has_value()) {
							viewports[0] = *draw.viewportOverride;
						} else if (vpCount > 0) {
							std::copy_n(st->viewports, vpCount, viewports.begin());
						}
						const UINT effectiveVpCount = draw.viewportOverride.has_value() ? 1u : vpCount;
						const UINT scCount = (std::min)(st->scissorRectCount, static_cast<UINT>(D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE));
						std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
						UINT effectiveScCount = scCount;
						const bool globalDisableScissor =
							DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed);
						const bool useWideScissor =
							(draw.scissorEnable.has_value() && !*draw.scissorEnable) ||
							(globalDisableScissor && !draw.scissorEnable.value_or(false));
						if (useWideScissor) {
							effectiveScCount = (std::max)(1u, scCount);
							for (UINT i = 0; i < effectiveScCount; ++i)
								scissors[i] = { 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
						} else if (scCount > 0) {
							std::copy_n(st->scissorRects, scCount, scissors.begin());
						}
						const bool hasIb = st->ia.hasIndexBuffer;
						const D3D12_INDEX_BUFFER_VIEW ibView = st->ia.indexBuffer;
						std::array<bool, 32> hasVb{};
						std::array<D3D12_VERTEX_BUFFER_VIEW, 32> vbViews{};
						for (UINT s = 0; s < 32; ++s) {
							hasVb[s] = st->ia.hasVertexBuffer[s];
							vbViews[s] = st->ia.vertexBuffers[s];
						}
						const D3D12_PRIMITIVE_TOPOLOGY topology =
							draw.callerTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ? draw.callerTopology : st->ia.primitiveTopology;
						const bool isIndexed = draw.indexed;
						static std::atomic<unsigned> sDeferredLogCount{0};
						if (sDeferredLogCount.fetch_add(1, std::memory_order_relaxed) < 20) {
							const int srvMode = !deferredSrvBatch ? 0 : (deferredSrvBatch->direct ? 2 : 1);
							const UINT activeRtCount = st->inRenderPass ? st->renderPassColorTargetCount : st->omColorTargetCount;
							DX12_LOG_DEBUG("DX12DeferredPassDraw",
								"callerPso=%p,boundPso=%p,bf=%.3f,bfMask=0x%x,srvMode=%d,outOv=%d,inRP=%d,suspends=%d,numRT=%u,rtv0=%p,dsv=%p,count=%u,start=%u,inst=%u",
								draw.callerPipeline.Get(), st->BoundPipeline(), blendFactor[0], draw.blendFactorMask,
								srvMode, (outputOverride && outputOverride->Any()) ? 1 : 0,
								st->inRenderPass ? 1 : 0, st->renderPassSuspends ? 1 : 0, activeRtCount,
								st->deferredPassRtvResources[0], st->deferredPassDsvResource,
								count, start, instanceCount);
						}
						st->deferredRenderPassDraws.push_back(
							[pso, cbvHeap, sampHeap, rootSig, tableMask, descMask, constMask,
							 rootTables, rootDescs, rootConsts, cbvPatches, deferredSrvBatch,
							 outputOverride, unbindRts, uavBarriers,
							 blendFactor, stencilRef, viewports, effectiveVpCount, scissors, effectiveScCount,
							 hasIb, ibView, hasVb, vbViews, topology, isIndexed,
							 count, instanceCount, start, baseVertex, firstInstance](ID3D12GraphicsCommandList *list) {
								std::optional<DX12OutputViews> restoreOutputs;
								std::vector<D3D12_RESOURCE_BARRIER> rtExitBarriers;
								if (unbindRts || (outputOverride && outputOverride->Any())) {
									if (auto *liveSt = DX12CommandListRuntime::GetStatePtrFast(list);
										liveSt && !liveSt->inRenderPass) {
										const UINT64 gen = gDX12CallerOutputGeneration.load(std::memory_order_acquire);
										const DX12OutputViews *cv = gen ? liveSt->callerOutputs.RestorableViews(gen) : nullptr;
										DX12OutputViews baseViews{};
										if (cv) {
											baseViews = *cv;
										} else {
											baseViews.colorCount = (std::min<UINT>)(liveSt->omColorTargetCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
											for (UINT i = 0; i < baseViews.colorCount; ++i)
												baseViews.colors[i] = liveSt->omRtvs[i];
											baseViews.depth = liveSt->omDsv;
										}
										restoreOutputs = baseViews;
										DX12OutputViews merged = baseViews;
										if (unbindRts) {
											merged.colorCount = 0;
											merged.colors = {};
											merged.depth = {};
										}
										std::vector<D3D12_RESOURCE_BARRIER> rtEnterBarriers;
										if (outputOverride && outputOverride->Any()) {
											const auto &ov = *outputOverride;
											for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
												if (!(ov.rtMask & (1u << slot)))
													continue;
												merged.colors[slot] = ov.rts[slot];
												if (ov.rts[slot].ptr && slot + 1 > merged.colorCount)
													merged.colorCount = slot + 1;
												if (ov.rtResources[slot] && ov.rtRestoreStates[slot] != D3D12_RESOURCE_STATE_RENDER_TARGET) {
													D3D12_RESOURCE_BARRIER b{};
													b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
													b.Transition = { ov.rtResources[slot].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
														ov.rtRestoreStates[slot], D3D12_RESOURCE_STATE_RENDER_TARGET };
													rtEnterBarriers.push_back(b);
													std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
													rtExitBarriers.push_back(b);
												}
											}
											while (merged.colorCount > 0 && !merged.colors[merged.colorCount - 1].ptr)
												--merged.colorCount;
											for (UINT slot = 0; slot < merged.colorCount; ++slot) {
												if (!merged.colors[slot].ptr) {
													merged.colorCount = slot;
													break;
												}
											}
											if (ov.hasDepth) {
												merged.depth = ov.dsv;
												if (ov.dsvResource && ov.dsvRestoreState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
													D3D12_RESOURCE_BARRIER b{};
													b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
													b.Transition = { ov.dsvResource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
														ov.dsvRestoreState, D3D12_RESOURCE_STATE_DEPTH_WRITE };
													rtEnterBarriers.push_back(b);
													std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
													rtExitBarriers.push_back(b);
												}
											}
										}
										if (!rtEnterBarriers.empty())
											list->ResourceBarrier(static_cast<UINT>(rtEnterBarriers.size()), rtEnterBarriers.data());
										merged.Bind(list);
									}
								}
								if (!uavBarriers.empty())
									ApplyUavIaBarriers(list, uavBarriers, true);
								ID3D12DescriptorHeap *heaps[2] = {};
								UINT heapCount = 0;
								if (cbvHeap)
									heaps[heapCount++] = cbvHeap;
								if (sampHeap)
									heaps[heapCount++] = sampHeap;
								if (heapCount > 0)
									list->SetDescriptorHeaps(heapCount, heaps);
								if (rootSig) {
									list->SetGraphicsRootSignature(rootSig);
									for (UINT r = 0; r < MaxRootParameters; ++r) {
										if (tableMask & (UINT64{1} << r))
											list->SetGraphicsRootDescriptorTable(r, rootTables[r]);
										if (descMask & (UINT64{1} << r)) {
											const auto &d = rootDescs[r];
											if (d.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
												list->SetGraphicsRootConstantBufferView(r, d.address);
											else if (d.type == D3D12_ROOT_PARAMETER_TYPE_SRV)
												list->SetGraphicsRootShaderResourceView(r, d.address);
											else if (d.type == D3D12_ROOT_PARAMETER_TYPE_UAV)
												list->SetGraphicsRootUnorderedAccessView(r, d.address);
										}
										if (constMask & (UINT64{1} << r)) {
											const auto &c = rootConsts[r];
											for (UINT w = 0; w < c.maxSet && w < 64; ++w) {
												if (c.valueValid[w])
													list->SetGraphicsRoot32BitConstant(r, c.values[w], w);
											}
										}
									}
									for (const auto &patch : cbvPatches) {
										if (patch.isUav)
											list->SetGraphicsRootUnorderedAccessView(patch.rootParameterIndex, patch.gpuVa);
										else
											list->SetGraphicsRootConstantBufferView(patch.rootParameterIndex, patch.gpuVa);
									}
								}
								if (deferredSrvBatch)
									DX12ModBindOrderedDrawBatch(list, *deferredSrvBatch, 0);
								if (!(deferredSrvBatch && DX12ModOrderedDrawBatchBindsPipeline(*deferredSrvBatch)))
									list->SetPipelineState(pso);
								list->OMSetBlendFactor(blendFactor.data());
								if (stencilRef)
									list->OMSetStencilRef(*stencilRef);
								if (effectiveVpCount > 0)
									list->RSSetViewports(effectiveVpCount, viewports.data());
								if (effectiveScCount > 0)
									list->RSSetScissorRects(effectiveScCount, scissors.data());
								if (topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)
									list->IASetPrimitiveTopology(topology);
								if (hasIb)
									list->IASetIndexBuffer(&ibView);
								for (UINT s = 0; s < 32; ++s) {
									if (hasVb[s])
										list->IASetVertexBuffers(s, 1, &vbViews[s]);
								}
								if (isIndexed)
									list->DrawIndexedInstanced(count, instanceCount, start, baseVertex, firstInstance);
								else
									list->DrawInstanced(count, instanceCount, start, firstInstance);
								if (deferredSrvBatch)
									DX12ModRestoreOrderedDrawBatch(list, *deferredSrvBatch);
								if (!uavBarriers.empty())
									ApplyUavIaBarriers(list, uavBarriers, false);
								if (restoreOutputs)
									restoreOutputs->Bind(list);
								if (!rtExitBarriers.empty())
									list->ResourceBarrier(static_cast<UINT>(rtExitBarriers.size()), rtExitBarriers.data());
							});
						continue;
					}
				}

				if (allowDirectBatchHints && !batch && draw.directBatchDrawCount) {
					const size_t groupCount = draw.directBatchDrawCount;
					batch.emplace();
					if (DX12ModPrepareDirectDrawGroup(commandList, replacement, index, groupCount, *batch)) {
						batchFirstPos = pos;
						batchLastPos = (std::min)(order.size() - 1, pos + groupCount - 1);
						effectiveOrderSize = batchLastPos + 1;
						if (skipExtraOut)
							*skipExtraOut = batchLastPos - pos;
					} else {
						batch.reset();
						DX12_PROF_COUNT("Rm.DirectDrawGroupRejected");
						const size_t skip = (std::min)(groupCount, replacement.draws.size() - index) - 1;
						if (skipExtraOut)
							*skipExtraOut = skip;
						return;
					}
				} else if (allowDirectBatchHints && !batch && draw.batchWithNext && index + 1 < replacement.draws.size() &&
					(originalDraw || replacement.draws[index + 1].explicitInstances)) {
					batch.emplace();
					if (DX12ModPrepareOrderedDrawBatch(commandList, replacement, draw, replacement.draws[index + 1], *batch)) {
						batchFirstPos = pos;
						batchLastPos = (std::min)(order.size() - 1, pos + 1);
						effectiveOrderSize = batchLastPos + 1;
						if (skipExtraOut)
							*skipExtraOut = batchLastPos - pos;
					} else {
						batch.reset();
						if (draw.preferDirectBatch && DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvStrict)) {
							DX12_PROF_COUNT("Rm.DirectDrawPairRejected");
							if (skipExtraOut)
								*skipExtraOut = 1;
							return;
						}
						// Leave index + 1 for the outer loop to process independently.
					}
				} else if (!batch && orderedSrvPatches &&
					canDirectDraw &&
					!draw.requiresCallerPipeline && !draw.callerPipeline && !draw.blendFactorMask &&
					!draw.scissorEnable.has_value() && !draw.unbindRenderTargets && !draw.outputOverride && !draw.streamOutputOverride &&
					((draw.orderedSrvPatches && !draw.orderedSrvPatches->empty()) || !replacement.drawSrvPatches.empty())) {
					size_t runEndPos = pos + 1;
					const size_t runCap = (std::min)(order.size(), pos + size_t{32});
					bool contiguous = true;
					while (runEndPos < runCap) {
						const size_t nextIndex = order[runEndPos];
						const auto &next = replacement.draws[nextIndex];
						if (next.beforeOriginal != beforeOriginal || next.directBatchDrawCount || next.batchWithNext ||
							next.iaOverride != draw.iaOverride || next.deferToRenderPassEnd ||
							next.requiresCallerPipeline || next.callerPipeline || next.blendFactorMask ||
							next.scissorEnable.has_value() || next.unbindRenderTargets || next.outputOverride || next.streamOutputOverride ||
							next.clearRenderTarget || next.inlineCustomDraw ||
							next.indirect || next.fromCaller || next.autoCount || !next.count ||
							((!next.orderedSrvPatches || next.orderedSrvPatches->empty()) && replacement.drawSrvPatches.empty()))
							break;
						if (nextIndex != index + (runEndPos - pos))
							contiguous = false;
						++runEndPos;
					}
					batch.emplace();
					const bool prepared = contiguous
						? DX12ModPrepareDirectDrawRun(commandList, replacement, index, runEndPos - pos, *batch)
						: DX12PrepareDirectDrawRunForIndices(commandList, replacement,
							std::span<const size_t>(order.data() + pos, runEndPos - pos), *batch);
					if (prepared) {
						batchFirstPos = pos;
						batchLastPos = runEndPos - 1;
					} else {
						batch.reset();
					}
				}

				// Coalesce DX12CallerPipelineScope (and matching SRV patches) across
				// consecutive draws sharing identical pipeline/RT/dynamic state.
				if (!batch && HasPipelineScopeState(draw) && IsPipelineScopeCoalesceEligible(draw) &&
					pos + 1 < effectiveOrderSize && CanCoalescePipelineScope(draw, replacement.draws[order[pos + 1]])) {
					size_t scopeEnd = pos + 1;
					while (scopeEnd < effectiveOrderSize &&
						CanCoalescePipelineScope(draw, replacement.draws[order[scopeEnd]])) {
						++scopeEnd;
					}
					DX12IaReplacementDrawScope replacementDrawScope;
					const DX12CallerPipelineScope pipelineScope(commandList, draw);
					if (!(draw.requiresCallerPipeline && !pipelineScope)) {
						std::optional<DX12OrderedDrawBatch> coalescedDirectBatch;
						if (orderedSrvPatches &&
							canDirectDraw &&
							!draw.callerRootSignature &&
							draw.graphicsRootCbvPatches.empty() &&
							!(draw.streamOutputOverride && draw.streamOutputOverride->Any())) {
							DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::ScopedAttempts>();
							coalescedDirectBatch.emplace();
							if (!DX12PrepareDirectDrawRunForIndices(commandList, replacement,
									std::span<const size_t>(order.data() + pos, scopeEnd - pos),
									*coalescedDirectBatch, draw.callerPipeline.Get(), true)) {
								coalescedDirectBatch.reset();
							} else {
								DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::ScopedSuccess>();
							}
						}
						bool activeSrvApplied = false;
						const DX12ModIaReplacement::DrawCall *activeSrvDraw = nullptr;
						for (size_t k = pos; k < scopeEnd; ++k) {
							const auto &curDraw = replacement.draws[order[k]];
							UINT curCount = count;
							UINT curStart = start;
							INT curBaseVertex = baseVertex;
							const bool curFromCallerIndirect = curDraw.fromCaller && originalDraw &&
								originalDraw->indirectIssuer && *originalDraw->indirectIssuer;
							if (k != pos) {
								if (!ResolveDrawArgs(curDraw, replacement, activeIa, originalDraw,
										curFromCallerIndirect, curCount, curStart, curBaseVertex))
									continue;
							}
							if (coalescedDirectBatch) {
								DX12ModBindOrderedDrawBatch(commandList, *coalescedDirectBatch, k - pos);
							} else if (orderedSrvPatches) {
								if (!activeSrvDraw || !SameOrderedSrvPatches(*activeSrvDraw, curDraw)) {
									if (activeSrvApplied) {
										DX12ModRestoreDrawSrvReplacement(commandList, &*srvStateSlot);
										activeSrvApplied = false;
										activeSrvDraw = nullptr;
									}
									if (!srvStateSlot)
										srvStateSlot.emplace();
									if (DX12ModApplyOrderedDrawSrvReplacement(commandList, replacement, curDraw, &*srvStateSlot)) {
										activeSrvApplied = true;
										activeSrvDraw = &curDraw;
									} else {
										DX12ModFlushDrawSrvReplacement(commandList);
										activeSrvDraw = nullptr;
									}
								}
							}
							if (auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList))
								++st->depthWriteVersion;
							issueOneDraw(curDraw, curFromCallerIndirect, curCount, curStart, curBaseVertex, false);
						}
						if (coalescedDirectBatch)
							DX12ModRestoreOrderedDrawBatch(commandList, *coalescedDirectBatch);
						if (activeSrvApplied)
							DX12ModRestoreDrawSrvReplacement(commandList, &*srvStateSlot);
					}
					pos = scopeEnd - 1;
					continue;
				}

				if (!batch && orderedSrvPatches && HasPipelineScopeState(draw) &&
					canDirectDraw &&
					!draw.callerRootSignature &&
					draw.graphicsRootCbvPatches.empty() &&
					!(draw.streamOutputOverride && draw.streamOutputOverride->Any()) &&
					((draw.orderedSrvPatches && !draw.orderedSrvPatches->empty()) || !replacement.drawSrvPatches.empty())) {
					DX12IaReplacementDrawScope replacementDrawScope;
					const DX12CallerPipelineScope pipelineScope(commandList, draw);
					if (!(draw.requiresCallerPipeline && !pipelineScope)) {
						std::optional<DX12OrderedDrawBatch> scopedDirectBatch;
						scopedDirectBatch.emplace();
						const size_t singleIdx = index;
						DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::ScopedAttempts>();
						if (DX12PrepareDirectDrawRunForIndices(commandList, replacement,
								std::span<const size_t>(&singleIdx, 1),
								*scopedDirectBatch, draw.callerPipeline.Get(), true)) {
							DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::ScopedSuccess>();
							DX12ModBindOrderedDrawBatch(commandList, *scopedDirectBatch, 0);
							if (auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList))
								++st->depthWriteVersion;
							issueOneDraw(draw, fromCallerIndirect, count, start, baseVertex, false);
							DX12ModRestoreOrderedDrawBatch(commandList, *scopedDirectBatch);
							continue;
						}
						scopedDirectBatch.reset();
						if (!srvStateSlot)
							srvStateSlot.emplace();
						const bool scopedSrvApplied =
							DX12ModApplyOrderedDrawSrvReplacement(commandList, replacement, draw, &*srvStateSlot);
						if (!scopedSrvApplied)
							DX12ModFlushDrawSrvReplacement(commandList);
						if (auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList))
							++st->depthWriteVersion;
						issueOneDraw(draw, fromCallerIndirect, count, start, baseVertex, false);
						if (scopedSrvApplied)
							DX12ModRestoreDrawSrvReplacement(commandList, &*srvStateSlot);
					}
					continue;
				}

				bool drawSrvApplied = false;
				const bool rootCbvOnlyAugmented = draw.IsRootCbvOnlyAugmented();
				const bool augmentedHandlesSrvPatches =
					draw.callerRootSignature != nullptr && !rootCbvOnlyAugmented &&
					!DX12HuntActiveMarkingScope::Active();
				std::vector<DX12ModIaReplacement::DrawSrvTablePatch> mergedAugmentedSrvPatches;
				if (augmentedHandlesSrvPatches) {
					DX12ModFlushDrawSrvReplacement(commandList);
					if (orderedSrvPatches || !replacement.drawSrvPatches.empty()) {
						mergedAugmentedSrvPatches = replacement.drawSrvPatches;
						if (draw.orderedSrvPatches) {
							for (const auto &patch : *draw.orderedSrvPatches) {
								auto it = std::find_if(mergedAugmentedSrvPatches.begin(), mergedAugmentedSrvPatches.end(),
									[&](const auto &cand) {
										return cand.compute == patch.compute &&
											cand.binding.rootParameterIndex == patch.binding.rootParameterIndex &&
											cand.binding.descriptorOffset == patch.binding.descriptorOffset &&
											cand.binding.rootDescriptor == patch.binding.rootDescriptor;
									});
								if (it == mergedAugmentedSrvPatches.end())
									mergedAugmentedSrvPatches.push_back(patch);
								else
									*it = patch;
							}
						}
					}
				} else if (rootCbvOnlyAugmented) {
					DX12ModFlushDrawSrvReplacement(commandList);
				} else if (batch) {
					DX12ModBindOrderedDrawBatch(commandList, *batch, pos - batchFirstPos);
				} else if (orderedSrvPatches) {
					if (!srvStateSlot)
						srvStateSlot.emplace();
					drawSrvApplied = DX12ModApplyOrderedDrawSrvReplacement(commandList, replacement, draw, &*srvStateSlot);
					if (!drawSrvApplied)
						DX12ModFlushDrawSrvReplacement(commandList);
				}
				if (auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList))
					++st->depthWriteVersion;
				DX12IaReplacementDrawScope replacementDrawScope;
				const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> *activeSrvPatches =
					!mergedAugmentedSrvPatches.empty() ? &mergedAugmentedSrvPatches : nullptr;
				const bool deferAuxSrv = rootCbvOnlyAugmented && orderedSrvPatches &&
					DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) &&
					!DX12HuntActiveMarkingScope::Active() &&
					(!replacement.drawSrvPatches.empty() || (draw.orderedSrvPatches && !draw.orderedSrvPatches->empty()));
				DX12CallerPipelineScope pipelineScope(commandList, draw, D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, activeSrvPatches, deferAuxSrv);
				if (draw.requiresCallerPipeline && !pipelineScope) {
					if (drawSrvApplied)
						DX12ModRestoreDrawSrvReplacement(commandList, &*srvStateSlot);
					continue;
				}
				if (rootCbvOnlyAugmented && orderedSrvPatches && !DX12HuntActiveMarkingScope::Active()) {
					if (!srvStateSlot)
						srvStateSlot.emplace();
					drawSrvApplied = DX12ModApplyOrderedDrawSrvReplacement(commandList, replacement, draw, &*srvStateSlot);
					if (!drawSrvApplied)
						DX12ModFlushDrawSrvReplacement(commandList);
				}
				if (deferAuxSrv && !drawSrvApplied && !pipelineScope.BindDeferredAuxSrvsFallback(draw))
					continue;
				issueOneDraw(draw, fromCallerIndirect, count, start, baseVertex,
					batch && replacement.draws[order[batchFirstPos]].directBatchDrawCount != 0);
				if (drawSrvApplied) {
					DX12ModRestoreDrawSrvReplacement(commandList, &*srvStateSlot);
					if (rootCbvOnlyAugmented)
						DX12ModFlushDrawSrvReplacement(commandList);
				}
				if (batch && pos == batchLastPos) {
					DX12ModRestoreOrderedDrawBatch(commandList, *batch);
					batch.reset();
				}
			}
			if (batch) {
				DX12ModRestoreOrderedDrawBatch(commandList, *batch);
				batch.reset();
			}
		};

		static thread_local std::vector<size_t> tlSegIndices;
		static thread_local std::vector<size_t> tlOrder;
		static thread_local std::vector<size_t> tlSingleOrder;
		tlSegIndices.clear();
		tlOrder.clear();
		const auto flushSegment = [&]() {
			if (tlSegIndices.empty())
				return;
			BuildSegmentExecutionOrder(replacement, tlSegIndices, tlOrder);
			tlSegIndices.clear();
			executeOrderSlice(tlOrder, false, nullptr);
		};

		for (size_t index = first; index < last; ++index) {
			const auto &draw = replacement.draws[index];
			const bool fromCallerIndirect = draw.fromCaller && originalDraw &&
				originalDraw->indirectIssuer && *originalDraw->indirectIssuer;
			const bool isHardBarrier =
				draw.beforeOriginal != beforeOriginal ||
				draw.inlineCustomDraw != nullptr ||
				draw.deferToRenderPassEnd ||
				(draw.streamOutputOverride && draw.streamOutputOverride->Any()) ||
				draw.unbindRenderTargets ||
				draw.indirect != nullptr ||
				fromCallerIndirect ||
				draw.directBatchDrawCount != 0 ||
				draw.batchWithNext;
			if (isHardBarrier) {
				flushSegment();
				if (draw.beforeOriginal != beforeOriginal)
					continue;
				if (draw.directBatchDrawCount) {
					const size_t groupEnd = (std::min)(last, index + draw.directBatchDrawCount);
					tlSingleOrder.clear();
					for (size_t k = index; k < groupEnd; ++k)
						tlSingleOrder.push_back(k);
					size_t skipExtra = 0;
					executeOrderSlice(tlSingleOrder, true, &skipExtra);
					index += skipExtra;
					continue;
				}
				if (draw.batchWithNext && index + 1 < replacement.draws.size() &&
					(originalDraw || replacement.draws[index + 1].explicitInstances)) {
					tlSingleOrder.clear();
					tlSingleOrder.push_back(index);
					tlSingleOrder.push_back(index + 1);
					size_t skipExtra = 0;
					executeOrderSlice(tlSingleOrder, true, &skipExtra);
					index += skipExtra;
					continue;
				}
				tlSingleOrder.clear();
				tlSingleOrder.push_back(index);
				executeOrderSlice(tlSingleOrder, false, nullptr);
				continue;
			}
			if (!tlSegIndices.empty() &&
				replacement.draws[tlSegIndices.back()].iaOverride.get() != draw.iaOverride.get()) {
				flushSegment();
			}
			tlSegIndices.push_back(index);
		}
		flushSegment();
		if (activeIaOverride)
			RestoreIaOverrideViews(commandList, callbacks, *activeIaOverride, activeIa);
	}
};


class DX12IaReplacementBindingExecutor
{
public:
	ID3D12GraphicsCommandList *commandList = nullptr;
	const DX12IaReplacementExecutorCallbacks *callbacks = nullptr;

	DX12IaReplacementBindingExecutor() = default;

	DX12IaReplacementBindingExecutor(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaReplacementExecutorCallbacks &callbacks)
		: commandList(commandList),
		  callbacks(&callbacks)
	{
	}

	// Apply updates the live IA tracker as well as the native list. A later
	// restore and automatic draw counts need the game views captured before it.
	static void SaveViews(const DX12ActiveIaState &source, DX12ActiveIaState &saved)
	{
		saved.hasIndexBuffer = source.hasIndexBuffer;
		saved.indexBuffer = source.indexBuffer;
		std::copy_n(source.hasVertexBuffer, std::size(source.hasVertexBuffer), saved.hasVertexBuffer);
		std::copy_n(source.vertexBuffers, std::size(source.vertexBuffers), saved.vertexBuffers);
	}

	void SetIndex(const D3D12_INDEX_BUFFER_VIEW *view) const
	{
		DX12CommandListRuntime::RememberIndexBuffer(commandList, view);
		callbacks->setIndexBuffer(commandList, view);
	}

	void SetVertices(UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW *views) const
	{
		DX12CommandListRuntime::RememberVertexBuffers(commandList, start, count, views);
		callbacks->setVertexBuffers(commandList, start, count, views);
	}

	void Apply(const DX12ModIaReplacement &replacement) const
	{
		if (!commandList || !callbacks || replacement.hasPerDrawIaOverride)
			return;

		DX12IaReplacementDrawExecutor::ApplyUavIaBarriers(commandList, replacement.uavIaBarriers, true);

		if (replacement.hasIndexBuffer && callbacks->setIndexBuffer) {
			SetIndex(replacement.indexBuffer.BufferLocation ? &replacement.indexBuffer : nullptr);
		}

		if ((!replacement.vertexBuffers.empty() || replacement.nullVertexBufferMask != 0) && callbacks->setVertexBuffers) {
			const UINT count = static_cast<UINT>(replacement.vertexBuffers.size());
			UINT runStart = 0;
			while (runStart < count) {
				while (runStart < count &&
				       !DX12IaBufferViewUtils::IsVertexBufferBound(
					       replacement.vertexBuffers[runStart]))
					++runStart;
				if (runStart >= count)
					break;

				UINT runEnd = runStart + 1;
				while (runEnd < count &&
				       DX12IaBufferViewUtils::IsVertexBufferBound(
					       replacement.vertexBuffers[runEnd]))
					++runEnd;

				const UINT slot = replacement.vertexBufferStartSlot + runStart;
				const UINT runCount = runEnd - runStart;
				const D3D12_VERTEX_BUFFER_VIEW *views =
					replacement.vertexBuffers.data() + runStart;
				SetVertices(slot, runCount, views);
				runStart = runEnd;
			}
			for (uint32_t mask = replacement.nullVertexBufferMask; mask; mask &= mask - 1) {
				const UINT slot = static_cast<UINT>(std::countr_zero(mask));
				const D3D12_VERTEX_BUFFER_VIEW emptyView{};
				DX12CommandListRuntime::RememberVertexBuffers(commandList, slot, 1, &emptyView);
				callbacks->setVertexBuffers(commandList, slot, 1, &emptyView);
			}
		}
	}

	void Restore(
		const DX12ModIaReplacement &replacement,
		const DX12ActiveIaState &originalState) const
	{
		if (!commandList || !callbacks || replacement.hasPerDrawIaOverride)
			return;

		if (replacement.hasIndexBuffer && callbacks->setIndexBuffer) {
			SetIndex(originalState.hasIndexBuffer ? &originalState.indexBuffer : nullptr);
		}

		if ((!replacement.vertexBuffers.empty() || replacement.nullVertexBufferMask != 0) && callbacks->setVertexBuffers) {
			D3D12_VERTEX_BUFFER_VIEW restore[32] = {};
			const UINT start = replacement.vertexBufferStartSlot;
			const UINT count = static_cast<UINT>(replacement.vertexBuffers.size());
			if (count > 0) {
				for (UINT i = 0; i < count && start + i < ARRAYSIZE(originalState.vertexBuffers); ++i)
					restore[i] = originalState.hasVertexBuffer[start + i] ?
						originalState.vertexBuffers[start + i] : D3D12_VERTEX_BUFFER_VIEW();
				SetVertices(start, count, restore);
			}
			for (uint32_t mask = replacement.nullVertexBufferMask; mask; mask &= mask - 1) {
				const UINT slot = static_cast<UINT>(std::countr_zero(mask));
				if (slot >= ARRAYSIZE(originalState.vertexBuffers))
					continue;
				if (count > 0 && slot >= start && slot < start + count)
					continue;
				const D3D12_VERTEX_BUFFER_VIEW origView = originalState.hasVertexBuffer[slot] ?
					originalState.vertexBuffers[slot] : D3D12_VERTEX_BUFFER_VIEW();
				DX12CommandListRuntime::RememberVertexBuffers(commandList, slot, 1, &origView);
				callbacks->setVertexBuffers(commandList, slot, 1, &origView);
			}
		}

		DX12IaReplacementDrawExecutor::ApplyUavIaBarriers(commandList, replacement.uavIaBarriers, false);
	}
};


class DX12PreSkinIaRedirectUtils
{
public:
	static UINT ClampViewBytes(UINT64 byteWidth)
	{
		return byteWidth > static_cast<UINT64>(UINT_MAX)
			? UINT_MAX
			: static_cast<UINT>(byteWidth);
	}

	static void ApplyReadBarriers(
		ID3D12GraphicsCommandList *commandList,
		const DX12PreSkinOutputResizeBinding &binding)
	{
		if (!commandList || !binding.resizedResource)
			return;
		if (binding.uavBarrierPending) {
			D3D12_RESOURCE_BARRIER barrier = {};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			barrier.UAV.pResource = binding.resizedResource;
			commandList->ResourceBarrier(1, &barrier);
		}
		if (binding.transitionToVertex) {
			D3D12_RESOURCE_BARRIER barrier = {};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = binding.resizedResource;
			barrier.Transition.StateBefore = binding.stateBefore;
			barrier.Transition.StateAfter =
				D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			barrier.Transition.Subresource =
				D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			commandList->ResourceBarrier(1, &barrier);
		}
	}

	static UINT PreSkinRedirectNegCacheIndex(UINT64 gpuVa)
	{
		// Views sit on at least 16-byte, usually 256-byte, boundaries; folding
		// the low pointer bits in would just collide them.
		return static_cast<UINT>((gpuVa >> 8) &
			(DX12ActiveIaState::kPreSkinRedirectNegCacheSlots - 1));
	}

	static bool PreSkinRedirectNegCacheHit(
		const DX12ActiveIaState &ia,
		const D3D12_VERTEX_BUFFER_VIEW &view,
		UINT64 generation)
	{
		const DX12ActiveIaState::PreSkinRedirectNegativeEntry &entry =
			ia.preSkinRedirectNegCache[PreSkinRedirectNegCacheIndex(view.BufferLocation)];
		return entry.valid && entry.generation == generation &&
			entry.gpuVa == view.BufferLocation &&
			entry.size == view.SizeInBytes &&
			entry.stride == view.StrideInBytes;
	}

	static void PreSkinRedirectNegCacheStore(
		DX12ActiveIaState &ia,
		const D3D12_VERTEX_BUFFER_VIEW &view,
		UINT64 generation)
	{
		DX12ActiveIaState::PreSkinRedirectNegativeEntry &entry =
			ia.preSkinRedirectNegCache[PreSkinRedirectNegCacheIndex(view.BufferLocation)];
		entry.gpuVa = view.BufferLocation;
		entry.size = view.SizeInBytes;
		entry.stride = view.StrideInBytes;
		entry.generation = generation;
		entry.valid = true;
	}

	static void PreSkinRedirectNegCacheInvalidate(
		DX12ActiveIaState &ia,
		const D3D12_VERTEX_BUFFER_VIEW &view)
	{
		ia.preSkinRedirectNegCache[PreSkinRedirectNegCacheIndex(view.BufferLocation)]
			.valid = false;
	}

	static bool ExpandInPlaceVertexBufferView(
		const D3D12_VERTEX_BUFFER_VIEW &sourceView,
		D3D12_VERTEX_BUFFER_VIEW *expandedView,
		DX12BufferResourceSummary *preResolvedSummary = nullptr,
		bool *preResolvedAttempted = nullptr)
	{
		// DX11 derives the readable VB range from the buffer object, while DX12
		// freezes it in D3D12_VERTEX_BUFFER_VIEW::SizeInBytes. Creation-time
		// resource expansion therefore also needs this command-list-local view
		// expansion. Match the exact active PreSkin output and keep BufferLocation
		// unchanged: its resource identity carries the game's barriers and queue
		// ordering. Do not replace it with a copied buffer or a global GPU-VA map;
		// independently recorded shadow passes can otherwise consume another frame.
		if (!expandedView || !sourceView.BufferLocation || !sourceView.SizeInBytes)
			return false;
		// Resource-private expansion metadata is the durable proof here. The
		// current active-producer table is frame-local and may already have been
		// cleared by Present while this consumer list is still being recorded.
		if (!DX12ModNeedsPreSkinningUavProbe())
			return false;

		DX12BufferResourceSummary localSummary = {};
		DX12BufferResourceSummary &resource =
			preResolvedSummary ? *preResolvedSummary : localSummary;
		bool resolved = false;
		if (preResolvedAttempted && *preResolvedAttempted) {
			resolved = resource.resource != nullptr;
		} else {
			resolved = DX12ResolveBufferResourceByGpuVa(
				sourceView.BufferLocation, 1, &resource);
			if (preResolvedAttempted)
				*preResolvedAttempted = true;
		}
		if (!resolved ||
			!resource.hasResourceDesc ||
			resource.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
			resource.gpuVirtualAddress > sourceView.BufferLocation) {
			return false;
		}

		const UINT64 offset = sourceView.BufferLocation - resource.gpuVirtualAddress;
		UINT64 outputByteWidth = 0;
		DX12ModPreSkinProducerSummary producer;
		if (DX12ModFindActivePreSkinProducerForOutput(
				resource.resource, 0, sourceView.StrideInBytes, &producer)) {
			outputByteWidth = producer.outputByteWidth;
		}
		// The active-producer table is only a fast path. It is keyed by Mod
		// section, so a later frame can replace its output resource while an
		// earlier frame's command list is still being recorded. DLSS Frame
		// Generation and NVIDIA capture make that normal by increasing the number
		// of in-flight resources. Recover the VLR size from resource-local metadata
		// written when its UAV was expanded, matching DX11's buffer-local lifetime.
		if (!outputByteWidth) {
			DX12ModResolveExpandedPreSkinBufferWidth(
				resource.resource, sourceView.StrideInBytes, &outputByteWidth);
		}
		if (!outputByteWidth ||
			outputByteWidth > resource.resourceDesc.Width ||
			outputByteWidth <= offset)
			return false;

		const UINT expandedBytes = ClampViewBytes(outputByteWidth - offset);
		if (expandedBytes <= sourceView.SizeInBytes)
			return false;
		*expandedView = sourceView;
		expandedView->SizeInBytes = expandedBytes;
		return true;
	}

	static bool RedirectVertexBufferViews(
		ID3D12GraphicsCommandList *commandList,
		UINT startSlot,
		UINT count,
		const D3D12_VERTEX_BUFFER_VIEW *views,
		D3D12_VERTEX_BUFFER_VIEW *redirectedViews,
		UINT redirectedCapacity,
		DX12ActiveIaState *activeIa = nullptr,
		uint64_t *vb0ProducerTagOut = nullptr)
	{
		if (vb0ProducerTagOut)
			*vb0ProducerTagOut = 0;
		if (!views || !redirectedViews || !count || count > redirectedCapacity)
			return false;
		bool anyRedirected = false;
		for (UINT i = 0; i < count; ++i)
			redirectedViews[i] = views[i];
		// A negative lookup is valid only while both the fallback map and the
		// active producer set are unchanged. A new dispatch can make an existing
		// same-VA view expandable without changing the fallback-map generation.
		const UINT64 resizeGeneration =
			DX12ModGetPreSkinOutputResizeGeneration() ^
			(DX12ModGetPreSkinActiveGenerationFast() * 0x9e3779b97f4a7c15ull);
		for (UINT i = 0; i < count; ++i) {
			const D3D12_VERTEX_BUFFER_VIEW &sourceView = views[i];
			if (!sourceView.BufferLocation || !sourceView.SizeInBytes)
				continue;
			const UINT slot = startSlot + i;
			// View-keyed negative lookup first: that is the key the verdict
			// actually depends on, so it catches the repeats the per-slot
			// entries below cannot when the game moves a buffer between streams.
			if (activeIa &&
					PreSkinRedirectNegCacheHit(*activeIa, sourceView, resizeGeneration)) {
				DX12_PROF_COUNT("Rm.PreSkinRedirectViewNegHit");
				continue;
			}
			if (activeIa && slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
					activeIa->preSkinRedirectNegativeValid[slot] &&
					activeIa->preSkinRedirectNegativeGeneration[slot] ==
						resizeGeneration) {
				const D3D12_VERTEX_BUFFER_VIEW &cached =
					activeIa->preSkinRedirectNegativeSource[slot];
				if (cached.BufferLocation == sourceView.BufferLocation &&
						cached.SizeInBytes == sourceView.SizeInBytes &&
						cached.StrideInBytes == sourceView.StrideInBytes) {
					// Counted so the negative lookup's real hit rate is visible
					// instead of assumed: the entry is keyed per slot and gated on
					// a generation that moves when the active producer set changes,
					// and a miss costs a resource resolve plus two table walks.
					DX12_PROF_COUNT("Rm.PreSkinRedirectNegHit");
					continue;
				}
			}
			DX12_PROF_COUNT("Rm.PreSkinRedirectNegMiss");
			DX12BufferResourceSummary resolvedSource = {};
			bool resolvedSourceAttempted = false;
			if (ExpandInPlaceVertexBufferView(
					sourceView, &redirectedViews[i],
					&resolvedSource, &resolvedSourceAttempted)) {
				if (activeIa) {
					if (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
						activeIa->preSkinRedirectNegativeValid[slot] = false;
					PreSkinRedirectNegCacheInvalidate(*activeIa, sourceView);
				}
				anyRedirected = true;
				continue;
			}
			DX12PreSkinOutputResizeBinding binding;
			if (!DX12ModResolvePreSkinOutputResizeByGpuVaWithSummary(
				    commandList, sourceView.BufferLocation,
				    resolvedSourceAttempted ? &resolvedSource : nullptr,
				    resolvedSourceAttempted, &binding)) {
				if (activeIa) {
					if (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
						activeIa->preSkinRedirectNegativeValid[slot] = true;
						activeIa->preSkinRedirectNegativeGeneration[slot] =
							resizeGeneration;
						activeIa->preSkinRedirectNegativeSource[slot] = sourceView;
					}
					PreSkinRedirectNegCacheStore(
						*activeIa, sourceView, resizeGeneration);
				}
				continue;
			}
			// The VA may resolve into the pre-skin output range while this
			// slot is a DIFFERENT stream packed inside the same resource
			// (e.g. texcoords/normals beyond the producer UAV view). Only
			// redirect views whose stride matches the pre-skin output layout;
			// anything else must keep reading the original buffer.
			if (binding.stride && sourceView.StrideInBytes &&
			    binding.stride != sourceView.StrideInBytes) {
				if (activeIa) {
					if (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
						activeIa->preSkinRedirectNegativeValid[slot] = true;
						activeIa->preSkinRedirectNegativeGeneration[slot] =
							resizeGeneration;
						activeIa->preSkinRedirectNegativeSource[slot] = sourceView;
					}
					PreSkinRedirectNegCacheStore(
						*activeIa, sourceView, resizeGeneration);
				}
				continue;
			}
			const UINT64 availableBytes =
				binding.resizedByteWidth > binding.sourceOffset
					? binding.resizedByteWidth - binding.sourceOffset
					: 0;
			if (!availableBytes) {
				continue;
			}
			if (activeIa) {
				if (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
					activeIa->preSkinRedirectNegativeValid[slot] = false;
				PreSkinRedirectNegCacheInvalidate(*activeIa, sourceView);
			}
			if (binding.resizedGpuVa == binding.originalGpuVa &&
				binding.resizedByteWidth == binding.originalByteWidth &&
				binding.stride == 0) {
				if (slot == 0 && vb0ProducerTagOut)
					*vb0ProducerTagOut = binding.producerTag;
				continue;
			}
			const UINT64 redirectedGpuVa =
				binding.resizedGpuVa + binding.sourceOffset;
			ApplyReadBarriers(commandList, binding);
			redirectedViews[i].BufferLocation = redirectedGpuVa;
			redirectedViews[i].SizeInBytes = ClampViewBytes(availableBytes);
			if (!redirectedViews[i].StrideInBytes && binding.stride)
				redirectedViews[i].StrideInBytes = binding.stride;
			if (slot == 0 && vb0ProducerTagOut)
				*vb0ProducerTagOut = binding.producerTag;
			anyRedirected = true;
		}
		return anyRedirected;
	}

	static bool ReplayActiveVertexBuffers(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		DX12ActiveIaState *activeIa)
	{
		if (!commandList || !callbacks.setVertexBuffers || !activeIa)
			return false;
		bool replayedAny = false;
		UINT slot = 0;
		while (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
			while (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
			       !activeIa->hasVertexBuffer[slot])
				++slot;
			if (slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
				break;
			const UINT runStart = slot;
			while (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
			       activeIa->hasVertexBuffer[slot])
				++slot;
			const UINT runCount = slot - runStart;
			D3D12_VERTEX_BUFFER_VIEW redirected[
				D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
			uint64_t replayedVb0Tag = 0;
			const bool redirectedAny = RedirectVertexBufferViews(
				    commandList,
				    runStart,
				    runCount,
				    activeIa->vertexBuffers + runStart,
				    redirected,
				    D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT,
				    activeIa,
				    runStart == 0 ? &replayedVb0Tag : nullptr);
			if (runStart == 0 && replayedVb0Tag != 0)
				activeIa->vb0PreSkinProducerTag = replayedVb0Tag;
			if (!redirectedAny)
				continue;
			for (UINT i = 0; i < runCount; ++i)
				activeIa->vertexBuffers[runStart + i] = redirected[i];
			DX12CommandListRuntime::RememberVertexBuffers(
				commandList, runStart, runCount, redirected);
			callbacks.setVertexBuffers(
				commandList, runStart, runCount, redirected);
			replayedAny = true;
		}
		return replayedAny;
	}

	// Plan fix F: pre-skin IA replay gate. ReplayActiveVertexBuffers (GPUVA
	// lookups + IASet) only needs to run once per output-resize/active
	// generation per command list; further matching draws reuse the already
	// replayed views. The IA view fingerprint guards against game rebinds
	// between replays (rebinding identical views keeps the same fingerprint,
	// while iaEpoch bumped on every rebind and defeated the gate). The gate
	// state lives on the real runtimeState->ia (not the per-call redirectedIa
	// copy the replay itself works on).
	static UINT64 ComputeIaViewFingerprint(const DX12ActiveIaState &ia)
	{
		UINT64 fp = 0x84222325a9582d75ull;
		auto mix = [&fp](UINT64 value) {
			fp ^= value + 0x9e3779b97f4a7c15ull + (fp << 6) + (fp >> 2);
		};
		mix(ia.hasIndexBuffer ? 0x7f4a7c15ull : 0x51afd7edull);
		if (ia.hasIndexBuffer) {
			mix(ia.indexBuffer.BufferLocation);
			mix(ia.indexBuffer.SizeInBytes);
			mix(ia.indexBuffer.Format);
		}
		for (UINT slot = 0; slot < ARRAYSIZE(ia.vertexBuffers); ++slot) {
			if (!ia.hasVertexBuffer[slot])
				continue;
			mix(static_cast<UINT64>(slot + 1));
			mix(ia.vertexBuffers[slot].BufferLocation);
			mix(ia.vertexBuffers[slot].SizeInBytes);
			mix(ia.vertexBuffers[slot].StrideInBytes);
		}
		return fp ? fp : 1;
	}

	static bool ReplayActiveVertexBuffersGated(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		DX12ActiveIaState *redirectedIa,
		const DX12SimulateContext *runtimeState)
	{
		if (!runtimeState)
			return false;
		DX12SimulateContext *mutableState =
			const_cast<DX12SimulateContext*>(runtimeState);
		const UINT64 replayGeneration = DX12ModGetPreSkinOutputResizeGeneration() ^
			(DX12ModGetPreSkinActiveGenerationFast() * 0x9e3779b97f4a7c15ull);
		DX12ActiveIaState &liveIa = mutableState->ia;
		if (liveIa.preSkinReplayApplied &&
		    liveIa.preSkinReplayGeneration == replayGeneration &&
		    liveIa.preSkinReplayIaFingerprint ==
		    	ComputeIaViewFingerprint(liveIa)) {
			return false;
		}
		const bool replayed = ReplayActiveVertexBuffers(
			commandList, callbacks, redirectedIa);
		// The replay wrote its per-slot "no redirect needed" verdicts into the
		// working copy, which ApplyAndExecute discards when it returns - so the
		// negative cache never survived past the first draw of the frame, and
		// every frame's first matching draw re-ran the full 32-slot lookup
		// chain (~0.4-0.8ms/frame, measured). Mirror the verdicts back onto
		// the live state; Reset preserves them (view-keyed, generation-guarded),
		// so the next frame's replay hits them.
		for (UINT slot = 0;
		     slot < ARRAYSIZE(liveIa.preSkinRedirectNegativeValid); ++slot) {
			liveIa.preSkinRedirectNegativeValid[slot] =
				redirectedIa->preSkinRedirectNegativeValid[slot];
			liveIa.preSkinRedirectNegativeGeneration[slot] =
				redirectedIa->preSkinRedirectNegativeGeneration[slot];
			liveIa.preSkinRedirectNegativeSource[slot] =
				redirectedIa->preSkinRedirectNegativeSource[slot];
		}
		// Same reason as above for the view-keyed table: the replay's verdicts
		// are recorded on the working copy, which ApplyAndExecute discards.
		for (UINT index = 0;
		     index < DX12ActiveIaState::kPreSkinRedirectNegCacheSlots; ++index) {
			liveIa.preSkinRedirectNegCache[index] =
				redirectedIa->preSkinRedirectNegCache[index];
		}
		if (redirectedIa && redirectedIa->vb0PreSkinProducerTag != liveIa.vb0PreSkinProducerTag) {
			liveIa.vb0PreSkinProducerTag = redirectedIa->vb0PreSkinProducerTag;
			++mutableState->iaEpoch;
		}
		liveIa.preSkinReplayApplied = true;
		liveIa.preSkinReplayGeneration = replayGeneration;
		// Replay updates liveIa to the redirected views, so the stored
		// fingerprint must reflect the post-replay state or the gate never
		// hits on the next matching draw.
		liveIa.preSkinReplayIaFingerprint =
			ComputeIaViewFingerprint(liveIa);
		return replayed;
	}
};


class DX12PsoDrawFastRejectKey
{
public:
	ID3D12PipelineState *pipelineState = nullptr;
	UINT64 reloadGeneration = 0;
	UINT64 retirementVersion = 0;
	UINT64 preSkinGeneration = 0;
	UINT64 targetPlanFingerprint = 0;
	UINT64 iaFingerprint = 0;
	uint32_t fingerprintKind = 0;
	unsigned explicitStages = 0;
	bool indexed = false;
	uint32_t vertexCount = 0;
	uint32_t indexCount = 0;
	uint32_t instanceCount = 0;
	uint32_t firstVertex = 0;
	uint32_t firstIndex = 0;
	INT baseVertex = 0;
	uint32_t firstInstance = 0;

	bool operator==(const DX12PsoDrawFastRejectKey &other) const
	{
		return pipelineState == other.pipelineState &&
			reloadGeneration == other.reloadGeneration &&
			retirementVersion == other.retirementVersion &&
			preSkinGeneration == other.preSkinGeneration &&
			targetPlanFingerprint == other.targetPlanFingerprint &&
			iaFingerprint == other.iaFingerprint &&
			fingerprintKind == other.fingerprintKind && explicitStages == other.explicitStages &&
			indexed == other.indexed &&
			vertexCount == other.vertexCount &&
			indexCount == other.indexCount &&
			instanceCount == other.instanceCount &&
			firstVertex == other.firstVertex &&
			firstIndex == other.firstIndex &&
			baseVertex == other.baseVertex &&
			firstInstance == other.firstInstance;
	}
};

class DX12PsoDrawFastRejectKeyHash
{
public:
	static size_t Mix(size_t hash, UINT64 value)
	{
		hash ^= static_cast<size_t>(value) + 0x9e3779b97f4a7c15ull +
			(hash << 6) + (hash >> 2);
		return hash;
	}

	size_t operator()(const DX12PsoDrawFastRejectKey &key) const
	{
		size_t hash = reinterpret_cast<size_t>(key.pipelineState);
		hash = Mix(hash, key.reloadGeneration);
		hash = Mix(hash, key.preSkinGeneration);
		hash = Mix(hash, key.retirementVersion);
		hash = Mix(hash, key.targetPlanFingerprint);
		hash = Mix(hash, key.iaFingerprint);
		hash = Mix(hash, key.fingerprintKind | (UINT64{key.explicitStages} << 32));
		hash = Mix(hash, key.indexed ? 1 : 0);
		hash = Mix(hash, key.vertexCount);
		hash = Mix(hash, key.indexCount);
		hash = Mix(hash, key.instanceCount);
		hash = Mix(hash, key.firstVertex);
		hash = Mix(hash, key.firstIndex);
		hash = Mix(hash, static_cast<UINT64>(static_cast<INT64>(key.baseVertex)));
		hash = Mix(hash, key.firstInstance);
		return hash;
	}
};

class DX12IaReplacementExecutor
{
public:
	class PsoDrawFastRejectThreadCache
	{
	public:
		class Entry
		{
		public:
			bool valid = false;
			DX12PsoDrawFastRejectKey key;
		};

		static constexpr size_t SlotCount = 256;
		std::array<Entry, SlotCount> entries;

		static size_t Slot(const DX12PsoDrawFastRejectKey &key)
		{
			return DX12PsoDrawFastRejectKeyHash()(key) & (SlotCount - 1);
		}
	};

	inline static thread_local PsoDrawFastRejectThreadCache s_psoDrawFastRejectCache;

	static bool TryLoadResolvedIaHashBuild(
		DX12SimulateContextDrawTemplate::CachedIaHashBuildEntry *entry,
		const DX12IaHashStateCacheKey &key,
		const DX12IaHashState **state,
		bool *hasIaHashState)
	{
		if (!entry || !entry->valid || !state || !hasIaHashState)
			return false;
		if (!(entry->key == key))
			return false;
		*state = &entry->state;
		*hasIaHashState = entry->hasState;
		return true;
	}

	static void StoreResolvedIaHashBuild(
		DX12SimulateContextDrawTemplate::CachedIaHashBuildEntry *entry,
		const DX12IaHashStateCacheKey &key,
		bool hasIaHashState,
		const DX12IaHashState &state)
	{
		if (!entry)
			return;
		entry->valid = true;
		entry->hasState = hasIaHashState;
		entry->key = key;
		entry->state = state;
	}

	static size_t DirectIaCandidateTag(
		const DX12IaHashStateCacheKey &iaKey,
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage)
	{
		size_t hash = DX12IaHashStateCacheKeyHash()(iaKey);
		hash = DX12IaHashStateCacheKeyHash::Combine(
			hash, CanonicalInstanceCount(draw, usage));
		hash = DX12IaHashStateCacheKeyHash::Combine(
			hash, CanonicalFirstInstance(draw, usage));
		return hash;
	}

	static bool TryLoadDirectIaCandidate(
		DX12SimulateContextDrawTemplate *templateState,
		const DX12IaHashStateCacheKey &iaKey,
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage,
		bool *hasCandidate)
	{
		if (!templateState || !hasCandidate)
			return false;
		DX12SimulateContextDrawTemplate::DirectIaCandidateCache::Entries *entries =
			templateState->directIaCandidateCache.entries.get();
		if (!entries)
			return false;
		const UINT instanceCount = CanonicalInstanceCount(draw, usage);
		const UINT firstInstance = CanonicalFirstInstance(draw, usage);
		const size_t tag = DirectIaCandidateTag(iaKey, draw, usage);
		const size_t setBase =
			(tag & (DX12SimulateContextDrawTemplate::DirectIaCandidateSetCount - 1)) *
			DX12SimulateContextDrawTemplate::DirectIaCandidateWayCount;
		for (size_t way = 0;
			 way < DX12SimulateContextDrawTemplate::DirectIaCandidateWayCount;
			 ++way) {
			DX12SimulateContextDrawTemplate::DirectIaCandidateEntry &entry =
				(*entries)[setBase + way];
			if (!entry.valid || entry.tag != tag || !(entry.iaKey == iaKey) ||
				entry.instanceCount != instanceCount ||
				entry.firstInstance != firstInstance)
				continue;
			entry.age = ++templateState->directIaCandidateCache.clock;
			*hasCandidate = entry.hasCandidate;
			return true;
		}
		return false;
	}

	static bool StoreDirectIaCandidate(
		DX12SimulateContextDrawTemplate *templateState,
		const DX12IaHashStateCacheKey &iaKey,
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage,
		bool hasCandidate)
	{
		if (!templateState)
			return false;
		DX12SimulateContextDrawTemplate::DirectIaCandidateCache::Entries *entries =
			templateState->directIaCandidateCache.EnsureEntries();
		if (!entries)
			return false;
		const UINT instanceCount = CanonicalInstanceCount(draw, usage);
		const UINT firstInstance = CanonicalFirstInstance(draw, usage);
		const size_t tag = DirectIaCandidateTag(iaKey, draw, usage);
		const size_t setBase =
			(tag & (DX12SimulateContextDrawTemplate::DirectIaCandidateSetCount - 1)) *
			DX12SimulateContextDrawTemplate::DirectIaCandidateWayCount;
		DX12SimulateContextDrawTemplate::DirectIaCandidateEntry *target = nullptr;
		for (size_t way = 0;
			 way < DX12SimulateContextDrawTemplate::DirectIaCandidateWayCount;
			 ++way) {
			DX12SimulateContextDrawTemplate::DirectIaCandidateEntry &entry =
				(*entries)[setBase + way];
			if (entry.valid && entry.tag == tag && entry.iaKey == iaKey &&
				entry.instanceCount == instanceCount &&
				entry.firstInstance == firstInstance) {
				target = &entry;
				break;
			}
			if (!target || !entry.valid || entry.age < target->age)
				target = &entry;
			if (!entry.valid)
				break;
		}
		if (!target)
			return false;
		DX12SimulateContextDrawTemplate::DirectIaCandidateEntry &entry = *target;
		const bool evicted = entry.valid &&
			(!(entry.iaKey == iaKey) ||
			 entry.instanceCount != instanceCount ||
			 entry.firstInstance != firstInstance);
		entry.valid = true;
		entry.hasCandidate = hasCandidate;
		entry.age = ++templateState->directIaCandidateCache.clock;
		entry.tag = tag;
		entry.iaKey = iaKey;
		entry.instanceCount = instanceCount;
		entry.firstInstance = firstInstance;
		return evicted;
	}

	static size_t ResidentNegativeSlot(const DX12IaDrawInvocation &draw)
	{
		UINT64 key = draw.indexed ? 0x9e3779b97f4a7c15ull : 0xc4ceb9fe1a85ec53ull;
		key = DX12IaHashStateCacheKeyHash::Combine(key, draw.vertexCount);
		key = DX12IaHashStateCacheKeyHash::Combine(key, draw.indexCount);
		key = DX12IaHashStateCacheKeyHash::Combine(key, draw.instanceCount);
		key = DX12IaHashStateCacheKeyHash::Combine(key, draw.firstVertex);
		key = DX12IaHashStateCacheKeyHash::Combine(key, draw.firstIndex);
		key = DX12IaHashStateCacheKeyHash::Combine(
			key, static_cast<UINT64>(static_cast<INT64>(draw.baseVertex)));
		key = DX12IaHashStateCacheKeyHash::Combine(key, draw.firstInstance);
		return static_cast<size_t>(key &
			(DX12SimulateContextDrawTemplate::ResidentDrawNegativeEntryCount - 1));
	}

	static UINT CanonicalVertexCount(
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage)
	{
		return usage.useVertexCount ? draw.vertexCount : 0;
	}

	static UINT CanonicalIndexCount(
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage)
	{
		return usage.useIndexCount ? draw.indexCount : 0;
	}

	static UINT CanonicalInstanceCount(
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage)
	{
		return usage.useInstanceCount ? draw.instanceCount : 0;
	}

	static UINT CanonicalFirstVertex(
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage)
	{
		return usage.useFirstVertex ? draw.firstVertex : 0;
	}

	static UINT CanonicalFirstIndex(
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage)
	{
		return usage.useFirstIndex ? draw.firstIndex : 0;
	}

	static UINT CanonicalFirstInstance(
		const DX12IaDrawInvocation &draw,
		const DX12DrawMatchUsage &usage)
	{
		return usage.useFirstInstance ? draw.firstInstance : 0;
	}

	static bool MatchesResidentNegative(
		const DX12ResidentDrawNegativeEntry &entry,
		const DX12SimulateContext &state,
		const DX12CompiledDrawDecision &decision,
		UINT64 preSkinGeneration,
		UINT64 contentGeneration,
		UINT64 resolveGeneration,
		UINT64 graphicsDescriptorQuerySerial,
		ID3D12DescriptorHeap *graphicsDescriptorHeap,
		UINT64 graphicsDescriptorHeapVersion,
		const DX12IaDrawInvocation &draw)
	{
		const DX12DrawMatchUsage &usage = decision.directTargetDrawMatchUsage;
		return entry.valid && entry.pipelineState == state.pipelineState && entry.explicitStages == decision.explicitStages &&
			entry.reloadGeneration == decision.reloadGeneration &&
			entry.preSkinGeneration == preSkinGeneration &&
			entry.contentGeneration == contentGeneration &&
			entry.resolveGeneration == resolveGeneration &&
			entry.iaEpoch == state.iaEpoch &&
			entry.graphicsDescriptorQuerySerial == graphicsDescriptorQuerySerial &&
			entry.graphicsDescriptorHeap == graphicsDescriptorHeap &&
			entry.graphicsDescriptorHeapVersion == graphicsDescriptorHeapVersion &&
			entry.targetPlanFingerprint == decision.directTargetPlan.Fingerprint() &&
			entry.indexed == draw.indexed &&
			entry.vertexCount == CanonicalVertexCount(draw, usage) &&
			entry.indexCount == CanonicalIndexCount(draw, usage) &&
			entry.instanceCount == CanonicalInstanceCount(draw, usage) &&
			entry.firstVertex == CanonicalFirstVertex(draw, usage) &&
			entry.firstIndex == CanonicalFirstIndex(draw, usage) &&
			entry.baseVertex == draw.baseVertex &&
			entry.firstInstance == CanonicalFirstInstance(draw, usage);
	}

	static bool TryFindResidentNegative(
		DX12SimulateContext *state,
		const DX12CompiledDrawDecision &decision,
		UINT64 preSkinGeneration,
		UINT64 contentGeneration,
		UINT64 resolveGeneration,
		UINT64 graphicsDescriptorQuerySerial,
		ID3D12DescriptorHeap *graphicsDescriptorHeap,
		UINT64 graphicsDescriptorHeapVersion,
		const DX12IaDrawInvocation &draw)
	{
		if (!state)
			return false;
		const DX12ResidentDrawNegativeEntry &entry =
			state->resolvedDraw.residentDrawNegativeCache[ResidentNegativeSlot(draw)];
		return MatchesResidentNegative(
			entry, *state, decision, preSkinGeneration,
			contentGeneration, resolveGeneration,
			graphicsDescriptorQuerySerial, graphicsDescriptorHeap,
			graphicsDescriptorHeapVersion, draw);
	}

	static void StoreResidentNegative(
		DX12SimulateContext *state,
		const DX12CompiledDrawDecision &decision,
		UINT64 preSkinGeneration,
		UINT64 contentGeneration,
		UINT64 resolveGeneration,
		UINT64 graphicsDescriptorQuerySerial,
		ID3D12DescriptorHeap *graphicsDescriptorHeap,
		UINT64 graphicsDescriptorHeapVersion,
		const DX12IaDrawInvocation &draw)
	{
		DX12ResidentDrawNegativeEntry &entry =
			state->resolvedDraw.residentDrawNegativeCache[ResidentNegativeSlot(draw)];
		const DX12DrawMatchUsage &usage = decision.directTargetDrawMatchUsage;
		entry.pipelineState = state->pipelineState;
		entry.explicitStages = decision.explicitStages;
		entry.reloadGeneration = decision.reloadGeneration;
		entry.preSkinGeneration = preSkinGeneration;
		entry.contentGeneration = contentGeneration;
		entry.resolveGeneration = resolveGeneration;
		entry.iaEpoch = state->iaEpoch;
		entry.graphicsDescriptorQuerySerial = graphicsDescriptorQuerySerial;
		entry.graphicsDescriptorHeap = graphicsDescriptorHeap;
		entry.graphicsDescriptorHeapVersion = graphicsDescriptorHeapVersion;
		entry.targetPlanFingerprint = decision.directTargetPlan.Fingerprint();
		entry.vertexCount = CanonicalVertexCount(draw, usage);
		entry.indexCount = CanonicalIndexCount(draw, usage);
		entry.instanceCount = CanonicalInstanceCount(draw, usage);
		entry.firstVertex = CanonicalFirstVertex(draw, usage);
		entry.firstIndex = CanonicalFirstIndex(draw, usage);
		entry.baseVertex = draw.baseVertex;
		entry.firstInstance = CanonicalFirstInstance(draw, usage);
		entry.indexed = draw.indexed;
		entry.valid = true;
	}

	static UINT64 MixCheapValue(UINT64 key, UINT64 value)
	{
		key ^= value + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
		key ^= key >> 33;
		key *= 0xff51afd7ed558ccdull;
		return key;
	}

	static DX12PsoDrawFastRejectKey MakeDrawFastRejectKey(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		UINT64 preSkinGeneration,
		const DX12IaHashTargetPlan &targetPlan,
		const DX12DrawMatchUsage &usage,
		UINT64 iaFingerprint,
		uint32_t fingerprintKind,
		const DX12IaDrawInvocation &draw)
	{
		DX12PsoDrawFastRejectKey key;
		key.pipelineState = pipelineState;
		key.retirementVersion = DX12PipelineRetirementVersion();
		key.reloadGeneration = reloadGeneration;
		key.preSkinGeneration = preSkinGeneration;
		key.targetPlanFingerprint = targetPlan.Fingerprint();
		key.iaFingerprint = iaFingerprint;
		key.fingerprintKind = fingerprintKind;
		key.indexed = draw.indexed;
		key.vertexCount = CanonicalVertexCount(draw, usage);
		key.indexCount = CanonicalIndexCount(draw, usage);
		key.instanceCount = CanonicalInstanceCount(draw, usage);
		key.firstVertex = CanonicalFirstVertex(draw, usage);
		key.firstIndex = CanonicalFirstIndex(draw, usage);
		key.baseVertex = draw.baseVertex;
		key.firstInstance = CanonicalFirstInstance(draw, usage);
		return key;
	}

	static DX12PsoDrawFastRejectKey MakePsoIaNegativeKey(
		ID3D12PipelineState *pipelineState,
		UINT64 reloadGeneration,
		UINT64 preSkinGeneration,
		const DX12IaHashTargetPlan &targetPlan,
		const DX12DrawMatchUsage &usage,
		const DX12IaHashState &iaState,
		const DX12IaDrawInvocation &draw)
	{
		UINT64 fingerprint = 0x4a2d8b31c6e9075full;
		fingerprint = MixCheapValue(fingerprint, iaState.hasIndexBuffer ? 1ull : 0ull);
		if (iaState.hasIndexBuffer) {
			fingerprint = MixCheapValue(fingerprint, iaState.indexHash);
			fingerprint = MixCheapValue(fingerprint, iaState.indexView.BufferLocation);
			fingerprint = MixCheapValue(fingerprint, iaState.indexView.SizeInBytes);
			fingerprint = MixCheapValue(
				fingerprint, static_cast<UINT64>(iaState.indexView.Format));
		}
		for (const DX12IaBufferHash &buffer : iaState.vertexBuffers) {
			fingerprint = MixCheapValue(fingerprint, static_cast<UINT64>(buffer.slot));
			fingerprint = MixCheapValue(fingerprint, buffer.hash);
			fingerprint = MixCheapValue(fingerprint, buffer.vertexView.BufferLocation);
			fingerprint = MixCheapValue(fingerprint, buffer.vertexView.SizeInBytes);
			fingerprint = MixCheapValue(fingerprint, buffer.vertexView.StrideInBytes);
		}
		return MakeDrawFastRejectKey(
			pipelineState, reloadGeneration, preSkinGeneration,
			targetPlan, usage, fingerprint, 1, draw);
	}

	static bool TryFindPsoDrawFastReject(const DX12PsoDrawFastRejectKey &key)
	{
		const PsoDrawFastRejectThreadCache::Entry &entry =
			s_psoDrawFastRejectCache.entries[
				PsoDrawFastRejectThreadCache::Slot(key)];
		return entry.valid && entry.key == key;
	}

	static bool HasAnyDirectTextureOverrideCheckTarget(
		const DX12ActiveIaState &ia,
		const DX12IaHashTargetPlan &targetPlan,
		bool indexed)
	{
		if (!targetPlan.hasTextureOverrideChecks)
			return false;
		if (targetPlan.requireAllIaBuffers)
			return true;
		if (targetPlan.hasDescriptorTargets)
			return true;
		if (targetPlan.RequiresIndexBuffer(indexed) && ia.hasIndexBuffer)
			return true;
		for (UINT slot = 0; slot < ARRAYSIZE(ia.vertexBuffers); ++slot) {
			if (targetPlan.RequiresVertexBuffer(slot) && ia.hasVertexBuffer[slot])
				return true;
		}
		return false;
	}

	static bool HasAnyIaTextureOverrideCheckTarget(
		const DX12ActiveIaState &ia,
		const DX12IaHashTargetPlan &targetPlan,
		bool indexed)
	{
		if (!targetPlan.hasTextureOverrideChecks ||
			!targetPlan.HasIaTargets()) {
			return false;
		}
		if (targetPlan.requireAllIaBuffers)
			return true;
		if (targetPlan.RequiresIndexBuffer(indexed) && ia.hasIndexBuffer)
			return true;
		for (UINT slot = 0; slot < ARRAYSIZE(ia.vertexBuffers); ++slot) {
			if (targetPlan.RequiresVertexBuffer(slot) && ia.hasVertexBuffer[slot])
				return true;
		}
		return false;
	}

	static bool HasCachedIaTextureOverrideCheckTarget(
		DX12SimulateContext *runtimeState,
		const DX12IaHashTargetPlan &targetPlan,
		bool indexed,
		bool directCheck)
	{
		if (!runtimeState)
			return false;
		DX12SimulateContextDrawTemplate::IaTargetPresenceEntry *entry =
			directCheck ?
				&runtimeState->resolvedDraw.directIaTargetPresence :
				&runtimeState->resolvedDraw.fullIaTargetPresence;
		const UINT64 fingerprint = targetPlan.Fingerprint();
		if (entry->valid &&
			entry->iaEpoch == runtimeState->iaEpoch &&
			entry->targetPlanFingerprint == fingerprint &&
			entry->indexed == indexed) {
			return entry->hasTarget;
		}

		const bool hasTarget = directCheck ?
			HasAnyDirectTextureOverrideCheckTarget(
				runtimeState->ia, targetPlan, indexed) :
			HasAnyIaTextureOverrideCheckTarget(
				runtimeState->ia, targetPlan, indexed);
		entry->valid = true;
		entry->hasTarget = hasTarget;
		entry->iaEpoch = runtimeState->iaEpoch;
		entry->targetPlanFingerprint = fingerprint;
		entry->indexed = indexed;
		return hasTarget;
	}

	static void StorePsoDrawFastReject(const DX12PsoDrawFastRejectKey &key)
	{
		PsoDrawFastRejectThreadCache::Entry &entry =
			s_psoDrawFastRejectCache.entries[
				PsoDrawFastRejectThreadCache::Slot(key)];
		entry.key = key;
		entry.valid = true;
	}


	static void ClearPsoDrawFastRejectCache()
	{
		s_psoDrawFastRejectCache.entries = {};
	}

	static bool ExecutePresent(
		ID3D12GraphicsCommandList *commandList,
		const DX12SimulateContext &runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks)
	{
		DX12MarkStage("execute_present_enter");
		// Both call sites run this for every draw while a [Present] mod is
		// armed, but only the first draw of a frame can actually execute the
		// [Present] list (DX12ModPreparePresentReplacement claims the frame with
		// a compare-exchange). Bail out before constructing `replacement`: it
		// embeds a zero-initialized draw-SRV binding snapshot, so the no-op draws
		// would otherwise memset that on every single draw of the frame.
		if (!DX12ModPresentReplacementPendingForCurrentPresent())
			return false;
		// Flushed breadcrumb on purpose (see the caller): this is the one call
		// per frame that goes on to run the [Present] list.
		DX12_LOG_FLUSH_DEBUG("DX12PresentDiag", "event=execute_present_enter");
		DX12ModIaReplacement replacement;
		if (!DX12ModPreparePresentReplacement(commandList, &replacement))
			return false;

		const DX12ActiveIaState originalIa = runtimeState.ia;
		DX12IaReplacementBindingExecutor bindingExecutor(commandList, callbacks);
		DX12IaReplacementDrawExecutor drawExecutor(commandList, callbacks);
		bindingExecutor.Apply(replacement);
		DX12ModApplyDrawSrvReplacement(commandList, &replacement, false);
		drawExecutor.ExecuteReplacementDraws(replacement, originalIa, nullptr);
		// Custom shader element draws recorded from the [Present] command
		// list: parked for the Present-time overlay submission (the DX11
		// [Present] semantic is "after the game's rendering, before
		// Present", which a game command list recorded at frame start can
		// never satisfy). See DX12PresentOverlayCompose.
		DX12ModQueuePresentCustomElements(commandList, &replacement);
		bindingExecutor.Restore(replacement, originalIa);
		DX12ModRestoreDrawSrvReplacement(commandList, &replacement);
		return true;
	}

	static void ExecutePendingPresentBeforeFastReject(
		ID3D12GraphicsCommandList *commandList,
		const DX12SimulateContext *runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		UINT64 flagsWord = DX12HotPathState::HookWorkFlags)
	{
		DX12MarkStage("pending_present_check");
		if (!commandList || !runtimeState ||
			!(flagsWord & DX12HotPathState::FLAG_PRESENT_REPLACEMENT) ||
			!DX12ModPresentReplacementPendingForCurrentPresent())
			return;

		// FieldsFlush on purpose: if the present replacement deadlocks the
		// recording thread, its TLS-buffered Fields lines never publish and
		// the trail would end exactly here without a trace.
		DX12_LOG_FLUSH_DEBUG("DX12PresentDiag", "event=pending_execute");
		// Present replacement is frame-scoped and must be recorded before a
		// resident draw can be fast-forwarded. Do only this small one-time
		// operation here; the draw itself can still use the resident fast path.
		ExecutePresent(commandList, *runtimeState, callbacks);
	}

	// Only after independent matching, variant checks and resource resolution.
	// Validate the entire sequence before changing IA. No decision or view is
	// reused on a later draw, even when the prepared replacement is cached.
	static bool TryExecuteFixedIndexed(
		ID3D12GraphicsCommandList *list, const DX12IaDrawInvocation &original,
		const DX12ModIaReplacement &r, const DX12SimulateContext &runtime,
		const DX12IaReplacementExecutorCallbacks &callbacks)
	{
#if DX12_TIMING_BUILD
		if (DX12DiagLog::DebugEnabled())
			return false; // Keep the per-draw IA replay log in ApplyAndExecute.
#endif
		// Fast-reject textured draws (99% of 3D character draws) on the first check
		// before scanning replacement fields, draw segments, or PreSkin state.
		if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawFixedIndexed) ||
			!r.drawSrvPatches.empty() || r.originalDraw.orderedSrvPatches ||
			!r.skip || r.draws.empty() || r.draws.front().orderedSrvPatches ||
			!list || !original.indexed || original.indirectIssuer || original.indirectType != DrawCall::Invalid ||
			!callbacks.drawIndexedInstanced || r.hasBeforeDraws ||
			r.gpuDrawGate || r.indirectDrawPreparationFailed || r.HasPostDrawCommands() ||
			!r.queuedPostTextureOverrides.empty() || !r.dispatches.empty() || !r.gameShaders.empty() ||
			!r.customElementRecords.empty() ||
			r.outputOverride || r.streamOutputOverride || r.viewportOverride || !r.graphicsRootCbvPatches.empty() ||
			r.hasPerDrawIaOverride || r.nullVertexBufferMask || !r.uavIaBarriers.empty() ||
			(r.hasIndexBuffer && (!callbacks.setIndexBuffer || !r.indexBuffer.BufferLocation)))
			return false;
		const UINT start = r.vertexBufferStartSlot;
		const auto count = r.vertexBuffers.size();
		if (count) {
			// A pending VB1/VB2 pair is stored relative to slot 1. Reject holes,
			// null bindings and any span other than this pair or a single VB0.
			if (!callbacks.setVertexBuffers || !((start == 0 && count == 1) ||
				(start == 1 && count == 2 && r.hasIndexBuffer)) ||
				!std::all_of(r.vertexBuffers.begin(), r.vertexBuffers.end(), DX12IaBufferViewUtils::IsVertexBufferBound))
				return false;
		}
		for (const auto &d : r.draws) {
			if (!d.indexed || !d.count || d.autoCount || d.fromCaller || d.indirect || d.beforeOriginal ||
				d.iaOverride || d.deferToRenderPassEnd || d.clearRenderTarget || d.inlineCustomDraw ||
				d.orderedSrvPatches || d.directBatchDrawCount || d.batchWithNext || d.preferDirectBatch ||
				d.requiresCallerPipeline || d.callerPipeline || d.callerRootSignature ||
				d.callerTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED || d.hasSamplerTableOverride ||
				!d.callerIniParams.empty() || d.blendFactorMask || d.stencilRef || d.scissorEnable ||
				d.unbindRenderTargets || d.outputOverride || d.streamOutputOverride ||
				d.viewportOverride || !d.graphicsRootCbvPatches.empty())
				return false;
		}
		const auto &ia = runtime.ia;
		if (runtime.staticTemplateIaApplied || ia.indexBufferStaticReplaced || ia.vertexBufferStaticReplacedMask ||
			DX12FrameAnalysisState::IsCaptureRequested() || DX12FrameAnalysisState::IsCapturing() ||
			// Hunt Skip has no marking PSO. The generic executor preserves non-draw work.
			DX12HuntActiveMarkingScope::Active() || DX12HuntActiveMarkingScope::IsSkippingDraw())
			return false;
		const UINT64 replayGeneration = DX12ModGetPreSkinOutputResizeGeneration() ^
			(DX12ModGetPreSkinActiveGenerationFast() * 0x9e3779b97f4a7c15ull);
		const bool alreadyReplayed =
			ia.preSkinReplayApplied &&
			ia.preSkinReplayGeneration == replayGeneration &&
			ia.preSkinReplayIaFingerprint ==
				DX12PreSkinIaRedirectUtils::ComputeIaViewFingerprint(ia);
		if (!alreadyReplayed &&
			(DX12ModHasPreSkinOutputResizeBindings() ||
			 DX12ModHasPreSkinOutputResizeCacheEntries() ||
			 DX12ModMayNeedPreSkinIaViewExpansion(ia.vertexBuffers, ia.hasVertexBuffer,
				D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)))
			return false;

		// The tracker changes together with the native list. Save just the
		// affected views and let the normal setters invalidate resolved hashes.
		const bool bound = ia.hasIndexBuffer;
		const auto ib = ia.indexBuffer;
		// Restore() binds a zero view for an absent slot. Keep the same
		// tracked state: subsequent match_vb1_hash rules observe this.
		D3D12_VERTEX_BUFFER_VIEW saved[2]{};
		for (UINT i = 0; i < count; ++i) {
			if (ia.hasVertexBuffer[start + i])
				saved[i] = ia.vertexBuffers[start + i];
		}
		const DX12IaReplacementBindingExecutor bindings(list, callbacks);
		if (r.hasIndexBuffer)
			bindings.SetIndex(&r.indexBuffer);
		if (count)
			bindings.SetVertices(start, static_cast<UINT>(count), r.vertexBuffers.data());
		DX12ModFlushDrawSrvReplacement(list);
		{
			const DX12GpuTimeline::Scope gpu(list, DX12GpuTimeline::Kind::ModDraw, L"replacement draws",
				original.indexCount, r.draws.size());
			const DX12IaReplacementDrawExecutor executor(list, callbacks);
			for (const auto &d : r.draws) {
				if (auto *state = DX12CommandListRuntime::GetStatePtrFast(list))
					++state->depthWriteVersion;
				DX12IaReplacementDrawScope scope;
				executor.IssueIndexed(d.count, d.explicitInstances ? d.instanceCount : original.instanceCount,
					d.start, d.baseVertex, d.explicitInstances ? d.firstInstance : original.firstInstance);
			}
		}
		if (r.hasIndexBuffer)
			bindings.SetIndex(bound ? &ib : nullptr);
		if (count)
			bindings.SetVertices(start, static_cast<UINT>(count), saved);
		DX12_PROF_COUNT("Rm.FixedIndexedReplays");
		DX12_PROF_COUNT("IaApplied");
		return true;
	}

	static bool ApplyAndExecute(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw,
		const DX12IaHashState &iaState,
		DX12ModIaReplacement *replacement,
		const DX12SimulateContext &runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks)
	{
		if (!commandList || !replacement)
			return false;
		if (replacement->gpuDrawGate)
			return ExecuteGpuGatedIndexedBatch(commandList, draw, *replacement, runtimeState, callbacks);
		if (replacement->gameShaders.empty() && !replacement->HasPostDrawCommands() &&
			replacement->draws.size() == 1 && replacement->draws.front().fromCaller &&
			replacement->draws.front().preferDirectBatch) {
			const bool strictDirect = DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvStrict);
			DX12OrderedDrawBatch direct;
			if (!draw.indexed || !draw.indexCount || !callbacks.drawIndexedInstanced ||
				replacement->hasIndexBuffer || !replacement->vertexBuffers.empty() ||
				!replacement->dispatches.empty() || !replacement->drawSrvPatches.empty() ||
				!DX12ModPrepareDirectCallerDraw(commandList, replacement->draws.front(), direct)) {
				if (strictDirect) {
					DX12_PROF_COUNT("Rm.DirectDrawCallerRejected");
					static thread_local UINT64 reportedGeneration = UINT64_MAX;
					const UINT64 generation = DX12ModGetReloadGenerationFast();
					if (reportedGeneration != generation) {
						reportedGeneration = generation;
						DX12_LOG_FLUSH("DX12DirectDrawCaller", "status=rejected,list=%p,first=%u,count=%u",
							commandList, draw.firstIndex, draw.indexCount);
					}
					return true;
				}
				DX12_PROF_COUNT("Rm.DirectDrawCallerPassthrough");
				return false;
			}
			DX12ModBindOrderedDrawBatch(commandList, direct, 0);
			{
				DX12IaReplacementDrawScope replacementDrawScope;
				if (callbacks.recordReplacementDraw)
					callbacks.recordReplacementDraw(true);
				callbacks.drawIndexedInstanced(commandList, draw.indexCount, draw.instanceCount,
					draw.firstIndex, draw.baseVertex, draw.firstInstance);
			}
			DX12ModRestoreOrderedDrawBatch(commandList, direct);
			DX12_PROF_COUNT("Rm.DirectDrawCallerDraws");
			return true;
		}
		const bool originalHasOrderedSrvs = static_cast<bool>(replacement->originalDraw.orderedSrvPatches);
		if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrv) &&
			(originalHasOrderedSrvs || !replacement->drawSrvPatches.empty() ||
				std::any_of(replacement->draws.begin(), replacement->draws.end(),
					[](const auto &prepared) { return static_cast<bool>(prepared.orderedSrvPatches); })))
			return false;
		if (DX12FrameAnalysisState::IsCapturing() &&
			(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
			DX12FrameAnalysisClearBoundTargets(
				commandList, const_cast<DX12SimulateContext *>(&runtimeState), false);
		}
		if (replacement->skip && replacement->draws.empty() && replacement->gameShaders.empty() && !replacement->HasPostDrawCommands() &&
		    replacement->dispatches.empty() && replacement->drawSrvPatches.empty()) {
			return true;
		}
#if DX12_TIMING_BUILD
		if (DX12DiagLog::DebugEnabled()) {
			DX12_LOG("DX12IaReplayDiag",
				"event=execute_match skip=%d hasIb=%d ibSize=%u ibFmt=%d draws=%zu dispatches=%zu origIdx=%u origFirst=%u origBase=%d origInst=%u",
				replacement->skip ? 1 : 0,
				replacement->hasIndexBuffer ? 1 : 0,
				replacement->hasIndexBuffer ? replacement->indexBuffer.SizeInBytes : 0u,
				replacement->hasIndexBuffer ? static_cast<int>(replacement->indexBuffer.Format) : 0,
				replacement->draws.size(), replacement->dispatches.size(),
				draw.indexCount, draw.firstIndex, draw.baseVertex, draw.instanceCount);
			for (const DX12ModIaReplacement::DrawCall &queuedDraw : replacement->draws) {
				DX12_LOG("DX12IaReplayDiag",
					"event=execute_draw indexed=%d count=%u start=%u base=%d fromCaller=%d autoCount=%d",
					queuedDraw.indexed ? 1 : 0, queuedDraw.count, queuedDraw.start,
					queuedDraw.baseVertex, queuedDraw.fromCaller ? 1 : 0,
					queuedDraw.autoCount ? 1 : 0);
			}
			if (!replacement->skip)
				DX12_LOG("DX12IaReplayDiag", "event=execute_original_draw");
		}
#endif

		const bool modifiesIaBindings = replacement->hasIndexBuffer ||
			!replacement->vertexBuffers.empty() || replacement->nullVertexBufferMask != 0 ||
			replacement->hasPerDrawIaOverride || !replacement->uavIaBarriers.empty();
		const bool hasDrawSrvPatches = !replacement->drawSrvPatches.empty();
		const bool orderedSrvPatches = originalHasOrderedSrvs ||
			(hasDrawSrvPatches && !replacement->skip && replacement->originalDraw.callerRootSignature != nullptr) ||
			std::any_of(replacement->draws.begin(), replacement->draws.end(),
				[hasDrawSrvPatches](const auto &draw) {
					return static_cast<bool>(draw.orderedSrvPatches) ||
						(hasDrawSrvPatches && (draw.deferToRenderPassEnd || draw.callerRootSignature != nullptr));
				});
		const bool applySharedSrvPatches = hasDrawSrvPatches && !orderedSrvPatches;
		const DX12ActiveIaState *restoreIa = &runtimeState.ia;
		DX12ActiveIaState redirectedIa;
		// Present clears the frame-local resize publish map, so its fast flag
		// cannot decide whether an already-bound IA view needs recovery. Retry for
		// configured PreSkin draws; durable resource metadata and the fence-owned
		// resize cache make the lookup cheap and independent of recording order.
		DX12_DIAG_QPC(applySegmentBegin);
		// Diagnostic sub-probes: apply_replay_ia measures ~1ms per matching draw
		// while the replay body itself never runs; split the block to find the
		// real cost (flags vs IA copy vs gated call).
		const bool hasResizeBindings = DX12ModHasPreSkinOutputResizeBindings();
		const bool hasResizeCacheEntries =
			DX12ModHasPreSkinOutputResizeCacheEntries();
		const bool mayNeedExpansion = DX12ModMayNeedPreSkinIaViewExpansion(
			runtimeState.ia.vertexBuffers,
			runtimeState.ia.hasVertexBuffer,
			D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT);
		DX12_PROF_CPU_STAGE(
			"IaReplacement", "replay_cond_flags", draw.indexed ? 1u : 0u, 1,
			DX12_DIAG_ELAPSED_US(applySegmentBegin));
		if (hasResizeBindings || hasResizeCacheEntries || mayNeedExpansion) {
			const DX12ActiveIaState &liveIa = runtimeState.ia;
			const UINT64 replayGeneration = DX12ModGetPreSkinOutputResizeGeneration() ^
				(DX12ModGetPreSkinActiveGenerationFast() * 0x9e3779b97f4a7c15ull);
			const bool alreadyReplayed =
				liveIa.preSkinReplayApplied &&
				liveIa.preSkinReplayGeneration == replayGeneration &&
				liveIa.preSkinReplayIaFingerprint ==
					DX12PreSkinIaRedirectUtils::ComputeIaViewFingerprint(liveIa);
			if (!alreadyReplayed) {
				DX12_DIAG_QPC(replayCopyBegin);
				redirectedIa = runtimeState.ia;
				DX12_PROF_CPU_STAGE(
					"IaReplacement", "replay_ia_copy", draw.indexed ? 1u : 0u, 1,
					DX12_DIAG_ELAPSED_US(replayCopyBegin));
				DX12_DIAG_QPC(replayGatedBegin);
				DX12PreSkinIaRedirectUtils::ReplayActiveVertexBuffersGated(
					commandList, callbacks, &redirectedIa, &runtimeState);
				DX12_PROF_CPU_STAGE(
					"IaReplacement", "replay_gated_call", draw.indexed ? 1u : 0u, 1,
					DX12_DIAG_ELAPSED_US(replayGatedBegin));
				restoreIa = &redirectedIa;
			} else if (modifiesIaBindings) {
				DX12IaReplacementBindingExecutor::SaveViews(runtimeState.ia, redirectedIa);
				restoreIa = &redirectedIa;
			}
		} else if (modifiesIaBindings) {
			DX12IaReplacementBindingExecutor::SaveViews(runtimeState.ia, redirectedIa);
			restoreIa = &redirectedIa;
		}
		DX12_PROF_CPU_STAGE(
			"IaReplacement", "apply_replay_ia", draw.indexed ? 1u : 0u, 1,
			DX12_DIAG_ELAPSED_US(applySegmentBegin));
		DX12IaReplacementDrawExecutor drawExecutor(commandList, callbacks);
		DX12_DIAG_QPC_RESET(applySegmentBegin);
		if (modifiesIaBindings) {
			DX12IaReplacementBindingExecutor bindingExecutor(commandList, callbacks);
			bindingExecutor.Apply(*replacement);
		}
		DX12_PROF_CPU_STAGE(
			"IaReplacement", "apply_ia_bindings", draw.indexed ? 1u : 0u, 1,
			DX12_DIAG_ELAPSED_US(applySegmentBegin));
		DX12_DIAG_QPC_RESET(applySegmentBegin);
		const bool canDirectDraw =
			DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) &&
			DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed) &&
			runtimeState.cbvSrvUavHeapHasReservedSlots;
		std::optional<DX12OrderedDrawBatch> sharedDirectBatch;
		if (applySharedSrvPatches) {
			const bool canUseSharedDirect =
				canDirectDraw &&
				replacement->gameShaders.empty() && replacement->dispatches.empty() &&
				!replacement->dynamicDrawPost &&
				!replacement->originalDraw.requiresCallerPipeline &&
				!replacement->originalDraw.callerPipeline &&
				!replacement->originalDraw.scissorEnable.has_value() &&
				!replacement->originalDraw.unbindRenderTargets &&
				!replacement->originalDraw.outputOverride &&
				!replacement->originalDraw.streamOutputOverride &&
				!replacement->originalDraw.viewportOverride.has_value() &&
				replacement->originalDraw.graphicsRootCbvPatches.empty() &&
				std::none_of(replacement->draws.begin(), replacement->draws.end(),
					[](const auto &d) { return d.requiresCallerPipeline || d.callerPipeline || d.blendFactorMask ||
						d.scissorEnable.has_value() || d.unbindRenderTargets || d.outputOverride || d.streamOutputOverride ||
						d.viewportOverride.has_value() || !d.graphicsRootCbvPatches.empty() ||
						d.clearRenderTarget || d.inlineCustomDraw || d.deferToRenderPassEnd; });
			if (canUseSharedDirect) {
				sharedDirectBatch.emplace();
				if (DX12ModPrepareDirectSinglePatchSet(commandList, replacement->drawSrvPatches, *sharedDirectBatch)) {
					DX12ModBindOrderedDrawBatch(commandList, *sharedDirectBatch, 0);
				} else {
					sharedDirectBatch.reset();
				}
			}
			if (!sharedDirectBatch)
				DX12ModApplyDrawSrvReplacement(commandList, replacement, !replacement->skip);
		}
		DX12_PROF_CPU_STAGE(
			"IaReplacement", "apply_draw_srv", draw.indexed ? 1u : 0u, 1,
			DX12_DIAG_ELAPSED_US(applySegmentBegin));

		DX12_DIAG_QPC_RESET(applySegmentBegin);
		if (replacement->dynamicDrawPost)
			drawExecutor.ExecuteDynamicDraws(*replacement, *restoreIa, draw, orderedSrvPatches);
		else if (!replacement->gameShaders.empty())
			drawExecutor.ExecuteGameShaders(*replacement);
		if (replacement->hasBeforeDraws)
			drawExecutor.ExecuteReplacementDraws(*replacement, *restoreIa, &draw, orderedSrvPatches, true);
		if (!replacement->skip) {
			const auto &original = replacement->originalDraw;
			std::optional<DX12ModIaReplacement::DrawSrvApplyState> originalSrvs;
			std::optional<DX12OrderedDrawBatch> originalDirectBatch;
			const bool originalRootCbvOnly = original.IsRootCbvOnlyAugmented();
			const bool originalAugmentedSrv =
				original.callerRootSignature != nullptr && !originalRootCbvOnly &&
				!DX12HuntActiveMarkingScope::Active();
			std::vector<DX12ModIaReplacement::DrawSrvTablePatch> originalMergedSrvs;
			if (originalAugmentedSrv) {
				DX12ModFlushDrawSrvReplacement(commandList);
				if (hasDrawSrvPatches || originalHasOrderedSrvs) {
					originalMergedSrvs = replacement->drawSrvPatches;
					if (original.orderedSrvPatches) {
						for (const auto &patch : *original.orderedSrvPatches) {
							auto it = std::find_if(originalMergedSrvs.begin(), originalMergedSrvs.end(),
								[&](const auto &cand) {
									return cand.compute == patch.compute &&
										cand.binding.rootParameterIndex == patch.binding.rootParameterIndex &&
										cand.binding.descriptorOffset == patch.binding.descriptorOffset &&
										cand.binding.rootDescriptor == patch.binding.rootDescriptor;
								});
							if (it == originalMergedSrvs.end())
								originalMergedSrvs.push_back(patch);
							else
								*it = patch;
						}
					}
				}
			} else if (originalRootCbvOnly) {
				DX12ModFlushDrawSrvReplacement(commandList);
			} else if (orderedSrvPatches) {
				if (hasDrawSrvPatches || originalHasOrderedSrvs) {
					if (canDirectDraw &&
						!original.callerRootSignature &&
						!(original.streamOutputOverride && original.streamOutputOverride->Any()) &&
						original.graphicsRootCbvPatches.empty()) {
						originalDirectBatch.emplace();
						if (DX12ModPrepareDirectOrderedDraw(commandList, *replacement, original, *originalDirectBatch)) {
							DX12ModBindOrderedDrawBatch(commandList, *originalDirectBatch, 0);
						} else {
							originalDirectBatch.reset();
						}
					}
					if (!originalDirectBatch) {
						// Restore consumes its patch vector. Keep shared bindings intact for
						// subsequent explicit draws, including those recorded before a clear.
						originalSrvs.emplace();
						if (!DX12ModApplyOrderedDrawSrvReplacement(commandList, *replacement, original, &*originalSrvs)) {
							DX12ModFlushDrawSrvReplacement(commandList);
							originalSrvs.reset();
						}
					}
				} else {
					DX12ModFlushDrawSrvReplacement(commandList);
				}
			}
			const bool deferOriginalAuxSrv = originalRootCbvOnly && orderedSrvPatches &&
				DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) &&
				!DX12HuntActiveMarkingScope::Active() &&
				(hasDrawSrvPatches || originalHasOrderedSrvs);
			std::optional<DX12CallerPipelineScope> layoutScope;
			layoutScope.emplace(commandList, original, D3D_PRIMITIVE_TOPOLOGY_UNDEFINED,
				originalMergedSrvs.empty() ? nullptr : &originalMergedSrvs, deferOriginalAuxSrv);
			if (originalRootCbvOnly && orderedSrvPatches && !DX12HuntActiveMarkingScope::Active() &&
				(hasDrawSrvPatches || originalHasOrderedSrvs)) {
				originalSrvs.emplace();
				if (!DX12ModApplyOrderedDrawSrvReplacement(commandList, *replacement, original, &*originalSrvs)) {
					DX12ModFlushDrawSrvReplacement(commandList);
					originalSrvs.reset();
				}
			}
			bool originalAuxFallbackFailed = false;
			if (deferOriginalAuxSrv && !originalSrvs && !layoutScope->BindDeferredAuxSrvsFallback(original)) {
				layoutScope.reset();
				originalAuxFallbackFailed = true;
			}
			if (original.outputOverride && original.outputOverride->rtMask && !runtimeState.inRenderPass &&
				DX12FrameAnalysisState::IsCapturing() &&
				(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
				const float zeroColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
					if (!(original.outputOverride->rtMask & (1u << slot)))
						continue;
					ID3D12Resource *rtRes = original.outputOverride->rtResources[slot].Get();
					if (!rtRes || !original.outputOverride->rts[slot].ptr)
						continue;
					if (DX12FrameAnalysisState::TryMarkClearRtSeen(rtRes)) {
						DX12InternalReplayScope replay;
						commandList->ClearRenderTargetView(original.outputOverride->rts[slot], zeroColor, 0, nullptr);
					}
				}
			}
			if (replacement->useOriginalPipeline && !original.callerPipeline &&
				!DX12HuntActiveMarkingScope::Active() &&
				runtimeState.boundReplacement && runtimeState.boundGamePipeline) {
				{
					DX12InternalReplayScope replay;
					commandList->SetPipelineState(runtimeState.boundGamePipeline);
				}
				drawExecutor.ExecuteOriginalDraw(draw, false);
				{
					DX12InternalReplayScope replay;
					commandList->SetPipelineState(runtimeState.BoundPipeline());
				}
			} else {
				drawExecutor.ExecuteOriginalDraw(draw,
					originalAuxFallbackFailed || (!original.callerPipeline && !original.callerRootSignature));
			}
			if (originalDirectBatch) {
				DX12ModRestoreOrderedDrawBatch(commandList, *originalDirectBatch);
			} else if (originalSrvs) {
				DX12ModRestoreDrawSrvReplacement(commandList, &*originalSrvs);
				if (originalRootCbvOnly)
					DX12ModFlushDrawSrvReplacement(commandList);
			}
		}

		drawExecutor.ExecuteReplacementDraws(*replacement, *restoreIa, &draw, orderedSrvPatches);
		if (replacement->dynamicDrawPost)
			replacement->dispatches.clear();
		DX12_PROF_CPU_STAGE(
			"IaReplacement", "apply_execute_draws", draw.indexed ? 1u : 0u, 1,
			DX12_DIAG_ELAPSED_US(applySegmentBegin));
		DX12_DIAG_QPC_RESET(applySegmentBegin);
		if (modifiesIaBindings) {
			DX12IaReplacementBindingExecutor bindingExecutor(commandList, callbacks);
			bindingExecutor.Restore(*replacement, *restoreIa);
		}
		if (sharedDirectBatch)
			DX12ModRestoreOrderedDrawBatch(commandList, *sharedDirectBatch);
		else if (applySharedSrvPatches)
			DX12ModRestoreDrawSrvReplacement(commandList, replacement);
		DX12_PROF_CPU_STAGE(
			"IaReplacement", "apply_restore", draw.indexed ? 1u : 0u, 1,
			DX12_DIAG_ELAPSED_US(applySegmentBegin));
		DX12_PROF_COUNT("IaApplied");
		DX12_DIAG_QPC_RESET(applySegmentBegin);
		if (replacement->HasPostDrawCommands() || !replacement->queuedPostTextureOverrides.empty()) {
			replacement->draws.clear();
			replacement->dispatches.clear();
			replacement->gameShaders.clear();
			replacement->drawSrvPatches.clear();
			replacement->originalDraw = {};
			replacement->hasIndexBuffer = false;
			replacement->indexBuffer = {};
			replacement->vertexBufferStartSlot = 0;
			replacement->vertexBuffers.clear();
			replacement->nullVertexBufferMask = 0;
			replacement->outputOverride.reset();
			replacement->streamOutputOverride.reset();
			replacement->viewportOverride.reset();
			replacement->graphicsRootCbvPatches.clear();
			replacement->uavIaBarriers.clear();
			DX12ModRunPostShaderOverrideReplacement(
				commandList, runtimeState.pipelineState, iaState, draw.Parameters(), replacement);
			const bool hasPostIa = replacement->hasIndexBuffer || !replacement->vertexBuffers.empty() ||
				replacement->nullVertexBufferMask != 0 || !replacement->uavIaBarriers.empty();
			const bool hasPostDraws = !replacement->draws.empty() || !replacement->gameShaders.empty();
			if (!replacement->dispatches.empty())
				drawExecutor.ExecuteDispatches(*replacement);
			if (hasPostDraws) {
				DX12IaReplacementBindingExecutor postIaExecutor(commandList, callbacks);
				if (hasPostIa)
					postIaExecutor.Apply(*replacement);
				const bool postSrvs = !replacement->drawSrvPatches.empty() ||
					std::ranges::any_of(replacement->draws, [](const auto &call) { return bool(call.orderedSrvPatches); });
				drawExecutor.ExecuteDynamicDraws(*replacement, *restoreIa, draw, postSrvs);
				if (hasPostIa)
					postIaExecutor.Restore(*replacement, *restoreIa);
			} else {
				if (hasPostIa) {
					// Explicit post IA bindings without a post draw persist into subsequent game calls (DX11 parity).
					DX12IaReplacementBindingExecutor postIaExecutor(commandList, callbacks);
					postIaExecutor.Apply(*replacement);
				}
				if (replacement->streamOutputOverride && replacement->streamOutputOverride->Any()) {
					auto *mutState = DX12CommandListRuntime::GetStatePtrFast(commandList);
					const auto &ov = *replacement->streamOutputOverride;
					std::array<D3D12_STREAM_OUTPUT_BUFFER_VIEW, D3D12_SO_BUFFER_SLOT_COUNT> mergedSo{};
					if (mutState)
						std::copy_n(mutState->streamOutputViews, D3D12_SO_BUFFER_SLOT_COUNT, mergedSo.begin());
					std::vector<D3D12_RESOURCE_BARRIER> soBarriers;
					for (UINT slot = 0; slot < D3D12_SO_BUFFER_SLOT_COUNT; ++slot) {
						if (!(ov.slotMask & (1u << slot)))
							continue;
						mergedSo[slot] = ov.views[slot];
						if (ov.resources[slot] && ov.restoreStates[slot] != D3D12_RESOURCE_STATE_STREAM_OUT) {
							D3D12_RESOURCE_BARRIER b{};
							b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
							b.Transition = { ov.resources[slot].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
								ov.restoreStates[slot], D3D12_RESOURCE_STATE_STREAM_OUT };
							soBarriers.push_back(b);
						}
						if (mutState) {
							mutState->streamOutputViews[slot] = ov.views[slot];
							if (ov.views[slot].BufferLocation)
								mutState->streamOutputMask |= (1u << slot);
							else
								mutState->streamOutputMask &= ~(1u << slot);
							if (ov.resources[slot])
								DX12RetainRecordedPipelineObject(commandList, mutState, ov.resources[slot].Get());
							if (ov.counterResources[slot]) {
								DX12RetainRecordedPipelineObject(commandList, mutState, ov.counterResources[slot].Get());
								if (!mutState->inRenderPass)
									DX12ZeroStreamOutputCounter(commandList, ov.counterResources[slot].Get());
							}
							if (ov.views[slot].BufferLocation && ov.views[slot].BufferFilledSizeLocation)
								mutState->soFilledSizeByBufferVa[ov.views[slot].BufferLocation] = ov.views[slot].BufferFilledSizeLocation;
						}
					}
					DX12InternalReplayScope replay;
					if (!soBarriers.empty())
						commandList->ResourceBarrier(static_cast<UINT>(soBarriers.size()), soBarriers.data());
					commandList->SOSetTargets(0, D3D12_SO_BUFFER_SLOT_COUNT, mergedSo.data());
				}
			}
		}
		DX12_PROF_CPU_STAGE(
			"IaReplacement", "apply_post_override", draw.indexed ? 1u : 0u, 1,
			DX12_DIAG_ELAPSED_US(applySegmentBegin));
		return true;
	}

	static bool ExecuteGpuGatedIndexedBatch(ID3D12GraphicsCommandList *list,
		const DX12IaDrawInvocation &original, const DX12ModIaReplacement &replacement,
		const DX12SimulateContext &runtime, const DX12IaReplacementExecutorCallbacks &callbacks)
	{
		// A bundle inherits the parent predicate and cannot call SetPredication.
		// An active predicate on a direct list was latched when it was set.
		// Leave either case to the original draw.
		if (!runtime.independentComputeAllowed || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return false;

		const auto &gate = *replacement.gpuDrawGate;
		const auto &draws = replacement.draws;
		const auto &ib = replacement.indexBuffer;
		const UINT capacity = migoto::IndexCount(ib.SizeInBytes, 0, ib.Format);
		if (!gate.buffer || !original.indexed || !runtime.ia.hasIndexBuffer ||
			!callbacks.drawIndexedInstanced || !callbacks.setIndexBuffer || !callbacks.setVertexBuffers ||
			!replacement.hasIndexBuffer || !ib.BufferLocation || !capacity || draws.empty() ||
			replacement.indirectDrawPreparationFailed || !replacement.gameShaders.empty() ||
			!replacement.dispatches.empty() || !replacement.drawSrvPatches.empty() ||
			!replacement.postCommandLists.empty() || !replacement.queuedPostTextureOverrides.empty() ||
			(replacement.dynamicDrawPost && replacement.dynamicDrawPost->hasPost))
			return false;
		if (!replacement.vertexBuffers.empty() &&
			(replacement.vertexBufferStartSlot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
				replacement.vertexBuffers.size() > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - replacement.vertexBufferStartSlot))
			return false;
		if (std::any_of(replacement.vertexBuffers.begin(), replacement.vertexBuffers.end(), [](const auto &view) {
				return !view.BufferLocation || !view.SizeInBytes || !view.StrideInBytes;
			}) || std::any_of(draws.begin(), draws.end(), [capacity](const auto &draw) {
				return !draw.indexed || draw.autoCount || draw.fromCaller ||
					draw.requiresCallerPipeline || draw.callerPipeline || draw.blendFactorMask ||
					(!draw.indirect && (!draw.count || draw.start > capacity || draw.count > capacity - draw.start));
			}))
			return false;

		DX12ModFlushDrawSrvReplacement(list);
		// The bounds shader must run unconditionally. If it cannot be recorded,
		// let the caller draw the game geometry with its existing bindings.
		for (const auto &draw : draws) {
			if (draw.indirect && !draw.indirect->ValidateIndexRange(list, capacity))
				return false;
		}
		std::optional<DX12OrderedDrawBatch> batch;
		if (std::any_of(draws.begin(), draws.end(), [](const auto &draw) {
				return draw.orderedSrvPatches && !draw.orderedSrvPatches->empty();
			})) {
			batch.emplace();
			const bool ready = draws.size() == 2 ?
				draws[0].batchWithNext && draws[0].preferDirectBatch &&
					DX12ModPrepareOrderedDrawBatch(list, replacement, draws[0], draws[1], *batch) :
				draws[0].directBatchDrawCount == draws.size() &&
					DX12ModPrepareDirectDrawGroup(list, replacement, 0, draws.size(), *batch);
			if (!ready || !batch->direct) {
				if (!replacement.geometryOnSrvFailure)
					return false;
				batch.reset();
			}
		}

		if (DX12FrameAnalysisState::IsCapturing() &&
			(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
			DX12FrameAnalysisClearBoundTargets(
				list, const_cast<DX12SimulateContext *>(&runtime), false);
		}
		DX12ActiveIaState originalIa;
		DX12IaReplacementBindingExecutor::SaveViews(runtime.ia, originalIa);
		DX12InternalReplayScope replay;
		list->SetPredication(gate.buffer.Get(), gate.offset, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
		{
			const DX12GpuTimeline::Scope gpu(list, DX12GpuTimeline::Kind::ModDraw, L"predicated original",
				original.indexCount, 1);
			DX12IaReplacementDrawExecutor(list, callbacks).ExecuteOriginalDraw(original);
		}
		const DX12GpuTimeline::Scope gpu(list, DX12GpuTimeline::Kind::ModDraw, L"predicated replacement",
			original.indexCount, draws.size());
		list->SetPredication(gate.buffer.Get(), gate.offset, D3D12_PREDICATION_OP_EQUAL_ZERO);
		DX12IaReplacementBindingExecutor bindings(list, callbacks);
		bindings.Apply(replacement);
		for (size_t i = 0; i < draws.size(); ++i) {
			const auto &draw = draws[i];
			if (batch)
				DX12ModBindOrderedDrawBatch(list, *batch, i);
			DX12IaReplacementDrawScope replacementScope;
			if (callbacks.recordReplacementDraw)
				callbacks.recordReplacementDraw(true);
			if (draw.indirect)
				draw.indirect->Execute(list);
			else
				callbacks.drawIndexedInstanced(list, draw.count,
					draw.explicitInstances ? draw.instanceCount : original.instanceCount,
					draw.start, draw.baseVertex, draw.explicitInstances ? draw.firstInstance : original.firstInstance);
		}
		list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
		if (batch)
			DX12ModRestoreOrderedDrawBatch(list, *batch);
		bindings.Restore(replacement, originalIa);
		DX12_PROF_COUNT("Rm.GpuGatedIndexedBatches");
		return true;
	}

	static bool ApplyStaticTemplateAndExecute(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw,
		const DX12ModIaReplacement &replacement,
		const DX12SimulateContext &runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks)
	{
		if (!commandList)
			return false;
		// Static templates are compiled only when they contain no descriptor
		// patches or post actions, so execution cannot mutate the snapshot.
		if (DX12FrameAnalysisState::IsCapturing() &&
			(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
			DX12FrameAnalysisClearBoundTargets(
				commandList, const_cast<DX12SimulateContext *>(&runtimeState), false);
		}
		if (replacement.skip && replacement.draws.empty() &&
			replacement.dispatches.empty()) {
			return true;
		}

		const bool modifiesIaBindings = replacement.hasIndexBuffer ||
			!replacement.vertexBuffers.empty() || !replacement.uavIaBarriers.empty();
		const DX12ActiveIaState *restoreIa = &runtimeState.ia;
		DX12ActiveIaState redirectedIa;
		// Keep this gate aligned with the dynamic Execute path above. The resize
		// publication flag is frame-local and is deliberately false after Present;
		// configured PreSkin work must still replay IA so metadata/cache fallback
		// can recover a consumer recorded on the other side of that boundary.
		if (DX12ModHasPreSkinOutputResizeBindings() ||
			DX12ModHasPreSkinOutputResizeCacheEntries() ||
			DX12ModMayNeedPreSkinIaViewExpansion(
				runtimeState.ia.vertexBuffers,
				runtimeState.ia.hasVertexBuffer,
				D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)) {
			const DX12ActiveIaState &liveIa = runtimeState.ia;
			const UINT64 replayGeneration = DX12ModGetPreSkinOutputResizeGeneration() ^
				(DX12ModGetPreSkinActiveGenerationFast() * 0x9e3779b97f4a7c15ull);
			const bool alreadyReplayed =
				liveIa.preSkinReplayApplied &&
				liveIa.preSkinReplayGeneration == replayGeneration &&
				liveIa.preSkinReplayIaFingerprint ==
					DX12PreSkinIaRedirectUtils::ComputeIaViewFingerprint(liveIa);
			if (!alreadyReplayed) {
				redirectedIa = runtimeState.ia;
				DX12PreSkinIaRedirectUtils::ReplayActiveVertexBuffersGated(
					commandList, callbacks, &redirectedIa, &runtimeState);
				restoreIa = &redirectedIa;
			} else if (modifiesIaBindings) {
				DX12IaReplacementBindingExecutor::SaveViews(runtimeState.ia, redirectedIa);
				restoreIa = &redirectedIa;
			}
		} else if (modifiesIaBindings) {
			DX12IaReplacementBindingExecutor::SaveViews(runtimeState.ia, redirectedIa);
			restoreIa = &redirectedIa;
		}
		DX12IaReplacementDrawExecutor drawExecutor(commandList, callbacks);
		if (modifiesIaBindings) {
			DX12IaReplacementBindingExecutor bindingExecutor(commandList, callbacks);
			bindingExecutor.Apply(replacement);
		}
		if (replacement.hasBeforeDraws)
			drawExecutor.ExecuteReplacementDraws(replacement, *restoreIa, &draw, false, true);
		if (!replacement.skip)
			drawExecutor.ExecuteOriginalDraw(draw);
		drawExecutor.ExecuteReplacementDraws(replacement, *restoreIa, &draw);
		if (modifiesIaBindings) {
			DX12IaReplacementBindingExecutor bindingExecutor(commandList, callbacks);
			bindingExecutor.Restore(replacement, *restoreIa);
		}
		DX12_PROF_COUNT("IaApplied");
		return true;
	}

	// Plan fix A: apply a static template's IA replacement once and keep it
	// live until the PSO changes or the game explicitly rebinds IA, instead of
	// applying + restoring on every draw. The saved pre-apply IA state is
	// snapshotted here so RestoreStaticTemplateIa can put back the exact
	// original views. Skip / replacement-draw execution still happens on every
	// draw (draw arguments are per-draw), but the binding churn - and the
	// iaEpoch bumps that defeated every IA-keyed negative cache - is gone.
	static bool ApplyStaticTemplateLazy(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw,
		const std::shared_ptr<const DX12ModIaReplacement> &replacementSnapshot,
		DX12SimulateContext *runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks)
	{
		if (!commandList || !runtimeState || !replacementSnapshot)
			return false;
		const DX12ModIaReplacement &replacement = *replacementSnapshot;
		if (DX12FrameAnalysisState::IsCapturing() &&
			(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
			DX12FrameAnalysisClearBoundTargets(commandList, runtimeState, false);
		}
		if (replacement.skip && replacement.draws.empty() &&
			replacement.dispatches.empty()) {
			return true;
		}

		const bool modifiesIaBindings = replacement.hasIndexBuffer ||
			!replacement.vertexBuffers.empty() || !replacement.uavIaBarriers.empty();
		if (modifiesIaBindings && !runtimeState->staticTemplateIaApplied) {
			runtimeState->staticTemplateSavedIa = runtimeState->ia;
			// Share ownership with the caller's snapshot: the drawDecision
			// resets on every PSO transition and would otherwise destroy the
			// replacement while the deferred restore still references it.
			runtimeState->staticTemplateReplacement = replacementSnapshot;
			DX12IaReplacementBindingExecutor bindingExecutor(commandList, callbacks);
			bindingExecutor.Apply(replacement);
			runtimeState->staticTemplateIaApplied = true;
		}

		DX12IaReplacementDrawExecutor drawExecutor(commandList, callbacks);
		if (replacement.hasBeforeDraws)
			drawExecutor.ExecuteReplacementDraws(replacement, runtimeState->ia, &draw, false, true);
		if (!replacement.skip)
			drawExecutor.ExecuteOriginalDraw(draw);
		drawExecutor.ExecuteReplacementDraws(replacement, runtimeState->ia, &draw);
		DX12_PROF_COUNT("IaApplied");
		return true;
	}

	// Plan fix A: deferred restore half of the lazy static template. Puts the
	// snapshotted original views back on the command list (shadow state and
	// driver) and clears the live-template marker. Called from the draw path
	// when the decision no longer carries the active template, and from the
	// IASet* wrappers when the game rebinds IA over a live replacement.
	static void RestoreStaticTemplateIa(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks)
	{
		if (!commandList || !runtimeState || !runtimeState->staticTemplateIaApplied)
			return;
		const DX12ModIaReplacement &replacement =
			*runtimeState->staticTemplateReplacement;
		const DX12ActiveIaState &savedIa = runtimeState->staticTemplateSavedIa;

		if (replacement.hasIndexBuffer && callbacks.setIndexBuffer) {
			const D3D12_INDEX_BUFFER_VIEW *originalView =
				savedIa.hasIndexBuffer ? &savedIa.indexBuffer : nullptr;
			DX12CommandListRuntime::RememberIndexBuffer(commandList, originalView);
			callbacks.setIndexBuffer(commandList, originalView);
		}
		if (!replacement.vertexBuffers.empty() && callbacks.setVertexBuffers) {
			D3D12_VERTEX_BUFFER_VIEW restore[32] = {};
			const UINT start = replacement.vertexBufferStartSlot;
			const UINT count = static_cast<UINT>(replacement.vertexBuffers.size());
			for (UINT i = 0; i < count && start + i < ARRAYSIZE(savedIa.vertexBuffers); ++i)
				restore[i] = savedIa.hasVertexBuffer[start + i] ?
					savedIa.vertexBuffers[start + i] : D3D12_VERTEX_BUFFER_VIEW();
			DX12CommandListRuntime::RememberVertexBuffers(commandList, start, count, restore);
			callbacks.setVertexBuffers(commandList, start, count, restore);
		}
		runtimeState->staticTemplateIaApplied = false;
		runtimeState->staticTemplateReplacement.reset();
		// staticTemplateSavedIa is deliberately left stale: its only reader
		// (this function) is guarded by staticTemplateIaApplied, and the next
		// apply overwrites it before setting the marker again. Clearing it here
		// built a whole DX12ActiveIaState temporary just to be discarded.
	}

	// Bind-time static IA replacement (plan step 3.2): staleness watchdog.
	// A bind redirected to a mod buffer must fall back to the original game
	// binding when (a) the replacement table was reloaded away, (b) the game
	// rebound a different view in the meantime (bookkeeping no longer matches
	// the live view), (c) the backing resource was released/recreated
	// (resolve epoch bump), or (d) the buffer content was rewritten
	// (per-resource content generation bump). The check costs two scalar
	// loads per draw when nothing is replaced.
	static void RestoreStaleStaticIaBindings(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		bool previousConfiguration = false)
	{
		if (!commandList || !runtimeState)
			return;
		DX12ActiveIaState &ia = runtimeState->ia;
		if (!ia.indexBufferStaticReplaced && !ia.vertexBufferStaticReplacedMask)
			return;
		// Plan fix B: the per-slot deep check below reads the per-resource
		// content generation under a lock for every redirected slot. Buffer
		// content changes are what can make a redirect stale, and every such
		// change bumps the global content generation, so a fast global
		// comparison gates the deep check: it only runs on the first draw
		// after any buffer content change / resolve epoch bump on this command
		// list instead of on every draw.
		const UINT64 globalContentGeneration = DX12GetIaHashContentGeneration();
		const UINT64 resolveEpoch = DX12GetIaHashResolveGeneration();
		if (!previousConfiguration && ia.staticReplacedLastCheckedContentGeneration == globalContentGeneration &&
		    ia.staticReplacedLastCheckedResolveEpoch == resolveEpoch)
			return;
		ia.staticReplacedLastCheckedContentGeneration = globalContentGeneration;
		ia.staticReplacedLastCheckedResolveEpoch = resolveEpoch;
		// Evaluated only when this command list actually carries a redirected
		// binding, so the volatile gate read stays off the common draw path.
		const bool tableEnabled = !previousConfiguration && DX12HasStaticIaReplacements();
		bool restoredAny = false;

		if (ia.indexBufferStaticReplaced) {
			bool stale = !tableEnabled;
			bool bookkeepingMatchesLiveView =
				ia.hasIndexBuffer &&
				ia.indexBuffer.BufferLocation ==
					ia.indexBufferStaticReplacedView.BufferLocation &&
				ia.indexBuffer.SizeInBytes ==
					ia.indexBufferStaticReplacedView.SizeInBytes &&
				ia.indexBuffer.Format ==
					ia.indexBufferStaticReplacedView.Format;
			if (!bookkeepingMatchesLiveView) {
				// The game rebound something else after our redirect (or the
				// binding was restored/cleared by another path). Nothing to
				// restore; just drop the stale bookkeeping.
				ia.indexBufferStaticReplaced = false;
			} else {
				const bool indexIdentityAvailable =
					ia.indexBufferStaticOriginalResolved &&
					ia.indexBufferStaticOriginalResource.resource &&
					ia.indexBufferStaticOriginalResource.resourceGeneration != 0;
				if (!stale && indexIdentityAvailable) {
					DX12BufferResourceSummary currentOriginal = {};
					if (!DX12ResolveBufferResourceByGpuVa(
							ia.indexBufferStaticOriginal.BufferLocation,
							ia.indexBufferStaticOriginal.SizeInBytes,
							&currentOriginal) ||
					    currentOriginal.resource !=
						    ia.indexBufferStaticOriginalResource.resource ||
					    currentOriginal.resourceGeneration !=
						    ia.indexBufferStaticOriginalResource.resourceGeneration) {
						stale = true;
					}
				} else if (!stale &&
				    ia.indexBufferStaticResolveEpoch != resolveEpoch) {
					stale = true;
				}
				if (!stale && ia.indexBufferStaticOriginalResolved &&
				    ia.indexBufferStaticOriginalResource.resource) {
					const UINT64 currentContentGeneration =
						DX12GetBufferContentGenerationForResource(
							ia.indexBufferStaticOriginalResource.resource);
					if (currentContentGeneration !=
					    ia.indexBufferStaticContentGeneration)
						stale = true;
				}
				if (stale) {
					if (callbacks.setIndexBuffer) {
						callbacks.setIndexBuffer(
							commandList, &ia.indexBufferStaticOriginal);
					}
					ia.indexBuffer = ia.indexBufferStaticOriginal;
					ia.hasIndexBuffer = true;
					ia.indexBufferHashValid = false;
					ia.indexBufferResolved = false;
					ia.indexBufferResource = DX12BufferResourceSummary();
					ia.indexBufferStaticReplaced = false;
					restoredAny = true;
				}
			}
		}

		UINT32 pendingMask = ia.vertexBufferStaticReplacedMask;
		while (pendingMask) {
			DWORD lowestBit = 0;
			_BitScanForward(&lowestBit, pendingMask);
			const UINT slot = static_cast<UINT>(lowestBit);
			pendingMask &= pendingMask - 1;
			if (!ia.vertexBufferStaticReplaced[slot])
				continue;
			bool stale = !tableEnabled;
			const bool bookkeepingMatchesLiveView =
				ia.hasVertexBuffer[slot] &&
				ia.vertexBuffers[slot].BufferLocation ==
					ia.vertexBufferStaticReplacedView[slot].BufferLocation &&
				ia.vertexBuffers[slot].SizeInBytes ==
					ia.vertexBufferStaticReplacedView[slot].SizeInBytes &&
				ia.vertexBuffers[slot].StrideInBytes ==
					ia.vertexBufferStaticReplacedView[slot].StrideInBytes;
			if (!bookkeepingMatchesLiveView) {
				ia.vertexBufferStaticReplaced[slot] = false;
				ia.vertexBufferStaticReplacedMask &= ~(1u << slot);
				continue;
			}
			const bool vertexIdentityAvailable =
				ia.vertexBufferStaticOriginalResolved[slot] &&
				ia.vertexBufferStaticOriginalResources[slot].resource &&
				ia.vertexBufferStaticOriginalResources[slot].resourceGeneration != 0;
			if (!stale && vertexIdentityAvailable) {
				DX12BufferResourceSummary currentOriginal = {};
				if (!DX12ResolveBufferResourceByGpuVa(
						ia.vertexBufferStaticOriginal[slot].BufferLocation,
						ia.vertexBufferStaticOriginal[slot].SizeInBytes,
						&currentOriginal) ||
				    currentOriginal.resource !=
					    ia.vertexBufferStaticOriginalResources[slot].resource ||
				    currentOriginal.resourceGeneration !=
					    ia.vertexBufferStaticOriginalResources[slot].resourceGeneration) {
					stale = true;
				}
			} else if (!stale &&
			    ia.vertexBufferStaticResolveEpoch[slot] != resolveEpoch) {
				stale = true;
			}
			if (!stale && ia.vertexBufferStaticOriginalResolved[slot] &&
			    ia.vertexBufferStaticOriginalResources[slot].resource) {
				const UINT64 currentContentGeneration =
					DX12GetBufferContentGenerationForResource(
						ia.vertexBufferStaticOriginalResources[slot].resource);
				if (currentContentGeneration !=
				    ia.vertexBufferStaticContentGeneration[slot])
					stale = true;
			}
			if (!stale)
				continue;
			if (callbacks.setVertexBuffers) {
				callbacks.setVertexBuffers(
					commandList, slot, 1,
					&ia.vertexBufferStaticOriginal[slot]);
			}
			ia.vertexBuffers[slot] = ia.vertexBufferStaticOriginal[slot];
			ia.hasVertexBuffer[slot] = true;
			ia.vertexBufferHashValid[slot] = false;
			ia.vertexBufferResolved[slot] = false;
			ia.vertexBufferResources[slot] = DX12BufferResourceSummary();
			ia.vertexBufferStaticReplaced[slot] = false;
			ia.vertexBufferStaticReplacedMask &= ~(1u << slot);
			restoredAny = true;
		}

		if (restoredAny)
			DX12CommandListRuntime::BumpIaEpoch(runtimeState);
	}

	// This thread's reusable replacement object for the draw path, already
	// returned to its default state. One instance replaces the per-draw
	// construction whose embedded binding snapshot would otherwise be
	// zero-filled on every draw (measured: 98% of draws reach the evaluation).
	//
	// DX12DrawHookFlow::Execute evaluates draw overrides. The draw hook bypasses
	// replacement evaluation while a replacement draw is being issued.
	static DX12ModIaReplacement &DrawReplacementScratch()
	{
		static thread_local DX12ModIaReplacement scratch;
		scratch.ResetForDraw();
		return scratch;
	}

	static bool HandleDrawOverrides(
		ID3D12GraphicsCommandList *commandList,
		const DX12IaDrawInvocation &draw,
		const DX12SimulateContext &runtimeState,
		const DX12IaReplacementExecutorCallbacks &callbacks,
		const DX12CompiledDrawDecision *precompiledDrawDecision = nullptr,
		UINT64 flagsWord = DX12HotPathState::HookWorkFlags)
	{
		DX12_PROF_STAGE_BEGIN(DrawOverride);

		// Draw consumes the compiled PSO decision instead of rediscovering
		// shader override metadata on every command.
		DX12_PROF_STAGE_BEGIN(DrawPsoEarlyExit);
		DX12_DIAG_QPC(psoDecisionBegin);
			// Gate bits come from the flags word the outer draw hook already
			// loaded: one snapshot per draw keeps every layer's gating
			// consistent even if an input-thread toggle lands mid-draw.
			const bool activeShaderOverrides =
				(flagsWord & DX12HotPathState::FLAG_SHADER_OVERRIDES) != 0;
			DX12SimulateContext *mutableRuntimeState =
				const_cast<DX12SimulateContext*>(&runtimeState);
			// The runtime deliberately preserves this cache across command-list Reset.
			// Using a second TLS cache here defeated that ownership model, mixed entries
			// from unrelated command lists, and forced every draw through a much larger
		// LRU. Keep hash state resident with the command list whose IA generations
		// form the key, matching DX11's context-local binding state.
		DX12IaHashStateCache *iaHashStateCache =
			&mutableRuntimeState->resolvedDraw.iaHashStateCache;
		// Bind-time static IA replacement (plan step 3.2): restore any stale
		// redirected bindings before the decision/cache layer reads IA state.
		RestoreStaleStaticIaBindings(
			commandList, mutableRuntimeState, callbacks);
		// SetPipelineState compiles the immutable PSO policy.  The outer draw
		// hook may already have consumed that resident decision to reject a
		// Noop PSO; carry it into the interpreter instead of resolving the same
		// policy a second time for this Draw.
		const bool precompiledDecisionStillCurrent =
			precompiledDrawDecision && precompiledDrawDecision->resolved &&
			precompiledDrawDecision->pipelineState == runtimeState.pipelineState &&
			precompiledDrawDecision->reloadGeneration ==
				DX12ModGetReloadGenerationFast() &&
			precompiledDrawDecision->MatchesGlobals(activeShaderOverrides);
		const DX12CompiledDrawDecision *drawDecision =
			precompiledDecisionStillCurrent ? precompiledDrawDecision :
			DX12CommandListRuntime::EnsureDrawDecision(
				mutableRuntimeState, activeShaderOverrides);
		DX12_PROF_CPU_STAGE(
			"IaReplacement",
			"ensure_draw_decision",
			draw.indexed ? 1u : 0u,
			1,
			DX12_DIAG_ELAPSED_US(psoDecisionBegin));
		if (!drawDecision) {
			DX12_PROF_STAGE_END(DrawPsoEarlyExit);
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
			// Plan fix A: a live static-template IA replacement must be
			// restored before any draw whose decision does not carry the same
			// template (PSO switched away, or the template was regenerated by
			// a config reload). This is the deferred half of the old per-draw
			// apply+restore; it now runs once per PSO transition instead of on
			// every draw.
			if (mutableRuntimeState->staticTemplateIaApplied &&
			    (!drawDecision->staticReplacementReady ||
			     drawDecision->staticReplacementSnapshot.get() !=
				     mutableRuntimeState->staticTemplateReplacement.get())) {
				DX12IaReplacementExecutor::RestoreStaticTemplateIa(
					commandList, mutableRuntimeState, callbacks);
			}
			const bool autoCheckGraphics =
				(flagsWord & DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS) != 0;
			if (!autoCheckGraphics &&
			    DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawApply) &&
			    drawDecision->staticReplacementReady &&
			    drawDecision->staticReplacementSnapshot) {
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"static_pso_replacement_hit",
				draw.indexed ? 1u : 0u,
				1,
				DX12_DIAG_ELAPSED_US(psoDecisionBegin));
			DX12_PROF_STAGE_END(DrawPsoEarlyExit);
			DX12_PROF_COUNT("IaDrawOverrideCheck");
			DX12_PROF_STAGE_BEGIN(DrawApplyAndExecute);
			DX12_DIAG_QPC(applyBegin);
			bool applied = false;
			if (DX12ModNeedsPreSkinningUavProbe()) {
				// Pre-skin keeps per-draw apply+restore semantics: its VB
				// content is GPU-rewritten every frame, so a retained
				// replacement would go stale within the same frame.
				applied = DX12IaReplacementExecutor::ApplyStaticTemplateAndExecute(
						commandList,
						draw,
						*drawDecision->staticReplacementSnapshot,
						runtimeState,
						callbacks);
			} else {
				// Plan fix A: apply the template IA once and keep it applied;
				// the restore is deferred to PSO change / game rebind.
				applied = DX12IaReplacementExecutor::ApplyStaticTemplateLazy(
						commandList,
						draw,
						drawDecision->staticReplacementSnapshot,
						mutableRuntimeState,
						callbacks);
			}
			if (applied) {
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"apply_static_pso_replacement",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(applyBegin));
				DX12_PROF_STAGE_END(DrawApplyAndExecute);
				DX12_PROF_STAGE_END(DrawOverride);
				return true;
			}
			DX12_PROF_CPU_STAGE(
				"IaReplacement",
				"apply_static_pso_replacement_failed",
				draw.indexed ? 1u : 0u,
				1,
				DX12_DIAG_ELAPSED_US(applyBegin));
			DX12_PROF_STAGE_END(DrawApplyAndExecute);
		}
		if (drawDecision->kind == DX12CompiledDrawDecisionKind::NoopNeverMatches) {
			if (autoCheckGraphics) {
				DX12_PROF_STAGE_END(DrawPsoEarlyExit);
				DX12ModIaReplacement &iaReplacement =
					DX12IaReplacementExecutor::DrawReplacementScratch();
				DX12IaHashState autoIa;
				if (DX12ModPrepareAutoCheckDrawReplacement(
						commandList, runtimeState, draw.Parameters(), &iaReplacement, &autoIa) &&
					DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawApply)) {
					if (DX12IaReplacementExecutor::ApplyAndExecute(
							commandList, draw, autoIa, &iaReplacement, runtimeState, callbacks)) {
						DX12_PROF_STAGE_END(DrawOverride);
						return true;
					}
				}
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
			// Plan step 3.3: the decision was compiled with no IA targets, no
			// descriptor targets and no skip, so no draw on this PSO can ever
			// match. Return before building any negative-cache key (bound-draw,
			// IA-state or fast-reject) or touching the pre-skin generation.
			DX12_PROF_STAGE_END(DrawPsoEarlyExit);
			DX12_PROF_STAGE_END(DrawOverride);
			return false;
		}
		if (drawDecision->NeedsDescriptorMatch())
			DX12_PROF_COUNT("Rm.DrawDecisionDescriptorDraws");
		DX12_PROF_STAGE_END(DrawPsoEarlyExit);

		// Bound-state draw-result cache: when PSO, IA state, root descriptors,
		// and descriptor heap haven't changed since the last negative result on
		// this command list, the override decision must be identical. This skips
		// the entire multi-layer dynamic chain (IA hash, descriptor prefilter,
		// resource hash lookup, candidate matching). Only negative results are
		// cached in this phase; positive hits still execute the full path.
		const UINT64 preSkinGeneration = DX12ModGetPreSkinActiveGenerationFast();
		const UINT64 boundHeapVersion = runtimeState.cbvSrvUavHeapVersion;
		// A pure IA-content decision (IB/VB hash targets, no descriptor
		// targets, no draw-SRV patch, no pre-skin, no capture/hunt) does not
		// depend on the graphics descriptor query serial, heap identity,
		// heap version or root signature. Those change every frame in most
		// games, so comparing them here would force the bound-draw cache to
		// miss on every draw even though the IA state is unchanged - the
		// exact cost DX11 avoids by keying its region-hash caches on the
		// buffer, not the descriptor pipeline. Only compare descriptor state
		// when the compiled decision can actually observe it.
		const bool boundCacheCompareDescriptorState =
			drawDecision->targetPlanHasDescriptorTargets ||
			drawDecision->directTargetPlan.hasDescriptorTargets ||
			(flagsWord &
				(DX12HotPathState::FLAG_HUNT_ENABLED |
				 DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE |
				 DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE)) != 0;
		// Draw-argument comparison is only required when the negative result
		// can depend on draw context: count-sensitive prefilter tables, plans
		// with descriptor targets (their section filtering is count-based),
		// or shader overrides with draw-arg filters. For pure-IA plans
		// without count tables, "no override candidate for this bound state"
		// is a property of the bound views alone (DX11: hash saved at bind
		// time), so the negative cache can hit across different draw args.
		const bool boundCacheCompareDrawArgs =
			DX12ModIaPrefilterCountSensitive() ||
			drawDecision->targetPlanHasDescriptorTargets ||
			drawDecision->directTargetPlan.hasDescriptorTargets ||
			!drawDecision->shaderOverrideNegativeCacheAllowed;
		DX12BoundDrawResultCache &boundDrawCache =
			mutableRuntimeState->resolvedDraw.boundDrawResult;
		DX12_DIAG_QPC(boundCacheBegin);
		DX12BoundDrawResultCache::MissReason boundCacheMissReason =
			DX12BoundDrawResultCache::MissReason::None;
		const bool boundCacheHit = !autoCheckGraphics && boundDrawCache.Matches(
				runtimeState.iaEpoch,
				runtimeState.iaContentEpoch,
				DX12GetIaHashContentGeneration(),
				runtimeState.graphicsDescriptorQuerySerial,
				runtimeState.pipelineState,
				drawDecision->reloadGeneration,
				preSkinGeneration,
				runtimeState.cbvSrvUavHeap,
				boundHeapVersion,
				runtimeState.graphicsRootSignature,
				draw,
				boundCacheCompareDescriptorState,
				boundCacheCompareDrawArgs,
				&boundCacheMissReason);
		if (!boundCacheHit) {
			// Per-term miss attribution: which comparison rejected the cached
			// result decides whether this cache can be made to hit at all.
			DX12_PROF_COUNT(
				DX12BoundDrawResultCache::MissCounterName(boundCacheMissReason));
		}
		DX12_PROF_CPU_STAGE(
			"IaReplacement",
			boundCacheHit ? "bound_cache_compare_hit" : "bound_cache_compare_miss",
			draw.indexed ? 1u : 0u,
			1,
			DX12_DIAG_ELAPSED_US(boundCacheBegin));
		if (boundCacheHit) {
			if (!boundDrawCache.hasOverride) {
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"bound_draw_cache_hit_negative",
					draw.indexed ? 1u : 0u,
					1,
					0);
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
		}
		auto StoreBoundDrawNegative = [&](bool drawArgsSensitive = true) {
			DX12_DIAG_QPC(storeBegin);
			boundDrawCache.Capture(
				runtimeState.iaEpoch,
				runtimeState.iaContentEpoch,
				DX12GetIaHashContentGeneration(),
				runtimeState.graphicsDescriptorQuerySerial,
				runtimeState.pipelineState,
				drawDecision->reloadGeneration,
				preSkinGeneration,
				runtimeState.cbvSrvUavHeap,
				boundHeapVersion,
				runtimeState.graphicsRootSignature,
				draw,
				false,
				drawArgsSensitive);
			DX12_PROF_CPU_STAGE(
				"IaReplacement",
				"store_bound_negative",
				draw.indexed ? 1u : 0u,
				1,
				DX12_DIAG_ELAPSED_US(storeBegin));
		};

		DX12_PROF_COUNT("IaDrawOverrideCheck");
		// DX12ModIaReplacement embeds a draw-SRV binding snapshot and several
		// vectors, so it is deliberately NOT constructed here: draws that exit
		// through the negative caches below never need it. It is declared right
		// before the prepare/apply block that actually uses it.
		DX12IaHashState iaState;
		const DX12IaHashState *activeIaState = &iaState;
		// Cheap negative cache lookup uses PSO, IA view identity, and draw args
		// before falling back to stable IA content hashing.
		const DX12IaHashTargetPlan &targetPlan = drawDecision->targetPlan;
		const DX12IaHashTargetPlan &directTargetPlan = drawDecision->directTargetPlan;
		// IA-state-level negative cache: with count-independent prefilter
		// tables, "this IA state has no override candidate" is a property of
		// the bound buffer views alone (DX11: hash saved at bind time, map
		// lookup miss ends the draw). Check it before any per-draw key
		// construction; only draw-context filters (match_first_index etc.)
		// are draw-arg dependent, and those only matter once a candidate
		// exists, which is exactly the case this cache does not short-circuit.
		// Timed on its own: with count-independent prefilter tables this cache
		// retires the large majority of non-matching draws, so its share of the
		// DrawOverride budget must be readable without the hash/probe work below.
		{
			DX12_PROF_STAGE_SCOPE(DrawOvIaStateNegCache);
		if (!autoCheckGraphics &&
		    drawDecision->directTextureChecksOnly &&
		    drawDecision->directTargetPlanResolved &&
		    directTargetPlan.hasTextureOverrideChecks &&
		    directTargetPlan.HasIaTargets() &&
		    !directTargetPlan.hasDescriptorTargets &&
		    !DX12ModIaPrefilterCountSensitive()) {
			DX12IaStateNegativeCache &iaNeg =
				mutableRuntimeState->resolvedDraw.iaStateNegative;
			// The verdict below reads the resolved hashes of the bound views
			// and probes the compiled prefilter tables. Both are functions of
			// (view metadata, plan, indexed, active pre-skin SECTION SET, reload
			// generation), so the signature is that dependency set rather than
			// the IA mutation epoch - which restarts at 1 on every command-list
			// Reset and therefore threw away a verdict the game re-records
			// identically every frame.
			//
			// The pre-skin term is the section-set identity, not the runtime
			// generation: the latter follows the per-Present clear and refill of
			// the active producer map, so keying on it evicted every stored
			// verdict exactly once per frame while the set it stands for stayed
			// identical.
			DX12IaStateNegativeHashSnapshot iaNegHashes;
			// Refresh only the hashes that the prefilter says this verdict can
			// observe. The hash path validates published resource identity and
			// unresolved ranges, so this is safe across unrelated resolve-epoch
			// churn and lets the negative cache survive that churn too. Do not put a
			// QPC scope around this every-draw lookup: the slot cache already records
			// actual rebuilds, while the enclosing stage measures the complete cost.
			DX12ModBuildIaStateNegativeHashSnapshot(
				runtimeState.ia, directTargetPlan, draw.indexed, &iaNegHashes);
			// Most hashes have no entry in the immutable reload-built index.
			// Prove that directly before constructing a raw-view signature and
			// chasing heap-owned verdict keys. Hash validation above still runs;
			// hashes with candidates retain the section-sensitive exact cache.
			if (DX12ModIaSnapshotDefinitelyAbsent(iaNegHashes)) {
				DX12_PROF_COUNT("Rm.IaDictionaryReject");
				StoreBoundDrawNegative(false);
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
			const DX12IaStateNegativeInputs iaNegInputs(
				runtimeState.ia, directTargetPlan, draw.indexed,
				drawDecision->reloadGeneration,
				DX12ModGetPreSkinSectionSetGenerationFast(),
				&iaNegHashes);
			const DX12IaStateNegativeSignature iaNegSignature =
				MakeIaStateNegativeSignature(iaNegInputs);
			const DX12IaStateNegativeCache::Entry *iaNegHit =
				DX12IaStateNegativeCache::Find(iaNeg, iaNegSignature, iaNegInputs);
			if (iaNegHit) {
				DX12_PROF_COUNT("Rm.IaNegCacheHit");
				// Any entry in the table was proven by the same dependency
				// walk performed by a cached noCandidate verdict, so only the
				// "no candidate" answer may end the draw here; a candidate
				// verdict still has to run the authoritative match path.
				if (iaNegHit->noCandidate) {
					StoreBoundDrawNegative(false);
					DX12_PROF_STAGE_END(DrawOverride);
					return false;
				}
			} else {
				DX12_PROF_COUNT("Rm.IaNegVerdictRuns");
				bool noCandidate = false;
				{
					DX12_PROF_STAGE_SCOPE(DrawOvIaNegVerdict);
					noCandidate =
						DX12ModIaStateDefinitelyHasNoCandidate(
							runtimeState.ia, directTargetPlan, draw.indexed,
							&iaNegHashes);
				}
				if (noCandidate)
					DX12_PROF_COUNT("Rm.IaNegVerdictNegative");
				else
					DX12_PROF_COUNT("Rm.IaNegVerdictCandidate");
				// Counts admitted entries, not verifications: a later hit with
				// noCandidate == false still runs the full match path.
				DX12_PROF_COUNT("Rm.IaNegVerdictCacheStores");
				DX12IaStateNegativeCache::Store(
					&iaNeg, iaNegSignature, iaNegInputs, noCandidate);
				if (noCandidate) {
					StoreBoundDrawNegative(false);
					DX12_PROF_STAGE_END(DrawOverride);
					return false;
				}
			}
		} else {
			// Counted so the phase's per-draw average can be split into draws
			// the check never even applies to and draws that pay the verdict.
			DX12_PROF_COUNT("Rm.IaNegBodySkipped");
		}
		}
		const bool targetPlanHasIaTargets = drawDecision->targetPlanHasIaTargets;
		const bool psoIaNegativeCacheSafe = drawDecision->negativeCacheSafe;
		const bool shaderOverrideNegativeCacheAllowed =
			drawDecision->shaderOverrideNegativeCacheAllowed;
		// Match DX11's "current state changed, re-evaluate now" behavior:
		// match_cs / active pre-skin can flip without IA mutations, so draw-level
		// negative caches must incorporate that generation explicitly
		// (preSkinGeneration captured above for the bound-draw cache).
		bool hasIaHashState = false;
		DX12PsoDrawFastRejectKey psoPreFilterKey;
		// Set only where psoPreFilterKey is actually built. The store below is
		// guarded by targetPlanHasIaTargets, which is weaker than the build
		// guard (targetPlanHasIaTargets && !reusedDirectIaState &&
		// hasCurrentIaTarget): without this flag the reused-direct-state path
		// stored a default-constructed all-zero key and evicted a real entry
		// from the 256-slot direct-mapped cache.
		bool psoPreFilterKeyValid = false;
		DX12IaHashState directIaState;
		const DX12IaHashState *directIaStateView = &directIaState;
		bool reusedDirectIaState = false;
		bool directDescriptorCandidateKnown = false;
		bool hasDirectDescriptorCandidate = false;
		UINT64 directGraphicsDescriptorQuerySerial = 0;
		ID3D12DescriptorHeap *directGraphicsDescriptorHeap = nullptr;
		UINT64 directGraphicsDescriptorHeapVersion = 0;
		UINT64 directDescriptorContentGeneration = 0;
		UINT64 directDescriptorResolveGeneration = 0;
		// Timed separately: resolving the direct check targets is its own
		// resident-cache probe, and its miss path ends the draw before hashing.
		{
			DX12_PROF_STAGE_SCOPE(DrawOvDirectCheckTarget);
		if (!autoCheckGraphics &&
		    drawDecision->directTextureChecksOnly && drawDecision->directTargetPlanResolved &&
		    directTargetPlan.hasTextureOverrideChecks &&
		    !DX12IaReplacementExecutor::HasCachedIaTextureOverrideCheckTarget(
			    mutableRuntimeState, directTargetPlan, draw.indexed, true)) {
			DX12_PROF_CPU_STAGE(
				"IaReplacement",
				"skip_missing_direct_check_target",
				draw.indexed ? 1u : 0u,
				1,
				0);
			DX12_PROF_COUNT("IaHashStateMiss");
			StoreBoundDrawNegative(false);
			DX12_PROF_STAGE_END(DrawOverride);
			return false;
		}
		}
		// Timed separately: this branch probes the resident negative table and the
		// descriptor heap before any IA hashing, and it is the only exit a
		// descriptor-only plan has besides the full match path.
		{
			DX12_PROF_STAGE_SCOPE(DrawOvDirectDescriptorPrefilter);
		if (!autoCheckGraphics &&
		    drawDecision->directTextureChecksOnly &&
		    drawDecision->directTargetPlanResolved &&
		    directTargetPlan.hasDescriptorTargets &&
		    !directTargetPlan.descriptorTargets.empty() &&
		    !directTargetPlan.requireAllIaBuffers) {
			directGraphicsDescriptorQuerySerial =
				runtimeState.graphicsDescriptorQuerySerial ?
					runtimeState.graphicsDescriptorQuerySerial : 1;
			directGraphicsDescriptorHeap = runtimeState.cbvSrvUavHeap;
			directGraphicsDescriptorHeapVersion =
				runtimeState.cbvSrvUavHeapVersion;
			if (directTargetPlan.HasIaTargets()) {
				directDescriptorContentGeneration = DX12GetIaHashContentGeneration();
				directDescriptorResolveGeneration = DX12GetIaHashResolveGeneration();
				if (TryFindResidentNegative(
						mutableRuntimeState,
						*drawDecision,
						preSkinGeneration,
						directDescriptorContentGeneration,
						directDescriptorResolveGeneration,
						directGraphicsDescriptorQuerySerial,
						directGraphicsDescriptorHeap,
						directGraphicsDescriptorHeapVersion,
						draw)) {
					DX12_PROF_COUNT("IaHashStateMiss");
					StoreBoundDrawNegative();
					DX12_PROF_STAGE_END(DrawOverride);
					return false;
				}
			}
			DX12_DIAG_QPC(directDescriptorBegin);
			if (drawDecision->descriptorTargetsStatic) {
				// Plan step 3.1: every descriptor texture target is an
				// unconditional static replacement already applied at
				// descriptor write time. Skip the draw-time SRV binding
				// resolution and hash candidate prefilter entirely.
				hasDirectDescriptorCandidate = true;
				directDescriptorCandidateKnown = true;
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"direct_descriptor_prefilter_static_skip",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(directDescriptorBegin));
			} else {
				hasDirectDescriptorCandidate =
					DX12ModHasAnyDirectDescriptorTextureOverrideCandidate(
						commandList,
						directTargetPlan,
						draw.vertexCount,
						draw.indexCount,
						draw.instanceCount,
						draw.firstVertex,
						draw.firstIndex,
						draw.firstInstance);
				directDescriptorCandidateKnown = true;
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					hasDirectDescriptorCandidate ?
						"direct_descriptor_prefilter_positive" :
						"direct_descriptor_prefilter_negative",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(directDescriptorBegin));
			}
			if (!directTargetPlan.HasIaTargets() &&
			    !hasDirectDescriptorCandidate) {
				StoreResidentNegative(
					mutableRuntimeState,
					*drawDecision,
					preSkinGeneration,
					0,
					0,
					directGraphicsDescriptorQuerySerial,
					directGraphicsDescriptorHeap,
					directGraphicsDescriptorHeapVersion,
					draw);
				DX12_PROF_COUNT("IaHashStateMiss");
				StoreBoundDrawNegative();
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
		}
		}
		if (drawDecision->directTextureChecksOnly &&
		    drawDecision->directTargetPlanResolved &&
		    directTargetPlan.hasTextureOverrideChecks &&
		    directTargetPlan.HasIaTargets() &&
		    !directTargetPlan.hasDescriptorTargets) {
				const UINT64 contentGeneration = DX12GetIaHashContentGeneration();
				const UINT64 resolveGeneration = DX12GetIaHashResolveGeneration();
				// Timed separately from the probe below: this resident-negative
				// lookup is key construction plus a table probe, and it is the
				// first point where a draw without a candidate can leave the
				// direct IA path.
				{
					DX12_PROF_STAGE_SCOPE(DrawOvDirectIaPrefilter);
				if (TryFindResidentNegative(mutableRuntimeState,
						*drawDecision, preSkinGeneration,
						contentGeneration, resolveGeneration,
						0, nullptr, 0, draw)) {
					DX12_PROF_COUNT("IaHashStateMiss");
					StoreBoundDrawNegative();
					DX12_PROF_STAGE_END(DrawOverride);
					return false;
				}

			DX12_DIAG_QPC(directPrefilterBegin);
			const bool hasPotentialDirectCandidate =
				DX12ModHasAnyPotentialDirectIaTextureOverrideCandidate(
					runtimeState.ia,
					directTargetPlan,
					draw.indexed,
					draw.vertexCount,
					draw.indexCount,
					draw.instanceCount,
					draw.firstVertex,
					draw.firstIndex,
					draw.firstInstance);
			DX12_PROF_CPU_STAGE(
				"IaReplacement",
				hasPotentialDirectCandidate ?
					"direct_ia_prefilter_positive" :
					"direct_ia_prefilter_negative",
				draw.indexed ? 1u : 0u,
				1,
				DX12_DIAG_ELAPSED_US(directPrefilterBegin));
			if (!hasPotentialDirectCandidate) {
				StoreResidentNegative(
					mutableRuntimeState,
					*drawDecision,
					preSkinGeneration,
					contentGeneration,
					resolveGeneration,
					0,
					nullptr,
					0,
					draw);
				DX12_PROF_COUNT("IaHashStateMiss");
				StoreBoundDrawNegative();
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
				}

				// The direct probe and the full override path consume the same stable IA
				// hash state. Cache it before building the probe key so a negative probe
				// hit does not require re-hashing the same draw region first.
				// Timed on its own: the hash-state build/reuse and the direct
				// candidate probe are the only real hashing work this plan can do
				// on the NOT-matched path, so they need a phase of their own.
				{
					DX12_PROF_STAGE_SCOPE(DrawOvDirectIaProbe);
				DX12_DIAG_QPC(directProbeBuildBegin);
				DX12IaHashStateCacheKey directHashCacheKey =
					DX12CommandListRuntime::BuildIaHashStateCacheKeyForTargetsCached(
						mutableRuntimeState,
						0,
						directTargetPlan,
						draw.indexed,
						draw.vertexCount,
						draw.indexCount,
						draw.firstVertex,
						draw.firstIndex,
						draw.baseVertex);
				bool directHashFound = false;
				const bool residentDirectHashCacheHit = TryLoadResolvedIaHashBuild(
					&mutableRuntimeState->resolvedDraw.lastDirectIaHashBuild,
					directHashCacheKey,
					&directIaStateView,
					&directHashFound);
				bool directHashCacheHit = residentDirectHashCacheHit;
				if (!directHashCacheHit) {
					directHashCacheHit = DX12IaHashStateCacheUtils::TryLoad(
						iaHashStateCache,
						directHashCacheKey,
						&directIaStateView,
						&directHashFound);
				}
				if (!directHashCacheHit) {
					directHashFound = DX12CommandListRuntime::BuildIaHashStateForTargetsCached(
						&mutableRuntimeState->ia,
						directTargetPlan,
						draw.indexed,
						draw.vertexCount,
						draw.indexCount,
						draw.firstVertex,
						draw.firstIndex,
						draw.baseVertex,
						&directIaState);
					bool directHashCacheEvicted = false;
					const DX12IaHashState *storedDirectState =
						DX12IaHashStateCacheUtils::Store(
							iaHashStateCache,
							directHashCacheKey,
							directHashFound,
							std::move(directIaState),
							&directHashCacheEvicted);
					if (storedDirectState)
						directIaStateView = storedDirectState;
					if (directIaStateView) {
						StoreResolvedIaHashBuild(
							&mutableRuntimeState->resolvedDraw.lastDirectIaHashBuild,
							directHashCacheKey,
							directHashFound,
							*directIaStateView);
					}
					if (directHashCacheEvicted)
						DX12_PROF_COUNT("Rm.DrawDecisionIaHashCacheEvictions");
				} else if (!residentDirectHashCacheHit && directIaStateView) {
					StoreResolvedIaHashBuild(
						&mutableRuntimeState->resolvedDraw.lastDirectIaHashBuild,
						directHashCacheKey,
						directHashFound,
						*directIaStateView);
				}
				if (directHashFound) {
					DX12_PROF_CPU_STAGE(
						"IaReplacement",
						directHashCacheHit ?
							"direct_ia_probe_state_cache_hit" :
							"build_direct_ia_probe_state",
						draw.indexed ? 1u : 0u,
						1,
						DX12_DIAG_ELAPSED_US(directProbeBuildBegin));

					DX12_PROF_COUNT("Rm.DrawDecisionDirectProbeCacheLookups");
					DX12_DIAG_QPC(directProbeMatchBegin);
					bool hasDirectCandidate = false;
					const bool directCandidateCacheHit =
						TryLoadDirectIaCandidate(
							&mutableRuntimeState->resolvedDraw,
							directHashCacheKey,
							draw,
							drawDecision->directTargetDrawMatchUsage,
							&hasDirectCandidate);
					if (!directCandidateCacheHit) {
						hasDirectCandidate =
							DX12ModHasAnyDirectIaTextureOverrideCandidate(
								*directIaStateView,
								directTargetPlan,
								draw.indexed,
								draw.vertexCount,
								draw.indexCount,
								draw.instanceCount,
								draw.firstVertex,
								draw.firstIndex,
								draw.firstInstance);
						const bool directCandidateCacheEvicted = StoreDirectIaCandidate(
							&mutableRuntimeState->resolvedDraw,
							directHashCacheKey,
							draw,
							drawDecision->directTargetDrawMatchUsage,
							hasDirectCandidate);
						DX12_PROF_COUNT("Rm.DrawDecisionDirectProbeCacheMisses");
						DX12_PROF_COUNT("Rm.DrawDecisionDirectProbeCacheStores");
						if (directCandidateCacheEvicted)
							DX12_PROF_COUNT("Rm.DrawDecisionDirectProbeCacheEvictions");
					} else {
						DX12_PROF_COUNT("Rm.DrawDecisionDirectProbeCacheHits");
						if (hasDirectCandidate)
							DX12_PROF_COUNT("Rm.DrawDecisionDirectProbeCachePositiveHits");
						else
							DX12_PROF_COUNT("Rm.DrawDecisionDirectProbeCacheNegativeHits");
					}
					DX12_PROF_CPU_STAGE(
						"IaReplacement",
						directCandidateCacheHit ?
							(hasDirectCandidate ?
								"direct_ia_candidate_positive_hit" :
								"direct_ia_candidate_negative_hit") :
							(hasDirectCandidate ?
								"direct_ia_probe_positive_result" :
								"direct_ia_probe_negative_result"),
						draw.indexed ? 1u : 0u,
						1,
						DX12_DIAG_ELAPSED_US(directProbeMatchBegin));
					if (!hasDirectCandidate) {
						StoreResidentNegative(mutableRuntimeState, *drawDecision,
							preSkinGeneration,
							contentGeneration, resolveGeneration,
							0, nullptr, 0, draw);
						DX12_PROF_CPU_STAGE(
							"IaReplacement",
							"skip_direct_ia_probe_miss",
							draw.indexed ? 1u : 0u,
							1,
							0);
						DX12_PROF_COUNT("IaHashStateMiss");
						StoreBoundDrawNegative();
						DX12_PROF_STAGE_END(DrawOverride);
						return false;
					}
					if (targetPlan.HasSameIaHashTargets(directTargetPlan)) {
						activeIaState = directIaStateView;
						hasIaHashState = true;
						reusedDirectIaState = true;
						DX12_PROF_CPU_STAGE(
							"IaReplacement",
							"reuse_direct_ia_state",
							draw.indexed ? 1u : 0u,
							1,
							0);
					}
				} else {
					DX12_PROF_CPU_STAGE(
						"IaReplacement",
						"build_direct_ia_probe_state_failed",
						draw.indexed ? 1u : 0u,
						1,
						DX12_DIAG_ELAPSED_US(directProbeBuildBegin));
				}
				}
		}
		// Timed separately: a plan that carries both descriptor and IA targets
		// reaches this prefilter only after the descriptor probe already passed,
		// so the IA prefilter is the last cheap reject before full hashing.
		{
			DX12_PROF_STAGE_SCOPE(DrawOvMixedPrefilter);
		if (!autoCheckGraphics &&
		    drawDecision->directTextureChecksOnly &&
		    drawDecision->directTargetPlanResolved &&
		    directTargetPlan.hasTextureOverrideChecks &&
		    directTargetPlan.hasDescriptorTargets &&
		    directTargetPlan.HasIaTargets() &&
		    !directTargetPlan.requireAllIaBuffers &&
		    directDescriptorCandidateKnown &&
		    !hasDirectDescriptorCandidate) {
			DX12_DIAG_QPC(mixedPrefilterBegin);
			const bool hasPotentialDirectIaCandidate =
				DX12ModHasAnyPotentialDirectIaTextureOverrideCandidate(
					runtimeState.ia,
					directTargetPlan,
					draw.indexed,
					draw.vertexCount,
					draw.indexCount,
					draw.instanceCount,
					draw.firstVertex,
					draw.firstIndex,
					draw.firstInstance);
			DX12_PROF_CPU_STAGE(
				"IaReplacement",
				hasPotentialDirectIaCandidate ?
					"mixed_direct_prefilter_ia_positive" :
					"mixed_direct_prefilter_ia_negative",
				draw.indexed ? 1u : 0u,
				1,
				DX12_DIAG_ELAPSED_US(mixedPrefilterBegin));
			if (!hasPotentialDirectIaCandidate) {
				StoreResidentNegative(
					mutableRuntimeState,
					*drawDecision,
					preSkinGeneration,
					directDescriptorContentGeneration,
					directDescriptorResolveGeneration,
					directGraphicsDescriptorQuerySerial,
					directGraphicsDescriptorHeap,
					directGraphicsDescriptorHeapVersion,
					draw);
				DX12_PROF_COUNT("IaHashStateMiss");
				StoreBoundDrawNegative();
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
		}
		}
		const bool hasCurrentIaTarget =
			!targetPlanHasIaTargets ||
			DX12IaReplacementExecutor::HasCachedIaTextureOverrideCheckTarget(
				mutableRuntimeState,
				targetPlan,
				draw.indexed,
				false);
		if (targetPlanHasIaTargets && !reusedDirectIaState && hasCurrentIaTarget) {
				DX12_DIAG_QPC(iaKeyBegin);
			DX12IaHashStateCacheKey iaCacheKey =
				DX12CommandListRuntime::BuildIaHashStateCacheKeyForTargetsCached(
					mutableRuntimeState,
					1,
					targetPlan,
					draw.indexed,
					draw.vertexCount,
					draw.indexCount,
					draw.firstVertex,
					draw.firstIndex,
					draw.baseVertex);
			DX12_PROF_CPU_STAGE(
				"IaReplacement",
				"build_ia_cache_key",
				draw.indexed ? 1u : 0u,
				1,
				DX12_DIAG_ELAPSED_US(iaKeyBegin));
			psoPreFilterKey = DX12IaReplacementExecutor::MakeDrawFastRejectKey(
				runtimeState.pipelineState,
				drawDecision->reloadGeneration,
				preSkinGeneration,
				targetPlan,
				drawDecision->targetDrawMatchUsage,
				iaCacheKey.iaViewFingerprint,
				0,
				draw);
			psoPreFilterKey.explicitStages = drawDecision->explicitStages;
			psoPreFilterKeyValid = true;
			if (DX12IaReplacementExecutor::TryFindPsoDrawFastReject(psoPreFilterKey)
				&& !drawDecision->targetPlanHasDescriptorTargets) {
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"pso_view_negative_hit",
					draw.indexed ? 1u : 0u,
					1,
					0);
				DX12_PROF_COUNT("IaHashStateMiss");
				StoreBoundDrawNegative();
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
			DX12_PROF_COUNT("Rm.DrawDecisionIaHashCacheLookups");
			DX12_DIAG_QPC(iaCacheBegin);
			bool iaHashCacheHit = TryLoadResolvedIaHashBuild(
				&mutableRuntimeState->resolvedDraw.lastFullIaHashBuild,
				iaCacheKey,
				&activeIaState,
				&hasIaHashState);
			if (!iaHashCacheHit) {
				iaHashCacheHit = DX12IaHashStateCacheUtils::TryLoad(
					iaHashStateCache,
					iaCacheKey,
					&activeIaState,
					&hasIaHashState);
			}
			if (iaHashCacheHit) {
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"ia_hash_cache_hit",
					draw.indexed ? 1u : 0u,
					hasIaHashState ? 1 : 0,
					DX12_DIAG_ELAPSED_US(iaCacheBegin));
				DX12_PROF_COUNT("Rm.DrawDecisionIaHashCacheHits");
				if (!hasIaHashState)
					DX12_PROF_COUNT("Rm.DrawDecisionIaHashCacheNegativeHits");
				if (activeIaState) {
					StoreResolvedIaHashBuild(
						&mutableRuntimeState->resolvedDraw.lastFullIaHashBuild,
						iaCacheKey,
						hasIaHashState,
						*activeIaState);
				}
			} else {
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"ia_hash_cache_miss",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(iaCacheBegin));
				DX12_PROF_COUNT("Rm.DrawDecisionIaHashCacheMisses");
				DX12_PROF_COUNT("Rm.DrawDecisionIaHashDraws");
				DX12_PROF_STAGE_BEGIN(DrawBuildIaHash);
				DX12_DIAG_QPC(buildHashBegin);
				hasIaHashState = DX12CommandListRuntime::BuildIaHashStateForTargetsCached(
					&mutableRuntimeState->ia, targetPlan, draw.indexed, draw.vertexCount, draw.indexCount,
					draw.firstVertex, draw.firstIndex, draw.baseVertex, &iaState);
				activeIaState = &iaState;
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"build_ia_hash_state",
					draw.indexed ? 1u : 0u,
					hasIaHashState ? 1 : 0,
					DX12_DIAG_ELAPSED_US(buildHashBegin));
				DX12_PROF_STAGE_END(DrawBuildIaHash);
				DX12_DIAG_QPC(storeHashBegin);
				bool cacheEvicted = false;
				const DX12IaHashState *storedIaState = DX12IaHashStateCacheUtils::Store(
					iaHashStateCache,
					iaCacheKey,
					hasIaHashState,
					std::move(iaState),
					&cacheEvicted);
				if (storedIaState)
					activeIaState = storedIaState;
				if (activeIaState) {
					StoreResolvedIaHashBuild(
						&mutableRuntimeState->resolvedDraw.lastFullIaHashBuild,
						iaCacheKey,
						hasIaHashState,
						*activeIaState);
				}
				if (cacheEvicted)
					DX12_PROF_COUNT("Rm.DrawDecisionIaHashCacheEvictions");
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"store_ia_hash_cache",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(storeHashBegin));
				DX12_PROF_COUNT("Rm.DrawDecisionIaHashCacheStores");
			}
			if (hasIaHashState)
				DX12_PROF_COUNT("IaHashStateHit");
			else
				DX12_PROF_COUNT("IaHashStateMiss");
		} else {
			if (targetPlanHasIaTargets && reusedDirectIaState && hasCurrentIaTarget)
				DX12_PROF_COUNT("IaHashStateHit");
			else
				DX12_PROF_COUNT("IaHashStateMiss");
		}
		if (autoCheckGraphics || !drawDecision->directTextureChecksOnly || hasIaHashState || !targetPlanHasIaTargets ||
		    drawDecision->targetPlanHasDescriptorTargets) {
			if (autoCheckGraphics && (!hasIaHashState || !targetPlan.requireAllIaBuffers)) {
				DX12IaHashTargetPlan fullIaPlan;
				fullIaPlan.requireAllIaBuffers = true;
				hasIaHashState = DX12CommandListRuntime::BuildIaHashStateForTargetsCached(
					&mutableRuntimeState->ia, fullIaPlan, draw.indexed, draw.vertexCount, draw.indexCount,
					draw.firstVertex, draw.firstIndex, draw.baseVertex, &iaState);
				activeIaState = &iaState;
			}
			const bool canUsePsoIaNegativeCache =
				!autoCheckGraphics && psoIaNegativeCacheSafe && (!targetPlanHasIaTargets || hasIaHashState);
			const bool skipDirectDescriptorTargets =
				!autoCheckGraphics &&
				drawDecision->directTextureChecksOnly &&
				directDescriptorCandidateKnown &&
				!hasDirectDescriptorCandidate;
			DX12PsoDrawFastRejectKey psoIaNegKey;

			// PSO and IA negative cache.
			if (canUsePsoIaNegativeCache) {
				DX12_PROF_STAGE_BEGIN(DrawPsoIaNegCache);
				DX12_DIAG_QPC(negKeyBegin);
				psoIaNegKey = DX12IaReplacementExecutor::MakePsoIaNegativeKey(
					runtimeState.pipelineState,
					drawDecision->reloadGeneration,
					preSkinGeneration,
					targetPlan,
					drawDecision->targetDrawMatchUsage,
					*activeIaState,
					draw);
				psoIaNegKey.explicitStages = drawDecision->explicitStages;
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"build_pso_ia_negative_key",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(negKeyBegin));
				DX12_DIAG_QPC(negLookupBegin);
				if (DX12IaReplacementExecutor::TryFindPsoDrawFastReject(psoIaNegKey)) {
					DX12_PROF_CPU_STAGE(
						"IaReplacement",
						"pso_ia_negative_hit",
						draw.indexed ? 1u : 0u,
						1,
						DX12_DIAG_ELAPSED_US(negLookupBegin));
					DX12_PROF_STAGE_END(DrawPsoIaNegCache);
					StoreBoundDrawNegative();
					DX12_PROF_STAGE_END(DrawOverride);
					return false;
				}
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"pso_ia_negative_miss",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(negLookupBegin));
				DX12_PROF_STAGE_END(DrawPsoIaNegCache);
			}

			DX12_PROF_STAGE_BEGIN(DrawModPrepareOverride);
			DX12_DIAG_QPC(prepareBegin);
			// Reused scratch instead of a per-draw instance: this evaluation is
			// reached by ~98% of draws (see the note at IaDrawOverrideCheck).
			// DrawReplacementScratch hands it back in its default state; the
			// counter tells how many draws reach this point (entering the
			// function above is not the same thing).
			DX12_PROF_COUNT("Rm.DrawOverridePrepare");
			DX12ModIaReplacement &iaReplacement =
				DX12IaReplacementExecutor::DrawReplacementScratch();
			std::shared_ptr<const DX12ModIaReplacement> generatedStaticReplacement;
			bool evaluatedDynamicCommands;
			const bool preparedReplacement = DX12ModPrepareShaderOverrideReplacement(
				commandList, runtimeState.pipelineState, activeShaderOverrides,
				*activeIaState, draw.Parameters(),
				*drawDecision,
				&iaReplacement, evaluatedDynamicCommands,
				!autoCheckGraphics && shaderOverrideNegativeCacheAllowed,
				runtimeState.device,
				skipDirectDescriptorTargets,
				&generatedStaticReplacement);
			if (generatedStaticReplacement) {
				mutableRuntimeState->drawDecision.staticReplacementSnapshot =
					std::move(generatedStaticReplacement);
				mutableRuntimeState->drawDecision.staticReplacementReady = true;
			}
			if (preparedReplacement) {
				if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawApply)) {
					DX12_PROF_STAGE_END(DrawModPrepareOverride);
					DX12_PROF_STAGE_END(DrawOverride);
					return false;
				}
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"prepare_shader_override_match",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(prepareBegin));
				DX12_PROF_STAGE_END(DrawModPrepareOverride);
				DX12_PROF_STAGE_BEGIN(DrawApplyAndExecute);
				DX12_DIAG_QPC(applyBegin);
				if (DX12IaReplacementExecutor::ApplyAndExecute(
					commandList, draw, *activeIaState, &iaReplacement, runtimeState, callbacks)) {
					DX12_PROF_CPU_STAGE(
						"IaReplacement",
						"apply_and_execute_match",
						draw.indexed ? 1u : 0u,
						1,
						DX12_DIAG_ELAPSED_US(applyBegin));
					DX12_PROF_STAGE_END(DrawApplyAndExecute);
					DX12_PROF_STAGE_END(DrawOverride);
					return true;
				}
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"apply_and_execute_failed",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(applyBegin));
				DX12_PROF_STAGE_END(DrawApplyAndExecute);
			} else {
				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"prepare_shader_override_miss",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(prepareBegin));
				DX12_PROF_STAGE_END(DrawModPrepareOverride);
			}

			// A branch or assignment must run again even with identical bindings
			// and arguments (it can read globals or have per-draw side effects).
			if (evaluatedDynamicCommands) {
				DX12_PROF_STAGE_END(DrawOverride);
				return false;
			}
			if (canUsePsoIaNegativeCache) {
				// No match: store both the full negative key and cheap-to-full map.
				DX12_DIAG_QPC(negStoreBegin);
				DX12IaReplacementExecutor::StorePsoDrawFastReject(psoIaNegKey);
				if (targetPlanHasIaTargets && psoPreFilterKeyValid)
					DX12IaReplacementExecutor::StorePsoDrawFastReject(psoPreFilterKey);

				DX12_PROF_CPU_STAGE(
					"IaReplacement",
					"store_pso_ia_negative",
					draw.indexed ? 1u : 0u,
					1,
					DX12_DIAG_ELAPSED_US(negStoreBegin));
			}
			if (skipDirectDescriptorTargets) {
				StoreResidentNegative(
					mutableRuntimeState,
					*drawDecision,
					preSkinGeneration,
					directDescriptorContentGeneration,
					directDescriptorResolveGeneration,
					directGraphicsDescriptorQuerySerial,
					directGraphicsDescriptorHeap,
					directGraphicsDescriptorHeapVersion,
					draw);
			}
			StoreBoundDrawNegative();
			DX12_PROF_STAGE_END(DrawOverride);
			return false;
		}
		if (drawDecision->hasShaderOverrideSkip) {
			DX12_PROF_STAGE_END(DrawOverride);
			return true;
		}
		StoreBoundDrawNegative();
		DX12_PROF_STAGE_END(DrawOverride);
		return false;
	}
};



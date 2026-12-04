// Wrapper runtime utilities for frame presentation and overlay wiring.
// Split from DX12Presentation.h; keep declarations in the layer that owns them.
#pragma once

#include "../Core/DX12RecordingVariants.h"

#include "DXGIHookRuntime.h"
#include "../Core/Models/DX12PipelineStream.h"
#include "../ModRuntime/DX12CustomCompute.h"
#include "../Runtime/DX12SubmitWakeTrace.h"
#include "../Runtime/DX12GpuTimeline.h"

// Frame-boundary breadcrumb DX12MarkStage is declared in Core/Diag/DX12Diag.h
// (TIMING: real store; RELEASE: inline no-op).

class DX12WrapperRuntimeUtils
{
public:
	// DX11 consumes presets after input callbacks but before [Present] pre.
	// Configurations without presets retain the existing input sampling point.
	static bool RunPresentPre(IDXGISwapChain *swapChain, DX12PresentCall &call,
		std::optional<DX12FrameInput> &input, bool &keysProcessed)
	{
		keysProcessed = DX12ModHasPresets();
		// A mixed [Present] has already run its caller on a game draw. Sample
		// its signals together with the elements that actually reach the queue.
		call.settlePresetsAfterOverlay = keysProcessed && DX12ModHasDrawTriggeredPresentPresets();
		if (keysProcessed) {
			input = DXGIHookRuntime::ConsumeUiActionsForFrame(swapChain);
			if (call.settlePresetsAfterOverlay)
				DX12ModCaptureFrameKeyboard(input);
			else
				DX12ModProcessIdleFrameKeys(swapChain, input);
		}
		const bool composed = DX12ModRunPresentPhase(swapChain, call, false);
		if (!keysProcessed)
			input = DXGIHookRuntime::ConsumeUiActionsForFrame(swapChain);
		return composed;
	}

	static IUnknown *UnwrapD3D12Child(IUnknown *object)
	{
		return DX12Wrapper::Unwrap(object);
	}

	static ID3D12CommandAllocator *UnwrapCommandAllocator(ID3D12CommandAllocator *allocator)
	{
		return reinterpret_cast<ID3D12CommandAllocator*>(UnwrapD3D12Child(allocator));
	}

	static ID3D12CommandSignature *UnwrapCommandSignature(ID3D12CommandSignature *signature)
	{
		return reinterpret_cast<ID3D12CommandSignature*>(UnwrapD3D12Child(signature));
	}

	static ID3D12CommandList *UnwrapCommandList(ID3D12CommandList *commandList)
	{
		return reinterpret_cast<ID3D12CommandList*>(UnwrapD3D12Child(commandList));
	}

	static ID3D12DescriptorHeap *UnwrapDescriptorHeap(ID3D12DescriptorHeap *heap)
	{
		return reinterpret_cast<ID3D12DescriptorHeap*>(UnwrapD3D12Child(heap));
	}

	static ID3D12Fence *UnwrapFence(ID3D12Fence *fence)
	{
		return reinterpret_cast<ID3D12Fence*>(UnwrapD3D12Child(fence));
	}

	static ID3D12GraphicsCommandList *UnwrapGraphicsCommandList(ID3D12GraphicsCommandList *commandList)
	{
		return reinterpret_cast<ID3D12GraphicsCommandList*>(UnwrapD3D12Child(commandList));
	}

	static ID3D12Heap *UnwrapHeap(ID3D12Heap *heap)
	{
		return reinterpret_cast<ID3D12Heap*>(UnwrapD3D12Child(heap));
	}

	static ID3D12MetaCommand *UnwrapMetaCommand(ID3D12MetaCommand *metaCommand)
	{
		return reinterpret_cast<ID3D12MetaCommand*>(UnwrapD3D12Child(metaCommand));
	}

	static ID3D12Pageable *UnwrapPageable(ID3D12Pageable *pageable)
	{
		return reinterpret_cast<ID3D12Pageable*>(UnwrapD3D12Child(pageable));
	}

	static ID3D12PipelineState *UnwrapPipelineState(ID3D12PipelineState *pipelineState)
	{
		DX12_PROF_STAGE_BEGIN(UnwrapObj);
		ID3D12PipelineState *result =
			reinterpret_cast<ID3D12PipelineState*>(UnwrapD3D12Child(pipelineState));
		DX12_PROF_STAGE_END(UnwrapObj);
		return result;
	}

	static ID3D12ProtectedResourceSession *UnwrapProtectedResourceSession(
		ID3D12ProtectedResourceSession *session)
	{
		return reinterpret_cast<ID3D12ProtectedResourceSession*>(UnwrapD3D12Child(session));
	}

	static ID3D12QueryHeap *UnwrapQueryHeap(ID3D12QueryHeap *heap)
	{
		return reinterpret_cast<ID3D12QueryHeap*>(UnwrapD3D12Child(heap));
	}

	static ID3D12Resource *UnwrapResource(ID3D12Resource *resource)
	{
		return reinterpret_cast<ID3D12Resource*>(UnwrapD3D12Child(resource));
	}

	static ID3D12RootSignature *UnwrapRootSignature(ID3D12RootSignature *rootSignature)
	{
		return reinterpret_cast<ID3D12RootSignature*>(UnwrapD3D12Child(rootSignature));
	}

	static ID3D12StateObject *UnwrapStateObject(ID3D12StateObject *stateObject)
	{
		return reinterpret_cast<ID3D12StateObject*>(UnwrapD3D12Child(stateObject));
	}

	static const D3D12_GRAPHICS_PIPELINE_STATE_DESC *UnwrapGraphicsPipelineStateDesc(
		const D3D12_GRAPHICS_PIPELINE_STATE_DESC *source,
		D3D12_GRAPHICS_PIPELINE_STATE_DESC *storage)
	{
		if (!source || !storage)
			return source;
		*storage = *source;
		storage->pRootSignature = UnwrapRootSignature(source->pRootSignature);
		return storage;
	}

	static const D3D12_COMPUTE_PIPELINE_STATE_DESC *UnwrapComputePipelineStateDesc(
		const D3D12_COMPUTE_PIPELINE_STATE_DESC *source,
		D3D12_COMPUTE_PIPELINE_STATE_DESC *storage)
	{
		if (!source || !storage)
			return source;
		*storage = *source;
		storage->pRootSignature = UnwrapRootSignature(source->pRootSignature);
		return storage;
	}

	static void UnwrapStateObjectDesc(
		const D3D12_STATE_OBJECT_DESC *source,
		D3D12_STATE_OBJECT_DESC *descStorage,
		std::vector<D3D12_STATE_SUBOBJECT> *subobjectStorage,
		std::vector<D3D12_GLOBAL_ROOT_SIGNATURE> *globalRootSignatureStorage,
		std::vector<D3D12_LOCAL_ROOT_SIGNATURE> *localRootSignatureStorage,
		std::vector<D3D12_EXISTING_COLLECTION_DESC> *existingCollectionStorage,
		std::vector<D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION> *associationStorage,
		const D3D12_STATE_OBJECT_DESC **result)
	{
		if (!result)
			return;
		*result = source;
		if (!source || !descStorage || !subobjectStorage || !globalRootSignatureStorage ||
			!localRootSignatureStorage || !existingCollectionStorage || !associationStorage ||
			!source->pSubobjects || !source->NumSubobjects)
			return;

		*descStorage = *source;
		subobjectStorage->assign(source->pSubobjects, source->pSubobjects + source->NumSubobjects);
		globalRootSignatureStorage->clear();
		localRootSignatureStorage->clear();
		existingCollectionStorage->clear();
		associationStorage->clear();
		globalRootSignatureStorage->resize(source->NumSubobjects);
		localRootSignatureStorage->resize(source->NumSubobjects);
		existingCollectionStorage->resize(source->NumSubobjects);
		associationStorage->resize(source->NumSubobjects);

		for (UINT i = 0; i < source->NumSubobjects; ++i) {
			const D3D12_STATE_SUBOBJECT *sourceSubobject = &source->pSubobjects[i];
			D3D12_STATE_SUBOBJECT *activeSubobject = &(*subobjectStorage)[i];
			activeSubobject->pDesc = sourceSubobject->pDesc;

			if (!sourceSubobject->pDesc)
				continue;

			switch (sourceSubobject->Type) {
			case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
				(*globalRootSignatureStorage)[i] =
					*reinterpret_cast<const D3D12_GLOBAL_ROOT_SIGNATURE*>(sourceSubobject->pDesc);
				(*globalRootSignatureStorage)[i].pGlobalRootSignature =
					UnwrapRootSignature((*globalRootSignatureStorage)[i].pGlobalRootSignature);
				activeSubobject->pDesc = &(*globalRootSignatureStorage)[i];
				break;
			case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
				(*localRootSignatureStorage)[i] =
					*reinterpret_cast<const D3D12_LOCAL_ROOT_SIGNATURE*>(sourceSubobject->pDesc);
				(*localRootSignatureStorage)[i].pLocalRootSignature =
					UnwrapRootSignature((*localRootSignatureStorage)[i].pLocalRootSignature);
				activeSubobject->pDesc = &(*localRootSignatureStorage)[i];
				break;
			case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION:
				(*existingCollectionStorage)[i] =
					*reinterpret_cast<const D3D12_EXISTING_COLLECTION_DESC*>(sourceSubobject->pDesc);
				(*existingCollectionStorage)[i].pExistingCollection =
					UnwrapStateObject((*existingCollectionStorage)[i].pExistingCollection);
				activeSubobject->pDesc = &(*existingCollectionStorage)[i];
				break;
			case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION:
				(*associationStorage)[i] =
					*reinterpret_cast<const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION*>(sourceSubobject->pDesc);
				for (UINT associatedIndex = 0; associatedIndex < source->NumSubobjects; ++associatedIndex) {
					if ((*associationStorage)[i].pSubobjectToAssociate == &source->pSubobjects[associatedIndex]) {
						(*associationStorage)[i].pSubobjectToAssociate = &(*subobjectStorage)[associatedIndex];
						break;
					}
				}
				activeSubobject->pDesc = &(*associationStorage)[i];
				break;
			default:
				break;
			}
		}

		descStorage->pSubobjects = subobjectStorage->data();
		*result = descStorage;
	}

	static void UnwrapResourceArray(
		ID3D12Resource *const *source,
		UINT count,
		std::vector<ID3D12Resource*> *storage,
		ID3D12Resource *const **result)
	{
		if (!result)
			return;
		*result = source;
		if (!source || !storage || !count)
			return;
		storage->resize(count);
		for (UINT i = 0; i < count; ++i)
			(*storage)[i] = UnwrapResource(source[i]);
		*result = storage->data();
	}

	static void UnwrapTextureCopyLocation(
		const D3D12_TEXTURE_COPY_LOCATION *source,
		D3D12_TEXTURE_COPY_LOCATION *storage,
		const D3D12_TEXTURE_COPY_LOCATION **result)
	{
		if (!result)
			return;
		*result = source;
		if (!source || !storage)
			return;
		*storage = *source;
		storage->pResource = UnwrapResource(source->pResource);
		*result = storage;
	}

	static bool UnwrapResourceBarrier(
		const D3D12_RESOURCE_BARRIER *source,
		D3D12_RESOURCE_BARRIER *storage)
	{
		if (!source || !storage)
			return false;
		*storage = *source;
		switch (storage->Type) {
		case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
			storage->Transition.pResource = DX12Wrapper::UnwrapBarrierResource(source->Transition.pResource);
			return storage->Transition.pResource != source->Transition.pResource;
		case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
			storage->Aliasing.pResourceBefore = DX12Wrapper::UnwrapBarrierResource(source->Aliasing.pResourceBefore);
			storage->Aliasing.pResourceAfter = DX12Wrapper::UnwrapBarrierResource(source->Aliasing.pResourceAfter);
			return storage->Aliasing.pResourceBefore != source->Aliasing.pResourceBefore ||
				storage->Aliasing.pResourceAfter != source->Aliasing.pResourceAfter;
		case D3D12_RESOURCE_BARRIER_TYPE_UAV:
			storage->UAV.pResource = DX12Wrapper::UnwrapBarrierResource(source->UAV.pResource);
			return storage->UAV.pResource != source->UAV.pResource;
		default:
			return false;
		}
	}

	static bool TranslateChangedResourceBarrier(const D3D12_RESOURCE_BARRIER &source,
		D3D12_RESOURCE_BARRIER &result)
	{
		switch (source.Type) {
		case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION: {
			auto *resource = DX12Wrapper::UnwrapBarrierResource(source.Transition.pResource);
			if (resource == source.Transition.pResource)
				return false;
			result = source;
			result.Transition.pResource = resource;
			return true;
		}
		case D3D12_RESOURCE_BARRIER_TYPE_ALIASING: {
			auto *before = DX12Wrapper::UnwrapBarrierResource(source.Aliasing.pResourceBefore);
			auto *after = DX12Wrapper::UnwrapBarrierResource(source.Aliasing.pResourceAfter);
			if (before == source.Aliasing.pResourceBefore && after == source.Aliasing.pResourceAfter)
				return false;
			result = source;
			result.Aliasing = {before, after};
			return true;
		}
		case D3D12_RESOURCE_BARRIER_TYPE_UAV: {
			auto *resource = DX12Wrapper::UnwrapBarrierResource(source.UAV.pResource);
			if (resource == source.UAV.pResource)
				return false;
			result = source;
			result.UAV.pResource = resource;
			return true;
		}
		default:
			return false;
		}
	}

	static void UnwrapResourceBarrierArray(
		const D3D12_RESOURCE_BARRIER *source,
		UINT count,
		std::vector<D3D12_RESOURCE_BARRIER> *storage,
		const D3D12_RESOURCE_BARRIER **result)
	{
		if (!result)
			return;
		*result = source;
		if (!source || !storage || !count)
			return;
		DX12_PROF_COUNT("Rm.BarrierUnwrap");
		DX12_PROF_ADD_ITEMS("Rm.BarrierUnwrap", static_cast<LONG64>(count));
		const unsigned variants = DX12RecordingVariants::Mask();
		const bool reuseProbe = DX12RecordingVariants::UseBarrierBatchProbe(variants);
		const bool repeatProbe = (variants & static_cast<unsigned>(DX12RecordingVariants::Option::RepeatRecordingWork)) != 0;
		// Keep native-only arrays zero-copy. Once a wrapper is found, unwrap
		// the suffix directly: probing it first would duplicate every lookup.
		for (UINT i = 0; i < count; ++i) {
			D3D12_RESOURCE_BARRIER translated;
			if (reuseProbe) {
				if (!UnwrapResourceBarrier(&source[i], &translated))
					continue;
			} else if (!repeatProbe) {
				if (!TranslateChangedResourceBarrier(source[i], translated))
					continue;
			} else {
				const auto &barrier = source[i];
				bool changed = false;
				switch (barrier.Type) {
				case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
					changed = DX12Wrapper::UnwrapBarrierResource(barrier.Transition.pResource) != barrier.Transition.pResource;
					break;
				case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
					changed = DX12Wrapper::UnwrapBarrierResource(barrier.Aliasing.pResourceBefore) != barrier.Aliasing.pResourceBefore ||
						DX12Wrapper::UnwrapBarrierResource(barrier.Aliasing.pResourceAfter) != barrier.Aliasing.pResourceAfter;
					break;
				case D3D12_RESOURCE_BARRIER_TYPE_UAV:
					changed = DX12Wrapper::UnwrapBarrierResource(barrier.UAV.pResource) != barrier.UAV.pResource;
					break;
				}
				if (!changed)
					continue;
				UnwrapResourceBarrier(&barrier, &translated);
			}

			storage->resize(count);
			for (UINT previous = 0; previous < i; ++previous)
				(*storage)[previous] = source[previous];
			(*storage)[i] = translated;
			for (UINT remaining = i + 1; remaining < count; ++remaining)
				UnwrapResourceBarrier(&source[remaining], &(*storage)[remaining]);
			*result = storage->data();
			return;
		}
	}

	template <typename Barrier>
	static bool UnwrapBarrierResources(const Barrier *source, UINT count,
		std::vector<std::vector<Barrier>> &storage)
	{
		for (UINT i = 0; i < count; ++i) {
			auto *resource = UnwrapResource(source[i].pResource);
			if (resource == source[i].pResource)
				continue;
			auto &copy = storage.emplace_back(source, source + count);
			copy[i].pResource = resource;
			for (++i; i < count; ++i)
				copy[i].pResource = UnwrapResource(source[i].pResource);
			return true;
		}
		return false;
	}

	static void UnwrapBarrierGroups(
		const D3D12_BARRIER_GROUP *source, UINT count,
		std::vector<D3D12_BARRIER_GROUP> *groups,
		std::vector<std::vector<D3D12_TEXTURE_BARRIER>> *textures,
		std::vector<std::vector<D3D12_BUFFER_BARRIER>> *buffers,
		const D3D12_BARRIER_GROUP **result)
	{
		*result = source;
		for (UINT i = 0; source && i < count; ++i) {
			auto group = source[i];
			if (group.Type == D3D12_BARRIER_TYPE_TEXTURE && group.pTextureBarriers &&
				UnwrapBarrierResources(group.pTextureBarriers, group.NumBarriers, *textures))
				group.pTextureBarriers = textures->back().data();
			else if (group.Type == D3D12_BARRIER_TYPE_BUFFER && group.pBufferBarriers &&
				UnwrapBarrierResources(group.pBufferBarriers, group.NumBarriers, *buffers))
				group.pBufferBarriers = buffers->back().data();
			else
				continue;
			if (groups->empty())
				groups->assign(source, source + count);
			(*groups)[i] = group;
			*result = groups->data();
		}
	}

	static void STDMETHODCALLTYPE DirectQueueExecuteCommandLists(
		ID3D12CommandQueue *queue,
		UINT numCommandLists,
		ID3D12CommandList *const *commandLists)
	{
		if (queue)
			queue->ExecuteCommandLists(numCommandLists, commandLists);
	}

	static void ExecuteCommandListsDirectNative(
		ID3D12CommandQueue *queue,
		UINT numCommandLists,
		ID3D12CommandList *const *commandLists)
	{
		ID3D12CommandList *stackUnwrapped[8];
		std::vector<ID3D12CommandList*> heapUnwrapped;
		ID3D12CommandList *const *activeCommandLists = commandLists;
		if (commandLists && numCommandLists) {
			DX12_PROF_STAGE_SCOPE(QueueSubmitListUnwrap);
			ID3D12CommandList **unwrapped = stackUnwrapped;
			if (numCommandLists > ARRAYSIZE(stackUnwrapped)) {
				heapUnwrapped.resize(numCommandLists);
				unwrapped = heapUnwrapped.data();
			}
			for (UINT i = 0; i < numCommandLists; ++i)
				unwrapped[i] = UnwrapCommandList(commandLists[i]);
			activeCommandLists = unwrapped;
		}
		DX12ReadbackExecute(queue, numCommandLists, activeCommandLists, DirectQueueExecuteCommandLists);
	}

	static void STDMETHODCALLTYPE DirectDrawInstanced(
		ID3D12GraphicsCommandList *commandList,
		UINT vertexCountPerInstance,
		UINT instanceCount,
		UINT startVertexLocation,
		UINT startInstanceLocation)
	{
		if (commandList)
			commandList->DrawInstanced(
				vertexCountPerInstance, instanceCount, startVertexLocation, startInstanceLocation);
	}

	static void STDMETHODCALLTYPE DirectDrawIndexedInstanced(
		ID3D12GraphicsCommandList *commandList,
		UINT indexCountPerInstance,
		UINT instanceCount,
		UINT startIndexLocation,
		INT baseVertexLocation,
		UINT startInstanceLocation)
	{
		if (commandList)
			commandList->DrawIndexedInstanced(
				indexCountPerInstance, instanceCount, startIndexLocation,
				baseVertexLocation, startInstanceLocation);
	}

	static void STDMETHODCALLTYPE DirectDispatch(
		ID3D12GraphicsCommandList *commandList,
		UINT threadGroupCountX,
		UINT threadGroupCountY,
		UINT threadGroupCountZ)
	{
		if (commandList)
			commandList->Dispatch(threadGroupCountX, threadGroupCountY, threadGroupCountZ);
	}

	static void STDMETHODCALLTYPE DirectExecuteIndirect(
		ID3D12GraphicsCommandList *commandList,
		ID3D12CommandSignature *commandSignature,
		UINT maxCommandCount,
		ID3D12Resource *argumentBuffer,
		UINT64 argumentBufferOffset,
		ID3D12Resource *countBuffer,
		UINT64 countBufferOffset)
	{
		if (commandList)
			commandList->ExecuteIndirect(
				commandSignature, maxCommandCount,
				argumentBuffer, argumentBufferOffset,
				countBuffer, countBufferOffset);
	}

	static void STDMETHODCALLTYPE DirectSetIndexBuffer(
		ID3D12GraphicsCommandList *commandList,
		const D3D12_INDEX_BUFFER_VIEW *view)
	{
		if (commandList)
			commandList->IASetIndexBuffer(view);
	}

	static void STDMETHODCALLTYPE DirectSetVertexBuffers(
		ID3D12GraphicsCommandList *commandList,
		UINT startSlot,
		UINT count,
		const D3D12_VERTEX_BUFFER_VIEW *views)
	{
		if (commandList)
			commandList->IASetVertexBuffers(startSlot, count, views);
	}

	static DX12IaReplacementExecutorCallbacks MakeDirectIaReplacementCallbacks()
	{
		DX12IaReplacementExecutorCallbacks callbacks;
		callbacks.drawInstanced = DirectDrawInstanced;
		callbacks.drawIndexedInstanced = DirectDrawIndexedInstanced;
		callbacks.dispatch = DirectDispatch;
		callbacks.setIndexBuffer = DirectSetIndexBuffer;
		callbacks.setVertexBuffers = DirectSetVertexBuffers;
		callbacks.recordReplacementDraw = DX12CommandListHookDiagnostics::RecordIaReplacementDrawExecute;
		callbacks.recordReplacementDispatch = DX12CommandListHookDiagnostics::RecordIaReplacementDispatchExecute;
		return callbacks;
	}


	static void RegisterSubmittedCommandListDirect(IUnknown *commandList)
	{
		if (!commandList)
			return;
		const bool huntEnabled = DX12HuntIsEnabled();
		const bool captureActive =
			DX12CaptureLedger::CurrentCaptureSessionId() != 0;
		if (!huntEnabled && !captureActive)
			return;

		// Post-submit callback: ID3D12CommandQueue::ExecuteCommandLists has
		// already handed these command lists to the GPU. Recording into,
		// re-barriering, or patching a submitted command list is invalid
		// D3D12 usage - it can hang the driver or trip D3D12Core's
		// InvalidResourceBarrierCall fatal path (observed as a white-screen
		// startup hang in ZenlessZoneZero). This callback must stay pure
		// CPU bookkeeping: no D3D12/COM calls, no locks held across waits.
		ID3D12GraphicsCommandList *baseList =
			reinterpret_cast<ID3D12GraphicsCommandList*>(commandList);
		if (huntEnabled)
			DX12HuntPublishCommandList(baseList);
		if (captureActive)
			DX12BindingTracker::SubmitCommandList(baseList);
	}

	static HRESULT PresentDirect(
		IDXGISwapChain *swapChain,
		UINT syncInterval,
		UINT flags)
	{
		DX12_PROF_SCOPE_NAMED(_profile_timer, "Present");
		if (!swapChain)
			return DXGI_ERROR_INVALID_CALL;
		if (DX12InternalReplayState::IsActive()) {
			DX12_PROF_PAUSE(_profile_timer);
			return swapChain->Present(syncInterval, flags);
		}
		if (flags & DXGI_PRESENT_TEST) {
			DX12_PROF_PAUSE(_profile_timer);
			return swapChain->Present(syncInterval, flags);
		}
		// Breadcrumb covers the primary-swapchain check too. That check QIs the
		// native swap chain and takes the primary-selection lock, and it is the
		// only thing between the last ExecuteCommandLists and Present - without
		// a marker here a stall there was indistinguishable from a stall in the
		// game's own frame code, which is exactly the ambiguity that made the
		// swapchain-recreation hang unattributable.
		DX12MarkStage("present_primary_check");
		if (!DXGIHookRuntime::IsPrimarySwapChain("PresentWrapper", swapChain)) {
			DX12_PROF_PAUSE(_profile_timer);
			return swapChain->Present(syncInterval, flags);
		}
		DX12MarkStage("present_enter");
		const auto renderedAtEntry = DX12RuntimeState::RenderedSubmissionSerial();
		const uint64_t frameTicks = DX12RuntimeState::BeginPresent();
		DX12ResourceDumpGpuCopy::DrainRetiredCopies();

		const auto frameTiming = DX12DiagProf::FrameEnter();
		DX12_DIAG_QPC(sliceBegin);
		// Load even on the skipAll path, before sampling keys under the new input policy.
		DX12Runtime::PreparePresent();
		DX12PresentCall presentCall;
		std::optional<DX12FrameInput> input;
		bool keysProcessed;
		const bool composed = RunPresentPre(swapChain, presentCall, input, keysProcessed);

		static volatile LONG firstPresentLog = 0;
		if (InterlockedCompareExchange(&firstPresentLog, 1, 0) == 0)
			DX12_LOG_FLUSH("DX12PresentFirst",
				"\"api\":\"Present\",\"stage\":\"wrapper_enter\",\"swapchain\":\"%p\",\"sync\":%u,\"flags\":\"0x%x\",\"skipAll\":%ld",
				swapChain, syncInterval, flags, DX12HotPathState::skipAll.load());

		if (DX12HotPathState::skipAll) {
			// Nothing needs draw/state/copy hooks this frame, which is also the
			// state before any mod is loaded. The hunting text overlay must not
			// run here: hunting always clears skipAll, so the text still draws
			// on the normal path below, while initialising GPU objects and
			// submitting on the game queue from this fast path is exactly what
			// stalled startup.
			//
			// The profiling HUD is the one overlay that does belong here (there
			// is no mod to make the normal path run), and it is admitted only
			// once its GPU objects already exist. That keeps the original
			// guarantee intact - nothing is ever created from this path - while
			// still letting the HUD be read in a session with no mod loaded.
			DX12_DIAG_QPC_RESET(sliceBegin);
			if (!composed && DX12NativeOverlayReady(swapChain))
				DX12PresentOverlayCompose(swapChain);
			if (presentCall.settlePresetsAfterOverlay)
				DX12ModProcessIdleFrameKeys(swapChain, input);
			DX12_PROF_ADD_US("Present.prof_hud_skip", DX12_DIAG_ELAPSED_US(sliceBegin));
			DX12_DIAG_QPC_RESET(sliceBegin);
			DX12_PROF_PAUSE(_profile_timer);
			HRESULT skipHr = swapChain->Present(syncInterval, flags);
			DX12_PROF_RESUME(_profile_timer);
			DX12_PROF_ADD_US("Present.original_present_skip", DX12_DIAG_ELAPSED_US(sliceBegin));
			if (FAILED(skipHr)) {
				ID3D12Device *failedDevice = nullptr;
				if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&failedDevice))) && failedDevice) {
					DX12_LOG_FLUSH("DX12PresentDiag",
						"event=present_failed api=Present skipAll=1 hr=0x%lx removedReason=0x%lx",
						static_cast<unsigned long>(skipHr),
						static_cast<unsigned long>(failedDevice->GetDeviceRemovedReason()));
					failedDevice->Release();
				}
			}
			DX12_DIAG_QPC_RESET(sliceBegin);
			DX12RuntimeState::IncrementPresentCount(frameTicks, SUCCEEDED(skipHr) ? renderedAtEntry : 0);
			DXGIHookRuntime::RunPostPresentRuntime(swapChain);
			if (SUCCEEDED(skipHr))
				if (!keysProcessed)
					DX12ModProcessIdleFrameKeys(swapChain, input);
			DX12HotPathState::Update();
			DX12_PROF_ADD_US("Present.post_original_skip", DX12_DIAG_ELAPSED_US(sliceBegin));
			DX12DiagProf::FrameLeave(frameTiming, "PresentWrapper", swapChain, skipHr);
			DX12ModRunPresentPhase(swapChain, presentCall, true);
			return skipHr;
		}

		DX12_PROF_STAGE_BEGIN(Present);

		DX12_DIAG_QPC_RESET(sliceBegin);
		const UINT64 dumpFrame = DXGIHookRuntime::EndFrameAnalysisAtPresent();
		if (DX12FrameAnalysis::IsCapturing())
			DX12FrameAnalysis::LogJsonFunc("FrameCaptureContinue",
				"\"present\":%ld", DX12RuntimeState::GetPresentCount());
		const bool dumpShaders = DX12ShaderDumpEndCapture();
		DX12_PROF_ADD_US("Present.capture_bookkeeping", DX12_DIAG_ELAPSED_US(sliceBegin));
		DX12_DIAG_QPC_RESET(sliceBegin);
		// Every overlay source for this frame - the mod [Present] custom
		// elements, the hunting text, transient notices and the profiling HUD -
		// is composed into ONE command list and submitted with ONE
		// ExecuteCommandLists, after the game's rendering and before the
		// original Present (DX11 parity).
		if (!composed)
			DX12PresentOverlayCompose(swapChain);
		if (presentCall.settlePresetsAfterOverlay)
			DX12ModProcessIdleFrameKeys(swapChain, input);
		DX12_PROF_ADD_US("Present.overlay_text", DX12_DIAG_ELAPSED_US(sliceBegin));
				DX12_DIAG_QPC(presentBegin);
		DX12_PROF_PAUSE(_profile_timer);
		DX12MarkStage("present_original_call");
		HRESULT hr = swapChain->Present(syncInterval, flags);
		DX12_PROF_RESUME(_profile_timer);
		DX12MarkStage("present_original_done");
		DX12_PROF_ADD_US("Present.original_present", DX12_DIAG_ELAPSED_US(presentBegin));
						if (FAILED(hr)) {
			ID3D12Device *failedDevice = nullptr;
			if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&failedDevice))) && failedDevice) {
				DX12_LOG_FLUSH("DX12PresentDiag",
					"event=present_failed api=Present skipAll=0 hr=0x%lx removedReason=0x%lx",
					static_cast<unsigned long>(hr),
					static_cast<unsigned long>(failedDevice->GetDeviceRemovedReason()));
				failedDevice->Release();
			}
			DX12_PROF_FINISH(_profile_timer);
			DX12_PROF_STAGE_END(Present);
			if (dumpShaders)
				DXGIHookRuntime::FinishShaderDumpCapture();
			DX12DiagProf::FrameLeave(frameTiming, "PresentWrapper", swapChain, hr);
			DX12ModRunPresentPhase(swapChain, presentCall, true);
			DX12MarkStage("present_leave");
			return hr;
		}
		DX12_DIAG_QPC_RESET(sliceBegin);
		DX12RuntimeState::IncrementPresentCount(frameTicks, renderedAtEntry);
		DXGIHookRuntime::RunPostPresentRuntime(swapChain);
		DX12_PROF_ADD_US("Present.post_original_runtime", DX12_DIAG_ELAPSED_US(sliceBegin));

				DX12_DIAG_QPC_RESET(sliceBegin);
		DX12ModBeginFrame(swapChain, input, keysProcessed);
		DX12ModRunPresentPhase(swapChain, presentCall, true);
		DX12_PROF_ADD_US("Present.mod_begin_frame", DX12_DIAG_ELAPSED_US(sliceBegin));

		DX12_DIAG_QPC_RESET(sliceBegin);
		DXGIHookRuntime::CompleteCaptureOrBeginNext(swapChain, dumpFrame, dumpShaders);
		DX12_PROF_ADD_US("Present.capture_complete_or_begin", DX12_DIAG_ELAPSED_US(sliceBegin));
		DX12_DIAG_QPC_RESET(sliceBegin);
		DX12_PROF_FINISH(_profile_timer);
		DX12_PROF_STAGE_END(Present);
		DX12_PROF_ADD_US("Present.profiling_and_hotpath_flush", DX12_DIAG_ELAPSED_US(sliceBegin));
				DX12DiagProf::FrameLeave(frameTiming, "PresentWrapper", swapChain, hr);
		DX12MarkStage("present_leave");
		return hr;
	}

	static HRESULT Present1Direct(
		IDXGISwapChain1 *swapChain,
		UINT syncInterval,
		UINT flags,
		const DXGI_PRESENT_PARAMETERS *presentParameters)
	{
		DX12_PROF_SCOPE_NAMED(_profile_timer, "Present");
		if (!swapChain)
			return DXGI_ERROR_INVALID_CALL;
		if (DX12InternalReplayState::IsActive()) {
			DX12_PROF_PAUSE(_profile_timer);
			return swapChain->Present1(syncInterval, flags, presentParameters);
		}
		if (flags & DXGI_PRESENT_TEST) {
			DX12_PROF_PAUSE(_profile_timer);
			return swapChain->Present1(syncInterval, flags, presentParameters);
		}
		// See the Present wrapper: the primary-swapchain check gets its own
		// breadcrumb so a stall inside it is attributable.
		DX12MarkStage("present_primary_check");
		if (!DXGIHookRuntime::IsPrimarySwapChain("Present1Wrapper", swapChain)) {
			DX12_PROF_PAUSE(_profile_timer);
			return swapChain->Present1(syncInterval, flags, presentParameters);
		}
		DX12MarkStage("present_enter");
		const auto renderedAtEntry = DX12RuntimeState::RenderedSubmissionSerial();
		const uint64_t frameTicks = DX12RuntimeState::BeginPresent();
		DX12ResourceDumpGpuCopy::DrainRetiredCopies();

		const auto frameTiming = DX12DiagProf::FrameEnter();
		DX12_DIAG_QPC(sliceBegin);
		// Load even on the skipAll path, before sampling keys under the new input policy.
		DX12Runtime::PreparePresent();
		DX12PresentCall presentCall;
		std::optional<DX12FrameInput> input;
		bool keysProcessed;
		const bool composed = RunPresentPre(swapChain, presentCall, input, keysProcessed);

		static volatile LONG firstPresent1Log = 0;
		if (InterlockedCompareExchange(&firstPresent1Log, 1, 0) == 0)
			DX12_LOG_FLUSH("DX12PresentFirst",
				"\"api\":\"Present1\",\"stage\":\"wrapper_enter\",\"swapchain\":\"%p\",\"sync\":%u,\"flags\":\"0x%x\",\"skipAll\":%ld",
				swapChain, syncInterval, flags, DX12HotPathState::skipAll.load());

		if (DX12HotPathState::skipAll) {
			// See the Present wrapper above: hunting text and mod overlay stay
			// out of skipAll, while the profiling HUD is admitted once its GPU
			// objects already exist.
			DX12_DIAG_QPC_RESET(sliceBegin);
			if (!composed && DX12NativeOverlayReady(swapChain))
				DX12PresentOverlayCompose(swapChain);
			if (presentCall.settlePresetsAfterOverlay)
				DX12ModProcessIdleFrameKeys(swapChain, input);
			DX12_PROF_ADD_US("Present.prof_hud_skip", DX12_DIAG_ELAPSED_US(sliceBegin));
			DX12_DIAG_QPC_RESET(sliceBegin);
			DX12_PROF_PAUSE(_profile_timer);
			HRESULT skipHr = swapChain->Present1(syncInterval, flags, presentParameters);
			DX12_PROF_RESUME(_profile_timer);
			DX12_PROF_ADD_US("Present.original_present_skip", DX12_DIAG_ELAPSED_US(sliceBegin));
			if (FAILED(skipHr)) {
				ID3D12Device *failedDevice = nullptr;
				if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&failedDevice))) && failedDevice) {
					DX12_LOG_FLUSH("DX12PresentDiag",
						"event=present_failed api=Present1 skipAll=1 hr=0x%lx removedReason=0x%lx",
						static_cast<unsigned long>(skipHr),
						static_cast<unsigned long>(failedDevice->GetDeviceRemovedReason()));
					failedDevice->Release();
				}
			}
			DX12_DIAG_QPC_RESET(sliceBegin);
			DX12RuntimeState::IncrementPresentCount(frameTicks, SUCCEEDED(skipHr) ? renderedAtEntry : 0);
			DXGIHookRuntime::RunPostPresentRuntime(swapChain);
			if (SUCCEEDED(skipHr))
				if (!keysProcessed)
					DX12ModProcessIdleFrameKeys(swapChain, input);
			DX12HotPathState::Update();
			DX12_PROF_ADD_US("Present.post_original_skip", DX12_DIAG_ELAPSED_US(sliceBegin));
			DX12DiagProf::FrameLeave(frameTiming, "Present1Wrapper", swapChain, skipHr);
			DX12ModRunPresentPhase(swapChain, presentCall, true);
			return skipHr;
		}


		DX12_DIAG_QPC_RESET(sliceBegin);
		const UINT64 dumpFrame = DXGIHookRuntime::EndFrameAnalysisAtPresent();
		if (DX12FrameAnalysis::IsCapturing())
			DX12FrameAnalysis::LogJsonFunc("FrameCaptureContinue",
				"\"present\":%ld", DX12RuntimeState::GetPresentCount());
		const bool dumpShaders = DX12ShaderDumpEndCapture();
		DX12_PROF_ADD_US("Present.capture_bookkeeping", DX12_DIAG_ELAPSED_US(sliceBegin));
		DX12_DIAG_QPC_RESET(sliceBegin);
		// Every overlay source for this frame - the mod [Present] custom
		// elements, the hunting text, transient notices and the profiling HUD -
		// is composed into ONE command list and submitted with ONE
		// ExecuteCommandLists, after the game's rendering and before the
		// original Present (DX11 parity).
		if (!composed)
			DX12PresentOverlayCompose(swapChain);
		if (presentCall.settlePresetsAfterOverlay)
			DX12ModProcessIdleFrameKeys(swapChain, input);
		DX12_PROF_ADD_US("Present.overlay_text", DX12_DIAG_ELAPSED_US(sliceBegin));
				DX12_DIAG_QPC(presentBegin);
		DX12_PROF_PAUSE(_profile_timer);
		DX12MarkStage("present_original_call");
		HRESULT hr = swapChain->Present1(syncInterval, flags, presentParameters);
		DX12_PROF_RESUME(_profile_timer);
		DX12MarkStage("present_original_done");
		DX12_PROF_ADD_US("Present.original_present", DX12_DIAG_ELAPSED_US(presentBegin));
						if (FAILED(hr)) {
			ID3D12Device *failedDevice = nullptr;
			if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&failedDevice))) && failedDevice) {
				DX12_LOG_FLUSH("DX12PresentDiag",
					"event=present_failed api=Present1 skipAll=0 hr=0x%lx removedReason=0x%lx",
					static_cast<unsigned long>(hr),
					static_cast<unsigned long>(failedDevice->GetDeviceRemovedReason()));
				failedDevice->Release();
			}
			DX12_PROF_FINISH(_profile_timer);
			if (dumpShaders)
				DXGIHookRuntime::FinishShaderDumpCapture();
			DX12DiagProf::FrameLeave(frameTiming, "Present1Wrapper", swapChain, hr);
			DX12ModRunPresentPhase(swapChain, presentCall, true);
			DX12MarkStage("present_leave");
			return hr;
		}
		DX12_DIAG_QPC_RESET(sliceBegin);
		DX12RuntimeState::IncrementPresentCount(frameTicks, renderedAtEntry);
		DXGIHookRuntime::RunPostPresentRuntime(swapChain);
		DX12_PROF_ADD_US("Present.post_original_runtime", DX12_DIAG_ELAPSED_US(sliceBegin));

				DX12_DIAG_QPC_RESET(sliceBegin);
		DX12ModBeginFrame(swapChain, input, keysProcessed);
		DX12ModRunPresentPhase(swapChain, presentCall, true);
		DX12_PROF_ADD_US("Present.mod_begin_frame", DX12_DIAG_ELAPSED_US(sliceBegin));

		DX12_DIAG_QPC_RESET(sliceBegin);
		DXGIHookRuntime::CompleteCaptureOrBeginNext(swapChain, dumpFrame, dumpShaders);
		DX12_PROF_ADD_US("Present.capture_complete_or_begin", DX12_DIAG_ELAPSED_US(sliceBegin));
		DX12_DIAG_QPC_RESET(sliceBegin);
		DX12_PROF_FINISH(_profile_timer);
		DX12_PROF_ADD_US("Present.profiling_and_hotpath_flush", DX12_DIAG_ELAPSED_US(sliceBegin));
				DX12DiagProf::FrameLeave(frameTiming, "Present1Wrapper", swapChain, hr);
		DX12MarkStage("present_leave");
		return hr;
	}

	static HRESULT Present(
		IDXGISwapChain *swapChain,
		UINT syncInterval,
		UINT flags)
	{
		return PresentDirect(swapChain, syncInterval, flags);
	}

	static HRESULT Present1(
		IDXGISwapChain1 *swapChain,
		UINT syncInterval,
		UINT flags,
		const DXGI_PRESENT_PARAMETERS *presentParameters)
	{
		return Present1Direct(swapChain, syncInterval, flags, presentParameters);
	}

	static HRESULT ResizeBuffers(
		IDXGISwapChain *swapChain,
		UINT bufferCount,
		UINT width,
		UINT height,
		DXGI_FORMAT newFormat,
		UINT swapChainFlags)
	{
		if (!swapChain)
			return DXGI_ERROR_INVALID_CALL;
		if (!DX12InternalReplayState::IsActive())
			DX12NativeOverlayInvalidate(swapChain);
		HRESULT hr = swapChain->ResizeBuffers(bufferCount, width, height, newFormat, swapChainFlags);
		if (SUCCEEDED(hr))
			DXGIHookRuntime::UpdateTextureMatchResolution(swapChain);
		DX12_LOG("IDXGISwapChain::ResizeBuffers",
			"\"swapchain\":\"%p\",\"buffers\":%u,\"width\":%u,\"height\":%u,\"format\":%u,\"flags\":\"0x%x\",\"hr\":\"0x%lx\"",
			swapChain, bufferCount, width, height, static_cast<UINT>(newFormat), swapChainFlags, hr);
		return hr;
	}

	static void ExecuteCommandLists(
		ID3D12CommandQueue *queue,
		UINT numCommandLists,
		ID3D12CommandList *const *commandLists,
		DX12CommandListHookSignatures::QueueExecuteCommandLists original)
	{
		DX12_PROF_API_SCOPE(ExecuteCommandLists);
		DX12_DIAG_QPC(totalBegin);
		DX12_DIAG_QPC(unwrapBegin);
		// Use the stack for up to eight command lists, then fall back to the heap.
		ID3D12CommandList *stackUnwrapped[8];
		ID3D12CommandList *const *activeCommandLists = commandLists;
		std::vector<ID3D12CommandList*> heapUnwrapped;
		const bool trackRendered = DX12RuntimeState::UsesRenderedRecordingClock() && !DX12InternalReplayState::IsActive();
		bool submittedGraphics = false;
		if (commandLists && numCommandLists) {
			DX12_PROF_STAGE_SCOPE(QueueSubmitListUnwrap);
			ID3D12CommandList **dest = stackUnwrapped;
			if (numCommandLists > 8) {
				heapUnwrapped.resize(numCommandLists);
				dest = heapUnwrapped.data();
			}
			for (UINT i = 0; i < numCommandLists; ++i) {
				dest[i] = UnwrapCommandList(commandLists[i]);
				if (trackRendered && !submittedGraphics) {
					const auto *state = DX12CommandListRuntime::GetStatePtrFast(
						static_cast<ID3D12GraphicsCommandList *>(dest[i]));
					submittedGraphics = state && state->recordedGraphicsWork;
				}
			}
			activeCommandLists = dest;
		}
		DX12_PROF_ADD_US("Queue.unwrap_command_lists", DX12_DIAG_ELAPSED_US(unwrapBegin));
		DX12CommandQueueExecutionFlow::Execute(
			queue,
			numCommandLists,
			activeCommandLists,
			original ? original : DirectQueueExecuteCommandLists,
			RegisterSubmittedCommandListDirect);
		if (submittedGraphics)
			DX12RuntimeState::MarkRenderedSubmission();
		DX12ModOnQueueSubmit();
		DX12_PROF_ADD_US("Queue.wrapper_total", DX12_DIAG_ELAPSED_US(totalBegin));
	}

	static void DrawInstanced(
		ID3D12GraphicsCommandList *commandList,
		UINT vertexCountPerInstance,
		UINT instanceCount,
		UINT startVertexLocation,
		UINT startInstanceLocation,
		DX12CommandListHookSignatures::DrawInstanced original,
		UINT64 drawFlags)
	{
		DX12SimulateContext *runtimeState = nullptr;
		if (drawFlags &
			(DX12HotPathState::MASK_DRAW_WORK |
				DX12HotPathState::FLAG_PRESENT_REPLACEMENT))
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::DrawInstanced(
			commandList,
			runtimeState,
			vertexCountPerInstance,
			instanceCount,
			startVertexLocation,
			startInstanceLocation,
			original,
			drawFlags);
	}

	static void DrawInstanced(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT vertexCountPerInstance,
		UINT instanceCount,
		UINT startVertexLocation,
		UINT startInstanceLocation,
		DX12CommandListHookSignatures::DrawInstanced original,
		UINT64 drawFlags)
	{
		DX12_PROF_API_SCOPE(DrawInstanced);
		if (!(drawFlags & (DX12HotPathState::MASK_DRAW_WORK |
				DX12HotPathState::FLAG_PRESENT_REPLACEMENT |
				DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))) {
			DX12_PROF_COUNT("FastForward");
			if (original)
				original(commandList, vertexCountPerInstance, instanceCount,
					startVertexLocation, startInstanceLocation);
			else
				DirectDrawInstanced(commandList, vertexCountPerInstance, instanceCount,
					startVertexLocation, startInstanceLocation);
			return;
		}
		// Use pre-hook original as callback to bypass vtable hook.
		// Falls back to DirectDrawInstanced (hooked vtable) only if original is null.
		DX12IaReplacementExecutorCallbacks callbacks;
		callbacks.drawInstanced = original ? reinterpret_cast<DX12IaCommandSignatures::DrawInstanced>(original) : DirectDrawInstanced;
		callbacks.drawIndexedInstanced = DirectDrawIndexedInstanced;
		callbacks.dispatch = DirectDispatch;
		callbacks.setIndexBuffer = DirectSetIndexBuffer;
		callbacks.setVertexBuffers = DirectSetVertexBuffers;
		callbacks.recordReplacementDraw = DX12CommandListHookDiagnostics::RecordIaReplacementDrawExecute;
		callbacks.recordReplacementDispatch = DX12CommandListHookDiagnostics::RecordIaReplacementDispatchExecute;
		DX12IaDrawInvocation draw = DX12IaDrawInvocation::ForDrawInstanced(
			vertexCountPerInstance, instanceCount, startVertexLocation, startInstanceLocation);
		DX12DrawHookFlow::ExecuteHook(commandList, runtimeState, draw, callbacks, drawFlags);
	}

	static void DrawIndexedInstanced(
		ID3D12GraphicsCommandList *commandList,
		UINT indexCountPerInstance,
		UINT instanceCount,
		UINT startIndexLocation,
		INT baseVertexLocation,
		UINT startInstanceLocation,
		DX12CommandListHookSignatures::DrawIndexedInstanced original,
		UINT64 drawFlags)
	{
		DX12SimulateContext *runtimeState = nullptr;
		if (drawFlags &
			(DX12HotPathState::MASK_DRAW_WORK |
				DX12HotPathState::FLAG_PRESENT_REPLACEMENT))
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::DrawIndexedInstanced(
			commandList,
			runtimeState,
			indexCountPerInstance,
			instanceCount,
			startIndexLocation,
			baseVertexLocation,
			startInstanceLocation,
			original,
			drawFlags);
	}

	static void DrawIndexedInstanced(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT indexCountPerInstance,
		UINT instanceCount,
		UINT startIndexLocation,
		INT baseVertexLocation,
		UINT startInstanceLocation,
		DX12CommandListHookSignatures::DrawIndexedInstanced original,
		UINT64 drawFlags)
	{
		DX12_PROF_API_SCOPE(DrawIndexedInstanced);
		if (original && DX12DrawHookFlow::CanForwardBoundIndexedDraw(
			runtimeState, drawFlags, indexCountPerInstance, startIndexLocation)) {
			DX12SubmitWakeTrace::CpuScope pass(DX12SubmitWakeTrace::CpuStage::BoundIndexPassthrough);
			original(commandList, indexCountPerInstance, instanceCount,
				startIndexLocation, baseVertexLocation, startInstanceLocation);
			return;
		}
		if (!(drawFlags & (DX12HotPathState::MASK_DRAW_WORK |
				DX12HotPathState::FLAG_PRESENT_REPLACEMENT |
				DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))) {
			DX12_PROF_COUNT("FastForward");
			if (original)
				original(commandList, indexCountPerInstance, instanceCount,
					startIndexLocation, baseVertexLocation, startInstanceLocation);
			else
				DirectDrawIndexedInstanced(commandList, indexCountPerInstance, instanceCount,
					startIndexLocation, baseVertexLocation, startInstanceLocation);
			return;
		}
		DX12IaReplacementExecutorCallbacks callbacks;
		callbacks.drawInstanced = DirectDrawInstanced;
		callbacks.drawIndexedInstanced = original ? reinterpret_cast<DX12IaCommandSignatures::DrawIndexedInstanced>(original) : DirectDrawIndexedInstanced;
		callbacks.dispatch = DirectDispatch;
		callbacks.setIndexBuffer = DirectSetIndexBuffer;
		callbacks.setVertexBuffers = DirectSetVertexBuffers;
		callbacks.recordReplacementDraw = DX12CommandListHookDiagnostics::RecordIaReplacementDrawExecute;
		callbacks.recordReplacementDispatch = DX12CommandListHookDiagnostics::RecordIaReplacementDispatchExecute;
		DX12IaDrawInvocation draw = DX12IaDrawInvocation::ForDrawIndexedInstanced(
			indexCountPerInstance, instanceCount, startIndexLocation, baseVertexLocation, startInstanceLocation);
		DX12DrawHookFlow::ExecuteHook(commandList, runtimeState, draw, callbacks, drawFlags);
	}

	static void Dispatch(
		ID3D12GraphicsCommandList *commandList,
		UINT threadGroupCountX,
		UINT threadGroupCountY,
		UINT threadGroupCountZ,
		DX12NativeDispatch original)
	{
		DX12SimulateContext *runtimeState = nullptr;
		const UINT64 dispatchFlags = DX12HotPathState::HookWorkFlags;
		if (dispatchFlags & DX12HotPathState::MASK_DISPATCH_WORK)
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::Dispatch(
			commandList,
			runtimeState,
			threadGroupCountX,
			threadGroupCountY,
			threadGroupCountZ,
			original,
			dispatchFlags);
	}

	static void Dispatch(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT threadGroupCountX,
		UINT threadGroupCountY,
		UINT threadGroupCountZ,
		DX12NativeDispatch original,
		UINT64 dispatchFlags)
	{
		DX12_PROF_API_SCOPE(Dispatch);
		// The wrapper already evaluated this same mask on its fast path; only
		// a null original (forward through DirectDispatch) can still take the
		// no-work branch here, so re-check with the flags it passed down
		// instead of loading the shared word a second time.
		if (!(dispatchFlags & (DX12HotPathState::MASK_DISPATCH_WORK |
				DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))) {
			DX12_PROF_COUNT("FastForward");
			if (original)
				original(commandList, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
			else
				DirectDispatch(commandList, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
			return;
		}
		DX12DispatchHookFlow::ExecuteHook(
			commandList,
			runtimeState,
			threadGroupCountX,
			threadGroupCountY,
			threadGroupCountZ,
			original ? original : DirectDispatch,
			dispatchFlags);
	}

	static void ExecuteIndirect(
		ID3D12GraphicsCommandList *commandList,
		ID3D12CommandSignature *commandSignature,
		UINT maxCommandCount,
		ID3D12Resource *argumentBuffer,
		UINT64 argumentBufferOffset,
		ID3D12Resource *countBuffer,
		UINT64 countBufferOffset,
		DX12CommandListHookSignatures::ExecuteIndirect original)
	{
		DX12_PROF_API_SCOPE(ExecuteIndirect);
		ID3D12Resource *unwrappedArgumentBuffer = UnwrapResource(argumentBuffer);
		ID3D12Resource *unwrappedCountBuffer = UnwrapResource(countBuffer);
		ID3D12CommandSignature *unwrappedCommandSignature = UnwrapCommandSignature(commandSignature);
		DX12ExecuteIndirectRuntime::Execute(
			commandList,
			unwrappedCommandSignature,
			maxCommandCount,
			unwrappedArgumentBuffer,
			argumentBufferOffset,
			unwrappedCountBuffer,
			countBufferOffset,
			original ? original : DirectExecuteIndirect);
		const UINT64 flags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
		if (unwrappedCommandSignature && (flags & (DX12HotPathState::FLAG_CUSTOM_COMPUTE |
			DX12HotPathState::FLAG_DISPATCH_BINDINGS | DX12HotPathState::FLAG_STORE_CBV | DX12HotPathState::FLAG_COMPUTE_SRV_PROPERTY |
			DX12HotPathState::FLAG_GRAPHICS_SRV_PROPERTY))) {
			if (auto *state = DX12CommandListRuntime::GetStatePtrFast(commandList)) {
				// Indirect arguments may replace root descriptors. Require new explicit
				// bindings before another Store reads game buffers.
				state->storeCbv.reset();
				const bool trackCompute = (flags & (DX12HotPathState::FLAG_CUSTOM_COMPUTE | DX12HotPathState::FLAG_DISPATCH_BINDINGS |
					DX12HotPathState::FLAG_COMPUTE_SRV_PROPERTY)) != 0;
				if (trackCompute || (flags & DX12HotPathState::FLAG_GRAPHICS_SRV_PROPERTY))
					DX12ExecuteIndirectRuntime::ObserveRootChanges(unwrappedCommandSignature, *state, trackCompute);
			}
		}
	}

	static HRESULT QueueSignal(
		ID3D12CommandQueue *queue,
		ID3D12Fence *fence,
		UINT64 value,
		DX12CommandListHookSignatures::QueueSignal original)
	{
		DX12_PROF_API_SCOPE(QueueSignal);
		ID3D12Fence *unwrappedFence = UnwrapFence(fence);
		DX12_DIAG_QPC(begin);
		const auto wakeTrace = DX12SubmitWakeTrace::Begin();
		HRESULT hr = original ? original(queue, unwrappedFence, value) :
			queue->Signal(unwrappedFence, value);
		DX12SubmitWakeTrace::End(wakeTrace, DX12SubmitWakeTrace::Operation::QueueSignal,
			queue, static_cast<DWORD>(hr), unwrappedFence, value);
		if (SUCCEEDED(hr) && DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::Signal, nullptr, queue, unwrappedFence, 0, 0, 0, value);
		DX12_PROF_ADD_US("Fence.op", DX12_DIAG_ELAPSED_US(begin));
		return hr;
	}

	static HRESULT QueueWait(
		ID3D12CommandQueue *queue,
		ID3D12Fence *fence,
		UINT64 value,
		DX12CommandListHookSignatures::QueueWait original)
	{
		DX12_PROF_API_SCOPE(QueueWait);
		ID3D12Fence *unwrappedFence = UnwrapFence(fence);
		DX12_DIAG_QPC(begin);
		const auto wakeTrace = DX12SubmitWakeTrace::Begin();
		const HRESULT hr = DX12GpuTimeline::Active.load(std::memory_order_relaxed)
			? DX12GpuTimeline::Wait(queue, unwrappedFence, value, original)
			: (original ? original(queue, unwrappedFence, value) : queue->Wait(unwrappedFence, value));
		DX12SubmitWakeTrace::End(wakeTrace, DX12SubmitWakeTrace::Operation::QueueWait,
			queue, static_cast<DWORD>(hr), unwrappedFence, value);
		if (SUCCEEDED(hr) && DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::Wait, nullptr, queue, unwrappedFence, 0, 0, 0, value);
		DX12_PROF_ADD_US("Fence.op", DX12_DIAG_ELAPSED_US(begin));
		return hr;
	}

	static HRESULT ResetCommandList(
		ID3D12GraphicsCommandList *commandList,
		ID3D12CommandAllocator *allocator,
		ID3D12PipelineState *initialState,
		DX12CommandListHookSignatures::ResetCommandList original)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		return DX12WrapperRuntimeUtils::ResetCommandList(
			commandList, runtimeState, allocator, initialState, original);
	}

	static HRESULT ResetCommandList(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		ID3D12CommandAllocator *allocator,
		ID3D12PipelineState *initialState,
		DX12CommandListHookSignatures::ResetCommandList original)
	{
		DX12_PROF_API_SCOPE(ResetCommandList);
		ID3D12CommandAllocator *unwrappedAllocator = UnwrapCommandAllocator(allocator);
		ID3D12PipelineState *unwrappedInitialState = UnwrapPipelineState(initialState);
		HRESULT hr;
		{
			DX12_PROF_STAGE_SCOPE(ResetCommandListNative);
			hr = original ? original(commandList, unwrappedAllocator, unwrappedInitialState) :
				commandList->Reset(unwrappedAllocator, unwrappedInitialState);
		}
		if (SUCCEEDED(hr)) {
			{
				DX12_PROF_STAGE_SCOPE(ResetCommandListRecording);
				DX12ReadbackForgetRecording(commandList);
				if (runtimeState)
					DX12CommandListRuntime::Reset(runtimeState, unwrappedInitialState);
				else
					DX12CommandListRuntime::Reset(commandList, unwrappedInitialState);
			}
			{
				DX12_PROF_STAGE_SCOPE(ResetCommandListLifecycle);
				DX12CommandListLifecycle::Reset(commandList, unwrappedInitialState);
			}
			DX12_PROF_STAGE_SCOPE(ResetCommandListInitialPipeline);
			if (!runtimeState)
				runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
			if (runtimeState) {
				runtimeState->recordingClosed = false;
				runtimeState->recordingAllocator = unwrappedAllocator;
				runtimeState->recordedGraphicsWork = false;
			}
			DX12CommandListStateCapture::ApplyInitialPipeline(commandList, runtimeState, unwrappedInitialState);
		}
		return hr;
	}

	static HRESULT CloseCommandList(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext &runtimeState,
		DX12CommandListHookSignatures::CloseCommandList original)
	{
		DX12_PROF_API_SCOPE(CloseCommandList);
		DX12_PROF_STAGE_SCOPE(CloseCommandList);
		if (runtimeState.recordingComputeResources) {
			DX12_PROF_STAGE_SCOPE(CloseFinalizeComputeResources);
			DX12FinishRecordingComputeResources(commandList, *runtimeState.recordingComputeResources);
		}
		HRESULT result;
		{
			DX12_PROF_STAGE_SCOPE(CloseCommandListNative);
			result = original ? original(commandList) : commandList->Close();
		}
		if (SUCCEEDED(result)) {
			DX12_PROF_STAGE_SCOPE(ClosePublishRecordingState);
			runtimeState.recordingClosed = true;
			runtimeState.storeCbv.reset();
		}
		return result;
	}

	static void SetPipelineState(
		ID3D12GraphicsCommandList *commandList,
		ID3D12PipelineState *pipelineState,
		DX12CommandListHookSignatures::SetPipelineState original)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetPipelineState(
			commandList, runtimeState, pipelineState, original);
	}

	static void SetPipelineState(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		ID3D12PipelineState *pipelineState,
		DX12CommandListHookSignatures::SetPipelineState original)
	{
		DX12_PROF_API_SCOPE(SetPipelineState);
		DX12_PROF_STAGE_BEGIN(SetPipelineState);
		// UnwrapPipelineState / UnwrapRootSignature already resolve through the
		// wrapper registry's 64-slot TLS cache, which validates its entries
		// against the registry generation (the ABA guard). The extra
		// single-entry mirror these three calls used to keep in the command-list
		// context compared raw pointers with no generation at all, so a wrapper
		// freed and reallocated at the same address could hand back a stale
		// native pointer.
		ID3D12PipelineState *unwrappedPipelineState =
			UnwrapPipelineState(pipelineState);
		ID3D12PipelineState *activePipelineState =
			DX12CommandListStateFlow::CapturePipelineState(
					commandList, runtimeState, unwrappedPipelineState);
		if (original)
			original(commandList, activePipelineState);
		else
			commandList->SetPipelineState(activePipelineState);
		DX12_PROF_STAGE_END(SetPipelineState);
	}

	static void ResourceBarrier(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT numBarriers,
		const D3D12_RESOURCE_BARRIER *barriers,
		DX12CommandListHookSignatures::ResourceBarrier original, bool skipReadback)
	{
		DX12_PROF_API_SCOPE(ResourceBarrier);
		DX12_PROF_STAGE_BEGIN(ResourceBarrier);
		const D3D12_RESOURCE_BARRIER *activeBarriers = barriers;
		// The fallback owns activeBarriers too: keep it alive through capture
		// and the native call, not just through the unwrap stage.
		std::vector<D3D12_RESOURCE_BARRIER> localBarriers;
		std::vector<D3D12_RESOURCE_BARRIER> &unwrappedBarriers =
			runtimeState ? runtimeState->barrierScratch : localBarriers;
		DX12_PROF_STAGE_BEGIN(BarrierUnwrap);
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::BarrierUnwrap);
			UnwrapResourceBarrierArray(barriers, numBarriers, &unwrappedBarriers, &activeBarriers);
		}
		DX12_PROF_STAGE_END(BarrierUnwrap);
		DX12_PROF_STAGE_BEGIN(BarrierCapture);
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::BarrierCapture);
			DX12CommandListRuntime::ObserveComputeResourceBarriers(runtimeState, numBarriers, activeBarriers);
			DX12CommandListStateFlow::CaptureResourceBarrier(commandList, numBarriers, activeBarriers);
		}
		DX12_PROF_STAGE_END(BarrierCapture);
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::BarrierForward);
			if (!skipReadback)
				DX12ReadbackForwardBarriers(commandList, numBarriers, activeBarriers, original);
			else if (original)
				original(commandList, numBarriers, activeBarriers);
			else
				commandList->ResourceBarrier(numBarriers, activeBarriers);
		}
		DX12_PROF_STAGE_END(ResourceBarrier);
	}

	// Bind-time static IA replacement (plan step 3.2). Hashes the original
	// bound view; an unconditional static geometry override redirects the
	// bind to the mod buffer so the draw path never re-evaluates it. The
	// bookkeeping on DX12ActiveIaState lets the draw fast-path detect a
	// rewritten or recreated game buffer and restore the original binding.
	static bool TryRedirectStaticIaIndexBuffer(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		const D3D12_INDEX_BUFFER_VIEW *view,
		D3D12_INDEX_BUFFER_VIEW *redirectedView)
	{
		if (!redirectedView)
			return false;
		// No table active: single volatile load on the bind path.
		if (!DX12HasStaticIaReplacements())
			return false;
		if (!view || !view->BufferLocation || !view->SizeInBytes)
			return false;
		ID3D12Device *device = runtimeState ? runtimeState->device : nullptr;
		ID3D12Device *queriedDevice = nullptr;
		if (!device && commandList &&
		    SUCCEEDED(commandList->GetDevice(IID_PPV_ARGS(&queriedDevice)))) {
			device = queriedDevice;
		}
		const uint32_t hash = DX12HashIaBufferContentView(
			view->BufferLocation, view->SizeInBytes, 0,
			static_cast<UINT>(view->Format), 0);
		bool redirected = false;
		if (hash && device) {
			redirected = DX12ResolveStaticIaReplacement(
				device, true, 0, hash, view, redirectedView, nullptr, nullptr);
			// Resource-level fallback: DX11 matches buffers by the full
			// resource hash (view-size independent). DX12's hash includes the
			// bound view size, so a scene switch that changes the bound view
			// range of the same buffer silently loses the replacement. Retry
			// with the full-resource extent so mods marked with the
			// resource-level hash keep matching under any view range.
			if (!redirected) {
				DX12BufferResourceSummary summary = {};
				if (DX12ResolveBufferResourceByGpuVa(
						view->BufferLocation, view->SizeInBytes, &summary) &&
				    summary.resource && summary.hasResourceDesc &&
				    summary.resourceDesc.Dimension ==
					    D3D12_RESOURCE_DIMENSION_BUFFER &&
				    summary.resourceDesc.Width > summary.resourceOffset) {
					const UINT64 fullBytes =
						summary.resourceDesc.Width - summary.resourceOffset;
					if (fullBytes != view->SizeInBytes) {
						const uint32_t resourceHash =
							DX12HashIaBufferContentView(
								view->BufferLocation, fullBytes, 0,
								static_cast<UINT>(view->Format), 0);
						if (resourceHash && resourceHash != hash) {
							redirected = DX12ResolveStaticIaReplacement(
								device, true, 0, resourceHash, view,
								redirectedView, nullptr, nullptr);
						}
					}
				}
			}
		}
		if (queriedDevice)
			queriedDevice->Release();
		if (runtimeState) {
			DX12ActiveIaState &ia = runtimeState->ia;
			if (redirected) {
				ia.indexBufferStaticReplaced = true;
				ia.indexBufferStaticOriginal = *view;
				ia.indexBufferStaticReplacedView = *redirectedView;
				ia.indexBufferStaticOriginalResolved =
					DX12ResolveBufferResourceByGpuVa(
						view->BufferLocation, view->SizeInBytes,
						&ia.indexBufferStaticOriginalResource);
				ia.indexBufferStaticContentGeneration =
					ia.indexBufferStaticOriginalResolved ?
						DX12GetBufferContentGenerationForResource(
							ia.indexBufferStaticOriginalResource.resource) : 0;
				ia.indexBufferStaticResolveEpoch =
					DX12GetIaHashResolveGeneration();
			} else if (hash && ia.indexBufferStaticReplaced) {
				// The bind was evaluated (hash succeeded) and the table has no
				// replacement for it: drop stale bookkeeping from an earlier
				// redirected binding.
				ia.indexBufferStaticReplaced = false;
			}
		}
		return redirected;
	}

	static bool TryRedirectStaticIaVertexBuffers(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT startSlot,
		UINT count,
		const D3D12_VERTEX_BUFFER_VIEW *views,
		D3D12_VERTEX_BUFFER_VIEW *redirectedViews,
		UINT redirectedCapacity)
	{
		if (!DX12HasStaticIaReplacements() || !views || !count)
			return false;
		if (startSlot >= 32 || count > 32 - startSlot ||
		    count > redirectedCapacity)
			return false;
		ID3D12Device *device = runtimeState ? runtimeState->device : nullptr;
		ID3D12Device *queriedDevice = nullptr;
		if (!device && commandList &&
		    SUCCEEDED(commandList->GetDevice(IID_PPV_ARGS(&queriedDevice)))) {
			device = queriedDevice;
		}
		bool redirectedAny = false;
		for (UINT index = 0; index < count; ++index) {
			const UINT slot = startSlot + index;
			const D3D12_VERTEX_BUFFER_VIEW &view = views[index];
			redirectedViews[index] = view;
			if (!view.BufferLocation || !view.SizeInBytes ||
			    !view.StrideInBytes) {
				if (runtimeState) {
					runtimeState->ia.vertexBufferStaticReplaced[slot] = false;
					runtimeState->ia.vertexBufferStaticReplacedMask &= ~(1u << slot);
				}
				continue;
			}
			const uint32_t hash = DX12HashIaBufferContentView(
				view.BufferLocation, view.SizeInBytes,
				view.StrideInBytes, 0, slot);
			bool redirected = false;
			if (hash && device) {
				redirected = DX12ResolveStaticIaReplacement(
					device, false, slot, hash,
					nullptr, nullptr, &view, &redirectedViews[index]);
				// Resource-level fallback (see TryRedirectStaticIaIndexBuffer):
				// the hash includes the bound view size; retry with the full
				// resource extent so a scene-switch view-range change of the
				// same buffer keeps matching resource-level mod hashes.
				if (!redirected) {
					DX12BufferResourceSummary summary = {};
					if (DX12ResolveBufferResourceByGpuVa(
							view.BufferLocation, view.SizeInBytes, &summary) &&
					    summary.resource && summary.hasResourceDesc &&
					    summary.resourceDesc.Dimension ==
						    D3D12_RESOURCE_DIMENSION_BUFFER &&
					    summary.resourceDesc.Width > summary.resourceOffset) {
						const UINT64 fullBytes =
							summary.resourceDesc.Width - summary.resourceOffset;
						if (fullBytes != view.SizeInBytes) {
							const uint32_t resourceHash =
								DX12HashIaBufferContentView(
									view.BufferLocation, fullBytes,
									view.StrideInBytes, 0, slot);
							if (resourceHash && resourceHash != hash) {
								redirected = DX12ResolveStaticIaReplacement(
									device, false, slot, resourceHash,
									nullptr, nullptr, &view,
									&redirectedViews[index]);
							}
						}
					}
				}
			}
			if (!redirected)
				redirectedViews[index] = view;
			if (runtimeState) {
				DX12ActiveIaState &ia = runtimeState->ia;
				if (redirected) {
					ia.vertexBufferStaticReplaced[slot] = true;
					ia.vertexBufferStaticReplacedMask |= (1u << slot);
					ia.vertexBufferStaticOriginal[slot] = view;
					ia.vertexBufferStaticReplacedView[slot] = redirectedViews[index];
					ia.vertexBufferStaticOriginalResolved[slot] =
						DX12ResolveBufferResourceByGpuVa(
							view.BufferLocation, view.SizeInBytes,
							&ia.vertexBufferStaticOriginalResources[slot]);
					ia.vertexBufferStaticContentGeneration[slot] =
						ia.vertexBufferStaticOriginalResolved[slot] ?
							DX12GetBufferContentGenerationForResource(
								ia.vertexBufferStaticOriginalResources[slot].resource) : 0;
					ia.vertexBufferStaticResolveEpoch[slot] =
						DX12GetIaHashResolveGeneration();
				} else if (hash && ia.vertexBufferStaticReplaced[slot]) {
					ia.vertexBufferStaticReplaced[slot] = false;
					ia.vertexBufferStaticReplacedMask &= ~(1u << slot);
				}
			}
			redirectedAny = redirectedAny || redirected;
		}
		if (queriedDevice)
			queriedDevice->Release();
		return redirectedAny;
	}

	static void IASetIndexBuffer(
		ID3D12GraphicsCommandList *commandList,
		const D3D12_INDEX_BUFFER_VIEW *view,
		DX12CommandListHookSignatures::IaSetIndexBuffer original)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::IASetIndexBuffer(commandList, runtimeState, view, original);
	}

	static void IASetIndexBuffer(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		const D3D12_INDEX_BUFFER_VIEW *view,
		DX12CommandListHookSignatures::IaSetIndexBuffer original)
	{
		DX12_PROF_API_SCOPE(IASetIndexBuffer);
		// Plan fix A: a game rebind supersedes a live static-template IA
		// replacement. Restore the snapshotted original views first so slots
		// this call does not cover do not keep the mod view.
		if (runtimeState && runtimeState->staticTemplateIaApplied) {
			DX12_PROF_STAGE_SCOPE(IaBindRestoreStaticTemplate);
			DX12IaReplacementExecutorCallbacks callbacks;
			callbacks.setIndexBuffer = DirectSetIndexBuffer;
			callbacks.setVertexBuffers = DirectSetVertexBuffers;
			DX12IaReplacementExecutor::RestoreStaticTemplateIa(
				commandList, runtimeState, callbacks);
		}
		D3D12_INDEX_BUFFER_VIEW redirectedView = {};
		const D3D12_INDEX_BUFFER_VIEW *activeView = view;
		if (TryRedirectStaticIaIndexBuffer(
			    commandList, runtimeState, view, &redirectedView)) {
			activeView = &redirectedView;
		}
		const bool changed = DX12CommandListStateFlow::CaptureIndexBuffer(
			commandList, runtimeState, activeView);
		if (runtimeState && runtimeState->drawDecision.indexedDrawCandidates &&
			!DX12InternalReplayState::IsActive())
			DX12CommandListRuntime::PrepareBoundIndexVerdict(runtimeState);
		if (!changed)
			return;
		if (original)
			original(commandList, activeView);
		else
			commandList->IASetIndexBuffer(activeView);
	}

	// True while a pre-skin output resize can still retarget the views about to
	// be bound: a published resize mapping, a fence-owned resize cache entry, or
	// an active pre-skin output extent covers one of the bound VAs.
	// D3D12 requires every bound slot to be non-null, so the validity mask is
	// the bound range.
	//
	// The level-0 latch is one lock-free load. It cannot be the whole gate: a
	// matching pre-skin dispatch re-registers its resize mapping every frame and
	// Present only clears it at the frame boundary, so "a resize binding exists"
	// is true for most of a frame in any mod that resizes its output - which is
	// why the old `bindings || cache entries` test returned true for every IA
	// bind and made the cheap VA-range test unreachable. The range tests below
	// are what actually reject a bind: they are pure VA arithmetic over the
	// handful of published target extents, and each is a superset of what
	// RedirectVertexBufferViews could redirect, so a false answer here means the
	// walk cannot change a single view.
	static bool PreSkinRedirectPossible(
		const D3D12_VERTEX_BUFFER_VIEW *views, UINT count)
	{
		if (!DX12ModHasPreSkinIaRedirectTargets())
			return false;
		bool boundSlotValid[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		for (UINT slot = 0;
			slot < count && slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++slot)
			boundSlotValid[slot] = true;
		// Mechanism 1: in-place view expansion / active-producer retarget, keyed
		// by the active pre-skin output resource extent.
		if (DX12ModMayNeedPreSkinIaViewExpansion(views, boundSlotValid, count))
			return true;
		// Mechanism 2: retarget onto the published resize mapping (frame-local
		// publish map or the durable fence-owned cache).
		if (DX12ModMayNeedPreSkinOutputResizeRedirect(views, boundSlotValid, count))
			return true;
		// Neither range set covers a bound view. Stay conservative for the paths
		// that cannot be enumerated by VA range: the durable per-resource VLR
		// expansion tag (honored only while a raise is configured) and an active
		// output whose extent could not be published.
		return DX12ModHasUnenumerablePreSkinRedirectTargets();
	}

	static void IASetVertexBuffers(
		ID3D12GraphicsCommandList *commandList,
		UINT startSlot,
		UINT count,
		const D3D12_VERTEX_BUFFER_VIEW *views,
		DX12CommandListHookSignatures::IaSetVertexBuffers original)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::IASetVertexBuffers(
			commandList, runtimeState, startSlot, count, views, original);
	}

	static void IASetVertexBuffers(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT startSlot,
		UINT count,
		const D3D12_VERTEX_BUFFER_VIEW *views,
		DX12CommandListHookSignatures::IaSetVertexBuffers original)
	{
		DX12_PROF_API_SCOPE(IASetVertexBuffers);
		// Plan fix A: a game rebind supersedes a live static-template IA
		// replacement. Restore the snapshotted original views first so slots
		// this call does not cover do not keep the mod view.
		if (runtimeState && runtimeState->staticTemplateIaApplied) {
			DX12_PROF_STAGE_SCOPE(IaBindRestoreStaticTemplate);
			DX12IaReplacementExecutorCallbacks callbacks;
			callbacks.setIndexBuffer = DirectSetIndexBuffer;
			callbacks.setVertexBuffers = DirectSetVertexBuffers;
			DX12IaReplacementExecutor::RestoreStaticTemplateIa(
				commandList, runtimeState, callbacks);
		}
		// When neither bind-time static IA replacement nor PreSkin output
		// resizing is active, the redirect probes cannot produce a different
		// view. Keep the DX12 resident IA capture, but avoid constructing two
		// full temporary view arrays and walking both redirect pipelines.
		bool hasStaticReplacements = false;
		bool hasPreSkinResizeBindings = false;
		{
			DX12_PROF_STAGE_SCOPE(IaBindRedirectPredicates);
			hasStaticReplacements = DX12HasStaticIaReplacements();
			hasPreSkinResizeBindings = DX12ModHasPreSkinOutputResizeBindings();
		}
		if (!hasStaticReplacements && !hasPreSkinResizeBindings) {
			DX12_PROF_COUNT("Rm.IaBindFastPath");
			bool changed = false;
			{
				DX12_PROF_STAGE_SCOPE(IaBindCapture);
				changed = DX12CommandListStateFlow::CaptureVertexBuffers(
					commandList, runtimeState, startSlot, count, views);
			}
			if (!changed)
				return;
			if (original)
				original(commandList, startSlot, count, views);
			else
				commandList->IASetVertexBuffers(startSlot, count, views);
			return;
		}
		DX12_PROF_COUNT("Rm.IaBindSlowPath");
		DX12_PROF_STAGE_BEGIN(IaBindViewArraysClear);
		// Both redirect helpers write all count entries before returning true.
		// Only consume their output on success; no full 32-slot clear is needed.
		D3D12_VERTEX_BUFFER_VIEW redirectedViews[
			D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
		D3D12_VERTEX_BUFFER_VIEW staticRedirectedViews[
			D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
		DX12_PROF_STAGE_END(IaBindViewArraysClear);
		const D3D12_VERTEX_BUFFER_VIEW *activeViews = views;
		// Plan step 3.2: bind-time static IA replacement runs FIRST and per
		// slot. The PreSkin redirect below must not gate it: a character draw
		// binds the skinned positions (slot 0, pre-skin redirected) together
		// with the static texcoords (slot 1, content-hash replaced). When the
		// PreSkin VA map is already populated at bind time, the old
		// all-or-nothing ordering skipped the static replacement for EVERY
		// slot, so the draw read the game's small original texcoord buffer
		// with the mod's oversized index buffer - broken UVs beyond the
		// original vertex count.
		if (hasStaticReplacements) {
			DX12_PROF_STAGE_SCOPE(IaBindStaticRedirect);
			if (TryRedirectStaticIaVertexBuffers(
				    commandList,
				    runtimeState,
				    startSlot,
				    count,
				    views,
				    staticRedirectedViews,
				    D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)) {
				activeViews = staticRedirectedViews;
			}
		}
		// PreSkin output-resize redirect runs on the static-replaced views:
		// the pre-skinned slots have no static entry (their content hash is
		// rewritten every frame) and are retargeted to the resized buffer,
		// while static-replaced slots (mod buffers) miss the pre-skin VA map
		// and keep the replacement. It is skipped entirely while no pre-skin
		// resize can retarget anything (see PreSkinRedirectPossible); without
		// that gate every IA bind cleared a third 32-slot array and walked the
		// redirect pipeline for nothing.
		if (activeViews == views || activeViews == staticRedirectedViews) {
			DX12_PROF_STAGE_SCOPE(IaBindPreSkinRedirect);
			if (DX12WrapperRuntimeUtils::PreSkinRedirectPossible(activeViews, count)) {
				const D3D12_VERTEX_BUFFER_VIEW *preSkinInput = activeViews;
				// This array is distinct from either possible input and lives
				// through capture/native dispatch. An inner-block third array
				// left activeViews dangling on static + pre-skin redirection.
				D3D12_VERTEX_BUFFER_VIEW *preSkinOutput = redirectedViews;
				if (DX12PreSkinIaRedirectUtils::RedirectVertexBufferViews(
					    commandList,
					    startSlot,
					    count,
					    preSkinInput,
					    preSkinOutput,
					    D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT,
					    runtimeState ? &runtimeState->ia : nullptr)) {
					activeViews = preSkinOutput;
				}
			} else {
				// Counted so the gate's effect is visible in the TIMING log
				// instead of assumed (one walk skipped per count).
				DX12_PROF_COUNT("Rm.IaPreSkinRedirectGated");
			}
		}
		bool changed = false;
		{
			DX12_PROF_STAGE_SCOPE(IaBindCapture);
			changed = DX12CommandListStateFlow::CaptureVertexBuffers(
				commandList, runtimeState, startSlot, count, activeViews);
		}
		if (!changed)
			return;
		if (original)
			original(commandList, startSlot, count, activeViews);
		else
			commandList->IASetVertexBuffers(startSlot, count, activeViews);
	}

	static bool ShouldSkipComputeBinding()
	{
		// Probe-only PreSkin still needs the live compute state, but it can use
		// the lightweight runtime resident path instead of the heavy tracker.
		return DX12HotPathState::skipAll &&
			!(DX12HotPathState::HookWorkFlags &
				(DX12HotPathState::FLAG_PRE_SKIN_PROBE |
				 DX12HotPathState::FLAG_PRE_SKIN_BINDING_TRACK));
	}

	static bool ShouldSkipGraphicsBinding()
	{
		// Graphics root tracking is only needed for heavy capture modes or
		// descriptor-aware Mod work. Plain shader replacement can forward calls.
		return DX12HotPathState::skipGraphicsBindings != 0;
	}

	static void SetDescriptorHeaps(
		ID3D12GraphicsCommandList *commandList,
		UINT count,
		ID3D12DescriptorHeap *const *heaps)
	{
		DX12SimulateContext *runtimeState = nullptr;
		if (!ShouldSkipComputeBinding())
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetDescriptorHeaps(commandList, runtimeState, count, heaps);
	}

	static void SetDescriptorHeaps(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT count,
		ID3D12DescriptorHeap *const *heaps)
	{
		DX12_PROF_API_SCOPE(SetDescriptorHeaps);
		DX12_PROF_STAGE_BEGIN(DescriptorHeaps);
		if (!ShouldSkipComputeBinding()) {
			DX12CommandListComputeBindingFlow::CaptureDescriptorHeaps(
				commandList, runtimeState, count, heaps);
		}
		commandList->SetDescriptorHeaps(count, heaps);
		DX12_PROF_STAGE_END(DescriptorHeaps);
	}

	static void SetComputeRootSignature(
		ID3D12GraphicsCommandList *commandList,
		ID3D12RootSignature *rootSignature)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetComputeRootSignature(
			commandList, runtimeState, rootSignature, nullptr);
	}

	static void SetComputeRootSignature(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		ID3D12RootSignature *rootSignature,
		DX12CommandListHookSignatures::SetRootSignature original)
	{
		DX12_PROF_API_SCOPE(SetComputeRootSignature);
		ID3D12RootSignature *unwrapped = UnwrapRootSignature(rootSignature);
		if (!ShouldSkipComputeBinding()) {
			const UINT64 hookFlags = DX12HotPathState::HookWorkFlags;
			if (runtimeState &&
				DX12HotPathState::skipBindings &&
				!DX12InternalReplayState::IsActive()) {
				// Fast path mirroring CaptureRootSignature's skip branch without
				// the shared fast-skip bookkeeping: keep the deferred pre-skin
				// restore, resident state and binding hash updates, then drop
				// redundant calls.
				DX12CommandListComputeBindingFlow::
					RestoreDeferredReplacementsBeforeBindingMutation(commandList);
				bool changed = true;
				if (DX12HotPathState::NeedsComputeResidentBindingState(hookFlags))
					changed = DX12CommandListRuntime::RememberComputeRootSignature(
						runtimeState, unwrapped);
				if (!changed)
					return;
			}
			else {
				const bool changed = DX12CommandListComputeBindingFlow::CaptureRootSignature(
					commandList, runtimeState, unwrapped, false);
				if (!changed)
					return;
			}
		} else {
			// Binding capture is skipped, so the deferred-restore guard in the
			// capture flow does not run (reload race safety net).
			DX12ModFlushDrawSrvReplacement(commandList);
		}
		if (original) original(commandList, unwrapped);
		else commandList->SetComputeRootSignature(unwrapped);
	}

	static void SetGraphicsRootSignature(
		ID3D12GraphicsCommandList *commandList,
		ID3D12RootSignature *rootSignature)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetGraphicsRootSignature(
			commandList, runtimeState, rootSignature, nullptr);
	}

	static void SetGraphicsRootSignature(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		ID3D12RootSignature *rootSignature,
		DX12CommandListHookSignatures::SetRootSignature original)
	{
		DX12_PROF_API_SCOPE(SetGraphicsRootSignature);
		ID3D12RootSignature *unwrapped = UnwrapRootSignature(rootSignature);
		if (ShouldSkipGraphicsBinding()) {
			// Binding capture is skipped, so the deferred-restore guard in the
			// capture flow does not run (reload race safety net).
			DX12ModFlushDrawSrvReplacement(commandList);
			if (original) original(commandList, unwrapped); else commandList->SetGraphicsRootSignature(unwrapped);
		}
		else {
			const UINT64 hookFlags = DX12HotPathState::HookWorkFlags;
			if (runtimeState &&
				!DX12HotPathState::NeedsGraphicsTrackedBindingCapture(hookFlags) &&
				!DX12InternalReplayState::IsActive()) {
				// Fast path mirroring CaptureRootSignature's skip branch without
				// the shared fast-skip bookkeeping: keep the deferred pre-skin
				// restore and resident state update, then drop redundant calls.
				DX12CommandListComputeBindingFlow::
					RestoreDeferredReplacementsBeforeBindingMutation(commandList);
				bool changed = true;
				if (DX12HotPathState::NeedsGraphicsResidentDescriptorState(hookFlags))
					changed = DX12CommandListRuntime::RememberGraphicsRootSignature(
						runtimeState, unwrapped);
				if (!changed)
					return;
				if (original) original(commandList, unwrapped); else commandList->SetGraphicsRootSignature(unwrapped);
				return;
			}
			const bool changed = DX12CommandListComputeBindingFlow::CaptureRootSignature(
				commandList, runtimeState, unwrapped, true);
			if (!changed)
				return;
			if (original) original(commandList, unwrapped); else commandList->SetGraphicsRootSignature(unwrapped);
		}
	}

	static void SetComputeRootDescriptorTable(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetComputeRootDescriptorTable(
			commandList, runtimeState, rootParameterIndex, baseDescriptor, nullptr);
	}

	static void SetComputeRootDescriptorTable(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor,
		DX12CommandListHookSignatures::SetRootDescriptorTable original)
	{
		DX12_PROF_API_SCOPE(SetComputeRootDescriptorTable);
		if (!ShouldSkipComputeBinding()) {
			const bool changed = DX12CommandListComputeBindingFlow::CaptureRootDescriptorTable(
				commandList, runtimeState, rootParameterIndex, baseDescriptor, false);
			if (!changed)
				return;
		} else {
			// Same deferred-restore safety net as the graphics path: the
			// game's handle targets its own heap.
			DX12ModFlushDrawSrvReplacement(commandList);
		}
		DX12ModRewriteBundleRootDescriptorTable(
			commandList, false, rootParameterIndex, &baseDescriptor);
		if (original) original(commandList, rootParameterIndex, baseDescriptor);
		else commandList->SetComputeRootDescriptorTable(rootParameterIndex, baseDescriptor);
	}

	static void SetGraphicsRootDescriptorTable(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetGraphicsRootDescriptorTable(
			commandList, runtimeState, rootParameterIndex, baseDescriptor, nullptr);
	}

	static void SetGraphicsRootDescriptorTable(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor,
		DX12CommandListHookSignatures::SetRootDescriptorTable original)
	{
		DX12_PROF_API_SCOPE(SetGraphicsRootDescriptorTable);
		if (ShouldSkipGraphicsBinding()) {
			// Binding capture is skipped, so the deferred-restore guard in the
			// capture flow does not run. The game's handle targets its own
			// heap; restore it before forwarding if a patched mirror is still
			// bound (reload race safety net - the DrawSrv feature normally
			// keeps graphics binding capture enabled).
			DX12ModFlushDrawSrvReplacement(commandList);
			DX12ModRewriteBundleRootDescriptorTable(
				commandList, true, rootParameterIndex, &baseDescriptor);
			if (original) original(commandList, rootParameterIndex, baseDescriptor);
			else commandList->SetGraphicsRootDescriptorTable(rootParameterIndex, baseDescriptor);
		}
		else {
			const bool changed = DX12CommandListComputeBindingFlow::CaptureRootDescriptorTable(
				commandList, runtimeState, rootParameterIndex, baseDescriptor, true);
			if (!changed)
				return;
			DX12ModRewriteBundleRootDescriptorTable(
				commandList, true, rootParameterIndex, &baseDescriptor);
			if (original) original(commandList, rootParameterIndex, baseDescriptor);
			else commandList->SetGraphicsRootDescriptorTable(rootParameterIndex, baseDescriptor);
		}
	}

	static void SetComputeRootConstantBufferView(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetComputeRootConstantBufferView(
			commandList, runtimeState, rootParameterIndex, bufferLocation);
	}

	static void SetComputeRootConstantBufferView(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		// Kept deliberately: the four *RootDescriptor helpers share one
		// Api.SetCompute/GraphicsRootDescriptor bucket, so this per-helper scope
		// is the only thing that splits CBV/SRV/UAV cost apart. The five
		// DX12_PROF_FUNCTION scopes that merely duplicated an adjacent API scope
		// of the same name were removed.
		DX12_PROF_FUNCTION(SetComputeRootConstantBufferView);
		DX12_PROF_API_SCOPE(SetComputeRootDescriptor);
		const UINT64 flags = DX12HotPathState::HookWorkFlags;
		if (DX12HotPathState::NeedsComputeResidentBindingState(flags)) {
			if (runtimeState)
				DX12CommandListRuntime::RememberComputeRootDescriptor(
					runtimeState, rootParameterIndex,
					D3D12_ROOT_PARAMETER_TYPE_CBV, bufferLocation);
			else
				DX12CommandListRuntime::RememberComputeRootDescriptor(
					commandList, rootParameterIndex,
					D3D12_ROOT_PARAMETER_TYPE_CBV, bufferLocation);
		}
		if (!ShouldSkipComputeBinding()) {
			DX12CommandListStateCapture::ComputeRootDescriptor(
				commandList, runtimeState, rootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_CBV, bufferLocation);
		}
		commandList->SetComputeRootConstantBufferView(rootParameterIndex, bufferLocation);
	}

	static void SetGraphicsRootConstantBufferView(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetGraphicsRootConstantBufferView(
			commandList, runtimeState, rootParameterIndex, bufferLocation);
	}

	static void SetGraphicsRootConstantBufferView(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12_PROF_FUNCTION(SetGraphicsRootConstantBufferView);
		DX12_PROF_API_SCOPE(SetGraphicsRootDescriptor);
		const UINT64 flags = DX12HotPathState::HookWorkFlags;
		if (DX12HotPathState::NeedsGraphicsResidentRootDescriptorState(flags) ||
			DX12HotPathState::NeedsGraphicsTrackedBindingCapture(flags)) {
			DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
				commandList,
				runtimeState,
				rootParameterIndex,
				D3D12_ROOT_PARAMETER_TYPE_CBV,
				bufferLocation,
				true,
				"ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView");
		}
		commandList->SetGraphicsRootConstantBufferView(rootParameterIndex, bufferLocation);
	}

	static void SetComputeRootShaderResourceView(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetComputeRootShaderResourceView(
			commandList, runtimeState, rootParameterIndex, bufferLocation);
	}

	static void SetComputeRootShaderResourceView(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12_PROF_FUNCTION(SetComputeRootShaderResourceView);
		DX12_PROF_API_SCOPE(SetComputeRootDescriptor);
		const UINT64 flags = DX12HotPathState::HookWorkFlags;
		if (DX12HotPathState::NeedsComputeResidentBindingState(flags)) {
			if (runtimeState)
				DX12CommandListRuntime::RememberComputeRootDescriptor(
					runtimeState, rootParameterIndex,
					D3D12_ROOT_PARAMETER_TYPE_SRV, bufferLocation);
			else
				DX12CommandListRuntime::RememberComputeRootDescriptor(
					commandList, rootParameterIndex,
					D3D12_ROOT_PARAMETER_TYPE_SRV, bufferLocation);
		}
		if (!ShouldSkipComputeBinding()) {
			DX12CommandListStateCapture::ComputeRootDescriptor(
				commandList, runtimeState, rootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, bufferLocation);
		}
		commandList->SetComputeRootShaderResourceView(rootParameterIndex, bufferLocation);
	}

	static void SetGraphicsRootShaderResourceView(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetGraphicsRootShaderResourceView(
			commandList, runtimeState, rootParameterIndex, bufferLocation);
	}

	static void SetGraphicsRootShaderResourceView(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12_PROF_FUNCTION(SetGraphicsRootShaderResourceView);
		DX12_PROF_API_SCOPE(SetGraphicsRootDescriptor);
		const UINT64 flags = DX12HotPathState::HookWorkFlags;
		if (DX12HotPathState::NeedsGraphicsResidentRootDescriptorState(flags) ||
			DX12HotPathState::NeedsGraphicsTrackedBindingCapture(flags)) {
			DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
				commandList,
				runtimeState,
				rootParameterIndex,
				D3D12_ROOT_PARAMETER_TYPE_SRV,
				bufferLocation,
				true,
				"ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView");
		}
		commandList->SetGraphicsRootShaderResourceView(rootParameterIndex, bufferLocation);
	}

	static void SetComputeRootUnorderedAccessView(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetComputeRootUnorderedAccessView(
			commandList, runtimeState, rootParameterIndex, bufferLocation);
	}

	static void SetComputeRootUnorderedAccessView(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12_PROF_FUNCTION(SetComputeRootUnorderedAccessView);
		DX12_PROF_API_SCOPE(SetComputeRootDescriptor);
		const UINT64 flags = DX12HotPathState::HookWorkFlags;
		if (DX12HotPathState::NeedsComputeResidentBindingState(flags)) {
			if (runtimeState)
				DX12CommandListRuntime::RememberComputeRootDescriptor(
					runtimeState, rootParameterIndex,
					D3D12_ROOT_PARAMETER_TYPE_UAV, bufferLocation);
			else
				DX12CommandListRuntime::RememberComputeRootDescriptor(
					commandList, rootParameterIndex,
					D3D12_ROOT_PARAMETER_TYPE_UAV, bufferLocation);
		}
		if (!ShouldSkipComputeBinding()) {
			DX12CommandListStateCapture::ComputeRootDescriptor(
				commandList, runtimeState, rootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_UAV, bufferLocation);
		}
		commandList->SetComputeRootUnorderedAccessView(rootParameterIndex, bufferLocation);
	}

	static void SetGraphicsRootUnorderedAccessView(
		ID3D12GraphicsCommandList *commandList,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::SetGraphicsRootUnorderedAccessView(
			commandList, runtimeState, rootParameterIndex, bufferLocation);
	}

	static void SetGraphicsRootUnorderedAccessView(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		UINT rootParameterIndex,
		D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
	{
		DX12_PROF_FUNCTION(SetGraphicsRootUnorderedAccessView);
		DX12_PROF_API_SCOPE(SetGraphicsRootDescriptor);
		const UINT64 flags = DX12HotPathState::HookWorkFlags;
		if (DX12HotPathState::NeedsGraphicsResidentRootDescriptorState(flags) ||
			DX12HotPathState::NeedsGraphicsTrackedBindingCapture(flags)) {
			DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
				commandList,
				runtimeState,
				rootParameterIndex,
				D3D12_ROOT_PARAMETER_TYPE_UAV,
				bufferLocation,
				true,
				"ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView");
		}
		commandList->SetGraphicsRootUnorderedAccessView(rootParameterIndex, bufferLocation);
	}

	static void IASetPrimitiveTopology(
		ID3D12GraphicsCommandList *commandList,
		D3D12_PRIMITIVE_TOPOLOGY topology)
	{
		DX12SimulateContext *runtimeState =
			DX12CommandListRuntime::GetStatePtrFast(commandList);
		DX12WrapperRuntimeUtils::IASetPrimitiveTopology(commandList, runtimeState, topology);
	}

	static void IASetPrimitiveTopology(
		ID3D12GraphicsCommandList *commandList,
		DX12SimulateContext *runtimeState,
		D3D12_PRIMITIVE_TOPOLOGY topology)
	{
		DX12_PROF_API_SCOPE(IASetPrimitiveTopology);
		if (DX12HotPathState::skipAll)
			commandList->IASetPrimitiveTopology(topology);
		else {
			if (DX12CommandListStateFlow::CapturePrimitiveTopology(
					commandList, runtimeState, topology))
				commandList->IASetPrimitiveTopology(topology);
		}
	}
};



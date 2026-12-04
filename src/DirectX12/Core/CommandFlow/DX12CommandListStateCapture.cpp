// DX12CommandListStateCapture: command-list state capture and command recorder.
// Split from DX12CommandLists.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12DirectDrawSrv.h"
#include <d3d12.h>
#include <unordered_map>
#include <wrl/implements.h>

namespace {
// A command allocator owns the recorded commands across list Reset and queue replay.
// D3D12 permits a single recorder per allocator and a successful allocator Reset
// only after its commands have finished executing.
constexpr GUID recordedPipelinesKey{0x432fd6ca, 0x353f, 0x480b, {0x99,0x09,0x9b,0x5a,0x57,0xe0,0xf6,0x51}};
std::atomic<unsigned> pipelineOwners{0};
}

class DX12RecordedPipelines final : public Microsoft::WRL::RuntimeClass<
	Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
	DX12RecordedPipelines() { pipelineOwners.fetch_add(1, std::memory_order_relaxed); }
	~DX12RecordedPipelines() { pipelineOwners.fetch_sub(1, std::memory_order_relaxed); }

	void Retain(IUnknown *pipeline)
	{
		pipelines.try_emplace(pipeline, pipeline);
	}
private:
	std::unordered_map<IUnknown *, Microsoft::WRL::ComPtr<IUnknown>> pipelines;
};

void DX12RetainRecordedPipelineObject(ID3D12GraphicsCommandList *list, DX12SimulateContext *state,
	IUnknown *pipeline)
{
	if (state && state->recordingAllocator) {
		if (!state->recordingPipelines) {
			auto *allocator = state->recordingAllocator;
			Microsoft::WRL::ComPtr<IUnknown> owner;
			UINT bytes = sizeof(IUnknown *);
			if (SUCCEEDED(allocator->GetPrivateData(recordedPipelinesKey, &bytes, owner.GetAddressOf())) && owner) {
				state->recordingPipelines = static_cast<DX12RecordedPipelines *>(owner.Get());
			} else {
				auto created = Microsoft::WRL::Make<DX12RecordedPipelines>();
				if (created && SUCCEEDED(allocator->SetPrivateDataInterface(recordedPipelinesKey, created.Get())))
					state->recordingPipelines = created.Get();
			}
		}
		if (state->recordingPipelines) {
			state->recordingPipelines->Retain(pipeline);
			return;
		}
	}
	// Native lists first observed after creation have no known allocator.
	pipeline->AddRef();
	RetirePreSkinResourceForCommandList(list, pipeline);
}

void DX12ReleaseAllocatorPipelines(ID3D12CommandAllocator *allocator)
{
	if (pipelineOwners.load(std::memory_order_relaxed))
		allocator->SetPrivateDataInterface(recordedPipelinesKey, nullptr);
	DX12ResetRecordedStreamBuffers(allocator);
}





void DX12CommandListCommandRecorder::RecordResourceBarrier(
	UINT numBarriers, const D3D12_RESOURCE_BARRIER *barriers)
{
	// ResourceBarrier changes usage state, not buffer identity or content.
	// Stable IA/mod hashes depend on GPUVA, content, and view metadata, so normal
	// mod runtime does not need barrier state capture.
	if (DX12CommandListStateCapture::ShouldTrackResourceStates())
		DX12RecordResourceBarrier(numBarriers, barriers);
}

void DX12CommandListCommandRecorder::RecordExecuteBundle(
	ID3D12GraphicsCommandList *bundle,
	ID3D12PipelineState *initialState)
{
	// Bundle execution records command-list state into the parent stream. Keep
	// bundle registration here so hook code does not need to know lifecycle
	// details for secondary command lists.
	DX12CommandListLifecycle::Register(bundle, initialState);
}


bool DX12CommandListStateCapture::ShouldTrackBindings()
{
	const bool frameCapture = DX12FrameAnalysis::IsCapturing();
	const bool shaderDumpActive = DX12ShaderDumpIsBusy();
	// Pre-skin dispatch probing can now consume the resident runtime snapshot
	// directly, so keep the tracked binding path reserved for capture/debug
	// modes instead of charging every descriptor/root-table bind.
	return frameCapture || shaderDumpActive;
}

bool DX12CommandListStateCapture::ShouldTrackIaBindings()
{
	return DX12FrameAnalysis::IsCapturing() || DX12ShaderDumpIsBusy();
}

bool DX12CommandListStateCapture::ShouldTrackPipelineStateBindings()
{
	return DX12FrameAnalysis::IsCapturing() || DX12ShaderDumpIsBusy();
}

bool DX12CommandListStateCapture::ShouldTrackResourceStates()
{
	return DX12FrameAnalysis::IsCapturing() ||
		DX12ShaderDumpIsBusy() ||
		DX12HuntNeedsHotPath() ||
		// The async content readback pipeline transitions textures/buffers
		// to COPY_SOURCE in its own copy-queue list and must know the
		// current state to write valid barriers; configured texture
		// overrides are the IA/content-tracking consumer that needs it.
		DX12ModHasConfiguredTextureOverrides();
}

bool DX12CommandListStateCapture::ShouldRecordBindingEvents()
{
	return DX12FrameAnalysis::IsCapturing() || DX12ShaderDumpIsBusy();
}

bool DX12CommandListStateCapture::ShouldTrackHuntIa()
{
	return DX12HuntIsEnabled();
}

bool DX12CommandListStateCapture::ShouldTrackPsoState()
{
	const bool shaderDumpActive = DX12ShaderDumpIsBusy();
	return DX12HuntIsEnabled() || DX12ModHasActiveShaderOverrides() || DX12ModHasShaderFixes() ||
		DX12ModNeedsPreSkinningUavProbe() ||
		DX12HotPathState::HasAnyFlag(DX12HotPathState::HookWorkFlags, DX12HotPathState::FLAG_CUSTOM_COMPUTE) ||
		shaderDumpActive;
}

DX12CommandListTrackingState DX12CommandListStateCapture::MakeTrackingState()
{
	DX12CommandListTrackingState state;
	state.trackBindings = DX12CommandListStateCapture::ShouldTrackBindings();
	state.trackIaBindings = DX12CommandListStateCapture::ShouldTrackIaBindings();
	state.trackPipelineStateBindings = DX12CommandListStateCapture::ShouldTrackPipelineStateBindings();
	state.recordBindingEvents = DX12CommandListStateCapture::ShouldRecordBindingEvents();
	state.trackHuntIa = DX12CommandListStateCapture::ShouldTrackHuntIa();
	state.trackPsoState = DX12CommandListStateCapture::ShouldTrackPsoState();
	return state;
}

DX12CommandListTrackingState DX12CommandListStateCapture::GetTrackingState(
	DX12SimulateContext *runtimeState)
{
	return DX12CommandListRuntime::GetTrackingState(runtimeState);
}

DX12CommandListTrackingState DX12CommandListStateCapture::GetTrackingState(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return DX12CommandListStateCapture::MakeTrackingState();
	return DX12CommandListRuntime::GetTrackingState(commandList);
}

DX12CommandListTrackingState DX12CommandListStateCapture::GetTrackingState(
	ID3D12GraphicsCommandList *commandList, DX12SimulateContext *runtimeState)
{
	if (runtimeState)
		return DX12CommandListStateCapture::GetTrackingState(runtimeState);
	return DX12CommandListStateCapture::GetTrackingState(commandList);
}

void DX12CommandListStateCapture::PrimitiveTopology(
	ID3D12GraphicsCommandList *commandList, D3D12_PRIMITIVE_TOPOLOGY topology)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::PrimitiveTopology(commandList, runtimeState, topology);
}

void DX12CommandListStateCapture::PrimitiveTopology(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	D3D12_PRIMITIVE_TOPOLOGY topology)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (tracking.trackHuntIa || DX12HotPathState::NeedsResidentIaState(DX12HotPathState::HookWorkFlags)) {
		if (runtimeState)
			DX12CommandListRuntime::RememberPrimitiveTopology(runtimeState, topology);
		else
			DX12CommandListRuntime::RememberPrimitiveTopology(commandList, topology);
	}
	if (tracking.trackIaBindings)
		DX12BindingTracker::SetPrimitiveTopology(commandList, topology);
}

ID3D12PipelineState *DX12CommandListStateCapture::PipelineState(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	return DX12CommandListStateCapture::PipelineState(commandList, runtimeState, pipelineState);
}

ID3D12PipelineState *DX12CommandListStateCapture::PipelineState(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	ID3D12PipelineState *pipelineState)
{
	const UINT64 generation = DX12ModGetReloadGenerationFast();
	std::shared_ptr<const DX12BinaryPipeline> replacement;
	bool retryBinding = false;
	unsigned explicitStages = 0;
	if (pipelineState && DX12ModHasShaderFixes()) {
		DX12_PROF_STAGE_SCOPE(PsoCacheLookup);
		replacement = DX12ModGetReplacementPipelineState(pipelineState, &retryBinding, &explicitStages);
	}
	if (replacement)
		DX12RetainRecordedPipelineObject(commandList, runtimeState, replacement->pipeline.Get());
	auto *activePipelineState = replacement ? replacement->pipeline.Get() : pipelineState;

	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (tracking.trackPipelineStateBindings) {
		const bool changed =
			DX12BindingTracker::SetPipelineState(commandList, pipelineState);
		if (changed && tracking.recordBindingEvents)
			DX12BindingTracker::RecordStateEvent(commandList, "set_pso");
	}
	if (tracking.trackPsoState) {
		if (runtimeState) {
			DX12CommandListRuntime::RememberPipelineState(runtimeState, pipelineState, explicitStages);
		} else {
			DX12CommandListRuntime::RememberPipelineState(commandList, pipelineState, explicitStages);
			runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		}
	}
	if (tracking.trackHuntIa)
		DX12HuntObservePipelineState(pipelineState);
	if (runtimeState) {
		runtimeState->pipelineBindingGeneration = tracking.trackPsoState && !retryBinding ? generation : 0;
		runtimeState->boundGamePipeline = pipelineState;
		runtimeState->boundReplacement = std::move(replacement);
		runtimeState->boundExplicitStages = explicitStages;
	}
	return activePipelineState;
}

// CreateCommandList, Reset and ClearState have already installed the game PSO.
void DX12CommandListStateCapture::ApplyInitialPipeline(ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState, ID3D12PipelineState *pipelineState)
{
	if (!pipelineState)
		return;
	auto *physical = PipelineState(commandList, runtimeState, pipelineState);
	if (physical != pipelineState) {
		DX12InternalReplayScope replay;
		commandList->SetPipelineState(physical);
	}
}

void DX12CommandListStateCapture::DescriptorHeaps(
	ID3D12GraphicsCommandList *commandList, UINT count, ID3D12DescriptorHeap *const *heaps)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::DescriptorHeaps(commandList, runtimeState, count, heaps);
}

void DX12CommandListStateCapture::DescriptorHeaps(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT count,
	ID3D12DescriptorHeap *const *heaps)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;

	const bool changed = DX12BindingTracker::SetDescriptorHeaps(commandList, count, heaps);
	if (changed && tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_heaps");
}

void DX12CommandListStateCapture::DescriptorHeaps(
	ID3D12GraphicsCommandList *commandList,
	ID3D12DescriptorHeap *cbvSrvUavHeap,
	ID3D12DescriptorHeap *samplerHeap)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::DescriptorHeaps(
		commandList, runtimeState, cbvSrvUavHeap, samplerHeap);
}

void DX12CommandListStateCapture::DescriptorHeaps(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	ID3D12DescriptorHeap *cbvSrvUavHeap,
	ID3D12DescriptorHeap *samplerHeap)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;

	const bool changed = DX12BindingTracker::SetDescriptorHeaps(commandList, cbvSrvUavHeap, samplerHeap);
	if (changed && tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_heaps");
}

void DX12CommandListStateCapture::ComputeRootSignature(
	ID3D12GraphicsCommandList *commandList, ID3D12RootSignature *rootSignature)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::ComputeRootSignature(commandList, runtimeState, rootSignature);
}

void DX12CommandListStateCapture::ComputeRootSignature(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	ID3D12RootSignature *rootSignature)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	const bool changed =
		DX12BindingTracker::SetComputeRootSignature(commandList, rootSignature);
	if (changed && tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_compute_root_signature");
}

void DX12CommandListStateCapture::GraphicsRootSignature(
	ID3D12GraphicsCommandList *commandList, ID3D12RootSignature *rootSignature)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::GraphicsRootSignature(commandList, runtimeState, rootSignature);
}

void DX12CommandListStateCapture::GraphicsRootSignature(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	ID3D12RootSignature *rootSignature)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	const bool changed =
		DX12BindingTracker::SetGraphicsRootSignature(commandList, rootSignature);
	if (changed && tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_graphics_root_signature");
}

void DX12CommandListStateCapture::ComputeRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::ComputeRootDescriptorTable(
		commandList, runtimeState, rootParameterIndex, baseDescriptor);
}

void DX12CommandListStateCapture::ComputeRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	const bool changed = DX12BindingTracker::SetComputeRootDescriptorTable(
		commandList, rootParameterIndex, baseDescriptor);
	if (changed && tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_compute_table");
}

void DX12CommandListStateCapture::GraphicsRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::GraphicsRootDescriptorTable(
		commandList, runtimeState, rootParameterIndex, baseDescriptor);
}

void DX12CommandListStateCapture::GraphicsRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	const bool changed = DX12BindingTracker::SetGraphicsRootDescriptorTable(
		commandList, rootParameterIndex, baseDescriptor);
	if (changed && tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_graphics_table");
}

void DX12CommandListStateCapture::ComputeRoot32BitConstant(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex, UINT srcData, UINT destOffset)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::ComputeRoot32BitConstant(
		commandList, runtimeState, rootParameterIndex, srcData, destOffset);
}

void DX12CommandListStateCapture::ComputeRoot32BitConstant(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	UINT srcData,
	UINT destOffset)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	DX12BindingTracker::SetComputeRoot32BitConstant(commandList, rootParameterIndex, destOffset, srcData);
	if (tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_compute_root_constant");
}

void DX12CommandListStateCapture::GraphicsRoot32BitConstant(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex, UINT srcData, UINT destOffset)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::GraphicsRoot32BitConstant(
		commandList, runtimeState, rootParameterIndex, srcData, destOffset);
}

void DX12CommandListStateCapture::GraphicsRoot32BitConstant(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	UINT srcData,
	UINT destOffset)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	DX12BindingTracker::SetGraphicsRoot32BitConstant(commandList, rootParameterIndex, destOffset, srcData);
	if (tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_graphics_root_constant");
}

void DX12CommandListStateCapture::ComputeRoot32BitConstants(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex, UINT num32BitValuesToSet,
	const void *srcData, UINT destOffset)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::ComputeRoot32BitConstants(
		commandList, runtimeState, rootParameterIndex, num32BitValuesToSet, srcData, destOffset);
}

void DX12CommandListStateCapture::ComputeRoot32BitConstants(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	UINT num32BitValuesToSet,
	const void *srcData,
	UINT destOffset)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	DX12BindingTracker::SetComputeRoot32BitConstants(
		commandList, rootParameterIndex, destOffset, num32BitValuesToSet, srcData);
	if (tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_compute_root_constants");
}

void DX12CommandListStateCapture::GraphicsRoot32BitConstants(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex, UINT num32BitValuesToSet,
	const void *srcData, UINT destOffset)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::GraphicsRoot32BitConstants(
		commandList, runtimeState, rootParameterIndex, num32BitValuesToSet, srcData, destOffset);
}

void DX12CommandListStateCapture::GraphicsRoot32BitConstants(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	UINT num32BitValuesToSet,
	const void *srcData,
	UINT destOffset)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	DX12BindingTracker::SetGraphicsRoot32BitConstants(
		commandList, rootParameterIndex, destOffset, num32BitValuesToSet, srcData);
	if (tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, "set_graphics_root_constants");
}

void DX12CommandListStateCapture::ComputeRootDescriptor(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type, D3D12_GPU_VIRTUAL_ADDRESS address)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::ComputeRootDescriptor(
		commandList, runtimeState, rootParameterIndex, type, address);
}

void DX12CommandListStateCapture::ComputeRootDescriptor(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type,
	D3D12_GPU_VIRTUAL_ADDRESS address)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	DX12BindingTracker::SetComputeRootDescriptor(commandList, rootParameterIndex, type, address);
	if (tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, type == D3D12_ROOT_PARAMETER_TYPE_CBV ?
			"set_compute_root_cbv" : type == D3D12_ROOT_PARAMETER_TYPE_SRV ?
			"set_compute_root_srv" : "set_compute_root_uav");
}

void DX12CommandListStateCapture::GraphicsRootDescriptor(
	ID3D12GraphicsCommandList *commandList, UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type, D3D12_GPU_VIRTUAL_ADDRESS address)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::GraphicsRootDescriptor(
		commandList, runtimeState, rootParameterIndex, type, address);
}

void DX12CommandListStateCapture::GraphicsRootDescriptor(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	D3D12_ROOT_PARAMETER_TYPE type,
	D3D12_GPU_VIRTUAL_ADDRESS address)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (!tracking.trackBindings)
		return;
	DX12BindingTracker::SetGraphicsRootDescriptor(commandList, rootParameterIndex, type, address);
	if (tracking.recordBindingEvents)
		DX12BindingTracker::RecordStateEvent(commandList, type == D3D12_ROOT_PARAMETER_TYPE_CBV ?
			"set_graphics_root_cbv" : type == D3D12_ROOT_PARAMETER_TYPE_SRV ?
			"set_graphics_root_srv" : "set_graphics_root_uav");
}

void DX12CommandListStateCapture::IndexBuffer(
	ID3D12GraphicsCommandList *commandList, const D3D12_INDEX_BUFFER_VIEW *view)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::IndexBuffer(commandList, runtimeState, view);
}

void DX12CommandListStateCapture::IndexBuffer(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	const D3D12_INDEX_BUFFER_VIEW *view)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (tracking.trackIaBindings)
		DX12BindingTracker::SetIndexBuffer(commandList, view);
	if (DX12HotPathState::NeedsResidentIaState(DX12HotPathState::HookWorkFlags)) {
		if (runtimeState)
			DX12CommandListRuntime::RememberIndexBuffer(runtimeState, view);
		else
			DX12CommandListRuntime::RememberIndexBuffer(commandList, view);
	}
}

void DX12CommandListStateCapture::VertexBuffers(
	ID3D12GraphicsCommandList *commandList, UINT startSlot, UINT count,
	const D3D12_VERTEX_BUFFER_VIEW *views)
{
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	DX12CommandListStateCapture::VertexBuffers(commandList, runtimeState, startSlot, count, views);
}

void DX12CommandListStateCapture::VertexBuffers(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT startSlot,
	UINT count,
	const D3D12_VERTEX_BUFFER_VIEW *views)
{
	const DX12CommandListTrackingState tracking =
		DX12CommandListStateCapture::GetTrackingState(commandList, runtimeState);
	if (tracking.trackIaBindings)
		DX12BindingTracker::SetVertexBuffers(commandList, startSlot, count, views);
	if (DX12HotPathState::NeedsResidentIaState(DX12HotPathState::HookWorkFlags)) {
		if (runtimeState)
			DX12CommandListRuntime::RememberVertexBuffers(runtimeState, startSlot, count, views);
		else
			DX12CommandListRuntime::RememberVertexBuffers(commandList, startSlot, count, views);
	}
}

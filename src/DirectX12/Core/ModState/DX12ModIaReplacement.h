#pragma once

#include <wrl/client.h>
#include <optional>

// Mod IA replacement interface and pre-skin producer summary.
// Split out of Core/DX12ModState.h; include that umbrella header from existing code.
#include "../DX12CommandFlow.h"
#include "DX12TextureView.h"

// Custom shader element spec model. Records carry a full copy so a reload
// that swaps the element snapshot can never invalidate an element while its
// replacement is still pending.
#include "../../ModRuntime/DX12CustomShaderElement.h"

namespace DX12IndirectCommand { struct Draw; }

struct DX12GpuDrawGate
{
	Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
	UINT64 offset = 0;
};

struct DX12TextureMatchSlotSnapshot
{
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
	UINT mostDetailedMip = 0;
	UINT mipLevels = UINT_MAX;
	D3D12_RESOURCE_STATES fallbackState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	bool hasFallbackState = false;
	bool wasLocalOverride = false;
	bool wasNull = false;
	std::shared_ptr<const DX12TextureView> localView;
	std::wstring localLabel;
};

struct DX12TextureMatchCache
{
	bool snapshotActive = false;
	uint64_t psHash = 0;
	uint64_t reloadGeneration = 0;
	std::array<bool, 128> declared{};
	std::array<DX12TextureMatchSlotSnapshot, 128> slots{};
	std::array<uint8_t, 128> bestHammingDistance{};

	DX12TextureMatchCache()
	{
		bestHammingDistance.fill(65);
	}
};

void RetirePreSkinResourceForCommandList(ID3D12GraphicsCommandList *commandList, IUnknown *resource);

class DX12ModPreSkinProducerSummary
{
public:
	UINT rootParameterIndex = 0;
	UINT rangeIndex = UINT_MAX;
	UINT shaderRegister = UINT_MAX;
	UINT registerSpace = 0;
	UINT descriptorOffset = 0;
	bool rootDescriptor = false;
	UINT64 gpuVirtualAddress = 0;
	DX12DescriptorSummary descriptor;
	bool hasDescriptor = false;
	UINT64 outputByteWidth = 0;
	UINT outputStride = 0;
};
bool DX12ModFindActivePreSkinProducerForOutput(
	ID3D12Resource *outputResource, UINT64 outputByteWidth, UINT outputStride,
	DX12ModPreSkinProducerSummary *summary);

class DX12ModIaReplacement
{
public:
	DX12ModIaReplacement() = default;
	DX12ModIaReplacement(const DX12ModIaReplacement &other)
		: drawHasOverride(other.drawHasOverride), skip(other.skip), useOriginalPipeline(other.useOriginalPipeline), hasBeforeDraws(other.hasBeforeDraws),
		  gpuDrawGate(other.gpuDrawGate), geometryOnSrvFailure(other.geometryOnSrvFailure),
		  indirectDrawPreparationFailed(other.indirectDrawPreparationFailed),
		  hasIndexBuffer(other.hasIndexBuffer),
		  hasPerDrawIaOverride(other.hasPerDrawIaOverride),
		  indexBuffer(other.indexBuffer),
		  vertexBufferStartSlot(other.vertexBufferStartSlot),
		  vertexBuffers(other.vertexBuffers),
		  nullVertexBufferMask(other.nullVertexBufferMask),
		  queuedPostTextureOverrides(other.queuedPostTextureOverrides),
		  postCommandLists(other.postCommandLists), dynamicDrawPost(other.dynamicDrawPost),
		  gameShaders(other.gameShaders),
		  originalDraw(other.originalDraw),
		  draws(other.draws),
		  dispatches(other.dispatches),
		  drawSrvPatches(other.drawSrvPatches),
		  drawSrvApplyState(other.drawSrvApplyState),
		  retainedDescriptorHeaps(other.retainedDescriptorHeaps),
		  customElementRecords(other.customElementRecords),
		  outputOverride(other.outputOverride),
		  streamOutputOverride(other.streamOutputOverride),
		  viewportOverride(other.viewportOverride),
		  graphicsRootCbvPatches(other.graphicsRootCbvPatches),
		  textureMatchCache(other.textureMatchCache)
	{
		for (ID3D12Resource *resource : other.retainedResources)
			RetainResource(resource);
		for (ID3D12DescriptorHeap *heap : retainedDescriptorHeaps) {
			if (heap)
				heap->AddRef();
		}
	}
	DX12ModIaReplacement(DX12ModIaReplacement &&other) noexcept
		: drawHasOverride(other.drawHasOverride), skip(other.skip), useOriginalPipeline(other.useOriginalPipeline), hasBeforeDraws(other.hasBeforeDraws),
		  gpuDrawGate(std::move(other.gpuDrawGate)), geometryOnSrvFailure(other.geometryOnSrvFailure),
		  indirectDrawPreparationFailed(other.indirectDrawPreparationFailed),
		  hasIndexBuffer(other.hasIndexBuffer),
		  hasPerDrawIaOverride(other.hasPerDrawIaOverride),
		  indexBuffer(other.indexBuffer),
		  vertexBufferStartSlot(other.vertexBufferStartSlot),
		  vertexBuffers(std::move(other.vertexBuffers)),
		  nullVertexBufferMask(other.nullVertexBufferMask),
		  queuedPostTextureOverrides(std::move(other.queuedPostTextureOverrides)),
		  postCommandLists(std::move(other.postCommandLists)), dynamicDrawPost(std::move(other.dynamicDrawPost)),
		  gameShaders(std::move(other.gameShaders)),
		  originalDraw(std::move(other.originalDraw)),
		  draws(std::move(other.draws)),
		  dispatches(std::move(other.dispatches)),
		  drawSrvPatches(std::move(other.drawSrvPatches)),
		  drawSrvApplyState(std::move(other.drawSrvApplyState)),
		  retainedResources(std::move(other.retainedResources)),
		  retainedDescriptorHeaps(std::move(other.retainedDescriptorHeaps)),
		  customElementRecords(std::move(other.customElementRecords)),
		  outputOverride(std::move(other.outputOverride)),
		  streamOutputOverride(std::move(other.streamOutputOverride)),
		  viewportOverride(other.viewportOverride),
		  graphicsRootCbvPatches(std::move(other.graphicsRootCbvPatches)),
		  textureMatchCache(std::move(other.textureMatchCache))
	{
		other.retainedResources.clear();
	}
	~DX12ModIaReplacement()
	{
		ClearRetainedResources();
	}
	DX12ModIaReplacement &operator=(const DX12ModIaReplacement &other)
	{
		if (this == &other)
			return *this;
		ClearRetainedResources();
		drawHasOverride = other.drawHasOverride;
		skip = other.skip;
		useOriginalPipeline = other.useOriginalPipeline;
		hasBeforeDraws = other.hasBeforeDraws;
		gpuDrawGate = other.gpuDrawGate;
		geometryOnSrvFailure = other.geometryOnSrvFailure;
		indirectDrawPreparationFailed = other.indirectDrawPreparationFailed;
		hasIndexBuffer = other.hasIndexBuffer;
		hasPerDrawIaOverride = other.hasPerDrawIaOverride;
		indexBuffer = other.indexBuffer;
		vertexBufferStartSlot = other.vertexBufferStartSlot;
		vertexBuffers = other.vertexBuffers;
		nullVertexBufferMask = other.nullVertexBufferMask;
		queuedPostTextureOverrides = other.queuedPostTextureOverrides;
		postCommandLists = other.postCommandLists;
		dynamicDrawPost = other.dynamicDrawPost;
		gameShaders = other.gameShaders;
		originalDraw = other.originalDraw;
		draws = other.draws;
		dispatches = other.dispatches;
		drawSrvPatches = other.drawSrvPatches;
		drawSrvApplyState = other.drawSrvApplyState;
		retainedDescriptorHeaps = other.retainedDescriptorHeaps;
		customElementRecords = other.customElementRecords;
		outputOverride = other.outputOverride;
		streamOutputOverride = other.streamOutputOverride;
		viewportOverride = other.viewportOverride;
		graphicsRootCbvPatches = other.graphicsRootCbvPatches;
		textureMatchCache = other.textureMatchCache;
		for (ID3D12Resource *resource : other.retainedResources)
			RetainResource(resource);
		for (ID3D12DescriptorHeap *heap : retainedDescriptorHeaps) {
			if (heap)
				heap->AddRef();
		}
		return *this;
	}
	DX12ModIaReplacement &operator=(DX12ModIaReplacement &&other) noexcept
	{
		if (this == &other)
			return *this;
		ClearRetainedResources();
		drawHasOverride = other.drawHasOverride;
		skip = other.skip;
		useOriginalPipeline = other.useOriginalPipeline;
		hasBeforeDraws = other.hasBeforeDraws;
		gpuDrawGate = std::move(other.gpuDrawGate);
		geometryOnSrvFailure = other.geometryOnSrvFailure;
		indirectDrawPreparationFailed = other.indirectDrawPreparationFailed;
		hasIndexBuffer = other.hasIndexBuffer;
		hasPerDrawIaOverride = other.hasPerDrawIaOverride;
		indexBuffer = other.indexBuffer;
		vertexBufferStartSlot = other.vertexBufferStartSlot;
		vertexBuffers = std::move(other.vertexBuffers);
		nullVertexBufferMask = other.nullVertexBufferMask;
		queuedPostTextureOverrides = std::move(other.queuedPostTextureOverrides);
		postCommandLists = std::move(other.postCommandLists);
		dynamicDrawPost = std::move(other.dynamicDrawPost);
		gameShaders = std::move(other.gameShaders);
		originalDraw = std::move(other.originalDraw);
		draws = std::move(other.draws);
		dispatches = std::move(other.dispatches);
		drawSrvPatches = std::move(other.drawSrvPatches);
		drawSrvApplyState = std::move(other.drawSrvApplyState);
		retainedResources = std::move(other.retainedResources);
		retainedDescriptorHeaps = std::move(other.retainedDescriptorHeaps);
		customElementRecords = std::move(other.customElementRecords);
		outputOverride = std::move(other.outputOverride);
		streamOutputOverride = std::move(other.streamOutputOverride);
		viewportOverride = other.viewportOverride;
		graphicsRootCbvPatches = std::move(other.graphicsRootCbvPatches);
		textureMatchCache = std::move(other.textureMatchCache);
		other.retainedResources.clear();
		return *this;
	}
	void RetainResource(ID3D12Resource *resource)
	{
		if (!resource)
			return;
		resource->AddRef();
		retainedResources.push_back(resource);
	}
	void AddPostCommandList(const std::wstring &list)
	{
		if (list.empty())
			return;
		if (std::find(postCommandLists.begin(), postCommandLists.end(), list) !=
		    postCommandLists.end())
			return;
		postCommandLists.push_back(list);
	}
	class QueuedTextureOverridePost
	{
	public:
		const Bunny::TextureOverrideConfig *config = nullptr;
		bool hasThisSrvTarget = false;
		bool compute = false;
		DX12CurrentShaderResourceBinding thisSrvBinding;
		uint32_t matchedHash = 0;
		uint32_t resourceHash = 0;
		uint32_t descriptorHash = 0;
		std::optional<Bunny::CommandListTarget> thisTarget;
		Microsoft::WRL::ComPtr<ID3D12Resource> thisResource;
		DXGI_FORMAT thisFormat = DXGI_FORMAT_UNKNOWN;
		uint32_t thisExtraBindFlags = 0;
		std::unordered_map<std::wstring, double> savedLocals;
		std::unordered_map<std::wstring, std::unordered_map<std::wstring, double>> savedChildLocals;
	};
	void AddQueuedPostTextureOverride(const QueuedTextureOverridePost &queued)
	{
		if (!queued.config)
			return;
		for (QueuedTextureOverridePost &existing : queuedPostTextureOverrides) {
			if (existing.config != queued.config ||
			    existing.hasThisSrvTarget != queued.hasThisSrvTarget ||
			    existing.compute != queued.compute ||
			    existing.matchedHash != queued.matchedHash ||
			    existing.resourceHash != queued.resourceHash ||
			    existing.descriptorHash != queued.descriptorHash ||
			    existing.thisResource.Get() != queued.thisResource.Get() ||
			    existing.thisTarget.has_value() != queued.thisTarget.has_value()) {
				continue;
			}
			if (existing.thisTarget && queued.thisTarget &&
			    (existing.thisTarget->kind != queued.thisTarget->kind ||
			     existing.thisTarget->stage != queued.thisTarget->stage ||
			     existing.thisTarget->slot != queued.thisTarget->slot)) {
				continue;
			}
			if (!existing.hasThisSrvTarget) {
				if (!queued.savedLocals.empty())
					existing.savedLocals = queued.savedLocals;
				if (!queued.savedChildLocals.empty())
					existing.savedChildLocals = queued.savedChildLocals;
				return;
			}
			if (existing.thisSrvBinding.rootParameterIndex ==
			        queued.thisSrvBinding.rootParameterIndex &&
			    existing.thisSrvBinding.shaderRegister ==
			        queued.thisSrvBinding.shaderRegister &&
			    existing.thisSrvBinding.registerSpace ==
			        queued.thisSrvBinding.registerSpace &&
			    existing.thisSrvBinding.descriptorOffset ==
			        queued.thisSrvBinding.descriptorOffset &&
			    existing.thisSrvBinding.tableGpuStart.ptr ==
			        queued.thisSrvBinding.tableGpuStart.ptr) {
				if (!queued.savedLocals.empty())
					existing.savedLocals = queued.savedLocals;
				if (!queued.savedChildLocals.empty())
					existing.savedChildLocals = queued.savedChildLocals;
				return;
			}
		}
		queuedPostTextureOverrides.push_back(queued);
	}
	void ClearRetainedResources()
	{
		for (ID3D12Resource *resource : retainedResources) {
			if (resource)
				resource->Release();
		}
		retainedResources.clear();
		for (ID3D12DescriptorHeap *heap : retainedDescriptorHeaps) {
			if (heap)
				heap->Release();
		}
		retainedDescriptorHeaps.clear();
	}

	// Returns the object to its default-constructed state for reuse while
	// keeping the originalBindings payload untouched. That payload is
	// only ever read after a fresh assignment or move into it: the readers are
	// Restore's logical-sync and DeferPendingRestore
	// (DX12DrawSrvReplacementUtils.h), which both require
	// applied && patchHeap && !borrowedPendingMirror, and `applied` is only set
	// right after originalBindings is assigned. This is the same marker-only
	// invariant the resets in DX12CommandListRuntime/DX12BindingTracker use.
	// (The payload is a DX12DrawSrvBindingSnapshot, not a full
	// CommandListBindingState, so skipping it is now a small win rather than a
	// ~60KB one - the marker-only form is kept because it is still correct.)
	void ResetForDraw()
	{
		ClearRetainedResources();
		drawHasOverride.reset();
		skip = false;
		useOriginalPipeline = false;
		hasBeforeDraws = false;
		gpuDrawGate.reset();
		geometryOnSrvFailure = false;
		indirectDrawPreparationFailed = false;
		hasIndexBuffer = false;
		indexBuffer = D3D12_INDEX_BUFFER_VIEW();
		vertexBufferStartSlot = 0;
		vertexBuffers.clear();
		nullVertexBufferMask = 0;
		hasPerDrawIaOverride = false;
		uavIaBarriers.clear();
		queuedPostTextureOverrides.clear();
		postCommandLists.clear();
		dynamicDrawPost.reset();
		originalDraw = {};
		draws.clear();
		gameShaders.clear();
		dispatches.clear();
		drawSrvPatches.clear();
		drawSrvApplyState.ResetForDraw();
		customElementRecords.clear();
		outputOverride.reset();
		streamOutputOverride.reset();
		viewportOverride.reset();
		graphicsRootCbvPatches.clear();
		textureMatchCache.reset();
	}

	struct OutputOverrideState
	{
		UINT rtMask = 0;
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rts{};
		std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtResources{};
		std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtFormats{};
		std::array<D3D12_RESOURCE_STATES, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtRestoreStates{};
		bool hasDepth = false;
		D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
		Microsoft::WRL::ComPtr<ID3D12Resource> dsvResource;
		DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
		D3D12_RESOURCE_STATES dsvRestoreState = D3D12_RESOURCE_STATE_COMMON;
		std::vector<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> retainedHeaps;

		bool Any() const { return rtMask != 0 || hasDepth; }
	};

	struct StreamOutputOverrideState
	{
		UINT slotMask = 0;
		std::array<D3D12_STREAM_OUTPUT_BUFFER_VIEW, D3D12_SO_BUFFER_SLOT_COUNT> views{};
		std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, D3D12_SO_BUFFER_SLOT_COUNT> resources{};
		std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, D3D12_SO_BUFFER_SLOT_COUNT> counterResources{};
		std::array<D3D12_RESOURCE_STATES, D3D12_SO_BUFFER_SLOT_COUNT> restoreStates{};

		bool Any() const { return slotMask != 0; }
	};

	struct GraphicsRootCbvPatch
	{
		UINT rootParameterIndex = 0;
		D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
		D3D12_GPU_VIRTUAL_ADDRESS originalGpuVa = 0;
		Microsoft::WRL::ComPtr<ID3D12Resource> retainedResource;
		bool isUav = false;
	};

	std::shared_ptr<const OutputOverrideState> outputOverride;
	std::shared_ptr<const StreamOutputOverrideState> streamOutputOverride;
	std::optional<D3D12_VIEWPORT> viewportOverride;
	std::vector<GraphicsRootCbvPatch> graphicsRootCbvPatches;
	std::shared_ptr<DX12TextureMatchCache> textureMatchCache;

	std::optional<bool> drawHasOverride;
	bool skip = false;
	bool useOriginalPipeline = false;
	bool hasBeforeDraws = false;
	std::optional<DX12GpuDrawGate> gpuDrawGate;
	bool geometryOnSrvFailure = false;
	bool indirectDrawPreparationFailed = false;
	struct UavIaBarrier
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		D3D12_RESOURCE_STATES restingState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		D3D12_RESOURCE_STATES iaState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
	};

	struct IaOverrideState
	{
		bool hasIndexBuffer = false;
		D3D12_INDEX_BUFFER_VIEW indexBuffer = {};
		UINT vertexBufferStartSlot = 0;
		std::vector<D3D12_VERTEX_BUFFER_VIEW> vertexBuffers;
		uint32_t nullVertexBufferMask = 0;
		std::vector<UavIaBarrier> uavIaBarriers;
	};

	void AddUavIaBarrier(ID3D12Resource *resource, D3D12_RESOURCE_STATES restingState, D3D12_RESOURCE_STATES iaState)
	{
		if (!resource)
			return;
		const bool isUavTarget = iaState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		if (restingState == iaState && !isUavTarget)
			return;
		for (auto &existing : uavIaBarriers) {
			if (existing.resource.Get() == resource) {
				if (isUavTarget) {
					existing.iaState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				} else if (existing.iaState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
					existing.iaState |= iaState;
				}
				return;
			}
		}
		UavIaBarrier entry;
		entry.resource = resource;
		entry.restingState = restingState;
		entry.iaState = iaState;
		uavIaBarriers.push_back(std::move(entry));
	}

	bool hasIndexBuffer = false;
	D3D12_INDEX_BUFFER_VIEW indexBuffer = {};
	UINT vertexBufferStartSlot = 0;
	std::vector<D3D12_VERTEX_BUFFER_VIEW> vertexBuffers;
	uint32_t nullVertexBufferMask = 0;
	bool hasPerDrawIaOverride = false;
	std::vector<UavIaBarrier> uavIaBarriers;
	std::vector<QueuedTextureOverridePost> queuedPostTextureOverrides;
	std::vector<std::wstring> postCommandLists;
	std::shared_ptr<const Bunny::DynamicShaderDrawMatch> dynamicDrawPost;
	bool HasPostDrawCommands() const { return dynamicDrawPost || !postCommandLists.empty(); }
	class DrawSrvTablePatch;
	class DrawCall
	{
public:
		bool indexed = false;
		UINT count = 0;
		UINT start = 0;
		INT baseVertex = 0;
		bool explicitInstances = false;
		UINT instanceCount = 0;
		UINT firstInstance = 0;
		bool fromCaller = false;
		// Resolved from the effective buffer view at playback, including on cache hits.
		bool autoCount = false;
		std::shared_ptr<const DX12IndirectCommand::Draw> indirect;
		bool batchWithNext = false;
		bool preferDirectBatch = false;
		size_t directBatchDrawCount = 0;
		std::shared_ptr<const std::vector<DrawSrvTablePatch>> orderedSrvPatches;
		Microsoft::WRL::ComPtr<ID3D12PipelineState> callerPipeline;
		Microsoft::WRL::ComPtr<ID3D12RootSignature> callerRootSignature;
		UINT iniParamsRootParam = UINT_MAX;
		int iniParamsTableSlot = -1;
		UINT auxSrvRootParam = UINT_MAX;
		UINT auxSrvCount = 0;
		std::vector<std::shared_ptr<const DX12TextureView>> callerAuxSrvViews;
		bool iniParamsIsBuffer = false;
		bool iniParamsIsRootCbv = false;
		bool hasSamplerTableOverride = false;
		uint8_t samplerOverrideMode = 0;
		bool sampler0IsComparison = false;

		bool IsRootCbvOnlyAugmented() const noexcept
		{
			return callerRootSignature != nullptr &&
				(iniParamsRootParam == UINT_MAX || iniParamsIsRootCbv) &&
				iniParamsTableSlot < 0 &&
				!hasSamplerTableOverride;
		}
		std::vector<float> callerIniParams;
		D3D12_PRIMITIVE_TOPOLOGY callerTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
		bool requiresCallerPipeline = false;
		bool deferToRenderPassEnd = false;
		std::array<float, 4> blendFactor{};
		unsigned blendFactorMask = 0;
		std::optional<UINT> stencilRef;
		std::optional<bool> scissorEnable;
		bool unbindRenderTargets = false;
		struct ClearRenderTargetOp
		{
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;
			D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
			D3D12_RESOURCE_STATES restoreState = D3D12_RESOURCE_STATE_COMMON;
			float color[4] = {};
		};
		struct InlineCustomDrawOp
		{
			Bunny::DX12CustomShaderElementSpec spec;
			std::vector<std::pair<UINT, std::shared_ptr<const DX12TextureView>>> textureSlots;
			std::vector<std::pair<UINT, std::wstring>> bufferSrvSlots;
			std::vector<std::pair<UINT, std::wstring>> cbvSlots;
			std::vector<std::pair<UINT, std::wstring>> uavSlots;
			std::vector<std::pair<UINT, std::wstring>> vertexBuffers;
			std::wstring indexResource;
			std::vector<float> iniParams;
			float rootConstants[4] = {};
			bool indexed = false;
			UINT drawCount = 3;
			UINT drawStart = 0;
			INT baseVertex = 0;
			UINT instanceCount = 1;
			UINT firstInstance = 0;
			bool disableScissor = false;
			std::optional<UINT> stencilRef;
			bool hasRecordedViewport = false;
			D3D12_VIEWPORT recordedViewport{};
			bool hasRecordedScissor = false;
			D3D12_RECT recordedScissor{};
		};

		std::shared_ptr<const OutputOverrideState> outputOverride;
		std::shared_ptr<const StreamOutputOverrideState> streamOutputOverride;
		std::shared_ptr<const IaOverrideState> iaOverride;
		std::optional<D3D12_VIEWPORT> viewportOverride;
		std::vector<GraphicsRootCbvPatch> graphicsRootCbvPatches;
		std::shared_ptr<const ClearRenderTargetOp> clearRenderTarget;
		std::shared_ptr<const InlineCustomDrawOp> inlineCustomDraw;
		bool beforeOriginal = false;

		static DrawCall FromAction(const Bunny::CommandListAction &action, const uint32_t *args)
		{
			using Kind = Bunny::CommandListActionKind;
			DrawCall draw;
			draw.beforeOriginal = action.beforeOriginalDraw;
			draw.indexed = action.kind == Kind::DrawIndexed || action.kind == Kind::DrawIndexedAuto ||
				action.kind == Kind::DrawIndexedInstancedAuto ||
				action.kind == Kind::DrawIndexedFromCaller;
			draw.fromCaller = action.kind == Kind::DrawFromCaller || action.kind == Kind::DrawIndexedFromCaller;
			draw.autoCount = Bunny::IsAutomaticDraw(action.kind);
			if (draw.autoCount) {
				// DX11 Draw and DrawIndexed issue one instance starting at zero.
				draw.explicitInstances = action.kind != Kind::DrawIndexedInstancedAuto;
				draw.instanceCount = 1;
				return draw;
			}
			draw.explicitInstances = action.argCount >= 4;
			draw.count = args[0];
			if (draw.explicitInstances) {
				draw.instanceCount = args[1];
				draw.start = args[2];
				draw.baseVertex = draw.indexed ? static_cast<INT>(args[3]) : 0;
				draw.firstInstance = args[draw.indexed ? 4 : 3];
			} else {
				draw.start = args[1];
				draw.baseVertex = draw.indexed ? static_cast<INT>(args[2]) : 0;
			}
			return draw;
		}
	};
	class DispatchCall
	{
	public:
		UINT groupsX = 0;
		UINT groupsY = 0;
		UINT groupsZ = 0;
		std::shared_ptr<const DX12IndirectCommand::Draw> indirect;
	};
	struct GameVertexBinding {
		UINT slot = 0;
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		D3D12_VERTEX_BUFFER_VIEW view{};
		D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_GENERIC_READ;
	};
	struct GameShaderDraw : DrawCall {
		Microsoft::WRL::ComPtr<ID3D12Resource> indexResource;
		D3D12_INDEX_BUFFER_VIEW indexView{};
		std::vector<GameVertexBinding> vertexBuffers;
	};
	struct GameShaderInvocation {
		size_t precedingDraws = 0;
		D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
		std::vector<GameShaderDraw> draws;
		std::vector<std::shared_ptr<const Bunny::PresetCommand>> presets;
	};
	std::vector<GameShaderInvocation> gameShaders;
	DrawCall originalDraw;
	std::vector<DrawCall> draws;
	std::vector<DispatchCall> dispatches;
	class DrawSrvTablePatch
	{
	public:
		DX12CurrentShaderResourceBinding binding;
		D3D12_CPU_DESCRIPTOR_HANDLE replacementCpu = {};
		std::shared_ptr<const DX12TextureView> textureView;
		DXGI_FORMAT replacementViewFormat = DXGI_FORMAT_UNKNOWN;
		std::wstring resourceName;
		std::string source;
		bool compute = false;
		D3D12_SHADER_VISIBILITY layoutOnlyStage = D3D12_SHADER_VISIBILITY_ALL;
		UINT rootParameterIndex = 0;
		D3D12_GPU_DESCRIPTOR_HANDLE originalTable = {};
		D3D12_CPU_DESCRIPTOR_HANDLE targetCpu = {};
	};
	std::vector<DrawSrvTablePatch> drawSrvPatches;
	class DrawSrvBundleRestore
	{
	public:
		UINT rootParameterIndex = 0;
		bool compute = false;
		// Physical handle emitted into the bundle to re-establish the pre-draw
		// table (the session mirror of the logical game table).
		D3D12_GPU_DESCRIPTOR_HANDLE emitTable = {};
		// Logical game table the shadow trackers must keep: bundle bindings
		// stay in game terms while the recorded stream uses mirror handles.
		D3D12_GPU_DESCRIPTOR_HANDLE trackTable = {};
	};
	struct DrawSrvRecentRingPlan
	{
		UINT64 planFingerprint = 0;
		ID3D12DescriptorHeap *patchHeap = nullptr;
		UINT tableCount = 0;
		UINT auxSrvRootParam = UINT_MAX;
		D3D12_GPU_DESCRIPTOR_HANDLE auxTableGpu = {};
		std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 16> tableGpus{};
	};
	class DrawSrvApplyState
	{
	public:
		static constexpr UINT kMaxRecentRingPlans = 16;
		bool applied = false;
		// This draw borrowed the still-bound mirror of the pending deferred
		// restore (see DX12DrawSrvReplacementUtils.h): ApplyPending emitted
		// nothing and Restore only releases the borrow.
		bool borrowedPendingMirror = false;
		// Applied inside a bundle (see DX12BundleSrvMirror.h): patch copies in
		// the bundle's mirror session are bound for the draw and Restore
		// rebinds the session mirrors immediately; no deferred restore exists
		// on bundle lists.
		bool bundleMode = false;
		ID3D12DescriptorHeap *patchHeap = nullptr;
		// Plan identity of the emitted mirror; a pending deferred restore
		// reuses the still-bound mirror when the next apply's fingerprint
		// and reload generation match.
		UINT64 planFingerprint = 0;
		UINT64 reloadGeneration = 0;
		UINT recentPlanCount = 0;
		UINT recentPlanWriteIdx = 0;
		UINT64 originalGraphicsTableMask = 0;
		UINT64 originalComputeTableMask = 0;
		std::array<DrawSrvRecentRingPlan, kMaxRecentRingPlans> recentPlans{};
		// Slim view of the game's bindings: only what the logical/physical
		// restore halves read. See DX12DrawSrvBindingSnapshot.
		DX12DrawSrvBindingSnapshot originalBindings;
		std::vector<DrawSrvBundleRestore> bundleRestores;

		// Clears every field except the originalBindings payload; see
		// DX12ModIaReplacement::ResetForDraw for why that payload may stay.
		void ResetForDraw()
		{
			applied = false;
			borrowedPendingMirror = false;
			bundleMode = false;
			patchHeap = nullptr;
			planFingerprint = 0;
			reloadGeneration = 0;
			recentPlanCount = 0;
			recentPlanWriteIdx = 0;
			originalGraphicsTableMask = 0;
			originalComputeTableMask = 0;
			bundleRestores.clear();
		}
	};
	DrawSrvApplyState drawSrvApplyState;
	std::vector<ID3D12Resource*> retainedResources;
	std::vector<ID3D12DescriptorHeap*> retainedDescriptorHeaps;

	// One deferred custom shader element invocation recorded by the mod
	// executor (phase 2.4): a full copy of the element spec, the ini params
	// float4 payload, the texture slots the body binds and the recorded draw
	// arguments. Parked by DX12ModQueuePresentCustomElements and replayed at
	// Present time by DX12ModSubmitPresentOverlay.
	class CustomElementRecord
	{
	public:
		Bunny::DX12CustomShaderElementSpec spec;
		std::vector<std::shared_ptr<const Bunny::PresetCommand>> presetCommands;
		UINT64 generation = 0;
		std::vector<float> iniParams; // kIniParamsFloat4Count * 4 floats
		std::vector<std::pair<UINT, std::shared_ptr<const DX12TextureView>>> textureSlots;
		std::vector<std::pair<UINT, std::wstring>> bufferSrvSlots;
		std::vector<std::pair<UINT, std::wstring>> cbvSlots;
		std::vector<std::pair<UINT, std::wstring>> uavSlots;
		std::shared_ptr<const OutputOverrideState> outputOverride;
		std::shared_ptr<const StreamOutputOverrideState> streamOutputOverride;
		std::wstring indexResource;
		std::wstring indirectResource;
		UINT indirectOffset = 0;
		INT baseVertex = 0;
		bool autoCount = false;
		std::vector<std::pair<UINT, std::wstring>> vertexBuffers;
		UINT drawCount = 4;
		UINT drawStart = 0;
		UINT drawInstanceCount = 1;
		UINT drawFirstInstance = 0;
		bool drawOverlayHere = false;
	};
	std::vector<CustomElementRecord> customElementRecords;

	void AddCustomElementRecord(const CustomElementRecord &record)
	{
		if (record.spec.section.empty() && !record.drawOverlayHere)
			return;
		customElementRecords.push_back(record);
	}
};
class DX12DirectDrawBatch;

class DX12OrderedDrawBatch
{
public:
	DX12DrawSrvBindingSnapshot originalBindings;
	UINT64 originalGraphicsTableMask = 0;
	UINT64 originalComputeTableMask = 0;
	ID3D12DescriptorHeap *heap = nullptr;
	std::vector<UINT> roots;
	std::array<std::vector<D3D12_GPU_DESCRIPTOR_HANDLE>, 2> tables;
	std::shared_ptr<const DX12DirectDrawBatch> direct;
};

bool DX12ModApplyOrderedDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base,
	const DX12ModIaReplacement::DrawCall &draw,
	DX12ModIaReplacement::DrawSrvApplyState *applyState);
void DX12ModRestoreDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement::DrawSrvApplyState *applyState);

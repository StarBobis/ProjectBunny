// Texture override matching and ExecuteIndirect runtime patching.
// Split from DX12Runtime.h; keep declarations in the layer that owns them.
#pragma once

#include "../Config/DX12Config.h"
#include "DX12ResourceTrackerHooks.h"

class DX12TextureOverrideMatch
{
public:
	const Bunny::TextureOverrideConfig *config = nullptr;
	bool preRuntimeEffect = true;
	bool postRuntimeEffect = true;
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
};

class DX12IndirectArgumentBufferScope
{
public:
	DX12IndirectArgumentBufferScope(ID3D12Resource *resource, UINT64 offset)
		: prevResource(sResource), prevOffset(sOffset)
	{
		sResource = resource;
		sOffset = offset;
	}
	~DX12IndirectArgumentBufferScope()
	{
		sResource = prevResource;
		sOffset = prevOffset;
	}
	DX12IndirectArgumentBufferScope(const DX12IndirectArgumentBufferScope &) = delete;
	DX12IndirectArgumentBufferScope &operator=(const DX12IndirectArgumentBufferScope &) = delete;

	static ID3D12Resource *CurrentResource() { return sResource; }
	static UINT64 CurrentOffset() { return sOffset; }

private:
	inline static thread_local ID3D12Resource *sResource = nullptr;
	inline static thread_local UINT64 sOffset = 0;
	ID3D12Resource *prevResource = nullptr;
	UINT64 prevOffset = 0;
};


class DX12ExecuteIndirectRuntime
{
public:
	using Fn = DX12CommandListHookSignatures::ExecuteIndirect;

	// The native signature owns this metadata even if two wrappers expose the same object.
	inline static constexpr GUID rootChangesKey{0x1e8e7bb1, 0x525a, 0x4717, {0x94, 0xd1, 0x17, 0xab, 0xa1, 0x87, 0xf6, 0x61}};
	inline static constexpr GUID terminalArgumentKey{0xfba9342e, 0x1324, 0x4b78, {0xb3, 0x8a, 0x94, 0xaf, 0xd8, 0x07, 0x4c, 0x15}};
	inline static constexpr GUID byteStrideKey{0x3c91a20e, 0x8471, 0x49c2, {0x9a, 0x12, 0x6f, 0x4b, 0x09, 0x5e, 0xd1, 0x22}};

	static void RecordRootChanges(IUnknown *object, const D3D12_COMMAND_SIGNATURE_DESC &desc)
	{
		Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
		if (!desc.NumArgumentDescs || !desc.pArgumentDescs || FAILED(object->QueryInterface(IID_PPV_ARGS(&signature))))
			return;
		signature->SetPrivateData(rootChangesKey, desc.NumArgumentDescs * sizeof(D3D12_INDIRECT_ARGUMENT_DESC),
			desc.pArgumentDescs);
		const auto type = desc.pArgumentDescs[desc.NumArgumentDescs - 1].Type;
		signature->SetPrivateData(terminalArgumentKey, sizeof(type), &type);
		const UINT stride = desc.ByteStride;
		signature->SetPrivateData(byteStrideKey, sizeof(stride), &stride);
	}

	static UINT ByteStride(ID3D12CommandSignature *signature)
	{
		UINT stride = 0;
		UINT bytes = sizeof(stride);
		if (!signature || FAILED(signature->GetPrivateData(byteStrideKey, &bytes, &stride)) ||
			bytes != sizeof(stride))
			return 0;
		return stride;
	}

	static UINT TerminalArgumentOffset(ID3D12CommandSignature *signature)
	{
		if (!signature)
			return 0;
		std::array<D3D12_INDIRECT_ARGUMENT_DESC, 8> local{};
		auto *args = local.data();
		UINT bytes = sizeof(local);
		HRESULT hr = signature->GetPrivateData(rootChangesKey, &bytes, args);
		std::vector<D3D12_INDIRECT_ARGUMENT_DESC> large;
		if (hr == DXGI_ERROR_MORE_DATA && bytes % sizeof(*args) == 0) {
			large.resize(bytes / sizeof(*args));
			args = large.data();
			hr = signature->GetPrivateData(rootChangesKey, &bytes, args);
		}
		if (FAILED(hr))
			return 0;
		const UINT count = bytes / sizeof(*args);
		if (count <= 1)
			return 0;
		UINT offset = 0;
		for (UINT i = 0; i + 1 < count; ++i) {
			switch (args[i].Type) {
			case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
				offset += sizeof(D3D12_VERTEX_BUFFER_VIEW);
				break;
			case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
				offset += sizeof(D3D12_INDEX_BUFFER_VIEW);
				break;
			case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
				offset += args[i].Constant.Num32BitValuesToSet * sizeof(UINT);
				break;
			case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
			case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
			case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
				offset += sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
				break;
			default:
				return 0;
			}
		}
		return offset;
	}

	static std::optional<D3D12_INDIRECT_ARGUMENT_TYPE> TerminalArgument(ID3D12CommandSignature *signature)
	{
		D3D12_INDIRECT_ARGUMENT_TYPE terminal{};
		UINT bytes = sizeof(terminal);
		if (!signature || FAILED(signature->GetPrivateData(terminalArgumentKey, &bytes, &terminal)) ||
			bytes != sizeof(terminal))
			return std::nullopt;
		return terminal;
	}

	static DrawCall CallType(std::optional<D3D12_INDIRECT_ARGUMENT_TYPE> terminal)
	{
		if (terminal == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)
			return DrawCall::DrawInstancedIndirect;
		if (terminal == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)
			return DrawCall::DrawIndexedInstancedIndirect;
		if (terminal == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)
			return DrawCall::DispatchIndirect;
		return DrawCall::Invalid;
	}

	static void ObserveRootChanges(ID3D12CommandSignature *signature, DX12SimulateContext &state, bool trackCompute)
	{
		std::array<D3D12_INDIRECT_ARGUMENT_DESC, 8> local;
		auto *args = local.data();
		UINT bytes = sizeof(local);
		HRESULT hr = signature->GetPrivateData(rootChangesKey, &bytes, args);
		std::vector<D3D12_INDIRECT_ARGUMENT_DESC> large;
		if (hr == DXGI_ERROR_MORE_DATA && bytes % sizeof(*args) == 0) {
			large.resize(bytes / sizeof(*args));
			args = large.data();
			hr = signature->GetPrivateData(rootChangesKey, &bytes, args);
		}
		if (FAILED(hr)) {
			// The game may have reset any previously live root argument. Switching signatures
			// cannot preserve its value until the application establishes those roots again.
			for (UINT i = 0; i < MaxRootParameters; ++i)
				if (state.graphicsRootDescriptors[i].valid)
					state.srvObservations[0].roots &= ~(UINT64{1} << i);
			if (!trackCompute)
				return;
			for (UINT i = 0; i < MaxRootParameters; ++i)
				if (state.computeRootDescriptors[i].valid || state.computeRootConstants[i].valid)
					state.unknownIndirectRoots |= UINT64{1} << i;
			state.inlineWriteGeneration = 0;
			state.rootBufferGeneration = 0;
			return;
		}
		const UINT count = bytes / sizeof(*args);
		if (!count)
			return;
		const auto last = args[count - 1].Type;
		const bool compute = last == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH || last == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
		if (!compute) {
			for (UINT i = 0; i + 1 < count; ++i) {
				const auto &arg = args[i];
				if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW)
					state.srvObservations[0].roots &= ~(UINT64{1} << arg.ConstantBufferView.RootParameterIndex);
				if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW)
					state.srvObservations[0].roots &= ~(UINT64{1} << arg.ShaderResourceView.RootParameterIndex);
			}
			return;
		}
		if (!trackCompute)
			return;
		constexpr std::array<UINT, 64> zeros{};
		for (UINT i = 0; i < bytes / sizeof(*args); ++i) {
			const auto &arg = args[i];
			switch (arg.Type) {
			case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
				DX12CommandListRuntime::RememberComputeRootDescriptor(&state, arg.ConstantBufferView.RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_CBV, 0);
				state.srvObservations[1].roots &= ~(UINT64{1} << arg.ConstantBufferView.RootParameterIndex);
				break;
			case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
				DX12CommandListRuntime::RememberComputeRootDescriptor(&state, arg.ShaderResourceView.RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, 0);
				state.srvObservations[1].roots &= ~(UINT64{1} << arg.ShaderResourceView.RootParameterIndex);
				break;
			case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
				DX12CommandListRuntime::RememberComputeRootDescriptor(&state, arg.UnorderedAccessView.RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_UAV, 0);
				state.srvObservations[1].roots &= ~(UINT64{1} << arg.UnorderedAccessView.RootParameterIndex);
				break;
			case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
				DX12CommandListRuntime::RememberComputeRoot32BitConstants(&state, arg.Constant.RootParameterIndex,
					arg.Constant.DestOffsetIn32BitValues, arg.Constant.Num32BitValuesToSet, zeros.data());
				break;
			case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
				DX12CommandListRuntime::RememberComputeRoot32BitConstants(&state, arg.IncrementingConstant.RootParameterIndex,
					arg.IncrementingConstant.DestOffsetIn32BitValues, 1, zeros.data());
				break;
			default:
				break;
			}
		}
	}

	class PreSkinProbe
	{
	public:
		std::vector<DX12CurrentComputeUavBinding> uavs;
		std::vector<DX12CurrentComputeUavBinding> srvs;
		std::vector<DX12CurrentComputeUavBinding> cbvs;
		std::vector<DX12CurrentRootConstants> rootConstants;
		bool bindingsFound = false;
		bool applied = false;
		uint64_t computeShaderHash = 0;
		UINT originalVertexCount = 0;
		UINT overrideVertexCount = 0;
		DX12PreSkinDispatchOverride dispatchOverride;
	};

	static void Execute(
		ID3D12GraphicsCommandList *commandList,
		ID3D12CommandSignature *commandSignature,
		bool dispatch,
		UINT maxCommandCount,
		ID3D12Resource *argumentBuffer,
		UINT64 argumentBufferOffset,
		ID3D12Resource *countBuffer,
		UINT64 countBufferOffset,
		Fn originalExecuteIndirect)
	{
		// Indirect draws/dispatches read descriptor tables: flush any
		// deferred draw-SRV restore before either forward below.
		DX12ModFlushDrawSrvReplacement(commandList);
		if (!DX12ModNeedsPreSkinningUavProbe()) {
			if (originalExecuteIndirect) {
				originalExecuteIndirect(commandList, commandSignature, maxCommandCount,
					argumentBuffer, argumentBufferOffset, countBuffer, countBufferOffset);
			}
			return;
		}

		PreSkinProbe &probe = ScratchProbe();
		MigotoCommandVmUtils::State vm;
		vm.callNumbers = DX12CommandListRuntime::GetCallNumbers(commandList);
		// One VM per API call. The GPU supplies the actual group sizes at execution.
		if (dispatch) {
			vm.call.type = DrawCall::DispatchIndirect;
			vm.call.IndirectOffset = argumentBufferOffset;
		}
		PreparePreSkinProbe(commandList, &probe, vm);

		if (originalExecuteIndirect) {
			originalExecuteIndirect(commandList, commandSignature, maxCommandCount,
				argumentBuffer, argumentBufferOffset, countBuffer, countBufferOffset);
		}

		vm.FlushPostAssignments();
		DX12ModRestorePreSkinningUavReplacement(commandList);
	}

	static PreSkinProbe &ScratchProbe()
	{
		static thread_local PreSkinProbe probe;
		probe.uavs.clear();
		probe.srvs.clear();
		probe.cbvs.clear();
		probe.rootConstants.clear();
		probe.bindingsFound = false;
		probe.applied = false;
		probe.computeShaderHash = 0;
		probe.originalVertexCount = 0;
		probe.overrideVertexCount = 0;
		probe.dispatchOverride = DX12PreSkinDispatchOverride();
		return probe;
	}

	static void PreparePreSkinProbe(
		ID3D12GraphicsCommandList *commandList,
		PreSkinProbe *probe, MigotoCommandVmUtils::State &vm)
	{
		if (!probe || !DX12ModNeedsPreSkinningUavProbe())
			return;
		const bool debug = DX12DiagLog::DebugEnabled();

		ID3D12PipelineState *pipelineState =
			DX12CommandListRuntime::GetPipelineState(commandList);
		if (!pipelineState) {
			if (debug)
				DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: no PSO from runtime state\n");
			return;
		}

		DX12PsoShaderInfo shaderInfo = {};
		if (!DX12GetPipelineStateShaderInfo(pipelineState, &shaderInfo)) {
			if (debug)
				DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: GetShaderInfo failed\n");
			return;
		}
		if (!shaderInfo.hasCS) {
			if (debug) {
				static std::atomic<unsigned> sNonComputeLogs{0};
				if (sNonComputeLogs.fetch_add(1, std::memory_order_relaxed) < 5)
					DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: PSO is not compute\n");
			}
			return;
		}

		probe->computeShaderHash = shaderInfo.cs;
		if (debug)
			DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: compute PSO cs=%016llx\n",
				static_cast<unsigned long long>(probe->computeShaderHash));
		if (!DX12ModShouldTrackPreSkinBindingsForCs(probe->computeShaderHash)) {
			if (debug)
				DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: CS not in pre-skin list\n");
			return;
		}

		if (debug)
			DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: pre-skin CS match\n");
		probe->bindingsFound = DX12BindingTracker::GetCurrentComputeAll(
			commandList, &probe->uavs, &probe->srvs, &probe->cbvs, &probe->rootConstants);
		if (!probe->bindingsFound) {
			if (debug)
				DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: no compute bindings found\n");
			return;
		}

		if (debug)
			DX12_LOG_TEXT(
				"DX12ExecuteIndirectRuntime: bindings found uavs=%zu srvs=%zu cbvs=%zu\n",
				probe->uavs.size(), probe->srvs.size(), probe->cbvs.size());
		probe->applied = DX12ModApplyPreSkinningUavReplacement(
			commandList, probe->computeShaderHash, vm,
			probe->uavs, probe->srvs, probe->cbvs, probe->rootConstants,
			&probe->originalVertexCount, &probe->overrideVertexCount,
			&probe->dispatchOverride);
		if (debug) {
			if (probe->applied)
				DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: pre-skin applied origVtx=%u newVtx=%u\n",
					probe->originalVertexCount, probe->overrideVertexCount);
			else
				DX12_LOG_TEXT("DX12ExecuteIndirectRuntime: pre-skin matching failed\n");
		}
	}

};




// Per-thread cache of the draw-path direct descriptor prefilter result.
// It caches values of DX12TextureOverrideMatch and is consumed by the
// command-list executor, so it lives in the Runtime layer beside the match
// type it holds by value. It used to be defined in
// ModRuntime/DX12ModRuntimeInternal.h, the faux translation unit that splices
// fragments together at fixed lines.
class DX12DirectDescriptorPrefilterCache
{
public:
	UINT64 reloadGeneration = 0;
	ID3D12GraphicsCommandList *commandList = nullptr;
	DX12GraphicsSrvCacheKey bindings;
	UINT64 computeRootSerial = 0;
	UINT64 targetPlanFingerprint = 0;
	uint32_t vertexCount = 0;
	uint32_t indexCount = 0;
	uint32_t instanceCount = 0;
	uint32_t firstVertex = 0;
	uint32_t firstIndex = 0;
	uint32_t firstInstance = 0;
	bool evaluated = false;
	bool hasCandidate = false;
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> matchesByTarget;

	void Clear()
	{
		reloadGeneration = 0;
		commandList = nullptr;
		bindings = {};
		computeRootSerial = 0;
		targetPlanFingerprint = 0;
		vertexCount = 0;
		indexCount = 0;
		instanceCount = 0;
		firstVertex = 0;
		firstIndex = 0;
		firstInstance = 0;
		evaluated = false;
		hasCandidate = false;
		matchesByTarget.clear();
	}

	void SetInvocation(
		UINT64 generation,
		ID3D12GraphicsCommandList *list,
		const DX12SimulateContext *runtimeState,
		const DX12GraphicsSrvCacheKey &currentBindings,
		UINT64 currentTargetPlanFingerprint,
		uint32_t drawVertexCount,
		uint32_t drawIndexCount,
		uint32_t drawInstanceCount,
		uint32_t drawFirstVertex,
		uint32_t drawFirstIndex,
		uint32_t drawFirstInstance)
	{
		if (MatchesInvocation(
				generation,
				list,
				runtimeState,
				currentBindings,
				currentTargetPlanFingerprint,
				drawVertexCount,
				drawIndexCount,
				drawInstanceCount,
				drawFirstVertex,
				drawFirstIndex,
				drawFirstInstance)) {
			return;
		}
		reloadGeneration = generation;
		commandList = list;
		bindings = currentBindings;
		computeRootSerial = runtimeState ? runtimeState->computeDescriptorQuerySerial : 0;
		targetPlanFingerprint = currentTargetPlanFingerprint;
		vertexCount = drawVertexCount;
		indexCount = drawIndexCount;
		instanceCount = drawInstanceCount;
		firstVertex = drawFirstVertex;
		firstIndex = drawFirstIndex;
		firstInstance = drawFirstInstance;
		evaluated = false;
		hasCandidate = false;
		matchesByTarget.clear();
	}

	bool MatchesInvocation(
		UINT64 generation,
		ID3D12GraphicsCommandList *list,
		const DX12SimulateContext *runtimeState,
		const DX12GraphicsSrvCacheKey &currentBindings,
		UINT64 currentTargetPlanFingerprint,
		uint32_t drawVertexCount,
		uint32_t drawIndexCount,
		uint32_t drawInstanceCount,
		uint32_t drawFirstVertex,
		uint32_t drawFirstIndex,
		uint32_t drawFirstInstance) const
	{
		return runtimeState && reloadGeneration == generation &&
			commandList == list && bindings == currentBindings &&
			computeRootSerial == runtimeState->computeDescriptorQuerySerial &&
			targetPlanFingerprint == currentTargetPlanFingerprint &&
			vertexCount == drawVertexCount && indexCount == drawIndexCount &&
			instanceCount == drawInstanceCount && firstVertex == drawFirstVertex &&
			firstIndex == drawFirstIndex && firstInstance == drawFirstInstance;
	}
};


inline thread_local DX12DirectDescriptorPrefilterCache tlsDirectDescriptorPrefilterCache;

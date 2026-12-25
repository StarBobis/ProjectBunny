#include "DX12ModRuntimeInternal.h"
#include "DX12ClearCommandLists.h"
#include "DX12DispatchCommandLists.h"
#include "Config/DX12CpuCommandLists.h"

#include <array>

struct DX12ClearEventPrograms
{
	std::unordered_map<std::wstring, Bunny::PhasedCommandList> lists;
	std::unordered_set<std::wstring> proxyDestinations;
	DX12CustomShaderElementMap computeShaders;
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits;
	uint8_t activeMask = 0;
};

struct DX12ClearEventInvocation
{
	std::shared_ptr<const DX12ClearEventPrograms> programs;
	std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> snapshot;
	UINT64 generation = 0;
	DX12ClearEventKind kind = DX12ClearEventKind::RenderTargetView;
	ID3D12GraphicsCommandList *commandList = nullptr;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	DX12DescriptorSummary viewSummary{};
	bool hasViewSummary = false;
	DX12IaHashState emptyIa{};
	DX12ModIaReplacement dummyReplacement{};
	std::unique_ptr<DX12CommandListExecutor> executor;
	std::unordered_map<const Bunny::PhasedCommandList *, Bunny::CommandListExecution> frames;
	Bunny::TextureOverridePostLocalsMap postTextureOverrideLocals;
	std::unordered_map<const Bunny::TextureOverrideConfig *, size_t> postTextureOverrideLocalCursors;

	ID3D12Device *EnsureDevice()
	{
		if (!device && commandList)
			commandList->GetDevice(IID_PPV_ARGS(&device));
		return device.Get();
	}

	DX12CommandListExecutor &EnsureExecutor(const DrawCallParameters &call)
	{
		if (!executor) {
			executor = std::make_unique<DX12CommandListExecutor>(
				EnsureDevice(), commandList, emptyIa, call, &dummyReplacement);
			executor->mSuppressQueuedTextureOverridePost = true;
			executor->mDynamicTextureOverridePostLocalsWrite = &postTextureOverrideLocals;
			executor->mDynamicTextureOverridePostLocalsRead = &postTextureOverrideLocals;
			executor->mDynamicTextureOverridePostLocalCursors = &postTextureOverrideLocalCursors;
		}
		return *executor;
	}
};

void DX12ClearEventInvocationDeleter::operator()(DX12ClearEventInvocation *invocation) const
{
	delete invocation;
}

namespace {

std::shared_ptr<const DX12ClearEventPrograms> gActiveClearPrograms;

constexpr std::array<const wchar_t *, static_cast<size_t>(DX12ClearEventKind::Count)> kClearSectionNames = {
	L"clearrendertargetview",
	L"cleardepthstencilview",
	L"clearunorderedaccessviewuint",
	L"clearunorderedaccessviewfloat",
};

constexpr std::array<const wchar_t *, static_cast<size_t>(DX12ClearEventKind::Count)> kClearSectionTitleNames = {
	L"ClearRenderTargetView",
	L"ClearDepthStencilView",
	L"ClearUnorderedAccessViewUint",
	L"ClearUnorderedAccessViewFloat",
};

bool SupportsClearAction(const Bunny::CommandListAction &action)
{
	using Kind = Bunny::CommandListActionKind;
	switch (action.kind) {
	case Kind::Run:
		return MigotoIniCommandListUtils::IsExplicitCommandListSection(action.commandList) &&
			!action.batchDraws;
	case Kind::CheckTextureOverride:
	case Kind::HandlingSkip:
	case Kind::HandlingAbort:
	case Kind::ControlFlow:
	case Kind::VariableAssignment:
	case Kind::LocalVariableAssignment:
	case Kind::SetShaderConstant:
	case Kind::SetCommandListProxy:
	case Kind::SetFilterReference:
	case Kind::ResourceAssignment:
	case Kind::ClearUav:
	case Kind::StoreBufferFloat:
	case Kind::DumpResource:
	case Kind::SignalPreset:
	case Kind::AnalyseOptions:
	case Kind::ResetPerFrameLimit:
	case Kind::DrawOverlay:
	case Kind::UpscalingSwitchBb:
	case Kind::SetConstantBuffer:
	case Kind::SetShaderResource:
	case Kind::SetUnorderedAccessView:
	case Kind::SetShader:
	case Kind::Dispatch:
	case Kind::DispatchIndirect:
	case Kind::SnapshotOriginalTextures:
	case Kind::RestoreOriginalTextures:
	case Kind::MatchTextures:
		return true;
	default:
		return false;
	}
}

void ResolveClearViewSummary(
	ID3D12Device *device,
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
	ID3D12Resource *uavResource,
	DX12DescriptorSummary &summary,
	bool &hasSummary)
{
	summary = {};
	hasSummary = false;
	if (cpuHandle.ptr != 0 &&
		(DX12FindDescriptorSummaryByCpuHandle(cpuHandle.ptr, &summary) ||
		 DX12LookupLightOutputView(cpuHandle.ptr, &summary)))
		hasSummary = true;
	if (uavResource) {
		if (!summary.resource)
			summary.resource = uavResource;
		if (!summary.hasResourceDesc) {
			summary.resourceDesc = uavResource->GetDesc();
			summary.hasResourceDesc = true;
		}
		hasSummary = true;
	}
	if (hasSummary && summary.huntHash == 0 && summary.hasResourceDesc) {
		summary.huntHash = DX12TextureHashUtils::DescriptorHuntHash(device, summary);
		if (summary.huntHash == 0 && summary.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
			summary.huntHash = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(summary.resourceDesc, 0);
	}
}

Microsoft::WRL::ComPtr<ID3D12Resource> AcquireClearViewResource(const DX12DescriptorSummary &summary)
{
	Microsoft::WRL::ComPtr<ID3D12Resource> res;
	if (!summary.resource)
		return res;
	if (summary.viewResourceGeneration != 0) {
		res.Attach(DX12AcquireTrackedViewResource(summary.resource, summary.viewResourceGeneration));
	} else if (DX12RetainResource(summary.resource)) {
		res.Attach(summary.resource);
	}
	return res;
}

bool RunClearThisTextureOverrides(
	DX12ClearEventInvocation &inv,
	bool eventPost,
	Bunny::CommandListActionPhase phase,
	bool &skip)
{
	if (!inv.hasViewSummary || !inv.snapshot)
		return true;
	std::vector<const Bunny::TextureOverrideConfig *> matched;
	std::unordered_set<std::wstring> seenSections;
	Bunny::TextureMatchViewContext viewCtx{};
	const auto &view = inv.viewSummary;
	if (view.kind == DescriptorKind::UAV && view.hasResourceDesc &&
		view.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		viewCtx.uavByteWidth = view.bufferViewBytes ? view.bufferViewBytes : view.viewSize;
		viewCtx.hasUavByteWidth = viewCtx.uavByteWidth != 0;
	}
	Microsoft::WRL::ComPtr<ID3D12Resource> retainedTarget = AcquireClearViewResource(inv.viewSummary);
	uint32_t contentHash = 0;
	if (retainedTarget && inv.viewSummary.hasResourceDesc) {
		if (inv.viewSummary.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
			DX12TryGetTextureHash(retainedTarget.Get(), &contentHash);
		} else if (inv.viewSummary.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
			inv.viewSummary.huntHash == 0 && inv.viewSummary.resourceDesc.Width > 0) {
			const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = retainedTarget->GetGPUVirtualAddress();
			if (gpuVa != 0) {
				DX12BufferResourceSummary bufSummary{};
				const bool resolved = DX12ResolveTrackedBufferResourceByGpuVa(gpuVa, inv.viewSummary.resourceDesc.Width, &bufSummary);
				contentHash = DX12HashBufferResourceView(resolved ? &bufSummary : nullptr, gpuVa, inv.viewSummary.resourceDesc.Width);
			}
		}
	}
	const auto appendExactHashMatches = [&](uint32_t candidateHash) {
		if (candidateHash == 0)
			return;
		const auto bucket = inv.snapshot->textureOverridesByHash.find(candidateHash);
		if (bucket == inv.snapshot->textureOverridesByHash.end())
			return;
		for (const auto &triggered : bucket->second) {
			const auto *config = triggered.config;
			if (!config || TextureOverrideHasDrawContextMatch(*config))
				continue;
			if (config->hasMatchUavBytes && (!viewCtx.hasUavByteWidth || !config->MatchesUavBytes(viewCtx.uavByteWidth)))
				continue;
			if (seenSections.insert(config->section).second)
				matched.push_back(config);
		}
	};
	appendExactHashMatches(inv.viewSummary.huntHash);
	if (contentHash != 0 && contentHash != inv.viewSummary.huntHash)
		appendExactHashMatches(contentHash);
	if (inv.viewSummary.hasResourceDesc && inv.snapshot->hasAnyDimensionRules) {
		const UINT heapType = inv.viewSummary.hasResourceHeapType ?
			inv.viewSummary.resourceHeapType : static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT);
		Bunny::TextureDimensionMatch::Usage usages[2];
		const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(
			heapType, inv.viewSummary.resourceDesc, usages);
		if (usageCount > 0) {
			if (inv.viewSummary.kind == DescriptorKind::RTV)
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
			else if (inv.viewSummary.kind == DescriptorKind::DSV)
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
			else if (inv.viewSummary.kind == DescriptorKind::UAV) {
				viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
				if (inv.viewSummary.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
					if (inv.viewSummary.bufferViewRaw)
						viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
					if (inv.viewSummary.structureByteStride) {
						viewCtx.structureByteStride = inv.viewSummary.structureByteStride;
						viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured);
					}
				}
			}
			const uint64_t resolution = DX12GetTextureMatchResolution();
			for (size_t u = 0; u < usageCount; ++u) {
				const auto &candidates = inv.snapshot->textureOverridesByUsage[usages[u]];
				for (const auto &triggered : candidates) {
					if (!triggered.config || !triggered.config->dimensions ||
						TextureOverrideHasDrawContextMatch(*triggered.config))
						continue;
					if (!triggered.config->dimensions->Matches(inv.viewSummary.resourceDesc, resolution, heapType, viewCtx))
						continue;
					if (seenSections.insert(triggered.config->section).second)
						matched.push_back(triggered.config);
				}
			}
		}
	}
	if (matched.empty())
		return true;
	// DX11 checks a bound view by appending fuzzy candidates after the
	// exact hash matches. Higher priorities run last within each group.
	std::stable_sort(matched.begin(), matched.end(), [](const auto *a, const auto *b) {
		if (bool(a->dimensions) != bool(b->dimensions))
			return !a->dimensions;
		if (a->matchPriority != b->matchPriority)
			return a->matchPriority < b->matchPriority;
		return a->section < b->section;
	});
	auto &executor = inv.EnsureExecutor({});
	const auto runMatches = [&](bool overridePost) {
		Microsoft::WRL::ComPtr<ID3D12Resource> retainedTarget;
		if (inv.hasViewSummary)
			retainedTarget = AcquireClearViewResource(inv.viewSummary);
		uint32_t clearExtraFlags = 0;
		if (inv.kind == DX12ClearEventKind::RenderTargetView)
			clearExtraFlags = static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
		else if (inv.kind == DX12ClearEventKind::DepthStencilView)
			clearExtraFlags = static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
		else
			clearExtraFlags = static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
		for (const auto *config : matched) {
			DX12TextureOverrideMatch match;
			match.config = config;
			match.preRuntimeEffect = true;
			match.postRuntimeEffect = true;
			match.matchedHash = contentHash != 0 ? contentHash : inv.viewSummary.huntHash;
			match.resourceHash = contentHash;
			match.descriptorHash = inv.viewSummary.huntHash;
			match.thisResource = retainedTarget;
			match.thisFormat = static_cast<DXGI_FORMAT>(inv.viewSummary.viewFormat);
			match.thisExtraBindFlags = clearExtraFlags;
			inv.dummyReplacement.skip = false;
			const bool completed = executor.RunTextureOverride(match, 1, overridePost, overridePost);
			if (!eventPost && inv.dummyReplacement.skip)
				skip = true;
			if (!completed)
				return false;
		}
		return true;
	};
	if (phase == Bunny::CommandListActionPhase::Default)
		return runMatches(eventPost);
	// DX11 explicit checks run all matching pre lists, then all post lists at the call site.
	return runMatches(false) && runMatches(true);
}

bool FillClearThisTarget(const DX12ClearEventInvocation &inv, Microsoft::WRL::ComPtr<ID3D12Resource> &retained, DX12ThisTargetInfo &info)
{
	info = {};
	if (!inv.hasViewSummary || !inv.viewSummary.resource)
		return false;
	retained = AcquireClearViewResource(inv.viewSummary);
	if (!retained)
		return false;
	info.resource = retained.Get();
	info.viewFormat = static_cast<DXGI_FORMAT>(inv.viewSummary.viewFormat);
	info.structureStride = inv.viewSummary.structureByteStride;
	info.bufferOffset = inv.viewSummary.bufferViewOffset;
	info.bufferBytes = inv.viewSummary.bufferViewBytes ? inv.viewSummary.bufferViewBytes : inv.viewSummary.viewSize;
	info.hasBufferOffset = inv.viewSummary.hasResourceDesc &&
		inv.viewSummary.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
	info.descriptorSummary = &inv.viewSummary;
	info.huntHash = inv.viewSummary.huntHash;
	if (inv.kind == DX12ClearEventKind::RenderTargetView) {
		info.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
		info.fallbackState = D3D12_RESOURCE_STATE_RENDER_TARGET;
		info.hasFallbackState = true;
	} else if (inv.kind == DX12ClearEventKind::DepthStencilView) {
		info.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
		info.fallbackState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
		info.hasFallbackState = true;
	} else {
		info.extraBindFlags = static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
		info.fallbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		info.hasFallbackState = true;
	}
	return true;
}

void RunClearEventPhase(DX12ClearEventInvocation &inv, bool post, bool &skip)
{
	const auto &programs = *inv.programs;
	const std::wstring rootName = kClearSectionNames[static_cast<size_t>(inv.kind)];
	const auto frameFor = [&](const Bunny::PhasedCommandList &body) -> Bunny::CommandListExecution & {
		auto [it, inserted] = inv.frames.try_emplace(&body);
		if (inserted) {
			auto &vm = it->second.vm;
			vm.PushLocalScope();
			vm.callNumbers = DX12CommandListRuntime::GetCallNumbers(inv.commandList);
			vm.resourceContext = &inv;
			vm.drawContext = &inv;
			vm.rtDimension = [](const void *ctx, bool height) {
				return DX12ReadBoundRtDimension(static_cast<const DX12ClearEventInvocation *>(ctx)->commandList, nullptr, false, height);
			};
			vm.shaderFilter = [](const void *ctx, size_t stage) {
				return DX12ReadBoundShaderFilter(static_cast<const DX12ClearEventInvocation *>(ctx)->commandList, stage);
			};
			vm.shaderReflection = [](const void *ctx, MigotoCommandVmUtils::SrvStage stage, migoto::ShaderReflectionProperty property, int slot) {
				return DX12ReadBoundShaderReflection(static_cast<const DX12ClearEventInvocation *>(ctx)->commandList, stage, property, slot);
			};
			vm.layoutElement = [](const void *ctx, unsigned vbSlot, std::wstring_view semantic, unsigned semanticIndex, bool isOffset) {
				return DX12ReadBoundInputLayoutElement(static_cast<const DX12ClearEventInvocation *>(ctx)->commandList, nullptr, nullptr,
					vbSlot, semantic, semanticIndex, isOffset);
			};
			vm.boundProperty = [](const void *ctx, MigotoCommandVmUtils::SrvStage stage, unsigned slot, migoto::ResourceProperty property, migoto::BoundView view) {
				auto *invocation = const_cast<DX12ClearEventInvocation *>(static_cast<const DX12ClearEventInvocation *>(ctx));
				if (view == migoto::BoundView::Srv)
					return DX12BoundSrvProperty(invocation->commandList, stage, slot, property);
				auto *exec = invocation->executor.get();
				static const DX12DispatchSlotMap emptySlots;
				return DX12BoundCbvOrUavProperty(invocation->EnsureDevice(), invocation->commandList, stage, slot, property, view,
					exec ? exec->mComputeResources : emptySlots, exec ? exec->mComputeSession.get() : nullptr);
			};
			vm.textureFilter = [](void *ctx, MigotoCommandVmUtils::SrvStage stage, unsigned slot, bool candidateOnly) {
				auto *invocation = static_cast<DX12ClearEventInvocation *>(ctx);
				if (!invocation->snapshot)
					return candidateOnly ? 0.0f : -0.0f;
				const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
				const DrawCallParameters emptyCall{};
				const DX12TextureFilterQuery query{*invocation->snapshot, target, emptyCall, candidateOnly};
				return query.Observed(invocation->EnsureDevice(), invocation->commandList);
			};
			vm.targetTextureFilter = [](void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly) {
				auto *invocation = static_cast<DX12ClearEventInvocation *>(ctx);
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(*invocation, retained, thisInfo);
				const DrawCallParameters emptyCall{};
				return DX12EvaluateTargetTextureFilter(invocation->EnsureDevice(), invocation->commandList,
					invocation->executor ? invocation->executor->mComputeSession.get() : nullptr, nullptr,
					targetName, iniNamespace, emptyCall, candidateOnly, hasThis ? &thisInfo : nullptr);
			};
			vm.targetPoolIndex = DX12EvaluateTargetPoolIndex;
			vm.targetIdentity = [](const void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace) {
				auto *invocation = const_cast<DX12ClearEventInvocation *>(static_cast<const DX12ClearEventInvocation *>(ctx));
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(*invocation, retained, thisInfo);
				return DX12EvaluateTargetIdentity(invocation->EnsureDevice(), invocation->commandList,
					invocation->executor ? invocation->executor->mComputeSession.get() : nullptr, nullptr,
					targetName, iniNamespace, hasThis ? &thisInfo : nullptr);
			};
			vm.regionHash = [](const void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace,
				const migoto::BufferHashQuery &query, const DrawCallParameters *call) {
				auto *invocation = const_cast<DX12ClearEventInvocation *>(static_cast<const DX12ClearEventInvocation *>(ctx));
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(*invocation, retained, thisInfo);
				return DX12EvaluateBufferRegionOrSpatialHash(invocation->EnsureDevice(), invocation->commandList,
					invocation->executor ? invocation->executor->mComputeSession.get() : nullptr,
					invocation->executor ? &invocation->executor->mComputeResources : nullptr,
					targetName, iniNamespace, query, call, hasThis ? &thisInfo : nullptr);
			};
			vm.outputProperty = [](const void *ctx, std::wstring_view targetName, migoto::ResourceProperty property) {
				const auto *invocation = static_cast<const DX12ClearEventInvocation *>(ctx);
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(*invocation, retained, thisInfo);
				return DX12EvaluateOutputProperty(invocation->commandList, targetName, property, hasThis ? &thisInfo : nullptr);
			};
			vm.hammingDistance = [](const void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace,
				std::wstring_view argName, const DrawCallParameters *) {
				auto *invocation = const_cast<DX12ClearEventInvocation *>(static_cast<const DX12ClearEventInvocation *>(ctx));
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(*invocation, retained, thisInfo);
				return DX12EvaluateHammingDistance(invocation->EnsureDevice(), invocation->commandList,
					invocation->executor ? invocation->executor->mComputeSession.get() : nullptr, nullptr,
					targetName, iniNamespace, argName, hasThis ? &thisInfo : nullptr);
			};
			vm.scissor = [](const void *ctx, unsigned slot, ParamOverrideType edge) {
				return DX12CommandListExecutor::ReadGameScissor(
					static_cast<const DX12ClearEventInvocation *>(ctx)->commandList, slot, edge);
			};
			vm.iaProperty = [](const void *ctx, std::optional<unsigned> vertexSlot, migoto::ResourceProperty property, const DrawCallParameters &call) {
				return DX12CommandListExecutor::ReadGameIaProperty(
					static_cast<const DX12ClearEventInvocation *>(ctx)->commandList, vertexSlot, property, call);
			};
			vm.resourceDeclared = DX12NamedResourceDeclared;
			vm.resourceProperty = [](const void *ctx, const std::wstring &name, std::wstring_view ns, migoto::ResourceProperty property) {
				auto *invocation = const_cast<DX12ClearEventInvocation *>(static_cast<const DX12ClearEventInvocation *>(ctx));
				return DX12ReadNamedResourceProperty(invocation->EnsureDevice(), invocation->commandList,
					invocation->executor ? invocation->executor->mComputeSession.get() : nullptr, name, ns, property);
			};
		}
		return it->second;
	};
	const auto apply = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) -> bool {
		using Kind = Bunny::CommandListActionKind;
		switch (action.kind) {
		case Kind::HandlingSkip:
			if (!post)
				skip = true;
			break;
		case Kind::CheckTextureOverride:
			if (action.target.kind == Bunny::CommandListTargetKind::This) {
				if (!RunClearThisTextureOverrides(inv, post, action.phase, skip))
					return false;
			} else {
				auto &executor = inv.EnsureExecutor(vm.call);
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(inv, retained, thisInfo);
				DX12TextureOverrideMatch clearThisMatch;
				if (hasThis && retained) {
					clearThisMatch.thisResource = retained;
					clearThisMatch.thisFormat = thisInfo.viewFormat;
					clearThisMatch.thisExtraBindFlags = thisInfo.extraBindFlags;
					clearThisMatch.matchedHash = thisInfo.huntHash;
				}
				const DX12TextureOverrideMatch *prevThis = executor.mCurrentThisMatch;
				if (hasThis && retained)
					executor.mCurrentThisMatch = &clearThisMatch;
				inv.dummyReplacement.skip = false;
				const bool explicitBoth = action.phase != Bunny::CommandListActionPhase::Default;
				const bool completed = executor.RunCheckTextureOverrideAction(action, 1, post, explicitBoth);
				executor.mCurrentThisMatch = prevThis;
				if (!post && inv.dummyReplacement.skip)
					skip = true;
				if (!completed)
					return false;
			}
			break;
		case Kind::SnapshotOriginalTextures:
			inv.EnsureExecutor(vm.call).SnapshotOriginalTextures();
			break;
		case Kind::RestoreOriginalTextures:
			inv.EnsureExecutor(vm.call).RestoreOriginalTextures();
			break;
		case Kind::MatchTextures:
			inv.EnsureExecutor(vm.call).ApplyMatchTexturesAction(action);
			break;
		case Kind::DrawOverlay: {
			DX12SuppressAutoOverlayForCurrentPresent();
			DX12ModIaReplacement::CustomElementRecord record;
			record.generation = inv.generation;
			record.drawOverlayHere = true;
			inv.dummyReplacement.AddCustomElementRecord(record);
			DX12ModQueuePresentCustomElements(inv.commandList, &inv.dummyReplacement);
			break;
		}
		case Kind::UpscalingSwitchBb:
			DX12DeviceConfig::SwitchBbToReal();
			break;
		case Kind::DumpResource:
			if (DX12FrameAnalysisState::IsCapturing()) {
				auto &executor = inv.EnsureExecutor(vm.call);
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(inv, retained, thisInfo);
				DX12DumpNamedResource(executor.mDevice, inv.commandList, executor.mComputeSession.get(), inv.generation,
					action, &vm, hasThis ? &thisInfo : nullptr);
			}
			break;
		case Kind::StoreBufferFloat: {
			auto &executor = inv.EnsureExecutor(vm.call);
			Microsoft::WRL::ComPtr<ID3D12Resource> retained;
			DX12ThisTargetInfo thisInfo{};
			const bool hasThis = FillClearThisTarget(inv, retained, thisInfo);
			DX12StoreBufferFloat(executor.mDevice, inv.commandList, executor.mComputeSession.get(), inv.generation,
				vm, action, hasThis ? &thisInfo : nullptr, &executor.mComputeResources);
			break;
		}
		case Kind::ClearUav: {
			auto &executor = inv.EnsureExecutor(vm.call);
			Microsoft::WRL::ComPtr<ID3D12Resource> retained;
			DX12ThisTargetInfo thisInfo{};
			const bool hasThis = FillClearThisTarget(inv, retained, thisInfo);
			executor.ApplyUavClear(action, inv.generation, hasThis ? &thisInfo : nullptr);
			break;
		}
		case Kind::ResourceAssignment:
			if (inv.generation == DX12ModGetReloadGenerationFast()) {
				auto &executor = inv.EnsureExecutor(vm.call);
				Microsoft::WRL::ComPtr<ID3D12Resource> retained;
				DX12ThisTargetInfo thisInfo{};
				const bool hasThis = FillClearThisTarget(inv, retained, thisInfo);
				DX12TextureOverrideMatch clearThisMatch;
				if (hasThis && retained) {
					clearThisMatch.thisResource = retained;
					clearThisMatch.thisFormat = thisInfo.viewFormat;
					clearThisMatch.thisExtraBindFlags = thisInfo.extraBindFlags;
					clearThisMatch.matchedHash = thisInfo.huntHash;
				}
				const DX12TextureOverrideMatch *prevThis = executor.mCurrentThisMatch;
				if (hasThis && retained)
					executor.mCurrentThisMatch = &clearThisMatch;
				executor.ApplyResourceAssignment(action, programs.frameLimits.get(), vm);
				executor.mCurrentThisMatch = prevThis;
			}
			break;
		case Kind::SetConstantBuffer:
		case Kind::SetShaderResource:
		case Kind::SetUnorderedAccessView:
			if (action.target.stage == Bunny::CommandListShaderStage::Compute)
				inv.EnsureExecutor(vm.call).ApplyDescriptorTargetAction(action);
			break;
		case Kind::Dispatch: {
			std::array<UINT, 3> groups{};
			if (!ResolveDx12Dispatch(vm, action, groups) || !inv.commandList)
				break;
			auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(inv.commandList));
			auto *st = DX12CommandListRuntime::GetStatePtrFast(rawList);
			if (!st || !st->pipelineState)
				break;
			DX12PsoShaderInfo psoInfo{};
			if (!DX12GetPipelineStateShaderInfo(st->pipelineState, &psoInfo) || !psoInfo.hasCS)
				break;
			auto &executor = inv.EnsureExecutor(vm.call);
			if (!executor.mComputeResources.empty()) {
				if (!executor.mComputeSession)
					executor.mComputeSession = std::make_unique<DX12CustomComputeSession>();
				DX12DispatchWithResourceBindings(inv.EnsureDevice(), rawList, executor.mComputeResources,
					*executor.mComputeSession, inv.generation, groups,
					[&](ID3D12CommandSignature *sig, ID3D12Resource *argBuf) {
						DX12InternalReplayScope replay;
						if (sig && argBuf)
							rawList->ExecuteIndirect(sig, 1, argBuf, 0, nullptr, 0);
						else
							rawList->Dispatch(groups[0], groups[1], groups[2]);
					});
			} else {
				DX12InternalReplayScope replay;
				rawList->Dispatch(groups[0], groups[1], groups[2]);
			}
			break;
		}
		case Kind::DispatchIndirect: {
			std::array<uint32_t, 5> indirectArgs{};
			if (action.argCount != 1 || !ResolveDx12CommandArguments(vm, action, indirectArgs) || !inv.commandList)
				break;
			auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(inv.commandList));
			auto *st = DX12CommandListRuntime::GetStatePtrFast(rawList);
			if (!st || !st->pipelineState)
				break;
			DX12PsoShaderInfo psoInfo{};
			if (!DX12GetPipelineStateShaderInfo(st->pipelineState, &psoInfo) || !psoInfo.hasCS)
				break;
			auto &executor = inv.EnsureExecutor(vm.call);
			if (!executor.mComputeSession)
				executor.mComputeSession = std::make_unique<DX12CustomComputeSession>();
			Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
			DX12ThisTargetInfo thisInfo{};
			const bool hasThis = FillClearThisTarget(inv, retainedThis, thisInfo);
			std::wstring resolvedNamed = action.resource;
			DX12ComputeBufferSnapshot slotSnap;
			const DX12ComputeBufferSnapshot *explicitSnap = nullptr;
			if (action.poolReference) {
				if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
						vm, inv.generation, false, false, resolvedNamed))
					break;
			} else if (action.sourceTarget) {
				Bunny::CommandListTarget srcTarget = *action.sourceTarget;
				if (srcTarget.IsDynamicSlot()) {
					uint32_t dynSlot = 0;
					if (!DX12ResolveDynamicSlot(vm, srcTarget, action.iniNamespace, &dynSlot))
						break;
					srcTarget.slot = dynSlot;
					srcTarget.slotExpression.clear();
				}
				if (!DX12ResolveIndirectSourceSlot(inv.EnsureDevice(), inv.commandList, executor.mComputeSession.get(),
						&executor.mComputeResources, srcTarget, hasThis ? &thisInfo : nullptr, slotSnap))
					break;
				explicitSnap = &slotSnap;
			}
			DX12ExecuteCallerDispatchIndirect(inv.EnsureDevice(), inv.commandList, *executor.mComputeSession,
				executor.mComputeResources.empty() ? nullptr : &executor.mComputeResources, inv.generation,
				resolvedNamed, explicitSnap, indirectArgs[0]);
			break;
		}
		default:
			ApplyDx12CommandVmAction(vm, action, false, programs.frameLimits.get(), inv.generation);
			break;
		}
		return true;
	};
	const auto runChild = [&](const Bunny::CommandListAction &action, bool childPost, const auto &run,
		MigotoCommandVmUtils::State &caller) {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, childPost, run, caller);
		const auto name = Bunny::IniDocumentText::ToLower(action.commandList);
		const auto specIt = programs.computeShaders.find(name);
		if (specIt == programs.computeShaders.end())
			return true;
		if (auto *limit = Bunny::FindCommandFrameLimit(programs.frameLimits.get(), name); limit && !limit->Enter()) {
			caller.computeDispatchSucceeded = false;
			return true;
		}
		auto &executor = inv.EnsureExecutor(caller.call);
		bool completed = true;
		if (const auto *config = executor.SnapshotCommandListConfig(specIt->second.section)) {
			std::swap(executor.mVm, caller);
			executor.RunCustomCompute(*config, childPost, &completed);
			std::swap(executor.mVm, caller);
		}
		return completed;
	};
	Bunny::RunPhasedCommandList(programs.lists, rootName, post, frameFor,
		[](const auto &) { return true; }, apply, 0, runChild);
}

} // namespace

std::shared_ptr<const DX12ClearEventPrograms> DX12CompileClearEventPrograms(
	const Bunny::IniDocument &ini,
	const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits)
{
	std::vector<std::wstring> roots;
	for (const wchar_t *name : kClearSectionTitleNames) {
		if (ini.FindSection(name))
			roots.emplace_back(name);
	}
	if (roots.empty())
		return {};
	auto programs = std::make_shared<DX12ClearEventPrograms>();
	programs->frameLimits = std::move(frameLimits);
	programs->proxyDestinations = Bunny::CollectCommandListProxyGraph(ini).destinations;
	programs->lists = Bunny::CompilePhasedCommandLists<decltype(programs->lists)>(
		ini, std::move(roots), true, [](const auto &) { return true; }, SupportsClearAction);
	for (const auto &[name, spec] : elements) {
		if (!spec.IsComputeOnly(true))
			continue;
		const auto lower = Bunny::IniDocumentText::ToLower(name);
		if (programs->lists.contains(lower))
			programs->computeShaders.emplace(lower, spec);
	}
	uint8_t mask = 0;
	for (size_t i = 0; i < kClearSectionNames.size(); ++i) {
		const auto it = programs->lists.find(kClearSectionNames[i]);
		if (it != programs->lists.end() && (!it->second.pre.empty() || !it->second.post.empty()))
			mask |= static_cast<uint8_t>(1u << i);
	}
	programs->activeMask = mask;
	return mask ? std::move(programs) : nullptr;
}

void DX12PublishClearEventProgramsLocked(std::shared_ptr<const DX12ClearEventPrograms> programs)
{
	const uint8_t mask = programs ? programs->activeMask : 0u;
	gActiveClearPrograms = std::move(programs);
	gDX12ActiveClearEventMask.store(mask, std::memory_order_release);
}

bool DX12RunClearEventPre(
	DX12ClearEventKind kind,
	ID3D12GraphicsCommandList *commandList,
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
	ID3D12Resource *uavResource,
	DX12ClearEventHandle &outInvocation)
{
	outInvocation.reset();
	if (DX12InternalReplayState::IsActive() ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute) ||
		!DX12RuntimeState::IsModsMasterEnabled())
		return false;
	if (!DX12HasActiveClearEvent(kind))
		return false;

	std::shared_ptr<const DX12ClearEventPrograms> programs;
	UINT64 generation = 0;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	programs = gActiveClearPrograms;
	generation = gReloadGeneration;
	ReleaseSRWLockShared(&gModLock);
	if (!programs || !(programs->activeMask & static_cast<uint8_t>(1u << static_cast<uint8_t>(kind))))
		return false;
	if (!DX12CommandPhaseCurrent(generation))
		return false;

	DX12ClearEventHandle inv(new DX12ClearEventInvocation());
	inv->programs = std::move(programs);
	inv->snapshot = SnapshotCommandExecutionRuntimeShared();
	inv->generation = generation;
	inv->kind = kind;
	inv->commandList = commandList;
	ResolveClearViewSummary(inv->EnsureDevice(), cpuHandle, uavResource, inv->viewSummary, inv->hasViewSummary);

	bool skip = false;
	RunClearEventPhase(*inv, false, skip);
	outInvocation = std::move(inv);
	return skip;
}

void DX12RunClearEventPost(DX12ClearEventHandle &invocation)
{
	if (!invocation)
		return;
	if (DX12CommandPhaseCurrent(invocation->generation)) {
		bool ignoredSkip = false;
		RunClearEventPhase(*invocation, true, ignoredSkip);
	}
	invocation.reset();
}

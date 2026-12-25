#include "DX12ModRuntimeInternal.h"

namespace {
class DX12KeyEvalContext
{
public:
	explicit DX12KeyEvalContext(IDXGISwapChain *chain) : mSwapChain(chain) {}

	ID3D12Device *EnsureDevice()
	{
		if (!mDevice && mSwapChain)
			mSwapChain->GetDevice(IID_PPV_ARGS(&mDevice));
		return mDevice.Get();
	}

	static std::optional<float> ResourceProperty(const void *context, const std::wstring &name,
		std::wstring_view iniNamespace, migoto::ResourceProperty property)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		if (property == migoto::ResourceProperty::MatchFormat)
			return DX12CpuResourceMatchFormat(context, name, iniNamespace, property);
		return DX12ReadNamedResourceProperty(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, name, iniNamespace, property);
	}

	static float TargetIdentity(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		return DX12EvaluateTargetIdentity(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr, targetName, iniNamespace);
	}

	static float OutputProperty(const void *, std::wstring_view targetName, migoto::ResourceProperty property)
	{
		return DX12EvaluateOutputProperty(nullptr, targetName, property);
	}

	static float RegionHash(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
		const migoto::BufferHashQuery &query, const DrawCallParameters *call)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		return DX12EvaluateBufferRegionOrSpatialHash(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, query, call);
	}

	static float HammingDistance(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
		std::wstring_view argName, const DrawCallParameters *)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		return DX12EvaluateHammingDistance(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, argName);
	}

	static float TargetTextureFilter(void *context, std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly)
	{
		auto *ctx = static_cast<DX12KeyEvalContext *>(context);
		const DrawCallParameters emptyCall{};
		return DX12EvaluateTargetTextureFilter(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, emptyCall, candidateOnly);
	}

private:
	IDXGISwapChain *mSwapChain = nullptr;
	Microsoft::WRL::ComPtr<ID3D12Device> mDevice;
};

class DX12KeyVmContextScope
{
public:
	DX12KeyVmContextScope(Bunny::CpuCommandLists &lists, DX12KeyEvalContext *ctx) : mLists(lists)
	{
		const auto numbers = DX12CommandListRuntime::GetGlobalCallNumbers();
		for (auto &[name, list] : mLists) {
			list.vm.resourceContext = ctx;
			list.vm.drawContext = ctx;
			list.vm.callNumbers = numbers;
		}
	}

	~DX12KeyVmContextScope()
	{
		for (auto &[name, list] : mLists) {
			list.vm.resourceContext = nullptr;
			list.vm.drawContext = nullptr;
			list.vm.callNumbers.reset();
		}
	}

private:
	Bunny::CpuCommandLists &mLists;
};
} // namespace

namespace {
std::wstring ResolveKeyPresentBinding(const std::wstring &resource)
{
	auto name = gResourceAliases.Resolve(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(resource));
	if (!_wcsicmp(name.c_str(), L"null"))
		name.clear();
	return name;
}

template<typename T>
void BindKeyPresentSlot(std::vector<std::pair<UINT, T>> &slots, UINT slot, T value)
{
	auto found = std::find_if(slots.begin(), slots.end(), [slot](const auto &item) { return item.first == slot; });
	if (value == T{}) {
		if (found != slots.end())
			slots.erase(found);
	} else if (found == slots.end()) {
		slots.emplace_back(slot, std::move(value));
	} else {
		found->second = std::move(value);
	}
}

bool IsKeyStandaloneGraphicsElement(const Bunny::DX12CustomShaderElementSpec &spec)
{
	if (spec.callerGraphics || !spec.hasStage[0] || !_wcsicmp(spec.stageFiles[0].c_str(), L"null"))
		return false;
	if (spec.hasStage[5] && _wcsicmp(spec.stageFiles[5].c_str(), L"null"))
		return false;
	const bool hasPs = spec.hasStage[4] && _wcsicmp(spec.stageFiles[4].c_str(), L"null");
	return hasPs || spec.HasStreamOutputConfig();
}

bool IsKeyGraphicsDraw(Bunny::CommandListActionKind kind)
{
	using Kind = Bunny::CommandListActionKind;
	return kind == Kind::Draw || kind == Kind::DrawAuto || kind == Kind::DrawAutoStreamOut ||
		kind == Kind::DrawIndexed || kind == Kind::DrawIndexedAuto ||
		kind == Kind::DrawIndexedInstancedAuto || Bunny::IsIndirectGraphicsDraw(kind);
}
} // namespace

Bunny::CpuCommandLists BuildKeyCommandLists(const Bunny::IniDocument &ini,
	const std::vector<Bunny::MigotoKeyBindingUtils::Binding> &bindings, const Bunny::Presets &presets)
{
	std::vector<std::wstring> roots;
	for (const auto &binding : bindings)
		roots.insert(roots.end(), binding.runCommandLists.begin(), binding.runCommandLists.end());
	for (const auto &[name, preset] : presets)
		roots.insert(roots.end(), preset.binding.runCommandLists.begin(), preset.binding.runCommandLists.end());
	auto lists = Bunny::CompileCpuCommandLists(ini, std::move(roots), true);
	for (auto &[name, list] : lists) {
		list.vm.resourceDeclared = DX12NamedResourceDeclared;
		list.vm.resourceProperty = DX12KeyEvalContext::ResourceProperty;
		list.vm.targetIdentity = DX12KeyEvalContext::TargetIdentity;
		list.vm.outputProperty = DX12KeyEvalContext::OutputProperty;
		list.vm.regionHash = DX12KeyEvalContext::RegionHash;
		list.vm.hammingDistance = DX12KeyEvalContext::HammingDistance;
		list.vm.targetTextureFilter = DX12KeyEvalContext::TargetTextureFilter;
		list.vm.targetPoolIndex = DX12EvaluateTargetPoolIndex;
	}
	return lists;
}

bool DX12CommandListExecutor::RunKeyCommandPhase(const std::wstring &name, bool post, unsigned depth, IDXGISwapChain *swapChain)
{
	DX12ImmediatePresentGpuRunner gpu(swapChain, DX12ModGetReloadGenerationFast());
	DX12KeyEvalContext evalCtx(gpu.ActiveSwapChain());
	DX12KeyVmContextScope ctxScope(gKeyCommandLists, &evalCtx);
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto *snapshot = LoadCommandExecutionRuntimeSnapshot();
	const auto *limits = snapshot ? snapshot->frameLimits.get() : nullptr;
	DX12PresentCall gfxBindings;
	std::vector<DX12ModIaReplacement::CustomElementRecord> drawRecords;
	const Bunny::DX12CustomShaderElementSpec *activeGraphicsShader = nullptr;
	bool insideComputeShader = false;

	const auto findCustomSpec = [](const std::wstring &section) -> std::optional<Bunny::DX12CustomShaderElementSpec> {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto it = gCustomShaderElements.find(section);
		std::optional<Bunny::DX12CustomShaderElementSpec> out;
		if (it != gCustomShaderElements.end())
			out = it->second;
		ReleaseSRWLockShared(&gModLock);
		return out;
	};

	const auto runChild = [&](const Bunny::CommandListAction &action, bool childPost, const auto &run, MigotoCommandVmUtils::State &vm) -> bool {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, childPost, run, vm);
		const auto shaderKey = Bunny::IniDocumentText::ToLower(action.commandList);
		if (!gKeyCommandLists.contains(shaderKey))
			return true;
		auto *limit = Bunny::FindCommandFrameLimit(limits, shaderKey);
		if (limit && !limit->Enter())
			return true;
		const auto spec = findCustomSpec(action.commandList);
		if (spec && spec->IsComputeOnly(true)) {
			if (spec->hasStage[5] && _wcsicmp(spec->stageFiles[5].c_str(), L"null") != 0) {
				const auto path = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(
					spec->stageFiles[5], spec->sourceDir, L"");
				if (!Bunny::DX12CustomShaderCompile::CompileStage(path, 5, nullptr, spec->compileFlags))
					return true;
			}
			if (auto *exec = gpu.EnsureExecutor(vm.call)) {
				const bool prevCompute = std::exchange(insideComputeShader, true);
				const bool csCompleted = exec->RunNamedRootBothPhases(action.commandList);
				insideComputeShader = prevCompute;
				return csCompleted;
			}
			return true;
		}
		if (spec && IsKeyStandaloneGraphicsElement(*spec)) {
			if (!gpu.ActiveSwapChain())
				return true;
			const auto *prevShader = std::exchange(activeGraphicsShader, &*spec);
			const bool completed = run(false) && run(true);
			activeGraphicsShader = prevShader;
			return completed;
		}
		if (spec)
			return true;
		return run(false) && run(true);
	};

	const auto resolveKeyBindingOrPool = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) -> std::wstring {
		if (action.poolReference) {
			std::wstring slotName;
			if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace, vm, generation, false, false, slotName))
				return ResolveKeyPresentBinding(slotName);
			return {};
		}
		return ResolveKeyPresentBinding(action.resource);
	};

	const auto apply = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) -> bool {
		using Kind = Bunny::CommandListActionKind;
		if (ApplyDx12CommandVmAction(vm, action, false, limits))
			return true;
		switch (action.kind) {
		case Kind::DrawOverlay: {
			DX12SuppressAutoOverlayForCurrentPresent();
			auto &record = drawRecords.emplace_back();
			record.generation = generation;
			record.drawOverlayHere = true;
			break;
		}
		case Kind::UpscalingSwitchBb:
			DX12DeviceConfig::SwitchBbToReal();
			break;
		case Kind::SnapshotOriginalTextures:
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				exec->SnapshotOriginalTextures();
			break;
		case Kind::RestoreOriginalTextures:
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				exec->RestoreOriginalTextures();
			break;
		case Kind::MatchTextures:
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				exec->ApplyMatchTexturesAction(action);
			break;
		case Kind::CheckTextureOverride:
			if (auto *exec = gpu.EnsureExecutor(vm.call)) {
				const bool explicitBoth = action.phase != Bunny::CommandListActionPhase::Default;
				return exec->RunCheckTextureOverrideAction(action, 1, post, explicitBoth);
			}
			break;
		case Kind::ResourceAssignment: {
			ID3D12Device *dev = evalCtx.EnsureDevice();
			Bunny::ResourceCopyAdmission admission(limits, action.resource);
			if (!AssignNamedReference(action, dev, nullptr, nullptr, generation, &admission, &vm)) {
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					exec->ApplyResourceAssignment(action, limits, vm);
				else
					DX12_LOG("DX12ResourceAliasDiag", "event=unsupported_copy target=%S phase=Key", action.value.c_str());
			}
			break;
		}
		case Kind::ClearUav:
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				exec->ApplyUavClear(action, generation);
			break;
		case Kind::StoreBufferFloat:
			gpu.Flush(true);
			if (ID3D12Device *dev = gpu.EnsureDevice())
				DX12StoreBufferFloat(dev, nullptr, nullptr, generation, vm, action);
			break;
		case Kind::DumpResource:
			if (DX12FrameAnalysisState::IsCapturing()) {
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					DX12DumpNamedResource(exec->mDevice, exec->mCommandList, exec->mComputeSession.get(), generation, action, &vm);
			}
			break;
		case Kind::SetShaderResource:
			if (action.target.stage == Bunny::CommandListShaderStage::Compute) {
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					exec->ApplyDescriptorTargetAction(action);
			} else {
				std::wstring source = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
				if (action.poolReference) {
					std::wstring slotName;
					if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace, vm, generation, false, false, slotName))
						source = std::move(slotName);
				}
				const auto loweredSource = Bunny::IniDocumentText::ToLower(source);
				std::shared_ptr<const DX12TextureView> view;
				if (loweredSource == L"bb" || loweredSource == L"r_bb" || loweredSource == L"f_bb") {
					const DX12BackBufferSelect select =
						loweredSource == L"r_bb" ? DX12BackBufferSelect::Real :
						loweredSource == L"f_bb" ? DX12BackBufferSelect::Fake :
						DX12BackBufferSelect::Active;
					view = DX12DrawTextureCaptureUtils::ReadBackBuffer(evalCtx.EnsureDevice(), nullptr, generation, false, select);
				} else {
					const auto resName = gResourceAliases.Resolve(source);
					if (!resName.empty() && DX12DrawTextureCaptureUtils::ReadNamedView(evalCtx.EnsureDevice(), nullptr, nullptr, resName, view)
						!= DX12NamedTextureResult::Resolved)
						view.reset();
				}
				if (view || !action.preserveSrvOnNull || !_wcsicmp(source.c_str(), L"null"))
					BindKeyPresentSlot(gfxBindings.pixelTextures, action.target.slot, std::move(view));
			}
			break;
		case Kind::SetConstantBuffer:
			if (action.target.stage == Bunny::CommandListShaderStage::Compute) {
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					exec->ApplyDescriptorTargetAction(action);
			} else {
				BindKeyPresentSlot(gfxBindings.constantBuffers, action.target.slot, resolveKeyBindingOrPool(vm, action));
			}
			break;
		case Kind::SetUnorderedAccessView:
			if (action.target.stage == Bunny::CommandListShaderStage::Compute) {
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					exec->ApplyDescriptorTargetAction(action);
			} else {
				BindKeyPresentSlot(gfxBindings.uavBuffers, action.target.slot, resolveKeyBindingOrPool(vm, action));
			}
			break;
		case Kind::SetRenderTarget:
			if (action.target.slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
				const auto lowered = Bunny::IniDocumentText::ToLower(action.value);
				if (lowered == L"r_bb" || lowered == L"set_viewport r_bb" ||
					((lowered == L"bb" || lowered == L"set_viewport bb") && !DX12DeviceConfig::BbIsUpscalingBb())) {
					gfxBindings.renderTargets[action.target.slot].clear();
					gfxBindings.renderTargetMask &= ~(1u << action.target.slot);
				} else if (lowered == L"f_bb" || lowered == L"set_viewport f_bb" ||
					((lowered == L"bb" || lowered == L"set_viewport bb") && DX12DeviceConfig::BbIsUpscalingBb())) {
					gfxBindings.renderTargets[action.target.slot] = L"__dx12_fake_bb__";
					gfxBindings.renderTargetMask |= (1u << action.target.slot);
				} else {
					gfxBindings.renderTargets[action.target.slot] = resolveKeyBindingOrPool(vm, action);
					gfxBindings.renderTargetMask |= (1u << action.target.slot);
				}
			}
			break;
		case Kind::SetDepthStencil:
			gfxBindings.depthTarget = resolveKeyBindingOrPool(vm, action);
			gfxBindings.hasDepthTarget = true;
			break;
		case Kind::SetVertexBuffer:
			BindKeyPresentSlot(gfxBindings.vertexBuffers, action.target.slot, resolveKeyBindingOrPool(vm, action));
			break;
		case Kind::SetIndexBuffer:
			gfxBindings.indexResource = resolveKeyBindingOrPool(vm, action);
			break;
		case Kind::SetStreamOutput:
			if (action.target.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
				gfxBindings.streamOutputs[action.target.slot] = resolveKeyBindingOrPool(vm, action);
				gfxBindings.streamOutputMask |= (1u << action.target.slot);
			}
			break;
		case Kind::Dispatch: {
			std::array<UINT, 3> groups{};
			if (!ResolveDx12Dispatch(vm, action, groups))
				break;
			auto *exec = gpu.EnsureExecutor(vm.call);
			if (!exec || !exec->mDevice || !exec->mCommandList)
				break;
			const auto *st = DX12CommandListRuntime::GetStatePtrFast(exec->mCommandList);
			ID3D12PipelineState *activePso = st ? st->GamePipeline() : nullptr;
			DX12PsoShaderInfo psoInfo{};
			if (!activePso || !DX12GetPipelineStateShaderInfo(activePso, &psoInfo) || !psoInfo.hasCS)
				break;
			if (!exec->mComputeResources.empty()) {
				if (!exec->mComputeSession)
					exec->mComputeSession = std::make_unique<DX12CustomComputeSession>();
				DX12DispatchWithResourceBindings(exec->mDevice, exec->mCommandList, exec->mComputeResources,
					*exec->mComputeSession, generation, groups,
					[&](ID3D12CommandSignature *sig, ID3D12Resource *argBuf) {
						DX12InternalReplayScope replay;
						if (sig && argBuf)
							exec->mCommandList->ExecuteIndirect(sig, 1, argBuf, 0, nullptr, 0);
						else
							exec->mCommandList->Dispatch(groups[0], groups[1], groups[2]);
					});
			} else {
				DX12InternalReplayScope replay;
				exec->mCommandList->Dispatch(groups[0], groups[1], groups[2]);
			}
			break;
		}
		case Kind::DispatchIndirect: {
			std::array<uint32_t, 5> indirectArgs{};
			if (action.argCount != 1 || !ResolveDx12CommandArguments(vm, action, indirectArgs))
				break;
			auto *exec = gpu.EnsureExecutor(vm.call);
			if (!exec || !exec->mDevice || !exec->mCommandList)
				break;
			const auto *st = DX12CommandListRuntime::GetStatePtrFast(exec->mCommandList);
			ID3D12PipelineState *activePso = st ? st->GamePipeline() : nullptr;
			DX12PsoShaderInfo psoInfo{};
			if (!activePso || !DX12GetPipelineStateShaderInfo(activePso, &psoInfo) || !psoInfo.hasCS)
				break;
			if (!exec->mComputeSession)
				exec->mComputeSession = std::make_unique<DX12CustomComputeSession>();
			std::wstring resolvedNamed = action.resource;
			DX12ComputeBufferSnapshot slotSnap;
			const DX12ComputeBufferSnapshot *explicitSnap = nullptr;
			if (action.poolReference) {
				if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
						vm, generation, false, false, resolvedNamed))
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
				if (!DX12ResolveIndirectSourceSlot(exec->mDevice, exec->mCommandList, exec->mComputeSession.get(),
						&exec->mComputeResources, srcTarget, nullptr, slotSnap))
					break;
				explicitSnap = &slotSnap;
			}
			DX12ExecuteCallerDispatchIndirect(exec->mDevice, exec->mCommandList, *exec->mComputeSession,
				exec->mComputeResources.empty() ? nullptr : &exec->mComputeResources, generation,
				resolvedNamed, explicitSnap, indirectArgs[0]);
			break;
		}
		default:
			if (IsKeyGraphicsDraw(action.kind) && activeGraphicsShader) {
				DX12ModIaReplacement::DrawCall draw;
				std::wstring argBuf;
				UINT argOff = 0;
				if (Bunny::IsIndirectGraphicsDraw(action.kind)) {
					std::array<uint32_t, 5> args{};
					if (action.argCount != 1 || !ResolveDx12CommandArguments(vm, action, args) || args[0] % sizeof(UINT))
						return true;
					argBuf = ResolveKeyPresentBinding(action.resource);
					if (argBuf.empty())
						return true;
					argOff = args[0];
					draw.indexed = action.kind == Kind::DrawIndexedInstancedIndirect;
				} else if (action.kind == Kind::DrawAutoStreamOut) {
					draw.indexed = false;
					draw.autoCount = true;
				} else if (!ResolveDx12Draw(vm, action, draw) || (!draw.count && !draw.autoCount) ||
					(draw.explicitInstances && !draw.instanceCount)) {
					return true;
				}
				if (draw.indexed && gfxBindings.indexResource.empty())
					return true;
				auto &record = drawRecords.emplace_back();
				record.spec = *activeGraphicsShader;
				record.indirectResource = std::move(argBuf);
				record.indirectOffset = argOff;
				if (activeGraphicsShader->iniParamsRegister >= 0)
					record.iniParams = SnapshotDx12ElementIniParams();
				record.textureSlots = gfxBindings.pixelTextures;
				record.cbvSlots = gfxBindings.constantBuffers;
				record.uavSlots = gfxBindings.uavBuffers;
				ID3D12Device *dev = evalCtx.EnsureDevice();
				if (gfxBindings.streamOutputMask != 0 && dev) {
					auto soState = std::make_shared<DX12ModIaReplacement::StreamOutputOverrideState>();
					for (UINT s = 0; s < D3D12_SO_BUFFER_SLOT_COUNT; ++s) {
						if (!(gfxBindings.streamOutputMask & (1u << s)) || gfxBindings.streamOutputs[s].empty())
							continue;
						Microsoft::WRL::ComPtr<ID3D12Resource> buf, counter;
						UINT64 bytes = 0;
						D3D12_RESOURCE_STATES restoreState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
						if (DX12EnsureNamedStreamOutputBuffer(dev, gfxBindings.streamOutputs[s],
								buf, counter, bytes, restoreState) && buf && counter) {
							soState->slotMask |= (1u << s);
							soState->views[s] = { buf->GetGPUVirtualAddress(), bytes, counter->GetGPUVirtualAddress() };
							soState->resources[s] = std::move(buf);
							soState->counterResources[s] = std::move(counter);
							soState->restoreStates[s] = restoreState;
						}
					}
					if (soState->Any())
						record.streamOutputOverride = std::move(soState);
				}
				if (gfxBindings.renderTargetMask != 0 || gfxBindings.hasDepthTarget) {
					auto outState = std::make_shared<DX12ModIaReplacement::OutputOverrideState>();
					for (UINT s = 0; s < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++s) {
						if (!(gfxBindings.renderTargetMask & (1u << s)))
							continue;
						outState->rtMask |= (1u << s);
						if (gfxBindings.renderTargets[s].empty() || !dev)
							continue;
						Microsoft::WRL::ComPtr<ID3D12Resource> res;
						D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
						Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
						D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
						bool bound = false;
						if (gfxBindings.renderTargets[s] == L"__dx12_fake_bb__") {
							if (DX12RuntimeState::AcquireCurrentBackBuffer(&res, DX12BackBufferSelect::Fake) && res) {
								D3D12_DESCRIPTOR_HEAP_DESC hd{};
								hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
								hd.NumDescriptors = 1;
								if (SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))) && heap) {
									rtv = heap->GetCPUDescriptorHandleForHeapStart();
									D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
									rtvDesc.Format = Bunny::DX12CustomShaderSurfaceCache::MakeTypedRtvFormat(res->GetDesc().Format);
									rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
									dev->CreateRenderTargetView(res.Get(), &rtvDesc, rtv);
									restoreState = D3D12_RESOURCE_STATE_PRESENT;
									bound = true;
								}
							}
						} else {
							bound = DX12EnsureNamedRenderTargetView(dev, gfxBindings.renderTargets[s], res, rtv, heap, restoreState) && res && rtv.ptr;
						}
						if (bound) {
							outState->rts[s] = rtv;
							outState->rtFormats[s] = Bunny::DX12CustomShaderSurfaceCache::MakeTypedRtvFormat(res->GetDesc().Format);
							outState->rtResources[s] = std::move(res);
							outState->rtRestoreStates[s] = restoreState;
							if (heap)
								outState->retainedHeaps.push_back(std::move(heap));
						}
					}
					if (gfxBindings.hasDepthTarget) {
						outState->hasDepth = true;
						if (!gfxBindings.depthTarget.empty() && dev) {
							Microsoft::WRL::ComPtr<ID3D12Resource> res;
							D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
							Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
							D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
							if (DX12EnsureNamedDepthStencilView(dev, gfxBindings.depthTarget, res, dsv, heap, restoreState) && res && dsv.ptr) {
								outState->dsv = dsv;
								outState->dsvFormat = DX12TypelessToTypedDsvFormat(res->GetDesc().Format);
								outState->dsvResource = std::move(res);
								outState->dsvRestoreState = restoreState;
								if (heap)
									outState->retainedHeaps.push_back(std::move(heap));
							}
						}
					}
					if (outState->Any())
						record.outputOverride = std::move(outState);
				}
				record.generation = generation;
				if (draw.indexed) {
					record.indexResource = gfxBindings.indexResource;
					record.baseVertex = draw.baseVertex;
				}
				record.vertexBuffers = gfxBindings.vertexBuffers;
				record.autoCount = draw.autoCount;
				record.drawCount = draw.count;
				record.drawStart = draw.start;
				record.drawInstanceCount = draw.explicitInstances ? draw.instanceCount : 1;
				record.drawFirstInstance = draw.firstInstance;
			}
			break;
		}
		return true;
	};

	const bool ok = Bunny::RunCpuCommandPhase(gKeyCommandLists, name, post,
		[](const std::wstring &) { return true; }, apply, depth, runChild);
	gpu.Flush(true);
	if (!drawRecords.empty()) {
		if (IDXGISwapChain *chain = gpu.ActiveSwapChain())
			DX12PresentOverlayCompose(chain, std::move(drawRecords), false);
	}
	return ok;
}

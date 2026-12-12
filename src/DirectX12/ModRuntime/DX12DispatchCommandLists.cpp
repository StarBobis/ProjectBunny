#include "DX12ModRuntimeInternal.h"
#include "DX12DispatchCommandLists.h"
#include "Config/DX12CpuCommandLists.h"
#include "DX12ShaderFixIndex.h"

struct DX12DispatchList : Bunny::PhasedCommandList {
	DX12InterpretedTextureActionsPlan prePlan, postPlan;
};

struct DX12DispatchPrograms {
	std::unordered_map<std::wstring, DX12DispatchList> lists;
	DX12CustomShaderElementMap shaders;
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits;
};

struct DX12DispatchCommandPlan {
	std::shared_ptr<const DX12DispatchPrograms> programs;
	UINT64 generation;
	const std::wstring *direct = nullptr;
	std::vector<const std::wstring *> regex;
	std::optional<std::vector<const std::wstring *>> dxilPatchRegex;
	DX12PreSkinComputeInvocation *preSkin = nullptr;
	std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> textureRules;
};

namespace {
// Swapped with the shader tables under gModLock. A recording keeps its
// generation alive through both phases, even if another thread reloads.
std::shared_ptr<const DX12DispatchPrograms> activePrograms;

bool SupportsDispatchAction(const Bunny::CommandListAction &action)
{
	using Kind = Bunny::CommandListActionKind;
	switch (action.kind) {
	case Kind::Run:
		return MigotoIniCommandListUtils::IsExplicitCommandListSection(action.commandList) &&
			(!action.batchDraws || !Bunny::IsCpuCustomShader(action.commandList));
	case Kind::DumpResource:
	case Kind::StoreBufferFloat:
	case Kind::ClearUav:
	case Kind::ResourceAssignment:
		return true;
	case Kind::SetShaderResource:
	case Kind::SetUnorderedAccessView:
	case Kind::SetConstantBuffer:
		return action.target.stage == Bunny::CommandListShaderStage::Compute;
	case Kind::SetShader:
		return action.key == L"cs";
	case Kind::DispatchIndirect:
	case Kind::Dispatch:
	case Kind::DrawFromCaller:
	case Kind::HandlingSkip:
	case Kind::HandlingAbort:
	case Kind::SignalPreset:
	case Kind::AnalyseOptions:
	case Kind::ResetPerFrameLimit:
	case Kind::ControlFlow:
	case Kind::VariableAssignment:
	case Kind::LocalVariableAssignment:
	case Kind::SetShaderConstant:
		return true;
	default:
		return false;
	}
}

// Each invocation owns its parameter block. Named lists inside it inherit
// that block, and nested shaders get their own dispatch result.
struct DispatchShaderCall {
	const Bunny::DX12CustomShaderElementSpec &spec;
	std::vector<float> parameters;
	bool issued = false;
	bool complete = true;
	bool bindingsValid = true;
};

class DispatchRecording {
public:
	DispatchRecording(ID3D12GraphicsCommandList *list, const DX12DispatchCommandPlan &plan) : list(list), plan(plan)
	{
		if (auto *preSkin = plan.preSkin) {
			compute = std::make_unique<DX12CustomComputeSession>();
			compute->preSkin = preSkin;
			if (!preSkin->paletteName.empty())
				compute->snapshots.emplace(preSkin->paletteName, preSkin->palette);
		}
	}

	DX12CommandListExecutor &Executor(const DrawCallParameters &call)
	{
		if (!executor) {
			executor = std::make_unique<DX12CommandListExecutor>(Device(), list, emptyIa, call, nullptr);
			executor->mComputeSession = std::move(compute);
		}
		return *executor;
	}

	bool Dispatch(const DX12DispatchSlotMap &slots, UINT64 generation, const std::array<UINT, 3> &groups,
		DX12NativeDispatch direct, bool explicitReplay)
	{
		const auto issue = [&](ID3D12CommandSignature *signature, ID3D12Resource *arguments) {
			if (explicitReplay && DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::Record(DX12Mcp::Operation::Dispatch, list, nullptr, nullptr, 0, 0, 0,
					groups[0], groups[1], groups[2]);
			if (signature)
				list->ExecuteIndirect(signature, 1, arguments, 0, nullptr, 0);
			else
				direct(list, groups[0], groups[1], groups[2]);
		};
		if (slots.empty()) {
			issue(nullptr, nullptr);
			return true;
		}
		return DX12DispatchWithResourceBindings(Device(), list, slots, Session(), generation, groups, issue);
	}

	std::optional<DX12ComputeResourceRef> CaptureSlot(D3D12_DESCRIPTOR_RANGE_TYPE type, const Bunny::CommandListAction &action)
	{
		return DX12ComputeResourceRef::CaptureSlot(type, action.resource, type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? Device() : nullptr,
			list, executor ? executor->mComputeSession.get() : compute.get(), action.preserveSrvOnNull);
	}

	std::optional<float> ResourceProperty(const std::wstring &name, std::wstring_view ns, migoto::ResourceProperty property) const
	{
		return DX12ReadNamedResourceProperty(Device(), list, executor ? executor->mComputeSession.get() : compute.get(), name, ns, property);
	}

	float IaProperty(std::optional<unsigned> vertexSlot, migoto::ResourceProperty property, const DrawCallParameters &call) const
	{
		return executor ? executor->ReadIaProperty(vertexSlot, property, call) :
			DX12CommandListExecutor::ReadGameIaProperty(list, vertexSlot, property, call);
	}

	float BoundCbvProperty(MigotoCommandVmUtils::SrvStage stage, UINT slot, migoto::ResourceProperty property) const
	{
		const auto &slots = shader && executor ? executor->mComputeResources : callerResources;
		return DX12BoundCbvProperty(Device(), list, stage, slot, property, slots);
	}

	float BoundSrvProperty(MigotoCommandVmUtils::SrvStage stage, UINT slot, migoto::ResourceProperty property) const
	{
		if (stage != MigotoCommandVmUtils::SrvStage::Compute)
			return executor ? executor->ReadBoundSrvProperty(stage, slot, property) : DX12BoundSrvProperty(list, stage, slot, property);
		const auto &slots = shader && executor ? executor->mComputeResources : callerResources;
		const auto found = slots.find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot});
		if (found == slots.end())
			return DX12BoundSrvProperty(list, stage, slot, property);
		return DX12AssignedComputeSrvProperty(Device(), list, executor ? executor->mComputeSession.get() : compute.get(), found->second, property, shader ? UINT_MAX : slot);
	}

	float TextureFilter(MigotoCommandVmUtils::SrvStage stage, UINT slot, bool candidateOnly)
	{
		if (stage != MigotoCommandVmUtils::SrvStage::Compute || shader || !plan.textureRules)
			return candidateOnly ? 0.0f : std::numeric_limits<float>::quiet_NaN();
		const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
		const DrawCallParameters call{DrawCall::Dispatch};
		const DX12TextureFilterQuery query{*plan.textureRules, target, call, candidateOnly};
		const auto found = callerResources.find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot});
		if (found == callerResources.end())
			return query.Observed(device.Get(), list);
		return query.Observed(Device(), list, &found->second, &Session(), plan.generation);
	}

	DX12DispatchSlotMap callerResources;
	DispatchShaderCall *shader = nullptr;

	ID3D12GraphicsCommandList *list;
private:
	DX12CustomComputeSession &Session()
	{
		auto &session = executor ? executor->mComputeSession : compute;
		if (!session)
			session = std::make_unique<DX12CustomComputeSession>();
		return *session;
	}

	ID3D12Device *Device() const
	{
		if (!device)
			list->GetDevice(IID_PPV_ARGS(&device));
		return device.Get();
	}

	const DX12DispatchCommandPlan &plan;
	mutable Microsoft::WRL::ComPtr<ID3D12Device> device;
	std::unique_ptr<DX12CustomComputeSession> compute;
	DX12IaHashState emptyIa;
	std::unique_ptr<DX12CommandListExecutor> executor;
};

void OrderCallerUavs(ID3D12GraphicsCommandList *list)
{
	// The game root signature can expose several UAVs, including directly
	// indexed descriptors. Their identities need not be known to replay.
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	list->ResourceBarrier(1, &barrier);
}

const std::wstring *FindRoot(const DX12DispatchPrograms &programs, const std::wstring &name)
{
	auto it = programs.lists.find(Bunny::IniDocumentText::ToLower(name));
	return it != programs.lists.end() && (!it->second.pre.empty() || !it->second.post.empty()) ? &it->first : nullptr;
}
}

std::shared_ptr<const DX12DispatchPrograms> DX12CompileDispatchPrograms(
	const Bunny::IniDocument &ini, const Bunny::ShaderOverrideMap &overrides,
	const Bunny::ShaderRegexMap &regexes, const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits, bool &computeRegexCommands, bool &usesResourceBindings,
	const std::vector<std::wstring> &extraRoots)
{
	std::vector<std::wstring> roots;
	for (const auto &[hash, group] : overrides)
		roots.push_back(group.section);
	for (const auto &[name, group] : regexes)
		if (std::any_of(group.shaderModels.begin(), group.shaderModels.end(),
			[](const auto &model) { return model.starts_with("cs_"); }))
			roots.push_back(group.section);
	for (const auto &extra : extraRoots)
		if (!extra.empty())
			roots.push_back(extra);
	auto programs = std::make_shared<DX12DispatchPrograms>();
	programs->frameLimits = std::move(frameLimits);
	programs->lists = Bunny::CompilePhasedCommandLists<decltype(programs->lists)>(ini, std::move(roots), true,
		[](const auto &) { return true; }, SupportsDispatchAction);
	// The cs line declares the independent pipeline. Only reachable compute
	// shaders can be invoked while recording an ordinary Dispatch.
	for (const auto &[name, spec] : elements) {
		const auto key = Bunny::IniDocumentText::ToLower(name);
		const auto body = programs->lists.find(key);
		if (body == programs->lists.end() || !spec.IsComputeOnly(true))
			continue;
		programs->shaders.emplace(key, spec);
		const auto declaration = [](const auto &action) { return action.kind == Bunny::CommandListActionKind::SetShader; };
		std::erase_if(body->second.pre, declaration);
		std::erase_if(body->second.post, declaration);
	}
	// Capture the game tables and root addresses before Dispatch, including on frames without a live readback.
	for (auto &[name, body] : programs->lists) {
		body.prePlan = BuildDx12InterpretedTextureActionsPlan(body.pre, true);
		body.postPlan = BuildDx12InterpretedTextureActionsPlan(body.post, true);
	}
	const auto bindsSlot = [](const auto &action) {
		return action.kind == Bunny::CommandListActionKind::SetConstantBuffer ||
			action.kind == Bunny::CommandListActionKind::SetShaderResource ||
			action.kind == Bunny::CommandListActionKind::SetUnorderedAccessView;
	};
	usesResourceBindings = std::ranges::any_of(programs->lists, [&](const auto &entry) {
		return std::ranges::any_of(entry.second.pre, bindsSlot) || std::ranges::any_of(entry.second.post, bindsSlot);
	});
	computeRegexCommands = std::any_of(regexes.begin(), regexes.end(),
		[&](const auto &entry) { return FindRoot(*programs, entry.second.section) != nullptr; });
	return programs;
}

void DX12CollectDispatchBindingProperties(const DX12DispatchPrograms &programs, unsigned &properties)
{
	// Explicit pre/post commands and their children can be absent from the
	// flat recording lists. Use the actions shared by both execution modes.
	using Vm = MigotoCommandVmUtils;
	constexpr unsigned mask = Vm::GraphicsSrvProperties | Vm::ComputeSrvProperties | Vm::IaProperties | Vm::TextureFilterProperty;
	for (const auto &[name, body] : programs.lists) {
		if ((properties & mask) == mask)
			return;
		for (const auto *phase : {&body.pre, &body.post}) {
			for (const auto &action : *phase) {
				// A Dispatch can also inspect the game's graphics descriptors and IA.
				// Only compute slots have a TextureOverride context here.
				unsigned reads = Dx12CommandBindingProperties(action);
				if (!(reads & Vm::ComputeSrvProperties))
					reads &= ~Vm::TextureFilterProperty;
				properties |= reads;
			}
		}
	}
}

void DX12PublishDispatchProgramsLocked(std::shared_ptr<const DX12DispatchPrograms> programs)
{
	activePrograms = std::move(programs);
}

bool DX12DispatchRegexHasCommandsLocked(const std::wstring &section)
{
	return activePrograms && FindRoot(*activePrograms, section);
}

std::shared_ptr<const DX12DispatchCommandPlan> DX12ModCompileDispatchCommands(
	ID3D12PipelineState *pipeline, const DX12PsoShaderInfo &shader, bool &unconditionalSkip)
{
	DX12AcquireShaderOverrideMatchLock(pipeline);
	DX12DispatchCommandPlan plan{activePrograms, gReloadGeneration};
	const auto direct = gShaderOverrides.find(shader.cs);
	unconditionalSkip = direct != gShaderOverrides.end() && direct->second.handlingSkip;
	if (plan.programs) {
		const auto patch = DX12ShaderRegexPatchLocked(shader.cs);
		if (patch && patch->source == DX12ShaderFixSource::DxilRegex)
			plan.dxilPatchRegex.emplace();
		if (direct != gShaderOverrides.end())
			plan.direct = FindRoot(*plan.programs, direct->second.section);
		for (const auto &[name, group] : gShaderRegexes) {
			const auto *root = FindRoot(*plan.programs, group.section);
			if (root && DX12ShaderRegexMatchedLocked(group, shader.cs, shader.csModel))
				plan.regex.push_back(root);
			if (root && plan.dxilPatchRegex && DX12ShaderRegexMatchedLocked(group, shader.cs, shader.csModel, true))
				plan.dxilPatchRegex->push_back(root);
		}
	}
	// Preserve the original constant-time skip path when it is the sole command.
	const bool hasRegex = !plan.regex.empty() || (plan.dxilPatchRegex && !plan.dxilPatchRegex->empty());
	if (plan.direct && !hasRegex && unconditionalSkip) {
		const auto &body = plan.programs->lists.at(*plan.direct);
		if (body.pre.size() == 1 && body.pre.front().kind == Bunny::CommandListActionKind::HandlingSkip && body.post.empty())
			plan.direct = nullptr;
	}
	// Pin the rules from the same publication as the command lists through both phases.
	if (plan.direct || hasRegex)
		plan.textureRules = SnapshotCommandExecutionRuntimeShared();
	ReleaseSRWLockExclusive(&gModLock);
	if (!plan.direct && !hasRegex)
		return {};
	return std::make_shared<const DX12DispatchCommandPlan>(std::move(plan));
}

void DX12RunDispatchCommands(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	unsigned explicitStages, UINT x, UINT y, UINT z, DX12NativeDispatch issueCommand, const DX12GameDispatch &issueGame)
{
	const bool linkRegex = (explicitStages & (1u << DX12ShaderFixIndex::compute)) == 0;
	const auto &regex = (explicitStages & DX12BoundDxilRegexBit(DX12ShaderFixIndex::compute)) && plan.dxilPatchRegex ?
		*plan.dxilPatchRegex : plan.regex;
	if (!plan.direct && (!linkRegex || regex.empty())) {
		issueGame(nullptr);
		return;
	}
	DispatchRecording recording(list, plan);
	bool preSkinFailed = false;
	auto &shader = recording.shader;
	bool computeSucceeded = false;
	std::unordered_map<const Bunny::PhasedCommandList *, Bunny::CommandListExecution> frames;
	const auto frameFor = [&](const Bunny::PhasedCommandList &body) -> Bunny::CommandListExecution & {
		auto [it, inserted] = frames.try_emplace(&body);
		if (it->second.running)
			return it->second;
		auto &vm = it->second.vm;
		if (inserted) {
			vm.PushLocalScope();
			vm.call.type = DrawCall::Dispatch;
			vm.callNumbers = DX12CommandListRuntime::GetCallNumbers(list);
			vm.call.ThreadGroupCountX = x;
			vm.call.ThreadGroupCountY = y;
			vm.call.ThreadGroupCountZ = z;
			vm.resourceContext = &recording;
			vm.drawContext = &recording;
			vm.textureFilter = [](void *ctx, MigotoCommandVmUtils::SrvStage stage, unsigned slot, bool candidateOnly) {
				return static_cast<DispatchRecording *>(ctx)->TextureFilter(stage, slot, candidateOnly);
			};
			vm.shaderFilter = [](const void *ctx, size_t stage) {
				return DX12ReadBoundShaderFilter(static_cast<const DispatchRecording *>(ctx)->list, stage);
			};
			vm.iaProperty = [](const void *ctx, std::optional<unsigned> vertexSlot, migoto::ResourceProperty property, const DrawCallParameters &call) {
				return static_cast<const DispatchRecording *>(ctx)->IaProperty(vertexSlot, property, call);
			};
			vm.scissor = [](const void *ctx, unsigned slot, ParamOverrideType edge) {
				return DX12CommandListExecutor::ReadGameScissor(static_cast<const DispatchRecording *>(ctx)->list, slot, edge);
			};
			vm.boundProperty = [](const void *ctx, MigotoCommandVmUtils::SrvStage stage, unsigned slot, migoto::ResourceProperty property, bool cbv) {
				const auto &recording = *static_cast<const DispatchRecording *>(ctx);
				return cbv ? recording.BoundCbvProperty(stage, slot, property) : recording.BoundSrvProperty(stage, slot, property);
			};
			vm.resourceDeclared = DX12NamedResourceDeclared;
			vm.resourceProperty = [](const void *ctx, const std::wstring &name, std::wstring_view ns, migoto::ResourceProperty property) {
				return static_cast<const DispatchRecording *>(ctx)->ResourceProperty(name, ns, property);
			};
		}
		vm.localIniParams = shader && !shader->parameters.empty() ? shader->parameters.data() : nullptr;
		vm.localIniParamSlots = vm.localIniParams ? Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count : 0;
		vm.computeDispatchSucceeded = computeSucceeded;
		return it->second;
	};
	auto &callerResources = recording.callerResources;
	bool skip = false;
	bool callerBindings = true;
	bool pendingUavWrites = false;
	const auto apply = [&](auto &vm, const Bunny::CommandListAction &action) {
		using Kind = Bunny::CommandListActionKind;
		switch (action.kind) {
		case Kind::HandlingSkip:
			skip = true;
			break;
		case Kind::SetConstantBuffer:
		case Kind::SetShaderResource:
		case Kind::SetUnorderedAccessView: {
			const auto type = DescriptorRangeTypeForTarget(action.target.kind);
			const auto slot = std::make_pair(type, action.target.slot);
			auto reference = recording.CaptureSlot(type, action);
			if (!reference)
				break;
			if (!plan.programs->shaders.empty())
				recording.Executor(vm.call).mComputeResources.insert_or_assign(slot, *reference);
			if (!shader)
				callerResources.insert_or_assign(slot, std::move(*reference));
			break;
		}
		case Kind::DumpResource:
			if (DX12FrameAnalysisState::IsCapturing()) {
				auto &executor = recording.Executor(vm.call);
				DX12DumpNamedResource(executor.mDevice, list, executor.mComputeSession.get(), plan.generation, action);
			}
			break;
		case Kind::StoreBufferFloat: {
			auto &executor = recording.Executor(vm.call);
			DX12StoreBufferFloat(executor.mDevice, list, executor.mComputeSession.get(), plan.generation, vm, action);
			break;
		}
		case Kind::ClearUav:
			recording.Executor(vm.call).ApplyUavClear(action, plan.generation);
			break;
		case Kind::ResourceAssignment:
			if (plan.generation == DX12ModGetReloadGenerationFast())
				recording.Executor(vm.call).ApplyResourceAssignment(action, plan.programs->frameLimits.get(), vm);
			break;
		case Kind::SetShader:
			// This path replays the caller pipeline. Never dispatch into a
			// game UAV in place of a resource requested by the command list.
			if (shader)
				shader->bindingsValid = false;
			else
				callerBindings = false;
			break;
		case Kind::DispatchIndirect:
		case Kind::Dispatch:
		case Kind::DrawFromCaller: {
			std::array<UINT, 3> groups{x, y, z};
			if (action.kind == Kind::Dispatch && !ResolveDx12Dispatch(vm, action, groups)) {
				if (shader)
					shader->complete = false;
				break;
			}
			if (shader) {
				DX12ModRestorePreSkinningUavReplacement(list);
				auto &executor = recording.Executor(vm.call);
				const bool issued = shader->bindingsValid && (action.kind == Kind::DispatchIndirect ?
					executor.DispatchCustomShaderAction(shader->spec, action, vm, plan.generation) :
					executor.DispatchCustomShader(shader->spec, groups, vm.localIniParams, plan.generation));
				shader->issued |= issued;
				shader->complete &= issued;
				break;
			}
			if (plan.preSkin || action.kind == Kind::DispatchIndirect || !callerBindings)
				break;
			DX12InternalReplayScope replay;
			DX12ModRestorePreSkinningUavReplacement(list);
			DX12ModFlushDrawSrvReplacement(list);
			const bool hasWork = groups[0] && groups[1] && groups[2];
			if (hasWork)
				OrderCallerUavs(list);
			if (!recording.Dispatch(callerResources, plan.generation, groups, issueCommand, true))
				break;
			if (hasWork) {
				pendingUavWrites = true;
				if (DX12HotPathState::NeedsPreSkinProbe(DX12HotPathState::HookWorkFlags))
					DX12CommandListRuntime::BumpIaContentEpoch(list);
			}
			break;
		}
		default:
			ApplyDx12CommandVmAction(vm, action, false, plan.programs->frameLimits.get());
		}
	};
	const auto runChild = [&](const Bunny::CommandListAction &action, bool post, const auto &run,
		MigotoCommandVmUtils::State &caller) {
		bool completed = true;
		if (Bunny::IsCpuCustomShader(action.commandList)) {
			computeSucceeded = false;
			const auto name = Bunny::IniDocumentText::ToLower(action.commandList);
			const auto spec = plan.programs->shaders.find(name);
			auto *limit = Bunny::FindCommandFrameLimit(plan.programs->frameLimits.get(), name);
			if (spec != plan.programs->shaders.end() && (!limit || limit->Enter())) {
				DispatchShaderCall child{spec->second};
				if (child.spec.localComputeIniParams)
					child.parameters.resize(Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count * 4);
				const auto parent = std::exchange(shader, &child);
				completed = run(false) && run(true);
				shader = parent;
				computeSucceeded = completed && child.issued && child.complete;
			}
			if (plan.preSkin && !computeSucceeded)
				preSkinFailed = true;
		} else {
			completed = Bunny::RunNamedCpuChild{}(action, post, run, caller);
		}
		caller.computeDispatchSucceeded = computeSucceeded;
		return completed;
	};
	const bool prepared = !DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::InterpretComputeActions);
	const auto applyPrepared = [prepared](const DX12DispatchList &body, bool post, MigotoCommandVmUtils::State &vm,
		size_t &index, const Bunny::CommandListAction &action) {
		return prepared && (post ? body.postPlan : body.prePlan).ApplyComputeAction(vm, index, action);
	};
	const auto phase = [&](bool post) {
		const auto run = [&](const std::wstring &root) {
			return Bunny::RunPhasedCommandList(plan.programs->lists, root, post, frameFor,
				[](const auto &) { return true; }, apply, 0, runChild, applyPrepared);
		};
		if (plan.direct && !run(*plan.direct)) {
			preSkinFailed = true;
			return;
		}
		if (linkRegex)
			for (const auto *root : regex)
				if (!run(*root))
					break;
	};
	phase(false);
	if (!skip) {
		if (pendingUavWrites) {
			OrderCallerUavs(list);
			pendingUavWrites = false;
		}
		if (callerResources.empty() || !callerBindings) {
			issueGame(nullptr);
		} else {
			const DX12BoundDispatch bound = [&](UINT gx, UINT gy, UINT gz) {
				if (!recording.Dispatch(callerResources, plan.generation, {gx, gy, gz}, issueCommand, false))
					issueCommand(list, gx, gy, gz);
			};
			issueGame(&bound);
		}
	}
	phase(true);
	if (plan.preSkin && preSkinFailed)
		plan.preSkin->output = {};
	if (pendingUavWrites)
		OrderCallerUavs(list);
}

bool DX12RunNamedDispatchCommandList(
	ID3D12GraphicsCommandList *commandList, const std::wstring &commandListName, UINT64 generation,
	const std::array<UINT, 3> &groups, DX12PreSkinComputeInvocation &invocation)
{
	invocation.output = {};
	if (!commandList || commandListName.empty() || invocation.outputName.empty())
		return false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto programs = generation == gReloadGeneration ? activePrograms : nullptr;
	ReleaseSRWLockShared(&gModLock);
	if (!programs)
		return false;
	DX12DispatchCommandPlan plan{std::move(programs), generation};
	plan.direct = FindRoot(*plan.programs, commandListName);
	if (!plan.direct)
		return false;
	plan.preSkin = &invocation;
	const auto noopDispatch = [](ID3D12GraphicsCommandList *, UINT, UINT, UINT) {};
	const auto noopIssue = [](const DX12BoundDispatch *) {};
	DX12RunDispatchCommands(plan, commandList, 0, groups[0], groups[1], groups[2], noopDispatch, noopIssue);
	return invocation.output.resource && generation == DX12ModGetReloadGenerationFast();
}

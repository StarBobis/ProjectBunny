#include "DX12ModRuntimeInternal.h"
#include "DX12DispatchCommandLists.h"
#include "Config/DX12CpuCommandLists.h"
#include "DX12ShaderFixIndex.h"

struct DX12IndirectList : Bunny::PhasedCommandList {
	bool indirectScalar = true;
	bool indirectValid = true;
};

struct DX12DispatchList : DX12IndirectList {
	DX12InterpretedTextureActionsPlan prePlan, postPlan;
};

struct DX12DispatchPrograms {
	std::unordered_map<std::wstring, DX12DispatchList> lists;
	std::unordered_map<std::wstring, DX12IndirectList> graphics;
	std::unordered_set<std::wstring> proxyDestinations;
	DX12CustomShaderElementMap shaders;
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits;
	bool hasComputeRegexes = false;
};

struct DX12IndirectDrawRoot {
	const DX12IndirectList *list = nullptr;
	uint8_t stageMask = 0;
};

struct DX12IndirectDrawPlan {
	UINT64 generation = 0;
	std::shared_ptr<const DX12DispatchPrograms> programs;
	std::vector<DX12IndirectDrawRoot> roots;
};

struct DX12DispatchRegexLinks {
	std::vector<const std::wstring *> roots;
	bool indirectScalar = true;
	bool indirectValid = true;

	void Link(const std::wstring *root, bool scalar, bool valid)
	{
		if (root)
			roots.push_back(root);
		// An unsupported action can leave an empty direct-Dispatch body.
		// It still disqualifies this linked group of indirect commands.
		indirectScalar &= scalar;
		indirectValid &= valid;
	}
};

struct DX12DispatchCommandPlan {
	std::shared_ptr<const DX12DispatchPrograms> programs;
	UINT64 generation;
	const std::wstring *direct = nullptr;
	bool directIndirectScalar = true;
	bool directIndirectValid = true;
	DX12DispatchRegexLinks regex;
	std::optional<DX12DispatchRegexLinks> dxilPatchRegex;
	DX12PreSkinComputeInvocation *preSkin = nullptr;
	std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> textureRules;

	const DX12DispatchRegexLinks *LinkedRegex(unsigned explicitStages) const
	{
		if (explicitStages & (1u << DX12ShaderFixIndex::compute))
			return nullptr;
		return (explicitStages & DX12BoundDxilRegexBit(DX12ShaderFixIndex::compute)) && dxilPatchRegex ?
			&*dxilPatchRegex : &regex;
	}
};

namespace {
// Swapped with the shader tables under gModLock. A recording keeps its
// generation alive through both phases, even if another thread reloads.
std::shared_ptr<const DX12DispatchPrograms> activePrograms;
std::atomic<bool> gHasComputeShaderRegexes{false};

bool ExpressionMentionsThis(const std::wstring &expr)
{
	if (expr.size() < 4)
		return false;
	const std::wstring lower = Bunny::IniDocumentText::ToLower(expr);
	const auto isIdent = [](wchar_t ch) {
		return iswalnum(ch) || ch == L'_' || ch == L'$' || ch == L'\\';
	};
	size_t pos = lower.find(L"this");
	while (pos != std::wstring::npos) {
		const bool leftOk = (pos == 0) || !isIdent(lower[pos - 1]);
		const bool rightOk = (pos + 4 == lower.size()) || !isIdent(lower[pos + 4]);
		if (leftOk && rightOk)
			return true;
		pos = lower.find(L"this", pos + 4);
	}
	return false;
}

// Inspect before the ordinary Dispatch compiler drops unsupported actions.
// Even an inactive branch or a post-only child can disqualify an entire root.
bool IsIndirectScalar(const std::wstring &key, const Bunny::CommandListAction *action,
	MigotoCommandVmUtils::IniEvaluation evaluation)
{
	if (!action)
		return key == L"hash" || key == L"model" || key == L"shader_model" ||
			key == L"exclude_hash" || key == L"filter_index" || key == L"temps";
	using Kind = Bunny::CommandListActionKind;
	using Vm = MigotoCommandVmUtils;
	Vm::ExpressionContext context;
	context.iniEvaluation = evaluation;
	switch (action->kind) {
	case Kind::VariableAssignment:
		return migoto::ValidScalarVariableName(action->key) && !action->value.empty() &&
			!ExpressionMentionsThis(action->value) &&
			Vm::ExpressionParser::ValidSyntax(action->value, context);
	case Kind::LocalVariableAssignment:
		return migoto::ValidVariableName(Vm::ExtractVariableName(action->key)) &&
			!ExpressionMentionsThis(action->value) &&
			(action->value.empty() || Vm::ExpressionParser::ValidSyntax(action->value, context));
	case Kind::ControlFlow:
		for (const std::wstring_view prefix : {L"if ", L"elif ", L"else if "})
			if (action->key.starts_with(prefix)) {
				const std::wstring cond = action->key.substr(prefix.size());
				return !ExpressionMentionsThis(cond) && Vm::ExpressionParser::ValidSyntax(cond, context);
			}
		return action->key == L"else" || action->key == L"endif";
	case Kind::Run:
		return !action->batchDraws && MigotoIniCommandListUtils::StartsWithI(action->commandList, L"CommandList");
	default:
		return false;
	}
}

bool SupportsDispatchAction(const Bunny::CommandListAction &action);

bool IsIndirectComputeValid(const std::wstring &key, const Bunny::CommandListAction *action,
	MigotoCommandVmUtils::IniEvaluation evaluation, const Bunny::IniDocument &ini)
{
	if (IsIndirectScalar(key, action, evaluation))
		return true;
	if (evaluation != MigotoCommandVmUtils::IniEvaluation::IndirectDispatch)
		return false;
	if (!action)
		return key == L"max_executions_per_frame" || key == L"allow_duplicate_hash" || key == L"namespace";
	if (!SupportsDispatchAction(*action))
		return false;
	using Kind = Bunny::CommandListActionKind;
	using Vm = MigotoCommandVmUtils;
	Vm::ExpressionContext context;
	context.iniEvaluation = evaluation;
	auto validComputeExpr = [&](const std::wstring &expr) -> bool {
		if (expr.empty())
			return false;
		if (Vm::ExpressionParser::ValidSyntax(expr, context))
			return true;
		Vm::ExpressionContext fullCtx;
		if (!Vm::ExpressionParser::ValidSyntax(expr, fullCtx))
			return false;
		const auto lower = Bunny::IniDocumentText::ToLower(expr);
		const auto isIdent = [](wchar_t ch) {
			return iswalnum(ch) || ch == L'_' || ch == L'\\' || ch == L'.';
		};
		for (const std::wstring_view bad : { L"ps-", L"vs-", L"hs-", L"ds-", L"gs-" }) {
			size_t pos = lower.find(bad);
			while (pos != std::wstring::npos) {
				if (pos == 0 || !isIdent(lower[pos - 1]))
					return false;
				pos = lower.find(bad, pos + bad.size());
			}
		}
		if (lower == L"vs" || lower == L"hs" || lower == L"ds" || lower == L"gs" || lower == L"ps")
			return false;
		size_t arrow = lower.find(L"->");
		while (arrow != std::wstring::npos) {
			size_t start = arrow;
			while (start > 0 && isIdent(lower[start - 1]))
				--start;
			const std::wstring target = lower.substr(start, arrow - start);
			if (target.starts_with(L"resource")) {
				const std::wstring rawTarget = expr.substr(start, arrow - start);
				const std::wstring scoped = Bunny::MigotoCommandListParserText::ResolveResourceReference(
					rawTarget, action->iniNamespace);
				if (!ini.FindSection(scoped.c_str()) && !ini.FindSection(rawTarget.c_str()))
					return false;
			}
			arrow = lower.find(L"->", arrow + 2);
		}
		return true;
	};
	switch (action->kind) {
	case Kind::HandlingSkip:
		return !key.starts_with(L"post ") && action->phase != Bunny::CommandListActionPhase::PostOnly;
	case Kind::DrawFromCaller:
		return true;
	case Kind::VariableAssignment: {
		std::wstring poolName, poolIdx;
		const bool validPoolVar = MigotoCommandVmUtils::ParsePoolVariableSyntax(action->key, poolName, poolIdx) &&
			(poolIdx == L"*" || validComputeExpr(poolIdx));
		return (migoto::ValidScalarVariableName(action->key) || validPoolVar) &&
			(MigotoIniCommandListUtils::EqualsI(action->value, L"null") || validComputeExpr(action->value));
	}
	case Kind::LocalVariableAssignment:
		return migoto::ValidVariableName(Vm::ExtractVariableName(action->key)) &&
			(action->value.empty() || validComputeExpr(action->value));
	case Kind::ControlFlow:
		for (const std::wstring_view prefix : {L"if ", L"elif ", L"else if "})
			if (action->key.starts_with(prefix))
				return validComputeExpr(action->key.substr(prefix.size()));
		return action->key == L"else" || action->key == L"endif";
	case Kind::Run:
		return !action->batchDraws && (MigotoIniCommandListUtils::StartsWithI(action->commandList, L"CommandList") ||
			Bunny::IsCpuCustomShader(action->commandList));
	case Kind::SetShaderResource:
	case Kind::SetUnorderedAccessView:
	case Kind::SetConstantBuffer:
		return action->target.stage == Bunny::CommandListShaderStage::Compute;
	case Kind::SetShader:
		return action->key == L"cs";
	case Kind::CheckTextureOverride:
		return action->target.stage == Bunny::CommandListShaderStage::Compute ||
			action->target.kind == Bunny::CommandListTargetKind::This ||
			action->target.kind == Bunny::CommandListTargetKind::NamedResource ||
			action->target.kind == Bunny::CommandListTargetKind::PoolRange;
	case Kind::Dispatch:
	case Kind::DispatchIndirect:
	case Kind::HandlingAbort:
	case Kind::ResourceAssignment:
	case Kind::ClearUav:
	case Kind::StoreBufferFloat:
	case Kind::DumpResource:
	case Kind::SetShaderConstant:
	case Kind::SignalPreset:
	case Kind::AnalyseOptions:
	case Kind::ResetPerFrameLimit:
	case Kind::SetCommandListProxy:
	case Kind::SetFilterReference:
	case Kind::DrawOverlay:
	case Kind::UpscalingSwitchBb:
		return true;
	default:
		return false;
	}
}

struct IndirectDependencies {
	std::vector<DX12IndirectList *> parents;
	unsigned remaining = 0;
	unsigned depth = 0;
};

void ResolveIndirectFlag(auto &lists, bool DX12IndirectList::*flag)
{
	std::unordered_map<DX12IndirectList *, IndirectDependencies> graph;
	std::vector<DX12IndirectList *> ready;
	for (auto &[name, body] : lists) {
		if (!(body.*flag))
			continue;
		body.*flag = false;
		auto &node = graph[&body];
		for (const auto *actions : {&body.pre, &body.post}) {
			for (const auto &action : *actions) {
				if (action.kind != Bunny::CommandListActionKind::Run)
					continue;
				++node.remaining;
				const auto child = lists.find(Bunny::IniDocumentText::ToLower(action.commandList));
				if (child != lists.end())
					graph[&child->second].parents.push_back(&body);
			}
		}
		if (!node.remaining)
			ready.push_back(&body);
	}
	while (!ready.empty()) {
		auto *body = ready.back();
		ready.pop_back();
		body->*flag = true;
		const auto &child = graph.at(body);
		for (auto *parent : child.parents) {
			auto &node = graph.at(parent);
			node.depth = (std::max)(node.depth, child.depth + 1);
			if (--node.remaining == 0 && node.depth <= Bunny::MaxCommandListDepth)
				ready.push_back(parent);
		}
	}
}

void ResolveIndirectCalls(auto &lists)
{
	ResolveIndirectFlag(lists, &DX12IndirectList::indirectScalar);
	ResolveIndirectFlag(lists, &DX12IndirectList::indirectValid);
}

template<class Lists>
Lists CompileIndirectLists(const Bunny::IniDocument &ini, std::vector<std::wstring> roots,
	MigotoCommandVmUtils::GlobalVariables &declarations, MigotoCommandVmUtils::IniEvaluation evaluation,
	const auto &acceptAction)
{
	std::optional<Bunny::CommandListDeclarations> named;
	const auto enter = [&](const std::wstring &name) {
		if (name.starts_with(L"commandlist") || name.starts_with(L"builtincommandlist"))
			named.emplace(&declarations);
		else
			named.reset();
		return true;
	};
	const auto inspect = [&](DX12IndirectList &body, const std::wstring &key, const Bunny::CommandListAction *action) {
		const bool declOk = !action || !named || named->AcceptNamedAction(*action, key.starts_with(L"post "));
		if (body.indirectScalar)
			body.indirectScalar = IsIndirectScalar(key, action, evaluation) && declOk;
		if (body.indirectValid)
			body.indirectValid = IsIndirectComputeValid(key, action, evaluation, ini) && declOk;
	};
	const auto proxyGraph = Bunny::CollectCommandListProxyGraph(ini);
	auto lists = Bunny::CompilePhasedCommandLists<Lists>(ini, std::move(roots),
		evaluation == MigotoCommandVmUtils::IniEvaluation::IndirectDispatch, enter, acceptAction, nullptr, inspect);
	for (const auto &destination : proxyGraph.destinations)
		if (const auto it = lists.find(destination); it != lists.end())
			it->second.indirectScalar = false;
	ResolveIndirectCalls(lists);
	return lists;
}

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
	case Kind::SnapshotOriginalTextures:
	case Kind::RestoreOriginalTextures:
	case Kind::MatchTextures:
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
	case Kind::SetCommandListProxy:
	case Kind::SetFilterReference:
	case Kind::CheckTextureOverride:
	case Kind::DrawOverlay:
	case Kind::UpscalingSwitchBb:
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

thread_local std::unique_ptr<DX12CustomComputeSession> tlsPooledComputeSession;

std::unique_ptr<DX12CustomComputeSession> AcquirePooledComputeSession()
{
	if (tlsPooledComputeSession)
		return std::move(tlsPooledComputeSession);
	return std::make_unique<DX12CustomComputeSession>();
}

void ReturnPooledComputeSession(std::unique_ptr<DX12CustomComputeSession> session)
{
	DX12ReleaseTlsDirectPreSkinBufferResource();
	if (!session)
		return;
	if (!tlsPooledComputeSession) {
		session->preSkin = nullptr;
		session->parameters.Reset();
		session->clearCpuHeap.Reset();
		session->retained.clear();
		session->snapshots.clear();
		session->writtenBuffers.clear();
		session->writtenTextures.clear();
		session->parametersWritten = false;
		tlsPooledComputeSession = std::move(session);
	}
}

class DispatchRecording {
public:
	DispatchRecording() = default;

	DispatchRecording(ID3D12GraphicsCommandList *list, const DX12DispatchCommandPlan &plan)
	{
		Bind(list, &plan);
	}

	~DispatchRecording()
	{
		ResetAfterRun();
	}

	void Bind(ID3D12GraphicsCommandList *cmdList, const DX12DispatchCommandPlan *cmdPlan)
	{
		list = cmdList;
		plan = cmdPlan;
		shader = nullptr;
		rawDevice = nullptr;
		device.Reset();
		if (plan && plan->preSkin) {
			compute = AcquirePooledComputeSession();
			compute->preSkin = plan->preSkin;
			if (!plan->preSkin->paletteName.empty())
				compute->snapshots.emplace(plan->preSkin->paletteName, plan->preSkin->palette);
		}
	}

	void ResetAfterRun()
	{
		std::unique_ptr<DX12CustomComputeSession> pooled =
			executor ? std::move(executor->mComputeSession) : std::move(compute);
		const bool hadExecutor = executor != nullptr;
		executor.reset();
		compute.reset();
		ReturnPooledComputeSession(std::move(pooled));
		if (hadExecutor)
			dummyReplacement = DX12ModIaReplacement{};
		computeResources.clear();
		callerResources.clear();
		shader = nullptr;
		list = nullptr;
		plan = nullptr;
		rawDevice = nullptr;
		device.Reset();
	}

	DX12CommandListExecutor &Executor(const DrawCallParameters &call)
	{
		if (!executor) {
			executor = std::make_unique<DX12CommandListExecutor>(Device(), list, emptyIa, call, &dummyReplacement);
			executor->mComputeSession = std::move(compute);
			executor->mComputeResources = std::move(computeResources);
		}
		return *executor;
	}

	DX12DispatchSlotMap &ComputeResources()
	{
		return executor ? executor->mComputeResources : computeResources;
	}

	const DX12DispatchSlotMap &ComputeResources() const
	{
		return executor ? executor->mComputeResources : computeResources;
	}

	bool DispatchCustomShader(const Bunny::DX12CustomShaderElementSpec &spec, const std::array<UINT, 3> &groups,
		const float *localIniParams, UINT64 generation)
	{
		return DX12RunCustomCompute(Device(), list, spec, ComputeResources(), groups, Session(),
			localIniParams, generation, nullptr);
	}

	DX12ModIaReplacement dummyReplacement;

	DX12DispatchSlotMap SaveComputeResources() const
	{
		return ComputeResources();
	}

	void RestoreComputeResources(DX12DispatchSlotMap saved)
	{
		ComputeResources() = std::move(saved);
	}

	bool DispatchIndirect(const DX12DispatchSlotMap &slots, UINT64 generation, const std::function<void()> &issueIndirect)
	{
		const auto issue = [&](ID3D12CommandSignature *signature, ID3D12Resource *) {
			if (!signature)
				issueIndirect();
		};
		return DX12DispatchWithResourceBindings(Device(), list, slots, Session(), generation, {0, 0, 0}, issue);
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

	std::optional<DX12ComputeResourceRef> CaptureSlot(D3D12_DESCRIPTOR_RANGE_TYPE type, const Bunny::CommandListAction &action,
		MigotoCommandVmUtils::State &vm)
	{
		const bool rawView = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView);
		if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache))
			DX12InvalidateLoadedResourceViews(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
		if (action.bufferRegion) {
			const auto &copy = *action.bufferRegion;
			auto context = vm.Context(action.iniNamespace);
			context.requireDeclaredVariables = true;
			using Parser = MigotoCommandVmUtils::ExpressionParser;
			Parser start(copy.offset, context, Parser::Mode::Validated);
			Parser length(copy.length, context, Parser::Mode::Validated);
			const double offsetBytes = start.Parse();
			const double lengthBytes = length.Parse();
			const auto region = migoto::ReadBufferRegion(offsetBytes, lengthBytes);
			if (!region || !start.ok || !length.ok)
				return {};
			Bunny::CommandListTarget srcTarget = copy.sourceTarget;
			if (srcTarget.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				if (!DX12ResolveDynamicSlot(vm, srcTarget, action.iniNamespace, &dynSlot))
					return {};
				srcTarget.slot = dynSlot;
				srcTarget.slotExpression.clear();
			}
			std::wstring regionSrc = copy.source;
			if (copy.sourcePool) {
				if (!DX12ResolveGeneralPoolSlotName(*copy.sourcePool, action.iniNamespace, vm,
						plan->generation, false, false, regionSrc))
					return {};
			}
			DX12ComputeBufferSnapshot snap;
			const bool cbvAlign = type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
			const auto *activeSlots = shader ? &ComputeResources() : &callerResources;
			if (srcTarget.kind == Bunny::CommandListTargetKind::This) {
				DX12ComputeBufferSnapshot thisSnap;
				if (Executor(vm.call).CaptureComputeSourceBufferSnapshot(srcTarget, thisSnap) &&
					thisSnap.resource && thisSnap.byteWidth) {
					DX12ComputeResourceRef ref;
					ref.directRegion = std::move(thisSnap);
					ref.rawView = rawView || ref.directRegion->rawView;
					return ref;
				}
				return {};
			}
			if (!DX12ResolveBufferRegionRef(Device(), list, regionSrc, srcTarget, *region,
					cbvAlign, rawView || copy.IsRaw(), Session(), snap, nullptr, nullptr, nullptr,
					D3D12_RESOURCE_STATE_GENERIC_READ, activeSlots))
				return {};
			DX12ComputeResourceRef ref;
			ref.directRegion = std::move(snap);
			ref.rawView = rawView || ref.directRegion->rawView;
			return ref;
		}
		if (action.poolReference && action.poolReference->source.rangeEnd.empty()) {
			std::wstring slotName;
			if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace, vm,
					plan->generation, false, false, slotName))
				return {};
			auto ref = DX12ComputeResourceRef::CaptureSlot(type, slotName, type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? Device() : nullptr,
				list, executor ? executor->mComputeSession.get() : compute.get(), action.preserveSrvOnNull);
			if (ref)
				ref->rawView = rawView;
			return ref;
		}
		if (action.sourceTarget && !action.sourceTarget->IsRange()) {
			Bunny::CommandListTarget srcTarget = *action.sourceTarget;
			if (srcTarget.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				if (!DX12ResolveDynamicSlot(vm, srcTarget, action.iniNamespace, &dynSlot))
					return {};
				srcTarget.slot = dynSlot;
				srcTarget.slotExpression.clear();
			}
			return CaptureSourceSlotTarget(type, srcTarget, rawView, vm);
		}
		auto ref = DX12ComputeResourceRef::CaptureSlot(type, action.resource, type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? Device() : nullptr,
			list, executor ? executor->mComputeSession.get() : compute.get(), action.preserveSrvOnNull);
		if (ref)
			ref->rawView = rawView;
		return ref;
	}

	std::optional<DX12ComputeResourceRef> CaptureSourceSlotTarget(D3D12_DESCRIPTOR_RANGE_TYPE dstType,
		const Bunny::CommandListTarget &srcTarget, bool rawView, MigotoCommandVmUtils::State &vm)
	{
		const auto *activeSlots = shader ? &ComputeResources() : &callerResources;
		if (srcTarget.kind == Bunny::CommandListTargetKind::This) {
			DX12ComputeBufferSnapshot snap;
			if (Executor(vm.call).CaptureComputeSourceBufferSnapshot(srcTarget, snap) &&
				snap.resource && snap.byteWidth) {
				DX12ComputeResourceRef ref;
				ref.directRegion = std::move(snap);
				ref.rawView = rawView || ref.directRegion->rawView;
				return ref;
			}
			return {};
		}
		if (srcTarget.stage == Bunny::CommandListShaderStage::Compute) {
			const auto srcRangeType = srcTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
				(srcTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
			if (const auto it = activeSlots->find({ srcRangeType, srcTarget.slot }); it != activeSlots->end()) {
				auto copyRef = it->second;
				copyRef.rawView = copyRef.rawView || rawView;
				return copyRef;
			}
		}
		DX12ComputeBufferSnapshot snap;
		if (DX12CaptureBoundSlotBufferSnapshot(Device(), list, srcTarget, activeSlots, Session(), snap) &&
			snap.resource && snap.byteWidth) {
			DX12ComputeResourceRef ref;
			ref.directRegion = std::move(snap);
			ref.rawView = rawView || ref.directRegion->rawView;
			return ref;
		}
		if (dstType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
			std::shared_ptr<const DX12TextureView> view;
			if (Executor(vm.call).ReadGraphicsTexture(srcTarget, view)) {
				DX12ComputeResourceRef ref;
				ref.texture = std::move(view);
				return ref;
			}
		}
		return {};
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

	float BoundProperty(MigotoCommandVmUtils::SrvStage stage, UINT slot, migoto::ResourceProperty property, migoto::BoundView view) const
	{
		const auto &slots = shader ? ComputeResources() : callerResources;
		if (view != migoto::BoundView::Srv)
			return DX12BoundCbvOrUavProperty(Device(), list, stage, slot, property, view, slots, CurrentSession());
		if (stage != MigotoCommandVmUtils::SrvStage::Compute)
			return executor ? executor->ReadBoundSrvProperty(stage, slot, property) : DX12BoundSrvProperty(list, stage, slot, property);
		const auto found = slots.find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot});
		if (found == slots.end())
			return DX12BoundSrvProperty(list, stage, slot, property);
		return DX12AssignedComputeSrvProperty(Device(), list, executor ? executor->mComputeSession.get() : compute.get(), found->second, property, shader ? UINT_MAX : slot);
	}

	float TextureFilter(MigotoCommandVmUtils::SrvStage stage, UINT slot, bool candidateOnly)
	{
		if (stage != MigotoCommandVmUtils::SrvStage::Compute || shader || !plan || !plan->textureRules)
			return candidateOnly ? 0.0f : -0.0f;
		const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
		const DrawCallParameters call{DrawCall::Dispatch};
		const DX12TextureFilterQuery query{*plan->textureRules, target, call, candidateOnly};
		const auto found = callerResources.find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot});
		if (found == callerResources.end())
			return query.Observed(device.Get(), list);
		return query.Observed(Device(), list, &found->second, &Session(), plan->generation);
	}

	DX12DispatchSlotMap callerResources;
	DispatchShaderCall *shader = nullptr;

	ID3D12GraphicsCommandList *list = nullptr;
	const DX12CustomComputeSession *CurrentSession() const
	{
		return executor ? executor->mComputeSession.get() : compute.get();
	}
	ID3D12Device *Device() const
	{
		if (!rawDevice && list) {
			if (const auto *st = DX12CommandListRuntime::GetStatePtrFast(list); st && st->device) {
				rawDevice = st->device;
			} else {
				list->GetDevice(IID_PPV_ARGS(&device));
				rawDevice = device.Get();
			}
		}
		return rawDevice;
	}
private:
	DX12CustomComputeSession &Session()
	{
		auto &session = executor ? executor->mComputeSession : compute;
		if (!session)
			session = AcquirePooledComputeSession();
		return *session;
	}

	const DX12DispatchCommandPlan *plan = nullptr;
	mutable ID3D12Device *rawDevice = nullptr;
	mutable Microsoft::WRL::ComPtr<ID3D12Device> device;
	std::unique_ptr<DX12CustomComputeSession> compute;
	DX12DispatchSlotMap computeResources;
	DX12IaHashState emptyIa;
	std::unique_ptr<DX12CommandListExecutor> executor;
};

struct PooledDispatchState {
	DispatchRecording recording;
	std::unordered_map<const Bunny::PhasedCommandList *, Bunny::CommandListExecution> frames;
	bool inUse = false;
};

struct DispatchStateLease {
	PooledDispatchState *state = nullptr;
	std::unique_ptr<PooledDispatchState> fallback;
	bool pooled = false;

	DispatchStateLease(ID3D12GraphicsCommandList *list, const DX12DispatchCommandPlan &plan)
	{
		static thread_local std::unique_ptr<PooledDispatchState> tlsPool;
		if (!tlsPool)
			tlsPool = std::make_unique<PooledDispatchState>();
		if (!tlsPool->inUse) {
			state = tlsPool.get();
			state->inUse = true;
			pooled = true;
		} else {
			fallback = std::make_unique<PooledDispatchState>();
			state = fallback.get();
		}
		state->recording.Bind(list, &plan);
	}

	~DispatchStateLease()
	{
		if (state) {
			state->recording.ResetAfterRun();
			state->frames.clear();
			if (pooled)
				state->inUse = false;
		}
	}

	DispatchStateLease(const DispatchStateLease &) = delete;
	DispatchStateLease &operator=(const DispatchStateLease &) = delete;
};

void OrderCallerUavs(ID3D12GraphicsCommandList *list)
{
	// The game root signature can expose several UAVs, including directly
	// indexed descriptors. Their identities need not be known to replay.
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	list->ResourceBarrier(1, &barrier);
}

const std::wstring *FindRoot(const DX12DispatchPrograms &programs, const std::wstring &name,
	bool *indirectScalar = nullptr, bool *indirectValid = nullptr)
{
	auto it = programs.lists.find(Bunny::IniDocumentText::ToLower(name));
	if (indirectScalar)
		*indirectScalar = it != programs.lists.end() && it->second.indirectScalar;
	if (indirectValid)
		*indirectValid = it != programs.lists.end() && it->second.indirectValid;
	if (it == programs.lists.end())
		return nullptr;
	const bool active = !it->second.pre.empty() || !it->second.post.empty() ||
		programs.proxyDestinations.contains(it->first);
	return active ? &it->first : nullptr;
}
void MergeIndirectList(DX12IndirectList &dst, const DX12IndirectList &src)
{
	dst.indirectScalar &= src.indirectScalar;
	dst.indirectValid &= src.indirectValid;
	dst.hasLateLocals |= src.hasLateLocals;
	uint32_t maxSlot = dst.sectionLocalSlot;
	for (const auto &a : dst.pre)
		maxSlot = (std::max)(maxSlot, a.branchLocalSlot);
	for (const auto &a : dst.post)
		maxSlot = (std::max)(maxSlot, a.branchLocalSlot);
	const auto appendShifted = [&](std::vector<Bunny::CommandListAction> &out,
		const std::vector<Bunny::CommandListAction> &in) {
		for (auto action : in) {
			if (action.branchLocalSlot) {
				if (src.sectionLocalSlot && action.branchLocalSlot == src.sectionLocalSlot && dst.sectionLocalSlot)
					action.branchLocalSlot = dst.sectionLocalSlot;
				else
					action.branchLocalSlot += maxSlot;
			}
			out.push_back(std::move(action));
		}
	};
	if (!dst.sectionLocalSlot && src.sectionLocalSlot)
		dst.sectionLocalSlot = src.sectionLocalSlot + maxSlot;
	appendShifted(dst.pre, src.pre);
	appendShifted(dst.post, src.post);
}

std::shared_ptr<const DX12DirectPreSkinCommandDesc> TryBuildDirectPreSkinCommandDesc(
	const DX12DispatchPrograms &programs, const std::wstring &rootKey)
{
	using Kind = Bunny::CommandListActionKind;
	if (programs.proxyDestinations.contains(rootKey))
		return {};
	const auto rootIt = programs.lists.find(rootKey);
	if (rootIt == programs.lists.end())
		return {};
	std::wstring shaderKey;
	const auto directShaderIt = programs.shaders.find(rootKey);
	if (directShaderIt != programs.shaders.end()) {
		shaderKey = rootKey;
	} else {
		const auto &rootBody = rootIt->second;
		if (!rootBody.post.empty() || rootBody.pre.size() != 1)
			return {};
		const auto &runAction = rootBody.pre.front();
		if (runAction.kind != Kind::Run || runAction.batchDraws ||
			runAction.phase != Bunny::CommandListActionPhase::Default ||
			!Bunny::IsCpuCustomShader(runAction.commandList))
			return {};
		shaderKey = Bunny::IniDocumentText::ToLower(runAction.commandList);
		if (programs.proxyDestinations.contains(shaderKey))
			return {};
	}
	const auto specIt = programs.shaders.find(shaderKey);
	const auto shaderBodyIt = programs.lists.find(shaderKey);
	if (specIt == programs.shaders.end() || shaderBodyIt == programs.lists.end())
		return {};
	if (specIt->second.localComputeIniParams ||
		Bunny::FindCommandFrameLimit(programs.frameLimits.get(), shaderKey))
		return {};
	const auto &shaderBody = shaderBodyIt->second;
	if (!shaderBody.post.empty() || shaderBody.pre.empty())
		return {};

	auto desc = std::make_shared<DX12DirectPreSkinCommandDesc>();
	desc->spec = &specIt->second;
	bool sawDispatch = false;
	for (size_t i = 0; i < shaderBody.pre.size(); ++i) {
		const auto &action = shaderBody.pre[i];
		if (action.phase != Bunny::CommandListActionPhase::Default)
			return {};
		if (action.kind == Kind::SetShaderResource || action.kind == Kind::SetUnorderedAccessView) {
			if (sawDispatch)
				return {};
			if (action.target.stage != Bunny::CommandListShaderStage::Compute ||
				action.target.IsRange() || action.target.IsDynamicSlot() ||
				action.bufferRegion || action.poolReference || action.sourceTarget ||
				action.preserveSrvOnNull ||
				Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::NoViewCache) ||
				action.resource.empty() || !_wcsicmp(action.resource.c_str(), L"null"))
				return {};
			auto ref = DX12ComputeResourceRef::Capture(action.resource);
			if (ref.name.empty())
				return {};
			const auto type = action.kind == Kind::SetUnorderedAccessView
				? D3D12_DESCRIPTOR_RANGE_TYPE_UAV
				: D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			const bool rawView = ref.rawView ||
				Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView);
			auto existing = std::find_if(desc->slots.begin(), desc->slots.end(),
				[type, slot = action.target.slot](const DX12DirectPreSkinSlotDesc &item) {
					return item.type == type && item.slot == slot;
				});
			if (existing != desc->slots.end()) {
				existing->resourceName = std::move(ref.name);
				existing->viewName = std::move(ref.view);
				existing->rawView = rawView;
			} else {
				desc->slots.push_back({type, action.target.slot, std::move(ref.name), std::move(ref.view), rawView});
			}
			continue;
		}
		if (action.kind == Kind::Dispatch) {
			if (sawDispatch || i + 1 != shaderBody.pre.size() ||
				action.argCount != 3 || !action.drawExpressions.empty())
				return {};
			for (size_t d = 0; d < 3; ++d) {
				if (action.args[d] == 0 || action.args[d] > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
					return {};
				desc->groups[d] = action.args[d];
			}
			sawDispatch = true;
			continue;
		}
		return {};
	}
	if (!sawDispatch || desc->slots.empty())
		return {};
	return desc;
}
}

std::shared_ptr<const DX12DispatchPrograms> DX12CompileDispatchPrograms(
	const Bunny::IniDocument &ini, const Bunny::ShaderOverrideMap &overrides,
	const Bunny::ShaderRegexMap &regexes, const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits, bool &computeRegexCommands, bool &usesResourceBindings,
	MigotoCommandVmUtils::GlobalVariables &declarations, const std::vector<std::wstring> &extraRoots)
{
	std::vector<std::wstring> roots;
	for (const auto &[hash, group] : overrides) {
		if (group.mergedSections.size() > 1) {
			for (const auto &sec : group.mergedSections)
				roots.push_back(sec);
		} else {
			roots.push_back(group.section);
		}
	}
	auto graphicRoots = roots;
	bool anyComputeRegex = false;
	for (const auto &[name, group] : regexes) {
		if (std::any_of(group.shaderModels.begin(), group.shaderModels.end(),
			[](const auto &model) { return model.starts_with("cs_"); })) {
			roots.push_back(group.section);
			anyComputeRegex = true;
		}
		if (std::ranges::any_of(group.shaderModels, [](const auto &model) { return !model.starts_with("cs_"); }))
			graphicRoots.push_back(group.section);
	}
	for (const auto &extra : extraRoots)
		if (!extra.empty())
			roots.push_back(extra);
	auto programs = std::make_shared<DX12DispatchPrograms>();
	programs->hasComputeRegexes = anyComputeRegex;
	programs->frameLimits = std::move(frameLimits);
	programs->proxyDestinations = Bunny::CollectCommandListProxyGraph(ini).destinations;
	programs->lists = CompileIndirectLists<decltype(programs->lists)>(ini, std::move(roots), declarations,
		MigotoCommandVmUtils::IniEvaluation::IndirectDispatch, SupportsDispatchAction);
	// Graphics regex roots must never enable dispatch or resource tracking.
	programs->graphics = CompileIndirectLists<decltype(programs->graphics)>(ini, std::move(graphicRoots), declarations,
		MigotoCommandVmUtils::IniEvaluation::IndirectDraw, [](const auto &action) {
			using Kind = Bunny::CommandListActionKind;
			return action.kind == Kind::VariableAssignment || action.kind == Kind::LocalVariableAssignment ||
				action.kind == Kind::ControlFlow || (action.kind == Kind::Run && !Bunny::IsCpuCustomShader(action.commandList));
		});
	// Merge duplicate ShaderOverride sections that share a hash into the primary
	// section's compiled pre/post command lists for both dispatch and indirect draws.
	for (const auto &[hash, group] : overrides) {
		if (group.mergedSections.size() <= 1)
			continue;
		const auto primaryKey = Bunny::IniDocumentText::ToLower(group.section);
		for (size_t i = 1; i < group.mergedSections.size(); ++i) {
			const auto siblingKey = Bunny::IniDocumentText::ToLower(group.mergedSections[i]);
			if (const auto sibIt = programs->lists.find(siblingKey); sibIt != programs->lists.end())
				MergeIndirectList(programs->lists[primaryKey], sibIt->second);
			if (const auto sibG = programs->graphics.find(siblingKey); sibG != programs->graphics.end())
				MergeIndirectList(programs->graphics[primaryKey], sibG->second);
		}
	}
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
		for (const auto *phase : {&body.pre, &body.post})
			for (const auto &action : *phase)
				properties |= Dx12CommandBindingProperties(action, nullptr, Vm::BindingScope::Dispatch);
	}
}

void DX12PublishDispatchProgramsLocked(std::shared_ptr<const DX12DispatchPrograms> programs)
{
	gHasComputeShaderRegexes.store(programs && programs->hasComputeRegexes, std::memory_order_release);
	activePrograms = std::move(programs);
}

std::shared_ptr<const DX12IndirectDrawPlan> DX12CompileIndirectDrawPlanLocked(
	const std::vector<const Bunny::ShaderOverrideConfig *> &configs,
	const DX12PsoShaderInfo *shaderInfo)
{
	if (!activePrograms || configs.empty())
		return {};
	// The graphics matcher already ordered and de-duplicated the live roots,
	// including per-stage replacement masking and DXIL patch selection.
	const auto &lists = activePrograms->graphics;
	std::shared_ptr<DX12IndirectDrawPlan> plan;
	for (const auto *config : configs) {
		const auto found = lists.find(Bunny::IniDocumentText::ToLower(config->section));
		if (found == lists.end() || !found->second.indirectScalar)
			return {};
		if (found->second.pre.empty() && found->second.post.empty())
			continue;
		if (!plan) {
			plan = std::make_shared<DX12IndirectDrawPlan>();
			plan->programs = activePrograms;
			plan->generation = gReloadGeneration;
		}
		uint8_t stageMask = config->explicitStageMask;
		if (!stageMask && shaderInfo && config->hash) {
			shaderInfo->VisitGraphicsStages([&](migoto::GraphicsShaderStage stage, const char *, UINT64 hash, const std::string &) {
				if (hash == config->hash)
					stageMask |= static_cast<uint8_t>(1u << static_cast<unsigned>(stage));
			});
		}
		plan->roots.push_back({ &found->second, stageMask });
	}
	return plan;
}

bool DX12DispatchRegexHasCommandsLocked(const std::wstring &section)
{
	return activePrograms && FindRoot(*activePrograms, section);
}

std::shared_ptr<const DX12DispatchCommandPlan> DX12ModCompileDispatchCommands(
	ID3D12PipelineState *pipeline, const DX12PsoShaderInfo &shader, bool &unconditionalSkip)
{
	const bool hasOverrides =
		std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasShaderOverrides)).load(std::memory_order_acquire) != 0;
	const bool hasRegexes =
		std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasShaderRegexes)).load(std::memory_order_acquire) != 0;
	const bool hasAutoCheckFast =
		DX12HotPathState::autoCheckComputeActive.load(std::memory_order_relaxed);
	if (!hasOverrides && !hasRegexes && !hasAutoCheckFast) {
		unconditionalSkip = false;
		return {};
	}
	const bool hasComputeRegexes = hasRegexes && gHasComputeShaderRegexes.load(std::memory_order_acquire);
	if (!hasComputeRegexes && !hasAutoCheckFast) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const bool noComputeRegexesLocked =
			!DX12HotPathState::autoCheckComputeActive.load(std::memory_order_acquire) &&
			(gShaderRegexes.empty() ||
			 (activePrograms && !activePrograms->hasComputeRegexes));
		if (noComputeRegexesLocked) {
			const auto direct = gShaderOverrides.find(shader.cs);
			unconditionalSkip = direct != gShaderOverrides.end() && direct->second.handlingSkip;
			if (direct == gShaderOverrides.end() || !activePrograms) {
				ReleaseSRWLockShared(&gModLock);
				return {};
			}
			DX12DispatchCommandPlan plan{activePrograms, gReloadGeneration};
			plan.direct = FindRoot(*plan.programs, direct->second.section,
				&plan.directIndirectScalar, &plan.directIndirectValid);
			if (plan.direct && unconditionalSkip) {
				const auto &body = plan.programs->lists.at(*plan.direct);
				if (body.pre.size() == 1 && body.pre.front().kind == Bunny::CommandListActionKind::HandlingSkip && body.post.empty())
					plan.direct = nullptr;
			}
			if (plan.direct)
				plan.textureRules = SnapshotCommandExecutionRuntimeShared();
			ReleaseSRWLockShared(&gModLock);
			if (!plan.direct)
				return {};
			return std::make_shared<const DX12DispatchCommandPlan>(std::move(plan));
		}
		ReleaseSRWLockShared(&gModLock);
	}
	DX12AcquireShaderOverrideMatchLock(pipeline);
	DX12DispatchCommandPlan plan{activePrograms, gReloadGeneration};
	const auto direct = gShaderOverrides.find(shader.cs);
	unconditionalSkip = direct != gShaderOverrides.end() && direct->second.handlingSkip;
	if (plan.programs) {
		const auto patch = DX12ShaderRegexPatchLocked(shader.cs);
		if (patch && patch->source == DX12ShaderFixSource::DxilRegex)
			plan.dxilPatchRegex.emplace();
		if (direct != gShaderOverrides.end())
			plan.direct = FindRoot(*plan.programs, direct->second.section, &plan.directIndirectScalar, &plan.directIndirectValid);
		for (const auto &[name, group] : gShaderRegexes) {
			bool scalar, valid;
			const auto *root = FindRoot(*plan.programs, group.section, &scalar, &valid);
			if (!root && scalar && valid)
				continue;
			if (DX12ShaderRegexMatchedLocked(group, shader.cs, shader.csModel))
				plan.regex.Link(root, scalar, valid);
			if (plan.dxilPatchRegex && DX12ShaderRegexMatchedLocked(group, shader.cs, shader.csModel, true))
				plan.dxilPatchRegex->Link(root, scalar, valid);
		}
	}
	// Preserve the original constant-time skip path when it is the sole command.
	const bool hasRegex = !plan.regex.roots.empty() || (plan.dxilPatchRegex && !plan.dxilPatchRegex->roots.empty());
	if (plan.direct && !hasRegex && unconditionalSkip) {
		const auto &body = plan.programs->lists.at(*plan.direct);
		if (body.pre.size() == 1 && body.pre.front().kind == Bunny::CommandListActionKind::HandlingSkip && body.post.empty())
			plan.direct = nullptr;
	}
	// Pin the rules from the same publication as the command lists through both phases.
	const bool hasAutoCheck = DX12HotPathState::autoCheckComputeActive.load(std::memory_order_relaxed);
	if (plan.direct || hasRegex || hasAutoCheck)
		plan.textureRules = SnapshotCommandExecutionRuntimeShared();
	ReleaseSRWLockExclusive(&gModLock);
	if (!plan.direct && !hasRegex && !hasAutoCheck)
		return {};
	return std::make_shared<const DX12DispatchCommandPlan>(std::move(plan));
}

// Constants publishes the new variable store before the command tables change.
// Check both identities at each phase boundary, never across the native call.
bool DX12CommandPhaseCurrent(UINT64 generation)
{
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	return generation == MigotoCommandVmUtils::VariableStore::poolGenerationAtomic.load(std::memory_order_acquire);
}

namespace {

struct CachedCustomShaderTarget
{
	UINT64 generation = 0;
	const DX12DispatchPrograms *programs = nullptr;
	const Bunny::CommandListAction *action = nullptr;
	const Bunny::DX12CustomShaderElementSpec *spec = nullptr;
	Bunny::CommandFrameLimit *limit = nullptr;
};

struct NamedDispatchLookupCacheEntry
{
	UINT64 generation = 0;
	std::weak_ptr<const DX12DispatchPrograms> programs;
	std::wstring commandListName;
	const std::wstring *root = nullptr;
	std::shared_ptr<const DX12DirectPreSkinCommandDesc> directDesc;
};

} // namespace

static void RunIndirectScalarCommands(UINT64 generation, ID3D12GraphicsCommandList *list, std::optional<DrawDispatchNumbers> numbers,
	DrawCall type, UINT64 argumentOffset, const std::function<void()> &issueGame, const auto &runPhase)
{
	std::unordered_map<const DX12IndirectList *, Bunny::CommandListExecution> frames;
	const auto frameFor = [&](const DX12IndirectList &body) -> Bunny::CommandListExecution & {
		auto [it, inserted] = frames.try_emplace(&body);
		if (inserted) {
			auto &vm = it->second.vm;
			vm.PushLocalScope();
			vm.call.type = type;
			vm.call.IndirectOffset = argumentOffset;
			vm.callNumbers = numbers;
			if (list) {
				vm.resourceContext = &list;
				vm.shaderFilter = [](const void *ctx, size_t stage) {
					return DX12ReadBoundShaderFilter(*static_cast<ID3D12GraphicsCommandList *const *>(ctx), stage);
				};
				vm.shaderReflection = [](const void *ctx, MigotoCommandVmUtils::SrvStage stage, migoto::ShaderReflectionProperty property, int slot) {
					return DX12ReadBoundShaderReflection(*static_cast<ID3D12GraphicsCommandList *const *>(ctx), stage, property, slot);
				};
				vm.rtDimension = [](const void *ctx, bool height) {
					return DX12ReadBoundRtDimension(*static_cast<ID3D12GraphicsCommandList *const *>(ctx), nullptr, false, height);
				};
				vm.scissor = [](const void *ctx, unsigned slot, ParamOverrideType edge) {
					return DX12CommandListExecutor::ReadGameScissor(*static_cast<ID3D12GraphicsCommandList *const *>(ctx), slot, edge);
				};
				vm.targetPoolIndex = DX12EvaluateTargetPoolIndex;
			}
		}
		return it->second;
	};
	const auto assign = [](auto &vm, const Bunny::CommandListAction &action) {
		if (action.kind == Bunny::CommandListActionKind::VariableAssignment)
			vm.Assign(action.key, action.value, action.iniNamespace);
		else if (action.kind == Bunny::CommandListActionKind::LocalVariableAssignment)
			vm.DeclareLocal(action.key, action.value, action.iniNamespace);
	};
	if (DX12CommandPhaseCurrent(generation))
		runPhase(false, frameFor, assign);
	issueGame();
	if ((type == DrawCall::DispatchIndirect || DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawPost)) &&
		DX12CommandPhaseCurrent(generation))
		runPhase(true, frameFor, assign);
}

void DX12RunIndirectDrawCommands(const DX12IndirectDrawPlan &plan, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, DrawCall type, UINT64 argumentOffset, const std::function<void()> &issueGame)
{
	const auto phase = [&](bool post, const auto &frameFor, const auto &assign) {
		uint8_t abortedStageMask = 0;
		for (const auto &root : plan.roots) {
			if (abortedStageMask != 0 && root.stageMask != 0 && (root.stageMask & ~abortedStageMask) == 0)
				continue;
			if (!Bunny::RunResolvedPhasedCommandList(plan.programs->graphics, *root.list, post, frameFor,
				[](const auto &) { return true; }, assign, 0, Bunny::RunNamedCpuChild{})) {
				if (root.stageMask != 0)
					abortedStageMask |= root.stageMask;
				else
					break;
			}
		}
	};
	RunIndirectScalarCommands(plan.generation, list, state.callNumbers, type, argumentOffset, issueGame, phase);
}

static void RunDispatchCommandsInternal(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	unsigned explicitStages, DrawCall callType, UINT64 argumentOffset, UINT x, UINT y, UINT z,
	DX12NativeDispatch issueCommand, const DX12GameDispatch &issueGame,
	const std::function<void()> *issueIndirectGame = nullptr);

void DX12RunIndirectDispatchCommands(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, UINT64 argumentOffset, const std::function<void()> &issueGame)
{
	const auto *regex = plan.LinkedRegex(state.boundExplicitStages);
	const bool hasAutoCheck = plan.textureRules && !plan.textureRules->autoCheckComputeSlots.empty();
	if (!plan.direct && (!regex || regex->roots.empty()) && !hasAutoCheck) {
		issueGame();
		return;
	}
	if (!hasAutoCheck && plan.directIndirectScalar && (!regex || regex->indirectScalar)) {
		const auto phase = [&](bool post, const auto &frameFor, const auto &assign) {
			const auto run = [&](const std::wstring *root) {
				return Bunny::RunPhasedCommandList(plan.programs->lists, *root, post, frameFor,
					[](const auto &) { return true; }, assign, 0, Bunny::RunNamedCpuChild{});
			};
			if (plan.direct && !run(plan.direct))
				return;
			if (regex)
				for (const auto *root : regex->roots)
					if (!run(root))
						break;
		};
		RunIndirectScalarCommands(plan.generation, list, state.callNumbers, DrawCall::DispatchIndirect, argumentOffset, issueGame, phase);
		return;
	}
	if (!plan.directIndirectValid || (regex && !regex->indirectValid) || !list) {
		issueGame();
		return;
	}
	const auto directDispatch = [](ID3D12GraphicsCommandList *cmd, UINT gx, UINT gy, UINT gz) {
		cmd->Dispatch(gx, gy, gz);
	};
	const DX12GameDispatch forwardIndirect = [&](const DX12BoundDispatch *) {
		issueGame();
	};
	RunDispatchCommandsInternal(plan, list, state.boundExplicitStages, DrawCall::DispatchIndirect,
		argumentOffset, 0, 0, 0, directDispatch, forwardIndirect, &issueGame);
}

void DX12RunDispatchCommands(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	unsigned explicitStages, UINT x, UINT y, UINT z, DX12NativeDispatch issueCommand, const DX12GameDispatch &issueGame)
{
	RunDispatchCommandsInternal(plan, list, explicitStages, DrawCall::Dispatch, 0, x, y, z, issueCommand, issueGame, nullptr);
}

static void RunDispatchCommandsInternal(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	unsigned explicitStages, DrawCall callType, UINT64 argumentOffset, UINT x, UINT y, UINT z,
	DX12NativeDispatch issueCommand, const DX12GameDispatch &issueGame,
	const std::function<void()> *issueIndirectGame)
{
	const auto *regex = plan.LinkedRegex(explicitStages);
	const bool hasAutoCheck = plan.textureRules && !plan.textureRules->autoCheckComputeSlots.empty();
	if ((!plan.direct && (!regex || regex->roots.empty()) && !hasAutoCheck) || !DX12CommandPhaseCurrent(plan.generation)) {
		issueGame(nullptr);
		return;
	}
	DispatchStateLease stateLease(list, plan);
	auto &recording = stateLease.state->recording;
	bool preSkinFailed = false;
	auto &shader = recording.shader;
	bool computeSucceeded = false;
	auto &frames = stateLease.state->frames;
	const auto frameFor = [&](const Bunny::PhasedCommandList &body) -> Bunny::CommandListExecution & {
		auto [it, inserted] = frames.try_emplace(&body);
		if (it->second.running)
			return it->second;
		auto &vm = it->second.vm;
		if (inserted) {
			vm.PushLocalScope();
			vm.call.type = callType;
			vm.call.IndirectOffset = argumentOffset;
			vm.callNumbers = DX12CommandListRuntime::GetCallNumbers(list);
			vm.call.ThreadGroupCountX = x;
			vm.call.ThreadGroupCountY = y;
			vm.call.ThreadGroupCountZ = z;
			vm.resourceContext = &recording;
			vm.drawContext = &recording;
			vm.rtDimension = [](const void *ctx, bool height) {
				return DX12ReadBoundRtDimension(static_cast<const DispatchRecording *>(ctx)->list, nullptr, false, height);
			};
			vm.textureFilter = [](void *ctx, MigotoCommandVmUtils::SrvStage stage, unsigned slot, bool candidateOnly) {
				return static_cast<DispatchRecording *>(ctx)->TextureFilter(stage, slot, candidateOnly);
			};
			vm.targetTextureFilter = [](void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly) {
				const auto &rec = *static_cast<const DispatchRecording *>(ctx);
				const DrawCallParameters call{DrawCall::Dispatch};
				return DX12EvaluateTargetTextureFilter(rec.Device(), rec.list, rec.CurrentSession(), &rec.callerResources,
					targetName, iniNamespace, call, candidateOnly);
			};
			vm.targetPoolIndex = DX12EvaluateTargetPoolIndex;
			vm.shaderFilter = [](const void *ctx, size_t stage) {
				return DX12ReadBoundShaderFilter(static_cast<const DispatchRecording *>(ctx)->list, stage);
			};
			vm.shaderReflection = [](const void *ctx, MigotoCommandVmUtils::SrvStage stage, migoto::ShaderReflectionProperty property, int slot) {
				return DX12ReadBoundShaderReflection(static_cast<const DispatchRecording *>(ctx)->list, stage, property, slot);
			};
			vm.layoutElement = [](const void *ctx, unsigned vbSlot, std::wstring_view semantic, unsigned semanticIndex, bool isOffset) {
				return DX12ReadBoundInputLayoutElement(static_cast<const DispatchRecording *>(ctx)->list, nullptr, nullptr,
					vbSlot, semantic, semanticIndex, isOffset);
			};
			vm.targetIdentity = [](const void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace) {
				auto &rec = *const_cast<DispatchRecording *>(static_cast<const DispatchRecording *>(ctx));
				if (targetName.size() == 4 && MigotoIniCommandListUtils::EqualsI(std::wstring(targetName), L"this") &&
					DX12IndirectArgumentBufferScope::CurrentResource()) {
					const DrawCallParameters call{ DrawCall::DispatchIndirect };
					return rec.Executor(call).ReadTargetIdentity(targetName, iniNamespace);
				}
				return DX12EvaluateTargetIdentity(rec.Device(), rec.list, rec.CurrentSession(), &rec.callerResources, targetName, iniNamespace);
			};
			vm.regionHash = [](const void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace,
				const migoto::BufferHashQuery &query, const DrawCallParameters *call) {
				auto &rec = *const_cast<DispatchRecording *>(static_cast<const DispatchRecording *>(ctx));
				if (targetName.size() == 4 && MigotoIniCommandListUtils::EqualsI(std::wstring(targetName), L"this") &&
					DX12IndirectArgumentBufferScope::CurrentResource()) {
					const DrawCallParameters fallbackCall{ DrawCall::DispatchIndirect };
					return rec.Executor(call ? *call : fallbackCall).ReadRegionHash(targetName, iniNamespace, query, call);
				}
				return DX12EvaluateBufferRegionOrSpatialHash(rec.Device(), rec.list, rec.CurrentSession(), &rec.callerResources,
					targetName, iniNamespace, query, call);
			};
			vm.outputProperty = [](const void *ctx, std::wstring_view targetName, migoto::ResourceProperty property) {
				auto &rec = *const_cast<DispatchRecording *>(static_cast<const DispatchRecording *>(ctx));
				if (targetName.size() == 4 && MigotoIniCommandListUtils::EqualsI(std::wstring(targetName), L"this") &&
					DX12IndirectArgumentBufferScope::CurrentResource()) {
					const DrawCallParameters call{ DrawCall::DispatchIndirect };
					return rec.Executor(call).ReadOutputProperty(targetName, property);
				}
				return DX12EvaluateOutputProperty(rec.list, targetName, property);
			};
			vm.hammingDistance = [](const void *ctx, std::wstring_view targetName, std::wstring_view iniNamespace,
				std::wstring_view argName, const DrawCallParameters *) {
				auto &rec = *const_cast<DispatchRecording *>(static_cast<const DispatchRecording *>(ctx));
				if (targetName.size() == 4 && MigotoIniCommandListUtils::EqualsI(std::wstring(targetName), L"this") &&
					DX12IndirectArgumentBufferScope::CurrentResource()) {
					const DrawCallParameters call{ DrawCall::DispatchIndirect };
					return rec.Executor(call).ReadHammingDistance(targetName, iniNamespace, argName);
				}
				return DX12EvaluateHammingDistance(rec.Device(), rec.list, rec.CurrentSession(), &rec.callerResources,
					targetName, iniNamespace, argName);
			};
			vm.iaProperty = [](const void *ctx, std::optional<unsigned> vertexSlot, migoto::ResourceProperty property, const DrawCallParameters &call) {
				return static_cast<const DispatchRecording *>(ctx)->IaProperty(vertexSlot, property, call);
			};
			vm.scissor = [](const void *ctx, unsigned slot, ParamOverrideType edge) {
				return DX12CommandListExecutor::ReadGameScissor(static_cast<const DispatchRecording *>(ctx)->list, slot, edge);
			};
			vm.boundProperty = [](const void *ctx, MigotoCommandVmUtils::SrvStage stage, unsigned slot, migoto::ResourceProperty property, migoto::BoundView view) {
				return static_cast<const DispatchRecording *>(ctx)->BoundProperty(stage, slot, property, view);
			};
			vm.resourceDeclared = DX12NamedResourceDeclared;
			vm.resourceProperty = [](const void *ctx, const std::wstring &name, std::wstring_view ns, migoto::ResourceProperty property) {
				return static_cast<const DispatchRecording *>(ctx)->ResourceProperty(name, ns, property);
			};
		}
		vm.localIniParams = shader && !shader->parameters.empty() ? shader->parameters.data() : nullptr;
		vm.localIniParamSlots = vm.localIniParams ? static_cast<unsigned>(shader->parameters.size() / 4u) : 0;
		vm.computeDispatchSucceeded = computeSucceeded;
		return it->second;
	};
	auto &callerResources = recording.callerResources;
	bool skip = false;
	bool callerBindings = true;
	bool pendingUavWrites = false;
	bool inPostPhase = false;
	const auto apply = [&](auto &vm, const Bunny::CommandListAction &action) -> bool {
		using Kind = Bunny::CommandListActionKind;
		switch (action.kind) {
		case Kind::HandlingSkip:
			skip = true;
			break;
		case Kind::CheckTextureOverride: {
			auto &executor = recording.Executor(vm.call);
			recording.dummyReplacement.skip = false;
			const bool explicitBoth = action.phase != Bunny::CommandListActionPhase::Default;
			const bool completed = executor.RunCheckTextureOverrideAction(action, 1, inPostPhase, explicitBoth);
			if (!inPostPhase && recording.dummyReplacement.skip)
				skip = true;
			return completed;
		}
		case Kind::DrawOverlay: {
			DX12SuppressAutoOverlayForCurrentPresent();
			DX12ModIaReplacement::CustomElementRecord record;
			record.generation = plan.generation;
			record.drawOverlayHere = true;
			recording.dummyReplacement.AddCustomElementRecord(record);
			DX12ModQueuePresentCustomElements(list, &recording.dummyReplacement);
			break;
		}
		case Kind::SnapshotOriginalTextures:
			recording.Executor(vm.call).SnapshotOriginalTextures();
			break;
		case Kind::RestoreOriginalTextures:
			recording.Executor(vm.call).RestoreOriginalTextures();
			break;
		case Kind::MatchTextures:
			recording.Executor(vm.call).ApplyMatchTexturesAction(action);
			break;
		case Kind::UpscalingSwitchBb:
			DX12DeviceConfig::SwitchBbToReal();
			break;
		case Kind::SetConstantBuffer:
		case Kind::SetShaderResource:
		case Kind::SetUnorderedAccessView: {
			const auto type = DescriptorRangeTypeForTarget(action.target.kind);
			const bool rawView = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView);
			auto assignSlotRef = [&](uint32_t slotIndex, std::optional<DX12ComputeResourceRef> reference) {
				if (!reference)
					return;
				const auto slot = std::make_pair(type, slotIndex);
				if (!plan.programs->shaders.empty())
					recording.ComputeResources().insert_or_assign(slot, *reference);
				if (!shader)
					callerResources.insert_or_assign(slot, std::move(*reference));
			};
			auto applySingleSlot = [&](uint32_t slotIndex) {
				assignSlotRef(slotIndex, recording.CaptureSlot(type, action, vm));
			};
			if (action.target.IsRange()) {
				uint32_t first = 0, count = 0;
				if (DX12ResolveSlotRange(vm, action.target, action.iniNamespace, &first, &count)) {
					if (action.poolReference && !action.poolReference->source.rangeEnd.empty()) {
						std::vector<std::wstring> srcNames;
						if (DX12ResolveGeneralPoolRangeNames(action.poolReference->source, action.iniNamespace,
								vm, plan.generation, false, srcNames) && srcNames.size() == count) {
							for (uint32_t i = 0; i < count; ++i) {
								auto ref = DX12ComputeResourceRef::CaptureSlot(type, srcNames[i],
									type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? recording.Device() : nullptr,
									list, recording.CurrentSession(), action.preserveSrvOnNull);
								if (ref)
									ref->rawView = rawView;
								assignSlotRef(first + i, std::move(ref));
							}
						}
					} else if (action.sourceTarget && action.sourceTarget->IsRange()) {
						uint32_t srcFirst = 0, srcCount = 0;
						if (DX12ResolveSlotRange(vm, *action.sourceTarget, action.iniNamespace, &srcFirst, &srcCount) &&
							srcCount == count) {
							std::vector<std::optional<DX12ComputeResourceRef>> refs(count);
							for (uint32_t i = 0; i < count; ++i) {
								Bunny::CommandListTarget s = *action.sourceTarget;
								s.slot = srcFirst + i;
								s.rangeStartExpression.clear();
								s.rangeEndExpression.clear();
								refs[i] = recording.CaptureSourceSlotTarget(type, s, rawView, vm);
							}
							for (uint32_t i = 0; i < count; ++i)
								assignSlotRef(first + i, std::move(refs[i]));
						}
					} else {
						for (uint32_t i = 0; i < count; ++i)
							applySingleSlot(first + i);
					}
				}
			} else if (action.target.IsDynamicSlot()) {
				uint32_t dynSlot = 0;
				if (DX12ResolveDynamicSlot(vm, action.target, action.iniNamespace, &dynSlot))
					applySingleSlot(dynSlot);
			} else {
				applySingleSlot(action.target.slot);
			}
			break;
		}
		case Kind::DumpResource:
			if (DX12FrameAnalysisState::IsCapturing()) {
				auto &executor = recording.Executor(vm.call);
				Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
				DX12ThisTargetInfo thisInfo{};
				std::wstring alias;
				const bool hasThis = action.dump && action.dump->slotTarget.kind == Bunny::CommandListTargetKind::This &&
					executor.ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
				DX12DumpNamedResource(executor.mDevice, list, executor.mComputeSession.get(), plan.generation, action, &vm,
					hasThis ? &thisInfo : nullptr);
			}
			break;
		case Kind::StoreBufferFloat: {
			auto &executor = recording.Executor(vm.call);
			Microsoft::WRL::ComPtr<ID3D12Resource> retainedThis;
			DX12ThisTargetInfo thisInfo{};
			std::wstring alias;
			const bool hasThis = action.target.kind == Bunny::CommandListTargetKind::This &&
				executor.ResolveCurrentThisInfo(retainedThis, thisInfo, alias);
			DX12StoreBufferFloat(executor.mDevice, list, executor.mComputeSession.get(), plan.generation, vm, action,
				hasThis ? &thisInfo : nullptr, shader ? &executor.mComputeResources : &callerResources);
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
				if (!DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews) &&
					DX12HasActivePreSkinReplacement())
					DX12ModRestorePreSkinningUavReplacement(list);
				bool issued = false;
				if (shader->bindingsValid) {
					if (action.kind == Kind::DispatchIndirect)
						issued = recording.Executor(vm.call).DispatchCustomShaderAction(shader->spec, action, vm, plan.generation);
					else
						issued = recording.DispatchCustomShader(shader->spec, groups, vm.localIniParams, plan.generation);
				}
				shader->issued |= issued;
				shader->complete &= issued;
				break;
			}
			if (plan.preSkin || !callerBindings)
				break;
			if (action.kind == Kind::DispatchIndirect) {
				std::array<uint32_t, 5> indirectArgs{};
				if (action.argCount != 1 || !ResolveDx12CommandArguments(vm, action, indirectArgs))
					break;
				auto &executor = recording.Executor(vm.call);
				if (!executor.mComputeSession)
					executor.mComputeSession = std::make_unique<DX12CustomComputeSession>();
				std::wstring resolvedNamed = action.resource;
				DX12ComputeBufferSnapshot slotSnap;
				const DX12ComputeBufferSnapshot *explicitSnap = nullptr;
				if (action.poolReference) {
					if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
							vm, plan.generation, false, false, resolvedNamed))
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
					if (!DX12ResolveIndirectSourceSlot(recording.Device(), list, executor.mComputeSession.get(),
							&callerResources, srcTarget, nullptr, slotSnap))
						break;
					explicitSnap = &slotSnap;
				}
				DX12ModRestorePreSkinningUavReplacement(list);
				DX12ModFlushDrawSrvReplacement(list);
				OrderCallerUavs(list);
				if (DX12ExecuteCallerDispatchIndirect(recording.Device(), list, *executor.mComputeSession,
						callerResources.empty() ? nullptr : &callerResources, plan.generation,
						resolvedNamed, explicitSnap, indirectArgs[0])) {
					pendingUavWrites = true;
					if (DX12HotPathState::NeedsPreSkinProbe(DX12HotPathState::HookWorkFlags))
						DX12CommandListRuntime::BumpIaContentEpoch(list);
				}
				break;
			}
			if (action.kind == Kind::DrawFromCaller && issueIndirectGame && *issueIndirectGame) {
				{
					DX12InternalReplayScope replay;
					DX12ModRestorePreSkinningUavReplacement(list);
					DX12ModFlushDrawSrvReplacement(list);
					OrderCallerUavs(list);
				}
				if (callerResources.empty()) {
					(*issueIndirectGame)();
				} else {
					DX12InternalReplayScope replay;
					if (!recording.DispatchIndirect(callerResources, plan.generation, *issueIndirectGame))
						(*issueIndirectGame)();
				}
				pendingUavWrites = true;
				if (DX12HotPathState::NeedsPreSkinProbe(DX12HotPathState::HookWorkFlags))
					DX12CommandListRuntime::BumpIaContentEpoch(list);
				break;
			}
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
		return true;
	};
	const auto runChild = [&](const Bunny::CommandListAction &action, bool post, const auto &run,
		MigotoCommandVmUtils::State &caller) {
		bool completed = true;
		if (Bunny::IsCpuCustomShader(action.commandList)) {
			computeSucceeded = false;
			static constexpr size_t kCustomShaderTargetCacheSlots = 128;
			static thread_local std::array<CachedCustomShaderTarget, kCustomShaderTargetCacheSlots> targetCache{};
			const auto actionPtr = reinterpret_cast<uintptr_t>(&action);
			auto &cached = targetCache[((actionPtr >> 4) ^ (actionPtr >> 13)) & (kCustomShaderTargetCacheSlots - 1)];
			if (cached.generation != plan.generation || cached.programs != plan.programs.get() || cached.action != &action) {
				const auto name = Bunny::IniDocumentText::ToLower(action.commandList);
				const auto specIt = plan.programs->shaders.find(name);
				cached.generation = plan.generation;
				cached.programs = plan.programs.get();
				cached.action = &action;
				cached.spec = specIt != plan.programs->shaders.end() ? &specIt->second : nullptr;
				cached.limit = cached.spec ? Bunny::FindCommandFrameLimit(plan.programs->frameLimits.get(), name) : nullptr;
			}
			if (cached.spec && (!cached.limit || cached.limit->Enter())) {
				auto savedComputeResources = recording.SaveComputeResources();
				DispatchShaderCall child{*cached.spec};
				if (child.spec.localComputeIniParams)
					child.parameters.resize(size_t(Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count()) * 4u);
				const auto parent = std::exchange(shader, &child);
				completed = run(false) && run(true);
				shader = parent;
				recording.RestoreComputeResources(std::move(savedComputeResources));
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
	const auto phase = [&](bool post) -> bool {
		inPostPhase = post;
		const auto run = [&](const std::wstring &root) {
			return Bunny::RunPhasedCommandList(plan.programs->lists, root, post, frameFor,
				[](const auto &) { return true; }, apply, 0, runChild, applyPrepared);
		};
		if (plan.direct && !run(*plan.direct)) {
			preSkinFailed = true;
			return false;
		}
		if (regex)
			for (const auto *root : regex->roots)
				if (!run(*root))
					return false;
		return true;
	};
	phase(false);
	if (!skip && hasAutoCheck) {
		DrawCallParameters autoCall{callType};
		autoCall.IndirectOffset = argumentOffset;
		autoCall.ThreadGroupCountX = x;
		autoCall.ThreadGroupCountY = y;
		autoCall.ThreadGroupCountZ = z;
		auto &executor = recording.Executor(autoCall);
		recording.dummyReplacement.skip = false;
		executor.RunAutoCheckTextureSlots(true);
		if (recording.dummyReplacement.skip)
			skip = true;
		if (!shader && !executor.mComputeResources.empty()) {
			for (const auto &[slotKey, ref] : executor.mComputeResources)
				callerResources.insert_or_assign(slotKey, ref);
		}
	}
	if (DX12FrameAnalysisState::IsCapturing() &&
		(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt)) {
		DX12FrameAnalysisClearBoundTargets(list, DX12CommandListRuntime::GetStatePtrFast(list), true);
	}
	if (!skip) {
		if (pendingUavWrites) {
			OrderCallerUavs(list);
			pendingUavWrites = false;
		}
		if (callerResources.empty() || !callerBindings) {
			issueGame(nullptr);
		} else if (issueIndirectGame && *issueIndirectGame) {
			if (!recording.DispatchIndirect(callerResources, plan.generation, *issueIndirectGame))
				(*issueIndirectGame)();
		} else {
			const DX12BoundDispatch bound = [&](UINT gx, UINT gy, UINT gz) {
				if (!recording.Dispatch(callerResources, plan.generation, {gx, gy, gz}, issueCommand, false))
					issueCommand(list, gx, gy, gz);
			};
			issueGame(&bound);
		}
	}
	if (DX12CommandPhaseCurrent(plan.generation)) {
		const bool postCompleted = phase(true);
		if (postCompleted && !recording.dummyReplacement.queuedPostTextureOverrides.empty()) {
			DrawCallParameters postCall{callType};
			postCall.IndirectOffset = argumentOffset;
			postCall.ThreadGroupCountX = x;
			postCall.ThreadGroupCountY = y;
			postCall.ThreadGroupCountZ = z;
			auto &executor = recording.Executor(postCall);
			const auto queued = std::move(recording.dummyReplacement.queuedPostTextureOverrides);
			for (const auto &item : queued)
				executor.RunQueuedPostTextureOverride(item);
		}
	}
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

	static constexpr size_t kNamedDispatchCacheSlots = 64;
	static thread_local std::array<NamedDispatchLookupCacheEntry, kNamedDispatchCacheSlots> lookupCache{};
	const size_t slot = std::hash<std::wstring_view>{}(commandListName) & (kNamedDispatchCacheSlots - 1);
	auto &cached = lookupCache[slot];

	std::shared_ptr<const DX12DispatchPrograms> programs;
	const std::wstring *root = nullptr;
	std::shared_ptr<const DX12DirectPreSkinCommandDesc> directDesc;
	if (cached.generation == generation && cached.commandListName == commandListName) {
		if (auto locked = cached.programs.lock()) {
			programs = std::move(locked);
			root = cached.root;
			directDesc = cached.directDesc;
		}
	}
	if (!programs) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		programs = generation == gReloadGeneration ? activePrograms : nullptr;
		ReleaseSRWLockShared(&gModLock);
		if (!programs)
			return false;
		root = FindRoot(*programs, commandListName);
		directDesc = root ? TryBuildDirectPreSkinCommandDesc(*programs, *root) : nullptr;
		cached.generation = generation;
		cached.programs = programs;
		cached.commandListName = commandListName;
		cached.root = root;
		cached.directDesc = directDesc;
	}
	if (!root)
		return false;
	if (directDesc && DX12CommandPhaseCurrent(generation)) {
		ID3D12Device *directDevice = invocation.directOutputDevice;
		if (!directDevice) {
			if (const auto *st = DX12CommandListRuntime::GetStatePtrFast(commandList); st && st->device)
				directDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(st->device));
		}
		if (directDevice &&
			DX12TryRunDirectPreSkinCompute(directDevice, commandList, *directDesc, generation, invocation)) {
			return invocation.output.resource && generation == DX12ModGetReloadGenerationFast();
		}
	}
	DX12DispatchCommandPlan plan{std::move(programs), generation};
	plan.direct = root;
	plan.preSkin = &invocation;
	const auto noopDispatch = [](ID3D12GraphicsCommandList *, UINT, UINT, UINT) {};
	const auto noopIssue = [](const DX12BoundDispatch *) {};
	DX12RunDispatchCommands(plan, commandList, 0, groups[0], groups[1], groups[2], noopDispatch, noopIssue);
	return invocation.output.resource && generation == DX12ModGetReloadGenerationFast();
}

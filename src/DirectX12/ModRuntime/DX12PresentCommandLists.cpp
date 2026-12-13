#include "DX12ModRuntimeInternal.h"

class DX12PresentInputs;

struct DX12PresentProgram {
	Bunny::CpuCommandLists lists;
	DX12CustomShaderElementMap elements;
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits;
	DX12PresentInputs *inputs = nullptr;
	bool firstSample = true;
};

// List-local variables survive pre/post, while the inputs belong to one swap
// chain call. Every nested VM refers to the program throughout its lifetime.
class DX12PresentInputs {
public:
	DX12PresentInputs(DX12PresentProgram &program, const DX12PresentCall &bindings, IDXGISwapChain *chain)
		: program(program), bindings(bindings), chain(chain) { program.inputs = this; }
	~DX12PresentInputs() { program.inputs = nullptr; }

	ID3D12Device *Device()
	{
		if (!device && chain)
			chain->GetDevice(IID_PPV_ARGS(&device));
		return device.Get();
	}

	static float IaProperty(const void *context, std::optional<unsigned> vertexSlot, migoto::ResourceProperty property,
		const DrawCallParameters &call)
	{
		auto *inputs = static_cast<const DX12PresentProgram *>(context)->inputs;
		if (!inputs)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		const auto &bindings = inputs->bindings;
		const std::wstring *name = &bindings.indexResource;
		if (vertexSlot) {
			const auto it = std::ranges::find(bindings.vertexBuffers, *vertexSlot,
				&std::pair<UINT, std::wstring>::first);
			if (it == bindings.vertexBuffers.end())
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			name = &it->second;
		}
		return name->empty() ? ResourcePropertyResult::RESOURCE_NOT_FOUND :
			DX12PresentIaProperty(inputs->Device(), *name, vertexSlot.has_value(), property, call);
	}

private:
	DX12PresentProgram &program;
	const DX12PresentCall &bindings;
	IDXGISwapChain *chain;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
};

namespace {
// The load and frame callbacks serialize access to the VM and its list-local variables.
std::shared_ptr<DX12PresentProgram> presentProgram;
std::atomic<bool> hasPresentProgram = false;
std::atomic<bool> hasDrawTriggeredPresentPresets = false;

bool StandaloneElement(const Bunny::DX12CustomShaderElementSpec &spec)
{
	if (spec.callerGraphics || !spec.hasStage[0] || !spec.hasStage[4])
		return false;
	for (unsigned stage : {1u, 2u, 3u, 5u})
		if (spec.hasStage[stage] && _wcsicmp(spec.stageFiles[stage].c_str(), L"null"))
			return false;
	return _wcsicmp(spec.stageFiles[0].c_str(), L"null") && _wcsicmp(spec.stageFiles[4].c_str(), L"null");
}

bool NeedsGameInputLayout(const Bunny::DX12CustomShaderElementSpec &spec)
{
	const auto path = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(spec.stageFiles[0], spec.sourceDir, L"");
	const auto shader = Bunny::DX12CustomShaderCompile::CompileStage(path, 0, nullptr);
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if (!shader || FAILED(Bunny::DX12CustomShaderCompile::Reflect(shader.data, shader.size, &reflection)) ||
		FAILED(reflection->GetDesc(&desc)))
		return true;
	for (UINT i = 0; i < desc.InputParameters; ++i) {
		D3D12_SIGNATURE_PARAMETER_DESC input{};
		if (FAILED(reflection->GetInputParameterDesc(i, &input)) ||
			(input.SystemValueType != D3D_NAME_VERTEX_ID && input.SystemValueType != D3D_NAME_INSTANCE_ID))
			return true;
	}
	return false;
}

bool IsPresentDraw(Bunny::CommandListActionKind kind)
{
	using Kind = Bunny::CommandListActionKind;
	return kind == Kind::Draw || kind == Kind::DrawAuto || kind == Kind::DrawIndexed || kind == Kind::DrawIndexedAuto ||
		Bunny::IsIndirectGraphicsDraw(kind);
}

std::optional<DX12GraphicsTextureSource> ParsePresentPixelTextureSlotReference(
	const Bunny::CommandListAction &action, int iniParamsRegister)
{
	const auto source = DX12GraphicsTextureSource::Parse(action.value);
	if (!source || !source->resource.empty() ||
		source->operation != DX12GraphicsTextureSource::Operation::Reference ||
		source->target.kind != Bunny::CommandListTargetKind::ShaderResource ||
		source->target.stage != Bunny::CommandListShaderStage::Pixel ||
		source->target.slot >= Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount ||
		source->target.slot == static_cast<UINT>(iniParamsRegister))
		return std::nullopt;
	return source;
}

bool CanRunAtPresent(const Bunny::CommandListAction &action, bool element, int iniParamsRegister)
{
	using Kind = Bunny::CommandListActionKind;
	switch (action.kind) {
	case Kind::SignalPreset:
	case Kind::ControlFlow:
	case Kind::HandlingAbort:
	case Kind::AnalyseOptions:
	case Kind::ResetPerFrameLimit:
	case Kind::VariableAssignment:
	case Kind::LocalVariableAssignment:
	case Kind::SetShaderConstant:
	case Kind::SetCommandListProxy:
	case Kind::DrawOverlay:
		return true;
	case Kind::Run:
		return !action.batchDraws;
	case Kind::ResourceAssignment:
		return (action.poolReference && !action.sourceTarget) || action.preparedResourceReference ||
			ParsePresentPixelTextureSlotReference(action, iniParamsRegister).has_value();
	case Kind::SetVertexBuffer:
		return !action.target.HasDynamicTarget() && !action.sourceTarget && !action.poolReference &&
			action.target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT && DX12IsNamedGraphicsBinding(action);
	case Kind::SetIndexBuffer:
		return !action.sourceTarget && !action.poolReference && DX12IsNamedGraphicsBinding(action);
	case Kind::SetShaderResource:
		return !action.target.HasDynamicTarget() && !action.sourceTarget && !action.poolReference &&
			action.target.stage == Bunny::CommandListShaderStage::Pixel &&
			action.target.slot < Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount &&
			action.target.slot != static_cast<UINT>(iniParamsRegister) &&
			DX12IsNamedGraphicsBinding(action);
	case Kind::SetShader:
		return element;
	case Kind::SetRenderTarget:
	case Kind::SetDepthStencil:
	case Kind::SetRenderState:
		if (action.key == L"od" || (action.key.size() == 2 && action.key.front() == L'o' && iswdigit(action.key[1]))) {
			const auto value = Bunny::IniDocumentText::ToLower(action.value);
			return element && action.key == L"o0" && (value == L"bb" || value == L"set_viewport bb");
		}
		return element;
	case Kind::DrawInstancedIndirect:
	case Kind::DrawIndexedInstancedIndirect:
	case Kind::Draw:
	case Kind::DrawAuto:
	case Kind::DrawIndexed:
	case Kind::DrawIndexedAuto:
		return element;
	default:
		return false;
	}
}

std::wstring ResolvePresentBinding(const std::wstring &resource)
{
	auto name = gResourceAliases.Resolve(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(resource));
	if (!_wcsicmp(name.c_str(), L"null"))
		name.clear();
	return name;
}

template<typename T>
void BindPresentSlot(std::vector<std::pair<UINT, T>> &slots, UINT slot, T value)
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
// Calculate which IA slots must already be owned when a phase starts. Slot
// writes persist through calls and explicit null bindings. An abort exits the
// whole phase; native Present still starts post after an aborted pre.
using IaSlots = std::optional<UINT64>;

void IntersectExits(IaSlots &allPaths, IaSlots path)
{
	if (path)
		allPaths = allPaths ? *allPaths & *path : *path;
}

struct PresentIaFlow {
	UINT64 readsBeforeWrite = 0;
	IaSlots normal = 0, aborted;

	void Append(const PresentIaFlow &next)
	{
		if (!normal)
			return;
		readsBeforeWrite |= next.readsBeforeWrite & ~*normal;
		if (next.aborted)
			IntersectExits(aborted, *normal | *next.aborted);
		normal = next.normal ? IaSlots(*normal | *next.normal) : std::nullopt;
	}

	void Merge(const PresentIaFlow &other)
	{
		readsBeforeWrite |= other.readsBeforeWrite;
		IntersectExits(normal, other.normal);
		IntersectExits(aborted, other.aborted);
	}
};

struct PresentIaBranch {
	PresentIaFlow prefix;
	PresentIaFlow alternatives{0, std::nullopt, std::nullopt};
	bool hasElse = false;
};

class PresentIaAnalysis {
public:
	using Reads = std::unordered_map<const Bunny::CommandListAction *, UINT64>;

	static Reads CollectReads(const Bunny::CpuCommandLists &lists)
	{
		Reads reads;
		for (const auto &[name, list] : lists) {
			for (const auto *phase : {&list.pre, &list.post}) {
				for (const auto &action : *phase) {
					UINT64 slots = 0;
					Dx12CommandBindingProperties(action, &slots);
					if (slots)
						reads.emplace(&action, slots);
				}
			}
		}
		return reads;
	}

	PresentIaAnalysis(const Bunny::CpuCommandLists &lists, const Bunny::CommandFrameLimits *limits, const Reads &reads,
		const std::unordered_set<std::wstring> &proxyDestinations)
		: lists(lists), limits(limits), reads(reads), proxyDestinations(proxyDestinations) {}

	bool IsSelfContained()
	{
		auto pre = Phase(L"present", false, 0);
		IntersectExits(pre.normal, pre.aborted);
		pre.Append(Phase(L"present", true, 0));
		return valid && !pre.readsBeforeWrite;
	}

private:
	const Bunny::CpuCommandLists &lists;
	const Bunny::CommandFrameLimits *limits;
	const Reads &reads;
	const std::unordered_set<std::wstring> &proxyDestinations;
	// A list can be reached from several parents. Analyze each phase at most
	// once per call depth. Recursive graphs retain the game recording path.
	std::unordered_map<const Bunny::CpuCommandList *, std::unordered_map<unsigned, PresentIaFlow>> cache;
	std::unordered_set<const Bunny::CpuCommandList *> active;
	bool valid = true;

	PresentIaFlow Phase(const std::wstring &name, bool post, unsigned depth)
	{
		using Kind = Bunny::CommandListActionKind;
		const auto &list = lists.at(name);
		const auto &actions = post ? list.post : list.pre;
		if (actions.empty() || !valid)
			return {};
		if (depth > Bunny::MaxCommandListDepth || active.contains(&list)) {
			valid = false;
			return {};
		}
		auto &phases = cache[&list];
		const unsigned key = 2 * depth + static_cast<unsigned>(post);
		if (const auto it = phases.find(key); it != phases.end())
			return it->second;
		active.insert(&list);
		std::vector<PresentIaBranch> branches;
		PresentIaFlow flow;
		for (const auto &action : actions) {
			const auto found = reads.find(&action);
			PresentIaFlow step;
			if (found != reads.end())
				step.readsBeforeWrite = found->second;
			if (action.kind == Kind::ControlFlow) {
				if (action.key.starts_with(L"if ")) {
					flow.Append(step);
					branches.push_back({flow});
					flow = {};
				} else if (!branches.empty()) {
					auto &branch = branches.back();
					branch.alternatives.Merge(flow);
					if (action.key == L"endif") {
						if (!branch.hasElse)
							branch.alternatives.Merge({});
						flow = branch.prefix;
						flow.Append(branch.alternatives);
						branches.pop_back();
					} else {
						branch.hasElse |= action.key == L"else";
						flow = step;
					}
				}
				continue;
			}
			if (action.kind == Kind::HandlingAbort) {
				step.normal.reset();
				step.aborted = 0;
			} else if (action.kind == Kind::SetIndexBuffer) {
				step.normal = DX12ActiveIaState::IndexPropertyBit;
			} else if (action.kind == Kind::SetVertexBuffer) {
				step.normal = UINT64{1} << action.target.slot;
			} else if (action.kind == Kind::Run && flow.normal) {
				const auto child = Bunny::IniDocumentText::ToLower(action.commandList);
				if (proxyDestinations.contains(child)) {
					valid = false;
					return {};
				}
				const bool shader = Bunny::IsCpuCustomShader(child);
				bool childPost = post;
				migoto::RunExplicitCommandListPhases(shader || action.key != L"run", childPost, [&] {
					if (step.normal)
						step.Append(Phase(child, childPost, depth + 1));
				});
				if (shader && Bunny::FindCommandFrameLimit(limits, child))
					step.Merge({}); // A shader over its quota executes neither phase.
			}
			flow.Append(step);
		}
		valid &= branches.empty();
		active.erase(&list);
		phases.emplace(key, flow);
		return flow;
	}
};

} // namespace

std::shared_ptr<DX12PresentProgram> BuildDx12PresentProgram(const Bunny::IniDocument &ini, const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits, int iniParamsRegister, bool &hasElementPresets, bool &readsGameIa)
{
	hasElementPresets = false;
	readsGameIa = false;
	auto lists = Bunny::CompileCpuCommandLists(ini, {L"Present"}, true);
	const auto root = lists.find(L"present");
	if (root == lists.end() || (root->second.pre.empty() && root->second.post.empty()))
		return {};
	const auto iaReads = PresentIaAnalysis::CollectReads(lists);
	readsGameIa = !iaReads.empty(); // Any early fallback can still reach explicit post calls.
	// The first game draw can arrive concurrently with Present. Choose the
	// sampling point from the reachable configuration, never a racy queue probe.
	hasElementPresets = std::ranges::any_of(elements, [&](const auto &item) {
		return item.second.deferredPresetBody && lists.contains(Bunny::IniDocumentText::ToLower(item.first));
	});
	auto program = std::make_shared<DX12PresentProgram>();
	for (const auto &[name, spec] : elements) {
		const auto key = Bunny::IniDocumentText::ToLower(name);
		if (lists.contains(key)) {
			if (!StandaloneElement(spec))
				return {};
			program->elements.emplace(key, spec);
		}
	}
	using Kind = Bunny::CommandListActionKind;
	bool hasVertexBindings = false;
	bool hasVertexBinding0 = false;
	bool hasAutoVertexDraw = false;
	bool hasIndexBinding = false;
	bool hasIndexedDraw = false;
	for (const auto &[name, body] : lists) {
		const bool element = program->elements.contains(name);
		bool draws = false;
		for (const auto *actions : {&body.pre, &body.post}) {
			for (const auto &action : *actions) {
				if (action.kind == Kind::Run &&
					!lists.contains(Bunny::IniDocumentText::ToLower(action.commandList)))
					return {};
				if (program->elements.empty() && (action.kind == Kind::SetShaderResource ||
					action.kind == Kind::SetIndexBuffer || action.kind == Kind::SetVertexBuffer))
					return {};
				if (!CanRunAtPresent(action, element, iniParamsRegister))
					return {};
				if (action.kind == Kind::SetVertexBuffer) {
					hasVertexBindings = true;
					hasVertexBinding0 |= action.target.slot == 0;
				}
				hasAutoVertexDraw |= action.kind == Kind::DrawAuto;
				hasIndexBinding |= action.kind == Kind::SetIndexBuffer;
				hasIndexedDraw |= action.kind == Kind::DrawIndexed ||
					action.kind == Kind::DrawIndexedAuto || action.kind == Kind::DrawIndexedInstancedIndirect;
				draws |= IsPresentDraw(action.kind);
			}
		}
		// Preserve the historical implicit quad path for elements with no explicit draw.
		if (element && !draws)
			return {};
	}
	// Counts derived from a game binding need the original recording context.
	if ((hasIndexedDraw && !hasIndexBinding) || (hasAutoVertexDraw && !hasVertexBinding0))
		return {};
	if (hasVertexBindings && std::any_of(program->elements.begin(), program->elements.end(),
		[](const auto &entry) { return NeedsGameInputLayout(entry.second); }))
		return {};
	if (!iaReads.empty()) {
		const auto proxyGraph = Bunny::CollectCommandListProxyGraph(ini);
		if (!PresentIaAnalysis(lists, frameLimits.get(), iaReads, proxyGraph.destinations).IsSelfContained())
			return {};
		for (auto &[name, list] : lists) {
			list.vm.resourceContext = program.get();
			list.vm.iaProperty = DX12PresentInputs::IaProperty;
		}
	}
	readsGameIa = false;
	for (auto &[name, list] : lists) {
		list.vm.resourceDeclared = DX12CpuResourceMatchFormatDeclared;
		list.vm.resourceProperty = DX12CpuResourceMatchFormat;
	}
	program->frameLimits = std::move(frameLimits);
	program->lists = std::move(lists);
	return program;
}

bool DX12ModHasDrawTriggeredPresentPresets()
{
	return hasDrawTriggeredPresentPresets.load(std::memory_order_acquire);
}

void PublishDx12PresentProgram(std::shared_ptr<DX12PresentProgram> program, bool hasElementPresets)
{
	hasDrawTriggeredPresentPresets.store(!program && hasElementPresets, std::memory_order_release);
	presentProgram = std::move(program);
	hasPresentProgram.store(bool(presentProgram), std::memory_order_release);
}

bool DX12ModRunPresentPhase(IDXGISwapChain *swapChain, DX12PresentCall &call, bool post)
{
	if (!hasPresentProgram.load(std::memory_order_acquire) || !DX12StageGates::Enabled(DX12StageGates::Gate::ModPresent))
		return false;
	std::lock_guard lock(gKeyFrameMutex);
	if (!presentProgram)
		return false;
	auto &program = *presentProgram;
	const auto generation = DX12ModGetReloadGenerationFast();
	if (call.generation != generation) {
		call.pixelTextures.clear();
		call.indexResource.clear();
		call.vertexBuffers.clear();
		call.generation = generation;
	}
	if (!post || program.firstSample) {
		DX12VmFrameVariablesUtils::UpdateForSwapChain(swapChain, program.firstSample);
		program.firstSample = false;
	}
	std::vector<DX12ModIaReplacement::CustomElementRecord> records;
	bool overflowReported = false;
	const Bunny::DX12CustomShaderElementSpec *shader = nullptr;
	std::vector<std::shared_ptr<const Bunny::PresetCommand>> *elementSignals = nullptr;
	const auto runChild = [&](const Bunny::CommandListAction &action, bool childPost, const auto &run, MigotoCommandVmUtils::State &vm) {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, childPost, run, vm);
		const auto name = Bunny::IniDocumentText::ToLower(action.commandList);
		if (auto *limit = Bunny::FindCommandFrameLimit(program.frameLimits.get(), name); limit && !limit->Enter())
			return true;
		const auto found = program.elements.find(name);
		const auto parent = std::exchange(shader, found == program.elements.end() ? nullptr : &found->second);
		std::vector<std::shared_ptr<const Bunny::PresetCommand>> signals;
		auto *parentSignals = std::exchange(elementSignals, shader ? &signals : nullptr);
		const auto firstDraw = records.size();
		const bool completed = run(false) && run(true);
		if (!signals.empty()) {
			for (size_t i = firstDraw; i < records.size(); ++i)
				records[i].presetCommands.insert(records[i].presetCommands.end(), signals.begin(), signals.end());
		}
		elementSignals = parentSignals;
		shader = parent;
		return completed;
	};
	DX12PresentInputs inputs(program, call, swapChain);
	const auto apply = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) {
		using Kind = Bunny::CommandListActionKind;
		if (action.kind == Kind::SignalPreset && elementSignals) {
			if (action.presetCommand)
				elementSignals->push_back(action.presetCommand);
		} else if (action.kind == Kind::SetShaderResource) {
			const auto source = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
			const auto name = gResourceAliases.Resolve(source);
			std::shared_ptr<const DX12TextureView> view;
			if (!name.empty() && DX12DrawTextureCaptureUtils::ReadNamedView(inputs.Device(), nullptr, nullptr, name, view)
				!= DX12NamedTextureResult::Resolved)
				view.reset();
			if (view || !action.preserveSrvOnNull || !_wcsicmp(source.c_str(), L"null"))
				BindPresentSlot(call.pixelTextures, action.target.slot, std::move(view));
		} else if (action.kind == Kind::SetVertexBuffer) {
			BindPresentSlot(call.vertexBuffers, action.target.slot, ResolvePresentBinding(action.resource));
		} else if (action.kind == Kind::SetIndexBuffer) {
			call.indexResource = ResolvePresentBinding(action.resource);
		} else if (action.kind == Kind::ResourceAssignment) {
			Bunny::ResourceCopyAdmission admission(program.frameLimits.get(), action.resource);
			if (!DX12CommandListExecutor::AssignNamedReference(action, inputs.Device(), nullptr, nullptr, generation, &admission, &vm)) {
				if (const auto source = DX12GraphicsTextureSource::Parse(action.value);
					source && source->resource.empty() &&
					source->operation == DX12GraphicsTextureSource::Operation::Reference &&
					source->target.kind == Bunny::CommandListTargetKind::ShaderResource &&
					source->target.stage == Bunny::CommandListShaderStage::Pixel) {
					const auto found = std::find_if(call.pixelTextures.begin(), call.pixelTextures.end(),
						[slot = source->target.slot](const auto &item) { return item.first == slot; });
					std::shared_ptr<const DX12TextureView> view = found != call.pixelTextures.end() ? found->second : nullptr;
					if ((!view || !view->resource) && source->unlessNull)
						return;
					if (view && view->resource && !admission.Enter())
						return;
					DX12DrawTextureCaptureUtils::Save(action.resource, view, generation);
				}
			}
		} else if (action.kind == Kind::DrawOverlay) {
			auto &record = records.emplace_back();
			record.generation = generation;
			record.drawOverlayHere = true;
			call.overlayDrawn = true;
			DX12SuppressAutoOverlayForCurrentPresent();
		} else if (IsPresentDraw(action.kind) && shader) {
			DX12ModIaReplacement::DrawCall draw;
			std::wstring argumentBuffer;
			UINT offset = 0;
			if (Bunny::IsIndirectGraphicsDraw(action.kind)) {
				std::array<uint32_t, 5> args;
				if (action.argCount != 1 || !ResolveDx12CommandArguments(vm, action, args) || args[0] % sizeof(UINT))
					return;
				argumentBuffer = ResolvePresentBinding(action.resource);
				if (argumentBuffer.empty())
					return;
				offset = args[0];
				draw.indexed = action.kind == Kind::DrawIndexedInstancedIndirect;
			} else if (!ResolveDx12Draw(vm, action, draw) || (!draw.count && !draw.autoCount) ||
				(draw.explicitInstances && !draw.instanceCount)) {
				return;
			}
			if (draw.indexed && call.indexResource.empty())
				return;
			if (records.size() == Bunny::DX12CustomShaderRegisters::kMaxCustomElementsPerFrame) {
				if (!overflowReported) {
					DX12_LOG("DX12CustomShaderDiag", "event=replay_skip reason=element_capacity_exceeded section=%S", shader->section.c_str());
					overflowReported = true;
				}
				return;
			}
			auto &record = records.emplace_back();
			record.spec = *shader;
			record.indirectResource = std::move(argumentBuffer);
			record.indirectOffset = offset;
			if (shader->iniParamsRegister >= 0)
				record.iniParams = SnapshotDx12ElementIniParams();
			record.textureSlots = call.pixelTextures;
			record.generation = generation;
			if (draw.indexed) {
				record.indexResource = call.indexResource;
				record.baseVertex = draw.baseVertex;
			}
			record.vertexBuffers = call.vertexBuffers;
			record.autoCount = draw.autoCount;
			record.drawCount = draw.count;
			record.drawStart = draw.start;
			record.drawInstanceCount = draw.explicitInstances ? draw.instanceCount : 1;
			record.drawFirstInstance = draw.firstInstance;
		} else {
			ApplyDx12CommandVmAction(vm, action, false, program.frameLimits.get());
		}
	};
	Bunny::RunCpuCommandPhase(program.lists, L"present", post, [](const auto &) { return true; }, apply, 0, runChild);
	if (records.empty())
		return false;
	return DX12PresentOverlayCompose(swapChain, std::move(records), !post && !call.overlayDrawn);
}

#include "DX12ModRuntimeInternal.h"

struct DX12PresentProgram {
	Bunny::CpuCommandLists lists;
	DX12CustomShaderElementMap elements;
	bool firstSample = true;
};

namespace {
// The load and frame callbacks serialize access to the VM and its list-local variables.
std::shared_ptr<DX12PresentProgram> presentProgram;
std::atomic<bool> hasPresentProgram = false;

bool StandaloneElement(const Bunny::DX12CustomShaderElementSpec &spec)
{
	if (spec.callerGraphics || !spec.hasStage[0] || !spec.hasStage[4])
		return false;
	for (unsigned stage : {1u, 2u, 3u, 5u})
		if (spec.hasStage[stage] && _wcsicmp(spec.stageFiles[stage].c_str(), L"null"))
			return false;
	return _wcsicmp(spec.stageFiles[0].c_str(), L"null") && _wcsicmp(spec.stageFiles[4].c_str(), L"null");
}

bool IsPresentDraw(Bunny::CommandListActionKind kind)
{
	using Kind = Bunny::CommandListActionKind;
	return kind == Kind::Draw || kind == Kind::DrawIndexed || kind == Kind::DrawIndexedAuto;
}

bool IsNamedBinding(const std::wstring &value)
{
	const auto name = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(value);
	return !_wcsicmp(name.c_str(), L"null") || MigotoIniCommandListUtils::StartsWithI(name, L"Resource");
}

bool CanRunAtPresent(const Bunny::CommandListAction &action, bool element)
{
	using Kind = Bunny::CommandListActionKind;
	switch (action.kind) {
	case Kind::ControlFlow:
	case Kind::HandlingAbort:
	case Kind::VariableAssignment:
	case Kind::LocalVariableAssignment:
	case Kind::SetShaderConstant:
		return true;
	case Kind::Run:
		return !action.batchDraws;
	case Kind::ResourceAssignment:
		return bool(action.preparedResourceReference);
	case Kind::SetIndexBuffer:
		return IsNamedBinding(action.resource);
	case Kind::SetShaderResource:
		return action.target.stage == Bunny::CommandListShaderStage::Pixel && !action.preserveSrvOnNull &&
			action.target.slot < Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount &&
			action.target.slot != Bunny::DX12CustomShaderRegisters::kIniParamsShaderRegister &&
			IsNamedBinding(action.resource);
	case Kind::SetShader:
		return element;
	case Kind::SetRenderState:
		if (action.key == L"od" || (action.key.size() == 2 && action.key.front() == L'o' && iswdigit(action.key[1]))) {
			const auto value = Bunny::IniDocumentText::ToLower(action.value);
			return element && action.key == L"o0" && (value == L"bb" || value == L"set_viewport bb");
		}
		return element;
	case Kind::Draw:
	case Kind::DrawIndexed:
	case Kind::DrawIndexedAuto:
		return element;
	default:
		return false;
	}
}

void BindPixelTexture(DX12PresentCall &call, const Bunny::CommandListAction &action)
{
	auto &textures = call.pixelTextures;
	const auto slot = action.target.slot;
	auto found = std::find_if(textures.begin(), textures.end(), [slot](const auto &item) { return item.first == slot; });
	auto name = gResourceAliases.Resolve(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
	if (name.empty() || !_wcsicmp(name.c_str(), L"null")) {
		if (found != textures.end())
			textures.erase(found);
	} else if (found == textures.end()) {
		textures.emplace_back(slot, std::move(name));
	} else {
		found->second = std::move(name);
	}
}
} // namespace

std::shared_ptr<DX12PresentProgram> BuildDx12PresentProgram(const Bunny::IniDocument &ini, const DX12CustomShaderElementMap &elements)
{
	auto lists = Bunny::CompileCpuCommandLists(ini, {L"Present"}, true);
	const auto root = lists.find(L"present");
	if (root == lists.end() || (root->second.pre.empty() && root->second.post.empty()))
		return {};
	auto program = std::make_shared<DX12PresentProgram>();
	for (const auto &[name, spec] : elements) {
		const auto key = Bunny::IniDocumentText::ToLower(name);
		if (lists.contains(key)) {
			if (!StandaloneElement(spec))
				return {};
			program->elements.emplace(key, spec);
		}
	}
	bool hasIndexBinding = false;
	bool hasIndexedDraw = false;
	for (const auto &[name, body] : lists) {
		const bool element = program->elements.contains(name);
		bool draws = false;
		for (const auto *actions : {&body.pre, &body.post}) {
			for (const auto &action : *actions) {
				if (action.kind == Bunny::CommandListActionKind::Run &&
					!lists.contains(Bunny::IniDocumentText::ToLower(action.commandList)))
					return {};
				if (program->elements.empty() && (action.kind == Bunny::CommandListActionKind::SetShaderResource ||
					action.kind == Bunny::CommandListActionKind::SetIndexBuffer))
					return {};
				if (!CanRunAtPresent(action, element))
					return {};
				hasIndexBinding |= action.kind == Bunny::CommandListActionKind::SetIndexBuffer;
				hasIndexedDraw |= action.kind == Bunny::CommandListActionKind::DrawIndexed ||
					action.kind == Bunny::CommandListActionKind::DrawIndexedAuto;
				draws |= IsPresentDraw(action.kind);
			}
		}
		// Preserve the historical implicit quad path for elements with no explicit draw.
		if (element && !draws)
			return {};
	}
	// An indexed program with no binding of its own needs the game recording context.
	if (hasIndexedDraw && !hasIndexBinding)
		return {};
	program->lists = std::move(lists);
	return program;
}

void PublishDx12PresentProgram(std::shared_ptr<DX12PresentProgram> program)
{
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
		call.generation = generation;
	}
	if (!post || program.firstSample) {
		DX12VmFrameVariablesUtils::UpdateForSwapChain(swapChain, program.firstSample);
		program.firstSample = false;
	}
	std::vector<DX12ModIaReplacement::CustomElementRecord> records;
	bool overflowReported = false;
	const Bunny::DX12CustomShaderElementSpec *shader = nullptr;
	const auto runChild = [&](const Bunny::CommandListAction &action, bool childPost, const auto &run) {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, childPost, run);
		const auto found = program.elements.find(Bunny::IniDocumentText::ToLower(action.commandList));
		const auto parent = std::exchange(shader, found == program.elements.end() ? nullptr : &found->second);
		const bool completed = run(false) && run(true);
		shader = parent;
		return completed;
	};
	const auto apply = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) {
		using Kind = Bunny::CommandListActionKind;
		if (action.kind == Kind::SetShaderResource) {
			BindPixelTexture(call, action);
		} else if (action.kind == Kind::SetIndexBuffer) {
			call.indexResource = gResourceAliases.Resolve(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
			if (!_wcsicmp(call.indexResource.c_str(), L"null"))
				call.indexResource.clear();
		} else if (action.kind == Kind::ResourceAssignment) {
			DX12CommandListExecutor::RegisterResourceAlias(action);
		} else if (IsPresentDraw(action.kind) && shader) {
			DX12ModIaReplacement::DrawCall draw;
			if (!ResolveDx12Draw(vm, action, draw))
				return;
			if ((draw.indexed && call.indexResource.empty()) || (!draw.count && !draw.autoCount) ||
				(draw.explicitInstances && !draw.instanceCount))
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
			record.iniParams = SnapshotDx12ElementIniParams();
			record.textureSlots = call.pixelTextures;
			record.resolvedTextureSlots = true;
			record.generation = generation;
			if (draw.indexed) {
				record.indexResource = call.indexResource;
				record.baseVertex = draw.baseVertex;
				record.autoIndexCount = draw.autoCount;
			}
			record.drawCount = draw.count;
			record.drawStart = draw.start;
			record.drawInstanceCount = draw.explicitInstances ? draw.instanceCount : 1;
			record.drawFirstInstance = draw.firstInstance;
		} else {
			ApplyDx12CommandVmAction(vm, action, false);
		}
	};
	Bunny::RunCpuCommandPhase(program.lists, L"present", post, [](const auto &) { return true; }, apply, 0, runChild);
	if (records.empty())
		return false;
	return DX12PresentOverlayCompose(swapChain, std::move(records), !post);
}

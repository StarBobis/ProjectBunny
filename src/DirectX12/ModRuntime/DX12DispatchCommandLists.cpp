#include "DX12ModRuntimeInternal.h"
#include "DX12DispatchCommandLists.h"
#include "Config/DX12CpuCommandLists.h"
#include "DX12ShaderFixIndex.h"

struct DX12DispatchPrograms {
	std::unordered_map<std::wstring, Bunny::PhasedCommandList> lists;
};

struct DX12DispatchCommandPlan {
	std::shared_ptr<const DX12DispatchPrograms> programs;
	const std::wstring *direct = nullptr;
	std::vector<const std::wstring *> regex;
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
			!Bunny::IsCpuCustomShader(action.commandList);
	case Kind::HandlingSkip:
	case Kind::HandlingAbort:
	case Kind::ControlFlow:
	case Kind::VariableAssignment:
	case Kind::LocalVariableAssignment:
	case Kind::SetShaderConstant:
		return true;
	default:
		return false;
	}
}

const std::wstring *FindRoot(const DX12DispatchPrograms &programs, const std::wstring &name)
{
	auto it = programs.lists.find(Bunny::IniDocumentText::ToLower(name));
	return it != programs.lists.end() && (!it->second.pre.empty() || !it->second.post.empty()) ? &it->first : nullptr;
}
}

std::shared_ptr<const DX12DispatchPrograms> DX12CompileDispatchPrograms(
	const Bunny::IniDocument &ini, const Bunny::ShaderOverrideMap &overrides,
	const Bunny::ShaderRegexMap &regexes, bool &computeRegexCommands)
{
	std::vector<std::wstring> roots;
	for (const auto &[hash, group] : overrides)
		roots.push_back(group.section);
	for (const auto &[name, group] : regexes)
		if (std::any_of(group.shaderModels.begin(), group.shaderModels.end(),
			[](const auto &model) { return model.starts_with("cs_"); }))
			roots.push_back(group.section);
	auto programs = std::make_shared<DX12DispatchPrograms>();
	programs->lists = Bunny::CompilePhasedCommandLists<decltype(programs->lists)>(ini, std::move(roots), false,
		[](const auto &) { return true; }, SupportsDispatchAction);
	computeRegexCommands = std::any_of(regexes.begin(), regexes.end(),
		[&](const auto &entry) { return FindRoot(*programs, entry.second.section) != nullptr; });
	return programs;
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
	DX12DispatchCommandPlan plan{activePrograms};
	const auto direct = gShaderOverrides.find(shader.cs);
	unconditionalSkip = direct != gShaderOverrides.end() && direct->second.handlingSkip;
	if (plan.programs) {
		if (direct != gShaderOverrides.end())
			plan.direct = FindRoot(*plan.programs, direct->second.section);
		for (const auto &[name, group] : gShaderRegexes) {
			const auto *root = FindRoot(*plan.programs, group.section);
			if (root && DX12ShaderRegexMatchedLocked(group, shader.cs, shader.csModel))
				plan.regex.push_back(root);
		}
	}
	// Preserve the original constant-time skip path when it is the sole command.
	if (plan.direct && plan.regex.empty() && unconditionalSkip) {
		const auto &body = plan.programs->lists.at(*plan.direct);
		if (body.pre.size() == 1 && body.pre.front().kind == Bunny::CommandListActionKind::HandlingSkip && body.post.empty())
			plan.direct = nullptr;
	}
	ReleaseSRWLockExclusive(&gModLock);
	if (!plan.direct && plan.regex.empty())
		return {};
	return std::make_shared<const DX12DispatchCommandPlan>(std::move(plan));
}

void DX12RunDispatchCommands(const DX12DispatchCommandPlan &plan, ID3D12GraphicsCommandList *list,
	unsigned explicitStages, UINT x, UINT y, UINT z, const std::function<void()> &issueGame)
{
	const bool linkRegex = (explicitStages & (1u << DX12ShaderFixIndex::compute)) == 0;
	if (!plan.direct && !linkRegex) {
		issueGame();
		return;
	}
	std::unordered_map<const Bunny::PhasedCommandList *, Bunny::CommandListExecution> frames;
	const auto frameFor = [&](const Bunny::PhasedCommandList &body) -> Bunny::CommandListExecution & {
		auto [it, inserted] = frames.try_emplace(&body);
		auto &vm = it->second.vm;
		if (inserted) {
			vm.PushLocalScope();
			vm.call.type = DrawCall::Dispatch;
			vm.call.ThreadGroupCountX = x;
			vm.call.ThreadGroupCountY = y;
			vm.call.ThreadGroupCountZ = z;
			vm.resourceContext = &list;
			vm.shaderFilter = [](const void *ctx, size_t stage) {
				return DX12ReadBoundShaderFilter(*static_cast<ID3D12GraphicsCommandList *const *>(ctx), stage);
			};
		}
		return it->second;
	};
	bool skip = false;
	const auto apply = [&](auto &vm, const Bunny::CommandListAction &action) {
		if (action.kind == Bunny::CommandListActionKind::HandlingSkip)
			skip = true;
		else
			ApplyDx12CommandVmAction(vm, action, false);
	};
	const auto phase = [&](bool post) {
		const auto run = [&](const std::wstring &root) {
			return Bunny::RunPhasedCommandList(plan.programs->lists, root, post, frameFor,
				[](const auto &) { return true; }, apply, 0, Bunny::RunNamedCpuChild{});
		};
		if (plan.direct && !run(*plan.direct))
			return;
		if (linkRegex)
			for (const auto *root : plan.regex)
				if (!run(*root))
					break;
	};
	phase(false);
	if (!skip)
		issueGame();
	phase(true);
}

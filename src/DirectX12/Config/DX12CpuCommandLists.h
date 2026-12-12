#pragma once

#include "DX12Config.h"
#include "IniCommandListPhases.h"

namespace Bunny {

// Standalone scalar lists share local variables across pre and post. Each
// root callback starts a fresh abort chain. Compiling only reachable sections
// keeps unrelated draw-time lists out of these CPU paths.
inline constexpr unsigned MaxCommandListDepth = 16;

struct PhasedCommandList {
	std::vector<CommandListAction> pre, post;
};

using ShaderDrawLists = std::unordered_map<std::wstring, PhasedCommandList>;

struct GameShaderDrawBody {
	std::shared_ptr<const ShaderDrawLists> lists;
	const PhasedCommandList *root = nullptr; // Part of the immutable lists above.
	bool callsChildren = false;
	bool needsObservedIa = false;
	bool drawsIndexed = false;
};

struct DynamicShaderDrawProgram {
	ShaderDrawLists lists;
	std::unordered_set<std::wstring> dynamicRoots;
};

struct DynamicShaderDrawRoot {
	std::wstring section;
	unsigned stages;
};

struct DynamicShaderDrawMatch {
	std::shared_ptr<const DynamicShaderDrawProgram> program;
	std::vector<DynamicShaderDrawRoot> roots;
	uint64_t generation = 0;
	bool hasPost = false;
};

struct CommandListExecution {
	MigotoCommandVmUtils::State vm;
	bool running = false;
};

struct CpuCommandList : PhasedCommandList, CommandListExecution {};

using CpuCommandLists = std::unordered_map<std::wstring, CpuCommandList>;

inline void PruneEmptyCpuBranches(std::vector<CommandListAction> &actions)
{
	std::vector<size_t> starts;
	size_t out = 0, lastEffect = 0;
	for (auto &action : actions) {
		if (action.kind != CommandListActionKind::ControlFlow) {
			lastEffect = out + 1;
		} else if (action.key.starts_with(L"if ")) {
			starts.push_back(out);
		} else if (action.key == L"endif" && !starts.empty()) {
			const auto start = starts.back();
			starts.pop_back();
			if (lastEffect <= start) {
				out = start;
				continue;
			}
		}
		if (&actions[out] != &action)
			actions[out] = std::move(action);
		++out;
	}
	actions.resize(out);
}

inline bool IsCpuCustomShader(const std::wstring &name)
{
	return IsCustomShaderName(name);
}

template<class Lists, class AcceptSection, class AcceptAction>
Lists CompilePhasedCommandLists(const IniDocument &ini, std::vector<std::wstring> queue,
	bool runCustomShaders, const AcceptSection &acceptSection, const AcceptAction &acceptAction)
{
	using Kind = CommandListActionKind;
	Lists lists;
	while (!queue.empty()) {
		const auto name = IniDocumentText::ToLower(queue.back());
		queue.pop_back();
		const auto *section = name.empty() ? nullptr : ini.FindSection(name.c_str());
		if (!section || !acceptSection(name))
			continue;
		auto [it, inserted] = lists.try_emplace(name);
		if (!inserted)
			continue;
		auto &body = it->second;
		for (auto entry : section->entries) {
			const auto key = IniDocumentText::ToLower(entry.key);
			const bool post = key.starts_with(L"post ");
			const bool explicitPhase = post || key.starts_with(L"pre ");
			if (explicitPhase) {
				const auto prefix = post ? 5u : 4u;
				entry.key = IniDocumentText::Trim(entry.key.substr(prefix));
				entry.rawLine = IniDocumentText::Trim(entry.rawLine);
				entry.rawLine.erase(0, prefix);
			}
			CommandListAction action;
			if (entry.hasEquals && IniDocumentText::ToLower(entry.key) == L"handling" &&
				IniDocumentText::ToLower(IniDocumentText::Trim(entry.value)) == L"abort")
				action.kind = Kind::HandlingAbort;
			else if (!MigotoCommandListParser::ParseSectionAction(entry, action, section->name, &ini))
				continue;
			if (!acceptAction(action))
				continue;
			// DX11 parses static global declarations before it splits commands into phases.
			if (explicitPhase && action.kind == Kind::VariableAssignment &&
				migoto::VariableDeclaration::Parse(action.key).IsDx12Declaration())
				continue;
			if (action.kind == Kind::Run) {
				queue.push_back(action.commandList);
				if (explicitPhase)
					action.key = key; // An explicit run calls both halves of the child.
			}
			// A custom shader runs both of its own lists once, by default in pre.
			const bool shaderRun = runCustomShaders && action.kind == Kind::Run &&
				IsCpuCustomShader(action.commandList);
			const bool inheritedRun = action.kind == Kind::Run && !shaderRun;
			if (!explicitPhase && (action.kind == Kind::ControlFlow || inheritedRun || action.kind == Kind::HandlingAbort))
				body.post.push_back(action);
			(post ? body.post : body.pre).push_back(std::move(action));
		}
		PruneEmptyCpuBranches(body.pre);
		PruneEmptyCpuBranches(body.post);
	}
	return lists;
}

inline CpuCommandLists CompileCpuCommandLists(const IniDocument &ini, std::vector<std::wstring> queue,
	bool runCustomShaders = false)
{
	auto lists = CompilePhasedCommandLists<CpuCommandLists>(ini, std::move(queue), runCustomShaders,
		MigotoCommandListParserText::IsExplicitCommandListSection, [](const CommandListAction &) { return true; });
	for (auto &[name, body] : lists)
		body.vm.PushLocalScope();
	return lists;
}

class CpuListCallScope {
public:
	CpuListCallScope(const CpuListCallScope &) = delete;
	CpuListCallScope &operator=(const CpuListCallScope &) = delete;
	explicit CpuListCallScope(CommandListExecution &body) : body(body) { body.running = true; }
	~CpuListCallScope() { body.running = false; }
private:
	CommandListExecution &body;
};

struct RunNamedCpuChild {
	template<class Run>
	bool operator()(const CommandListAction &action, bool post, Run run, MigotoCommandVmUtils::State &) const
	{
		bool completed = true;
		migoto::RunExplicitCommandListPhases(action.key != L"run", post, [&] {
			if (completed)
				completed = run(post);
		});
		return completed;
	}
};

struct NoPreparedCpuAction {
	template<class List>
	bool operator()(const List &, bool, MigotoCommandVmUtils::State &, size_t &, const CommandListAction &) const { return false; }
};

template<class Lists, class ExecutionFor, class Allow, class Apply, class Invoke, class Prepare = NoPreparedCpuAction>
bool RunPhasedCommandList(Lists &lists, const std::wstring &name, bool post, const ExecutionFor &executionFor,
	const Allow &allow, const Apply &apply, unsigned depth, const Invoke &invoke, const Prepare &prepare = {})
{
	if (depth > MaxCommandListDepth || !allow(name))
		return true;
	const auto it = lists.find(IniDocumentText::ToLower(name));
	if (it == lists.end())
		return true;
	const auto &actions = post ? it->second.post : it->second.pre;
	if (actions.empty())
		return true;
	auto &body = executionFor(it->second);
	if (body.running)
		return true;
	CpuListCallScope executing(body);
	body.vm.branches.clear();
	for (size_t index = 0; index < actions.size(); ++index) {
		const auto &action = actions[index];
		if (prepare(it->second, post, body.vm, index, action))
			continue;
		if (action.kind == CommandListActionKind::ControlFlow) {
			body.vm.ApplyControlFlow(action.rawLine.empty() ? action.key : action.rawLine, action.iniNamespace);
			continue;
		}
		if (!body.vm.Active())
			continue;
		if (action.kind == CommandListActionKind::HandlingAbort)
			return false;
		if (action.kind == CommandListActionKind::Run) {
			const auto run = [&](bool childPost) {
				return RunPhasedCommandList(lists, action.commandList, childPost, executionFor, allow, apply, depth + 1, invoke, prepare);
			};
			if (!invoke(action, post, run, body.vm))
				return false;
		} else {
			apply(body.vm, action);
		}
	}
	return true;
}

template<class Allow, class Apply, class Invoke = RunNamedCpuChild>
bool RunCpuCommandPhase(CpuCommandLists &lists, const std::wstring &name, bool post,
	const Allow &allow, const Apply &apply, unsigned depth = 0, const Invoke &invoke = {})
{
	return RunPhasedCommandList(lists, name, post, [](CpuCommandList &list) -> CommandListExecution & {
		return list;
	}, allow, apply, depth, invoke);
}

} // namespace Bunny

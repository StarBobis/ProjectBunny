#pragma once

#include "DX12Config.h"
#include "IniCommandListPhases.h"

namespace Bunny {

// Standalone scalar lists share local variables across pre and post. Each
// root callback starts a fresh abort chain. Compiling only reachable sections
// keeps unrelated draw-time lists out of these CPU paths.
struct CpuCommandList {
	std::vector<CommandListAction> pre, post;
	MigotoCommandVmUtils::State vm;
	bool running = false;
};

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
	return MigotoIniCommandListUtils::StartsWithI(name, L"CustomShader") ||
		MigotoIniCommandListUtils::StartsWithI(name, L"BuiltInCustomShader");
}

inline CpuCommandLists CompileCpuCommandLists(const IniDocument &ini, std::vector<std::wstring> queue,
	bool runCustomShaders = false)
{
	using Kind = CommandListActionKind;
	CpuCommandLists lists;
	while (!queue.empty()) {
		const auto name = IniDocumentText::ToLower(queue.back());
		queue.pop_back();
		const auto *section = name.empty() ? nullptr : ini.FindSection(name.c_str());
		if (!section || !MigotoCommandListParserText::IsExplicitCommandListSection(name))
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
			else if (!MigotoCommandListParser::ParseSectionAction(entry, action))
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
		body.vm.PushLocalScope(); // Locals belong to the named list across its two callbacks.
	}
	return lists;
}

class CpuListCallScope {
public:
	CpuListCallScope(const CpuListCallScope &) = delete;
	CpuListCallScope &operator=(const CpuListCallScope &) = delete;
	explicit CpuListCallScope(CpuCommandList &body) : body(body) { body.running = true; }
	~CpuListCallScope() { body.running = false; }
private:
	CpuCommandList &body;
};

struct RunNamedCpuChild {
	template<class Run>
	bool operator()(const CommandListAction &action, bool post, Run run) const
	{
		bool completed = true;
		migoto::RunExplicitCommandListPhases(action.key != L"run", post, [&] {
			if (completed)
				completed = run(post);
		});
		return completed;
	}
};

template<class Allow, class Apply, class Invoke = RunNamedCpuChild>
bool RunCpuCommandPhase(CpuCommandLists &lists, const std::wstring &name, bool post,
	const Allow &allow, const Apply &apply, unsigned depth = 0, const Invoke &invoke = {})
{
	if (depth > 16 || !allow(name))
		return true;
	const auto it = lists.find(IniDocumentText::ToLower(name));
	if (it == lists.end() || it->second.running)
		return true;
	auto &body = it->second;
	const auto &actions = post ? body.post : body.pre;
	if (actions.empty())
		return true;
	CpuListCallScope executing(body);
	body.vm.branches.clear();
	for (const auto &action : actions) {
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
				return RunCpuCommandPhase(lists, action.commandList, childPost, allow, apply, depth + 1, invoke);
			};
			if (!invoke(action, post, run))
				return false;
		} else {
			apply(body.vm, action);
		}
	}
	return true;
}

} // namespace Bunny

#pragma once

#include "DX12Config.h"
#include "../Core/Diag/DX12ProfilingHud.h"
#include "IniCommandListPhases.h"
#include <type_traits>
#include <utility>

namespace Bunny {

// Standalone scalar lists share local variables across pre and post. Each
// root callback starts a fresh abort chain. Compiling only reachable sections
// keeps unrelated draw-time lists out of these CPU paths.
inline constexpr unsigned MaxCommandListDepth = 256;

struct PhasedCommandList {
	std::wstring sectionName;
	std::vector<CommandListAction> pre, post;
	uint32_t sectionLocalSlot = 0;
	bool hasLateLocals = false;
};

using ShaderDrawLists = std::unordered_map<std::wstring, PhasedCommandList>;

struct GameShaderDrawBody {
	std::shared_ptr<const ShaderDrawLists> lists;
	const PhasedCommandList *root = nullptr; // Part of the immutable lists above.
	bool callsChildren = false;
	bool needsObservedIa = false;
	bool drawsIndexed = false;
	// Keys belong to lists. Empty targets may only update an active section local.
	std::unordered_map<const CommandListAction *, std::wstring> assignments;
};

struct DynamicShaderDrawProgram {
	ShaderDrawLists lists;
	std::unordered_set<std::wstring> dynamicRoots;
	std::unordered_map<std::wstring, std::vector<std::wstring>> proxySources;
};

struct DynamicShaderDrawRoot {
	std::wstring section;
	unsigned stages;
};

using TextureOverridePostLocalsMap = std::unordered_map<
	const TextureOverrideConfig *,
	std::vector<std::unordered_map<std::wstring, double>>>;

struct DynamicShaderDrawMatch {
	struct LocalFrame;
	std::vector<LocalFrame> postLocals;
	TextureOverridePostLocalsMap textureOverridePostLocals;
	std::shared_ptr<const DynamicShaderDrawProgram> program;
	std::vector<DynamicShaderDrawRoot> roots;
	uint64_t generation = 0;
	bool hasPost = false;
};

// Inline graphics commands borrow their caller's VM. Only the saved branch
// locals belong to the pre/post pair, just as for a named command list.
class PhasedBranchLocals {
	using State = MigotoCommandVmUtils::State;
	// Keep the open scope's index until the arm exits, including via a child abort.
	struct Slot {
		size_t depth = SIZE_MAX;
		std::optional<std::unordered_map<std::wstring, double>> values;

		void Save(State &vm)
		{
			if (depth < vm.localScopes.size()) {
				values.emplace(std::move(vm.localScopes[depth]));
				vm.InvalidateLocalScopeBloom(depth);
			}
			depth = SIZE_MAX;
		}
	};
	std::vector<Slot> slots;

	void Track(State &vm, const CommandListAction &action)
	{
		const auto slot = action.branchLocalSlot;
		if (slots.size() < slot)
			slots.resize(slot);
		if (action.kind == CommandListActionKind::LocalVariableAssignment)
			slots[slot - 1].depth = vm.branches.back().scopeDepth;
		else
			slots[slot - 1].Save(vm);
	}

	void Restore(State &vm, const CommandListAction &action) const
	{
		if (vm.localScopes.empty() || (!vm.branches.empty() && vm.localScopes.size() == vm.branches.back().scopeDepth))
			vm.PushLocalScope();
		// Post can enter an arm skipped by pre. Its uninitialised local must
		// still shadow a same-named global without running the initializer.
		auto &value = vm.localScopes.back()[action.key];
		vm.InvalidateLocalScopeBloom(vm.localScopes.size() - 1);
		const auto index = action.branchLocalSlot - 1;
		if (index < slots.size() && slots[index].values) {
			const auto &locals = *slots[index].values;
			if (const auto it = locals.find(action.key); it != locals.end())
				value = it->second;
		}
	}

public:
	bool empty() const noexcept { return slots.empty(); }
	void Clear() { slots.clear(); }

	// Earlier post actions bind before a later section-local declaration.
	// Reintroduce pre values at those declarations, as for branch locals.
	void BeginPost(State &vm, const PhasedCommandList &body)
	{
		const auto slot = body.sectionLocalSlot;
		if (!slot || vm.localScopes.empty())
			return;
		if (slots.size() < slot)
			slots.resize(slot);
		slots[slot - 1].values.emplace(std::move(vm.localScopes.back()));
		vm.localScopes.back().clear();
		vm.InvalidateLocalScopeBloom(vm.localScopes.size() - 1);
	}

	void SaveOpen(State &vm)
	{
		for (auto &slot : slots)
			slot.Save(vm);
	}

	// Only synthetic post imports are consumed. Pre declarations and branch
	// exits still need the normal VM action after tracking their scope.
	bool HandleAction(State &vm, const CommandListAction &action, bool post)
	{
		if (!action.branchLocalSlot)
			return false;
		if (vm.Active()) {
			if (post)
				Restore(vm, action);
			else if (!vm.branches.empty())
				Track(vm, action);
		}
		return post;
	}
};

struct CommandListExecution {
	MigotoCommandVmUtils::State vm;
	bool running = false;
	PhasedBranchLocals branchLocals;
};

struct CpuCommandList : PhasedCommandList, CommandListExecution {};

using CpuCommandLists = std::unordered_map<std::wstring, CpuCommandList>;

// The cached PSO match records eligible sections only. Values belong to a
// private copy for one draw and never retain the pre executor's VM callbacks.
struct DynamicShaderDrawMatch::LocalFrame {
	const PhasedCommandList *body;
	std::optional<std::unordered_map<std::wstring, double>> section;
	decltype(CommandListExecution::branchLocals) branches;
};

inline void PruneEmptyCpuBranches(std::vector<CommandListAction> &actions, bool post = false)
{
	std::vector<size_t> starts;
	size_t out = 0, lastEffect = 0;
	for (auto &action : actions) {
		if (action.kind != CommandListActionKind::ControlFlow) {
			// An imported local alone must not make post evaluate the condition.
			if (!post || !action.branchLocalSlot)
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

template<class Lists, class AcceptSection, class AcceptAction, class Inspect = std::nullptr_t>
Lists CompilePhasedCommandLists(const IniDocument &ini, std::vector<std::wstring> queue,
	bool runCustomShaders, const AcceptSection &acceptSection, const AcceptAction &acceptAction,
	MigotoCommandVmUtils::GlobalVariables *namedDeclarations = nullptr,
	const Inspect &inspect = nullptr, std::optional<unsigned> huntingMode = {})
{
	using Kind = CommandListActionKind;
	const auto proxyGraph = CollectCommandListProxyGraph(ini);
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
		if (const auto sources = proxyGraph.sourcesByDestination.find(name);
			sources != proxyGraph.sourcesByDestination.end()) {
			for (const auto &source : sources->second)
				queue.push_back(source);
		}
		auto &body = it->second;
		body.sectionName = section->name;
		std::vector<uint32_t> branches;
		uint32_t localSlots = 0;
		// Check locals in source order before splitting phases across all sections,
		// enforcing global declaration rules for named CommandList sections.
		const bool namedList = name.starts_with(L"commandlist") || name.starts_with(L"builtincommandlist");
		CommandListDeclarations scope(namedList ? namedDeclarations : nullptr);
		bool hasDisableScissor = false;
		bool disableScissor = false;
		IniEntry disableScissorEntry;
		for (auto entry : section->entries) {
			const auto key = entry.hasEquals ? IniDocumentText::ToLower(entry.key) :
				IniDocumentText::ToLower(IniDocumentText::Trim(entry.rawLine));
			const bool post = key.starts_with(L"post ");
			const bool explicitPhase = post || key.starts_with(L"pre ");
			if (explicitPhase) {
				const auto prefix = post ? 5u : 4u;
				if (entry.hasEquals) {
					entry.key = IniDocumentText::Trim(entry.key.substr(prefix));
					const auto innerLower = IniDocumentText::ToLower(entry.key);
					if (innerLower.empty() || innerLower.starts_with(L"pre ") || innerLower.starts_with(L"post ") ||
						innerLower.starts_with(L"pre\t") || innerLower.starts_with(L"post\t")) {
						if constexpr (!std::is_same_v<Inspect, std::nullptr_t>)
							inspect(body, key, nullptr);
						continue;
					}
				}
				entry.rawLine = IniDocumentText::Trim(entry.rawLine);
				entry.rawLine.erase(0, prefix);
				if (!entry.hasEquals) {
					const auto innerLower = IniDocumentText::ToLower(IniDocumentText::Trim(entry.rawLine));
					if (innerLower.empty() || innerLower.starts_with(L"pre ") || innerLower.starts_with(L"post ") ||
						innerLower.starts_with(L"pre\t") || innerLower.starts_with(L"post\t")) {
						if constexpr (!std::is_same_v<Inspect, std::nullptr_t>)
							inspect(body, key, nullptr);
						continue;
					}
				}
			}
			CommandListAction action;
			if (entry.hasEquals && IniDocumentText::ToLower(entry.key) == L"handling" &&
				IniDocumentText::ToLower(IniDocumentText::Trim(entry.value)) == L"abort") {
				action.kind = Kind::HandlingAbort;
			} else if (!explicitPhase && entry.hasEquals && name.starts_with(L"shaderoverride") &&
				IniDocumentText::ToLower(entry.key) == L"disable_scissor") {
				const std::wstring valLower = IniDocumentText::ToLower(IniDocumentText::Trim(entry.value));
				if (const auto parsedDisable = MigotoCommandVmUtils::ReadStaticIniBoolean(
						valLower, entry.iniNamespace, huntingMode, namedDeclarations)) {
					hasDisableScissor = true;
					disableScissor = *parsedDisable;
					disableScissorEntry = entry;
				}
				continue;
			} else if (!MigotoCommandListParser::ParseSectionAction(entry, action, section->name, &ini)) {
				if constexpr (!std::is_same_v<Inspect, std::nullptr_t>)
					inspect(body, key, nullptr);
				continue;
			}
			// DX11 rejects explicit pre/post prefixes on flow control (pre if / post if / post endif).
			if (explicitPhase && action.kind == Kind::ControlFlow) {
				if constexpr (!std::is_same_v<Inspect, std::nullptr_t>)
					inspect(body, key, nullptr);
				continue;
			}
			if (action.rawLine.empty())
				action.rawLine = IniDocumentText::Trim(entry.rawLine);
			if (explicitPhase)
				action.phase = post ? CommandListActionPhase::PostOnly : CommandListActionPhase::PreOnly;
			// Inspect normalized source actions, before filtering or creating post imports.
			if constexpr (!std::is_same_v<Inspect, std::nullptr_t>)
				inspect(body, key, &action);
			if (!acceptAction(action) ||
				(namedList ? !scope.AcceptNamedAction(action, post)
				           : (!(post && action.kind != Kind::LocalVariableAssignment) && !scope.Observe(action))))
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
			if (!explicitPhase && (action.kind == Kind::ControlFlow || inheritedRun ||
				action.kind == Kind::HandlingAbort || action.kind == Kind::SetCommandListProxy ||
				action.kind == Kind::CheckTextureOverride))
				body.post.push_back(action);
			// Assign each arm independently before the phases prune empty branches.
			// Import at the declaration, so earlier post commands still see the global.
			if (!explicitPhase && action.kind == Kind::ControlFlow) {
				if (action.key.starts_with(L"if ")) {
					branches.push_back(0);
				} else if (!branches.empty()) {
					action.branchLocalSlot = std::exchange(branches.back(), 0u);
					if (action.key == L"endif")
						branches.pop_back();
				}
			} else if (action.kind == Kind::LocalVariableAssignment) {
				const auto local = MigotoCommandVmUtils::ExtractVariableName(action.key);
				if (migoto::ValidVariableName(local)) {
					if (branches.empty() && !body.pre.empty())
						body.hasLateLocals = true;
					auto &slot = branches.empty() ? body.sectionLocalSlot : branches.back();
					if (!slot)
						slot = ++localSlots;
					if (!branches.empty())
						action.branchLocalSlot = slot;
					auto &restore = body.post.emplace_back();
					restore.kind = Kind::LocalVariableAssignment;
					restore.branchLocalSlot = slot;
					restore.key = action.iniNamespace.empty() ? local : migoto::NamespacedVariable(local, action.iniNamespace);
					if (post) {
						// Bind post locals before subsequent pre writes. Only post
						// executes the initializer, after restoring the pre value.
						auto &declaration = body.pre.emplace_back();
						declaration.kind = Kind::LocalVariableAssignment;
						declaration.branchLocalSlot = std::exchange(action.branchLocalSlot, 0u);
						declaration.key = action.key;
						declaration.iniNamespace = action.iniNamespace;
						if (action.value.empty())
							continue;
					}
				}
			}
			(post || action.phase == CommandListActionPhase::PostOnly ? body.post : body.pre).push_back(std::move(action));
		}
		if (hasDisableScissor) {
			CommandListAction scissorAction;
			const wchar_t *builtIn = disableScissor ?
				L"BuiltInCustomShaderDisableScissorClipping" :
				L"BuiltInCustomShaderEnableScissorClipping";
			if (MigotoCommandListParser::ParseActionFromEntry(
				    L"run", builtIn, &scissorAction, &disableScissorEntry, section->name, &ini)) {
				MigotoCommandListParser::ResolveActionReferences(&scissorAction, L"");
				if (scissorAction.rawLine.empty())
					scissorAction.rawLine = IniDocumentText::Trim(disableScissorEntry.rawLine);
				if (acceptAction(scissorAction)) {
					queue.push_back(scissorAction.commandList);
					const bool shaderRun = runCustomShaders && IsCpuCustomShader(scissorAction.commandList);
					if (!shaderRun)
						body.post.push_back(scissorAction);
					body.pre.push_back(std::move(scissorAction));
				}
			}
		}
		PruneEmptyCpuBranches(body.pre);
		PruneEmptyCpuBranches(body.post, true);
		// A named list may first run in post when its caller changes branches.
		// Keep its imports so a skipped pre still shadows same-named globals.
		// Imports alone must not create a post phase.
		if (body.sectionLocalSlot) {
			const auto first = std::ranges::find(body.post, 0u, &CommandListAction::branchLocalSlot);
			if (first == body.post.end())
				body.post.clear();
			else if (!namedList && std::ranges::find(first, body.post.end(), body.sectionLocalSlot,
				&CommandListAction::branchLocalSlot) == body.post.end())
				body.post.erase(body.post.begin(), first);
		}
		// Drop slots belonging to pre-only branches before any execution.
		if (localSlots) {
			std::vector<uint32_t> kept(localSlots + 1);
			uint32_t count = 0;
			for (auto &action : body.post) {
				if (!action.branchLocalSlot)
					continue;
				auto &slot = kept[action.branchLocalSlot];
				if (!slot)
					slot = ++count;
				action.branchLocalSlot = slot;
			}
			for (auto &action : body.pre)
				action.branchLocalSlot = kept[action.branchLocalSlot];
			body.sectionLocalSlot = kept[body.sectionLocalSlot];
		}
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
	~CpuListCallScope()
	{
		// An abort may skip declarations whose values a later post still needs.
		if (pending && !pending->empty()) {
			body.vm.localScopes[section].merge(*pending);
			body.vm.InvalidateLocalScopeBloom(section);
		}
		body.running = false;
	}

	void DeferLocals()
	{
		auto &scopes = body.vm.localScopes;
		if (scopes.empty() || scopes.back().empty())
			return;
		// Draw frames may inherit outer scopes. An abort can leave an open arm above this one.
		section = scopes.size() - 1;
		pending.emplace(std::move(scopes.back()));
		scopes.back().clear();
		body.vm.InvalidateLocalScopeBloom(section);
	}

	void BindLocal(const CommandListAction &action)
	{
		if (!pending || pending->empty() || !body.vm.branches.empty())
			return;
		auto name = MigotoCommandVmUtils::ExtractVariableName(action.key);
		if (!action.iniNamespace.empty())
			name = migoto::NamespacedVariable(name, action.iniNamespace);
		if (auto node = pending->extract(name)) {
			body.vm.localScopes[section].insert(std::move(node));
			body.vm.InvalidateLocalScopeBloom(section);
		}
	}

private:
	CommandListExecution &body;
	size_t section = 0;
	std::optional<std::unordered_map<std::wstring, double>> pending;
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

template<class Lists, class Body, class ExecutionFor, class Allow, class Apply, class Invoke, class Prepare = NoPreparedCpuAction>
bool RunResolvedPhasedCommandList(Lists &lists, Body &commands, bool post, const ExecutionFor &executionFor,
	const Allow &allow, const Apply &apply, unsigned depth, const Invoke &invoke, const Prepare &prepare = {},
	const DX12CommandListProxyStore *proxies = nullptr);

inline CommandListExecution CloneExecutionForReentry(const CommandListExecution &outer)
{
	CommandListExecution copy;
	copy.vm.call = outer.vm.call;
	copy.vm.callNumbers = outer.vm.callNumbers;
	copy.vm.huntingMode = outer.vm.huntingMode;
	copy.vm.initializing = outer.vm.initializing;
	copy.vm.resourceContext = outer.vm.resourceContext;
	copy.vm.resourceProperty = outer.vm.resourceProperty;
	copy.vm.boundProperty = outer.vm.boundProperty;
	copy.vm.textureFilter = outer.vm.textureFilter;
	copy.vm.targetTextureFilter = outer.vm.targetTextureFilter;
	copy.vm.targetPoolIndex = outer.vm.targetPoolIndex;
	copy.vm.rtDimension = outer.vm.rtDimension;
	copy.vm.iaProperty = outer.vm.iaProperty;
	copy.vm.scissor = outer.vm.scissor;
	copy.vm.shaderReflection = outer.vm.shaderReflection;
	copy.vm.layoutElement = outer.vm.layoutElement;
	copy.vm.targetIdentity = outer.vm.targetIdentity;
	copy.vm.regionHash = outer.vm.regionHash;
	copy.vm.outputProperty = outer.vm.outputProperty;
	copy.vm.hammingDistance = outer.vm.hammingDistance;
	copy.vm.resourceDeclared = outer.vm.resourceDeclared;
	copy.vm.shaderFilter = outer.vm.shaderFilter;
	copy.vm.drawHasOverride = outer.vm.drawHasOverride;
	copy.vm.pixelSrvProperty = outer.vm.pixelSrvProperty;
	copy.vm.drawContext = outer.vm.drawContext;
	copy.vm.localIniParams = outer.vm.localIniParams;
	copy.vm.localIniParamSlots = outer.vm.localIniParamSlots;
	copy.vm.computeDispatchSucceeded = outer.vm.computeDispatchSucceeded;
	copy.vm.PushLocalScope();
	return copy;
}

template<class Lists, class ExecutionFor, class Allow, class Apply, class Invoke, class Prepare = NoPreparedCpuAction>
bool RunPhasedCommandList(Lists &lists, const std::wstring &name, bool post, const ExecutionFor &executionFor,
	const Allow &allow, const Apply &apply, unsigned depth, const Invoke &invoke, const Prepare &prepare = {},
	const DX12CommandListProxyStore *proxies = nullptr)
{
	if (depth >= MaxCommandListDepth)
		return true;
	const auto &store = proxies ? *proxies : DX12CommandListProxyStore::Instance();
	const auto resolved = store.ResolveLower(name);
	if (!allow(resolved))
		return true;
	const auto it = lists.find(resolved);
	if (it == lists.end())
		return true;
	return RunResolvedPhasedCommandList(lists, it->second, post, executionFor, allow, apply, depth, invoke, prepare, proxies);
}

// PSO roots are already linked. Child calls keep the usual depth and scope checks.
template<class Lists, class Body, class ExecutionFor, class Allow, class Apply, class Invoke, class Prepare>
bool RunResolvedPhasedCommandList(Lists &lists, Body &commands, bool post, const ExecutionFor &executionFor,
	const Allow &allow, const Apply &apply, unsigned depth, const Invoke &invoke, const Prepare &prepare,
	const DX12CommandListProxyStore *proxies)
{
	if (depth >= MaxCommandListDepth)
		return true;
	const auto &actions = post ? commands.post : commands.pre;
	if (actions.empty())
		return true;
	if (!post && DX12ProfilingHud::IsEnabled() && !commands.sectionName.empty()) {
		if (MigotoIniCommandListUtils::StartsWithI(commands.sectionName, L"ShaderOverride") ||
			MigotoIniCommandListUtils::StartsWithI(commands.sectionName, L"ShaderRegex")) {
			DX12ProfilingHud::AddModOpShaderOverride();
		} else if (IsCpuCustomShader(commands.sectionName)) {
			DX12ProfilingHud::AddModOpCustomShader();
		} else if (MigotoIniCommandListUtils::StartsWithI(commands.sectionName, L"CommandList") ||
			MigotoIniCommandListUtils::StartsWithI(commands.sectionName, L"BuiltInCommandList")) {
			DX12ProfilingHud::AddModOpCommandList();
		}
	}
	DX12CommandListProfileScope listProfileScope(commands.sectionName, post);
	const bool profileCommands = DX12ProfilingHud::IsCommandProfilingActive();
	auto &outerBody = executionFor(commands);
	std::unique_ptr<CommandListExecution> reentrantStorage;
	if (outerBody.running)
		reentrantStorage = std::make_unique<CommandListExecution>(CloneExecutionForReentry(outerBody));
	auto &body = reentrantStorage ? *reentrantStorage : outerBody;
	CpuListCallScope executing(body);
	body.vm.UnwindBranches();
	if (post)
		body.branchLocals.BeginPost(body.vm, commands);
	else {
		body.branchLocals.Clear();
		// Repeated calls keep local values, but their names become visible
		// only at the declaration, including in their own initializer.
		if (commands.hasLateLocals)
			executing.DeferLocals();
	}
	const auto abortPhase = [&] {
		if (!post)
			body.branchLocals.SaveOpen(body.vm);
		return false;
	};
	auto bindPrepare = [&]() {
		if constexpr (requires { prepare.Bind(commands, post); })
			return prepare.Bind(commands, post);
		else
			return [&](MigotoCommandVmUtils::State &vm, size_t &index, const CommandListAction &action) {
				return prepare(commands, post, vm, index, action);
			};
	};
	auto runPrepared = bindPrepare();
	for (size_t index = 0; index < actions.size(); ++index) {
		const auto &action = actions[index];
		if (body.branchLocals.HandleAction(body.vm, action, post))
			continue;
		LARGE_INTEGER cmdStart{};
		if (action.kind == CommandListActionKind::ControlFlow) {
			if (profileCommands)
				QueryPerformanceCounter(&cmdStart);
			if (!runPrepared(body.vm, index, action))
				body.vm.ApplyControlFlow(action.rawLine.empty() ? action.key : action.rawLine, action.iniNamespace);
			if (profileCommands) {
				DX12ProfilingHud::RecordCommandSample(commands.sectionName,
					action.rawLine.empty() ? action.key : action.rawLine,
					DX12ProfilingHud::ElapsedUs(cmdStart), post);
			}
			continue;
		}
		if (!body.vm.Active())
			continue;
		if (action.kind == CommandListActionKind::LocalVariableAssignment)
			executing.BindLocal(action);
		if (profileCommands)
			QueryPerformanceCounter(&cmdStart);
		if (runPrepared(body.vm, index, action)) {
			if (profileCommands) {
				DX12ProfilingHud::RecordCommandSample(commands.sectionName,
					action.rawLine.empty() ? action.key : action.rawLine,
					DX12ProfilingHud::ElapsedUs(cmdStart), post);
			}
			continue;
		}
		if (action.kind == CommandListActionKind::HandlingAbort) {
			if (profileCommands) {
				DX12ProfilingHud::RecordCommandSample(commands.sectionName,
					action.rawLine.empty() ? action.key : action.rawLine,
					DX12ProfilingHud::ElapsedUs(cmdStart), post);
			}
			return abortPhase();
		}
		if (action.kind == CommandListActionKind::Run) {
			const auto run = [&](bool childPost) {
				return RunPhasedCommandList(lists, action.commandList, childPost, executionFor, allow, apply, depth + 1, invoke, prepare, proxies);
			};
			const bool ok = invoke(action, post, run, body.vm);
			if (profileCommands) {
				DX12ProfilingHud::RecordCommandSample(commands.sectionName,
					action.rawLine.empty() ? action.key : action.rawLine,
					DX12ProfilingHud::ElapsedUs(cmdStart), post);
			}
			if (!ok)
				return abortPhase();
		} else {
			bool ok = true;
			if constexpr (std::is_same_v<decltype(apply(body.vm, action)), bool>) {
				ok = apply(body.vm, action);
			} else {
				apply(body.vm, action);
			}
			if (profileCommands) {
				DX12ProfilingHud::RecordCommandSample(commands.sectionName,
					action.rawLine.empty() ? action.key : action.rawLine,
					DX12ProfilingHud::ElapsedUs(cmdStart), post);
			}
			if (!ok)
				return abortPhase();
		}
	}
	return true;
}

template<class Allow, class Apply, class Invoke = RunNamedCpuChild>
bool RunCpuCommandPhase(CpuCommandLists &lists, const std::wstring &name, bool post,
	const Allow &allow, const Apply &apply, unsigned depth = 0, const Invoke &invoke = {},
	const DX12CommandListProxyStore *proxies = nullptr)
{
	return RunPhasedCommandList(lists, name, post, [](CpuCommandList &list) -> CommandListExecution & {
		return list;
	}, allow, apply, depth, invoke, NoPreparedCpuAction{}, proxies);
}

} // namespace Bunny

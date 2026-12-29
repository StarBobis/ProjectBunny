#include "IniLogicalExpression.h"
#include "IniCommandListPhases.h"
#include "ComScope.h"
#include "PngColorSpace.h"
#include "ExpressionFunctions.h"
#include "IniExpressionNumbers.h"
#include "IniVariableNames.h"
#include "IniBitwise.h"
#include "IniDrawArguments.h"
#include "IniClearValues.h"
#include "IniStoreIndex.h"
#include "IniBufferRegion.h"
#include "IniRingPool.h"
#include "IniFifoPool.h"
#include "IaBufferElementCount.h"
#include "IniUnaryMath.h"
// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"

#include "CommandList.h"
#include "SlotCache.h"
#include "ResourcePropertyResult.h"
#include "IniShaderStage.h"
#include <type_traits>

#include <DDSTextureLoader.h>
#include <WICTextureLoader.h>
#include <algorithm>
#include <cerrno>
#include <cfenv>
#include <charconv>
#include <clocale>
#include <iterator>
#include <map>
#include <cstring>
#include <optional>
#include <type_traits>
#include <sstream>
#include <string_view>
#include <typeinfo>
#include <utility>
#include <cmath>
#include <wrl/client.h>
#include "HackerDevice.h"
#include "ShaderBindings.h"
#include "ShaderFilter.h"
#include "HackerContext.h"
#include "McpAgent.h"
#include "McpProvenance.h"
#include "Override.h"
#include "D3D11Wrapper.h"
#include "IniHandler.h"
#include "profiling.h"
#include "Hunting.h"
#include "cursor.h"
#include "bounded_path_format.h"
#include "DxbcContainerValidation.h"

#include <D3DCompiler.h>

CustomResources customResources;
CustomResourcePools customResourcePools;
CustomShaders customShaders;
std::unordered_map<std::wstring, std::shared_ptr<ResourceFilter>> resourceFilters;
ExplicitCommandListSections explicitCommandListSections;
CommandListVariables command_list_globals;
std::vector<CommandListVariable*> persistent_variables;
std::vector<CommandList*> registered_command_lists;

const ResourceFilter& ResourceFilter::Resolve() const
{
    const auto* current = this;
    while (current->source)
        current = current->source.get();
    return *current;
}

bool ResourceFilter::SetSource(const std::shared_ptr<ResourceFilter>& filter)
{
    auto root = filter;
    while (root && root->source)
        root = root->source;
    if (root.get() == this)
        return false;
    source = std::move(root);
    return true;
}

std::shared_ptr<ResourceFilter> FindResourceFilter(std::wstring name, const std::wstring* ini_namespace)
{
    if (name.size() < 7 || _wcsnicmp(name.c_str(), L"filter", 6))
        return {};
    std::transform(name.begin(), name.end(), name.begin(), ::towlower);
    std::wstring qualified;
    if (ini_namespace && get_namespaced_section_name_lower(&name, ini_namespace, &qualified)) {
        const auto local = resourceFilters.find(qualified);
        if (local != resourceFilters.end())
            return local->second;
    }
    const auto global = resourceFilters.find(name);
    return global == resourceFilters.end() ? nullptr : global->second;
}
std::unordered_set<CommandList*> command_lists_profiling;
std::unordered_set<CommandListCommand*> command_lists_cmd_profiling;
std::vector<std::shared_ptr<CommandList>> dynamically_allocated_command_lists;


// Adds consistent "3DMigoto" prefix to frame analysis log with appropriate
// level of indentation for the current recursion level. Using a
// macro instead of a function for this to concatenate static strings:
#define COMMAND_LIST_LOG(state, fmt, ...) \
	do { \
		(state)->mHackerContext->FrameAnalysisLog("3DMigoto%*s " fmt, state->recursion + state->extra_indent, "", __VA_ARGS__); \
	} while (0)

struct command_list_profiling_state {
    LARGE_INTEGER list_start_time{}, cmd_start_time{}, saved_recursive_time{};
    Profiling::CollectionToken list_collection, cmd_collection;
    bool list_started = false, cmd_started = false;
};

static inline void profile_command_list_start(CommandList* list, CommandListState* state,
    command_list_profiling_state* sample)
{
    const auto mode = Profiling::mode.load(std::memory_order_relaxed);
    if (mode != Profiling::Mode::SUMMARY && mode != Profiling::Mode::TOP_COMMAND_LISTS) return;
    CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
    sample->list_collection = Profiling::GetCollectionToken();
    if (list->profiling_generation.lock() != sample->list_collection) {
        command_lists_profiling.insert(list);
        list->profiling_generation = sample->list_collection;
        list->time_spent_inclusive.QuadPart = list->time_spent_exclusive.QuadPart = 0;
        list->executions = 0;
    }
    sample->saved_recursive_time = state->profiling_time_recursive;
    state->profiling_time_recursive.QuadPart = 0;
    sample->list_started = true;
    QueryPerformanceCounter(&sample->list_start_time);
}

static inline void profile_command_list_end(CommandList* list, CommandListState* state,
    command_list_profiling_state* sample)
{
    if (!sample->list_started) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const auto duration = now.QuadPart - sample->list_start_time.QuadPart;
    const auto recursive = state->profiling_time_recursive.QuadPart;
    state->profiling_time_recursive.QuadPart = sample->saved_recursive_time.QuadPart + duration;
    CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
    if (!Profiling::IsCurrentCollection(sample->list_collection)) return;
    list->time_spent_inclusive.QuadPart += duration;
    list->time_spent_exclusive.QuadPart += duration - recursive;
    ++list->executions;
}

static inline void profile_command_list_cmd_start(CommandListCommand* command,
    command_list_profiling_state* sample)
{
    sample->cmd_started = false;
    if (Profiling::mode.load(std::memory_order_relaxed) != Profiling::Mode::TOP_COMMANDS) return;
    CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
    sample->cmd_collection = Profiling::GetCollectionToken();
    if (command->profiling_generation.lock() != sample->cmd_collection) {
        command_lists_cmd_profiling.insert(command);
        command->profiling_generation = sample->cmd_collection;
        command->pre_time_spent.QuadPart = command->post_time_spent.QuadPart = 0;
        command->pre_executions = command->post_executions = 0;
    }
    sample->cmd_started = true;
    QueryPerformanceCounter(&sample->cmd_start_time);
}

static inline void profile_command_list_cmd_end(CommandListCommand* command, CommandListState* state,
    command_list_profiling_state* sample)
{
    if (!sample->cmd_started) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
    if (!Profiling::IsCurrentCollection(sample->cmd_collection)) return;
    if (state->post) {
        command->post_time_spent.QuadPart += now.QuadPart - sample->cmd_start_time.QuadPart;
        ++command->post_executions;
    } else {
        command->pre_time_spent.QuadPart += now.QuadPart - sample->cmd_start_time.QuadPart;
        ++command->pre_executions;
    }
}

class CommandListDepthScope {
    unsigned& depth;
public:
    explicit CommandListDepthScope(unsigned& value) : depth(value) { ++depth; }
    ~CommandListDepthScope() { --depth; }
};

struct EarlyDrawGate {
	const IfCommand* outer = nullptr;
	const float* condition = nullptr;
	const CommandList* body = nullptr;
	const CommandList::Commands::value_type* body_data = nullptr;
	size_t body_size = 0;
	CommandList::Commands on_miss;
};

namespace {
bool DrawHasConfiguredOverride(CommandListState* state);
void RunCommand(CommandListCommand* command, CommandListState* state);
}

static bool DrawGateDiagnosticsEnabled()
{
	return G->profile_draw_gate.load(std::memory_order_relaxed) &&
		Profiling::mode.load(std::memory_order_relaxed) == Profiling::Mode::SUMMARY;
}

static bool RunEarlyDrawGate(const EarlyDrawGate* gate, CommandList* list, CommandListState* state)
{
	if (!gate || state->aborted || !state->call_info || !*gate->condition ||
		state->post != list->post || state->command_list_depth >= MAX_COMMAND_LIST_RECURSION - 1 ||
		!G->draw_gate_early_reject.load(std::memory_order_relaxed) || !G->ModRuntimeOptimizationsEnabled() ||
		G->analyse_frame || gLogDebug)
		return false;
	const auto mode = Profiling::mode.load(std::memory_order_relaxed);
	if (mode == Profiling::Mode::TOP_COMMANDS || mode == Profiling::Mode::TOP_COMMAND_LISTS ||
		list->commands.size() != 1 || list->commands.front().get() != gate->outer)
		return false;
	const auto& body = state->post ? gate->outer->true_commands_post : gate->outer->true_commands_pre;
	if (body.get() != gate->body || body->commands.data() != gate->body_data || body->commands.size() != gate->body_size ||
		DrawHasConfiguredOverride(state))
		return false;

	// The false child is empty. Keep the enclosing branch depth and execute
	// the remaining body commands at their original phase and in source order.
	CommandListDepthScope depth(state->command_list_depth);
	++state->extra_indent;
	for (const auto& command : gate->on_miss) {
		if (state->aborted) break;
		RunCommand(command.get(), state);
	}
	--state->extra_indent;
	return true;
}

static inline void RunListCommands(CommandList* list, CommandListState* state, command_list_profiling_state* sample)
{
	auto& commands = list->commands;
	auto& optimized = list->literal_optimized_commands;
	auto& executable = !optimized.empty() && list->literal_source_data == commands.data() &&
		list->literal_source_size == commands.size() && G->ModRuntimeOptimizationsEnabled() &&
		!G->analyse_frame && !gLogDebug && Profiling::mode != Profiling::Mode::TOP_COMMANDS ? optimized : commands;
	for (auto& command : executable) {
		if (state->aborted) break;
		profile_command_list_cmd_start(command.get(), sample);
		RunCommand(command.get(), state);
		profile_command_list_cmd_end(command.get(), state, sample);
	}
}

static void RunListWithEarlyDrawGate(CommandList* list, CommandListState* state, command_list_profiling_state* sample)
{
	const auto* gate = list->early_draw_gate.get();
	if (!DrawGateDiagnosticsEnabled()) {
		if (!RunEarlyDrawGate(gate, list, state))
			RunListCommands(list, state, sample);
		return;
	}
	Profiling::State entry;
	if (!state->aborted && state->call_info && *gate->condition && state->post == list->post)
		Profiling::start(&entry);
	const bool early_miss = RunEarlyDrawGate(gate, list, state);
	if (!early_miss)
		RunListCommands(list, state, sample);
	if (entry.started && state->call_info && state->call_info->override_candidate == DrawOverrideCandidate::Miss)
		Profiling::end(&entry, list->post ? &Profiling::draw_gate_post_entry_miss : &Profiling::draw_gate_pre_entry_miss,
			true, early_miss);
}

static void _RunResolvedCommandList(CommandList *command_list, CommandListState *state, bool recursive)
{
	command_list_profiling_state profiling_state;

	if (state->command_list_depth >= MAX_COMMAND_LIST_RECURSION) {
		LogOverlayW(LOG_WARNING, L"Command list recursion limit exceeded! Circular reference?\n - [%ls]\n", command_list->ini_section.c_str());
		return;
	}

	if (command_list->commands.empty())
		return;

	// The legacy false branch still enters an empty sub-list. Keep the
	// dispatcher near the depth limit and when collecting detailed counts.
	if (command_list->empty_if_false && *command_list->empty_if_false == 0.0f &&
		state->command_list_depth < MAX_COMMAND_LIST_RECURSION - 1 &&
		G->ModRuntimeOptimizationsEnabled() && !G->analyse_frame && !gLogDebug) {
		const auto mode = Profiling::mode.load(std::memory_order_relaxed);
		if (mode != Profiling::Mode::TOP_COMMAND_LISTS && mode != Profiling::Mode::TOP_COMMANDS)
			return;
	}

	CommandListDepthScope call_depth(state->command_list_depth);

	if (recursive) {
		COMMAND_LIST_LOG(state, "%s {\n", state->post ? "post" : "pre");
		state->recursion++;
	}

	profile_command_list_start(command_list, state, &profiling_state);

	if (command_list->early_draw_gate)
		RunListWithEarlyDrawGate(command_list, state, &profiling_state);
	else
		RunListCommands(command_list, state, &profiling_state);

	profile_command_list_end(command_list, state, &profiling_state);

	if (recursive) {
		state->recursion--;
		COMMAND_LIST_LOG(state, "}\n");
	}
}

static void _RunCommandList(CommandList *command_list, CommandListState *state, bool recursive=true)
{
	_RunResolvedCommandList(command_list->ResolveCommandList(), state, recursive);
}

static void UpdateInputLayout(const wchar_t* ini_section, CommandListState* state)
{
	// Always consume this invocation's overrides, including null/native layouts.
	std::vector<InputLayoutElementOverride> overrides;
	overrides.swap(state->input_layout_overrides);
	Microsoft::WRL::ComPtr<ID3D11InputLayout> bound;
	state->mHackerContext->IAGetInputLayout(bound.GetAddressOf());
	if (!bound)
		return;
	Microsoft::WRL::ComPtr<HackerInputLayout> current;
	if (FAILED(bound->QueryInterface(__uuidof(HackerInputLayout),
		reinterpret_cast<void**>(current.GetAddressOf()))))
		return; // Native layouts have no recoverable signature/descriptor metadata.
	if (!current->GetShaderSignature() || !current->GetShaderSignatureSize())
		return;

	std::vector<D3D11_INPUT_ELEMENT_DESC> elements(current->GetElements(),
		current->GetElements() + current->GetElementCount());
	const auto applied = migoto::ApplyInputLayoutOverrides(elements, overrides);
	if (applied == migoto::InputLayoutResult::InvalidOffset)
		LogOverlayW(LOG_WARNING, L"InputLayout offset adjustment out of range\n - [%ls]\n", ini_section);
	if (applied != migoto::InputLayoutResult::Matched)
		return;
	Microsoft::WRL::ComPtr<ID3D11InputLayout> created;
	const HRESULT result = state->mHackerDevice->CreateCustomInputLayout(elements.data(),
		static_cast<UINT>(elements.size()), current->GetShaderSignature(), current->GetShaderSignatureSize(),
		created.GetAddressOf());
	Microsoft::WRL::ComPtr<HackerInputLayout> wrapped;
	if (FAILED(result) || !created || FAILED(created->QueryInterface(__uuidof(HackerInputLayout),
		reinterpret_cast<void**>(wrapped.GetAddressOf())))) {
		LogOverlayW(LOG_WARNING, L"Failed to create modified InputLayout\n - [%ls]\n", ini_section);
		return;
	}
	state->mHackerContext->DeferInputLayoutOverride(wrapped.Detach());
}

static void CommandListFlushState(CommandListState *state)
{
	D3D11_MAPPED_SUBRESOURCE mappedResource;
	HRESULT hr;

	if (state->update_params && state->mHackerDevice->mIniTexture) {
		Profiling::Sample sample(Profiling::iniparams_upload_overhead, false);
		hr = state->mOrigContext1->Map(state->mHackerDevice->mIniTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (FAILED(hr)) {
			LogInfo("CommandListFlushState: Map failed\n");
			return;
		}
		memcpy(mappedResource.pData, G->iniParams.data(), sizeof(DirectX::XMFLOAT4) * G->iniParams.size());
		state->mOrigContext1->Unmap(state->mHackerDevice->mIniTexture, 0);
		state->update_params = false;
		Profiling::iniparams_updates++;
	}
}

static void EnableCommandSlotCache(CommandListState& state, std::unique_ptr<SlotCache>& owner)
{
    if (G->ModRuntimeOptimizationsEnabled() && !G->analyse_frame && !gLogDebug &&
        Profiling::mode.load(std::memory_order_relaxed) != Profiling::Mode::TOP_COMMANDS &&
        state.mOrigContext1 && (!owner || SlotCache::CanUseContext(state.mOrigContext1))) {
        state.slot_cache_owner = &owner;
        state.slot_cache = owner.get();
    } else if (owner) {
        owner->Barrier();
    }
}

static void RunCommandListComplete(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		DrawCallInfo *call_info,
		ID3D11Resource **resource,
		ID3D11View *view,
		bool post, std::unique_ptr<SlotCache>* shared_cache = nullptr)
{
	CommandList* resolved = command_list->ResolveCommandList();
	if (resolved->commands.empty() && G->ModRuntimeOptimizationsEnabled())
		return;

	if (mHackerContext)
		mHackerContext->EnsureIniParams();
	CommandListState state;
	state.mHackerDevice = mHackerDevice;
	state.mHackerContext = mHackerContext;
	state.mOrigDevice1 = mHackerDevice->GetPassThroughOrigDevice1();
	state.mOrigContext1 = mHackerContext->GetPassThroughOrigContext1();
	std::unique_ptr<SlotCache> local_cache;
	auto& owner = shared_cache ? *shared_cache : local_cache;
	EnableCommandSlotCache(state, owner);
	SlotCacheRunScope active_cache(state.mOrigContext1, &owner, !shared_cache);

	state.call_info = call_info;
	state.resource = resource;
	state.view = view;
	state.post = post;

	_RunResolvedCommandList(resolved, &state, true);
	// Commands collect changes during execution. BeforeDraw applies the deferred
	// result after all native-draw pre command lists have completed.
	if (!post && !state.input_layout_overrides.empty())
		UpdateInputLayout(command_list->ini_section.c_str(), &state);
	CommandListFlushState(&state);
}

void RunCommandListInScope(HackerDevice* device, HackerContext* context, CommandList* list,
    DrawCallInfo* call, bool post, std::unique_ptr<SlotCache>& cache)
{
    auto** resource = call ? reinterpret_cast<ID3D11Resource**>(call->indirect_buffer) : nullptr;
    RunCommandListComplete(device, context, list, call, resource, nullptr, post, &cache);
}

void RunCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		DrawCallInfo *call_info,
		bool post)
{
	ID3D11Resource **resource = NULL;
	if (call_info)
		resource = (ID3D11Resource**)call_info->indirect_buffer;

	RunCommandListComplete(mHackerDevice, mHackerContext, command_list,
		call_info, resource, NULL, post);
}

void RunResourceCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		ID3D11Resource **resource,
		bool post)
{
	RunCommandListComplete(mHackerDevice, mHackerContext, command_list,
			NULL, resource, NULL, post);
}

void RunViewCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		ID3D11View *view,
		bool post)
{
	ID3D11Resource *res = NULL;

	if (view)
		view->GetResource(&res);

	RunCommandListComplete(mHackerDevice, mHackerContext, command_list,
			NULL, &res, view, post);

	if (res)
		res->Release();
}


static void MergeDirectTextureChecks(CommandList* command_list);
static void PrepareScalarGuardsAndLiteralBatches();

static const float* FindEmptyListGuard(const CommandList &list)
{
	if (list.runtime_populated || list.commands.size() != 1)
		return nullptr;

	const auto* branch = dynamic_cast<const IfCommand*>(list.commands.front().get());
	if (!branch || !branch->false_commands_pre->noop() || !branch->false_commands_post->noop())
		return nullptr;

	const auto* guard = dynamic_cast<const CommandListOperand*>(branch->expression.evaluatable.get());
	return guard && guard->type == ParamOverrideType::VARIABLE ? guard->var_ftarget : nullptr;
}
static void GetShaderResourcesBatch(CommandListState* state, wchar_t stage, UINT first, UINT count,
		ID3D11ShaderResourceView** views);
static void GetCommandShaderResources(CommandListState* state, wchar_t stage, UINT first, UINT count,
        ID3D11ShaderResourceView** views);

void optimise_command_lists(HackerDevice *device)
{
	bool making_progress;
	bool ignore_cto_pre, ignore_cto_post;
	size_t i;
	CommandList::Commands::iterator new_end;
	DWORD start;

	LogInfo("Optimising command lists...\n");
	start = GetTickCount();

	for (CommandList *command_list : registered_command_lists) {
		for (i = 0; i < command_list->commands.size(); i++)
			command_list->commands[i]->optimise(device);
	}

	do {
		making_progress = false;
		ignore_cto_pre = true;
		ignore_cto_post = true;

		// If all TextureOverride sections have empty command lists of
		// either pre or post, we can treat checktextureoverride as a
		// noop. This is intended to catch the case where we only have
		// "pre" commands in the TextureOverride sections to optimise
		// out the implicit "post checktextureoverride" commands, as
		// these can add up if they are used on very common shaders
		// (e.g. in DOAXVV this can easily save 0.2fps on a 4GHz CPU,
		// more on a slower CPU since this command is used in the
		// shadow map shaders)
		//
		// FIXME: This should itself ignore any checktextureoverrides
		// inside these command lists
		for (auto &tolkv : G->mTextureOverrideMap) {
			for (TextureOverride &to : tolkv.second) {
				ignore_cto_pre = ignore_cto_pre && to.command_list.noop();
				ignore_cto_post = ignore_cto_post && to.post_command_list.noop();
			}
		}
		for (auto &tof : G->mFuzzyTextureOverrides) {
			ignore_cto_pre = ignore_cto_pre && tof->texture_override->command_list.noop();
			ignore_cto_post = ignore_cto_post && tof->texture_override->post_command_list.noop();
		}

		// Go through each registered command list and remove any
		// commands that are noops to eliminate the runtime overhead of
		// processing these
		for (CommandList *command_list : registered_command_lists) {
			for (i = 0; i < command_list->commands.size(); ) {
				if (command_list->commands[i]->noop(command_list->post, ignore_cto_pre, ignore_cto_post)) {
					LogInfo("Optimised out %s %S\n",
							command_list->post ? "post" : "pre",
							command_list->commands[i]->ini_line.c_str());
					command_list->commands.erase(command_list->commands.begin() + i);
					making_progress = true;
					continue;
				}
				i++;
			}
		}

		// TODO: Merge adjacent commands if possible, e.g. all the
		// commands in BuiltInCommandListUnbindAllRenderTargets would
		// be good candidates to merge into a single command. We could
		// add a special command for that particular case, but would be
		// nice if this sort of thing worked more generally.
	} while (making_progress);

	for (CommandList* command_list : registered_command_lists) {
		if (G->auto_check_texture_slots.empty()) {
			if (G->ModRuntimeOptimizationsEnabled())
				MergeDirectTextureChecks(command_list);
		} else {
			MergeAutoCheckTextureOverrides(command_list);
		}
	}

	BuildAutoCheckSlotCoverage();

	for (CommandList* command_list : registered_command_lists)
		merge_shader_resource_batches(command_list);

	PrepareScalarGuardsAndLiteralBatches();

	for (auto &entry : explicitCommandListSections) {
		auto &section = entry.second;
		section.command_list.empty_if_false = FindEmptyListGuard(section.command_list);
		section.post_command_list.empty_if_false = FindEmptyListGuard(section.post_command_list);
	}

	Profiling::update_cto_warning(!ignore_cto_post);

	LogInfo("Command List Optimiser finished after %ums\n", GetTickCount() - start);
	registered_command_lists.clear();
	dynamically_allocated_command_lists.clear();
}

static bool AddCommandToList(CommandListCommand *command,
		CommandList *explicit_command_list,
		CommandList *sensible_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wchar_t *section,
		const wchar_t *key, wstring *val)
{
	if (section && key) {
		command->ini_line = L"[" + wstring(section) + L"] " + wstring(key);
		if (val)
			command->ini_line += L" = " + *val;
	}

	if (explicit_command_list) {
		// User explicitly specified "pre" or "post", so only add the
		// command to that list
		explicit_command_list->commands.push_back(std::shared_ptr<CommandListCommand>(command));
	} else if (sensible_command_list) {
		// User did not specify which command list to add it to, but
		// the command they specified has a sensible default, so add it
		// to that list:
		sensible_command_list->commands.push_back(std::shared_ptr<CommandListCommand>(command));
	} else {
		// The command's default is to add it to both lists (e.g. the
		// checktextureoverride directive will call command lists in
		// another ini section with both pre and post lists, so the
		// principal of least unexpected behaviour says we add it to
		// both so that both those command lists will be called)
		//
		// Using a std::shared_ptr here to handle adding the same
		// pointer to two lists and have it garbage collected only once
		// both are destroyed:
		std::shared_ptr<CommandListCommand> p(command);
		pre_command_list->commands.push_back(p);
		if (post_command_list)
			post_command_list->commands.push_back(p);
	}

	return true;
}

int find_local_variable(const wstring& name, CommandListScope* scope, CommandListVariable** var)
{
	CommandListScope::iterator it;

	if (!scope)
		return false;

	if (name.length() < 2 || name[0] != L'$')
		return false;

	for (it = scope->begin(); it != scope->end(); it++) {
		auto match = it->find(name);
		if (match != it->end()) {
			*var = match->second;
			return true;
		}
	}

	return false;
}

bool declare_local_variable(const wchar_t* section, wstring& name,
	CommandList* pre_command_list, const wstring* ini_namespace)
{
	CommandListVariable* var = NULL;

	if (!valid_variable_name(name)) {
		LogOverlayW(LOG_WARNING, L"Illegal local variable name:  \"%ls\"\n - [%ls]\n", name.c_str(), section);
		return false;
	}

	if (find_local_variable(name, pre_command_list->scope, &var)) {
		// Could allow this at different scope levels, but... no.
		// You can declare local variables of the same name in
		// independent scopes (if {local $tmp} else {local $tmp}), but
		// we won't allow masking a local variable from a parent scope,
		// because that's usually a bug. Choose a different name son.
		LogOverlayW(LOG_WARNING, L"Illegal redeclaration of local variable \"%ls\"\n - [%ls]\n", name.c_str(), section);
		return false;
	}

	if (parse_command_list_var_name(name, ini_namespace, &var)) {
		// Not making this fatal since this could clash between say a
		// global in the d3dx.ini and a local variable in another ini.
		// Just issue a notice in hunting mode and carry on.
		LogOverlayW(LOG_NOTICE, L"Local \"%ls\" masks a global variable with the same name\n - [%ls]\n", name.c_str(), section);
	}

	pre_command_list->static_vars.emplace_front(name, 0.0f, VariableFlags::NONE);
	pre_command_list->scope->front()[name] = &pre_command_list->static_vars.front();

	return true;
}

static bool ParseCheckTextureOverride(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	int ret;

	CheckTextureOverrideCommand *operation = new CheckTextureOverrideCommand();

	// Parse value as consistent with texture filtering and resource copying
	ret = operation->target.ParseTarget(val->c_str(), true, ini_namespace, pre_command_list->scope, true, true);
    if (ret && operation->target.type == ResourceCopyTargetType::POOL && !operation->target.IsRange()) ret = false;
	if (ret) {
		// If the user indicated an explicit command list we will run the pre
		// and post lists of the target list together.
		if (explicit_command_list)
			operation->run_pre_and_post_together = true;
		else if (post_command_list)
			G->implicit_post_checktextureoverride_used = true;

		return AddCommandToList(operation, explicit_command_list, NULL, pre_command_list, post_command_list, section, key, val);
	}

	delete operation;
	return false;
}

static bool ParseResetPerFrameLimits(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	CustomResources::iterator res;
	CustomShaders::iterator shader;
	wstring namespaced_section;

	ResetPerFrameLimitsCommand *operation = new ResetPerFrameLimitsCommand();

	if (!wcsncmp(val->c_str(), L"resource", 8)) {
		wstring resource_id(val->c_str());

		res = customResources.end();
		if (get_namespaced_section_name_lower(&resource_id, ini_namespace, &namespaced_section))
			res = customResources.find(namespaced_section);
		if (res == customResources.end())
			res = customResources.find(resource_id);
		if (res == customResources.end())
			goto bail;

		operation->resource = &res->second;
	}

	if (!wcsncmp(val->c_str(), L"customshader", 12) || !wcsncmp(val->c_str(), L"builtincustomshader", 19)) {
		wstring shader_id(val->c_str());

		shader = customShaders.end();
		if (get_namespaced_section_name_lower(&shader_id, ini_namespace, &namespaced_section))
			shader = customShaders.find(namespaced_section);
		if (shader == customShaders.end())
			shader = customShaders.find(shader_id);
		if (shader == customShaders.end())
			goto bail;

		operation->shader = &shader->second;
	}

	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static bool ParseClearView(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	wistringstream token_stream(*val);
	wstring token;
	unsigned idx = 0;

	ClearViewCommand *operation = new ClearViewCommand();

	while (getline(token_stream, token, L' ')) {
		if (operation->target.type == ResourceCopyTargetType::INVALID) {
			if (operation->target.ParseTarget(token.c_str(), true, ini_namespace, pre_command_list->scope))
				continue;
		}

		if (idx < 4 && migoto::ReadClearValue(token, operation->fval[idx], operation->uval[idx], operation->clear_uav_uint)) {
			++idx;
			continue;
		}
		if (!wcscmp(token.c_str(), L"int")) {
			operation->clear_uav_uint = true;
			continue;
		}
		if (!wcscmp(token.c_str(), L"depth")) {
			operation->clear_depth = true;
			continue;
		}
		if (!wcscmp(token.c_str(), L"stencil")) {
			operation->clear_stencil = true;
			continue;
		}

		goto bail;
	}

	if (operation->target.type == ResourceCopyTargetType::INVALID)
		goto bail;

	// Use the first value specified as the depth value when clearing a
	// DSV, and the second as the stencil value, unless we are only
	// clearing the stencil side, in which case use the first:
	operation->dsv_depth = operation->fval[0];
	operation->dsv_stencil = operation->uval[1];
	if (operation->clear_stencil && !operation->clear_depth)
		operation->dsv_stencil = operation->uval[0];

	// Propagate the final specified value to the remaining channels. This
	// allows a single value to be specified to clear all channels in RTVs
	// and UAVs. Note that this is done after noting the DSV values because
	// we never want to propagate the depth value to the stencil value:
	migoto::FinishClearValues(idx, operation->fval, operation->uval);

	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}


static bool ParseRunShader(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	RunCustomShaderCommand *operation = new RunCustomShaderCommand();
	CustomShaders::iterator shader;
	wstring namespaced_section;

	// Value should already have been transformed to lower case from
	// ParseCommandList, so our keys will be consistent in the
	// unordered_map:
	wstring shader_id(val->c_str());

	shader = customShaders.end();
	if (get_namespaced_section_name_lower(&shader_id, ini_namespace, &namespaced_section))
		shader = customShaders.find(namespaced_section);
	if (shader == customShaders.end())
		shader = customShaders.find(shader_id);
	if (shader == customShaders.end())
		goto bail;

	operation->custom_shader = &shader->second;
	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static ExplicitCommandListSection* FindExplicitCommandListSection(const wchar_t* val, const wstring* ini_namespace)
{
	ExplicitCommandListSections::iterator it;

	wstring namespaced_section;

	// We need value in lower case so our keys will be consistent in the
	// unordered_map. ParseCommandList will have already done this, but the
	// Key/Preset parsing code will not have, and rather than require it to
	// we do it here:
	wstring section_id(val);
	std::transform(section_id.begin(), section_id.end(), section_id.begin(), ::towlower);

	it = explicitCommandListSections.end();
	if (get_namespaced_section_name_lower(&section_id, ini_namespace, &namespaced_section))
		it = explicitCommandListSections.find(namespaced_section);
	if (it == explicitCommandListSections.end())
		it = explicitCommandListSections.find(section_id);
	if (it == explicitCommandListSections.end())
		return nullptr;

	return &it->second;
}

bool ParseRunExplicitCommandList(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	RunExplicitCommandList *operation = new RunExplicitCommandList();

	operation->command_list_section = FindExplicitCommandListSection(val->c_str(), ini_namespace);

	if (!operation->command_list_section)
		goto bail;

	// If the user indicated an explicit command list we will run the pre
	// and post lists of the target list together. This tends to make
	// things a little less surprising for "post run = CommandListFoo"
	if (explicit_command_list)
		operation->run_pre_and_post_together = true;

	return AddCommandToList(operation, explicit_command_list, NULL, pre_command_list, post_command_list, section, key, val);

bail:
	delete operation;
	return false;
}

bool ParseCopyCommandListCommand(const wchar_t* section,
    const wchar_t* key, wstring* val, CommandList* explicit_command_list,
    CommandList* pre_command_list, CommandList* post_command_list, const wstring* ini_namespace)
{
    auto operation = std::make_unique<CopyCommandListCommand>();
    CommandArgumentReader args(L"commandlist_ref", *val, section, ini_namespace, pre_command_list->scope);
    wstring source;
    if (!args.GetToken(&source)) return false;
    if (source == L"ref" || source == L"reference") {
        if (!args.ConsumeSeparator(SeparatorMode::Space) || !args.GetToken(&source)) return false;
    }
    if (!args.Finished()) return false;
    if (source != L"null") {
        operation->src = FindExplicitCommandListSection(source.c_str(), ini_namespace);
        if (!operation->src) return false;
    }
    operation->dst = FindExplicitCommandListSection(key, ini_namespace);
    if (!operation->dst) return false;
    if (operation->src && (!operation->dst->command_list.commands.empty() ||
        !operation->dst->post_command_list.commands.empty())) {
        wstring destination_namespace;
        const wstring caller_namespace = ini_namespace ? *ini_namespace : L"";
        if (get_section_namespace(operation->dst->command_list.ini_section.c_str(), &destination_namespace) &&
            caller_namespace != destination_namespace) {
            LogOverlayW(LOG_WARNING,
                L"Overriding non-empty CommandList from different namespace is not allowed: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
                key, val->c_str(), section, caller_namespace.c_str());
            return false;
        }
    }
    auto* destination = operation->dst;
    if (!AddCommandToList(operation.release(), explicit_command_list, nullptr,
        pre_command_list, post_command_list, section, key, val)) return false;
    destination->command_list.runtime_populated = true;
    destination->post_command_list.runtime_populated = true;
    return true;
}

static bool ParsePreset(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		bool exclude, const wstring *ini_namespace)
{
	PresetCommand *operation = new PresetCommand();
	wstring prefixed_section, namespaced_section;

	PresetOverrideMap::iterator i;

	// Value should already have been transformed to lower case from
	// ParseCommandList, so our keys will be consistent in the
	// unordered_map:
	wstring preset_id(val->c_str());

	// The original preset code did not accept the "Preset" prefix on the
	// prefix command, as in it would only accept 'preset = Foo', not
	// 'preset = PresetFoo'. While I agree that the later is redundant
	// since the word preset now appears twice, it is more consistent with
	// the way we have referenced other sections in the command list (ps-t0
	// = ResourceBar, run = CustomShaderBaz, etc), and it makes it easier
	// to search for 'PresetFoo' to find both where it is used and where it
	// is referenced, so it is good to support here... but for backwards
	// compatibility and less redundancy for those that prefer not to say
	// "preset" twice we support both ways.
	prefixed_section = wstring(L"preset") + preset_id;

	// And now with namespacing, we have four permutations to try...
	i = presetOverrides.end();
	// First, add the 'Preset' (i.e. the user did not) and try namespaced:
	if (get_namespaced_section_name_lower(&prefixed_section, ini_namespace, &namespaced_section))
		i = presetOverrides.find(namespaced_section);
	// Second, try namespaced without adding the prefix:
	if (i == presetOverrides.end()) {
		if (get_namespaced_section_name_lower(&preset_id, ini_namespace, &namespaced_section))
			i = presetOverrides.find(namespaced_section);
	}
	// Third, add the 'Preset' and try global:
	if (i == presetOverrides.end())
		i = presetOverrides.find(prefixed_section);
	// Finally, don't add the prefix and try global:
	if (i == presetOverrides.end())
		i = presetOverrides.find(preset_id);
	if (i == presetOverrides.end())
		goto bail;

	operation->preset = &i->second;
	operation->exclude = exclude;

	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static bool ParseDrawCommandArgs(const wchar_t* section, wstring *val, DrawCommand *operation, bool indirect, int nargs, const wstring *ini_namespace, CommandListScope *scope)
{
	size_t start = 0, end;
	wstring sub;

	if (indirect) {
		end = val->find(L',', start);
		if (end == wstring::npos)
			return false;

		sub = val->substr(start, end);
		if (!operation->indirect_buffer.ParseTarget(sub.c_str(), true, ini_namespace, scope))
			return false;

		if (operation->indirect_buffer.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
			CustomResource* custom_resource = operation->indirect_buffer.GetCustomResource(nullptr, true);
			if (!custom_resource) {
				LogOverlayW(LOG_WARNING, L"Indirect resource or pool template is unavailable\n - [%ls]\n", section);
				return false;
			}
			if (!custom_resource->AddFlags((D3D11_BIND_FLAG)0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, true)) {
				LogOverlayW(LOG_WARNING, L"To use resources with incompatible flags explicitly add 'copy' keyword, e.g. 'vs-cb0 = copy ResourceRWBufferCB'\n - [%ls] @ [%ls]\n", section, ini_namespace ? ini_namespace->c_str() : L"");
				return false;
			}
		}

		start = end + 1;
	}

	return migoto::VisitDrawArguments(std::wstring_view(*val).substr(start), nargs,
		[&](size_t index, std::wstring_view argument) {
			sub.assign(argument);
			return operation->args[index].parse(&sub, ini_namespace, scope);
		});
}

static bool ParseDrawCommand(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	DrawCommand *operation = new DrawCommand();
	bool ok = true;

	if (!wcscmp(key, L"draw")) {
		if (!wcscmp(val->c_str(), L"from_caller")) {
			operation->type = DrawCommandType::FROM_CALLER;
		} else if (!wcscmp(val->c_str(), L"auto")) {
			operation->type = DrawCommandType::AUTO_VERTEX_COUNT;
		} else {
			operation->type = DrawCommandType::DRAW;
			ok = ParseDrawCommandArgs(section, val, operation, false, 2, ini_namespace, pre_command_list->scope);
		}
	} else if (!wcscmp(key, L"drawauto")) {
		operation->type = DrawCommandType::DRAW_AUTO;
	} else if (!wcscmp(key, L"drawindexed")) {
		if (!wcscmp(val->c_str(), L"auto")) {
			operation->type = DrawCommandType::AUTO_INDEX_COUNT;
		} else {
			operation->type = DrawCommandType::DRAW_INDEXED;
			ok = ParseDrawCommandArgs(section, val, operation, false, 3, ini_namespace, pre_command_list->scope);
		}
	} else if (!wcscmp(key, L"drawindexedinstanced")) {
		if (!wcscmp(val->c_str(), L"auto")) {
			operation->type = DrawCommandType::AUTO_INDEX_INSTANCE_COUNT;
		}
		else {
			operation->type = DrawCommandType::DRAW_INDEXED_INSTANCED;
			ok = ParseDrawCommandArgs(section, val, operation, false, 5, ini_namespace, pre_command_list->scope);
		}
	} else if (!wcscmp(key, L"drawinstanced")) {
		operation->type = DrawCommandType::DRAW_INSTANCED;
		ok = ParseDrawCommandArgs(section, val, operation, false, 4, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"dispatch")) {
		operation->type = DrawCommandType::DISPATCH;
		ok = ParseDrawCommandArgs(section, val, operation, false, 3, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"drawindexedinstancedindirect")) {
		operation->type = DrawCommandType::DRAW_INDEXED_INSTANCED_INDIRECT;
		ok = ParseDrawCommandArgs(section, val, operation, true, 1, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"drawinstancedindirect")) {
		operation->type = DrawCommandType::DRAW_INSTANCED_INDIRECT;
		ok = ParseDrawCommandArgs(section, val, operation, true, 1, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"dispatchindirect")) {
		operation->type = DrawCommandType::DISPATCH_INDIRECT;
		ok = ParseDrawCommandArgs(section, val, operation, true, 1, ini_namespace, pre_command_list->scope);
	}

	if (operation->type == DrawCommandType::INVALID || !ok)
		goto bail;

	operation->ini_section = section;
	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static bool ParseFrameAnalysisDump(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	FrameAnalysisDumpCommand *operation = new FrameAnalysisDumpCommand();
	wchar_t *buf;
	size_t size = val->size() + 1;
	const wchar_t *target = NULL;

	// parse_enum_option_string replaces spaces with NULLs, so it can't
	// operate on the buffer in the wstring directly. I could potentially
	// change it to work without modifying the string, but for now it's
	// easier to just make a copy of the string:
	buf = new wchar_t[size];
	wcscpy_s(buf, size, val->c_str());

	operation->analyse_options = parse_enum_option_string<const wchar_t *, FrameAnalysisOptions, wchar_t *>
		(FrameAnalysisOptionNames, buf, &target);

	if (!target)
		goto bail;

	if (!operation->target.ParseTarget(target, true, ini_namespace, pre_command_list->scope, true, true))
		goto bail;

    if (operation->target.type == ResourceCopyTargetType::POOL &&
        operation->target.evaluation_mode != ResourceCopyTargetEvaluationMode::POOL_RANGE)
        goto bail;

	operation->target_name = L"[" + wstring(section) + L"]-" + wstring(target);
	// target_name will be used in the filenames, so replace any reserved characters:
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'<', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'>', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L':', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'"', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'/', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'\\',L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'|', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'?', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'*', L'_');

	delete [] buf;
	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete [] buf;
	delete operation;
	return false;
}

bool ParseStoreCommand(const wchar_t* section,
	const wchar_t* key, wstring* val,
	CommandList* explicit_command_list,
	CommandList* pre_command_list, CommandList* post_command_list,
	const wstring* ini_namespace)
{
	auto operation = std::make_unique<StoreCommand>();
	CommandList* parsing_list = explicit_command_list ? explicit_command_list : pre_command_list;
	if (!parsing_list)
		return false;
	CommandArgumentReader args(L"store", *val, section, ini_namespace, parsing_list->scope);
	std::wstring destination;
	if (!args.PeekToken(&destination, CommandArgumentReader::PeekMode::Argument) || destination.empty())
		return args.Fail();
	if (destination.front() == L'$' && destination.back() == L']') {
		if (!args.GetTarget(&operation->pool_var, true, CommandArgumentReader::PeekMode::Argument) ||
			operation->pool_var.type != ResourceCopyTargetType::VARIABLE || !operation->pool_var.custom_resource_pool ||
			operation->pool_var.evaluation_mode != ResourceCopyTargetEvaluationMode::VARIABLE)
			return args.Fail();
		const auto* root = operation->pool_var.custom_resource_pool->ResolvePool();
		if (!root || !root->variable_template || (root->variable_template->flags & VariableFlags::LOCKED))
			return args.Fail();
	} else if (!args.GetVariable(operation->var, false)) {
		return args.Fail();
	}
	if (operation->var && (operation->var->flags & VariableFlags::LOCKED)) {
		LogOverlayW(LOG_WARNING, L"Cannot store into locked variable %ls\n", operation->var->name.c_str());
		return false;
	}
	if (!args.ConsumeSeparator(SeparatorMode::Comma) || !args.GetTarget(&operation->src, true) ||
		!args.ConsumeSeparator(SeparatorMode::Comma))
		return args.Fail();
	if (!args.GetExpression(&operation->offset_expression))
		return false;
	if (!args.Finished())
		return args.Fail();
	operation->ini_section = section;
	return AddCommandToList(operation.release(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
}

bool ParseCommandListGeneralCommands(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
	if (!wcscmp(key, L"checktextureoverride"))
		return ParseCheckTextureOverride(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"run")) {
		if (!wcsncmp(val->c_str(), L"customshader", 12) || !wcsncmp(val->c_str(), L"builtincustomshader", 19))
			return ParseRunShader(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

		if (!wcsncmp(val->c_str(), L"commandlist", 11) || !wcsncmp(val->c_str(), L"builtincommandlist", 18))
			return ParseRunExplicitCommandList(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);
	}

	if (!wcscmp(key, L"preset"))
		return ParsePreset(section, key, val, explicit_command_list, pre_command_list, post_command_list, false, ini_namespace);
	if (!wcscmp(key, L"exclude_preset"))
		return ParsePreset(section, key, val, explicit_command_list, pre_command_list, post_command_list, true, ini_namespace);

	if (!wcscmp(key, L"handling")) {
		// skip only makes sense in pre command lists, since it needs
		// to run before the original draw call:
		if (!wcscmp(val->c_str(), L"skip"))
			return AddCommandToList(new SkipCommand(section), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

		// abort defaults to both command lists, to abort command list
		// execution both before and after the draw call:
		if (!wcscmp(val->c_str(), L"abort"))
			return AddCommandToList(new AbortCommand(section), explicit_command_list, NULL, pre_command_list, post_command_list, section, key, val);
	}

	if (!wcscmp(key, L"reset_per_frame_limits"))
		return ParseResetPerFrameLimits(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"clear"))
		return ParseClearView(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"analyse_options"))
		return AddCommandToList(new FrameAnalysisChangeOptionsCommand(val), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

	if (!wcscmp(key, L"dump"))
		return ParseFrameAnalysisDump(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"special")) {
		if (!wcscmp(val->c_str(), L"upscaling_switch_bb"))
			return AddCommandToList(new UpscalingFlipBBCommand(section), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

		if (!wcscmp(val->c_str(), L"draw_3dmigoto_overlay"))
			return AddCommandToList(new Draw3DMigotoOverlayCommand(section), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
	}

	if (!wcscmp(key, L"store")) {
		return ParseStoreCommand(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);
	}

	if (!wcsncmp(key, L"commandlist", 11))
		return ParseCopyCommandListCommand(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

    if (!wcscmp(key, L"run") && (*val == L"snapshotinitialtextures" || *val == L"snapshotoriginaltextures"))
        return AddCommandToList(new SnapshotOriginalTexturesOperation(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
    if (!wcscmp(key, L"run") && *val == L"restoreinitialtextures")
        return AddCommandToList(new RestoreOriginalTexturesOperation(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
    // Preserve the established cleanup default of the local legacy spelling.
    if (!wcscmp(key, L"run") && *val == L"restoreoriginaltextures")
        return AddCommandToList(new RestoreOriginalTexturesOperation(), explicit_command_list, post_command_list, NULL, NULL, section, key, val);
	return ParseDrawCommand(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);
}

static CustomResource* PoolRangeElement(CustomResourcePool* pool, unsigned first, unsigned index, bool assignment)
{
    const size_t size = pool ? pool->GetPoolSize() : 0;
    if (!size) return nullptr;
    const size_t physical = (static_cast<uint64_t>(first) + index) % size;
    return pool->GetResource(static_cast<float>(physical), false, true, assignment);
}

class CheckTextureStateScope {
    CommandListState& state;
    const int original_recursion, original_indent;
public:
    ResourceCopyTarget* const original_this;
    const bool original_post;
    explicit CheckTextureStateScope(CommandListState& state)
        : state(state), original_recursion(state.recursion), original_indent(state.extra_indent),
          original_this(state.this_target), original_post(state.post) {}
    ~CheckTextureStateScope()
    {
        state.this_target = original_this;
        state.post = original_post;
        state.recursion = original_recursion;
        state.extra_indent = original_indent;
    }
};

bool IsAutoCheckTextureSlotCovered(const ResourceCopyTarget& target)
{
    if (G->auto_check_texture_slots.empty())
        return false;

    // Only plain static slots are covered. Ranges, dynamic slot expressions,
    // pools and property/identity targets keep running through the legacy path.
    if (target.IsRange() || target.slot_expression || target.custom_resource_pool ||
        target.pool_dynamic_index_expression ||
        target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
        return false;

    for (const auto& slot : G->auto_check_texture_slots) {
        if (slot.type != target.type || slot.slot != target.slot)
            continue;
        if (target.type == ResourceCopyTargetType::SHADER_RESOURCE && slot.shader_type != target.shader_type)
            continue;
        return true;
    }

    return false;
}

static uint64_t AutoCheckTextureSlotKey(const ResourceCopyTarget& target)
{
    uint64_t key = static_cast<uint64_t>(static_cast<uint32_t>(target.type)) << 32;
    key |= static_cast<uint64_t>(static_cast<uint16_t>(target.shader_type)) << 16;
    key |= target.slot;
    return key;
}

namespace {

template<typename T, size_t Capacity>
class RetainedBindings {
	unsigned count;
public:
	T* values[Capacity];
	explicit RetainedBindings(unsigned count) : count(count)
	{
		std::fill_n(values, count, nullptr);
	}
	void clear()
	{
		for (unsigned i = 0; i < count; ++i)
			if (values[i]) values[i]->Release();
		count = 0;
	}
	~RetainedBindings() { clear(); }
	RetainedBindings(const RetainedBindings&) = delete;
	RetainedBindings& operator=(const RetainedBindings&) = delete;
};

template<class Operation>
static auto MeasureDrawGate(Profiling::Overhead& overhead, bool enabled, Operation operation)
{
	if (!enabled)
		return operation();
	Profiling::Sample sample(overhead);
	if constexpr (std::is_same_v<decltype(operation()), bool>) {
		const bool matched = operation();
		sample.Finish(matched);
		return matched;
	} else {
		operation();
	}
}

// Caller holds G for the slot configuration and TextureOverride candidates.
bool DrawOverrideRangeMayMatch(ID3D11DeviceContext1* context, DrawCallInfo* info,
		const DrawOverrideSlotRange& range, std::vector<ID3D11Resource*>* checked, bool profile)
{
	const auto has_candidate = [&](ID3D11Resource* resource, bool region_possible) {
		return MeasureDrawGate(Profiling::draw_gate_candidates, profile, [&] {
			return HasTextureOverrideCandidate(resource, info, region_possible);
		});
	};
	const auto& first = range.first;
	if (first.type == ResourceCopyTargetType::INDEX_BUFFER) {
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		MeasureDrawGate(Profiling::draw_gate_ib, profile, [&] {
			context->IAGetIndexBuffer(buffer.GetAddressOf(), nullptr, nullptr);
		});
		if (checked && buffer)
			checked->push_back(buffer.Get());
		return has_candidate(buffer.Get(), G->track_region_hashes);
	}
	if (first.type == ResourceCopyTargetType::VERTEX_BUFFER) {
		RetainedBindings<ID3D11Buffer, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> bindings(range.count);
		MeasureDrawGate(Profiling::draw_gate_vb, profile, [&] {
			context->IAGetVertexBuffers(first.slot, range.count, bindings.values, nullptr, nullptr);
		});
		if (checked) {
			for (unsigned i = 0; i < range.count; ++i)
				if (bindings.values[i])
					checked->push_back(bindings.values[i]);
		}
		if (range.count > 1 && !G->track_region_hashes && G->ModRuntimeOptimizationsEnabled() &&
			!MeasureDrawGate(Profiling::draw_gate_candidates, profile, [&] {
				return !VertexBufferRangeHasNoCachedOverrideCandidates(bindings.values, range.count);
			}))
			return false;
		for (unsigned i = 0; i < range.count; ++i)
			if (has_candidate(bindings.values[i], G->track_region_hashes))
				return true;
		return false;
	}
	RetainedBindings<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> bindings(range.count);
	const auto get = [&](auto getter) {
		MeasureDrawGate(Profiling::draw_gate_srv, profile, [&] {
			(context->*getter)(first.slot, range.count, bindings.values);
		});
	};
	switch (first.shader_type) {
	case L'p': get(&ID3D11DeviceContext1::PSGetShaderResources); break;
	case L'v': get(&ID3D11DeviceContext1::VSGetShaderResources); break;
	case L'c': get(&ID3D11DeviceContext1::CSGetShaderResources); break;
	default: return true;
	}
	for (unsigned i = 0; i < range.count; ++i) {
		if (!bindings.values[i]) continue;
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		bindings.values[i]->GetResource(resource.GetAddressOf());
		if (checked && resource)
			checked->push_back(resource.Get());
		if (has_candidate(resource.Get(), false))
			return true;
	}
	return false;
}

bool DrawHasConfiguredOverride(CommandListState* state)
{
	auto* info = state->call_info;
	if (!info || !state->mOrigContext1 || info->type == DrawCall::Invalid ||
		info->type == DrawCall::Dispatch || info->type == DrawCall::DispatchIndirect)
		return true;
	const bool profile = DrawGateDiagnosticsEnabled();
	if (state->slot_cache)
		state->slot_cache->Flush();
	if (info->override_candidate != DrawOverrideCandidate::Unqueried)
		return MeasureDrawGate(Profiling::draw_gate_memo, profile, [&] {
			return info->override_candidate == DrawOverrideCandidate::Possible;
		});
	std::optional<Profiling::Sample> first_check;
	if (profile)
		first_check.emplace(Profiling::draw_gate_uncached);

	CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
	const auto& ranges = G->draw_override_slot_ranges;
	auto* context = state->mHackerContext;
	const auto binding_version = context && !ranges.empty() && !G->track_region_hashes &&
		G->ModRuntimeOptimizationsEnabled() && !G->analyse_frame && !gLogDebug &&
		state->mOrigContext1 == context->GetPassThroughOrigContext1()
		? context->DrawOverrideBindingVersion() : 0;
	auto* proof = binding_version ? &context->draw_override_miss : nullptr;
	const auto config_generation = G->draw_override_slot_generation;
	if (proof) {
		if (proof->binding_version == binding_version &&
			proof->config_generation == config_generation && proof->frame == G->frame_no &&
			BoundResourcesHaveNoCachedOverrideCandidates(proof->resources.data(), proof->resources.size())) {
			if (auto* stats = state->slot_batch_stats)
				++stats->draw_gate_reuses;
			info->override_candidate = DrawOverrideCandidate::Miss;
			return false;
		}
		proof->binding_version = 0;
		proof->resources.clear();
	}
	// An absent or invalid setting preserves the direct-check route.
	const bool possible = ranges.empty() ||
		((!G->mTextureOverrideMap.empty() || !G->mFuzzyTextureOverrides.empty()) &&
		 std::any_of(ranges.begin(), ranges.end(), [&](const DrawOverrideSlotRange& range) {
			return DrawOverrideRangeMayMatch(state->mOrigContext1, info, range, proof ? &proof->resources : nullptr, profile);
		}));
	if (proof && !possible && context->DrawOverrideBindingVersion() == binding_version &&
		BoundResourcesHaveNoCachedOverrideCandidates(proof->resources.data(), proof->resources.size())) {
		proof->binding_version = binding_version;
		proof->config_generation = config_generation;
		proof->frame = G->frame_no;
	}
	info->override_candidate = possible ? DrawOverrideCandidate::Possible : DrawOverrideCandidate::Miss;
	if (first_check)
		first_check->Finish(possible);
	return possible;
}

int AutoCheckShaderStageIndex(wchar_t shader_type)
{
	switch (shader_type) {
	case L'p': return 0;
	case L'v': return 1;
	case L'c': return 2;
	default: return -1;
	}
}

// Use the immutable draw-start snapshot for candidate filtering and batch
// matching. Command lists may rewrite the live DrawCallInfo (VertexLimitRaise,
// count replacement, etc.); the original six counts must still decide whether
// a TextureOverride matches.
const DrawCallInfo* AutoCheckMatchingCallInfo(CommandListState* state)
{
	if (!state)
		return nullptr;
	if (state->mHackerContext) {
		auto& scopes = state->mHackerContext->auto_check_texture_scopes;
		for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
			if (it->call_info == state->call_info)
				return &it->original_call_info;
	}
	return state->call_info;
}

struct AutoCheckBinding {
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	UINT stride = 0, offset = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// Batched binding snapshot for one adjacent run of covered checks. Used only
// while that run executes at its original command-list position; if a TO
// command list runs, later targets are re-queried instead of trusting this
// snapshot.
class AutoCheckBindingCache {
public:
	std::vector<AutoCheckBinding> entries;

	void Prefetch(CommandListState* state, const std::vector<std::shared_ptr<CheckTextureOverrideCommand>>& targets)
	{
		entries.assign(targets.size(), AutoCheckBinding());
		if (!state || !state->mOrigContext1)
			return;

		UINT first[3] = {UINT_MAX, UINT_MAX, UINT_MAX};
		UINT last[3] = {0, 0, 0};
		UINT vb_first = UINT_MAX, vb_last = 0;
		bool check_ib = false;

		for (const auto& check : targets) {
			const auto& target = check->target;
			switch (target.type) {
			case ResourceCopyTargetType::SHADER_RESOURCE: {
				const int stage = AutoCheckShaderStageIndex(target.shader_type);
				if (stage < 0)
					continue;
				first[stage] = (std::min)(first[stage], target.slot);
				last[stage] = (std::max)(last[stage], target.slot);
				break;
			}
			case ResourceCopyTargetType::VERTEX_BUFFER:
				vb_first = (std::min)(vb_first, target.slot);
				vb_last = (std::max)(vb_last, target.slot);
				break;
			case ResourceCopyTargetType::INDEX_BUFFER:
				check_ib = true;
				break;
			default:
				break;
			}
		}

		ID3D11ShaderResourceView* views[3][D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
		for (int stage = 0; stage < 3; ++stage) {
			if (first[stage] == UINT_MAX)
				continue;
			const UINT count = last[stage] - first[stage] + 1;
			ID3D11ShaderResourceView** stage_views = &views[stage][first[stage]];
			GetCommandShaderResources(state, L"pvc"[stage], first[stage], count, stage_views);
		}

		ID3D11Buffer* vertex_buffers[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		UINT vertex_strides[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		UINT vertex_offsets[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		if (vb_first != UINT_MAX)
			state->mOrigContext1->IAGetVertexBuffers(vb_first, vb_last - vb_first + 1,
				&vertex_buffers[vb_first], &vertex_strides[vb_first], &vertex_offsets[vb_first]);

		ID3D11Buffer* index_buffer = nullptr;
		DXGI_FORMAT index_format = DXGI_FORMAT_UNKNOWN;
		UINT index_offset = 0;
		if (check_ib)
			state->mOrigContext1->IAGetIndexBuffer(&index_buffer, &index_format, &index_offset);

		for (size_t i = 0; i < targets.size(); ++i) {
			const auto& target = targets[i]->target;
			AutoCheckBinding& entry = entries[i];
			switch (target.type) {
			case ResourceCopyTargetType::SHADER_RESOURCE: {
				const int stage = AutoCheckShaderStageIndex(target.shader_type);
				if (stage < 0 || target.slot < first[stage] || target.slot > last[stage])
					continue;
				entry.view = views[stage][target.slot];
				if (entry.view)
					entry.view->GetResource(entry.resource.GetAddressOf());
				break;
			}
			case ResourceCopyTargetType::VERTEX_BUFFER:
				if (target.slot < vb_first || target.slot > vb_last)
					continue;
				entry.buffer = vertex_buffers[target.slot];
				if (entry.buffer)
					entry.resource = static_cast<ID3D11Resource*>(entry.buffer.Get());
				entry.stride = vertex_strides[target.slot];
				entry.offset = vertex_offsets[target.slot];
				break;
			case ResourceCopyTargetType::INDEX_BUFFER:
				entry.buffer = index_buffer;
				if (entry.buffer)
					entry.resource = static_cast<ID3D11Resource*>(entry.buffer.Get());
				entry.format = index_format;
				entry.offset = index_offset;
				break;
			default:
				break;
			}
		}

		for (int stage = 0; stage < 3; ++stage) {
			if (first[stage] == UINT_MAX)
				continue;
			for (UINT slot = first[stage]; slot <= last[stage]; ++slot)
				if (views[stage][slot])
					views[stage][slot]->Release();
		}
		if (vb_first != UINT_MAX) {
			for (UINT slot = vb_first; slot <= vb_last; ++slot)
				if (vertex_buffers[slot])
					vertex_buffers[slot]->Release();
		}
		if (index_buffer)
			index_buffer->Release();
	}
};

// Query exactly one slot immediately before it is consumed. Used after any
// earlier target in the same adjacent run may have changed the bindings.
void FetchCurrentAutoCheckBinding(CommandListState* state, const ResourceCopyTarget& target, AutoCheckBinding* binding)
{
	*binding = AutoCheckBinding();
	if (!state || !state->mOrigContext1)
		return;

	switch (target.type) {
	case ResourceCopyTargetType::SHADER_RESOURCE: {
		ID3D11ShaderResourceView* view = nullptr;
		if (AutoCheckShaderStageIndex(target.shader_type) < 0)
			return;
		GetCommandShaderResources(state, target.shader_type, target.slot, 1, &view);
		binding->view.Attach(view);
		if (binding->view)
			binding->view->GetResource(binding->resource.GetAddressOf());
		break;
	}
	case ResourceCopyTargetType::VERTEX_BUFFER: {
		ID3D11Buffer* buffer = nullptr;
		state->mOrigContext1->IAGetVertexBuffers(target.slot, 1, &buffer, &binding->stride, &binding->offset);
		binding->buffer.Attach(buffer);
		if (binding->buffer)
			binding->resource = static_cast<ID3D11Resource*>(binding->buffer.Get());
		break;
	}
	case ResourceCopyTargetType::INDEX_BUFFER: {
		ID3D11Buffer* buffer = nullptr;
		state->mOrigContext1->IAGetIndexBuffer(&buffer, &binding->format, &binding->offset);
		binding->buffer.Attach(buffer);
		if (binding->buffer)
			binding->resource = static_cast<ID3D11Resource*>(binding->buffer.Get());
		break;
	}
	default:
		break;
	}
}

} // namespace

namespace {

class DirectTextureCheckBatch final : public CommandListCommand {
public:
	std::vector<std::shared_ptr<CheckTextureOverrideCommand>> checks;

	void run(CommandListState* state) override
	{
		if (!state || state->aborted)
			return;
		CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
		if (G->analyse_frame || Profiling::mode == Profiling::Mode::TOP_COMMANDS || !G->ModRuntimeOptimizationsEnabled()) {
			RunChecks(state, 0);
			return;
		}
		if (G->mTextureOverrideMap.empty() && G->mFuzzyTextureOverrides.empty())
			return;

		const auto count = static_cast<unsigned>(checks.size());
		RetainedBindings<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> bindings(count);
		const auto& first = checks.front()->target;
		GetShaderResourcesBatch(state, first.shader_type, first.slot, count, bindings.values);
		for (unsigned i = 0; i < count; ++i) {
			if (!bindings.values[i])
				continue;
			Microsoft::WRL::ComPtr<ID3D11Resource> resource;
			bindings.values[i]->GetResource(resource.GetAddressOf());
			TextureOverrideMatches matches;
			FindTextureOverridesForBoundResource(first.type, resource.Get(), state->mHackerContext,
				0, 0, DXGI_FORMAT_UNKNOWN, state->call_info, &matches);
			if (matches.empty())
				continue;

			// Release all prefetched bindings before executing commands that can change them.
			resource.Reset();
			bindings.clear();
			{
				CheckTextureStateScope restore(*state);
				ResourceCopyTarget current = checks[i]->target;
				state->this_target = &current;
				for (auto* match : matches)
					_RunCommandList(state->post ? &match->post_command_list : &match->command_list, state);
			}
			RunChecks(state, i + 1);
			return;
		}
	}

private:
	void RunChecks(CommandListState* state, size_t first)
	{
		for (size_t i = first; i < checks.size() && !state->aborted; ++i) {
			command_list_profiling_state sample;
			profile_command_list_cmd_start(checks[i].get(), &sample);
			checks[i]->run(state);
			profile_command_list_cmd_end(checks[i].get(), state, &sample);
		}
	}
};

} // namespace

static CheckTextureOverrideCommand* GetStaticTextureCheck(const std::shared_ptr<CommandListCommand>& command)
{
	auto* check = dynamic_cast<CheckTextureOverrideCommand*>(command.get());
	if (!check || check->run_pre_and_post_together)
		return nullptr;
	const auto& target = check->target;
	if (target.type != ResourceCopyTargetType::SHADER_RESOURCE ||
		target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
		target.slot_expression || target.slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
		return nullptr;
	return check;
}

static void MergeDirectTextureChecks(CommandList* command_list)
{
	auto& commands = command_list->commands;
	for (size_t index = 0; index + 1 < commands.size(); ++index) {
		const auto* first = GetStaticTextureCheck(commands[index]);
		if (!first)
			continue;
		size_t end = index + 1;
		for (; end < commands.size(); ++end) {
			const auto* next = GetStaticTextureCheck(commands[end]);
			if (!next || next->target.shader_type != first->target.shader_type ||
				next->target.slot != first->target.slot + end - index)
				break;
		}
		if (end == index + 1)
			continue;
		auto batch = std::make_shared<DirectTextureCheckBatch>();
		batch->ini_line = first->ini_line + L" (adjacent texture checks)";
		batch->checks.reserve(end - index);
		for (size_t i = index; i < end; ++i)
			batch->checks.push_back(std::static_pointer_cast<CheckTextureOverrideCommand>(commands[i]));
		commands[index] = std::move(batch);
		commands.erase(commands.begin() + index + 1, commands.begin() + end);
	}
}

bool AutoCheckTextureOverrides(CommandListState* state, const std::vector<std::shared_ptr<CheckTextureOverrideCommand>>& targets)
{
	if (!state || targets.empty() || state->aborted)
		return false;
	// Copy immediately: a TO command list may issue a nested draw/dispatch that
	// pushes to the scope vector and reallocates it. The batch must keep using
	// the same immutable draw-start counts for every target.
	const DrawCallInfo* matched_call_info = AutoCheckMatchingCallInfo(state);
	DrawCallInfo matching_snapshot;
	if (matched_call_info)
		matching_snapshot = *matched_call_info;
	const DrawCallInfo* matching_call_info = matched_call_info ? &matching_snapshot : nullptr;

	// This command replaces an adjacent run of implicit checktextureoverride
	// commands, so it runs under exactly the same ShaderOverride/ShaderRegex
	// gating and at the same command-list position as the first check.
	CriticalSectionLockGuard override_lifetime(&G->mCriticalSection, __FUNCTION__, __LINE__);
	if (G->mTextureOverrideMap.empty() && G->mFuzzyTextureOverrides.empty())
		return false;

	AutoCheckBindingCache cache;
	cache.Prefetch(state, targets);

	// A.4: before doing any per-slot candidate lookup or TO command-list work,
	// check whether any bound resource has a hash/fuzzy candidate at all. This
	// is the whole-batch skip for the common no-candidate draw. The per-resource
	// candidate cache is invalidated on reload/resource recreation.
	// Fuzzy overrides are conservatively allowed through: a hash-only negative
	// cache must never suppress a fuzzy candidate.
	bool any_candidate = !G->mFuzzyTextureOverrides.empty();
	if (!any_candidate) {
		for (size_t i = 0; i < cache.entries.size(); ++i) {
			const AutoCheckBinding& entry = cache.entries[i];
			if (!entry.resource)
				continue;
			const ResourceCopyTargetType type = targets[i]->target.type;
			const bool region_possible = G->track_region_hashes &&
				(type == ResourceCopyTargetType::VERTEX_BUFFER || type == ResourceCopyTargetType::INDEX_BUFFER);
			if (HasTextureOverrideCandidate(entry.resource.Get(),
				const_cast<DrawCallInfo*>(matching_call_info), region_possible)) {
				any_candidate = true;
				break;
			}
		}
	}
	if (!any_candidate)
		return false;
	++G->auto_check_texture_full_pass_count;

	bool dirty = false;
	bool executed = false;

	for (size_t i = 0; i < targets.size() && !state->aborted; ++i) {
		CheckTextureOverrideCommand& check = *targets[i];
		CheckTextureStateScope restore(*state);
		AutoCheckBinding current;
		AutoCheckBinding* binding = &cache.entries[i];
		if (dirty) {
			FetchCurrentAutoCheckBinding(state, check.target, &current);
			binding = &current;
		}

		if (!binding->resource)
			continue;

		UINT stride = 0, offset = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		switch (check.target.type) {
		case ResourceCopyTargetType::SHADER_RESOURCE:
			break;
		case ResourceCopyTargetType::VERTEX_BUFFER:
			stride = binding->stride;
			offset = binding->offset;
			break;
		case ResourceCopyTargetType::INDEX_BUFFER:
			format = binding->format;
			offset = binding->offset;
			break;
		default:
			continue;
		}

		ResourceCopyTarget target = check.target;
		state->this_target = &target;

		TextureOverrideMatches matches;
		FindTextureOverridesForBoundResource(target.type, binding->resource.Get(), state->mHackerContext,
			stride, offset, format, const_cast<DrawCallInfo*>(matching_call_info), &matches);

		if (!matches.empty()) {
			for (auto* match : matches) {
				if (state->aborted)
					break;
				auto* list = (state->post ? match->post_command_list : match->command_list).ResolveCommandList();
				dirty |= !list->commands.empty();
				_RunResolvedCommandList(list, state, true);
			}
			executed = true;
		}
	}
	return executed;
}

void AutoCheckTextureOverrideCommand::run(CommandListState* state)
{
	AutoCheckTextureOverrides(state, targets);
}

void FinishAutoCheckCommandListState(CommandListState* state, const wchar_t* ini_section)
{
	if (!state)
		return;
	// This pass is a pre-phase execution point: RunCommandListComplete would
	// apply all deferred layouts and flush IniParams here.
	if (!state->post && !state->input_layout_overrides.empty())
		UpdateInputLayout(ini_section, state);
	CommandListFlushState(state);
}

static AutoCheckTextureDrawScope* GetAutoCheckDrawScope(CommandListState* state)
{
	if (!state->mHackerContext || state->mHackerContext->auto_check_texture_scopes.empty())
		return nullptr;
	auto& top = state->mHackerContext->auto_check_texture_scopes.back();
	return top.call_info == state->call_info ? &top : nullptr;
}

static std::shared_ptr<CheckTextureOverrideCommand> MakeAutoCheckTarget(const AutoCheckTextureSlot& slot)
{
	auto check = std::make_shared<CheckTextureOverrideCommand>();
	check->target.type = slot.type;
	check->target.shader_type = slot.shader_type;
	check->target.slot = slot.slot;
	return check;
}

void AutoCheckTextureOverridesIndependent(CommandListState* state, bool dispatch,
	std::unique_ptr<SlotCache>* shared_cache)
{
	if (!state)
		return;
	CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
	// Coverage is computed together with the config-time merge. If it is not
	// available (e.g. command lists were not optimised), do not run: letting
	// this pass run on slots that also have checks would double-run them.
	if (G->auto_check_texture_slot_has_check.size() != G->auto_check_texture_slots.size())
		return;
	if (G->auto_check_texture_coverage_generation != G->auto_check_texture_slots_generation)
		return;

	const auto& plan = dispatch ? G->auto_check_compute_targets : G->auto_check_graphics_targets;
	auto* scope = GetAutoCheckDrawScope(state);
	std::vector<std::shared_ptr<CheckTextureOverrideCommand>> remaining;
	const bool use_plan = G->ModRuntimeOptimizationsEnabled();
	const bool exclude_checked = scope && !scope->checked_slots.empty();
	if (!use_plan) {
		for (size_t i = 0; i < G->auto_check_texture_slots.size(); ++i) {
			const auto& slot = G->auto_check_texture_slots[i];
			if (G->auto_check_texture_slot_has_check[i] ||
				(dispatch && (slot.type != ResourceCopyTargetType::SHADER_RESOURCE || slot.shader_type != L'c')))
				continue;
			auto target = MakeAutoCheckTarget(slot);
			if (!exclude_checked || !scope->checked_slots.count(AutoCheckTextureSlotKey(target->target)))
				remaining.push_back(std::move(target));
		}
	} else if (exclude_checked) {
		for (const auto& target : plan)
			if (!scope->checked_slots.count(AutoCheckTextureSlotKey(target->target)))
				remaining.push_back(target);
	}
	const auto& targets = !use_plan || exclude_checked ? remaining : plan;
	if (targets.empty())
		return;
	if (shared_cache)
		EnableCommandSlotCache(*state, *shared_cache);
	SlotCacheRunScope active_cache(state->mOrigContext1, shared_cache);

	// Claim these slots before executing any TO list. A nested
	// checktextureoverride inside a TO list must not run them again.
	if (scope)
		for (const auto& target : targets)
			scope->auto_pass_slots.insert(AutoCheckTextureSlotKey(target->target));

	// Replacement semantics: no original check command exists for these slots,
	// so run both phases at this call site (pre list first, then post list).
	state->post = false;
	const bool ran_pre = AutoCheckTextureOverrides(state, targets);
	state->post = true;
	const bool ran_post = AutoCheckTextureOverrides(state, targets);
	state->post = false;
	// If A.4 skipped the whole batch (no candidate at all), release the claims
	// so a later dynamic/unregistered check for the same slot still runs.
	if (!ran_pre && !ran_post) {
		// Nested draws can grow the scope vector while the lists are running.
		if (auto* active_scope = GetAutoCheckDrawScope(state))
			for (const auto& target : targets)
				active_scope->auto_pass_slots.erase(AutoCheckTextureSlotKey(target->target));
	}
	FinishAutoCheckCommandListState(state, L"auto_check_texture_slots");
}

void MergeAutoCheckTextureOverrides(CommandList* command_list)
{
	if (!command_list || G->auto_check_texture_slots.empty())
		return;

	auto& commands = command_list->commands;
	size_t i = 0;
	while (i < commands.size()) {
		auto first = std::dynamic_pointer_cast<CheckTextureOverrideCommand>(commands[i]);
		if (!first || first->run_pre_and_post_together || !IsAutoCheckTextureSlotCovered(first->target)) {
			++i;
			continue;
		}

		std::vector<std::shared_ptr<CheckTextureOverrideCommand>> group;
		group.push_back(first);
		size_t end = i + 1;
		while (end < commands.size()) {
			auto next = std::dynamic_pointer_cast<CheckTextureOverrideCommand>(commands[end]);
			if (!next || next->run_pre_and_post_together || !IsAutoCheckTextureSlotCovered(next->target))
				break;
			group.push_back(next);
			++end;
		}

		if (group.size() < 2) {
			++i;
			continue;
		}

		auto batch = std::make_shared<AutoCheckTextureOverrideCommand>();
		batch->ini_line = first->ini_line;
		batch->targets = std::move(group);
		commands[i] = batch;
		commands.erase(commands.begin() + i + 1, commands.begin() + end);
		++i;
	}
}

static bool AutoCheckTargetMatchesSlot(const ResourceCopyTarget& target, const AutoCheckTextureSlot& slot)
{
	if (target.IsRange() || target.slot_expression || target.custom_resource_pool ||
		target.pool_dynamic_index_expression ||
		target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return false;
	if (target.type != slot.type || target.slot != slot.slot)
		return false;
	return target.type != ResourceCopyTargetType::SHADER_RESOURCE || target.shader_type == slot.shader_type;
}

void BuildAutoCheckSlotCoverage()
{
	G->auto_check_graphics_targets.clear();
	G->auto_check_compute_targets.clear();
	G->auto_check_texture_slot_has_check.assign(G->auto_check_texture_slots.size(), 0);
	G->auto_check_texture_coverage_generation = G->auto_check_texture_slots_generation;
	if (G->auto_check_texture_slots.empty())
		return;

	for (size_t i = 0; i < G->auto_check_texture_slots.size(); ++i) {
		const AutoCheckTextureSlot& slot = G->auto_check_texture_slots[i];
		bool found = false;
		for (CommandList* command_list : registered_command_lists) {
			for (const auto& command : command_list->commands) {
				if (auto* check = dynamic_cast<CheckTextureOverrideCommand*>(command.get())) {
					found = AutoCheckTargetMatchesSlot(check->target, slot);
				} else if (auto* batch = dynamic_cast<AutoCheckTextureOverrideCommand*>(command.get())) {
					for (const auto& target : batch->targets)
						if (AutoCheckTargetMatchesSlot(target->target, slot)) {
							found = true;
							break;
						}
				}
				if (found)
					break;
			}
			if (found)
				break;
		}
		G->auto_check_texture_slot_has_check[i] = found ? 1 : 0;
		if (!found) {
			auto check = MakeAutoCheckTarget(slot);
			G->auto_check_graphics_targets.push_back(check);
			if (slot.type == ResourceCopyTargetType::SHADER_RESOURCE && slot.shader_type == L'c')
				G->auto_check_compute_targets.push_back(std::move(check));
		}
	}
}

void CheckTextureOverrideCommand::run(CommandListState* state)
{
    if (!state) return;
    CriticalSectionLockGuard override_lifetime(&G->mCriticalSection, __FUNCTION__, __LINE__);
    // Per-draw mutual exclusion with the replacement pass. A pass-processed
    // slot must not run its TO lists again from a later/duplicate check; a
    // check that runs before the pass is recorded so the pass skips it.
    if (state->mHackerContext && IsAutoCheckTextureSlotCovered(target)) {
        auto& scopes = state->mHackerContext->auto_check_texture_scopes;
        if (!scopes.empty() && scopes.back().call_info == state->call_info) {
            const uint64_t key = AutoCheckTextureSlotKey(target);
            if (scopes.back().auto_pass_slots.count(key))
                return;
            scopes.back().checked_slots.insert(key);
        }
    }
    // Keep every TextureOverride* in `matches` inside this guard: reload
    // clears the config map under the same lock, so consumption must finish
    // before the guard is released.
    CheckTextureStateScope restore(*state);
    COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
    unsigned first = 0, count = 1;
    if (target.IsRange() && !target.ResolveRange(state, &first, &count)) return;
    // A range checks each slot or pool element in order. "this" denotes that
    // local element, while the shared command target stays immutable.
    for (unsigned i = 0; i < count; ++i) {
        ResourceCopyTarget current = target;
        bool indirect_this = false;
        if (target.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE) {
            current = ResourceCopyTarget();
            current.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
            current.SetCustomResource(PoolRangeElement(target.custom_resource_pool, first, i, false));
        } else if (target.IsRange()) {
            current.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;
            current.range_start.reset(); current.range_end.reset(); current.slot = first + i;
        } else if (current.type == ResourceCopyTargetType::THIS_RESOURCE) {
            // Preserve the entering meaning of CheckTextureOverride=this;
            // pointing this at the command's own THIS target would recurse.
            if (restore.original_this) {
                if (restore.original_this->type == ResourceCopyTargetType::THIS_RESOURCE) continue;
                current = *restore.original_this;
            } else {
                if (!state->resource) continue;
                indirect_this = true;
            }
        }
        if (!target.IsRange() && current.slot_expression) {
            const unsigned resolved = current.ResolveSlot(state);
            if (resolved == UINT_MAX) continue;
            current.slot = resolved; current.slot_expression.reset();
        }
        if (!target.IsRange() && current.custom_resource_pool && current.pool_dynamic_index_expression) {
            auto* resolved = current.GetCustomResource(state);
            current = ResourceCopyTarget(); current.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
            current.SetCustomResource(resolved);
        }
        state->this_target = indirect_this ? nullptr : &current;
        TextureOverrideMatches matches;
        current.FindTextureOverrides(state, nullptr, &matches);
        if (run_pre_and_post_together) {
            state->post = false;
            for (auto* match : matches) _RunCommandList(&match->command_list, state);
            state->post = true;
            for (auto* match : matches) _RunCommandList(&match->post_command_list, state);
            state->post = restore.original_post;
        } else {
            for (auto* match : matches)
                _RunCommandList(state->post ? &match->post_command_list : &match->command_list, state);
        }
    }
}

bool CheckTextureOverrideCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	if (run_pre_and_post_together)
		return (ignore_cto_pre && ignore_cto_post);

	if (post)
		return ignore_cto_post;
	return ignore_cto_pre;
}

ClearViewCommand::ClearViewCommand() :
	dsv_depth(0.0),
	dsv_stencil(0),
	clear_depth(false),
	clear_stencil(false),
	clear_uav_uint(false)
{
	memset(fval, 0, sizeof(fval));
	memset(uval, 0, sizeof(uval));
}

static bool UAVSupportsFloatClear(ID3D11UnorderedAccessView *uav)
{
	D3D11_UNORDERED_ACCESS_VIEW_DESC desc;

	// UAVs can be cleared as a float if their format is a float, snorm or
	// unorm, otherwise the clear will fail silently. I didn't include
	// partially typed or block compressed formats in the below list
	// because I doubt they would work (but haven't checked).

	uav->GetDesc(&desc);

	switch (desc.Format) {
		case DXGI_FORMAT_UNKNOWN:
			// Common case
			return false;
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_SNORM:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_SNORM:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16_SNORM:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8_SNORM:
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_SNORM:
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8_SNORM:
		case DXGI_FORMAT_A8_UNORM:
		case DXGI_FORMAT_R1_UNORM:
		case DXGI_FORMAT_R8G8_B8G8_UNORM:
		case DXGI_FORMAT_G8R8_G8B8_UNORM:
		case DXGI_FORMAT_B5G6R5_UNORM:
		case DXGI_FORMAT_B5G5R5A1_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_B4G4R4A4_UNORM:
			return true;
		default:
			return false;
	}
}

void ResetPerFrameLimitsCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (shader)
		shader->executions_this_frame = 0;

	if (resource)
		resource->copies_this_frame = 0;
}

void PresetCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (exclude)
		preset->Exclude();
	else
		preset->Trigger(this);
}

static UINT get_vertex_count_from_current_vb(ID3D11DeviceContext* mOrigContext1)
{
	ID3D11Buffer* vb;
	D3D11_BUFFER_DESC desc;
	UINT stride;
	UINT offset;

	// Using vb slot 0. This is kind of making an assumption that vb0 is
	// assigned and has per-vertex (not per-instance) data, but that's probably
	// going to be a fairly safe bet in almost every game. We could go to more
	// heorics to check other vertex buffers if slot 0 isn't assigned, and to
	// check the input layout to make sure it holds per-vertex data, but it's
	// probably not worth it, especially as there's no API to get the input
	// layout description, and while we have stored it in private data for
	// frame analysis purposes, querying private data is a slow and not
	// something we want to do in the hot path of the render pipeline.
	//
	// Let's just keep this simple and fast, and if a game comes along that
	// doesn't work with this the modder can always specify the vertex count
	// manually.
	mOrigContext1->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
	if (!vb)
		return 0;

	vb->GetDesc(&desc);
	vb->Release();

	return migoto::BufferElementCount(desc.ByteWidth, offset, stride);
}

static UINT get_index_count_from_current_ib(ID3D11DeviceContext *mOrigContext1)
{
	ID3D11Buffer *ib;
	D3D11_BUFFER_DESC desc;
	DXGI_FORMAT format;
	UINT offset;

	mOrigContext1->IAGetIndexBuffer(&ib, &format, &offset);
	if (!ib)
		return 0;

	ib->GetDesc(&desc);
	ib->Release();

	return migoto::IndexCount(desc.ByteWidth, offset, format);
}

class McpDrawProbe {
	HackerContext* context;
	DrawCallInfo call;
public:
	McpDrawProbe(CommandListState* state, const DrawCallInfo& info) :
		context(Dx11Mcp::capture_armed.load(std::memory_order_relaxed) ? state->mHackerContext : nullptr),
		call(info)
	{
		if (context) Dx11Mcp::OnDraw(context, call, true);
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::Draw(state->mHackerContext, call, true);
	}
	~McpDrawProbe()
	{
		if (context && Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(context, call, true, true);
	}
};

void DrawCommand::do_indirect_draw_call(CommandListState *state, const char *name,
		void (__stdcall ID3D11DeviceContext::*IndirectDrawCall)(THIS_
		ID3D11Buffer *pBufferForArgs,
		UINT AlignedByteOffsetForArgs))
{
	ID3D11Resource *resource = NULL;
	ID3D11View *view = NULL;
	UINT stride = 0;
	UINT offset = 0;
	UINT buf_size = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT arg = (UINT)args[0].evaluate(state);

	resource = indirect_buffer.GetResource(state, &view, &stride, &offset, &format, NULL);
	if (view)
		view->Release();

	if (!resource) {
		COMMAND_LIST_LOG(state, "[%S] %s(%p, %u) -> INDIRECT BUFFER IS NULL\n",
				ini_section.c_str(), name, resource, arg);
		return;
	}

	COMMAND_LIST_LOG(state, "[%S] %s(%p, %u)\n", ini_section.c_str(), name, resource, arg);

	std::optional<McpDrawProbe> probe;
	auto* buffer = static_cast<ID3D11Buffer*>(resource);
	if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed)) {
		const auto call = IndirectDrawCall == &ID3D11DeviceContext::DispatchIndirect ? DrawCall::DispatchIndirect :
			(IndirectDrawCall == &ID3D11DeviceContext::DrawIndexedInstancedIndirect ?
				DrawCall::DrawIndexedInstancedIndirect : DrawCall::DrawInstancedIndirect);
		probe.emplace(state, DrawCallInfo(call, 0, 0, 0, 0, 0, 0, &buffer, arg));
	}

    InvalidatePipelineResourceDataCaches(state->mOrigContext1,
        IndirectDrawCall == &ID3D11DeviceContext::DispatchIndirect);
	(state->mOrigContext1->*IndirectDrawCall)((ID3D11Buffer*)resource, arg);
	probe.reset();

	resource->Release();
}

void DrawCommand::eval_args(int nargs, INT result[5], CommandListState *state)
{
	for (int i = 0; i < nargs; i++)
		result[i] = (INT)args[i].evaluate(state);
}

bool DrawCommand::optimise(HackerDevice*)
{
	has_literal_args = false;
	if (type != DrawCommandType::DISPATCH && type != DrawCommandType::DRAW_INDEXED)
		return false;
	for (size_t i = 0; i < literal_args.size(); ++i) {
		const auto* operand = dynamic_cast<CommandListOperand*>(args[i].evaluatable.get());
		bool negate = false;
		if (!operand && type == DrawCommandType::DRAW_INDEXED) {
			// The parser represents a leading sign as a unary operator.
			const auto* sign = dynamic_cast<CommandListOperator*>(args[i].evaluatable.get());
			if (sign && !sign->lhs && (sign->token == L"-" || sign->token == L"+")) {
				operand = dynamic_cast<CommandListOperand*>(sign->rhs.get());
				negate = sign->token == L"-";
			}
		}
		if (!operand || operand->type != ParamOverrideType::VALUE)
			return false;
		const double value = negate ? -operand->val : operand->val;
		if (!std::isfinite(value) || value < INT_MIN || value > INT_MAX)
			return false;
		literal_args[i] = static_cast<INT>(value);
	}
	has_literal_args = true;
	return true;
}

void DrawCommand::eval_three_args(INT result[5], CommandListState* state)
{
	if (!has_literal_args || !G->ModRuntimeOptimizationsEnabled()) {
		eval_args(3, result, state);
		return;
	}
	std::copy(literal_args.begin(), literal_args.end(), result);
	if (auto* stats = state->slot_batch_stats) {
		if (type == DrawCommandType::DISPATCH)
			++stats->literal_dispatches;
		else
			++stats->literal_indexed_draws;
	}
}

void DrawCommand::run(CommandListState *state)
{
    if (state->slot_cache)
        state->slot_cache->Flush();
	HackerContext *mHackerContext = state->mHackerContext;
	ID3D11DeviceContext *mOrigContext1 = state->mOrigContext1;
	DrawCallInfo *info = state->call_info;
	UINT auto_count = 0;
	INT eargs[5];

	// If this command list was triggered from something currently skipped
	// due to hunting, we also skip any custom draw calls, so that if we
	// are replacing the original draw call we will still be able to see
	// the object being hunted.
	if (info && info->hunting_skip) {
		COMMAND_LIST_LOG(state, "[%S] Draw -> SKIPPED DUE TO HUNTING\n", ini_section.c_str());
		return;
	}

	if (!state->input_layout_overrides.empty()) {
		UpdateInputLayout(ini_section.c_str(), state);
		mHackerContext->OverrideInputLayout();
	}

	// Ensure IniParams are visible:
	CommandListFlushState(state);

	Profiling::injected_draw_calls++;

	switch (type) {
		case DrawCommandType::DRAW:
			eval_args(2, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] Draw(%u, %u)\n", ini_section.c_str(), eargs[0], eargs[1]);
			{
			    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
			    McpDrawProbe probe(state, DrawCallInfo(DrawCall::Draw, eargs[0], 0, 0, eargs[1], 0, 0, nullptr, 0));
			    mOrigContext1->Draw(eargs[0], eargs[1]);
			}
			break;
		case DrawCommandType::DRAW_AUTO:
			COMMAND_LIST_LOG(state, "[%S] DrawAuto()\n", ini_section.c_str());
			{
			    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
			    McpDrawProbe probe(state, DrawCallInfo(DrawCall::DrawAuto, 0, 0, 0, 0, 0, 0, nullptr, 0));
			    mOrigContext1->DrawAuto();
			}
			break;
		case DrawCommandType::DRAW_INDEXED:
			eval_three_args(eargs, state);
			COMMAND_LIST_LOG(state, "[%S] DrawIndexed(%u, %u, %i)\n", ini_section.c_str(), eargs[0], eargs[1], (INT)eargs[2]);
			{
			    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
			    McpDrawProbe probe(state, DrawCallInfo(DrawCall::DrawIndexed, 0, eargs[0], 0, eargs[2], eargs[1], 0, nullptr, 0));
			    mOrigContext1->DrawIndexed(eargs[0], eargs[1], (INT)eargs[2]);
			}
			break;
		case DrawCommandType::DRAW_INDEXED_INSTANCED:
			eval_args(5, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] DrawIndexedInstanced(%u, %u, %u, %i, %u)\n", ini_section.c_str(), eargs[0], eargs[1], eargs[2], (INT)eargs[3], eargs[4]);
			{
			    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
			    McpDrawProbe probe(state, DrawCallInfo(DrawCall::DrawIndexedInstanced, 0, eargs[0], eargs[1], eargs[3], eargs[2], eargs[4], nullptr, 0));
			    mOrigContext1->DrawIndexedInstanced(eargs[0], eargs[1], eargs[2], (INT)eargs[3], eargs[4]);
			}
			break;
		case DrawCommandType::DRAW_INSTANCED:
			eval_args(4, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] DrawInstanced(%u, %u, %u, %u)\n", ini_section.c_str(), eargs[0], eargs[1], eargs[2], eargs[3]);
			{
			    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
			    McpDrawProbe probe(state, DrawCallInfo(DrawCall::DrawInstanced, eargs[0], 0, eargs[1], eargs[2], 0, eargs[3], nullptr, 0));
			    mOrigContext1->DrawInstanced(eargs[0], eargs[1], eargs[2], eargs[3]);
			}
			break;
		case DrawCommandType::DISPATCH:
			eval_three_args(eargs, state);
			COMMAND_LIST_LOG(state, "[%S] Dispatch(%u, %u, %u)\n", ini_section.c_str(), eargs[0], eargs[1], eargs[2]);
			{
			    InvalidatePipelineResourceDataCaches(mOrigContext1, true);
			    McpDrawProbe probe(state, DrawCallInfo(DrawCall::Dispatch, 0, 0, 0, 0, 0, 0, nullptr, 0, eargs[0], eargs[1], eargs[2]));
			    mOrigContext1->Dispatch(eargs[0], eargs[1], eargs[2]);
			}
			break;
		case DrawCommandType::DRAW_INDEXED_INSTANCED_INDIRECT:
			do_indirect_draw_call(state, "DrawIndexedInstancedIndirect", &ID3D11DeviceContext::DrawIndexedInstancedIndirect);
			break;
		case DrawCommandType::DRAW_INSTANCED_INDIRECT:
			do_indirect_draw_call(state, "DrawInstancedIndirect", &ID3D11DeviceContext::DrawInstancedIndirect);
			break;
		case DrawCommandType::DISPATCH_INDIRECT:
			do_indirect_draw_call(state, "DispatchIndirect", &ID3D11DeviceContext::DispatchIndirect);
			break;
		case DrawCommandType::FROM_CALLER:
			if (!info) {
				COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> NO ACTIVE DRAW CALL\n", ini_section.c_str());
				break;
			}
			switch (info->type) {
				case DrawCall::DrawIndexedInstanced:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawIndexedInstanced(%u, %u, %u, %i, %u)\n", ini_section.c_str(), info->IndexCount, info->InstanceCount, info->FirstIndex, info->FirstVertex, info->FirstInstance);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->DrawIndexedInstanced(info->IndexCount, info->InstanceCount, info->FirstIndex, info->FirstVertex, info->FirstInstance);
					}
					break;
				case DrawCall::DrawInstanced:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawInstanced(%u, %u, %u, %u)\n", ini_section.c_str(), info->VertexCount, info->InstanceCount, info->FirstVertex, info->FirstInstance);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->DrawInstanced(info->VertexCount, info->InstanceCount, info->FirstVertex, info->FirstInstance);
					}
					break;
				case DrawCall::DrawIndexed:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawIndexed(%u, %u, %i)\n", ini_section.c_str(), info->IndexCount, info->FirstIndex, info->FirstVertex);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->DrawIndexed(info->IndexCount, info->FirstIndex, info->FirstVertex);
					}
					break;
				case DrawCall::Draw:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> Draw(%u, %u)\n", ini_section.c_str(), info->VertexCount, info->FirstVertex);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->Draw(info->VertexCount, info->FirstVertex);
					}
					break;
				case DrawCall::DrawInstancedIndirect:
					if (!info->indirect_buffer) {
						LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> DrawInstancedIndirect missing args\n");
						break;
					}
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawInstancedIndirect(0x%p, %u)\n", ini_section.c_str(), *info->indirect_buffer, info->args_offset);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->DrawInstancedIndirect(*info->indirect_buffer, info->args_offset);
					}
					break;
				case DrawCall::DrawIndexedInstancedIndirect:
					if (!info->indirect_buffer) {
						LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> DrawIndexedInstancedIndirect missing args\n");
						break;
					}
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawIndexedInstancedIndirect(0x%p, %u)\n", ini_section.c_str(), *info->indirect_buffer, info->args_offset);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->DrawIndexedInstancedIndirect(*info->indirect_buffer, info->args_offset);
					}
					break;
				case DrawCall::DispatchIndirect:
					if (!info->indirect_buffer) {
						LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> DispatchIndirect missing args\n");
						break;
					}
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DispatchIndirect(0x%p, %u)\n", ini_section.c_str(), *info->indirect_buffer, info->args_offset);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, true);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->DispatchIndirect(*info->indirect_buffer, info->args_offset);
					}
					break;
				case DrawCall::Dispatch:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> Dispatch(%u, %u, %u)\n", ini_section.c_str(), info->ThreadGroupCountX, info->ThreadGroupCountY, info->ThreadGroupCountZ);
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, true);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->Dispatch(info->ThreadGroupCountX, info->ThreadGroupCountY, info->ThreadGroupCountZ);
					}
					break;
				case DrawCall::DrawAuto:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawAuto()\n", ini_section.c_str());
					{
					    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
					    McpDrawProbe probe(state, *info);
					    mOrigContext1->DrawAuto();
					}
					break;
				default:
					LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> unknown draw call type\n");
					break;
			}
			break;
		case DrawCommandType::AUTO_VERTEX_COUNT:
			auto_count = get_vertex_count_from_current_vb(mOrigContext1);
			COMMAND_LIST_LOG(state, "[%S] draw = auto -> Draw(%u, 0)\n", ini_section.c_str(), auto_count);
			if (auto_count)
				{
				    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
				    McpDrawProbe probe(state, DrawCallInfo(DrawCall::Draw, auto_count, 0, 0, 0, 0, 0, nullptr, 0));
				    mOrigContext1->Draw(auto_count, 0);
				}
			else
				COMMAND_LIST_LOG(state, "  Unable to determine vertex count\n");
			break;
		case DrawCommandType::AUTO_INDEX_COUNT:
			auto_count = get_index_count_from_current_ib(mOrigContext1);
			COMMAND_LIST_LOG(state, "[%S] drawindexed = auto -> DrawIndexed(%u, 0, 0)\n", ini_section.c_str(), auto_count);
			if (auto_count)
				{
				    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
				    McpDrawProbe probe(state, DrawCallInfo(DrawCall::DrawIndexed, 0, auto_count, 0, 0, 0, 0, nullptr, 0));
				    mOrigContext1->DrawIndexed(auto_count, 0, 0);
				}
			else
				COMMAND_LIST_LOG(state, "  Unable to determine index count\n");
			break;
		case DrawCommandType::AUTO_INDEX_INSTANCE_COUNT:
			if (!info) {
				COMMAND_LIST_LOG(state, "[%S] drawindexedinstanced = auto -> NO ACTIVE DRAW CALL\n", ini_section.c_str());
				break;
			}
			auto_count = get_index_count_from_current_ib(mOrigContext1);
			COMMAND_LIST_LOG(state, "[%S] drawindexedinstanced = auto -> DrawIndexedInstanced(%u, %u, 0, 0, %u)\n", ini_section.c_str(), auto_count, info->InstanceCount, info->FirstInstance);
			if (auto_count)
				{
				    InvalidatePipelineResourceDataCaches(mOrigContext1, false);
				    McpDrawProbe probe(state, DrawCallInfo(DrawCall::DrawIndexedInstanced, 0, auto_count, info->InstanceCount, 0, 0, info->FirstInstance, nullptr, 0));
				    mOrigContext1->DrawIndexedInstanced(auto_count, info->InstanceCount, 0, 0, info->FirstInstance);
				}
			else
				COMMAND_LIST_LOG(state, "  Unable to determine index count\n");
			break;
	}
}

void StoreCommand::run(CommandListState* state)
{
	if ((!var && !pool_var.custom_resource_pool) || (var && (var->flags & VariableFlags::LOCKED)) || !offset_expression || !state ||
		!state->mHackerDevice || !state->mHackerContext || !state->mOrigContext1 || !state->mOrigDevice1 ||
		state->mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
		return;
	const auto offset = migoto::StoreByteOffset(offset_expression->evaluate(state));
	if (!offset)
		return;
	const uint64_t byte_offset = *offset;
	ResourceCopyTarget source = src;
	CustomResource* custom_source = nullptr;
	if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		custom_source = src.GetCustomResource(state);
		if (!custom_source) return;
		// Resolve a dynamic pool source once per invocation.
		source.SetCustomResource(custom_source);
	}
	Microsoft::WRL::ComPtr<ID3D11View> view;
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	ID3D11View* acquired_view = nullptr;
	resource.Attach(source.GetResource(state, &acquired_view, nullptr, nullptr, nullptr, nullptr, nullptr));
	view.Attach(acquired_view);
	if (!resource)
		return;
	D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
	resource->GetType(&dimension);
	if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
		return;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	if (FAILED(resource.As(&buffer)))
		return;
	D3D11_BUFFER_DESC desc = {};
	buffer->GetDesc(&desc);
	Microsoft::WRL::ComPtr<ID3D11Device> source_device;
	resource->GetDevice(source_device.GetAddressOf());
	Microsoft::WRL::ComPtr<ID3D11Device> context_device;
	state->mOrigContext1->GetDevice(context_device.GetAddressOf());
	Microsoft::WRL::ComPtr<IUnknown> source_identity, context_identity, state_identity;
	if (FAILED(source_device.As(&source_identity)) || FAILED(context_device.As(&context_identity)) ||
		FAILED(state->mOrigDevice1->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(state_identity.GetAddressOf()))) ||
		source_identity.Get() != context_identity.Get() || source_identity.Get() != state_identity.Get())
		return;
	if (byte_offset + sizeof(float) > desc.ByteWidth) {
        SetOutputValue(state, 0.0f);
        return;
    }

    uint64_t copy_offset = byte_offset;
    uint64_t copy_end = byte_offset + sizeof(float);
    if (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) {
        const uint64_t stride = desc.StructureByteStride;
        if (!stride) return;
        copy_offset = (byte_offset / stride) * stride;
        copy_end = ((copy_end + stride - 1) / stride) * stride;
    }
    if (copy_end > desc.ByteWidth || copy_end <= copy_offset) {
        SetOutputValue(state, 0.0f);
        return;
    }
    const UINT copy_size = static_cast<UINT>(copy_end - copy_offset);
    const size_t value_offset = static_cast<size_t>(byte_offset - copy_offset);

	float cached_value;
	if (TryReadResourceDataCache(resource.Get(), byte_offset, &cached_value, sizeof(cached_value))) {
		SetOutputValue(state, cached_value);
		return;
	}
	ID3D11Buffer* staging = state->mHackerContext->GetReadbackBuffer(copy_size);
	if (!staging) {
        SetOutputValue(state, 0.0f);
        return;
    }
	Microsoft::WRL::ComPtr<ID3D11Device> staging_device;
	Microsoft::WRL::ComPtr<IUnknown> staging_identity;
	staging->GetDevice(staging_device.GetAddressOf());
	if (FAILED(staging_device.As(&staging_identity)) || staging_identity.Get() != source_identity.Get())
		return;

	D3D11_BOX box = {};
	box.left = static_cast<UINT>(copy_offset);
	box.right = static_cast<UINT>(copy_end);
	box.bottom = box.back = 1;
	state->mOrigContext1->CopySubresourceRegion(staging, 0, 0, 0, 0, resource.Get(), 0, &box);
	D3D11_MAPPED_SUBRESOURCE mapped = {};
	Profiling::Sample sample(Profiling::readback_map_overhead, false);
	const HRESULT result = state->mOrigContext1->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
	sample.Finish(false);
	if (FAILED(result)) {
        SetOutputValue(state, 0.0f);
        return;
    }
	float value;
	memcpy(&value, static_cast<const uint8_t*>(mapped.pData) + value_offset, sizeof(value));
	state->mOrigContext1->Unmap(staging, 0);
	SetOutputValue(state, value);
}

void StoreCommand::SetOutputValue(CommandListState* state, float value)
{
	CommandListVariable* destination = var;
	if (!destination) {
		const auto* root = pool_var.custom_resource_pool ? pool_var.custom_resource_pool->ResolvePool() : nullptr;
		if (!root || !root->variable_template || (root->variable_template->flags & VariableFlags::LOCKED))
			return;
		// Check an existing locked element before an assignment can switch its
		// mixed/resource type or reset the opposite contents.
		float id;
		if (!pool_var.ResolvePoolIndex(state, &id)) return;
		// Do not use the parse-time STATIC pointer for assignment: it bypasses
		// type switching, opposite-state reset and update timestamps.
		const auto* existing = pool_var.custom_resource_pool->GetVariable(id, false, false, false);
		if (existing && (existing->flags & VariableFlags::LOCKED)) return;
		destination = pool_var.custom_resource_pool->GetVariable(id, false, false, true);
	}
	if (!destination || (destination->flags & VariableFlags::LOCKED))
		return;
	if (memcmp(&destination->fval, &value, sizeof(value)) != 0 && (destination->flags & VariableFlags::PERSIST))
		G->user_config_dirty |= 1;
	destination->fval = value;
}

void SkipCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "[%S] handling = skip\n", ini_section.c_str());

	if (state->call_info)
		state->call_info->skip = true;
	else
		COMMAND_LIST_LOG(state, "  No active draw call to skip\n");
}

void AbortCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "[%S] handling = abort\n", ini_section.c_str());

	state->aborted = true;
}

FrameAnalysisChangeOptionsCommand::FrameAnalysisChangeOptionsCommand(wstring *val)
{
	wchar_t *buf;
	size_t size = val->size() + 1;

	// parse_enum_option_string replaces spaces with NULLs, so it can't
	// operate on the buffer in the wstring directly. I could potentially
	// change it to work without modifying the string, but for now it's
	// easier to just make a copy of the string:
	buf = new wchar_t[size];
	wcscpy_s(buf, size, val->c_str());

	analyse_options = parse_enum_option_string<const wchar_t *, FrameAnalysisOptions, wchar_t *>
		(FrameAnalysisOptionNames, buf, NULL);

	delete [] buf;
}

void FrameAnalysisChangeOptionsCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	state->mHackerContext->FrameAnalysisTrigger(analyse_options);
}

bool FrameAnalysisChangeOptionsCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return (G->hunting == HUNTING_MODE_DISABLED || G->frame_analysis_registered == false);
}

struct ViewInfo {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool is_buffer_view = false;
    UINT first_element = 0;
    UINT num_elements = 0;
};

static ViewInfo GetViewInfo(ResourceCopyTargetType type, ID3D11View* view)
{
    ViewInfo info;
    if (!view)
        return info;
    switch (type) {
    case ResourceCopyTargetType::SHADER_RESOURCE: {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
        static_cast<ID3D11ShaderResourceView*>(view)->GetDesc(&desc);
        info.format = desc.Format;
        if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER) {
            info.is_buffer_view = true;
            info.first_element = desc.Buffer.FirstElement;
            info.num_elements = desc.Buffer.NumElements;
        } else if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX) {
            info.is_buffer_view = true;
            info.first_element = desc.BufferEx.FirstElement;
            info.num_elements = desc.BufferEx.NumElements;
        }
        break;
    }
    case ResourceCopyTargetType::RENDER_TARGET: {
        D3D11_RENDER_TARGET_VIEW_DESC desc = {};
        static_cast<ID3D11RenderTargetView*>(view)->GetDesc(&desc);
        info.format = desc.Format;
        if (desc.ViewDimension == D3D11_RTV_DIMENSION_BUFFER) {
            info.is_buffer_view = true;
            info.first_element = desc.Buffer.FirstElement;
            info.num_elements = desc.Buffer.NumElements;
        }
        break;
    }
    case ResourceCopyTargetType::DEPTH_STENCIL_TARGET: {
        D3D11_DEPTH_STENCIL_VIEW_DESC desc = {};
        static_cast<ID3D11DepthStencilView*>(view)->GetDesc(&desc);
        info.format = desc.Format;
        break;
    }
    case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW: {
        D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
        static_cast<ID3D11UnorderedAccessView*>(view)->GetDesc(&desc);
        info.format = desc.Format;
        if (desc.ViewDimension == D3D11_UAV_DIMENSION_BUFFER) {
            info.is_buffer_view = true;
            info.first_element = desc.Buffer.FirstElement;
            info.num_elements = desc.Buffer.NumElements;
        }
        break;
    }
    default: {
        // Custom resources cache a generic view; query its actual interface
        // rather than casting it to the pipeline target's guessed kind.
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        if (SUCCEEDED(view->QueryInterface(__uuidof(ID3D11ShaderResourceView), reinterpret_cast<void**>(srv.GetAddressOf()))))
            return GetViewInfo(ResourceCopyTargetType::SHADER_RESOURCE, srv.Get());
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(view->QueryInterface(__uuidof(ID3D11RenderTargetView), reinterpret_cast<void**>(rtv.GetAddressOf()))))
            return GetViewInfo(ResourceCopyTargetType::RENDER_TARGET, rtv.Get());
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
        if (SUCCEEDED(view->QueryInterface(__uuidof(ID3D11DepthStencilView), reinterpret_cast<void**>(dsv.GetAddressOf()))))
            return GetViewInfo(ResourceCopyTargetType::DEPTH_STENCIL_TARGET, dsv.Get());
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        if (SUCCEEDED(view->QueryInterface(__uuidof(ID3D11UnorderedAccessView), reinterpret_cast<void**>(uav.GetAddressOf()))))
            return GetViewInfo(ResourceCopyTargetType::UNORDERED_ACCESS_VIEW, uav.Get());
        break;
    }
    }
    return info;
}

static DXGI_FORMAT GetTextureFormat(ID3D11Resource* resource, D3D11_RESOURCE_DIMENSION dimension)
{
    switch (dimension) {
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC desc = {};
        static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
        return desc.Format;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC desc = {};
        static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
        return desc.Format;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC desc = {};
        static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
        return desc.Format;
    }
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

static void FillInMissingInfo(ResourceCopyTargetType type, ID3D11Resource* resource, ID3D11View* view,
    UINT* stride, UINT* offset, UINT* buf_size, DXGI_FORMAT* format, bool* buffer_cannot_bind_om_target = nullptr)
{
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    UINT physical_bytes = 0;
    UINT physical_stride = 0;
    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC desc = {};
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
        if (buffer_cannot_bind_om_target) {
            constexpr UINT aliasable_flags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_TILED;
            *buffer_cannot_bind_om_target = !(desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) &&
                !(desc.MiscFlags & aliasable_flags);
        }
        physical_bytes = desc.ByteWidth;
        physical_stride = desc.StructureByteStride;
        // Preserve explicit caller metadata (including CB bound length) while
        // retaining the existing whole-buffer fallback when no size was supplied.
        *buf_size = *buf_size ? std::min(*buf_size, physical_bytes) : physical_bytes;
        if (!*stride)
            *stride = desc.StructureByteStride;
    }
    if (view) {
        const ViewInfo info = GetViewInfo(type, view);
        if (*format == DXGI_FORMAT_UNKNOWN)
            *format = info.format;
        if (!*stride)
            *stride = dxgi_format_size(*format);
        if (info.is_buffer_view && dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
            const UINT view_stride = info.format == DXGI_FORMAT_UNKNOWN ? physical_stride : dxgi_format_size(info.format);
            const uint64_t first = uint64_t(info.first_element) * view_stride;
            const uint64_t bytes = uint64_t(info.num_elements) * view_stride;
            const uint64_t start = (std::min)(first, uint64_t(physical_bytes));
            const uint64_t end = start + (std::min)(bytes, uint64_t(physical_bytes) - start);
            if (!*offset)
                *offset = static_cast<UINT>(start);
            if (!*buf_size)
                *buf_size = static_cast<UINT>(end);
        }
    }
    if (*format == DXGI_FORMAT_UNKNOWN)
        *format = GetTextureFormat(resource, dimension);
    *stride = migoto::BufferBindingStride(*stride, *format, *buf_size);
}

static std::wstring DumpRangeLabel(double first, unsigned index)
{
    double value = first + index;
    if (value == 0) value = 0; // Match integer zero for negative fractions.
    wchar_t label[96] = {};
    swprintf_s(label, _countof(label), L"%.0f", value);
    return label;
}

void FrameAnalysisDumpCommand::run(CommandListState* state)
{
    if (!G->analyse_frame) return;
    COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
    unsigned first = target.slot, count = 1;
    double raw_first = 0;
    if (target.IsRange() && !target.ResolveRange(state, &first, &count, &raw_first)) return;
    for (unsigned i = 0; i < count; ++i) {
        ResourceCopyTarget current = target;
        std::wstring name = target_name;
        if (target.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE) {
            current = ResourceCopyTarget(); current.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
            current.SetCustomResource(PoolRangeElement(target.custom_resource_pool, first, i, false));
            name += L"-" + DumpRangeLabel(raw_first, i);
        } else if (target.IsRange()) {
            current.slot = first + i;
            current.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;
            current.range_start.reset(); current.range_end.reset();
            name += L"-" + DumpRangeLabel(raw_first, i);
        }
        UINT stride = 0, offset = 0, size = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D11Resource> resource;
        Microsoft::WRL::ComPtr<ID3D11View> view;
        ID3D11View* raw = nullptr;
        resource.Attach(current.GetResource(state, &raw, &stride, &offset, &format, &size));
        view.Attach(raw);
        if (!resource) continue;
        FillInMissingInfo(current.type, resource.Get(), view.Get(), &stride, &offset, &size, &format);
        state->mHackerContext->FrameAnalysisDump(resource.Get(), analyse_options, name.c_str(), format, stride, offset);
    }
}

bool FrameAnalysisDumpCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return (G->hunting == HUNTING_MODE_DISABLED || G->frame_analysis_registered == false);
}

UpscalingFlipBBCommand::UpscalingFlipBBCommand(wstring section) :
	ini_section(section)
{
	G->upscaling_command_list_using_explicit_bb_flip = true;
}

UpscalingFlipBBCommand::~UpscalingFlipBBCommand()
{
	G->upscaling_command_list_using_explicit_bb_flip = false;
}

void UpscalingFlipBBCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "[%S] special = upscaling_switch_bb\n", ini_section.c_str());

	G->bb_is_upscaling_bb = false;
}

static void BeforeCustomShaderOutputWrite(CommandListState* state);

void Draw3DMigotoOverlayCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "[%S] special = draw_3dmigoto_overlay\n", ini_section.c_str());

	HackerSwapChain *mHackerSwapChain = state->mHackerDevice->GetHackerSwapChain();
	if (mHackerSwapChain && mHackerSwapChain->mOverlay) {
		BeforeCustomShaderOutputWrite(state);
		mHackerSwapChain->mOverlay->DrawOverlay();
		G->suppress_overlay = true;
	}
}

void CopyCommandListCommand::run(CommandListState* state)
{
    CommandList* pre = src ? src->command_list.ResolveCommandList() : nullptr;
    CommandList* post = src ? src->post_command_list.ResolveCommandList() : nullptr;
    if (failed_reference && failed_destination == dst &&
        failed_pre_root == pre && failed_post_root == post)
        return;
    failed_reference = false;
    if (pre == &dst->command_list || post == &dst->post_command_list ||
        (pre == &dst->post_command_list && post == &dst->command_list)) {
        failed_reference = true;
        failed_destination = dst;
        failed_pre_root = pre;
        failed_post_root = post;
        LogOverlayW(LOG_WARNING, L"Ignoring cyclic command list callback %ls\n", dst->command_list.ini_section.c_str());
        return;
    }
    COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
    dst->command_list.SetSourceCommandList(pre);
    dst->post_command_list.SetSourceCommandList(post);
}

CustomShader::CustomShader() :
	vs_override(false), hs_override(false), ds_override(false),
	gs_override(false), ps_override(false), cs_override(false),
	vs(NULL), hs(NULL), ds(NULL), gs(NULL), ps(NULL), cs(NULL),
	vs_bytecode(NULL), hs_bytecode(NULL), ds_bytecode(NULL),
	gs_bytecode(NULL), ps_bytecode(NULL), cs_bytecode(NULL),
	blend_override(0), blend_state(NULL),
	blend_sample_mask(0xffffffff), blend_sample_mask_merge_mask(0xffffffff),
	depth_stencil_override(0), depth_stencil_state(NULL),
	stencil_ref(0), stencil_ref_mask(~0),
	rs_override(0), rs_state(NULL),
	topology(D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED),
	substantiated(false),
	max_executions_per_frame(0),
	frame_no(0),
	executions_this_frame(0),
	sampler_override(0),
	sampler_state(nullptr),
	compile_flags(D3DCompileFlags::OPTIMIZATION_LEVEL3)
{
	int i;

	for (i = 0; i < 4; i++) {
		blend_factor[i] = 1.0f;
		blend_factor_merge_mask[i] = ~0;
	}
}

CustomShader::~CustomShader()
{
	if (vs)
		vs->Release();
	if (hs)
		hs->Release();
	if (ds)
		ds->Release();
	if (gs)
		gs->Release();
	if (ps)
		ps->Release();
	if (cs)
		cs->Release();

	if (blend_state)
		blend_state->Release();
	if (depth_stencil_state)
		depth_stencil_state->Release();
	if (rs_state)
		rs_state->Release();

	if (vs_bytecode)
		vs_bytecode->Release();
	if (hs_bytecode)
		hs_bytecode->Release();
	if (ds_bytecode)
		ds_bytecode->Release();
	if (gs_bytecode)
		gs_bytecode->Release();
	if (ps_bytecode)
		ps_bytecode->Release();
	if (cs_bytecode)
		cs_bytecode->Release();
	if (sampler_state)
		sampler_state->Release();
}

static bool load_cached_shader(FILETIME hlsl_timestamp, wchar_t *cache_path, ID3DBlob **ppBytecode)
{
	FILETIME cache_timestamp;
	HANDLE f_cache;
	DWORD filesize, readsize;

	f_cache = CreateFile(cache_path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f_cache == INVALID_HANDLE_VALUE)
		return false;

	if (!GetFileTime(f_cache, NULL, NULL, &cache_timestamp)
	 || CompareFileTime(&hlsl_timestamp, &cache_timestamp)) {
		LogInfo("    Discarding stale cached shader: %S\n", cache_path);
		goto err_close;
	}

	filesize = GetFileSize(f_cache, 0);
	if (filesize == INVALID_FILE_SIZE || filesize < 32) {
		LogInfo("    Discarding invalid cached shader (size=%lu): %S\n", filesize, cache_path);
		goto err_close;
	}
	if (FAILED(D3DCreateBlob(filesize, ppBytecode))) {
		LogInfo("    D3DCreateBlob failed\n");
		goto err_close;
	}

	if (!ReadFile(f_cache, (*ppBytecode)->GetBufferPointer(), (DWORD)(*ppBytecode)->GetBufferSize(), &readsize, 0)
			|| readsize != filesize) {
		LogInfo("    Error reading cached shader\n");
		goto err_free;
	}

	if (!migoto::IsValidDxbcContainer((*ppBytecode)->GetBufferPointer(), filesize)) {
		LogInfo("    Discarding incompatible non-DXBC cached shader: %S\n", cache_path);
		goto err_free;
	}

	LogInfo("    Loaded cached shader: %S\n", cache_path);
	CloseHandle(f_cache);
	return true;

err_free:
	(*ppBytecode)->Release();
	*ppBytecode = NULL;
err_close:
	CloseHandle(f_cache);
	return false;
}

static const D3D_SHADER_MACRO vs_macros[] = { "VERTEX_SHADER", "", NULL, NULL };
static const D3D_SHADER_MACRO hs_macros[] = { "HULL_SHADER", "", NULL, NULL };
static const D3D_SHADER_MACRO ds_macros[] = { "DOMAIN_SHADER", "", NULL, NULL };
static const D3D_SHADER_MACRO gs_macros[] = { "GEOMETRY_SHADER", "", NULL, NULL };
static const D3D_SHADER_MACRO ps_macros[] = { "PIXEL_SHADER", "", NULL, NULL };
static const D3D_SHADER_MACRO cs_macros[] = { "COMPUTE_SHADER", "", NULL, NULL };

// This is similar to the other compile routines, but still distinct enough to
// get it's own function for now - TODO: Refactor out the common code
bool CustomShader::compile(char type, wchar_t *filename, const wstring *wname, const wstring *namespace_path)
{
	wchar_t wpath[MAX_PATH], cache_path[MAX_PATH];
	HANDLE f;
	DWORD srcDataSize, readSize;
	vector<char> srcData;
	HRESULT hr;
	char shaderModel[7];
	ID3DBlob **ppBytecode = NULL;
	ID3DBlob *pErrorMsgs = NULL;
	const D3D_SHADER_MACRO *macros = NULL;
	bool found = false;
	FILETIME timestamp;

	LogInfo("  %cs=%S\n", type, filename);

	switch(type) {
		case 'v':
			ppBytecode = &vs_bytecode;
			macros = vs_macros;
			vs_override = true;
			break;
		case 'h':
			ppBytecode = &hs_bytecode;
			macros = hs_macros;
			hs_override = true;
			break;
		case 'd':
			ppBytecode = &ds_bytecode;
			macros = ds_macros;
			ds_override = true;
			break;
		case 'g':
			ppBytecode = &gs_bytecode;
			macros = gs_macros;
			gs_override = true;
			break;
		case 'p':
			ppBytecode = &ps_bytecode;
			macros = ps_macros;
			ps_override = true;
			break;
		case 'c':
			ppBytecode = &cs_bytecode;
			macros = cs_macros;
			cs_override = true;
			break;
		default:
			// Should not happen
			LogOverlay(LOG_DIRE, "CustomShader::compile: invalid shader type\n");
			goto err;
	}

	// Special value to unbind the shader instead:
	if (!_wcsicmp(filename, L"null"))
		return false;

	// If this section was not in the main d3dx.ini, look
	// for a file relative to the config it came from
	// first, then try relative to the 3DMigoto directory:
	found = false;
	if (!namespace_path->empty()) {
		DWORD moduleLength = GetModuleFileName(migoto_handle, wpath, MAX_PATH);
		wchar_t *moduleBase = moduleLength && moduleLength < static_cast<DWORD>(MAX_PATH) ? wcsrchr(wpath, L'\\') : NULL;
		if (!moduleBase) {
			LogOverlay(LOG_DIRE, "CustomShader::compile: module path missing or too long\n");
			goto err;
		}
		moduleBase[1] = 0;
		if (!AppendPathBounded(wpath, _countof(wpath), namespace_path->c_str()) ||
			!AppendPathBounded(wpath, _countof(wpath), filename)) {
			LogOverlay(LOG_DIRE, "CustomShader::compile: namespaced shader path too long, rejected\n");
			goto err;
		}
		if (GetFileAttributes(wpath) != INVALID_FILE_ATTRIBUTES)
			found = true;
	}
	if (!found) {
		DWORD moduleLength = GetModuleFileName(migoto_handle, wpath, MAX_PATH);
		wchar_t *moduleBase = moduleLength && moduleLength < static_cast<DWORD>(MAX_PATH) ? wcsrchr(wpath, L'\\') : NULL;
		if (!moduleBase) {
			LogOverlay(LOG_DIRE, "CustomShader::compile: GetModuleFileName failed or path too long\n");
			goto err;
		}
		moduleBase[1] = 0;
		if (!AppendPathBounded(wpath, _countof(wpath), filename)) {
			LogOverlay(LOG_DIRE, "CustomShader::compile: shader path too long, rejected\n");
			goto err;
		}
	}

	f = CreateFile(wpath, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		LogOverlayW(LOG_WARNING, L"Shader not found: %ls\n", wpath);
		goto err;
	}

	// Currently always using shader model 5, could allow this to be
	// overridden in the future:
	_snprintf_s(shaderModel, 7, 7, "%cs_5_0", type);

	// XXX: If we allow the compilation to be customised further (e.g. with
	// addition preprocessor defines), make the cache filename unique for
	// each possible combination
	{
		wchar_t *ext = wcsrchr(wpath, L'.');
		if (ext > wcsrchr(wpath, L'\\'))
			swprintf_s(cache_path, MAX_PATH, L"%.*s.%S.%x.bin", (int)(ext - wpath), wpath, shaderModel, (UINT)compile_flags);
		else
			swprintf_s(cache_path, MAX_PATH, L"%s.%S.%x.bin", wpath, shaderModel, (UINT)compile_flags);
	}

	GetFileTime(f, NULL, NULL, &timestamp);
	if (load_cached_shader(timestamp, cache_path, ppBytecode)) {
		CloseHandle(f);
		return false;
	}

	srcDataSize = GetFileSize(f, 0);
	srcData.resize(srcDataSize);

	if (!ReadFile(f, srcData.data(), srcDataSize, &readSize, 0)
			|| srcDataSize != readSize) {
		LogInfo("    Error reading HLSL file\n");
		goto err_close;
	}
	CloseHandle(f);

	// TODO: Add #defines for IniParams. Define a macro
	// for the type of shader, and maybe allow more defines to be specified
	// in the ini

	hr = CompileShaderWithUnicodePath(srcData.data(), srcDataSize, wpath, macros,
		"main", shaderModel, (UINT)compile_flags, 0, ppBytecode, &pErrorMsgs);

	if (pErrorMsgs) {
		LPVOID errMsg = pErrorMsgs->GetBufferPointer();
		LogInfo("--------------------------------------------- BEGIN ---------------------------------------------\n");
		LogOverlay(LOG_NOTICE, "%s\n", static_cast<const char*>(errMsg));
		LogInfo("---------------------------------------------- END ----------------------------------------------\n");
		pErrorMsgs->Release();
	}

	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"Error compiling custom shader %ls\n", wpath);
		goto err;
	}

	if (G->CACHE_SHADERS) {
		FILE *fw;

		wfopen_ensuring_access(&fw, cache_path, L"wb");
		if (fw) {
			LogInfo("    Storing compiled shader to %S\n", cache_path);
			fwrite((*ppBytecode)->GetBufferPointer(), 1, (*ppBytecode)->GetBufferSize(), fw);
			fclose(fw);

			set_file_last_write_time(cache_path, &timestamp);
		} else
			LogInfo("    Error writing compiled shader to %S\n", cache_path);
	}

	return false;
err_close:
	CloseHandle(f);
err:
	return true;
}

void CustomShader::substantiate(ID3D11Device *mOrigDevice1)
{
	if (substantiated)
		return;
	substantiated = true;

	const auto remember_shader = [&](ID3D11DeviceChild* shader, ID3DBlob* blob, const wchar_t* stage) {
		if (shader && Dx11Mcp::enabled.load(std::memory_order_relaxed)) {
			const auto bytes = blob->GetBufferPointer();
			const auto size = blob->GetBufferSize();
			Dx11Mcp::RememberShader(shader, ComputeDx11ShaderHash(bytes, size), stage,
				bytes, size, command_list.ini_section.c_str());
		}
	};

	const auto log_create_failure = [&](HRESULT hr, const wchar_t* stage) {
		if (FAILED(hr)) {
			LogOverlayW(LOG_WARNING, L"Error creating custom %ls shader for [%ls]: 0x%08lx\n",
				stage, command_list.ini_section.c_str(), static_cast<unsigned long>(hr));
		}
	};

	if (vs_bytecode) {
		log_create_failure(mOrigDevice1->CreateVertexShader(vs_bytecode->GetBufferPointer(), vs_bytecode->GetBufferSize(), NULL, &vs), L"vs");
		CleanupShaderMaps(vs);
		remember_shader(vs, vs_bytecode, L"vs");
		vs_bytecode->Release();
		vs_bytecode = NULL;
	}
	if (hs_bytecode) {
		log_create_failure(mOrigDevice1->CreateHullShader(hs_bytecode->GetBufferPointer(), hs_bytecode->GetBufferSize(), NULL, &hs), L"hs");
		CleanupShaderMaps(hs);
		remember_shader(hs, hs_bytecode, L"hs");
		hs_bytecode->Release();
		hs_bytecode = NULL;
	}
	if (ds_bytecode) {
		log_create_failure(mOrigDevice1->CreateDomainShader(ds_bytecode->GetBufferPointer(), ds_bytecode->GetBufferSize(), NULL, &ds), L"ds");
		CleanupShaderMaps(ds);
		remember_shader(ds, ds_bytecode, L"ds");
		ds_bytecode->Release();
		ds_bytecode = NULL;
	}
	if (gs_bytecode) {
		log_create_failure(mOrigDevice1->CreateGeometryShader(gs_bytecode->GetBufferPointer(), gs_bytecode->GetBufferSize(), NULL, &gs), L"gs");
		CleanupShaderMaps(gs);
		remember_shader(gs, gs_bytecode, L"gs");
		gs_bytecode->Release();
		gs_bytecode = NULL;
	}
	if (ps_bytecode) {
		log_create_failure(mOrigDevice1->CreatePixelShader(ps_bytecode->GetBufferPointer(), ps_bytecode->GetBufferSize(), NULL, &ps), L"ps");
		CleanupShaderMaps(ps);
		remember_shader(ps, ps_bytecode, L"ps");
		ps_bytecode->Release();
		ps_bytecode = NULL;
	}
	if (cs_bytecode) {
		log_create_failure(mOrigDevice1->CreateComputeShader(cs_bytecode->GetBufferPointer(), cs_bytecode->GetBufferSize(), NULL, &cs), L"cs");
		CleanupShaderMaps(cs);
		remember_shader(cs, cs_bytecode, L"cs");
		cs_bytecode->Release();
		cs_bytecode = NULL;
	}

	if (blend_override == 1) // 2 will merge the blend state at draw time
		mOrigDevice1->CreateBlendState(&blend_desc, &blend_state);

	if (depth_stencil_override == 1) // 2 will merge depth/stencil state at draw time
		mOrigDevice1->CreateDepthStencilState(&depth_stencil_desc, &depth_stencil_state);

	if (rs_override == 1) // 2 will merge rasterizer state at draw time
		mOrigDevice1->CreateRasterizerState(&rs_desc, &rs_state);

	if (sampler_override == 1)
		mOrigDevice1->CreateSamplerState(&sampler_desc, &sampler_state);
}

// Similar to memcpy, but also takes a mask. Any bits in the mask that are set
// to 0 will be unchanged in the destination, while bits that are set to 1 will
// be copied from the source buffer.
static void memcpy_masked_merge(void *dest, void *src, void *mask, size_t n)
{
	char *c_dest = (char*)dest;
	char *c_src = (char*)src;
	char *c_mask = (char*)mask;
	size_t i;

	for (i = 0; i < n; i++)
		c_dest[i] = c_dest[i] & ~c_mask[i] | c_src[i] & c_mask[i];
}

void CustomShader::merge_blend_states(ID3D11BlendState *src_state, FLOAT src_blend_factor[4], UINT src_sample_mask, ID3D11Device *mOrigDevice1)
{
	if (blend_override != 2)
		return;

	for (int i = 0; i < 4; i++) {
		if (blend_factor_merge_mask[i])
			blend_factor[i] = src_blend_factor[i];
	}
	blend_sample_mask = blend_sample_mask & ~blend_sample_mask_merge_mask | src_sample_mask & blend_sample_mask_merge_mask;
	const bool reuse_state = G->ModRuntimeOptimizationsEnabled();
	if (reuse_state && blend_state && merged_blend_source.matches(mOrigDevice1, src_state))
		return;

	if (blend_state)
		blend_state->Release();
	blend_state = NULL;

	D3D11_BLEND_DESC src_desc{};
	if (src_state) {
		src_state->GetDesc(&src_desc);
	} else {
		// There is no state set, so DX will be using defaults. Set the
		// source description to the defaults so the merge will still
		// work as expected:
		src_desc.AlphaToCoverageEnable = FALSE;
		src_desc.IndependentBlendEnable = FALSE;
		for (int i = 0; i < 8; i++) {
			src_desc.RenderTarget[i].BlendEnable = FALSE;
			src_desc.RenderTarget[i].SrcBlend = D3D11_BLEND_ONE;
			src_desc.RenderTarget[i].DestBlend = D3D11_BLEND_ZERO;
			src_desc.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
			src_desc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
			src_desc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ZERO;
			src_desc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
			src_desc.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		}
	}

	memcpy_masked_merge(&blend_desc, &src_desc, &blend_mask, sizeof(D3D11_BLEND_DESC));
	mOrigDevice1->CreateBlendState(&blend_desc, &blend_state);
	merged_blend_source.remember(mOrigDevice1, src_state, reuse_state ? blend_state : nullptr);
}

void CustomShader::merge_depth_stencil_states(ID3D11DepthStencilState *src_state, UINT src_stencil_ref, ID3D11Device *mOrigDevice1)
{
	if (depth_stencil_override != 2)
		return;

	stencil_ref = stencil_ref & ~stencil_ref_mask | src_stencil_ref & stencil_ref_mask;
	const bool reuse_state = G->ModRuntimeOptimizationsEnabled();
	if (reuse_state && depth_stencil_state && merged_depth_source.matches(mOrigDevice1, src_state))
		return;

	if (depth_stencil_state)
		depth_stencil_state->Release();
	depth_stencil_state = NULL;

	D3D11_DEPTH_STENCIL_DESC src_desc{};
	if (src_state) {
		src_state->GetDesc(&src_desc);
	} else {
		// There is no state set, so DX will be using defaults. Set the
		// source description to the defaults so the merge will still
		// work as expected:
		src_desc.DepthEnable = TRUE;
		src_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		src_desc.DepthFunc = D3D11_COMPARISON_LESS;
		src_desc.StencilEnable = FALSE;
		src_desc.StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
		src_desc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
		src_desc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
		src_desc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
		src_desc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
		src_desc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
		src_desc.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
		src_desc.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
		src_desc.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
		src_desc.BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
	}

	memcpy_masked_merge(&depth_stencil_desc, &src_desc, &depth_stencil_mask, sizeof(D3D11_DEPTH_STENCIL_DESC));
	mOrigDevice1->CreateDepthStencilState(&depth_stencil_desc, &depth_stencil_state);
	merged_depth_source.remember(mOrigDevice1, src_state, reuse_state ? depth_stencil_state : nullptr);
}

void CustomShader::merge_rasterizer_states(ID3D11RasterizerState *src_state, ID3D11Device *mOrigDevice1)
{
	if (rs_override != 2)
		return;

	const bool reuse_state = G->ModRuntimeOptimizationsEnabled();
	if (reuse_state && rs_state && merged_rs_source.matches(mOrigDevice1, src_state))
		return;

	if (rs_state)
		rs_state->Release();
	rs_state = NULL;

	D3D11_RASTERIZER_DESC src_desc{};
	if (src_state) {
		src_state->GetDesc(&src_desc);
	} else {
		// There is no state set, so DX will be using defaults. Set the
		// source description to the defaults so the merge will still
		// work as expected:
		src_desc.FillMode = D3D11_FILL_SOLID;
		src_desc.CullMode = D3D11_CULL_BACK;
		src_desc.FrontCounterClockwise = FALSE;
		src_desc.DepthBias = 0;
		src_desc.SlopeScaledDepthBias = 0.0f;
		src_desc.DepthBiasClamp = 0.0f;
		src_desc.DepthClipEnable = TRUE;
		src_desc.ScissorEnable = FALSE;
		src_desc.MultisampleEnable = FALSE;
		src_desc.AntialiasedLineEnable = FALSE;
	}

	memcpy_masked_merge(&rs_desc, &src_desc, &rs_mask, sizeof(D3D11_RASTERIZER_DESC));

	mOrigDevice1->CreateRasterizerState(&rs_desc, &rs_state);
	merged_rs_source.remember(mOrigDevice1, src_state, reuse_state ? rs_state : nullptr);
}

struct saved_shader_inst
{
	ID3D11ClassInstance *instances[256];
	UINT num_instances;

	saved_shader_inst() :
		num_instances(0)
	{}

	~saved_shader_inst()
	{
		UINT i;

		for (i = 0; i < num_instances; i++) {
			if (instances[i])
				instances[i]->Release();
		}
	}
};

class CustomShaderStateScope {
	CommandListState* state;
	CustomShaderStateScope* previous;
	UINT viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	struct OMState outputs;
	bool viewport_saved = false;
	bool outputs_saved = false;

	static bool MayOverlapOmUav(ID3D11UnorderedAccessView* compute_view, ID3D11UnorderedAccessView* const* views, UINT count)
	{
		// The legacy restore only covers the first eight slots. Preserve its
		// behavior whenever the runtime reports an extended OM binding.
		for (UINT slot = D3D11_PS_CS_UAV_REGISTER_COUNT; slot < count; ++slot)
			if (views[slot])
				return true;
		Microsoft::WRL::ComPtr<ID3D11Resource> compute_resource;
		Microsoft::WRL::ComPtr<IUnknown> source_identity;
		for (UINT slot = 0; slot < D3D11_PS_CS_UAV_REGISTER_COUNT; ++slot) {
			if (!views[slot])
				continue;
			if (!compute_resource) {
				compute_view->GetResource(compute_resource.GetAddressOf());
				if (!compute_resource)
					return true;
			}
			Microsoft::WRL::ComPtr<ID3D11Resource> bound_resource;
			views[slot]->GetResource(bound_resource.GetAddressOf());
			if (!bound_resource || bound_resource.Get() == compute_resource.Get())
				return true;
			if (!source_identity && (FAILED(compute_resource.As(&source_identity)) || !source_identity))
				return true;
			Microsoft::WRL::ComPtr<IUnknown> bound_identity;
			if (FAILED(bound_resource.As(&bound_identity)) || !bound_identity || bound_identity.Get() == source_identity.Get())
				return true;
		}
		return false;
	}

public:
	explicit CustomShaderStateScope(CommandListState* state)
		: state(state), previous(state->custom_shader_scope)
	{
		state->custom_shader_scope = this;
	}

	void SaveViewports()
	{
		if (viewport_saved)
			return;
		state->mOrigContext1->RSGetViewports(&viewport_count, viewports);
		viewport_saved = true;
	}

	void SaveOutputs(ID3D11UnorderedAccessView** captured_uavs = nullptr)
	{
		if (outputs_saved)
			return;
		save_om_state(state->mOrigContext1, &outputs, captured_uavs);
		outputs_saved = true;
		if (state->slot_batch_stats)
			++state->slot_batch_stats->om_saves;
	}

	void SaveOutputsBeforeComputeUav(ID3D11UnorderedAccessView* view, UINT om_uav_slots)
	{
		if (outputs_saved)
			return;
		if (!om_uav_slots || !state->mHackerContext ||
			state->mHackerContext->GetPassThroughOrigContext1() != state->mOrigContext1 ||
			state->mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
			SaveOutputs();
			return;
		}
		// The UAV's backing buffer cannot be bound as an RTV or DSV.
		// Only the OM UAV bindings can alias it. Read them live; nothing
		// about the context's bindings is cached between commands.
		RetainedBindings<ID3D11UnorderedAccessView, D3D11_1_UAV_SLOT_COUNT> views(om_uav_slots);
		state->mOrigContext1->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, om_uav_slots, views.values);
		if (state->slot_batch_stats)
			++state->slot_batch_stats->om_uav_probes;
		if (MayOverlapOmUav(view, views.values, om_uav_slots))
			SaveOutputs(views.values);
	}

	void Restore()
	{
		if (viewport_saved) {
			state->mOrigContext1->RSSetViewports(viewport_count, viewports);
			viewport_saved = false;
		}
		if (outputs_saved) {
			if (state->slot_cache)
				state->slot_cache->OnOutputsChanged();
			restore_om_state(state->mOrigContext1, &outputs);
			outputs_saved = false;
			if (state->slot_batch_stats)
				++state->slot_batch_stats->om_restores;
		}
	}

	~CustomShaderStateScope()
	{
		Restore();
		state->custom_shader_scope = previous;
	}
};

static void BeforeCustomShaderOutputWrite(CommandListState* state)
{
	if (state->custom_shader_scope)
		state->custom_shader_scope->SaveOutputs();
}

void RunCustomShaderCommand::run(CommandListState *state)
{
	ID3D11Device *mOrigDevice1 = state->mOrigDevice1;
	ID3D11DeviceContext *mOrigContext1 = state->mOrigContext1;
	ID3D11VertexShader *saved_vs = NULL;
	ID3D11HullShader *saved_hs = NULL;
	ID3D11DomainShader *saved_ds = NULL;
	ID3D11GeometryShader *saved_gs = NULL;
	ID3D11PixelShader *saved_ps = NULL;
	ID3D11ComputeShader *saved_cs = NULL;
	ID3D11BlendState *saved_blend = NULL;
	ID3D11DepthStencilState *saved_depth_stencil = NULL;
	ID3D11RasterizerState *saved_rs = NULL;
	FLOAT saved_blend_factor[4];
	UINT saved_sample_mask;
	UINT saved_stencil_ref;
	bool saved_post;
	UINT i;
	D3D11_PRIMITIVE_TOPOLOGY saved_topology;
	UINT num_sampler = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
	ID3D11SamplerState* saved_sampler_states[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];

	for (UINT i = 0; i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT; ++i)
	{
		saved_sampler_states[i] = nullptr;
	}

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (custom_shader->max_executions_per_frame) {
		if (custom_shader->frame_no != G->frame_no) {
			custom_shader->frame_no = G->frame_no;
			custom_shader->executions_this_frame = 1;
		} else if (custom_shader->executions_this_frame++ >= custom_shader->max_executions_per_frame) {
			COMMAND_LIST_LOG(state, "  max_executions_per_frame exceeded\n");
			Profiling::max_executions_per_frame_exceeded++;
			return;
		}
	}

	custom_shader->substantiate(mOrigDevice1);

	saved_shader_inst vs_inst, hs_inst, ds_inst, gs_inst, ps_inst, cs_inst;

	// Assign custom shaders first before running the command lists, and
	// restore them last. This is so that if someone was injecting a
	// sequence of pixel shaders that all shared a common vertex shader
	// we can avoid having to repeatedly save & restore the vertex shader
	// by calling the next shader in sequence from the command list after
	// the draw call.

	if (custom_shader->vs_override) {
		mOrigContext1->VSGetShader(&saved_vs, vs_inst.instances, &vs_inst.num_instances);
		mOrigContext1->VSSetShader(custom_shader->vs, NULL, 0);
	}
	if (custom_shader->hs_override) {
		mOrigContext1->HSGetShader(&saved_hs, hs_inst.instances, &hs_inst.num_instances);
		mOrigContext1->HSSetShader(custom_shader->hs, NULL, 0);
	}
	if (custom_shader->ds_override) {
		mOrigContext1->DSGetShader(&saved_ds, ds_inst.instances, &ds_inst.num_instances);
		mOrigContext1->DSSetShader(custom_shader->ds, NULL, 0);
	}
	if (custom_shader->gs_override) {
		mOrigContext1->GSGetShader(&saved_gs, gs_inst.instances, &gs_inst.num_instances);
		mOrigContext1->GSSetShader(custom_shader->gs, NULL, 0);
	}
	if (custom_shader->ps_override) {
		mOrigContext1->PSGetShader(&saved_ps, ps_inst.instances, &ps_inst.num_instances);
		mOrigContext1->PSSetShader(custom_shader->ps, NULL, 0);
	}
	if (custom_shader->cs_override) {
		mOrigContext1->CSGetShader(&saved_cs, cs_inst.instances, &cs_inst.num_instances);
		mOrigContext1->CSSetShader(custom_shader->cs, NULL, 0);
	}
	if (custom_shader->blend_override) {
		mOrigContext1->OMGetBlendState(&saved_blend, saved_blend_factor, &saved_sample_mask);
		custom_shader->merge_blend_states(saved_blend, saved_blend_factor, saved_sample_mask, mOrigDevice1);
		mOrigContext1->OMSetBlendState(custom_shader->blend_state, custom_shader->blend_factor, custom_shader->blend_sample_mask);
	}
	if (custom_shader->depth_stencil_override) {
		mOrigContext1->OMGetDepthStencilState(&saved_depth_stencil, &saved_stencil_ref);
		custom_shader->merge_depth_stencil_states(saved_depth_stencil, saved_stencil_ref, mOrigDevice1);
		mOrigContext1->OMSetDepthStencilState(custom_shader->depth_stencil_state, custom_shader->stencil_ref);
	}
	if (custom_shader->rs_override) {
		mOrigContext1->RSGetState(&saved_rs);
		custom_shader->merge_rasterizer_states(saved_rs, mOrigDevice1);
		mOrigContext1->RSSetState(custom_shader->rs_state);
	}
	if (custom_shader->topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED) {
		mOrigContext1->IAGetPrimitiveTopology(&saved_topology);
		mOrigContext1->IASetPrimitiveTopology(custom_shader->topology);
	}
	if (custom_shader->sampler_override) {
		mOrigContext1->PSGetSamplers(0, num_sampler, saved_sampler_states);
		mOrigContext1->PSSetSamplers(0, 1, &custom_shader->sampler_state); //just one slot for the moment TODO: allow more via *.ini file
	}
	CustomShaderStateScope shader_scope(state);
	if (G->analyse_frame || !G->ModRuntimeOptimizationsEnabled())
		shader_scope.SaveOutputs();

	// Run the command lists. This should generally include a draw or
	// dispatch call, or call out to another command list which does.
	// The reason for having a post command list is so that people can
	// write 'ps-t100 = ResourceFoo; post ps-t100 = null' and have it work.
	saved_post = state->post;
	state->post = false;
	_RunCommandList(&custom_shader->command_list, state);
	state->post = true;
	_RunCommandList(&custom_shader->post_command_list, state);
	state->post = saved_post;

	// Finally restore the original shaders
	if (custom_shader->vs_override)
		mOrigContext1->VSSetShader(saved_vs, vs_inst.instances, vs_inst.num_instances);
	if (custom_shader->hs_override)
		mOrigContext1->HSSetShader(saved_hs, hs_inst.instances, hs_inst.num_instances);
	if (custom_shader->ds_override)
		mOrigContext1->DSSetShader(saved_ds, ds_inst.instances, ds_inst.num_instances);
	if (custom_shader->gs_override)
		mOrigContext1->GSSetShader(saved_gs, gs_inst.instances, gs_inst.num_instances);
	if (custom_shader->ps_override)
		mOrigContext1->PSSetShader(saved_ps, ps_inst.instances, ps_inst.num_instances);
	if (custom_shader->cs_override)
		mOrigContext1->CSSetShader(saved_cs, cs_inst.instances, cs_inst.num_instances);
	if (custom_shader->blend_override)
		mOrigContext1->OMSetBlendState(saved_blend, saved_blend_factor, saved_sample_mask);
	if (custom_shader->depth_stencil_override)
		mOrigContext1->OMSetDepthStencilState(saved_depth_stencil, saved_stencil_ref);
	if (custom_shader->rs_override)
		mOrigContext1->RSSetState(saved_rs);
	if (custom_shader->topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED)
		mOrigContext1->IASetPrimitiveTopology(saved_topology);
	if (custom_shader->sampler_override)
		mOrigContext1->PSSetSamplers(0, num_sampler, saved_sampler_states);

	shader_scope.Restore();

	if (saved_vs)
		saved_vs->Release();
	if (saved_hs)
		saved_hs->Release();
	if (saved_ds)
		saved_ds->Release();
	if (saved_gs)
		saved_gs->Release();
	if (saved_ps)
		saved_ps->Release();
	if (saved_cs)
		saved_cs->Release();
	if (saved_blend)
		saved_blend->Release();
	if (saved_depth_stencil)
		saved_depth_stencil->Release();
	if (saved_rs)
		saved_rs->Release();

	for (i = 0; i < num_sampler; ++i) {
		if (saved_sampler_states[i])
			saved_sampler_states[i]->Release();
	}
}

bool RunCustomShaderCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return (custom_shader->command_list.noop() && custom_shader->post_command_list.noop());
}

void RunExplicitCommandList::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	migoto::RunExplicitCommandListPhases(run_pre_and_post_together, state->post, [&] {
		auto &list = state->post ? command_list_section->post_command_list : command_list_section->command_list;
		_RunCommandList(&list, state);
	});
}

bool RunExplicitCommandList::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	if (run_pre_and_post_together)
		return (command_list_section->command_list.noop()
			&& command_list_section->post_command_list.noop());

	if (post)
		return command_list_section->post_command_list.noop();
	return command_list_section->command_list.noop();
}

static void PrepareShaderRegexEmptyGuard(CommandList& list);
static bool SkipEmptyShaderRegexLink(CommandList& list, CommandListState* state);
static void PreparePostDrawMissGuard(CommandList& list);
static bool SkipEmptyPostDrawLink(CommandList& list, CommandListState* state);

std::shared_ptr<RunLinkedCommandList>
LinkCommandLists(CommandList *dst, CommandList *link, const wstring *ini_line)
{
	PrepareShaderRegexEmptyGuard(*link);
	if (link->post)
		PreparePostDrawMissGuard(*link);
	dst->DiscardExecutionPlans();
	RunLinkedCommandList *operation = new RunLinkedCommandList(link);
	operation->ini_line = *ini_line;
	std::shared_ptr<RunLinkedCommandList> p(operation);
	dst->commands.push_back(p);
	return p;
}

void RunLinkedCommandList::run(CommandListState *state)
{
	if (link->post_draw_miss_guard && SkipEmptyPostDrawLink(*link, state))
		return;
	if (link->shader_regex_empty_guard && SkipEmptyShaderRegexLink(*link, state))
		return;
	_RunCommandList(link, state, false);
}

bool RunLinkedCommandList::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return link->noop();
}

static void ProcessParamRTSize(CommandListState *state)
{
	D3D11_RENDER_TARGET_VIEW_DESC view_desc;
	D3D11_TEXTURE2D_DESC res_desc;
	ID3D11RenderTargetView *view = NULL;
	ID3D11Resource *res = NULL;
	ID3D11Texture2D *tex = NULL;

	if (state->rt_width != -1)
		return;

	state->mOrigContext1->OMGetRenderTargets(1, &view, NULL);
	if (!view)
		return;

	view->GetDesc(&view_desc);

	if (view_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D &&
	    view_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS)
		goto out_release_view;

	view->GetResource(&res);
	if (!res)
		goto out_release_view;

	tex = (ID3D11Texture2D *)res;
	tex->GetDesc(&res_desc);

	state->rt_width = (float)res_desc.Width;
	state->rt_height = (float)res_desc.Height;

	tex->Release();
out_release_view:
	view->Release();
}

static void UpdateScissorInfo(CommandListState *state)
{
	UINT num = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

	if (state->scissor_valid)
		return;

	state->mOrigContext1->RSGetScissorRects(&num, state->scissor_rects);

	state->scissor_valid = true;
}

bool CommandListOperand::IsSafeToSkipEvaluation() const
{
	switch (type) {
	case ParamOverrideType::VALUE:
	case ParamOverrideType::INI_PARAM:
	case ParamOverrideType::VARIABLE:
	case ParamOverrideType::DRAW_TYPE:
	case ParamOverrideType::VERTEX_COUNT:
	case ParamOverrideType::INDEX_COUNT:
	case ParamOverrideType::INSTANCE_COUNT:
	case ParamOverrideType::FIRST_VERTEX:
	case ParamOverrideType::FIRST_INDEX:
	case ParamOverrideType::FIRST_INSTANCE:
	case ParamOverrideType::THREAD_GROUP_COUNT_X:
	case ParamOverrideType::THREAD_GROUP_COUNT_Y:
	case ParamOverrideType::THREAD_GROUP_COUNT_Z:
		return true;
	case ParamOverrideType::SHADER:
		return shader_target.evaluation_mode == ShaderTargetEvaluationMode::SHADER;
	case ParamOverrideType::TEXTURE: {
		const auto &target = texture_filter_target;
		// Fixed pipeline reads and the null literal do not instantiate
		// resources, evaluate slot expressions or read back region hashes.
		if (target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
			target.slot_expression || target.IsRange())
			return false;
		return target.type == ResourceCopyTargetType::EMPTY ||
			target.type == ResourceCopyTargetType::RENDER_TARGET ||
			target.type == ResourceCopyTargetType::DEPTH_STENCIL_TARGET ||
			target.type == ResourceCopyTargetType::CONSTANT_BUFFER ||
			target.type == ResourceCopyTargetType::SHADER_RESOURCE;
	}
	default:
		return false;
	}
}

float CommandListOperand::process_texture_filter(CommandListState *state)
{
	switch (texture_filter_target.evaluation_mode)
	{
		case ResourceCopyTargetEvaluationMode::RESOURCE:
		{
			CriticalSectionLockGuard override_lifetime(&G->mCriticalSection, __FUNCTION__, __LINE__);
            // `matches` is valid only while this guard is held.
            TextureOverrideMatches matches;
			TextureOverrideMatches::reverse_iterator rit;
			bool resource_found;

			{
				std::optional<Profiling::Sample> sample;
				if (Profiling::mode == Profiling::Mode::SUMMARY &&
					!texture_filter_target.slot_expression && !texture_filter_target.IsRange()) {
					switch (texture_filter_target.type) {
					case ResourceCopyTargetType::RENDER_TARGET:
					case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
						sample.emplace(Profiling::expression_om_query_overhead);
						break;
					case ResourceCopyTargetType::CONSTANT_BUFFER:
						sample.emplace(Profiling::expression_cb_query_overhead);
						break;
					default:
						break;
					}
				}
				texture_filter_target.FindTextureOverrides(state, &resource_found, &matches);
			}

			// If there is no resource bound we want to return a special value that
			// is distinct from simply not finding a texture override section. For
			// backwards compatibility we use negative zero -0.0, because any
			// existing fixes that test for zero/non-zero to check if a matching
			// [TextureOverride] is present would expect an unbound texture to
			// never have a hash and therefore be equal to 0, and -0.0 *is* equal
			// to +0, so these will continue to work. To explicitly test for an
			// unassigned resource, use this HLSL to reinterpret the values as
			// integers and check the sign bit:
			//
			// if (asint(IniParams[0].x) == asint(-0.0)) { ... }
			//
			if (!resource_found)
				return -0.0f;

			// A resource was bound, but no matching texture override was found:
			if (matches.empty())
				return 0.0f;

			// If there are multiple matches, we want the filter_index with the
			// highest priority, which will be the last in the list that has a
			// filter index. In the future we may also want a namespaced version of
			// this (and checktextureoverride) to limit the check to sections
			// appearing in the same namespace or with a given prefix (but we don't
			// want to do string processing on the namespace here - the candidates
			// should already be narrowed down during ini parsing):
			for (rit = matches.rbegin(); rit != matches.rend(); rit++) {
				if ((*rit)->filter_index != FLT_MAX)
					return (*rit)->filter_index;
			}

			// No match had a filter_index, but there was at least one match:
			return 1.0f;
		}

		case ResourceCopyTargetEvaluationMode::VARIABLE:
			if (auto* variable = texture_filter_target.GetPoolVariable(state, false))
				return variable->fval;
			LogDebug("Pool variable is unavailable for this selection\n");
			return std::numeric_limits<float>::quiet_NaN();

		case ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY:
			return texture_filter_target.GetResourceId(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_STRIDE:
			return texture_filter_target.GetResourceStride(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_FORMAT:
			return texture_filter_target.GetResourceFormat(state);
		case ResourceCopyTargetEvaluationMode::RESOURCE_WIDTH:
			return texture_filter_target.GetResourceWidth(state);
		case ResourceCopyTargetEvaluationMode::RESOURCE_HEIGHT:
			return texture_filter_target.GetResourceHeight(state);
		case ResourceCopyTargetEvaluationMode::RESOURCE_ARRAY:
			return texture_filter_target.GetResourceArray(state);
		case ResourceCopyTargetEvaluationMode::RESOURCE_MIPS:
			return texture_filter_target.GetResourceMips(state);
        case ResourceCopyTargetEvaluationMode::RESOURCE_HAMMING_DISTANCE:
            return texture_filter_target.GetResourceHammingDistance(state);
		case ResourceCopyTargetEvaluationMode::RESOURCE_BIND_FLAGS:
			return static_cast<float>(texture_filter_target.GetResourceBindFlags(state));

		case ResourceCopyTargetEvaluationMode::RESOURCE_SIZE:
			return texture_filter_target.GetResourceSize(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_OFFSET:
			return texture_filter_target.GetResourceOffset(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_REGION_HASH:
			return texture_filter_target.GetResourceRegionHash(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_SPATIAL_HASH:
			return texture_filter_target.GetResourceSpatialHash(state);
		case ResourceCopyTargetEvaluationMode::RESOURCE_TO_CANDIDATE:
			return texture_filter_target.GetResourceTOCandidate(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_SOURCE_STRIDE:
		{
			CustomResource* custom_resource = texture_filter_target.GetCustomResource(state);
			if (custom_resource != nullptr)
				return (float)custom_resource->source_stride;
			else
				// Return -1 for ResourceCopyTarget with non-custom resource
				return -1.0f;
		}

        case ResourceCopyTargetEvaluationMode::RESOURCE_ORIGINAL_FORMAT: {
            const auto* resource = texture_filter_target.GetCustomResource(state);
            return !resource || resource->match_format == static_cast<DXGI_FORMAT>(-1) ? -1.0f :
                static_cast<float>(resource->match_format);
        }

		case ResourceCopyTargetEvaluationMode::POOL_INDEX:
		{
			CustomResource* custom_resource = texture_filter_target.GetCustomResource(state);
			if (custom_resource != nullptr)
				// Return X for ResourceCopyTarget with custom resource from pool
				//   * X in range [0, texture_filter_target.custom_resource_pool->resources.size() - 1]
				// Return -1 for ResourceCopyTarget with pool template resource
				// Return -2 for ResourceCopyTarget with regular custom resource
				return (float)custom_resource->pool_index;
			else
				// Return -3 for ResourceCopyTarget with non-custom resource
				return -3.0f;
		}

		case ResourceCopyTargetEvaluationMode::POOL_IDENTITY:
			return texture_filter_target.GetPoolId();

		case ResourceCopyTargetEvaluationMode::POOL_LAST_FRAME:
			return texture_filter_target.GetPoolElementLastFrame(state);

		case ResourceCopyTargetEvaluationMode::POOL_SIZE:
			if (texture_filter_target.custom_resource_pool != nullptr)
				return (float)texture_filter_target.custom_resource_pool->GetPoolSize();
			else
				return -1.0f;

		default:
			return 0.0f;
	}
}

float CommandListOperand::process_shader_filter(CommandListState *state)
{
	if (!state || !state->mHackerContext) return 0.0f;
	HackerContext *mHackerContext = state->mHackerContext;
	ID3D11DeviceChild *shader = NULL;

	switch (shader_target.shader_type) {
		case L'v':
			shader = mHackerContext->mCurrentVertexShaderHandle;
			break;
		case L'h':
			shader = mHackerContext->mCurrentHullShaderHandle;
			break;
		case L'd':
			shader = mHackerContext->mCurrentDomainShaderHandle;
			break;
		case L'g':
			shader = mHackerContext->mCurrentGeometryShaderHandle;
			break;
		case L'p':
			shader = mHackerContext->mCurrentPixelShaderHandle;
			break;
		case L'c':
			shader = mHackerContext->mCurrentComputeShaderHandle;
			break;
		default:
			LogOverlay(LOG_DIRE, "BUG: Unknown shader filter type: \"%C\"\n", shader_target.shader_type);
			break;
	}

	// Negative zero means no shader bound:
	if (!shader)
		return -0.0;

    UINT64 shader_hash = 0;
    bool found_shader = false;
    float filter_value = 0.0f;
    {
        CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
        const auto shader_it = lookup_shader_hash(shader);
        if (shader_it != G->mShaders.end()) {
            found_shader = true;
            shader_hash = shader_it->second;
            if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::SHADER) {
                const auto override = lookup_shaderoverride(shader_hash);
                if (override != G->mShaderOverrideMap.end())
                    filter_value = migoto::MatchedShaderFilterValue(override->second.filter_index);
            }
        }
    }
    if (!found_shader) return 0.0f;
    if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::SHADER) return filter_value;
    // Upstream exposes mask syntax but has no mask evaluation implementation.
    if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_CB_MASK ||
        shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_SRV_MASK)
        return 0.0f;
    ShaderBindings bindings;
    if (!state->mHackerDevice || !state->mHackerDevice->GetShaderBindings(shader_hash, &bindings))
        return 0.0f;
    // Summary members take no slot argument and use the same owned cache
    // snapshot as the per-slot declaration queries below.
    switch (shader_target.evaluation_mode) {
    case ShaderTargetEvaluationMode::DCL_CB_SLOT_COUNT:
        return static_cast<float>(bindings.constant_buffer_slots.count);
    case ShaderTargetEvaluationMode::DCL_CB_FIRST_SLOT:
        return bindings.constant_buffer_slots.count ? static_cast<float>(bindings.constant_buffer_slots.first) : -1.0f;
    case ShaderTargetEvaluationMode::DCL_CB_LAST_SLOT:
        return bindings.constant_buffer_slots.count ? static_cast<float>(bindings.constant_buffer_slots.last) : -1.0f;
    case ShaderTargetEvaluationMode::DCL_SRV_SLOT_COUNT:
        return static_cast<float>(bindings.resource_slots.count);
    case ShaderTargetEvaluationMode::DCL_SRV_FIRST_SLOT:
        return bindings.resource_slots.count ? static_cast<float>(bindings.resource_slots.first) : -1.0f;
    case ShaderTargetEvaluationMode::DCL_SRV_LAST_SLOT:
        return bindings.resource_slots.count ? static_cast<float>(bindings.resource_slots.last) : -1.0f;
    default:
        break;
    }
    const double index = shader_target.member_args[0].GetValue(state);
    const bool cb = shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_CB_TYPE ||
        shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_CB_SIZE;
    const size_t capacity = cb ? bindings.constant_buffers.size() : bindings.resources.size();
    if (!std::isfinite(index) || index < 0 || index >= capacity)
        return -1.0f;
    const size_t slot = static_cast<size_t>(index);
    switch (shader_target.evaluation_mode) {
    case ShaderTargetEvaluationMode::DCL_CB_TYPE:
        return static_cast<float>(bindings.constant_buffers[slot].type);
    case ShaderTargetEvaluationMode::DCL_CB_SIZE:
        return bindings.constant_buffers[slot].type == ShaderConstantBufferType::NONE ? -1.0f :
            static_cast<float>(bindings.constant_buffers[slot].size);
    case ShaderTargetEvaluationMode::DCL_SRV_TYPE:
        return static_cast<float>(bindings.resources[slot].type);
    case ShaderTargetEvaluationMode::DCL_SRV_STRIDE:
        return bindings.resources[slot].type == ShaderResourceType::NONE ? -1.0f :
            static_cast<float>(bindings.resources[slot].stride);
    case ShaderTargetEvaluationMode::DCL_SRV_DIMENSION:
        return bindings.resources[slot].type == ShaderResourceType::NONE ? -1.0f :
            static_cast<float>(bindings.resources[slot].dimension);
    default:
        return 0.0f;
    }
}

void CommandList::DiscardExecutionPlans()
{
	early_draw_gate.reset();
	shader_regex_empty_guard.reset();
	post_draw_miss_guard.reset();
	literal_optimized_commands.clear();
	literal_source_data = nullptr;
	literal_source_size = 0;
}

void CommandList::clear()
{
	DiscardExecutionPlans();
	empty_if_false = nullptr;
	commands.clear();
	static_vars.clear();
	source_command_list = nullptr;
	runtime_populated = false;
}

bool CommandList::SetSourceCommandList(CommandList* src)
{
	if (src == source_command_list)
		return true;

	if (!src)
	{
		source_command_list = nullptr;
		return true;
	}

	CommandList* root = src->ResolveCommandList();

	// Prevent self-reference.
	if (root == this) {
		LogOverlayW(LOG_NOTICE, L"Ignoring cyclic command list reference `%ls` <=> `%ls`\n",
			ini_section.c_str(), src->ini_section.c_str());
		return false;
	}

	source_command_list = root;
	return true;
}

CommandList* CommandList::ResolveCommandList()
{
	CommandList* current = this;
	while (current->source_command_list) current = current->source_command_list;
	return current;
}

bool CommandList::noop()
{
	CommandList* resolved = ResolveCommandList();

	if (runtime_populated || resolved->runtime_populated)
		return false;

	return resolved->commands.empty();
}

CommandListState::CommandListState() :
	mHackerDevice(NULL),
	mHackerContext(NULL),
	mOrigDevice1(NULL),
	mOrigContext1(NULL),
	rt_width(-1),
	rt_height(-1),
	call_info(NULL),
	this_target(NULL),
	resource(NULL),
	view(NULL),
	post(false),
	update_params(false),
	cursor_mask_tex(NULL),
	cursor_mask_view(NULL),
	cursor_color_tex(NULL),
	cursor_color_view(NULL),
	recursion(0),
	extra_indent(0),
	aborted(false),
	scissor_valid(false)
{
	memset(&cursor_info, 0, sizeof(CURSORINFO));
	memset(&cursor_info_ex, 0, sizeof(ICONINFO));
	memset(&window_rect, 0, sizeof(RECT));
}

CommandListState::~CommandListState()
{
	if (cursor_info_ex.hbmMask)
		DeleteObject(cursor_info_ex.hbmMask);
	if (cursor_info_ex.hbmColor)
		DeleteObject(cursor_info_ex.hbmColor);
	if (cursor_mask_view)
		cursor_mask_view->Release();
	if (cursor_mask_tex)
		cursor_mask_tex->Release();
	if (cursor_color_view)
		cursor_color_view->Release();
	if (cursor_color_tex)
		cursor_color_tex->Release();
}

static void UpdateWindowInfo(CommandListState *state)
{
	if (state->window_rect.right)
		return;

	if (G->hWnd)
		CursorUpscalingBypass_GetClientRect(G->hWnd, &state->window_rect);
	else
		LogDebug("UpdateWindowInfo: No hWnd\n");
}

static void UpdateCursorInfo(CommandListState *state)
{
	if (state->cursor_info.cbSize)
		return;

	state->cursor_info.cbSize = sizeof(CURSORINFO);
	CursorUpscalingBypass_GetCursorInfo(&state->cursor_info);
	memcpy(&state->cursor_window_coords, &state->cursor_info.ptScreenPos, sizeof(POINT));

	if (G->hWnd)
		CursorUpscalingBypass_ScreenToClient(G->hWnd, &state->cursor_window_coords);
	else
		LogDebug("UpdateCursorInfo: No hWnd\n");
}

static void UpdateCursorInfoEx(CommandListState *state)
{
	if (state->cursor_info_ex.hbmMask)
		return;

	UpdateCursorInfo(state);

	GetIconInfo(state->cursor_info.hCursor, &state->cursor_info_ex);
}

// Uses an undocumented Windows API to get info about animated cursors and
// calculate the current frame based on the global tick count
// https://stackoverflow.com/questions/6969801/how-do-i-determine-if-the-current-mouse-cursor-is-animated
static unsigned GetCursorFrame(HCURSOR cursor)
{
	typedef HCURSOR(WINAPI* GET_CURSOR_FRAME_INFO)(HCURSOR, LPCWSTR, DWORD, DWORD*, DWORD*);
	static GET_CURSOR_FRAME_INFO fnGetCursorFrameInfo = NULL;
	HMODULE libUser32 = NULL;
	DWORD period = 6, frames = 1;

	if (!fnGetCursorFrameInfo) {
		libUser32 = LoadLibraryA("user32.dll");
		if (!libUser32)
			return 0;

		fnGetCursorFrameInfo = (GET_CURSOR_FRAME_INFO)GetProcAddress(libUser32, "GetCursorFrameInfo");
		if (!fnGetCursorFrameInfo)
			return 0;
	}

	fnGetCursorFrameInfo(cursor, L"", 0, &period, &frames);

	// Avoid divide by zero if not an animated cursor:
	if (!period || !frames)
		return 0;

	// period is a multiple of 1/60 seconds. We should really use the ms
	// since this cursor was most recently displayed, but the global tick
	// count works well enough and means we have less state to track:
	return (GetTickCount() * 6) / (period * 100) % frames;
}

static void _CreateTextureFromBitmap(HDC dc, BITMAP *bitmap_obj,
		HBITMAP hbitmap, CommandListState *state,
		ID3D11Texture2D **tex, ID3D11ShaderResourceView **view)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC rv_desc;
	BITMAPINFOHEADER bmp_info;
	D3D11_SUBRESOURCE_DATA data;
	D3D11_TEXTURE2D_DESC desc;
	HRESULT hr;

	bmp_info.biSize = sizeof(BITMAPINFOHEADER);
	bmp_info.biWidth = bitmap_obj->bmWidth;
	bmp_info.biHeight = bitmap_obj->bmHeight;
	// Requesting 32bpp here to simplify the conversion process - the
	// R1_UNORM format can't be used for the 1bpp mask because that format
	// has a special purpose, and requesting 8 or 16bpp would require an
	// array of RGBQUADs after the BITMAPINFO structure for the pallette
	// that I don't want to deal with, and there is no DXGI_FORMAT for
	// 24bpp... 32bpp should work for both the mask and palette:
	bmp_info.biBitCount = 32;
	bmp_info.biPlanes = 1;
	bmp_info.biCompression = BI_RGB;
	// Pretty sure these are ignored / output only in GetDIBits:
	bmp_info.biSizeImage = 0;
	bmp_info.biXPelsPerMeter = 0;
	bmp_info.biYPelsPerMeter = 0;
	bmp_info.biClrUsed = 0;
	bmp_info.biClrImportant = 0;

	// This padding came from an example on MSDN, but I can't find
	// the documentation that indicates exactly what it is supposed
	// to be. Since we're using 32bpp, this shouldn't matter anyway:
	data.SysMemPitch = ((bitmap_obj->bmWidth * bmp_info.biBitCount + 31) / 32) * 4;

	data.pSysMem = new char[data.SysMemPitch * bitmap_obj->bmHeight];

	if (!GetDIBits(dc, hbitmap, 0, bmp_info.biHeight,
			(LPVOID)data.pSysMem, (BITMAPINFO*)&bmp_info, DIB_RGB_COLORS)) {
		LogInfo("Software Mouse: GetDIBits() failed\n");
		goto err_free;
	}

	desc.Width = bitmap_obj->bmWidth;
	desc.Height = bitmap_obj->bmHeight;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	// FIXME: Use DXGI_FORMAT_B8G8R8X8_UNORM_SRGB if no alpha channel (there is no API to check)
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	desc.SampleDesc.Count = 1;
	desc.SampleDesc.Quality = 0;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;

	LockResourceCreationMode();
	hr = state->mOrigDevice1->CreateTexture2D(&desc, &data, tex);
	UnlockResourceCreationMode();
	if (FAILED(hr)) {
		LogInfo("Software Mouse: CreateTexture2D Failed: 0x%x\n", hr);
		goto err_free;
	}

	rv_desc.Format = desc.Format;
	rv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	rv_desc.Texture2D.MostDetailedMip = 0;
	rv_desc.Texture2D.MipLevels = 1;

	hr = state->mOrigDevice1->CreateShaderResourceView(*tex, &rv_desc, view);
	if (FAILED(hr)) {
		LogInfo("Software Mouse: CreateShaderResourceView Failed: 0x%x\n", hr);
		goto err_release_tex;
	}

	delete [] data.pSysMem;

	return;
err_release_tex:
	(*tex)->Release();
	*tex = NULL;
err_free:
	delete [] data.pSysMem;
}

static void CreateTextureFromBitmap(HDC dc, HBITMAP hbitmap, CommandListState *state,
		ID3D11Texture2D **tex, ID3D11ShaderResourceView **view)
{
	BITMAP bitmap_obj;

	if (!GetObject(hbitmap, sizeof(BITMAP), &bitmap_obj)) {
		LogInfo("Software Mouse: GetObject() failed\n");
		return;
	}

	_CreateTextureFromBitmap(dc, &bitmap_obj, hbitmap, state, tex, view);
}

static void CreateTextureFromAnimatedCursor(
		HDC dc,
		HCURSOR cursor,
		UINT flags,
		HBITMAP static_bitmap,
		CommandListState *state,
		ID3D11Texture2D **tex,
		ID3D11ShaderResourceView **view
		)
{
	BITMAP bitmap_obj;
	HDC dc_mem;
	HBITMAP ani_bitmap;
	unsigned frame;

	if (!GetObject(static_bitmap, sizeof(BITMAP), &bitmap_obj)) {
		LogInfo("Software Mouse: GetObject() failed\n");
		return;
	}

	dc_mem = CreateCompatibleDC(dc);
	if (!dc_mem) {
		LogInfo("Software Mouse: CreateCompatibleDC() failed\n");
		return;
	}

	ani_bitmap = CreateCompatibleBitmap(dc, bitmap_obj.bmWidth, bitmap_obj.bmHeight);
	if (!ani_bitmap) {
		LogInfo("Software Mouse: CreateCompatibleBitmap() failed\n");
		goto out_delete_mem_dc;
	}

	frame = GetCursorFrame(cursor);

	// To get a frame from an animated cursor we have to use DrawIconEx to
	// draw it to another bitmap, then we can create a texture from that
	// bitmap:
	SelectObject(dc_mem, ani_bitmap);
	if (!DrawIconEx(dc_mem, 0, 0, cursor, bitmap_obj.bmWidth, bitmap_obj.bmHeight, frame, NULL, flags)) {
		LogInfo("Software Mouse: DrawIconEx failed\n");
		// Fall back to getting the first frame from the static_bitmap we already have:
		_CreateTextureFromBitmap(dc, &bitmap_obj, static_bitmap, state, tex, view);
		goto out_delete_ani_bitmap;
	}

	_CreateTextureFromBitmap(dc, &bitmap_obj, ani_bitmap, state, tex, view);

out_delete_ani_bitmap:
	DeleteObject(ani_bitmap);
out_delete_mem_dc:
	DeleteDC(dc_mem);
}

static void UpdateCursorResources(CommandListState *state)
{
	HDC dc;
	Profiling::State profiling_state;

	if (state->cursor_mask_tex || state->cursor_color_tex)
		return;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	UpdateCursorInfoEx(state);

	// XXX: Should maybe be the device context for the window?
	dc = GetDC(NULL);
	if (!dc) {
		LogInfo("Software Mouse: GetDC() failed\n");
		return;
	}

	if (state->cursor_info_ex.hbmColor) {
		// Colour cursor, which may or may not be animated, but the
		// animated routine will work either way:
		CreateTextureFromAnimatedCursor(
				dc,
				state->cursor_info.hCursor,
				DI_IMAGE,
				state->cursor_info_ex.hbmColor,
				state,
				&state->cursor_color_tex,
				&state->cursor_color_view);

		if (state->cursor_info_ex.hbmMask) {
			// Since it's a colour cursor the mask bitmap will be
			// the regular height, which will work with the
			// animated routine:
			CreateTextureFromAnimatedCursor(
					dc,
					state->cursor_info.hCursor,
					DI_MASK,
					state->cursor_info_ex.hbmMask,
					state,
					&state->cursor_mask_tex,
					&state->cursor_mask_view);
		}
	} else if (state->cursor_info_ex.hbmMask) {
		// Black and white cursor, which means the hbmMask bitmap is
		// double height and won't work with the animated cursor
		// routines, so just turn the bitmap into a texture directly:
		CreateTextureFromBitmap(
				dc,
				state->cursor_info_ex.hbmMask,
				state,
				&state->cursor_mask_tex,
				&state->cursor_mask_view);
	}

	ReleaseDC(NULL, dc);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::cursor_overhead);
}

static float HeuristicGetWindowWidth(CommandListState* state)
{
	float fret;
	// Try to get width from window_rect
	UpdateWindowInfo(state);
	fret = (float)state->window_rect.right;
	if (fret >= 640) {
		return fret;
	}
	// Fallback to RES_WIDTH
	fret = (float)G->mResolutionInfo.width;
	if (fret >= 640) {
		return fret;
	}
	// Fallback to RT_WIDTH
	ProcessParamRTSize(state);
	fret = state->rt_width;
	if (fret >= 640) {
		return fret;

	}
	// All methods failed, return fallback width
	return (float)G->gFallbackScreenWidth;
}

static float HeuristicGetWindowHeight(CommandListState* state)
{
	float fret;
	// Try to get height from window_rect
	UpdateWindowInfo(state);
	fret = (float)state->window_rect.bottom;
	if (fret >= 480) {
		return fret;
	}
	// Fallback to RES_HEIGHT
	fret = (float)G->mResolutionInfo.height;
	if (fret >= 480) {
		return fret;
	}
	// Fallback to RT_HEIGHT
	ProcessParamRTSize(state);
	fret = state->rt_height;
	if (fret >= 480) {
		return fret;
	}
	// All methods failed, return fallback height
	return (float)G->gFallbackScreenHeight;
}

float CommandListOperand::evaluate(CommandListState *state, HackerDevice *device)
{
	float ftemp;
	float fret;
	if ((type == ParamOverrideType::DRAW_NUMBER || type == ParamOverrideType::DISPATCH_NUMBER) &&
		(!state || !state->mHackerContext))
		return std::numeric_limits<float>::quiet_NaN();

	if (state)
		device = state->mHackerDevice;
	else if (!device) {
		LogOverlay(LOG_DIRE, "BUG: CommandListOperand::evaluate called with neither state nor device\n");
		return 0;
	}

	// XXX: If updating this list, be sure to also update
	// XXX: operand_allowed_in_context()
	switch (type) {
		case ParamOverrideType::VALUE:
			return val;
		case ParamOverrideType::INI_PARAM:
			return G->iniParams[param_idx].*param_component;
		case ParamOverrideType::VARIABLE:
			return *var_ftarget;
		case ParamOverrideType::RES_WIDTH:
			return (float)G->mResolutionInfo.width;
		case ParamOverrideType::RES_HEIGHT:
			return (float)G->mResolutionInfo.height;
		case ParamOverrideType::TIME:
			return G->gTime;
		case ParamOverrideType::FRAME_TIME:
			return G->gFrameTime;
		case ParamOverrideType::FPS:
			return G->gFPSCounter.GetFPS();
		case ParamOverrideType::FRAME_NUMBER:
			return (float)G->frame_no;
		case ParamOverrideType::HUNTING:
			return (float)G->hunting;
		case ParamOverrideType::FRAME_ANALYSIS:
			return G->analyse_frame;
		case ParamOverrideType::EFFECTIVE_DPI:
			return get_effective_dpi();
		case ParamOverrideType::CURSOR_VISIBLE:
			if (!state) {
				CURSORINFO cursor{};
				cursor.cbSize = sizeof(cursor);
				return CursorUpscalingBypass_GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING);
			}
			UpdateCursorInfo(state);
			return !!(state->cursor_info.flags & CURSOR_SHOWING);
		case ParamOverrideType::SLI:
			return 0;
		case ParamOverrideType::STEREO_ACTIVE:
			return 0;
		case ParamOverrideType::STEREO_AVAILABLE:
			return 0;
		// XXX: If updating this list, be sure to also update
		// XXX: operand_allowed_in_context()
	}

	if (!state) {
		// FIXME: Some of these only use the state object for cache,
		// and could still be evaluated if we forgo the cache
		LogOverlay(LOG_WARNING, "BUG: Operand type %i cannot be evaluated outside of a command list\n", type);
		return 0;
	}

	switch (type) {
		case ParamOverrideType::RT_WIDTH:
			ProcessParamRTSize(state);
			return state->rt_width;
		case ParamOverrideType::RT_HEIGHT:
			ProcessParamRTSize(state);
			return state->rt_height;
		case ParamOverrideType::WINDOW_WIDTH:
			return HeuristicGetWindowWidth(state);
		case ParamOverrideType::WINDOW_HEIGHT:
			return HeuristicGetWindowHeight(state);
		case ParamOverrideType::TEXTURE:
			return process_texture_filter(state);
		case ParamOverrideType::SHADER:
			return process_shader_filter(state);
        case ParamOverrideType::RESOURCE_FILTER: {
            CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
            const auto& filter = resource_filter->Resolve();
            switch (filter_property) {
            case FilterProperty::Format:
                return static_cast<float>(filter.metadata.format);
            case FilterProperty::Confidence:
                return filter.metadata.confidence;
            case FilterProperty::Identity:
                return filter.empty ? 0.0f : EncodeFloat30(static_cast<uint32_t>(HashPointer(&filter)));
            }
            return 0.0f;
        }
		case ParamOverrideType::VERTEX_COUNT:
			if (state->call_info)
				return (float)state->call_info->VertexCount;
			return 0;
		case ParamOverrideType::INDEX_COUNT:
			if (state->call_info)
				return (float)state->call_info->IndexCount;
			return 0;
		case ParamOverrideType::INSTANCE_COUNT:
			if (state->call_info)
				return (float)state->call_info->InstanceCount;
			return 0;
		case ParamOverrideType::FIRST_VERTEX:
			if (state->call_info)
				return (float)state->call_info->FirstVertex;
			return 0;
		case ParamOverrideType::FIRST_INDEX:
			if (state->call_info)
				return (float)state->call_info->FirstIndex;
			return 0;
		case ParamOverrideType::FIRST_INSTANCE:
			if (state->call_info)
				return (float)state->call_info->FirstInstance;
			return 0;
		case ParamOverrideType::THREAD_GROUP_COUNT_X:
			if (state->call_info)
				return (float)state->call_info->ThreadGroupCountX;
			return 0;
		case ParamOverrideType::THREAD_GROUP_COUNT_Y:
			if (state->call_info)
				return (float)state->call_info->ThreadGroupCountY;
			return 0;
		case ParamOverrideType::THREAD_GROUP_COUNT_Z:
			if (state->call_info)
				return (float)state->call_info->ThreadGroupCountZ;
			return 0;
		case ParamOverrideType::INDIRECT_OFFSET:
			if (state->call_info)
				return (float)state->call_info->args_offset;
			return 0;
		case ParamOverrideType::DRAW_TYPE:
			if (state->call_info)
				return (float)state->call_info->type;
			return 0;
		case ParamOverrideType::DRAW_HAS_OVERRIDE:
			return DrawHasConfiguredOverride(state);
		case ParamOverrideType::CURSOR_SCREEN_X:
			UpdateCursorInfo(state);
			return (float)state->cursor_info.ptScreenPos.x;
		case ParamOverrideType::CURSOR_SCREEN_Y:
			UpdateCursorInfo(state);
			return (float)state->cursor_info.ptScreenPos.y;
		case ParamOverrideType::CURSOR_WINDOW_X:
			UpdateCursorInfo(state);
			return (float)state->cursor_window_coords.x;
		case ParamOverrideType::CURSOR_WINDOW_Y:
			UpdateCursorInfo(state);
			return (float)state->cursor_window_coords.y;
		case ParamOverrideType::CURSOR_X:
			UpdateCursorInfo(state);
			ftemp = HeuristicGetWindowWidth(state);
			// Try to get cursor X from cursor_window_coords
			fret = (float)state->cursor_window_coords.x / ftemp;
			if (abs(fret) > 0.000001) {
				return fret;
			}
			// Fallback to CURSOR_SCREEN_X
			fret = (float)state->cursor_info.ptScreenPos.x / ftemp;
			if (abs(fret) > 0.000001) {
				return fret;
			}
			// All methods failed, return zero
			return 0;
		case ParamOverrideType::CURSOR_Y:
			UpdateCursorInfo(state);
			ftemp = HeuristicGetWindowHeight(state);
			// Try to get cursor Y from cursor_window_coords
			fret = (float)state->cursor_window_coords.y / ftemp;
			if (abs(fret) > 0.000001) {
				return fret;
			}
			// Fallback to CURSOR_SCREEN_Y
			fret = (float)state->cursor_info.ptScreenPos.y / ftemp;
			if (abs(fret) > 0.000001) {
				return fret;
			}
			// All methods failed, return zero
			return 0;
		case ParamOverrideType::CURSOR_HOTSPOT_X:
			UpdateCursorInfoEx(state);
			return (float)state->cursor_info_ex.xHotspot;
		case ParamOverrideType::CURSOR_HOTSPOT_Y:
			UpdateCursorInfoEx(state);
			return (float)state->cursor_info_ex.yHotspot;
		case ParamOverrideType::SCISSOR_LEFT:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].left;
		case ParamOverrideType::SCISSOR_TOP:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].top;
		case ParamOverrideType::SCISSOR_RIGHT:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].right;
		case ParamOverrideType::SCISSOR_BOTTOM:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].bottom;
		case ParamOverrideType::DRAW_NUMBER:
			return state && state->mHackerContext ? (float)state->mHackerContext->GetDrawNumber() : std::numeric_limits<float>::quiet_NaN();
		case ParamOverrideType::DISPATCH_NUMBER:
			return state && state->mHackerContext ? (float)state->mHackerContext->GetDispatchNumber() : std::numeric_limits<float>::quiet_NaN();
	}

	LogOverlay(LOG_DIRE, "BUG: Unhandled operand type %i\n", type);
	return 0;
}

bool CommandListOperand::static_evaluate(float *ret, HackerDevice *device, bool evaluate_variables)
{
	switch (type) {
		case ParamOverrideType::VALUE:
			if (ret) *ret = val;
			return true;
		case ParamOverrideType::VARIABLE:
			if (evaluate_variables) {
				if (ret) *ret = *var_ftarget;
				return true;
			}
			return false;
		case ParamOverrideType::TIME:
			if (evaluate_variables) {
				if (ret) *ret = (float)G->gTime;
				return true;
			}
			return false;
		case ParamOverrideType::FRAME_TIME:
			if (!evaluate_variables) return false;
			if (ret) *ret = G->gFrameTime;
			return true;
		case ParamOverrideType::FRAME_NUMBER:
			if (evaluate_variables) {
				if (ret) *ret = (float)G->frame_no;
				return true;
			}
			return false;
		case ParamOverrideType::HUNTING:
		case ParamOverrideType::FRAME_ANALYSIS:
			if (G->hunting == HUNTING_MODE_DISABLED) {
				if (ret) *ret = 0;
				return true;
			}
			break;
		case ParamOverrideType::SLI:
			if (ret) *ret = 0.0;
			return true;
		case ParamOverrideType::STEREO_ACTIVE:
			if (ret) *ret = 0.0;
			return true;
		case ParamOverrideType::STEREO_AVAILABLE:
			if (ret) *ret = 0.0;
			return true;
	}

	return false;
}

bool CommandListOperand::optimise(HackerDevice *device, std::shared_ptr<CommandListEvaluatable> *replacement)
{
	if (type == ParamOverrideType::VALUE)
		return false;

	if (!static_evaluate(&val, device))
		return false;

	LogInfo("Statically evaluated %S as %f\n",
		lookup_enum_name(ParamOverrideTypeNames, type), val);

	type = ParamOverrideType::VALUE;
	return true;
}



static std::wstring_view MatchExpressionFunction(std::wstring_view expression)
{
	const size_t length = expression.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789");
	if (length == std::wstring_view::npos || expression[length] != L'(')
		return {};
	const auto name = expression.substr(0, length);
	if (name == L"random" || migoto::unary::Find(name))
		return name;
	return {};
}

static constexpr std::wstring_view operator_tokens[] = {
	// Three character tokens first:
	L"===", L"!==",
	// Two character tokens next:
	L"<<", L">>", L"==", L"!=", L"//", L"<=", L">=", L"&&", L"||", L"**",
	// Single character tokens last:
	L"(", L")", L"!", L"~", L"&", L"|", L"^", L"*", L"/", L"%", L"+", L"-", L"<", L">",
};

class CommandListSyntaxError: public exception
{
public:
	wstring msg;
	size_t pos;

	CommandListSyntaxError(wstring msg, size_t pos) :
		msg(msg), pos(pos)
	{}
};

enum class OptionalChars : uint8_t
{
	NONE   = 0b0000,
	HYPHEN = 0b0001,
	PERIOD = 0b0010,
	ALL    = 0b1111,
};
SENSIBLE_ENUM(OptionalChars);

static inline bool is_identifier_char(wchar_t c, OptionalChars identifier_flags)
{
	if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'_')
		return true;

	if ((identifier_flags & OptionalChars::HYPHEN) && c == L'-')
		return true;

	if ((identifier_flags & OptionalChars::PERIOD) && c == L'.')
		return true;

	return false;
}

static inline bool is_operator_char(wchar_t c)
{
    return wcschr(L"=&|+-/*><%!^~()[]", c) != nullptr;
}

static size_t FindIdentifierTokenEnd(std::wstring_view str, const size_t start = 0, OptionalChars identifier_flags = OptionalChars::NONE)
{
	for (size_t i = start; i < str.size(); ++i)
	{
		wchar_t c = str[i];

		// Test for valid identifier char.
		if (!is_identifier_char(c, identifier_flags))
			return i;
	}

	return str.size();
}

static size_t FindResourceCopyTargetTokenEnd(std::wstring_view str, size_t start = 0)
{
	// Scans a resource copy target token and returns the end position after performing minimal syntax validation:
	// 1. Ensures identifier characters match `[a-z_-.0-9]+`.
	// 2. Ensures an optional namespace is properly closed, while allowing arbitrary characters in the namespace name.
	// 3. Ensures optional bracket expressions are properly balanced while allowing arbitrary characters inside them.
	// 4. Recognizes the optional member access operator (`->`) as part of the token.
	//
	// Note: Token prefixes ('@', '#', '$') are handled by the caller, so scanning begins after the prefix (`start = 1`).
	//
	// Example inputs:
	//   ResourceFoo
	//   ResourceFoo->Size
	//   ResourceFoo->HashRegion($offset, $size)
	//   PoolFoo[$id]
	//   PoolFoo[$id]->ElementFormat(BLENDINDICES, 0)
	std::vector<wchar_t> brackets;

	migoto::NamespaceScanner namespace_scanner;

	for (size_t i = start; i < str.size(); ++i)
	{
		wchar_t c = str[i];

		if (!brackets.empty())
		{
			// Inside (...) or [...], accept all characters while tracking
			// nested bracket pairs so the expression is skipped as a whole.
			if (c == L'(')
				brackets.push_back(L')');
			else if (c == L'[')
				brackets.push_back(L']');
			else if (c == L')' || c == L']') {
				if (c != brackets.back())
					throw CommandListSyntaxError(L"Mismatched bracket expression", i);
				brackets.pop_back();
			}

			continue;
		}

		// Outside of bracketed expressions.

		// Consume an optional leading namespace (e.g. "\namespace\" or "\path\like\namespace\").
		if (namespace_scanner.Consume(c, str, i))
			continue;

		// Start of a bracketed expression.
		if (c == L'(')
		{
			brackets.push_back(L')');
			continue;
		}
		if (c == L'[')
		{
			brackets.push_back(L']');
			continue;
		}

		// Allow the member access operator ("->") as part of the token.
		if (c == L'-')
		{
			if (i + 1 < str.size() && str[i + 1] == L'>')
			{
				++i; // Consume '>'.
				continue;
			}
		}

		// Resource names retain historical UTF and trailing-hyphen compatibility.
		if (c != L'-' && (is_operator_char(c) || iswspace(c)))
			return i;
	}

	if (!brackets.empty())
		throw CommandListSyntaxError(L"Unterminated bracket expression", str.size());

	return str.size();
}

// Defined below, next to the other operand context helpers.
static bool operand_allowed_in_context(ParamOverrideType type, CommandListScope* scope);

static bool TryReadPlainDecimal(std::wstring_view text, float& value, size_t& length)
{
    if (text.empty())
        return false;
    // Single digits are exact under every CRT locale and rounding mode.
    if (text.size() == 1 && text[0] >= L'0' && text[0] <= L'9') {
        value = static_cast<float>(text[0] - L'0');
        length = 1;
        return true;
    }
    if (text.size() > 1 && text[0] == L'0' &&
        (text[1] == L'b' || text[1] == L'B' || text[1] == L'x' || text[1] == L'X'))
        return false;
    char digits[64];
    size_t count = 0;
    for (const wchar_t c : text) {
        if ((c < L'0' || c > L'9') && c != L'.' && c != L'e' && c != L'E' && c != L'+' && c != L'-')
            break;
        if (count == sizeof(digits))
            return false;
        // Leave large exponents, including the CRT range-error cases, to wcstof.
        if (c == L'e' || c == L'E') {
            size_t exponent = count + 1;
            if (exponent < text.size() && (text[exponent] == L'-' || text[exponent] == L'+'))
                ++exponent;
            if (exponent + 1 < text.size() && text[exponent] >= L'0' && text[exponent] <= L'9' &&
                text[exponent + 1] >= L'0' && text[exponent + 1] <= L'9')
                return false;
        }
        digits[count++] = static_cast<char>(c);
    }
    if (!count)
        return false;

    const char* first = digits;
    if (*first == '+') {
        if (count < 2 || (digits[1] != '.' && (digits[1] < '0' || digits[1] > '9')))
            return false;
        ++first;
    }

    float parsed;
    const auto result = std::from_chars(first, digits + count, parsed);
    if (result.ec != std::errc{} || std::abs(parsed) < (std::numeric_limits<float>::min)())
        return false; // The CRT handles signed zero, subnormals and range errors.

    const auto consumed = static_cast<size_t>(result.ptr - digits);
    if (consumed < text.size() && std::wstring_view(L"#bBxX").find(text[consumed]) != std::wstring_view::npos)
        return false; // CRT special values and binary/hexadecimal literals.

    const char* decimal = std::localeconv()->decimal_point;
    if (decimal[0] != '.' || decimal[1] != '\0' || std::fegetround() != FE_TONEAREST)
        return false;

    value = parsed;
    length = consumed;
    return true;
}

static bool ReadDx11ExpressionNumber(std::wstring_view text, float& value, size_t& length)
{
    errno = 0;
    if (TryReadPlainDecimal(text, value, length))
        return true;
    if (!migoto::ReadExpressionNumber(text, value, length))
        return false;
    if (errno == ERANGE && std::abs(value) >= 1.0f)
        value = std::copysign(std::numeric_limits<float>::infinity(), value);
    return true;
}

#pragma region CommandArgumentReader

bool CommandArgumentReader::PeekToken(wstring* token, PeekMode mode)
{
	if (!m_has_peek_token || m_peek_mode != mode)
	{
		// Cache the last peeked token so PeekToken() can be called repeatedly
		// without rescanning the input until ConsumeToken() advances the parser.
		m_has_peek_token = false;
		m_peek_token.clear();
		m_peek_start_pos = m_pos;
		m_peek_mode = mode;

		if (!GetTokenInternal(m_pos, &m_peek_token, &m_peek_end_pos, mode))
		{
			m_peek_start_pos = 0;
			m_peek_end_pos = 0;
			return false;
		}

		m_has_peek_token = true;
		m_error.clear();
		m_error_pos = 0;
	}

	*token = m_peek_token;
	return true;
}

bool CommandArgumentReader::ConsumeToken()
{
	if (!m_has_peek_token)
	{
		if (!GetTokenInternal(m_pos, &m_peek_token, &m_peek_end_pos))
			return false;
	}

	m_pos = m_peek_end_pos;
	m_error.clear();
	m_error_pos = 0;

	m_has_peek_token = false;
	m_peek_token.clear();
	m_peek_start_pos = 0;
	m_peek_end_pos = 0;

	return true;
}

bool CommandArgumentReader::GetToken(wstring* token, PeekMode mode)
{
	if (!PeekToken(token, mode))
		return false;

	ConsumeToken();

	LogDebugW(L"  Token: '%ls'\n", token->c_str());

	return true;
}

bool CommandArgumentReader::GetVariable(CommandListVariable*& out, bool is_source, PeekMode mode)
{
	wstring token;

	if (!PeekToken(&token, mode))
		return false;

	if (token[0] != L'$')
	{
		SetError(L"Expected variable, got: " + token, m_peek_start_pos);
		return false;
	}

	if (is_source && migoto::VariableTokenEnd(token, 1) != token.size())
	{
		SetError(L"Invalid variable: " + token, m_peek_start_pos);
		return false;
	}

	if (!(m_scope && find_local_variable(token, m_scope, &out)) &&
		!parse_command_list_var_name(token, m_ini_namespace, &out))
	{
		SetError((m_scope ? L"Unknown variable: " : L"Unknown global variable: ") + token, m_peek_start_pos);
		return false;
	}

	if (!is_source && (out->flags & VariableFlags::LOCKED)) {
		SetError(L"Unable to assign to locked variable: " + token, m_peek_start_pos);
		return false;
	}
	ConsumeToken();

	LogDebugW(L"  Variable: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetTarget(ResourceCopyTarget* out, bool is_source, PeekMode mode, bool validate, bool allow_range)
{
	wstring token;

	if (!PeekToken(&token, mode))
		return false;

	bool has_prefix = token[0] == L'$' || token[0] == L'@' || token[0] == L'#';

	if (is_source && validate && FindResourceCopyTargetTokenEnd(token, has_prefix ? 1 : 0) != token.size())
	{
		SetError(L"Invalid target: " + token, m_peek_start_pos);
		return false;
	}

	if (!out->ParseTarget(token.c_str(), is_source, m_ini_namespace, m_scope, true, allow_range))
	{
		SetError(L"Unknown target: " + token, m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  ResourceCopyTarget: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetFloat(float* out)
{
	wstring token;

	if (!PeekToken(&token))
		return false;

	size_t len;

	if (!ReadDx11ExpressionNumber(token, *out, len) || len != token.size())
	{
		SetError(L"Invalid float: " + token, m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  Float: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetHash(uint64_t* out)
{
    if (!out) return false;
    *out = 0;
    std::wstring token;
    if (!PeekToken(&token)) return false;
    const size_t first = token.size() >= 2 && token[0] == L'0' && token[1] == L'x' ? 2 : 0;
    const size_t digits = token.size() - first;
    uint64_t value = 0;
    bool valid = digits > 0 && digits <= 16;
    for (size_t i = first; valid && i < token.size(); ++i) {
        const wchar_t c = token[i];
        if (c >= L'0' && c <= L'9') value = (value << 4) | (c - L'0');
        else if (c >= L'a' && c <= L'f') value = (value << 4) | (c - L'a' + 10);
        else valid = false;
    }
    if (!valid) {
        SetError(L"Invalid hash: " + token, m_peek_start_pos);
        return false;
    }
    ConsumeToken();
    *out = value;
    LogDebugW(L"  Hash: '%ls'\n", token.c_str());
    return true;
}

bool CommandArgumentReader::GetExpression(unique_ptr<CommandListExpression>* out)
{
	wstring token;

	if (!PeekToken(&token, PeekMode::Argument))
		return false;

	auto expression = make_unique<CommandListExpression>();

	if (!expression->parse(&token, m_ini_namespace, m_scope))
		return false;

	ConsumeToken();

	*out = std::move(expression);

	LogDebugW(L"  Expression: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::ConsumeSeparator(SeparatorMode mode)
{
    size_t pos = m_pos;
    while (pos < m_input.size() && iswspace(m_input[pos])) ++pos;
    if (mode == SeparatorMode::Comma) {
        if (pos == m_input.size() || m_input[pos] != L',') {
            SetError(L"Expected ',' between arguments", m_pos);
            return false;
        }
        ++pos;
        while (pos < m_input.size() && iswspace(m_input[pos])) ++pos;
    } else if (mode == SeparatorMode::Space) {
        if (pos == m_pos) {
            SetError(L"Expected whitespace between arguments", m_pos);
            return false;
        }
    } else {
        SetError(L"Invalid separator mode", m_pos);
        return false;
    }
    m_pos = pos;
    m_has_peek_token = false;
    m_peek_token.clear();
    m_error.clear();
    return true;
}

bool CommandArgumentReader::Finished()
{
	size_t pos = m_pos;

	while (pos < m_input.size())
	{
		wchar_t c = m_input[pos];

		if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n')
		{
			return false;
		}

		pos++;
	}

	return true;
}

bool CommandArgumentReader::Fail() const
{
	const wchar_t* error = m_error.empty() ? L"Unknown syntax error" : m_error.c_str();

	wstring prefix = L"Syntax Error in `" + wstring(m_command) + L"` command: `";

	LogOverlayW(LOG_WARNING_MONOSPACE,
		L"%ls%ls`\n"
		L"%*s^ %ls\n"
		L"  [%ls] @ [%ls]\n",
		prefix.c_str(), m_input.c_str(),
		(int)(std::min(prefix.size() + m_error_pos, prefix.size() + m_input.size())), L"", error,
		m_section, m_ini_namespace ? m_ini_namespace->c_str() : L"");

	return false;
}

void CommandArgumentReader::SetError(const wstring& error, size_t pos)
{
	// Preserve the first syntax error encountered, since subsequent
	// parsing failures are typically a consequence of the original one.
	if (!m_error.empty())
		return;

	m_error = error;
	m_error_pos = pos;
}

void CommandArgumentReader::SkipWhitespace()
{
	while (m_pos < m_input.size())
	{
		wchar_t c = m_input[m_pos];

		if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n')
			break;

		m_pos++;
	}
}

bool CommandArgumentReader::GetTokenInternal(size_t pos, wstring* token, size_t* token_trimmed_end_pos, PeekMode mode)
{
	// Scan until the next argument delimiter while respecting:
	//
	//   - quoted strings
	//   - escaped characters (namespaces)
	//   - nested [] blocks
	//   - nested () blocks
	//
	// Delimiters only terminate a token when not inside any nested structure.

	// token_trimmed_end_pos receives the position immediately after the
	// token, excluding trailing whitespace but before any separator.

	while (pos < m_input.size() && iswspace(m_input[pos]))
		pos++;

	size_t start = pos;

	std::vector<wchar_t> brackets;
	bool escaped = false;
	bool quoted = false;

	while (pos < m_input.size())
	{
		wchar_t c = m_input[pos];

		if (escaped)
		{
			escaped = false;
			pos++;
			continue;
		}

		if (c == L'\\')
		{
			if (!quoted) {
				// Namespace paths are syntax, not string escapes. In particular,
				// whitespace in their parent segment must not split a target.
				migoto::NamespaceScanner scanner;
				size_t namespace_end = pos;
				while (namespace_end < m_input.size() &&
					scanner.Consume(m_input[namespace_end], m_input, namespace_end))
					++namespace_end;
				if (namespace_end != pos) {
					pos = namespace_end;
					continue;
				}
			}
			escaped = true;
			pos++;
			continue;
		}

		if (c == L'"')
		{
			quoted = !quoted;
			pos++;
			continue;
		}

		if (!quoted)
		{
			switch (c)
			{
			case L'[':
				brackets.push_back(L']');
				break;
			case L'(':
				brackets.push_back(L')');
				break;
			case L']':
			case L')':
				if (brackets.empty() || brackets.back() != c) {
					SetError(L"Mismatched closing bracket", pos);
					return false;
				}
				brackets.pop_back();
				break;

			default:
				if (brackets.empty())
				{
					// Exit the scan while sharing the validation and trimming logic below.
					if (mode == PeekMode::Token && (c == L',' || iswspace(c)))
						goto end;

					if (mode == PeekMode::Argument && c == L',')
						goto end;
				}
			}
		}

		pos++;
	}

end:

	if (quoted)
	{
		SetError(L"Unterminated string literal", pos);
		return false;
	}

	if (!brackets.empty())
	{
		SetError(L"Unbalanced brackets", pos);
		return false;
	}

	size_t end = pos;

	while (end > start && iswspace(m_input[end - 1]))
		end--;

	if (end == start)
	{
		SetError(L"Expected argument", start);
		return false;
	}

	*token = m_input.substr(start, end - start);

	if (token_trimmed_end_pos)
		*token_trimmed_end_pos = end;

	return true;
}

#pragma endregion CommandArgumentReader

enum CommandListOperatorMask
{
	OP_UNARY = 1 << 0,
	OP_EXPONENT = 1 << 1,
	OP_MULTIPLICATION = 1 << 2,
	OP_ADD_SUBTRACT = 1 << 3,
	OP_SHIFT = 1 << 4,
	OP_RELATIONAL = 1 << 5,
	OP_EQUALITY = 1 << 6,
	OP_BITWISE_AND = 1 << 7,
	OP_BITWISE_XOR = 1 << 8,
	OP_BITWISE_OR = 1 << 9,
	OP_AND = 1 << 10,
	OP_OR = 1 << 11
};

static uint32_t GetOperatorMask(const wchar_t* token, size_t length)
{
	if (length == 1) {
		switch (token[0]) {
		case L'!':
		case L'~':
			return OP_UNARY;

		case L'+':
		case L'-':
			return OP_UNARY | OP_ADD_SUBTRACT;

		case L'*':
		case L'/':
		case L'%':
			return OP_MULTIPLICATION;

		case L'<':
		case L'>':
			return OP_RELATIONAL;

		case L'&':
			return OP_BITWISE_AND;

		case L'^':
			return OP_BITWISE_XOR;

		case L'|':
			return OP_BITWISE_OR;
		}
	}
	else if (length == 2) {
		if (!wcsncmp(token, L"**", 2))
			return OP_EXPONENT;

		if (!wcsncmp(token, L"//", 2))
			return OP_MULTIPLICATION;

		if (!wcsncmp(token, L"<<", 2) || !wcsncmp(token, L">>", 2))
			return OP_SHIFT;

		if (!wcsncmp(token, L"<=", 2) || !wcsncmp(token, L">=", 2))
			return OP_RELATIONAL;

		if (!wcsncmp(token, L"==", 2) || !wcsncmp(token, L"!=", 2))
			return OP_EQUALITY;

		if (!wcsncmp(token, L"&&", 2))
			return OP_AND;

		if (!wcsncmp(token, L"||", 2))
			return OP_OR;
	}
	else if (length == 3) {
		if (!wcsncmp(token, L"===", 3) || !wcsncmp(token, L"!==", 3))
			return OP_EQUALITY;
	}

	return 0;
}

// Returns the operator token at the start of `remain`, or an empty view when there is none.
// The result aliases operator_tokens, so its data() remains null terminated.
static std::wstring_view lex_operator(std::wstring_view remain)
{
	for (std::wstring_view op : operator_tokens)
	{
		if (remain.starts_with(op))
			return op;
	}

	return {};
}

// Same for function names, which are only operators when applied to a
// parenthesised argument. Delegates to MatchExpressionFunction so local
// unary registry coverage and `random` stay in sync with common/DX12.
static std::wstring_view lex_function(std::wstring_view remain)
{
	return MatchExpressionFunction(remain);
}

// Lexes and constructs the operand at the start of `remain`, which must not begin with whitespace.
// Returns the number of characters consumed, and throws CommandListSyntaxError when nothing matches.
//
// Where a token ends cannot be decided before knowing what it is:
// `vb0->stride` ends the identifier at the arrow,
// while a target may itself contain hyphens, brackets and namespace separators.
// The boundary search therefore stays paired with the parse_* chain,
// instead of running as a separate lexing pass.
//
// `token` is the caller's working token, shared across calls:
// it carries the candidate into each parse_* attempt,
// and the "Unrecognised identifier" message shows the last candidate it held.
static size_t lex_operand(std::wstring_view remain, shared_ptr<CommandListOperand>& operand, wstring& token, const wstring* ini_namespace, CommandListScope* scope)
{
	// Numeric Literal
	if ((remain[0] >= L'0' && remain[0] <= L'9') || remain[0] == L'.')
	{
		// - Supported inputs: DECIMAL 0.0001, HEX 0x0001, BIN 0b0001.
		// - Must tokenise subtraction operation first.
		// - Static optimisation will merge unary negation.
		// - Special literals (inf, nan, etc) are being parsed last.
		size_t float_len = remain.size();

		if (operand->parse_float(remain, ini_namespace, scope, float_len))
		{
			token.assign(remain.data(), float_len);
			LogDebug("      Float: \"%S\"\n", token.c_str());
			return float_len;
		}

		throw CommandListSyntaxError(L"Float not recognized: " + wstring(remain), operand->token_pos);
	}

	// Variable
	if (remain[0] == L'$')
	{
		if (remain.size() >= 6 && remain.starts_with(L"$pool"))
		{
			const size_t pool_length = FindResourceCopyTargetTokenEnd(remain, 1);
			if (pool_length)
			{
				token.assign(remain.data(), pool_length);
				auto pool_operand = make_shared<CommandListOperand>(operand->token_pos);
				if (pool_operand->parse_target(&token, ini_namespace, scope))
				{
					operand = std::move(pool_operand);
					LogDebugW(L"      ResourceCopyTarget: \"%ls\"\n", token.c_str());
					return pool_length;
				}
			}
		}

		size_t var_len = migoto::VariableTokenEnd(remain, 1);

		if (var_len)
		{
			token.assign(remain.data(), var_len);

			if (operand->parse_variable(&token, ini_namespace, scope))
			{
				LogDebug("      Variable: \"%S\"\n", token.c_str());
				return var_len;
			}
		}

		throw CommandListSyntaxError(L"Variable not recognized: " + wstring(remain), operand->token_pos);
	}

	const bool has_prefix = remain[0] == L'@' || remain[0] == L'#';

	// Other Tokens
	if (!has_prefix)
	{
		size_t len = FindIdentifierTokenEnd(remain, 0, OptionalChars::NONE);

		// Do not match identifiers followed by `->` (e.g. `vb0->stride`).
		if (len && len + 1 < remain.size() && remain[len] == '-' && remain[len + 1] == '>')
			len = 0;

		if (len)
		{
			token.assign(remain.data(), len);

			// Parse target without hyphen (e.g. `ib`, `vb0`).
			if (operand->parse_slot(&token, ini_namespace, scope))
			{
				LogDebug("      ResourceCopyTarget: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse ini params (e.g. `x`, `y0`, `z128`).
			if (operand->parse_ini_param(&token, ini_namespace, scope))
			{
				LogDebug("      IniParam: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse INI "ParamOverride" value getters (e.g. `TIME`, `INDEX_COUNT`).
			if (operand->parse_ini_keywords(&token, ini_namespace, scope))
			{
				LogDebug("      IniKeyword: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse special float (e.g. `inf`, `NaN`). Hyphen before `inf` is handled by operator.
			if (operand->parse_float(remain, ini_namespace, scope, len))
			{
				token.assign(remain.data(), len);
				LogDebug("      Float: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse scissor (e.g. `scissor0_top`).
			if (operand->parse_scissor(&token, ini_namespace, scope))
			{
				LogDebug("      Scissor: \"%S\"\n", token.c_str());
				return len;
			}
		}
	}

	// More loose match with hyphens, brackets and UTF-8.
	// Allows strings like `Pool\path like\namespace\chars_UTF-8[$index]->Call($PoolFoo[$index], 1)`.
	size_t len_target = FindResourceCopyTargetTokenEnd(remain, has_prefix ? 1 : 0);
	if (len_target)
	{
		token.assign(remain.data(), len_target);

		// Parse custom resource, pool or other target (e.g. `ResourceFoo`, `PoolFoo`, `cs-cb0`, `ib`).
		if (operand->parse_target(&token, ini_namespace, scope))
		{
			LogDebugW(L"      ResourceCopyTarget: \"%ls\"\n", token.c_str());
			return len_target;
		}

		// Parse Filter section value getters (e.g. `FilterA`).
		if (scope && operand->parse_resource_filter(token, ini_namespace))
		{
			LogDebug("      Filter: \"%S\"\n", token.c_str());
			return len_target;
		}

		// Shader members consume the complete token after resource targets have priority.
		if (!has_prefix && operand->parse_shader(&token, ini_namespace, scope))
		{
			LogDebug("      Shader: \"%S\"\n", token.c_str());
			return len_target;
		}
	}

	// Operand parsing failed.
	throw CommandListSyntaxError(L"Unrecognised identifier: " + token, operand->token_pos);
}

static void tokenise(const wstring* expression, CommandListSyntaxTree* tree, const wstring* ini_namespace, CommandListScope* scope, uint32_t& operator_mask)
{
	const wstring& expr = *expression;

	wstring token;
	size_t pos = 0;
	bool last_was_operand = false;

	LogDebug("    Tokenising \"%S\"\n", expr.c_str());

	while (true)
	{
		// Skip whitespace:
		pos = expr.find_first_not_of(L" \t", pos);
		if (pos == wstring::npos)
			return;

		size_t friendly_pos = pos;

		// A suffix view of `expr` is still null-terminated,
		// which the wcstof fallback in ReadDx11ExpressionNumber relies on.
		// Tokens copy their own text when stored in the syntax tree.
		std::wstring_view remain = std::wstring_view(expr).substr(pos);

		// Operators:
		if (std::wstring_view op = lex_operator(remain); !op.empty())
		{
			operator_mask |= GetOperatorMask(op.data(), op.size());

			LogDebug("      Operator: \"%S\"\n", op.data());

			tree->tokens.emplace_back(make_shared<CommandListOperatorToken>(friendly_pos, wstring(op)));

			pos += op.size();
			last_was_operand = false;
			continue;
		}

		// Functions:
		if (std::wstring_view fn = lex_function(remain); !fn.empty())
		{
			operator_mask |= OP_UNARY;

			LogDebug("      Function: \"%.*S\"\n", static_cast<int>(fn.size()), fn.data());

			tree->tokens.emplace_back(make_shared<CommandListOperatorToken>(friendly_pos, wstring(fn)));

			pos += fn.size();
			last_was_operand = false;
			continue;
		}

		auto operand = make_shared<CommandListOperand>(friendly_pos);

		pos += lex_operand(remain, operand, token, ini_namespace, scope);

		operand->token = token;

		tree->tokens.emplace_back(std::move(operand));

		if (last_was_operand)
		{
			throw CommandListSyntaxError(L"Unexpected identifier", friendly_pos);
		}

		last_was_operand = true;
	}
}

static void group_parenthesis(CommandListSyntaxTree* tree)
{
	CommandListSyntaxTree::Tokens::iterator i;
	CommandListOperatorToken* rbracket, * lbracket;

	for (i = tree->tokens.begin(); i != tree->tokens.end(); ++i) {
		rbracket = dynamic_cast<CommandListOperatorToken*>(i->get());

		if (!rbracket || rbracket->token != L")")
			continue;

		auto l = i;
		bool grouped = false;

		while (l != tree->tokens.begin()) {
			--l;

			lbracket = dynamic_cast<CommandListOperatorToken*>(l->get());

			if (lbracket && lbracket->token == L"(") {
				auto inner = std::make_shared<CommandListSyntaxTree>(lbracket->token_pos);

				// Everything strictly between '(' and ')'.
				inner->tokens.assign(std::next(l), i);

				// Erase '(' through ')'.
				i = tree->tokens.erase(l, std::next(i));

				// Replace them with the grouped tree.
				i = tree->tokens.insert(i, std::move(inner));

				grouped = true;
				break;
			}
		}

		if (!grouped)
			throw CommandListSyntaxError(L"Unmatched )", rbracket->token_pos);
	}

	for (i = tree->tokens.begin(); i != tree->tokens.end(); ++i) {
		lbracket = dynamic_cast<CommandListOperatorToken*>(i->get());

		if (lbracket && lbracket->token == L"(")
			throw CommandListSyntaxError(L"Unmatched (", lbracket->token_pos);
	}
}

// Expression operator definitions:
#define DEFINE_OPERATOR(name, operator_pattern, fn) \
class name##T : public CommandListOperator { \
public: \
	name##T( \
			std::shared_ptr<CommandListToken> lhs, \
			CommandListOperatorToken &t, \
			std::shared_ptr<CommandListToken> rhs \
		) : CommandListOperator(lhs, t, rhs) \
	{} \
	static const wchar_t* pattern() { return L##operator_pattern; } \
	float evaluate(float lhs, float rhs) override { return (fn); } \
}; \
static CommandListOperatorFactory<name##T> name;

// Highest level of precedence, allows for negative numbers
DEFINE_OPERATOR(unary_not_operator,     "!",  (!rhs));
DEFINE_OPERATOR(bitwise_not_operator,   "~",  migoto::bitwise::Not(rhs));
DEFINE_OPERATOR(unary_plus_operator,    "+",  (+rhs));
DEFINE_OPERATOR(unary_negate_operator,  "-",  (-rhs));

template<const migoto::unary::Function& Function>
class UnaryMathOperator : public CommandListOperator {
public:
	using CommandListOperator::CommandListOperator;
	static const wchar_t* pattern() { return Function.name.data(); }
	float evaluate(float, float rhs) override { return Function.evaluate(rhs); }
};

template<const migoto::unary::Function& Function>
static CommandListOperatorFactory<UnaryMathOperator<Function>> unary_math_operator;

class random_operatorT : public CommandListOperator {
public:
	random_operatorT(std::shared_ptr<CommandListToken> lhs, CommandListOperatorToken& token,
		std::shared_ptr<CommandListToken> rhs) : CommandListOperator(lhs, token, rhs) {}
	static const wchar_t* pattern() { return L"random"; }
	float evaluate(float, float maximum) override { return RandomExpressionValue(maximum); }
	bool static_evaluate(float* result, HackerDevice* device, bool evaluate_variables) override
	{
		if (!evaluate_variables || !rhs->static_evaluate(nullptr, device, true))
			return false;
		if (result) {
			float maximum;
			if (!rhs->static_evaluate(&maximum, device, true))
				return false;
			*result = RandomExpressionValue(maximum);
		}
		return true;
	}
};
static CommandListOperatorFactory<random_operatorT> random_operator;

// High level of precedence, right-associative. Lower than unary operators, so
// that 4**-2 works for square root
DEFINE_OPERATOR(exponent_operator,      "**", migoto::arithmetic::Power(lhs, rhs));

DEFINE_OPERATOR(multiplication_operator,"*",  migoto::arithmetic::Multiply(lhs, rhs));
DEFINE_OPERATOR(division_operator,      "/",  migoto::arithmetic::Divide(lhs, rhs));
DEFINE_OPERATOR(floor_division_operator,"//", migoto::arithmetic::FloorDivide(lhs, rhs));
DEFINE_OPERATOR(modulus_operator,       "%",  migoto::arithmetic::Remainder(lhs, rhs));

DEFINE_OPERATOR(addition_operator,      "+",  migoto::arithmetic::Add(lhs, rhs));
DEFINE_OPERATOR(subtraction_operator,   "-",  migoto::arithmetic::Subtract(lhs, rhs));

DEFINE_OPERATOR(left_shift_operator,    "<<", migoto::bitwise::ShiftLeft(lhs, rhs));
DEFINE_OPERATOR(right_shift_operator,   ">>", migoto::bitwise::ShiftRight(lhs, rhs));

DEFINE_OPERATOR(less_operator,          "<",  (lhs < rhs));
DEFINE_OPERATOR(less_equal_operator,    "<=", (lhs <= rhs));
DEFINE_OPERATOR(greater_operator,       ">",  (lhs > rhs));
DEFINE_OPERATOR(greater_equal_operator, ">=", (lhs >= rhs));

// The triple equals operator tests for binary equivalence - in particular,
// this allows us to test for negative zero, used in texture filtering to
// signify that nothing is bound to a given slot. Negative zero cannot be
// tested for using the regular equals operator, since -0.0 == +0.0. This
// operator could also test for specific cases of NAN (though, without the
// vs2015 toolchain "nan" won't parse as such).
DEFINE_OPERATOR(equality_operator,      "==", (lhs == rhs));
DEFINE_OPERATOR(inequality_operator,    "!=", (lhs != rhs));
DEFINE_OPERATOR(identical_operator,     "===", migoto::EqualFloatBits(lhs, rhs));
DEFINE_OPERATOR(not_identical_operator, "!==", !migoto::EqualFloatBits(lhs, rhs));

DEFINE_OPERATOR(bitwise_and_operator,   "&",  migoto::bitwise::And(lhs, rhs));
DEFINE_OPERATOR(bitwise_xor_operator,   "^",  migoto::bitwise::Xor(lhs, rhs));
DEFINE_OPERATOR(bitwise_or_operator,    "|",  migoto::bitwise::Or(lhs, rhs));

template<bool IsAnd>
class LogicalOperator : public CommandListOperator {
public:
	using CommandListOperator::CommandListOperator;

	static const wchar_t* pattern() { return IsAnd ? L"&&" : L"||"; }

	float evaluate(float left, float right) override
	{
		return IsAnd ? left && right : left || right;
	}

	float evaluate(CommandListState *state, HackerDevice *device) override
	{
		if (!state || !IsSafeToSkipEvaluation() || !G->ModRuntimeOptimizationsEnabled() ||
			!G->expression_short_circuit.load(std::memory_order_relaxed) || G->analyse_frame || gLogDebug)
			return CommandListOperator::evaluate(state, device);

		const bool left = lhs->evaluate(state, device) != 0.0f;
		if (migoto::logical::LeftDecides<IsAnd>(left))
			return left;
		return rhs->evaluate(state, device) != 0.0f;
	}
};

static CommandListOperatorFactory<LogicalOperator<true>> and_operator;
static CommandListOperatorFactory<LogicalOperator<false>> or_operator;

// TODO: Ternary if operator

static CommandListOperatorFactoryBase *unary_operators[] = {
	&unary_not_operator,
	&bitwise_not_operator,
	&unary_negate_operator,
	&unary_plus_operator,

	&unary_math_operator<migoto::unary::Sin>,
	&unary_math_operator<migoto::unary::Cos>,
	&unary_math_operator<migoto::unary::Tan>,
	&unary_math_operator<migoto::unary::Asin>,
	&unary_math_operator<migoto::unary::Acos>,
	&unary_math_operator<migoto::unary::Atan>,
	&unary_math_operator<migoto::unary::Abs>,
	&unary_math_operator<migoto::unary::Sign>,
	&unary_math_operator<migoto::unary::Ceil>,
	&unary_math_operator<migoto::unary::Floor>,
	&unary_math_operator<migoto::unary::Trunc>,
	&unary_math_operator<migoto::unary::Round>,
	&unary_math_operator<migoto::unary::Frac>,
	&unary_math_operator<migoto::unary::Sqrt>,
	&unary_math_operator<migoto::unary::Rsqrt>,
	&unary_math_operator<migoto::unary::Exp>,
	&unary_math_operator<migoto::unary::Exp2>,
	&unary_math_operator<migoto::unary::Log>,
	&unary_math_operator<migoto::unary::Log2>,
	&unary_math_operator<migoto::unary::Saturate>,
	&unary_math_operator<migoto::unary::CountBits>,

	&random_operator,
};
static CommandListOperatorFactoryBase *exponent_operators[] = {
	&exponent_operator,
};
static CommandListOperatorFactoryBase *multi_division_operators[] = {
	&multiplication_operator,
	&division_operator,
	&floor_division_operator,
	&modulus_operator,
};
static CommandListOperatorFactoryBase *add_subtract_operators[] = {
	&addition_operator,
	&subtraction_operator,
};
static CommandListOperatorFactoryBase* shift_operators[] = {
	&left_shift_operator,
	&right_shift_operator,
};
static CommandListOperatorFactoryBase *relational_operators[] = {
	&less_operator,
	&less_equal_operator,
	&greater_operator,
	&greater_equal_operator,
};
static CommandListOperatorFactoryBase *equality_operators[] = {
	&equality_operator,
	&inequality_operator,
	&identical_operator,
	&not_identical_operator,
};
static CommandListOperatorFactoryBase* bitwise_and_operators[] = {
	&bitwise_and_operator,
};
static CommandListOperatorFactoryBase* bitwise_xor_operators[] = {
	&bitwise_xor_operator,
};
static CommandListOperatorFactoryBase* bitwise_or_operators[] = {
	&bitwise_or_operator,
};
static CommandListOperatorFactoryBase *and_operators[] = {
	&and_operator,
};
static CommandListOperatorFactoryBase *or_operators[] = {
	&or_operator,
};

static CommandListSyntaxTree::Tokens::iterator transform_operators_token(
		CommandListSyntaxTree *tree,
		CommandListSyntaxTree::Tokens::iterator i,
		CommandListOperatorFactoryBase *factories[], int num_factories,
		bool unary)
{
	std::shared_ptr<CommandListOperatorToken> token;
	std::shared_ptr<CommandListOperator> op;
	std::shared_ptr<CommandListOperandBase> lhs;
	std::shared_ptr<CommandListOperandBase> rhs;
	int f;

	token = dynamic_pointer_cast<CommandListOperatorToken>(*i);
	if (!token)
		return i;

	for (f = 0; f < num_factories; f++) {
		if (token->token.compare(factories[f]->pattern()))
			continue;

		lhs = nullptr;
		rhs = nullptr;
		if (i > tree->tokens.begin())
			lhs = dynamic_pointer_cast<CommandListOperandBase>(*(i-1));
		if (i < tree->tokens.end() - 1)
			rhs = dynamic_pointer_cast<CommandListOperandBase>(*(i+1));

		if (unary) {
			// It is particularly important that we check that the
			// LHS is *not* an operand so the unary +/- operators
			// don't trump the binary addition/subtraction operators:
			if (rhs && !lhs) {
				op = factories[f]->create(nullptr, *token, *(i+1));
				i = tree->tokens.erase(i, i+2);
				i = tree->tokens.insert(i, std::move(op));
				break;
			}
		} else {
			if (lhs && rhs) {
				op = factories[f]->create(*(i-1), *token, *(i+1));
				i = tree->tokens.erase(i-1, i+2);
				i = tree->tokens.insert(i, std::move(op));
				break;
			}
		}
	}

	return i;
}

// Transforms operator tokens in the syntax tree into actual operators
static void transform_operators_visit(CommandListSyntaxTree *tree,
		CommandListOperatorFactoryBase *factories[], int num_factories,
		bool right_associative, bool unary)
{
	CommandListSyntaxTree::Tokens::iterator i;
	CommandListSyntaxTree::Tokens::reverse_iterator rit;

	if (!tree || tree->tokens.size() < 2)
		return;

	if (right_associative) {
		if (unary) {
			// Start at the second from the right
			for (rit = tree->tokens.rbegin() + 1; rit != tree->tokens.rend(); rit++) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				i = transform_operators_token(tree, rit.base() - 1, factories, num_factories, unary);
				rit = std::reverse_iterator<CommandListSyntaxTree::Tokens::iterator>(i + 1);
			}
		} else {
			for (rit = tree->tokens.rbegin() + 1; rit < tree->tokens.rend() - 1; rit++) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				i = transform_operators_token(tree, rit.base() - 1, factories, num_factories, unary);
				rit = std::reverse_iterator<CommandListSyntaxTree::Tokens::iterator>(i + 1);
			}
		}
	} else {
		if (unary) {
			throw CommandListSyntaxError(L"FIXME: Implement left-associative unary operators", 0);
		} else {
			// Since this is binary operators, skip the first and last
			// nodes as they must be operands, and this way I don't have to
			// worry about bounds checks.
			for (i = tree->tokens.begin() + 1; i < tree->tokens.end() - 1; i++)
				i = transform_operators_token(tree, i, factories, num_factories, unary);
		}
	}
}

static void transform_operators_recursive(CommandListWalkable *tree,
		CommandListOperatorFactoryBase *factories[], int num_factories,
		bool right_associative, bool unary)
{
	if (!tree)
		return;

	// Syntax trees contain their child nodes directly in tokens.
	if (CommandListSyntaxTree *syntax_tree = dynamic_cast<CommandListSyntaxTree *>(tree))
	{
		for (auto &token : syntax_tree->tokens)
		{
			if (CommandListWalkable *child = dynamic_cast<CommandListWalkable *>(token.get()))
				transform_operators_recursive(child, factories, num_factories, right_associative, unary);
		}

		transform_operators_visit(syntax_tree, factories, num_factories, right_associative, unary);

		return;
	}

	// Operators are also walkable, but their children are stored
	// separately as lhs_tree/rhs_tree rather than in tokens.
	if (CommandListOperator *op = dynamic_cast<CommandListOperator *>(tree))
	{
		if (op->lhs_tree)
		{
			if (CommandListWalkable *lhs = dynamic_cast<CommandListWalkable *>(op->lhs_tree.get()))
				transform_operators_recursive(lhs, factories, num_factories, right_associative, unary);
		}

		if (op->rhs_tree)
		{
			if (CommandListWalkable *rhs = dynamic_cast<CommandListWalkable *>(op->rhs_tree.get()))
				transform_operators_recursive(rhs, factories, num_factories, right_associative, unary);
		}
	}
}

// Using raw pointers here so that ::optimise() can call it with "this"
static void _log_syntax_tree(CommandListSyntaxTree *tree);
static void _log_token(CommandListToken *token)
{
	CommandListSyntaxTree *inner;
	CommandListOperator *op;
	CommandListOperatorToken *op_tok;
	CommandListOperand *operand;

	if (!token)
		return;

	// Can't use CommandListWalkable here, because it only walks over inner
	// syntax trees and this debug dumper needs to walk over everything

	inner = dynamic_cast<CommandListSyntaxTree*>(token);
	op = dynamic_cast<CommandListOperator*>(token);
	op_tok = dynamic_cast<CommandListOperatorToken*>(token);
	operand = dynamic_cast<CommandListOperand*>(token);
	if (inner) {
		_log_syntax_tree(inner);
	} else if (op) {
		LogInfoNoNL("Operator \"%S\"[ ", token->token.c_str());
		if (op->lhs_tree)
			_log_token(op->lhs_tree.get());
		else if (op->lhs)
			_log_token(dynamic_cast<CommandListToken*>(op->lhs.get()));
		if ((op->lhs_tree || op->lhs) && (op->rhs_tree || op->rhs))
			LogInfoNoNL(", ");
		if (op->rhs_tree)
			_log_token(op->rhs_tree.get());
		else if (op->rhs)
			_log_token(dynamic_cast<CommandListToken*>(op->rhs.get()));
		LogInfoNoNL(" ]");
	} else if (op_tok) {
		LogInfoNoNL("OperatorToken \"%S\"", token->token.c_str());
	} else if (operand) {
		LogInfoNoNL("Operand \"%S\"", token->token.c_str());
	} else {
		LogInfoNoNL("Token \"%S\"", token->token.c_str());
	}
}
static void _log_syntax_tree(CommandListSyntaxTree *tree)
{
	CommandListSyntaxTree::Tokens::iterator i;

	LogInfoNoNL("SyntaxTree[ ");
	for (i = tree->tokens.begin(); i != tree->tokens.end(); i++) {
		_log_token((*i).get());
		if (i != tree->tokens.end()-1)
			LogInfoNoNL(", ");
	}
	LogInfoNoNL(" ]");
}

static void log_syntax_tree(CommandListSyntaxTree *tree, const char *msg)
{
	if (!gLogDebug)
		return;

	LogInfo(msg);
	_log_syntax_tree(tree);
	LogInfo("\n");
}

template<class T>
static void log_syntax_tree(T token, const char *msg)
{
	if (!gLogDebug)
		return;

	LogInfo(msg);
	_log_token(dynamic_cast<CommandListToken*>(token.get()));
	LogInfo("\n");
}

bool CommandListExpression::parse(const wstring *expression, const wstring *ini_namespace, CommandListScope *scope)
{
	CommandListSyntaxTree tree(0);
    uint32_t operator_mask = 0;
    evaluatable.reset();

	try {
		tokenise(expression, &tree, ini_namespace, scope, operator_mask);

		group_parenthesis(&tree);

		if (operator_mask & OP_UNARY)
			transform_operators_recursive(&tree, unary_operators, ARRAYSIZE(unary_operators), true, true);
		if (operator_mask & OP_EXPONENT)
			transform_operators_recursive(&tree, exponent_operators, ARRAYSIZE(exponent_operators), true, false);
		if (operator_mask & OP_MULTIPLICATION)
			transform_operators_recursive(&tree, multi_division_operators, ARRAYSIZE(multi_division_operators), false, false);
		if (operator_mask & OP_ADD_SUBTRACT)
			transform_operators_recursive(&tree, add_subtract_operators, ARRAYSIZE(add_subtract_operators), false, false);
		if (operator_mask & OP_SHIFT)
			transform_operators_recursive(&tree, shift_operators, ARRAYSIZE(shift_operators), false, false);
		if (operator_mask & OP_RELATIONAL)
			transform_operators_recursive(&tree, relational_operators, ARRAYSIZE(relational_operators), false, false);
		if (operator_mask & OP_EQUALITY)
			transform_operators_recursive(&tree, equality_operators, ARRAYSIZE(equality_operators), false, false);
		if (operator_mask & OP_BITWISE_AND)
			transform_operators_recursive(&tree, bitwise_and_operators, ARRAYSIZE(bitwise_and_operators), false, false);
		if (operator_mask & OP_BITWISE_XOR)
			transform_operators_recursive(&tree, bitwise_xor_operators, ARRAYSIZE(bitwise_xor_operators), false, false);
		if (operator_mask & OP_BITWISE_OR)
			transform_operators_recursive(&tree, bitwise_or_operators, ARRAYSIZE(bitwise_or_operators), false, false);
		if (operator_mask & OP_AND)
			transform_operators_recursive(&tree, and_operators, ARRAYSIZE(and_operators), false, false);
		if (operator_mask & OP_OR)
			transform_operators_recursive(&tree, or_operators, ARRAYSIZE(or_operators), false, false);

		evaluatable = tree.finalise();
		log_syntax_tree(evaluatable, "Final syntax tree:\n");
		return true;
	} catch (const CommandListSyntaxError &e) {
		LogOverlay(LOG_WARNING_MONOSPACE,
				"Syntax Error: %S\n"
				"              %*s: %S\n",
				expression->c_str(), (int)e.pos+1, "^", e.msg.c_str());
		return false;
	}
}

float CommandListExpression::evaluate(CommandListState *state, HackerDevice *device)
{
	return evaluatable ? evaluatable->evaluate(state, device) : 0.0f;
}

bool CommandListExpression::static_evaluate(float *ret, HackerDevice *device, bool evaluate_variables)
{
	return evaluatable && evaluatable->static_evaluate(ret, device, evaluate_variables);
}

bool CommandListExpression::optimise(HackerDevice *device)
{
	std::shared_ptr<CommandListEvaluatable> replacement;
	bool ret;

	if (!evaluatable) {
		LogOverlay(LOG_DIRE, "BUG: Non-evaluatable expression, please report this and provide your d3dx.ini\n");
		evaluatable = std::make_shared<CommandListOperand>(0, L"<BUG>");
		return false;
	}

	ret = evaluatable->optimise(device, &replacement);

	if (replacement)
		evaluatable = replacement;

	return ret;
}

// Finalises the syntax trees in the operator into evaluatable operands,
// thereby making this operator also evaluatable.
std::shared_ptr<CommandListEvaluatable> CommandListOperator::finalise()
{
	auto lhs_finalisable = dynamic_pointer_cast<CommandListFinalisable>(lhs_tree);
	auto rhs_finalisable = dynamic_pointer_cast<CommandListFinalisable>(rhs_tree);
	auto lhs_evaluatable = dynamic_pointer_cast<CommandListEvaluatable>(lhs_tree);
	auto rhs_evaluatable = dynamic_pointer_cast<CommandListEvaluatable>(rhs_tree);

	if (lhs || rhs) {
		LogInfo("BUG: Attempted to finalise already final operator\n");
		throw CommandListSyntaxError(L"BUG", token_pos);
	}

	if (lhs_tree) { // Binary operators only
		if (!lhs && lhs_finalisable)
			lhs = lhs_finalisable->finalise();
		if (!lhs && lhs_evaluatable)
			lhs = lhs_evaluatable;
		if (!lhs)
			throw CommandListSyntaxError(L"BUG: LHS operand invalid", token_pos);
		lhs_tree = nullptr;
	}

	if (!rhs && rhs_finalisable)
		rhs = rhs_finalisable->finalise();
	if (!rhs && rhs_evaluatable)
		rhs = rhs_evaluatable;
	if (!rhs)
		throw CommandListSyntaxError(L"BUG: RHS operand invalid", token_pos);
	rhs_tree = nullptr;

	if ((!lhs || lhs->IsSafeToSkipEvaluation()) && rhs->IsSafeToSkipEvaluation()) {
		const std::wstring_view op(token);
		safe_to_skip_evaluation = migoto::logical::IsBooleanOperator(op);
		if (op == L"%") {
			// DRAW_TYPE is finite. A nonzero finite literal divisor keeps
			// fmod away from domain errors in common draw-type filters.
			const auto *left = dynamic_cast<const CommandListOperand *>(lhs.get());
			const auto *right = dynamic_cast<const CommandListOperand *>(rhs.get());
			safe_to_skip_evaluation = left && left->type == ParamOverrideType::DRAW_TYPE &&
				right && right->type == ParamOverrideType::VALUE &&
				migoto::logical::SafeDrawTypeDivisor(right->val);
		}
	}

	// Can't return "this", because that is an unmanaged version of the
	// pointer which is already managed elsewhere - if we were to create a
	// new managed pointer from that, we would have undefined behaviour.
	// Instead we just return nullptr to signify that this node does not
	// need to be replaced.
	return nullptr;
}

// Recursively finalises every node in the syntax tree. If the expression is
// valid the tree should be left with a single evaluatable node, which will be
// returned to the caller so that it can replace this tree with just the node.
// Throws a syntax error if the finalised nodes are not right.
std::shared_ptr<CommandListEvaluatable> CommandListSyntaxTree::finalise()
{
	std::shared_ptr<CommandListFinalisable> finalisable;
	std::shared_ptr<CommandListEvaluatable> evaluatable;
	std::shared_ptr<CommandListToken> token;
	Tokens::iterator i;

	for (i = tokens.begin(); i != tokens.end(); i++) {
		finalisable = dynamic_pointer_cast<CommandListFinalisable>(*i);
		if (finalisable) {
			evaluatable = finalisable->finalise();
			if (evaluatable) {
				// A recursive syntax tree has been finalised
				// and we replace it with its sole evaluatable
				// contents:
				token = dynamic_pointer_cast<CommandListToken>(evaluatable);
				if (!token) {
					LogInfo("BUG: finalised token did not cast back\n");
					throw CommandListSyntaxError(L"BUG", token_pos);
				}
				i = tokens.erase(i);
				i = tokens.insert(i, std::move(token));
			}
		}
	}

	// A finalised syntax tree should be reduced to a single evaluatable
	// operator/operand, which we pass back up the stack to replace this
	// tree
	if (tokens.empty())
		throw CommandListSyntaxError(L"Empty expression", 0);

	if (tokens.size() > 1)
		throw CommandListSyntaxError(L"Unexpected", tokens[1]->token_pos);

	evaluatable = dynamic_pointer_cast<CommandListEvaluatable>(tokens[0]);
	if (!evaluatable)
		throw CommandListSyntaxError(L"Non-evaluatable", tokens[0]->token_pos);

	return evaluatable;
}

CommandListSyntaxTree::Walk CommandListSyntaxTree::walk()
{
	Walk ret;
	std::shared_ptr<CommandListWalkable> inner;
	Tokens::iterator i;

	for (i = tokens.begin(); i != tokens.end(); i++) {
		inner = dynamic_pointer_cast<CommandListWalkable>(*i);
		if (inner)
			ret.push_back(std::move(inner));
	}

	return ret;
}

float CommandListOperator::evaluate(CommandListState *state, HackerDevice *device)
{
	if (lhs) // Binary operator
		return evaluate(lhs->evaluate(state, device), rhs->evaluate(state, device));
	return evaluate(std::numeric_limits<float>::quiet_NaN(), rhs->evaluate(state, device));
}

bool CommandListOperator::static_evaluate(float *ret, HackerDevice *device, bool evaluate_variables)
{
	if (!ret)
		return rhs->static_evaluate(nullptr, device, evaluate_variables) &&
			(!lhs || lhs->static_evaluate(nullptr, device, evaluate_variables));

	float lhs_static = std::numeric_limits<float>::quiet_NaN(), rhs_static;
	bool is_static;

	is_static = rhs->static_evaluate(&rhs_static, device, evaluate_variables);
	if (lhs) // Binary operator
		is_static = lhs->static_evaluate(&lhs_static, device, evaluate_variables) && is_static;

	if (is_static) {
		if (ret)
			*ret = evaluate(lhs_static, rhs_static);
		return true;
	}

	return false;
}

bool CommandListOperator::optimise(HackerDevice *device, std::shared_ptr<CommandListEvaluatable> *replacement)
{
	std::shared_ptr<CommandListEvaluatable> lhs_replacement;
	std::shared_ptr<CommandListEvaluatable> rhs_replacement;
	shared_ptr<CommandListOperand> operand;
	bool making_progress = false;
	float static_val;
	wstring static_val_str;

	if (lhs)
		making_progress = lhs->optimise(device, &lhs_replacement) || making_progress;
	if (rhs)
		making_progress = rhs->optimise(device, &rhs_replacement) || making_progress;

	if (lhs_replacement)
		lhs = lhs_replacement;
	if (rhs_replacement)
		rhs = rhs_replacement;

	if (!static_evaluate(&static_val, device))
		return making_progress;

	// FIXME: Pretty print rather than dumping syntax tree
	LogInfoNoNL("Statically evaluated \"");
	_log_token(dynamic_cast<CommandListToken*>(this));
	LogInfo("\" as %f\n", static_val);
	static_val_str = std::to_wstring(static_val);

	operand = make_shared<CommandListOperand>(token_pos, static_val_str.c_str());
	operand->type = ParamOverrideType::VALUE;
	operand->val = static_val;
	*replacement = dynamic_pointer_cast<CommandListEvaluatable>(operand);
	return true;
}

CommandListSyntaxTree::Walk CommandListOperator::walk()
{
	Walk ret;
	std::shared_ptr<CommandListWalkable> lhs;
	std::shared_ptr<CommandListWalkable> rhs;

	lhs = dynamic_pointer_cast<CommandListWalkable>(lhs_tree);
	rhs = dynamic_pointer_cast<CommandListWalkable>(rhs_tree);

	if (lhs)
		ret.push_back(std::move(lhs));
	if (rhs)
		ret.push_back(std::move(rhs));

	return ret;
}

static void LogAssignmentValue(CommandListState* state, const char* prefix, float value)
{
    // Identity values can be too small for fixed decimal output. Let the
    // frame-analysis writer format them so it also applies its usual locale.
    if ((G->analyse_frame || gLogDebug) && value != 0.0f && std::abs(value) < 0.001f)
        COMMAND_LIST_LOG(state, "%s%.9g\n", prefix, value);
    else
        COMMAND_LIST_LOG(state, "%s%f\n", prefix, value);
}

void ParamOverride::run(CommandListState *state)
{
	float *dest = &(G->iniParams[param_idx].*param_component);
	float orig = *dest;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	*dest = expression.evaluate(state);

	LogAssignmentValue(state, "  ini param override = ", *dest);

	state->update_params |= (*dest != orig);
}

void VariableAssignment::run(CommandListState *state)
{
	if (var->flags & VariableFlags::LOCKED)
		return;
	float orig = var->fval;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	var->fval = expression.evaluate(state);

	LogAssignmentValue(state, "  = ", var->fval);

	if (var->flags & VariableFlags::PERSIST)
		G->user_config_dirty |= (var->fval != orig);
}

bool AssignmentCommand::optimise(HackerDevice *device)
{
	return expression.optimise(device);
}

static bool operand_allowed_in_context(ParamOverrideType type, CommandListScope *scope)
{
	return scope || type == ParamOverrideType::CURSOR_VISIBLE || migoto::AllowedOutsideCommandList(type);
}

bool valid_variable_name(const wstring &name)
{
	return migoto::ValidVariableName(name);
}

bool parse_command_list_var_name(const wstring &name, const wstring *ini_namespace, CommandListVariable **target)
{
	CommandListVariables::iterator var = command_list_globals.end();

    if (target) *target = nullptr;
	if (!target || name.length() < 2 || name[0] != L'$')
		return false;

	// We need value in lower case so our keys will be consistent in the
	// unordered_map. ParseCommandList will have already done this, but the
	// Key/Preset parsing code will not have, and rather than require it to
	// we do it here:
	wstring low_name(name);
    if (low_name.size() > 1 && low_name[1] == L'\\')
        std::transform(low_name.begin(), low_name.end(), low_name.begin(), ::towlower);
    else
        for (wchar_t& c : low_name) c = ascii_tolower(c);

	var = command_list_globals.end();
	if (ini_namespace && !ini_namespace->empty())
		var = command_list_globals.find(get_namespaced_var_name_lower(low_name, ini_namespace));
	if (var == command_list_globals.end())
		var = command_list_globals.find(low_name);
	if (var == command_list_globals.end())
		return false;

	*target = &var->second;
	return true;
}

bool CommandListOperand::parse_float(std::wstring_view operand, const wstring* ini_namespace, CommandListScope* scope, size_t& out_length)
{
	if (!ReadDx11ExpressionNumber(operand, val, out_length))
		return false;

	type = ParamOverrideType::VALUE;
	return operand_allowed_in_context(type, scope);
}

bool CommandListOperand::parse_ini_param(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	if (ParseIniParamName(operand->c_str(), &param_idx, &param_component)) {
		type = ParamOverrideType::INI_PARAM;
		// Reserve space in IniParams for this variable:
		G->iniParamsReserved = std::max(G->iniParamsReserved, param_idx + 1);
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_variable(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	CommandListVariable* var = nullptr;

	if (find_local_variable(*operand, scope, &var) ||
		parse_command_list_var_name(*operand, ini_namespace, &var)) {
		type = ParamOverrideType::VARIABLE;
		var_ftarget = &var->fval;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_slot(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
    if (!texture_filter_target.ParseTarget(operand->c_str(), true, ini_namespace, scope, false)) return false;
    type = ParamOverrideType::TEXTURE;
    return operand_allowed_in_context(type, scope);
}

bool CommandListOperand::parse_target(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	int ret;
	ret = texture_filter_target.ParseTarget(operand->c_str(), true, ini_namespace, scope);
	if (ret) {
		type = ParamOverrideType::TEXTURE;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_shader(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
    if (!operand || !shader_target.ParseTarget(operand->c_str(), true, ini_namespace, scope)) return false;
    type = ParamOverrideType::SHADER;
    return operand_allowed_in_context(type, scope);
}

bool CommandListOperand::parse_resource_filter(const std::wstring& operand, const std::wstring* ini_namespace)
{
    const auto member = operand.find(L"->");
    const bool identity = !operand.empty() && operand.front() == L'@';
    if (!identity && member == std::wstring::npos)
        return false;
    if (member != std::wstring::npos) {
        const auto suffix = operand.substr(member);
        if (identity)
            return false;
        if (!_wcsicmp(suffix.c_str(), L"->format"))
            filter_property = FilterProperty::Format;
        else if (!_wcsicmp(suffix.c_str(), L"->confidence"))
            filter_property = FilterProperty::Confidence;
        else
            return false;
    }
    resource_filter = FindResourceFilter(identity ? operand.substr(1) : operand.substr(0, member), ini_namespace);
    if (!resource_filter)
        return false;
    type = ParamOverrideType::RESOURCE_FILTER;
    return true;
}

bool CommandListOperand::parse_scissor(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	static_assert(migoto::ScissorRectCount == D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
	type = migoto::ParseIndexedScissor(*operand, scissor);
	return type != ParamOverrideType::INVALID && operand_allowed_in_context(type, scope);
}

bool CommandListOperand::parse_ini_keywords(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	switch (migoto::ReadGraphicsConstant(*operand, val)) {
	case migoto::GraphicsConstant::Value:
		type = ParamOverrideType::VALUE;
		return operand_allowed_in_context(type, scope);
	case migoto::GraphicsConstant::Invalid:
		return false;
	case migoto::GraphicsConstant::Unmatched:
		break;
	}
	type = lookup_enum_val<const wchar_t*, ParamOverrideType>
		(ParamOverrideTypeNames, operand->c_str(), ParamOverrideType::INVALID);
	if (type != ParamOverrideType::INVALID)
		return operand_allowed_in_context(type, scope);
	return false;
}

bool CommandListOperand::parse(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	if (!operand || operand->empty())
		return false;
	size_t length = 0;
	if (parse_float(*operand, ini_namespace, scope, length) && length == operand->size())
		return true;
	return parse_ini_param(operand, ini_namespace, scope) ||
		parse_variable(operand, ini_namespace, scope) ||
		parse_target(operand, ini_namespace, scope) ||
		parse_shader(operand, ini_namespace, scope) ||
		parse_scissor(operand, ini_namespace, scope) ||
		parse_ini_keywords(operand, ini_namespace, scope);
}

// Parse IniParams overrides, in forms such as
// x = 0.3 (set parameter to specific value, e.g. for shader partner filtering)
// y2 = ps-t0 (use parameter for texture filtering based on texture slot of shader type)
// z3 = rt_width / rt_height (set parameter to render target width/height)
// w4 = res_width / res_height (set parameter to resolution width/height)
bool ParseCommandListIniParamOverride(const wchar_t *section,
		const wchar_t *key, wstring *val, CommandList *command_list,
		const wstring *ini_namespace)
{
	ParamOverride *param = new ParamOverride();

	if (!ParseIniParamName(key, &param->param_idx, &param->param_component))
		goto bail;

	if (!param->expression.parse(val, ini_namespace, command_list->scope))
		goto bail;

	// Reserve space in IniParams for this variable:
	G->iniParamsReserved = std::max(G->iniParamsReserved, param->param_idx + 1);

	param->ini_line = L"[" + wstring(section) + L"] " + wstring(key) + L" = " + *val;
	command_list->commands.push_back(std::shared_ptr<CommandListCommand>(param));
	return true;
bail:
	delete param;
	return false;
}

bool ParseCommandListVariableAssignment(const wchar_t* section,
    const wchar_t* key, wstring* val, const wstring* raw_line,
    CommandList* command_list, CommandList* pre_command_list, CommandList* post_command_list,
    const wstring* ini_namespace)
{
    wstring line = key ? key : L"";
    if (line.empty() && raw_line) line = *raw_line;
    if (line.empty() || !val) return false;
    CommandArgumentReader args(L"variable_assignment", line, section, ini_namespace, pre_command_list->scope);
    wstring name;
    if (!args.PeekToken(&name)) return args.Fail();
    const bool local = name == L"local";
    if (local) {
        if (!args.ConsumeToken() || !args.ConsumeSeparator(SeparatorMode::Space)) return args.Fail();
    }
    if (!args.GetToken(&name, CommandArgumentReader::PeekMode::Argument) ||
        !args.Finished() || name.empty() || name[0] != L'$') return false;
    if (name.back() == L']') return false; // Pool variables are handled by the target parser.
    if (local && (!pre_command_list->scope || pre_command_list->scope->empty())) return false;
    if (local && !declare_local_variable(section, name, pre_command_list, ini_namespace)) return false;
    auto rollback_local = [&]() {
        if (local) {
            pre_command_list->scope->front().erase(name);
            pre_command_list->static_vars.pop_front();
        }
    };
    if (local && val->empty()) return true;
    CommandArgumentReader target(L"variable_assignment", name, section, ini_namespace, pre_command_list->scope);
    CommandListVariable* variable = nullptr;
    if (!target.GetVariable(variable, false, CommandArgumentReader::PeekMode::Argument) || !target.Finished()) {
        if (!local && !variable && PreserveUserConfigVariable(section, name, *val, ini_namespace))
            return true; // Retained for a disabled mod. No assignment to execute.
        rollback_local();
        return target.Fail();
    }
    if (!local && IsUserConfigPersistentAssignment(section, ini_namespace) &&
        !(variable->flags & VariableFlags::PERSIST)) {
        PreserveUserConfigVariable(section, name, *val, ini_namespace);
        rollback_local();
        return false;
    }
    auto command = std::make_shared<VariableAssignment>();
    command->var = variable;
    if (!command->expression.parse(val, ini_namespace, command_list->scope)) {
        rollback_local();
        return false;
    }
    command->ini_line = L"[" + wstring(section) + L"] " + line + L" = " + *val;
    command_list->commands.push_back(command);
    return true;
}

ResourcePool::~ResourcePool()
{
	ResourcePoolCache::iterator i;

	for (i = cache.begin(); i != cache.end(); i++) {
		if (i->second.first)
			i->second.first->Release();
	}
	cache.clear();
}

void ResourcePool::emplace(uint32_t hash, ID3D11Resource *resource, ID3D11Device *device)
{
    Microsoft::WRL::ComPtr<ID3D11Resource> retained(resource);
    const auto found = cache.find(hash);
    if (found == cache.end()) {
        cache.emplace(hash, pair<ID3D11Resource*, ID3D11Device*>{retained.Get(), device});
        retained.Detach();
    } else {
        ID3D11Resource* previous = found->second.first;
        found->second = {retained.Detach(), device};
        if (previous) previous->Release();
    }
}

ResourcePool::RejectedCreation* ResourcePool::FindRejectedCreation(ID3D11Device* device, const void* desc, size_t size) const
{
    if (rejected_creations) {
        for (auto& rejected : *rejected_creations) {
            if (rejected.device == device && rejected.size == size &&
                std::memcmp(rejected.descriptor.data(), desc, size) == 0)
                return &rejected;
        }
    }
    return nullptr;
}

bool ResourcePool::CreationDeferred(ID3D11Device* device, const void* desc, size_t size) const
{
    const auto* rejected = FindRejectedCreation(device, desc, size);
    return rejected && GetTickCount64() < rejected->retry_at;
}

void ResourcePool::RecordInvalidCreation(ID3D11Device* device, const void* desc, size_t size)
{
    if (size > sizeof(D3D11_TEXTURE2D_DESC))
        return;
    auto* rejected = FindRejectedCreation(device, desc, size);
    if (!rejected) {
        if (!rejected_creations)
            rejected_creations = std::make_unique<std::array<RejectedCreation, 4>>();
        rejected = &*std::min_element(rejected_creations->begin(), rejected_creations->end(),
            [](const auto& a, const auto& b) { return a.retry_at < b.retry_at; });
        std::memcpy(rejected->descriptor.data(), desc, size);
        rejected->size = size;
        rejected->device = device;
    }
    rejected->retry_at = GetTickCount64() + 1000;
}

template<typename Descriptor>
static Descriptor ResolvePoolDescriptor(Descriptor desc)
{
    if constexpr (!std::is_same_v<Descriptor, D3D11_BUFFER_DESC>) {
        if (!desc.MipLevels) {
            UINT extent = desc.Width;
            if constexpr (!std::is_same<Descriptor, D3D11_TEXTURE1D_DESC>::value)
                extent = (std::max)(extent, desc.Height);
            if constexpr (std::is_same<Descriptor, D3D11_TEXTURE3D_DESC>::value)
                extent = (std::max)(extent, desc.Depth);
            do { ++desc.MipLevels; extent >>= 1; } while (extent);
        }
    }
    return desc;
}

template <typename ResourceType,
	 typename DescType,
	HRESULT (__stdcall ID3D11Device::*CreateResource)(THIS_
	      const DescType *pDesc,
	      const D3D11_SUBRESOURCE_DATA *pInitialData,
	      ResourceType **ppTexture)
	>
static ResourceType* GetResourceFromPool(
		const wstring *ini_line,
		ResourceType *src_resource,
		ResourceType *dst_resource,
		ResourcePool *resource_pool,
		CommandListState *state,
		DescType *desc)
{
	ResourceType *resource = NULL;
	DescType old_desc;
	uint32_t hash;
	size_t size;
	HRESULT hr;
	ResourcePoolCache::iterator pool_i;

	// We don't want to use the CalTexture2D/3DDescHash functions because
	// the resolution override could produce the same hash for distinct
	// texture descriptions. The fast hash selects a bucket; full device,
    // dimension and descriptor checks establish reusable resource identity.
	hash = crc32c_hw(0, desc, sizeof(DescType));

	pool_i = Profiling::lookup_map(resource_pool->cache, hash, &Profiling::resource_pool_lookup_overhead);
    if (pool_i != resource_pool->cache.end() && pool_i->second.first &&
        pool_i->second.second == state->mOrigDevice1) {
        D3D11_RESOURCE_DIMENSION requested_type, cached_type;
        src_resource->GetType(&requested_type);
        pool_i->second.first->GetType(&cached_type);
        if (requested_type == cached_type) {
            resource = static_cast<ResourceType*>(pool_i->second.first);
            DescType cached_desc{};
            resource->GetDesc(&cached_desc);
            const DescType expected = ResolvePoolDescriptor(*desc);
            if (std::memcmp(&cached_desc, &expected, sizeof(expected)) == 0) {
                if (resource != dst_resource) Profiling::resource_pool_swaps++;
                resource->AddRef();
                return resource;
            }
        }
        // A lookup hash is only a bucket, never resource identity. Keep the
        // old entry intact until its replacement is successfully created.
    }
	if (resource_pool->CreationDeferred(state->mOrigDevice1, desc, sizeof(*desc)))
		return nullptr;
	LogInfoW(L"Creating cached resource %ls\n", ini_line->c_str());
	Profiling::resources_created++;

    Microsoft::WRL::ComPtr<ResourceType> created;
	hr = (state->mOrigDevice1->*CreateResource)(desc, NULL, created.GetAddressOf());
	if (FAILED(hr)) {
		LogInfoW(L"Resource copy failed %ls: 0x%lx\n", ini_line->c_str(), hr);
		LogResourceDesc(desc);
		src_resource->GetDesc(&old_desc);
		LogInfo("Original resource was:\n");
		LogResourceDesc(&old_desc);

        // Back off only for an invalid description on this device. Transient
        // allocation/device errors remain eligible for an immediate retry.
        if (hr == E_INVALIDARG)
            resource_pool->RecordInvalidCreation(state->mOrigDevice1, desc, sizeof(*desc));
		return NULL;
	}
	resource_pool->emplace(hash, created.Get(), state->mOrigDevice1);
	size = resource_pool->cache.size();
	if (size > 1)
		LogInfo("  NOTICE: cache now contains %Ii resources\n", size);

	LogDebugResourceDesc(desc);
	return created.Detach();
}

CustomResource::CustomResource() :
	resource(NULL),
	device(NULL),
	view(NULL),
	is_null(true),
	substantiated(false),
	bind_flags((D3D11_BIND_FLAG)0),
	misc_flags((D3D11_RESOURCE_MISC_FLAG)0),
	stride(0),
	offset(0),
	buf_size(0),
	format(DXGI_FORMAT_UNKNOWN),
    match_format(static_cast<DXGI_FORMAT>(-1)),
    match_dhash(0),
	source_stride(0),
	max_copies_per_frame(0),
	frame_no(0),
	copies_this_frame(0),
	pool(nullptr),
	pool_index(-2),
	override_type(CustomResourceType::INVALID),
	override_bind_flags(CustomResourceBindFlags::INVALID),
	override_misc_flags(ResourceMiscFlags::INVALID),
	override_format((DXGI_FORMAT)-1),
	override_color_space(CustomColorSpace::DEFAULT),
	override_width(-1),
	override_height(-1),
	override_depth(-1),
	override_mips(-1),
	override_array(-1),
	override_msaa(-1),
	override_msaa_quality(-1),
	override_byte_width(-1),
	override_stride(-1),
	width_multiply(1.0f),
	height_multiply(1.0f),
	initial_data(NULL),
	initial_data_size(0)
{}

CustomResource::~CustomResource()
{
	if (resource)
		resource->Release();
	if (view)
		view->Release();
	// initial_data is always an owned malloc snapshot (see CopyMetadataFrom);
	// pool_index describes pool semantics, not ownership.
	free(initial_data);
	initial_data = nullptr;
}

static bool CanAddResourceFlags(const CustomResource* resource, D3D11_BIND_FLAG extra)
{
	const UINT combined = resource->bind_flags | extra;
	return !(combined & D3D11_BIND_CONSTANT_BUFFER) || combined == D3D11_BIND_CONSTANT_BUFFER;
}

bool CustomResource::AddFlags(D3D11_BIND_FLAG extra_bind_flags, D3D11_RESOURCE_MISC_FLAG extra_misc_flags, bool recursive)
{
	if (pool && recursive)
		return pool->PropagateFlags(extra_bind_flags, extra_misc_flags);
	if (!CanAddResourceFlags(this, extra_bind_flags)) {
		LogOverlayW(LOG_WARNING, L"Cannot combine constant-buffer and other bind flags - [%ls]\n", name.c_str());
		return false;
	}
	const auto combined_bind = static_cast<D3D11_BIND_FLAG>(bind_flags | extra_bind_flags);
	auto combined_misc = static_cast<D3D11_RESOURCE_MISC_FLAG>(misc_flags | extra_misc_flags);
	if (combined_bind & D3D11_BIND_CONSTANT_BUFFER)
		combined_misc = static_cast<D3D11_RESOURCE_MISC_FLAG>(combined_misc &
			~(D3D11_RESOURCE_MISC_BUFFER_STRUCTURED | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS));
	bind_flags = combined_bind;
	misc_flags = combined_misc;
	return true;
}

// Takes ownership of data. Must be allocated with malloc() and must not be freed by the caller.
void CustomResource::InitializeHandleInfo(void* data, size_t data_size)
{
	if (!data || !data_size)
		return;

	if (!handle_info)
		handle_info = std::make_unique<ResourceHandleInfo>();

	handle_info->SetDataCache(data, data_size);
}

// Creates a view into cached CPU-side data of another resource.
// Shares ownership of the underlying buffer (no copying), only offset/size metadata changes.
// Enables GetRegionHash() on subregions of GPU-copy-like resources with minimal overhead.
void CustomResource::SetHandleInfo(ID3D11Resource* source, size_t offset, size_t data_size)
{
    CriticalSectionGuard(&G->mCriticalSection);
    ResourceHandleInfo* src_handle_info = source ? GetResourceHandleInfo(source) : nullptr;
    if (!src_handle_info || !src_handle_info->cached_data ||
        offset >= src_handle_info->cached_data_size ||
        src_handle_info->cached_data_offset > SIZE_MAX - offset) {
        if (handle_info)
            handle_info->ClearDataCache();
        return;
    }

    const size_t available = src_handle_info->cached_data_size - offset;
    const size_t view_size = data_size ? (std::min)(data_size, available) : available;
    // Keep the allocation alive while resetting this view's metadata/hash cache.
    auto snapshot = src_handle_info->cached_data;
    const size_t view_offset = src_handle_info->cached_data_offset + offset;
    if (!handle_info)
        handle_info = std::make_unique<ResourceHandleInfo>();
    handle_info->InitializeDataCache(view_size, view_offset);
    handle_info->cached_data = std::move(snapshot);
}

ResourceHandleInfo* CustomResource::GetHandleInfo()
{
	if (!handle_info || !handle_info->cached_data || !handle_info->cached_data_size) {
		return nullptr;
	}

	return handle_info.get();
}

class ResourceCreationModeScope {
public:
    ResourceCreationModeScope() { LockResourceCreationMode(); }
    ~ResourceCreationModeScope() { UnlockResourceCreationMode(); }
    ResourceCreationModeScope(const ResourceCreationModeScope&) = delete;
    ResourceCreationModeScope& operator=(const ResourceCreationModeScope&) = delete;
};

void CustomResource::Substantiate(ID3D11Device *mOrigDevice1,
		D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags)
{
	// We only allow a custom resource to be substantiated once. Otherwise
	// we could end up reloading it again if it is later set to null. Also
	// prevents us from endlessly retrying to load a custom resource from a
	// file that doesn't exist:
	if (substantiated)
		return;
	substantiated = true;

	// If this custom resource has already been set through other means we
	// won't overwrite it:
	if (resource || view)
		return;
	InvalidateAliasMetadata();

	Profiling::resources_created++;

	// Add any extra bind flags necessary for the current assignment. This
	// covers many (but not all) of the cases 3DMigoto cannot deduce
	// earlier during parsing - it will cover custom resources copied by
	// reference to other custom resources when the "this" resource target
	// is assigned. There are some complicated cases that could still need
	// bind_flags to be manually specified - where multiple bind flags are
	// required and cannot be deduced at parse time.
	this->bind_flags = (D3D11_BIND_FLAG)(this->bind_flags | bind_flags);
	this->misc_flags = (D3D11_RESOURCE_MISC_FLAG)(this->misc_flags | misc_flags);

	// If the resource section has enough information to create a resource
	// we do so the first time it is loaded from. The reason we do it this
	// late is to make sure we know which device is actually being used to
	// render the game - FC4 creates about a dozen devices with different
	// parameters while probing the hardware before it settles on the one
	// it will actually use.

	ResourceCreationModeScope creation_mode;

	if (!filename.empty()) {
		LoadFromFile(mOrigDevice1);
	} else {
		switch (override_type) {
			case CustomResourceType::BUFFER:
			case CustomResourceType::STRUCTURED_BUFFER:
			case CustomResourceType::RAW_BUFFER:
				SubstantiateBuffer(mOrigDevice1, NULL, 0);
				break;
			case CustomResourceType::TEXTURE1D:
				SubstantiateTexture1D(mOrigDevice1);
				break;
			case CustomResourceType::TEXTURE2D:
			case CustomResourceType::CUBE:
				SubstantiateTexture2D(mOrigDevice1);
				break;
			case CustomResourceType::TEXTURE3D:
				SubstantiateTexture3D(mOrigDevice1);
				break;
		}
	}

}

void CustomResource::LoadBufferFromFile(ID3D11Device *mOrigDevice1)
{
	DWORD size, read_size;
	void *buf = NULL;
	HANDLE f;

	f = CreateFile(filename.c_str(), GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		LogOverlayW(LOG_WARNING, L"Failed to load custom buffer resource %ls: %d\n", filename.c_str(), GetLastError());
		return;
	}

	size = GetFileSize(f, 0);
	buf = malloc(size); // malloc to allow realloc to resize it if the user overrode the size
	if (!buf) {
		LogOverlayW(LOG_DIRE, L"Out of memory loading %ls\n", filename.c_str());
		goto out_close;
	}

	if (!ReadFile(f, buf, size, &read_size, 0) || size != read_size) {
		LogOverlayW(LOG_WARNING, L"Error reading custom buffer from file %ls\n", filename.c_str());
		goto out_delete;
	}

	SubstantiateBuffer(mOrigDevice1, &buf, size);

	buf_size = (UINT)size;
    buf_size_is_length = false;

	// TODO: Research for possible usefulness of RAM caching of loaded files.
	//if(G->track_region_hashes)
	//	InitializeHandleInfo(buf, buf_size);

out_delete:
	//if (!G->track_region_hashes)
	free(buf);
out_close:
	CloseHandle(f);
}

DirectX::WIC_LOADER_FLAGS CustomResource::GetWICFlags(const wstring& path) const
{
    if (override_color_space == CustomColorSpace::SRGB)
        return DirectX::WIC_LOADER_FLAGS::WIC_LOADER_FORCE_SRGB;
    if (override_color_space == CustomColorSpace::LINEAR)
        return DirectX::WIC_LOADER_FLAGS::WIC_LOADER_IGNORE_SRGB;
    return G->gForceDetectColorSpace && PngHasSrgbChunk(path) ? DirectX::WIC_LOADER_FLAGS::WIC_LOADER_FORCE_SRGB :
        DirectX::WIC_LOADER_FLAGS::WIC_LOADER_DEFAULT;
}

void CustomResource::LoadFromFile(ID3D11Device *mOrigDevice1)
{
	HRESULT hr;

	switch (override_type) {
		case CustomResourceType::BUFFER:
		case CustomResourceType::STRUCTURED_BUFFER:
		case CustomResourceType::RAW_BUFFER:
			return LoadBufferFromFile(mOrigDevice1);
	}

	// This code path doesn't get a chance to override the resource
	// description, since DirectXTK takes care of that, but we can pass in
	// bind flags at least, which is sometimes necessary in complex
	// situations where 3DMigoto cannot automatically determine these or
	// when manipulating driver heuristics:
	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		bind_flags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		misc_flags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;

	// XXX: We are not creating a view with DirecXTK because
	// 1) it assumes we want a shader resource view, which is an
	//    assumption that doesn't fit with the goal of this code to
	//    allow for arbitrary resource copying, and
	// 2) we currently won't use the view in a source custom
	//    resource, even if we are referencing it into a compatible
	//    slot. We might improve this, and if we do, I don't want
	//    any surprises caused by a view of the wrong type we
	//    happen to have created here and forgotten about.
	// If we do start using the source custom resource's view, we
	// could do something smart here, like only using it if the
	// bind_flags indicate it will be used as a shader resource.

	// Needs to be called at some point before CreateXXXTextureFromFile:
	ComScope com;
	if (!com)
		return;

	const size_t dot = filename.find_last_of(L'.');
	const size_t separator = filename.find_last_of(L"/\\");
	if (dot != wstring::npos && (separator == wstring::npos || dot > separator) &&
		!_wcsicmp(filename.c_str() + dot, L".dds")) {
		LogInfoW(L"Loading custom resource %s as DDS, bind_flags=0x%03x\n", filename.c_str(), bind_flags);
		const auto flags = override_color_space == CustomColorSpace::SRGB ? DirectX::DDS_LOADER_FORCE_SRGB :
			override_color_space == CustomColorSpace::LINEAR ? DirectX::DDS_LOADER_IGNORE_SRGB : DirectX::DDS_LOADER_DEFAULT;
		hr = DirectX::CreateDDSTextureFromFileEx(mOrigDevice1,
				filename.c_str(), 0,
				D3D11_USAGE_DEFAULT, bind_flags, 0, misc_flags,
				flags, &resource, NULL, NULL);
	} else {
		LogInfoW(L"Loading custom resource %s as WIC, bind_flags=0x%03x\n", filename.c_str(), bind_flags);
		hr = DirectX::CreateWICTextureFromFileEx(mOrigDevice1,
				filename.c_str(), 0,
				D3D11_USAGE_DEFAULT, bind_flags, 0, misc_flags,
				GetWICFlags(filename), &resource, NULL);
	}
	if (SUCCEEDED(hr)) {
		device = mOrigDevice1;
		is_null = false;
		// TODO:
		// format = ...
	} else
		LogOverlayW(LOG_WARNING, L"Failed to load custom texture resource %ls: 0x%x\n", filename.c_str(), hr);
}

void CustomResource::SubstantiateBuffer(ID3D11Device *mOrigDevice1, void **buf, DWORD size)
{
	D3D11_SUBRESOURCE_DATA data = {0}, *pInitialData = NULL;
	ID3D11Buffer *buffer;
	D3D11_BUFFER_DESC desc;
	HRESULT hr;

	if (!buf) {
		// If no file is passed in, we use the optional initial data to
		// initialise the buffer. We do this even if no initial data
		// has been specified, so that the buffer will be initialised
		// with zeroes for safety.
		buf = &initial_data;
		size = (DWORD)initial_data_size;
	}

	memset(&desc, 0, sizeof(desc));
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;

	// Allow the buffer size to be set from the file / initial data size,
	// but it can be overridden if specified explicitly. If it's a
	// structured buffer, we assume just a single structure by default, but
	// again this can be overridden. The reason for doing this here, and
	// not in OverrideBufferDesc, is that this only applies if we are
	// substantiating the resource from scratch, not when copying a resource.
	if (size) {
		desc.ByteWidth = size;
		if (override_type == CustomResourceType::STRUCTURED_BUFFER)
			desc.StructureByteStride = size;
	}

	OverrideBufferDesc(&desc);

	if (desc.ByteWidth > 0) {
		// Fill in size from the file/initial data, allowing for an
		// override to make it larger or smaller, which may involve
		// reallocating the buffer from the caller.
		if (desc.ByteWidth > size) {
			void *new_buf = realloc(*buf, desc.ByteWidth);
			if (!new_buf) {
				LogInfo("Out of memory enlarging buffer: [%S]\n", name.c_str());
				return;
			}
			memset((char*)new_buf + size, 0, desc.ByteWidth - size);
			*buf = new_buf;
			// Only the owned initial_data snapshot changes size; a file buffer
			// passed by LoadBufferFromFile is local to that call.
			if (buf == &initial_data)
				initial_data_size = desc.ByteWidth;
		}

		data.pSysMem = *buf;
		pInitialData = &data;
	}

	hr = mOrigDevice1->CreateBuffer(&desc, pInitialData, &buffer);
	if (SUCCEEDED(hr)) {
		LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
		LogDebugResourceDesc(&desc);
		resource = (ID3D11Resource*)buffer;
		device = mOrigDevice1;
		is_null = false;
		OverrideOutOfBandInfo(&format, &stride);
	} else {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
	}
}

void CustomResource::SubstantiateTexture1D(ID3D11Device *mOrigDevice1)
{
	ID3D11Texture1D *tex1d;
	D3D11_TEXTURE1D_DESC desc;
	HRESULT hr;

	memset(&desc, 0, sizeof(desc));
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;
	OverrideTexDesc(&desc);

	hr = mOrigDevice1->CreateTexture1D(&desc, NULL, &tex1d);
	if (SUCCEEDED(hr)) {
		LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
		LogDebugResourceDesc(&desc);
		resource = (ID3D11Resource*)tex1d;
		device = mOrigDevice1;
		is_null = false;
	} else {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
	}
}
void CustomResource::SubstantiateTexture2D(ID3D11Device *mOrigDevice1)
{
	ID3D11Texture2D *tex2d;
	D3D11_TEXTURE2D_DESC desc;
	HRESULT hr;

	memset(&desc, 0, sizeof(desc));
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;
	OverrideTexDesc(&desc);

	hr = mOrigDevice1->CreateTexture2D(&desc, NULL, &tex2d);
	if (SUCCEEDED(hr)) {
		LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
		LogDebugResourceDesc(&desc);
		resource = (ID3D11Resource*)tex2d;
		device = mOrigDevice1;
		is_null = false;
	} else {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
	}
}
void CustomResource::SubstantiateTexture3D(ID3D11Device *mOrigDevice1)
{
	ID3D11Texture3D *tex3d;
	D3D11_TEXTURE3D_DESC desc;
	HRESULT hr;

	memset(&desc, 0, sizeof(desc));
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;
	OverrideTexDesc(&desc);

	hr = mOrigDevice1->CreateTexture3D(&desc, NULL, &tex3d);
	if (SUCCEEDED(hr)) {
		LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
		LogDebugResourceDesc(&desc);
		resource = (ID3D11Resource*)tex3d;
		device = mOrigDevice1;
		is_null = false;
	} else {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
	}
}

void CustomResource::OverrideBufferDesc(D3D11_BUFFER_DESC *desc)
{
	switch (override_type) {
		case CustomResourceType::STRUCTURED_BUFFER:
			desc->MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			break;
		case CustomResourceType::RAW_BUFFER:
			desc->MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			break;
	}

	if (override_stride != -1)
		desc->StructureByteStride = override_stride;
	else if (override_format != (DXGI_FORMAT)-1 && override_format != DXGI_FORMAT_UNKNOWN)
		desc->StructureByteStride = dxgi_format_size(override_format);

	if (override_byte_width != -1)
		desc->ByteWidth = override_byte_width;
	else if (override_array != -1)
		desc->ByteWidth = desc->StructureByteStride * override_array;

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideTexDesc(D3D11_TEXTURE1D_DESC *desc)
{
	if (override_width != -1)
		desc->Width = override_width;
	if (override_mips != -1)
		desc->MipLevels = override_mips;
	if (override_array != -1)
		desc->ArraySize = override_array;
	if (override_format != (DXGI_FORMAT)-1)
		desc->Format = override_format;

	desc->Width = (UINT)(desc->Width * width_multiply);

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideTexDesc(D3D11_TEXTURE2D_DESC *desc)
{
	if (override_width != -1)
		desc->Width = override_width;
	if (override_height != -1)
		desc->Height = override_height;
	if (override_mips != -1)
		desc->MipLevels = override_mips;
	if (override_format != (DXGI_FORMAT)-1)
		desc->Format = override_format;
	if (override_array != -1)
		desc->ArraySize = override_array;
	if (override_msaa != -1)
		desc->SampleDesc.Count = override_msaa;
	if (override_msaa_quality != -1)
		desc->SampleDesc.Quality = override_msaa_quality;

	if (override_type == CustomResourceType::CUBE) {
		desc->MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;
		if (override_array != -1)
			desc->ArraySize = override_array * 6;
	}

	desc->Width = (UINT)(desc->Width * width_multiply);
	desc->Height = (UINT)(desc->Height * height_multiply);

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideTexDesc(D3D11_TEXTURE3D_DESC *desc)
{
	if (override_width != -1)
		desc->Width = override_width;
	if (override_height != -1)
		desc->Height = override_height;
	if (override_depth != -1)
		desc->Depth = override_depth;
	if (override_mips != -1)
		desc->MipLevels = override_mips;
	if (override_format != (DXGI_FORMAT)-1)
		desc->Format = override_format;

	desc->Width = (UINT)(desc->Width * width_multiply);
	desc->Height = (UINT)(desc->Height * height_multiply);

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideOutOfBandInfo(DXGI_FORMAT *format, UINT *stride)
{
	if (override_format != (DXGI_FORMAT)-1)
		*format = override_format;
	if (override_stride != -1)
		*stride = override_stride;
}

void CustomResource::ResetRuntimeState()
{
	InvalidateAliasMetadata();
	handle_info.reset();
	stride = offset = buf_size = source_stride = 0;
    buf_size_is_length = false;
	format = DXGI_FORMAT_UNKNOWN;
	if (resource) {
		resource->Release();
		resource = nullptr;
	}

	if (view) {
		view->Release();
		view = nullptr;
	}

	device = nullptr;

	is_null = false;
	substantiated = false;

	copies_this_frame = 0;
	frame_no = 0;
}

void CustomResource::CopyMetadataFrom(const CustomResource& src)
{
	if (this == &src)
		return;

    // Only declaration/config metadata is copied. Keep runtime buf_size and
    // its count/extent discriminator together, just like resource and offset.
	max_copies_per_frame = src.max_copies_per_frame;
    match_format = src.match_format;
    match_dhash = src.match_dhash;
    match_confidence = src.match_confidence;
    match_dhash_set = src.match_dhash_set;
    match_format_valid = src.match_format_valid;

	filename = src.filename;

	override_type = src.override_type;
	override_format = src.override_format;
	override_color_space = src.override_color_space;
	override_byte_width = src.override_byte_width;
	override_stride = src.override_stride;
	override_array = src.override_array;

	override_width = src.override_width;
	override_height = src.override_height;
	override_depth = src.override_depth;
	override_mips = src.override_mips;
	override_msaa = src.override_msaa;
	override_msaa_quality = src.override_msaa_quality;

	width_multiply = src.width_multiply;
	height_multiply = src.height_multiply;

	override_bind_flags = src.override_bind_flags;
	override_misc_flags = src.override_misc_flags;

	bind_flags = src.bind_flags;
	misc_flags = src.misc_flags;

	// Take an independent snapshot: every CustomResource owns its initial_data
	// and releases it unconditionally. Do not alias src's buffer because both
	// objects may outlive each other and may realloc their own copy.
	const bool reusable =
		initial_data && src.initial_data &&
		initial_data != src.initial_data &&
		initial_data_size == src.initial_data_size &&
		(!initial_data_size ||
		 !memcmp(initial_data, src.initial_data, initial_data_size));

	if (!reusable) {
		void* copy = nullptr;
		if (src.initial_data && src.initial_data_size) {
			copy = malloc(src.initial_data_size);
			if (copy)
				memcpy(copy, src.initial_data, src.initial_data_size);
			else
				LogOverlayW(LOG_WARNING,
					L"Out of memory copying initial data for [%ls]\n", name.c_str());
		}
		// Never free a pointer that is still the source's buffer. This is only
		// possible for objects created by the previous shallow-copy code, but
		// keeping the guard makes the transition safe as well.
		if (initial_data && initial_data != src.initial_data)
			free(initial_data);
		initial_data = copy;
		initial_data_size = copy ? src.initial_data_size : 0;
	}
}

// Returns 1 for definite dsv formats
// Returns 2 for typeless variants of dsv formats (have a stencil buffer)
// Returns -1 for possible typecast depth formats, but with no stencil buffer they may not be
static int is_dsv_format(DXGI_FORMAT fmt)
{
	switch(fmt)
	{
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_D16_UNORM:
			return 1;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return 2;
		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_R16_UNORM:
			return -1;
		default:
			return 0;
	}
}

// Transfer a resource from one device to another. First came across this
// possibility in DOAXVV where showing the news creates a new temporary device
// & context, and due to another bug [Constants] would be re-run, which allowed
// certain mods to copy one resource to another crashing the game. For that
// game we want to disallow re-running [Constants], but the possibility of
// running into more of these issues remains, particularly given that many
// games tend to create & destroy devices on startup where we would actually
// prefer the final device to own resources (in contrast to DOAXVV where we
// want the first device to remain the owner). This attempts to transfer
// resources between devices on demand so that whichever device is currently in
// use will own the resources, however this is very slow and if it ever crops
// up in a fast path we'd need to look for ways to avoid this.
//
// This does not handle all edge cases (depth buffers, dynamic destinations and
// MSAA are not supported by UpdateSubresource), and knowing DirectX there will
// probably be more undocumented surprise combinations that don't work either.
//
// TODO: Refactor this - the four cases are very similar with some differences
//
static ID3D11Resource * inter_device_resource_transfer(ID3D11Device *dst_dev, ID3D11DeviceContext *dst_ctx, ID3D11Resource *src_res, wstring *name)
{
	ID3D11Device *src_dev = NULL;
	ID3D11DeviceContext *src_ctx = NULL;
	ID3D11Resource *stg_res = NULL;
	ID3D11Resource *dtg_res = NULL;
	ID3D11Resource *dst_res = NULL;
	D3D11_RESOURCE_DIMENSION dimension;
	D3D11_MAPPED_SUBRESOURCE src_map;
	UINT item, level, index;
	const char *reason = "";

	Profiling::inter_device_copies++;

	// Not really anything sensible we can do with the resource creation
	// mode in the general case here as yet - if we copy via the CPU we
	// will lose the 2nd perspective, but we have no way to even know if
	// one even exists. Tbh we might be
	// better off just trying to avoid getting down this code path - maybe
	// just discarding resources for re-substantiation and re-running
	// Contants will be sufficient in most cases
	LockResourceCreationMode();

	src_res->GetDevice(&src_dev);
	reason = "Source device unavailable\n";
	if (!src_dev)
		goto err;

	src_dev->GetImmediateContext(&src_ctx);
	reason = "Source context unavailable\n";
	if (!src_ctx)
		goto err;

	src_res->GetType(&dimension);
	switch (dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
		{
			ID3D11Buffer *buf = (ID3D11Buffer*)src_res;
			D3D11_BUFFER_DESC buf_desc;
			buf->GetDesc(&buf_desc);

			reason = "Dynamic Buffers unsupported\n";
			if (buf_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (buf_desc.Usage == D3D11_USAGE_IMMUTABLE)
				buf_desc.Usage = D3D11_USAGE_DEFAULT;

			dst_dev->CreateBuffer(&buf_desc, NULL, (ID3D11Buffer**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Buffer\n";
				LogResourceDesc(&buf_desc);
				goto err;
			}

			buf_desc.Usage = D3D11_USAGE_STAGING;
			buf_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			buf_desc.BindFlags = 0;
			src_dev->CreateBuffer(&buf_desc, NULL, (ID3D11Buffer**)&stg_res);
			if (!stg_res) {
				reason = "Error creating source staging Buffer\n";
				LogResourceDesc(&buf_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			// Buffers only have a single subresource:
			index = 0;
			reason = "Error mapping source staging Buffer\n";
			if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
				goto err;
			dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
			src_ctx->Unmap(stg_res, index);
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
		{
			ID3D11Texture1D *tex1d = (ID3D11Texture1D*)src_res;
			D3D11_TEXTURE1D_DESC tex1d_desc;
			tex1d->GetDesc(&tex1d_desc);

			reason = "Dynamic Texture1Ds unsupported\n";
			if (tex1d_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (tex1d_desc.Usage == D3D11_USAGE_IMMUTABLE)
				tex1d_desc.Usage = D3D11_USAGE_DEFAULT;

			// It's not clear to me from the UpdateSubresource documentation if the
			// reason depth/stencil buffers aren't supported is down to the bind flags,
			// or the format... For now, erring on the side of throwing an error either
			// way, but trying to continue if it is just the format
			if ((tex1d_desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
				reason = "depth/stencil buffers unsupported";
				goto err;
			}
			if (is_dsv_format(tex1d_desc.Format) > 0) {
				LogOverlayW(LOG_NOTICE, L"Inter-device transfer of [%ls] with depth/stencil format %S may or may not work. Please report success/failure.\n",
						name->c_str(), TexFormatStr(tex1d_desc.Format));
			}

			dst_dev->CreateTexture1D(&tex1d_desc, NULL, (ID3D11Texture1D**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Texture1D\n";
				LogResourceDesc(&tex1d_desc);
				goto err;
			}

			tex1d_desc.Usage = D3D11_USAGE_STAGING;
			tex1d_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			tex1d_desc.BindFlags = 0;
			tex1d_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
			src_dev->CreateTexture1D(&tex1d_desc, NULL, (ID3D11Texture1D**)&stg_res);
			if (!stg_res) {
				reason = "Error creating staging Texture1D\n";
				LogResourceDesc(&tex1d_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			for (item = 0; item < tex1d_desc.ArraySize; item++) {
				for (level = 0; level < tex1d_desc.MipLevels; level++) {
					index = D3D11CalcSubresource(level, item, std::max(tex1d_desc.MipLevels, 1u));
					reason = "Error mapping source staging Texture1D\n";
					if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
						goto err;
					dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
					src_ctx->Unmap(stg_res, index);
				}
			}
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
		{
			ID3D11Texture2D *tex2d = (ID3D11Texture2D*)src_res;
			D3D11_TEXTURE2D_DESC tex2d_desc;
			tex2d->GetDesc(&tex2d_desc);

			reason = "Dynamic Texture2Ds unsupported\n";
			if (tex2d_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (tex2d_desc.Usage == D3D11_USAGE_IMMUTABLE)
				tex2d_desc.Usage = D3D11_USAGE_DEFAULT;

			if (tex2d_desc.SampleDesc.Count > 1) {
				// Not sure how to handle this one - I'd be surprised if it works for map/unmap
				// and while we can resolve MSAA (for supported formats) on the source device,
				// what do we do to restore the lost samples on the destination?
				reason = "MSAA resources unsupported";
				goto err;
			}

			// It's not clear to me from the UpdateSubresource documentation if the
			// reason depth/stencil buffers aren't supported is down to the bind flags,
			// or the format... For now, erring on the side of throwing an error either
			// way, but trying to continue if it is just the format
			if ((tex2d_desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
				reason = "depth/stencil buffers unsupported";
				goto err;
			}
			if (is_dsv_format(tex2d_desc.Format) > 0) {
				LogOverlayW(LOG_NOTICE, L"Inter-device transfer of [%ls] with depth/stencil format %S may or may not work. Please report success/failure.\n",
						name->c_str(), TexFormatStr(tex2d_desc.Format));
			}

			dst_dev->CreateTexture2D(&tex2d_desc, NULL, (ID3D11Texture2D**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Texture2D\n";
				LogResourceDesc(&tex2d_desc);
				goto err;
			}

			tex2d_desc.Usage = D3D11_USAGE_STAGING;
			tex2d_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			tex2d_desc.BindFlags = 0;
			tex2d_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
			src_dev->CreateTexture2D(&tex2d_desc, NULL, (ID3D11Texture2D**)&stg_res);
			if (!stg_res) {
				reason = "Error creating staging Texture2D\n";
				LogResourceDesc(&tex2d_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			for (item = 0; item < tex2d_desc.ArraySize; item++) {
				for (level = 0; level < tex2d_desc.MipLevels; level++) {
					index = D3D11CalcSubresource(level, item, std::max(tex2d_desc.MipLevels, 1u));
					reason = "Error mapping source staging Texture2D\n";
					if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
						goto err;
					dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
					src_ctx->Unmap(stg_res, index);
				}
			}
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
		{
			ID3D11Texture3D *tex3d = (ID3D11Texture3D*)src_res;
			D3D11_TEXTURE3D_DESC tex3d_desc;
			tex3d->GetDesc(&tex3d_desc);

			reason = "Dynamic Texture3Ds unsupported\n";
			if (tex3d_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (tex3d_desc.Usage == D3D11_USAGE_IMMUTABLE)
				tex3d_desc.Usage = D3D11_USAGE_DEFAULT;

			dst_dev->CreateTexture3D(&tex3d_desc, NULL, (ID3D11Texture3D**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Texture3D\n";
				LogResourceDesc(&tex3d_desc);
				goto err;
			}

			tex3d_desc.Usage = D3D11_USAGE_STAGING;
			tex3d_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			tex3d_desc.BindFlags = 0;
			tex3d_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
			src_dev->CreateTexture3D(&tex3d_desc, NULL, (ID3D11Texture3D**)&stg_res);
			if (!stg_res) {
				reason = "Error creating staging Texture3D\n";
				LogResourceDesc(&tex3d_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			for (level = 0; level < tex3d_desc.MipLevels; level++) {
				// 3D Textures cannot be arrays, so only mip-map level counts for subresource index:
				index = level;
				reason = "Error mapping source staging Texture3D\n";
				if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
					goto err;
				dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
				src_ctx->Unmap(stg_res, index);
			}
			break;
		}
		default:
			reason = "Unknown dimension\n";
			goto err;
	}

out:
	if (stg_res)
		stg_res->Release();
	if (src_ctx)
		src_ctx->Release();
	if (src_dev)
		src_dev->Release();
	UnlockResourceCreationMode();
	return dst_res;

err:
	LogOverlay(LOG_DIRE, "Inter-device transfer of [%S] failed: %s\n", name->c_str(), reason);
	if (dst_res)
		dst_res->Release();
	dst_res = NULL;
	goto out;
}

void CustomResource::expire(ID3D11Device *mOrigDevice1, ID3D11DeviceContext *mOrigContext1)
{
	ID3D11Resource *new_resource = NULL;

	if (!resource || is_null)
		return;

	// Check for device mismatches and handle via expiring cached
	// resources, flagging for re-substantiation and/or performing
	// inter-device transfers if necessary. We cache the device rather than
	// querying it from the resource via GetDevice(), because if ReShade is
	// in use GetDevice() will return the real device, but we will compare
	// it with the ReShade device and think there has been a device swap
	// when there has not been.
	if (device == mOrigDevice1)
		return;

	// Attempt to transfer resource to new device by staging to the CPU and
	// back. Rather slow, but ensures the contents are up to date.
	// TODO: Search other custom resources for references to this resource
	//       and update those. Not urgent as yet, but will be important if
	//       we allow the === and !== operators to check if one custom
	//       resource matches another.
	// TODO: Track if resource is dirty (used as render/depth target/UAV,
	//       ever assigned or copied to) and re-substantiate if clean.
	// TODO: Use sharable resources to skip copy back to CPU (limited to 2D
	//       non-mip-mapped resources)
	// TODO: Option to skip inter-device copies instead of transfer
	// TODO: Option to discard individual resources instead of transfer
	// TODO: Option to discard all custom resources and re-run [Constants]
	//       on new device (for convoluted startup sequences)
	LogInfo("Device mismatch, transferring [%S] to new device\n", name.c_str());
	new_resource = inter_device_resource_transfer(
			mOrigDevice1, mOrigContext1, resource, &name);

	const UINT previous_stride = stride;
	const UINT previous_offset = offset;
	const UINT previous_size = buf_size;
    const bool previous_size_is_length = buf_size_is_length;
	const UINT previous_source_stride = source_stride;
	const DXGI_FORMAT previous_format = format;
	// Old resource is no longer usable, regardless of transfer result.
	ResetRuntimeState();

	if (new_resource) {
		// Inter-device copy succeeded, switch to the new resource:
		resource = new_resource;
		stride = previous_stride;
		offset = previous_offset;
		buf_size = previous_size;
        buf_size_is_length = previous_size_is_length;
		source_stride = previous_source_stride;
		format = previous_format;
		device = mOrigDevice1;
		substantiated = true;
	}
	else {
		// Inter-device copy failed / skipped. Flag resource for
		// re-substantiation (if possible for this resource):
		is_null = true;
	}
}

#pragma endregion CustomResource


#pragma region CustomResourcePool

#pragma region CustomResourcePoolAPI

void CustomResourcePool::Initialize(size_t pool_size)
{
	if (source_pool)
		return source_pool->Initialize(pool_size);

	this->pool_size = pool_size;

	// Extend elements cache for larger pool size.
	// Never shrink the cache to avoid reallocations at runtime.
	if (elements.size() < pool_size)
		elements.resize(pool_size);

	// LastFrame tracks writes even when expiration itself is disabled.
	index_table.resize(pool_size);

	if (index_type & PoolIndexType::INDEX_TABLE_MASK)
	{
		if (!index_map)
			index_map = std::make_unique<FlatHashMap<uint32_t, size_t>>(pool_size * 2);
		last_replacement_index = pool_size ? pool_size - 1 : 0;
	}

	if (!lazy_initialization)
	{
		for (size_t i = 0; i < pool_size; ++i) {
			InitializeVariable(i);
			InitializeResource(i);
		}
	}
}

bool CustomResourcePool::PropagateFlags(D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags)
{
	if (source_pool)
		return source_pool->PropagateFlags(bind_flags, misc_flags);
	if (!CanAddResourceFlags(resource_template, bind_flags)) {
		resource_template->AddFlags(bind_flags, misc_flags, false); // Log the rejected combination without mutation.
		return false;
	}
	for (const auto& element : elements)
		if (element.resource && !CanAddResourceFlags(element.resource, bind_flags)) {
			element.resource->AddFlags(bind_flags, misc_flags, false);
			return false;
		}
	resource_template->AddFlags(bind_flags, misc_flags, false);
	for (const auto& element : elements)
		if (element.resource)
			element.resource->AddFlags(bind_flags, misc_flags, false);
	return true;
}

size_t CustomResourcePool::GetElementIndex(float id, bool use_ring_index, bool is_assignment)
{
	if (!pool_size)
		return SIZE_MAX;
	ExpireElements();

	size_t pool_index;

	// Treat pool index as RING to directly get underlying custom resource.
	PoolIndexType pool_index_type = use_ring_index ? PoolIndexType::RING : index_type;

	switch (pool_index_type) {
	case PoolIndexType::RING:
	case PoolIndexType::STATIC:
	{
		// Allows to continuously loop through a pool
		// For pool [ResourceA, ResourceB, ResourceC]
		//   ResourcePoolFoo[-1] returns ResourceC pool_index (2)
		//   ResourcePoolFoo[3] returns ResourceA pool_index (0)
		const auto slot = migoto::RingPoolSlot(id, pool_size);
		if (!slot)
			return SIZE_MAX;
		pool_index = *slot;

		PostponeExpiration(index_table[pool_index], is_assignment);

		return pool_index;
	}
	case PoolIndexType::FIFO:
	{
		// UID-based rolling FIFO indexing:
		//
		// - New UIDs are assigned the next pool slot.
		// - Existing UIDs keep their assigned slot.
		// - When the pool is full, the oldest slot assignment is overwritten.
		//
		// For pool_size of 2 [ResourcePoolFoo_0, ResourcePoolFoo_1]:
		//   ResourcePoolFoo[11] -> ResourcePoolFoo_0 (pool_index 0)
		//   ResourcePoolFoo[22] -> ResourcePoolFoo_1 (pool_index 1)
		//	 ResourcePoolFoo[33] -> ResourcePoolFoo_0 (pool_index 0, evicts UID 11)
		//   ResourcePoolFoo[22] -> ResourcePoolFoo_1 (pool_index 1, existing assignment)
		//   ResourcePoolFoo[44] -> ResourcePoolFoo_1 (pool_index 1, evicts UID 22)
		const auto selected = migoto::SelectFifoPoolSlot(id, pool_size, last_replacement_index,
			is_assignment || allocate_slot_on_missing, [&](uint32_t key, size_t &index) { return index_map->find(key, index); });
		if (!selected)
			return SIZE_MAX;
		if (selected->claimed)
			AssignSlot(selected->index, selected->key, is_assignment);
		else
			PostponeExpiration(index_table[selected->index], is_assignment);
		return selected->index;
	}
	case PoolIndexType::SPATIAL:
	{
		// Spatial cache indexing:
		//
		// - Exact spatial cell lookup for stable objects.
		// - Nearby-cell reuse for objects that moved within spatial_radius.
		// - FIFO replacement when the cache has no suitable existing slot.
		//
		// The input ID is a spatial hash (uint32_t) bitcast to float.
		// The hash encodes quantized XYZ cell coordinates and preserves spatial locality.
		// Objects mapped to the same spatial cell share the same pool slot.
		uint32_t spatial_hash = BitCastToUint(id);

		if (index_map->find(spatial_hash, pool_index))
		{
			// Fast path: exact spatial cell match.
			// The object remains associated with its existing pool slot.

			PostponeExpiration(index_table[pool_index], is_assignment);
		}
		else
		{
			// Slow path: no exact cell match.
			//
			// Search existing slots for the nearest spatial cell within the allowed radius.
			// This preserves resources for objects that moved only slightly between frames.
			//
			// Chebyshev distance is used because spatial cells form a square/cubic grid.
			// It treats all cells inside a radius-N axis-aligned cube as equally close:
			//
			//   distance = max(abs(a.x - b.x), abs(a.y - b.y), ...)
			//
			// Unlike Euclidean distance, diagonal movement does not cost more than
			// axis-aligned movement, which matches grid-cell adjacency.
			uint32_t closest_distance = UINT32_MAX;

			size_t nearest_slot = SIZE_MAX;
			size_t empty_slot = SIZE_MAX;

			GridPos query_cell = UnpackCellCoords(spatial_hash);

			for (size_t i = 0; i < index_table.size(); ++i)
			{
				PoolSlot& pool_slot = index_table[i];

				if (!pool_slot.occupied)
				{
					// UINT32_MAX indicates an unused slot.
					// Remember the first available slot for later use.
					if (empty_slot == SIZE_MAX)
						empty_slot = i;
					continue;
				}

				GridPos slot_cell = UnpackCellCoords(pool_slot.key);

				uint32_t d = SpatialDistanceChebyshev(query_cell, slot_cell);

				if (d < closest_distance)
				{
					closest_distance = d;
					nearest_slot = i;

					// Defensive early-out. Exact matches are normally handled by index_map.
					if (d == 0)
						break;
				}
			}

			if (closest_distance <= GetSpatialReuseRadius(spatial_radius, G->gFrameTime) && nearest_slot != SIZE_MAX)
			{
				// Reuse the slot belonging to the closest nearby spatial cell.
				// This keeps resources stable when objects move within the radius.
				pool_index = nearest_slot;
			}
			else if (!is_assignment && !allocate_slot_on_missing)
			{
				return SIZE_MAX;
			}
			else if (empty_slot != SIZE_MAX)
			{
				// No nearby match found. Allocate an unused pool slot.
				pool_index = empty_slot;
			}
			else
			{
				// Pool is full and no nearby slot is suitable.
				// Evict the oldest slot using FIFO replacement order.
				pool_index = (last_replacement_index + 1) % pool_size;
				last_replacement_index = pool_index;
			}

			// Associate the selected slot with the new spatial cell.
			AssignSlot(pool_index, spatial_hash, is_assignment);
		}

		return pool_index;
	}

	default:
		assert(false);
		return SIZE_MAX;
	}
}

bool CustomResourcePool::UsesMissingTemplate(float id, bool use_ring_index) const
{
	const CustomResourcePool* pool = ResolvePool();
	if (use_ring_index || !pool->pool_size || pool->allocate_slot_on_missing || !pool->index_map)
		return false;
	if (pool->index_type != PoolIndexType::FIFO && pool->index_type != PoolIndexType::SPATIAL)
		return false;
	const uint32_t key = BitCastToUint(id);
	size_t index;
	if (pool->index_map->find(key, index))
		return false;
	if (pool->index_type == PoolIndexType::SPATIAL) {
		const GridPos query = UnpackCellCoords(key);
		for (const PoolSlot& slot : pool->index_table) {
			if (slot.occupied && SpatialDistanceChebyshev(query, UnpackCellCoords(slot.key)) <= GetSpatialReuseRadius(pool->spatial_radius, G->gFrameTime))
				return false;
		}
	}
	return true;
}

CustomResource* CustomResourcePool::GetResource(float id, bool template_lookup, bool use_ring_index, bool is_assignment)
{
	if (source_pool)
		return source_pool->GetResource(id, template_lookup, use_ring_index, is_assignment);
	if (!resource_template)
		return nullptr;

	// During static evaluation (parsing time) we cannot evaluate dynamic indexes
	// So parsing-time config has to be applied to the entire pool
	if (template_lookup)
		return resource_template;

	size_t pool_index = GetElementIndex(id, use_ring_index, is_assignment);
	if (pool_index == SIZE_MAX)
		return !is_assignment && UsesMissingTemplate(id, use_ring_index) ? resource_template : nullptr;

	PoolElement& element = elements[pool_index];

	if (is_assignment)
		SwitchElementType(element, element_type_switch_reset ? PoolElement::Type::Resource : PoolElement::Type::Mixed);

	if (!element.resource && lazy_initialization)
		InitializeResource(pool_index);

	return element.resource;
}

CommandListVariable* CustomResourcePool::GetVariable(float id, bool template_lookup, bool use_ring_index, bool is_assignment)
{
	if (source_pool)
		return source_pool->GetVariable(id, template_lookup, use_ring_index, is_assignment);
	if (!variable_template)
		return nullptr;

	// During static evaluation (parsing time) we cannot evaluate dynamic indexes
	// So parsing-time config has to be applied to the entire pool
	if (template_lookup)
		return variable_template.get();

	size_t pool_index = GetElementIndex(id, use_ring_index, is_assignment);
	if (pool_index == SIZE_MAX)
		return !is_assignment && UsesMissingTemplate(id, use_ring_index) ? variable_template.get() : nullptr;

	PoolElement& element = elements[pool_index];

	if (is_assignment)
		SwitchElementType(element, element_type_switch_reset ? PoolElement::Type::Variable : PoolElement::Type::Mixed);

	if (!element.variable && lazy_initialization)
		InitializeVariable(pool_index);

	return element.variable;
}

size_t CustomResourcePool::GetPoolSize() const
{
	return ResolvePool()->pool_size;
}

bool CustomResourcePool::GetLastUpdateFrame(float id, bool use_ring_index, unsigned* frame)
{
	CustomResourcePool* pool = this;
	while (pool->source_pool)
		pool = pool->source_pool;
	if (pool != this)
		return pool->GetLastUpdateFrame(id, use_ring_index, frame);
	if (!pool_size || index_table.empty())
		return false;
	ExpireElements();

	size_t index = SIZE_MAX;
	const PoolIndexType mode = use_ring_index ? PoolIndexType::RING : index_type;
	if (mode == PoolIndexType::RING || mode == PoolIndexType::STATIC) {
		const auto slot = migoto::RingPoolSlot(id, pool_size);
		if (!slot)
			return false;
		index = *slot;
	} else {
		if (!index_map)
			return false;
		const uint32_t key = BitCastToUint(id);
		if (!index_map->find(key, index)) {
			if (mode != PoolIndexType::SPATIAL)
				return false;
			const GridPos query = UnpackCellCoords(key);
			uint32_t nearest_distance = UINT32_MAX;
			for (size_t i = 0; i < index_table.size(); ++i) {
				if (!index_table[i].occupied)
					continue;
				const uint32_t distance = SpatialDistanceChebyshev(query, UnpackCellCoords(index_table[i].key));
				if (distance < nearest_distance) {
					nearest_distance = distance;
					index = i;
				}
			}
			if (nearest_distance > GetSpatialReuseRadius(spatial_radius, G->gFrameTime))
				return false;
		}
	}
	// Lookup is deliberately separate from GetElementIndex: a read of a missing
	// key must not allocate/evict/reassociate a slot or fabricate a write frame.
	if (index == SIZE_MAX || index >= pool_size || index >= index_table.size() || !index_table[index].updated)
		return false;
	PostponeExpiration(index_table[index], false);
	if (frame)
		*frame = index_table[index].last_update_frame;
	return true;
}

bool CustomResourcePool::SetSourcePool(CustomResourcePool* src)
{
	if (src == source_pool)
		return true;
	CustomResourcePool* root = src;
	while (root && root->source_pool)
		root = root->source_pool;
	if (root == this) {
		LogOverlayW(LOG_WARNING, L"Pool proxy cycle rejected: %ls\n", name.c_str());
		return false;
	}
	// Match upstream: capture an already-proxied source's resolved root at
	// assignment time. Resolve iteratively without growing the call stack.
	source_pool = root;
	return true;
}

const CustomResourcePool* CustomResourcePool::ResolvePool() const
{
	const CustomResourcePool* pool = this;
	while (pool->source_pool)
		pool = pool->source_pool;
	return pool;
}

void CustomResourcePool::CopyMetadataFrom(const CustomResourcePool& src)
{
	const CustomResourcePool& metadata = *src.ResolvePool();
	if (&metadata == this)
		return;
	// Disable pool proxy mode.
	SetSourcePool(nullptr);

	// Reset index metadata, keep resources in slots untouched.
	ResetPool(false);

	pool_size = metadata.pool_size;
	index_type = metadata.index_type;
	lazy_initialization = metadata.lazy_initialization;
	element_type_switch_reset = metadata.element_type_switch_reset;

	// Import pool resource template settings.
	if (resource_template && metadata.resource_template)
		resource_template->CopyMetadataFrom(*metadata.resource_template);

	// Copy variable template.
	if (variable_template && metadata.variable_template)
		variable_template->CopyStateFrom(*metadata.variable_template);

	spatial_radius = metadata.spatial_radius;

	keep_alive_frames = metadata.keep_alive_frames;
	reset_expired_elements = metadata.reset_expired_elements;
	read_refreshes_expiration = metadata.read_refreshes_expiration;
	allocate_slot_on_missing = metadata.allocate_slot_on_missing;

	// Initialize index state and resize resources vector.
	Initialize(metadata.pool_size);
}

void CustomResourcePool::ResetElements(PoolElement::ResetType reset_type)
{
	if (source_pool)
		return source_pool->ResetElements(reset_type);

	for (size_t i = 0; i < pool_size; ++i)
		ResetElement(i, reset_type);
}

void CustomResourcePool::ResetPool(bool reset_elements)
{
	expiration_checked = false;
	// Disable pool proxy mode.
	if (source_pool) {
		source_pool = nullptr;
		return;
	}

	// Clear slot metadata.
	for (PoolSlot& slot : index_table)
	{
		slot.key = UINT32_MAX;
		slot.last_update_frame = UINT32_MAX;
		slot.occupied = false;
		slot.updated = false;
	}

	// Reset index state.
	if (index_type & PoolIndexType::INDEX_TABLE_MASK) {
		last_replacement_index = elements.empty() ? 0 : pool_size - 1;
		index_map->clear();
	}

	// Reset elements to default state.
	if (reset_elements)
		ResetElements();
}

#pragma endregion CustomResourcePoolAPI

#pragma region CustomResourcePoolImpl

void CustomResourcePool::InitializeResource(size_t pool_index)
{
	PoolElement& element = elements[pool_index];

	if (!element.resource) {
		wstring resource_id = wstring(name) + L"_" + std::to_wstring(pool_index);

		element.resource = &customResources[resource_id];

		element.resource->name = resource_id;
		element.resource->pool = this;
		element.resource->pool_index = pool_index;
	}

	element.resource->CopyMetadataFrom(*resource_template);
}

void CustomResourcePool::InitializeVariable(size_t pool_index)
{
	PoolElement& element = elements[pool_index];

	if (!element.variable) {
		wstring variable_id = L"$" + name + L"[" + std::to_wstring(pool_index) + L"]";
		element.variable = RegisterGlobalVariable(variable_id, &variable_template->fval, variable_template->flags);
	}
	else {
		element.variable->fval = variable_template->fval;
		element.variable->flags = variable_template->flags;
	}
}

void CustomResourcePool::AssignSlot(size_t slot, uint32_t key, bool is_assignment)
{
	PoolSlot& pool_slot = index_table[slot];

	if (index_type & PoolIndexType::INDEX_TABLE_MASK)
	{
		// Remove previous mapping if slot occupied
		if (pool_slot.occupied)
			index_map->erase(pool_slot.key);

		// Update lookup table for keyed indexing modes
		index_map->insert(key, slot);

		// Install new mapping.
		pool_slot.key = key;
		pool_slot.occupied = true;
	}

	PostponeExpiration(pool_slot, is_assignment);
}

void CustomResourcePool::SwitchElementType(PoolElement& element, PoolElement::Type new_type)
{
	if (element.type == new_type)
		return;
	if (new_type == PoolElement::Type::Mixed) {
		element.type = new_type;
		return;
	}

	switch (element.type)
	{
	case PoolElement::Type::Resource:
		ResetResource(element.resource);
		break;

	case PoolElement::Type::Variable:
		ResetVariable(element.variable);
		break;
	}

	element.type = new_type;
}

void CustomResourcePool::ResetResource(CustomResource* custom_resource)
{
	if (!custom_resource)
		return;

	custom_resource->stride = 0;
	custom_resource->offset = 0;
	custom_resource->format = DXGI_FORMAT_UNKNOWN;
	custom_resource->buf_size = 0;
    custom_resource->buf_size_is_length = false;
	custom_resource->source_stride = 0;
	custom_resource->handle_info.reset();
	custom_resource->is_null = true;
}

void CustomResourcePool::ResetVariable(CommandListVariable* variable)
{
	if (!variable || (variable->flags & VariableFlags::LOCKED))
		return;

	if ((variable->flags & VariableFlags::PERSIST) && variable->fval != variable_template->fval)
		G->user_config_dirty |= 1;
	variable->fval = variable_template->fval;
}

void CustomResourcePool::ResetElement(size_t pool_index, PoolElement::ResetType reset_type)
{
	PoolElement& element = elements[pool_index];
	switch (element.type)
	{
	case PoolElement::Type::Resource:
		if (reset_type == PoolElement::ResetType::All || reset_type == PoolElement::ResetType::Resource)
		{
			ResetResource(element.resource);
			element.type = PoolElement::Type::None;
		}
		return;

	case PoolElement::Type::Variable:
		if (reset_type == PoolElement::ResetType::All || reset_type == PoolElement::ResetType::Variable)
		{
			ResetVariable(element.variable);
			element.type = PoolElement::Type::None;
		}
		return;

	case PoolElement::Type::Mixed:
		// For Mixed type we do not reset element type.
		// As of now, it's only used for SwitchElementType, which is effectively disabled for Mixed type pools.
		switch (reset_type) {
		case PoolElement::ResetType::All:
			ResetResource(element.resource);
			ResetVariable(element.variable);
			return;

		case PoolElement::ResetType::Resource:
			ResetResource(element.resource);
			return;

		case PoolElement::ResetType::Variable:
			ResetVariable(element.variable);
			return;
		}
		return;

	case PoolElement::Type::None:
		return;
	}
}

void CustomResourcePool::PostponeExpiration(PoolSlot& pool_slot, bool is_assignment)
{
	if (!is_assignment && !read_refreshes_expiration)
		return;

	pool_slot.last_update_frame = G->frame_no;
	pool_slot.updated = true;
}

void CustomResourcePool::ExpireElements()
{
	if (keep_alive_frames == UINT32_MAX)
		return;

	if (expiration_checked && last_expiration_run == G->frame_no)
		return;

	last_expiration_run = G->frame_no;
	expiration_checked = true;

	for (size_t i = 0; i < index_table.size(); ++i)
	{
		PoolSlot& pool_slot = index_table[i];

		if (!pool_slot.updated)
			continue;

		if (G->frame_no - pool_slot.last_update_frame > keep_alive_frames)
		{
			pool_slot.last_update_frame = UINT32_MAX;
			pool_slot.updated = false;

			if (index_type & PoolIndexType::INDEX_TABLE_MASK)
			{
				index_map->erase(pool_slot.key);
				pool_slot.key = UINT32_MAX;
				pool_slot.occupied = false;
			}

			if (reset_expired_elements)
				ResetElement(i);
		}
	}
}

#pragma endregion CustomResourcePoolImpl

#pragma endregion CustomResourcePool


#pragma region ParseResourceCopyTarget

IniParserResult ResourceCopyTarget::ParseTargetPrefix(const wchar_t*& target, size_t& length)
{
	switch (target[0]) {
	case L'$':
		if ((target[length - 1] == L']') && !wcsncmp(target, L"$pool", 5)) {
			evaluation_mode = ResourceCopyTargetEvaluationMode::VARIABLE;
			target++;
			length--;
			return IniParserResult::TOKEN_FOUND;
		}
	case L'@':
		evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY;
		target++;
		length--;
		return IniParserResult::TOKEN_FOUND;
	case L'#':
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_INDEX;
		target++;
		length--;
		return IniParserResult::TOKEN_FOUND;
	}
	return IniParserResult::TOKEN_NOT_FOUND;
}

float MemberArg::GetValue(CommandListState* state)
{
	if (expression)
		return expression->evaluate(state);

	return 0.0f;
}

const std::wstring& MemberArg::GetString() const
{
	return constant_string;
}



template<typename Mode>
bool SyntaxTarget::ParseMemberArguments(
	const MemberInfo<Mode>& member, const wchar_t* args_start, const wchar_t* args_end, const wstring* ini_namespace, CommandListScope* scope
)
{
	size_t num_args = member.num_args();

	// No "(...)" present.
	if (!args_start)
		return num_args == 0;

	wstring argument_text(args_start, args_end - args_start);

	CommandArgumentReader args(member.keyword, argument_text, L"", ini_namespace, scope);

	for (size_t i = 0; i < num_args; i++)
	{
		switch (member.args[i])
		{
		case MemberArg::Type::String:
		{
			wstring value;

			if (!args.GetToken(&value, CommandArgumentReader::PeekMode::Argument))
				return args.Fail();

			member_args[i].constant_string = value;
			member_args[i].type = MemberArg::Type::String;
			break;
		}

		case MemberArg::Type::Hash:
        {
            uint64_t hash = 0;
            if (!args.GetHash(&hash)) return args.Fail();
            member_args[i].constant_hash = hash;
            member_args[i].type = MemberArg::Type::Hash;
            break;
        }
        case MemberArg::Type::ResourceOrFilter: {
            std::wstring token;
            if (args.PeekToken(&token)) {
                auto filter = FindResourceFilter(std::move(token), ini_namespace);
                if (filter) {
                    args.ConsumeToken();
                    member_args[i].filter = std::move(filter);
                    member_args[i].type = MemberArg::Type::ResourceOrFilter;
                    break;
                }
            }
            [[fallthrough]];
        }
        case MemberArg::Type::Resource:
        {
            auto resource = std::make_shared<ResourceCopyTarget>();
            if (!args.GetTarget(resource.get(), true, CommandArgumentReader::PeekMode::Token, false, false))
                return args.Fail();
            member_args[i].resource = std::move(resource);
            member_args[i].type = MemberArg::Type::Resource;
            break;
        }
		case MemberArg::Type::Unsigned:
		case MemberArg::Type::Signed:
		case MemberArg::Type::Float:
		{
			unique_ptr<CommandListExpression> expression;

			if (!args.GetExpression(&expression))
				return false;

			member_args[i].expression = std::move(expression);
			member_args[i].type = member.args[i];
			break;
		}

		default:
			return false;
		}

		if (i + 1 < num_args)
		{
			if (!args.ConsumeSeparator(SeparatorMode::Comma))
				return args.Fail();
		}
	}

	return args.Finished() ? true : args.Fail();
}

IniParserResult SyntaxTarget::extract_arguments(const wchar_t* target, size_t& length,
    const wchar_t*& args_start, const wchar_t*& args_end)
{
    args_start = nullptr; args_end = nullptr;
    if (!length || target[length - 1] != L')')
        return IniParserResult::TOKEN_NOT_FOUND;
    size_t depth = 0;
    const wchar_t* open = nullptr;
    for (const wchar_t* p = target + length; p != target;) {
        --p;
        if (*p == L')') ++depth;
        else if (*p == L'(' && --depth == 0) { open = p; break; }
    }
    if (!open || open <= target)
        return IniParserResult::SYNTAX_ERROR;
    args_start = open + 1; args_end = target + length - 1;
    length = open - target;
    return IniParserResult::TOKEN_FOUND;
}

bool SyntaxTarget::suffix_equals(const wchar_t* str, size_t len, const wchar_t* suffix, size_t suffix_len)
{
	return len >= suffix_len && !wmemcmp(str + len - suffix_len, suffix, suffix_len);
}




template<typename Mode, size_t N>
IniParserResult SyntaxTarget::ParseTargetMember(
    const MemberInfo<Mode> (&members)[N],
    const wchar_t*& target,
    size_t& length,
    wstring& temp_target,
    Mode& evaluation_mode,
    const wstring* ini_namespace,
    CommandListScope* scope)
{
    const wchar_t* args_start = nullptr;
    const wchar_t* args_end = nullptr;

    IniParserResult args_result =
        extract_arguments(target, length, args_start, args_end);

    if (args_result == IniParserResult::SYNTAX_ERROR)
        return IniParserResult::SYNTAX_ERROR;

    for (const auto& member : members)
    {
        if (length < member.len + 2)
            break;

        const wchar_t* member_pos = target + length - member.len;

        if (member_pos[1] != L'>')
            continue;

        if (!suffix_equals(target, length, member.keyword, member.len))
            continue;

        if (!ParseMemberArguments(
                member,
                args_start,
                args_end,
                ini_namespace,
                scope))
            return IniParserResult::SYNTAX_ERROR;

        evaluation_mode = member.mode;

        length -= member.len;

        temp_target.assign(target, length);
        target = temp_target.c_str();

        return IniParserResult::TOKEN_FOUND;
    }

    return IniParserResult::TOKEN_NOT_FOUND;
}

IniParserResult ShaderTarget::ParseShaderPipelineSlot(const wchar_t*& target, size_t length, bool is_source)
{
    if (migoto::ShaderFilterStage({target, length}) == std::wstring_view::npos)
        return IniParserResult::TOKEN_NOT_FOUND;
    shader_type = target[0];
    return IniParserResult::TOKEN_FOUND;
}

bool ShaderTarget::ParseTarget(const wchar_t* target, bool is_source, const wstring* ini_namespace, CommandListScope* scope)
{
    *this = ShaderTarget();
    if (!target) return false;
    size_t length = wcslen(target);
    if (length < 2) return false;
    wstring temp_target;
    if (ParseTargetMember(target, length, temp_target, ini_namespace, scope) == IniParserResult::SYNTAX_ERROR)
        return false;
    if (is_source && evaluation_mode == ShaderTargetEvaluationMode::MATCH_TEXTURES) return false;
    return ParseShaderPipelineSlot(target, length, is_source) == IniParserResult::TOKEN_FOUND;
}

IniParserResult ShaderTarget::ParseTargetMember(
	const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope
)
{
	//LogInfo("ShaderTarget::ParseTargetMember: target=%ls, length=%d\n", target, length);

	if (length < 11) // Smallest possible match is "vs->cb_mask".
		return IniParserResult::TOKEN_NOT_FOUND;

	static constexpr MemberInfo members[] = {
		{ L"->cb_mask",         9, ShaderTargetEvaluationMode::DCL_CB_MASK },
		{ L"->cb_type",         9, ShaderTargetEvaluationMode::DCL_CB_TYPE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->cb_size",         9, ShaderTargetEvaluationMode::DCL_CB_SIZE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->srv_mask",       10, ShaderTargetEvaluationMode::DCL_SRV_MASK },
		{ L"->srv_type",       10, ShaderTargetEvaluationMode::DCL_SRV_TYPE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->srv_stride",     12, ShaderTargetEvaluationMode::DCL_SRV_STRIDE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
        { L"->cb_last_slot",   14, ShaderTargetEvaluationMode::DCL_CB_LAST_SLOT },
		{ L"->srv_dimension",  15, ShaderTargetEvaluationMode::DCL_SRV_DIMENSION, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
        { L"->cb_slot_count",  15, ShaderTargetEvaluationMode::DCL_CB_SLOT_COUNT },
        { L"->cb_first_slot",  15, ShaderTargetEvaluationMode::DCL_CB_FIRST_SLOT },
        { L"->srv_last_slot",  15, ShaderTargetEvaluationMode::DCL_SRV_LAST_SLOT },
        { L"->matchtextures", 15, ShaderTargetEvaluationMode::MATCH_TEXTURES, {{ MemberArg::Type::Resource }} },
        { L"->srv_slot_count", 16, ShaderTargetEvaluationMode::DCL_SRV_SLOT_COUNT },
        { L"->srv_first_slot", 16, ShaderTargetEvaluationMode::DCL_SRV_FIRST_SLOT },
	};

	return SyntaxTarget::ParseTargetMember(members, target, length, temp_target, evaluation_mode, ini_namespace, scope);
}

IniParserResult ResourceCopyTarget::ParseTargetMember(
	const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope
)
{
	//LogInfo("ParseTargetMember: target=%ls, length=%d\n", target, length);

	if (length < 8 // Smallest possible match is "ib->size", so this check rejects almost everything except custom resources.
		|| !(evaluation_mode & ResourceCopyTargetEvaluationMode::RESOURCE_MASK)) // Members are supported only for Resources.
	{
		return IniParserResult::TOKEN_NOT_FOUND;
	}


	static constexpr MemberInfo members[] = {
		{ L"->mips",           6, ResourceCopyTargetEvaluationMode::RESOURCE_MIPS },
		{ L"->size",           6, ResourceCopyTargetEvaluationMode::RESOURCE_SIZE },
		{ L"->array",          7, ResourceCopyTargetEvaluationMode::RESOURCE_ARRAY },
		{ L"->index",          7, ResourceCopyTargetEvaluationMode::POOL_INDEX },
		{ L"->width",          7, ResourceCopyTargetEvaluationMode::RESOURCE_WIDTH },
		{ L"->offset",         8, ResourceCopyTargetEvaluationMode::RESOURCE_OFFSET },
		{ L"->stride",         8, ResourceCopyTargetEvaluationMode::RESOURCE_STRIDE },
		{ L"->format",         8, ResourceCopyTargetEvaluationMode::RESOURCE_FORMAT },
		{ L"->height",         8, ResourceCopyTargetEvaluationMode::RESOURCE_HEIGHT },
		{ L"->region",         8, ResourceCopyTargetEvaluationMode::RESOURCE_REGION, {{
			MemberArg::Type::Unsigned, MemberArg::Type::Unsigned
		}} },
		{ L"->bindflags",     11, ResourceCopyTargetEvaluationMode::RESOURCE_BIND_FLAGS },
		{ L"->lastframe",     11, ResourceCopyTargetEvaluationMode::POOL_LAST_FRAME },
		{ L"->hashregion",    12, ResourceCopyTargetEvaluationMode::RESOURCE_REGION_HASH, {{
			MemberArg::Type::Unsigned, // Byte Offset
			MemberArg::Type::Unsigned  // Byte Size
		}} },
		{ L"->spatialhash",   13, ResourceCopyTargetEvaluationMode::RESOURCE_SPATIAL_HASH, {{
			MemberArg::Type::Unsigned, // X Byte Offset
			MemberArg::Type::Unsigned, // Y Byte Offset
			MemberArg::Type::Unsigned, // Z Byte Offset
			MemberArg::Type::Float     // Cell Size
		}} },
        { L"->tocandidate", 13, ResourceCopyTargetEvaluationMode::RESOURCE_TO_CANDIDATE },
		{ L"->sourcestride",  14, ResourceCopyTargetEvaluationMode::RESOURCE_SOURCE_STRIDE },
		{ L"->elementformat", 15, ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_FORMAT, {{
			MemberArg::Type::String, MemberArg::Type::Unsigned
		}} },
		{ L"->elementoffset", 15, ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_OFFSET, {{
			MemberArg::Type::String, MemberArg::Type::Unsigned
		}} },
        { L"->originalformat", 16, ResourceCopyTargetEvaluationMode::RESOURCE_ORIGINAL_FORMAT },
        { L"->getmatchformat", 16, ResourceCopyTargetEvaluationMode::RESOURCE_ORIGINAL_FORMAT },
        { L"->hammingdistance", 17, ResourceCopyTargetEvaluationMode::RESOURCE_HAMMING_DISTANCE, {{
            MemberArg::Type::ResourceOrFilter,
        }} },
	};

	return SyntaxTarget::ParseTargetMember(members, target, length, temp_target, evaluation_mode, ini_namespace, scope);
}

IniParserResult ResourceCopyTarget::ParseTargetCustomResource(const wchar_t*& target, size_t length, const wstring* ini_namespace, CommandListScope* scope)
{
	//LogInfo("ParseTargetCustomResource: target=%ls, length=%d\n", target, length);
	if (length < 9 || wcsncmp(target, L"resource", 8))
		return IniParserResult::TOKEN_NOT_FOUND;

	// Exit early for non-resource type evaluation modes (essentially on invalid syntax)
	if (!(evaluation_mode & ResourceCopyTargetEvaluationMode::RESOURCE_MASK))
		return IniParserResult::SYNTAX_ERROR;

	// section name should already have been transformed to lower
	// case from ParseCommandList, so our keys will be consistent
	// in the unordered_map:
	wstring resource_id(target);
	wstring namespaced_section;

	CustomResources::iterator res = customResources.end();
	if (get_namespaced_section_name_lower(&resource_id, ini_namespace, &namespaced_section))
		res = customResources.find(namespaced_section);
	if (res == customResources.end())
		res = customResources.find(resource_id);
	if (res == customResources.end())
		return IniParserResult::SYNTAX_ERROR;

	static_custom_resource = &res->second;
	type = ResourceCopyTargetType::CUSTOM_RESOURCE;

	return IniParserResult::TOKEN_FOUND;
}

bool ResourceCopyTarget::ParseRangeBounds(const wstring& text, size_t colon, const wstring* ini_namespace, CommandListScope* scope)
{
    range_start.reset(); range_end.reset();
    if (colon == wstring::npos || colon >= text.size()) return false;
    const wstring first = text.substr(0, colon), last = text.substr(colon + 1);
    auto start = std::make_shared<CommandListExpression>();
    auto end = std::make_shared<CommandListExpression>();
    if (!start->parse(&first, ini_namespace, scope) || !end->parse(&last, ini_namespace, scope)) return false;
    range_start = std::move(start); range_end = std::move(end);
    return true;
}

IniParserResult ResourceCopyTarget::ParseTargetPool(const wchar_t*& target, size_t length, const wstring* ini_namespace, CommandListScope* scope, bool is_source)
{
	if (length < 5 || wcsncmp(target, L"pool", 4))
		return IniParserResult::TOKEN_NOT_FOUND;

	//LogInfo("ParseTargetPool: target=%ls, length=%d\n", target, length);

	wstring pool_id;
	wstring pool_index_text;

	if (target[length - 1] == L']')
	{
		// Parse PoolName[$id] or PoolName[0]
		const wchar_t* pool_index_open_pos = wcschr(target, L'[');
		if (pool_index_open_pos && pool_index_open_pos > target) {
			pool_index_text = wstring(pool_index_open_pos + 1, target + length - 1);
			length = pool_index_open_pos - target;
			pool_id = wstring(target, target + length);
		}
		else {
			// Invalid syntax (opening `[` not found or located after closing `]`)
			return IniParserResult::SYNTAX_ERROR;
		}
	}
	else if (evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY)
	{
		// Treat @PoolName as POOL_IDENTITY instead of RESOURCE_IDENTITY (no index provided)
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_IDENTITY;
		pool_id = wstring(target);
	}
	else if (evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_INDEX ||
		evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_SIZE)
	{
		// Treat #PoolName as POOL_SIZE instead of POOL_INDEX (no index provided)
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_SIZE;
		pool_id = wstring(target);
	}
	else if (evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE
			|| evaluation_mode == ResourceCopyTargetEvaluationMode::VARIABLE)
	{
		pool_id = wstring(target);
	}

	if (!pool_id.empty())
	{
		wstring namespaced_section;
		CustomResourcePools::iterator con = customResourcePools.end();
		if (get_namespaced_section_name_lower(&pool_id, ini_namespace, &namespaced_section))
			con = customResourcePools.find(namespaced_section);
		if (con == customResourcePools.end())
			con = customResourcePools.find(pool_id);
		if (con != customResourcePools.end())
			custom_resource_pool = &con->second;
	}

	if (custom_resource_pool == nullptr)
		return IniParserResult::SYNTAX_ERROR;

	// No pool index specified, treat target as non-evaluatable pool.
	if (pool_index_text.empty()) {
		type = ResourceCopyTargetType::POOL;
		return IniParserResult::TOKEN_FOUND;
	}

	// Pool range operation. Only DST is supported for now.
	if (pool_index_text == L"*") {
		if (is_source)
			return IniParserResult::SYNTAX_ERROR;
		type = ResourceCopyTargetType::POOL;
		if (evaluation_mode != ResourceCopyTargetEvaluationMode::VARIABLE && evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
			return IniParserResult::SYNTAX_ERROR;
		evaluation_mode = evaluation_mode == ResourceCopyTargetEvaluationMode::VARIABLE ?
			ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE : ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_RESOURCE;
		return IniParserResult::TOKEN_FOUND;
	}

	// Pool range: PoolFoo[$a:$b], resources only.
	size_t colon = pool_index_text.find(L':');
	if (colon != wstring::npos) {
		if (evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
			return IniParserResult::SYNTAX_ERROR;

        if (!ParseRangeBounds(pool_index_text, colon, ini_namespace, scope))
            return IniParserResult::SYNTAX_ERROR;

		type = ResourceCopyTargetType::POOL;
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_RANGE;
		return IniParserResult::TOKEN_FOUND;
	}

	// Handle resource pool index
	if (custom_resource_pool->index_type == PoolIndexType::STATIC)
	{
		// Parse value for STATIC index type.
		wchar_t* end;
		float static_pool_index = wcstof(pool_index_text.c_str(), &end);
		if (end == pool_index_text.c_str() || *end != L'\0' || !std::isfinite(static_pool_index))
			return IniParserResult::SYNTAX_ERROR;
		pool_static_index = static_pool_index;
		pool_index_is_static = true;
		if (evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_LAST_FRAME) {
			// Timestamp queries must not instantiate a resource while parsing.
			type = ResourceCopyTargetType::CUSTOM_RESOURCE;
			return IniParserResult::TOKEN_FOUND;
		}

		// Statically resolve custom resource or variable from pool.
		switch (evaluation_mode)
		{
		case ResourceCopyTargetEvaluationMode::VARIABLE:
			//LogInfo("ParseTargetPool: STATIC VARIABLE pool_index=%f\n", static_pool_index);
			static_pool_variable = custom_resource_pool->GetVariable(static_pool_index, false, false, !is_source);
			if (!static_pool_variable)
				return IniParserResult::SYNTAX_ERROR;
			type = ResourceCopyTargetType::VARIABLE;
			return IniParserResult::TOKEN_FOUND;

		default:
			//LogInfo("ParseTargetPool: STATIC RESOURCE pool_index=%f\n", static_pool_index);
			static_custom_resource = custom_resource_pool->GetResource(static_pool_index, false, false, !is_source);
			if (!static_custom_resource)
				return IniParserResult::SYNTAX_ERROR;
			type = ResourceCopyTargetType::CUSTOM_RESOURCE;
			return IniParserResult::TOKEN_FOUND;
		}
	}
	else
	{
		// Parse expression for any dynamic index type.
		pool_dynamic_index_expression = std::make_unique<CommandListExpression>();
		if (!pool_dynamic_index_expression->parse(&pool_index_text, ini_namespace, scope)) {
			pool_dynamic_index_expression.reset();
			return IniParserResult::SYNTAX_ERROR;
		}

		// Custom resource or variable will be resolved dynamically by operation parser.
		switch (evaluation_mode)
		{
		case ResourceCopyTargetEvaluationMode::VARIABLE:
			//LogInfo("ParseTargetPool: DYNAMIC VARIABLE pool_index_text=%ls\n", pool_index_text.c_str());
			type = ResourceCopyTargetType::VARIABLE;
			return IniParserResult::TOKEN_FOUND;

		default:
			//LogInfo("ParseTargetPool: DYNAMIC RESOURCE pool_index_text=%ls\n", pool_index_text.c_str());
			type = ResourceCopyTargetType::CUSTOM_RESOURCE;
			return IniParserResult::TOKEN_FOUND;
		}
	}

	return IniParserResult::SYNTAX_ERROR;
}

static constexpr bool is_shader_resource(wchar_t shader_type) {
	return Bunny::ShaderStageFromInitial(shader_type) != Bunny::CommandListShaderStage::Unknown;
}

constexpr bool token_equals(const wchar_t* str, size_t len, const wchar_t* token, size_t token_len)
{
	return len == token_len && wmemcmp(str, token, token_len) == 0;
}

struct ResourcePipelineTargetInfo {
	const wchar_t* keyword;
	size_t len;
	ResourceCopyTargetType type;
	bool source_only;
	bool parse_shader = false;
	int max_slot_count = 0;
};

struct ResourceSlotTypeInfo {
		const wchar_t* keyword; // Follows the stage letter when has_stage
		size_t len;
		ResourceCopyTargetType type;
		bool has_stage;
		bool range_allowed;
		unsigned max_slot_count;
};


IniParserResult ResourceCopyTarget::ParseTargetSlotExpression(const wchar_t* text, size_t length, const wstring* ini_namespace, CommandListScope* scope)
{

	static constexpr ResourceSlotTypeInfo slot_types[] = {
		{ L"o",    1, ResourceCopyTargetType::RENDER_TARGET,         false, false, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT            },
		{ L"vb",   2, ResourceCopyTargetType::VERTEX_BUFFER,         false, false, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT         },
		{ L"so",   2, ResourceCopyTargetType::STREAM_OUTPUT,         false, false, D3D11_SO_STREAM_COUNT                             },
		{ L"s-t",  3, ResourceCopyTargetType::SHADER_RESOURCE,       true,  true,  D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT      },
		{ L"s-u",  3, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW, true,  true,  D3D11_1_UAV_SLOT_COUNT                            },
		{ L"s-cb", 4, ResourceCopyTargetType::CONSTANT_BUFFER,       true,  true,  D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT },
	};

	const wchar_t* open = wmemchr(text, L'[', length);
	if (!open || text[length - 1] != L']')
		return IniParserResult::TOKEN_NOT_FOUND;

	size_t prefix_len = open - text;
	const ResourceSlotTypeInfo* info = nullptr;
	for (const auto& t : slot_types) {
		if (t.has_stage) {
			if (prefix_len == t.len + 1 && is_shader_resource(text[0]) && !wmemcmp(text + 1, t.keyword, t.len)) {
				shader_type = text[0];
				info = &t;
				break;
			}
		} else if (prefix_len == t.len && !wmemcmp(text, t.keyword, t.len)) {
			info = &t;
			break;
		}
	}
	if (!info)
		return IniParserResult::TOKEN_NOT_FOUND;

	if (info->type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW && shader_type != L'p' && shader_type != L'c')
		return IniParserResult::SYNTAX_ERROR;

	type = info->type;
	max_slot = info->max_slot_count;

	wstring inner(open + 1, text + length - 1);
	size_t colon = inner.find(L':');

	if (colon == wstring::npos) {
		slot_expression = std::make_shared<CommandListExpression>();
		if (!slot_expression->parse(&inner, ini_namespace, scope)) {
			slot_expression.reset();
			return IniParserResult::SYNTAX_ERROR;
		}
		return IniParserResult::TOKEN_FOUND;
	}

	if (!info->range_allowed || evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return IniParserResult::SYNTAX_ERROR;

    if (!ParseRangeBounds(inner, colon, ini_namespace, scope))
        return IniParserResult::SYNTAX_ERROR;

	evaluation_mode = ResourceCopyTargetEvaluationMode::SLOT_RANGE;
	return IniParserResult::TOKEN_FOUND;
}

IniParserResult ResourceCopyTarget::ParseTargetPipelineSlot(const wchar_t*& target, size_t length, bool is_source, const wstring* ini_namespace, CommandListScope* scope)
{
	if (length > 2 && target[length - 1] == L']') {
		IniParserResult expression_ret = ParseTargetSlotExpression(target, length, ini_namespace, scope);
		if (expression_ret != IniParserResult::TOKEN_NOT_FOUND)
			return expression_ret;
	}

	// scanf's numeric conversions skip whitespace, but pipeline slot names
	// remain single lexical tokens even when member/index expressions allow it.
	for (size_t i = 0; i < length; ++i)
		if (iswspace(target[i]))
			return IniParserResult::SYNTAX_ERROR;
	//LogInfo("ParseTargetPipelineSlot: target=%ls, length=%d, is_source=%d\n", target, length, is_source);

	int ret, len;



	static constexpr ResourcePipelineTargetInfo targets[] = {
		{ L"ib",            2, ResourceCopyTargetType::INDEX_BUFFER,          false                                                           },
		// o7 (length: min = 2, max = 2)
		{ L"o%u%n",         2, ResourceCopyTargetType::RENDER_TARGET,         false, false, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT            },
		// XXX: Any reason to allow access to sequential swap chains? Given
		// they either won't exist or are read only I can't think of one.
		{ L"bb",            2, ResourceCopyTargetType::SWAP_CHAIN,            true,                                                           },
		{ L"od",            2, ResourceCopyTargetType::DEPTH_STENCIL_TARGET,  false,                                                          },
		// vb31 (length: min = 3, max = 4)
		{ L"vb%u%n",        3, ResourceCopyTargetType::VERTEX_BUFFER,         false, false, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT         },
		// so3 (length: min = 3, max = 3)
		{ L"so%u%n",        3, ResourceCopyTargetType::STREAM_OUTPUT,         false, false, D3D11_SO_STREAM_COUNT                             },
		{ L"this",          4, ResourceCopyTargetType::THIS_RESOURCE,         false,                                                          },
		{ L"null",          4, ResourceCopyTargetType::EMPTY,                 true,                                                           },
		{ L"r_bb",          4, ResourceCopyTargetType::REAL_SWAP_CHAIN,       true,                                                           },
		{ L"f_bb",          4, ResourceCopyTargetType::FAKE_SWAP_CHAIN,       true,                                                           },
		// vs-t127 (length: min = 5, max = 7)
		{ L"%lcs-t%u%n",    5, ResourceCopyTargetType::SHADER_RESOURCE,       false,  true, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT      },
		// cs-u7 (length: min = 5, max = 5)
		{ L"%lcs-u%u%n",    5, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW, false,  true, D3D11_1_UAV_SLOT_COUNT                            },
		// vs-cb13 (length: min = 6, max = 7)
		{ L"%lcs-cb%u%n",   6, ResourceCopyTargetType::CONSTANT_BUFFER,       false,  true, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT },
		// Alternate means to assign IniParams
		{ L"iniparams",     9, ResourceCopyTargetType::INI_PARAMS,            true,                                                           },
		{ L"cursor_mask",  11, ResourceCopyTargetType::CURSOR_MASK,           true,                                                           },
		{ L"cursor_color", 12, ResourceCopyTargetType::CURSOR_COLOR,          true,                                                           },

		// TODO
		// vs-s15 (length: min = 5, max = 6)
		//{ L"%lcs-s%u%n",    5, ResourceCopyTargetType::SHADER_RESOURCE,      true,   true, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT           },
	};

	// Consume member keyword (adjust `target` and `length` accordingly).
	bool found = false;
	for (const auto& t : targets) {
		// Targets are listed by ASC length. Exit loop if token length is shorter than minimal length of current target.
		if (length < t.len)
			break;
		// Skip to next target if this one has to be a source (rhd), but destination (lhd) is being parsed (avoids unneeded "wmemcmp" calls).
		if (t.source_only && !is_source)
			continue;
		// Match token against pattern with shader type and slot id.
		if (t.parse_shader) {
			ret = swscanf_s(target, t.keyword, &shader_type, 1, &slot, &len);
			if (ret == 2 && len == length && slot < t.max_slot_count) {
				type = t.type;
				if (type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW) {
					// These views are only valid for pixel and compute shaders:
					if (shader_type != L'p' && shader_type != L'c') {
						return IniParserResult::SYNTAX_ERROR;
					}
				}
				//LogInfo("ParseTargetPipelineSlot: TOKEN_FOUND target=%ls, shader_type=%lc, slot=%d\n", t.keyword, shader_type, slot);
				return is_shader_resource(shader_type) ? IniParserResult::TOKEN_FOUND : IniParserResult::SYNTAX_ERROR;
			}
		}
		// Match token against pattern with slot id only.
		else if (t.max_slot_count)
		{
			ret = swscanf_s(target, t.keyword, &slot, &len);
			if (ret == 1 && len == length && slot < t.max_slot_count) {
				type = t.type;
				//LogInfo("ParseTargetPipelineSlot: TOKEN_FOUND target=%ls, slot=%d\n", t.keyword, slot);
				return IniParserResult::TOKEN_FOUND;
			}
		}
		// Match token against exact string.
		else if (token_equals(target, length, t.keyword, t.len)) {
			type = t.type;

			if (type & ResourceCopyTargetType::SWAP_CHAIN_MASK) {
				// Holding a reference on the back buffer will prevent
				// ResizeBuffers() from working, so forbid caching any views of
				// the back buffer. Leaving it bound could also be a problem,
				// but since this is usually only used from custom shader
				// sections they will take care of unbinding it automatically:
				forbid_view_cache = true;
			}

			//LogInfo("ParseTargetPipelineSlot: TOKEN_FOUND target=%ls\n", t.keyword);
			return IniParserResult::TOKEN_FOUND;
		}
	}

	return IniParserResult::TOKEN_NOT_FOUND;
}

bool contains_whitespace(const wchar_t* str, size_t len)
{
	while (len--)
		if (iswspace(*str++))
			return true;
	return false;
}

bool ResourceCopyTarget::ParseTarget(const wchar_t *target, bool is_source, const wstring *ini_namespace, CommandListScope* scope, bool allow_custom, bool allow_range)
{
	*this = ResourceCopyTarget();
	IniParserResult ret;
	if (!target)
		return false;

	size_t length = wcslen(target);
	std::wstring temp_target;

	if (length < 2)
		return false;

	if (allow_custom) {
		// Consume an optional target prefix (`@` or `#` or `$`).
		ret = ParseTargetPrefix(target, length);
		//LogInfo("ParseTarget: %d at ParseTargetPrefix\n", ret);
		if (ret == IniParserResult::SYNTAX_ERROR)
			return false;

		// Parse pool variable early.
		if (evaluation_mode == ResourceCopyTargetEvaluationMode::VARIABLE)
		{
			// Parse pool variable (e.g. `$PoolFoo[0]`).
			ret = ParseTargetPool(target, length, ini_namespace, scope, is_source);
			//LogInfo("ParseTarget: %d at ParseTargetPool\n", ret);
			return AcceptParsedTarget(ret, allow_range);
		}

		// Consume an optional resource member suffix (e.g. `->HashRegion(0, 16)` or `->Length`).
		ret = ParseTargetMember(target, length, temp_target, ini_namespace, scope);
		//LogInfo("ParseTarget: %d at ParseTargetMember\n", ret);
		if (ret == IniParserResult::SYNTAX_ERROR)
			return false;


		// Parse the remainder as a custom resource (e.g. `ResourceFoo`).
		ret = ParseTargetCustomResource(target, length, ini_namespace, scope);
		//LogInfo("ParseTarget: %d at ParseTargetCustomResource\n", ret);
		if (ret != IniParserResult::TOKEN_NOT_FOUND)
			return AcceptParsedTarget(ret, allow_range);

		// Parse the remainder as a resource pool (e.g. `PoolFoo`).
		ret = ParseTargetPool(target, length, ini_namespace, scope, is_source);
		//LogInfo("ParseTarget: %d at ParseTargetPool\n", ret);
		if (ret != IniParserResult::TOKEN_NOT_FOUND)
			return AcceptParsedTarget(ret, allow_range);

	}

	// Parse the remainder as a pipeline slot (e.g. `vb0`, `this`, `null`).
	ret = ParseTargetPipelineSlot(target, length, is_source, ini_namespace, scope);
	//LogInfo("ParseTarget: %d at ParseTargetPipelineSlot\n", ret);
	if (ret != IniParserResult::TOKEN_NOT_FOUND)
		return AcceptParsedTarget(ret, allow_range);

	//LogInfo("ParseTarget: 0 at END\n");
	return false;
}

#pragma endregion ParseResourceCopyTarget


static CustomResource* GetFlagsEndpoint(ResourceCopyTarget& target)
{
	// A graph describes all pool slots; never evaluate/allocate a dynamic index while recording an edge.
	return target.custom_resource_pool ? target.custom_resource_pool->resource_template : target.GetCustomResource(nullptr);
}

static std::vector<std::pair<CustomResource*, CustomResource*>> deferred_bind_flags;
static void DeferBindFlagsPropagation(CustomResource* src, CustomResource* dst)
{
	if (src && dst && src != dst) deferred_bind_flags.emplace_back(src, dst);
}

void ClearDeferredBindFlags()
{
	deferred_bind_flags.clear();
}

void PropagateDeferredBindFlags()
{
	// A chain like "ResourceA = ref ResourceB" + "ps-t0 = ref ResourceA" can
	// be parsed in either order, and the one-hop propagation done while
	// parsing only sees the flags dst has at that moment. Walk the edges
	// until nothing changes so flags flow through the whole chain
	// regardless of parse order.
	bool changed;
	do {
		changed = false;
		for (const auto& edge : deferred_bind_flags) {
			CustomResource* src = edge.first->pool ? const_cast<CustomResourcePool*>(edge.first->pool->ResolvePool())->resource_template : edge.first;
			CustomResource* dst = edge.second->pool ? const_cast<CustomResourcePool*>(edge.second->pool->ResolvePool())->resource_template : edge.second;

			if (!(dst->bind_flags & ~src->bind_flags) && !(dst->misc_flags & ~src->misc_flags))
				continue;

			D3D11_BIND_FLAG old_bind_flags = src->bind_flags;
			D3D11_RESOURCE_MISC_FLAG old_misc_flags = src->misc_flags;

			// Incompatible flags (e.g. constant_buffer) are warned about by
			// AddFlags and leave src unchanged, so they cannot loop forever.
			src->AddFlags(dst->bind_flags, dst->misc_flags, true);

			if (src->bind_flags != old_bind_flags || src->misc_flags != old_misc_flags)
				changed = true;
		}
	} while (changed);

	deferred_bind_flags.clear();
}

#pragma region PoolCopyOperation


static CommandListCommand* parse_pool_copy_operation(
	const wchar_t* section, ResourceCopyTarget& dst, ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
)
{
	//LogInfoW(L"parse_pool_copy_operation dst_type=%ls, dst_mode=%ls, src_type=%ls, src_mode=%ls\n",
	//	lookup_enum_name(ResourceCopyTargetTypeNames, dst.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, dst.evaluation_mode),
	//	lookup_enum_name(ResourceCopyTargetTypeNames, src.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, src.evaluation_mode));

	switch (src.type)
	{
	case ResourceCopyTargetType::POOL:
		if (!(options & ResourceCopyOptions::COPY_TYPE_MASK))
			// Pool can be copied only to another pool, prefer proxy mode by default.
			options |= ResourceCopyOptions::REFERENCE;
		else if (options & ResourceCopyOptions::COPY) {
			// Cannot use `copy` for pool to pool, only `ref` and `copy_desc` are supported.
			LogOverlayW(LOG_WARNING, L"Cannot copy `%ls` to `%ls` (deep `copy` is not supported)\n - [%ls] @[%ls]\n", src.custom_resource_pool->name.c_str(), dst.custom_resource_pool->name.c_str(), section, ini_namespace ? ini_namespace->c_str() : L"");
			return nullptr;
		}
		if (!(options & ResourceCopyOptions::COPY_MASK)) {
			if (!const_cast<CustomResourcePool*>(src.custom_resource_pool->ResolvePool())->PropagateFlags(dst.custom_resource_pool->resource_template->bind_flags, dst.custom_resource_pool->resource_template->misc_flags))
				return nullptr;
			DeferBindFlagsPropagation(src.custom_resource_pool->resource_template, dst.custom_resource_pool->resource_template);
		}
		break;

	case ResourceCopyTargetType::EMPTY:
		break;

	default:
		return nullptr;
	}

	PoolCopyOperation* operation = new PoolCopyOperation();

	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;

	return operation;
}

void PoolCopyOperation::CopyPoolToPool(CommandListState* state)
{
	if (options & ResourceCopyOptions::COPY_MASK)
	{
		if (options & ResourceCopyOptions::COPY_DESC) {
			failed_root = nullptr;
			failed_destination = nullptr;
			COMMAND_LIST_LOG(state, "  copying pool metadata\n");
			dst.custom_resource_pool->CopyMetadataFrom(*src.custom_resource_pool);
		}
		else {
			//COMMAND_LIST_LOG(state, "  performing deep pool copy\n");
			LogOverlayW(LOG_NOTICE, L"Failed to copy `%ls` to `%ls` (deep copy not supported)\n", src.custom_resource_pool->name.c_str(), dst.custom_resource_pool->name.c_str());
		}
	}
	else {
		COMMAND_LIST_LOG(state, "  copying pool by reference\n");
        const CustomResourcePool* root = src.custom_resource_pool->ResolvePool();
        if (failed_root == root && failed_destination == dst.custom_resource_pool)
            return;
        failed_root = nullptr;
        failed_destination = nullptr;
        if (!dst.custom_resource_pool->SetSourcePool(src.custom_resource_pool)) {
            failed_root = root;
            failed_destination = dst.custom_resource_pool;
        }
	}
}

void PoolCopyOperation::run(CommandListState* state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	switch (src.type)
	{
	case ResourceCopyTargetType::POOL:
		CopyPoolToPool(state);
		return;

	case ResourceCopyTargetType::EMPTY:
		failed_root = nullptr;
		failed_destination = nullptr;
		if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_RESOURCE)
			dst.custom_resource_pool->ResetElements(PoolElement::ResetType::Resource);
		else if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE)
			dst.custom_resource_pool->ResetElements(PoolElement::ResetType::Variable);
		else
			dst.custom_resource_pool->ResetPool(false); // Reset pool index metadata and proxy state.
		return;
	}
}

#pragma endregion PoolCopyOperation


#pragma region ParseResourceCopyOperation

static CommandListCommand* parse_resource_copy_operation(
	const wchar_t* section, ResourceCopyTarget& dst, ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
)
{
	//LogInfoW(L"parse_resource_copy_operation dst_type=%ls, dst_mode=%ls, src_type=%ls, src_mode=%ls\n",
	//	lookup_enum_name(ResourceCopyTargetTypeNames, dst.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, dst.evaluation_mode),
	//	lookup_enum_name(ResourceCopyTargetTypeNames, src.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, src.evaluation_mode));

	if (!(options & ResourceCopyOptions::COPY_TYPE_MASK)) {
		// If the copy method was not speficied make a guess.
		// References aren't always safe (e.g. a resource can't be both
		// an input and an output), and a resource may not have been
		// created with the right usage flags, so we'll err on the side
		// of doing a full copy if we aren't fairly sure.
		//
		// If we're merely copying a resource from one shader to
		// another without changnig the usage (e.g. giving the vertex
		// shader access to a constant buffer or texture from the pixel
		// shader) a reference is probably safe (unless the game
		// reassigns it to a different usage later and doesn't know
		// that our reference is still bound somewhere), but it would
		// not be safe to give a vertex shader access to the depth
		// buffer of the output merger stage, for example.
		//
		// If we are copying a resource into a custom resource (e.g.
		// for use from another draw call), do a full copy by default
		// in case the game alters the original.
		//
		// If we are assigning a render target, do so by reference
		// since we probably want the result reflected in the resource
		// we assigned to it. Mostly this would already work due to the
		// custom resource rules, but adding this rule should make
		// assigning the back buffer to a render target work.
		if (dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE
			|| dst.type == ResourceCopyTargetType::POOL)
			options |= ResourceCopyOptions::COPY;
		else if (dst.type == ResourceCopyTargetType::RENDER_TARGET)
			options |= ResourceCopyOptions::REFERENCE;
		else if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE)
			options |= ResourceCopyOptions::REFERENCE;
		else if (src.type == dst.type)
			options |= ResourceCopyOptions::REFERENCE;
		else if (dst.type == ResourceCopyTargetType::SHADER_RESOURCE
				&& (src.type == ResourceCopyTargetType::INI_PARAMS
					|| src.type == ResourceCopyTargetType::CURSOR_MASK
					|| src.type == ResourceCopyTargetType::CURSOR_COLOR))
			options |= ResourceCopyOptions::REFERENCE;
		else
			options |= ResourceCopyOptions::COPY;
	}

	// FIXME: If custom resources are copied to other custom resources by
	// reference that are in turn bound to the pipeline we may not
	// propagate all the bind flags correctly depending on the order
	// everything is parsed. We'd need to construct a dependency graph
	// to fix this, but it's not clear that this combination would really
	// be used in practice, so for now this will do. Update: We now
	// or in the bind flags in use when the custom resource is first
	// Substantiate()ed, which will cover most of these missing cases - the
	// remaining exceptions would be where differing bind flags are used at
	// different times and we still can't deduce it here
	// FIXME: The constant buffer bind flag can't be combined with others
	if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE && (options & ResourceCopyOptions::REFERENCE)) {
		CustomResource* src_custom_resource = src.GetCustomResource(nullptr, true);
		if (!src_custom_resource) {
			LogOverlayW(LOG_WARNING, L"Referenced resource or pool template is unavailable\n - [%ls]\n", section);
			return nullptr;
		}
		D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;
		const D3D11_BIND_FLAG bind_flags = dst.BindFlags(NULL, &misc_flags);
		if (!src_custom_resource->AddFlags(bind_flags, misc_flags, true)) {
			LogOverlayW(LOG_WARNING, L"To use resources with incompatible flags explicitly add 'copy' keyword.\n - [%ls] @ [%ls]\n", section, ini_namespace ? ini_namespace->c_str() : L"");
			return nullptr;
		}
	}

	if ((options & ResourceCopyOptions::REFERENCE) && src.type == ResourceCopyTargetType::CUSTOM_RESOURCE &&
		(dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE || dst.type == ResourceCopyTargetType::POOL))
		DeferBindFlagsPropagation(GetFlagsEndpoint(src), GetFlagsEndpoint(dst));

	ResourceCopyOperation* operation = new ResourceCopyOperation();

	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;

	return operation;
}

#pragma endregion ParseResourceCopyOperation


#pragma region LayoutElementOperation

static CommandListCommand* parse_layout_operation(const wchar_t* section, ResourceCopyTarget& dst,
	wstring* value, CommandList* command_list, const wstring* ini_namespace)
{
	if (dst.type != ResourceCopyTargetType::VERTEX_BUFFER || dst.slot_expression)
		return nullptr;
	std::unique_ptr<LayoutElementOperation> operation = std::make_unique<LayoutElementOperation>();
	if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_FORMAT) {
		const DXGI_FORMAT format = ParseFormatString(value->c_str(), true);
		if (format == static_cast<DXGI_FORMAT>(-1) || format == DXGI_FORMAT_UNKNOWN)
			return nullptr;
		operation->element_override.replace.format = format;
	} else if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_OFFSET) {
		wchar_t* end = nullptr;
		const double offset = wcstod(value->c_str(), &end);
		if (end == value->c_str())
			return nullptr;
		while (iswspace(*end))
			++end;
		if (*end || !migoto::IsInputLayoutIndex(offset))
			return nullptr;
		operation->element_override.replace.aligned_byte_offset = static_cast<UINT>(offset);
	} else {
		return nullptr;
	}
	if (!migoto::SetInputLayoutSemantic(dst.member_args[0].GetString(), operation->element_override.match.semantic_name))
		return nullptr;
	operation->element_override.match.input_slot = dst.slot;
	operation->dst = std::move(dst);
	return operation.release();
}

void LayoutElementOperation::run(CommandListState* state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
	const double index = dst.member_args[1].GetValue(state);
	if (!migoto::IsInputLayoutIndex(index)) {
		LogOverlayW(LOG_WARNING, L"InputLayout semantic index out of range\n - %ls\n", ini_line.c_str());
		return;
	}
	InputLayoutElementOverride evaluated = element_override;
	evaluated.match.semantic_index = static_cast<UINT>(index);
	state->input_layout_overrides.push_back(std::move(evaluated));
}

#pragma endregion LayoutElementOperation

#pragma region PoolVariableOperation

CommandListCommand* parse_pool_variable_operation(const wchar_t *section, ResourceCopyTarget& dst, wstring *val, CommandList *command_list, const wstring *ini_namespace)
{

	//LogInfoW(L"parse_pool_variable_operation dst_type=%ls, dst_mode=%ls, val=%ls\n",
	//	lookup_enum_name(ResourceCopyTargetTypeNames, dst.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, dst.evaluation_mode), val->c_str());

	if (!dst.custom_resource_pool)
		return nullptr;

	if (val->empty())
		return nullptr;

	PoolVariableOperation* command = new PoolVariableOperation();

	if (!command->expression.parse(val, ini_namespace, command_list->scope))
		goto bail;

	command->dst = std::move(dst);

	return command;

bail:
	delete command;
	return nullptr;
}

void PoolVariableOperation::SetVariableValue(CommandListState* state, CommandListVariable* dst, float value)
{
	if (!dst || (dst->flags & VariableFlags::LOCKED))
		return;
	float orig = dst->fval;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	dst->fval = value;

	LogAssignmentValue(state, "  = ", dst->fval);

	if (dst->flags & VariableFlags::PERSIST)
		G->user_config_dirty |= (dst->fval != orig);
}

void PoolVariableOperation::SetAllPoolVariables(CommandListState* state, float value)
{
	for (size_t slot_index = 0; slot_index < dst.custom_resource_pool->GetPoolSize(); ++slot_index)
	{
		CommandListVariable* dst_var = dst.custom_resource_pool->GetVariable((float)slot_index, false, true, true);
		SetVariableValue(state, dst_var, value);
	}
}

void PoolVariableOperation::run(CommandListState* state)
{
	float new_value = expression.evaluate(state);

	switch (dst.type)
	{
	case ResourceCopyTargetType::VARIABLE:
	{
		CommandListVariable* dst_var = dst.GetPoolVariable(state, true);
		SetVariableValue(state, dst_var, new_value);
		return;
	}
	case ResourceCopyTargetType::POOL:
	{
		SetAllPoolVariables(state, new_value);
		return;
	}
	}
}

bool PoolVariableOperation::optimise(HackerDevice* device)
{
	if (dst.pool_dynamic_index_expression && !dst.pool_dynamic_index_expression->optimise(device))
		return false;

	return expression.optimise(device);
}

#pragma endregion PoolVariableOperation


static bool parse_resource_copy_target_source(const wchar_t* section, const wstring& val,
    ResourceCopyTarget& src, ResourceCopyOptions& options, CommandList* command_list,
    const wstring* ini_namespace, const wchar_t* key)
{
    CommandArgumentReader args(L"resource_copy", val, section, ini_namespace, command_list->scope);
    bool found = false;
    while (!args.Finished()) {
        wstring token;
        if (!args.PeekToken(&token)) return args.Fail();
        bool is_option = false;
        const auto option = lookup_enum_val(ResourceCopyOptionNames, token.c_str(), ResourceCopyOptions::INVALID, &is_option);
        if (is_option) {
            options |= option;
            args.ConsumeToken();
        } else if (!found && args.GetTarget(&src, true, CommandArgumentReader::PeekMode::Token, false, true)) {
            found = true;
        } else {
            options |= ResourceCopyOptions::UNKNOWN;
            return false;
        }
        if (!args.Finished() && !args.ConsumeSeparator(SeparatorMode::Space)) return args.Fail();
    }
    return found;
}

static bool validate_depth_snapshot_options(const wchar_t* section, const ResourceCopyTarget& dst,
    const ResourceCopyTarget& src, ResourceCopyOptions options)
{
    if (!(options & ResourceCopyOptions::REUSE_UNCHANGED))
        return true;

    const auto copy = ResourceCopyOptions::COPY | ResourceCopyOptions::REUSE_UNCHANGED;
    if ((static_cast<int>(options) & ~ResourceCopyOptions::UNLESS_NULL) == copy &&
        src.type == ResourceCopyTargetType::DEPTH_STENCIL_TARGET &&
        dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE && !dst.custom_resource_pool &&
        src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE &&
        dst.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE)
        return true;

    LogOverlayW(LOG_WARNING, L"reuse_unchanged requires a full oD copy to a named custom resource\n - [%ls]\n", section);
    return false;
}

static CommandListCommand* parse_slot_range_operation(const wchar_t* section, ResourceCopyTarget& dst,
    ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* commands, const wstring* ini_namespace);

static CommandListCommand* parse_texture_override_operation(const wchar_t* section,
    std::shared_ptr<const ResourceCopyTarget> match_resource, std::shared_ptr<ResourceFilter> match_filter,
    ResourceCopyTarget& source, ResourceCopyOptions options, CommandList* list, const wstring* ini_namespace)
{
    ResourceCopyTarget destination;
    destination.type = ResourceCopyTargetType::SHADER_RESOURCE;
    destination.shader_type = L'p';
    destination.max_slot = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    if (!validate_depth_snapshot_options(section, destination, source, options))
        return nullptr;
    if (match_resource) {
        ResourceCopyTarget target = *match_resource;
        if (target.type != ResourceCopyTargetType::CUSTOM_RESOURCE ||
            target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
            !target.GetCustomResource(nullptr, true))
            return nullptr;
    }
    // Reuse local source flags/validation without storing any runtime pool selection.
    std::unique_ptr<CommandListCommand> base(parse_resource_copy_operation(section, destination, source, options, list, ini_namespace));
    auto* copy = dynamic_cast<ResourceCopyOperation*>(base.get());
    if (!copy) return nullptr;
    auto operation = std::make_unique<TextureOverrideOperation>();
    operation->src = std::move(copy->src);
    operation->dst = std::move(copy->dst);
    operation->options = copy->options;
    operation->match_resource = std::move(match_resource);
    operation->match_filter = std::move(match_filter);
    return operation.release();
}

class ResourceFilterReference final : public CommandListCommand {
public:
    std::shared_ptr<ResourceFilter> destination, source;

    void run(CommandListState* state) override
    {
        COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
        CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
        if (!destination->SetSource(source))
            COMMAND_LIST_LOG(state, "  ignoring cyclic filter reference\n");
    }
};

static bool ParseFilterReference(const wchar_t* section, const wchar_t* key, const std::wstring& value,
    CommandList* list, const std::wstring* ini_namespace, std::shared_ptr<ResourceFilter> destination)
{
    CommandArgumentReader args(L"filter copy", value, section, ini_namespace, list->scope);
    std::wstring token;
    if (!args.GetToken(&token))
        return false;
    if (!_wcsicmp(token.c_str(), L"ref")) {
        if (!args.GetToken(&token))
            return false;
    } else if (!args.Finished()) {
        std::wstring option;
        if (!args.GetToken(&option) || _wcsicmp(option.c_str(), L"ref"))
            return false;
    }
    if (!args.Finished())
        return false;
    auto source = FindResourceFilter(token, ini_namespace);
    if (!source && _wcsicmp(token.c_str(), L"null"))
        return false;
    auto operation = std::make_shared<ResourceFilterReference>();
    operation->destination = std::move(destination);
    operation->source = std::move(source);
    operation->ini_line = L"[" + std::wstring(section) + L"] " + key + L" = " + value;
    list->commands.emplace_back(std::move(operation));
    return true;
}

static CommandListCommand* parse_pool_range_operation(const wchar_t* section, ResourceCopyTarget& dst,
    ResourceCopyTarget& src, ResourceCopyOptions options)
{
    if (dst.evaluation_mode != ResourceCopyTargetEvaluationMode::POOL_RANGE ||
        src.evaluation_mode != ResourceCopyTargetEvaluationMode::POOL_RANGE) {
        LogOverlayW(LOG_WARNING, L"A pool range requires a pipeline slot range or another pool range in [%ls]\n", section);
        return nullptr;
    }
    if (!(options & ResourceCopyOptions::COPY_TYPE_MASK))
        options |= ResourceCopyOptions::COPY;
    if (options & ResourceCopyOptions::REFERENCE) {
        auto* source = GetFlagsEndpoint(src);
        auto* destination = GetFlagsEndpoint(dst);
        if (!source || !destination || !source->AddFlags(destination->bind_flags, destination->misc_flags, true))
            return nullptr;
        DeferBindFlagsPropagation(source, destination);
    }
    auto operation = std::make_unique<PoolRangeCopyOperation>();
    operation->src = std::move(src);
    operation->dst = std::move(dst);
    operation->options = options;
    return operation.release();
}

bool ParseCommandListResourceCopyTargetDirective(
	const wchar_t *section, const wchar_t *key, wstring *val, CommandList *command_list, const wstring *ini_namespace
)
{
	//LogInfo("Parsing CommandListResourceCopyTargetDirective: `%ls = %ls`\n", key, val->c_str());

    if (!key)
        return false;
    if (auto filter = FindResourceFilter(key, ini_namespace))
        return ParseFilterReference(section, key, *val, command_list, ini_namespace, std::move(filter));

    const std::wstring_view destination_key(key);
    std::shared_ptr<ResourceFilter> match_filter;
    if (destination_key.size() > 7 && destination_key.substr(0, 5) == L"ps-t[" && destination_key.back() == L']')
        match_filter = FindResourceFilter(std::wstring(destination_key.substr(5, destination_key.size() - 6)), ini_namespace);
    if (match_filter) {
        ResourceCopyTarget source;
        ResourceCopyOptions options = ResourceCopyOptions::INVALID;
        if (!parse_resource_copy_target_source(section, *val, source, options, command_list, ini_namespace, key))
            return false;
        std::unique_ptr<CommandListCommand> operation(parse_texture_override_operation(section, {},
            std::move(match_filter), source, options, command_list, ini_namespace));
        if (!operation)
            return false;
        operation->ini_line = L"[" + std::wstring(section) + L"] " + key + L" = " + *val;
        command_list->commands.emplace_back(std::move(operation));
        return true;
    }

	ResourceCopyTarget dst = ResourceCopyTarget();

	if (!dst.ParseTarget(key, false, ini_namespace, command_list->scope, true, true)) {
        ShaderTarget shader;
        if (shader.ParseTarget(key, false, ini_namespace, command_list->scope) && shader.shader_type == L'p' &&
            shader.evaluation_mode == ShaderTargetEvaluationMode::MATCH_TEXTURES && shader.member_args[0].resource) {
            ResourceCopyTarget source;
            ResourceCopyOptions options = ResourceCopyOptions::INVALID;
            if (!parse_resource_copy_target_source(section, *val, source, options, command_list, ini_namespace, key)) return false;
            std::unique_ptr<CommandListCommand> operation(parse_texture_override_operation(section,
                std::move(shader.member_args[0].resource), {}, source, options, command_list, ini_namespace));
            if (!operation) return false;
            operation->ini_line = L"[" + wstring(section) + L"] " + key + L" = " + *val;
            command_list->commands.emplace_back(std::move(operation));
            return true;
        }

		// Missing persistent pool slots must survive a cold start without their mod.
		if (key && key[0] == L'$')
			PreserveUserConfigVariable(section, key, *val, ini_namespace);
		return false;
	}

	CommandListCommand* operation = nullptr;

	if (dst.type == ResourceCopyTargetType::VARIABLE ||
		dst.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE) {
		if (IsUserConfigPersistentAssignment(section, ini_namespace)) {
			const auto* root = dst.custom_resource_pool ? dst.custom_resource_pool->ResolvePool() : nullptr;
			if (!root || !root->variable_template || !(root->variable_template->flags & VariableFlags::PERSIST)) {
				PreserveUserConfigVariable(section, key, *val, ini_namespace);
				return false;
			}
		}
		if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE && *val == L"null") {
			ResourceCopyTarget empty;
			empty.type = ResourceCopyTargetType::EMPTY;
			operation = parse_pool_copy_operation(section, dst, empty, ResourceCopyOptions::INVALID, command_list, ini_namespace);
		} else {
			operation = parse_pool_variable_operation(section, dst, val, command_list, ini_namespace);
		}
	} else if (dst.evaluation_mode & ResourceCopyTargetEvaluationMode::LAYOUT_MASK) {
		operation = parse_layout_operation(section, dst, val, command_list, ini_namespace);
	} else {
		ResourceCopyTarget src;
		ResourceCopyOptions options = ResourceCopyOptions::INVALID;
		if (!parse_resource_copy_target_source(section, *val, src, options, command_list, ini_namespace, key) ||
			!validate_depth_snapshot_options(section, dst, src, options) ||
			src.type == ResourceCopyTargetType::VARIABLE)
			return false;
		if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE ||
            src.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE) {
            operation = parse_slot_range_operation(section, dst, src, options, command_list, ini_namespace);
        } else if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE ||
            src.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE) {
            operation = parse_pool_range_operation(section, dst, src, options);
        } else if (src.IsRange() || dst.IsRange()) {
            return false;
        } else if (src.type == ResourceCopyTargetType::POOL) {
			if (dst.type != ResourceCopyTargetType::POOL) return false;
			operation = parse_pool_copy_operation(section, dst, src, options, command_list, ini_namespace);
		} else if (src.type == ResourceCopyTargetType::EMPTY && dst.type == ResourceCopyTargetType::POOL) {
			operation = parse_pool_copy_operation(section, dst, src, options, command_list, ini_namespace);
		} else if (dst.type != ResourceCopyTargetType::POOL ||
			dst.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_RESOURCE) {
			operation = parse_resource_copy_operation(section, dst, src, options, command_list, ini_namespace);
		}
	}
	if (operation == nullptr)
		return false;

	//LogInfo("Parsed CommandListResourceCopyTargetDirective: `%ls = %ls`\n", key, val->c_str());

	operation->ini_line = L"[" + wstring(section) + L"] " + wstring(key) + L" = " + *val;
	command_list->commands.push_back(std::shared_ptr<CommandListCommand>(operation));

	return true;
}

static bool ParseIfCommand(const wchar_t *section, const wstring *line,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
    const size_t expression_start = line->find_first_not_of(L" \t", 3);
    if (expression_start == wstring::npos) return false;
    const wstring expression = line->substr(expression_start);
    CommandListExpression parsed;
    if (!parsed.parse(&expression, ini_namespace, pre_command_list->scope)) return false;
    IfCommand* operation = new IfCommand(section);
    operation->expression = std::move(parsed);

	// New scope level to isolate local variables:
	pre_command_list->scope->emplace_front();

	return AddCommandToList(operation, NULL, NULL, pre_command_list, post_command_list, section, line->c_str(), NULL);
}

static bool ParseElseIfCommand(const wchar_t *section, const wstring *line, int prefix,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
    const size_t expression_start = line->find_first_not_of(L" \t", prefix);
    if (expression_start == wstring::npos) return false;
    const wstring expression = line->substr(expression_start);
    CommandListExpression parsed;
    if (!parsed.parse(&expression, ini_namespace, pre_command_list->scope)) return false;
    ElseIfCommand* operation = new ElseIfCommand(section);
    operation->expression = std::move(parsed);

	// Clear deepest scope level to isolate local variables:
	pre_command_list->scope->front().clear();

	// "else if" is implemented by nesting another if/endif inside the
	// parent if command's else clause. We add both an ElsePlaceholder and
	// an ElseIfCommand here, and will fix up the "endif" balance later.
	AddCommandToList(new ElsePlaceholder(), NULL, NULL, pre_command_list, post_command_list, section, line->c_str(), NULL);
	return AddCommandToList(operation, NULL, NULL, pre_command_list, post_command_list, section, line->c_str(), NULL);
}

static bool ParseElseCommand(const wchar_t *section,
		CommandList *pre_command_list, CommandList *post_command_list, const wstring* ini_namespace)
{
	// Clear deepest scope level to isolate local variables:
	pre_command_list->scope->front().clear();

	return AddCommandToList(new ElsePlaceholder(), NULL, NULL, pre_command_list, post_command_list, section, L"else", NULL);
}

static bool _ParseEndIfCommand(const wchar_t *section,
		CommandList *command_list, const wstring* ini_namespace, bool post, bool has_nested_else_if = false)
{
	CommandList::Commands::reverse_iterator rit;
	IfCommand *if_command;
	ElseIfCommand *else_if_command;
	ElsePlaceholder *else_command = NULL;
	CommandList::Commands::iterator else_pos = command_list->commands.end();

	for (rit = command_list->commands.rbegin(); rit != command_list->commands.rend(); rit++) {
		else_command = dynamic_cast<ElsePlaceholder*>(rit->get());
		if (else_command) {
			// C++ gotcha: reverse_iterator::base() points to the *next* element
			else_pos = rit.base() - 1;
		}

		if_command = dynamic_cast<IfCommand*>(rit->get());
		if (if_command) {
			// "else if" is treated as embedding another "if" block
			// in the else clause of the first "if" command. The
			// ElsePlaceholder was already inserted when the
			// ElseIfCommand was parsed, and this ElseIfCommand acts
			// as the nested IfCommand so the below code works as
			// is, but to balance the endifs we will need to repeat
			// this function until we find the original IfCommand:
			else_if_command = dynamic_cast<ElseIfCommand*>(rit->get());

			// Transfer the commands since the if command until the
			// endif into the if command's true/false lists
			if (post && !if_command->post_finalised) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				if_command->true_commands_post->commands.assign(rit.base(), else_pos);
				if_command->true_commands_post->ini_section = if_command->ini_line;
				if (else_pos != command_list->commands.end()) {
					// Discard the else placeholder command:
					if_command->false_commands_post->commands.assign(else_pos + 1, command_list->commands.end());
					if_command->false_commands_post->ini_section = if_command->ini_line + L" <else>";
				}
				command_list->commands.erase(rit.base(), command_list->commands.end());
				if_command->post_finalised = true;
				if_command->has_nested_else_if = has_nested_else_if;
				if (else_if_command)
					return _ParseEndIfCommand(section, command_list, ini_namespace, post, true);
				return true;
			} else if (!post && !if_command->pre_finalised) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				if_command->true_commands_pre->commands.assign(rit.base(), else_pos);
				if_command->true_commands_pre->ini_section = if_command->ini_line;
				if (else_pos != command_list->commands.end()) {
					// Discard the else placeholder command:
					if_command->false_commands_pre->commands.assign(else_pos + 1, command_list->commands.end());
					if_command->false_commands_pre->ini_section = if_command->ini_line + L" <else>";
				}
				command_list->commands.erase(rit.base(), command_list->commands.end());
				if_command->pre_finalised = true;
				if_command->has_nested_else_if = has_nested_else_if;
				if (else_if_command)
					return _ParseEndIfCommand(section, command_list, ini_namespace, post, true);
				return true;
			}
		}
	}
	LogOverlayW(LOG_WARNING, L"Statement \"endif\" missing \"if\"\n - [%ls] @ [%ls]\n", section, ini_namespace ? ini_namespace->c_str() : L"");
	return false;
}

static bool ParseEndIfCommand(const wchar_t *section,
		CommandList *pre_command_list, CommandList *post_command_list, const wstring* ini_namespace)
{
	bool ret;

	ret = _ParseEndIfCommand(section, pre_command_list, ini_namespace, false);
	if (post_command_list)
	    ret = ret && _ParseEndIfCommand(section, post_command_list, ini_namespace, true);

	if (ret)
		pre_command_list->scope->pop_front();

	return ret;
}

bool ParseCommandListFlowControl(const wchar_t *section, const wstring *line,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
	if (!wcsncmp(line->c_str(), L"if ", 3))
		return ParseIfCommand(section, line, pre_command_list, post_command_list, ini_namespace);
	if (!wcsncmp(line->c_str(), L"elif ", 5))
		return ParseElseIfCommand(section, line, 5, pre_command_list, post_command_list, ini_namespace);
	if (!wcsncmp(line->c_str(), L"else if ", 8))
		return ParseElseIfCommand(section, line, 8, pre_command_list, post_command_list, ini_namespace);
	if (!wcscmp(line->c_str(), L"else"))
		return ParseElseCommand(section, pre_command_list, post_command_list, ini_namespace);
	if (!wcscmp(line->c_str(), L"endif"))
		return ParseEndIfCommand(section, pre_command_list, post_command_list, ini_namespace);

	return false;
}

IfCommand::IfCommand(const wchar_t *section) :
	pre_finalised(false),
	post_finalised(false),
	has_nested_else_if(false),
	section(section)
{
	true_commands_pre = std::make_shared<CommandList>();
	true_commands_post = std::make_shared<CommandList>();
	false_commands_pre = std::make_shared<CommandList>();
	false_commands_post = std::make_shared<CommandList>();
	true_commands_post->post = true;
	false_commands_post->post = true;

	// Placeholder names to be replaced by endif processing - we should
	// never see these, but in case they do show up somewhere these will
	// provide a clue as to what they are:
	true_commands_pre->ini_section = L"if placeholder";
	true_commands_post->ini_section = L"if placeholder";
	false_commands_pre->ini_section = L"else placeholder";
	false_commands_post->ini_section = L"else placeholder";

	// Place the dynamically allocated command lists in this data structure
	// to ensure they stay alive until after the optimisation stage, even
	// if the IfCommand is freed, e.g. by being optimised out:
	dynamically_allocated_command_lists.push_back(true_commands_pre);
	dynamically_allocated_command_lists.push_back(true_commands_post);
	dynamically_allocated_command_lists.push_back(false_commands_pre);
	dynamically_allocated_command_lists.push_back(false_commands_post);

	// And register these command lists for later optimisation:
	registered_command_lists.push_back(true_commands_pre.get());
	registered_command_lists.push_back(true_commands_post.get());
	registered_command_lists.push_back(false_commands_pre.get());
	registered_command_lists.push_back(false_commands_post.get());
}

struct ScalarIfGuard {
	struct Comparison {
		const float* variable = nullptr;
		float constant = 0;
		bool unequal = false;

		bool Evaluate(float current) const { return (current == constant) != unequal; }
	};
	Comparison first, second;
	bool either = false;
	bool repeated = false;

	bool Evaluate(CommandListState* state) const
	{
		const float a = *first.variable;
		const bool left = first.Evaluate(a);
		if (!second.variable || left == either)
			return left;

		const float b = *second.variable;
		auto& entries = state->scalar_if_memo;
		auto& memo = entries[(reinterpret_cast<uintptr_t>(this) >> 4) % entries.size()];
		if (repeated && memo.guard == this && memo.first == a && memo.second == b)
			return memo.result;

		const bool value = second.Evaluate(b);
		if (repeated)
			memo = {this, a, b, value};
		return value;
	}
};

struct ShaderRegexEmptyGuard {
	struct Condition {
		std::vector<ScalarIfGuard::Comparison> tests;
		bool any = false;

		bool MayRun() const
		{
			for (const auto& test : tests) {
				if (test.Evaluate(*test.variable) == any)
					return any;
			}
			return !any;
		}
	};

	const CommandList::Commands::value_type* source = nullptr;
	size_t size = 0;
	std::vector<Condition> conditions;
};

struct PostDrawMissGuard {
	struct List {
		CommandList* list;
		CommandList::Commands commands;
		const float* restore_flag;
	};
	std::vector<List> lists;
	unsigned depth = 0;
	bool uses_draw_miss = false;
};

namespace {
bool CompileScalarComparison(const CommandListEvaluatable* expression, ScalarIfGuard::Comparison& result)
{
	const auto* op = dynamic_cast<const CommandListOperator*>(expression);
	if (!op || (op->token != L"==" && op->token != L"!="))
		return false;
	auto* left = dynamic_cast<const CommandListOperand*>(op->lhs.get());
	auto* right = dynamic_cast<const CommandListOperand*>(op->rhs.get());
	if (!left || !right)
		return false;
	if (left->type == ParamOverrideType::VALUE)
		std::swap(left, right);
	if (left->type != ParamOverrideType::VARIABLE || !left->var_ftarget || right->type != ParamOverrideType::VALUE)
		return false;
	result = {left->var_ftarget, right->val, op->token == L"!="};
	return true;
}

bool ReadShaderRegexGuardTest(const CommandListEvaluatable* expression, ScalarIfGuard::Comparison& test)
{
	const auto* op = dynamic_cast<const CommandListOperator*>(expression);
	const bool inverted = op && !op->lhs && op->token == L"!";
	const auto* variable = dynamic_cast<const CommandListOperand*>(inverted ? op->rhs.get() : expression);
	if (variable && variable->type == ParamOverrideType::VARIABLE && variable->var_ftarget) {
		test = {variable->var_ftarget, 0, !inverted};
		return true;
	}
	return CompileScalarComparison(expression, test);
}

bool GatherShaderRegexGuardTests(const CommandListEvaluatable* expression, std::wstring_view connective,
		std::vector<ScalarIfGuard::Comparison>& tests)
{
	const auto* op = dynamic_cast<const CommandListOperator*>(expression);
	if (op && op->token == connective)
		return GatherShaderRegexGuardTests(op->lhs.get(), connective, tests) &&
			GatherShaderRegexGuardTests(op->rhs.get(), connective, tests);
	ScalarIfGuard::Comparison test;
	if (!ReadShaderRegexGuardTest(expression, test))
		return false;
	tests.push_back(test);
	return true;
}

bool CompileShaderRegexGuard(const CommandListEvaluatable* expression, ShaderRegexEmptyGuard::Condition& result)
{
	if (!expression || !expression->IsSafeToSkipEvaluation())
		return false;
	// Use a CPU-only predicate or a prefix on the left of &&. A false
	// prefix already short-circuits the remaining reads in the old path.
	while (expression) {
		const auto* op = dynamic_cast<const CommandListOperator*>(expression);
		result.tests.clear();
		result.any = op && op->token == L"||";
		if (GatherShaderRegexGuardTests(expression, result.any ? L"||" : L"&&", result.tests))
			return true;
		if (!op || op->token != L"&&")
			return false;
		expression = op->lhs.get();
	}
	return false;
}

bool CompileScalarGuard(const CommandListEvaluatable* expression, ScalarIfGuard& guard)
{
	const auto* op = dynamic_cast<const CommandListOperator*>(expression);
	if (op && (op->token == L"&&" || op->token == L"||")) {
		guard.either = op->token == L"||";
		return CompileScalarComparison(op->lhs.get(), guard.first) && CompileScalarComparison(op->rhs.get(), guard.second);
	}
	return CompileScalarComparison(expression, guard.first);
}

auto GuardKey(const ScalarIfGuard& guard)
{
	const auto key = [](const ScalarIfGuard::Comparison& test) {
		uint32_t bits;
		std::memcpy(&bits, &test.constant, sizeof(bits));
		return std::make_tuple(reinterpret_cast<uintptr_t>(test.variable), bits, test.unequal);
	};
	return std::make_tuple(key(guard.first), key(guard.second), guard.either);
}

struct LiteralAssignment {
	CommandListVariable* variable = nullptr;
	float DirectX::XMFLOAT4::*component = nullptr;
	int index = 0;
	float value = 0;
};

bool ReadLiteralAssignment(const CommandListCommand* command, LiteralAssignment& item)
{
	const auto* assign = dynamic_cast<const AssignmentCommand*>(command);
	if (!assign)
		return false;
	const auto* literal = dynamic_cast<const CommandListOperand*>(assign->expression.evaluatable.get());
	if (!literal || literal->type != ParamOverrideType::VALUE)
		return false;
	if (const auto* var = dynamic_cast<const VariableAssignment*>(assign)) {
		item = {var->var, nullptr, 0, literal->val};
		return item.variable != nullptr;
	}
	if (const auto* param = dynamic_cast<const ParamOverride*>(assign)) {
		item = {nullptr, param->param_component, param->param_idx, literal->val};
		return item.component && item.index >= 0;
	}
	return false;
}

class LiteralAssignmentBatch final : public CommandListCommand {
public:
	std::vector<LiteralAssignment> assignments;
	CommandList::Commands legacy;

	void run(CommandListState* state) override
	{
		if (!G->ModRuntimeOptimizationsEnabled() || G->analyse_frame || gLogDebug) {
			for (const auto& command : legacy)
				command->run(state);
			return;
		}
		for (const auto& assignment : assignments) {
			if (auto* var = assignment.variable) {
				if (var->flags & VariableFlags::LOCKED)
					continue;
				const float previous = var->fval;
				var->fval = assignment.value;
				if (var->flags & VariableFlags::PERSIST)
					G->user_config_dirty |= previous != assignment.value;
			} else {
				float& dest = G->iniParams[assignment.index].*assignment.component;
				const float previous = dest;
				dest = assignment.value;
				state->update_params |= previous != assignment.value;
			}
		}
	}
};

static bool PreservesDepthSnapshot(ResourceCopyOperation& copy, const CustomResource* target)
{
	if (copy.src.type != ResourceCopyTargetType::EMPTY &&
		(!(copy.options & ResourceCopyOptions::REFERENCE) || (copy.options & ResourceCopyOptions::COPY_MASK)))
		return false;
	if (copy.dst.type == ResourceCopyTargetType::SHADER_RESOURCE)
		return true;
	return copy.dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE && !copy.dst.custom_resource_pool &&
		copy.dst.GetCustomResource(nullptr) != target;
}

static bool PreservesDepthSnapshot(CommandListCommand& command, const CommandListState::DepthCopySnapshot& snapshot)
{
	// Nested lists use RunCommand for their commands. Unknown commands are
	// barriers, including all draws, dispatches, clears and output changes.
	if (&command == snapshot.operation || dynamic_cast<const RunExplicitCommandList*>(&command) ||
		dynamic_cast<const RunLinkedCommandList*>(&command) || dynamic_cast<const IfCommand*>(&command) ||
		dynamic_cast<const AssignmentCommand*>(&command) || dynamic_cast<const LiteralAssignmentBatch*>(&command) ||
		dynamic_cast<const CheckTextureOverrideCommand*>(&command) || dynamic_cast<const SkipCommand*>(&command))
		return true;
	if (typeid(command) == typeid(ResourceCopyOperation))
		return PreservesDepthSnapshot(static_cast<ResourceCopyOperation&>(command), snapshot.target);
	if (const auto* batch = dynamic_cast<const ShaderResourceBatch*>(&command)) {
		return std::all_of(batch->operations.begin(), batch->operations.end(), [&](const auto& copy) {
			return PreservesDepthSnapshot(*copy, snapshot.target);
		});
	}
	return false;
}

void RunCommand(CommandListCommand* command, CommandListState* state)
{
	if (state->depth_snapshot.operation && !PreservesDepthSnapshot(*command, state->depth_snapshot))
		state->depth_snapshot = {};
	if (state->slot_cache || state->slot_cache_owner) {
		const auto& kind = typeid(*command);
		if (kind == typeid(ResourceCopyOperation)) {
			const auto* copy = static_cast<ResourceCopyOperation*>(command);
			// Index/member expressions may query bindings outside GetResource.
			if (state->slot_cache && (copy->src.slot_expression || copy->dst.slot_expression || copy->src.pool_dynamic_index_expression ||
				copy->dst.pool_dynamic_index_expression || copy->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
				copy->dst.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE))
				state->slot_cache->Flush();
		} else if (kind == typeid(SlotRangeCopyOperation) || kind == typeid(IfCommand) ||
			kind == typeid(ElseIfCommand) || kind == typeid(RunCustomShaderCommand) ||
			kind == typeid(CheckTextureOverrideCommand)) {
			if (state->slot_cache)
				state->slot_cache->Flush();
		} else if (kind == typeid(ShaderResourceBindBatch) || kind == typeid(ShaderResourceFetchBatch)) {
			const auto& operations = static_cast<ShaderResourceBatch*>(command)->operations;
			if (state->slot_cache && std::any_of(operations.begin(), operations.end(), [](const auto& operation) {
				return typeid(*operation) != typeid(ResourceCopyOperation);
			}))
				state->slot_cache->Flush();
		} else if (kind != typeid(RunExplicitCommandList) && kind != typeid(RunLinkedCommandList) &&
			kind != typeid(LiteralAssignmentBatch) && kind != typeid(SkipCommand) && kind != typeid(AbortCommand) &&
			kind != typeid(DirectTextureCheckBatch) && kind != typeid(AutoCheckTextureOverrideCommand)) {
			// Opaque commands, including overlay and frame-analysis code, may both
			// observe and mutate the native pipeline outside the command-list helpers.
			auto* cache = state->slot_cache;
			auto* owner = state->slot_cache_owner;
			if (cache)
				cache->Barrier();
			state->slot_cache = nullptr;
			state->slot_cache_owner = nullptr;
			try {
				command->run(state);
			} catch (...) {
				state->slot_cache = cache;
				state->slot_cache_owner = owner;
				throw;
			}
			state->slot_cache = cache;
			state->slot_cache_owner = owner;
			return;
		}
	}
	command->run(state);
}

void BatchLiteralAssignments(CommandList& list)
{
	list.DiscardExecutionPlans();
	if (list.commands.size() < 2)
		return;
	CommandList::Commands optimized;
	for (auto start = list.commands.begin(); start != list.commands.end();) {
		LiteralAssignment item;
		auto end = start;
		std::vector<LiteralAssignment> values;
		for (; end != list.commands.end() && ReadLiteralAssignment(end->get(), item); ++end)
			values.push_back(item);
		if (values.size() < 2) {
			optimized.push_back(*start++);
			continue;
		}
		auto batch = std::make_shared<LiteralAssignmentBatch>();
		batch->ini_line = (*start)->ini_line + L" (literal assignment batch)";
		batch->assignments = std::move(values);
		batch->legacy.assign(start, end);
		optimized.push_back(std::move(batch));
		start = end;
	}
	if (optimized.size() != list.commands.size()) {
		list.literal_source_data = list.commands.data();
		list.literal_source_size = list.commands.size();
		list.literal_optimized_commands = std::move(optimized);
	}
}

void PrepareEarlyDrawGate(CommandList& list)
{
	// Limit the plan to a single scalar guard with an empty false branch.
	// Only a local DRAW_TYPE assignment may precede the built-in predicate.
	if (list.runtime_populated || list.commands.size() != 1)
		return;
	const auto* outer = dynamic_cast<const IfCommand*>(list.commands.front().get());
	if (!outer)
		return;
	const auto* condition = dynamic_cast<const CommandListOperand*>(outer->expression.evaluatable.get());
	const auto& otherwise = list.post ? outer->false_commands_post : outer->false_commands_pre;
	const auto& body = list.post ? outer->true_commands_post : outer->true_commands_pre;
	if (!condition || condition->type != ParamOverrideType::VARIABLE || !condition->var_ftarget ||
		otherwise->runtime_populated || otherwise->ResolveCommandList() != otherwise.get() || !otherwise->commands.empty() ||
		body->runtime_populated || body->ResolveCommandList() != body.get() || body->commands.empty())
		return;

	size_t index = 0;
	if (const auto* assignment = dynamic_cast<const VariableAssignment*>(body->commands.front().get())) {
		const auto* value = dynamic_cast<const CommandListOperand*>(assignment->expression.evaluatable.get());
		if (!assignment->var || assignment->var->flags != VariableFlags::NONE || !value ||
			value->type != ParamOverrideType::DRAW_TYPE || body->commands.size() < 2)
			return;
		index = 1;
	}
	const auto* inner = dynamic_cast<const IfCommand*>(body->commands[index].get());
	if (!inner)
		return;
	const auto* operand = dynamic_cast<const CommandListOperand*>(inner->expression.evaluatable.get());
	const auto& miss = list.post ? inner->false_commands_post : inner->false_commands_pre;
	if (!operand || operand->type != ParamOverrideType::DRAW_HAS_OVERRIDE || miss->runtime_populated ||
		miss->ResolveCommandList() != miss.get() || !miss->commands.empty())
		return;

	auto plan = std::make_shared<EarlyDrawGate>();
	plan->outer = outer;
	plan->condition = condition->var_ftarget;
	plan->body = body.get();
	plan->body_data = body->commands.data();
	plan->body_size = body->commands.size();
	const auto& executable = body->literal_optimized_commands.empty() ? body->commands : body->literal_optimized_commands;
	for (const auto& command : executable) {
		if (command.get() != inner)
			plan->on_miss.push_back(command);
	}
	list.early_draw_gate = std::move(plan);
}
} // namespace

static void PrepareScalarGuardsAndLiteralBatches()
{
	std::map<decltype(GuardKey(ScalarIfGuard{})), std::shared_ptr<ScalarIfGuard>> guards;
	for (auto* list : registered_command_lists) {
		for (const auto& command : list->commands) {
			auto* branch = dynamic_cast<IfCommand*>(command.get());
			if (!branch || branch->scalar_guard)
				continue;
			ScalarIfGuard compiled;
			if (!CompileScalarGuard(branch->expression.evaluatable.get(), compiled))
				continue;
			auto& shared = guards[GuardKey(compiled)];
			if (!shared)
				shared = std::make_shared<ScalarIfGuard>(compiled);
			else
				shared->repeated = true;
			branch->scalar_guard = shared;
		}
		BatchLiteralAssignments(*list);
	}
	for (auto* list : registered_command_lists)
		PrepareEarlyDrawGate(*list);
}

static void PrepareShaderRegexEmptyGuard(CommandList& list)
{
	list.shader_regex_empty_guard.reset();
	if (list.runtime_populated || list.ResolveCommandList() != &list || list.commands.empty())
		return;
	auto guard = std::make_shared<ShaderRegexEmptyGuard>();
	for (const auto& command : list.commands) {
		const auto* branch = dynamic_cast<const IfCommand*>(command.get());
		if (!branch)
			return;
		const auto& otherwise = list.post ? branch->false_commands_post : branch->false_commands_pre;
		if (otherwise->runtime_populated || otherwise->ResolveCommandList() != otherwise.get() || !otherwise->commands.empty())
			return;
		ShaderRegexEmptyGuard::Condition condition;
		if (!CompileShaderRegexGuard(branch->expression.evaluatable.get(), condition))
			return;
		guard->conditions.push_back(std::move(condition));
	}
	guard->source = list.commands.data();
	guard->size = list.commands.size();
	list.shader_regex_empty_guard = std::move(guard);
}

static bool SkipEmptyShaderRegexLink(CommandList& list, CommandListState* state)
{
	if (state->aborted || state->post != list.post || state->command_list_depth >= MAX_COMMAND_LIST_RECURSION - 1 ||
		G->analyse_frame || gLogDebug || !G->ModRuntimeOptimizationsEnabled() ||
		!G->expression_short_circuit.load(std::memory_order_relaxed))
		return false;
	const auto mode = Profiling::mode.load(std::memory_order_relaxed);
	if (mode == Profiling::Mode::TOP_COMMAND_LISTS || mode == Profiling::Mode::TOP_COMMANDS)
		return false;
	const bool enabled = G->shader_regex_skip_empty_links.load(std::memory_order_relaxed);
	const bool profile = mode == Profiling::Mode::SUMMARY && G->profile_shader_regex_links.load(std::memory_order_relaxed);
	if (!enabled && !profile)
		return false;
	const auto& guard = *list.shader_regex_empty_guard;
	if (list.commands.data() != guard.source || list.commands.size() != guard.size ||
		list.runtime_populated || list.ResolveCommandList() != &list)
		return false;
	const bool empty = std::none_of(guard.conditions.begin(), guard.conditions.end(),
		[](const auto& condition) { return condition.MayRun(); });
	if (profile)
		Profiling::RecordShaderRegexLink(empty, enabled && empty);
	return enabled && empty;
}

namespace {
bool CollectPostDrawMissGuard(CommandList& list, bool post, unsigned depth, PostDrawMissGuard& guard)
{
	if (depth > 8 || guard.lists.size() >= 24 || list.runtime_populated || list.post != post ||
		list.ResolveCommandList() != &list)
		return false;
	// An explicit post run can also execute a restore list's pre commands.
	// Use the existing false-variable guard only for those pre lists.
	const float* restore_flag = post ? nullptr : list.empty_if_false;
	guard.lists.push_back({&list, list.commands, restore_flag});
	guard.depth = (std::max)(guard.depth, depth + (restore_flag ? 1u : 0u));
	if (restore_flag)
		return true;

	for (const auto& command : list.commands) {
		if (const auto* branch = dynamic_cast<const IfCommand*>(command.get())) {
			const auto* expression = branch->expression.evaluatable.get();
			const auto* operand = dynamic_cast<const CommandListOperand*>(expression);
			const auto& otherwise = post ? branch->false_commands_post : branch->false_commands_pre;
			if (operand && operand->type == ParamOverrideType::DRAW_HAS_OVERRIDE) {
				guard.uses_draw_miss = true;
				if (!CollectPostDrawMissGuard(*otherwise, post, depth + 1, guard))
					return false;
				continue;
			}
			// A CPU-only predicate can be omitted when neither outcome can do
			// work. Do not discard GPU queries or eager expression side effects.
			const auto* op = dynamic_cast<const CommandListOperator*>(expression);
			std::vector<ScalarIfGuard::Comparison> tests;
			const auto& body = post ? branch->true_commands_post : branch->true_commands_pre;
			if (!expression || !expression->IsSafeToSkipEvaluation() ||
				!GatherShaderRegexGuardTests(expression, op && op->token == L"||" ? L"||" : L"&&", tests) ||
				!CollectPostDrawMissGuard(*body, post, depth + 1, guard) ||
				!CollectPostDrawMissGuard(*otherwise, post, depth + 1, guard))
				return false;
			continue;
		}
		const auto* run = dynamic_cast<const RunExplicitCommandList*>(command.get());
		if (!run || !run->command_list_section)
			return false;
		auto& section = *run->command_list_section;
		if ((run->run_pre_and_post_together || !post) &&
			!CollectPostDrawMissGuard(section.command_list, false, depth + 1, guard))
			return false;
		if ((run->run_pre_and_post_together || post) &&
			!CollectPostDrawMissGuard(section.post_command_list, true, depth + 1, guard))
			return false;
	}
	return true;
}
} // namespace

static void PreparePostDrawMissGuard(CommandList& list)
{
	list.post_draw_miss_guard.reset();
	auto guard = std::make_shared<PostDrawMissGuard>();
	if (CollectPostDrawMissGuard(list, true, 0, *guard) && guard->uses_draw_miss)
		list.post_draw_miss_guard = std::move(guard);
}

static bool SkipEmptyPostDrawLink(CommandList& list, CommandListState* state)
{
	const auto* draw = state->call_info;
	if (!state->post || state->aborted || !state->mOrigContext1 || !draw ||
		draw->type < DrawCall::Draw || draw->type > DrawCall::DrawAuto ||
		draw->override_candidate != DrawOverrideCandidate::Miss ||
		G->analyse_frame || gLogDebug || !G->ModRuntimeOptimizationsEnabled() ||
		!G->draw_gate_early_reject.load(std::memory_order_relaxed))
		return false;
	const auto mode = Profiling::mode.load(std::memory_order_relaxed);
	if (mode == Profiling::Mode::TOP_COMMAND_LISTS || mode == Profiling::Mode::TOP_COMMANDS)
		return false;
	const bool enabled = G->draw_gate_skip_empty_post.load(std::memory_order_relaxed);
	const bool profile = mode == Profiling::Mode::SUMMARY && G->profile_post_draw_entry.load(std::memory_order_relaxed);
	if (!enabled && !profile)
		return false;
	const auto& guard = *list.post_draw_miss_guard;
	if (state->command_list_depth >= MAX_COMMAND_LIST_RECURSION - guard.depth)
		return false;
	const bool empty = std::all_of(guard.lists.begin(), guard.lists.end(), [](const auto& saved) {
		return (!saved.restore_flag || (saved.list->empty_if_false == saved.restore_flag && *saved.restore_flag == 0.0f)) &&
			!saved.list->runtime_populated && saved.list->ResolveCommandList() == saved.list &&
			saved.list->commands == saved.commands;
	});
	if (profile)
		Profiling::RecordPostDrawLink(empty, enabled && empty);
	return enabled && empty;
}

struct ElseIfProfile {
	CommandList* list;
	ElseIfCommand* command;
	command_list_profiling_state sample;
};

void IfCommand::run(CommandListState *state)
{
	std::vector<ElseIfProfile> profiles;
	for (IfCommand* branch = this;;) {
		const bool condition = branch->scalar_guard && G->ModRuntimeOptimizationsEnabled() &&
			G->expression_short_circuit.load(std::memory_order_relaxed) && !G->analyse_frame && !gLogDebug
			? branch->scalar_guard->Evaluate(state) : branch->expression.evaluate(state) != 0.0f;
		if (!condition)
			COMMAND_LIST_LOG(state, "%S: false\n", branch->ini_line.c_str());

		CommandList* otherwise = (state->post ? branch->false_commands_post : branch->false_commands_pre).get();
		if (condition || !branch->has_nested_else_if) {
			CommandList* selected = otherwise;
			if (condition) {
				COMMAND_LIST_LOG(state, "%S: true {\n", branch->ini_line.c_str());
				selected = (state->post ? branch->true_commands_post : branch->true_commands_pre).get();
			} else {
				COMMAND_LIST_LOG(state, "[%S] else {\n", branch->section.c_str());
			}
			++state->extra_indent;
			_RunCommandList(selected, state, false);
			--state->extra_indent;
			COMMAND_LIST_LOG(state, "} endif\n");
			break;
		}

		// The parser represents a sibling elif as a single command in an
		// artificial else list. Walking siblings does not enter another body.
		auto* next = otherwise->commands.size() == 1 && otherwise->ResolveCommandList() == otherwise
			? dynamic_cast<ElseIfCommand*>(otherwise->commands.front().get()) : nullptr;
		if (!next) {
			_RunCommandList(otherwise, state, false);
			break;
		}
		if (state->aborted)
			break;

		command_list_profiling_state sample;
		profile_command_list_start(otherwise, state, &sample);
		if (otherwise->early_draw_gate) {
			RunListWithEarlyDrawGate(otherwise, state, &sample);
			profile_command_list_end(otherwise, state, &sample);
			break;
		}
		profile_command_list_cmd_start(next, &sample);
		if (sample.list_started || sample.cmd_started)
			profiles.push_back({otherwise, next, std::move(sample)});
		branch = next;
	}

	// Finish the profiling scopes in the same order as nested list returns.
	for (auto it = profiles.rbegin(); it != profiles.rend(); ++it) {
		profile_command_list_cmd_end(it->command, state, &it->sample);
		profile_command_list_end(it->list, state, &it->sample);
	}
}

bool IfCommand::optimise(HackerDevice *device)
{
	scalar_guard.reset();
	const bool changed = expression.optimise(device);
    if (changed) static_evaluated = false;
    return changed;
}

bool IfCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	if ((post && !post_finalised) || (!post && !pre_finalised)) {
		LogOverlayW(LOG_WARNING, L"Statement \"if\" missing \"endif\":\n - \"%ls\"\n", ini_line.c_str());
		return true;
	}

    if (!static_evaluated || static_expression.lock() != expression.evaluatable) {
        static_val = 0.0f;
        is_static = expression.static_evaluate(&static_val);
        static_evaluated = true;
        static_expression = expression.evaluatable;
    }
	if (is_static) {
		if (static_val) {
			false_commands_pre->clear();
			false_commands_post->clear();
		} else {
			true_commands_pre->clear();
			true_commands_post->clear();
		}
	}

	if (post)
		return true_commands_post->noop() && false_commands_post->noop();
	return true_commands_pre->noop() && false_commands_pre->noop();
}

void CommandPlaceholder::run(CommandListState*)
{
	LogOverlay(LOG_DIRE, "BUG: Placeholder command executed: %S\n", ini_line.c_str());
}

bool CommandPlaceholder::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	LogOverlayW(LOG_WARNING, L"Command not terminated\n - [%ls]\n", ini_line.c_str());
	return true;
}

void ResourceCopyTarget::SetCustomResource(CustomResource* resource)
{
	static_custom_resource = resource;
}

template<typename StaticT, typename Getter>
StaticT* ResourceCopyTarget::GetPoolObject(StaticT* static_object, CommandListState* state, bool is_assignment, Getter getter)
{
	// Default hot path for non-pool object or for pool object with static indexing (e.g. PoolFoo[0]).
	if (static_object)
		return static_object;

	// ResourceCopyTarget without both static object and `pool_dynamic_index_expression` must be a pool.
	if (!pool_dynamic_index_expression) {
		if (type != ResourceCopyTargetType::POOL)
			return nullptr;
		// Request a pool object template via pool proxy chain.
		return getter(FLT_MAX, true, is_assignment);
	}

	// Pool object with dynamic indexing (e.g. PoolFoo[$id])
	float id = state ? pool_dynamic_index_expression->evaluate(state) : 0.0f;

	return getter(id, state == nullptr, is_assignment);
}

CustomResource* ResourceCopyTarget::GetCustomResource(CommandListState* state, bool is_assignment)
{
	if (!static_custom_resource && !custom_resource_pool)
		return nullptr;
	return GetPoolObject(
		static_custom_resource,
		state,
		is_assignment,
		[this](float id, bool template_lookup, bool assign)
		{
			return custom_resource_pool->GetResource(id, template_lookup, false, assign);
		}
	);
}

CommandListVariable* ResourceCopyTarget::GetPoolVariable(CommandListState* state, bool is_assignment)
{
	if (!static_pool_variable && !custom_resource_pool)
		return nullptr;
	return GetPoolObject(
		static_pool_variable,
		state,
		is_assignment,
		[this](float id, bool template_lookup, bool assign)
		{
			return custom_resource_pool->GetVariable(id, template_lookup, false, assign);
		}
	);
}


bool ResourceCopyTarget::ResolvePoolIndex(CommandListState* state, float* index) const
{
    if (!index || !custom_resource_pool) return false;
    if (pool_index_is_static) {
        *index = pool_static_index;
        return true;
    }
    if (!pool_dynamic_index_expression || !state) return false;
    *index = pool_dynamic_index_expression->evaluate(state);
    return true;
}

bool ResourceCopyTarget::IsRange() const
{
    return evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE ||
        evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE;
}

bool ResourceCopyTarget::AcceptParsedTarget(IniParserResult result, bool allow_range) const
{
    return result == IniParserResult::TOKEN_FOUND && (allow_range || !IsRange());
}

unsigned ResourceCopyTarget::ResolveSlot(CommandListState* state)
{
    if (!slot_expression) return slot;
    const double value = slot_expression->evaluate(state);
    if (!std::isfinite(value) || value < 0 || value >= max_slot) {
        LogOverlayW(LOG_WARNING, L"Slot index %f is invalid (limit %u)\n", value, max_slot);
        return UINT_MAX;
    }
    return static_cast<unsigned>(std::trunc(value));
}

unsigned ResourceCopyTarget::RangeLimit() const
{
    if (type != ResourceCopyTargetType::POOL) return max_slot;
    const size_t size = custom_resource_pool ? custom_resource_pool->GetPoolSize() : 0;
    return size <= UINT_MAX ? static_cast<unsigned>(size) : UINT_MAX;
}

bool ResourceCopyTarget::ResolveRange(CommandListState* state, unsigned* first, unsigned* count, double* raw_first)
{
    if (!range_start || !range_end || !first || !count) return false;
    const double start = range_start->evaluate(state), end = range_end->evaluate(state);
    const unsigned limit = RangeLimit();
    const auto invalid = [&]() {
        LogOverlayW(LOG_WARNING, L"Range [%f:%f] is invalid (limit %u)\n", start, end, limit);
        return false;
    };
    if (!limit || !std::isfinite(start) || !std::isfinite(end) || end < start) return invalid();
    const double low = std::trunc(start), high = std::trunc(end);
    const double length = high - low + 1;
    if (length < 1 || length > limit || length > UINT_MAX) return invalid();
    if (type == ResourceCopyTargetType::POOL) {
        if (end - start >= limit) return invalid();
        const double wrapped = std::fmod(low, static_cast<double>(limit));
        *first = static_cast<unsigned>(wrapped < 0 ? wrapped + limit : wrapped);
    } else {
        if (start < 0 || end >= limit) return invalid();
        *first = static_cast<unsigned>(low);
    }
    *count = static_cast<unsigned>(length);
    if (raw_first) *raw_first = low;
    return true;
}

// SO and render targets use whole-slot arrays. Get calls transfer one
// reference per returned entry; replacing a single entry must not release
// the caller's replacement reference after the Set call takes its own.
template <typename T>
static T* take_slot(T** array, unsigned slot)
{
    for (unsigned i = 0; i < slot; ++i) {
        if (array[i]) { array[i]->Release(); array[i] = nullptr; }
    }
    return array[slot];
}

template <typename T>
static void release_slots(T** array, unsigned count, unsigned keep = UINT_MAX)
{
    for (unsigned i = 0; i < count; ++i)
        if (i != keep && array[i]) array[i]->Release();
}

static SlotCache* GetCommandSlotCache(CommandListState* state)
{
    if (!state->slot_cache && state->slot_cache_owner) {
        auto& owner = *state->slot_cache_owner;
        if (!owner && SlotCache::CanUseContext(state->mOrigContext1))
            owner.reset(new (std::nothrow) SlotCache(state->mOrigContext1));
        state->slot_cache = owner.get();
        if (!owner)
            state->slot_cache_owner = nullptr;
    }
    return state->slot_cache;
}

static void GetCommandConstantBuffers(CommandListState* state, wchar_t stage, UINT first, UINT count,
    ID3D11Buffer** buffers, UINT* offsets, UINT* sizes)
{
    if (auto* cache = GetCommandSlotCache(state))
        cache->GetConstantBuffers(stage, first, count, buffers, offsets, sizes);
    else
        dx11_slots::GetConstantBuffers(state->mOrigContext1, stage, first, count, buffers, offsets, sizes);
}

static void SetCommandConstantBuffers(CommandListState* state, wchar_t stage, UINT first, UINT count,
    ID3D11Buffer* const* buffers, const UINT* offsets, const UINT* sizes)
{
    if (auto* cache = GetCommandSlotCache(state))
        cache->SetConstantBuffers(stage, first, count, buffers, offsets, sizes);
    else
        dx11_slots::SetConstantBuffers(state->mOrigContext1, stage, first, count, buffers, offsets, sizes);
}

static void GetCommandShaderResources(CommandListState* state, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView** views)
{
    if (auto* cache = GetCommandSlotCache(state))
        cache->GetShaderResources(stage, first, count, views);
    else
        dx11_slots::GetShaderResources(state->mOrigContext1, stage, first, count, views);
}

static void SetCommandShaderResources(CommandListState* state, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView* const* views)
{
    if (auto* cache = GetCommandSlotCache(state))
        cache->SetShaderResources(stage, first, count, views);
    else
        dx11_slots::SetShaderResources(state->mOrigContext1, stage, first, count, views);
}

static void LogUnknownShaderStage(wchar_t stage)
{
    LogOverlayW(LOG_DIRE, L"BUG: Unknown shader type: '%lc'\n", stage);
}

ID3D11Resource *ResourceCopyTarget::GetResource(
		CommandListState *state,
		ID3D11View **view,   // Used by textures, render targets, depth/stencil buffers & UAVs
		UINT *stride,        // Used by vertex buffers
		UINT *offset,        // Used by vertex & index buffers
		DXGI_FORMAT *format, // Used by index buffers
		UINT *buf_size,      // Used when creating a view of the buffer
		ResourceCopyTarget *dst, bool* size_is_length, UINT* source_original_stride, ResourceOriginalMetadata* original_metadata) // Used to get bind flags when substantiating a custom resource
{
    if (size_is_length) *size_is_length = false;
    if (source_original_stride) *source_original_stride = 0;
    if (original_metadata) *original_metadata = {};
	HackerDevice *mHackerDevice = state->mHackerDevice;
	ID3D11Device1 *mOrigDevice1 = state->mOrigDevice1;
	ID3D11DeviceContext1 *mOrigContext1 = state->mOrigContext1;
	ID3D11Resource *res = NULL;
	ID3D11Buffer *buf = NULL;
	ID3D11Buffer *so_bufs[D3D11_SO_STREAM_COUNT];
	ID3D11ShaderResourceView *resource_view = NULL;
	ID3D11RenderTargetView *render_view[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	ID3D11DepthStencilView *depth_view = NULL;
	ID3D11UnorderedAccessView *unordered_view = NULL;
	D3D11_BIND_FLAG bind_flags = (D3D11_BIND_FLAG)0;
	D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;

    if (IsRange()) return nullptr;
    const unsigned slot = ResolveSlot(state);
    if (slot == UINT_MAX) return nullptr;

	switch(type) {
	case ResourceCopyTargetType::CONSTANT_BUFFER:
	{
		GetCommandConstantBuffers(state, shader_type, slot, 1, &buf, offset, buf_size);
		// Derive data offset in bytes from FirstConstant, where each constant is 16 bytes long (4 * 32-bit components).
		// FirstConstant specifies index of the first constant of CB region that is currently visible to shaders (bound via VSSetConstantBuffers1).
		// Runtime sets *FirstConstant (pointer!) to NULL if it is not defined in VSSetConstantBuffers(1) call used to bind CB.
		if (offset)
			*offset *= 16;
		// Derive data size in bytes from NumConstants, where each constant is 16 bytes long (4 * 32-bit components).
		// NumConstants define length of CB region in constants that is currently visible to shaders (bound via VSSetConstantBuffers1).
		// Runtime sets *NumConstants (pointer!) to NULL if it is not defined in VSSetConstantBuffers(1) call used to bind CB.
		if (buf_size)
			*buf_size *= 16;

		return buf;
	}
	case ResourceCopyTargetType::SHADER_RESOURCE:
		GetCommandShaderResources(state, shader_type, slot, 1, &resource_view);

		if (!resource_view)
			return NULL;

		resource_view->GetResource(&res);
		if (!res) {
			resource_view->Release();
			return NULL;
		}

		*view = resource_view;
		return res;

	// TODO: case ResourceCopyTargetType::SAMPLER: // Not an ID3D11Resource, need to think about this one
	// TODO: 	break;

	case ResourceCopyTargetType::VERTEX_BUFFER:
		// TODO: If copying this to a constant buffer, provide some
		// means to get the strides + offsets from within the shader.
		// Perhaps as an IniParam, or in another constant buffer?
		mOrigContext1->IAGetVertexBuffers(slot, 1, &buf, stride, offset);
		return buf;

	case ResourceCopyTargetType::INDEX_BUFFER:
		// TODO: Similar comment as vertex buffers above, provide a
		// means for a shader to get format + offset.
		mOrigContext1->IAGetIndexBuffer(&buf, format, offset);
		if (stride && format)
			*stride = dxgi_format_size(*format);
		return buf;

	case ResourceCopyTargetType::STREAM_OUTPUT:
        // Native SOGetTargets reports resources only. Reads/Region start at zero.
        if (offset) *offset = 0;
		mOrigContext1->SOGetTargets(slot + 1, so_bufs);

		return take_slot(so_bufs, slot);

	case ResourceCopyTargetType::RENDER_TARGET:
		mOrigContext1->OMGetRenderTargets(slot + 1, render_view, NULL);

		if (!take_slot(render_view, slot))
			return NULL;

		render_view[slot]->GetResource(&res);
		if (!res) {
			render_view[slot]->Release();
			return NULL;
		}

		*view = render_view[slot];
		return res;

	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		mOrigContext1->OMGetRenderTargets(0, NULL, &depth_view);
		if (!depth_view)
			return NULL;

		depth_view->GetResource(&res);
		if (!res) {
			depth_view->Release();
			return NULL;
		}

		// Depth buffers can't be buffers

		*view = depth_view;
		return res;

	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		switch(shader_type) {
		case L'p':
			// XXX: Not clear if the start slot is ok like this from the docs?
			// Particularly, what happens if we retrieve a subsequent UAV?
			mOrigContext1->OMGetRenderTargetsAndUnorderedAccessViews(0, NULL, NULL, slot, 1, &unordered_view);
			break;
		case L'c':
			mOrigContext1->CSGetUnorderedAccessViews(slot, 1, &unordered_view);
			break;
		default:
			LogUnknownShaderStage(shader_type);
			return NULL;
		}

		if (!unordered_view)
			return NULL;

		unordered_view->GetResource(&res);
		if (!res) {
			unordered_view->Release();
			return NULL;
		}

		*view = unordered_view;
		return res;

	case ResourceCopyTargetType::CUSTOM_RESOURCE:
		{
			CustomResource* custom_resource = GetCustomResource(state);

			if (!custom_resource) {
				if (view) *view = nullptr;
				return nullptr;
			}
			custom_resource->expire(mOrigDevice1, mOrigContext1);

			if (!custom_resource->substantiated) {
				if (dst)
					bind_flags = dst->BindFlags(state, &misc_flags);
				custom_resource->Substantiate(mOrigDevice1, bind_flags, misc_flags);
			}

			if (stride)
				*stride = custom_resource->stride;
			if (offset)
				*offset = custom_resource->offset;
			if (format)
				*format = custom_resource->format;
			if (buf_size)
				*buf_size = custom_resource->buf_size;
            if (size_is_length) *size_is_length = custom_resource->buf_size_is_length;
            if (source_original_stride) *source_original_stride = custom_resource->source_stride;
            if (original_metadata) {
                original_metadata->format = custom_resource->match_format;
                original_metadata->dhash = custom_resource->match_dhash;
                original_metadata->confidence = custom_resource->match_confidence;
                original_metadata->dhash_set = custom_resource->match_dhash_set;
                original_metadata->format_valid = custom_resource->match_format_valid;
            }

			if (custom_resource->is_null) {
				// Optimisation to allow the resource to be set to null
				// without throwing away the cache so we don't
				// endlessly create & destroy temporary resources.
				*view = NULL;
				return NULL;
			}

			if (custom_resource->view)
				custom_resource->view->AddRef();
			*view = custom_resource->view;
			if (custom_resource->resource)
				custom_resource->resource->AddRef();
			return custom_resource->resource;
		}

	case ResourceCopyTargetType::INI_PARAMS:
		if (mHackerDevice->mIniResourceView)
			mHackerDevice->mIniResourceView->AddRef();
		*view = mHackerDevice->mIniResourceView;
		if (mHackerDevice->mIniTexture)
			mHackerDevice->mIniTexture->AddRef();
		return mHackerDevice->mIniTexture;

	case ResourceCopyTargetType::CURSOR_MASK:
		UpdateCursorResources(state);
		if (state->cursor_mask_view)
			state->cursor_mask_view->AddRef();
		*view = state->cursor_mask_view;
		if (state->cursor_mask_tex)
			state->cursor_mask_tex->AddRef();
		return state->cursor_mask_tex;

	case ResourceCopyTargetType::CURSOR_COLOR:
		UpdateCursorResources(state);
		if (state->cursor_color_view)
			state->cursor_color_view->AddRef();
		*view = state->cursor_color_view;
		if (state->cursor_color_tex)
			state->cursor_color_tex->AddRef();
		return state->cursor_color_tex;

	case ResourceCopyTargetType::THIS_RESOURCE:
		if (state->this_target && state->this_target->type == ResourceCopyTargetType::THIS_RESOURCE)
                return nullptr;
            if (state->this_target)
			return state->this_target->GetResource(state, view, stride, offset, format, buf_size, dst, size_is_length, source_original_stride, original_metadata);

		if (state->resource) {
			if (state->view)
				state->view->AddRef();
			*view = state->view;
			if (*state->resource)
				(*state->resource)->AddRef();
			return (*state->resource);
		}

		COMMAND_LIST_LOG(state, "  \"this\"  is not valid in this context\n");
		return NULL;

	case ResourceCopyTargetType::SWAP_CHAIN:
		{
			HackerSwapChain *mHackerSwapChain = mHackerDevice->GetHackerSwapChain();
			if (mHackerSwapChain) {
				if (G->bb_is_upscaling_bb)
					mHackerSwapChain->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
				else
					mHackerSwapChain->GetOrigSwapChain1()->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
			} else
				COMMAND_LIST_LOG(state, "  Unable to get access to swap chain\n");
		}
		return res;

	case ResourceCopyTargetType::REAL_SWAP_CHAIN:
		{
			HackerSwapChain *mHackerSwapChain = mHackerDevice->GetHackerSwapChain();
			if (mHackerSwapChain)
				mHackerSwapChain->GetOrigSwapChain1()->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
			else
				COMMAND_LIST_LOG(state, "  Unable to get access to real swap chain\n");
		}
		return res;

	case ResourceCopyTargetType::FAKE_SWAP_CHAIN:
		{
			HackerSwapChain *mHackerSwapChain = mHackerDevice->GetHackerSwapChain();
			if (mHackerSwapChain)
				mHackerSwapChain->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
			else
				COMMAND_LIST_LOG(state, "  Unable to get access to fake swap chain\n");
		}
		return res;
	}

	return NULL;
}

void ResourceCopyTarget::SetResource(
		CommandListState *state,
		ID3D11Resource *res,
		ID3D11View *view,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT buf_size, bool size_is_length, const ResourceOriginalMetadata* original_metadata, UINT compute_om_uav_slots)
{
	ID3D11DeviceContext1 *mOrigContext1 = state->mOrigContext1;
	ID3D11Buffer *buf = NULL;
	ID3D11Buffer *so_bufs[D3D11_SO_STREAM_COUNT];
	ID3D11ShaderResourceView *resource_view = NULL;
	ID3D11RenderTargetView *render_view[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	ID3D11DepthStencilView *depth_view = NULL;
	ID3D11UnorderedAccessView *unordered_view = NULL;
	UINT uav_counter = -1; // TODO: Allow this to be set

    if (IsRange()) return;
    const unsigned slot = ResolveSlot(state);
    if (slot == UINT_MAX) return;
    if (state->slot_cache && (type == ResourceCopyTargetType::RENDER_TARGET ||
        type == ResourceCopyTargetType::DEPTH_STENCIL_TARGET || type == ResourceCopyTargetType::STREAM_OUTPUT ||
        type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW))
        state->slot_cache->OnOutputsChanged();

	switch(type) {
	case ResourceCopyTargetType::CONSTANT_BUFFER:

		buf = (ID3D11Buffer*)res;

		if (!buf_size) {
			if (offset)
				LogOverlayW(LOG_DIRE, L"BUG: SetResource called with offset=%d but buf_size=0 for CONSTANT_BUFFER, falling back to plugging the entire buffer\n", offset);
			SetCommandConstantBuffers(state, shader_type, slot, 1, &buf, nullptr, nullptr);
		} else {
			offset /= 16;
			buf_size /= 16;
			SetCommandConstantBuffers(state, shader_type, slot, 1, &buf, &offset, &buf_size);
		}
		return;

	case ResourceCopyTargetType::SHADER_RESOURCE:
		if (state->mHackerContext)
			state->mHackerContext->InvalidateDrawOverrideBindings();
		resource_view = (ID3D11ShaderResourceView*)view;
		SetCommandShaderResources(state, shader_type, slot, 1, &resource_view);
		break;

	// TODO: case ResourceCopyTargetType::SAMPLER: // Not an ID3D11Resource, need to think about this one
	// TODO: 	break;

	case ResourceCopyTargetType::VERTEX_BUFFER:
		buf = (ID3D11Buffer*)res;
		if (state->mHackerContext)
			state->mHackerContext->InvalidateDrawOverrideBindings();
		mOrigContext1->IASetVertexBuffers(slot, 1, &buf, &stride, &offset);
		break;

	case ResourceCopyTargetType::INDEX_BUFFER:
		buf = (ID3D11Buffer*)res;
		if (state->mHackerContext)
			state->mHackerContext->InvalidateDrawOverrideBindings();
		mOrigContext1->IASetIndexBuffer(buf, format, offset);
		break;

	case ResourceCopyTargetType::STREAM_OUTPUT:
        {

		buf = (ID3D11Buffer*)res;
		mOrigContext1->SOGetTargets(D3D11_SO_STREAM_COUNT, so_bufs);
		if (so_bufs[slot])
			so_bufs[slot]->Release();
		so_bufs[slot] = buf;
        // SOGetTargets cannot report the other slots' write offsets.
        // Append continues their existing streams rather than overwriting them.
        UINT so_offsets[D3D11_SO_STREAM_COUNT];
        std::fill_n(so_offsets, D3D11_SO_STREAM_COUNT, UINT(-1));
        so_offsets[slot] = offset;
		BeforeCustomShaderOutputWrite(state);
        mOrigContext1->SOSetTargets(D3D11_SO_STREAM_COUNT, so_bufs, so_offsets);

		release_slots(so_bufs, D3D11_SO_STREAM_COUNT, slot);
        }
		break;

	case ResourceCopyTargetType::RENDER_TARGET:
		BeforeCustomShaderOutputWrite(state);
		mOrigContext1->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, &depth_view);

		if (render_view[slot])
			render_view[slot]->Release();
		render_view[slot] = (ID3D11RenderTargetView*)view;

		mOrigContext1->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, depth_view);

		release_slots(render_view, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, slot);
		if (depth_view)
			depth_view->Release();

		break;

	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		BeforeCustomShaderOutputWrite(state);
		mOrigContext1->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, &depth_view);

		if (depth_view)
			depth_view->Release();
		depth_view = (ID3D11DepthStencilView*)view;

		mOrigContext1->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, depth_view);

		release_slots(render_view, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
		break;

	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		// XXX: HERE BE UNTESTED CODE PATHS!
		unordered_view = (ID3D11UnorderedAccessView*)view;
		switch(shader_type) {
		case L'p':
			// XXX: Not clear if this will unbind other UAVs or not?
			// TODO: Allow pUAVInitialCounts to optionally be set
			BeforeCustomShaderOutputWrite(state);
			mOrigContext1->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL,
				NULL, NULL, slot, 1, &unordered_view, &uav_counter);
			return;
		case L'c':
			// TODO: Allow pUAVInitialCounts to optionally be set
			if (unordered_view && state->custom_shader_scope)
				state->custom_shader_scope->SaveOutputsBeforeComputeUav(unordered_view, compute_om_uav_slots);
			mOrigContext1->CSSetUnorderedAccessViews(slot, 1, &unordered_view, &uav_counter);
			return;
		default:
			LogUnknownShaderStage(shader_type);
			return;
		}
		break;

	case ResourceCopyTargetType::CUSTOM_RESOURCE:
	{
		CustomResource* custom_resource = GetCustomResource(state, true);
        if (!custom_resource) return;

		const bool unbound = !res && !view;
		if (G->ModRuntimeOptimizationsEnabled() && !G->analyse_frame && !gLogDebug &&
			custom_resource->is_null == unbound &&
			(unbound || (custom_resource->resource == res && custom_resource->view == view &&
				(!original_metadata || (
					custom_resource->match_format == original_metadata->format &&
					custom_resource->match_dhash == original_metadata->dhash &&
					std::memcmp(&custom_resource->match_confidence, &original_metadata->confidence, sizeof(float)) == 0 &&
					custom_resource->match_dhash_set == original_metadata->dhash_set &&
					custom_resource->match_format_valid == original_metadata->format_valid)))) &&
			custom_resource->stride == stride && custom_resource->offset == offset &&
			custom_resource->format == format && custom_resource->buf_size == buf_size &&
			custom_resource->buf_size_is_length == (res && size_is_length))
			return;

		custom_resource->stride = stride;
		custom_resource->offset = offset;
		custom_resource->format = format;
		custom_resource->buf_size = buf_size;
        custom_resource->buf_size_is_length = res && size_is_length;


		if (unbound) {
			// Optimisation to allow the resource to be set to null
			// without throwing away the cache so we don't
			// endlessly create & destroy temporary resources.
			custom_resource->is_null = true;
			return;
		}
		custom_resource->is_null = false;
        if (original_metadata) {
            custom_resource->match_format = original_metadata->format;
            custom_resource->match_dhash = original_metadata->dhash;
            custom_resource->match_confidence = original_metadata->confidence;
            custom_resource->match_dhash_set = original_metadata->dhash_set;
            custom_resource->match_format_valid = original_metadata->format_valid;
        }

		// If we are passed our own resource (might happen if the
		// resource is used directly in the run() function, or if
		// someone assigned a resource to itself), don't needlessly
		// AddRef() and Release(), and definitely don't Release()
		// before AddRef()
		if (custom_resource->view != view) {
			custom_resource->InvalidateAliasMetadata();
			if (custom_resource->view)
				custom_resource->view->Release();
			custom_resource->view = view;
			if (custom_resource->view)
				custom_resource->view->AddRef();
		}

		if (custom_resource->resource != res) {
			custom_resource->InvalidateAliasMetadata();
			if (custom_resource->resource)
				custom_resource->resource->Release();
			custom_resource->resource = res;
			custom_resource->device = state->mOrigDevice1;
			if (custom_resource->resource)
				custom_resource->resource->AddRef();
		}
		break;
	}
	case ResourceCopyTargetType::THIS_RESOURCE:
		if (state->this_target && state->this_target->type == ResourceCopyTargetType::THIS_RESOURCE)
                return;
            if (state->this_target)
			return state->this_target->SetResource(state, res, view, stride, offset, format, buf_size, size_is_length, original_metadata);

		if (state->resource) {
			if (*state->resource)
				(*state->resource)->Release();
			*state->resource = res;
			break;
		}

		COMMAND_LIST_LOG(state, "  \"this\" target cannot be set outside of a checktextureoverride or indirect draw call context\n");
		break;

	case ResourceCopyTargetType::INI_PARAMS:
	case ResourceCopyTargetType::SWAP_CHAIN:
	case ResourceCopyTargetType::FAKE_SWAP_CHAIN:
	case ResourceCopyTargetType::CPU:
		// Only way we could "set" a resource to the (fake) back buffer is by
		// copying to it. Might implement overwrites later, but no
		// pressing need. To write something to the back buffer, assign
		// it as a render target instead.
		//
		// We can't set values on the CPU directly from here, since the
		// values won't have finished transferring yet. These will be
		// set from elsewhere.
		break;
	}
}

D3D11_BIND_FLAG ResourceCopyTarget::BindFlags(CommandListState *state, D3D11_RESOURCE_MISC_FLAG *misc_flags)
{
	switch(type) {
		case ResourceCopyTargetType::CONSTANT_BUFFER:
			return D3D11_BIND_CONSTANT_BUFFER;
		case ResourceCopyTargetType::SHADER_RESOURCE:
			return D3D11_BIND_SHADER_RESOURCE;
		case ResourceCopyTargetType::VERTEX_BUFFER:
			return D3D11_BIND_VERTEX_BUFFER;
		case ResourceCopyTargetType::INDEX_BUFFER:
			return D3D11_BIND_INDEX_BUFFER;
		case ResourceCopyTargetType::STREAM_OUTPUT:
			return D3D11_BIND_STREAM_OUTPUT;
		case ResourceCopyTargetType::RENDER_TARGET:
			return D3D11_BIND_RENDER_TARGET;
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
			return D3D11_BIND_DEPTH_STENCIL;
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			return D3D11_BIND_UNORDERED_ACCESS;
		case ResourceCopyTargetType::CUSTOM_RESOURCE:
		case ResourceCopyTargetType::POOL:
		{
			CustomResource* custom_resource = GetCustomResource(nullptr);
			if (!custom_resource) return static_cast<D3D11_BIND_FLAG>(0);
			if (misc_flags)
				*misc_flags = custom_resource->misc_flags;
			return custom_resource->bind_flags;
		}
		case ResourceCopyTargetType::THIS_RESOURCE:
			if (state) {
				if (state->this_target && state->this_target->type == ResourceCopyTargetType::THIS_RESOURCE)
                return static_cast<D3D11_BIND_FLAG>(0);
            if (state->this_target)
					return state->this_target->BindFlags(state);

				if (state->call_info && state->call_info->indirect_buffer) {
					if (misc_flags)
						*misc_flags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
					// No bind flags required, but a common scenario would be copying
					// from a resource with D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS
					// that will need to be cleared out if we have neither SRV or UAV
					// set, which is handled in RecreateCompatibleBuffer()
					return (D3D11_BIND_FLAG)0;
				}
			}
			// Bind flags are unknown since this cannot be resolved
			// until runtime:
			return (D3D11_BIND_FLAG)0;
		case ResourceCopyTargetType::INI_PARAMS:
		case ResourceCopyTargetType::SWAP_CHAIN:
		case ResourceCopyTargetType::CPU:
			// N/A since swap chain can't be set as a destination
			return (D3D11_BIND_FLAG)0;
	}

	// Shouldn't happen. No return value makes sense, so raise an exception
	throw(std::range_error("Bad 3DMigoto ResourceCopyTarget"));
}

void FindTextureOverridesForBoundResource(ResourceCopyTargetType type, ID3D11Resource* resource,
		HackerContext* hacker_context, UINT stride, UINT offset, DXGI_FORMAT format,
		DrawCallInfo* call_info, TextureOverrideMatches* matches)
{
	if (!resource || !matches)
		return;

	// For vertex and index buffers the game may pack multiple meshes into
	// one buffer and bind them at different offsets. In that case the base
	// resource hash alone is not enough - we must use the same region data hash
	// that IASetVertexBuffers / IASetIndexBuffer computed and stored in
	// mCurrentVertexBuffers[] /mCurrentIndexBuffer, and that the hunting overlay displays.
	// That way the hash the user copies from the overlay matches the one looked up
	// here, and ini `CheckTextureOverride` triggers [TextureOverride] sections correctly.
	if (G->track_region_hashes)
	{
		// Region hashing is only applicable to vertex/index buffers where offsets define subregions of a shared resource.
		UINT region_offset = 0, region_size = 0;
		switch (type) {
			case ResourceCopyTargetType::VERTEX_BUFFER:
				region_offset = GetVertexBufferRegionOffset(stride, call_info, offset);
				region_size = GetVertexBufferRegionSize(stride, call_info);
				break;

			case ResourceCopyTargetType::INDEX_BUFFER:
				region_offset = GetIndexBufferRegionOffset(format, call_info, offset);
				region_size = GetIndexBufferRegionSize(format, call_info);
				break;
		}

		// Originally, 3dmigoto has 2 methods of TextureOverride matching:
		// 1. Hash Matching - prefilter by hash, filter by call_info: stored in G->mTextureOverrideMap (hash -> vector<TextureOverride>).
		// 2. Fuzzy Matching - prefilter by match options, filter by call_info: stored in G->mFuzzyTextureOverrides (set<FuzzyMatchResourceDesc, FuzzyMatchResourceDescLess>).
		// Those methods cannot be used for SAME TextureOverride - if hash is defined, fuzzy match options will be ignored by INI parser.
		if (!region_size)
		{
			// Resource isn't index or vertex buffer, or region size cannot be computed.
			// Fallback to original behavior.
			// Run Hash Matching and Fuzzy Matching.
			find_texture_overrides_for_retained_resource(resource, matches, call_info);
		}
		else
		{
			// For region hashes we need another method - prefilter by call_info, filter by hash.
			// This path has higher CPU cost than Hash Matching, but it's still WAY cheaper than to region-hash every IB or VB.

			// Prefilter TextureOverride sections from G->mTextureOverrideMap by call_info.
			TextureOverrideFuzzyMatches* draw_info_matches = get_fuzzy_matches_by_draw_info(call_info);

			uint32_t region_hash = 0;

			// Filter prefiltering results by hash.
			if (draw_info_matches) {
				Profiling::State profiling_state;
				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::start(&profiling_state);

				// Calculate region hash.
				region_hash = GetRegionHash(hacker_context, (ID3D11Buffer*)resource, region_offset, region_size);

				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::end(&profiling_state, &Profiling::region_tracking_overhead);

				// Run Hash Matching.
				if (region_hash) {
					// By region hash.
					find_texture_overrides_by_hash_from_fuzzy_matches(region_hash, draw_info_matches, matches, call_info);
				} else {
					// By full resource hash.
					find_texture_overrides_for_resource_by_hash_from_fuzzy_matches(resource, draw_info_matches, matches, call_info);
				}
			}

			// Fuzzy candidates depend on the resource description, not the
			// selected region. Reuse only the cache's fuzzy list here; exact
			// matching above uses region_hash, not the cached whole-resource hash.
			find_fuzzy_texture_overrides_for_resource(resource, matches, call_info);
		}
	}
	else
	{
		find_texture_overrides_for_retained_resource(resource, matches, call_info);
	}
}

void ResourceCopyTarget::FindTextureOverrides(CommandListState *state, bool *resource_found, TextureOverrideMatches *matches)
{
	ID3D11View *view = NULL;
	UINT stride = 0, offset = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

	ID3D11Resource* resource = GetResource(state, &view, &stride, &offset, &format, NULL);

	if (resource_found)
		*resource_found = !!resource;

	if (!resource)
		return;

	FindTextureOverridesForBoundResource(this->type, resource, state->mHackerContext,
		stride, offset, format, state->call_info, matches);

	resource->Release();
	if (view)
		view->Release();
}

float ResourceCopyTarget::GetResourceTOCandidate(CommandListState* state)
{
    if (!state)
        return 0;
    CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
    if (type == ResourceCopyTargetType::THIS_RESOURCE && state->this_target &&
        state->this_target->type != ResourceCopyTargetType::THIS_RESOURCE)
        return state->this_target->GetResourceTOCandidate(state);
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceTOCandidate);
    if (G->mTextureOverrideMap.empty() && G->mFuzzyTextureOverrides.empty())
        return 0;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    resource.Attach(GetResource(state, view.GetAddressOf(), nullptr, nullptr, nullptr, nullptr));
    // A whole-buffer hash cannot exclude a match against a selected region.
    // Return a conservative candidate instead of reading back/hashing data.
    const bool region_possible = G->track_region_hashes &&
        (type == ResourceCopyTargetType::VERTEX_BUFFER || type == ResourceCopyTargetType::INDEX_BUFFER);
    return HasTextureOverrideCandidate(resource.Get(), state->call_info, region_possible);
}

float ResourceCopyTarget::GetResourceId(CommandListState* state)
{
	ID3D11View* view = nullptr;

	ID3D11Resource* resource = GetResource(state, &view, nullptr, nullptr, nullptr, nullptr);

	if (!resource)
		return 0.0f;

	// Hash 64-bit pointer to mix bits
	uint64_t hash = HashPointer(resource);
	resource->Release();
	if (view)
		view->Release();

	// Encode 64-bit hash as float30 to preserve as much precision as possible at low cost.
	return EncodeFloat30((uint32_t)hash);
}

float ResourceCopyTarget::GetPoolId()
{
	CustomResourcePool* pool = custom_resource_pool;

	if (!pool)
		return 0.0f;

	// Hash 64-bit pointer to mix bits
	uint64_t hash = HashPointer(pool->ResolvePool());

	// Encode 64-bit hash as float30 to preserve as much precision as possible at low cost.
	return EncodeFloat30((uint32_t)hash);
}

float ResourceCopyTarget::GetResolvedResourceProperty(CommandListState* state,
    float (ResourceCopyTarget::*getter)(CommandListState*))
{
    // Bind only this invocation; parsed targets remain reusable and immutable.
    ResourceCopyTarget resolved = *this;
    resolved.SetCustomResource(GetCustomResource(state));
    resolved.custom_resource_pool = nullptr;
    resolved.pool_dynamic_index_expression.reset();
    return (resolved.*getter)(state);
}

float ResourceCopyTarget::GetResourceStride(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceStride);

	switch (type) {
		case ResourceCopyTargetType::CUSTOM_RESOURCE:
		{
			if (auto custom_resource = GetCustomResource(state)) {
				const auto stride = ResourcePropertyResult::DeclaredStride(custom_resource->override_stride, custom_resource->override_format);
				if (stride != UINT32_MAX)
					return static_cast<float>(static_cast<int32_t>(stride));
			} else {
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			}
			break;
		}
		case ResourceCopyTargetType::CONSTANT_BUFFER:
		{
			// Constant Buffers have fixed stride of 16 bytes (4 x 32-bit values).
			return ResourcePropertyResult::ConstantBufferStride;
		}
	}

	ID3D11View* view = nullptr;
	UINT stride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

	ID3D11Resource* resource = GetResource(state, &view, &stride, nullptr, &format, nullptr);

	float ret = ResourcePropertyResult::UNKNOWN;

	if (!resource) {
		ret = ResourcePropertyResult::RESOURCE_NOT_FOUND;
	} else {
		if (stride != 0) {
			ret = (float)stride;
		} else {
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			resource->GetType(&dimension);

			if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
				ret = ResourcePropertyResult::NOT_A_BUFFER;
			} else {
				auto buf = static_cast<ID3D11Buffer*>(resource);

				D3D11_BUFFER_DESC desc;
				buf->GetDesc(&desc);

				if (desc.StructureByteStride != 0)
					ret = (float)desc.StructureByteStride;
			}
		}

		resource->Release();
	}

	if (view)
		view->Release();

	return ret;
}

float ResourceCopyTarget::GetResourceFormat(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceFormat);

    if (type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
        const auto* custom = GetCustomResource(state);
        if (!custom)
            return ResourcePropertyResult::RESOURCE_NOT_FOUND;
        if (custom->override_format != static_cast<DXGI_FORMAT>(-1) && custom->override_format != DXGI_FORMAT_UNKNOWN)
            return static_cast<float>(custom->override_format);
        if (custom->format != DXGI_FORMAT_UNKNOWN)
            return static_cast<float>(custom->format);
    }
    if (!state || !state->mOrigDevice1 || !state->mOrigContext1)
        return ResourcePropertyResult::RESOURCE_NOT_FOUND;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D11View* acquired_view = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    resource.Attach(GetResource(state, &acquired_view, nullptr, nullptr, &format, nullptr));
    view.Attach(acquired_view);
    if (!resource)
        return ResourcePropertyResult::RESOURCE_NOT_FOUND;
    if (format == DXGI_FORMAT_UNKNOWN && view)
        format = GetViewInfo(type, view.Get()).format;
    if (format == DXGI_FORMAT_UNKNOWN) {
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dimension);
        format = GetTextureFormat(resource.Get(), dimension);
    }
    return format == DXGI_FORMAT_UNKNOWN ? ResourcePropertyResult::UNKNOWN : static_cast<float>(format);
}

static float GetResourceExtent(ID3D11Resource* resource, bool height)
{
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    switch (dimension) {
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC desc = {};
        static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
        return height ? 1.0f : static_cast<float>(desc.Width);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC desc = {};
        static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
        return static_cast<float>(height ? desc.Height : desc.Width);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC desc = {};
        static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
        return static_cast<float>(height ? desc.Height : desc.Width);
    }
    default:
        return ResourcePropertyResult::NOT_A_TEXTURE;
    }
}

float ResourceCopyTarget::GetResourceWidth(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceWidth);

    if (type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
        const auto* custom = GetCustomResource(state);
        if (!custom)
            return ResourcePropertyResult::RESOURCE_NOT_FOUND;
        if (custom->override_width != -1)
            return static_cast<float>(custom->override_width);
    }
    if (!state || !state->mOrigDevice1 || !state->mOrigContext1)
        return ResourcePropertyResult::RESOURCE_NOT_FOUND;
    ID3D11View* acquired_view = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    resource.Attach(GetResource(state, &acquired_view, nullptr, nullptr, nullptr, nullptr));
    view.Attach(acquired_view);
    return resource ? GetResourceExtent(resource.Get(), false) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
}

float ResourceCopyTarget::GetResourceHeight(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceHeight);

    if (type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
        const auto* custom = GetCustomResource(state);
        if (!custom)
            return ResourcePropertyResult::RESOURCE_NOT_FOUND;
        if (custom->override_height != -1)
            return static_cast<float>(custom->override_height);
    }
    if (!state || !state->mOrigDevice1 || !state->mOrigContext1)
        return ResourcePropertyResult::RESOURCE_NOT_FOUND;
    ID3D11View* acquired_view = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    resource.Attach(GetResource(state, &acquired_view, nullptr, nullptr, nullptr, nullptr));
    view.Attach(acquired_view);
    return resource ? GetResourceExtent(resource.Get(), true) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
}

static float GetTextureArrayOrMips(ID3D11Resource* resource, bool mips)
{
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    switch (dimension) {
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC desc = {};
        static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
        return static_cast<float>(mips ? desc.MipLevels : desc.ArraySize);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC desc = {};
        static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
        return static_cast<float>(mips ? desc.MipLevels : desc.ArraySize);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        if (!mips)
            return ResourcePropertyResult::NOT_A_TEXTURE;
        D3D11_TEXTURE3D_DESC desc = {};
        static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
        return static_cast<float>(desc.MipLevels);
    }
    default:
        return ResourcePropertyResult::NOT_A_TEXTURE;
    }
}

float ResourceCopyTarget::GetResourceArray(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceArray);

    if (type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
        const auto* custom = GetCustomResource(state);
        if (!custom)
            return ResourcePropertyResult::RESOURCE_NOT_FOUND;
        if (custom->override_array != -1)
            return static_cast<float>(custom->override_array);
    }
    if (!state || !state->mOrigDevice1 || !state->mOrigContext1)
        return ResourcePropertyResult::RESOURCE_NOT_FOUND;
    ID3D11View* acquired_view = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    resource.Attach(GetResource(state, &acquired_view, nullptr, nullptr, nullptr, nullptr));
    view.Attach(acquired_view);
    return resource ? GetTextureArrayOrMips(resource.Get(), false) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
}

float ResourceCopyTarget::GetResourceMips(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceMips);

    if (type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
        const auto* custom = GetCustomResource(state);
        if (!custom)
            return ResourcePropertyResult::RESOURCE_NOT_FOUND;
        if (custom->override_mips != -1)
            return static_cast<float>(custom->override_mips);
    }
    if (!state || !state->mOrigDevice1 || !state->mOrigContext1)
        return ResourcePropertyResult::RESOURCE_NOT_FOUND;
    ID3D11View* acquired_view = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    resource.Attach(GetResource(state, &acquired_view, nullptr, nullptr, nullptr, nullptr));
    view.Attach(acquired_view);
    return resource ? GetTextureArrayOrMips(resource.Get(), true) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
}

float ResourceCopyTarget::GetResourceHammingDistance(CommandListState* state)
{
    if (!state || !state->mHackerDevice || !state->mOrigDevice1 || !state->mOrigContext1)
        return ResourcePropertyResult::RESOURCE_NOT_FOUND;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    ID3D11View* acquired_view = nullptr;
    resource.Attach(GetResource(state, &acquired_view, nullptr, nullptr, nullptr, nullptr));
    view.Attach(acquired_view);
    if (!resource) return ResourcePropertyResult::RESOURCE_NOT_FOUND;

    uint64_t hash = 0;
    UINT prefer_mip_size;
    bool allow_rehash;
    {
        CriticalSectionGuard(&G->mCriticalSection);
        prefer_mip_size = static_cast<UINT>((std::max)(0, G->dhash_mip_size));
        allow_rehash = G->dhash_allow_rehash;
    }
    if (!GetDhash(state->mHackerContext, resource.Get(), prefer_mip_size,
        allow_rehash, hash, view.Get())) return ResourcePropertyResult::UNKNOWN;
    if (member_args[0].filter) {
        CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
        const auto& metadata = member_args[0].filter->Resolve().metadata;
        return metadata.dhash_set ? static_cast<float>(HammingDistance(metadata.dhash, hash)) :
            ResourcePropertyResult::UNKNOWN;
    }
    if (!member_args[0].resource) return ResourcePropertyResult::UNKNOWN;
    // Parsed resource arguments are shared immutable syntax. Resolve this
    // invocation's local copy once, without retaining a runtime pool selection.
    ResourceCopyTarget reference = *member_args[0].resource;
    const auto* custom = reference.GetCustomResource(state);
    if (!custom) return ResourcePropertyResult::UNKNOWN;
    const uint64_t reference_hash = custom->match_dhash;
    return static_cast<float>(HammingDistance(reference_hash, hash));
}

D3D11_BIND_FLAG ResourceCopyTarget::GetResourceBindFlags(CommandListState* state)
{
    if (type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
        const auto* custom = GetCustomResource(state);
        return custom ? custom->bind_flags : static_cast<D3D11_BIND_FLAG>(0);
    }
    if (!state || !state->mOrigDevice1 || !state->mOrigContext1)
        return static_cast<D3D11_BIND_FLAG>(0);
    ID3D11View* acquired_view = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    resource.Attach(GetResource(state, &acquired_view, nullptr, nullptr, nullptr, nullptr));
    view.Attach(acquired_view);
    if (!resource)
        return static_cast<D3D11_BIND_FLAG>(0);
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    switch (dimension) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
        D3D11_BUFFER_DESC desc = {};
        static_cast<ID3D11Buffer*>(resource.Get())->GetDesc(&desc);
        return static_cast<D3D11_BIND_FLAG>(desc.BindFlags);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC desc = {};
        static_cast<ID3D11Texture1D*>(resource.Get())->GetDesc(&desc);
        return static_cast<D3D11_BIND_FLAG>(desc.BindFlags);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC desc = {};
        static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&desc);
        return static_cast<D3D11_BIND_FLAG>(desc.BindFlags);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC desc = {};
        static_cast<ID3D11Texture3D*>(resource.Get())->GetDesc(&desc);
        return static_cast<D3D11_BIND_FLAG>(desc.BindFlags);
    }
    default:
        return static_cast<D3D11_BIND_FLAG>(0);
    }
}

float ResourceCopyTarget::GetResourceSize(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceSize);

	if (type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		if (auto custom_resource = GetCustomResource(state)) {
			if (custom_resource->buf_size > 0)
				return (float)custom_resource->buf_size;
		} else {
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		}
	}

	ID3D11View* view = nullptr;
	UINT size = 0;

	ID3D11Resource* resource = GetResource(state, &view, nullptr, nullptr, nullptr, &size);

	float ret = ResourcePropertyResult::UNKNOWN;

	if (!resource) {
		ret = ResourcePropertyResult::RESOURCE_NOT_FOUND;
	} else {
		if (size > 0) {
			ret = (float)size;
		} else {
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			resource->GetType(&dimension);

			if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
				ret = ResourcePropertyResult::NOT_A_BUFFER;
			} else {
				auto buf = static_cast<ID3D11Buffer*>(resource);

				D3D11_BUFFER_DESC desc;
				buf->GetDesc(&desc);

				ret = ResourcePropertyResult::BufferSize(desc.ByteWidth);
			}
		}

		resource->Release();
	}

	if (view)
		view->Release();

	return ret;
}

float ResourceCopyTarget::GetResourceOffset(CommandListState* state)
{

	ID3D11View* view = nullptr;
	UINT stride = 0, offset = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

	ID3D11Resource* resource = GetResource(state, &view, &stride, &offset, &format, nullptr);

	float ret = ResourcePropertyResult::UNKNOWN;

	if (!resource) {
		ret = ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	else {

		D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		resource->GetType(&dimension);

		if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
			ret = ResourcePropertyResult::NOT_A_BUFFER;
		}
		else {
			auto buf = static_cast<ID3D11Buffer*>(resource);

			switch (this->type) {
			case ResourceCopyTargetType::VERTEX_BUFFER:
				ret = (float)GetVertexBufferRegionOffset(stride, state->call_info, offset);
				break;

			case ResourceCopyTargetType::INDEX_BUFFER:
				ret = (float)GetIndexBufferRegionOffset(format, state->call_info, offset);
				break;

			case ResourceCopyTargetType::CONSTANT_BUFFER:
				ret = (float)offset;
				break;
			}
		}
		resource->Release();
	}

	if (view)
		view->Release();

	return ret;
}

float ResourceCopyTarget::GetResourceRegionHash(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceRegionHash);

	ID3D11View* view = nullptr;
	UINT stride = 0, offset = 0, size = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

	ID3D11Resource* resource = GetResource(state, &view, &stride, &offset, &format, &size);

	float ret = ResourcePropertyResult::UNKNOWN;

	if (!resource) {
		ret = ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	else {
		D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		resource->GetType(&dimension);

		if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
			ret = ResourcePropertyResult::NOT_A_BUFFER;
		}
		else {
			auto buf = static_cast<ID3D11Buffer*>(resource);

			UINT region_offset = 0;

			switch (this->type) {
			case ResourceCopyTargetType::VERTEX_BUFFER:
				region_offset = GetVertexBufferRegionOffset(stride, state->call_info, offset);
				break;

			case ResourceCopyTargetType::INDEX_BUFFER:
				region_offset = GetIndexBufferRegionOffset(format, state->call_info, offset);
				break;

			case ResourceCopyTargetType::CONSTANT_BUFFER:
				region_offset = offset;
				break;
			}

			const double relative_offset = member_args[0].GetValue(state);
			const double region_size = member_args[1].GetValue(state);
			if (std::isfinite(relative_offset) && std::isfinite(region_size) &&
				relative_offset >= 0 && relative_offset <= UINT_MAX - region_offset &&
				region_size > 0 && region_size <= UINT_MAX) {
				region_offset += static_cast<UINT>(relative_offset);
				const uint32_t region_hash = GetRegionHash(state->mHackerContext, buf,
					region_offset, static_cast<UINT>(region_size), GetCustomResource(state));
				if (region_hash)
					ret = EncodeFloat30(HashUnsigned32(region_hash));
			}

			//LogOverlay(LOG_INFO, "^- hash=%08lx offset=%d (arg0=%d) size=%d (arg1=%d)\n", region_hash, region_offset, (UINT)member_args[0].GetValue(), region_size, (UINT)member_args[1].GetValue());
		}

		resource->Release();
	}

	if (view)
		view->Release();

	return ret;
}

float ResourceCopyTarget::GetResourceSpatialHash(CommandListState* state)
{
    if (NeedsResourceResolution())
        return GetResolvedResourceProperty(state, &ResourceCopyTarget::GetResourceSpatialHash);

	ID3D11View* view = nullptr;
	UINT stride = 0, offset = 0, size = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

	ID3D11Resource* resource = GetResource(state, &view, &stride, &offset, &format, &size);

	float ret = ResourcePropertyResult::UNKNOWN;

	if (!resource) {
		ret = ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	else {
		D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		resource->GetType(&dimension);

		if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
			ret = ResourcePropertyResult::NOT_A_BUFFER;
		}
		else {
			auto buf = static_cast<ID3D11Buffer*>(resource);

			UINT region_offset = 0;

			switch (this->type) {
			case ResourceCopyTargetType::VERTEX_BUFFER:
				region_offset = GetVertexBufferRegionOffset(stride, state->call_info, offset);
				break;

			case ResourceCopyTargetType::INDEX_BUFFER:
				region_offset = GetIndexBufferRegionOffset(format, state->call_info, offset);
				break;

			case ResourceCopyTargetType::CONSTANT_BUFFER:
				region_offset = offset;
				break;
			}

            const double x = member_args[0].GetValue(state);
            const double y = member_args[1].GetValue(state);
            const double z = member_args[2].GetValue(state);
            const float cell_size = member_args[3].GetValue(state);
            // Public arguments count float32 elements; the cache helper takes
            // bytes. Keep the CB/VB/IB region base in bytes and convert once.
            const double maximum = (UINT_MAX - region_offset) / sizeof(float);
            if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
                x >= 0 && y >= 0 && z >= 0 && x <= maximum && y <= maximum && z <= maximum) {
                uint32_t spatial_hash = 0;
                if (TryGetSpatialHash(state->mHackerContext, buf,
                    region_offset + static_cast<UINT>(x) * sizeof(float), region_offset + static_cast<UINT>(y) * sizeof(float),
                    region_offset + static_cast<UINT>(z) * sizeof(float), cell_size, spatial_hash, GetCustomResource(state)))
                    ret = BitCastToFloat(spatial_hash);
            }

			//LogOverlay(LOG_INFO, "GetResourceSpatialHash hash=%08lx x=%.3f y=%.3f z=%.3f\n", spatial_hash, member_args[0].GetValue(), member_args[1].GetValue(), member_args[2].GetValue());
		}

		resource->Release();
	}

	if (view)
		view->Release();

	return ret;
}

float ResourceCopyTarget::GetPoolElementLastFrame(CommandListState* state)
{
	if (!custom_resource_pool)
		return -1.0f;
	float id;
	if (pool_index_is_static)
		id = pool_static_index;
	else if (pool_dynamic_index_expression && state)
		id = pool_dynamic_index_expression->evaluate(state);
	else
		return -1.0f;
	unsigned frame;
	if (!custom_resource_pool->GetLastUpdateFrame(id, false, &frame))
		return custom_resource_pool->UsesMissingTemplate(id, false) ? 0.0f : -1.0f;
	return static_cast<float>(frame);
}

static bool IsConversionToStructuredBufferRequired(ID3D11View *view, UINT stride,
		UINT offset, DXGI_FORMAT format, D3D11_BIND_FLAG bind_flags)
{
	// If we are copying a vertex buffer into a shader resource we need to
	// convert it into a structured buffer, which requires a flag set when
	// creating the new resource as well as changes in the view.
	//
	// This function tries to detect this situation without explicitly
	// checking that the source was a vertex buffer - that way, similar
	// situations should work as well, such as when using an intermediate
	// resource.

	// If we are copying from a resource that had a view we will use it's
	// description to work out what we need to do (or we will, once I write
	// that code)
	if (view)
		return false;

	// If we know the format there's no need to be structured
	if (format != DXGI_FORMAT_UNKNOWN)
		return false;

	// We need to know the stride to be structured:
	if (stride == 0)
		return false;

	// Structured buffers only make sense for certain views:
	return !!(bind_flags & (D3D11_BIND_SHADER_RESOURCE |
			D3D11_BIND_RENDER_TARGET |
			D3D11_BIND_DEPTH_STENCIL |
			D3D11_BIND_UNORDERED_ACCESS));
}

static ID3D11Buffer *RecreateCompatibleBuffer(
		const wstring *ini_line,
		ResourceCopyTarget *src, // May be NULL
		ResourceCopyTarget *dst, // May be NULL
		ID3D11Buffer *src_resource,
		ID3D11Buffer *dst_resource,
		ResourcePool *resource_pool,
		ID3D11View *src_view,
		D3D11_BIND_FLAG bind_flags,
		D3D11_RESOURCE_MISC_FLAG misc_flags,
		CommandListState *state,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT *buf_src_size,
		UINT *buf_dst_size)
{
	D3D11_BUFFER_DESC new_desc;
	ID3D11Buffer *buffer = NULL;
	UINT dst_size;

	src_resource->GetDesc(&new_desc);
	new_desc.BindFlags = bind_flags;
	// We reuse the misc flags from the source, which has worked fairly
	// well for the most part with maybe one or two exceptions. We can
	// always clear incompatible flags and allow an override if necessary:
	new_desc.MiscFlags = new_desc.MiscFlags | misc_flags;

	// Raw view misc flag can only be used with SRVs or UAVs
	if (!(new_desc.BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)))
		new_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;

	if (dst && dst->type == ResourceCopyTargetType::CPU) {
		new_desc.Usage = D3D11_USAGE_STAGING;
		new_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	} else {
		new_desc.Usage = D3D11_USAGE_DEFAULT;
		new_desc.CPUAccessFlags = 0;
	}

	const bool explicit_region = src && src->evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_REGION;
	if (explicit_region) {
		*buf_dst_size = (std::min)(*buf_src_size, new_desc.ByteWidth);
		*buf_src_size = new_desc.ByteWidth;
		new_desc.ByteWidth = *buf_dst_size;
	}

	if (bind_flags & D3D11_BIND_CONSTANT_BUFFER || (src && src->type == ResourceCopyTargetType::CONSTANT_BUFFER)) {
		// Constant buffers created via SetConstantBuffer1 may have region size specified (derived from NumConstants).
		// So we'll use source CB size whenever it's available, since other data is irrelevant for current shader call.
		if (src && src->type == ResourceCopyTargetType::CONSTANT_BUFFER && !explicit_region) {
			if (*buf_src_size) {
				*buf_dst_size = *buf_src_size;      // Set DST CB size to "visible region" size
				*buf_src_size = new_desc.ByteWidth; // Set SRC CB size to its actual size
				new_desc.ByteWidth = *buf_dst_size; // Set DST DESC size to "visible region" size
			}
		}

		if (bind_flags & D3D11_BIND_CONSTANT_BUFFER) {
			// Constant buffers have additional limitations. The size must
			// be a multiple of 16, so round up if necessary, and it cannot
			// be larger than 4096 x 4 component x 4 byte constants.
			dst_size = (new_desc.ByteWidth + 15) & ~0xf;
			dst_size = std::min(dst_size, static_cast<UINT>(D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u));

			// Constant buffers cannot be structured, so clear that flag:
			new_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            // A CB is no longer structured; getters must not expose the
            // source structure's element stride from the new descriptor.
            new_desc.StructureByteStride = 0;

			// If the size of the new resource doesn't match the old or
			// there is an offset we will have to perform a region copy
			// instead of a regular copy:
			if (offset || dst_size != new_desc.ByteWidth) {
				// It might be temping to take the offset into account
				// here and make the buffer only as large as it need to
				// be, but it's possible that the source offset might
				// change much more often than the source buffer (just
				// a guess), which could potentially lead us to
				// constantly recreating the destination buffer.

				// Note down the size of the source and destination:
				*buf_dst_size = dst_size;
				new_desc.ByteWidth = dst_size;
			}
		}
	} else if (!(new_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) &&
        IsConversionToStructuredBufferRequired(src_view, stride, offset, format, bind_flags)) {
        // Raw and structured representations are mutually exclusive. A raw
        // source already supplies its representation, even without a cached
        // view or typed format; do not infer a structured destination.
		new_desc.MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		new_desc.StructureByteStride = stride;

		// A structured buffer needs to be a multiple of it's stride,
		// which may not be the case if we're converting a buffer to
		// one. Round it down:
		dst_size = new_desc.ByteWidth / stride * stride;
		// For now always using the region copy if there's an offset.
		// We might not need to do that if the offset is aligned to the
		// stride (although we would need to recreate the view every
		// time it changed), but for now it seems safest to use the
		// region copy method whenever there is an offset:
		if (offset || dst_size != new_desc.ByteWidth) {
			*buf_dst_size = dst_size;
			new_desc.ByteWidth = dst_size;
		}
	} else if (!src_view && offset) {
		// No source view but we do have an offset - use the region
		// copy to knock out the offset. We can probably assume the
		// original resource met all the size and alignment
		// constraints, so we shouldn't need to resize it.
		*buf_dst_size = new_desc.ByteWidth;
	}

	CustomResource* dst_custom_resource = dst && dst->type == ResourceCopyTargetType::CUSTOM_RESOURCE ?
		dst->GetCustomResource(state, true) : nullptr;
	const UINT destination_bind_flags = dst_custom_resource && dst_custom_resource->override_bind_flags != CustomResourceBindFlags::INVALID ?
		static_cast<UINT>(dst_custom_resource->override_bind_flags) : new_desc.BindFlags;
	// Structured shader output can be copied into geometry buffers, but the
	// destination cannot inherit the structured storage flag from that output.
	// Apply explicit resource overrides afterwards so they still take precedence.
	if ((destination_bind_flags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_STREAM_OUTPUT)) &&
		!(misc_flags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED))
		new_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	if (dst_custom_resource)
		dst_custom_resource->OverrideBufferDesc(&new_desc);
	// GetDesc clears the physical stride of non-structured buffers. The INI
	// stride still determines the byte width above and the published metadata.
	if (!(new_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED))
		new_desc.StructureByteStride = 0;

	return GetResourceFromPool<ID3D11Buffer, D3D11_BUFFER_DESC, &ID3D11Device::CreateBuffer>
		(ini_line, src_resource, dst_resource, resource_pool, state, &new_desc);
}

static DXGI_FORMAT MakeTypeless(DXGI_FORMAT fmt)
{
	switch(fmt)
	{
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_UINT:
		case DXGI_FORMAT_R32G32B32A32_SINT:
			return DXGI_FORMAT_R32G32B32A32_TYPELESS;

		case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R32G32B32_UINT:
		case DXGI_FORMAT_R32G32B32_SINT:
			return DXGI_FORMAT_R32G32B32_TYPELESS;

		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_UINT:
		case DXGI_FORMAT_R16G16B16A16_SNORM:
		case DXGI_FORMAT_R16G16B16A16_SINT:
			return DXGI_FORMAT_R16G16B16A16_TYPELESS;

		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32_UINT:
		case DXGI_FORMAT_R32G32_SINT:
			return DXGI_FORMAT_R32G32_TYPELESS;

		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
			return DXGI_FORMAT_R32G8X24_TYPELESS;

		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_UINT:
			return DXGI_FORMAT_R10G10B10A2_TYPELESS;

		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UINT:
		case DXGI_FORMAT_R8G8B8A8_SNORM:
		case DXGI_FORMAT_R8G8B8A8_SINT:
			return DXGI_FORMAT_R8G8B8A8_TYPELESS;

		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16_UINT:
		case DXGI_FORMAT_R16G16_SNORM:
		case DXGI_FORMAT_R16G16_SINT:
			return DXGI_FORMAT_R16G16_TYPELESS;

		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_UINT:
		case DXGI_FORMAT_R32_SINT:
			return DXGI_FORMAT_R32_TYPELESS;

		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return DXGI_FORMAT_R24G8_TYPELESS;

		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8_UINT:
		case DXGI_FORMAT_R8G8_SNORM:
		case DXGI_FORMAT_R8G8_SINT:
			return DXGI_FORMAT_R8G8_TYPELESS;

		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_UINT:
		case DXGI_FORMAT_R16_SNORM:
		case DXGI_FORMAT_R16_SINT:
			return DXGI_FORMAT_R16_TYPELESS;

		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8_UINT:
		case DXGI_FORMAT_R8_SNORM:
		case DXGI_FORMAT_R8_SINT:
			return DXGI_FORMAT_R8_TYPELESS;

		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
			return DXGI_FORMAT_BC1_TYPELESS;

		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
			return DXGI_FORMAT_BC2_TYPELESS;

		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
			return DXGI_FORMAT_BC3_TYPELESS;

		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
			return DXGI_FORMAT_BC4_TYPELESS;

		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
			return DXGI_FORMAT_BC5_TYPELESS;

		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			return DXGI_FORMAT_B8G8R8A8_TYPELESS;

		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			return DXGI_FORMAT_B8G8R8X8_TYPELESS;

		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
			return DXGI_FORMAT_BC6H_TYPELESS;

		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return DXGI_FORMAT_BC7_TYPELESS;

		case DXGI_FORMAT_R11G11B10_FLOAT:
		default:
			return fmt;
	}
}

static DXGI_FORMAT MakeDSVFormat(DXGI_FORMAT fmt)
{
	switch(fmt)
	{
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
			return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;

		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
			return DXGI_FORMAT_D32_FLOAT;

		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return DXGI_FORMAT_D24_UNORM_S8_UINT;

		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
			return DXGI_FORMAT_D16_UNORM;

		default:
			return EnsureNotTypeless(fmt);
	}
}

static DXGI_FORMAT MakeNonDSVFormat(DXGI_FORMAT fmt)
{
	// TODO: Add a keyword to return the stencil side of a combined
	// depth/stencil resource instead of the depth side
	switch(fmt)
	{
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
			return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;

		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
			return DXGI_FORMAT_R32_FLOAT;

		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;

		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
			return DXGI_FORMAT_R16_UNORM;

		default:
			return EnsureNotTypeless(fmt);
	}
}

// MSAA resolving only makes sense for Texture2D types, and the SampleDesc
// entry only exists in those. Use template specialisation so we don't have to
// duplicate the entire RecreateCompatibleTexture() routine for such a small
// difference.
template <typename DescType>
static void Texture2DDescResolveMSAA(DescType *desc) {}
template <>
void Texture2DDescResolveMSAA(D3D11_TEXTURE2D_DESC *desc)
{
	desc->SampleDesc.Count = 1;
	desc->SampleDesc.Quality = 0;
}

template <typename ResourceType,
	 typename DescType,
	HRESULT (__stdcall ID3D11Device::*CreateTexture)(THIS_
	      const DescType *pDesc,
	      const D3D11_SUBRESOURCE_DATA *pInitialData,
	      ResourceType **ppTexture)
	>
static ResourceType* RecreateCompatibleTexture(
		const wstring *ini_line,
		ResourceCopyTarget *dst, // May be NULL
		ResourceType *src_resource,
		ResourceType *dst_resource,
		ResourcePool *resource_pool,
		D3D11_BIND_FLAG bind_flags,
		CommandListState *state,
		ResourceCopyOptions options)
{
	DescType new_desc;

	src_resource->GetDesc(&new_desc);
	new_desc.BindFlags = bind_flags;

	if (dst && dst->type == ResourceCopyTargetType::CPU) {
		new_desc.Usage = D3D11_USAGE_STAGING;
		new_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	} else {
		new_desc.Usage = D3D11_USAGE_DEFAULT;
		new_desc.CPUAccessFlags = 0;
	}

	// New strategy - we make the new resources typeless whenever possible
	// and will fill the type back in in the view instead. This gives us
	// more flexibility with depth/stencil formats which need different
	// types depending on where they are bound in the pipeline. This also
	// helps with certain MSAA resources that may not be possible to create
	// if we change the type to a R*X* format.
	new_desc.Format = MakeTypeless(new_desc.Format);

	// TODO: reverse_blit might need to imply resolve_msaa:
	if (options & ResourceCopyOptions::RESOLVE_MSAA)
		Texture2DDescResolveMSAA(&new_desc);

	// XXX: Any changes needed in new_desc.MiscFlags?
	//
	// D3D11_RESOURCE_MISC_GENERATE_MIPS requires specific bind flags (both
	// shader resource AND render target must be set) and might prevent us
	// from creating the resource otherwise. Since we don't need to
	// generate mip-maps just clear it out:
	new_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;

	if (dst && dst->type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		CustomResource* dst_custom_resource = dst->GetCustomResource(state);
		dst_custom_resource->OverrideTexDesc(&new_desc);
	}

	return GetResourceFromPool<ResourceType, DescType, CreateTexture>
		(ini_line, src_resource, dst_resource, resource_pool, state, &new_desc);
}

static bool RecreateCompatibleResource(
		const wstring *ini_line,
		ResourceCopyTarget *src, // May be NULL
		ResourceCopyTarget *dst, // May be NULL
		ID3D11Resource *src_resource,
		ID3D11Resource **dst_resource,
		ResourcePool *resource_pool,
		ID3D11View *src_view,
		ID3D11View **dst_view,
		CommandListState *state,
		ResourceCopyOptions options,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT *buf_src_size,
		UINT *buf_dst_size)
{
	D3D11_RESOURCE_DIMENSION src_dimension;
	D3D11_BIND_FLAG bind_flags = (D3D11_BIND_FLAG)0;
	D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;
	ID3D11Resource *res = NULL;
	bool restore_create_mode = false;

	if (dst)
		bind_flags = dst->BindFlags(state, &misc_flags);

    {
        ResourceCreationModeScope creation_mode;

        src_resource->GetType(&src_dimension);
        switch (src_dimension) {
            case D3D11_RESOURCE_DIMENSION_BUFFER:
                res = RecreateCompatibleBuffer(ini_line, src, dst, (ID3D11Buffer*)src_resource, (ID3D11Buffer*)*dst_resource,
                    resource_pool, src_view, bind_flags, misc_flags, state, stride, offset, format, buf_src_size, buf_dst_size);
                break;
            case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
                res = RecreateCompatibleTexture<ID3D11Texture1D, D3D11_TEXTURE1D_DESC, &ID3D11Device::CreateTexture1D>
                    (ini_line, dst, (ID3D11Texture1D*)src_resource, (ID3D11Texture1D*)*dst_resource, resource_pool,
                     bind_flags, state, options);
                break;
            case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
                res = RecreateCompatibleTexture<ID3D11Texture2D, D3D11_TEXTURE2D_DESC, &ID3D11Device::CreateTexture2D>
                    (ini_line, dst, (ID3D11Texture2D*)src_resource, (ID3D11Texture2D*)*dst_resource, resource_pool,
                     bind_flags, state,options);
                break;
            case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
                res = RecreateCompatibleTexture<ID3D11Texture3D, D3D11_TEXTURE3D_DESC, &ID3D11Device::CreateTexture3D>
                    (ini_line, dst, (ID3D11Texture3D*)src_resource, (ID3D11Texture3D*)*dst_resource, resource_pool,
                     bind_flags, state, options);
                break;
        }

    }

    if (!res) return false;
    if (res == *dst_resource) {
        res->Release(); // Balance acquisition without discarding the cached view.
        return true;
    }
	if (res) {
		if (*dst_resource)
			(*dst_resource)->Release();
		if (dst_view && *dst_view)
			(*dst_view)->Release();

		*dst_resource = res;
		if (dst_view)
			*dst_view = NULL;
	}
    return true;
}

template <typename DescType>
static void FillOutBufferDescCommon(DescType *desc, UINT stride,
		UINT offset, DXGI_FORMAT format, UINT buf_src_size)
{
	// The documentation on the buffer part of the description is
	// misleading.
	//
	// There are two unions with two possible parameters each which
	// are documented in MSDN, but DX11 never uses ElementWidth
	// (which is determined by either the format, or buffer's
	// StructureByteStride), only NumElements.
	//
	// My reading of FirstElement/ElementOffset sound like they are
	// the same thing, but one is in bytes and the other is in
	// elements - only the names seem backwards compared to the
	// description in the documentation. Research suggests DX11
	// only uses multiples of the element size (since it's a union,
	// it shouldn't matter which name we use).
	//
	// XXX: At the moment we are relying on the region copy to have
	// knocked out the offset for us. We could alternatively do it
	// here (and the below should work), but we would need to
	// create a new view every time the offset changes.
	//
	// Possible TODO: Handle vertex/index buffers with "first vertex/index"
	// here? These can now be accessed via command list expression and
	// passed through ini params, so a fix can handle them that way, and
	// any change here would need careful consideration as to backwards
	// compatibility.
	if (stride) {
		// For typed buffer views, the view element size is determined by the
		// DXGI format, not by the buffer's original vertex/structure stride.
		// NumElements must therefore be computed using the format size whenever
		// a typed format is specified.
		//
		// Example:
		//   format = R32_FLOAT
		//   buffer stride = 12
		//   buffer size = 1200
		//
		// The view exposes 1200 / 4 = 300 elements, since each view element is
		// one 32-bit float.
		if (format != (DXGI_FORMAT)-1 && format != DXGI_FORMAT_UNKNOWN) {
			stride = dxgi_format_size(format);
		}
		desc->FirstElement = offset / stride;
		desc->NumElements = (buf_src_size - offset) / stride;
	} else {
		desc->FirstElement = 0;
		desc->NumElements = 1;
	}
}

static bool requires_raw_view(ID3D11Buffer *buf, DXGI_FORMAT format)
{
	D3D11_BUFFER_DESC buf_desc;

	buf->GetDesc(&buf_desc);
	if (!(buf_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS))
		return false;

	// The buffer allows raw views, but that doesn't forbid other access.
	// However, other non-structured access (structured cannot have the
	// above flag) requires us to know the data format, so if we don't know
	// the data type than raw access is the only remaining option:
	switch (format) {
		case DXGI_FORMAT_UNKNOWN:
		case DXGI_FORMAT_R32_TYPELESS:
			return true;
	}

	return false;
}

static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer* buffer,
        D3D11_SHADER_RESOURCE_VIEW_DESC* desc, UINT,
        UINT offset, UINT size, ResourceCopyOptions options)
{
    D3D11_BUFFER_DESC buffer_desc{};
    buffer->GetDesc(&buffer_desc);
    if (!(buffer_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE))
        return nullptr;

    const bool allows_raw = (buffer_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) != 0;
    const bool raw = (options & ResourceCopyOptions::RAW_VIEW) ||
        (allows_raw && (desc->Format == DXGI_FORMAT_UNKNOWN || desc->Format == DXGI_FORMAT_R32_TYPELESS));
    if (raw && !allows_raw)
        return nullptr;

    const bool structured = (buffer_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) != 0;
    if (structured && desc->Format != DXGI_FORMAT_UNKNOWN)
        return nullptr;

    // The native view's element size can differ from the INI's logical stride.
    UINT element_size = dxgi_format_size(desc->Format);
    if (raw)
        element_size = 4;
    else if (structured)
        element_size = buffer_desc.StructureByteStride;
    const UINT extent = (std::min)(size, buffer_desc.ByteWidth);
    if (!element_size || offset >= extent || extent - offset < element_size)
        return nullptr;

    if (raw) {
        desc->Format = DXGI_FORMAT_R32_TYPELESS;
        desc->ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        desc->BufferEx = {offset / element_size, (extent - offset) / element_size, D3D11_BUFFEREX_SRV_FLAG_RAW};
    } else {
        desc->ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        desc->Buffer.FirstElement = offset / element_size;
        desc->Buffer.NumElements = (extent - offset) / element_size;
    }
    return desc;
}

static D3D11_RENDER_TARGET_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer *buf,
		D3D11_RENDER_TARGET_VIEW_DESC *desc, UINT stride,
		UINT offset, UINT buf_src_size, ResourceCopyOptions options)
{
	desc->ViewDimension = D3D11_RTV_DIMENSION_BUFFER;

	FillOutBufferDescCommon<D3D11_BUFFER_RTV>(&desc->Buffer, stride, offset, desc->Format, buf_src_size);
	return desc;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer *buf,
		D3D11_UNORDERED_ACCESS_VIEW_DESC *desc, UINT stride,
		UINT offset, UINT buf_src_size, ResourceCopyOptions options)
{
	desc->ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	desc->Buffer.Flags = 0;

	if (options & ResourceCopyOptions::RAW_VIEW || requires_raw_view(buf, desc->Format)) {
		desc->Buffer.Flags |= D3D11_BUFFER_UAV_FLAG_RAW;
		desc->Format = DXGI_FORMAT_R32_TYPELESS;
		stride = 4;
	}
	// TODO Support buffer UAV flags for append and counter buffers.

	FillOutBufferDescCommon<D3D11_BUFFER_UAV>(&desc->Buffer, stride, offset, desc->Format, buf_src_size);
	return desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer *buf,
		D3D11_DEPTH_STENCIL_VIEW_DESC *desc, UINT stride,
		UINT offset, UINT buf_src_size, ResourceCopyOptions options)
{
	// Depth views don't support buffers:
	return NULL;
}


// This is a hell of a lot of duplicated code, mostly thanks to DX using
// different names for the same thing in a slightly different type, and pretty
// much all this is only needed for depth/stencil format conversions. It would
// be nice to refactor this somehow. TODO: For now we are creating a view of
// the entire resource, but it would make sense to use information from the
// source view if available instead.
static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutTex1DDesc(
		D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MostDetailedMip = 0;
		view_desc->Texture1D.MipLevels = -1;
	} else {
		view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MostDetailedMip = 0;
		view_desc->Texture1DArray.MipLevels = -1;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_RENDER_TARGET_VIEW_DESC* FillOutTex1DDesc(
		D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutTex1DDesc(
		D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutTex1DDesc(
		D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutTex2DDesc(
		D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			view_desc->TextureCube.MostDetailedMip = 0;
			view_desc->TextureCube.MipLevels = -1;
		} else {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
			view_desc->TextureCubeArray.MostDetailedMip = 0;
			view_desc->TextureCubeArray.MipLevels = -1;
			view_desc->TextureCubeArray.First2DArrayFace = 0; // FIXME: Get from original view
			view_desc->TextureCubeArray.NumCubes = resource_desc->ArraySize / 6;
		}
	} else if (resource_desc->SampleDesc.Count == 1) {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MostDetailedMip = 0;
			view_desc->Texture2D.MipLevels = -1;
		} else {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MostDetailedMip = 0;
			view_desc->Texture2DArray.MipLevels = -1;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	} else {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
		} else {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}
static D3D11_RENDER_TARGET_VIEW_DESC* FillOutTex2DDesc(
		D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->SampleDesc.Count == 1) {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MipSlice = 0;
		} else {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MipSlice = 0;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	} else {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
		} else {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutTex2DDesc(
		D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeDSVFormat(format);
	view_desc->Flags = 0; // TODO: Fill in from old view, and add keyword to override

	if (resource_desc->SampleDesc.Count == 1) {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MipSlice = 0;
		} else {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MipSlice = 0;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	} else {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
		} else {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutTex2DDesc(
		D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		view_desc->Texture2D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		view_desc->Texture2DArray.MipSlice = 0;
		view_desc->Texture2DArray.FirstArraySlice = 0;
		view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutTex3DDesc(
		D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MostDetailedMip = 0;
	view_desc->Texture3D.MipLevels = -1;

	return view_desc;
}
static D3D11_RENDER_TARGET_VIEW_DESC* FillOutTex3DDesc(
		D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MipSlice = 0;
	view_desc->Texture3D.FirstWSlice = 0;
	view_desc->Texture3D.WSize = -1;

	return view_desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutTex3DDesc(
		D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	// DSV cannot be a Texture3D

	return NULL;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutTex3DDesc(
		D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MipSlice = 0;
	view_desc->Texture3D.FirstWSlice = 0;
	view_desc->Texture3D.WSize = -1;

	return view_desc;
}


template <typename ViewType,
	 typename DescType,
	 HRESULT (__stdcall ID3D11Device::*CreateView)(THIS_
			 ID3D11Resource *pResource,
			 const DescType *pDesc,
			 ViewType **ppView)
	>
static ID3D11View* _CreateCompatibleView(
		ID3D11Resource *resource,
		CommandListState *state,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT buf_src_size,
		ResourceCopyOptions options)
{
	D3D11_RESOURCE_DIMENSION dimension;
	ID3D11Buffer *buf;
	ID3D11Texture1D *tex1d;
	ID3D11Texture2D *tex2d;
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	ViewType *view = NULL;
	DescType view_desc, *pDesc = NULL;
	HRESULT hr;

	resource->GetType(&dimension);
	switch(dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			// In the case of a buffer type resource we must specify the
			// description as DirectX doesn't have enough information from the
			// buffer alone to create a view.

			view_desc.Format = format;

			buf = (ID3D11Buffer*)resource;
			pDesc = FillOutBufferDesc(buf, &view_desc, stride, offset, buf_src_size, options);
			if constexpr (std::is_same_v<ViewType, ID3D11ShaderResourceView>) {
				if (!pDesc) {
					COMMAND_LIST_LOG(state, "  Cannot create a buffer SRV with these format, flags or bounds\n");
					return nullptr;
				}
			}

			// This should already handle things like:
			// - Copying a vertex buffer to a SRV or constant buffer
			// - Copying an index buffer to a SRV
			// - Copying structured buffers
			// - Copying regular buffers

			// TODO: Support UAV flags like append/consume and SRV BufferEx views
			break;

		// We now also fill out the view description for textures as
		// well. We used to create fully typed resources and leave this
		// up to DX, but there were some situations where that would
		// not work (depth buffers need different types depending on
		// where they are bound, some MSAA resources could not be
		// created), so we now create typeless resources and therefore
		// have to fill out the view description to set the type. We
		// could potentially do this for only the cases where we need
		// (i.e. depth buffer formats), but I want to do this for
		// everything because it's so damn overly complex that typos
		// are ensured so this way it will at least get more exposure
		// and I can find the bugs sooner:
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)resource;
			tex1d->GetDesc(&tex1d_desc);
			pDesc = FillOutTex1DDesc(&view_desc, &tex1d_desc, format);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)resource;
			tex2d->GetDesc(&tex2d_desc);
			pDesc = FillOutTex2DDesc(&view_desc, &tex2d_desc, format);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			pDesc = FillOutTex3DDesc(&view_desc, format);
			break;
	}

	hr = (state->mOrigDevice1->*CreateView)(resource, pDesc, &view);
	if (FAILED(hr)) {
		LogInfo("Resource copy CreateCompatibleView failed: %x\n", hr);
		if (pDesc)
			LogViewDesc(pDesc);
		LogResourceDesc(resource);
		return NULL;
	}

	if (pDesc)
		LogDebugViewDesc(pDesc);

	return view;
}

static ID3D11View* CreateCompatibleView(
		ResourceCopyTarget *dst,
		ID3D11Resource *resource,
		CommandListState *state,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT buf_src_size,
		ResourceCopyOptions options)
{
	switch (dst->type) {
		case ResourceCopyTargetType::SHADER_RESOURCE:
			return _CreateCompatibleView<ID3D11ShaderResourceView,
			       D3D11_SHADER_RESOURCE_VIEW_DESC,
			       &ID3D11Device::CreateShaderResourceView>
				       (resource, state, stride, offset, format, buf_src_size, options);
		case ResourceCopyTargetType::RENDER_TARGET:
			return _CreateCompatibleView<ID3D11RenderTargetView,
			       D3D11_RENDER_TARGET_VIEW_DESC,
			       &ID3D11Device::CreateRenderTargetView>
				       (resource, state, stride, offset, format, buf_src_size, options);
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
			return _CreateCompatibleView<ID3D11DepthStencilView,
			       D3D11_DEPTH_STENCIL_VIEW_DESC,
			       &ID3D11Device::CreateDepthStencilView>
				       (resource, state, stride, offset, format, buf_src_size, options);
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			return _CreateCompatibleView<ID3D11UnorderedAccessView,
			       D3D11_UNORDERED_ACCESS_VIEW_DESC,
			       &ID3D11Device::CreateUnorderedAccessView>
				       (resource, state, stride, offset, format, buf_src_size, options);
		case ResourceCopyTargetType::THIS_RESOURCE:
			if (state->this_target)
				return CreateCompatibleView(state->this_target, resource, state, stride, offset, format, buf_src_size, options);
			break;
	}
	return NULL;
}

static void SetViewportFromResource(CommandListState *state, ID3D11Resource *resource)
{
	D3D11_RESOURCE_DIMENSION dimension;
	ID3D11Texture1D *tex1d;
	ID3D11Texture2D *tex2d;
	ID3D11Texture3D *tex3d;
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	D3D11_TEXTURE3D_DESC tex3d_desc;
	D3D11_VIEWPORT viewport = {0, 0, 0, 0, D3D11_MIN_DEPTH, D3D11_MAX_DEPTH};

	// TODO: Could handle mip-maps from a view like the CD3D11_VIEWPORT
	// constructor, but we aren't using them elsewhere so don't care yet.
	resource->GetType(&dimension);
	switch(dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			// TODO: Width = NumElements
			return;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)resource;
			tex1d->GetDesc(&tex1d_desc);
			viewport.Width = (float)tex1d_desc.Width;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)resource;
			tex2d->GetDesc(&tex2d_desc);
			viewport.Width = (float)tex2d_desc.Width;
			viewport.Height = (float)tex2d_desc.Height;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex3d = (ID3D11Texture3D*)resource;
			tex3d->GetDesc(&tex3d_desc);
			viewport.Width = (float)tex3d_desc.Width;
			viewport.Height = (float)tex3d_desc.Height;
	}

	if (state->custom_shader_scope)
		state->custom_shader_scope->SaveViewports();
	state->mOrigContext1->RSSetViewports(1, &viewport);
}

ResourceCopyOperation::ResourceCopyOperation() :
	options(ResourceCopyOptions::INVALID),
	cached_resource(NULL)
{}

ResourceCopyOperation::~ResourceCopyOperation()
{
	if (cached_resource)
		cached_resource->Release();
	ClearCachedView();
}

void ResourceCopyOperation::ClearCachedView()
{
	if (cached_view)
		cached_view->Release();
	cached_view = nullptr;
	shader_ref_resource = nullptr;
	shader_ref_device = nullptr;
	compute_ref_om_uav_slots = 0;
}

ResourceStagingOperation::ResourceStagingOperation()
{
	dst.type = ResourceCopyTargetType::CPU;
	options = ResourceCopyOptions::COPY;
	staging = false;
	ini_line = L"  Beginning transfer to CPU...";
}

HRESULT ResourceStagingOperation::map(CommandListState *state, D3D11_MAPPED_SUBRESOURCE *mapping)
{
	if (!cached_resource)
		return E_FAIL;

	return state->mOrigContext1->Map(cached_resource, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, mapping);
}

void ResourceStagingOperation::unmap(CommandListState *state)
{
	if (cached_resource)
		state->mOrigContext1->Unmap(cached_resource, 0);
}

static void ResolveMSAA(ID3D11Resource *dst_resource, ID3D11Resource *src_resource, CommandListState *state)
{
	UINT item, level, index, support;
	D3D11_RESOURCE_DIMENSION dst_dimension;
	ID3D11Texture2D *src, *dst;
	D3D11_TEXTURE2D_DESC desc;
	DXGI_FORMAT fmt;
	HRESULT hr;

	dst_resource->GetType(&dst_dimension);
	if (dst_dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
		return;

	src = (ID3D11Texture2D*)src_resource;
	dst = (ID3D11Texture2D*)dst_resource;

	dst->GetDesc(&desc);
	fmt = EnsureNotTypeless(desc.Format);

	hr = state->mOrigDevice1->CheckFormatSupport( fmt, &support );
	if (FAILED(hr) || !(support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE)) {
		// TODO: Implement a fallback using a SM5 shader to resolve it
		LogInfo("Resource copy cannot resolve MSAA format %d\n", fmt);
		return;
	}

	for (item = 0; item < desc.ArraySize; item++) {
		for (level = 0; level < desc.MipLevels; level++) {
			index = D3D11CalcSubresource(level, item, std::max(desc.MipLevels, 1u));
			state->mOrigContext1->ResolveSubresource(dst, index, src, index, fmt);
		}
	}
}

static bool SpecialCopyBufferRegion(ID3D11Resource* destination, ID3D11Resource* source,
    CommandListState* state, UINT source_stride, UINT* source_offset, UINT source_extent, UINT requested_bytes)
{
    if (!destination || !source || !source_offset || !requested_bytes) return false;
    D3D11_BUFFER_DESC source_desc{}, destination_desc{};
    static_cast<ID3D11Buffer*>(source)->GetDesc(&source_desc);
    static_cast<ID3D11Buffer*>(destination)->GetDesc(&destination_desc);
    const UINT extent = source_extent ? (std::min)(source_extent, source_desc.ByteWidth) : source_desc.ByteWidth;
    UINT length = migoto::BufferRegion{*source_offset, requested_bytes}.ClippedCopyLength(extent, destination_desc.ByteWidth);
    if (source_stride) length = length / source_stride * source_stride;
    if (!length) return false;
    if ((source_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
        (!source_desc.StructureByteStride || *source_offset % source_desc.StructureByteStride ||
         length % source_desc.StructureByteStride)) return false;
    D3D11_BOX box{};
    box.left = *source_offset;
    box.right = *source_offset + length; // length <= extent - offset: cannot overflow.
    box.bottom = box.back = 1;
    state->mOrigContext1->CopySubresourceRegion(destination, 0, 0, 0, 0, source, 0, &box);
    *source_offset = 0;
    return true;
}

static UINT get_resource_bind_flags(ID3D11Resource *resource)
{
	D3D11_RESOURCE_DIMENSION dimension;
	ID3D11Buffer *buf = NULL;
	ID3D11Texture1D *tex1d = NULL;
	ID3D11Texture2D *tex2d = NULL;
	ID3D11Texture3D *tex3d = NULL;
	D3D11_BUFFER_DESC buf_desc;
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	D3D11_TEXTURE3D_DESC tex3d_desc;

	resource->GetType(&dimension);
	switch (dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			buf = (ID3D11Buffer*)resource;
			buf->GetDesc(&buf_desc);
			return buf_desc.BindFlags;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)resource;
			tex1d->GetDesc(&tex1d_desc);
			return tex1d_desc.BindFlags;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)resource;
			tex2d->GetDesc(&tex2d_desc);
			return tex2d_desc.BindFlags;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex3d = (ID3D11Texture3D*)resource;
			tex3d->GetDesc(&tex3d_desc);
			return tex3d_desc.BindFlags;
	}
	return 0;
}

ID3D11View* ClearViewCommand::create_best_view(
		ID3D11Resource *resource,
		CommandListState *state,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT buf_src_size, bool size_is_length)
{
	UINT bind_flags;

	// FIXME: If a buffer can only be accessed via a raw view we may need
	// to handle that case here:
	ResourceCopyOptions options = ResourceCopyOptions::INVALID;

	// We didn't get a view, so we will have to create one, but
	// which type? We will guess based on what the user specified
	// and what bind flags the resource has.

	const UINT selected_offset = offset, selected_size = buf_src_size;
	FillInMissingInfo(target.type, resource, NULL, &stride, &offset,
			&buf_src_size, &format);
    if (size_is_length) {
        D3D11_RESOURCE_DIMENSION dimension;
        resource->GetType(&dimension);
        if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return nullptr;
        D3D11_BUFFER_DESC desc{};
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
        if (!selected_size || selected_offset > desc.ByteWidth ||
            selected_size > desc.ByteWidth - selected_offset) return nullptr;
        offset = selected_offset;
        // Native view construction takes an exclusive end, not a byte count.
        buf_src_size = selected_offset + selected_size;
    }

	// If the user specified "depth" and/or "stencil" they gave us
	// the answer:
	if (clear_depth || clear_stencil) {
		return _CreateCompatibleView<ID3D11DepthStencilView,
		       D3D11_DEPTH_STENCIL_VIEW_DESC,
		       &ID3D11Device::CreateDepthStencilView>
			       (resource, state, stride, offset, format, buf_src_size, options);
	}

	// If the user specified "int" or used a hex string then it
	// must be a UAV and we must be doing an int clear on it:
	if (clear_uav_uint) {
		return _CreateCompatibleView<ID3D11UnorderedAccessView,
		       D3D11_UNORDERED_ACCESS_VIEW_DESC,
		       &ID3D11Device::CreateUnorderedAccessView>
			       (resource, state, stride, offset, format, buf_src_size, options);
	}

	// Otherwise just make whatever view is compatible with the bind flags.
	// Since views may have multiple bind flags let's prioritise the more
	// esoteric DSV and UAV before RTV on the theory that if they are
	// available then we are more likely to want to use their clear
	// methods.
	bind_flags = get_resource_bind_flags(resource);
	if (bind_flags & D3D11_BIND_DEPTH_STENCIL) {
		return _CreateCompatibleView<ID3D11DepthStencilView,
		       D3D11_DEPTH_STENCIL_VIEW_DESC,
		       &ID3D11Device::CreateDepthStencilView>
			       (resource, state, stride, offset, format, buf_src_size, options);
	}
	if (bind_flags & D3D11_BIND_UNORDERED_ACCESS) {
		return _CreateCompatibleView<ID3D11UnorderedAccessView,
		       D3D11_UNORDERED_ACCESS_VIEW_DESC,
		       &ID3D11Device::CreateUnorderedAccessView>
			       (resource, state, stride, offset, format, buf_src_size, options);
	}
	if (bind_flags & D3D11_BIND_RENDER_TARGET) {
		return _CreateCompatibleView<ID3D11RenderTargetView,
		       D3D11_RENDER_TARGET_VIEW_DESC,
		       &ID3D11Device::CreateRenderTargetView>
			       (resource, state, stride, offset, format, buf_src_size, options);
	}
	// TODO: In DX 11.1 there is a generic clear routine, so SRVs might work?
	return NULL;
}

void ClearViewCommand::clear_unknown_view(ID3D11View *view, CommandListState *state)
{
	ID3D11RenderTargetView *rtv = NULL;
	ID3D11DepthStencilView *dsv = NULL;
	ID3D11UnorderedAccessView *uav = NULL;

	// We have a view, but we don't know what kind of view it is. We could
	// infer that from the target type, but in the future CustomResource
	// targets will return a cached view as well (they already have a view
	// today, but if you follow the logic closely you will realise we don't
	// have any code paths that will decide to use it), so to try to future
	// proof this let's use QueryInterface() to see which interfaces the
	// view supports to tell us what kind it is:
	view->QueryInterface(__uuidof(ID3D11RenderTargetView), (void**)&rtv);
	view->QueryInterface(__uuidof(ID3D11DepthStencilView), (void**)&dsv);
	view->QueryInterface(__uuidof(ID3D11UnorderedAccessView), (void**)&uav);

	if (rtv) {
		COMMAND_LIST_LOG(state, "  clearing RTV\n");
		Profiling::views_cleared++;
		if (state->mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
			InvalidateViewResourceDataCacheForWrite(rtv);
		state->mOrigContext1->ClearRenderTargetView(rtv, fval);
	}
	if (dsv) {
		D3D11_CLEAR_FLAG flags = (D3D11_CLEAR_FLAG)0;
		COMMAND_LIST_LOG(state, "  clearing DSV\n");
		Profiling::views_cleared++;

		if (!clear_depth && !clear_stencil)
			flags = (D3D11_CLEAR_FLAG)(D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL);
		else if (clear_depth)
			flags = D3D11_CLEAR_DEPTH;
		else if (clear_stencil)
			flags = D3D11_CLEAR_STENCIL;

		state->mOrigContext1->ClearDepthStencilView(dsv, flags, dsv_depth, dsv_stencil);
	}
	if (uav) {
		// We can clear UAVs with either floats or uints, but which
		// should we use? The API call doesn't let us know if it
		// failed, and floats will only work with specific view
		// formats, so we try to predict if the float clear will pass
		// unless the user specificially told us to use the int clear.
		if (clear_uav_uint || !UAVSupportsFloatClear(uav)) {
			COMMAND_LIST_LOG(state, "  clearing UAV (uint)\n");
			if (state->mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
				InvalidateViewResourceDataCacheForWrite(uav);
			state->mOrigContext1->ClearUnorderedAccessViewUint(uav, uval);
		} else {
			COMMAND_LIST_LOG(state, "  clearing UAV (float)\n");
			if (state->mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
				InvalidateViewResourceDataCacheForWrite(uav);
			state->mOrigContext1->ClearUnorderedAccessViewFloat(uav, fval);
		}
		Profiling::views_cleared++;
	}

	if (rtv)
		rtv->Release();
	if (dsv)
		dsv->Release();
	if (uav)
		uav->Release();
}

bool PoolRangeCopyOperation::optimise(HackerDevice* device)
{
    bool changed = false;
    for (const auto* target : {&src, &dst}) {
        changed = target->range_start->optimise(device) || changed;
        changed = target->range_end->optimise(device) || changed;
    }
    return changed;
}

void PoolRangeCopyOperation::run(CommandListState* state)
{
    COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
    unsigned source_first, destination_first, source_count, destination_count;
    if (!src.ResolveRange(state, &source_first, &source_count) ||
        !dst.ResolveRange(state, &destination_first, &destination_count))
        return;
    if (source_count != destination_count) {
        LogOverlayW(LOG_WARNING, L"Pool range sizes differ (%u vs %u)\n - %ls\n",
            destination_count, source_count, ini_line.c_str());
        return;
    }

    const auto* destination_pool = dst.custom_resource_pool->ResolvePool();
    bool reverse = false;
    if (destination_pool == src.custom_resource_pool->ResolvePool()) {
        const size_t size = destination_pool->GetPoolSize();
        const size_t distance = (static_cast<uint64_t>(destination_first) + size - source_first) % size;
        if (!distance)
            return;
        reverse = distance < source_count;
        if (reverse && size - distance < source_count) {
            LogOverlayW(LOG_WARNING, L"Overlapping pool ranges wrap onto each other\n - %ls\n", ini_line.c_str());
            return;
        }
    }

    // Elements own the destination cache. Take the scratch copy out of
    // thread-local storage while it runs so reentrant calls cannot mutate it.
    static thread_local std::unique_ptr<ResourceCopyOperation> available;
    auto copy = std::move(available);
    if (!copy)
        copy = std::make_unique<ResourceCopyOperation>();
    copy->options = options;
    copy->src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
    copy->src.forbid_view_cache = src.forbid_view_cache;
    ResourceCopyTarget destination;
    destination.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
    const bool reference = (options & ResourceCopyOptions::REFERENCE) != 0;
    for (unsigned i = 0; i < source_count; ++i) {
        const unsigned index = reverse ? source_count - 1 - i : i;
        auto* element = PoolRangeElement(src.custom_resource_pool, source_first, index, false);
        copy->src.SetCustomResource(element);
        destination.SetCustomResource(destination_pool->resource_template);
        Microsoft::WRL::ComPtr<ID3D11Resource> resource;
        Microsoft::WRL::ComPtr<ID3D11View> view;
        ID3D11View* acquired_view = nullptr;
        UINT stride = 0, offset = 0, size = 0, source_original_stride = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool size_is_length = false;
        ResourceOriginalMetadata original_metadata;
        if (element)
            resource.Attach(copy->src.GetResource(state, &acquired_view, &stride, &offset, &format, &size,
                reference ? &destination : nullptr, &size_is_length, &source_original_stride, &original_metadata));
        view.Attach(acquired_view);
        if (!resource && (options & ResourceCopyOptions::UNLESS_NULL))
            continue;
        destination.SetCustomResource(PoolRangeElement(dst.custom_resource_pool, destination_first, index, true));
        copy->CopyResourceToResource(state, resource.Get(), view.Get(), stride, offset, format, size,
            &destination, nullptr, false, size_is_length, source_original_stride, original_metadata, &ini_line);
    }
    copy->src.SetCustomResource(nullptr);
    available = std::move(copy);
}

static bool SelectCopyRegion(CommandListState* state, ResourceCopyTarget& source,
    const ResourceCopyTarget& destination, ResourceCopyOptions options,
    ID3D11Resource* resource, UINT& offset, UINT& size);

void ClearViewCommand::run(CommandListState *state)
{
	ID3D11Resource *resource = NULL;
	ID3D11View *view = NULL;
	UINT stride = 0;
	UINT offset = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT buf_src_size = 0;
	bool size_is_length = false;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	resource = target.GetResource(state, &view, &stride, &offset, &format, &buf_src_size,
        nullptr, &size_is_length);
	if (!resource) {
		COMMAND_LIST_LOG(state, "  No resource to clear\n");
		return;
	}

    const bool selected_window = size_is_length ||
        target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_REGION;
    if (target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_REGION &&
        !SelectCopyRegion(state, target, target, ResourceCopyOptions::COPY, resource, offset, buf_src_size)) {
        if (view) view->Release();
        resource->Release();
        return;
    }
    if (selected_window && view) {
        view->Release();
        view = nullptr;
    }
	if (!view)
		view = create_best_view(resource, state, stride, offset, format, buf_src_size, selected_window);

	if (view)
		clear_unknown_view(view, state);
	else
		COMMAND_LIST_LOG(state, "  No view and unable to create view to clear resource\n");

	if (resource)
		resource->Release();
	if (view)
		view->Release();
}


static bool ViewMatchesResource(ID3D11View *view, ID3D11Resource *resource)
{
	ID3D11Resource *tmp_resource = NULL;

	view->GetResource(&tmp_resource);
	if (!tmp_resource)
		return false;
	tmp_resource->Release();

	return (tmp_resource == resource);
}

// Returns the equivelent target type of built in targets with pre-existing
// views, so that we don't go and create a view cache when we already have one
// we could use directly:
static ResourceCopyTargetType EquivTarget(ResourceCopyTargetType type)
{
	switch(type) {
		case ResourceCopyTargetType::INI_PARAMS:
		case ResourceCopyTargetType::CURSOR_MASK:
		case ResourceCopyTargetType::CURSOR_COLOR:
			return ResourceCopyTargetType::SHADER_RESOURCE;
	}
	return type;
}

bool CustomResource::ResolveAliasMetadata(ID3D11Resource* source, ID3D11View* source_view, UINT* stride, UINT* offset,
    UINT* size, DXGI_FORMAT* format, bool* view_matches, ShaderResourceBatchStats* stats)
{
    if (resource != source || view != source_view || alias_metadata_in_use.test_and_set(std::memory_order_acquire))
        return false;
    const auto release_cache = [](std::atomic_flag* in_use) { in_use->clear(std::memory_order_release); };
    const std::unique_ptr<std::atomic_flag, decltype(release_cache)> guard(&alias_metadata_in_use, release_cache);
    if (alias_metadata_invalidated.load(std::memory_order_acquire) &&
        alias_metadata_invalidated.exchange(false, std::memory_order_acquire))
        alias_metadata.resource = nullptr;

    const auto input = std::make_tuple(*stride, *offset, *size, *format);
    const bool same_binding = alias_metadata.resource == source && alias_metadata.view == source_view;
    if (same_binding && alias_metadata.input == input) {
        std::tie(*stride, *offset, *size, *format) = alias_metadata.normalized;
        if (stats)
            ++stats->alias_metadata_hits;
    } else {
        FillInMissingInfo(ResourceCopyTargetType::CUSTOM_RESOURCE, source, source_view, stride, offset, size, format);
        alias_metadata.input = input;
        alias_metadata.normalized = std::make_tuple(*stride, *offset, *size, *format);
        alias_metadata.resource = source;
        alias_metadata.view = source_view;
        if (!same_binding)
            alias_metadata.view_checked = false;
    }

    if (view_matches) {
        if (!alias_metadata.view_checked) {
            alias_metadata.view_matches = source_view && ViewMatchesResource(source_view, source);
            alias_metadata.view_checked = true;
        }
        *view_matches = alias_metadata.view_matches;
    }
    return true;
}

static void PublishResourceBinding(ResourceCopyTarget& destination, CommandListState* state,
    ID3D11Resource* resource, ID3D11View* view, UINT stride, UINT offset, DXGI_FORMAT format, UINT size,
    DeferredBinding* deferred, bool size_is_length = false, ResourceOriginalMetadata original_metadata = {},
    UINT compute_om_uav_slots = 0)
{
    if (!deferred) {
        destination.SetResource(state, resource, view, stride, offset, format, size, size_is_length, &original_metadata,
            compute_om_uav_slots);
        return;
    }
    // A native SRV batch consumes only the view, which retains its resource.
    deferred->view = view;
    deferred->assigned = true;
    if (deferred->view_only)
        return;
    deferred->resource = resource;
    deferred->stride = stride;
    deferred->offset = offset;
    deferred->format = format;
    deferred->size = size;
    deferred->size_is_length = size_is_length;
    deferred->original_metadata = original_metadata;
}

// A source view is borrowed only when its resource and concrete destination
// kind agree. Custom targets can retain any kind; Region windows are handled
// separately by the caller.
static ID3D11View* UsableRefView(ResourceCopyTarget* destination, CommandListState* state,
    ID3D11View* view, ID3D11Resource* resource)
{
    if (!view || !resource || !ViewMatchesResource(view, resource)) return nullptr;
    auto type = destination->type;
    if (type == ResourceCopyTargetType::THIS_RESOURCE) {
        if (!state->this_target || state->this_target->type == ResourceCopyTargetType::THIS_RESOURCE) return nullptr;
        type = state->this_target->type;
    }
    const IID* kind = nullptr;
    switch (EquivTarget(type)) {
    case ResourceCopyTargetType::CUSTOM_RESOURCE: return view;
    case ResourceCopyTargetType::SHADER_RESOURCE: kind = &__uuidof(ID3D11ShaderResourceView); break;
    case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW: kind = &__uuidof(ID3D11UnorderedAccessView); break;
    case ResourceCopyTargetType::RENDER_TARGET: kind = &__uuidof(ID3D11RenderTargetView); break;
    case ResourceCopyTargetType::DEPTH_STENCIL_TARGET: kind = &__uuidof(ID3D11DepthStencilView); break;
    default: return nullptr;
    }
    Microsoft::WRL::ComPtr<IUnknown> typed;
    return SUCCEEDED(view->QueryInterface(*kind, reinterpret_cast<void**>(typed.GetAddressOf()))) ? view : nullptr;
}

void ResourceCopyOperation::CopyResourceToResource(
	CommandListState* state, ID3D11Resource* src_resource, ID3D11View* src_view, UINT stride, UINT offset,
	DXGI_FORMAT format, UINT buf_src_size, ResourceCopyTarget* destination, DeferredBinding* deferred,
	bool preserve_source_view, bool source_size_is_length, UINT source_original_stride,
	ResourceOriginalMetadata original_metadata, const wstring* copy_line
)
{
	const bool plain_shader_ref = (dst.type == ResourceCopyTargetType::SHADER_RESOURCE ||
		(dst.type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW && dst.shader_type == L'c')) &&
		!destination && (!deferred || deferred->view_only) &&
		options == ResourceCopyOptions::REFERENCE && src.type == ResourceCopyTargetType::CUSTOM_RESOURCE &&
		src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE && !src.custom_resource_pool &&
		!src.forbid_view_cache && dst.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE &&
		!dst.slot_expression && !src_view && !preserve_source_view && !source_size_is_length && !G->analyse_frame &&
		G->ModRuntimeOptimizationsEnabled();
	const auto shader_ref_fields = std::make_tuple(stride, offset, format, buf_src_size);
	const bool same_shader_ref = shader_ref_resource == src_resource && shader_ref_device == state->mOrigDevice1 &&
		shader_ref_type == dst.type && shader_ref_input == shader_ref_fields;
	// The shader slot consumes the validated view directly. The native bind
	// still runs so other commands or the game can change the slot in between.
	if (plain_shader_ref && src_resource && cached_view && same_shader_ref) {
		++Profiling::resource_reference_copies;
		if (auto* stats = state->slot_batch_stats) {
			if (dst.shader_type == L'c')
				++stats->compute_ref_hits;
			else
				++stats->graphics_ref_hits;
		}
		PublishResourceBinding(dst, state, src_resource, cached_view, 0, 0, DXGI_FORMAT_UNKNOWN, 0, deferred,
			false, {}, compute_ref_om_uav_slots);
		return;
	}
	if (shader_ref_resource && !same_shader_ref)
		ClearCachedView();
	shader_ref_resource = nullptr;

	ResourceCopyTarget* effective_destination = destination ? destination : &this->dst;
    if (effective_destination->type == ResourceCopyTargetType::THIS_RESOURCE && state->this_target) {
        if (state->this_target == effective_destination ||
            state->this_target->type == ResourceCopyTargetType::THIS_RESOURCE) return;
        effective_destination = state->this_target;
    }
    if (!src_resource && (options & ResourceCopyOptions::UNLESS_NULL))
        return;
    if (src_resource && source_size_is_length && (options & ResourceCopyOptions::COPY_MASK)) {
        D3D11_RESOURCE_DIMENSION dimension;
        src_resource->GetType(&dimension);
        if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return;
        D3D11_BUFFER_DESC backing{};
        static_cast<ID3D11Buffer*>(src_resource)->GetDesc(&backing);
        if (!buf_src_size || offset >= backing.ByteWidth) return;
    }
    // Cache selection, descriptor recreation and publication must address the
    // same element. Freeze only this invocation, after source preflight.
    ResourceCopyTarget resolved_destination;
    CustomResource* dst_custom_resource = nullptr;
    if (effective_destination->type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
        dst_custom_resource = effective_destination->GetCustomResource(state, true);
        if (!dst_custom_resource) return;
        if (effective_destination->custom_resource_pool) {
            resolved_destination = *effective_destination;
            resolved_destination.SetCustomResource(dst_custom_resource);
            resolved_destination.custom_resource_pool = nullptr;
            resolved_destination.pool_dynamic_index_expression.reset();
            effective_destination = &resolved_destination;
        }
    }
    ResourceCopyTarget& dst = *effective_destination;
	const bool reuse_depth = (options & ResourceCopyOptions::REUSE_UNCHANGED) &&
		state->call_info && !G->analyse_frame && !gLogDebug && G->ModRuntimeOptimizationsEnabled() &&
		dst_custom_resource && !dst_custom_resource->max_copies_per_frame && src_view;
	if (reuse_depth) {
		auto& snapshot = state->depth_snapshot;
		if (snapshot.operation == this && snapshot.source.Get() == src_resource &&
			snapshot.depth_view.Get() == src_view && !dst_custom_resource->is_null &&
			snapshot.destination.Get() == dst_custom_resource->resource)
			return;
		snapshot = {};
	}
    if (!src_resource) {
        COMMAND_LIST_LOG(state, "  Copy source was NULL\n");
        PublishResourceBinding(dst, state, nullptr, nullptr, 0, 0, DXGI_FORMAT_UNKNOWN, 0, deferred);
        return;
    }
	ID3D11Resource** pp_cached_resource;
	ID3D11Device** pp_cached_device = nullptr;
	ResourcePool* p_resource_pool;
	ID3D11View** pp_cached_view;

	if (dst_custom_resource) {
		// If we're copying to a custom resource, use the resource &
		// view in the CustomResource directly as the cache instead of
		// the cache in the ResourceCopyOperation. This will reduce the
		// number of extra resources we have floating around if copying
		// something to a single custom resource from multiple shaders.
		pp_cached_resource = &dst_custom_resource->resource;
		pp_cached_device = &dst_custom_resource->device;
		p_resource_pool = &dst_custom_resource->resource_pool;
		pp_cached_view = &dst_custom_resource->view;

		if (dst_custom_resource->max_copies_per_frame) {
			if (dst_custom_resource->frame_no != G->frame_no) {
				dst_custom_resource->frame_no = G->frame_no;
				dst_custom_resource->copies_this_frame = 1;
			} else if (dst_custom_resource->copies_this_frame++ >= dst_custom_resource->max_copies_per_frame) {
				COMMAND_LIST_LOG(state, "  max_copies_per_frame exceeded\n");
				Profiling::max_copies_per_frame_exceeded++;
				return;
			}
		}

		dst_custom_resource->OverrideOutOfBandInfo(&format, &stride);
	} else {
		pp_cached_resource = &cached_resource;
		p_resource_pool = &resource_pool;
		pp_cached_view = &cached_view;
	}

	const bool explicit_region = src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_REGION;
    const bool selected_window = explicit_region || source_size_is_length;
	const UINT selected_offset = offset;
	const UINT selected_size = buf_src_size;
    const UINT assigned_source_stride = source_original_stride ? source_original_stride : stride;
    const bool discard_cached_view = selected_window ||
        cached_source_size_is_length != source_size_is_length ||
        (dst_custom_resource && (preserve_source_view || (!(options & ResourceCopyOptions::COPY_MASK) && src_view)) &&
            (dst_custom_resource->override_format != static_cast<DXGI_FORMAT>(-1) || dst_custom_resource->override_stride != -1));
	bool buffer_cannot_bind_om_target = false;
    bool alias_metadata_resolved = false;
    bool alias_view_matches = false;
    if (dst_custom_resource && options == ResourceCopyOptions::REFERENCE && !selected_window &&
        src.type == ResourceCopyTargetType::CUSTOM_RESOURCE && !src.custom_resource_pool && !preserve_source_view &&
        src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE && !G->analyse_frame &&
        G->ModRuntimeOptimizationsEnabled()) {
        if (auto* source = src.GetCustomResource(nullptr)) {
            const bool check_view = src_view && dst_custom_resource->override_format == static_cast<DXGI_FORMAT>(-1) &&
                dst_custom_resource->override_stride == -1;
            alias_metadata_resolved = source->ResolveAliasMetadata(src_resource, src_view, &stride, &offset,
                &buf_src_size, &format, check_view ? &alias_view_matches : nullptr, state->slot_batch_stats);
        }
    }
    if (!alias_metadata_resolved) {
        FillInMissingInfo(src.type, src_resource, src_view, &stride, &offset, &buf_src_size, &format,
            plain_shader_ref && dst.type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW && !deferred ?
            &buffer_cannot_bind_om_target : nullptr);
    }
	if (selected_window) {
		offset = selected_offset;
		buf_src_size = selected_size;
	}


	ID3D11Resource* dst_resource = NULL;
	ID3D11View* dst_view = NULL;
	UINT buf_dst_size = 0;
    UINT view_extent = 0;
	if (G->analyse_frame) {
		UINT src_bind_flags = get_resource_bind_flags(src_resource);
		// Reuse the already resolved custom resource to avoid evaluating
		// a dynamic pool index twice:
		D3D11_BIND_FLAG dst_bind_flags = dst_custom_resource ? dst_custom_resource->bind_flags : dst.BindFlags(state);
		COMMAND_LIST_LOG(state, "  src bind_flags=0x%03x [%S] dst bind_flags=0x%03x [%S]\n",
			src_bind_flags, lookup_enum_bit_names(CustomResourceBindFlagNames, (CustomResourceBindFlags)src_bind_flags).c_str(),
			dst_bind_flags, lookup_enum_bit_names(CustomResourceBindFlagNames, (CustomResourceBindFlags)dst_bind_flags).c_str());
		if (!(options & ResourceCopyOptions::COPY_MASK) && (dst_bind_flags & ~src_bind_flags))
			COMMAND_LIST_LOG(state, "  WARNING: referenced resource is missing bind flags required by destination, view creation will fail\n");
	}


    if (options & ResourceCopyOptions::COPY_MASK) {
        if (dst_custom_resource)
            dst_custom_resource->InvalidateAliasMetadata();
        ResourceCopyTarget copy_source = src;
        if (source_size_is_length) copy_source.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE_REGION;
        if (!RecreateCompatibleResource(copy_line ? copy_line : &ini_line, &copy_source, &dst, src_resource, pp_cached_resource,
            p_resource_pool, src_view, pp_cached_view, state, options, stride, offset, format, &buf_src_size, &buf_dst_size)) {
            COMMAND_LIST_LOG(state, "  error creating/updating destination resource\n");
            return;
        }
    }
    // Commit metadata and cached-view changes only after acquisition succeeds.
    if (discard_cached_view && *pp_cached_view) {
        if (dst_custom_resource)
            dst_custom_resource->InvalidateAliasMetadata();
        (*pp_cached_view)->Release();
        *pp_cached_view = nullptr;
    }
    cached_source_size_is_length = source_size_is_length;
    if (dst_custom_resource) dst_custom_resource->source_stride = assigned_source_stride;
	if (options & ResourceCopyOptions::COPY_MASK) {
		dst_resource = *pp_cached_resource;
		if (pp_cached_device)
			*pp_cached_device = state->mOrigDevice1;
		dst_view = *pp_cached_view;

		if (options & ResourceCopyOptions::COPY_DESC) {
			// RecreateCompatibleResource has already done the work
			COMMAND_LIST_LOG(state, "  copying resource description\n");
            if (dst_custom_resource) dst_custom_resource->handle_info.reset();
		} else if (options & ResourceCopyOptions::RESOLVE_MSAA) {
			COMMAND_LIST_LOG(state, "  resolving MSAA\n");
			Profiling::msaa_resolutions++;
			ResolveMSAA(dst_resource, src_resource, state);
		} else if (buf_dst_size) {
			COMMAND_LIST_LOG(state, "  performing region copy (src_stride=%d src_offset=%d src_size=%d dst_size=%d)\n", stride, offset, buf_src_size, buf_dst_size);
			Profiling::buffer_region_copies++;
            const UINT snapshot_offset = offset;
            const UINT copy_bytes = selected_window ? (std::min)(selected_size, buf_dst_size) : buf_dst_size;
            if (!SpecialCopyBufferRegion(dst_resource, src_resource, state, selected_window ? 0 : stride, &offset, selected_window ? 0 : buf_src_size, copy_bytes))
                goto out_release;
            if (G->cache_resource_data != DataCacheBindFlags::INVALID && dst_custom_resource)
                dst_custom_resource->SetHandleInfo(src_resource, snapshot_offset, copy_bytes);
		} else {
			COMMAND_LIST_LOG(state, "  performing full copy (src_stride=%d src_offset=%d src_size=%d dst_size=%d)\n", stride, offset, buf_src_size, buf_dst_size);
			Profiling::resource_full_copies++;
			if (G->cache_resource_data != DataCacheBindFlags::INVALID && dst_custom_resource)
				dst_custom_resource->SetHandleInfo(src_resource, 0, buf_dst_size);
			state->mOrigContext1->CopyResource(dst_resource, src_resource);
		}
	} else {
		COMMAND_LIST_LOG(state, "  copying by reference\n");
		Profiling::resource_reference_copies++;
		if (selected_window) buf_dst_size = selected_size;
		if (G->cache_resource_data != DataCacheBindFlags::INVALID && dst_custom_resource)
			dst_custom_resource->SetHandleInfo(src_resource, offset, buf_src_size);
		dst_resource = src_resource;
        const bool accepts_source_view = !dst_custom_resource ||
            (dst_custom_resource->override_format == static_cast<DXGI_FORMAT>(-1) &&
             dst_custom_resource->override_stride == -1);
        if (!selected_window && accepts_source_view) {
            if (alias_metadata_resolved)
                dst_view = alias_view_matches ? src_view : nullptr;
            else
                dst_view = UsableRefView(&dst, state, src_view, dst_resource);
        }
        if (!dst_view && *pp_cached_view) {
            dst_view = UsableRefView(&dst, state, *pp_cached_view, dst_resource);
            if (!dst_view) {
                if (dst_custom_resource)
                    dst_custom_resource->InvalidateAliasMetadata();
                (*pp_cached_view)->Release(); *pp_cached_view = nullptr;
            }
        }
	}

    if (selected_window && (options & ResourceCopyOptions::COPY_MASK)) {
        // Region(offset, length) allocates independent storage starting at zero.
        // A view describes that new allocation, including COPY_DESC (no data copied),
        // not the larger source buffer or its source offset.
        D3D11_BUFFER_DESC allocation{};
        static_cast<ID3D11Buffer*>(dst_resource)->GetDesc(&allocation);
        offset = 0;
        buf_src_size = allocation.ByteWidth;
    }
    view_extent = buf_src_size;
    if (selected_window && !(options & ResourceCopyOptions::COPY_MASK)) {
        const uint64_t end = uint64_t(offset) + selected_size;
        view_extent = static_cast<UINT>((std::min)(end, uint64_t(UINT_MAX)));
    }
	if (!dst_view) {
		dst_view = CreateCompatibleView(&dst, dst_resource, state,
				stride, offset, format, view_extent, options);
		// Not checking for NULL return as view's are not applicable to
		// all types. Legitimate failures are logged.
		*pp_cached_view = dst_view;
	}

	// Copied CB storage starts at zero and binds as a complete buffer,
	// including sizes below the 256-byte SetConstantBuffers1 granularity.
	// Only an explicit reference Region publishes a CB window.
	if (dst.type == ResourceCopyTargetType::CONSTANT_BUFFER &&
		(!explicit_region || (options & ResourceCopyOptions::COPY_MASK))) {
		offset = 0;
		buf_dst_size = 0;
	}

	{
		UINT compute_om_uav_slots = 0;
		if (plain_shader_ref && dst_view && dst_view == cached_view) {
			if (buffer_cannot_bind_om_target) {
				const auto level = state->mOrigDevice1->GetFeatureLevel();
				if (level >= D3D_FEATURE_LEVEL_11_0)
					compute_om_uav_slots = level >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
			}
			shader_ref_resource = dst_resource;
			shader_ref_device = state->mOrigDevice1;
			shader_ref_type = dst.type;
			shader_ref_input = shader_ref_fields;
			compute_ref_om_uav_slots = compute_om_uav_slots;
		}
		PublishResourceBinding(dst, state, dst_resource, dst_view, stride, offset, format, buf_dst_size, deferred,
			selected_window, original_metadata, compute_om_uav_slots);
	}
	if (reuse_depth && !buf_dst_size && dst_resource && dst_resource != src_resource &&
		dst_custom_resource->resource == dst_resource && !dst_custom_resource->is_null) {
		auto& snapshot = state->depth_snapshot;
		snapshot.operation = this;
		snapshot.target = dst_custom_resource;
		snapshot.source = src_resource;
		snapshot.destination = dst_resource;
		snapshot.depth_view = src_view;
	}

	if (options & ResourceCopyOptions::SET_VIEWPORT)
		SetViewportFromResource(state, dst_resource);

out_release:

	if ((options & ResourceCopyOptions::NO_VIEW_CACHE || src.forbid_view_cache) && *pp_cached_view)
	{
		if (dst_custom_resource)
			dst_custom_resource->InvalidateAliasMetadata();
		(*pp_cached_view)->Release();
		*pp_cached_view = NULL;
	}
}

void ResourceCopyOperation::CopyResourceToPool(
    CommandListState* state, ID3D11Resource* src_resource, ID3D11View* src_view,
    UINT stride, UINT offset, DXGI_FORMAT format, UINT buf_src_size, bool source_size_is_length, UINT source_original_stride, ResourceOriginalMetadata original_metadata)
{
        CustomResourcePool* pool = dst.custom_resource_pool;
        ResourceCopyTarget destination = dst;
        destination.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
        destination.custom_resource_pool = nullptr;
        destination.pool_dynamic_index_expression.reset();
        for (size_t i = 0; i < pool->GetPoolSize(); ++i) {
            CustomResource* resource = pool->GetResource(static_cast<float>(i), false, true, true);
            if (!resource)
                continue;
            destination.SetCustomResource(resource);
            CopyResourceToResource(state, src_resource, src_view, stride, offset, format, buf_src_size, &destination, nullptr, false, source_size_is_length, source_original_stride, original_metadata);
        }
}

static bool SelectCopyRegion(CommandListState* state, ResourceCopyTarget& source,
    const ResourceCopyTarget& destination, ResourceCopyOptions options,
    ID3D11Resource* resource, UINT& offset, UINT& size)
{
    const double requested_offset = source.member_args[0].GetValue(state);
    const double requested_size = source.member_args[1].GetValue(state);
    const auto region = migoto::ReadBufferRegion(requested_offset, requested_size);
    if (!resource || !region)
        return false;
    const UINT start = region->offset;
    const UINT length = region->length;
    D3D11_RESOURCE_DIMENSION dimension;
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
        return false;
    D3D11_BUFFER_DESC desc = {};
    static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
    const ResourceCopyTarget* target = &destination;
    if (target->type == ResourceCopyTargetType::THIS_RESOURCE && state->this_target)
        target = state->this_target;
    const bool constant_target = target->type == ResourceCopyTargetType::CONSTANT_BUFFER;
    if (constant_target && !(options & ResourceCopyOptions::COPY_MASK) &&
        length > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u)
        return false;
    if (constant_target && !(options & ResourceCopyOptions::COPY_MASK)) {
        // D3D11.1 permits CB windows beyond the physical allocation, but both
        // first/count must be multiples of sixteen shader constants (256B).
        if (start % 256 || length % 256)
            return false;
    } else if (start >= desc.ByteWidth ||
        (!(options & ResourceCopyOptions::COPY_MASK) && length > desc.ByteWidth - start)) {
        return false;
    }
    if ((options & ResourceCopyOptions::COPY_MASK) &&
        (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
        (!desc.StructureByteStride || start % desc.StructureByteStride || length % desc.StructureByteStride))
        return false;
    offset = start;
    size = length;
    return true;
}

void ResourceCopyOperation::run(CommandListState *state)
{
    RunWithBinding(state, nullptr);
}

void ResourceCopyOperation::RunWithSource(CommandListState* state, ID3D11Resource* resource, ID3D11View* view)
{
    COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
    CopyResourceToResource(state, resource, view, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
}

void ResourceCopyOperation::RunWithBinding(CommandListState *state, DeferredBinding* deferred)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (src.type == ResourceCopyTargetType::EMPTY) {
		PublishResourceBinding(dst, state, nullptr, nullptr, 0, 0, DXGI_FORMAT_UNKNOWN, 0, deferred);
		return;
	}

	Microsoft::WRL::ComPtr<ID3D11Resource> src_resource;
	Microsoft::WRL::ComPtr<ID3D11View> src_view;
	UINT stride = 0;
	UINT offset = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT buf_src_size = 0;
    bool source_size_is_length = false;
    UINT source_original_stride = 0;
    ResourceOriginalMetadata original_metadata;

	ID3D11View* acquired_view = nullptr;
	src_resource.Attach(src.GetResource(state, &acquired_view, &stride, &offset, &format, &buf_src_size, ((options & ResourceCopyOptions::REFERENCE) ? &dst : NULL), &source_size_is_length, &source_original_stride, &original_metadata));
	src_view.Attach(acquired_view);

	if (src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_REGION &&
		!SelectCopyRegion(state, src, dst, options, src_resource.Get(), offset, buf_src_size)) {
		return;
	}

	if (dst.type != ResourceCopyTargetType::POOL)
	{
		CopyResourceToResource(state, src_resource.Get(), src_view.Get(), stride, offset, format, buf_src_size, nullptr, deferred, false, source_size_is_length, source_original_stride, original_metadata);
	}
	else
	{
		CopyResourceToPool(state, src_resource.Get(), src_view.Get(), stride, offset, format, buf_src_size, source_size_is_length, source_original_stride, original_metadata);
	}

}

// Only these helpers issue the batched native calls. Their counters are optional
// and belong to the invocation; no shared operation stores temporary state.
static void GetShaderResourcesBatch(CommandListState* state, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView** views)
{
    GetCommandShaderResources(state, stage, first, count, views);
    if (auto* stats = state->slot_batch_stats) {
        ++stats->get_calls;
        stats->srv_slots_read += count;
    }
}

static void SetShaderResourcesBatch(CommandListState* state, wchar_t stage, UINT first, UINT count,
    ID3D11ShaderResourceView* const* views)
{
    if (state->mHackerContext)
        state->mHackerContext->InvalidateDrawOverrideBindings();
    SetCommandShaderResources(state, stage, first, count, views);
    if (state->slot_batch_stats) ++state->slot_batch_stats->set_calls;
}

static bool ValidShaderResourceBatch(const ShaderResourceBatch& batch)
{
    return wcschr(L"vhdgpc", batch.shader_type) && batch.shader_type && batch.count &&
        batch.first_slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT &&
        batch.count <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - batch.first_slot;
}

void ShaderResourceBindBatch::run(CommandListState* state)
{
    if (!state || !state->mOrigContext1) return;
    if (!ValidShaderResourceBatch(*this)) {
        for (const auto& operation : operations) operation->run(state);
        return;
    }
    using View = Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>;
    RetainedBindings<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> views(count);
    bool assigned[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
    std::fill_n(assigned, count, false);
    bool published = false;
    auto flush = [&]() {
        if (!published) return;
        // Eligible operations cannot observe intermediate SRV bindings. Fetch
        // original views only if a gap/failed/conditional write needs them.
        if (std::find(assigned, assigned + count, false) != assigned + count) {
            RetainedBindings<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> original(count);
            GetShaderResourcesBatch(state, shader_type, first_slot, count, original.values);
            if (G->ModRuntimeOptimizationsEnabled() && !G->analyse_frame && !gLogDebug) {
                bool changed = false;
                for (UINT i = 0; i < count; ++i)
                    changed |= assigned[i] && views.values[i] != original.values[i];
                if (!changed)
                    return;
            }
            for (UINT i = 0; i < count; ++i)
                if (!assigned[i])
                    views.values[i] = std::exchange(original.values[i], nullptr);
        }
        SetShaderResourcesBatch(state, shader_type, first_slot, count, views.values);
    };
    try {
        for (const auto& operation : operations) {
            DeferredBinding binding;
            binding.view_only = G->ModRuntimeOptimizationsEnabled();
            operation->RunWithBinding(state, &binding);
            if (!binding.assigned) continue;
            const UINT index = operation->BatchTarget(BatchDirection::Bind).slot - first_slot;
            if (index >= count) continue;
            View view;
            if (binding.view && FAILED(binding.view.As(&view))) continue;
            if (views.values[index]) views.values[index]->Release();
            views.values[index] = view.Detach();
            assigned[index] = true;
            published = true;
        }
    } catch (...) {
        // Original sequential execution already published earlier successful
        // operations. Preserve that prefix even if a later allocation throws.
        if (published) flush();
        throw;
    }
    flush();
}

void ShaderResourceFetchBatch::run(CommandListState* state)
{
    if (!state || !state->mOrigContext1) return;
    if (!ValidShaderResourceBatch(*this)) {
        for (const auto& operation : operations) operation->run(state);
        return;
    }
    RetainedBindings<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> views(count);
    GetShaderResourcesBatch(state, shader_type, first_slot, count, views.values);
    for (const auto& operation : operations) {
        const UINT index = operation->BatchTarget(BatchDirection::Fetch).slot - first_slot;
        if (index >= count) continue;
        Microsoft::WRL::ComPtr<ID3D11Resource> resource;
        auto* view = views.values[index];
        if (view) view->GetResource(resource.GetAddressOf());
        operation->RunWithSource(state, resource.Get(), view);
    }
}

static bool StaticBatchIndex(const ResourceCopyTarget& target)
{
    // A null-output static probe does not evaluate variables or consume random
    // state. A runtime pool expression may read a slot written earlier in a
    // bind run, so such an operation is an execution barrier.
    return !target.pool_dynamic_index_expression || target.pool_dynamic_index_expression->static_evaluate(nullptr);
}

static bool BatchableSlotOperation(const ResourceCopyOperation& operation, bool bind)
{
    if (typeid(operation) != typeid(ResourceCopyOperation) ||
        (operation.options & ResourceCopyOptions::SET_VIEWPORT))
        return false;
    const ResourceCopyTarget& slot = bind ? operation.dst : operation.src;
    const ResourceCopyTarget& custom = bind ? operation.src : operation.dst;
    return slot.type == ResourceCopyTargetType::SHADER_RESOURCE &&
        slot.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE && !slot.slot_expression &&
        slot.slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT &&
        slot.shader_type && wcschr(L"vhdgpc", slot.shader_type) &&
        (custom.type == ResourceCopyTargetType::CUSTOM_RESOURCE ||
            (bind && custom.type == ResourceCopyTargetType::EMPTY)) &&
        custom.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE && StaticBatchIndex(custom);
}

const ResourceCopyTarget& ResourceCopyOperation::BatchTarget(BatchDirection direction) const
{
	return direction == BatchDirection::Bind ? dst : src;
}

static bool is_batchable(const ResourceCopyOperation *op, BatchDirection direction)
{
	return direction == BatchDirection::Bind ? BatchableSlotOperation(*op, true) : BatchableSlotOperation(*op, false);
}

// Every branch of a chain has to drive the slot the first branch fixed.
static bool same_batch_target(const ResourceCopyOperation *op, const ResourceCopyOperation *first,
	BatchDirection direction)
{
	const ResourceCopyTarget &target = op->BatchTarget(direction);
	const ResourceCopyTarget &fixed = first->BatchTarget(direction);

	return target.shader_type == fixed.shader_type && target.slot == fixed.slot;
}

// Every branch was checked to drive the same slot,
// so the first one speaks for the chain.
const ResourceCopyTarget& ConditionalSlotCopyOperation::BatchTarget(BatchDirection direction) const
{
	return branches[0].op->BatchTarget(direction);
}

ConditionalSlotBranch* ConditionalSlotCopyOperation::MatchingBranch(CommandListState *state)
{
	for (auto &branch : branches) {
		if (!branch.condition || branch.condition->evaluate(state))
			return branch.op ? &branch : NULL; // NULL op: no branch taken
	}
	return NULL;
}

void ConditionalSlotCopyOperation::run(CommandListState* state)
{
    RunWithBinding(state, nullptr);
}

void ConditionalSlotCopyOperation::RunWithBinding(CommandListState* state, DeferredBinding* deferred)
{
    auto branch = MatchingBranch(state);
    if (branch)
        branch->op->RunWithBinding(state, deferred);
    else
        COMMAND_LIST_LOG(state, "%S: no branch taken, keeping the current binding\n", ini_line.c_str());
}

// Fetch direction:
// ShaderResourceFetchBatch already read the slot,
// and hands its contents to whichever branch matched.
void ConditionalSlotCopyOperation::RunWithSource(CommandListState *state, ID3D11Resource *src_resource, ID3D11View *src_view)
{
	ConditionalSlotBranch *branch = MatchingBranch(state);
	if (branch)
		branch->op->RunWithSource(state, src_resource, src_view);
	else
		COMMAND_LIST_LOG(state, "%S: no branch taken\n", ini_line.c_str());
}

// Whether an expression reads pipeline state (ps-t0, ps-t0->Width, ...).
// Inside a batch the binds of the run are deferred to its end,
// so such a condition would see the bindings from before the run,
// rather than the ones the lines above it just made.
static bool expression_reads_pipeline(CommandListEvaluatable *node)
{
	if (auto operand = dynamic_cast<CommandListOperand *>(node))
		return operand->type == ParamOverrideType::TEXTURE;
	if (auto op = dynamic_cast<CommandListOperator *>(node))
		return (op->lhs && expression_reads_pipeline(op->lhs.get()))
			|| (op->rhs && expression_reads_pipeline(op->rhs.get()));
	return false;
}

// An if/elif/else chain is registered in both of its section's lists,
// and the optimiser works on one list at a time.
// Only the half that belongs to the list being optimised may be folded into it.
// Otherwise a chain whose assignments are all "pre" would be folded again,
// into the post list, and applied a second time after the draw call.
enum class CommandListPhase {
	Pre,
	Post,
};

static const CommandList::Commands& branch_commands(const std::shared_ptr<CommandList> &pre,
	const std::shared_ptr<CommandList> &post, CommandListPhase phase)
{
	static const CommandList::Commands empty;
	const auto& list = phase == CommandListPhase::Pre ? pre : post;
	return list ? list->commands : empty;
}

// The one batchable operation a branch runs in this phase,
// or nullptr when the branch is not shaped for folding:
// it runs nothing, or more than one command,
// or a command that is not a batchable copy in this direction.
static std::shared_ptr<ResourceCopyOperation> extract_batchable_branch(const CommandList::Commands &commands,
	BatchDirection direction)
{
	if (commands.size() != 1)
		return nullptr;

	auto op = std::dynamic_pointer_cast<ResourceCopyOperation>(commands[0]);
	if (!op || !is_batchable(op.get(), direction))
		return nullptr;

	return op;
}

// A bind batch writes every slot in its range,
// so a chain that may leave its slot alone has to ask for the current binding,
// exactly as a plain unless_null line does.
// That happens when no branch is taken,
// or when an unless_null branch's source turns out to be null.
static bool chain_may_keep_binding(const std::vector<ConditionalSlotBranch> &branches)
{
	for (auto &branch : branches) {
		if (!branch.op || (branch.op->options & ResourceCopyOptions::UNLESS_NULL))
			return true;
	}

	return false;
}

// Appends one entry per branch of a simple if/elif/else chain.
// Fails unless every reachable branch runs exactly one batchable operation,
// on the slot the first branch fixed.
// The final empty else is allowed, and means "leave the current binding",
// which is the same thing unless_null already does for a batch.
static bool collect_conditional_chain(IfCommand *if_cmd, BatchDirection direction, CommandListPhase phase,
	std::vector<ConditionalSlotBranch> &out)
{
	if (expression_reads_pipeline(if_cmd->expression.evaluatable.get()))
		return false;

	auto op = extract_batchable_branch(branch_commands(if_cmd->true_commands_pre,
			if_cmd->true_commands_post, phase), direction);
	if (!op)
		return false;

	// out[0] always carries an operation,
	// since the empty else below is only appended after a real branch,
	// so it is the one that fixed the slot:
	if (!out.empty() && !same_batch_target(op.get(), out[0].op.get(), direction))
		return false;

	out.push_back({ &if_cmd->expression, op });

	const CommandList::Commands &else_commands = branch_commands(if_cmd->false_commands_pre,
			if_cmd->false_commands_post, phase);
	if (else_commands.empty()) {
		out.push_back({ nullptr, nullptr });
		return true;
	}

	if (if_cmd->has_nested_else_if) {
		auto nested_if = else_commands.size() == 1
			? std::dynamic_pointer_cast<IfCommand>(else_commands[0]) : nullptr;

		return nested_if && collect_conditional_chain(nested_if.get(), direction, phase, out);
	}

	auto else_op = extract_batchable_branch(else_commands, direction);
	if (!else_op || !same_batch_target(else_op.get(), out[0].op.get(), direction))
		return false;

	out.push_back({ nullptr, else_op });
	return true;
}

// Folds an if/elif/else chain whose every reachable branch drives one slot,
// into a single operation that can take its place inside a batch.
// Returns nullptr when the chain is not shaped for that.
static std::shared_ptr<ResourceCopyOperation> fold_conditional_slot_chain(const std::shared_ptr<IfCommand> &if_cmd,
	BatchDirection direction, CommandListPhase phase)
{
	auto folded = std::make_shared<ConditionalSlotCopyOperation>();

	if (!collect_conditional_chain(if_cmd.get(), direction, phase, folded->branches))
		return nullptr;

	folded->direction = direction;
	if (chain_may_keep_binding(folded->branches))
		folded->options |= ResourceCopyOptions::UNLESS_NULL;
	folded->ini_line = if_cmd->ini_line;
	folded->source_if = if_cmd;

	return folded;
}

// An operation that ends up outside any batch goes back into the list as it was.
// For a folded if/elif/else chain that is the original IfCommand,
// so it runs and logs exactly as before.
static std::shared_ptr<CommandListCommand> unbatched(const std::shared_ptr<ResourceCopyOperation> &op)
{
	if (auto folded = std::dynamic_pointer_cast<ConditionalSlotCopyOperation>(op))
		return folded->source_if;
	return op;
}

void merge_shader_resource_batches(CommandList* command_list)
{
    if (!command_list) return;
    CommandList::Commands output;
    std::vector<std::shared_ptr<ResourceCopyOperation>> run;
    BatchDirection direction = BatchDirection::Bind;
    const CommandListPhase phase = command_list->post ? CommandListPhase::Post : CommandListPhase::Pre;
    wchar_t stage = L'\0';
    auto flush = [&]() {
        if (run.size() == 1) output.push_back(unbatched(run.front()));
        else if (!run.empty()) {
            std::shared_ptr<ShaderResourceBatch> batch;
            if (direction == BatchDirection::Bind) batch = std::make_shared<ShaderResourceBindBatch>();
            else batch = std::make_shared<ShaderResourceFetchBatch>();
            batch->shader_type = stage;
            UINT first = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, last = 0;
            for (const auto& operation : run) {
                const UINT slot = operation->BatchTarget(direction).slot;
                first = (std::min)(first, slot);
                last = (std::max)(last, slot);
            }
            batch->first_slot = first;
            batch->count = last - first + 1;
            batch->operations = run; // Preserve original order across gaps/aliases.
            batch->ini_line = run.front()->ini_line + L" ... +" + std::to_wstring(run.size() - 1);
            output.push_back(std::move(batch));
        }
        run.clear();
    };
    for (const auto& command : command_list->commands) {
        auto operation = std::dynamic_pointer_cast<ResourceCopyOperation>(command);
        BatchDirection next_direction = BatchDirection::Bind;
        if (operation) {
            if (BatchableSlotOperation(*operation, false)) next_direction = BatchDirection::Fetch;
            else if (!BatchableSlotOperation(*operation, true)) operation.reset();
        } else if (auto if_command = std::dynamic_pointer_cast<IfCommand>(command)) {
            for (BatchDirection candidate : { BatchDirection::Bind, BatchDirection::Fetch }) {
                operation = fold_conditional_slot_chain(if_command, candidate, phase);
                if (operation) { next_direction = candidate; break; }
            }
        }
        if (!operation) {
            flush();
            output.push_back(command);
            continue;
        }
        const wchar_t next_stage = operation->BatchTarget(next_direction).shader_type;
        if (!run.empty() && (next_direction != direction || next_stage != stage)) flush();
        direction = next_direction;
        stage = next_stage;
        run.push_back(std::move(operation));
    }
    flush();
    if (output.size() < command_list->commands.size())
        command_list->commands = std::move(output);
}

static void GetSlotRange(CommandListState *state, ResourceCopyTarget &target, unsigned first, unsigned count,
		ID3D11View **views, ID3D11Buffer **buffers, UINT *cb_offsets, UINT *cb_sizes)
{
	ID3D11DeviceContext1 *context = state->mOrigContext1;

	switch (target.type) {
	case ResourceCopyTargetType::SHADER_RESOURCE:
		GetShaderResourcesBatch(state, target.shader_type, first, count, (ID3D11ShaderResourceView**)views);
		break;
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
        if (state->slot_batch_stats) ++state->slot_batch_stats->uav_get_calls;
		if (target.shader_type == L'c')
			context->CSGetUnorderedAccessViews(first, count, (ID3D11UnorderedAccessView**)views);
		else if (target.shader_type == L'p')
			context->OMGetRenderTargetsAndUnorderedAccessViews(0, NULL, NULL, first, count, (ID3D11UnorderedAccessView**)views);
		else
			LogUnknownShaderStage(target.shader_type);
		break;
	case ResourceCopyTargetType::CONSTANT_BUFFER:
        if (state->slot_batch_stats) ++state->slot_batch_stats->cb_get_calls;
		GetCommandConstantBuffers(state, target.shader_type, first, count, buffers, cb_offsets, cb_sizes);
		// Same unit conversion as GetResource(): constants -> bytes
		for (unsigned i = 0; i < count; i++) {
			cb_offsets[i] *= 16;
			cb_sizes[i] *= 16;
		}
		break;
	}
}

static void SetSlotRange(CommandListState *state, ResourceCopyTarget &target, unsigned first, unsigned count,
		ID3D11View *const *views, ID3D11Buffer *const *buffers, const UINT *cb_offsets, const UINT *cb_sizes)
{
	ID3D11DeviceContext1 *context = state->mOrigContext1;
	UINT uav_counters[D3D11_1_UAV_SLOT_COUNT]; // TODO: Allow these to be set
	UINT cb_first[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
	UINT cb_counts[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
	bool cb_regions = false;

	if (target.type == ResourceCopyTargetType::CONSTANT_BUFFER) {
		// Same split as SetResource(): a region of a buffer needs
		// XXSetConstantBuffers1, and the windows it takes are per slot, so one
		// region in the range sends every slot through it. Without one the
		// plain call stays, which a driver lacking constant buffer offsetting
		// support cannot drop.
		for (unsigned i = 0; i < count; i++) {
			if (cb_sizes[i]) {
				// Bytes -> constants of 16 bytes each, as in SetResource():
				cb_first[i] = cb_offsets[i] / 16;
				cb_counts[i] = cb_sizes[i] / 16;
				cb_regions = true;
			} else {
				// No region: the widest window there is, which the runtime
				// intersects with the buffer to bind all of it.
				cb_first[i] = 0;
				cb_counts[i] = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
			}
		}
	}

	switch (target.type) {
	case ResourceCopyTargetType::SHADER_RESOURCE:
		SetShaderResourcesBatch(state, target.shader_type, first, count, (ID3D11ShaderResourceView *const *)views);
		break;
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
        if (state->slot_cache)
            state->slot_cache->OnOutputsChanged();
        if (state->slot_batch_stats) ++state->slot_batch_stats->uav_set_calls;
		std::fill_n(uav_counters, count, UINT(-1));
		if (target.shader_type == L'c') {
			if (state->custom_shader_scope && std::any_of(views, views + count, [](auto* view) { return view != nullptr; }))
				BeforeCustomShaderOutputWrite(state);
			context->CSSetUnorderedAccessViews(first, count, (ID3D11UnorderedAccessView *const *)views, uav_counters);
		} else if (target.shader_type == L'p') {
			BeforeCustomShaderOutputWrite(state);
			context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, NULL, NULL,
				first, count, (ID3D11UnorderedAccessView *const *)views, uav_counters);
		} else
			LogUnknownShaderStage(target.shader_type);
		break;
	case ResourceCopyTargetType::CONSTANT_BUFFER:
		if (state->slot_batch_stats) {
			if (cb_regions) ++state->slot_batch_stats->cb1_set_calls;
			else ++state->slot_batch_stats->cb_set_calls;
		}
		SetCommandConstantBuffers(state, target.shader_type, first, count, buffers,
			cb_regions ? cb_first : nullptr, cb_regions ? cb_counts : nullptr);
		break;
	}
}


static CommandListCommand* parse_slot_range_operation(const wchar_t* section, ResourceCopyTarget& dst,
    ResourceCopyTarget& src, ResourceCopyOptions options, CommandList*, const wstring*)
{
    const bool bind = dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE;
    const auto& slots = bind ? dst : src;
    auto& other = bind ? src : dst;
    const bool pool = other.type == ResourceCopyTargetType::POOL &&
        other.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE;
    const bool custom = other.type == ResourceCopyTargetType::CUSTOM_RESOURCE &&
        other.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE;
    if ((bind && !pool && !custom && other.type != ResourceCopyTargetType::EMPTY) || (!bind && !pool) ||
        (!slots.range_start || (other.type == ResourceCopyTargetType::POOL && !pool))) {
        LogOverlayW(LOG_WARNING, L"Invalid slot range assignment in [%ls]\n", section);
        return nullptr;
    }
    if (!(options & ResourceCopyOptions::COPY_TYPE_MASK))
        options |= bind ? ResourceCopyOptions::REFERENCE : ResourceCopyOptions::COPY;
    if (bind && other.type != ResourceCopyTargetType::EMPTY && (options & ResourceCopyOptions::REFERENCE)) {
        D3D11_RESOURCE_MISC_FLAG misc = static_cast<D3D11_RESOURCE_MISC_FLAG>(0);
        const auto flags = dst.BindFlags(nullptr, &misc);
        auto* endpoint = GetFlagsEndpoint(other);
        if (!endpoint || !endpoint->AddFlags(flags, misc, true)) return nullptr;
    }
    auto operation = std::make_unique<SlotRangeCopyOperation>();
    operation->src = std::move(src);
    operation->dst = std::move(dst);
    operation->options = options;
    return operation.release();
}

class SlotRangeCacheLease {
    std::mutex& mutex;
    std::vector<SlotRangeCopyCacheEntry>& available;
public:
    std::vector<SlotRangeCopyCacheEntry> entries;
    SlotRangeCacheLease(std::mutex& mutex, std::vector<SlotRangeCopyCacheEntry>& available)
        : mutex(mutex), available(available)
    {
        std::lock_guard<std::mutex> lock(mutex);
        entries.swap(available);
    }
    ~SlotRangeCacheLease()
    {
        // A simultaneous invocation may already have returned its own cache.
        // Retain either complete cache; release the spare after dropping lock.
        std::lock_guard<std::mutex> lock(mutex);
        if (available.empty()) available.swap(entries);
    }
};

class SlotRangeIndent {
    CommandListState& state;
public:
    explicit SlotRangeIndent(CommandListState& state) : state(state) { state.extra_indent += 2; }
    ~SlotRangeIndent() { state.extra_indent -= 2; }
};

struct SlotRangeBindings {
    static constexpr unsigned capacity = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    std::array<Microsoft::WRL::ComPtr<ID3D11View>, capacity> views;
    std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, capacity> buffers;
    std::array<UINT, capacity> offsets = {}, sizes = {};

    void Fetch(CommandListState* state, ResourceCopyTarget& target, unsigned first, unsigned count)
    {
        ID3D11View* raw_views[capacity] = {};
        ID3D11Buffer* raw_buffers[capacity] = {};
        GetSlotRange(state, target, first, count, raw_views, raw_buffers, offsets.data(), sizes.data());
        for (unsigned i = 0; i < count; ++i) {
            views[i].Attach(raw_views[i]);
            buffers[i].Attach(raw_buffers[i]);
        }
    }
    void FetchSrvTail(CommandListState* state, wchar_t shader_type, unsigned first, unsigned offset, unsigned count)
    {
        const unsigned remaining = count - offset;
        ID3D11ShaderResourceView* original[capacity];
        std::fill_n(original, remaining, nullptr);
        GetShaderResourcesBatch(state, shader_type, first + offset, remaining, original);
        for (unsigned i = 0; i < remaining; ++i)
            views[offset + i].Attach(original[i]);
    }
    void Publish(CommandListState* state, ResourceCopyTarget& target, unsigned first, unsigned count)
    {
        ID3D11View* raw_views[capacity] = {};
        ID3D11Buffer* raw_buffers[capacity] = {};
        for (unsigned i = 0; i < count; ++i) {
            raw_views[i] = views[i].Get(); raw_buffers[i] = buffers[i].Get();
        }
        SetSlotRange(state, target, first, count, raw_views, raw_buffers, offsets.data(), sizes.data());
    }
    bool Assign(unsigned index, bool cb, const DeferredBinding& binding)
    {
        if (cb) {
            Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
            if (binding.resource && FAILED(binding.resource.As(&buffer))) return false;
            buffers[index] = std::move(buffer);
            offsets[index] = binding.offset;
            sizes[index] = binding.size;
        } else {
            views[index] = binding.view;
        }
        return true;
    }
};

static ResourceCopyTarget RangeSlotTarget(const ResourceCopyTarget& range, unsigned slot)
{
    ResourceCopyTarget target = range;
    target.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;
    target.range_start.reset(); target.range_end.reset(); target.slot_expression.reset();
    target.slot = slot;
    return target;
}

static void LogSlotRangeElement(CommandListState* state, const ResourceCopyTarget& target, unsigned slot,
    const wchar_t* resource_name, ResourceCopyOptions options, bool bind, bool skipped)
{
    if (!G->analyse_frame) return;
    const char* kind = target.type == ResourceCopyTargetType::CONSTANT_BUFFER ? "cb" :
        target.type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW ? "u" : "t";
    char name[16];
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%cs-%s%u", static_cast<char>(target.shader_type), kind, slot);
    const char* mode = (options & ResourceCopyOptions::COPY_MASK) ? "copy" : "ref";
    if (bind)
        COMMAND_LIST_LOG(state, "  %s = %s %S%s\n", name, mode, resource_name, skipped ? ": source is NULL, keeping current binding" : "");
    else
        COMMAND_LIST_LOG(state, "  %S = %s %s%s\n", resource_name, mode, name, skipped ? ": source is NULL, keeping current resource" : "");
}

bool SlotRangeCopyOperation::optimise(HackerDevice* device)
{
    bool changed = false;
    for (ResourceCopyTarget* target : {&src, &dst}) {
        for (const auto& expression : {target->range_start, target->range_end, target->pool_dynamic_index_expression})
            if (expression) changed = expression->optimise(device) || changed;
    }
    return changed;
}

bool SlotRangeCopyOperation::BindElement(CommandListState* state, SlotRangeBindings& bindings,
    SlotRangeCopyCacheEntry& entry, unsigned index, ResourceCopyTarget target, CustomResource* element, bool fast_ref)
{
    if (!entry.operation) entry.operation = std::make_unique<ResourceCopyOperation>();
    auto& operation = *entry.operation;
    operation.options = options; operation.ini_line = ini_line;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    UINT stride = 0, offset = 0, size = 0;
    bool size_is_length = false;
    UINT source_original_stride = 0;
    ResourceOriginalMetadata original_metadata;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    const bool cb = dst.type == ResourceCopyTargetType::CONSTANT_BUFFER;


    ResourceCopyTarget source;
    source.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
    source.SetCustomResource(element);
    source.forbid_view_cache = src.forbid_view_cache;
    ID3D11View* raw = nullptr;
    if (element) resource.Attach(source.GetResource(state, &raw, &stride, &offset, &format, &size,
        (options & ResourceCopyOptions::REFERENCE) ? &target : nullptr, &size_is_length, &source_original_stride, &original_metadata));
    view.Attach(raw);
    const bool skip = !resource && (options & ResourceCopyOptions::UNLESS_NULL);
    LogSlotRangeElement(state, dst, target.slot, element ? element->name.c_str() : L"null", options, true, skip);
    if (skip) return false;
    operation.src = source; operation.dst = target;
    const auto key = SlotRangeCopyCacheEntry::ViewKey(resource.Get(), stride, offset, format, size,
        static_cast<unsigned>(options), source.forbid_view_cache, size_is_length);
    if (key != entry.view_key)
        operation.ClearCachedView();
    entry.view_key = key;
    DeferredBinding result;
    // A captured matching source view preserves its exact mip/array/buffer window.
    Microsoft::WRL::ComPtr<ID3D11View> typed;
    if (fast_ref && !size_is_length && !cb && view && ViewMatchesResource(view.Get(), resource.Get())) {
        if (dst.type == ResourceCopyTargetType::SHADER_RESOURCE) {
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
            if (SUCCEEDED(view.As(&srv))) typed = srv;
        } else {
            Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
            if (SUCCEEDED(view.As(&uav))) typed = uav;
        }
    }
    if (typed) {
        result.resource = resource; result.view = typed; result.assigned = true;
        ++Profiling::resource_reference_copies;
    } else {
        SlotRangeIndent indent(*state);
        operation.CopyResourceToResource(state, resource.Get(), view.Get(), stride, offset, format, size, nullptr, &result, false, size_is_length, source_original_stride, original_metadata);
    }
    if (result.assigned && bindings.Assign(index, cb, result)) return true;

    return false;
}

void SlotRangeCopyOperation::FetchElement(CommandListState* state, SlotRangeBindings& bindings,
    SlotRangeCopyCacheEntry& entry, unsigned index, ResourceCopyTarget target, unsigned pool_index, bool fast_ref)
{
    if (!entry.operation) entry.operation = std::make_unique<ResourceCopyOperation>();
    auto& operation = *entry.operation;
    operation.options = options; operation.ini_line = ini_line;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11View> view;
    UINT offset = 0, size = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    const bool cb = src.type == ResourceCopyTargetType::CONSTANT_BUFFER;
    CustomResource* element = nullptr;

    if (cb) {
        resource = bindings.buffers[index]; offset = bindings.offsets[index]; size = bindings.sizes[index];
    } else {
        view = bindings.views[index];
        if (view) view->GetResource(resource.GetAddressOf());
    }
    // Resolving an assignment would update expiration/type/lazy state.
    // A skipped null source must not even acquire that destination.
    if (!resource && (options & ResourceCopyOptions::UNLESS_NULL)) {
        LogSlotRangeElement(state, src, target.slot, dst.custom_resource_pool->name.c_str(), options, false, true);
        return;
    }
    element = PoolRangeElement(dst.custom_resource_pool, pool_index, 0, true);
    if (!element) return;
    ResourceCopyTarget destination;
    destination.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
    destination.SetCustomResource(element);
    LogSlotRangeElement(state, src, target.slot, element->name.c_str(), options, false, false);
    operation.src = target; operation.dst = destination;
    SlotRangeIndent indent(*state);
    if (fast_ref) {
        DeferredBinding result;
        operation.CopyResourceToResource(state, resource.Get(), view.Get(), 0, offset, format, size,
            nullptr, &result, true);
        if (result.assigned) {
            // A captured CB window is metadata of the pool element.
            // Plain ref rebinding that element still binds the whole CB.
            if (cb && resource) { result.offset = offset; result.size = size; }
            destination.SetResource(state, result.resource.Get(), result.view.Get(), result.stride,
                result.offset, result.format, result.size, result.size_is_length, &result.original_metadata);
        }
    } else {
        operation.CopyResourceToResource(state, resource.Get(), view.Get(), 0, offset, format, size);
    }

}

void SlotRangeCopyOperation::run(CommandListState* state)
{
    if (!state || !state->mOrigDevice1 || !state->mOrigContext1) return;
    COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());
    const bool bind = dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE;
    ResourceCopyTarget slots = bind ? dst : src;
    ResourceCopyTarget other = bind ? src : dst;
    const bool pool = other.type == ResourceCopyTargetType::POOL;
    unsigned first = 0, count = 0, pool_first = 0, pool_count = 0;
    if (!slots.ResolveRange(state, &first, &count)) return;
    if (pool && !other.ResolveRange(state, &pool_first, &pool_count)) return;
    if (pool && count != pool_count) {
        LogOverlayW(LOG_WARNING, L"Slot range and pool range sizes differ\n - %ls\n", ini_line.c_str());
        return;
    }
    const unsigned pool_size = pool ? other.RangeLimit() : 0;
    const auto invalid = [&]() {
        LogOverlayW(LOG_WARNING, L"Incompatible slot/pool range bounds\n - %ls\n", ini_line.c_str());
    };
    if (!count || first >= slots.RangeLimit() || count > slots.RangeLimit() - first ||
        count > SlotRangeBindings::capacity) { invalid(); return; }

    SlotRangeCacheLease cache(cache_mutex, available_cache);
    cache.entries.resize((std::max)(cache.entries.size(), static_cast<size_t>(count)));
    SlotRangeBindings bindings;
    const int plain_ref = static_cast<int>(ResourceCopyOptions::REFERENCE) |
        static_cast<int>(ResourceCopyOptions::UNLESS_NULL) | static_cast<int>(ResourceCopyOptions::NO_VIEW_CACHE);
    const bool fast_ref = !(static_cast<int>(options) & ~plain_ref);
    // Plain SRV references do not change pipeline bindings until Publish.
    bool needs_previous_srvs = bind && slots.type == ResourceCopyTargetType::SHADER_RESOURCE &&
        fast_ref && (options & ResourceCopyOptions::REFERENCE) && !other.pool_dynamic_index_expression &&
        G->ModRuntimeOptimizationsEnabled();
    if (!needs_previous_srvs)
        bindings.Fetch(state, slots, first, count);
    const auto preserve_tail = [&](unsigned offset) {
        if (needs_previous_srvs) {
            bindings.FetchSrvTail(state, slots.shader_type, first, offset, count);
            needs_previous_srvs = false;
        }
    };
    CustomResource* single = bind && other.type == ResourceCopyTargetType::CUSTOM_RESOURCE ? other.GetCustomResource(state) : nullptr;
    bool published = false;
    unsigned i = 0;
    try {
        for (; i < count; ++i) {
            auto target = RangeSlotTarget(slots, first + i);
            auto& entry = cache.entries[i];
            const unsigned physical = pool ? static_cast<unsigned>((static_cast<uint64_t>(pool_first) + i) % pool_size) : 0;
            if (bind) {
                auto* source = pool ? PoolRangeElement(other.custom_resource_pool, pool_first, i, false) : single;
                if (BindElement(state, bindings, entry, i, std::move(target), source, fast_ref))
                    published = true;
                else
                    preserve_tail(i);
            } else {
                FetchElement(state, bindings, entry, i, std::move(target), physical, fast_ref);
            }
        }
    } catch (...) {
        if (bind && published) {
            // The unprocessed suffix is needed when publishing a successful prefix.
            preserve_tail(i);
            bindings.Publish(state, slots, first, count);
        }
        throw;
    }
    if (bind) bindings.Publish(state, slots, first, count);
}

// DX12ModRuntimeLoad.cpp: mod runtime ini load/reload, config-driven index builders and runtime snapshots.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "ConfiguredTextureSlots.h"
#include "IniSpatialPool.h"
#include "IniLogSettings.h"
#include "IniVariableNames.h"
#include "DxgiFormatNames.h"
#include "IniResourceData.h"
#include "SSMTOverlayText.h"
#include "DX12ModRuntimeInternal.h"
#include "../Proxy/DX12LoadLibraryRedirect.h"
#include "../Proxy/DX12ExtraLibraries.h"
#include "DX12PoolResources.h"
#include "DX12DHashGpu.h"
#include "bounded_path_format.h"
#include "DX12ShaderFixIndex.h"
#include "DX12ShaderFixFiles.h"
#include "DX12DispatchCommandLists.h"
#include "DX12ClearCommandLists.h"
#include "DX12DispatchConstantBuffer.h"
#include "DX12InheritedComputeViews.h"
#include "DX12FrameBufferSnapshots.h"
#include "DX12ShaderRegexCache.h"
#include "ShaderTools/DX12DxilPsEpilogue.h"
#include "Config/DX12ShaderDirectory.h"
#include "Core/DX12RecordingVariants.h"
#include "Presentation/DX12DeviceWindowHooks.h"
#include "ShaderDirectory.h"
#include "../../common/FxcShaderCompiler.h"

namespace {
// A branch-free draw list can be reduced once, including aborts returned by its
// children. Keep other commands on the normal executor: resource reads, local
// scopes and CustomShader state must be resolved at their own execution point.
bool IsStaticDrawSection(const Bunny::IniSection &section)
{
	const bool shader = Bunny::MigotoCommandListParserText::StartsWithI(section.name, L"ShaderOverride");
	const bool regex = Bunny::MigotoCommandListParserText::StartsWithI(section.name, L"ShaderRegex");
	if (!shader && !regex && !Bunny::MigotoCommandListParserText::StartsWithI(section.name, L"CommandList"))
		return false;
	for (const auto &entry : section.entries) {
		if (!entry.hasEquals)
			return false;
		auto key = Bunny::IniDocumentText::ToLower(entry.key);
		if ((shader && (key == L"hash" || key == L"filter_index" || key == L"model" || key == L"allow_duplicate_hash")) ||
			(regex && (key == L"shader_model" || key == L"exclude_hash" || key == L"filter_index" || key == L"temps")))
			continue;
		if (key.starts_with(L"pre "))
			key = Bunny::IniDocumentText::Trim(key.substr(4));
		else if (key.starts_with(L"post "))
			key = Bunny::IniDocumentText::Trim(key.substr(5));
		if (key != L"handling" && key != L"run" && key != L"draw" && key != L"drawindexed" &&
			key != L"drawinstanced" && key != L"drawindexedinstanced")
			return false;
	}
	return true;
}

std::optional<Bunny::StaticShaderDrawCommands> CompileStaticDraw(const Bunny::IniDocument &ini,
	Bunny::CpuCommandLists &lists, const std::wstring &section, bool postDrawsEnabled)
{
	using Kind = Bunny::CommandListActionKind;
	Bunny::StaticShaderDrawCommands commands;
	bool supported = true;
	const auto allow = [&](const std::wstring &name) {
		if (!lists.contains(Bunny::IniDocumentText::ToLower(name)) && ini.FindSection(name.c_str()))
			supported = false;
		return supported;
	};
	for (bool post : {false, true}) {
		auto &actions = post ? commands.post : commands.pre;
		const auto emit = [&](auto &, const Bunny::CommandListAction &action) {
			if (action.kind == Kind::HandlingSkip) {
				if (!post) {
					commands.skip = true;
					actions.push_back(action);
				}
			} else if ((action.kind == Kind::Draw || action.kind == Kind::DrawIndexed) && action.drawExpressions.empty()) {
				if (!post || postDrawsEnabled) {
					actions.push_back(action);
					actions.back().beforeOriginalDraw = !post;
				}
			} else {
				supported = false;
			}
		};
		(post ? commands.aborts.post : commands.aborts.pre) = !Bunny::RunCpuCommandPhase(lists, section, post, allow, emit);
	}
	if (!supported)
		return std::nullopt;
	return commands;
}

template<class Lists>
std::unordered_set<std::wstring> FindDrawPhaseCallers(const Lists &lists, std::vector<std::wstring> pending = {},
	const std::unordered_map<std::wstring, std::vector<std::wstring>> *proxySources = nullptr)
{
	using Kind = Bunny::CommandListActionKind;
	std::unordered_multimap<std::wstring, std::wstring> callers;
	if (proxySources) {
		for (const auto &[dst, sources] : *proxySources) {
			for (const auto &src : sources)
				callers.emplace(Bunny::IniDocumentText::ToLower(src), dst);
		}
	}
	for (const auto &[name, body] : lists) {
		for (const auto *phase : {&body.pre, &body.post}) {
			for (const auto &action : *phase) {
				if (action.kind == Kind::HandlingAbort || action.kind == Kind::SetCommandListProxy)
					pending.push_back(name);
				else if (action.kind == Kind::Run)
					callers.emplace(Bunny::IniDocumentText::ToLower(action.commandList), name);
			}
		}
	}
	std::unordered_set<std::wstring> affected;
	while (!pending.empty()) {
		auto name = std::move(pending.back());
		pending.pop_back();
		if (!affected.insert(name).second)
			continue;
		const auto [first, last] = callers.equal_range(name);
		for (auto it = first; it != last; ++it)
			pending.push_back(it->second);
	}
	return affected;
}

bool MatchesGraphicsShader(const Bunny::ShaderRegexConfig &group)
{
	return std::ranges::any_of(group.shaderModels, [](const auto &model) { return !model.starts_with("cs_"); });
}

void FoldStaticShaderDrawAborts(const Bunny::IniDocument &ini, const std::vector<std::wstring> &roots,
	Bunny::ShaderOverrideMap &overrides, Bunny::ShaderRegexMap &regexes,
	const Bunny::CommandListProxyGraph &proxyGraph)
{
	auto lists = Bunny::CompilePhasedCommandLists<Bunny::CpuCommandLists>(ini, roots, false,
		[&](const auto &name) {
			return !proxyGraph.destinations.contains(name) && IsStaticDrawSection(*ini.FindSection(name.c_str()));
		},
		[](const auto &) { return true; });
	const auto staticAborts = FindDrawPhaseCallers(lists);
	// Initialization and F10 publish the stage gates before loading this generation.
	const bool postDrawsEnabled = DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawPost);
	for (auto &[hash, config] : overrides) {
		if (config.mergedSections.size() > 1)
			continue;
		if (!staticAborts.contains(Bunny::IniDocumentText::ToLower(config.section)))
			continue;
		if (auto commands = CompileStaticDraw(ini, lists, config.section, postDrawsEnabled); commands && commands->aborts.Any())
			config.ApplyStaticDraw(*commands);
	}
	// The matched group order is specific to each shader. Keep phase bodies
	// separate until PSO matching so a preceding link can stop one phase.
	for (auto &[name, group] : regexes) {
		if (staticAborts.empty() || !MatchesGraphicsShader(group) || !lists.contains(Bunny::IniDocumentText::ToLower(name)))
			continue;
		if (auto commands = CompileStaticDraw(ini, lists, name, postDrawsEnabled))
			group.staticDraw = std::make_shared<const Bunny::StaticShaderDrawCommands>(std::move(*commands));
	}

}

std::shared_ptr<const Bunny::DynamicShaderDrawProgram> BuildPhasedShaderDraws(const Bunny::IniDocument &ini,
	Bunny::ShaderOverrideMap &overrides, Bunny::ShaderRegexMap &regexes, const DX12CustomShaderElementMap &elements,
	MigotoCommandVmUtils::GlobalVariables &declarations, const Bunny::CommandListProxyGraph &proxyGraph,
	std::optional<unsigned> huntingMode = {})
{
	if (overrides.empty() && regexes.empty())
		return {};
	const bool hasAbort = std::ranges::any_of(ini.Sections(), [](const auto &section) {
		return std::ranges::any_of(section.entries, [](const auto &entry) {
			return entry.hasEquals && !_wcsicmp(entry.value.c_str(), L"abort") &&
				(!_wcsicmp(entry.key.c_str(), L"handling") || !_wcsicmp(entry.key.c_str(), L"pre handling") ||
				 !_wcsicmp(entry.key.c_str(), L"post handling"));
		});
	});
	// Delegated geometry and variable writes must run at the original statement,
	// including the caller's explicitly phased actions.
	std::vector<std::wstring> delegated;
	for (const auto &dst : proxyGraph.destinations)
		delegated.push_back(dst);
	for (const auto &[name, element] : elements) {
		// A caller-scoped stencil reference must stay active through nested post draws.
		const auto &body = element.gameDrawBody;
		if ((element.callerGraphics && element.stencilRef) || (body && (body->callsChildren || !body->assignments.empty())))
			delegated.push_back(Bunny::IniDocumentText::ToLower(name));
	}
	// The flat draw executor runs only pre actions and queues named post lists.
	// Any direct post action (scalar, binding, resource, draw, clear, etc.) in a
	// shader or reachable command list needs the phased VM.
	std::unordered_set<std::wstring> postRoots;
	const auto hasPostAction = [](const std::vector<Bunny::CommandListAction> &actions) {
		return std::ranges::any_of(actions, [](const Bunny::CommandListAction &action) {
			return action.kind == Bunny::CommandListActionKind::PostVariableAssignment ||
				action.phase == Bunny::CommandListActionPhase::PostOnly ||
				(action.phase == Bunny::CommandListActionPhase::PreOnly &&
					(action.kind == Bunny::CommandListActionKind::Run ||
					 action.kind == Bunny::CommandListActionKind::CheckTextureOverride)) ||
				action.kind == Bunny::CommandListActionKind::DrawAutoStreamOut;
		});
	};
	const auto collectPostRoot = [&](const auto &config) {
		if (hasPostAction(config.actions))
			postRoots.insert(Bunny::IniDocumentText::ToLower(config.section));
	};
	for (const auto &[hash, config] : overrides)
		collectPostRoot(config);
	for (const auto &[name, group] : regexes)
		if (MatchesGraphicsShader(group))
			collectPostRoot(group);
	for (const auto &section : ini.Sections()) {
		if (!Bunny::MigotoCommandListParserText::IsExplicitCommandListSection(section.name))
			continue;
		const bool hasPostEntry = std::ranges::any_of(section.entries, [](const auto &entry) {
			if (!entry.hasEquals)
				return false;
			const std::wstring trimmedKey = Bunny::IniDocumentText::Trim(entry.key);
			if (!_wcsnicmp(trimmedKey.c_str(), L"post ", 5))
				return true;
			if (!_wcsicmp(trimmedKey.c_str(), L"run") &&
				!_wcsicmp(Bunny::IniDocumentText::Trim(entry.value).c_str(), L"RestoreOriginalTextures"))
				return true;
			return false;
		});
		if (hasPostEntry)
			delegated.push_back(Bunny::IniDocumentText::ToLower(section.name));
	}
	if (!hasAbort && delegated.empty() && postRoots.empty())
		return {};
	std::vector<std::wstring> roots;
	for (const auto &[hash, config] : overrides) {
		if (config.mergedSections.size() > 1) {
			for (const auto &sec : config.mergedSections)
				roots.push_back(sec);
		} else {
			roots.push_back(config.section);
		}
	}
	for (const auto &[name, group] : regexes)
		if (MatchesGraphicsShader(group))
			roots.push_back(name);
	if (hasAbort)
		FoldStaticShaderDrawAborts(ini, roots, overrides, regexes, proxyGraph);
	auto program = std::make_shared<Bunny::DynamicShaderDrawProgram>();
	program->dynamicRoots = std::move(postRoots);
	program->proxySources = proxyGraph.sourcesByDestination;
	program->lists = Bunny::CompilePhasedCommandLists<decltype(program->lists)>(ini, std::move(roots), true,
		[](const auto &) { return true; }, [](const auto &) { return true; }, &declarations, nullptr, huntingMode);
	const auto affected = FindDrawPhaseCallers(program->lists, std::move(delegated), &program->proxySources);
	for (auto &[hash, config] : overrides) {
		auto name = Bunny::IniDocumentText::ToLower(config.section);
		bool anyAffected = affected.contains(name);
		if (config.mergedSections.size() > 1) {
			for (size_t i = 1; i < config.mergedSections.size(); ++i) {
				const auto siblingKey = Bunny::IniDocumentText::ToLower(config.mergedSections[i]);
				anyAffected |= affected.contains(siblingKey);
				if (const auto sibIt = program->lists.find(siblingKey); sibIt != program->lists.end()) {
					auto &dst = program->lists[name];
					const auto &sib = sibIt->second;
					uint32_t dstMaxSlot = dst.sectionLocalSlot;
					for (const auto &a : dst.pre)
						dstMaxSlot = (std::max)(dstMaxSlot, a.branchLocalSlot);
					for (const auto &a : dst.post)
						dstMaxSlot = (std::max)(dstMaxSlot, a.branchLocalSlot);
					const uint32_t slotOffset = dstMaxSlot;
					const uint32_t sibSecSlot = sib.sectionLocalSlot;
					if (sibSecSlot != 0 && dst.sectionLocalSlot == 0)
						dst.sectionLocalSlot = sibSecSlot + slotOffset;
					if (sib.hasLateLocals || (sibSecSlot != 0 && !dst.pre.empty()))
						dst.hasLateLocals = true;
					auto remapSlot = [&](uint32_t slot) -> uint32_t {
						if (slot == 0)
							return 0;
						if (sibSecSlot != 0 && slot == sibSecSlot)
							return dst.sectionLocalSlot;
						return slot + slotOffset;
					};
					for (auto a : sib.pre) {
						a.branchLocalSlot = remapSlot(a.branchLocalSlot);
						dst.pre.push_back(std::move(a));
					}
					for (auto a : sib.post) {
						a.branchLocalSlot = remapSlot(a.branchLocalSlot);
						dst.post.push_back(std::move(a));
					}
				}
			}
		}
		if (!config.drawAborts.Any() && anyAffected) {
			program->dynamicRoots.insert(std::move(name));
			// A preceding conditional abort may make a top-level skip unreachable.
			config.handlingSkip = false;
		}
	}
	for (const auto &[name, group] : regexes)
		if (MatchesGraphicsShader(group) && !group.staticDraw && affected.contains(Bunny::IniDocumentText::ToLower(name)))
			program->dynamicRoots.insert(Bunny::IniDocumentText::ToLower(name));
	return program->dynamicRoots.empty() ? nullptr : std::move(program);
}
}

DXGI_FORMAT ParseDx12ResourceFormat(const std::wstring &format)
{
	auto value = Bunny::IniDocumentText::Trim(format);
	if (value.size() >= 12 && !_wcsnicmp(value.c_str(), L"DXGI_FORMAT_", 12))
		value.erase(0, 12);
	if (value.empty())
		return DXGI_FORMAT_UNKNOWN;
	// Keep decimal IDs (including the prefixed spelling) used in existing DX12 configs.
	wchar_t *end = nullptr;
	const auto numeric = std::wcstoul(value.c_str(), &end, 10);
	if (end != value.c_str() && !*end)
		return static_cast<DXGI_FORMAT>(numeric);
	const auto named = ParseFormatString(value.c_str(), false);
	return named == static_cast<DXGI_FORMAT>(-1) ? DXGI_FORMAT_UNKNOWN : named;
}


std::vector<DX12VertexLimitRaiseConfig> CollectVertexLimitRaiseConfigs(
	const Bunny::TextureOverrideMap &textureOverrides)
{
	std::vector<DX12VertexLimitRaiseConfig> configs;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			if (config.dimensions || !config.hasVertexLimitRaise || !config.overrideByteWidth)
				continue;
			DX12VertexLimitRaiseConfig out;
			out.section = config.originalSection.empty() ? config.section : config.originalSection;
			out.hasMatchCs = config.hasCsHash;
			out.matchCs = config.csHash;
			out.overrideByteStride = config.overrideByteStride;
			out.overrideVertexCount = config.overrideVertexCount;
			out.preSkinVertexCountOffsets = config.preSkinVertexCountOffsets;
			out.overrideByteWidth = config.overrideByteWidth;
			out.uavByteStride = config.uavByteStride;
			out.overrideNumElements = config.overrideNumElements;
			configs.push_back(out);
		}
	}
	return configs;
}


uint64_t GetPreSkinCsHash(const Bunny::TextureOverrideConfig &config)
{
	// cs_hash is the only spelling the parser accepts.
	return config.csHash;
}


bool IsComputePreSkinTextureOverride(const Bunny::TextureOverrideConfig &config)
{
	return config.hasCsHash && !config.preSkinMatchCsSrvHashes.empty() &&
		(!config.preSkinCsSrvResources.empty() || config.nativePaletteDrawCapture ||
		 !config.nativePreSkinCommandList.empty() || !config.nativePreSkinOutputResource.empty());
}


// Plan step 3.1: decide which TextureOverride sections are unconditional
// static texture replacements. A section qualifies when it only replaces the
// texture content (drawReplaceThisResource set), never observes the draw call
// (no draw-context match filters, no match_cs / pre-skin dependency), and runs
// no command lists or actions that could depend on the original texture.
bool TextureOverrideIsStaticReplacement(
	const Bunny::TextureOverrideConfig &config)
{
	if (config.drawReplaceThisResource.empty())
		return false;
	if (config.hasMatchVertexCount || config.hasMatchIndexCount ||
	    config.hasMatchInstanceCount || config.hasMatchFirstVertex ||
	    config.hasMatchFirstIndex || config.hasMatchFirstInstance ||
	    config.hasMatchUavBytes || config.hasCsHash ||
	    !config.preSkinMatchCsSrvHashes.empty() ||
	    !config.preSkinCsSrvResources.empty())
		return false;
	if (config.hasVertexLimitRaise)
		return false;
	if (!config.commandLists.pre.empty() ||
	    !config.commandLists.main.empty() ||
	    !config.commandLists.post.empty() ||
	    !config.actions.empty())
		return false;
	// Sections that also replace IB/VB or draw extra calls are not pure texture
	// swaps; keep those on the draw-time path.
	if (!config.indexBufferResource.empty() ||
	    !config.vertexBufferResources.empty())
		return false;
	return true;
}


static void BuildDx12PreSkinTextureOverrideIndex(
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, uint32_t> &sectionIds, const DX12CommandExecutionRuntimeSnapshot &snapshot,
	std::vector<DX12PreSkinTextureOverrideCandidate> *preSkinTextureOverrides,
	std::unordered_map<uint64_t, std::vector<size_t>> *matchCsTextureOverrideIndex)
{
	if (!preSkinTextureOverrides ||
	    !matchCsTextureOverrideIndex)
		return;

	preSkinTextureOverrides->clear();
	matchCsTextureOverrideIndex->clear();
	size_t candidateCount = 0;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			if (IsComputePreSkinTextureOverride(config))
				++candidateCount;
		}
	}
	preSkinTextureOverrides->reserve(candidateCount);
	matchCsTextureOverrideIndex->reserve(candidateCount);
	UINT64 order = 0;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			if (!IsComputePreSkinTextureOverride(config))
				continue;

			// Match plans outlive gModLock and can overlap F10. Reuse the
			// immutable parsed section already owned by the execution snapshot.
			DX12PreSkinTextureOverrideCandidate candidate;
			candidate.config = snapshot.textureOverridesBySectionId.at(sectionIds.at(config.section));
			candidate.hash = bucket.first;
			candidate.order = order++;
			candidate.identity = DX12PreSkinCandidateIdentityUtils::Build(
				config, bucket.first, candidate.order);
			const size_t index = preSkinTextureOverrides->size();
			preSkinTextureOverrides->push_back(std::move(candidate));
			(*matchCsTextureOverrideIndex)[GetPreSkinCsHash(config)].push_back(index);
		}
	}
}


void BuildDx12ExplicitMatchCsResourceIndex(
	const Bunny::TextureOverrideMap &textureOverrides,
	std::unordered_map<std::wstring, std::vector<std::wstring>> *resourceSections)
{
	if (!resourceSections)
		return;

	resourceSections->clear();
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			if (!config.hasCsHash)
				continue;
			for (const auto &item : config.preSkinCsSrvResources) {
				if (item.second.empty())
					continue;
				(*resourceSections)[Bunny::IniDocumentText::ToLower(item.second)].push_back(config.section);
			}
		}
	}
}


bool HasPreSkinTextureOverrideCandidates(
	const Bunny::TextureOverrideMap &textureOverrides,
	std::unordered_set<uint64_t> *matchCsHashes,
	bool *hasVlrWithoutMatchCs,
	bool *hasExplicitMatchCsUavBytes)
{
	if (matchCsHashes)
		matchCsHashes->clear();
	if (hasVlrWithoutMatchCs)
		*hasVlrWithoutMatchCs = false;
	if (hasExplicitMatchCsUavBytes)
		*hasExplicitMatchCsUavBytes = false;

	bool found = false;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			if (IsComputePreSkinTextureOverride(config)) {
				found = true;
				if (matchCsHashes)
					matchCsHashes->insert(GetPreSkinCsHash(config));
				continue;
			}
			if (config.hasVertexLimitRaise && config.overrideByteWidth) {
				found = true;
				if (hasVlrWithoutMatchCs)
					*hasVlrWithoutMatchCs = true;
			}
		}
	}
	return found;
}



bool ResourceBlockedByInactiveExplicitMatchCsLocked(
	const std::wstring &resourceName,
	const std::unordered_set<std::wstring> &activePreSkinSections)
{
	if (resourceName.empty())
		return false;

	auto indexed = gExplicitMatchCsResourceSections.find(Bunny::IniDocumentText::ToLower(resourceName));
	if (indexed == gExplicitMatchCsResourceSections.end())
		return false;

	for (const std::wstring &section : indexed->second) {
		if (activePreSkinSections.find(section) != activePreSkinSections.end())
			return false;
	}
	return true;
}


void BuildDx12VlrResourceCandidates(
	const Bunny::ResourceMap &resources,
	const std::unordered_map<std::wstring, std::vector<std::wstring>> &explicitMatchCsResourceSections,
	std::vector<std::wstring> *resourceCandidates)
{
	if (!resourceCandidates)
		return;

	resourceCandidates->clear();
	std::unordered_set<std::wstring> seen;
	for (const auto &item : resources) {
		if (!ResourceConfigLooksLikeBuffer(item.second))
			continue;
		if (explicitMatchCsResourceSections.find(Bunny::IniDocumentText::ToLower(item.first)) !=
		    explicitMatchCsResourceSections.end())
			continue;
		if (!seen.insert(item.first).second)
			continue;
		resourceCandidates->push_back(item.first);
	}
}


static std::filesystem::path ShaderFixesDirectory(const Bunny::IniDocument &ini, const wchar_t *configPath, bool &configured)
{
	std::wstring value;
	configured = ini.GetString(L"Rendering", L"override_directory", &value);
	if (configured || !configPath || !*configPath)
		return migoto::ResolveShaderDirectory(DX12RuntimeState::GetModule(), configured ? value : L"ShaderFixes");

	// Existing DX12 mods without the option live next to the main INI.
	std::error_code error;
	const auto config = std::filesystem::absolute(configPath, error);
	return error ? std::filesystem::path{} : (config.parent_path() / L"ShaderFixes").lexically_normal();
}

static bool ShaderListingOption(const Bunny::IniDocument &ini, const wchar_t *name, std::vector<std::wstring> *warnings)
{
	const auto *rendering = ini.FindSection(L"Rendering");
	if (!rendering)
		return false;
	const auto warn = [&](const Bunny::IniEntry &entry, const wchar_t *reason) {
		const auto message = entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
			L" [Rendering] " + name + L": " + reason + L" (" + entry.value + L")";
		if (warnings)
			warnings->push_back(message);
		else
			DX12_LOG_TEXT("%S\n", message.c_str());
	};
	bool rootSeen = false;
	for (const auto &entry : rendering->entries) {
		if (!entry.hasEquals || _wcsicmp(entry.key.c_str(), name))
			continue;
		if (entry.value.empty())
			warn(entry, L"missing value");
		else if (entry.iniNamespace.empty()) {
			if (rootSeen)
				warn(entry, L"duplicate key");
			rootSeen = true;
		}
	}
	const auto *entry = rendering->FindGlobalSetting(name);
	if (!entry)
		return false;
	const auto value = MigotoCommandVmUtils::ReadEarlyIniBoolean(entry->value);
	if (!value)
		warn(*entry, L"invalid boolean expression");
	return value.value_or(false);
}

static std::filesystem::path ShaderCacheDirectory(const Bunny::IniDocument &ini, const wchar_t *configPath,
	bool fallbackWhenAbsent, bool &configured)
{
	std::wstring value;
	configured = ini.GetString(L"Rendering", L"cache_directory", &value);
	if (configured)
		return migoto::ResolveShaderDirectory(DX12RuntimeState::GetModule(), value);
	if (!fallbackWhenAbsent)
		return {};
	if (!configPath || !*configPath)
		return migoto::ResolveShaderDirectory(DX12RuntimeState::GetModule(), L"ShaderCache");
	std::error_code error;
	const auto config = std::filesystem::absolute(configPath, error);
	return error ? std::filesystem::path{} : (config.parent_path() / L"ShaderCache").lexically_normal();
}

static DX12ShaderHashType ReadShaderHashType(const Bunny::IniDocument &ini, std::vector<std::wstring> *warnings)
{
	std::wstring option;
	if (!ini.GetString(L"Rendering", L"shader_hash", &option))
		return DX12ShaderHashType::Fnv;
	const auto lower = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(option));
	if (lower.empty() || lower == L"3dmigoto" || lower == L"fnv")
		return DX12ShaderHashType::Fnv;
	if (lower == L"embedded")
		return DX12ShaderHashType::Embedded;
	if (lower == L"bytecode")
		return DX12ShaderHashType::Bytecode;
	if (warnings)
		warnings->push_back(L"Invalid [Rendering] shader_hash: " + option);
	return DX12ShaderHashType::Fnv;
}

static int ReadTextureHashVersion(const Bunny::IniDocument &ini, std::vector<std::wstring> *warnings)
{
	std::wstring option;
	if (!ini.GetString(L"Rendering", L"texture_hash", &option))
		return 1; // DX12 defaults to accurate full-row hashing when omitted.
	const auto trimmed = Bunny::IniDocumentText::Trim(option);
	if (trimmed.empty())
		return 1;
	const auto parsed = MigotoCommandVmUtils::ReadEarlyIniInteger(trimmed);
	if (!parsed || (*parsed != 0 && *parsed != 1)) {
		if (warnings)
			warnings->push_back(L"Invalid [Rendering] texture_hash: " + option);
		return 1;
	}
	return *parsed;
}

static int ReadExportHlslLevel(const Bunny::IniDocument &ini, std::vector<std::wstring> *warnings)
{
	std::wstring option;
	if (!ini.GetString(L"Rendering", L"export_hlsl", &option))
		return 0;
	const auto trimmed = Bunny::IniDocumentText::Trim(option);
	if (trimmed.empty())
		return 0;
	const auto parsed = MigotoCommandVmUtils::ReadEarlyIniInteger(trimmed);
	if (!parsed || *parsed < 0 || *parsed > 3) {
		if (warnings)
			warnings->push_back(L"Invalid [Rendering] export_hlsl: " + option);
		return 0;
	}
	return *parsed;
}

static std::string NarrowDecompilerSetting(const std::wstring &value)
{
	const auto trimmed = Bunny::IniDocumentText::Trim(value);
	std::string out;
	out.reserve(trimmed.size());
	for (wchar_t ch : trimmed)
		out.push_back(ch <= 0x7f ? static_cast<char>(ch) : '?');
	return out;
}

static void ParseDecompilerDepthTexture(const std::wstring &value, const wchar_t *key,
	std::string &outTexture, char &outComponent, std::vector<std::wstring> *warnings)
{
	const std::string narrow = NarrowDecompilerSetting(value);
	if (narrow.size() < 3 || narrow[narrow.size() - 2] != '.' ||
		std::strchr("xyzwrgba", narrow.back()) == nullptr) {
		if (warnings)
			warnings->push_back(std::wstring(L"Invalid [Rendering] ") + key + L"=" + value +
				L": expected texture.component (x/y/z/w/r/g/b/a)");
		return;
	}
	outTexture = narrow.substr(0, narrow.size() - 2);
	outComponent = narrow.back();
}

static void ParseDecompilerCsvList(const std::wstring &value, std::vector<std::string> &outList)
{
	outList.clear();
	const std::string narrow = NarrowDecompilerSetting(value);
	size_t pos = 0;
	while (pos < narrow.size()) {
		while (pos < narrow.size() && (narrow[pos] == ' ' || narrow[pos] == '\t' || narrow[pos] == ','))
			++pos;
		if (pos >= narrow.size())
			break;
		size_t end = pos;
		while (end < narrow.size() && narrow[end] != ',' && narrow[end] != ' ' && narrow[end] != '\t')
			++end;
		if (end > pos)
			outList.emplace_back(narrow.substr(pos, end - pos));
		pos = end;
	}
}

static DX12DecompilerAutoFixSettings ReadDecompilerAutoFixSettings(
	const Bunny::IniDocument &ini, std::vector<std::wstring> *warnings)
{
	DX12DecompilerAutoFixSettings out;
	out.fixSvPosition = ShaderListingOption(ini, L"fix_sv_position", warnings);
	out.recompileVs = ShaderListingOption(ini, L"recompile_all_vs", warnings);
	std::wstring val;
	if (ini.GetString(L"Rendering", L"fix_ZRepair_DepthTexture1", &val) && !Bunny::IniDocumentText::Trim(val).empty())
		ParseDecompilerDepthTexture(val, L"fix_ZRepair_DepthTexture1", out.zRepairDepthTexture1, out.zRepairDepthTextureReg1, warnings);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_DepthTexture2", &val) && !Bunny::IniDocumentText::Trim(val).empty())
		ParseDecompilerDepthTexture(val, L"fix_ZRepair_DepthTexture2", out.zRepairDepthTexture2, out.zRepairDepthTextureReg2, warnings);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_ZPosCalc1", &val))
		out.zRepairZPosCalc1 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_ZPosCalc2", &val))
		out.zRepairZPosCalc2 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_PositionTexture", &val))
		out.zRepairPositionTexture = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_PositionCalc", &val))
		out.zRepairWorldPosCalc = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_Dependencies1", &val))
		ParseDecompilerCsvList(val, out.zRepairDependencies1);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_Dependencies2", &val))
		ParseDecompilerCsvList(val, out.zRepairDependencies2);
	if (ini.GetString(L"Rendering", L"fix_InvTransform", &val))
		ParseDecompilerCsvList(val, out.invTransforms);
	if (ini.GetString(L"Rendering", L"fix_ZRepair_DepthTextureHash", &val)) {
		unsigned long hash = 0;
		if (swscanf_s(Bunny::IniDocumentText::Trim(val).c_str(), L"%08lx", &hash) == 1) {
			out.zBufferHashToInject = static_cast<uint32_t>(hash);
			out.zRepairDepthBuffer = out.zBufferHashToInject != 0;
		}
	}
	if (ini.GetString(L"Rendering", L"fix_BackProjectionTransform1", &val))
		out.backProjectVector1 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_BackProjectionTransform2", &val))
		out.backProjectVector2 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ObjectPosition1", &val))
		out.objectPosId1 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ObjectPosition2", &val))
		out.objectPosId2 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ObjectPosition1Multiplier", &val))
		out.objectPosMul1 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_ObjectPosition2Multiplier", &val))
		out.objectPosMul2 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_MatrixOperand1", &val))
		out.matrixPosId1 = NarrowDecompilerSetting(val);
	if (ini.GetString(L"Rendering", L"fix_MatrixOperand1Multiplier", &val))
		out.matrixPosMul1 = NarrowDecompilerSetting(val);
	return out;
}

static void WarnIncompleteShaderRegexGroups(
	const Bunny::IniDocument &ini,
	const Bunny::ShaderRegexMap &parsed,
	std::vector<std::wstring> &warnings)
{
	std::unordered_set<std::wstring> warnedGroups;
	for (const auto &section : ini.Sections()) {
		if (!MigotoIniCommandListUtils::StartsWithI(section.name, L"ShaderRegex"))
			continue;
		std::wstring groupName = Bunny::MigotoShaderRegexParserText::ShaderRegexGroupName(section.name);
		if (const auto *mainSec = ini.FindSection(groupName.c_str()))
			groupName = mainSec->name;
		if (parsed.contains(groupName))
			continue;
		const std::wstring groupKey = Bunny::IniDocumentText::ToLower(groupName);
		if (!warnedGroups.insert(groupKey).second)
			continue;
		const auto *mainSec = ini.FindSection(groupName.c_str());
		if (!mainSec) {
			warnings.push_back(section.sourcePath + L" [" + section.name +
				L"] has no matching [" + groupName + L"] section; group disabled");
			continue;
		}
		bool hasShaderModel = false;
		for (const auto &entry : mainSec->entries) {
			if (Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(entry.key)) == L"shader_model" &&
				!Bunny::IniDocumentText::Trim(entry.value).empty()) {
				hasShaderModel = true;
				break;
			}
		}
		if (!hasShaderModel) {
			warnings.push_back(mainSec->sourcePath + L" [" + groupName +
				L"] missing shader_model; group disabled");
		}
	}
}

// Diagnostics-only reloads publish the F9 settings independently of shader fixes.
static bool shaderDumpPatchCbOffsets = false;
static std::atomic<int> gTextureHashVersion{1};
static DX12ShaderExportConfig gShaderExportConfig;

void DX12SetTextureHashVersion(int version)
{
	gTextureHashVersion.store(version == 0 ? 0 : 1, std::memory_order_release);
}

int DX12GetTextureHashVersion()
{
	return gTextureHashVersion.load(std::memory_order_acquire);
}

void DX12SetShaderExportConfig(const DX12ShaderExportConfig &config)
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	gShaderExportConfig = config;
	ReleaseSRWLockExclusive(&gModLock);
	DX12HotPathState::dumpUsageActive.store(config.dumpUsage, std::memory_order_release);
	DX12HotPathState::Update();
}

DX12ShaderExportConfig DX12GetShaderExportConfig()
{
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	DX12ShaderExportConfig copy = gShaderExportConfig;
	ReleaseSRWLockShared(&gModLock);
	return copy;
}

void DX12SetShaderDumpDirectory(const Bunny::IniDocument &ini, const wchar_t *configPath, bool evaluateListingOption)
{
	bool configured;
	auto directory = ShaderFixesDirectory(ini, configPath, configured).wstring();
	// With a full load pending its Rendering pass owns expression evaluation.
	const bool patchCbOffsets = evaluateListingOption && ShaderListingOption(ini, L"patch_assembly_cb_offsets", nullptr);
	const auto hashType = ReadShaderHashType(ini, nullptr);
	const int texHashVersion = ReadTextureHashVersion(ini, nullptr);
	DX12ShaderExportConfig exportCfg;
	if (evaluateListingOption) {
		exportCfg.exportHlsl = ReadExportHlslLevel(ini, nullptr);
		exportCfg.exportShaders = ShaderListingOption(ini, L"export_shaders", nullptr);
		exportCfg.exportBinary = ShaderListingOption(ini, L"export_binary", nullptr);
		exportCfg.exportFixed = ShaderListingOption(ini, L"export_fixed", nullptr);
		exportCfg.dumpUsage = ShaderListingOption(ini, L"dump_usage", nullptr);
		exportCfg.patchCbOffsets = patchCbOffsets;
		exportCfg.disassembleUndecipherableCustomData = ShaderListingOption(ini, L"disassemble_undecipherable_custom_data", nullptr);
		exportCfg.autoFix = ReadDecompilerAutoFixSettings(ini, nullptr);
		bool cacheConfigured = false;
		const bool needsCache = exportCfg.exportHlsl >= 1 || exportCfg.exportShaders || exportCfg.exportBinary || exportCfg.exportFixed;
		exportCfg.cacheDirectory = ShaderCacheDirectory(ini, configPath, needsCache, cacheConfigured).wstring();
	}
	DX12SetShaderHashType(hashType);
	DX12SetTextureHashVersion(texHashVersion);
	const bool dumpUsageEnabled = evaluateListingOption && exportCfg.dumpUsage;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	gShaderFixesDir.swap(directory);
	shaderDumpPatchCbOffsets = patchCbOffsets;
	if (evaluateListingOption)
		gShaderExportConfig = std::move(exportCfg);
	ReleaseSRWLockExclusive(&gModLock);
	if (evaluateListingOption) {
		DX12HotPathState::dumpUsageActive.store(dumpUsageEnabled, std::memory_order_release);
		DX12HotPathState::Update();
	}
}

std::wstring DX12GetShaderFixesDirectory(bool *patchCbOffsets)
{
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto directory = gShaderFixesDir;
	if (patchCbOffsets)
		*patchCbOffsets = shaderDumpPatchCbOffsets;
	ReleaseSRWLockShared(&gModLock);
	return directory;
}

void DX12ModScheduleInitialLoad(const wchar_t *configPath,
	std::optional<int> configInitDelaySeconds, bool skipEarlyIncludes)
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	SetBasePaths(configPath);
	gPendingInitialConfigPath = configPath ? configPath : L"";
	gDeferredInitialModLoadStartTick = GetTickCount();
	if (configInitDelaySeconds.has_value()) {
		if (*configInitDelaySeconds <= 0) {
			gDeferredInitialModLoadDelayMs = 0;
			gDeferredInitialModLoadMinPresent = 0;
		} else {
			const uint64_t ms = static_cast<uint64_t>(*configInitDelaySeconds) * 1000ull;
			gDeferredInitialModLoadDelayMs = ms > MAXDWORD ? MAXDWORD : static_cast<DWORD>(ms);
			gDeferredInitialModLoadMinPresent = skipEarlyIncludes ? 2 : 0;
		}
	} else {
		gDeferredInitialModLoadDelayMs = skipEarlyIncludes ? kDeferredInitialModLoadDelayMs : 0;
		gDeferredInitialModLoadMinPresent = skipEarlyIncludes ? 2 : 0;
	}
	InterlockedExchange(&gDeferredInitialModLoadState,
		gPendingInitialConfigPath.empty() ? 0 : 1);
	ReleaseSRWLockExclusive(&gModLock);
}


void DX12ModMaybeRunDeferredInitialLoad()
{
	if (InterlockedCompareExchange(&gDeferredInitialModLoadState, 2, 1) != 1)
		return;

	std::wstring configPath;
	DWORD startTick = 0;
	DWORD delayMs = kDeferredInitialModLoadDelayMs;
	LONG minPresent = 2;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	configPath = gPendingInitialConfigPath;
	startTick = gDeferredInitialModLoadStartTick;
	delayMs = gDeferredInitialModLoadDelayMs;
	minPresent = gDeferredInitialModLoadMinPresent;
	ReleaseSRWLockShared(&gModLock);

	if (configPath.empty()) {
		InterlockedExchange(&gDeferredInitialModLoadState, 0);
		return;
	}

	const LONG present = DX12RuntimeState::GetPresentCount();
	const DWORD elapsedMs = GetTickCount() - startTick;
	if (present < minPresent || elapsedMs < delayMs) {
		InterlockedExchange(&gDeferredInitialModLoadState, 1);
		return;
	}

	DX12_LOG("DX12ModRuntimeDeferredLoad",
		"\"status\":\"begin\",\"path\":\"%S\",\"present\":%ld,\"elapsedMs\":%lu",
		configPath.c_str(), present, elapsedMs);

	DX12OverlayStatusState::SetStatus(L"DX12 startup reload running");
	const bool ok = DX12ModRuntimeReload(DX12ModLoadReason::Initial);
	if (ok)
		DX12ModRefreshRuntimeStateAfterReload();

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	if (ok) {
		gPendingInitialConfigPath.clear();
	} else {
		gPendingInitialConfigPath = configPath;
		// Reuse the startup delay for a failed load so Present cannot retry it every frame.
		gDeferredInitialModLoadStartTick = GetTickCount();
	}
	InterlockedExchange(&gDeferredInitialModLoadState, ok ? 0 : 1);
	ReleaseSRWLockExclusive(&gModLock);

	DX12_LOG("DX12ModRuntimeDeferredLoad",
		"\"status\":\"done\",\"result\":\"%s\",\"present\":%ld,\"elapsedMs\":%lu",
		ok ? "ok" : "failed",
		DX12RuntimeState::GetPresentCount(),
		GetTickCount() - startTick);
}


bool ReadFileBytes(const wchar_t *path, std::vector<unsigned char> *data)
{
	if (!path || !data)
		return false;

	FILE *file = _wfsopen(path, L"rb", _SH_DENYNO);
	if (!file)
		return false;

	if (fseek(file, 0, SEEK_END) != 0) {
		fclose(file);
		return false;
	}
	long size = ftell(file);
	if (size <= 0) {
		fclose(file);
		return false;
	}
	if (fseek(file, 0, SEEK_SET) != 0) {
		fclose(file);
		return false;
	}

	data->resize(static_cast<size_t>(size));
	size_t read = fread(data->data(), 1, data->size(), file);
	fclose(file);
	if (read != data->size()) {
		data->clear();
		return false;
	}
	return true;
}


bool IsVlrBufferResizeCandidate(
	const D3D12_RESOURCE_DESC &desc, const DX12VertexLimitRaiseConfig &vlr)
{
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width == 0)
		return false;
	if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
		return false;
	if (desc.Width >= vlr.overrideByteWidth)
		return false;

	const UINT64 tolerance = std::max<UINT64>(
		static_cast<UINT64>(vlr.overrideByteStride) * 4096,
		vlr.overrideByteWidth / 4);
	if (desc.Width + tolerance < vlr.overrideByteWidth)
		return false;

	return true;
}


static bool IsTypelessDxgiFormat(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_R32G32B32A32_TYPELESS:
	case DXGI_FORMAT_R32G32B32_TYPELESS:
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
	case DXGI_FORMAT_R32G32_TYPELESS:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R16G16_TYPELESS:
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
	case DXGI_FORMAT_R8G8_TYPELESS:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R8_TYPELESS:
	case DXGI_FORMAT_BC1_TYPELESS:
	case DXGI_FORMAT_BC2_TYPELESS:
	case DXGI_FORMAT_BC3_TYPELESS:
	case DXGI_FORMAT_BC4_TYPELESS:
	case DXGI_FORMAT_BC5_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_BC6H_TYPELESS:
	case DXGI_FORMAT_BC7_TYPELESS:
		return true;
	default:
		return false;
	}
}

static bool CreationRuleMatchesUsage(
	const Bunny::TextureDimensionMatch &dim, UINT heapType, const D3D12_RESOURCE_DESC &desc,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN)
{
	if (heapType == 0)
		return dim.SupportsType(desc.Dimension);
	Bunny::TextureDimensionMatch::Usage usages[2];
	const size_t count = Bunny::TextureDimensionMatch::UsagesForResource(heapType, desc, usages, cpuPageProperty);
	for (size_t i = 0; i < count; ++i) {
		if (usages[i] == dim.usage)
			return true;
	}
	return false;
}

static bool CreationRuleIterationMatches(
	const DX12CreationTextureOverrideRule &rule, bool consumeIteration)
{
	const auto &iterations = rule.config->iterations;
	if (iterations.empty())
		return true;
	const uint32_t current = consumeIteration
		? (rule.currentIteration.fetch_add(1, std::memory_order_relaxed) + 1)
		: (rule.currentIteration.load(std::memory_order_relaxed) + 1);
	return std::find(iterations.begin(), iterations.end(), current) != iterations.end();
}

static bool AdjustBufferResourceDescCommon(D3D12_RESOURCE_DESC *desc, const char *source)
{
	if (!desc || !gAllowBufferResize.load(std::memory_order_relaxed))
		return false;
	if (gHasVertexLimitRaiseConfigs == 0)
		return false;

	DX12VertexLimitRaiseConfig match;
	bool found = false;
	if (!TryAcquireSRWLockShared(&gModLock))
		return false;
	for (const DX12VertexLimitRaiseConfig &vlr : gVertexLimitRaiseConfigs) {
		if (!IsVlrBufferResizeCandidate(*desc, vlr))
			continue;
		if (!found || vlr.overrideByteWidth > match.overrideByteWidth) {
			match = vlr;
			found = true;
		}
	}
	ReleaseSRWLockShared(&gModLock);

	if (!found)
		return false;

	DX12_LOG("DX12VertexLimitRaise", "event=buffer_desc_expanded,source=%s,oldBytes=%llu,newBytes=%llu",
		source ? source : "", static_cast<unsigned long long>(desc->Width),
		static_cast<unsigned long long>(match.overrideByteWidth));
	desc->Width = match.overrideByteWidth;
	return true;
}

static void ClearPendingCreationBehaviorMeta();
static void StashPendingCreationBehaviorMeta(
	const D3D12_RESOURCE_DESC &origDesc, UINT heapType, D3D12_HEAP_FLAGS heapFlags,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty,
	std::vector<std::wstring> &denyIterSections, std::vector<std::wstring> &expandIterSections);

bool DX12ModAdjustResourceDesc(
	D3D12_RESOURCE_DESC *desc,
	UINT heapType,
	D3D12_HEAP_FLAGS heapFlags,
	const D3D12_CLEAR_VALUE *inClearValue,
	D3D12_CLEAR_VALUE *outClearValue,
	bool consumeIteration,
	const char *source,
	DX12PreparedResourceCreation *outResult,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty)
{
	if (outResult)
		*outResult = {};
	if (consumeIteration)
		ClearPendingCreationBehaviorMeta();
	if (!desc)
		return false;
	if (!DX12HasCreationResourceOverrides() && gHasVertexLimitRaiseConfigs == 0)
		return false;

	const D3D12_RESOURCE_DESC origDesc = *desc;
	D3D12_RESOURCE_DESC workingDesc = origDesc;
	bool descChanged = false;
	bool formatChanged = false;
	bool denyCpuRead = false;
	bool expandRegionCopy = false;
	std::vector<std::wstring> denyIterSections;
	std::vector<std::wstring> expandIterSections;

	const auto table = gCreationTextureOverrideTable.load(std::memory_order_acquire);
	if (table && (!table->exactHashRules.empty() || !table->rules.empty())) {
		const UINT matchHeapType = heapType ? heapType : static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT);
		bool exactRuleMatched = false;
		const auto applyMatchedCreationRule = [&](const DX12CreationTextureOverrideRule &rule) {
			const auto &cfg = *rule.config;
			if (!CreationRuleIterationMatches(rule, consumeIteration))
				return;
			if (cfg.denyCpuRead) {
				denyCpuRead = true;
				if (!cfg.iterations.empty())
					denyIterSections.push_back(Bunny::IniDocumentText::ToLower(cfg.section));
			}
			if (cfg.expandRegionCopy) {
				expandRegionCopy = true;
				if (!cfg.iterations.empty())
					expandIterSections.push_back(Bunny::IniDocumentText::ToLower(cfg.section));
			}
			if (!rule.hasDescOverride)
				return;

			if (origDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				if (table->allowBufferResize && cfg.overrideByteWidth > 0 &&
					workingDesc.Width < cfg.overrideByteWidth) {
					workingDesc.Width = cfg.overrideByteWidth;
					descChanged = true;
				}
				return;
			}

			// Roll back only this rule if its width_multiply/height_multiply overflows,
			// preserving valid overrides applied by earlier rules.
			const D3D12_RESOURCE_DESC ruleStartDesc = workingDesc;
			const bool ruleStartDescChanged = descChanged;
			const bool ruleStartFormatChanged = formatChanged;
			if (cfg.hasOverrideFormat && cfg.overrideFormat != DXGI_FORMAT_UNKNOWN &&
				workingDesc.Format != cfg.overrideFormat) {
				workingDesc.Format = cfg.overrideFormat;
				descChanged = true;
				formatChanged = true;
			}
			if (cfg.overrideWidth > 0) {
				workingDesc.Width = static_cast<UINT64>(cfg.overrideWidth);
				descChanged = true;
			}
			if (cfg.overrideHeight > 0 &&
				(origDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				 origDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
				workingDesc.Height = static_cast<UINT>(cfg.overrideHeight);
				descChanged = true;
			}
			if (cfg.hasWidthMultiply) {
				const double scaled = static_cast<double>(workingDesc.Width) * static_cast<double>(cfg.overrideWidthMultiply);
				if (!std::isfinite(scaled) || scaled < 1.0 || scaled > static_cast<double>(UINT_MAX)) {
					DX12_LOG("DX12TextureOverrideCreate",
						"event=width_multiply_overflow,section=%ls,source=%s,origWidth=%llu,mul=%f",
						cfg.section.c_str(), source ? source : "",
						static_cast<unsigned long long>(origDesc.Width), cfg.overrideWidthMultiply);
					workingDesc = ruleStartDesc;
					descChanged = ruleStartDescChanged;
					formatChanged = ruleStartFormatChanged;
					return;
				}
				workingDesc.Width = static_cast<UINT64>(scaled);
				descChanged = true;
			}
			if (cfg.hasHeightMultiply &&
				(origDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				 origDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
				const double scaled = static_cast<double>(workingDesc.Height) * static_cast<double>(cfg.overrideHeightMultiply);
				if (!std::isfinite(scaled) || scaled < 1.0 || scaled > static_cast<double>(UINT_MAX)) {
					DX12_LOG("DX12TextureOverrideCreate",
						"event=height_multiply_overflow,section=%ls,source=%s,origHeight=%u,mul=%f",
						cfg.section.c_str(), source ? source : "",
						origDesc.Height, cfg.overrideHeightMultiply);
					workingDesc = ruleStartDesc;
					descChanged = ruleStartDescChanged;
					formatChanged = ruleStartFormatChanged;
					return;
				}
				workingDesc.Height = static_cast<UINT>(scaled);
				descChanged = true;
			}
		};

		// 1. Evaluate exact desc-hash [TextureOverride*] rules first (DX11 parity).
		if (!table->exactHashRules.empty()) {
			uint32_t candidateHashes[2] = { 0, 0 };
			size_t hashCount = 0;
			switch (origDesc.Dimension) {
			case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
				candidateHashes[hashCount++] = DX12TextureHashUtils::Dx11StyleTexture1DDescHash(origDesc, 0);
				break;
			case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
				candidateHashes[hashCount++] = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(origDesc, 0);
				break;
			case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
				candidateHashes[hashCount++] = DX12TextureHashUtils::Dx11StyleTexture3DDescHash(origDesc, 0);
				break;
			case D3D12_RESOURCE_DIMENSION_BUFFER: {
				const uint32_t dx11BufHash =
					DX12TextureHashUtils::Dx11StyleBufferDescHash(origDesc, matchHeapType, 0);
				if (dx11BufHash)
					candidateHashes[hashCount++] = dx11BufHash;
				DX12BufferResourceSummary tmpSummary{};
				tmpSummary.hasResourceDesc = true;
				tmpSummary.resourceDesc = origDesc;
				tmpSummary.hasResourceHeapType = true;
				tmpSummary.resourceHeapType = matchHeapType;
				const uint32_t dx12BufHash = DX12HashBufferResourceView(&tmpSummary, 0, origDesc.Width);
				if (dx12BufHash && dx12BufHash != dx11BufHash)
					candidateHashes[hashCount++] = dx12BufHash;
				break;
			}
			default:
				break;
			}
			for (size_t hi = 0; hi < hashCount; ++hi) {
				if (!candidateHashes[hi])
					continue;
				const auto exactIt = table->exactHashRules.find(candidateHashes[hi]);
				if (exactIt == table->exactHashRules.end())
					continue;
				for (const auto &rule : exactIt->second) {
					if (rule && rule->config) {
						exactRuleMatched = true;
						applyMatchedCreationRule(*rule);
					}
				}
			}
		}

		// 2. Evaluate fuzzy descriptor [TextureOverride*] rules only when no exact hash rule matched (DX11 parity).
		if (!exactRuleMatched && !table->rules.empty()) {
			const uint64_t resolution = DX12GetTextureMatchResolution();
			Bunny::TextureMatchViewContext viewCtx{};
			if (heapFlags & D3D12_HEAP_FLAG_SHARED)
				viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::Shared);
			if (heapType == static_cast<UINT>(D3D12_HEAP_TYPE_CUSTOM)) {
				viewCtx.hasExtraCpuAccessFlags = true;
				if (cpuPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE)
					viewCtx.extraCpuAccessFlags = static_cast<uint32_t>(ResourceCPUAccessFlags::WRITE);
				else if (cpuPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)
					viewCtx.extraCpuAccessFlags = static_cast<uint32_t>(ResourceCPUAccessFlags::READ) |
						static_cast<uint32_t>(ResourceCPUAccessFlags::WRITE);
				else
					viewCtx.extraCpuAccessFlags = 0u;
			}
			for (const auto &rule : table->rules) {
				if (!rule || !rule->config || !rule->config->dimensions)
					continue;
				const auto &cfg = *rule->config;
				if (!CreationRuleMatchesUsage(*cfg.dimensions, heapType, origDesc, cpuPageProperty))
					continue;
				if (!cfg.dimensions->Matches(origDesc, resolution, matchHeapType, viewCtx))
					continue;
				applyMatchedCreationRule(*rule);
			}
		}
	}

	if (origDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
		AdjustBufferResourceDescCommon(&workingDesc, source)) {
		descChanged = true;
	}

	bool clearValueModified = false;
	if (formatChanged && inClearValue && outClearValue &&
		!IsTypelessDxgiFormat(workingDesc.Format) &&
		inClearValue->Format == origDesc.Format &&
		workingDesc.Format != inClearValue->Format) {
		*outClearValue = *inClearValue;
		outClearValue->Format = workingDesc.Format;
		clearValueModified = true;
	}

	if (descChanged)
		*desc = workingDesc;

	if (outResult) {
		outResult->descModified = descChanged;
		outResult->clearValueModified = clearValueModified;
		outResult->denyCpuRead = denyCpuRead;
		outResult->expandRegionCopy = expandRegionCopy;
	}
	if (consumeIteration && (denyCpuRead || expandRegionCopy))
		StashPendingCreationBehaviorMeta(origDesc, heapType, heapFlags, cpuPageProperty, denyIterSections, expandIterSections);
	return descChanged;
}

bool DX12ModAdjustResourceDesc1(
	D3D12_RESOURCE_DESC1 *desc,
	UINT heapType,
	D3D12_HEAP_FLAGS heapFlags,
	const D3D12_CLEAR_VALUE *inClearValue,
	D3D12_CLEAR_VALUE *outClearValue,
	bool consumeIteration,
	const char *source,
	DX12PreparedResourceCreation *outResult,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty)
{
	if (outResult)
		*outResult = {};
	if (!desc)
		return false;
	D3D12_RESOURCE_DESC desc0 = {};
	desc0.Dimension = desc->Dimension;
	desc0.Alignment = desc->Alignment;
	desc0.Width = desc->Width;
	desc0.Height = desc->Height;
	desc0.DepthOrArraySize = desc->DepthOrArraySize;
	desc0.MipLevels = desc->MipLevels;
	desc0.Format = desc->Format;
	desc0.SampleDesc = desc->SampleDesc;
	desc0.Layout = desc->Layout;
	desc0.Flags = desc->Flags;
	const bool changed = DX12ModAdjustResourceDesc(
		&desc0, heapType, heapFlags, inClearValue, outClearValue,
		consumeIteration, source, outResult, cpuPageProperty);
	if (!changed)
		return false;
	desc->Width = desc0.Width;
	desc->Height = desc0.Height;
	desc->Format = desc0.Format;
	return true;
}

bool DX12ModAdjustBufferResourceDesc(D3D12_RESOURCE_DESC *desc, const char *source)
{
	return DX12ModAdjustResourceDesc(
		desc, 0, D3D12_HEAP_FLAG_NONE, nullptr, nullptr, false, source, nullptr);
}

bool DX12ModAdjustBufferResourceDesc1(D3D12_RESOURCE_DESC1 *desc, const char *source)
{
	return DX12ModAdjustResourceDesc1(
		desc, 0, D3D12_HEAP_FLAG_NONE, nullptr, nullptr, false, source, nullptr);
}

namespace {

struct DX12CreatedBehaviorMeta
{
	D3D12_RESOURCE_DESC desc{};
	UINT heapType = 0;
	D3D12_HEAP_FLAGS heapFlags = D3D12_HEAP_FLAG_NONE;
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
	bool hasCreationMeta = false;
	bool denyFromIteration = false;
	bool expandFromIteration = false;
	std::vector<std::wstring> denyIterationSections;
	std::vector<std::wstring> expandIterationSections;
};

std::unordered_map<ID3D12Resource *, DX12CreatedBehaviorMeta> gCreatedResourceBehaviorMetas;
std::atomic<bool> gCreatedResourceBehaviorMetasAlive{true};
struct DX12CreatedBehaviorMetasLifetimeGuard
{
	~DX12CreatedBehaviorMetasLifetimeGuard()
	{
		gCreatedResourceBehaviorMetasAlive.store(false, std::memory_order_release);
	}
} gCreatedResourceBehaviorMetasLifetimeGuard;
std::atomic<size_t> gCreatedResourceBehaviorCount{0};
thread_local DX12CreatedBehaviorMeta tPendingCreationBehaviorMeta;

} // namespace

static void ClearPendingCreationBehaviorMeta()
{
	tPendingCreationBehaviorMeta = {};
}

static void StashPendingCreationBehaviorMeta(
	const D3D12_RESOURCE_DESC &origDesc, UINT heapType, D3D12_HEAP_FLAGS heapFlags,
	D3D12_CPU_PAGE_PROPERTY cpuPageProperty,
	std::vector<std::wstring> &denyIterSections, std::vector<std::wstring> &expandIterSections)
{
	tPendingCreationBehaviorMeta = {};
	tPendingCreationBehaviorMeta.desc = origDesc;
	tPendingCreationBehaviorMeta.heapType = heapType ? heapType : static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT);
	tPendingCreationBehaviorMeta.heapFlags = heapFlags;
	tPendingCreationBehaviorMeta.cpuPageProperty = cpuPageProperty;
	tPendingCreationBehaviorMeta.hasCreationMeta = true;
	tPendingCreationBehaviorMeta.denyFromIteration = !denyIterSections.empty();
	tPendingCreationBehaviorMeta.expandFromIteration = !expandIterSections.empty();
	tPendingCreationBehaviorMeta.denyIterationSections = std::move(denyIterSections);
	tPendingCreationBehaviorMeta.expandIterationSections = std::move(expandIterSections);
}

static bool MatchesNonIterationCreationBehavior(
	const DX12CreationTextureOverrideTable &table,
	const DX12CreatedBehaviorMeta &meta,
	bool checkDenyCpuRead,
	bool checkExpandRegionCopy)
{
	Bunny::TextureMatchViewContext viewCtx{};
	if (meta.heapFlags & D3D12_HEAP_FLAG_SHARED)
		viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::Shared);
	if (meta.heapType == D3D12_HEAP_TYPE_CUSTOM) {
		viewCtx.hasExtraCpuAccessFlags = true;
		if (meta.cpuPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)
			viewCtx.extraCpuAccessFlags = static_cast<uint32_t>(ResourceCPUAccessFlags::READ) |
				static_cast<uint32_t>(ResourceCPUAccessFlags::WRITE);
		else if (meta.cpuPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE)
			viewCtx.extraCpuAccessFlags = static_cast<uint32_t>(ResourceCPUAccessFlags::WRITE);
	}
	Bunny::TextureDimensionMatch::Usage usages[2];
	const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(
		meta.heapType, meta.desc, usages, meta.cpuPageProperty);
	if (usageCount == 0)
		return false;
	const uint64_t resolution = DX12GetTextureMatchResolution();
	for (const auto &rule : table.rules) {
		if (!rule || !rule->config || !rule->config->dimensions || !rule->config->iterations.empty())
			continue;
		const auto &cfg = *rule->config;
		const bool wantsFlag = (checkDenyCpuRead && cfg.denyCpuRead) ||
			(checkExpandRegionCopy && cfg.expandRegionCopy);
		if (!wantsFlag)
			continue;
		bool usageMatches = false;
		for (size_t i = 0; i < usageCount; ++i) {
			if (cfg.dimensions->usage == usages[i]) {
				usageMatches = true;
				break;
			}
		}
		if (!usageMatches)
			continue;
		if (cfg.dimensions->Matches(meta.desc, resolution, meta.heapType, viewCtx))
			return true;
	}
	return false;
}

void DX12ModRecordCreatedResourceBehavior(
	ID3D12Resource *resource, bool denyCpuRead, bool expandRegionCopy)
{
	if (!resource || (!denyCpuRead && !expandRegionCopy) ||
		!gCreatedResourceBehaviorMetasAlive.load(std::memory_order_acquire))
		return;
	AcquireSRWLockExclusive(&gCreatedResourceBehaviorLock);
	auto &entry = gCreatedResourceBehaviors[resource];
	entry.denyCpuRead |= denyCpuRead;
	entry.expandRegionCopy |= expandRegionCopy;
	if (tPendingCreationBehaviorMeta.hasCreationMeta) {
		auto &meta = gCreatedResourceBehaviorMetas[resource];
		if (!meta.hasCreationMeta) {
			meta = std::move(tPendingCreationBehaviorMeta);
		} else {
			meta.denyFromIteration |= tPendingCreationBehaviorMeta.denyFromIteration;
			meta.expandFromIteration |= tPendingCreationBehaviorMeta.expandFromIteration;
			for (auto &s : tPendingCreationBehaviorMeta.denyIterationSections)
				meta.denyIterationSections.push_back(std::move(s));
			for (auto &s : tPendingCreationBehaviorMeta.expandIterationSections)
				meta.expandIterationSections.push_back(std::move(s));
		}
		tPendingCreationBehaviorMeta = {};
	}
	gCreatedResourceBehaviorCount.store(gCreatedResourceBehaviors.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&gCreatedResourceBehaviorLock);
}

void DX12ModForgetCreatedResourceBehavior(ID3D12Resource *resource)
{
	if (!resource ||
		!gCreatedResourceBehaviorMetasAlive.load(std::memory_order_acquire) ||
		gCreatedResourceBehaviorCount.load(std::memory_order_acquire) == 0)
		return;
	AcquireSRWLockExclusive(&gCreatedResourceBehaviorLock);
	gCreatedResourceBehaviors.erase(resource);
	gCreatedResourceBehaviorMetas.erase(resource);
	gCreatedResourceBehaviorCount.store(gCreatedResourceBehaviors.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&gCreatedResourceBehaviorLock);
}

static bool ResourceMatchesBehaviorOverride(
	ID3D12Resource *resource, bool checkDenyCpuRead, bool checkExpandRegionCopy)
{
	if (!resource || !gCreatedResourceBehaviorMetasAlive.load(std::memory_order_acquire))
		return false;
	{
		AcquireSRWLockShared(&gCreatedResourceBehaviorLock);
		const auto it = gCreatedResourceBehaviors.find(resource);
		const bool hit = it != gCreatedResourceBehaviors.end() &&
			((checkDenyCpuRead && it->second.denyCpuRead) ||
			 (checkExpandRegionCopy && it->second.expandRegionCopy));
		ReleaseSRWLockShared(&gCreatedResourceBehaviorLock);
		if (hit)
			return true;
	}

	const DX12CommandExecutionRuntimeSnapshot *snapshot = LoadCommandExecutionRuntimeSnapshot();
	if (!snapshot)
		return false;

	const auto configMatchesFlag = [&](const Bunny::TextureOverrideConfig &cfg) {
		return (checkDenyCpuRead && cfg.denyCpuRead) ||
			(checkExpandRegionCopy && cfg.expandRegionCopy);
	};

	const D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
		desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
		desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
		uint32_t hash = 0;
		if (DX12TryGetTextureHash(resource, &hash) && hash != 0) {
			const auto bucket = snapshot->textureOverridesByHash.find(hash);
			if (bucket != snapshot->textureOverridesByHash.end()) {
				for (const auto &triggered : bucket->second) {
					if (triggered.config && configMatchesFlag(*triggered.config))
						return true;
				}
			}
		}
	} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width > 0) {
		const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = resource->GetGPUVirtualAddress();
		if (gpuVa != 0) {
			DX12BufferResourceSummary bufSummary{};
			const bool resolved = DX12ResolveTrackedBufferResourceByGpuVa(gpuVa, desc.Width, &bufSummary);
			const uint32_t hash = DX12HashBufferResourceView(resolved ? &bufSummary : nullptr, gpuVa, desc.Width);
			if (hash != 0) {
				const auto bucket = snapshot->textureOverridesByHash.find(hash);
				if (bucket != snapshot->textureOverridesByHash.end()) {
					for (const auto &triggered : bucket->second) {
						if (triggered.config && configMatchesFlag(*triggered.config))
							return true;
					}
				}
			}
		}
	}

	if (!snapshot->hasAnyDimensionRules)
		return false;

	D3D12_HEAP_PROPERTIES heapProps{};
	D3D12_HEAP_FLAGS heapFlags = D3D12_HEAP_FLAG_NONE;
	if (FAILED(resource->GetHeapProperties(&heapProps, &heapFlags)))
		return false;

	Bunny::TextureDimensionMatch::Usage usages[2];
	const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(
		static_cast<UINT>(heapProps.Type), desc, usages);
	if (usageCount == 0)
		return false;

	const uint64_t resolution = DX12GetTextureMatchResolution();
	Bunny::TextureMatchViewContext viewCtx{};
	if (heapFlags & D3D12_HEAP_FLAG_SHARED)
		viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::Shared);
	if (heapProps.Type == D3D12_HEAP_TYPE_CUSTOM) {
		viewCtx.hasExtraCpuAccessFlags = true;
		if (heapProps.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE)
			viewCtx.extraCpuAccessFlags = static_cast<uint32_t>(ResourceCPUAccessFlags::WRITE);
		else if (heapProps.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)
			viewCtx.extraCpuAccessFlags = static_cast<uint32_t>(ResourceCPUAccessFlags::READ) |
				static_cast<uint32_t>(ResourceCPUAccessFlags::WRITE);
		else
			viewCtx.extraCpuAccessFlags = 0u;
	}
	for (size_t i = 0; i < usageCount; ++i) {
		for (const auto &triggered : snapshot->textureOverridesByUsage[usages[i]]) {
			if (!triggered.config || !triggered.config->dimensions ||
				!triggered.config->iterations.empty() || !configMatchesFlag(*triggered.config))
				continue;
			if (heapProps.Type == D3D12_HEAP_TYPE_CUSTOM &&
				!CreationRuleMatchesUsage(*triggered.config->dimensions, static_cast<UINT>(heapProps.Type), desc, heapProps.CPUPageProperty))
				continue;
			if (triggered.config->dimensions->Matches(desc, resolution, static_cast<UINT>(heapProps.Type), viewCtx))
				return true;
		}
	}
	return false;
}

bool DX12ModShouldDenyCpuRead(ID3D12Resource *resource)
{
	if (!DX12HasDenyCpuReadOverrides() || !resource)
		return false;
	return ResourceMatchesBehaviorOverride(resource, true, false);
}

bool DX12ModExpandRegionCopyBox(
	ID3D12Resource *dstResource, UINT dstSubresource,
	ID3D12Resource *srcResource, UINT srcSubresource,
	const D3D12_BOX &srcBox, UINT *outDstX, D3D12_BOX *outBox)
{
	if (!DX12HasExpandRegionCopyOverrides() || !dstResource || !srcResource || !outDstX || !outBox)
		return false;
	if (!ResourceMatchesBehaviorOverride(dstResource, false, true))
		return false;

	const D3D12_RESOURCE_DESC dstDesc = dstResource->GetDesc();
	const D3D12_RESOURCE_DESC srcDesc = srcResource->GetDesc();
	const auto isTexDim = [](D3D12_RESOURCE_DIMENSION d) {
		return d == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
			d == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
			d == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	};
	if (!isTexDim(dstDesc.Dimension) || dstDesc.Dimension != srcDesc.Dimension)
		return false;

	const UINT dstMips = dstDesc.MipLevels ? dstDesc.MipLevels : 1u;
	const UINT srcMips = srcDesc.MipLevels ? srcDesc.MipLevels : 1u;
	const UINT dstMip = dstSubresource % dstMips;
	const UINT srcMip = srcSubresource % srcMips;
	const UINT dstMipWidth = (std::max)(1u, static_cast<UINT>(dstDesc.Width >> (std::min)(dstMip, 31u)));
	const UINT srcMipWidth = (std::max)(1u, static_cast<UINT>(srcDesc.Width >> (std::min)(srcMip, 31u)));
	const UINT expandedRight = (std::min)(dstMipWidth, srcMipWidth);

	*outDstX = 0;
	*outBox = srcBox;
	outBox->left = 0;
	outBox->right = expandedRight;
	return true;
}

bool DX12ModExpandRegionCopyFootprintBox(
	ID3D12Resource *dstResource, UINT dstSubresource,
	UINT srcFootprintWidth,
	const D3D12_BOX &srcBox, UINT *outDstX, D3D12_BOX *outBox)
{
	if (!DX12HasExpandRegionCopyOverrides() || !dstResource || !srcFootprintWidth || !outDstX || !outBox)
		return false;
	if (!ResourceMatchesBehaviorOverride(dstResource, false, true))
		return false;

	const D3D12_RESOURCE_DESC dstDesc = dstResource->GetDesc();
	if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
		dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
		return false;

	const UINT dstMips = dstDesc.MipLevels ? dstDesc.MipLevels : 1u;
	const UINT dstMip = dstSubresource % dstMips;
	const UINT dstMipWidth = (std::max)(1u, static_cast<UINT>(dstDesc.Width >> (std::min)(dstMip, 31u)));
	const UINT expandedRight = (std::min)(dstMipWidth, srcFootprintWidth);

	*outDstX = 0;
	*outBox = srcBox;
	outBox->left = 0;
	outBox->right = expandedRight;
	return true;
}


bool CommandListHasRuntimeEffect(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting)
{
	if (!effectCache || !visiting)
		return true;

	auto cached = effectCache->find(name);
	if (cached != effectCache->end())
		return cached->second;
	if (!visiting->insert(name).second)
		return true;

	bool effect = false;
	auto it = commandLists.find(name);
	if (it != commandLists.end()) {
		for (const Bunny::CommandListAction &action : it->second.actions) {
			if (CommandListActionHasRuntimeEffect(
				    action, commandLists, effectCache, visiting)) {
				effect = true;
				break;
			}
		}
	}
	visiting->erase(name);
	(*effectCache)[name] = effect;
	return effect;
}


bool CommandListActionHasTextureOverrideTrigger(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	switch (action.kind) {
	case Bunny::CommandListActionKind::Run:
		return CommandListHasTextureOverrideTrigger(
			action.commandList, commandLists, triggerCache, visiting, proxyGraph);
	case Bunny::CommandListActionKind::CheckTextureOverride:
		return true;
	default:
		return false;
	}
}


bool CommandListHasTextureOverrideTrigger(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	if (!triggerCache || !visiting)
		return false;

	auto cached = triggerCache->find(name);
	if (cached != triggerCache->end())
		return cached->second;
	if (!visiting->insert(name).second)
		return false;

	bool triggered = false;
	auto it = commandLists.find(name);
	if (it != commandLists.end()) {
		for (const Bunny::CommandListAction &action : it->second.actions) {
			if (CommandListActionHasTextureOverrideTrigger(
				    action, commandLists, triggerCache, visiting, proxyGraph)) {
				triggered = true;
				break;
			}
		}
	}
	if (!triggered && proxyGraph && !proxyGraph->Empty()) {
		const auto sources = proxyGraph->sourcesByDestination.find(Bunny::IniDocumentText::ToLower(name));
		if (sources != proxyGraph->sourcesByDestination.end()) {
			for (const auto &source : sources->second) {
				if (CommandListHasTextureOverrideTrigger(source, commandLists, triggerCache, visiting, proxyGraph)) {
					triggered = true;
					break;
				}
			}
		}
	}
	visiting->erase(name);
	(*triggerCache)[name] = triggered;
	return triggered;
}


bool CommandListLinksHaveTextureOverrideTrigger(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const std::wstring &link : links) {
		if (CommandListHasTextureOverrideTrigger(
			    link, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return false;
}


bool TargetNeedsDescriptorBindings(const Bunny::CommandListTarget &target)
{
	return target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
		target.kind == Bunny::CommandListTargetKind::ShaderResource ||
		target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
		target.kind == Bunny::CommandListTargetKind::RenderTarget ||
		target.kind == Bunny::CommandListTargetKind::DepthStencil ||
		target.kind == Bunny::CommandListTargetKind::StreamOutput ||
		target.kind == Bunny::CommandListTargetKind::PoolRange;
}


bool TargetNeedsIaBindings(const Bunny::CommandListTarget &target)
{
	return target.kind == Bunny::CommandListTargetKind::IndexBuffer ||
		target.kind == Bunny::CommandListTargetKind::VertexBuffer;
}


bool CommandListHasDescriptorTextureOverrideTrigger(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	if (!triggerCache || !visiting)
		return false;

	auto cached = triggerCache->find(name);
	if (cached != triggerCache->end())
		return cached->second;
	if (!visiting->insert(name).second)
		return false;

	bool triggered = false;
	auto it = commandLists.find(name);
	if (it != commandLists.end()) {
		for (const Bunny::CommandListAction &action : it->second.actions) {
			if (CommandListActionHasDescriptorTextureOverrideTrigger(
				    action, commandLists, triggerCache, visiting, proxyGraph)) {
				triggered = true;
				break;
			}
		}
	}
	if (!triggered && proxyGraph && !proxyGraph->Empty()) {
		const auto sources = proxyGraph->sourcesByDestination.find(Bunny::IniDocumentText::ToLower(name));
		if (sources != proxyGraph->sourcesByDestination.end()) {
			for (const auto &source : sources->second) {
				if (CommandListHasDescriptorTextureOverrideTrigger(source, commandLists, triggerCache, visiting, proxyGraph)) {
					triggered = true;
					break;
				}
			}
		}
	}
	visiting->erase(name);
	(*triggerCache)[name] = triggered;
	return triggered;
}


bool CommandListHasIaTextureOverrideTrigger(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	if (!triggerCache || !visiting)
		return false;

	auto cached = triggerCache->find(name);
	if (cached != triggerCache->end())
		return cached->second;
	if (!visiting->insert(name).second)
		return false;

	bool triggered = false;
	auto it = commandLists.find(name);
	if (it != commandLists.end()) {
		for (const Bunny::CommandListAction &action : it->second.actions) {
			if (CommandListActionHasIaTextureOverrideTrigger(
				    action, commandLists, triggerCache, visiting, proxyGraph)) {
				triggered = true;
				break;
			}
		}
	}
	if (!triggered && proxyGraph && !proxyGraph->Empty()) {
		const auto sources = proxyGraph->sourcesByDestination.find(Bunny::IniDocumentText::ToLower(name));
		if (sources != proxyGraph->sourcesByDestination.end()) {
			for (const auto &source : sources->second) {
				if (CommandListHasIaTextureOverrideTrigger(source, commandLists, triggerCache, visiting, proxyGraph)) {
					triggered = true;
					break;
				}
			}
		}
	}
	visiting->erase(name);
	(*triggerCache)[name] = triggered;
	return triggered;
}


bool CommandListActionHasDescriptorTextureOverrideTrigger(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	switch (action.kind) {
	case Bunny::CommandListActionKind::Run:
		return CommandListHasDescriptorTextureOverrideTrigger(
			action.commandList, commandLists, triggerCache, visiting, proxyGraph);
	case Bunny::CommandListActionKind::CheckTextureOverride:
		return TargetNeedsDescriptorBindings(action.target);
	default:
		return false;
	}
}


bool CommandListActionHasIaTextureOverrideTrigger(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	switch (action.kind) {
	case Bunny::CommandListActionKind::Run:
		return CommandListHasIaTextureOverrideTrigger(
			action.commandList, commandLists, triggerCache, visiting, proxyGraph);
	case Bunny::CommandListActionKind::CheckTextureOverride:
		return TargetNeedsIaBindings(action.target);
	default:
		return false;
	}
}


bool CommandListLinksHaveDescriptorTextureOverrideTrigger(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const std::wstring &link : links) {
		if (CommandListHasDescriptorTextureOverrideTrigger(
			    link, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return false;
}


bool CommandListLinksHaveIaTextureOverrideTrigger(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const std::wstring &link : links) {
		if (CommandListHasIaTextureOverrideTrigger(
			    link, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return false;
}


bool ShaderOverrideHasTextureOverrideTrigger(
	const Bunny::ShaderOverrideConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const Bunny::CommandListAction &action : config.actions) {
		if (CommandListActionHasTextureOverrideTrigger(
			    action, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return CommandListLinksHaveTextureOverrideTrigger(
		config.commandLists.pre, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveTextureOverrideTrigger(
			config.commandLists.main, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveTextureOverrideTrigger(
			config.commandLists.post, commandLists, triggerCache, proxyGraph);
}


bool ShaderOverridesHaveTextureOverrideTrigger(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::unordered_map<std::wstring, bool> triggerCache;
	for (const auto &item : shaderOverrides) {
		if (ShaderOverrideHasTextureOverrideTrigger(
			    item.second, commandLists, &triggerCache, proxyGraph))
			return true;
	}
	return false;
}


bool ShaderOverrideHasDescriptorTextureOverrideTrigger(
	const Bunny::ShaderOverrideConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const Bunny::CommandListAction &action : config.actions) {
		if (CommandListActionHasDescriptorTextureOverrideTrigger(
			    action, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return CommandListLinksHaveDescriptorTextureOverrideTrigger(
		config.commandLists.pre, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveDescriptorTextureOverrideTrigger(
			config.commandLists.main, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveDescriptorTextureOverrideTrigger(
			config.commandLists.post, commandLists, triggerCache, proxyGraph);
}


bool ShaderOverridesHaveDescriptorTextureOverrideTrigger(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::unordered_map<std::wstring, bool> triggerCache;
	for (const auto &item : shaderOverrides) {
		if (ShaderOverrideHasDescriptorTextureOverrideTrigger(
			    item.second, commandLists, &triggerCache, proxyGraph))
			return true;
	}
	return false;
}


bool ShaderOverrideHasIaTextureOverrideTrigger(
	const Bunny::ShaderOverrideConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const Bunny::CommandListAction &action : config.actions) {
		if (CommandListActionHasIaTextureOverrideTrigger(
			    action, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return CommandListLinksHaveIaTextureOverrideTrigger(
		config.commandLists.pre, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveIaTextureOverrideTrigger(
			config.commandLists.main, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveIaTextureOverrideTrigger(
			config.commandLists.post, commandLists, triggerCache, proxyGraph);
}


bool ShaderOverridesHaveIaTextureOverrideTrigger(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::unordered_map<std::wstring, bool> triggerCache;
	for (const auto &item : shaderOverrides) {
		if (ShaderOverrideHasIaTextureOverrideTrigger(
			    item.second, commandLists, &triggerCache, proxyGraph))
			return true;
	}
	return false;
}


bool ShaderRegexHasTextureOverrideTrigger(
	const Bunny::ShaderRegexConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const Bunny::CommandListAction &action : config.actions) {
		if (CommandListActionHasTextureOverrideTrigger(
			    action, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return CommandListLinksHaveTextureOverrideTrigger(
		config.commandLists.pre, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveTextureOverrideTrigger(
			config.commandLists.main, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveTextureOverrideTrigger(
			config.commandLists.post, commandLists, triggerCache, proxyGraph);
}


bool ShaderRegexesHaveTextureOverrideTrigger(
	const Bunny::ShaderRegexMap &shaderRegexes,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::unordered_map<std::wstring, bool> triggerCache;
	for (const auto &item : shaderRegexes) {
		if (ShaderRegexHasTextureOverrideTrigger(
			    item.second, commandLists, &triggerCache, proxyGraph))
			return true;
	}
	return false;
}


bool ShaderRegexHasExecutableCommands(const Bunny::ShaderRegexConfig &group, bool hasTextureOverrides)
{
	if ((group.staticDraw && group.staticDraw->aborts.Any()) || group.handlingSkip || !group.commandLists.pre.empty() ||
		!group.commandLists.main.empty() || !group.commandLists.post.empty())
		return true;
	// A lone CheckTextureOverride has no target until a reload adds texture overrides.
	return std::any_of(group.actions.begin(), group.actions.end(), [hasTextureOverrides](const auto &action) {
		return hasTextureOverrides || action.kind != Bunny::CommandListActionKind::CheckTextureOverride;
	});
}

bool ShaderRegexesHaveExecutableGroup(
	const Bunny::ShaderRegexMap &shaderRegexes, bool hasTextureOverrides)
{
	return std::any_of(shaderRegexes.begin(), shaderRegexes.end(), [hasTextureOverrides](const auto &entry) {
		return ShaderRegexHasExecutableCommands(entry.second, hasTextureOverrides);
	});
}


bool ShaderRegexHasDescriptorTextureOverrideTrigger(
	const Bunny::ShaderRegexConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const Bunny::CommandListAction &action : config.actions) {
		if (CommandListActionHasDescriptorTextureOverrideTrigger(
			    action, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return CommandListLinksHaveDescriptorTextureOverrideTrigger(
		config.commandLists.pre, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveDescriptorTextureOverrideTrigger(
			config.commandLists.main, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveDescriptorTextureOverrideTrigger(
			config.commandLists.post, commandLists, triggerCache, proxyGraph);
}


bool ShaderRegexesHaveDescriptorTextureOverrideTrigger(
	const Bunny::ShaderRegexMap &shaderRegexes,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::unordered_map<std::wstring, bool> triggerCache;
	for (const auto &item : shaderRegexes) {
		if (ShaderRegexHasDescriptorTextureOverrideTrigger(
			    item.second, commandLists, &triggerCache, proxyGraph))
			return true;
	}
	return false;
}


bool ShaderRegexHasIaTextureOverrideTrigger(
	const Bunny::ShaderRegexConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::set<std::wstring> visiting;
	for (const Bunny::CommandListAction &action : config.actions) {
		if (CommandListActionHasIaTextureOverrideTrigger(
			    action, commandLists, triggerCache, &visiting, proxyGraph))
			return true;
	}
	return CommandListLinksHaveIaTextureOverrideTrigger(
		config.commandLists.pre, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveIaTextureOverrideTrigger(
			config.commandLists.main, commandLists, triggerCache, proxyGraph) ||
		CommandListLinksHaveIaTextureOverrideTrigger(
			config.commandLists.post, commandLists, triggerCache, proxyGraph);
}


bool ShaderRegexesHaveIaTextureOverrideTrigger(
	const Bunny::ShaderRegexMap &shaderRegexes,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	std::unordered_map<std::wstring, bool> triggerCache;
	for (const auto &item : shaderRegexes) {
		if (ShaderRegexHasIaTextureOverrideTrigger(
			    item.second, commandLists, &triggerCache, proxyGraph))
			return true;
	}
	return false;
}


bool TextureOverridesHaveDrawSrvReplacement(
	const Bunny::TextureOverrideMap &textureOverrides,
	const Bunny::CommandListMap &commandLists)
{
	auto actionsHaveDrawSrv = [](const std::vector<Bunny::CommandListAction> &actions) {
		return std::any_of(actions.begin(), actions.end(), [](const auto &action) {
			return action.preferDirectDrawBatch || (action.kind == Bunny::CommandListActionKind::SetShaderResource &&
				Bunny::IsGraphicsShaderStage(action.target.stage));
		});
	};
	std::vector<std::wstring> pending;
	std::unordered_set<std::wstring> visited;
	for (Bunny::TextureOverrideMap::const_iterator bucket = textureOverrides.begin();
	     bucket != textureOverrides.end(); ++bucket) {
		const Bunny::TextureOverrideList &configs = bucket->second;
		for (size_t index = 0; index < configs.size(); ++index) {
			const Bunny::TextureOverrideConfig &config = configs[index];
			if (!config.drawReplaceThisResource.empty() ||
			    config.hasConditionalThisReplacement ||
			    actionsHaveDrawSrv(config.actions))
				return true;
			for (const auto &action : config.actions) {
				if (action.kind == Bunny::CommandListActionKind::Run && !action.commandList.empty()) {
					const auto key = Bunny::IniDocumentText::ToLower(action.commandList);
					if (visited.insert(key).second)
						pending.push_back(key);
				}
			}
		}
	}
	while (!pending.empty()) {
		const auto name = std::move(pending.back());
		pending.pop_back();
		const auto it = std::find_if(commandLists.begin(), commandLists.end(), [&](const auto &kv) {
			return Bunny::IniDocumentText::ToLower(kv.first) == name;
		});
		if (it == commandLists.end())
			continue;
		if (actionsHaveDrawSrv(it->second.actions))
			return true;
		for (const auto &action : it->second.actions) {
			if (action.kind == Bunny::CommandListActionKind::Run && !action.commandList.empty()) {
				const auto key = Bunny::IniDocumentText::ToLower(action.commandList);
				if (visited.insert(key).second)
					pending.push_back(key);
			}
		}
	}
	return false;
}



struct RecordingRequirements {
	bool nativeIaRegions = false;
	bool drawNeedsIa = false;
	bool needsAugmentedGraphicsRoot = false;
	unsigned bindingProperties = 0;
};

unsigned Dx12CommandBindingProperties(const Bunny::CommandListAction &action, UINT64 *readIaSlots,
	MigotoCommandVmUtils::BindingScope scope)
{
	using Kind = Bunny::CommandListActionKind;
	const auto reads = [&](const std::wstring &expression) {
		return MigotoCommandVmUtils::ExpressionParser::BindingProperties(expression, readIaSlots, scope);
	};
	if (action.kind == Kind::ControlFlow) {
		for (const std::wstring_view prefix : {L"if ", L"elif ", L"else if "})
			if (action.key.starts_with(prefix))
				return reads(action.key.substr(prefix.size()));
	} else if (action.kind == Kind::VariableAssignment || action.kind == Kind::LocalVariableAssignment ||
		action.kind == Kind::PostVariableAssignment || action.kind == Kind::SetShaderConstant) {
		unsigned stages = reads(action.value);
		std::wstring poolName, poolIdx;
		if (MigotoCommandVmUtils::ParsePoolVariableSyntax(action.key, poolName, poolIdx))
			stages |= reads(poolIdx);
		return stages;
	} else if (action.kind == Kind::StoreBufferFloat) {
		unsigned stages = reads(action.value);
		if (!action.target.slotExpression.empty())
			stages |= reads(action.target.slotExpression);
		std::wstring poolName, poolIdx;
		if (MigotoCommandVmUtils::ParsePoolVariableSyntax(action.key, poolName, poolIdx))
			stages |= reads(poolIdx);
		return stages;
	}
	unsigned stages = action.inputLayout ? reads(action.inputLayout->indexExpression) : 0;
	if (!action.target.slotExpression.empty())
		stages |= reads(action.target.slotExpression);
	if (!action.target.rangeStartExpression.empty())
		stages |= reads(action.target.rangeStartExpression);
	if (!action.target.rangeEndExpression.empty())
		stages |= reads(action.target.rangeEndExpression);
	if (action.sourceTarget) {
		if (!action.sourceTarget->slotExpression.empty())
			stages |= reads(action.sourceTarget->slotExpression);
		if (!action.sourceTarget->rangeStartExpression.empty())
			stages |= reads(action.sourceTarget->rangeStartExpression);
		if (!action.sourceTarget->rangeEndExpression.empty())
			stages |= reads(action.sourceTarget->rangeEndExpression);
	}
	if (action.poolReference) {
		for (const auto *operand : {&action.poolReference->source, &action.poolReference->destination}) {
			if (!operand->index.empty())
				stages |= reads(operand->index);
			if (!operand->rangeEnd.empty())
				stages |= reads(operand->rangeEnd);
		}
	}
	if (action.bufferRegion) {
		stages |= reads(action.bufferRegion->offset);
		stages |= reads(action.bufferRegion->length);
		const auto &regionSrc = action.bufferRegion->sourceTarget.kind != Bunny::CommandListTargetKind::Unknown ?
			action.bufferRegion->sourceTarget : action.target;
		const bool index = regionSrc.kind == Bunny::CommandListTargetKind::IndexBuffer;
		if (index || regionSrc.kind == Bunny::CommandListTargetKind::VertexBuffer) {
			stages |= MigotoCommandVmUtils::IaProperties;
			if (readIaSlots && !regionSrc.IsDynamicSlot())
				*readIaSlots |= index ? DX12ActiveIaState::IndexPropertyBit : UINT64{1} << regionSrc.slot;
		}
		if (regionSrc.IsDynamicSlot())
			stages |= reads(regionSrc.slotExpression);
	}
	for (const auto &argument : action.drawExpressions)
		stages |= reads(argument.second);
	return stages;
}

static bool SamplesIaBuffer(const Bunny::CommandListAction &action)
{
	if (action.kind != Bunny::CommandListActionKind::ResourceAssignment)
		return false;
	const auto value = Bunny::IniDocumentText::Trim(action.value);
	if (!MigotoIniCommandListUtils::StartsWithI(value, L"sample "))
		return false;
	return !_wcsicmp(value.c_str(), L"sample ib") ||
		!_wcsicmp(value.c_str(), L"sample ib typed") ||
		!_wcsicmp(value.c_str(), L"sample ib typed reuse") ||
		MigotoIniCommandListUtils::StartsWithI(Bunny::IniDocumentText::Trim(value.substr(7)), L"vb");
}

static RecordingRequirements FindRecordingRequirements(const Bunny::CommandListMap &lists,
	const Bunny::ShaderOverrideMap &shaders, const Bunny::TextureOverrideMap &textures,
	const Bunny::ShaderRegexMap &regexes, const DX12CustomShaderElementMap *elements = nullptr, bool gamePresent = true,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr)
{
	// Inspect reachable source actions at reload. An unsupported compiled plan may
	// still execute an automatic draw through the VM when its condition is true.
	using BindingScope = MigotoCommandVmUtils::BindingScope;
	RecordingRequirements result;
	std::vector<std::pair<std::wstring, BindingScope>> pending;
	const auto scan = [&](const std::vector<Bunny::CommandListAction> &actions, BindingScope scope, bool allowGraphicsWrite) {
		for (const auto &action : actions) {
			const auto &regionSrc = (action.bufferRegion && action.bufferRegion->sourceTarget.kind != Bunny::CommandListTargetKind::Unknown) ?
				action.bufferRegion->sourceTarget : action.target;
			result.nativeIaRegions |= action.bufferRegion && (regionSrc.kind == Bunny::CommandListTargetKind::VertexBuffer ||
				regionSrc.kind == Bunny::CommandListTargetKind::IndexBuffer);
			result.drawNeedsIa |= Bunny::IsAutomaticDraw(action.kind) ||
				action.kind == Bunny::CommandListActionKind::DrawAutoStreamOut ||
				action.kind == Bunny::CommandListActionKind::DrawIndexedInstancedIndirect || SamplesIaBuffer(action);
			result.bindingProperties |= Dx12CommandBindingProperties(action, nullptr, scope);
			// Dispatch cannot write graphics slots, but a resource assignment can read them via ref.
			if (allowGraphicsWrite &&
				(action.kind == Bunny::CommandListActionKind::SetShaderResource ||
				 action.kind == Bunny::CommandListActionKind::SetConstantBuffer ||
				 action.kind == Bunny::CommandListActionKind::SetUnorderedAccessView) &&
				Bunny::IsGraphicsShaderStage(action.target.stage)) {
				result.bindingProperties |= DX12GraphicsSrvTableAccess;
				if (action.kind == Bunny::CommandListActionKind::SetConstantBuffer ||
					action.kind == Bunny::CommandListActionKind::SetUnorderedAccessView ||
					action.poolReference || action.sourceTarget || action.target.IsRange() ||
					action.bufferRegion ||
					Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView) ||
					Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::SetViewport))
					result.bindingProperties |= MigotoCommandVmUtils::GraphicsSrvProperties;
			}
			if (action.kind == Bunny::CommandListActionKind::MatchTextures ||
				action.kind == Bunny::CommandListActionKind::SnapshotOriginalTextures ||
				action.kind == Bunny::CommandListActionKind::RestoreOriginalTextures) {
				result.bindingProperties |= DX12GraphicsSrvTableAccess | MigotoCommandVmUtils::GraphicsSrvProperties;
			}
			if (action.bufferRegion &&
				(regionSrc.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
				 regionSrc.kind == Bunny::CommandListTargetKind::ShaderResource) &&
				Bunny::IsGraphicsShaderStage(regionSrc.stage)) {
				result.bindingProperties |= DX12GraphicsSrvTableAccess | MigotoCommandVmUtils::GraphicsSrvProperties;
			}
			if (action.sourceTarget &&
				(action.sourceTarget->kind == Bunny::CommandListTargetKind::ShaderResource ||
				 action.sourceTarget->kind == Bunny::CommandListTargetKind::ConstantBuffer ||
				 action.sourceTarget->kind == Bunny::CommandListTargetKind::UnorderedAccessView) &&
				Bunny::IsGraphicsShaderStage(action.sourceTarget->stage)) {
				result.bindingProperties |= DX12GraphicsSrvTableAccess;
				if (action.sourceTarget->kind == Bunny::CommandListTargetKind::ConstantBuffer ||
					action.sourceTarget->kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
					action.target.stage == Bunny::CommandListShaderStage::Compute ||
					action.kind == Bunny::CommandListActionKind::SetRenderTarget ||
					action.kind == Bunny::CommandListActionKind::SetDepthStencil ||
					action.kind == Bunny::CommandListActionKind::SetStreamOutput ||
					action.kind == Bunny::CommandListActionKind::SetVertexBuffer ||
					action.kind == Bunny::CommandListActionKind::SetIndexBuffer)
					result.bindingProperties |= MigotoCommandVmUtils::GraphicsSrvProperties;
			}
			if (action.sourceTarget &&
				(action.kind == Bunny::CommandListActionKind::SetVertexBuffer ||
				 action.kind == Bunny::CommandListActionKind::SetIndexBuffer) &&
				action.sourceTarget->stage == Bunny::CommandListShaderStage::Compute) {
				result.bindingProperties |= MigotoCommandVmUtils::ComputeSrvProperties;
			}
			if ((action.kind == Bunny::CommandListActionKind::SetVertexBuffer ||
				 action.kind == Bunny::CommandListActionKind::SetIndexBuffer) &&
				(action.sourceTarget || action.bufferRegion)) {
				result.drawNeedsIa = true;
				result.bindingProperties |= MigotoCommandVmUtils::IaProperties;
			} else if (action.kind == Bunny::CommandListActionKind::SetStreamOutput &&
				((action.sourceTarget && (action.sourceTarget->kind == Bunny::CommandListTargetKind::VertexBuffer ||
					action.sourceTarget->kind == Bunny::CommandListTargetKind::IndexBuffer)) ||
				 (action.bufferRegion && (action.bufferRegion->sourceTarget.kind == Bunny::CommandListTargetKind::VertexBuffer ||
					action.bufferRegion->sourceTarget.kind == Bunny::CommandListTargetKind::IndexBuffer)))) {
				result.drawNeedsIa = true;
				result.bindingProperties |= MigotoCommandVmUtils::IaProperties;
			}
			if (action.kind == Bunny::CommandListActionKind::StoreBufferFloat &&
				action.target.kind != Bunny::CommandListTargetKind::Unknown) {
				if (action.target.kind == Bunny::CommandListTargetKind::VertexBuffer ||
					action.target.kind == Bunny::CommandListTargetKind::IndexBuffer) {
					result.nativeIaRegions = true;
					result.bindingProperties |= MigotoCommandVmUtils::IaProperties;
				} else if (action.target.kind == Bunny::CommandListTargetKind::ShaderResource ||
					action.target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
					if (Bunny::IsGraphicsShaderStage(action.target.stage))
						result.bindingProperties |= DX12GraphicsSrvTableAccess | MigotoCommandVmUtils::GraphicsSrvProperties;
					else if (action.target.stage == Bunny::CommandListShaderStage::Compute)
						result.bindingProperties |= MigotoCommandVmUtils::ComputeSrvProperties;
				}
			}
			if (action.kind == Bunny::CommandListActionKind::ClearUav) {
				if (action.target.kind == Bunny::CommandListTargetKind::VertexBuffer ||
					action.target.kind == Bunny::CommandListTargetKind::IndexBuffer) {
					result.drawNeedsIa = true;
					result.bindingProperties |= MigotoCommandVmUtils::IaProperties;
				} else if (action.target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
					action.target.kind == Bunny::CommandListTargetKind::ShaderResource ||
					action.target.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
					if (Bunny::IsGraphicsShaderStage(action.target.stage))
						result.bindingProperties |= DX12GraphicsSrvTableAccess | MigotoCommandVmUtils::GraphicsSrvProperties;
					else if (action.target.stage == Bunny::CommandListShaderStage::Compute)
						result.bindingProperties |= MigotoCommandVmUtils::ComputeSrvProperties;
				}
			}
			if (action.kind == Bunny::CommandListActionKind::ResourceAssignment &&
				!(result.bindingProperties & DX12GraphicsSrvTableAccess)) {
				const auto source = DX12GraphicsTextureSource::Parse(action.value);
				if (source && source->resource.empty())
					result.bindingProperties |= DX12GraphicsSrvTableAccess;
			}
			if (action.kind == Bunny::CommandListActionKind::Run) {
				// Explicitly phased child runs inside command lists are also collected by DX12CollectDispatchBindingProperties
				// under BindingScope::Dispatch so compute overrides do not activate graphics-only texture filter tracking.
				const auto childScope = action.phase == Bunny::CommandListActionPhase::Default ? scope : BindingScope::Dispatch;
				pending.emplace_back(action.commandList, childScope);
			}
		}
	};
	const auto scanOverride = [&](const auto &config, BindingScope scope = BindingScope::All) {
		for (const auto *links : {&config.commandLists.pre, &config.commandLists.main, &config.commandLists.post})
			for (const auto &link : *links)
				pending.emplace_back(link, scope);
		scan(config.actions, scope, scope == BindingScope::All);
	};
	std::unordered_map<std::wstring, const Bunny::CommandListConfig *> byName;
	byName.reserve(lists.size());
	for (const auto &[name, list] : lists)
		byName.emplace(Bunny::IniDocumentText::ToLower(name), &list);
	std::unordered_map<const Bunny::CommandListConfig *, unsigned> visitedScopes;
	std::unordered_map<std::wstring, const Bunny::DX12CustomShaderElementSpec *> gameElements;
	std::unordered_set<std::wstring> graphicsRootElements;
	if (elements) {
		for (const auto &[name, element] : *elements) {
			const auto lower = Bunny::IniDocumentText::ToLower(name);
			const auto &body = element.gameDrawBody;
			if (body && (body->needsObservedIa || element.hasTopology || body->drawsIndexed || !body->assignments.empty()))
				gameElements.emplace(lower, &element);
			if (!element.IsComputeOnly() &&
				(element.HasStreamOutputConfig() || element.iniParamsRegister >= 0 || element.hasSamplerOverride ||
				 element.hasStage[0] || element.hasStage[1] || element.hasStage[2] ||
				 element.hasStage[3] || element.hasStage[4]))
				graphicsRootElements.insert(lower);
		}
	}
	const auto scanPending = [&](bool fromShaderOverride, bool allowGraphicsWrite = true, bool fromGraphicsHook = false) {
		while (!pending.empty()) {
			const auto item = std::move(pending.back());
			pending.pop_back();
			const auto name = Bunny::IniDocumentText::ToLower(item.first);
			const auto scope = item.second;
			if (fromGraphicsHook && graphicsRootElements.contains(name))
				result.needsAugmentedGraphicsRoot = true;
			if (fromShaderOverride || fromGraphicsHook) {
				const auto element = gameElements.find(name);
				if (element != gameElements.end()) {
					const auto &body = *element->second->gameDrawBody;
					result.drawNeedsIa |= body.needsObservedIa || element->second->hasTopology || body.drawsIndexed;
					if (body.needsObservedIa)
						result.bindingProperties |= MigotoCommandVmUtils::IaProperties;
					// Explicitly phased assignments can be absent from the flat action list.
					for (const auto &[action, target] : body.assignments)
						result.bindingProperties |= Dx12CommandBindingProperties(*action);
				}
			}
			const auto list = byName.find(name);
			if (list != byName.end()) {
				const unsigned scopeBits = (scope == BindingScope::All ? 3u : 1u) | (allowGraphicsWrite ? 4u : 0u);
				auto &seenBits = visitedScopes[list->second];
				if ((seenBits & scopeBits) == scopeBits)
					continue;
				seenBits |= scopeBits;
				scan(list->second->actions, scope, allowGraphicsWrite);
				if (proxyGraph && !proxyGraph->Empty()) {
					if (const auto sources = proxyGraph->sourcesByDestination.find(name);
						sources != proxyGraph->sourcesByDestination.end()) {
						for (const auto &source : sources->second)
							pending.emplace_back(source, scope);
					}
				}
			}
		}
	};
	for (const auto &[hash, shader] : shaders)
		scanOverride(shader);
	for (const auto &[name, regex] : regexes)
		if (MatchesGraphicsShader(regex))
			scanOverride(regex);
	scanPending(true, true, true);
	for (const auto &[hash, group] : textures)
		for (const auto &texture : group)
			scanOverride(texture);
	scanPending(false, true, true);
	if (gamePresent) {
		pending.emplace_back(L"Present", BindingScope::All);
		scanPending(false, true, false);
	}
	// Visit shared lists in the broader scope first. A CS-only regex must not
	// re-enable unsupported graphics filters through its flat action list.
	for (const auto &[name, regex] : regexes)
		if (!MatchesGraphicsShader(regex))
			scanOverride(regex, BindingScope::Dispatch);
	scanPending(false, false, false);
	return result;
}

bool DrawCommandsNeedIaState(const Bunny::CommandListMap &lists, const Bunny::ShaderOverrideMap &shaders,
	const Bunny::TextureOverrideMap &textures, const Bunny::ShaderRegexMap &regexes)
{
	return FindRecordingRequirements(lists, shaders, textures, regexes).drawNeedsIa;
}

bool CompiledShaderOverridePlansNeedResidentIaState(
	const std::unordered_map<std::wstring, DX12CompiledShaderOverridePlan> &plans)
{
	for (const auto &entry : plans) {
		if (entry.second.NeedsResidentIaState())
			return true;
	}
	return false;
}


bool CommandListActionHasRuntimeEffect(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting)
{
	return action.kind != Bunny::CommandListActionKind::Run ||
		CommandListHasRuntimeEffect(action.commandList, commandLists, effectCache, visiting);
}


bool CommandListLinksHaveRuntimeEffect(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache)
{
	std::set<std::wstring> visiting;
	for (const std::wstring &link : links) {
		if (CommandListHasRuntimeEffect(link, commandLists, effectCache, &visiting))
			return true;
	}
	return false;
}


bool TextureOverrideActionsHaveRuntimeEffect(
	const Bunny::TextureOverrideConfig &config,
	bool executeDrawActions,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache)
{
	if (config.actions.empty())
		return !config.indexBufferResource.empty() ||
			!config.vertexBufferResources.empty() ||
			(executeDrawActions && config.handlingSkip);

	std::set<std::wstring> visiting;
	for (const Bunny::CommandListAction &action : config.actions) {
		switch (action.kind) {
		case Bunny::CommandListActionKind::Run:
			if (CommandListHasRuntimeEffect(
				    action.commandList, commandLists, effectCache, &visiting))
				return true;
			break;
		case Bunny::CommandListActionKind::CheckTextureOverride:
		case Bunny::CommandListActionKind::ControlFlow:
		case Bunny::CommandListActionKind::SignalPreset:
		case Bunny::CommandListActionKind::VariableAssignment:
		case Bunny::CommandListActionKind::LocalVariableAssignment:
		case Bunny::CommandListActionKind::SetShaderConstant:
		case Bunny::CommandListActionKind::SetIndexBuffer:
		case Bunny::CommandListActionKind::AnalyseOptions:
		case Bunny::CommandListActionKind::ResetPerFrameLimit:
		case Bunny::CommandListActionKind::SetInputLayoutElement:
		case Bunny::CommandListActionKind::SetVertexBuffer:
		case Bunny::CommandListActionKind::SetShaderResource:
		case Bunny::CommandListActionKind::SetThisResource:
		case Bunny::CommandListActionKind::DumpResource:
		case Bunny::CommandListActionKind::StoreBufferFloat:
		case Bunny::CommandListActionKind::ClearUav:
		case Bunny::CommandListActionKind::ResourceAssignment:
		case Bunny::CommandListActionKind::SetConstantBuffer:
		case Bunny::CommandListActionKind::SetUnorderedAccessView:
		case Bunny::CommandListActionKind::SetRenderTarget:
		case Bunny::CommandListActionKind::SetDepthStencil:
		case Bunny::CommandListActionKind::SetStreamOutput:
		case Bunny::CommandListActionKind::Dispatch:
		case Bunny::CommandListActionKind::SetCommandListProxy:
		case Bunny::CommandListActionKind::SetFilterReference:
		case Bunny::CommandListActionKind::MatchTextures:
		case Bunny::CommandListActionKind::SnapshotOriginalTextures:
		case Bunny::CommandListActionKind::RestoreOriginalTextures:
		case Bunny::CommandListActionKind::DrawOverlay:
		case Bunny::CommandListActionKind::UpscalingSwitchBb:
		case Bunny::CommandListActionKind::HandlingAbort:
		case Bunny::CommandListActionKind::PostVariableAssignment:
			return true;
		case Bunny::CommandListActionKind::SetRenderState:
			if (MigotoIniCommandListUtils::EqualsI(action.value, L"null") &&
				(action.key == L"od" || (action.key.size() == 2 && action.key[0] == L'o' &&
					action.key[1] >= L'0' && action.key[1] <= L'7')))
				return true;
			break;
		case Bunny::CommandListActionKind::HandlingSkip:
		case Bunny::CommandListActionKind::Draw:
		case Bunny::CommandListActionKind::DrawIndexed:
		case Bunny::CommandListActionKind::DrawAuto:
		case Bunny::CommandListActionKind::DrawAutoStreamOut:
		case Bunny::CommandListActionKind::DrawIndexedAuto:
		case Bunny::CommandListActionKind::DrawIndexedInstancedAuto:
		case Bunny::CommandListActionKind::DrawFromCaller:
		case Bunny::CommandListActionKind::DrawIndexedInstancedIndirect:
		case Bunny::CommandListActionKind::DrawInstancedIndirect:
		case Bunny::CommandListActionKind::DrawIndexedFromCaller:
			if (executeDrawActions)
				return true;
			break;
		}
	}
	return false;
}


static bool CommandListHasPostPhaseEffect(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *commandListEffect,
	std::unordered_map<std::wstring, bool> *postCache,
	const Bunny::CommandListProxyGraph *proxyGraph,
	std::set<std::wstring> *visiting)
{
	if (const auto cached = postCache->find(name); cached != postCache->end())
		return cached->second;
	if (proxyGraph && proxyGraph->destinations.contains(Bunny::IniDocumentText::ToLower(name))) {
		(*postCache)[name] = true;
		return true;
	}
	if (Bunny::IsCpuCustomShader(name)) {
		(*postCache)[name] = false;
		return false;
	}
	const auto it = commandLists.find(name);
	if (it == commandLists.end() || !visiting->insert(name).second)
		return false;
	bool result = false;
	for (const Bunny::CommandListAction &action : it->second.actions) {
		if (action.phase == Bunny::CommandListActionPhase::PostOnly ||
			action.kind == Bunny::CommandListActionKind::PostVariableAssignment) {
			if (action.kind == Bunny::CommandListActionKind::Run) {
				std::set<std::wstring> runVisit;
				result = CommandListHasRuntimeEffect(action.commandList, commandLists, commandListEffect, &runVisit);
			} else {
				result = true;
			}
		} else if (action.kind == Bunny::CommandListActionKind::Run &&
			action.phase != Bunny::CommandListActionPhase::PreOnly) {
			result = CommandListHasPostPhaseEffect(
				action.commandList, commandLists, commandListEffect, postCache, proxyGraph, visiting);
		}
		if (result)
			break;
	}
	visiting->erase(name);
	(*postCache)[name] = result;
	return result;
}

void BuildDx12RuntimeEffectIndexes(
	const Bunny::TextureOverrideMap &textureOverrides,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *commandListEffect,
	std::unordered_map<std::wstring, bool> *textureOverridePreEffect,
	std::unordered_map<std::wstring, bool> *textureOverridePostEffect,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	if (!commandListEffect || !textureOverridePreEffect || !textureOverridePostEffect)
		return;

	commandListEffect->clear();
	textureOverridePreEffect->clear();
	textureOverridePostEffect->clear();

	if (proxyGraph && !proxyGraph->Empty()) {
		for (const auto &item : commandLists) {
			if (proxyGraph->destinations.contains(Bunny::IniDocumentText::ToLower(item.first)))
				(*commandListEffect)[item.first] = true;
		}
	}

	for (const auto &item : commandLists) {
		std::set<std::wstring> visiting;
		CommandListHasRuntimeEffect(item.first, commandLists, commandListEffect, &visiting);
	}

	std::unordered_map<std::wstring, bool> commandListPostEffect;
	for (const auto &item : commandLists) {
		std::set<std::wstring> visiting;
		CommandListHasPostPhaseEffect(item.first, commandLists, commandListEffect, &commandListPostEffect, proxyGraph, &visiting);
	}

	bool anyDirectPostEffect = false;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			const bool preEffect =
				!config.drawReplaceThisResource.empty() ||
				CommandListLinksHaveRuntimeEffect(
					config.commandLists.pre, commandLists, commandListEffect) ||
				CommandListLinksHaveRuntimeEffect(
					config.commandLists.main, commandLists, commandListEffect) ||
				TextureOverrideActionsHaveRuntimeEffect(
					config, true, commandLists, commandListEffect);
			const bool postActionEffect = std::any_of(config.actions.begin(), config.actions.end(),
				[&](const Bunny::CommandListAction &action) {
					if (action.phase == Bunny::CommandListActionPhase::PostOnly ||
						action.kind == Bunny::CommandListActionKind::PostVariableAssignment) {
						if (action.kind == Bunny::CommandListActionKind::Run)
							return CommandListLinksHaveRuntimeEffect({ action.commandList }, commandLists, commandListEffect);
						return true;
					}
					if ((action.kind == Bunny::CommandListActionKind::HandlingAbort ||
						 action.kind == Bunny::CommandListActionKind::SetCommandListProxy) &&
						action.phase == Bunny::CommandListActionPhase::Default) {
						return true;
					}
					if (action.kind == Bunny::CommandListActionKind::Run &&
						action.phase != Bunny::CommandListActionPhase::PreOnly) {
						std::set<std::wstring> visiting;
						return CommandListHasPostPhaseEffect(
							action.commandList, commandLists, commandListEffect, &commandListPostEffect, proxyGraph, &visiting);
					}
					return false;
				});
			const bool mainLinkPostEffect = std::any_of(config.commandLists.main.begin(), config.commandLists.main.end(),
				[&](const std::wstring &link) {
					std::set<std::wstring> visiting;
					return CommandListHasPostPhaseEffect(
						link, commandLists, commandListEffect, &commandListPostEffect, proxyGraph, &visiting);
				});
			const bool postEffect =
				postActionEffect ||
				mainLinkPostEffect ||
				CommandListLinksHaveRuntimeEffect(
					config.commandLists.post, commandLists, commandListEffect);
			(*textureOverridePreEffect)[config.section] = preEffect;
			(*textureOverridePostEffect)[config.section] = postEffect;
			anyDirectPostEffect |= postEffect;
		}
	}
	if (anyDirectPostEffect) {
		for (const auto &bucket : textureOverrides) {
			for (const Bunny::TextureOverrideConfig &config : bucket.second) {
				if ((*textureOverridePostEffect)[config.section])
					continue;
				if (std::any_of(config.actions.begin(), config.actions.end(),
					[](const Bunny::CommandListAction &action) {
						return action.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
							action.phase != Bunny::CommandListActionPhase::PreOnly;
					}))
					(*textureOverridePostEffect)[config.section] = true;
			}
		}
	}
}


bool AnyRuntimeEffectInMap(
	const std::unordered_map<std::wstring, bool> &effects)
{
	for (const auto &item : effects) {
		if (item.second)
			return true;
	}
	return false;
}


bool CommandListActionHasPhaseRuntimeEffect(
	const Bunny::CommandListAction &action,
	bool includePost,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting,
	bool anyTextureOverridePreEffect,
	bool anyTextureOverridePostEffect)
{
	if (!includePost && action.phase == Bunny::CommandListActionPhase::PostOnly)
		return false;
	if (includePost && action.phase == Bunny::CommandListActionPhase::PreOnly)
		return false;
	switch (action.kind) {
	case Bunny::CommandListActionKind::Run:
		return CommandListHasPhaseRuntimeEffect(
			action.commandList, includePost, commandLists, effectCache, visiting,
			anyTextureOverridePreEffect, anyTextureOverridePostEffect);
	case Bunny::CommandListActionKind::PostVariableAssignment:
		return includePost;
	case Bunny::CommandListActionKind::CheckTextureOverride:
		return includePost ? anyTextureOverridePostEffect :
			anyTextureOverridePreEffect;
	case Bunny::CommandListActionKind::HandlingSkip:
	case Bunny::CommandListActionKind::ControlFlow:
	case Bunny::CommandListActionKind::SignalPreset:
	case Bunny::CommandListActionKind::VariableAssignment:
	case Bunny::CommandListActionKind::LocalVariableAssignment:
	case Bunny::CommandListActionKind::SetShaderConstant:
	case Bunny::CommandListActionKind::SetIndexBuffer:
	case Bunny::CommandListActionKind::AnalyseOptions:
	case Bunny::CommandListActionKind::ResetPerFrameLimit:
	case Bunny::CommandListActionKind::SetInputLayoutElement:
	case Bunny::CommandListActionKind::SetVertexBuffer:
	case Bunny::CommandListActionKind::SetShaderResource:
	case Bunny::CommandListActionKind::SetThisResource:
	case Bunny::CommandListActionKind::DumpResource:
	case Bunny::CommandListActionKind::StoreBufferFloat:
	case Bunny::CommandListActionKind::ClearUav:
	case Bunny::CommandListActionKind::ResourceAssignment:
	case Bunny::CommandListActionKind::SetConstantBuffer:
	case Bunny::CommandListActionKind::SetUnorderedAccessView:
	case Bunny::CommandListActionKind::Draw:
	case Bunny::CommandListActionKind::DrawIndexed:
	case Bunny::CommandListActionKind::DrawAuto:
	case Bunny::CommandListActionKind::DrawAutoStreamOut:
	case Bunny::CommandListActionKind::DrawIndexedAuto:
	case Bunny::CommandListActionKind::DrawIndexedInstancedAuto:
	case Bunny::CommandListActionKind::DrawFromCaller:
	case Bunny::CommandListActionKind::DrawIndexedInstancedIndirect:
	case Bunny::CommandListActionKind::DrawInstancedIndirect:
	case Bunny::CommandListActionKind::DrawIndexedFromCaller:
	case Bunny::CommandListActionKind::Dispatch:
	case Bunny::CommandListActionKind::DispatchIndirect:
	case Bunny::CommandListActionKind::GpuDrawGate:
	case Bunny::CommandListActionKind::SetCommandListProxy:
	case Bunny::CommandListActionKind::SetFilterReference:
	case Bunny::CommandListActionKind::MatchTextures:
	case Bunny::CommandListActionKind::SnapshotOriginalTextures:
	case Bunny::CommandListActionKind::RestoreOriginalTextures:
	case Bunny::CommandListActionKind::SetRenderTarget:
	case Bunny::CommandListActionKind::SetDepthStencil:
	case Bunny::CommandListActionKind::SetStreamOutput:
	case Bunny::CommandListActionKind::DrawOverlay:
	case Bunny::CommandListActionKind::UpscalingSwitchBb:
	case Bunny::CommandListActionKind::HandlingAbort:
		return true;
	case Bunny::CommandListActionKind::SetRenderState:
		return MigotoIniCommandListUtils::EqualsI(action.value, L"null") &&
			(action.key == L"od" || (action.key.size() == 2 && action.key[0] == L'o' &&
				action.key[1] >= L'0' && action.key[1] <= L'7'));
	default:
		return false;
	}
}


bool CommandListHasPhaseRuntimeEffect(
	const std::wstring &name,
	bool includePost,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting,
	bool anyTextureOverridePreEffect,
	bool anyTextureOverridePostEffect)
{
	if (!effectCache || !visiting)
		return true;

	auto cached = effectCache->find(name);
	if (cached != effectCache->end())
		return cached->second;
	if (!visiting->insert(name).second)
		return true;

	bool effect = false;
	auto it = commandLists.find(name);
	if (it != commandLists.end()) {
		for (const Bunny::CommandListAction &action : it->second.actions) {
			if (CommandListActionHasPhaseRuntimeEffect(
				    action, includePost, commandLists, effectCache, visiting,
				    anyTextureOverridePreEffect, anyTextureOverridePostEffect)) {
				effect = true;
				break;
			}
		}
	}
	visiting->erase(name);
	(*effectCache)[name] = effect;
	return effect;
}


void BuildDx12CommandListPhaseRuntimeEffectIndexes(
	const Bunny::CommandListMap &commandLists,
	const DX12CustomShaderElementMap &elements,
	const std::unordered_map<std::wstring, bool> &textureOverridePreEffect,
	const std::unordered_map<std::wstring, bool> &textureOverridePostEffect,
	std::unordered_map<std::wstring, bool> *commandListPreEffect,
	std::unordered_map<std::wstring, bool> *commandListPostEffect,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	if (!commandListPreEffect || !commandListPostEffect)
		return;

	commandListPreEffect->clear();
	commandListPostEffect->clear();
	if (proxyGraph && !proxyGraph->Empty()) {
		for (const auto &item : commandLists) {
			if (proxyGraph->destinations.contains(Bunny::IniDocumentText::ToLower(item.first))) {
				commandListPreEffect->emplace(item.first, true);
				commandListPostEffect->emplace(item.first, true);
			}
		}
	}
	// A game VS/PS invocation runs both halves of its compiled body in the caller's
	// requested phase. The flat action list can omit an explicitly phased draw.
	for (const auto &[name, spec] : elements) {
		if (spec.gameDrawBody) {
			commandListPreEffect->emplace(name, true);
			commandListPostEffect->emplace(name, true);
		}
	}
	const bool anyTextureOverridePreRuntimeEffect =
		AnyRuntimeEffectInMap(textureOverridePreEffect);
	const bool anyTextureOverridePostRuntimeEffect =
		AnyRuntimeEffectInMap(textureOverridePostEffect);

	for (const auto &item : commandLists) {
		std::set<std::wstring> visiting;
		CommandListHasPhaseRuntimeEffect(
			item.first, false, commandLists, commandListPreEffect, &visiting,
			anyTextureOverridePreRuntimeEffect,
			anyTextureOverridePostRuntimeEffect);
	}
	for (const auto &item : commandLists) {
		std::set<std::wstring> visiting;
		CommandListHasPhaseRuntimeEffect(
			item.first, true, commandLists, commandListPostEffect, &visiting,
			anyTextureOverridePreRuntimeEffect,
			anyTextureOverridePostRuntimeEffect);
	}
}


bool LookupRuntimeEffect(
	const std::unordered_map<std::wstring, bool> &effects,
	const std::wstring &section)
{
	auto effect = effects.find(section);
	return effect == effects.end() || effect->second;
}


void BuildDx12TextureOverrideSectionIds(
	const Bunny::TextureOverrideMap &textureOverrides,
	std::unordered_map<std::wstring, uint32_t> *sectionIds)
{
	if (!sectionIds)
		return;

	sectionIds->clear();
	uint32_t nextId = 1;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			if (sectionIds->find(config.section) != sectionIds->end())
				continue;
			(*sectionIds)[config.section] = nextId++;
		}
	}
}


static MigotoCommandVmUtils::ShortcutPermission ReadExpressionShortcutPolicy(
	const Bunny::IniDocument &ini, const wchar_t *path)
{
	const auto *rendering = ini.FindSection(L"Rendering");
	auto enabled = [&](const wchar_t *key) {
		const auto *entry = rendering ? rendering->FindGlobalSetting(key) : nullptr;
		return !entry || MigotoCommandVmUtils::ReadEarlyIniBoolean(entry->value).value_or(true);
	};
	const bool optimizations = enabled(L"mod_runtime_optimizations");
	const bool shortCircuit = enabled(L"expression_short_circuit");
	if (!optimizations || !shortCircuit || migoto::ReadIniLogVerbosity(path) == migoto::LogVerbosity::DEBUG)
		return nullptr;
	return [] { return !DX12FrameAnalysis::IsActive(); };
}

static bool ParseDrawOverrideGateToken(const std::wstring &rawToken, std::vector<Bunny::CommandListTarget> &out)
{
	using Kind = Bunny::CommandListTargetKind;
	using Stage = Bunny::CommandListShaderStage;
	const std::wstring token = Bunny::IniDocumentText::ToLower(rawToken);
	auto addUnique = [&](Kind kind, Stage stage, uint32_t slot) {
		const bool exists = std::any_of(out.begin(), out.end(), [&](const auto &t) {
			return t.kind == kind && t.stage == stage && t.slot == slot;
		});
		if (!exists)
			out.push_back({kind, stage, slot});
	};
	if (token == L"ib") {
		addUnique(Kind::IndexBuffer, Stage::Unknown, 0);
		return true;
	}
	if (token == L"od") {
		addUnique(Kind::DepthStencil, Stage::Unknown, 0);
		return true;
	}
	Kind kind = Kind::Unknown;
	Stage stage = Stage::Unknown;
	unsigned limit = 0;
	std::wstring_view rest(token);
	if (rest.starts_with(L"vb")) {
		kind = Kind::VertexBuffer;
		limit = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
		rest.remove_prefix(2);
	} else if (rest.starts_with(L"so")) {
		kind = Kind::StreamOutput;
		limit = D3D12_SO_BUFFER_SLOT_COUNT;
		rest.remove_prefix(2);
	} else if (rest.size() >= 2 && rest.front() == L'o' && (iswdigit(rest[1]) || rest[1] == L'[')) {
		kind = Kind::RenderTarget;
		limit = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
		rest.remove_prefix(1);
	} else if (rest.size() >= 5 && rest[1] == L's' && rest[2] == L'-') {
		stage = Bunny::ShaderStageFromInitial(rest[0]);
		if (stage == Stage::Unknown)
			return false;
		if (rest.substr(3, 2) == L"cb") {
			kind = Kind::ConstantBuffer;
			limit = 14u;
			rest.remove_prefix(5);
		} else if (rest[3] == L't') {
			kind = Kind::ShaderResource;
			limit = migoto::ShaderResourceSlotCount;
			rest.remove_prefix(4);
		} else if (rest[3] == L'u') {
			kind = Kind::UnorderedAccessView;
			limit = 64u;
			rest.remove_prefix(4);
		} else {
			return false;
		}
	} else {
		return false;
	}
	unsigned first = 0, last = 0;
	if (!rest.empty() && rest.front() == L'[') {
		if (rest.back() != L']')
			return false;
		rest = rest.substr(1, rest.size() - 2);
		const size_t colon = rest.find(L':');
		if (colon == rest.npos ||
			!migoto::ParseTextureSlotIndex(rest.substr(0, colon), limit, first) ||
			!migoto::ParseTextureSlotIndex(rest.substr(colon + 1), limit, last) ||
			first > last)
			return false;
	} else {
		if (!migoto::ParseTextureSlotIndex(rest, limit, first))
			return false;
		last = first;
	}
	for (unsigned slot = first; slot <= last; ++slot)
		addUnique(kind, stage, slot);
	return true;
}

static uint32_t ReadDataCacheBindFlags(const Bunny::IniDocument &ini, std::vector<std::wstring> &warnings)
{
	const auto *rendering = ini.FindSection(L"Rendering");
	if (!rendering)
		return DX12DataCacheBindFlags::None;
	uint32_t flags = DX12DataCacheBindFlags::None;
	if (const auto *entry = rendering->FindGlobalSetting(L"cache_resource_data")) {
		std::wstring_view sv(entry->value);
		for (size_t pos = 0; pos < sv.size();) {
			while (pos < sv.size() && iswspace(sv[pos]))
				++pos;
			const size_t start = pos;
			while (pos < sv.size() && !iswspace(sv[pos]))
				++pos;
			if (pos == start)
				break;
			const std::wstring tok = Bunny::IniDocumentText::ToLower(std::wstring(sv.substr(start, pos - start)));
			if (tok == L"vertex_buffer")
				flags |= DX12DataCacheBindFlags::VertexBuffer;
			else if (tok == L"index_buffer")
				flags |= DX12DataCacheBindFlags::IndexBuffer;
			else if (tok == L"constant_buffer")
				flags |= DX12DataCacheBindFlags::ConstantBuffer;
			else if (tok == L"shader_resource")
				flags |= DX12DataCacheBindFlags::ShaderResource;
			else if (tok == L"stream_output")
				flags |= DX12DataCacheBindFlags::StreamOutput;
			else if (tok == L"unordered_access")
				flags |= DX12DataCacheBindFlags::UnorderedAccess;
			else if (tok == L"all")
				flags |= DX12DataCacheBindFlags::All;
			else if (tok != L"none")
				warnings.push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) +
					L" invalid cache_resource_data option: " + tok);
		}
	}
	if (const auto *region = rendering->FindGlobalSetting(L"track_region_hashes")) {
		if (MigotoCommandVmUtils::ReadEarlyIniBoolean(region->value).value_or(false))
			flags |= DX12DataCacheBindFlags::All;
	}
	return flags;
}

struct DX12BindHazardSlot
{
	std::wstring name;
	bool output = false;
};

struct DX12BindHazardBinding
{
	std::wstring resource;
	bool output = false;
};

struct DX12BindHazardConflict
{
	std::wstring resource;
	std::wstring inputSlot;
	std::wstring outputSlot;
};

class DX12BindHazardTracker
{
public:
	void Reset()
	{
		mBindings.clear();
	}

	std::optional<DX12BindHazardConflict> Observe(const Bunny::CommandListAction &action)
	{
		using Kind = Bunny::CommandListActionKind;
		switch (action.kind) {
		case Kind::SetShaderConstant:
		case Kind::VariableAssignment:
		case Kind::PostVariableAssignment:
		case Kind::LocalVariableAssignment:
			return std::nullopt;
		case Kind::ResourceAssignment: {
			if (action.target.IsRange() || action.target.IsDynamicSlot()) {
				Reset();
				return std::nullopt;
			}
			std::wstring assigned;
			if (action.poolReference) {
				if (action.poolReference->directive != Bunny::PoolDirectiveKind::None) {
					Reset();
					return std::nullopt;
				}
				assigned = StaticPoolSlotKey(action.poolReference->destination);
				if (assigned.empty()) {
					Reset();
					return std::nullopt;
				}
			} else {
				assigned = Bunny::IniDocumentText::ToLower(
					Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
			}
			if (!assigned.empty()) {
				for (auto it = mBindings.begin(); it != mBindings.end();) {
					if (it->second.resource == assigned)
						it = mBindings.erase(it);
					else
						++it;
				}
			}
			return std::nullopt;
		}
		case Kind::SetShaderResource:
		case Kind::SetConstantBuffer:
		case Kind::SetVertexBuffer:
		case Kind::SetIndexBuffer:
		case Kind::SetRenderTarget:
		case Kind::SetDepthStencil:
		case Kind::SetUnorderedAccessView:
		case Kind::SetStreamOutput:
			break;
		default:
			Reset();
			return std::nullopt;
		}
		if (action.target.HasDynamicTarget() || action.target.IsRange() ||
			action.preserveSrvOnNull || action.preserveIaOnNull || action.sourceTarget || action.bufferRegion) {
			Reset();
			return std::nullopt;
		}
		std::wstring staticPoolKey;
		if (action.poolReference) {
			const auto &pr = *action.poolReference;
			if (pr.isCopy || pr.isCopyDesc || pr.isResolveMsaa)
				return std::nullopt;
			staticPoolKey = StaticPoolSlotKey(pr.source);
			if (staticPoolKey.empty()) {
				Reset();
				return std::nullopt;
			}
		}
		const auto slot = PipelineSlotForAction(action);
		if (!slot)
			return std::nullopt;
		mBindings.erase(slot->name);
		const bool isCopy = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::Copy) ||
			Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::CopyDesc) ||
			Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::ResolveMsaa);
		const std::wstring raw = Bunny::IniDocumentText::Trim(action.resource);
		const bool isExplicitRef = Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::Reference) ||
			MigotoIniCommandListUtils::StartsWithI(raw, L"ref ");
		const std::wstring resName = !staticPoolKey.empty() ? staticPoolKey : Bunny::IniDocumentText::ToLower(
			Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(raw));
		const auto isNamedResourceRef = [](const std::wstring &name) {
			if (name.starts_with(L"resource"))
				return true;
			if (!name.empty() && name.front() == L'\\') {
				const size_t slash = name.rfind(L'\\');
				if (slash != std::wstring::npos && name.compare(slash + 1, 8, L"resource") == 0)
					return true;
			}
			return false;
		};
		if (isCopy || resName.empty() || resName == L"null" || resName == L"this" ||
			(staticPoolKey.empty() && !isNamedResourceRef(resName))) {
			return std::nullopt;
		}
		// Plain `ps-t0 = ResourceX` / `o0 = ResourceX` binds by reference unless copy_* is specified.
		(void)isExplicitRef;
		std::optional<DX12BindHazardConflict> conflict;
		for (auto it = mBindings.begin(); it != mBindings.end();) {
			if (it->second.resource != resName || it->second.output == slot->output) {
				++it;
				continue;
			}
			if (!conflict) {
				conflict = DX12BindHazardConflict{
					resName,
					slot->output ? it->first : slot->name,
					slot->output ? slot->name : it->first
				};
			}
			if (!slot->output)
				return conflict;
			it = mBindings.erase(it);
		}
		mBindings.emplace(slot->name, DX12BindHazardBinding{resName, slot->output});
		return conflict;
	}

private:
	static std::wstring StaticPoolSlotKey(const Bunny::TexturePoolOperand &op)
	{
		if (op.allSlots || !op.rangeEnd.empty())
			return {};
		const std::wstring &pool = !op.scopedPool.empty() ? op.scopedPool : op.name;
		if (pool.empty())
			return {};
		if (op.staticSlot.has_value())
			return Bunny::IniDocumentText::ToLower(pool) + L"[" + std::to_wstring(*op.staticSlot) + L"]";
		const std::wstring trimmed = Bunny::IniDocumentText::Trim(op.index);
		if (trimmed.empty())
			return {};
		for (wchar_t ch : trimmed) {
			if (ch < L'0' || ch > L'9')
				return {};
		}
		return Bunny::IniDocumentText::ToLower(pool) + L"[" + trimmed + L"]";
	}

	static std::wstring StagePrefix(Bunny::CommandListShaderStage stage)
	{
		switch (stage) {
		case Bunny::CommandListShaderStage::Vertex: return L"vs-";
		case Bunny::CommandListShaderStage::Hull: return L"hs-";
		case Bunny::CommandListShaderStage::Domain: return L"ds-";
		case Bunny::CommandListShaderStage::Geometry: return L"gs-";
		case Bunny::CommandListShaderStage::Pixel: return L"ps-";
		case Bunny::CommandListShaderStage::Compute: return L"cs-";
		default: return L"";
		}
	}

	static std::optional<DX12BindHazardSlot> PipelineSlotForAction(const Bunny::CommandListAction &action)
	{
		using Kind = Bunny::CommandListActionKind;
		const std::wstring idx = std::to_wstring(action.target.slot);
		switch (action.kind) {
		case Kind::SetShaderResource: {
			const auto p = StagePrefix(action.target.stage);
			if (p.empty()) return std::nullopt;
			return DX12BindHazardSlot{p + L"t" + idx, false};
		}
		case Kind::SetConstantBuffer: {
			const auto p = StagePrefix(action.target.stage);
			if (p.empty()) return std::nullopt;
			return DX12BindHazardSlot{p + L"cb" + idx, false};
		}
		case Kind::SetVertexBuffer:
			return DX12BindHazardSlot{L"vb" + idx, false};
		case Kind::SetIndexBuffer:
			return DX12BindHazardSlot{L"ib", false};
		case Kind::SetRenderTarget:
			return DX12BindHazardSlot{L"o" + idx, true};
		case Kind::SetDepthStencil:
			return DX12BindHazardSlot{L"od", true};
		case Kind::SetUnorderedAccessView: {
			const auto p = StagePrefix(action.target.stage);
			return DX12BindHazardSlot{(p.empty() ? L"o-" : p) + L"u" + idx, true};
		}
		case Kind::SetStreamOutput:
			return DX12BindHazardSlot{L"so" + idx, true};
		default:
			return std::nullopt;
		}
	}

	std::unordered_map<std::wstring, DX12BindHazardBinding> mBindings;
};

static void AuditActionListBindHazards(
	const std::wstring &sectionName,
	const std::vector<Bunny::CommandListAction> &actions,
	std::vector<std::wstring> &warnings)
{
	for (const bool checkPost : { false, true }) {
		DX12BindHazardTracker tracker;
		for (const auto &action : actions) {
			if (action.kind == Bunny::CommandListActionKind::ControlFlow) {
				tracker.Reset();
				continue;
			}
			const bool isPost = action.phase == Bunny::CommandListActionPhase::PostOnly;
			if (isPost != checkPost)
				continue;
			if (const auto conflict = tracker.Observe(action)) {
				warnings.push_back(L"Bind hazard in [" + sectionName + L"]: " +
					conflict->resource + L" bound simultaneously to " +
					conflict->inputSlot + L" and " + conflict->outputSlot);
			}
		}
	}
}

static void ReadAutoCheckTextureSlots(
	const Bunny::IniDocument &ini,
	std::vector<Bunny::CommandListTarget> &graphicsOut,
	std::vector<Bunny::CommandListTarget> &computeOut,
	std::vector<std::wstring> &warnings)
{
	graphicsOut.clear();
	computeOut.clear();
	const auto *rendering = ini.FindSection(L"Rendering");
	if (!rendering)
		return;
	const auto *entry = rendering->FindGlobalSetting(L"auto_check_texture_slots");
	if (!entry)
		return;
	const std::wstring trimmed = Bunny::IniDocumentText::Trim(entry->value);
	if (trimmed.empty())
		return;
	std::vector<migoto::ConfiguredTextureSlot> parsed;
	std::wstring invalidToken;
	if (!migoto::ParseConfiguredTextureSlots(trimmed, parsed, invalidToken)) {
		warnings.push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) +
			L" invalid auto_check_texture_slots token: " + invalidToken);
		return;
	}
	using Kind = Bunny::CommandListTargetKind;
	using Stage = Bunny::CommandListShaderStage;
	for (const auto &slot : parsed) {
		switch (slot.kind) {
		case migoto::TextureSlotKind::IndexBuffer:
			graphicsOut.push_back({Kind::IndexBuffer, Stage::Unknown, 0});
			break;
		case migoto::TextureSlotKind::VertexBuffer:
			graphicsOut.push_back({Kind::VertexBuffer, Stage::Unknown, slot.slot});
			break;
		case migoto::TextureSlotKind::PixelSrv:
			graphicsOut.push_back({Kind::ShaderResource, Stage::Pixel, slot.slot});
			break;
		case migoto::TextureSlotKind::VertexSrv:
			graphicsOut.push_back({Kind::ShaderResource, Stage::Vertex, slot.slot});
			break;
		case migoto::TextureSlotKind::ComputeSrv:
			computeOut.push_back({Kind::ShaderResource, Stage::Compute, slot.slot});
			break;
		}
	}
}

static DX12DHashSettings ReadDHashSettings(const Bunny::IniDocument &ini, std::vector<std::wstring> &warnings)
{
	DX12DHashSettings settings;
	const auto *rendering = ini.FindSection(L"Rendering");
	if (!rendering)
		return settings;
	if (const auto *entry = rendering->FindGlobalSetting(L"dhash_mip_size")) {
		const auto parsed = MigotoCommandVmUtils::ReadEarlyIniInteger(entry->value);
		if (parsed)
			settings.mipSize = static_cast<UINT>((std::max)(0, *parsed));
		else
			warnings.push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) +
				L" invalid dhash_mip_size: " + entry->value);
	}
	if (const auto *entry = rendering->FindGlobalSetting(L"dhash_allow_rehash")) {
		const auto parsed = MigotoCommandVmUtils::ReadEarlyIniBoolean(entry->value);
		if (parsed)
			settings.allowRehash = *parsed;
		else
			warnings.push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) +
				L" invalid dhash_allow_rehash: " + entry->value);
	}
	return settings;
}

static bool ReferencesDHashFeature(const Bunny::IniDocument &ini,
	const Bunny::ResourceFilterMap &filters,
	const Bunny::ResourceMap &resources,
	const Bunny::FileTexturePoolMap &pools)
{
	if (!filters.empty())
		return true;
	for (const auto &[name, cfg] : resources) {
		if (cfg.hasMatchDhash)
			return true;
	}
	for (const auto &[name, pool] : pools) {
		if (pool && pool->resource.hasMatchDhash)
			return true;
	}
	for (const auto &section : ini.Sections()) {
		for (const auto &entry : section.entries) {
			const auto lower = Bunny::IniDocumentText::ToLower(entry.rawLine);
			if (lower.find(L"hammingdistance") != std::wstring::npos ||
				lower.find(L"matchtextures") != std::wstring::npos ||
				lower.find(L"ps-t[filter") != std::wstring::npos)
				return true;
		}
	}
	return false;
}

static DX12DrawOverrideGateConfig ReadDrawOverrideGate(const Bunny::IniDocument &ini,
	std::vector<std::wstring> &warnings)
{
	const auto *rendering = ini.FindSection(L"Rendering");
	const auto *entry = rendering ? rendering->FindGlobalSetting(L"draw_has_override_slots") : nullptr;
	if (!entry)
		return {};
	DX12DrawOverrideGateConfig gate;
	std::wstring_view sv(entry->value);
	for (size_t pos = 0; pos < sv.size();) {
		while (pos < sv.size() && iswspace(sv[pos]))
			++pos;
		const size_t start = pos;
		while (pos < sv.size() && !iswspace(sv[pos]))
			++pos;
		if (pos == start)
			break;
		const std::wstring token(sv.substr(start, pos - start));
		if (!ParseDrawOverrideGateToken(token, gate.slots)) {
			warnings.push_back(entry->sourcePath + L":" + std::to_wstring(entry->lineNumber) +
				L" invalid draw_has_override_slots entry: " + token);
			return {};
		}
	}
	if (const auto *region = rendering->FindGlobalSetting(L"track_region_hashes"))
		gate.regionHashes = MigotoCommandVmUtils::ReadEarlyIniBoolean(region->value).value_or(false);
	return gate;
}

static bool ReferencesDrawOverrideOperand(const Bunny::IniDocument &ini)
{
	constexpr std::wstring_view name = L"draw_has_override";
	for (const auto &section : ini.Sections()) {
		using Text = MigotoIniCommandListUtils;
		if (!Text::IsExplicitCommandListSection(section.name) && !Text::StartsWithI(section.name, L"TextureOverride") &&
			!Text::StartsWithI(section.name, L"ShaderOverride") && !(Text::StartsWithI(section.name, L"ShaderRegex") &&
			Bunny::MigotoShaderRegexParserText::IsShaderRegexMainSection(section.name)))
			continue;
		for (const auto &entry : section.entries) {
			const auto line = Bunny::IniDocumentText::ToLower(entry.rawLine);
			size_t pos = line.find(name);
			while (pos != line.npos) {
				const auto identifier = [](wchar_t ch) { return iswalnum(ch) || ch == L'_' || ch == L'$' || ch == L'\\'; };
				const size_t end = pos + name.size();
				if ((!pos || !identifier(line[pos - 1])) && (end == line.size() || !identifier(line[end])))
					return true;
				pos = line.find(name, end);
			}
		}
	}
	return false;
}

// DX11 accepts ref and unless_null on either side of the named source.
// An undeclared optional source is rejected as a command when the INI loads.
static bool PrepareGameIaReference(Bunny::CommandListAction &action, const Bunny::IniDocument &ini)
{
	using Kind = Bunny::CommandListActionKind;
	using Text = Bunny::MigotoCommandListParserText;
	if (action.kind != Kind::SetIndexBuffer &&
		(action.kind != Kind::SetVertexBuffer || action.target.slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT))
		return true;
	const auto options = Text::ReadReferenceOptions(action.value);
	const auto &source = options.source;
	if (!options.unlessNull || (!Text::StartsWithI(source, L"Resource") && !Text::EqualsI(source, L"null")))
		return true;
	if (Text::EqualsI(source, L"null")) {
		action.value = action.resource = L"null";
		action.preserveIaOnNull = false;
		return true;
	}
	migoto::NamespaceScanner namespaceScanner;
	for (size_t i = 0; i < source.size(); ++i) {
		if (!namespaceScanner.Consume(source[i], source, i) && iswspace(source[i]))
			return true; // Additional operands still disqualify this game body.
	}
	const auto scoped = Text::ResolveResourceReference(source, action.iniNamespace);
	auto section = ini.FindSection(scoped.c_str());
	if (!section && scoped != source)
		section = ini.FindSection(source.c_str());
	if (!section)
		return false;
	action.value = std::move(source);
	action.resource = section->name;
	action.preserveIaOnNull = true;
	return true;
}

static bool IsGameGeometryList(const std::wstring &name)
{
	using Text = Bunny::MigotoCommandListParserText;
	return Text::StartsWithI(name, L"CommandList") || Text::StartsWithI(name, L"BuiltInCommandList");
}

static std::shared_ptr<const Bunny::GameShaderDrawBody> BuildGameDrawBody(
	const std::shared_ptr<const Bunny::ShaderDrawLists> &lists, const Bunny::PhasedCommandList &root,
	const MigotoCommandVmUtils::GlobalVariables &declarations, const Bunny::CommandListProxyGraph &proxyGraph)
{
	using Vm = MigotoCommandVmUtils;
	using Kind = Bunny::CommandListActionKind;
	Bunny::GameShaderDrawBody body{lists, &root};
	std::vector<const Bunny::PhasedCommandList *> pending{&root};
	std::unordered_set<const Bunny::PhasedCommandList *> visited;
	bool hasDrawOrAbort = false;
	while (!pending.empty()) {
		const auto *section = pending.back();
		pending.pop_back();
		if (!visited.insert(section).second)
			continue;
		for (const auto *phase : {&section->pre, &section->post}) {
			for (const auto &action : *phase) {
				if (Bunny::IsAutomaticDraw(action.kind)) {
					body.needsObservedIa = true;
					hasDrawOrAbort = true;
					continue;
				}
				switch (action.kind) {
				case Kind::Run: {
					if (!IsGameGeometryList(action.commandList))
						return {};
					const auto lower = Bunny::IniDocumentText::ToLower(action.commandList);
					const auto found = lists->find(lower);
					if (found != lists->end())
						pending.push_back(&found->second);
					if (const auto sources = proxyGraph.sourcesByDestination.find(lower);
						sources != proxyGraph.sourcesByDestination.end()) {
						for (const auto &source : sources->second) {
							if (const auto srcFound = lists->find(Bunny::IniDocumentText::ToLower(source));
								srcFound != lists->end())
								pending.push_back(&srcFound->second);
						}
					}
					body.callsChildren = true;
					break;
				}
				case Kind::SetCommandListProxy:
					body.callsChildren = true;
					hasDrawOrAbort = true;
					break;
				case Kind::SetVertexBuffer: {
					const auto source = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.value);
					if (action.target.slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
						(!action.preserveIaOnNull && source.find_first_of(L" \t") != std::wstring::npos))
						return {};
					[[fallthrough]];
				}
				case Kind::SetIndexBuffer:
					if (!DX12IsNamedGraphicsBinding(action))
						return {};
					body.needsObservedIa = true;
					break;
				case Kind::DrawIndexed:
					body.drawsIndexed = true;
					[[fallthrough]];
				case Kind::Draw: case Kind::HandlingAbort:
					hasDrawOrAbort = true;
					break;
				case Kind::SetShader: case Kind::SetRenderState: case Kind::SetRenderTarget: case Kind::SetDepthStencil:
					if (section != &root)
						return {};
					break;
				case Kind::VariableAssignment: {
					auto &target = body.assignments[&action];
					const auto found = Vm::FindGlobal(declarations, action.key, action.iniNamespace);
					if (found != declarations.values.end() && !declarations.locked.contains(found->first))
						target = found->first;
					break;
				}
				case Kind::ControlFlow: case Kind::SignalPreset: case Kind::LocalVariableAssignment:
					break;
				default:
					return {};
				}
			}
		}
	}
	return hasDrawOrAbort || !body.assignments.empty() ? std::make_shared<Bunny::GameShaderDrawBody>(std::move(body)) : nullptr;
}

// Compile phased actions once per INI generation. Both the game and Present
// executors retain the original INI statement's identity when a preset is signalled.
static void BindGraphicsShaderBodies(const Bunny::IniDocument &ini, DX12CustomShaderElementMap &elements, bool hasOverrides,
	MigotoCommandVmUtils::GlobalVariables &declarations, const Bunny::CommandListProxyGraph &proxyGraph)
{
	using Kind = Bunny::CommandListActionKind;
	std::vector<std::wstring> roots;
	for (const auto &[name, spec] : elements) {
		const auto *section = ini.FindSection(name.c_str());
		const bool hasGraphicsStage = spec.hasStage[0] || spec.hasStage[1] || spec.hasStage[2] ||
			spec.hasStage[3] || spec.hasStage[4];
		if (!spec.callerGraphics && !spec.hasStage[5] && hasGraphicsStage && section &&
			(hasOverrides || std::ranges::any_of(section->entries, [](const auto &entry) { return bool(entry.presetCommand); })))
			roots.push_back(name);
	}
	// Bind names in source order, before splitting pre and post actions.
	std::optional<Bunny::CommandListDeclarations> variables;
	const auto acceptSection = [&](const auto &name) {
		// Named children bind against the same declaration table in the phased compiler.
		variables.reset();
		if (IsGameGeometryList(name))
			return true;
		if (!Bunny::DX12CustomShaderElementParser::IsCustomShaderSectionName(name))
			return false;
		if (hasOverrides)
			variables.emplace(&declarations);
		return true;
	};
	const auto acceptAction = [&](auto &action) {
		if (!PrepareGameIaReference(action, ini))
			return false;
		if (!variables)
			return true;
		if (action.kind == Kind::VariableAssignment)
			return variables->ValidAssignment(action.key, action.value, action.iniNamespace);
		return variables->Observe(action);
	};
	auto bodies = std::make_shared<const Bunny::ShaderDrawLists>(Bunny::CompilePhasedCommandLists<Bunny::ShaderDrawLists>(
		ini, std::move(roots), true, acceptSection, acceptAction, hasOverrides ? &declarations : nullptr));
	for (auto &[name, spec] : elements) {
		const auto found = bodies->find(Bunny::IniDocumentText::ToLower(name));
		if (found == bodies->end() || spec.callerGraphics || spec.inlineGraphics)
			continue;
		const auto &body = found->second;
		const auto any = [&](auto match) {
			return std::ranges::any_of(body.pre, match) || std::ranges::any_of(body.post, match);
		};
		const bool hasPreset = any([](const auto &action) { return action.kind == Kind::SignalPreset; });
		const bool hasGraphicsStage = spec.hasStage[0] || spec.hasStage[1] || spec.hasStage[2] ||
			spec.hasStage[3] || spec.hasStage[4];
		if (hasOverrides && !spec.hasOutputAssignment && !spec.hasStreamOutputAssignment &&
			!spec.hasStage[5] && hasGraphicsStage)
			spec.gameDrawBody = BuildGameDrawBody(bodies, body, declarations, proxyGraph);
		if (hasPreset) {
			spec.hasDrawCommand |= any([](const auto &action) {
				return action.kind == Kind::Draw || action.kind == Kind::DrawIndexed || Bunny::IsAutomaticDraw(action.kind) ||
					Bunny::IsIndirectGraphicsDraw(action.kind) || action.kind == Kind::DrawFromCaller || action.kind == Kind::DrawIndexedFromCaller;
			});
			spec.deferredPresetBody = std::shared_ptr<const Bunny::PhasedCommandList>(bodies, &body);
		}
	}
}

struct DX12BindFlagEndpoint
{
	Bunny::ResourceConfig *resource = nullptr;
	Bunny::FileTexturePool *pool = nullptr;

	bool Valid() const noexcept { return resource != nullptr || pool != nullptr; }

	const Bunny::ResourceConfig *TargetConfig() const noexcept
	{
		if (pool)
			return &pool->ResolveRoot()->resource;
		return resource;
	}

	bool Add(uint32_t extraBind, uint32_t extraMisc, std::vector<std::wstring> *warnings) const
	{
		if (pool)
			return pool->PropagateFlags(extraBind, extraMisc, warnings);
		if (resource)
			return Bunny::AddCustomResourceFlags(*resource, extraBind, extraMisc, warnings);
		return false;
	}
};

struct DX12DeferredBindFlagEdge
{
	DX12BindFlagEndpoint src;
	DX12BindFlagEndpoint dst;
};

static void PropagateResourceBindFlags(
	Bunny::ResourceMap &resources,
	Bunny::FileTexturePoolMap &texturePools,
	const Bunny::CommandListMap &commandLists,
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::ShaderRegexMap &shaderRegexes,
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::vector<Bunny::CommandListConfig> &extraCommandSections,
	std::vector<std::wstring> &warnings)
{
	std::unordered_map<std::wstring, Bunny::ResourceConfig *> resByLower;
	resByLower.reserve(resources.size());
	for (auto &[name, cfg] : resources)
		resByLower.emplace(Bunny::IniDocumentText::ToLower(name), &cfg);

	std::unordered_map<std::wstring, Bunny::FileTexturePool *> poolByLower;
	poolByLower.reserve(texturePools.size());
	for (auto &[name, pool] : texturePools) {
		if (pool)
			poolByLower.emplace(Bunny::IniDocumentText::ToLower(name), pool.get());
	}

	const auto resolveName = [&](const std::wstring &rawName) -> DX12BindFlagEndpoint {
		if (rawName.empty())
			return {};
		std::wstring key = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(rawName));
		if (const size_t bracket = key.find(L'['); bracket != std::wstring::npos)
			key.resize(bracket);
		if (const auto pit = poolByLower.find(key); pit != poolByLower.end())
			return { nullptr, pit->second };
		if (const auto rit = resByLower.find(key); rit != resByLower.end())
			return { rit->second, nullptr };
		return {};
	};

	const auto resolvePoolOperand = [&](const Bunny::TexturePoolOperand &op) -> DX12BindFlagEndpoint {
		if (!op.scopedPool.empty()) {
			if (const auto ep = resolveName(op.scopedPool); ep.Valid())
				return ep;
		}
		if (!op.name.empty())
			return resolveName(op.name);
		return {};
	};

	std::vector<DX12DeferredBindFlagEdge> edges;
	const auto inspectActionList = [&](const std::vector<Bunny::CommandListAction> &actions) {
		for (const auto &action : actions) {
			const bool isDeepCopy =
				Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::Copy) ||
				Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::CopyDesc) ||
				Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::ResolveMsaa);

			uint32_t slotBind = 0;
			uint32_t slotMisc = 0;
			bool isSlotBinding = false;
			switch (action.kind) {
			case Bunny::CommandListActionKind::SetConstantBuffer:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::SetShaderResource:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
				if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView))
					slotMisc = static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::SetUnorderedAccessView:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
				if (Bunny::HasCopyOption(action.copyOptions, Bunny::ResourceCopyOptionFlags::RawView))
					slotMisc = static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::SetRenderTarget:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::SetDepthStencil:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::SetIndexBuffer:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::INDEX_BUFFER);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::SetVertexBuffer:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::VERTEX_BUFFER);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::SetStreamOutput:
				slotBind = static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT);
				isSlotBinding = true;
				break;
			case Bunny::CommandListActionKind::DispatchIndirect:
			case Bunny::CommandListActionKind::DrawInstancedIndirect:
			case Bunny::CommandListActionKind::DrawIndexedInstancedIndirect:
				slotMisc = static_cast<uint32_t>(Bunny::ResourceMiscFlags::DrawIndirectArgs);
				isSlotBinding = true;
				break;
			default:
				break;
			}

			if (isSlotBinding && !isDeepCopy && !action.sourceTarget) {
				DX12BindFlagEndpoint srcEp{};
				if (action.poolReference) {
					if (!action.poolReference->isCopy && !action.poolReference->isCopyDesc && !action.poolReference->isResolveMsaa)
						srcEp = resolvePoolOperand(action.poolReference->source);
				} else if (!action.resource.empty()) {
					srcEp = resolveName(action.resource);
				}
				if (srcEp.Valid())
					srcEp.Add(slotBind, slotMisc, &warnings);
				continue;
			}

			if (action.kind == Bunny::CommandListActionKind::ResourceAssignment) {
				if (action.poolReference) {
					const auto &pr = *action.poolReference;
					const bool isRef = pr.directive == Bunny::PoolDirectiveKind::SetProxy ||
						(pr.directive == Bunny::PoolDirectiveKind::None && !pr.isCopy && !pr.isCopyDesc && !pr.isResolveMsaa);
					if (isRef) {
						const auto srcEp = resolvePoolOperand(pr.source);
						const auto dstEp = resolvePoolOperand(pr.destination);
						if (srcEp.Valid() && dstEp.Valid() && srcEp.TargetConfig() != dstEp.TargetConfig())
							edges.push_back({ srcEp, dstEp });
					}
				} else if (action.preparedResourceReference && !action.sourceTarget && !isDeepCopy) {
					const auto srcEp = resolveName(action.preparedResourceReference->target);
					const auto dstEp = resolveName(action.preparedResourceReference->normalizedName);
					if (srcEp.Valid() && dstEp.Valid() && srcEp.TargetConfig() != dstEp.TargetConfig())
						edges.push_back({ srcEp, dstEp });
				} else if (action.bufferRegion && action.bufferRegion->IsReference() && !action.sourceTarget) {
					const auto srcEp = action.bufferRegion->sourcePool ?
						resolvePoolOperand(*action.bufferRegion->sourcePool) :
						resolveName(action.bufferRegion->source);
					const auto dstEp = action.bufferRegion->destPool ?
						resolvePoolOperand(*action.bufferRegion->destPool) :
						resolveName(action.resource);
					if (srcEp.Valid() && dstEp.Valid() && srcEp.TargetConfig() != dstEp.TargetConfig())
						edges.push_back({ srcEp, dstEp });
				}
			}
		}
	};

	for (const auto &[name, cl] : commandLists)
		inspectActionList(cl.actions);
	for (const auto &[h, so] : shaderOverrides)
		inspectActionList(so.actions);
	for (const auto &[name, sr] : shaderRegexes)
		inspectActionList(sr.actions);
	for (const auto &[h, list] : textureOverrides) {
		for (const auto &to : list)
			inspectActionList(to.actions);
	}
	for (const auto &extra : extraCommandSections)
		inspectActionList(extra.actions);

	bool changed = false;
	do {
		changed = false;
		for (const auto &edge : edges) {
			const auto *srcCfg = edge.src.TargetConfig();
			const auto *dstCfg = edge.dst.TargetConfig();
			if (!srcCfg || !dstCfg)
				continue;
			if ((dstCfg->bindFlagsMask & ~srcCfg->bindFlagsMask) == 0 &&
				(dstCfg->miscFlagsMask & ~srcCfg->miscFlagsMask) == 0)
				continue;
			const uint32_t oldBind = srcCfg->bindFlagsMask;
			const uint32_t oldMisc = srcCfg->miscFlagsMask;
			edge.src.Add(dstCfg->bindFlagsMask, dstCfg->miscFlagsMask, &warnings);
			if (srcCfg->bindFlagsMask != oldBind || srcCfg->miscFlagsMask != oldMisc)
				changed = true;
		}
	} while (changed);
}

bool DX12ModRuntimeLoad(
	const wchar_t *configPath,
	std::wstring *statusMessage,
	bool *hasWarnings,
	bool *hasErrors,
	DX12ModLoadReason reason,
	migoto::XInputReader controllerReader)
{
	DX12CollectRetiredPipelines();
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad)) {
		if (statusMessage)
			*statusMessage = L"Mod loading is disabled by the active DX12 gates";
		if (hasWarnings)
			*hasWarnings = false;
		if (hasErrors)
			*hasErrors = true;
		return false;
	}
	// The deferred startup load can overlap a user reload from another swap
	// chain. Publish settings, bindings and mod tables in the same load order.
	std::lock_guard loadLock(gKeyFrameMutex);
	Bunny::MigotoIniLoadResult iniLoad;
	Bunny::ShaderOverrideMap shaderOverrides;
	Bunny::ShaderRegexMap shaderRegexes;
	Bunny::TextureOverrideMap textureOverrides;
	Bunny::ResourceMap resources;
	Bunny::FileTexturePoolMap texturePools;
	Bunny::CommandListMap commandLists;
	std::vector<Bunny::MigotoKeyBindingUtils::Binding> keyBindings;
	std::unordered_map<std::wstring, bool> commandListRuntimeEffect;
	std::unordered_map<std::wstring, bool> commandListPreRuntimeEffect;
	std::unordered_map<std::wstring, bool> commandListPostRuntimeEffect;
	std::unordered_map<std::wstring, bool> textureOverridePreRuntimeEffect;
	std::unordered_map<std::wstring, bool> textureOverridePostRuntimeEffect;
	std::unordered_map<std::wstring, uint32_t> textureOverrideSectionIds;
	std::unordered_map<uint32_t, DX12CompiledTextureOverridePlan> compiledTextureOverridePlans;
	std::unordered_map<std::wstring, DX12CompiledShaderOverridePlan> compiledShaderOverridePlans;
	std::unordered_map<std::wstring, DX12CompiledCommandListPlan> compiledCommandListPlans;
	std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> commandExecutionRuntimeSnapshot;
	bool presentRuntimeEffect = false;
	std::vector<DX12IaTextureOverrideCandidate> iaTextureOverrides;
	std::unordered_map<uint32_t, std::vector<size_t>> iaIndexTextureOverrideIndex;
	std::unordered_map<UINT64, std::vector<size_t>> iaVertexTextureOverrideIndex;
	std::unordered_map<uint32_t, std::vector<size_t>> iaAnyVertexTextureOverrideIndex;
	std::unordered_map<UINT64, std::vector<size_t>> iaMergedVertexTextureOverrideIndex;
	std::vector<size_t> iaIndexTextureOverridePrefilterIndex;
	std::unordered_map<uint32_t, std::vector<size_t>> iaIndexTextureOverridePrefilterByIndexCount;
	std::unordered_map<uint32_t, std::vector<size_t>> iaVertexTextureOverridePrefilterIndex;
	std::vector<size_t> iaAnyVertexTextureOverridePrefilterIndex;
	std::unordered_map<uint32_t, std::vector<size_t>> iaMergedVertexTextureOverridePrefilterIndex;
	std::unordered_map<uint32_t, std::vector<size_t>> iaAnyVertexTextureOverridePrefilterByVertexCount;
	std::unordered_map<UINT64, std::vector<size_t>> iaVertexTextureOverridePrefilterByVertexCount;
	std::unordered_map<UINT64, std::vector<size_t>> iaMergedVertexTextureOverridePrefilterByVertexCount;
	std::vector<DX12PreSkinTextureOverrideCandidate> preSkinTextureOverrides;
	std::unordered_map<uint64_t, std::vector<size_t>> preSkinMatchCsTextureOverrideIndex;
	std::unordered_map<std::wstring, std::vector<std::wstring>> explicitMatchCsResourceSections;
	std::vector<std::wstring> vlrResourceCandidates;
	std::unordered_set<uint64_t> preSkinMatchCsHashes;
	bool hasPreSkinVlrWithoutMatchCs = false;
	size_t loadedShaderOverrideCount = 0;
	size_t loadedShaderRegexCount = 0;
	size_t loadedTextureOverrideCount = 0;
	size_t loadedResourceCount = 0;
	size_t loadedCommandListCount = 0;
	bool activeShaderOverrides = false;
	bool activeTextureOverrides = false;
	bool preSkinProbeEnabled = false;
	bool loadedPreSkinTextureOverrideCandidates = false;
	bool loadedShaderTriggeredTextureOverrides = false;
	bool loadedPresentRuntimeEffect = false;
	std::wstring loadedShaderFixesDir;
	std::vector<DX12VertexLimitRaiseConfig> loadedVertexLimitRaiseConfigs;
	UINT64 loadedGeneration = 0;
	
	DX12McpMonitor::ConfigLoad configLoadScope;
	using Vm = MigotoCommandVmUtils;
	static constexpr Vm::RuntimeDiagnostics diagnostics{DX12HuntGetMode, DX12FrameAnalysisState::IsActive,
		DX12VmFrameVariablesUtils::ReadEffectiveDpi, DX12VmFrameVariablesUtils::ReadCursorShowing};
	Vm::runtimeDiagnostics.store(&diagnostics, std::memory_order_release);
	DX12OverlayStatusState::ClearNoticesOncePerFrame();
	const bool wipe = reason == DX12ModLoadReason::WipeUserConfig;
	const bool runConstants = DX12StageGates::Enabled(DX12StageGates::Gate::ModConstants);
	const auto reload = reason == DX12ModLoadReason::Initial || !runConstants ?
		Vm::SettingsReloadSnapshot{} : Vm::BeginSettingsReload(wipe);
	if (wipe && reload.wipePath.empty()) {
		if (statusMessage)
			*statusMessage = L"No active user settings file to wipe.";
		if (hasErrors)
			*hasErrors = true;
		return false;
	}
	// Include errors permit a partial mod configuration, but a missing primary
	// INI can leave only a user settings file in the result. Keep the live state.
	if (!Bunny::MigotoIniLoader::LoadWithIncludes(configPath, &iniLoad, reload.wipePath, DX12HuntGetMode()) ||
		iniLoad.loadedFiles.empty() || iniLoad.loadedFiles.front() != configPath) {
		const auto &error = iniLoad.errors.empty() ? iniLoad.document.Error() : iniLoad.errors.back();
		DX12_LOG("DX12ModRuntime",
			"\"status\":\"config_load_failed\",\"path\":\"%S\",\"error\":\"%S\"",
			configPath ? configPath : L"", error.c_str());
		if (statusMessage)
			*statusMessage = L"DX12 mod config load failed: " + error;
		if (hasWarnings)
			*hasWarnings = true;
		if (hasErrors)
			*hasErrors = true;
		return false;
	}

	// A failed include may contain the missing declarations. Only advance
	// cleanup when the complete include tree was available on this reload.
	const bool confirmUnknowns = reason == DX12ModLoadReason::UserReload &&
		iniLoad.errors.empty() && iniLoad.includesComplete;
	// Preserve DX11 load order when multiple valid options sample random().
	DX12HuntingHotkeys::Bindings huntingKeys;
	for (const auto &section : iniLoad.document.Sections()) {
		using Text = MigotoIniCommandListUtils;
		if (!Text::IsExplicitCommandListSection(section.name) && !Text::StartsWithI(section.name, L"ShaderOverride") &&
			!Text::StartsWithI(section.name, L"TextureOverride") && !(Text::StartsWithI(section.name, L"ShaderRegex") &&
			Bunny::MigotoShaderRegexParserText::IsShaderRegexMainSection(section.name)))
			continue;
		for (const auto &entry : section.entries) {
			const auto key = Bunny::IniDocumentText::ToLower(entry.key);
			if (key != L"analyse_options" && key != L"pre analyse_options" && key != L"post analyse_options")
				continue;
			std::wstring unknown;
			DX12AnalysisOptions::Parse(entry.value, &unknown);
			if (!unknown.empty())
				iniLoad.warnings.push_back(entry.sourcePath + L":" + std::to_wstring(entry.lineNumber) +
					L" unsupported analyse_options token: " + unknown);
		}
	}
	bool showWarnings = true;
	bool unbufferedLog = false;
	bool debugLocks = false;
	bool forceCpuAffinity = false;
	int waitForDebugger = 0;
	int legacyCrashHandler = 0;
	bool crashDumpEnabled = true;
	if (const auto *logging = iniLoad.document.FindSection(L"Logging")) {
		if (const auto *entry = logging->FindGlobalSetting(L"unbuffered")) {
			const auto parsed = Vm::ReadEarlyIniBoolean(entry->value);
			unbufferedLog = parsed.value_or(false);
			if (!parsed)
				iniLoad.warnings.push_back(L"Invalid [Logging] unbuffered: " + entry->value);
		}
		if (const auto *entry = logging->FindGlobalSetting(L"show_warnings")) {
			const auto parsed = Vm::ReadEarlyIniBoolean(entry->value);
			showWarnings = parsed.value_or(true);
			if (!parsed)
				iniLoad.warnings.push_back(L"Invalid [Logging] show_warnings: " + entry->value);
		}
		if (const auto *entry = logging->FindGlobalSetting(L"debug_locks")) {
			const auto parsed = Vm::ReadEarlyIniBoolean(entry->value);
			debugLocks = parsed.value_or(false);
			if (!parsed)
				iniLoad.warnings.push_back(L"Invalid [Logging] debug_locks: " + entry->value);
		}
		if (const auto *entry = logging->FindGlobalSetting(L"force_cpu_affinity")) {
			const auto parsed = Vm::ReadEarlyIniBoolean(entry->value);
			forceCpuAffinity = parsed.value_or(false);
			if (!parsed)
				iniLoad.warnings.push_back(L"Invalid [Logging] force_cpu_affinity: " + entry->value);
		}
		if (const auto *entry = logging->FindGlobalSetting(L"waitfordebugger")) {
			const auto parsed = Vm::ReadEarlyIniInteger(entry->value);
			waitForDebugger = parsed.value_or(0);
			if (!parsed)
				iniLoad.warnings.push_back(L"Invalid [Logging] waitfordebugger: " + entry->value);
		}
		if (const auto *entry = logging->FindGlobalSetting(L"crash")) {
			const auto parsed = Vm::ReadEarlyIniInteger(entry->value);
			legacyCrashHandler = parsed.value_or(0);
			if (!parsed)
				iniLoad.warnings.push_back(L"Invalid [Logging] crash: " + entry->value);
		}
		if (const auto *entry = logging->FindGlobalSetting(L"crash_dump")) {
			const auto parsed = Vm::ReadEarlyIniBoolean(entry->value);
			crashDumpEnabled = parsed.value_or(true);
			if (!parsed)
				iniLoad.warnings.push_back(L"Invalid [Logging] crash_dump: " + entry->value);
		}
	}
	if (forceCpuAffinity)
		SetProcessAffinityMask(GetCurrentProcess(), 1);
	if (waitForDebugger > 0)
		DX12Runtime::HandleWaitForDebugger(waitForDebugger);
	if (legacyCrashHandler != 0) {
		DX12CrashReportSetLogQuiesce(&DX12DiagLog::QuiesceForCrash);
		DX12CrashReportInstallLegacy(legacyCrashHandler);
	} else if (DX12CrashReportLegacyLevel() != 0) {
		DX12CrashReportUninstallLegacy();
		if (crashDumpEnabled && DX12Runtime::Initialized && !DX12Runtime::NativePassthrough)
			DX12CrashReportInstall();
	}
	DX12HotPathState::debugLocks.store(debugLocks, std::memory_order_relaxed);
	DX12LockOrderChecker::SetEnabled(debugLocks);
	huntingKeys.ReadForegroundSettings(iniLoad.document, iniLoad.warnings);
	int autoSaveInterval = 60;
	int fallbackScreenWidth = 0;
	int fallbackScreenHeight = 0;
	bool skipSwapChainWrap = false;
	if (const auto *system = iniLoad.document.FindSection(L"System")) {
		if (const auto *entry = system->FindGlobalSetting(L"settings_auto_save_interval")) {
			const auto parsed = Vm::ReadEarlyIniInteger(entry->value);
			if (parsed)
				autoSaveInterval = *parsed;
			else
				iniLoad.warnings.push_back(L"Invalid [System] settings_auto_save_interval: " + entry->value);
		}
		if (const auto *entry = system->FindGlobalSetting(L"screen_width")) {
			const auto parsed = Vm::ReadEarlyIniInteger(entry->value);
			if (parsed)
				fallbackScreenWidth = (*parsed < 640 || *parsed > 15360) ? 1920 : *parsed;
			else {
				fallbackScreenWidth = 1920;
				iniLoad.warnings.push_back(L"Invalid [System] screen_width: " + entry->value);
			}
		}
		if (const auto *entry = system->FindGlobalSetting(L"screen_height")) {
			const auto parsed = Vm::ReadEarlyIniInteger(entry->value);
			if (parsed)
				fallbackScreenHeight = (*parsed < 480 || *parsed > 8640) ? 1080 : *parsed;
			else {
				fallbackScreenHeight = 1080;
				iniLoad.warnings.push_back(L"Invalid [System] screen_height: " + entry->value);
			}
		}
		if (const auto *entry = system->FindGlobalSetting(L"load_library_redirect")) {
			if (!Vm::ReadEarlyIniInteger(entry->value))
				iniLoad.warnings.push_back(L"Invalid [System] load_library_redirect: " + entry->value);
		}
		if (const auto *entry = system->FindGlobalSetting(L"skip_swapchain_wrap")) {
			const auto parsed = Vm::ReadEarlyIniBoolean(entry->value);
			if (parsed)
				skipSwapChainWrap = *parsed;
			else
				iniLoad.warnings.push_back(L"Invalid [System] skip_swapchain_wrap: " + entry->value);
		}
		if (const auto *entry = system->FindGlobalSetting(L"allow_extra_swapchain_hooks")) {
			if (!Vm::ReadEarlyIniBoolean(entry->value))
				iniLoad.warnings.push_back(L"Invalid [System] allow_extra_swapchain_hooks: " + entry->value);
		}
		if (const auto *entry = system->FindGlobalSetting(L"bypass_foreign_private_devices")) {
			if (!Vm::ReadEarlyIniBoolean(entry->value))
				iniLoad.warnings.push_back(L"Invalid [System] bypass_foreign_private_devices: " + entry->value);
		}
	}
	const auto resourceColorSpace = Bunny::MigotoResourceParser::ReadDefaultColorSpace(iniLoad.document, iniLoad.warnings);
	const auto cleanup = Bunny::DX12ConstantsVmUtils::ReadCleanupPolicy(iniLoad.document);
	huntingKeys.ReadInputSettings(iniLoad.document, iniLoad.warnings, DX12HuntingHotkeys::Instance().NeedsInitialInputSetting());
	DX12ShaderFixIndex shaderFixes;
	std::wstring option;
	if (iniLoad.document.GetGlobalString(L"Rendering", L"cache_shaders", &option))
		shaderFixes.cacheShaders = Vm::ReadEarlyIniBoolean(option).value_or(false);
	const auto shortcuts = ReadExpressionShortcutPolicy(iniLoad.document, configPath);
	if (iniLoad.document.GetGlobalString(L"Rendering", L"assemble_signature_comments", &option))
		shaderFixes.assembleSignatureComments = Vm::ReadEarlyIniBoolean(option).value_or(false);
	shaderFixes.dxbc.showCustomData = ShaderListingOption(iniLoad.document, L"disassemble_undecipherable_custom_data", &iniLoad.warnings);
	shaderFixes.dxbc.patchCbOffsets = ShaderListingOption(iniLoad.document, L"patch_assembly_cb_offsets", &iniLoad.warnings);
	if (iniLoad.document.GetGlobalString(L"Rendering", L"recursive_include", &option)) {
		bool alias = false;
		const auto lower = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(option));
		shaderFixes.includeMode = migoto::ReadIniBooleanAlias(lower, alias) ? int(alias) :
			Vm::ReadEarlyIniInteger(lower).value_or(0);
	}
	const bool exportFixed = ShaderListingOption(iniLoad.document, L"export_fixed", &iniLoad.warnings);
	const bool exportShaders = ShaderListingOption(iniLoad.document, L"export_shaders", &iniLoad.warnings);
	const bool exportBinary = ShaderListingOption(iniLoad.document, L"export_binary", &iniLoad.warnings);
	const bool dumpUsage = ShaderListingOption(iniLoad.document, L"dump_usage", &iniLoad.warnings);
	const int exportHlsl = ReadExportHlslLevel(iniLoad.document, &iniLoad.warnings);
	const DX12ShaderHashType shaderHashType = ReadShaderHashType(iniLoad.document, &iniLoad.warnings);
	const int textureHashVersion = ReadTextureHashVersion(iniLoad.document, &iniLoad.warnings);
	shaderFixes.exportFixed = exportFixed;
	bool allowBufferResize = true;
	if (iniLoad.document.GetGlobalString(L"Rendering", L"allow_buffer_resize", &option)) {
		const auto parsed = Vm::ReadEarlyIniBoolean(option);
		if (parsed)
			allowBufferResize = *parsed;
		else
			iniLoad.warnings.push_back(L"Invalid [Rendering] allow_buffer_resize: " + option);
	}
	bool rasterizerDisableScissor = false;
	if (iniLoad.document.GetGlobalString(L"Rendering", L"rasterizer_disable_scissor", &option)) {
		const auto parsed = Vm::ReadEarlyIniBoolean(option);
		if (parsed)
			rasterizerDisableScissor = *parsed;
		else
			iniLoad.warnings.push_back(L"Invalid [Rendering] rasterizer_disable_scissor: " + option);
	}
	DX12HotPathState::rasterizerDisableScissor.store(rasterizerDisableScissor, std::memory_order_relaxed);
	bool trackImplicitIndexBuffers = false;
	if (iniLoad.document.GetGlobalString(L"Rendering", L"track_implicit_index_buffers", &option)) {
		const auto parsed = Vm::ReadEarlyIniBoolean(option);
		if (parsed)
			trackImplicitIndexBuffers = *parsed;
		else
			iniLoad.warnings.push_back(L"Invalid [Rendering] track_implicit_index_buffers: " + option);
	}
	DX12HotPathState::trackImplicitIndexBuffers.store(trackImplicitIndexBuffers, std::memory_order_relaxed);
	int trackTextureUpdates = 1;
	if (iniLoad.document.GetGlobalString(L"Rendering", L"track_texture_updates", &option)) {
		bool alias = false;
		const auto lower = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(option));
		if (migoto::ReadIniBooleanAlias(lower, alias)) {
			trackTextureUpdates = alias ? 1 : 0;
		} else if (const auto v = Vm::ReadEarlyIniInteger(lower); v && *v >= 0 && *v <= 2) {
			trackTextureUpdates = *v;
		} else {
			iniLoad.warnings.push_back(L"Invalid [Rendering] track_texture_updates: " + option);
		}
	}
	DX12HotPathState::trackTextureUpdates.store(trackTextureUpdates, std::memory_order_relaxed);
	bool trackRegionHashes = false;
	if (iniLoad.document.GetGlobalString(L"Rendering", L"track_region_hashes", &option)) {
		const auto parsed = Vm::ReadEarlyIniBoolean(option);
		if (parsed)
			trackRegionHashes = *parsed;
		else
			iniLoad.warnings.push_back(L"Invalid [Rendering] track_region_hashes: " + option);
	}
	DX12HotPathState::trackRegionHashes.store(trackRegionHashes, std::memory_order_relaxed);
	huntingKeys.ReadHuntingSettings(iniLoad.document, iniLoad.warnings);
	const std::wstring overlayLanguage = huntingKeys.overlayLanguage;
	huntingKeys.ReadDeviceSettings(iniLoad.document, iniLoad.warnings);
	const auto configuredHunting = huntingKeys.configuredMode;
	const bool hasIniErrors = !iniLoad.errors.empty();
	auto presets = Bunny::BindPresetCommands(iniLoad.document, iniLoad.warnings);
	const auto huntingMode = migoto::LoadedHuntingMode(configuredHunting.value_or(DX12HuntGetMode()));
	DX12CustomShaderElementMap customShaderElements;
	int iniParamsRegister = migoto::DefaultIniParamsRegister;
	if (iniLoad.document.GetGlobalString(L"Rendering", L"ini_params", &option)) {
		const auto requested = Vm::ReadEarlyIniInteger(option, huntingMode);
		if (requested)
			iniParamsRegister = migoto::IniParamsBindingRegister(*requested);
		if (!requested || *requested != iniParamsRegister)
			iniLoad.warnings.push_back(L"Invalid [Rendering] ini_params = " + option);
	}
	Bunny::NamedFrameLimits resourceLimits;
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits;
	Vm::PoolBinding poolRegistry;
	Bunny::ResourceFilterMap resourceFilters;
	Vm::FilterBinding filterRegistry;
	const auto poolGeneration = gReloadGeneration + 1;
	Vm::GlobalVariables gameDeclarations;
	bool gameGraphics = false;
	auto parseDeclaredSections = [&](Vm::GlobalVariables &declarations) {
		Bunny::MigotoFilterParser::ParseSections(iniLoad.document, &resourceFilters, iniLoad.warnings, huntingMode, &declarations);
		{
			auto fReg = std::make_shared<Vm::FilterRegistry>();
			fReg->reserve(resourceFilters.size());
			for (const auto &[name, filterPtr] : resourceFilters) {
				std::weak_ptr<Bunny::RuntimeResourceFilter> weakFilter = filterPtr;
				fReg->emplace(name, Vm::FilterDeclaration{
					[weakFilter, generation = poolGeneration](migoto::FilterProperty prop) -> float {
						const auto filter = weakFilter.lock();
						if (!filter)
							return prop == migoto::FilterProperty::Format ? -1.0f : 0.0f;
						DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
						float out = prop == migoto::FilterProperty::Format ? -1.0f : 0.0f;
						if (generation == gReloadGeneration || generation == gReloadGeneration + 1) {
							const auto &root = filter->Resolve();
							switch (prop) {
							case migoto::FilterProperty::Identity:
								out = root.empty ? 0.0f : migoto::EncodePointerIdentity(&root);
								break;
							case migoto::FilterProperty::Format:
								out = root.metadata.formatValid ?
									static_cast<float>(root.metadata.format == UINT32_MAX ? 0u : root.metadata.format) : -1.0f;
								break;
							case migoto::FilterProperty::Confidence:
								out = root.metadata.confidence;
								break;
							}
						}
						ReleaseSRWLockShared(&gModLock);
						return out;
					}
				});
			}
			filterRegistry = std::move(fReg);
		}
		declarations.filterRegistry = filterRegistry;
		resourceLimits = Bunny::MigotoResourceParser::ParseSections(iniLoad.document, resources, resourceColorSpace,
			huntingMode, declarations, iniLoad.warnings, &texturePools);
		// A queued post must distinguish two loads even when both lack file pools.
		{
			auto registry = std::make_shared<Vm::PoolRegistry>();
			registry->reserve(texturePools.size());
			for (const auto &[name, pool] : texturePools) {
				if (pool->persistVariables) {
					for (uint32_t i = 0; i < pool->size; ++i) {
						const std::wstring varKey = L"$" + name + L"[" + std::to_wstring(i) + L"]";
						if (!declarations.values.count(varKey)) {
							declarations.values.emplace(varKey, pool->variableDefault);
							declarations.persistentKeys.insert(varKey);
							declarations.persistentNames.push_back(varKey);
						}
					}
				}
				pool->onResetSlotResource = [poolName = name](size_t slotIndex) {
					const std::wstring slotResName = L"\x1f" + poolName + L"[" + std::to_wstring(slotIndex) + L"]";
					gResourceAliases.Remove(slotResName);
					if (const auto lit = gLoadedResources.find(slotResName); lit != gLoadedResources.end()) {
						ReleaseLoadedResourceObjects(&lit->second);
						gLoadedResources.erase(lit);
					}
				};
				pool->onPersistVariableChanged = [poolName = name, generation = poolGeneration](size_t slotIndex, float value) {
					if (generation == gReloadGeneration) {
						const std::wstring varKey = L"$" + poolName + L"[" + std::to_wstring(slotIndex) + L"]";
						Vm::SyncPersistentPoolVariable(varKey, value);
					}
				};
				// Constants and runtime queries share this generation's actual FIFO/Spatial state.
				// A cached declaration cannot keep retired GPU views alive after F10.
				auto read = [weak = std::weak_ptr(pool), generation = poolGeneration](
					float index, Vm::PoolProperty property) -> std::optional<float> {
					const auto current = weak.lock();
					if (!current)
						return {};
					const auto timing = Vm::frameTiming.load(std::memory_order_acquire);
					const uint32_t frameNo = timing.frameNumber >= 0.0f ? static_cast<uint32_t>(timing.frameNumber) : 0u;
					AcquireSRWLockExclusive(&gModLock);
					// Only the incoming Constants can see the next registry before
					// publication. Loads are serialized by gKeyFrameMutex.
					std::optional<float> result;
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1)
						result = current->ReadProperty(index, property, frameNo, timing.frameTime);
					ReleaseSRWLockExclusive(&gModLock);
					return result;
				};
				auto write = [weak = std::weak_ptr(pool), generation = poolGeneration](
					float index, float value) -> bool {
					const auto current = weak.lock();
					if (!current)
						return false;
					const auto timing = Vm::frameTiming.load(std::memory_order_acquire);
					const uint32_t frameNo = timing.frameNumber >= 0.0f ? static_cast<uint32_t>(timing.frameNumber) : 0u;
					AcquireSRWLockExclusive(&gModLock);
					bool written = false;
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1)
						written = current->WriteVariable(index, value, frameNo, timing.frameTime);
					ReleaseSRWLockExclusive(&gModLock);
					return written;
				};
				auto readSize = [weak = std::weak_ptr(pool), generation = poolGeneration]() -> std::uint32_t {
					const auto current = weak.lock();
					if (!current)
						return 0;
					AcquireSRWLockShared(&gModLock);
					std::uint32_t sz = 0;
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1)
						sz = current->ResolveRoot()->size;
					ReleaseSRWLockShared(&gModLock);
					return sz;
				};
				auto readIdentity = [weak = std::weak_ptr(pool), generation = poolGeneration]() -> float {
					const auto current = weak.lock();
					if (!current)
						return 0.0f;
					AcquireSRWLockShared(&gModLock);
					float id = 0.0f;
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1)
						id = migoto::EncodePointerIdentity(current->ResolveRoot());
					ReleaseSRWLockShared(&gModLock);
					return id;
				};
				auto resolveSlotName = [weak = std::weak_ptr(pool), generation = poolGeneration](
					float index) -> std::optional<std::wstring> {
					const auto current = weak.lock();
					if (!current)
						return {};
					const auto timing = Vm::frameTiming.load(std::memory_order_acquire);
					const uint32_t frameNo = timing.frameNumber >= 0.0f ? static_cast<uint32_t>(timing.frameNumber) : 0u;
					AcquireSRWLockExclusive(&gModLock);
					std::optional<std::wstring> slotName;
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1)
						slotName = ResolvePoolQueryNameLocked(*current, index, frameNo, timing.frameTime, generation == gReloadGeneration);
					ReleaseSRWLockExclusive(&gModLock);
					return slotName;
				};
				auto readTextureProperty = [weak = std::weak_ptr(pool), generation = poolGeneration](
					float index, migoto::ResourceProperty property) -> std::optional<float> {
					const auto current = weak.lock();
					if (!current)
						return {};
					const auto timing = Vm::frameTiming.load(std::memory_order_acquire);
					const uint32_t frameNo = timing.frameNumber >= 0.0f ? static_cast<uint32_t>(timing.frameNumber) : 0u;
					std::shared_ptr<const DX12TextureView> view;
					DX12NamedResourcePropertyConfig declaredCfg{};
					bool validSlot = false;
					AcquireSRWLockExclusive(&gModLock);
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1) {
						auto *root = current->ResolveRoot();
						const auto &c = root->resource;
						declaredCfg = {root->name, c.textureWidth, c.textureHeight,
							c.hasArraySize ? c.arraySize : UINT32_MAX, c.textureMipLevels,
							c.hasStride ? c.stride : UINT32_MAX, ParseDx12ResourceFormat(c.format),
							c.matchFormat, c.bindFlagsMask};
						const auto slot = root->SelectSlot(index, false, false, frameNo, timing.frameTime);
						if (slot) {
							validSlot = true;
							uint32_t fmt = UINT32_MAX;
							if (const auto *entry = root->ReadSlot(slot, fmt))
								view = *entry;
						} else if (root->UsesMissingTemplate(index, false, timing.frameTime)) {
							validSlot = true;
						}
					}
					ReleaseSRWLockExclusive(&gModLock);
					if (!validSlot) {
						if (property == migoto::ResourceProperty::Identity || property == migoto::ResourceProperty::BindFlags)
							return 0.0f;
						if (property == migoto::ResourceProperty::SourceStride)
							return ResourcePropertyResult::UNKNOWN;
						return ResourcePropertyResult::RESOURCE_NOT_FOUND;
					}
					if (property == migoto::ResourceProperty::SourceStride)
						return (!view || !view->resource) ? ResourcePropertyResult::UNKNOWN : 0.0f;
					const uint32_t declared = declaredCfg.DeclaredProperty(property);
					if (declared != UINT32_MAX) {
						if (property == migoto::ResourceProperty::Format || property == migoto::ResourceProperty::BindFlags)
							return static_cast<float>(declared);
						return static_cast<float>(static_cast<int32_t>(declared));
					}
					if (!view || !view->resource)
						return (property == migoto::ResourceProperty::Identity || property == migoto::ResourceProperty::BindFlags) ?
							0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
					return DX12ViewProperty(view->resource.Get(), view->desc.Format, property);
				};
				auto writeAll = [weak = std::weak_ptr(pool), generation = poolGeneration](float value) -> bool {
					const auto current = weak.lock();
					if (!current)
						return false;
					const auto timing = Vm::frameTiming.load(std::memory_order_acquire);
					const uint32_t frameNo = timing.frameNumber >= 0.0f ? static_cast<uint32_t>(timing.frameNumber) : 0u;
					AcquireSRWLockExclusive(&gModLock);
					bool written = false;
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1)
						written = current->WriteAllVariables(value, frameNo, timing.frameTime);
					ReleaseSRWLockExclusive(&gModLock);
					return written;
				};
				auto clearVars = [weak = std::weak_ptr(pool), generation = poolGeneration](std::optional<float> index) -> bool {
					const auto current = weak.lock();
					if (!current)
						return false;
					const auto timing = Vm::frameTiming.load(std::memory_order_acquire);
					const uint32_t frameNo = timing.frameNumber >= 0.0f ? static_cast<uint32_t>(timing.frameNumber) : 0u;
					AcquireSRWLockExclusive(&gModLock);
					bool cleared = false;
					if (generation == gReloadGeneration || generation == gReloadGeneration + 1)
						cleared = current->ClearVariables(index, frameNo, timing.frameTime);
					ReleaseSRWLockExclusive(&gModLock);
					return cleared;
				};
				registry->emplace(name, Vm::PoolDeclaration{
					pool->size, pool->staticDestinations != nullptr,
					std::move(read), std::move(write), std::move(readSize),
					std::move(readIdentity), std::move(resolveSlotName), std::move(readTextureProperty),
					std::move(writeAll), std::move(clearVars)});
			}
			poolRegistry = std::move(registry);
		}
		declarations.poolRegistry = poolRegistry;
		declarations.poolGeneration = poolGeneration;
		keyBindings = Bunny::MigotoKeyBindingUtils::ReadIniParamOverrides(iniLoad.document, &iniLoad.warnings, huntingMode, &declarations);
		Bunny::ReadPresetSettings(presets, iniLoad.document, iniLoad.warnings, huntingMode, declarations);
		const Bunny::IniNumericParseContext context{huntingMode, &declarations, &iniLoad.warnings, allowBufferResize};
		// DX11 reads CustomShader settings before Constants commands or saved assignments run.
		Bunny::MigotoCommandListParser::ParseSections(iniLoad.document, &commandLists, huntingMode, &iniLoad.warnings,
			&declarations, [&](const Bunny::CommandListConfig &config) {
				Bunny::DX12CustomShaderElementParser::AddToRegistry(config, customShaderElements, iniParamsRegister, context);
			});
		Bunny::MigotoShaderOverrideParser::ParseSections(iniLoad.document, &shaderOverrides, &iniLoad.warnings, context);
		Bunny::MigotoShaderRegexParser::ParseSections(iniLoad.document, &shaderRegexes, iniLoad.warnings, context);
		WarnIncompleteShaderRegexGroups(iniLoad.document, shaderRegexes, iniLoad.warnings);
		Bunny::MigotoTextureOverrideParser::ParseSections(iniLoad.document, &textureOverrides, &iniLoad.warnings, context);
		std::vector<Bunny::CommandListConfig> clearCommandSections;
		static const wchar_t *const kClearSectionTitles[4] = {
			L"ClearRenderTargetView",
			L"ClearDepthStencilView",
			L"ClearUnorderedAccessViewUint",
			L"ClearUnorderedAccessViewFloat",
		};
		for (const wchar_t *clearName : kClearSectionTitles) {
			const Bunny::IniSection *sec = iniLoad.document.FindSection(clearName);
			if (!sec)
				continue;
			Bunny::CommandListConfig cfg;
			cfg.section = sec->name;
			cfg.originalSection = sec->originalName.empty() ? sec->name : sec->originalName;
			cfg.iniNamespace = sec->iniNamespace;
			for (const Bunny::IniEntry &entry : sec->entries) {
				Bunny::CommandListAction act;
				if (Bunny::MigotoCommandListParser::ParseSectionAction(entry, act, sec->name, &iniLoad.document))
					cfg.actions.push_back(std::move(act));
			}
			AuditActionListBindHazards(cfg.originalSection, cfg.actions, iniLoad.warnings);
			clearCommandSections.push_back(std::move(cfg));
		}
		for (const auto &[name, cl] : commandLists)
			AuditActionListBindHazards(cl.originalSection.empty() ? name : cl.originalSection, cl.actions, iniLoad.warnings);
		for (const auto &[h, so] : shaderOverrides)
			AuditActionListBindHazards(so.section, so.actions, iniLoad.warnings);
		for (const auto &[name, sr] : shaderRegexes)
			AuditActionListBindHazards(sr.section.empty() ? name : sr.section, sr.actions, iniLoad.warnings);
		for (const auto &[h, list] : textureOverrides) {
			for (const auto &to : list)
				AuditActionListBindHazards(to.originalSection.empty() ? to.section : to.originalSection, to.actions, iniLoad.warnings);
		}
		for (const auto &[resKey, resCfg] : resources) {
			(void)resKey;
			if (!resCfg.filename.empty() && !resCfg.data.empty()) {
				const std::wstring msg = L"Cannot specify both filename and data in [" +
					(resCfg.originalSection.empty() ? resCfg.section : resCfg.originalSection) + L"]";
				iniLoad.warnings.push_back(msg);
				DX12_LOG("DX12ResourceDataWarning",
					"\"section\":\"%S\",\"kind\":\"filename_and_data_conflict\"",
					resCfg.section.c_str());
			}
		}
		PropagateResourceBindFlags(resources, texturePools, commandLists, shaderOverrides, shaderRegexes, textureOverrides, clearCommandSections, iniLoad.warnings);
		for (const auto &[name, pool] : texturePools) {
			if (!pool || pool->lazyInitialization)
				continue;
			for (uint32_t i = 0; i < pool->size; ++i) {
				const std::wstring slotResName = L"\x1f" + name + L"[" + std::to_wstring(i) + L"]";
				Bunny::ResourceConfig slotCfg = pool->resource;
				slotCfg.section = slotResName;
				slotCfg.name = slotResName;
				slotCfg.originalSection = slotResName;
				resources[slotResName] = std::move(slotCfg);
			}
		}
		gameGraphics = !shaderOverrides.empty() ||
			std::ranges::any_of(shaderRegexes, [](const auto &entry) { return MatchesGraphicsShader(entry.second); });
		// Only declarations can grant write access. Constants replay and later
		// command lists can also populate the live VM with undeclared names.
		if (gameGraphics || !shaderRegexes.empty() || !keyBindings.empty()) {
			gameDeclarations.values = declarations.values;
			gameDeclarations.locked = declarations.locked;
			gameDeclarations.poolRegistry = declarations.poolRegistry;
			gameDeclarations.filterRegistry = declarations.filterRegistry;
		}
		frameLimits = Bunny::CollectCommandFrameLimits(commandLists, std::move(resourceLimits));
		// Seed live window/resolution/cursor frame variables into [Constants]
		// when a swap chain is already active (e.g. F10 reload) without setting
		// referencedFrameVariableMask unless [Constants] actually reads them.
		{
			Microsoft::WRL::ComPtr<IDXGISwapChain> activeSwap;
			if (DX12RuntimeState::AcquireActiveSwapChain(&activeSwap) && activeSwap) {
				DX12VmFrameVariablesUtils::FrameSnapshot snap{};
				if (DX12VmFrameVariablesUtils::CollectFrameSnapshot(activeSwap.Get(), &snap, true)) {
					declarations.values[L"window_width"] = snap.windowWidth;
					declarations.values[L"window_height"] = snap.windowHeight;
					declarations.values[L"res_width"] = snap.resWidth;
					declarations.values[L"res_height"] = snap.resHeight;
					declarations.values[L"cursor_screen_x"] = snap.cursorScreenX;
					declarations.values[L"cursor_screen_y"] = snap.cursorScreenY;
					declarations.values[L"cursor_window_x"] = snap.cursorWindowX;
					declarations.values[L"cursor_window_y"] = snap.cursorWindowY;
					declarations.values[L"cursor_x"] = snap.cursorX;
					declarations.values[L"cursor_y"] = snap.cursorY;
					declarations.values[L"cursor_showing"] = snap.cursorShowing;
					declarations.values[L"cursor_visible"] = snap.cursorShowing;
					declarations.values[L"cursor_hotspot_x"] = snap.cursorHotspotX;
					declarations.values[L"cursor_hotspot_y"] = snap.cursorHotspotY;
					declarations.values[L"sli"] = 0.0;
					declarations.values[L"stereo_active"] = 0.0;
					declarations.values[L"stereo_available"] = 0.0;
				}
			}
		}
	};
	const auto proxyGraph = Bunny::CollectCommandListProxyGraph(iniLoad.document);
	Bunny::DX12CommandListProxyStore stagedProxies;
	std::vector<Bunny::PreparedResourceReference> stagedAliases;
	Vm::SettingsLoadResult settings{};
	if (runConstants) {
		const auto recordAlias = [&](const Bunny::PreparedResourceReference &ref) {
			stagedAliases.push_back(ref);
		};
		DX12UserConfigSave::EnsureSsmtBackend();
		settings = Bunny::DX12ConstantsVmUtils::Initialize(iniLoad.document, iniLoad.userConfigPath,
			confirmUnknowns ? &iniLoad.document : nullptr, reload, shortcuts,
			confirmUnknowns ? cleanup : Vm::UnknownSettingsPolicy::Observe, huntingMode, parseDeclaredSections, &resources,
			&stagedProxies, &texturePools, &resourceFilters, recordAlias, &frameLimits);
	} else {
		Vm::GlobalVariables empty;
		parseDeclaredSections(empty);
	}
	const bool nativePaletteTracking = std::any_of(textureOverrides.begin(), textureOverrides.end(), [](const auto &bucket) {
		return std::any_of(bucket.second.begin(), bucket.second.end(), [](const auto &config) {
			return (config.nativePaletteDrawCapture || !config.nativePreSkinCommandList.empty() ||
					!config.nativePreSkinOutputResource.empty()) &&
				IsComputePreSkinTextureOverride(config);
		});
	});
	const bool gpuPaletteHistory = std::any_of(textureOverrides.begin(), textureOverrides.end(), [](const auto &bucket) {
		return std::any_of(bucket.second.begin(), bucket.second.end(), [](const auto &config) {
			return config.nativePaletteGpuHistory && config.nativePaletteDrawCapture &&
				config.nativePaletteRecording.empty() && config.nativePreviousPaletteRecording.empty() &&
				IsComputePreSkinTextureOverride(config);
		});
	});
	if (settings.status != Vm::SettingsPublishStatus::Applied) {
		if (statusMessage) {
			if (settings.status == Vm::SettingsPublishStatus::WipeFailed)
				*statusMessage = L"Unable to wipe " + reload.wipePath + L" (Windows error " +
					std::to_wstring(settings.fileError) + L").";
			else if (settings.status == Vm::SettingsPublishStatus::ChangedDuringLoad)
				*statusMessage = L"User settings changed while loading. Reload again to use the latest settings.";
			else
				*statusMessage = L"Unable to update user settings. Reload again to retry.";
		}
		if (hasErrors)
			*hasErrors = true;
		return false;
	}
	Vm::SetGlobal(L"$\\dx12perf\\variant", DX12RecordingVariants::ModVisibleMask());
	std::wstring settingsNotice;
	if (settings.removed)
		settingsNotice = L"Cleared " + std::to_wstring(settings.removed) + L" unknown user settings.";
	else if (settings.unknown) {
		settingsNotice = L"Kept " + std::to_wstring(settings.unknown) + L" unknown user settings.";
		if (settings.cleanupArmed)
			settingsNotice += L" Another reload clears them if unchanged. Set clear_unknown_settings=0 to keep them.";
	}
	if (!settingsNotice.empty()) {
		DX12_LOG("DX12UserConfig", "path=%S message=%S", iniLoad.userConfigPath.c_str(), settingsNotice.c_str());
	}
	bool configuredDirectory;
	shaderFixes.directory = ShaderFixesDirectory(iniLoad.document, configPath, configuredDirectory);
	if (configuredDirectory && !shaderFixes.directory.empty()) {
		std::error_code error;
		std::filesystem::create_directories(shaderFixes.directory, error);
		if (error)
			iniLoad.warnings.push_back(L"Cannot create shader override directory " + shaderFixes.directory.wstring() +
				L" (Windows error " + std::to_wstring(error.value()) + L")");
	}
	bool configuredCacheDirectory = false;
	const bool needsCacheDir = exportHlsl >= 1 || exportShaders || exportBinary || exportFixed;
	shaderFixes.cacheDirectory = ShaderCacheDirectory(iniLoad.document, configPath, needsCacheDir, configuredCacheDirectory);
	DX12ShaderExportConfig exportConfig;
	exportConfig.cacheDirectory = shaderFixes.cacheDirectory.wstring();
	exportConfig.exportHlsl = exportHlsl;
	exportConfig.iniParamsRegister = iniParamsRegister;
	gConfiguredIniParamsRegister.store(iniParamsRegister, std::memory_order_release);
	exportConfig.exportShaders = exportShaders;
	exportConfig.exportBinary = exportBinary;
	exportConfig.exportFixed = exportFixed;
	exportConfig.dumpUsage = dumpUsage;
	exportConfig.patchCbOffsets = shaderFixes.dxbc.patchCbOffsets;
	exportConfig.disassembleUndecipherableCustomData = shaderFixes.dxbc.showCustomData;
	exportConfig.includeMode = shaderFixes.includeMode;
	exportConfig.autoFix = ReadDecompilerAutoFixSettings(iniLoad.document, &iniLoad.warnings);
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto previousDirectory = gShaderFixIndex.directory;
	ReleaseSRWLockShared(&gModLock);
	std::error_code identityError;
	const bool sameFixDirectory = previousDirectory == shaderFixes.directory ||
		(!previousDirectory.empty() && !shaderFixes.directory.empty() &&
			std::filesystem::equivalent(previousDirectory, shaderFixes.directory, identityError));
	auto regexCache = DX12ShaderRegexCache::FromIni(iniLoad.document, shaderFixes.cacheShaders,
		shaderFixes.assembleSignatureComments, shaderFixes.dxbc, exportFixed);
	shaderFixes.Scan();
	if (shaderFixes.scanError)
		DX12_LOG("DX12ShaderFixes", "scan_error=%d directory=%S", shaderFixes.scanError.value(), shaderFixes.directory.c_str());
	for (const auto &conflict : shaderFixes.conflictWarnings) {
		DX12_LOG_TEXT("%S\n", conflict.c_str());
		iniLoad.warnings.push_back(conflict);
	}
	Bunny::MigotoKeyBindingUtils::ReadInputBindings(iniLoad.document, keyBindings, &iniLoad.warnings,
		runConstants ? &gameDeclarations : nullptr);
	auto keyCommandLists = BuildKeyCommandLists(iniLoad.document, keyBindings, presets);
	for (const auto &binding : keyBindings) {
		for (const auto &trigger : binding.triggers)
			huntingKeys.IncludeDevices(trigger.combination);
	}
	if (!presets.empty() || gameGraphics)
		BindGraphicsShaderBodies(iniLoad.document, customShaderElements, gameGraphics, gameDeclarations, proxyGraph);
	auto dynamicShaderDraws = BuildPhasedShaderDraws(iniLoad.document, shaderOverrides, shaderRegexes,
		customShaderElements, gameDeclarations, proxyGraph, huntingMode);
	// Reflection and PSO creation share owned bytecode for this configuration.
	Bunny::DX12CustomShaderCompile::SetIncludeMode(shaderFixes.includeMode);
	Bunny::DX12CustomShaderCompile::ClearCache();
	bool presentHasElementPresets = false, presentReadsGameIa = false;
	auto presentProgram = BuildDx12PresentProgram(iniLoad.document, customShaderElements, frameLimits,
		iniParamsRegister, presentHasElementPresets, presentReadsGameIa);
#if DX12_TIMING_BUILD
	// TIMING-build trace: dump every registered hotkey binding so the log
	// proves whether a binding was parsed and armed (key, modifiers, type,
	// condition). Compiled out of regular Release builds.
	for (const Bunny::MigotoKeyBindingUtils::Binding &binding : keyBindings) {
		for (const auto &trigger : binding.triggers) {
			DX12_LOG("DX12KeyDiag",
				"event=registered section=%S original=%S key=%S controllerPorts=%u type=%d conditionText=%S reverse=%d vars=%zu",
				binding.section.c_str(), binding.originalSection.c_str(), trigger.text.c_str(),
				trigger.combination.Ports(), static_cast<int>(binding.type), binding.condition.c_str(),
				trigger.reverse ? 1 : 0, binding.variables.size());
		}
	}
#endif
#if DX12_TIMING_BUILD
	// TIMING-build trace: dump every registered custom shader element with
	// its stage files and state overrides, so the log proves the element was
	// discovered and how its pipeline will be assembled.
	for (const auto &item : customShaderElements) {
		const Bunny::DX12CustomShaderElementSpec &spec = item.second;
		DX12_LOG("DX12CustomShaderDiag",
			"event=element_registered section=%S vs=%S ps=%S blend=%d cull=%d topology=%d bb=%d draw=%d ctrl=%d states=%zu",
			spec.section.c_str(),
			spec.hasStage[0] ? spec.stageFiles[0].c_str() : L"",
			spec.hasStage[4] ? spec.stageFiles[4].c_str() : L"",
			spec.hasBlend ? 1 : 0,
			spec.hasCull ? static_cast<int>(spec.cull) : -1,
			spec.hasTopology ? static_cast<int>(spec.topology) : -1,
			spec.hasBackbufferTarget ? 1 : 0,
			(spec.hasDrawCommand || spec.replaysCaller) ? 1 : 0,
			spec.hasControlFlow ? 1 : 0,
			spec.stateLines.size());
	}
#endif
	std::vector<DX12VertexLimitRaiseConfig> vertexLimitRaiseConfigs =
		allowBufferResize ? CollectVertexLimitRaiseConfigs(textureOverrides) : std::vector<DX12VertexLimitRaiseConfig>{};
	auto creationTable = std::make_shared<DX12CreationTextureOverrideTable>();
	creationTable->allowBufferResize = allowBufferResize;
	bool anyDenyCpuRead = false;
	bool anyExpandRegionCopy = false;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			anyDenyCpuRead |= config.denyCpuRead;
			anyExpandRegionCopy |= config.expandRegionCopy;
			const bool hasDesc = config.HasCreationDescOverride();
			const bool hasBehavior = config.HasCreationBehaviorOverride();
			if (!hasDesc && !hasBehavior)
				continue;
			if (!config.dimensions && !config.hash)
				continue;
			auto rule = std::make_shared<DX12CreationTextureOverrideRule>();
			rule->config = std::make_shared<const Bunny::TextureOverrideConfig>(config);
			rule->hasDescOverride = hasDesc;
			rule->hasBehaviorOverride = hasBehavior;
			creationTable->hasDescOverrides |= hasDesc;
			creationTable->hasDenyCpuRead |= config.denyCpuRead;
			creationTable->hasExpandRegionCopy |= config.expandRegionCopy;
			if (config.dimensions)
				creationTable->rules.push_back(std::move(rule));
			else
				creationTable->exactHashRules[config.hash].push_back(std::move(rule));
		}
	}
	const auto sortCreationRules = [](std::vector<std::shared_ptr<DX12CreationTextureOverrideRule>> &list) {
		std::sort(list.begin(), list.end(),
			[](const auto &lhs, const auto &rhs) {
				if (lhs->config->matchPriority != rhs->config->matchPriority)
					return lhs->config->matchPriority < rhs->config->matchPriority;
				return lhs->config->section < rhs->config->section;
			});
	};
	sortCreationRules(creationTable->rules);
	for (auto &[exactHash, list] : creationTable->exactHashRules)
		sortCreationRules(list);
	bool hasPreSkinTextureOverrideCandidates =
		HasPreSkinTextureOverrideCandidates(
			textureOverrides, &preSkinMatchCsHashes,
			&hasPreSkinVlrWithoutMatchCs,
			nullptr);
	bool hasShaderTriggeredTextureOverrides =
		!textureOverrides.empty() &&
		(ShaderOverridesHaveTextureOverrideTrigger(shaderOverrides, commandLists, &proxyGraph) ||
		 ShaderRegexesHaveTextureOverrideTrigger(shaderRegexes, commandLists, &proxyGraph));
	bool hasDrawSrvTextureReplacementOverrides =
		TextureOverridesHaveDrawSrvReplacement(textureOverrides, commandLists);
	bool computeRegexCommands = false;
	bool dispatchResourceBindings = false;
	std::vector<std::wstring> extraDispatchRoots;
	for (const auto &bucket : textureOverrides) {
		for (const auto &config : bucket.second) {
			if (!config.nativePreSkinCommandList.empty())
				extraDispatchRoots.push_back(config.nativePreSkinCommandList);
		}
	}
	auto dispatchPrograms = DX12CompileDispatchPrograms(iniLoad.document, shaderOverrides, shaderRegexes,
		customShaderElements, frameLimits, computeRegexCommands, dispatchResourceBindings, gameDeclarations, extraDispatchRoots);
	auto clearEventPrograms = DX12CompileClearEventPrograms(iniLoad.document, customShaderElements, frameLimits);
	bool hasExecutableShaderRegexes = computeRegexCommands ||
		ShaderRegexesHaveExecutableGroup(shaderRegexes, !textureOverrides.empty());
	bool hasShaderIaTextureOverrideTriggers =
		!textureOverrides.empty() &&
		(ShaderOverridesHaveIaTextureOverrideTrigger(shaderOverrides, commandLists, &proxyGraph) ||
		 ShaderRegexesHaveIaTextureOverrideTrigger(shaderRegexes, commandLists, &proxyGraph));


	bool hasShaderDescriptorTextureOverrideTriggers =
		hasShaderTriggeredTextureOverrides &&
		(ShaderOverridesHaveDescriptorTextureOverrideTrigger(shaderOverrides, commandLists, &proxyGraph) ||
		 ShaderRegexesHaveDescriptorTextureOverrideTrigger(shaderRegexes, commandLists, &proxyGraph));
	const bool hasCustomCompute = std::any_of(customShaderElements.begin(), customShaderElements.end(),
		[](const auto &entry) {
			return entry.second.IsComputeOnly(true) ||
				(entry.second.hasStage[5] && _wcsicmp(entry.second.stageFiles[5].c_str(), L"null") != 0);
		});
	bool capturesSlot = false, copiesSlot = false, copiesName = false, storeCbv = false;
	for (const auto &section : iniLoad.document.Sections()) {
		for (const auto &entry : section.entries) {
			if (!storeCbv && entry.hasEquals && (!_wcsicmp(entry.key.c_str(), L"store") ||
				!_wcsicmp(entry.key.c_str(), L"pre store") || !_wcsicmp(entry.key.c_str(), L"post store"))) {
				Bunny::CommandListAction action;
				storeCbv = Bunny::MigotoCommandListParser::ParseActionFromEntry(L"store", entry.value, &action) &&
					action.target.kind == Bunny::CommandListTargetKind::ConstantBuffer;
			}
			if (!entry.hasEquals)
				continue;
			std::wstring assignmentKey = Bunny::IniDocumentText::Trim(entry.key);
			if (Bunny::MigotoCommandListParserText::StartsWithI(assignmentKey, L"post "))
				assignmentKey = Bunny::IniDocumentText::Trim(assignmentKey.substr(5));
			else if (Bunny::MigotoCommandListParserText::StartsWithI(assignmentKey, L"pre "))
				assignmentKey = Bunny::IniDocumentText::Trim(assignmentKey.substr(4));
			const bool poolOrResourceKey = Bunny::MigotoCommandListParserText::IsResourceAssignmentKey(assignmentKey) ||
				Bunny::MigotoCommandListParserText::StartsWithI(assignmentKey, L"Pool");
			if (!poolOrResourceKey) {
				Bunny::CommandListTarget lhsTarget;
				if (Bunny::MigotoCommandListParser::ParseTarget(assignmentKey, &lhsTarget, false, true)) {
					if (const auto source = DX12GraphicsTextureSource::Parse(entry.value)) {
						capturesSlot |= source->resource.empty();
						copiesSlot |= source->resource.empty() && source->operation != DX12GraphicsTextureSource::Operation::Reference;
					} else if (lhsTarget.stage == Bunny::CommandListShaderStage::Compute &&
						lhsTarget.kind == Bunny::CommandListTargetKind::ShaderResource) {
						Bunny::ResourceCopyOptionFlags copyFlags = Bunny::ResourceCopyOptionFlags::None;
						const std::wstring strippedRhs = Bunny::MigotoCommandListParserText::StripCopyOptions(entry.value, copyFlags);
						Bunny::CommandListTarget rhsTarget;
						if (Bunny::MigotoCommandListParser::ParseTarget(strippedRhs, &rhsTarget, true, true)) {
							capturesSlot = true;
							if (Bunny::HasCopyOption(copyFlags, Bunny::ResourceCopyOptionFlags::Copy) ||
								Bunny::HasCopyOption(copyFlags, Bunny::ResourceCopyOptionFlags::CopyDesc))
								copiesSlot = true;
						}
					}
				}
				continue;
			}
			if (const auto source = DX12GraphicsTextureSource::Parse(entry.value)) {
				capturesSlot |= source->resource.empty();
				const bool transfer = source->operation != DX12GraphicsTextureSource::Operation::Reference;
				copiesSlot |= source->resource.empty() && transfer;
				copiesName |= !source->resource.empty() && transfer;
			}
		}
	}
	const bool usesCapturedTextures = copiesSlot || (capturesSlot && (hasCustomCompute || dispatchResourceBindings || copiesName));
	BuildDx12RuntimeEffectIndexes(
		textureOverrides, commandLists,
		&commandListRuntimeEffect,
		&textureOverridePreRuntimeEffect,
		&textureOverridePostRuntimeEffect,
		&proxyGraph);
	BuildDx12CommandListPhaseRuntimeEffectIndexes(
		commandLists, customShaderElements,
		textureOverridePreRuntimeEffect,
		textureOverridePostRuntimeEffect,
		&commandListPreRuntimeEffect,
		&commandListPostRuntimeEffect,
		&proxyGraph);
	{
		std::set<std::wstring> visiting;
		presentRuntimeEffect =
			CommandListHasRuntimeEffect(
				L"Present", commandLists, &commandListRuntimeEffect, &visiting);
	}
	{
		// Metadata-only IA hashes (DX12HashIaBufferContentView) collide across any
		// two R16_UINT index buffers of equal byte width (e.g. a character accessory
		// and a world pillar or another character's pendant). Auto-link every
		// graphics IA TextureOverride inside a namespaced mod to its producing
		// native PreSkin output (per-draw vb0 identity) or to its namespace's
		// PreSkin activity (for Face/EyeBrows/PureSkip sections without a PreSkin).
		std::unordered_map<std::wstring, int32_t> nsToIndex;
		std::unordered_map<std::wstring, std::unordered_map<std::wstring, std::unordered_set<uint64_t>>> nsPrefixToTags;
		auto normalizeResourceLower = [](const std::wstring &raw) -> std::wstring {
			if (raw.empty())
				return {};
			return Bunny::IniDocumentText::ToLower(DX12ComputeResourceRef::Capture(raw).name);
		};
		auto replacesVb0 = [](const Bunny::TextureOverrideConfig &config) -> bool {
			if (config.vertexBufferResources.find(0) != config.vertexBufferResources.end())
				return true;
			for (const auto &action : config.actions) {
				if (action.target.kind == Bunny::CommandListTargetKind::VertexBuffer && action.target.slot == 0)
					return true;
			}
			return false;
		};
		for (auto &bucket : textureOverrides) {
			for (auto &config : bucket.second) {
				if (config.nativePreSkinOutputResource.empty())
					continue;
				const std::wstring outLower = normalizeResourceLower(config.nativePreSkinOutputResource);
				const uint64_t tag = DX12HashPreSkinResourceTag(outLower);
				config.preSkinOutputProducerTag = tag;
				if (config.iniNamespace.empty())
					continue;
				const std::wstring nsLower = Bunny::IniDocumentText::ToLower(config.iniNamespace);
				auto itNs = nsToIndex.find(nsLower);
				int32_t nsIdx = -1;
				if (itNs != nsToIndex.end()) {
					nsIdx = itNs->second;
				} else if (nsToIndex.size() < kMaxPreSkinNamespaces) {
					nsIdx = static_cast<int32_t>(nsToIndex.size());
					nsToIndex.emplace(nsLower, nsIdx);
				}
				config.preSkinNamespaceIndex = nsIdx;
				static constexpr std::wstring_view kSkinnedSuffix = L"_skinnedout";
				if (outLower.size() > kSkinnedSuffix.size() &&
					outLower.compare(outLower.size() - kSkinnedSuffix.size(), kSkinnedSuffix.size(), kSkinnedSuffix) == 0) {
					const std::wstring prefix = outLower.substr(0, outLower.size() - kSkinnedSuffix.size()) + L"_";
					nsPrefixToTags[nsLower][prefix].insert(tag);
				}
			}
		}
		std::unordered_map<const Bunny::TextureOverrideConfig *, uint64_t> sectionDirectTag;
		std::unordered_map<std::wstring, std::unordered_map<uint32_t, std::unordered_set<uint64_t>>> nsHashToTags;
		auto collectMatchedTags = [&](const std::wstring &nsLower, const Bunny::TextureOverrideConfig &config,
			std::unordered_set<uint64_t> *matchedTags) {
			auto prefIt = nsPrefixToTags.find(nsLower);
			if (prefIt == nsPrefixToTags.end())
				return;
			auto testRes = [&](const std::wstring &resName) {
				const std::wstring resLower = normalizeResourceLower(resName);
				if (resLower.empty())
					return;
				for (const auto &[prefix, tags] : prefIt->second) {
					if (resLower.size() > prefix.size() &&
						resLower.compare(0, prefix.size(), prefix) == 0) {
						matchedTags->insert(tags.begin(), tags.end());
					}
				}
			};
			testRes(config.indexBufferResource);
			for (const auto &[slot, resName] : config.vertexBufferResources) {
				if (slot != 0)
					testRes(resName);
			}
			int ifDepth = 0;
			for (const auto &action : config.actions) {
				if (action.kind == Bunny::CommandListActionKind::ControlFlow) {
					if (action.key.starts_with(L"if ") || action.key.starts_with(L"if\t") || action.key.starts_with(L"if("))
						++ifDepth;
					else if (action.key == L"endif" && ifDepth > 0)
						--ifDepth;
					continue;
				}
				if (ifDepth == 0 && !action.resource.empty() &&
					(action.target.kind == Bunny::CommandListTargetKind::IndexBuffer ||
						(action.target.kind == Bunny::CommandListTargetKind::VertexBuffer && action.target.slot != 0))) {
					testRes(action.resource);
				}
			}
		};
		for (const auto &bucket : textureOverrides) {
			for (const auto &config : bucket.second) {
				if (config.hasCsHash || config.hash == 0 || config.iniNamespace.empty())
					continue;
				if (replacesVb0(config))
					continue;
				const std::wstring nsLower = Bunny::IniDocumentText::ToLower(config.iniNamespace);
				if (nsToIndex.find(nsLower) == nsToIndex.end())
					continue;
				std::unordered_set<uint64_t> matchedTags;
				collectMatchedTags(nsLower, config, &matchedTags);
				if (matchedTags.size() == 1) {
					const uint64_t tag = *matchedTags.begin();
					sectionDirectTag[&config] = tag;
					nsHashToTags[nsLower][config.hash].insert(tag);
				}
			}
		}
		for (auto &bucket : textureOverrides) {
			for (auto &config : bucket.second) {
				if (config.hasCsHash)
					continue;
				if (config.hasMatchPreSkinOutput && !config.matchPreSkinOutputResource.empty()) {
					config.matchPreSkinOutputTag = DX12HashPreSkinResourceTag(
						normalizeResourceLower(config.matchPreSkinOutputResource));
					continue;
				}
				if (config.hash == 0 || config.iniNamespace.empty())
					continue;
				if (replacesVb0(config))
					continue;
				const std::wstring nsLower = Bunny::IniDocumentText::ToLower(config.iniNamespace);
				auto nsIt = nsToIndex.find(nsLower);
				if (nsIt == nsToIndex.end())
					continue;
				if (auto secIt = sectionDirectTag.find(&config); secIt != sectionDirectTag.end()) {
					config.hasMatchPreSkinOutput = true;
					config.matchPreSkinOutputTag = secIt->second;
					continue;
				}
				auto hMapIt = nsHashToTags.find(nsLower);
				if (hMapIt != nsHashToTags.end()) {
					auto hIt = hMapIt->second.find(config.hash);
					if (hIt != hMapIt->second.end() && hIt->second.size() == 1) {
						config.hasMatchPreSkinOutput = true;
						config.matchPreSkinOutputTag = *hIt->second.begin();
						continue;
					}
				}
				config.matchNamespacePreSkinIndex = nsIt->second;
			}
		}
	}
	BuildDx12TextureOverrideSectionIds(
		textureOverrides, &textureOverrideSectionIds);
	BuildDx12IaTextureOverrideIndex(
		textureOverrides,
		textureOverrideSectionIds,
		textureOverridePreRuntimeEffect,
		textureOverridePostRuntimeEffect,
		&iaTextureOverrides,
		&iaIndexTextureOverrideIndex,
		&iaVertexTextureOverrideIndex,
		&iaAnyVertexTextureOverrideIndex,
		&iaMergedVertexTextureOverrideIndex,
		&iaIndexTextureOverridePrefilterIndex,
		&iaIndexTextureOverridePrefilterByIndexCount,
		&iaVertexTextureOverridePrefilterIndex,
		&iaAnyVertexTextureOverridePrefilterIndex,
		&iaAnyVertexTextureOverridePrefilterByVertexCount,
		&iaMergedVertexTextureOverridePrefilterIndex,
		&iaVertexTextureOverridePrefilterByVertexCount,
		&iaMergedVertexTextureOverridePrefilterByVertexCount);
	BuildDx12CompiledCommandListPlans(
		commandLists, &compiledCommandListPlans, &proxyGraph);
	BuildDx12CompiledTextureOverridePlans(
		textureOverrides, textureOverrideSectionIds, compiledCommandListPlans,
		&compiledTextureOverridePlans);
	BuildDx12CompiledShaderOverridePlans(
		shaderOverrides, shaderRegexes, compiledCommandListPlans,
		&compiledShaderOverridePlans);
	// Plan step 3.1: write-time static texture replacement table. Built from
	// the parsed configs before the swap-in below publishes them.
	std::shared_ptr<DX12StaticTextureReplacementTable> staticTextureReplacements =
		BuildDx12StaticTextureReplacementTable(
			textureOverrides, textureOverrideSectionIds);
	staticTextureReplacements->reloadGeneration = gReloadGeneration + 1;
	// Plan step 3.2: bind-time static IA replacement table. Disabled entirely
	// while any shader override reads IA checktextureoverride results.
	std::shared_ptr<DX12StaticIaReplacementTable> staticIaReplacements =
		BuildDx12StaticIaReplacementTable(
			textureOverrides, hasShaderIaTextureOverrideTriggers);
	staticIaReplacements->reloadGeneration = gReloadGeneration + 1;
	const bool hasBufferDimensionRules = std::ranges::any_of(textureOverrides, [](const auto &bucket) {
		return std::ranges::any_of(bucket.second, [](const Bunny::TextureOverrideConfig &config) {
			return config.dimensions && config.dimensions->SupportsType(D3D12_RESOURCE_DIMENSION_BUFFER);
		});
	});
	// Any draw-count-indexed prefilter table (or fuzzy buffer dimension rule) makes
	// the hash-only "has candidate" answer incomplete; publish that before swapping
	// so the draw path does not short-circuit fuzzy IB/VB overrides.
	const bool iaPrefilterCountSensitive =
		hasBufferDimensionRules ||
		!iaIndexTextureOverridePrefilterByIndexCount.empty() ||
		!iaAnyVertexTextureOverridePrefilterByVertexCount.empty() ||
		!iaVertexTextureOverridePrefilterByVertexCount.empty() ||
		!iaMergedVertexTextureOverridePrefilterByVertexCount.empty();
	std::shared_ptr<const std::vector<uint32_t>> indexedDrawCandidates;
	// Hash-zero rules and fuzzy buffer dimension rules can match an IB without
	// consulting its view hash. Publish an empty candidate set only when neither
	// exists, so IB-only PSO checks never reject fuzzy IB buffer overrides.
	if (!iaIndexTextureOverrideIndex.contains(0) && !hasBufferDimensionRules) {
		auto hashes = std::make_shared<std::vector<uint32_t>>();
		hashes->reserve(iaIndexTextureOverrideIndex.size());
		for (const auto &entry : iaIndexTextureOverrideIndex)
			hashes->push_back(entry.first);
		std::sort(hashes->begin(), hashes->end());
		indexedDrawCandidates = std::move(hashes);
	}
	uint32_t nonIndependentVertexSlotMask = 0;
	if (!iaAnyVertexTextureOverrideIndex.empty()) {
		nonIndependentVertexSlotMask = ~0u;
	} else {
		for (const auto &entry : iaVertexTextureOverrideIndex) {
			const uint32_t slot = static_cast<uint32_t>(entry.first & 0xffffffffull);
			if (slot < 32)
				nonIndependentVertexSlotMask |= (1u << slot);
		}
		for (const auto &entry : iaMergedVertexTextureOverrideIndex) {
			const uint32_t slot = static_cast<uint32_t>(entry.first & 0xffffffffull);
			if (slot < 32)
				nonIndependentVertexSlotMask |= (1u << slot);
		}
	}
	auto requirements = FindRecordingRequirements(commandLists, shaderOverrides, textureOverrides, shaderRegexes,
		&customShaderElements, !presentProgram, &proxyGraph);
	DX12CollectDispatchBindingProperties(*dispatchPrograms, requirements.bindingProperties);
	// Explicit post calls belong to the phased Present graph. It can require
	// the game IA even when the legacy recording list has no unqualified run.
	if (presentReadsGameIa)
		requirements.bindingProperties |= MigotoCommandVmUtils::IaProperties;
	const uint32_t dataCacheBindFlags = ReadDataCacheBindFlags(iniLoad.document, iniLoad.warnings);
	const DX12DHashSettings dhashSettings = ReadDHashSettings(iniLoad.document, iniLoad.warnings);
	const bool usesDHash = ReferencesDHashFeature(iniLoad.document, resourceFilters, resources, texturePools);
	if (dataCacheBindFlags & DX12DataCacheBindFlags::ConstantBuffer)
		storeCbv = true;
	auto drawOverrideGate = ReadDrawOverrideGate(iniLoad.document, iniLoad.warnings);
	std::vector<Bunny::CommandListTarget> autoCheckGraphicsSlots;
	std::vector<Bunny::CommandListTarget> autoCheckComputeSlots;
	ReadAutoCheckTextureSlots(iniLoad.document, autoCheckGraphicsSlots, autoCheckComputeSlots, iniLoad.warnings);
	bool gateNeedsIa = false;
	bool gateNeedsCallerOutputs = false;
	if (!textureOverrides.empty()) {
		const auto registerTargetNeeds = [&](const Bunny::CommandListTarget &target) {
			using Target = Bunny::CommandListTargetKind;
			if (target.kind == Target::IndexBuffer || target.kind == Target::VertexBuffer) {
				gateNeedsIa = true;
			} else if (target.kind == Target::RenderTarget || target.kind == Target::DepthStencil) {
				gateNeedsCallerOutputs = true;
			} else if (target.kind == Target::ShaderResource ||
				target.kind == Target::ConstantBuffer ||
				target.kind == Target::UnorderedAccessView) {
				if (target.stage == Bunny::CommandListShaderStage::Compute) {
					dispatchResourceBindings = true;
					requirements.bindingProperties |= MigotoCommandVmUtils::ComputeSrvProperties;
				} else {
					hasShaderDescriptorTextureOverrideTriggers = true;
					requirements.bindingProperties |= DX12GraphicsSrvTableAccess | MigotoCommandVmUtils::GraphicsSrvProperties;
				}
			}
		};
		if (!drawOverrideGate.slots.empty() && ReferencesDrawOverrideOperand(iniLoad.document)) {
			for (const auto &target : drawOverrideGate.slots)
				registerTargetNeeds(target);
		}
		for (const auto &target : autoCheckGraphicsSlots)
			registerTargetNeeds(target);
		for (const auto &target : autoCheckComputeSlots)
			registerTargetNeeds(target);
	}
	const bool hasActiveAutoCheckGraphics = !textureOverrides.empty() && !autoCheckGraphicsSlots.empty();
	const bool hasActiveAutoCheckCompute = !textureOverrides.empty() && !autoCheckComputeSlots.empty();
	if (hasActiveAutoCheckGraphics || hasActiveAutoCheckCompute)
		hasShaderTriggeredTextureOverrides = true;
	bool hasIaResidentStateRequirements = gateNeedsIa ||
		trackImplicitIndexBuffers ||
		nativePaletteTracking ||
		hasShaderIaTextureOverrideTriggers ||
		CompiledShaderOverridePlansNeedResidentIaState(compiledShaderOverridePlans) ||
		requirements.drawNeedsIa ||
		(requirements.bindingProperties & MigotoCommandVmUtils::IaProperties) != 0;
	commandExecutionRuntimeSnapshot = BuildDx12CommandExecutionRuntimeSnapshot(
		resources, texturePools, std::move(drawOverrideGate), commandLists,
		commandListRuntimeEffect,
		commandListPreRuntimeEffect,
		commandListPostRuntimeEffect,
		textureOverrides,
		textureOverridePreRuntimeEffect,
		textureOverridePostRuntimeEffect,
		textureOverrideSectionIds,
		compiledCommandListPlans,
		compiledTextureOverridePlans,
		compiledShaderOverridePlans, frameLimits, proxyGraph.destinations,
		std::move(autoCheckGraphicsSlots), std::move(autoCheckComputeSlots));
	// Only exact filters consume the texture hash cache maintained on copies.
	if (commandExecutionRuntimeSnapshot->textureOverridesByHash.empty())
		requirements.bindingProperties &= ~MigotoCommandVmUtils::TextureFilterProperty;
	hasIaResidentStateRequirements |= commandExecutionRuntimeSnapshot->hasIndependentIndexedRanges ||
		commandExecutionRuntimeSnapshot->hasBufferDimensionRules;
	BuildDx12PreSkinTextureOverrideIndex(
		textureOverrides, textureOverrideSectionIds, *commandExecutionRuntimeSnapshot,
		&preSkinTextureOverrides,
		&preSkinMatchCsTextureOverrideIndex);
	BuildDx12ExplicitMatchCsResourceIndex(
		textureOverrides, &explicitMatchCsResourceSections);
	BuildDx12VlrResourceCandidates(
		resources, explicitMatchCsResourceSections, &vlrResourceCandidates);

	std::unique_lock computeBindings(gDX12ComputeBindingMutex);
	DX12ClearDispatchConstantBuffers();
	DX12ClearInheritedComputePage();
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	SetBasePaths(configPath);
	DX12SetShaderHashType(shaderHashType);
	DX12SetTextureHashVersion(textureHashVersion);
	{
		unsigned maxIniSlotCount = Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count;
		const auto scanKey = [&](const std::wstring &k) {
			migoto::IniParameterName parsed{};
			if (migoto::ParseIniParameterName(k.c_str(), parsed) && parsed.index >= 0) {
				const unsigned needed = static_cast<unsigned>(parsed.index) + 1u;
				if (needed > maxIniSlotCount && needed <= Bunny::DX12CustomShaderRegisters::kMaxIniParamsFloat4Count)
					maxIniSlotCount = needed;
			}
		};
		for (const auto &sec : iniLoad.document.Sections()) {
			for (const auto &e : sec.entries) {
				if (!e.hasEquals)
					continue;
				std::wstring k = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(e.key));
				if (k.starts_with(L"pre "))
					k = Bunny::IniDocumentText::Trim(k.substr(4));
				else if (k.starts_with(L"post "))
					k = Bunny::IniDocumentText::Trim(k.substr(5));
				scanKey(k);
			}
		}
		Bunny::DX12CustomShaderRegisters::SetActiveIniParamsFloat4Count(maxIniSlotCount);
	}
	DX12HotPathState::dumpUsageActive.store(exportConfig.dumpUsage, std::memory_order_release);
	gShaderExportConfig = std::move(exportConfig);
	gShaderFixesDir = shaderFixes.directory.native();
	Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(shaderFixes.cacheShaders);
	Bunny::DX12CustomShaderCompile::SetIncludeMode(shaderFixes.includeMode);
	DX12HuntClearShaderInfoCache();
	shaderDumpPatchCbOffsets = shaderFixes.dxbc.patchCbOffsets;
	DX12PublishDispatchProgramsLocked(std::move(dispatchPrograms));
	DX12PublishClearEventProgramsLocked(std::move(clearEventPrograms));
	gShaderOverrides.swap(shaderOverrides);
	gDynamicShaderDrawProgram = std::move(dynamicShaderDraws);
	std::swap(gShaderFixIndex, shaderFixes);
	gShaderRegexes.swap(shaderRegexes);
	const bool needsRegexMatch = DX12ResetShaderRegexMatchesLocked(std::move(regexCache));
	gHasShaderFixCandidates.store(needsRegexMatch ||
		(!gShaderFixIndex.directory.empty() && gShaderFixIndex.HasCandidates()),
		std::memory_order_release);
	DX12ModResetPreSkinNamespaceActivity();
	gTextureOverrides.swap(textureOverrides);
	gModResources.swap(resources);
	gFileTexturePools.swap(texturePools);
	gResourceFilters.swap(resourceFilters);
	Vm::PublishPoolRegistry(std::move(poolRegistry), runConstants, poolGeneration);
	Vm::PublishFilterRegistry(std::move(filterRegistry), runConstants);
	gCommandLists.swap(commandLists);
	gHasCommandLists.store(!gCommandLists.empty(), std::memory_order_release);
	gKeyFrame = {};
	gPresets.swap(presets);
	gHasPresets.store(!gPresets.empty(), std::memory_order_release);
	gKeyCommandLists.swap(keyCommandLists);
	gKeyBindings.swap(keyBindings);
	gHasKeyBindings.store(!gKeyBindings.empty(), std::memory_order_release);
	gCustomShaderElements.swap(customShaderElements);
	gCustomShaderElementSnapshot.store(
		std::make_shared<const DX12CustomShaderElementMap>(gCustomShaderElements),
		std::memory_order_release);
	// Resource aliases and command-list proxies are runtime state rebuilt from the new generation.
	gResourceAliases.Clear();
	for (const auto &alias : stagedAliases) {
		if (alias.target.empty()) {
			gResourceAliases.RemoveNormalized(alias.normalizedName);
		} else {
			const auto resolvedTarget = gResourceAliases.HasAny() ? gResourceAliases.Resolve(alias.target) : alias.target;
			if (!resolvedTarget.empty() && _wcsicmp(resolvedTarget.c_str(), L"null") != 0)
				gResourceAliases.AddNormalized(alias.normalizedName, resolvedTarget);
			else if (!alias.unlessNull)
				gResourceAliases.RemoveNormalized(alias.normalizedName);
		}
	}
	Bunny::DX12CommandListProxyStore::Instance().Publish(std::move(stagedProxies));
	gCommandListProxyGraph = proxyGraph;
	gVlrResourceCandidates.swap(vlrResourceCandidates);
	gCommandListPreRuntimeEffect.swap(commandListPreRuntimeEffect);
	gTextureOverridePreRuntimeEffect.swap(textureOverridePreRuntimeEffect);
	gTextureOverridePostRuntimeEffect.swap(textureOverridePostRuntimeEffect);
	gIaTextureOverrides.swap(iaTextureOverrides);
	// Publish the hash partitions in the same critical section/generation as
	// their candidate vector. Swapping empty maps also removes stale indexes
	// when a reload deletes all IA overrides.
	gIaIndexTextureOverrideIndex.swap(iaIndexTextureOverrideIndex);
	gIndexedDrawCandidates = std::move(indexedDrawCandidates);
	gNonIndependentVertexSlotMask = nonIndependentVertexSlotMask;
	gIaAnyVertexTextureOverrideIndex.swap(iaAnyVertexTextureOverrideIndex);
	gIaMergedVertexTextureOverrideIndex.swap(iaMergedVertexTextureOverrideIndex);
	gIaIndexTextureOverridePrefilterIndex.swap(iaIndexTextureOverridePrefilterIndex);
	gIaIndexTextureOverridePrefilterByIndexCount.swap(
		iaIndexTextureOverridePrefilterByIndexCount);
	gIaVertexTextureOverridePrefilterIndex.swap(iaVertexTextureOverridePrefilterIndex);
	gIaAnyVertexTextureOverridePrefilterIndex.swap(iaAnyVertexTextureOverridePrefilterIndex);
	gIaAnyVertexTextureOverridePrefilterByVertexCount.swap(
		iaAnyVertexTextureOverridePrefilterByVertexCount);
	gIaMergedVertexTextureOverridePrefilterIndex.swap(iaMergedVertexTextureOverridePrefilterIndex);
	gIaMergedVertexTextureOverridePrefilterByVertexCount.swap(
		iaMergedVertexTextureOverridePrefilterByVertexCount);
	InterlockedExchange(&gIaPrefilterCountSensitive,
		iaPrefilterCountSensitive ? 1 : 0);
	DX12ModClearIaReplacementRuntimeCaches();
	DX12ClearBufferRegionCrcCache();
	DX12HotPathState::autoCheckGraphicsActive.store(hasActiveAutoCheckGraphics, std::memory_order_release);
	DX12HotPathState::autoCheckComputeActive.store(hasActiveAutoCheckCompute, std::memory_order_release);
	gCompiledCommandListPlans.swap(compiledCommandListPlans);
	gCommandExecutionRuntimeSnapshot.store(
		commandExecutionRuntimeSnapshot,
		std::memory_order_release);
	static_assert(std::tuple_size_v<decltype(commandExecutionRuntimeSnapshot->independentIndexedRanges)> ==
		kIndependentIndexedDrawRangeWords,
		"snapshot bloom filter word count must match gIndependentIndexedDrawRanges");
	auto independentRangeWords = commandExecutionRuntimeSnapshot->independentIndexedRanges;
	for (const auto &entry : commandExecutionRuntimeSnapshot->independentIndexedOverrides) {
		const UINT first = static_cast<UINT>(entry.first >> 32);
		const UINT count = static_cast<UINT>(entry.first & 0xffffffffull);
		const UINT slot2 = DX12IndependentIndexedDrawRangeSlot2(first, count);
		independentRangeWords[slot2 >> 6] |= UINT64{1} << (slot2 & 63u);
	}
	for (size_t i = 0; i < kIndependentIndexedDrawRangeWords; ++i) {
		gIndependentIndexedDrawRanges[i].store(
			independentRangeWords[i],
			std::memory_order_release);
	}
	gHasIndependentIndexedDrawRanges.store(
		commandExecutionRuntimeSnapshot->hasIndependentIndexedRanges,
		std::memory_order_release);
	// Bump the publish generation AFTER the store. TLS readers either observe
	// the old generation (and keep using their cached old snapshot, still
	// alive through their owning reference) or the new one and reload.
	gCommandExecutionRuntimeSnapshotGeneration.fetch_add(
		1, std::memory_order_release);
	// Publish the write-time static texture replacement table (plan step 3.1)
	// and drop resolved descriptor handles cached against the old table.
	gStaticTextureReplacementSnapshot.store(
		std::shared_ptr<const DX12StaticTextureReplacementTable>(
			staticTextureReplacements),
		std::memory_order_release);
	// Release: a reader that observes the new flag must also observe the table
	// and reload generation published just above it.
	gHasStaticTextureReplacements.store(
		staticTextureReplacements->enabled ? 1 : 0, std::memory_order_release);
	if (!staticTextureReplacements->enabled)
		DX12ClearPendingStaticTextureSrvs();
	ReleaseLoadedResourcesLocked();
	staticIaReplacements->resourceOwner = gLoadedResourceReadOwner;
	gStaticIaReplacementSnapshot.store(
		std::shared_ptr<const DX12StaticIaReplacementTable>(
			staticIaReplacements),
		std::memory_order_release);
	gHasStaticIaReplacements.store(
		staticIaReplacements->enabled ? 1 : 0, std::memory_order_release);
	gPreSkinTextureOverrides.swap(preSkinTextureOverrides);
	gPreSkinMatchCsTextureOverrideIndex.swap(preSkinMatchCsTextureOverrideIndex);
	gExplicitMatchCsResourceSections.swap(explicitMatchCsResourceSections);
	gVertexLimitRaiseConfigs.swap(vertexLimitRaiseConfigs);
	InterlockedExchange(
		&gHasVertexLimitRaiseConfigs,
		gVertexLimitRaiseConfigs.empty() ? 0 : 1);
	gAllowBufferResize.store(allowBufferResize, std::memory_order_release);
	const bool hasCreationOverrides = !creationTable->rules.empty() || !creationTable->exactHashRules.empty();
	const auto publishedCreationTable = std::shared_ptr<const DX12CreationTextureOverrideTable>(std::move(creationTable));
	gCreationTextureOverrideTable.store(publishedCreationTable, std::memory_order_release);
	gHasCreationResourceOverrides.store(
		(hasCreationOverrides || !gVertexLimitRaiseConfigs.empty()) ? 1 : 0,
		std::memory_order_release);
	gHasDenyCpuReadOverrides.store(anyDenyCpuRead ? 1 : 0, std::memory_order_release);
	gHasExpandRegionCopyOverrides.store(anyExpandRegionCopy ? 1 : 0, std::memory_order_release);
	if (gCreatedResourceBehaviorCount.load(std::memory_order_acquire) > 0) {
		std::unordered_set<std::wstring> activeDenySections;
		std::unordered_set<std::wstring> activeExpandSections;
		if (anyDenyCpuRead || anyExpandRegionCopy) {
			for (const auto &[hashKey, bucket] : gTextureOverrides) {
				for (const auto &cfg : bucket) {
					if (cfg.denyCpuRead)
						activeDenySections.insert(Bunny::IniDocumentText::ToLower(cfg.section));
					if (cfg.expandRegionCopy)
						activeExpandSections.insert(Bunny::IniDocumentText::ToLower(cfg.section));
				}
			}
		}
		const auto anySectionIn = [](const std::vector<std::wstring> &sections, const std::unordered_set<std::wstring> &set) {
			for (const auto &s : sections) {
				if (set.contains(s))
					return true;
			}
			return false;
		};
		AcquireSRWLockExclusive(&gCreatedResourceBehaviorLock);
		for (auto &[resPtr, entry] : gCreatedResourceBehaviors) {
			const auto metaIt = gCreatedResourceBehaviorMetas.find(resPtr);
			if (metaIt != gCreatedResourceBehaviorMetas.end() && metaIt->second.hasCreationMeta) {
				const auto &meta = metaIt->second;
				bool newDeny = false;
				if (anyDenyCpuRead) {
					if (meta.denyFromIteration && anySectionIn(meta.denyIterationSections, activeDenySections))
						newDeny = true;
					else if (publishedCreationTable &&
						MatchesNonIterationCreationBehavior(*publishedCreationTable, meta, true, false))
						newDeny = true;
				}
				bool newExpand = false;
				if (anyExpandRegionCopy) {
					if (meta.expandFromIteration && anySectionIn(meta.expandIterationSections, activeExpandSections))
						newExpand = true;
					else if (publishedCreationTable &&
						MatchesNonIterationCreationBehavior(*publishedCreationTable, meta, false, true))
						newExpand = true;
				}
				entry.denyCpuRead = newDeny;
				entry.expandRegionCopy = newExpand;
			} else {
				entry.denyCpuRead &= anyDenyCpuRead;
				entry.expandRegionCopy &= anyExpandRegionCopy;
			}
		}
		ReleaseSRWLockExclusive(&gCreatedResourceBehaviorLock);
	}
	gPreSkinMatchCsHashes.swap(preSkinMatchCsHashes);
	gHasPreSkinVlrWithoutMatchCs = hasPreSkinVlrWithoutMatchCs;
	gShaderOverridePsoMatchCache.clear();
	gPresentCommandListExecutedPresent = -1;
	decltype(gPreSkinSrvPositiveCache) discardedSrvViews;
	AcquireSRWLockExclusive(&gPreSkinSrvProbeCacheLock);
	gPreSkinSrvNegativeCache.clear();
	discardedSrvViews.swap(gPreSkinSrvPositiveCache);
	ReleaseSRWLockExclusive(&gPreSkinSrvProbeCacheLock);
	AcquireSRWLockExclusive(&gPreSkinDescriptorPatchAbortLock);
	gPreSkinDescriptorPatchAbortCache.clear();
	ReleaseSRWLockExclusive(&gPreSkinDescriptorPatchAbortLock);
	AcquireSRWLockExclusive(&gPreSkinUavMatchCacheLock);
	gPreSkinUavMatchCache.clear();
	gPreSkinUavMatchCacheNextSlot = 0;
	ReleaseSRWLockExclusive(&gPreSkinUavMatchCacheLock);
	ClearPreSkinStickyMatchCache();
	BumpPreSkinActiveGeneration();
	gPreSkinSrvCacheGeneration.fetch_add(1, std::memory_order_relaxed);
	InterlockedExchange(&gHasShaderOverrides, gShaderOverrides.empty() ? 0 : 1);
	InterlockedExchange(&gHasShaderRegexes, hasExecutableShaderRegexes ? 1 : 0);
	InterlockedExchange(&gHasTextureOverrides, gTextureOverrides.empty() ? 0 : 1);
	InterlockedExchange(
		&gHasPreSkinTextureOverrideCandidates,
		hasPreSkinTextureOverrideCandidates ? 1 : 0);
	InterlockedExchange(
		&gHasShaderTriggeredTextureOverrides,
		hasShaderTriggeredTextureOverrides ? 1 : 0);
	InterlockedExchange(
		&gHasShaderDescriptorTextureOverrideTriggers,
		hasShaderDescriptorTextureOverrideTriggers ? 1 : 0);
	InterlockedExchange(&gBindingProperties, requirements.bindingProperties);
	InterlockedExchange(&gHasNativeIaRegions, requirements.nativeIaRegions ? 1 : 0);
	InterlockedExchange(&gHasDispatchResourceBindings, dispatchResourceBindings ? 1 : 0);
	DX12TextureTransitions::enabled.store(usesCapturedTextures, std::memory_order_release);
	DX12StoreCbv::enabled.store(storeCbv, std::memory_order_relaxed);
	DX12SetDataCacheBindFlags(dataCacheBindFlags);
	if (dataCacheBindFlags == DX12DataCacheBindFlags::None && !trackRegionHashes)
		DX12ClearBufferContentCache();
	DX12DHashSetSettings(dhashSettings.mipSize, dhashSettings.allowRehash);
	DX12DHashSetActive(usesDHash);
	DX12DHashInvalidateCachedHashes();
	InterlockedExchange(&gHasCustomCompute, hasCustomCompute ? 1 : 0);
	InterlockedExchange(
		&gHasDrawSrvTextureReplacementOverrides,
		hasDrawSrvTextureReplacementOverrides ? 1 : 0);
	InterlockedExchange(
		&gHasIaResidentStateRequirements,
		hasIaResidentStateRequirements ? 1 : 0);
	InterlockedExchange(&gHasPresentRuntimeEffect, presentRuntimeEffect && !presentProgram ? 1 : 0);
	PublishDx12PresentProgram(std::move(presentProgram), presentHasElementPresets);
	gLoaded = true;
	DX12ClearPendingUavWrites();
	++gReloadGeneration;
	++gShaderFixGeneration;
	const bool hasCallerOutputAction = std::any_of(iniLoad.document.Sections().begin(), iniLoad.document.Sections().end(),
		[](const Bunny::IniSection &section) {
			if (section.sourcePath == L"<builtin>")
				return false;
			return std::any_of(section.entries.begin(), section.entries.end(), [](const Bunny::IniEntry &entry) {
				const std::wstring rawLower = Bunny::IniDocumentText::ToLower(entry.rawLine);
				if (rawLower.find(L"@od") != rawLower.npos || rawLower.find(L"od->") != rawLower.npos)
					return true;
				for (wchar_t d = L'0'; d <= L'7'; ++d) {
					const wchar_t atPat[4] = { L'@', L'o', d, L'\0' };
					const wchar_t arrowPat[5] = { L'o', d, L'-', L'>', L'\0' };
					if (rawLower.find(atPat) != rawLower.npos || rawLower.find(arrowPat) != rawLower.npos)
						return true;
				}
				if (!entry.hasEquals)
					return false;
				std::wstring key = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(entry.key));
				if (key.starts_with(L"pre "))
					key = Bunny::IniDocumentText::Trim(key.substr(4));
				else if (key.starts_with(L"post "))
					key = Bunny::IniDocumentText::Trim(key.substr(5));
				const auto val = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(entry.value));
				if (key == L"run" && val == L"builtincommandlistunbindallrendertargets")
					return true;
				auto isOutputTargetText = [](const std::wstring &text) {
					Bunny::CommandListTarget t;
					if (!Bunny::MigotoCommandListParser::ParseTarget(text, &t, true, true))
						return false;
					return t.kind == Bunny::CommandListTargetKind::RenderTarget ||
						t.kind == Bunny::CommandListTargetKind::DepthStencil ||
						t.kind == Bunny::CommandListTargetKind::BackBuffer;
				};
				if (isOutputTargetText(key))
					return true;
				if (key == L"checktextureoverride" && isOutputTargetText(val))
					return true;
				if (key == L"clear") {
					size_t sp = 0;
					while (sp < val.size() && !iswspace(val[sp]))
						++sp;
					if (isOutputTargetText(val.substr(0, sp)))
						return true;
				}
				if (key == L"dump") {
					size_t lastSp = val.find_last_of(L" \t");
					std::wstring tail = lastSp == std::wstring::npos ? val : val.substr(lastSp + 1);
					if (const size_t arrow = tail.find(L"->"); arrow != std::wstring::npos)
						tail = tail.substr(0, arrow);
					if (isOutputTargetText(tail))
						return true;
				}
				Bunny::ResourceCopyOptionFlags copyFlags = Bunny::ResourceCopyOptionFlags::None;
				const std::wstring rhs = Bunny::MigotoCommandListParserText::StripCopyOptions(val, copyFlags);
				return isOutputTargetText(rhs);
			});
		});
	const bool callerOutputTracking = hasCallerOutputAction || gateNeedsCallerOutputs || std::any_of(gCustomShaderElements.begin(), gCustomShaderElements.end(),
		[](const auto &entry) { return !entry.second.IsComputeOnly() && (entry.second.hasOutputAssignment || entry.second.inlineGraphics); });
	gDX12CallerOutputGeneration.store(callerOutputTracking ? gReloadGeneration : 0, std::memory_order_release);
	const bool hasCallerCbvSlotGate =
		std::any_of(autoCheckGraphicsSlots.begin(), autoCheckGraphicsSlots.end(),
			[](const Bunny::CommandListTarget &t) { return t.kind == Bunny::CommandListTargetKind::ConstantBuffer; }) ||
		std::any_of(autoCheckComputeSlots.begin(), autoCheckComputeSlots.end(),
			[](const Bunny::CommandListTarget &t) { return t.kind == Bunny::CommandListTargetKind::ConstantBuffer; });
	const bool hasCallerCbvAction = storeCbv || hasCallerCbvSlotGate ||
		std::any_of(iniLoad.document.Sections().begin(), iniLoad.document.Sections().end(),
			[](const Bunny::IniSection &section) {
				if (section.sourcePath == L"<builtin>")
					return false;
				return std::any_of(section.entries.begin(), section.entries.end(), [](const Bunny::IniEntry &entry) {
					const std::wstring rawLower = Bunny::IniDocumentText::ToLower(entry.rawLine);
					if (rawLower.find(L"-cb") != rawLower.npos)
						return true;
					for (size_t pos = 0; (pos = rawLower.find(L"cb", pos)) != rawLower.npos; pos += 2) {
						const bool boundaryBefore = (pos == 0) ||
							(!iswalnum(rawLower[pos - 1]) && rawLower[pos - 1] != L'_');
						if (boundaryBefore && pos + 2 < rawLower.size() &&
							(iswdigit(rawLower[pos + 2]) || rawLower[pos + 2] == L'['))
							return true;
					}
					return false;
				});
			});
	gDX12IniNeedsNativeCbv.store(hasCallerCbvAction, std::memory_order_release);
	const bool hasAnyShaderFix = std::any_of(gShaderFixIndex.hashes.begin(), gShaderFixIndex.hashes.end(),
		[](const auto &set) { return !set.empty(); });
	const bool hasAnyShaderRegexEdit = std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return entry.second.edits && entry.second.edits->ChangesBytecode(); });
	const bool hasAnyStreamOutput = std::any_of(gCustomShaderElements.begin(), gCustomShaderElements.end(),
		[](const auto &entry) {
			return !entry.second.IsComputeOnly() && entry.second.HasStreamOutputConfig();
		});
	DX12HotPathState::augmentedRootActive.store(
		hasAnyShaderFix || hasAnyShaderRegexEdit || hasAnyStreamOutput || requirements.needsAugmentedGraphicsRoot,
		std::memory_order_release);
	const bool verboseOverlay = huntingKeys.verboseOverlay;
	const bool tuneEnable = huntingKeys.tuneEnable;
	const float tuneStep = huntingKeys.tuneStep;
	const auto markingMode = huntingKeys.markingMode;
	const uint32_t markingActions = huntingKeys.markingActions;
	const auto perfInterval = huntingKeys.monitorPerformanceInterval;
	DX12HuntingHotkeys::Instance().Install(std::move(huntingKeys), DX12HuntingHotkeys::KeyDown, controllerReader, gReloadGeneration);
	InterlockedExchange64(
		reinterpret_cast<volatile LONG64*>(&gShaderOverrideNegativeCacheGeneration),
		static_cast<LONG64>(gReloadGeneration));
	loadedShaderOverrideCount = gShaderOverrides.size();
	loadedShaderRegexCount = gShaderRegexes.size();
	loadedTextureOverrideCount = gTextureOverrides.size();
	loadedResourceCount = gModResources.size();
	loadedCommandListCount = gCommandLists.size();
	loadedPreSkinTextureOverrideCandidates = hasPreSkinTextureOverrideCandidates;
	loadedShaderTriggeredTextureOverrides = hasShaderTriggeredTextureOverrides;
	loadedPresentRuntimeEffect = presentRuntimeEffect;
	activeShaderOverrides =
		!gShaderOverrides.empty() || hasExecutableShaderRegexes;
	activeTextureOverrides =
		!gTextureOverrides.empty() && hasShaderTriggeredTextureOverrides;
	preSkinProbeEnabled =
		hasShaderTriggeredTextureOverrides &&
		hasPreSkinTextureOverrideCandidates;
	loadedShaderFixesDir = gShaderFixesDir;
	loadedVertexLimitRaiseConfigs = gVertexLimitRaiseConfigs;
	loadedGeneration = gReloadGeneration;
	DX12ClearFrameBufferSnapshots();
	DX12ClearPersistentCopyBuffers();
	DX12ClearResourceContentGenerations();
	for (auto &item : gPsoRecords) {
		gShaderFixIndex.PrepareReload(item.second.previousReplacement, item.second.replacement, sameFixDirectory);
		item.second.callerPipelines.clear();
		item.second.callerPipelineGeneration = 0;
		item.second.skipGeneration = 0;
	}
	const DX12DeviceSettings deviceSettings = Bunny::ParseDeviceSettings(iniLoad.document, &iniLoad.warnings);
	const auto hasActionKind = [](const std::vector<Bunny::CommandListAction> &actions, Bunny::CommandListActionKind kind) {
		return std::any_of(actions.begin(), actions.end(), [kind](const auto &a) { return a.kind == kind; });
	};
	bool hasExplicitUpscalingBbFlip = false;
	for (const auto &entry : gCommandLists) {
		if (hasActionKind(entry.second.actions, Bunny::CommandListActionKind::UpscalingSwitchBb)) {
			hasExplicitUpscalingBbFlip = true;
			break;
		}
	}
	if (!hasExplicitUpscalingBbFlip) {
		for (const auto &entry : gShaderOverrides) {
			if (hasActionKind(entry.second.actions, Bunny::CommandListActionKind::UpscalingSwitchBb)) {
				hasExplicitUpscalingBbFlip = true;
				break;
			}
		}
	}
	if (!hasExplicitUpscalingBbFlip) {
		for (const auto &entry : gShaderRegexes) {
			if (hasActionKind(entry.second.actions, Bunny::CommandListActionKind::UpscalingSwitchBb)) {
				hasExplicitUpscalingBbFlip = true;
				break;
			}
		}
	}
	if (!hasExplicitUpscalingBbFlip) {
		for (const auto &entry : gKeyCommandLists) {
			if (hasActionKind(entry.second.pre, Bunny::CommandListActionKind::UpscalingSwitchBb) ||
				hasActionKind(entry.second.post, Bunny::CommandListActionKind::UpscalingSwitchBb)) {
				hasExplicitUpscalingBbFlip = true;
				break;
			}
		}
	}
	if (!hasExplicitUpscalingBbFlip) {
		for (const auto &entry : gCustomShaderElements) {
			if (entry.second.deferredPresetBody &&
				(hasActionKind(entry.second.deferredPresetBody->pre, Bunny::CommandListActionKind::UpscalingSwitchBb) ||
				 hasActionKind(entry.second.deferredPresetBody->post, Bunny::CommandListActionKind::UpscalingSwitchBb))) {
				hasExplicitUpscalingBbFlip = true;
				break;
			}
		}
	}
	if (!hasExplicitUpscalingBbFlip) {
		for (const auto &bucket : gTextureOverrides) {
			for (const auto &entry : bucket.second) {
				if (hasActionKind(entry.actions, Bunny::CommandListActionKind::UpscalingSwitchBb)) {
					hasExplicitUpscalingBbFlip = true;
					break;
				}
			}
			if (hasExplicitUpscalingBbFlip)
				break;
		}
	}
	if (!hasExplicitUpscalingBbFlip) {
		static constexpr const wchar_t *kClearSections[] = {
			L"ClearRenderTargetView", L"ClearDepthStencilView",
			L"ClearUnorderedAccessViewUint", L"ClearUnorderedAccessViewFloat"
		};
		for (const wchar_t *secName : kClearSections) {
			const auto *sec = iniLoad.document.FindSection(secName);
			if (!sec)
				continue;
			for (const auto &entry : sec->entries) {
				Bunny::CommandListAction parsedAction;
				if (Bunny::MigotoCommandListParser::ParseSectionAction(entry, parsedAction, sec->name, &iniLoad.document) &&
					parsedAction.kind == Bunny::CommandListActionKind::UpscalingSwitchBb) {
					hasExplicitUpscalingBbFlip = true;
					break;
				}
			}
			if (hasExplicitUpscalingBbFlip)
				break;
		}
	}
	std::vector<std::string> ctoWarnings;
	auto narrowIniLine = [](const std::wstring &sec, const std::wstring &raw) -> std::string {
		std::string s = "[";
		for (wchar_t ch : sec) s.push_back(ch >= 32 && ch < 127 ? static_cast<char>(ch) : '?');
		s += "] ";
		for (wchar_t ch : raw) s.push_back(ch >= 32 && ch < 127 ? static_cast<char>(ch) : '?');
		return s;
	};
	for (const auto &bucket : gTextureOverrides) {
		for (const auto &entry : bucket.second) {
			for (const auto &action : entry.actions) {
				if (action.phase == Bunny::CommandListActionPhase::PostOnly)
					ctoWarnings.push_back(narrowIniLine(entry.section, action.rawLine));
			}
		}
	}
	for (const auto &entry : gCommandLists) {
		for (const auto &action : entry.second.actions) {
			if (action.phase == Bunny::CommandListActionPhase::PostOnly &&
				action.kind == Bunny::CommandListActionKind::CheckTextureOverride)
				ctoWarnings.push_back(narrowIniLine(entry.second.section, action.rawLine));
		}
	}
	for (const auto &entry : gShaderOverrides) {
		for (const auto &action : entry.second.actions) {
			if (action.phase == Bunny::CommandListActionPhase::PostOnly &&
				action.kind == Bunny::CommandListActionKind::CheckTextureOverride)
				ctoWarnings.push_back(narrowIniLine(entry.second.section, action.rawLine));
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
	DX12ProfilingHud::SetImplicitPostCtoCount(static_cast<LONG64>(ctoWarnings.size()));
	DX12ProfilingHud::SetCtoWarnings(std::move(ctoWarnings));
	computeBindings.unlock();
	discardedSrvViews.clear();
	const auto resolvedVerbosity = DX12Runtime::ResolveVerbosityFromDocument(iniLoad.document);
	if (DX12Runtime::Initialized)
		DX12DiagLog::ApplyVerbosity(resolvedVerbosity);
	else
		DX12DiagLog::SetVerbosity(resolvedVerbosity);
	if (DX12Runtime::ShouldOpenHooksLog(iniLoad.document)) {
		DX12HooksLog::OpenForModule(DX12RuntimeState::GetModule());
	} else {
		DX12HooksLog::Close();
	}
	DX12DeviceConfig::Apply(deviceSettings);
	DX12DeviceConfig::SetSkipSwapChainWrap(skipSwapChainWrap);
	if (!SSMTOverlayText::Configure(overlayLanguage.c_str())) {
		SSMTOverlayText::Configure(L"auto");
		iniLoad.warnings.push_back(L"WARNING: Unknown option: overlay_language=" + overlayLanguage);
	}
	DX12DeviceConfig::SetExplicitBbFlipUsed(hasExplicitUpscalingBbFlip);
	DX12DeviceConfig::ResetBbIsUpscalingBbForFrame();
	DX12DeviceWindowHooks::ApplyForCurrentConfig();
	DX12UserConfigSave::AutoSaveIntervalSeconds = autoSaveInterval;
	DX12LoadLibraryRedirect::ConfigureFromDocument(iniLoad.document, DX12RuntimeState::GetModule());
	DX12ExtraLibraries::ConfigureFromDocument(iniLoad.document, DX12RuntimeState::GetModule());
	if (DX12Runtime::Initialized && !DX12Runtime::NativePassthrough)
		DX12ExtraLibraries::LoadConfiguredLibraries();
	DX12VmFrameVariablesUtils::SetFallbackScreenSize(fallbackScreenWidth, fallbackScreenHeight);
	DX12OverlayStatusState::SetShowWarnings(showWarnings);
	DX12DiagLog::SetUnbuffered(unbufferedLog);
	DX12ProfilingHud::SetRefreshIntervalSeconds(perfInterval.value_or(0.0f));
	bool mcpEnabled = false;
	iniLoad.document.GetGlobalBool(L"System", L"mcp_enabled", &mcpEnabled);
	DX12Mcp::Configure(mcpEnabled);
	DX12McpMonitor::Emit(DX12McpMonitor::Kind::Info, "mod_config_loaded");
	int bufferHashLifetime = -1;
	iniLoad.document.GetGlobalInt(L"Hunting", L"overlay_buffer_hash_lifetime", &bufferHashLifetime);
	if (bufferHashLifetime < 0 && iniLoad.document.GetGlobalString(L"Rendering", L"track_region_hashes", &option)) {
		if (Vm::ReadEarlyIniBoolean(option).value_or(false))
			bufferHashLifetime = 0;
	}
	DX12HuntApplyConfiguration(configuredHunting, bufferHashLifetime, verboseOverlay, tuneEnable, tuneStep,
		markingMode, markingActions);
	DX12ClearDxilPsEpilogueCache();
	ClearPreSkinRuntimeState();
	DX12ConfigureNativePaletteTracking(nativePaletteTracking &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModPreskinProbe), gpuPaletteHistory);

	DX12_LOG_WARNING_FLUSH("DX12ModRuntime",
		"\"status\":\"loaded\",\"path\":\"%S\",\"iniFiles\":%zu,\"errors\":%zu,\"warnings\":%zu,\"shaderOverrides\":%zu,\"shaderRegexes\":%zu,\"textureOverrides\":%zu,\"resources\":%zu,\"commandLists\":%zu,\"activeShaderOverrides\":%s,\"activeTextureOverrides\":%s,\"shaderTriggeredTextureOverrides\":%s,\"descriptorTextureOverrideTriggers\":%s,\"preSkinCandidates\":%s,\"preSkinProbeEnabled\":%s,\"presentRuntimeEffect\":%s,\"shaderFixes\":\"%S\",\"generation\":%llu",
		configPath ? configPath : L"", iniLoad.loadedFiles.size(), iniLoad.errors.size(), iniLoad.warnings.size(),
		loadedShaderOverrideCount, loadedShaderRegexCount, loadedTextureOverrideCount, loadedResourceCount, loadedCommandListCount,
		activeShaderOverrides ? "true" : "false",
		activeTextureOverrides ? "true" : "false",
		loadedShaderTriggeredTextureOverrides ? "true" : "false",
		hasShaderDescriptorTextureOverrideTriggers ? "true" : "false",
		loadedPreSkinTextureOverrideCandidates ? "true" : "false",
		preSkinProbeEnabled ? "true" : "false",
		loadedPresentRuntimeEffect ? "true" : "false",
		loadedShaderFixesDir.c_str(),
		static_cast<unsigned long long>(loadedGeneration));
	for (const std::wstring &loadedFile : iniLoad.loadedFiles) {
		DX12_LOG("DX12ModRuntimeIni",
			"\"status\":\"loaded\",\"path\":\"%S\"", loadedFile.c_str());
	}
	size_t loggedIniErrors = 0;
	for (const std::wstring &error : iniLoad.errors) {
		if (loggedIniErrors < 20 || DX12DiagLog::CanEmit(migoto::LogVerbosity::INFO)) {
			DX12_LOG_WARNING_FLUSH("DX12ModRuntimeIni",
				"\"status\":\"error\",\"message\":\"%S\"", error.c_str());
		}
		++loggedIniErrors;
	}
	size_t loggedIniWarnings = 0;
	for (const std::wstring &warning : iniLoad.warnings) {
		if (loggedIniWarnings < 20 || DX12DiagLog::CanEmit(migoto::LogVerbosity::INFO)) {
			DX12_LOG_WARNING_FLUSH("DX12ModRuntimeIni",
				"\"status\":\"warning\",\"message\":\"%S\"", warning.c_str());
		}
		++loggedIniWarnings;
	}
	for (const DX12VertexLimitRaiseConfig &vlr : loadedVertexLimitRaiseConfigs) {
		DX12_LOG("DX12VertexLimitRaiseConfig",
			"\"section\":\"%S\",\"overrideByteStride\":%u,\"overrideVertexCount\":%u,\"overrideByteWidth\":%llu,\"uavByteStride\":%u,\"overrideNumElements\":%llu",
			vlr.section.c_str(), vlr.overrideByteStride, vlr.overrideVertexCount,
			static_cast<unsigned long long>(vlr.overrideByteWidth),
			vlr.uavByteStride, static_cast<unsigned long long>(vlr.overrideNumElements));
	}
	if (statusMessage) {
		wchar_t text[256];
		if (hasIniErrors) {
			swprintf_s(text, L"DX12 mod config reloaded with %zu error(s)",
				iniLoad.errors.size());
		} else if (iniLoad.warnings.empty()) {
			swprintf_s(text, L"DX12 mod config reloaded: %zu ini, %zu TextureOverride, %zu Resource",
				iniLoad.loadedFiles.size(), loadedTextureOverrideCount, loadedResourceCount);
		} else {
			swprintf_s(text, L"DX12 mod config reloaded with %zu warning(s)",
				iniLoad.warnings.size());
		}
		*statusMessage = text;
		if (wipe)
			*statusMessage += L". Wiped user settings: " + reload.wipePath;
		if (!settingsNotice.empty())
			*statusMessage += L". " + settingsNotice;
	}
	if (MigotoCommandVmUtils::VariableStore::frameVariableReferenced.load(std::memory_order_acquire)) {
		Microsoft::WRL::ComPtr<IDXGISwapChain> activeSwap;
		if (DX12RuntimeState::AcquireActiveSwapChain(&activeSwap) && activeSwap)
			DX12VmFrameVariablesUtils::UpdateForSwapChain(activeSwap.Get());
	}
	if (hasWarnings)
		*hasWarnings = hasIniErrors || !iniLoad.warnings.empty() || !settingsNotice.empty();
	if (hasErrors)
		*hasErrors = hasIniErrors;
	return true;
}


bool DX12ModRuntimeReload(DX12ModLoadReason reason, const wchar_t *mainConfigPath)
{
	const DWORD start = GetTickCount();
	std::wstring configPath;
	if (mainConfigPath && *mainConfigPath) {
		configPath = mainConfigPath;
	} else {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		configPath = gConfigPath;
		ReleaseSRWLockShared(&gModLock);
	}
	if (configPath.empty()) {
		DX12_LOG("DX12ModRuntimeReload", "\"status\":\"skipped\",\"reason\":\"empty_config_path\"");
		return false;
	}
	DX12_LOG("DX12ModRuntimeReload", "\"status\":\"begin\",\"path\":\"%S\"", configPath.c_str());
	// DX11 parity: ReloadConfig() calls SavePersistentSettings() *before*
	// reloading, so hotkey changes made since the last autosave are on disk
	// before the user config is parsed back in. This is also what makes F10 a
	// "save and reload": the file the reload reads next contains the newest
	// values.
	if (reason != DX12ModLoadReason::WipeUserConfig && !DX12UserConfigSave::SavePending("reload")) {
		DX12OverlayStatusState::SetError(L"Unable to save user settings. Reload again to retry.");
		return false;
	}
	std::wstring status;
	bool hasWarnings = false;
	bool hasErrors = false;
	if (!DX12ModRuntimeLoad(configPath.c_str(), &status, &hasWarnings, &hasErrors, reason)) {
		DX12OverlayStatusState::SetError(status.c_str());
		return false;
	}
	// Restart the autosave window on the fresh generation (DX11 does the same
	// by updating gSettingsSaveTime on every SavePersistentSettings call).
	DX12UserConfigSave::ResetAutosaveTimer();
	if (hasErrors)
		DX12OverlayStatusState::SetError(status.c_str());
	else if (hasWarnings)
		DX12OverlayStatusState::SetWarning(status.c_str());
	else if (reason == DX12ModLoadReason::WipeUserConfig)
		DX12OverlayStatusState::SetTemporary(L"User settings wiped. Configuration reloaded.", 3000);
	else if (reason == DX12ModLoadReason::UserReload) {
		wchar_t timing[128];
		swprintf_s(timing, L"Reload Success TimeConsume: %.3f S", (GetTickCount() - start) / 1000.0);
		DX12OverlayStatusState::SetTemporary(timing, 3000);
	} else {
		DX12OverlayStatusState::SetStatus(status.c_str());
	}
	return true;
}


void DX12ModSavePersistStateOnExit()
{
	// Gated on the same condition as the other save paths: the store decides
	// whether anything is pending, so a session where no persist variable was
	// ever touched (or where the last autosave already captured everything)
	// leaves the file untouched.
	if (DX12StageGates::Enabled(DX12StageGates::Gate::ModConstants))
		DX12UserConfigSave::SavePending("exit");
}



std::wstring ResolveResourcePath(
	const Bunny::ResourceConfig &config, const std::wstring &baseDir,
	bool rootFallback)
{
	if (config.filename.empty())
		return L"";

	// F-200 #7: filename resolution is all-or-nothing. A truncated filename or
	// a failed PathAppendW would address a different file, so the whole resolve
	// is rejected and the caller must fail the load (never fall back to inline
	// data). MAX_PATH is the file API contract for the rest of this loader.
	wchar_t path[MAX_PATH];
	if (!CopyPathBounded(path, _countof(path), config.filename.c_str())) {
		DX12_LOG("DX12ResourcePathRejected",
			"\"kind\":\"filename_too_long\",\"api\":\"ResolveResourcePath\","
			"\"section\":\"%S\",\"filename_len\":%zu,\"max_path\":%d",
			config.section.c_str(), config.filename.size(), MAX_PATH);
		return L"";
	}
	if (PathIsRelativeW(path)) {
		wchar_t combined[MAX_PATH];
		const std::wstring &base = rootFallback || config.sourceDir.empty() ? baseDir : config.sourceDir;
		if (!CopyPathBounded(combined, _countof(combined), base.c_str()) ||
			!PathAppendBounded(combined, _countof(combined), config.filename.c_str())) {
			DX12_LOG("DX12ResourcePathRejected",
				"\"kind\":\"combined_path_too_long\",\"api\":\"ResolveResourcePath\","
				"\"section\":\"%S\",\"base_len\":%zu,\"filename_len\":%zu,\"max_path\":%d",
				config.section.c_str(), base.size(), config.filename.size(), MAX_PATH);
			return L"";
		}
		return combined;
	}
	return path;
}


// ResolveResourcePathLocked was a one-line forwarder to
// ResolveResourcePath(config, gBaseDir, rootFallback). Its only call site holds
// gModLock, so it reads gBaseDir directly; the wrapper existed to name that
// contract and nothing else.


bool IsStructuredBufferType(const std::wstring &type)
{
	return !_wcsicmp(type.c_str(), L"StructuredBuffer") || !_wcsicmp(type.c_str(), L"RWStructuredBuffer") ||
		!_wcsicmp(type.c_str(), L"AppendStructuredBuffer") || !_wcsicmp(type.c_str(), L"ConsumeStructuredBuffer");
}

DX12BufferProperties ResolveModBufferLayout(const Bunny::ResourceConfig &config, size_t initialSize)
{
	DX12BufferProperties layout{};
	layout.format = ParseDx12ResourceFormat(config.format);
	const bool structured = IsStructuredBufferType(config.type);
	if (config.hasStride)
		layout.stride = config.stride;
	else if (layout.format == DXGI_FORMAT_UNKNOWN && initialSize && structured) {
		if (initialSize > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
			return layout;
		layout.stride = static_cast<UINT>(initialSize);
	}

	const UINT stride = config.hasStride || layout.format == DXGI_FORMAT_UNKNOWN
		? layout.stride : migoto::DxgiFormatSize(layout.format);
	layout.structureStride = structured ? stride : 0;
	if (config.hasByteWidth)
		layout.byteWidth = config.byteWidth;
	else if (config.hasArraySize) {
		// DX11's buffer ByteWidth is a UINT. Reject unrepresentable declarations
		// before allocating an accidental multi-GiB upload or wrapping to a smaller size.
		const UINT64 arrayBytes = UINT64{config.arraySize} * stride;
		if (!config.negativeArraySize && arrayBytes <= UINT_MAX)
			layout.byteWidth = arrayBytes;
	} else
		layout.byteWidth = initialSize;
	if (structured && stride && (stride % sizeof(UINT) ||
		stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES || layout.byteWidth % stride))
		layout.byteWidth = 0;
	// The implicit text view belongs to the initialized buffer. Keep it out of
	// descriptor overrides used to size arrays or interpret later alias assignments.
	if (config.format.empty() && config.filename.empty() && migoto::IsQuotedResourceData(config.data))
		layout.format = DXGI_FORMAT_R8_UINT;
	return layout;
}

bool ResourceConfigLooksLikeBuffer(const Bunny::ResourceConfig &config)
{
	std::wstring type = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(config.type));
	if (type.empty()) {
		if (DX12DdsTextureLoadUtils::PathLooksLikeLoadableImage(config.filename))
			return false;
		return !config.modeUav;
	}
	return type == L"buffer" ||
		IsStructuredBufferType(type) ||
		type == L"byteaddressbuffer" ||
		type == L"rwbuffer" ||
		type == L"rwbyteaddressbuffer";
}


// Legacy DX12 data accepts a single optional 0x prefix and ignores whitespace.
static bool ParseResourceHexBytes(std::wstring text, std::vector<unsigned char> &bytes)
{
	if (text.rfind(L"0x", 0) == 0 || text.rfind(L"0X", 0) == 0)
		text.erase(0, 2);
	text.erase(std::remove_if(text.begin(), text.end(), iswspace), text.end());
	if (text.empty() || text.size() % 2)
		return false;

	for (size_t i = 0; i < text.size(); i += 2) {
		wchar_t pair[] = {text[i], text[i + 1], 0};
		wchar_t *end = nullptr;
		const auto value = wcstoul(pair, &end, 16);
		if (*end) {
			bytes.clear();
			return false;
		}
		bytes.push_back(static_cast<unsigned char>(value));
	}
	return true;
}

static bool IsLegacyTypedHexBlob(std::wstring_view data, std::wstring_view declaredFormat)
{
	if (data.rfind(L"0x", 0) == 0 || data.rfind(L"0X", 0) == 0)
		return true;
	auto isHex = [](wchar_t ch) {
		return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F');
	};
	if (data.find_first_of(L" \t") == std::wstring_view::npos) {
		if (data.size() < 8 || (data.size() % 2) != 0)
			return false;
		bool hasHexAlpha = false;
		for (const wchar_t ch : data) {
			if ((ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F'))
				hasHexAlpha = true;
			else if (ch < L'0' || ch > L'9')
				return false;
		}
		return hasHexAlpha || data[0] == L'0';
	}
	// Preserve legacy space-separated 2-hex-digit byte pairs (e.g. "11 22 33 44")
	// for integer formats while keeping float/norm formats (e.g. R32_FLOAT "10 20 30 40")
	// and single scalars ("42") on the DX11 numeric parser.
	const auto fmtLower = Bunny::IniDocumentText::ToLower(std::wstring(declaredFormat));
	if (fmtLower.find(L"float") != std::wstring::npos || fmtLower.find(L"norm") != std::wstring::npos)
		return false;
	size_t pairCount = 0;
	size_t i = 0;
	while (i < data.size()) {
		while (i < data.size() && (data[i] == L' ' || data[i] == L'\t'))
			++i;
		if (i >= data.size())
			break;
		const size_t start = i;
		while (i < data.size() && data[i] != L' ' && data[i] != L'\t') {
			if (!isHex(data[i]))
				return false;
			++i;
		}
		if (i - start != 2)
			return false;
		++pairCount;
	}
	return pairCount >= 4;
}

bool LoadResourceBytes(
	const Bunny::ResourceConfig &config, const std::wstring &baseDir,
	std::vector<unsigned char> *bytes, std::wstring *path)
{
	if (!bytes)
		return false;
	bytes->clear();

	std::wstring resolvedPath = ResolveResourcePath(config, baseDir, false);
	if (resolvedPath.empty() && !config.filename.empty()) {
		// F-200 #7 reject: the configured filename could not be resolved into a
		// complete path. Fail the load instead of silently using config.data or
		// a truncated path; the reason was already logged with the section.
		if (path)
			*path = config.filename.substr(0, MAX_PATH - 1);
		DX12_LOG("DX12ResourceLoad",
			"\"status\":\"failed\",\"section\":\"%S\",\"reason\":\"path_rejected\"",
			config.section.c_str());
		return false;
	}
	if (!resolvedPath.empty()) {
		if (path)
			*path = resolvedPath;
		if (ReadFileBytes(resolvedPath.c_str(), bytes))
			return true;

		if (!config.sourceDir.empty()) {
			std::wstring fallbackPath = ResolveResourcePath(config, baseDir, true);
			if (fallbackPath != resolvedPath) {
				if (path)
					*path = fallbackPath;
				const bool fallbackOk = ReadFileBytes(fallbackPath.c_str(), bytes);
				DX12_LOG("DX12FallbackPath",
					"\"kind\":\"resource_path_root\",\"api\":\"DX12ModRuntime::LoadResourceBytes\","
					"\"section\":\"%S\",\"primary\":\"%S\",\"fallback\":\"%S\",\"success\":%s",
					config.section.c_str(), resolvedPath.c_str(), fallbackPath.c_str(),
					fallbackOk ? "true" : "false");
				return fallbackOk;
			}
		}
		return false;
	}

	if (config.data.empty())
		return false;

	const bool inlineDataAllowed = ResourceConfigLooksLikeBuffer(config) ||
		DX12DdsTextureLoadUtils::ResourceConfigLooksLikeTexture(config);
	const auto data = Bunny::IniDocumentText::Trim(config.data);
	if (migoto::IsQuotedResourceData(data)) {
		const auto format = config.format.empty() ? DXGI_FORMAT_R8_UINT : ParseDx12ResourceFormat(config.format);
		return inlineDataAllowed && migoto::ParseQuotedResourceData(data, format, *bytes);
	}

	const size_t separator = data.find_first_of(L" \t");
	const std::wstring_view first = std::wstring_view(data).substr(0, separator);
	const bool inlineFormat = separator != std::wstring::npos && first.find(L'_') != std::wstring_view::npos;
	// wcstoul also accepts a sign inside a byte pair. In a typed declaration
	// a leading sign belongs to the scalar, e.g. R32_FLOAT with data=-1.
	const bool signedValue = !config.format.empty() && data.find_first_of(L"+-") != std::wstring::npos;
	const bool allowHexBytes = config.format.empty() || IsLegacyTypedHexBlob(data, config.format);
	if (!inlineFormat && !signedValue && allowHexBytes && ParseResourceHexBytes(data, *bytes))
		return true;

	if (!inlineDataAllowed || (!inlineFormat && config.format.empty()))
		return false;
	const auto format = inlineFormat ? ParseFormatString(data.substr(0, separator).c_str(), false) :
		ParseDx12ResourceFormat(config.format);
	const auto values = std::wstring_view(data).substr(inlineFormat ? separator : 0);
	// Numeric literals are ASCII. Do not narrow a non-ASCII character into a digit.
	std::string ascii;
	ascii.reserve(values.size());
	for (const wchar_t ch : values)
		ascii.push_back(ch == L'\t' ? ' ' : ch <= 0x7f ? static_cast<char>(ch) : '?');
	std::istringstream tokens(std::move(ascii));
	const auto warn = [&](migoto::ResourceDataWarning issue, const std::string &, float) {
		DX12_LOG("DX12ResourceDataWarning", "\"section\":\"%S\",\"kind\":\"%s\"",
			config.section.c_str(), issue == migoto::ResourceDataWarning::InvalidToken ? "invalid_token" : "normalized_value");
	};
	return migoto::ParseNumericResourceData(format, tokens, *bytes, warn) && !bytes->empty();
}


bool AppendActionToCompiledPlan(
	const Bunny::CommandListAction &action,
	DX12CompiledCommandListPlan *plan)
{
	constexpr uint32_t dynamicCopyOptionMask =
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::Copy) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::CopyDesc) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::SetViewport) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::NoViewCache) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::RawView) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::ReuseUnchanged) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::ResolveMsaa);
	if (!plan || action.phase != Bunny::CommandListActionPhase::Default ||
		action.target.HasDynamicTarget() || action.sourceTarget || action.poolReference ||
		action.bufferRegion || (static_cast<uint32_t>(action.copyOptions) & dynamicCopyOptionMask))
		return false;

	auto targetNeedsDescriptorBindings = [](const Bunny::CommandListTarget &target) {
		return target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
			target.kind == Bunny::CommandListTargetKind::ShaderResource ||
			target.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
	};
	auto appendUniqueDescriptorCheckTarget = [plan](const Bunny::CommandListTarget &target) {
		for (const Bunny::CommandListTarget &existing : plan->descriptorCheckTargets) {
			if (existing.kind == target.kind &&
				existing.stage == target.stage &&
				existing.slot == target.slot) {
				return;
			}
		}
		plan->descriptorCheckTargets.push_back(target);
		plan->hasDescriptorCheckTargets = true;
	};

	switch (action.kind)
	{
	case Bunny::CommandListActionKind::HandlingSkip:
		plan->handlingSkip = true;
		{
			DX12CompiledCommandListPlan::Op op;
			op.kind = DX12CompiledCommandListPlan::Op::Kind::HandlingSkip;
			plan->ops.push_back(std::move(op));
		}
		return true;
	case Bunny::CommandListActionKind::SetIndexBuffer:
		if (action.preserveIaOnNull || MigotoIniCommandListUtils::EqualsI(action.resource, L"null"))
			return false;
		plan->indexResource = action.resource;
		{
			DX12CompiledCommandListPlan::Op op;
			op.kind = DX12CompiledCommandListPlan::Op::Kind::SetIndexBuffer;
			op.resource = action.resource;
			plan->ops.push_back(std::move(op));
		}
		return true;
	case Bunny::CommandListActionKind::SetVertexBuffer:
		if (action.preserveIaOnNull || MigotoIniCommandListUtils::EqualsI(action.resource, L"null"))
			return false;
		SetCompiledVertexResourceBinding(
			&plan->vertexResources, action.target.slot, action.resource);
		{
			DX12CompiledCommandListPlan::Op op;
			op.kind = DX12CompiledCommandListPlan::Op::Kind::SetVertexBuffer;
			op.target = action.target;
			op.resource = action.resource;
			plan->ops.push_back(std::move(op));
		}
		return true;
	case Bunny::CommandListActionKind::SetShaderResource:
	{
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::SetShaderResource;
		op.target = action.target;
		op.resource = action.resource;
		op.preserveSrvOnNull = action.preserveSrvOnNull;
		plan->ops.push_back(std::move(op));
		return true;
	}
	case Bunny::CommandListActionKind::SetConstantBuffer:
	{
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::SetConstantBuffer;
		op.target = action.target;
		op.resource = action.resource;
		op.preserveSrvOnNull = action.preserveSrvOnNull;
		plan->ops.push_back(std::move(op));
		return true;
	}
	case Bunny::CommandListActionKind::SetUnorderedAccessView:
	{
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::SetUnorderedAccessView;
		op.target = action.target;
		op.resource = action.resource;
		op.preserveSrvOnNull = action.preserveSrvOnNull;
		plan->ops.push_back(std::move(op));
		return true;
	}
	case Bunny::CommandListActionKind::DrawAutoStreamOut:
	{
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::DrawAutoStreamOut;
		plan->hasDrawAutoStreamOut = true;
		plan->ops.push_back(std::move(op));
		return true;
	}
	case Bunny::CommandListActionKind::Draw:
	case Bunny::CommandListActionKind::DrawIndexed:
	case Bunny::CommandListActionKind::DrawAuto:
	case Bunny::CommandListActionKind::DrawIndexedAuto:
	case Bunny::CommandListActionKind::DrawIndexedInstancedAuto:
	case Bunny::CommandListActionKind::DrawFromCaller:
	case Bunny::CommandListActionKind::DrawIndexedFromCaller:
	{
		if (!action.drawExpressions.empty())
			return false;
		const auto draw = DX12ModIaReplacement::DrawCall::FromAction(action, action.args);
		plan->draws.push_back(draw);
		{
			DX12CompiledCommandListPlan::Op op;
			op.kind = DX12CompiledCommandListPlan::Op::Kind::Draw;
			op.actionIndex = plan->draws.size() - 1;
			plan->ops.push_back(std::move(op));
		}
		return true;
	}
	case Bunny::CommandListActionKind::Dispatch:
	{
		if (!action.drawExpressions.empty())
			return false;
		DX12ModIaReplacement::DispatchCall dispatch;
		dispatch.groupsX = action.args[0];
		dispatch.groupsY = action.args[1];
		dispatch.groupsZ = action.args[2];
		plan->dispatches.push_back(dispatch);
		{
			DX12CompiledCommandListPlan::Op op;
			op.kind = DX12CompiledCommandListPlan::Op::Kind::Dispatch;
			op.actionIndex = plan->dispatches.size() - 1;
			plan->ops.push_back(std::move(op));
		}
		return true;
	}
	case Bunny::CommandListActionKind::CheckTextureOverride:
	{
		if (action.target.HasDynamicTarget() || action.phase != Bunny::CommandListActionPhase::Default)
			return false;
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::CheckTextureOverride;
		op.target = action.target;
		plan->ops.push_back(std::move(op));
		if (targetNeedsDescriptorBindings(action.target))
			appendUniqueDescriptorCheckTarget(action.target);
		return true;
	}
	default:
		return false;
	}
}


void AppendCompiledCommandListPlan(
	DX12CompiledCommandListPlan *dst, const DX12CompiledCommandListPlan &src)
{
	if (!dst)
		return;
	dst->handlingSkip = dst->handlingSkip || src.handlingSkip;
	dst->hasDescriptorCheckTargets =
		dst->hasDescriptorCheckTargets || src.hasDescriptorCheckTargets;
	dst->hasDrawAutoStreamOut =
		dst->hasDrawAutoStreamOut || src.hasDrawAutoStreamOut;
	if (!src.indexResource.empty())
		dst->indexResource = src.indexResource;
	for (const auto &item : src.vertexResources)
		SetCompiledVertexResourceBinding(&dst->vertexResources, item.slot, item.resource);
	for (const Bunny::CommandListTarget &target : src.descriptorCheckTargets) {
		bool exists = false;
		for (const Bunny::CommandListTarget &existing : dst->descriptorCheckTargets) {
			if (existing.kind == target.kind &&
				existing.stage == target.stage &&
				existing.slot == target.slot) {
				exists = true;
				break;
			}
		}
		if (!exists)
			dst->descriptorCheckTargets.push_back(target);
	}
	const size_t drawBase = dst->draws.size();
	const size_t dispatchBase = dst->dispatches.size();
	const size_t opBase = dst->ops.size();
	dst->draws.insert(dst->draws.end(), src.draws.begin(), src.draws.end());
	dst->dispatches.insert(dst->dispatches.end(), src.dispatches.begin(), src.dispatches.end());
	dst->ops.insert(dst->ops.end(), src.ops.begin(), src.ops.end());
	for (auto op = dst->ops.begin() + opBase; op != dst->ops.end(); ++op) {
		if (op->kind == DX12CompiledCommandListPlan::Op::Kind::Draw)
			op->actionIndex += drawBase;
		else if (op->kind == DX12CompiledCommandListPlan::Op::Kind::Dispatch)
			op->actionIndex += dispatchBase;
	}
}


bool AppendCompiledCommandListLinksPlan(
	const std::vector<std::wstring> &links,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	DX12CompiledCommandListPlan *dst)
{
	if (!dst)
		return false;
	bool appended = false;
	for (const std::wstring &link : links) {
		auto commandPlan = compiledCommandListPlans.find(link);
		if (commandPlan == compiledCommandListPlans.end() ||
		    commandPlan->second.unsupported) {
			return false;
		}
		AppendCompiledCommandListPlan(dst, commandPlan->second);
		appended = true;
	}
	return appended;
}


void AppendLegacyTextureOverrideStateToPlan(
	const Bunny::TextureOverrideConfig &config,
	DX12CompiledCommandListPlan *plan)
{
	if (!plan)
		return;

	if (config.handlingSkip) {
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::HandlingSkip;
		plan->handlingSkip = true;
		plan->ops.push_back(std::move(op));
	}

	if (!config.indexBufferResource.empty()) {
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::SetIndexBuffer;
		op.resource = config.indexBufferResource;
		plan->indexResource = config.indexBufferResource;
		plan->ops.push_back(std::move(op));
	}

	for (const auto &item : config.vertexBufferResources) {
		DX12CompiledCommandListPlan::Op op;
		op.kind = DX12CompiledCommandListPlan::Op::Kind::SetVertexBuffer;
		op.target.kind = Bunny::CommandListTargetKind::VertexBuffer;
		op.target.slot = item.first;
		op.resource = item.second;
		SetCompiledVertexResourceBinding(&plan->vertexResources, item.first, item.second);
		plan->ops.push_back(std::move(op));
	}
}



void BuildCompiledShaderOverridePlanFromParts(
	bool handlingSkip,
	const Bunny::CommandListLinks &commandLists,
	const std::vector<Bunny::CommandListAction> &actions,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	DX12CompiledShaderOverridePlan *plan,
	Bunny::ShaderDepthFilter depthFilter)
{
	if (!plan)
		return;
	*plan = DX12CompiledShaderOverridePlan();
	plan->depthFilter = depthFilter;
	plan->mainPlan.handlingSkip = handlingSkip;
	if (!commandLists.pre.empty() &&
	    !AppendCompiledCommandListLinksPlan(
			commandLists.pre, compiledCommandListPlans, &plan->mainPlan)) {
		plan->unsupported = true;
		return;
	}
	if (!commandLists.main.empty() &&
	    !AppendCompiledCommandListLinksPlan(
			commandLists.main, compiledCommandListPlans, &plan->mainPlan)) {
		plan->unsupported = true;
		return;
	}
	for (const Bunny::CommandListAction &action : actions) {
		if (action.kind == Bunny::CommandListActionKind::Run) {
			auto commandPlan = compiledCommandListPlans.find(action.commandList);
			if (action.phase != Bunny::CommandListActionPhase::Default ||
			    action.batchDraws || commandPlan == compiledCommandListPlans.end() ||
			    commandPlan->second.unsupported) {
				plan->unsupported = true;
				return;
			}
			AppendCompiledCommandListPlan(&plan->mainPlan, commandPlan->second);
			continue;
		}
		if (!AppendActionToCompiledPlan(action, &plan->mainPlan)) {
			plan->unsupported = true;
			return;
		}
	}
	if (!commandLists.post.empty()) {
		plan->hasPostCommandListPlan = true;
		plan->postCommandLists = commandLists.post;
		if (!AppendCompiledCommandListLinksPlan(
				commandLists.post, compiledCommandListPlans,
				&plan->postCommandListPlan)) {
			plan->unsupported = true;
			return;
		}
	}
}


bool CompileCommandListPlanRecursive(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, DX12CompiledCommandListPlan> *compiledPlans,
	std::unordered_set<std::wstring> *visiting,
	DX12CompiledCommandListPlan *outPlan,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr)
{
	if (!compiledPlans || !visiting || !outPlan)
		return false;

	auto cached = compiledPlans->find(name);
	if (cached != compiledPlans->end())
	{
		if (cached->second.unsupported)
			return false;
		*outPlan = cached->second;
		return true;
	}
	if (!visiting->insert(name).second)
		return false;

	auto listIt = commandLists.find(name);
	if (listIt == commandLists.end())
	{
		visiting->erase(name);
		return false;
	}

	// Inlining a limited shader, a CustomShader section (which requires CallerGraphicsScope /
	// custom pipeline state), or a runtime proxy target would bypass live resolution.
	if (listIt->second.frameLimit ||
		Bunny::DX12CustomShaderElementParser::IsCustomShaderSectionName(name) ||
		(proxyGraph && proxyGraph->destinations.contains(Bunny::IniDocumentText::ToLower(name)))) {
		(*compiledPlans)[name].unsupported = true;
		visiting->erase(name);
		return false;
	}

	DX12CompiledCommandListPlan plan;
	for (const Bunny::CommandListAction &action : listIt->second.actions)
	{
		if (action.kind == Bunny::CommandListActionKind::Run)
		{
			DX12CompiledCommandListPlan childPlan;
			if (action.batchDraws || action.phase != Bunny::CommandListActionPhase::Default || !CompileCommandListPlanRecursive(
					action.commandList, commandLists, compiledPlans, visiting, &childPlan, proxyGraph))
			{
				plan.unsupported = true;
				break;
			}
			AppendCompiledCommandListPlan(&plan, childPlan);
			continue;
		}
		if (!AppendActionToCompiledPlan(action, &plan))
		{
			plan.unsupported = true;
			break;
		}
	}

	visiting->erase(name);
	(*compiledPlans)[name] = plan;
	if (plan.unsupported)
		return false;
	*outPlan = plan;
	return true;
}


void BuildDx12CompiledCommandListPlans(
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, DX12CompiledCommandListPlan> *compiledPlans,
	const Bunny::CommandListProxyGraph *proxyGraph)
{
	if (!compiledPlans)
		return;

	compiledPlans->clear();
	for (const auto &item : commandLists)
	{
		std::unordered_set<std::wstring> visiting;
		DX12CompiledCommandListPlan plan;
		CompileCommandListPlanRecursive(
			item.first, commandLists, compiledPlans, &visiting, &plan, proxyGraph);
	}
}


void DX12PreparedComputeParameter::Assign(MigotoCommandVmUtils::State &vm,
	const Bunny::CommandListAction &action) const
{
	using Vm = MigotoCommandVmUtils;
	if (vm.localIniParams && destinationOffset / 4 >= vm.localIniParamSlots)
		return;
	const auto context = vm.Context(action.iniNamespace);
	if (!vm.localIniParams && Vm::IsLockedGlobal(context, key))
		return;
	float value;
	if (literal)
		value = *literal;
	else if (sourceOffset && vm.localIniParams)
		value = *sourceOffset / 4 < vm.localIniParamSlots ? vm.localIniParams[*sourceOffset] : 0.f;
	else if (!variable.empty())
		value = static_cast<float>(Vm::ReadCachedUserVariable(context, variable,
			qualifiedVariable.empty() ? nullptr : &qualifiedVariable, variableSlotCache));
	else {
		// Preserve invalid assignments and carry a pool binding through the write.
		vm.AssignExpression(key, action.value, action.iniNamespace);
		return;
	}
	if (vm.localIniParams)
		vm.localIniParams[destinationOffset] = value;
	else
		Vm::SetScopedGlobal(context, key, value);
}

void DX12PreparedVariableAssign::Apply(MigotoCommandVmUtils::State &vm, std::wstring_view iniNamespace) const
{
	using Vm = MigotoCommandVmUtils;
	const auto context = vm.Context(iniNamespace);
	const std::wstring *qualPtr = qualifiedName.empty() ? nullptr : &qualifiedName;
	const float value = literal ? *literal :
		static_cast<float>(Vm::ReadCachedUserVariable(
			context, rhsName, rhsQualifiedName.empty() ? nullptr : &rhsQualifiedName, rhsSlotCache));
	if (auto *local = Vm::FindLocal(context, name, qualPtr)) {
		*local = value;
		return;
	}
	Vm::SetCachedGlobal(context, name, qualPtr, lhsSlotCache, value);
}

bool DX12InterpretedTextureActionsPlan::ApplyComputeAction(MigotoCommandVmUtils::State &vm,
	size_t &index, const Bunny::CommandListAction &action) const
{
	using Kind = Bunny::CommandListActionKind;
	if (action.kind == Kind::ControlFlow && !conditions.empty() && conditions[index]) {
		DX12_PROF_STAGE_SCOPE(ModVmEvaluateBranch);
		conditions[index]->Apply(vm, action.iniNamespace, true);
		if (!vm.Active() && !inactiveBranchTargets.empty() && inactiveBranchTargets[index] > index)
			index = inactiveBranchTargets[index] - 1;
		return true;
	}
	if (action.kind == Kind::SetShaderConstant && !parameters.empty() && parameters[index]) {
		if (vm.Active())
			parameters[index]->Assign(vm, action);
		return true;
	}
	return false;
}

namespace {

struct PostBranchFrame
{
	size_t ifIdx = 0;
	bool hasPost = false;
};

} // namespace

DX12InterpretedTextureActionsPlan BuildDx12InterpretedTextureActionsPlan(
	const std::vector<Bunny::CommandListAction> &actions,
	bool computeParameters,
	const std::unordered_map<std::wstring, bool> *commandListPostRuntimeEffect,
	const std::unordered_set<std::wstring, CaseInsensitiveWStringHash, CaseInsensitiveWStringEqual> *commandListProxyDestinations)
{
	DX12InterpretedTextureActionsPlan plan;
	plan.hasDescriptorChecks = std::any_of(actions.begin(), actions.end(), [](const auto &action) {
		return action.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
			(action.target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
			 action.target.kind == Bunny::CommandListTargetKind::ShaderResource ||
			 action.target.kind == Bunny::CommandListTargetKind::UnorderedAccessView);
	});
	std::vector<size_t> branches;
	for (size_t index = 0; index < actions.size(); ++index) {
		const auto &action = actions[index];
		if (action.kind == Bunny::CommandListActionKind::VariableAssignment) {
			std::wstring lhs = Bunny::IniDocumentText::Trim(action.key);
			if (lhs.size() > 4 && !_wcsnicmp(lhs.c_str(), L"pre ", 4))
				lhs = Bunny::IniDocumentText::Trim(lhs.substr(4));
			lhs = Bunny::IniDocumentText::ToLower(lhs);
			if (lhs.size() > 1 && lhs.front() == L'$' && lhs.find(L'[') == std::wstring::npos &&
				migoto::ValidScalarVariableName(lhs)) {
				DX12PreparedVariableAssign prepared;
				prepared.name = lhs;
				if (lhs[1] != L'\\' && !action.iniNamespace.empty())
					prepared.qualifiedName = migoto::NamespacedVariable(prepared.name, action.iniNamespace);
				const std::wstring rhs = Bunny::IniDocumentText::Trim(action.value);
				float number = 0.f;
				size_t length = 0;
				bool compiledRhs = false;
				if (rhs.empty()) {
					prepared.literal = 0.f;
					compiledRhs = true;
				} else if (rhs.size() > 1 && rhs.front() == L'$' && rhs.find(L'[') == std::wstring::npos &&
					migoto::VariableTokenEnd(rhs, 1, true) == rhs.size()) {
					prepared.rhsName = Bunny::IniDocumentText::ToLower(rhs);
					if (rhs[1] != L'\\' && !action.iniNamespace.empty())
						prepared.rhsQualifiedName = migoto::NamespacedVariable(prepared.rhsName, action.iniNamespace);
					compiledRhs = true;
				} else {
					const size_t start = (rhs.front() == L'-' || rhs.front() == L'+') ? 1 : 0;
					const auto magnitude = std::wstring_view(rhs).substr(start);
					if (!magnitude.empty() && (iswdigit(magnitude.front()) || magnitude.front() == L'.') &&
						migoto::ReadExpressionNumber(magnitude, number, length, true) && length == magnitude.size()) {
						prepared.literal = rhs.front() == L'-' ? -number : number;
						compiledRhs = true;
					}
				}
				if (compiledRhs) {
					if (plan.assignments.empty())
						plan.assignments.resize(actions.size());
					plan.assignments[index] = std::move(prepared);
				}
			}
		}
		if (action.kind == Bunny::CommandListActionKind::SetShaderConstant) {
			DX12PreparedComputeParameter parameter;
			parameter.key = MigotoCommandVmUtils::NormalizeVariableName(action.key);
			migoto::IniParameterName reg{};
			const auto offsetOf = [](migoto::IniParameterName p) {
				return size_t(p.index) * 4 + std::wstring_view(L"xyzw").find(p.component);
			};
			if (migoto::ParseIniParameterName(parameter.key.c_str(), reg)) {
				parameter.destinationOffset = offsetOf(reg);
				const auto rhs = Bunny::IniDocumentText::Trim(action.value);
				float number;
				size_t length = 0;
				if (rhs.empty())
					parameter.literal = 0.f;
				else if (rhs.size() > 1 && rhs.front() == L'$' && migoto::VariableTokenEnd(rhs, 1, true) == rhs.size()) {
					parameter.variable = Bunny::IniDocumentText::ToLower(rhs);
					if (rhs[1] != L'\\' && !action.iniNamespace.empty())
						parameter.qualifiedVariable = migoto::NamespacedVariable(parameter.variable, action.iniNamespace);
				} else if (rhs.find_first_not_of(L"0123456789", 1) == std::wstring::npos &&
						migoto::ParseIniParameterName(rhs.c_str(), reg)) {
					parameter.sourceOffset = offsetOf(reg);
					parameter.variable = MigotoCommandVmUtils::NormalizeVariableName(rhs);
				} else {
					const size_t start = rhs.front() == L'-' || rhs.front() == L'+' ? 1 : 0;
					const auto magnitude = std::wstring_view(rhs).substr(start);
					if (!magnitude.empty() && (iswdigit(magnitude.front()) || magnitude.front() == L'.') &&
							migoto::ReadExpressionNumber(magnitude, number, length, true) && length == magnitude.size())
						parameter.literal = rhs.front() == L'-' ? -number : number;
				}
				if (plan.parameters.empty())
					plan.parameters.resize(actions.size());
				plan.parameters[index] = std::move(parameter);
			}
		}
		if (action.kind == Bunny::CommandListActionKind::ResourceAssignment && !action.preparedResourceReference) {
			const auto value = Bunny::IniDocumentText::Trim(action.value);
			const bool reuse = !_wcsicmp(value.c_str(), L"sample ib typed reuse");
			const bool typed = reuse || !_wcsicmp(value.c_str(), L"sample ib typed");
			if (typed || !_wcsicmp(value.c_str(), L"sample ib")) {
				if (plan.indexSamples.empty())
					plan.indexSamples.resize(actions.size());
				plan.indexSamples[index] = DX12PreparedIndexSample{
					Bunny::IniDocumentText::Trim(action.resource), typed, reuse};
			}
		}
		if (action.kind != Bunny::CommandListActionKind::ControlFlow)
			continue;
		if (plan.conditions.empty())
			plan.conditions.resize(actions.size());
		plan.conditions[index] = DX12RecordingCondition::Compile(
			action.rawLine.empty() ? action.key : action.rawLine, action.iniNamespace);
		const std::wstring line = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(
			action.rawLine.empty() ? action.key : action.rawLine));
		if (plan.conditionExpressions.empty())
			plan.conditionExpressions.resize(actions.size());
		if (line.starts_with(L"if "))
			plan.conditionExpressions[index] = line.substr(3);
		else if (line.starts_with(L"elif "))
			plan.conditionExpressions[index] = line.substr(5);
		else if (line.starts_with(L"else if "))
			plan.conditionExpressions[index] = line.substr(8);
		if (line.starts_with(L"if ")) {
			if (plan.inactiveBranchTargets.empty())
				plan.inactiveBranchTargets.resize(actions.size());
			branches.push_back(index);
			continue;
		}
		const bool end = line == L"endif";
		if (branches.empty() || (!end && line != L"else" &&
				!line.starts_with(L"elif ") && !line.starts_with(L"else if "))) {
			plan.inactiveBranchTargets.clear();
			return plan;
		}
		plan.inactiveBranchTargets[branches.back()] = index;
		if (end)
			branches.pop_back();
		else
			branches.back() = index;
	}
	if (!branches.empty())
		plan.inactiveBranchTargets.clear();

	// Compute postSkipTargets & hasPostEligibleActions: for any balanced `if ... endif` block
	// containing zero post-eligible actions, postOnly pass can jump straight past the entire block;
	// when the entire list has zero post-eligible actions, the caller can skip postOnly pass completely.
	auto isPostEligible = [&](const Bunny::CommandListAction &action) {
		using Kind = Bunny::CommandListActionKind;
		using Phase = Bunny::CommandListActionPhase;
		if (action.kind == Kind::ControlFlow)
			return false;
		if (action.kind == Kind::PostVariableAssignment)
			return true;
		if (action.kind == Kind::HandlingAbort || action.kind == Kind::CheckTextureOverride ||
			action.kind == Kind::SetCommandListProxy)
			return action.phase != Phase::PreOnly;
		if (action.kind == Kind::Run) {
			if (Bunny::IsCustomShaderName(action.commandList))
				return action.phase == Phase::PostOnly;
			if (action.phase == Phase::PreOnly)
				return false;
			if (action.phase == Phase::PostOnly)
				return true;
			if (commandListProxyDestinations &&
				commandListProxyDestinations->contains(std::wstring_view(action.commandList)))
				return true;
			if (commandListPostRuntimeEffect && !commandListPostRuntimeEffect->empty()) {
				const auto it = commandListPostRuntimeEffect->find(action.commandList);
				return it != commandListPostRuntimeEffect->end() && it->second;
			}
			return true;
		}
		return action.phase == Phase::PostOnly;
	};
	bool anyPostEligible = false;
	if (!plan.inactiveBranchTargets.empty()) {
		std::vector<PostBranchFrame> postStack;
		bool anyPostSkip = false;
		std::vector<size_t> skipTargets(actions.size(), 0);
		for (size_t idx = 0; idx < actions.size(); ++idx) {
			const auto &action = actions[idx];
			if (action.kind == Bunny::CommandListActionKind::ControlFlow) {
				const std::wstring_view trimmed = MigotoIniCommandListUtils::TrimView(
					action.rawLine.empty() ? std::wstring_view(action.key) : std::wstring_view(action.rawLine));
				if (MigotoIniCommandListUtils::StartsWithI(trimmed, L"if ")) {
					postStack.push_back({idx, false});
				} else if (MigotoIniCommandListUtils::EqualsI(trimmed, L"endif") && !postStack.empty()) {
					const auto frame = postStack.back();
					postStack.pop_back();
					if (!frame.hasPost) {
						skipTargets[frame.ifIdx] = idx + 1;
						anyPostSkip = true;
					} else if (!postStack.empty()) {
						postStack.back().hasPost = true;
					}
				}
			} else if (isPostEligible(action)) {
				anyPostEligible = true;
				if (!postStack.empty())
					postStack.back().hasPost = true;
			}
		}
		if (anyPostSkip && postStack.empty())
			plan.postSkipTargets = std::move(skipTargets);
		if (!postStack.empty())
			anyPostEligible = true;
	} else {
		for (const auto &action : actions) {
			if (isPostEligible(action)) {
				anyPostEligible = true;
				break;
			}
		}
	}
	plan.hasPostEligibleActions = anyPostEligible;

	// Build top-level pure global variable segments (>= 8 actions) for pre-pass caching (e.g. merged [Present]).
	if (!computeParameters && !actions.empty() && !plan.conditions.empty() && !plan.assignments.empty()) {
		using Kind = Bunny::CommandListActionKind;
		using Phase = Bunny::CommandListActionPhase;
		std::unordered_set<std::wstring> localNames;
		for (const auto &action : actions) {
			if (action.kind != Kind::LocalVariableAssignment)
				continue;
			std::wstring lhs = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(action.key));
			if (lhs.size() > 6 && lhs.starts_with(L"local "))
				lhs = Bunny::IniDocumentText::Trim(lhs.substr(6));
			if (!lhs.empty() && lhs.front() == L'$') {
				localNames.insert(lhs);
				if (lhs.size() > 1 && lhs[1] != L'\\' && !action.iniNamespace.empty())
					localNames.insert(migoto::NamespacedVariable(lhs, action.iniNamespace));
			}
		}
		auto collectPureCondVars = [&](const Bunny::CommandListAction &action,
			std::vector<DX12InterpretedTextureActionsPlan::PureVarRef> &reads) -> bool {
			const std::wstring trimmed = Bunny::IniDocumentText::Trim(
				action.rawLine.empty() ? action.key : action.rawLine);
			const std::wstring lower = Bunny::IniDocumentText::ToLower(trimmed);
			if (lower == L"else" || lower == L"endif")
				return true;
			std::wstring_view expr;
			if (lower.starts_with(L"if "))
				expr = std::wstring_view(trimmed).substr(3);
			else if (lower.starts_with(L"elif "))
				expr = std::wstring_view(trimmed).substr(5);
			else if (lower.starts_with(L"else if "))
				expr = std::wstring_view(trimmed).substr(8);
			else
				return false;
			if (expr.find(L"->") != std::wstring_view::npos || expr.find(L'[') != std::wstring_view::npos ||
				expr.find(L'@') != std::wstring_view::npos)
				return false;
			size_t pos = 0;
			while (pos < expr.size()) {
				const wchar_t ch = expr[pos];
				if (iswspace(ch) || ch == L'(' || ch == L')' || ch == L'&' || ch == L'|' ||
					ch == L'=' || ch == L'!' || ch == L'<' || ch == L'>' || ch == L'+' ||
					ch == L'-' || ch == L'*' || ch == L'/' || ch == L'%' || ch == L',') {
					++pos;
					continue;
				}
				if (iswdigit(ch) || ch == L'.') {
					float num = 0.f;
					size_t len = 0;
					if (!migoto::ReadExpressionNumber(expr.substr(pos), num, len, true) || len == 0)
						return false;
					pos += len;
					continue;
				}
				if (ch == L'$') {
					const size_t end = migoto::VariableTokenEnd(expr, pos + 1, true);
					if (end <= pos + 1)
						return false;
					std::wstring vname = Bunny::IniDocumentText::ToLower(std::wstring(expr.substr(pos, end - pos)));
					std::wstring qual;
					if (vname.size() > 1 && vname[1] != L'\\' && !action.iniNamespace.empty())
						qual = migoto::NamespacedVariable(vname, action.iniNamespace);
					if (localNames.contains(vname) || (!qual.empty() && localNames.contains(qual)))
						return false;
					reads.push_back({std::move(vname), std::move(qual)});
					pos = end;
					continue;
				}
				return false;
			}
			return true;
		};
		bool spanOpen = false;
		size_t spanStart = 0;
		size_t spanEnd = 0;
		std::vector<DX12InterpretedTextureActionsPlan::PureVarRef> spanReads;
		std::vector<DX12InterpretedTextureActionsPlan::PureVarRef> spanWrites;
		auto flushSpan = [&]() {
			if (spanOpen && spanEnd - spanStart >= 8 && !spanWrites.empty()) {
				DX12InterpretedTextureActionsPlan::PureVarSegment seg;
				seg.startIndex = spanStart;
				seg.endIndex = spanEnd;
				seg.readVars = std::move(spanReads);
				seg.writeVars = std::move(spanWrites);
				plan.pureSegments.push_back(std::move(seg));
			}
			spanOpen = false;
			spanReads.clear();
			spanWrites.clear();
		};
		size_t i = 0;
		while (i < actions.size()) {
			size_t unitStart = i;
			size_t unitEnd = i + 1;
			if (actions[i].kind == Kind::ControlFlow) {
				const std::wstring lower = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(
					actions[i].rawLine.empty() ? actions[i].key : actions[i].rawLine));
				if (lower.starts_with(L"if ")) {
					int depth = 1;
					size_t j = i + 1;
					while (j < actions.size() && depth > 0) {
						if (actions[j].kind == Kind::ControlFlow) {
							const std::wstring lj = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(
								actions[j].rawLine.empty() ? actions[j].key : actions[j].rawLine));
							if (lj.starts_with(L"if "))
								++depth;
							else if (lj == L"endif")
								--depth;
						}
						++j;
					}
					if (depth != 0) {
						flushSpan();
						break;
					}
					unitEnd = j;
				} else {
					flushSpan();
					i = unitEnd;
					continue;
				}
			}
			bool unitPure = true;
			std::vector<DX12InterpretedTextureActionsPlan::PureVarRef> unitReads;
			std::vector<DX12InterpretedTextureActionsPlan::PureVarRef> unitWrites;
			for (size_t k = unitStart; k < unitEnd; ++k) {
				const auto &act = actions[k];
				if (act.branchLocalSlot != 0) {
					unitPure = false;
					break;
				}
				if (act.kind == Kind::ControlFlow) {
					const std::wstring lowerCtrl = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(
						act.rawLine.empty() ? act.key : act.rawLine));
					const bool isCondExpr = (lowerCtrl != L"else" && lowerCtrl != L"endif");
					if ((isCondExpr && (k >= plan.conditions.size() || !plan.conditions[k] ||
						!plan.conditions[k]->HasTypedExpression())) ||
						!collectPureCondVars(act, unitReads)) {
						unitPure = false;
						break;
					}
				} else if (act.kind == Kind::VariableAssignment && act.phase != Phase::PostOnly) {
					if (k >= plan.assignments.size() || !plan.assignments[k]) {
						unitPure = false;
						break;
					}
					const auto &assign = *plan.assignments[k];
					if (localNames.contains(assign.name) ||
						(!assign.qualifiedName.empty() && localNames.contains(assign.qualifiedName))) {
						unitPure = false;
						break;
					}
					unitWrites.push_back({assign.name, assign.qualifiedName});
					if (!assign.literal) {
						if (assign.rhsName.empty() || localNames.contains(assign.rhsName) ||
							(!assign.rhsQualifiedName.empty() && localNames.contains(assign.rhsQualifiedName))) {
							unitPure = false;
							break;
						}
						unitReads.push_back({assign.rhsName, assign.rhsQualifiedName});
					}
				} else {
					unitPure = false;
					break;
				}
			}
			if (unitPure) {
				if (!spanOpen) {
					spanOpen = true;
					spanStart = unitStart;
				}
				spanEnd = unitEnd;
				spanReads.insert(spanReads.end(), std::make_move_iterator(unitReads.begin()), std::make_move_iterator(unitReads.end()));
				spanWrites.insert(spanWrites.end(), std::make_move_iterator(unitWrites.begin()), std::make_move_iterator(unitWrites.end()));
			} else {
				flushSpan();
			}
			i = unitEnd;
		}
		flushSpan();
	}
	return plan;
}


void BuildDx12CompiledTextureOverridePlans(
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, uint32_t> &textureOverrideSectionIds,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	std::unordered_map<uint32_t, DX12CompiledTextureOverridePlan> *compiledPlans)
{
	if (!compiledPlans)
		return;

	compiledPlans->clear();
	for (const auto &bucket : textureOverrides)
	{
		for (const Bunny::TextureOverrideConfig &config : bucket.second)
		{
			auto sectionIdIt = textureOverrideSectionIds.find(config.section);
			if (sectionIdIt == textureOverrideSectionIds.end() || !sectionIdIt->second)
				continue;

			DX12CompiledTextureOverridePlan plan;
			plan.hash = config.hash;
			plan.sectionId = sectionIdIt->second;
			if (!config.commandLists.pre.empty()) {
				plan.hasPreCommandListPlan = true;
				if (!AppendCompiledCommandListLinksPlan(
						config.commandLists.pre,
						compiledCommandListPlans,
						&plan.preCommandListPlan)) {
					plan.hasUnsupportedCommandActions = true;
				}
			}

			const bool hasMainRuntimeWork =
				!config.actions.empty() ||
				!config.commandLists.main.empty();
			if (!hasMainRuntimeWork) {
				plan.handlingSkip = config.handlingSkip;
				plan.indexResource = config.indexBufferResource;
				plan.vertexResources =
					CompileVertexResourceBindings(config.vertexBufferResources);
			} else {
				plan.hasMainActionPlan = true;
				if (config.actions.empty()) {
					AppendLegacyTextureOverrideStateToPlan(config, &plan.mainActionPlan);
				} else {
					for (const Bunny::CommandListAction &action : config.actions) {
						switch (action.kind) {
						case Bunny::CommandListActionKind::Run: {
							auto commandPlan = compiledCommandListPlans.find(action.commandList);
							if (action.batchDraws || action.phase != Bunny::CommandListActionPhase::Default ||
								commandPlan == compiledCommandListPlans.end() ||
								commandPlan->second.unsupported) {
								plan.hasUnsupportedCommandActions = true;
								break;
							}
							AppendCompiledCommandListPlan(
								&plan.mainActionPlan, commandPlan->second);
							if (!Bunny::IsCustomShaderName(action.commandList)) {
								for (const auto &op : commandPlan->second.ops) {
									if (op.kind != DX12CompiledCommandListPlan::Op::Kind::CheckTextureOverride)
										continue;
									plan.postCommandListPlan.ops.push_back(op);
									plan.hasPostCommandListPlan = true;
									if (op.target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
										op.target.kind == Bunny::CommandListTargetKind::ShaderResource ||
										op.target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
										const bool dup = std::any_of(
											plan.postCommandListPlan.descriptorCheckTargets.begin(),
											plan.postCommandListPlan.descriptorCheckTargets.end(),
											[&](const Bunny::CommandListTarget &e) {
												return e.kind == op.target.kind && e.stage == op.target.stage && e.slot == op.target.slot;
											});
										if (!dup) {
											plan.postCommandListPlan.descriptorCheckTargets.push_back(op.target);
											plan.postCommandListPlan.hasDescriptorCheckTargets = true;
										}
									}
								}
							}
							break;
						}
						case Bunny::CommandListActionKind::CheckTextureOverride:
							if (!AppendActionToCompiledPlan(action, &plan.mainActionPlan)) {
								plan.hasUnsupportedCommandActions = true;
							} else {
								AppendActionToCompiledPlan(action, &plan.postCommandListPlan);
								plan.hasPostCommandListPlan = true;
							}
							break;
						default:
							if (!AppendActionToCompiledPlan(action, &plan.mainActionPlan))
								plan.hasUnsupportedCommandActions = true;
							break;
						}

						if (plan.hasUnsupportedCommandActions)
							break;
					}
				}

				if (!plan.hasUnsupportedCommandActions &&
				    !config.commandLists.main.empty() &&
				    !AppendCompiledCommandListLinksPlan(
						config.commandLists.main,
						compiledCommandListPlans,
						&plan.mainActionPlan)) {
					plan.hasUnsupportedCommandActions = true;
				}

				if (!plan.hasUnsupportedCommandActions) {
					plan.handlingSkip = plan.mainActionPlan.handlingSkip;
					plan.indexResource = plan.mainActionPlan.indexResource;
					plan.vertexResources = plan.mainActionPlan.vertexResources;
					plan.draws = plan.mainActionPlan.draws;
					plan.dispatches = plan.mainActionPlan.dispatches;
				} else {
					plan.hasMainActionPlan = false;
				}
			}

			if (!plan.hasUnsupportedCommandActions &&
			    !config.commandLists.post.empty()) {
				plan.hasPostCommandListPlan = true;
				if (!AppendCompiledCommandListLinksPlan(
						config.commandLists.post,
						compiledCommandListPlans,
						&plan.postCommandListPlan)) {
					plan.hasUnsupportedCommandActions = true;
				}
			}

			if (plan.hasUnsupportedCommandActions && !config.actions.empty()) {
				plan.interpretedActions = BuildDx12InterpretedTextureActionsPlan(config.actions);
				DX12_LOG("DX12DrawModSection", "\"sectionId\":%u,\"section\":\"%S\",\"actions\":%zu",
					plan.sectionId, config.section.c_str(), config.actions.size());
			}
			(*compiledPlans)[sectionIdIt->second] = std::move(plan);
		}
	}
}


void BuildDx12CompiledShaderOverridePlans(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::ShaderRegexMap &shaderRegexes,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	std::unordered_map<std::wstring, DX12CompiledShaderOverridePlan> *compiledPlans)
{
	if (!compiledPlans)
		return;
	compiledPlans->clear();
	for (const auto &item : shaderOverrides) {
		DX12CompiledShaderOverridePlan plan;
		BuildCompiledShaderOverridePlanFromParts(
			item.second.handlingSkip,
			item.second.commandLists,
			item.second.actions,
			compiledCommandListPlans,
			&plan,
			item.second.depthFilter);
		plan.shaderHash = item.first;
		(*compiledPlans)[item.second.section] = std::move(plan);
	}
	for (const auto &item : shaderRegexes) {
		DX12CompiledShaderOverridePlan plan;
		BuildCompiledShaderOverridePlanFromParts(
			item.second.handlingSkip,
			item.second.commandLists,
			item.second.actions,
			compiledCommandListPlans,
			&plan);
		(*compiledPlans)[item.second.section] = std::move(plan);
	}
}

struct DX12ReloadShaderFixCandidate
{
	std::wstring stageW;
	std::string stageA;
	UINT64 hash = 0;
	std::wstring stem;
	std::string overrideModel;
};

struct DX12ReloadFixCompilerLog {
	template<class... Args> static void Debug(const char *format, Args... args) { DX12_LOG_TEXT(format, args...); }
	template<class... Args> static void Info(const char *format, Args... args) { DX12_LOG_TEXT(format, args...); }
	template<class... Args> static void Warning(const char *format, Args... args) { DX12_LOG_TEXT(format, args...); }
};

bool DX12ModReloadShaderFixesOnly(bool quietStatus)
{
	if (!quietStatus)
		DX12OverlayStatusState::ClearNoticesOncePerFrame();

	std::vector<DX12ReloadShaderFixCandidate> candidates;
	std::vector<std::wstring> conflicts;
	std::error_code scanErr;
	DX12ShaderFixOptions fixOpts{};
	UINT64 gen = 0;
	bool hasAnyShaderFix = false;

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	if (gShaderFixIndex.directory.empty()) {
		ReleaseSRWLockExclusive(&gModLock);
		if (!quietStatus)
			DX12OverlayStatusState::SetWarning(L"Reload ShaderFixes skipped: override_directory is empty");
		return false;
	}
	for (auto &stage : gShaderFixIndex.hashes)
		stage.clear();
	for (auto &stage : gShaderFixIndex.hlslHashes)
		stage.clear();
	for (auto &stage : gShaderFixIndex.asmHashes)
		stage.clear();
	gShaderFixIndex.scanError.clear();
	gShaderFixIndex.Scan();
	++gShaderFixGeneration;
	InterlockedIncrement64(
		reinterpret_cast<volatile LONG64 *>(&gShaderOverrideNegativeCacheGeneration));
	for (auto &item : gPsoRecords) {
		gShaderFixIndex.PrepareReload(item.second.previousReplacement, item.second.replacement, true);
		item.second.replacementNoopGeneration = 0;
	}
	hasAnyShaderFix = gShaderFixIndex.HasCandidates();
	const bool hasRegexFixes = !gShaderRegexes.empty();
	gHasShaderFixCandidates.store(hasRegexFixes || hasAnyShaderFix, std::memory_order_release);
	if (hasAnyShaderFix)
		DX12HotPathState::augmentedRootActive.store(true, std::memory_order_release);
	gen = gShaderFixGeneration;
	scanErr = gShaderFixIndex.scanError;
	conflicts = gShaderFixIndex.conflictWarnings;
	fixOpts.cacheShaders = gShaderFixIndex.cacheShaders;
	fixOpts.assembleSignatureComments = gShaderFixIndex.assembleSignatureComments;
	fixOpts.includeMode = gShaderFixIndex.includeMode;
	fixOpts.generation = gen;
	fixOpts.exportFixed = gShaderFixIndex.exportFixed;
	fixOpts.cacheDirectory = gShaderFixIndex.cacheDirectory.native();
	const std::filesystem::path fixDir = gShaderFixIndex.directory;
	for (size_t s = 0; s < gShaderFixIndex.hashes.size(); ++s) {
		const wchar_t *stageW = DX12ShaderFixIndex::StageName(s);
		std::string stageA;
		for (const wchar_t *p = stageW; *p; ++p)
			stageA.push_back(static_cast<char>(*p));
		for (UINT64 h : gShaderFixIndex.hashes[s]) {
			wchar_t stemName[48];
			swprintf_s(stemName, L"%016llx-%ls", static_cast<unsigned long long>(h), stageW);
			DX12ReloadShaderFixCandidate cand;
			cand.stageW = stageW;
			cand.stageA = stageA;
			cand.hash = h;
			cand.stem = (fixDir / stemName).native();
			if (const auto ovIt = gShaderOverrides.find(h); ovIt != gShaderOverrides.end() && !ovIt->second.model.empty())
				cand.overrideModel = ovIt->second.model;
			candidates.push_back(std::move(cand));
		}
	}
	ReleaseSRWLockExclusive(&gModLock);

	DX12HuntClearShaderInfoCache();
	DX12HotPathState::Update();
	DX12CommandListRuntime::BumpTrackingGeneration();

	size_t compileErrors = 0;
	if (scanErr) {
		DX12OverlayStatusState::SetError(L"Reload ShaderFixes failed to scan override_directory");
		++compileErrors;
	}
	for (const std::wstring &w : conflicts)
		DX12OverlayStatusState::SetWarning(w.c_str());

	// Eagerly compile-validate ShaderFixes so syntax/assembly errors surface
	// immediately on F10/reload_fixes instead of waiting for a later draw.
	for (const DX12ReloadShaderFixCandidate &cand : candidates) {
		const std::vector<uint8_t> origBytes = DX12CopyOriginalShaderBytecode(cand.stageA.c_str(), cand.hash);
		if (!origBytes.empty()) {
			DX12ShaderFixFile fixFile;
			fixFile.stem = cand.stem;
			fixFile.model = cand.overrideModel;
			fixFile.hash = cand.hash;
			D3D12_SHADER_BYTECODE origBc{ origBytes.data(), origBytes.size() };
			std::shared_ptr<const DX12FixedShader> selected;
			DX12ReadShaderFix(fixFile, fixOpts, origBc, selected);
			if (!selected)
				++compileErrors;
		} else {
			// Shader not yet observed in a PSO: still eagerly compile-check _replace.txt HLSL.
			const std::wstring hlslPath = cand.stem + L"_replace.txt";
			if (GetFileAttributesW(hlslPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
				FILE *f = _wfsopen(hlslPath.c_str(), L"rb", _SH_DENYNO);
				if (f) {
					fseek(f, 0, SEEK_END);
					const long sz = ftell(f);
					fseek(f, 0, SEEK_SET);
					std::string src;
					if (sz > 0) {
						src.resize(static_cast<size_t>(sz));
						if (fread(src.data(), 1, src.size(), f) != src.size())
							src.clear();
					}
					fclose(f);
					if (!src.empty()) {
						const std::string targetModel = !cand.overrideModel.empty() ?
							cand.overrideModel : (cand.stageA + "_5_0");
						Microsoft::WRL::ComPtr<ID3DBlob> blob, errBlob;
						const HRESULT hr = migoto::CompileShaderWithUnicodePath<DX12ReloadFixCompilerLog>(
							src.data(), src.size(), hlslPath.c_str(), nullptr,
							"main", targetModel.c_str(), D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
							&blob, &errBlob, fixOpts.includeMode);
						if (FAILED(hr) || !blob) {
							++compileErrors;
							std::wstring msg = L"ShaderFix compile error in " +
								std::filesystem::path(hlslPath).filename().native();
							if (errBlob && errBlob->GetBufferSize() > 1) {
								const char *ep = static_cast<const char *>(errBlob->GetBufferPointer());
								const size_t elen = (std::min)(errBlob->GetBufferSize(), size_t{ 240 });
								msg += L": ";
								for (size_t i = 0; i < elen && ep[i]; ++i) {
									const char c = ep[i];
									msg.push_back(c == '\r' || c == '\n' ? L' ' : static_cast<wchar_t>(static_cast<unsigned char>(c)));
								}
							}
							DX12OverlayStatusState::SetError(msg.c_str());
							DX12_LOG("DX12ModReloadShaderFixesError", "\"file\":\"%S\",\"model\":\"%s\",\"hr\":\"0x%lx\"",
								hlslPath.c_str(), targetModel.c_str(), hr);
						}
					}
				}
			}
		}
	}

	DX12_LOG("DX12ModReloadShaderFixes", "\"status\":\"%s\",\"generation\":%llu,\"hasFixes\":%s,\"errors\":%zu",
		compileErrors ? "errors" : "ok",
		static_cast<unsigned long long>(gen),
		hasAnyShaderFix ? "true" : "false",
		compileErrors);
	if (!quietStatus) {
		if (compileErrors > 0) {
			wchar_t errBuf[128];
			swprintf_s(errBuf, L"Reloaded ShaderFixes with %zu compile error(s)", compileErrors);
			DX12OverlayStatusState::SetError(errBuf);
#ifndef PROJECTBUNNY_DX12_AUDIT
			Beep(200, 150);
#endif
		} else {
			DX12OverlayStatusState::SetTemporary(L"Reloaded ShaderFixes", 2000);
		}
	}
	return compileErrors == 0;
}

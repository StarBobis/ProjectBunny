#pragma once

#include "DX12CpuCommandLists.h"

#include "MigotoCommandVmUtils.hpp"

#include <functional>

// [Constants] replay and the persist registry that backs d3dx_user.ini.
//
// Compile the merged INI and initialize a private variable store before
// publishing a new configuration generation.
// DX11 reference: CommandList.cpp's CommandListVariable/VariableFlags::PERSIST
// plus ParseConstantsSection() and SavePersistentSettings() in IniHandler.cpp.

namespace Bunny {

namespace {
struct DX12ConstantsVmEvalContext
{
	const ResourceMap *resources = nullptr;
	const ResourceFilterMap *filters = nullptr;
	const FileTexturePoolMap *pools = nullptr;
};
} // namespace

class DX12ConstantsVmUtils
{
public:
	using Vm = MigotoCommandVmUtils;

	static const ResourceConfig *DeclaredResource(const void *context, const std::wstring &name, std::wstring_view ns)
	{
		if (!context)
			return nullptr;
		const auto *eval = static_cast<const DX12ConstantsVmEvalContext *>(context);
		if (!eval->resources)
			return nullptr;
		const auto &resources = *eval->resources;
		const auto scoped = MigotoCommandListParserText::ResolveResourceReference(name, std::wstring(ns));
		for (const auto *key : {&scoped, &name}) {
			const auto found = std::ranges::find_if(resources, [&](const auto &item) { return !_wcsicmp(item.first.c_str(), key->c_str()); });
			if (found != resources.end())
				return &found->second;
		}
		return nullptr;
	}

	static std::optional<float> EvaluateConstantsResourceProperty(
		const void *context, const std::wstring &name, std::wstring_view ns, migoto::ResourceProperty property)
	{
		const auto *resource = DeclaredResource(context, name, ns);
		if (!resource)
			return {};
		const uint32_t fmtRaw = resource->format.empty() ? UINT32_MAX :
			ParseFormatString(IniDocumentText::Trim(resource->format).c_str(), true);
		const DXGI_FORMAT fmt = fmtRaw == UINT32_MAX ? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(fmtRaw);
		switch (property) {
		case migoto::ResourceProperty::MatchFormat:
			return resource->matchFormat == UINT32_MAX ? -1.f : static_cast<float>(resource->matchFormat);
		case migoto::ResourceProperty::Width:
			return resource->textureWidth != UINT32_MAX ?
				static_cast<float>(static_cast<int32_t>(resource->textureWidth)) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
		case migoto::ResourceProperty::Height:
			return resource->textureHeight != UINT32_MAX ?
				static_cast<float>(static_cast<int32_t>(resource->textureHeight)) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
		case migoto::ResourceProperty::ArraySize:
			return resource->hasArraySize ?
				static_cast<float>(static_cast<int32_t>(resource->arraySize)) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
		case migoto::ResourceProperty::MipLevels:
			return resource->textureMipLevels != UINT32_MAX ?
				static_cast<float>(static_cast<int32_t>(resource->textureMipLevels)) : ResourcePropertyResult::RESOURCE_NOT_FOUND;
		case migoto::ResourceProperty::ByteSize:
			if (resource->hasByteWidth)
				return static_cast<float>(resource->byteWidth);
			if (resource->hasArraySize && !resource->negativeArraySize) {
				const uint32_t elemStride = resource->hasStride && resource->stride > 0 ? resource->stride :
					(fmt != DXGI_FORMAT_UNKNOWN ? migoto::DxgiFormatSize(fmt) : 0u);
				if (elemStride > 0)
					return static_cast<float>(UINT64(resource->arraySize) * elemStride);
			}
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		case migoto::ResourceProperty::Stride: {
			const uint32_t s = ResourcePropertyResult::DeclaredStride(
				resource->hasStride ? resource->stride : UINT32_MAX, fmt);
			return s == UINT32_MAX ? ResourcePropertyResult::RESOURCE_NOT_FOUND : static_cast<float>(static_cast<int32_t>(s));
		}
		case migoto::ResourceProperty::Format:
			return fmt == DXGI_FORMAT_UNKNOWN ? ResourcePropertyResult::RESOURCE_NOT_FOUND : static_cast<float>(fmt);
		case migoto::ResourceProperty::BindFlags:
			return static_cast<float>(resource->bindFlagsMask);
		case migoto::ResourceProperty::Identity:
			return migoto::EncodePointerIdentity(resource);
		case migoto::ResourceProperty::SourceStride:
			return 0.0f;
		default:
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		}
	}

	static float EvaluateConstantsTargetIdentity(
		const void *context, std::wstring_view targetName, std::wstring_view ns)
	{
		if (!context || targetName.empty())
			return 0.0f;
		const auto *eval = static_cast<const DX12ConstantsVmEvalContext *>(context);
		const std::wstring name(targetName);
		if (MigotoIniCommandListUtils::StartsWithI(name, L"Resource")) {
			const auto *resource = DeclaredResource(context, name, ns);
			return resource ? migoto::EncodePointerIdentity(resource) : 0.0f;
		}
		if (MigotoIniCommandListUtils::StartsWithI(name, L"Filter") && eval->filters) {
			if (const auto filter = FindResourceFilterInMap(*eval->filters, name, std::wstring(ns)))
				return migoto::EncodePointerIdentity(filter.get());
		}
		if (MigotoIniCommandListUtils::StartsWithI(name, L"Pool") && eval->pools) {
			const auto scoped = IniDocumentText::ToLower(
				IniDocumentText::MakeNamespacedSectionName(name, std::wstring(ns)));
			const auto plain = IniDocumentText::ToLower(name);
			for (const auto *key : { &scoped, &plain }) {
				if (const auto it = eval->pools->find(*key); it != eval->pools->end() && it->second)
					return migoto::EncodePointerIdentity(it->second->ResolveRoot());
			}
		}
		return 0.0f;
	}

	static Vm::SettingsLoadResult Initialize(const IniDocument &ini, const std::wstring &userConfigPath = {},
		const IniDocument *reloadConfig = nullptr, const Vm::SettingsReloadSnapshot &reload = {},
		Vm::ShortcutPermission shortcuts = Vm::AllowShortcuts)
	{
		const auto policy = reloadConfig ? ReadCleanupPolicy(*reloadConfig) : Vm::UnknownSettingsPolicy::Observe;
		return Initialize(ini, userConfigPath, reloadConfig, reload, shortcuts, policy);
	}

	static Vm::SettingsLoadResult Initialize(const IniDocument &ini, const std::wstring &userConfigPath,
		const IniDocument *reloadConfig, const Vm::SettingsReloadSnapshot &reload, Vm::ShortcutPermission shortcuts,
		Vm::UnknownSettingsPolicy policy, std::optional<unsigned> huntingMode = {},
		const std::function<void(Vm::GlobalVariables &)> &onDeclarations = {}, const ResourceMap *resources = nullptr,
		DX12CommandListProxyStore *stagedProxies = nullptr, FileTexturePoolMap *stagedPools = nullptr,
		ResourceFilterMap *stagedFilters = nullptr,
		const std::function<void(const PreparedResourceReference &)> &onResourceAlias = {},
		const std::shared_ptr<const CommandFrameLimits> *stagedLimits = nullptr,
		std::optional<DrawDispatchNumbers> initialCallNumbers = std::nullopt)
	{
		Vm::GlobalVariables globals;
		globals.shortcuts = shortcuts;
		globals.savePath = userConfigPath;
		globals.saveOwner = migoto::NormalizePersistentConfigPath(userConfigPath);
		DX12CommandListProxyStore localProxies;
		DX12CommandListProxyStore &activeProxies = stagedProxies ? *stagedProxies : localProxies;
		activeProxies.Clear();
		DX12ConstantsVmEvalContext evalContext{ resources, stagedFilters, stagedPools };
		auto lists = CompileCpuCommandLists(ini, {L"constants"});
		const auto root = lists.find(L"constants");
		if (root != lists.end()) {
			for (auto &[name, body] : lists) {
				body.vm.initializing = &globals;
				body.vm.huntingMode = huntingMode;
				body.vm.callNumbers = initialCallNumbers.value_or(DrawDispatchNumbers{});
				if (resources || stagedFilters || stagedPools) {
					body.vm.resourceContext = &evalContext;
					body.vm.drawContext = &evalContext;
					body.vm.resourceDeclared = [](const void *context, const std::wstring &name, std::wstring_view ns, bool) {
						return DeclaredResource(context, name, ns) != nullptr;
					};
					body.vm.resourceProperty = EvaluateConstantsResourceProperty;
					body.vm.targetIdentity = EvaluateConstantsTargetIdentity;
				}
			}
			auto &constants = root->second;
			// Global declarations and orphaned user settings are discovered at
			// parse time in DX11, even if runtime execution stops before them.
			std::erase_if(constants.pre, [&](const CommandListAction &action) {
				if (action.kind != CommandListActionKind::VariableAssignment ||
					!migoto::VariableDeclaration::Parse(action.key).IsDx12Declaration())
					return false;
				RegisterDeclaration(constants.vm, action);
				return true;
			});
			PruneEmptyCpuBranches(constants.pre);
		}
		// DX11 evaluates shader settings after declarations but before InitIniParams.
		if (onDeclarations)
			onDeclarations(globals);
		if (root != lists.end()) {
			auto &constants = root->second;
			std::wstring_view previousNamespace;
			bool userConfig = false;
			auto fromUserConfig = [&](const CommandListAction &action) {
				if (action.iniNamespace != previousNamespace) {
					previousNamespace = action.iniNamespace;
					userConfig = !globals.saveOwner.empty() && !previousNamespace.empty() &&
						migoto::NormalizePersistentConfigPath(action.iniNamespace) == globals.saveOwner;
				}
				return userConfig;
			};
			if (!globals.saveOwner.empty()) {
				for (const auto *phase : {&constants.pre, &constants.post})
					for (const auto &action : *phase)
						if (action.kind == CommandListActionKind::VariableAssignment && fromUserConfig(action))
							RestoreSavedValue(constants.vm, action, false);
			}
			auto allow = [](const std::wstring &name) {
				return !MigotoIniCommandListUtils::StartsWithI(name, L"CustomShader") &&
					!MigotoIniCommandListUtils::StartsWithI(name, L"BuiltInCustomShader");
			};
			auto apply = [&](Vm::State &vm, const CommandListAction &action) {
				ApplyAction(vm, action, fromUserConfig(action), activeProxies, stagedPools, stagedFilters, onResourceAlias,
					stagedLimits ? stagedLimits->get() : nullptr);
			};
			// InitIniParams starts a fresh execution for each phase.
			RunCpuCommandPhase(lists, L"constants", false, allow, apply, 0, RunNamedCpuChild{}, &activeProxies);
			globals.initializationPersistDirty = false; // DX11 clears the dirty bit between root phases.
			std::vector<std::pair<std::wstring, float>> prePostPoolVars;
			if (stagedPools) {
				for (const auto &[poolName, pool] : *stagedPools) {
					if (!pool || !pool->persistVariables)
						continue;
					for (size_t i = 0; i < pool->size; ++i) {
						const std::wstring varKey = L"$" + poolName + L"[" + std::to_wstring(i) + L"]";
						const float val = i < pool->variables.size() ? pool->variables[i] : pool->variableDefault;
						prePostPoolVars.emplace_back(varKey, val);
					}
				}
			}
			RunCpuCommandPhase(lists, L"constants", true, allow, apply, 0, RunNamedCpuChild{}, &activeProxies);
			if (stagedPools) {
				size_t idx = 0;
				for (const auto &[poolName, pool] : *stagedPools) {
					if (!pool || !pool->persistVariables)
						continue;
					for (size_t i = 0; i < pool->size; ++i) {
						const std::wstring varKey = L"$" + poolName + L"[" + std::to_wstring(i) + L"]";
						const float val = i < pool->variables.size() ? pool->variables[i] : pool->variableDefault;
						if (idx < prePostPoolVars.size() && prePostPoolVars[idx].first == varKey &&
							prePostPoolVars[idx].second != val) {
							globals.initializationPersistDirty = true;
						}
						++idx;
						globals.values[varKey] = val;
					}
				}
			}
		}
		if (reloadConfig) {
			for (const auto &[name, value] : globals.savedUnknowns) {
				const auto bracket = name.find(L'[');
				bool knownPoolSlot = false;
				if (bracket != std::wstring::npos && name.size() > 2 && name.front() == L'$') {
					const std::wstring poolKey = IniDocumentText::ToLower(name.substr(1, bracket - 1));
					if (stagedPools) {
						const auto closeBracket = name.find(L']', bracket + 1);
						uint32_t slotIdx = 0;
						if (closeBracket != std::wstring::npos && closeBracket + 1 == name.size() &&
							MigotoIniCommandListUtils::ParseUnsignedSuffix(name.substr(bracket + 1, closeBracket - bracket - 1), 0, &slotIdx)) {
							auto it = stagedPools->find(poolKey);
							if (it != stagedPools->end() && it->second) {
								const auto *rootPool = it->second->ResolveRoot();
								if (rootPool && rootPool->persistVariables && slotIdx < rootPool->size)
									knownPoolSlot = true;
							}
						}
					} else if (reloadConfig->FindSection(name.substr(1, bracket - 1).c_str())) {
						knownPoolSlot = true;
					}
				}
				if (knownPoolSlot)
					continue;
				migoto::RecordUnknownSetting(globals.confirmedUnknowns, name, value);
			}
		}
		if ((globals.referencedFrameVariableMask & Vm::kFrameVarAll) != Vm::kFrameVarAll) {
			for (const auto &section : ini.Sections()) {
				const std::wstring lowerSec = IniDocumentText::ToLower(section.name);
				const bool isShaderRegexBase =
					MigotoIniCommandListUtils::StartsWithI(lowerSec, L"shaderregex") &&
					lowerSec.find(L'.') == std::wstring::npos;
				const bool scanSection =
					lowerSec == L"present" ||
					lowerSec == L"clearrendertargetview" ||
					lowerSec == L"cleardepthstencilview" ||
					lowerSec == L"clearunorderedaccessviewuint" ||
					lowerSec == L"clearunorderedaccessviewfloat" ||
					MigotoIniCommandListUtils::StartsWithI(lowerSec, L"commandlist") ||
					MigotoIniCommandListUtils::StartsWithI(lowerSec, L"builtincommandlist") ||
					MigotoIniCommandListUtils::StartsWithI(lowerSec, L"builtincustomshader") ||
					MigotoIniCommandListUtils::StartsWithI(lowerSec, L"shaderoverride") ||
					MigotoIniCommandListUtils::StartsWithI(lowerSec, L"textureoverride") ||
					MigotoIniCommandListUtils::StartsWithI(lowerSec, L"customshader") ||
					isShaderRegexBase;
				if (!scanSection)
					continue;
				for (const auto &entry : section.entries) {
					const std::wstring lowerKey = IniDocumentText::ToLower(entry.key);
					if (entry.value.empty()) {
						if (lowerKey.starts_with(L"if ") || lowerKey.starts_with(L"elif ") || lowerKey.starts_with(L"else if "))
							Vm::ScanExpressionForFrameVariables(entry.key, &globals);
					} else {
						const bool metadataKey =
							lowerKey == L"filename" || lowerKey == L"hash" || lowerKey == L"model" ||
							lowerKey == L"vs" || lowerKey == L"hs" || lowerKey == L"ds" ||
							lowerKey == L"gs" || lowerKey == L"ps" || lowerKey == L"cs" ||
							lowerKey == L"format" || lowerKey == L"match_type" || lowerKey == L"match_format" ||
							lowerKey == L"handling" || lowerKey == L"run" || lowerKey == L"checktextureoverride" ||
							lowerKey == L"namespace";
						if (!metadataKey) {
							if (entry.key.find(L'[') != std::wstring::npos)
								Vm::ScanExpressionForFrameVariables(entry.key, &globals);
							Vm::ScanExpressionForFrameVariables(entry.value, &globals);
						}
					}
					if ((globals.referencedFrameVariableMask & Vm::kFrameVarAll) == Vm::kFrameVarAll)
						break;
				}
				if ((globals.referencedFrameVariableMask & Vm::kFrameVarAll) == Vm::kFrameVarAll)
					break;
			}
		}
		const auto result = Vm::PublishGlobals(std::move(globals), policy, reload);
		if (!stagedProxies && result.status == Vm::SettingsPublishStatus::Applied)
			DX12CommandListProxyStore::Instance().Publish(std::move(localProxies));
		return result;
	}

	static Vm::UnknownSettingsPolicy ReadCleanupPolicy(const IniDocument &ini)
	{
		const auto *system = ini.FindSection(L"System");
		const auto *entry = system ? system->FindGlobalSetting(L"clear_unknown_settings") : nullptr;
		const bool clear = !entry || Vm::ReadEarlyIniBoolean(entry->value).value_or(true);
		return clear ? Vm::UnknownSettingsPolicy::ClearUnchanged : Vm::UnknownSettingsPolicy::Preserve;
	}

private:
	static void RegisterDeclaration(Vm::State &state, const CommandListAction &action)
	{
		const auto declaration = migoto::VariableDeclaration::Parse(action.key);
		if (!declaration.IsDx12Declaration())
			return;

		const auto name = declaration.name;
		const bool qualified = name.substr(0, 2) == L"$\\";
		if (!migoto::ValidScalarVariableName(name))
			return;
		const auto key = qualified || action.iniNamespace.empty() ? std::wstring(name) :
			migoto::NamespacedVariable(name, action.iniNamespace);
		auto &globals = *state.initializing;
		if (globals.values.count(key))
			return;

		float value = 0;
		if (!action.value.empty()) {
			auto context = state.Context(action.iniNamespace);
			context.requireDeclaredVariables = true;
			Vm::ExpressionParser parser(action.value, context);
			value = parser.Parse();
			if (!parser.ok)
				return;
		}
		globals.values.emplace(key, value);
		if (declaration.flags & VariableFlags::LOCKED) {
			globals.locked.insert(key);
		} else if (declaration.flags & VariableFlags::PERSIST) {
			globals.persistentKeys.insert(key);
			globals.persistentNames.push_back(key);
		}
	}

	// Older DX12 saves wrote a single unqualified value for every mod sharing
	// that leaf. Seed each matching mutable declaration until the first new save.
	static bool RestoreLegacyValue(Vm::State &state, const CommandListAction &action, bool apply)
	{
		const auto &key = action.key;
		if (key.size() < 2 || key[0] != L'$' || key[1] == L'\\')
			return false;
		auto &globals = *state.initializing;
		const std::wstring_view leaf = std::wstring_view(key).substr(1);
		std::optional<double> value;
		for (const auto &name : globals.persistentNames) {
			const auto separator = name.rfind(L'\\');
			if (separator == std::wstring::npos || std::wstring_view(name).substr(separator + 1) != leaf)
				continue;
			if (!apply)
				return true;
			if (!value)
				value = state.Evaluate(action.value, action.iniNamespace);
			Vm::SetScopedGlobal(state.Context(action.iniNamespace), name, *value);
		}
		if (value)
			return true;
		for (const auto &name : globals.locked) {
			const auto separator = name.rfind(L'\\');
			if (separator != std::wstring::npos && std::wstring_view(name).substr(separator + 1) == leaf)
				return true;
		}
		return false;
	}

	// Preserve only literal settings owned by this user_config. Neither an absent
	// declaration nor an active non-persistent variable is a writable save target.
	static void RestoreSavedValue(Vm::State &state, const CommandListAction &action, bool apply)
	{
		auto &globals = *state.initializing;
		const auto found = Vm::FindGlobal(globals, action.key, action.iniNamespace);
		if (found != globals.values.end() && globals.locked.count(found->first))
			return;
		if (found != globals.values.end() && globals.persistentKeys.count(found->first)) {
			if (apply)
				state.Assign(action.key, action.value, action.iniNamespace);
			return;
		}
		if (found == globals.values.end() && RestoreLegacyValue(state, action, apply))
			return;
		if (apply)
			return;
		auto name = action.key;
		float value;
		if (migoto::NormalizeSavedVariableName(name) &&
			migoto::ReadSavedLiteral(IniDocumentText::ToLower(action.value), value))
			globals.savedUnknowns[name] = value;
	}

	static void ApplyAction(Vm::State &state, const CommandListAction &action, bool fromUserConfig,
		DX12CommandListProxyStore &proxies, FileTexturePoolMap *stagedPools = nullptr,
		ResourceFilterMap *stagedFilters = nullptr,
		const std::function<void(const PreparedResourceReference &)> &onResourceAlias = {},
		const CommandFrameLimits *stagedLimits = nullptr)
	{
		const auto &ns = action.iniNamespace;
		switch (action.kind) {
		case CommandListActionKind::VariableAssignment:
			if (migoto::VariableDeclaration::Parse(action.key).IsDx12Declaration())
				break;
			if (fromUserConfig)
				RestoreSavedValue(state, action, true);
			else
				state.Assign(action.key, action.value, ns);
			break;
		case CommandListActionKind::SignalPreset:
			if (action.presetCommand)
				action.presetCommand->Run();
			break;
		case CommandListActionKind::AnalyseOptions:
			DX12AnalysisOptions::Call::Trigger(action.args[0]);
			break;
		case CommandListActionKind::ResetPerFrameLimit:
			if (action.commandList.starts_with(L"pool")) {
				if (stagedPools) {
					auto resetPool = [](FileTexturePool *pool) {
						if (!pool)
							return;
						for (auto &[_, lim] : pool->slotLimits) {
							if (lim)
								lim->Reset();
						}
					};
					if (auto it = stagedPools->find(action.commandList); it != stagedPools->end())
						resetPool(it->second.get());
					else if (auto it2 = stagedPools->find(action.value); it2 != stagedPools->end())
						resetPool(it2->second.get());
				}
			} else if (auto *limit = FindCommandFrameLimit(stagedLimits, action.commandList, &action.value)) {
				limit->Reset();
			}
			break;
		case CommandListActionKind::LocalVariableAssignment:
			state.DeclareLocal(action.key, action.value, ns);
			break;
		case CommandListActionKind::SetShaderConstant:
			state.AssignSymbol(action.key, action.value, ns);
			break;
		case CommandListActionKind::SetCommandListProxy:
			proxies.Set(action.commandList, action.resource);
			break;
		case CommandListActionKind::SetFilterReference:
			if (stagedFilters) {
				if (auto dst = FindResourceFilterInMap(*stagedFilters, action.key, ns)) {
					if (action.resource.empty())
						dst->SetSource(nullptr);
					else if (auto src = FindResourceFilterInMap(*stagedFilters, action.resource, ns))
						dst->SetSource(src);
				}
			}
			break;
		case CommandListActionKind::ResourceAssignment:
			if (stagedPools && action.poolReference && action.poolReference->directive != PoolDirectiveKind::None) {
				const auto &ref = *action.poolReference;
				auto findPool = [&](const TexturePoolOperand &op) -> std::shared_ptr<FileTexturePool> {
					if (auto it = stagedPools->find(op.scopedPool); it != stagedPools->end())
						return it->second;
					if (auto it = stagedPools->find(op.name); it != stagedPools->end())
						return it->second;
					return {};
				};
				auto dst = findPool(ref.destination);
				if (dst) {
					if (ref.directive == PoolDirectiveKind::ResetPool) {
						dst->ResetPool(false);
					} else if (ref.directive == PoolDirectiveKind::SetProxy) {
						if (auto src = findPool(ref.source))
							dst->SetSourcePool(src);
					} else if (ref.directive == PoolDirectiveKind::CopyMetadata) {
						if (auto src = findPool(ref.source))
							dst->CopyMetadataFrom(*src);
					}
				}
			} else if (onResourceAlias && !action.poolReference && !action.bufferRegion) {
				const auto prepared = action.preparedResourceReference ? action.preparedResourceReference :
					MigotoCommandListParserText::PrepareNamedReference(action.resource, action.value, ns);
				if (prepared)
					onResourceAlias(*prepared);
			}
			break;
		default:
			break;
		}
	}
};

} // namespace Bunny

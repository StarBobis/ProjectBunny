#pragma once

// DX12ModRuntimeInternal.h: shared state, types and internal declarations for the
// mod runtime implementation units under DirectX12/ModRuntime/.
// Split from DX12ModRuntime.cpp.

#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include <Shlwapi.h>
#include <stdint.h>
#include <stdio.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "util.h"
#include "MigotoCommandVmUtils.hpp"
#include "DX12Presets.h"
#include "DX12ConstantsVmUtils.h"
#include "SSMTPersistentSettings.h"
#include "DX12ConfigLoader.h"
#include "DX12CustomShaderElement.h"
#include "DX12CustomShaderElementState.h"
#include "DX12CustomShaderRegisters.h"
#include "DX12CustomShaderCompile.h"
#include "DX12CustomShaderPipeline.h"
#include "DX12CustomShaderDevice.h"
#include "DX12ResourceAliasStore.h"
#include "DX12NativePaletteUploads.h"
// The mod-runtime fragments below used to be spliced in at fixed line numbers,
// each one placed after the declarations it happened to need. Every one of them
// is self-contained now (see dev_tests/check_header_selfcontained.ps1), so the
// include order no longer carries meaning: they are collected here instead.
#include "DX12BundleSrvMirror.h"
#include "DX12CommandListExecutor.h"
#include "DX12DdsTextureLoadUtils.h"
#include "DX12DrawSrvReplacementUtils.h"
#include "DX12DrawTextureCaptureUtils.h"
#include "DX12DrawTextureSrvViewUtils.h"
#include "DX12ShaderOverrideIaTargetPlanUtils.h"
#include "DX12TextureOverrideMatching.h"
#include "DX12WicTextureDecodeUtils.h"
#include <Windows.h>
#include <d3d12.h>


inline bool DX12IsNamedGraphicsBinding(const Bunny::CommandListAction &action)
{
	// Namespace resolution prefixes a bare source with "Resource". Check the
	// original spelling (after stripping copy/bind modifiers such as set_viewport,
	// no_view_cache, ref, copy, unless_null) so a game slot never becomes an owned Mod binding.
	Bunny::ResourceCopyOptionFlags copyFlags = Bunny::ResourceCopyOptionFlags::None;
	auto source = Bunny::MigotoCommandListParserText::StripCopyOptions(action.value, copyFlags);
	if (action.preserveSrvOnNull)
		Bunny::MigotoCommandListParserText::StripUnlessNull(source);
	Bunny::CommandListTarget gameSlot;
	if (Bunny::MigotoCommandListParser::ParseTarget(source, &gameSlot))
		return false;
	const auto name = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
	return !_wcsicmp(name.c_str(), L"null") || MigotoIniCommandListUtils::StartsWithI(name, L"Resource");
}

uint64_t DX12GetResourceContentGeneration(const void *resourceIdentity);
void DX12BumpResourceContentGeneration(const void *resourceIdentity);
void DX12ClearResourceContentGenerations();

struct DX12BakeCacheResourceSlot {
	uint16_t tag = 0;
	bool isOutput = false;
	const void *resourceIdentity = nullptr;
	uint64_t offsetOrExtra = 0;
};

bool DX12MatchIniParamsBakeCache(
	const void *deviceIdentity,
	UINT64 reloadGeneration,
	const std::wstring &sectionKey,
	uint64_t workSignature,
	const std::vector<std::pair<uint16_t, uint16_t>> &paramRanges,
	const float *iniParams,
	size_t iniParamsFloatCount,
	const std::vector<DX12BakeCacheResourceSlot> &slots);

void DX12CommitIniParamsBakeCache(
	const void *deviceIdentity,
	UINT64 reloadGeneration,
	const std::wstring &sectionKey,
	uint64_t workSignature,
	const std::vector<std::pair<uint16_t, uint16_t>> &paramRanges,
	const float *iniParams,
	size_t iniParamsFloatCount,
	const std::vector<DX12BakeCacheResourceSlot> &slots);

uint64_t DX12GetIniParamsBakeCacheHitCount();

DXGI_FORMAT ParseDx12ResourceFormat(const std::wstring &format);


// gModLock, gBaseDir, gShaderFixesDir, gTextureOverrides, gModResources,
// gResourceAliases, gVlrResourceCandidates, the pre/post-runtime-effect maps and
// ReadFileBytes are declared in Core/ModState/DX12ModRuntimeState.h, reached
// through DX12Core.h at the top of this file, so the code fragments spliced in
// below can name them from their own includes.

inline bool gLoaded = false;
// Published with the shader overrides under gModLock at each reload.
inline std::shared_ptr<const Bunny::DynamicShaderDrawProgram> gDynamicShaderDrawProgram;

inline std::wstring gConfigPath;

inline std::wstring gPendingInitialConfigPath;

inline volatile LONG gDeferredInitialModLoadState = 0;

inline DWORD gDeferredInitialModLoadStartTick = 0;

// Default startup delay before the first mod config load: gives the game a few
// presented frames and two quiet seconds to finish its own sensitive startup
// before the reload parses every ini and touches GPU objects. Configurable via
// [System] config_initialization_delay (seconds).
inline constexpr DWORD kDeferredInitialModLoadDelayMs = 2000;
inline DWORD gDeferredInitialModLoadDelayMs = kDeferredInitialModLoadDelayMs;
inline LONG gDeferredInitialModLoadMinPresent = 2;

inline Bunny::ShaderOverrideMap gShaderOverrides;

inline Bunny::ShaderRegexMap gShaderRegexes;

inline Bunny::CommandListMap gCommandLists;
// Published by reload under gModLock: true when any [CommandList] exists.
// Frame-variable collection and key-binding VM execution are only useful
// when command lists exist, so hot-path code gates on this instead of
// touching gCommandLists itself.
inline std::atomic<bool> gHasCommandLists{ false };
inline std::atomic<bool> gHasPresets{false};
inline Bunny::Presets gPresets;
inline std::atomic<bool> gHasKeyBindings{ false };

// Serializes key callbacks and their variable updates with settings publication.
// Draw and dispatch recording never take this mutex.
inline std::mutex gKeyFrameMutex;
inline Bunny::MigotoKeyBindingUtils::FrameState gKeyFrame;

inline Bunny::CpuCommandLists gKeyCommandLists;

struct DX12PresentProgram;
std::shared_ptr<DX12PresentProgram> BuildDx12PresentProgram(const Bunny::IniDocument &ini,
	const std::unordered_map<std::wstring, Bunny::DX12CustomShaderElementSpec> &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits, int iniParamsRegister, bool &hasElementPresets, bool &readsGameIa);
void PublishDx12PresentProgram(std::shared_ptr<DX12PresentProgram> program, bool hasElementPresets);

Bunny::CpuCommandLists BuildKeyCommandLists(const Bunny::IniDocument &ini,
	const std::vector<Bunny::MigotoKeyBindingUtils::Binding> &bindings, const Bunny::Presets &presets = {});
inline std::vector<Bunny::MigotoKeyBindingUtils::Binding> gKeyBindings;

// gCustomShaderElements, DX12CustomShaderElementMap and
// gCustomShaderElementSnapshot are declared in
// ModRuntime/DX12CustomShaderElementState.h, reached through the
// DX12CustomShaderElement.h include near the top of this file.

// DX12ShaderOverridePsoMatchCache and gShaderOverridePsoMatchCache are declared
// in Core/ModState/DX12ModRuntimeState.h, reached through DX12Core.h at the top
// of this file.

class DX12IaTextureOverrideCandidate
{
public:
	const Bunny::TextureOverrideConfig *config = nullptr;
	UINT64 order = 0;
	uint32_t sectionId = 0;
	bool preRuntimeEffect = true;
	bool postRuntimeEffect = true;
};

inline std::vector<DX12IaTextureOverrideCandidate> gIaTextureOverrides;

// Hash-partitioned IA candidate indexes. Published with gIaTextureOverrides
// under gModLock on every successful reload, including an empty configuration;
// entries are offsets into that exact candidate vector, never owning configs.
inline std::unordered_map<uint32_t, std::vector<size_t>> gIaIndexTextureOverrideIndex;
// Immutable membership snapshot, published under gModLock with the IA index.
inline std::shared_ptr<const std::vector<uint32_t>> gIndexedDrawCandidates;
// Bitmask of vertex buffer slots that have at least one non-independent
// TextureOverride rule (match_indexed_draw == 0). Published under gModLock.
inline uint32_t gNonIndependentVertexSlotMask = 0;
inline std::unordered_map<uint32_t, std::vector<size_t>> gIaAnyVertexTextureOverrideIndex;
inline std::unordered_map<UINT64, std::vector<size_t>> gIaMergedVertexTextureOverrideIndex;

inline std::vector<size_t> gIaIndexTextureOverridePrefilterIndex;

inline std::unordered_map<uint32_t, std::vector<size_t>> gIaIndexTextureOverridePrefilterByIndexCount;

inline std::unordered_map<uint32_t, std::vector<size_t>> gIaVertexTextureOverridePrefilterIndex;

inline std::vector<size_t> gIaAnyVertexTextureOverridePrefilterIndex;

inline std::unordered_map<uint32_t, std::vector<size_t>> gIaAnyVertexTextureOverridePrefilterByVertexCount;

inline std::unordered_map<uint32_t, std::vector<size_t>> gIaMergedVertexTextureOverridePrefilterIndex;

inline std::unordered_map<UINT64, std::vector<size_t>> gIaMergedVertexTextureOverridePrefilterByVertexCount;


// True when any IA prefilter table is indexed by draw count. When false, the
// "does this IA state have any override candidate" answer is draw-arg
// independent, which lets the draw path cache it at IA-state granularity
// (DX11-style) instead of per draw.
inline volatile LONG gIaPrefilterCountSensitive = 0;


// DX12TriggeredTextureOverride, DX12CommandExecutionRuntimeSnapshot and the
// snapshot globals/TLS accessor are declared in
// Core/ModState/DX12CommandRuntimeSnapshot.h, reached through DX12Core.h at the
// top of this file. They used to be defined here, which forced every reader of
// the snapshot into a fixed splice position.


// The compiled-plan types (DX12CompiledVertexResourceBinding /
// DX12CompiledCommandListPlan /
// DX12CompiledTextureOverridePlan / DX12CompiledShaderOverridePlan,
// gCompiledCommandListPlans, the target-cache key types and HashCombine64) are
// declared in Core/ModState/DX12CompiledPlans.h, reached through DX12Core.h at
// the top of this file. They used to be defined here, which forced every reader
// of a plan into a fixed splice position. DX12PendingResourceViewRequest is
// declared there too.
// AppendResourceViewsForCommandList / ApplyPendingResourceViewsForCommandList
// are declared in ModRuntime/DX12CommandListExecutor.h, which owns them.


class DX12PreSkinSrvReplacementBinding

{

public:
	uint32_t replaceSlot = 0;
	uint32_t shaderRegister = UINT_MAX;
	std::wstring resource;
};


// Static texture replacement table (plan step 3.1): hash of the original
// texture -> the mod resource that unconditionally replaces it. Only
// TextureOverride sections with no draw-context filters, no match_cs / pre-skin
// dependency and no command lists / actions are eligible; those are patched at
// descriptor write time (CreateShaderResourceView / CopyDescriptors) so the
// draw path never has to resolve SRV bindings for them.
class DX12StaticTextureReplacementEntry
{
public:
	uint32_t hash = 0;
	std::wstring resourceName;
	uint32_t sectionId = 0;
};

class DX12StaticTextureReplacementTable
{
public:
	bool enabled = false;
	UINT64 reloadGeneration = 0;
	// Every descriptor-relevant hashed texture override is an unconditional
	// static replacement, and no shader override command list reads
	// checktextureoverride results of SRV targets. Only then may the draw
	// path skip descriptor candidate matching entirely.
	bool allDescriptorOverridesStatic = false;
	// hash -> entry. Built at ini load; published atomically so hot-path
	// readers (CreateShaderResourceView / CopyDescriptors hooks) never take
	// gModLock.
	std::unordered_map<uint32_t, DX12StaticTextureReplacementEntry> byHash;
};

inline std::atomic<std::shared_ptr<const DX12StaticTextureReplacementTable>>
	gStaticTextureReplacementSnapshot;


// Static IA replacement table (plan step 3.2): hash of the bound IB/VB
// content -> the mod buffer that unconditionally replaces the binding. Only
// TextureOverride sections that purely swap geometry (indexBufferResource /
// vertexBufferResources set, no skip, no draw-context filters, no match_cs /
// pre-skin dependency, no command lists / actions) are eligible, and the
// whole table is disabled when any shader override reads IA
// checktextureoverride results (those need the draw-time match on the
// original binding). Eligible bindings are redirected at IASet time so the
// draw path never re-evaluates them.
class DX12StaticIaReplacementTable
{
public:
	bool enabled = false;
	UINT64 reloadGeneration = 0;
	// Resolved views borrow native resources from this configuration generation.
	std::shared_ptr<const DX12LoadedResourceMap> resourceOwner;
	// IB content hash -> mod buffer resource name.
	std::unordered_map<uint32_t, std::wstring> indexByHash;
	// (vertexSlot << 32) | VB content hash -> mod buffer resource name.
	std::unordered_map<uint64_t, std::wstring> vertexByHashAndSlot;
};

inline std::atomic<std::shared_ptr<const DX12StaticIaReplacementTable>>
	gStaticIaReplacementSnapshot;


inline std::shared_ptr<const DX12StaticIaReplacementTable>
LoadStaticIaReplacementSnapshot()
{
	return gStaticIaReplacementSnapshot.load(std::memory_order_acquire);
}


inline std::shared_ptr<const DX12StaticTextureReplacementTable>
LoadStaticTextureReplacementSnapshot()
{
	return gStaticTextureReplacementSnapshot.load(std::memory_order_acquire);
}


// Defined in DX12ModResources.inl (same TU); resets the resolved
// descriptor handle cache when a new table is published.


class DX12VertexLimitRaiseConfig

{

public:
	std::wstring section;
	bool hasMatchCs = false;
	uint64_t matchCs = 0;
	uint32_t overrideByteStride = 0;
	uint32_t overrideVertexCount = 0;
	std::optional<std::vector<uint32_t>> preSkinVertexCountOffsets;
	UINT64 overrideByteWidth = 0;
	uint32_t uavByteStride = 0;
	UINT64 overrideNumElements = 0;
};

class DX12CreationTextureOverrideRule
{
public:
	std::shared_ptr<const Bunny::TextureOverrideConfig> config;
	mutable std::atomic<uint32_t> currentIteration{0};
	bool hasDescOverride = false;
	bool hasBehaviorOverride = false;
};

class DX12CreationTextureOverrideTable
{
public:
	// Sorted lowest-priority first so highest-priority rules overwrite earlier ones (DX11 parity).
	std::vector<std::shared_ptr<DX12CreationTextureOverrideRule>> rules;
	std::unordered_map<uint32_t, std::vector<std::shared_ptr<DX12CreationTextureOverrideRule>>> exactHashRules;
	bool allowBufferResize = true;
	bool hasDescOverrides = false;
	bool hasDenyCpuRead = false;
	bool hasExpandRegionCopy = false;
};

struct DX12CreatedResourceBehavior
{
	bool denyCpuRead = false;
	bool expandRegionCopy = false;
};

inline std::atomic<std::shared_ptr<const DX12CreationTextureOverrideTable>> gCreationTextureOverrideTable;
inline std::atomic<bool> gAllowBufferResize{true};
inline SRWLOCK gCreatedResourceBehaviorLock = SRWLOCK_INIT;
inline std::unordered_map<ID3D12Resource *, DX12CreatedResourceBehavior> gCreatedResourceBehaviors;

inline std::vector<DX12VertexLimitRaiseConfig> gVertexLimitRaiseConfigs;

// Written under gModLock on reload; read on the hot path per Draw/Dispatch.
// volatile keeps every read a fresh load (aligned 64-bit loads are atomic on
// x64), so readers never need a LOCK CMPXCHG just to observe the value.
inline volatile UINT64 gReloadGeneration = 1;
inline volatile UINT64 gShaderFixGeneration = 1;

inline volatile UINT64 gShaderOverrideNegativeCacheGeneration = 1;

inline volatile LONG gHasVertexLimitRaiseConfigs = 0;

inline volatile LONG gHasShaderOverrides = 0;

inline volatile LONG gHasShaderRegexes = 0;

inline volatile LONG gHasTextureOverrides = 0;

inline volatile LONG gHasShaderDescriptorTextureOverrideTriggers = 0;
inline volatile LONG gHasCustomCompute = 0;
inline volatile LONG gHasDispatchResourceBindings = 0;
// Runtime-only bit alongside the expression flags in gBindingProperties.
inline constexpr unsigned DX12GraphicsSrvTableAccess = 1u << 30;
inline volatile LONG gBindingProperties = 0;
inline volatile LONG gHasNativeIaRegions = 0;

inline volatile LONG gHasDrawSrvTextureReplacementOverrides = 0;

inline volatile LONG gHasIaResidentStateRequirements = 0;

inline volatile LONG gHasPreSkinTextureOverrideCandidates = 0;

inline volatile LONG gHasShaderTriggeredTextureOverrides = 0;

inline volatile LONG gHasPresentRuntimeEffect = 0;

inline bool gHasPreSkinVlrWithoutMatchCs = false;

inline std::unordered_set<uint64_t> gPreSkinMatchCsHashes;


// Adaptive idle counter: after N consecutive frames with zero active pre-skin
// overrides, binding tracking can be skipped to save ~1500+ lock acquisitions/frame.
inline volatile LONG gPreSkinBindingIdleFrames = 0;

inline volatile LONG gHasActivePreSkinTextureOverridesFast = 0;

inline volatile LONG gHasConfirmedPreSkinSectionsFast = 0;

inline constexpr LONG kPreSkinBindingIdleMax = 60;

class DX12PreSkinUavMatchCacheEntry
{
public:
	uint64_t computeShaderHash = 0;
	UINT64 computeBindingSerial = 0;
	bool valid = false;
	bool matched = false;
	DX12PreSkinDispatchOverride dispatchOverride;
};

// Stable key: reload generation + CS hash + effective binding fingerprint.
// Command list pointer is intentionally not part of the key because the cache
// stores match decisions, not reusable command-list commands.
inline std::unordered_map<UINT64, DX12PreSkinUavMatchCacheEntry> gPreSkinUavMatchCache;

inline constexpr size_t MaxPreSkinUavMatchCacheEntries = 4096;

inline std::array<UINT64, MaxPreSkinUavMatchCacheEntries> gPreSkinUavMatchCacheOrder{};
inline size_t gPreSkinUavMatchCacheNextSlot = 0;

inline SRWLOCK gPreSkinUavMatchCacheLock = SRWLOCK_INIT;



UINT64 MakePreSkinUavMatchCacheKey(
	ID3D12GraphicsCommandList *commandList, uint64_t csHash, UINT64 bindingHash,
	UINT64 bindingDependencyFingerprint);

inline volatile LONG gPresentCommandListExecutedPresent = -1;

inline volatile UINT64 gPreSkinActiveGeneration = 1;

// Identity of the active pre-skin SECTION SET - the union of the active
// producer sections and the confirmed match_cs sections. It is deliberately
// narrower than gPreSkinActiveGeneration above:
//
//   - The only thing a texture-override verdict reads from the pre-skin
//     runtime is which section NAMES are active (TextureOverrideMatchCsSatisfied
//     is a set-membership test on config.section). Which resource a section
//     currently points at is not part of any verdict.
//   - gPreSkinActiveGeneration moves on every active-producer store and on
//     every clear of the active map - and the active map is cleared once per
//     Present (RunPostPresentRuntime) and re-filled by the producer. On the
//     profiled title that is ~2 bumps per frame, so scores of draw verdicts
//     keyed on it were evicted per frame for a set that never changed.
//   - Confirmed match_cs sections outlive Present by design, so the UNION is
//     frame-stable exactly while the same sections keep matching.
//
// Consequently this counter moves only when membership really changes: a
// section name entering either container, or leaving the union. Caches that
// depend on the resolved producer resources must keep using
// gPreSkinActiveGeneration.
inline volatile UINT64 gPreSkinSectionSetGeneration = 1;

inline std::atomic<UINT64> gPreSkinSrvCacheGeneration{1};

void ClearPreSkinStickyMatchCache();

// DX12ShaderOverridePsoMatchCache and gShaderOverridePsoMatchCache are declared
// with the other config-derived state near the top of this file.

class DX12TextureOverrideLookupCacheKey
{
public:
	UINT64 reloadGeneration = 0;
	UINT64 preSkinGeneration = 0;
	uint32_t targetKind = 0;
	uint32_t shaderStage = 0;
	uint32_t slot = 0;
	uint32_t hash = 0;
	uint32_t vertexCount = 0;
	uint32_t indexCount = 0;
	uint32_t instanceCount = 0;
	uint32_t firstVertex = 0;
	uint32_t firstIndex = 0;
	uint32_t firstInstance = 0;

	bool operator==(const DX12TextureOverrideLookupCacheKey &other) const
	{
		return reloadGeneration == other.reloadGeneration &&
			preSkinGeneration == other.preSkinGeneration &&
			targetKind == other.targetKind &&
			shaderStage == other.shaderStage &&
			slot == other.slot &&
			hash == other.hash &&
			vertexCount == other.vertexCount &&
			indexCount == other.indexCount &&
			instanceCount == other.instanceCount &&
			firstVertex == other.firstVertex &&
			firstIndex == other.firstIndex &&
			firstInstance == other.firstInstance;
	}
};

class DX12TextureOverrideLookupCacheKeyHash
{
public:
	size_t operator()(const DX12TextureOverrideLookupCacheKey &key) const
	{
		UINT64 hash = 0x8a2f05c19f1d6b23ull;
		hash = HashCombine64(hash, key.reloadGeneration);
		hash = HashCombine64(hash, key.preSkinGeneration);
		hash = HashCombine64(hash, key.targetKind);
		hash = HashCombine64(hash, key.shaderStage);
		hash = HashCombine64(hash, key.slot);
		hash = HashCombine64(hash, key.hash);
		hash = HashCombine64(hash, key.vertexCount);
		hash = HashCombine64(hash, key.indexCount);
		hash = HashCombine64(hash, key.instanceCount);
		hash = HashCombine64(hash, key.firstVertex);
		hash = HashCombine64(hash, key.firstIndex);
		hash = HashCombine64(hash, key.firstInstance);
		return static_cast<size_t>(hash ^ (hash >> 32));
	}
};

inline constexpr size_t MaxTextureOverrideLookupCacheEntries = 32768;


class DX12ShaderOverrideNegativeCacheKey

{

public:
	UINT64 reloadGeneration = 0;
	UINT64 preSkinGeneration = 0;
	ID3D12PipelineState *pipelineState = nullptr;
	unsigned explicitStages = 0;
	uint32_t vertexCount = 0;
	uint32_t indexCount = 0;
	uint32_t instanceCount = 0;
	uint32_t firstVertex = 0;
	uint32_t firstIndex = 0;
	uint32_t firstInstance = 0;
	bool hasIndexBuffer = false;
	uint32_t indexHash = 0;
	uint32_t indexBufferSize = 0;
	uint32_t indexBufferFormat = 0;
	std::array<uint32_t, 32> vertexHashes = {};
	std::array<uint8_t, 32> vertexPresent = {};
	std::array<uint32_t, 32> vertexBufferSizes = {};
	std::array<uint32_t, 32> vertexBufferStrides = {};

	bool operator==(const DX12ShaderOverrideNegativeCacheKey &other) const
	{
		return reloadGeneration == other.reloadGeneration &&
			preSkinGeneration == other.preSkinGeneration &&
			pipelineState == other.pipelineState && explicitStages == other.explicitStages &&
			vertexCount == other.vertexCount &&
			indexCount == other.indexCount &&
			instanceCount == other.instanceCount &&
			firstVertex == other.firstVertex &&
			firstIndex == other.firstIndex &&
			firstInstance == other.firstInstance &&
			hasIndexBuffer == other.hasIndexBuffer &&
			indexHash == other.indexHash &&
			indexBufferSize == other.indexBufferSize &&
			indexBufferFormat == other.indexBufferFormat &&
			vertexHashes == other.vertexHashes &&
			vertexPresent == other.vertexPresent &&
			vertexBufferSizes == other.vertexBufferSizes &&
			vertexBufferStrides == other.vertexBufferStrides;
	}
};


inline constexpr size_t MaxShaderOverrideNegativeCacheEntries = 16384;


class DX12ComputeUavProducer

{

public:
	UINT rootParameterIndex = 0;
	UINT rangeIndex = UINT_MAX;
	UINT shaderRegister = UINT_MAX;
	UINT registerSpace = 0;
	UINT descriptorOffset = 0;
	bool rootDescriptor = false;
	UINT64 gpuVirtualAddress = 0;
	DX12DescriptorSummary descriptor;
	bool hasDescriptor = false;
};


inline SRWLOCK gPreSkinLock = SRWLOCK_INIT;

class DX12ActivePreSkinTextureOverride
{
public:
	Bunny::TextureOverrideConfig config;
	DX12ComputeUavProducer producer;
	ID3D12Resource *outputResource = nullptr;
	UINT64 outputByteWidth = 0;
	UINT outputStride = 0;
	// Immutable output-resource facts cached when the resource identity is
	// stored. The IA view-expansion gate (DX12ModMayNeedPreSkinIaViewExpansion)
	// runs per matching draw on the render thread; without the cache it paid
	// a GetDesc + GetGPUVirtualAddress COM pair for every table entry on
	// every call.
	UINT64 outputGpuVirtualAddress = 0;
	UINT64 outputResourceWidth = 0;
	bool outputResourceFactsValid = false;
};


inline std::map<std::wstring, DX12ActivePreSkinTextureOverride> gActivePreSkinTextureOverrides;

// Plan fix C: reverse index from pre-skin output resource to the configured
// sections publishing it. DX12ModFindActivePreSkinProducerForOutput used to
// hold the lock and linearly scan the whole active table per call; the
// pre-skin IA replay path (ReplayActiveVertexBuffers) calls it once per VB
// slot per matching draw, so that scan dominated the frame cost. The index
// stores section names (not pointers) because the map entries are rewritten
// in place on every store and section names are the stable identity.
inline std::unordered_map<ID3D12Resource*, std::vector<std::wstring>> gPreSkinProducerSectionsByOutputResource;

// Snapshot of the backing VA extent of every active pre-skin output resource,
// keyed by section. DX12ModMayNeedPreSkinIaViewExpansion runs per matching draw
// on the render thread; probing this handful of ranges under a shared read
// replaces the old locked full-table scan.
//
// The extent is the whole resource, not just the outputs whose published
// byteWidth exceeds it: DX12ModFindActivePreSkinProducerForOutput is keyed by
// the output resource, so a bound IA view can only reach the in-place view
// expansion path while its VA points inside this extent. Publishing the full
// extent is therefore the conservative superset the IA bind gate needs, and
// the flag is only a hint (1 means "worth taking the lock and scanning").
// Maintained under gPreSkinLock by the store/move/clear paths in
// DX12PreSkinRuntime.cpp.
class DX12PreSkinRedirectTargetRange
{
public:
	UINT64 gpuVirtualAddress = 0;
	UINT64 width = 0;
};
inline std::unordered_map<std::wstring, DX12PreSkinRedirectTargetRange> gPreSkinRedirectTargetRangesBySection;
inline LONG gHasPreSkinRedirectTargetRangesFast = 0;

// Conservative escape for an active pre-skin output whose extent could not be
// enumerated (not a buffer, or no published VA). The IA bind gate must never
// answer "no redirect possible" from a range set that is missing a live
// target, so such a publication latches this flag and the gate stays open.
inline LONG gHasUnenumerablePreSkinRedirectTargets = 0;

// A successful producer match proves that this configured section participates
// in PreSkin for the current mod configuration. Keep that proof independently
// from the frame-local resource binding below: DX12 command lists may be recorded
// out of execution order, and Present/FG/capture can run before a consumer draw is
// recorded. Clearing this set at Present would make that draw fail match_cs and
// intermittently remove the entire replacement model.
inline std::unordered_set<std::wstring> gConfirmedPreSkinSections;

class DX12ActivePreSkinSectionSnapshotTlsCache
{
public:
	UINT64 generation = 0;
	std::unordered_set<std::wstring> sections;
};


UINT64 CurrentPreSkinActiveGeneration();


UINT64 DX12ModGetPreSkinActiveGenerationFast();


const std::unordered_set<std::wstring> &GetActivePreSkinSectionsSnapshot(
	UINT64 *generationOut = nullptr);



void BumpPreSkinActiveGeneration();


// Samples of the active pre-skin section set (see gPreSkinSectionSetGeneration).
UINT64 CurrentPreSkinSectionSetGeneration();


UINT64 DX12ModGetPreSkinSectionSetGenerationFast();


void BumpPreSkinSectionSetGeneration();


void MoveActivePreSkinTextureOverrideResourceLocked(
	const std::wstring &section, DX12ActivePreSkinTextureOverride *active,
	std::vector<ID3D12Resource*> *releaseResources);


void ReleaseMovedPreSkinResources(std::vector<ID3D12Resource*> *resources);


void ClearActivePreSkinTextureOverridesLocked(
	std::vector<ID3D12Resource*> *releaseResources);


void StoreActivePreSkinTextureOverrideLocked(
	const std::wstring &section, const DX12ActivePreSkinTextureOverride &active,
	std::vector<ID3D12Resource*> *releaseResources);


bool DX12ModMayNeedPreSkinIaViewExpansion(
	const D3D12_VERTEX_BUFFER_VIEW *views, const bool *hasViews, UINT count);


bool DX12ModFindActivePreSkinProducerForOutput(
	ID3D12Resource *outputResource, UINT64 outputByteWidth, UINT outputStride,
	DX12ModPreSkinProducerSummary *summary);



class DX12PreSkinSrvHashResult

{

public:
	uint32_t descriptorHash = 0;
	UINT64 sourceOffset = 0;
	UINT64 viewBytes = 0;
	UINT stride = 0;
};


class DX12LoadedResource;


struct DX12PreSkinSrvPositiveCacheValue
{
	DX12LoadedSrvView view;
	UINT64 reloadGeneration = 0;
};


// Cross-frame cache for patched CBV buffers.
// This avoids the first CreateCommittedResource call on every frame.
// Identical CBV inputs reuse the upload buffer and CBV descriptor.
//
// The key deliberately holds only what the *result* depends on: the patched
// content (contentHash, verified byte-for-byte on hit) plus the descriptor shape
// the cached CBV was created with (viewBytes). Neither the source resource nor
// its offset is part of it. Games rewrite an UPLOAD CBV in place every frame (and
// rotate the arena it lives in), so keying on the source pointer/offset made an
// entry unreachable as soon as the game bound the same constants from a
// different allocation - the patch cache then degenerated into "create a
// committed resource per call", which is exactly what it exists to avoid. A
// comment at the store site already records one instance of this bug.
class DX12PreSkinCbvPatchCacheKey
{
public:
	UINT viewBytes = 0;
	UINT overrideVertexCount = 0;
	UINT64 contentHash = 0;

	bool operator<(const DX12PreSkinCbvPatchCacheKey &rhs) const
	{
		if (viewBytes != rhs.viewBytes) return viewBytes < rhs.viewBytes;
		if (overrideVertexCount != rhs.overrideVertexCount)
			return overrideVertexCount < rhs.overrideVertexCount;
		return contentHash < rhs.contentHash;
	}
};


class DX12PreSkinCbvPatchCacheEntry
{
public:
	// UPLOAD heap buffer holding the patched bytes. Kept immutable for the
	// entry's lifetime: an in-flight PreSkin dispatch reads it at execution
	// time, so its contents must never be rewritten under a live command list.
	ID3D12Resource *patchedResource = nullptr;
	// Slot in the shared pre-skin patch descriptor pool (non-shader-visible).
	// A hit copies this descriptor into the caller's heap; the GPU never reads
	// the pool itself, which is why slots can be recycled once entries are gone.
	D3D12_CPU_DESCRIPTOR_HANDLE cbvCpu = {};
	UINT64 generation = 0;                            // mod reload generation when created
	std::vector<unsigned char> patchedBytes;
};


inline std::map<DX12PreSkinCbvPatchCacheKey, DX12PreSkinCbvPatchCacheEntry> gPreSkinCbvPatchCache;

inline UINT64 gPreSkinCbvPatchCacheGeneration = 0;


inline std::set<UINT64> gPreSkinSrvNegativeCache;

inline std::set<UINT64> gPreSkinDescriptorPatchAbortCache;

inline SRWLOCK gPreSkinDescriptorPatchAbortLock = SRWLOCK_INIT;

inline std::map<UINT64, DX12PreSkinSrvPositiveCacheValue> gPreSkinSrvPositiveCache;

inline SRWLOCK gPreSkinSrvProbeCacheLock = SRWLOCK_INIT;


UINT64 DescriptorViewSize(const DX12DescriptorSummary &descriptor);

uint32_t HashComputeBufferBinding(const DX12CurrentComputeUavBinding &binding);

uint64_t HashComputeCbvListForProbe(
	const std::vector<DX12CurrentComputeUavBinding> &cbvs);


UINT64 HashWideString(UINT64 key, const std::wstring &text);


UINT64 HashComputeBindingLayout(
	UINT64 key, const DX12CurrentComputeUavBinding &binding, bool includeDescriptorHash);


uint64_t HashComputeCbvLayoutList(
	const std::vector<DX12CurrentComputeUavBinding> &cbvs);


UINT64 MakePreSkinDescriptorPatchAbortCacheKey(
	const Bunny::TextureOverrideConfig &config,
	const std::vector<DX12PreSkinSrvReplacementBinding> &srvReplacements,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs);


void StorePreSkinDescriptorPatchAbort(UINT64 key);


UINT64 MakePreSkinSrvStableProbeCacheKey(
	const DX12CurrentComputeUavBinding &srv,
	const Bunny::TextureOverrideConfig &config,
	UINT64 srvByteWidth);


void StorePreSkinSrvProbeNegative(UINT64 stableNegativeKey);

void StorePreSkinSrvProbePositive(
	UINT64 stableNegativeKey,
	const DX12PreSkinSrvPositiveCacheValue &value);


class DX12UavHashTextureOverrideMatch

{

public:
	std::shared_ptr<const Bunny::TextureOverrideConfig> config;
	uint32_t hash = 0;
	std::wstring resourceName;
	std::vector<DX12PreSkinSrvReplacementBinding> srvReplacements;
};


class DX12PreSkinTextureOverrideCandidate

{

public:
	std::shared_ptr<const Bunny::TextureOverrideConfig> config;
	uint32_t hash = 0;
	UINT64 identity = 0;
	std::wstring resourceName;
	UINT64 order = 0;
};


inline std::vector<DX12PreSkinTextureOverrideCandidate> gPreSkinTextureOverrides;

inline std::unordered_map<uint64_t, std::vector<size_t>> gPreSkinMatchCsTextureOverrideIndex;

inline std::unordered_map<std::wstring, std::vector<std::wstring>> gExplicitMatchCsResourceSections;


// DX12LoadedResource and gLoadedResources are declared in
// Core/ModState/DX12LoadedResourceState.h, reached through DX12Core.h at the top
// of this file. They used to be defined here, in the middle of a header that
// also defined everything before them, which forced every reader of the type to
// be textually included after this point.


class DX12RetiredLoadedResourceBatch

{

public:
	std::shared_ptr<DX12LoadedResourceMap> resources;
	LONG retirePresent = 0;
};

inline std::vector<DX12RetiredLoadedResourceBatch> gRetiredLoadedResources;

inline constexpr LONG RetiredLoadedResourcePresentDelay = 8;

class DX12ResidentResourceBuildResult
{
public:
	std::wstring name;
	UINT64 generation = 0;
	DX12LoadedResource resource;
	bool available = false;
};


class DX12PreSkinReplacementState

{

public:
	bool active = false;
	UINT rootParameterIndex = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE originalTable = {};
	ID3D12DescriptorHeap *descriptorHeap = nullptr;
	ID3D12DescriptorHeap *originalHeap = nullptr;
	ID3D12Resource *resource = nullptr;
	ID3D12Resource *outputVertexResource = nullptr;
	ID3D12Resource *originalOutputResource = nullptr;
	UINT64 originalOutputByteWidth = 0;
	UINT64 byteWidth = 0;
	UINT stride = 0;
	bool outputUavResized = false;
	// Set when resource/outputVertexResource is a loaded mod resource whose
	// uavState bookkeeping must follow the transitions the restore records
	// (the VLR scratch output is both the dispatch target and the IA-read
	// vertex source, so no separate vertex twin exists for it).
	DX12LoadedResource *loadedReplacement = nullptr;
	uint64_t computeShaderHash = 0;
	UINT64 bindingFingerprint = 0;
	uint32_t triggerHash = 0;
	bool hasActiveTextureOverride = false;
	Bunny::TextureOverrideConfig activeConfig;
	DX12ComputeUavProducer activeProducer;
	class TableRestore
	{
	public:
		UINT rootParameterIndex = 0;
		D3D12_GPU_DESCRIPTOR_HANDLE originalTable = {};
	};
	std::vector<TableRestore> tableRestores;
	ID3D12DescriptorHeap *patchHeap = nullptr;
	ID3D12DescriptorHeap *restoreCbvSrvUavHeap = nullptr;
	ID3D12DescriptorHeap *restoreSamplerHeap = nullptr;
	std::vector<ID3D12Resource*> temporaryResources;
};


// Sharded active-replacement table (per command list). A single global map
// plus one global mutation generation meant every pre-skin apply on one
// command list invalidated the restore TLS negative cache of EVERY other
// list, forcing all recording threads back onto the global exclusive
// gPreSkinLock on their next draw/dispatch - a DX11 single-thread
// assumption carried into the port. Every access already targets exactly
// one command-list key, so the table is sharded by list pointer: each
// shard has its own SRWLOCK and mutation generation, and apply / restore /
// forget only touch the owning list's shard and bump only that shard's
// generation. Cross-list invalidation now only hits lists hashing to the
// same shard (1/64), and the contended lock is shard-local.
class DX12PreSkinReplacementShard
{
public:
	SRWLOCK lock = SRWLOCK_INIT;
	std::unordered_map<ID3D12GraphicsCommandList*, DX12PreSkinReplacementState> entries;

	// Monotonic mutation generation for this shard's map. Every insert and
	// erase bumps it, so a command-list-local TLS negative cache can prove
	// "this list has no pending restore right now" without taking the shard
	// lock on every draw while a replacement is pending anywhere (DX11 has
	// no global lock on the draw path). Recording is single-threaded per
	// command list, so a TLS cache keyed by the list pointer plus its own
	// shard's generation is exact; inserts and erases on OTHER shards no
	// longer invalidate it.
	std::atomic<UINT64> mutationGeneration{0};
};

inline DX12PreSkinReplacementShard gPreSkinReplacementShards[64];

inline DX12PreSkinReplacementShard &PreSkinReplacementShardFor(
	ID3D12GraphicsCommandList *commandList)
{
	constexpr size_t kShardCount =
		sizeof(gPreSkinReplacementShards) / sizeof(gPreSkinReplacementShards[0]);
	const UINT_PTR key = reinterpret_cast<UINT_PTR>(commandList);
	return gPreSkinReplacementShards[(key >> 4) % kShardCount];
}

// Approximate "any replacement pending anywhere" probe. Maintained as a
// count of entries across all shards (incremented on insert of a new key,
// decremented on erase); readers only test zero / non-zero, so the count
// keeps the exact old flag semantics while the table is sharded.
// gHasActivePreSkinReplacement is shared with the binding flow in DX12HotPathState.h.

class DX12RetiredPreSkinResource
{
public:
	IUnknown *resource = nullptr;
	// GPU completion, rather than Present cadence, owns retired resources.
	// retirePresent remains only as a conservative fallback when signaling the
	// private queue fence is unavailable.
	ID3D12Fence *completionFence = nullptr;
	UINT64 completionValue = 0;
	LONG retirePresent = 0;
};

inline std::deque<DX12RetiredPreSkinResource> gRetiredPreSkinResources;

// Present maintenance is called once per frame. Avoid taking the retirement
// lock when the GPU has nothing pending to reclaim.
inline volatile LONG gHasRetiredPreSkinObjectsFast = 0;

inline constexpr LONG PreSkinRetiredObjectPresentDelay = 120;


class DX12PreSkinOutputResizeCacheEntry
{
public:
	class CompletionPoint
	{
	public:
		ID3D12Fence *fence = nullptr;
		UINT64 value = 0;
	};

	ID3D12Resource *originalResource = nullptr;
	ID3D12Resource *resizedResource = nullptr;
	ID3D12Resource *vertexResource = nullptr;
	UINT64 originalGpuVa = 0;
	UINT64 originalByteWidth = 0;
	// Readable extent of the original buffer as the game's consumer views see
	// it (the producer UAV view size). The fallback GPU-VA scan must only
	// redirect views inside this range: the same resource can pack other
	// streams (texcoords, normals) beyond the UAV view, and retargeting those
	// to the resized positions buffer corrupts them. Falls back to the
	// resource width (0) for preload-created entries that lack view info.
	UINT64 originalViewBytes = 0;
	UINT64 vertexGpuVa = 0;
	ID3D12DescriptorHeap *descriptorHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE descriptorCpu = {};
	std::vector<IUnknown*> pendingCommandLists;
	std::vector<CompletionPoint> completionPoints;
	UINT64 useSerial = 0;
	uint64_t producerTag = 0;
	bool redirectSuppressed = false;
};


inline SRWLOCK gPreSkinOutputResizeCacheLock = SRWLOCK_INIT;

inline std::map<DX12PreSkinOutputResizeCacheIdentity, DX12PreSkinOutputResizeCacheEntry>
	gPreSkinOutputResizeCache;

inline UINT64 gPreSkinOutputResizeCacheUseSerial = 0;

inline constexpr size_t PreSkinOutputResizeCacheCapacity = 32;

inline volatile LONG gHasPendingPreSkinOutputResizeSubmissionWorkFast = 0;

inline volatile LONG gHasPreSkinOutputResizeCacheEntriesFast = 0;

// Published VA extent of every entry in the fence-owned resize cache above.
// The IA bind gate (DX12WrapperRuntimeUtils::PreSkinRedirectPossible) has to
// answer "could any of these bound views be retargeted?" without taking
// gPreSkinOutputResizeCacheLock, which is exclusive-only and whose locked
// linear scan is the cost the gate exists to avoid. The extent is therefore
// mirrored here as [originalGpuVa, +max(originalByteWidth, requiredByteWidth)],
// a superset of the readable window the cache match itself tests
// (sourceOffset < readableBytes && sourceOffset < requiredByteWidth).
//
// Maintained under gPreSkinOutputResizeCacheLock, which is only ever released
// after the range lock, at the only two points that change the cache set: the
// single insert and ClearPreSkinOutputResizeCache. Evictions leave their range
// behind on purpose - a stale range only makes the gate more permissive, never
// less, which is the direction that cannot lose a redirect.
class DX12PreSkinOutputResizeCacheRange
{
public:
	UINT64 gpuVirtualAddress = 0;
	UINT64 width = 0;
};

inline SRWLOCK gPreSkinOutputResizeCacheRangeLock = SRWLOCK_INIT;

inline std::vector<DX12PreSkinOutputResizeCacheRange> gPreSkinOutputResizeCacheRanges;

inline volatile LONG gHasPreSkinOutputResizeCacheRangesFast = 0;

inline std::atomic<UINT64> gPreSkinOutputResizeCacheRangeGeneration{1};

inline std::atomic<UINT64> gPreSkinRedirectRangeGeneration{1};


void PublishPreSkinOutputResizeCacheRangeLocked(
	UINT64 originalGpuVa, UINT64 width);


void ClearPreSkinOutputResizeCacheRangesLocked();


IUnknown *PreSkinCommandListIdentity(IUnknown *commandList);


bool IsPreSkinOutputResizeCacheEntryReusable(
	const DX12PreSkinOutputResizeCacheEntry &entry);


void TrackPreSkinOutputResizeCacheEntryUse(
	DX12PreSkinOutputResizeCacheEntry *entry,
	IUnknown *commandListIdentity);


void ReleasePreSkinOutputResizeCacheEntry(
	DX12PreSkinOutputResizeCacheEntry *entry);


void ClearPreSkinOutputResizeCache();


bool AcquirePreSkinOutputResizeCacheEntry(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource,
	UINT64 requiredByteWidth, UINT stride, UINT elementCount,
	UINT64 originalViewBytes,
	ID3D12Resource **resizedResourceOut,
	ID3D12Resource **vertexResourceOut,
	ID3D12DescriptorHeap **descriptorHeapOut,
	D3D12_CPU_DESCRIPTOR_HANDLE *descriptorCpuOut,
	bool *cacheHitOut, UINT *ringSlotOut,
	bool allowReactivateSuppressed = true);


class DX12PreSkinDescriptorRing

{

public:
	ID3D12Device *device = nullptr;
	ID3D12DescriptorHeap *heap = nullptr;
	UINT capacity = 0;
	UINT offset = 0;
	UINT increment = 0;
	LONG present = -1;
};


class DX12RetiredPreSkinDescriptorHeap

{

public:
	ID3D12DescriptorHeap *heap = nullptr;
	ID3D12Fence *completionFence = nullptr;
	UINT64 completionValue = 0;
	LONG retirePresent = 0;
};


inline SRWLOCK gPreSkinDescriptorRingLock = SRWLOCK_INIT;

inline DX12PreSkinDescriptorRing gPreSkinDescriptorRing;

inline std::deque<DX12RetiredPreSkinDescriptorHeap> gRetiredPreSkinDescriptorHeaps;

// PreSkinDescriptorRingInitialCapacity / PreSkinDescriptorRingMaximumCapacity
// are declared in Core/ModState/DX12DrawSrvMirrorState.h with the draw-SRV
// mirror state that shares the ring limits.


class DX12PreSkinPendingSubmission

{

public:
	std::vector<IUnknown*> resources;
	std::vector<ID3D12DescriptorHeap*> descriptorHeaps;
};


class DX12PreSkinReleaseBatch

{

public:
	std::vector<IUnknown*> resources;
	std::vector<ID3D12DescriptorHeap*> descriptorHeaps;
	std::vector<ID3D12Fence*> fences;
	std::vector<ID3D12CommandQueue*> queues;
};


inline SRWLOCK gPreSkinRetireLock = SRWLOCK_INIT;

// RetirePreSkinDescriptorHeap is declared in
// Core/ModState/DX12DrawSrvMirrorState.h, whose session state releases its heap
// through it; that header must be includable on its own, so the declaration
// lives there rather than here.

inline std::unordered_map<IUnknown*, DX12PreSkinPendingSubmission> gPendingPreSkinSubmissions;

inline volatile LONG gHasPendingPreSkinSubmissionWorkFast = 0;

// Recycling bookkeeping for the pre-skin descriptor ring (guarded by
// gPreSkinRetireLock). The ring's transient mirrors only have to survive
// until every command list that recorded against them has been submitted
// AND the GPU has consumed that submission; once both hold, a heap's
// offsets can be rewound instead of growing the ring to its million-
// descriptor cap and rebuilding a shader-visible heap every few seconds.
//
// gPreSkinRetainedHeapListCounts: how many unsubmitted command-list buckets
// still reference each heap (incremented on retain, decremented when the
// bucket leaves the pending table at submission or list teardown).
// gPreSkinHeapCompletionPoints: queue-fence points of the submissions that
// drained those buckets; a point is complete when its fence value passed
// (present-count fallback when no fence could be signaled).
class DX12PreSkinHeapCompletionPoint
{
public:
	ID3D12Fence *fence = nullptr;
	UINT64 value = 0;
	LONG submittedPresent = 0;
};

inline std::unordered_map<ID3D12DescriptorHeap*, LONG> gPreSkinRetainedHeapListCounts;

inline std::unordered_map<ID3D12DescriptorHeap*, std::vector<DX12PreSkinHeapCompletionPoint>>
	gPreSkinHeapCompletionPoints;
void PublishPendingPreSkinSubmissionWorkLocked();


void ReleasePreSkinReleaseBatch(DX12PreSkinReleaseBatch *batch);


void MovePendingPreSkinSubmission(
	DX12PreSkinPendingSubmission *source,
	DX12PreSkinPendingSubmission *target);


void MovePendingPreSkinSubmissionForCommandListLocked(
	IUnknown *identity,
	DX12PreSkinPendingSubmission *target);


void CleanupRetiredPreSkinObjectsLocked(
	DX12PreSkinReleaseBatch *releaseBatch);



bool DX12ModResolvePreSkinOutputResizeCacheByGpuVa(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa, DX12PreSkinOutputResizeBinding *binding);


class DX12PreSkinOutputResizeQueueFence
{
public:
	ID3D12Fence *fence = nullptr;
	UINT64 nextValue = 0;
};


class DX12PreSkinOutputResizeSubmittedUse
{
public:
	DX12PreSkinOutputResizeCacheIdentity key;
};


inline SRWLOCK gPreSkinOutputResizeQueueFenceLock = SRWLOCK_INIT;

inline std::unordered_map<ID3D12CommandQueue*, DX12PreSkinOutputResizeQueueFence>
	gPreSkinOutputResizeQueueFences;


bool AcquirePreSkinOutputResizeSubmissionFence(
	ID3D12CommandQueue *queue, ID3D12Fence **fenceOut, UINT64 *valueOut);


// Returns one caller-owned completion fence when requested. Retirement can
// share this signal with the resize cache, keeping submission bookkeeping to
// one queue Signal per ExecuteCommandLists.
bool MarkPreSkinOutputResizeCacheUsesSubmitted(
	ID3D12CommandQueue *queue,
	UINT numCommandLists,
	ID3D12CommandList *const *commandLists,
	ID3D12Fence **completionFenceOut = nullptr,
	UINT64 *completionValueOut = nullptr);


void DX12ModAbandonPreSkinOutputResizeCacheUses(
	ID3D12GraphicsCommandList *commandList);


void DX12ModTrackPreSkinOutputResizeCacheUse(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *vertexResource);



void RetirePreSkinResource(ID3D12Resource *resource);



// Ring-heap recycling helpers (defined in DX12PreSkinRuntime.cpp); the
// bundle mirror sessions adopt retired heaps through the same drain checks.
bool IsPreSkinRingHeapReusableLocked(
	ID3D12DescriptorHeap *heap, UINT minCapacity);
void ClearPreSkinHeapCompletionPointsLocked(
	ID3D12DescriptorHeap *heap, std::vector<ID3D12Fence*> *fencesOut);


// RetainPreSkinDescriptorHeapForCommandList is declared in
// Core/ModState/DX12DrawSrvMirrorState.h, whose mirror state retains session
// heaps through it.


void DX12ModNotifyCommandListsSubmitted(
	ID3D12CommandQueue *queue, UINT numCommandLists, ID3D12CommandList *const *commandLists);

bool DX12ModNeedsCommandListSubmissionNotifications();

void DX12MarkLoadedUavWritePending(ID3D12GraphicsCommandList *commandList, ID3D12Resource *uavResource);
void DX12NotifyLoadedUavWritesSubmitted(UINT numCommandLists, ID3D12CommandList *const *commandLists);
void DX12ForgetPendingPersistentCopySnapshotsForCommandList(ID3D12GraphicsCommandList *commandList);
void DX12ClearPendingUavWrites();
bool DX12HasPendingUavWrites();

void DX12ModRunPresentMaintenance();




enum class DX12PsoKind
{
	Graphics,
	Compute
};


void ProcessDx12KeyBindingsForFrame(IDXGISwapChain *swapChain, const std::optional<DX12FrameInput> &input);


inline std::atomic<int> gConfiguredIniParamsRegister{ migoto::DefaultIniParamsRegister };

class DX12GraphicsStreamState;

class DX12StoredPso
{
public:
	DX12StoredPso() = default;
	// Descriptors point into the vectors below. An implicit copy duplicates
	// the vectors but leaves the descriptor pointers targeting the source.
	// Publication transfers storage; creation snapshots explicitly copy/rebind.
	DX12StoredPso(const DX12StoredPso&) = delete;
	DX12StoredPso &operator=(const DX12StoredPso&) = delete;
	DX12StoredPso(DX12StoredPso&&) noexcept = default;
	DX12StoredPso &operator=(DX12StoredPso&&) noexcept = default;

	void RebindOwnedPointers()
	{
		graphicsDesc.VS = {vsBytecode.empty() ? nullptr : vsBytecode.data(), vsBytecode.size()};
		graphicsDesc.PS = {psBytecode.empty() ? nullptr : psBytecode.data(), psBytecode.size()};
		graphicsDesc.DS = {dsBytecode.empty() ? nullptr : dsBytecode.data(), dsBytecode.size()};
		graphicsDesc.HS = {hsBytecode.empty() ? nullptr : hsBytecode.data(), hsBytecode.size()};
		graphicsDesc.GS = {gsBytecode.empty() ? nullptr : gsBytecode.data(), gsBytecode.size()};
		computeDesc.CS = {csBytecode.empty() ? nullptr : csBytecode.data(), csBytecode.size()};
		for (size_t i = 0; i < inputElements.size(); ++i)
			if (inputElements[i].SemanticName)
				inputElements[i].SemanticName = inputSemantics[i].c_str();
		graphicsDesc.InputLayout = {inputElements.empty() ? nullptr : inputElements.data(),
			static_cast<UINT>(inputElements.size())};
		for (size_t i = 0; i < streamOutputEntries.size(); ++i)
			if (streamOutputEntries[i].SemanticName)
				streamOutputEntries[i].SemanticName = streamOutputSemantics[i].c_str();
		graphicsDesc.StreamOutput.pSODeclaration = streamOutputEntries.empty() ? nullptr : streamOutputEntries.data();
		graphicsDesc.StreamOutput.NumEntries = static_cast<UINT>(streamOutputEntries.size());
		graphicsDesc.StreamOutput.pBufferStrides = streamOutputStrides.empty() ? nullptr : streamOutputStrides.data();
		graphicsDesc.StreamOutput.NumStrides = static_cast<UINT>(streamOutputStrides.size());
		const D3D12_CACHED_PIPELINE_STATE cache = {
			cachedPsoBytes.empty() ? nullptr : cachedPsoBytes.data(), cachedPsoBytes.size()};
		if (kind == DX12PsoKind::Graphics)
			graphicsDesc.CachedPSO = cache;
		else
			computeDesc.CachedPSO = cache;
	}

	DX12PsoKind kind = DX12PsoKind::Graphics;
	ID3D12Device *device = nullptr;
	ID3D12RootSignature *graphicsRootSignature = nullptr;
	ID3D12RootSignature *computeRootSignature = nullptr;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsDesc = {};
	D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc = {};
	std::shared_ptr<const DX12GraphicsStreamState> stream;
	std::vector<unsigned char> vsBytecode;
	std::vector<unsigned char> psBytecode;
	std::vector<unsigned char> dsBytecode;
	std::vector<unsigned char> hsBytecode;
	std::vector<unsigned char> gsBytecode;
	std::vector<unsigned char> csBytecode;
	std::vector<D3D12_INPUT_ELEMENT_DESC> inputElements;
	std::vector<std::string> inputSemantics;
	std::vector<D3D12_SO_DECLARATION_ENTRY> streamOutputEntries;
	std::vector<std::string> streamOutputSemantics;
	std::vector<UINT> streamOutputStrides;
	std::vector<unsigned char> cachedPsoBytes;
	using CallerPipelineKey = std::tuple<std::vector<std::wstring>, DX12CallerInputLayout, UINT64, DX12CallerTargetKey>;
	std::map<CallerPipelineKey, DX12CallerPipelineEntry> callerPipelines;
	UINT64 callerPipelineGeneration = 0;
	std::shared_ptr<const DX12BinaryPipeline> replacement;
	std::shared_ptr<const DX12BinaryPipeline> previousReplacement;
	UINT64 replacementNoopGeneration = 0;
	bool skipDraw = false;
	bool skipDispatch = false;
	UINT64 skipGeneration = 0;
	// The "PSO-create-time compiled Mod Plan" trio (cachedDrawTargetPlan /
	// drawTargetPlanGeneration / drawTargetPlanResolved) was removed here: it was
	// declared with a comment promising it eliminates per-draw config
	// rediscovery, but nothing ever wrote or read it.
};


void DX12ModRecordGraphicsPipelineState(ID3D12Device *device, ID3D12PipelineState *pipeline,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, std::shared_ptr<const DX12GraphicsStreamState> stream);
HRESULT DX12CreateDerivedGraphicsPipeline(const DX12StoredPso &source,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, ID3D12PipelineState **result, Bunny::DX12ExtendedPipelineOverrides overrides = {});
void DX12AttachDerivedCallerPsoSnapshot(ID3D12PipelineState *pipeline, const DX12StoredPso &source,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, Bunny::DX12ExtendedPipelineOverrides overrides = {});
bool DX12TryCopyDerivedCallerPsoSnapshot(ID3D12PipelineState *pipeline, DX12StoredPso *outStored,
	Bunny::DX12ExtendedPipelineOverrides *outOverrides);

inline std::unordered_map<ID3D12PipelineState*, DX12StoredPso> gPsoRecords;


void ReleaseLoadedResourcesLocked();

bool ResourceConfigLooksLikeBuffer(const Bunny::ResourceConfig &config);
bool SupportsModBufferView(ID3D12Device *device, DXGI_FORMAT format, bool writable);
bool IsPersistentRwTextureConfig(const Bunny::ResourceConfig &config);
DX12LoadedResource *EnsurePersistentRwTexture(
	ID3D12Device *device, const std::wstring &name,
	std::shared_ptr<const DX12TextureView> *view = nullptr);


std::vector<DX12VertexLimitRaiseConfig> CollectVertexLimitRaiseConfigs(
	const Bunny::TextureOverrideMap &textureOverrides);


uint64_t GetPreSkinCsHash(const Bunny::TextureOverrideConfig &config);


bool IsComputePreSkinTextureOverride(const Bunny::TextureOverrideConfig &config);
void DX12ConfigureNativePaletteTracking(bool enabled, bool gpuHistory = false);
void DX12PrewarmNativeGpuPalettePool(IDXGISwapChain *swapChain);
bool DX12ObserveNativePalette(ID3D12GraphicsCommandList *commandList,
	const Bunny::TextureOverrideConfig &config, const DX12CurrentComputeUavBinding &palette,
	std::vector<unsigned char> &packet, UINT64 *sourceGeneration = nullptr, DX12NativeDrawPaletteUpload *gpu = nullptr);
void DX12PublishNativePaletteRecording(ID3D12GraphicsCommandList *commandList,
	const Bunny::TextureOverrideConfig &config, UINT64 sourceGeneration, UINT64 reloadGeneration,
	UINT stride, const std::vector<unsigned char> &bytes);
void DX12PublishNativeDrawPalette(
	const DX12DescriptorSummary &output, UINT64 reloadGeneration, UINT stride,
	std::vector<unsigned char> bytes, DX12NativeDrawPaletteUpload gpu = {}, uint32_t role = 0, uint32_t peer = 0);
bool DX12AcquireNativeDrawPalette(ID3D12Device *device, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12NativeDrawPaletteUpload *upload, bool previousFrame = false, ID3D12GraphicsCommandList *consumer = nullptr,
	bool peer = false);


class DX12PreSkinCandidateIdentityUtils
{
public:
	static UINT64 HashWideString(UINT64 hash, const std::wstring &value)
	{
		std::wstring normalized =
			Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(value));
		hash = HashCombine64(hash, normalized.size());
		for (wchar_t ch : normalized)
			hash = HashCombine64(hash, static_cast<UINT64>(ch));
		return hash;
	}

	static UINT64 Build(
		const Bunny::TextureOverrideConfig &config, uint32_t bucketHash,
		UINT64 order)
	{
		UINT64 identity = 0x84d56f03b18a6c25ull;
		identity = HashCombine64(identity, bucketHash);
		identity = HashCombine64(identity, config.hash);
		identity = HashCombine64(identity, GetPreSkinCsHash(config));
		identity = HashCombine64(identity, config.hasCsHash ? 1 : 0);
		identity = HashCombine64(identity, config.hasMatchPriority ? 1 : 0);
		identity = HashCombine64(identity, static_cast<UINT64>(config.matchPriority));
		identity = HashWideString(identity, config.section);
		identity = HashWideString(identity, config.originalSection);
		identity = HashWideString(identity, config.sourcePath);
		identity = HashWideString(identity, config.sourceDir);
		identity = HashWideString(identity, config.iniNamespace);
		for (const auto &expected : config.preSkinMatchCsSrvHashes) {
			identity = HashCombine64(identity, expected.first);
			identity = HashCombine64(identity, expected.second);
		}
		for (const auto &replacement : config.preSkinCsSrvResources) {
			identity = HashCombine64(identity, replacement.first);
			identity = HashWideString(identity, replacement.second);
		}
		identity = HashCombine64(identity, order);
		return identity ? identity : 0x6c8e9cf570932bd1ull;
	}
};


// Plan step 3.1: decide which TextureOverride sections are unconditional
// static texture replacements. A section qualifies when it only replaces the
// texture content (drawReplaceThisResource set), never observes the draw call
// (no draw-context match filters, no match_cs / pre-skin dependency), and runs
// no command lists or actions that could depend on the original texture.
bool TextureOverrideIsStaticReplacement(
	const Bunny::TextureOverrideConfig &config);


inline std::shared_ptr<DX12StaticTextureReplacementTable>
BuildDx12StaticTextureReplacementTable(
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, uint32_t> &textureOverrideSectionIds)
{
	std::shared_ptr<DX12StaticTextureReplacementTable> table =
		std::make_shared<DX12StaticTextureReplacementTable>();
	bool allStatic = true;
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			// Exact replacements still publish the game's logical descriptor. A
			// dimension rule needs that descriptor checked on the draw path.
			if (config.dimensions)
				allStatic = false;
			if (!config.hash)
				continue;
			if (TextureOverrideIsStaticReplacement(config)) {
				DX12StaticTextureReplacementEntry entry;
				entry.hash = config.hash;
				entry.resourceName = config.drawReplaceThisResource;
				auto sectionId =
					textureOverrideSectionIds.find(config.section);
				entry.sectionId =
					sectionId != textureOverrideSectionIds.end() ?
						sectionId->second : 0;
				table->byHash[config.hash] = std::move(entry);
				continue;
			}
			if (table->byHash.find(config.hash) != table->byHash.end()) {
				// A dynamic override exists for a hash we already classified as
				// static: the hash is ambiguous, fall back to draw-time matching.
				table->byHash.erase(config.hash);
			}
			allStatic = false;
		}
	}
	table->enabled = !table->byHash.empty();
	// The draw path may skip descriptor candidate matching only when every
	// descriptor-relevant hashed texture override is static. A shader
	// override that carries no descriptor targets never reads descriptors,
	// so it does not block this; one that does read descriptor hashes goes
	// through target plans that still carry hasDescriptorTargets, which the
	// draw short-circuit checks before consulting this flag.
	table->allDescriptorOverridesStatic = table->enabled && allStatic;
	return table;
}


// Plan step 3.2: decide which TextureOverride sections are unconditional
// static geometry (IB/VB) replacements. A section qualifies when it only
// swaps geometry (indexBufferResource / vertexBufferResources set), never
// observes the draw call, never skips the original draw, and runs no command
// lists or actions. A hash shared by any non-static override falls back to
// the draw-time path for every section using it. The whole table is
// disabled when any shader override reads IA checktextureoverride results:
// those control flows must keep matching against the original bindings.
inline std::shared_ptr<DX12StaticIaReplacementTable>
BuildDx12StaticIaReplacementTable(
	const Bunny::TextureOverrideMap &textureOverrides,
	bool hasShaderIaTextureOverrideTriggers)
{
	std::shared_ptr<DX12StaticIaReplacementTable> table =
		std::make_shared<DX12StaticIaReplacementTable>();
	if (hasShaderIaTextureOverrideTriggers)
		return table;
	for (const auto &bucket : textureOverrides) {
		const uint32_t hash = bucket.first;
		if (!hash)
			continue;
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			const bool hasIaSwap =
				!config.indexBufferResource.empty() ||
				!config.vertexBufferResources.empty();
			// Plain ib/vb assignments also produce SetIndexBuffer and
			// SetVertexBuffer actions. They describe the same geometry
			// replacement as the resource fields. Draw-dependent actions
			// still keep a section on the dynamic path.
			const bool hasNonGeometryAction = std::any_of(
				config.actions.begin(), config.actions.end(),
				[](const Bunny::CommandListAction &action) {
					if (action.kind != Bunny::CommandListActionKind::SetIndexBuffer &&
						action.kind != Bunny::CommandListActionKind::SetVertexBuffer)
						return true;
					return action.sourceTarget.has_value() || action.bufferRegion != nullptr ||
						action.poolReference != nullptr || action.preserveIaOnNull ||
						action.phase != Bunny::CommandListActionPhase::Default ||
						action.target.HasDynamicTarget() ||
						action.copyOptions != Bunny::ResourceCopyOptionFlags::None;
				});
			const bool clean =
				!config.handlingSkip && !config.matchIndexedDraw &&
				!config.nativePaletteDrawCapture && !config.explicitNullBindings &&
				!config.hasMatchVertexCount && !config.hasMatchIndexCount &&
				!config.hasMatchInstanceCount && !config.hasMatchFirstVertex &&
				!config.hasMatchFirstIndex && !config.hasMatchFirstInstance &&
				!config.hasMatchUavBytes &&
				!config.hasCsHash &&
				config.preSkinMatchCsSrvHashes.empty() &&
				config.preSkinCsSrvResources.empty() &&
				!config.hasVertexLimitRaise &&
				config.commandLists.pre.empty() &&
				config.commandLists.main.empty() &&
				config.commandLists.post.empty() &&
				!hasNonGeometryAction &&
				config.drawReplaceThisResource.empty();
			bool eligible = hasIaSwap && clean;
			if (!config.indexBufferResource.empty()) {
				auto inserted = table->indexByHash.emplace(
					hash, config.indexBufferResource);
				if (!inserted.second &&
				    inserted.first->second != config.indexBufferResource)
					eligible = false;
			}
			for (const auto &vb : config.vertexBufferResources) {
				if (vb.first >= 32)
					continue;
				const uint64_t key =
					(static_cast<uint64_t>(vb.first) << 32) |
					hash;
				auto inserted = table->vertexByHashAndSlot.emplace(key, vb.second);
				if (!inserted.second && inserted.first->second != vb.second)
					eligible = false;
			}
			if (!eligible) {
				// All sections for this hash share one bucket. A later section
				// cannot make a conflicting or draw-dependent binding static.
				table->indexByHash.erase(hash);
				for (UINT slot = 0; slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++slot)
					table->vertexByHashAndSlot.erase((uint64_t{slot} << 32) | hash);
				break;
			}
		}
	}
	table->enabled =
		!table->indexByHash.empty() || !table->vertexByHashAndSlot.empty();
	DX12_LOG("DX12StaticIaReplacement",
		"enabled=%d,indexEntries=%zu,vertexEntries=%zu,blockedByShaderIaTriggers=%d",
		table->enabled ? 1 : 0,
		table->indexByHash.size(),
		table->vertexByHashAndSlot.size(),
		hasShaderIaTextureOverrideTriggers ? 1 : 0);
	return table;
}




void BuildDx12ExplicitMatchCsResourceIndex(
	const Bunny::TextureOverrideMap &textureOverrides,
	std::unordered_map<std::wstring, std::vector<std::wstring>> *resourceSections);


bool HasPreSkinTextureOverrideCandidates(
	const Bunny::TextureOverrideMap &textureOverrides,
	std::unordered_set<uint64_t> *matchCsHashes,
	bool *hasVlrWithoutMatchCs,
	bool *hasExplicitMatchCsUavBytes);



bool ResourceBlockedByInactiveExplicitMatchCsLocked(
	const std::wstring &resourceName,
	const std::unordered_set<std::wstring> &activePreSkinSections);


void BuildDx12VlrResourceCandidates(
	const Bunny::ResourceMap &resources,
	const std::unordered_map<std::wstring, std::vector<std::wstring>> &explicitMatchCsResourceSections,
	std::vector<std::wstring> *resourceCandidates);


void ClearPreSkinRuntimeState();



bool ProducerMatchesReplacementTarget(
	const DX12ComputeUavProducer &producer, const DX12VertexLimitRaiseConfig &vlr);


void SetBasePaths(const wchar_t *configPath);


void DX12ModScheduleInitialLoad(const wchar_t *configPath,
	std::optional<int> configInitDelaySeconds, bool skipEarlyIncludes);


void DX12ModMaybeRunDeferredInitialLoad();


void ReleaseStoredPso(DX12StoredPso *record);
void DX12DetachPipelineRecordLocked(ID3D12PipelineState *pipeline, DX12StoredPso &previous);
void DX12ModForgetHuntMarkingPipeline(ID3D12PipelineState *pipeline);


void StoreShaderBytecode(
	const D3D12_SHADER_BYTECODE &source, std::vector<unsigned char> *storage,
	D3D12_SHADER_BYTECODE *target);


void DeepCopyGraphicsDesc(
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC *source, DX12StoredPso *record);


void DeepCopyComputeDesc(
	const D3D12_COMPUTE_PIPELINE_STATE_DESC *source, DX12StoredPso *record);


uint64_t DX12ModHashShaderBytecode(const void *data, size_t size);


bool IsVlrBufferResizeCandidate(
	const D3D12_RESOURCE_DESC &desc, const DX12VertexLimitRaiseConfig &vlr);


bool AdjustBufferResourceDescCommon(D3D12_RESOURCE_DESC *desc, const char *source);


bool DX12ModAdjustBufferResourceDesc(D3D12_RESOURCE_DESC *desc, const char *source);


bool DX12ModAdjustBufferResourceDesc1(D3D12_RESOURCE_DESC1 *desc, const char *source);


class DX12ExpandedPreSkinBufferPrivateData
{
public:
	UINT version = 1;
	UINT vertexStride = 0;
	UINT uavStride = 0;
	UINT reserved = 0;
	UINT64 outputByteWidth = 0;
};


inline const GUID DX12ExpandedPreSkinBufferPrivateDataGuid =
	{0x2ce8d27c, 0xdd3f, 0x4d84, {0xa8, 0x9d, 0x7f, 0xb7, 0xf4, 0x85, 0xe0, 0x9f}};


bool DX12ModResolveExpandedPreSkinBufferWidth(
	ID3D12Resource *resource, UINT vertexStride, UINT64 *outputByteWidth);


bool DX12ModAdjustUavDesc(
	ID3D12Resource *resource, D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, const char *source);


bool CommandListActionHasRuntimeEffect(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting);

bool TextureOverrideMatchesIaBinding(
	const Bunny::TextureOverrideConfig &config, bool indexBuffer, uint32_t vertexSlot);

void BuildDx12IaTextureOverrideIndex(
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, uint32_t> &textureOverrideSectionIds,
	const std::unordered_map<std::wstring, bool> &textureOverridePreEffect,
	const std::unordered_map<std::wstring, bool> &textureOverridePostEffect,
	std::vector<DX12IaTextureOverrideCandidate> *iaTextureOverrides,
	std::unordered_map<uint32_t, std::vector<size_t>> *indexTextureOverrideIndex,
	std::unordered_map<UINT64, std::vector<size_t>> *vertexTextureOverrideIndex,
	std::unordered_map<uint32_t, std::vector<size_t>> *anyVertexTextureOverrideIndex,
	std::unordered_map<UINT64, std::vector<size_t>> *mergedVertexTextureOverrideIndex,
	std::vector<size_t> *indexTextureOverridePrefilterIndex,
	std::unordered_map<uint32_t, std::vector<size_t>> *indexTextureOverridePrefilterByIndexCount,
	std::unordered_map<uint32_t, std::vector<size_t>> *vertexTextureOverridePrefilterIndex,
	std::vector<size_t> *anyVertexTextureOverridePrefilterIndex,
	std::unordered_map<uint32_t, std::vector<size_t>> *anyVertexTextureOverridePrefilterByVertexCount,
	std::unordered_map<uint32_t, std::vector<size_t>> *mergedVertexTextureOverridePrefilterIndex,
	std::unordered_map<UINT64, std::vector<size_t>> *vertexTextureOverridePrefilterByVertexCount,
	std::unordered_map<UINT64, std::vector<size_t>> *mergedVertexTextureOverridePrefilterByVertexCount);

void BuildDx12CompiledTextureOverridePlans(
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, uint32_t> &textureOverrideSectionIds,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	std::unordered_map<uint32_t, DX12CompiledTextureOverridePlan> *compiledPlans);

DX12InterpretedTextureActionsPlan BuildDx12InterpretedTextureActionsPlan(
	const std::vector<Bunny::CommandListAction> &actions,
	bool computeParameters = false,
	const std::unordered_map<std::wstring, bool> *commandListPostRuntimeEffect = nullptr,
	const std::unordered_set<std::wstring, CaseInsensitiveWStringHash, CaseInsensitiveWStringEqual> *commandListProxyDestinations = nullptr);

void BuildDx12CompiledShaderOverridePlans(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::ShaderRegexMap &shaderRegexes,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	std::unordered_map<std::wstring, DX12CompiledShaderOverridePlan> *compiledPlans);

void BuildDx12CompiledCommandListPlans(
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, DX12CompiledCommandListPlan> *compiledPlans,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


inline std::shared_ptr<DX12StaticTextureReplacementTable>
BuildDx12StaticTextureReplacementTable(
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, uint32_t> &textureOverrideSectionIds);

// Plan step 3.2: write-time (bind-time) static IA replacement table.
inline std::shared_ptr<DX12StaticIaReplacementTable>
BuildDx12StaticIaReplacementTable(
	const Bunny::TextureOverrideMap &textureOverrides,
	bool hasShaderIaTextureOverrideTriggers);

bool CommandListHasRuntimeEffect(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting);


bool CommandListHasTextureOverrideTrigger(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool CommandListActionHasTextureOverrideTrigger(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool CommandListActionHasDescriptorTextureOverrideTrigger(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool CommandListActionHasIaTextureOverrideTrigger(
	const Bunny::CommandListAction &action,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);



bool CommandListLinksHaveTextureOverrideTrigger(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool TargetNeedsDescriptorBindings(const Bunny::CommandListTarget &target);


bool TargetNeedsIaBindings(const Bunny::CommandListTarget &target);


bool CommandListHasDescriptorTextureOverrideTrigger(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool CommandListHasIaTextureOverrideTrigger(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	std::set<std::wstring> *visiting,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);




bool CommandListLinksHaveDescriptorTextureOverrideTrigger(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool CommandListLinksHaveIaTextureOverrideTrigger(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderOverrideHasTextureOverrideTrigger(
	const Bunny::ShaderOverrideConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderOverridesHaveTextureOverrideTrigger(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderOverrideHasDescriptorTextureOverrideTrigger(
	const Bunny::ShaderOverrideConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderOverridesHaveDescriptorTextureOverrideTrigger(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderOverrideHasIaTextureOverrideTrigger(
	const Bunny::ShaderOverrideConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderOverridesHaveIaTextureOverrideTrigger(
	const Bunny::ShaderOverrideMap &shaderOverrides,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderRegexHasTextureOverrideTrigger(
	const Bunny::ShaderRegexConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderRegexesHaveTextureOverrideTrigger(
	const Bunny::ShaderRegexMap &shaderRegexes,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderRegexHasExecutableCommands(const Bunny::ShaderRegexConfig &group, bool hasTextureOverrides);
bool ShaderRegexesHaveExecutableGroup(
	const Bunny::ShaderRegexMap &shaderRegexes, bool hasTextureOverrides);


bool ShaderRegexHasDescriptorTextureOverrideTrigger(
	const Bunny::ShaderRegexConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderRegexesHaveDescriptorTextureOverrideTrigger(
	const Bunny::ShaderRegexMap &shaderRegexes,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderRegexHasIaTextureOverrideTrigger(
	const Bunny::ShaderRegexConfig &config,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *triggerCache,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool ShaderRegexesHaveIaTextureOverrideTrigger(
	const Bunny::ShaderRegexMap &shaderRegexes,
	const Bunny::CommandListMap &commandLists,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool TextureOverridesHaveDrawSrvReplacement(
	const Bunny::TextureOverrideMap &textureOverrides);



unsigned Dx12CommandBindingProperties(const Bunny::CommandListAction &action, UINT64 *readIaSlots = nullptr,
	MigotoCommandVmUtils::BindingScope scope = MigotoCommandVmUtils::BindingScope::All);
float DX12PresentIaProperty(ID3D12Device *device, const std::wstring &name, bool vertex, migoto::ResourceProperty property,
	const DrawCallParameters &call);
bool DrawCommandsNeedIaState(const Bunny::CommandListMap &lists,
	const Bunny::ShaderOverrideMap &shaders, const Bunny::TextureOverrideMap &textures,
	const Bunny::ShaderRegexMap &regexes);

bool CompiledShaderOverridePlansNeedResidentIaState(
	const std::unordered_map<std::wstring, DX12CompiledShaderOverridePlan> &plans);



bool CommandListLinksHaveRuntimeEffect(
	const std::vector<std::wstring> &links,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache);


bool TextureOverrideActionsHaveRuntimeEffect(
	const Bunny::TextureOverrideConfig &config,
	bool executeDrawActions,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache);


void BuildDx12RuntimeEffectIndexes(
	const Bunny::TextureOverrideMap &textureOverrides,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *commandListEffect,
	std::unordered_map<std::wstring, bool> *textureOverridePreEffect,
	std::unordered_map<std::wstring, bool> *textureOverridePostEffect,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool AnyRuntimeEffectInMap(
	const std::unordered_map<std::wstring, bool> &effects);


bool CommandListHasPhaseRuntimeEffect(
	const std::wstring &name,
	bool includePost,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting,
	bool anyTextureOverridePreEffect,
	bool anyTextureOverridePostEffect);


bool CommandListActionHasPhaseRuntimeEffect(
	const Bunny::CommandListAction &action,
	bool includePost,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, bool> *effectCache,
	std::set<std::wstring> *visiting,
	bool anyTextureOverridePreEffect,
	bool anyTextureOverridePostEffect);



void BuildDx12CommandListPhaseRuntimeEffectIndexes(
	const Bunny::CommandListMap &commandLists,
	const DX12CustomShaderElementMap &elements,
	const std::unordered_map<std::wstring, bool> &textureOverridePreEffect,
	const std::unordered_map<std::wstring, bool> &textureOverridePostEffect,
	std::unordered_map<std::wstring, bool> *commandListPreEffect,
	std::unordered_map<std::wstring, bool> *commandListPostEffect,
	const Bunny::CommandListProxyGraph *proxyGraph = nullptr);


bool LookupRuntimeEffect(
	const std::unordered_map<std::wstring, bool> &effects,
	const std::wstring &section);


void BuildDx12TextureOverrideSectionIds(
	const Bunny::TextureOverrideMap &textureOverrides,
	std::unordered_map<std::wstring, uint32_t> *sectionIds);


inline void BindDx12RunTargets(DX12InterpretedTextureActionsPlan &plan,
	const std::vector<Bunny::CommandListAction> &actions,
	const DX12CommandExecutionRuntimeSnapshot &snapshot)
{
	for (size_t i = 0; i < actions.size(); ++i) {
		const auto &action = actions[i];
		if (action.kind != Bunny::CommandListActionKind::Run)
			continue;
		if (!snapshot.commandListProxyDestinations.empty() &&
			snapshot.commandListProxyDestinations.contains(std::wstring_view(action.commandList)))
			continue;
		if (plan.runTargets.empty())
			plan.runTargets.resize(actions.size());
		if (const auto found = snapshot.commandLists.find(action.commandList); found != snapshot.commandLists.end())
			plan.runTargets[i] = found->second;
	}
}

inline std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot>
BuildDx12CommandExecutionRuntimeSnapshot(
	const Bunny::ResourceMap &resources, const Bunny::FileTexturePoolMap &pools,
	DX12DrawOverrideGateConfig drawOverrideGate,
	const Bunny::CommandListMap &commandLists,
	const std::unordered_map<std::wstring, bool> &commandListRuntimeEffect,
	const std::unordered_map<std::wstring, bool> &commandListPreRuntimeEffect,
	const std::unordered_map<std::wstring, bool> &commandListPostRuntimeEffect,
	const Bunny::TextureOverrideMap &textureOverrides,
	const std::unordered_map<std::wstring, bool> &textureOverridePreRuntimeEffect,
	const std::unordered_map<std::wstring, bool> &textureOverridePostRuntimeEffect,
	const std::unordered_map<std::wstring, uint32_t> &textureOverrideSectionIds,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	const std::unordered_map<uint32_t, DX12CompiledTextureOverridePlan> &compiledTextureOverridePlans,
	const std::unordered_map<std::wstring, DX12CompiledShaderOverridePlan> &compiledShaderOverridePlans,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits = {},
	std::unordered_set<std::wstring> commandListProxyDestinations = {},
	std::vector<Bunny::CommandListTarget> autoCheckGraphicsSlots = {},
	std::vector<Bunny::CommandListTarget> autoCheckComputeSlots = {})
{
	std::shared_ptr<DX12CommandExecutionRuntimeSnapshot> snapshot =
		std::make_shared<DX12CommandExecutionRuntimeSnapshot>();
	snapshot->drawOverrideGate = std::move(drawOverrideGate);
	snapshot->autoCheckGraphicsSlots = std::move(autoCheckGraphicsSlots);
	snapshot->autoCheckComputeSlots = std::move(autoCheckComputeSlots);
	snapshot->frameLimits = std::move(frameLimits);
	snapshot->commandListProxyDestinations.reserve(commandListProxyDestinations.size());
	for (const auto &dest : commandListProxyDestinations)
		snapshot->commandListProxyDestinations.insert(dest);
	snapshot->tracksMatchFormat = std::ranges::any_of(pools, [](const auto &pool) { return pool.second->resource.matchFormat != UINT32_MAX; });
	snapshot->resourceProperties.reserve(resources.size());
	for (const auto &[name, config] : resources) {
		snapshot->tracksMatchFormat |= config.matchFormat != UINT32_MAX;
		std::wstring lowerName = Bunny::IniDocumentText::ToLower(name);
		if (config.drawLocalAlias) {
			snapshot->hasDrawLocalAliases = true;
			snapshot->drawLocalAliasKeys.insert(lowerName);
		}
		snapshot->resourceProperties.emplace(std::move(lowerName),
			DX12NamedResourcePropertyConfig{name, config.textureWidth, config.textureHeight,
				config.hasArraySize ? config.arraySize : UINT32_MAX, config.textureMipLevels,
				config.hasStride ? config.stride : UINT32_MAX, ParseDx12ResourceFormat(config.format),
				config.matchFormat, config.bindFlagsMask, config.drawLocalAlias});
	}
	snapshot->anyTextureOverridePreRuntimeEffect =
		AnyRuntimeEffectInMap(textureOverridePreRuntimeEffect);
	snapshot->anyTextureOverridePostRuntimeEffect =
		AnyRuntimeEffectInMap(textureOverridePostRuntimeEffect);
	snapshot->commandListRuntimeEffect = commandListRuntimeEffect;
	snapshot->commandListPreRuntimeEffect = commandListPreRuntimeEffect;
	snapshot->commandListPostRuntimeEffect = commandListPostRuntimeEffect;
	for (const auto &item : commandLists) {
		snapshot->commandLists.emplace(item.first, std::make_shared<const Bunny::CommandListConfig>(item.second));
	}
	for (const auto &[name, config] : snapshot->commandLists) {
		auto plan = BuildDx12InterpretedTextureActionsPlan(config->actions,
			Bunny::DX12CustomShaderElementParser::IsCustomShaderSectionName(config->section),
			&snapshot->commandListPostRuntimeEffect,
			&snapshot->commandListProxyDestinations);
		BindDx12RunTargets(plan, config->actions, *snapshot);
		snapshot->commandListActionPlans.emplace(config.get(), std::move(plan));
	}
	auto makeTriggered = [](
		const std::shared_ptr<const Bunny::TextureOverrideConfig> &config,
		uint32_t sectionId,
		bool preRuntimeEffect,
		bool postRuntimeEffect,
		bool indexBuffer,
		uint32_t vertexSlot) {
		DX12TriggeredTextureOverride triggered;
		triggered.config = config.get();
		triggered.sectionId = sectionId;
		triggered.preRuntimeEffect = preRuntimeEffect;
		triggered.postRuntimeEffect = postRuntimeEffect;
		triggered.indexBuffer = indexBuffer;
		triggered.vertexSlot = vertexSlot;
		triggered.executeCommands = true;
		triggered.executeDrawActions = true;
		return triggered;
	};
	auto hasDrawContext = [](const Bunny::TextureOverrideConfig &config) {
		return config.hasMatchVertexCount ||
			config.hasMatchIndexCount ||
			config.hasMatchInstanceCount ||
			config.hasMatchFirstVertex ||
			config.hasMatchFirstIndex ||
			config.hasMatchFirstInstance;
	};
	for (const auto &bucket : textureOverrides) {
		for (const Bunny::TextureOverrideConfig &config : bucket.second) {
			auto sectionId = textureOverrideSectionIds.find(config.section);
			if (sectionId == textureOverrideSectionIds.end() || !sectionId->second)
				continue;
			std::shared_ptr<const Bunny::TextureOverrideConfig> configSnapshot =
				std::make_shared<const Bunny::TextureOverrideConfig>(config);
			snapshot->textureOverridesBySectionId[sectionId->second] = configSnapshot;
			DX12TriggeredTextureOverride triggered = makeTriggered(
				configSnapshot,
				sectionId->second,
				LookupRuntimeEffect(textureOverridePreRuntimeEffect, config.section),
				LookupRuntimeEffect(textureOverridePostRuntimeEffect, config.section),
				false,
				0);
			if (config.matchIndexedDraw) {
				if (config.hash && config.hasMatchFirstIndex && config.hasMatchIndexCount &&
					config.matchFirstIndex.IsExactConstant() &&
					config.matchIndexCount.IsExactConstant() && config.matchIndexCount.value) {
					triggered.indexBuffer = true;
					const auto range = snapshot->IndexedRangeKey(config.matchFirstIndex.value, config.matchIndexCount.value);
					snapshot->independentIndexedOverrides[range][config.hash].Add(triggered);
					const UINT rangeSlot = DX12IndependentIndexedDrawRangeSlot(
						config.matchFirstIndex.value, config.matchIndexCount.value);
					snapshot->independentIndexedRanges[rangeSlot >> 6] |= UINT64{1} << (rangeSlot & 63u);
					snapshot->hasIndependentIndexedRanges = true;
				}
				continue;
			}
			if (config.dimensions) {
				snapshot->textureOverridesByUsage[config.dimensions->usage].push_back(triggered);
				snapshot->hasAnyDimensionRules = true;
				snapshot->hasBufferDimensionRules |= config.dimensions->SupportsType(D3D12_RESOURCE_DIMENSION_BUFFER);
			} else if (config.hash)
				snapshot->textureOverridesByHash[config.hash].push_back(triggered);

			const bool hasDrawContextMatch = hasDrawContext(config);
			bool indexedByExactCount = false;
			if (!hasDrawContextMatch) {
				snapshot->textureOverridesWithoutDrawContext.push_back(triggered);
			} else {
				// Zero counts are valid draw inputs and skip the nonzero lookup buckets.
				if (config.hasMatchIndexCount && config.matchIndexCount.value != 0 &&
				    config.matchIndexCount.IsExactConstant()) {
					snapshot->textureOverridesByIndexCount[config.matchIndexCount.value]
						.push_back(triggered);
					indexedByExactCount = true;
				}
				if (config.hasMatchVertexCount && config.matchVertexCount.value != 0 &&
				    config.matchVertexCount.IsExactConstant()) {
					snapshot->textureOverridesByVertexCount[config.matchVertexCount.value]
						.push_back(triggered);
					indexedByExactCount = true;
				}
				if (!indexedByExactCount)
					snapshot->textureOverridesGenericDrawContext.push_back(triggered);
			}
		}
	}
	for (auto &[range, byHash] : snapshot->independentIndexedOverrides)
		for (auto &[hash, bucket] : byHash)
			bucket.BuildSelector();

	{
		auto &baseIds = snapshot->baseDescriptorPrefilterSectionIds;
		baseIds.reserve(
			snapshot->textureOverridesWithoutDrawContext.size() +
			snapshot->textureOverridesGenericDrawContext.size());
		for (const auto &triggered : snapshot->textureOverridesWithoutDrawContext) {
			if (triggered.config && triggered.sectionId)
				baseIds.push_back(triggered.sectionId);
		}
		for (const auto &triggered : snapshot->textureOverridesGenericDrawContext) {
			if (triggered.config && triggered.sectionId)
				baseIds.push_back(triggered.sectionId);
		}
		std::sort(baseIds.begin(), baseIds.end());
		baseIds.erase(std::unique(baseIds.begin(), baseIds.end()), baseIds.end());
	}

	// DX11 appends fuzzy sections after exact hash matches, lower priority first.
	for (auto &rules : snapshot->textureOverridesByUsage) {
		std::sort(rules.begin(), rules.end(), [](const DX12TriggeredTextureOverride &left, const DX12TriggeredTextureOverride &right) {
			if (left.config->matchPriority != right.config->matchPriority)
				return left.config->matchPriority < right.config->matchPriority;
			return left.config->section < right.config->section;
		});
	}
	for (const auto &item : compiledCommandListPlans) {
		if (item.second.unsupported)
			continue;
		snapshot->compiledCommandListPlans.emplace(
			item.first,
			std::make_shared<const DX12CompiledCommandListPlan>(item.second));
	}
	for (const auto &item : textureOverrideSectionIds) {
		if (!item.second)
			continue;
		auto planIt = compiledTextureOverridePlans.find(item.second);
		if (planIt == compiledTextureOverridePlans.end())
			continue;
		auto plan = std::make_shared<DX12CompiledTextureOverridePlan>(planIt->second);
		if (const auto config = snapshot->textureOverridesBySectionId.find(item.second);
			plan->hasUnsupportedCommandActions && config != snapshot->textureOverridesBySectionId.end())
			BindDx12RunTargets(plan->interpretedActions, config->second->actions, *snapshot);
		snapshot->compiledTextureOverridePlans.emplace(item.first, std::move(plan));
	}
	for (const auto &item : compiledShaderOverridePlans) {
		snapshot->compiledShaderOverridePlans.emplace(
			item.first,
			std::make_shared<const DX12CompiledShaderOverridePlan>(item.second));
	}
	return snapshot;
}


// Writes the persist variables (d3dx_user.ini) exactly like DX11's
// SavePersistentSettings(): on the autosave interval, before a config reload
// and on DLL unload. Keeping it in its own module means the runtime never has
// to know how the file is laid out, and the loader never has to know when the
// runtime wants to save.
class DX12UserConfigSave
{
public:
	// DX11 default ([System] settings_auto_save_interval = 60); negative
	// disables the periodic write.
	inline static int AutoSaveIntervalSeconds = 60;

	// The shared VM writer has no logger of its own; route a failed write
	// through the normal d3d12_log.txt stream, including the stage that failed.
	static void LogFailure(const char *stage, const wchar_t *path, int error)
	{
		DX12_LOG("DX12UserConfig",
			"\"status\":\"save_failed\",\"stage\":\"%s\",\"error\":%d,\"path\":\"%ls\"",
			stage ? stage : "", error, path ? path : L"");
	}

	static bool SaveWithSsmt(
		const std::wstring &path,
		const std::vector<std::pair<std::wstring, float>> &values,
		const std::unordered_set<std::wstring> *excluded,
		bool pruneUnlistedConstants,
		DWORD *outError)
	{
		const auto result = SSMTSettings::Save(path, values, excluded, pruneUnlistedConstants);
		if (outError)
			*outError = result.error;
		return result.success;
	}

	static DWORD ResetWithSsmt(const std::wstring &path)
	{
		const auto result = SSMTSettings::Reset(path);
		return result.success ? ERROR_SUCCESS : result.error;
	}

	static void EnsureSsmtBackend()
	{
		MigotoCommandVmUtils::SetPersistFailureSink(&LogFailure);
		MigotoCommandVmUtils::SetPersistBackends(&SaveWithSsmt, &ResetWithSsmt);
	}

	static bool SavePending(const char *reason)
	{
		EnsureSsmtBackend();
		std::wstring savedPath;
		if (!MigotoCommandVmUtils::SaveCurrentIfDirty(savedPath))
			return false;
		if (!savedPath.empty())
			DX12_LOG("DX12UserConfig", "\"status\":\"saved\",\"reason\":\"%s\",\"path\":\"%ls\"",
				reason, savedPath.c_str());
		return true;
	}

	// Present-boundary autosave, matching DX11's HackerDXGI Present hook: the
	// first change after a load is written almost immediately (the timer starts
	// at zero, as DX11's does), later changes at most one interval behind.
	static void TickAutosave()
	{
		if (AutoSaveIntervalSeconds < 0 || !MigotoCommandVmUtils::PersistDirty())
			return;
		if (!AutosaveDue(GetTickCount64()))
			return;
		if (!TryAcquireSRWLockExclusive(&gModLock))
			return;
		(void)SavePending("autosave");
		ReleaseSRWLockExclusive(&gModLock);
		// DX11 records gSettingsSaveTime at the start of the attempt. Do the
		// same here: keeping persistDirty armed on a failed save must retry on
		// the autosave interval, not on every Present (a bad path or full disk
		// would otherwise truncate and log every frame).
		mLastSaveTick = GetTickCount64();
	}

	static void ResetAutosaveTimer()
	{
		mLastSaveTick = 0;
	}

private:
	// The whole save cadence, as a pure predicate: DX11 compares
	// "now - gSettingsSaveTime > gSettingsAutoSaveInterval" in its Present hook
	// with gSettingsSaveTime starting at 0, and writes nothing at all while no
	// persist variable changed (user_config_dirty == 0). A zero timestamp
	// therefore makes the first change after a load save immediately, and every
	// later change wait out the interval; a negative interval disables the
	// periodic write entirely.
	static bool AutosaveDue(ULONGLONG nowTick)
	{
		if (AutoSaveIntervalSeconds < 0)
			return false;
		if (!MigotoCommandVmUtils::PersistDirty())
			return false;
		if (mLastSaveTick == 0)
			return true;
		return nowTick - mLastSaveTick >=
			static_cast<ULONGLONG>(AutoSaveIntervalSeconds) * 1000ull;
	}

	inline static ULONGLONG mLastSaveTick = 0;
};


std::wstring ResolveResourcePath(
	const Bunny::ResourceConfig &config, const std::wstring &baseDir,
	bool rootFallback);


// ResolveResourcePath is declared in Core/ModState/DX12ModRuntimeState.h with
// gBaseDir, which it resolves against. The one-line ResolveResourcePathLocked
// wrapper that used to sit here named the "already holding gModLock" contract
// for a single call site; that site now reads gBaseDir directly.



// Frame-boundary breadcrumb (see DX12CommandListExecutor.cpp). A relaxed store
// of a static string literal: no allocation, no lock, no log traffic, so it can
// be dropped into any blockable path without perturbing what it measures. The
// last marker left behind by a frozen process names the blocking call.
// DX12MarkStage itself is declared by Core/Diag/DX12Diag.h (TIMING only).

// Prints the stage the previous frame boundary died in. Called at the top of
// DX12ModBeginFrame: a frozen process stops emitting, so the last line this
// prints names the frame that never finished.
#if DX12_TIMING_BUILD
void DX12LogFrameBoundaryStage();
#else
static inline void DX12LogFrameBoundaryStage() {}
#endif


// Exported upload-channel state for the ExecuteCommandLists wrapper: the game
// queue waits on the upload fence (GPU-side) before its next submit instead
// of the upload caller blocking on WaitForSingleObject.
bool DX12UploadChannelHasPendingWork();


void DX12UploadChannelWaitOnQueue(ID3D12CommandQueue *queue);


ID3D12Device *AcquireModDevice(ID3D12GraphicsCommandList *commandList);


// Fast path: use pre-cached device pointer to avoid per-call COM QI overhead.
// The caller must ensure cachedDevice remains valid (device outlives command list per DX12 spec).
ID3D12Device *AcquireModDeviceFast(ID3D12GraphicsCommandList *commandList, ID3D12Device *cachedDevice);


DX12BufferProperties ResolveModBufferLayout(const Bunny::ResourceConfig &config, size_t initialSize);
bool IsStructuredBufferType(const std::wstring &type);

void BuildLoadedBufferResource(
	ID3D12Device *device,
	const std::wstring &name,
	const Bunny::ResourceConfig &config,
	const std::wstring &baseDir,
	DX12ResidentResourceBuildResult *result);


bool StoreLoadedResourceResultLocked(
	const std::wstring &name, UINT64 generation, DX12LoadedResource *loadedResource,
	ID3D12Resource **discardResource, DX12BufferProperties *properties);


bool EnsureLoadedResourceForCommandList(ID3D12Device *device, const std::wstring &name, DX12BufferProperties *properties = nullptr);


bool EnsureResourceUavLocked(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	DX12LoadedResource *resource, UINT elementStride, UINT64 minByteWidth = 0,
	bool allowInactiveExplicitMatchCs = false,
	const std::unordered_set<std::wstring> *activePreSkinSections = nullptr,
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN,
	bool rawView = false);


bool EnsureResourceSrvLocked(
	ID3D12Device *device, DX12LoadedResource *resource, UINT elementStride,
	UINT64 minByteWidth = 0, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN,
	DX12LoadedSrvView *view = nullptr,
	bool rawView = false);

void DX12InvalidateLoadedResourceViews(const std::wstring &name);



bool FindReplacementResourceNameForVlrLocked(
	const DX12VertexLimitRaiseConfig &vlr, std::wstring *resourceName);


bool ProducerMatchesAnyVlr(
	const DX12ComputeUavProducer &producer, uint64_t computeShaderHash,
	DX12VertexLimitRaiseConfig *match);


bool ResourceMatchesVlrTarget(
	const DX12LoadedResource &resource, const DX12VertexLimitRaiseConfig &vlr);


// ---------------------------------------------------------------------------
// Write-time static texture replacement (plan step 3.1)
//
// DX12 gives every descriptor write to the application: CreateShaderResourceView
// hands us the resource pointer, CopyDescriptors hands us src and dst. When a
// TextureOverride is an unconditional static replacement (hash match only, no
// draw-context filters, no match_cs / pre-skin dependency, no command lists),
// the mod descriptor can be written at that point and the draw path never has
// to resolve SRV bindings for it. This block resolves original hash ->
// replacement SRV descriptor handle and is called from the tracking TU hooks
// through the non-static interface declared in Mods/DX12ModInterfaces.hpp.
// ---------------------------------------------------------------------------

bool DX12StaticTextureReplacementAllDescriptorOverridesStatic();


// Bind-time static IA replacement (plan step 3.2). Resolves the mod buffer
// for a bound IB/VB whose content hash matches an unconditional static
// geometry override, and builds the replacement view exactly the way the
// draw-time AppendResourceViewsForCommandList path does. The mod buffers
// are UPLOAD-heap resources in GENERIC_READ state (see
// EnsureLoadedResourceForPreSkin), so no barrier is required before binding.
// Returns false when the hash has no static replacement or the mod resource
// failed to load; the caller then binds the original view unchanged.
bool DX12ResolveStaticIaReplacement(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList, DX12SimulateContext *state,
	bool indexBuffer,
	UINT vertexSlot,
	uint32_t contentHash,
	const D3D12_INDEX_BUFFER_VIEW *originalIndexView,
	D3D12_INDEX_BUFFER_VIEW *outIndexView,
	const D3D12_VERTEX_BUFFER_VIEW *originalVertexView,
	D3D12_VERTEX_BUFFER_VIEW *outVertexView);

// Bundle draw-SRV replacement (DX12BundleSrvMirror.h, included below):
// ApplyPending/Restore branch to these on bundle lists. Both are declared in
// DX12DrawSrvReplacementUtils.h, which is what calls them.



void SyncPreSkinDescriptorHeaps(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	ID3D12DescriptorHeap *cbvSrvUavHeap,
	ID3D12DescriptorHeap *samplerHeap);


void SyncPreSkinComputeRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE table);


UINT AlignCbvSize(UINT size);


bool ReadPreSkinCbvBytesLocked(
	ID3D12Resource *resource, UINT64 sourceOffset, UINT viewBytes,
	std::vector<unsigned char> *bytes, HRESULT *hrOut);


UINT64 HashPreSkinCbvBytes(const std::vector<unsigned char> &bytes);


void ReleasePreSkinCbvPatchCacheEntry(
	DX12PreSkinCbvPatchCacheEntry *entry);


void ClearPreSkinCbvPatchCache();


bool PatchPreSkinVertexCountCbvLocked(
	ID3D12Device *device, const DX12CurrentComputeUavBinding &cbv,
	UINT expectedOriginalVertexCount, UINT overrideVertexCount,
	D3D12_CPU_DESCRIPTOR_HANDLE dst,
	std::vector<ID3D12Resource *> *temporaryResources,
	UINT *originalVertexCountOut,
	UINT *overrideVertexCountOut);



uint32_t HashComputeUavBinding(const DX12CurrentComputeUavBinding &uav);


uint64_t HashComputeBindingListForProbe(
	const std::vector<DX12CurrentComputeUavBinding> &bindings, bool srvs);


bool CanPatchPreSkinVertexCountCbvLocked(
	const DX12CurrentComputeUavBinding &cbv,
	UINT expectedOriginalVertexCount);

uint64_t HashComputeRootConstantsForProbe(
	const std::vector<DX12CurrentRootConstants> &rootConstants);

uint64_t HashPreSkinMatchSrvKeysForProbe(
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const Bunny::TextureOverrideConfig &config);



bool FindComputeSrvByRegister(
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	uint32_t shaderRegister,
	const DX12CurrentComputeUavBinding **bindingOut,
	DX12PreSkinSrvHashResult *hashOut);



bool MatchComputeInputSrvsTextureOverrideLocked(
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const Bunny::TextureOverrideConfig &config);




bool FindMatchCsTextureOverrideLocked(
	uint64_t csHash,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	DX12UavHashTextureOverrideMatch *match);


bool HasMatchCsTextureOverrideLocked(uint64_t csHash);


bool IsPreSkinMatchCsUavCandidate(const DX12CurrentComputeUavBinding &binding);


size_t FindPreSkinTextureOverrideCandidateIndex(
	const Bunny::TextureOverrideConfig *config);


// Sticky-positive hysteresis for MatchCs pre-skin replacements.
//
// The game rewrites its descriptor tables every frame (observed ~73% slot
// churn), so the SRV view hash the probe matches against can flip between
// the original descriptor and an in-flight/alternate copy from frame to
// frame. Without hysteresis the replacement applies intermittently and the
// model visibly flickers between the replaced and original skinning. Once a
// dispatch has matched, remember its output UAV for a short window and keep
// treating it as a match even when the SRV hash probe fails. The key
// includes the output resource pointer + view geometry, so a different mesh
// that happens to share the CS hash is not affected.
struct DX12PreSkinStickyMatchEntry
{
	volatile UINT64 reloadGeneration = 0;
	volatile UINT64 uavKey = 0;
	volatile uint64_t csHash = 0;
	volatile size_t candidateIndex = static_cast<size_t>(-1);
	volatile uint32_t hash = 0;
	volatile LONG present = 0;
	volatile LONG occupied = 0;
};


inline constexpr LONG kPreSkinStickyMatchFrames = 8;

inline constexpr size_t kPreSkinStickyMatchSlots = 64;

inline DX12PreSkinStickyMatchEntry gPreSkinStickyMatch[kPreSkinStickyMatchSlots] = {};



size_t PreSkinStickyMatchSlot(uint64_t csHash, UINT64 uavKey);


UINT64 MakePreSkinStickyMatchUavKey(
	const std::vector<DX12CurrentComputeUavBinding> &uavs);


void StorePreSkinStickyMatch(
	uint64_t csHash, UINT64 uavKey, size_t candidateIndex, uint32_t hash);


bool TryLoadPreSkinStickyMatch(
	uint64_t csHash, const std::vector<DX12CurrentComputeUavBinding> &uavs,
	DX12UavHashTextureOverrideMatch *match);


bool FindPreSkinProducerByMatchCsLocked(
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants, uint64_t csHash,
	DX12ComputeUavProducer *producer,
	DX12CurrentComputeUavBinding *binding,
	DX12UavHashTextureOverrideMatch *match);


bool FindPreSkinProducerLocked(
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	uint64_t computeShaderHash,
	DX12ComputeUavProducer *producer,
	DX12VertexLimitRaiseConfig *vlr);


class DX12PreSkinDescriptorTableCloneCache
{
public:
	DX12PreSkinDescriptorTableCloneCache() = default;
	DX12PreSkinDescriptorTableCloneCache(const DX12PreSkinDescriptorTableCloneCache &) = delete;
	DX12PreSkinDescriptorTableCloneCache &operator=(const DX12PreSkinDescriptorTableCloneCache &) = delete;

	~DX12PreSkinDescriptorTableCloneCache()
	{
		if (heap)
			heap->Release();
	}

	ID3D12GraphicsCommandList *commandList = nullptr;
	UINT64 reloadGeneration = 0;
	UINT64 bindingFingerprint = 0;
	uint32_t triggerHash = 0;
	ID3D12DescriptorHeap *heap = nullptr;
	std::vector<DX12PreSkinReplacementState::TableRestore> tableRestores;
	std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> patchedTables;

	bool Matches(
		ID3D12GraphicsCommandList *candidateCommandList,
		UINT64 candidateReloadGeneration,
		UINT64 candidateBindingFingerprint,
		uint32_t candidateTriggerHash) const
	{
		return heap && commandList == candidateCommandList &&
			   reloadGeneration == candidateReloadGeneration &&
			   bindingFingerprint == candidateBindingFingerprint &&
			   triggerHash == candidateTriggerHash &&
			   tableRestores.size() == patchedTables.size();
	}

	void Clear()
	{
		if (heap)
			heap->Release();
		commandList = nullptr;
		reloadGeneration = 0;
		bindingFingerprint = 0;
		triggerHash = 0;
		heap = nullptr;
		tableRestores.clear();
		patchedTables.clear();
	}
};


class DX12PreSkinPersistentDescriptorPatchKey
{
public:
	UINT64 reloadGeneration = 0;
	UINT64 bindingFingerprint = 0;
	uint32_t triggerHash = 0;

	bool operator==(const DX12PreSkinPersistentDescriptorPatchKey &rhs) const
	{
		return reloadGeneration == rhs.reloadGeneration &&
			   bindingFingerprint == rhs.bindingFingerprint &&
			   triggerHash == rhs.triggerHash;
	}
};


class DX12PreSkinPersistentDescriptorPatchKeyHasher
{
public:
	size_t operator()(const DX12PreSkinPersistentDescriptorPatchKey &key) const
	{
		UINT64 hash = key.reloadGeneration;
		hash = HashCombine64(hash, key.bindingFingerprint);
		hash = HashCombine64(hash, key.triggerHash);
		return static_cast<size_t>(hash);
	}
};


class DX12PreSkinPersistentDescriptorPatchEntry
{
public:
	ID3D12DescriptorHeap *heap = nullptr;
	std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> patchedTables;

	void Clear()
	{
		if (heap)
			heap->Release();
		heap = nullptr;
		patchedTables.clear();
	}
};


inline SRWLOCK gPreSkinPersistentDescriptorPatchLock = SRWLOCK_INIT;

inline std::unordered_map<
	DX12PreSkinPersistentDescriptorPatchKey,
	DX12PreSkinPersistentDescriptorPatchEntry,
	DX12PreSkinPersistentDescriptorPatchKeyHasher>
	gPreSkinPersistentDescriptorPatchCache;

inline UINT64 gPreSkinPersistentDescriptorPatchCacheGeneration = 0;

inline constexpr size_t MaxPreSkinPersistentDescriptorPatchEntries = 32;


void ClearPreSkinPersistentDescriptorPatchCacheLocked();


bool TryGetPersistentPreSkinDescriptorPatchLocked(
	UINT64 reloadGeneration,
	UINT64 bindingFingerprint,
	uint32_t triggerHash,
	size_t tableCount,
	ID3D12DescriptorHeap **heapOut,
	std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> *patchedTablesOut);


void StorePersistentPreSkinDescriptorPatchLocked(
	UINT64 reloadGeneration,
	UINT64 bindingFingerprint,
	uint32_t triggerHash,
	ID3D12DescriptorHeap *heap,
	const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> &patchedTables);


bool TryReuseDeferredPreSkinDescriptorTable(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 bindingFingerprint,
	uint32_t triggerHash,
	bool *hasPendingState);


bool ApplyPreSkinDescriptorTablePatchLocked(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CurrentComputeUavBinding &uavBinding, const DX12ComputeUavProducer &producer,
	const Bunny::TextureOverrideConfig &config,
	const std::vector<DX12PreSkinSrvReplacementBinding> &srvReplacements,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	const wchar_t *section, uint32_t triggerHash,
	UINT *originalVertexCountOut, UINT *overrideVertexCountOut,
	UINT64 bindingFingerprint, uint64_t computeShaderHash);


bool HasExplicitPreSkinDispatchOverride(
	const Bunny::TextureOverrideConfig &config);

bool ApplyPreSkinBindingPatchLocked(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CurrentComputeUavBinding &binding, const DX12ComputeUavProducer &producer,
	DX12LoadedResource *replacement, const DX12VertexLimitRaiseConfig &vlr,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const wchar_t *section, uint32_t triggerHash,
	UINT *originalVertexCountOut, UINT *overrideVertexCountOut);



bool DX12ModApplyPreSkinningUavReplacement(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	MigotoCommandVmUtils::State &vm,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	UINT *originalVertexCount,
	UINT *overrideVertexCount,
	DX12PreSkinDispatchOverride *dispatchOverride,
	ID3D12Device *cachedDevice,
	UINT64 bindingFingerprint,
	UINT64 bindingDependencyFingerprint,
	bool *matchPhaseMiss);



void DX12ModPublishPreSkinOutputResizeEarly(ID3D12GraphicsCommandList *commandList);


void DX12ModRestorePreSkinningUavReplacement(ID3D12GraphicsCommandList *commandList);






bool DX12ModHasActiveShaderOverrides();


bool DX12ModNeedsShaderDescriptorTracking();


bool DX12ModHasActiveTextureOverrides();


bool DX12ModHasConfiguredTextureOverrides();


bool DX12ModNeedsPresentReplacement();


bool DX12ModNeedsPreSkinningUavProbe();


// Returns true when pre-skin binding tracking is actively needed.
// Automatically disables after kPreSkinBindingIdleMax consecutive frames
// with zero active overrides, saving ~1500+ lock acquisitions per frame.
// Note: idle counter is reset when a matching pre-skin CS dispatch is probed.
bool DX12ModNeedsPreSkinningBindingTracking();


UINT32 DX12ModGetHotPathFlags();


bool DX12ModShouldProbePreSkinningForCs(uint64_t computeShaderHash);


bool DX12ModShouldTrackPreSkinBindingsForCs(uint64_t computeShaderHash);


void UpdatePreSkinningUavMatchCacheLocked(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 computeBindingSerial,
	UINT64 bindingDependencyFingerprint,
	bool matched,
	const DX12PreSkinDispatchOverride *dispatchOverride);


void DX12ModStoreCachedPreSkinningUavMatch(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 computeBindingSerial,
	UINT64 bindingDependencyFingerprint,
	bool matched,
	const DX12PreSkinDispatchOverride *dispatchOverride);


bool DX12ModGetCachedPreSkinProbeResult(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 bindingHash,
	UINT64 bindingDependencyFingerprint,
DX12PreSkinProbeCacheEntry *result);


bool NumericMatchSatisfied(const Bunny::NumericMatch &match, uint32_t actual);


bool TextureOverrideMatchesDrawContext(
	const Bunny::TextureOverrideConfig &config,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance);


class DX12TextureOverrideDrawKeyUsage
{
public:
	bool useVertexCount = false;
	bool useIndexCount = false;
	bool useInstanceCount = false;
	bool useFirstVertex = false;
	bool useFirstIndex = false;
	bool useFirstInstance = false;

	void MergeConfig(const Bunny::TextureOverrideConfig &config)
	{
		useVertexCount = useVertexCount || config.hasMatchVertexCount;
		useIndexCount = useIndexCount || config.hasMatchIndexCount;
		useInstanceCount = useInstanceCount || config.hasMatchInstanceCount;
		useFirstVertex = useFirstVertex || config.hasMatchFirstVertex;
		useFirstIndex = useFirstIndex || config.hasMatchFirstIndex;
		useFirstInstance = useFirstInstance || config.hasMatchFirstInstance;
	}
};


DX12TextureOverrideDrawKeyUsage BuildTriggeredDrawKeyUsage(
	const std::vector<DX12TriggeredTextureOverride> *candidateTriggers);


void AppendDescriptorTriggeredPrefilterSectionIds(
	const std::vector<DX12TriggeredTextureOverride> &source,
	std::vector<uint32_t> *sectionIds);



void CollectDescriptorTriggeredPrefilterSectionIds(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t vertexCount,
	uint32_t indexCount,
	std::vector<uint32_t> *sectionIds);


bool TextureOverrideHasDrawKind(
	const Bunny::TextureOverrideConfig &config, Bunny::CommandListActionKind kind);


bool TextureOverrideHasDrawContextMatch(const Bunny::TextureOverrideConfig &config);


void SetCompiledVertexResourceBinding(
	std::vector<DX12CompiledVertexResourceBinding> *bindings,
	uint32_t slot,
	const std::wstring &resource);


std::vector<DX12CompiledVertexResourceBinding> CompileVertexResourceBindings(
	const std::map<uint32_t, std::wstring> &vertexResources);



UINT64 MakeIaVertexIndexKey(uint32_t hash, uint32_t vertexSlot);


bool NumericMatchIsExactValue(const Bunny::NumericMatch &match);



const std::vector<size_t> *FindIaTextureOverridePrefilterCandidatesLocked(
	bool indexBuffer, uint32_t vertexSlot, uint32_t vertexCount, uint32_t indexCount,
	std::vector<size_t> *scratch);


bool AppendActionToCompiledPlan(
	const Bunny::CommandListAction &action,
	DX12CompiledCommandListPlan *plan);


void AppendCompiledCommandListPlan(
	DX12CompiledCommandListPlan *dst, const DX12CompiledCommandListPlan &src);


bool AppendCompiledCommandListLinksPlan(
	const std::vector<std::wstring> &links,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	DX12CompiledCommandListPlan *dst);


void AppendLegacyTextureOverrideStateToPlan(
	const Bunny::TextureOverrideConfig &config,
	DX12CompiledCommandListPlan *plan);



void BuildCompiledShaderOverridePlanFromParts(
	bool handlingSkip,
	const Bunny::CommandListLinks &commandLists,
	const std::vector<Bunny::CommandListAction> &actions,
	const std::unordered_map<std::wstring, DX12CompiledCommandListPlan> &compiledCommandListPlans,
	DX12CompiledShaderOverridePlan *plan,
	Bunny::ShaderDepthFilter depthFilter = Bunny::ShaderDepthFilter::None);


bool CompileCommandListPlanRecursive(
	const std::wstring &name,
	const Bunny::CommandListMap &commandLists,
	std::unordered_map<std::wstring, DX12CompiledCommandListPlan> *compiledPlans,
	std::unordered_set<std::wstring> *visiting,
	DX12CompiledCommandListPlan *outPlan);






void RetireExpiredLoadedResources();
void DX12EvictIdleTextureCopyReusePool(UINT64 currentPresent, bool underPressure);
void DX12EvictIdlePersistentCopyBuffers(UINT64 currentPresent);
void DX12AppendVramDiagJson(std::string &json);
UINT64 DX12VramEvictionVersion();
void DX12BumpVramEvictionVersion();
UINT64 DX12DynamicRtPayloadVersion();
std::shared_ptr<const DX12TextureView> DX12TryAcquireNamedCopyDescVariant(
	ID3D12Device *device, const std::wstring &name, UINT64 generation,
	const D3D12_RESOURCE_DESC &desc, const D3D12_SHADER_RESOURCE_VIEW_DESC &srvView);
bool DX12HasNamedCopyDescVariants(const std::wstring &name);
ID3D12Resource *DX12GetNamedActiveTextureResource(const std::wstring &name);
bool DX12BuildCopyDescSpecsForCallerRt0(
	ID3D12Resource *rt0Res, UINT rt0ViewFormat, const std::wstring &destinationName,
	D3D12_RESOURCE_DESC &outDesc, D3D12_SHADER_RESOURCE_VIEW_DESC &outSrvView);
bool DX12ReplayCopyDescFromCallerRt0(
	ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const std::wstring &name, UINT64 generation,
	ID3D12Resource **outActivatedResource = nullptr);


DX12IaHashState EmptyIaHashState();

// ApplyPendingResourceViewsForCommandList is declared in
// ModRuntime/DX12CommandListExecutor.h, which owns it.

bool TextureOverrideMatchCsSatisfied(
	const Bunny::TextureOverrideConfig &config,
	const std::unordered_set<std::wstring> &activePreSkinSections);


bool TextureOverrideDependsOnActivePreSkin(
	const Bunny::TextureOverrideConfig &config);


const std::unordered_set<std::wstring> &EmptyActivePreSkinSections();


bool IaCandidateIndexesDependOnActivePreSkin(
	const std::vector<size_t> &candidateIndexes);


bool IaTriggeredCandidatesDependOnActivePreSkin(
	const std::vector<DX12TriggeredTextureOverride> &candidateTriggers);


bool PreloadPreSkinReplacementResources(ID3D12Device *device);


bool PreloadPreSkinOutputResizeCache(ID3D12Device *device);


void DX12ModBeginFrame(IDXGISwapChain *swapChain, const std::optional<DX12FrameInput> &input, bool keysProcessed);


bool DX12ModPreparePresentReplacement(
	ID3D12GraphicsCommandList *commandList, DX12ModIaReplacement *replacement);


bool DX12ModPresentReplacementPendingForCurrentPresent();


DX12TextureOverrideLookupCacheKey MakeIaTextureOverrideLookupCacheKey(
	const Bunny::CommandListTarget &target, uint32_t hash,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	UINT64 preSkinGeneration,
	const DX12TextureOverrideDrawKeyUsage &usage);


inline const DX12CommandExecutionRuntimeSnapshot *
LoadTextureOverrideRuntimeSnapshot()
{
	// TLS-cached: a plain generation check on the hot path, the atomic
	// shared_ptr load only happens once per mod reload per thread. The
	// returned pointer stays valid until this thread's next snapshot query
	// (the TLS reference keeps the object alive).
	return CommandExecutionRuntimeSnapshotTlsRef().get();
}


void CollectIaTriggeredTextureOverrideCandidates(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t hash,
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount,
	std::vector<DX12TriggeredTextureOverride> *candidateTriggers);



bool FindIaTextureOverridesCached(
	const Bunny::CommandListTarget &target, uint32_t hash,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	bool indexBuffer, uint32_t vertexSlot,
	std::vector<const Bunny::TextureOverrideConfig*> *configs);


class DX12IaTargetTextureOverrideCacheKey

{

public:
	UINT64 reloadGeneration = 0;
	UINT64 runtimeGeneration = 0;
	UINT64 preSkinGeneration = 0;
	UINT64 resolveGeneration = 0;
	uint32_t targetKind = 0;
	uint32_t slot = 0;
	uint32_t primaryHash = 0;
	UINT64 bufferLocation = 0;
	uint32_t bufferSize = 0;
	uint32_t viewParam = 0;
	uint32_t vertexCount = 0;
	uint32_t indexCount = 0;
	uint32_t instanceCount = 0;
	uint32_t firstVertex = 0;
	uint32_t firstIndex = 0;
	uint32_t firstInstance = 0;

	bool operator==(const DX12IaTargetTextureOverrideCacheKey &other) const
	{
		return reloadGeneration == other.reloadGeneration &&
			runtimeGeneration == other.runtimeGeneration &&
			preSkinGeneration == other.preSkinGeneration &&
			resolveGeneration == other.resolveGeneration &&
			targetKind == other.targetKind &&
			slot == other.slot &&
			primaryHash == other.primaryHash &&
			bufferLocation == other.bufferLocation &&
			bufferSize == other.bufferSize &&
			viewParam == other.viewParam &&
			vertexCount == other.vertexCount &&
			indexCount == other.indexCount &&
			instanceCount == other.instanceCount &&
			firstVertex == other.firstVertex &&
			firstIndex == other.firstIndex &&
			firstInstance == other.firstInstance;
	}
};


class DX12IaTargetTextureOverrideCacheKeyHash

{

public:
	size_t operator()(const DX12IaTargetTextureOverrideCacheKey &key) const
	{
		UINT64 hash = 0x9f4f2726179a98c3ull;
		hash = HashCombine64(hash, key.reloadGeneration);
		hash = HashCombine64(hash, key.runtimeGeneration);
		hash = HashCombine64(hash, key.preSkinGeneration);
		hash = HashCombine64(hash, key.resolveGeneration);
		hash = HashCombine64(hash, key.targetKind);
		hash = HashCombine64(hash, key.slot);
		hash = HashCombine64(hash, key.primaryHash);
		hash = HashCombine64(hash, key.bufferLocation);
		hash = HashCombine64(hash, key.bufferSize);
		hash = HashCombine64(hash, key.viewParam);
		hash = HashCombine64(hash, key.vertexCount);
		hash = HashCombine64(hash, key.indexCount);
		hash = HashCombine64(hash, key.instanceCount);
		hash = HashCombine64(hash, key.firstVertex);
		hash = HashCombine64(hash, key.firstIndex);
		hash = HashCombine64(hash, key.firstInstance);
		return static_cast<size_t>(hash ^ (hash >> 32));
	}
};


DX12IaTargetTextureOverrideCacheKey MakeIaTargetTextureOverrideCacheKey(
	const Bunny::CommandListTarget &target,
	uint32_t primaryHash,
	UINT64 bufferLocation,
	uint32_t bufferSize,
	uint32_t viewParam,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance);


const std::vector<DX12TextureOverrideMatch> *FindCachedIaTargetTextureOverrides(
	const DX12IaTargetTextureOverrideCacheKey &key);


void StoreIaTargetTextureOverrideCache(
	const DX12IaTargetTextureOverrideCacheKey &key,
	std::vector<DX12TextureOverrideMatch> matches);


// FindIaVertexSlot is declared in ModRuntime/DX12CommandListExecutor.h, which
// is where it is used across translation units.


bool TargetStageIsCompute(Bunny::CommandListShaderStage stage);


// DescriptorRangeTypeForTarget / DescriptorBindingMatchesTarget are declared in
// ModRuntime/DX12TextureOverrideMatching.h, which owns them.


uint32_t HashDescriptorBinding(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Device *cachedDevice,
	const DX12CurrentShaderResourceBinding &binding);


uint32_t HashDescriptorBindingResource(const DX12CurrentShaderResourceBinding &binding);


class DX12DescriptorTextureOverrideCandidateCacheKey
{
public:
	UINT64 reloadGeneration = 0;
	const void *commandListIdentity = nullptr;
	uint32_t targetKind = 0;
	uint32_t shaderStage = 0;
	uint32_t slot = 0;
	uint32_t vertexCount = 0;
	uint32_t indexCount = 0;
	UINT64 descriptorQuerySerial = 0;
	ID3D12DescriptorHeap *descriptorHeap = nullptr;
	UINT64 descriptorHeapVersion = 0;
	UINT64 heapLifetimeSerial = 0;
	UINT64 textureHashGeneration = 0;
	UINT64 bufferRangeGeneration = 0;

	bool operator==(const DX12DescriptorTextureOverrideCandidateCacheKey &other) const
	{
		return reloadGeneration == other.reloadGeneration &&
			commandListIdentity == other.commandListIdentity &&
			targetKind == other.targetKind &&
			shaderStage == other.shaderStage &&
			slot == other.slot &&
			vertexCount == other.vertexCount &&
			indexCount == other.indexCount &&
			descriptorQuerySerial == other.descriptorQuerySerial &&
			descriptorHeap == other.descriptorHeap &&
			descriptorHeapVersion == other.descriptorHeapVersion &&
			heapLifetimeSerial == other.heapLifetimeSerial &&
			bufferRangeGeneration == other.bufferRangeGeneration &&
			textureHashGeneration == other.textureHashGeneration;
	}
};


class DX12DescriptorTextureOverrideCandidateCacheKeyHash
{
public:
	size_t operator()(const DX12DescriptorTextureOverrideCandidateCacheKey &key) const
	{
		UINT64 hash = 0x7fb5d329728ea185ull;
		hash = HashCombine64(hash, key.reloadGeneration);
		hash = HashCombine64(hash, reinterpret_cast<uintptr_t>(key.commandListIdentity));
		hash = HashCombine64(hash, key.targetKind);
		hash = HashCombine64(hash, key.shaderStage);
		hash = HashCombine64(hash, key.slot);
		hash = HashCombine64(hash, key.vertexCount);
		hash = HashCombine64(hash, key.indexCount);
		hash = HashCombine64(hash, key.descriptorQuerySerial);
		hash = HashCombine64(hash, reinterpret_cast<uintptr_t>(key.descriptorHeap));
		hash = HashCombine64(hash, key.descriptorHeapVersion);
		hash = HashCombine64(hash, key.heapLifetimeSerial);
		hash = HashCombine64(hash, key.bufferRangeGeneration);
		hash = HashCombine64(hash, key.textureHashGeneration);
		return static_cast<size_t>(hash ^ (hash >> 32));
	}
};


bool BuildDescriptorTextureOverrideCandidateCacheKey(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	const Bunny::CommandListTarget &target,
	bool compute,
	UINT64 reloadGeneration,
	uint32_t vertexCount,
	uint32_t indexCount,
	DX12DescriptorTextureOverrideCandidateCacheKey *key);


bool FilterDescriptorTextureOverrideCandidates(
	const std::vector<DX12TextureOverrideMatch> &candidates,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches);



bool HasPotentialIaTextureOverrideCandidateLocked(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance,
	std::vector<size_t> *prefilterScratch = nullptr);


bool HasPotentialHashedIaTextureOverrideCandidateLocked(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount);


bool DX12ModHasPotentialIaTextureOverrideTargetByCount(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount);


bool DX12ModHasPotentialHashedIaTextureOverrideTargetByCount(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount);



bool FindDescriptorTextureOverrides(
	ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListTarget &target,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches,
	const std::vector<DX12CurrentShaderResourceBinding> *preResolvedBindings = nullptr);


class DX12IaResourceViewSnapshot

{

public:
	ID3D12Resource *resource = nullptr;
	// Copy only the IA view metadata while holding gModLock. Loaded resources
	// also own strings and descriptor-heap maps, none of which an IA view uses.
	UINT byteWidth = 0;
	UINT stride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	bool transitionToIa = false;
	bool isPersistentUav = false;
	D3D12_RESOURCE_STATES stateBefore = D3D12_RESOURCE_STATE_COMMON;
	bool retained = false;
};


void ReleaseIaResourceViewSnapshot(DX12IaResourceViewSnapshot *snapshot);


void AddRefIaResourceViewSnapshot(DX12IaResourceViewSnapshot *snapshot);


class DX12LoadedResourceSnapshotReadScope

{

public:
	DX12LoadedResourceSnapshotReadScope()
	{
		InterlockedIncrement(&gActiveLoadedResourceSnapshots);
	}

	~DX12LoadedResourceSnapshotReadScope()
	{
		InterlockedDecrement(&gActiveLoadedResourceSnapshots);
	}
};


void SnapshotIaResourceViewForCommandList(
	const std::wstring &name, DX12IaResourceViewSnapshot *snapshot);


UINT IaViewByteWidthForResource(const DX12LoadedResource &resource, ID3D12Resource *iaResource);

void ApplyIaResourceBarriers(
	ID3D12GraphicsCommandList *commandList, const DX12IaResourceViewSnapshot &snapshot,
	bool indexBuffer);


// AppendResourceViewsForCommandList / ApplyPendingResourceViewsForCommandList
// are declared in ModRuntime/DX12CommandListExecutor.h, which owns them.


void AppendTextureOverrideMatches(
	const std::vector<const Bunny::TextureOverrideConfig*> &configs,
	uint32_t matchedHash,
	std::vector<DX12TextureOverrideMatch> *resolvedMatches,
	std::unordered_set<const Bunny::TextureOverrideConfig*> *seen);


void SortTextureOverrideMatches(
	std::vector<DX12TextureOverrideMatch> *matches);


// FindTargetTextureOverride is declared in
// ModRuntime/DX12TextureOverrideMatching.h, which owns it.


bool DX12ModHasAnyPotentialDirectIaTextureOverrideCandidate(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance);


// Returns true when the prefilter tables prove no candidate can exist for this
// (ib/vb, slot, hash) tuple, ignoring draw-context filters (match_first_index
// etc.). The prefilter tables are queried with zero counts: callers must only
// use this when gIaPrefilterCountSensitive == 0 so the count-indexed tables are
// empty and the generic tables are authoritative. Candidates that depend on
// active pre-skin sections still resolve through the live snapshot, and any
// candidate that survives hash + match_cs + IA-binding checks counts as
// "possibly present" so the per-draw path stays authoritative.
bool IaHashDefinitelyHasNoCandidate(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t hash);


// DX11-style IA-state-level negative check: the per-view hashes are computed
// (or reused from the resident cache) and matched against the candidate tables
// without any draw-context filtering. Only call when gIaPrefilterCountSensitive
// is 0; the result is then independent of vertex/index counts and offsets, so
// the draw path can cache it across draws for the same IA bindings.
void DX12ModBuildIaStateNegativeHashSnapshot(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	DX12IaStateNegativeHashSnapshot *snapshot);


bool DX12ModIaSnapshotDefinitelyAbsent(const DX12IaStateNegativeHashSnapshot &hashes);
bool DX12ModIaStateDefinitelyHasNoCandidate(
	const DX12ActiveIaState &ia,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	const DX12IaStateNegativeHashSnapshot *precomputedHashes);


bool DX12ModIaPrefilterCountSensitive();


// LoadCommandExecutionRuntimeSnapshot is declared in
// Core/ModState/DX12CommandRuntimeSnapshot.h with the snapshot it borrows.


// SnapshotCommandExecutionRuntimeShared,
// CommandListRuntimeEffect(Locked), AppendResolvedDescriptorPrefilterSectionIds,
// HasPotentialResolvedDescriptorPrefilterCandidates and
// CollectResolvedDescriptorPrefilterSectionIds are declared in
// ModRuntime/DX12TextureOverrideMatching.h, which owns them.



// DX12TextureOverrideTargetCacheKey and its hash are declared in
// Core/ModState/DX12CompiledPlans.h with the plan types they key on.


// DX12DirectDescriptorPrefilterCache and tlsDirectDescriptorPrefilterCache are
// declared in Runtime/DX12ExecuteIndirectRuntime.h beside the
// DX12TextureOverrideMatch values they cache.


// Resolved graphics SRVs shared by repeated prefilter calls on this thread.
struct PrefilterSrvResolutionCacheEntry
{
	bool valid = false;
	ID3D12GraphicsCommandList *commandList = nullptr;
	UINT64 reloadGeneration = 0;
	DX12GraphicsSrvCacheKey key;
	std::vector<DX12ResolvedGraphicsSrvBinding> bindings;
};

inline thread_local PrefilterSrvResolutionCacheEntry tlsPrefilterSrvResolutionCache;

void FillSyntheticTextureBinding(
	const Bunny::CommandListTarget &target,
	ID3D12Resource *resource,
	DXGI_FORMAT format,
	DX12CurrentShaderResourceBinding *binding);



void AppendGraphicsSrvTextureOverrideCandidatesForTarget(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const DX12ResolvedGraphicsSrvBinding &resolved,
	const DX12TextureOverrideTargetCacheKey &cacheKey,
	const std::vector<uint32_t> &allowedSectionIds,
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> *matchesByTarget);

// FindDescriptorTextureOverridesFromResolvedBindings and
// AppendResolvedBindingsToDescriptorTextureOverrideCache are declared in
// ModRuntime/DX12TextureOverrideMatching.h, which owns them.



void FillSyntheticBufferBinding(
	const Bunny::CommandListTarget &target,
	ID3D12Resource *resource,
	const std::string &kind,
	UINT64 viewBytes,
	UINT stride,
	DX12CurrentShaderResourceBinding *binding,
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN);


// BuildResolvedDescriptorBindingsForResourceOverride is declared in
// ModRuntime/DX12TextureOverrideMatching.h, which owns it.

// Capture mode needs ReleaseLoadedResourceObjects (declared above with the
// loaded-resource API) plus the SRV view utilities, both of which are now
// included from the top of this file.






void AppendShaderOverrideForHashLocked(
	uint64_t hash, std::vector<const Bunny::ShaderOverrideConfig*> *configs,
	std::unordered_set<std::wstring> *seen);


class DX12ShaderRegexCache;
bool DX12ResetShaderRegexMatchesLocked(std::shared_ptr<const DX12ShaderRegexCache> cache);
std::shared_ptr<const DX12FixedShader> DX12ShaderRegexPatchLocked(UINT64 hash);
void DX12AcquireShaderFixSnapshotLock(ID3D12PipelineState *pipelineState);
void DX12AcquireShaderOverrideMatchLock(ID3D12PipelineState *pipelineState, bool needFilterValues = false);
bool DX12ShaderRegexMatchedLocked(const Bunny::ShaderRegexConfig &group, uint64_t hash, const std::string &model, bool boundDxilPatch = false);

bool ShaderModelMatchesRegex(
	const Bunny::ShaderRegexConfig &regex, const std::string &shaderModel);


Bunny::ShaderOverrideConfig MakeShaderOverrideFromRegex(
	const Bunny::ShaderRegexConfig &regex, uint64_t hash);


void AppendShaderRegexForShaderLocked(
	uint64_t hash,
	const std::string &shaderModel,
	std::vector<Bunny::ShaderOverrideConfig> *regexConfigs,
	std::unordered_set<std::wstring> *seen, bool boundDxilPatch = false);


void BuildShaderOverrideConfigPointers(
	DX12ShaderOverridePsoMatchCache *cache,
	bool dispatch,
	std::vector<const Bunny::ShaderOverrideConfig*> *configs);


void CopyShaderOverrideConfigs(
	const std::vector<const Bunny::ShaderOverrideConfig*> &configs,
	std::vector<Bunny::ShaderOverrideConfig> *snapshot);


void MergeTextureOverrideDrawMatchUsage(
	const Bunny::TextureOverrideConfig &config,
	DX12DrawMatchUsage *usage);


void AppendUniqueDrawMatchUsageTargetLocked(
	const Bunny::CommandListTarget &target,
	std::vector<Bunny::CommandListTarget> *targets);


bool DrawMatchUsageCommandListRuntimeEffectLocked(const std::wstring &name);


void CollectCheckTextureOverrideTargetsFromActionsLocked(
	const std::vector<Bunny::CommandListAction> &actions,
	UINT depth,
	std::unordered_set<std::wstring> *commandListStack,
	std::vector<Bunny::CommandListTarget> *targets);


void CollectCheckTextureOverrideTargetsFromShaderOverrideLocked(
	const Bunny::ShaderOverrideConfig &config,
	std::vector<Bunny::CommandListTarget> *targets);



void MergeDescriptorTextureOverrideDrawMatchUsageLocked(
	DX12DrawMatchUsage *usage);


void MergeIaTextureOverrideDrawMatchUsageLocked(
	bool indexBuffer,
	uint32_t vertexSlot,
	DX12DrawMatchUsage *usage);


DX12DrawMatchUsage BuildTextureOverrideDrawMatchUsageLocked(
	const std::vector<Bunny::CommandListTarget> &targets);


DX12DrawMatchUsage BuildDrawMatchUsageLocked(
	const std::vector<const Bunny::ShaderOverrideConfig*> &configs);


DX12DrawMatchUsage BuildDrawMatchUsageLocked(
	const std::vector<Bunny::ShaderOverrideConfig> &configs);


class DX12ShaderOverrideConfigView
{
public:
	void SetOwnedSnapshot(
		const std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> &snapshot)
	{
		mOwnedSnapshot = snapshot;
		mFallbackSnapshot.clear();
	}

	std::vector<Bunny::ShaderOverrideConfig> *MutableFallbackSnapshot()
	{
		mOwnedSnapshot.reset();
		return &mFallbackSnapshot;
	}

	const std::vector<Bunny::ShaderOverrideConfig> &Get() const
	{
		return mOwnedSnapshot ? *mOwnedSnapshot : mFallbackSnapshot;
	}

private:
	std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> mOwnedSnapshot;
	std::vector<Bunny::ShaderOverrideConfig> mFallbackSnapshot;
};


// PSO-Create-Time pre-compiled override plan: snapshots all shader override configs
// for a PSO so draw-time discovery and per-draw deep copy are eliminated.
// Populated in RecordGraphicsPipelineState; consumed in PrepareShaderOverrideReplacement.
class DX12CompiledPsoOverridePlan
{
public:
	bool valid = false;
	bool alwaysMiss = false;
	UINT64 generation = 0;
	bool drawDecisionMetadataValid = false;
	std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> configSnapshot;
	std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> compiledPlanSnapshot;
	std::shared_ptr<const DX12ModIaReplacement> staticReplacementSnapshot;
	DX12IaHashTargetPlan drawTargetPlan;
	DX12IaHashTargetPlan drawDirectTargetPlan;
	DX12DrawMatchUsage drawMatchUsage;
	DX12DrawMatchUsage drawDirectDrawMatchUsage;
	std::shared_ptr<const DX12IndirectDrawPlan> indirectDraw;
	bool drawDirectTextureChecksOnly = false;
	bool staticReplacementReady = false;
};


inline std::unordered_map<ID3D12PipelineState*, DX12CompiledPsoOverridePlan> gPsoOverridePlans;

inline SRWLOCK gPsoOverridePlansLock = SRWLOCK_INIT;





class DX12CompiledPsoPlanTlsCache
{
public:
	ID3D12PipelineState *pipelineState = nullptr;
	UINT64 reloadGeneration = 0;
	UINT64 retirementVersion = 0;
	bool valid = false;
	bool alwaysMiss = false;
	std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> configSnapshot;
	std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> compiledPlanSnapshot;

	void Store(
		ID3D12PipelineState *newPipelineState,
		UINT64 newReloadGeneration,
		bool newAlwaysMiss,
		const std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> &newConfigSnapshot,
		const std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> &newCompiledPlanSnapshot)
	{
		pipelineState = newPipelineState;
		retirementVersion = DX12PipelineRetirementVersion();
		reloadGeneration = newReloadGeneration;
		valid = true;
		alwaysMiss = newAlwaysMiss;
		configSnapshot = newConfigSnapshot;
		compiledPlanSnapshot = newCompiledPlanSnapshot;
	}
};


inline thread_local DX12CompiledPsoPlanTlsCache gCompiledPsoPlanTlsCache;


bool TryLoadCompiledPsoPlan(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> *configSnapshot,
	std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> *compiledPlanSnapshot,
	bool *alwaysMiss);


bool TryLoadCompiledPsoDrawDecisionMetadata(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	DX12IaHashTargetPlan *drawTargetPlan,
	DX12IaHashTargetPlan *drawDirectTargetPlan,
	DX12DrawMatchUsage *drawMatchUsage,
	DX12DrawMatchUsage *drawDirectDrawMatchUsage,
	bool *drawDirectTextureChecksOnly,
	std::shared_ptr<const DX12IndirectDrawPlan> &indirectDraw);


std::shared_ptr<const DX12ModIaReplacement> DX12ModFindStaticReplacementSnapshotForPso(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration);


inline std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>>
BuildCompiledShaderOverridePlanSnapshot(
	const std::vector<Bunny::ShaderOverrideConfig> &configSnapshot)
{
	if (configSnapshot.empty())
		return nullptr;
	std::shared_ptr<std::vector<DX12CompiledShaderOverridePlan>> compiledPlans =
		std::make_shared<std::vector<DX12CompiledShaderOverridePlan>>();
	compiledPlans->reserve(configSnapshot.size());
	for (const Bunny::ShaderOverrideConfig &config : configSnapshot) {
		DX12CompiledShaderOverridePlan plan;
		BuildCompiledShaderOverridePlanFromParts(
			config.handlingSkip,
			config.commandLists,
			config.actions,
			gCompiledCommandListPlans,
			&plan,
			config.depthFilter);
		plan.shaderHash = config.hash;
		plan.explicitStageMask = config.explicitStageMask;
		if (plan.unsupported)
			return nullptr;
		compiledPlans->push_back(std::move(plan));
	}
	return compiledPlans;
}


inline std::shared_ptr<const DX12ModIaReplacement>
BuildStaticReplacementSnapshotFromCompiledPlans(
	const std::vector<DX12CompiledShaderOverridePlan> &plans);


void StoreCompiledPsoPlan(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	const std::vector<Bunny::ShaderOverrideConfig> &configSnapshot,
	const DX12IaHashTargetPlan *drawTargetPlan = nullptr,
	const DX12IaHashTargetPlan *drawDirectTargetPlan = nullptr,
	const DX12DrawMatchUsage *drawMatchUsage = nullptr,
	const DX12DrawMatchUsage *drawDirectDrawMatchUsage = nullptr,
	const bool *drawDirectTextureChecksOnly = nullptr);


void StoreStaticReplacementForPso(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	const DX12ModIaReplacement &replacement);


void ClearCompiledPsoPlans();


bool ReplacementHasAnyEffect(const DX12ModIaReplacement &replacement);


bool ReplacementIsStaticTemplateCandidate(
	const DX12CommandListExecutor &executor,
	const std::vector<DX12PendingResourceViewRequest> &pendingResourceViews,
	const DX12ModIaReplacement &replacement);


bool CompiledCommandListPlanIsStaticTemplateCandidate(
	const DX12CompiledCommandListPlan &plan);


bool CompiledShaderOverridePlanIsStaticTemplateCandidate(
	const DX12CompiledShaderOverridePlan &plan);


inline std::shared_ptr<const DX12ModIaReplacement>
BuildStaticReplacementSnapshotFromCompiledPlans(
	const std::vector<DX12CompiledShaderOverridePlan> &plans)
{
	for (const DX12CompiledShaderOverridePlan &plan : plans) {
		if (!CompiledShaderOverridePlanIsStaticTemplateCandidate(plan))
			return nullptr;
	}

	DX12ModIaReplacement replacement;
	DX12IaHashState emptyIa = EmptyIaHashState();
	DX12CommandListExecutor executor(
		nullptr, nullptr, emptyIa, {}, &replacement, nullptr);
	executor.SetExecutionMode(true, true);
	for (const DX12CompiledShaderOverridePlan &plan : plans)
		executor.RunCompiledShaderOverridePlan(plan);
	if (!ReplacementHasAnyEffect(replacement))
		return nullptr;
	return std::make_shared<const DX12ModIaReplacement>(replacement);
}


bool ShaderOverrideNegativeCacheEnabled(
	bool allowDescriptorIndependentNegativeCache);


DX12ShaderOverrideNegativeCacheKey MakeShaderOverrideNegativeCacheKey(
	ID3D12PipelineState *pipelineState,
	const DX12IaHashState &iaState,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	const DX12DrawMatchUsage &usage);


UINT64 HashShaderOverrideNegativeCacheKey(
	const DX12ShaderOverrideNegativeCacheKey &key);


bool TryFindShaderOverrideNegativeCache(
	const DX12ShaderOverrideNegativeCacheKey &key);


void StoreShaderOverrideNegativeCache(
	const DX12ShaderOverrideNegativeCacheKey &key);


void ClearShaderOverrideNegativeCache();


bool TryFindCachedShaderOverridesForPsoLocked(
	ID3D12PipelineState *pipelineState, bool dispatch,
	std::vector<const Bunny::ShaderOverrideConfig*> *configs);


// Public draw-path PSO plan lookup used before IA hash work.
// This avoids building IA hashes for PSOs with no matching shader overrides.
bool TryFindCachedShaderOverrideIaTargetPlanForPsoLocked(
	ID3D12PipelineState *pipelineState,
	DX12IaHashTargetPlan *targetPlan);


bool TryFindCachedShaderOverrideDirectIaTargetPlanForPsoLocked(
	ID3D12PipelineState *pipelineState,
	DX12IaHashTargetPlan *targetPlan);


bool TryFindCachedShaderOverrideDirectTextureChecksOnlyForPsoLocked(
	ID3D12PipelineState *pipelineState,
	bool *directTextureChecksOnly);


bool TryFindCachedShaderOverrideDrawMatchUsageForPsoLocked(
	ID3D12PipelineState *pipelineState,
	DX12DrawMatchUsage *drawMatchUsage,
	std::shared_ptr<const DX12IndirectDrawPlan> &indirectDraw);


void FindShaderOverridesForPsoLocked(
	ID3D12PipelineState *pipelineState, bool dispatch,
	std::vector<const Bunny::ShaderOverrideConfig*> *configs,
	unsigned explicitStages = 0);


bool DX12ModCompileDrawDecision(
	ID3D12PipelineState *pipelineState,
	DX12CompiledDrawDecision *decision, unsigned explicitStages);


bool DX12ModHasAnyDirectIaTextureOverrideCandidate(
	const DX12IaHashState &iaState,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance);


bool DX12ModHasAnyDirectDescriptorTextureOverrideCandidate(
	ID3D12GraphicsCommandList *commandList,
	const DX12IaHashTargetPlan &targetPlan,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance);


void BackfillCompiledPsoPlanFromFallback(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	const std::vector<Bunny::ShaderOverrideConfig> &configSnapshot);


bool DX12ModPrepareShaderOverrideReplacement(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState,
	bool hasActiveShaderOverrides,
	const DX12IaHashState &iaState,
	const DrawCallParameters &call,
	const DX12CompiledDrawDecision &decision,
	DX12ModIaReplacement *replacement,
	bool &evaluatedDynamicCommands,
	bool allowDescriptorIndependentNegativeCache,
	ID3D12Device *cachedDevice,
	bool skipDirectDescriptorTargets,
	std::shared_ptr<const DX12ModIaReplacement> *generatedStaticReplacement);


void DX12ModRunPostShaderOverrideReplacement(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState,
	const DX12IaHashState &iaState,
	const DrawCallParameters &call,
	DX12ModIaReplacement *replacement);


bool ShaderOverrideHasSkipLocked(uint64_t hash);


bool ShaderBytecodeHasSkipLocked(const D3D12_SHADER_BYTECODE &bytecode);



void UpdateStoredPsoSkipLocked(DX12StoredPso *record);


bool DX12ModGetPipelineStateSkipFlags(
	ID3D12PipelineState *pipelineState,
	const DX12PsoShaderInfo *shaderInfo,
	bool *skipDraw,
	bool *skipDispatch);


UINT64 DX12ModGetReloadGeneration();


UINT64 DX12ModGetReloadGenerationFast();
UINT64 DX12ModGetShaderFixGenerationFast();


void DX12ModRecordGraphicsPipelineState(
	ID3D12Device *device, ID3D12PipelineState *pipelineState,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc);


void DX12ModRecordComputePipelineState(
	ID3D12Device *device, ID3D12PipelineState *pipelineState,
	const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc);





bool DX12ModApplyDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement,
	bool executeOriginalDraw);



void DX12ModRestoreDrawSrvReplacement(
	ID3D12GraphicsCommandList *commandList,
	DX12ModIaReplacement *replacement);


void DX12ModClearIaReplacementRuntimeCaches();

// PreSkin DynamicUAV output resize map.
// Maps original game-created output UAV resources to resized buffers
// when the mod vertex count exceeds the original capacity.
// The IASetVertexBuffers hook reads this map to redirect vb0 reads.

class DX12PreSkinOutputResizeEntry
{
public:
	ID3D12Resource *resizedResource = nullptr;
	UINT64 originalGpuVa = 0;
	UINT64 originalByteWidth = 0;
	UINT64 resizedByteWidth = 0;
	UINT stride = 0;
	UINT64 resizedGpuVa = 0;
	uint64_t producerTag = 0;
};

inline constexpr size_t kMaxPreSkinNamespaces = 1024;
inline std::atomic<LONG> gPreSkinNamespaceLastPresent[kMaxPreSkinNamespaces];
inline std::atomic<uint8_t> gPreSkinNamespacePreloadQueued[kMaxPreSkinNamespaces];

inline void DX12ModResetPreSkinNamespaceActivity() noexcept
{
	for (size_t i = 0; i < kMaxPreSkinNamespaces; ++i) {
		gPreSkinNamespaceLastPresent[i].store(-1000, std::memory_order_relaxed);
		gPreSkinNamespacePreloadQueued[i].store(0, std::memory_order_relaxed);
	}
}

void DX12ModScheduleActiveNamespacePreload(
	ID3D12Device *device,
	int32_t nsIndex,
	const std::wstring &iniNamespace,
	UINT64 generation);

inline void DX12ModMarkNamespacePreSkinActive(int32_t nsIndex, LONG curPresent) noexcept
{
	if (nsIndex < 0 || static_cast<size_t>(nsIndex) >= kMaxPreSkinNamespaces)
		return;
	auto &slot = gPreSkinNamespaceLastPresent[static_cast<size_t>(nsIndex)];
	if (slot.load(std::memory_order_relaxed) != curPresent)
		slot.store(curPresent, std::memory_order_relaxed);
}

inline bool DX12ModIsNamespacePreSkinRecentlyActive(int32_t nsIndex) noexcept
{
	if (nsIndex < 0 || static_cast<size_t>(nsIndex) >= kMaxPreSkinNamespaces)
		return true;
	const LONG last = gPreSkinNamespaceLastPresent[static_cast<size_t>(nsIndex)]
		.load(std::memory_order_relaxed);
	if (last < 0)
		return false;
	const LONG cur = DX12RuntimeState::GetPresentCount();
	return cur <= last ? ((last - cur) <= 2) : ((cur - last) <= 8);
}

inline bool DX12ModTextureOverrideMatchesPreSkinIdentity(
	const Bunny::TextureOverrideConfig &config,
	uint64_t vb0PreSkinProducerTag) noexcept
{
	if (config.hasMatchPreSkinOutput &&
		vb0PreSkinProducerTag != config.matchPreSkinOutputTag)
		return false;
	if (config.matchNamespacePreSkinIndex >= 0 &&
		!DX12ModIsNamespacePreSkinRecentlyActive(config.matchNamespacePreSkinIndex))
		return false;
	return true;
}


void DX12PerfDiagSetIndepCacheBlockDetail(std::wstring_view detail);

inline std::unordered_map<UINT64, DX12PreSkinOutputResizeEntry>
	gPreSkinOutputResizeMap;

using DX12PreSkinOutputResizeEntryMap =
	std::unordered_map<UINT64, DX12PreSkinOutputResizeEntry>;

inline std::unordered_map<IUnknown*, DX12PreSkinOutputResizeEntryMap>
	gPreSkinOutputResizeCommandListMaps;

inline SRWLOCK gPreSkinOutputResizeLock = SRWLOCK_INIT;

inline std::atomic<bool> gHasPreSkinOutputResizeBindings{false};

inline std::atomic<UINT64> gPreSkinOutputResizeGeneration{1};


void BumpPreSkinOutputResizeGeneration();


IUnknown *PreSkinOutputResizeCommandListIdentity(
	ID3D12GraphicsCommandList *commandList);


ID3D12Resource *StorePreSkinOutputResizeEntryLocked(
	DX12PreSkinOutputResizeEntryMap *entries,
	const DX12PreSkinOutputResizeEntry &entry);


void DX12ModRegisterPreSkinOutputResize(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource, ID3D12Resource *resizedResource,
	UINT64 originalByteWidth, UINT64 resizedByteWidth, UINT stride,
	uint64_t producerTag);


DX12PreSkinOutputResizeEntry *FindPreSkinOutputResizeEntryLocked(
	DX12PreSkinOutputResizeEntryMap *entries,
	UINT64 viewGpuVa,
	UINT64 *sourceOffset);


bool DX12ModResolvePreSkinOutputResizeByGpuVa(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa, DX12PreSkinOutputResizeBinding *binding);


UINT64 DX12ModGetPreSkinOutputResizeGeneration();


bool DX12ModHasPreSkinOutputResizeBindings();


// Plain volatile probe: the flag only ever goes 0->1 on the first cache entry
// after a clear and is reset under the cache lock, so a stale 1 is
// conservative (the IA replay gate does a lookup and finds nothing), never a
// missed redirect. Present clears the frame-local publish map, so this
// fence-owned-cache hint is what keeps the gate trying when producer and
// consumer record on opposite sides of that boundary.
bool DX12ModHasPreSkinOutputResizeCacheEntries();


// Lock-free "is there anything a pre-skin IA redirect could still retarget"
// latch and the two VA-range probes behind the IA bind gate; see
// Core/DX12ModState.h for the full contract.
bool DX12ModHasPreSkinIaRedirectTargets();


bool DX12ModHasUnenumerablePreSkinRedirectTargets();


bool DX12ModMayNeedPreSkinOutputResizeRedirect(
	const D3D12_VERTEX_BUFFER_VIEW *views, const bool *hasViews, UINT count);


void DX12ModForgetPreSkinOutputResizesForCommandList(
	ID3D12GraphicsCommandList *commandList);


void DX12ModClearPreSkinOutputResizeMap();

// Shared immediate GPU command batch for [Key*], [Preset*], and native [Present]
// actions that require a live direct command list (GPU copy/copy_desc/resolve_msaa,
// clear, dump, compute CustomShader dispatch). Zero overhead when unused.
class DX12ImmediatePresentGpuRunner
{
public:
	DX12ImmediatePresentGpuRunner(IDXGISwapChain *swapChain, UINT64 generation);
	~DX12ImmediatePresentGpuRunner();

	DX12ImmediatePresentGpuRunner(const DX12ImmediatePresentGpuRunner &) = delete;
	DX12ImmediatePresentGpuRunner &operator=(const DX12ImmediatePresentGpuRunner &) = delete;

	IDXGISwapChain *ActiveSwapChain();
	ID3D12Device *EnsureDevice();
	DX12CommandListExecutor *EnsureExecutor(const DrawCallParameters &call);
	bool Flush(bool waitForGpu = true);

private:
	IDXGISwapChain *mSwapChain = nullptr;
	Microsoft::WRL::ComPtr<IDXGISwapChain> mFallbackSwapChain;
	UINT64 mGeneration = 0;
	Microsoft::WRL::ComPtr<ID3D12Device> mDevice;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> mQueue;
	Bunny::DX12PresentOverlayChannel *mChannel = nullptr;
	std::unique_lock<std::mutex> mComposeLock;
	std::unique_ptr<Bunny::DX12PresentOverlayChannel::RecordScope> mRecordScope;
	ID3D12GraphicsCommandList *mList = nullptr;
	DX12IaHashState mEmptyIa;
	DX12ModIaReplacement mReplacement;
	std::unique_ptr<DX12CommandListExecutor> mExecutor;
	bool mRecording = false;
};


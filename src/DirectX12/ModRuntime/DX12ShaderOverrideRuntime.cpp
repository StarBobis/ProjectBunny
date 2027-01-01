// DX12ShaderOverrideRuntime.cpp: shader override runtime: PSO records, override plans, caches and pipeline replacement.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"
#include "DX12DerivedRootSignature.h"
#include "DX12CustomShaderCompile.h"
#include "DX12CustomShaderPipeline.h"
#include "DX12ShaderFixIndex.h"
#include "DX12ShaderFixFiles.h"
#include "DX12DispatchCommandLists.h"
#include "ShaderTools/DX12ShaderReflection.h"
#include "ShaderTools/DX12ShaderModelParse.h"
#include "ShaderTools/DX12DxilPsEpilogue.h"
#include "Config/DX12CpuCommandLists.h"
#include "Config/DX12ShaderDirectory.h"
#include "ShaderBytecodeHash.h"
#include <bit>


void ReleaseStoredPso(DX12StoredPso *record)
{
	if (!record)
		return;
	record->replacement.reset();
	if (record->device) {
		record->device->Release();
		record->device = nullptr;
	}
	if (record->graphicsRootSignature) {
		record->graphicsRootSignature->Release();
		record->graphicsRootSignature = nullptr;
	}
	if (record->computeRootSignature) {
		record->computeRootSignature->Release();
		record->computeRootSignature = nullptr;
	}
}


static std::map<std::pair<ID3D12PipelineState*, unsigned>, DX12ShaderOverridePsoMatchCache> gExplicitStagePsoMatchCache;
static UINT64 gExplicitStagePsoMatchCacheGeneration = 0;

static void EraseExplicitStagePsoMatchCacheLocked(ID3D12PipelineState *pipeline)
{
	if (!pipeline)
		return;
	for (auto it = gExplicitStagePsoMatchCache.begin(); it != gExplicitStagePsoMatchCache.end(); ) {
		if (it->first.first == pipeline)
			it = gExplicitStagePsoMatchCache.erase(it);
		else
			++it;
	}
}

namespace {
std::atomic<UINT64> gPsoDetachEpoch{1};
}

// gModLock protects the live record and match cache. Release the detached
// creation inputs and variants after unlocking, including on repeated library loads.
void DX12DetachPipelineRecordLocked(ID3D12PipelineState *pipeline, DX12StoredPso &previous)
{
	gPsoDetachEpoch.fetch_add(1, std::memory_order_release);
	if (auto it = gPsoRecords.find(pipeline); it != gPsoRecords.end()) {
		previous = std::move(it->second);
		gPsoRecords.erase(it);
	}
	gShaderOverridePsoMatchCache.erase(pipeline);
	EraseExplicitStagePsoMatchCacheLocked(pipeline);
	AcquireSRWLockExclusive(&gPsoOverridePlansLock);
	gPsoOverridePlans.erase(pipeline);
	ReleaseSRWLockExclusive(&gPsoOverridePlansLock);
}

void StoreShaderBytecode(
	const D3D12_SHADER_BYTECODE &source, std::vector<unsigned char> *storage,
	D3D12_SHADER_BYTECODE *target)
{
	if (!storage || !target)
		return;

	*target = {};
	storage->clear();
	if (!source.pShaderBytecode || source.BytecodeLength == 0)
		return;

	storage->resize(source.BytecodeLength);
	memcpy(storage->data(), source.pShaderBytecode, source.BytecodeLength);
	target->pShaderBytecode = storage->data();
	target->BytecodeLength = storage->size();
	DX12RegisterShaderResourceLayout(
		DX12ModHashShaderBytecode(source.pShaderBytecode, source.BytecodeLength),
		source.pShaderBytecode, source.BytecodeLength);
}


template<typename T>
void CopyPsoArray(const T *source, size_t count, std::vector<T> *storage)
{
	storage->clear();
	if (source && count)
		storage->assign(source, source + count);
}

void CopyPsoCreationSnapshot(const DX12StoredPso &source, DX12StoredPso *target)
{
	// Snapshot only creation inputs, never the cached replacement or its
	// ownership. The caller retains device/root-signature COM references before
	// dropping gModLock, and releases them after native creation.
	target->kind = source.kind;
	target->stream = source.stream;
	target->device = source.device;
	target->graphicsRootSignature = source.graphicsRootSignature;
	target->computeRootSignature = source.computeRootSignature;
	target->graphicsDesc = source.graphicsDesc;
	target->computeDesc = source.computeDesc;
	target->vsBytecode = source.vsBytecode;
	target->psBytecode = source.psBytecode;
	target->dsBytecode = source.dsBytecode;
	target->hsBytecode = source.hsBytecode;
	target->gsBytecode = source.gsBytecode;
	target->csBytecode = source.csBytecode;
	target->inputElements = source.inputElements;
	target->inputSemantics = source.inputSemantics;
	target->streamOutputEntries = source.streamOutputEntries;
	target->streamOutputSemantics = source.streamOutputSemantics;
	target->streamOutputStrides = source.streamOutputStrides;
	target->cachedPsoBytes = source.cachedPsoBytes;
	target->RebindOwnedPointers();
}

void DeepCopyGraphicsDesc(
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC *source, DX12StoredPso *record)
{
	record->graphicsDesc = *source;
	record->graphicsRootSignature = source->pRootSignature;
	if (record->graphicsRootSignature)
		record->graphicsRootSignature->AddRef();
	StoreShaderBytecode(source->VS, &record->vsBytecode, &record->graphicsDesc.VS);
	StoreShaderBytecode(source->PS, &record->psBytecode, &record->graphicsDesc.PS);
	StoreShaderBytecode(source->DS, &record->dsBytecode, &record->graphicsDesc.DS);
	StoreShaderBytecode(source->HS, &record->hsBytecode, &record->graphicsDesc.HS);
	StoreShaderBytecode(source->GS, &record->gsBytecode, &record->graphicsDesc.GS);
	CopyPsoArray(source->InputLayout.pInputElementDescs, source->InputLayout.NumElements, &record->inputElements);
	record->inputSemantics.resize(record->inputElements.size());
	for (size_t i = 0; i < record->inputElements.size(); ++i)
		if (record->inputElements[i].SemanticName)
			record->inputSemantics[i] = record->inputElements[i].SemanticName;
	CopyPsoArray(source->StreamOutput.pSODeclaration, source->StreamOutput.NumEntries, &record->streamOutputEntries);
	record->streamOutputSemantics.resize(record->streamOutputEntries.size());
	for (size_t i = 0; i < record->streamOutputEntries.size(); ++i)
		if (record->streamOutputEntries[i].SemanticName)
			record->streamOutputSemantics[i] = record->streamOutputEntries[i].SemanticName;
	CopyPsoArray(source->StreamOutput.pBufferStrides, source->StreamOutput.NumStrides, &record->streamOutputStrides);
	CopyPsoArray(static_cast<const unsigned char*>(source->CachedPSO.pCachedBlob),
		source->CachedPSO.CachedBlobSizeInBytes, &record->cachedPsoBytes);
	record->RebindOwnedPointers();
}


void DeepCopyComputeDesc(
	const D3D12_COMPUTE_PIPELINE_STATE_DESC *source, DX12StoredPso *record)
{
	record->computeDesc = *source;
	record->computeRootSignature = source->pRootSignature;
	if (record->computeRootSignature)
		record->computeRootSignature->AddRef();
	StoreShaderBytecode(source->CS, &record->csBytecode, &record->computeDesc.CS);
	CopyPsoArray(static_cast<const unsigned char*>(source->CachedPSO.pCachedBlob),
		source->CachedPSO.CachedBlobSizeInBytes, &record->cachedPsoBytes);
	record->RebindOwnedPointers();
}


namespace {
std::atomic<uint32_t> gDX12ShaderHashType{static_cast<uint32_t>(DX12ShaderHashType::Fnv)};
}

void DX12SetShaderHashType(DX12ShaderHashType type)
{
	gDX12ShaderHashType.store(static_cast<uint32_t>(type), std::memory_order_release);
}

DX12ShaderHashType DX12GetShaderHashType()
{
	return static_cast<DX12ShaderHashType>(gDX12ShaderHashType.load(std::memory_order_acquire));
}

uint64_t DX12ModHashShaderBytecode(const void *data, size_t size)
{
	migoto::ShaderHashType requested = migoto::ShaderHashType::Fnv;
	switch (DX12GetShaderHashType()) {
	case DX12ShaderHashType::Fnv:
		requested = migoto::ShaderHashType::Fnv;
		break;
	case DX12ShaderHashType::Embedded:
		requested = migoto::ShaderHashType::Embedded;
		break;
	case DX12ShaderHashType::Bytecode:
		requested = migoto::ShaderHashType::Bytecode;
		break;
	}
	return migoto::ComputeShaderHash(
		data,
		size,
		requested,
		migoto::ShaderFnvVariant::Fnv1a,
		true,
		true);
}


bool DX12ModHasShaderFixes()
{
	return DX12RuntimeState::IsModsMasterEnabled() &&
		gHasShaderFixCandidates.load(std::memory_order_acquire) &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModShaderPso);
}

bool DX12ModHasActiveShaderOverrides()
{
	return (DX12ModGetHotPathFlags() & DX12_MOD_HOT_SHADER_OVERRIDES) != 0;
}


bool DX12ModNeedsShaderDescriptorTracking()
{
	return (DX12ModGetHotPathFlags() &
			DX12_MOD_HOT_SHADER_DESCRIPTOR_TRACK) != 0;
}


bool DX12ModHasActiveTextureOverrides()
{
	return DX12RuntimeState::IsModsMasterEnabled() &&
		   DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute) &&
		   gHasTextureOverrides != 0 &&
		   gHasShaderTriggeredTextureOverrides != 0;
}


bool DX12ModHasConfiguredTextureOverrides()
{
	return DX12RuntimeState::IsModsMasterEnabled() &&
		   gHasTextureOverrides != 0 &&
		   DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute);
}


bool DX12ModNeedsPresentReplacement()
{
	return gHasPresentRuntimeEffect != 0 &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute) &&
		DX12StageGates::Enabled(DX12StageGates::Gate::ModPresent) &&
		DX12RuntimeState::IsModsMasterEnabled();
}


UINT32 DX12ModGetHotPathFlags()
{
	using namespace DX12StageGates;
	if (!Enabled(Gate::ModExecute) || !DX12RuntimeState::IsModsMasterEnabled())
		return 0;
	UINT32 flags = 0;
	const bool hasShaderOverrides =
		gHasShaderOverrides != 0 || gHasShaderRegexes != 0;
	const bool hasTextureOverrides =
		gHasTextureOverrides != 0 &&
		gHasShaderTriggeredTextureOverrides != 0;
	const bool hasIndependentIndexedDraws =
		gHasIndependentIndexedDrawRanges.load(std::memory_order_relaxed);
	const bool hasDrawOverrideWork = Enabled(Gate::ModDrawMatch) &&
		(hasShaderOverrides || hasTextureOverrides || hasIndependentIndexedDraws);
	const bool present = gHasPresentRuntimeEffect != 0 && Enabled(Gate::ModPresent);

	if (hasShaderOverrides && (Enabled(Gate::ModDrawMatch) || Enabled(Gate::ModDispatch)))
		flags |= DX12_MOD_HOT_SHADER_OVERRIDES;
	if ((hasDrawOverrideWork || present) && gHasIaResidentStateRequirements != 0)
		flags |= DX12_MOD_HOT_IA_RESIDENT_STATE;
	if (present)
		flags |= DX12_MOD_HOT_PRESENT_REPLACEMENT;
	if (Enabled(Gate::ModPreskinProbe) && hasTextureOverrides &&
		gHasPreSkinTextureOverrideCandidates != 0)
	{
		flags |= DX12_MOD_HOT_PRE_SKIN_PROBE;
		const bool hasActivePreSkinOverrides =
			gHasActivePreSkinTextureOverridesFast != 0;
		if (hasActivePreSkinOverrides ||
			gPreSkinBindingIdleFrames < kPreSkinBindingIdleMax)
		{
			flags |= DX12_MOD_HOT_PRE_SKIN_BINDING_TRACK;
		}
	}
	if (Enabled(Gate::ModDrawSrv) && (Enabled(Gate::ModDrawMatch) || present) &&
		(hasTextureOverrides || (hasIndependentIndexedDraws && Enabled(Gate::ModDrawMatch))) &&
		gHasDrawSrvTextureReplacementOverrides != 0)
		flags |= DX12_MOD_HOT_DRAW_SRV_SLOT_REPLACEMENT;
	if (CompleteLogicalViews() && gHasShaderDescriptorTextureOverrideTriggers != 0)
	{
		flags |= DX12_MOD_HOT_SHADER_DESCRIPTOR_TRACK;
	}
	const unsigned stages = gBindingProperties;
	if ((hasDrawOverrideWork || present) && (stages & DX12GraphicsSrvTableAccess))
		flags |= DX12_MOD_HOT_GRAPHICS_SRV_TABLE;
	if (CompleteLogicalViews() && (hasDrawOverrideWork || present || (hasShaderOverrides && Enabled(Gate::ModDispatch)))) {
		if (gHasNativeIaRegions)
			flags |= DX12_MOD_HOT_IA_BUFFER_REGION;
		if (stages & MigotoCommandVmUtils::IaProperties)
			flags |= DX12_MOD_HOT_IA_PROPERTY;
		if (stages & MigotoCommandVmUtils::TextureFilterProperty)
			flags |= DX12_MOD_HOT_TEXTURE_FILTER_HASH;
		if (stages & MigotoCommandVmUtils::GraphicsSrvProperties)
			flags |= DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY;
		if (stages & MigotoCommandVmUtils::ComputeSrvProperties)
			flags |= DX12_MOD_HOT_COMPUTE_SRV_PROPERTY;
	} else if (Enabled(Gate::NativePaletteViews) &&
		(hasDrawOverrideWork || present) &&
		(stages & MigotoCommandVmUtils::GraphicsSrvProperties)) {
		flags |= DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY;
	}
	if (gHasDispatchResourceBindings != 0 && Enabled(Gate::ModDispatch))
		flags |= DX12_MOD_HOT_DISPATCH_BINDINGS;
	if (DX12TextureTransitions::enabled.load(std::memory_order_relaxed) &&
		(Enabled(Gate::ModDrawMatch) || Enabled(Gate::ModPresent) || Enabled(Gate::ModCustomCompute)))
		flags |= DX12_MOD_HOT_TEXTURE_CAPTURE;
	if (DX12StoreCbv::enabled.load(std::memory_order_relaxed) && (Enabled(Gate::ModDrawMatch) || Enabled(Gate::ModDispatch)))
		flags |= DX12_MOD_HOT_STORE_CBV;
	if (gHasCustomCompute != 0 && Enabled(Gate::ModCustomCompute))
		flags |= DX12_MOD_HOT_CUSTOM_COMPUTE;
	// Plan step 3.2: bind-time static IA replacements keep their staleness
	// bookkeeping on DX12ActiveIaState (checked lazily by
	// RestoreStaleStaticIaBindings once per content/resolve generation change).
	// IA resident state keeps the recorded views fresh. FLAG_SHADER_OVERRIDES
	// is deliberately NOT forced here: static IA replacement is unrelated to
	// shader overrides, and forcing the flag made every draw enter the full
	// HandleDrawOverrides chain (plan fix B).
	if (DX12HasStaticIaReplacements())
		flags |= DX12_MOD_HOT_IA_RESIDENT_STATE;
	return flags;
}


bool ShaderModelMatchesRegex(
	const Bunny::ShaderRegexConfig &regex, const std::string &shaderModel)
{
	if (shaderModel.empty())
		return false;
	for (const std::string &model : regex.shaderModels) {
		if (model == shaderModel)
			return true;
	}
	return false;
}


Bunny::ShaderOverrideConfig MakeShaderOverrideFromRegex(
	const Bunny::ShaderRegexConfig &regex, uint64_t hash)
{
	Bunny::ShaderOverrideConfig config;
	config.section = regex.section;
	config.originalSection = regex.originalSection;
	config.sourcePath = regex.sourcePath;
	config.sourceDir = regex.sourceDir;
	config.iniNamespace = regex.iniNamespace;
	config.hash = hash;
	config.handlingSkip = regex.handlingSkip;
	config.commandLists = regex.commandLists;
	config.actions = regex.actions;
	return config;
}


static float StageFilterValueLocked(UINT64 hash, const std::string &model, bool explicitFile, bool boundDxilPatch)
{
	const auto direct = gShaderOverrides.find(hash);
	bool matched = direct != gShaderOverrides.end();
	float index = matched ? direct->second.filterIndex : migoto::UnsetShaderFilterIndex;
	if (!explicitFile && index == migoto::UnsetShaderFilterIndex) {
		for (const auto &[name, group] : gShaderRegexes) {
			if (group.filterIndex == migoto::UnsetShaderFilterIndex &&
				!ShaderRegexHasExecutableCommands(group, !gTextureOverrides.empty()) &&
				!(model.starts_with("cs_") && DX12DispatchRegexHasCommandsLocked(group.section)))
				continue;
			if (!DX12ShaderRegexMatchedLocked(group, hash, model, boundDxilPatch))
				continue;
			matched = true;
			migoto::LinkShaderFilterIndex(index, group.filterIndex);
			if (index != migoto::UnsetShaderFilterIndex)
				break;
		}
	}
	return matched ? migoto::MatchedShaderFilterValue(index) : 0.0f;
}

struct DX12ShaderFilterSnapshot {
	ID3D12PipelineState *pipeline = nullptr;
	UINT64 generation = 0;
	UINT64 retirement = 0;
	unsigned explicitStages = 0;
	std::array<float, migoto::ShaderFilterStages.size()> values{};
};

// Evaluate only when a command actually reads a shader operand. Capture all
// stages together so a partner query uses the same PSO, file sources and rules.
float DX12ReadBoundShaderFilter(ID3D12GraphicsCommandList *commandList, size_t stage)
{
	const auto *state = commandList ? DX12CommandListRuntime::GetStatePtrFast(commandList) : nullptr;
	if (!state || !state->boundGamePipeline || stage >= migoto::ShaderFilterStages.size())
		return -0.0f;
	auto *pipeline = state->boundGamePipeline;
	const auto explicitStages = state->boundExplicitStages;
	const auto retirement = DX12PipelineRetirementVersion();
	static thread_local std::array<DX12ShaderFilterSnapshot, 32> cache{};
	auto &entry = cache[((reinterpret_cast<uintptr_t>(pipeline) >> 4) ^ explicitStages) % cache.size()];
	if (entry.pipeline == pipeline && entry.generation == DX12ModGetReloadGenerationFast() &&
		entry.retirement == retirement && entry.explicitStages == explicitStages)
		return entry.values[stage];

	DX12AcquireShaderOverrideMatchLock(pipeline, true);
	entry.pipeline = pipeline;
	entry.generation = gReloadGeneration;
	entry.retirement = retirement;
	entry.explicitStages = explicitStages;
	entry.values.fill(-0.0f);
	DX12PsoShaderInfo info;
	if (DX12GetPipelineStateShaderInfo(pipeline, &info)) {
		const auto set = [&](size_t i, UINT64 hash, const std::string &model) {
			entry.values[i] = StageFilterValueLocked(hash, model, (explicitStages & (1u << i)) != 0,
				(explicitStages & DX12BoundDxilRegexBit(i)) != 0);
		};
		info.VisitGraphicsStages([&](migoto::GraphicsShaderStage shader, const char *, UINT64 hash, const std::string &model) {
			set(static_cast<size_t>(shader), hash, model);
		});
		if (info.hasCS)
			set(DX12ShaderFixIndex::compute, info.cs, info.csModel);
	}
	ReleaseSRWLockExclusive(&gModLock);
	return entry.values[stage];
}

float DX12ReadBoundShaderReflection(
	ID3D12GraphicsCommandList *commandList,
	Bunny::CommandListShaderStage stage,
	migoto::ShaderReflectionProperty property,
	int slot)
{
	const auto *state = commandList ? DX12CommandListRuntime::GetStatePtrFast(commandList) : nullptr;
	ID3D12PipelineState *pipeline = state ? (state->boundGamePipeline ? state->boundGamePipeline : state->pipelineState) : nullptr;
	if (!pipeline)
		return -0.0f;

	UINT64 stageHash = 0;
	DX12PsoShaderInfo info{};
	if (DX12GetPipelineStateShaderInfo(pipeline, &info)) {
		if (stage == Bunny::CommandListShaderStage::Compute) {
			if (info.hasCS)
				stageHash = info.cs;
		} else {
			info.VisitGraphicsStages([&](migoto::GraphicsShaderStage s, const char *, UINT64 hash, const std::string &) {
				using S = migoto::GraphicsShaderStage;
				const bool match =
					(stage == Bunny::CommandListShaderStage::Vertex && s == S::Vertex) ||
					(stage == Bunny::CommandListShaderStage::Hull && s == S::Hull) ||
					(stage == Bunny::CommandListShaderStage::Domain && s == S::Domain) ||
					(stage == Bunny::CommandListShaderStage::Geometry && s == S::Geometry) ||
					(stage == Bunny::CommandListShaderStage::Pixel && s == S::Pixel);
				if (match)
					stageHash = hash;
			});
		}
	}
	if (!stageHash) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto it = gPsoRecords.find(pipeline);
		if (it != gPsoRecords.end()) {
			const auto &rec = it->second;
			const D3D12_SHADER_BYTECODE *bc = nullptr;
			if (rec.kind == DX12PsoKind::Compute) {
				if (stage == Bunny::CommandListShaderStage::Compute)
					bc = &rec.computeDesc.CS;
			} else {
				switch (stage) {
				case Bunny::CommandListShaderStage::Vertex:   bc = &rec.graphicsDesc.VS; break;
				case Bunny::CommandListShaderStage::Hull:     bc = &rec.graphicsDesc.HS; break;
				case Bunny::CommandListShaderStage::Domain:   bc = &rec.graphicsDesc.DS; break;
				case Bunny::CommandListShaderStage::Geometry: bc = &rec.graphicsDesc.GS; break;
				case Bunny::CommandListShaderStage::Pixel:    bc = &rec.graphicsDesc.PS; break;
				default: break;
				}
			}
			if (bc && bc->pShaderBytecode && bc->BytecodeLength)
				stageHash = DX12ModHashShaderBytecode(bc->pShaderBytecode, bc->BytecodeLength);
		}
		ReleaseSRWLockShared(&gModLock);
	}
	if (!stageHash)
		return -0.0f;

	using Prop = migoto::ShaderReflectionProperty;
	if (property == Prop::CbMask || property == Prop::SrvMask)
		return 0.0f;

	const auto layout = DX12GetShaderResourceLayout(stageHash);
	if (!layout)
		return 0.0f;

	switch (property) {
	case Prop::CbSlotCount:
		return static_cast<float>(layout->cbRange.count);
	case Prop::CbFirstSlot:
		return layout->cbRange.count ? static_cast<float>(layout->cbRange.first) : -1.0f;
	case Prop::CbLastSlot:
		return layout->cbRange.count ? static_cast<float>(layout->cbRange.last) : -1.0f;
	case Prop::SrvSlotCount:
		return static_cast<float>(layout->srvRange.count);
	case Prop::SrvFirstSlot:
		return layout->srvRange.count ? static_cast<float>(layout->srvRange.first) : -1.0f;
	case Prop::SrvLastSlot:
		return layout->srvRange.count ? static_cast<float>(layout->srvRange.last) : -1.0f;
	case Prop::CbType:
		if (slot < 0 || static_cast<size_t>(slot) >= layout->cbSlots.size())
			return -1.0f;
		return static_cast<float>(static_cast<uint8_t>(layout->cbSlots[slot].type));
	case Prop::CbSize:
		if (slot < 0 || static_cast<size_t>(slot) >= layout->cbSlots.size())
			return -1.0f;
		return layout->cbSlots[slot].type == dx12_shader_reflection::CbAccessType::None ?
			-1.0f : static_cast<float>(layout->cbSlots[slot].sizeInFloat4s);
	case Prop::SrvType:
		if (slot < 0 || static_cast<size_t>(slot) >= layout->srvSlots.size())
			return -1.0f;
		return static_cast<float>(static_cast<uint8_t>(layout->srvSlots[slot].type));
	case Prop::SrvStride:
		if (slot < 0 || static_cast<size_t>(slot) >= layout->srvSlots.size())
			return -1.0f;
		return layout->srvSlots[slot].type == dx12_shader_reflection::SrvBindingType::None ?
			-1.0f : static_cast<float>(layout->srvSlots[slot].stride);
	case Prop::SrvDimension:
		if (slot < 0 || static_cast<size_t>(slot) >= layout->srvSlots.size())
			return -1.0f;
		return layout->srvSlots[slot].type == dx12_shader_reflection::SrvBindingType::None ?
			-1.0f : static_cast<float>(layout->srvSlots[slot].dimension);
	default:
		return 0.0f;
	}
}

float DX12ReadBoundInputLayoutElement(
	ID3D12GraphicsCommandList *commandList,
	const DX12CallerInputLayout *activeLayout,
	const std::vector<migoto::InputLayoutElementOverride> *pending,
	unsigned vbSlot,
	std::wstring_view semantic,
	unsigned semanticIndex,
	bool isOffset)
{
	if (!commandList || vbSlot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT || semantic.empty())
		return ResourcePropertyResult::UNKNOWN;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(commandList);
	ID3D12PipelineState *pipeline = state ? (state->boundGamePipeline ? state->boundGamePipeline : state->pipelineState) : nullptr;
	if (!pipeline)
		return ResourcePropertyResult::UNKNOWN;

	std::string targetSemantic;
	if (!migoto::SetInputLayoutSemantic(std::wstring(semantic), targetSemantic))
		return ResourcePropertyResult::UNKNOWN;

	std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
	std::vector<std::string> semantics;
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto it = gPsoRecords.find(pipeline);
		if (it != gPsoRecords.end() && it->second.kind == DX12PsoKind::Graphics) {
			elements = it->second.inputElements;
			semantics = it->second.inputSemantics;
		}
		ReleaseSRWLockShared(&gModLock);
	}
	if (elements.empty() || elements.size() != semantics.size())
		return ResourcePropertyResult::UNKNOWN;
	for (size_t i = 0; i < elements.size(); ++i)
		elements[i].SemanticName = semantics[i].c_str();
	if (activeLayout && activeLayout->size() == elements.size()) {
		for (size_t i = 0; i < activeLayout->size(); ++i) {
			elements[i].Format = (*activeLayout)[i].first;
			elements[i].AlignedByteOffset = (*activeLayout)[i].second;
		}
	}
	if (pending && !pending->empty())
		migoto::ApplyInputLayoutOverrides(elements, *pending);

	std::array<UINT, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> slotCursor{};
	for (const auto &elem : elements) {
		const UINT slot = elem.InputSlot;
		const UINT elemSize = migoto::DxgiFormatSize(elem.Format);
		UINT offset = elem.AlignedByteOffset;
		if (slot < slotCursor.size()) {
			if (offset == D3D12_APPEND_ALIGNED_ELEMENT)
				offset = slotCursor[slot];
			slotCursor[slot] = offset + elemSize;
		}
		if (slot == vbSlot && elem.SemanticIndex == semanticIndex &&
			elem.SemanticName && _stricmp(elem.SemanticName, targetSemantic.c_str()) == 0) {
			return isOffset ? static_cast<float>(offset) : static_cast<float>(elem.Format);
		}
	}
	return ResourcePropertyResult::UNKNOWN;
}

template<class Visit>
static void VisitMatchedShaderRegexesLocked(UINT64 hash, const std::string &model, bool boundDxilPatch, Visit visit)
{
	if (!hash || model.empty())
		return;
	for (const auto &[name, group] : gShaderRegexes)
		if (DX12ShaderRegexMatchedLocked(group, hash, model, boundDxilPatch))
			visit(group);
}

void AppendShaderRegexForShaderLocked(
	uint64_t hash,
	const std::string &shaderModel,
	std::vector<Bunny::ShaderOverrideConfig> *regexConfigs,
	std::unordered_set<std::wstring> *seen, bool boundDxilPatch)
{
	if (!regexConfigs || !seen)
		return;
	VisitMatchedShaderRegexesLocked(hash, shaderModel, boundDxilPatch, [&](const auto &group) {
		if (seen->insert(group.section).second)
			regexConfigs->push_back(MakeShaderOverrideFromRegex(group, hash));
	});
}


void BuildShaderOverrideConfigPointers(
	DX12ShaderOverridePsoMatchCache *cache,
	bool dispatch,
	std::vector<const Bunny::ShaderOverrideConfig*> *configs)
{
	if (!cache || !configs)
		return;
	configs->clear();
	const std::vector<const Bunny::ShaderOverrideConfig*> &direct =
		dispatch ? cache->dispatchConfigs : cache->drawConfigs;
	configs->insert(configs->end(), direct.begin(), direct.end());
	std::vector<Bunny::ShaderOverrideConfig> &regex =
		dispatch ? cache->regexDispatchConfigs : cache->regexDrawConfigs;
	for (Bunny::ShaderOverrideConfig &config : regex)
		configs->push_back(&config);
	if (!dispatch && cache->dynamicDrawRoot && !configs->empty())
		configs->front() = cache->dynamicDrawRoot.get();
}


void CopyShaderOverrideConfigs(
	const std::vector<const Bunny::ShaderOverrideConfig*> &configs,
	std::vector<Bunny::ShaderOverrideConfig> *snapshot)
{
	if (!snapshot)
		return;
	snapshot->clear();
	snapshot->reserve(configs.size());
	for (const Bunny::ShaderOverrideConfig *config : configs) {
		if (config)
			snapshot->push_back(*config);
	}
}


void MergeTextureOverrideDrawMatchUsage(
	const Bunny::TextureOverrideConfig &config,
	DX12DrawMatchUsage *usage)
{
	if (!usage)
		return;
	usage->useVertexCount = usage->useVertexCount || config.hasMatchVertexCount;
	usage->useIndexCount = usage->useIndexCount || config.hasMatchIndexCount;
	usage->useInstanceCount = usage->useInstanceCount || config.hasMatchInstanceCount;
	usage->useFirstVertex = usage->useFirstVertex || config.hasMatchFirstVertex;
	usage->useFirstIndex = usage->useFirstIndex || config.hasMatchFirstIndex;
	usage->useFirstInstance = usage->useFirstInstance || config.hasMatchFirstInstance;
}


void AppendUniqueDrawMatchUsageTargetLocked(
	const Bunny::CommandListTarget &target,
	std::vector<Bunny::CommandListTarget> *targets)
{
	if (!targets)
		return;
	for (const Bunny::CommandListTarget &existing : *targets) {
		if (existing.kind == target.kind &&
			existing.stage == target.stage &&
			existing.slot == target.slot) {
			return;
		}
	}
	targets->push_back(target);
}


bool DrawMatchUsageCommandListRuntimeEffectLocked(const std::wstring &name)
{
	std::unordered_map<std::wstring, bool>::const_iterator found =
		gCommandListPreRuntimeEffect.find(name);
	return found == gCommandListPreRuntimeEffect.end() || found->second;
}


void CollectCheckTextureOverrideTargetsFromActionsLocked(
	const std::vector<Bunny::CommandListAction> &actions,
	UINT depth,
	std::unordered_set<std::wstring> *commandListStack,
	std::vector<Bunny::CommandListTarget> *targets)
{
	if (depth > Bunny::MaxCommandListDepth)
		return;
	for (const Bunny::CommandListAction &action : actions) {
		switch (action.kind) {
		case Bunny::CommandListActionKind::CheckTextureOverride:
			AppendUniqueDrawMatchUsageTargetLocked(action.target, targets);
			break;
		case Bunny::CommandListActionKind::Run: {
			if (action.commandList.empty() ||
				!DrawMatchUsageCommandListRuntimeEffectLocked(action.commandList)) {
				break;
			}
			if (commandListStack &&
				commandListStack->find(action.commandList) !=
					commandListStack->end()) {
				break;
			}
			if (commandListStack)
				commandListStack->insert(action.commandList);
			Bunny::CommandListMap::const_iterator found =
				gCommandLists.find(action.commandList);
			if (found != gCommandLists.end()) {
				CollectCheckTextureOverrideTargetsFromActionsLocked(
					found->second.actions,
					depth + 1,
					commandListStack,
					targets);
			}
			if (commandListStack)
				commandListStack->erase(action.commandList);
			break;
		}
		default:
			break;
		}
	}
}


void CollectCheckTextureOverrideTargetsFromShaderOverrideLocked(
	const Bunny::ShaderOverrideConfig &config,
	std::vector<Bunny::CommandListTarget> *targets)
{
	std::unordered_set<std::wstring> commandListStack;
	CollectCheckTextureOverrideTargetsFromActionsLocked(
		config.actions,
		0,
		&commandListStack,
		targets);
	for (const std::wstring &name : config.commandLists.pre) {
		if (!name.empty()) {
			commandListStack.insert(name);
			Bunny::CommandListMap::const_iterator found = gCommandLists.find(name);
			if (DrawMatchUsageCommandListRuntimeEffectLocked(name) &&
				found != gCommandLists.end()) {
				CollectCheckTextureOverrideTargetsFromActionsLocked(
					found->second.actions,
					1,
					&commandListStack,
					targets);
			}
			commandListStack.erase(name);
		}
	}
	for (const std::wstring &name : config.commandLists.main) {
		if (!name.empty()) {
			commandListStack.insert(name);
			Bunny::CommandListMap::const_iterator found = gCommandLists.find(name);
			if (DrawMatchUsageCommandListRuntimeEffectLocked(name) &&
				found != gCommandLists.end()) {
				CollectCheckTextureOverrideTargetsFromActionsLocked(
					found->second.actions,
					1,
					&commandListStack,
					targets);
			}
			commandListStack.erase(name);
		}
	}
}



void MergeDescriptorTextureOverrideDrawMatchUsageLocked(
	DX12DrawMatchUsage *usage)
{
	if (!usage)
		return;
	const DX12CommandExecutionRuntimeSnapshot *snapshot =
		LoadCommandExecutionRuntimeSnapshot();
	if (snapshot) {
		for (const auto &rules : snapshot->textureOverridesByUsage)
			for (const auto &triggered : rules)
				MergeTextureOverrideDrawMatchUsage(*triggered.config, usage);
		std::unordered_set<const Bunny::TextureOverrideConfig*> seenConfigs;
		std::unordered_map<uint32_t, std::vector<DX12TriggeredTextureOverride>>::const_iterator bucket =
			snapshot->textureOverridesByHash.begin();
		for (; bucket != snapshot->textureOverridesByHash.end(); ++bucket) {
			if (!bucket->first)
				continue;
			const std::vector<DX12TriggeredTextureOverride> &triggers = bucket->second;
			for (const DX12TriggeredTextureOverride &triggered : triggers) {
				if (!triggered.config || !seenConfigs.insert(triggered.config).second)
					continue;
				MergeTextureOverrideDrawMatchUsage(*triggered.config, usage);
			}
		}
		return;
	}
	Bunny::TextureOverrideMap::const_iterator bucket = gTextureOverrides.begin();
	for (; bucket != gTextureOverrides.end(); ++bucket) {
		for (const auto &config : bucket->second) {
			if (bucket->first || config.dimensions)
				MergeTextureOverrideDrawMatchUsage(config, usage);
		}
	}
}


void MergeIaTextureOverrideDrawMatchUsageLocked(
	bool indexBuffer,
	uint32_t vertexSlot,
	DX12DrawMatchUsage *usage)
{
	if (!usage)
		return;
	for (size_t index = 0; index < gIaTextureOverrides.size(); ++index) {
		const Bunny::TextureOverrideConfig *config = gIaTextureOverrides[index].config;
		if (!config)
			continue;
		if (!TextureOverrideMatchesIaBinding(*config, indexBuffer, vertexSlot))
			continue;
		MergeTextureOverrideDrawMatchUsage(*config, usage);
	}
}


DX12DrawMatchUsage BuildTextureOverrideDrawMatchUsageLocked(
	const std::vector<Bunny::CommandListTarget> &targets)
{
	DX12DrawMatchUsage usage;
	for (const Bunny::CommandListTarget &target : targets) {
		switch (target.kind) {
		case Bunny::CommandListTargetKind::IndexBuffer:
			MergeIaTextureOverrideDrawMatchUsageLocked(true, 0, &usage);
			break;
		case Bunny::CommandListTargetKind::VertexBuffer:
			MergeIaTextureOverrideDrawMatchUsageLocked(false, target.slot, &usage);
			break;
		case Bunny::CommandListTargetKind::ConstantBuffer:
		case Bunny::CommandListTargetKind::ShaderResource:
		case Bunny::CommandListTargetKind::UnorderedAccessView:
			MergeDescriptorTextureOverrideDrawMatchUsageLocked(&usage);
			break;
		default:
			break;
		}
	}
	return usage;
}


DX12DrawMatchUsage BuildDrawMatchUsageLocked(
	const std::vector<const Bunny::ShaderOverrideConfig*> &configs)
{
	std::vector<Bunny::CommandListTarget> targets;
	for (const Bunny::ShaderOverrideConfig *config : configs) {
		if (config)
			CollectCheckTextureOverrideTargetsFromShaderOverrideLocked(*config, &targets);
	}
	return BuildTextureOverrideDrawMatchUsageLocked(targets);
}


DX12DrawMatchUsage BuildDrawMatchUsageLocked(
	const std::vector<Bunny::ShaderOverrideConfig> &configs)
{
	std::vector<Bunny::CommandListTarget> targets;
	for (const Bunny::ShaderOverrideConfig &config : configs) {
		CollectCheckTextureOverrideTargetsFromShaderOverrideLocked(config, &targets);
	}
	return BuildTextureOverrideDrawMatchUsageLocked(targets);
}


bool TryLoadCompiledPsoPlan(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> *configSnapshot,
	std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> *compiledPlanSnapshot,
	bool *alwaysMiss)
{
	if (!configSnapshot || !compiledPlanSnapshot || !alwaysMiss)
		return false;
	*alwaysMiss = false;
	configSnapshot->reset();
	compiledPlanSnapshot->reset();
	if (!pipelineState)
		return false;
	if (gCompiledPsoPlanTlsCache.valid &&
		gCompiledPsoPlanTlsCache.pipelineState == pipelineState &&
		gCompiledPsoPlanTlsCache.reloadGeneration == reloadGeneration &&
		gCompiledPsoPlanTlsCache.retirementVersion == DX12PipelineRetirementVersion()) {
		*alwaysMiss = gCompiledPsoPlanTlsCache.alwaysMiss;
		if (!*alwaysMiss) {
			*configSnapshot = gCompiledPsoPlanTlsCache.configSnapshot;
			*compiledPlanSnapshot = gCompiledPsoPlanTlsCache.compiledPlanSnapshot;
		}
		return true;
	}

	AcquireSRWLockShared(&gPsoOverridePlansLock);
	auto it = gPsoOverridePlans.find(pipelineState);
	if (it == gPsoOverridePlans.end() || it->second.generation != reloadGeneration) {
		ReleaseSRWLockShared(&gPsoOverridePlansLock);
		return false;
	}
	const bool cachedAlwaysMiss = it->second.alwaysMiss;
	const std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> cachedConfigSnapshot =
		it->second.configSnapshot;
	const std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> cachedCompiledPlanSnapshot =
		it->second.compiledPlanSnapshot;
	ReleaseSRWLockShared(&gPsoOverridePlansLock);
	gCompiledPsoPlanTlsCache.Store(
		pipelineState,
		reloadGeneration,
		cachedAlwaysMiss,
		cachedConfigSnapshot,
		cachedCompiledPlanSnapshot);
	*alwaysMiss = cachedAlwaysMiss;
	if (!*alwaysMiss) {
		*configSnapshot = cachedConfigSnapshot;
		*compiledPlanSnapshot = cachedCompiledPlanSnapshot;
	}
	return true;
}


bool TryLoadCompiledPsoDrawDecisionMetadata(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	DX12IaHashTargetPlan *drawTargetPlan,
	DX12IaHashTargetPlan *drawDirectTargetPlan,
	DX12DrawMatchUsage *drawMatchUsage,
	DX12DrawMatchUsage *drawDirectDrawMatchUsage,
	bool *drawDirectTextureChecksOnly,
	std::shared_ptr<const DX12IndirectDrawPlan> &indirectDraw)
{
	if (!pipelineState ||
		!drawTargetPlan ||
		!drawDirectTargetPlan ||
		!drawMatchUsage ||
		!drawDirectDrawMatchUsage ||
		!drawDirectTextureChecksOnly) {
		return false;
	}

	AcquireSRWLockShared(&gPsoOverridePlansLock);
	auto it = gPsoOverridePlans.find(pipelineState);
	if (it == gPsoOverridePlans.end() ||
		it->second.generation != reloadGeneration ||
		!it->second.drawDecisionMetadataValid) {
		ReleaseSRWLockShared(&gPsoOverridePlansLock);
		return false;
	}
	*drawTargetPlan = it->second.drawTargetPlan;
	*drawDirectTargetPlan = it->second.drawDirectTargetPlan;
	*drawMatchUsage = it->second.drawMatchUsage;
	*drawDirectDrawMatchUsage = it->second.drawDirectDrawMatchUsage;
	*drawDirectTextureChecksOnly = it->second.drawDirectTextureChecksOnly;
	indirectDraw = it->second.indirectDraw;
	ReleaseSRWLockShared(&gPsoOverridePlansLock);
	return true;
}


std::shared_ptr<const DX12ModIaReplacement> DX12ModFindStaticReplacementSnapshotForPso(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration)
{
	if (!pipelineState)
		return nullptr;
	AcquireSRWLockShared(&gPsoOverridePlansLock);
	auto it = gPsoOverridePlans.find(pipelineState);
	if (it == gPsoOverridePlans.end() ||
	    it->second.generation != reloadGeneration ||
	    !it->second.staticReplacementReady ||
	    !it->second.staticReplacementSnapshot) {
		ReleaseSRWLockShared(&gPsoOverridePlansLock);
		return nullptr;
	}
	std::shared_ptr<const DX12ModIaReplacement> snapshot =
		it->second.staticReplacementSnapshot;
	ReleaseSRWLockShared(&gPsoOverridePlansLock);
	return snapshot;
}


static void CompileShaderPlanSnapshots(DX12CompiledPsoOverridePlan &plan,
	std::vector<Bunny::ShaderOverrideConfig> configSnapshot)
{
	plan.configSnapshot = std::make_shared<const std::vector<Bunny::ShaderOverrideConfig>>(std::move(configSnapshot));
	if (!plan.configSnapshot->empty() && plan.configSnapshot->front().dynamicDrawMatch)
		return;
	plan.compiledPlanSnapshot =
		BuildCompiledShaderOverridePlanSnapshot(*plan.configSnapshot);
	if (plan.compiledPlanSnapshot && !plan.compiledPlanSnapshot->empty()) {
		plan.staticReplacementSnapshot =
			BuildStaticReplacementSnapshotFromCompiledPlans(
				*plan.compiledPlanSnapshot);
		plan.staticReplacementReady = plan.staticReplacementSnapshot != nullptr;
	}
}

void StoreCompiledPsoPlan(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	const std::vector<Bunny::ShaderOverrideConfig> &configSnapshot,
	const DX12IaHashTargetPlan *drawTargetPlan,
	const DX12IaHashTargetPlan *drawDirectTargetPlan,
	const DX12DrawMatchUsage *drawMatchUsage,
	const DX12DrawMatchUsage *drawDirectDrawMatchUsage,
	const bool *drawDirectTextureChecksOnly)
{
	// Never store empty plans: PSOs created before mod loads would cache "alwaysMiss"
	// and never recover when the mod later loads matching configs.
	if (!pipelineState || configSnapshot.empty())
		return;

	AcquireSRWLockExclusive(&gPsoOverridePlansLock);
	DX12CompiledPsoOverridePlan plan;
	plan.valid = true;
	plan.alwaysMiss = false;
	plan.generation = reloadGeneration;
	if (drawTargetPlan && drawDirectTargetPlan && drawMatchUsage &&
		drawDirectDrawMatchUsage && drawDirectTextureChecksOnly) {
		plan.drawTargetPlan = *drawTargetPlan;
		plan.drawDirectTargetPlan = *drawDirectTargetPlan;
		plan.drawMatchUsage = *drawMatchUsage;
		plan.drawDirectDrawMatchUsage = *drawDirectDrawMatchUsage;
		plan.drawDirectTextureChecksOnly = *drawDirectTextureChecksOnly;
		// Both eager compilation and fallback publication hold gModLock.
		// Preserve the links from the same PSO match and configuration generation.
		const auto match = gShaderOverridePsoMatchCache.find(pipelineState);
		if (match != gShaderOverridePsoMatchCache.end() && match->second.generation == reloadGeneration)
			plan.indirectDraw = match->second.indirectDraw;
		plan.drawDecisionMetadataValid = true;
	}
	CompileShaderPlanSnapshots(plan, configSnapshot);
	gPsoOverridePlans[pipelineState] = plan;
	ReleaseSRWLockExclusive(&gPsoOverridePlansLock);
}


void StoreStaticReplacementForPso(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	const DX12ModIaReplacement &replacement)
{
	if (!pipelineState)
		return;
	AcquireSRWLockExclusive(&gPsoOverridePlansLock);
	auto it = gPsoOverridePlans.find(pipelineState);
	if (it != gPsoOverridePlans.end() &&
	    it->second.generation == reloadGeneration) {
		it->second.staticReplacementSnapshot =
			std::make_shared<const DX12ModIaReplacement>(replacement);
		it->second.staticReplacementReady = true;
	}
	ReleaseSRWLockExclusive(&gPsoOverridePlansLock);
}


void ClearCompiledPsoPlans()
{
	AcquireSRWLockExclusive(&gPsoOverridePlansLock);
	gPsoOverridePlans.clear();
	ReleaseSRWLockExclusive(&gPsoOverridePlansLock);
}


bool ReplacementHasAnyEffect(const DX12ModIaReplacement &replacement)
{
	return replacement.skip || replacement.useOriginalPipeline || !replacement.gameShaders.empty() || replacement.originalDraw.callerPipeline ||
		replacement.originalDraw.orderedSrvPatches || replacement.originalDraw.unbindRenderTargets ||
		replacement.originalDraw.scissorEnable.has_value() ||
		!replacement.draws.empty() ||
		!replacement.dispatches.empty() ||
		!replacement.drawSrvPatches.empty() ||
		!replacement.customElementRecords.empty() ||
		replacement.HasPostDrawCommands() ||
		!replacement.queuedPostTextureOverrides.empty();
}


bool ReplacementIsStaticTemplateCandidate(
	const DX12CommandListExecutor &executor,
	const std::vector<DX12PendingResourceViewRequest> &pendingResourceViews,
	const DX12ModIaReplacement &replacement)
{
	if (executor.observedDescriptorTarget ||
	    executor.observedDynamicCommandState ||
	    !executor.mCheckedTextureOverrideSlots.empty() ||
	    replacement.useOriginalPipeline ||
	    replacement.hasPerDrawIaOverride ||
	    !replacement.uavIaBarriers.empty() ||
	    !pendingResourceViews.empty() ||
	    !replacement.drawSrvPatches.empty() ||
	    !replacement.customElementRecords.empty() ||
	    replacement.HasPostDrawCommands() ||
	    !replacement.queuedPostTextureOverrides.empty()) {
		return false;
	}
	for (const DX12ModIaReplacement::DrawCall &draw : replacement.draws) {
		if (draw.fromCaller || draw.deferToRenderPassEnd || draw.clearRenderTarget || draw.inlineCustomDraw)
			return false;
	}
	return true;
}


bool CompiledCommandListPlanIsStaticTemplateCandidate(
	const DX12CompiledCommandListPlan &plan)
{
	if (plan.unsupported || plan.NeedsResidentIaState())
		return false;
	if (!plan.ops.empty()) {
		for (const DX12CompiledCommandListPlan::Op &op : plan.ops) {
			switch (op.kind) {
			case DX12CompiledCommandListPlan::Op::Kind::HandlingSkip:
			case DX12CompiledCommandListPlan::Op::Kind::Draw:
			case DX12CompiledCommandListPlan::Op::Kind::Dispatch:
				if (op.kind == DX12CompiledCommandListPlan::Op::Kind::Draw &&
				    plan.draws[op.actionIndex].fromCaller) {
					return false;
				}
				break;
			default:
				return false;
			}
		}
	}
	for (const DX12ModIaReplacement::DrawCall &draw : plan.draws) {
		if (draw.fromCaller)
			return false;
	}
	return true;
}


bool CompiledShaderOverridePlanIsStaticTemplateCandidate(
	const DX12CompiledShaderOverridePlan &plan)
{
	if (plan.unsupported || plan.depthFilter != Bunny::ShaderDepthFilter::None)
		return false;
	if (plan.hasPostCommandListPlan || !plan.postCommandLists.empty())
		return false;
	return CompiledCommandListPlanIsStaticTemplateCandidate(plan.mainPlan);
}


inline void DX12ShaderOverrideIaTargetPlanUtils::CollectCommandListLocked(
	const std::wstring &name,
	UINT depth,
	std::unordered_set<std::wstring> *commandListStack,
	DX12IaHashTargetPlan *targetPlan,
	bool *textureOverrideTargetsCollected,
	bool collectTextureOverrideTargets,
	bool *hasDirectNonTextureEffect)
{
	if (!targetPlan || name.empty() || depth > Bunny::MaxCommandListDepth)
		return;
	if (!CommandListRuntimeEffectLocked(name))
		return;
	if (commandListStack) {
		if (commandListStack->find(name) != commandListStack->end())
			return;
		commandListStack->insert(name);
	}

	Bunny::CommandListMap::const_iterator found = gCommandLists.find(name);
	if (found != gCommandLists.end()) {
		CollectActionsLocked(
			found->second.actions, depth + 1, commandListStack, targetPlan,
			textureOverrideTargetsCollected, collectTextureOverrideTargets,
			hasDirectNonTextureEffect);
	}
	if (!gCommandListProxyGraph.Empty()) {
		const auto lower = Bunny::IniDocumentText::ToLower(name);
		if (hasDirectNonTextureEffect && gCommandListProxyGraph.destinations.contains(lower))
			*hasDirectNonTextureEffect = true;
		if (const auto sources = gCommandListProxyGraph.sourcesByDestination.find(lower);
			sources != gCommandListProxyGraph.sourcesByDestination.end()) {
			for (const auto &source : sources->second) {
				CollectCommandListLocked(
					source, depth + 1, commandListStack, targetPlan,
					textureOverrideTargetsCollected, collectTextureOverrideTargets,
					hasDirectNonTextureEffect);
			}
		}
	}

	if (commandListStack)
		commandListStack->erase(name);
}


bool ShaderOverrideNegativeCacheEnabled(
	bool allowDescriptorIndependentNegativeCache)
{
	return allowDescriptorIndependentNegativeCache &&
		DX12ModHasActiveShaderOverrides();
}


DX12ShaderOverrideNegativeCacheKey MakeShaderOverrideNegativeCacheKey(
	ID3D12PipelineState *pipelineState,
	const DX12IaHashState &iaState,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	const DX12DrawMatchUsage &usage)
{
	DX12ShaderOverrideNegativeCacheKey key = {};
	key.reloadGeneration = static_cast<UINT64>(InterlockedCompareExchange64(
		reinterpret_cast<volatile LONG64*>(&gShaderOverrideNegativeCacheGeneration), 0, 0));
	key.preSkinGeneration = CurrentPreSkinActiveGeneration();
	key.pipelineState = pipelineState;
	key.vertexCount = usage.useVertexCount ? vertexCount : 0;
	key.indexCount = usage.useIndexCount ? indexCount : 0;
	key.instanceCount = usage.useInstanceCount ? instanceCount : 0;
	key.firstVertex = usage.useFirstVertex ? firstVertex : 0;
	key.firstIndex = usage.useFirstIndex ? firstIndex : 0;
	key.firstInstance = usage.useFirstInstance ? firstInstance : 0;
	key.hasIndexBuffer = iaState.hasIndexBuffer;
	key.indexHash = iaState.hasIndexBuffer ? iaState.indexHash : 0;
	if (iaState.hasIndexBuffer) {
		key.indexBufferSize = iaState.indexView.SizeInBytes;
		key.indexBufferFormat = static_cast<uint32_t>(iaState.indexView.Format);
	}
	for (const DX12IaBufferHash &buffer : iaState.vertexBuffers) {
		if (buffer.slot < key.vertexHashes.size()) {
			key.vertexHashes[buffer.slot] = buffer.hash;
			key.vertexPresent[buffer.slot] = 1;
			key.vertexBufferSizes[buffer.slot] = buffer.vertexView.SizeInBytes;
			key.vertexBufferStrides[buffer.slot] = buffer.vertexView.StrideInBytes;
		}
	}
	return key;
}


UINT64 HashShaderOverrideNegativeCacheKey(
	const DX12ShaderOverrideNegativeCacheKey &key)
{
	UINT64 hash = 0x28cb7a8d31e7b4c5ull;
	hash = HashCombine64(hash, key.reloadGeneration);
	hash = HashCombine64(hash, key.preSkinGeneration);
	hash = HashCombine64(hash, reinterpret_cast<uintptr_t>(key.pipelineState));
	hash = HashCombine64(hash, key.vertexCount | (UINT64{key.explicitStages} << 32));
	hash = HashCombine64(hash, key.indexCount);
	hash = HashCombine64(hash, key.instanceCount);
	hash = HashCombine64(hash, key.firstVertex);
	hash = HashCombine64(hash, key.firstIndex);
	hash = HashCombine64(hash, key.firstInstance);
	hash = HashCombine64(hash, key.hasIndexBuffer ? 1 : 0);
	hash = HashCombine64(hash, key.indexHash);
	hash = HashCombine64(hash, key.indexBufferSize);
	hash = HashCombine64(hash, key.indexBufferFormat);
	for (size_t index = 0; index < key.vertexHashes.size(); ++index) {
		hash = HashCombine64(hash, key.vertexHashes[index]);
		hash = HashCombine64(hash, key.vertexPresent[index]);
		hash = HashCombine64(hash, key.vertexBufferSizes[index]);
		hash = HashCombine64(hash, key.vertexBufferStrides[index]);
	}
	return hash ? hash : 1;
}


struct ShaderOverrideNegativeTlsCache {
	UINT64 generation = 0;
	std::unordered_map<UINT64, DX12ShaderOverrideNegativeCacheKey> entries;
};

static thread_local ShaderOverrideNegativeTlsCache gTlsShaderOverrideNegativeCache;

bool TryFindShaderOverrideNegativeCache(
	const DX12ShaderOverrideNegativeCacheKey &key)
{
	auto &cache = gTlsShaderOverrideNegativeCache;
	if (cache.generation != key.reloadGeneration) {
		cache.entries.clear();
		cache.generation = key.reloadGeneration;
	}
	const UINT64 hash = HashShaderOverrideNegativeCacheKey(key);
	auto it = cache.entries.find(hash);
	return it != cache.entries.end() && it->second == key;
}


void StoreShaderOverrideNegativeCache(
	const DX12ShaderOverrideNegativeCacheKey &key)
{
	auto &cache = gTlsShaderOverrideNegativeCache;
	if (cache.generation != key.reloadGeneration) {
		cache.entries.clear();
		cache.generation = key.reloadGeneration;
	}
	const UINT64 hash = HashShaderOverrideNegativeCacheKey(key);
	auto existing = cache.entries.find(hash);
	if (existing == cache.entries.end() &&
	    cache.entries.size() >= MaxShaderOverrideNegativeCacheEntries) {
		cache.entries.clear();
	}
	cache.entries[hash] = key;
}


void ClearShaderOverrideNegativeCache()
{
	InterlockedIncrement64(
		reinterpret_cast<volatile LONG64*>(&gShaderOverrideNegativeCacheGeneration));
}


bool TryFindCachedShaderOverridesForPsoLocked(
	ID3D12PipelineState *pipelineState, bool dispatch,
	std::vector<const Bunny::ShaderOverrideConfig*> *configs)
{
	if (!configs)
		return true;
	configs->clear();
	if (!pipelineState)
		return true;

	auto cached = gShaderOverridePsoMatchCache.find(pipelineState);
	if (cached != gShaderOverridePsoMatchCache.end() &&
	    cached->second.generation == gReloadGeneration) {
		BuildShaderOverrideConfigPointers(&cached->second, dispatch, configs);
		return true;
	}
	return false;
}


// Public draw-path PSO plan lookup used before IA hash work.
// This avoids building IA hashes for PSOs with no matching shader overrides.
bool TryFindCachedShaderOverrideIaTargetPlanForPsoLocked(
	ID3D12PipelineState *pipelineState,
	DX12IaHashTargetPlan *targetPlan)
{
	if (!targetPlan || !pipelineState)
		return false;
	std::unordered_map<ID3D12PipelineState*, DX12ShaderOverridePsoMatchCache>::iterator cached =
		gShaderOverridePsoMatchCache.find(pipelineState);
	if (cached == gShaderOverridePsoMatchCache.end() ||
	    cached->second.generation != gReloadGeneration)
		return false;
	*targetPlan = cached->second.drawTargetPlan;
	return true;
}


bool TryFindCachedShaderOverrideDirectIaTargetPlanForPsoLocked(
	ID3D12PipelineState *pipelineState,
	DX12IaHashTargetPlan *targetPlan)
{
	if (!targetPlan || !pipelineState)
		return false;
	std::unordered_map<ID3D12PipelineState*, DX12ShaderOverridePsoMatchCache>::iterator cached =
		gShaderOverridePsoMatchCache.find(pipelineState);
	if (cached == gShaderOverridePsoMatchCache.end() ||
	    cached->second.generation != gReloadGeneration)
		return false;
	*targetPlan = cached->second.drawDirectTargetPlan;
	return true;
}


bool TryFindCachedShaderOverrideDirectTextureChecksOnlyForPsoLocked(
	ID3D12PipelineState *pipelineState,
	bool *directTextureChecksOnly)
{
	if (!directTextureChecksOnly || !pipelineState)
		return false;
	std::unordered_map<ID3D12PipelineState*, DX12ShaderOverridePsoMatchCache>::iterator cached =
		gShaderOverridePsoMatchCache.find(pipelineState);
	if (cached == gShaderOverridePsoMatchCache.end() ||
	    cached->second.generation != gReloadGeneration)
		return false;
	*directTextureChecksOnly = cached->second.drawDirectTextureChecksOnly;
	return true;
}


bool TryFindCachedShaderOverrideDrawMatchUsageForPsoLocked(
	ID3D12PipelineState *pipelineState,
	DX12DrawMatchUsage *drawMatchUsage,
	std::shared_ptr<const DX12IndirectDrawPlan> &indirectDraw)
{
	if (!drawMatchUsage || !pipelineState)
		return false;
	std::unordered_map<ID3D12PipelineState*, DX12ShaderOverridePsoMatchCache>::iterator cached =
		gShaderOverridePsoMatchCache.find(pipelineState);
	if (cached == gShaderOverridePsoMatchCache.end() ||
		cached->second.generation != gReloadGeneration)
		return false;
	*drawMatchUsage = cached->second.drawMatchUsage;
	indirectDraw = cached->second.indirectDraw;
	return true;
}


static void CollectDynamicPostLocals(Bunny::DynamicShaderDrawMatch &match)
{
	using Kind = Bunny::CommandListActionKind;
	std::vector<const Bunny::PhasedCommandList *> queue;
	std::unordered_set<std::wstring> queuedNames;
	const auto enqueue = [&](const std::wstring &name) {
		std::vector<std::wstring> pending{ Bunny::IniDocumentText::ToLower(name) };
		while (!pending.empty()) {
			auto current = std::move(pending.back());
			pending.pop_back();
			if (!queuedNames.insert(current).second)
				continue;
			if (const auto it = match.program->lists.find(current);
				it != match.program->lists.end() && !it->second.post.empty())
				queue.push_back(&it->second);
			if (const auto sources = match.program->proxySources.find(current);
				sources != match.program->proxySources.end()) {
				for (const auto &source : sources->second)
					pending.push_back(Bunny::IniDocumentText::ToLower(source));
			}
		}
	};
	for (const auto &root : match.roots)
		enqueue(root.section);
	std::unordered_set<const Bunny::PhasedCommandList *> visited;
	while (!queue.empty()) {
		const auto *body = queue.back();
		queue.pop_back();
		if (!visited.insert(body).second)
			continue;
		if (std::ranges::find(body->pre, Kind::LocalVariableAssignment, &Bunny::CommandListAction::kind) != body->pre.end())
			match.postLocals.push_back({body});
		// Explicit runs and CustomShaders complete both phases in one executor.
		for (const auto &action : body->post)
			if (action.kind == Kind::Run && action.key == L"run" && !Bunny::IsCpuCustomShader(action.commandList))
				enqueue(action.commandList);
	}
}

static void BuildGraphicsOverrideMatchLocked(const DX12PsoShaderInfo &info, unsigned explicitStages,
	DX12ShaderOverridePsoMatchCache &matchCache)
{
	std::unordered_set<std::wstring> seen;
	std::unordered_map<const Bunny::ShaderRegexConfig *, Bunny::ShaderDrawAborts> blocked;
	std::vector<std::pair<const Bunny::ShaderRegexConfig *, UINT64>> links;
	Bunny::DynamicShaderDrawMatch dynamic;
	dynamic.program = gDynamicShaderDrawProgram;
	dynamic.generation = gReloadGeneration;
	bool needsDynamic = false;
	std::unordered_map<const Bunny::ShaderRegexConfig *, unsigned> regexStages;
	const auto addDynamicRoot = [&](const std::wstring &section, unsigned stages) {
		const auto name = Bunny::IniDocumentText::ToLower(section);
		const auto body = dynamic.program->lists.find(name);
		if (body == dynamic.program->lists.end())
			return;
		needsDynamic |= dynamic.program->dynamicRoots.contains(name);
		dynamic.hasPost |= !body->second.post.empty();
		const auto prior = std::ranges::find(dynamic.roots, name, &Bunny::DynamicShaderDrawRoot::section);
		if (prior == dynamic.roots.end())
			dynamic.roots.push_back({name, stages});
		else
			prior->stages |= stages;
	};
	info.VisitGraphicsStages([&](migoto::GraphicsShaderStage stage, const char *, UINT64 hash, const std::string &model) {
		const unsigned stageBit = 1u << static_cast<unsigned>(stage);
		AppendShaderOverrideForHashLocked(hash, &matchCache.drawConfigs, &seen);
		const auto direct = gShaderOverrides.find(hash);
		if (dynamic.program && direct != gShaderOverrides.end())
			addDynamicRoot(direct->second.section, stageBit);
		if (explicitStages & stageBit)
			return;
		Bunny::ShaderDrawAborts stopped = direct == gShaderOverrides.end() ? Bunny::ShaderDrawAborts{} : direct->second.drawAborts;
		const bool boundPatch = (explicitStages & DX12BoundDxilRegexBit(static_cast<size_t>(stage))) != 0;
		VisitMatchedShaderRegexesLocked(hash, model, boundPatch, [&](const auto &group) {
			regexStages[&group] |= stageBit;
			// A group shared by two stages runs once per draw, in each phase
			// that at least one of those stages could reach.
			auto [it, inserted] = blocked.try_emplace(&group, stopped);
			if (inserted) {
				links.emplace_back(&group, hash);
			} else {
				it->second.pre &= stopped.pre;
				it->second.post &= stopped.post;
			}
			if (group.staticDraw) {
				stopped.pre |= group.staticDraw->aborts.pre;
				stopped.post |= group.staticDraw->aborts.post;
			}
		});
	});
	for (const auto &[group, hash] : links) {
		const unsigned matchedStages = regexStages.at(group);
		if (dynamic.program)
			addDynamicRoot(group->section, matchedStages);
		const auto stopped = blocked.at(group);
		if (stopped.pre && stopped.post)
			continue;
		auto &config = matchCache.regexDrawConfigs.emplace_back(MakeShaderOverrideFromRegex(*group, hash));
		config.explicitStageMask = static_cast<uint8_t>(matchedStages);
		if (group->staticDraw && (stopped.Any() || group->staticDraw->aborts.Any()))
			config.ApplyStaticDraw(*group->staticDraw, stopped);
	}
	if (needsDynamic) {
		if (dynamic.hasPost)
			CollectDynamicPostLocals(dynamic);
		const auto &first = !matchCache.drawConfigs.empty() ? *matchCache.drawConfigs.front() : matchCache.regexDrawConfigs.front();
		auto root = std::make_shared<Bunny::ShaderOverrideConfig>(first);
		root->dynamicDrawMatch = std::make_shared<const Bunny::DynamicShaderDrawMatch>(std::move(dynamic));
		matchCache.dynamicDrawRoot = std::move(root);
	}
	bool drawDirectHasNonTextureEffect = false;
	matchCache.drawDirectTargetPlan =
		DX12ShaderOverrideIaTargetPlanUtils::BuildDrawPlanLocked(
			matchCache,
			false,
			&drawDirectHasNonTextureEffect);
	std::vector<const Bunny::ShaderOverrideConfig*> drawUsageConfigs =
		matchCache.drawConfigs;
	for (Bunny::ShaderOverrideConfig &config : matchCache.regexDrawConfigs)
		drawUsageConfigs.push_back(&config);
	matchCache.drawMatchUsage = BuildDrawMatchUsageLocked(drawUsageConfigs);
	matchCache.indirectDraw = DX12CompileIndirectDrawPlanLocked(drawUsageConfigs, &info);
	matchCache.drawDirectTextureChecksOnly = !drawDirectHasNonTextureEffect && !matchCache.dynamicDrawRoot;
	// Keep the draw-decision miss path focused on the first-step CTO targets.
	// Nested TextureOverride CTOs are now executed by the compiled command-list op
	// stream on actual matches, so globally unioning every reachable TO target
	// here only inflates descriptor/IA requirements for negative draws.
	matchCache.drawTargetPlan = matchCache.drawDirectTargetPlan;
}

void FindShaderOverridesForPsoLocked(
	ID3D12PipelineState *pipelineState, bool dispatch,
	std::vector<const Bunny::ShaderOverrideConfig*> *configs,
	unsigned explicitStages)
{
	if (explicitStages == 0 && TryFindCachedShaderOverridesForPsoLocked(pipelineState, dispatch, configs))
		return;

	if (explicitStages != 0) {
		if (gExplicitStagePsoMatchCacheGeneration != gReloadGeneration) {
			gExplicitStagePsoMatchCache.clear();
			gExplicitStagePsoMatchCacheGeneration = gReloadGeneration;
		}
		auto cached = gExplicitStagePsoMatchCache.find({ pipelineState, explicitStages });
		if (cached != gExplicitStagePsoMatchCache.end() &&
			cached->second.generation == gReloadGeneration &&
			(!dispatch || !cached->second.dispatchConfigs.empty() || !cached->second.regexDispatchConfigs.empty())) {
			BuildShaderOverrideConfigPointers(&cached->second, dispatch, configs);
			return;
		}
	}

	DX12PsoShaderInfo info = {};
	if (!DX12GetPipelineStateShaderInfo(pipelineState, &info))
		return;

	DX12ShaderOverridePsoMatchCache matchCache;
	matchCache.generation = gReloadGeneration;
	if (dispatch) {
		if (info.hasCS) {
			std::unordered_set<std::wstring> seen, regexSeen;
			AppendShaderOverrideForHashLocked(info.cs, &matchCache.dispatchConfigs, &seen);
			if (!(explicitStages & (1u << DX12ShaderFixIndex::compute))) {
				const bool boundPatch = (explicitStages & DX12BoundDxilRegexBit(DX12ShaderFixIndex::compute)) != 0;
				AppendShaderRegexForShaderLocked(
					info.cs, info.csModel,
					&matchCache.regexDispatchConfigs, &regexSeen, boundPatch);
			}
		}
		if (explicitStages == 0) {
			DX12ShaderOverridePsoMatchCache &stored =
				gShaderOverridePsoMatchCache[pipelineState];
			stored = std::move(matchCache);
			BuildShaderOverrideConfigPointers(&stored, dispatch, configs);
		} else {
			DX12ShaderOverridePsoMatchCache &stored =
				gExplicitStagePsoMatchCache[{ pipelineState, explicitStages }];
			stored = std::move(matchCache);
			BuildShaderOverrideConfigPointers(&stored, dispatch, configs);
		}
		return;
	}

	BuildGraphicsOverrideMatchLocked(info, explicitStages, matchCache);
	if (explicitStages == 0) {
		gShaderOverridePsoMatchCache[pipelineState] = std::move(matchCache);
		BuildShaderOverrideConfigPointers(
			&gShaderOverridePsoMatchCache[pipelineState], dispatch, configs);
	} else {
		DX12ShaderOverridePsoMatchCache &stored =
			gExplicitStagePsoMatchCache[{ pipelineState, explicitStages }];
		stored = std::move(matchCache);
		BuildShaderOverrideConfigPointers(&stored, dispatch, configs);
	}
}


static std::shared_ptr<const DX12CompiledPsoOverridePlan> CompileBoundShaderPlan(
	ID3D12PipelineState *pipelineState, unsigned explicitStages)
{
	DX12ShaderOverridePsoMatchCache match;
	auto plan = std::make_shared<DX12CompiledPsoOverridePlan>();
	DX12AcquireShaderOverrideMatchLock(pipelineState);
	DX12PsoShaderInfo info;
	if (DX12GetPipelineStateShaderInfo(pipelineState, &info))
		BuildGraphicsOverrideMatchLocked(info, explicitStages, match);
	std::vector<const Bunny::ShaderOverrideConfig*> configs;
	BuildShaderOverrideConfigPointers(&match, false, &configs);
	std::vector<Bunny::ShaderOverrideConfig> snapshot;
	CopyShaderOverrideConfigs(configs, &snapshot);
	CompileShaderPlanSnapshots(*plan, std::move(snapshot));
	plan->drawTargetPlan = std::move(match.drawTargetPlan);
	plan->drawDirectTargetPlan = std::move(match.drawDirectTargetPlan);
	plan->drawMatchUsage = match.drawMatchUsage;
	plan->drawDirectDrawMatchUsage = match.drawMatchUsage;
	plan->indirectDraw = std::move(match.indirectDraw);
	plan->drawDirectTextureChecksOnly = match.drawDirectTextureChecksOnly;
	ReleaseSRWLockExclusive(&gModLock);
	return plan;
}

bool DX12ModCompileDrawDecision(
	ID3D12PipelineState *pipelineState,
	DX12CompiledDrawDecision *decision, unsigned explicitStages)
{
	if (!decision)
		return false;

	const bool activeShaderOverrides = DX12ModHasActiveShaderOverrides();
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	if (!pipelineState || !activeShaderOverrides ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawMatch)) {
		decision->SetNoopNeverMatches(
			pipelineState, reloadGeneration, activeShaderOverrides);
		return true;
	}

	std::vector<const Bunny::ShaderOverrideConfig*> configs;
	DX12IaHashTargetPlan targetPlan;
	DX12IaHashTargetPlan directTargetPlan;
	targetPlan.RequireAll();
	directTargetPlan.RequireAll();
	bool cached = false;
	bool compiledMetadataHit = false;
	bool targetPlanResolved = false;
	bool directTargetPlanResolved = false;
	bool directTextureChecksOnly = false;
	DX12DrawMatchUsage drawMatchUsage;
	DX12DrawMatchUsage directDrawMatchUsage;

	std::shared_ptr<const DX12CompiledPsoOverridePlan> boundPlan;
	std::shared_ptr<const DX12IndirectDrawPlan> indirectDraw;
	if (explicitStages && gHasShaderRegexes) {
		boundPlan = CompileBoundShaderPlan(pipelineState, explicitStages);
		targetPlan = boundPlan->drawTargetPlan;
		directTargetPlan = boundPlan->drawDirectTargetPlan;
		drawMatchUsage = boundPlan->drawMatchUsage;
		directDrawMatchUsage = boundPlan->drawDirectDrawMatchUsage;
		directTextureChecksOnly = boundPlan->drawDirectTextureChecksOnly;
		indirectDraw = boundPlan->indirectDraw;
		compiledMetadataHit = true;
	} else {
		compiledMetadataHit = TryLoadCompiledPsoDrawDecisionMetadata(pipelineState, reloadGeneration,
			&targetPlan, &directTargetPlan, &drawMatchUsage, &directDrawMatchUsage, &directTextureChecksOnly, indirectDraw);
	}
	if (compiledMetadataHit) {
		targetPlanResolved = true;
		directTargetPlanResolved = true;
		cached = true;
	}

	if (!compiledMetadataHit) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		cached = TryFindCachedShaderOverridesForPsoLocked(
			pipelineState, false, &configs);
		if (cached) {
			targetPlanResolved =
				TryFindCachedShaderOverrideIaTargetPlanForPsoLocked(
					pipelineState, &targetPlan);
			directTargetPlanResolved =
				TryFindCachedShaderOverrideDirectIaTargetPlanForPsoLocked(
					pipelineState, &directTargetPlan);
			TryFindCachedShaderOverrideDirectTextureChecksOnlyForPsoLocked(
				pipelineState, &directTextureChecksOnly);
			TryFindCachedShaderOverrideDrawMatchUsageForPsoLocked(
				pipelineState, &drawMatchUsage, indirectDraw);
		}
		ReleaseSRWLockShared(&gModLock);
	}

	if (!cached) {
		DX12AcquireShaderOverrideMatchLock(pipelineState);
		FindShaderOverridesForPsoLocked(pipelineState, false, &configs);
		cached = TryFindCachedShaderOverridesForPsoLocked(
			pipelineState, false, &configs);
		if (cached) {
			targetPlanResolved =
				TryFindCachedShaderOverrideIaTargetPlanForPsoLocked(
					pipelineState, &targetPlan);
			directTargetPlanResolved =
				TryFindCachedShaderOverrideDirectIaTargetPlanForPsoLocked(
					pipelineState, &directTargetPlan);
			TryFindCachedShaderOverrideDirectTextureChecksOnlyForPsoLocked(
				pipelineState, &directTextureChecksOnly);
			TryFindCachedShaderOverrideDrawMatchUsageForPsoLocked(
				pipelineState, &drawMatchUsage, indirectDraw);
		}
		ReleaseSRWLockExclusive(&gModLock);
	}

	const bool shaderOverrides = boundPlan ? !boundPlan->configSnapshot->empty() : (compiledMetadataHit || !configs.empty());
	if (!compiledMetadataHit) {
		if (!cached)
			drawMatchUsage = BuildDrawMatchUsageLocked(configs);
		directDrawMatchUsage = drawMatchUsage;
	}
	if (!targetPlanResolved) {
		// Only PSOs that actually matched override configs need the conservative
		// RequireAll plan.  Unmatched PSOs get an empty plan so the decision can
		// become NoopNeverMatches and fast-reject every draw on this PSO.
		if (shaderOverrides)
			targetPlan.RequireAll();
		else
			targetPlan.ResetKnown();
	}
	if (!directTargetPlanResolved) {
		if (shaderOverrides)
			directTargetPlan.RequireAll();
		else
			directTargetPlan.ResetKnown();
	}

	bool skipDraw = false;
	bool skipDispatch = false;
	DX12ModGetPipelineStateSkipFlags(
		pipelineState, nullptr, &skipDraw, &skipDispatch);
	const bool shaderOverrideSkip = skipDraw && DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawApply);
	decision->SetFromTargetPlan(
		pipelineState, reloadGeneration, activeShaderOverrides,
		shaderOverrides, shaderOverrideSkip, targetPlan, directTargetPlan,
		drawMatchUsage, directDrawMatchUsage,
		directTextureChecksOnly);
	decision->indirectDraw = std::move(indirectDraw);
	if (boundPlan) {
		decision->staticReplacementSnapshot = boundPlan->staticReplacementSnapshot;
		decision->boundShaderPlan = std::move(boundPlan);
	}
	// Plan step 3.1: when every descriptor-relevant hashed texture override is
	// an unconditional static replacement handled at descriptor write time,
	// this decision's descriptor targets are already satisfied by the patched
	// descriptors, so the draw path can skip SRV binding resolution entirely.
	decision->descriptorTargetsStatic =
		DX12StaticTextureReplacementAllDescriptorOverridesStatic();
	bool promoteToNoop = false;
	if (decision->kind == DX12CompiledDrawDecisionKind::NeedsIaHash && directTextureChecksOnly &&
		targetPlanResolved && directTargetPlanResolved &&
		TryAcquireSRWLockShared(&gModLock)) {
		const uint32_t nonIndependentVbMask = gNonIndependentVertexSlotMask;
		const auto onlyIndexHash = [nonIndependentVbMask](const DX12IaHashTargetPlan &plan) {
			return plan.hasTextureOverrideChecks && plan.requireIndexBuffer &&
				!plan.requireAllIaBuffers && !plan.hasDescriptorTargets &&
				(plan.requireVertexBufferMask & nonIndependentVbMask) == 0;
		};
		if (gReloadGeneration == reloadGeneration &&
			onlyIndexHash(targetPlan) && onlyIndexHash(directTargetPlan)) {
			if (gIndexedDrawCandidates && gIndexedDrawCandidates->empty() &&
				!shaderOverrideSkip && !decision->staticReplacementReady && !decision->indirectDraw) {
				promoteToNoop = true;
			} else {
				decision->indexedDrawCandidates = gIndexedDrawCandidates;
			}
		}
		ReleaseSRWLockShared(&gModLock);
	}
	if (promoteToNoop) {
		decision->SetNoopNeverMatches(
			pipelineState, reloadGeneration, activeShaderOverrides);
	}
	return true;
}


bool DX12ModHasAnyDirectIaTextureOverrideCandidate(
	const DX12IaHashState &iaState,
	const DX12IaHashTargetPlan &targetPlan,
	bool indexed,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance)
{
	if (!targetPlan.hasTextureOverrideChecks ||
	    targetPlan.hasDescriptorTargets ||
	    targetPlan.requireAllIaBuffers ||
	    !targetPlan.HasIaTargets() ||
	    DX12HotPathState::trackRegionHashes.load(std::memory_order_relaxed)) {
		return true;
	}
	if (const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
		snapshot && snapshot->hasBufferDimensionRules) {
		return true;
	}

	Bunny::CommandListTarget target;
	target.stage = Bunny::CommandListShaderStage::Unknown;
	if (targetPlan.RequiresIndexBuffer(indexed) &&
	    iaState.hasIndexBuffer) {
		target.kind = Bunny::CommandListTargetKind::IndexBuffer;
		target.slot = 0;
		// Query the real hash first: hash-triggered configs (the common case)
		// either match here or miss both times, so ordering the wildcard
		// (hash==0) probe after the real one saves one full lookup+snapshot
		// cycle per draw for every config that does match. OR semantics make
		// the order irrelevant for the result.
		if (FindIaTextureOverridesCached(
			    target,
			    iaState.indexHash,
			    vertexCount,
			    indexCount,
			    instanceCount,
			    firstVertex,
				    firstIndex,
				    firstInstance,
				    true,
				    0,
				    nullptr) ||
			FindIaTextureOverridesCached(
			    target,
			    0,
			    vertexCount,
			    indexCount,
			    instanceCount,
			    firstVertex,
				firstIndex,
				firstInstance,
				true,
				0,
				nullptr)) {
				return true;
			}
		}

	for (const DX12IaBufferHash &buffer : iaState.vertexBuffers) {
		if (!targetPlan.RequiresVertexBuffer(buffer.slot))
			continue;

		target.kind = Bunny::CommandListTargetKind::VertexBuffer;
		target.slot = buffer.slot;
		if (FindIaTextureOverridesCached(
			    target,
			    buffer.hash,
			    vertexCount,
			    indexCount,
			    instanceCount,
			    firstVertex,
				firstIndex,
				firstInstance,
				false,
				buffer.slot,
				nullptr) ||
			FindIaTextureOverridesCached(
			    target,
			    0,
			    vertexCount,
			    indexCount,
			    instanceCount,
			    firstVertex,
				    firstIndex,
				    firstInstance,
				    false,
				    buffer.slot,
				    nullptr)) {
				return true;
			}
	}
	return false;
}


bool DX12ModHasAnyDirectDescriptorTextureOverrideCandidate(
	ID3D12GraphicsCommandList *commandList,
	const DX12IaHashTargetPlan &targetPlan,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance)
{
	if (!commandList ||
	    !targetPlan.hasTextureOverrideChecks ||
	    !targetPlan.hasDescriptorTargets ||
	    targetPlan.descriptorTargets.empty()) {
		tlsDirectDescriptorPrefilterCache.Clear();
		return false;
	}

	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	const auto *snapshot = LoadTextureOverrideRuntimeSnapshot();
	const bool matchRootBuffers = snapshot && snapshot->hasBufferDimensionRules;
	const auto bindingsKey = runtimeState ? GetGraphicsSrvCacheKey(*runtimeState, matchRootBuffers) : DX12GraphicsSrvCacheKey{};
	const UINT64 targetPlanFingerprint = targetPlan.Fingerprint();
	if (tlsDirectDescriptorPrefilterCache.evaluated &&
		tlsDirectDescriptorPrefilterCache.MatchesInvocation(
			reloadGeneration,
			commandList,
			runtimeState,
			bindingsKey,
			targetPlanFingerprint,
			vertexCount,
			indexCount,
			instanceCount,
			firstVertex,
			firstIndex,
			firstInstance)) {
		return tlsDirectDescriptorPrefilterCache.hasCandidate;
	}
	tlsDirectDescriptorPrefilterCache.SetInvocation(
		reloadGeneration,
		commandList,
		runtimeState,
		bindingsKey,
		targetPlanFingerprint,
		vertexCount,
		indexCount,
		instanceCount,
		firstVertex,
		firstIndex,
		firstInstance);

	if (!snapshot ||
		!HasPotentialResolvedDescriptorPrefilterCandidates(
			*snapshot,
			vertexCount,
			indexCount)) {
		tlsDirectDescriptorPrefilterCache.evaluated = true;
		return false;
	}

	static thread_local std::vector<uint32_t> tlsAllowedSectionIds;
	const bool hasCountSpecificRules =
		(indexCount && !snapshot->textureOverridesByIndexCount.empty() &&
		 snapshot->textureOverridesByIndexCount.contains(indexCount)) ||
		(vertexCount && !snapshot->textureOverridesByVertexCount.empty() &&
		 snapshot->textureOverridesByVertexCount.contains(vertexCount));
	const std::vector<uint32_t> *allowedSectionIdsPtr = &snapshot->baseDescriptorPrefilterSectionIds;
	if (hasCountSpecificRules) {
		CollectResolvedDescriptorPrefilterSectionIds(
			*snapshot,
			vertexCount,
			indexCount,
			&tlsAllowedSectionIds);
		allowedSectionIdsPtr = &tlsAllowedSectionIds;
	}
	const auto &allowedSectionIds = *allowedSectionIdsPtr;
	if (allowedSectionIds.empty()) {
		tlsDirectDescriptorPrefilterCache.evaluated = true;
		return false;
	}

	ID3D12Device *cachedDevice = runtimeState ? runtimeState->device : nullptr;
	static thread_local std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> candidateMatchesByTarget;
	candidateMatchesByTarget.clear();
	static thread_local std::vector<DX12CurrentShaderResourceBinding> resolvedBindings[2][3];
	static thread_local std::vector<DX12ResolvedGraphicsSrvBinding> hashedBindings[2][3];
	for (int s = 0; s < 2; ++s) {
		for (int r = 0; r < 3; ++r) {
			resolvedBindings[s][r].clear();
			hashedBindings[s][r].clear();
		}
	}
	bool resolvedBindingsLoaded[2][3] = {};
	bool resolvedBindingsFound[2][3] = {};
	static thread_local std::vector<DX12TextureOverrideMatch> matches;
	matches.clear();
	bool hasCandidate = false;
	for (const DX12IaHashTargetPlan::DescriptorTarget &descriptorTarget :
	     targetPlan.descriptorTargets) {
		Bunny::CommandListTarget target;
		target.kind = static_cast<Bunny::CommandListTargetKind>(
			descriptorTarget.kind);
		target.stage = static_cast<Bunny::CommandListShaderStage>(
			descriptorTarget.stage);
		target.slot = descriptorTarget.slot;
		const bool compute = TargetStageIsCompute(target.stage);
		const D3D12_DESCRIPTOR_RANGE_TYPE rangeType =
			DescriptorRangeTypeForTarget(target.kind);
		int rangeIndex = -1;
		switch (rangeType) {
		case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:
			rangeIndex = 0;
			break;
		case D3D12_DESCRIPTOR_RANGE_TYPE_SRV:
			rangeIndex = 1;
			break;
		case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:
			rangeIndex = 2;
			break;
		default:
			continue;
		}
		const int stageIndex = compute ? 1 : 0;
		if (!resolvedBindingsLoaded[stageIndex][rangeIndex]) {
			resolvedBindingsLoaded[stageIndex][rangeIndex] = true;
			// SRV-range graphics targets: reuse the cached resolution when the
			// root bindings and bound heap contents are unchanged. The
			// cached result is PSO/draw-argument independent - the compiled
			// target plan is applied below, per draw.
			const bool srvGraphicsCacheable =
				!compute && rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			auto &srvCache = tlsPrefilterSrvResolutionCache;
			if (srvGraphicsCacheable && runtimeState && srvCache.valid && srvCache.commandList == commandList &&
				srvCache.reloadGeneration == reloadGeneration && srvCache.key == bindingsKey) {
				hashedBindings[stageIndex][rangeIndex] = srvCache.bindings;
				resolvedBindingsFound[stageIndex][rangeIndex] =
					!hashedBindings[stageIndex][rangeIndex].empty();
				if (resolvedBindingsFound[stageIndex][rangeIndex]) {
					AppendResolvedBindingsToDescriptorTextureOverrideCache(
						snapshot,
						hashedBindings[stageIndex][rangeIndex],
						target.kind,
						compute,
						allowedSectionIds,
						&candidateMatchesByTarget);
				}
			} else {
				resolvedBindingsFound[stageIndex][rangeIndex] =
					DX12BindingTracker::GetCurrentShaderResourceBindings(
						commandList,
						compute,
						rangeType,
						&resolvedBindings[stageIndex][rangeIndex]) &&
					!resolvedBindings[stageIndex][rangeIndex].empty();
				if (resolvedBindingsFound[stageIndex][rangeIndex]) {
					ResolveGraphicsSrvBindings(
						!snapshot->textureOverridesByHash.empty(), commandList,
						cachedDevice,
						resolvedBindings[stageIndex][rangeIndex],
						&hashedBindings[stageIndex][rangeIndex]);
					if (srvGraphicsCacheable && runtimeState && GetGraphicsSrvCacheKey(*runtimeState, matchRootBuffers) == bindingsKey) {
						srvCache.commandList = commandList;
						srvCache.reloadGeneration = reloadGeneration;
						srvCache.key = bindingsKey;
						srvCache.bindings = hashedBindings[stageIndex][rangeIndex];
						srvCache.valid = true;
					}
					AppendResolvedBindingsToDescriptorTextureOverrideCache(
						snapshot,
						hashedBindings[stageIndex][rangeIndex],
						target.kind,
						compute,
						allowedSectionIds,
						&candidateMatchesByTarget);
				}
			}
		}
		if (!resolvedBindingsFound[stageIndex][rangeIndex])
			continue;
		const DX12TextureOverrideTargetCacheKey cacheKey = {
			static_cast<uint32_t>(target.kind),
			static_cast<uint32_t>(target.stage),
			target.slot
		};
		std::unordered_map<
			DX12TextureOverrideTargetCacheKey,
			std::vector<DX12TextureOverrideMatch>,
			DX12TextureOverrideTargetCacheKeyHash>::iterator matchIt =
			candidateMatchesByTarget.find(cacheKey);
		if (matchIt == candidateMatchesByTarget.end()) {
			tlsDirectDescriptorPrefilterCache.matchesByTarget.emplace(
				cacheKey,
				std::vector<DX12TextureOverrideMatch>());
			continue;
		}
		if (FilterDescriptorTextureOverrideCandidates(
				matchIt->second,
				vertexCount,
				indexCount,
				instanceCount,
				firstVertex,
				firstIndex,
				firstInstance,
				&matches)) {
			tlsDirectDescriptorPrefilterCache.matchesByTarget[cacheKey] = matches;
				tlsDirectDescriptorPrefilterCache.hasCandidate = true;
				hasCandidate = true;
				break;
		}
		tlsDirectDescriptorPrefilterCache.matchesByTarget[cacheKey] = matches;
	}

	tlsDirectDescriptorPrefilterCache.evaluated = true;
	return hasCandidate;
}


void BackfillCompiledPsoPlanFromFallback(
	ID3D12PipelineState *pipelineState,
	UINT64 reloadGeneration,
	const std::vector<Bunny::ShaderOverrideConfig> &configSnapshot)
{
	if (!pipelineState || configSnapshot.empty() ||
		DX12ModGetReloadGenerationFast() != reloadGeneration) {
		return;
	}

	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (DX12ModGetReloadGenerationFast() == reloadGeneration) {
		bool drawDirectHasNonTextureEffect = false;
		DX12IaHashTargetPlan drawDirectTargetPlan =
			DX12ShaderOverrideIaTargetPlanUtils::BuildDrawPlanLocked(
				configSnapshot,
				false,
				&drawDirectHasNonTextureEffect);
		DX12IaHashTargetPlan drawTargetPlan = drawDirectTargetPlan;
		DX12DrawMatchUsage drawMatchUsage =
			BuildDrawMatchUsageLocked(configSnapshot);
		DX12DrawMatchUsage directDrawMatchUsage = drawMatchUsage;
		const bool drawDirectTextureChecksOnly =
			!drawDirectHasNonTextureEffect && !configSnapshot.front().dynamicDrawMatch;
		StoreCompiledPsoPlan(
			pipelineState,
			reloadGeneration,
			configSnapshot,
			&drawTargetPlan,
			&drawDirectTargetPlan,
			&drawMatchUsage,
			&directDrawMatchUsage,
			&drawDirectTextureChecksOnly);
	}
	ReleaseSRWLockShared(&gModLock);
}


static float EvaluateTextureSrvProperty(
	ID3D12Resource *resource,
	const D3D12_RESOURCE_DESC &desc,
	DXGI_FORMAT viewFormat,
	migoto::ResourceProperty property,
	bool unwrapIdentity)
{
	const DXGI_FORMAT fmt = viewFormat != DXGI_FORMAT_UNKNOWN ? viewFormat : desc.Format;
	switch (property) {
	case migoto::ResourceProperty::Width:
		return static_cast<float>(desc.Width);
	case migoto::ResourceProperty::Height:
		return static_cast<float>(desc.Height);
	case migoto::ResourceProperty::ArraySize:
		return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
			? ResourcePropertyResult::NOT_A_TEXTURE
			: static_cast<float>(desc.DepthOrArraySize);
	case migoto::ResourceProperty::MipLevels: {
		if (desc.MipLevels)
			return static_cast<float>(desc.MipLevels);
		const unsigned volumeDepth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1;
		const unsigned largest = (std::max)({static_cast<unsigned>(desc.Width), desc.Height, volumeDepth});
		return static_cast<float>(std::bit_width(largest));
	}
	case migoto::ResourceProperty::Format:
		return (fmt == DXGI_FORMAT_UNKNOWN || fmt == DXGI_FORMAT_FORCE_UINT)
			? ResourcePropertyResult::UNKNOWN : static_cast<float>(fmt);
	case migoto::ResourceProperty::Identity:
		if (!resource)
			return 0.0f;
		return migoto::EncodePointerIdentity(unwrapIdentity
			? DX12WrapperRuntimeUtils::UnwrapResource(resource) : resource);
	case migoto::ResourceProperty::BindFlags: {
		uint32_t flags = 0;
		if (!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
			flags |= static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
			flags |= static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
			flags |= static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
			flags |= static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
		return static_cast<float>(flags);
	}
	case migoto::ResourceProperty::ByteSize:
	case migoto::ResourceProperty::Stride:
	case migoto::ResourceProperty::Offset:
		return ResourcePropertyResult::NOT_A_BUFFER;
	case migoto::ResourceProperty::SourceStride:
	default:
		return ResourcePropertyResult::UNKNOWN;
	}
}

namespace {

template <typename T>
struct DX12ShutdownSafeTlsDeleter
{
	void operator()(T *ptr) const noexcept
	{
		if (ptr && !DX12DescriptorHeapShadowUtils::IsDllShutdownInProgress())
			delete ptr;
	}
};

struct TlsActivePreSkinIds
{
	UINT64 reloadGen = 0;
	UINT64 sectionSetGen = 0;
	std::vector<uint32_t> sectionIds;
};

struct IndependentDrawCacheKey
{
	const Bunny::TextureOverrideConfig *config = nullptr;
	ID3D12PipelineState *pipelineState = nullptr;
	ID3D12RootSignature *graphicsRootSignature = nullptr;
	D3D12_GPU_VIRTUAL_ADDRESS indexBufferGpuVa = 0;
	UINT indexBufferSize = 0;
	UINT indexCount = 0;
	UINT instanceCount = 0;
	UINT firstIndex = 0;
	INT firstVertex = 0;
	UINT firstInstance = 0;
	UINT rtColorCount = 0;
	uint16_t omBoundMask = 0;
	UINT64 rt0Width = 0;
	UINT rt0Height = 0;
	UINT rt0Format = 0;
	UINT rt0Mips = 0;
	UINT rt0ArraySize = 0;
	UINT rt0SampleCount = 0;
	UINT rt0Flags = 0;

	bool operator==(const IndependentDrawCacheKey &other) const = default;
};

struct IndependentDrawCacheKeyHash
{
	size_t operator()(const IndependentDrawCacheKey &k) const noexcept
	{
		auto mix = [](UINT64 h, UINT64 v) noexcept {
			h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
			return h;
		};
		UINT64 h = 0xcbf29ce484222325ull;
		h = mix(h, reinterpret_cast<uintptr_t>(k.config));
		h = mix(h, reinterpret_cast<uintptr_t>(k.pipelineState));
		h = mix(h, reinterpret_cast<uintptr_t>(k.graphicsRootSignature));
		h = mix(h, k.indexBufferGpuVa);
		h = mix(h, k.indexBufferSize);
		h = mix(h, (static_cast<UINT64>(k.indexCount) << 32) | k.instanceCount);
		h = mix(h, (static_cast<UINT64>(k.firstIndex) << 32) | static_cast<UINT>(k.firstVertex));
		h = mix(h, (static_cast<UINT64>(k.firstInstance) << 32) | k.rtColorCount);
		h = mix(h, k.omBoundMask);
		h = mix(h, k.rt0Width);
		h = mix(h, (static_cast<UINT64>(k.rt0Height) << 32) | k.rt0Format);
		h = mix(h, (static_cast<UINT64>(k.rt0Mips) << 32) | k.rt0ArraySize);
		h = mix(h, (static_cast<UINT64>(k.rt0SampleCount) << 32) | k.rt0Flags);
		return static_cast<size_t>(h ^ (h >> 32));
	}
};

struct CachedSrvPropCheck
{
	DX12CommandListExecutor::IndependentCacheDeps::SrvPropRead prop;
	UINT rootParam = UINT_MAX;
	UINT descriptorOffset = 0;
	bool hasTableSlot = false;
};

struct CachedResourcePropCheck
{
	DX12CommandListExecutor::IndependentCacheDeps::ResourcePropRead prop;
	std::wstring declaredName;
	bool canUseFastView = false;
};

struct TrackedRt0SizedResource
{
	ID3D12Resource *resource = nullptr;
	UINT64 width = 0;
	UINT height = 0;
};

struct WeakPatchTextureViewRef
{
	size_t listIndex = SIZE_MAX;
	size_t patchIndex = 0;
	std::weak_ptr<const DX12TextureView> view;
};

struct WeakInlineTextureViewRef
{
	size_t opIndex = 0;
	size_t slotIndex = 0;
	std::weak_ptr<const DX12TextureView> view;
};

struct WeakAuxTextureViewRef
{
	size_t drawIndex = 0;
	size_t slotIndex = 0;
	std::weak_ptr<const DX12TextureView> view;
};

struct IndependentDrawCacheEntry
{
	UINT64 reloadGeneration = 0;
	UINT64 retirementVersion = 0;
	UINT64 vramEvictionVersion = 0;
	UINT64 dynamicRtPayloadVersion = 0;
	std::uint64_t fastRevision = 0;
	std::uint64_t aliasRevision = 0;
	bool hasEffect = false;
	bool hasDynamicRtTargets = false;
	bool outputMatchesRt0 = false;
	UINT64 outputRt0Width = 0;
	UINT outputRt0Height = 0;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::GlobalEntry> readGlobals;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::GlobalEntry> writtenGlobals;
	std::vector<size_t> writtenTimeGlobalSlots;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::GlobalCopyWrite> writtenGlobalCopies;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::TimeGlobalCompare> readTimeCompares;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::GlobalGlobalCompare> readGlobalCompares;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::IniParamRead> readIniParams;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::ShaderConstantWrite> writtenShaderConstants;
	std::vector<Bunny::DX12ResourceAliasStore::AliasReadEntry> readGlobalAliases;
	std::vector<Bunny::DX12ResourceAliasStore::AliasWriteEntry> writtenGlobalAliases;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::CopyDescRt0Target> copyDescRt0Targets;
	std::vector<DX12CommandListExecutor::IndependentCacheDeps::NamedDynamicResourceCheck> readNamedDynamicResources;
	std::vector<CachedSrvPropCheck> readSrvProps;
	std::vector<CachedResourcePropCheck> readResourceProps;
	std::vector<TrackedRt0SizedResource> trackedRt0SizedResources;
	std::vector<std::shared_ptr<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>>> ownedPatchLists;
	std::vector<std::shared_ptr<DX12ModIaReplacement::DrawCall::InlineCustomDrawOp>> ownedInlineOps;
	std::vector<WeakPatchTextureViewRef> weakPatchViews;
	std::vector<WeakInlineTextureViewRef> weakInlineViews;
	std::vector<WeakAuxTextureViewRef> weakAuxViews;
	DX12ModIaReplacement templateReplacement;

	void ClearTransientViewPins() noexcept
	{
		for (const auto &ref : weakPatchViews) {
			if (ref.listIndex == SIZE_MAX) {
				if (ref.patchIndex < templateReplacement.drawSrvPatches.size())
					templateReplacement.drawSrvPatches[ref.patchIndex].textureView.reset();
			} else if (ref.listIndex < ownedPatchLists.size() && ownedPatchLists[ref.listIndex]) {
				auto &list = *ownedPatchLists[ref.listIndex];
				if (ref.patchIndex < list.size())
					list[ref.patchIndex].textureView.reset();
			}
		}
		for (const auto &ref : weakInlineViews) {
			if (ref.opIndex < ownedInlineOps.size() && ownedInlineOps[ref.opIndex]) {
				auto &slots = ownedInlineOps[ref.opIndex]->textureSlots;
				if (ref.slotIndex < slots.size())
					slots[ref.slotIndex].second.reset();
			}
		}
		for (const auto &ref : weakAuxViews) {
			if (ref.drawIndex < templateReplacement.draws.size()) {
				auto &auxViews = templateReplacement.draws[ref.drawIndex].callerAuxSrvViews;
				if (ref.slotIndex < auxViews.size())
					auxViews[ref.slotIndex].reset();
			}
		}
	}

	bool LockTransientViewPins(UINT64 touchPresent)
	{
		for (const auto &ref : weakPatchViews) {
			auto locked = ref.view.lock();
			if (!locked || !locked->resource) {
				ClearTransientViewPins();
				return false;
			}
			locked->TouchLastUsedPresent(touchPresent);
			if (ref.listIndex == SIZE_MAX) {
				templateReplacement.drawSrvPatches[ref.patchIndex].textureView = std::move(locked);
			} else {
				(*ownedPatchLists[ref.listIndex])[ref.patchIndex].textureView = std::move(locked);
			}
		}
		for (const auto &ref : weakInlineViews) {
			auto locked = ref.view.lock();
			if (!locked || !locked->resource) {
				ClearTransientViewPins();
				return false;
			}
			locked->TouchLastUsedPresent(touchPresent);
			ownedInlineOps[ref.opIndex]->textureSlots[ref.slotIndex].second = std::move(locked);
		}
		for (const auto &ref : weakAuxViews) {
			auto locked = ref.view.lock();
			if (!locked || !locked->resource) {
				ClearTransientViewPins();
				return false;
			}
			locked->TouchLastUsedPresent(touchPresent);
			templateReplacement.draws[ref.drawIndex].callerAuxSrvViews[ref.slotIndex] = std::move(locked);
		}
		return true;
	}
};

struct IndependentDrawCacheBucket
{
	static constexpr size_t kMaxVariants = 8;
	std::vector<std::unique_ptr<IndependentDrawCacheEntry>> variants;
	uint8_t nextEvict = 0;
	uint8_t consecutiveBlocks = 0;
	uint8_t probeSkipRemaining = 0;
};

struct IndependentDrawCacheState
{
	UINT64 reloadGeneration = 0;
	UINT64 retirementVersion = 0;
	UINT64 vramEvictionVersion = 0;
	std::uint64_t fastRevision = 0;
	std::uint64_t aliasRevision = 0;
	IndependentDrawCacheEntry *boundEntry = nullptr;
	std::unordered_map<IndependentDrawCacheKey, IndependentDrawCacheBucket, IndependentDrawCacheKeyHash> entries;
};

struct DX12TlsCallerPipelineMemoEntry
{
	UINT64 reloadGeneration = 0;
	UINT64 detachEpoch = 0;
	ID3D12PipelineState *pipeline = nullptr;
	UINT64 binaryGeneration = 0;
	bool hasState = false;
	std::wstring stateSection;
	DX12CallerTargetKey targetKey{};
	DX12CallerPipelineEntry entry{};
	bool valid = false;
};

struct DX12TlsCallerPipelineMemoCache
{
	static constexpr size_t kSlots = 64;
	UINT64 reloadGeneration = 0;
	UINT64 detachEpoch = 0;
	std::array<DX12TlsCallerPipelineMemoEntry, kSlots> slots{};
};

thread_local std::unique_ptr<IndependentDrawCacheState, DX12ShutdownSafeTlsDeleter<IndependentDrawCacheState>>
	gTlsIndependentCache;
thread_local std::unique_ptr<DX12ModIaReplacement, DX12ShutdownSafeTlsDeleter<DX12ModIaReplacement>>
	gTlsIndependentOutput;

} // namespace

void DX12ModReleaseIndependentDrawTransientRefs()
{
	if (gTlsIndependentCache && gTlsIndependentCache->boundEntry) {
		gTlsIndependentCache->boundEntry->ClearTransientViewPins();
		gTlsIndependentCache->boundEntry = nullptr;
	}
	if (gTlsIndependentOutput)
		gTlsIndependentOutput->ResetForDraw();
}

struct IndependentDrawFallbackDiagKey
{
	UINT64 gen = 0;
	UINT first = 0;
	UINT count = 0;
	uint32_t actualHash = 0;
	bool operator==(const IndependentDrawFallbackDiagKey &o) const
	{
		return gen == o.gen && first == o.first && count == o.count && actualHash == o.actualHash;
	}
};

struct IndependentDrawFallbackDiagKeyHasher
{
	size_t operator()(const IndependentDrawFallbackDiagKey &k) const noexcept
	{
		return static_cast<size_t>(k.gen ^ (static_cast<UINT64>(k.first) << 17) ^
			(static_cast<UINT64>(k.count) << 33) ^ k.actualHash);
	}
};

// Only the canonical index-view calculation has constant stride and slot.
// Never retain a resource, an override bucket, or a match across draws.
struct IndependentIndexFallback
{
	UINT bytes = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	uint32_t canonicalHash = 0;
	bool checkedDiagnostic = false;
	IndependentDrawFallbackDiagKey diagnostic;

	static IndependentIndexFallback &For(const D3D12_INDEX_BUFFER_VIEW &view, UINT first)
	{
		static thread_local IndependentIndexFallback entries[8]{};
		const UINT bytes = view.SizeInBytes;
		auto &entry = entries[((bytes >> 2) ^ (bytes >> 10) ^ first) % std::size(entries)];
		if (entry.bytes != bytes || entry.format != view.Format) {
			entry.bytes = bytes;
			entry.format = view.Format;
			entry.canonicalHash = DX12HashIaBufferCanonicalFallback(bytes, 0, view.Format, 0);
		}
		return entry;
	}
};

bool DX12ModPrepareIndependentIndexedDraw(ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const DrawCallParameters &call,
	DX12ModIaReplacement *&replacementOut, bool *matchedIndependentNoEffectOut)
{
	DX12ModReleaseIndependentDrawTransientRefs();
	replacementOut = nullptr;
	if (matchedIndependentNoEffectOut)
		*matchedIndependentNoEffectOut = false;
	if (!runtime.ia.hasIndexBuffer || runtime.staticTemplateIaApplied || runtime.ia.indexBufferStaticReplaced ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawMatch) ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawCommands))
		return false;
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto &snapshot = CommandExecutionRuntimeSnapshotTlsRef();
	if (!snapshot)
		return false;
	const auto range = snapshot->independentIndexedOverrides.find(snapshot->IndexedRangeKey(call.FirstIndex, call.IndexCount));
	if (range == snapshot->independentIndexedOverrides.end()) {
		DX12_PROF_COUNT("Rm.IndependentDrawRangeRejected");
		return false;
	}
	const auto &ib = runtime.ia.indexBuffer;
	auto &mutableIa = const_cast<DX12ActiveIaState &>(runtime.ia);
	const auto hash = DX12CommandListRuntime::GetOrBuildCachedIndexViewHash(&mutableIa);
	auto found = range->second.find(hash);
	if (found == range->second.end()) {
		auto *fallback = DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawIndexFallbackCache)
			? &IndependentIndexFallback::For(ib, call.FirstIndex) : nullptr;
		const uint32_t canonicalHash = fallback ? fallback->canonicalHash :
			DX12HashIaBufferCanonicalFallback(ib.SizeInBytes, 0, ib.Format, 0);
		if (canonicalHash && canonicalHash != hash)
			found = range->second.find(canonicalHash);
		const IndependentDrawFallbackDiagKey diagnostic{generation, call.FirstIndex, call.IndexCount, hash};
		// The process-wide set only grows, up to 64 entries. Once checked,
		// this exact key cannot cause another log, even from another thread.
		if ((!fallback || !fallback->checkedDiagnostic || !(fallback->diagnostic == diagnostic)) &&
			(DX12DiagLog::DebugEnabled() || found != range->second.end())) {
			static std::mutex sDiagMutex;
			static std::unordered_set<IndependentDrawFallbackDiagKey, IndependentDrawFallbackDiagKeyHasher> sDiagLogged;
			bool shouldLog = false;
			{
				std::lock_guard<std::mutex> lock(sDiagMutex);
				if (sDiagLogged.size() < 64)
					shouldLog = sDiagLogged.insert(diagnostic).second;
				if (fallback) {
					fallback->diagnostic = diagnostic;
					fallback->checkedDiagnostic = true;
				}
			}
			if (shouldLog) {
				DX12BufferResourceSummary dbgSummary = {};
				const bool resolved = DX12ResolveBufferResourceByGpuVa(ib.BufferLocation, ib.SizeInBytes, &dbgSummary);
				const uint32_t firstExpected = range->second.empty() ? 0u : range->second.begin()->first;
				DX12_LOG_FLUSH("DX12IndependentDrawHashFallback",
					"matchedFallback=%d,first=%u,count=%u,actualHash=0x%08x,canonicalHash=0x%08x,expectedHash=0x%08x,"
					"resolved=%d,width=%llu,flags=0x%x,heapType=%u,offset=%llu,ibSize=%u,ibFmt=%u",
					found != range->second.end() ? 1 : 0,
					call.FirstIndex, call.IndexCount, hash, canonicalHash, firstExpected,
					resolved ? 1 : 0,
					resolved && dbgSummary.hasResourceDesc ? static_cast<unsigned long long>(dbgSummary.resourceDesc.Width) : 0ULL,
					resolved && dbgSummary.hasResourceDesc ? static_cast<unsigned>(dbgSummary.resourceDesc.Flags) : 0U,
					resolved ? dbgSummary.resourceHeapType : 0U,
					resolved ? static_cast<unsigned long long>(dbgSummary.resourceOffset) : 0ULL,
					ib.SizeInBytes,
					static_cast<unsigned>(ib.Format));
			}
		}
		if (found == range->second.end())
			return false;
	}
	auto isActivePreSkinSectionFast = [&](uint32_t sectionId, const Bunny::TextureOverrideConfig &cfg) -> bool {
		if (!cfg.hasCsHash)
			return true;
		if (!sectionId)
			return TextureOverrideMatchCsSatisfied(cfg, GetActivePreSkinSectionsSnapshot());
		static thread_local TlsActivePreSkinIds tlsActiveIds;
		const UINT64 sectionSetGen = CurrentPreSkinSectionSetGeneration();
		if (tlsActiveIds.reloadGen != generation || tlsActiveIds.sectionSetGen != sectionSetGen) {
			tlsActiveIds.reloadGen = generation;
			tlsActiveIds.sectionSetGen = sectionSetGen;
			tlsActiveIds.sectionIds.clear();
			const auto &activeSections = GetActivePreSkinSectionsSnapshot();
			if (!activeSections.empty()) {
				for (const auto &[id, ovCfg] : snapshot->textureOverridesBySectionId) {
					if (ovCfg && ovCfg->hasCsHash && activeSections.find(ovCfg->section) != activeSections.end())
						tlsActiveIds.sectionIds.push_back(id);
				}
				std::sort(tlsActiveIds.sectionIds.begin(), tlsActiveIds.sectionIds.end());
			}
		}
		if (tlsActiveIds.sectionIds.empty())
			return false;
		if (tlsActiveIds.sectionIds.size() <= 16) {
			for (uint32_t id : tlsActiveIds.sectionIds) {
				if (id == sectionId)
					return true;
			}
			return false;
		}
		return std::binary_search(tlsActiveIds.sectionIds.begin(), tlsActiveIds.sectionIds.end(), sectionId);
	};
	const auto *selected = found->second.Select(call, [&](const DX12TriggeredTextureOverride &candidate) {
		return DX12ModTextureOverrideMatchesPreSkinIdentity(*candidate.config, runtime.ia.vb0PreSkinProducerTag) &&
			(!candidate.config->hasMatchVb1Hash ||
				(runtime.ia.hasVertexBuffer[1] &&
					DX12CommandListRuntime::GetOrBuildCachedVertexViewHash(&mutableIa, 1) == candidate.config->matchVb1Hash)) &&
			TextureOverrideMatchesDrawContext(*candidate.config, 0, call.IndexCount, call.InstanceCount,
				call.FirstVertex, call.FirstIndex, call.FirstInstance) &&
			(!TextureOverrideDependsOnActivePreSkin(*candidate.config) ||
				isActivePreSkinSectionFast(candidate.sectionId, *candidate.config));
	});
	if (!selected)
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> queried;
	ID3D12Device *device = runtime.device;
	auto ensureDevice = [&]() -> ID3D12Device * {
		if (!device) {
			queried.Attach(AcquireModDevice(list));
			device = queried.Get();
		}
		return device;
	};

	static constexpr size_t kMaxIndependentDrawCacheEntries = 2048;
	if (!gTlsIndependentCache)
		gTlsIndependentCache.reset(new IndependentDrawCacheState());
	if (!gTlsIndependentOutput)
		gTlsIndependentOutput.reset(new DX12ModIaReplacement());
	IndependentDrawCacheState &tlsIndependentCache = *gTlsIndependentCache;
	DX12ModIaReplacement &tlsOutput = *gTlsIndependentOutput;

	const UINT64 retirementVersion = DX12PipelineRetirementVersion();
	const UINT64 vramEvictionVersion = DX12VramEvictionVersion();
	const UINT64 dynamicRtPayloadVersion = DX12DynamicRtPayloadVersion();
	const auto *fastTable = MigotoCommandVmUtils::GetThreadFastTable();
	const std::uint64_t fastRevision = fastTable ? fastTable->revision : 0;
	const std::uint64_t aliasRevision = gResourceAliases.Revision();
	// Note: do NOT wipe tlsIndependentCache on vramEvictionVersion changes; each entry
	// already validates its file texture views via weak_ptr (LockTransientViewPins), so
	// background LRU eviction of an off-field character never nukes active combat entries.
	if (tlsIndependentCache.reloadGeneration != generation ||
		tlsIndependentCache.retirementVersion != retirementVersion ||
		tlsIndependentCache.fastRevision != fastRevision) {
		tlsIndependentCache.boundEntry = nullptr;
		tlsIndependentCache.entries.clear();
		tlsOutput.ResetForDraw();
		tlsIndependentCache.reloadGeneration = generation;
		tlsIndependentCache.retirementVersion = retirementVersion;
		tlsIndependentCache.vramEvictionVersion = vramEvictionVersion;
		tlsIndependentCache.fastRevision = fastRevision;
		tlsIndependentCache.aliasRevision = aliasRevision;
	} else {
		tlsIndependentCache.vramEvictionVersion = vramEvictionVersion;
	}

	UINT rtColorCount = runtime.inRenderPass ? runtime.renderPassColorTargetCount : runtime.omColorTargetCount;
	uint16_t omBoundMask = 0;
	UINT64 rt0Width = 0;
	UINT rt0Height = 0;
	UINT rt0Format = 0;
	UINT rt0Mips = 0;
	UINT rt0ArraySize = 0;
	UINT rt0SampleCount = 0;
	UINT rt0Flags = 0;
	if (const auto &meta = runtime.callerOutputs.Metadata()) {
		for (size_t oi = 0; oi < meta->size(); ++oi) {
			if ((*meta)[oi].tracked && (*meta)[oi].retainedResource)
				omBoundMask |= static_cast<uint16_t>(1u << oi);
		}
		if ((*meta)[0].tracked && (*meta)[0].descriptor.hasResourceDesc) {
			const auto &rtDesc = (*meta)[0].descriptor.resourceDesc;
			rt0Width = rtDesc.Width;
			rt0Height = rtDesc.Height;
			rt0Format = (*meta)[0].descriptor.viewFormat
				? (*meta)[0].descriptor.viewFormat
				: static_cast<UINT>(rtDesc.Format);
			rt0Mips = rtDesc.MipLevels;
			rt0ArraySize = rtDesc.DepthOrArraySize;
			rt0SampleCount = rtDesc.SampleDesc.Count;
			rt0Flags = static_cast<UINT>(rtDesc.Flags);
		}
	}

	const IndependentDrawCacheKey cacheKey{
		selected->config,
		runtime.BoundPipeline(),
		runtime.graphicsRootSignature,
		ib.BufferLocation,
		ib.SizeInBytes,
		call.IndexCount,
		call.InstanceCount,
		call.FirstIndex,
		call.FirstVertex,
		call.FirstInstance,
		rtColorCount,
		omBoundMask,
		rt0Width,
		rt0Height,
		rt0Format,
		rt0Mips,
		rt0ArraySize,
		rt0SampleCount,
		rt0Flags,
	};

	UINT lastRebindRootParam = UINT_MAX;
	SIZE_T lastRebindTableCpuStart = 0;
	UINT lastRebindIncrement = 0;
	UINT64 lastRebindMaxOffset = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE lastRebindTableGpuStart{};
	auto rebindPatch = [&](DX12ModIaReplacement::DrawSrvTablePatch &patch) -> bool {
		if (patch.compute || patch.binding.rootParameterIndex >= MaxRootParameters)
			return false;
		const UINT rp = patch.binding.rootParameterIndex;
		if (rp == lastRebindRootParam) {
			if (patch.binding.descriptorOffset >= lastRebindMaxOffset)
				return false;
			patch.binding.tableHeap = runtime.cbvSrvUavHeap;
			patch.binding.tableGpuStart = lastRebindTableGpuStart;
			patch.binding.tableCpuStart = lastRebindTableCpuStart;
			patch.originalTable = lastRebindTableGpuStart;
			patch.targetCpu.ptr = lastRebindTableCpuStart + static_cast<SIZE_T>(patch.binding.descriptorOffset) * lastRebindIncrement;
			return true;
		}
		const auto &table = runtime.graphicsRootTables[rp];
		if (!table.valid || !runtime.cbvSrvUavHeap)
			return false;
		SIZE_T tableCpuStart = 0;
		UINT increment = 0;
		UINT64 maxOffset = 0;
		if (table.runtimeHeapResolved &&
			table.runtimeHeapType == static_cast<UINT>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
			table.runtimeHeapIncrement != 0 &&
			table.runtimeHeap == runtime.cbvSrvUavHeap &&
			table.runtimeTableCpuStart != 0 &&
			table.runtimeTableBaseIndex < table.runtimeHeapNumDescriptors) {
			maxOffset = table.runtimeHeapNumDescriptors - table.runtimeTableBaseIndex;
			if (patch.binding.descriptorOffset >= maxOffset)
				return false;
			tableCpuStart = table.runtimeTableCpuStart;
			increment = table.runtimeHeapIncrement;
		} else {
			if (!runtime.runtimeCbvSrvUavHeapResolved ||
				!runtime.runtimeCbvSrvUavHeap.increment ||
				!runtime.runtimeCbvSrvUavHeap.cpuStart)
				return false;
			const auto &heapSum = runtime.runtimeCbvSrvUavHeap;
			if (table.baseDescriptor.ptr < heapSum.gpuStart)
				return false;
			const UINT64 tableDelta = table.baseDescriptor.ptr - heapSum.gpuStart;
			if (tableDelta % heapSum.increment != 0)
				return false;
			const UINT64 tableBaseIndex = tableDelta / heapSum.increment;
			if (tableBaseIndex >= heapSum.numDescriptors)
				return false;
			maxOffset = heapSum.numDescriptors - tableBaseIndex;
			if (patch.binding.descriptorOffset >= maxOffset)
				return false;
			tableCpuStart = heapSum.cpuStart + static_cast<SIZE_T>(tableBaseIndex) * heapSum.increment;
			increment = heapSum.increment;
		}
		lastRebindRootParam = rp;
		lastRebindTableCpuStart = tableCpuStart;
		lastRebindIncrement = increment;
		lastRebindMaxOffset = maxOffset;
		lastRebindTableGpuStart = table.baseDescriptor;
		patch.binding.tableHeap = runtime.cbvSrvUavHeap;
		patch.binding.tableGpuStart = table.baseDescriptor;
		patch.binding.tableCpuStart = tableCpuStart;
		patch.originalTable = table.baseDescriptor;
		patch.targetCpu.ptr = tableCpuStart + static_cast<SIZE_T>(patch.binding.descriptorOffset) * increment;
		return true;
	};

	IndependentDrawCacheBucket *existingBucket = nullptr;
	if (fastTable && fastRevision != 0) {
		if (auto cachedIt = tlsIndependentCache.entries.find(cacheKey);
			cachedIt != tlsIndependentCache.entries.end()) {
			existingBucket = &cachedIt->second;
			bool anyValid = false;
			bool anyRebindFailed = false;
			auto &variants = cachedIt->second.variants;
			const bool hadVariants = !variants.empty();
			for (size_t vi = 0; vi < variants.size(); ) {
			auto &entry = *variants[vi];
			bool valid = entry.reloadGeneration == generation &&
				entry.retirementVersion == retirementVersion &&
				entry.fastRevision == fastRevision &&
				(!entry.hasDynamicRtTargets || entry.dynamicRtPayloadVersion == dynamicRtPayloadVersion);
			if (valid && entry.aliasRevision != aliasRevision) {
				if (!entry.readGlobalAliases.empty()) {
					for (const auto &ra : entry.readGlobalAliases) {
						if (gResourceAliases.Resolve(ra.query) != ra.result) {
							valid = false;
							break;
						}
					}
				}
				if (valid)
					entry.aliasRevision = aliasRevision;
			}
			if (valid) {
				for (const auto &r : entry.readGlobals) {
					if (r.slot >= fastTable->count ||
						fastTable->values[r.slot].load(std::memory_order_relaxed) != r.value) {
						valid = false;
						break;
					}
				}
			}
			if (valid && !entry.readTimeCompares.empty()) {
				const double nowTime = static_cast<double>(
					MigotoCommandVmUtils::frameTiming.load(std::memory_order_relaxed).time);
				for (const auto &tc : entry.readTimeCompares) {
					if (tc.slot >= fastTable->count) {
						valid = false;
						break;
					}
					const double curVal = fastTable->values[tc.slot].load(std::memory_order_relaxed);
					if (DX12CommandListExecutor::EvalTimeCompare(nowTime, curVal, tc.op) != tc.result) {
						valid = false;
						break;
					}
				}
			}
			if (valid && !entry.readGlobalCompares.empty()) {
				for (const auto &gc : entry.readGlobalCompares) {
					if (gc.lhsSlot >= fastTable->count || gc.rhsSlot >= fastTable->count) {
						valid = false;
						break;
					}
					const double lhsVal = fastTable->values[gc.lhsSlot].load(std::memory_order_relaxed);
					const double rhsVal = fastTable->values[gc.rhsSlot].load(std::memory_order_relaxed);
					if (DX12CommandListExecutor::EvalTimeCompare(lhsVal, rhsVal, gc.op) != gc.result) {
						valid = false;
						break;
					}
				}
			}
			if (valid && !entry.readIniParams.empty()) {
				const auto *iniTbl = MigotoCommandVmUtils::GetThreadFastIniParamsTable();
				if (!iniTbl) {
					valid = false;
				} else {
					for (const auto &ip : entry.readIniParams) {
						const size_t wIdx = ip.offset >> 6;
						const std::uint64_t bit = std::uint64_t{1} << (ip.offset & 63u);
						const float cur = (iniTbl->present[wIdx].load(std::memory_order_acquire) & bit)
							? iniTbl->values[ip.offset].load(std::memory_order_relaxed)
							: 0.0f;
						if (!(cur == ip.value || (std::isnan(cur) && std::isnan(ip.value)))) {
							valid = false;
							break;
						}
					}
				}
			}
			if (valid && !entry.readSrvProps.empty()) {
				const bool fastNativeSrvPath =
					!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorSrv) &&
					DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews) &&
					(DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed) & DX12HotPathState::FLAG_GRAPHICS_SRV_PROPERTY) != 0 &&
					runtime.cbvSrvUavHeap != nullptr;
				const UINT64 srvEpoch = fastNativeSrvPath
					? DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed)
					: 0;
				const bool obsSigOk = fastNativeSrvPath && runtime.srvObservations[0].HasSignature(srvEpoch);
				DX12DescriptorHeapShadowUtils::ResolvedHeapSlotRaw resolvedHeap{};
				bool heapResolved = false;
				bool heapResolveTried = false;
				bool heapHasNativeTex2DSrvs = false;
				enum class SlotReadState : uint8_t { Unresolved, NativeTex2D, Missing, Fallback };
				UINT lastSlotIdx = UINT_MAX;
				SlotReadState lastSlotState = SlotReadState::Unresolved;
				ID3D12Resource *lastRes = nullptr;
				D3D12_RESOURCE_DESC lastResDesc{};
				DXGI_FORMAT lastViewFmt = DXGI_FORMAT_UNKNOWN;
				for (const auto &check : entry.readSrvProps) {
					const auto &prop = check.prop;
					const auto resProp = static_cast<migoto::ResourceProperty>(prop.property);
					const float missingValue =
						(resProp == migoto::ResourceProperty::BindFlags || resProp == migoto::ResourceProperty::Identity)
						? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
					float liveVal = 0.0f;
					bool resolvedFast = false;
					if (fastNativeSrvPath && check.hasTableSlot && check.rootParam < MaxRootParameters) {
						if (!obsSigOk || !runtime.srvObservations[0].CanRead(srvEpoch, check.rootParam, false)) {
							liveVal = missingValue;
							resolvedFast = true;
						} else {
							const auto &table = runtime.graphicsRootTables[check.rootParam];
							if (!table.valid) {
								liveVal = missingValue;
								resolvedFast = true;
							} else {
								SIZE_T cpuHandle = 0;
								UINT slotIdx = UINT_MAX;
								bool outOfBounds = false;
								if (table.runtimeHeapResolved &&
									table.runtimeHeapType == static_cast<UINT>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
									table.runtimeHeapIncrement != 0 &&
									table.runtimeHeap == runtime.cbvSrvUavHeap &&
									table.runtimeTableCpuStart != 0) {
									if (table.runtimeTableBaseIndex < table.runtimeHeapNumDescriptors &&
										check.descriptorOffset < table.runtimeHeapNumDescriptors - table.runtimeTableBaseIndex) {
										slotIdx = static_cast<UINT>(table.runtimeTableBaseIndex + check.descriptorOffset);
										cpuHandle = table.runtimeTableCpuStart +
											static_cast<SIZE_T>(check.descriptorOffset) * table.runtimeHeapIncrement;
									} else {
										outOfBounds = true;
									}
								} else if (runtime.runtimeCbvSrvUavHeapResolved &&
									runtime.runtimeCbvSrvUavHeap.increment != 0 &&
									runtime.runtimeCbvSrvUavHeap.cpuStart != 0 &&
									table.baseDescriptor.ptr >= runtime.runtimeCbvSrvUavHeap.gpuStart) {
									const UINT64 delta = table.baseDescriptor.ptr - runtime.runtimeCbvSrvUavHeap.gpuStart;
									if (delta % runtime.runtimeCbvSrvUavHeap.increment == 0) {
										const UINT64 baseIdx = delta / runtime.runtimeCbvSrvUavHeap.increment;
										if (baseIdx < runtime.runtimeCbvSrvUavHeap.numDescriptors &&
											check.descriptorOffset < runtime.runtimeCbvSrvUavHeap.numDescriptors - baseIdx) {
											slotIdx = static_cast<UINT>(baseIdx + check.descriptorOffset);
											cpuHandle = runtime.runtimeCbvSrvUavHeap.cpuStart +
												static_cast<SIZE_T>(slotIdx) * runtime.runtimeCbvSrvUavHeap.increment;
										} else {
											outOfBounds = true;
										}
									}
								}
								if (outOfBounds) {
									liveVal = missingValue;
									resolvedFast = true;
								} else if (cpuHandle != 0 && slotIdx != UINT_MAX) {
									if (!heapResolveTried) {
										heapResolveTried = true;
										heapResolved = DX12DescriptorHeapShadowUtils::ResolveHeapSlotFastRaw(
											cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &resolvedHeap) &&
											resolvedHeap.heap != nullptr &&
											resolvedHeap.heap->heap == runtime.cbvSrvUavHeap &&
											resolvedHeap.heap->stateLocks != nullptr &&
											resolvedHeap.heap->stateLocks->IsActive();
										heapHasNativeTex2DSrvs = heapResolved &&
											resolvedHeap.heap->hasNativeTexture2DSrvs.load(std::memory_order_acquire);
									}
									if (heapResolved && slotIdx < resolvedHeap.heap->desc.NumDescriptors) {
										if (slotIdx != lastSlotIdx) {
											lastSlotIdx = slotIdx;
											lastSlotState = SlotReadState::Fallback;
											auto *heapRec = resolvedHeap.heap;
											if (heapHasNativeTex2DSrvs && heapRec->HasNativeTex2DSrvBit(slotIdx)) {
												NativeTexture2DSrvRecord rec{};
												if (heapRec->TryReadNativeTex2DSrvLockFreeUnchecked(slotIdx, &rec) &&
													rec.resource && rec.resourceGeneration) {
													D3D12_RESOURCE_DESC resDesc{};
													UINT64 liveGen = 0;
													if (DX12LookupTrackedResourceFast(
															rec.resource, &resDesc, nullptr, nullptr, nullptr, &liveGen) &&
														liveGen && liveGen == rec.resourceGeneration &&
														resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
														lastRes = rec.resource;
														lastResDesc = resDesc;
														lastViewFmt = rec.viewFormat != DXGI_FORMAT_UNKNOWN ? rec.viewFormat : resDesc.Format;
														lastSlotState = SlotReadState::NativeTex2D;
													}
												}
											}
											if (lastSlotState == SlotReadState::Fallback) {
												const bool hasLogicalSlot = DX12DescriptorSlotArrayUtils::HasAnyLiveSlotsFast(heapRec) &&
													(!heapRec->liveSlotBits || heapRec->HasLiveSlotBit(slotIdx));
												if (!hasLogicalSlot)
													lastSlotState = SlotReadState::Missing;
											}
										}
										if (lastSlotState == SlotReadState::NativeTex2D) {
											liveVal = (resProp == migoto::ResourceProperty::Identity)
												? 1.0f
												: EvaluateTextureSrvProperty(lastRes, lastResDesc, lastViewFmt, resProp, false);
											resolvedFast = true;
										} else if (lastSlotState == SlotReadState::Missing) {
											liveVal = missingValue;
											resolvedFast = true;
										}
									}
								}
							}
						}
					}
					if (!resolvedFast) {
						liveVal = DX12BoundSrvPropertyWithState(
							&runtime,
							list,
							static_cast<Bunny::CommandListShaderStage>(prop.stage),
							prop.slot,
							resProp);
					}
					const bool matched = (resProp == migoto::ResourceProperty::Identity)
						? ((liveVal == 0.0f) == (prop.value == 0.0f))
						: (liveVal == prop.value || (std::isnan(liveVal) && std::isnan(prop.value)));
					if (!matched) {
						valid = false;
						break;
					}
				}
			}
			if (valid && !entry.readResourceProps.empty()) {
				const std::wstring *lastResName = nullptr;
				const std::wstring *lastResNs = nullptr;
				bool lastFastViewAttempted = false;
				bool lastFastViewReady = false;
				std::shared_ptr<const DX12TextureView> lastTexView;
				D3D12_RESOURCE_DESC lastTexDesc{};
				for (const auto &check : entry.readResourceProps) {
					const auto &prop = check.prop;
					const auto resProp = static_cast<migoto::ResourceProperty>(prop.property);
					if (!lastResName || *lastResName != prop.name || *lastResNs != prop.iniNamespace) {
						lastResName = &prop.name;
						lastResNs = &prop.iniNamespace;
						lastFastViewAttempted = false;
						lastFastViewReady = false;
						lastTexView.reset();
					}
					if (!lastFastViewAttempted && check.canUseFastView && !check.declaredName.empty()) {
						lastFastViewAttempted = true;
						std::wstring resolved = gResourceAliases.HasAny()
							? gResourceAliases.Resolve(check.declaredName) : check.declaredName;
						if (_wcsicmp(resolved.c_str(), L"null") != 0) {
							if (resolved != check.declaredName) {
								const auto key = MigotoCommandVmUtils::ToLowerFast(resolved);
								const auto target = snapshot->resourceProperties.find(key);
								if (target != snapshot->resourceProperties.end())
									resolved = target->second.name;
							}
							if (DX12DrawTextureCaptureUtils::ReadNamedView(
									ensureDevice(), list, nullptr, resolved, lastTexView) == DX12NamedTextureResult::Resolved &&
								lastTexView && lastTexView->resource) {
								lastTexDesc = lastTexView->resource->GetDesc();
								if (lastTexDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
									lastFastViewReady = true;
							}
						}
					}
					std::optional<float> liveOpt;
					if (lastFastViewReady && check.canUseFastView) {
						liveOpt = EvaluateTextureSrvProperty(
							lastTexView->resource.Get(), lastTexDesc, lastTexView->desc.Format, resProp, true);
					} else {
						liveOpt = DX12ReadNamedResourceProperty(
							ensureDevice(),
							list,
							nullptr,
							prop.name,
							prop.iniNamespace,
							resProp);
					}
					if (liveOpt.has_value() != prop.hasValue) {
						valid = false;
						break;
					}
					if (prop.hasValue) {
						const bool matched = (resProp == migoto::ResourceProperty::Identity)
							? ((*liveOpt == 0.0f) == (prop.value == 0.0f))
							: (*liveOpt == prop.value || (std::isnan(*liveOpt) && std::isnan(prop.value)));
						if (!matched) {
							valid = false;
							break;
						}
					}
				}
			}
			if (valid && !entry.readNamedDynamicResources.empty()) {
				for (const auto &chk : entry.readNamedDynamicResources) {
					if (DX12GetNamedActiveTextureResource(chk.name) != chk.expectedResource) {
						valid = false;
						break;
					}
				}
			}
			if (valid && entry.outputMatchesRt0 && entry.templateReplacement.outputOverride &&
				entry.templateReplacement.outputOverride->rtResources[0]) {
				if (entry.outputRt0Width != cacheKey.rt0Width || entry.outputRt0Height != cacheKey.rt0Height)
					valid = false;
			}
			if (valid) {
				for (const auto &rtRes : entry.trackedRt0SizedResources) {
					if (!rtRes.resource || rtRes.width != cacheKey.rt0Width || rtRes.height != cacheKey.rt0Height) {
						valid = false;
						break;
					}
				}
			}
			if (valid) {
				for (const auto &draw : entry.templateReplacement.draws) {
					if (!draw.inlineCustomDraw)
						continue;
					const auto &op = *draw.inlineCustomDraw;
					if (op.hasRecordedViewport) {
						if (runtime.viewportCount == 0 ||
							std::memcmp(&runtime.viewports[0], &op.recordedViewport, sizeof(D3D12_VIEWPORT)) != 0) {
							valid = false;
							break;
						}
					}
					if (op.hasRecordedScissor) {
						if (runtime.scissorRectCount == 0 ||
							std::memcmp(&runtime.scissorRects[0], &op.recordedScissor, sizeof(D3D12_RECT)) != 0) {
							valid = false;
							break;
						}
					}
				}
			}
			if (valid) {
				for (const auto &w : entry.writtenGlobals) {
					if (w.slot >= fastTable->count) {
						valid = false;
						break;
					}
					const auto fl = fastTable->flags[w.slot];
					if ((fl & MigotoCommandVmUtils::FastGlobalTable::kPersistent) &&
						fastTable->values[w.slot].load(std::memory_order_relaxed) != w.value) {
						valid = false;
						break;
					}
				}
			}
			if (valid) {
				anyValid = true;
				auto replayEntryWrites = [&]() {
					for (const auto &gc : entry.writtenGlobalCopies) {
						if (gc.dstSlot < fastTable->count && gc.srcSlot < fastTable->count) {
							const auto fl = fastTable->flags[gc.dstSlot];
							if (!(fl & MigotoCommandVmUtils::FastGlobalTable::kLocked) &&
								!(fl & MigotoCommandVmUtils::FastGlobalTable::kPersistent)) {
								const float copiedFloat = static_cast<float>(
									fastTable->values[gc.srcSlot].load(std::memory_order_relaxed));
								fastTable->values[gc.dstSlot].store(
									static_cast<double>(copiedFloat),
									std::memory_order_relaxed);
							}
						}
					}
					for (const auto &w : entry.writtenGlobals) {
						const auto fl = fastTable->flags[w.slot];
						if (!(fl & MigotoCommandVmUtils::FastGlobalTable::kLocked) &&
							!(fl & MigotoCommandVmUtils::FastGlobalTable::kPersistent))
							fastTable->values[w.slot].store(w.value, std::memory_order_relaxed);
					}
					if (!entry.writtenTimeGlobalSlots.empty()) {
						const double nowTime = static_cast<double>(
							MigotoCommandVmUtils::frameTiming.load(std::memory_order_relaxed).time);
						for (const size_t slot : entry.writtenTimeGlobalSlots) {
							if (slot < fastTable->count) {
								const auto fl = fastTable->flags[slot];
								if (!(fl & MigotoCommandVmUtils::FastGlobalTable::kLocked) &&
									!(fl & MigotoCommandVmUtils::FastGlobalTable::kPersistent))
									fastTable->values[slot].store(nowTime, std::memory_order_relaxed);
							}
						}
					}
					if (!entry.writtenShaderConstants.empty())
						MigotoCommandVmUtils::SetScopedGlobalsBatch(entry.writtenShaderConstants);
					if (!entry.writtenGlobalAliases.empty()) {
						// Do not blindly advance entry.aliasRevision to post-write Revision():
						// if a write mutates an alias also in readGlobalAliases (or another thread
						// mutates an alias concurrently), keeping the pre-write revision forces a
						// single re-validation on the next draw while unchanged writes stay zero-cost.
						for (const auto &wa : entry.writtenGlobalAliases) {
							if (wa.target.empty()) {
								gResourceAliases.RemoveNormalized(wa.normalizedName);
							} else {
								gResourceAliases.AddNormalized(wa.normalizedName, wa.target);
								if (wa.hasMatchFormat && snapshot)
									snapshot->SetMatchFormat(wa.normalizedName, wa.matchFormat);
							}
							if (list)
								DX12ForgetRecordingBufferSnapshot(list, wa.normalizedName, true);
						}
					}
				};
				auto replayCopyDescTargets = [&]() -> bool {
					if (entry.copyDescRt0Targets.empty())
						return true;
					ID3D12Device *dev = ensureDevice();
					if (!dev)
						return false;
					for (const auto &target : entry.copyDescRt0Targets) {
						ID3D12Resource *activatedRes = nullptr;
						if (!DX12ReplayCopyDescFromCallerRt0(
								dev, list, runtime, target.name, generation, &activatedRes) ||
							(target.expectedResource && activatedRes != target.expectedResource))
							return false;
					}
					return true;
				};
				if (!entry.hasEffect) {
					if (!replayCopyDescTargets()) {
						anyRebindFailed = true;
						++vi;
						continue;
					}
					replayEntryWrites();
					DX12_PROF_COUNT("Rm.IndependentDrawCacheHit");
					DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::IndependentHits>();
					if (matchedIndependentNoEffectOut)
						*matchedIndependentNoEffectOut = true;
					return false;
				}
				auto &cachedOut = entry.templateReplacement;
				cachedOut.drawSrvApplyState.ResetForDraw();
				cachedOut.geometryOnSrvFailure = true;
				lastRebindRootParam = UINT_MAX;
				bool rebindOk = true;
				for (auto &patch : cachedOut.drawSrvPatches) {
					if (!rebindPatch(patch)) {
						rebindOk = false;
						break;
					}
				}
				if (rebindOk) {
					for (auto &patchList : entry.ownedPatchLists) {
						for (auto &patch : *patchList) {
							if (!rebindPatch(patch)) {
								rebindOk = false;
								break;
							}
						}
						if (!rebindOk)
							break;
					}
				}
				if (rebindOk) {
					const UINT64 touchPresent = static_cast<UINT64>(
						static_cast<uint32_t>(DX12RuntimeState::GetPresentCount()));
					if (entry.LockTransientViewPins(touchPresent)) {
						if (!replayCopyDescTargets()) {
							entry.ClearTransientViewPins();
							anyRebindFailed = true;
							++vi;
							continue;
						}
						tlsIndependentCache.boundEntry = &entry;
						replayEntryWrites();
						DX12_PROF_COUNT("Rm.IndependentDrawCacheHit");
						DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::IndependentHits>();
						replacementOut = &cachedOut;
						return true;
					}
					// Texture view was evicted by VRAM LRU: drop only this stale variant.
					if (tlsIndependentCache.boundEntry == &entry)
						tlsIndependentCache.boundEntry = nullptr;
					variants.erase(variants.begin() + static_cast<std::ptrdiff_t>(vi));
					continue;
				}
				anyRebindFailed = true;
			}
			++vi;
			}
			if (hadVariants) {
				if (anyRebindFailed)
					DX12PerfDiag::indepCacheRebindFails.fetch_add(1, std::memory_order_relaxed);
				else if (!anyValid)
					DX12PerfDiag::indepCacheValidFails.fetch_add(1, std::memory_order_relaxed);
			}
		}
	}

	if (!ensureDevice())
		return false;
	static thread_local DX12IaHashState tlsIa;
	tlsIa.hasIndexBuffer = true;
	tlsIa.indexView = ib;
	tlsIa.indexHash = hash;
	tlsIa.vb0PreSkinProducerTag = runtime.ia.vb0PreSkinProducerTag;
	tlsIa.vertexBuffers.clear();
	for (UINT slot = 0; slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++slot) {
		if (runtime.ia.hasVertexBuffer[slot])
			tlsIa.vertexBuffers.push_back({slot, 0, runtime.ia.vertexBuffers[slot]});
	}
	tlsOutput.ResetForDraw();
	auto &output = tlsOutput;

	const uint32_t matchedHash = found->first;
	DX12CommandListExecutor executor(device, list, tlsIa, call, &output);
	bool skipDepRecording = false;
	if (existingBucket && existingBucket->variants.empty() && existingBucket->probeSkipRemaining > 0) {
		--existingBucket->probeSkipRemaining;
		skipDepRecording = true;
	}
	const bool observeDeps = fastTable && fastRevision != 0 && !skipDepRecording;
	if (observeDeps)
		executor.EnableIndependentCacheDepRecording();
	Bunny::DX12ResourceAliasStore::ScopedObserver aliasObserver(observeDeps);
	DX12TextureOverrideMatch match;
	match.config = selected->config;
	match.preRuntimeEffect = selected->preRuntimeEffect;
	match.postRuntimeEffect = selected->postRuntimeEffect;
	match.matchedHash = matchedHash;
	match.resourceHash = hash;
	executor.RunTextureOverride(match, 0, false);
	executor.PrepareOriginalDraw();
	output.geometryOnSrvFailure = true;
	const bool reloadMatches = DX12ModGetReloadGenerationFast() == generation;
	const bool hasEffect = reloadMatches && (executor.Changed() || ReplacementHasAnyEffect(output));
	if (hasEffect) {
		// When an independent `match_type = indexed_draw` character replacement handles the draw,
		// DX12DrawHookFlow returns early before ShaderOverride `CheckTextureOverride = ib` runs.
		// Execute any matching passive companion sections in `textureOverridesByHash[matchedHash]`
		// (e.g. dynamic UI character-presence probes setting `$menu = 1`) so their global writes
		// execute and are captured into `entry.writtenGlobals` for lock-free cache-hit replay.
		if (const auto hashBucket = snapshot->textureOverridesByHash.find(matchedHash);
			hashBucket != snapshot->textureOverridesByHash.end()) {
			for (const auto &extra : hashBucket->second) {
				if (!extra.config || extra.config == selected->config)
					continue;
				if (extra.config->handlingSkip || !extra.config->indexBufferResource.empty() ||
					!extra.config->vertexBufferResources.empty() || !extra.config->drawReplaceThisResource.empty())
					continue;
				if (!DX12ModTextureOverrideMatchesPreSkinIdentity(*extra.config, runtime.ia.vb0PreSkinProducerTag))
					continue;
				if (extra.config->hasMatchVb1Hash &&
					(!runtime.ia.hasVertexBuffer[1] ||
					 DX12CommandListRuntime::GetOrBuildCachedVertexViewHash(&mutableIa, 1) != extra.config->matchVb1Hash))
					continue;
				if (!TextureOverrideMatchesDrawContext(*extra.config, 0, call.IndexCount, call.InstanceCount,
						call.FirstVertex, call.FirstIndex, call.FirstInstance))
					continue;
				if (TextureOverrideDependsOnActivePreSkin(*extra.config) &&
					!isActivePreSkinSectionFast(extra.sectionId, *extra.config))
					continue;
				DX12TextureOverrideMatch extraMatch;
				extraMatch.config = extra.config;
				extraMatch.preRuntimeEffect = extra.preRuntimeEffect;
				extraMatch.postRuntimeEffect = extra.postRuntimeEffect;
				extraMatch.matchedHash = matchedHash;
				extraMatch.resourceHash = hash;
				executor.RunTextureOverride(extraMatch, 0, false);
			}
			executor.FlushAllSavedCallerSrvSlots();
		}
	}

	if (observeDeps && reloadMatches && fastTable && fastRevision != 0 &&
		DX12PipelineRetirementVersion() == retirementVersion &&
		!executor.IndependentCacheBlocked() &&
		output.uavIaBarriers.empty() &&
		output.postCommandLists.empty() &&
		!output.dynamicDrawPost &&
		output.queuedPostTextureOverrides.empty() &&
		output.gameShaders.empty() &&
		output.customElementRecords.empty() &&
		output.dispatches.empty() &&
		!output.gpuDrawGate &&
		!output.indirectDrawPreparationFailed &&
		!output.textureMatchCache &&
		!output.drawSrvApplyState.applied) {
		const auto *ftAfter = MigotoCommandVmUtils::GetThreadFastTable();
		const auto &deps = executor.GetIndependentCacheDeps();
		bool cacheable = ftAfter && ftAfter->revision == fastRevision &&
			deps.fastRevision == fastRevision &&
			!aliasObserver.observer.overflow;
		if (cacheable && !output.originalDraw.callerIniParams.empty())
			cacheable = false;
		if (cacheable) {
			for (const auto &draw : output.draws) {
				if (draw.indirect || draw.streamOutputOverride || !draw.callerIniParams.empty() ||
					(draw.iaOverride && !draw.iaOverride->uavIaBarriers.empty())) {
					cacheable = false;
					break;
				}
				for (const auto &auxView : draw.callerAuxSrvViews) {
					if (auxView && auxView->resource && !auxView->isFileTexture && !auxView->isPersistentRwTexture) {
						cacheable = false;
						break;
					}
				}
				if (!cacheable)
					break;
			}
		}
		auto patchesCacheable = [](const std::vector<DX12ModIaReplacement::DrawSrvTablePatch> &patches) {
			for (const auto &patch : patches) {
				if (patch.compute || patch.binding.rootParameterIndex >= MaxRootParameters || !patch.textureView)
					return false;
				if (patch.textureView->resource && !patch.textureView->isFileTexture && !patch.textureView->isPersistentRwTexture)
					return false;
			}
			return true;
		};
		if (cacheable && !patchesCacheable(output.drawSrvPatches))
			cacheable = false;
		if (cacheable && output.originalDraw.orderedSrvPatches &&
			!patchesCacheable(*output.originalDraw.orderedSrvPatches))
			cacheable = false;
		if (cacheable) {
			for (const auto &draw : output.draws) {
				if (draw.orderedSrvPatches && !patchesCacheable(*draw.orderedSrvPatches)) {
					cacheable = false;
					break;
				}
			}
		}
		if (cacheable) {
			if (tlsIndependentCache.entries.size() >= kMaxIndependentDrawCacheEntries) {
				tlsIndependentCache.boundEntry = nullptr;
				tlsIndependentCache.entries.clear();
			}
			IndependentDrawCacheEntry entry;
			entry.reloadGeneration = generation;
			entry.retirementVersion = retirementVersion;
			entry.vramEvictionVersion = vramEvictionVersion;
			entry.fastRevision = fastRevision;
			entry.aliasRevision = aliasRevision;
			entry.hasEffect = hasEffect;
			entry.readGlobals = deps.readGlobals;
			entry.writtenGlobals = deps.writtenGlobals;
			entry.writtenTimeGlobalSlots = deps.writtenTimeGlobalSlots;
			entry.writtenGlobalCopies = deps.writtenGlobalCopies;
			entry.readTimeCompares = deps.readTimeCompares;
			entry.readGlobalCompares = deps.readGlobalCompares;
			entry.readIniParams = deps.readIniParams;
			entry.writtenShaderConstants = deps.writtenShaderConstants;
			entry.readGlobalAliases = std::move(aliasObserver.observer.reads);
			entry.writtenGlobalAliases = std::move(aliasObserver.observer.writes);
			entry.copyDescRt0Targets = deps.copyDescRt0Targets;
			entry.readNamedDynamicResources = deps.readNamedDynamicResources;
			entry.readSrvProps.reserve(deps.readSrvProps.size());
			const auto rootSig = (!deps.readSrvProps.empty() && runtime.graphicsRootSignature)
				? DX12GetRootSignatureSummaryShared(runtime.graphicsRootSignature)
				: nullptr;
			for (const auto &prop : deps.readSrvProps) {
				const bool dup = std::any_of(entry.readSrvProps.begin(), entry.readSrvProps.end(),
					[&](const CachedSrvPropCheck &e) {
						return e.prop.stage == prop.stage && e.prop.slot == prop.slot &&
							e.prop.property == prop.property &&
							(e.prop.value == prop.value || (std::isnan(e.prop.value) && std::isnan(prop.value)));
					});
				if (dup)
					continue;
				CachedSrvPropCheck check{};
				check.prop = prop;
				const auto stage = static_cast<Bunny::CommandListShaderStage>(prop.stage);
				const auto resProp = static_cast<migoto::ResourceProperty>(prop.property);
				const float missingValue =
					(resProp == migoto::ResourceProperty::BindFlags || resProp == migoto::ResourceProperty::Identity)
					? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
				if (stage != Bunny::CommandListShaderStage::Compute) {
					if (!runtime.graphicsRootSignature) {
						if (prop.value == missingValue)
							continue;
					} else if (rootSig && rootSig->parsed) {
						const auto [visibility, denied] = DX12ShaderStageAccess(stage);
						if (denied && (rootSig->flags & denied)) {
							if (prop.value == missingValue)
								continue;
						} else {
							UINT matchedCount = 0;
							UINT matchedRp = UINT_MAX;
							UINT matchedOff = 0;
							bool matchedRootDesc = false;
							for (const auto &parameter : rootSig->parameters) {
								if (parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
									parameter.shaderVisibility != visibility)
									continue;
								if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
									if (parameter.shaderRegister == prop.slot && parameter.registerSpace == 0) {
										matchedRootDesc = true;
										++matchedCount;
									}
								} else if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
									for (const auto &range : parameter.ranges) {
										if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
											range.registerSpace != 0 ||
											prop.slot < range.baseShaderRegister)
											continue;
										if (range.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
											range.shaderVisibility != visibility)
											continue;
										const UINT rel = prop.slot - range.baseShaderRegister;
										if (range.numDescriptors != UINT_MAX && rel >= range.numDescriptors)
											continue;
										++matchedCount;
										matchedRp = parameter.rootParameterIndex;
										matchedOff = range.effectiveOffset + rel;
									}
								}
							}
							if (matchedCount == 0) {
								if (prop.value == missingValue)
									continue;
							} else if (matchedCount == 1 && !matchedRootDesc && matchedRp < MaxRootParameters) {
								check.rootParam = matchedRp;
								check.descriptorOffset = matchedOff;
								check.hasTableSlot = true;
							}
						}
					} else {
						UINT rp = UINT_MAX;
						UINT off = 0;
						if (DX12ResolveBoundGraphicsSrvTableSlot(list, &runtime, stage, prop.slot, &rp, &off)) {
							check.rootParam = rp;
							check.descriptorOffset = off;
							check.hasTableSlot = true;
						}
					}
				}
				entry.readSrvProps.push_back(check);
			}
			// Group properties targeting the same (rootParam, descriptorOffset) adjacent so cache hits
			// deduplicate native Texture2D SRV lookups across width/height/format checks.
			std::stable_sort(entry.readSrvProps.begin(), entry.readSrvProps.end(),
				[](const CachedSrvPropCheck &a, const CachedSrvPropCheck &b) {
					return std::tie(a.hasTableSlot, a.rootParam, a.descriptorOffset) <
						std::tie(b.hasTableSlot, b.rootParam, b.descriptorOffset);
				});
			// Immutable file textures never change dimensions within a reload generation;
			// only retain dynamic/non-file resource property checks (e.g. RFXGlow RT).
			for (const auto &prop : deps.readResourceProps) {
				const bool dup = std::any_of(entry.readResourceProps.begin(), entry.readResourceProps.end(),
					[&](const CachedResourcePropCheck &e) {
						return e.prop.name == prop.name && e.prop.iniNamespace == prop.iniNamespace &&
							e.prop.property == prop.property && e.prop.hasValue == prop.hasValue &&
							(!prop.hasValue || e.prop.value == prop.value ||
								(std::isnan(e.prop.value) && std::isnan(prop.value)));
					});
				if (dup)
					continue;
				std::shared_ptr<const DX12TextureView> view;
				const auto scopedName = prop.iniNamespace.empty()
					? prop.name
					: Bunny::MigotoCommandListParserText::ResolveResourceReference(prop.name, prop.iniNamespace);
				const bool isCapturedName = scopedName.find(L"<captured>") != std::wstring::npos;
				bool isAliased = false;
				if (!isCapturedName && gResourceAliases.HasAny()) {
					const std::wstring resolvedAlias = gResourceAliases.Resolve(scopedName);
					isAliased = (resolvedAlias != scopedName);
				}
				const bool isDynamicName = isCapturedName || isAliased;
				const bool isImmutableFileTex = !isDynamicName &&
					DX12DrawTextureCaptureUtils::ReadNamedView(device, list, nullptr, scopedName, view) ==
						DX12NamedTextureResult::Resolved &&
					view && view->resource && (view->isFileTexture || view->isPersistentRwTexture);
				if (isImmutableFileTex) {
					const bool aliasRecorded = std::any_of(entry.readGlobalAliases.begin(), entry.readGlobalAliases.end(),
						[&](const auto &ra) { return ra.query == scopedName; });
					if (!aliasRecorded)
						entry.readGlobalAliases.push_back({ scopedName, scopedName });
				} else {
					CachedResourcePropCheck resCheck{};
					resCheck.prop = prop;
					const auto resProp = static_cast<migoto::ResourceProperty>(prop.property);
					auto declIt = snapshot->resourceProperties.find(MigotoCommandVmUtils::ToLowerFast(scopedName));
					if (declIt == snapshot->resourceProperties.end() && !prop.iniNamespace.empty())
						declIt = snapshot->resourceProperties.find(MigotoCommandVmUtils::ToLowerFast(prop.name));
					if (declIt != snapshot->resourceProperties.end()) {
						resCheck.declaredName = declIt->second.name;
						resCheck.canUseFastView =
							resProp != migoto::ResourceProperty::MatchFormat &&
							resProp != migoto::ResourceProperty::SourceStride &&
							declIt->second.DeclaredProperty(resProp) == UINT32_MAX;
					}
					entry.readResourceProps.push_back(std::move(resCheck));
				}
			}
			std::stable_sort(entry.readResourceProps.begin(), entry.readResourceProps.end(),
				[](const CachedResourcePropCheck &a, const CachedResourcePropCheck &b) {
					return std::tie(a.prop.name, a.prop.iniNamespace) <
						std::tie(b.prop.name, b.prop.iniNamespace);
				});
			if (hasEffect) {
				entry.templateReplacement = output;
				entry.templateReplacement.drawSrvApplyState.ResetForDraw();
				// Give this cache entry private mutable copies of its orderedSrvPatches so cache hits
				// can rebind descriptor table handles in-place with zero copies/allocations.
				std::vector<std::pair<const void *, std::shared_ptr<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>>>> clonedLists;
				auto adoptPatchList = [&](std::shared_ptr<const std::vector<DX12ModIaReplacement::DrawSrvTablePatch>> &slot) {
					if (!slot || slot->empty())
						return;
					const void *srcKey = slot.get();
					for (const auto &p : clonedLists) {
						if (p.first == srcKey) {
							slot = p.second;
							return;
						}
					}
					auto own = std::make_shared<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>>(*slot);
					clonedLists.emplace_back(srcKey, own);
					entry.ownedPatchLists.push_back(own);
					slot = own;
				};
				adoptPatchList(entry.templateReplacement.originalDraw.orderedSrvPatches);
				for (auto &draw : entry.templateReplacement.draws)
					adoptPatchList(draw.orderedSrvPatches);
				if (output.outputOverride) {
					entry.hasDynamicRtTargets = true;
					if (output.outputOverride->rtResources[0]) {
						const auto desc = output.outputOverride->rtResources[0]->GetDesc();
						entry.outputRt0Width = desc.Width;
						entry.outputRt0Height = desc.Height;
						entry.outputMatchesRt0 = (desc.Width == cacheKey.rt0Width && desc.Height == cacheKey.rt0Height);
					}
				}
				auto trackRt0Sized = [&](ID3D12Resource *res) {
					if (!res)
						return;
					entry.hasDynamicRtTargets = true;
					for (const auto &existing : entry.trackedRt0SizedResources) {
						if (existing.resource == res)
							return;
					}
					const auto desc = res->GetDesc();
					if (desc.Width == cacheKey.rt0Width && desc.Height == cacheKey.rt0Height)
						entry.trackedRt0SizedResources.push_back({ res, desc.Width, desc.Height });
				};
				for (const auto &draw : output.draws) {
					if (draw.outputOverride) {
						entry.hasDynamicRtTargets = true;
						trackRt0Sized(draw.outputOverride->rtResources[0].Get());
					}
					if (draw.clearRenderTarget) {
						entry.hasDynamicRtTargets = true;
						trackRt0Sized(draw.clearRenderTarget->resource.Get());
					}
					if (draw.inlineCustomDraw) {
						for (const auto &[slotIdx, slotView] : draw.inlineCustomDraw->textureSlots) {
							(void)slotIdx;
							if (slotView && slotView->resource && !slotView->isFileTexture)
								trackRt0Sized(slotView->resource.Get());
						}
					}
				}
				if (entry.hasDynamicRtTargets)
					entry.dynamicRtPayloadVersion = dynamicRtPayloadVersion;
				// Demote cached texture views to weak_ptr so TLS draw cache entries never
				// pin VRAM textures against LRU auto-eviction across frames.
				for (size_t i = 0; i < entry.templateReplacement.drawSrvPatches.size(); ++i) {
					auto &tv = entry.templateReplacement.drawSrvPatches[i].textureView;
					if (tv) {
						entry.weakPatchViews.push_back({SIZE_MAX, i, tv});
						tv.reset();
					}
				}
				for (size_t li = 0; li < entry.ownedPatchLists.size(); ++li) {
					if (!entry.ownedPatchLists[li])
						continue;
					auto &listRef = *entry.ownedPatchLists[li];
					for (size_t pi = 0; pi < listRef.size(); ++pi) {
						auto &tv = listRef[pi].textureView;
						if (tv) {
							entry.weakPatchViews.push_back({li, pi, tv});
							tv.reset();
						}
					}
				}
				for (size_t di = 0; di < entry.templateReplacement.draws.size(); ++di) {
					auto &draw = entry.templateReplacement.draws[di];
					if (draw.inlineCustomDraw && !draw.inlineCustomDraw->textureSlots.empty()) {
						auto clonedOp = std::make_shared<DX12ModIaReplacement::DrawCall::InlineCustomDrawOp>(*draw.inlineCustomDraw);
						const size_t opIndex = entry.ownedInlineOps.size();
						for (size_t si = 0; si < clonedOp->textureSlots.size(); ++si) {
							auto &slotView = clonedOp->textureSlots[si].second;
							if (slotView) {
								entry.weakInlineViews.push_back({opIndex, si, slotView});
								slotView.reset();
							}
						}
						draw.inlineCustomDraw = clonedOp;
						entry.ownedInlineOps.push_back(std::move(clonedOp));
					}
					for (size_t si = 0; si < draw.callerAuxSrvViews.size(); ++si) {
						auto &auxView = draw.callerAuxSrvViews[si];
						if (auxView) {
							entry.weakAuxViews.push_back({di, si, auxView});
							auxView.reset();
						}
					}
				}
			}
			auto &bucket = tlsIndependentCache.entries[cacheKey];
			bucket.consecutiveBlocks = 0;
			bucket.probeSkipRemaining = 0;
			auto storedEntry = std::make_unique<IndependentDrawCacheEntry>(std::move(entry));
			if (bucket.variants.size() < IndependentDrawCacheBucket::kMaxVariants) {
				bucket.variants.push_back(std::move(storedEntry));
			} else {
				const size_t evictIdx = bucket.nextEvict++ & (IndependentDrawCacheBucket::kMaxVariants - 1);
				if (tlsIndependentCache.boundEntry == bucket.variants[evictIdx].get())
					tlsIndependentCache.boundEntry = nullptr;
				bucket.variants[evictIdx] = std::move(storedEntry);
			}
			DX12_PROF_COUNT("Rm.IndependentDrawCacheStore");
			DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::IndependentStores>();
		}
	} else {
		if (skipDepRecording) {
			DX12PerfDiag::indepCacheBlocked.fetch_add(1, std::memory_order_relaxed);
		} else if (executor.IndependentCacheBlocked()) {
			const UINT64 blkCount = DX12PerfDiag::indepCacheBlocked.fetch_add(1, std::memory_order_relaxed);
			const int bl = executor.GetIndependentCacheDeps().blockLine;
			UINT64 prevBl = 0;
			if (bl)
				prevBl = DX12PerfDiag::indepCacheLastBlockLine.exchange(static_cast<UINT64>(bl), std::memory_order_relaxed);
			if (static_cast<UINT64>(bl) != prevBl) {
				DX12PerfDiagSetIndepCacheBlockDetail(executor.GetIndependentCacheDeps().blockDetail);
			} else if (!executor.GetIndependentCacheDeps().blockDetail.empty() && (blkCount & 63u) == 0) {
				DX12PerfDiagSetIndepCacheBlockDetail(executor.GetIndependentCacheDeps().blockDetail);
			}
			if (fastTable && fastRevision != 0 &&
				(existingBucket || tlsIndependentCache.entries.size() < kMaxIndependentDrawCacheEntries)) {
				auto &blkBucket = existingBucket ? *existingBucket : tlsIndependentCache.entries[cacheKey];
				if (blkBucket.variants.empty()) {
					if (blkBucket.consecutiveBlocks < 8)
						++blkBucket.consecutiveBlocks;
					if (blkBucket.consecutiveBlocks >= 4)
						blkBucket.probeSkipRemaining = 63;
				}
			}
		} else {
			DX12PerfDiag::indepCacheOuterSkip.fetch_add(1, std::memory_order_relaxed);
			UINT64 mask = 0;
			if (output.hasPerDrawIaOverride) mask |= 1ull << 0;
			if (!output.uavIaBarriers.empty()) mask |= 1ull << 1;
			if (!output.postCommandLists.empty()) mask |= 1ull << 2;
			if (output.dynamicDrawPost) mask |= 1ull << 3;
			if (!output.queuedPostTextureOverrides.empty()) mask |= 1ull << 4;
			if (!output.gameShaders.empty()) mask |= 1ull << 5;
			if (!output.customElementRecords.empty()) mask |= 1ull << 6;
			if (!output.dispatches.empty()) mask |= 1ull << 7;
			if (output.gpuDrawGate) mask |= 1ull << 8;
			if (output.indirectDrawPreparationFailed) mask |= 1ull << 9;
			if (output.textureMatchCache) mask |= 1ull << 10;
			if (output.drawSrvApplyState.applied) mask |= 1ull << 11;
			if (!fastTable || fastRevision == 0) mask |= 1ull << 12;
			DX12PerfDiag::indepCacheLastSkipMask.store(mask, std::memory_order_relaxed);
		}
	}

	if (hasEffect) {
		replacementOut = &output;
		return true;
	}
	return false;
}

bool DX12ModPrepareIndependentIndexedDraw(ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const DrawCallParameters &call,
	DX12ModIaReplacement *&replacementOut)
{
	return DX12ModPrepareIndependentIndexedDraw(list, runtime, call, replacementOut, nullptr);
}

bool DX12ModPrepareAutoCheckDrawReplacement(ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const DrawCallParameters &call,
	DX12ModIaReplacement *replacement, DX12IaHashState *outIa)
{
	if (!list || !replacement ||
		!DX12HotPathState::autoCheckGraphicsActive.load(std::memory_order_relaxed) ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawMatch) ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawCommands))
		return false;
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto snapshot = CommandExecutionRuntimeSnapshotTlsRef();
	if (!snapshot || snapshot->autoCheckGraphicsSlots.empty())
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> queried;
	auto *device = runtime.device;
	if (!device) {
		queried.Attach(AcquireModDevice(list));
		device = queried.Get();
	}
	if (!device)
		return false;
	DX12IaHashState ia;
	if (runtime.ia.hasIndexBuffer) {
		ia.hasIndexBuffer = true;
		ia.indexView = runtime.ia.indexBuffer;
		ia.indexHash = DX12HashIaBufferContentView(
			ia.indexView.BufferLocation, ia.indexView.SizeInBytes, 0, ia.indexView.Format, 0);
	}
	for (UINT slot = 0; slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++slot) {
		if (!runtime.ia.hasVertexBuffer[slot])
			continue;
		const auto &vb = runtime.ia.vertexBuffers[slot];
		const uint32_t vbHash = DX12HashIaBufferContentView(
			vb.BufferLocation, vb.SizeInBytes, vb.StrideInBytes, 0, slot);
		ia.vertexBuffers.push_back({slot, vbHash, vb});
	}
	DrawCallParameters vmCall = call;
	DX12PsoShaderInfo shaders{};
	if (runtime.pipelineState && DX12GetPipelineStateShaderInfo(runtime.pipelineState, &shaders) && shaders.hasPS)
		vmCall.PixelShaderHash = shaders.ps;
	std::vector<DX12PendingResourceViewRequest> pendingResourceViews;
	DX12CommandListExecutor executor(device, list, ia, vmCall, replacement, &pendingResourceViews);
	executor.SetExecutionMode(true, true);
	executor.EnableGameShaderOverrides();
	executor.RunAutoCheckTextureSlots(false);
	executor.PrepareOriginalDraw();
	if (!pendingResourceViews.empty() && !DX12StageGates::Enabled(DX12StageGates::Gate::ModResourceViews))
		return false;
	const bool resourcesChanged = ApplyPendingResourceViewsForCommandList(
		device, list, ia, pendingResourceViews, replacement);
	if (resourcesChanged)
		executor.MarkExternalChange();
	if (outIa)
		*outIa = std::move(ia);
	return DX12ModGetReloadGenerationFast() == generation && (executor.Changed() || ReplacementHasAnyEffect(*replacement));
}

static uint8_t ShaderOverrideStageMaskForPso(const DX12PsoShaderInfo &shaderInfo, uint64_t shaderHash)
{
	if (!shaderHash)
		return uint8_t{ 0x1Fu };
	uint8_t mask = 0;
	if (shaderInfo.hasVS && shaderInfo.vs == shaderHash)
		mask |= (1u << 0);
	if (shaderInfo.extraGraphics) {
		if (shaderInfo.extraGraphics->hull.hash == shaderHash)
			mask |= (1u << 1);
		if (shaderInfo.extraGraphics->domain.hash == shaderHash)
			mask |= (1u << 2);
		if (shaderInfo.extraGraphics->geometry.hash == shaderHash)
			mask |= (1u << 3);
	}
	if (shaderInfo.hasPS && shaderInfo.ps == shaderHash)
		mask |= (1u << 4);
	return mask ? mask : uint8_t{ 0x1Fu };
}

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
	std::shared_ptr<const DX12ModIaReplacement> *generatedStaticReplacement)
{
	evaluatedDynamicCommands = false;
	if (!replacement)
		return false;
	if (generatedStaticReplacement)
		generatedStaticReplacement->reset();
	if (!commandList || !pipelineState || !hasActiveShaderOverrides)
		return false;

	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();

	const bool negativeCacheEnabled = ShaderOverrideNegativeCacheEnabled(
		allowDescriptorIndependentNegativeCache);
	DX12ShaderOverrideNegativeCacheKey negativeCacheKey = {};
	if (negativeCacheEnabled) {
		negativeCacheKey = MakeShaderOverrideNegativeCacheKey(
			pipelineState, iaState,
			call.VertexCount, call.IndexCount, call.InstanceCount,
			call.FirstVertex, call.FirstIndex, call.FirstInstance,
			decision.targetDrawMatchUsage);
		negativeCacheKey.explicitStages = decision.explicitStages;
		if (TryFindShaderOverrideNegativeCache(negativeCacheKey)) {
			return false;
		}
	}

	// Try the precompiled PSO plan first (zero-lock, zero-discovery).
	// Eliminates per-draw lock+lookup+copy for PSOs recorded after mod loading.
	DX12ShaderOverrideConfigView configView;
	std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> compiledSnapshot;
	std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> compiledPlanSnapshot;
	bool alwaysMiss = false;
	bool compiledPlanHit;
	if (const auto &plan = decision.boundShaderPlan) {
		compiledSnapshot = plan->configSnapshot;
		compiledPlanSnapshot = plan->compiledPlanSnapshot;
		alwaysMiss = compiledSnapshot->empty();
		compiledPlanHit = true;
	} else {
		compiledPlanHit = TryLoadCompiledPsoPlan(pipelineState, reloadGeneration,
			&compiledSnapshot, &compiledPlanSnapshot, &alwaysMiss);
	}
	if (compiledPlanHit && alwaysMiss)
		return false;
	if (compiledPlanHit) {
		configView.SetOwnedSnapshot(compiledSnapshot);
		if (configView.Get().empty())
			compiledPlanHit = false;
	}
	bool cached = compiledPlanHit;

	const bool fallbackPlanResolved = !compiledPlanHit;
	if (!compiledPlanHit) {
		// Fallback: legacy PSO config cache lookup (first draw after mod reload).
		std::vector<const Bunny::ShaderOverrideConfig*> configs;
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		cached = TryFindCachedShaderOverridesForPsoLocked(pipelineState, false, &configs);
		if (cached)
			CopyShaderOverrideConfigs(configs, configView.MutableFallbackSnapshot());
		ReleaseSRWLockShared(&gModLock);

		if (cached && configView.Get().empty())
			return false;

		if (!cached) {
			DX12AcquireShaderOverrideMatchLock(pipelineState);
			FindShaderOverridesForPsoLocked(pipelineState, false, &configs);
			CopyShaderOverrideConfigs(configs, configView.MutableFallbackSnapshot());
			ReleaseSRWLockExclusive(&gModLock);
		}
		if (configView.Get().empty())
			return false;
	}
	const std::vector<Bunny::ShaderOverrideConfig> &configSnapshot = configView.Get();
	if (fallbackPlanResolved) {
		BackfillCompiledPsoPlanFromFallback(
			pipelineState,
			reloadGeneration,
			configSnapshot);
	}
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawCommands))
		return false;

	ID3D12Device *device = AcquireModDeviceFast(commandList, cachedDevice);
	const bool deviceFromCache = (cachedDevice != nullptr);
	if (!device)
		return false;
	std::vector<DX12PendingResourceViewRequest> pendingResourceViews;
	DrawCallParameters vmCall = call;
	UINT64 psHash = 0;
	bool hasPs = false;
	const bool psoKnown = pipelineState &&
		DX12GetPipelineStatePsHashFast(pipelineState, &psHash, &hasPs);
	if (psoKnown && hasPs)
		vmCall.PixelShaderHash = psHash;
	DX12CommandListExecutor executor(
		device, commandList, iaState, vmCall,
		replacement, &pendingResourceViews,
		psoKnown ? std::optional<bool>(hasPs) : std::nullopt);
	executor.SetExecutionMode(true, true);
	executor.EnableGameShaderOverrides();
	executor.SetSkipDirectDescriptorTargets(skipDirectDescriptorTargets);
	executor.AdoptDirectDescriptorPrefilterCache();
	DX12PsoShaderInfo shaderInfo{};
	bool shaderInfoLoaded = false;
	auto getShaderInfo = [&]() -> const DX12PsoShaderInfo & {
		if (!shaderInfoLoaded) {
			shaderInfoLoaded = true;
			if (pipelineState)
				DX12GetPipelineStateShaderInfo(pipelineState, &shaderInfo);
		}
		return shaderInfo;
	};
	const auto &dynamic = configSnapshot.front().dynamicDrawMatch;
	if (dynamic) {
		for (const Bunny::ShaderOverrideConfig &config : configSnapshot) {
			for (const std::wstring &list : config.commandLists.post)
				replacement->AddPostCommandList(list);
		}
		replacement->dynamicDrawPost = dynamic;
		executor.RunDynamicDrawPhase(*dynamic, false);
	} else if (compiledPlanSnapshot && !compiledPlanSnapshot->empty()) {
		executor.CollectDescriptorCheckTargetsFromCompiledPlans(
			*compiledPlanSnapshot);
		if (!executor.mDescriptorTargetScratch.empty()) {
			executor.PrimeDescriptorTextureOverrideCacheForTargets(
				&executor.mDescriptorTargetScratch);
		}
		DX12_PROF_STAGE_SCOPE(DrawPrepareRunCompiledPlans);
		uint8_t abortedStageMask = 0;
		for (size_t idx = 0; idx < compiledPlanSnapshot->size(); ++idx) {
			const DX12CompiledShaderOverridePlan &plan = (*compiledPlanSnapshot)[idx];
			const uint64_t hash = plan.shaderHash ? plan.shaderHash :
				(idx < configSnapshot.size() ? configSnapshot[idx].hash : 0);
			const uint8_t stageMask = plan.explicitStageMask ? plan.explicitStageMask :
				ShaderOverrideStageMaskForPso(getShaderInfo(), hash);
			if (abortedStageMask != 0 && stageMask != 0 && (stageMask & ~abortedStageMask) == 0) {
				for (const std::wstring &list : plan.postCommandLists)
					replacement->AddPostCommandList(list);
				continue;
			}
			if (!executor.RunCompiledShaderOverridePlan(plan))
				abortedStageMask |= stageMask;
		}
	} else {
		DX12_PROF_STAGE_SCOPE(DrawPrepareRunFallbackPlans);
		uint8_t abortedStageMask = 0;
		for (const Bunny::ShaderOverrideConfig &config : configSnapshot) {
			const uint8_t stageMask = config.explicitStageMask ? config.explicitStageMask :
				ShaderOverrideStageMaskForPso(getShaderInfo(), config.hash);
			if (abortedStageMask != 0 && stageMask != 0 && (stageMask & ~abortedStageMask) == 0) {
				for (const std::wstring &list : config.commandLists.post)
					replacement->AddPostCommandList(list);
				continue;
			}
			if (!executor.RunShaderOverride(config))
				abortedStageMask |= stageMask;
		}
	}
	bool hasDepthFilter = false;
	for (const Bunny::ShaderOverrideConfig &config : configSnapshot) {
		if (config.depthFilter != Bunny::ShaderDepthFilter::None) {
			hasDepthFilter = true;
			break;
		}
	}
	if (hasDepthFilter) {
		executor.observedDynamicCommandState = true;
		const auto *runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList);
		const bool depthActive = runtimeState && runtimeState->hasDepthStencilBound;
		uint8_t revertStageMask = 0;
		for (const Bunny::ShaderOverrideConfig &config : configSnapshot) {
			if ((config.depthFilter == Bunny::ShaderDepthFilter::DepthActive && !depthActive) ||
				(config.depthFilter == Bunny::ShaderDepthFilter::DepthInactive && depthActive)) {
				revertStageMask |= ShaderOverrideStageMaskForPso(getShaderInfo(), config.hash);
			}
		}
		if (revertStageMask != 0 && runtimeState && runtimeState->boundReplacement) {
			uint8_t replacedMask = 0;
			for (size_t s = 0; s < DX12GraphicsShaderFields.size(); ++s) {
				if (runtimeState->boundReplacement->shaders[s] &&
					!runtimeState->boundReplacement->shaders[s]->bytes.empty())
					replacedMask |= static_cast<uint8_t>(1u << s);
			}
			const uint8_t effectiveRevert = replacedMask & revertStageMask;
			if (effectiveRevert != 0) {
				if ((replacedMask & ~effectiveRevert) == 0 && !executor.HasOriginalCallerPipelineWork())
					replacement->useOriginalPipeline = true;
				else
					executor.SetDepthFilterRevertStageMask(effectiveRevert);
			}
		}
	}
	if (!replacement->skip && DX12HotPathState::autoCheckGraphicsActive.load(std::memory_order_relaxed)) {
		executor.observedDynamicCommandState = true;
		executor.RunAutoCheckTextureSlots(false);
	}
	executor.PrepareOriginalDraw();
	if (!pendingResourceViews.empty() && !DX12StageGates::Enabled(DX12StageGates::Gate::ModResourceViews)) {
		evaluatedDynamicCommands = executor.observedDynamicCommandState;
		if (!deviceFromCache)
			device->Release();
		return false;
	}
	const bool resourcesChanged = ApplyPendingResourceViewsForCommandList(
		device, commandList, iaState, pendingResourceViews, replacement);
	if (resourcesChanged)
		executor.MarkExternalChange();
	evaluatedDynamicCommands = executor.observedDynamicCommandState;
	const bool changed = executor.Changed() || ReplacementHasAnyEffect(*replacement);
	if (!deviceFromCache)
		device->Release();

	if (!skipDirectDescriptorTargets &&
		!decision.targetPlanHasDescriptorTargets &&
		!decision.targetPlanHasIaTargets &&
		ReplacementIsStaticTemplateCandidate(
			executor,
			pendingResourceViews,
			*replacement)) {
		if (!decision.boundShaderPlan)
			StoreStaticReplacementForPso(pipelineState, reloadGeneration, *replacement);
		if (generatedStaticReplacement) {
			*generatedStaticReplacement =
				std::make_shared<const DX12ModIaReplacement>(*replacement);
		}
	}

	const bool negativeCacheStoreSafe = negativeCacheEnabled && !changed &&
		!skipDirectDescriptorTargets &&
		pendingResourceViews.empty() && !executor.observedDescriptorTarget &&
		!executor.observedDynamicCommandState;
	if (negativeCacheStoreSafe)
		StoreShaderOverrideNegativeCache(negativeCacheKey);

	return changed;
}


void DX12ModRunPostShaderOverrideReplacement(
	ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState,
	const DX12IaHashState &iaState,
	const DrawCallParameters &call,
	DX12ModIaReplacement *replacement)
{
	if (!replacement || !commandList || !pipelineState ||
		(!DX12ModHasActiveShaderOverrides() && !DX12ModHasActiveTextureOverrides()) ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawPost))
		return;
	if (!replacement->HasPostDrawCommands() &&
	    replacement->queuedPostTextureOverrides.empty())
		return;

	ID3D12Device *device = AcquireModDevice(commandList);
	if (!device)
		return;

	std::vector<DX12PendingResourceViewRequest> pendingResourceViews;
	DX12CommandListExecutor executor(
		device, commandList, iaState, call,
		replacement, &pendingResourceViews);
	executor.SetExecutionMode(true, true);
	executor.EnableGameShaderOverrides();
	if (replacement->dynamicDrawPost && replacement->dynamicDrawPost->hasPost)
		executor.RunDynamicDrawPhase(*replacement->dynamicDrawPost, true);
	for (const std::wstring &list : replacement->postCommandLists)
		executor.RunCommandListLinks(Bunny::CommandListLinks{ {}, { list }, {} }, true);
	for (const DX12ModIaReplacement::QueuedTextureOverridePost &queued :
	     replacement->queuedPostTextureOverrides)
		executor.RunQueuedPostTextureOverride(queued);
	executor.PrepareOriginalDraw();
	const bool resourcesChanged = ApplyPendingResourceViewsForCommandList(
		device, commandList, iaState, pendingResourceViews, replacement);
	if (resourcesChanged)
		executor.MarkExternalChange();
	device->Release();
}


bool ShaderOverrideHasSkipLocked(uint64_t hash)
{
	auto it = gShaderOverrides.find(hash);
	return it != gShaderOverrides.end() && it->second.handlingSkip;
}


bool ShaderBytecodeHasSkipLocked(const D3D12_SHADER_BYTECODE &bytecode)
{
	if (!bytecode.pShaderBytecode || !bytecode.BytecodeLength)
		return false;
	return ShaderOverrideHasSkipLocked(
		DX12ModHashShaderBytecode(bytecode.pShaderBytecode, bytecode.BytecodeLength));
}



void UpdateStoredPsoSkipLocked(DX12StoredPso *record)
{
	if (!record || record->skipGeneration == gReloadGeneration)
		return;

	record->skipDraw = false;
	record->skipDispatch = false;
	if (record->kind == DX12PsoKind::Compute) {
		record->skipDispatch = ShaderBytecodeHasSkipLocked(record->computeDesc.CS);
	} else {
		record->skipDraw = std::any_of(DX12GraphicsShaderFields.begin(), DX12GraphicsShaderFields.end(),
			[&](const auto &field) { return ShaderBytecodeHasSkipLocked(record->graphicsDesc.*field.bytecode); });
	}
	record->skipGeneration = gReloadGeneration;
}


bool DX12ModGetPipelineStateSkipFlags(
	ID3D12PipelineState *pipelineState,
	const DX12PsoShaderInfo *shaderInfo,
	bool *skipDraw,
	bool *skipDispatch)
{
	if (skipDraw)
		*skipDraw = false;
	if (skipDispatch)
		*skipDispatch = false;
	if (!pipelineState || !DX12ModHasActiveShaderOverrides())
		return false;

	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto record = gPsoRecords.find(pipelineState);
	if (record != gPsoRecords.end()) {
		if (record->second.skipGeneration == gReloadGeneration) {
			if (skipDraw)
				*skipDraw = record->second.skipDraw;
			if (skipDispatch)
				*skipDispatch = record->second.skipDispatch;
			ReleaseSRWLockShared(&gModLock);
			return true;
		}
	}
	ReleaseSRWLockShared(&gModLock);

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	record = gPsoRecords.find(pipelineState);
	if (record != gPsoRecords.end()) {
		UpdateStoredPsoSkipLocked(&record->second);
		if (skipDraw)
			*skipDraw = record->second.skipDraw;
		if (skipDispatch)
			*skipDispatch = record->second.skipDispatch;
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	ReleaseSRWLockExclusive(&gModLock);

	DX12PsoShaderInfo queriedInfo = {};
	if (!shaderInfo) {
		if (!DX12GetPipelineStateShaderInfo(pipelineState, &queriedInfo))
			return false;
		shaderInfo = &queriedInfo;
	}

	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (skipDispatch)
		*skipDispatch = shaderInfo->hasCS && ShaderOverrideHasSkipLocked(shaderInfo->cs);
	if (skipDraw) {
		shaderInfo->VisitGraphics([&](const char *, UINT64 hash, const std::string &) {
			*skipDraw = *skipDraw || ShaderOverrideHasSkipLocked(hash);
		});
	}
	ReleaseSRWLockShared(&gModLock);
	return true;
}


UINT64 DX12ModGetReloadGeneration()
{
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	UINT64 generation = gReloadGeneration;
	ReleaseSRWLockShared(&gModLock);
	return generation;
}


UINT64 DX12ModGetReloadGenerationFast()
{
	// gReloadGeneration is volatile; an aligned 64-bit load is atomic on x64.
	// This runs on every Draw/Dispatch resident fast-reject, so avoid the
	// LOCK CMPXCHG that a read-modify-write helper would cost.
	return gReloadGeneration;
}


UINT64 DX12ModGetShaderFixGenerationFast()
{
	return gShaderFixGeneration;
}


void DX12ModRecordGraphicsPipelineState(
	ID3D12Device *device, ID3D12PipelineState *pipelineState,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc)
{
	DX12ModRecordGraphicsPipelineState(device, pipelineState, desc, {});
}

void DX12ModRecordGraphicsPipelineState(ID3D12Device *device, ID3D12PipelineState *pipelineState,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, std::shared_ptr<const DX12GraphicsStreamState> stream)
{
	if (!device || !pipelineState || !desc)
		return;

	DX12StoredPso record;
	record.kind = DX12PsoKind::Graphics;
	record.stream = std::move(stream);
	record.device = device;
	record.device->AddRef();
	DeepCopyGraphicsDesc(desc, &record);

	DX12StoredPso previous;
	DX12AcquireShaderOverrideMatchLock(pipelineState);
	DX12DetachPipelineRecordLocked(pipelineState, previous);

	// Eagerly compile PSO configuration and store the precompiled plan.
	// Eliminates per-draw lock+lookup+copy for subsequent draws.
	if (DX12ModHasActiveShaderOverrides() && DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawMatch)) {
		std::vector<const Bunny::ShaderOverrideConfig*> configs;
		FindShaderOverridesForPsoLocked(pipelineState, false, &configs);
		std::vector<Bunny::ShaderOverrideConfig> snapshot;
		CopyShaderOverrideConfigs(configs, &snapshot);
		bool drawDirectHasNonTextureEffect = false;
		DX12IaHashTargetPlan drawDirectTargetPlan =
			DX12ShaderOverrideIaTargetPlanUtils::BuildDrawPlanLocked(
				snapshot,
				false,
				&drawDirectHasNonTextureEffect);
		DX12IaHashTargetPlan drawTargetPlan = drawDirectTargetPlan;
		DX12DrawMatchUsage drawMatchUsage = BuildDrawMatchUsageLocked(snapshot);
		DX12DrawMatchUsage directDrawMatchUsage = drawMatchUsage;
		const bool drawDirectTextureChecksOnly = !drawDirectHasNonTextureEffect &&
			(snapshot.empty() || !snapshot.front().dynamicDrawMatch);
		StoreCompiledPsoPlan(
			pipelineState,
			gReloadGeneration,
			snapshot,
			&drawTargetPlan,
			&drawDirectTargetPlan,
			&drawMatchUsage,
			&directDrawMatchUsage,
			&drawDirectTextureChecksOnly);
	}

	gPsoRecords[pipelineState] = std::move(record);
	ReleaseSRWLockExclusive(&gModLock);
	ReleaseStoredPso(&previous);
}


void DX12ModRecordComputePipelineState(
	ID3D12Device *device, ID3D12PipelineState *pipelineState,
	const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc)
{
	if (!device || !pipelineState || !desc)
		return;

	DX12StoredPso record;
	record.kind = DX12PsoKind::Compute;
	record.device = device;
	record.device->AddRef();
	DeepCopyComputeDesc(desc, &record);

	DX12StoredPso previous;
	DX12AcquireShaderOverrideMatchLock(pipelineState);
	DX12DetachPipelineRecordLocked(pipelineState, previous);

	// Eagerly compile configuration for compute pipelines as well.
	if (DX12ModHasActiveShaderOverrides() && DX12StageGates::Enabled(DX12StageGates::Gate::ModDispatch)) {
		std::vector<const Bunny::ShaderOverrideConfig*> configs;
		FindShaderOverridesForPsoLocked(pipelineState, true, &configs);
		std::vector<Bunny::ShaderOverrideConfig> snapshot;
		CopyShaderOverrideConfigs(configs, &snapshot);
		StoreCompiledPsoPlan(
			pipelineState,
			gReloadGeneration,
			snapshot,
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			nullptr);
	}

	gPsoRecords[pipelineState] = std::move(record);
	ReleaseSRWLockExclusive(&gModLock);
	ReleaseStoredPso(&previous);
}


static DX12ShaderFixFile ShaderFixFileLocked(const D3D12_SHADER_BYTECODE &source, size_t stage,
	const DX12FixedShaderStages *previous)
{
	if (!source.pShaderBytecode || !source.BytecodeLength)
		return {};
	const auto hash = DX12ModHashShaderBytecode(source.pShaderBytecode, source.BytecodeLength);
	DX12ShaderFixFile file;
	file.hash = hash;
	file.regexPatch = DX12ShaderRegexPatchLocked(hash);
	const auto override = gShaderOverrides.find(hash);
	if (!gShaderFixIndex.directory.empty() && (gShaderFixIndex.hashes[stage].contains(hash) ||
			gShaderFixIndex.scanError || override != gShaderOverrides.end())) {
		wchar_t name[24];
		swprintf_s(name, L"%016llx-%ls", static_cast<unsigned long long>(hash), DX12ShaderFixIndex::StageName(stage));
		file.stem = (gShaderFixIndex.directory / name).wstring();
		if (override != gShaderOverrides.end())
			file.model = override->second.model;
		if (previous)
			file.previous = (*previous)[stage];
	}
	return file;
}

static void SetCallerLayoutValues(std::vector<D3D12_INPUT_ELEMENT_DESC> &elements,
	const DX12CallerInputLayout &layout)
{
	for (size_t i = 0; i < layout.size(); ++i) {
		elements[i].Format = layout[i].first;
		elements[i].AlignedByteOffset = layout[i].second;
	}
}

static bool BuildCallerInputLayout(const DX12StoredPso &source, const DX12CallerInputLayout &active,
	const std::vector<migoto::InputLayoutElementOverride> &pending, DX12CallerInputLayout &next)
{
	auto elements = source.inputElements;
	if (!active.empty()) {
		if (active.size() != elements.size())
			return false;
		SetCallerLayoutValues(elements, active);
	}
	for (size_t i = 0; i < elements.size(); ++i)
		elements[i].SemanticName = source.inputSemantics[i].c_str();
	if (migoto::ApplyInputLayoutOverrides(elements, pending) != migoto::InputLayoutResult::Matched)
		return false;
	const bool original = std::equal(elements.begin(), elements.end(), source.inputElements.begin(),
		[](const auto &a, const auto &b) { return a.Format == b.Format && a.AlignedByteOffset == b.AlignedByteOffset; });
	if (!original) {
		next.reserve(elements.size());
		for (const auto &element : elements)
			next.emplace_back(element.Format, element.AlignedByteOffset);
	}
	return true;
}

void DX12CommandListExecutor::SetGameVertexBuffer(UINT slot, std::optional<DX12ComputeBufferSnapshot> snapshot, UINT &invalidSlots)
{
	using Binding = DX12ModIaReplacement::GameVertexBinding;
	auto found = std::ranges::find(mGameVertexBuffers, slot, &Binding::slot);
	auto &binding = found == mGameVertexBuffers.end() ? mGameVertexBuffers.emplace_back() : *found;
	binding = { slot };
	const UINT bit = 1u << slot;
	if (!snapshot) {
		invalidSlots |= bit;
		return;
	}
	invalidSlots &= ~bit;
	if (snapshot->resource) {
		binding.resource = std::move(snapshot->resource);
		binding.view = { binding.resource->GetGPUVirtualAddress(), static_cast<UINT>(snapshot->byteWidth), snapshot->stride };
		binding.readState = snapshot->immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : snapshot->readState;
	}
}

// Named sections keep private locals across their pre/post calls during one invocation.
class DrawCommandFrames {
public:
	explicit DrawCommandFrames(const MigotoCommandVmUtils::State &caller, bool isolateLocals = false)
		: caller(caller), isolateLocals(isolateLocals) {}

	Bunny::CommandListExecution &operator()(const Bunny::PhasedCommandList &body) const
	{
		auto [it, inserted] = frames.try_emplace(&body);
		if (inserted) {
			it->second.vm = caller;
			it->second.vm.branches.clear(); // Branch frames belong to the caller, never to the child.
			if (isolateLocals)
				it->second.vm.ClearLocalScopes();
			it->second.vm.PushLocalScope();
		}
		return it->second;
	}

	void SavePostLocals(const Bunny::DynamicShaderDrawMatch &match,
		Bunny::TextureOverridePostLocalsMap &&savedToLocals,
		std::shared_ptr<const Bunny::DynamicShaderDrawMatch> &postMatch) const
	{
		std::shared_ptr<Bunny::DynamicShaderDrawMatch> saved;
		for (size_t i = 0; i < match.postLocals.size(); ++i) {
			const auto it = frames.find(match.postLocals[i].body);
			if (it == frames.end())
				continue;
			auto &frame = it->second;
			// A child abort may leave a branch open above the section's scope.
			auto &section = frame.vm.localScopes[caller.localScopes.size()];
			if (section.empty() && frame.branchLocals.empty())
				continue;
			if (!saved)
				saved = std::make_shared<Bunny::DynamicShaderDrawMatch>(match);
			auto &locals = saved->postLocals[i];
			if (!section.empty()) {
				locals.section.emplace(std::move(section));
				frame.vm.InvalidateLocalScopeBloom(caller.localScopes.size());
			}
			locals.branches = std::move(frame.branchLocals);
		}
		bool hasAnyToLocals = false;
		for (const auto &[cfg, entries] : savedToLocals) {
			for (const auto &entry : entries) {
				if (!entry.empty()) {
					hasAnyToLocals = true;
					break;
				}
			}
			if (hasAnyToLocals)
				break;
		}
		if (hasAnyToLocals) {
			if (!saved)
				saved = std::make_shared<Bunny::DynamicShaderDrawMatch>(match);
			saved->textureOverridePostLocals = std::move(savedToLocals);
		}
		if (saved)
			postMatch = std::move(saved);
	}

	void RestorePostLocals(const Bunny::DynamicShaderDrawMatch &match) const
	{
		for (const auto &locals : match.postLocals) {
			if (!locals.section && locals.branches.empty())
				continue;
			auto &frame = (*this)(*locals.body);
			if (locals.section) {
				frame.vm.localScopes.back() = *locals.section;
				frame.vm.InvalidateLocalScopeBloom(frame.vm.localScopes.size() - 1);
			}
			frame.branchLocals = locals.branches;
		}
	}

private:
	const MigotoCommandVmUtils::State &caller;
	bool isolateLocals;
	mutable std::unordered_map<const Bunny::PhasedCommandList *, Bunny::CommandListExecution> frames;
};

void DX12CommandListExecutor::RunDynamicDrawPhase(const Bunny::DynamicShaderDrawMatch &match, bool post)
{
	observedDynamicCommandState = true;
	BoolScope suppressQueuedPost(&mSuppressQueuedTextureOverridePost, true);
	// A native draw can return after Constants has published new globals but
	// before the fast generation changes. Never restore the old frame there.
	if (match.generation != mReloadGeneration || !DX12CommandPhaseCurrent(match.generation))
		return;
	const auto &snapshot = GetTextureOverrideRuntimeSnapshot();
	const auto *limits = snapshot ? snapshot->frameLimits.get() : nullptr;
	const DrawCommandFrames frameFor(mVm);
	if (post && !match.postLocals.empty())
		frameFor.RestorePostLocals(match);
	Bunny::TextureOverridePostLocalsMap savedToLocals;
	std::unordered_map<const Bunny::TextureOverrideConfig *, size_t> toLocalCursors;
	PointerScope<Bunny::TextureOverridePostLocalsMap> writeToLocalsScope(
		&mDynamicTextureOverridePostLocalsWrite, post ? nullptr : &savedToLocals);
	PointerScope<const Bunny::TextureOverridePostLocalsMap> readToLocalsScope(
		&mDynamicTextureOverridePostLocalsRead,
		(post && !match.textureOverridePostLocals.empty()) ? &match.textureOverridePostLocals : nullptr);
	PointerScope<std::unordered_map<const Bunny::TextureOverrideConfig *, size_t>> cursorToLocalsScope(
		&mDynamicTextureOverridePostLocalCursors,
		(post && !match.textureOverridePostLocals.empty()) ? &toLocalCursors : nullptr);
	const auto apply = [&](auto &vm, const Bunny::CommandListAction &action) -> bool {
		if (ApplyDx12CommandVmAction(vm, action, false, limits))
			return true;
		std::swap(mVm, vm);
		bool completed = true;
		if (!ApplyVmAction(action, post, post))
			completed = ApplyDrawAction(action, 0, post, nullptr, nullptr, 0, post);
		std::swap(mVm, vm);
		return completed;
	};
	const auto child = [&](const Bunny::CommandListAction &action, bool inheritedPost, const auto &run, auto &caller) {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, inheritedPost, run, caller);
		const auto config = SnapshotCommandListConfig(action.commandList);
		if (!config)
			return true;
		if (config->frameLimit && !config->frameLimit->Enter()) {
			caller.computeDispatchSucceeded = false;
			return true;
		}
		const auto elements = gCustomShaderElementSnapshot.load(std::memory_order_acquire);
		if (elements) {
			const auto spec = elements->find(config->section);
			if (spec != elements->end()) {
				if (spec->second.IsComputeOnly()) {
					std::swap(mVm, caller);
					bool completed = true;
					RunCustomCompute(*config, false, &completed);
					std::swap(mVm, caller);
					return completed;
				}
				const bool inlineHasOutputStages = spec->second.hasStage[0] &&
					((spec->second.hasStage[4] && _wcsicmp(spec->second.stageFiles[4].c_str(), L"null") != 0) ||
					 spec->second.depthEnable.value_or(false) || spec->second.stencilEnable.value_or(false));
				if (spec->second.inlineGraphics && inlineHasOutputStages) {
					std::swap(mVm, caller);
					const bool recorded = RecordInlineGraphicsElement(*config, spec->second);
					std::swap(mVm, caller);
					if (recorded)
						return true;
				}
				if (!spec->second.callerGraphics) {
					if (spec->second.gameDrawBody) {
						std::swap(mVm, caller);
						const bool completed = PrepareGameShader(spec->second);
						std::swap(mVm, caller);
						return completed;
					}
					if (spec->second.hasInvalidIaSlot)
						return true;
				}
			}
		}
		const CallerGraphicsScope scope(
			mCallerGraphicsStates, mDynamicBlendFactor, mDynamicBlendFactorMask, config->section);
		return run(false) && run(true);
	};
	unsigned stopped = 0;
	for (const auto &root : match.roots) {
		const unsigned reachable = root.stages & ~stopped;
		if (reachable && !Bunny::RunPhasedCommandList(match.program->lists, root.section, post, frameFor,
			[](const auto &) { return true; }, apply, 0, child))
			stopped |= reachable;
	}
	if (!post && mReplacement && (!match.postLocals.empty() || !savedToLocals.empty()))
		frameFor.SavePostLocals(match, std::move(savedToLocals), mReplacement->dynamicDrawPost);
}

static void AssignGameShaderVariable(const Bunny::GameShaderDrawBody &body,
	MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action)
{
	using Vm = MigotoCommandVmUtils;
	const auto target = body.assignments.find(&action);
	if (target == body.assignments.end())
		return;
	auto context = vm.Context(action.iniNamespace);
	auto *local = Vm::FindLocal(context, action.key);
	if (!local && target->second.empty())
		return;
	context.requireDeclaredVariables = true;
	Vm::ExpressionParser parser(action.value, context, Vm::ExpressionParser::Mode::Validated);
	const float value = parser.Parse();
	if (!parser.ok)
		return;
	if (local)
		*local = value;
	else
		Vm::SetScopedGlobal({}, target->second, value, true, parser.BoundPools()); // Already resolved at load time.
}

bool DX12CommandListExecutor::PrepareGameShader(const Bunny::DX12CustomShaderElementSpec &spec)
{
	FlushInputLayout();
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(mCommandList);
	if (!runtime || !runtime->GamePipeline() || !mDevice)
		return true;
	if (spec.hasTopology && (runtime->ia.primitiveTopology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ||
		runtime->ia.topologyGeneration != mReloadGeneration))
		return true;
	const auto resolved = DX12ResolveCallerGraphicsPipelineFull(runtime->GamePipeline(), runtime->boundReplacement.get(),
		{ &spec }, mActiveLayout, nullptr, mReloadGeneration);
	if (!resolved.pipeline)
		return true;
	using Kind = Bunny::CommandListActionKind;
	DX12ModIaReplacement::GameShaderInvocation invocation;
	std::optional<DX12ComputeBufferSnapshot> indexBuffer;
	UINT invalidVertexSlots = 0;
	if (spec.hasTopology)
		invocation.topology = Bunny::DX12CustomShaderPipelineAssembler::TopologyForBind(spec.topology, spec.patchControlPoints);
	const auto &body = *spec.gameDrawBody;
	const auto apply = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) {
		if (action.kind == Kind::VariableAssignment) {
			AssignGameShaderVariable(body, vm, action);
		} else if (action.kind == Kind::LocalVariableAssignment || action.kind == Kind::SetCommandListProxy ||
			action.kind == Kind::SetFilterReference) {
			ApplyDx12CommandVmAction(vm, action, false);
		} else if (action.kind == Kind::SignalPreset && action.presetCommand) {
			invocation.presets.push_back(action.presetCommand);
		} else if (action.kind == Kind::SetIndexBuffer || action.kind == Kind::SetVertexBuffer) {
			auto captured = DX12CaptureGameIaBuffer(mDevice, mCommandList, mComputeSession.get(), mReloadGeneration, action);
			if (action.preserveIaOnNull && captured && !captured->resource)
				return;
			if (action.kind == Kind::SetIndexBuffer)
				indexBuffer = std::move(captured).value_or(DX12ComputeBufferSnapshot{});
			else
				SetGameVertexBuffer(action.target.slot, std::move(captured), invalidVertexSlots);
		} else if (action.kind == Kind::Draw || action.kind == Kind::DrawIndexed || Bunny::IsAutomaticDraw(action.kind)) {
			DX12ModIaReplacement::GameShaderDraw draw;
			observedDynamicCommandState |= !action.drawExpressions.empty() || Bunny::IsAutomaticDraw(action.kind);
			if (invalidVertexSlots || !ResolveDx12Draw(vm, action, draw) || (!draw.autoCount && !draw.count))
				return;
			if (!draw.explicitInstances) {
				draw.instanceCount = draw.autoCount ? vm.call.InstanceCount : 1;
				draw.firstInstance = draw.autoCount ? vm.call.FirstInstance : 0;
			}
			if (!draw.instanceCount)
				return;
			draw.vertexBuffers = mGameVertexBuffers;
			if (draw.indexed && indexBuffer) {
				if (!indexBuffer->resource)
					return;
				draw.indexResource = indexBuffer->resource;
				draw.indexView = {draw.indexResource->GetGPUVirtualAddress(), static_cast<UINT>(indexBuffer->byteWidth), indexBuffer->format};
			}
			draw.explicitInstances = true;
			draw.callerPipeline = resolved.pipeline;
			draw.callerRootSignature = resolved.rootSignature;
			draw.iniParamsRootParam = resolved.iniParamsRootParam;
			draw.iniParamsTableSlot = resolved.iniParamsTableSlot;
			draw.auxSrvRootParam = resolved.auxSrvRootParam;
			draw.auxSrvCount = resolved.auxSrvCount;
			draw.iniParamsIsBuffer = resolved.iniParamsIsBuffer;
			draw.iniParamsIsRootCbv = resolved.iniParamsIsRootCbv;
			draw.hasSamplerTableOverride = resolved.hasSamplerTableOverride;
			draw.samplerOverrideMode = resolved.samplerOverrideMode;
			draw.sampler0IsComparison = resolved.sampler0IsComparison;
			if (resolved.iniParamsRootParam != UINT_MAX || resolved.iniParamsTableSlot >= 0)
				draw.callerIniParams = SnapshotDx12ElementIniParams();
			if (resolved.auxSrvRootParam != UINT_MAX && resolved.auxSrvCount > 0) {
				const Bunny::DX12CustomShaderElementSpec *specPtr = &spec;
				PopulateCallerAuxSrvViews(&specPtr, 1, resolved.auxSrvCount, draw.callerAuxSrvViews);
			}
			if (spec.blendStateMerge.has_value() && !*spec.blendStateMerge) {
				for (unsigned i = 0; i < draw.blendFactor.size(); ++i)
					draw.blendFactor[i] = (spec.blendFactorMask & (1u << i)) ? spec.blendFactor[i] : 0.0f;
				draw.blendFactorMask = 0xFu;
			} else {
				draw.blendFactor = spec.blendFactor;
				draw.blendFactorMask = spec.blendFactorMask;
			}
			draw.stencilRef = (spec.depthStencilStateMerge.has_value() && !*spec.depthStencilStateMerge) ?
				spec.stencilRef.value_or(0u) : spec.stencilRef;
			draw.scissorEnable = (spec.rasterizerStateMerge.has_value() && !*spec.rasterizerStateMerge) ?
				spec.scissorEnable.value_or(false) : spec.scissorEnable;
			invocation.draws.push_back(std::move(draw));
		}
	};
	bool completed;
	// DX11 binds an element's conditions in its own section. Even a read-only
	// shader must not resolve a global through a local in the calling override.
	if (body.callsChildren || !body.assignments.empty() ||
		std::ranges::any_of(mVm.localScopes, [](const auto &scope) { return !scope.empty(); })) {
		const DrawCommandFrames frameFor(mVm, true);
		const auto run = [&](bool post) {
			return Bunny::RunPhasedCommandList(*body.lists, spec.section, post, frameFor,
				[](const auto &) { return true; }, apply, 0, Bunny::RunNamedCpuChild{});
		};
		completed = run(false) && run(true);
	} else {
		CommandVmRunScope scope(&mVm, false);
		Bunny::PhasedBranchLocals locals;
		const auto run = [&](bool post) {
			if (post)
				locals.BeginPost(mVm, *body.root);
			for (const auto &action : post ? body.root->post : body.root->pre) {
				if (locals.HandleAction(mVm, action, post))
					continue;
				if (action.kind == Kind::ControlFlow) {
					ApplyDx12CommandVmAction(mVm, action, false);
					continue;
				}
				if (!mVm.Active())
					continue;
				if (action.kind == Kind::HandlingAbort)
					return false;
				apply(mVm, action);
			}
			return true;
		};
		completed = run(false) && run(true);
	}
	mGameVertexBuffers.clear();
	if (!invocation.draws.empty()) {
		invocation.precedingDraws = mReplacement->draws.size();
		mReplacement->gameShaders.push_back(std::move(invocation));
		MarkChanged();
	}
	return completed;
}

void DX12UpdateCallerInputLayout(ID3D12PipelineState *pipeline, const DX12BinaryPipeline *binary,
	const std::vector<migoto::InputLayoutElementOverride> &pending, DX12CallerInputLayout &active,
	Microsoft::WRL::ComPtr<ID3D12PipelineState> &activePipeline)
{
	DX12CallerInputLayout next;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto found = gPsoRecords.find(pipeline);
	const bool matched = found != gPsoRecords.end() && found->second.kind == DX12PsoKind::Graphics &&
		BuildCallerInputLayout(found->second, active, pending, next);
	ReleaseSRWLockShared(&gModLock);
	if (!matched || next == active)
		return;
	auto variant = DX12ResolveCallerGraphicsPipeline(pipeline, binary, {}, next);
	if (variant || next.empty()) {
		active = std::move(next);
		activePipeline = std::move(variant);
	}
}

DX12CallerPipelineEntry DX12ResolveCallerGraphicsPipelineFull(
	ID3D12PipelineState *pipeline, const DX12BinaryPipeline *binary,
	const std::vector<const Bunny::DX12CustomShaderElementSpec *> &states,
	const DX12CallerInputLayout &layout, const DX12CallerTargetKey *targetOverride,
	UINT64 expectedGeneration)
{
	const DX12CallerTargetKey targetKey = targetOverride ? *targetOverride : DX12CallerTargetKey{};
	if (!pipeline || (states.empty() && layout.empty() && !targetKey.Any()))
		return {};
	const UINT64 binaryGen = binary ? binary->generation : UINT64{0};

	static thread_local std::unique_ptr<DX12TlsCallerPipelineMemoCache, DX12ShutdownSafeTlsDeleter<DX12TlsCallerPipelineMemoCache>>
		tlsCallerMemoStorage;
	if (!tlsCallerMemoStorage)
		tlsCallerMemoStorage.reset(new DX12TlsCallerPipelineMemoCache());
	auto &tlsCallerMemo = tlsCallerMemoStorage->slots;
	const bool canUseTlsMemo = layout.empty() && states.size() <= 1;
	size_t tlsMemoSlot = 0;
	const UINT64 curReloadGen = DX12ModGetReloadGenerationFast();
	const UINT64 curDetachEpoch = gPsoDetachEpoch.load(std::memory_order_acquire);
	if (tlsCallerMemoStorage->reloadGeneration != curReloadGen ||
		tlsCallerMemoStorage->detachEpoch != curDetachEpoch) {
		for (auto &slot : tlsCallerMemo)
			slot = {};
		tlsCallerMemoStorage->reloadGeneration = curReloadGen;
		tlsCallerMemoStorage->detachEpoch = curDetachEpoch;
	}
	if (canUseTlsMemo && (!expectedGeneration || expectedGeneration == curReloadGen)) {
		uint64_t h = reinterpret_cast<uintptr_t>(pipeline) * 0x9e3779b97f4a7c15ull;
		h ^= binaryGen + 0x517cc1b727220a95ull;
		if (!states.empty()) {
			for (wchar_t ch : states[0]->section) {
				h ^= static_cast<uint64_t>(ch);
				h *= 1099511628211ull;
			}
		}
		if (targetKey.hasRenderTargets)
			h ^= (static_cast<uint64_t>(targetKey.numRenderTargets) << 16) ^ static_cast<uint64_t>(targetKey.rtvFormats[0]);
		if (targetKey.hasDepthTarget)
			h ^= (static_cast<uint64_t>(targetKey.dsvFormat) << 24) ^ 0x80000000ull;
		tlsMemoSlot = static_cast<size_t>((h ^ (h >> 32)) & (DX12TlsCallerPipelineMemoCache::kSlots - 1));
		const auto &memo = tlsCallerMemo[tlsMemoSlot];
		if (memo.valid &&
			memo.reloadGeneration == curReloadGen &&
			memo.detachEpoch == curDetachEpoch &&
			memo.pipeline == pipeline &&
			memo.binaryGeneration == binaryGen &&
			memo.hasState == !states.empty() &&
			(states.empty() || memo.stateSection == states[0]->section) &&
			memo.targetKey == targetKey) {
			return memo.entry;
		}
	}

	DX12StoredPso::CallerPipelineKey key{{}, layout, binaryGen, targetKey};
	auto &sections = std::get<0>(key);
	sections.reserve(states.size());
	for (const auto *state : states)
		sections.push_back(state->section);
	DX12StoredPso snapshot;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto generation = gReloadGeneration;
	const auto found = gPsoRecords.find(pipeline);
	if ((expectedGeneration && expectedGeneration != generation) || found == gPsoRecords.end() || found->second.kind != DX12PsoKind::Graphics) {
		ReleaseSRWLockShared(&gModLock);
		return {};
	}
	const auto &source = found->second;
	if (source.callerPipelineGeneration == generation) {
		const auto cached = source.callerPipelines.find(key);
		if (cached != source.callerPipelines.end()) {
			auto result = cached->second;
			const UINT64 detachUnderLock = gPsoDetachEpoch.load(std::memory_order_acquire);
			ReleaseSRWLockShared(&gModLock);
			if (canUseTlsMemo) {
				auto &memo = tlsCallerMemo[tlsMemoSlot];
				memo.reloadGeneration = generation;
				memo.detachEpoch = detachUnderLock;
				memo.pipeline = pipeline;
				memo.binaryGeneration = binaryGen;
				memo.hasState = !states.empty();
				if (!states.empty())
					memo.stateSection = states[0]->section;
				else
					memo.stateSection.clear();
				memo.targetKey = targetKey;
				memo.entry = result;
				memo.valid = true;
			}
			return result;
		}
	}
	CopyPsoCreationSnapshot(source, &snapshot);
	device = source.device;
	root = source.graphicsRootSignature;
	ReleaseSRWLockShared(&gModLock);

	auto &desc = snapshot.graphicsDesc;
	desc.CachedPSO = {};
	if (binary)
		binary->ApplyGraphicsShaders(desc, targetKey.revertStageMask);
	DX12CallerPipelineEntry resolvedEntry;
	std::array<const Bunny::DX12CustomShaderElementSpec *, 5> stageOverrides{};
	bool layoutSupported = layout.empty() || layout.size() == snapshot.inputElements.size();
	if (layoutSupported && !layout.empty()) {
		for (size_t i = 0; i < layout.size(); ++i) {
			if (layout[i].first == snapshot.inputElements[i].Format)
				continue;
			D3D12_FEATURE_DATA_FORMAT_SUPPORT support{layout[i].first};
			if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
				!(support.Support1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER)) {
				layoutSupported = false;
				break;
			}
		}
		SetCallerLayoutValues(snapshot.inputElements, layout);
	}
	Bunny::DX12ExtendedPipelineOverrides overrides;
	const D3D12_BLEND_DESC origBlendState = desc.BlendState;
	const D3D12_DEPTH_STENCIL_DESC origDepthStencilState = desc.DepthStencilState;
	const D3D12_RASTERIZER_DESC origRasterizerState = desc.RasterizerState;
	const UINT origSampleMask = desc.SampleMask;
	const D3D12_PRIMITIVE_TOPOLOGY_TYPE origPrimitiveTopologyType = desc.PrimitiveTopologyType;
	std::wstring explicitSoDecl;
	std::array<UINT, 4> explicitSoStrides{};
	UINT explicitSoStrideCount = 0;
	std::optional<UINT> explicitSoRasterizedStream;
	bool hasExplicitSoOverride = false;
	bool wantsStreamOutput = targetKey.hasStreamOutput;
	bool hasSamplerOverride = false;
	uint8_t samplerOverrideMode = 0;
	int configuredIniParams = gConfiguredIniParamsRegister.load(std::memory_order_relaxed);
	const Bunny::DX12CustomShaderElementSpec *psEpilogueState = nullptr;
	const bool merged = layoutSupported && std::all_of(states.begin(), states.end(), [&](const auto *state) {
		for (size_t s = 0; s < 5; ++s) {
			if (state->hasStage[s])
				stageOverrides[s] = state;
		}
		if (state->hasPsEpilogue)
			psEpilogueState = state;
		if (!state->streamOutputDecl.empty()) {
			explicitSoDecl = state->streamOutputDecl;
			hasExplicitSoOverride = true;
			wantsStreamOutput = true;
		}
		if (state->streamOutputStrideCount > 0) {
			explicitSoStrides = state->streamOutputStrides;
			explicitSoStrideCount = state->streamOutputStrideCount;
			hasExplicitSoOverride = true;
			wantsStreamOutput = true;
		}
		if (state->streamOutputRasterizedStream.has_value()) {
			explicitSoRasterizedStream = state->streamOutputRasterizedStream;
			hasExplicitSoOverride = true;
			wantsStreamOutput = true;
		}
		if (state->hasStreamOutputAssignment)
			wantsStreamOutput = true;
		if (state->hasSamplerOverride) {
			hasSamplerOverride = true;
			samplerOverrideMode = static_cast<uint8_t>(state->samplerMode);
		}
		if (state->iniParamsRegister >= 0)
			configuredIniParams = state->iniParamsRegister;
		return Bunny::DX12CustomShaderPipelineAssembler::MergeCallerDrawState(*state, desc, &overrides);
	});

	// Determine target shader model (SM5 FXC vs SM6 DXC) to match any remaining inherited caller stage.
	unsigned targetMajorModel = 6;
	D3D12_SHADER_BYTECODE *const stageFields[5] = { &desc.VS, &desc.HS, &desc.DS, &desc.GS, &desc.PS };
	for (size_t s = 0; s < 5; ++s) {
		if (!stageOverrides[s] && stageFields[s]->pShaderBytecode && stageFields[s]->BytecodeLength) {
			if (!Bunny::DX12CustomShaderCompile::IsDxilContainer(
					stageFields[s]->pShaderBytecode, stageFields[s]->BytecodeLength)) {
				targetMajorModel = 5;
				break;
			}
		}
	}

	std::array<Bunny::DX12CustomShaderBytecode, 5> compiled;
	std::array<std::vector<unsigned char>, 5> bytes;
	std::wstring lastStageError;
	std::wstring lastStagePath;
	const auto setStage = [&](unsigned stage) {
		const auto *state = stageOverrides[stage];
		if (!state)
			return true;
		auto &bytecode = *stageFields[stage];
		const auto &file = state->stageFiles[stage];
		bytecode = {};
		if (!_wcsicmp(file.c_str(), L"null"))
			return true;
		const auto path = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(file, state->sourceDir, L"");
		lastStagePath = path;
		const bool isCompiledBinary = Bunny::DX12CustomShaderCompile::IsCompiledShaderBinaryFile(path);
		if (!path.empty() && !isCompiledBinary) {
			std::wstring error;
			compiled[stage] = Bunny::DX12CustomShaderCompile::CompileStageWithModel(
				path, stage, targetMajorModel, &error, state->compileFlags);
			if (!compiled[stage] && targetMajorModel == 5)
				compiled[stage] = Bunny::DX12CustomShaderCompile::CompileStage(path, stage, &error, state->compileFlags);
			if (compiled[stage])
				bytecode = {compiled[stage].data, compiled[stage].size};
			else
				lastStageError = error;
		} else if (!path.empty() && ReadFileBytes(path.c_str(), &bytes[stage])) {
			bytecode = {bytes[stage].data(), bytes[stage].size()};
		}
		return bytecode.BytecodeLength != 0;
	};

	bool stagesOk = merged;
	for (unsigned s = 0; stagesOk && s < 5; ++s)
		stagesOk = setStage(s);

	std::vector<uint8_t> epiloguePatchedPs;
	const D3D12_SHADER_BYTECODE preEpiloguePs = desc.PS;
	bool epilogueApplied = false;
	if (stagesOk && !stageOverrides[4] && psEpilogueState &&
		desc.PS.pShaderBytecode && desc.PS.BytecodeLength &&
		Bunny::DX12CustomShaderCompile::IsDxilContainer(desc.PS.pShaderBytecode, desc.PS.BytecodeLength)) {
		const auto epPath = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(
			psEpilogueState->psEpilogueFile, psEpilogueState->sourceDir, L"");
		std::string epDiag;
		if (!epPath.empty() &&
			DX12ApplyDxilPsEpilogueFile(
				{ static_cast<const uint8_t *>(desc.PS.pShaderBytecode), desc.PS.BytecodeLength },
				epPath, configuredIniParams, epiloguePatchedPs, epDiag)) {
			desc.PS = { epiloguePatchedPs.data(), epiloguePatchedPs.size() };
			epilogueApplied = true;
		} else {
			static volatile LONG epFailLogs = 0;
			if (InterlockedIncrement(&epFailLogs) <= 8) {
				std::string secUtf8;
				if (!psEpilogueState->section.empty()) {
					const int need = WideCharToMultiByte(CP_UTF8, 0,
						psEpilogueState->section.data(), static_cast<int>(psEpilogueState->section.size()),
						nullptr, 0, nullptr, nullptr);
					if (need > 0) {
						secUtf8.resize(static_cast<size_t>(need));
						WideCharToMultiByte(CP_UTF8, 0,
							psEpilogueState->section.data(), static_cast<int>(psEpilogueState->section.size()),
							secUtf8.data(), need, nullptr, nullptr);
					}
				}
				DX12_LOG_WARNING("DX12CallerPsEpilogue",
					"status=fallback_original_ps,section=%s,diag=%s",
					secUtf8.c_str(), epDiag.c_str());
			}
		}
	}

	// Apply custom render target / depth format overrides when specified.
	if (stagesOk && targetKey.hasRenderTargets) {
		bool formatDiff = (desc.NumRenderTargets != targetKey.numRenderTargets);
		for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			const DXGI_FORMAT fmt = i < targetKey.numRenderTargets && targetKey.rtvFormats[i] != DXGI_FORMAT_UNKNOWN ?
				targetKey.rtvFormats[i] :
				(i < targetKey.numRenderTargets ? desc.RTVFormats[i] : DXGI_FORMAT_UNKNOWN);
			if (desc.RTVFormats[i] != fmt) {
				desc.RTVFormats[i] = fmt;
				formatDiff = true;
			}
		}
		desc.NumRenderTargets = targetKey.numRenderTargets;
		overrides.renderTargetsChanged |= formatDiff;
		Bunny::DX12CustomShaderPipelineAssembler::SanitizeBlendStateForRenderTargets(desc);
	}
	if (stagesOk && targetKey.hasDepthTarget) {
		if (desc.DSVFormat != targetKey.dsvFormat) {
			desc.DSVFormat = targetKey.dsvFormat;
			overrides.renderTargetsChanged = true;
		}
		if (desc.DSVFormat == DXGI_FORMAT_UNKNOWN) {
			desc.DepthStencilState.DepthEnable = FALSE;
			desc.DepthStencilState.StencilEnable = FALSE;
		}
	}

	// Build Stream Output descriptor when so0..so3, so_decl, so_stride, or so_rasterized_stream is active.
	Bunny::DX12ReflectedStreamOutput reflectedSo;
	bool needSoRootFlag = false;
	if (stagesOk && wantsStreamOutput && (desc.StreamOutput.NumEntries == 0 || hasExplicitSoOverride)) {
		const D3D12_SHADER_BYTECODE &soStage =
			desc.GS.BytecodeLength ? desc.GS :
			desc.DS.BytecodeLength ? desc.DS : desc.VS;
		const bool noRaster = explicitSoRasterizedStream.has_value() ?
			(*explicitSoRasterizedStream == D3D12_SO_NO_RASTERIZED_STREAM) :
			(desc.PS.BytecodeLength == 0);
		if (soStage.BytecodeLength &&
			Bunny::DX12CustomShaderCompile::ReflectStreamOutput(
				soStage.pShaderBytecode, soStage.BytecodeLength, explicitSoDecl, noRaster, reflectedSo,
				explicitSoStrideCount ? explicitSoStrides.data() : nullptr,
				explicitSoStrideCount, explicitSoRasterizedStream)) {
			desc.StreamOutput = reflectedSo.Desc();
			overrides.streamOutputChanged = true;
			needSoRootFlag = true;
			if (noRaster) {
				desc.PS = {};
				desc.NumRenderTargets = 0;
				std::fill(std::begin(desc.RTVFormats), std::end(desc.RTVFormats), DXGI_FORMAT_UNKNOWN);
				desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
				desc.DepthStencilState.DepthEnable = FALSE;
				desc.DepthStencilState.StencilEnable = FALSE;
				overrides.renderTargetsChanged = true;
			}
		}
	} else if (stagesOk && desc.PS.BytecodeLength == 0 && desc.StreamOutput.NumEntries > 0) {
		desc.StreamOutput.RasterizedStream = D3D12_SO_NO_RASTERIZED_STREAM;
		desc.NumRenderTargets = 0;
		std::fill(std::begin(desc.RTVFormats), std::end(desc.RTVFormats), DXGI_FORMAT_UNKNOWN);
		desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
		desc.DepthStencilState.DepthEnable = FALSE;
		desc.DepthStencilState.StencilEnable = FALSE;
		overrides.renderTargetsChanged = true;
		overrides.streamOutputChanged = true;
		needSoRootFlag = true;
	}

	// If the caller CustomShader only requested a ps_epilogue and it declined on
	// this non-matching pass (shadow/depth/outline/GBuffer) with zero other state
	// changes, skip reflection, root-sig augmentation, and duplicate PSO creation
	// so the draw executes directly on the native game PSO (cached in callerPipelines).
	const bool anyStageOverride = std::any_of(stageOverrides.begin(), stageOverrides.end(),
		[](const auto *p) { return p != nullptr; });
	const bool anyExtendedOverride =
		overrides.depthBias || overrides.multisampleEnable || overrides.stencilReadMask ||
		overrides.stencilWriteMask || overrides.resetDepthBounds ||
		overrides.renderTargetsChanged || overrides.streamOutputChanged;
	const bool fixedStateUnchanged =
		std::memcmp(&origBlendState, &desc.BlendState, sizeof(origBlendState)) == 0 &&
		std::memcmp(&origDepthStencilState, &desc.DepthStencilState, sizeof(origDepthStencilState)) == 0 &&
		std::memcmp(&origRasterizerState, &desc.RasterizerState, sizeof(origRasterizerState)) == 0 &&
		origSampleMask == desc.SampleMask &&
		origPrimitiveTopologyType == desc.PrimitiveTopologyType;
	const bool psEpilogueDeclinedNoop = stagesOk && psEpilogueState && !epilogueApplied &&
		layout.empty() && !targetKey.Any() && !needSoRootFlag && !hasSamplerOverride &&
		!anyStageOverride && !anyExtendedOverride && fixedStateUnchanged;

	// Check if any stage references IniParams, space120 Aux SRVs, needs ALLOW_STREAM_OUTPUT, or overrides s0 sampler.
	UINT detectedIniReg = 0;
	bool iniIsBuffer = false;
	bool iniIsRootCbv = false;
	bool wantsIniParams = false;
	UINT detectedAuxSrvs = 0;
	bool shaderDeclaresS0 = false;
	bool sampler0IsComparison = false;
	HRESULT createHr = S_OK;
	if (stagesOk && !psEpilogueDeclinedNoop) {
		for (size_t s = 0; s < 5; ++s) {
			if (!stageFields[s]->pShaderBytecode || !stageFields[s]->BytecodeLength)
				continue;
			if (!wantsIniParams &&
				DX12ShaderDetectIniParams(stageFields[s]->pShaderBytecode, stageFields[s]->BytecodeLength,
					configuredIniParams, &detectedIniReg, &iniIsBuffer, &iniIsRootCbv)) {
				wantsIniParams = true;
			}
			if (s == 4) {
				const UINT stageAux = DX12ShaderDetectAuxSrvs(stageFields[s]->pShaderBytecode, stageFields[s]->BytecodeLength);
				if (stageAux > detectedAuxSrvs)
					detectedAuxSrvs = stageAux;
			}
			if (hasSamplerOverride) {
				DX12ShaderDetectSampler0(stageFields[s]->pShaderBytecode, stageFields[s]->BytecodeLength,
					&shaderDeclaresS0, &sampler0IsComparison);
			}
		}
		if (needSoRootFlag || wantsIniParams || hasSamplerOverride || detectedAuxSrvs > 0) {
			DX12AugmentedRootResult augmented;
			if (DX12AugmentRootSignature(device.Get(), desc.NodeMask, desc.pRootSignature,
					needSoRootFlag, static_cast<int>(detectedIniReg), wantsIniParams, iniIsBuffer, false, augmented,
					hasSamplerOverride, samplerOverrideMode, sampler0IsComparison, shaderDeclaresS0,
					iniIsRootCbv, detectedAuxSrvs)) {
				desc.pRootSignature = augmented.rootSignature.Get();
				resolvedEntry.rootSignature = augmented.rootSignature;
				resolvedEntry.iniParamsRootParam = augmented.iniParamsRootParam;
				resolvedEntry.iniParamsTableSlot = augmented.iniParamsTableSlot;
				resolvedEntry.auxSrvRootParam = augmented.auxSrvRootParam;
				resolvedEntry.auxSrvCount = augmented.auxSrvCount;
				resolvedEntry.iniParamsIsBuffer = augmented.iniParamsIsBuffer;
				resolvedEntry.iniParamsIsRootCbv = augmented.iniParamsIsRootCbv;
				resolvedEntry.hasSamplerTableOverride = augmented.hasSamplerTableOverride;
				resolvedEntry.samplerOverrideMode = augmented.samplerOverrideMode;
				resolvedEntry.sampler0IsComparison = augmented.sampler0IsComparison;
			} else if (epilogueApplied && iniIsRootCbv) {
				// Root signature could not accommodate Root CBV b0, space120 (e.g., 64-DWORD limit);
				// fall back to original PS instead of sending a mismatched PS/RS pair to the driver.
				desc.PS = preEpiloguePs;
				epilogueApplied = false;
			}
		}
		// Adapt a custom HLSL PS to the upstream stage's output register layout
		// before creating the PSO, so mismatched caller VS variants never reach
		// CreateGraphicsPipelineState with an incompatible linkage (which fails
		// with E_INVALIDARG and emits D3D12 Debug Layer errors). Compatible
		// signatures return no bytecode and keep the original PS.
		if (stageOverrides[4] && desc.PS.pShaderBytecode && desc.PS.BytecodeLength) {
			const D3D12_SHADER_BYTECODE &feedStage =
				desc.GS.BytecodeLength ? desc.GS :
				(desc.DS.BytecodeLength ? desc.DS : desc.VS);
			const auto psPath = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(
				stageOverrides[4]->stageFiles[4], stageOverrides[4]->sourceDir, L"");
			const bool psIsHlsl = !psPath.empty() && !Bunny::DX12CustomShaderCompile::IsCompiledShaderBinaryFile(psPath);
			if (feedStage.pShaderBytecode && feedStage.BytecodeLength && psIsHlsl) {
				std::wstring adaptErr;
				bool needsAdaptation = false;
				auto adaptedPs = Bunny::DX12CustomShaderCompile::CompilePsAdaptedToUpstreamStage(
					psPath, desc.PS.pShaderBytecode, desc.PS.BytecodeLength,
					feedStage.pShaderBytecode, feedStage.BytecodeLength,
					targetMajorModel, &adaptErr, stageOverrides[4]->compileFlags, &needsAdaptation);
				if (!adaptedPs && needsAdaptation && targetMajorModel == 5) {
					adaptedPs = Bunny::DX12CustomShaderCompile::CompilePsAdaptedToUpstreamStage(
						psPath, desc.PS.pShaderBytecode, desc.PS.BytecodeLength,
						feedStage.pShaderBytecode, feedStage.BytecodeLength,
						6, &adaptErr, stageOverrides[4]->compileFlags);
				}
				if (adaptedPs) {
					compiled[4] = std::move(adaptedPs);
					desc.PS = { compiled[4].data, compiled[4].size };
				} else if (!adaptErr.empty() && lastStageError.empty()) {
					lastStageError = adaptErr;
				}
			}
		}
		createHr = DX12CreateDerivedGraphicsPipeline(snapshot, desc, resolvedEntry.pipeline.GetAddressOf(), overrides);
		if (SUCCEEDED(createHr) && resolvedEntry.pipeline) {
			DX12AttachDerivedCallerPsoSnapshot(resolvedEntry.pipeline.Get(), snapshot, desc, overrides);
		}
	}
	if (!resolvedEntry.pipeline) {
		resolvedEntry = {};
		if (!psEpilogueDeclinedNoop) {
			DX12_LOG("DX12CallerGraphics",
				"status=pipeline_unavailable,section=%S,merged=%d,stagesOk=%d,model=%u,hr=0x%08X,numRT=%u,rt0=%u,dsv=%u,vsLen=%zu,psLen=%zu,path=%S,err=%S",
				states.empty() ? L"target/layout" : states.back()->section.c_str(),
				merged ? 1 : 0, stagesOk ? 1 : 0, targetMajorModel, static_cast<unsigned>(createHr),
				desc.NumRenderTargets, static_cast<unsigned>(desc.RTVFormats[0]),
				static_cast<unsigned>(desc.DSVFormat),
				desc.VS.BytecodeLength, desc.PS.BytecodeLength,
				lastStagePath.c_str(), lastStageError.c_str());
		}
	}

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	const auto current = gPsoRecords.find(pipeline);
	if (current == gPsoRecords.end() || generation != gReloadGeneration) {
		ReleaseSRWLockExclusive(&gModLock);
		return {};
	}
	auto &target = current->second;
	if (target.callerPipelineGeneration != generation) {
		target.callerPipelines.clear();
		target.callerPipelineGeneration = generation;
	}
	const auto [entry, _] = target.callerPipelines.try_emplace(std::move(key), std::move(resolvedEntry));
	auto result = entry->second;
	ReleaseSRWLockExclusive(&gModLock);
	return result;
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> DX12ResolveCallerGraphicsPipeline(
	ID3D12PipelineState *pipeline, const DX12BinaryPipeline *binary,
	const std::vector<const Bunny::DX12CustomShaderElementSpec *> &states,
	const DX12CallerInputLayout &layout, UINT64 expectedGeneration)
{
	return DX12ResolveCallerGraphicsPipelineFull(pipeline, binary, states, layout, nullptr, expectedGeneration).pipeline;
}

namespace {
constexpr GUID kDerivedCallerPsoSnapshotGuid{
	0x9d7a4e13, 0x2c68, 0x4b91, {0xa5, 0x3e, 0x71, 0x8f, 0x04, 0xd6, 0x22, 0x5c}
};

class DerivedCallerPsoSnapshotHolder final : public IUnknown
{
public:
	DerivedCallerPsoSnapshotHolder(const DX12StoredPso &source,
		const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc,
		Bunny::DX12ExtendedPipelineOverrides ov)
		: overrides(ov)
	{
		stored.kind = DX12PsoKind::Graphics;
		stored.device = source.device;
		if (stored.device)
			stored.device->AddRef();
		stored.stream = source.stream;
		DeepCopyGraphicsDesc(&desc, &stored);
	}

	~DerivedCallerPsoSnapshotHolder()
	{
		ReleaseStoredPso(&stored);
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
	{
		if (!object)
			return E_POINTER;
		*object = nullptr;
		if (!IsEqualIID(iid, __uuidof(IUnknown)))
			return E_NOINTERFACE;
		*object = static_cast<IUnknown *>(this);
		AddRef();
		return S_OK;
	}

	ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = --references;
		if (!remaining)
			delete this;
		return remaining;
	}

	DX12StoredPso stored;
	Bunny::DX12ExtendedPipelineOverrides overrides{};

private:
	std::atomic<ULONG> references{1};
};
}

void DX12AttachDerivedCallerPsoSnapshot(ID3D12PipelineState *pipeline, const DX12StoredPso &source,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, Bunny::DX12ExtendedPipelineOverrides overrides)
{
	if (!pipeline)
		return;
	Microsoft::WRL::ComPtr<DerivedCallerPsoSnapshotHolder> holder;
	holder.Attach(new DerivedCallerPsoSnapshotHolder(source, desc, overrides));
	pipeline->SetPrivateDataInterface(kDerivedCallerPsoSnapshotGuid, holder.Get());
}

bool DX12TryCopyDerivedCallerPsoSnapshot(ID3D12PipelineState *pipeline, DX12StoredPso *outStored,
	Bunny::DX12ExtendedPipelineOverrides *outOverrides)
{
	if (!pipeline || !outStored)
		return false;
	IUnknown *raw = nullptr;
	UINT bytes = sizeof(raw);
	if (FAILED(pipeline->GetPrivateData(kDerivedCallerPsoSnapshotGuid, &bytes, &raw)) ||
		!raw || bytes != sizeof(raw))
		return false;
	Microsoft::WRL::ComPtr<DerivedCallerPsoSnapshotHolder> holder;
	holder.Attach(static_cast<DerivedCallerPsoSnapshotHolder *>(raw));
	CopyPsoCreationSnapshot(holder->stored, outStored);
	if (outOverrides)
		*outOverrides = holder->overrides;
	return true;
}

ID3D12RootSignature *DX12GetStoredPsoRootSignature(ID3D12PipelineState *pipeline, bool isCompute)
{
	if (!pipeline)
		return nullptr;
	auto *unwrapped = DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline);
	AcquireSRWLockShared(&gModLock);
	const auto it = gPsoRecords.find(unwrapped);
	ID3D12RootSignature *rs = nullptr;
	if (it != gPsoRecords.end())
		rs = isCompute ? it->second.computeRootSignature : it->second.graphicsRootSignature;
	ReleaseSRWLockShared(&gModLock);
	return rs;
}

std::string DX12ModGetShaderOverrideModel(uint64_t hash)
{
	if (!hash)
		return {};
	std::string model;
	AcquireSRWLockShared(&gModLock);
	const auto it = gShaderOverrides.find(hash);
	if (it != gShaderOverrides.end())
		model = it->second.model;
	ReleaseSRWLockShared(&gModLock);
	return model;
}


// An accepted explicit copy of the game bytecode also suppresses ShaderRegex.
static unsigned BoundShaderStages(const DX12BinaryPipeline *pipeline)
{
	unsigned mask = 0;
	if (pipeline) {
		for (size_t i = 0; i < pipeline->shaders.size(); ++i)
			if (pipeline->shaders[i] && !pipeline->shaders[i]->FromRegex())
				mask |= 1u << i;
			else if (pipeline->shaders[i] && pipeline->shaders[i]->source == DX12ShaderFixSource::DxilRegex)
				mask |= DX12BoundDxilRegexBit(i);
	}
	return mask;
}

std::shared_ptr<const DX12BinaryPipeline> DX12ModGetReplacementPipelineState(
	ID3D12PipelineState *pipelineState, bool *retryBinding, unsigned *explicitStages)
{
	if (explicitStages)
		*explicitStages = 0;
	if (retryBinding)
		*retryBinding = false;
	if (!pipelineState || !DX12ModHasShaderFixes())
		return {};

	DX12StoredPso snapshot;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	DX12AcquireShaderFixSnapshotLock(pipelineState);
	const UINT64 generation = gShaderFixGeneration;
	const auto found = gPsoRecords.find(pipelineState);
	if (found == gPsoRecords.end() || found->second.replacementNoopGeneration == generation) {
		if (explicitStages && found != gPsoRecords.end())
			*explicitStages = BoundShaderStages(found->second.previousReplacement.get());
		ReleaseSRWLockShared(&gModLock);
		return {};
	}
	const auto &source = found->second;
	if (source.replacement) {
		auto cached = source.replacement;
		if (explicitStages)
			*explicitStages = BoundShaderStages(cached.get());
		ReleaseSRWLockShared(&gModLock);
		return cached;
	}
	const bool graphics = source.kind == DX12PsoKind::Graphics;
	const auto previous = source.previousReplacement;
	const auto *previousStages = previous ? &previous->shaders : nullptr;
	DX12PipelineShaderFiles files;
	const DX12ShaderFixOptions options{gShaderFixIndex.cacheShaders, gShaderFixIndex.assembleSignatureComments,
		gShaderFixIndex.includeMode, generation, gShaderFixIndex.exportFixed, gShaderFixIndex.cacheDirectory.native()};
	bool candidate = false;
	if (graphics) {
		for (size_t i = 0; i < DX12GraphicsShaderFields.size(); ++i) {
			const auto &field = DX12GraphicsShaderFields[i];
			files[i] = ShaderFixFileLocked(source.graphicsDesc.*field.bytecode, i, previousStages);
			candidate |= !files[i].stem.empty() || bool(files[i].regexPatch);
		}
	} else {
		files[DX12ShaderFixIndex::compute] = ShaderFixFileLocked(source.computeDesc.CS,
			DX12ShaderFixIndex::compute, previousStages);
		const auto &file = files[DX12ShaderFixIndex::compute];
		candidate = !file.stem.empty() || bool(file.regexPatch);
	}
	if (candidate) {
		CopyPsoCreationSnapshot(source, &snapshot);
		device = source.device;
		root = graphics ? source.graphicsRootSignature : source.computeRootSignature;
	}
	ReleaseSRWLockShared(&gModLock);

	std::shared_ptr<DX12BinaryPipeline> created;
	std::shared_ptr<const DX12BinaryPipeline> originalStages;
	auto resolution = DX12ShaderFixResolution::Ready;
	std::wstring warning;
	if (candidate) {
		created = std::make_shared<DX12BinaryPipeline>();
		created->generation = generation;
		resolution = DX12CreateShaderFixPipeline(snapshot, files, options, previous.get(), *created, warning);
		if (resolution != DX12ShaderFixResolution::Ready) {
			if (retryBinding)
				*retryBinding = true;
			if (resolution == DX12ShaderFixResolution::Retry)
				return {};
		} else if (!created->pipeline) {
			if (std::any_of(created->shaders.begin(), created->shaders.end(), [](const auto &stage) { return bool(stage); }))
				originalStages = created;
			created.reset();
		}
	}
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	const auto current = gPsoRecords.find(pipelineState);
	std::shared_ptr<const DX12BinaryPipeline> result;
	bool published = false;
	if (current != gPsoRecords.end() && generation == gShaderFixGeneration) {
		auto &target = current->second;
		if (target.previousReplacement == previous && !target.replacement && target.replacementNoopGeneration != generation &&
			resolution == DX12ShaderFixResolution::Ready) {
			published = true;
			target.previousReplacement = std::move(originalStages);
			if (created) {
				target.replacement = std::move(created);
				target.replacementNoopGeneration = 0;
			} else {
				target.replacementNoopGeneration = generation;
			}
		}
		result = target.replacement;
		if (!result && resolution == DX12ShaderFixResolution::RetryWithPrevious && target.previousReplacement == previous)
			result = previous;
		if (explicitStages) {
			const auto *bound = result.get();
			if (!bound && target.replacementNoopGeneration == generation)
				bound = target.previousReplacement.get();
			*explicitStages = BoundShaderStages(bound);
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
	if (published && !warning.empty()) {
		DX12_LOG("DX12ShaderFixFallback", "pso=%p,generation=%llu,message=%S", pipelineState, generation, warning.c_str());
		DX12OverlayStatusState::SetWarning(warning.c_str());
	}
	return result;
}


void DX12ModClearIaReplacementRuntimeCaches()
{
	DX12IaReplacementExecutor::ClearPsoDrawFastRejectCache();
	ClearShaderOverrideNegativeCache();
	ClearCompiledPsoPlans();
}

namespace {

struct HuntMarkingPsoEntry {
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pink;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> zero;
	bool pinkAttempted = false;
	bool zeroAttempted = false;
};

struct HuntMarkingShaderKey {
	bool isPink = false;
	bool isSm6 = false;
	UINT numRenderTargets = 0;

	bool operator==(const HuntMarkingShaderKey &) const = default;
};

struct HuntMarkingShaderKeyHash {
	size_t operator()(const HuntMarkingShaderKey &k) const noexcept
	{
		return (static_cast<size_t>(k.numRenderTargets) << 2) |
			(static_cast<size_t>(k.isSm6 ? 1 : 0) << 1) |
			static_cast<size_t>(k.isPink ? 1 : 0);
	}
};

std::mutex gHuntMarkingMutex;
std::unordered_map<ID3D12PipelineState *, HuntMarkingPsoEntry> gHuntMarkingPsoCache;
std::unordered_map<HuntMarkingShaderKey, std::vector<unsigned char>, HuntMarkingShaderKeyHash> gHuntMarkingShaderCache;

bool EnsureHuntMarkingPixelShader(bool isPink, bool isSm6, UINT numRenderTargets, std::vector<unsigned char> &outBytes)
{
	outBytes.clear();
	if (numRenderTargets == 0 || numRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
		return false;
	const HuntMarkingShaderKey key{ isPink, isSm6, numRenderTargets };
	{
		std::lock_guard lock(gHuntMarkingMutex);
		const auto it = gHuntMarkingShaderCache.find(key);
		if (it != gHuntMarkingShaderCache.end()) {
			outBytes = it->second;
			return !outBytes.empty();
		}
	}

	std::string hlsl = "struct HuntOut {\n";
	for (UINT i = 0; i < numRenderTargets; ++i)
		hlsl += "  float4 c" + std::to_string(i) + " : SV_Target" + std::to_string(i) + ";\n";
	hlsl += "};\nHuntOut main() {\n  HuntOut o;\n";
	const char *color = isPink ? "float4(1.0, 0.0, 1.0, 1.0)" : "float4(0.0, 0.0, 0.0, 0.0)";
	for (UINT i = 0; i < numRenderTargets; ++i)
		hlsl += "  o.c" + std::to_string(i) + " = " + color + ";\n";
	hlsl += "  return o;\n}\n";

	std::vector<unsigned char> compiled;
	if (isSm6) {
		std::string diag;
		auto bc = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
			hlsl, isPink ? L"hunt_pink_ps.hlsl" : L"hunt_zero_ps.hlsl", "ps_6_0", diag);
		if (bc && bc.data && bc.size) {
			const auto *p = static_cast<const unsigned char *>(bc.data);
			compiled.assign(p, p + bc.size);
		}
	} else {
		Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
		if (SUCCEEDED(D3DCompile(hlsl.data(), hlsl.size(), isPink ? "hunt_pink_ps.hlsl" : "hunt_zero_ps.hlsl",
				nullptr, nullptr, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err)) && blob) {
			const auto *p = static_cast<const unsigned char *>(blob->GetBufferPointer());
			compiled.assign(p, p + blob->GetBufferSize());
		}
	}

	{
		std::lock_guard lock(gHuntMarkingMutex);
		gHuntMarkingShaderCache[key] = compiled;
	}
	outBytes = std::move(compiled);
	return !outBytes.empty();
}

} // namespace

void DX12ModForgetHuntMarkingPipeline(ID3D12PipelineState *pipeline)
{
	if (!pipeline)
		return;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> dropPink, dropZero;
	{
		std::lock_guard lock(gHuntMarkingMutex);
		const auto it = gHuntMarkingPsoCache.find(pipeline);
		if (it != gHuntMarkingPsoCache.end()) {
			dropPink = std::move(it->second.pink);
			dropZero = std::move(it->second.zero);
			gHuntMarkingPsoCache.erase(it);
		}
	}
}

void DX12ModClearHuntMarkingPipelines()
{
	std::unordered_map<ID3D12PipelineState *, HuntMarkingPsoEntry> dropped;
	{
		std::lock_guard lock(gHuntMarkingMutex);
		dropped.swap(gHuntMarkingPsoCache);
	}
}

ID3D12PipelineState *DX12ModGetHuntMarkingPipeline(ID3D12PipelineState *gamePso, DX12HuntMarkingMode mode)
{
	if (!gamePso || (mode != DX12HuntMarkingMode::Pink && mode != DX12HuntMarkingMode::Zero))
		return nullptr;
	auto *unwrapped = DX12WrapperRuntimeUtils::UnwrapPipelineState(gamePso);
	if (!unwrapped)
		return nullptr;
	const bool isPink = mode == DX12HuntMarkingMode::Pink;
	{
		std::lock_guard lock(gHuntMarkingMutex);
		const auto it = gHuntMarkingPsoCache.find(unwrapped);
		if (it != gHuntMarkingPsoCache.end()) {
			if (isPink && it->second.pinkAttempted)
				return it->second.pink.Get();
			if (!isPink && it->second.zeroAttempted)
				return it->second.zero.Get();
		}
	}

	DX12StoredPso snapshot;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	bool validGraphics = false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto found = gPsoRecords.find(unwrapped);
	if (found != gPsoRecords.end() && found->second.kind == DX12PsoKind::Graphics &&
		found->second.device && found->second.graphicsDesc.NumRenderTargets > 0) {
		CopyPsoCreationSnapshot(found->second, &snapshot);
		device = snapshot.device;
		root = snapshot.graphicsRootSignature;
		validGraphics = true;
	}
	ReleaseSRWLockShared(&gModLock);

	Microsoft::WRL::ComPtr<ID3D12PipelineState> created;
	if (validGraphics && device) {
		std::string model;
		bool isSm6 = false;
		const D3D12_SHADER_BYTECODE &refShader = snapshot.graphicsDesc.PS.pShaderBytecode && snapshot.graphicsDesc.PS.BytecodeLength ?
			snapshot.graphicsDesc.PS : snapshot.graphicsDesc.VS;
		if (dx12_shader_parse::GetShaderModelFromBytes(refShader.pShaderBytecode, refShader.BytecodeLength, &model) &&
			model.size() >= 5 && model[3] == '6') {
			isSm6 = true;
		}
		std::vector<unsigned char> psBytes;
		if (EnsureHuntMarkingPixelShader(isPink, isSm6, snapshot.graphicsDesc.NumRenderTargets, psBytes)) {
			auto desc = snapshot.graphicsDesc;
			desc.PS = { psBytes.data(), psBytes.size() };
			desc.CachedPSO = {};
			desc.BlendState.AlphaToCoverageEnable = FALSE;
			desc.BlendState.IndependentBlendEnable = FALSE;
			for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				desc.BlendState.RenderTarget[i].BlendEnable = FALSE;
				desc.BlendState.RenderTarget[i].LogicOpEnable = FALSE;
				desc.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			}
			DX12CreateDerivedGraphicsPipeline(snapshot, desc, created.GetAddressOf());
		}
	}

	ID3D12PipelineState *result = nullptr;
	{
		std::lock_guard lock(gHuntMarkingMutex);
		auto &entry = gHuntMarkingPsoCache[unwrapped];
		if (isPink) {
			if (!entry.pinkAttempted) {
				entry.pink = std::move(created);
				entry.pinkAttempted = true;
			}
			result = entry.pink.Get();
		} else {
			if (!entry.zeroAttempted) {
				entry.zero = std::move(created);
				entry.zeroAttempted = true;
			}
			result = entry.zero.Get();
		}
	}
	return result;
}

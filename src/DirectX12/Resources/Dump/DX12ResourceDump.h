#pragma once


// Top-level resource dump orchestrator.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include "../../Config/DX12ShaderDirectory.h"
#include "../../Core/CommandState/DX12AnalysisOptions.h"
#include "../../ModRuntime/DX12DHashGpu.h"
#include "../../ShaderTools/DX12ShaderReflection.h"
#include <chrono>
#include <d3d11.h>
#include <set>

class DX12ResourceDump
{
public:
struct ShaderSrvDeclarationMask
{
	bool valid = false;
	bool unbounded = false;
	std::array<bool, 128> slots{};
};

struct FrameLogEntry
{
	UINT64 eventSerial = 0;
	UINT64 drawId = 0;
	UINT64 dispatchId = 0;
	UINT captureFrame = 0;
	std::string stage;
	std::string slot;
	std::string kind;
	uint32_t resourceHash = 0;
	uint32_t origHash = 0;
	std::string contaminationTag;
	uint64_t dhash = 0;
	bool hasDhash = false;
	DX12PsoShaderInfo shaderInfo{};
	std::wstring primaryFile;
	std::wstring textFile;
	std::wstring descriptionFile;
};

static ShaderSrvDeclarationMask LookupShaderSrvMask(
	uint64_t shaderHash,
	std::unordered_map<uint64_t, ShaderSrvDeclarationMask> &cache)
{
	if (!shaderHash)
		return {};
	const auto it = cache.find(shaderHash);
	if (it != cache.end())
		return it->second;
	ShaderSrvDeclarationMask mask{};
	if (const auto layout = DX12GetShaderResourceLayout(shaderHash)) {
		bool sawSrvBinding = false;
		for (const auto &b : layout->bindings) {
			if (b.bindingClass != dx12_shader_reflection::BindingClass::SRV)
				continue;
			sawSrvBinding = true;
			if (b.space != 0)
				continue;
			if (b.count == 0 || b.count == UINT_MAX) {
				mask.unbounded = true;
				break;
			}
			const uint64_t endReg = (std::min<uint64_t>)(128ull, static_cast<uint64_t>(b.reg) + b.count);
			for (uint64_t r = b.reg; r < endReg; ++r)
				mask.slots[static_cast<size_t>(r)] = true;
		}
		if (!mask.unbounded && layout->srvRange.count > 0) {
			const size_t limit = (std::min)(mask.slots.size(), layout->srvSlots.size());
			for (size_t s = 0; s < limit; ++s) {
				if (layout->srvSlots[s].type != dx12_shader_reflection::SrvBindingType::None) {
					mask.slots[s] = true;
					sawSrvBinding = true;
				}
			}
		}
		// Only filter undeclared slots when the shader actually reflects SRV declarations
		// (preserve explicitly bound descriptors on synthetic/untextured draws).
		mask.valid = !mask.unbounded && sawSrvBinding;
	}
	cache.emplace(shaderHash, mask);
	return mask;
}

static bool ShouldSkipUndeclaredPixelSrv(
	const DX12FrameResourceBinding &binding,
	std::unordered_map<uint64_t, ShaderSrvDeclarationMask> &cache)
{
	if (!binding.drawId || binding.dispatchId)
		return false;
	if (binding.bindSpace != "graphics_cbv_srv_uav" && binding.bindSpace != "graphics_root")
		return false;
	const bool isSrv = binding.rootDescriptor
		? (binding.rangeType == D3D12_ROOT_PARAMETER_TYPE_SRV)
		: (binding.descriptor.kind == DescriptorKind::SRV || binding.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
	if (!isSrv || binding.registerSpace != 0 || binding.shaderRegister >= 128)
		return false;
	if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL &&
		binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL)
		return false;
	if (!binding.shaderInfo.hasPS || !binding.shaderInfo.ps)
		return false;

	const ShaderSrvDeclarationMask psMask = LookupShaderSrvMask(binding.shaderInfo.ps, cache);
	if (!psMask.valid || psMask.unbounded)
		return false;
	if (psMask.slots[binding.shaderRegister])
		return false;
	if (binding.shaderVisibility == D3D12_SHADER_VISIBILITY_PIXEL)
		return true;

	// Visibility ALL: also allow slots declared by VS/HS/DS/GS; bail out conservatively
	// if another active graphics stage lacks reflection or uses an unbounded SRV table.
	auto stageAllows = [&](uint64_t sh) -> int {
		if (!sh)
			return 0; // not bound
		const ShaderSrvDeclarationMask m = LookupShaderSrvMask(sh, cache);
		if (!m.valid || m.unbounded)
			return 2; // conservative keep
		return m.slots[binding.shaderRegister] ? 1 : 0;
	};
	if (stageAllows(binding.shaderInfo.vs) > 0)
		return false;
	if (binding.shaderInfo.extraGraphics) {
		if (stageAllows(binding.shaderInfo.extraGraphics->hull.hash) > 0 ||
			stageAllows(binding.shaderInfo.extraGraphics->domain.hash) > 0 ||
			stageAllows(binding.shaderInfo.extraGraphics->geometry.hash) > 0)
			return false;
	}
	return true;
}

static void ApplyIndexedDrawVbVertexCounts(
	std::vector<DumpTask> &tasks,
	std::vector<std::vector<DumpTask *>> &aliases)
{
	// Step 1: scan staged/direct-map IB tasks per drawId (determine_vb_count).
	std::unordered_map<UINT64, UINT> maxVertsByDrawId;
	auto scanIbTask = [&](const DumpTask &ibTask, const void *mapped) {
		if (!mapped)
			return;
		const auto *bytes = static_cast<const uint8_t *>(mapped) + ibTask.readbackOffset;
		auto recordFor = [&](const DX12FrameIaBufferBinding &ia) {
			if (!ia.drawId || !ia.drawIndexCount)
				return;
			UINT count = 0;
			if (DX12ResourceDumpFileWriter::ComputeMaxVertexCountFromIndexBytes(
					bytes, ibTask.copyBytes, ia.format, ia.drawStartIndex,
					ia.drawIndexCount, ia.drawBaseVertex, &count)) {
				auto [it, inserted] = maxVertsByDrawId.emplace(ia.drawId, count);
				if (!inserted && count > it->second)
					it->second = count;
			}
		};
		recordFor(ibTask.iaBuffer);
	};

	for (size_t i = 0; i < tasks.size(); ++i) {
		const DumpTask &task = tasks[i];
		if (task.sourceKind != DumpTaskSource::InputAssembler || task.iaBuffer.role != IaBufferRole::IB)
			continue;
		if (!task.directMap && !task.copied)
			continue;
		ID3D12Resource *mapRes = task.directMap ? task.source : task.readback;
		if (!mapRes || !task.copyBytes)
			continue;
		D3D12_RANGE range = {
			static_cast<SIZE_T>(task.readbackOffset),
			static_cast<SIZE_T>(task.readbackOffset + task.copyBytes)
		};
		void *mapped = nullptr;
		if (SUCCEEDED(mapRes->Map(0, &range, &mapped)) && mapped) {
			scanIbTask(task, mapped);
			for (const DumpTask *alias : aliases[i]) {
				if (alias && alias->sourceKind == DumpTaskSource::InputAssembler &&
					alias->iaBuffer.role == IaBufferRole::IB) {
					DumpTask aliasView = *alias;
					aliasView.readbackOffset = task.readbackOffset;
					aliasView.copyBytes = task.copyBytes;
					scanIbTask(aliasView, mapped);
				}
			}
			D3D12_RANGE empty = { 0, 0 };
			mapRes->Unmap(0, &empty);
		}
	}

	// Step 2: tighten indexed-draw VB tasks using scanned IB counts or CPU buffer cache.
	auto applyToVb = [&](DumpTask &vbTask) {
		if (vbTask.sourceKind != DumpTaskSource::InputAssembler ||
			vbTask.iaBuffer.role != IaBufferRole::VB ||
			!vbTask.iaBuffer.drawIndexed ||
			!vbTask.iaBuffer.drawIbIndexCount)
			return;
		UINT determined = 0;
		const auto it = maxVertsByDrawId.find(vbTask.iaBuffer.drawId);
		if (it != maxVertsByDrawId.end()) {
			determined = it->second;
		} else if (vbTask.iaBuffer.drawIbGpuVa && vbTask.iaBuffer.drawIbSize) {
			const uint8_t *ibPtr = nullptr;
			size_t avail = 0;
			if (DX12TryGetBufferContent(vbTask.iaBuffer.drawIbGpuVa, vbTask.iaBuffer.drawIbSize, &ibPtr, &avail) &&
				ibPtr && avail > 0) {
				DX12ResourceDumpFileWriter::ComputeMaxVertexCountFromIndexBytes(
					ibPtr, avail, vbTask.iaBuffer.drawIbFormat,
					vbTask.iaBuffer.drawIbStartIndex, vbTask.iaBuffer.drawIbIndexCount,
					vbTask.iaBuffer.drawBaseVertex, &determined);
			}
		}
		if (determined > 0) {
			if (!vbTask.iaBuffer.drawIndexCount || determined < vbTask.iaBuffer.drawIndexCount)
				vbTask.iaBuffer.drawIndexCount = determined;
		}
	};

	for (size_t i = 0; i < tasks.size(); ++i) {
		applyToVb(tasks[i]);
		for (DumpTask *alias : aliases[i]) {
			if (alias)
				applyToVb(*alias);
		}
	}
}

static void WriteHumanReadableFrameLog(
	const wchar_t *dir, UINT64 captureId, const char *dumpMode,
	const std::vector<FrameLogEntry> &entries,
	UINT dumpedTextures, UINT dumpedBuffers, UINT linked, UINT skipped, UINT failed,
	int64_t prepareUs, int64_t copyUs, int64_t writeUs, int64_t linkUs, int64_t totalUs)
{
	if (!dir || !dir[0])
		return;
	std::wstring path = std::wstring(dir) + L"\\log.txt";
	FILE *file = _wfsopen(path.c_str(), L"w", _SH_DENYNO);
	if (!file)
		return;
	fprintf(file, "3DMigoto DX12 Frame Analysis Log\n");
	fprintf(file, "capture_id=%llu mode=%s entries=%zu textures=%u buffers=%u linked=%u skipped=%u failed=%u\n",
		static_cast<unsigned long long>(captureId), dumpMode ? dumpMode : "Mod",
		entries.size(), dumpedTextures, dumpedBuffers, linked, skipped, failed);

	std::vector<const FrameLogEntry *> sorted;
	sorted.reserve(entries.size());
	for (const FrameLogEntry &e : entries)
		sorted.push_back(&e);
	std::sort(sorted.begin(), sorted.end(), [](const FrameLogEntry *a, const FrameLogEntry *b) {
		if (a->eventSerial != b->eventSerial)
			return a->eventSerial < b->eventSerial;
		if (a->drawId != b->drawId)
			return a->drawId < b->drawId;
		if (a->dispatchId != b->dispatchId)
			return a->dispatchId < b->dispatchId;
		return a->slot < b->slot;
	});

	UINT64 lastSerial = UINT64_MAX;
	for (const FrameLogEntry *e : sorted) {
		if (e->eventSerial != lastSerial) {
			lastSerial = e->eventSerial;
			wchar_t shaderPart[160] = {};
			if (DX12ResourceDumpNaming::HasAnyShaderHash(e->shaderInfo))
				DX12ResourceDumpNaming::BuildShaderHashNamePart(e->shaderInfo, shaderPart, ARRAYSIZE(shaderPart));
			if (e->dispatchId) {
				fprintf(file, "\n[c%06llu frame=%u] Dispatch%ls\n",
					static_cast<unsigned long long>(e->dispatchId), e->captureFrame, shaderPart);
			} else if (e->drawId) {
				fprintf(file, "\n[d%06llu frame=%u] Draw%ls\n",
					static_cast<unsigned long long>(e->drawId), e->captureFrame, shaderPart);
			} else {
				fprintf(file, "\n[e%06llu frame=%u] Event%ls\n",
					static_cast<unsigned long long>(e->eventSerial), e->captureFrame, shaderPart);
			}
		}
		fprintf(file, "  %s (%s)", e->slot.c_str(), e->kind.c_str());
		if (e->resourceHash)
			fprintf(file, " hash=%08x", e->resourceHash);
		if (e->origHash && e->origHash != e->resourceHash)
			fprintf(file, " orig_hash=%08x", e->origHash);
		if (!e->contaminationTag.empty())
			fprintf(file, " contaminated=%s", e->contaminationTag.c_str());
		if (e->hasDhash)
			fprintf(file, " dhash=%016llx", static_cast<unsigned long long>(e->dhash));
		if (!e->primaryFile.empty())
			fprintf(file, " file=%ls", e->primaryFile.c_str());
		if (!e->textFile.empty() && e->textFile != e->primaryFile)
			fprintf(file, " txt=%ls", e->textFile.c_str());
		if (!e->descriptionFile.empty())
			fprintf(file, " dsc=%ls", e->descriptionFile.c_str());
		fprintf(file, "\n");
	}
	fprintf(file, "\n--- Dump Timing Summary ---\n");
	fprintf(file, "prepare_us=%lld gpu_copy_us=%lld file_write_us=%lld link_us=%lld total_us=%lld\n",
		static_cast<long long>(prepareUs), static_cast<long long>(copyUs),
		static_cast<long long>(writeUs), static_cast<long long>(linkUs),
		static_cast<long long>(totalUs));
	fclose(file);
}
static bool IsDiscoveryDuplicateTask(const DumpTask &task)
{
	if (task.sourceKind == DumpTaskSource::Resource)
		return task.binding.bindSpace == "hunting_resource";
	if (task.sourceKind != DumpTaskSource::Descriptor)
		return false;
	return task.binding.bindSpace == "hunting_metadata" ||
		task.binding.bindSpace == "hunting_resource";
}

static bool IsComputeCbvSrvUavBinding(const DX12FrameResourceBinding &binding)
{
	return binding.bindSpace == "compute_cbv_srv_uav";
}

static bool IsComputeCbvSrvUavBufferBinding(const DX12FrameResourceBinding &binding)
{
	if (!DX12ResourceDump::IsComputeCbvSrvUavBinding(binding))
		return false;
	return binding.hasDescriptor &&
		binding.descriptor.hasResourceDesc &&
		binding.descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
}

static bool IsComputeCbvSrvUavBufferTask(const DumpTask &task)
{
	return task.sourceKind == DumpTaskSource::Descriptor &&
		DX12ResourceDump::IsComputeCbvSrvUavBufferBinding(task.binding);
}

static void ResolveRootBufferMetadata(DX12FrameResourceBinding &binding)
{
	auto &descriptor = binding.descriptor;
	if (binding.rootDescriptor && !descriptor.resource && binding.gpuVirtualAddress) {
		DX12BufferResourceSummary resource{};
		if (DX12ResolveBufferResourceByGpuVa(binding.gpuVirtualAddress, 1, &resource)) {
			descriptor.resource = resource.resource;
			descriptor.viewResourceGeneration = resource.resourceGeneration;
			descriptor.hasResourceDesc = resource.hasResourceDesc;
			descriptor.resourceDesc = resource.resourceDesc;
			descriptor.resourceOffset = resource.resourceOffset;
			descriptor.gpuVirtualAddress = binding.gpuVirtualAddress;
			descriptor.viewSize = resource.resourceDesc.Width - resource.resourceOffset;
		}
	}
}

static void WriteMetadataBinding(DX12FrameResourceBinding binding, DX12ResourceDumpIndexWriter *descriptions = nullptr,
	const DX12FrameOutputBinding *output = nullptr, const char *note = "gpu_copy_not_requested")
{
	ResolveRootBufferMetadata(binding);
	const auto &descriptor = binding.descriptor;
	const UINT64 offset = descriptor.bufferViewBytes ? descriptor.bufferViewOffset : descriptor.resourceOffset;
	const UINT64 bytes = descriptor.bufferViewBytes ? descriptor.bufferViewBytes : descriptor.viewSize;
	if (descriptions) {
		DumpTask task;
		task.sourceKind = output ? DumpTaskSource::Output : DumpTaskSource::Descriptor;
		if (output)
			task.outputBinding = *output;
		task.binding = binding;
		descriptions->WriteIndexRow(nullptr, "metadata", task, descriptor.resourceDesc, offset, bytes,
			static_cast<D3D12_RESOURCE_STATES>(descriptor.currentState), descriptor.hasCurrentState,
			nullptr, nullptr, note);
		return;
	}
	DX12FrameAnalysisManifest::WriteResourceBinding(binding, descriptor.resourceDesc, offset, bytes,
		static_cast<D3D12_RESOURCE_STATES>(descriptor.currentState), descriptor.hasCurrentState,
		nullptr, "metadata", "gpu_copy_not_requested");
}

static bool HandleTextureDescription(unsigned options, const DX12FrameResourceBinding &binding,
	const DX12FrameOutputBinding *output, DX12ResourceDumpIndexWriter &writer)
{
	using namespace DX12AnalysisOptions;
	if (!(options & Description))
		return false;
	if (!IsTextureResourceDimension(binding.descriptor.resourceDesc.Dimension))
		return !HasAnyTextureFormat(options);
	if (!writer.PinTexture(binding, output)) {
		WriteMetadataBinding(binding, &writer, output, "unavailable_allocation");
		return true;
	}
	if (HasAnyTextureFormat(options))
		return false;
	WriteMetadataBinding(binding, &writer, output);
	return true;
}

static DX12FrameAnalysisDumpResult DumpCurrentFrameResources(const wchar_t *dir, UINT64 captureId)
{
	DX12FrameAnalysisDumpResult result;
	if (!dir)
	{
		result.reason = "missing_directory";
		return result;
	}
	const auto dumpStartClock = std::chrono::steady_clock::now();

	std::vector<DX12FrameResourceBinding> bindings;
	DX12BindingResourceExport::GetCurrentFrameResourceBindings(&bindings);
	std::vector<DX12FrameIaBufferBinding> iaBuffers;
	DX12BindingFrameExport::GetCurrentFrameIaBuffersWithResourceBindings(&iaBuffers, bindings);
	std::vector<DX12FrameOutputBinding> outputBindings;
	DX12BindingResourceExport::GetCurrentFrameOutputBindings(&outputBindings);

	if (DX12Mcp::MetadataOnlyFrame(dir)) {
		for (const auto &binding : bindings)
			WriteMetadataBinding(binding);
		for (auto &buffer : iaBuffers) {
			if (!buffer.resolved)
				buffer.resolved = DX12BindingFrameExport::ResolveIaBufferResourceSummary(buffer, &buffer.resource);
			const auto &resource = buffer.resource;
			DX12FrameAnalysisManifest::WriteIaBinding(buffer, resource.resourceDesc, buffer.viewOffset,
				buffer.viewSize, static_cast<D3D12_RESOURCE_STATES>(resource.currentState),
				resource.hasCurrentState, nullptr);
		}
		for (const auto &output : outputBindings)
			WriteMetadataBinding(DX12ResourceDumpCore::ResourceBindingFromOutputBinding(output));
		DX12FrameAnalysis::LogJsonFunc("McpMetadataOnly",
			"\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu", bindings.size(), iaBuffers.size(), outputBindings.size());
		result.ok = true;
		return result;
	}

	wchar_t resourceDir[MAX_PATH];
	wcsncpy_s(resourceDir, dir, _TRUNCATE);
	if (!DX12ResourceDumpCore::EnsureDirectory(resourceDir)) {
		DX12FrameAnalysis::LogJsonFunc("ResourceDump",
			"\"status\":\"failed\",\"reason\":\"resource_dir_create_failed\",\"error\":%lu",
			GetLastError());
		result.failed = 1;
		result.reason = "resource_dir_create_failed";
		return result;
	}
	const auto selection = DX12AnalysisOptions::Snapshot();
	const bool shareDupes = selection.AnyHasFlag(DX12AnalysisOptions::ShareDeduped);
	wchar_t dedupeDir[MAX_PATH];
	if (!DX12ResourceDumpCore::GetDedupedDirectory(dir, shareDupes, dedupeDir, ARRAYSIZE(dedupeDir))) {
		const DWORD error = GetLastError();
		DX12FrameAnalysis::LogJsonFunc("ResourceDump",
			"\"status\":\"failed\",\"reason\":\"dedupe_dir_create_failed\",\"error\":%lu", error);
		result.failed = 1;
		result.reason = "dedupe_dir_create_failed";
		return result;
	}

	DX12ResourceDumpIndexWriter indexWriter(dedupeDir, captureId, selection);
	if (selection.settings.options != DX12AnalysisOptions::DefaultOptions || !selection.masks[0].empty() || !selection.masks[1].empty()) {
		using namespace DX12AnalysisOptions;
		std::erase_if(iaBuffers, [&](const auto &buffer) {
			const unsigned opts = selection.Options(buffer.drawId, 0);
			if (!(opts & (buffer.role == "VB" ? Vb : Ib)))
				return true;
			if (BufferFormats(opts))
				return false;
			if (opts & Description) {
				DumpTask task;
				task.sourceKind = DumpTaskSource::InputAssembler;
				task.iaBuffer = buffer;
				auto &ia = task.iaBuffer;
				if (!ia.resolved)
					ia.resolved = DX12BindingFrameExport::ResolveIaBufferResourceSummary(ia, &ia.resource);
				indexWriter.WriteIndexRow(nullptr, "metadata", task, ia.resource.resourceDesc, ia.viewOffset, ia.viewSize,
					static_cast<D3D12_RESOURCE_STATES>(ia.resource.currentState), ia.resource.hasCurrentState,
					nullptr, nullptr, "gpu_copy_not_requested");
			}
			return true;
		});
		std::erase_if(outputBindings, [&](const auto &binding) {
			const unsigned opts = selection.Options(binding.drawId, binding.dispatchId);
			if (!(opts & DX12ResourceDumpCore::BindingOption(binding.kind)))
				return true;
			const auto dim = binding.descriptor.resourceDesc.Dimension;
			if (dim == D3D12_RESOURCE_DIMENSION_BUFFER)
				return !BufferFormats(opts);
			return (opts & Description) && HandleTextureDescription(opts,
				DX12ResourceDumpCore::ResourceBindingFromOutputBinding(binding), &binding, indexWriter);
		});
		std::erase_if(bindings, [&](const auto &binding) {
			const auto kind = DX12ResourceDumpCore::BindingOption(DX12ResourceDumpCore::BindingKindName(binding));
			const unsigned opts = selection.Options(binding.drawId, binding.dispatchId);
			const bool buffer = binding.rootDescriptor || binding.descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
			if (opts == DefaultOptions)
				return false;
			if (!(opts & kind))
				return true;
			if (!buffer)
				return HandleTextureDescription(opts, binding, nullptr, indexWriter);
			if (BufferFormats(opts))
				return false;
			if (opts & Description)
				WriteMetadataBinding(binding, &indexWriter);
			return true;
		});
	}

	constexpr UINT64 frameReadbackBudget = 0;
	UINT64 frameReadbackBytes = 0;
	const char *dumpMode = DX12RuntimeState::IsModMode() ? "Mod" : "Hunting";
	DX12FrameAnalysis::LogJsonFunc("ResourceDump",
		"\"mode\":\"%s\",\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu,\"frameReadbackBudget\":%llu,\"unsafeCopy\":%u,\"gpuCopy\":%u,\"stateTracking\":1",
		dumpMode,
		bindings.size(), iaBuffers.size(), outputBindings.size(),
		static_cast<unsigned long long>(frameReadbackBudget),
		1,
		1);
	DX12_LOG("DX12ResourceDump",
		"\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu,\"frameReadbackBudget\":%llu",
		bindings.size(), iaBuffers.size(), outputBindings.size(),
		static_cast<unsigned long long>(frameReadbackBudget));

	ID3D12CommandQueue *queue = DX12CommandQueueState::Acquire();
	ID3D12Device *device = nullptr;
	if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
		DX12FrameAnalysis::LogJsonFunc("ResourceDump",
			"\"status\":\"failed\",\"reason\":\"missing_command_queue\"");
		if (queue)
			queue->Release();
		result.failed = 1;
		result.reason = "missing_command_queue";
		return result;
	}

	std::vector<DumpTask> tasks;
	std::vector<DumpTask> duplicateTasks;
	std::vector<DumpTask> skippedTasks;
	std::unordered_map<std::string, size_t> canonicalTaskByKey;
	UINT duplicates = 0;
	UINT candidateCbv = 0;
	UINT candidateSrv = 0;
	UINT candidateUav = 0;
	UINT candidateTextures = 0;
	UINT candidateRtv = 0;
	UINT candidateDsv = 0;
	UINT bindingTasksQueued = 0;
	UINT iaTasksQueued = 0;
	UINT outputTasksQueued = 0;
	UINT resourceTasksQueued = 0;
	UINT iaCandidates = 0;
	UINT iaResolvedCandidates = 0;
	UINT iaDuplicateAliases = 0;
	UINT iaKeyBuildFailures = 0;
	UINT untrackedDescriptorSlots = 0;
	UINT untrackedComputeUavSlots = 0;
	UINT computeBindingCandidates = 0;
	UINT computeBufferBindingCandidates = 0;
	UINT computeBindingResolved = 0;
	UINT computeCbvBufferCandidates = 0;
	UINT computeSrvBufferCandidates = 0;
	UINT computeUavBufferCandidates = 0;

	std::unordered_map<uint64_t, ShaderSrvDeclarationMask> declaredSrvCache;
	UINT skippedUndeclaredPixelSrvs = 0;
	const int configuredIniParamsReg = DX12GetShaderExportConfig().iniParamsRegister;

	for (const DX12FrameResourceBinding &binding : bindings) {
		if (configuredIniParamsReg >= 0 &&
			binding.registerSpace == 0 &&
			binding.shaderRegister == static_cast<UINT>(configuredIniParamsReg) &&
			(binding.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
			 binding.descriptor.kind == DescriptorKind::SRV)) {
			continue;
		}
		if (DX12ResourceDump::IsComputeCbvSrvUavBinding(binding)) {
			computeBindingCandidates++;
			if (binding.hasDescriptor)
				computeBindingResolved++;
			if (DX12ResourceDump::IsComputeCbvSrvUavBufferBinding(binding)) {
				computeBufferBindingCandidates++;
				if (binding.descriptor.kind == DescriptorKind::CBV)
					computeCbvBufferCandidates++;
				else if (binding.descriptor.kind == DescriptorKind::SRV)
					computeSrvBufferCandidates++;
				else if (binding.descriptor.kind == DescriptorKind::UAV)
					computeUavBufferCandidates++;
			}
		}
		if (ShouldSkipUndeclaredPixelSrv(binding, declaredSrvCache)) {
			skippedUndeclaredPixelSrvs++;
			continue;
		}
		if (!DX12ResourceDumpPolicy::ShouldDumpBinding(binding)) {
			if (!binding.hasDescriptor && !binding.rootDescriptor &&
					(binding.bindSpace == "compute_cbv_srv_uav" ||
					 binding.bindSpace == "graphics_cbv_srv_uav")) {
				DumpTask skipped;
				skipped.sourceKind = DumpTaskSource::Descriptor;
				skipped.binding = binding;
				skipped.skipNote = "untracked_descriptor";
				skippedTasks.push_back(std::move(skipped));
				untrackedDescriptorSlots++;
				if (binding.bindSpace == "compute_cbv_srv_uav" &&
						binding.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
					untrackedComputeUavSlots++;
			}
			continue;
		}
		const char *bindingKind = DX12ResourceDumpCore::BindingKindName(binding);
		if (!strcmp(bindingKind, DescriptorKind::CBV.data()))
			candidateCbv++;
		else if (!strcmp(bindingKind, DescriptorKind::SRV.data()))
			candidateSrv++;
		else if (!strcmp(bindingKind, DescriptorKind::UAV.data()))
			candidateUav++;
		if (binding.descriptor.hasResourceDesc &&
			IsTextureResourceDimension(binding.descriptor.resourceDesc.Dimension))
			candidateTextures++;
		if (!binding.hasDescriptor && !binding.rootDescriptor) {
			DumpTask skipped;
			skipped.binding = binding;
			skipped.skipNote = "untracked_descriptor";
			skippedTasks.push_back(std::move(skipped));
			continue;
		}

		char key[128];
		if (binding.rootDescriptor) {
			sprintf_s(key, "root|0x%llx",
				static_cast<unsigned long long>(binding.gpuVirtualAddress));
		} else {
			DX12ResourceDumpNaming::BuildBindingDedupeKeyForCurrentMode(binding, key, ARRAYSIZE(key));
		}
		auto canonicalIt = canonicalTaskByKey.find(key);
		if (canonicalIt != canonicalTaskByKey.end()) {
			DumpTask duplicate;
			duplicate = tasks[canonicalIt->second];
			duplicate.readback = nullptr;
			duplicate.resolveTarget = nullptr;
			duplicate.sourceRetained = false;
			duplicate.keepReadbackAlive = false;
			duplicate.binding = binding;
			if (binding.rootDescriptor) {
				duplicate.binding.hasDescriptor = true;
				duplicate.binding.descriptor = tasks[canonicalIt->second].binding.descriptor;
			}
			duplicate.sourceKind = DumpTaskSource::Descriptor;
			duplicate.captureFrameNumber = binding.captureFrameNumber;
			duplicate.dedupeKey = key;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(duplicate, fileName, ARRAYSIZE(fileName));
			duplicate.fileName = fileName;
			duplicate.skipNote = "already_dumped";
			duplicateTasks.push_back(std::move(duplicate));
			duplicates++;
			continue;
		}

		DumpTask task;
		task.dumpMipmaps = selection.settings.dumpMipmaps;
		if (DX12ResourceDumpPrepare::PrepareDescriptorTaskForCurrentMode(device, binding, &task, &frameReadbackBytes)) {
			task.captureFrameNumber = binding.captureFrameNumber;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(task, fileName, ARRAYSIZE(fileName));
			task.fileName = fileName;
			task.dedupeKey = key;
			canonicalTaskByKey.emplace(task.dedupeKey, tasks.size());
			bindingTasksQueued++;
			tasks.push_back(std::move(task));
		} else {
			if (task.skipNote == nullptr)
				task.skipNote = "unsupported_or_no_resource_pointer";
			skippedTasks.push_back(std::move(task));
		}
	}
	DX12FrameAnalysis::LogJsonFunc("ResourceDumpComputeBindingsCollected",
		"\"bindings\":%u,\"resolved\":%u,\"buffer_bindings\":%u,\"cbv_buffers\":%u,\"srv_buffers\":%u,\"uav_buffers\":%u,\"queued_so_far\":%u,\"untracked_compute_uav\":%u",
		computeBindingCandidates,
		computeBindingResolved,
		computeBufferBindingCandidates,
		computeCbvBufferCandidates,
		computeSrvBufferCandidates,
		computeUavBufferCandidates,
		bindingTasksQueued,
		untrackedComputeUavSlots);

	for (const DX12FrameIaBufferBinding &buffer : iaBuffers) {
		iaCandidates++;
		DX12BufferResourceSummary iaResource = {};
		const bool iaResolved =
			DX12BindingFrameExport::ResolveIaBufferResourceSummary(buffer, &iaResource);
		if (iaResolved)
			iaResolvedCandidates++;
		char key[128];
		const bool keyBuilt = DX12ResourceDumpNaming::BuildIaBufferDedupeKey(
			buffer, &iaResource, iaResolved, key, ARRAYSIZE(key));
		if (!keyBuilt) {
			iaKeyBuildFailures++;
			DumpTask skipped;
			skipped.sourceKind = DumpTaskSource::InputAssembler;
			skipped.iaBuffer = buffer;
			skipped.skipNote = "ia_dedupe_key_build_failed";
			DX12FrameAnalysis::LogJsonFunc("IaBindingPrepareSkipped",
				"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"resolved\":%u,\"note\":\"%s\"",
				static_cast<unsigned long long>(buffer.eventSerial),
				buffer.role.c_str(),
				static_cast<unsigned long long>(buffer.viewGpuVa),
				static_cast<unsigned long long>(buffer.viewSize),
				static_cast<unsigned long long>(buffer.drawGpuVa),
				static_cast<unsigned long long>(buffer.drawSize),
				buffer.format,
				buffer.stride,
				iaResolved ? 1 : 0,
				skipped.skipNote);
			skippedTasks.push_back(std::move(skipped));
			continue;
		}
		auto canonicalIt = canonicalTaskByKey.find(key);
		if (canonicalIt != canonicalTaskByKey.end()) {
			DumpTask duplicate;
			duplicate = tasks[canonicalIt->second];
			duplicate.readback = nullptr;
			duplicate.resolveTarget = nullptr;
			duplicate.sourceRetained = false;
			duplicate.keepReadbackAlive = false;
			duplicate.sourceKind = DumpTaskSource::InputAssembler;
			duplicate.iaBuffer = buffer;
			duplicate.captureFrameNumber = buffer.captureFrameNumber;
			duplicate.dedupeKey = key;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(duplicate, fileName, ARRAYSIZE(fileName));
			duplicate.fileName = fileName;
			duplicate.skipNote = "already_dumped";
			duplicateTasks.push_back(std::move(duplicate));
			duplicates++;
			iaDuplicateAliases++;
			continue;
		}

		DumpTask task;
		if (DX12ResourceDumpPrepare::PrepareIaBufferTaskForCurrentMode(device, buffer, &task, &frameReadbackBytes)) {
			task.captureFrameNumber = buffer.captureFrameNumber;
			wchar_t fileName[MAX_PATH];
			DX12BindingFrameExport::BuildIaBufferFileName(buffer, fileName, ARRAYSIZE(fileName));
			task.fileName = fileName;
			task.dedupeKey = key;
			canonicalTaskByKey.emplace(task.dedupeKey, tasks.size());
			iaTasksQueued++;
			tasks.push_back(std::move(task));
		} else {
			task.sourceKind = DumpTaskSource::InputAssembler;
			task.iaBuffer = buffer;
			if (task.skipNote == nullptr)
				task.skipNote = buffer.resolved ? "unsupported_or_no_resource_pointer" : "unresolved_gpu_va";
			if (task.skipNote && !strcmp(task.skipNote, "unresolved_gpu_va")) {
				UINT64 nearestBegin = 0;
				UINT64 nearestEnd = 0;
				UINT64 nearestResource = 0;
				const UINT64 diagnoseSize = buffer.viewSize ? buffer.viewSize :
					(buffer.drawSize ? buffer.drawSize : 1);
				const char *reason = DX12DiagnoseBufferResolveByGpuVa(
					buffer.viewGpuVa,
					diagnoseSize,
					&nearestBegin,
					&nearestEnd,
					&nearestResource);
				DX12FrameAnalysis::LogJsonFunc("IaBindingPrepareSkipped",
					"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"resolved\":%u,\"reason\":\"%s\",\"nearest_begin\":\"0x%llx\",\"nearest_end\":\"0x%llx\",\"nearest_resource\":\"0x%llx\",\"note\":\"%s\"",
					static_cast<unsigned long long>(buffer.eventSerial),
					buffer.role.c_str(),
					static_cast<unsigned long long>(buffer.viewGpuVa),
					static_cast<unsigned long long>(buffer.viewSize),
					static_cast<unsigned long long>(buffer.drawGpuVa),
					static_cast<unsigned long long>(buffer.drawSize),
					buffer.format,
					buffer.stride,
					iaResolved ? 1 : 0,
					reason ? reason : "",
					static_cast<unsigned long long>(nearestBegin),
					static_cast<unsigned long long>(nearestEnd),
					static_cast<unsigned long long>(nearestResource),
					task.skipNote);
			} else {
				DX12FrameAnalysis::LogJsonFunc("IaBindingPrepareSkipped",
					"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"resolved\":%u,\"note\":\"%s\"",
					static_cast<unsigned long long>(buffer.eventSerial),
					buffer.role.c_str(),
					static_cast<unsigned long long>(buffer.viewGpuVa),
					static_cast<unsigned long long>(buffer.viewSize),
					static_cast<unsigned long long>(buffer.drawGpuVa),
					static_cast<unsigned long long>(buffer.drawSize),
					buffer.format,
					buffer.stride,
					iaResolved ? 1 : 0,
					task.skipNote);
			}
			skippedTasks.push_back(std::move(task));
		}
	}
	DX12FrameAnalysis::LogJsonFunc("IaBindingsCollected",
		"\"candidates\":%u,\"resolved\":%u,\"queued\":%u,\"duplicate_aliases\":%u,\"key_failures\":%u,\"skipped_so_far\":%zu",
		iaCandidates,
		iaResolvedCandidates,
		iaTasksQueued,
		iaDuplicateAliases,
		iaKeyBuildFailures,
		skippedTasks.size());

	for (const DX12FrameOutputBinding &output : outputBindings) {
		DX12FrameResourceBinding binding = DX12ResourceDumpCore::ResourceBindingFromOutputBinding(output);
		if (!DX12ResourceDumpPolicy::ShouldDumpBinding(binding)) {
			DumpTask skipped;
			skipped.sourceKind = DumpTaskSource::Output;
			skipped.outputBinding = output;
			skipped.binding = binding;
			skipped.skipNote = output.hasDescriptor ?
				"unsupported_or_no_resource_pointer" : "untracked_output_descriptor";
			skippedTasks.push_back(std::move(skipped));
			continue;
		}
		if (binding.descriptor.kind == DescriptorKind::RTV)
			candidateRtv++;
		else if (binding.descriptor.kind == DescriptorKind::DSV)
			candidateDsv++;
		if (binding.descriptor.hasResourceDesc &&
			IsTextureResourceDimension(binding.descriptor.resourceDesc.Dimension))
			candidateTextures++;

		char key[160];
		DX12ResourceDumpNaming::BuildOutputDedupeKeyForCurrentMode(output, binding, key, ARRAYSIZE(key));
		auto canonicalIt = canonicalTaskByKey.find(key);
		if (canonicalIt != canonicalTaskByKey.end()) {
			DumpTask duplicate;
			duplicate = tasks[canonicalIt->second];
			duplicate.readback = nullptr;
			duplicate.resolveTarget = nullptr;
			duplicate.sourceRetained = false;
			duplicate.keepReadbackAlive = false;
			duplicate.sourceKind = DumpTaskSource::Output;
			duplicate.outputBinding = output;
			duplicate.binding = binding;
			duplicate.captureFrameNumber = output.captureFrameNumber;
			duplicate.dedupeKey = key;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(duplicate, fileName, ARRAYSIZE(fileName));
			duplicate.fileName = fileName;
			duplicate.skipNote = "already_dumped";
			duplicateTasks.push_back(std::move(duplicate));
			duplicates++;
			continue;
		}

		DumpTask task;
		task.dumpMipmaps = selection.settings.dumpMipmaps;
		if (DX12ResourceDumpPrepare::PrepareDescriptorTaskForCurrentMode(device, binding, &task, &frameReadbackBytes)) {
			task.sourceKind = DumpTaskSource::Output;
			task.outputBinding = output;
			task.captureFrameNumber = output.captureFrameNumber;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(task, fileName, ARRAYSIZE(fileName));
			task.fileName = fileName;
			task.dedupeKey = key;
			canonicalTaskByKey.emplace(task.dedupeKey, tasks.size());
			outputTasksQueued++;
			tasks.push_back(std::move(task));
		} else {
			task.sourceKind = DumpTaskSource::Output;
			task.outputBinding = output;
			if (!task.source)
				task.binding = binding;
			if (task.skipNote == nullptr)
				task.skipNote = "unsupported_or_no_resource_pointer";
			skippedTasks.push_back(std::move(task));
		}
	}

	DX12FrameAnalysis::LogJsonFunc("ResourceDumpDiscoverySkipped",
		"\"reason\":\"single_frame_event_scope\",\"metadataDescriptors\":0,\"trackedResources\":0");
	DX12FrameAnalysis::LogJsonFunc("ResourceDumpTasksQueued",
		"\"tasks\":%zu,\"binding\":%u,\"ia\":%u,\"output\":%u,\"metadataTexture\":%u,\"metadataBuffer\":%u,\"metadataTextureBytes\":%llu,\"metadataBufferBytes\":%llu,\"metadataCbvBuffer\":%u,\"metadataCbvBufferBytes\":%llu,\"metadataSrvUavBuffer\":%u,\"metadataSrvUavBufferBytes\":%llu,\"resource\":%u,\"duplicates\":%u,\"skippedSoFar\":%zu",
		tasks.size(), bindingTasksQueued, iaTasksQueued, outputTasksQueued,
		0u, 0u,
		0ull,
		0ull,
		0u,
		0ull,
		0u,
		0ull,
		resourceTasksQueued, duplicates, skippedTasks.size());

	UINT dumpedTextures = 0;
	UINT dumpedBuffers = 0;
	UINT failed = 0;
	UINT linked = 0;
	UINT skipped = 0;
	UINT skippedDiscoveryDuplicates = 0;
	UINT skippedAbortedDuplicateAliases = 0;
	UINT copiedTasks = 0;
	UINT copyFailedTasks = 0;
	UINT directMapTasks = 0;
	UINT computeBindingFilesDumped = 0;
	UINT computeBindingFilesLinked = 0;
	UINT computeBindingFilesSkipped = 0;
	UINT computeBindingFilesFailed = 0;
	bool readbackCopyOk = true;
	bool copyBatchAborted = false;
	std::vector<std::vector<DumpTask *>> aliases(tasks.size());
	auto selectFormats = [&](DumpTask &task) {
		const bool ia = task.sourceKind == DumpTaskSource::InputAssembler;
		const unsigned options = ia ? selection.Options(task.iaBuffer.drawId, 0) :
			selection.Options(task.binding.drawId, task.binding.dispatchId);
		task.callOptions = options;
		task.bufferFormats = DX12AnalysisOptions::BufferFormats(options);
		task.textureFormats = DX12AnalysisOptions::TextureFormats(options);
	};
	for (DumpTask &alias : duplicateTasks) {
		if (!IsDiscoveryDuplicateTask(alias)) {
			selectFormats(alias);
			aliases[canonicalTaskByKey.at(alias.dedupeKey)].push_back(&alias);
		}
	}
	const bool holdMode = (selection.settings.options & DX12AnalysisOptions::Hold) != 0;
	const UINT holdFrame = DX12FrameAnalysisState::CurrentFrameNumber();
	const std::wstring dirPrefix = std::wstring(dir) + L"\\";
	const std::wstring dedupePrefix = std::wstring(dedupeDir) + L"\\";
	int64_t linkTotalUs = 0;
	std::vector<FrameLogEntry> frameLogEntries;
	std::unordered_map<ID3D12Resource *, std::pair<bool, uint64_t>> liveDHashByRes;
	auto emitPerCallLinks = [&](const DumpTask &task) {
		using namespace DX12AnalysisOptions;
		const auto linkStart = std::chrono::steady_clock::now();
		const bool useSymlink = (task.callOptions & Symlink) != 0;
		const uint32_t resHash = DX12ResourceDumpFileWriter::HuntHashForTask(task);
		auto linkOne = [&](const std::wstring &dedupedName) {
			if (dedupedName.empty())
				return;
			const auto dot = dedupedName.rfind(L'.');
			const wchar_t *ext = dot != std::wstring::npos ? dedupedName.c_str() + dot + 1 : L"bin";
			wchar_t linkName[MAX_PATH] = {};
			DX12ResourceDumpNaming::BuildPerCallLinkName(
				task, task.callOptions, holdMode, holdFrame, ext, linkName, ARRAYSIZE(linkName), resHash);
			if (!linkName[0])
				return;
			const char *kind = DX12ResourceDumpFileWriter::CreateDedupedFileLink(
				dirPrefix + linkName, dedupePrefix + dedupedName, useSymlink);
			if (kind) {
				DX12FrameAnalysis::LogCaptureFunc(captureId, "PerCallLink",
					"\"kind\":\"%s\",\"link\":\"%S\",\"target\":\"%S\"",
					kind, linkName, dedupedName.c_str());
			}
		};
		linkOne(task.primaryFile);
		if (!task.jpegFile.empty() && task.jpegFile != task.primaryFile)
			linkOne(task.jpegFile);
		if (!task.textFile.empty() && task.textFile != task.primaryFile)
			linkOne(task.textFile);
		if (!task.descriptionFile.empty())
			linkOne(task.descriptionFile);
		linkTotalUs += std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now() - linkStart).count();
	};
	DX12ResourceDumpFileWriter::TextViews textViews;
	std::set<std::pair<std::wstring, std::wstring>> loggedFileDumps;
	auto recordTaskShaderUsage = [&](const DumpTask &task) {
		auto forEachShader = [](const DX12PsoShaderInfo &info, auto &&fn) {
			if (info.hasVS && info.vs) fn(info.vs);
			if (info.hasPS && info.ps) fn(info.ps);
			if (info.hasCS && info.cs) fn(info.cs);
			if (info.extraGraphics) {
				if (info.extraGraphics->geometry.hash) fn(info.extraGraphics->geometry.hash);
				if (info.extraGraphics->domain.hash) fn(info.extraGraphics->domain.hash);
				if (info.extraGraphics->hull.hash) fn(info.extraGraphics->hull.hash);
			}
		};
		if (task.sourceKind == DumpTaskSource::Output) {
			const uint32_t resHash = DX12ResourceDumpFileWriter::HuntHashForTask(task);
			if (!resHash)
				return;
			const bool isDepth = task.outputBinding.kind == DescriptorKind::DSV;
			uint32_t contFlags = 0, origHash = 0;
			bool cont = false;
			if (task.source)
				DX12GetResourceHashContamination(task.source, &contFlags, &cont, &origHash);
			forEachShader(task.outputBinding.shaderInfo, [&](UINT64 sh) {
				DX12RecordShaderOutputUsage(sh, isDepth, resHash);
			});
			DX12RecordResourceUsageSummary(isDepth ? "DepthTarget" : "RenderTarget",
				resHash, origHash, cont, task.desc);
			return;
		}
		if (task.sourceKind == DumpTaskSource::Descriptor) {
			const char *kind = DX12ResourceDumpCore::BindingKindName(task.binding);
			const char *prefix = (kind && !strcmp(kind, DescriptorKind::SRV.data())) ? "t" :
				(kind && !strcmp(kind, DescriptorKind::UAV.data())) ? "u" :
				(kind && !strcmp(kind, DescriptorKind::CBV.data())) ? "cb" : nullptr;
			if (!prefix)
				return;
			uint32_t resHash = task.isTexture ?
				DX12ResourceDumpFileWriter::HuntHashForTask(task) :
				task.binding.descriptor.huntHash;
			if (!resHash)
				resHash = DX12ResourceDumpNaming::DescriptorHuntHash(task.binding, task.copyBytes);
			if (!resHash)
				return;
			uint32_t contFlags = 0, origHash = 0;
			bool cont = false;
			if (task.source)
				DX12GetResourceHashContamination(task.source, &contFlags, &cont, &origHash);
			forEachShader(task.binding.shaderInfo, [&](UINT64 sh) {
				DX12RecordShaderRuntimeUsage(sh, prefix, task.binding.shaderRegister, resHash);
			});
			const char *summaryTag = (!strcmp(prefix, "u")) ? "UAV" : "Register";
			DX12RecordResourceUsageSummary(summaryTag, resHash, origHash, cont, task.desc);
		}
	};
	auto logFiles = [&](DumpTask &task, const char *status, const char *note) {
		recordTaskShaderUsage(task);
		if (loggedFileDumps.emplace(task.primaryFile, task.textFile).second)
			DX12FrameAnalysisManifest::WriteFileDump(task.primaryFile.c_str(), task.textFile.c_str(),
				task.isTexture, task.copyBytes, status, note);
		if (!task.jpegFile.empty() && task.jpegFile != task.primaryFile &&
			loggedFileDumps.emplace(task.jpegFile, L"").second) {
			DX12FrameAnalysisManifest::WriteFileDump(task.jpegFile.c_str(), L"",
				true, task.copyBytes, status, "jpeg_preview");
		}
		const wchar_t *dscName = indexWriter.WriteIndexRow(nullptr, status, task, task.desc,
			task.sourceOffset, task.copyBytes, task.sourceState, task.stateKnown,
			task.fileName.c_str(), task.primaryFile.c_str(), note, task.textFile.c_str());
		if (dscName && dscName[0])
			task.descriptionFile = dscName;
		emitPerCallLinks(task);

		FrameLogEntry entry;
		entry.captureFrame = task.captureFrameNumber ? task.captureFrameNumber : holdFrame;
		entry.resourceHash = DX12ResourceDumpFileWriter::HuntHashForTask(task);
		entry.primaryFile = task.primaryFile;
		entry.textFile = task.textFile;
		entry.descriptionFile = task.descriptionFile;
		ID3D12Resource *resPtr = task.source;
		if (task.sourceKind == DumpTaskSource::InputAssembler) {
			entry.eventSerial = task.iaBuffer.eventSerial;
			entry.drawId = task.iaBuffer.drawId;
			entry.shaderInfo = task.iaBuffer.shaderInfo;
			entry.kind = task.iaBuffer.role;
			entry.slot = task.iaBuffer.role == IaBufferRole::IB ? "ib" : ("vb" + std::to_string(task.iaBuffer.slot));
			if (!resPtr)
				resPtr = task.iaBuffer.resource.resource;
		} else if (task.sourceKind == DumpTaskSource::Output) {
			entry.eventSerial = task.outputBinding.eventSerial;
			entry.drawId = task.outputBinding.drawId;
			entry.dispatchId = task.outputBinding.dispatchId;
			entry.shaderInfo = task.outputBinding.shaderInfo;
			entry.kind = task.outputBinding.kind;
			entry.slot = task.outputBinding.kind == DescriptorKind::DSV ? "oD" : ("o" + std::to_string(task.outputBinding.slot));
			if (!resPtr)
				resPtr = task.outputBinding.descriptor.resource;
		} else {
			entry.eventSerial = task.binding.eventSerial;
			entry.drawId = task.binding.drawId;
			entry.dispatchId = task.binding.dispatchId;
			entry.shaderInfo = task.binding.shaderInfo;
			entry.kind = DX12ResourceDumpCore::BindingKindName(task.binding);
			char semSlot[32] = {};
			if (DX12ResourceDumpPolicy::BuildSemanticSlot(task.binding, semSlot, ARRAYSIZE(semSlot)))
				entry.slot = semSlot;
			else
				entry.slot = "r" + std::to_string(task.binding.rootParameterIndex);
			if (!resPtr)
				resPtr = task.binding.descriptor.resource;
		}
		if (resPtr) {
			uint32_t cFlags = 0;
			bool cont = false;
			if (DX12GetResourceHashContamination(resPtr, &cFlags, &cont, &entry.origHash))
				entry.contaminationTag = DX12FormatHashContaminationTag(cFlags, cont);
			if (task.isTexture && task.stateKnown &&
				task.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
				task.desc.DepthOrArraySize == 1 && task.desc.SampleDesc.Count == 1 &&
				!(task.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
				auto [dIt, inserted] = liveDHashByRes.try_emplace(resPtr, false, 0ull);
				if (inserted) {
					const DXGI_FORMAT fmt = DX12ResourceDumpDedupedNamingUtils::TextureFormatForTask(task);
					uint64_t dh = 0;
					const DX12DHashSettings dSettings = DX12DHashGetSettings();
					if (fmt != DXGI_FORMAT_UNKNOWN &&
						DX12DHashGetForTexture(device, resPtr, fmt, task.sourceState, true,
							dSettings.mipSize, false, &dh, 0, UINT_MAX, DX12DHashReadPolicy::Live)) {
						dIt->second = { true, dh };
					}
				}
				if (dIt->second.first) {
					entry.dhash = dIt->second.second;
					entry.hasDhash = true;
				}
			}
		}
		frameLogEntries.push_back(std::move(entry));
	};
	const auto copyStartClock = std::chrono::steady_clock::now();
	const int64_t prepareUs = std::chrono::duration_cast<std::chrono::microseconds>(copyStartClock - dumpStartClock).count();
	copiedTasks = static_cast<UINT>(DX12ResourceDumpGpuCopy::ExecuteReadbackCopyTasks(
		device,
		queue,
		&tasks,
		&readbackCopyOk,
		&copyBatchAborted));
	const auto writeStartClock = std::chrono::steady_clock::now();
	const int64_t copyUs = std::chrono::duration_cast<std::chrono::microseconds>(writeStartClock - copyStartClock).count();
	ApplyIndexedDrawVbVertexCounts(tasks, aliases);
	for (size_t index = 0; index < tasks.size(); ++index) {
		DumpTask &task = tasks[index];
		if (task.isTexture && !task.ready && task.skipNote) {
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.desc, task.sourceOffset,
				task.copyBytes, task.sourceState, task.stateKnown, L"", L"", task.skipNote);
			skipped++;
			continue;
		}
		bool ok = task.directMap || task.copied;
		if (task.directMap)
			directMapTasks++;
		else if (task.ready && task.readback && !task.copied)
			copyFailedTasks++;
		if (!ok && !task.skipNote) {
			task.skipNote = copyBatchAborted ? "copy_aborted" : "copy_execute_failed";
		}
		if (ok) {
			selectFormats(task);
			ok = DX12ResourceDumpFileWriter::MapAndWriteTask(dedupeDir, &task,
				aliases[index], textViews);
		}

		if (ok && task.isTexture)
			dumpedTextures++;
		else if (ok)
			dumpedBuffers++;
		else
			failed++;
		if (DX12ResourceDump::IsComputeCbvSrvUavBufferTask(task)) {
			if (ok)
				computeBindingFilesDumped++;
			else
				computeBindingFilesFailed++;
		}

		if (!ok) {
			if (task.isTexture && (selection.Options(task.binding.drawId, task.binding.dispatchId) & DX12AnalysisOptions::Description))
				indexWriter.WriteIndexRow(nullptr, "skipped", task, task.desc, task.sourceOffset, task.copyBytes,
					task.sourceState, task.stateKnown, nullptr, nullptr, task.skipNote ? task.skipNote : "texture_write_failed");
			continue;
		}

		if (task.skipNote)
			failed++;
		logFiles(task, task.skipNote ? "partial" : "dumped", task.skipNote ? task.skipNote : "");
	}

	DX12FrameAnalysis::LogJsonFunc("ResourceCopyResult",
		"\"gpuCopy\":%u,\"readbackOk\":%u,\"copied\":%u,\"copyFailed\":%u,\"directMap\":%u,\"tasks\":%zu,\"duplicates\":%u,\"streamedWrite\":1",
		1,
		readbackCopyOk ? 1 : 0, copiedTasks, copyFailedTasks, directMapTasks,
		tasks.size(), duplicates);

	for (DumpTask &task : duplicateTasks) {
		if (DX12ResourceDump::IsDiscoveryDuplicateTask(task)) {
			skipped++;
			skippedDiscoveryDuplicates++;
			continue;
		}

		const auto canonical = canonicalTaskByKey.find(task.dedupeKey);
		if (task.isTexture && canonical != canonicalTaskByKey.end()) {
			const DumpTask &source = tasks[canonical->second];
			task.enhancedLayout = source.enhancedLayout;
			task.sourceState = source.sourceState;
			task.stateKnown = source.stateKnown;
			if (!source.ready && source.skipNote) {
				indexWriter.WriteIndexRow(nullptr, "skipped", task, task.desc, task.sourceOffset,
					task.copyBytes, task.sourceState, task.stateKnown, L"", L"", source.skipNote);
				skipped++;
				continue;
			}
		}
		if (task.primaryFile.empty()) {
			if (copyBatchAborted) {
				skipped++;
				skippedAbortedDuplicateAliases++;
				if (task.sourceKind == DumpTaskSource::InputAssembler) {
					DX12FrameAnalysis::LogJsonFunc("IaBindingAliasSkipped",
						"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"dedupe_key\":\"%s\",\"note\":\"copy_batch_aborted\"",
						static_cast<unsigned long long>(task.iaBuffer.eventSerial),
						task.iaBuffer.role.c_str(),
						static_cast<unsigned long long>(task.iaBuffer.viewGpuVa),
						static_cast<unsigned long long>(task.iaBuffer.viewSize),
						static_cast<unsigned long long>(task.iaBuffer.drawGpuVa),
						static_cast<unsigned long long>(task.iaBuffer.drawSize),
						task.dedupeKey.c_str());
				}
				continue;
			}
			if (task.sourceKind == DumpTaskSource::InputAssembler) {
				DX12FrameAnalysis::LogJsonFunc("IaBindingAliasMissingCanonicalDump",
					"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"dedupe_key\":\"%s\",\"note\":\"canonical_dedupe_path_missing\"",
					static_cast<unsigned long long>(task.iaBuffer.eventSerial),
					task.iaBuffer.role.c_str(),
					static_cast<unsigned long long>(task.iaBuffer.viewGpuVa),
					static_cast<unsigned long long>(task.iaBuffer.viewSize),
					static_cast<unsigned long long>(task.iaBuffer.drawGpuVa),
					static_cast<unsigned long long>(task.iaBuffer.drawSize),
					task.dedupeKey.c_str());
			}
			failed++;
			continue;
		}

		linked++;
		if (DX12ResourceDump::IsComputeCbvSrvUavBufferTask(task))
			computeBindingFilesLinked++;
		if (task.skipNote)
			failed++;
		logFiles(task, task.skipNote ? "partial" : "linked", task.skipNote ? task.skipNote : "already_dumped");
	}

	for (const DumpTask &task : skippedTasks) {
		skipped++;
		if (DX12ResourceDump::IsComputeCbvSrvUavBufferTask(task))
			computeBindingFilesSkipped++;
		if (task.sourceKind == DumpTaskSource::Descriptor) {
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.binding.descriptor.resourceDesc,
				task.binding.descriptor.resourceOffset, task.binding.descriptor.viewSize,
				task.binding.descriptor.hasCurrentState ?
					static_cast<D3D12_RESOURCE_STATES>(task.binding.descriptor.currentState) :
					DX12ResourceStateTracker::InferDescriptorSourceState(task.binding),
				task.binding.descriptor.hasCurrentState, L"", L"",
				task.skipNote ? task.skipNote : "skipped");
		} else if (task.sourceKind == DumpTaskSource::InputAssembler) {
			DX12FrameAnalysis::LogJsonFunc("IaBindingSkipped",
				"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"note\":\"%s\"",
				static_cast<unsigned long long>(task.iaBuffer.eventSerial),
				task.iaBuffer.role.c_str(),
				static_cast<unsigned long long>(task.iaBuffer.viewGpuVa),
				static_cast<unsigned long long>(task.iaBuffer.viewSize),
				static_cast<unsigned long long>(task.iaBuffer.drawGpuVa),
				static_cast<unsigned long long>(task.iaBuffer.drawSize),
				task.iaBuffer.format,
				task.iaBuffer.stride,
				task.skipNote ? task.skipNote : "skipped");
			continue;
		} else if (task.sourceKind == DumpTaskSource::Output) {
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.binding.descriptor.resourceDesc,
				task.binding.descriptor.resourceOffset, task.binding.descriptor.viewSize,
				task.binding.descriptor.hasCurrentState ?
					static_cast<D3D12_RESOURCE_STATES>(task.binding.descriptor.currentState) :
					DX12ResourceStateTracker::InferDescriptorSourceState(task.binding),
				task.binding.descriptor.hasCurrentState, L"", L"",
				task.skipNote ? task.skipNote : "skipped");
		} else if (task.sourceKind == DumpTaskSource::Resource) {
			const UINT64 skippedOffset = task.copyBytes ? task.sourceOffset : task.binding.descriptor.resourceOffset;
			const UINT64 skippedBytes = task.copyBytes ? task.copyBytes : task.binding.descriptor.viewSize;
			const D3D12_RESOURCE_STATES skippedState = task.stateKnown ?
				task.sourceState :
				(task.binding.descriptor.hasCurrentState ?
					static_cast<D3D12_RESOURCE_STATES>(task.binding.descriptor.currentState) :
					DX12ResourceStateTracker::InferDescriptorSourceState(task.binding));
			const bool skippedStateKnown = task.stateKnown || task.binding.descriptor.hasCurrentState;
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.binding.descriptor.resourceDesc,
				skippedOffset, skippedBytes, skippedState, skippedStateKnown, L"", L"",
				task.skipNote ? task.skipNote : "skipped");
		}
	}

	DX12ResourceDumpPrepare::ReleaseTasks(&tasks);
	DX12ResourceDumpPrepare::ReleaseTasks(&skippedTasks);
	device->Release();
	queue->Release();

	const auto dumpEndClock = std::chrono::steady_clock::now();
	const int64_t totalUs = std::chrono::duration_cast<std::chrono::microseconds>(dumpEndClock - dumpStartClock).count();
	const int64_t writeUs = (std::max<int64_t>)(0,
		std::chrono::duration_cast<std::chrono::microseconds>(dumpEndClock - writeStartClock).count() - linkTotalUs);
	WriteHumanReadableFrameLog(dir, captureId, dumpMode, frameLogEntries,
		dumpedTextures, dumpedBuffers, linked, skipped, failed,
		prepareUs, copyUs, writeUs, linkTotalUs, totalUs);

	DX12FrameAnalysis::LogJsonFunc("ResourceDumpComputeBindingFiles",
		"\"buffer_bindings\":%u,\"dumped\":%u,\"linked\":%u,\"skipped\":%u,\"failed\":%u,\"file_rows\":%u",
		computeBufferBindingCandidates,
		computeBindingFilesDumped,
		computeBindingFilesLinked,
		computeBindingFilesSkipped,
		computeBindingFilesFailed,
		computeBindingFilesDumped + computeBindingFilesLinked);
	// The legacy metadata-only fields stay zero in the resource-file summary.
	DX12FrameAnalysis::LogJsonFunc("ResourceSummary",
		"\"textures\":%u,\"buffers\":%u,\"linked\":%u,\"skipped\":%u,\"duplicates\":%u,\"failed\":%u,\"readbackBytes\":%llu,\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu,\"candidate_cbv\":%u,\"candidate_srv\":%u,\"candidate_uav\":%u,\"candidate_rtv\":%u,\"candidate_dsv\":%u,\"candidate_textures\":%u,\"compute_bindings\":%u,\"compute_buffer_bindings\":%u,\"compute_cbv_buffer_bindings\":%u,\"compute_srv_buffer_bindings\":%u,\"compute_uav_buffer_bindings\":%u,\"compute_binding_file_rows\":%u,\"metadata_texture_candidates\":%u,\"metadata_buffer_candidates\":%u,\"metadata_cbv_buffer_candidates\":%u,\"metadata_srv_buffer_candidates\":%u,\"metadata_uav_buffer_candidates\":%u,\"metadata_prepare_failed\":%u,\"metadata_buffer_copies_queued\":%u,\"metadata_buffer_copy_bytes_queued\":%llu,\"metadata_buffer_copy_budget_skipped\":%u,\"metadata_missing_resource\":%u,\"metadata_missing_resource_desc\":%u,\"metadata_unsupported_kind_or_dimension\":%u,\"untracked_descriptor_slots\":%u,\"untracked_compute_uav_slots\":%u,\"skipped_discovery_duplicate_aliases\":%u,\"skipped_aborted_duplicate_aliases\":%u",
		dumpedTextures, dumpedBuffers, linked, skipped, duplicates, failed,
		static_cast<unsigned long long>(frameReadbackBytes),
		bindings.size(), iaBuffers.size(), outputBindings.size(),
		candidateCbv, candidateSrv, candidateUav, candidateRtv, candidateDsv,
		candidateTextures,
		computeBindingCandidates, computeBufferBindingCandidates,
		computeCbvBufferCandidates, computeSrvBufferCandidates,
		computeUavBufferCandidates, computeBindingFilesDumped + computeBindingFilesLinked,
		0u, 0u,
		0u, 0u,
		0u, 0u,
		0u,
		0ull,
		0u,
		0u, 0u,
		0u,
		untrackedDescriptorSlots, untrackedComputeUavSlots,
		skippedDiscoveryDuplicates, skippedAbortedDuplicateAliases);
	failed += indexWriter.failedDescriptions;
	result.ok = failed == 0;
	result.written = static_cast<size_t>(dumpedTextures) + dumpedBuffers + linked + indexWriter.writtenDescriptions;
	result.skipped = skipped;
	result.failed = failed;
	result.reason = failed == 0 ? "" : "resource_failures";
	return result;
}


};

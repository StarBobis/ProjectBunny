#pragma once


// Top-level resource dump orchestrator.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include "../../Config/DX12ShaderDirectory.h"
#include "../../Core/CommandState/DX12AnalysisOptions.h"
#include <d3d11.h>
#include <set>

class DX12ResourceDump
{
public:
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
	if (binding.descriptor.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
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

	for (const DX12FrameResourceBinding &binding : bindings) {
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
	auto emitPerCallLinks = [&](const DumpTask &task) {
		using namespace DX12AnalysisOptions;
		constexpr unsigned linkTriggers = Symlink | FilenameReg | FilenameHandle | Hold | ShareDeduped;
		if (!(task.callOptions & linkTriggers))
			return;
		const bool useSymlink = (task.callOptions & Symlink) != 0;
		auto linkOne = [&](const std::wstring &dedupedName) {
			if (dedupedName.empty())
				return;
			const auto dot = dedupedName.rfind(L'.');
			const wchar_t *ext = dot != std::wstring::npos ? dedupedName.c_str() + dot + 1 : L"bin";
			wchar_t linkName[MAX_PATH] = {};
			DX12ResourceDumpNaming::BuildPerCallLinkName(
				task, task.callOptions, holdMode, holdFrame, ext, linkName, ARRAYSIZE(linkName));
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
	};
	DX12ResourceDumpFileWriter::TextViews textViews;
	std::set<std::pair<std::wstring, std::wstring>> loggedFileDumps;
	const bool recordShaderUsage = DX12GetShaderExportConfig().dumpUsage;
	auto recordTaskShaderUsage = [&](const DumpTask &task) {
		if (!recordShaderUsage)
			return;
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
			forEachShader(task.outputBinding.shaderInfo, [&](UINT64 sh) {
				DX12RecordShaderOutputUsage(sh, isDepth, resHash);
			});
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
			forEachShader(task.binding.shaderInfo, [&](UINT64 sh) {
				DX12RecordShaderRuntimeUsage(sh, prefix, task.binding.shaderRegister, resHash);
			});
		}
	};
	auto logFiles = [&](const DumpTask &task, const char *status, const char *note) {
		recordTaskShaderUsage(task);
		if (loggedFileDumps.emplace(task.primaryFile, task.textFile).second)
			DX12FrameAnalysisManifest::WriteFileDump(task.primaryFile.c_str(), task.textFile.c_str(),
				task.isTexture, task.copyBytes, status, note);
		if (!task.jpegFile.empty() && task.jpegFile != task.primaryFile &&
			loggedFileDumps.emplace(task.jpegFile, L"").second) {
			DX12FrameAnalysisManifest::WriteFileDump(task.jpegFile.c_str(), L"",
				true, task.copyBytes, status, "jpeg_preview");
		}
		indexWriter.WriteIndexRow(nullptr, status, task, task.desc,
			task.sourceOffset, task.copyBytes, task.sourceState, task.stateKnown,
			task.fileName.c_str(), task.primaryFile.c_str(), note, task.textFile.c_str());
		emitPerCallLinks(task);
	};
	copiedTasks = static_cast<UINT>(DX12ResourceDumpGpuCopy::ExecuteReadbackCopyTasks(
		device,
		queue,
		&tasks,
		&readbackCopyOk,
		&copyBatchAborted));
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

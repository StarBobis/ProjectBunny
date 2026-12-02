#pragma once

// Frame dump index (json/txt) writer.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include <d3d11.h>

class DX12ResourceDumpIndexWriter
{
	const wchar_t *directory;
	UINT64 captureId;
	const DX12AnalysisOptions::Selection &selection;
	std::map<std::wstring, bool> descriptions;
public:
	UINT writtenDescriptions = 0;
	UINT failedDescriptions = 0;

	DX12ResourceDumpIndexWriter(const wchar_t *dir, UINT64 session, const DX12AnalysisOptions::Selection &selected)
		: directory(dir), captureId(session), selection(selected) {}

	const wchar_t *Description(const DumpTask &task, const D3D12_RESOURCE_DESC &recorded)
	{
		if (recorded.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !recorded.Width)
			return nullptr;
		const bool ia = task.sourceKind == DumpTaskSource::InputAssembler;
		if (!ia && (task.sourceKind != DumpTaskSource::Descriptor ||
			DX12ResourceDumpCore::BindingKindName(task.binding) != std::string_view(DescriptorKind::CBV)))
			return nullptr;
		const auto options = ia ? selection.Options(task.iaBuffer.drawId, 0) :
			selection.Options(task.binding.drawId, task.binding.dispatchId);
		const unsigned role = !ia ? DX12AnalysisOptions::Cb :
			task.iaBuffer.role == "VB" ? DX12AnalysisOptions::Vb : DX12AnalysisOptions::Ib;
		if (!(options & DX12AnalysisOptions::Description) || !(options & role))
			return nullptr;
		const auto &descriptor = task.binding.descriptor;
		const auto &iaResource = task.iaBuffer.resource;
		const UINT64 address = ia ? task.iaBuffer.viewGpuVa :
			task.binding.rootDescriptor ? task.binding.gpuVirtualAddress : descriptor.gpuVirtualAddress;
		D3D12_RESOURCE_DESC desc{};
		if (!DX12FrameAnalysis::GetBoundBufferDescription(address, ia ? iaResource.resource : descriptor.resource,
			ia ? iaResource.resourceGeneration : descriptor.viewResourceGeneration,
			ia ? task.iaBuffer.resourceIdentityLimit : task.binding.resourceIdentityLimit, desc)) {
			DX12FrameAnalysis::LogCaptureFunc(captureId, "BufferDescriptionSkipped",
				"\"call_index\":%llu,\"reason\":\"unavailable_allocation\"", ia ? task.iaBuffer.eventSerial : task.binding.eventSerial);
			return nullptr;
		}
		// Distinct payloads can describe the same allocation. Identical view bytes
		// can also belong to allocations with different widths or flags.
		wchar_t name[112];
		swprintf_s(name, L"buffer-%llu-a%llu-l%u-f%x.dsc", desc.Width, desc.Alignment, UINT(desc.Layout), UINT(desc.Flags));
		auto [it, inserted] = descriptions.try_emplace(name, false);
		if (inserted) {
			it->second = DX12FrameAnalysis::WriteBufferDescription(std::wstring(directory) + L"\\" + name, desc, captureId);
			if (it->second) {
				++writtenDescriptions;
				DX12FrameAnalysisManifest::WriteFileDump(name, nullptr, false, 0, "dumped", "buffer_description", captureId);
			} else {
				++failedDescriptions;
				DX12FrameAnalysis::LogCaptureFunc(captureId, "BufferDescriptionFailed", "\"file\":\"%S\"", name);
			}
		}
		return it->second ? it->first.c_str() : nullptr;
	}

	void WriteIndexRow(
	FILE *index, const char *status, const DumpTask &task, const D3D12_RESOURCE_DESC &desc,
	UINT64 sourceOffset, UINT64 copyBytes, D3D12_RESOURCE_STATES sourceState,
	bool hasCurrentState, const wchar_t *semanticName, const wchar_t *filePath, const char *note, const wchar_t *textPath = nullptr)
{
	(void)index;
	(void)status;
	(void)semanticName;
	(void)note;
	const auto *description = Description(task, desc);
	if (task.sourceKind == DumpTaskSource::InputAssembler) {
		DX12FrameAnalysisManifest::WriteIaBinding(
			task.iaBuffer, desc, sourceOffset, copyBytes, sourceState,
			hasCurrentState, filePath, textPath, description, captureId);
		return;
	}

	DX12FrameAnalysisManifest::WriteResourceBinding(
		task.binding, desc, sourceOffset, copyBytes, sourceState,
		hasCurrentState, filePath, status, note, textPath, task.enhancedLayout, description, captureId);
}


};



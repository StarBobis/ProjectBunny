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
	std::map<UINT64, Microsoft::WRL::ComPtr<ID3D12Resource>> textures;
public:
	UINT writtenDescriptions = 0;
	UINT failedDescriptions = 0;

	DX12ResourceDumpIndexWriter(const wchar_t *dir, UINT64 session, const DX12AnalysisOptions::Selection &selected)
		: directory(dir), captureId(session), selection(selected) {}

	ID3D12Resource *PinTexture(const DX12FrameResourceBinding &binding, const DX12FrameOutputBinding *output)
	{
		const auto &view = binding.descriptor;
		if (output) {
			// OM snapshots own the resource, including swap-chain buffers that
			// may not have a creation record in the resource registry.
			const auto &snapshot = output->captured;
			return snapshot && snapshot->retainedResource.get() == view.resource ? view.resource : nullptr;
		}
		if (!view.resource || !view.viewResourceGeneration || view.viewResourceGeneration > binding.resourceIdentityLimit)
			return nullptr;
		auto [it, inserted] = textures.try_emplace(view.viewResourceGeneration);
		if (inserted)
			it->second.Attach(DX12AcquireTrackedViewResource(view.resource, view.viewResourceGeneration));
		return it->second.Get() == view.resource ? view.resource : nullptr;
	}

	const wchar_t *Description(const DumpTask &task, const D3D12_RESOURCE_DESC &recorded)
	{
		const bool ia = task.sourceKind == DumpTaskSource::InputAssembler;
		const auto options = ia ? selection.Options(task.iaBuffer.drawId, 0) :
			selection.Options(task.binding.drawId, task.binding.dispatchId);
		if (!(options & DX12AnalysisOptions::Description))
			return nullptr;
		const bool texture = IsTextureResourceDimension(recorded.Dimension);
		const auto kind = std::string_view(DX12ResourceDumpCore::BindingKindName(task.binding));
		const auto role = !ia ? DX12ResourceDumpCore::BindingOption(kind) :
			task.iaBuffer.role == "VB" ? DX12AnalysisOptions::Vb : DX12AnalysisOptions::Ib;
		if (!(options & role))
			return nullptr;
		D3D12_RESOURCE_DESC desc{};
		wchar_t name[160];
		if (texture) {
			auto *resource = PinTexture(task.binding, task.sourceKind == DumpTaskSource::Output ? &task.outputBinding : nullptr);
			if (!resource) {
				DX12FrameAnalysis::LogCaptureFunc(captureId, "TextureDescriptionSkipped",
					"\"call_index\":%llu,\"reason\":\"unavailable_allocation\"", task.binding.eventSerial);
				return nullptr;
			}
			desc = resource->GetDesc();
			if (!IsTextureResourceDimension(desc.Dimension))
				return nullptr;
			const wchar_t *dimPrefix =
				desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? L"texture1d" :
				(desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? L"texture3d" : L"texture2d");
			// Each component is a physical field serialized by the shared description writer.
			swprintf_s(name, L"%ls-%llux%u-m%u-n%u-f%u-s%u-q%u-a%llu-l%u-r%x.dsc",
				dimPrefix, desc.Width, desc.Height, UINT(desc.MipLevels), UINT(desc.DepthOrArraySize), UINT(desc.Format),
				desc.SampleDesc.Count, desc.SampleDesc.Quality, desc.Alignment, UINT(desc.Layout), UINT(desc.Flags));
		} else {
			if (recorded.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !recorded.Width ||
				(!ia && task.sourceKind != DumpTaskSource::Descriptor))
				return nullptr;
			const auto &descriptor = task.binding.descriptor;
			const auto &iaResource = task.iaBuffer.resource;
			const UINT64 address = ia ? task.iaBuffer.viewGpuVa :
				task.binding.rootDescriptor ? task.binding.gpuVirtualAddress : descriptor.gpuVirtualAddress;
			if (!DX12FrameAnalysis::GetBoundBufferDescription(address, ia ? iaResource.resource : descriptor.resource,
				ia ? iaResource.resourceGeneration : descriptor.viewResourceGeneration,
				ia ? task.iaBuffer.resourceIdentityLimit : task.binding.resourceIdentityLimit, desc)) {
				DX12FrameAnalysis::LogCaptureFunc(captureId, "BufferDescriptionSkipped",
					"\"call_index\":%llu,\"reason\":\"unavailable_allocation\"", ia ? task.iaBuffer.eventSerial : task.binding.eventSerial);
				return nullptr;
			}
			swprintf_s(name, L"buffer-%llu-a%llu-l%u-f%x.dsc", desc.Width, desc.Alignment, UINT(desc.Layout), UINT(desc.Flags));
		}
		auto [it, inserted] = descriptions.try_emplace(name, false);
		if (inserted) {
			it->second = DX12FrameAnalysis::WriteBoundDescription(std::wstring(directory) + L"\\" + name, desc, captureId);
			if (it->second) {
				++writtenDescriptions;
				DX12FrameAnalysisManifest::WriteFileDump(name, nullptr, texture, 0, "dumped",
					texture ? "texture_description" : "buffer_description", captureId);
			} else {
				++failedDescriptions;
				DX12FrameAnalysis::LogCaptureFunc(captureId, texture ? "TextureDescriptionFailed" : "BufferDescriptionFailed",
					"\"file\":\"%S\"", name);
			}
		}
		return it->second ? it->first.c_str() : nullptr;
	}

	const wchar_t *WriteIndexRow(
	FILE *index, const char *status, const DumpTask &task, const D3D12_RESOURCE_DESC &desc,
	UINT64 sourceOffset, UINT64 copyBytes, D3D12_RESOURCE_STATES sourceState,
	bool hasCurrentState, const wchar_t *semanticName, const wchar_t *filePath, const char *note, const wchar_t *textPath = nullptr)
{
	(void)index;
	(void)semanticName;
	const auto *description = Description(task, desc);
	if (task.sourceKind == DumpTaskSource::InputAssembler) {
		DX12FrameAnalysisManifest::WriteIaBinding(
			task.iaBuffer, desc, sourceOffset, copyBytes, sourceState,
			hasCurrentState, filePath, textPath, description, captureId);
		return description;
	}

	DX12FrameAnalysisManifest::WriteResourceBinding(
		task.binding, desc, sourceOffset, copyBytes, sourceState,
		hasCurrentState, filePath, status, note, textPath, task.enhancedLayout, description, captureId);
	return description;
}


};



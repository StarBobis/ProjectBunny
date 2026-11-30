#include "DX12Core.h"
#include "DX12CallerOutputs.h"

void DX12OutputViews::Bind(ID3D12GraphicsCommandList *list) const
{
	DX12InternalReplayScope replay;
	list->OMSetRenderTargets(colorCount, colorCount ? colors.data() : nullptr, FALSE,
		depth.ptr ? &depth : nullptr);
}

bool DX12CallerOutputs::EnsureHeap(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT size,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &heap)
{
	if (heap)
		return true;
	const D3D12_DESCRIPTOR_HEAP_DESC desc{type, size, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
	return SUCCEEDED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
}

static std::shared_ptr<const DX12OutputMetadata> CaptureOutputMetadata(const DX12OutputViews &views)
{
	auto snapshot = std::make_shared<DX12OutputMetadata>();
	std::array<SIZE_T, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1> handles{};
	for (UINT i = 0; i < views.colorCount; ++i)
		handles[i] = views.colors[i].ptr;
	handles.back() = views.depth.ptr;
	std::array<DX12DescriptorSummary, std::tuple_size_v<DX12OutputMetadata>> descriptions;
	std::array<uint8_t, std::tuple_size_v<DX12OutputMetadata>> found{};
	DX12FindDescriptorSummariesByCpuHandle(handles.data(), handles.size(), descriptions.data(), found.data());
	for (size_t i = 0; i < handles.size(); ++i) {
		auto &output = (*snapshot)[i];
		output.source.ptr = handles[i];
		auto &desc = descriptions[i];
		if (!found[i] || desc.kind != (i + 1 == handles.size() ? "DSV" : "RTV"))
			continue;
		if (desc.resource) {
			if (!DX12RetainResource(desc.resource))
				continue;
			output.retainedResource = {desc.resource, DX12ReleaseRetainedResource};
			if (!desc.hasResourceDesc) {
				// Swap-chain buffers can enter the RTV table before the resource registry.
				desc.resourceDesc = desc.resource->GetDesc();
				desc.hasResourceDesc = true;
			}
		}
		// The resource may transition again between this binding and readback.
		desc.hasCurrentState = false;
		desc.stateTrackedByBarrier = false;
		output.descriptor = std::move(desc);
		output.tracked = true;
	}
	return snapshot;
}

void DX12CallerOutputs::Remember(ID3D12Device *device, UINT count,
	const D3D12_CPU_DESCRIPTOR_HANDLE *colors, bool contiguous,
	const D3D12_CPU_DESCRIPTOR_HANDLE *depth, UINT64 generation, bool captureMetadata)
{
	Invalidate();
	if (!device || count > saved.colors.size() || (count && !colors))
		return;
	DX12OutputViews sources;
	sources.colorCount = count;
	if (depth)
		sources.depth = *depth;
	if (count && (contiguous || generation) && !colorIncrement)
		colorIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	for (UINT i = 0; i < count; ++i) {
		sources.colors[i].ptr = contiguous ? colors[0].ptr + UINT64{i} * colorIncrement : colors[i].ptr;
		if (!sources.colors[i].ptr)
			return;
	}
	if (captureMetadata)
		metadata = CaptureOutputMetadata(sources);
	if (!generation)
		return;

	DX12InternalReplayScope replay;
	if ((count && !EnsureHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
			static_cast<UINT>(saved.colors.size()), colorHeap)) ||
		(sources.depth.ptr && !EnsureHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, depthHeap)))
		return;
	if (count) {
		const auto start = colorHeap->GetCPUDescriptorHandleForHeapStart();
		for (UINT i = 0; i < count; ++i) {
			saved.colors[i].ptr = start.ptr + UINT64{i} * colorIncrement;
			if (!contiguous)
				device->CopyDescriptorsSimple(1, saved.colors[i], sources.colors[i], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		}
		if (contiguous)
			device->CopyDescriptorsSimple(count, start, sources.colors[0], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	}
	if (sources.depth.ptr) {
		saved.depth = depthHeap->GetCPUDescriptorHandleForHeapStart();
		device->CopyDescriptorsSimple(1, saved.depth, sources.depth, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	}
	saved.colorCount = count;
	restoreGeneration = generation;
}

void DX12CallerOutputs::Invalidate()
{
	restoreGeneration = 0;
	saved.colorCount = 0;
	saved.depth = {};
	metadata.reset();
}

const DX12OutputViews *DX12CallerOutputs::RestorableViews(UINT64 generation) const
{
	return generation && generation == restoreGeneration ? &saved : nullptr;
}

DX12CallerOutputScope::DX12CallerOutputScope(ID3D12GraphicsCommandList *list, const DX12CallerOutputs &caller,
	UINT64 generation, const DX12OutputViews &redirected)
	: commandList(list)
{
	if (!commandList || redirected.colorCount > redirected.colors.size())
		return;
	for (UINT i = 0; i < redirected.colorCount; ++i) {
		if (!redirected.colors[i].ptr)
			return;
	}
	original = caller.RestorableViews(generation);
	if (original)
		redirected.Bind(commandList);
}

DX12CallerOutputScope::~DX12CallerOutputScope()
{
	if (original)
		original->Bind(commandList);
}

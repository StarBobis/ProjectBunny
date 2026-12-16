#include "DX12Core.h"
#include "DX12CallerOutputs.h"
#include <unordered_map>

namespace {

struct LightOutputViewEntry
{
	ID3D12Resource *resource = nullptr;
	DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
	bool isDsv = false;
};

SRWLOCK gLightOutputViewsLock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, LightOutputViewEntry> gLightOutputViews;

} // namespace

void DX12RecordLightOutputView(ID3D12Resource *resource, DXGI_FORMAT viewFormat, bool isDsv,
	D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	if (!dest.ptr)
		return;
	if (resource && viewFormat == DXGI_FORMAT_UNKNOWN)
		viewFormat = resource->GetDesc().Format;
	AcquireSRWLockExclusive(&gLightOutputViewsLock);
	if (!resource)
		gLightOutputViews.erase(dest.ptr);
	else
		gLightOutputViews[dest.ptr] = { resource, viewFormat, isDsv };
	ReleaseSRWLockExclusive(&gLightOutputViewsLock);
}

void DX12CopyLightOutputViewsSimple(ID3D12Device *device, UINT count,
	D3D12_CPU_DESCRIPTOR_HANDLE destStart, D3D12_CPU_DESCRIPTOR_HANDLE srcStart,
	D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	if (!device || !count || !destStart.ptr || !srcStart.ptr || destStart.ptr == srcStart.ptr)
		return;
	if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
		return;
	const UINT stride = device->GetDescriptorHandleIncrementSize(type);
	if (!stride)
		return;
	AcquireSRWLockExclusive(&gLightOutputViewsLock);
	for (UINT i = 0; i < count; ++i) {
		const SIZE_T src = srcStart.ptr + SIZE_T(i) * stride;
		const SIZE_T dst = destStart.ptr + SIZE_T(i) * stride;
		const auto it = gLightOutputViews.find(src);
		if (it != gLightOutputViews.end())
			gLightOutputViews[dst] = it->second;
		else
			gLightOutputViews.erase(dst);
	}
	ReleaseSRWLockExclusive(&gLightOutputViewsLock);
}

void DX12CopyLightOutputViews(ID3D12Device *device,
	UINT numDstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE *dstStarts, const UINT *dstSizes,
	UINT numSrcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE *srcStarts, const UINT *srcSizes,
	D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	if (!device || !numDstRanges || !numSrcRanges || !dstStarts || !srcStarts)
		return;
	if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
		return;
	const UINT stride = device->GetDescriptorHandleIncrementSize(type);
	if (!stride)
		return;
	AcquireSRWLockExclusive(&gLightOutputViewsLock);
	UINT dstRange = 0, dstIdx = 0;
	UINT srcRange = 0, srcIdx = 0;
	while (dstRange < numDstRanges && srcRange < numSrcRanges) {
		const UINT dstLen = dstSizes ? dstSizes[dstRange] : 1u;
		const UINT srcLen = srcSizes ? srcSizes[srcRange] : 1u;
		if (dstIdx >= dstLen) { ++dstRange; dstIdx = 0; continue; }
		if (srcIdx >= srcLen) { ++srcRange; srcIdx = 0; continue; }
		const SIZE_T src = srcStarts[srcRange].ptr + SIZE_T(srcIdx) * stride;
		const SIZE_T dst = dstStarts[dstRange].ptr + SIZE_T(dstIdx) * stride;
		const auto it = gLightOutputViews.find(src);
		if (it != gLightOutputViews.end())
			gLightOutputViews[dst] = it->second;
		else
			gLightOutputViews.erase(dst);
		++dstIdx;
		++srcIdx;
	}
	ReleaseSRWLockExclusive(&gLightOutputViewsLock);
}

bool DX12LookupLightOutputView(SIZE_T cpuHandle, DX12DescriptorSummary *outSummary)
{
	if (!cpuHandle || !outSummary)
		return false;
	LightOutputViewEntry entry{};
	bool found = false;
	AcquireSRWLockShared(&gLightOutputViewsLock);
	const auto it = gLightOutputViews.find(cpuHandle);
	if (it != gLightOutputViews.end() && it->second.resource) {
		entry = it->second;
		found = true;
	}
	ReleaseSRWLockShared(&gLightOutputViewsLock);
	if (!found)
		return false;
	*outSummary = DX12DescriptorSummary();
	outSummary->kind = entry.isDsv ? "DSV" : "RTV";
	outSummary->resource = entry.resource;
	outSummary->viewFormat = static_cast<UINT>(entry.viewFormat);
	return true;
}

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
		if (!found[i] && handles[i] && DX12LookupLightOutputView(handles[i], &descriptions[i]))
			found[i] = 1;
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

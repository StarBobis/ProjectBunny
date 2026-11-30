#include "DX12ModRuntimeInternal.h"
#include "DX12InheritedComputeConstants.h"
#include "DX12ImmutableUploadAllocator.h"

namespace {
using Microsoft::WRL::ComPtr;
constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
constexpr UINT pageSize = 4096;
ComPtr<ID3D12DescriptorHeap> page;
ID3D12Device *pageDevice = nullptr;
UINT used = 0;
DX12ImmutableUploadAllocator inlineUploads;

struct Dispatch {
	std::vector<DX12InheritedConstantView> views;
	DX12ConstantViewWrites writes;
};
struct Recording {
	ComPtr<ID3D12Device> device;
	std::vector<Dispatch> dispatches;
};
std::mutex recordingsLock;
std::unordered_map<ID3D12CommandList *, Recording> recordings;
std::atomic<size_t> recordingCount{0};

bool ReadView(D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_CONSTANT_BUFFER_VIEW_DESC &view)
{
	DescriptorRecord record;
	if (!DX12StageGates::CompleteLogical() ||
		!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(source.ptr, heapType, &record) ||
		record.kindId != DescriptorKind::CBV_ID)
		return false;
	if (record.cbv.BufferLocation && !DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(record.cbv))
		return false;
	view = record.cbv;
	return true;
}
}

bool DX12ConstantViewWrites::Overlaps(D3D12_GPU_VIRTUAL_ADDRESS address) const
{
	return std::ranges::any_of(buffers, [address](const Buffer &buffer) {
		return address >= buffer.address && address - buffer.address < buffer.bytes;
	});
}

const UINT *DX12ObservedComputeConstants(const DX12SimulateContext &state, const DX12RootParameterSummary &parameter,
	UINT64 generation, UINT64 requiredWords)
{
	const UINT count = parameter.num32BitValues;
	const UINT index = parameter.rootParameterIndex;
	if (index >= std::size(state.computeRootConstants) || !count || count > D3D12_MAX_ROOT_COST ||
		!state.computeRootConstants[index].valid || state.inlineWriteGeneration != generation)
		return nullptr;
	requiredWords &= ~UINT64{0} >> (64 - count);
	return (state.inlineConstantWrites[index] & requiredWords) == requiredWords ? state.computeRootConstants[index].values : nullptr;
}

bool DX12InheritedComputeConstants::CanRestoreInlineRoots(DX12SimulateContext &state, UINT64 generation) const
{
	if (state.inlineLayoutGeneration == generation)
		return true;
	// F10 can enable tracking in the middle of a recording. A root unreferenced by
	// the Mod shader can still contain game data that switching signatures would lose.
	for (const auto &parameter : root.parameters)
		if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
			parameter.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
			!DX12ObservedComputeConstants(state, parameter, generation, ~UINT64{0}))
			return false;
	state.inlineLayoutGeneration = generation;
	return true;
}

bool DX12InheritedComputeConstants::Resolve(ID3D12Device *device, DX12SimulateContext &state,
	UINT slot, UINT64 requiredWords, DX12InheritedConstantView &result, ComPtr<ID3D12Resource> &upload)
{
	auto *heap = state.cbvSrvUavHeap;
	if (!root.parsed && (!DX12GetRootSignatureSummary(state.computeRootSignature, &root) || !root.parsed))
		return false;
	for (const auto &parameter : root.parameters) {
		const UINT index = parameter.rootParameterIndex;
		if (parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL || index >= std::size(state.computeRootTables))
			continue;
		if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && !parameter.registerSpace && parameter.shaderRegister == slot) {
			const UINT64 generation = DX12ModGetReloadGenerationFast();
			const UINT *values = DX12ObservedComputeConstants(state, parameter, generation, requiredWords);
			if (!values || !CanRestoreInlineRoots(state, generation))
				return false;
			// Each recorded dispatch owns its immutable, zero-padded CBV window, even after F10.
			std::array<UINT, D3D12_MAX_ROOT_COST> snapshot{};
			static_assert(sizeof(snapshot) == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
			for (UINT word = 0; word < parameter.num32BitValues; ++word)
				if (state.inlineConstantWrites[index] & (UINT64{1} << word))
					snapshot[word] = values[word];
			result.view.SizeInBytes = sizeof(snapshot);
			return inlineUploads.Allocate(device, snapshot.data(), sizeof(snapshot), &upload, &result.view.BufferLocation);
		}
		if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && !parameter.registerSpace && parameter.shaderRegister == slot) {
			const auto &bound = state.computeRootDescriptors[index];
			if (!bound.valid || bound.type != D3D12_ROOT_PARAMETER_TYPE_CBV ||
				state.rootCbvGeneration != DX12ModGetReloadGenerationFast() || !(state.observedRootCbvs & (UINT64{1} << index)))
				return false;
			result.rootAddress = bound.address;
			return true;
		}
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !heap || !DX12StageGates::CompleteLogical())
			continue;
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || range.registerSpace || slot < range.baseShaderRegister ||
				slot - range.baseShaderRegister >= range.numDescriptors)
				continue;
			const auto &bound = state.computeRootTables[parameter.rootParameterIndex];
			const auto start = heap->GetGPUDescriptorHandleForHeapStart().ptr;
			const UINT stride = device->GetDescriptorHandleIncrementSize(heapType);
			if (!bound.valid || !stride || bound.baseDescriptor.ptr < start || (bound.baseDescriptor.ptr - start) % stride)
				return false;
			const auto base = (bound.baseDescriptor.ptr - start) / stride;
			const auto reserved = DX12DirectDraw::GetLogicalHeapCount(heap);
			const UINT capacity = reserved ? reserved : heap->GetDesc().NumDescriptors;
			const UINT64 offset = UINT64(range.effectiveOffset) + (slot - range.baseShaderRegister);
			if (base >= capacity || offset >= capacity - base)
				return false;
			result.source.ptr = heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(base + offset) * stride;
			result.volatileDescriptor = root.version < 0x11 || (range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
			// Volatile ranges may be initialized for the first time after Close.
			return ReadView(result.source, result.view) || result.volatileDescriptor;
		}
	}
	return false;
}

bool DX12AllocateInheritedComputeTable(ID3D12Device *device, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE &cpu,
	D3D12_GPU_DESCRIPTOR_HANDLE &gpu, UINT &stride, ID3D12DescriptorHeap *&heap)
{
	if (!count || count > pageSize)
		return false;
	if (pageDevice != device || !page || count > pageSize - used) {
		const D3D12_DESCRIPTOR_HEAP_DESC desc{heapType, pageSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		ComPtr<ID3D12DescriptorHeap> next;
		if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&next))))
			return false;
		page = std::move(next);
		pageDevice = device;
		used = 0;
	}
	stride = device->GetDescriptorHandleIncrementSize(heapType);
	heap = page.Get();
	cpu.ptr = heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(used) * stride;
	gpu.ptr = heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(used) * stride;
	used += count;
	return true;
}

void DX12ClearInheritedComputePage()
{
	inlineUploads.Reset();
	page.Reset();
	pageDevice = nullptr;
	used = 0;
}

void DX12RecordLiveConstantViews(ID3D12CommandList *list, ID3D12Device *device, std::vector<DX12InheritedConstantView> views, DX12ConstantViewWrites writes)
{
	if (views.empty())
		return;
	std::lock_guard lock(recordingsLock);
	auto &recording = recordings[list];
	recording.device = device;
	recording.dispatches.push_back({std::move(views), std::move(writes)});
	recordingCount.store(recordings.size(), std::memory_order_release);
}

void DX12ForgetLiveConstantViews(ID3D12CommandList *list)
{
	if (!recordingCount.load(std::memory_order_acquire))
		return;
	std::lock_guard lock(recordingsLock);
	recordings.erase(list);
	recordingCount.store(recordings.size(), std::memory_order_release);
}

void DX12RefreshLiveConstantViews(UINT count, ID3D12CommandList *const *lists)
{
	if (!lists || !recordingCount.load(std::memory_order_acquire))
		return;
	std::lock_guard lock(recordingsLock);
	for (UINT i = 0; i < count; ++i) {
		auto it = recordings.find(lists[i]);
		if (it == recordings.end())
			continue;
		for (auto &dispatch : it->second.dispatches) {
			for (auto &binding : dispatch.views) {
				D3D12_CONSTANT_BUFFER_VIEW_DESC next{};
				if (!ReadView(binding.source, next) || dispatch.writes.Overlaps(next.BufferLocation))
					next = {};
				// Leave a descriptor referenced by an earlier submission untouched
				// unless the application has actually changed the original binding.
				if (next.BufferLocation == binding.view.BufferLocation && next.SizeInBytes == binding.view.SizeInBytes)
					continue;
				it->second.device->CreateConstantBufferView(next.BufferLocation ? &next : nullptr, binding.destination);
				binding.view = next;
			}
		}
	}
}

#pragma once

#include "Core/DX12ModState.h"

struct DX12ComputeViewLayout {
	D3D12_SRV_DIMENSION dimension = D3D12_SRV_DIMENSION_UNKNOWN;
	DXGI_FORMAT nullFormat = DXGI_FORMAT_UNKNOWN;
	UINT stride = 0;
	UINT sampleCount = 0;
	bool requiresCounter = false;
	static DX12ComputeViewLayout FromReflection(const D3D12_SHADER_INPUT_BIND_DESC &binding, bool structured, bool raw, bool counter = false);
	D3D12_SHADER_RESOURCE_VIEW_DESC NullView() const;
	D3D12_UNORDERED_ACCESS_VIEW_DESC NullUav() const;
	bool Matches(D3D12_SRV_DIMENSION viewDimension, DXGI_FORMAT format, UINT structureStride, bool raw) const;
};

struct DX12InheritedComputeView {
	D3D12_CPU_DESCRIPTOR_HANDLE source{}, destination{};
	D3D12_CONSTANT_BUFFER_VIEW_DESC view{};
	D3D12_GPU_VIRTUAL_ADDRESS rootAddress = 0;
	bool volatileDescriptor = false;
	DX12ComputeViewLayout layout{};
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	Microsoft::WRL::ComPtr<ID3D12Resource> counter;
	D3D12_GPU_VIRTUAL_ADDRESS counterAddress = 0;
	UINT64 version = UINT64_MAX;
};

struct DX12ComputeResourceSet {
	struct Buffer { D3D12_GPU_VIRTUAL_ADDRESS address; UINT64 bytes; };
	std::vector<Buffer> buffers;
	std::vector<ID3D12Resource *> resources;
	void Add(ID3D12Resource *resource);
	bool Contains(ID3D12Resource *resource) const;
	bool Overlaps(D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 bytes = 1) const;
};

struct DX12ComputeViewAccess {
	DX12ComputeResourceSet reads, writes;
};

const UINT *DX12ObservedComputeConstants(const DX12SimulateContext &state, const DX12RootParameterSummary &parameter,
	UINT64 generation, UINT64 requiredWords);

class DX12InheritedComputeViews {
public:
	const DX12RootSignatureSummary *Root(const DX12SimulateContext &state);
	bool Resolve(ID3D12Device *device, DX12SimulateContext &state, D3D12_DESCRIPTOR_RANGE_TYPE type, UINT slot, UINT64 requiredWords,
		DX12InheritedComputeView &result, Microsoft::WRL::ComPtr<ID3D12Resource> &upload);

private:
	bool CanRestoreInlineRoots(DX12SimulateContext &state, UINT64 generation) const;
	DX12RootSignatureSummary root;
};

// These tables may be refreshed and replayed after a fence or a config reload.
// Synchronized internally by DX12InheritedComputeViews.cpp; pass outRetained when
// the caller will use the heap outside any external lock.
bool DX12BoundTableSource(ID3D12Device *device, const DX12SimulateContext &state,
	const DX12RootDescriptorRangeSummary &range, UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE &source, bool graphics = false);
bool DX12AllocateInheritedComputeTable(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE &cpu,
	D3D12_GPU_DESCRIPTOR_HANDLE &gpu, UINT &stride, ID3D12DescriptorHeap *&heap,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> *outRetained = nullptr);
void DX12ClearInheritedComputePage();
bool DX12WriteInheritedSrv(ID3D12Device *device, DX12InheritedComputeView &binding, const DX12ComputeResourceSet &writes, bool recording);
void DX12AddInheritedRead(DX12ComputeResourceSet &reads, const DX12InheritedComputeView &view);
struct DX12ComputeSamplerSlot {
	UINT slot;
	bool comparison;
	bool used = true;
};
struct DX12DynamicSamplerBinding {
	UINT baseRegister = 0;
	bool comparison = false;
};
enum class DX12UnboundedSamplerResult : unsigned char { Failed, StaticSlots, DynamicTable };
DX12UnboundedSamplerResult DX12AppendStaticSamplerIndices(std::span<const uint8_t> bytecode,
	const D3D12_SHADER_INPUT_BIND_DESC &binding,
	std::vector<D3D12_DESCRIPTOR_RANGE> &ranges, std::vector<DX12ComputeSamplerSlot> &slots);
struct DX12LiveComputeSampler {
	D3D12_CPU_DESCRIPTOR_HANDLE source{}, destination{};
	bool comparison = false;
	UINT64 valueId = 0;
	bool Refresh(ID3D12Device *device);
};
struct DX12ComputeSamplerTable {
	ID3D12DescriptorHeap *heap = nullptr;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	std::vector<DX12LiveComputeSampler> live;
	bool Prepare(ID3D12Device *device, const DX12SimulateContext &state,
		const DX12RootSignatureSummary *root, const std::vector<DX12ComputeSamplerSlot> &slots);
	bool PrepareDirectDynamic(ID3D12Device *device, const DX12SimulateContext &state,
		const DX12RootSignatureSummary *root, const DX12DynamicSamplerBinding &dynamicSampler);
};
class DX12ConditionalComputeDispatch;
bool DX12RecordInheritedComputeViews(ID3D12GraphicsCommandList *list, ID3D12Device *device,
	std::vector<DX12InheritedComputeView> inputs, std::vector<DX12InheritedComputeView> outputs,
	std::vector<DX12LiveComputeSampler> samplers, DX12ComputeViewAccess fixed, std::vector<D3D12_RESOURCE_BARRIER> &ordering,
	const std::array<UINT, 3> &groups, std::shared_ptr<DX12ConditionalComputeDispatch> &conditional);
class DX12GpuDispatchArguments;
Microsoft::WRL::ComPtr<ID3D12CommandSignature> DX12GetComputeDispatchSignature(ID3D12Device *device);
void DX12IssueCustomDispatch(ID3D12GraphicsCommandList *list, const std::array<UINT, 3> &groups,
	const std::shared_ptr<DX12ConditionalComputeDispatch> &conditional, const DX12GpuDispatchArguments *indirect = nullptr);

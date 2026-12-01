#include "DX12ModRuntimeInternal.h"
#include "DX12CustomShaderCompile.h"
#include "DX12InheritedComputeViews.h"

namespace {
using View = std::shared_ptr<const DX12TextureView>;
std::vector<View> nullViews; // Protected by gModLock; cleared with loaded resources.

struct ReflectedSlot {
	ID3D12PipelineState *pipeline = nullptr;
	UINT64 retirement = 0;
	Bunny::CommandListShaderStage stage{};
	UINT slot = 0;
	DX12ComputeViewLayout layout;
};

DX12ComputeViewLayout ReadSlotLayout(ID3D12PipelineState *pipeline, const Bunny::CommandListTarget &target)
{
	std::vector<unsigned char> bytes;
	AcquireSRWLockShared(&gModLock);
	const auto found = gPsoRecords.find(pipeline);
	if (found != gPsoRecords.end() && found->second.kind == DX12PsoKind::Graphics)
		bytes = target.stage == Bunny::CommandListShaderStage::Pixel ? found->second.psBytecode : found->second.vsBytecode;
	ReleaseSRWLockShared(&gModLock);
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC shader{};
	if (bytes.empty() || FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes.data(), bytes.size(), &reflection)) ||
		FAILED(reflection->GetDesc(&shader)))
		return {};
	for (UINT i = 0; i < shader.BoundResources; ++i) {
		D3D12_SHADER_INPUT_BIND_DESC input{};
		if (FAILED(reflection->GetResourceBindingDesc(i, &input)) || input.Space || target.slot < input.BindPoint ||
			(input.BindCount && target.slot - input.BindPoint >= input.BindCount))
			continue;
		const bool structured = input.Type == D3D_SIT_STRUCTURED;
		const bool raw = input.Type == D3D_SIT_BYTEADDRESS;
		if (structured || raw || input.Type == D3D_SIT_TEXTURE)
			return DX12ComputeViewLayout::FromReflection(input, structured, raw);
	}
	return {};
}

DX12ComputeViewLayout SlotLayout(ID3D12GraphicsCommandList *list, const Bunny::CommandListTarget &target,
	const DX12DescriptorSummary *native)
{
	if (native && native->kind == "SRV") {
		D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
		if (native->hasSrvDesc)
			desc = native->srvDesc;
		else if (native->hasResourceDesc)
			desc = DX12DefaultTextureSrv(native->resourceDesc);
		if (desc.ViewDimension >= D3D12_SRV_DIMENSION_BUFFER && desc.ViewDimension <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY &&
			(desc.Format != DXGI_FORMAT_UNKNOWN || desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER)) {
			DX12ComputeViewLayout layout;
			layout.dimension = desc.ViewDimension;
			layout.nullFormat = desc.Format;
			if (layout.dimension == D3D12_SRV_DIMENSION_BUFFER)
				layout.stride = desc.Buffer.StructureByteStride;
			return layout;
		}
	}
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->pipelineState)
		return {};
	static thread_local ReflectedSlot last;
	const auto retirement = DX12PipelineRetirementVersion();
	if (last.pipeline != state->pipelineState || last.retirement != retirement || last.stage != target.stage || last.slot != target.slot)
		last = {state->pipelineState, retirement, target.stage, target.slot, ReadSlotLayout(state->pipelineState, target)};
	return last.layout;
}

View FindView(ID3D12Device *device, const DX12ComputeViewLayout &layout)
{
	for (const auto &view : nullViews) {
		if (view->device == device && view->desc.ViewDimension == layout.dimension && view->desc.Format == layout.nullFormat &&
			(layout.dimension != D3D12_SRV_DIMENSION_BUFFER || view->desc.Buffer.StructureByteStride == layout.stride))
			return view;
	}
	return {};
}
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::NullView(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, const Bunny::CommandListTarget &target,
	const DX12DescriptorSummary *native, UINT64 generation)
{
	auto layout = SlotLayout(list, target, native);
	if (layout.dimension == D3D12_SRV_DIMENSION_UNKNOWN)
		return {};
	if (layout.dimension == D3D12_SRV_DIMENSION_BUFFER && layout.nullFormat == DXGI_FORMAT_UNKNOWN)
		layout.stride = (std::max)(4u, layout.stride);
	AcquireSRWLockShared(&gModLock);
	auto found = FindView(device, layout);
	const bool current = generation == gReloadGeneration;
	ReleaseSRWLockShared(&gModLock);
	if (!current || found)
		return current ? found : nullptr;

	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
		return {};
	const auto desc = layout.NullView();
	device->CreateShaderResourceView(nullptr, &desc, heap->GetCPUDescriptorHandleForHeapStart());
	auto created = std::make_shared<DX12TextureView>(device, nullptr, desc, heap.Get(), 0);
	AcquireSRWLockExclusive(&gModLock);
	if (generation == gReloadGeneration) {
		found = FindView(device, layout);
		if (!found)
			found = nullViews.emplace_back(std::move(created));
	}
	ReleaseSRWLockExclusive(&gModLock);
	return found;
}

void DX12DrawTextureCaptureUtils::ClearNullViewsLocked()
{
	nullViews.clear();
}

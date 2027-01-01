#include "DX12ModRuntimeInternal.h"
#include "DX12CustomShaderCompile.h"
#include "DX12InheritedComputeViews.h"
#include <array>
#include <mutex>
#include <unordered_map>

namespace {
using View = std::shared_ptr<const DX12TextureView>;
std::vector<View> nullViews; // Protected by gModLock; cleared with loaded resources.

struct StageSlotEntry {
	UINT bindPoint = 0;
	UINT bindCount = 0;
	DX12ComputeViewLayout layout;
};

struct ReflectedStageBindings {
	std::vector<StageSlotEntry> entries;
};

struct StageCacheKey {
	ID3D12PipelineState *pipeline = nullptr;
	Bunny::CommandListShaderStage stage{};
	bool operator==(const StageCacheKey &) const = default;
};

struct StageCacheKeyHash {
	size_t operator()(const StageCacheKey &k) const noexcept
	{
		const uintptr_t p = reinterpret_cast<uintptr_t>(k.pipeline);
		return static_cast<size_t>((p >> 4) ^ (p >> 11) ^ (static_cast<uintptr_t>(k.stage) * 2654435761u));
	}
};

struct TlsReflectedStageSlot {
	ID3D12PipelineState *pipeline = nullptr;
	UINT64 retirement = 0;
	Bunny::CommandListShaderStage stage{};
	std::shared_ptr<const ReflectedStageBindings> bindings;
};

std::mutex gStageBindingsMutex;
UINT64 gStageBindingsRetirement = 0;
std::unordered_map<StageCacheKey, std::shared_ptr<const ReflectedStageBindings>, StageCacheKeyHash> gStageBindingsCache;

std::shared_ptr<const ReflectedStageBindings> ReadStageBindings(
	ID3D12PipelineState *pipeline, Bunny::CommandListShaderStage stage)
{
	auto out = std::make_shared<ReflectedStageBindings>();
	std::vector<unsigned char> bytes;
	AcquireSRWLockShared(&gModLock);
	const auto found = gPsoRecords.find(pipeline);
	if (found != gPsoRecords.end() && found->second.kind == DX12PsoKind::Graphics)
		bytes = stage == Bunny::CommandListShaderStage::Pixel ? found->second.psBytecode : found->second.vsBytecode;
	ReleaseSRWLockShared(&gModLock);
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC shader{};
	if (bytes.empty() || FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes.data(), bytes.size(), &reflection)) ||
		FAILED(reflection->GetDesc(&shader)))
		return out;
	out->entries.reserve(shader.BoundResources);
	for (UINT i = 0; i < shader.BoundResources; ++i) {
		D3D12_SHADER_INPUT_BIND_DESC input{};
		if (FAILED(reflection->GetResourceBindingDesc(i, &input)) || input.Space)
			continue;
		const bool structured = input.Type == D3D_SIT_STRUCTURED;
		const bool raw = input.Type == D3D_SIT_BYTEADDRESS;
		if (structured || raw || input.Type == D3D_SIT_TEXTURE) {
			out->entries.push_back(StageSlotEntry{
				input.BindPoint,
				input.BindCount,
				DX12ComputeViewLayout::FromReflection(input, structured, raw)
			});
		}
	}
	return out;
}

DX12ComputeViewLayout LookupSlotLayout(const ReflectedStageBindings *bindings, UINT slot)
{
	if (!bindings)
		return {};
	for (const auto &e : bindings->entries) {
		if (slot >= e.bindPoint && (!e.bindCount || slot - e.bindPoint < e.bindCount))
			return e.layout;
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
	ID3D12PipelineState *const pso = state->pipelineState;
	const auto retirement = DX12PipelineRetirementVersion();
	static constexpr size_t kTlsStageSlots = 64;
	static thread_local std::array<TlsReflectedStageSlot, kTlsStageSlots> tlsStageCache{};
	const size_t idx = StageCacheKeyHash{}(StageCacheKey{pso, target.stage}) & (kTlsStageSlots - 1);
	auto &tlsEntry = tlsStageCache[idx];
	if (tlsEntry.pipeline == pso && tlsEntry.retirement == retirement && tlsEntry.stage == target.stage && tlsEntry.bindings)
		return LookupSlotLayout(tlsEntry.bindings.get(), target.slot);
	std::shared_ptr<const ReflectedStageBindings> bindings;
	{
		std::lock_guard lock(gStageBindingsMutex);
		if (gStageBindingsRetirement < retirement) {
			gStageBindingsCache.clear();
			gStageBindingsRetirement = retirement;
		}
		if (gStageBindingsRetirement == retirement) {
			if (const auto it = gStageBindingsCache.find(StageCacheKey{pso, target.stage}); it != gStageBindingsCache.end())
				bindings = it->second;
		}
	}
	if (!bindings) {
		bindings = ReadStageBindings(pso, target.stage);
		if (DX12PipelineRetirementVersion() == retirement) {
			std::lock_guard lock(gStageBindingsMutex);
			if (gStageBindingsRetirement < retirement) {
				gStageBindingsCache.clear();
				gStageBindingsRetirement = retirement;
			}
			if (gStageBindingsRetirement == retirement)
				gStageBindingsCache.emplace(StageCacheKey{pso, target.stage}, bindings);
		} else {
			return LookupSlotLayout(bindings.get(), target.slot);
		}
	}
	tlsEntry.pipeline = pso;
	tlsEntry.retirement = retirement;
	tlsEntry.stage = target.stage;
	tlsEntry.bindings = bindings;
	return LookupSlotLayout(bindings.get(), target.slot);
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

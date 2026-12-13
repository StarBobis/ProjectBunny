#pragma once

#include "DX12CustomCompute.h"
#include "DX12CapturedTexture.h"
#include "DX12InheritedComputeViews.h"
#include "DX12Runtime.h"
#include "Core/ModState/DX12DrawSrvMirrorState.h"

// A game Dispatch can use more tables than the one being patched. Keep each
// live resource table at its original offsets and retain the game sampler heap.
class DX12ComputeDescriptorTables {
	using HeapSlot = DX12DescriptorHeapShadowUtils::ResolvedHeapSlot;

	struct CheckedUav {
		HeapSlot source;
		UINT64 version;
	};

	struct Table {
		UINT root, offset, count;
		HeapSlot source;
	};

public:
	struct Patch {
		D3D12_DESCRIPTOR_RANGE_TYPE type;
		UINT slot, offset;
		DescriptorRecord original;
		bool fullConstantWindow = false, staticData = false;
	};

	// A descriptor written without an explicit view uses its resource's default layout.
	static bool DescribeCallerView(DescriptorRecord &record)
	{
		if (record.hasDesc)
			return true;
		auto desc = record.resourceDesc;
		if (!record.hasResourceDesc) {
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;
			resource.Attach(DX12AcquireTrackedViewResource(record.resource, record.viewResourceGeneration));
			if (!resource)
				return false;
			desc = resource->GetDesc();
		}
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1)
			return false;
		if (record.kindId == DescriptorKind::SRV_ID)
			record.srv = DX12DefaultTextureSrv(desc);
		else {
			record.uav = {};
			record.uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			record.uav.Format = desc.Format;
		}
		return true;
	}

	struct RootPatch {
		D3D12_DESCRIPTOR_RANGE_TYPE type;
		UINT slot, root;
		D3D12_GPU_VIRTUAL_ADDRESS original, replacement = 0;
		bool staticData = false;
	};

	struct InlinePatch {
		UINT slot, root;
		std::vector<UINT> original, replacement;
	};

	bool Prepare(ID3D12Device *device, const DX12SimulateContext &state, const DX12DispatchSlotMap &resources, UINT64 generation)
	{
		DX12RootSignatureSummary root;
		if (!DX12GetRootSignatureSummary(state.computeRootSignature, &root) || !root.parsed)
			return false;
		for (const auto &parameter : root.parameters) {
			if (parameter.registerSpace || parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL)
				continue;
			if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
				if (resources.contains({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, parameter.shaderRegister}) &&
					!PrepareInline(state, parameter, generation))
					return false;
				continue;
			}
			if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_SRV && parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_UAV &&
				 parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_CBV)
				continue;
			const auto type = parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
				parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			if (!resources.contains({type, parameter.shaderRegister}))
				continue;
			if (parameter.rootParameterIndex >= std::size(state.computeRootDescriptors))
				return false;
			const auto &bound = state.computeRootDescriptors[parameter.rootParameterIndex];
			if (!bound.valid || !bound.address || bound.type != parameter.parameterType ||
				(state.unknownIndirectRoots & (UINT64{1} << parameter.rootParameterIndex)))
				return false;
			roots.push_back({type, parameter.shaderRegister, parameter.rootParameterIndex, bound.address, 0,
				(parameter.descriptorFlags & D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC) != 0});
		}
		if (roots.size() + inlineConstants.size() == resources.size())
			return true;
		if (!state.cbvSrvUavHeap || !DX12StageGates::CompleteLogical() || !DX12StageGates::CompleteMirror() ||
			(root.flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED))
			return false;
		std::vector<const DX12TextureView *> writableTexturesRead;
		for (const auto &[target, reference] : resources) {
			const auto &view = reference.texture;
			if (view && view->gameAllocation && view->device == device &&
				(view->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
				writableTexturesRead.push_back(view.get());
		}
		const auto gameGpu = state.cbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
		const auto gameCpu = state.cbvSrvUavHeap->GetCPUDescriptorHandleForHeapStart();
		const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const UINT capacity = state.cbvSrvUavHeap->GetDesc().NumDescriptors;
		for (const auto &parameter : root.parameters) {
			if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || parameter.ranges.empty())
				continue;
			if (parameter.rootParameterIndex >= std::size(state.computeRootTables))
				return false;
			const auto &bound = state.computeRootTables[parameter.rootParameterIndex];
			if (!bound.valid)
				continue;
			if (parameter.ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
				if (!state.samplerHeap)
					return false;
				samplers.push_back(bound);
				continue;
			}
			if (!stride || bound.baseDescriptor.ptr < gameGpu.ptr || (bound.baseDescriptor.ptr - gameGpu.ptr) % stride)
				return false;
			const UINT64 index = (bound.baseDescriptor.ptr - gameGpu.ptr) / stride;
			if (index >= capacity)
				return false;
			HeapSlot source;
			const SIZE_T cpu = gameCpu.ptr + SIZE_T(index) * stride;
			if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &source) ||
				source.heap->heap != state.cbvSrvUavHeap)
				return false;
			UINT count = 0;
			for (const auto &range : parameter.ranges) {
				UINT rangeDescriptors = range.numDescriptors;
				if (rangeDescriptors == UINT_MAX) {
					const UINT64 avail = capacity > index + range.effectiveOffset ?
						capacity - index - range.effectiveOffset : 0;
					const UINT64 budget = PreSkinDescriptorRingMaximumCapacity > total + range.effectiveOffset ?
						PreSkinDescriptorRingMaximumCapacity - total - range.effectiveOffset : 0;
					const UINT maxSpan = static_cast<UINT>((std::min)(avail, budget));
					if (!maxSpan)
						return false;
					// Determine the live extent of this unbounded range: cover every
					// patched slot and all populated descriptors in the shadow heap.
					UINT extent = 0;
					if (!range.registerSpace && parameter.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL) {
						for (const auto &[target, name] : resources) {
							if (target.first == range.rangeType && target.second >= range.baseShaderRegister) {
								const UINT64 rel = UINT64(target.second) - range.baseShaderRegister;
								if (rel >= maxSpan)
									return false;
								extent = (std::max)(extent, static_cast<UINT>(rel + 1));
							}
						}
					}
					if (source.heap->stateLocks) {
						const UINT scanLimit = (std::min)(maxSpan, 2048u);
						for (UINT i = scanLimit; i > extent; --i) {
							DescriptorHeapRecord::StateLocks::SlotIdentity id;
							if (source.heap->stateLocks->ObserveSlotIdentity(
									source.slot + range.effectiveOffset + i - 1, &id) && id.valueId) {
								extent = i;
								break;
							}
						}
					}
					rangeDescriptors = extent ? extent : (std::min)(maxSpan, 1u);
				}
				const UINT64 end = UINT64(range.effectiveOffset) + rangeDescriptors;
				if (end > capacity - index || end > PreSkinDescriptorRingMaximumCapacity - total)
					return false;
				count = (std::max)(count, static_cast<UINT>(end));
				if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && !writableTexturesRead.empty() &&
					parameter.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL) {
					for (UINT i = 0; i < rangeDescriptors; ++i) {
						if (!range.registerSpace && resources.contains({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, range.baseShaderRegister + i}))
							continue;
						auto uav = source;
						uav.slot += range.effectiveOffset + i;
						if (!CheckInheritedUav(uav, writableTexturesRead))
							return false;
					}
				}
				if (range.registerSpace || parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL)
					continue;
				for (const auto &[target, name] : resources) {
					const auto [type, slot] = target;
					if (range.rangeType != type || slot < range.baseShaderRegister || slot - range.baseShaderRegister >= rangeDescriptors)
						continue;
					const UINT offset = range.effectiveOffset + (slot - range.baseShaderRegister);
					auto &patch = patches.emplace_back(Patch{type, slot, total + offset});
					// A CBV has no resource-specific format. Its range locates the slot even for a null game view.
					if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
						constexpr UINT bounded = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
							D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS;
						patch.fullConstantWindow = root.version >= 0x11 && !(range.flags & bounded);
						patch.staticData = (range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC) != 0;
					} else if (!ReadOriginal(cpu + SIZE_T(offset) * stride, patch)) {
						return false;
					}
				}
			}
			tables.push_back({parameter.rootParameterIndex, total, count, source});
			total += count;
		}
		return patches.size() + roots.size() + inlineConstants.size() == resources.size();
	}

	bool CopyTables(ID3D12Device *device, ID3D12GraphicsCommandList *list)
	{
		if (tables.empty())
			return true;
		if (!EnsurePreSkinDescriptorRingLocked(device, list, total, &cpuBase, &gpuBase, &increment, &heap))
			return false;
		for (const auto &table : tables)
			if (!DX12DescriptorHeapShadowUtils::CopyReadableDescriptors(table.source, table.count, Cpu(table.offset)))
				return false;
		// Reject a table whose inherited UAV changed between validation and copying.
		for (const auto &[source, version] : checkedUavs) {
			DescriptorHeapRecord::StateLocks::SlotIdentity after;
			if (!source.heap->stateLocks->ObserveSlotIdentity(source.slot, &after) || after.version != version)
				return false;
		}
		return true;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE Cpu(UINT offset) const { return {cpuBase.ptr + SIZE_T(offset) * increment}; }

	void Bind(ID3D12GraphicsCommandList *list, const DX12SimulateContext &state) const
	{
		for (const auto &root : roots)
			SetRoot(list, root, root.replacement);
		for (const auto &patch : inlineConstants)
			if (!patch.replacement.empty())
				list->SetComputeRoot32BitConstants(patch.root, static_cast<UINT>(patch.replacement.size()), patch.replacement.data(), 0);
		if (!heap)
			return;
		ID3D12DescriptorHeap *heaps[]{heap, state.samplerHeap};
		list->SetDescriptorHeaps(state.samplerHeap ? 2 : 1, heaps);
		for (const auto &table : tables)
			list->SetComputeRootDescriptorTable(table.root, {gpuBase.ptr + UINT64(table.offset) * increment});
		// SetDescriptorHeaps also invalidates sampler tables.
		for (const auto &table : samplers)
			list->SetComputeRootDescriptorTable(table.rootParameterIndex, table.baseDescriptor);
	}

	void Restore(ID3D12GraphicsCommandList *list, const DX12SimulateContext &state) const
	{
		for (const auto &root : roots)
			SetRoot(list, root, root.original);
		for (const auto &patch : inlineConstants)
			list->SetComputeRoot32BitConstants(patch.root, static_cast<UINT>(patch.original.size()), patch.original.data(), 0);
		if (!heap)
			return;
		ID3D12DescriptorHeap *heaps[]{state.cbvSrvUavHeap, state.samplerHeap};
		list->SetDescriptorHeaps(state.samplerHeap ? 2 : 1, heaps);
		for (const auto &table : state.computeRootTables)
			if (table.valid)
				list->SetComputeRootDescriptorTable(table.rootParameterIndex, table.baseDescriptor);
		for (const auto &table : state.graphicsRootTables)
			if (table.valid)
				list->SetGraphicsRootDescriptorTable(table.rootParameterIndex, table.baseDescriptor);
	}

	std::vector<Patch> patches;
	std::vector<RootPatch> roots;
	std::vector<InlinePatch> inlineConstants;
private:
	bool CheckInheritedUav(const HeapSlot &slot, const std::vector<const DX12TextureView *> &reads)
	{
		DescriptorHeapRecord::StateLocks::SlotIdentity identity;
		DescriptorRecord record;
		const SIZE_T cpu = slot.heap->cpuStart + SIZE_T(slot.slot) * slot.heap->increment;
		if (!slot.heap->stateLocks || !slot.heap->stateLocks->ObserveSlotIdentity(slot.slot, &identity) ||
			!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &record) ||
			record.valueId != identity.valueId || record.kindId != DescriptorKind::UAV_ID)
			return false;
		for (const auto *view : reads) {
			if (view->resource.Get() != record.resource)
				continue;
			const auto desc = view->resource->GetDesc();
			DX12CapturedTextureRange read;
			if (!read.Set(desc, view->desc, view->gameAllocation) || read.OverlapsUav(desc, record.hasDesc ? &record.uav : nullptr))
				return false;
		}
		checkedUavs.push_back({slot, identity.version});
		return true;
	}

	bool PrepareInline(const DX12SimulateContext &state, const DX12RootParameterSummary &parameter, UINT64 generation)
	{
		const UINT index = parameter.rootParameterIndex;
		const UINT count = parameter.num32BitValues;
		const UINT *values = DX12ObservedComputeConstants(state, parameter, generation, ~UINT64{0});
		if (!values)
			return false;
		inlineConstants.push_back({parameter.shaderRegister, index, {values, values + count}, std::vector<UINT>(count)});
		return true;
	}

	static bool ReadOriginal(SIZE_T cpu, Patch &patch)
	{
		auto &record = patch.original;
		const bool srv = patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		if (!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &record) ||
			record.kindId != (srv ? DescriptorKind::SRV_ID : DescriptorKind::UAV_ID))
			return false;
		return DescribeCallerView(record);
	}

	static void SetRoot(ID3D12GraphicsCommandList *list, const RootPatch &root, D3D12_GPU_VIRTUAL_ADDRESS address)
	{
		if (root.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
			list->SetComputeRootConstantBufferView(root.root, address);
		else if (root.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
			list->SetComputeRootShaderResourceView(root.root, address);
		else
			list->SetComputeRootUnorderedAccessView(root.root, address);
	}

	UINT total = 0;
	std::vector<Table> tables;
	std::vector<CheckedUav> checkedUavs;
	std::vector<RootTableState> samplers;
	D3D12_CPU_DESCRIPTOR_HANDLE cpuBase{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpuBase{};
	UINT increment = 0;
	ID3D12DescriptorHeap *heap = nullptr;
};

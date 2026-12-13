#include "DX12ModRuntimeInternal.h"
#include "DX12InheritedComputeViews.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include <charconv>

namespace {
constexpr auto samplerHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;

// CSSetSamplers defines this state for an unbound DX11 sampler.
D3D12_SAMPLER_DESC2 DefaultSampler(bool comparison = false)
{
	D3D12_SAMPLER_DESC2 desc{};
	desc.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	desc.AddressU = desc.AddressV = desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	desc.MaxAnisotropy = 1;
	desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	std::fill_n(desc.FloatBorderColor, 4, 1.0f);
	desc.MinLOD = -FLT_MAX;
	desc.MaxLOD = FLT_MAX;
	return desc;
}

D3D12_SAMPLER_DESC2 FromStatic(const D3D12_STATIC_SAMPLER_DESC1 &source)
{
	D3D12_SAMPLER_DESC2 desc{};
	desc.Filter = source.Filter;
	desc.AddressU = source.AddressU;
	desc.AddressV = source.AddressV;
	desc.AddressW = source.AddressW;
	desc.MipLODBias = source.MipLODBias;
	desc.MaxAnisotropy = source.MaxAnisotropy;
	desc.ComparisonFunc = source.ComparisonFunc;
	desc.MinLOD = source.MinLOD;
	desc.MaxLOD = source.MaxLOD;
	desc.Flags = source.Flags;
	if (source.BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT ||
		source.BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK_UINT) {
		desc.Flags |= D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR;
		std::fill_n(desc.UintBorderColor, 3, source.BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT ? 1u : 0u);
		desc.UintBorderColor[3] = 1;
	} else {
		std::fill_n(desc.FloatBorderColor, 3, source.BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE ? 1.0f : 0.0f);
		desc.FloatBorderColor[3] = source.BorderColor == D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK ? 0.0f : 1.0f;
	}
	return desc;
}

bool WriteSampler(ID3D12Device *device, D3D12_CPU_DESCRIPTOR_HANDLE destination,
	const D3D12_SAMPLER_DESC2 &desc, bool comparison)
{
	if (comparison != D3D12_DECODE_IS_COMPARISON_FILTER(desc.Filter))
		return false;
	if (desc.Flags == D3D12_SAMPLER_FLAG_NONE) {
		D3D12_SAMPLER_DESC legacy;
		static_assert(sizeof(legacy) == offsetof(D3D12_SAMPLER_DESC2, Flags));
		memcpy(&legacy, &desc, sizeof(legacy));
		device->CreateSampler(&legacy, destination);
	} else {
		Microsoft::WRL::ComPtr<ID3D12Device11> extended;
		if (FAILED(device->QueryInterface(IID_PPV_ARGS(&extended))))
			return false;
		extended->CreateSampler2(&desc, destination);
	}
	return true;
}

bool ReadUnsigned(std::string_view &operand, UINT &value)
{
	const auto end = operand.data() + operand.size();
	const auto number = std::from_chars(operand.data(), end, value);
	if (number.ec != std::errc() || !std::string_view(number.ptr, end).starts_with(", "))
		return false;
	operand.remove_prefix(number.ptr - operand.data() + 2);
	return true;
}
}

// Legacy DXIL (SM6.0-6.5) emits @dx.op.createHandle(i32 57, i8 class, i32 rangeId, i32 index, i1 nonUniform).
// SM6.6+ emits @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 lower, i32 upper, i32 space, i8 class }, i32 index, i1 nonUniform).
// Supports both constant-indexed unbounded sampler arrays (StaticSlots) and
// dynamically-indexed unbounded sampler arrays (DynamicTable, bound directly from the game's sampler heap).
DX12UnboundedSamplerResult DX12AppendStaticSamplerIndices(std::span<const uint8_t> bytecode,
	const D3D12_SHADER_INPUT_BIND_DESC &binding,
	std::vector<D3D12_DESCRIPTOR_RANGE> &ranges, std::vector<DX12ComputeSamplerSlot> &slots)
{
	const auto listing = DX12DisassembleDxil(bytecode);
	if (!listing)
		return DX12UnboundedSamplerResult::Failed;
	std::string_view text(listing->GetStringPointer(), listing->GetStringLength());
	constexpr std::string_view legacyFn = "@dx.op.createHandle(";
	constexpr std::string_view legacyArgs = "@dx.op.createHandle(i32 57, i8 ";
	constexpr std::string_view modernFn = "@dx.op.createHandleFromBinding(";
	constexpr std::string_view modernArgs = "@dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind ";
	const auto available = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE - slots.size();
	std::vector<bool> used;
	bool sawDynamic = false;
	while (!text.empty()) {
		const auto newline = text.find('\n');
		auto line = text.substr(0, newline);
		text.remove_prefix(newline == text.npos ? text.size() : newline + 1);
		line = line.substr(0, line.find(';'));
		if (line.starts_with("declare "))
			continue;

		constexpr std::string_view i32 = "i32 ";
		const auto legacyPos = line.find(legacyFn);
		const auto modernPos = line.find(modernFn);
		if (legacyPos != line.npos) {
			auto operands = line.substr(legacyPos);
			if (!operands.starts_with(legacyArgs))
				continue;
			operands.remove_prefix(legacyArgs.size());
			UINT resourceClass = 0, rangeId = 0;
			if (!ReadUnsigned(operands, resourceClass) || !operands.starts_with(i32))
				return DX12UnboundedSamplerResult::Failed;
			operands.remove_prefix(i32.size());
			if (!ReadUnsigned(operands, rangeId))
				return DX12UnboundedSamplerResult::Failed;
			if (resourceClass != 3 || rangeId != binding.uID)
				continue;
			if (!operands.starts_with(i32))
				return DX12UnboundedSamplerResult::Failed;
			operands.remove_prefix(i32.size());
			UINT slot = 0;
			if (!ReadUnsigned(operands, slot)) {
				sawDynamic = true;
				continue;
			}
			if (slot < binding.BindPoint || slot - binding.BindPoint >= available)
				return DX12UnboundedSamplerResult::Failed;
			const auto offset = slot - binding.BindPoint;
			if (used.size() <= offset)
				used.resize(offset + 1);
			used[offset] = true;
		} else if (modernPos != line.npos) {
			auto operands = line.substr(modernPos);
			if (!operands.starts_with(modernArgs))
				continue;
			operands.remove_prefix(modernArgs.size());
			if (!operands.starts_with("{ i32 "))
				continue;
			operands.remove_prefix(6);
			UINT lower = 0;
			if (!ReadUnsigned(operands, lower))
				continue;
			// Next field is upper (either i32 -1 or i32 N), then space, then i8 class
			const auto braceEnd = operands.find("}, ");
			if (braceEnd == operands.npos)
				continue;
			const std::string_view bindStruct = operands.substr(0, braceEnd);
			if (bindStruct.find("i8 3") == bindStruct.npos)
				continue;
			if (lower != binding.BindPoint)
				continue;
			operands.remove_prefix(braceEnd + 3);
			if (!operands.starts_with(i32))
				return DX12UnboundedSamplerResult::Failed;
			operands.remove_prefix(i32.size());
			UINT slot = 0;
			if (!ReadUnsigned(operands, slot)) {
				sawDynamic = true;
				continue;
			}
			if (slot < binding.BindPoint || slot - binding.BindPoint >= available)
				return DX12UnboundedSamplerResult::Failed;
			const auto offset = slot - binding.BindPoint;
			if (used.size() <= offset)
				used.resize(offset + 1);
			used[offset] = true;
		}
	}
	if (sawDynamic) {
		ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, UINT_MAX, binding.BindPoint, 0, 0});
		return DX12UnboundedSamplerResult::DynamicTable;
	}
	if (used.empty())
		return DX12UnboundedSamplerResult::Failed;
	ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, UINT_MAX, binding.BindPoint, 0, static_cast<UINT>(slots.size())});
	for (UINT offset = 0; offset < used.size(); ++offset)
		slots.push_back({binding.BindPoint + offset, (binding.uFlags & D3D_SIF_COMPARISON_SAMPLER) != 0, used[offset]});
	return DX12UnboundedSamplerResult::StaticSlots;
}

bool DX12ComputeSamplerTable::PrepareDirectDynamic(ID3D12Device *device, const DX12SimulateContext &state,
	const DX12RootSignatureSummary *root, const DX12DynamicSamplerBinding &dynamicSampler)
{
	if (!device || !root || !state.samplerHeap)
		return false;
	const UINT stride = device->GetDescriptorHandleIncrementSize(samplerHeapType);
	const UINT64 heapStart = state.samplerHeap->GetGPUDescriptorHandleForHeapStart().ptr;
	const UINT capacity = state.samplerHeap->GetDesc().NumDescriptors;
	for (const auto &parameter : root->parameters) {
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
			parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL ||
			parameter.rootParameterIndex >= std::size(state.computeRootTables))
			continue;
		const auto &bound = state.computeRootTables[parameter.rootParameterIndex];
		if (!bound.valid || !stride || bound.baseDescriptor.ptr < heapStart ||
			(bound.baseDescriptor.ptr - heapStart) % stride)
			continue;
		const UINT64 baseIndex = (bound.baseDescriptor.ptr - heapStart) / stride;
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER || range.registerSpace != 0)
				continue;
			if (dynamicSampler.baseRegister < range.baseShaderRegister)
				continue;
			const UINT64 rel = UINT64(dynamicSampler.baseRegister) - range.baseShaderRegister;
			if (range.numDescriptors != UINT_MAX && rel >= range.numDescriptors)
				continue;
			const UINT64 totalOffset = UINT64(range.effectiveOffset) + rel;
			if (baseIndex >= capacity || totalOffset >= capacity - baseIndex)
				continue;
			heap = state.samplerHeap;
			gpu = { bound.baseDescriptor.ptr + totalOffset * stride };
			return true;
		}
	}
	return false;
}

bool DX12LiveComputeSampler::Refresh(ID3D12Device *device)
{
	DescriptorRecord record;
	if (!DX12StageGates::CompleteLogicalViews() ||
		!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(source.ptr, samplerHeapType, &record) ||
		record.kindId != DescriptorKind::Sampler_ID || !record.hasDesc || !record.valueId ||
		(record.valueId != valueId && !WriteSampler(device, destination, record.sampler, comparison))) {
		valueId = 0;
		return false;
	}
	valueId = record.valueId;
	return true;
}

bool DX12ComputeSamplerTable::Prepare(ID3D12Device *device, const DX12SimulateContext &state,
	const DX12RootSignatureSummary *root, const std::vector<DX12ComputeSamplerSlot> &slots)
{
	if (!root && state.computeRootSignature)
		return false;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	UINT stride = 0;
	if (!DX12AllocateInheritedComputeTable(device, samplerHeapType, static_cast<UINT>(slots.size()), cpu, gpu, stride, heap))
		return false;
	for (const auto &slot : slots) {
		D3D12_CPU_DESCRIPTOR_HANDLE destination = cpu;
		cpu.ptr += stride;
		if (!slot.used) {
			WriteSampler(device, destination, DefaultSampler(slot.comparison), slot.comparison);
			continue;
		}
		if (root && root->staticSamplers) {
			const auto &samplers = *root->staticSamplers;
			auto it = std::ranges::find_if(samplers, [&](const auto &desc) {
				return desc.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL && !desc.RegisterSpace && desc.ShaderRegister == slot.slot;
			});
			if (it != samplers.end()) {
				if (!WriteSampler(device, destination, FromStatic(*it), slot.comparison))
					return false;
				continue;
			}
		}
		const DX12RootDescriptorRangeSummary *table = nullptr;
		if (root) {
			for (const auto &parameter : root->parameters) {
				if (parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL)
					continue;
				auto it = std::ranges::find_if(parameter.ranges, [&](const auto &range) {
					return range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER && !range.registerSpace &&
						slot.slot >= range.baseShaderRegister && slot.slot - range.baseShaderRegister < range.numDescriptors;
				});
				if (it != parameter.ranges.end()) {
					table = &*it;
					break;
				}
			}
		}
		if (!table) {
			// Comparison functions must come from the game's matching sampler.
			if (slot.comparison || !WriteSampler(device, destination, DefaultSampler(), false))
				return false;
			continue;
		}
		DX12LiveComputeSampler sampler{{}, destination, slot.comparison};
		if (!DX12BoundTableSource(device, state, *table, slot.slot, sampler.source)) {
			if (slot.comparison || !WriteSampler(device, destination, DefaultSampler(), false))
				return false;
			continue;
		}
		const bool ready = sampler.Refresh(device);
		if (root->version < 0x11 || (table->flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)) {
			if (!ready)
				WriteSampler(device, destination, DefaultSampler(slot.comparison), slot.comparison);
			live.push_back(sampler);
		} else if (!ready) {
			if (slot.comparison || !WriteSampler(device, destination, DefaultSampler(), false))
				return false;
		}
	}
	return true;
}

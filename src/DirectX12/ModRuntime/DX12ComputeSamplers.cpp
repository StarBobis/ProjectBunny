#include "DX12ModRuntimeInternal.h"
#include "DX12InheritedComputeViews.h"

namespace {
constexpr auto samplerHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;

// CSSetSamplers defines this state for an unbound DX11 sampler.
D3D12_SAMPLER_DESC2 DefaultSampler()
{
	D3D12_SAMPLER_DESC2 desc{};
	desc.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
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
}

bool DX12LiveComputeSampler::Refresh(ID3D12Device *device)
{
	DescriptorRecord record;
	if (!DX12StageGates::CompleteLogical() ||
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
			if (!WriteSampler(device, destination, DefaultSampler(), slot.comparison))
				return false;
			continue;
		}
		DX12LiveComputeSampler sampler{{}, destination, slot.comparison};
		if (!DX12ComputeTableSource(device, state, *table, slot.slot, sampler.source))
			return false;
		const bool ready = sampler.Refresh(device);
		if (root->version < 0x11 || (table->flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)) {
			if (!ready) {
				auto placeholder = DefaultSampler();
				if (slot.comparison)
					placeholder.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
				WriteSampler(device, destination, placeholder, slot.comparison);
			}
			live.push_back(sampler);
		} else if (!ready)
			return false;
	}
	return true;
}

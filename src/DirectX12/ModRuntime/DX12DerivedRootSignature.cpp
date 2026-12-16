#include "DX12ModRuntimeInternal.h"
#include "DX12DerivedRootSignature.h"
#include "DX12CustomShaderCompile.h"
#include "DX12CustomShaderRegisters.h"
#include "DX12InheritedComputeViews.h"
#include "DX12UploadPageAllocator.h"
#include "Core/DX12DirectDrawConfig.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>

using Microsoft::WRL::ComPtr;

namespace {

struct AugmentedRootCacheKey {
	ID3D12RootSignature *original = nullptr;
	bool needStreamOutput = false;
	int iniParamsSlot = -1;
	bool needIniParams = false;
	bool isCompute = false;

	auto operator<=>(const AugmentedRootCacheKey &) const = default;
};

struct DeviceIniParamsSurface {
	ComPtr<ID3D12Resource> texture;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
};

std::mutex gDerivedRootMutex;
std::map<AugmentedRootCacheKey, DX12AugmentedRootResult> gAugmentedRootCache;
std::map<ID3D12Device *, DeviceIniParamsSurface> gDeviceIniParamsSurfaces;
DX12UploadPageAllocator gIniParamsUploads;

constexpr D3D12_RESOURCE_STATES kIniParamsReadState =
	D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

bool ReadOriginalRootBlob(ID3D12RootSignature *root, std::vector<unsigned char> &bytes)
{
	if (!root)
		return false;
	auto *unwrapped = DX12WrapperRuntimeUtils::UnwrapRootSignature(root);
	UINT size = 0;
	unwrapped->GetPrivateData(DX12DirectDraw::NativeRootBlob, &size, nullptr);
	if (!size || size > 64 * 1024)
		return false;
	bytes.resize(size);
	return SUCCEEDED(unwrapped->GetPrivateData(DX12DirectDraw::NativeRootBlob, &size, bytes.data())) &&
		size == bytes.size();
}

bool RootCoversSrvSlot(const D3D12_ROOT_SIGNATURE_DESC1 &desc, UINT slot, bool isCompute)
{
	for (UINT i = 0; i < desc.NumParameters; ++i) {
		const auto &param = desc.pParameters[i];
		if (isCompute && param.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL)
			continue;
		if (param.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			continue;
		for (UINT r = 0; r < param.DescriptorTable.NumDescriptorRanges; ++r) {
			const auto &range = param.DescriptorTable.pDescriptorRanges[r];
			if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.RegisterSpace != 0)
				continue;
			if (slot >= range.BaseShaderRegister &&
				(range.NumDescriptors == UINT_MAX || slot - range.BaseShaderRegister < range.NumDescriptors))
				return true;
		}
	}
	return false;
}

bool EnsureIniParamsSurface(ID3D12Device *device, DeviceIniParamsSurface &out)
{
	auto it = gDeviceIniParamsSurfaces.find(device);
	if (it != gDeviceIniParamsSurfaces.end() && it->second.texture) {
		out = it->second;
		return true;
	}
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
	desc.Width = Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;

	DeviceIniParamsSurface surface;
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			kIniParamsReadState, nullptr, IID_PPV_ARGS(&surface.texture))))
		return false;
	UINT64 totalBytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, &surface.footprint, nullptr, nullptr, &totalBytes);
	gDeviceIniParamsSurfaces[device] = surface;
	out = surface;
	return true;
}

void ReplayTrackedRootArguments(ID3D12GraphicsCommandList *list, const DX12SimulateContext &state,
	const DX12RootSignatureSummary &summary, bool isCompute,
	const std::vector<std::pair<UINT, D3D12_GPU_DESCRIPTOR_HANDLE>> *tableOverrides)
{
	const auto &tables = isCompute ? state.computeRootTables : state.graphicsRootTables;
	const auto &descriptors = isCompute ? state.computeRootDescriptors : state.graphicsRootDescriptors;
	const auto &constants = isCompute ? state.computeRootConstants : state.graphicsRootConstants;

	for (const auto &param : summary.parameters) {
		const UINT idx = param.rootParameterIndex;
		if (idx >= MaxRootParameters)
			continue;
		switch (param.parameterType) {
		case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
			D3D12_GPU_DESCRIPTOR_HANDLE handle{};
			bool hasHandle = false;
			if (tableOverrides) {
				for (const auto &[ovIdx, ovHandle] : *tableOverrides) {
					if (ovIdx == idx) {
						handle = ovHandle;
						hasHandle = true;
						break;
					}
				}
			}
			if (!hasHandle && tables[idx].valid) {
				handle = tables[idx].baseDescriptor;
				hasHandle = true;
			}
			if (hasHandle) {
				if (isCompute)
					list->SetComputeRootDescriptorTable(idx, handle);
				else
					list->SetGraphicsRootDescriptorTable(idx, handle);
			}
			break;
		}
		case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
			const auto &c = constants[idx];
			if (c.valid && param.num32BitValues > 0) {
				const UINT count = (std::min)(param.num32BitValues, static_cast<UINT>(D3D12_MAX_ROOT_COST));
				if (isCompute)
					list->SetComputeRoot32BitConstants(idx, count, c.values, 0);
				else
					list->SetGraphicsRoot32BitConstants(idx, count, c.values, 0);
			}
			break;
		}
		case D3D12_ROOT_PARAMETER_TYPE_CBV: {
			const auto &d = descriptors[idx];
			if (d.valid && d.address) {
				if (isCompute)
					list->SetComputeRootConstantBufferView(idx, d.address);
				else
					list->SetGraphicsRootConstantBufferView(idx, d.address);
			}
			break;
		}
		case D3D12_ROOT_PARAMETER_TYPE_SRV: {
			const auto &d = descriptors[idx];
			if (d.valid && d.address) {
				if (isCompute)
					list->SetComputeRootShaderResourceView(idx, d.address);
				else
					list->SetGraphicsRootShaderResourceView(idx, d.address);
			}
			break;
		}
		case D3D12_ROOT_PARAMETER_TYPE_UAV: {
			const auto &d = descriptors[idx];
			if (d.valid && d.address) {
				if (isCompute)
					list->SetComputeRootUnorderedAccessView(idx, d.address);
				else
					list->SetGraphicsRootUnorderedAccessView(idx, d.address);
			}
			break;
		}
		default:
			break;
		}
	}
}

struct CopiedTableEntry {
	UINT rootParameterIndex = 0;
	UINT offsetInStaging = 0;
	UINT descriptorCount = 0;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlot source;
};

} // namespace

bool DX12ShaderDetectIniParams(const void *bytes, SIZE_T size, int configuredRegister,
	UINT *outRegister, bool *outIsBuffer)
{
	if (!bytes || !size)
		return false;
	ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes, size, &reflection)) ||
		FAILED(reflection->GetDesc(&desc)))
		return false;
	for (UINT i = 0; i < desc.BoundResources; ++i) {
		D3D12_SHADER_INPUT_BIND_DESC bind{};
		if (FAILED(reflection->GetResourceBindingDesc(i, &bind)) || bind.Space != 0)
			continue;
		if (bind.Type != D3D_SIT_TEXTURE || bind.ReturnType != D3D_RETURN_TYPE_FLOAT)
			continue;
		const bool isTex1D = bind.Dimension == D3D_SRV_DIMENSION_TEXTURE1D;
		const bool isBuf = bind.Dimension == D3D_SRV_DIMENSION_BUFFER;
		if (!isTex1D && !isBuf)
			continue;
		const bool nameMatch = bind.Name && !_stricmp(bind.Name, "IniParams");
		const bool regMatch = isTex1D && configuredRegister >= 0 &&
			static_cast<UINT>(configuredRegister) >= bind.BindPoint &&
			(bind.BindCount == 0 || static_cast<UINT>(configuredRegister) - bind.BindPoint < bind.BindCount);
		if (nameMatch || regMatch) {
			if (outRegister)
				*outRegister = nameMatch ? bind.BindPoint : static_cast<UINT>(configuredRegister);
			if (outIsBuffer)
				*outIsBuffer = isBuf;
			return true;
		}
	}
	return false;
}

bool DX12AugmentRootSignature(ID3D12Device *device, UINT nodeMask, ID3D12RootSignature *originalRoot,
	bool needStreamOutput, int iniParamsSlot, bool needIniParams, bool iniParamsIsBuffer,
	bool isCompute, DX12AugmentedRootResult &out)
{
	out = {};
	if (!device || !originalRoot || (!needStreamOutput && !needIniParams))
		return false;
	auto *unwrappedRoot = DX12WrapperRuntimeUtils::UnwrapRootSignature(originalRoot);
	const AugmentedRootCacheKey key{ unwrappedRoot, needStreamOutput, needIniParams ? iniParamsSlot : -1,
		needIniParams, isCompute };
	{
		std::lock_guard lock(gDerivedRootMutex);
		const auto it = gAugmentedRootCache.find(key);
		if (it != gAugmentedRootCache.end()) {
			out = it->second;
			if (out.rootSignature && !DX12HotPathState::augmentedRootActive.load(std::memory_order_relaxed)) {
				DX12HotPathState::augmentedRootActive.store(true, std::memory_order_release);
				DX12HotPathState::Update();
			}
			return out.rootSignature != nullptr;
		}
	}

	std::vector<unsigned char> blob;
	if (!ReadOriginalRootBlob(unwrappedRoot, blob))
		return false;
	ComPtr<ID3D12VersionedRootSignatureDeserializer> unpacked;
	if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob.data(), blob.size(), IID_PPV_ARGS(&unpacked))))
		return false;
	const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *loaded = nullptr;
	if (FAILED(unpacked->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &loaded)) || !loaded)
		return false;
	const auto &source = loaded->Desc_1_1;
	const bool addSoFlag = needStreamOutput && !(source.Flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT);
	const bool addIniParams = needIniParams && iniParamsSlot >= 0 &&
		!RootCoversSrvSlot(source, static_cast<UINT>(iniParamsSlot), isCompute);
	if (!addSoFlag && !addIniParams)
		return false;

	std::vector<D3D12_ROOT_PARAMETER1> parameters(source.pParameters, source.pParameters + source.NumParameters);
	D3D12_DESCRIPTOR_RANGE1 iniParamsRange{};
	UINT iniParamsParamIndex = UINT_MAX;
	if (addIniParams) {
		iniParamsParamIndex = static_cast<UINT>(parameters.size());
		iniParamsRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		iniParamsRange.NumDescriptors = 1;
		iniParamsRange.BaseShaderRegister = static_cast<UINT>(iniParamsSlot);
		iniParamsRange.RegisterSpace = 0;
		iniParamsRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
		iniParamsRange.OffsetInDescriptorsFromTableStart = 0;

		D3D12_ROOT_PARAMETER1 added{};
		added.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		added.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		added.DescriptorTable = { 1, &iniParamsRange };
		parameters.push_back(added);
	}

	UINT cost = 0;
	for (const auto &p : parameters) {
		if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			cost += 1;
		else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
			cost += p.Constants.Num32BitValues;
		else
			cost += 2;
	}
	if (cost > D3D12_MAX_ROOT_COST)
		return false;

	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	desc.Desc_1_1.NumParameters = static_cast<UINT>(parameters.size());
	desc.Desc_1_1.pParameters = parameters.empty() ? nullptr : parameters.data();
	desc.Desc_1_1.NumStaticSamplers = source.NumStaticSamplers;
	desc.Desc_1_1.pStaticSamplers = source.pStaticSamplers;
	desc.Desc_1_1.Flags = source.Flags | (addSoFlag ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT : D3D12_ROOT_SIGNATURE_FLAG_NONE);

	ComPtr<ID3DBlob> encoded;
	if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &encoded, nullptr)) || !encoded)
		return false;
	auto *nativeDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	ComPtr<ID3D12RootSignature> created;
	if (FAILED(nativeDevice->CreateRootSignature(nodeMask, encoded->GetBufferPointer(),
			encoded->GetBufferSize(), IID_PPV_ARGS(&created))) || !created)
		return false;

	DX12AugmentedRootResult result;
	result.rootSignature = std::move(created);
	result.iniParamsRootParam = iniParamsParamIndex;
	result.originalParamCount = source.NumParameters;
	result.iniParamsIsBuffer = iniParamsIsBuffer;
	result.iniParamsRegister = addIniParams ? iniParamsSlot : -1;

	{
		std::lock_guard lock(gDerivedRootMutex);
		gAugmentedRootCache[key] = result;
	}
	if (!DX12HotPathState::augmentedRootActive.load(std::memory_order_relaxed)) {
		DX12HotPathState::augmentedRootActive.store(true, std::memory_order_release);
		DX12HotPathState::Update();
	}
	out = std::move(result);
	return true;
}

void DX12ClearDerivedRootSignatures()
{
	std::lock_guard lock(gDerivedRootMutex);
	gAugmentedRootCache.clear();
	gDeviceIniParamsSurfaces.clear();
	gIniParamsUploads.Reset();
}

bool GetOrDeserializeRootSummary(ID3D12RootSignature *root, DX12RootSignatureSummary &out)
{
	if (!root)
		return false;
	if (DX12GetRootSignatureSummary(root, &out) && out.parsed)
		return true;
	std::vector<unsigned char> blob;
	ComPtr<ID3D12VersionedRootSignatureDeserializer> unpacked;
	const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *loaded = nullptr;
	if (!ReadOriginalRootBlob(DX12WrapperRuntimeUtils::UnwrapRootSignature(root), blob) ||
		FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob.data(), blob.size(), IID_PPV_ARGS(&unpacked))) ||
		FAILED(unpacked->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &loaded)) || !loaded)
		return false;
	out = {};
	out.parsed = true;
	const auto &src = loaded->Desc_1_1;
	for (UINT i = 0; i < src.NumParameters; ++i) {
		DX12RootParameterSummary ps{};
		ps.rootParameterIndex = i;
		ps.parameterType = src.pParameters[i].ParameterType;
		ps.shaderVisibility = src.pParameters[i].ShaderVisibility;
		if (ps.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
			ps.shaderRegister = src.pParameters[i].Constants.ShaderRegister;
			ps.registerSpace = src.pParameters[i].Constants.RegisterSpace;
			ps.num32BitValues = src.pParameters[i].Constants.Num32BitValues;
		} else if (ps.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
			ps.parameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
			ps.parameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
			ps.shaderRegister = src.pParameters[i].Descriptor.ShaderRegister;
			ps.registerSpace = src.pParameters[i].Descriptor.RegisterSpace;
		} else if (ps.parameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
			UINT running = 0;
			const auto &t = src.pParameters[i].DescriptorTable;
			for (UINT r = 0; r < t.NumDescriptorRanges; ++r) {
				const auto &dr = t.pDescriptorRanges[r];
				DX12RootDescriptorRangeSummary rs{};
				rs.rootParameterIndex = i;
				rs.rangeIndex = r;
				rs.rangeType = dr.RangeType;
				rs.numDescriptors = dr.NumDescriptors;
				rs.baseShaderRegister = dr.BaseShaderRegister;
				rs.registerSpace = dr.RegisterSpace;
				rs.flags = dr.Flags;
				rs.effectiveOffset = dr.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ?
					running : dr.OffsetInDescriptorsFromTableStart;
				rs.shaderVisibility = ps.shaderVisibility;
				running = dr.NumDescriptors == UINT_MAX ? UINT_MAX : rs.effectiveOffset + dr.NumDescriptors;
				ps.ranges.push_back(rs);
			}
		}
		out.parameters.push_back(std::move(ps));
	}
	return true;
}

bool DX12AugmentedRootBindScope::Bind(ID3D12GraphicsCommandList *list, DX12SimulateContext &state,
	ID3D12RootSignature *augmentedRoot, UINT iniParamsRootParam, bool iniParamsIsBuffer,
	bool isCompute, const float *iniParams)
{
	if (!list || !augmentedRoot)
		return false;
	ID3D12RootSignature *orig = isCompute ? state.computeRootSignature : state.graphicsRootSignature;
	if (!orig && state.pipelineState)
		orig = DX12GetStoredPsoRootSignature(state.pipelineState, isCompute);
	if (!orig)
		return false;
	DX12RootSignatureSummary origSummary;
	if (!GetOrDeserializeRootSummary(orig, origSummary))
		return false;

	ComPtr<ID3D12Device> device;
	if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return false;

	auto *nativeRoot = DX12WrapperRuntimeUtils::UnwrapRootSignature(augmentedRoot);
	DX12RetainRecordedPipelineObject(list, &state, nativeRoot);

	std::vector<std::pair<UINT, D3D12_GPU_DESCRIPTOR_HANDLE>> tableOverrides;
	D3D12_GPU_DESCRIPTOR_HANDLE iniParamsGpu{};
	ID3D12DescriptorHeap *modHeap = nullptr;

	if (iniParamsRootParam != UINT_MAX) {
		std::vector<float> fallbackParams;
		const float *paramData = iniParams;
		if (!paramData) {
			fallbackParams = SnapshotDx12ElementIniParams();
			paramData = fallbackParams.data();
		}
		constexpr UINT kParamBytes = Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count * 16u;

		// Check if any active non-sampler descriptor tables need to be copied alongside IniParams.
		const auto &boundTables = isCompute ? state.computeRootTables : state.graphicsRootTables;
		std::vector<CopiedTableEntry> copiedTables;
		UINT totalStaging = 1; // slot 0 = IniParams SRV
		if (state.cbvSrvUavHeap) {
			const auto heapGpu = state.cbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart().ptr;
			const auto heapCpu = state.cbvSrvUavHeap->GetCPUDescriptorHandleForHeapStart().ptr;
			const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			const UINT capacity = state.cbvSrvUavHeap->GetDesc().NumDescriptors;
			for (const auto &param : origSummary.parameters) {
				if (param.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || param.ranges.empty())
					continue;
				if (param.ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
					continue;
				if (param.rootParameterIndex >= MaxRootParameters || !boundTables[param.rootParameterIndex].valid)
					continue;
				const auto &tb = boundTables[param.rootParameterIndex];
				if (!stride || tb.baseDescriptor.ptr < heapGpu || (tb.baseDescriptor.ptr - heapGpu) % stride)
					return false;
				const UINT64 baseIndex = (tb.baseDescriptor.ptr - heapGpu) / stride;
				if (baseIndex >= capacity)
					return false;
				DX12DescriptorHeapShadowUtils::ResolvedHeapSlot src;
				const SIZE_T srcCpu = heapCpu + SIZE_T(baseIndex) * stride;
				if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(
						srcCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &src) ||
					src.heap->heap != state.cbvSrvUavHeap)
					return false;
				UINT count = 0;
				for (const auto &range : param.ranges) {
					UINT rangeCount = range.numDescriptors;
					if (rangeCount == UINT_MAX) {
						const UINT64 avail = capacity > baseIndex + range.effectiveOffset ?
							capacity - baseIndex - range.effectiveOffset : 0;
						rangeCount = static_cast<UINT>((std::min)(avail, UINT64{256}));
					}
					const UINT64 end = UINT64(range.effectiveOffset) + rangeCount;
					if (end > capacity - baseIndex || end > 2048)
						return false;
					count = (std::max)(count, static_cast<UINT>(end));
				}
				if (count > 0) {
					copiedTables.push_back({ param.rootParameterIndex, totalStaging, count, src });
					totalStaging += count;
				}
			}
		}

		D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
		D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};
		UINT increment = 0;
		{
			std::lock_guard lock(gDerivedRootMutex);
			if (!DX12AllocateInheritedComputeTable(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
					totalStaging, cpuStart, gpuStart, increment, modHeap))
				return false;
			DX12RetainRecordedPipelineObject(list, &state, modHeap);

			// Upload IniParams data and write SRV at staging slot 0.
			ComPtr<ID3D12Resource> uploadBuf;
			D3D12_GPU_VIRTUAL_ADDRESS uploadGpuVa = 0;
			if (iniParamsIsBuffer) {
				if (!gIniParamsUploads.Allocate(device.Get(), paramData, kParamBytes, &uploadBuf, &uploadGpuVa, 16))
					return false;
				DX12RetainRecordedPipelineObject(list, &state, uploadBuf.Get());
				const UINT64 byteOffset = uploadGpuVa - uploadBuf->GetGPUVirtualAddress();
				D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srv.Buffer.FirstElement = byteOffset / 16u;
				srv.Buffer.NumElements = Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count;
				device->CreateShaderResourceView(uploadBuf.Get(), &srv, cpuStart);
			} else {
				DeviceIniParamsSurface surface;
				if (!EnsureIniParamsSurface(device.Get(), surface))
					return false;
				if (!gIniParamsUploads.Allocate(device.Get(), paramData, kParamBytes, &uploadBuf, &uploadGpuVa,
						D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT))
					return false;
				DX12RetainRecordedPipelineObject(list, &state, uploadBuf.Get());
				DX12RetainRecordedPipelineObject(list, &state, surface.texture.Get());

				D3D12_RESOURCE_BARRIER toCopy{};
				toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toCopy.Transition = { surface.texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
					kIniParamsReadState, D3D12_RESOURCE_STATE_COPY_DEST };
				list->ResourceBarrier(1, &toCopy);

				D3D12_TEXTURE_COPY_LOCATION srcLoc{};
				srcLoc.pResource = uploadBuf.Get();
				srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				srcLoc.PlacedFootprint = surface.footprint;
				srcLoc.PlacedFootprint.Offset = uploadGpuVa - uploadBuf->GetGPUVirtualAddress();
				D3D12_TEXTURE_COPY_LOCATION dstLoc{};
				dstLoc.pResource = surface.texture.Get();
				dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				dstLoc.SubresourceIndex = 0;
				list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

				std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
				list->ResourceBarrier(1, &toCopy);

				D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
				srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srv.Texture1D.MipLevels = 1;
				device->CreateShaderResourceView(surface.texture.Get(), &srv, cpuStart);
			}
		}

		for (const auto &entry : copiedTables) {
			D3D12_CPU_DESCRIPTOR_HANDLE dstCpu{ cpuStart.ptr + SIZE_T(entry.offsetInStaging) * increment };
			if (!DX12DescriptorHeapShadowUtils::CopyReadableDescriptors(entry.source, entry.descriptorCount, dstCpu))
				return false;
			tableOverrides.push_back({ entry.rootParameterIndex,
				{ gpuStart.ptr + UINT64(entry.offsetInStaging) * increment } });
		}
		iniParamsGpu = gpuStart;

		originalCbvHeap = state.cbvSrvUavHeap;
		originalSamplerHeap = state.samplerHeap;
		ID3D12DescriptorHeap *heaps[2] = { modHeap, state.samplerHeap };
		list->SetDescriptorHeaps(state.samplerHeap ? 2 : 1, heaps);
		swappedHeaps = true;
	}

	if (isCompute)
		list->SetComputeRootSignature(nativeRoot);
	else
		list->SetGraphicsRootSignature(nativeRoot);

	ReplayTrackedRootArguments(list, state, origSummary, isCompute,
		tableOverrides.empty() ? nullptr : &tableOverrides);

	if (iniParamsRootParam != UINT_MAX) {
		if (isCompute)
			list->SetComputeRootDescriptorTable(iniParamsRootParam, iniParamsGpu);
		else
			list->SetGraphicsRootDescriptorTable(iniParamsRootParam, iniParamsGpu);
	}

	commandList = list;
	runtimeState = &state;
	originalRoot = orig;
	compute = isCompute;
	active = true;
	return true;
}

DX12AugmentedRootBindScope::~DX12AugmentedRootBindScope()
{
	if (!active || !commandList || !runtimeState)
		return;
	DX12InternalReplayScope replay;
	if (swappedHeaps) {
		ID3D12DescriptorHeap *heaps[2]{};
		UINT count = 0;
		if (originalCbvHeap)
			heaps[count++] = originalCbvHeap;
		if (originalSamplerHeap)
			heaps[count++] = originalSamplerHeap;
		if (count > 0)
			commandList->SetDescriptorHeaps(count, heaps);
	}
	if (originalRoot) {
		auto *nativeOrig = DX12WrapperRuntimeUtils::UnwrapRootSignature(originalRoot);
		if (compute)
			commandList->SetComputeRootSignature(nativeOrig);
		else
			commandList->SetGraphicsRootSignature(nativeOrig);
		DX12RootSignatureSummary origSummary;
		if (GetOrDeserializeRootSummary(originalRoot, origSummary))
			ReplayTrackedRootArguments(commandList, *runtimeState, origSummary, compute, nullptr);
	}
}

#include "DX12ModRuntimeInternal.h"
#include "DX12DerivedRootSignature.h"
#include "DX12CustomShaderCompile.h"
#include "DX12CustomShaderElement.h"
#include "DX12CustomShaderRegisters.h"
#include "DX12DirectDrawSrv.h"
#include "DX12InheritedComputeViews.h"
#include "DX12UploadPageAllocator.h"
#include "Core/DX12DirectDrawConfig.h"
#include "Core/ModState/DX12TextureView.h"
#include "ShaderTools/DX12DxilPsEpilogue.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <tuple>

using Microsoft::WRL::ComPtr;

namespace {

struct AugmentedRootCacheKey {
	ID3D12Device *device = nullptr;
	UINT nodeMask = 0;
	std::vector<unsigned char> originalBlob;
	bool needStreamOutput = false;
	int iniParamsSlot = -1;
	bool needIniParams = false;
	bool iniParamsIsBuffer = false;
	bool iniParamsIsRootCbv = false;
	bool isCompute = false;
	bool hasSamplerOverride = false;
	uint8_t samplerOverrideMode = 0;
	bool sampler0IsComparison = false;
	bool shaderDeclaresS0 = false;
	UINT auxSrvCount = 0;

	auto operator<=>(const AugmentedRootCacheKey &) const = default;
};

struct IniParamsTex1DCacheSlot {
	ComPtr<ID3D12Resource> texture;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT width = 0;
	UINT64 totalBytes = 0;
	uint64_t contentHash = 0;
	std::vector<uint8_t> contentBytes;
	D3D12_RESOURCE_STATES targetReadState = D3D12_RESOURCE_STATE_COMMON;
};

struct PendingIniParamsTex1DCopy {
	ID3D12Device *device = nullptr;
	ComPtr<ID3D12Resource> dstTexture;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	ComPtr<ID3D12Resource> uploadBuf;
	UINT64 uploadOffset = 0;
	D3D12_RESOURCE_STATES targetReadState = D3D12_RESOURCE_STATE_COMMON;
};

struct PreUploadCommandSlot {
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	UINT64 fenceValue = 0;
	std::vector<ComPtr<ID3D12Resource>> retainedResources;
};

struct PreUploadQueueContext {
	ID3D12Device *device = nullptr;
	D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ComPtr<ID3D12Fence> fence;
	UINT64 nextFenceValue = 1;
	uint64_t generation = 0;
	bool sentinelAttached = false;
	std::vector<PreUploadCommandSlot> slots;
};

constexpr size_t kMaxCachedIniParamsTex1DSlotsPerDevice = 64;
constexpr GUID kPreUploadQueueSentinelGuid{
	0x8d41b362, 0x5c19, 0x4f0a, {0xa2, 0x7e, 0x91, 0x44, 0x3b, 0xc8, 0x10, 0x59}
};

std::mutex gDerivedRootMutex;
std::map<AugmentedRootCacheKey, DX12AugmentedRootResult> gAugmentedRootCache;
std::map<ID3D12Device *, std::deque<IniParamsTex1DCacheSlot>> gDeviceIniParamsTex1DCache;
std::map<ID3D12Device *, std::unique_ptr<DX12UploadPageAllocator>> gDeviceIniParamsUploads;
std::map<ID3D12Device *, std::shared_ptr<const DX12TextureView>> gDeviceZeroBlack1x1SrvCache;
std::vector<PendingIniParamsTex1DCopy> gPendingIniParamsTex1DCopies;
std::map<ID3D12CommandQueue *, PreUploadQueueContext> gPreUploadQueues;
uint64_t gNextPreUploadQueueGen = 0;
std::atomic<bool> gHasPendingIniParamsTex1DUploads{false};
std::atomic<bool> gForceFailAugmentedRootBindForTest{false};
std::atomic<bool> gDerivedRootAlive{true};

struct DerivedRootLifetimeGuard {
	~DerivedRootLifetimeGuard() noexcept { gDerivedRootAlive.store(false, std::memory_order_release); }
};
DerivedRootLifetimeGuard gDerivedRootLifetimeGuard;

class PreUploadQueueSentinel final : public IUnknown {
public:
	PreUploadQueueSentinel(ID3D12CommandQueue *queue, uint64_t gen) noexcept
		: mQueue(queue), mGeneration(gen) {}

	~PreUploadQueueSentinel()
	{
		if (!mQueue || !gDerivedRootAlive.load(std::memory_order_acquire))
			return;
		std::lock_guard lock(gDerivedRootMutex);
		const auto it = gPreUploadQueues.find(mQueue);
		if (it != gPreUploadQueues.end() && it->second.generation == mGeneration)
			gPreUploadQueues.erase(it);
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
	{
		if (!object)
			return E_POINTER;
		*object = nullptr;
		if (!IsEqualIID(iid, __uuidof(IUnknown)))
			return E_NOINTERFACE;
		*object = static_cast<IUnknown *>(this);
		AddRef();
		return S_OK;
	}

	ULONG STDMETHODCALLTYPE AddRef() override { return ++mRefs; }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = --mRefs;
		if (!remaining)
			delete this;
		return remaining;
	}

private:
	ID3D12CommandQueue *mQueue = nullptr;
	uint64_t mGeneration = 0;
	std::atomic<ULONG> mRefs{1};
};

DX12UploadPageAllocator &IniParamsUploadsForDeviceLocked(ID3D12Device *device)
{
	auto &slot = gDeviceIniParamsUploads[device];
	if (!slot)
		slot = std::make_unique<DX12UploadPageAllocator>();
	return *slot;
}

constexpr D3D12_RESOURCE_STATES kIniParamsReadState =
	D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

uint64_t HashIniParamsBytes(const void *data, size_t size) noexcept
{
	uint64_t h = 14695981039346656037ull;
	const auto *bytes = static_cast<const uint8_t *>(data);
	for (size_t i = 0; i < size; ++i) {
		h ^= static_cast<uint64_t>(bytes[i]);
		h *= 1099511628211ull;
	}
	return h;
}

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

bool RootHasStaticSampler0(const D3D12_ROOT_SIGNATURE_DESC1 &desc)
{
	for (UINT i = 0; i < desc.NumStaticSamplers; ++i) {
		const auto &s = desc.pStaticSamplers[i];
		if (s.ShaderRegister == 0 && s.RegisterSpace == 0 &&
			(s.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL ||
			 s.ShaderVisibility == D3D12_SHADER_VISIBILITY_PIXEL))
			return true;
	}
	return false;
}

bool RootHasSamplerTable0(const D3D12_ROOT_SIGNATURE_DESC1 &desc)
{
	for (UINT i = 0; i < desc.NumParameters; ++i) {
		const auto &param = desc.pParameters[i];
		if (param.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			continue;
		if (param.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
			param.ShaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL)
			continue;
		for (UINT r = 0; r < param.DescriptorTable.NumDescriptorRanges; ++r) {
			const auto &range = param.DescriptorTable.pDescriptorRanges[r];
			if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER &&
				range.RegisterSpace == 0 &&
				range.BaseShaderRegister == 0 &&
				range.NumDescriptors >= 1)
				return true;
		}
	}
	return false;
}

D3D12_SAMPLER_DESC MakeOverrideSamplerDesc(uint8_t modeRaw, bool comparison)
{
	const auto mode = static_cast<Bunny::DX12CustomShaderSamplerMode>(modeRaw);
	D3D12_SAMPLER_DESC desc{};
	desc.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	desc.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	desc.ComparisonFunc = comparison ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS;
	desc.MinLOD = 0.0f;
	desc.MaxLOD = D3D12_FLOAT32_MAX;
	switch (mode) {
	case Bunny::DX12CustomShaderSamplerMode::Point:
		desc.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
		desc.MaxAnisotropy = 1;
		break;
	case Bunny::DX12CustomShaderSamplerMode::Anisotropic:
		desc.Filter = comparison ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
		desc.MaxAnisotropy = 16;
		break;
	case Bunny::DX12CustomShaderSamplerMode::Null:
		desc.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
		desc.MaxAnisotropy = 1;
		desc.AddressU = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
		desc.AddressV = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
		desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
		desc.MaxLOD = 0.0f;
		break;
	case Bunny::DX12CustomShaderSamplerMode::Linear:
		desc.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		desc.MaxAnisotropy = 1;
		break;
	case Bunny::DX12CustomShaderSamplerMode::Default:
	default:
		desc.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		desc.MaxAnisotropy = 16;
		break;
	}
	return desc;
}

void ApplyOverrideToStaticSampler(D3D12_STATIC_SAMPLER_DESC &sampler, uint8_t modeRaw, bool comparison)
{
	const bool isComparison = comparison ||
		(sampler.Filter >= D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT &&
		 sampler.Filter <= D3D12_FILTER_COMPARISON_ANISOTROPIC);
	const D3D12_SAMPLER_DESC desc = MakeOverrideSamplerDesc(modeRaw, isComparison);
	sampler.Filter = desc.Filter;
	sampler.AddressU = desc.AddressU;
	sampler.AddressV = desc.AddressV;
	sampler.AddressW = desc.AddressW;
	sampler.MipLODBias = desc.MipLODBias;
	sampler.MaxAnisotropy = desc.MaxAnisotropy;
	sampler.ComparisonFunc = desc.ComparisonFunc;
	sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	sampler.MinLOD = desc.MinLOD;
	sampler.MaxLOD = desc.MaxLOD;
}

bool AcquireIniParamsTex1DResource(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12SimulateContext &state, const float *paramData, UINT paramSlotCount, ID3D12Resource *&outTexture)
{
	outTexture = nullptr;
	if (!device || !list || !paramData || !paramSlotCount)
		return false;

	const UINT paramBytes = paramSlotCount * 16u;
	const uint64_t contentHash = HashIniParamsBytes(paramData, paramBytes);
	const D3D12_COMMAND_LIST_TYPE listType = list->GetType();
	const bool isComputeList = (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE);
	const D3D12_RESOURCE_STATES requiredReadMask = isComputeList ?
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : kIniParamsReadState;

	const bool deferPreSubmitCopy = !isComputeList;
	if (deferPreSubmitCopy) {
		auto &cache = gDeviceIniParamsTex1DCache[device];
		for (const auto &slot : cache) {
			if (slot.width == paramSlotCount &&
				slot.contentHash == contentHash &&
				slot.targetReadState == requiredReadMask &&
				slot.contentBytes.size() == paramBytes &&
				std::memcmp(slot.contentBytes.data(), paramData, paramBytes) == 0 &&
				slot.texture) {
				DX12RetainRecordedPipelineObject(list, &state, slot.texture.Get());
				outTexture = slot.texture.Get();
				return true;
			}
		}
	}

	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
	desc.Width = paramSlotCount;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.SampleDesc = { 1, 0 };
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;

	// DIRECT lists (both inside and outside RenderPass) always initialize in COMMON
	// and upload via pre-submit queue flush so parallel/reordered/discarded lists
	// hitting the cache never observe an unuploaded COPY_DEST texture.
	// COMPUTE lists record an inline list-owned upload so even unwrapped async
	// compute queues execute with valid data and never leak unsubmitted entries
	// into the shared device cache.
	const D3D12_RESOURCE_STATES initialState = deferPreSubmitCopy ?
		D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST;
	IniParamsTex1DCacheSlot newSlot;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
			initialState, nullptr, IID_PPV_ARGS(&newSlot.texture))) || !newSlot.texture)
		return false;

	UINT64 totalBytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, &newSlot.footprint, nullptr, nullptr, &totalBytes);
	newSlot.width = paramSlotCount;
	newSlot.totalBytes = (std::max)(totalBytes, UINT64(paramBytes));
	newSlot.contentHash = contentHash;
	newSlot.contentBytes.resize(paramBytes);
	std::memcpy(newSlot.contentBytes.data(), paramData, paramBytes);
	newSlot.targetReadState = requiredReadMask;

	std::vector<uint8_t> paddedUpload;
	const void *uploadSrc = paramData;
	const size_t uploadSize = static_cast<size_t>(newSlot.totalBytes);
	if (uploadSize > paramBytes) {
		paddedUpload.assign(uploadSize, 0);
		std::memcpy(paddedUpload.data(), paramData, paramBytes);
		uploadSrc = paddedUpload.data();
	}

	ComPtr<ID3D12Resource> uploadBuf;
	D3D12_GPU_VIRTUAL_ADDRESS uploadGpuVa = 0;
	if (!IniParamsUploadsForDeviceLocked(device).Allocate(device, uploadSrc, static_cast<UINT>(uploadSize), &uploadBuf, &uploadGpuVa,
			D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT))
		return false;

	const UINT64 uploadOffset = uploadGpuVa - uploadBuf->GetGPUVirtualAddress();
	DX12RetainRecordedPipelineObject(list, &state, uploadBuf.Get());
	DX12RetainRecordedPipelineObject(list, &state, newSlot.texture.Get());

	if (deferPreSubmitCopy) {
		PendingIniParamsTex1DCopy pending{};
		pending.device = device;
		pending.dstTexture = newSlot.texture;
		pending.footprint = newSlot.footprint;
		pending.uploadBuf = uploadBuf;
		pending.uploadOffset = uploadOffset;
		pending.targetReadState = newSlot.targetReadState;
		gPendingIniParamsTex1DCopies.push_back(std::move(pending));
		gHasPendingIniParamsTex1DUploads.store(true, std::memory_order_release);

		outTexture = newSlot.texture.Get();
		auto &cache = gDeviceIniParamsTex1DCache[device];
		if (cache.size() >= kMaxCachedIniParamsTex1DSlotsPerDevice)
			cache.pop_front();
		cache.push_back(std::move(newSlot));
	} else {
		D3D12_TEXTURE_COPY_LOCATION srcLoc{};
		srcLoc.pResource = uploadBuf.Get();
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		srcLoc.PlacedFootprint = newSlot.footprint;
		srcLoc.PlacedFootprint.Offset = uploadOffset;

		D3D12_TEXTURE_COPY_LOCATION dstLoc{};
		dstLoc.pResource = newSlot.texture.Get();
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLoc.SubresourceIndex = 0;
		list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

		D3D12_RESOURCE_BARRIER toRead{};
		toRead.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toRead.Transition = { newSlot.texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, newSlot.targetReadState };
		list->ResourceBarrier(1, &toRead);
		outTexture = newSlot.texture.Get();
	}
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
	UINT copyCount = 0;
	bool hasSource = false;
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlot source;
	std::vector<UINT> patchOffsets;
};

struct CopiedSamplerTableEntry {
	UINT rootParameterIndex = 0;
	UINT offsetInStaging = 0;
	UINT descriptorCount = 0;
	UINT copyCount = 0;
	SIZE_T srcCpuStart = 0;
	UINT srcStride = 0;
	bool hasSource = false;
	std::vector<UINT> s0Offsets;
};

void WriteSamplerDesc2(ID3D12Device *device, D3D12_CPU_DESCRIPTOR_HANDLE dst, const D3D12_SAMPLER_DESC2 &desc)
{
	if (desc.Flags == D3D12_SAMPLER_FLAG_NONE) {
		D3D12_SAMPLER_DESC legacy{};
		static_assert(sizeof(legacy) == offsetof(D3D12_SAMPLER_DESC2, Flags));
		std::memcpy(&legacy, &desc, sizeof(legacy));
		device->CreateSampler(&legacy, dst);
		return;
	}
	ComPtr<ID3D12Device11> dev11;
	if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dev11))) && dev11) {
		dev11->CreateSampler2(&desc, dst);
		return;
	}
	D3D12_SAMPLER_DESC fallback{};
	std::memcpy(&fallback, &desc, sizeof(fallback));
	device->CreateSampler(&fallback, dst);
}

bool FindDxbcChunkBytes(const uint8_t *bytes, size_t size, uint32_t fourCC,
	const uint8_t **outPayload, size_t *outSize)
{
	if (!bytes || size < 32 || std::memcmp(bytes, "DXBC", 4) != 0)
		return false;
	uint32_t chunkCount = 0;
	std::memcpy(&chunkCount, bytes + 28, sizeof(chunkCount));
	if (chunkCount > 256 || 32 + static_cast<size_t>(chunkCount) * 4 > size)
		return false;
	for (uint32_t i = 0; i < chunkCount; ++i) {
		uint32_t offset = 0;
		std::memcpy(&offset, bytes + 32 + static_cast<size_t>(i) * 4, sizeof(offset));
		if (offset > size - 8)
			continue;
		uint32_t tag = 0, chunkSize = 0;
		std::memcpy(&tag, bytes + offset, sizeof(tag));
		std::memcpy(&chunkSize, bytes + offset + 4, sizeof(chunkSize));
		if (tag == fourCC && static_cast<size_t>(offset) + 8 + chunkSize <= size) {
			if (outPayload) *outPayload = bytes + offset + 8;
			if (outSize) *outSize = chunkSize;
			return true;
		}
	}
	return false;
}

bool FindDxbcProgramPayload(const void *bytes, SIZE_T size,
	const uint8_t **outPayload, size_t *outSize)
{
	constexpr uint32_t kShex = 'S' | ('H' << 8) | ('E' << 16) | ('X' << 24);
	constexpr uint32_t kShdr = 'S' | ('H' << 8) | ('D' << 16) | ('R' << 24);
	const auto *data = static_cast<const uint8_t *>(bytes);
	return FindDxbcChunkBytes(data, size, kShex, outPayload, outSize) ||
		FindDxbcChunkBytes(data, size, kShdr, outPayload, outSize);
}

bool DetectDxbcTokenSampler0(const void *bytes, SIZE_T size,
	bool *outDeclared, bool *outComparison)
{
	const uint8_t *payload = nullptr;
	size_t payloadSize = 0;
	if (!FindDxbcProgramPayload(bytes, size, &payload, &payloadSize) ||
		payloadSize < 8 || (payloadSize % 4) != 0)
		return false;
	uint32_t version = 0, wordCount = 0;
	std::memcpy(&version, payload, 4);
	std::memcpy(&wordCount, payload + 4, 4);
	const uint32_t major = (version >> 4) & 0xFu;
	const uint32_t minor = version & 0xFu;
	if (!((major == 4 && minor <= 1) || (major == 5 && minor <= 1)))
		return false;
	const bool isSm51 = (major == 5 && minor == 1);
	if (wordCount < 2 || wordCount > payloadSize / 4)
		return false;
	auto readWord = [&](size_t idx, uint32_t &val) -> bool {
		if (idx >= wordCount) return false;
		std::memcpy(&val, payload + idx * 4, 4);
		return true;
	};
	bool found = false;
	size_t cursor = 2;
	while (cursor < wordCount) {
		uint32_t token = 0;
		if (!readWord(cursor, token)) break;
		const uint32_t opcode = token & 0x7FFu;
		uint32_t length = (token >> 24) & 0x7Fu;
		if (opcode == 53u) { // D3D10_SB_OPCODE_CUSTOMDATA
			if (!readWord(cursor + 1, length) || length < 2 || length > wordCount - cursor)
				break;
			cursor += length;
			continue;
		}
		if (!length || length > wordCount - cursor) break;
		if (opcode == 90u) { // D3D10_SB_OPCODE_DCL_SAMPLER
			size_t opPos = cursor + 1;
			const size_t instEnd = cursor + length;
			uint32_t ext = token;
			while (ext & 0x80000000u) {
				if (opPos >= instEnd || !readWord(opPos++, ext)) break;
			}
			uint32_t operand = 0;
			if (opPos < instEnd && readWord(opPos++, operand)) {
				ext = operand;
				while (ext & 0x80000000u) {
					if (opPos >= instEnd || !readWord(opPos++, ext)) break;
				}
				const uint32_t opType = (operand >> 12) & 0xFFu;
				const uint32_t dims = (operand >> 20) & 0x3u;
				const uint32_t samplerMode = (token >> 11) & 0xFu;
				uint32_t lower = 0, upper = 0, space = 0;
				bool valid = false;
				if (isSm51 && opType == 6u && dims == 3u) {
					uint32_t rangeId = 0;
					valid = readWord(opPos++, rangeId) && readWord(opPos++, lower) &&
						readWord(opPos++, upper) && readWord(opPos++, space);
				} else if (!isSm51 && opType == 6u && dims == 1u) {
					valid = readWord(opPos++, lower);
					upper = lower;
				}
				if (valid && space == 0 && lower == 0) {
					if (outDeclared) *outDeclared = true;
					if (outComparison && samplerMode == 1u) *outComparison = true;
					found = true;
				}
			}
		}
		cursor += length;
	}
	return found;
}

bool DetectDxbcTokenIniParams(const void *bytes, SIZE_T size, int configuredRegister,
	UINT *outRegister, bool *outIsBuffer)
{
	if (configuredRegister < 0)
		return false;
	const uint8_t *payload = nullptr;
	size_t payloadSize = 0;
	if (!FindDxbcProgramPayload(bytes, size, &payload, &payloadSize) ||
		payloadSize < 8 || (payloadSize % 4) != 0)
		return false;
	uint32_t version = 0, wordCount = 0;
	std::memcpy(&version, payload, 4);
	std::memcpy(&wordCount, payload + 4, 4);
	const uint32_t major = (version >> 4) & 0xFu;
	const uint32_t minor = version & 0xFu;
	if (!((major == 4 && minor <= 1) || (major == 5 && minor <= 1)))
		return false;
	const bool isSm51 = (major == 5 && minor == 1);
	if (wordCount < 2 || wordCount > payloadSize / 4)
		return false;
	auto readWord = [&](size_t idx, uint32_t &val) -> bool {
		if (idx >= wordCount) return false;
		std::memcpy(&val, payload + idx * 4, 4);
		return true;
	};
	const UINT targetReg = static_cast<UINT>(configuredRegister);
	size_t cursor = 2;
	while (cursor < wordCount) {
		uint32_t token = 0;
		if (!readWord(cursor, token)) break;
		const uint32_t opcode = token & 0x7FFu;
		uint32_t length = (token >> 24) & 0x7Fu;
		if (opcode == 53u) { // D3D10_SB_OPCODE_CUSTOMDATA
			if (!readWord(cursor + 1, length) || length < 2 || length > wordCount - cursor)
				break;
			cursor += length;
			continue;
		}
		if (!length || length > wordCount - cursor) break;
		if (opcode == 88u) { // D3D10_SB_OPCODE_DCL_RESOURCE
			const uint32_t resDim = (token >> 11) & 0x1Fu;
			const bool isBuf = (resDim == 1u);   // D3D10_SB_RESOURCE_DIMENSION_BUFFER
			const bool isTex1D = (resDim == 2u); // D3D10_SB_RESOURCE_DIMENSION_TEXTURE1D
			if (isTex1D || isBuf) {
				size_t opPos = cursor + 1;
				const size_t instEnd = cursor + length;
				uint32_t ext = token;
				while (ext & 0x80000000u) {
					if (opPos >= instEnd || !readWord(opPos++, ext)) break;
				}
				uint32_t operand = 0;
				if (opPos < instEnd && readWord(opPos++, operand)) {
					ext = operand;
					while (ext & 0x80000000u) {
						if (opPos >= instEnd || !readWord(opPos++, ext)) break;
					}
					const uint32_t opType = (operand >> 12) & 0xFFu;
					const uint32_t dims = (operand >> 20) & 0x3u;
					uint32_t lower = 0, upper = 0, retToken = 0, space = 0;
					bool valid = false;
					if (isSm51 && opType == 7u && dims == 3u) {
						uint32_t rangeId = 0;
						valid = readWord(opPos++, rangeId) && readWord(opPos++, lower) &&
							readWord(opPos++, upper) && readWord(opPos++, retToken) && readWord(opPos++, space);
					} else if (!isSm51 && opType == 7u && dims == 1u) {
						valid = readWord(opPos++, lower) && readWord(opPos++, retToken);
						upper = lower;
					}
					const bool isFloat = (retToken & 0xFu) == 5u; // D3D10_SB_RETURN_TYPE_FLOAT
					if (valid && isFloat && space == 0 && targetReg >= lower && targetReg <= upper) {
						if (outRegister) *outRegister = targetReg;
						if (outIsBuffer) *outIsBuffer = isBuf;
						return true;
					}
				}
			}
		}
		cursor += length;
	}
	return false;
}

} // namespace

void DX12ShaderDetectSampler0(const void *bytes, SIZE_T size,
	bool *outDeclared, bool *outComparison)
{
	if (!bytes || !size)
		return;
	ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes, size, &reflection)) ||
		FAILED(reflection->GetDesc(&desc)) || desc.BoundResources == 0) {
		DetectDxbcTokenSampler0(bytes, size, outDeclared, outComparison);
		return;
	}
	for (UINT i = 0; i < desc.BoundResources; ++i) {
		D3D12_SHADER_INPUT_BIND_DESC bind{};
		if (FAILED(reflection->GetResourceBindingDesc(i, &bind)) || bind.Space != 0)
			continue;
		if (bind.Type != D3D_SIT_SAMPLER)
			continue;
		if (bind.BindPoint == 0) {
			if (outDeclared)
				*outDeclared = true;
			if (outComparison && (bind.uFlags & D3D_SIF_COMPARISON_SAMPLER))
				*outComparison = true;
		}
	}
}

bool DX12ShaderDetectIniParams(const void *bytes, SIZE_T size, int configuredRegister,
	UINT *outRegister, bool *outIsBuffer, bool *outIsRootCbv)
{
	if (outIsRootCbv)
		*outIsRootCbv = false;
	if (!bytes || !size || configuredRegister < 0)
		return false;
	ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes, size, &reflection)) ||
		FAILED(reflection->GetDesc(&desc)) || desc.BoundResources == 0) {
		return DetectDxbcTokenIniParams(bytes, size, configuredRegister, outRegister, outIsBuffer);
	}
	for (UINT i = 0; i < desc.BoundResources; ++i) {
		D3D12_SHADER_INPUT_BIND_DESC bind{};
		if (FAILED(reflection->GetResourceBindingDesc(i, &bind)))
			continue;
		if (bind.Type == D3D_SIT_CBUFFER && bind.Space == 120u &&
			bind.BindPoint == 0u && bind.BindCount == 1u) {
			if (outRegister)
				*outRegister = 0u;
			if (outIsBuffer)
				*outIsBuffer = false;
			if (outIsRootCbv)
				*outIsRootCbv = true;
			return true;
		}
		if (bind.Space != 0)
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
	return DetectDxbcTokenIniParams(bytes, size, configuredRegister, outRegister, outIsBuffer);
}

UINT DX12ShaderDetectAuxSrvs(const void *bytes, SIZE_T size)
{
	if (!bytes || !size)
		return 0u;
	ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes, size, &reflection)) ||
		FAILED(reflection->GetDesc(&desc)) || desc.BoundResources == 0) {
		return 0u;
	}
	UINT maxEnd = 0u;
	for (UINT i = 0; i < desc.BoundResources; ++i) {
		D3D12_SHADER_INPUT_BIND_DESC bind{};
		if (FAILED(reflection->GetResourceBindingDesc(i, &bind)))
			continue;
		if (bind.Space == kPbAuxSrvSpace && bind.Type == D3D_SIT_TEXTURE && bind.BindPoint < kPbMaxAuxSrvCount) {
			const UINT cnt = bind.BindCount > 0 ? bind.BindCount : 1u;
			const UINT end = (std::min)(kPbMaxAuxSrvCount, bind.BindPoint + cnt);
			if (end > maxEnd)
				maxEnd = end;
		}
	}
	return maxEnd;
}

bool DX12AugmentRootSignature(ID3D12Device *device, UINT nodeMask, ID3D12RootSignature *originalRoot,
	bool needStreamOutput, int iniParamsSlot, bool needIniParams, bool iniParamsIsBuffer,
	bool isCompute, DX12AugmentedRootResult &out,
	bool hasSamplerOverride, uint8_t samplerOverrideMode,
	bool sampler0IsComparison, bool shaderDeclaresS0,
	bool iniParamsIsRootCbv, UINT auxSrvCount)
{
	out = {};
	const UINT clampedAuxCount = (std::min)(auxSrvCount, static_cast<UINT>(kPbMaxAuxSrvCount));
	if (!device || !originalRoot || (!needStreamOutput && !needIniParams && !hasSamplerOverride && clampedAuxCount == 0u))
		return false;
	auto *unwrappedRoot = DX12WrapperRuntimeUtils::UnwrapRootSignature(originalRoot);
	auto *nativeDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	const bool applySampler = hasSamplerOverride && !isCompute;

	std::vector<unsigned char> blob;
	if (!ReadOriginalRootBlob(unwrappedRoot, blob))
		return false;

	const AugmentedRootCacheKey key{ nativeDevice, nodeMask, blob, needStreamOutput, needIniParams ? iniParamsSlot : -1,
		needIniParams, needIniParams && iniParamsIsBuffer, needIniParams && iniParamsIsRootCbv, isCompute,
		applySampler, applySampler ? samplerOverrideMode : uint8_t{0},
		applySampler && sampler0IsComparison, applySampler && shaderDeclaresS0, clampedAuxCount };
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

	ComPtr<ID3D12VersionedRootSignatureDeserializer> unpacked;
	if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob.data(), blob.size(), IID_PPV_ARGS(&unpacked))))
		return false;
	const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *loaded = nullptr;
	if (FAILED(unpacked->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &loaded)) || !loaded)
		return false;
	const auto &source = loaded->Desc_1_1;
	const bool addSoFlag = needStreamOutput && !(source.Flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT);
	const bool coversIniParams = needIniParams && !iniParamsIsRootCbv && iniParamsSlot >= 0 &&
		RootCoversSrvSlot(source, static_cast<UINT>(iniParamsSlot), isCompute);
	const bool addIniParamsParam = needIniParams && (iniParamsIsRootCbv || (iniParamsSlot >= 0 && !coversIniParams));
	const bool injectIniParamsInTable = needIniParams && !iniParamsIsRootCbv && iniParamsSlot >= 0 && coversIniParams;

	bool editStaticSamplers = false;
	bool samplerTableOverride = false;
	std::vector<D3D12_STATIC_SAMPLER_DESC> staticSamplers(
		source.pStaticSamplers, source.pStaticSamplers + source.NumStaticSamplers);
	if (applySampler) {
		if (RootHasStaticSampler0(source)) {
			for (auto &s : staticSamplers) {
				if (s.ShaderRegister == 0 && s.RegisterSpace == 0 &&
					(s.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL ||
					 s.ShaderVisibility == D3D12_SHADER_VISIBILITY_PIXEL)) {
					ApplyOverrideToStaticSampler(s, samplerOverrideMode, sampler0IsComparison);
					editStaticSamplers = true;
				}
			}
		} else if (RootHasSamplerTable0(source)) {
			samplerTableOverride = true;
		} else if (static_cast<Bunny::DX12CustomShaderSamplerMode>(samplerOverrideMode) !=
				Bunny::DX12CustomShaderSamplerMode::Null || shaderDeclaresS0) {
			D3D12_STATIC_SAMPLER_DESC addedSampler{};
			addedSampler.ShaderRegister = 0;
			addedSampler.RegisterSpace = 0;
			addedSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			ApplyOverrideToStaticSampler(addedSampler, samplerOverrideMode, sampler0IsComparison);
			staticSamplers.push_back(addedSampler);
			editStaticSamplers = true;
		}
	}

	const bool addAuxSrvParam = clampedAuxCount > 0u;
	const bool needsNewRootSignature = addSoFlag || addIniParamsParam || editStaticSamplers || addAuxSrvParam;
	if (!needsNewRootSignature && !injectIniParamsInTable && !samplerTableOverride)
		return false;

	ComPtr<ID3D12RootSignature> created;
	UINT iniParamsParamIndex = UINT_MAX;
	UINT auxSrvParamIndex = UINT_MAX;
	if (needsNewRootSignature) {
		std::vector<D3D12_ROOT_PARAMETER1> parameters(source.pParameters, source.pParameters + source.NumParameters);
		D3D12_DESCRIPTOR_RANGE1 iniParamsRange{};
		D3D12_DESCRIPTOR_RANGE1 auxSrvRange{};
		if (addIniParamsParam) {
			iniParamsParamIndex = static_cast<UINT>(parameters.size());
			if (iniParamsIsRootCbv) {
				D3D12_ROOT_PARAMETER1 added{};
				added.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
				added.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
				added.Descriptor.ShaderRegister = 0;
				added.Descriptor.RegisterSpace = 120;
				added.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
				parameters.push_back(added);
			} else {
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
		}
		if (addAuxSrvParam) {
			auxSrvParamIndex = static_cast<UINT>(parameters.size());
			auxSrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			auxSrvRange.NumDescriptors = clampedAuxCount;
			auxSrvRange.BaseShaderRegister = 0;
			auxSrvRange.RegisterSpace = 120;
			auxSrvRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
			auxSrvRange.OffsetInDescriptorsFromTableStart = 0;

			D3D12_ROOT_PARAMETER1 added{};
			added.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			added.ShaderVisibility = isCompute ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_PIXEL;
			added.DescriptorTable = { 1, &auxSrvRange };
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
		desc.Desc_1_1.NumStaticSamplers = static_cast<UINT>(staticSamplers.size());
		desc.Desc_1_1.pStaticSamplers = staticSamplers.empty() ? nullptr : staticSamplers.data();
		desc.Desc_1_1.Flags = source.Flags | (addSoFlag ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT : D3D12_ROOT_SIGNATURE_FLAG_NONE);

		ComPtr<ID3DBlob> encoded;
		if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &encoded, nullptr)) || !encoded)
			return false;
		if (FAILED(nativeDevice->CreateRootSignature(nodeMask, encoded->GetBufferPointer(),
				encoded->GetBufferSize(), IID_PPV_ARGS(&created))) || !created)
			return false;
	} else {
		// In-table IniParams or dynamic sampler table patching reuses the original root signature.
		created = unwrappedRoot;
	}

	DX12AugmentedRootResult result;
	result.rootSignature = std::move(created);
	result.iniParamsRootParam = iniParamsParamIndex;
	result.iniParamsTableSlot = injectIniParamsInTable ? iniParamsSlot : -1;
	result.auxSrvRootParam = auxSrvParamIndex;
	result.auxSrvCount = auxSrvParamIndex != UINT_MAX ? clampedAuxCount : 0u;
	result.originalParamCount = source.NumParameters;
	result.iniParamsIsBuffer = iniParamsIsBuffer && !iniParamsIsRootCbv;
	result.iniParamsIsRootCbv = iniParamsIsRootCbv && (iniParamsParamIndex != UINT_MAX);
	result.iniParamsRegister = iniParamsIsRootCbv ?
		(iniParamsParamIndex != UINT_MAX ? 0 : -1) :
		((addIniParamsParam || injectIniParamsInTable) ? iniParamsSlot : -1);
	result.hasSamplerTableOverride = samplerTableOverride;
	result.samplerOverrideMode = samplerTableOverride ? samplerOverrideMode : 0;
	result.sampler0IsComparison = samplerTableOverride && sampler0IsComparison;

	if (needsNewRootSignature) {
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
	gDeviceIniParamsTex1DCache.clear();
	gDeviceIniParamsUploads.clear();
	gDeviceZeroBlack1x1SrvCache.clear();
	gPendingIniParamsTex1DCopies.clear();
	gPreUploadQueues.clear();
	gHasPendingIniParamsTex1DUploads.store(false, std::memory_order_release);
}

void DX12ClearDerivedRootSignaturesForDevice(ID3D12Device *device)
{
	if (!device)
		return;
	auto *nativeDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	std::lock_guard lock(gDerivedRootMutex);
	for (auto it = gAugmentedRootCache.begin(); it != gAugmentedRootCache.end(); ) {
		if (it->first.device == nativeDevice || it->first.device == device)
			it = gAugmentedRootCache.erase(it);
		else
			++it;
	}
	gDeviceIniParamsTex1DCache.erase(nativeDevice);
	gDeviceIniParamsTex1DCache.erase(device);
	gDeviceIniParamsUploads.erase(nativeDevice);
	gDeviceIniParamsUploads.erase(device);
	gDeviceZeroBlack1x1SrvCache.erase(device);
	gDeviceZeroBlack1x1SrvCache.erase(nativeDevice);
	gPendingIniParamsTex1DCopies.erase(
		std::remove_if(gPendingIniParamsTex1DCopies.begin(), gPendingIniParamsTex1DCopies.end(),
			[nativeDevice, device](const PendingIniParamsTex1DCopy &item) {
				return item.device == nativeDevice || item.device == device;
			}),
		gPendingIniParamsTex1DCopies.end());
	gHasPendingIniParamsTex1DUploads.store(!gPendingIniParamsTex1DCopies.empty(), std::memory_order_release);
	for (auto it = gPreUploadQueues.begin(); it != gPreUploadQueues.end(); ) {
		if (it->second.device == nativeDevice || it->second.device == device)
			it = gPreUploadQueues.erase(it);
		else
			++it;
	}
}

std::shared_ptr<const DX12TextureView> DX12GetOrCreateZeroBlack1x1TextureView(ID3D12Device *device)
{
	if (!device)
		return {};
	auto *nativeDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	if (!nativeDevice)
		nativeDevice = device;
	std::lock_guard lock(gDerivedRootMutex);
	if (const auto it = gDeviceZeroBlack1x1SrvCache.find(nativeDevice);
		it != gDeviceZeroBlack1x1SrvCache.end() && it->second && it->second->resource && it->second->cpu.ptr) {
		return it->second;
	}
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = 1;
	ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(nativeDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) || !heap)
		return {};
	D3D12_HEAP_PROPERTIES heapProps{};
	heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC texDesc{};
	texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texDesc.Width = 1;
	texDesc.Height = 1;
	texDesc.DepthOrArraySize = 1;
	texDesc.MipLevels = 1;
	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12Resource> texture;
	// D3D12 zero-initializes committed DEFAULT resources created without CREATE_NOT_ZEROED -> (0,0,0,0).
	if (FAILED(nativeDevice->CreateCommittedResource(
			&heapProps, D3D12_HEAP_FLAG_NONE, &texDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
			nullptr, IID_PPV_ARGS(&texture))) || !texture) {
		return {};
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	nativeDevice->CreateShaderResourceView(texture.Get(), &srvDesc, heap->GetCPUDescriptorHandleForHeapStart());
	auto view = std::make_shared<DX12TextureView>(nativeDevice, texture.Get(), srvDesc, heap.Get(), 0);
	gDeviceZeroBlack1x1SrvCache[nativeDevice] = view;
	return view;
}

bool DX12HasPendingIniParamsUploads() noexcept
{
	return gHasPendingIniParamsTex1DUploads.load(std::memory_order_acquire);
}

void DX12SetForceFailAugmentedRootBindForTest(bool forceFail) noexcept
{
	gForceFailAugmentedRootBindForTest.store(forceFail, std::memory_order_release);
}

void DX12FlushPendingIniParamsUploads(ID3D12CommandQueue *queue,
	void (STDMETHODCALLTYPE *execute)(ID3D12CommandQueue *, UINT, ID3D12CommandList *const *))
{
	if (!gHasPendingIniParamsTex1DUploads.load(std::memory_order_acquire) || !queue || !execute)
		return;

	const D3D12_COMMAND_QUEUE_DESC qDesc = queue->GetDesc();
	if (qDesc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
		qDesc.Type != D3D12_COMMAND_LIST_TYPE_COMPUTE)
		return;

	ComPtr<ID3D12Device> queueDevice;
	if (FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDevice))) || !queueDevice)
		return;

	ComPtr<ID3D12GraphicsCommandList> submitList;
	ComPtr<ID3D12Fence> signalFence;
	UINT64 signalValue = 0;
	uint64_t attachSentinelGen = 0;

	{
		std::lock_guard lock(gDerivedRootMutex);
		if (gPendingIniParamsTex1DCopies.empty()) {
			gHasPendingIniParamsTex1DUploads.store(false, std::memory_order_release);
			return;
		}

		std::vector<size_t> readyIndices;
		for (size_t i = 0; i < gPendingIniParamsTex1DCopies.size(); ++i) {
			const auto &item = gPendingIniParamsTex1DCopies[i];
			const bool stateCompatible = (qDesc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) ||
				((item.targetReadState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0);
			if (item.device == queueDevice.Get() && stateCompatible)
				readyIndices.push_back(i);
		}
		if (readyIndices.empty())
			return;

		auto &ctx = gPreUploadQueues[queue];
		if (!ctx.fence || ctx.device != queueDevice.Get() || ctx.listType != qDesc.Type) {
			ctx = {};
			ctx.device = queueDevice.Get();
			ctx.listType = qDesc.Type;
			ctx.generation = ++gNextPreUploadQueueGen;
			if (FAILED(queueDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ctx.fence))) || !ctx.fence)
				return;
		}
		if (!ctx.sentinelAttached) {
			ctx.sentinelAttached = true;
			attachSentinelGen = ctx.generation;
		}

		const UINT64 completed = ctx.fence->GetCompletedValue();
		PreUploadCommandSlot *chosen = nullptr;
		for (auto &slot : ctx.slots) {
			if (slot.fenceValue <= completed && slot.allocator && slot.list) {
				slot.retainedResources.clear();
				if (SUCCEEDED(slot.allocator->Reset()) && SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr))) {
					chosen = &slot;
					break;
				}
			}
		}
		if (!chosen) {
			PreUploadCommandSlot created;
			if (FAILED(queueDevice->CreateCommandAllocator(qDesc.Type, IID_PPV_ARGS(&created.allocator))) ||
				FAILED(queueDevice->CreateCommandList(0, qDesc.Type, created.allocator.Get(), nullptr,
					IID_PPV_ARGS(&created.list))))
				return;
			ctx.slots.push_back(std::move(created));
			chosen = &ctx.slots.back();
		}

		std::vector<D3D12_RESOURCE_BARRIER> barriers;
		barriers.reserve(readyIndices.size());
		for (size_t idx : readyIndices) {
			const auto &c = gPendingIniParamsTex1DCopies[idx];
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { c.dstTexture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
			barriers.push_back(b);
		}
		chosen->list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

		for (size_t idx : readyIndices) {
			const auto &c = gPendingIniParamsTex1DCopies[idx];
			D3D12_TEXTURE_COPY_LOCATION srcLoc{};
			srcLoc.pResource = c.uploadBuf.Get();
			srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			srcLoc.PlacedFootprint = c.footprint;
			srcLoc.PlacedFootprint.Offset = c.uploadOffset;

			D3D12_TEXTURE_COPY_LOCATION dstLoc{};
			dstLoc.pResource = c.dstTexture.Get();
			dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dstLoc.SubresourceIndex = 0;
			chosen->list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		}

		barriers.clear();
		for (size_t idx : readyIndices) {
			const auto &c = gPendingIniParamsTex1DCopies[idx];
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { c.dstTexture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, c.targetReadState };
			barriers.push_back(b);
		}
		chosen->list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

		if (FAILED(chosen->list->Close()))
			return;

		// Commit removal only after the pre-upload list closed cleanly, and pin
		// the upload/target resources on this command slot until the fence retires.
		chosen->retainedResources.clear();
		chosen->retainedResources.reserve(readyIndices.size() * 2);
		std::vector<PendingIniParamsTex1DCopy> remaining;
		remaining.reserve(gPendingIniParamsTex1DCopies.size() - readyIndices.size());
		size_t readyCursor = 0;
		for (size_t i = 0; i < gPendingIniParamsTex1DCopies.size(); ++i) {
			if (readyCursor < readyIndices.size() && readyIndices[readyCursor] == i) {
				++readyCursor;
				auto &c = gPendingIniParamsTex1DCopies[i];
				if (c.dstTexture)
					chosen->retainedResources.push_back(std::move(c.dstTexture));
				if (c.uploadBuf)
					chosen->retainedResources.push_back(std::move(c.uploadBuf));
			} else {
				remaining.push_back(std::move(gPendingIniParamsTex1DCopies[i]));
			}
		}
		gPendingIniParamsTex1DCopies = std::move(remaining);
		gHasPendingIniParamsTex1DUploads.store(!gPendingIniParamsTex1DCopies.empty(), std::memory_order_release);

		signalValue = ctx.nextFenceValue++;
		chosen->fenceValue = signalValue;
		submitList = chosen->list;
		signalFence = ctx.fence;
	}

	if (attachSentinelGen != 0) {
		ComPtr<PreUploadQueueSentinel> sentinel;
		sentinel.Attach(new PreUploadQueueSentinel(queue, attachSentinelGen));
		queue->SetPrivateDataInterface(kPreUploadQueueSentinelGuid, sentinel.Get());
	}

	ID3D12CommandList *rawList = DX12WrapperRuntimeUtils::UnwrapCommandList(submitList.Get());
	execute(queue, 1, &rawList);
	queue->Signal(signalFence.Get(), signalValue);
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
	bool isCompute, const float *iniParams,
	int iniParamsTableSlot, bool hasSamplerTableOverride,
	uint8_t samplerOverrideMode, bool sampler0IsComparison,
	const std::vector<DX12AugmentedTableSrvPatch> *srvPatches,
	bool iniParamsIsRootCbv,
	UINT auxSrvRootParam,
	const std::vector<std::shared_ptr<const DX12TextureView>> *auxSrvViews,
	bool deferAuxSrvToLegacy)
{
	if (!list || !augmentedRoot || gForceFailAugmentedRootBindForTest.load(std::memory_order_acquire))
		return false;
	ID3D12RootSignature *orig = isCompute ? state.computeRootSignature : state.graphicsRootSignature;
	if (!orig && state.GamePipeline())
		orig = DX12GetStoredPsoRootSignature(state.GamePipeline(), isCompute);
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
	D3D12_GPU_DESCRIPTOR_HANDLE auxSrvGpu{};
	D3D12_GPU_VIRTUAL_ADDRESS iniParamsCbvGpuVa = 0;
	ID3D12DescriptorHeap *modHeap = nullptr;
	ID3D12DescriptorHeap *modSamplerHeap = nullptr;

	const auto &boundTables = isCompute ? state.computeRootTables : state.graphicsRootTables;
	const bool needRootCbvIniParams = iniParamsIsRootCbv && (iniParamsRootParam != UINT_MAX);
	const bool needTableIniParams = (!iniParamsIsRootCbv && iniParamsRootParam != UINT_MAX) || (iniParamsTableSlot >= 0);
	const bool hasTableSrvPatches = srvPatches && !srvPatches->empty();
	const bool wantsAuxSrvBind = !deferAuxSrvToLegacy && (auxSrvRootParam != UINT_MAX) &&
		auxSrvViews && !auxSrvViews->empty();
	bool auxSrvBoundInReservedHeap = false;
	if (wantsAuxSrvBind && !needTableIniParams && !hasTableSrvPatches && state.cbvSrvUavHeap) {
		if (DX12AcquireReservedSrvBlock(device.Get(), list, &state, state.cbvSrvUavHeap,
				*auxSrvViews, auxSrvGpu)) {
			auxSrvBoundInReservedHeap = true;
		}
	}
	const bool needAuxSrvInModHeap = wantsAuxSrvBind && !auxSrvBoundInReservedHeap;

	std::vector<float> fallbackParams;
	const float *paramData = nullptr;
	UINT paramSlotCount = Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
	if (needRootCbvIniParams || needTableIniParams) {
		paramData = iniParams;
		if (!paramData) {
			fallbackParams = SnapshotDx12ElementIniParams();
			paramData = fallbackParams.data();
			paramSlotCount = static_cast<UINT>(fallbackParams.size() / 4u);
		}
	}
	const UINT paramBytes = paramSlotCount * 16u;

	if (needRootCbvIniParams) {
		static constexpr UINT kMinIniParamsCbvBytes = 512u * 16u;
		const UINT rawCbvBytes = (std::max)(paramBytes, kMinIniParamsCbvBytes);
		const UINT cbvAllocBytes = (rawCbvBytes + 255u) & ~255u;
		std::array<uint8_t, kMinIniParamsCbvBytes> stackCbvBuf{};
		std::vector<uint8_t> largeCbvBuf;
		const void *cbvSrc = nullptr;
		if (cbvAllocBytes <= stackCbvBuf.size()) {
			if (paramBytes > 0 && paramData)
				std::memcpy(stackCbvBuf.data(), paramData, paramBytes);
			cbvSrc = stackCbvBuf.data();
		} else {
			largeCbvBuf.assign(cbvAllocBytes, 0);
			if (paramBytes > 0 && paramData)
				std::memcpy(largeCbvBuf.data(), paramData, paramBytes);
			cbvSrc = largeCbvBuf.data();
		}
		ComPtr<ID3D12Resource> uploadBuf;
		{
			std::lock_guard lock(gDerivedRootMutex);
			if (!IniParamsUploadsForDeviceLocked(device.Get()).Allocate(device.Get(), cbvSrc, cbvAllocBytes,
					&uploadBuf, &iniParamsCbvGpuVa, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT))
				return false;
		}
		DX12RetainRecordedPipelineObject(list, &state, uploadBuf.Get());
	}

	if (needTableIniParams || hasTableSrvPatches || needAuxSrvInModHeap) {
		const bool needIniParamsBind = needTableIniParams;

		std::vector<CopiedTableEntry> copiedTables;
		UINT totalStaging = (!iniParamsIsRootCbv && iniParamsRootParam != UINT_MAX) ? 1u : 0u;
		const UINT auxModHeapOffset = totalStaging;
		if (needAuxSrvInModHeap)
			totalStaging += static_cast<UINT>(auxSrvViews->size());
		const UINT64 heapGpu = state.cbvSrvUavHeap ? state.cbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
		const SIZE_T heapCpu = state.cbvSrvUavHeap ? state.cbvSrvUavHeap->GetCPUDescriptorHandleForHeapStart().ptr : 0;
		const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const UINT capacity = state.cbvSrvUavHeap ? state.cbvSrvUavHeap->GetDesc().NumDescriptors : 0;

		for (const auto &param : origSummary.parameters) {
			if (param.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || param.ranges.empty())
				continue;
			if (param.ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
				continue;
			if (param.rootParameterIndex >= MaxRootParameters)
				continue;

			std::vector<UINT> patchOffsets;
			UINT maxRequiredForPatch = 0;
			if (iniParamsTableSlot >= 0 && (!isCompute || param.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL)) {
				const UINT targetSlot = static_cast<UINT>(iniParamsTableSlot);
				for (const auto &range : param.ranges) {
					if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.registerSpace != 0)
						continue;
					if (targetSlot >= range.baseShaderRegister &&
						(range.numDescriptors == UINT_MAX || targetSlot - range.baseShaderRegister < range.numDescriptors)) {
						const UINT64 offset = UINT64(range.effectiveOffset) + (targetSlot - range.baseShaderRegister);
						if (offset < 4096) {
							patchOffsets.push_back(static_cast<UINT>(offset));
							maxRequiredForPatch = (std::max)(maxRequiredForPatch, static_cast<UINT>(offset) + 1u);
						}
					}
				}
			}

			if (srvPatches) {
				for (const auto &p : *srvPatches) {
					const D3D12_CPU_DESCRIPTOR_HANDLE cpu = p.cpuHandle.ptr ?
						p.cpuHandle : (p.textureView ? p.textureView->cpu : D3D12_CPU_DESCRIPTOR_HANDLE{});
					if (p.rootParameterIndex == param.rootParameterIndex && cpu.ptr &&
						p.descriptorOffset < 4096) {
						maxRequiredForPatch = (std::max)(maxRequiredForPatch, p.descriptorOffset + 1u);
					}
				}
			}

			const bool isBound = boundTables[param.rootParameterIndex].valid && state.cbvSrvUavHeap != nullptr;
			if (!isBound) {
				if (maxRequiredForPatch > 0) {
					CopiedTableEntry entry{};
					entry.rootParameterIndex = param.rootParameterIndex;
					entry.offsetInStaging = totalStaging;
					entry.descriptorCount = maxRequiredForPatch;
					entry.copyCount = 0;
					entry.hasSource = false;
					entry.patchOffsets = std::move(patchOffsets);
					copiedTables.push_back(std::move(entry));
					totalStaging += maxRequiredForPatch;
				}
				continue;
			}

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
			const UINT64 remainingBudget = totalStaging < 4096u ? UINT64{4096u - totalStaging} : 0ull;
			const UINT64 tableBudget = (std::max)(remainingBudget, static_cast<UINT64>(maxRequiredForPatch));
			UINT copyCount = 0;
			bool hasNonEmptyBoundRange = false;
			for (const auto &range : param.ranges) {
				const UINT64 avail = capacity > baseIndex + range.effectiveOffset ?
					capacity - baseIndex - range.effectiveOffset : 0;
				const UINT64 declared = range.numDescriptors == UINT_MAX ? avail : static_cast<UINT64>(range.numDescriptors);
				const UINT64 clamped = (std::min)(declared, avail);
				if (clamped > 0)
					hasNonEmptyBoundRange = true;
				const UINT64 rangeBudget = tableBudget > range.effectiveOffset ?
					(tableBudget - range.effectiveOffset) : 0ull;
				const UINT64 rangeCount = (std::min)(clamped, rangeBudget);
				if (clamped > 0 && rangeCount == 0)
					return false;
				const UINT64 end = UINT64(range.effectiveOffset) + rangeCount;
				if (end > capacity - baseIndex || end > tableBudget)
					return false;
				copyCount = (std::max)(copyCount, static_cast<UINT>(end));
			}
			const UINT descCount = (std::max)(copyCount, maxRequiredForPatch);
			if (descCount > remainingBudget || (hasNonEmptyBoundRange && descCount == 0))
				return false;
			if (descCount > 0) {
				CopiedTableEntry entry{};
				entry.rootParameterIndex = param.rootParameterIndex;
				entry.offsetInStaging = totalStaging;
				entry.descriptorCount = descCount;
				entry.copyCount = copyCount;
				entry.hasSource = copyCount > 0;
				entry.source = src;
				entry.patchOffsets = std::move(patchOffsets);
				copiedTables.push_back(std::move(entry));
				totalStaging += descCount;
			}
		}

		if (totalStaging > 0) {
			D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
			D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};
			UINT increment = 0;
			ID3D12Resource *iniResource = nullptr;
			D3D12_SHADER_RESOURCE_VIEW_DESC iniSrvDesc{};
			{
				std::lock_guard lock(gDerivedRootMutex);
				if (!DX12AllocateInheritedComputeTable(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
						totalStaging, cpuStart, gpuStart, increment, modHeap))
					return false;
				DX12RetainRecordedPipelineObject(list, &state, modHeap);

				ComPtr<ID3D12Resource> uploadBuf;
				D3D12_GPU_VIRTUAL_ADDRESS uploadGpuVa = 0;
				if (needIniParamsBind && iniParamsIsBuffer) {
					if (!IniParamsUploadsForDeviceLocked(device.Get()).Allocate(device.Get(), paramData, paramBytes, &uploadBuf, &uploadGpuVa, 16))
						return false;
					DX12RetainRecordedPipelineObject(list, &state, uploadBuf.Get());
					const UINT64 byteOffset = uploadGpuVa - uploadBuf->GetGPUVirtualAddress();
					iniSrvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
					iniSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
					iniSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					iniSrvDesc.Buffer.FirstElement = byteOffset / 16u;
					iniSrvDesc.Buffer.NumElements = paramSlotCount;
					iniResource = uploadBuf.Get();
				} else if (needIniParamsBind) {
					if (!AcquireIniParamsTex1DResource(device.Get(), list, state, paramData, paramSlotCount, iniResource))
						return false;

					iniSrvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
					iniSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
					iniSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					iniSrvDesc.Texture1D.MipLevels = 1;
				}
			}

			if (!iniParamsIsRootCbv && iniParamsRootParam != UINT_MAX) {
				device->CreateShaderResourceView(iniResource, &iniSrvDesc, cpuStart);
				iniParamsGpu = gpuStart;
			}

			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;

			if (needAuxSrvInModHeap) {
				for (size_t k = 0; k < auxSrvViews->size(); ++k) {
					D3D12_CPU_DESCRIPTOR_HANDLE auxDst{ cpuStart.ptr + SIZE_T(auxModHeapOffset + k) * increment };
					const auto &v = (*auxSrvViews)[k];
					if (v && v->cpu.ptr) {
						device->CopyDescriptorsSimple(1, auxDst, v->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
						if (v->resource)
							DX12RetainRecordedPipelineObject(list, &state, v->resource.Get());
						if (v->heap)
							DX12RetainRecordedPipelineObject(list, &state, v->heap.Get());
					} else {
						device->CreateShaderResourceView(nullptr, &nullSrv, auxDst);
					}
				}
				auxSrvGpu.ptr = gpuStart.ptr + UINT64(auxModHeapOffset) * increment;
			}

			for (const auto &entry : copiedTables) {
				D3D12_CPU_DESCRIPTOR_HANDLE dstCpu{ cpuStart.ptr + SIZE_T(entry.offsetInStaging) * increment };
				if (entry.hasSource && entry.copyCount > 0) {
					if (!DX12DescriptorHeapShadowUtils::CopyReadableDescriptors(entry.source, entry.copyCount, dstCpu))
						return false;
				}
				for (UINT pad = entry.copyCount; pad < entry.descriptorCount; ++pad) {
					D3D12_CPU_DESCRIPTOR_HANDLE padDst{ dstCpu.ptr + SIZE_T(pad) * increment };
					device->CreateShaderResourceView(nullptr, &nullSrv, padDst);
				}
				if (srvPatches) {
					for (const auto &p : *srvPatches) {
						const D3D12_CPU_DESCRIPTOR_HANDLE cpu = p.cpuHandle.ptr ?
							p.cpuHandle : (p.textureView ? p.textureView->cpu : D3D12_CPU_DESCRIPTOR_HANDLE{});
						if (p.rootParameterIndex != entry.rootParameterIndex || !cpu.ptr ||
							p.descriptorOffset >= entry.descriptorCount)
							continue;
						D3D12_CPU_DESCRIPTOR_HANDLE patchDst{ dstCpu.ptr + SIZE_T(p.descriptorOffset) * increment };
						device->CopyDescriptorsSimple(1, patchDst, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
						if (p.textureView) {
							if (p.textureView->resource)
								DX12RetainRecordedPipelineObject(list, &state, p.textureView->resource.Get());
							if (p.textureView->heap)
								DX12RetainRecordedPipelineObject(list, &state, p.textureView->heap.Get());
						}
					}
				}
				for (UINT patchOff : entry.patchOffsets) {
					D3D12_CPU_DESCRIPTOR_HANDLE patchDst{ dstCpu.ptr + SIZE_T(patchOff) * increment };
					device->CreateShaderResourceView(iniResource, &iniSrvDesc, patchDst);
				}
				tableOverrides.push_back({ entry.rootParameterIndex,
					{ gpuStart.ptr + UINT64(entry.offsetInStaging) * increment } });
			}
		}
	}

	if (hasSamplerTableOverride && !isCompute) {
		std::vector<CopiedSamplerTableEntry> copiedSamplerTables;
		UINT totalSamplerStaging = 0;
		const UINT64 sampHeapGpu = state.samplerHeap ? state.samplerHeap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
		const SIZE_T sampHeapCpu = state.samplerHeap ? state.samplerHeap->GetCPUDescriptorHandleForHeapStart().ptr : 0;
		const UINT sampStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		const UINT sampCapacity = state.samplerHeap ? state.samplerHeap->GetDesc().NumDescriptors : 0;

		for (const auto &param : origSummary.parameters) {
			if (param.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || param.ranges.empty())
				continue;
			if (param.ranges.front().rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
				continue;
			if (param.rootParameterIndex >= MaxRootParameters)
				continue;

			std::vector<UINT> s0Offsets;
			UINT maxRequired = 0;
			if (param.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL ||
				param.shaderVisibility == D3D12_SHADER_VISIBILITY_PIXEL) {
				for (const auto &range : param.ranges) {
					if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER &&
						range.registerSpace == 0 && range.baseShaderRegister == 0 &&
						range.numDescriptors >= 1 && range.effectiveOffset < 2048) {
						s0Offsets.push_back(range.effectiveOffset);
						maxRequired = (std::max)(maxRequired, range.effectiveOffset + 1u);
					}
				}
			}

			const bool isBound = boundTables[param.rootParameterIndex].valid && state.samplerHeap != nullptr;
			if (!isBound) {
				if (!s0Offsets.empty()) {
					CopiedSamplerTableEntry entry{};
					entry.rootParameterIndex = param.rootParameterIndex;
					entry.offsetInStaging = totalSamplerStaging;
					entry.descriptorCount = maxRequired;
					entry.copyCount = 0;
					entry.hasSource = false;
					entry.s0Offsets = std::move(s0Offsets);
					copiedSamplerTables.push_back(std::move(entry));
					totalSamplerStaging += maxRequired;
				}
				continue;
			}

			const auto &tb = boundTables[param.rootParameterIndex];
			if (!sampStride || tb.baseDescriptor.ptr < sampHeapGpu || (tb.baseDescriptor.ptr - sampHeapGpu) % sampStride)
				return false;
			const UINT64 baseIndex = (tb.baseDescriptor.ptr - sampHeapGpu) / sampStride;
			if (baseIndex >= sampCapacity)
				return false;
			const SIZE_T srcCpu = sampHeapCpu + SIZE_T(baseIndex) * sampStride;
			UINT copyCount = 0;
			for (const auto &range : param.ranges) {
				UINT rangeCount = range.numDescriptors;
				if (rangeCount == UINT_MAX) {
					const UINT64 avail = sampCapacity > baseIndex + range.effectiveOffset ?
						sampCapacity - baseIndex - range.effectiveOffset : 0;
					rangeCount = static_cast<UINT>((std::min)(avail, UINT64{64}));
				}
				const UINT64 end = UINT64(range.effectiveOffset) + rangeCount;
				if (end > sampCapacity - baseIndex || end > 2048)
					return false;
				copyCount = (std::max)(copyCount, static_cast<UINT>(end));
			}
			const UINT descCount = (std::max)(copyCount, maxRequired);
			if (descCount > 2048)
				return false;
			if (descCount > 0) {
				CopiedSamplerTableEntry entry{};
				entry.rootParameterIndex = param.rootParameterIndex;
				entry.offsetInStaging = totalSamplerStaging;
				entry.descriptorCount = descCount;
				entry.copyCount = copyCount;
				entry.srcCpuStart = srcCpu;
				entry.srcStride = sampStride;
				entry.hasSource = copyCount > 0;
				entry.s0Offsets = std::move(s0Offsets);
				copiedSamplerTables.push_back(std::move(entry));
				totalSamplerStaging += descCount;
			}
		}

		if (totalSamplerStaging > 0) {
			D3D12_CPU_DESCRIPTOR_HANDLE sampCpuStart{};
			D3D12_GPU_DESCRIPTOR_HANDLE sampGpuStart{};
			UINT sampInc = 0;
			if (!DX12AllocateInheritedComputeTable(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
					totalSamplerStaging, sampCpuStart, sampGpuStart, sampInc, modSamplerHeap))
				return false;
			DX12RetainRecordedPipelineObject(list, &state, modSamplerHeap);

			const D3D12_SAMPLER_DESC defaultSamp = MakeOverrideSamplerDesc(
				static_cast<uint8_t>(Bunny::DX12CustomShaderSamplerMode::Default), false);
			const D3D12_SAMPLER_DESC overrideSamp = MakeOverrideSamplerDesc(samplerOverrideMode, sampler0IsComparison);

			for (const auto &entry : copiedSamplerTables) {
				D3D12_CPU_DESCRIPTOR_HANDLE dstCpu{ sampCpuStart.ptr + SIZE_T(entry.offsetInStaging) * sampInc };
				for (UINT i = 0; i < entry.descriptorCount; ++i) {
					const bool isS0 = std::find(entry.s0Offsets.begin(), entry.s0Offsets.end(), i) != entry.s0Offsets.end();
					D3D12_CPU_DESCRIPTOR_HANDLE slotDst{ dstCpu.ptr + SIZE_T(i) * sampInc };
					if (isS0) {
						device->CreateSampler(&overrideSamp, slotDst);
						continue;
					}
					DescriptorRecord rec{};
					if (entry.hasSource && i < entry.copyCount &&
						DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(
							entry.srcCpuStart + SIZE_T(i) * entry.srcStride,
							D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, &rec) &&
						rec.kindId == DescriptorKind::Sampler_ID && rec.hasDesc) {
						WriteSamplerDesc2(device.Get(), slotDst, rec.sampler);
					} else {
						device->CreateSampler(&defaultSamp, slotDst);
					}
				}
				tableOverrides.push_back({ entry.rootParameterIndex,
					{ sampGpuStart.ptr + UINT64(entry.offsetInStaging) * sampInc } });
			}
		}
	}

	if (modHeap || modSamplerHeap) {
		originalCbvHeap = state.cbvSrvUavHeap;
		originalSamplerHeap = state.samplerHeap;
		ID3D12DescriptorHeap *heaps[2]{};
		UINT heapCount = 0;
		ID3D12DescriptorHeap *activeCbv = modHeap ? modHeap : state.cbvSrvUavHeap;
		ID3D12DescriptorHeap *activeSamp = modSamplerHeap ? modSamplerHeap : state.samplerHeap;
		if (activeCbv)
			heaps[heapCount++] = activeCbv;
		if (activeSamp)
			heaps[heapCount++] = activeSamp;
		if (heapCount > 0)
			list->SetDescriptorHeaps(heapCount, heaps);
		swappedHeaps = true;
	}

	if (isCompute)
		list->SetComputeRootSignature(nativeRoot);
	else
		list->SetGraphicsRootSignature(nativeRoot);

	ReplayTrackedRootArguments(list, state, origSummary, isCompute,
		tableOverrides.empty() ? nullptr : &tableOverrides);

	if (iniParamsRootParam != UINT_MAX) {
		if (iniParamsIsRootCbv) {
			if (isCompute)
				list->SetComputeRootConstantBufferView(iniParamsRootParam, iniParamsCbvGpuVa);
			else
				list->SetGraphicsRootConstantBufferView(iniParamsRootParam, iniParamsCbvGpuVa);
		} else {
			if (isCompute)
				list->SetComputeRootDescriptorTable(iniParamsRootParam, iniParamsGpu);
			else
				list->SetGraphicsRootDescriptorTable(iniParamsRootParam, iniParamsGpu);
		}
	}
	if ((auxSrvBoundInReservedHeap || needAuxSrvInModHeap) && auxSrvGpu.ptr != 0) {
		if (isCompute)
			list->SetComputeRootDescriptorTable(auxSrvRootParam, auxSrvGpu);
		else
			list->SetGraphicsRootDescriptorTable(auxSrvRootParam, auxSrvGpu);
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

bool DX12ShaderFixRootOrFallbackScope::BindForBoundReplacement(
	ID3D12GraphicsCommandList *list, DX12SimulateContext *state, bool isCompute, bool useShaderFixRoot)
{
	if (!list || !state || !useShaderFixRoot || DX12InternalReplayState::IsActive() ||
		DX12HuntActiveMarkingScope::Active() || DX12HuntIsShowingOriginal() ||
		!DX12RuntimeState::IsModsMasterEnabled() ||
		!state->boundReplacement || !state->boundReplacement->augmentedRootSignature)
		return true;

	DX12InternalReplayScope replay;
	if (rootScope.Bind(list, *state,
			state->boundReplacement->augmentedRootSignature.Get(),
			state->boundReplacement->iniParamsRootParam,
			state->boundReplacement->iniParamsIsBuffer, isCompute, nullptr,
			state->boundReplacement->iniParamsTableSlot,
			false, 0, false, nullptr,
			state->boundReplacement->iniParamsIsRootCbv))
		return true;

	ID3D12PipelineState *patchedPso = state->boundReplacement->pipeline.Get();
	ID3D12PipelineState *origPso = state->GamePipeline();
	if (origPso && origPso != patchedPso) {
		list->SetPipelineState(origPso);
		fallbackList = list;
		restorePatchedPso = patchedPso;
		static volatile LONG fallbackLogs = 0;
		if (InterlockedIncrement(&fallbackLogs) <= 8) {
			DX12_LOG("DX12AugmentedRootFallback",
				"status=reverted_to_game_pso,isCompute=%d,inRenderPass=%d,origPso=%p,patchedPso=%p",
				isCompute ? 1 : 0, state->inRenderPass ? 1 : 0, origPso, patchedPso);
		}
		return true;
	}

	static volatile LONG skipLogs = 0;
	if (InterlockedIncrement(&skipLogs) <= 8) {
		DX12_LOG("DX12AugmentedRootFallback",
			"status=skipped_unmatched_draw,isCompute=%d,inRenderPass=%d,patchedPso=%p",
			isCompute ? 1 : 0, state->inRenderPass ? 1 : 0, patchedPso);
	}
	return false;
}

DX12ShaderFixRootOrFallbackScope::~DX12ShaderFixRootOrFallbackScope()
{
	if (fallbackList && restorePatchedPso) {
		DX12InternalReplayScope replay;
		fallbackList->SetPipelineState(restorePatchedPso);
	}
}

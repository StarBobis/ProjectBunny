#pragma once

// DX12CustomShaderDevice.h - device-side objects for custom element draws
// (phase 2.3, device half).
//
//  * DX12IniParamsTexture - the "IniParams" 1D float4 texture custom shaders
//    read at their configured register (default t120). Owns the default
//    heap texture, its CPU-only SRV descriptor and the upload ring: 4 frame
//    slots (frames-in-flight) each subdivided into per-element regions
//    (kMaxCustomElementsPerFrame), because upload memcpys land before the
//    list is submitted and elements of one frame must not overwrite each
//    other. The executor uploads the packed register values on the game
//    command list right before the custom draw (CopyTextureRegion +
//    barriers), so no per-frame GPU sync is needed.
//  * DX12CustomShaderPipelineCache - lazily created ID3D12RootSignature
//    (shared by every element) and per-element ID3D12PipelineState (keyed by
//    section + RTV format). Compiles the element's stage files on first use.
//
// Device objects are shared across reloads. Configuration-dependent pipelines
// and named input buffers remain alive until their last submitted overlay retires.

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <bitset>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "Config/DX12Config.h"
#include "DX12CustomShaderCompile.h"
#include "DX12CustomShaderElement.h"
#include "DX12CustomShaderPipeline.h"
#include "DX12CustomShaderRegisters.h"

namespace Bunny {

class DX12IniParamsTexture
{
public:
	static constexpr UINT kUploadSlots = 4;

	// The register layout and upload slots belong to the device, across INI reloads.
	static DX12IniParamsTexture *ForDevice(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		DX12IniParamsTexture *&slot = Instances()[device];
		if (!slot)
			slot = new DX12IniParamsTexture(device);
		return slot;
	}

	static void RemoveDevice(ID3D12Device *device)
	{
		if (!device)
			return;
		std::lock_guard<std::mutex> lock(Mutex());
		auto it = Instances().find(device);
		if (it != Instances().end()) {
			it->second->ReleaseResources();
			delete it->second;
			Instances().erase(it);
		}
	}

	static void ClearAll()
	{
		std::lock_guard<std::mutex> lock(Mutex());
		for (auto &entry : Instances()) {
			entry.second->ReleaseResources();
			delete entry.second;
		}
		Instances().clear();
	}

	// Creates the texture, the SRV descriptor and the upload ring (growing if ActiveIniParamsFloat4Count increased).
	bool EnsureResources()
	{
		const UINT needed = DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
		if (mTexture && mAllocatedCount >= needed)
			return true;
		if (mTexture)
			RetireCurrentResources();
		return CreateTextureAndViews(needed);
	}

	// Uploads `float4` (kIniParamsFloat4Count * 4 floats) to the texture on
	// `commandList` and leaves the texture in the shader-read state so the
	// custom draw that follows can sample it without another barrier.
	//
	// `elementIndex` selects the per-element region inside this frame's
	// upload buffer slot. It must be unique per element within the frame
	// (the table heap hands out the same ordinal): the memcpy is CPU-side
	// and lands before submission, so two elements sharing a region would
	// both read the later element's values when the GPU executes the
	// ordered CopyTextureRegion.
	void BeginPresent(UINT slot)
	{
		if (slot < kUploadSlots)
			mOverflowUploads[slot].clear();
	}

	bool UpdateAndUpload(
		ID3D12GraphicsCommandList *commandList,
		UINT slot,
		UINT elementIndex,
		const float *float4,
		UINT float4Count = 0)
	{
		if (!commandList || !float4 || !EnsureResources())
			return false;
		if (slot >= kUploadSlots || !mUploads[slot] || !mUploadMap[slot])
			return false;

		ID3D12Resource *upload = nullptr;
		UINT64 offset = 0;
		const UINT srcCount = float4Count ? float4Count : DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
		const UINT copySlots = (std::min)(mAllocatedCount, srcCount);
		const size_t copyBytes = static_cast<size_t>(copySlots) * 16u;
		if (elementIndex < DX12CustomShaderRegisters::kMaxCustomElementsPerFrame) {
			offset = static_cast<UINT64>(elementIndex) * mUploadElementStride;
			unsigned char *dst = static_cast<unsigned char*>(mUploadMap[slot]) + offset;
			if (mUploadFootprintBytes > copyBytes)
				memset(dst + copyBytes, 0, static_cast<size_t>(mUploadFootprintBytes - copyBytes));
			if (copyBytes > 0)
				memcpy(dst, float4, copyBytes);
			upload = mUploads[slot];
		} else {
			const D3D12_HEAP_PROPERTIES uploadHeap = UploadHeap();
			D3D12_RESOURCE_DESC overflowDesc = {};
			overflowDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			overflowDesc.Width = mUploadFootprintBytes;
			overflowDesc.Height = 1;
			overflowDesc.DepthOrArraySize = 1;
			overflowDesc.MipLevels = 1;
			overflowDesc.SampleDesc.Count = 1;
			overflowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			Microsoft::WRL::ComPtr<ID3D12Resource> overflowBuf;
			if (FAILED(mDevice->CreateCommittedResource(
					&uploadHeap, D3D12_HEAP_FLAG_NONE, &overflowDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
					IID_PPV_ARGS(&overflowBuf))) || !overflowBuf)
				return false;
			void *mapped = nullptr;
			if (FAILED(overflowBuf->Map(0, nullptr, &mapped)) || !mapped)
				return false;
			if (mUploadFootprintBytes > copyBytes)
				memset(static_cast<unsigned char*>(mapped) + copyBytes, 0,
					static_cast<size_t>(mUploadFootprintBytes - copyBytes));
			if (copyBytes > 0)
				memcpy(mapped, float4, copyBytes);
			overflowBuf->Unmap(0, nullptr);
			upload = overflowBuf.Get();
			mOverflowUploads[slot].push_back(std::move(overflowBuf));
		}

		// A discarded recording must leave the same initial state for its successor.
		Transition(commandList, kIniParamsReadState, D3D12_RESOURCE_STATE_COPY_DEST);

		D3D12_TEXTURE_COPY_LOCATION source = {};
		source.pResource = upload;
		source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		source.PlacedFootprint = mUploadFootprint;
		source.PlacedFootprint.Offset += offset;
		D3D12_TEXTURE_COPY_LOCATION destination = {};
		destination.pResource = mTexture;
		destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		destination.SubresourceIndex = 0;
		commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);

		Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST, kIniParamsReadState);
		return true;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE SrvCpuHandle() const
	{
		return mSrvCpu;
	}

	ID3D12Resource *Texture() const
	{
		return mTexture;
	}

private:
	// Read state must cover both graphics stages: custom UI shaders read the
	// ini params texture from the vertex and the pixel stage.
	static constexpr D3D12_RESOURCE_STATES kIniParamsReadState =
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

	static constexpr UINT kUploadBytes =
		DX12CustomShaderRegisters::kIniParamsFloat4Count * 16u;

	explicit DX12IniParamsTexture(ID3D12Device *device)
		: mDevice(device)
	{
	}

	~DX12IniParamsTexture()
	{
		ReleaseResources();
	}

	static D3D12_RESOURCE_DESC MakeTextureDesc(UINT width)
	{
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		desc.Width = width;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;
		return desc;
	}

	static D3D12_HEAP_PROPERTIES DefaultHeap()
	{
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		return heap;
	}

	static D3D12_HEAP_PROPERTIES UploadHeap()
	{
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_UPLOAD;
		return heap;
	}

	static D3D12_RESOURCE_DESC UploadBufferDesc(UINT64 elementStride)
	{
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		// One region per replayed element (see UpdateAndUpload).
		desc.Width = elementStride *
			DX12CustomShaderRegisters::kMaxCustomElementsPerFrame;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		return desc;
	}

	void RetireCurrentResources()
	{
		for (UINT i = 0; i < kUploadSlots; ++i) {
			for (auto &ov : mOverflowUploads[i])
				mRetiredObjects.push_back(std::move(ov));
			mOverflowUploads[i].clear();
			if (mUploadMap[i] && mUploads[i]) {
				mUploads[i]->Unmap(0, nullptr);
				mUploadMap[i] = nullptr;
			}
			if (mUploads[i]) {
				Microsoft::WRL::ComPtr<IUnknown> ref;
				ref.Attach(mUploads[i]);
				mRetiredObjects.push_back(std::move(ref));
				mUploads[i] = nullptr;
			}
		}
		if (mHeap) {
			Microsoft::WRL::ComPtr<IUnknown> ref;
			ref.Attach(mHeap);
			mRetiredObjects.push_back(std::move(ref));
			mHeap = nullptr;
		}
		if (mTexture) {
			Microsoft::WRL::ComPtr<IUnknown> ref;
			ref.Attach(mTexture);
			mRetiredObjects.push_back(std::move(ref));
			mTexture = nullptr;
		}
		mAllocatedCount = 0;
		mUploadFootprintBytes = 0;
		mUploadElementStride = 0;
	}

	bool CreateTextureAndViews(UINT width)
	{
		ID3D12Device *device = mDevice;
		if (!device || mTexture)
			return false;

		const D3D12_HEAP_PROPERTIES defaultHeap = DefaultHeap();
		const D3D12_RESOURCE_DESC textureDesc = MakeTextureDesc(width);
		HRESULT hr = device->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
			kIniParamsReadState, nullptr,
			IID_PPV_ARGS(&mTexture));
		if (FAILED(hr) || !mTexture)
			return false;

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.NumDescriptors = 1;
		hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&mHeap));
		if (FAILED(hr) || !mHeap) {
			ReleaseResources();
			return false;
		}
		mSrvCpu = mHeap->GetCPUDescriptorHandleForHeapStart();

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture1D.MipLevels = 1;
		device->CreateShaderResourceView(mTexture, &srvDesc, mSrvCpu);

		UINT64 totalBytes = 0;
		device->GetCopyableFootprints(
			&textureDesc, 0, 1, 0, &mUploadFootprint, nullptr, nullptr, &totalBytes);
		mAllocatedCount = width;
		mUploadFootprintBytes = (std::max)(totalBytes, UINT64(width) * 16u);
		mUploadElementStride = (mUploadFootprintBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1u) &
			~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1u);

		const D3D12_HEAP_PROPERTIES uploadHeap = UploadHeap();
		const D3D12_RESOURCE_DESC bufferDesc = UploadBufferDesc(mUploadElementStride);
		for (UINT i = 0; i < kUploadSlots; ++i) {
			hr = device->CreateCommittedResource(
				&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
				IID_PPV_ARGS(&mUploads[i]));
			if (FAILED(hr) || !mUploads[i]) {
				ReleaseResources();
				return false;
			}
			hr = mUploads[i]->Map(0, nullptr, &mUploadMap[i]);
			if (FAILED(hr) || !mUploadMap[i]) {
				ReleaseResources();
				return false;
			}
		}
		return true;
	}

	void ReleaseResources()
	{
		for (UINT i = 0; i < kUploadSlots; ++i) {
			mOverflowUploads[i].clear();
			if (mUploadMap[i] && mUploads[i]) {
				mUploads[i]->Unmap(0, nullptr);
				mUploadMap[i] = nullptr;
			}
			if (mUploads[i]) {
				mUploads[i]->Release();
				mUploads[i] = nullptr;
			}
		}
		if (mHeap) {
			mHeap->Release();
			mHeap = nullptr;
		}
		if (mTexture) {
			mTexture->Release();
			mTexture = nullptr;
		}
		mAllocatedCount = 0;
		mUploadFootprintBytes = 0;
		mUploadElementStride = 0;
		mRetiredObjects.clear();
	}

	void Transition(
		ID3D12GraphicsCommandList *commandList,
		D3D12_RESOURCE_STATES before,
		D3D12_RESOURCE_STATES after)
	{
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = mTexture;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		barrier.Transition.StateBefore = before;
		barrier.Transition.StateAfter = after;
		commandList->ResourceBarrier(1, &barrier);
	}

	static std::mutex &Mutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	static std::unordered_map<ID3D12Device *, DX12IniParamsTexture *> &Instances()
	{
		static std::unordered_map<ID3D12Device *, DX12IniParamsTexture *> instances;
		return instances;
	}

	ID3D12Device *mDevice = nullptr;
	ID3D12Resource *mTexture = nullptr;
	ID3D12DescriptorHeap *mHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE mSrvCpu = {};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT mUploadFootprint = {};
	ID3D12Resource *mUploads[kUploadSlots] = {};
	void *mUploadMap[kUploadSlots] = {};
	std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mOverflowUploads[kUploadSlots];
	std::vector<Microsoft::WRL::ComPtr<IUnknown>> mRetiredObjects;
	UINT mAllocatedCount = 0;
	UINT64 mUploadFootprintBytes = 0;
	UINT64 mUploadElementStride = 0;
};

// Root signature + pipeline state cache for custom elements.
class DX12CustomShaderPipelineCache
{
public:
	using IniTextureSlots = std::bitset<DX12CustomShaderPipelineAssembler::kTableRegisterCount>;

	struct ReflectedBufferSrvSlot {
		uint8_t slot = 0;
		uint8_t kind = 0;          // 1 = Typed, 2 = Structured, 3 = Raw
		uint8_t returnType = 0;    // D3D_RESOURCE_RETURN_TYPE
		uint8_t numComponents = 1; // 1..4
		uint32_t stride = 0;
	};

	static DXGI_FORMAT FallbackTypedBufferFormat(uint8_t returnType, uint8_t numComponents)
	{
		const uint8_t comps = numComponents < 1 ? 1 : (numComponents > 4 ? 4 : numComponents);
		switch (returnType) {
		case D3D_RETURN_TYPE_UINT:
			return comps == 1 ? DXGI_FORMAT_R32_UINT :
				comps == 2 ? DXGI_FORMAT_R32G32_UINT :
				comps == 3 ? DXGI_FORMAT_R32G32B32_UINT : DXGI_FORMAT_R32G32B32A32_UINT;
		case D3D_RETURN_TYPE_SINT:
			return comps == 1 ? DXGI_FORMAT_R32_SINT :
				comps == 2 ? DXGI_FORMAT_R32G32_SINT :
				comps == 3 ? DXGI_FORMAT_R32G32B32_SINT : DXGI_FORMAT_R32G32B32A32_SINT;
		case D3D_RETURN_TYPE_UNORM:
			return comps == 1 ? DXGI_FORMAT_R8_UNORM :
				comps == 2 ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
		case D3D_RETURN_TYPE_SNORM:
			return comps == 1 ? DXGI_FORMAT_R8_SNORM :
				comps == 2 ? DXGI_FORMAT_R8G8_SNORM : DXGI_FORMAT_R8G8B8A8_SNORM;
		default:
			return comps == 1 ? DXGI_FORMAT_R32_FLOAT :
				comps == 2 ? DXGI_FORMAT_R32G32_FLOAT :
				comps == 3 ? DXGI_FORMAT_R32G32B32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT;
		}
	}

	struct Pipeline {
		ID3D12PipelineState *state = nullptr;
		ID3D12RootSignature *rootSignature = nullptr;
		bool ownsRootSignature = false;
		DX12StandaloneRootLayout rootLayout;
		IniTextureSlots floatTextures1D;
		std::vector<ReflectedBufferSrvSlot> bufferSrvs;
	};

	struct PipelineKey
	{
		std::wstring section;
		DXGI_FORMAT rtvFormat = DXGI_FORMAT_UNKNOWN;
		UINT numRenderTargets = 1;
		std::array<DXGI_FORMAT, 8> rtvFormats{};
		DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
		bool hasStreamOutput = false;
		bool withConstants = false;

		bool operator==(const PipelineKey &other) const
		{
			return section == other.section && rtvFormat == other.rtvFormat &&
				numRenderTargets == other.numRenderTargets && rtvFormats == other.rtvFormats &&
				dsvFormat == other.dsvFormat && hasStreamOutput == other.hasStreamOutput &&
				withConstants == other.withConstants;
		}
	};

	struct PipelineKeyHash
	{
		size_t operator()(const PipelineKey &key) const
		{
			size_t h = std::hash<std::wstring>()(key.section) ^
				(static_cast<size_t>(key.rtvFormat) << 1) ^
				(static_cast<size_t>(key.numRenderTargets) << 9) ^
				(static_cast<size_t>(key.dsvFormat) << 13) ^
				(key.hasStreamOutput ? 0x9e3779b9u : 0u) ^
				(key.withConstants ? 0x85ebca6bu : 0u);
			for (size_t i = 0; i < key.rtvFormats.size(); ++i)
				h ^= static_cast<size_t>(key.rtvFormats[i]) << ((i * 5) % 24);
			return h;
		}
	};

	// Cache-owned root signature shared by all elements.
	static ID3D12RootSignature *EnsureRootSignature(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		return EnsureRootSignatureLocked(device);
	}

	static ID3D12RootSignature *EnsureRootSignatureWithConstants(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		return EnsureRootSignatureWithConstantsLocked(device);
	}
	static Pipeline EnsurePipeline(
		ID3D12Device *device,
		const DX12CustomShaderElementSpec &spec,
		DXGI_FORMAT rtvFormat)
	{
		std::array<DXGI_FORMAT, 8> formats{};
		formats[0] = rtvFormat;
		return EnsurePipelineEx(device, spec, 1, formats, DXGI_FORMAT_UNKNOWN,
			spec.HasStreamOutputConfig());
	}

	static Pipeline EnsurePipelineEx(
		ID3D12Device *device,
		const DX12CustomShaderElementSpec &spec,
		UINT numRenderTargets,
		const std::array<DXGI_FORMAT, 8> &rtvFormats,
		DXGI_FORMAT dsvFormat,
		bool hasStreamOutput)
	{
		if (!device)
			return {};
		std::lock_guard<std::mutex> lock(Mutex());
		DeviceSet *set = DeviceSetLocked(device);
		if (!set)
			return {};

		const bool needsRootConstants = spec.rootConstMask != 0;
		PipelineKey key{};
		key.section = spec.section;
		key.rtvFormat = numRenderTargets > 0 ? rtvFormats[0] : DXGI_FORMAT_UNKNOWN;
		key.numRenderTargets = numRenderTargets;
		key.rtvFormats = rtvFormats;
		key.dsvFormat = dsvFormat;
		key.hasStreamOutput = hasStreamOutput;
		key.withConstants = needsRootConstants;
		auto existing = set->pipelines.find(key);
		if (existing != set->pipelines.end())
			return existing->second;

		ID3D12RootSignature *sharedRoot = needsRootConstants
			? (set->rootSignatureWithConstants ? set->rootSignatureWithConstants : EnsureRootSignatureWithConstantsLocked(device))
			: (set->rootSignature ? set->rootSignature : EnsureRootSignatureLocked(device));
		if (!sharedRoot) {
			return {};
		}

		std::wstring errorText;
		std::array<DX12CustomShaderBytecode, 5> stages;
		for (size_t s = 0; s < 5; ++s) {
			if (!spec.hasStage[s] || !_wcsicmp(spec.stageFiles[s].c_str(), L"null"))
				continue;
			const std::wstring path = ResolveStageFile(spec, s);
			if (!path.empty())
				stages[s] = DX12CustomShaderCompile::CompileStage(path, s, &errorText, spec.compileFlags);
			if (!stages[s])
				return {};
		}
		if (!stages[0])
			return {};
		const bool allowNullPs = hasStreamOutput || spec.HasStreamOutputConfig() ||
			dsvFormat != DXGI_FORMAT_UNKNOWN;
		if (!stages[4] && !allowNullPs)
			return {};

		// Reflect all compiled stages to decide whether the shared root signature suffices
		// or a reflection-driven custom root signature (CBV/UAV/extra samplers/multi-space/SO) is needed.
		DX12StandaloneRootLayout layout{};
		layout.hasRootConstants = needsRootConstants;
		layout.allowStreamOutput = hasStreamOutput || spec.HasStreamOutputConfig();
		layout.samplerMode = spec.samplerMode;
		DX12ReflectedInputLayout reflectedInput;
		if (DX12CustomShaderCompile::ReflectInputLayout(stages[0].data, stages[0].size, reflectedInput) &&
			!reflectedInput.elements.empty()) {
			layout.allowInputLayout = true;
		}
		IniTextureSlots floatTextures1D;
		std::vector<ReflectedBufferSrvSlot> bufferSrvs;
		for (size_t s = 0; s < 5; ++s) {
			if (!stages[s])
				continue;
			CollectFloatTextures1D(stages[s], spec.iniParamsRegister, floatTextures1D);
			CollectBufferSrvs(stages[s], bufferSrvs);
			ReflectStageBindings(stages[s], layout, needsRootConstants);
		}
		layout.cbvBaseOffset = DX12CustomShaderPipelineAssembler::kTableRegisterCount;
		layout.uavBaseOffset = layout.cbvBaseOffset + (layout.hasCbv ? 14u : 0u);
		UINT nextOffset = layout.uavBaseOffset + (layout.hasUav ? 8u : 0u);
		for (auto &extra : layout.extraRanges) {
			extra.tableOffset = nextOffset;
			nextOffset += extra.count;
		}
		layout.totalDescriptors = nextOffset;
		layout.extended = layout.hasCbv || layout.hasUav || layout.samplerCount > 1 ||
			layout.comparisonSamplerMask != 0 || !layout.extraRanges.empty() ||
			layout.allowStreamOutput || spec.hasSamplerOverride;

		ID3D12RootSignature *activeRoot = sharedRoot;
		bool ownsRoot = false;
		if (layout.extended) {
			ID3DBlob *sigBlob = nullptr;
			ID3DBlob *errBlob = nullptr;
			if (FAILED(DX12CustomShaderPipelineAssembler::SerializeCustomRootSignature(
					layout, &sigBlob, &errBlob)) || !sigBlob) {
				if (errBlob)
					errBlob->Release();
				return {};
			}
			const HRESULT rootHr = device->CreateRootSignature(
				0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&activeRoot));
			sigBlob->Release();
			if (errBlob)
				errBlob->Release();
			if (FAILED(rootHr) || !activeRoot)
				return {};
			ownsRoot = true;
		}

		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
		DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc(
			spec, key.rtvFormat, nullptr, nullptr, &desc);
		desc.pRootSignature = activeRoot;
		if (!reflectedInput.elements.empty()) {
			desc.InputLayout.pInputElementDescs = reflectedInput.elements.data();
			desc.InputLayout.NumElements = static_cast<UINT>(reflectedInput.elements.size());
		}
		desc.VS = { stages[0].data, stages[0].size };
		if (stages[1]) desc.HS = { stages[1].data, stages[1].size };
		if (stages[2]) desc.DS = { stages[2].data, stages[2].size };
		if (stages[3]) desc.GS = { stages[3].data, stages[3].size };
		if (stages[4]) desc.PS = { stages[4].data, stages[4].size };
		desc.NumRenderTargets = numRenderTargets;
		for (UINT i = 0; i < 8; ++i)
			desc.RTVFormats[i] = i < numRenderTargets ? rtvFormats[i] : DXGI_FORMAT_UNKNOWN;
		DX12CustomShaderPipelineAssembler::SanitizeBlendStateForRenderTargets(desc);
		desc.DSVFormat = dsvFormat;
		DX12CustomShaderPipelineAssembler::ApplyStandaloneDepthStencil(spec, dsvFormat, desc.DepthStencilState);

		DX12ReflectedStreamOutput reflectedSo;
		if (layout.allowStreamOutput) {
			const DX12CustomShaderBytecode &soStage =
				stages[3] ? stages[3] : (stages[2] ? stages[2] : stages[0]);
			const bool noRaster = spec.streamOutputRasterizedStream.has_value() ?
				(*spec.streamOutputRasterizedStream == D3D12_SO_NO_RASTERIZED_STREAM) : !stages[4];
			if (DX12CustomShaderCompile::ReflectStreamOutput(
					soStage.data, soStage.size, spec.streamOutputDecl, noRaster, reflectedSo,
					spec.streamOutputStrideCount ? spec.streamOutputStrides.data() : nullptr,
					spec.streamOutputStrideCount, spec.streamOutputRasterizedStream)) {
				desc.StreamOutput = reflectedSo.Desc();
				if (noRaster) {
					desc.PS = {};
					desc.NumRenderTargets = 0;
					for (UINT i = 0; i < 8; ++i)
						desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
					desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
					desc.DepthStencilState.DepthEnable = FALSE;
					desc.DepthStencilState.StencilEnable = FALSE;
				}
			}
		}

		ID3D12PipelineState *pipeline = nullptr;
		const HRESULT hr = device->CreateGraphicsPipelineState(
			&desc, IID_PPV_ARGS(&pipeline));
		if (FAILED(hr) || !pipeline) {
			if (ownsRoot && activeRoot)
				activeRoot->Release();
			return {};
		}
		Pipeline entry{ pipeline, activeRoot, ownsRoot, std::move(layout), floatTextures1D, std::move(bufferSrvs) };
		set->pipelines.emplace(std::move(key), entry);
		return entry;
	}

	static std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> TakePipelines(ID3D12Device *device)
	{
		std::lock_guard lock(Mutex());
		std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> retired;
		const auto it = DeviceSets().find(device);
		if (it != DeviceSets().end()) {
			auto &pipelines = it->second->pipelines;
			retired.reserve(pipelines.size());
			for (const auto &entry : pipelines) {
				retired.emplace_back().Attach(entry.second.state);
				if (entry.second.ownsRootSignature && entry.second.rootSignature)
					entry.second.rootSignature->Release();
			}
			pipelines.clear();
		}
		return retired;
	}

	// Releases all device caches at shutdown.
	static void ClearAll()
	{
		std::lock_guard<std::mutex> lock(Mutex());
		for (auto &entry : DeviceSets()) {
			delete entry.second;
		}
		DeviceSets().clear();
	}

private:
	// Unbound Texture1D<float> declarations need a correctly dimensioned null SRV.
	// Keep the reflected register layout with the same VS/PS bytecode as the PSO.
	static void CollectFloatTextures1D(const DX12CustomShaderBytecode &shader, int configured, IniTextureSlots &slots)
	{
		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
		D3D12_SHADER_DESC desc{};
		if (FAILED(DX12CustomShaderCompile::Reflect(shader.data, shader.size, &reflection)) || FAILED(reflection->GetDesc(&desc))) {
			// Stripped stages may omit reflection. Preserve their configured binding.
			if (configured >= 0 && static_cast<size_t>(configured) < slots.size())
				slots.set(configured);
			return;
		}
		for (UINT i = 0; i < desc.BoundResources; ++i) {
			D3D12_SHADER_INPUT_BIND_DESC binding{};
			if (FAILED(reflection->GetResourceBindingDesc(i, &binding)) || binding.Space ||
				binding.Type != D3D_SIT_TEXTURE || binding.Dimension != D3D_SRV_DIMENSION_TEXTURE1D ||
				binding.ReturnType != D3D_RETURN_TYPE_FLOAT || binding.BindPoint >= slots.size())
				continue;
			const UINT count = (std::min)(binding.BindCount, static_cast<UINT>(slots.size()) - binding.BindPoint);
			for (UINT item = 0; item < count; ++item)
				slots.set(binding.BindPoint + item);
		}
	}

	static void CollectBufferSrvs(const DX12CustomShaderBytecode &shader, std::vector<ReflectedBufferSrvSlot> &out)
	{
		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
		D3D12_SHADER_DESC desc{};
		if (FAILED(DX12CustomShaderCompile::Reflect(shader.data, shader.size, &reflection)) ||
			FAILED(reflection->GetDesc(&desc)))
			return;
		constexpr UINT kMaxSlots = DX12CustomShaderPipelineAssembler::kTableRegisterCount;
		for (UINT i = 0; i < desc.BoundResources; ++i) {
			D3D12_SHADER_INPUT_BIND_DESC b{};
			if (FAILED(reflection->GetResourceBindingDesc(i, &b)) || b.Space != 0 || b.BindPoint >= kMaxSlots)
				continue;
			uint8_t kind = 0;
			uint32_t stride = 0;
			uint8_t retType = static_cast<uint8_t>(b.ReturnType);
			uint8_t comps = static_cast<uint8_t>(((b.uFlags >> 2) & 0x3u) + 1u);
			if (b.Type == D3D_SIT_BYTEADDRESS) {
				kind = 3;
				stride = 4;
			} else if (b.Type == D3D_SIT_STRUCTURED) {
				kind = 2;
				stride = b.NumSamples ? b.NumSamples : 4u;
			} else if (b.Type == D3D_SIT_TEXTURE &&
				(b.Dimension == D3D_SRV_DIMENSION_BUFFER || b.Dimension == D3D_SRV_DIMENSION_BUFFEREX)) {
				kind = 1;
			} else {
				continue;
			}
			const UINT count = b.BindCount ? (std::min)(b.BindCount, kMaxSlots - b.BindPoint) : 1u;
			for (UINT item = 0; item < count; ++item) {
				const uint8_t reg = static_cast<uint8_t>(b.BindPoint + item);
				const auto existing = std::find_if(out.begin(), out.end(),
					[reg](const ReflectedBufferSrvSlot &e) { return e.slot == reg; });
				if (existing == out.end()) {
					out.push_back(ReflectedBufferSrvSlot{ reg, kind, retType, comps, stride });
				}
			}
		}
	}

	static void ReflectStageBindings(const DX12CustomShaderBytecode &shader, DX12StandaloneRootLayout &layout,
		bool reserveRootConstantsB0 = false)
	{
		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
		D3D12_SHADER_DESC desc{};
		if (FAILED(DX12CustomShaderCompile::Reflect(shader.data, shader.size, &reflection)) ||
			FAILED(reflection->GetDesc(&desc)))
			return;
		for (UINT i = 0; i < desc.BoundResources; ++i) {
			D3D12_SHADER_INPUT_BIND_DESC b{};
			if (FAILED(reflection->GetResourceBindingDesc(i, &b)))
				continue;
			const UINT count = b.BindCount ? b.BindCount : 1u;
			if (b.Type == D3D_SIT_SAMPLER && b.Space == 0) {
				if (b.BindPoint < 16) {
					const UINT end = (std::min)(16u, b.BindPoint + count);
					layout.samplerCount = (std::max)(layout.samplerCount, end);
					for (UINT s = b.BindPoint; s < end; ++s) {
						layout.declaredSamplerMask |= (1u << s);
						if (b.uFlags & D3D_SIF_COMPARISON_SAMPLER)
							layout.comparisonSamplerMask |= (1u << s);
					}
				}
				continue;
			}
			D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			if (b.Type == D3D_SIT_CBUFFER)
				rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
			else if (b.Type == D3D_SIT_UAV_RWTYPED || b.Type == D3D_SIT_UAV_RWSTRUCTURED ||
				b.Type == D3D_SIT_UAV_RWBYTEADDRESS || b.Type == D3D_SIT_UAV_APPEND_STRUCTURED ||
				b.Type == D3D_SIT_UAV_CONSUME_STRUCTURED || b.Type == D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER)
				rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			if (b.Space == 0) {
				if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
					if (!reserveRootConstantsB0 || b.BindPoint > 0 || count > 1)
						layout.hasCbv = true;
				} else if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
					layout.hasUav = true;
				}
			} else {
				const bool dup = std::any_of(layout.extraRanges.begin(), layout.extraRanges.end(), [&](const auto &e) {
					return e.type == rangeType && e.space == b.Space &&
						e.baseRegister <= b.BindPoint && b.BindPoint + count <= e.baseRegister + e.count;
				});
				if (!dup && count <= 64) {
					layout.extraRanges.push_back({ rangeType, b.BindPoint, count, b.Space, 0 });
				}
			}
		}
	}

	class DeviceSet
	{
	public:
		ID3D12RootSignature *rootSignature = nullptr;
        ID3D12RootSignature *rootSignatureWithConstants = nullptr;
		std::unordered_map<PipelineKey, Pipeline, PipelineKeyHash> pipelines;

		~DeviceSet()
		{
			if (rootSignature)
				rootSignature->Release();
			if (rootSignatureWithConstants)
				rootSignatureWithConstants->Release();
			for (auto &pipeline : pipelines) {
				pipeline.second.state->Release();
				if (pipeline.second.ownsRootSignature && pipeline.second.rootSignature)
					pipeline.second.rootSignature->Release();
			}
		}
	};

	static DeviceSet *DeviceSetLocked(ID3D12Device *device)
	{
		DeviceSet *&slot = DeviceSets()[device];
		if (!slot)
			slot = new DeviceSet();
		return slot;
	}

	static ID3D12RootSignature *EnsureRootSignatureLocked(ID3D12Device *device)
	{
		DeviceSet *set = DeviceSetLocked(device);
		if (set->rootSignature)
			return set->rootSignature;
		ID3DBlob *signatureBlob = nullptr;
		ID3DBlob *errorBlob = nullptr;
		if (FAILED(DX12CustomShaderPipelineAssembler::SerializeRootSignature(
				&signatureBlob, &errorBlob)) ||
		    !signatureBlob) {
			if (errorBlob)
				errorBlob->Release();
			return nullptr;
		}
		const HRESULT hr = device->CreateRootSignature(
			0, signatureBlob->GetBufferPointer(), signatureBlob->GetBufferSize(),
			IID_PPV_ARGS(&set->rootSignature));
		signatureBlob->Release();
		if (errorBlob)
			errorBlob->Release();
		if (FAILED(hr))
			return nullptr;
		return set->rootSignature;
	}

	static ID3D12RootSignature *EnsureRootSignatureWithConstantsLocked(ID3D12Device *device)
	{
		DeviceSet *set = DeviceSetLocked(device);
		if (set->rootSignatureWithConstants)
			return set->rootSignatureWithConstants;
		ID3DBlob *signatureBlob = nullptr;
		ID3DBlob *errorBlob = nullptr;
		if (FAILED(DX12CustomShaderPipelineAssembler::SerializeRootSignatureWithConstants(
				&signatureBlob, &errorBlob)) ||
		    !signatureBlob) {
			if (errorBlob)
				errorBlob->Release();
			return nullptr;
		}
		const HRESULT hr = device->CreateRootSignature(
			0, signatureBlob->GetBufferPointer(), signatureBlob->GetBufferSize(),
			IID_PPV_ARGS(&set->rootSignatureWithConstants));
		signatureBlob->Release();
		if (errorBlob)
			errorBlob->Release();
		if (FAILED(hr))
			return nullptr;
		return set->rootSignatureWithConstants;
	}

	static std::wstring ResolveStageFile(
		const DX12CustomShaderElementSpec &spec, size_t stage)
	{
		if (stage >= DX12CustomShaderElementSpec::StageCount ||
		    !spec.hasStage[stage])
			return L"";
		return DX12CustomShaderCompile::ResolveStageFilePath(
			spec.stageFiles[stage], spec.sourceDir, L"");
	}

	static std::mutex &Mutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	static std::unordered_map<ID3D12Device *, DeviceSet *> &DeviceSets()
	{
		static std::unordered_map<ID3D12Device *, DeviceSet *> sets;
		return sets;
	}
};

// Shader-visible descriptor tables for custom element draws: slot i maps to
// shader register ti of the shared root signature's table parameter
// (DX12CustomShaderPipelineAssembler::kTableRegisterCount slots). The executor
// fills the configured IniParams slot and the element's named texture bindings.
//
// The table is assembled with CPU-side descriptor copies. Two reuse hazards
// shape the layout:
//  * cross-frame: the command channel selects a fence-retired slot shared
//    by the command allocator, descriptor heap and ini params upload buffer;
//  * intra-frame: every element of one present needs its own 128-slot
//    region (kMaxCustomElementsPerFrame regions per heap), because CPU
//    descriptor writes take effect before the GPU executes any draw of the
//    list and a shared region would make every element read the last one's
//    descriptors.
// The 1x1 black default texture and its SRV live in a separate CPU-only
// heap so one source serves every region of every rotation slot.
class DX12CustomShaderTableHeap
{
public:
	static constexpr UINT kHeapSlots = DX12IniParamsTexture::kUploadSlots;

	static DX12CustomShaderTableHeap *ForDevice(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		DX12CustomShaderTableHeap *&slot = Instances()[device];
		if (!slot)
			slot = new DX12CustomShaderTableHeap(device);
		return slot;
	}

	static void ClearAll()
	{
		std::lock_guard<std::mutex> lock(Mutex());
		for (auto &entry : Instances()) {
			entry.second->ReleaseResources();
			delete entry.second;
		}
		Instances().clear();
	}

	// Selects the rotation slot for this present and resets the per-element
	// region cursor. All subsequent calls operate on the region acquired by
	// AcquireElementRegion.
	bool BeginPresent(UINT slot)
	{
		if (slot >= kHeapSlots)
			return false;
		mActiveSlot = slot;
		mElementCursor = 0;
		mCurrentRegion = 0;
		return EnsureHeap();
	}

	// Advances to the next per-element table region ordinal. Elements within
	// kMaxCustomElementsPerFrame use the preallocated fixed table heap; elements
	// beyond that spill cleanly to dynamically allocated shader-visible tables.
	bool AcquireElementRegion(UINT *elementIndexOut)
	{
		if (elementIndexOut)
			*elementIndexOut = mElementCursor;
		mCurrentRegion = mElementCursor++;
		return true;
	}

	bool EnsureHeap()
	{
		if (mHeapReady.load(std::memory_order_acquire))
			return true;
		std::lock_guard<std::mutex> lock(mHeapMutex);
		if (mHeapReady.load(std::memory_order_relaxed))
			return true;
		// CPU-only heap holding the default-texture SRV: the copy source for
		// every rotation slot (a source in a shader-visible heap would be
		// legal, but keeping it CPU-only avoids any doubt about which heap a
		// copy reads while the GPU uses the sibling slots).
		D3D12_DESCRIPTOR_HEAP_DESC defaultHeapDesc = {};
		defaultHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		defaultHeapDesc.NumDescriptors = 2;
		HRESULT hr = mDevice->CreateDescriptorHeap(
			&defaultHeapDesc, IID_PPV_ARGS(&mDefaultHeap));
		if (FAILED(hr) || !mDefaultHeap)
			return false;
		mDefaultSrv = mDefaultHeap->GetCPUDescriptorHandleForHeapStart();

		// A 1x1 black 2D texture backs every untouched table slot. Custom UI
		// shaders sample their textures as Texture2D at arbitrary registers;
		// filling unused slots with the (1D) ini params SRV would hand the
		// GPU a mismatched descriptor type the moment a shader reads a slot
		// nobody bound - a device-removal hazard.
		D3D12_RESOURCE_DESC textureDesc = {};
		textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		textureDesc.Width = 1;
		textureDesc.Height = 1;
		textureDesc.DepthOrArraySize = 1;
		textureDesc.MipLevels = 1;
		textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		textureDesc.SampleDesc.Count = 1;
		D3D12_HEAP_PROPERTIES heapProperties = {};
		heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
		hr = mDevice->CreateCommittedResource(
			&heapProperties, D3D12_HEAP_FLAG_NONE, &textureDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
			nullptr, IID_PPV_ARGS(&mDefaultTexture));
		if (FAILED(hr) || !mDefaultTexture) {
			ReleaseResources();
			return false;
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		mDevice->CreateShaderResourceView(mDefaultTexture, &srvDesc, mDefaultSrv);
		auto null1D = mDefaultSrv;
		null1D.ptr += mDevice->GetDescriptorHandleIncrementSize(defaultHeapDesc.Type);
		D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
		nullDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
		nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		nullDesc.Texture1D.MipLevels = 1;
		mDevice->CreateShaderResourceView(nullptr, &nullDesc, null1D);

		D3D12_DESCRIPTOR_HEAP_DESC desc = {};
		desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		desc.NumDescriptors = DX12CustomShaderPipelineAssembler::kTableRegisterCount *
			DX12CustomShaderRegisters::kMaxCustomElementsPerFrame;
		desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		for (UINT slot = 0; slot < kHeapSlots; ++slot) {
			hr = mDevice->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&mHeaps[slot]));
			if (FAILED(hr) || !mHeaps[slot]) {
				ReleaseResources();
				return false;
			}
			mGpuStart[slot] = mHeaps[slot]->GetGPUDescriptorHandleForHeapStart();
			mCpuStart[slot] = mHeaps[slot]->GetCPUDescriptorHandleForHeapStart();
		}
		D3D12_DESCRIPTOR_HEAP_DESC nullRtvHeapDesc = {};
		nullRtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		nullRtvHeapDesc.NumDescriptors = 1;
		hr = mDevice->CreateDescriptorHeap(&nullRtvHeapDesc, IID_PPV_ARGS(&mNullRtvHeap));
		if (FAILED(hr) || !mNullRtvHeap) {
			ReleaseResources();
			return false;
		}
		mNullRtv = mNullRtvHeap->GetCPUDescriptorHandleForHeapStart();
		D3D12_RENDER_TARGET_VIEW_DESC nullRtvDesc = {};
		nullRtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		nullRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
		mDevice->CreateRenderTargetView(nullptr, &nullRtvDesc, mNullRtv);

		mIncrement = mDevice->GetDescriptorHandleIncrementSize(
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		mHeapReady.store(true, std::memory_order_release);
		return true;
	}

	// Prepare the entire table in one descriptor copy. Inactive 1D float
	// declarations read as zero, while ordinary UI texture slots use the black 2D view.
	void FillTableAt(D3D12_CPU_DESCRIPTOR_HANDLE cpuStart,
		const DX12CustomShaderPipelineCache::IniTextureSlots &floatTextures1D, int configured,
		D3D12_CPU_DESCRIPTOR_HANDLE iniParamsSrv)
	{
		if (!EnsureHeap() || !mDefaultSrv.ptr || !cpuStart.ptr)
			return;
		constexpr UINT kSlots = DX12CustomShaderPipelineAssembler::kTableRegisterCount;
		D3D12_CPU_DESCRIPTOR_HANDLE sources[kSlots];
		const D3D12_CPU_DESCRIPTOR_HANDLE null1D{mDefaultSrv.ptr + mIncrement};
		for (UINT slot = 0; slot < kSlots; ++slot)
			sources[slot] = floatTextures1D.test(slot) ? null1D : mDefaultSrv;
		if (iniParamsSrv.ptr && configured >= 0 && static_cast<UINT>(configured) < kSlots)
			sources[configured] = iniParamsSrv;
		mDevice->CopyDescriptors(1, &cpuStart, &kSlots, kSlots, sources, nullptr,
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	}

	void FillDefault(const DX12CustomShaderPipelineCache::IniTextureSlots &floatTextures1D, int configured,
		D3D12_CPU_DESCRIPTOR_HANDLE iniParamsSrv)
	{
		if (!EnsureHeap() || !mDefaultSrv.ptr)
			return;
		FillTableAt(RegionCpuStart(), floatTextures1D, configured, iniParamsSrv);
	}

	void CopySrv(UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE source)
	{
		if (!EnsureHeap() || !source.ptr ||
		    slot >= DX12CustomShaderPipelineAssembler::kTableRegisterCount)
			return;
		D3D12_CPU_DESCRIPTOR_HANDLE destination = RegionCpuStart();
		destination.ptr += static_cast<UINT64>(slot) * mIncrement;
		mDevice->CopyDescriptorsSimple(1, destination, source,
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	}

	ID3D12DescriptorHeap *Heap() const
	{
		return mHeaps[mActiveSlot];
	}

	D3D12_CPU_DESCRIPTOR_HANDLE Default2DSrv()
	{
		return EnsureHeap() ? mDefaultSrv : D3D12_CPU_DESCRIPTOR_HANDLE{};
	}

	D3D12_CPU_DESCRIPTOR_HANDLE NullRtvHandle()
	{
		return EnsureHeap() ? mNullRtv : D3D12_CPU_DESCRIPTOR_HANDLE{};
	}

	// GPU handle of the current element region's table base.
	D3D12_GPU_DESCRIPTOR_HANDLE GpuStart() const
	{
		D3D12_GPU_DESCRIPTOR_HANDLE handle = mGpuStart[mActiveSlot];
		handle.ptr += static_cast<UINT64>(mCurrentRegion) *
			DX12CustomShaderPipelineAssembler::kTableRegisterCount *
			mIncrement;
		return handle;
	}

private:
	explicit DX12CustomShaderTableHeap(ID3D12Device *device)
		: mDevice(device)
	{
	}

	~DX12CustomShaderTableHeap()
	{
		ReleaseResources();
	}

	void ReleaseResources()
	{
		for (UINT slot = 0; slot < kHeapSlots; ++slot) {
			if (mHeaps[slot]) {
				mHeaps[slot]->Release();
				mHeaps[slot] = nullptr;
			}
			mGpuStart[slot] = {};
			mCpuStart[slot] = {};
		}
		if (mDefaultHeap) {
			mDefaultHeap->Release();
			mDefaultHeap = nullptr;
		}
		if (mDefaultTexture) {
			mDefaultTexture->Release();
			mDefaultTexture = nullptr;
		}
		if (mNullRtvHeap) {
			mNullRtvHeap->Release();
			mNullRtvHeap = nullptr;
		}
		mNullRtv = {};
		mDefaultSrv = {};
		mHeapReady.store(false, std::memory_order_release);
	}

	static std::mutex &Mutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	static std::unordered_map<ID3D12Device *, DX12CustomShaderTableHeap *> &Instances()
	{
		static std::unordered_map<ID3D12Device *, DX12CustomShaderTableHeap *> instances;
		return instances;
	}

	ID3D12Device *mDevice = nullptr;
	std::mutex mHeapMutex;
	std::atomic<bool> mHeapReady{false};
	ID3D12DescriptorHeap *mHeaps[kHeapSlots] = {};
	D3D12_GPU_DESCRIPTOR_HANDLE mGpuStart[kHeapSlots] = {};
	D3D12_CPU_DESCRIPTOR_HANDLE mCpuStart[kHeapSlots] = {};
	ID3D12DescriptorHeap *mDefaultHeap = nullptr;
	ID3D12DescriptorHeap *mNullRtvHeap = nullptr;
	ID3D12Resource *mDefaultTexture = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE mDefaultSrv = {};
	D3D12_CPU_DESCRIPTOR_HANDLE mNullRtv = {};
	UINT mActiveSlot = 0;
	UINT mElementCursor = 0;
	UINT mCurrentRegion = 0;
	UINT mIncrement = 0;

	// CPU handle of the current element region's table base.
	D3D12_CPU_DESCRIPTOR_HANDLE RegionCpuStart() const
	{
		D3D12_CPU_DESCRIPTOR_HANDLE handle = mCpuStart[mActiveSlot];
		handle.ptr += static_cast<UINT64>(mCurrentRegion) *
			DX12CustomShaderPipelineAssembler::kTableRegisterCount *
			mIncrement;
		return handle;
	}
};

// Lazily create the render target view for each swap-chain back buffer.
// The buffer index selects the descriptor slot directly. Indices outside the
// slot array are rejected.
class DX12CustomShaderSurfaceCache
{
public:
	// RTV and PSO formats must be the typed view of a possibly typeless
	// back buffer format; returns DXGI_FORMAT_UNKNOWN when unsupported.
	static DXGI_FORMAT MakeTypedRtvFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
		default:
			return format;
		}
	}
	static DX12CustomShaderSurfaceCache *ForDevice(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		DX12CustomShaderSurfaceCache *&slot = Instances()[device];
		if (!slot)
			slot = new DX12CustomShaderSurfaceCache(device);
		return slot;
	}

	static void ClearAll()
	{
		std::lock_guard<std::mutex> lock(Mutex());
		for (auto &entry : Instances()) {
			entry.second->ReleaseResources();
			delete entry.second;
		}
		Instances().clear();
	}

	// Called before ResizeBuffers and before the wrapper releases its native
	// swap chain. Drop every owned reference, including the cached QI result:
	// retaining IDXGISwapChain3 keeps the old flip chain attached to its HWND
	// and prevents frame generation from creating the replacement chain.
	static void InvalidateChain(IDXGISwapChain *swapChain)
	{
		std::lock_guard<std::mutex> lock(Mutex());
		for (auto &entry : Instances()) {
			std::lock_guard<std::mutex> chainLock(entry.second->mLock);
			if (entry.second->mChain == swapChain ||
			    entry.second->mChain3Owner == swapChain) {
				entry.second->ReleaseChainResources();
			}
		}
	}

	// Returns true with the RTV handle/format/size of the current back
	// buffer when it could be resolved (or refreshed).
	//
	// A flip-model chain rotates the back-buffer index every present, so the
	// view for a given index stays valid for the life of the chain: each of the
	// kRtvSlots descriptors is built once and then only compared against. That
	// matters because the old shape rebuilt the view whenever the *index*
	// changed, i.e. on every frame - two GetBuffer calls, a
	// CreateRenderTargetView and a QueryInterface per frame, for a view whose
	// contents never actually changed.
	bool EnsureBackBufferView(
		IDXGISwapChain *swapChain,
		D3D12_CPU_DESCRIPTOR_HANDLE *rtvOut,
		DXGI_FORMAT *formatOut,
		UINT *widthOut,
		UINT *heightOut,
		ID3D12Resource **backBufferOut = nullptr)
	{
		if (!rtvOut || !formatOut || !widthOut || !heightOut)
			return false;
		if (!swapChain || !mRtvCpuStart.ptr)
			return false;
		// The mod [Present] overlay and the overlay text both resolve the view
		// in the same frame, and a resize may invalidate it from a different
		// thread; the cache key and the descriptor slot it guards must never be
		// updated concurrently.
		std::lock_guard<std::mutex> cacheLock(mLock);

		if (!mSwapChain3 || mChain3Owner != swapChain) {
			// A device can present more than one chain. Retire the old buffers
			// before replacing either the chain key or its cached interface.
			ReleaseChainResources();
			if (FAILED(swapChain->QueryInterface(IID_PPV_ARGS(&mSwapChain3))) ||
			    !mSwapChain3)
				return false;
			mChain3Owner = swapChain;
		}

		const UINT bufferIndex = mSwapChain3->GetCurrentBackBufferIndex();
		if (bufferIndex >= kRtvSlots)
			return false;
		if (mChain != swapChain || mValidMask == 0) {
			mValidMask = 0;
			mChain = swapChain;
		} else if (mValidMask & (1u << bufferIndex)) {
			// Steady state: the slot was built for this chain and index, so
			// only the rotation bookkeeping changes.
			mBufferIndex = bufferIndex;
			*rtvOut = mRtvHandles[bufferIndex];
			*formatOut = mFormat;
			*widthOut = mWidth;
			*heightOut = mHeight;
			if (backBufferOut)
				*backBufferOut = AcquireCachedBackBuffer(bufferIndex);
			return true;
		}

		ID3D12Resource *backBuffer = nullptr;
		HRESULT hr = swapChain->GetBuffer(bufferIndex, IID_PPV_ARGS(&backBuffer));
		if (FAILED(hr) || !backBuffer)
			return false;
		D3D12_RESOURCE_DESC desc = backBuffer->GetDesc();
		if (desc.Width == 0 || desc.Height == 0) {
			backBuffer->Release();
			return false;
		}
		// Typeless back buffers need a typed view format for the RTV and the
		// matching PSO RTV format.
		const DXGI_FORMAT typedFormat = MakeTypedRtvFormat(desc.Format);
		if (typedFormat == DXGI_FORMAT_UNKNOWN) {
			backBuffer->Release();
			return false;
		}

		// A format change means every cached view is stale, not just this one.
		if (mValidMask && mFormat != typedFormat) {
			mValidMask = 0;
			ReleaseCachedBackBuffers();
		}

		D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		rtvDesc.Format = typedFormat;
		rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
		D3D12_CPU_DESCRIPTOR_HANDLE slot = mRtvCpuStart;
		slot.ptr += static_cast<UINT64>(bufferIndex) * mRtvIncrement;
		mDevice->CreateRenderTargetView(backBuffer, &rtvDesc, slot);

		// The resource stays referenced for as long as its view does. Without
		// this the steady-state path would have to call GetBuffer on every
		// frame just to hand the caller something to barrier.
		mBackBuffers[bufferIndex] = backBuffer;
		mRtvHandles[bufferIndex] = slot;
		mValidMask |= 1u << bufferIndex;
		mFormat = typedFormat;
		mWidth = static_cast<UINT>(desc.Width);
		mHeight = static_cast<UINT>(desc.Height);
		mBufferIndex = bufferIndex;

		*rtvOut = slot;
		*formatOut = mFormat;
		*widthOut = mWidth;
		*heightOut = mHeight;
		if (backBufferOut)
			*backBufferOut = AcquireCachedBackBuffer(bufferIndex);
		return mRtvHandle().ptr != 0;
	}

private:
	static constexpr UINT kRtvSlots = 8;

	// Hands the caller its own reference to a cached back buffer. Callers
	// Release() it, which keeps their existing ownership discipline intact.
	ID3D12Resource *AcquireCachedBackBuffer(UINT bufferIndex)
	{
		if (!mBackBuffers[bufferIndex])
			return nullptr;
		mBackBuffers[bufferIndex]->AddRef();
		return mBackBuffers[bufferIndex];
	}

	void ReleaseCachedBackBuffers()
	{
		for (ID3D12Resource *&resource : mBackBuffers) {
			if (resource) {
				resource->Release();
				resource = nullptr;
			}
		}
	}

	D3D12_CPU_DESCRIPTOR_HANDLE mRtvHandle() const
	{
		return (mValidMask && mBufferIndex < kRtvSlots)
			? mRtvHandles[mBufferIndex]
			: D3D12_CPU_DESCRIPTOR_HANDLE{};
	}

	explicit DX12CustomShaderSurfaceCache(ID3D12Device *device)
		: mDevice(device)
	{
		D3D12_DESCRIPTOR_HEAP_DESC desc = {};
		desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		desc.NumDescriptors = kRtvSlots;
		if (SUCCEEDED(mDevice->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&mHeap))))
			mRtvCpuStart = mHeap->GetCPUDescriptorHandleForHeapStart();
		mRtvIncrement = mDevice->GetDescriptorHandleIncrementSize(
			D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	}

	~DX12CustomShaderSurfaceCache()
	{
		ReleaseResources();
	}

	// Caller holds mLock (or has exclusive ownership during destruction).
	void ReleaseChainResources()
	{
		ReleaseCachedBackBuffers();
		mValidMask = 0;
		mChain = nullptr;
		mChain3Owner = nullptr;
		if (mSwapChain3) {
			mSwapChain3->Release();
			mSwapChain3 = nullptr;
		}
		mBufferIndex = 0;
		mFormat = DXGI_FORMAT_UNKNOWN;
		mWidth = mHeight = 0;
		for (D3D12_CPU_DESCRIPTOR_HANDLE &handle : mRtvHandles)
			handle = {};
	}

	void ReleaseResources()
	{
		ReleaseChainResources();
		if (mHeap) {
			mHeap->Release();
			mHeap = nullptr;
		}
	}

	static std::mutex &Mutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	static std::unordered_map<ID3D12Device *, DX12CustomShaderSurfaceCache *> &Instances()
	{
		static std::unordered_map<ID3D12Device *, DX12CustomShaderSurfaceCache *> instances;
		return instances;
	}

	ID3D12Device *mDevice = nullptr;
	ID3D12DescriptorHeap *mHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE mRtvCpuStart = {};
	UINT mRtvIncrement = 0;
	IDXGISwapChain *mChain = nullptr;
	UINT mBufferIndex = 0;
	DXGI_FORMAT mFormat = DXGI_FORMAT_UNKNOWN;
	UINT mWidth = 0;
	UINT mHeight = 0;
	// One entry per back-buffer index, built once and then only compared
	// against. mValidMask says which entries of the current chain are built;
	// mBackBuffers holds the reference each built view needs to stay alive, so
	// the steady-state path never has to call GetBuffer again.
	D3D12_CPU_DESCRIPTOR_HANDLE mRtvHandles[kRtvSlots] = {};
	ID3D12Resource *mBackBuffers[kRtvSlots] = {};
	UINT mValidMask = 0;
	// Cached so the per-frame path never pays a QueryInterface. mChain3Owner
	// pins it to the chain it was queried from.
	IDXGISwapChain3 *mSwapChain3 = nullptr;
	IDXGISwapChain *mChain3Owner = nullptr;
	// Guards the cache key, the metrics and the descriptor slot it describes.
	std::mutex mLock;
};

// Internal direct-queue submission channel for the [Present] custom element
// overlay. The DX11 runtime replays [Present] element draws at Present time,
// after the game's rendering; on DX12 the game's lists are already closed by
// then, so the replay records onto this mod-owned allocator/list pair and is
// submitted on the game's direct queue right before the original Present
// call. Two slots rotate so an allocator is only Reset after its previous
// submission completed (tracked by the fence).
class DX12PresentOverlayChannel
{
public:
	static DX12PresentOverlayChannel *ForDevice(ID3D12Device *device)
	{
		if (!device)
			return nullptr;
		std::lock_guard<std::mutex> lock(Mutex());
		DX12PresentOverlayChannel *&slot = Instances()[device];
		if (!slot)
			slot = new DX12PresentOverlayChannel(device);
		return slot && slot->Valid() ? slot : nullptr;
	}

	static void ClearAll()
	{
		std::lock_guard<std::mutex> lock(Mutex());
		for (auto &entry : Instances()) {
			delete entry.second;
		}
		Instances().clear();
	}

	static bool AllRetired()
	{
		std::lock_guard lock(Mutex());
		for (const auto &entry : Instances()) {
			auto *channel = entry.second;
			if (channel->mFence && channel->mFence->GetCompletedValue() < channel->mNextFenceValue - 1)
				return false;
		}
		return true;
	}

	static std::mutex &ComposeMutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	// Accessed under ComposeMutex. Keep the buffer behind each GPU address alive until
	// all submissions of this generation retire, including across a configuration reload.
	struct InputBuffer {
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		std::shared_ptr<const std::vector<unsigned char>> immutableCpuBytes;
		D3D12_INDEX_BUFFER_VIEW index{};
		D3D12_VERTEX_BUFFER_VIEW vertex{};
		std::wstring argumentSource;
		UINT64 argumentBytes = 0;
		UINT64 lastDrawOffset = UINT64_MAX;
		D3D12_DRAW_ARGUMENTS drawArguments{};
		UINT64 lastIndexedOffset = UINT64_MAX;
		D3D12_DRAW_INDEXED_ARGUMENTS indexedArguments{};
	};
	InputBuffer &ResolveInputBuffer(const std::wstring &name);
	struct IndirectDraw {
		ID3D12CommandSignature *signature = nullptr;
		ID3D12Resource *arguments = nullptr;
		UINT64 argumentOffset = 0;
		D3D12_RESOURCE_STATES gpuRestoreState = D3D12_RESOURCE_STATE_GENERIC_READ;
		bool needsStateTransition = false;
		bool hasWork = true;
	};
	bool PrepareIndirectDraw(const std::wstring &name, UINT offset, bool indexed, UINT availableIndices, bool inspectWork, IndirectDraw &draw);
	UINT BindVertexBuffers(ID3D12GraphicsCommandList *list,
		const std::vector<std::pair<UINT, std::wstring>> &bindings, UINT &previousSlots);

	// Called under ComposeMutex. The channel's fence orders submissions even when
	// the swap chain changes queues. Later frames cannot delay an older batch.
	static bool RetireModBindings(bool reload)
	{
		std::lock_guard lock(Mutex());
		bool pending = false;
		for (const auto &[device, channel] : Instances()) {
			if (!channel || !channel->mFence)
				continue;
			const UINT64 completed = channel->mFence->GetCompletedValue();
			auto &retired = channel->mRetiredBindings;
			std::erase_if(retired, [completed](const RetiredBindings &batch) {
				return batch.fenceValue <= completed;
			});
			if (reload) {
				RetiredBindings old;
				old.fenceValue = channel->mNextFenceValue - 1;
				old.inputs.swap(channel->mInputBuffers);
				old.pipelines = DX12CustomShaderPipelineCache::TakePipelines(device);
				if (old.fenceValue > completed && (!old.inputs.empty() || !old.pipelines.empty()))
					retired.push_back(std::move(old));
			}
			pending |= !retired.empty();
		}
		return pending;
	}

	UINT RecordingSlot() const { return mCursor; }
	void RetainTexture(ID3D12Resource *resource) { mSlots[mCursor].textures.emplace_back(resource); }
	void RetainObject(IUnknown *object) { if (object) mSlots[mCursor].objects.emplace_back(object); }

	bool Valid() const
	{
		return mFence && mSlots[0].allocator && mSlots[0].list &&
			mSlots[1].allocator && mSlots[1].list;
	}

	// BeginRecord() hands out a list but Submit() closes whichever slot the
	// cursor points at, so the pair is only correct while no other thread can
	// record in between. Hold one of these across the whole recording; the
	// mod [Present] overlay and the hunting text overlay share this channel.
	// A null channel is accepted so callers can declare the scope before they
	// know whether the channel resolved.
	class RecordScope
	{
	public:
		explicit RecordScope(DX12PresentOverlayChannel *channel)
			: mChannel(channel)
		{
			if (mChannel)
				mChannel->mRecordLock.lock();
		}

		~RecordScope()
		{
			if (mChannel)
				mChannel->mRecordLock.unlock();
		}

		RecordScope(const RecordScope &) = delete;
		RecordScope &operator=(const RecordScope &) = delete;

	private:
		DX12PresentOverlayChannel *mChannel;
	};

	// Why the last BeginRecord() returned nullptr; for the callers' existing
	// diagnostic lines.
	const char *LastFailure() const
	{
		return mLastFailure;
	}

	// HUD work can grow past the mod slots because it owns its descriptors and
	// vertex uploads. Mod recording stays within its paired descriptor/upload slots.
	ID3D12GraphicsCommandList *BeginRecord(bool required)
	{
		if (mFaulted)
			return nullptr;
		const UINT64 completed = mFence->GetCompletedValue();
		if (completed == UINT64_MAX) {
			mLastFailure = "device_removed";
			return nullptr;
		}
		const UINT slotLimit = required ? kModSlots : kSlots;
		const UINT available = (std::min)(mSlotCount, slotLimit);
		const UINT next = (mCursor + 1) % available;
		mCursor = next;
		for (UINT i = 0; i < available; ++i) {
			const UINT index = (next + i) % available;
			if (mSlots[index].submittedFenceValue <= completed) {
				mCursor = index;
				break;
			}
		}
		if (mSlots[mCursor].submittedFenceValue > completed &&
			mSlotCount < slotLimit && CreateSlot(mSlots[mSlotCount]))
			mCursor = mSlotCount++;

		Slot &slot = mSlots[mCursor];
		if (slot.submittedFenceValue > completed) {
			mLastFailure = "slot_in_flight";
			if (!required)
				return nullptr;
			HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!event)
				return nullptr;
			const bool retired = SUCCEEDED(mFence->SetEventOnCompletion(slot.submittedFenceValue, event)) &&
				WaitForSingleObject(event, kSlotWaitMs) == WAIT_OBJECT_0;
			CloseHandle(event);
			if (!retired)
				return nullptr;
		}
		if (FAILED(slot.allocator->Reset())) {
			mLastFailure = "allocator_reset_failed";
			return nullptr;
		}
		if (FAILED(slot.list->Reset(slot.allocator, nullptr))) {
			mLastFailure = "list_reset_failed";
			return nullptr;
		}
		slot.textures.clear(); // The previous submission using this descriptor region has retired.
		slot.objects.clear();
		mLastFailure = "none";
		return slot.list;
	}

	// Closes the recording list, submits it on the game queue and signals the
	// fence so the slot can be reused once this execution completes.
	bool Submit(ID3D12CommandQueue *queue)
	{
		if (!queue) {
			mLastFailure = "null_queue";
			return false;
		}
		Slot &slot = mSlots[mCursor];
		if (FAILED(slot.list->Close())) {
			mLastFailure = "list_close_failed";
			return false;
		}
		if (mQueue && mQueue != queue && FAILED(queue->Wait(mFence, mNextFenceValue - 1))) {
			mLastFailure = "queue_handoff_failed";
			return false;
		}
		if (queue != mQueue) {
			queue->AddRef();
			if (mQueue)
				mQueue->Release();
			mQueue = queue;
		}
		ID3D12CommandList *lists[] = { slot.list };
		DX12UploadChannelWaitOnQueue(queue);
		queue->ExecuteCommandLists(1, lists);
		const UINT64 fenceValue = mNextFenceValue++;
		if (FAILED(queue->Signal(mFence, fenceValue))) {
			mFaulted = true;
			mLastFailure = "queue_signal_failed";
			return false;
		}
		slot.submittedFenceValue = fenceValue;
		mLastFailure = "none";
		return true;
	}

	bool WaitForLastSubmit()
	{
		if (!mFence)
			return false;
		const UINT64 target = mSlots[mCursor].submittedFenceValue;
		if (!target || mFence->GetCompletedValue() >= target)
			return true;
		HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!event)
			return false;
		const bool ok = SUCCEEDED(mFence->SetEventOnCompletion(target, event)) &&
			WaitForSingleObject(event, kSlotWaitMs) == WAIT_OBJECT_0;
		CloseHandle(event);
		return ok;
	}

private:
	static constexpr UINT kModSlots = DX12CustomShaderTableHeap::kHeapSlots;
	static constexpr UINT kSlots = 2 * kModSlots;
	static constexpr DWORD kSlotWaitMs = 2000;

	struct Slot
	{
		ID3D12CommandAllocator *allocator = nullptr;
		ID3D12GraphicsCommandList *list = nullptr;
		UINT64 submittedFenceValue = 0;
		std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> textures;
		std::vector<Microsoft::WRL::ComPtr<IUnknown>> objects;
	};

	bool CreateSlot(Slot &slot)
	{
		if (!slot.allocator && FAILED(mDevice->CreateCommandAllocator(
			D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))))
			return false;
		if (FAILED(mDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
			slot.allocator, nullptr, IID_PPV_ARGS(&slot.list))))
			return false;
		if (SUCCEEDED(slot.list->Close()))
			return true;
		slot.list->Release();
		slot.list = nullptr;
		return false;
	}

	explicit DX12PresentOverlayChannel(ID3D12Device *device) : mDevice(device)
	{
		if (!device)
			return;
		mDevice->AddRef();
		if (!CreateSlot(mSlots[0]) || !CreateSlot(mSlots[1]))
			return;
		mSlotCount = 2;
		device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mFence));
	}

	~DX12PresentOverlayChannel()
	{
		if (mDevice)
			mDevice->Release();
		if (mQueue)
			mQueue->Release();
		for (Slot &slot : mSlots) {
			if (slot.list)
				slot.list->Release();
			if (slot.allocator)
				slot.allocator->Release();
		}
		if (mFence)
			mFence->Release();
	}

	static std::mutex &Mutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	static std::unordered_map<ID3D12Device *, DX12PresentOverlayChannel *> &Instances()
	{
		static std::unordered_map<ID3D12Device *, DX12PresentOverlayChannel *> instances;
		return instances;
	}

	ID3D12Device *mDevice = nullptr;
	UINT mSlotCount = 0;
	struct RetiredBindings
	{
		UINT64 fenceValue = 0;
		std::unordered_map<std::wstring, InputBuffer> inputs;
		std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> pipelines;
	};
	std::vector<RetiredBindings> mRetiredBindings;
	std::unordered_map<std::wstring, InputBuffer> mInputBuffers;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> mDrawSignature, mIndexedDrawSignature;
	Slot mSlots[kSlots];
	ID3D12CommandQueue *mQueue = nullptr;
	bool mFaulted = false;
	ID3D12Fence *mFence = nullptr;
	UINT64 mNextFenceValue = 1;
	UINT mCursor = 0;
	// Held across BeginRecord..Submit so a second recording thread cannot
	// close another thread's slot.
	std::mutex mRecordLock;
	const char *mLastFailure = "none";
};

} // namespace Bunny

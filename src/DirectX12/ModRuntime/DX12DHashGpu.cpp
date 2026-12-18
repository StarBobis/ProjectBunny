#include "DX12DHashGpu.h"

#include "../Core/DX12ModState.h"
#include "../Presentation/DX12WrapperRuntimeUtils.h"
#include "../Tracking/DX12CommandQueueExecution.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kDx12DHashShader[] = R"(
	Texture2D<float4> Source : register(t0);
	SamplerState LinearClamp : register(s0);
	RWStructuredBuffer<uint> Bits : register(u0);

	groupshared float SampleValue[72];
	groupshared uint HashBits[64];

	static const float4 ChannelWeights = float4(0.25f, 0.25f, 0.25f, 0.25f);

	uint Thermometer16(uint value)
	{
		return (1u << value) - 1u;
	}

	[numthreads(64, 1, 1)]
	void main(uint3 GroupThreadID : SV_GroupThreadID)
	{
		uint i = GroupThreadID.x;
		uint x = i & 7u;
		uint y = i >> 3u;

		float2 uv = float2(((float)x + 0.5f) / 9.0f, ((float)y + 0.5f) / 8.0f);
		float4 color = Source.SampleLevel(LinearClamp, uv, 0);
		SampleValue[i + y] = dot(color, ChannelWeights);

		if (i < 8u)
		{
			float2 uv_last = float2(8.5f / 9.0f, ((float)i + 0.5f) / 8.0f);
			float4 last = Source.SampleLevel(LinearClamp, uv_last, 0);
			SampleValue[i * 9u + 8u] = dot(last, ChannelWeights);
		}

		GroupMemoryBarrierWithGroupSync();

		uint sample_index = i + y;
		HashBits[i] = SampleValue[sample_index] > SampleValue[sample_index + 1u] ? 1u : 0u;

		GroupMemoryBarrierWithGroupSync();

		if (i == 0u)
		{
			uint hash_low = 0u;
			uint hash_high = 0u;

			[unroll]
			for (uint b = 0u; b < 32u; ++b)
			{
				hash_low |= HashBits[b] << b;
				hash_high |= HashBits[b + 32u] << b;
			}

			if ((hash_low | hash_high) == 0u)
			{
				float4 center = Source.SampleLevel(LinearClamp, float2(0.5f, 0.5f), 0);
				uint4 q = (uint4)floor(saturate(center) * 16.0f + 0.5f);
				uint r = Thermometer16(q.r);
				uint g = Thermometer16(q.g);
				uint b = Thermometer16(q.b);
				uint a = Thermometer16(q.a);
				hash_low = (b << 16u) | a;
				hash_high = (r << 16u) | g;
			}

			Bits[0] = hash_low;
			Bits[1] = hash_high;
		}
	}
)";

struct DHashDeviceContext
{
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	ComPtr<ID3D12Fence> fence;
	HANDLE fenceEvent = nullptr;
	UINT64 fenceValue = 0;

	ComPtr<ID3D12RootSignature> rootSignature;
	ComPtr<ID3D12PipelineState> pso;
	ComPtr<ID3D12DescriptorHeap> heap;
	UINT descriptorSize = 0;
	ComPtr<ID3D12Resource> outputBuffer;
	ComPtr<ID3D12Resource> readbackBuffer;

	~DHashDeviceContext()
	{
		if (fenceEvent) {
			CloseHandle(fenceEvent);
			fenceEvent = nullptr;
		}
	}

	bool Initialize(ID3D12Device *nativeDevice, ID3DBlob *csBlob)
	{
		if (!nativeDevice || !csBlob)
			return false;
		device = nativeDevice;

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))))
			return false;
		if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
			return false;
		if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
			return false;
		if (FAILED(list->Close()))
			return false;
		if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
			return false;
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!fenceEvent)
			return false;

		ComPtr<ID3DBlob> errBlob;

		D3D12_DESCRIPTOR_RANGE ranges[2]{};
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 1;
		ranges[0].BaseShaderRegister = 0;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 1;
		ranges[1].BaseShaderRegister = 0;
		ranges[1].OffsetInDescriptorsFromTableStart = 1;

		D3D12_ROOT_PARAMETER param{};
		param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		param.DescriptorTable.NumDescriptorRanges = 2;
		param.DescriptorTable.pDescriptorRanges = ranges;
		param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_STATIC_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
		sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.MaxAnisotropy = 1;
		sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		sampler.MinLOD = 0.0f;
		sampler.MaxLOD = 0.0f;
		sampler.ShaderRegister = 0;
		sampler.RegisterSpace = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.NumParameters = 1;
		rsDesc.pParameters = &param;
		rsDesc.NumStaticSamplers = 1;
		rsDesc.pStaticSamplers = &sampler;

		ComPtr<ID3DBlob> rsBlob;
		if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob)))
			return false;
		if (FAILED(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rootSignature))))
			return false;

		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = rootSignature.Get();
		psoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
		if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))))
			return false;

		D3D12_DESCRIPTOR_HEAP_DESC hd{};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		hd.NumDescriptors = 2;
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))))
			return false;
		descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		D3D12_HEAP_PROPERTIES defaultHeap{};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC outDesc{};
		outDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		outDesc.Width = 2 * sizeof(uint32_t);
		outDesc.Height = 1;
		outDesc.DepthOrArraySize = 1;
		outDesc.MipLevels = 1;
		outDesc.SampleDesc.Count = 1;
		outDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		outDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &outDesc,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&outputBuffer))))
			return false;

		D3D12_HEAP_PROPERTIES readbackHeap{};
		readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC rbDesc = outDesc;
		rbDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		if (FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readbackBuffer))))
			return false;

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 0;
		uavDesc.Buffer.NumElements = 2;
		uavDesc.Buffer.StructureByteStride = sizeof(uint32_t);
		D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = heap->GetCPUDescriptorHandleForHeapStart();
		uavCpu.ptr += descriptorSize;
		device->CreateUnorderedAccessView(outputBuffer.Get(), nullptr, &uavDesc, uavCpu);
		return true;
	}

	bool ComputeHash(ID3D12Resource *rawTexture, const D3D12_RESOURCE_DESC &desc,
		UINT mipLevel, DXGI_FORMAT srvFormat, D3D12_RESOURCE_STATES beforeState, uint64_t &outHash)
	{
		outHash = 0;
		if (!device || !rawTexture || srvFormat == DXGI_FORMAT_UNKNOWN)
			return false;

		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ srvFormat };
		if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))))
			return false;
		if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) ||
			!(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D))
			return false;

		D3D12_RESOURCE_DESC sampleDesc{};
		sampleDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		sampleDesc.Width = (std::max)(UINT64{1}, desc.Width >> mipLevel);
		sampleDesc.Height = (std::max)(UINT{1}, desc.Height >> mipLevel);
		sampleDesc.DepthOrArraySize = 1;
		sampleDesc.Format = desc.Format;
		sampleDesc.SampleDesc.Count = 1;
		sampleDesc.SampleDesc.Quality = 0;
		sampleDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		sampleDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

		UINT sampleMip = 0;
		const bool compressed =
			(desc.Format >= DXGI_FORMAT_BC1_TYPELESS && desc.Format <= DXGI_FORMAT_BC5_SNORM) ||
			(desc.Format >= DXGI_FORMAT_BC6H_TYPELESS && desc.Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
		if (compressed) {
			while ((sampleDesc.Width % 4) != 0 || (sampleDesc.Height % 4) != 0) {
				sampleDesc.Width *= 2;
				sampleDesc.Height *= 2;
				++sampleMip;
			}
		}
		sampleDesc.MipLevels = static_cast<UINT16>(sampleMip + 1);

		D3D12_HEAP_PROPERTIES defaultHeap{};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		ComPtr<ID3D12Resource> snapshot;
		if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &sampleDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&snapshot))))
			return false;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = srvFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MostDetailedMip = sampleMip;
		srvDesc.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(snapshot.Get(), &srvDesc, heap->GetCPUDescriptorHandleForHeapStart());

		if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pso.Get())))
			return false;

		const bool needsSrcBarrier = (beforeState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
		if (needsSrcBarrier) {
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = rawTexture;
			b.Transition.Subresource = mipLevel;
			b.Transition.StateBefore = beforeState;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
			list->ResourceBarrier(1, &b);
		}

		D3D12_TEXTURE_COPY_LOCATION dstLoc{};
		dstLoc.pResource = snapshot.Get();
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLoc.SubresourceIndex = sampleMip;

		D3D12_TEXTURE_COPY_LOCATION srcLoc{};
		srcLoc.pResource = rawTexture;
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		srcLoc.SubresourceIndex = mipLevel;

		list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

		D3D12_RESOURCE_BARRIER postCopy[2]{};
		UINT postCount = 0;
		if (needsSrcBarrier) {
			postCopy[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			postCopy[postCount].Transition.pResource = rawTexture;
			postCopy[postCount].Transition.Subresource = mipLevel;
			postCopy[postCount].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
			postCopy[postCount].Transition.StateAfter = beforeState;
			++postCount;
		}
		postCopy[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		postCopy[postCount].Transition.pResource = snapshot.Get();
		postCopy[postCount].Transition.Subresource = sampleMip;
		postCopy[postCount].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		postCopy[postCount].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		++postCount;
		list->ResourceBarrier(postCount, postCopy);

		ID3D12DescriptorHeap *heaps[1] = { heap.Get() };
		list->SetDescriptorHeaps(1, heaps);
		list->SetComputeRootSignature(rootSignature.Get());
		list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		list->Dispatch(1, 1, 1);

		D3D12_RESOURCE_BARRIER toCopy{};
		toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toCopy.Transition.pResource = outputBuffer.Get();
		toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		list->ResourceBarrier(1, &toCopy);

		list->CopyBufferRegion(readbackBuffer.Get(), 0, outputBuffer.Get(), 0, 2 * sizeof(uint32_t));

		D3D12_RESOURCE_BARRIER backUav = toCopy;
		backUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		backUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		list->ResourceBarrier(1, &backUav);

		if (FAILED(list->Close()))
			return false;

		ComPtr<ID3D12CommandQueue> activeQueue;
		activeQueue.Attach(DX12CommandQueueState::Acquire());
		if (activeQueue) {
			ComPtr<ID3D12Device> qDev;
			const auto qDesc = activeQueue->GetDesc();
			if (qDesc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
				FAILED(activeQueue->GetDevice(IID_PPV_ARGS(&qDev))) ||
				static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(qDev.Get())) != device.Get()) {
				activeQueue.Reset();
			}
		}
		ID3D12CommandQueue *execQueue = activeQueue ? activeQueue.Get() : queue.Get();
		const UINT64 signal = ++fenceValue;
		{
			DX12InternalReplayScope replay;
			DX12UploadChannelWaitOnQueue(execQueue);
			ID3D12CommandList *lists[1] = { list.Get() };
			execQueue->ExecuteCommandLists(1, lists);
			if (FAILED(execQueue->Signal(fence.Get(), signal)))
				return false;
		}
		if (fence->GetCompletedValue() < signal) {
			if (FAILED(fence->SetEventOnCompletion(signal, fenceEvent)))
				return false;
			WaitForSingleObject(fenceEvent, INFINITE);
		}

		D3D12_RANGE readRange{ 0, 2 * sizeof(uint32_t) };
		void *mapped = nullptr;
		if (FAILED(readbackBuffer->Map(0, &readRange, &mapped)) || !mapped)
			return false;
		uint32_t words[2]{};
		std::memcpy(words, mapped, sizeof(words));
		D3D12_RANGE emptyRange{ 0, 0 };
		readbackBuffer->Unmap(0, &emptyRange);

		outHash = static_cast<uint64_t>(words[0]) | (static_cast<uint64_t>(words[1]) << 32);
		return true;
	}
};

struct TextureDHashCacheEntry
{
	uint64_t width = 0;
	UINT height = 0;
	UINT mipLevels = 0;
	uint64_t resourceGeneration = 1;
	std::vector<uint64_t> subresourceGenerations;

	bool dhashValid = false;
	uint64_t dhash = 0;
	uint64_t dhashGeneration = 0;
	UINT dhashMipLevel = 0;
	DXGI_FORMAT dhashFormat = DXGI_FORMAT_UNKNOWN;
	UINT dhashPreferMipSize = 0;
	UINT dhashMostDetailedMip = 0;
	UINT dhashMipLevels = UINT_MAX;
};

std::atomic<bool> gDHashActive{ false };
std::atomic<UINT> gDHashMipSize{ 256 };
std::atomic<bool> gDHashAllowRehash{ false };

std::mutex gDHashDeviceMutex;
ComPtr<ID3DBlob> gDHashCompiledShader;
std::unique_ptr<DHashDeviceContext> gDHashDeviceContext;

std::mutex gDHashCacheMutex;
std::unordered_map<ID3D12Resource *, TextureDHashCacheEntry> gDHashCache;
std::atomic<size_t> gDHashCacheCount{ 0 };
std::atomic<bool> gDHashCacheAlive{ true };

struct DHashCacheLifecycleGuard
{
	~DHashCacheLifecycleGuard()
	{
		gDHashCacheAlive.store(false, std::memory_order_release);
	}
};
DHashCacheLifecycleGuard gDHashCacheLifecycleGuard;

UINT SelectOptimalMip(const D3D12_RESOURCE_DESC &desc, const TextureDHashCacheEntry &entry,
	UINT preferMipSize, uint64_t minGeneration, UINT mostDetailedMip, UINT mipLevels)
{
	const UINT mipCount = desc.MipLevels;
	if (!mipCount)
		return 0;
	const UINT firstMip = (std::min)(mostDetailedMip, mipCount - 1u);
	const UINT availMips = mipCount - firstMip;
	const UINT clampedCount = (mipLevels == 0 || mipLevels == UINT_MAX) ?
		availMips : (std::min)(mipLevels, availMips);
	const UINT endMip = firstMip + clampedCount;
	auto subGen = [&](UINT mip) -> uint64_t {
		if (mip < entry.subresourceGenerations.size())
			return entry.subresourceGenerations[mip];
		return 1;
	};
	bool anyUploaded = false;
	UINT fallbackMip = firstMip;
	uint64_t bestFallbackGen = 0;
	for (UINT m = firstMip; m < endMip; ++m) {
		const uint64_t g = subGen(m);
		if (g > 0)
			anyUploaded = true;
		if (g > bestFallbackGen) {
			bestFallbackGen = g;
			fallbackMip = m;
		}
	}
	const uint64_t effectiveMinGen = anyUploaded ? (std::max)(minGeneration, uint64_t{1}) : minGeneration;
	for (UINT i = 0; i < clampedCount; ++i) {
		const UINT mip = preferMipSize ? (endMip - 1u - i) : (firstMip + i);
		const UINT64 mipW = (std::max)(UINT64{1}, desc.Width >> mip);
		const UINT64 mipH = (std::max)(UINT64{1}, static_cast<UINT64>(desc.Height) >> mip);
		if (preferMipSize && mip != firstMip && (std::min)(mipW, mipH) < preferMipSize)
			continue;
		const uint64_t gen = subGen(mip);
		if (gen >= effectiveMinGen)
			return mip;
	}
	return fallbackMip;
}

} // namespace

bool DX12DHashIsActive()
{
	return gDHashActive.load(std::memory_order_acquire);
}

void DX12DHashSetActive(bool active)
{
	gDHashActive.store(active, std::memory_order_release);
}

void DX12DHashSetSettings(UINT mipSize, bool allowRehash)
{
	gDHashMipSize.store(mipSize, std::memory_order_release);
	gDHashAllowRehash.store(allowRehash, std::memory_order_release);
}

DX12DHashSettings DX12DHashGetSettings()
{
	return { gDHashMipSize.load(std::memory_order_acquire), gDHashAllowRehash.load(std::memory_order_acquire) };
}

void DX12DHashClearCache()
{
	if (!gDHashCacheAlive.load(std::memory_order_acquire))
		return;
	std::lock_guard lock(gDHashCacheMutex);
	gDHashCache.clear();
	gDHashCacheCount.store(0, std::memory_order_release);
}

void DX12DHashResetDeviceContext()
{
	std::lock_guard lock(gDHashDeviceMutex);
	gDHashDeviceContext.reset();
}

void DX12DHashMarkTextureCreated(ID3D12Resource *resource, const D3D12_RESOURCE_DESC *desc)
{
	if (!resource || !DX12DHashIsActive())
		return;
	auto *raw = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	const D3D12_RESOURCE_DESC d = desc ? *desc : raw->GetDesc();
	if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 ||
		d.SampleDesc.Count != 1 || d.MipLevels == 0)
		return;
	std::lock_guard lock(gDHashCacheMutex);
	auto &entry = gDHashCache[raw];
	gDHashCacheCount.store(gDHashCache.size(), std::memory_order_release);
	entry = TextureDHashCacheEntry{};
	entry.width = d.Width;
	entry.height = d.Height;
	entry.mipLevels = d.MipLevels;
	entry.resourceGeneration = 0;
	entry.subresourceGenerations.assign(d.MipLevels, 0);
}

void DX12DHashMarkSubresourceUpdated(ID3D12Resource *resource, UINT subresource)
{
	if (!resource || !DX12DHashIsActive())
		return;
	auto *raw = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	const auto desc = raw->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1)
		return;
	std::lock_guard lock(gDHashCacheMutex);
	auto &entry = gDHashCache[raw];
	gDHashCacheCount.store(gDHashCache.size(), std::memory_order_release);
	if (entry.mipLevels != desc.MipLevels || entry.width != desc.Width || entry.height != desc.Height) {
		entry = TextureDHashCacheEntry{};
		entry.width = desc.Width;
		entry.height = desc.Height;
		entry.mipLevels = desc.MipLevels;
		entry.resourceGeneration = 0;
		entry.subresourceGenerations.assign(desc.MipLevels, 0);
	}
	++entry.resourceGeneration;
	if (subresource < entry.subresourceGenerations.size())
		entry.subresourceGenerations[subresource] = entry.resourceGeneration;
}

void DX12DHashMarkAllSubresourcesUpdated(ID3D12Resource *resource)
{
	if (!resource || !DX12DHashIsActive())
		return;
	auto *raw = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	const auto desc = raw->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1)
		return;
	std::lock_guard lock(gDHashCacheMutex);
	auto &entry = gDHashCache[raw];
	gDHashCacheCount.store(gDHashCache.size(), std::memory_order_release);
	if (entry.mipLevels != desc.MipLevels || entry.width != desc.Width || entry.height != desc.Height) {
		entry = TextureDHashCacheEntry{};
		entry.width = desc.Width;
		entry.height = desc.Height;
		entry.mipLevels = desc.MipLevels;
		entry.resourceGeneration = 0;
		entry.subresourceGenerations.assign(desc.MipLevels, 0);
	}
	++entry.resourceGeneration;
	std::fill(entry.subresourceGenerations.begin(), entry.subresourceGenerations.end(), entry.resourceGeneration);
}

void DX12DHashForgetResource(ID3D12Resource *resource)
{
	if (!resource || !gDHashCacheAlive.load(std::memory_order_acquire) ||
		gDHashCacheCount.load(std::memory_order_acquire) == 0)
		return;
	// Never dereference or QueryInterface `resource` here: callers pass raw/canonical
	// pointers during resource destruction when the COM object may already be torn down.
	std::lock_guard lock(gDHashCacheMutex);
	if (gDHashCache.erase(resource) > 0)
		gDHashCacheCount.store(gDHashCache.size(), std::memory_order_release);
}

bool DX12DHashGetForTexture(
	ID3D12Device *device,
	ID3D12Resource *texture,
	DXGI_FORMAT srvFormat,
	D3D12_RESOURCE_STATES fallbackState,
	bool hasFallbackState,
	UINT preferMipSize,
	bool allowRehash,
	uint64_t *outHash,
	UINT mostDetailedMip,
	UINT mipLevels,
	DX12DHashReadPolicy readPolicy)
{
	if (outHash)
		*outHash = 0;
	if (!device || !texture || !outHash)
		return false;

	auto *nativeDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	auto *rawTexture = DX12WrapperRuntimeUtils::UnwrapResource(texture);
	if (!nativeDevice || !rawTexture)
		return false;

	const auto desc = rawTexture->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
		desc.DepthOrArraySize != 1 ||
		desc.SampleDesc.Count != 1 ||
		desc.MipLevels == 0)
		return false;

	const DXGI_FORMAT format = srvFormat != DXGI_FORMAT_UNKNOWN ? srvFormat : desc.Format;
	if (format == DXGI_FORMAT_UNKNOWN)
		return false;

	const UINT clampedFirstMip = (std::min)(mostDetailedMip, static_cast<UINT>(desc.MipLevels - 1u));
	const UINT availMips = static_cast<UINT>(desc.MipLevels) - clampedFirstMip;
	const UINT normalizedMipLevels = (mipLevels == 0 || mipLevels == UINT_MAX) ?
		availMips : (std::min)(mipLevels, availMips);

	UINT mipToSample = clampedFirstMip;
	uint64_t observedGen = 1;
	{
		std::lock_guard lock(gDHashCacheMutex);
		auto &entry = gDHashCache[rawTexture];
		if (entry.mipLevels != desc.MipLevels || entry.width != desc.Width || entry.height != desc.Height) {
			entry = TextureDHashCacheEntry{};
			entry.width = desc.Width;
			entry.height = desc.Height;
			entry.mipLevels = desc.MipLevels;
			entry.resourceGeneration = 1;
			entry.subresourceGenerations.assign(desc.MipLevels, 1);
		}
		const bool sameKey = entry.dhashValid && entry.dhashFormat == format &&
			entry.dhashPreferMipSize == preferMipSize &&
			entry.dhashMostDetailedMip == clampedFirstMip &&
			entry.dhashMipLevels == normalizedMipLevels;
		const bool currentGen = entry.dhashGeneration == entry.resourceGeneration;
		if (readPolicy != DX12DHashReadPolicy::Live && sameKey && (currentGen || !allowRehash)) {
			*outHash = entry.dhash;
			return true;
		}
		const bool needLatest = readPolicy == DX12DHashReadPolicy::Live ||
			(entry.dhashValid && allowRehash && !currentGen);
		const uint64_t requiredGen = needLatest ? entry.resourceGeneration : 0;
		mipToSample = SelectOptimalMip(desc, entry, preferMipSize, requiredGen, clampedFirstMip, normalizedMipLevels);
		observedGen = entry.resourceGeneration;
	}

	D3D12_RESOURCE_STATES beforeState = D3D12_RESOURCE_STATE_COMMON;
	D3D12_RESOURCE_STATES trackedState = D3D12_RESOURCE_STATE_COMMON;
	bool stateKnown = false;
	bool barrierTracked = false;
	if (DX12GetResourceCurrentState(texture, &trackedState, &stateKnown, &barrierTracked) &&
		stateKnown && (barrierTracked || !hasFallbackState))
		beforeState = trackedState;
	else if (mipToSample == 0 && DX12GetTextureSubresource0State(texture, &trackedState) &&
		(barrierTracked || !hasFallbackState))
		beforeState = trackedState;
	else if (hasFallbackState)
		beforeState = fallbackState;

	uint64_t computed = 0;
	{
		std::lock_guard devLock(gDHashDeviceMutex);
		if (!gDHashCompiledShader) {
			ComPtr<ID3DBlob> errBlob;
			if (FAILED(D3DCompile(kDx12DHashShader, sizeof(kDx12DHashShader) - 1, "DX12DHash64CS.hlsl",
					nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0, &gDHashCompiledShader, &errBlob)))
				return false;
		}
		if (!gDHashDeviceContext || gDHashDeviceContext->device.Get() != nativeDevice) {
			gDHashDeviceContext.reset();
			auto fresh = std::make_unique<DHashDeviceContext>();
			if (!fresh->Initialize(nativeDevice, gDHashCompiledShader.Get()))
				return false;
			gDHashDeviceContext = std::move(fresh);
		}
		if (!gDHashDeviceContext->ComputeHash(rawTexture, desc, mipToSample, format, beforeState, computed))
			return false;
	}

	{
		std::lock_guard lock(gDHashCacheMutex);
		const auto it = gDHashCache.find(rawTexture);
		if (it != gDHashCache.end() && it->second.resourceGeneration == observedGen &&
			it->second.width == desc.Width && it->second.height == desc.Height && it->second.mipLevels == desc.MipLevels) {
			it->second.dhash = computed;
			it->second.dhashValid = true;
			it->second.dhashGeneration = observedGen;
			it->second.dhashMipLevel = mipToSample;
			it->second.dhashFormat = format;
			it->second.dhashPreferMipSize = preferMipSize;
			it->second.dhashMostDetailedMip = clampedFirstMip;
			it->second.dhashMipLevels = normalizedMipLevels;
		}
	}

	*outHash = computed;
	return true;
}

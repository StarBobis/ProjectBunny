#pragma once

// Resident loaded-resource record and the map that owns it.
// Split out of ModRuntime/DX12ModRuntimeInternal.h, where it used to sit in the
// middle of a file that also defined everything before it. It lives under
// Core/ModState because it is plain shared data (D3D12 handles plus bookkeeping
// fields, no behaviour), and everything that needs it can now include just this
// header instead of the whole mod-runtime internal header.
//
// Include Core/DX12ModState.h (or its umbrella Core/DX12Core.h) from existing
// code.
#include "../DX12CommandFlow.h"
#include "ModRuntime/DX12CapturedTexture.h"
#include "DX12TextureView.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct DX12BufferProperties
{
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT64 byteWidth = 0;
	UINT stride = 0;
	UINT structureStride = 0;
};

struct DX12CopyDescVariant
{
	ID3D12Device *device = nullptr;
	UINT64 width = 0;
	UINT height = 0;
	UINT16 depthOrArraySize = 0;
	UINT16 mipLevels = 0;
	DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
	D3D12_SRV_DIMENSION srvDimension = D3D12_SRV_DIMENSION_UNKNOWN;
	UINT sampleCount = 0;
	UINT sampleQuality = 0;
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
	std::shared_ptr<const DX12TextureView> primaryTextureView;
	ID3D12DescriptorHeap *rtvHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = {};
	ID3D12DescriptorHeap *dsvHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE dsvCpu = {};
	UINT64 lastUsedPresent = 0;
};

class DX12LoadedResource
{
public:
	ID3D12Resource *resource = nullptr;
	ID3D12Resource *uavResource = nullptr;
	ID3D12Resource *uavCounterResource = nullptr;
	ID3D12Resource *srvResource = nullptr;
	ID3D12Resource *drawSrvTextureResource = nullptr;
	ID3D12Resource *drawSrvUploadResource = nullptr;
	ID3D12DescriptorHeap *uavHeap = nullptr;
	ID3D12DescriptorHeap *srvHeap = nullptr;
	ID3D12DescriptorHeap *drawSrvHeap = nullptr;
	ID3D12DescriptorHeap *rtvHeap = nullptr;
	ID3D12DescriptorHeap *dsvHeap = nullptr;
	ID3D12Resource *soBuffer = nullptr;
	ID3D12Resource *soCounter = nullptr;
	UINT64 soByteWidth = 0;
	std::map<UINT64, ID3D12DescriptorHeap*> drawSrvCompatibleHeaps;
	std::map<UINT64, D3D12_CPU_DESCRIPTOR_HANDLE> drawSrvCompatibleCpus;
	std::map<UINT64, std::shared_ptr<const DX12TextureView>> staticViews;
	bool failed = false;
	bool allowBufferUav = true;
	bool allowRawBuffer = false;
	bool isAppendConsumeUav = false;
	bool hasInitialData = false;
	bool uavRaw = false;
	bool srvRaw = false;
	UINT64 byteWidth = 0;
	UINT stride = 0;
	UINT structureStride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = {};
	D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = {};
	D3D12_CPU_DESCRIPTOR_HANDLE drawSrvCpu = {};
	D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = {};
	D3D12_CPU_DESCRIPTOR_HANDLE dsvCpu = {};
	UINT64 uavByteWidth = 0;
	UINT uavStride = 0;
	DXGI_FORMAT uavFormat = DXGI_FORMAT_UNKNOWN;
	UINT64 srvByteWidth = 0;
	UINT srvStride = 0;
	DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
	D3D12_SRV_DIMENSION drawSrvDimension = D3D12_SRV_DIMENSION_UNKNOWN;
	DXGI_FORMAT drawSrvFormat = DXGI_FORMAT_UNKNOWN;
	UINT drawSrvWidth = 0;
	UINT drawSrvHeight = 0;
	UINT drawSrvMipLevels = 0;
	DX12CapturedTextureRange capturedTexture;
	std::shared_ptr<const DX12TextureView> primaryTextureView;
	// Small static buffers (<= 64 KiB) keep an immutable CPU copy so CBV padding,
	// inline root constants, and record-time dumps never stall on or map VRAM.
	std::shared_ptr<const std::vector<unsigned char>> immutableCpuBytes;
	std::shared_ptr<void> staticIndexPage;
	D3D12_RESOURCE_STATES uavState = D3D12_RESOURCE_STATE_COPY_DEST;
	uint32_t uavGpuSubmitted = 0;
	const void *uavDirtyOnList = nullptr;
	std::wstring name;
	std::wstring path;
	mutable UINT64 lastUsedPresent = 0;
	UINT64 estimatedVramBytes = 0;
	bool evictableFileTexture = false;
	static constexpr size_t kMaxCopyDescVariants = 6;
	std::vector<DX12CopyDescVariant> copyDescVariants;

	void TouchLastUsedPresent(UINT64 present) const noexcept
	{
		std::atomic_ref<UINT64> ref(lastUsedPresent);
		if (ref.load(std::memory_order_relaxed) != present)
			ref.store(present, std::memory_order_relaxed);
	}
	UINT64 ReadLastUsedPresent() const noexcept
	{
		return std::atomic_ref<UINT64>(lastUsedPresent).load(std::memory_order_relaxed);
	}

	D3D12_INDEX_BUFFER_VIEW IndexView(DXGI_FORMAT fallback = DXGI_FORMAT_R32_UINT) const
	{
		if (!resource)
			return {};
		const auto indexFormat = format == DXGI_FORMAT_R16_UINT || format == DXGI_FORMAT_R32_UINT ? format : fallback;
		return {resource->GetGPUVirtualAddress(), static_cast<UINT>((std::min)(byteWidth, UINT64{UINT_MAX})), indexFormat};
	}
};


using DX12LoadedResourceMap = std::unordered_map<std::wstring, DX12LoadedResource>;
inline DX12LoadedResourceMap gLoadedResources;
// At reload the map nodes move into this generation's storage. Read handles
// acquired under gModLock keep their own generation alive until they finish.
inline auto gLoadedResourceReadOwner = std::make_shared<DX12LoadedResourceMap>();


// Release every D3D12 object a record owns and reset it to a default record.
// Declared next to the type it operates on so any header that holds a
// DX12LoadedResource and needs to drop its contents can say so with an include,
// rather than depending on where it happens to be spliced into a larger header.
void ReleaseLoadedResourceObjects(DX12LoadedResource *resource);
bool DX12HasNamedCopyDescVariants(const std::wstring &name);
ID3D12Resource *DX12GetNamedActiveTextureResource(const std::wstring &name);


inline volatile LONG gActiveLoadedResourceSnapshots = 0;

// A borrowed map record survives a reload while this read handle is alive.
class DX12LoadedResourceRead
{
public:
	DX12LoadedResourceRead() = default;
	DX12LoadedResourceRead(DX12LoadedResourceRead &&other) noexcept
		: mResource(std::exchange(other.mResource, nullptr)), mOwner(std::move(other.mOwner)) {}

	DX12LoadedResource *Get() const { return mResource; }
	DX12LoadedResource &operator*() const { return *mResource; }
	DX12LoadedResource *operator->() const { return mResource; }
	explicit operator bool() const { return mResource != nullptr; }

private:
	friend DX12LoadedResourceRead EnsureLoadedResourceForPreSkin(
		ID3D12Device *device, const std::wstring &name);

	explicit DX12LoadedResourceRead(DX12LoadedResource *resource)
		: mResource(resource), mOwner(resource ? gLoadedResourceReadOwner : nullptr) {}

	DX12LoadedResource *mResource = nullptr;
	std::shared_ptr<const DX12LoadedResourceMap> mOwner;
};

// Get (or create) the resident record for a [ResourceX] section.
DX12LoadedResourceRead EnsureLoadedResourceForPreSkin(
	ID3D12Device *device, const std::wstring &name);

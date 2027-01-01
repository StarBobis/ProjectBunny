// DX12PreSkinRuntime.cpp: pre-skinning state, descriptor patches, caches, retirement and output resize tracking.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"
#include "DX12UploadPageAllocator.h"
#include "DX12NativePaletteUploads.h"
#include "DX12FrameBufferSnapshots.h"
#include "DX12CustomCompute.h"
#include "DX12DispatchCommandLists.h"
#include <bitset>
#include <cstring>
#include <new>

struct NativePaletteTag
{
	uint32_t role;
	UINT64 address;
	UINT64 generation;
	UINT64 width;
	UINT stride;
	bool gpuHistory;
};

static constexpr UINT NativePaletteMaxRows = 1024;
// Frequent pose uploads share this page under gNativePaletteLock. Larger pages
// reduced allocation frequency further but increased rollover latency.
static constexpr UINT64 NativePalettePageBytes = 512ull * 1024;
static std::atomic<bool> gNativePaletteEnabled{false};
static std::mutex gNativePaletteLock;
static std::unordered_map<ID3D12Resource *, NativePaletteTag> gNativePaletteTags;
static std::array<std::atomic<UINT64>, 32> gNativePaletteTagBits{};
static std::unordered_map<ID3D12GraphicsCommandList *, DX12NativePaletteUploads> gNativePaletteLists;
static std::unordered_map<ID3D12CommandList *, std::shared_ptr<DX12GpuPaletteRecording>> gGpuPaletteRecordings;
static std::atomic<unsigned> gGpuPalettePending{0};
static DX12UploadPageAllocator gNativePaletteStorage;

namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT kGpuPaletteSlotCount = 32;
constexpr UINT64 kGpuPaletteSlotBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

// The pool owns one reference. Every allocator recording this slot also owns
// a reference, so releasing the producer cannot recycle it while a draw uses it.
class GpuPaletteSlot final : public IUnknown
{
public:
	GpuPaletteSlot(ID3D12Heap *heap, ComPtr<ID3D12Resource> resource) : heap(heap), resource(std::move(resource)) {}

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

	ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = --references;
		if (!remaining)
			delete this;
		return remaining;
	}

	bool Available() const { return references.load(std::memory_order_acquire) == 1; }
	ID3D12Resource *Resource() const { return resource.Get(); }

private:
	std::atomic<ULONG> references{1};
	const ComPtr<ID3D12Heap> heap;
	const ComPtr<ID3D12Resource> resource;
};

class GpuPalettePool
{
public:
	void Prepare(ID3D12Device *device)
	{
		std::lock_guard lock(mutex);
		PrepareLocked(device);
	}

	ComPtr<GpuPaletteSlot> Acquire(ID3D12Device *device, UINT64 bytes)
	{
		if (!device || bytes > kGpuPaletteSlotBytes)
			return {};
		std::lock_guard lock(mutex);
		PrepareLocked(device);
		for (UINT i = 0; i < slots.size(); ++i) {
			const UINT index = (cursor + i) % kGpuPaletteSlotCount;
			const auto &slot = slots[index];
			if (slot && slot->Available()) {
				cursor = (index + 1) % kGpuPaletteSlotCount;
				return slot;
			}
		}
		return {};
	}

private:
	void PrepareLocked(ID3D12Device *nextDevice)
	{
		if (!nextDevice || device.Get() == nextDevice)
			return;
		slots = {};
		device.Reset();
		cursor = 0;

		D3D12_HEAP_DESC heapDesc{};
		heapDesc.SizeInBytes = kGpuPaletteSlotCount * kGpuPaletteSlotBytes;
		heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
		heapDesc.Properties.CreationNodeMask = heapDesc.Properties.VisibleNodeMask = 1;
		heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		ComPtr<ID3D12Heap> heap;
		if (FAILED(nextDevice->CreateHeap(&heapDesc, IID_PPV_ARGS(&heap))))
			return;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = kGpuPaletteSlotBytes;
		desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		std::array<ComPtr<GpuPaletteSlot>, kGpuPaletteSlotCount> created;
		for (UINT i = 0; i < created.size(); ++i) {
			ComPtr<ID3D12Resource> resource;
			if (FAILED(nextDevice->CreatePlacedResource(heap.Get(), i * kGpuPaletteSlotBytes, &desc,
				D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource))))
				return;
			created[i].Attach(new(std::nothrow) GpuPaletteSlot(heap.Get(), std::move(resource)));
			if (!created[i])
				return;
		}
		slots = std::move(created);
		device = nextDevice;
		DX12_PROF_COUNT("Rm.NativePaletteGpuPoolCreates");
	}

	std::mutex mutex;
	ComPtr<ID3D12Device> device;
	std::array<ComPtr<GpuPaletteSlot>, kGpuPaletteSlotCount> slots;
	UINT cursor = 0;
};

GpuPalettePool gGpuPalettePool;
std::atomic<bool> gGpuPalettePoolRequested{false};
std::atomic<bool> gGpuPalettePoolPrewarmAttempted{false};
}

struct NativeDrawPalette
{
	UINT64 reloadGeneration = 0;
	UINT64 viewBytes = 0;
	UINT vertexStride = 0;
	UINT paletteStride = 0;
	std::vector<unsigned char> bytes;
	DX12NativeDrawPaletteUpload upload;
	uint32_t role = 0;
	uint32_t peerRole = 0;
};
static std::unordered_map<UINT64, NativeDrawPalette> gNativeDrawPalettes;
static std::unordered_map<UINT64, NativeDrawPalette> gPreviousNativeDrawPalettes;
using NativeGpuPalettePeers = std::map<std::pair<const DX12GpuPaletteRecording *, uint32_t>, UINT64>;
static NativeGpuPalettePeers gNativeDrawPalettePeers;
static NativeGpuPalettePeers gPreviousNativeDrawPalettePeers;
static LONG gNativeDrawPalettePresent = -1;

static UINT NativePaletteTagBit(ID3D12Resource *resource)
{
	const auto address = reinterpret_cast<uintptr_t>(resource);
	return static_cast<UINT>(((address >> 5) ^ (address >> 14)) & 2047u);
}

static void AdvanceNativePaletteFrameLocked(LONG present)
{
	if (gNativeDrawPalettePresent == present)
		return;
	gPreviousNativeDrawPalettes.clear();
	gPreviousNativeDrawPalettePeers.clear();
	if (static_cast<int64_t>(gNativeDrawPalettePresent) + 1 == present) {
		gPreviousNativeDrawPalettes.swap(gNativeDrawPalettes);
		gPreviousNativeDrawPalettePeers.swap(gNativeDrawPalettePeers);
	}
	gNativeDrawPalettes.clear();
	gNativeDrawPalettePeers.clear();
	gNativeDrawPalettePresent = present;
}

static void TraceNativePaletteFailure(unsigned phase, const char *reason, uint32_t role,
	ID3D12GraphicsCommandList *list, ID3D12Resource *resource)
{
#if DX12_TIMING_BUILD
	static thread_local std::array<LONG, 2> next{};
	const LONG present = DX12RuntimeState::GetPresentCount();
	if (present >= next[phase]) {
		next[phase] = present + 120;
		DX12_LOG("DX12NativePalette", "stage=%s,present=%ld,role=%08x,list=%p,resource=%p",
			reason, present, role, list, resource);
	}
#endif
}

void DX12ConfigureNativePaletteTracking(bool enabled, bool gpuHistory)
{
	gNativePaletteEnabled.store(enabled, std::memory_order_release);
	gGpuPalettePoolRequested.store(enabled && gpuHistory, std::memory_order_release);
}

void DX12PrewarmNativeGpuPalettePool(IDXGISwapChain *swapChain)
{
	if (!swapChain || !gGpuPalettePoolRequested.load(std::memory_order_relaxed) ||
		gGpuPalettePoolPrewarmAttempted.load(std::memory_order_relaxed) ||
		gGpuPalettePoolPrewarmAttempted.exchange(true, std::memory_order_relaxed))
		return;
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12Device> native;
	if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device))) &&
		SUCCEEDED(DX12Wrapper::Unwrap(device.Get())->QueryInterface(IID_PPV_ARGS(&native))))
		gGpuPalettePool.Prepare(native.Get());
}

static void ForgetNativePaletteList(ID3D12GraphicsCommandList *commandList)
{
	if (!gNativePaletteEnabled.load(std::memory_order_relaxed))
		return;
	std::lock_guard lock(gNativePaletteLock);
	gNativePaletteLists.erase(commandList);
	const auto found = gGpuPaletteRecordings.find(commandList);
	if (found != gGpuPaletteRecordings.end()) {
		if (!found->second->submitted.load(std::memory_order_relaxed))
			gGpuPalettePending.fetch_sub(1, std::memory_order_relaxed);
		gGpuPaletteRecordings.erase(found);
	}
}

static void ClearNativePaletteState()
{
	gNativePaletteEnabled.store(false, std::memory_order_release);
	gGpuPalettePoolRequested.store(false, std::memory_order_relaxed);
	std::lock_guard lock(gNativePaletteLock);
	gNativePaletteTags.clear();
	for (auto &word : gNativePaletteTagBits)
		word.store(0, std::memory_order_relaxed);
	gNativePaletteLists.clear();
	gGpuPaletteRecordings.clear();
	gGpuPalettePending.store(0, std::memory_order_relaxed);
	gNativeDrawPalettes.clear();
	gPreviousNativeDrawPalettes.clear();
	gNativeDrawPalettePeers.clear();
	gPreviousNativeDrawPalettePeers.clear();
	gNativeDrawPalettePresent = -1;
	gNativePaletteStorage.Reset();
}

UINT64 MakePreSkinUavMatchCacheKey(
	ID3D12GraphicsCommandList *commandList, uint64_t csHash, UINT64 bindingHash,
	UINT64 bindingDependencyFingerprint)
{
	(void)commandList;
	UINT64 key = 0x4f1bbcdc9cb7a2c5ull;
	key = HashCombine64(key, gReloadGeneration);
	key = HashCombine64(key, csHash);
	key = HashCombine64(key, bindingHash);
	key = HashCombine64(key, bindingDependencyFingerprint);
	key = HashCombine64(key, DX12GetIaHashContentGeneration());
	return key;
}


UINT64 CurrentPreSkinActiveGeneration()
{
	// Plain volatile load: the generation is only ever bumped with interlocked
	// exchanges, and this runs on every draw (tens of thousands per frame), so
	// the LOCK CMPXCHG read-modify-write fence buys nothing.
	return static_cast<UINT64>(gPreSkinActiveGeneration);
}


UINT64 DX12ModGetPreSkinActiveGenerationFast()
{
	return CurrentPreSkinActiveGeneration();
}


const std::unordered_set<std::wstring> &GetActivePreSkinSectionsSnapshot(
	UINT64 *generationOut)
{
	static thread_local DX12ActivePreSkinSectionSnapshotTlsCache cache;
	const UINT64 generation = CurrentPreSkinSectionSetGeneration();
	if (generationOut)
		*generationOut = generation;
	if (cache.generation == generation)
		return cache.sections;

	cache.generation = generation;
	cache.sections.clear();
	if (gHasActivePreSkinTextureOverridesFast == 0 &&
	    gHasConfirmedPreSkinSectionsFast == 0)
		return cache.sections;

	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinLock, "Lock.preSkinShared");
	cache.sections.reserve(
		gActivePreSkinTextureOverrides.size() + gConfirmedPreSkinSections.size());
	for (const auto &item : gActivePreSkinTextureOverrides)
		cache.sections.insert(item.first);
	cache.sections.insert(
		gConfirmedPreSkinSections.begin(), gConfirmedPreSkinSections.end());
	ReleaseSRWLockShared(&gPreSkinLock);
	return cache.sections;
}



void BumpPreSkinActiveGeneration()
{
	InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&gPreSkinActiveGeneration));
}


UINT64 CurrentPreSkinSectionSetGeneration()
{
	// Same reasoning as CurrentPreSkinActiveGeneration: a plain volatile load,
	// the counter is only ever advanced with interlocked increments.
	return static_cast<UINT64>(gPreSkinSectionSetGeneration);
}


UINT64 DX12ModGetPreSkinSectionSetGenerationFast()
{
	return CurrentPreSkinSectionSetGeneration();
}


void BumpPreSkinSectionSetGeneration()
{
	InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&gPreSkinSectionSetGeneration));
}


// Resource facts are immutable for a committed resource, so they are cached
// once when the output identity changes instead of being queried per draw.
static void CachePreSkinOutputResourceFacts(DX12ActivePreSkinTextureOverride *active)
{
	if (!active)
		return;
	active->outputGpuVirtualAddress = 0;
	active->outputResourceWidth = 0;
	active->outputResourceFactsValid = false;
	if (!active->outputResource)
		return;
	const D3D12_RESOURCE_DESC desc = active->outputResource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return;
	const UINT64 gpuVirtualAddress =
		active->outputResource->GetGPUVirtualAddress();
	if (!gpuVirtualAddress)
		return;
	active->outputGpuVirtualAddress = gpuVirtualAddress;
	active->outputResourceWidth = desc.Width;
	active->outputResourceFactsValid = true;
}

// Steady-state baseline for active PreSkin overrides & redirect ranges
// (guarded by gPreSkinLock). Mirrors gPreSkinOutputResizePublishedBaseline:
// Present clears the frame-local gActivePreSkinTextureOverrides and
// gPreSkinRedirectTargetRangesBySection maps, while this baseline suppresses
// redundant gPreSkinActiveGeneration / gPreSkinRedirectRangeGeneration bumps
// when the exact same active targets re-publish every frame. Still bumps
// immediately on reload, resource destruction, resize-cache eviction, target
// mutation, or when a section disappears across a frame.
struct DX12PreSkinActiveBaselineEntry
{
	const ID3D12Resource *outputResource = nullptr; // identity only, not retained
	UINT64 outputByteWidth = 0;
	UINT outputStride = 0;
	UINT rootParameterIndex = 0;
	UINT rangeIndex = 0;
	UINT shaderRegister = 0;
	UINT descriptorOffset = 0;
	UINT64 outputGpuVirtualAddress = 0;
	UINT64 outputResourceWidth = 0;
	bool outputResourceFactsValid = false;
	bool seenInCurrentFrame = false;
};
static std::unordered_map<std::wstring, DX12PreSkinActiveBaselineEntry>
	gPreSkinActivePublishedBaseline;
static std::atomic<uint32_t> gHasPreSkinActiveBaselineFast{0};
static std::atomic<bool> gPreSkinActiveGapObserved{false};
// Count of UAV buffers actually expanded by DX12ModAdjustUavDesc since last
// reload: lets DX12ModHasUnenumerablePreSkinRedirectTargets() stay false when
// VLR configs exist but no UAV has actually been expanded via private data.
static std::atomic<uint32_t> gExpandedUavResourceCount{0};

namespace {
constexpr uint32_t kPreSkinIaRedirectBitResizeBindings = 1u << 0;
constexpr uint32_t kPreSkinIaRedirectBitResizeCacheEntries = 1u << 1;
constexpr uint32_t kPreSkinIaRedirectBitResizeCacheRanges = 1u << 2;
constexpr uint32_t kPreSkinIaRedirectBitRedirectTargetRanges = 1u << 3;
constexpr uint32_t kPreSkinIaRedirectBitUnenumerable = 1u << 4;
constexpr uint32_t kPreSkinIaRedirectBitExpandedUav = 1u << 5;

enum class PreSkinRedirectBoundsSource : size_t {
	ActiveAndTargetRanges = 0,
	CacheRanges = 1,
	ResizeMap = 2,
	Count = 3
};

struct PreSkinRedirectBoundsSummary {
	UINT64 minVa = UINT64_MAX;
	UINT64 maxVaEnd = 0;
	UINT64 pageBloom = 0; // UINT64_MAX => bloom saturated/multi-page, check bounds only
};

SRWLOCK gPreSkinIaRedirectTargetsPublishLock = SRWLOCK_INIT;
std::atomic<uint32_t> gPreSkinIaRedirectTargetMask{0};
PreSkinRedirectBoundsSummary gPreSkinRedirectSourceBounds[static_cast<size_t>(PreSkinRedirectBoundsSource::Count)];

inline UINT64 PreSkinRedirectBloomBit(UINT64 page)
{
	return UINT64{1} << ((page * 11400714819323198485ull) >> 58);
}

inline void AccumulatePreSkinRedirectBounds(
	PreSkinRedirectBoundsSummary *out, UINT64 va, UINT64 width)
{
	if (!out || !va || !width)
		return;
	if (va < out->minVa)
		out->minVa = va;
	const UINT64 vaEnd = (width <= UINT64_MAX - va) ? (va + width) : UINT64_MAX;
	if (vaEnd > out->maxVaEnd)
		out->maxVaEnd = vaEnd;
	if (out->pageBloom != UINT64_MAX) {
		const UINT64 firstPage = va >> 12;
		const UINT64 lastPage = (vaEnd - 1) >> 12;
		if (lastPage - firstPage >= 8) {
			out->pageBloom = UINT64_MAX;
		} else {
			UINT64 bloom = out->pageBloom;
			for (UINT64 page = firstPage; page <= lastPage; ++page)
				bloom |= PreSkinRedirectBloomBit(page);
			out->pageBloom = bloom;
		}
	}
}

void RecomputeAndPublishPreSkinRedirectBoundsLocked(uint32_t mask)
{
	const bool unbounded =
		(mask & (kPreSkinIaRedirectBitUnenumerable | kPreSkinIaRedirectBitExpandedUav)) != 0;
	UINT64 minVa = UINT64_MAX;
	UINT64 maxVaEnd = 0;
	UINT64 bloom = 0;
	for (size_t i = 0; i < static_cast<size_t>(PreSkinRedirectBoundsSource::Count); ++i) {
		const PreSkinRedirectBoundsSummary &s = gPreSkinRedirectSourceBounds[i];
		if (s.minVa < minVa)
			minVa = s.minVa;
		if (s.maxVaEnd > maxVaEnd)
			maxVaEnd = s.maxVaEnd;
		bloom |= s.pageBloom;
	}
	const UINT32 seq = gPreSkinRedirectBoundsSeq.load(std::memory_order_relaxed);
	gPreSkinRedirectBoundsSeq.store(seq + 1, std::memory_order_release);
	gPreSkinRedirectHasUnbounded.store(unbounded, std::memory_order_relaxed);
	gPreSkinRedirectMinVa.store(minVa, std::memory_order_relaxed);
	gPreSkinRedirectMaxVa.store(maxVaEnd, std::memory_order_relaxed);
	gPreSkinRedirectPageBloom.store(bloom, std::memory_order_relaxed);
	gPreSkinRedirectBoundsSeq.store(seq + 2, std::memory_order_release);
}

void PublishPreSkinRedirectSourceBounds(
	PreSkinRedirectBoundsSource source, const PreSkinRedirectBoundsSummary &summary)
{
	AcquireSRWLockExclusive(&gPreSkinIaRedirectTargetsPublishLock);
	PreSkinRedirectBoundsSummary &slot =
		gPreSkinRedirectSourceBounds[static_cast<size_t>(source)];
	if (slot.minVa == summary.minVa &&
		slot.maxVaEnd == summary.maxVaEnd &&
		slot.pageBloom == summary.pageBloom) {
		ReleaseSRWLockExclusive(&gPreSkinIaRedirectTargetsPublishLock);
		return;
	}
	slot = summary;
	RecomputeAndPublishPreSkinRedirectBoundsLocked(
		gPreSkinIaRedirectTargetMask.load(std::memory_order_relaxed));
	ReleaseSRWLockExclusive(&gPreSkinIaRedirectTargetsPublishLock);
}

void SetPreSkinIaRedirectTargetBit(uint32_t bit, bool set)
{
	const uint32_t cur = gPreSkinIaRedirectTargetMask.load(std::memory_order_acquire);
	if (((cur & bit) != 0) == set)
		return;
	AcquireSRWLockExclusive(&gPreSkinIaRedirectTargetsPublishLock);
	uint32_t mask = gPreSkinIaRedirectTargetMask.load(std::memory_order_relaxed);
	if (bit == kPreSkinIaRedirectBitExpandedUav) {
		set = (gHasVertexLimitRaiseConfigs != 0 &&
			gExpandedUavResourceCount.load(std::memory_order_acquire) != 0);
	}
	if (set)
		mask |= bit;
	else
		mask &= ~bit;
	gPreSkinIaRedirectTargetMask.store(mask, std::memory_order_release);
	if (bit & (kPreSkinIaRedirectBitUnenumerable | kPreSkinIaRedirectBitExpandedUav))
		RecomputeAndPublishPreSkinRedirectBoundsLocked(mask);
	gHasAnyPreSkinIaRedirectTargets.store(mask != 0, std::memory_order_release);
	ReleaseSRWLockExclusive(&gPreSkinIaRedirectTargetsPublishLock);
}

LONG gLastRetiredPreSkinCleanupPresent = -1;
ID3D12DescriptorHeap *gPreSkinDescriptorRingCachedHeap = nullptr;
D3D12_CPU_DESCRIPTOR_HANDLE gPreSkinDescriptorRingCpuStart = {};
D3D12_GPU_DESCRIPTOR_HANDLE gPreSkinDescriptorRingGpuStart = {};
std::atomic<UINT64> gPreSkinOutputResizeClearGeneration{1};

struct TlsPreSkinAcquireMemoEntry
{
	UINT64 cacheGeneration = 0;
	UINT64 pendingClearGeneration = 0;
	ID3D12Resource *originalResource = nullptr;
	UINT64 requiredByteWidth = 0;
	UINT stride = 0;
	UINT elementCount = 0;
	UINT64 originalViewBytes = 0;
	IUnknown *commandListIdentity = nullptr;
	ID3D12Resource *resizedResource = nullptr;
	ID3D12Resource *vertexResource = nullptr;
	ID3D12DescriptorHeap *descriptorHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE descriptorCpu = {};
	UINT ringSlot = 0;
	LONG lastTouchPresent = -1;

	void ReleaseRefs()
	{
		if (resizedResource) {
			resizedResource->Release();
			resizedResource = nullptr;
		}
		if (vertexResource) {
			vertexResource->Release();
			vertexResource = nullptr;
		}
		if (descriptorHeap) {
			descriptorHeap->Release();
			descriptorHeap = nullptr;
		}
	}

	~TlsPreSkinAcquireMemoEntry()
	{
		if (!DX12DescriptorHeapShadowUtils::IsDllShutdownInProgress())
			ReleaseRefs();
	}
};

struct PreSkinFenceSnapshot
{
	ID3D12Fence *fence = nullptr;
	UINT64 completedValue = 0;
};

struct CachedDispatchSrvSlotHash
{
	UINT reg = 0;
	bool found = false;
	uint32_t descriptorHash = 0;
};

struct CachedPreSkinBindingKeys
{
	UINT64 generation = 0;
	const Bunny::TextureOverrideConfig *config = nullptr;
	std::wstring outputBindingKey;
	std::wstring paletteBindingKey;
};

struct DX12PaletteOnlyFastNegMemoEntry
{
	UINT64 generation = 0;
	UINT64 resolveEpoch = 0;
	UINT64 stickyInsertGen = 0;
	uint64_t shaderHash = 0;
	UINT64 probeKey = 0;
	UINT64 heapVersion = 0;
};

struct DX12PaletteOnlyNegativeMemoEntry
{
	UINT64 generation = 0;
	UINT64 resolveEpoch = 0;
	UINT64 stickyInsertGen = 0;
	uint64_t shaderHash = 0;
	UINT64 bindingKey = 0;
};

struct TlsGpuVaSlot
{
	ID3D12Resource *resource = nullptr;
	UINT64 resolveEpoch = 0;
	UINT64 cacheGen = 0;
	UINT64 gpuVa = 0;
};

struct TlsOutputResizeRegMemo
{
	LONG presentCount = -1;
	UINT64 clearGeneration = 0;
	IUnknown *commandListIdentity = nullptr;
	ID3D12Resource *originalResource = nullptr;
	ID3D12Resource *resizedResource = nullptr;
	UINT64 originalGpuVa = 0;
	UINT64 resizedGpuVa = 0;
	UINT64 originalByteWidth = 0;
	UINT64 resizedByteWidth = 0;
	UINT stride = 0;
	uint64_t producerTag = 0;
};
} // namespace

static void RegisterPreSkinOutputResizeInternal(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource, ID3D12Resource *resizedResource,
	UINT64 cachedOriginalGpuVa, UINT64 cachedResizedGpuVa,
	UINT64 originalByteWidth, UINT64 resizedByteWidth, UINT stride,
	uint64_t producerTag = 0);

static bool MatchesPreSkinActiveBaseline(
	const DX12PreSkinActiveBaselineEntry &baseline,
	const DX12ActivePreSkinTextureOverride &active)
{
	return baseline.outputResource == active.outputResource &&
		baseline.outputByteWidth == active.outputByteWidth &&
		baseline.outputStride == active.outputStride &&
		baseline.rootParameterIndex == active.producer.rootParameterIndex &&
		baseline.rangeIndex == active.producer.rangeIndex &&
		baseline.shaderRegister == active.producer.shaderRegister &&
		baseline.descriptorOffset == active.producer.descriptorOffset &&
		baseline.outputResourceFactsValid == active.outputResourceFactsValid &&
		baseline.outputGpuVirtualAddress == active.outputGpuVirtualAddress &&
		baseline.outputResourceWidth == active.outputResourceWidth;
}

static bool HasAnyPreSkinRedirectTargetRangeLocked()
{
	if (!gPreSkinRedirectTargetRangesBySection.empty())
		return true;
	for (const auto &item : gPreSkinActivePublishedBaseline) {
		if (item.second.outputResourceFactsValid && item.second.outputResourceWidth)
			return true;
	}
	return false;
}

static void PublishActiveAndTargetBoundsLocked()
{
	PreSkinRedirectBoundsSummary summary;
	for (const auto &item : gPreSkinRedirectTargetRangesBySection)
		AccumulatePreSkinRedirectBounds(&summary, item.second.gpuVirtualAddress, item.second.width);
	for (const auto &item : gPreSkinActivePublishedBaseline) {
		if (item.second.outputResourceFactsValid && item.second.outputResourceWidth) {
			AccumulatePreSkinRedirectBounds(
				&summary, item.second.outputGpuVirtualAddress, item.second.outputResourceWidth);
		}
	}
	PublishPreSkinRedirectSourceBounds(
		PreSkinRedirectBoundsSource::ActiveAndTargetRanges, summary);
}

static void StorePreSkinActiveBaselineLocked(
	const std::wstring &section,
	const DX12ActivePreSkinTextureOverride &active)
{
	DX12PreSkinActiveBaselineEntry &entry = gPreSkinActivePublishedBaseline[section];
	entry.outputResource = active.outputResource;
	entry.outputByteWidth = active.outputByteWidth;
	entry.outputStride = active.outputStride;
	entry.rootParameterIndex = active.producer.rootParameterIndex;
	entry.rangeIndex = active.producer.rangeIndex;
	entry.shaderRegister = active.producer.shaderRegister;
	entry.descriptorOffset = active.producer.descriptorOffset;
	entry.outputGpuVirtualAddress = active.outputGpuVirtualAddress;
	entry.outputResourceWidth = active.outputResourceWidth;
	entry.outputResourceFactsValid = active.outputResourceFactsValid;
	entry.seenInCurrentFrame = true;
	gHasPreSkinActiveBaselineFast.store(1u, std::memory_order_release);
}

static void ErasePreSkinActiveBaselineByGpuVa(UINT64 originalGpuVa)
{
	if (!originalGpuVa || gHasPreSkinActiveBaselineFast.load(std::memory_order_acquire) == 0)
		return;
	bool activeChanged = false;
	bool rangeChanged = false;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinLock, "Lock.preSkinExclusive");
	for (auto it = gPreSkinActivePublishedBaseline.begin();
		 it != gPreSkinActivePublishedBaseline.end();) {
		if (it->second.outputResourceFactsValid &&
			it->second.outputGpuVirtualAddress == originalGpuVa) {
			activeChanged = true;
			if (it->second.outputResourceWidth)
				rangeChanged = true;
			it = gPreSkinActivePublishedBaseline.erase(it);
		} else {
			++it;
		}
	}
	if (activeChanged) {
		gHasPreSkinActiveBaselineFast.store(
			gPreSkinActivePublishedBaseline.empty() ? 0u : 1u,
			std::memory_order_release);
		if (!HasAnyPreSkinRedirectTargetRangeLocked()) {
			InterlockedExchange(&gHasPreSkinRedirectTargetRangesFast, 0);
			SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitRedirectTargetRanges, false);
		}
		if (rangeChanged) {
			PublishActiveAndTargetBoundsLocked();
			gPreSkinRedirectRangeGeneration.fetch_add(1, std::memory_order_release);
		}
		BumpPreSkinActiveGeneration();
	}
	ReleaseSRWLockExclusive(&gPreSkinLock);
}

void DX12ModForgetPreSkinActiveBaselineForResource(ID3D12Resource *resource)
{
	if (!resource || gHasPreSkinActiveBaselineFast.load(std::memory_order_acquire) == 0)
		return;
	bool activeChanged = false;
	bool rangeChanged = false;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinLock, "Lock.preSkinExclusive");
	for (auto it = gPreSkinActivePublishedBaseline.begin();
		 it != gPreSkinActivePublishedBaseline.end();) {
		if (it->second.outputResource == resource) {
			activeChanged = true;
			if (it->second.outputResourceFactsValid && it->second.outputResourceWidth)
				rangeChanged = true;
			it = gPreSkinActivePublishedBaseline.erase(it);
		} else {
			++it;
		}
	}
	if (activeChanged) {
		gHasPreSkinActiveBaselineFast.store(
			gPreSkinActivePublishedBaseline.empty() ? 0u : 1u,
			std::memory_order_release);
		if (!HasAnyPreSkinRedirectTargetRangeLocked()) {
			InterlockedExchange(&gHasPreSkinRedirectTargetRangesFast, 0);
			SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitRedirectTargetRanges, false);
		}
		if (rangeChanged) {
			PublishActiveAndTargetBoundsLocked();
			gPreSkinRedirectRangeGeneration.fetch_add(1, std::memory_order_release);
		}
		BumpPreSkinActiveGeneration();
	}
	ReleaseSRWLockExclusive(&gPreSkinLock);
}

static void PublishPreSkinRedirectTargetRangeLocked(
	const std::wstring &section,
	const DX12ActivePreSkinTextureOverride &active,
	bool suppressBump = false)
{
	if (active.outputResource && active.outputResourceFactsValid &&
		active.outputResourceWidth) {
		// Publish the whole backing extent. The in-place view expansion path
		// (ExpandInPlaceVertexBufferView) resolves the bound VA to a resource
		// first and then requires it to be this output resource, so a view can
		// only ever be expanded while it points inside this range.
		DX12PreSkinRedirectTargetRange &range =
			gPreSkinRedirectTargetRangesBySection[section];
		const bool unchanged =
			range.gpuVirtualAddress == active.outputGpuVirtualAddress &&
			range.width == active.outputResourceWidth;
		range.gpuVirtualAddress = active.outputGpuVirtualAddress;
		range.width = active.outputResourceWidth;
		if (!unchanged)
			PublishActiveAndTargetBoundsLocked();
		InterlockedExchange(&gHasPreSkinRedirectTargetRangesFast, 1);
		SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitRedirectTargetRanges, true);
		if (!suppressBump && !unchanged)
			gPreSkinRedirectRangeGeneration.fetch_add(1, std::memory_order_release);
		return;
	}
	if (active.outputResource) {
		// The extent cannot be enumerated, so the IA bind gate can never prove
		// "this bind cannot be redirected" from the range set. Latch the
		// conservative escape instead of silently dropping a live target.
		InterlockedExchange(&gHasUnenumerablePreSkinRedirectTargets, 1);
		SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitUnenumerable, true);
	}
}

static void RemovePreSkinRedirectTargetRangeLocked(
	const std::wstring &section, bool suppressBump = false)
{
	auto found = gPreSkinRedirectTargetRangesBySection.find(section);
	if (found == gPreSkinRedirectTargetRangesBySection.end())
		return;
	gPreSkinRedirectTargetRangesBySection.erase(found);
	PublishActiveAndTargetBoundsLocked();
	if (!HasAnyPreSkinRedirectTargetRangeLocked()) {
		InterlockedExchange(&gHasPreSkinRedirectTargetRangesFast, 0);
		SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitRedirectTargetRanges, false);
	}
	if (!suppressBump)
		gPreSkinRedirectRangeGeneration.fetch_add(1, std::memory_order_release);
}


static void MoveActivePreSkinTextureOverrideResourceInternalLocked(
	const std::wstring &section, DX12ActivePreSkinTextureOverride *active,
	std::vector<ID3D12Resource*> *releaseResources,
	bool suppressRangeBump)
{
	if (!active)
		return;
	RemovePreSkinRedirectTargetRangeLocked(section, suppressRangeBump);
	// Plan fix C: keep the output-resource reverse index in sync.
	if (active->outputResource) {
		auto indexIt = gPreSkinProducerSectionsByOutputResource.find(active->outputResource);
		if (indexIt != gPreSkinProducerSectionsByOutputResource.end()) {
			std::vector<std::wstring> &sections = indexIt->second;
			sections.erase(std::remove(sections.begin(), sections.end(), section), sections.end());
			if (sections.empty())
				gPreSkinProducerSectionsByOutputResource.erase(indexIt);
		}
		if (releaseResources)
			releaseResources->push_back(active->outputResource);
		active->outputResource = nullptr;
	}
	active->outputByteWidth = 0;
	active->outputStride = 0;
	active->outputGpuVirtualAddress = 0;
	active->outputResourceWidth = 0;
	active->outputResourceFactsValid = false;
}


void MoveActivePreSkinTextureOverrideResourceLocked(
	const std::wstring &section, DX12ActivePreSkinTextureOverride *active,
	std::vector<ID3D12Resource*> *releaseResources)
{
	MoveActivePreSkinTextureOverrideResourceInternalLocked(
		section, active, releaseResources, false);
}


void ReleaseMovedPreSkinResources(std::vector<ID3D12Resource*> *resources)
{
	if (!resources)
		return;
	for (ID3D12Resource *resource : *resources) {
		if (resource)
			resource->Release();
	}
	resources->clear();
}


void ClearActivePreSkinTextureOverridesLocked(
	std::vector<ID3D12Resource*> *releaseResources)
{
	// Occupancy and sampled-section-set membership are not the same thing: a
	// section that match_cs also confirmed stays in the sampled set after this
	// clear, so a verdict keyed on that set must survive the per-frame clear.
	bool sectionSetChanged = false;
	bool activeChanged = false;
	bool rangeChanged = false;

	// Drop any baseline section that was not re-published during the frame that
	// just ended so disappeared targets invalidate caches promptly.
	for (auto it = gPreSkinActivePublishedBaseline.begin();
		 it != gPreSkinActivePublishedBaseline.end();) {
		if (!it->second.seenInCurrentFrame) {
			activeChanged = true;
			if (it->second.outputResourceFactsValid && it->second.outputResourceWidth)
				rangeChanged = true;
			it = gPreSkinActivePublishedBaseline.erase(it);
		} else {
			it->second.seenInCurrentFrame = false;
			++it;
		}
	}

	for (auto &item : gActivePreSkinTextureOverrides) {
		if (gConfirmedPreSkinSections.find(item.first) == gConfirmedPreSkinSections.end())
			sectionSetChanged = true;
		auto baseIt = gPreSkinActivePublishedBaseline.find(item.first);
		const bool coveredByBaseline =
			baseIt != gPreSkinActivePublishedBaseline.end() &&
			MatchesPreSkinActiveBaseline(baseIt->second, item.second);
		if (!coveredByBaseline) {
			activeChanged = true;
			if (item.second.outputResourceFactsValid && item.second.outputResourceWidth)
				rangeChanged = true;
		}
		MoveActivePreSkinTextureOverrideResourceInternalLocked(
			item.first, &item.second, releaseResources, coveredByBaseline);
	}
	gActivePreSkinTextureOverrides.clear();
	gPreSkinProducerSectionsByOutputResource.clear();
	InterlockedExchange(&gHasActivePreSkinTextureOverridesFast, 0);
	gHasPreSkinActiveBaselineFast.store(
		gPreSkinActivePublishedBaseline.empty() ? 0u : 1u,
		std::memory_order_release);
	PublishActiveAndTargetBoundsLocked();
	if (!HasAnyPreSkinRedirectTargetRangeLocked()) {
		InterlockedExchange(&gHasPreSkinRedirectTargetRangesFast, 0);
		SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitRedirectTargetRanges, false);
	}
	// This clears only the transient producer publication. Never clear
	// gPreSkinOutputResizeCache here: Present calls this function every frame,
	// while DX12 may record the corresponding consumer draw after that Present.
	// DLSS FG and NVIDIA capture widen this window. The consumer must fall back
	// to the fence-owned cache in DX12ModResolvePreSkinOutputResizeCacheByGpuVa.
	DX12ModClearPreSkinOutputResizeMap();
	if (rangeChanged)
		gPreSkinRedirectRangeGeneration.fetch_add(1, std::memory_order_release);
	if (activeChanged)
		BumpPreSkinActiveGeneration();
	if (sectionSetChanged)
		BumpPreSkinSectionSetGeneration();
}


void StoreActivePreSkinTextureOverrideLocked(
	const std::wstring &section, const DX12ActivePreSkinTextureOverride &active,
	std::vector<ID3D12Resource*> *releaseResources)
{
	// Do not use frame-local recording order as match_cs proof. Once the actual
	// PreSkin producer has matched, retain the section until configuration reload
	// so draws recorded across a Present or on another command list remain valid.
	const bool newlyConfirmed = gConfirmedPreSkinSections.insert(section).second;
	if (newlyConfirmed) {
		InterlockedExchange(&gHasConfirmedPreSkinSectionsFast, 1);
		// The sampled section set gains this name here and only here: every
		// path that fills the active map confirms first, so adding the map
		// entry itself cannot introduce a name the set did not already hold.
		BumpPreSkinSectionSetGeneration();
	}
	auto existing = gActivePreSkinTextureOverrides.find(section);
	const DX12ActivePreSkinTextureOverride *existingPtr =
		existing != gActivePreSkinTextureOverrides.end() ? &existing->second : nullptr;
	// Plan fix G: the pre-skin dispatch publishes the same output buffer
	// identity every frame (the GPU rewrites its contents, but the active
	// entry - buffer, byte width, stride, producer slot layout - is stable).
	// Only bump the active generation when that identity actually changed;
	// bumping every frame invalidated the per-draw replay gate and the
	// per-slot pre-skin redirect negative caches, forcing the full GPUVA
	// lookup chain on every matching draw every frame.
	const bool sameContent = existingPtr &&
		existingPtr->outputResource == active.outputResource &&
		existingPtr->outputByteWidth == active.outputByteWidth &&
		existingPtr->outputStride == active.outputStride &&
		existingPtr->producer.rootParameterIndex == active.producer.rootParameterIndex &&
		existingPtr->producer.rangeIndex == active.producer.rangeIndex &&
		existingPtr->producer.shaderRegister == active.producer.shaderRegister &&
		existingPtr->producer.descriptorOffset == active.producer.descriptorOffset;
	if (sameContent) {
		// Keep the existing identity and generation, while releasing the old
		// reference after replacing the published metadata.
		ID3D12Resource *oldResource = existingPtr->outputResource;
		// The output identity is unchanged, so the cached resource facts and
		// the expanded-range snapshot entry carry over as-is.
		DX12ActivePreSkinTextureOverride stored = active;
		stored.outputGpuVirtualAddress = existingPtr->outputGpuVirtualAddress;
		stored.outputResourceWidth = existingPtr->outputResourceWidth;
		stored.outputResourceFactsValid = existingPtr->outputResourceFactsValid;
		gActivePreSkinTextureOverrides[section] = stored;
		auto baseIt = gPreSkinActivePublishedBaseline.find(section);
		if (baseIt != gPreSkinActivePublishedBaseline.end())
			baseIt->second.seenInCurrentFrame = true;
		if (releaseResources && oldResource)
			releaseResources->push_back(oldResource);
		return;
	}
	DX12ActivePreSkinTextureOverride stored = active;
	CachePreSkinOutputResourceFacts(&stored);
	auto baseIt = gPreSkinActivePublishedBaseline.find(section);
	const bool matchesBaseline =
		existing == gActivePreSkinTextureOverrides.end() &&
		baseIt != gPreSkinActivePublishedBaseline.end() &&
		MatchesPreSkinActiveBaseline(baseIt->second, stored);
	const bool sameBaselineRange =
		baseIt != gPreSkinActivePublishedBaseline.end() &&
		baseIt->second.outputResourceFactsValid == stored.outputResourceFactsValid &&
		baseIt->second.outputGpuVirtualAddress == stored.outputGpuVirtualAddress &&
		baseIt->second.outputResourceWidth == stored.outputResourceWidth;
	if (existing != gActivePreSkinTextureOverrides.end())
		MoveActivePreSkinTextureOverrideResourceInternalLocked(
			section, &existing->second, releaseResources, sameBaselineRange);
	InterlockedExchange(&gHasActivePreSkinTextureOverridesFast, 1);
	gActivePreSkinTextureOverrides[section] = stored;
	// Plan fix C: publish the reverse index entry for the new output resource.
	if (stored.outputResource) {
		gPreSkinProducerSectionsByOutputResource[stored.outputResource].push_back(section);
	}
	StorePreSkinActiveBaselineLocked(section, stored);
	PublishPreSkinRedirectTargetRangeLocked(section, stored, sameBaselineRange);
	const bool gapObserved =
		gPreSkinActiveGapObserved.exchange(false, std::memory_order_acq_rel);
	if (!matchesBaseline || gapObserved)
		BumpPreSkinActiveGeneration();
}


bool DX12ModMayNeedPreSkinIaViewExpansion(
	const D3D12_VERTEX_BUFFER_VIEW *views, const bool *hasViews, UINT count)
{
	if (!views || !hasViews || !count)
		return false;
	// A bound view can only reach the in-place view expansion path while it
	// points inside an active pre-skin output extent. The snapshot holds exactly
	// those extents (usually zero to a handful), so the common case is a single
	// lock-free flag read instead of a locked full-table scan with per-entry COM
	// calls - and, for the IA bind gate, instead of the whole redirect walk.
	if (std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasPreSkinRedirectTargetRangesFast))
			.load(std::memory_order_acquire) == 0)
		return false;

	auto rangeMatchesViews = [&](UINT64 va, UINT64 width) -> bool {
		if (!va || !width)
			return false;
		for (UINT slot = 0; slot < count; ++slot) {
			if (!hasViews[slot] || views[slot].BufferLocation < va)
				continue;
			if (views[slot].BufferLocation - va < width)
				return true;
		}
		return false;
	};

	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinLock, "Lock.preSkinShared");
	for (const auto &item : gPreSkinRedirectTargetRangesBySection) {
		if (rangeMatchesViews(item.second.gpuVirtualAddress, item.second.width)) {
			ReleaseSRWLockShared(&gPreSkinLock);
			return true;
		}
	}
	for (const auto &item : gPreSkinActivePublishedBaseline) {
		if (item.second.outputResourceFactsValid &&
			rangeMatchesViews(
				item.second.outputGpuVirtualAddress,
				item.second.outputResourceWidth)) {
			ReleaseSRWLockShared(&gPreSkinLock);
			return true;
		}
	}
	ReleaseSRWLockShared(&gPreSkinLock);
	return false;
}


bool DX12ModFindActivePreSkinProducerForOutput(
	ID3D12Resource *outputResource, UINT64 outputByteWidth, UINT outputStride,
	DX12ModPreSkinProducerSummary *summary)
{
	if (summary)
		*summary = DX12ModPreSkinProducerSummary();
	if (!outputResource || !summary || !DX12RuntimeState::IsModsMasterEnabled())
		return false;

	bool found = false;
	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinLock, "Lock.preSkinShared");
	// Plan fix C: O(1) reverse-index lookup instead of a locked linear scan
	// of the whole active table (which the pre-skin IA replay path hit once
	// per VB slot per matching draw).
	auto indexIt = gPreSkinProducerSectionsByOutputResource.find(outputResource);
	if (indexIt != gPreSkinProducerSectionsByOutputResource.end()) {
		for (const std::wstring &section : indexIt->second) {
			auto item = gActivePreSkinTextureOverrides.find(section);
			if (item == gActivePreSkinTextureOverrides.end())
				continue;
			const DX12ActivePreSkinTextureOverride &active = item->second;
			if (outputByteWidth && active.outputByteWidth &&
			    outputByteWidth != active.outputByteWidth)
				continue;
			if (outputStride && active.outputStride &&
			    outputStride != active.outputStride)
				continue;
			summary->rootParameterIndex = active.producer.rootParameterIndex;
			summary->rangeIndex = active.producer.rangeIndex;
			summary->shaderRegister = active.producer.shaderRegister;
			summary->registerSpace = active.producer.registerSpace;
			summary->descriptorOffset = active.producer.descriptorOffset;
			summary->rootDescriptor = active.producer.rootDescriptor;
			summary->gpuVirtualAddress = active.producer.gpuVirtualAddress;
			summary->descriptor = active.producer.descriptor;
			summary->hasDescriptor = active.producer.hasDescriptor;
			summary->outputByteWidth = active.outputByteWidth;
			summary->outputStride = active.outputStride;
			found = true;
			break;
		}
	}
	if (!found && gHasPreSkinActiveBaselineFast.load(std::memory_order_acquire) != 0) {
		for (const auto &item : gPreSkinActivePublishedBaseline) {
			if (item.second.outputResource == outputResource) {
				gPreSkinActiveGapObserved.store(true, std::memory_order_release);
				break;
			}
		}
	}
	ReleaseSRWLockShared(&gPreSkinLock);
	return found;
}


UINT64 HashWideString(UINT64 key, const std::wstring &text)
{
	for (wchar_t ch : text) {
		key = HashCombine64(key, static_cast<UINT64>(ch & 0xffff));
	}
	return key;
}


UINT64 HashComputeBindingLayout(
	UINT64 key, const DX12CurrentComputeUavBinding &binding, bool includeDescriptorHash)
{
	key = HashCombine64(key, binding.rootParameterIndex);
	key = HashCombine64(key, binding.rangeIndex);
	key = HashCombine64(key, binding.shaderRegister);
	key = HashCombine64(key, binding.registerSpace);
	key = HashCombine64(key, binding.descriptorOffset);
	key = HashCombine64(key, binding.descriptor.viewDimension);
	key = HashCombine64(key, binding.descriptor.viewFormat);
	key = HashCombine64(key, binding.descriptor.firstElement);
	key = HashCombine64(key, binding.descriptor.numElements);
	key = HashCombine64(key, binding.descriptor.structureByteStride);
	key = HashCombine64(key, binding.descriptor.bufferViewOffset);
	key = HashCombine64(key, binding.descriptor.bufferViewBytes);
	key = HashCombine64(key, binding.descriptor.cbvSize);
	key = HashCombine64(key, DescriptorViewSize(binding.descriptor));
	if (includeDescriptorHash)
		key = HashCombine64(key, HashComputeBufferBinding(binding));
	return key;
}


uint64_t HashComputeCbvLayoutList(
	const std::vector<DX12CurrentComputeUavBinding> &cbvs)
{
	uint64_t key = 0xb5316b20a34bf779ull;
	key = HashCombine64(key, cbvs.size());
	for (const DX12CurrentComputeUavBinding &cbv : cbvs)
		key = HashComputeBindingLayout(key, cbv, false);
	return key;
}


UINT64 MakePreSkinDescriptorPatchAbortCacheKey(
	const Bunny::TextureOverrideConfig &config,
	const std::vector<DX12PreSkinSrvReplacementBinding> &srvReplacements,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs)
{
	UINT64 key = HashCombine64(
		gPreSkinSrvCacheGeneration.load(std::memory_order_relaxed),
		0x7d9a4c6b2f1e8351ull);
	key = HashWideString(key, config.section);
	key = HashCombine64(key, srvReplacements.size());
	for (const DX12PreSkinSrvReplacementBinding &replacement : srvReplacements) {
		key = HashCombine64(key, replacement.replaceSlot);
		key = HashCombine64(key, replacement.shaderRegister);
		key = HashWideString(key, replacement.resource);
	}
	key = HashCombine64(key, srvs.size());
	for (const DX12CurrentComputeUavBinding &srv : srvs)
		key = HashComputeBindingLayout(key, srv, true);
	key = HashCombine64(key, HashComputeCbvLayoutList(cbvs));
	return key;
}


void StorePreSkinDescriptorPatchAbort(UINT64 key)
{
	AcquireSRWLockExclusive(&gPreSkinDescriptorPatchAbortLock);
	if (gPreSkinDescriptorPatchAbortCache.size() > 1024)
		gPreSkinDescriptorPatchAbortCache.clear();
	gPreSkinDescriptorPatchAbortCache.insert(key);
	ReleaseSRWLockExclusive(&gPreSkinDescriptorPatchAbortLock);
}


void StorePreSkinSrvProbeNegative(UINT64 stableNegativeKey)
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinSrvProbeCacheLock, "Lock.srvProbeCacheExclusive");
	if (gPreSkinSrvNegativeCache.size() > 1024)
		gPreSkinSrvNegativeCache.clear();
	gPreSkinSrvNegativeCache.insert(stableNegativeKey);
	ReleaseSRWLockExclusive(&gPreSkinSrvProbeCacheLock);
}


void StorePreSkinSrvProbePositive(
	UINT64 stableNegativeKey,
	const DX12PreSkinSrvPositiveCacheValue &value)
{
	decltype(gPreSkinSrvPositiveCache) discarded;
	DX12PreSkinSrvPositiveCacheValue previous;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinSrvProbeCacheLock, "Lock.srvProbeCacheExclusive");
	if (gPreSkinSrvPositiveCache.size() > 512)
		discarded.swap(gPreSkinSrvPositiveCache);
	auto &entry = gPreSkinSrvPositiveCache[stableNegativeKey];
	std::swap(previous, entry);
	entry = value;
	ReleaseSRWLockExclusive(&gPreSkinSrvProbeCacheLock);
}


UINT64 MakePreSkinSrvStableProbeCacheKey(
	const DX12CurrentComputeUavBinding &srv,
	const Bunny::TextureOverrideConfig &config,
	UINT64 srvByteWidth)
{
	UINT64 key = 14695981039346656037ull;
	auto append = [&key](UINT64 value) {
		for (size_t i = 0; i < sizeof(value); ++i) {
			key ^= static_cast<unsigned char>((value >> (i * 8)) & 0xff);
			key *= 1099511628211ull;
		}
	};
	append(gPreSkinSrvCacheGeneration.load(std::memory_order_relaxed));
	append(static_cast<UINT64>(srv.rootParameterIndex));
	append(static_cast<UINT64>(srv.rangeIndex));
	append(static_cast<UINT64>(srv.shaderRegister));
	append(static_cast<UINT64>(srv.registerSpace));
	append(static_cast<UINT64>(srv.descriptorOffset));
	append(static_cast<UINT64>(srv.descriptor.viewDimension));
	append(static_cast<UINT64>(srv.descriptor.structureByteStride));
	append(srvByteWidth);
	// Deliberately NOT part of the key: srv.descriptor.gpuVirtualAddress and
	// srv.descriptor.resource. The game rewrites its descriptor arena every
	// frame, so those fields change per frame even when the same logical slot
	// is bound; including them made this "stable" cache miss every frame and
	// forced EnsureLoadedResourceForPreSkin + EnsureResourceSrvLocked to run
	// on every apply. The probe outcome depends only on the slot layout and
	// view shape plus the mod config (the replacement SRV always comes from
	// the mod's own resource), never on which game resource happens to be
	// bound at the slot - the mod replaces the slot wholesale.
	for (wchar_t ch : config.section) {
		key ^= static_cast<unsigned char>(ch & 0xff);
		key *= 1099511628211ull;
		key ^= static_cast<unsigned char>((ch >> 8) & 0xff);
		key *= 1099511628211ull;
	}
	return key;
}


// Bump helper for the sharded active-replacement table (see
// DX12PreSkinReplacementShard): inserts/erases only touch the owning
// command list's shard, so only that shard's generation is bumped. Other
// lists' restore TLS negative caches stay valid and off the lock.
void BumpPreSkinReplacementShardMutation(
	DX12PreSkinReplacementShard *shard)
{
	shard->mutationGeneration.fetch_add(1, std::memory_order_release);
}


bool IsPreSkinOutputResizeCacheEntryReusable(
	const DX12PreSkinOutputResizeCacheEntry &entry)
{
	if (!entry.pendingCommandLists.empty())
		return false;
	for (const auto &completion : entry.completionPoints) {
		if (completion.fence && completion.value &&
		    completion.fence->GetCompletedValue() < completion.value)
			return false;
	}
	return true;
}


void TrackPreSkinOutputResizeCacheEntryUse(
	DX12PreSkinOutputResizeCacheEntry *entry,
	IUnknown *commandListIdentity)
{
	if (!entry)
		return;
	if (commandListIdentity &&
	    std::find(entry->pendingCommandLists.begin(),
		entry->pendingCommandLists.end(), commandListIdentity) ==
		entry->pendingCommandLists.end()) {
		entry->pendingCommandLists.push_back(commandListIdentity);
		InterlockedExchange(
			&gHasPendingPreSkinOutputResizeSubmissionWorkFast, 1);
	}
}


void ReleasePreSkinOutputResizeCacheEntry(
	DX12PreSkinOutputResizeCacheEntry *entry)
{
	if (!entry)
		return;
	if (entry->originalResource)
		entry->originalResource->Release();
	if (entry->resizedResource)
		entry->resizedResource->Release();
	if (entry->vertexResource)
		entry->vertexResource->Release();
	if (entry->descriptorHeap)
		entry->descriptorHeap->Release();
	for (auto &completion : entry->completionPoints) {
		if (completion.fence)
			completion.fence->Release();
	}
	*entry = DX12PreSkinOutputResizeCacheEntry();
}


// Bumped whenever the resize cache entry set changes (create/evict/clear).
// Guards the TLS fast path in DX12ModResolvePreSkinOutputResizeCacheByGpuVa.
inline static volatile LONG64 gPreSkinOutputResizeCacheGeneration = 0;
inline static volatile LONG64 gPreSkinOutputResizeEvictEpoch = 1;
// Bumped whenever any command list is detached from pendingCommandLists (submit/abandon/clear).
// Guards the TLS acquire memo in AcquirePreSkinOutputResizeCacheEntry so fence tracking never drops a list.
inline static volatile LONG64 gPreSkinOutputResizePendingClearGeneration = 1;

static void BumpPreSkinOutputResizeCacheGeneration()
{
	InterlockedIncrement64(&gPreSkinOutputResizeCacheGeneration);
}

static void BumpPreSkinOutputResizeEvictEpoch()
{
	InterlockedIncrement64(&gPreSkinOutputResizeEvictEpoch);
}

static void BumpPreSkinOutputResizePendingClearGeneration()
{
	InterlockedIncrement64(&gPreSkinOutputResizePendingClearGeneration);
}

static void ClearPreSkinOutputResizeBaselineAndBump();
static void ErasePreSkinOutputResizeBaselineAndBump(UINT64 originalGpuVa);
void BumpPreSkinOutputResizeGeneration();
extern void DX12BumpTlsDirectPreSkinBufferClearEpoch();
extern void DX12EvictIdlePersistentCopyBuffers(UINT64 currentPresent);

inline constexpr LONG PreSkinOutputResizeCacheIdlePresentLimit = 10800;
inline constexpr LONG PreSkinOutputResizeCacheTouchRefreshInterval = 120;

static std::atomic<uint64_t> gTlsAcquireMemoClearEpoch{1};
static std::atomic<uint64_t> gTlsPreSkinResolveClearEpoch{1};
// Guarded by gPreSkinOutputResizeCacheLock.
static std::map<DX12PreSkinOutputResizeCacheIdentity, LONG> gPreSkinOutputResizeCacheLastPresent;

static void RebuildPreSkinOutputResizeCacheRangesLocked();

static void BumpPreSkinOutputResizeTlsClearEpochs()
{
	gTlsAcquireMemoClearEpoch.fetch_add(1, std::memory_order_release);
	gTlsPreSkinResolveClearEpoch.fetch_add(1, std::memory_order_release);
}

// 32-slot direct-mapped TLS cache for per-bind output-resize resolution,
// checked BEFORE DX12ResolveBufferResourceByGpuVa. Keying on
// (viewGpuVa, gBufferResolveInvalidationEpochAtomic, cacheGeneration, resizeGeneration)
// guarantees the GPUVA owner has not changed (VA-reuse safe) and the resize
// cache/map set has not changed, skipping both the owner resolve and the
// exclusive cache scan on hits (positive and negative).
struct TlsPreSkinResizeResolveSlot
{
	UINT64 viewGpuVa = 0;
	UINT64 resolveEpoch = 0;
	UINT64 cacheGeneration = 0;
	UINT64 resizeGeneration = 0;
	ID3D12Resource *vertexResource = nullptr; // retained (nullptr => cached negative)
	UINT64 originalGpuVa = 0;
	UINT64 originalByteWidth = 0;
	UINT64 resizedGpuVa = 0;
	UINT64 resizedByteWidth = 0;
	UINT64 sourceOffset = 0;
	UINT stride = 0;
	uint64_t producerTag = 0;
	bool valid = false;
	bool hadOwner = false;
	LONG lastTouchPresent = -1;

	void ResetResource()
	{
		if (vertexResource) {
			vertexResource->Release();
			vertexResource = nullptr;
		}
	}
};

struct TlsPreSkinResizeResolveTable
{
	static constexpr size_t kSlotCount = 512;
	static constexpr size_t kSlotMask = kSlotCount - 1;
	std::array<TlsPreSkinResizeResolveSlot, kSlotCount> slots = {};

	static size_t SlotIndex(UINT64 gpuVa)
	{
		const UINT64 key = gpuVa >> 6;
		return static_cast<size_t>(key ^ (key >> 9) ^ (key >> 18)) & kSlotMask;
	}

	void Clear()
	{
		for (auto &slot : slots) {
			slot.ResetResource();
			slot.valid = false;
		}
	}

	~TlsPreSkinResizeResolveTable()
	{
		Clear();
	}
};
thread_local TlsPreSkinResizeResolveTable tlsPreSkinResizeResolveTable;


void ClearPreSkinOutputResizeCache()
{
	std::vector<DX12PreSkinOutputResizeCacheEntry> releaseEntries;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
	releaseEntries.reserve(gPreSkinOutputResizeCache.size());
	for (auto &item : gPreSkinOutputResizeCache)
		releaseEntries.push_back(item.second);
	gPreSkinOutputResizeCache.clear();
	gPreSkinOutputResizeCacheLastPresent.clear();
	gPreSkinOutputResizeCacheUseSerial = 0;
	InterlockedExchange(
		&gHasPendingPreSkinOutputResizeSubmissionWorkFast, 0);
	InterlockedExchange(&gHasPreSkinOutputResizeCacheEntriesFast, 0);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeCacheEntries, false);
	ClearPreSkinOutputResizeCacheRangesLocked();
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
	BumpPreSkinOutputResizeCacheGeneration();
	BumpPreSkinOutputResizeEvictEpoch();
	BumpPreSkinOutputResizePendingClearGeneration();
	BumpPreSkinOutputResizeTlsClearEpochs();
	DX12BumpTlsDirectPreSkinBufferClearEpoch();
	ClearPreSkinOutputResizeBaselineAndBump();
	tlsPreSkinResizeResolveTable.Clear();
	for (DX12PreSkinOutputResizeCacheEntry &entry : releaseEntries)
		ReleasePreSkinOutputResizeCacheEntry(&entry);
}


// Widest extent the resize-cache match can ever accept for one entry:
// sourceOffset must stay below both the readable window (originalViewBytes when
// known, the resource width otherwise) and the required width. Publishing the
// maximum of the three is therefore a superset of that window, which is what
// the lock-free IA bind gate needs. originalViewBytes is only learned from the
// producer, so it can grow after the entry was created; the publish helper only
// ever widens, so re-publishing is always safe.
static UINT64 PreSkinOutputResizeCacheRangeWidth(
	const DX12PreSkinOutputResizeCacheEntry &entry, UINT64 requiredByteWidth)
{
	UINT64 width = entry.originalByteWidth > requiredByteWidth ?
		entry.originalByteWidth : requiredByteWidth;
	if (entry.originalViewBytes > width)
		width = entry.originalViewBytes;
	return width;
}


bool AcquirePreSkinOutputResizeCacheEntry(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource,
	UINT64 requiredByteWidth, UINT stride, UINT elementCount,
	UINT64 originalViewBytes,
	ID3D12Resource **resizedResourceOut,
	ID3D12Resource **vertexResourceOut,
	ID3D12DescriptorHeap **descriptorHeapOut,
	D3D12_CPU_DESCRIPTOR_HANDLE *descriptorCpuOut,
	bool *cacheHitOut, UINT *ringSlotOut,
	bool allowReactivateSuppressed)
{
	if (resizedResourceOut)
		*resizedResourceOut = nullptr;
	if (vertexResourceOut)
		*vertexResourceOut = nullptr;
	if (descriptorHeapOut)
		*descriptorHeapOut = nullptr;
	if (descriptorCpuOut)
		*descriptorCpuOut = {};
	if (cacheHitOut)
		*cacheHitOut = false;
	if (ringSlotOut)
		*ringSlotOut = 0;
	if (!device || !originalResource || !requiredByteWidth || !stride || !elementCount ||
	    !resizedResourceOut || !vertexResourceOut || !descriptorHeapOut ||
	    !descriptorCpuOut)
		return false;

	IUnknown *commandListIdentity = PreSkinCommandListIdentity(commandList);

	static constexpr size_t kAcquireMemoSlots = 32;
	static thread_local std::array<TlsPreSkinAcquireMemoEntry, kAcquireMemoSlots> tlsAcquireMemo{};
	static thread_local uint64_t tlsAcquireMemoEpoch = 0;
	const uint64_t curMemoEpoch = gTlsAcquireMemoClearEpoch.load(std::memory_order_acquire);
	if (tlsAcquireMemoEpoch != curMemoEpoch) {
		for (auto &slot : tlsAcquireMemo) {
			slot.ReleaseRefs();
			slot.cacheGeneration = 0;
			slot.pendingClearGeneration = 0;
			slot.originalResource = nullptr;
			slot.commandListIdentity = nullptr;
			slot.descriptorCpu = {};
			slot.lastTouchPresent = -1;
		}
		tlsAcquireMemoEpoch = curMemoEpoch;
	}
	const UINT64 memoHash =
		HashCombine64(HashCombine64(reinterpret_cast<uintptr_t>(originalResource), requiredByteWidth), stride);
	auto &tlsMemo = tlsAcquireMemo[static_cast<size_t>((memoHash ^ (memoHash >> 17)) & (kAcquireMemoSlots - 1))];
	const LONG curPresent = DX12RuntimeState::GetPresentCount();
	const UINT64 curCacheGen = static_cast<UINT64>(
		InterlockedCompareExchange64(&gPreSkinOutputResizeCacheGeneration, 0, 0));
	const UINT64 curPendingClearGen = static_cast<UINT64>(
		InterlockedCompareExchange64(&gPreSkinOutputResizePendingClearGeneration, 0, 0));
	if (tlsMemo.cacheGeneration == curCacheGen &&
	    tlsMemo.pendingClearGeneration == curPendingClearGen &&
	    tlsMemo.originalResource == originalResource &&
	    tlsMemo.requiredByteWidth == requiredByteWidth &&
	    tlsMemo.stride == stride &&
	    tlsMemo.elementCount == elementCount &&
	    (!originalViewBytes || tlsMemo.originalViewBytes == originalViewBytes) &&
	    tlsMemo.commandListIdentity == commandListIdentity &&
	    tlsMemo.resizedResource && tlsMemo.vertexResource &&
	    tlsMemo.descriptorHeap && tlsMemo.descriptorCpu.ptr &&
	    tlsMemo.lastTouchPresent >= 0 &&
	    curPresent >= tlsMemo.lastTouchPresent &&
	    (curPresent - tlsMemo.lastTouchPresent) < PreSkinOutputResizeCacheTouchRefreshInterval) {
		tlsMemo.resizedResource->AddRef();
		tlsMemo.vertexResource->AddRef();
		tlsMemo.descriptorHeap->AddRef();
		*resizedResourceOut = tlsMemo.resizedResource;
		*vertexResourceOut = tlsMemo.vertexResource;
		*descriptorHeapOut = tlsMemo.descriptorHeap;
		*descriptorCpuOut = tlsMemo.descriptorCpu;
		if (cacheHitOut)
			*cacheHitOut = true;
		if (ringSlotOut)
			*ringSlotOut = tlsMemo.ringSlot;
		return true;
	}

	auto storeTlsMemo = [&](UINT64 cacheGen, UINT64 pendingGen, UINT64 savedViewBytes, UINT ringSlot, LONG touchPresent) {
		if (!*resizedResourceOut || !*vertexResourceOut || !*descriptorHeapOut || !descriptorCpuOut->ptr)
			return;
		tlsMemo.ReleaseRefs();
		tlsMemo.cacheGeneration = cacheGen;
		tlsMemo.pendingClearGeneration = pendingGen;
		tlsMemo.originalResource = originalResource;
		tlsMemo.requiredByteWidth = requiredByteWidth;
		tlsMemo.stride = stride;
		tlsMemo.elementCount = elementCount;
		tlsMemo.originalViewBytes = savedViewBytes;
		tlsMemo.commandListIdentity = commandListIdentity;
		tlsMemo.resizedResource = *resizedResourceOut;
		tlsMemo.vertexResource = *vertexResourceOut;
		tlsMemo.descriptorHeap = *descriptorHeapOut;
		tlsMemo.descriptorCpu = *descriptorCpuOut;
		tlsMemo.ringSlot = ringSlot;
		tlsMemo.lastTouchPresent = touchPresent;
		tlsMemo.resizedResource->AddRef();
		tlsMemo.vertexResource->AddRef();
		tlsMemo.descriptorHeap->AddRef();
	};

	const D3D12_RESOURCE_DESC originalDesc = originalResource->GetDesc();
	const UINT64 originalGpuVa = originalResource->GetGPUVirtualAddress();
	if (originalDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		!originalGpuVa || !originalDesc.Width)
		return false;

	DX12PreSkinOutputResizeCacheIdentity baseKey = {
		reinterpret_cast<std::uintptr_t>(originalResource), requiredByteWidth, stride, 0
	};
	DX12PreSkinOutputResizeCacheIdentity key = baseKey;
	auto retainEntry = [resizedResourceOut, vertexResourceOut, descriptorHeapOut,
		descriptorCpuOut](DX12PreSkinOutputResizeCacheEntry &entry) {
		if (!entry.resizedResource || !entry.vertexResource ||
		    !entry.descriptorHeap || !entry.descriptorCpu.ptr)
			return false;
		entry.resizedResource->AddRef();
		entry.vertexResource->AddRef();
		entry.descriptorHeap->AddRef();
		*resizedResourceOut = entry.resizedResource;
		*vertexResourceOut = entry.vertexResource;
		*descriptorHeapOut = entry.descriptorHeap;
		*descriptorCpuOut = entry.descriptorCpu;
		return true;
	};

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
	auto cached = gPreSkinOutputResizeCache.find(baseKey);
	if (cached != gPreSkinOutputResizeCache.end()) {
		if (!allowReactivateSuppressed && cached->second.redirectSuppressed) {
			ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
			return false;
		}
		key = cached->first;
		cached->second.useSerial = ++gPreSkinOutputResizeCacheUseSerial;
		const LONG touchPresent = DX12RuntimeState::GetPresentCount();
		gPreSkinOutputResizeCacheLastPresent[key] = touchPresent;
		bool reactivated = false;
		if (cached->second.redirectSuppressed) {
			cached->second.redirectSuppressed = false;
			reactivated = true;
		}
		// Keep the readable fallback extent current: the same original
		// allocation can be preloaded without view info, then acquired by the
		// actual producer which knows the exact UAV view bytes.
		if (originalViewBytes && cached->second.originalViewBytes != originalViewBytes) {
			cached->second.originalViewBytes = originalViewBytes;
			// A larger readable window widens what the cache match can accept,
			// so the published extent has to follow it.
			PublishPreSkinOutputResizeCacheRangeLocked(
				cached->second.originalGpuVa,
				PreSkinOutputResizeCacheRangeWidth(cached->second, requiredByteWidth));
		} else if (reactivated) {
			PublishPreSkinOutputResizeCacheRangeLocked(
				cached->second.originalGpuVa,
				PreSkinOutputResizeCacheRangeWidth(cached->second, requiredByteWidth));
		}
		if (reactivated) {
			BumpPreSkinOutputResizeCacheGeneration();
		}
		TrackPreSkinOutputResizeCacheEntryUse(
			&cached->second, commandListIdentity);
		const bool retained = retainEntry(cached->second);
		const UINT64 savedViewBytes = cached->second.originalViewBytes;
		const UINT64 liveCacheGen = static_cast<UINT64>(
			InterlockedCompareExchange64(&gPreSkinOutputResizeCacheGeneration, 0, 0));
		const UINT64 livePendingGen = static_cast<UINT64>(
			InterlockedCompareExchange64(&gPreSkinOutputResizePendingClearGeneration, 0, 0));
		ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
		if (reactivated) {
			BumpPreSkinOutputResizeGeneration();
		}
		if (retained)
			storeTlsMemo(liveCacheGen, livePendingGen, savedViewBytes, key.ringSlot, touchPresent);
		if (cacheHitOut)
			*cacheHitOut = retained;
		if (ringSlotOut)
			*ringSlotOut = key.ringSlot;
		return retained;
	}
	if (!allowReactivateSuppressed) {
		for (const auto &item : gPreSkinOutputResizeCache) {
			if (item.second.redirectSuppressed &&
				(item.second.originalResource == originalResource ||
				 (originalGpuVa && item.second.originalGpuVa == originalGpuVa))) {
				ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
				return false;
			}
		}
	}

	// Keep one replacement resource per original PreSkin output. Consumers bind
	// only the original GPU VA and often record on a different command list, so
	// they cannot identify a per-frame ring slot. A stable replacement inherits
	// the application's ordering for the original resource: producer copies and
	// consumer draws observe the same queue/fence dependency chain. Rotating the
	// replacement here lets a later recorded frame overwrite the global VA map
	// before an earlier frame records its draw, which appears as whole-model
	// flicker under FG/capture.
	key.ringSlot = 0;
	if (ringSlotOut)
		*ringSlotOut = key.ringSlot;
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);

	D3D12_HEAP_PROPERTIES heapProperties = {};
	heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
	heapProperties.CreationNodeMask = 1;
	heapProperties.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC resourceDesc = {};
	resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	resourceDesc.Width = requiredByteWidth;
	resourceDesc.Height = 1;
	resourceDesc.DepthOrArraySize = 1;
	resourceDesc.MipLevels = 1;
	resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
	resourceDesc.SampleDesc.Count = 1;
	resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	resourceDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ID3D12Resource *createdResource = nullptr;
	HRESULT resourceHr = device->CreateCommittedResource(
		&heapProperties, D3D12_HEAP_FLAG_NONE, &resourceDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr,
		IID_PPV_ARGS(&createdResource));
	if (FAILED(resourceHr) || !createdResource)
		return false;
	// Single-buffer self-output: the resized DEFAULT UAV buffer serves as both
	// compute output (transitioned COMMON -> UAV -> COMMON around dispatch) and
	// redirected IA vertex source, halving VRAM and eliminating the full twin copy.
	ID3D12Resource *createdVertexResource = createdResource;
	createdVertexResource->AddRef();

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = 1;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	ID3D12DescriptorHeap *createdHeap = nullptr;
	HRESULT heapHr = device->CreateDescriptorHeap(
		&heapDesc, IID_PPV_ARGS(&createdHeap));
	if (FAILED(heapHr) || !createdHeap) {
		createdResource->Release();
		createdVertexResource->Release();
		return false;
	}
	const D3D12_CPU_DESCRIPTOR_HANDLE createdCpu =
		createdHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Format = DXGI_FORMAT_UNKNOWN;
	uavDesc.Buffer.FirstElement = 0;
	uavDesc.Buffer.StructureByteStride = stride;
	uavDesc.Buffer.NumElements = elementCount;
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
	device->CreateUnorderedAccessView(
		createdResource, nullptr, &uavDesc, createdCpu);

	DX12PreSkinOutputResizeCacheEntry releaseEntry;
	bool evictedAny = false;
	bool reactivatedExisting = false;
	const LONG touchPresent = DX12RuntimeState::GetPresentCount();
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
	cached = gPreSkinOutputResizeCache.find(key);
	if (cached == gPreSkinOutputResizeCache.end()) {
		if (!allowReactivateSuppressed) {
			for (const auto &item : gPreSkinOutputResizeCache) {
				if (item.second.redirectSuppressed &&
					(item.second.originalResource == originalResource ||
					 (originalGpuVa && item.second.originalGpuVa == originalGpuVa))) {
					ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
					if (createdResource)
						createdResource->Release();
					if (createdVertexResource)
						createdVertexResource->Release();
					if (createdHeap)
						createdHeap->Release();
					return false;
				}
			}
		}
		if (gPreSkinOutputResizeCache.size() >= PreSkinOutputResizeCacheCapacity) {
			auto oldest = gPreSkinOutputResizeCache.end();
			for (auto it = gPreSkinOutputResizeCache.begin();
			     it != gPreSkinOutputResizeCache.end(); ++it) {
				if (!IsPreSkinOutputResizeCacheEntryReusable(it->second))
					continue;
				if (oldest == gPreSkinOutputResizeCache.end() ||
				    it->second.useSerial < oldest->second.useSerial)
					oldest = it;
			}
			if (oldest != gPreSkinOutputResizeCache.end()) {
				releaseEntry = oldest->second;
				gPreSkinOutputResizeCacheLastPresent.erase(oldest->first);
				gPreSkinOutputResizeCache.erase(oldest);
				evictedAny = true;
				BumpPreSkinOutputResizeCacheGeneration();
				BumpPreSkinOutputResizeEvictEpoch();
				BumpPreSkinOutputResizeTlsClearEpochs();
			}
		}
		DX12PreSkinOutputResizeCacheEntry entry;
		originalResource->AddRef();
		entry.originalResource = originalResource;
		entry.resizedResource = createdResource;
		entry.vertexResource = createdVertexResource;
		entry.originalGpuVa = originalGpuVa;
		entry.originalByteWidth = originalDesc.Width;
		entry.originalViewBytes = originalViewBytes;
		entry.vertexGpuVa = createdVertexResource->GetGPUVirtualAddress();
		entry.descriptorHeap = createdHeap;
		entry.descriptorCpu = createdCpu;
		if (commandListIdentity) {
			entry.pendingCommandLists.push_back(commandListIdentity);
			InterlockedExchange(
				&gHasPendingPreSkinOutputResizeSubmissionWorkFast, 1);
		}
		entry.useSerial = ++gPreSkinOutputResizeCacheUseSerial;
		cached = gPreSkinOutputResizeCache.emplace(key, entry).first;
		gPreSkinOutputResizeCacheLastPresent[key] = touchPresent;
		InterlockedExchange(&gHasPreSkinOutputResizeCacheEntriesFast, 1);
		SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeCacheEntries, true);
		if (evictedAny) {
			RebuildPreSkinOutputResizeCacheRangesLocked();
		} else {
			// Mirror the new entry's readable window for the lock-free IA bind gate.
			// The extent is fixed for the entry's lifetime except for the
			// originalViewBytes refresh above, which re-publishes on its own.
			PublishPreSkinOutputResizeCacheRangeLocked(
				entry.originalGpuVa,
				PreSkinOutputResizeCacheRangeWidth(entry, requiredByteWidth));
		}
		BumpPreSkinOutputResizeCacheGeneration();
		createdResource = nullptr;
		createdVertexResource = nullptr;
		createdHeap = nullptr;
	} else {
		if (!allowReactivateSuppressed && cached->second.redirectSuppressed) {
			ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
			if (createdResource)
				createdResource->Release();
			if (createdVertexResource)
				createdVertexResource->Release();
			if (createdHeap)
				createdHeap->Release();
			return false;
		}
		cached->second.useSerial = ++gPreSkinOutputResizeCacheUseSerial;
		gPreSkinOutputResizeCacheLastPresent[key] = touchPresent;
		if (cached->second.redirectSuppressed) {
			cached->second.redirectSuppressed = false;
			reactivatedExisting = true;
		}
		if (originalViewBytes && cached->second.originalViewBytes != originalViewBytes) {
			cached->second.originalViewBytes = originalViewBytes;
			PublishPreSkinOutputResizeCacheRangeLocked(
				cached->second.originalGpuVa,
				PreSkinOutputResizeCacheRangeWidth(cached->second, requiredByteWidth));
		} else if (reactivatedExisting) {
			PublishPreSkinOutputResizeCacheRangeLocked(
				cached->second.originalGpuVa,
				PreSkinOutputResizeCacheRangeWidth(cached->second, requiredByteWidth));
		}
		if (reactivatedExisting) {
			BumpPreSkinOutputResizeCacheGeneration();
		}
		TrackPreSkinOutputResizeCacheEntryUse(
			&cached->second, commandListIdentity);
	}
	const bool retained = retainEntry(cached->second);
	const UINT64 evictedOriginalGpuVa = releaseEntry.originalGpuVa;
	const UINT64 savedViewBytes = cached->second.originalViewBytes;
	const UINT64 liveCacheGen = static_cast<UINT64>(
		InterlockedCompareExchange64(&gPreSkinOutputResizeCacheGeneration, 0, 0));
	const UINT64 livePendingGen = static_cast<UINT64>(
		InterlockedCompareExchange64(&gPreSkinOutputResizePendingClearGeneration, 0, 0));
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
	if (evictedAny) {
		BumpPreSkinOutputResizeGeneration();
		DX12BumpTlsDirectPreSkinBufferClearEpoch();
	} else if (reactivatedExisting) {
		BumpPreSkinOutputResizeGeneration();
	}
	if (evictedOriginalGpuVa) {
		ErasePreSkinOutputResizeBaselineAndBump(evictedOriginalGpuVa);
		ErasePreSkinActiveBaselineByGpuVa(evictedOriginalGpuVa);
	}
	if (retained)
		storeTlsMemo(liveCacheGen, livePendingGen, savedViewBytes, key.ringSlot, touchPresent);
	ReleasePreSkinOutputResizeCacheEntry(&releaseEntry);
	if (createdResource)
		createdResource->Release();
	if (createdVertexResource)
		createdVertexResource->Release();
	if (createdHeap)
		createdHeap->Release();
	return retained;
}


void PublishPendingPreSkinSubmissionWorkLocked()
{
	const bool hasWork =
		!gPendingPreSkinSubmissions.empty();
	InterlockedExchange(
		&gHasPendingPreSkinSubmissionWorkFast,
		hasWork ? 1 : 0);
}


void ReleasePreSkinReleaseBatch(DX12PreSkinReleaseBatch *batch)
{
	if (!batch)
		return;
	for (IUnknown *resource : batch->resources) {
		if (resource)
			resource->Release();
	}
	for (ID3D12DescriptorHeap *heap : batch->descriptorHeaps) {
		if (heap)
			heap->Release();
	}
	for (ID3D12Fence *fence : batch->fences) {
		if (fence)
			fence->Release();
	}
	for (ID3D12CommandQueue *queue : batch->queues) {
		if (queue)
			queue->Release();
	}
	batch->resources.clear();
	batch->descriptorHeaps.clear();
	batch->fences.clear();
	batch->queues.clear();
}


// -- ring-heap recycling bookkeeping (all under gPreSkinRetireLock) ---------

void NotePreSkinHeapRetainedForListLocked(ID3D12DescriptorHeap *heap)
{
	if (!heap)
		return;
	++gPreSkinRetainedHeapListCounts[heap];
}


void NotePreSkinHeapBucketDrainedLocked(
	const std::vector<ID3D12DescriptorHeap*> &heaps)
{
	for (ID3D12DescriptorHeap *heap : heaps)
	{
		if (!heap)
			continue;
		auto it = gPreSkinRetainedHeapListCounts.find(heap);
		if (it == gPreSkinRetainedHeapListCounts.end())
			continue;
		if (--it->second <= 0)
			gPreSkinRetainedHeapListCounts.erase(it);
	}
}


void RecordPreSkinHeapCompletionPointLocked(
	ID3D12DescriptorHeap *heap, ID3D12Fence *fence, UINT64 value,
	LONG submittedPresent, std::vector<ID3D12Fence*> &retiredFences)
{
	if (!heap)
		return;
	std::vector<DX12PreSkinHeapCompletionPoint> &points =
		gPreSkinHeapCompletionPoints[heap];
	if (points.size() >= 8) {
		std::erase_if(points, [&](const DX12PreSkinHeapCompletionPoint &point) {
			if (!point.fence)
				return submittedPresent - point.submittedPresent >= PreSkinRetiredObjectPresentDelay;
			if (!point.value || point.fence->GetCompletedValue() < point.value)
				return false;
			retiredFences.push_back(point.fence);
			return true;
		});
	}
	for (DX12PreSkinHeapCompletionPoint &point : points)
	{
		if (point.fence != fence)
			continue;
		if (point.value < value)
			point.value = value;
		if (!fence)
			point.submittedPresent = submittedPresent;
		return;
	}
	if (fence)
		fence->AddRef();
	points.push_back({ fence, value, submittedPresent });
}


void ClearPreSkinHeapCompletionPointsLocked(
	ID3D12DescriptorHeap *heap, std::vector<ID3D12Fence*> *fencesOut)
{
	auto it = gPreSkinHeapCompletionPoints.find(heap);
	if (it == gPreSkinHeapCompletionPoints.end())
		return;
	if (fencesOut)
	{
		for (const DX12PreSkinHeapCompletionPoint &point : it->second)
		{
			if (point.fence)
				fencesOut->push_back(point.fence);
		}
	}
	else
	{
		for (const DX12PreSkinHeapCompletionPoint &point : it->second)
		{
			if (point.fence)
				point.fence->Release();
		}
	}
	gPreSkinHeapCompletionPoints.erase(it);
}


// A retired (or full) ring heap may be rewound only once no unsubmitted
// command list still references it and every submission that did has been
// consumed by the GPU (fence) or aged out (present-count fallback).
bool IsPreSkinRingHeapReusableLocked(
	ID3D12DescriptorHeap *heap, UINT minCapacity)
{
	if (!heap)
		return false;
	if (minCapacity &&
		heap->GetDesc().NumDescriptors < minCapacity)
		return false;
	auto countIt = gPreSkinRetainedHeapListCounts.find(heap);
	if (countIt != gPreSkinRetainedHeapListCounts.end() &&
		countIt->second != 0)
		return false;
	const LONG present = DX12RuntimeState::GetPresentCount();
	auto pointsIt = gPreSkinHeapCompletionPoints.find(heap);
	if (pointsIt != gPreSkinHeapCompletionPoints.end())
	{
		for (const DX12PreSkinHeapCompletionPoint &point : pointsIt->second)
		{
			const bool fenceComplete = point.fence && point.value &&
				point.fence->GetCompletedValue() >= point.value;
			const bool fallbackExpired = !point.fence &&
				present - point.submittedPresent >=
					PreSkinRetiredObjectPresentDelay;
			if (!fenceComplete && !fallbackExpired)
				return false;
		}
	}
	return true;
}


void MovePendingPreSkinSubmission(
	DX12PreSkinPendingSubmission *source,
	DX12PreSkinPendingSubmission *target)
{
	if (!source || !target)
		return;
	DX12DescriptorArenaUtils::MoveUniqueOwned(
		&source->resources, &target->resources);
	DX12DescriptorArenaUtils::MoveUniqueOwned(
		&source->descriptorHeaps, &target->descriptorHeaps);
}


void MovePendingPreSkinSubmissionForCommandListLocked(
	IUnknown *identity,
	DX12PreSkinPendingSubmission *target)
{
	if (!identity || !target)
		return;
	auto it = gPendingPreSkinSubmissions.find(identity);
	if (it == gPendingPreSkinSubmissions.end())
		return;
	NotePreSkinHeapBucketDrainedLocked(it->second.descriptorHeaps);
	MovePendingPreSkinSubmission(&it->second, target);
	gPendingPreSkinSubmissions.erase(it);
}


void CleanupRetiredPreSkinObjectsLocked(
	DX12PreSkinReleaseBatch *releaseBatch)
{
	if (!releaseBatch)
		return;
	if (gRetiredPreSkinResources.empty() && gRetiredPreSkinDescriptorHeaps.empty()) {
		InterlockedExchange(&gHasRetiredPreSkinObjectsFast, 0);
		return;
	}
	const LONG present = DX12RuntimeState::GetPresentCount();
	gLastRetiredPreSkinCleanupPresent = present;
	PreSkinFenceSnapshot fenceSnapshots[8];
	UINT fenceSnapshotCount = 0;
	const auto completed = [&](ID3D12Fence *fence, UINT64 value) {
		if (!fence || !value)
			return false;
		// Cache completed values per unique fence (up to 8 queues) so alternating
		// queues never repeat GetCompletedValue() COM calls within one cleanup pass.
		for (UINT i = 0; i < fenceSnapshotCount; ++i) {
			if (fenceSnapshots[i].fence == fence)
				return fenceSnapshots[i].completedValue >= value;
		}
		const UINT64 completedValue = fence->GetCompletedValue();
		if (fenceSnapshotCount < std::size(fenceSnapshots)) {
			fenceSnapshots[fenceSnapshotCount++] = {fence, completedValue};
		}
		return completedValue >= value;
	};
	const auto isExpired = [&](ID3D12Fence *fence, UINT64 value, LONG retirePresent) {
		return completed(fence, value) ||
			(!fence && present - retirePresent >= PreSkinRetiredObjectPresentDelay);
	};

	while (!gRetiredPreSkinResources.empty()) {
		const auto &front = gRetiredPreSkinResources.front();
		if (!isExpired(front.completionFence, front.completionValue, front.retirePresent))
			break;
		if (front.resource)
			releaseBatch->resources.push_back(front.resource);
		if (front.completionFence)
			releaseBatch->fences.push_back(front.completionFence);
		gRetiredPreSkinResources.pop_front();
	}
	if (!gRetiredPreSkinResources.empty()) {
		size_t writeIdx = 0;
		const size_t total = gRetiredPreSkinResources.size();
		for (size_t readIdx = 0; readIdx < total; ++readIdx) {
			auto &item = gRetiredPreSkinResources[readIdx];
			if (isExpired(item.completionFence, item.completionValue, item.retirePresent)) {
				if (item.resource)
					releaseBatch->resources.push_back(item.resource);
				if (item.completionFence)
					releaseBatch->fences.push_back(item.completionFence);
			} else {
				if (writeIdx != readIdx)
					gRetiredPreSkinResources[writeIdx] = item;
				++writeIdx;
			}
		}
		if (writeIdx != total)
			gRetiredPreSkinResources.resize(writeIdx);
	}

	while (!gRetiredPreSkinDescriptorHeaps.empty()) {
		const auto &front = gRetiredPreSkinDescriptorHeaps.front();
		if (!isExpired(front.completionFence, front.completionValue, front.retirePresent))
			break;
		if (front.heap)
			releaseBatch->descriptorHeaps.push_back(front.heap);
		if (front.completionFence)
			releaseBatch->fences.push_back(front.completionFence);
		if (front.heap)
			ClearPreSkinHeapCompletionPointsLocked(front.heap, &releaseBatch->fences);
		gRetiredPreSkinDescriptorHeaps.pop_front();
	}
	if (!gRetiredPreSkinDescriptorHeaps.empty()) {
		size_t writeIdx = 0;
		const size_t total = gRetiredPreSkinDescriptorHeaps.size();
		for (size_t readIdx = 0; readIdx < total; ++readIdx) {
			auto &item = gRetiredPreSkinDescriptorHeaps[readIdx];
			if (isExpired(item.completionFence, item.completionValue, item.retirePresent)) {
				if (item.heap)
					releaseBatch->descriptorHeaps.push_back(item.heap);
				if (item.completionFence)
					releaseBatch->fences.push_back(item.completionFence);
				if (item.heap)
					ClearPreSkinHeapCompletionPointsLocked(item.heap, &releaseBatch->fences);
			} else {
				if (writeIdx != readIdx)
					gRetiredPreSkinDescriptorHeaps[writeIdx] = item;
				++writeIdx;
			}
		}
		if (writeIdx != total)
			gRetiredPreSkinDescriptorHeaps.resize(writeIdx);
	}

	if (gRetiredPreSkinResources.empty() && gRetiredPreSkinDescriptorHeaps.empty())
		InterlockedExchange(&gHasRetiredPreSkinObjectsFast, 0);
}


IUnknown *PreSkinCommandListIdentity(IUnknown *commandList)
{
	if (!commandList)
		return nullptr;
	ID3D12GraphicsCommandList *baseList =
		reinterpret_cast<ID3D12GraphicsCommandList*>(commandList);
	IUnknown *identity = DX12CommandListRuntime::GetCommandListIdentity(baseList);
	return identity ? identity : commandList;
}


static bool DX12ModResolvePreSkinOutputResizeCacheByGpuVaWithSummary(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa,
	const DX12BufferResourceSummary *preResolvedOwner,
	bool hasPreResolvedOwner,
	DX12PreSkinOutputResizeBinding *binding)
{
	if (!viewGpuVa || !binding || !DX12RuntimeState::IsModsMasterEnabled())
		return false;
	binding->Clear();

	// 32-slot direct-mapped TLS cache checked BEFORE DX12ResolveBufferResourceByGpuVa:
	// keying on (viewGpuVa, resolveEpoch, cacheGeneration, resizeGeneration)
	// guarantees neither the buffer-VA owner mapping nor the resize cache/map
	// has mutated, eliminating repeated owner resolves and locked cache scans.
	const UINT64 destroyEpoch =
		gBufferResolveDestroyEpochAtomic.load(std::memory_order_acquire);
	const UINT64 resolveEpoch =
		gBufferResolveInvalidationEpochAtomic.load(std::memory_order_acquire);
	const UINT64 cacheGeneration = static_cast<UINT64>(
		std::atomic_ref<LONG64>(
			*const_cast<LONG64*>(&gPreSkinOutputResizeCacheGeneration))
			.load(std::memory_order_acquire));
	const UINT64 resizeGeneration =
		gPreSkinOutputResizeGeneration.load(std::memory_order_acquire);

	static thread_local uint64_t tlsPreSkinResizeResolveEpoch = 0;
	const uint64_t curResolveClearEpoch =
		gTlsPreSkinResolveClearEpoch.load(std::memory_order_acquire);
	if (tlsPreSkinResizeResolveEpoch != curResolveClearEpoch) {
		tlsPreSkinResizeResolveTable.Clear();
		tlsPreSkinResizeResolveEpoch = curResolveClearEpoch;
	}

	const LONG curPresent = DX12RuntimeState::GetPresentCount();
	TlsPreSkinResizeResolveSlot &tls =
		tlsPreSkinResizeResolveTable.slots[
			TlsPreSkinResizeResolveTable::SlotIndex(viewGpuVa)];
	const UINT64 expectedEpoch = tls.hadOwner ? destroyEpoch : resolveEpoch;
	if (tls.valid &&
		tls.viewGpuVa == viewGpuVa &&
		tls.resolveEpoch == expectedEpoch &&
		tls.cacheGeneration == cacheGeneration &&
		tls.resizeGeneration == resizeGeneration) {
		if (tls.vertexResource) {
			if (tls.lastTouchPresent >= 0 &&
				curPresent >= tls.lastTouchPresent &&
				(curPresent - tls.lastTouchPresent) < PreSkinOutputResizeCacheTouchRefreshInterval) {
				tls.vertexResource->AddRef();
				binding->resizedResource = tls.vertexResource;
				binding->retainedResource = true;
				binding->originalGpuVa = tls.originalGpuVa;
				binding->originalByteWidth = tls.originalByteWidth;
				binding->resizedGpuVa = tls.resizedGpuVa;
				binding->resizedByteWidth = tls.resizedByteWidth;
				binding->sourceOffset = tls.sourceOffset;
				binding->stride = tls.stride;
				binding->producerTag = tls.producerTag;
				return true;
			}
		} else {
			return false;
		}
	}

	const ID3D12Resource *currentOwner = nullptr;
	if (hasPreResolvedOwner) {
		currentOwner = preResolvedOwner ? preResolvedOwner->resource : nullptr;
	} else {
		DX12BufferResourceSummary currentOwnerSummary = {};
		const bool ownerResolved = DX12ResolveBufferResourceByGpuVa(
			viewGpuVa, 1, &currentOwnerSummary);
		currentOwner = ownerResolved ? currentOwnerSummary.resource : nullptr;
	}
	if (!currentOwner) {
		// The VA is not tracked by any live buffer: never redirect (a
		// missing replacement is preferable to a corrupted mesh). Remember
		// the miss so repeated binds of the same VA skip the resolve chain.
		tls.ResetResource();
		tls.viewGpuVa = viewGpuVa;
		tls.resolveEpoch = resolveEpoch;
		tls.cacheGeneration = cacheGeneration;
		tls.resizeGeneration = resizeGeneration;
		tls.hadOwner = false;
		tls.valid = true;
		return false;
	}

	// Fast read-only scan under shared lock first so concurrent command-list
	// recording threads do not serialize on gPreSkinOutputResizeCacheLock for
	// non-matching buffers. Only upgrade to exclusive lock on an actual hit.
	const auto findBestMatch = [&](DX12PreSkinOutputResizeCacheEntry **outEntry,
		const DX12PreSkinOutputResizeCacheIdentity **outKey, UINT64 *outOffset) {
		DX12PreSkinOutputResizeCacheEntry *bestEntry = nullptr;
		const DX12PreSkinOutputResizeCacheIdentity *bestKey = nullptr;
		UINT64 bestOffset = 0;
		for (auto &item : gPreSkinOutputResizeCache) {
			DX12PreSkinOutputResizeCacheEntry &candidate = item.second;
			if (candidate.redirectSuppressed ||
				!candidate.originalResource || !candidate.vertexResource ||
				!candidate.originalGpuVa || !candidate.originalByteWidth ||
				!candidate.vertexGpuVa)
				continue;
			// VA-reuse guard: skip entries whose original resource no longer
			// owns this VA (scene switch handed the freed VA to a new buffer).
			if (candidate.originalResource != currentOwner)
				continue;
			if (viewGpuVa < candidate.originalGpuVa)
				continue;
			const UINT64 sourceOffset = viewGpuVa - candidate.originalGpuVa;
			// Redirect only views inside the extent the game's consumers actually
			// read (the producer UAV view). The original resource can pack other
			// streams beyond that view (texcoords/normals); retargeting those to
			// the resized positions buffer corrupts them. Entries created without
			// view info (preload) fall back to the resource width.
			const UINT64 readableBytes = candidate.originalViewBytes ?
				candidate.originalViewBytes : candidate.originalByteWidth;
			if (sourceOffset >= readableBytes ||
			    sourceOffset >= item.first.requiredByteWidth)
				continue;
			if (!bestEntry || candidate.useSerial > bestEntry->useSerial) {
				bestEntry = &candidate;
				bestKey = &item.first;
				bestOffset = sourceOffset;
			}
		}
		*outEntry = bestEntry;
		*outKey = bestKey;
		*outOffset = bestOffset;
	};

	{
		DX12PreSkinOutputResizeCacheEntry *sharedBest = nullptr;
		const DX12PreSkinOutputResizeCacheIdentity *sharedKey = nullptr;
		UINT64 sharedOffset = 0;
		DX12_LOCK_ACQUIRE_SHARED(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheShared");
		findBestMatch(&sharedBest, &sharedKey, &sharedOffset);
		ReleaseSRWLockShared(&gPreSkinOutputResizeCacheLock);
		if (!sharedBest || !sharedKey) {
			tls.ResetResource();
			tls.viewGpuVa = viewGpuVa;
			tls.resolveEpoch = destroyEpoch;
			tls.cacheGeneration = cacheGeneration;
			tls.resizeGeneration = resizeGeneration;
			tls.hadOwner = true;
			tls.valid = true;
			return false;
		}
	}

	// The publish map is intentionally frame-local, but the resize cache owns a
	// stable replacement for the original output resource until fence-safe
	// eviction or configuration reload. Resolve through that owner when Present,
	// FG, or capture falls between producer and consumer command-list recording.
	// This avoids both a frame-order dependency and a stale persistent GPU-VA map.
	IUnknown *commandListIdentity = PreSkinCommandListIdentity(commandList);
	DX12PreSkinOutputResizeCacheEntry *bestEntry = nullptr;
	const DX12PreSkinOutputResizeCacheIdentity *bestKey = nullptr;
	UINT64 bestOffset = 0;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
	findBestMatch(&bestEntry, &bestKey, &bestOffset);

	if (!bestEntry || !bestKey) {
		ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
		// Negative result: remember it so the same VA does not re-enter the
		// locked scan until the buffer VA map or cache set changes.
		tls.ResetResource();
		tls.viewGpuVa = viewGpuVa;
		tls.resolveEpoch = destroyEpoch;
		tls.cacheGeneration = cacheGeneration;
		tls.resizeGeneration = resizeGeneration;
		tls.hadOwner = true;
		tls.valid = true;
		return false;
	}

	// Bind vertexResource, not resizedResource. PreSkin writes the UAV resource,
	// then records the required barriers and a copy into this COMMON-state
	// consumer resource; IA must not read the UAV allocation directly.
	bestEntry->vertexResource->AddRef();
	binding->resizedResource = bestEntry->vertexResource;
	binding->retainedResource = true;
	binding->originalGpuVa = bestEntry->originalGpuVa;
	binding->originalByteWidth = bestEntry->originalByteWidth;
	binding->resizedGpuVa = bestEntry->vertexGpuVa;
	binding->resizedByteWidth = bestKey->requiredByteWidth;
	binding->sourceOffset = bestOffset;
	binding->stride = bestKey->stride;
	binding->uavBarrierPending = false;
	binding->transitionToVertex = false;
	binding->stateBefore = D3D12_RESOURCE_STATE_COMMON;
	binding->producerTag = bestEntry->producerTag;
	bestEntry->useSerial = ++gPreSkinOutputResizeCacheUseSerial;
	const LONG touchPresent = DX12RuntimeState::GetPresentCount();
	gPreSkinOutputResizeCacheLastPresent[*bestKey] = touchPresent;
	TrackPreSkinOutputResizeCacheEntryUse(bestEntry, commandListIdentity);
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);

	// The returned binding already owns the resource and the copied metadata.
	// The cache entry and key may be gone after releasing the cache lock.
	if (tls.vertexResource != binding->resizedResource) {
		tls.ResetResource();
		tls.vertexResource = binding->resizedResource;
		tls.vertexResource->AddRef();
	}
	tls.viewGpuVa = viewGpuVa;
	tls.resolveEpoch = destroyEpoch;
	tls.cacheGeneration = cacheGeneration;
	tls.resizeGeneration = resizeGeneration;
	tls.originalGpuVa = binding->originalGpuVa;
	tls.originalByteWidth = binding->originalByteWidth;
	tls.resizedGpuVa = binding->resizedGpuVa;
	tls.resizedByteWidth = binding->resizedByteWidth;
	tls.sourceOffset = binding->sourceOffset;
	tls.stride = binding->stride;
	tls.producerTag = binding->producerTag;
	tls.hadOwner = true;
	tls.lastTouchPresent = touchPresent;
	tls.valid = true;
	return true;
}

bool DX12ModResolvePreSkinOutputResizeCacheByGpuVa(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa, DX12PreSkinOutputResizeBinding *binding)
{
	return DX12ModResolvePreSkinOutputResizeCacheByGpuVaWithSummary(
		commandList, viewGpuVa, nullptr, false, binding);
}


bool AcquirePreSkinOutputResizeSubmissionFence(
	ID3D12CommandQueue *queue, ID3D12Fence **fenceOut, UINT64 *valueOut)
{
	if (!queue || !fenceOut || !valueOut)
		return false;
	*fenceOut = nullptr;
	*valueOut = 0;

	AcquireSRWLockExclusive(&gPreSkinOutputResizeQueueFenceLock);
	DX12PreSkinOutputResizeQueueFence &state =
		gPreSkinOutputResizeQueueFences[queue];
	if (!state.fence) {
		ID3D12Device *device = nullptr;
		if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
			gPreSkinOutputResizeQueueFences.erase(queue);
			ReleaseSRWLockExclusive(&gPreSkinOutputResizeQueueFenceLock);
			return false;
		}
		const HRESULT hr = device->CreateFence(
			0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state.fence));
		device->Release();
		if (FAILED(hr) || !state.fence) {
			gPreSkinOutputResizeQueueFences.erase(queue);
			ReleaseSRWLockExclusive(&gPreSkinOutputResizeQueueFenceLock);
			return false;
		}
	}
	if (state.nextValue == UINT64_MAX)
		state.nextValue = 0;
	*valueOut = ++state.nextValue;
	state.fence->AddRef();
	*fenceOut = state.fence;
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeQueueFenceLock);
	return true;
}


// Returns one caller-owned completion fence when requested. Retirement can
// share this signal with the resize cache, keeping submission bookkeeping to
// one queue Signal per ExecuteCommandLists.
bool MarkPreSkinOutputResizeCacheUsesSubmitted(
	ID3D12CommandQueue *queue,
	UINT numCommandLists,
	ID3D12CommandList *const *commandLists,
	ID3D12Fence **completionFenceOut,
	UINT64 *completionValueOut)
{
	if (completionFenceOut)
		*completionFenceOut = nullptr;
	if (completionValueOut)
		*completionValueOut = 0;
	if (!queue || !numCommandLists || !commandLists)
		return false;
	// Submission notifications are on the queue hot path.  Most submissions
	// have no resize-cache users; avoid allocating the identity/use vectors and
	// taking the cache lock in that overwhelmingly common case.  The flag is
	// published whenever a command list is associated with a cache entry and
	// cleared after the last pending use is consumed or abandoned.
	if (InterlockedCompareExchange(
		&gHasPendingPreSkinOutputResizeSubmissionWorkFast, 0, 0) == 0)
		return false;
	// ExecuteCommandLists batches are normally small.  Keep the common path
	// allocation-free while retaining support for arbitrarily large batches.
	static constexpr UINT kStackIdentityCount = 8;
	IUnknown *stackIdentities[kStackIdentityCount] = {};
	std::vector<IUnknown*> heapIdentities;
	IUnknown **identityStorage = stackIdentities;
	if (numCommandLists > kStackIdentityCount) {
		heapIdentities.resize(numCommandLists);
		identityStorage = heapIdentities.data();
	}
	for (UINT i = 0; i < numCommandLists; ++i) {
		IUnknown *identity = PreSkinCommandListIdentity(commandLists[i]);
		if (identity)
			identityStorage[i] = identity;
	}
	const UINT identityCount = [&]() {
		UINT count = 0;
		for (UINT i = 0; i < numCommandLists; ++i)
			if (identityStorage[i])
				++count;
		return count;
	}();
	if (identityCount == 0)
		return false;

	// Membership test for the submitted batch.  Small batches stay
	// allocation-free with a linear scan over the stack array; large batches
	// build a hash set once so the per-entry scans below are O(1) per lookup
	// instead of O(batch) - the old code rescanned the identity array for
	// every pending entry of every cache item (O(items x pending x batch))
	// on the ExecuteCommandLists hot path.
	std::unordered_set<IUnknown*> identitySet;
	const bool useIdentitySet = numCommandLists > kStackIdentityCount;
	if (useIdentitySet) {
		identitySet.reserve(numCommandLists);
		for (UINT i = 0; i < numCommandLists; ++i) {
			if (identityStorage[i])
				identitySet.insert(identityStorage[i]);
		}
	}
	const auto isSubmittedIdentity = [&](IUnknown *pending) {
		if (useIdentitySet)
			return identitySet.find(pending) != identitySet.end();
		return std::find(identityStorage, identityStorage + numCommandLists,
			pending) != identityStorage + numCommandLists;
	};

	std::vector<DX12PreSkinOutputResizeSubmittedUse> submittedUses;
	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheShared");
	for (const auto &item : gPreSkinOutputResizeCache) {
		const DX12PreSkinOutputResizeCacheEntry &entry = item.second;
		bool hasSubmittedUse = false;
		for (IUnknown *pending : entry.pendingCommandLists) {
			if (isSubmittedIdentity(pending)) {
				hasSubmittedUse = true;
				break;
			}
		}
		if (!hasSubmittedUse)
			continue;
		submittedUses.push_back({ item.first });
	}
	ReleaseSRWLockShared(&gPreSkinOutputResizeCacheLock);
	if (submittedUses.empty())
		return false;

	ID3D12Fence *fence = nullptr;
	UINT64 fenceValue = 0;
	if (!AcquirePreSkinOutputResizeSubmissionFence(
			queue, &fence, &fenceValue))
		return false;
	HRESULT signalHr = E_FAIL;
	{
		// The signal must follow the application's ExecuteCommandLists call but
		// bypass our normal queue instrumentation to avoid recursive bookkeeping.
		DX12InternalReplayScope internalReplay;
		signalHr = queue->Signal(fence, fenceValue);
	}
	if (FAILED(signalHr)) {
		fence->Release();
		return false;
	}

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
	bool anyPendingErased = false;
	for (const DX12PreSkinOutputResizeSubmittedUse &submitted : submittedUses) {
		auto found = gPreSkinOutputResizeCache.find(submitted.key);
		if (found == gPreSkinOutputResizeCache.end())
			continue;
		DX12PreSkinOutputResizeCacheEntry &entry = found->second;
		const size_t oldPendingCount = entry.pendingCommandLists.size();
		entry.pendingCommandLists.erase(
			std::remove_if(
				entry.pendingCommandLists.begin(),
				entry.pendingCommandLists.end(),
				[&isSubmittedIdentity](IUnknown *pending) {
					return isSubmittedIdentity(pending);
				}),
			entry.pendingCommandLists.end());
		if (entry.pendingCommandLists.size() == oldPendingCount)
			continue;
		anyPendingErased = true;
		auto existing = std::find_if(
			entry.completionPoints.begin(), entry.completionPoints.end(),
			[fence](const DX12PreSkinOutputResizeCacheEntry::CompletionPoint &point) {
				return point.fence == fence;
			});
		if (existing != entry.completionPoints.end()) {
			if (fenceValue > existing->value)
				existing->value = fenceValue;
		} else {
			fence->AddRef();
			entry.completionPoints.push_back({ fence, fenceValue });
		}
	}
	if (anyPendingErased)
		BumpPreSkinOutputResizePendingClearGeneration();
	bool hasPendingUses = false;
	for (const auto &item : gPreSkinOutputResizeCache) {
		if (!item.second.pendingCommandLists.empty()) {
			hasPendingUses = true;
			break;
		}
	}
	InterlockedExchange(
		&gHasPendingPreSkinOutputResizeSubmissionWorkFast,
		hasPendingUses ? 1 : 0);
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
	if (completionFenceOut) {
		*completionFenceOut = fence;
		if (completionValueOut)
			*completionValueOut = fenceValue;
	} else {
		fence->Release();
	}
	return true;
}


void DX12ModAbandonPreSkinOutputResizeCacheUses(
	ID3D12GraphicsCommandList *commandList)
{
	// Fast out when the cache is empty: no entry can reference this list,
	// and the pending-work flag is already 0 (it only ever goes 1 alongside
	// a cache entry's pendingCommandLists and is reset when the cache
	// clears). The entries flag is set under the cache lock before the
	// entry becomes visible to other threads, and an entry naming this
	// list's identity can only be published by the thread recording this
	// list, which the game must externally synchronize with Reset/Release.
	if (InterlockedCompareExchange(
			&gHasPreSkinOutputResizeCacheEntriesFast, 0, 0) == 0)
		return;
	IUnknown *identity = PreSkinCommandListIdentity(commandList);
	if (!identity)
		return;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
	bool anyPendingErased = false;
	for (auto &item : gPreSkinOutputResizeCache) {
		DX12PreSkinOutputResizeCacheEntry &entry = item.second;
		const size_t oldPendingCount = entry.pendingCommandLists.size();
		entry.pendingCommandLists.erase(
			std::remove(entry.pendingCommandLists.begin(),
				entry.pendingCommandLists.end(), identity),
			entry.pendingCommandLists.end());
		if (entry.pendingCommandLists.size() != oldPendingCount)
			anyPendingErased = true;
	}
	if (anyPendingErased)
		BumpPreSkinOutputResizePendingClearGeneration();
	bool hasPendingUses = false;
	for (const auto &item : gPreSkinOutputResizeCache) {
		if (!item.second.pendingCommandLists.empty()) {
			hasPendingUses = true;
			break;
		}
	}
	InterlockedExchange(
		&gHasPendingPreSkinOutputResizeSubmissionWorkFast,
		hasPendingUses ? 1 : 0);
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
}


void DX12ModTrackPreSkinOutputResizeCacheUse(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *vertexResource)
{
	IUnknown *identity = PreSkinCommandListIdentity(commandList);
	if (!identity || !vertexResource)
		return;
	// 快路径：消费端绘制线程只读扫描，命中已登记的记录则共享锁放行，
	// 避免每次绘制都抢占全局独占锁、把并行录制线程串行化。
	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheShared");
	for (const auto &item : gPreSkinOutputResizeCache) {
		const DX12PreSkinOutputResizeCacheEntry &entry = item.second;
		if (entry.vertexResource != vertexResource)
			continue;
		const bool alreadyTracked =
			std::find(entry.pendingCommandLists.begin(),
				entry.pendingCommandLists.end(), identity) !=
			entry.pendingCommandLists.end();
		ReleaseSRWLockShared(&gPreSkinOutputResizeCacheLock);
		if (alreadyTracked)
			return;
		// 需要登记：升级前条目可能已被容量回收淘汰，独占锁下重新查找。
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
		for (auto &exclusiveItem : gPreSkinOutputResizeCache) {
			DX12PreSkinOutputResizeCacheEntry &exclusiveEntry =
				exclusiveItem.second;
			if (exclusiveEntry.vertexResource != vertexResource)
				continue;
			gPreSkinOutputResizeCacheLastPresent[exclusiveItem.first] =
				DX12RuntimeState::GetPresentCount();
			TrackPreSkinOutputResizeCacheEntryUse(
				&exclusiveEntry, identity);
			gPreSkinOutputResizeCacheLastPresent[exclusiveItem.first] =
				DX12RuntimeState::GetPresentCount();
			break;
		}
		ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
		return;
	}
	ReleaseSRWLockShared(&gPreSkinOutputResizeCacheLock);
}



void RetirePreSkinResource(ID3D12Resource *resource)
{
	if (!resource)
		return;
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	DX12DescriptorArenaUtils::AppendUniqueOwned(
		&gPendingPreSkinSubmissions[nullptr].resources, static_cast<IUnknown *>(resource));
	PublishPendingPreSkinSubmissionWorkLocked();
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
}


void RetirePreSkinResourceForCommandList(
	ID3D12GraphicsCommandList *commandList, IUnknown *resource)
{
	if (!resource)
		return;
	IUnknown *identity = PreSkinCommandListIdentity(commandList);
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	DX12DescriptorArenaUtils::AppendUniqueOwned(
		&gPendingPreSkinSubmissions[identity].resources, resource);
	PublishPendingPreSkinSubmissionWorkLocked();
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
}



void RetirePreSkinDescriptorHeap(ID3D12DescriptorHeap *heap)
{
	if (!heap)
		return;
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	DX12DescriptorArenaUtils::AppendUniqueOwned(
		&gPendingPreSkinSubmissions[nullptr].descriptorHeaps, heap);
	PublishPendingPreSkinSubmissionWorkLocked();
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
}


void RetainPreSkinDescriptorHeapForCommandList(
	ID3D12GraphicsCommandList *commandList, ID3D12DescriptorHeap *heap)
{
	if (!heap)
		return;
	DX12SimulateContext *runtimeState = commandList
		? DX12CommandListRuntime::GetStatePtrFast(commandList)
		: nullptr;
	if (runtimeState && runtimeState->lastRetainedPreSkinHeap == heap)
		return;
	IUnknown *identity = PreSkinCommandListIdentity(commandList);
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	std::vector<ID3D12DescriptorHeap*> &heaps =
		gPendingPreSkinSubmissions[identity].descriptorHeaps;
	if (std::find(heaps.begin(), heaps.end(), heap) == heaps.end()) {
		heap->AddRef();
		heaps.push_back(heap);
		NotePreSkinHeapRetainedForListLocked(heap);
	}
	PublishPendingPreSkinSubmissionWorkLocked();
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
	if (runtimeState)
		runtimeState->lastRetainedPreSkinHeap = heap;
}


void DX12ModForgetPendingPreSkinSubmissionsForCommandList(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;
	DX12ForgetPendingPersistentCopySnapshotsForCommandList(commandList);
	if (DX12SimulateContext *runtimeState = DX12CommandListRuntime::GetStatePtrFast(commandList))
		runtimeState->lastRetainedPreSkinHeap = nullptr;
	if (InterlockedCompareExchange(
			&gHasPendingPreSkinSubmissionWorkFast, 0, 0) == 0)
		return;
	IUnknown *identity = PreSkinCommandListIdentity(commandList);
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	auto it = gPendingPreSkinSubmissions.find(identity);
	if (it != gPendingPreSkinSubmissions.end()) {
		// The list is being torn down, so no future ExecuteCommandLists will
		// ever consume this bucket. Draining it through the retired deques
		// (Present-cadence fallback, no fence) avoids leaking until config
		// reload and avoids the bucket being inherited by a command list that
		// later reuses this address.
		const LONG present = DX12RuntimeState::GetPresentCount();
		for (IUnknown *resource : it->second.resources) {
			DX12RetiredPreSkinResource retired;
			retired.resource = resource;
			retired.retirePresent = present;
			gRetiredPreSkinResources.push_back(retired);
		}
		NotePreSkinHeapBucketDrainedLocked(it->second.descriptorHeaps);
		for (ID3D12DescriptorHeap *heap : it->second.descriptorHeaps) {
			DX12RetiredPreSkinDescriptorHeap retired;
			retired.heap = heap;
			retired.retirePresent = present;
			gRetiredPreSkinDescriptorHeaps.push_back(retired);
		}
		if (!it->second.resources.empty() ||
			!it->second.descriptorHeaps.empty())
			InterlockedExchange(&gHasRetiredPreSkinObjectsFast, 1);
		gPendingPreSkinSubmissions.erase(it);
		PublishPendingPreSkinSubmissionWorkLocked();
	}
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
}


void DX12ModNotifyCommandListsSubmitted(
	ID3D12CommandQueue *queue, UINT numCommandLists, ID3D12CommandList *const *commandLists)
{
	if (!queue || !commandLists || !numCommandLists)
		return;
	if (DX12HasPendingUavWrites())
		DX12NotifyLoadedUavWritesSubmitted(numCommandLists, commandLists);
	if (gGpuPalettePending.load(std::memory_order_acquire)) {
		std::lock_guard lock(gNativePaletteLock);
		for (UINT i = 0; i < numCommandLists; ++i) {
			const auto found = gGpuPaletteRecordings.find(commandLists[i]);
			if (found != gGpuPaletteRecordings.end() &&
				!found->second->submitted.exchange(true, std::memory_order_release))
				gGpuPalettePending.fetch_sub(1, std::memory_order_relaxed);
		}
	}
	ID3D12Fence *fence = nullptr;
	UINT64 fenceValue = 0;
	MarkPreSkinOutputResizeCacheUsesSubmitted(
		queue, numCommandLists, commandLists, &fence, &fenceValue);

	// Fast path: nothing is waiting on a future submission. The flag mirrors
	// gPendingPreSkinSubmissions emptiness; the executor gate has already paid
	// the CAS reads for the combined flags, so this is one plain volatile read
	// that skips the retire lock and the map lookups below.
	if (gHasPendingPreSkinSubmissionWorkFast == 0) {
		if (fence)
			fence->Release();
		return;
	}

	DX12PreSkinReleaseBatch releaseBatch;
	DX12PreSkinPendingSubmission pending;
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	if (gHasRetiredPreSkinObjectsFast != 0 &&
		(gRetiredPreSkinResources.size() + gRetiredPreSkinDescriptorHeaps.size() >= 256 ||
		 DX12RuntimeState::GetPresentCount() != gLastRetiredPreSkinCleanupPresent)) {
		CleanupRetiredPreSkinObjectsLocked(&releaseBatch);
	}

	auto globalIt = gPendingPreSkinSubmissions.find(nullptr);
	if (globalIt != gPendingPreSkinSubmissions.end()) {
		MovePendingPreSkinSubmission(&globalIt->second, &pending);
		gPendingPreSkinSubmissions.erase(globalIt);
	}

	if (!gPendingPreSkinSubmissions.empty()) {
		for (UINT i = 0; i < numCommandLists; ++i) {
			const size_t beforeCount = gPendingPreSkinSubmissions.size();
			MovePendingPreSkinSubmissionForCommandListLocked(
				PreSkinCommandListIdentity(commandLists[i]),
				&pending);
			if (gPendingPreSkinSubmissions.size() != beforeCount) {
				auto *nativeList = static_cast<ID3D12GraphicsCommandList *>(
					DX12WrapperRuntimeUtils::UnwrapCommandList(commandLists[i]));
				if (DX12SimulateContext *st = DX12CommandListRuntime::GetStatePtrFast(nativeList))
					st->lastRetainedPreSkinHeap = nullptr;
			}
		}
	}

	if (pending.resources.empty() && pending.descriptorHeaps.empty()) {
		PublishPendingPreSkinSubmissionWorkLocked();
		ReleaseSRWLockExclusive(&gPreSkinRetireLock);
		ReleasePreSkinReleaseBatch(&releaseBatch);
		return;
	}

	// The original ExecuteCommandLists has returned. Signal a queue-local fence
	// now, so every object retired by these command lists is released exactly
	// after the GPU has consumed this submission. Do not hold gPreSkinRetireLock
	// across Signal: drivers may synchronously enter queue instrumentation.
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
	HRESULT signalHr = E_FAIL;
	if (fence) {
		signalHr = S_OK;
	} else if (AcquirePreSkinOutputResizeSubmissionFence(queue, &fence, &fenceValue)) {
		DX12InternalReplayScope internalReplay;
		signalHr = queue->Signal(fence, fenceValue);
	}

	const LONG retirePresent = DX12RuntimeState::GetPresentCount();
	const bool fenceTracked = SUCCEEDED(signalHr) && fence && fenceValue;
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	for (IUnknown *resource : pending.resources) {
		if (!resource)
			continue;
		if (fenceTracked)
			fence->AddRef();
		gRetiredPreSkinResources.push_back(
			{ resource, fenceTracked ? fence : nullptr,
				fenceTracked ? fenceValue : 0, retirePresent });
	}
	for (ID3D12DescriptorHeap *heap : pending.descriptorHeaps) {
		if (!heap)
			continue;
		if (fenceTracked)
			fence->AddRef();
		RecordPreSkinHeapCompletionPointLocked(
			heap, fenceTracked ? fence : nullptr,
			fenceTracked ? fenceValue : 0, retirePresent, releaseBatch.fences);
		gRetiredPreSkinDescriptorHeaps.push_back(
			{ heap, fenceTracked ? fence : nullptr,
				fenceTracked ? fenceValue : 0, retirePresent });
	}
	if (!pending.resources.empty() || !pending.descriptorHeaps.empty())
		InterlockedExchange(&gHasRetiredPreSkinObjectsFast, 1);
	PublishPendingPreSkinSubmissionWorkLocked();
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
	if (fence)
		fence->Release();
	ReleasePreSkinReleaseBatch(&releaseBatch);
}


bool DX12ModNeedsCommandListSubmissionNotifications()
{
	// Plain volatile reads: these flags only gate submission bookkeeping,
	// and every ExecuteCommandLists used to pay two full-fence CAS reads
	// for them on the game's submission thread.
	return gHasPendingPreSkinSubmissionWorkFast != 0 ||
		gHasPendingPreSkinOutputResizeSubmissionWorkFast != 0 ||
		gGpuPalettePending.load(std::memory_order_acquire) != 0 ||
		DX12HasPendingUavWrites();
}


static void EvictIdlePreSkinOutputResizeCacheEntries(LONG curPresent)
{
	if (InterlockedCompareExchange(&gHasPreSkinOutputResizeCacheEntriesFast, 0, 0) == 0)
		return;
	std::vector<DX12PreSkinOutputResizeCacheEntry> releaseEntries;
	std::vector<UINT64> evictedGpuVas;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
	for (auto it = gPreSkinOutputResizeCache.begin();
	     it != gPreSkinOutputResizeCache.end();) {
		auto lastIt = gPreSkinOutputResizeCacheLastPresent.find(it->first);
		if (lastIt == gPreSkinOutputResizeCacheLastPresent.end()) {
			gPreSkinOutputResizeCacheLastPresent.emplace(it->first, curPresent);
			++it;
			continue;
		}
		const LONG lastUsed = lastIt->second;
		const bool idleExpired =
			lastUsed >= 0 && curPresent > lastUsed &&
			(curPresent - lastUsed) >= PreSkinOutputResizeCacheIdlePresentLimit;
		if (idleExpired && IsPreSkinOutputResizeCacheEntryReusable(it->second)) {
			if (it->second.originalGpuVa)
				evictedGpuVas.push_back(it->second.originalGpuVa);
			releaseEntries.push_back(it->second);
			gPreSkinOutputResizeCacheLastPresent.erase(lastIt);
			it = gPreSkinOutputResizeCache.erase(it);
		} else {
			++it;
		}
	}
	while (gPreSkinOutputResizeCache.size() > PreSkinOutputResizeCacheCapacity) {
		auto oldest = gPreSkinOutputResizeCache.end();
		for (auto it = gPreSkinOutputResizeCache.begin();
		     it != gPreSkinOutputResizeCache.end(); ++it) {
			if (!IsPreSkinOutputResizeCacheEntryReusable(it->second))
				continue;
			if (oldest == gPreSkinOutputResizeCache.end() ||
			    it->second.useSerial < oldest->second.useSerial)
				oldest = it;
		}
		if (oldest == gPreSkinOutputResizeCache.end())
			break;
		if (oldest->second.originalGpuVa)
			evictedGpuVas.push_back(oldest->second.originalGpuVa);
		releaseEntries.push_back(oldest->second);
		gPreSkinOutputResizeCacheLastPresent.erase(oldest->first);
		gPreSkinOutputResizeCache.erase(oldest);
	}
	if (!releaseEntries.empty()) {
		const bool hasEntries = !gPreSkinOutputResizeCache.empty();
		InterlockedExchange(&gHasPreSkinOutputResizeCacheEntriesFast, hasEntries ? 1 : 0);
		SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeCacheEntries, hasEntries);
		RebuildPreSkinOutputResizeCacheRangesLocked();
		BumpPreSkinOutputResizeCacheGeneration();
		BumpPreSkinOutputResizeEvictEpoch();
		BumpPreSkinOutputResizeTlsClearEpochs();
	}
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
	if (releaseEntries.empty())
		return;
	BumpPreSkinOutputResizeGeneration();
	DX12BumpTlsDirectPreSkinBufferClearEpoch();
	for (UINT64 evictedGpuVa : evictedGpuVas) {
		ErasePreSkinOutputResizeBaselineAndBump(evictedGpuVa);
		ErasePreSkinActiveBaselineByGpuVa(evictedGpuVa);
	}
	tlsPreSkinResizeResolveTable.Clear();
	for (DX12PreSkinOutputResizeCacheEntry &entry : releaseEntries)
		ReleasePreSkinOutputResizeCacheEntry(&entry);
}


void DX12ModRunPresentMaintenance()
{
	DX12CollectRetiredPipelines();
	const LONG curPresent = DX12RuntimeState::GetPresentCount();
	static std::atomic<LONG> sLastIdleCacheSweepPresent{-1};
	LONG lastSweep = sLastIdleCacheSweepPresent.load(std::memory_order_acquire);
	if (lastSweep < 0 || curPresent < lastSweep || curPresent - lastSweep >= 60) {
		if (sLastIdleCacheSweepPresent.compare_exchange_strong(
				lastSweep, curPresent, std::memory_order_acq_rel)) {
			EvictIdlePreSkinOutputResizeCacheEntries(curPresent);
			DX12EvictIdlePersistentCopyBuffers(static_cast<UINT64>(curPresent >= 0 ? curPresent : 0));
		}
	}
	if (gHasRetiredPreSkinObjectsFast == 0)
		return;
	DX12PreSkinReleaseBatch releaseBatch;
	AcquireSRWLockExclusive(&gPreSkinRetireLock);
	CleanupRetiredPreSkinObjectsLocked(&releaseBatch);
	if (gRetiredPreSkinResources.empty() &&
		gRetiredPreSkinDescriptorHeaps.empty())
		InterlockedExchange(&gHasRetiredPreSkinObjectsFast, 0);
	ReleaseSRWLockExclusive(&gPreSkinRetireLock);
	ReleasePreSkinReleaseBatch(&releaseBatch);
}


bool EnsurePreSkinDescriptorRingLocked(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList, UINT requiredDescriptors,
	D3D12_CPU_DESCRIPTOR_HANDLE *cpuBase,
	D3D12_GPU_DESCRIPTOR_HANDLE *gpuBase,
	UINT *increment,
	ID3D12DescriptorHeap **heapOut)
{
	if (!device || !requiredDescriptors || !cpuBase || !gpuBase || !increment || !heapOut)
		return false;
	*heapOut = nullptr;
	
	for (;;) {
		ID3D12DescriptorHeap *oldHeap = nullptr;
		ID3D12Device *oldDevice = nullptr;
		ID3D12DescriptorHeap *usedHeap = nullptr;
		UINT capacityToCreate = 0;
		AcquireSRWLockExclusive(&gPreSkinDescriptorRingLock);
		const bool needsNewHeap =
			gPreSkinDescriptorRing.device != device ||
			!gPreSkinDescriptorRing.heap ||
			requiredDescriptors > gPreSkinDescriptorRing.capacity ||
			gPreSkinDescriptorRing.offset + requiredDescriptors > gPreSkinDescriptorRing.capacity;
		if (!needsNewHeap) {
			if (gPreSkinDescriptorRingCachedHeap != gPreSkinDescriptorRing.heap) {
				gPreSkinDescriptorRingCpuStart =
					gPreSkinDescriptorRing.heap->GetCPUDescriptorHandleForHeapStart();
				gPreSkinDescriptorRingGpuStart =
					gPreSkinDescriptorRing.heap->GetGPUDescriptorHandleForHeapStart();
				gPreSkinDescriptorRingCachedHeap = gPreSkinDescriptorRing.heap;
			}
			D3D12_CPU_DESCRIPTOR_HANDLE cpu = gPreSkinDescriptorRingCpuStart;
			D3D12_GPU_DESCRIPTOR_HANDLE gpu = gPreSkinDescriptorRingGpuStart;
			cpu.ptr += static_cast<SIZE_T>(gPreSkinDescriptorRing.offset) *
				gPreSkinDescriptorRing.increment;
			gpu.ptr += static_cast<UINT64>(gPreSkinDescriptorRing.offset) *
				gPreSkinDescriptorRing.increment;
			gPreSkinDescriptorRing.offset += requiredDescriptors;
			usedHeap = gPreSkinDescriptorRing.heap;
			*cpuBase = cpu;
			*gpuBase = gpu;
			*increment = gPreSkinDescriptorRing.increment;
			*heapOut = usedHeap;
			ReleaseSRWLockExclusive(&gPreSkinDescriptorRingLock);
			RetainPreSkinDescriptorHeapForCommandList(commandList, usedHeap);
			return true;
		}
		
		// The ring is full (or belongs to another device). Before paying for a
		// new shader-visible heap (a millisecond-scale driver GPU mapping that
		// used to fire every few seconds once the ring had doubled to its
		// million-descriptor cap), try to rewind the current heap in place or
		// adopt a retired heap. Both are safe only once no unsubmitted command
		// list still references the heap and every submission that did has been
		// consumed by the GPU - the exact conditions the retirement machinery
		// already tracks for plain release.
		ID3D12DescriptorHeap *recycledHeap = nullptr;
		UINT recycledCapacity = 0;
		std::vector<ID3D12Fence*> recycledPointFences;
		{
			const UINT minCapacity = (std::max)(
				requiredDescriptors, gPreSkinDescriptorRing.capacity);
			AcquireSRWLockExclusive(&gPreSkinRetireLock);
			if (gPreSkinDescriptorRing.heap &&
				gPreSkinDescriptorRing.device == device &&
				requiredDescriptors <= gPreSkinDescriptorRing.capacity &&
				IsPreSkinRingHeapReusableLocked(gPreSkinDescriptorRing.heap, 0))
			{
				// Rewind in place: every descriptor written so far is provably dead,
				// so the next mirror simply overwrites them from offset zero.
				recycledHeap = gPreSkinDescriptorRing.heap;
				recycledCapacity = gPreSkinDescriptorRing.capacity;
				ClearPreSkinHeapCompletionPointsLocked(
					recycledHeap, &recycledPointFences);
			}
			else
			{
				const LONG recyclePresent = DX12RuntimeState::GetPresentCount();
				for (auto it = gRetiredPreSkinDescriptorHeaps.begin();
				it != gRetiredPreSkinDescriptorHeaps.end(); ++it)
				{
					if (!it->heap)
						continue;
					const bool fenceComplete =
						it->completionFence && it->completionValue &&
						it->completionFence->GetCompletedValue() >= it->completionValue;
					const bool fallbackExpired = !it->completionFence &&
						recyclePresent - it->retirePresent >=
							PreSkinRetiredObjectPresentDelay;
					if (!fenceComplete && !fallbackExpired)
						continue;
					if (!IsPreSkinRingHeapReusableLocked(it->heap, minCapacity))
						continue;
					ID3D12Device *heapDevice = nullptr;
					if (FAILED(it->heap->GetDevice(IID_PPV_ARGS(&heapDevice))) ||
						!heapDevice)
						continue;
					const bool deviceMatches = heapDevice == device;
					heapDevice->Release();
					if (!deviceMatches)
						continue;
					recycledHeap = it->heap;
					recycledCapacity = it->heap->GetDesc().NumDescriptors;
					if (it->completionFence)
						it->completionFence->Release();
					gRetiredPreSkinDescriptorHeaps.erase(it);
					ClearPreSkinHeapCompletionPointsLocked(
						recycledHeap, &recycledPointFences);
					break;
				}
			}
			ReleaseSRWLockExclusive(&gPreSkinRetireLock);
			for (ID3D12Fence *pointFence : recycledPointFences)
			{
				if (pointFence)
					pointFence->Release();
			}
			recycledPointFences.clear();
		}
		if (recycledHeap)
		{
			if (gPreSkinDescriptorRing.heap != recycledHeap)
			{
				oldHeap = gPreSkinDescriptorRing.heap;
				oldDevice = gPreSkinDescriptorRing.device != device ?
					gPreSkinDescriptorRing.device : nullptr;
				if (oldDevice)
					gPreSkinDescriptorRing.device = nullptr;
				device->AddRef();
				gPreSkinDescriptorRing.device = device;
				gPreSkinDescriptorRing.heap = recycledHeap;
			}
			usedHeap = recycledHeap;
			gPreSkinDescriptorRing.capacity = recycledCapacity;
			gPreSkinDescriptorRing.offset = requiredDescriptors;
			gPreSkinDescriptorRing.increment =
				device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			gPreSkinDescriptorRing.present = DX12RuntimeState::GetPresentCount();
			if (gPreSkinDescriptorRingCachedHeap != usedHeap) {
				gPreSkinDescriptorRingCpuStart = usedHeap->GetCPUDescriptorHandleForHeapStart();
				gPreSkinDescriptorRingGpuStart = usedHeap->GetGPUDescriptorHandleForHeapStart();
				gPreSkinDescriptorRingCachedHeap = usedHeap;
			}
			*cpuBase = gPreSkinDescriptorRingCpuStart;
			*gpuBase = gPreSkinDescriptorRingGpuStart;
			*increment = gPreSkinDescriptorRing.increment;
			*heapOut = usedHeap;
			ReleaseSRWLockExclusive(&gPreSkinDescriptorRingLock);
			if (oldHeap)
				RetirePreSkinDescriptorHeap(oldHeap);
			if (oldDevice)
				oldDevice->Release();
			RetainPreSkinDescriptorHeapForCommandList(commandList, usedHeap);
			return true;
		}
		
		capacityToCreate = DX12DescriptorArenaUtils::NextCapacity(
			gPreSkinDescriptorRing.capacity,
			gPreSkinDescriptorRing.offset,
			requiredDescriptors,
			PreSkinDescriptorRingInitialCapacity,
			PreSkinDescriptorRingMaximumCapacity);
		ReleaseSRWLockExclusive(&gPreSkinDescriptorRingLock);
		if (!capacityToCreate)
			return false;
		
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		ID3D12DescriptorHeap *newHeap = nullptr;
		const auto createBegin = std::chrono::steady_clock::now();
		HRESULT hr = S_OK;
		for (;;) {
			heapDesc.NumDescriptors = capacityToCreate;
			hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&newHeap));
			if (hr != E_OUTOFMEMORY || capacityToCreate == requiredDescriptors)
				break;
			// A failed growth allocation can still leave enough room for a
			// smaller ring. Recycle that ring under the existing fence rules.
			capacityToCreate = (std::max)(requiredDescriptors, capacityToCreate / 4);
		}
		const auto createEnd = std::chrono::steady_clock::now();
		const auto createElapsedUs =
			std::chrono::duration_cast<std::chrono::microseconds>(createEnd - createBegin).count();
		if (FAILED(hr) || !newHeap) {
#if DX12_TIMING_BUILD
			static thread_local LONG nextFailureReport = 0;
			const LONG present = DX12RuntimeState::GetPresentCount();
			if (present >= nextFailureReport) {
				nextFailureReport = present + 120;
				DX12_LOG("DX12DescriptorRingAllocationFailed",
					"hr=0x%08lx,required=%u,lastCapacity=%u,present=%ld",
					static_cast<unsigned long>(hr), requiredDescriptors, capacityToCreate, present);
			}
#endif
			return false;
		}
		
		AcquireSRWLockExclusive(&gPreSkinDescriptorRingLock);
		const bool stillNeedsNewHeap =
			gPreSkinDescriptorRing.device != device ||
			!gPreSkinDescriptorRing.heap ||
			requiredDescriptors > gPreSkinDescriptorRing.capacity ||
			gPreSkinDescriptorRing.offset + requiredDescriptors > gPreSkinDescriptorRing.capacity;
		if (!stillNeedsNewHeap) {
			ReleaseSRWLockExclusive(&gPreSkinDescriptorRingLock);
			newHeap->Release();
			continue;
		}
		oldHeap = gPreSkinDescriptorRing.heap;
		oldDevice = gPreSkinDescriptorRing.device != device ? gPreSkinDescriptorRing.device : nullptr;
		if (oldDevice)
			gPreSkinDescriptorRing.device = nullptr;
		device->AddRef();
		gPreSkinDescriptorRing.device = device;
		gPreSkinDescriptorRing.heap = newHeap;
		usedHeap = newHeap;
		gPreSkinDescriptorRing.capacity = capacityToCreate;
		gPreSkinDescriptorRing.offset = requiredDescriptors;
		gPreSkinDescriptorRing.increment =
			device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		gPreSkinDescriptorRing.present = DX12RuntimeState::GetPresentCount();
		gPreSkinDescriptorRingCpuStart = usedHeap->GetCPUDescriptorHandleForHeapStart();
		gPreSkinDescriptorRingGpuStart = usedHeap->GetGPUDescriptorHandleForHeapStart();
		gPreSkinDescriptorRingCachedHeap = usedHeap;
		*cpuBase = gPreSkinDescriptorRingCpuStart;
		*gpuBase = gPreSkinDescriptorRingGpuStart;
		*increment = gPreSkinDescriptorRing.increment;
		*heapOut = usedHeap;
		ReleaseSRWLockExclusive(&gPreSkinDescriptorRingLock);
		
		if (oldHeap)
			RetirePreSkinDescriptorHeap(oldHeap);
		if (oldDevice)
			oldDevice->Release();
		RetainPreSkinDescriptorHeapForCommandList(commandList, usedHeap);
		return true;
	}
}




void ClearPreSkinRuntimeState()
{
	ClearNativePaletteState();
	std::vector<ID3D12Resource*> releasePreSkinResources;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinLock, "Lock.preSkinExclusive");
	const bool hadBaseline = !gPreSkinActivePublishedBaseline.empty();
	bool hadBaselineRanges = false;
	for (const auto &item : gPreSkinActivePublishedBaseline) {
		if (item.second.outputResourceFactsValid && item.second.outputResourceWidth) {
			hadBaselineRanges = true;
			break;
		}
	}
	gPreSkinActivePublishedBaseline.clear();
	gHasPreSkinActiveBaselineFast.store(0u, std::memory_order_release);
	gPreSkinActiveGapObserved.store(false, std::memory_order_release);
	// Existing creation-time expanded UAV resources outlive F10 reload; keep
	// gExpandedUavResourceCount intact and recompute the redirect bit from the
	// newly published vertex-limit-raise config state.
	SetPreSkinIaRedirectTargetBit(
		kPreSkinIaRedirectBitExpandedUav,
		gHasVertexLimitRaiseConfigs != 0 &&
			gExpandedUavResourceCount.load(std::memory_order_acquire) != 0);
	InterlockedExchange(&gHasUnenumerablePreSkinRedirectTargets, 0);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitUnenumerable, false);
	ClearActivePreSkinTextureOverridesLocked(&releasePreSkinResources);
	if (hadBaseline)
		BumpPreSkinActiveGeneration();
	if (hadBaselineRanges)
		gPreSkinRedirectRangeGeneration.fetch_add(1, std::memory_order_release);
	// Confirmed match_cs sections outlive Present boundaries because DX12 command
	// list recording is not frame ordered. A configuration reload is the point at
	// which that proof becomes stale and must be discarded.
	if (!gConfirmedPreSkinSections.empty()) {
		gConfirmedPreSkinSections.clear();
		InterlockedExchange(&gHasConfirmedPreSkinSectionsFast, 0);
		BumpPreSkinActiveGeneration();
		BumpPreSkinSectionSetGeneration();
	}
	decltype(gPreSkinSrvPositiveCache) discardedSrvViews;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinSrvProbeCacheLock, "Lock.srvProbeCacheExclusive");
	gPreSkinSrvNegativeCache.clear();
	discardedSrvViews.swap(gPreSkinSrvPositiveCache);
	ReleaseSRWLockExclusive(&gPreSkinSrvProbeCacheLock);
	AcquireSRWLockExclusive(&gPreSkinDescriptorPatchAbortLock);
	gPreSkinDescriptorPatchAbortCache.clear();
	ReleaseSRWLockExclusive(&gPreSkinDescriptorPatchAbortLock);
	gPreSkinSrvCacheGeneration.fetch_add(1, std::memory_order_relaxed);
	ReleaseSRWLockExclusive(&gPreSkinLock);
	discardedSrvViews.clear();
	ReleaseMovedPreSkinResources(&releasePreSkinResources);

	DX12PreSkinReleaseBatch releaseBatch;
	// A config generation does not end a recording or complete GPU work.
	// Leave the shared descriptor ring and the recording/fence references in
	// place while later commands start using the new config.
	DX12ModRunPresentMaintenance();
	// Configuration reload is the ownership boundary for the durable resize
	// cache. Do not move this clear into DX12ModBeginFrame: consumer command lists
	// can legitimately be recorded after Present while referring to the previous
	// producer's original GPU VA.
// The draw-SRV persistent mirror cache holds dedicated descriptor heaps
// created on this device; drop them on the same ownership boundary.
DX12DrawSrvReplacementUtils::ClearDrawSrvMirrorCache();
	ClearPreSkinOutputResizeCache();
	ReleasePreSkinReleaseBatch(&releaseBatch);
}



bool ProducerMatchesReplacementTarget(
	const DX12ComputeUavProducer &producer, const DX12VertexLimitRaiseConfig &vlr)
{
	if (!producer.hasDescriptor)
		return false;
	const DX12DescriptorSummary &descriptor = producer.descriptor;
	if (descriptor.kind != "UAV" || descriptor.viewDimension != D3D12_UAV_DIMENSION_BUFFER)
		return false;
	if (vlr.uavByteStride && descriptor.structureByteStride &&
		descriptor.structureByteStride != vlr.uavByteStride)
		return false;
	if (vlr.overrideByteWidth && descriptor.viewSize)
	{
		// A view that already covers the override range means the
		// creation-time resize + UAV expansion won for this buffer: the CS
		// output and the IA views both live in the expanded game buffer
		// (ExpandInPlaceVertexBufferView extends SizeInBytes without
		// redirecting). Hijacking this dispatch's output to the mod scratch
		// would split writes and reads across two buffers (CS writes the
		// scratch, draws read the expanded game buffer -> persistent
		// mismatch twitching), so leave such producers unpatched.
		if (descriptor.viewSize >= vlr.overrideByteWidth)
			return false;
		if (descriptor.viewSize + static_cast<UINT64>(vlr.overrideByteStride) * 4096 < vlr.overrideByteWidth)
			return false;
	}
	return true;
}


void SetBasePaths(const wchar_t *configPath)
{
	gConfigPath = configPath ? configPath : L"";
	gBaseDir = gConfigPath;
	if (!gBaseDir.empty()) {
		wchar_t path[MAX_PATH];
		wcsncpy_s(path, gBaseDir.c_str(), _TRUNCATE);
		PathRemoveFileSpecW(path);
		gBaseDir = path;
	}
	if (gBaseDir.empty())
		gBaseDir = L".";
	Bunny::DX12CustomShaderCompile::SetFallbackRootDir(gBaseDir);
}


bool DX12ModResolveExpandedPreSkinBufferWidth(
	ID3D12Resource *resource, UINT vertexStride, UINT64 *outputByteWidth)
{
	if (outputByteWidth)
		*outputByteWidth = 0;
	if (!resource || !outputByteWidth || !DX12RuntimeState::IsModsMasterEnabled())
		return false;

	DX12ExpandedPreSkinBufferPrivateData info;
	UINT infoSize = sizeof(info);
	if (FAILED(resource->GetPrivateData(
			DX12ExpandedPreSkinBufferPrivateDataGuid, &infoSize, &info)) ||
	    infoSize != sizeof(info) || info.version != 1 ||
	    !info.outputByteWidth ||
	    (vertexStride && info.vertexStride && vertexStride != info.vertexStride))
		return false;

	const D3D12_RESOURCE_DESC resourceDesc = resource->GetDesc();
	if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
	    info.outputByteWidth > resourceDesc.Width)
		return false;

	// Private data follows the resource through frame buffering, but the INI can
	// be reloaded while that resource remains alive. Require a current VLR with
	// the same shape so stale tags cannot reactivate a removed configuration.
	bool configured = false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	for (const DX12VertexLimitRaiseConfig &vlr : gVertexLimitRaiseConfigs) {
		if (vlr.overrideByteWidth == info.outputByteWidth &&
		    (!info.vertexStride || vlr.overrideByteStride == info.vertexStride)) {
			configured = true;
			break;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	if (!configured) {
		if (const auto creationTable = gCreationTextureOverrideTable.load(std::memory_order_acquire)) {
			const auto matchesCfg = [&](const Bunny::TextureOverrideConfig &cfg) {
				return cfg.hasVertexLimitRaise &&
					cfg.overrideByteWidth == info.outputByteWidth &&
					(!info.vertexStride || cfg.overrideByteStride == info.vertexStride);
			};
			for (const auto &rule : creationTable->rules) {
				if (rule && rule->config && matchesCfg(*rule->config)) {
					configured = true;
					break;
				}
			}
			if (!configured) {
				for (const auto &[h, bucket] : creationTable->exactHashRules) {
					(void)h;
					for (const auto &rule : bucket) {
						if (rule && rule->config && matchesCfg(*rule->config)) {
							configured = true;
							break;
						}
					}
					if (configured)
						break;
				}
			}
		}
	}
	if (!configured)
		return false;

	*outputByteWidth = info.outputByteWidth;
	return true;
}

static constexpr GUID kResizedVlrBufferPrivateDataGuid =
	{0x6a9d41e3, 0x5c2b, 0x4f7a, {0x91, 0x3e, 0x84, 0x20, 0xd5, 0x7c, 0x19, 0x4b}};

bool DX12ModAdjustUavDesc(
	ID3D12Resource *resource, D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, const char *source)
{
	if (!resource || !desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
		return false;
	const auto creationTable = gCreationTextureOverrideTable.load(std::memory_order_acquire);
	const bool hasCreationRules = creationTable &&
		(!creationTable->rules.empty() || !creationTable->exactHashRules.empty());
	if (gHasVertexLimitRaiseConfigs == 0 && !hasCreationRules)
		return false;

	UINT bytesPerElement = desc->Buffer.StructureByteStride;
	if (!bytesPerElement && (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW))
		bytesPerElement = 4;
	if (!bytesPerElement && desc->Format != DXGI_FORMAT_UNKNOWN)
		bytesPerElement = DX12PsoInputLayoutUtils::FormatSize(desc->Format);
	if (!bytesPerElement)
		return false;

	D3D12_RESOURCE_DESC resourceDesc = resource->GetDesc();
	if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return false;

	// Scope UAV expansion strictly to buffers that were actually resized at
	// creation time by a VLR/creation override, never unrelated large buffers.
	UINT64 resizedWidth = 0;
	UINT tagSize = sizeof(resizedWidth);
	if (FAILED(resource->GetPrivateData(kResizedVlrBufferPrivateDataGuid, &tagSize, &resizedWidth)) ||
		tagSize != sizeof(resizedWidth) || resizedWidth == 0 || resizedWidth != resourceDesc.Width)
		return false;

	DX12VertexLimitRaiseConfig match;
	UINT64 matchedTargetNumElements = 0;
	bool found = false;
	auto considerCandidate = [&](uint32_t overrideByteStride,
	                             uint32_t uavByteStride,
	                             UINT64 overrideByteWidth,
	                             UINT64 overrideNumElements) {
		const uint32_t targetStride = uavByteStride ? uavByteStride : overrideByteStride;
		if (!overrideNumElements || !targetStride)
			return;
		if (bytesPerElement != targetStride)
			return;
		if (overrideNumElements <= desc->Buffer.FirstElement)
			return;
		const UINT64 targetNumElements = overrideNumElements - desc->Buffer.FirstElement;
		if (desc->Buffer.NumElements >= targetNumElements)
			return;
		const UINT64 requiredBytes = overrideNumElements * bytesPerElement;
		if (resourceDesc.Width < requiredBytes)
			return;
		if (!found || targetNumElements > matchedTargetNumElements) {
			match.overrideByteStride = overrideByteStride;
			match.uavByteStride = targetStride;
			match.overrideByteWidth = overrideByteWidth;
			match.overrideNumElements = overrideNumElements;
			matchedTargetNumElements = targetNumElements;
			found = true;
		}
	};

	if (gHasVertexLimitRaiseConfigs != 0) {
		if (!TryAcquireSRWLockShared(&gModLock))
			return false;
		for (const DX12VertexLimitRaiseConfig &vlr : gVertexLimitRaiseConfigs) {
			considerCandidate(
				vlr.overrideByteStride, vlr.uavByteStride,
				vlr.overrideByteWidth, vlr.overrideNumElements);
		}
		ReleaseSRWLockShared(&gModLock);
	}
	if (hasCreationRules) {
		for (const auto &rule : creationTable->rules) {
			if (!rule || !rule->config)
				continue;
			const auto &cfg = *rule->config;
			if (!cfg.hasVertexLimitRaise)
				continue;
			considerCandidate(
				cfg.overrideByteStride, cfg.uavByteStride,
				cfg.overrideByteWidth, cfg.overrideNumElements);
		}
		for (const auto &[h, bucket] : creationTable->exactHashRules) {
			(void)h;
			for (const auto &rule : bucket) {
				if (!rule || !rule->config)
					continue;
				const auto &cfg = *rule->config;
				if (!cfg.hasVertexLimitRaise)
					continue;
				considerCandidate(
					cfg.overrideByteStride, cfg.uavByteStride,
					cfg.overrideByteWidth, cfg.overrideNumElements);
			}
		}
	}

	if (!found)
		return false;

	// DX11 stores the VLR size on the resized buffer object. DX12 additionally
	// freezes the readable range in every VBV, so keep the matching VLR shape on
	// the resource itself. A section-global "latest producer" is insufficient:
	// frame generation and capture increase the number of in-flight frame
	// resources, and a later PreSkin dispatch can replace that entry before an
	// earlier command list records its IA binding.
	DX12ExpandedPreSkinBufferPrivateData info;
	info.vertexStride = match.overrideByteStride;
	info.uavStride = match.uavByteStride;
	info.outputByteWidth = match.overrideByteWidth;
	const HRESULT hr = resource->SetPrivateData(
		DX12ExpandedPreSkinBufferPrivateDataGuid, sizeof(info), &info);
	if (FAILED(hr)) {
		DX12_PROF_COUNT("Rm.PreSkinExpandedTagFail");
		return false;
	}

	gExpandedUavResourceCount.fetch_add(1u, std::memory_order_release);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitExpandedUav, true);
	desc->Buffer.NumElements = static_cast<UINT>(matchedTargetNumElements);
	return true;
}


UINT64 DescriptorViewSize(const DX12DescriptorSummary &descriptor)
{
	if (descriptor.viewSize)
		return descriptor.viewSize;
	if (descriptor.hasResourceDesc &&
		descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
		descriptor.resourceDesc.Width > descriptor.resourceOffset)
		return descriptor.resourceDesc.Width - descriptor.resourceOffset;
	return 0;
}


void SyncPreSkinDescriptorHeaps(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	ID3D12DescriptorHeap *cbvSrvUavHeap,
	ID3D12DescriptorHeap *samplerHeap)
{
	if (runtimeState)
	{
		DX12CommandListRuntime::SetDescriptorHeaps(
			runtimeState, cbvSrvUavHeap, samplerHeap);
	}
	else
	{
		DX12CommandListRuntime::SetDescriptorHeaps(
			commandList, cbvSrvUavHeap, samplerHeap);
	}
	ID3D12DescriptorHeap *heaps[2] = {};
	UINT heapCount = 0;
	if (cbvSrvUavHeap)
		heaps[heapCount++] = cbvSrvUavHeap;
	if (samplerHeap)
		heaps[heapCount++] = samplerHeap;
	DX12BindingTracker::SetDescriptorHeaps(
		commandList, heapCount, heapCount ? heaps : nullptr);
}


void SyncPreSkinComputeRootDescriptorTable(
	ID3D12GraphicsCommandList *commandList,
	DX12SimulateContext *runtimeState,
	UINT rootParameterIndex,
	D3D12_GPU_DESCRIPTOR_HANDLE table)
{
	if (runtimeState)
	{
		DX12CommandListRuntime::RememberRootDescriptorTable(
			runtimeState, false, rootParameterIndex, table);
	}
	else
	{
		DX12CommandListRuntime::RememberRootDescriptorTable(
			commandList, false, rootParameterIndex, table);
	}
	DX12BindingTracker::SetComputeRootDescriptorTable(
		commandList, rootParameterIndex, table);
}


UINT AlignCbvSize(UINT size)
{
	return (size + 255u) & ~255u;
}


bool ReadPreSkinCbvBytesLocked(
	ID3D12Resource *resource, UINT64 sourceOffset, UINT viewBytes,
	std::vector<unsigned char> *bytes, HRESULT *hrOut)
{
	if (hrOut)
		*hrOut = E_FAIL;
	if (!resource || !viewBytes || !bytes)
		return false;
	const auto desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
	    sourceOffset > desc.Width || viewBytes > desc.Width - sourceOffset ||
	    sourceOffset > SIZE_MAX - viewBytes) {
		if (hrOut)
			*hrOut = E_INVALIDARG;
		return false;
	}

	// Upload CBVs are commonly rewritten in place every frame. Resource identity
	// and GPU VA therefore do not identify their contents; caching this read made
	// later PreSkin dispatches consume the first frame's constants indefinitely.
	bytes->resize(viewBytes);
	D3D12_RANGE readRange = {
		static_cast<SIZE_T>(sourceOffset),
		static_cast<SIZE_T>(sourceOffset + viewBytes)};
	void *sourceMapped = nullptr;
	const HRESULT hr = resource->Map(0, &readRange, &sourceMapped);
	if (SUCCEEDED(hr) && sourceMapped)
	{
		memcpy(bytes->data(),
			   static_cast<const unsigned char *>(sourceMapped) + sourceOffset,
			   viewBytes);
		D3D12_RANGE writtenRange = {};
		resource->Unmap(0, &writtenRange);
	}
	if (hrOut)
		*hrOut = hr;
	if (FAILED(hr) || !sourceMapped)
		return false;
	return true;
}

static bool IsNativePaletteUploadSource(ID3D12Resource *source, UINT64 offset, UINT64 size)
{
	D3D12_HEAP_PROPERTIES properties{};
	D3D12_HEAP_FLAGS flags{};
	const auto isUpload = [](D3D12_HEAP_TYPE type) {
		return type == D3D12_HEAP_TYPE_UPLOAD || type == D3D12_HEAP_TYPE_GPU_UPLOAD;
	};
	if (SUCCEEDED(source->GetHeapProperties(&properties, &flags))) {
		return isUpload(properties.Type) ||
			(properties.Type == D3D12_HEAP_TYPE_CUSTOM &&
				(properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
				 properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK));
	}
	// Placed buffers can lack a usable resource-level GetHeapProperties
	// result. Their creation record still identifies the owning upload heap.
	const auto base = source->GetGPUVirtualAddress();
	DX12BufferResourceSummary allocation;
	return base && offset <= UINT64_MAX - base &&
		DX12ResolveTrackedBufferResourceByGpuVa(base + offset, size, &allocation) &&
		allocation.resource == source && allocation.hasResourceHeapType &&
		isUpload(static_cast<D3D12_HEAP_TYPE>(allocation.resourceHeapType));
}

static DX12NativeDrawPaletteUpload RecordGpuNativePalette(ID3D12GraphicsCommandList *list,
	ID3D12Resource *source, UINT64 offset, UINT bytes, UINT stride)
{
	auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!runtime || !runtime->recordingAllocator || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
		return {};
	DX12NativeDrawPaletteUpload result;
	const auto slot = gGpuPalettePool.Acquire(device.Get(), bytes);
	if (slot) {
		result.resource = slot->Resource();
		result.gpuSlot = slot;
		DX12RetainRecordedPipelineObject(list, runtime, slot.Get());
		DX12_PROF_COUNT("Rm.NativePaletteGpuPoolUses");
	} else {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap.CreationNodeMask = heap.VisibleNodeMask = 1;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = bytes;
		desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
			nullptr, IID_PPV_ARGS(&result.resource))))
			return {};
		DX12RetainRecordedPipelineObject(list, runtime, result.resource.Get());
		DX12_PROF_COUNT("Rm.NativePaletteGpuPoolFallback");
	}

	DX12RetainRecordedPipelineObject(list, runtime, source);
	DX12InternalReplayScope internalReplay;
	list->CopyBufferRegion(result.resource.Get(), 0, source, offset, bytes);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {result.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE};
	list->ResourceBarrier(1, &barrier);
	result.byteWidth = bytes;
	result.stride = stride;
	result.device = device.Get();
	DX12_PROF_COUNT("Rm.NativePaletteGpuSnapshots");
	return result;
}

void DX12ModRecordNativePaletteCopy(ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *destination, UINT64 destinationOffset, ID3D12Resource *source,
	UINT64 sourceOffset, UINT64 bytes)
{
	if (!gNativePaletteEnabled.load(std::memory_order_acquire))
		return;
	// The bit is set once when the destination first becomes a palette. A hit
	// still requires the exact resource and allocation generation under lock.
	const UINT bit = NativePaletteTagBit(destination);
	if (!(gNativePaletteTagBits[bit / 64].load(std::memory_order_acquire) & (UINT64{1} << (bit % 64))))
		return;
	std::unique_lock lock(gNativePaletteLock);
	const auto tag = gNativePaletteTags.find(destination);
	if (tag == gNativePaletteTags.end())
		return;

	const auto palette = tag->second;
	DX12BufferResourceSummary resolved;
	if (!DX12ResolveTrackedBufferResourceByGpuVa(palette.address, palette.width, &resolved) ||
		resolved.resource != destination || resolved.resourceGeneration != palette.generation) {
		const auto list = gNativePaletteLists.find(commandList);
		if (list != gNativePaletteLists.end())
			list->second.Invalidate(palette.generation);
		TraceNativePaletteFailure(1, "copy_destination_reassigned", palette.role, commandList, destination);
		gNativePaletteTags.erase(tag);
		return;
	}

	std::vector<unsigned char> data;
	bool recorded = false;
	if (palette.role && destinationOffset == 0 && palette.width == bytes && source) {
		const UINT64 sourceWidth = source->GetDesc().Width;
		if (sourceOffset <= sourceWidth && bytes <= sourceWidth - sourceOffset &&
			IsNativePaletteUploadSource(source, sourceOffset, bytes)) {
			if (palette.gpuHistory) {
				const UINT64 reload = DX12ModGetReloadGenerationFast();
				lock.unlock();
				auto snapshot = RecordGpuNativePalette(commandList, source, sourceOffset, static_cast<UINT>(bytes), palette.stride);
				lock.lock();
				if (!gNativePaletteEnabled.load(std::memory_order_acquire) || DX12ModGetReloadGenerationFast() != reload)
					return;
				if (snapshot.resource) {
					auto &recording = gGpuPaletteRecordings[commandList];
					if (!recording) {
						recording = std::make_shared<DX12GpuPaletteRecording>();
						gGpuPalettePending.fetch_add(1, std::memory_order_release);
					}
					snapshot.gpuRecording = recording;
					gNativePaletteLists[commandList].RecordGpu(palette.generation, palette.role, std::move(snapshot));
					return;
				}
			} else if (ReadPreSkinCbvBytesLocked(source, sourceOffset, static_cast<UINT>(bytes), &data, nullptr)) {
				gNativePaletteLists[commandList].Record(palette.generation, palette.role, palette.stride, std::move(data));
				recorded = true;
			}
		}
	}
	if (!recorded) {
		gNativePaletteLists[commandList].Invalidate(palette.generation);
		TraceNativePaletteFailure(1, "copy_upload_unavailable", palette.role, commandList, source);
	}
}

// Dropping a patched buffer's last reference is a driver-side free, and on this
// machine that costs ~150-200us per resource. The cache flush used to hand ~65
// entries to Release() in one loop inside the patch path, which measured as a
// 10-13ms stall (CreateInsert maxUs 9239-12894 against a ResourceCommitted
// maxUs of 807-1170 in the same windows) - a visible hitch roughly once per
// 1.3 windows. Entries are parked here instead and dropped a few per patch call:
// the same total work, no longer arriving as a single burst. The list is bounded
// by the flush itself (arrival ~1 resource per frame, drain 2 per patch call).
static constexpr UINT kPreSkinCbvPatchReleasePerCall = 2;
static constexpr size_t kPreSkinCbvPatchPendingReleaseMax = 512;
static SRWLOCK gPreSkinCbvPatchReleaseLock = SRWLOCK_INIT;
static std::vector<ID3D12Resource *> gPreSkinCbvPatchPendingRelease;

// Hands one reference to the deferred-release list. Never release while holding
// the list lock: the final Release re-enters the wrapper registry.
static void ParkPreSkinCbvPatchRelease(ID3D12Resource *resource)
{
	if (!resource)
		return;
	AcquireSRWLockExclusive(&gPreSkinCbvPatchReleaseLock);
	const bool overflow =
		gPreSkinCbvPatchPendingRelease.size() >= kPreSkinCbvPatchPendingReleaseMax;
	if (!overflow)
		gPreSkinCbvPatchPendingRelease.push_back(resource);
	ReleaseSRWLockExclusive(&gPreSkinCbvPatchReleaseLock);
	if (overflow)
		resource->Release();
}

static void DrainPreSkinCbvPatchRelease()
{
	for (UINT released = 0; released < kPreSkinCbvPatchReleasePerCall; ++released)
	{
		ID3D12Resource *resource = nullptr;
		AcquireSRWLockExclusive(&gPreSkinCbvPatchReleaseLock);
		if (!gPreSkinCbvPatchPendingRelease.empty())
		{
			resource = gPreSkinCbvPatchPendingRelease.back();
			gPreSkinCbvPatchPendingRelease.pop_back();
		}
		ReleaseSRWLockExclusive(&gPreSkinCbvPatchReleaseLock);
		if (!resource)
			return;
		resource->Release();
	}
}


UINT64 HashPreSkinCbvBytes(const std::vector<unsigned char> &bytes)
{
	UINT64 hash = 1469598103934665603ull;
	for (unsigned char value : bytes)
	{
		hash ^= value;
		hash *= 1099511628211ull;
	}
	return hash ? hash : 1;
}


void ReleasePreSkinCbvPatchCacheEntry(
	DX12PreSkinCbvPatchCacheEntry *entry)
{
	if (!entry)
		return;
	if (entry->patchedResource)
		ParkPreSkinCbvPatchRelease(entry->patchedResource);
	*entry = DX12PreSkinCbvPatchCacheEntry();
}


// Pre-skin CBV patch descriptors live in one shared, non-shader-visible
// CBV/SRV/UAV heap instead of a one-descriptor heap per cache entry. The heap
// is CPU-only - a hit copies its descriptor into the caller's heap with
// CopyDescriptorsSimple and the GPU never samples this heap - so a slot can be
// recycled as soon as the entry that owned it is gone. A CreateDescriptorHeap
// per patch cost hundreds of microseconds on the driver side.
static constexpr UINT kPreSkinCbvPatchPoolSlots = 256;

static ID3D12DescriptorHeap *gPreSkinCbvPatchPoolHeap = nullptr;
static ID3D12Device *gPreSkinCbvPatchPoolDevice = nullptr;
static UINT gPreSkinCbvPatchPoolIncrement = 0;
static UINT gPreSkinCbvPatchPoolUsed = 0;
// The mod lock serializes allocation. Pages are append-only, not a frame ring:
// FG may keep an earlier command list alive while later constants are patched.
static DX12UploadPageAllocator gPreSkinCbvPatchUploads;

// Caller holds the mod lock (every caller of the patch cache does).
static D3D12_CPU_DESCRIPTOR_HANDLE AcquirePreSkinCbvPatchDescriptor(
	ID3D12Device *device)
{
	D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
	if (!device)
		return handle;
	if (gPreSkinCbvPatchPoolHeap && gPreSkinCbvPatchPoolDevice != device)
	{
		gPreSkinCbvPatchPoolHeap->Release();
		gPreSkinCbvPatchPoolHeap = nullptr;
		gPreSkinCbvPatchPoolDevice = nullptr;
		gPreSkinCbvPatchPoolUsed = 0;
	}
	if (!gPreSkinCbvPatchPoolHeap)
	{
		D3D12_DESCRIPTOR_HEAP_DESC poolDesc = {};
		poolDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		poolDesc.NumDescriptors = kPreSkinCbvPatchPoolSlots;
		poolDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		if (FAILED(device->CreateDescriptorHeap(
				&poolDesc, IID_PPV_ARGS(&gPreSkinCbvPatchPoolHeap))) ||
			!gPreSkinCbvPatchPoolHeap)
		{
			gPreSkinCbvPatchPoolHeap = nullptr;
			return handle;
		}
		gPreSkinCbvPatchPoolDevice = device;
		gPreSkinCbvPatchPoolIncrement = device->GetDescriptorHandleIncrementSize(
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	}
	if (gPreSkinCbvPatchPoolUsed >= kPreSkinCbvPatchPoolSlots)
		return handle;
	handle = gPreSkinCbvPatchPoolHeap->GetCPUDescriptorHandleForHeapStart();
	handle.ptr += static_cast<SIZE_T>(gPreSkinCbvPatchPoolUsed) *
		gPreSkinCbvPatchPoolIncrement;
	++gPreSkinCbvPatchPoolUsed;
	return handle;
}


static UINT64 gPreSkinCbvPatchCacheClearEpoch = 1;

void ClearPreSkinCbvPatchCache()
{
	++gPreSkinCbvPatchCacheClearEpoch;
	for (auto &item : gPreSkinCbvPatchCache)
		ReleasePreSkinCbvPatchCacheEntry(&item.second);
	gPreSkinCbvPatchCache.clear();
	gPreSkinCbvPatchUploads.Reset();
	// No entry is left, so every pooled patch descriptor slot is free again.
	gPreSkinCbvPatchPoolUsed = 0;
}


// Re-resolves the resource backing a compute binding from its GPU VA. The
// pre-skin binding caches are validated by content-addressed descriptor value
// IDs which do not capture the resource LIFETIME: after a scene switch the
// game can destroy a buffer and recreate it at the same VA (pooled
// allocations, COM-address reuse), leaving a cached binding with a dangling
// resource pointer while every value ID - and therefore every cache - still
// matches. Dereferencing that stale pointer (Map/GetDesc/GetGPUVirtualAddress)
// is undefined behaviour that corrupts the vertex-count patch and the output
// resize. Resolving by the resource VA always yields the current allocation
// at that address; the embedded pointer is used only when the VA is unknown
// or the tracker cannot resolve it.
static ID3D12Resource *ResolvePreSkinBindingResource(
	const DX12DescriptorSummary &descriptor)
{
	ID3D12Resource *resource = descriptor.resource;
	const UINT64 gpuVa = descriptor.gpuVirtualAddress;
	if (!resource || !gpuVa)
		return resource;
	DX12BufferResourceSummary resolved;
	if (DX12ResolveBufferResourceByGpuVa(
			gpuVa, descriptor.viewSize ? descriptor.viewSize : 1,
			&resolved) &&
		resolved.resource)
		return resolved.resource;
	return resource;
}

static const DX12CurrentComputeUavBinding *FindNativePaletteSrv(
	const std::vector<DX12CurrentComputeUavBinding> &srvs, const Bunny::TextureOverrideConfig &config)
{
	const auto it = std::find_if(srvs.begin(), srvs.end(), [&config](const auto &srv) {
		return srv.shaderRegister == config.nativePaletteSrvSlot &&
			srv.registerSpace == config.nativePaletteSrvSpace && !srv.rootDescriptor &&
			srv.hasDescriptor && srv.descriptor.kind == "SRV" &&
			srv.descriptor.viewDimension == D3D12_SRV_DIMENSION_BUFFER &&
			srv.descriptor.structureByteStride &&
			srv.descriptor.structureByteStride <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES;
	});
	return it == srvs.end() ? nullptr : &*it;
}

bool DX12ObserveNativePalette(ID3D12GraphicsCommandList *commandList,
	const Bunny::TextureOverrideConfig &config, const DX12CurrentComputeUavBinding &palette,
	std::vector<unsigned char> &packet, UINT64 *sourceGeneration, DX12NativeDrawPaletteUpload *gpu)
{
	if (!gNativePaletteEnabled.load(std::memory_order_acquire))
		return false;
	const auto &descriptor = palette.descriptor;
	const UINT stride = descriptor.structureByteStride;
	if (!stride || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
		return false;
	const UINT64 width = DescriptorViewSize(descriptor);
	const UINT64 rows = width / stride;
	DX12BufferResourceSummary resolved;
	if (descriptor.firstElement || descriptor.resourceOffset || !rows || rows > NativePaletteMaxRows ||
		width != rows * stride ||
		!DX12ResolveTrackedBufferResourceByGpuVa(descriptor.gpuVirtualAddress, width, &resolved) ||
		resolved.resource != descriptor.resource || !resolved.resourceGeneration ||
		resolved.resourceOffset || !resolved.hasResourceDesc || resolved.resourceDesc.Width != width) {
		TraceNativePaletteFailure(0, "view_identity_unavailable", config.hash, commandList, descriptor.resource);
		return false;
	}

	std::lock_guard lock(gNativePaletteLock);
	if (!gNativePaletteEnabled.load(std::memory_order_acquire))
		return false;
	if (gNativePaletteTags.size() >= 512 && !gNativePaletteTags.contains(resolved.resource))
		gNativePaletteTags.clear();
	const auto [tag, added] = gNativePaletteTags.try_emplace(resolved.resource, NativePaletteTag{
		config.hash, resolved.gpuVirtualAddress, resolved.resourceGeneration, width, stride, config.nativePaletteGpuHistory});
	if (added) {
		const UINT bit = NativePaletteTagBit(resolved.resource);
		gNativePaletteTagBits[bit / 64].fetch_or(UINT64{1} << (bit % 64), std::memory_order_release);
	}
	if (!added && tag->second.generation != resolved.resourceGeneration) {
		tag->second = {config.hash, resolved.gpuVirtualAddress, resolved.resourceGeneration, width, stride, config.nativePaletteGpuHistory};
	} else if (tag->second.role != config.hash || tag->second.stride != stride ||
		tag->second.gpuHistory != config.nativePaletteGpuHistory) {
		tag->second.role = 0;
	}
	if (sourceGeneration)
		*sourceGeneration = resolved.resourceGeneration;
	const auto list = gNativePaletteLists.find(commandList);
	return tag->second.role && list != gNativePaletteLists.end() &&
		list->second.Copy(resolved.resourceGeneration, config.hash, rows, stride, packet, gpu);
}

static DX12NativeDrawPaletteUpload AllocateNativePaletteUploadLocked(ID3D12Device *device, UINT stride,
	const std::vector<unsigned char> &bytes)
{
	D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	ID3D12Resource *resource = nullptr;
	const auto byteWidth = static_cast<UINT>(bytes.size());
	// The published byte count is a whole number of rows. If the preferred
	// page cannot be created, allow the smaller, legacy allocation to succeed.
	if (!gNativePaletteStorage.Allocate(device, bytes.data(), byteWidth, &resource, &address, stride, NativePalettePageBytes) &&
		(byteWidth >= NativePalettePageBytes ||
		 !gNativePaletteStorage.Allocate(device, bytes.data(), byteWidth, &resource, &address, stride)))
		return {};
	DX12NativeDrawPaletteUpload upload;
	upload.resource.Attach(resource);
	upload.resourceOffset = address - resource->GetGPUVirtualAddress();
	upload.byteWidth = byteWidth;
	upload.stride = stride;
	return upload;
}

void DX12PublishNativePaletteRecording(ID3D12GraphicsCommandList *commandList,
	const Bunny::TextureOverrideConfig &config, UINT64 sourceGeneration, UINT64 reloadGeneration,
	UINT stride, const std::vector<unsigned char> &bytes)
{
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	const bool valid = sourceGeneration && stride && stride <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES &&
		!bytes.empty() && bytes.size() % stride == 0 && bytes.size() / stride <= NativePaletteMaxRows &&
		SUCCEEDED(commandList->GetDevice(IID_PPV_ARGS(&device)));
	DX12NativeDrawPaletteUpload upload;
	LONG present = -1;
	{
		std::lock_guard lock(gNativePaletteLock);
		if (!gNativePaletteEnabled.load(std::memory_order_acquire) || reloadGeneration != DX12ModGetReloadGenerationFast())
			return;
		present = DX12RuntimeState::GetPresentCount();
		if (valid)
			upload = AllocateNativePaletteUploadLocked(device.Get(), stride, bytes);
	}
	const DX12ComputeBufferSnapshot snapshot{std::move(upload.resource), upload.byteWidth, upload.stride,
		DXGI_FORMAT_UNKNOWN, upload.resourceOffset, true};
	DX12PublishFrameBuffer(device.Get(), reloadGeneration, present, {sourceGeneration, 0},
		config.nativePaletteRecording, config.nativePreviousPaletteRecording, snapshot);
}

void DX12PublishNativeDrawPalette(const DX12DescriptorSummary &output,
	UINT64 reloadGeneration, UINT stride, std::vector<unsigned char> bytes, DX12NativeDrawPaletteUpload gpu,
	uint32_t role, uint32_t peer)
{
	const UINT64 viewBytes = DescriptorViewSize(output);
	DX12BufferResourceSummary resolved;
	if (output.kind != "UAV" || !output.resource || !viewBytes || !output.structureByteStride ||
		!DX12ResolveTrackedBufferResourceByGpuVa(output.gpuVirtualAddress, viewBytes, &resolved) ||
		resolved.resource != output.resource || !resolved.resourceGeneration ||
		resolved.resourceOffset || resolved.viewSize < viewBytes)
		return;

	std::lock_guard lock(gNativePaletteLock);
	if (!gNativePaletteEnabled.load(std::memory_order_acquire) ||
		reloadGeneration != DX12ModGetReloadGenerationFast())
		return;
	AdvanceNativePaletteFrameLocked(DX12RuntimeState::GetPresentCount());
	const size_t paletteBytes = gpu.gpuRecording ? gpu.byteWidth : bytes.size();
	if (!paletteBytes || !stride || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
		paletteBytes % stride || paletteBytes / stride > NativePaletteMaxRows ||
		(gpu.gpuRecording && (!gpu.resource || gpu.stride != stride || !gpu.device))) {
		gNativeDrawPalettes.erase(resolved.resourceGeneration);
		return;
	}
	if (gNativeDrawPalettes.size() >= 512 && !gNativeDrawPalettes.contains(resolved.resourceGeneration))
		return;
	if (gpu.gpuRecording && role && peer) {
		const auto [existing, added] = gNativeDrawPalettePeers.try_emplace(
			std::pair{gpu.gpuRecording.get(), role}, resolved.resourceGeneration);
		// More than one output with the same role in this producer list is
		// ambiguous. Retain the native draw fallback for the entire frame.
		if (!added && existing->second != resolved.resourceGeneration)
			existing->second = 0;
	}
	gNativeDrawPalettes.insert_or_assign(resolved.resourceGeneration, NativeDrawPalette{
		reloadGeneration, viewBytes, output.structureByteStride, stride, std::move(bytes), std::move(gpu), role, peer});
}

bool DX12AcquireNativeDrawPalette(ID3D12Device *device, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12NativeDrawPaletteUpload *upload, bool previousFrame, ID3D12GraphicsCommandList *consumer, bool peer)
{
	if (!device || !upload || !gNativePaletteEnabled.load(std::memory_order_acquire))
		return false;
	DX12BufferResourceSummary resolved;
	if (!view.SizeInBytes ||
		!DX12ResolveTrackedBufferResourceByGpuVa(view.BufferLocation, view.SizeInBytes, &resolved) ||
		!resolved.resourceGeneration || resolved.resourceOffset)
		return false;

	std::lock_guard lock(gNativePaletteLock);
	AdvanceNativePaletteFrameLocked(DX12RuntimeState::GetPresentCount());
	auto &palettes = previousFrame ? gPreviousNativeDrawPalettes : gNativeDrawPalettes;
	const auto found = palettes.find(resolved.resourceGeneration);
	if (found == palettes.end())
		return false;
	auto &anchor = found->second;
	if (anchor.reloadGeneration != DX12ModGetReloadGenerationFast() ||
		anchor.viewBytes != view.SizeInBytes || anchor.vertexStride != view.StrideInBytes)
		return false;
	auto *selected = &anchor;
	if (peer) {
		if (!anchor.upload.gpuRecording || !anchor.peerRole)
			return false;
		const auto &peers = previousFrame ? gPreviousNativeDrawPalettePeers : gNativeDrawPalettePeers;
		const auto id = peers.find({anchor.upload.gpuRecording.get(), anchor.peerRole});
		if (id == peers.end() || !id->second)
			return false;
		const auto match = palettes.find(id->second);
		if (match == palettes.end() || match->second.role != anchor.peerRole ||
			match->second.peerRole != anchor.role ||
			match->second.upload.gpuRecording != anchor.upload.gpuRecording)
			return false;
		selected = &match->second;
		DX12_PROF_COUNT("Rm.NativePaletteGpuPeerCandidate");
	}
	auto &sample = *selected;
	if (sample.upload.gpuRecording) {
		if (DX12Wrapper::Unwrap(device) != sample.upload.device)
			return false;
		// A different list already depends on the native output VB matched above.
		// The snapshot was copied in that VB producer's recording, before its dispatch.
		if (!sample.upload.gpuRecording->submitted.load(std::memory_order_acquire)) {
			const auto recorded = gGpuPaletteRecordings.find(consumer);
			if (recorded == gGpuPaletteRecordings.end() || recorded->second != sample.upload.gpuRecording)
				return false;
		}
		DX12_PROF_COUNT(previousFrame ? "Rm.NativePaletteGpuPreviousViews" : "Rm.NativePaletteGpuCurrentViews");
	}
	if (!sample.upload.resource)
		sample.upload = AllocateNativePaletteUploadLocked(device, sample.paletteStride, sample.bytes);
	if (!sample.upload.resource)
		return false;
	*upload = sample.upload;
	return true;
}

static bool FindPreSkinVertexCountOffsets(const std::vector<unsigned char> &bytes,
	UINT32 expected, const std::optional<std::vector<uint32_t>> &configuredOffsets, UINT *inferredOffset)
{
	if (bytes.size() < sizeof(UINT32))
		return false;
	const auto matchesCount = [&](size_t offset) {
		UINT32 candidate;
		memcpy(&candidate, bytes.data() + offset, sizeof(candidate));
		return candidate == expected;
	};
	const size_t lastOffset = bytes.size() - sizeof(UINT32);
	if (configuredOffsets) {
		return !configuredOffsets->empty() &&
			std::all_of(configuredOffsets->begin(), configuredOffsets->end(), [&](UINT offset) {
				return offset <= lastOffset && matchesCount(offset);
			});
	}
	bool found = false;
	for (UINT offset = 0; offset <= lastOffset; offset += sizeof(UINT32)) {
		if (!matchesCount(offset))
			continue;
		if (found) {
			DX12_PROF_COUNT("Rm.PreSkinCbvPatchAmbiguous");
			return false;
		}
		found = true;
		*inferredOffset = offset;
	}
	return found;
}

struct DX12PreparedPreSkinCbvPatch
{
	UINT rootParameterIndex = 0;
	UINT descriptorOffset = 0;
	ID3D12Resource *patchedResource = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE cachedCpu = {};
	D3D12_CONSTANT_BUFFER_VIEW_DESC fallbackDesc = {};
	UINT64 cacheKeyHash = 0;
	UINT originalVertexCount = 0;
	UINT overrideVertexCount = 0;
};

static void ReleasePreparedPreSkinResources(
	std::vector<DX12PreparedPreSkinCbvPatch> &preparedCbvs,
	ID3D12Resource *&resizedUavResource,
	ID3D12Resource *&resizedVertexResource,
	ID3D12DescriptorHeap *&resizedUavHeap)
{
	for (DX12PreparedPreSkinCbvPatch &patch : preparedCbvs) {
		if (patch.patchedResource) {
			patch.patchedResource->Release();
			patch.patchedResource = nullptr;
		}
	}
	preparedCbvs.clear();
	if (resizedUavResource) {
		resizedUavResource->Release();
		resizedUavResource = nullptr;
	}
	if (resizedVertexResource) {
		resizedVertexResource->Release();
		resizedVertexResource = nullptr;
	}
	if (resizedUavHeap) {
		resizedUavHeap->Release();
		resizedUavHeap = nullptr;
	}
}

static bool PreparePreSkinVertexCountCbvLocked(
	ID3D12Device *device, const DX12CurrentComputeUavBinding &cbv,
	UINT expectedOriginalVertexCount, UINT overrideVertexCount,
	const std::optional<std::vector<uint32_t>> &configuredOffsets,
	DX12PreparedPreSkinCbvPatch *outPatch)
{
	DrainPreSkinCbvPatchRelease();
	if (!device || !overrideVertexCount || !outPatch)
		return false;
	*outPatch = {};
	if (!cbv.hasDescriptor || cbv.rootDescriptor || cbv.descriptor.kind != "CBV")
		return false;
	ID3D12Resource *cbvResource = ResolvePreSkinBindingResource(cbv.descriptor);
	if (!cbvResource)
		return false;

	const UINT64 sourceOffset = cbv.descriptor.resourceOffset;
	UINT viewBytes = cbv.descriptor.cbvSize;
	if (!viewBytes && cbv.descriptor.viewSize)
		viewBytes = static_cast<UINT>((std::min<UINT64>)(cbv.descriptor.viewSize, UINT_MAX));
	if (!viewBytes)
		viewBytes = 256;
	viewBytes = AlignCbvSize(viewBytes);

	std::vector<unsigned char> bytes;
	UINT32 originalVertexCount = 0;
	UINT64 patchedContentHash = 0;
	HRESULT hr = E_FAIL;
	{
		DX12_PROF_STAGE_SCOPE(PreSkinCbvReadPatchHash);
		if (!ReadPreSkinCbvBytesLocked(cbvResource, sourceOffset, viewBytes, &bytes, &hr))
			return false;

		UINT inferredOffset = 0;
		if (expectedOriginalVertexCount) {
			if (!FindPreSkinVertexCountOffsets(bytes, expectedOriginalVertexCount, configuredOffsets, &inferredOffset))
				return false;
			originalVertexCount = expectedOriginalVertexCount;
		} else {
			if (configuredOffsets || bytes.size() < sizeof(UINT32))
				return false;
			memcpy(&originalVertexCount, bytes.data(), sizeof(originalVertexCount));
			if (!originalVertexCount || originalVertexCount == overrideVertexCount)
				return false;
		}
		if (configuredOffsets) {
			for (UINT offset : *configuredOffsets)
				memcpy(bytes.data() + offset, &overrideVertexCount, sizeof(overrideVertexCount));
		} else {
			memcpy(bytes.data() + inferredOffset, &overrideVertexCount, sizeof(overrideVertexCount));
		}
		patchedContentHash = HashPreSkinCbvBytes(bytes);
	}

	outPatch->rootParameterIndex = cbv.rootParameterIndex;
	outPatch->descriptorOffset = cbv.descriptorOffset;
	outPatch->originalVertexCount = originalVertexCount;
	outPatch->overrideVertexCount = overrideVertexCount;

	{
		DX12_PROF_STAGE_SCOPE(PreSkinCbvCacheLookup);
		DX12PreSkinCbvPatchCacheKey patchKey;
		patchKey.viewBytes = viewBytes;
		patchKey.overrideVertexCount = overrideVertexCount;
		patchKey.contentHash = patchedContentHash;

		UINT64 reloadGen = DX12ModGetReloadGeneration();
		if (gPreSkinCbvPatchCacheGeneration != reloadGen ||
			(gPreSkinCbvPatchPoolDevice && gPreSkinCbvPatchPoolDevice != device))
		{
			ClearPreSkinCbvPatchCache();
			gPreSkinCbvPatchCacheGeneration = reloadGen;
		}

		auto cached = gPreSkinCbvPatchCache.find(patchKey);
		if (cached != gPreSkinCbvPatchCache.end() &&
			cached->second.patchedResource && cached->second.cbvCpu.ptr &&
			cached->second.generation == reloadGen &&
			cached->second.patchedBytes == bytes)
		{
			outPatch->patchedResource = cached->second.patchedResource;
			outPatch->patchedResource->AddRef();
			outPatch->cachedCpu = cached->second.cbvCpu;
			outPatch->cacheKeyHash = HashCombine64(
				gPreSkinCbvPatchCacheClearEpoch,
				HashCombine64(
					reinterpret_cast<UINT64>(cached->second.patchedResource),
					HashCombine64(static_cast<UINT64>(cached->second.cbvCpu.ptr), patchedContentHash)));
			return true;
		}
	}

	ID3D12Resource *patchedResource = nullptr;
	{
		DX12_PROF_STAGE_SCOPE(PreSkinCbvCreateInsert);
		if (gPreSkinCbvPatchCache.size() >= kPreSkinCbvPatchPoolSlots)
			ClearPreSkinCbvPatchCache();
		D3D12_GPU_VIRTUAL_ADDRESS patchedAddress = 0;
		if (!gPreSkinCbvPatchUploads.Allocate(device, bytes.data(), viewBytes,
				&patchedResource, &patchedAddress))
			return false;

		D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc = {};
		cbvDesc.BufferLocation = patchedAddress;
		cbvDesc.SizeInBytes = viewBytes;
		outPatch->patchedResource = patchedResource;
		outPatch->fallbackDesc = cbvDesc;

		D3D12_CPU_DESCRIPTOR_HANDLE cachedCpu =
			AcquirePreSkinCbvPatchDescriptor(device);
		if (cachedCpu.ptr)
		{
			device->CreateConstantBufferView(&cbvDesc, cachedCpu);
			DX12PreSkinCbvPatchCacheEntry entry;
			entry.patchedResource = patchedResource;
			entry.cbvCpu = cachedCpu;
			entry.generation = DX12ModGetReloadGeneration();
			entry.patchedBytes = bytes;
			patchedResource->AddRef();

			DX12PreSkinCbvPatchCacheKey patchKey;
			patchKey.viewBytes = viewBytes;
			patchKey.overrideVertexCount = overrideVertexCount;
			patchKey.contentHash = patchedContentHash;
			auto old = gPreSkinCbvPatchCache.find(patchKey);
			if (old != gPreSkinCbvPatchCache.end())
			{
				ReleasePreSkinCbvPatchCacheEntry(&old->second);
				gPreSkinCbvPatchCache.erase(old);
			}
			gPreSkinCbvPatchCache[patchKey] = entry;
			outPatch->cachedCpu = cachedCpu;
			outPatch->cacheKeyHash = HashCombine64(
				gPreSkinCbvPatchCacheClearEpoch,
				HashCombine64(
					reinterpret_cast<UINT64>(patchedResource),
					HashCombine64(static_cast<UINT64>(cachedCpu.ptr), patchedContentHash)));
		}
	}
	return true;
}

bool PatchPreSkinVertexCountCbvLocked(
	ID3D12Device *device, const DX12CurrentComputeUavBinding &cbv,
	UINT expectedOriginalVertexCount, UINT overrideVertexCount,
	const std::optional<std::vector<uint32_t>> &configuredOffsets,
	D3D12_CPU_DESCRIPTOR_HANDLE dst,
	std::vector<ID3D12Resource *> *temporaryResources,
	UINT *originalVertexCountOut,
	UINT *overrideVertexCountOut)
{
	if (!dst.ptr || !temporaryResources)
		return false;
	DX12PreparedPreSkinCbvPatch prepared;
	if (!PreparePreSkinVertexCountCbvLocked(
			device, cbv, expectedOriginalVertexCount, overrideVertexCount,
			configuredOffsets, &prepared))
		return false;
	if (prepared.cachedCpu.ptr) {
		device->CopyDescriptorsSimple(
			1, dst, prepared.cachedCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	} else {
		device->CreateConstantBufferView(&prepared.fallbackDesc, dst);
	}
	temporaryResources->push_back(prepared.patchedResource);
	if (originalVertexCountOut)
		*originalVertexCountOut = prepared.originalVertexCount;
	if (overrideVertexCountOut)
		*overrideVertexCountOut = prepared.overrideVertexCount;
	return true;
}


uint32_t HashComputeBufferBinding(const DX12CurrentComputeUavBinding &binding)
{
	if (!binding.hasDescriptor || !binding.descriptor.resource)
		return 0;
	const DX12DescriptorSummary &descriptor = binding.descriptor;
	const bool bufferView =
		(descriptor.kind == "UAV" &&
		 descriptor.viewDimension == D3D12_UAV_DIMENSION_BUFFER) ||
		(descriptor.kind == "SRV" &&
		 descriptor.viewDimension == D3D12_SRV_DIMENSION_BUFFER);
	if (!bufferView)
		return 0;

	UINT64 fallbackGpuVa = descriptor.gpuVirtualAddress + descriptor.resourceOffset;
	if (!fallbackGpuVa)
		fallbackGpuVa = binding.gpuVirtualAddress;
	const UINT64 fallbackSize = DescriptorViewSize(descriptor);
	if (!fallbackGpuVa && !fallbackSize)
		return 0;

	return DX12HashDescriptorBufferView(&descriptor, fallbackGpuVa, fallbackSize);
}


uint32_t HashComputeUavBinding(const DX12CurrentComputeUavBinding &uav)
{
	if (!uav.hasDescriptor || uav.descriptor.kind != "UAV" ||
		uav.descriptor.viewDimension != D3D12_UAV_DIMENSION_BUFFER)
		return 0;
	return HashComputeBufferBinding(uav);
}


uint64_t HashComputeBindingListForProbe(
	const std::vector<DX12CurrentComputeUavBinding> &bindings, bool srvs)
{
	uint64_t key = srvs ? 0x91f5e20a7d1f0c3bull : 0x4db13be47c2d6a91ull;
	const size_t maxItems = srvs ? 8 : 6;
	for (size_t i = 0; i < bindings.size() && i < maxItems; ++i)
	{
		const DX12CurrentComputeUavBinding &binding = bindings[i];
		key = HashCombine64(key, binding.rootParameterIndex);
		key = HashCombine64(key, binding.rangeIndex);
		key = HashCombine64(key, binding.shaderRegister);
		key = HashCombine64(key, binding.registerSpace);
		key = HashCombine64(key, binding.descriptorOffset);
		key = HashCombine64(key, srvs ? HashComputeBufferBinding(binding) : HashComputeUavBinding(binding));
		key = HashCombine64(key, DescriptorViewSize(binding.descriptor));
	}
	return key;
}


bool CanPatchPreSkinVertexCountCbvLocked(
	const DX12CurrentComputeUavBinding &cbv,
	UINT expectedOriginalVertexCount, const std::optional<std::vector<uint32_t>> &configuredOffsets)
{
	if (!expectedOriginalVertexCount)
		return !configuredOffsets;
	if (!cbv.hasDescriptor || cbv.rootDescriptor || cbv.descriptor.kind != "CBV")
		return false;
	// Read through the current allocation at the descriptor's GPU VA; the
	// cached binding may embed a resource freed and recreated at the same VA
	// after a scene switch (see ResolvePreSkinBindingResource).
	ID3D12Resource *cbvResource = ResolvePreSkinBindingResource(cbv.descriptor);
	if (!cbvResource)
		return false;

	const UINT64 sourceOffset = cbv.descriptor.resourceOffset;
	UINT viewBytes = cbv.descriptor.cbvSize;
	if (!viewBytes && cbv.descriptor.viewSize)
		viewBytes = static_cast<UINT>((std::min<UINT64>)(cbv.descriptor.viewSize, UINT_MAX));
	if (!viewBytes)
		viewBytes = 256;
	viewBytes = AlignCbvSize(viewBytes);

	std::vector<unsigned char> bytes;
	HRESULT hr = E_FAIL;
	if (!ReadPreSkinCbvBytesLocked(cbvResource, sourceOffset, viewBytes, &bytes, &hr))
		return false;

	UINT inferredOffset = 0;
	return FindPreSkinVertexCountOffsets(bytes, expectedOriginalVertexCount, configuredOffsets, &inferredOffset);
}


uint64_t HashComputeCbvListForProbe(
	const std::vector<DX12CurrentComputeUavBinding> &cbvs)
{
	uint64_t key = 0xa86f31b9dd3a7c55ull;
	const size_t maxItems = 8;
	for (size_t i = 0; i < cbvs.size() && i < maxItems; ++i)
	{
		const DX12CurrentComputeUavBinding &cbv = cbvs[i];
		key = HashCombine64(key, cbv.rootParameterIndex);
		key = HashCombine64(key, cbv.rangeIndex);
		key = HashCombine64(key, cbv.shaderRegister);
		key = HashCombine64(key, cbv.registerSpace);
		key = HashCombine64(key, cbv.descriptorOffset);
		key = HashCombine64(key, DescriptorViewSize(cbv.descriptor));
		key = HashCombine64(key, cbv.descriptor.resourceOffset);
		key = HashCombine64(key, cbv.descriptor.cbvSize);
	}
	return key;
}


uint64_t HashComputeRootConstantsForProbe(
	const std::vector<DX12CurrentRootConstants> &rootConstants)
{
	uint64_t key = 0x53df92ecf49b31a7ull;
	const size_t maxRoots = 4;
	for (size_t i = 0; i < rootConstants.size() && i < maxRoots; ++i)
	{
		const DX12CurrentRootConstants &root = rootConstants[i];
		key = HashCombine64(key, root.rootParameterIndex);
		for (UINT j = 0; j < 64; ++j)
		{
			if (!root.valueValid[j])
				continue;
			key = HashCombine64(key, j);
			key = HashCombine64(key, root.values[j]);
		}
	}
	return key;
}


bool FindComputeSrvByRegister(
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	uint32_t shaderRegister,
	const DX12CurrentComputeUavBinding **bindingOut,
	DX12PreSkinSrvHashResult *hashOut)
{
	for (const DX12CurrentComputeUavBinding &srv : srvs)
	{
		if (!srv.hasDescriptor || srv.descriptor.kind != "SRV" ||
			srv.descriptor.viewDimension != D3D12_SRV_DIMENSION_BUFFER)
			continue;
		if (srv.shaderRegister != shaderRegister)
			continue;
		DX12PreSkinSrvHashResult hash = {};
		hash.descriptorHash = HashComputeBufferBinding(srv);
		hash.sourceOffset = srv.descriptor.resourceOffset ? srv.descriptor.resourceOffset : srv.descriptor.bufferViewOffset;
		hash.viewBytes = DescriptorViewSize(srv.descriptor);
		if (!hash.viewBytes && srv.descriptor.bufferViewBytes)
			hash.viewBytes = srv.descriptor.bufferViewBytes;
		hash.stride = srv.descriptor.structureByteStride;
		if (bindingOut)
			*bindingOut = &srv;
		if (hashOut)
			*hashOut = hash;
		return true;
	}
	return false;
}


uint64_t HashPreSkinMatchSrvKeysForProbe(
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const Bunny::TextureOverrideConfig &config)
{
	// Key on the exact bindings MatchComputeInputSrvsTextureOverrideLocked
	// observes: the SRV at each configured register. A missing binding makes
	// the match fail, so that must invalidate the key too. sourceOffset /
	// viewBytes / stride are the same fields the hash probe reports; they are
	// subsumed by descriptorHash but kept as a cheap collision guard.
	uint64_t key = 0x5a3d9f21c7e4b608ull;
	for (const auto &expected : config.preSkinMatchCsSrvHashes)
	{
		key = HashCombine64(key, expected.first);
		key = HashCombine64(key, expected.second);
		const DX12CurrentComputeUavBinding *binding = nullptr;
		DX12PreSkinSrvHashResult actual = {};
		if (!FindComputeSrvByRegister(srvs, expected.first, &binding, &actual))
		{
			key = HashCombine64(key, 0xffffffffu);
			continue;
		}
		key = HashCombine64(key, actual.descriptorHash);
		key = HashCombine64(key, actual.sourceOffset);
		key = HashCombine64(key, actual.viewBytes);
		key = HashCombine64(key, actual.stride);
	}
	return key;
}


bool MatchComputeInputSrvsTextureOverrideLocked(
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const Bunny::TextureOverrideConfig &config)
{
	if (config.preSkinMatchCsSrvHashes.empty())
		return false;
	for (const auto &expected : config.preSkinMatchCsSrvHashes)
	{
		const DX12CurrentComputeUavBinding *binding = nullptr;
		DX12PreSkinSrvHashResult actual = {};
		if (!FindComputeSrvByRegister(srvs, expected.first, &binding, &actual))
		{
						return false;
		}
		const bool matched = actual.descriptorHash == expected.second;
				if (!matched)
			return false;
	}
	return true;
}


// Populate the SRV replacement set straight from the config's cs-tN table.
// Fresh matching has already compared the live descriptor-view geometry hashes,
// so repeating that comparison here is redundant. Sticky matching deliberately
// uses its own retained match proof rather than re-running the fresh matcher.
bool BuildPreSkinSrvReplacementsFromConfigLocked(
	const Bunny::TextureOverrideConfig &config,
	std::vector<DX12PreSkinSrvReplacementBinding> *replacements)
{
	if (!replacements)
		return false;
	replacements->clear();
	if (config.preSkinCsSrvResources.empty())
		return false;
	for (const auto &replacement : config.preSkinCsSrvResources)
	{
		DX12PreSkinSrvReplacementBinding binding;
		binding.replaceSlot = replacement.first;
		binding.shaderRegister = replacement.first;
		binding.resource = replacement.second;
		replacements->push_back(std::move(binding));
	}
	return !replacements->empty();
}



struct PreSkinMatchCsIndexedCandidate
{
	size_t order = 0;
	size_t index = 0;
};

struct PreSkinMatchCsSecondaryBucket
{
	std::vector<UINT> primarySrvSlots;
	std::unordered_map<uint64_t, std::vector<PreSkinMatchCsIndexedCandidate>> bySlotAndHash;
	std::vector<PreSkinMatchCsIndexedCandidate> fallbackIndices;
};

struct PreSkinMatchCsSecondaryIndex
{
	UINT64 reloadGeneration = 0;
	UINT64 invalidationGeneration = 0;
	size_t overridesSize = 0;
	size_t indexSize = 0;
	const void *overridesData = nullptr;
	std::unordered_map<uint64_t, PreSkinMatchCsSecondaryBucket> byCsHash;
};

static SRWLOCK gPreSkinSecondaryIndexLock = SRWLOCK_INIT;
static std::shared_ptr<const PreSkinMatchCsSecondaryIndex> gPreSkinSecondaryIndex;
static std::atomic<UINT64> gPreSkinSecondaryIndexGen{1};

static std::shared_ptr<const PreSkinMatchCsSecondaryIndex> BuildPreSkinMatchCsSecondaryIndexLocked(
	UINT64 reloadGen, UINT64 invalidationGen)
{
	auto built = std::make_shared<PreSkinMatchCsSecondaryIndex>();
	built->reloadGeneration = reloadGen;
	built->invalidationGeneration = invalidationGen;
	built->overridesSize = gPreSkinTextureOverrides.size();
	built->indexSize = gPreSkinMatchCsTextureOverrideIndex.size();
	built->overridesData = gPreSkinTextureOverrides.data();
	built->byCsHash.reserve(gPreSkinMatchCsTextureOverrideIndex.size());

	for (const auto &[csHash, indices] : gPreSkinMatchCsTextureOverrideIndex) {
		PreSkinMatchCsSecondaryBucket bucket;
		for (size_t order = 0; order < indices.size(); ++order) {
			const size_t index = indices[order];
			if (index >= gPreSkinTextureOverrides.size())
				continue;
			const Bunny::TextureOverrideConfig *config = gPreSkinTextureOverrides[index].config.get();
			if (!config || !IsComputePreSkinTextureOverride(*config) ||
				GetPreSkinCsHash(*config) != csHash)
				continue;
			if (!config->preSkinMatchCsSrvHashes.empty()) {
				const auto &primary = *config->preSkinMatchCsSrvHashes.begin();
				const UINT slot = primary.first;
				const uint32_t expectedHash = primary.second;
				if (std::find(bucket.primarySrvSlots.begin(), bucket.primarySrvSlots.end(), slot) ==
					bucket.primarySrvSlots.end())
					bucket.primarySrvSlots.push_back(slot);
				const uint64_t key = (static_cast<uint64_t>(slot) << 32) | expectedHash;
				bucket.bySlotAndHash[key].push_back({order, index});
			} else {
				bucket.fallbackIndices.push_back({order, index});
			}
		}
		built->byCsHash.emplace(csHash, std::move(bucket));
	}
	return built;
}

static const PreSkinMatchCsSecondaryIndex *GetPreSkinMatchCsSecondaryIndexLocked()
{
	const UINT64 reloadGen = gReloadGeneration;
	const UINT64 invalidationGen = gPreSkinSecondaryIndexGen.load(std::memory_order_acquire);
	const size_t overridesSize = gPreSkinTextureOverrides.size();
	const size_t indexSize = gPreSkinMatchCsTextureOverrideIndex.size();
	const void *overridesData = gPreSkinTextureOverrides.data();

	auto matchesCurrent = [&](const PreSkinMatchCsSecondaryIndex *idx) -> bool {
		return idx &&
			idx->reloadGeneration == reloadGen &&
			idx->invalidationGeneration == invalidationGen &&
			idx->overridesSize == overridesSize &&
			idx->indexSize == indexSize &&
			idx->overridesData == overridesData;
	};

	static thread_local std::shared_ptr<const PreSkinMatchCsSecondaryIndex> tlsIndex;
	if (matchesCurrent(tlsIndex.get()))
		return tlsIndex.get();

	AcquireSRWLockShared(&gPreSkinSecondaryIndexLock);
	if (matchesCurrent(gPreSkinSecondaryIndex.get())) {
		tlsIndex = gPreSkinSecondaryIndex;
		ReleaseSRWLockShared(&gPreSkinSecondaryIndexLock);
		return tlsIndex.get();
	}
	ReleaseSRWLockShared(&gPreSkinSecondaryIndexLock);

	AcquireSRWLockExclusive(&gPreSkinSecondaryIndexLock);
	if (!matchesCurrent(gPreSkinSecondaryIndex.get())) {
		gPreSkinSecondaryIndex = BuildPreSkinMatchCsSecondaryIndexLocked(reloadGen, invalidationGen);
	}
	tlsIndex = gPreSkinSecondaryIndex;
	ReleaseSRWLockExclusive(&gPreSkinSecondaryIndexLock);
	return tlsIndex.get();
}

static bool FindMatchCsTextureOverrideImplLocked(
	uint64_t csHash,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	DX12UavHashTextureOverrideMatch *match,
	size_t *outCandidateIndex)
{
	(void)cbvs;
	(void)rootConstants;
	if (outCandidateIndex)
		*outCandidateIndex = static_cast<size_t>(-1);
	if (!csHash)
		return false;
	const PreSkinMatchCsSecondaryIndex *secondary = GetPreSkinMatchCsSecondaryIndexLocked();
	if (!secondary)
		return false;
	const auto bucketIt = secondary->byCsHash.find(csHash);
	if (bucketIt == secondary->byCsHash.end())
		return false;
	const PreSkinMatchCsSecondaryBucket &bucket = bucketIt->second;

	std::array<CachedDispatchSrvSlotHash, 16> slotHashMemo{};
	size_t slotHashMemoCount = 0;
	auto lookupSlotHash = [&](UINT reg, bool *outFound) -> uint32_t {
		for (size_t m = 0; m < slotHashMemoCount; ++m) {
			if (slotHashMemo[m].reg == reg) {
				*outFound = slotHashMemo[m].found;
				return slotHashMemo[m].descriptorHash;
			}
		}
		const DX12CurrentComputeUavBinding *binding = nullptr;
		DX12PreSkinSrvHashResult actual = {};
		const bool slotFound = FindComputeSrvByRegister(srvs, reg, &binding, &actual);
		const uint32_t actualHash = slotFound ? actual.descriptorHash : 0u;
		if (slotHashMemoCount < slotHashMemo.size())
			slotHashMemo[slotHashMemoCount++] = {reg, slotFound, actualHash};
		*outFound = slotFound;
		return actualHash;
	};
	auto matchCachedSrvHashes = [&](const Bunny::TextureOverrideConfig &cfg) -> bool {
		if (cfg.preSkinMatchCsSrvHashes.empty())
			return false;
		for (const auto &expected : cfg.preSkinMatchCsSrvHashes) {
			bool slotFound = false;
			const uint32_t actualHash = lookupSlotHash(expected.first, &slotFound);
			if (!slotFound || actualHash != expected.second)
				return false;
		}
		return true;
	};
	auto candidateMatches = [&](size_t index) -> bool {
		if (index >= gPreSkinTextureOverrides.size())
			return false;
		const DX12PreSkinTextureOverrideCandidate &candidate =
			gPreSkinTextureOverrides[index];
		const Bunny::TextureOverrideConfig *config = candidate.config.get();
		if (!config || !IsComputePreSkinTextureOverride(*config) ||
			GetPreSkinCsHash(*config) != csHash)
			return false;
		if (config->hasMatchUavBytes) {
			bool anyMatchingUav = false;
			for (const auto &uav : uavs) {
				if (IsPreSkinMatchCsUavCandidate(uav) &&
					config->MatchesUavBytes(DescriptorViewSize(uav.descriptor))) {
					anyMatchingUav = true;
					break;
				}
			}
			if (!anyMatchingUav)
				return false;
		}
		if (config->hasPreSkinMatchCsBoneCount && config->preSkinMatchCsBoneCount > 0) {
			const auto *palette = FindNativePaletteSrv(srvs, *config);
			if (!palette)
				return false;
			const UINT64 paletteBytes = DescriptorViewSize(palette->descriptor);
			const UINT64 paletteStride = palette->descriptor.structureByteStride;
			const UINT64 actualBones = (paletteStride > 0) ? (paletteBytes / paletteStride) : 0;
			if (actualBones != config->preSkinMatchCsBoneCount)
				return false;
		}
		return matchCachedSrvHashes(*config);
	};
	auto emitMatch = [&](size_t index) -> bool {
		const DX12PreSkinTextureOverrideCandidate &candidate =
			gPreSkinTextureOverrides[index];
		if (outCandidateIndex)
			*outCandidateIndex = index;
		if (match) {
			match->config = candidate.config;
			match->hash = candidate.hash;
			if (candidate.config->nativePreSkinCommandList.empty()) {
				BuildPreSkinSrvReplacementsFromConfigLocked(
					*candidate.config, &match->srvReplacements);
			}
		}
		return true;
	};

	// Fast path: all configs for this csHash share one primary SRV slot and have
	// no unconstrained fallback configs (covers virtually all v3 PreSkin mods).
	if (bucket.primarySrvSlots.size() == 1 && bucket.fallbackIndices.empty()) {
		const UINT primarySlot = bucket.primarySrvSlots[0];
		bool slotFound = false;
		const uint32_t actualHash = lookupSlotHash(primarySlot, &slotFound);
		if (!slotFound)
			return false;
		const uint64_t key = (static_cast<uint64_t>(primarySlot) << 32) | actualHash;
		const auto it = bucket.bySlotAndHash.find(key);
		if (it == bucket.bySlotAndHash.end())
			return false;
		for (const auto &entry : it->second) {
			if (candidateMatches(entry.index))
				return emitMatch(entry.index);
		}
		return false;
	}

	// General path: multiple primary SRV slots and/or fallback configs.
	// Preserve exact priority order (lowest original ordinal in indexed->second).
	size_t bestOrder = static_cast<size_t>(-1);
	size_t bestIndex = static_cast<size_t>(-1);
	for (const UINT primarySlot : bucket.primarySrvSlots) {
		bool slotFound = false;
		const uint32_t actualHash = lookupSlotHash(primarySlot, &slotFound);
		if (!slotFound)
			continue;
		const uint64_t key = (static_cast<uint64_t>(primarySlot) << 32) | actualHash;
		const auto it = bucket.bySlotAndHash.find(key);
		if (it == bucket.bySlotAndHash.end())
			continue;
		for (const auto &entry : it->second) {
			if (entry.order >= bestOrder)
				break;
			if (candidateMatches(entry.index)) {
				bestOrder = entry.order;
				bestIndex = entry.index;
				break;
			}
		}
	}
	for (const auto &entry : bucket.fallbackIndices) {
		if (entry.order >= bestOrder)
			break;
		if (candidateMatches(entry.index)) {
			bestOrder = entry.order;
			bestIndex = entry.index;
			break;
		}
	}
	if (bestIndex != static_cast<size_t>(-1))
		return emitMatch(bestIndex);
	return false;
}

bool FindMatchCsTextureOverrideLocked(
	uint64_t csHash,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	DX12UavHashTextureOverrideMatch *match)
{
	return FindMatchCsTextureOverrideImplLocked(
		csHash, uavs, srvs, cbvs, rootConstants, match, nullptr);
}


bool HasMatchCsTextureOverrideLocked(uint64_t csHash)
{
	if (!csHash)
		return false;
	auto indexed = gPreSkinMatchCsTextureOverrideIndex.find(csHash);
	return indexed != gPreSkinMatchCsTextureOverrideIndex.end() &&
		   !indexed->second.empty();
}


bool IsPreSkinMatchCsUavCandidate(const DX12CurrentComputeUavBinding &binding)
{
	if (!binding.hasDescriptor || binding.rootDescriptor || !binding.descriptorIncrement ||
		!binding.tableCpuStart || !binding.tableGpuStart.ptr)
		return false;
	if (!binding.descriptor.resource || binding.descriptor.viewSize == 0)
		return false;
	if (binding.descriptor.kind != "UAV" ||
		binding.descriptor.viewDimension != D3D12_UAV_DIMENSION_BUFFER)
		return false;
	return true;
}

struct DX12PaletteOnlyProbePlan
{
	UINT64 generation = 0;
	uint64_t shaderHash = 0;
	UINT64 srvMask = 0;
};

static std::atomic<UINT64> gPreSkinStickyInsertGeneration{1};

static inline LONG LoadStickyOccupiedAcquire(const DX12PreSkinStickyMatchEntry &entry)
{
	return std::atomic_ref<LONG>(*const_cast<LONG *>(&entry.occupied))
		.load(std::memory_order_acquire);
}

static inline void StoreStickyOccupiedRelease(DX12PreSkinStickyMatchEntry &entry, LONG value)
{
	std::atomic_ref<LONG>(*const_cast<LONG *>(&entry.occupied))
		.store(value, std::memory_order_release);
}

static bool FindPreSkinProducerByMatchCsImplLocked(
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants, uint64_t csHash,
	DX12ComputeUavProducer *producer,
	DX12CurrentComputeUavBinding *binding,
	DX12UavHashTextureOverrideMatch *match,
	bool allowStickyFallback);

static UINT64 NativePaletteOnlySrvMaskLocked(uint64_t shaderHash)
{
	if (gHasVertexLimitRaiseConfigs)
		return 0;
	const auto indexed = gPreSkinMatchCsTextureOverrideIndex.find(shaderHash);
	if (indexed == gPreSkinMatchCsTextureOverrideIndex.end())
		return 0;
	UINT64 mask = 0;
	for (const size_t index : indexed->second) {
		if (index >= gPreSkinTextureOverrides.size())
			return 0;
		const auto *config = gPreSkinTextureOverrides[index].config.get();
		const bool isTagOnly = config && config->nativePreSkinCommandList.empty() &&
			config->preSkinCsSrvResources.empty() && !config->nativePreSkinOutputResource.empty();
		if (!config || (!config->nativePaletteDrawCapture && config->nativePreSkinCommandList.empty() &&
						!isTagOnly) ||
			config->nativePaletteSrvSlot >= 64 || config->preSkinMatchCsSrvHashes.empty())
			return 0;
		mask |= UINT64{1} << config->nativePaletteSrvSlot;
		for (const auto &requirement : config->preSkinMatchCsSrvHashes) {
			if (requirement.first >= 64)
				return 0;
			mask |= UINT64{1} << requirement.first;
		}
	}
	return mask;
}

static void CaptureNativePaletteForProducer(ID3D12GraphicsCommandList *commandList,
	const Bunny::TextureOverrideConfig &config, const DX12DescriptorSummary &output,
	const std::vector<DX12CurrentComputeUavBinding> &srvs, UINT64 reloadGeneration)
{
	const auto *palette = FindNativePaletteSrv(srvs, config);
	const bool publishRecording = !config.nativePaletteRecording.empty() || !config.nativePreviousPaletteRecording.empty();
	if (publishRecording && config.nativePaletteGpuHistory)
		return;
	UINT64 sourceGeneration = 0;
	std::vector<unsigned char> bytes;
	DX12NativeDrawPaletteUpload gpu;
	const bool ready = palette && MatchComputeInputSrvsTextureOverrideLocked(srvs, config) &&
		DX12ObserveNativePalette(commandList, config, *palette, bytes, publishRecording ? &sourceGeneration : nullptr,
			config.nativePaletteGpuHistory ? &gpu : nullptr);
	const UINT stride = ready ? palette->descriptor.structureByteStride : 0;
	if (publishRecording)
		DX12PublishNativePaletteRecording(commandList, config, sourceGeneration, reloadGeneration, stride, bytes);
	else
		DX12PublishNativeDrawPalette(output, reloadGeneration, stride, std::move(bytes), std::move(gpu),
			config.hash, config.nativePaletteGpuPeerRole);
}

struct DX12NativePreSkinDispatchRequest
{
	std::shared_ptr<const Bunny::TextureOverrideConfig> config;
	DX12DescriptorSummary outputDescriptor;
	DX12DescriptorSummary paletteDescriptor;
	bool hasPalette = false;
	bool handlingSkip = false;
	uint64_t producerTag = 0;
	int32_t preSkinNamespaceIndex = -1;
};

static void SuppressPreSkinOutputResizeForOriginalResource(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource,
	UINT64 cachedOriginalGpuVa);

static void RunPreSkinMatchVmActions(const Bunny::TextureOverrideConfig &config, MigotoCommandVmUtils::State &vm,
	DX12PreSkinDispatchOverride *dispatch, UINT64 reloadGeneration);

static void RegisterTagOnlyPreSkinOutput(
	ID3D12GraphicsCommandList *commandList,
	const Bunny::TextureOverrideConfig &config,
	const DX12DescriptorSummary &outputDescriptor)
{
	if (!commandList || config.nativePreSkinOutputResource.empty())
		return;
	const uint64_t producerTag = config.preSkinOutputProducerTag
		? config.preSkinOutputProducerTag
		: DX12HashPreSkinResourceTag(Bunny::IniDocumentText::ToLower(
			DX12ComputeResourceRef::Capture(config.nativePreSkinOutputResource).name));
	if (!producerTag)
		return;
	ID3D12Resource *nativeU0 = (outputDescriptor.resource && outputDescriptor.hasResourceDesc)
		? outputDescriptor.resource
		: ResolvePreSkinBindingResource(outputDescriptor);
	const UINT64 originalByteWidth = DescriptorViewSize(outputDescriptor);
	if (!nativeU0 || !originalByteWidth || outputDescriptor.resourceOffset)
		return;
	const UINT64 cachedOriginalGpuVa = (outputDescriptor.resource == nativeU0)
		? outputDescriptor.gpuVirtualAddress
		: 0;
	if (config.preSkinNamespaceIndex >= 0) {
		DX12ModMarkNamespacePreSkinActive(
			config.preSkinNamespaceIndex, DX12RuntimeState::GetPresentCount());
	}
	// Stride = 0 + resizedResource == nativeU0 marks a tag-only identity record:
	// IA binding extracts vb0PreSkinProducerTag without redirecting VB0 or issuing barriers.
	RegisterPreSkinOutputResizeInternal(
		commandList, nativeU0, nativeU0, cachedOriginalGpuVa, cachedOriginalGpuVa,
		originalByteWidth, originalByteWidth, 0, producerTag);
}

static bool ExecuteNativePreSkinCommandList(
	ID3D12GraphicsCommandList *commandList,
	const DX12NativePreSkinDispatchRequest &request,
	UINT64 generation, const std::array<UINT, 3> &groups,
	DX12SimulateContext *runtimeState)
{
	const Bunny::TextureOverrideConfig *config = request.config.get();
	if (!commandList || !config ||
		config->nativePreSkinCommandList.empty() ||
		config->nativePreSkinOutputResource.empty())
		return false;
	ID3D12Resource *nativeU0 = (request.outputDescriptor.resource && request.outputDescriptor.hasResourceDesc)
		? request.outputDescriptor.resource
		: ResolvePreSkinBindingResource(request.outputDescriptor);
	const UINT64 originalByteWidth = DescriptorViewSize(request.outputDescriptor);
	if (!nativeU0 || !originalByteWidth || request.outputDescriptor.resourceOffset)
		return false;
	const UINT64 cachedOriginalGpuVa = (request.outputDescriptor.resource == nativeU0)
		? request.outputDescriptor.gpuVirtualAddress
		: 0;

	static constexpr size_t kBindingKeyMemoSlots = 128;
	static thread_local std::array<CachedPreSkinBindingKeys, kBindingKeyMemoSlots> bindingKeyMemo{};
	const auto cfgPtr = reinterpret_cast<uintptr_t>(config);
	auto &memo = bindingKeyMemo[((cfgPtr >> 4) ^ (cfgPtr >> 13)) & (kBindingKeyMemoSlots - 1)];
	if (memo.generation != generation || memo.config != config) {
		memo.generation = generation;
		memo.config = config;
		memo.outputBindingKey = Bunny::IniDocumentText::ToLower(
			DX12ComputeResourceRef::Capture(config->nativePreSkinOutputResource).name);
		memo.paletteBindingKey = config->nativePreSkinPaletteResource.empty()
			? std::wstring{}
			: Bunny::IniDocumentText::ToLower(
				DX12ComputeResourceRef::Capture(config->nativePreSkinPaletteResource).name);
	}

	Microsoft::WRL::ComPtr<ID3D12Device> device;
	ID3D12Device *rawDevice = (runtimeState && runtimeState->device) ? runtimeState->device : nullptr;
	if (!rawDevice) {
		if (FAILED(commandList->GetDevice(IID_PPV_ARGS(&device))) || !device)
			return false;
		rawDevice = device.Get();
	}
	auto *unwrappedDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(rawDevice));

	const auto suppressAndFail = [&]() {
		SuppressPreSkinOutputResizeForOriginalResource(
			commandList, nativeU0, cachedOriginalGpuVa);
		return false;
	};
	DX12PreSkinComputeInvocation invocation;
	invocation.outputName = memo.outputBindingKey;
	invocation.directOutputDevice = unwrappedDevice;
	invocation.directOutputOriginal = nativeU0;
	invocation.directOutputOriginalByteWidth = originalByteWidth;
	if (!config->nativePreSkinPaletteResource.empty()) {
		if (!request.hasPalette)
			return suppressAndFail();
		auto &palette = invocation.palette;
		palette.resource = (request.paletteDescriptor.resource && request.paletteDescriptor.hasResourceDesc)
			? request.paletteDescriptor.resource
			: ResolvePreSkinBindingResource(request.paletteDescriptor);
		palette.byteWidth = DescriptorViewSize(request.paletteDescriptor);
		palette.stride = request.paletteDescriptor.structureByteStride;
		// FillSrvBufferView already converted FirstElement to a byte offset.
		palette.resourceOffset = request.paletteDescriptor.resourceOffset;
		if (!palette.resource || !palette.byteWidth || !palette.stride)
			return suppressAndFail();
		const UINT64 capacity = (request.paletteDescriptor.hasResourceDesc &&
				request.paletteDescriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
				palette.resource.Get() == request.paletteDescriptor.resource)
			? request.paletteDescriptor.resourceDesc.Width
			: palette.resource->GetDesc().Width;
		if (palette.resourceOffset > capacity || palette.byteWidth > capacity - palette.resourceOffset)
			return suppressAndFail();
		invocation.paletteName = memo.paletteBindingKey;
	}
	if (!DX12RunNamedDispatchCommandList(commandList, config->nativePreSkinCommandList, generation, groups, invocation))
		return suppressAndFail();

	auto *sourceOutResource = invocation.output.resource.Get();
	const UINT64 modByteWidth = invocation.output.byteWidth;
	const UINT modStride = invocation.output.stride;
	if (!modStride || !modByteWidth || modByteWidth % modStride || modByteWidth / modStride > UINT_MAX)
		return suppressAndFail();
	const UINT modVertexCount = static_cast<UINT>(modByteWidth / modStride);

	auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	auto *listState = (rawList == commandList && runtimeState) ? runtimeState : DX12CommandListRuntime::GetStatePtrFast(rawList);

	const bool wroteDirectlyToResized =
		invocation.directOutputResource &&
		sourceOutResource == invocation.directOutputResource.Get() &&
		invocation.output.resourceOffset == 0 &&
		modByteWidth == invocation.directOutputByteWidth &&
		modStride == invocation.directOutputStride;

	const uint64_t producerTag = config->preSkinOutputProducerTag
		? config->preSkinOutputProducerTag
		: DX12HashPreSkinResourceTag(memo.outputBindingKey);
	if (config->preSkinNamespaceIndex >= 0) {
		const int32_t nsIdx = config->preSkinNamespaceIndex;
		DX12ModMarkNamespacePreSkinActive(
			nsIdx, DX12RuntimeState::GetPresentCount());
		if (static_cast<size_t>(nsIdx) < kMaxPreSkinNamespaces &&
			gPreSkinNamespacePreloadQueued[static_cast<size_t>(nsIdx)].load(std::memory_order_relaxed) == 0 &&
			DX12StageGates::Enabled(DX12StageGates::Gate::ModActiveNamespacePreload)) {
			DX12ModScheduleActiveNamespacePreload(
				unwrappedDevice, nsIdx, config->iniNamespace, generation);
		}
	}

	if (wroteDirectlyToResized) {
		DX12RetainRecordedPipelineObject(rawList, listState, sourceOutResource);
		RegisterPreSkinOutputResizeInternal(
			commandList, nativeU0, sourceOutResource, cachedOriginalGpuVa, 0,
			originalByteWidth, modByteWidth, modStride, producerTag);
		return true;
	}

	ID3D12Resource *resizedUav = nullptr;
	ID3D12Resource *resizedVertex = nullptr;
	ID3D12DescriptorHeap *resizedHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE resizedCpu = {};
	if (!AcquirePreSkinOutputResizeCacheEntry(
			unwrappedDevice, commandList, nativeU0,
			modByteWidth, modStride, modVertexCount, originalByteWidth,
			&resizedUav, &resizedVertex, &resizedHeap, &resizedCpu,
			nullptr, nullptr))
		return suppressAndFail();

	D3D12_RESOURCE_BARRIER barriers[2]{};
	barriers[0].Transition = {sourceOutResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	barriers[1].Transition = {resizedVertex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
	commandList->ResourceBarrier(2, barriers);
	commandList->CopyBufferRegion(resizedVertex, 0, sourceOutResource, invocation.output.resourceOffset, modByteWidth);
	for (auto &barrier : barriers)
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	commandList->ResourceBarrier(2, barriers);

	DX12RetainRecordedPipelineObject(rawList, listState, sourceOutResource);
	DX12RetainRecordedPipelineObject(rawList, listState, resizedVertex);

	RegisterPreSkinOutputResizeInternal(
		commandList, nativeU0, resizedVertex, cachedOriginalGpuVa, 0,
		originalByteWidth, modByteWidth, modStride, producerTag);

	if (resizedUav)
		resizedUav->Release();
	if (resizedVertex)
		resizedVertex->Release();
	if (resizedHeap)
		resizedHeap->Release();
	return true;
}

bool DX12ComputeNativePaletteBindingKeyFast(
	const DX12SimulateContext &runtime, uint64_t computeShaderHash, UINT64 srvMask,
	UINT64 *bindingKeyOut, UINT64 *stickyUavKeyOut);
static bool MayMatchPreSkinStickyMatchByKey(uint64_t csHash, UINT64 uavKey);

bool DX12ModTryCapturePaletteOnlyForRuntime(
	ID3D12GraphicsCommandList *commandList, uint64_t computeShaderHash,
	const std::array<UINT, 3> &groups, bool *skipOriginalDispatch,
	DX12SimulateContext *runtimeState)
{
	if (skipOriginalDispatch)
		*skipOriginalDispatch = false;
	// Pure capture leaves the native table alone, so it can run without a
	// mirror. The explicit application switch still controls publication.
	if (!gNativePaletteEnabled.load(std::memory_order_acquire) ||
		!DX12StageGates::Requested(DX12StageGates::Gate::ModPreskinApply))
		return false;
	const auto generation = DX12ModGetReloadGenerationFast();
	static thread_local std::array<DX12PaletteOnlyProbePlan, 8> plans;
	auto &plan = plans[(computeShaderHash ^ (computeShaderHash >> 32)) % plans.size()];
	if (plan.shaderHash != computeShaderHash || plan.generation != generation) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		plan = {generation, computeShaderHash, NativePaletteOnlySrvMaskLocked(computeShaderHash)};
		ReleaseSRWLockShared(&gModLock);
	}
	if (!plan.srvMask)
		return false;

	DX12SimulateContext *effectiveRuntime = runtimeState ? runtimeState : DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!effectiveRuntime || !effectiveRuntime->computeRootSignature)
		return false;

	// Decoupled from global contentEpoch (gBufferContentGeneration):
	// DX12FindNativePaletteView, DX12HashDescriptorBufferView, and
	// FindPreSkinProducerByMatchCsLocked never read buffer contents — only
	// descriptor metadata (guarded by heapVersion), root bindings (probeKey),
	// reload generation, and buffer create/destroy/range epoch (resolveEpoch).
	static constexpr size_t kPaletteOnlyFastNegMemoSlots = 1024;
	static thread_local std::array<DX12PaletteOnlyFastNegMemoEntry, kPaletteOnlyFastNegMemoSlots> fastNegMemo{};

	const UINT64 resolveEpoch = DX12GetIaHashResolveGeneration();
	const UINT64 stickyInsertGen = gPreSkinStickyInsertGeneration.load(std::memory_order_acquire);
	UINT64 probeKey = 0;
	UINT64 heapVersion = 0;
	size_t fastNegSlot = 0;
	const bool fastProbeOk =
		DX12BindingTracker::BuildNativePaletteFastProbeKey(
			*effectiveRuntime, plan.srvMask, &probeKey, &heapVersion);
	if (fastProbeOk) {
		fastNegSlot = static_cast<size_t>(
			(HashCombine64(computeShaderHash, probeKey) ^ (probeKey >> 33)) &
			(kPaletteOnlyFastNegMemoSlots - 1));
		const auto &fastNeg = fastNegMemo[fastNegSlot];
		if (fastNeg.generation == generation &&
			fastNeg.resolveEpoch == resolveEpoch &&
			fastNeg.stickyInsertGen == stickyInsertGen &&
			fastNeg.shaderHash == computeShaderHash &&
			fastNeg.probeKey == probeKey &&
			fastNeg.heapVersion == heapVersion) {
			return false;
		}
	}

	static constexpr size_t kPaletteOnlyNegativeMemoSlots = 1024;
	static thread_local std::array<DX12PaletteOnlyNegativeMemoEntry, kPaletteOnlyNegativeMemoSlots> negMemo{};

	// Zero-allocation POD key probe: bypasses CollectNativePaletteBindings (no DX12DescriptorSummary,
	// no std::string, no vector churn) when the 1M ring heapVersion moves on non-matching dispatches.
	UINT64 fastBindingKey = 0;
	UINT64 fastStickyUavKey = 0;
	if (DX12ComputeNativePaletteBindingKeyFast(
			*effectiveRuntime, computeShaderHash, plan.srvMask,
			&fastBindingKey, &fastStickyUavKey)) {
		if (!MayMatchPreSkinStickyMatchByKey(computeShaderHash, fastStickyUavKey)) {
			const size_t fastKeySlot = static_cast<size_t>(
				(fastBindingKey ^ (fastBindingKey >> 33)) & (kPaletteOnlyNegativeMemoSlots - 1));
			const auto &neg = negMemo[fastKeySlot];
			if (neg.generation == generation &&
				neg.resolveEpoch == resolveEpoch &&
				neg.stickyInsertGen == stickyInsertGen &&
				neg.shaderHash == computeShaderHash &&
				neg.bindingKey == fastBindingKey) {
				if (fastProbeOk) {
					fastNegMemo[fastNegSlot] = {generation, resolveEpoch, stickyInsertGen, computeShaderHash, probeKey, heapVersion};
				}
				return false;
			}
		}
	}

	static thread_local std::vector<DX12CurrentComputeUavBinding> uavs;
	static thread_local std::vector<DX12CurrentComputeUavBinding> srvs;
	if (!DX12BindingTracker::CollectNativePaletteBindings(
			commandList, plan.srvMask, uavs, srvs, effectiveRuntime))
		return false;

	UINT64 bindingKey = HashCombine64(computeShaderHash, plan.srvMask);
	for (const auto &uav : uavs) {
		if (!IsPreSkinMatchCsUavCandidate(uav))
			continue;
		bindingKey = HashCombine64(bindingKey, reinterpret_cast<uintptr_t>(uav.descriptor.resource));
		bindingKey = HashCombine64(bindingKey, uav.descriptor.resourceOffset ? uav.descriptor.resourceOffset : uav.descriptor.bufferViewOffset);
		bindingKey = HashCombine64(bindingKey, DescriptorViewSize(uav.descriptor));
		bindingKey = HashCombine64(bindingKey, uav.descriptor.structureByteStride);
	}
	for (const auto &srv : srvs) {
		bindingKey = HashCombine64(bindingKey, (static_cast<UINT64>(srv.registerSpace) << 32) | srv.shaderRegister);
		bindingKey = HashCombine64(bindingKey, reinterpret_cast<uintptr_t>(srv.descriptor.resource));
		bindingKey = HashCombine64(bindingKey, srv.descriptor.resourceOffset ? srv.descriptor.resourceOffset : srv.descriptor.bufferViewOffset);
		const UINT64 viewBytes = DescriptorViewSize(srv.descriptor);
		bindingKey = HashCombine64(bindingKey, viewBytes ? viewBytes : srv.descriptor.bufferViewBytes);
		bindingKey = HashCombine64(bindingKey, srv.descriptor.structureByteStride);
	}
	const size_t negSlot = static_cast<size_t>((bindingKey ^ (bindingKey >> 33)) & (kPaletteOnlyNegativeMemoSlots - 1));
	const bool mayMatchSticky = MayMatchPreSkinStickyMatch(computeShaderHash, uavs);
	if (!mayMatchSticky) {
		const auto &neg = negMemo[negSlot];
		if (neg.generation == generation &&
			neg.resolveEpoch == resolveEpoch &&
			neg.stickyInsertGen == stickyInsertGen &&
			neg.shaderHash == computeShaderHash &&
			neg.bindingKey == bindingKey) {
			if (fastProbeOk) {
				fastNegMemo[fastNegSlot] = {generation, resolveEpoch, stickyInsertGen, computeShaderHash, probeKey, heapVersion};
			}
			return false;
		}
	}

	DX12NativePreSkinDispatchRequest customRequest{};
	bool runCustomPreSkin = false;
	bool runTagOnlyPreSkin = false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (generation != DX12ModGetReloadGenerationFast()) {
		ReleaseSRWLockShared(&gModLock);
		return false;
	}
	DX12CurrentComputeUavBinding output{};
	DX12UavHashTextureOverrideMatch match{};
	const bool allowSticky = mayMatchSticky ||
		(gPreSkinStickyInsertGeneration.load(std::memory_order_acquire) != stickyInsertGen);
	const bool matchedProducer = FindPreSkinProducerByMatchCsImplLocked(
		uavs, srvs, {}, {}, computeShaderHash, nullptr, &output, &match, allowSticky);
	if (matchedProducer) {
		if (!match.config->nativePreSkinCommandList.empty()) {
			customRequest.config = std::move(match.config);
			customRequest.outputDescriptor = output.descriptor;
			customRequest.handlingSkip = customRequest.config->handlingSkip;
			if (const auto *palette = FindNativePaletteSrv(srvs, *customRequest.config)) {
				customRequest.paletteDescriptor = palette->descriptor;
				customRequest.hasPalette = true;
			}
			runCustomPreSkin = true;
		} else if (match.config->preSkinCsSrvResources.empty() &&
			!match.config->nativePreSkinOutputResource.empty()) {
			customRequest.config = std::move(match.config);
			customRequest.outputDescriptor = output.descriptor;
			runTagOnlyPreSkin = true;
		} else {
			CaptureNativePaletteForProducer(commandList, *match.config, output.descriptor, srvs, generation);
		}
	}
	ReleaseSRWLockShared(&gModLock);
	if (!matchedProducer && !mayMatchSticky) {
		negMemo[negSlot] = {generation, resolveEpoch, stickyInsertGen, computeShaderHash, bindingKey};
		if (fastProbeOk) {
			fastNegMemo[fastNegSlot] = {generation, resolveEpoch, stickyInsertGen, computeShaderHash, probeKey, heapVersion};
		}
	}
	if (runCustomPreSkin) {
		if (ExecuteNativePreSkinCommandList(commandList, customRequest, generation, groups, effectiveRuntime) &&
			customRequest.handlingSkip && skipOriginalDispatch)
			*skipOriginalDispatch = true;
	} else if (runTagOnlyPreSkin && customRequest.config) {
		RegisterTagOnlyPreSkinOutput(commandList, *customRequest.config, customRequest.outputDescriptor);
		if (!customRequest.config->actions.empty()) {
			MigotoCommandVmUtils::State tagVm;
			tagVm.call.ThreadGroupCountX = groups[0];
			tagVm.call.ThreadGroupCountY = groups[1];
			tagVm.call.ThreadGroupCountZ = groups[2];
			RunPreSkinMatchVmActions(*customRequest.config, tagVm, nullptr, generation);
		}
	}
	DX12_PROF_COUNT("NativePaletteSparseProbe");
	return true;
}

bool DX12ModTryCapturePaletteOnly(
	ID3D12GraphicsCommandList *commandList, uint64_t computeShaderHash, const std::array<UINT, 3> &groups, bool *skipOriginalDispatch)
{
	return DX12ModTryCapturePaletteOnlyForRuntime(
		commandList, computeShaderHash, groups, skipOriginalDispatch, nullptr);
}


size_t FindPreSkinTextureOverrideCandidateIndex(
	const Bunny::TextureOverrideConfig *config)
{
	if (!config)
		return static_cast<size_t>(-1);
	for (size_t i = 0; i < gPreSkinTextureOverrides.size(); ++i)
	{
		if (gPreSkinTextureOverrides[i].config.get() == config)
			return i;
	}
	return static_cast<size_t>(-1);
}


void ClearPreSkinStickyMatchCache()
{
	for (size_t i = 0; i < kPreSkinStickyMatchSlots; ++i)
		StoreStickyOccupiedRelease(gPreSkinStickyMatch[i], 0);
	gPreSkinStickyInsertGeneration.fetch_add(1, std::memory_order_release);
	gPreSkinSecondaryIndexGen.fetch_add(1, std::memory_order_release);
}


size_t PreSkinStickyMatchSlot(uint64_t csHash, UINT64 uavKey)
{
	uint64_t hash = HashCombine64(csHash, uavKey);
	hash ^= hash >> 33;
	hash *= 0xff51afd7ed558ccdull;
	hash ^= hash >> 33;
	return static_cast<size_t>(hash) & (kPreSkinStickyMatchSlots - 1);
}


UINT64 MakePreSkinStickyMatchUavKey(
	const std::vector<DX12CurrentComputeUavBinding> &uavs)
{
	for (auto it = uavs.rbegin(); it != uavs.rend(); ++it)
	{
		if (!IsPreSkinMatchCsUavCandidate(*it))
			continue;
		const DX12CurrentComputeUavBinding &uav = *it;
		UINT64 key = uav.rootParameterIndex;
		key = HashCombine64(key, uav.rangeIndex);
		key = HashCombine64(key, uav.shaderRegister);
		key = HashCombine64(key, uav.registerSpace);
		key = HashCombine64(key, uav.descriptorOffset);
		key = HashCombine64(key, reinterpret_cast<uintptr_t>(uav.descriptor.resource));
		key = HashCombine64(key, DescriptorViewSize(uav.descriptor));
		key = HashCombine64(key, uav.descriptor.structureByteStride);
		return key;
	}
	return 0;
}


void StorePreSkinStickyMatch(
	uint64_t csHash, UINT64 uavKey, size_t candidateIndex, uint32_t hash)
{
	if (!csHash || !uavKey || candidateIndex >= gPreSkinTextureOverrides.size())
		return;
	const LONG nowPresent = DX12RuntimeState::GetPresentCount();
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	DX12PreSkinStickyMatchEntry &entry =
		gPreSkinStickyMatch[PreSkinStickyMatchSlot(csHash, uavKey)];
	if (LoadStickyOccupiedAcquire(entry) != 0 &&
		entry.reloadGeneration == reloadGeneration &&
		entry.csHash == csHash &&
		entry.uavKey == uavKey &&
		entry.candidateIndex == candidateIndex &&
		entry.hash == hash) {
		const LONG prevPresent = entry.present;
		if (prevPresent == nowPresent)
			return;
		entry.present = nowPresent;
		if (nowPresent - prevPresent > kPreSkinStickyMatchFrames)
			gPreSkinStickyInsertGeneration.fetch_add(1, std::memory_order_release);
		return;
	}
	entry.reloadGeneration = reloadGeneration;
	entry.uavKey = uavKey;
	entry.csHash = csHash;
	entry.candidateIndex = candidateIndex;
	entry.hash = hash;
	entry.present = nowPresent;
	StoreStickyOccupiedRelease(entry, 1);
	gPreSkinStickyInsertGeneration.fetch_add(1, std::memory_order_release);
}


bool TryLoadPreSkinStickyMatch(
	uint64_t csHash, const std::vector<DX12CurrentComputeUavBinding> &uavs,
	DX12UavHashTextureOverrideMatch *match)
{
	const UINT64 uavKey = MakePreSkinStickyMatchUavKey(uavs);
	if (!uavKey)
		return false;
	DX12PreSkinStickyMatchEntry &entry =
		gPreSkinStickyMatch[PreSkinStickyMatchSlot(csHash, uavKey)];
	if (LoadStickyOccupiedAcquire(entry) == 0)
		return false;
	if (entry.reloadGeneration != DX12ModGetReloadGenerationFast() ||
		entry.csHash != csHash || entry.uavKey != uavKey)
		return false;
	if (DX12RuntimeState::GetPresentCount() - entry.present >
		kPreSkinStickyMatchFrames)
		return false;
	if (entry.candidateIndex >= gPreSkinTextureOverrides.size())
		return false;
	const DX12PreSkinTextureOverrideCandidate &candidate =
		gPreSkinTextureOverrides[entry.candidateIndex];
	const Bunny::TextureOverrideConfig *config = candidate.config.get();
	if (!config || !IsComputePreSkinTextureOverride(*config) ||
		GetPreSkinCsHash(*config) != csHash)
		return false;
	if (match)
	{
		match->config = candidate.config;
		match->hash = entry.hash;
		match->resourceName = candidate.resourceName;
		// A sticky hit must carry the replacement set like a fresh hit does:
		// without it the apply below silently runs the original dispatch with
		// the mod output buffer untouched, and the draw side reads the stale
		// pose from the previous frames (new/old pose ping-pong = twitching).
		// Build from the config directly instead of re-running the SRV hash
		// probe - that probe is exactly the flicker source this entry rides
		// over.
		if (config->nativePreSkinCommandList.empty()) {
			BuildPreSkinSrvReplacementsFromConfigLocked(
				*config, &match->srvReplacements);
		}
	}
	return true;
}


// Lock-free prefix of TryLoadPreSkinStickyMatch: true only when a sticky
// entry could pass the cheap checks (occupied, reload generation, CS hash,
// UAV key, freshness). The geometry-keyed negative cache is honored only
// when this returns false, so a cached negative can never suppress a
// sticky-driven positive; the candidate validation itself stays under the
// mod lock in TryLoadPreSkinStickyMatch. A false positive here only costs
// one conservative full probe.
static bool MayMatchPreSkinStickyMatchByKey(uint64_t csHash, UINT64 uavKey)
{
	if (!uavKey)
		return false;
	DX12PreSkinStickyMatchEntry &entry =
		gPreSkinStickyMatch[PreSkinStickyMatchSlot(csHash, uavKey)];
	if (LoadStickyOccupiedAcquire(entry) == 0)
		return false;
	if (entry.reloadGeneration != DX12ModGetReloadGenerationFast() ||
		entry.csHash != csHash || entry.uavKey != uavKey)
		return false;
	if (DX12RuntimeState::GetPresentCount() - entry.present >
		kPreSkinStickyMatchFrames)
		return false;
	return true;
}


bool MayMatchPreSkinStickyMatch(
	uint64_t csHash,
	const std::vector<DX12CurrentComputeUavBinding> &uavs)
{
	return MayMatchPreSkinStickyMatchByKey(csHash, MakePreSkinStickyMatchUavKey(uavs));
}


static bool FindPreSkinProducerByMatchCsImplLocked(
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants, uint64_t csHash,
	DX12ComputeUavProducer *producer,
	DX12CurrentComputeUavBinding *binding,
	DX12UavHashTextureOverrideMatch *match,
	bool allowStickyFallback)
{
	DX12UavHashTextureOverrideMatch candidateMatch = {};
	size_t candidateIndex = static_cast<size_t>(-1);
	const bool freshMatch = FindMatchCsTextureOverrideImplLocked(
			csHash, uavs, srvs, cbvs, rootConstants, &candidateMatch, &candidateIndex);
	if (!freshMatch && (!allowStickyFallback || !TryLoadPreSkinStickyMatch(csHash, uavs, &candidateMatch)))
		return false;
	if (!candidateMatch.config)
		return false;

	const DX12CurrentComputeUavBinding *chosenBinding = nullptr;
	for (auto it = uavs.rbegin(); it != uavs.rend(); ++it)
	{
		if (!IsPreSkinMatchCsUavCandidate(*it))
			continue;
		if (candidateMatch.config->hasMatchUavBytes &&
			!candidateMatch.config->MatchesUavBytes(DescriptorViewSize(it->descriptor)))
			continue;
		chosenBinding = &(*it);
		break;
	}
	if (!chosenBinding)
	{
				return false;
	}

	DX12ComputeUavProducer candidate = {};
	candidate.rootParameterIndex = chosenBinding->rootParameterIndex;
	candidate.rangeIndex = chosenBinding->rangeIndex;
	candidate.shaderRegister = chosenBinding->shaderRegister;
	candidate.registerSpace = chosenBinding->registerSpace;
	candidate.descriptorOffset = chosenBinding->descriptorOffset;
	candidate.rootDescriptor = chosenBinding->rootDescriptor;
	candidate.gpuVirtualAddress = chosenBinding->gpuVirtualAddress;
	candidate.hasDescriptor = chosenBinding->hasDescriptor;
	candidate.descriptor = chosenBinding->descriptor;
	if (producer)
		*producer = candidate;
	if (binding)
		*binding = *chosenBinding;
	if (match)
		*match = candidateMatch;
	// Remember the positive match for sticky hysteresis so the replacement
	// stays applied when the SRV hash probe flickers across frames.
	if (candidateIndex == static_cast<size_t>(-1))
		candidateIndex = FindPreSkinTextureOverrideCandidateIndex(candidateMatch.config.get());
	StorePreSkinStickyMatch(
		csHash,
		MakePreSkinStickyMatchUavKey(uavs),
		candidateIndex,
		candidateMatch.hash);
	return true;
}

bool FindPreSkinProducerByMatchCsLocked(
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants, uint64_t csHash,
	DX12ComputeUavProducer *producer,
	DX12CurrentComputeUavBinding *binding,
	DX12UavHashTextureOverrideMatch *match)
{
	return FindPreSkinProducerByMatchCsImplLocked(
		uavs, srvs, cbvs, rootConstants, csHash, producer, binding, match, true);
}


bool FindPreSkinProducerLocked(
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	uint64_t computeShaderHash,
	DX12ComputeUavProducer *producer,
	DX12VertexLimitRaiseConfig *vlr)
{
	for (auto it = uavs.rbegin(); it != uavs.rend(); ++it)
	{
		if (!it->hasDescriptor || it->rootDescriptor || !it->descriptorIncrement ||
			!it->tableCpuStart || !it->tableGpuStart.ptr)
			continue;
		if (!it->descriptor.resource || it->descriptor.viewSize == 0)
			continue;
		DX12ComputeUavProducer candidate = {};
		candidate.rootParameterIndex = it->rootParameterIndex;
		candidate.rangeIndex = it->rangeIndex;
		candidate.shaderRegister = it->shaderRegister;
		candidate.registerSpace = it->registerSpace;
		candidate.descriptorOffset = it->descriptorOffset;
		candidate.rootDescriptor = it->rootDescriptor;
		candidate.gpuVirtualAddress = it->gpuVirtualAddress;
		candidate.hasDescriptor = it->hasDescriptor;
		candidate.descriptor = it->descriptor;
		DX12VertexLimitRaiseConfig candidateVlr;
		if (!ProducerMatchesAnyVlr(candidate, computeShaderHash, &candidateVlr))
			continue;
		if (producer)
			*producer = candidate;
		if (vlr)
			*vlr = candidateVlr;
		return true;
	}
	return false;
}


void ClearPreSkinPersistentDescriptorPatchCacheLocked()
{
	for (auto &item : gPreSkinPersistentDescriptorPatchCache)
		item.second.Clear();
	gPreSkinPersistentDescriptorPatchCache.clear();
}


bool TryGetPersistentPreSkinDescriptorPatchLocked(
	UINT64 reloadGeneration,
	UINT64 bindingFingerprint,
	uint32_t triggerHash,
	size_t tableCount,
	ID3D12DescriptorHeap **heapOut,
	std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> *patchedTablesOut)
{
	if (heapOut)
		*heapOut = nullptr;
	if (patchedTablesOut)
		patchedTablesOut->clear();
	if (!bindingFingerprint || !heapOut || !patchedTablesOut)
		return false;

	AcquireSRWLockShared(&gPreSkinPersistentDescriptorPatchLock);
	const bool generationMatches =
		gPreSkinPersistentDescriptorPatchCacheGeneration == reloadGeneration;
	bool found = false;
	if (generationMatches)
	{
		DX12PreSkinPersistentDescriptorPatchKey key;
		key.reloadGeneration = reloadGeneration;
		key.bindingFingerprint = bindingFingerprint;
		key.triggerHash = triggerHash;
		auto it = gPreSkinPersistentDescriptorPatchCache.find(key);
		if (it != gPreSkinPersistentDescriptorPatchCache.end() &&
			it->second.heap &&
			it->second.patchedTables.size() == tableCount)
		{
			it->second.heap->AddRef();
			*heapOut = it->second.heap;
			*patchedTablesOut = it->second.patchedTables;
			found = true;
		}
	}
	ReleaseSRWLockShared(&gPreSkinPersistentDescriptorPatchLock);
	if (found)
		return true;

	if (!generationMatches)
	{
		AcquireSRWLockExclusive(&gPreSkinPersistentDescriptorPatchLock);
		if (gPreSkinPersistentDescriptorPatchCacheGeneration != reloadGeneration)
		{
			ClearPreSkinPersistentDescriptorPatchCacheLocked();
			gPreSkinPersistentDescriptorPatchCacheGeneration = reloadGeneration;
		}
		ReleaseSRWLockExclusive(&gPreSkinPersistentDescriptorPatchLock);
	}
	return false;
}


void StorePersistentPreSkinDescriptorPatchLocked(
	UINT64 reloadGeneration,
	UINT64 bindingFingerprint,
	uint32_t triggerHash,
	ID3D12DescriptorHeap *heap,
	const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> &patchedTables)
{
	if (!heap || !bindingFingerprint || patchedTables.empty())
		return;

	AcquireSRWLockExclusive(&gPreSkinPersistentDescriptorPatchLock);
	if (gPreSkinPersistentDescriptorPatchCacheGeneration != reloadGeneration)
	{
		ClearPreSkinPersistentDescriptorPatchCacheLocked();
		gPreSkinPersistentDescriptorPatchCacheGeneration = reloadGeneration;
	}
	if (gPreSkinPersistentDescriptorPatchCache.size() >=
		MaxPreSkinPersistentDescriptorPatchEntries)
	{
		ClearPreSkinPersistentDescriptorPatchCacheLocked();
	}
	DX12PreSkinPersistentDescriptorPatchKey key;
	key.reloadGeneration = reloadGeneration;
	key.bindingFingerprint = bindingFingerprint;
	key.triggerHash = triggerHash;
	DX12PreSkinPersistentDescriptorPatchEntry &entry =
		gPreSkinPersistentDescriptorPatchCache[key];
	entry.Clear();
	heap->AddRef();
	entry.heap = heap;
	entry.patchedTables = patchedTables;
	ReleaseSRWLockExclusive(&gPreSkinPersistentDescriptorPatchLock);
}


bool TryReuseDeferredPreSkinDescriptorTable(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 bindingFingerprint,
	uint32_t triggerHash,
	bool *hasPendingState)
{
	if (hasPendingState)
		*hasPendingState = false;
	if (!commandList)
		return false;
	// Read-only probe: the flag is published with InterlockedExchange under
	// gPreSkinLock together with the map entry, and a same-thread reader always
	// observes its own writes in program order. A stale cross-thread zero only
	// skips a restore for a command list this thread does not own, which is
	// correct, so a plain volatile load (atomic on x86 for aligned 32-bit)
	// avoids a LOCK CMPXCHG on every hot-path call.
	if (gHasActivePreSkinReplacement == 0)
		return false;
	DX12PreSkinReplacementShard &reusableShard =
		PreSkinReplacementShardFor(commandList);
	DX12_LOCK_ACQUIRE_SHARED(&reusableShard.lock, "Lock.preSkinShared");
	auto it = reusableShard.entries.find(commandList);
	if (it == reusableShard.entries.end())
	{
		ReleaseSRWLockShared(&reusableShard.lock);
		return false;
	}
	const DX12PreSkinReplacementState &state = it->second;
	const bool reusable = bindingFingerprint && state.active && state.patchHeap &&
						  state.temporaryResources.empty() &&
						  state.computeShaderHash == computeShaderHash &&
						  state.bindingFingerprint == bindingFingerprint &&
						  state.triggerHash == triggerHash;
	if (hasPendingState)
		*hasPendingState = true;
	ReleaseSRWLockShared(&reusableShard.lock);
	return reusable;
}


// Descriptor-table copy plan for ApplyPreSkinDescriptorTablePatchLocked:
// one entry per root table mirrored into the descriptor ring.
class DX12PreSkinTableCopy
{
public:
	UINT root = 0;
	SIZE_T cpuStart = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = {};
	ID3D12DescriptorHeap *heap = nullptr;
	UINT increment = 0;
	UINT count = 0;
	UINT tempOffset = 0;
};

// Collect the descriptor tables a compute-side patch must mirror into the
// private ring heap: every bound CBV/SRV table plus the UAV target table,
// deduplicated by (root, cpuStart, gpuStart). Switching descriptor heaps
// invalidates every root-table binding, so the whole set has to be mirrored
// and rebound - patching a single table in place is not an option.
static void CollectPreSkinTableCopies(
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const DX12CurrentComputeUavBinding &uavBinding,
	std::vector<DX12PreSkinTableCopy> *tables)
{
	if (!tables)
		return;
	tables->clear();
	auto addTable = [tables](const DX12CurrentComputeUavBinding &binding)
	{
		if (!binding.hasDescriptor || binding.rootDescriptor || !binding.tableCpuStart ||
			!binding.tableGpuStart.ptr || !binding.descriptorIncrement || !binding.tableHeap)
			return;
		const UINT needed = (std::max)(binding.tableCopyCount ? binding.tableCopyCount : 1,
										   binding.descriptorOffset + 1);
		for (DX12PreSkinTableCopy &table : *tables)
		{
			if (table.root == binding.rootParameterIndex &&
				table.cpuStart == binding.tableCpuStart &&
				table.gpuStart.ptr == binding.tableGpuStart.ptr)
			{
				table.count = (std::max)(table.count, needed);
				return;
			}
		}
		DX12PreSkinTableCopy table;
		table.root = binding.rootParameterIndex;
		table.cpuStart = binding.tableCpuStart;
		table.gpuStart = binding.tableGpuStart;
		table.heap = binding.tableHeap;
		table.increment = binding.descriptorIncrement;
		table.count = needed;
		tables->push_back(table);
	};
	for (const DX12CurrentComputeUavBinding &cbv : cbvs)
		addTable(cbv);
	for (const DX12CurrentComputeUavBinding &srv : srvs)
		addTable(srv);
	addTable(uavBinding);
}


static const DX12PreSkinTableCopy *FindPreSkinTableCopy(
	const std::vector<DX12PreSkinTableCopy> &tables,
	const DX12CurrentComputeUavBinding &binding)
{
	for (const DX12PreSkinTableCopy &table : tables)
	{
		if (table.root == binding.rootParameterIndex &&
			table.cpuStart == binding.tableCpuStart &&
			table.gpuStart.ptr == binding.tableGpuStart.ptr)
			return &table;
	}
	return nullptr;
}

static UINT64 PreSkinCopiedTableFingerprint(
	const std::vector<DX12PreSkinTableCopy> &tables, UINT64 planFingerprint)
{
	if (!planFingerprint)
		return 0;
	// Copied tables retain physical descriptors and the handles needed to
	// restore native bindings. Neither is determined by the probe layout.
	UINT64 hash = planFingerprint;
	for (const DX12PreSkinTableCopy &table : tables) {
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlot source;
		if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(table.cpuStart,
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &source) ||
			source.heap->heap != table.heap || !source.heap->stateLocks || !source.heap->readable ||
			source.slot >= source.heap->desc.NumDescriptors ||
			table.count > source.heap->desc.NumDescriptors - source.slot)
			return 0;
		const UINT64 physicalVersion = source.heap->readable->PhysicalWriteFingerprint(source.slot, table.count);
		if (!physicalVersion)
			return 0;
		hash = HashCombine64(hash, physicalVersion);
		hash = HashCombine64(hash, table.root);
		hash = HashCombine64(hash, table.count);
		hash = HashCombine64(hash, table.cpuStart);
		hash = HashCombine64(hash, table.gpuStart.ptr);
		for (UINT offset = 0; offset < table.count; ++offset) {
			DescriptorHeapRecord::StateLocks::SlotIdentity identity{};
			if (!source.heap->stateLocks->ObserveSlotIdentity(source.slot + offset, &identity) || !identity.valueId)
				return 0;
			hash = HashCombine64(hash, identity.valueId);
			hash = HashCombine64(hash, identity.version);
		}
	}
	return hash ? hash : 1;
}


static const DX12PreSkinSrvReplacementBinding *FindPreSkinSrvReplacement(
	const std::vector<DX12PreSkinSrvReplacementBinding> &srvReplacements,
	UINT shaderRegister)
{
	for (const DX12PreSkinSrvReplacementBinding &replacement : srvReplacements)
	{
		if (replacement.shaderRegister == shaderRegister)
			return &replacement;
	}
	return nullptr;
}

#if DX12_TIMING_BUILD
static void LogPreSkinDescriptorCopyFailure(const char *reason,
	const DX12PreSkinTableCopy *table, UINT count, HRESULT allocationResult = S_OK)
{
	// Repeated failures on every dispatch must not flood the timing log.
	static thread_local LONG nextReport = 0;
	const LONG present = DX12RuntimeState::GetPresentCount();
	if (present < nextReport)
		return;
	nextReport = present + 120;
	DX12_LOG("DX12PreSkinDescriptorCopyFailure",
		"reason=%s,present=%ld,root=%u,heap=%p,cpu=%llu,gpu=%llu,count=%u,hr=0x%08lx",
		reason, present, table ? table->root : UINT_MAX,
		table ? table->heap : nullptr,
		static_cast<unsigned long long>(table ? table->cpuStart : 0),
		static_cast<unsigned long long>(table ? table->gpuStart.ptr : 0),
		count, static_cast<unsigned long>(allocationResult));
}
#endif

static bool CopyPreSkinTables(
	const std::vector<DX12PreSkinTableCopy> &tables,
	D3D12_CPU_DESCRIPTOR_HANDLE dest, UINT increment)
{
	for (const auto &table : tables) {
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlot source;
		if (!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(table.cpuStart,
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &source)) {
#if DX12_TIMING_BUILD
			LogPreSkinDescriptorCopyFailure("source_table_unresolved", &table, table.count);
#endif
			return false;
		}
		if (source.heap->heap != table.heap || !source.heap->readable) {
#if DX12_TIMING_BUILD
			LogPreSkinDescriptorCopyFailure(source.heap->heap != table.heap ?
				"source_heap_mismatch" : "source_mirror_missing", &table, table.count);
#endif
			return false;
		}
		if (!DX12DescriptorHeapShadowUtils::CopyReadableDescriptors(source, table.count,
				{dest.ptr + SIZE_T(table.tempOffset) * increment})) {
#if DX12_TIMING_BUILD
			const bool rangeInvalid = source.slot >= source.heap->desc.NumDescriptors ||
				table.count > source.heap->desc.NumDescriptors - source.slot;
			LogPreSkinDescriptorCopyFailure(rangeInvalid ? "source_range_invalid" :
				"source_mirror_slots_lost", &table, table.count);
#endif
			return false;
		}
	}
	return true;
}

bool ApplyPreSkinDescriptorTablePatchLocked(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CurrentComputeUavBinding &uavBinding, const DX12ComputeUavProducer &producer,
	const Bunny::TextureOverrideConfig &config,
	const std::vector<DX12PreSkinSrvReplacementBinding> &srvReplacements,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	const wchar_t *section, uint32_t triggerHash,
	UINT *originalVertexCountOut, UINT *overrideVertexCountOut,
	UINT64 bindingFingerprint, uint64_t computeShaderHash)
{
	if (!device || !commandList || !uavBinding.hasDescriptor || !uavBinding.tableGpuStart.ptr)
		return false;
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	static thread_local std::vector<DX12PreSkinTableCopy> tlsTables;
	std::vector<DX12PreSkinTableCopy> &tables = tlsTables;
	CollectPreSkinTableCopies(cbvs, srvs, uavBinding, &tables);
	if (tables.empty())
	{
		return false;
	}
	(void)rootConstants;

	const UINT64 abortCacheKey = MakePreSkinDescriptorPatchAbortCacheKey(
		config, srvReplacements, srvs, cbvs);
	bool abortCacheHit = false;
	AcquireSRWLockShared(&gPreSkinDescriptorPatchAbortLock);
	abortCacheHit = gPreSkinDescriptorPatchAbortCache.find(abortCacheKey) !=
		gPreSkinDescriptorPatchAbortCache.end();
	ReleaseSRWLockShared(&gPreSkinDescriptorPatchAbortLock);
	if (abortCacheHit)
	{
		return false;
	}
	UINT originalVertexCount = 0;
	UINT overrideVertexCount = 0;
	bool requiresCountPatch = false;
	bool canPatchCount = false;
	for (const DX12CurrentComputeUavBinding &srv : srvs)
	{
		if (srv.registerSpace != 0 || srv.rootDescriptor)
			continue;
		const DX12PreSkinSrvReplacementBinding *replacementBinding = nullptr;
		for (const DX12PreSkinSrvReplacementBinding &binding : srvReplacements)
		{
			if (binding.shaderRegister == srv.shaderRegister)
			{
				replacementBinding = &binding;
				break;
			}
		}
		if (!replacementBinding || !srv.hasDescriptor || srv.descriptor.kind != "SRV" ||
			srv.descriptor.viewDimension != D3D12_SRV_DIMENSION_BUFFER)
			continue;

		const UINT64 srvByteWidth = DescriptorViewSize(srv.descriptor);
		const auto resource = EnsureLoadedResourceForPreSkin(device, replacementBinding->resource);
		const UINT elementStride =
			srv.descriptor.structureByteStride ? srv.descriptor.structureByteStride : (resource ? resource->stride : 0);
		if (!resource || !elementStride)
			continue;

		const UINT srvOriginalVertexCount = static_cast<UINT>(
			(std::min)(srvByteWidth / elementStride, static_cast<UINT64>(UINT_MAX)));
		const UINT srvOverrideVertexCount = static_cast<UINT>(
			(std::min)(resource->byteWidth / elementStride, static_cast<UINT64>(UINT_MAX)));
		if (srvOriginalVertexCount && srvOverrideVertexCount)
		{
			if (!originalVertexCount || srvOriginalVertexCount < originalVertexCount)
				originalVertexCount = srvOriginalVertexCount;
			if (!overrideVertexCount || srvOverrideVertexCount < overrideVertexCount)
				overrideVertexCount = srvOverrideVertexCount;
		}
	}
	// Prepare patched CBVs and resized output UAV before descriptor-table cache
	// lookup so their exact immutable resource/descriptor identities can be mixed
	// into the descriptor-patch fingerprint and reused across frames. Preparing
	// directly also avoids reading the upload CBV twice per dispatch.
	std::vector<DX12PreparedPreSkinCbvPatch> preparedCbvs;
	if (originalVertexCount && overrideVertexCount && originalVertexCount != overrideVertexCount)
	{
		if (overrideVertexCount > originalVertexCount &&
			!HasExplicitPreSkinDispatchOverride(config))
			return false;
		requiresCountPatch = true;
		for (const DX12CurrentComputeUavBinding &cbv : cbvs)
		{
			if (!cbv.hasDescriptor || cbv.rootDescriptor || cbv.descriptor.kind != "CBV")
				continue;
			if (!FindPreSkinTableCopy(tables, cbv))
				continue;
			DX12PreparedPreSkinCbvPatch prepared;
			if (PreparePreSkinVertexCountCbvLocked(
					device, cbv, originalVertexCount, overrideVertexCount,
					config.preSkinVertexCountOffsets, &prepared))
			{
				preparedCbvs.push_back(prepared);
			}
		}
		if (preparedCbvs.empty())
		{
			StorePreSkinDescriptorPatchAbort(abortCacheKey);
			return false;
		}
		canPatchCount = true;
	}

	ID3D12Resource *resizedUavResource = nullptr;
	ID3D12Resource *resizedVertexResource = nullptr;
	ID3D12DescriptorHeap *resizedUavHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE resizedUavCpu = {};
	bool outputUavResized = false;
	ID3D12Resource *uavResource =
		uavBinding.hasDescriptor && !uavBinding.rootDescriptor &&
				uavBinding.descriptor.kind == "UAV" ?
			ResolvePreSkinBindingResource(uavBinding.descriptor) : nullptr;
	UINT64 resizedRequiredByteWidth = 0;
	if (originalVertexCount && overrideVertexCount > originalVertexCount)
	{
		const UINT uavStride = uavBinding.descriptor.structureByteStride;
		const UINT64 requiredByteWidth =
			static_cast<UINT64>(uavStride) * overrideVertexCount;
		const UINT64 currentByteWidth = DescriptorViewSize(uavBinding.descriptor);
		if (!uavStride || requiredByteWidth > currentByteWidth)
		{
			const DX12PreSkinTableCopy *uavTable = FindPreSkinTableCopy(tables, uavBinding);
			if (uavStride && uavResource && uavTable &&
				AcquirePreSkinOutputResizeCacheEntry(
					device, commandList, uavResource,
					requiredByteWidth, uavStride, overrideVertexCount,
					currentByteWidth,
					&resizedUavResource, &resizedVertexResource,
					&resizedUavHeap, &resizedUavCpu,
					nullptr, nullptr))
			{
				outputUavResized = true;
				resizedRequiredByteWidth = requiredByteWidth;
			}
			if (!outputUavResized)
			{
				ReleasePreparedPreSkinResources(
					preparedCbvs, resizedUavResource, resizedVertexResource, resizedUavHeap);
				return false;
			}
		}
	}

	bool hasPendingState = false;
	// The abort key also identifies the selected section, replacement resources
	// and SRV offsets; the cross-frame binding fingerprint alone omits these.
	UINT64 patchPlan = bindingFingerprint
		? HashCombine64(bindingFingerprint, abortCacheKey) : 0;
	if (patchPlan && requiresCountPatch)
	{
		for (const DX12PreparedPreSkinCbvPatch &patch : preparedCbvs)
		{
			if (!patch.cacheKeyHash)
			{
				patchPlan = 0;
				break;
			}
			patchPlan = HashCombine64(patchPlan,
				HashCombine64(static_cast<UINT64>(patch.rootParameterIndex),
					HashCombine64(static_cast<UINT64>(patch.descriptorOffset), patch.cacheKeyHash)));
		}
	}
	if (patchPlan && outputUavResized)
	{
		const UINT64 evictEpoch = static_cast<UINT64>(
			InterlockedCompareExchange64(&gPreSkinOutputResizeEvictEpoch, 0, 0));
		const UINT64 resizedGpuVa = resizedUavResource ? resizedUavResource->GetGPUVirtualAddress() : 0;
		patchPlan = HashCombine64(patchPlan,
			HashCombine64(evictEpoch,
				HashCombine64(static_cast<UINT64>(uavBinding.rootParameterIndex),
					HashCombine64(static_cast<UINT64>(uavBinding.descriptorOffset),
						HashCombine64(reinterpret_cast<UINT64>(resizedUavResource),
							HashCombine64(resizedGpuVa, resizedRequiredByteWidth))))));
	}
	const UINT64 copiedTableFingerprint = PreSkinCopiedTableFingerprint(tables, patchPlan);
	if (TryReuseDeferredPreSkinDescriptorTable(commandList, computeShaderHash,
			outputUavResized ? 0 : copiedTableFingerprint, triggerHash, &hasPendingState))
	{
		ReleasePreparedPreSkinResources(
			preparedCbvs, resizedUavResource, resizedVertexResource, resizedUavHeap);
		if (originalVertexCountOut)
			*originalVertexCountOut = originalVertexCount;
		if (overrideVertexCountOut)
			*overrideVertexCountOut = overrideVertexCount;
		return true;
	}
	if (hasPendingState)
		DX12ModRestorePreSkinningUavReplacement(commandList);

	auto finalizeReplacementState = [&](DX12PreSkinReplacementState &state) {
		state.resource = outputUavResized ? resizedUavResource : uavResource;
		state.outputVertexResource = outputUavResized ? resizedVertexResource : nullptr;
		state.originalOutputResource = outputUavResized ? uavResource : nullptr;
		state.originalOutputByteWidth = outputUavResized ? DescriptorViewSize(uavBinding.descriptor) : 0;
		state.byteWidth = outputUavResized
			? (static_cast<UINT64>(uavBinding.descriptor.structureByteStride) * overrideVertexCount)
			: DescriptorViewSize(uavBinding.descriptor);
		state.stride = uavBinding.descriptor.structureByteStride;
		state.outputUavResized = outputUavResized;
		state.hasActiveTextureOverride =
			state.resource && state.byteWidth && state.stride;
		if (state.hasActiveTextureOverride)
		{
			state.activeConfig = config;
			state.activeProducer = producer;
			if (state.resource)
				state.resource->AddRef();
		}
		for (DX12PreparedPreSkinCbvPatch &patch : preparedCbvs)
		{
			if (patch.patchedResource)
			{
				state.temporaryResources.push_back(patch.patchedResource);
				patch.patchedResource = nullptr;
			}
		}
		preparedCbvs.clear();
		if (outputUavResized)
		{
			if (resizedUavResource)
			{
				D3D12_RESOURCE_BARRIER toUav = {};
				toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toUav.Transition.pResource = resizedUavResource;
				toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
				toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				toUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				commandList->ResourceBarrier(1, &toUav);
				state.temporaryResources.push_back(resizedUavResource);
				resizedUavResource = nullptr;
			}
			if (resizedVertexResource)
			{
				state.temporaryResources.push_back(resizedVertexResource);
				resizedVertexResource = nullptr;
			}
		}
		if (resizedUavHeap)
		{
			resizedUavHeap->Release();
			resizedUavHeap = nullptr;
		}
	};

	static thread_local DX12PreSkinDescriptorTableCloneCache tlsCloneCache;
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	{
		ID3D12DescriptorHeap *persistentHeap = nullptr;
		std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> persistentPatchedTables;
		if (copiedTableFingerprint &&
			TryGetPersistentPreSkinDescriptorPatchLocked(
				reloadGeneration,
				copiedTableFingerprint,
				triggerHash,
				tables.size(),
				&persistentHeap,
				&persistentPatchedTables))
		{
			ID3D12DescriptorHeap *restoreCbvSrvUavHeap = nullptr;
			ID3D12DescriptorHeap *restoreSamplerHeap = nullptr;
			DX12BindingTracker::GetCurrentDescriptorHeaps(
				commandList, &restoreCbvSrvUavHeap, &restoreSamplerHeap);
			if (restoreCbvSrvUavHeap != persistentHeap)
			{
				ID3D12DescriptorHeap *heaps[2] = {
					persistentHeap, restoreSamplerHeap};
				commandList->SetDescriptorHeaps(restoreSamplerHeap ? 2 : 1, heaps);
				SyncPreSkinDescriptorHeaps(
					commandList, runtimeState, persistentHeap, restoreSamplerHeap);
			}
			DX12PreSkinReplacementState state;
			state.active = true;
			state.computeShaderHash = computeShaderHash;
			state.bindingFingerprint = copiedTableFingerprint;
			state.triggerHash = triggerHash;
			state.rootParameterIndex = uavBinding.rootParameterIndex;
			state.originalTable = uavBinding.tableGpuStart;
			state.originalHeap = uavBinding.tableHeap;
			finalizeReplacementState(state);
			state.patchHeap = persistentHeap;
			state.restoreCbvSrvUavHeap = restoreCbvSrvUavHeap;
			state.restoreSamplerHeap = restoreSamplerHeap;
			for (size_t index = 0; index < tables.size() &&
								   index < persistentPatchedTables.size();
				 ++index)
			{
				commandList->SetComputeRootDescriptorTable(
					tables[index].root,
					persistentPatchedTables[index]);
				SyncPreSkinComputeRootDescriptorTable(
					commandList, runtimeState,
					tables[index].root,
					persistentPatchedTables[index]);
				DX12PreSkinReplacementState::TableRestore restore;
				restore.rootParameterIndex = tables[index].root;
				restore.originalTable = tables[index].gpuStart;
				state.tableRestores.push_back(restore);
			}
			RetainPreSkinDescriptorHeapForCommandList(commandList, persistentHeap);
			persistentHeap->Release();
			if (originalVertexCountOut)
				*originalVertexCountOut = originalVertexCount;
			if (overrideVertexCountOut)
				*overrideVertexCountOut = overrideVertexCount;
			DX12PreSkinReplacementShard &replacementShard =
				PreSkinReplacementShardFor(commandList);
			DX12_LOCK_ACQUIRE_EXCLUSIVE(&replacementShard.lock, "Lock.preSkinExclusive");
			auto existingReplacement = replacementShard.entries.find(commandList);
			if (existingReplacement != replacementShard.entries.end())
				existingReplacement->second = std::move(state);
			else {
				replacementShard.entries.emplace(commandList, std::move(state));
				InterlockedIncrement(&gHasActivePreSkinReplacement);
			}
			ReleaseSRWLockExclusive(&replacementShard.lock);
			BumpPreSkinReplacementShardMutation(&replacementShard);
			return true;
		}
	}
	if (copiedTableFingerprint && tlsCloneCache.Matches(commandList, reloadGeneration, copiedTableFingerprint, triggerHash))
	{
		ID3D12DescriptorHeap *restoreCbvSrvUavHeap = nullptr;
		ID3D12DescriptorHeap *restoreSamplerHeap = nullptr;
		DX12BindingTracker::GetCurrentDescriptorHeaps(
			commandList, &restoreCbvSrvUavHeap, &restoreSamplerHeap);
		if (restoreCbvSrvUavHeap != tlsCloneCache.heap)
		{
			ID3D12DescriptorHeap *heaps[2] = {
				tlsCloneCache.heap, restoreSamplerHeap};
			commandList->SetDescriptorHeaps(restoreSamplerHeap ? 2 : 1, heaps);
			SyncPreSkinDescriptorHeaps(
				commandList, runtimeState, tlsCloneCache.heap, restoreSamplerHeap);
		}
		DX12PreSkinReplacementState state;
		state.active = true;
		state.computeShaderHash = computeShaderHash;
		state.bindingFingerprint = copiedTableFingerprint;
		state.triggerHash = triggerHash;
		state.rootParameterIndex = uavBinding.rootParameterIndex;
		state.originalTable = uavBinding.tableGpuStart;
		state.originalHeap = uavBinding.tableHeap;
		finalizeReplacementState(state);
		state.patchHeap = tlsCloneCache.heap;
		state.restoreCbvSrvUavHeap = restoreCbvSrvUavHeap;
		state.restoreSamplerHeap = restoreSamplerHeap;
		state.tableRestores = tlsCloneCache.tableRestores;
		for (size_t index = 0; index < state.tableRestores.size(); ++index)
		{
			commandList->SetComputeRootDescriptorTable(
				state.tableRestores[index].rootParameterIndex,
				tlsCloneCache.patchedTables[index]);
			SyncPreSkinComputeRootDescriptorTable(
				commandList, runtimeState,
				state.tableRestores[index].rootParameterIndex,
				tlsCloneCache.patchedTables[index]);
		}
		RetainPreSkinDescriptorHeapForCommandList(
			commandList, tlsCloneCache.heap);
		if (originalVertexCountOut)
			*originalVertexCountOut = originalVertexCount;
		if (overrideVertexCountOut)
			*overrideVertexCountOut = overrideVertexCount;
		DX12PreSkinReplacementShard &replacementShard =
			PreSkinReplacementShardFor(commandList);
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&replacementShard.lock, "Lock.preSkinExclusive");
		auto existingReplacement = replacementShard.entries.find(commandList);
		if (existingReplacement != replacementShard.entries.end())
			existingReplacement->second = std::move(state);
		else {
			replacementShard.entries.emplace(commandList, std::move(state));
			InterlockedIncrement(&gHasActivePreSkinReplacement);
		}
		ReleaseSRWLockExclusive(&replacementShard.lock);
		BumpPreSkinReplacementShardMutation(&replacementShard);
		return true;
	}

	UINT totalDescriptors = 0;
	for (DX12PreSkinTableCopy &table : tables)
	{
		table.tempOffset = totalDescriptors;
		totalDescriptors += table.count;
	}
	if (!totalDescriptors)
	{
		ReleasePreparedPreSkinResources(
			preparedCbvs, resizedUavResource, resizedVertexResource, resizedUavHeap);
		return false;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE tempCpuBase = {};
	D3D12_GPU_DESCRIPTOR_HANDLE tempGpuBase = {};
	UINT tempIncrement = 0;
	ID3D12DescriptorHeap *tempHeap = nullptr;
	// Fill a cacheable table directly in its final heap. The transient ring
	// and the cache heap are both shader-visible and cannot be copy sources.
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dedicatedHeap;
	[[maybe_unused]] HRESULT dedicatedResult = S_OK;
	DX12_PROF_STAGE_BEGIN(PreSkinRingAlloc);
	if (copiedTableFingerprint) {
		const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
			totalDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		dedicatedResult = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&dedicatedHeap));
	}
	if (dedicatedHeap) {
		tempHeap = dedicatedHeap.Get();
		tempCpuBase = tempHeap->GetCPUDescriptorHandleForHeapStart();
		tempGpuBase = tempHeap->GetGPUDescriptorHandleForHeapStart();
		tempIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	} else {
		EnsurePreSkinDescriptorRingLocked(device, commandList, totalDescriptors,
			&tempCpuBase, &tempGpuBase, &tempIncrement, &tempHeap);
	}
	DX12_PROF_STAGE_END(PreSkinRingAlloc);
	if (!tempHeap) {
#if DX12_TIMING_BUILD
		LogPreSkinDescriptorCopyFailure("destination_heap_unavailable", nullptr,
			totalDescriptors, dedicatedResult);
#endif
		ReleasePreparedPreSkinResources(
			preparedCbvs, resizedUavResource, resizedVertexResource, resizedUavHeap);
		return false;
	}
	if (!CopyPreSkinTables(tables, tempCpuBase, tempIncrement)) {
		ReleasePreparedPreSkinResources(
			preparedCbvs, resizedUavResource, resizedVertexResource, resizedUavHeap);
		return false;
	}
	// Reuse the staging arrays for this dispatch's SRV patch batch.
	static thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> tlsPreSkinSrvPatchDestStarts;
	static thread_local std::vector<UINT> tlsPreSkinSrvPatchDestSizes;
	static thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> tlsPreSkinSrvPatchSrcStarts;
	static thread_local std::vector<UINT> tlsPreSkinSrvPatchSrcSizes;
	std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> &tableCopyDestStarts = tlsPreSkinSrvPatchDestStarts;
	std::vector<UINT> &tableCopyDestSizes = tlsPreSkinSrvPatchDestSizes;
	std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> &tableCopySrcStarts = tlsPreSkinSrvPatchSrcStarts;
	std::vector<UINT> &tableCopySrcSizes = tlsPreSkinSrvPatchSrcSizes;
	tableCopyDestStarts.clear();
	tableCopyDestSizes.clear();
	tableCopySrcStarts.clear();
	tableCopySrcSizes.clear();
	DX12_PROF_STAGE_BEGIN(PreSkinCopyPatch);
	static thread_local std::vector<ID3D12Resource *> tlsTemporaryResources;
	std::vector<ID3D12Resource *> &temporaryResources = tlsTemporaryResources;
	temporaryResources.clear();
	std::bitset<D3D12_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> patchedSlots;
	std::vector<DX12LoadedSrvView> srvViews;
	srvViews.reserve(srvReplacements.size());
	for (const DX12CurrentComputeUavBinding &srv : srvs)
	{
		if (srv.registerSpace != 0 || srv.rootDescriptor ||
			srv.shaderRegister >= patchedSlots.size())
			continue;
		// The old PreSkinLoadResource probe here was dropped: it began a stage
		// that was never ended (the `continue` below skipped every END), so its
		// numbers were garbage and it misattributed the enclosing stage.
		const DX12PreSkinSrvReplacementBinding *replacementBinding =
			FindPreSkinSrvReplacement(srvReplacements, srv.shaderRegister);
		if (!replacementBinding)
			continue;

		const UINT64 srvByteWidth = DescriptorViewSize(srv.descriptor);
		const UINT64 stableNegativeKey =
			MakePreSkinSrvStableProbeCacheKey(srv, config, srvByteWidth);
		bool probeKnownBad = false;
		DX12PreSkinSrvPositiveCacheValue probe;
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinSrvProbeCacheLock, "Lock.srvProbeCacheExclusive");
		if (gPreSkinSrvNegativeCache.find(stableNegativeKey) !=
		    gPreSkinSrvNegativeCache.end())
		{
			probeKnownBad = true;
		}
		else
		{
			const auto positiveIt = gPreSkinSrvPositiveCache.find(stableNegativeKey);
			if (positiveIt != gPreSkinSrvPositiveCache.end() &&
				positiveIt->second.reloadGeneration == reloadGeneration)
				probe = positiveIt->second;
		}
		ReleaseSRWLockExclusive(&gPreSkinSrvProbeCacheLock);
		if (probeKnownBad)
			continue;
		if (!srv.hasDescriptor || srv.descriptor.kind != "SRV" ||
			srv.descriptor.viewDimension != D3D12_SRV_DIMENSION_BUFFER)
		{
			StorePreSkinSrvProbeNegative(stableNegativeKey);
			continue;
		}
		const DX12PreSkinTableCopy *table = FindPreSkinTableCopy(tables, srv);
		if (!table)
		{
			StorePreSkinSrvProbeNegative(stableNegativeKey);
			continue;
		}
		if (!probe.view.heap) {
			const auto resource = EnsureLoadedResourceForPreSkin(device, replacementBinding->resource);
			if (reloadGeneration != DX12ModGetReloadGenerationFast())
				continue;
			const UINT elementStride = srv.descriptor.structureByteStride ?
				srv.descriptor.structureByteStride : (resource ? resource->stride : 0);
			if (!resource || !elementStride ||
				!EnsureResourceSrvLocked(device, resource.Get(), elementStride, srvByteWidth,
					DXGI_FORMAT_UNKNOWN, &probe.view) || !probe.view.cpu.ptr) {
				StorePreSkinSrvProbeNegative(stableNegativeKey);
				continue;
			}
			probe.reloadGeneration = reloadGeneration;
			StorePreSkinSrvProbePositive(stableNegativeKey, probe);
		}
		D3D12_CPU_DESCRIPTOR_HANDLE dst = tempCpuBase;
		dst.ptr += static_cast<SIZE_T>(table->tempOffset + srv.descriptorOffset) * tempIncrement;
		tableCopyDestStarts.push_back(dst);
		tableCopyDestSizes.push_back(1);
		tableCopySrcStarts.push_back(probe.view.cpu);
		tableCopySrcSizes.push_back(1);
		srvViews.push_back(std::move(probe.view));
		patchedSlots.set(srv.shaderRegister);
	}

	// Position and Blend must change together. Dispatching with an original
	// input and the replacement vertex count would read mismatched rows.
	if (srvReplacements.empty() || std::any_of(srvReplacements.begin(), srvReplacements.end(),
			[&patchedSlots](const DX12PreSkinSrvReplacementBinding &replacement) {
				return replacement.shaderRegister >= patchedSlots.size() ||
					!patchedSlots.test(replacement.shaderRegister);
			})) {
		ReleasePreparedPreSkinResources(
			preparedCbvs, resizedUavResource, resizedVertexResource, resizedUavHeap);
		DX12_PROF_STAGE_END(PreSkinCopyPatch);
		return false;
	}

	// Flush the collected SRV patches as one batched copy before applying the
	// prepared CBV count patches and resized output UAV descriptor.
	if (!tableCopyDestStarts.empty())
	{
		device->CopyDescriptors(
			static_cast<UINT>(tableCopyDestStarts.size()), tableCopyDestStarts.data(),
			tableCopyDestSizes.data(),
			static_cast<UINT>(tableCopySrcStarts.size()), tableCopySrcStarts.data(),
			tableCopySrcSizes.data(),
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	}
	for (const DX12PreparedPreSkinCbvPatch &patch : preparedCbvs)
	{
		const DX12PreSkinTableCopy *table = nullptr;
		for (const DX12PreSkinTableCopy &candidate : tables)
		{
			if (candidate.root == patch.rootParameterIndex &&
				patch.descriptorOffset < candidate.count)
			{
				table = &candidate;
				break;
			}
		}
		if (!table)
			continue;
		D3D12_CPU_DESCRIPTOR_HANDLE dst = tempCpuBase;
		dst.ptr += static_cast<SIZE_T>(table->tempOffset + patch.descriptorOffset) * tempIncrement;
		if (patch.cachedCpu.ptr)
		{
			device->CopyDescriptorsSimple(
				1, dst, patch.cachedCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		}
		else
		{
			device->CreateConstantBufferView(&patch.fallbackDesc, dst);
		}
	}
	if (outputUavResized)
	{
		const DX12PreSkinTableCopy *uavTable = FindPreSkinTableCopy(tables, uavBinding);
		if (uavTable && resizedUavCpu.ptr)
		{
			D3D12_CPU_DESCRIPTOR_HANDLE uavDst = tempCpuBase;
			uavDst.ptr += static_cast<SIZE_T>(
							  uavTable->tempOffset + uavBinding.descriptorOffset) *
						  tempIncrement;
			device->CopyDescriptorsSimple(
				1, uavDst, resizedUavCpu,
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		}
	}
	ID3D12DescriptorHeap *restoreCbvSrvUavHeap = nullptr;
	ID3D12DescriptorHeap *restoreSamplerHeap = nullptr;
	DX12BindingTracker::GetCurrentDescriptorHeaps(
		commandList, &restoreCbvSrvUavHeap, &restoreSamplerHeap);
	if (restoreCbvSrvUavHeap != tempHeap)
	{
		ID3D12DescriptorHeap *heaps[2] = {tempHeap, restoreSamplerHeap};
		commandList->SetDescriptorHeaps(restoreSamplerHeap ? 2 : 1, heaps);
		SyncPreSkinDescriptorHeaps(
			commandList, runtimeState, tempHeap, restoreSamplerHeap);
	}
	DX12PreSkinReplacementState state;
	state.active = true;
	state.computeShaderHash = computeShaderHash;
	state.bindingFingerprint = 0;
	state.triggerHash = triggerHash;
	DX12_PROF_STAGE_END(PreSkinCopyPatch);
	state.rootParameterIndex = uavBinding.rootParameterIndex;
	DX12_PROF_STAGE_BEGIN(PreSkinBindHeaps);
	state.originalTable = uavBinding.tableGpuStart;
	state.originalHeap = uavBinding.tableHeap;
	state.patchHeap = tempHeap;
	state.restoreCbvSrvUavHeap = restoreCbvSrvUavHeap;
	state.restoreSamplerHeap = restoreSamplerHeap;
	state.temporaryResources = temporaryResources;
	for (auto &view : srvViews)
		state.temporaryResources.push_back(view.resource.Detach());
	finalizeReplacementState(state);
	for (const DX12PreSkinTableCopy &table : tables)
	{
		D3D12_GPU_DESCRIPTOR_HANDLE gpu = tempGpuBase;
		gpu.ptr += static_cast<UINT64>(table.tempOffset) * tempIncrement;
		commandList->SetComputeRootDescriptorTable(table.root, gpu);
		SyncPreSkinComputeRootDescriptorTable(
			commandList, runtimeState, table.root, gpu);
		DX12PreSkinReplacementState::TableRestore restore;
		restore.rootParameterIndex = table.root;
		restore.originalTable = table.gpuStart;
		state.tableRestores.push_back(restore);
	}
	if (dedicatedHeap) {
		RetainPreSkinDescriptorHeapForCommandList(commandList, dedicatedHeap.Get());
		if (copiedTableFingerprint && copiedTableFingerprint == PreSkinCopiedTableFingerprint(tables, patchPlan)) {
			state.bindingFingerprint = copiedTableFingerprint;
			tlsCloneCache.Clear();
			dedicatedHeap.CopyTo(&tlsCloneCache.heap);
			tlsCloneCache.commandList = commandList;
			tlsCloneCache.reloadGeneration = reloadGeneration;
			tlsCloneCache.bindingFingerprint = copiedTableFingerprint;
			tlsCloneCache.triggerHash = triggerHash;
			tlsCloneCache.tableRestores = state.tableRestores;
			tlsCloneCache.patchedTables.reserve(tables.size());
			for (const auto &table : tables)
				tlsCloneCache.patchedTables.push_back({tempGpuBase.ptr + UINT64(table.tempOffset) * tempIncrement});
			StorePersistentPreSkinDescriptorPatchLocked(reloadGeneration, copiedTableFingerprint,
				triggerHash, dedicatedHeap.Get(), tlsCloneCache.patchedTables);
		}
	}
	// END must fire unconditionally: the positional scope stack pairs every
	// BEGIN with an END, and a skipped END would misattribute all later stages
	// on this thread (the old name-keyed profiler tolerated the mismatch).
	DX12_PROF_STAGE_END(PreSkinBindHeaps);
	if (originalVertexCountOut)
		*originalVertexCountOut = originalVertexCount;
	if (overrideVertexCountOut)
		*overrideVertexCountOut = overrideVertexCount;
	DX12PreSkinReplacementShard &replacementShard =
		PreSkinReplacementShardFor(commandList);
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&replacementShard.lock, "Lock.preSkinExclusive");
	auto existingReplacement = replacementShard.entries.find(commandList);
	if (existingReplacement != replacementShard.entries.end())
		existingReplacement->second = std::move(state);
	else {
		replacementShard.entries.emplace(commandList, std::move(state));
		InterlockedIncrement(&gHasActivePreSkinReplacement);
	}
	ReleaseSRWLockExclusive(&replacementShard.lock);
	BumpPreSkinReplacementShardMutation(&replacementShard);
	return true;
}


bool HasExplicitPreSkinDispatchOverride(
	const Bunny::TextureOverrideConfig &config)
{
	if (!config.handlingSkip)
		return false;
	for (const Bunny::CommandListAction &action : config.actions)
	{
		if (action.kind == Bunny::CommandListActionKind::Dispatch &&
			action.argCount >= 3)
			return true;
	}
	return false;
}

// The match-only query has no recording VM. Only a fixed, unconditional
// group count can be published by this preview.
static void PreviewPreSkinDispatch(const Bunny::TextureOverrideConfig &config, DX12PreSkinDispatchOverride &dispatch)
{
	dispatch = {config.handlingSkip};
	for (const auto &action : config.actions) {
		if (action.kind == Bunny::CommandListActionKind::ControlFlow || !action.drawExpressions.empty()) {
			dispatch.hasDispatch = false;
			return;
		}
		if (action.kind == Bunny::CommandListActionKind::Dispatch && action.argCount == 3)
			dispatch = {config.handlingSkip, true, action.args[0], action.args[1], action.args[2]};
	}
}

// Runs the VM-level actions (control flow + variable assignments) of a
// matched pre-skin TextureOverride section. DX11 executes the whole section
// command list at match time, so mods publish per-frame state with plain
// assignments such as "$active0 = 1" that [Key] conditions and draw command
// lists then read. The DX12 pre-skin path consumed only handling=skip /
// dispatch= / cs-tN and silently dropped these assignments, leaving every
// key condition that depends on them permanently false.
#if DX12_TIMING_BUILD
// Trace pre-dispatch assignments while their local scope is still live.
static void TracePreSkinMatchVmValues(const Bunny::TextureOverrideConfig &config,
	MigotoCommandVmUtils::ExpressionContext context)
{
	std::vector<std::wstring> names;
	names.reserve(8);
	for (const Bunny::CommandListAction &action : config.actions) {
		if (action.kind != Bunny::CommandListActionKind::VariableAssignment &&
		    action.kind != Bunny::CommandListActionKind::LocalVariableAssignment)
			continue;
		const std::wstring name =
			MigotoCommandVmUtils::ExtractVariableName(action.key);
		if (name.empty() || names.size() >= 8)
			continue;
		bool already = false;
		for (const std::wstring &existing : names) {
			if (existing == name) {
				already = true;
				break;
			}
		}
		if (!already)
			names.push_back(name);
	}
	if (names.empty())
		return;
	char buffer[1024];
	size_t used = 0;
	buffer[0] = '\0';
	for (const std::wstring &name : names) {
		const double value =
			MigotoCommandVmUtils::LookupVariable(context, name);
		const int written = snprintf(
			buffer + used, sizeof(buffer) - used, "%s%ls=%g",
			used ? " " : "", name.c_str(), value);
		if (written <= 0 || static_cast<size_t>(written) >= sizeof(buffer) - used)
			break;
		used += static_cast<size_t>(written);
	}
	if (buffer[0])
		DX12_LOG("DX12PreSkinVmDiag",
			"event=match_vm_values section=%S values=%s",
			config.section.c_str(), buffer);
}
#endif

static void RunPreSkinMatchVmActions(const Bunny::TextureOverrideConfig &config, MigotoCommandVmUtils::State &vm,
	DX12PreSkinDispatchOverride *dispatch, UINT64 reloadGeneration)
{
	if (dispatch)
		*dispatch = {config.handlingSkip};
	for (const auto &action : config.actions) {
		if (ApplyDx12CommandVmAction(vm, action, true, nullptr, reloadGeneration) || !vm.Active() || !dispatch ||
			action.kind != Bunny::CommandListActionKind::Dispatch)
			continue;
		std::array<UINT, 3> groups;
		if (ResolveDx12Dispatch(vm, action, groups))
			*dispatch = {config.handlingSkip, true, groups[0], groups[1], groups[2]};
	}
#if DX12_TIMING_BUILD
	TracePreSkinMatchVmValues(config, vm.Context(config.iniNamespace));
#endif
}

bool ApplyPreSkinBindingPatchLocked(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CurrentComputeUavBinding &binding, const DX12ComputeUavProducer &producer,
	DX12LoadedResource *replacement, const DX12VertexLimitRaiseConfig &vlr,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const wchar_t *section, uint32_t triggerHash,
	UINT *originalVertexCountOut, UINT *overrideVertexCountOut)
{
	if (originalVertexCountOut)
		*originalVertexCountOut = 0;
	if (overrideVertexCountOut)
		*overrideVertexCountOut = 0;
	if (!device || !commandList || !replacement || !replacement->uavResource ||
		!replacement->uavCpu.ptr || !binding.hasDescriptor || !binding.tableGpuStart.ptr)
		return false;
	if (replacement->uavState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
	{
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = replacement->uavResource;
		barrier.Transition.StateBefore = replacement->uavState;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		commandList->ResourceBarrier(1, &barrier);
		replacement->uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	}
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	
	// DX12 descriptor heaps are read by the GPU at execution time, not at
	// recording time. The old VLR path patched the game's heap in place and
	// every restore trigger (next binding mutation, next dispatch, list
	// teardown) undid it before the GPU ever executed the dispatch, so the
	// replacement was invisible or frame-dependent (the twitching). Mirror
	// the compute tables into the private ring heap, patch only the mirrored
	// UAV slot, and rebind the root tables - recorded commands, ordered with
	// the dispatch on the GPU timeline exactly like the draw-SRV mirror and
	// the match_cs clone-table path.
	static thread_local std::vector<DX12PreSkinTableCopy> tlsVlrTables;
	std::vector<DX12PreSkinTableCopy> &tables = tlsVlrTables;
	CollectPreSkinTableCopies(cbvs, srvs, binding, &tables);
	if (tables.empty())
		return false;
	
	UINT totalDescriptors = 0;
	for (DX12PreSkinTableCopy &table : tables)
	{
		table.tempOffset = totalDescriptors;
		totalDescriptors += table.count;
	}
	if (!totalDescriptors)
		return false;
	
	D3D12_CPU_DESCRIPTOR_HANDLE tempCpuBase = {};
	D3D12_GPU_DESCRIPTOR_HANDLE tempGpuBase = {};
	UINT tempIncrement = 0;
	ID3D12DescriptorHeap *tempHeap = nullptr;
	if (!EnsurePreSkinDescriptorRingLocked(
			device, commandList, totalDescriptors, &tempCpuBase, &tempGpuBase, &tempIncrement,
			&tempHeap))
	{
		return false;
	}
	if (!CopyPreSkinTables(tables, tempCpuBase, tempIncrement))
		return false;
	
	const DX12PreSkinTableCopy *uavTable = FindPreSkinTableCopy(tables, binding);
	if (!uavTable)
		return false;
	D3D12_CPU_DESCRIPTOR_HANDLE uavDst = tempCpuBase;
	uavDst.ptr += static_cast<SIZE_T>(
		uavTable->tempOffset + binding.descriptorOffset) * tempIncrement;
	device->CopyDescriptorsSimple(
		1, uavDst, replacement->uavCpu,
		D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	
	// Vertex-count CBV patch: the CS loop bound can come from a game constant
	// holding the original vertex count. Patch it best-effort, matching DX11
	// VLR semantics: mods whose CS handles the raised count itself (shader
	// fixes / cs-cb commands) have no patchable constant here and must still
	// get the expanded output, so a failed probe never aborts the patch.
	std::vector<ID3D12Resource *> temporaryResources;
	UINT originalVertexCount = 0;
	UINT overrideVertexCount = 0;
	if (vlr.overrideVertexCount && binding.descriptor.structureByteStride)
	{
		originalVertexCount = static_cast<UINT>((std::min)(
			DescriptorViewSize(binding.descriptor) /
				binding.descriptor.structureByteStride,
			static_cast<UINT64>(UINT_MAX)));
		overrideVertexCount = vlr.overrideVertexCount;
	}
	if (originalVertexCount && overrideVertexCount > originalVertexCount)
	{
		for (const DX12CurrentComputeUavBinding &cbv : cbvs)
		{
			if (!cbv.hasDescriptor || cbv.rootDescriptor || cbv.descriptor.kind != "CBV")
				continue;
			const DX12PreSkinTableCopy *cbvTable = FindPreSkinTableCopy(tables, cbv);
			if (!cbvTable)
				continue;
			D3D12_CPU_DESCRIPTOR_HANDLE cbvDst = tempCpuBase;
			cbvDst.ptr += static_cast<SIZE_T>(
				cbvTable->tempOffset + cbv.descriptorOffset) * tempIncrement;
			PatchPreSkinVertexCountCbvLocked(
				device, cbv, originalVertexCount, overrideVertexCount,
				vlr.preSkinVertexCountOffsets, cbvDst,
				&temporaryResources, originalVertexCountOut, overrideVertexCountOut);
		}
	}
	
	// The binding may embed a resource freed and recreated at the same VA
	// after a scene switch; resolve the current allocation so the VA alias
	// and the restore-time copy-back target live memory.
	ID3D12Resource *originalOutputResource =
		binding.descriptor.kind == "UAV" ?
			ResolvePreSkinBindingResource(binding.descriptor) : nullptr;
	const UINT64 originalOutputByteWidth = DescriptorViewSize(binding.descriptor);
	
	ID3D12DescriptorHeap *restoreCbvSrvUavHeap = nullptr;
	ID3D12DescriptorHeap *restoreSamplerHeap = nullptr;
	DX12BindingTracker::GetCurrentDescriptorHeaps(
		commandList, &restoreCbvSrvUavHeap, &restoreSamplerHeap);
	if (restoreCbvSrvUavHeap != tempHeap)
	{
		ID3D12DescriptorHeap *heaps[2] = {tempHeap, restoreSamplerHeap};
		commandList->SetDescriptorHeaps(restoreSamplerHeap ? 2 : 1, heaps);
		SyncPreSkinDescriptorHeaps(
			commandList, runtimeState, tempHeap, restoreSamplerHeap);
	}
	DX12PreSkinReplacementState state;
	state.active = true;
	state.triggerHash = triggerHash;
	state.rootParameterIndex = binding.rootParameterIndex;
	state.originalTable = binding.tableGpuStart;
	state.originalHeap = binding.tableHeap;
	// The scratch is both the dispatch output and the IA-read vertex source:
	// there is no separate vertex twin (self-output). The restore mirrors the
	// leading span back into the game's buffer and leaves the scratch in
	// COMMON for the redirected reads.
	state.resource = replacement->uavResource;
	state.outputVertexResource = replacement->uavResource;
	state.originalOutputResource = originalOutputResource;
	state.originalOutputByteWidth = originalOutputByteWidth;
	state.byteWidth = replacement->byteWidth;
	state.stride = vlr.overrideByteStride ?
		vlr.overrideByteStride : replacement->stride;
	state.outputUavResized = true;
	state.loadedReplacement = replacement;
	state.hasActiveTextureOverride =
		state.resource && state.byteWidth && state.stride &&
		producer.hasDescriptor && section && section[0];
	if (state.hasActiveTextureOverride)
	{
		state.activeConfig.section = section;
		state.activeProducer = producer;
		state.resource->AddRef();
	}
	state.patchHeap = tempHeap;
	state.restoreCbvSrvUavHeap = restoreCbvSrvUavHeap;
	state.restoreSamplerHeap = restoreSamplerHeap;
	state.temporaryResources = temporaryResources;
	for (const DX12PreSkinTableCopy &table : tables)
	{
		D3D12_GPU_DESCRIPTOR_HANDLE gpu = tempGpuBase;
		gpu.ptr += static_cast<UINT64>(table.tempOffset) * tempIncrement;
		commandList->SetComputeRootDescriptorTable(table.root, gpu);
		SyncPreSkinComputeRootDescriptorTable(
			commandList, runtimeState, table.root, gpu);
		DX12PreSkinReplacementState::TableRestore restore;
		restore.rootParameterIndex = table.root;
		restore.originalTable = table.gpuStart;
		state.tableRestores.push_back(restore);
	}
	if (originalVertexCountOut && !*originalVertexCountOut)
		*originalVertexCountOut = originalVertexCount;
	if (overrideVertexCountOut && !*overrideVertexCountOut)
		*overrideVertexCountOut = overrideVertexCount;
	DX12PreSkinReplacementShard &replacementShard =
		PreSkinReplacementShardFor(commandList);
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&replacementShard.lock, "Lock.preSkinExclusive");
	auto existingReplacement = replacementShard.entries.find(commandList);
	if (existingReplacement != replacementShard.entries.end())
		existingReplacement->second = std::move(state);
	else {
		replacementShard.entries.emplace(commandList, std::move(state));
		InterlockedIncrement(&gHasActivePreSkinReplacement);
	}
	ReleaseSRWLockExclusive(&replacementShard.lock);
	BumpPreSkinReplacementShardMutation(&replacementShard);
	
	return true;
}


// TLS plan cache for DX12ModApplyPreSkinningUavReplacement: the full match
// outcome of the previous dispatch on this thread, re-validated against the
// live bindings before reuse.
class PreSkinMatchPlanCache
{
public:
	ID3D12GraphicsCommandList *commandList = nullptr;
	UINT64 reloadGeneration = 0;
	UINT64 bindingFingerprint = 0;
	UINT64 bindingDependencyFingerprint = 0;
	UINT64 bufferContentGeneration = 0;
	uint64_t computeShaderHash = 0;
	DX12ComputeUavProducer producer;
	DX12VertexLimitRaiseConfig vlr;
	std::wstring vlrResourceName;
	DX12CurrentComputeUavBinding hashBinding;
	DX12UavHashTextureOverrideMatch hashMatch;
	bool valid = false;
	bool hashMatched = false;
	bool explicitMatchCs = false;
	bool hasExplicitDispatch = false;
	bool vlrMatched = false;
};


bool DX12ModApplyPreSkinningUavReplacement(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	MigotoCommandVmUtils::State &vm,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs,
	const std::vector<DX12CurrentComputeUavBinding> &cbvs,
	const std::vector<DX12CurrentRootConstants> &rootConstants,
	UINT *originalVertexCount,
	UINT *overrideVertexCount,
	DX12PreSkinDispatchOverride *dispatchOverride,
	ID3D12Device *cachedDevice,
	UINT64 bindingFingerprint,
	UINT64 bindingDependencyFingerprint,
	bool *matchPhaseMiss)
{
	if (originalVertexCount)
		*originalVertexCount = 0;
	if (overrideVertexCount)
		*overrideVertexCount = 0;
	if (dispatchOverride)
		*dispatchOverride = DX12PreSkinDispatchOverride();
	if (matchPhaseMiss)
		*matchPhaseMiss = false;
	if (!commandList || !DX12ModHasActiveTextureOverrides())
		return false;

	DX12_DIAG_QPC(acquireDeviceBegin);
	ID3D12Device *device = AcquireModDeviceFast(commandList, cachedDevice);
	const bool ownsDevice = cachedDevice == nullptr;
	DX12_PROF_CPU_STAGE(
		"PreSkinRuntime",
		"apply_acquire_device",
		0,
		1,
		DX12_DIAG_ELAPSED_US(acquireDeviceBegin));
	if (!device)
		return false;

	DX12InternalReplayScope internalReplay;
	bool applied = false;
	DX12ComputeUavProducer producer = {};
	DX12VertexLimitRaiseConfig vlr = {};
	std::wstring vlrResourceName;
	DX12CurrentComputeUavBinding hashBinding = {};
	DX12UavHashTextureOverrideMatch hashMatch = {};
	bool hashMatched = false;
	bool explicitMatchCs = false;
	bool hasExplicitDispatch = false;
	bool vlrMatched = false;
	thread_local PreSkinMatchPlanCache tlsMatchPlan;
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	// The plan key deliberately uses the cross-frame stable binding
	// fingerprint plus the content-addressed descriptor value IDs, which do
	// NOT capture the descriptor-ring location. The game rewrites its ring
	// every frame, and after a scene switch the same logical bindings can be
	// re-copied at different ring positions with identical value IDs (pooled
	// buffers recreated at reused pointers/GPU VAs) - the plan then hits with
	// the OLD ring location stored when it was built. hashBinding/producer
	// are therefore re-validated against the LIVE bindings of this dispatch
	// below; a plan whose cached slot is no longer present is treated as
	// stale and re-matched from scratch.
	bool matchPlanCached = bindingFingerprint != 0 &&
						   tlsMatchPlan.valid &&
						   tlsMatchPlan.commandList == commandList &&
						   tlsMatchPlan.reloadGeneration == reloadGeneration &&
						   tlsMatchPlan.bindingFingerprint == bindingFingerprint &&
						   tlsMatchPlan.bindingDependencyFingerprint ==
							   bindingDependencyFingerprint &&
						   tlsMatchPlan.bufferContentGeneration ==
							   DX12GetIaHashContentGeneration() &&
						   tlsMatchPlan.computeShaderHash == computeShaderHash;

	DX12_DIAG_QPC(matchBegin);
	if (matchPlanCached)
	{
		producer = tlsMatchPlan.producer;
		vlr = tlsMatchPlan.vlr;
		vlrResourceName = tlsMatchPlan.vlrResourceName;
		hashBinding = tlsMatchPlan.hashBinding;
		hashMatch = tlsMatchPlan.hashMatch;
		hashMatched = tlsMatchPlan.hashMatched;
		explicitMatchCs = tlsMatchPlan.explicitMatchCs;
		hasExplicitDispatch = tlsMatchPlan.hasExplicitDispatch;
		vlrMatched = tlsMatchPlan.vlrMatched;

		// Re-select the producer UAV binding from the LIVE bindings of this
		// dispatch by the cached slot identity (root/range/descriptor offset),
		// mirroring the VLR path's binding lookup below. This keeps the
		// clone-table patch - and the output-UAV resize / active-override
		// publication that follow from it - anchored to the CURRENT ring
		// location instead of the one captured when the plan was stored. The
		// cached slot can legitimately move: the descriptor arena is rewritten
		// every frame and can relocate after a scene switch while the value
		// IDs (and therefore every fingerprint in the plan key) stay equal.
		// If the slot is missing from the live bindings, the plan is stale:
		// fall through to the full match, which also re-validates the SRV
		// input hashes against the current descriptors.
		if (hashMatched && !uavs.empty())
		{
			const DX12CurrentComputeUavBinding *liveBinding = nullptr;
			for (const DX12CurrentComputeUavBinding &uav : uavs)
			{
				if (uav.rootParameterIndex != producer.rootParameterIndex ||
				    uav.rangeIndex != producer.rangeIndex ||
				    uav.descriptorOffset != producer.descriptorOffset)
					continue;
				if (!IsPreSkinMatchCsUavCandidate(uav))
					continue;
				liveBinding = &uav;
				break;
			}
			if (liveBinding)
			{
				hashBinding = *liveBinding;
				producer.rootParameterIndex = liveBinding->rootParameterIndex;
				producer.rangeIndex = liveBinding->rangeIndex;
				producer.shaderRegister = liveBinding->shaderRegister;
				producer.registerSpace = liveBinding->registerSpace;
				producer.descriptorOffset = liveBinding->descriptorOffset;
				producer.rootDescriptor = liveBinding->rootDescriptor;
				producer.gpuVirtualAddress = liveBinding->gpuVirtualAddress;
				producer.hasDescriptor = liveBinding->hasDescriptor;
				producer.descriptor = liveBinding->descriptor;
				// Keep the plan warm with the fresh binding so the next
				// dispatch hits with an already-correct location.
				tlsMatchPlan.hashBinding = hashBinding;
				tlsMatchPlan.producer = producer;
			}
			else
			{
				matchPlanCached = false;
			}
		}
	}
	if (!matchPlanCached)
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		DX12_DIAG_QPC(matchCsBegin);
		explicitMatchCs = HasMatchCsTextureOverrideLocked(computeShaderHash);
		hashMatched = explicitMatchCs && FindPreSkinProducerByMatchCsLocked(
											 uavs, srvs, cbvs, rootConstants, computeShaderHash, &producer, &hashBinding, &hashMatch);
		DX12_PROF_CPU_STAGE(
			"PreSkinRuntime",
			hashMatched ? "match_cs_hit" : "match_cs_miss",
			0,
			static_cast<LONG64>(uavs.size() + srvs.size() + cbvs.size()),
			DX12_DIAG_ELAPSED_US(matchCsBegin));
		if (hashMatched)
			hasExplicitDispatch = HasExplicitPreSkinDispatchOverride(*hashMatch.config);
		if ((!hashMatched || !hasExplicitDispatch) && !uavs.empty())
		{
			DX12_DIAG_QPC(vlrMatchBegin);
			vlrMatched = FindPreSkinProducerLocked(uavs, computeShaderHash, &producer, &vlr) &&
						 FindReplacementResourceNameForVlrLocked(vlr, &vlrResourceName);
			DX12_PROF_CPU_STAGE(
				"PreSkinRuntime",
				vlrMatched ? "vlr_match_hit" : "vlr_match_miss",
				0,
				static_cast<LONG64>(uavs.size()),
				DX12_DIAG_ELAPSED_US(vlrMatchBegin));
		}
		ReleaseSRWLockShared(&gModLock);
		if (bindingFingerprint != 0)
		{
			tlsMatchPlan.commandList = commandList;
			tlsMatchPlan.reloadGeneration = reloadGeneration;
			tlsMatchPlan.bindingFingerprint = bindingFingerprint;
			tlsMatchPlan.bindingDependencyFingerprint =
				bindingDependencyFingerprint;
			tlsMatchPlan.bufferContentGeneration =
				DX12GetIaHashContentGeneration();
			tlsMatchPlan.computeShaderHash = computeShaderHash;
			tlsMatchPlan.producer = producer;
			tlsMatchPlan.vlr = vlr;
			tlsMatchPlan.vlrResourceName = vlrResourceName;
			tlsMatchPlan.hashBinding = hashBinding;
			tlsMatchPlan.hashMatch = hashMatch;
			tlsMatchPlan.valid = true;
			tlsMatchPlan.hashMatched = hashMatched;
			tlsMatchPlan.explicitMatchCs = explicitMatchCs;
			tlsMatchPlan.hasExplicitDispatch = hasExplicitDispatch;
			tlsMatchPlan.vlrMatched = vlrMatched;
		}
	}
	DX12_PROF_CPU_STAGE(
		"PreSkinRuntime",
		"mod_lock_match_total",
		0,
		static_cast<LONG64>(uavs.size() + srvs.size() + cbvs.size()),
		DX12_DIAG_ELAPSED_US(matchBegin));
	// A pure match-phase miss depends only on the inputs the match observes
	// (reload/sticky generation, CS hash, live SRV view hashes, live UAV
	// identities), so the caller may cache it on a geometry key. A positive
	// that later fails its descriptor patch is content-dependent and must
	// keep flowing through the full probe every time.
	if (matchPhaseMiss)
		*matchPhaseMiss = !hashMatched && !vlrMatched;

	if (hashMatched)
	{
		const auto &config = *hashMatch.config;
		if (config.nativePaletteDrawCapture) {
			CaptureNativePaletteForProducer(commandList, config, hashBinding.descriptor, srvs, reloadGeneration);
			if (ownsDevice)
				device->Release();
			return false;
		}
		if (config.nativePreSkinCommandList.empty() && config.preSkinCsSrvResources.empty() &&
			!config.nativePreSkinOutputResource.empty()) {
			RegisterTagOnlyPreSkinOutput(commandList, config, hashBinding.descriptor);
			if (!config.actions.empty())
				RunPreSkinMatchVmActions(config, vm, nullptr, reloadGeneration);
			if (ownsDevice)
				device->Release();
			return false;
		}
		// DX11 runs the matched section's command list at match time, which
		// is how per-frame flags like "$active0 = 1" reach [Key] conditions.
		// Replay the section's VM actions here so those conditions can ever
		// become true; without this the cycle key is permanently dead.
		RunPreSkinMatchVmActions(config, vm, hasExplicitDispatch ? dispatchOverride : nullptr, reloadGeneration);
		// DX11 BeforeDispatch semantics: a match_cs command list runs
		// unconditionally, so cs-tN replacements apply with or without an
		// explicit handling=skip + dispatch= override. Gating the table patch
		// on the explicit dispatch silently dropped DX11-style mods that only
		// set match_cs + cs-tN: the skinning CS kept reading the original
		// vertices while the IA side consumed the mod buffers.
		{
			if (!hashMatch.srvReplacements.empty())
			{
				DX12_DIAG_QPC(patchBegin);
				applied = ApplyPreSkinDescriptorTablePatchLocked(
					device, commandList, hashBinding, producer,
					*hashMatch.config, hashMatch.srvReplacements,
					srvs, cbvs, rootConstants,
					hashMatch.config->originalSection.empty() ? hashMatch.config->section.c_str() : hashMatch.config->originalSection.c_str(),
					hashMatch.hash, originalVertexCount, overrideVertexCount,
					bindingFingerprint, computeShaderHash);
				DX12_PROF_CPU_STAGE(
					"PreSkinRuntime",
					applied ? "descriptor_table_patch_hit" : "descriptor_table_patch_miss",
					0,
					static_cast<LONG64>(hashMatch.srvReplacements.size()),
					DX12_DIAG_ELAPSED_US(patchBegin));
			}
			if (applied)
				DX12_PROF_COUNT("PreSkinApplied");
		}
	}
	if (!applied && vlrMatched)
	{
		DX12_DIAG_QPC(activeSectionsBegin);
		const std::unordered_set<std::wstring> &activePreSkinSections =
			GetActivePreSkinSectionsSnapshot();
		DX12_PROF_CPU_STAGE(
			"PreSkinRuntime",
			"snapshot_active_sections",
			0,
			static_cast<LONG64>(activePreSkinSections.size()),
			DX12_DIAG_ELAPSED_US(activeSectionsBegin));
		DX12_DIAG_QPC(loadBegin);
		const auto replacement = EnsureLoadedResourceForPreSkin(device, vlrResourceName);
		DX12_PROF_CPU_STAGE(
			"PreSkinRuntime",
			replacement ? "vlr_load_resource_hit" : "vlr_load_resource_miss",
			0,
			1,
			DX12_DIAG_ELAPSED_US(loadBegin));
		DX12_DIAG_QPC(ensureUavBegin);
		if (replacement && EnsureResourceUavLocked(
							   device, commandList, replacement.Get(),
							   vlr.uavByteStride ? vlr.uavByteStride : vlr.overrideByteStride,
							   0, true, &activePreSkinSections))
		{
			DX12_PROF_CPU_STAGE(
				"PreSkinRuntime",
				"vlr_ensure_uav_hit",
				0,
				1,
				DX12_DIAG_ELAPSED_US(ensureUavBegin));
			DX12_DIAG_QPC(findBindingBegin);
			const DX12CurrentComputeUavBinding *binding = nullptr;
			for (const DX12CurrentComputeUavBinding &uav : uavs)
			{
				if (uav.rootParameterIndex == producer.rootParameterIndex &&
					uav.rangeIndex == producer.rangeIndex &&
					uav.descriptorOffset == producer.descriptorOffset &&
					uav.hasDescriptor && uav.tableGpuStart.ptr)
				{
					binding = &uav;
					break;
				}
			}
			DX12_PROF_CPU_STAGE(
				"PreSkinRuntime",
				binding ? "vlr_find_binding_hit" : "vlr_find_binding_miss",
				0,
				static_cast<LONG64>(uavs.size()),
				DX12_DIAG_ELAPSED_US(findBindingBegin));
			if (binding)
			{
				DX12_DIAG_QPC(bindingPatchBegin);
				applied = ApplyPreSkinBindingPatchLocked(
					device, commandList, *binding, producer, replacement.Get(),
					vlr, srvs, cbvs, vlr.section.c_str(), 0,
					originalVertexCount, overrideVertexCount);
				DX12_PROF_CPU_STAGE(
					"PreSkinRuntime",
					applied ? "vlr_binding_patch_hit" : "vlr_binding_patch_miss",
					0,
					1,
					DX12_DIAG_ELAPSED_US(bindingPatchBegin));
				if (applied)
					DX12_PROF_COUNT("PreSkinApplied");
			}
		}
		else
		{
			DX12_PROF_CPU_STAGE(
				"PreSkinRuntime",
				"vlr_ensure_uav_miss",
				0,
				1,
				DX12_DIAG_ELAPSED_US(ensureUavBegin));
		}
	}
	DX12_PROF_COUNT("PreSkinUavTest");
	if (applied)
		DX12_PROF_COUNT("PreSkinUavHit");
	DX12_DIAG_QPC(releaseDeviceBegin);
	if (ownsDevice)
		device->Release();
	DX12_PROF_CPU_STAGE(
		"PreSkinRuntime",
		"apply_release_device",
		0,
		1,
		DX12_DIAG_ELAPSED_US(releaseDeviceBegin));
	return applied;
}



void DX12ModPublishPreSkinOutputResizeEarly(ID3D12GraphicsCommandList *commandList)
{
	// Publish the VA alias before the skinning dispatch runs. Draws recorded
	// on other lists (or earlier on this list) resolve IA views while
	// recording; registering only at restore time (after the dispatch) lets
	// those draws miss the mapping and render the un-skinned original
	// buffer - shadow/body mismatch and flicker. Re-registration from the
	// restore path with equal content is a no-op that does not bump the
	// generation (see DX12ModRegisterPreSkinOutputResize).
	if (!commandList || gHasActivePreSkinReplacement == 0)
		return;
	// Snapshot the fields under the shared lock. The restore path erases this
	// entry under the exclusive lock, so dereferencing the map node after
	// release is a use-after-free the moment an erase ever runs on another
	// thread (today erases happen on the list's own recording thread, but
	// nothing enforces that here).
	ID3D12Resource *originalOutputResource = nullptr;
	ID3D12Resource *outputVertexResource = nullptr;
	UINT64 originalOutputByteWidth = 0;
	UINT64 byteWidth = 0;
	UINT stride = 0;
	bool canPublish = false;
	DX12PreSkinReplacementShard &publishShard =
		PreSkinReplacementShardFor(commandList);
	DX12_LOCK_ACQUIRE_SHARED(&publishShard.lock, "Lock.preSkinShared");
	auto it = publishShard.entries.find(commandList);
	if (it != publishShard.entries.end())
	{
		const DX12PreSkinReplacementState &state = it->second;
		canPublish = state.active && state.outputUavResized &&
					 state.resource && state.outputVertexResource && state.byteWidth &&
					 state.originalOutputResource && state.originalOutputByteWidth;
		if (canPublish)
		{
			originalOutputResource = state.originalOutputResource;
			outputVertexResource = state.outputVertexResource;
			originalOutputByteWidth = state.originalOutputByteWidth;
			byteWidth = state.byteWidth;
			stride = state.stride;
		}
	}
	ReleaseSRWLockShared(&publishShard.lock);
	if (!canPublish)
		return;
	DX12ModRegisterPreSkinOutputResize(
		commandList,
		originalOutputResource,
		outputVertexResource,
		originalOutputByteWidth,
		byteWidth,
		stride);
}

// Command-list-local negative cache entry for the restore probe below: while
// no mutation has happened on THIS list's shard, "this list has no pending
// restore" cannot change. Recording is single-threaded per command list, so
// a thread-local entry keyed by the list pointer plus its shard's mutation
// generation is exact; inserts/erases on other shards no longer invalidate
// it (a pre-skin apply on one list used to force every other recording
// thread back onto the global exclusive lock on its next draw). This keeps
// the per-draw cost at two loads instead of an SRW lock + unordered_map
// lookup on every draw/dispatch/binding mutation while any pre-skin
// replacement is pending anywhere in the process.
class DX12PreSkinTlsNoPendingRestore
{
public:
	ID3D12GraphicsCommandList *commandList = nullptr;
	UINT64 generation = 0;
};


void DX12ModRestorePreSkinningUavReplacement(ID3D12GraphicsCommandList *commandList)
{
	// Plain volatile probe, see DX12ModIsPreSkinReplacementReusable for the
	// ordering argument. The map lookup below is still lock-protected.
	if (!commandList || gHasActivePreSkinReplacement == 0)
		return;

	thread_local DX12PreSkinTlsNoPendingRestore tlsNoPendingRestore;
	DX12PreSkinReplacementShard &restoreShard =
		PreSkinReplacementShardFor(commandList);
	const UINT64 mutationGeneration =
		restoreShard.mutationGeneration.load(std::memory_order_acquire);
	if (tlsNoPendingRestore.commandList == commandList &&
		tlsNoPendingRestore.generation == mutationGeneration)
		return;

	DX12InternalReplayScope internalReplay;
	DX12PreSkinReplacementState state = {};
	bool found = false;
	bool erased = false;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&restoreShard.lock, "Lock.preSkinExclusive");
	auto it = restoreShard.entries.find(commandList);
	if (it != restoreShard.entries.end())
	{
		state = std::move(it->second);
		restoreShard.entries.erase(it);
		found = state.active;
		erased = true;
		InterlockedDecrement(&gHasActivePreSkinReplacement);
	}
	ReleaseSRWLockExclusive(&restoreShard.lock);
	// Only bump the generation when the map actually changed. This lookup
	// runs on every draw/dispatch of every command list while any pre-skin
	// replacement is pending; an unconditional bump would invalidate the
	// TLS negative cache of every other list on this shard on each call,
	// forcing them back onto the lock plus a map lookup for no reason. Same
	// conditional-bump pattern as DX12ModClearPreSkinOutputResizeMap.
	if (erased)
		BumpPreSkinReplacementShardMutation(&restoreShard);

	// Re-read the generation after the mutation so the negative entry stays
	// valid for exactly the state we just observed.
	tlsNoPendingRestore.commandList = commandList;
	tlsNoPendingRestore.generation =
		restoreShard.mutationGeneration.load(std::memory_order_relaxed);

	if (!found)
		return;
	DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);

// Self-output (VLR scratch): the dispatch wrote directly into the buffer
// the draws will read through the VA alias, so there is no vertex-twin
// copy. Mirror the leading original-capacity span back into the game's
// original buffer so a missed redirect degrades to un-skinned original
// vertices instead of garbage, then leave the scratch in COMMON for the
// redirected IA reads; the next patch transitions it back to UAV.
if (state.outputUavResized && state.resource &&
state.outputVertexResource && state.byteWidth &&
state.outputVertexResource == state.resource)
{
const bool copyBackOriginal =
state.originalOutputResource && state.originalOutputByteWidth != 0;
if (copyBackOriginal)
{
D3D12_RESOURCE_BARRIER beforeCopy[2] = {};
beforeCopy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
beforeCopy[0].Transition.pResource = state.resource;
beforeCopy[0].Transition.StateBefore =
D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
beforeCopy[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
beforeCopy[0].Transition.Subresource =
D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
beforeCopy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
beforeCopy[1].Transition.pResource = state.originalOutputResource;
beforeCopy[1].Transition.StateBefore =
D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
beforeCopy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
beforeCopy[1].Transition.Subresource =
D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
commandList->ResourceBarrier(2, beforeCopy);
commandList->CopyBufferRegion(
state.originalOutputResource, 0, state.resource, 0,
(std::min)(state.originalOutputByteWidth, state.byteWidth));
D3D12_RESOURCE_BARRIER afterCopy[2] = {};
afterCopy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
afterCopy[0].Transition.pResource = state.resource;
afterCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
afterCopy[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
afterCopy[0].Transition.Subresource =
D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
afterCopy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
afterCopy[1].Transition.pResource = state.originalOutputResource;
afterCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
afterCopy[1].Transition.StateAfter =
D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
afterCopy[1].Transition.Subresource =
D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
commandList->ResourceBarrier(2, afterCopy);
}
else
{
D3D12_RESOURCE_BARRIER toCommon = {};
toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
toCommon.Transition.pResource = state.resource;
toCommon.Transition.StateBefore =
D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
toCommon.Transition.Subresource =
D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
commandList->ResourceBarrier(1, &toCommon);
}
if (state.loadedReplacement)
state.loadedReplacement->uavState = D3D12_RESOURCE_STATE_COMMON;
DX12ModRegisterPreSkinOutputResize(
commandList,
state.originalOutputResource,
state.outputVertexResource,
state.originalOutputByteWidth,
state.byteWidth,
state.stride);
}

// Keep compute writes and IA reads on separate resources. The copy is ordered
// after dispatch on this producer command list, while later draw lists only
// ever see a COMMON buffer eligible for independent read promotion.
if (state.outputUavResized && state.resource &&
state.outputVertexResource && state.byteWidth &&
state.outputVertexResource != state.resource)
{		// Restore the game invariant on the original output buffer too. The
		// dispatch wrote the resized UAV instead, so the original still holds
		// stale bytes; any consumer whose IA view misses the VA-alias redirect
		// (another command list, or recording after Present cleared the publish
		// map) then reads garbage vertices and explodes into full-screen
		// triangles. Copy the leading original-capacity span back so a missed
		// redirect degrades to un-skinned original vertices instead. The game
		// left this buffer in UNORDERED_ACCESS for the dispatch, and this
		// restore runs before its next command, so transitioning from and back
		// to UAV keeps the game's own barrier bookkeeping intact.
		const bool copyBackOriginal =
			state.originalOutputResource && state.originalOutputByteWidth != 0;
		D3D12_RESOURCE_BARRIER beforeCopy[3] = {};
		beforeCopy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		beforeCopy[0].Transition.pResource = state.resource;
		beforeCopy[0].Transition.StateBefore =
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		beforeCopy[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		beforeCopy[0].Transition.Subresource =
			D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		beforeCopy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		beforeCopy[1].Transition.pResource = state.outputVertexResource;
		beforeCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
		beforeCopy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
		beforeCopy[1].Transition.Subresource =
			D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		UINT beforeCopyCount = 2;
		if (copyBackOriginal)
		{
			beforeCopy[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			beforeCopy[2].Transition.pResource = state.originalOutputResource;
			beforeCopy[2].Transition.StateBefore =
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			beforeCopy[2].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
			beforeCopy[2].Transition.Subresource =
				D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			beforeCopyCount = 3;
		}
		commandList->ResourceBarrier(beforeCopyCount, beforeCopy);
		commandList->CopyBufferRegion(
			state.outputVertexResource, 0, state.resource, 0, state.byteWidth);
		if (copyBackOriginal)
			commandList->CopyBufferRegion(
				state.originalOutputResource, 0, state.resource, 0,
				(std::min)(state.originalOutputByteWidth, state.byteWidth));

		D3D12_RESOURCE_BARRIER afterCopy[3] = {};
		afterCopy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		afterCopy[0].Transition.pResource = state.resource;
		afterCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		afterCopy[0].Transition.StateAfter =
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		afterCopy[0].Transition.Subresource =
			D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		afterCopy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		afterCopy[1].Transition.pResource = state.outputVertexResource;
		afterCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		afterCopy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
		afterCopy[1].Transition.Subresource =
			D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		UINT afterCopyCount = 2;
		if (copyBackOriginal)
		{
			afterCopy[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			afterCopy[2].Transition.pResource = state.originalOutputResource;
			afterCopy[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
			afterCopy[2].Transition.StateAfter =
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			afterCopy[2].Transition.Subresource =
				D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			afterCopyCount = 3;
		}
		commandList->ResourceBarrier(afterCopyCount, afterCopy);

		DX12ModRegisterPreSkinOutputResize(
			commandList,
			state.originalOutputResource,
			state.outputVertexResource,
			state.originalOutputByteWidth,
			state.byteWidth,
			state.stride);
	}

	if (state.patchHeap)
	{
		ID3D12DescriptorHeap *restoreCbvSrvUavHeap =
			state.restoreCbvSrvUavHeap ? state.restoreCbvSrvUavHeap : state.originalHeap;
		ID3D12DescriptorHeap *heaps[2] = {};
		UINT heapCount = 0;
		if (restoreCbvSrvUavHeap)
			heaps[heapCount++] = restoreCbvSrvUavHeap;
		if (state.restoreSamplerHeap)
			heaps[heapCount++] = state.restoreSamplerHeap;
		commandList->SetDescriptorHeaps(heapCount, heapCount ? heaps : nullptr);
		if (runtimeState)
		{
			DX12CommandListRuntime::SetDescriptorHeaps(
				runtimeState, restoreCbvSrvUavHeap, state.restoreSamplerHeap);
		}
		else
		{
			DX12CommandListRuntime::SetDescriptorHeaps(
				commandList, restoreCbvSrvUavHeap, state.restoreSamplerHeap);
		}
		DX12BindingTracker::SetDescriptorHeaps(
			commandList, heapCount, heapCount ? heaps : nullptr);
		for (const auto &restore : state.tableRestores)
		{
			commandList->SetComputeRootDescriptorTable(
				restore.rootParameterIndex, restore.originalTable);
			if (runtimeState)
			{
				DX12CommandListRuntime::RememberRootDescriptorTable(
					runtimeState, false, restore.rootParameterIndex,
					restore.originalTable);
			}
			else
			{
				DX12CommandListRuntime::RememberRootDescriptorTable(
					commandList, false, restore.rootParameterIndex,
					restore.originalTable);
			}
			DX12BindingTracker::SetComputeRootDescriptorTable(
				commandList, restore.rootParameterIndex, restore.originalTable);
		}
		state.patchHeap = nullptr;
	}
	for (ID3D12Resource *resource : state.temporaryResources)
	{
		if (resource)
			RetirePreSkinResourceForCommandList(commandList, resource);
	}
	state.temporaryResources.clear();

	if (state.hasActiveTextureOverride && state.resource)
	{
		std::vector<ID3D12Resource *> releasePreSkinResources;
		DX12ActivePreSkinTextureOverride active = {};
		active.config = state.activeConfig;
		active.producer = state.activeProducer;
		active.outputResource = state.resource;
		active.outputByteWidth = state.byteWidth;
		active.outputStride = state.stride;
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinLock, "Lock.preSkinExclusive");
		StoreActivePreSkinTextureOverrideLocked(
			active.config.section, active, &releasePreSkinResources);
		ReleaseSRWLockExclusive(&gPreSkinLock);
		state.resource = nullptr;
		ReleaseMovedPreSkinResources(&releasePreSkinResources);
	}

}


void DX12ModForgetPreSkinReplacementForCommandList(
	ID3D12GraphicsCommandList *commandList)
{
	ForgetNativePaletteList(commandList);
	// Teardown half of the lazy restore: DX12ModRestorePreSkinningUavReplacement
	// only runs on the next dispatch/draw/binding mutation on the same list,
	// so a list that is destroyed or reset while a replacement is still
	// pending would otherwise keep the entry (and every reference it owns)
	// forever, pin gHasActivePreSkinReplacement at 1, and let a recycled list
	// pointer "restore" state belonging to the dead list (ABA). Reset also
	// makes the pending state meaningless: it refers to a recording session
	// and descriptor-heap bindings that no longer exist. This performs the
	// quiet half of the restore only: undo CPU-side descriptor patches and
	// release owned references, recording no GPU commands on the list.
	// Plain volatile probe, see DX12ModIsPreSkinReplacementReusable.
	if (!commandList || gHasActivePreSkinReplacement == 0)
		return;

	DX12PreSkinReplacementState state = {};
	bool erased = false;
	DX12PreSkinReplacementShard &forgetShard =
		PreSkinReplacementShardFor(commandList);
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&forgetShard.lock, "Lock.preSkinExclusive");
	auto it = forgetShard.entries.find(commandList);
	if (it != forgetShard.entries.end())
	{
		state = std::move(it->second);
		forgetShard.entries.erase(it);
		erased = true;
		InterlockedDecrement(&gHasActivePreSkinReplacement);
	}
	ReleaseSRWLockExclusive(&forgetShard.lock);
	if (!erased)
		return;
	// The shard map changed, so other lists' TLS negative caches on this
	// shard must re-check (same conditional-bump contract as the restore path).
	BumpPreSkinReplacementShardMutation(&forgetShard);

	// Retire through the global bucket rather than this list's: nothing is
	// recorded onto the list anymore, so the next submission fence (or the
	// present-count fallback) is a safe release point, and a dead list's
	// per-identity bucket would never be consumed by NotifySubmitted.
	for (ID3D12Resource *resource : state.temporaryResources)
	{
		if (resource)
			RetirePreSkinResource(resource);
	}
	state.temporaryResources.clear();

	// The active-override AddRef normally transfers to the override store
	// during restore; here nothing consumes it, so drop it.
	if (state.hasActiveTextureOverride && state.resource)
		state.resource->Release();
}



bool DX12ModNeedsPreSkinningUavProbe()
{
	return (DX12ModGetHotPathFlags() &
			DX12_MOD_HOT_PRE_SKIN_PROBE) != 0;
}


// Returns true when pre-skin binding tracking is actively needed.
// Automatically disables after kPreSkinBindingIdleMax consecutive frames
// with zero active overrides, saving ~1500+ lock acquisitions per frame.
// Note: idle counter is reset when a matching pre-skin CS dispatch is probed.
bool DX12ModNeedsPreSkinningBindingTracking()
{
	return (DX12ModGetHotPathFlags() &
			DX12_MOD_HOT_PRE_SKIN_BINDING_TRACK) != 0;
}


// TLS verdict cache entry for the CS-hash probe below: the configured CS
// hash set only changes on mod reload, so the dispatch hot path does not
// take the global mod lock on every dispatch (this predicate is consulted
// 2-3 times per dispatch and the game rotates through a small CS set).
class DX12PreSkinTlsProbeCsCacheEntry
{
public:
	uint64_t hash = 0;
	bool result = false;
	bool valid = false;
};


bool DX12ModShouldProbePreSkinningForCs(uint64_t computeShaderHash)
{
	if (gHasTextureOverrides == 0 ||
		gHasShaderTriggeredTextureOverrides == 0 ||
		gHasPreSkinTextureOverrideCandidates == 0)
		return false;

	thread_local std::array<DX12PreSkinTlsProbeCsCacheEntry, 32> tlsProbeCsCache;
	static thread_local UINT64 tlsProbeCsReloadGeneration = 0;
	const UINT64 reloadGeneration = DX12ModGetReloadGenerationFast();
	if (reloadGeneration != tlsProbeCsReloadGeneration)
	{
		tlsProbeCsCache = {};
		tlsProbeCsReloadGeneration = reloadGeneration;
	}
	const UINT slotMask =
		static_cast<UINT>(tlsProbeCsCache.size()) - 1;
	const UINT slot = static_cast<UINT>(computeShaderHash ^
										(computeShaderHash >> 32)) &
					  slotMask;
	DX12PreSkinTlsProbeCsCacheEntry &tlsEntry = tlsProbeCsCache[slot];
	if (tlsEntry.valid && tlsEntry.hash == computeShaderHash) {
		if (tlsEntry.result && gPreSkinBindingIdleFrames != 0)
			InterlockedExchange(&gPreSkinBindingIdleFrames, 0);
		return tlsEntry.result;
	}

	bool shouldProbe = false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (gHasPreSkinVlrWithoutMatchCs)
	{
		shouldProbe = true;
	}
	else if (computeShaderHash)
	{
		shouldProbe = gPreSkinMatchCsHashes.find(computeShaderHash) !=
					  gPreSkinMatchCsHashes.end();
	}
	ReleaseSRWLockShared(&gModLock);
	tlsEntry.valid = true;
	tlsEntry.hash = computeShaderHash;
	tlsEntry.result = shouldProbe;
	// Reset binding tracking idle counter: as long as a matching CS dispatch
	// runs, keep binding tracking active so the probe can access bindings.
	if (shouldProbe)
		InterlockedExchange(&gPreSkinBindingIdleFrames, 0);
	DX12_PROF_COUNT("PreSkinCsTest");
	return shouldProbe;
}


bool DX12ModShouldTrackPreSkinBindingsForCs(uint64_t computeShaderHash)
{
	return DX12ModShouldProbePreSkinningForCs(computeShaderHash);
}


void UpdatePreSkinningUavMatchCacheLocked(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 computeBindingSerial,
	UINT64 bindingDependencyFingerprint,
	bool matched,
	const DX12PreSkinDispatchOverride *dispatchOverride)
{
	UINT64 cacheKey = MakePreSkinUavMatchCacheKey(
		commandList, computeShaderHash, computeBindingSerial,
		bindingDependencyFingerprint);
	auto existing = gPreSkinUavMatchCache.find(cacheKey);
	if (existing == gPreSkinUavMatchCache.end()) {
		// New keys replace the oldest insertion once the cache is full.
		size_t &nextSlot = gPreSkinUavMatchCacheNextSlot;
		if (gPreSkinUavMatchCache.size() == MaxPreSkinUavMatchCacheEntries)
			gPreSkinUavMatchCache.erase(gPreSkinUavMatchCacheOrder[nextSlot]);
		existing = gPreSkinUavMatchCache.try_emplace(cacheKey).first;
		gPreSkinUavMatchCacheOrder[nextSlot] = cacheKey;
		nextSlot = (nextSlot + 1) % gPreSkinUavMatchCacheOrder.size();
	}
	DX12PreSkinUavMatchCacheEntry &entry = existing->second;
	entry.computeShaderHash = computeShaderHash;
	entry.computeBindingSerial = computeBindingSerial;
	entry.valid = true;
	entry.matched = matched;
	if (dispatchOverride)
		entry.dispatchOverride = *dispatchOverride;
}


void DX12ModStoreCachedPreSkinningUavMatch(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 computeBindingSerial,
	UINT64 bindingDependencyFingerprint,
	bool matched,
	const DX12PreSkinDispatchOverride *dispatchOverride)
{
	if (!commandList || !computeShaderHash || computeBindingSerial == 0)
		return;

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinUavMatchCacheLock, "Lock.uavMatchCacheExclusive");
	UpdatePreSkinningUavMatchCacheLocked(
		commandList, computeShaderHash, computeBindingSerial,
		bindingDependencyFingerprint, matched, dispatchOverride);
	ReleaseSRWLockExclusive(&gPreSkinUavMatchCacheLock);
}


bool DX12ModGetCachedPreSkinProbeResult(
	ID3D12GraphicsCommandList *commandList,
	uint64_t computeShaderHash,
	UINT64 bindingHash,
	UINT64 bindingDependencyFingerprint,
	DX12PreSkinProbeCacheEntry *result)
{
	if (!result || !commandList || !computeShaderHash || bindingHash == 0)
		return false;

	UINT64 cacheKey = MakePreSkinUavMatchCacheKey(
		commandList, computeShaderHash, bindingHash,
		bindingDependencyFingerprint);
	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinUavMatchCacheLock, "Lock.uavMatchCacheShared");
	auto cached = gPreSkinUavMatchCache.find(cacheKey);
	if (cached != gPreSkinUavMatchCache.end() &&
		cached->second.valid)
	{
		result->applied = cached->second.matched;
		result->dispatchOverride = cached->second.dispatchOverride;
		ReleaseSRWLockShared(&gPreSkinUavMatchCacheLock);
		return true;
	}
	ReleaseSRWLockShared(&gPreSkinUavMatchCacheLock);
	return false;
}


// ---------------------------------------------------------------------------
// Geometry-keyed negative match verdict cache.
//
// The match phase (fresh match_cs SRV view-hash compare, sticky probe, VLR
// producer scan) is a pure function of the reload generation, the CS hash,
// the live SRV view hashes and the live UAV identities. The legacy verdict
// caches additionally key on descriptor-ring generations and the global
// buffer-content generation, which the game invalidates with every
// descriptor rewrite / buffer copy, so they can never hit across frames.
// Keying strictly on the inputs the match observes lets the repeated
// non-matching dispatches (every non-modded character sharing the skinning
// CS) skip the fingerprint build, the legacy lookups and the apply/store
// round trip. The sticky probe is the only match input not folded into the
// key, so callers must gate a hit on MayMatchPreSkinStickyMatch returning
// false. Only match-phase misses are stored; a positive that fails its
// descriptor patch is content-dependent and always re-probed.
// ---------------------------------------------------------------------------
static SRWLOCK gPreSkinNegativeMatchLock = SRWLOCK_INIT;
static std::unordered_set<uint64_t> gPreSkinNegativeMatchKeys;
static constexpr size_t kPreSkinNegativeMatchMaxKeys = 4096;

uint64_t DX12ModMakePreSkinNegativeMatchKey(
	uint64_t computeShaderHash,
	const std::vector<DX12CurrentComputeUavBinding> &uavs,
	const std::vector<DX12CurrentComputeUavBinding> &srvs)
{
	if (!computeShaderHash)
		return 0;
	static thread_local std::vector<uint64_t> srvHashes;
	srvHashes.clear();
	if (srvHashes.capacity() < srvs.size())
		srvHashes.reserve(srvs.size());
	// Exactly the fresh-match inputs: FindComputeSrvByRegister only considers
	// buffer SRVs at a shader register and only compares the view-geometry
	// hash, so nothing else may enter the key (volatile extras - source
	// offset, ring location - would just fragment it). Sorted so table
	// iteration order cannot fragment the key.
	for (const DX12CurrentComputeUavBinding &srv : srvs) {
		if (!srv.hasDescriptor || srv.descriptor.kind != "SRV" ||
			srv.descriptor.viewDimension != D3D12_SRV_DIMENSION_BUFFER)
			continue;
		uint64_t bindingHash = 0x517cc1b727220a95ull;
		bindingHash = HashCombine64(bindingHash, srv.shaderRegister);
		bindingHash = HashCombine64(bindingHash, HashComputeBufferBinding(srv));
		srvHashes.push_back(bindingHash);
	}
	std::sort(srvHashes.begin(), srvHashes.end());
	uint64_t key = 0x6a09e667f3bcc909ull;
	key = HashCombine64(key, DX12ModGetReloadGenerationFast());
	key = HashCombine64(key, computeShaderHash);
	key = HashCombine64(key, srvHashes.size());
	for (uint64_t bindingHash : srvHashes)
		key = HashCombine64(key, bindingHash);
	// UAV identity: the sticky key fields plus the candidacy bits the match
	// and VLR scans read. Ring addresses only contribute their zero-ness;
	// HashComputeBufferBinding covers the view shape.
	for (const DX12CurrentComputeUavBinding &uav : uavs) {
		key = HashCombine64(key, uav.rootParameterIndex);
		key = HashCombine64(key, uav.rangeIndex);
		key = HashCombine64(key, uav.shaderRegister);
		key = HashCombine64(key, uav.registerSpace);
		key = HashCombine64(key, uav.descriptorOffset);
		key = HashCombine64(key, uav.rootDescriptor ? 1 : 0);
		key = HashCombine64(key, uav.hasDescriptor ? 1 : 0);
		key = HashCombine64(key, HashComputeBufferBinding(uav));
		key = HashCombine64(key, uav.descriptorIncrement ? 1 : 0);
		key = HashCombine64(key, uav.tableCpuStart ? 1 : 0);
		key = HashCombine64(key, uav.tableGpuStart.ptr ? 1 : 0);
		key = HashCombine64(key,
			reinterpret_cast<uintptr_t>(uav.descriptor.resource));
	}
	if (!key)
		key = 1;
	return key;
}

bool DX12ModTestPreSkinNegativeMatch(uint64_t key)
{
	if (!key)
		return false;
	AcquireSRWLockShared(&gPreSkinNegativeMatchLock);
	const bool found =
		gPreSkinNegativeMatchKeys.find(key) != gPreSkinNegativeMatchKeys.end();
	ReleaseSRWLockShared(&gPreSkinNegativeMatchLock);
	return found;
}

void DX12ModStorePreSkinNegativeMatch(uint64_t key)
{
	if (!key)
		return;
	AcquireSRWLockExclusive(&gPreSkinNegativeMatchLock);
	// Stale entries are unreachable anyway (the key carries the reload and
	// sticky generations), so a full cache simply starts over.
	if (gPreSkinNegativeMatchKeys.size() >= kPreSkinNegativeMatchMaxKeys &&
		gPreSkinNegativeMatchKeys.find(key) == gPreSkinNegativeMatchKeys.end())
		gPreSkinNegativeMatchKeys.clear();
	gPreSkinNegativeMatchKeys.insert(key);
	ReleaseSRWLockExclusive(&gPreSkinNegativeMatchLock);
}


// Returns true when every candidate has been loaded. The preload used to run
// to completion in a single Present (synchronous file I/O + resource creation
// for every mod buffer at once), which froze the first frame for seconds with
// a large mod. Loading is now spread over several frames, kPreloadBatchSize
// resources at a time; the caller invokes this once per frame until it
// returns true.
bool PreloadPreSkinReplacementResources(ID3D12Device *device)
{
	if (!device)
		return true;
	static constexpr size_t kPreloadBatchSize = 32;
	// Collect every buffer-like mod resource under the shared mod lock
	// (stable within a reload generation), then load each once outside the
	// lock. This covers preSkinCsSrvResources, vertexBufferResources, VLR
	// candidates and any other lazy EnsureLoadedResource* path, and moves the
	// first-match synchronous file I/O + resource creation off the
	// command-recording thread to the frame boundary, spread across frames.
	std::vector<std::wstring> names;
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		names.reserve(gModResources.size());
		for (const auto &entry : gModResources)
		{
			const auto &config = entry.second;
			if ((!config.filename.empty() || !config.data.empty() ||
			     (config.hasByteWidth && config.byteWidth) ||
			     (config.hasArraySize && config.arraySize)) &&
			    ResourceConfigLooksLikeBuffer(config))
				names.push_back(entry.first);
		}
		ReleaseSRWLockShared(&gModLock);
	}
	std::sort(names.begin(), names.end());
	names.erase(std::unique(names.begin(), names.end()), names.end());

	// Progress state is reset when the reload generation changes (the caller
	// only invokes this for a new generation, but keep the guard here so a
	// re-entrant call after reload cannot resume stale offsets).
	static UINT64 sPreloadGeneration = 0;
	static size_t sPreloadNextIndex = 0;
	const UINT64 generation = DX12ModGetReloadGenerationFast();
	if (sPreloadGeneration != generation) {
		sPreloadGeneration = generation;
		sPreloadNextIndex = 0;
	}

	const size_t end = (std::min)(
		names.size(), sPreloadNextIndex + kPreloadBatchSize);
	for (; sPreloadNextIndex < end; ++sPreloadNextIndex)
	{
		const std::wstring &name = names[sPreloadNextIndex];
		const auto resource = EnsureLoadedResourceForPreSkin(device, name);
		if (resource && resource->resource && resource->stride &&
			resource->byteWidth)
			EnsureResourceSrvLocked(
				device, resource.Get(), resource->stride, resource->byteWidth);
	}
	return sPreloadNextIndex >= names.size();
}


// (byteWidth, stride) pair offered by a configured pre-skin texture override,
// used by the preload pass below to size the output-resize cache.
struct PreSkinOutputResizeCandidate
{
	UINT64 byteWidth = 0;
	UINT stride = 0;
};


bool PreloadPreSkinOutputResizeCache(ID3D12Device *device)
{
	if (!device || gHasPreSkinTextureOverrideCandidates == 0)
		return false;

	std::vector<PreSkinOutputResizeCandidate> candidates;
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		candidates.reserve(gPreSkinTextureOverrides.size() * 2);
		for (const DX12PreSkinTextureOverrideCandidate &overrideCandidate :
				gPreSkinTextureOverrides)
		{
			const Bunny::TextureOverrideConfig *config = overrideCandidate.config.get();
			if (!config || !IsComputePreSkinTextureOverride(*config))
				continue;
			for (const auto &entry : config->preSkinCsSrvResources)
			{
				auto loaded = gLoadedResources.find(entry.second);
				if (loaded == gLoadedResources.end() || loaded->second.failed ||
				    !loaded->second.resource || !loaded->second.byteWidth ||
				    !loaded->second.stride)
					continue;
				candidates.push_back({
					loaded->second.byteWidth,
					loaded->second.stride});
			}
		}
		ReleaseSRWLockShared(&gModLock);
	}
	if (candidates.empty())
		return false;

	std::sort(candidates.begin(), candidates.end(),
		[](const PreSkinOutputResizeCandidate &a,
		   const PreSkinOutputResizeCandidate &b) {
			if (a.byteWidth != b.byteWidth)
				return a.byteWidth < b.byteWidth;
			return a.stride < b.stride;
		});
	candidates.erase(
		std::unique(candidates.begin(), candidates.end(),
			[](const PreSkinOutputResizeCandidate &a,
			   const PreSkinOutputResizeCandidate &b) {
				return a.byteWidth == b.byteWidth && a.stride == b.stride;
			}),
		candidates.end());

	std::vector<DX12ResourceSummary> resources;
	DX12GetRetainedTrackedResourceSnapshot(&resources);
	bool madeProgress = false;
	// Cap the synchronous GPU resource creation per frame: the previous
	// implementation created every missing entry in a single Present, which
	// froze the frame boundary for milliseconds at a time while the preload
	// warmed up.
	static constexpr UINT kPreloadMaxCreatePerFrame = 8;
	UINT createdThisFrame = 0;
	for (const DX12ResourceSummary &resourceSummary : resources)
	{
		if (createdThisFrame >= kPreloadMaxCreatePerFrame)
			break;
		if (!resourceSummary.resource || !resourceSummary.hasResourceDesc ||
			resourceSummary.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
			(resourceSummary.resourceDesc.Flags &
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
			continue;

		for (const PreSkinOutputResizeCandidate &candidate : candidates)
		{
			if (!candidate.stride ||
				resourceSummary.resourceDesc.Width >= candidate.byteWidth ||
				resourceSummary.resourceDesc.Width + candidate.stride <
					candidate.byteWidth)
				continue;
			const UINT64 elementCount64 = candidate.byteWidth / candidate.stride;
			if (elementCount64 == 0 ||
				elementCount64 > static_cast<UINT64>(UINT_MAX))
				continue;

			ID3D12Resource *resizedUav = nullptr;
			ID3D12Resource *resizedVertex = nullptr;
			ID3D12DescriptorHeap *resizedHeap = nullptr;
			D3D12_CPU_DESCRIPTOR_HANDLE resizedCpu = {};
			bool cacheHit = false;
			if (!AcquirePreSkinOutputResizeCacheEntry(
					device, nullptr, resourceSummary.resource,
					candidate.byteWidth, candidate.stride,
					static_cast<UINT>(elementCount64),
					0, // no producer view info at preload time
					&resizedUav, &resizedVertex, &resizedHeap, &resizedCpu,
					&cacheHit, nullptr,
					false))
				continue;

			DX12ModRegisterPreSkinOutputResize(
				nullptr, resourceSummary.resource, resizedVertex,
				resourceSummary.resourceDesc.Width,
				candidate.byteWidth, candidate.stride);
			if (!cacheHit) {
				madeProgress = true;
				++createdThisFrame;
			}
			if (resizedUav)
				resizedUav->Release();
			if (resizedVertex)
				resizedVertex->Release();
			if (resizedHeap)
				resizedHeap->Release();
			break;
		}
		if (createdThisFrame >= kPreloadMaxCreatePerFrame)
			break;
	}
	DX12ReleaseTrackedResourceSnapshot(&resources);
	return madeProgress;
}


void BumpPreSkinOutputResizeGeneration()
{
	UINT64 current = gPreSkinOutputResizeGeneration.load(std::memory_order_relaxed);
	for (;;) {
		UINT64 next = current == UINT64_MAX ? 1 : current + 1;
		if (gPreSkinOutputResizeGeneration.compare_exchange_weak(
				current,
				next,
				std::memory_order_release,
				std::memory_order_relaxed))
			return;
	}
}


IUnknown *PreSkinOutputResizeCommandListIdentity(
	ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return nullptr;
	IUnknown *identity = DX12CommandListRuntime::GetCommandListIdentity(commandList);
	return identity ? identity : commandList;
}


ID3D12Resource *StorePreSkinOutputResizeEntryLocked(
	DX12PreSkinOutputResizeEntryMap *entries,
	const DX12PreSkinOutputResizeEntry &entry)
{
	if (!entries || !entry.originalGpuVa || !entry.resizedResource)
		return nullptr;
	ID3D12Resource *oldResource = nullptr;
	auto oldIt = entries->find(entry.originalGpuVa);
	if (oldIt != entries->end())
		oldResource = oldIt->second.resizedResource;
	entry.resizedResource->AddRef();
	(*entries)[entry.originalGpuVa] = entry;
	return oldResource;
}


// Steady-state baseline of cache-backed output resize mappings (guarded by
// gPreSkinOutputResizeLock). Present still clears gPreSkinOutputResizeMap for
// frame-local isolation, while this baseline prevents redundant per-frame
// gPreSkinOutputResizeGeneration bumps when the cache already covers the exact
// same (originalResource, originalGpuVa -> resizedGpuVa, widths, stride) entry.
struct DX12PreSkinOutputResizeBaselineEntry
{
	const ID3D12Resource *originalResource = nullptr; // identity only, not retained
	UINT64 resizedGpuVa = 0;
	UINT64 originalByteWidth = 0;
	UINT64 resizedByteWidth = 0;
	UINT stride = 0;
	uint64_t producerTag = 0;
};
static std::unordered_map<UINT64, DX12PreSkinOutputResizeBaselineEntry>
	gPreSkinOutputResizePublishedBaseline;
static std::atomic<bool> gHasPreSkinOutputResizeBaseline{false};

static bool IsPreSkinOutputResizeCoveredByCacheRange(
	UINT64 originalGpuVa, UINT64 originalByteWidth)
{
	if (!originalGpuVa ||
		std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasPreSkinOutputResizeCacheRangesFast))
			.load(std::memory_order_acquire) == 0)
		return false;
	const UINT64 requiredSpan = originalByteWidth ? originalByteWidth : 1;
	bool covered = false;
	DX12_LOCK_ACQUIRE_SHARED(
		&gPreSkinOutputResizeCacheRangeLock, "Lock.outputResizeCacheRange");
	for (const DX12PreSkinOutputResizeCacheRange &range : gPreSkinOutputResizeCacheRanges) {
		if (originalGpuVa >= range.gpuVirtualAddress &&
			originalGpuVa - range.gpuVirtualAddress <= range.width &&
			requiredSpan <= range.width - (originalGpuVa - range.gpuVirtualAddress)) {
			covered = true;
			break;
		}
	}
	ReleaseSRWLockShared(&gPreSkinOutputResizeCacheRangeLock);
	return covered;
}

static bool MatchesPreSkinOutputResizeBaselineLocked(
	const DX12PreSkinOutputResizeEntry &entry,
	const ID3D12Resource *originalResource = nullptr)
{
	auto it = gPreSkinOutputResizePublishedBaseline.find(entry.originalGpuVa);
	if (it == gPreSkinOutputResizePublishedBaseline.end())
		return false;
	const auto &b = it->second;
	if (originalResource && b.originalResource != originalResource)
		return false;
	return b.resizedGpuVa == entry.resizedGpuVa &&
		b.originalByteWidth == entry.originalByteWidth &&
		b.resizedByteWidth == entry.resizedByteWidth &&
		b.stride == entry.stride &&
		b.producerTag == entry.producerTag;
}

static void ClearPreSkinOutputResizeBaselineAndBump()
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeLock, "Lock.outputResizeExclusive");
	const bool hadBaseline = !gPreSkinOutputResizePublishedBaseline.empty();
	gPreSkinOutputResizePublishedBaseline.clear();
	gHasPreSkinOutputResizeBaseline.store(false, std::memory_order_release);
	if (hadBaseline)
		BumpPreSkinOutputResizeGeneration();
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeLock);
}

static void ErasePreSkinOutputResizeBaselineAndBump(UINT64 originalGpuVa)
{
	if (!originalGpuVa)
		return;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeLock, "Lock.outputResizeExclusive");
	if (gPreSkinOutputResizePublishedBaseline.erase(originalGpuVa) != 0) {
		gHasPreSkinOutputResizeBaseline.store(
			!gPreSkinOutputResizePublishedBaseline.empty(), std::memory_order_release);
		BumpPreSkinOutputResizeGeneration();
	}
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeLock);
}


static UINT64 ResolveCachedPreSkinBufferGpuVa(ID3D12Resource *resource)
{
	if (!resource)
		return 0;
	static constexpr size_t kVaSlots = 32;
	static thread_local std::array<TlsGpuVaSlot, kVaSlots> tlsVaCache{};
	const UINT64 resolveEpoch =
		gBufferResolveDestroyEpochAtomic.load(std::memory_order_acquire);
	const UINT64 cacheGen = static_cast<UINT64>(
		std::atomic_ref<LONG64>(*const_cast<LONG64 *>(&gPreSkinOutputResizeCacheGeneration))
			.load(std::memory_order_acquire));
	const auto ptr = reinterpret_cast<uintptr_t>(resource);
	auto &slot = tlsVaCache[((ptr >> 5) ^ (ptr >> 14)) & (kVaSlots - 1)];
	if (slot.resource == resource && slot.resolveEpoch == resolveEpoch &&
		slot.cacheGen == cacheGen && slot.gpuVa != 0)
		return slot.gpuVa;
	const UINT64 gpuVa = resource->GetGPUVirtualAddress();
	if (gpuVa)
		slot = {resource, resolveEpoch, cacheGen, gpuVa};
	return gpuVa;
}

static void RegisterPreSkinOutputResizeInternal(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource, ID3D12Resource *resizedResource,
	UINT64 cachedOriginalGpuVa, UINT64 cachedResizedGpuVa,
	UINT64 originalByteWidth, UINT64 resizedByteWidth, UINT stride,
	uint64_t producerTag)
{
	if (!originalResource || !resizedResource)
		return;
	const UINT64 originalGpuVa = cachedOriginalGpuVa
		? cachedOriginalGpuVa
		: ResolveCachedPreSkinBufferGpuVa(originalResource);
	const UINT64 resizedGpuVa = cachedResizedGpuVa
		? cachedResizedGpuVa
		: ResolveCachedPreSkinBufferGpuVa(resizedResource);
	if (!originalGpuVa || !resizedGpuVa)
		return;
	if (!originalByteWidth) {
		const D3D12_RESOURCE_DESC desc = originalResource->GetDesc();
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			originalByteWidth = desc.Width;
	}
	if (!originalByteWidth || !resizedByteWidth)
		return;

	IUnknown *commandListIdentity =
		PreSkinOutputResizeCommandListIdentity(commandList);
	static constexpr size_t kRegMemoSlots = 32;
	static thread_local std::array<TlsOutputResizeRegMemo, kRegMemoSlots> tlsRegMemo{};
	const LONG curPresent = DX12RuntimeState::GetPresentCount();
	const UINT64 curClearGen = gPreSkinOutputResizeClearGeneration.load(std::memory_order_acquire);
	const UINT64 memoKey = HashCombine64(
		HashCombine64(originalGpuVa, resizedGpuVa),
		reinterpret_cast<uintptr_t>(commandListIdentity));
	auto &regMemo = tlsRegMemo[static_cast<size_t>((memoKey ^ (memoKey >> 17)) & (kRegMemoSlots - 1))];
	if (regMemo.presentCount == curPresent &&
		regMemo.clearGeneration == curClearGen &&
		regMemo.commandListIdentity == commandListIdentity &&
		regMemo.originalResource == originalResource &&
		regMemo.resizedResource == resizedResource &&
		regMemo.originalGpuVa == originalGpuVa &&
		regMemo.resizedGpuVa == resizedGpuVa &&
		regMemo.originalByteWidth == originalByteWidth &&
		regMemo.resizedByteWidth == resizedByteWidth &&
		regMemo.stride == stride &&
		regMemo.producerTag == producerTag &&
		gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire))
		return;

	DX12PreSkinOutputResizeEntry entry;
	entry.resizedResource = resizedResource;
	entry.originalGpuVa = originalGpuVa;
	entry.originalByteWidth = originalByteWidth;
	entry.resizedByteWidth = resizedByteWidth;
	entry.stride = stride;
	entry.resizedGpuVa = resizedGpuVa;
	entry.producerTag = producerTag;

	// The fallback map is safe only because the resize cache keeps one stable
	// replacement for each original output resource. Producer-local entries make
	// lookup precise when dispatch and draw share a command list; consumers on a
	// different list resolve the same stable resource through the global entry.
	// Do not publish a rotating per-frame allocation here: IA bindings contain
	// only the original GPU VA and cannot identify which ring slot produced them.
	ID3D12Resource *oldGlobalResource = nullptr;
	ID3D12Resource *oldCommandListResource = nullptr;
	const bool coveredByCacheRange =
		IsPreSkinOutputResizeCoveredByCacheRange(originalGpuVa, originalByteWidth);
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeLock, "Lock.outputResizeExclusive");
	// Bump the generation only when a published mapping actually changes.
	// The resize maps are rebuilt every frame (Present clears them, each
	// matching dispatch re-registers the same stable replacement); bumping on
	// every store made RedirectVertexBufferViews' negative cache miss on
	// every matching draw and redo the full GPU-VA lookup + barriers three
	// times a frame (~2ms). A content-equal re-registration keeps the cached
	// negative valid: the redirection outcome depends only on
	// resizedGpuVa/width/stride, so identical values yield identical results.
	// Both the per-command-list and global maps are checked because the
	// resolver consults local first, then global.
	bool resizeMappingChanged = true;
	{
		auto globalIt = gPreSkinOutputResizeMap.find(entry.originalGpuVa);
		if (globalIt != gPreSkinOutputResizeMap.end()) {
			const DX12PreSkinOutputResizeEntry &old = globalIt->second;
			if (entry.producerTag == 0 && old.resizedGpuVa == entry.resizedGpuVa && old.producerTag != 0)
				entry.producerTag = old.producerTag;
			resizeMappingChanged =
				old.resizedGpuVa != entry.resizedGpuVa ||
				old.originalByteWidth != entry.originalByteWidth ||
				old.resizedByteWidth != entry.resizedByteWidth ||
				old.stride != entry.stride ||
				old.producerTag != entry.producerTag;
			if (!resizeMappingChanged && commandListIdentity) {
				auto localIt =
					gPreSkinOutputResizeCommandListMaps.find(commandListIdentity);
				if (localIt != gPreSkinOutputResizeCommandListMaps.end()) {
					auto localEntryIt = localIt->second.find(entry.originalGpuVa);
					if (localEntryIt != localIt->second.end()) {
						const DX12PreSkinOutputResizeEntry &oldLocal =
							localEntryIt->second;
						if (entry.producerTag == 0 && oldLocal.resizedGpuVa == entry.resizedGpuVa && oldLocal.producerTag != 0)
							entry.producerTag = oldLocal.producerTag;
						resizeMappingChanged =
							oldLocal.resizedGpuVa != entry.resizedGpuVa ||
							oldLocal.originalByteWidth != entry.originalByteWidth ||
							oldLocal.resizedByteWidth != entry.resizedByteWidth ||
							oldLocal.stride != entry.stride ||
							oldLocal.producerTag != entry.producerTag;
					}
				}
			}
		} else if (coveredByCacheRange &&
			MatchesPreSkinOutputResizeBaselineLocked(entry, originalResource)) {
			resizeMappingChanged = false;
			if (commandListIdentity) {
				auto localIt =
					gPreSkinOutputResizeCommandListMaps.find(commandListIdentity);
				if (localIt != gPreSkinOutputResizeCommandListMaps.end()) {
					auto localEntryIt = localIt->second.find(entry.originalGpuVa);
					if (localEntryIt != localIt->second.end()) {
						const DX12PreSkinOutputResizeEntry &oldLocal =
							localEntryIt->second;
						if (entry.producerTag == 0 && oldLocal.resizedGpuVa == entry.resizedGpuVa && oldLocal.producerTag != 0)
							entry.producerTag = oldLocal.producerTag;
						resizeMappingChanged =
							oldLocal.resizedGpuVa != entry.resizedGpuVa ||
							oldLocal.originalByteWidth != entry.originalByteWidth ||
							oldLocal.resizedByteWidth != entry.resizedByteWidth ||
							oldLocal.stride != entry.stride ||
							oldLocal.producerTag != entry.producerTag;
					}
				}
			}
		} else if (entry.producerTag == 0 && commandListIdentity) {
			auto localIt = gPreSkinOutputResizeCommandListMaps.find(commandListIdentity);
			if (localIt != gPreSkinOutputResizeCommandListMaps.end()) {
				auto localEntryIt = localIt->second.find(entry.originalGpuVa);
				if (localEntryIt != localIt->second.end() &&
					localEntryIt->second.resizedGpuVa == entry.resizedGpuVa &&
					localEntryIt->second.producerTag != 0) {
					entry.producerTag = localEntryIt->second.producerTag;
				}
			}
		}
	}
	const bool hadResizeBindings =
		gHasPreSkinOutputResizeBindings.load(std::memory_order_relaxed);
	oldGlobalResource =
		StorePreSkinOutputResizeEntryLocked(&gPreSkinOutputResizeMap, entry);
	if (commandListIdentity) {
		oldCommandListResource = StorePreSkinOutputResizeEntryLocked(
			&gPreSkinOutputResizeCommandListMaps[commandListIdentity], entry);
	}
	if (coveredByCacheRange) {
		if (resizeMappingChanged) {
			gPreSkinOutputResizePublishedBaseline[entry.originalGpuVa] = {
				originalResource,
				entry.resizedGpuVa,
				entry.originalByteWidth,
				entry.resizedByteWidth,
				entry.stride,
				entry.producerTag
			};
			gHasPreSkinOutputResizeBaseline.store(true, std::memory_order_release);
		}
	} else {
		if (gPreSkinOutputResizePublishedBaseline.erase(entry.originalGpuVa) != 0) {
			gHasPreSkinOutputResizeBaseline.store(
				!gPreSkinOutputResizePublishedBaseline.empty(), std::memory_order_release);
		}
	}
	if (resizeMappingChanged || !hadResizeBindings) {
		PreSkinRedirectBoundsSummary resizeBounds;
		for (const auto &item : gPreSkinOutputResizeMap) {
			const DX12PreSkinOutputResizeEntry &resizeEntry = item.second;
			const UINT64 width = resizeEntry.originalByteWidth ? resizeEntry.originalByteWidth : 1;
			AccumulatePreSkinRedirectBounds(&resizeBounds, resizeEntry.originalGpuVa, width);
		}
		PublishPreSkinRedirectSourceBounds(PreSkinRedirectBoundsSource::ResizeMap, resizeBounds);
	}
	gHasPreSkinOutputResizeBindings.store(true, std::memory_order_release);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeBindings, true);
	UINT64 storedClearGen = gPreSkinOutputResizeClearGeneration.load(std::memory_order_relaxed);
	if (resizeMappingChanged) {
		BumpPreSkinOutputResizeGeneration();
		storedClearGen = gPreSkinOutputResizeClearGeneration.fetch_add(1, std::memory_order_release) + 1;
	}
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeLock);
	if (entry.producerTag != 0) {
		bool cacheTagChanged = false;
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
		for (auto &item : gPreSkinOutputResizeCache) {
			if (item.second.originalResource == originalResource &&
				item.second.vertexResource == resizedResource &&
				item.second.producerTag != entry.producerTag) {
				item.second.producerTag = entry.producerTag;
				cacheTagChanged = true;
			}
		}
		if (cacheTagChanged) {
			BumpPreSkinOutputResizeCacheGeneration();
			BumpPreSkinOutputResizeTlsClearEpochs();
		}
		ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
	}
	regMemo = {
		curPresent, storedClearGen, commandListIdentity,
		originalResource, resizedResource,
		originalGpuVa, resizedGpuVa, originalByteWidth, resizedByteWidth, stride,
		entry.producerTag
	};
	if (oldGlobalResource)
		oldGlobalResource->Release();
	if (oldCommandListResource)
		oldCommandListResource->Release();
}

void DX12ModRegisterPreSkinOutputResize(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource, ID3D12Resource *resizedResource,
	UINT64 originalByteWidth, UINT64 resizedByteWidth, UINT stride,
	uint64_t producerTag)
{
	RegisterPreSkinOutputResizeInternal(
		commandList, originalResource, resizedResource, 0, 0,
		originalByteWidth, resizedByteWidth, stride, producerTag);
}


DX12PreSkinOutputResizeEntry *FindPreSkinOutputResizeEntryLocked(
	DX12PreSkinOutputResizeEntryMap *entries,
	UINT64 viewGpuVa,
	UINT64 *sourceOffset)
{
	if (sourceOffset)
		*sourceOffset = 0;
	if (!entries)
		return nullptr;
	auto exactIt = entries->find(viewGpuVa);
	if (exactIt != entries->end())
		return &exactIt->second;
	for (auto &item : *entries) {
		DX12PreSkinOutputResizeEntry &candidate = item.second;
		if (!candidate.originalGpuVa || !candidate.originalByteWidth ||
		    viewGpuVa < candidate.originalGpuVa)
			continue;
		const UINT64 candidateOffset = viewGpuVa - candidate.originalGpuVa;
		if (candidateOffset >= candidate.originalByteWidth)
			continue;
		if (sourceOffset)
			*sourceOffset = candidateOffset;
		return &candidate;
	}
	return nullptr;
}


bool DX12ModResolvePreSkinOutputResizeByGpuVaWithSummary(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa,
	const DX12BufferResourceSummary *preResolvedOwner,
	bool hasPreResolvedOwner,
	DX12PreSkinOutputResizeBinding *binding)
{
	if (!viewGpuVa || !binding || !DX12RuntimeState::IsModsMasterEnabled())
		return false;
	binding->Clear();
	if (!gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire)) {
		if (!DX12ModHasPreSkinOutputResizeCacheEntries())
			return false;
		return DX12ModResolvePreSkinOutputResizeCacheByGpuVaWithSummary(
			commandList, viewGpuVa, preResolvedOwner, hasPreResolvedOwner, binding);
	}
	IUnknown *commandListIdentity =
		PreSkinOutputResizeCommandListIdentity(commandList);
	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinOutputResizeLock, "Lock.outputResizeShared");
	DX12PreSkinOutputResizeEntry *entry = nullptr;
	UINT64 sourceOffset = 0;
	if (commandListIdentity) {
		auto local = gPreSkinOutputResizeCommandListMaps.find(commandListIdentity);
		if (local != gPreSkinOutputResizeCommandListMaps.end()) {
			entry = FindPreSkinOutputResizeEntryLocked(
				&local->second, viewGpuVa, &sourceOffset);
		}
	}
	if (!entry)
		entry = FindPreSkinOutputResizeEntryLocked(
			&gPreSkinOutputResizeMap, viewGpuVa, &sourceOffset);
	if (!entry || !entry->resizedResource || sourceOffset >= entry->resizedByteWidth) {
		ReleaseSRWLockShared(&gPreSkinOutputResizeLock);
		// A miss is expected when Present/FG occurs between producer and consumer
		// recording. Do not turn this into an immediate failure or republish a raw
		// GPU VA globally; resolve through the cache that owns both COM lifetime and
		// queue-fence completion for the stable replacement resource.
		if (!DX12ModHasPreSkinOutputResizeCacheEntries())
			return false;
		return DX12ModResolvePreSkinOutputResizeCacheByGpuVaWithSummary(
			commandList, viewGpuVa, preResolvedOwner, hasPreResolvedOwner, binding);
	}
	entry->resizedResource->AddRef();
	binding->resizedResource = entry->resizedResource;
	binding->retainedResource = true;
	binding->originalGpuVa = entry->originalGpuVa;
	binding->originalByteWidth = entry->originalByteWidth;
	binding->resizedGpuVa = entry->resizedGpuVa;
	binding->resizedByteWidth = entry->resizedByteWidth;
	binding->sourceOffset = sourceOffset;
	binding->stride = entry->stride;
	binding->producerTag = entry->producerTag;
	binding->uavBarrierPending = false;
	binding->transitionToVertex = false;
	binding->stateBefore = D3D12_RESOURCE_STATE_COMMON;
	binding->producerTag = entry->producerTag;
	ReleaseSRWLockShared(&gPreSkinOutputResizeLock);
	DX12ModTrackPreSkinOutputResizeCacheUse(
		commandList, binding->resizedResource);
	return true;
}

bool DX12ModResolvePreSkinOutputResizeByGpuVa(
	ID3D12GraphicsCommandList *commandList,
	UINT64 viewGpuVa, DX12PreSkinOutputResizeBinding *binding)
{
	return DX12ModResolvePreSkinOutputResizeByGpuVaWithSummary(
		commandList, viewGpuVa, nullptr, false, binding);
}


UINT64 DX12ModGetPreSkinOutputResizeGeneration()
{
	const UINT64 gen = gPreSkinOutputResizeGeneration.load(std::memory_order_acquire);
	return DX12RuntimeState::IsModsMasterEnabled() ? gen : (gen ^ 0x5555555555555555ull);
}


bool DX12ModHasPreSkinOutputResizeBindings()
{
	return gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire);
}


// Plain volatile probe: the flag only ever goes 0->1 on the first cache entry
// after a clear and is reset under the cache lock, so a stale 1 is
// conservative (the IA replay gate does a lookup and finds nothing), never a
// missed redirect. Present clears the frame-local publish map, so this
// fence-owned-cache hint is what keeps the gate trying when producer and
// consumer record on opposite sides of that boundary.
bool DX12ModHasPreSkinOutputResizeCacheEntries()
{
	return std::atomic_ref<LONG>(
		*const_cast<LONG *>(&gHasPreSkinOutputResizeCacheEntriesFast))
		.load(std::memory_order_acquire) != 0;
}


// Caller holds gPreSkinOutputResizeCacheLock. The range lock is a leaf: it is
// only ever taken while that cache lock is already held, and the IA bind gate
// takes it alone, so no lock-order cycle can form.
void PublishPreSkinOutputResizeCacheRangeLocked(
	UINT64 originalGpuVa, UINT64 width)
{
	if (!originalGpuVa || !width)
		return;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(
		&gPreSkinOutputResizeCacheRangeLock, "Lock.outputResizeCacheRange");
	for (DX12PreSkinOutputResizeCacheRange &range : gPreSkinOutputResizeCacheRanges) {
		if (range.gpuVirtualAddress != originalGpuVa)
			continue;
		// Widen only: the gate must stay a superset of every variant of this
		// original allocation (per-stride / per-required-width cache keys).
		if (width > range.width) {
			range.width = width;
			PreSkinRedirectBoundsSummary cacheBounds;
			for (const DX12PreSkinOutputResizeCacheRange &r : gPreSkinOutputResizeCacheRanges)
				AccumulatePreSkinRedirectBounds(&cacheBounds, r.gpuVirtualAddress, r.width);
			PublishPreSkinRedirectSourceBounds(PreSkinRedirectBoundsSource::CacheRanges, cacheBounds);
			gPreSkinOutputResizeCacheRangeGeneration.fetch_add(1, std::memory_order_release);
		}
		ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheRangeLock);
		return;
	}
	DX12PreSkinOutputResizeCacheRange range;
	range.gpuVirtualAddress = originalGpuVa;
	range.width = width;
	gPreSkinOutputResizeCacheRanges.push_back(range);
	{
		PreSkinRedirectBoundsSummary cacheBounds;
		for (const DX12PreSkinOutputResizeCacheRange &r : gPreSkinOutputResizeCacheRanges)
			AccumulatePreSkinRedirectBounds(&cacheBounds, r.gpuVirtualAddress, r.width);
		PublishPreSkinRedirectSourceBounds(PreSkinRedirectBoundsSource::CacheRanges, cacheBounds);
	}
	InterlockedExchange(&gHasPreSkinOutputResizeCacheRangesFast, 1);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeCacheRanges, true);
	gPreSkinOutputResizeCacheRangeGeneration.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheRangeLock);
}


// Caller holds gPreSkinOutputResizeCacheLock. Atomically replaces the published
// VA range vector under a single gPreSkinOutputResizeCacheRangeLock acquisition
// so concurrent IA threads never observe a transient empty range table during
// idle eviction.
static void RebuildPreSkinOutputResizeCacheRangesLocked()
{
	std::vector<DX12PreSkinOutputResizeCacheRange> rebuilt;
	rebuilt.reserve(gPreSkinOutputResizeCache.size());
	for (const auto &item : gPreSkinOutputResizeCache) {
		const DX12PreSkinOutputResizeCacheEntry &entry = item.second;
		if (!entry.originalGpuVa || entry.redirectSuppressed)
			continue;
		const UINT64 width = PreSkinOutputResizeCacheRangeWidth(
			entry, item.first.requiredByteWidth);
		if (!width)
			continue;
		bool merged = false;
		for (DX12PreSkinOutputResizeCacheRange &range : rebuilt) {
			if (range.gpuVirtualAddress == entry.originalGpuVa) {
				if (width > range.width)
					range.width = width;
				merged = true;
				break;
			}
		}
		if (!merged)
			rebuilt.push_back({ entry.originalGpuVa, width });
	}
	PreSkinRedirectBoundsSummary cacheBounds;
	for (const DX12PreSkinOutputResizeCacheRange &r : rebuilt)
		AccumulatePreSkinRedirectBounds(&cacheBounds, r.gpuVirtualAddress, r.width);
	DX12_LOCK_ACQUIRE_EXCLUSIVE(
		&gPreSkinOutputResizeCacheRangeLock, "Lock.outputResizeCacheRange");
	gPreSkinOutputResizeCacheRanges.swap(rebuilt);
	PublishPreSkinRedirectSourceBounds(PreSkinRedirectBoundsSource::CacheRanges, cacheBounds);
	const bool hasRanges = !gPreSkinOutputResizeCacheRanges.empty();
	InterlockedExchange(&gHasPreSkinOutputResizeCacheRangesFast, hasRanges ? 1 : 0);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeCacheRanges, hasRanges);
	gPreSkinOutputResizeCacheRangeGeneration.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheRangeLock);
}


// When a matched native PreSkin command list declines to replace the dispatch
// (for example, a shared Hair/Wings part whose skin-guard skipped the modded
// compute shader after switching to another skin), the vanilla PreSkin shader
// is about to write vanilla vertices back into `originalResource`. Suppress
// any stale resize-cache redirect and drop active resize-map entries for that
// buffer so IA vertex buffer redirection immediately reverts to the vanilla
// buffer instead of binding the previous skin's resized vertex buffer.
static void SuppressPreSkinOutputResizeForOriginalResource(
	ID3D12GraphicsCommandList *commandList,
	ID3D12Resource *originalResource,
	UINT64 cachedOriginalGpuVa)
{
	if (!originalResource)
		return;
	const UINT64 originalGpuVa = cachedOriginalGpuVa
		? cachedOriginalGpuVa
		: ResolveCachedPreSkinBufferGpuVa(originalResource);
	IUnknown *commandListIdentity =
		PreSkinOutputResizeCommandListIdentity(commandList);

	bool anyCacheToSuppress = false;
	if (DX12ModHasPreSkinOutputResizeCacheEntries()) {
		DX12_LOCK_ACQUIRE_SHARED(
			&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheShared");
		for (const auto &item : gPreSkinOutputResizeCache) {
			const DX12PreSkinOutputResizeCacheEntry &entry = item.second;
			if (entry.redirectSuppressed)
				continue;
			if (entry.originalResource == originalResource ||
				(originalGpuVa && entry.originalGpuVa == originalGpuVa)) {
				anyCacheToSuppress = true;
				break;
			}
		}
		ReleaseSRWLockShared(&gPreSkinOutputResizeCacheLock);
	}

	bool anyMapToErase = false;
	if (originalGpuVa &&
		(gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire) ||
		 gHasPreSkinOutputResizeBaseline.load(std::memory_order_acquire))) {
		DX12_LOCK_ACQUIRE_SHARED(
			&gPreSkinOutputResizeLock, "Lock.outputResizeShared");
		if (gPreSkinOutputResizeMap.find(originalGpuVa) != gPreSkinOutputResizeMap.end() ||
			gPreSkinOutputResizePublishedBaseline.find(originalGpuVa) !=
				gPreSkinOutputResizePublishedBaseline.end()) {
			anyMapToErase = true;
		} else if (commandListIdentity) {
			auto localIt = gPreSkinOutputResizeCommandListMaps.find(commandListIdentity);
			if (localIt != gPreSkinOutputResizeCommandListMaps.end() &&
				localIt->second.find(originalGpuVa) != localIt->second.end()) {
				anyMapToErase = true;
			}
		}
		ReleaseSRWLockShared(&gPreSkinOutputResizeLock);
	}

	if (!anyCacheToSuppress && !anyMapToErase)
		return;

	bool cacheSuppressed = false;
	if (anyCacheToSuppress) {
		DX12_LOCK_ACQUIRE_EXCLUSIVE(
			&gPreSkinOutputResizeCacheLock, "Lock.outputResizeCacheExclusive");
		for (auto &item : gPreSkinOutputResizeCache) {
			DX12PreSkinOutputResizeCacheEntry &entry = item.second;
			if (entry.redirectSuppressed)
				continue;
			if (entry.originalResource == originalResource ||
				(originalGpuVa && entry.originalGpuVa == originalGpuVa)) {
				entry.redirectSuppressed = true;
				cacheSuppressed = true;
			}
		}
		if (cacheSuppressed) {
			RebuildPreSkinOutputResizeCacheRangesLocked();
			BumpPreSkinOutputResizeCacheGeneration();
			BumpPreSkinOutputResizeTlsClearEpochs();
		}
		ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheLock);
	}

	ID3D12Resource *oldGlobalResource = nullptr;
	ID3D12Resource *oldCommandListResource = nullptr;
	if (anyMapToErase || cacheSuppressed) {
		DX12_LOCK_ACQUIRE_EXCLUSIVE(
			&gPreSkinOutputResizeLock, "Lock.outputResizeExclusive");
		bool mapChanged = false;
		if (originalGpuVa) {
			auto globalIt = gPreSkinOutputResizeMap.find(originalGpuVa);
			if (globalIt != gPreSkinOutputResizeMap.end()) {
				oldGlobalResource = globalIt->second.resizedResource;
				gPreSkinOutputResizeMap.erase(globalIt);
				mapChanged = true;
			}
			if (commandListIdentity) {
				auto localIt = gPreSkinOutputResizeCommandListMaps.find(commandListIdentity);
				if (localIt != gPreSkinOutputResizeCommandListMaps.end()) {
					auto localEntryIt = localIt->second.find(originalGpuVa);
					if (localEntryIt != localIt->second.end()) {
						oldCommandListResource = localEntryIt->second.resizedResource;
						localIt->second.erase(localEntryIt);
						if (localIt->second.empty())
							gPreSkinOutputResizeCommandListMaps.erase(localIt);
						mapChanged = true;
					}
				}
			}
			if (gPreSkinOutputResizePublishedBaseline.erase(originalGpuVa) > 0) {
				gHasPreSkinOutputResizeBaseline.store(
					!gPreSkinOutputResizePublishedBaseline.empty(), std::memory_order_release);
				mapChanged = true;
			}
		}
		if (mapChanged) {
			PreSkinRedirectBoundsSummary resizeBounds;
			for (const auto &item : gPreSkinOutputResizeMap) {
				const DX12PreSkinOutputResizeEntry &resizeEntry = item.second;
				const UINT64 width = resizeEntry.originalByteWidth ? resizeEntry.originalByteWidth : 1;
				AccumulatePreSkinRedirectBounds(&resizeBounds, resizeEntry.originalGpuVa, width);
			}
			PublishPreSkinRedirectSourceBounds(PreSkinRedirectBoundsSource::ResizeMap, resizeBounds);
			const bool hasAnyBindings =
				!gPreSkinOutputResizeMap.empty() || !gPreSkinOutputResizeCommandListMaps.empty();
			gHasPreSkinOutputResizeBindings.store(hasAnyBindings, std::memory_order_release);
			SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeBindings, hasAnyBindings);
		}
		if (mapChanged || cacheSuppressed) {
			gPreSkinOutputResizeClearGeneration.fetch_add(1, std::memory_order_release);
			BumpPreSkinOutputResizeGeneration();
		}
		ReleaseSRWLockExclusive(&gPreSkinOutputResizeLock);
	}
	if (oldGlobalResource)
		oldGlobalResource->Release();
	if (oldCommandListResource)
		oldCommandListResource->Release();
}


void ClearPreSkinOutputResizeCacheRangesLocked()
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(
		&gPreSkinOutputResizeCacheRangeLock, "Lock.outputResizeCacheRange");
	gPreSkinOutputResizeCacheRanges.clear();
	PublishPreSkinRedirectSourceBounds(PreSkinRedirectBoundsSource::CacheRanges, {});
	InterlockedExchange(&gHasPreSkinOutputResizeCacheRangesFast, 0);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeCacheRanges, false);
	gPreSkinOutputResizeCacheRangeGeneration.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeCacheRangeLock);
}


// True while any pre-skin IA redirect target can still exist. Every term is a
// published hint that can only be stale in the "still says there might be work"
// direction, so a false answer is proof that PreSkinRedirectPossible can return
// false without losing a redirect.
bool DX12ModHasPreSkinIaRedirectTargets()
{
	if (!DX12RuntimeState::IsModsMasterEnabled())
		return false;
	if (!gHasAnyPreSkinIaRedirectTargets.load(std::memory_order_acquire))
		return false;
	if (DX12ModHasUnenumerablePreSkinRedirectTargets())
		return true;
	if (gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire) ||
		DX12ModHasPreSkinOutputResizeCacheEntries())
		return true;
	return std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasPreSkinRedirectTargetRangesFast))
		.load(std::memory_order_acquire) != 0;
}


// The escape for targets the VA-range tests cannot rule out. The durable
// per-resource expansion tag written by DX12ModAdjustUavDesc lives on an
// ID3D12Resource that is not enumerated anywhere by VA, but
// DX12ModResolveExpandedPreSkinBufferWidth only honors it while a matching
// vertex limit raise is configured, so "a raise is configured" is a sound
// (merely conservative) stand-in for "such a resource may be bound".
bool DX12ModHasUnenumerablePreSkinRedirectTargets()
{
	if (gHasVertexLimitRaiseConfigs != 0 &&
		gExpandedUavResourceCount.load(std::memory_order_acquire) != 0)
		return true;
	return std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasUnenumerablePreSkinRedirectTargets))
		.load(std::memory_order_acquire) != 0;
}


struct DX12PreSkinTlsVaRangeSnapshot
{
	UINT64 activeGeneration = 0;
	UINT64 redirectRangeGeneration = 0;
	UINT64 outputResizeGeneration = 0;
	UINT64 cacheRangeGeneration = 0;
	UINT64 minVa = UINT64_MAX;
	UINT64 maxVaEnd = 0;
	std::vector<DX12PreSkinRedirectTargetRange> ranges;
};


static void AppendPreSkinSnapshotRange(
	DX12PreSkinTlsVaRangeSnapshot *snapshot, UINT64 va, UINT64 width)
{
	if (!snapshot || !va || !width)
		return;
	snapshot->ranges.push_back({va, width});
	if (va < snapshot->minVa)
		snapshot->minVa = va;
	const UINT64 end = (width <= UINT64_MAX - va) ? (va + width) : UINT64_MAX;
	if (end > snapshot->maxVaEnd)
		snapshot->maxVaEnd = end;
}


bool DX12ModMayNeedPreSkinIaRedirectForViews(
	const D3D12_VERTEX_BUFFER_VIEW *views, UINT count)
{
	if (!DX12RuntimeState::IsModsMasterEnabled())
		return false;
	if (!gHasAnyPreSkinIaRedirectTargets.load(std::memory_order_acquire))
		return false;
	if (DX12ModHasUnenumerablePreSkinRedirectTargets())
		return true;
	if (!views || !count)
		return false;
	const bool hasResizeBindings =
		gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire);
	const bool hasCacheRanges =
		std::atomic_ref<LONG>(
			*const_cast<LONG *>(&gHasPreSkinOutputResizeCacheRangesFast))
			.load(std::memory_order_acquire) != 0;
	const bool hasRedirectRanges =
		std::atomic_ref<LONG>(*const_cast<LONG *>(&gHasPreSkinRedirectTargetRangesFast))
			.load(std::memory_order_acquire) != 0;
	if (!hasResizeBindings && !hasCacheRanges && !hasRedirectRanges &&
		!DX12ModHasPreSkinOutputResizeCacheEntries())
		return false;

	static thread_local DX12PreSkinTlsVaRangeSnapshot tlsSnapshot;
	const UINT64 activeGen = static_cast<UINT64>(gPreSkinActiveGeneration);
	const UINT64 redirectRangeGen =
		gPreSkinRedirectRangeGeneration.load(std::memory_order_acquire);
	const UINT64 resizeGen =
		gPreSkinOutputResizeGeneration.load(std::memory_order_acquire);
	const UINT64 cacheRangeGen =
		gPreSkinOutputResizeCacheRangeGeneration.load(std::memory_order_acquire);

	if (tlsSnapshot.activeGeneration != activeGen ||
		tlsSnapshot.redirectRangeGeneration != redirectRangeGen ||
		tlsSnapshot.outputResizeGeneration != resizeGen ||
		tlsSnapshot.cacheRangeGeneration != cacheRangeGen) {
		tlsSnapshot.ranges.clear();
		tlsSnapshot.minVa = UINT64_MAX;
		tlsSnapshot.maxVaEnd = 0;

		{
			DX12_LOCK_ACQUIRE_SHARED(&gPreSkinLock, "Lock.preSkinShared");
			for (const auto &item : gPreSkinRedirectTargetRangesBySection)
				AppendPreSkinSnapshotRange(
					&tlsSnapshot, item.second.gpuVirtualAddress, item.second.width);
			for (const auto &item : gPreSkinActivePublishedBaseline) {
				if (item.second.outputResourceFactsValid && item.second.outputResourceWidth) {
					AppendPreSkinSnapshotRange(
						&tlsSnapshot,
						item.second.outputGpuVirtualAddress,
						item.second.outputResourceWidth);
				}
			}
			ReleaseSRWLockShared(&gPreSkinLock);
		}
		{
			DX12_LOCK_ACQUIRE_SHARED(
				&gPreSkinOutputResizeCacheRangeLock, "Lock.outputResizeCacheRange");
			for (const DX12PreSkinOutputResizeCacheRange &range :
					gPreSkinOutputResizeCacheRanges)
				AppendPreSkinSnapshotRange(
					&tlsSnapshot, range.gpuVirtualAddress, range.width);
			ReleaseSRWLockShared(&gPreSkinOutputResizeCacheRangeLock);
		}
		{
			DX12_LOCK_ACQUIRE_SHARED(&gPreSkinOutputResizeLock, "Lock.outputResizeShared");
			for (const auto &item : gPreSkinOutputResizeMap) {
				const DX12PreSkinOutputResizeEntry &entry = item.second;
				const UINT64 width = entry.originalByteWidth ? entry.originalByteWidth : 1;
				AppendPreSkinSnapshotRange(&tlsSnapshot, entry.originalGpuVa, width);
			}
			ReleaseSRWLockShared(&gPreSkinOutputResizeLock);
		}
		if (tlsSnapshot.ranges.size() > 1) {
			std::sort(tlsSnapshot.ranges.begin(), tlsSnapshot.ranges.end(),
				[](const DX12PreSkinRedirectTargetRange &a,
				   const DX12PreSkinRedirectTargetRange &b) {
					return a.gpuVirtualAddress < b.gpuVirtualAddress;
				});
			size_t outIdx = 0;
			for (size_t i = 1; i < tlsSnapshot.ranges.size(); ++i) {
				DX12PreSkinRedirectTargetRange &cur = tlsSnapshot.ranges[outIdx];
				const DX12PreSkinRedirectTargetRange &next = tlsSnapshot.ranges[i];
				if (next.gpuVirtualAddress - cur.gpuVirtualAddress <= cur.width) {
					const UINT64 span =
						next.gpuVirtualAddress - cur.gpuVirtualAddress + next.width;
					if (span > cur.width)
						cur.width = span;
				} else {
					tlsSnapshot.ranges[++outIdx] = next;
				}
			}
			tlsSnapshot.ranges.resize(outIdx + 1);
		}
		tlsSnapshot.activeGeneration = activeGen;
		tlsSnapshot.redirectRangeGeneration = redirectRangeGen;
		tlsSnapshot.outputResizeGeneration = resizeGen;
		tlsSnapshot.cacheRangeGeneration = cacheRangeGen;
	}

	if (tlsSnapshot.ranges.empty())
		return false;

	const UINT limit = count < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT
		? count : D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
	const size_t rangeCount = tlsSnapshot.ranges.size();
	const DX12PreSkinRedirectTargetRange *rangeData = tlsSnapshot.ranges.data();
	for (UINT slot = 0; slot < limit; ++slot) {
		const UINT64 va = views[slot].BufferLocation;
		if (va < tlsSnapshot.minVa || va >= tlsSnapshot.maxVaEnd)
			continue;
		if (rangeCount <= 8) {
			for (size_t r = 0; r < rangeCount; ++r) {
				if (va >= rangeData[r].gpuVirtualAddress &&
					va - rangeData[r].gpuVirtualAddress < rangeData[r].width)
					return true;
			}
		} else {
			const auto endIt = std::upper_bound(
				rangeData, rangeData + rangeCount, va,
				[](UINT64 value, const DX12PreSkinRedirectTargetRange &range) {
					return value < range.gpuVirtualAddress;
				});
			if (endIt != rangeData) {
				const DX12PreSkinRedirectTargetRange &prev = *(endIt - 1);
				if (va - prev.gpuVirtualAddress < prev.width)
					return true;
			}
		}
	}
	return false;
}


// Superset of what DX12ModResolvePreSkinOutputResizeByGpuVa can match, for the
// bound views about to be bound. The frame-local publish map is the authority
// for the producer handoff; the per-command-list map only ever holds copies of
// its entries, and the fence-owned cache is mirrored as VA ranges above.
bool DX12ModMayNeedPreSkinOutputResizeRedirect(
	const D3D12_VERTEX_BUFFER_VIEW *views, const bool *hasViews, UINT count)
{
	if (!views || !hasViews || !count)
		return false;
	if (std::atomic_ref<LONG>(
			*const_cast<LONG *>(&gHasPreSkinOutputResizeCacheRangesFast))
			.load(std::memory_order_acquire) != 0) {
		bool found = false;
		DX12_LOCK_ACQUIRE_SHARED(
			&gPreSkinOutputResizeCacheRangeLock, "Lock.outputResizeCacheRange");
		for (const DX12PreSkinOutputResizeCacheRange &range :
				gPreSkinOutputResizeCacheRanges) {
			for (UINT slot = 0; slot < count; ++slot) {
				if (!hasViews[slot] ||
					views[slot].BufferLocation < range.gpuVirtualAddress)
					continue;
				if (views[slot].BufferLocation - range.gpuVirtualAddress <
					range.width) {
					found = true;
					break;
				}
			}
			if (found)
				break;
		}
		ReleaseSRWLockShared(&gPreSkinOutputResizeCacheRangeLock);
		if (found)
			return true;
	}
	if (!gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire))
		return false;
	bool found = false;
	DX12_LOCK_ACQUIRE_SHARED(&gPreSkinOutputResizeLock, "Lock.outputResizeShared");
	for (const auto &item : gPreSkinOutputResizeMap) {
		const DX12PreSkinOutputResizeEntry &entry = item.second;
		// An entry with no byte width can still be matched by the resolver's
		// exact-VA lookup, so test a one-byte extent instead of skipping it.
		const UINT64 width = entry.originalByteWidth ? entry.originalByteWidth : 1;
		for (UINT slot = 0; slot < count; ++slot) {
			if (!hasViews[slot] ||
				views[slot].BufferLocation < entry.originalGpuVa)
				continue;
			if (views[slot].BufferLocation - entry.originalGpuVa < width) {
				found = true;
				break;
			}
		}
		if (found)
			break;
	}
	ReleaseSRWLockShared(&gPreSkinOutputResizeLock);
	return found;
}


void DX12ModForgetPreSkinOutputResizesForCommandList(
	ID3D12GraphicsCommandList *commandList)
{
	DX12ModAbandonPreSkinOutputResizeCacheUses(commandList);
	// No resize bindings published this frame: the per-list map is
	// guaranteed empty (the flag is stored under gPreSkinOutputResizeLock
	// on every publish and only cleared when both maps are emptied), so
	// skip the identity unwrap and the global exclusive lock entirely.
	// Any entry for this list's identity is published by the thread
	// recording this list, which is externally synchronized with Reset.
	if (!gHasPreSkinOutputResizeBindings.load(std::memory_order_acquire))
		return;
	IUnknown *identity = PreSkinOutputResizeCommandListIdentity(commandList);
	if (!identity)
		return;
	std::vector<ID3D12Resource*> releaseResources;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeLock, "Lock.outputResizeExclusive");
	auto found = gPreSkinOutputResizeCommandListMaps.find(identity);
	if (found != gPreSkinOutputResizeCommandListMaps.end()) {
		releaseResources.reserve(found->second.size());
		bool anyDistinctFromGlobalOrBaseline = false;
		for (auto &item : found->second) {
			const auto &localEntry = item.second;
			if (localEntry.resizedResource)
				releaseResources.push_back(localEntry.resizedResource);
			if (!anyDistinctFromGlobalOrBaseline) {
				bool matchesGlobal = false;
				auto globalIt = gPreSkinOutputResizeMap.find(localEntry.originalGpuVa);
				if (globalIt != gPreSkinOutputResizeMap.end()) {
					const auto &g = globalIt->second;
					matchesGlobal =
						g.resizedGpuVa == localEntry.resizedGpuVa &&
						g.originalByteWidth == localEntry.originalByteWidth &&
						g.resizedByteWidth == localEntry.resizedByteWidth &&
						g.stride == localEntry.stride &&
						g.producerTag == localEntry.producerTag;
				}
				if (!matchesGlobal && !MatchesPreSkinOutputResizeBaselineLocked(localEntry))
					anyDistinctFromGlobalOrBaseline = true;
			}
		}
		gPreSkinOutputResizeCommandListMaps.erase(found);
		gPreSkinOutputResizeClearGeneration.fetch_add(1, std::memory_order_release);
		if (anyDistinctFromGlobalOrBaseline)
			BumpPreSkinOutputResizeGeneration();
	}
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeLock);
	for (ID3D12Resource *resource : releaseResources)
		resource->Release();
}


void DX12ModClearPreSkinOutputResizeMap()
{
	std::vector<ID3D12Resource*> releaseResources;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gPreSkinOutputResizeLock, "Lock.outputResizeExclusive");
	// Present clears the frame-local publish maps for isolation, but only bumps
	// gPreSkinOutputResizeGeneration when an entry is NOT already covered by the
	// persistent cache-backed baseline (gPreSkinOutputResizeCache + cache ranges).
	bool anyUncoveredByBaseline = false;
	for (auto &item : gPreSkinOutputResizeMap) {
		if (!anyUncoveredByBaseline && !MatchesPreSkinOutputResizeBaselineLocked(item.second))
			anyUncoveredByBaseline = true;
		if (item.second.resizedResource)
			releaseResources.push_back(item.second.resizedResource);
		item.second.resizedResource = nullptr;
	}
	for (auto &commandList : gPreSkinOutputResizeCommandListMaps) {
		for (auto &item : commandList.second) {
			if (!anyUncoveredByBaseline && !MatchesPreSkinOutputResizeBaselineLocked(item.second))
				anyUncoveredByBaseline = true;
			if (item.second.resizedResource)
				releaseResources.push_back(item.second.resizedResource);
			item.second.resizedResource = nullptr;
		}
	}
	gPreSkinOutputResizeMap.clear();
	gPreSkinOutputResizeCommandListMaps.clear();
	PublishPreSkinRedirectSourceBounds(PreSkinRedirectBoundsSource::ResizeMap, {});
	gHasPreSkinOutputResizeBindings.store(false, std::memory_order_release);
	SetPreSkinIaRedirectTargetBit(kPreSkinIaRedirectBitResizeBindings, false);
	gPreSkinOutputResizeClearGeneration.fetch_add(1, std::memory_order_release);
	if (anyUncoveredByBaseline)
		BumpPreSkinOutputResizeGeneration();
	ReleaseSRWLockExclusive(&gPreSkinOutputResizeLock);
	for (ID3D12Resource *resource : releaseResources)
		resource->Release();
}

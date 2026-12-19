#include "DX12Core.h"
#include "DX12CallerOutputs.h"
#include <atomic>
#include <optional>
#include <unordered_map>
#include <vector>

namespace {

// {9B8C6E42-3D51-4F2A-8C71-14E2A9B60F3D}
constexpr GUID kLightOutputResourceSentinelGuid =
	{ 0x9b8c6e42, 0x3d51, 0x4f2a, { 0x8c, 0x71, 0x14, 0xe2, 0xa9, 0xb6, 0x0f, 0x3d } };

struct LightOutputViewEntry
{
	ID3D12Resource *resource = nullptr;
	uint64_t resourceGen = 0;
	DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
	bool isDsv = false;
};

struct LightOutputViewRegistry
{
	SRWLOCK lock = SRWLOCK_INIT;
	uint64_t nextGen = 1;
	std::unordered_map<SIZE_T, LightOutputViewEntry> views;
	std::unordered_map<ID3D12Resource *, uint64_t> watchedResources;
	// Reverse index: resource -> CPU descriptor handles pointing to it, so
	// resource destruction erases only its views in O(k) instead of scanning
	// the entire views map under exclusive lock.
	std::unordered_map<ID3D12Resource *, std::vector<SIZE_T>> resourceViews;
};

std::atomic<UINT> gCachedOutputIncrement[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES]{};

UINT CachedOutputIncrementForType(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES)
		return 0;
	const UINT cached = gCachedOutputIncrement[type].load(std::memory_order_acquire);
	if (cached)
		return cached;
	if (!device)
		return 0;
	const UINT stride = device->GetDescriptorHandleIncrementSize(type);
	if (stride)
		gCachedOutputIncrement[type].store(stride, std::memory_order_release);
	return stride;
}

void RemoveReverseViewLocked(LightOutputViewRegistry &reg, ID3D12Resource *resource, SIZE_T handle)
{
	if (!resource)
		return;
	const auto revIt = reg.resourceViews.find(resource);
	if (revIt == reg.resourceViews.end())
		return;
	auto &handles = revIt->second;
	for (size_t i = 0; i < handles.size(); ++i) {
		if (handles[i] == handle) {
			handles[i] = handles.back();
			handles.pop_back();
			break;
		}
	}
	if (handles.empty())
		reg.resourceViews.erase(revIt);
}

void SetLightOutputViewLocked(
	LightOutputViewRegistry &reg, SIZE_T handle, const LightOutputViewEntry &entry)
{
	const auto [it, inserted] = reg.views.try_emplace(handle, entry);
	if (inserted) {
		if (entry.resource)
			reg.resourceViews[entry.resource].push_back(handle);
		return;
	}
	ID3D12Resource *oldResource = it->second.resource;
	it->second = entry;
	if (oldResource != entry.resource) {
		RemoveReverseViewLocked(reg, oldResource, handle);
		if (entry.resource)
			reg.resourceViews[entry.resource].push_back(handle);
	}
}

void EraseLightOutputViewLocked(LightOutputViewRegistry &reg, SIZE_T handle)
{
	const auto it = reg.views.find(handle);
	if (it == reg.views.end())
		return;
	ID3D12Resource *oldResource = it->second.resource;
	reg.views.erase(it);
	RemoveReverseViewLocked(reg, oldResource, handle);
}

LightOutputViewRegistry &GetLightOutputRegistry()
{
	static LightOutputViewRegistry *registry = new LightOutputViewRegistry();
	return *registry;
}

void EraseLightOutputResourceEntriesLocked(
	LightOutputViewRegistry &reg, ID3D12Resource *resource, uint64_t expectedGen)
{
	if (expectedGen != 0) {
		const auto watchedIt = reg.watchedResources.find(resource);
		if (watchedIt == reg.watchedResources.end() || watchedIt->second != expectedGen)
			return;
		reg.watchedResources.erase(watchedIt);
	} else {
		reg.watchedResources.erase(resource);
	}
	const auto revIt = reg.resourceViews.find(resource);
	if (revIt == reg.resourceViews.end())
		return;
	auto &handles = revIt->second;
	size_t writeIdx = 0;
	for (size_t i = 0; i < handles.size(); ++i) {
		const SIZE_T handle = handles[i];
		const auto vIt = reg.views.find(handle);
		if (vIt == reg.views.end() || vIt->second.resource != resource)
			continue;
		if (expectedGen == 0 || vIt->second.resourceGen == expectedGen) {
			reg.views.erase(vIt);
		} else {
			handles[writeIdx++] = handle;
		}
	}
	if (writeIdx == 0)
		reg.resourceViews.erase(revIt);
	else
		handles.resize(writeIdx);
}

class LightOutputResourceSentinel final : public IUnknown
{
public:
	LightOutputResourceSentinel(ID3D12Resource *resource, uint64_t gen)
		: mResource(resource), mGen(gen)
	{
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
	{
		if (!ppvObject)
			return E_POINTER;
		if (riid == __uuidof(IUnknown)) {
			*ppvObject = static_cast<IUnknown *>(this);
			AddRef();
			return S_OK;
		}
		*ppvObject = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return static_cast<ULONG>(mRefCount.fetch_add(1, std::memory_order_relaxed) + 1);
	}

	void Arm()
	{
		mArmed.store(true, std::memory_order_release);
	}

	ULONG STDMETHODCALLTYPE Release() override
	{
		const long remaining = mRefCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if (remaining == 0) {
			if (mArmed.load(std::memory_order_acquire)) {
				auto &reg = GetLightOutputRegistry();
				AcquireSRWLockExclusive(&reg.lock);
				EraseLightOutputResourceEntriesLocked(reg, mResource, mGen);
				ReleaseSRWLockExclusive(&reg.lock);
			}
			delete this;
		}
		return static_cast<ULONG>(remaining);
	}

private:
	std::atomic<long> mRefCount{1};
	std::atomic<bool> mArmed{false};
	ID3D12Resource *mResource = nullptr;
	uint64_t mGen = 0;
};

} // namespace

void DX12RecordLightOutputView(ID3D12Resource *resource, DXGI_FORMAT viewFormat, bool isDsv,
	D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	if (!dest.ptr)
		return;
	if (resource && viewFormat == DXGI_FORMAT_UNKNOWN)
		viewFormat = resource->GetDesc().Format;

	auto &reg = GetLightOutputRegistry();
	uint64_t resourceGen = 0;
	bool attachSentinel = false;
	AcquireSRWLockExclusive(&reg.lock);
	if (!resource) {
		EraseLightOutputViewLocked(reg, dest.ptr);
	} else {
		auto [it, inserted] = reg.watchedResources.try_emplace(resource, 0);
		if (inserted) {
			it->second = reg.nextGen++;
			attachSentinel = true;
		}
		resourceGen = it->second;
		SetLightOutputViewLocked(reg, dest.ptr, { resource, resourceGen, viewFormat, isDsv });
	}
	ReleaseSRWLockExclusive(&reg.lock);

	if (attachSentinel && resource) {
		auto *sentinel = new (std::nothrow) LightOutputResourceSentinel(resource, resourceGen);
		if (sentinel) {
			// Attach outside reg.lock so D3D12 private-data locking never nests under reg.lock.
			const HRESULT hr = resource->SetPrivateDataInterface(kLightOutputResourceSentinelGuid, sentinel);
			if (SUCCEEDED(hr))
				sentinel->Arm();
			sentinel->Release();
			if (FAILED(hr)) {
				// On failure we still retain the entry until heap or tracker invalidation,
				// but drop the watched flag so a later retry can attach cleanly.
				AcquireSRWLockExclusive(&reg.lock);
				const auto watchedIt = reg.watchedResources.find(resource);
				if (watchedIt != reg.watchedResources.end() && watchedIt->second == resourceGen)
					reg.watchedResources.erase(watchedIt);
				ReleaseSRWLockExclusive(&reg.lock);
			}
		}
	}
}

void DX12CopyLightOutputViewsSimple(ID3D12Device *device, UINT count,
	D3D12_CPU_DESCRIPTOR_HANDLE destStart, D3D12_CPU_DESCRIPTOR_HANDLE srcStart,
	D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	if (!device || !count || !destStart.ptr || !srcStart.ptr || destStart.ptr == srcStart.ptr)
		return;
	if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
		return;
	const UINT stride = CachedOutputIncrementForType(device, type);
	if (!stride)
		return;
	auto &reg = GetLightOutputRegistry();
	AcquireSRWLockExclusive(&reg.lock);
	if (reg.views.empty()) {
		ReleaseSRWLockExclusive(&reg.lock);
		return;
	}
	// Snapshot source slots first so overlapping src/dst ranges never clobber unread entries.
	// Use stack storage for <= 32 descriptors (the overwhelming majority of RTV/DSV copies).
	constexpr UINT kStackCap = 32;
	std::optional<LightOutputViewEntry> stackCopied[kStackCap];
	std::vector<std::optional<LightOutputViewEntry>> heapCopied;
	std::optional<LightOutputViewEntry> *copied = stackCopied;
	if (count > kStackCap) {
		heapCopied.resize(count);
		copied = heapCopied.data();
	}
	for (UINT i = 0; i < count; ++i) {
		const SIZE_T src = srcStart.ptr + SIZE_T(i) * stride;
		const auto it = reg.views.find(src);
		if (it != reg.views.end())
			copied[i] = it->second;
		else
			copied[i].reset();
	}
	for (UINT i = 0; i < count; ++i) {
		const SIZE_T dst = destStart.ptr + SIZE_T(i) * stride;
		if (copied[i].has_value())
			SetLightOutputViewLocked(reg, dst, *copied[i]);
		else
			EraseLightOutputViewLocked(reg, dst);
	}
	ReleaseSRWLockExclusive(&reg.lock);
}

void DX12CopyLightOutputViews(ID3D12Device *device,
	UINT numDstRanges, const D3D12_CPU_DESCRIPTOR_HANDLE *dstStarts, const UINT *dstSizes,
	UINT numSrcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE *srcStarts, const UINT *srcSizes,
	D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	if (!device || !numDstRanges || !numSrcRanges || !dstStarts || !srcStarts)
		return;
	if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
		return;
	const UINT stride = CachedOutputIncrementForType(device, type);
	if (!stride)
		return;
	auto &reg = GetLightOutputRegistry();
	AcquireSRWLockExclusive(&reg.lock);
	if (reg.views.empty()) {
		ReleaseSRWLockExclusive(&reg.lock);
		return;
	}
	constexpr size_t kStackCap = 32;
	using UpdateItem = std::pair<SIZE_T, std::optional<LightOutputViewEntry>>;
	UpdateItem stackUpdates[kStackCap];
	size_t stackCount = 0;
	std::vector<UpdateItem> heapUpdates;
	UINT dstRange = 0, dstIdx = 0;
	UINT srcRange = 0, srcIdx = 0;
	while (dstRange < numDstRanges && srcRange < numSrcRanges) {
		const UINT dstLen = dstSizes ? dstSizes[dstRange] : 1u;
		const UINT srcLen = srcSizes ? srcSizes[srcRange] : 1u;
		if (dstIdx >= dstLen) { ++dstRange; dstIdx = 0; continue; }
		if (srcIdx >= srcLen) { ++srcRange; srcIdx = 0; continue; }
		const SIZE_T src = srcStarts[srcRange].ptr + SIZE_T(srcIdx) * stride;
		const SIZE_T dst = dstStarts[dstRange].ptr + SIZE_T(dstIdx) * stride;
		const auto it = reg.views.find(src);
		std::optional<LightOutputViewEntry> value;
		if (it != reg.views.end())
			value = it->second;
		if (heapUpdates.empty() && stackCount < kStackCap) {
			stackUpdates[stackCount++] = { dst, value };
		} else {
			if (heapUpdates.empty()) {
				heapUpdates.reserve(kStackCap * 2);
				for (size_t i = 0; i < stackCount; ++i)
					heapUpdates.push_back(stackUpdates[i]);
			}
			heapUpdates.emplace_back(dst, value);
		}
		++dstIdx;
		++srcIdx;
	}
	const UpdateItem *items = heapUpdates.empty() ? stackUpdates : heapUpdates.data();
	const size_t itemCount = heapUpdates.empty() ? stackCount : heapUpdates.size();
	for (size_t i = 0; i < itemCount; ++i) {
		const SIZE_T dst = items[i].first;
		const auto &entry = items[i].second;
		if (entry.has_value())
			SetLightOutputViewLocked(reg, dst, *entry);
		else
			EraseLightOutputViewLocked(reg, dst);
	}
	ReleaseSRWLockExclusive(&reg.lock);
}

void DX12ForgetLightOutputViewsRange(SIZE_T cpuStart, SIZE_T cpuEnd)
{
	if (!cpuStart || cpuEnd <= cpuStart)
		return;
	auto &reg = GetLightOutputRegistry();
	AcquireSRWLockExclusive(&reg.lock);
	for (auto it = reg.views.begin(); it != reg.views.end();) {
		if (it->first >= cpuStart && it->first < cpuEnd) {
			const SIZE_T handle = it->first;
			ID3D12Resource *resource = it->second.resource;
			it = reg.views.erase(it);
			RemoveReverseViewLocked(reg, resource, handle);
		} else {
			++it;
		}
	}
	ReleaseSRWLockExclusive(&reg.lock);
}

void DX12ForgetLightOutputViewsResource(ID3D12Resource *resource)
{
	if (!resource)
		return;
	auto &reg = GetLightOutputRegistry();
	AcquireSRWLockExclusive(&reg.lock);
	EraseLightOutputResourceEntriesLocked(reg, resource, 0);
	ReleaseSRWLockExclusive(&reg.lock);
}

bool DX12LookupLightOutputView(SIZE_T cpuHandle, DX12DescriptorSummary *outSummary)
{
	if (!cpuHandle || !outSummary)
		return false;
	LightOutputViewEntry entry{};
	bool found = false;
	auto &reg = GetLightOutputRegistry();
	AcquireSRWLockShared(&reg.lock);
	const auto it = reg.views.find(cpuHandle);
	if (it != reg.views.end() && it->second.resource) {
		entry = it->second;
		found = true;
	}
	ReleaseSRWLockShared(&reg.lock);
	if (!found)
		return false;
	*outSummary = DX12DescriptorSummary();
	outSummary->kind = entry.isDsv ? "DSV" : "RTV";
	outSummary->resource = entry.resource;
	outSummary->viewFormat = static_cast<UINT>(entry.viewFormat);
	return true;
}

void DX12OutputViews::Bind(ID3D12GraphicsCommandList *list) const
{
	DX12InternalReplayScope replay;
	list->OMSetRenderTargets(colorCount, colorCount ? colors.data() : nullptr, FALSE,
		depth.ptr ? &depth : nullptr);
}

bool DX12CallerOutputs::EnsureHeap(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT size,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &heap)
{
	if (heap)
		return true;
	const D3D12_DESCRIPTOR_HEAP_DESC desc{type, size, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
	return SUCCEEDED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
}

static void ClearOutputMetadataSlots(DX12OutputMetadata &snapshot)
{
	for (auto &output : snapshot) {
		output.retainedResource.reset();
		output.source = {};
		if (output.tracked) {
			output.descriptor = DX12DescriptorSummary();
			output.tracked = false;
		}
	}
}

static void CaptureOutputMetadataInto(const DX12OutputViews &views, DX12OutputMetadata &snapshot)
{
	constexpr size_t kTotalSlots = std::tuple_size_v<DX12OutputMetadata>;
	constexpr size_t kDepthSlot = kTotalSlots - 1;
	std::array<SIZE_T, kTotalSlots> activeHandles{};
	std::array<size_t, kTotalSlots> activeSlotIndices{};
	size_t activeCount = 0;
	for (UINT i = 0; i < views.colorCount; ++i) {
		const SIZE_T h = views.colors[i].ptr;
		if (h) {
			activeHandles[activeCount] = h;
			activeSlotIndices[activeCount] = i;
			++activeCount;
		}
	}
	if (views.depth.ptr) {
		activeHandles[activeCount] = views.depth.ptr;
		activeSlotIndices[activeCount] = kDepthSlot;
		++activeCount;
	}
	ClearOutputMetadataSlots(snapshot);
	if (activeCount == 0)
		return;
	std::array<DX12DescriptorSummary, kTotalSlots> descriptions;
	std::array<uint8_t, kTotalSlots> found{};
	DX12FindDescriptorSummariesByCpuHandle(
		activeHandles.data(), activeCount, descriptions.data(), found.data());
	for (size_t a = 0; a < activeCount; ++a) {
		const size_t slot = activeSlotIndices[a];
		const SIZE_T handle = activeHandles[a];
		if (!found[a] && DX12LookupLightOutputView(handle, &descriptions[a]))
			found[a] = 1;
		auto &output = snapshot[slot];
		output.source.ptr = handle;
		auto &desc = descriptions[a];
		if (!found[a] || desc.kind != (slot == kDepthSlot ? "DSV" : "RTV"))
			continue;
		if (desc.resource) {
			if (!DX12RetainResource(desc.resource))
				continue;
			output.retainedResource.Attach(desc.resource);
			if (!desc.hasResourceDesc) {
				// Swap-chain buffers can enter the RTV table before the resource registry.
				desc.resourceDesc = desc.resource->GetDesc();
				desc.hasResourceDesc = true;
			}
		}
		// The resource may transition again between this binding and readback.
		desc.hasCurrentState = false;
		desc.stateTrackedByBarrier = false;
		output.descriptor = std::move(desc);
		output.tracked = true;
	}
}

void DX12CallerOutputs::Remember(ID3D12Device *device, UINT count,
	const D3D12_CPU_DESCRIPTOR_HANDLE *colors, bool contiguous,
	const D3D12_CPU_DESCRIPTOR_HANDLE *depth, UINT64 generation, bool captureMetadata)
{
	Invalidate();
	if (!device || count > saved.colors.size() || (count && !colors))
		return;
	DX12OutputViews sources;
	sources.colorCount = count;
	if (depth)
		sources.depth = *depth;
	if (count && (contiguous || generation) && !colorIncrement)
		colorIncrement = CachedOutputIncrementForType(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	for (UINT i = 0; i < count; ++i) {
		sources.colors[i].ptr = contiguous ? colors[0].ptr + UINT64{i} * colorIncrement : colors[i].ptr;
		if (!sources.colors[i].ptr)
			return;
	}
	if (captureMetadata) {
		if (!metadataReusable || metadataReusable.use_count() != 1)
			metadataReusable = std::make_shared<DX12OutputMetadata>();
		CaptureOutputMetadataInto(sources, *metadataReusable);
		metadata = metadataReusable;
	}
	if (!generation)
		return;

	DX12InternalReplayScope replay;
	if ((count && !EnsureHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
			static_cast<UINT>(saved.colors.size()), colorHeap)) ||
		(sources.depth.ptr && !EnsureHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, depthHeap)))
		return;
	if (count) {
		const auto start = colorHeap->GetCPUDescriptorHandleForHeapStart();
		for (UINT i = 0; i < count; ++i) {
			saved.colors[i].ptr = start.ptr + UINT64{i} * colorIncrement;
			if (!contiguous)
				device->CopyDescriptorsSimple(1, saved.colors[i], sources.colors[i], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		}
		if (contiguous)
			device->CopyDescriptorsSimple(count, start, sources.colors[0], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	}
	if (sources.depth.ptr) {
		saved.depth = depthHeap->GetCPUDescriptorHandleForHeapStart();
		device->CopyDescriptorsSimple(1, saved.depth, sources.depth, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	}
	saved.colorCount = count;
	restoreGeneration = generation;
}

void DX12CallerOutputs::Invalidate()
{
	restoreGeneration = 0;
	saved.colorCount = 0;
	saved.depth = {};
	metadata.reset();
	if (metadataReusable) {
		if (metadataReusable.use_count() == 1)
			ClearOutputMetadataSlots(*metadataReusable);
		else
			metadataReusable.reset();
	}
}

const DX12OutputViews *DX12CallerOutputs::RestorableViews(UINT64 generation) const
{
	return generation && generation == restoreGeneration ? &saved : nullptr;
}

DX12CallerOutputScope::DX12CallerOutputScope(ID3D12GraphicsCommandList *list, const DX12CallerOutputs &caller,
	UINT64 generation, const DX12OutputViews &redirected)
	: commandList(list)
{
	if (!commandList || redirected.colorCount > redirected.colors.size())
		return;
	for (UINT i = 0; i < redirected.colorCount; ++i) {
		if (!redirected.colors[i].ptr)
			return;
	}
	original = caller.RestorableViews(generation);
	if (original)
		redirected.Bind(commandList);
}

DX12CallerOutputScope::~DX12CallerOutputScope()
{
	if (original)
		original->Bind(commandList);
}

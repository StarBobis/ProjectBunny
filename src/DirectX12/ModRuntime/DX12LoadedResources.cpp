// DX12LoadedResources.cpp: mod resource upload channel, GPU resource construction and static replacement resolve.
// Split from DX12ModRuntime.cpp; implementation unit for its module.
#include "DX12ModRuntimeInternal.h"
#include "DX12StaticIndexPages.h"
#include "DX12VramPressure.h"
#include "Runtime/DX12IndirectCommand.h"
#include "Resources/Dump/DX12PsoInputLayoutUtils.h"
#include "IaBufferElementCount.h"

#include <array>
#include <dxgi1_4.h>
#include <mutex>
#include <unordered_set>

namespace {
SRWLOCK gResourceContentGenLock = SRWLOCK_INIT;
uint64_t gNextResourceContentGen = 1;
std::atomic<size_t> gResourceContentGenCount{0};
std::unordered_map<const void *, uint64_t> gResourceContentGenerations;

struct IniParamsBakeCacheSlotState {
	uint16_t tag = 0;
	bool isOutput = false;
	const void *resourceKey = nullptr;
	uint64_t offsetOrExtra = 0;
	uint64_t contentGen = 0;

	bool operator==(const IniParamsBakeCacheSlotState &other) const
	{
		return tag == other.tag && isOutput == other.isOutput &&
			resourceKey == other.resourceKey && offsetOrExtra == other.offsetOrExtra &&
			contentGen == other.contentGen;
	}
};

struct IniParamsBakeCacheEntry {
	UINT64 reloadGeneration = 0;
	uint64_t workSignature = 0;
	std::vector<uint32_t> iniParamBits;
	std::vector<IniParamsBakeCacheSlotState> slots;
};

struct IniParamsBakeCacheKey {
	const void *deviceKey = nullptr;
	std::wstring sectionKey;

	bool operator==(const IniParamsBakeCacheKey &other) const
	{
		return deviceKey == other.deviceKey && sectionKey == other.sectionKey;
	}
};

struct IniParamsBakeCacheKeyHash {
	size_t operator()(const IniParamsBakeCacheKey &k) const noexcept
	{
		const size_t h1 = std::hash<const void *>{}(k.deviceKey);
		const size_t h2 = std::hash<std::wstring>{}(k.sectionKey);
		return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
	}
};

std::unordered_map<IniParamsBakeCacheKey, IniParamsBakeCacheEntry, IniParamsBakeCacheKeyHash> gIniParamsBakeCache;
std::atomic<uint64_t> gIniParamsBakeCacheHits{0};

const void *CanonicalResourceIdentity(const void *resourceIdentity)
{
	if (!resourceIdentity)
		return nullptr;
	auto *unk = static_cast<IUnknown *>(const_cast<void *>(resourceIdentity));
	const void *unwrapped = DX12Wrapper::Unwrap(unk);
	return unwrapped ? unwrapped : resourceIdentity;
}

void ExtractIniParamBits(
	const std::vector<std::pair<uint16_t, uint16_t>> &paramRanges,
	const float *iniParams,
	size_t iniParamsFloatCount,
	std::vector<uint32_t> &outBits)
{
	outBits.clear();
	if (!iniParams || iniParamsFloatCount == 0) {
		if (!paramRanges.empty()) {
			for (const auto &[lo, hi] : paramRanges) {
				if (lo <= hi)
					outBits.resize(outBits.size() + size_t(hi - lo + 1u) * 4u, 0u);
			}
		}
		return;
	}
	auto readWord = [&](size_t floatIndex) -> uint32_t {
		if (floatIndex >= iniParamsFloatCount)
			return 0u;
		uint32_t bits = 0;
		std::memcpy(&bits, &iniParams[floatIndex], sizeof(uint32_t));
		return bits;
	};
	if (!paramRanges.empty()) {
		for (const auto &[lo, hi] : paramRanges) {
			for (uint32_t reg = lo; reg <= hi; ++reg) {
				const size_t base = size_t(reg) * 4u;
				outBits.push_back(readWord(base + 0u));
				outBits.push_back(readWord(base + 1u));
				outBits.push_back(readWord(base + 2u));
				outBits.push_back(readWord(base + 3u));
			}
		}
		return;
	}
	// Auto mode: capture all non-zero trailing prefix words so expanding ActiveIniParamsFloat4Count
	// with zero-filled tail registers does not cause spurious cache misses.
	size_t effectiveCount = iniParamsFloatCount;
	while (effectiveCount > 0 && readWord(effectiveCount - 1u) == 0u)
		--effectiveCount;
	outBits.resize(effectiveCount);
	for (size_t i = 0; i < effectiveCount; ++i)
		outBits[i] = readWord(i);
}
} // namespace

uint64_t DX12GetResourceContentGeneration(const void *resourceIdentity)
{
	const void *key = CanonicalResourceIdentity(resourceIdentity);
	if (!key)
		return 0;
	AcquireSRWLockShared(&gResourceContentGenLock);
	const auto it = gResourceContentGenerations.find(key);
	const uint64_t gen = it != gResourceContentGenerations.end() ? it->second : 0;
	ReleaseSRWLockShared(&gResourceContentGenLock);
	return gen;
}

void DX12BumpResourceContentGeneration(const void *resourceIdentity)
{
	const void *key = CanonicalResourceIdentity(resourceIdentity);
	if (!key)
		return;
	AcquireSRWLockExclusive(&gResourceContentGenLock);
	gResourceContentGenerations[key] = ++gNextResourceContentGen;
	gResourceContentGenCount.store(gResourceContentGenerations.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&gResourceContentGenLock);
}

void DX12ForgetResourceContentGeneration(const void *resourceIdentity)
{
	if (!resourceIdentity || !gResourceContentGenCount.load(std::memory_order_acquire))
		return;
	const void *key = CanonicalResourceIdentity(resourceIdentity);
	if (!key)
		return;
	AcquireSRWLockExclusive(&gResourceContentGenLock);
	gResourceContentGenerations.erase(key);
	if (!gIniParamsBakeCache.empty()) {
		for (auto it = gIniParamsBakeCache.begin(); it != gIniParamsBakeCache.end();) {
			const auto &slots = it->second.slots;
			const bool referencesKey = std::any_of(slots.begin(), slots.end(),
				[key](const IniParamsBakeCacheSlotState &s) { return s.resourceKey == key; });
			if (referencesKey)
				it = gIniParamsBakeCache.erase(it);
			else
				++it;
		}
	}
	gResourceContentGenCount.store(gResourceContentGenerations.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&gResourceContentGenLock);
}

void DX12ClearResourceContentGenerations()
{
	AcquireSRWLockExclusive(&gResourceContentGenLock);
	gResourceContentGenerations.clear();
	gIniParamsBakeCache.clear();
	gResourceContentGenCount.store(0, std::memory_order_release);
	gIniParamsBakeCacheHits.store(0, std::memory_order_relaxed);
	ReleaseSRWLockExclusive(&gResourceContentGenLock);
}

bool DX12MatchIniParamsBakeCache(
	const void *deviceIdentity,
	UINT64 reloadGeneration,
	const std::wstring &sectionKey,
	uint64_t workSignature,
	const std::vector<std::pair<uint16_t, uint16_t>> &paramRanges,
	const float *iniParams,
	size_t iniParamsFloatCount,
	const std::vector<DX12BakeCacheResourceSlot> &slots)
{
	const void *devKey = CanonicalResourceIdentity(deviceIdentity);
	if (!devKey || sectionKey.empty() || slots.empty())
		return false;
	std::vector<uint32_t> currentBits;
	ExtractIniParamBits(paramRanges, iniParams, iniParamsFloatCount, currentBits);
	std::vector<const void *> canonicalSlotKeys(slots.size(), nullptr);
	for (size_t i = 0; i < slots.size(); ++i)
		canonicalSlotKeys[i] = CanonicalResourceIdentity(slots[i].resourceIdentity);

	AcquireSRWLockShared(&gResourceContentGenLock);
	const auto it = gIniParamsBakeCache.find(IniParamsBakeCacheKey{ devKey, sectionKey });
	bool matched = false;
	if (it != gIniParamsBakeCache.end()) {
		const auto &entry = it->second;
		if (entry.reloadGeneration == reloadGeneration &&
			entry.workSignature == workSignature &&
			entry.slots.size() == slots.size() &&
			entry.iniParamBits == currentBits) {
			matched = true;
			for (size_t i = 0; i < slots.size(); ++i) {
				const void *rk = canonicalSlotKeys[i];
				const auto genIt = rk ? gResourceContentGenerations.find(rk) : gResourceContentGenerations.end();
				const uint64_t curGen = genIt != gResourceContentGenerations.end() ? genIt->second : 0;
				const IniParamsBakeCacheSlotState curState{
					slots[i].tag, slots[i].isOutput, rk, slots[i].offsetOrExtra, curGen
				};
				if (!(entry.slots[i] == curState)) {
					matched = false;
					break;
				}
			}
		}
	}
	ReleaseSRWLockShared(&gResourceContentGenLock);
	if (matched)
		gIniParamsBakeCacheHits.fetch_add(1, std::memory_order_relaxed);
	return matched;
}

void DX12CommitIniParamsBakeCache(
	const void *deviceIdentity,
	UINT64 reloadGeneration,
	const std::wstring &sectionKey,
	uint64_t workSignature,
	const std::vector<std::pair<uint16_t, uint16_t>> &paramRanges,
	const float *iniParams,
	size_t iniParamsFloatCount,
	const std::vector<DX12BakeCacheResourceSlot> &slots)
{
	const void *devKey = CanonicalResourceIdentity(deviceIdentity);
	if (!devKey || sectionKey.empty() || slots.empty())
		return;
	IniParamsBakeCacheEntry entry;
	entry.reloadGeneration = reloadGeneration;
	entry.workSignature = workSignature;
	ExtractIniParamBits(paramRanges, iniParams, iniParamsFloatCount, entry.iniParamBits);
	entry.slots.resize(slots.size());
	for (size_t i = 0; i < slots.size(); ++i) {
		entry.slots[i].tag = slots[i].tag;
		entry.slots[i].isOutput = slots[i].isOutput;
		entry.slots[i].resourceKey = CanonicalResourceIdentity(slots[i].resourceIdentity);
		entry.slots[i].offsetOrExtra = slots[i].offsetOrExtra;
	}
	AcquireSRWLockExclusive(&gResourceContentGenLock);
	for (auto &s : entry.slots) {
		if (!s.resourceKey) {
			s.contentGen = 0;
			continue;
		}
		auto [genIt, inserted] = gResourceContentGenerations.try_emplace(s.resourceKey, 0ull);
		if (inserted || genIt->second == 0)
			genIt->second = ++gNextResourceContentGen;
		s.contentGen = genIt->second;
	}
	gIniParamsBakeCache[IniParamsBakeCacheKey{ devKey, sectionKey }] = std::move(entry);
	gResourceContentGenCount.store(gResourceContentGenerations.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&gResourceContentGenLock);
}

uint64_t DX12GetIniParamsBakeCacheHitCount()
{
	return gIniParamsBakeCacheHits.load(std::memory_order_relaxed);
}


// Exported upload-channel state for the ExecuteCommandLists wrapper: the game
// queue waits on the upload fence (GPU-side) before its next submit instead
// of the upload caller blocking on WaitForSingleObject.
bool DX12UploadChannelHasPendingWork()
{
	return DX12DdsTextureLoadUtils::s_uploadHasPending.load(
		std::memory_order_acquire);
}


void DX12UploadChannelWaitOnQueue(ID3D12CommandQueue *queue)
{
	if (!queue || !DX12UploadChannelHasPendingWork())
		return;
	// Reentry from the upload channel's own submission (it runs with
	// s_uploadLock held): taking the lock here would self-deadlock. The
	// upload queue also never needs to wait on its own fence - its work is
	// already ordered by the queue itself.
	if (DX12DdsTextureLoadUtils::t_uploadSubmitInLock)
		return;
	Microsoft::WRL::ComPtr<ID3D12Device> queueDevice;
	if (FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDevice))) || !queueDevice)
		return;
	IUnknown *deviceIdentity = DX12Wrapper::Unwrap(queueDevice.Get());
	AcquireSRWLockExclusive(&DX12DdsTextureLoadUtils::s_uploadLock);
	const UINT64 pendingValue = DX12DdsTextureLoadUtils::s_uploadPendingFenceValue;
	const bool hasPending = DX12DdsTextureLoadUtils::s_uploadHasPending.load(
		std::memory_order_relaxed);
	if (hasPending && pendingValue &&
	    DX12DdsTextureLoadUtils::s_uploadFence &&
	    DX12DdsTextureLoadUtils::s_uploadDevice == deviceIdentity) {
		const UINT64 completedValue =
			DX12DdsTextureLoadUtils::s_uploadFence->GetCompletedValue();
		if (completedValue != UINT64_MAX)
			DX12DdsTextureLoadUtils::ReleaseCompletedSlotResourcesLocked(completedValue);
		if (completedValue != UINT64_MAX && completedValue >= pendingValue) {
			// Upload landed; stop paying the Wait on later submits.
			DX12DdsTextureLoadUtils::s_uploadHasPending.store(
				false, std::memory_order_release);
			DX12DdsTextureLoadUtils::ClearUploadQueueWaitsLocked();
		} else {
			bool alreadyWaited = false;
			for (const DX12DdsTextureLoadUtils::UploadQueueWait &wait :
			     DX12DdsTextureLoadUtils::s_uploadQueueWaits) {
				if (wait.queue == queue && wait.fenceValue >= pendingValue) {
					alreadyWaited = true;
					break;
				}
			}
			if (!alreadyWaited && SUCCEEDED(queue->Wait(
					static_cast<ID3D12Fence*>(DX12Wrapper::Unwrap(DX12DdsTextureLoadUtils::s_uploadFence)),
					pendingValue))) {
				queue->AddRef();
				DX12DdsTextureLoadUtils::s_uploadQueueWaits.push_back(
					{ queue, pendingValue });
			}
		}
	}
	ReleaseSRWLockExclusive(&DX12DdsTextureLoadUtils::s_uploadLock);
}


void DX12UploadChannelDrainCompleted()
{
	DX12DdsTextureLoadUtils::DrainCompletedUploads();
}


ID3D12Device *AcquireModDevice(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return nullptr;

	ID3D12Device *device = nullptr;
	if (SUCCEEDED(commandList->GetDevice(IID_PPV_ARGS(&device))) && device)
		return device;
	return nullptr;
}


// Fast path: use pre-cached device pointer to avoid per-call COM QI overhead.
// The caller must ensure cachedDevice remains valid (device outlives command list per DX12 spec).
ID3D12Device *AcquireModDeviceFast(ID3D12GraphicsCommandList *commandList, ID3D12Device *cachedDevice)
{
	if (cachedDevice)
		return cachedDevice;
	return AcquireModDevice(commandList);
}


namespace {
struct StaticIndexBackend {
	using Device = ID3D12Device;
	using Owner = Microsoft::WRL::ComPtr<Device>;
	using Heap = Microsoft::WRL::ComPtr<ID3D12Heap>;
	using Resource = ID3D12Resource;
	using Desc = D3D12_RESOURCE_DESC;

	static auto Layout(Device *device, const Desc &desc)
	{
		return device->GetResourceAllocationInfo(0, 1, &desc);
	}

	static bool Create(Device *device, UINT64 bytes, Heap &heap)
	{
		D3D12_FEATURE_DATA_D3D12_OPTIONS16 options{};
		if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options, sizeof(options))) ||
			!options.GPUUploadHeapSupported)
			return false;
		D3D12_HEAP_DESC desc{};
		desc.Properties.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
		desc.Properties.CreationNodeMask = desc.Properties.VisibleNodeMask = 1;
		desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		desc.SizeInBytes = bytes;
		return SUCCEEDED(device->CreateHeap(&desc, IID_PPV_ARGS(&heap))) && heap;
	}

	static Resource *Place(Device *device, const Heap &heap, UINT64 offset, const Desc &desc, void *&mapped)
	{
		// Command lists can retain a buffer beyond eviction of its resident record.
		static constexpr GUID pin = {0x34731b4e,0x894d,0x4d3a,{0x83,0x03,0xb9,0x27,0x85,0xdf,0x5c,0x3b}};
		Microsoft::WRL::ComPtr<Resource> buffer;
		if (FAILED(device->CreatePlacedResource(heap.Get(), offset, &desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer))) ||
			!buffer || buffer->GetDesc().Width != desc.Width || !buffer->GetGPUVirtualAddress() ||
			FAILED(buffer->SetPrivateDataInterface(pin, heap.Get())))
			return nullptr;
		D3D12_RANGE noRead{};
		if (FAILED(buffer->Map(0, &noRead, &mapped)) || !mapped)
			return nullptr;
		return buffer.Detach();
	}
};
DX12StaticIndexPages<StaticIndexBackend> gStaticIndexPages;

bool IsStaticIndexFile(const Bunny::ResourceConfig &config)
{
	const auto &file = config.filename;
	return file.size() > 3 && _wcsicmp(file.c_str() + file.size() - 3, L".ib") == 0 &&
		config.data.empty() && !config.modeUav && !config.bufferUavBinding.value_or(false) &&
		!config.recordingComputeResource && !config.publishRecordingComputeBuffer &&
		!config.fullWriteComputeBuffer && !config.drawLocalAlias && !config.miscFlagsMask &&
		!(config.bindFlagsMask & ~static_cast<uint32_t>(CustomResourceBindFlags::INDEX_BUFFER));
}

unsigned StaticIndexStride(const std::wstring &type, DXGI_FORMAT format)
{
	if (_wcsicmp(type.c_str(), L"buffer") && _wcsicmp(type.c_str(), L"indexbuffer"))
		return 0;
	return format == DXGI_FORMAT_R16_UINT ? 2 : format == DXGI_FORMAT_R32_UINT ? 4 : 0;
}
}

void BuildLoadedBufferResource(
	ID3D12Device *device,
	const std::wstring &name,
	const Bunny::ResourceConfig &config,
	const std::wstring &baseDir,
	DX12ResidentResourceBuildResult *result)
{
	if (!result)
		return;
	result->name = name;
	result->resource.name = name;
	if (!device || name.empty()) {
		result->resource.failed = true;
		return;
	}

	std::vector<unsigned char> bytes;
	std::wstring path;
	const bool hasInitialData = !config.filename.empty() || !config.data.empty();
	if (hasInitialData && !LoadResourceBytes(config, baseDir, &bytes, &path)) {
		result->resource.failed = true;
		result->resource.path = path;
		DX12_LOG("DX12ResourceLoad",
			"\"status\":\"failed\",\"section\":\"%S\",\"reason\":\"read_failed\",\"path\":\"%S\"",
			config.section.c_str(), path.c_str());
		wchar_t status[512];
		swprintf_s(status, L"DX12 mod warning: failed to read resource\n%ls\n%ls",
			config.section.c_str(), path.c_str());
		DX12OverlayStatusState::SetWarning(status);
		return;
	}

	const auto layout = ResolveModBufferLayout(config, bytes.size());
	const UINT64 byteWidth = layout.byteWidth;
	if (byteWidth == 0 || byteWidth > SIZE_MAX) {
		result->resource.failed = true;
		result->resource.path = path;
		DX12_LOG("DX12ResourceLoad",
			"\"status\":\"failed\",\"section\":\"%S\",\"reason\":\"empty_resource\",\"path\":\"%S\"",
			config.section.c_str(), path.c_str());
		return;
	}

	D3D12_HEAP_PROPERTIES uploadHeap = {};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	uploadHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
	uploadHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
	uploadHeap.CreationNodeMask = 1;
	uploadHeap.VisibleNodeMask = 1;

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = byteWidth;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_UNKNOWN;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	ID3D12Resource *stagingUpload = nullptr;
	void *mapped = nullptr;
	if (result->generation && byteWidth == bytes.size() && IsStaticIndexFile(config)) {
		const unsigned stride = StaticIndexStride(config.type, layout.format);
		if (stride && byteWidth % stride == 0)
			stagingUpload = gStaticIndexPages.Try(device, desc, result->generation, result->resource.staticIndexPage, mapped);
	}
	const bool placed = stagingUpload != nullptr;
	HRESULT hr = S_OK;
	if (!placed)
		hr = device->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&stagingUpload));
	if (FAILED(hr) || !stagingUpload) {
		result->resource.failed = true;
		result->resource.path = path;
		DX12_LOG("DX12ResourceLoad",
			"\"status\":\"failed\",\"section\":\"%S\",\"reason\":\"create_failed\",\"hr\":\"0x%lx\",\"bytes\":%llu",
			config.section.c_str(), hr, static_cast<unsigned long long>(byteWidth));
		wchar_t status[512];
		swprintf_s(status, L"DX12 mod error: failed to create resource\n%ls hr=0x%lx",
			config.section.c_str(), hr);
		DX12OverlayStatusState::SetError(status);
		return;
	}

	const size_t copied = (std::min)(bytes.size(), static_cast<size_t>(byteWidth));
	D3D12_RANGE readRange = {};
	if (!placed)
		hr = stagingUpload->Map(0, &readRange, &mapped);
	if (SUCCEEDED(hr) && mapped) {
		if (copied)
			memcpy(mapped, bytes.data(), copied);
		if (byteWidth > copied)
			memset(static_cast<unsigned char*>(mapped) + copied, 0, static_cast<size_t>(byteWidth) - copied);
		stagingUpload->Unmap(0, nullptr);
	} else {
		stagingUpload->Release();
		result->resource.failed = true;
		result->resource.path = path;
		DX12_LOG("DX12ResourceLoad",
			"\"status\":\"failed\",\"section\":\"%S\",\"reason\":\"map_failed\",\"hr\":\"0x%lx\"",
			config.section.c_str(), hr);
		wchar_t status[512];
		swprintf_s(status, L"DX12 mod error: failed to map resource\n%ls hr=0x%lx",
			config.section.c_str(), hr);
		DX12OverlayStatusState::SetError(status);
		return;
	}

	const auto lowerType = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(config.type));
	const bool uavInitialShadow = hasInitialData &&
		(lowerType.starts_with(L"rw") || lowerType == L"appendstructuredbuffer" ||
		 lowerType == L"consumestructuredbuffer" || config.modeUav ||
		 (config.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0);
	// Keep a CPU copy for small static buffers (<= 64 KiB, max CBV window) or
	// initial-data RW/UAV buffers so inline root constants, CBV padding, record-time
	// dumps, and one-shot UAV initialization avoid stalls or command-list replay hazards.
	static constexpr UINT64 kImmutableCpuShadowLimit = 65536;
	if (byteWidth <= kImmutableCpuShadowLimit || uavInitialShadow) {
		auto shadow = std::make_shared<std::vector<unsigned char>>(static_cast<size_t>(byteWidth), 0u);
		if (copied)
			memcpy(shadow->data(), bytes.data(), copied);
		result->resource.immutableCpuBytes = std::move(shadow);
	}

	// Placed indices are already GPU-local. Upload other static Mod buffers into
	// DEFAULT in GENERIC_READ so PreSkin/IA/CS reads run at VRAM bandwidth.
	// Fall back to keeping stagingUpload only if the upload channel rejects a
	// foreign device or allocation fails.
	ID3D12Resource *resource = stagingUpload;
	D3D12_HEAP_PROPERTIES defaultHeap = {};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	defaultHeap.CreationNodeMask = 1;
	defaultHeap.VisibleNodeMask = 1;
	ID3D12Resource *defaultBuffer = nullptr;
	if (!placed && SUCCEEDED(device->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
			nullptr, IID_PPV_ARGS(&defaultBuffer))) && defaultBuffer) {
		if (DX12DdsTextureLoadUtils::ExecuteBufferUpload(
				device, defaultBuffer, stagingUpload, byteWidth, D3D12_RESOURCE_STATE_GENERIC_READ)) {
			stagingUpload->Release();
			resource = defaultBuffer;
		} else {
			defaultBuffer->Release();
		}
	}

	result->resource.resource = resource;
	result->resource.byteWidth = byteWidth;
	result->resource.stride = layout.stride;
	result->resource.structureStride = layout.structureStride;
	result->resource.allowBufferUav = config.bufferUavBinding.value_or(true);
	result->resource.allowRawBuffer =
		lowerType == L"byteaddressbuffer" || lowerType == L"rwbyteaddressbuffer" ||
		(config.miscFlagsMask & static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews)) != 0;
	result->resource.isAppendConsumeUav =
		lowerType == L"appendstructuredbuffer" || lowerType == L"consumestructuredbuffer";
	result->resource.hasInitialData = hasInitialData;
	result->resource.format = layout.format;
	result->resource.path = path;
	result->available = true;
	DX12_LOG("DX12ResourceLoad",
		"\"status\":\"loaded\",\"section\":\"%S\",\"name\":\"%S\",\"path\":\"%S\",\"bytes\":%llu,\"stride\":%u,\"format\":%u",
		config.section.c_str(), name.c_str(), path.c_str(),
		static_cast<unsigned long long>(byteWidth), result->resource.stride,
		static_cast<UINT>(result->resource.format));
}


static bool ReadLoadedBuffer(const DX12LoadedResource &buffer, DX12BufferProperties *properties)
{
	if (!buffer.resource || buffer.failed)
		return false;
	if (properties)
		*properties = {buffer.format, buffer.byteWidth, buffer.stride, buffer.structureStride};
	return true;
}

bool StoreLoadedResourceResultLocked(
	const std::wstring &name, UINT64 generation, DX12LoadedResource *loadedResource,
	ID3D12Resource **discardResource, DX12BufferProperties *properties)
{
	if (discardResource)
		*discardResource = nullptr;
	if (!loadedResource)
		return false;
	if (gReloadGeneration != generation) {
		if (discardResource)
			*discardResource = loadedResource->resource;
		return false;
	}
	auto inserted = gLoadedResources.emplace(name, *loadedResource);
	if (!inserted.second) {
		if (discardResource)
			*discardResource = loadedResource->resource;
	}
	return ReadLoadedBuffer(inserted.first->second, properties);
}


bool EnsureLoadedResourceForCommandList(ID3D12Device *device, const std::wstring &name, DX12BufferProperties *properties)
{
	if (!device || name.empty())
		return false;

	Bunny::ResourceConfig config;
	std::wstring baseDir;
	UINT64 generation = 0;
	// Read-only fast path first: once loaded, this availability check runs
	// per resource per draw on every recording thread. A shared lock keeps
	// those threads off the global exclusive gModLock (DX11 checks loaded
	// resources without taking a global write lock).
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto loaded = gLoadedResources.find(name);
	if (loaded != gLoadedResources.end()) {
		const bool available = ReadLoadedBuffer(loaded->second, properties);
		ReleaseSRWLockShared(&gModLock);
		return available;
	}
	ReleaseSRWLockShared(&gModLock);

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	// Another thread may have loaded the resource between the two
	// acquisitions; re-check before doing the (expensive) load.
	loaded = gLoadedResources.find(name);
	if (loaded != gLoadedResources.end()) {
		const bool available = ReadLoadedBuffer(loaded->second, properties);
		ReleaseSRWLockExclusive(&gModLock);
		return available;
	}
	auto configIt = gModResources.find(name);
	if (configIt == gModResources.end() || configIt->second.recordingComputeResource ||
		!ResourceConfigLooksLikeBuffer(configIt->second)) {
		ReleaseSRWLockExclusive(&gModLock);
		return false;
	}
	config = configIt->second;
	baseDir = gBaseDir;
	generation = gReloadGeneration;
	ReleaseSRWLockExclusive(&gModLock);

	DX12ResidentResourceBuildResult result;
	result.generation = generation;
	BuildLoadedBufferResource(device, name, config, baseDir, &result);

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	ID3D12Resource *discardResource = nullptr;
	const bool available = StoreLoadedResourceResultLocked(
		name, generation, &result.resource, &discardResource, properties);
	ReleaseSRWLockExclusive(&gModLock);
	if (discardResource)
		discardResource->Release();
	return available;
}


DX12LoadedResourceRead EnsureLoadedResourceForPreSkin(
	ID3D12Device *device, const std::wstring &name)
{
	if (!device || name.empty())
		return {};

	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto cached = gLoadedResources.find(name);
	if (cached != gLoadedResources.end()) {
		DX12LoadedResourceRead resource(
			cached->second.resource && !cached->second.failed ? &cached->second : nullptr);
		ReleaseSRWLockShared(&gModLock);
		return resource;
	}
	ReleaseSRWLockShared(&gModLock);

	if (!EnsureLoadedResourceForCommandList(device, name))
		return {};

	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto loaded = gLoadedResources.find(name);
	DX12LoadedResourceRead resource(loaded != gLoadedResources.end() &&
		loaded->second.resource && !loaded->second.failed ? &loaded->second : nullptr);
	ReleaseSRWLockShared(&gModLock);
	return resource;
}


bool SupportsModBufferView(ID3D12Device *device, DXGI_FORMAT format, bool writable)
{
	if (format == DXGI_FORMAT_UNKNOWN)
		return true;
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
		!(support.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER))
		return false;
	return !writable || ((support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
		(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE));
}

bool EnsureResourceUavLocked(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	DX12LoadedResource *resource, UINT elementStride, UINT64 minByteWidth,
	bool allowInactiveExplicitMatchCs,
	const std::unordered_set<std::wstring> *activePreSkinSections,
	DXGI_FORMAT format,
	bool rawView)
{
	if (!device || !commandList || !resource || !resource->resource || !resource->allowBufferUav)
		return false;
	if (!allowInactiveExplicitMatchCs &&
	    (!activePreSkinSections ||
	     ResourceBlockedByInactiveExplicitMatchCsLocked(resource->name, *activePreSkinSections)))
		return false;
	const bool useRaw = (rawView || resource->allowRawBuffer) &&
		(format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_R32_TYPELESS);
	if (useRaw) {
		format = DXGI_FORMAT_R32_TYPELESS;
		elementStride = 4;
	} else if (format != DXGI_FORMAT_UNKNOWN)
		elementStride = DX12PsoInputLayoutUtils::FormatSize(format);
	else if (!elementStride)
		elementStride = resource->stride ? resource->stride : 4;
	if (!elementStride)
		return false;
	const UINT64 uavByteWidth = (std::max)(resource->byteWidth, minByteWidth);
	if (resource->uavHeap && resource->uavResource &&
	    resource->uavByteWidth >= uavByteWidth &&
	    resource->uavStride == elementStride && resource->uavFormat == format &&
		resource->uavRaw == useRaw)
		return true;
	if (!useRaw && format != DXGI_FORMAT_UNKNOWN &&
		(!SupportsModBufferView(device, format, true) || uavByteWidth < elementStride))
		return false;
	if (useRaw && uavByteWidth < 4)
		return false;

	// Two compatible view formats can address the same working buffer.
	// Rebuild its CPU descriptor without resetting values written by the GPU.
	const bool reuseBuffer = resource->uavResource &&
		resource->uavByteWidth >= uavByteWidth && resource->uavStride == elementStride;
	const UINT64 capacity = reuseBuffer ? resource->uavByteWidth : uavByteWidth;

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = 1;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	heapDesc.NodeMask = 0;

	ID3D12DescriptorHeap *heap = nullptr;
	HRESULT hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap));
	if (FAILED(hr) || !heap) {
		return false;
	}

	ID3D12Resource *uavResource = resource->uavResource;
	ID3D12Resource *uavCounter = resource->uavCounterResource;
	bool needCounter = resource->isAppendConsumeUav && !useRaw && format == DXGI_FORMAT_UNKNOWN;
	if (!needCounter && !useRaw && format == DXGI_FORMAT_UNKNOWN && !resource->name.empty()) {
		if (const auto cfgIt = gModResources.find(resource->name); cfgIt != gModResources.end()) {
			const auto lt = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(cfgIt->second.type));
			if (lt == L"appendstructuredbuffer" || lt == L"consumestructuredbuffer") {
				resource->isAppendConsumeUav = true;
				needCounter = true;
			}
		}
	}
	bool newCounterCreated = false;
	if (needCounter && !uavCounter) {
		D3D12_HEAP_PROPERTIES counterHeap = {};
		counterHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		counterHeap.CreationNodeMask = 1;
		counterHeap.VisibleNodeMask = 1;

		D3D12_RESOURCE_DESC counterDesc = {};
		counterDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		counterDesc.Width = D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
		counterDesc.Height = 1;
		counterDesc.DepthOrArraySize = 1;
		counterDesc.MipLevels = 1;
		counterDesc.Format = DXGI_FORMAT_UNKNOWN;
		counterDesc.SampleDesc.Count = 1;
		counterDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		counterDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		hr = device->CreateCommittedResource(
			&counterHeap, D3D12_HEAP_FLAG_NONE, &counterDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			nullptr, IID_PPV_ARGS(&uavCounter));
		if (FAILED(hr) || !uavCounter) {
			heap->Release();
			return false;
		}
		newCounterCreated = true;
	}
	if (!reuseBuffer) {
		D3D12_HEAP_PROPERTIES heapProps = {};
		heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
		heapProps.CreationNodeMask = 1;
		heapProps.VisibleNodeMask = 1;

		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = capacity;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_UNKNOWN;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		const bool hasCpuInit = resource->immutableCpuBytes && !resource->immutableCpuBytes->empty();
		const bool hasUploadInit = resource->resource != nullptr;
		const UINT64 initCopyBytes = (resource->hasInitialData && resource->byteWidth > 0 &&
			(hasCpuInit || hasUploadInit)) ?
			(std::min)(capacity, resource->byteWidth) : 0u;
		const D3D12_RESOURCE_STATES initialState = initCopyBytes > 0 ?
			D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

		uavResource = nullptr;
		hr = device->CreateCommittedResource(
			&heapProps, D3D12_HEAP_FLAG_NONE, &desc, initialState,
			nullptr, IID_PPV_ARGS(&uavResource));
		if (FAILED(hr) || !uavResource) {
			if (newCounterCreated && uavCounter)
				uavCounter->Release();
			heap->Release();
			return false;
		}
		if (initCopyBytes > 0) {
			bool uploaded = false;
			if (hasCpuInit) {
				D3D12_HEAP_PROPERTIES upHeap = {};
				upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
				upHeap.CreationNodeMask = 1;
				upHeap.VisibleNodeMask = 1;
				D3D12_RESOURCE_DESC upDesc = desc;
				upDesc.Width = initCopyBytes;
				upDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
				ID3D12Resource *staging = nullptr;
				if (SUCCEEDED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
						D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging))) && staging) {
					void *mapped = nullptr;
					D3D12_RANGE noRead{};
					if (SUCCEEDED(staging->Map(0, &noRead, &mapped)) && mapped) {
						const size_t n = (std::min)(static_cast<size_t>(initCopyBytes), resource->immutableCpuBytes->size());
						memcpy(mapped, resource->immutableCpuBytes->data(), n);
						if (initCopyBytes > n)
							memset(static_cast<unsigned char *>(mapped) + n, 0, static_cast<size_t>(initCopyBytes) - n);
						staging->Unmap(0, nullptr);
						uploaded = DX12DdsTextureLoadUtils::ExecuteBufferUpload(
							device, uavResource, staging, initCopyBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					}
					staging->Release();
				}
			} else if (hasUploadInit) {
				uploaded = DX12DdsTextureLoadUtils::ExecuteBufferUpload(
					device, uavResource, resource->resource, initCopyBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			}
			if (!uploaded) {
				uavResource->Release();
				if (newCounterCreated && uavCounter)
					uavCounter->Release();
				heap->Release();
				return false;
			}
		}
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Format = useRaw ? DXGI_FORMAT_R32_TYPELESS : format;
	uavDesc.Buffer.FirstElement = 0;
	uavDesc.Buffer.StructureByteStride = (!useRaw && format == DXGI_FORMAT_UNKNOWN) ? elementStride : 0;
	uavDesc.Buffer.NumElements = static_cast<UINT>(
		(std::min)(capacity / elementStride, static_cast<UINT64>(UINT_MAX)));
	uavDesc.Buffer.CounterOffsetInBytes = 0;
	uavDesc.Buffer.Flags = useRaw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;

	const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
	device->CreateUnorderedAccessView(uavResource, needCounter ? uavCounter : nullptr, &uavDesc, cpu);
	if (resource->uavHeap)
		RetirePreSkinDescriptorHeap(resource->uavHeap);
	if (!reuseBuffer) {
		if (resource->uavResource)
			RetirePreSkinResourceForCommandList(commandList, resource->uavResource);
		resource->uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		std::atomic_ref(resource->uavGpuSubmitted).store(0u, std::memory_order_release);
		std::atomic_ref(resource->uavDirtyOnList).store(nullptr, std::memory_order_release);
	}
	if (newCounterCreated)
		resource->uavCounterResource = uavCounter;
	resource->uavCpu = cpu;
	resource->uavHeap = heap;
	// A Present draw can concurrently check whether the immutable upload is still authoritative.
	std::atomic_ref(resource->uavResource).store(uavResource, std::memory_order_release);
	resource->uavByteWidth = capacity;
	resource->uavStride = elementStride;
	resource->uavFormat = format;
	resource->uavRaw = useRaw;
	return true;
}


bool EnsureResourceSrvLocked(
	ID3D12Device *device, DX12LoadedResource *resource, UINT elementStride,
	UINT64 minByteWidth, DXGI_FORMAT format, DX12LoadedSrvView *view, bool rawView)
{
	if (!device || !resource || !resource->resource)
		return false;
	static std::array<std::mutex, 64> viewLocks;
	const auto shard = (reinterpret_cast<UINT_PTR>(resource) >> 4) % viewLocks.size();
	const std::lock_guard lock(viewLocks[shard]);
	const bool useRaw = (rawView || resource->allowRawBuffer) &&
		(format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_R32_TYPELESS);
	if (useRaw) {
		format = DXGI_FORMAT_R32_TYPELESS;
		elementStride = 4;
	} else if (format != DXGI_FORMAT_UNKNOWN)
		elementStride = DX12PsoInputLayoutUtils::FormatSize(format);
	else if (!elementStride)
		elementStride = resource->stride ? resource->stride : 4;
	if (!elementStride)
		return false;
	// A widened pre-skin backing still exposes only the declared elements.
	const UINT elements = static_cast<UINT>(
		(std::min)(resource->byteWidth / elementStride, static_cast<UINT64>(UINT_MAX)));
	const auto captureView = [&]() {
		if (view) {
			view->stride = elementStride;
			view->elements = elements;
			view->cpu = resource->srvCpu;
			view->heap = resource->srvHeap;
			view->resource = resource->srvResource ? resource->srvResource : resource->resource;
		}
		return true;
	};
	const UINT64 srvByteWidth = (std::max)(resource->byteWidth, minByteWidth);
	if (resource->srvHeap && resource->srvCpu.ptr &&
	    resource->srvStride == elementStride && resource->srvByteWidth >= srvByteWidth &&
		resource->srvFormat == format && resource->srvRaw == useRaw)
		return captureView();
	if (!useRaw && format != DXGI_FORMAT_UNKNOWN &&
		(!SupportsModBufferView(device, format, false) || resource->byteWidth < elementStride))
		return false;
	if (useRaw && resource->byteWidth < 4)
		return false;

	if (resource->srvHeap) {
		resource->srvHeap->Release();
		resource->srvHeap = nullptr;
	}
	if (resource->srvResource) {
		resource->srvResource->Release();
		resource->srvResource = nullptr;
	}
	resource->srvCpu = {};
	resource->srvStride = 0;
	resource->srvFormat = DXGI_FORMAT_UNKNOWN;
	resource->srvByteWidth = 0;

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = 1;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	heapDesc.NodeMask = 0;

	ID3D12DescriptorHeap *heap = nullptr;
	HRESULT hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap));
	if (FAILED(hr) || !heap) {
		return false;
	}

	ID3D12Resource *srvBacking = resource->resource;
	if (srvByteWidth > resource->byteWidth) {
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = srvByteWidth;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_UNKNOWN;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		// Widen on GPU into a zero-initialized DEFAULT-heap buffer to avoid
		// both UPLOAD-heap PCIe reads and CPU readback from write-combined memory.
		D3D12_HEAP_PROPERTIES defaultHeap = {};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		defaultHeap.CreationNodeMask = 1;
		defaultHeap.VisibleNodeMask = 1;
		ID3D12Resource *widenedDefault = nullptr;
		bool widenedReady = false;
		if (SUCCEEDED(device->CreateCommittedResource(
				&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr, IID_PPV_ARGS(&widenedDefault))) && widenedDefault) {
			if (DX12DdsTextureLoadUtils::ExecuteBufferUpload(
					device, widenedDefault, resource->resource, resource->byteWidth,
					D3D12_RESOURCE_STATE_GENERIC_READ)) {
				srvBacking = widenedDefault;
				widenedReady = true;
			} else {
				widenedDefault->Release();
			}
		}

		if (!widenedReady) {
			D3D12_HEAP_PROPERTIES uploadHeap = {};
			uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
			uploadHeap.CreationNodeMask = 1;
			uploadHeap.VisibleNodeMask = 1;
			hr = device->CreateCommittedResource(
				&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
				nullptr, IID_PPV_ARGS(&srvBacking));
			if (FAILED(hr) || !srvBacking) {
				heap->Release();
				return false;
			}
			void *dst = nullptr;
			D3D12_RANGE dstReadRange = {};
			hr = srvBacking->Map(0, &dstReadRange, &dst);
			if (FAILED(hr) || !dst) {
				srvBacking->Release();
				heap->Release();
				return false;
			}
			memset(dst, 0, static_cast<size_t>(srvByteWidth));
			bool copiedSource = false;
			if (resource->immutableCpuBytes && resource->immutableCpuBytes->size() >= resource->byteWidth) {
				memcpy(dst, resource->immutableCpuBytes->data(), static_cast<size_t>(resource->byteWidth));
				copiedSource = true;
			} else {
				void *src = nullptr;
				D3D12_RANGE srcReadRange = { 0, static_cast<SIZE_T>(resource->byteWidth) };
				if (SUCCEEDED(resource->resource->Map(0, &srcReadRange, &src)) && src) {
					memcpy(dst, src, static_cast<size_t>(resource->byteWidth));
					D3D12_RANGE srcWrittenRange = {};
					resource->resource->Unmap(0, &srcWrittenRange);
					copiedSource = true;
				}
			}
			srvBacking->Unmap(0, nullptr);
			if (!copiedSource) {
				srvBacking->Release();
				heap->Release();
				return false;
			}
		}
		resource->srvResource = srvBacking;
	}

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srvDesc.Format = useRaw ? DXGI_FORMAT_R32_TYPELESS : format;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Buffer.FirstElement = 0;
	srvDesc.Buffer.NumElements = elements;
	srvDesc.Buffer.StructureByteStride = (!useRaw && format == DXGI_FORMAT_UNKNOWN) ? elementStride : 0;
	srvDesc.Buffer.Flags = useRaw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;

	resource->srvCpu = heap->GetCPUDescriptorHandleForHeapStart();
	device->CreateShaderResourceView(srvBacking, &srvDesc, resource->srvCpu);
	resource->srvHeap = heap;
	resource->srvStride = elementStride;
	resource->srvFormat = format;
	resource->srvRaw = useRaw;
	resource->srvByteWidth = srvByteWidth;
	return captureView();
}

static void RetireStaticViews(DX12LoadedResource &resource);
namespace { inline UINT64 CurrentPresentCountU64() noexcept; }
static std::atomic<UINT64> gDynamicRtPayloadVersion{1};

static void ReleaseCopyDescVariantObjects(DX12CopyDescVariant &v)
{
	if (v.rtvHeap) {
		RetirePreSkinDescriptorHeap(v.rtvHeap);
		v.rtvHeap = nullptr;
	}
	v.rtvCpu = {};
	if (v.dsvHeap) {
		RetirePreSkinDescriptorHeap(v.dsvHeap);
		v.dsvHeap = nullptr;
	}
	v.dsvCpu = {};
	if (v.primaryTextureView) {
		if (ID3D12Resource *res = v.primaryTextureView->resource.Get()) {
			res->AddRef();
			RetirePreSkinResource(res);
		}
		if (ID3D12DescriptorHeap *hp = v.primaryTextureView->heap.Get()) {
			hp->AddRef();
			RetirePreSkinDescriptorHeap(hp);
		}
		v.primaryTextureView.reset();
	}
}

static void SyncActiveHeapsToCopyDescVariantLocked(DX12LoadedResource &entry)
{
	if (entry.copyDescVariants.empty() || !entry.primaryTextureView)
		return;
	for (auto &v : entry.copyDescVariants) {
		if (v.primaryTextureView == entry.primaryTextureView) {
			if (!v.rtvHeap && entry.rtvHeap) {
				entry.rtvHeap->AddRef();
				v.rtvHeap = entry.rtvHeap;
				v.rtvCpu = entry.rtvCpu;
			}
			if (!v.dsvHeap && entry.dsvHeap) {
				entry.dsvHeap->AddRef();
				v.dsvHeap = entry.dsvHeap;
				v.dsvCpu = entry.dsvCpu;
			}
			break;
		}
	}
}

static void ActivateCopyDescVariantLocked(
	DX12LoadedResource &entry,
	DX12CopyDescVariant &v,
	const DX12CapturedTextureRange &range,
	UINT64 savePresent)
{
	SyncActiveHeapsToCopyDescVariantLocked(entry);
	for (auto &heapIt : entry.drawSrvCompatibleHeaps) {
		if (heapIt.second)
			RetirePreSkinDescriptorHeap(heapIt.second);
	}
	entry.drawSrvCompatibleHeaps.clear();
	entry.drawSrvCompatibleCpus.clear();
	RetireStaticViews(entry);

	// Drop entry's COM refs safely: release directly only when a live pooled
	// variant still retains the object; otherwise retire on the fence queue so
	// switching away from a non-pooled or evicted object can never GPU-UAF.
	auto variantRetainsTexture = [&](ID3D12Resource *res) {
		for (const auto &pv : entry.copyDescVariants) {
			if (pv.primaryTextureView && pv.primaryTextureView->resource.Get() == res)
				return true;
		}
		return false;
	};
	auto variantRetainsSrvHeap = [&](ID3D12DescriptorHeap *hp) {
		for (const auto &pv : entry.copyDescVariants) {
			if (pv.primaryTextureView && pv.primaryTextureView->heap.Get() == hp)
				return true;
		}
		return false;
	};
	auto variantRetainsRtvHeap = [&](ID3D12DescriptorHeap *hp) {
		for (const auto &pv : entry.copyDescVariants) {
			if (pv.rtvHeap == hp)
				return true;
		}
		return false;
	};
	auto variantRetainsDsvHeap = [&](ID3D12DescriptorHeap *hp) {
		for (const auto &pv : entry.copyDescVariants) {
			if (pv.dsvHeap == hp)
				return true;
		}
		return false;
	};
	if (entry.drawSrvTextureResource) {
		if (variantRetainsTexture(entry.drawSrvTextureResource))
			entry.drawSrvTextureResource->Release();
		else
			RetirePreSkinResource(entry.drawSrvTextureResource);
		entry.drawSrvTextureResource = nullptr;
	}
	if (entry.drawSrvHeap) {
		if (variantRetainsSrvHeap(entry.drawSrvHeap))
			entry.drawSrvHeap->Release();
		else
			RetirePreSkinDescriptorHeap(entry.drawSrvHeap);
		entry.drawSrvHeap = nullptr;
	}
	if (entry.rtvHeap) {
		if (variantRetainsRtvHeap(entry.rtvHeap))
			entry.rtvHeap->Release();
		else
			RetirePreSkinDescriptorHeap(entry.rtvHeap);
		entry.rtvHeap = nullptr;
	}
	if (entry.dsvHeap) {
		if (variantRetainsDsvHeap(entry.dsvHeap))
			entry.dsvHeap->Release();
		else
			RetirePreSkinDescriptorHeap(entry.dsvHeap);
		entry.dsvHeap = nullptr;
	}
	entry.rtvCpu = {};
	entry.dsvCpu = {};
	entry.drawSrvCpu = {};

	entry.path = L"<captured>";
	entry.drawSrvWidth = static_cast<UINT>(v.width);
	entry.drawSrvHeight = v.height;
	entry.drawSrvMipLevels = v.mipLevels;
	entry.drawSrvFormat = v.srvFormat;
	entry.drawSrvDimension = v.srvDimension;
	entry.capturedTexture = range;
	entry.primaryTextureView = v.primaryTextureView;
	v.lastUsedPresent = savePresent;
	entry.TouchLastUsedPresent(savePresent);
	if (v.primaryTextureView) {
		v.primaryTextureView->TouchLastUsedPresent(savePresent);
		v.primaryTextureView->resource.CopyTo(&entry.drawSrvTextureResource);
		v.primaryTextureView->heap.CopyTo(&entry.drawSrvHeap);
		entry.drawSrvCpu = v.primaryTextureView->cpu;
	}
	if (v.rtvHeap) {
		v.rtvHeap->AddRef();
		entry.rtvHeap = v.rtvHeap;
		entry.rtvCpu = v.rtvCpu;
	}
	if (v.dsvHeap) {
		v.dsvHeap->AddRef();
		entry.dsvHeap = v.dsvHeap;
		entry.dsvCpu = v.dsvCpu;
	}
}

static bool CopyDescVariantMatches(
	const DX12CopyDescVariant &v,
	ID3D12Device *device,
	const D3D12_RESOURCE_DESC &desc,
	const D3D12_SHADER_RESOURCE_VIEW_DESC &srvView)
{
	return v.primaryTextureView &&
		v.primaryTextureView->resource &&
		v.device == device &&
		v.width == desc.Width &&
		v.height == desc.Height &&
		v.depthOrArraySize == desc.DepthOrArraySize &&
		v.mipLevels == desc.MipLevels &&
		v.resourceFormat == desc.Format &&
		v.srvFormat == srvView.Format &&
		v.srvDimension == srvView.ViewDimension &&
		v.sampleCount == desc.SampleDesc.Count &&
		v.sampleQuality == desc.SampleDesc.Quality &&
		v.flags == desc.Flags;
}

std::shared_ptr<const DX12TextureView> DX12TryAcquireNamedCopyDescVariant(
	ID3D12Device *device, const std::wstring &name, UINT64 generation,
	const D3D12_RESOURCE_DESC &desc, const D3D12_SHADER_RESOURCE_VIEW_DESC &srvView)
{
	if (!device || name.empty())
		return {};
	const UINT64 curPresent = CurrentPresentCountU64();
	std::shared_ptr<const DX12TextureView> matched;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (generation == gReloadGeneration) {
		const auto it = gLoadedResources.find(name);
		if (it != gLoadedResources.end()) {
			for (const auto &v : it->second.copyDescVariants) {
				if (CopyDescVariantMatches(v, device, desc, srvView)) {
					matched = v.primaryTextureView;
					matched->TouchLastUsedPresent(curPresent);
					break;
				}
			}
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return matched;
}

bool DX12HasNamedCopyDescVariants(const std::wstring &name)
{
	if (name.empty())
		return false;
	bool hasAny = false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto it = gLoadedResources.find(name);
	if (it != gLoadedResources.end())
		hasAny = !it->second.copyDescVariants.empty();
	ReleaseSRWLockShared(&gModLock);
	return hasAny;
}

ID3D12Resource *DX12GetNamedActiveTextureResource(const std::wstring &name)
{
	if (name.empty())
		return nullptr;
	ID3D12Resource *active = nullptr;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto it = gLoadedResources.find(name);
	if (it != gLoadedResources.end()) {
		active = it->second.drawSrvTextureResource;
		if (!active && it->second.primaryTextureView)
			active = it->second.primaryTextureView->resource.Get();
	}
	ReleaseSRWLockShared(&gModLock);
	return active;
}

bool DX12ReplayCopyDescFromCallerRt0(
	ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime, const std::wstring &name, UINT64 generation,
	ID3D12Resource **outActivatedResource)
{
	if (outActivatedResource)
		*outActivatedResource = nullptr;
	if (!device || !list || name.empty())
		return false;
	const auto meta = runtime.callerOutputs.Metadata();
	if (!meta || meta->empty() || !(*meta)[0].tracked || !(*meta)[0].retainedResource)
		return false;
	ID3D12Resource *rt0Res = (*meta)[0].retainedResource.get();
	D3D12_RESOURCE_DESC desc{};
	D3D12_SHADER_RESOURCE_VIEW_DESC srvView{};
	if (!DX12BuildCopyDescSpecsForCallerRt0(rt0Res, (*meta)[0].descriptor.viewFormat, name, desc, srvView))
		return false;

	const UINT64 curPresent = CurrentPresentCountU64();
	std::shared_ptr<const DX12TextureView> activatedView;
	{
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
		if (generation != gReloadGeneration) {
			ReleaseSRWLockExclusive(&gModLock);
			return false;
		}
		auto it = gLoadedResources.find(name);
		if (it == gLoadedResources.end() || it->second.copyDescVariants.empty()) {
			ReleaseSRWLockExclusive(&gModLock);
			return false;
		}
		auto &entry = it->second;
		DX12CopyDescVariant *matchedVar = nullptr;
		for (auto &v : entry.copyDescVariants) {
			if (CopyDescVariantMatches(v, device, desc, srvView)) {
				matchedVar = &v;
				break;
			}
		}
		if (!matchedVar || !matchedVar->primaryTextureView || !matchedVar->primaryTextureView->resource) {
			ReleaseSRWLockExclusive(&gModLock);
			return false;
		}
		if (entry.primaryTextureView != matchedVar->primaryTextureView) {
			const auto physical = matchedVar->primaryTextureView->resource->GetDesc();
			DX12CapturedTextureRange range;
			if (matchedVar->primaryTextureView->desc.Format == DXGI_FORMAT_UNKNOWN ||
				!range.Set(physical, matchedVar->primaryTextureView->desc, matchedVar->primaryTextureView->gameAllocation)) {
				ReleaseSRWLockExclusive(&gModLock);
				return false;
			}
			ActivateCopyDescVariantLocked(entry, *matchedVar, range, curPresent);
		} else {
			matchedVar->lastUsedPresent = curPresent;
			entry.TouchLastUsedPresent(curPresent);
			matchedVar->primaryTextureView->TouchLastUsedPresent(curPresent);
		}
		if (gResourceAliases.HasAny())
			gResourceAliases.Remove(name);
		activatedView = matchedVar->primaryTextureView;
		ReleaseSRWLockExclusive(&gModLock);
	}
	if (activatedView && activatedView->resource) {
		if (outActivatedResource)
			*outActivatedResource = activatedView->resource.Get();
		DX12BumpResourceContentGeneration(activatedView->resource.Get());
		auto *mutState = const_cast<DX12SimulateContext *>(&runtime);
		DX12RetainRecordedPipelineObject(list, mutState, activatedView->resource.Get());
		DX12ForgetRecordingBufferSnapshot(list, name);
	}
	return true;
}

void DX12InvalidateLoadedResourceViews(const std::wstring &name)
{
	if (name.empty())
		return;
	const std::wstring resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(name) : name;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	if (const auto it = gLoadedResources.find(resolved); it != gLoadedResources.end()) {
		auto &res = it->second;
		if (res.resource)
			DX12BumpResourceContentGeneration(res.resource);
		if (res.uavResource)
			DX12BumpResourceContentGeneration(res.uavResource);
		if (res.srvResource)
			DX12BumpResourceContentGeneration(res.srvResource);
		if (res.primaryTextureView && res.primaryTextureView->resource)
			DX12BumpResourceContentGeneration(res.primaryTextureView->resource.Get());
		if (res.srvHeap) {
			RetirePreSkinDescriptorHeap(res.srvHeap);
			res.srvHeap = nullptr;
			res.srvCpu = {};
			res.srvStride = 0;
			res.srvFormat = DXGI_FORMAT_UNKNOWN;
			res.srvRaw = false;
			res.srvByteWidth = 0;
		}
		for (auto &heapEntry : res.drawSrvCompatibleHeaps) {
			if (heapEntry.second)
				RetirePreSkinDescriptorHeap(heapEntry.second);
		}
		res.drawSrvCompatibleHeaps.clear();
		res.drawSrvCompatibleCpus.clear();
		RetireStaticViews(res);
		if (!res.copyDescVariants.empty()) {
			gDynamicRtPayloadVersion.fetch_add(1, std::memory_order_release);
			for (auto &v : res.copyDescVariants)
				ReleaseCopyDescVariantObjects(v);
			res.copyDescVariants.clear();
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
}



bool FindReplacementResourceNameForVlrLocked(
	const DX12VertexLimitRaiseConfig &vlr, std::wstring *resourceName)
{
	if (resourceName)
		resourceName->clear();
	for (const std::wstring &name : gVlrResourceCandidates) {
		auto configIt = gModResources.find(name);
		if (configIt == gModResources.end() || configIt->second.recordingComputeResource)
			continue;
		const Bunny::ResourceConfig &config = configIt->second;
		if (config.hasStride && vlr.overrideByteStride &&
		    config.stride != vlr.overrideByteStride)
			continue;
		if (resourceName)
			*resourceName = name;
		return true;
	}
	return false;
}


bool ProducerMatchesAnyVlr(
	const DX12ComputeUavProducer &producer, uint64_t computeShaderHash,
	DX12VertexLimitRaiseConfig *match)
{
	for (const DX12VertexLimitRaiseConfig &vlr : gVertexLimitRaiseConfigs) {
		if (vlr.hasMatchCs && vlr.matchCs != computeShaderHash)
			continue;
		// Also skip if config doesn't match but vlr was derived from hash
		if (!vlr.hasMatchCs)
			continue;
		if (!ProducerMatchesReplacementTarget(producer, vlr))
			continue;
		if (match)
			*match = vlr;
		return true;
	}
	return false;
}


bool ResourceMatchesVlrTarget(
	const DX12LoadedResource &resource, const DX12VertexLimitRaiseConfig &vlr)
{
	if (!vlr.overrideByteWidth)
		return false;
	if (resource.byteWidth < vlr.overrideByteWidth)
		return false;
	if (vlr.overrideByteStride && resource.stride &&
	    resource.stride != vlr.overrideByteStride)
		return false;
	return true;
}


namespace {
std::atomic<UINT64> gLoadedResourcesEraseEpoch{1};
std::atomic<UINT64> gVramEvictionVersion{1};
std::atomic<bool> gHasEvictableFileTextures{false};
std::atomic<UINT64> gLastEvictCheckPresent{0};
std::mutex gVramScanMutex;
DX12VramPressureCache gVramPressureCache;

constexpr UINT64 kVramEvictCheckIntervalPresents = 120ull;
constexpr UINT64 kVramEvictNormalIdleMs = 1200000ull; // 20 minutes when VRAM has ample headroom (keeps entire dungeon squad & skill forms resident)
constexpr UINT64 kVramEvictAmpleSoftCapIdleMs = 300000ull; // 5 minutes for soft-cap trim when process VRAM < 70% budget
constexpr UINT64 kVramEvictModerateIdlePresents = 3600ull; // ~45-60s under 70%-78% moderate VRAM band or unknown DXGI budget
constexpr UINT64 kVramEvictModerateIdleMs = 60000ull;
constexpr UINT64 kVramEvictPressureIdlePresents = 1200ull; // ~15-20s under >=78% DXGI VRAM pressure
constexpr UINT64 kVramEvictPressureIdleMs = 20000ull;
constexpr UINT64 kVramEvictCriticalIdlePresents = 300ull; // fast eviction only under >=86% GPU budget emergency
constexpr UINT64 kVramEvictableSoftCapMinBytes = 2560ull * 1024ull * 1024ull; // 2.5 GiB floor
constexpr UINT64 kVramEvictableSoftCapMaxBytes = 6656ull * 1024ull * 1024ull; // 6.5 GiB ceiling

inline UINT64 ComputeEffectiveVramSoftCapBytes(UINT64 budgetBytes) noexcept
{
	if (budgetBytes == 0)
		return kVramEvictableSoftCapMinBytes;
	const UINT64 scaled = (budgetBytes * 45ull) / 100ull;
	return (std::clamp)(scaled, kVramEvictableSoftCapMinBytes, kVramEvictableSoftCapMaxBytes);
}

std::unordered_map<std::wstring, std::pair<UINT64, UINT64>> gEvictLastActiveState;
std::atomic<UINT64> gVramEvictTestClockOffsetMs{0};

inline UINT64 CurrentVramEvictTickMs() noexcept
{
	return GetTickCount64() + gVramEvictTestClockOffsetMs.load(std::memory_order_relaxed);
}

std::atomic<UINT64> gVramDiagEvictRuns{0};
std::atomic<UINT64> gVramDiagEvictTotalCount{0};
std::atomic<UINT64> gVramDiagEvictTotalBytes{0};
std::atomic<UINT64> gVramDiagLastProcessUsageBytes{0};
std::atomic<UINT64> gVramDiagLastBudgetBytes{0};
inline UINT64 CurrentPresentCountU64() noexcept
{
	return static_cast<UINT64>(static_cast<uint32_t>(DX12RuntimeState::GetPresentCount()));
}

inline bool IsRecordEligibleForEviction(const DX12LoadedResource &rec) noexcept
{
	return rec.evictableFileTexture &&
		!rec.failed &&
		rec.drawSrvTextureResource != nullptr &&
		rec.primaryTextureView &&
		rec.primaryTextureView->isFileTexture &&
		!rec.resource &&
		!rec.uavResource &&
		!rec.uavCounterResource &&
		!rec.srvResource &&
		!rec.drawSrvUploadResource &&
		!rec.rtvHeap &&
		!rec.dsvHeap &&
		!rec.soBuffer &&
		!rec.soCounter &&
		rec.capturedTexture.allocation == 0 &&
		!rec.path.empty() &&
		rec.path != L"<captured>" &&
		rec.path != L"<render_target>" &&
		rec.path != L"<depth_stencil>";
}

struct EvictCandidate {
	std::wstring key;
	UINT64 lastUsedPresent = 0;
	UINT64 idlePresents = 0;
	UINT64 idleMs = 0;
	UINT64 estimatedVramBytes = 0;
};

bool QueryProcessLocalVram(ID3D12Device *device, DXGI_QUERY_VIDEO_MEMORY_INFO *outInfo)
{
	if (!outInfo)
		return false;
	*outInfo = {};
	if (!device)
		return false;
	// Query on demand (at most once per 60 presents) rather than caching a static
	// ComPtr<IDXGIAdapter3>, which would invoke DXGI Release() under the Windows
	// Loader Lock during DLL_PROCESS_DETACH.
	const LUID luid = device->GetAdapterLuid();
	Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
	Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory)
		return false;
	if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) || !adapter)
		return false;
	return SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, outInfo));
}
}

// Decode and upload into a private record. F10 or a texture capture can replace
// the resident entry while the upload is in progress.
DX12LoadedResource *DX12DdsTextureLoadUtils::EnsureResidentTexture(ID3D12Device *device, const std::wstring &name, bool allowBuffer,
	std::shared_ptr<const DX12TextureView> *view)
{
	const UINT64 curPresent = CurrentPresentCountU64();
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto existing = gLoadedResources.find(name);
	if (existing != gLoadedResources.end() && (existing->second.failed ||
		(existing->second.drawSrvTextureResource && existing->second.drawSrvCpu.ptr))) {
		auto *ready = existing->second.failed ? nullptr : &existing->second;
		if (ready) {
			ready->TouchLastUsedPresent(curPresent);
			if (ready->primaryTextureView)
				ready->primaryTextureView->TouchLastUsedPresent(curPresent);
		}
		if (view && ready)
			*view = ready->primaryTextureView;
		ReleaseSRWLockShared(&gModLock);
		return ready;
	}
	const auto cfgPreCheck = gModResources.find(name);
	const bool isPersistentRw = cfgPreCheck != gModResources.end() && IsPersistentRwTextureConfig(cfgPreCheck->second);
	const bool looksLikeTexture = cfgPreCheck != gModResources.end() &&
		DX12DdsTextureLoadUtils::ResourceConfigLooksLikeTexture(cfgPreCheck->second);
	const bool explicitNonTexture = cfgPreCheck != gModResources.end() && !isPersistentRw && !looksLikeTexture;
	ReleaseSRWLockShared(&gModLock);
	if (isPersistentRw)
		return EnsurePersistentRwTexture(device, name, view);
	if (explicitNonTexture) {
		if (!allowBuffer || !EnsureLoadedResourceForCommandList(device, name))
			return nullptr;
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto bufIt = gLoadedResources.find(name);
		DX12LoadedResource *bufRec = (bufIt != gLoadedResources.end() && !bufIt->second.failed && bufIt->second.resource)
			? &bufIt->second : nullptr;
		if (bufRec)
			bufRec->TouchLastUsedPresent(curPresent);
		ReleaseSRWLockShared(&gModLock);
		return bufRec;
	}

	DX12LoadedResource staged;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	auto *record = FindTextureRecordLocked(name);
	if (!record || (record->drawSrvTextureResource && record->drawSrvCpu.ptr)) {
		if (record)
			record->TouchLastUsedPresent(curPresent);
		if (view && record)
			*view = record->primaryTextureView;
		ReleaseSRWLockExclusive(&gModLock);
		return record;
	}
	const auto generation = DX12ModGetReloadGenerationFast();
	staged.name = name;
	staged.path = record->path;
	const auto config = gModResources.find(name);
	const auto colorSpace = config != gModResources.end() ? config->second.colorSpace : Bunny::TextureColorSpace::Automatic;
	ReleaseSRWLockExclusive(&gModLock);

	if (!EnsureTextureSrv(device, colorSpace, &staged))
		return nullptr;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	const auto found = gLoadedResources.find(name);
	record = generation == DX12ModGetReloadGenerationFast() && found != gLoadedResources.end() &&
		!found->second.failed ? &found->second : nullptr;
	if (record && !record->drawSrvTextureResource) {
		std::swap(record->drawSrvTextureResource, staged.drawSrvTextureResource);
		std::swap(record->drawSrvUploadResource, staged.drawSrvUploadResource);
		std::swap(record->drawSrvHeap, staged.drawSrvHeap);
		record->primaryTextureView = std::move(staged.primaryTextureView);
		record->drawSrvCpu = staged.drawSrvCpu;
		record->drawSrvDimension = staged.drawSrvDimension;
		record->drawSrvFormat = staged.drawSrvFormat;
		record->drawSrvWidth = staged.drawSrvWidth;
		record->drawSrvHeight = staged.drawSrvHeight;
		record->drawSrvMipLevels = staged.drawSrvMipLevels;
		record->estimatedVramBytes = staged.estimatedVramBytes;
		const auto commitCfg = gModResources.find(name);
		const uint32_t writableBindMask =
			static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET) |
			static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL) |
			static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS) |
			static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT);
		const bool readOnlyFileCfg =
			commitCfg != gModResources.end() &&
			!commitCfg->second.filename.empty() &&
			commitCfg->second.data.empty() &&
			!commitCfg->second.recordingComputeResource &&
			!commitCfg->second.drawLocalAlias &&
			!commitCfg->second.modeUav &&
			(commitCfg->second.bindFlagsMask & writableBindMask) == 0u;
		record->evictableFileTexture = staged.evictableFileTexture && readOnlyFileCfg;
		const UINT64 commitPresent = CurrentPresentCountU64();
		record->TouchLastUsedPresent(commitPresent);
		if (record->primaryTextureView)
			record->primaryTextureView->TouchLastUsedPresent(commitPresent);
		if (record->evictableFileTexture)
			gHasEvictableFileTextures.store(true, std::memory_order_release);
		record->path = std::move(staged.path);
	}
	if (view && record)
		*view = record->primaryTextureView;
	ReleaseSRWLockExclusive(&gModLock);
	if (staged.drawSrvTextureResource) {
		staged.evictableFileTexture = true; // Never published; avoid bumping gDynamicRtPayloadVersion.
		ReleaseLoadedResourceObjects(&staged);
	}
	return record;
}

static UINT ComputeFullMipLevels(UINT width, UINT height, UINT depth)
{
	UINT dim = (std::max)(width, (std::max)(height, depth));
	UINT levels = 1;
	while (dim > 1) {
		dim >>= 1;
		++levels;
	}
	return levels;
}

bool IsPersistentRwTextureConfig(const Bunny::ResourceConfig &config)
{
	if (config.recordingComputeResource || !config.filename.empty())
		return false;
	const std::wstring type = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(config.type));
	if (type == L"rwtexture1d" || type == L"rwtexture1darray" ||
		type == L"rwtexture2d" || type == L"rwtexture2darray" || type == L"rwtexture3d")
		return true;
	if (config.modeUav && (type.empty() || type == L"texture" || type == L"texture1d" ||
		type == L"texture1darray" || type == L"texture2d" || type == L"texture2darray" ||
		type == L"texture3d" || type == L"texturecube" || type == L"texturecubearray"))
		return true;
	// Explicit-dimension textures (empty or inline data=, Texture1D/1DArray/2D/2DArray/3D/Cube/CubeArray).
	if ((type == L"texture1d" || type == L"texture1darray" || type == L"texture2d" ||
		 type == L"texture2darray" || type == L"texture3d" || type == L"texturecube" ||
		 type == L"texturecubearray") &&
		config.textureWidth != UINT32_MAX && config.textureWidth > 0 && !config.format.empty()) {
		if (type == L"texture1d" || type == L"texture1darray")
			return true;
		if (config.textureHeight != UINT32_MAX && config.textureHeight > 0) {
			if (type == L"texture3d")
				return config.textureDepth != UINT32_MAX && config.textureDepth > 0;
			return true;
		}
	}
	return false;
}

static DXGI_FORMAT ResolveDepthResourceBackingFormat(DXGI_FORMAT depthFormat, DXGI_FORMAT *outSrvFormat);

DX12LoadedResource *EnsurePersistentRwTexture(
	ID3D12Device *device, const std::wstring &name,
	std::shared_ptr<const DX12TextureView> *view)
{
	if (!device || name.empty())
		return nullptr;

	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto existing = gLoadedResources.find(name);
	if (existing != gLoadedResources.end() && (existing->second.failed ||
		(existing->second.drawSrvTextureResource && existing->second.primaryTextureView))) {
		auto *ready = existing->second.failed ? nullptr : &existing->second;
		if (view && ready)
			*view = ready->primaryTextureView;
		ReleaseSRWLockShared(&gModLock);
		return ready;
	}
	const auto configIt = gModResources.find(name);
	if (configIt == gModResources.end() || !IsPersistentRwTextureConfig(configIt->second)) {
		ReleaseSRWLockShared(&gModLock);
		return nullptr;
	}
	const Bunny::ResourceConfig config = configIt->second;
	const std::wstring baseDir = gBaseDir;
	const UINT64 generation = DX12ModGetReloadGenerationFast();
	ReleaseSRWLockShared(&gModLock);

	const std::wstring lowerType = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(config.type));
	const bool is1D = lowerType == L"rwtexture1d" || lowerType == L"texture1d" ||
		lowerType == L"rwtexture1darray" || lowerType == L"texture1darray";
	const bool is3D = lowerType == L"rwtexture3d" || lowerType == L"texture3d";
	const bool isCubeType = lowerType == L"texturecube" || lowerType == L"texturecubearray" ||
		(!is1D && !is3D && (config.miscFlagsMask & static_cast<uint32_t>(Bunny::ResourceMiscFlags::TextureCube)) != 0);
	const bool isArray = !is3D && !isCubeType && (
		lowerType == L"rwtexture1darray" || lowerType == L"texture1darray" ||
		lowerType == L"rwtexture2darray" || lowerType == L"texture2darray" ||
		(config.hasArraySize && config.arraySize > 1));
	const bool explicitRw = lowerType.starts_with(L"rw") || config.modeUav ||
		(config.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0;
	const bool explicitRt = (config.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)) != 0;
	const bool explicitDs = (config.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL)) != 0;

	UINT width = config.textureWidth != UINT32_MAX ? config.textureWidth : 0u;
	UINT height = is1D ? 1u : (config.textureHeight != UINT32_MAX ? config.textureHeight : 0u);
	if (width > 0 && config.widthMultiply > 0.0f && config.widthMultiply != 1.0f)
		width = (std::max)(1u, static_cast<UINT>(double(width) * config.widthMultiply));
	if (!is1D && height > 0 && config.heightMultiply > 0.0f && config.heightMultiply != 1.0f)
		height = (std::max)(1u, static_cast<UINT>(double(height) * config.heightMultiply));
	UINT depthOrSlices = 1u;
	if (is3D) {
		depthOrSlices = config.textureDepth != UINT32_MAX ? config.textureDepth : 0u;
	} else if (isCubeType) {
		if (lowerType == L"texturecube" || lowerType == L"texturecubearray") {
			const UINT cubes = config.hasArraySize && config.arraySize > 0 ? config.arraySize : 1u;
			depthOrSlices = cubes * 6u;
		} else if (config.hasArraySize && config.arraySize > 0) {
			depthOrSlices = config.arraySize;
		} else {
			depthOrSlices = 6u;
		}
	} else {
		depthOrSlices = config.hasArraySize && config.arraySize > 0 ? config.arraySize : 1u;
	}
	const UINT msaaCount = (!is1D && !is3D && !isCubeType && config.msaaCount > 1) ? static_cast<UINT>(config.msaaCount) : 1u;
	const UINT msaaQuality = (msaaCount > 1 && config.msaaQuality >= 0) ? static_cast<UINT>(config.msaaQuality) : 0u;
	const UINT mips = msaaCount > 1 ? 1u :
		(config.textureMipLevels == 0u ? ComputeFullMipLevels(width, is1D ? 1u : height, is3D ? depthOrSlices : 1u) :
			(config.textureMipLevels != UINT32_MAX ? config.textureMipLevels : 1u));
	const DXGI_FORMAT format = ParseDx12ResourceFormat(config.format);
	const bool isDepthFormat =
		format == DXGI_FORMAT_D32_FLOAT ||
		format == DXGI_FORMAT_D16_UNORM ||
		format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
		format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	const bool depthBacked = explicitDs || isDepthFormat;
	DXGI_FORMAT srvFormat = format;
	DXGI_FORMAT resourceFormat = format;
	if (depthBacked)
		resourceFormat = ResolveDepthResourceBackingFormat(format, &srvFormat);

	std::vector<unsigned char> inlineBytes;
	bool hasInlineData = false;
	if (!config.data.empty() && msaaCount == 1) {
		std::wstring dummyPath;
		if (!LoadResourceBytes(config, baseDir, &inlineBytes, &dummyPath) || inlineBytes.empty())
			return nullptr;
		hasInlineData = true;
	}

	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ srvFormat };
	const UINT reqDimBit = is1D ? D3D12_FORMAT_SUPPORT1_TEXTURE1D :
		(is3D ? D3D12_FORMAT_SUPPORT1_TEXTURE3D :
			(isCubeType ? D3D12_FORMAT_SUPPORT1_TEXTURECUBE : D3D12_FORMAT_SUPPORT1_TEXTURE2D));
	const UINT required1 = reqDimBit | (!depthBacked && explicitRw && msaaCount == 1 ? D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW : 0u);
	const bool validParams = width > 0 && width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
		(is1D || (height > 0 && height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)) &&
		(!isCubeType || (width == height && depthOrSlices >= 6u && (depthOrSlices % 6u) == 0u)) &&
		depthOrSlices > 0 && depthOrSlices <= static_cast<UINT>(is3D ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION : D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) &&
		(is1D || is3D || isCubeType || isArray || depthOrSlices == 1) &&
		srvFormat != DXGI_FORMAT_UNKNOWN &&
		SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
		(support.Support1 & required1) == required1 &&
		(depthBacked || !explicitRw || msaaCount > 1 || (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0);

	ID3D12Resource *texture = nullptr;
	ID3D12DescriptorHeap *srvHeap = nullptr;
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	if (validParams) {
		D3D12_HEAP_PROPERTIES heapProps{};
		heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
		heapProps.CreationNodeMask = 1;
		heapProps.VisibleNodeMask = 1;

		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = is1D ? D3D12_RESOURCE_DIMENSION_TEXTURE1D :
			(is3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D);
		desc.Width = width;
		desc.Height = height;
		desc.DepthOrArraySize = static_cast<UINT16>(depthOrSlices);
		desc.MipLevels = static_cast<UINT16>(mips);
		desc.Format = resourceFormat;
		desc.SampleDesc.Count = msaaCount;
		desc.SampleDesc.Quality = msaaQuality;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		if (depthBacked) {
			desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		} else {
			if (explicitRw && msaaCount == 1)
				desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if (explicitRt || msaaCount > 1)
				desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		}
		const auto initState = hasInlineData ? D3D12_RESOURCE_STATE_COPY_DEST :
			((msaaCount > 1 && !depthBacked) ?
				(DX12ModTextureReadState | D3D12_RESOURCE_STATE_RESOLVE_SOURCE) : DX12ModTextureReadState);

		if (SUCCEEDED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
				initState, nullptr, IID_PPV_ARGS(&texture))) && texture) {
			bool uploadedOk = true;
			if (hasInlineData) {
				uploadedOk = false;
				const UINT subCount = (is3D ? 1u : depthOrSlices) * mips;
				std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(subCount);
				std::vector<UINT> rowCounts(subCount);
				std::vector<UINT64> rowSizes(subCount);
				UINT64 uploadBytes = 0;
				device->GetCopyableFootprints(&desc, 0, subCount, 0,
					layouts.data(), rowCounts.data(), rowSizes.data(), &uploadBytes);
				if (uploadBytes > 0 && uploadBytes != UINT64_MAX && uploadBytes <= SIZE_MAX) {
					D3D12_HEAP_PROPERTIES upHeap{};
					upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
					upHeap.CreationNodeMask = 1;
					upHeap.VisibleNodeMask = 1;
					D3D12_RESOURCE_DESC upDesc{};
					upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
					upDesc.Width = uploadBytes;
					upDesc.Height = 1;
					upDesc.DepthOrArraySize = 1;
					upDesc.MipLevels = 1;
					upDesc.SampleDesc.Count = 1;
					upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
					ID3D12Resource *uploadBuf = nullptr;
					if (SUCCEEDED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
							D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadBuf))) && uploadBuf) {
						void *mapped = nullptr;
						D3D12_RANGE noRead{};
						if (SUCCEEDED(uploadBuf->Map(0, &noRead, &mapped)) && mapped) {
							memset(mapped, 0, static_cast<size_t>(uploadBytes));
							unsigned char *dstBase = static_cast<unsigned char *>(mapped);
							size_t srcCursor = 0;
							for (UINT si = 0; si < subCount && srcCursor < inlineBytes.size(); ++si) {
								unsigned char *dst = dstBase + layouts[si].Offset;
								const UINT64 dstRowPitch = layouts[si].Footprint.RowPitch;
								const UINT64 totalRows = UINT64(rowCounts[si]) * layouts[si].Footprint.Depth;
								for (UINT64 r = 0; r < totalRows && srcCursor < inlineBytes.size(); ++r) {
									const size_t avail = inlineBytes.size() - srcCursor;
									const size_t n = (std::min)(static_cast<size_t>(rowSizes[si]), avail);
									memcpy(dst + r * dstRowPitch, inlineBytes.data() + srcCursor, n);
									srcCursor += n;
								}
							}
							uploadBuf->Unmap(0, nullptr);
							uploadedOk = DX12DdsTextureLoadUtils::ExecuteTextureUpload(
								device, texture, uploadBuf, subCount, layouts);
						}
						uploadBuf->Release();
					}
				}
			}
			if (uploadedOk && DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, &srvHeap) && srvHeap) {
				srvDesc.Format = srvFormat;
				srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				if (is1D) {
					if (isArray || depthOrSlices > 1) {
						srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
						srvDesc.Texture1DArray.MipLevels = desc.MipLevels;
						srvDesc.Texture1DArray.ArraySize = depthOrSlices;
					} else {
						srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
						srvDesc.Texture1D.MipLevels = desc.MipLevels;
					}
				} else if (is3D) {
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
					srvDesc.Texture3D.MipLevels = desc.MipLevels;
				} else if (isCubeType) {
					if (depthOrSlices > 6u) {
						srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
						srvDesc.TextureCubeArray.MipLevels = desc.MipLevels;
						srvDesc.TextureCubeArray.NumCubes = depthOrSlices / 6u;
					} else {
						srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
						srvDesc.TextureCube.MipLevels = desc.MipLevels;
					}
				} else if (msaaCount > 1) {
					if (isArray) {
						srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
						srvDesc.Texture2DMSArray.ArraySize = depthOrSlices;
					} else {
						srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
					}
				} else if (isArray) {
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
					srvDesc.Texture2DArray.MipLevels = desc.MipLevels;
					srvDesc.Texture2DArray.ArraySize = depthOrSlices;
				} else {
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					srvDesc.Texture2D.MipLevels = desc.MipLevels;
				}
				device->CreateShaderResourceView(texture, &srvDesc, srvHeap->GetCPUDescriptorHandleForHeapStart());
			} else {
				texture->Release();
				texture = nullptr;
			}
		}
	}

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	if (generation != DX12ModGetReloadGenerationFast()) {
		ReleaseSRWLockExclusive(&gModLock);
		if (srvHeap) srvHeap->Release();
		if (texture) texture->Release();
		return nullptr;
	}
	auto &record = gLoadedResources[name];
	record.name = name;
	if (!record.drawSrvTextureResource && !record.failed) {
		if (texture && srvHeap) {
			record.drawSrvTextureResource = texture;
			record.drawSrvHeap = srvHeap;
			record.drawSrvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
			record.drawSrvDimension = srvDesc.ViewDimension;
			record.drawSrvFormat = format;
			record.drawSrvWidth = width;
			record.drawSrvHeight = height;
			record.drawSrvMipLevels = mips;
			auto primaryView = std::make_shared<DX12TextureView>(device, texture, srvDesc, srvHeap, 0);
			primaryView->isPersistentRwTexture = true;
			record.primaryTextureView = std::move(primaryView);
			texture = nullptr;
			srvHeap = nullptr;
		} else {
			record.failed = true;
		}
	}
	DX12LoadedResource *outRecord = record.failed ? nullptr : &record;
	if (view && outRecord)
		*view = outRecord->primaryTextureView;
	ReleaseSRWLockExclusive(&gModLock);

	if (srvHeap) srvHeap->Release();
	if (texture) texture->Release();
	return outRecord;
}

DX12NamedTextureResult DX12DrawTextureCaptureUtils::ReadNamedView(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name, std::shared_ptr<const DX12TextureView> &view,
	uint32_t *matchFormat, const std::wstring *sourceName)
{
	if (!_wcsicmp(name.c_str(), L"null"))
		return DX12NamedTextureResult::Resolved;
	// A same-recording buffer snapshot takes precedence over the section's static type.
	if (list && DX12CustomComputeBufferSnapshotSize(list, name, session))
		return DX12NamedTextureResult::OtherResource;
	AcquireSRWLockShared(&gModLock);
	const auto loaded = gLoadedResources.find(name);
	if (loaded != gLoadedResources.end()) {
		if (loaded->second.primaryTextureView) {
			const UINT64 curPresent = CurrentPresentCountU64();
			loaded->second.TouchLastUsedPresent(curPresent);
			loaded->second.primaryTextureView->TouchLastUsedPresent(curPresent);
		}
		view = loaded->second.primaryTextureView;
	}
	const auto properties = matchFormat ? DX12MatchFormatSnapshot() : nullptr;
	// Capture the format and the pinned allocation from the same publication.
	const auto readFormat = [&] {
		if (!properties)
			return true;
		if (sourceName && gResourceAliases.Resolve(*sourceName) != name)
			return false;
		*matchFormat = properties->MatchFormat(sourceName ? *sourceName : name);
		return true;
	};
	const bool consistent = !view || readFormat();
	bool staticSection = false;
	bool persistentRwTexture = false;
	bool textureSection = false;
	bool fileTexture = false;
	bool empty = false;
	if (!view) {
		const auto config = gModResources.find(name);
		staticSection = config != gModResources.end() && !config->second.recordingComputeResource;
		persistentRwTexture = staticSection && IsPersistentRwTextureConfig(config->second);
		textureSection = staticSection && !persistentRwTexture && DX12DdsTextureLoadUtils::ResourceConfigLooksLikeTexture(config->second);
		fileTexture = textureSection && (!config->second.filename.empty() || !config->second.data.empty());
		empty = staticSection && !persistentRwTexture && config->second.filename.empty() && config->second.data.empty() &&
			(textureSection || (config->second.type.empty() && !config->second.hasByteWidth && !config->second.hasStride && !config->second.hasArraySize)) &&
			(loaded == gLoadedResources.end() || (!loaded->second.resource && !loaded->second.uavResource && !loaded->second.srvResource));
	}
	ReleaseSRWLockShared(&gModLock);
	if (!consistent)
		return DX12NamedTextureResult::Unavailable;
	if (view)
		return !device || DX12Wrapper::Unwrap(view->device) == DX12Wrapper::Unwrap(device) ?
			DX12NamedTextureResult::Resolved : DX12NamedTextureResult::Unavailable;
	if ((fileTexture || persistentRwTexture) && device) {
		DX12DdsTextureLoadUtils::EnsureResidentTexture(device, name, false, &view);
		if (view && properties) {
			AcquireSRWLockShared(&gModLock);
			const auto loaded = gLoadedResources.find(name);
			const bool same = loaded != gLoadedResources.end() && loaded->second.primaryTextureView == view && readFormat();
			ReleaseSRWLockShared(&gModLock);
			if (!same)
				return DX12NamedTextureResult::Unavailable;
		}
		if ((view && DX12Wrapper::Unwrap(view->device) != DX12Wrapper::Unwrap(device)) || (!view && persistentRwTexture))
			return DX12NamedTextureResult::Unavailable;
		return view ? DX12NamedTextureResult::Resolved : DX12NamedTextureResult::MissingFile;
	}
	return empty ? DX12NamedTextureResult::Resolved : DX12NamedTextureResult::OtherResource;
}

bool DX12DrawTextureCaptureUtils::ReadView(ID3D12Device *device, SIZE_T cpuHandle,
	std::shared_ptr<const DX12TextureView> &view)
{
	if (!device || !cpuHandle)
		return false;
	DescriptorRecord slot;
	std::shared_ptr<const DX12TextureView> pinned;
	Microsoft::WRL::ComPtr<ID3D12Resource> texture;
	bool hasExplicitDesc = false;
	D3D12_SHADER_RESOURCE_VIEW_DESC explicitDesc{};
	UINT64 viewResGen = 0;
	if (!DX12DescriptorHeapShadowUtils::FindLatestDescriptor(cpuHandle, &slot)) {
		if (!DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews))
			return false;
		DX12DescriptorSummary nativeDesc{};
		if (!DX12FindNativeTexture2DSrv(cpuHandle, &nativeDesc) || !nativeDesc.resource)
			return false;
		texture.Attach(DX12AcquireTrackedViewResource(nativeDesc.resource, nativeDesc.viewResourceGeneration));
		if (!texture)
			return false;
		const auto physical = texture->GetDesc();
		if (physical.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			return false;
		explicitDesc = DX12DefaultTextureSrv(physical);
		if (nativeDesc.viewFormat != 0)
			explicitDesc.Format = static_cast<DXGI_FORMAT>(nativeDesc.viewFormat);
		hasExplicitDesc = true;
		viewResGen = nativeDesc.viewResourceGeneration;
	} else {
		// Resolve resource and descriptor from one slot version. The logical game
		// resource can already be gone while the slot still owns the physical DDS.
		if (slot.kindId == DescriptorKind::SRV_ID) {
			pinned = slot.staticReplacement;
			if (!pinned)
				texture.Attach(DX12AcquireTrackedViewResource(slot.resource, slot.viewResourceGeneration));
		}
		// A raytracing SRV also has no resource pointer, but addresses a live GPU allocation.
		const bool nullSrv = slot.kindId == DescriptorKind::SRV_ID && !slot.resource && !pinned && slot.hasDesc &&
			slot.srv.ViewDimension >= D3D12_SRV_DIMENSION_TEXTURE1D && slot.srv.ViewDimension <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
		hasExplicitDesc = slot.hasDesc;
		explicitDesc = slot.srv;
		viewResGen = slot.viewResourceGeneration;
		ReleaseDescriptorRecordResources(&slot);
		if (nullSrv) {
			view.reset();
			return true;
		}
	}
	if (!pinned) {
		if (!texture)
			return false;
		const auto physical = texture->GetDesc();
		if (physical.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			return false;
		const auto desc = hasExplicitDesc ? explicitDesc : DX12DefaultTextureSrv(physical);
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
			return false;
		device->CreateShaderResourceView(texture.Get(), hasExplicitDesc ? &desc : nullptr, heap->GetCPUDescriptorHandleForHeapStart());
		pinned = std::make_shared<DX12TextureView>(device, texture.Get(), desc, heap.Get(), viewResGen);
	}
	if (pinned->device != device)
		return false;
	view = std::move(pinned);
	return true;
}

bool DX12DrawTextureCaptureUtils::Save(const std::wstring &name, const std::shared_ptr<const DX12TextureView> &pinned,
	UINT64 generation, uint32_t matchFormat)
{
	if (!pinned || !pinned->resource) {
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
		const bool current = generation == gReloadGeneration;
		if (current) {
			// The terminal name also lets independent CS use its own reflected
			// dimension when this empty reference is bound to another register.
			const auto found = gLoadedResources.find(name);
			if (found != gLoadedResources.end()) {
				ReleaseLoadedResourceObjects(&found->second);
				found->second = DX12LoadedResource{};
				found->second.name = name;
			}
			gResourceAliases.Add(name, L"null");
		}
		ReleaseSRWLockExclusive(&gModLock);
		return current;
	}
	const auto physical = pinned->resource->GetDesc();
	const auto &view = pinned->desc;
	DX12CapturedTextureRange range;
	if (view.Format == DXGI_FORMAT_UNKNOWN || !range.Set(physical, view, pinned->gameAllocation))
		return false;
	DX12BumpResourceContentGeneration(pinned->resource.Get());
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	if (generation != gReloadGeneration) {
		ReleaseSRWLockExclusive(&gModLock);
		return false;
	}
	if (const auto *properties = LoadCommandExecutionRuntimeSnapshot())
		properties->SetMatchFormat(name, matchFormat);
	const UINT64 savePresent = CurrentPresentCountU64();
	auto &entry = gLoadedResources[name];
	if (entry.primaryTextureView == pinned) {
		entry.TouchLastUsedPresent(savePresent);
		pinned->TouchLastUsedPresent(savePresent);
		if (gResourceAliases.HasAny())
			gResourceAliases.Remove(name);
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	if (pinned->isCopyDescTexture) {
		if (entry.copyDescVariants.empty() &&
			(entry.resource || entry.uavResource || entry.srvResource ||
			 entry.drawSrvTextureResource || entry.rtvHeap || entry.dsvHeap)) {
			ReleaseLoadedResourceObjects(&entry);
			entry = DX12LoadedResource();
		} else {
			SyncActiveHeapsToCopyDescVariantLocked(entry);
		}
		entry.name = name;
		DX12CopyDescVariant *targetVar = nullptr;
		for (auto &v : entry.copyDescVariants) {
			if (v.primaryTextureView == pinned) {
				targetVar = &v;
				break;
			}
		}
		if (!targetVar) {
			// Deduplicate concurrent creations of the exact same descriptor spec so
			// copyDescVariants never holds two entries matching the same RT spec.
			for (auto &v : entry.copyDescVariants) {
				if (CopyDescVariantMatches(v, pinned->device, physical, view)) {
					gDynamicRtPayloadVersion.fetch_add(1, std::memory_order_release);
					ReleaseCopyDescVariantObjects(v);
					v.primaryTextureView = pinned;
					v.lastUsedPresent = savePresent;
					targetVar = &v;
					break;
				}
			}
		}
		if (!targetVar) {
			if (entry.copyDescVariants.size() >= DX12LoadedResource::kMaxCopyDescVariants) {
				size_t oldestIdx = SIZE_MAX;
				for (size_t i = 0; i < entry.copyDescVariants.size(); ++i) {
					if (entry.copyDescVariants[i].primaryTextureView == entry.primaryTextureView)
						continue;
					if (oldestIdx == SIZE_MAX ||
						entry.copyDescVariants[i].lastUsedPresent < entry.copyDescVariants[oldestIdx].lastUsedPresent)
						oldestIdx = i;
				}
				if (oldestIdx == SIZE_MAX)
					oldestIdx = 0;
				gDynamicRtPayloadVersion.fetch_add(1, std::memory_order_release);
				ReleaseCopyDescVariantObjects(entry.copyDescVariants[oldestIdx]);
				entry.copyDescVariants.erase(entry.copyDescVariants.begin() + static_cast<std::ptrdiff_t>(oldestIdx));
			}
			DX12CopyDescVariant nv{};
			nv.device = pinned->device;
			nv.width = physical.Width;
			nv.height = physical.Height;
			nv.depthOrArraySize = physical.DepthOrArraySize;
			nv.mipLevels = physical.MipLevels;
			nv.resourceFormat = physical.Format;
			nv.srvFormat = view.Format;
			nv.srvDimension = view.ViewDimension;
			nv.sampleCount = physical.SampleDesc.Count;
			nv.sampleQuality = physical.SampleDesc.Quality;
			nv.flags = physical.Flags;
			nv.primaryTextureView = pinned;
			nv.lastUsedPresent = savePresent;
			entry.copyDescVariants.push_back(std::move(nv));
			targetVar = &entry.copyDescVariants.back();
		}
		ActivateCopyDescVariantLocked(entry, *targetVar, range, savePresent);
		if (gResourceAliases.HasAny())
			gResourceAliases.Remove(name);
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	ReleaseLoadedResourceObjects(&entry);
	entry = DX12LoadedResource();
	entry.name = name;
	entry.path = L"<captured>";
	entry.drawSrvWidth = static_cast<UINT>(physical.Width);
	entry.drawSrvHeight = physical.Height;
	entry.drawSrvMipLevels = physical.MipLevels;
	entry.drawSrvFormat = view.Format;
	entry.drawSrvDimension = view.ViewDimension;
	entry.capturedTexture = range;
	entry.primaryTextureView = pinned;
	entry.TouchLastUsedPresent(savePresent);
	pinned->TouchLastUsedPresent(savePresent);
	pinned->resource.CopyTo(&entry.drawSrvTextureResource);
	pinned->heap.CopyTo(&entry.drawSrvHeap);
	entry.drawSrvCpu = pinned->cpu;
	if (gResourceAliases.HasAny())
		gResourceAliases.Remove(name);
	ReleaseSRWLockExclusive(&gModLock);
	DX12_LOG("DX12ResourceAliasDiag",
		"event=capture_saved name=%S resource=%p format=%u width=%u height=%u mips=%u",
		name.c_str(), pinned->resource.Get(), static_cast<UINT>(view.Format), static_cast<UINT>(physical.Width),
		physical.Height, physical.MipLevels);
	return true;
}

bool DX12HasStaticTextureReplacementHash(uint32_t originalHash)
{
	const auto table = LoadStaticTextureReplacementSnapshot();
	return table && table->enabled && table->byHash.contains(originalHash);
}

bool DX12HasDynamicTextureOverrideHashes()
{
	const auto *snapshot = LoadCommandExecutionRuntimeSnapshot();
	return snapshot && !snapshot->textureOverridesByHash.empty();
}

bool DX12HasAnyTextureOverrideHash(uint32_t originalHash)
{
	if (DX12HasStaticTextureReplacementHash(originalHash))
		return true;
	const auto *snapshot = LoadCommandExecutionRuntimeSnapshot();
	return snapshot && snapshot->textureOverridesByHash.contains(originalHash);
}

std::shared_ptr<const DX12TextureView> DX12ResolveStaticTextureReplacementSrv(
	ID3D12Device *device, uint32_t originalHash, const DescriptorRecord &source)
{
	const auto table = LoadStaticTextureReplacementSnapshot();
	if (!device || !table || !table->enabled)
		return {};
	const auto entry = table->byHash.find(originalHash);
	if (entry == table->byHash.end())
		return {};
	auto name = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(entry->second.resourceName);
	if (gResourceAliases.HasAny())
		name = gResourceAliases.Resolve(name);
	if (name.empty() || !DX12DdsTextureLoadUtils::EnsureResidentTexture(device, name))
		return {};

	DX12DescriptorSummary original{};
	original.hasSrvDesc = source.hasDesc;
	if (source.hasDesc)
		original.srvDesc = source.srv;
	original.resourceDesc = source.resource->GetDesc();
	original.hasResourceDesc = true;
	original.viewFormat = source.hasDesc ? source.srv.Format : original.resourceDesc.Format;

	Microsoft::WRL::ComPtr<ID3D12Resource> texture;
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	UINT64 key = 0, gameAllocation = 0;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto resident = gLoadedResources.find(name);
	if (gReloadGeneration == table->reloadGeneration && resident != gLoadedResources.end() &&
		resident->second.drawSrvTextureResource) {
		auto &loaded = resident->second;
		const UINT64 touchPresent = CurrentPresentCountU64();
		loaded.TouchLastUsedPresent(touchPresent);
		if (loaded.primaryTextureView)
			loaded.primaryTextureView->TouchLastUsedPresent(touchPresent);
		if (DX12DrawTextureSrvViewUtils::BuildViewContractSrvDesc(&loaded, original, &desc, nullptr)) {
			key = DX12DrawTextureSrvViewUtils::HashSrvDesc(desc);
			auto cached = loaded.staticViews.find(key);
			if (cached != loaded.staticViews.end()) {
				auto result = cached->second->device == device ? cached->second : nullptr;
				ReleaseSRWLockShared(&gModLock);
				return result;
			}
			texture = loaded.drawSrvTextureResource;
			gameAllocation = loaded.capturedTexture.allocation;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	if (!texture)
		return {};

	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	if (FAILED(texture->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device)
		return {};
	auto view = std::make_shared<DX12TextureView>();
	view->device = device;
	view->gameAllocation = gameAllocation;
	view->resource = std::move(texture);
	view->desc = desc;
	if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, view->heap.GetAddressOf()))
		return {};
	view->cpu = view->heap->GetCPUDescriptorHandleForHeapStart();
	device->CreateShaderResourceView(view->resource.Get(), &view->desc, view->cpu);
	std::shared_ptr<const DX12TextureView> result;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	resident = gLoadedResources.find(name);
	if (gReloadGeneration == table->reloadGeneration && resident != gLoadedResources.end() &&
		resident->second.drawSrvTextureResource == view->resource.Get())
		result = resident->second.staticViews.try_emplace(key, view).first->second;
	ReleaseSRWLockExclusive(&gModLock);
	return result;
}

bool DX12StaticTextureReplacementAllDescriptorOverridesStatic()
{
	const std::shared_ptr<const DX12StaticTextureReplacementTable> table =
		LoadStaticTextureReplacementSnapshot();
	return table && table->enabled && table->allDescriptorOverridesStatic;
}


// DX12HasStaticTextureReplacements / DX12HasStaticIaReplacements are inline in
// Core/DX12ModState.h, next to the atomic gates they read. They live there so
// the hook, wrapper and presentation units can use them without pulling the
// mod-runtime internal header in, while the read is still guaranteed to inline.


// TLS resolution cache entry. Within one reload generation the resolution of
// a content hash to the mod buffer (GPU VA / byte width / stride / format)
// is stable: the static IA table is published once per reload and the loaded
// resources it points at are resident UPLOAD-heap buffers that are only
// retired during the next reload (which also bumps gReloadGeneration).
// Caching per thread keeps every IA bind off the atomic<shared_ptr> snapshot
// load (MSVC spinlock + shared control-block cache line) and off gModLock:
// one volatile generation read plus a map lookup, instead of a snapshot load
// + hash find + shared lock per bind per slot on every recording thread.
struct DX12StaticIaResolvedView
{
	bool resolved = false;
	std::weak_ptr<ID3D12Resource> resource;
	D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
	UINT64 byteWidth = 0;
	UINT stride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// Bind-time static IA replacement (plan step 3.2). Resolves the mod buffer
// for a bound IB/VB whose content hash matches an unconditional static
// geometry override, and builds the replacement view exactly the way the
// draw-time AppendResourceViewsForCommandList path does. The mod buffers
// are UPLOAD-heap resources in GENERIC_READ state (see
// EnsureLoadedResourceForPreSkin), so no barrier is required before binding.
// Returns false when the hash has no static replacement or the mod resource
// failed to load; the caller then binds the original view unchanged.
bool DX12ResolveStaticIaReplacement(
	ID3D12Device *device, ID3D12GraphicsCommandList *commandList, DX12SimulateContext *state,
	bool indexBuffer,
	UINT vertexSlot,
	uint32_t contentHash,
	const D3D12_INDEX_BUFFER_VIEW *originalIndexView,
	D3D12_INDEX_BUFFER_VIEW *outIndexView,
	const D3D12_VERTEX_BUFFER_VIEW *originalVertexView,
	D3D12_VERTEX_BUFFER_VIEW *outVertexView)
{
	if (outIndexView)
		*outIndexView = {};
	if (outVertexView)
		*outVertexView = {};
	if (!device || !commandList || !contentHash)
		return false;
	if (!indexBuffer && vertexSlot >= 32)
		return false;

	static thread_local UINT64 tlsStaticIaGeneration = 0;
	static thread_local std::unordered_map<UINT64, DX12StaticIaResolvedView>
		tlsStaticIaCache;
	const UINT64 generation = DX12ModGetReloadGenerationFast();
	if (tlsStaticIaGeneration != generation) {
		tlsStaticIaCache.clear();
		tlsStaticIaGeneration = generation;
	}
	// IB entries share the key space with VB entries by using slot
	// 0xFFFFFFFF as the IB marker (real vertex slots are < 32).
	const UINT64 cacheKey = indexBuffer ?
		(0xFFFFFFFFull << 32) | contentHash :
		((static_cast<UINT64>(vertexSlot) << 32) | contentHash);
	auto applyCached = [&](const DX12StaticIaResolvedView &view) {
		const auto resource = view.resource.lock();
		if (!resource)
			return false;
		if (indexBuffer) {
			if (!outIndexView)
				return false;
			outIndexView->BufferLocation = view.gpuVa;
			outIndexView->SizeInBytes = static_cast<UINT>(view.byteWidth);
			// Mirror the draw-time path: keep the mod resource's own R16/R32
			// format when declared, otherwise reuse the game's view format.
			outIndexView->Format =
				(view.format == DXGI_FORMAT_R16_UINT ||
				 view.format == DXGI_FORMAT_R32_UINT) ?
					view.format :
					(originalIndexView ? originalIndexView->Format :
						DXGI_FORMAT_R32_UINT);
		} else {
			if (!outVertexView)
				return false;
			outVertexView->BufferLocation = view.gpuVa;
			outVertexView->SizeInBytes = static_cast<UINT>(view.byteWidth);
			outVertexView->StrideInBytes = view.stride ? view.stride :
				(originalVertexView ? originalVertexView->StrideInBytes : 0);
			if (!outVertexView->StrideInBytes)
				return false;
		}
		if (state && !state->ia.indexBufferStaticReplaced && !state->ia.vertexBufferStaticReplacedMask)
			state->ia.staticIaReloadGeneration = generation;
		DX12RetainRecordedPipelineObject(commandList, state, resource.get());
		return true;
	};
	auto cached = tlsStaticIaCache.find(cacheKey);
	if (cached != tlsStaticIaCache.end()) {
		if (!cached->second.resolved)
			return false;
		return applyCached(cached->second);
	}

	DX12StaticIaResolvedView resolvedView;
	auto cacheAndReturn = [&](bool resolved) {
		// Bound the TLS map: a game can touch many distinct buffers within one
		// generation; clearing on overflow just re-resolves on next bind.
		constexpr size_t kMaxTlsStaticIaEntries = 1024;
		if (tlsStaticIaCache.size() >= kMaxTlsStaticIaEntries)
			tlsStaticIaCache.clear();
		tlsStaticIaCache.emplace(cacheKey, resolvedView);
		return resolved;
	};

	const std::shared_ptr<const DX12StaticIaReplacementTable> table =
		LoadStaticIaReplacementSnapshot();
	if (!table || !table->enabled || table->reloadGeneration != generation)
		return false;

	const std::wstring *resourceName = nullptr;
	if (indexBuffer) {
		auto it = table->indexByHash.find(contentHash);
		if (it != table->indexByHash.end())
			resourceName = &it->second;
	} else {
		const uint64_t key =
			(static_cast<uint64_t>(vertexSlot) << 32) |
			static_cast<uint64_t>(contentHash);
		auto it = table->vertexByHashAndSlot.find(key);
		if (it != table->vertexByHashAndSlot.end())
			resourceName = &it->second;
	}
	if (!resourceName || resourceName->empty())
		return cacheAndReturn(false);

	const auto resource = EnsureLoadedResourceForPreSkin(device, *resourceName);
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	if (!resource || !resource->resource)
		return cacheAndReturn(false);

	const UINT64 byteWidth = resource->byteWidth;
	if (!byteWidth || byteWidth > UINT_MAX)
		return cacheAndReturn(false);

	resolvedView.resolved = true;
	// The table owns the loaded generation. A TLS entry can borrow its buffer
	// while recording without keeping obsolete generations alive on idle threads.
	resolvedView.resource = std::shared_ptr<ID3D12Resource>(table, resource->resource);
	resolvedView.gpuVa = resource->resource->GetGPUVirtualAddress();
	resolvedView.byteWidth = byteWidth;
	resolvedView.stride = resource->stride;
	resolvedView.format = resource->format;
	return cacheAndReturn(applyCached(resolvedView));
}


Bunny::DX12PresentOverlayChannel::InputBuffer &Bunny::DX12PresentOverlayChannel::ResolveInputBuffer(const std::wstring &name)
{
	auto [entry, inserted] = mInputBuffers.try_emplace(name);
	auto &buffer = entry->second;
	if (!inserted)
		return buffer;

	// The phased Present owns gKeyFrameMutex, which also serializes INI publication.
	auto config = gModResources.find(name);
	if (config == gModResources.end())
		config = std::find_if(gModResources.begin(), gModResources.end(),
			[&](const auto &item) { return !_wcsicmp(item.first.c_str(), name.c_str()); });
	if (config == gModResources.end() || config->second.recordingComputeResource || !ResourceConfigLooksLikeBuffer(config->second))
		return buffer;
	if (!EnsureLoadedResourceForCommandList(mDevice, config->first))
		return buffer;
	UINT elementStride = 0;
	UINT64 byteWidth = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	D3D12_INDEX_BUFFER_VIEW view{};
	AcquireSRWLockShared(&gModLock);
	const auto found = gLoadedResources.find(config->first);
	if (found != gLoadedResources.end()) {
		buffer.resource = found->second.resource;
		buffer.immutableCpuBytes = found->second.immutableCpuBytes;
		elementStride = found->second.stride;
		view = found->second.IndexView();
		byteWidth = found->second.byteWidth;
		format = found->second.format;
	}
	ReleaseSRWLockShared(&gModLock);
	if (!buffer.resource)
		return buffer;
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	if (FAILED(buffer.resource->GetDevice(IID_PPV_ARGS(&owner))))
		return buffer;
	// Recreate the resource on this device when the scene cache belongs to a previous primary device.
	if (DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(mDevice)) {
		DX12ResidentResourceBuildResult local;
		BuildLoadedBufferResource(mDevice, config->first, config->second, gBaseDir, &local);
		if (!local.available)
			return buffer;
		buffer.resource.Attach(local.resource.resource);
		buffer.immutableCpuBytes = std::move(local.resource.immutableCpuBytes);
		elementStride = local.resource.stride;
		view = local.resource.IndexView();
		byteWidth = local.resource.byteWidth;
		format = local.resource.format;
	}
	if ((!config->second.filename.empty() || !config->second.data.empty()) &&
		!MigotoIniCommandListUtils::StartsWithI(config->second.type, L"RW")) {
		buffer.argumentSource = config->first;
		buffer.argumentBytes = byteWidth;
	}
	if (config->second.format.empty() || format == DXGI_FORMAT_R16_UINT || format == DXGI_FORMAT_R32_UINT)
		buffer.index = view;
	const auto stride = migoto::BufferBindingStride(elementStride, format, view.SizeInBytes);
	if (stride && stride <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
		buffer.vertex = {view.BufferLocation, view.SizeInBytes, stride};
	return buffer;
}

bool Bunny::DX12PresentOverlayChannel::PrepareIndirectDraw(const std::wstring &name, UINT offset, bool indexed,
	UINT availableIndices, bool inspectWork, IndirectDraw &draw)
{
	const UINT bytes = indexed ? sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : sizeof(D3D12_DRAW_ARGUMENTS);
	const std::wstring resolvedName = gResourceAliases.HasAny() ? gResourceAliases.Resolve(name) : name;
	// Cross-command-list GPU indirect arguments: check for a GPU-written UAV buffer first.
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> gpuArgBuf;
		UINT64 gpuArgBytes = 0;
		D3D12_RESOURCE_STATES gpuState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		AcquireSRWLockShared(&gModLock);
		const auto source = gLoadedResources.find(resolvedName);
		if (source != gLoadedResources.end()) {
			ID3D12Resource *uavRes = std::atomic_ref(source->second.uavResource).load(std::memory_order_acquire);
			if (uavRes && !source->second.primaryTextureView) {
				if (std::atomic_ref(source->second.uavGpuSubmitted).load(std::memory_order_acquire) == 0) {
					ReleaseSRWLockShared(&gModLock);
					return false;
				}
				gpuArgBuf = uavRes;
				gpuArgBytes = source->second.uavByteWidth ? source->second.uavByteWidth : uavRes->GetDesc().Width;
				gpuState = source->second.uavState;
			}
		}
		ReleaseSRWLockShared(&gModLock);
		if (gpuArgBuf) {
			if (!DX12IndirectCommand::Fits(gpuArgBytes, offset, bytes))
				return false;
			auto &signature = indexed ? mIndexedDrawSignature : mDrawSignature;
			if (!signature)
				signature = DX12IndirectCommand::CreateSignature(mDevice, indexed ?
					D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, bytes);
			if (!signature)
				return false;
			RetainTexture(gpuArgBuf.Get());
			draw = { signature.Get(), gpuArgBuf.Get(), offset, gpuState,
				(gpuState & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) == 0, true };
			return true;
		}
	}
	auto &input = ResolveInputBuffer(name);
	if (input.argumentSource.empty() || !DX12IndirectCommand::Fits(input.argumentBytes, offset, bytes))
		return false;
	{
		AcquireSRWLockShared(&gModLock);
		const auto source = gLoadedResources.find(input.argumentSource);
		const bool usable = source != gLoadedResources.end() && source->second.resource &&
			!source->second.primaryTextureView;
		ReleaseSRWLockShared(&gModLock);
		if (!usable)
			return false;
	}
	const auto readArguments = [&](auto &args, UINT64 &cachedOffset) {
		if (cachedOffset == offset)
			return true;
		DX12ComputeBufferSnapshot view{};
		view.resource = input.resource;
		view.byteWidth = input.argumentBytes;
		view.immutableCpuBytes = input.immutableCpuBytes;
		if (!DX12ReadImmutableBufferBytes(view, offset, static_cast<UINT>(sizeof(args)), &args))
			return false;
		cachedOffset = offset;
		return true;
	};
	bool hasWork = true;
	if (indexed) {
		auto &args = input.indexedArguments;
		if (!readArguments(args, input.lastIndexedOffset) || args.StartIndexLocation > availableIndices ||
			args.IndexCountPerInstance > availableIndices - args.StartIndexLocation)
			return false;
		hasWork = args.IndexCountPerInstance && args.InstanceCount;
	} else if (inspectWork) {
		// Only elements with preset commands need the non-indexed counts.
		auto &args = input.drawArguments;
		hasWork = readArguments(args, input.lastDrawOffset) && args.VertexCountPerInstance && args.InstanceCount;
	}
	auto &signature = indexed ? mIndexedDrawSignature : mDrawSignature;
	if (!signature)
		signature = DX12IndirectCommand::CreateSignature(mDevice, indexed ?
			D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, bytes);
	draw = { signature.Get(), input.resource.Get(), offset, D3D12_RESOURCE_STATE_GENERIC_READ, false, hasWork };
	return draw.signature != nullptr;
}

// Rebind the full prefix touched by either draw so null bindings clear old IA slots.
// The count for draw=auto comes exclusively from VB0, as it does in DX11.
UINT Bunny::DX12PresentOverlayChannel::BindVertexBuffers(ID3D12GraphicsCommandList *list,
	const std::vector<std::pair<UINT, std::wstring>> &bindings, UINT &previousSlots)
{
	if (bindings.empty() && !previousSlots)
		return 0;
	std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> views{};
	UINT slots = 0;
	for (const auto &[slot, name] : bindings) {
		if (slot >= views.size())
			continue;
		views[slot] = ResolveInputBuffer(name).vertex;
		slots = (std::max)(slots, slot + 1);
	}
	const UINT count = (std::max)(slots, previousSlots);
	if (count)
		list->IASetVertexBuffers(0, count, views.data());
	previousSlots = slots;
	return migoto::BufferElementCount(views[0].SizeInBytes, 0, views[0].StrideInBytes);
}

static std::atomic<bool> sHasRetiredLoadedResources{false};

// The last strong reference to a captured game texture can run tracking callbacks.
// Keep one owner until every descriptor copy has gone and release it outside
// descriptor and mod locks, including when F10 retires a loader generation.
static std::mutex retiredViewsLock;
static std::vector<std::shared_ptr<const DX12TextureView>> retiredViews;
static std::atomic<bool> hasRetiredViews{false};

static void RetireStaticViews(DX12LoadedResource &resource)
{
	if (resource.staticViews.empty())
		return;
	{
		std::lock_guard lock(retiredViewsLock);
		for (auto &[key, view] : resource.staticViews)
			if (view.use_count() > 1)
				retiredViews.push_back(std::move(view));
		hasRetiredViews.store(!retiredViews.empty(), std::memory_order_release);
	}
	resource.staticViews.clear();
}

static void CollectRetiredStaticViews()
{
	if (!hasRetiredViews.load(std::memory_order_acquire))
		return;
	std::vector<std::shared_ptr<const DX12TextureView>> expired;
	std::unique_lock lock(retiredViewsLock, std::try_to_lock);
	if (!lock)
		return;
	std::erase_if(retiredViews, [&](auto &view) {
		if (view.use_count() != 1)
			return false;
		expired.push_back(std::move(view));
		return true;
	});
	hasRetiredViews.store(!retiredViews.empty(), std::memory_order_release);
}

namespace {
struct ActiveNamespacePreloadJob {
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	std::wstring iniNamespace;
	UINT64 generation = 0;
};

std::mutex gNamespacePreloadMutex;
std::vector<ActiveNamespacePreloadJob> gNamespacePreloadQueue;
PTP_WORK gNamespacePreloadWork = nullptr;
std::atomic<bool> gNamespacePreloadShuttingDown{false};
#ifdef PROJECTBUNNY_DX12_AUDIT
std::atomic<bool> gAuditNamespacePreloadEnabled{false};
#endif

bool IsNamespacePreloadProcessTerminating() noexcept
{
	using Fn = BOOLEAN(NTAPI *)(void);
	static const Fn fn = []() noexcept -> Fn {
		HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		return ntdll ? reinterpret_cast<Fn>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
	}();
	return fn && fn() != FALSE;
}

bool HasVramHeadroomForNamespacePreload(UINT64 maxBudgetPercent) noexcept
{
#ifdef PROJECTBUNNY_DX12_AUDIT
	if (gAuditNamespacePreloadEnabled.load(std::memory_order_relaxed))
		return true;
#endif
	const UINT64 budget = gVramDiagLastBudgetBytes.load(std::memory_order_relaxed);
	if (budget == 0)
		return true;
	const UINT64 usage = gVramDiagLastProcessUsageBytes.load(std::memory_order_relaxed);
	return usage < (budget * maxBudgetPercent) / 100ull;
}

void ClearPendingNamespacePreloadQueue() noexcept
{
	std::vector<ActiveNamespacePreloadJob> dropped;
	{
		std::lock_guard lock(gNamespacePreloadMutex);
		dropped.swap(gNamespacePreloadQueue);
	}
}

VOID CALLBACK ActiveNamespacePreloadWorkCallback(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK)
{
	for (;;) {
		if (gNamespacePreloadShuttingDown.load(std::memory_order_acquire) ||
			IsNamespacePreloadProcessTerminating())
			return;

		ActiveNamespacePreloadJob job;
		{
			std::lock_guard lock(gNamespacePreloadMutex);
			if (gNamespacePreloadQueue.empty())
				return;
			job = std::move(gNamespacePreloadQueue.front());
			gNamespacePreloadQueue.erase(gNamespacePreloadQueue.begin());
		}
		if (!job.device || job.iniNamespace.empty() ||
			job.generation != DX12ModGetReloadGenerationFast() ||
			!HasVramHeadroomForNamespacePreload(76))
			continue;

		std::vector<std::wstring> pendingBuffers;
		std::vector<std::wstring> pendingTextures;
		{
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			if (job.generation == gReloadGeneration) {
				for (const auto &[resName, cfg] : gModResources) {
					if (cfg.filename.empty() || !cfg.data.empty() ||
						cfg.recordingComputeResource || cfg.drawLocalAlias ||
						cfg.iniNamespace.empty() ||
						_wcsicmp(cfg.iniNamespace.c_str(), job.iniNamespace.c_str()) != 0)
						continue;
					const bool isPersistentRw = IsPersistentRwTextureConfig(cfg);
					if (isPersistentRw)
						continue;
					const bool isTex = DX12DdsTextureLoadUtils::ResourceConfigLooksLikeTexture(cfg);
					const auto loadedIt = gLoadedResources.find(resName);
					if (isTex) {
						const bool alreadyLoaded = loadedIt != gLoadedResources.end() &&
							(loadedIt->second.failed ||
							 (loadedIt->second.drawSrvTextureResource && loadedIt->second.drawSrvCpu.ptr));
						if (!alreadyLoaded)
							pendingTextures.push_back(resName);
					} else if (ResourceConfigLooksLikeBuffer(cfg)) {
						const bool alreadyLoaded = loadedIt != gLoadedResources.end() &&
							(loadedIt->second.failed || loadedIt->second.resource);
						if (!alreadyLoaded)
							pendingBuffers.push_back(resName);
					}
				}
			}
			ReleaseSRWLockShared(&gModLock);
		}

		std::sort(pendingBuffers.begin(), pendingBuffers.end());
		std::sort(pendingTextures.begin(), pendingTextures.end());

		for (const auto &bufName : pendingBuffers) {
			if (gNamespacePreloadShuttingDown.load(std::memory_order_acquire) ||
				IsNamespacePreloadProcessTerminating() ||
				job.generation != DX12ModGetReloadGenerationFast())
				break;
			EnsureLoadedResourceForCommandList(job.device.Get(), bufName);
		}
		for (const auto &texName : pendingTextures) {
			if (gNamespacePreloadShuttingDown.load(std::memory_order_acquire) ||
				IsNamespacePreloadProcessTerminating() ||
				job.generation != DX12ModGetReloadGenerationFast() ||
				!HasVramHeadroomForNamespacePreload(76))
				break;
			DX12DdsTextureLoadUtils::EnsureResidentTexture(job.device.Get(), texName, false, nullptr);
		}
	}
}
} // namespace

void DX12ModScheduleActiveNamespacePreload(
	ID3D12Device *device,
	int32_t nsIndex,
	const std::wstring &iniNamespace,
	UINT64 generation)
{
	if (!device || nsIndex < 0 || static_cast<size_t>(nsIndex) >= kMaxPreSkinNamespaces ||
		iniNamespace.empty() || !DX12StageGates::Enabled(DX12StageGates::Gate::ModActiveNamespacePreload))
		return;
#ifdef PROJECTBUNNY_DX12_AUDIT
	if (!gAuditNamespacePreloadEnabled.load(std::memory_order_acquire))
		return;
#endif
	if (gNamespacePreloadShuttingDown.load(std::memory_order_acquire) ||
		IsNamespacePreloadProcessTerminating())
		return;
	if (!HasVramHeadroomForNamespacePreload(74))
		return;
	if (gPreSkinNamespacePreloadQueued[static_cast<size_t>(nsIndex)].exchange(1, std::memory_order_acq_rel) != 0)
		return;

	auto *rawDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	if (!rawDevice)
		rawDevice = device;

	bool queued = false;
	{
		std::lock_guard lock(gNamespacePreloadMutex);
		if (!gNamespacePreloadShuttingDown.load(std::memory_order_relaxed)) {
			if (!gNamespacePreloadWork)
				gNamespacePreloadWork = CreateThreadpoolWork(ActiveNamespacePreloadWorkCallback, nullptr, nullptr);
			if (gNamespacePreloadWork && gNamespacePreloadQueue.size() < 16) {
				ActiveNamespacePreloadJob job;
				job.device = rawDevice;
				job.iniNamespace = iniNamespace;
				job.generation = generation;
				gNamespacePreloadQueue.push_back(std::move(job));
				// Submit while holding gNamespacePreloadMutex so concurrent
				// DX12ShutdownActiveNamespacePreload cannot close gNamespacePreloadWork
				// before SubmitThreadpoolWork observes it.
				SubmitThreadpoolWork(gNamespacePreloadWork);
				queued = true;
			}
		}
	}
	if (!queued)
		gPreSkinNamespacePreloadQueued[static_cast<size_t>(nsIndex)].store(0, std::memory_order_release);
}

void DX12ShutdownActiveNamespacePreload()
{
	gNamespacePreloadShuttingDown.store(true, std::memory_order_release);
	PTP_WORK work = nullptr;
	std::vector<ActiveNamespacePreloadJob> dropped;
	{
		std::lock_guard lock(gNamespacePreloadMutex);
		dropped.swap(gNamespacePreloadQueue);
		work = std::exchange(gNamespacePreloadWork, nullptr);
	}
	dropped.clear();
	if (work && !IsNamespacePreloadProcessTerminating()) {
		WaitForThreadpoolWorkCallbacks(work, TRUE);
		CloseThreadpoolWork(work);
	}
}

#ifdef PROJECTBUNNY_DX12_AUDIT
void DX12SetAuditActiveNamespacePreloadEnabled(bool enabled)
{
	if (enabled)
		gNamespacePreloadShuttingDown.store(false, std::memory_order_release);
	gAuditNamespacePreloadEnabled.store(enabled, std::memory_order_release);
	if (!enabled)
		ClearPendingNamespacePreloadQueue();
}

void DX12WaitActiveNamespacePreloadForAudit()
{
	PTP_WORK work = nullptr;
	{
		std::lock_guard lock(gNamespacePreloadMutex);
		work = gNamespacePreloadWork;
	}
	if (work)
		WaitForThreadpoolWorkCallbacks(work, FALSE);
}
#endif

void ReleaseLoadedResourcesLocked()
{
	ClearPendingNamespacePreloadQueue();
	// The new config has been published under gModLock. Ignore in-flight loads
	// from the retiring generation even if there were no resident buffers yet.
	unsigned candidates = 0;
	for (const auto &[name, cfg] : gModResources) {
		if (!IsStaticIndexFile(cfg))
			continue;
		const auto layout = ResolveModBufferLayout(cfg, 0);
		const unsigned stride = StaticIndexStride(cfg.type, layout.format);
		if (!stride || ((cfg.hasByteWidth || cfg.hasArraySize) && (!layout.byteWidth ||
			layout.byteWidth > gStaticIndexPages.MaxAllocation || layout.byteWidth % stride)))
			continue;
		if (++candidates == 17)
			break;
	}
	gStaticIndexPages.Reset(candidates, gReloadGeneration);
	DX12DrawTextureCaptureUtils::ClearNullViewsLocked();
	DX12DrawTextureCaptureUtils::ClearCopyReusePool();
	if (gLoadedResources.empty())
		return;
	// Swap the map intact so outstanding read handles keep their node address.
	auto nextOwner = std::make_shared<DX12LoadedResourceMap>();
	auto &retired = gRetiredLoadedResources.emplace_back();
	retired.resources = std::exchange(gLoadedResourceReadOwner, std::move(nextOwner));
	retired.resources->swap(gLoadedResources);
	retired.retirePresent = DX12RuntimeState::GetPresentCount();
	sHasRetiredLoadedResources.store(true, std::memory_order_relaxed);
	gLoadedResourcesEraseEpoch.fetch_add(1, std::memory_order_release);
	gHasEvictableFileTextures.store(false, std::memory_order_release);
	gEvictLastActiveState.clear();
}

UINT64 DX12VramEvictionVersion()
{
	return gVramEvictionVersion.load(std::memory_order_acquire);
}

UINT64 DX12DynamicRtPayloadVersion()
{
	return gDynamicRtPayloadVersion.load(std::memory_order_acquire);
}

void DX12BumpVramEvictionVersion()
{
	gVramEvictionVersion.fetch_add(1, std::memory_order_release);
}

void DX12AdvanceVramEvictTestClockMs(UINT64 deltaMs)
{
	gVramEvictTestClockOffsetMs.fetch_add(deltaMs, std::memory_order_relaxed);
}


static void EvictIdleLoadedResourcesLocked(
	UINT64 currentPresent, UINT64 currentTickMs, DX12VramPressure pressure,
	UINT64 softCapBytes, bool *outUnderPressure)
{
	// Count <captured> aliases per primaryTextureView and track each alias's latest
	// usage so we never evict a file texture that is still pinned externally (e.g.,
	// static texture replacement descriptor, alias/pool, or active <captured> ref).
	std::unordered_map<const DX12TextureView *, long> capturedRefCounts;
	std::unordered_map<const DX12TextureView *, UINT64> capturedLatestUsed;
	for (const auto &[key, rec] : gLoadedResources) {
		if (rec.path == L"<captured>" && rec.primaryTextureView && rec.primaryTextureView->isFileTexture) {
			const DX12TextureView *ptr = rec.primaryTextureView.get();
			++capturedRefCounts[ptr];
			const UINT64 recUsed = (std::max)(rec.ReadLastUsedPresent(), rec.primaryTextureView->ReadLastUsedPresent());
			auto &latest = capturedLatestUsed[ptr];
			if (recUsed > latest)
				latest = recUsed;
		}
	}

	UINT64 totalEvictableBytes = 0;
	size_t totalEvictableCount = 0;
	std::vector<EvictCandidate> candidates;
	gVramDiagEvictRuns.fetch_add(1, std::memory_order_relaxed);
	for (const auto &[key, rec] : gLoadedResources) {
		if (!IsRecordEligibleForEviction(rec))
			continue;
		++totalEvictableCount;
		totalEvictableBytes += rec.estimatedVramBytes;
		// Skip records whose views are still externally pinned (static texture
		// replacements, active command lists, resource pools, etc.): evicting them
		// would not free VRAM and would trigger duplicate uploads on next lookup.
		bool externallyPinned = false;
		UINT64 lastUsed = rec.ReadLastUsedPresent();
		if (rec.primaryTextureView) {
			const DX12TextureView *primaryPtr = rec.primaryTextureView.get();
			const UINT64 viewUsed = rec.primaryTextureView->ReadLastUsedPresent();
			if (viewUsed > lastUsed)
				lastUsed = viewUsed;
			const auto capLatestIt = capturedLatestUsed.find(primaryPtr);
			if (capLatestIt != capturedLatestUsed.end() && capLatestIt->second > lastUsed)
				lastUsed = capLatestIt->second;
			const auto capRefIt = capturedRefCounts.find(primaryPtr);
			const long capturedRefs = capRefIt != capturedRefCounts.end() ? capRefIt->second : 0;
			if (rec.primaryTextureView.use_count() > 1 + capturedRefs)
				externallyPinned = true;
		}
		for (const auto &[viewKey, staticView] : rec.staticViews) {
			if (!staticView)
				continue;
			const UINT64 viewUsed = staticView->ReadLastUsedPresent();
			if (viewUsed > lastUsed)
				lastUsed = viewUsed;
			if (staticView.use_count() > 1)
				externallyPinned = true;
		}
		if (externallyPinned) {
			gEvictLastActiveState[key] = {lastUsed, currentTickMs};
			continue;
		}
		auto activeIt = gEvictLastActiveState.find(key);
		if (activeIt == gEvictLastActiveState.end() || lastUsed > activeIt->second.first) {
			gEvictLastActiveState[key] = {lastUsed, currentTickMs};
			activeIt = gEvictLastActiveState.find(key);
		}
		const UINT64 idleMs = currentTickMs >= activeIt->second.second ? (currentTickMs - activeIt->second.second) : 0ull;
		const UINT64 idlePresents = currentPresent >= lastUsed ? (currentPresent - lastUsed) : 0ull;
		if (idlePresents >= kVramEvictCriticalIdlePresents || idleMs >= kVramEvictNormalIdleMs)
			candidates.push_back({key, lastUsed, idlePresents, idleMs, rec.estimatedVramBytes});
	}
	const bool softCapExceeded = totalEvictableBytes > softCapBytes;
	const bool memPressure = pressure.bytesToFree != 0;
	const bool underPressure = memPressure || (softCapExceeded && !pressure.ampleHeadroom);
	if (outUnderPressure)
		*outUnderPressure = underPressure;
	if (candidates.empty()) {
		gHasEvictableFileTextures.store(totalEvictableCount > 0, std::memory_order_release);
		return;
	}
	std::sort(candidates.begin(), candidates.end(), [](const EvictCandidate &a, const EvictCandidate &b) {
		if (a.idlePresents != b.idlePresents)
			return a.idlePresents > b.idlePresents;
		return a.estimatedVramBytes > b.estimatedVramBytes;
	});

	std::vector<const EvictCandidate *> toEvict;
	UINT64 evictedBytes = 0;
	const UINT64 softCapExcess = softCapExceeded ? (totalEvictableBytes - softCapBytes) : 0ull;
	const UINT64 pressureIdleMs = memPressure
		? kVramEvictPressureIdleMs
		: (pressure.ampleHeadroom ? kVramEvictAmpleSoftCapIdleMs : kVramEvictModerateIdleMs);
	const UINT64 pressureIdlePresents = memPressure
		? kVramEvictPressureIdlePresents
		: kVramEvictModerateIdlePresents;
	for (const auto &cand : candidates) {
		const bool expiredNormal = cand.idleMs >= kVramEvictNormalIdleMs;
		const bool idleEnoughForPressure = pressure.critical
			? (cand.idlePresents >= kVramEvictCriticalIdlePresents)
			: (cand.idlePresents >= pressureIdlePresents && cand.idleMs >= pressureIdleMs);
		const bool neededForPressure = idleEnoughForPressure && pressure.NeedsMoreBytes(evictedBytes, softCapExcess);
		if (!expiredNormal && !neededForPressure)
			continue;
		toEvict.push_back(&cand);
		evictedBytes += cand.estimatedVramBytes;
	}
	if (toEvict.empty()) {
		gHasEvictableFileTextures.store(totalEvictableCount > 0, std::memory_order_release);
		return;
	}

	// Bump erase epoch BEFORE extracting nodes so caches stop touching them immediately.
	// Nodes are moved intact via extract()/insert() without destroying or mutating their contents
	// until RetiredLoadedResourcePresentDelay presents have elapsed.
	gLoadedResourcesEraseEpoch.fetch_add(1, std::memory_order_release);
	DX12RetiredLoadedResourceBatch retired;
	retired.resources = std::make_shared<DX12LoadedResourceMap>();
	retired.retirePresent = DX12RuntimeState::GetPresentCount();
	size_t evictedCount = 0;
	std::unordered_set<ID3D12Resource *> evictedFileResources;
	evictedFileResources.reserve(toEvict.size());
	for (const EvictCandidate *cand : toEvict) {
		auto node = gLoadedResources.extract(cand->key);
		if (!node.empty()) {
			gEvictLastActiveState.erase(cand->key);
			if (node.mapped().drawSrvTextureResource) {
				evictedFileResources.insert(node.mapped().drawSrvTextureResource);
				DX12ForgetResourceContentGeneration(node.mapped().drawSrvTextureResource);
			}
			if (node.mapped().primaryTextureView && node.mapped().primaryTextureView->resource)
				DX12ForgetResourceContentGeneration(node.mapped().primaryTextureView->resource.Get());
			retired.resources->insert(std::move(node));
			++evictedCount;
		}
	}
	if (!evictedFileResources.empty()) {
		// capturedLatestUsed already rolled every <captured> alias's latest usage into its
		// backing file texture before eviction eligibility was decided, so any <captured>
		// alias referencing an already-evicted file resource can be retired alongside it
		// (including wall-clock evictions at low FPS where capIdle < 300 frames).
		std::vector<std::wstring> staleCapturedKeys;
		for (const auto &[key, rec] : gLoadedResources) {
			if (rec.path == L"<captured>" &&
				rec.primaryTextureView &&
				rec.primaryTextureView->isFileTexture &&
				rec.primaryTextureView->resource &&
				evictedFileResources.contains(rec.primaryTextureView->resource.Get())) {
				staleCapturedKeys.push_back(key);
			}
		}
		for (const auto &capKey : staleCapturedKeys) {
			auto node = gLoadedResources.extract(capKey);
			if (!node.empty())
				retired.resources->insert(std::move(node));
		}
	}
	if (evictedCount > 0) {
		gVramDiagEvictTotalCount.fetch_add(evictedCount, std::memory_order_relaxed);
		gVramDiagEvictTotalBytes.fetch_add(evictedBytes, std::memory_order_relaxed);
		gRetiredLoadedResources.push_back(std::move(retired));
		sHasRetiredLoadedResources.store(true, std::memory_order_relaxed);
		// Force the next eviction check to re-query DXGI VRAM usage rather than
		// repeatedly over-evicting for up to 5 seconds on stale pressure readings.
		gVramPressureCache = {};
		// Bump dedicated VRAM eviction epoch instead of DX12PipelineRetirementGeneration
		// so DX12PipelineLifetime's ring-ticket invariant (ticket == gen + 1) stays intact.
		DX12BumpVramEvictionVersion();
		DX12_LOG("DX12VramEvict",
			"event=evict_idle_file_textures,count=%zu,evictedMB=%.1f,remainingEvictableMB=%.1f,underPressure=%d,memPressure=%d,present=%llu",
			evictedCount,
			static_cast<double>(evictedBytes) / (1024.0 * 1024.0),
			static_cast<double>(totalEvictableBytes > evictedBytes ? totalEvictableBytes - evictedBytes : 0ull) / (1024.0 * 1024.0),
			underPressure ? 1 : 0,
			memPressure ? 1 : 0,
			static_cast<unsigned long long>(currentPresent));
	}
	const size_t remainingCount = totalEvictableCount > evictedCount ? totalEvictableCount - evictedCount : 0;
	gHasEvictableFileTextures.store(remainingCount > 0, std::memory_order_release);
}


void RetireExpiredLoadedResources()
{
	DX12UploadChannelDrainCompleted();
	CollectRetiredStaticViews();
	if (sHasRetiredLoadedResources.load(std::memory_order_relaxed) && TryAcquireSRWLockExclusive(&gModLock)) {
		std::vector<DX12RetiredLoadedResourceBatch> expired;
		if (!InterlockedCompareExchange(&gActiveLoadedResourceSnapshots, 0, 0)) {
			const LONG present = DX12RuntimeState::GetPresentCount();
			std::erase_if(gRetiredLoadedResources, [&](DX12RetiredLoadedResourceBatch &entry) {
				const UINT age = static_cast<UINT>(present) - static_cast<UINT>(entry.retirePresent);
				if (age < RetiredLoadedResourcePresentDelay || entry.resources.use_count() != 1)
					return false;
				expired.push_back(std::move(entry));
				return true;
			});
		}
		sHasRetiredLoadedResources.store(!gRetiredLoadedResources.empty(), std::memory_order_relaxed);
		ReleaseSRWLockExclusive(&gModLock);
		for (auto &batch : expired)
			for (auto &item : *batch.resources)
				ReleaseLoadedResourceObjects(&item.second);
	}

	const UINT64 currentPresent = CurrentPresentCountU64();
	UINT64 lastCheck = gLastEvictCheckPresent.load(std::memory_order_relaxed);
	if (currentPresent < lastCheck) {
		gLastEvictCheckPresent.compare_exchange_weak(lastCheck, currentPresent, std::memory_order_relaxed);
		return;
	}
	if (currentPresent - lastCheck < kVramEvictCheckIntervalPresents)
		return;

	// A slow DXGI call can overlap a later check. Never block a present or
	// let two scans consume the same sample. A busy scanner must not move
	// the check deadline for the next present.
	std::unique_lock scanLock(gVramScanMutex, std::try_to_lock);
	if (!scanLock || !gLastEvictCheckPresent.compare_exchange_strong(
			lastCheck, currentPresent, std::memory_order_relaxed))
		return;
	bool underPressure = false;
	if (gHasEvictableFileTextures.load(std::memory_order_acquire)) {
		const UINT64 currentTickMs = CurrentVramEvictTickMs();
		if (gVramPressureCache.QueryDue(currentTickMs)) {
			// A missed device lookup leaves the next scan free to retry.
			gVramPressureCache = {};
			Microsoft::WRL::ComPtr<ID3D12Device> device;
			if (TryAcquireSRWLockShared(&gModLock)) {
				for (const auto &[key, rec] : gLoadedResources) {
					if (IsRecordEligibleForEviction(rec) && rec.drawSrvTextureResource) {
						rec.drawSrvTextureResource->GetDevice(IID_PPV_ARGS(&device));
						break;
					}
				}
				ReleaseSRWLockShared(&gModLock);
			}
			if (device) {
				DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
				const bool success = QueryProcessLocalVram(device.Get(), &memInfo) && memInfo.Budget > 0;
				gVramPressureCache.Record(currentTickMs, success, memInfo.CurrentUsage, memInfo.Budget);
				if (success) {
					gVramDiagLastProcessUsageBytes.store(memInfo.CurrentUsage, std::memory_order_relaxed);
					gVramDiagLastBudgetBytes.store(memInfo.Budget, std::memory_order_relaxed);
				}
			}
		}
		const auto pressure = gVramPressureCache.Read(currentTickMs);
		underPressure = pressure.bytesToFree != 0;
		if (TryAcquireSRWLockExclusive(&gModLock)) {
			const UINT64 lastBudget = gVramDiagLastBudgetBytes.load(std::memory_order_relaxed);
			const UINT64 softCapBytes = ComputeEffectiveVramSoftCapBytes(lastBudget);
			EvictIdleLoadedResourcesLocked(currentPresent, currentTickMs, pressure, softCapBytes, &underPressure);
			ReleaseSRWLockExclusive(&gModLock);
		}
	}
	DX12EvictIdleTextureCopyReusePool(currentPresent, underPressure);
}

void DX12AppendVramDiagJson(std::string &json)
{
	size_t evictableCnt = 0, nonEvictTexCnt = 0, bufCnt = 0, retiredBatches = 0;
	UINT64 evictableBytes = 0, nonEvictTexBytes = 0, bufBytes = 0;
	if (TryAcquireSRWLockShared(&gModLock)) {
		retiredBatches = gRetiredLoadedResources.size();
		for (const auto &[key, rec] : gLoadedResources) {
			if (IsRecordEligibleForEviction(rec)) {
				++evictableCnt;
				evictableBytes += rec.estimatedVramBytes;
			} else if (rec.drawSrvTextureResource || rec.primaryTextureView) {
				++nonEvictTexCnt;
				nonEvictTexBytes += rec.estimatedVramBytes;
			} else if (rec.resource) {
				++bufCnt;
				bufBytes += rec.byteWidth;
			}
		}
		ReleaseSRWLockShared(&gModLock);
	}
	auto toMb = [](UINT64 b) -> UINT64 { return b / (1024ull * 1024ull); };
	json += ",\"vram\":{";
	json += "\"process_mb\":" + std::to_string(toMb(gVramDiagLastProcessUsageBytes.load(std::memory_order_relaxed)));
	json += ",\"budget_mb\":" + std::to_string(toMb(gVramDiagLastBudgetBytes.load(std::memory_order_relaxed)));
	json += ",\"evictable_tex_cnt\":" + std::to_string(evictableCnt);
	json += ",\"evictable_tex_mb\":" + std::to_string(toMb(evictableBytes));
	json += ",\"other_tex_cnt\":" + std::to_string(nonEvictTexCnt);
	json += ",\"other_tex_mb\":" + std::to_string(toMb(nonEvictTexBytes));
	json += ",\"buf_cnt\":" + std::to_string(bufCnt);
	json += ",\"buf_mb\":" + std::to_string(toMb(bufBytes));
	json += ",\"retired_batches\":" + std::to_string(retiredBatches);
	json += ",\"evict_runs\":" + std::to_string(gVramDiagEvictRuns.load(std::memory_order_relaxed));
	json += ",\"evict_total_cnt\":" + std::to_string(gVramDiagEvictTotalCount.load(std::memory_order_relaxed));
	json += ",\"evict_total_mb\":" + std::to_string(toMb(gVramDiagEvictTotalBytes.load(std::memory_order_relaxed)));
	json += ",\"mip0_skip_cnt\":" + std::to_string(DX12DdsTextureLoadUtils::sMip0SkipCount.load(std::memory_order_relaxed));
	json += ",\"mip0_saved_mb\":" + std::to_string(toMb(DX12DdsTextureLoadUtils::sMip0SavedBytes.load(std::memory_order_relaxed)));
	json += "}";
}


void ReleaseLoadedResourceObjects(DX12LoadedResource *resource)
{
	if (!resource)
		return;
	gLoadedResourcesEraseEpoch.fetch_add(1, std::memory_order_release);
	if (resource->resource) {
		resource->resource->Release();
		resource->resource = nullptr;
	}
	if (resource->uavResource) {
		RetirePreSkinResource(resource->uavResource);
		std::atomic_ref(resource->uavResource).store(nullptr, std::memory_order_release);
	}
	if (resource->uavCounterResource) {
		RetirePreSkinResource(resource->uavCounterResource);
		resource->uavCounterResource = nullptr;
	}
	std::atomic_ref(resource->uavGpuSubmitted).store(0u, std::memory_order_release);
	std::atomic_ref(resource->uavDirtyOnList).store(nullptr, std::memory_order_release);
	if (!resource->evictableFileTexture &&
		(resource->rtvHeap || resource->dsvHeap || resource->uavHeap ||
		 resource->drawSrvTextureResource || !resource->copyDescVariants.empty())) {
		gDynamicRtPayloadVersion.fetch_add(1, std::memory_order_release);
	}
	for (auto &v : resource->copyDescVariants)
		ReleaseCopyDescVariantObjects(v);
	resource->copyDescVariants.clear();
	if (resource->uavHeap) {
		RetirePreSkinDescriptorHeap(resource->uavHeap);
		resource->uavHeap = nullptr;
	}
	if (resource->srvResource) {
		resource->srvResource->Release();
		resource->srvResource = nullptr;
	}
	if (resource->srvHeap) {
		resource->srvHeap->Release();
		resource->srvHeap = nullptr;
	}
	if (resource->drawSrvTextureResource) {
		RetirePreSkinResource(resource->drawSrvTextureResource);
		resource->drawSrvTextureResource = nullptr;
	}
	if (resource->drawSrvUploadResource) {
		RetirePreSkinResource(resource->drawSrvUploadResource);
		resource->drawSrvUploadResource = nullptr;
	}
	if (resource->drawSrvHeap) {
		RetirePreSkinDescriptorHeap(resource->drawSrvHeap);
		resource->drawSrvHeap = nullptr;
	}
	if (resource->rtvHeap) {
		RetirePreSkinDescriptorHeap(resource->rtvHeap);
		resource->rtvHeap = nullptr;
	}
	if (resource->dsvHeap) {
		RetirePreSkinDescriptorHeap(resource->dsvHeap);
		resource->dsvHeap = nullptr;
	}
	if (resource->soBuffer) {
		RetirePreSkinResource(resource->soBuffer);
		resource->soBuffer = nullptr;
	}
	if (resource->soCounter) {
		RetirePreSkinResource(resource->soCounter);
		resource->soCounter = nullptr;
	}
	resource->soByteWidth = 0;
	resource->rtvCpu = {};
	resource->dsvCpu = {};
	for (std::map<UINT64, ID3D12DescriptorHeap*>::iterator heapIt =
		     resource->drawSrvCompatibleHeaps.begin();
	     heapIt != resource->drawSrvCompatibleHeaps.end(); ++heapIt) {
		if (heapIt->second)
			RetirePreSkinDescriptorHeap(heapIt->second);
	}
	resource->drawSrvCompatibleHeaps.clear();
	resource->drawSrvCompatibleCpus.clear();
	RetireStaticViews(*resource);
	resource->primaryTextureView.reset();
	resource->immutableCpuBytes.reset();
	resource->staticIndexPage.reset();
	resource->drawSrvCpu = {};
	resource->evictableFileTexture = false;
	resource->estimatedVramBytes = 0;
	resource->lastUsedPresent = 0;
}

static DXGI_FORMAT ResolveDepthResourceBackingFormat(DXGI_FORMAT depthFormat, DXGI_FORMAT *outSrvFormat)
{
	switch (depthFormat) {
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_TYPELESS:
		if (outSrvFormat) *outSrvFormat = DXGI_FORMAT_R32_FLOAT;
		return DXGI_FORMAT_R32_TYPELESS;
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_TYPELESS:
		if (outSrvFormat) *outSrvFormat = DXGI_FORMAT_R16_UNORM;
		return DXGI_FORMAT_R16_TYPELESS;
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24G8_TYPELESS:
		if (outSrvFormat) *outSrvFormat = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		return DXGI_FORMAT_R24G8_TYPELESS;
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
		if (outSrvFormat) *outSrvFormat = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		return DXGI_FORMAT_R32G8X24_TYPELESS;
	default:
		if (outSrvFormat) *outSrvFormat = DXGI_FORMAT_R32_FLOAT;
		return DXGI_FORMAT_R32_TYPELESS;
	}
}

static DXGI_FORMAT ResolveTypedRtvFormat(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
	case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
	case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
	case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
	case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
	case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
	case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
	case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
	default: return format;
	}
}

bool DX12EnsureNamedRenderTargetView(ID3D12Device *device, const std::wstring &name,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outResource, D3D12_CPU_DESCRIPTOR_HANDLE &outRtv,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap, D3D12_RESOURCE_STATES &outRestoreState,
	bool requireRenderTargetFlag)
{
	if (!device || name.empty())
		return false;
	const std::wstring resolved = gResourceAliases.Resolve(name);
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	auto entryIt = gLoadedResources.find(resolved);
	if (entryIt != gLoadedResources.end()) {
		auto &entry = entryIt->second;
		if (entry.rtvHeap && entry.rtvCpu.ptr && entry.drawSrvTextureResource) {
			Microsoft::WRL::ComPtr<ID3D12Device> owner;
			if (SUCCEEDED(entry.drawSrvTextureResource->GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == device) {
				outResource = entry.drawSrvTextureResource;
				outRtv = entry.rtvCpu;
				outHeap = entry.rtvHeap;
				outRestoreState = DX12ModTextureReadState;
				ReleaseSRWLockExclusive(&gModLock);
				return true;
			}
		}
		ID3D12Resource *existingTex = entry.drawSrvTextureResource;
		if (!existingTex && entry.primaryTextureView)
			existingTex = entry.primaryTextureView->resource.Get();
		if (existingTex) {
			const auto desc = existingTex->GetDesc();
			Microsoft::WRL::ComPtr<ID3D12Device> owner;
			if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
				SUCCEEDED(existingTex->GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == device) {
				const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
				Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap;
				if (SUCCEEDED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap)))) {
					const auto cpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
					DXGI_FORMAT typedFmt = ResolveTypedRtvFormat(desc.Format);
					if (typedFmt != desc.Format && entry.primaryTextureView &&
						entry.primaryTextureView->desc.Format != DXGI_FORMAT_UNKNOWN &&
						!DirectX::IsTypeless(entry.primaryTextureView->desc.Format) &&
						DirectX::MakeTypeless(entry.primaryTextureView->desc.Format) == desc.Format) {
						typedFmt = entry.primaryTextureView->desc.Format;
					}
					if (typedFmt != desc.Format && typedFmt != DXGI_FORMAT_UNKNOWN) {
						D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
						rtvDesc.Format = typedFmt;
						if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
							rtvDesc.ViewDimension = desc.DepthOrArraySize > 1 ?
								D3D12_RTV_DIMENSION_TEXTURE1DARRAY : D3D12_RTV_DIMENSION_TEXTURE1D;
							if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY)
								rtvDesc.Texture1DArray.ArraySize = desc.DepthOrArraySize;
						} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
							rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
							rtvDesc.Texture3D.WSize = desc.DepthOrArraySize;
						} else {
							rtvDesc.ViewDimension = desc.SampleDesc.Count > 1
								? (desc.DepthOrArraySize > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D12_RTV_DIMENSION_TEXTURE2DMS)
								: (desc.DepthOrArraySize > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D);
							if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
								rtvDesc.Texture2DArray.ArraySize = desc.DepthOrArraySize;
							else if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY)
								rtvDesc.Texture2DMSArray.ArraySize = desc.DepthOrArraySize;
						}
						device->CreateRenderTargetView(existingTex, &rtvDesc, cpu);
					} else {
						device->CreateRenderTargetView(existingTex, nullptr, cpu);
					}
					entry.rtvHeap = rtvHeap.Detach();
					entry.rtvCpu = cpu;
					if (!entry.drawSrvTextureResource) {
						existingTex->AddRef();
						entry.drawSrvTextureResource = existingTex;
					}
					SyncActiveHeapsToCopyDescVariantLocked(entry);
					outResource = existingTex;
					outRtv = cpu;
					outHeap = entry.rtvHeap;
					outRestoreState = DX12ModTextureReadState;
					ReleaseSRWLockExclusive(&gModLock);
					return true;
				}
			}
		}
	}
	const auto cfgIt = gModResources.find(resolved);
	if (cfgIt == gModResources.end()) {
		ReleaseSRWLockExclusive(&gModLock);
		return false;
	}
	const auto cfg = cfgIt->second;
	ReleaseSRWLockExclusive(&gModLock);

	// Never allocate a Texture2D render target for buffer resources.
	if (cfg.stride > 0)
		return false;
	if (!cfg.type.empty()) {
		std::wstring lowerType = cfg.type;
		for (auto &ch : lowerType)
			ch = static_cast<wchar_t>(towlower(ch));
		if (lowerType.find(L"buffer") != std::wstring::npos)
			return false;
	}
	if (requireRenderTargetFlag &&
		!(cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)))
		return false;

	const std::wstring lowerRtType = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(cfg.type));
	const bool rtIs1D = lowerRtType == L"texture1d" || lowerRtType == L"texture1darray" ||
		lowerRtType == L"rwtexture1d" || lowerRtType == L"rwtexture1darray";
	const bool rtIs3D = lowerRtType == L"texture3d" || lowerRtType == L"rwtexture3d";
	const bool rtIsCube = lowerRtType == L"texturecube" || lowerRtType == L"texturecubearray" ||
		(!rtIs1D && !rtIs3D && (cfg.miscFlagsMask & static_cast<uint32_t>(Bunny::ResourceMiscFlags::TextureCube)) != 0);

	UINT width = cfg.textureWidth != UINT32_MAX && cfg.textureWidth > 0 ? cfg.textureWidth : 1u;
	UINT height = rtIs1D ? 1u : (cfg.textureHeight != UINT32_MAX && cfg.textureHeight > 0 ? cfg.textureHeight : 1u);
	if (cfg.widthMultiply > 0.0f && cfg.widthMultiply != 1.0f)
		width = (std::max)(1u, static_cast<UINT>(double(width) * cfg.widthMultiply));
	if (!rtIs1D && cfg.heightMultiply > 0.0f && cfg.heightMultiply != 1.0f)
		height = (std::max)(1u, static_cast<UINT>(double(height) * cfg.heightMultiply));
	UINT depthOrArray = 1u;
	if (rtIs3D) {
		depthOrArray = cfg.textureDepth != UINT32_MAX && cfg.textureDepth > 0 ? cfg.textureDepth : 1u;
	} else if (rtIsCube) {
		if (lowerRtType == L"texturecube" || lowerRtType == L"texturecubearray")
			depthOrArray = (cfg.hasArraySize && cfg.arraySize > 0 ? cfg.arraySize : 1u) * 6u;
		else if (cfg.hasArraySize && cfg.arraySize > 0)
			depthOrArray = cfg.arraySize;
		else
			depthOrArray = 6u;
	} else {
		depthOrArray = cfg.hasArraySize && cfg.arraySize > 0 ? cfg.arraySize : 1u;
	}
	const UINT msaaCount = (!rtIs1D && !rtIs3D && !rtIsCube && cfg.msaaCount > 1) ? static_cast<UINT>(cfg.msaaCount) : 1u;
	const UINT msaaQuality = (msaaCount > 1 && cfg.msaaQuality >= 0) ? static_cast<UINT>(cfg.msaaQuality) : 0u;
	const UINT mips = msaaCount > 1 ? 1u :
		(cfg.textureMipLevels == 0u ? ComputeFullMipLevels(width, rtIs1D ? 1u : height, rtIs3D ? depthOrArray : 1u) :
			(cfg.textureMipLevels != UINT32_MAX ? cfg.textureMipLevels : 1u));
	DXGI_FORMAT fmt = cfg.format.empty() ? DXGI_FORMAT_R8G8B8A8_UNORM : ParseDx12ResourceFormat(cfg.format);
	if (fmt == DXGI_FORMAT_UNKNOWN)
		fmt = DXGI_FORMAT_R8G8B8A8_UNORM;

	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = rtIs1D ? D3D12_RESOURCE_DIMENSION_TEXTURE1D :
		(rtIs3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D);
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = static_cast<UINT16>(depthOrArray);
	desc.MipLevels = static_cast<UINT16>(mips);
	desc.Format = fmt;
	desc.SampleDesc.Count = msaaCount;
	desc.SampleDesc.Quality = msaaQuality;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	if (msaaCount == 1 && (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)))
		desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	D3D12_HEAP_PROPERTIES heapProps{ D3D12_HEAP_TYPE_DEFAULT };
	heapProps.CreationNodeMask = heapProps.VisibleNodeMask = 1;
	Microsoft::WRL::ComPtr<ID3D12Resource> texture;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap, srvHeap;
	const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
			DX12ModTextureReadState, nullptr, IID_PPV_ARGS(&texture))) ||
		FAILED(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap))) ||
		!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, srvHeap.GetAddressOf()))
		return false;

	const auto rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const DXGI_FORMAT typedFmt = ResolveTypedRtvFormat(desc.Format);
	if (typedFmt != desc.Format && typedFmt != DXGI_FORMAT_UNKNOWN) {
		D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = typedFmt;
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
			rtvDesc.ViewDimension = desc.DepthOrArraySize > 1 ?
				D3D12_RTV_DIMENSION_TEXTURE1DARRAY : D3D12_RTV_DIMENSION_TEXTURE1D;
			if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY)
				rtvDesc.Texture1DArray.ArraySize = desc.DepthOrArraySize;
		} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
			rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
			rtvDesc.Texture3D.WSize = desc.DepthOrArraySize;
		} else {
			rtvDesc.ViewDimension = desc.SampleDesc.Count > 1
				? (desc.DepthOrArraySize > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D12_RTV_DIMENSION_TEXTURE2DMS)
				: (desc.DepthOrArraySize > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D);
			if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
				rtvDesc.Texture2DArray.ArraySize = desc.DepthOrArraySize;
			else if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY)
				rtvDesc.Texture2DMSArray.ArraySize = desc.DepthOrArraySize;
		}
		device->CreateRenderTargetView(texture.Get(), &rtvDesc, rtvCpu);
	} else {
		device->CreateRenderTargetView(texture.Get(), nullptr, rtvCpu);
	}
	auto srvDesc = DX12DefaultTextureSrv(desc);
	if (DirectX::IsTypeless(srvDesc.Format) && typedFmt != DXGI_FORMAT_UNKNOWN && !DirectX::IsTypeless(typedFmt))
		srvDesc.Format = typedFmt;
	if (rtIsCube && desc.DepthOrArraySize >= 6u && (desc.DepthOrArraySize % 6u) == 0u) {
		if (desc.DepthOrArraySize > 6u) {
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
			srvDesc.TextureCubeArray = { 0, desc.MipLevels, 0, UINT(desc.DepthOrArraySize / 6u), 0.0f };
		} else {
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
			srvDesc.TextureCube = { 0, desc.MipLevels, 0.0f };
		}
	}
	const auto srvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
	device->CreateShaderResourceView(texture.Get(), &srvDesc, srvCpu);
	auto primary = std::make_shared<DX12TextureView>(device, texture.Get(), srvDesc, srvHeap.Get(), 0);

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	auto &slot = gLoadedResources[resolved];
	if (slot.rtvHeap && slot.rtvCpu.ptr && slot.drawSrvTextureResource) {
		outResource = slot.drawSrvTextureResource;
		outRtv = slot.rtvCpu;
		outHeap = slot.rtvHeap;
		outRestoreState = DX12ModTextureReadState;
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	ReleaseLoadedResourceObjects(&slot);
	slot.name = resolved;
	slot.path = L"<render_target>";
	slot.drawSrvTextureResource = texture.Get();
	slot.drawSrvTextureResource->AddRef();
	slot.drawSrvHeap = srvHeap.Get();
	slot.drawSrvHeap->AddRef();
	slot.drawSrvCpu = srvCpu;
	slot.drawSrvFormat = fmt;
	slot.drawSrvDimension = srvDesc.ViewDimension;
	slot.drawSrvWidth = width;
	slot.drawSrvHeight = height;
	slot.drawSrvMipLevels = mips;
	slot.primaryTextureView = std::move(primary);
	slot.rtvHeap = rtvHeap.Get();
	slot.rtvHeap->AddRef();
	slot.rtvCpu = rtvCpu;
	ReleaseSRWLockExclusive(&gModLock);

	outResource = std::move(texture);
	outRtv = rtvCpu;
	outHeap = std::move(rtvHeap);
	outRestoreState = DX12ModTextureReadState;
	return true;
}

bool DX12EnsureNamedDepthStencilView(ID3D12Device *device, const std::wstring &name,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outResource, D3D12_CPU_DESCRIPTOR_HANDLE &outDsv,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap, D3D12_RESOURCE_STATES &outRestoreState)
{
	if (!device || name.empty())
		return false;
	const std::wstring resolved = gResourceAliases.Resolve(name);
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	auto &entry = gLoadedResources[resolved];
	if (entry.dsvHeap && entry.dsvCpu.ptr && entry.drawSrvTextureResource) {
		outResource = entry.drawSrvTextureResource;
		outDsv = entry.dsvCpu;
		outHeap = entry.dsvHeap;
		outRestoreState = DX12ModTextureReadState;
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	ID3D12Resource *existingDs = entry.drawSrvTextureResource;
	if (!existingDs && entry.primaryTextureView)
		existingDs = entry.primaryTextureView->resource.Get();
	if (existingDs) {
		const auto desc = existingDs->GetDesc();
		Microsoft::WRL::ComPtr<ID3D12Device> owner;
		if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
			SUCCEEDED(existingDs->GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == device) {
			const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap;
			if (SUCCEEDED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsvHeap)))) {
				D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
				switch (desc.Format) {
				case DXGI_FORMAT_R16_TYPELESS:        dsvDesc.Format = DXGI_FORMAT_D16_UNORM; break;
				case DXGI_FORMAT_R24G8_TYPELESS:      dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; break;
				case DXGI_FORMAT_R32G8X24_TYPELESS:   dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; break;
				case DXGI_FORMAT_R32_TYPELESS:        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT; break;
				default:                              dsvDesc.Format = desc.Format; break;
				}
				if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
					if (desc.DepthOrArraySize > 1) {
						dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
						dsvDesc.Texture1DArray.ArraySize = desc.DepthOrArraySize;
					} else {
						dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
					}
				} else if (desc.SampleDesc.Count > 1) {
					if (desc.DepthOrArraySize > 1) {
						dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
						dsvDesc.Texture2DMSArray.ArraySize = desc.DepthOrArraySize;
					} else {
						dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
					}
				} else if (desc.DepthOrArraySize > 1) {
					dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
					dsvDesc.Texture2DArray.ArraySize = desc.DepthOrArraySize;
				} else {
					dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
				}
				const auto cpu = dsvHeap->GetCPUDescriptorHandleForHeapStart();
				device->CreateDepthStencilView(existingDs, &dsvDesc, cpu);
				entry.dsvHeap = dsvHeap.Detach();
				entry.dsvCpu = cpu;
				if (!entry.drawSrvTextureResource) {
					existingDs->AddRef();
					entry.drawSrvTextureResource = existingDs;
				}
				SyncActiveHeapsToCopyDescVariantLocked(entry);
				outResource = existingDs;
				outDsv = cpu;
				outHeap = entry.dsvHeap;
				outRestoreState = DX12ModTextureReadState;
				ReleaseSRWLockExclusive(&gModLock);
				return true;
			}
		}
	}
	const auto cfgIt = gModResources.find(resolved);
	if (cfgIt == gModResources.end()) {
		ReleaseSRWLockExclusive(&gModLock);
		return false;
	}
	const auto cfg = cfgIt->second;
	ReleaseSRWLockExclusive(&gModLock);

	const std::wstring lowerDsType = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(cfg.type));
	const bool dsIs1D = lowerDsType == L"texture1d" || lowerDsType == L"texture1darray";
	UINT width = cfg.textureWidth != UINT32_MAX && cfg.textureWidth > 0 ? cfg.textureWidth : 1u;
	UINT height = dsIs1D ? 1u : (cfg.textureHeight != UINT32_MAX && cfg.textureHeight > 0 ? cfg.textureHeight : 1u);
	if (cfg.widthMultiply > 0.0f && cfg.widthMultiply != 1.0f)
		width = (std::max)(1u, static_cast<UINT>(double(width) * cfg.widthMultiply));
	if (!dsIs1D && cfg.heightMultiply > 0.0f && cfg.heightMultiply != 1.0f)
		height = (std::max)(1u, static_cast<UINT>(double(height) * cfg.heightMultiply));
	const UINT dsArraySize = cfg.hasArraySize && cfg.arraySize > 0 ? cfg.arraySize : 1u;
	const UINT msaaCount = (!dsIs1D && cfg.msaaCount > 1) ? static_cast<UINT>(cfg.msaaCount) : 1u;
	const UINT msaaQuality = (msaaCount > 1 && cfg.msaaQuality >= 0) ? static_cast<UINT>(cfg.msaaQuality) : 0u;
	const UINT dsMips = msaaCount > 1 ? 1u :
		(cfg.textureMipLevels == 0u ? ComputeFullMipLevels(width, dsIs1D ? 1u : height, 1u) :
			(cfg.textureMipLevels != UINT32_MAX ? cfg.textureMipLevels : 1u));
	DXGI_FORMAT dsvFmt = cfg.format.empty() ? DXGI_FORMAT_D32_FLOAT : ParseDx12ResourceFormat(cfg.format);
	if (dsvFmt == DXGI_FORMAT_UNKNOWN || dsvFmt == DXGI_FORMAT_R32_TYPELESS)
		dsvFmt = DXGI_FORMAT_D32_FLOAT;
	else if (dsvFmt == DXGI_FORMAT_R16_TYPELESS)
		dsvFmt = DXGI_FORMAT_D16_UNORM;
	else if (dsvFmt == DXGI_FORMAT_R24G8_TYPELESS)
		dsvFmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
	else if (dsvFmt == DXGI_FORMAT_R32G8X24_TYPELESS)
		dsvFmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	DXGI_FORMAT srvFmt = DXGI_FORMAT_R32_FLOAT;
	const DXGI_FORMAT backingFmt = ResolveDepthResourceBackingFormat(dsvFmt, &srvFmt);

	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = dsIs1D ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = static_cast<UINT16>(dsArraySize);
	desc.MipLevels = static_cast<UINT16>(dsMips);
	desc.Format = backingFmt;
	desc.SampleDesc.Count = msaaCount;
	desc.SampleDesc.Quality = msaaQuality;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

	D3D12_HEAP_PROPERTIES heapProps{ D3D12_HEAP_TYPE_DEFAULT };
	heapProps.CreationNodeMask = heapProps.VisibleNodeMask = 1;
	Microsoft::WRL::ComPtr<ID3D12Resource> texture;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap, srvHeap;
	const D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
			DX12ModTextureReadState, nullptr, IID_PPV_ARGS(&texture))) ||
		FAILED(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap))) ||
		!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, srvHeap.GetAddressOf()))
		return false;

	D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
	dsvDesc.Format = dsvFmt;
	if (dsIs1D) {
		if (dsArraySize > 1) {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
			dsvDesc.Texture1DArray.ArraySize = dsArraySize;
		} else {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
		}
	} else if (msaaCount > 1) {
		if (dsArraySize > 1) {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
			dsvDesc.Texture2DMSArray.ArraySize = dsArraySize;
		} else {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
		}
	} else if (dsArraySize > 1) {
		dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
		dsvDesc.Texture2DArray.ArraySize = dsArraySize;
	} else {
		dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	}
	const auto dsvCpu = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	device->CreateDepthStencilView(texture.Get(), &dsvDesc, dsvCpu);

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = srvFmt;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	if (dsIs1D) {
		if (dsArraySize > 1) {
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
			srvDesc.Texture1DArray.MipLevels = dsMips;
			srvDesc.Texture1DArray.ArraySize = dsArraySize;
		} else {
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
			srvDesc.Texture1D.MipLevels = dsMips;
		}
	} else if (msaaCount > 1) {
		if (dsArraySize > 1) {
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
			srvDesc.Texture2DMSArray.ArraySize = dsArraySize;
		} else {
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
		}
	} else if (dsArraySize > 1) {
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Texture2DArray.MipLevels = dsMips;
		srvDesc.Texture2DArray.ArraySize = dsArraySize;
	} else {
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = dsMips;
	}
	const auto srvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
	device->CreateShaderResourceView(texture.Get(), &srvDesc, srvCpu);
	auto primary = std::make_shared<DX12TextureView>(device, texture.Get(), srvDesc, srvHeap.Get(), 0);

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	auto &slot = gLoadedResources[resolved];
	if (slot.dsvHeap && slot.dsvCpu.ptr && slot.drawSrvTextureResource) {
		outResource = slot.drawSrvTextureResource;
		outDsv = slot.dsvCpu;
		outHeap = slot.dsvHeap;
		outRestoreState = DX12ModTextureReadState;
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	ReleaseLoadedResourceObjects(&slot);
	slot.name = resolved;
	slot.path = L"<depth_stencil>";
	slot.drawSrvTextureResource = texture.Get();
	slot.drawSrvTextureResource->AddRef();
	slot.drawSrvHeap = srvHeap.Get();
	slot.drawSrvHeap->AddRef();
	slot.drawSrvCpu = srvCpu;
	slot.drawSrvFormat = srvFmt;
	slot.drawSrvDimension = srvDesc.ViewDimension;
	slot.drawSrvWidth = width;
	slot.drawSrvHeight = height;
	slot.drawSrvMipLevels = dsMips;
	slot.primaryTextureView = std::move(primary);
	slot.dsvHeap = dsvHeap.Get();
	slot.dsvHeap->AddRef();
	slot.dsvCpu = dsvCpu;
	ReleaseSRWLockExclusive(&gModLock);

	outResource = std::move(texture);
	outDsv = dsvCpu;
	outHeap = std::move(dsvHeap);
	outRestoreState = DX12ModTextureReadState;
	return true;
}

bool DX12EnsureNamedStreamOutputBuffer(ID3D12Device *device, const std::wstring &name,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outBuffer, Microsoft::WRL::ComPtr<ID3D12Resource> &outCounter,
	UINT64 &outByteWidth, D3D12_RESOURCE_STATES &outRestoreState)
{
	if (!device || name.empty())
		return false;
	const std::wstring resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(name) : name;
	constexpr D3D12_RESOURCE_STATES kSoReadState =
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	auto &entry = gLoadedResources[resolved];
	if (entry.soBuffer && entry.soCounter && entry.soByteWidth) {
		outBuffer = entry.soBuffer;
		outCounter = entry.soCounter;
		outByteWidth = entry.soByteWidth;
		outRestoreState = kSoReadState;
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	const auto cfgIt = gModResources.find(resolved);
	if (cfgIt == gModResources.end()) {
		ReleaseSRWLockExclusive(&gModLock);
		return false;
	}
	const auto cfg = cfgIt->second;
	ReleaseSRWLockExclusive(&gModLock);

	UINT64 bytes = cfg.hasByteWidth && cfg.byteWidth > 0 ? UINT64(cfg.byteWidth) :
		(cfg.hasArraySize && cfg.arraySize > 0 && cfg.hasStride && cfg.stride > 0 ? UINT64(cfg.arraySize) * cfg.stride :
		(cfg.hasStride && cfg.stride > 0 ? UINT64(cfg.stride) * 64u : 256u));
	bytes = (std::max)(bytes, UINT64{ 16 });
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC bufDesc{};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = bytes;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	D3D12_RESOURCE_DESC counterDesc = bufDesc;
	counterDesc.Width = 256;

	Microsoft::WRL::ComPtr<ID3D12Resource> buffer, counter;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
			kSoReadState, nullptr, IID_PPV_ARGS(&buffer))) ||
		FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &counterDesc,
			D3D12_RESOURCE_STATE_STREAM_OUT, nullptr, IID_PPV_ARGS(&counter))))
		return false;

	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	auto &slot = gLoadedResources[resolved];
	if (slot.soBuffer && slot.soCounter && slot.soByteWidth) {
		outBuffer = slot.soBuffer;
		outCounter = slot.soCounter;
		outByteWidth = slot.soByteWidth;
		outRestoreState = kSoReadState;
		ReleaseSRWLockExclusive(&gModLock);
		return true;
	}
	ReleaseLoadedResourceObjects(&slot);
	slot.name = resolved;
	slot.path = L"<stream_output>";
	slot.soBuffer = buffer.Get();
	slot.soBuffer->AddRef();
	slot.soCounter = counter.Get();
	slot.soCounter->AddRef();
	slot.soByteWidth = bytes;
	slot.resource = buffer.Get();
	slot.resource->AddRef();
	slot.byteWidth = bytes;
	slot.stride = cfg.stride;
	slot.structureStride = cfg.stride;
	slot.format = cfg.format.empty() ? DXGI_FORMAT_UNKNOWN : ParseDx12ResourceFormat(cfg.format);
	ReleaseSRWLockExclusive(&gModLock);

	outBuffer = std::move(buffer);
	outCounter = std::move(counter);
	outByteWidth = bytes;
	outRestoreState = kSoReadState;
	return true;
}

namespace {
struct DX12DynamicSoCounterEntry
{
	ID3D12Device *device = nullptr;
	D3D12_GPU_VIRTUAL_ADDRESS baseVa = 0;
	UINT64 byteWidth = 0;
	UINT64 generation = 0;
	Microsoft::WRL::ComPtr<ID3D12Resource> counter;
};

std::mutex gDynamicSoCounterMutex;
std::vector<DX12DynamicSoCounterEntry> gDynamicSoCounters;
} // namespace

bool DX12CreateTypedRtvForResource(ID3D12Device *device, ID3D12Resource *resource,
	D3D12_CPU_DESCRIPTOR_HANDLE &outRtv, Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap,
	DXGI_FORMAT preferredFormat)
{
	outRtv = {};
	outHeap.Reset();
	if (!device || !resource)
		return false;
	auto *rawDev = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	if (!rawDev || !rawRes)
		return false;
	const auto desc = rawRes->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
		!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	if (FAILED(rawRes->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != rawDev)
		return false;
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(rawDev->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) || !heap)
		return false;
	const auto isDepthOnlyFmt = [](DXGI_FORMAT f) {
		return f == DXGI_FORMAT_D16_UNORM || f == DXGI_FORMAT_D24_UNORM_S8_UINT ||
			f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	};
	DXGI_FORMAT typedFmt = ResolveTypedRtvFormat(desc.Format);
	if (preferredFormat != DXGI_FORMAT_UNKNOWN && !isDepthOnlyFmt(preferredFormat) &&
		!DirectX::IsTypeless(preferredFormat) &&
		DirectX::MakeTypeless(preferredFormat) == DirectX::MakeTypeless(desc.Format))
		typedFmt = preferredFormat;
	const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
	if (typedFmt != desc.Format && typedFmt != DXGI_FORMAT_UNKNOWN) {
		D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = typedFmt;
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
			rtvDesc.ViewDimension = desc.DepthOrArraySize > 1 ?
				D3D12_RTV_DIMENSION_TEXTURE1DARRAY : D3D12_RTV_DIMENSION_TEXTURE1D;
			if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY)
				rtvDesc.Texture1DArray.ArraySize = desc.DepthOrArraySize;
		} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
			rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
			rtvDesc.Texture3D.WSize = desc.DepthOrArraySize;
		} else {
			rtvDesc.ViewDimension = desc.SampleDesc.Count > 1
				? (desc.DepthOrArraySize > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D12_RTV_DIMENSION_TEXTURE2DMS)
				: (desc.DepthOrArraySize > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D);
			if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
				rtvDesc.Texture2DArray.ArraySize = desc.DepthOrArraySize;
			else if (rtvDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY)
				rtvDesc.Texture2DMSArray.ArraySize = desc.DepthOrArraySize;
		}
		rawDev->CreateRenderTargetView(rawRes, &rtvDesc, cpu);
	} else {
		rawDev->CreateRenderTargetView(rawRes, nullptr, cpu);
	}
	outRtv = cpu;
	outHeap = std::move(heap);
	return true;
}

bool DX12CreateTypedDsvForResource(ID3D12Device *device, ID3D12Resource *resource,
	D3D12_CPU_DESCRIPTOR_HANDLE &outDsv, Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap,
	DXGI_FORMAT preferredFormat)
{
	outDsv = {};
	outHeap.Reset();
	if (!device || !resource)
		return false;
	auto *rawDev = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	if (!rawDev || !rawRes)
		return false;
	const auto desc = rawRes->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
		desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
		!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
		return false;
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	if (FAILED(rawRes->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != rawDev)
		return false;
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(rawDev->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) || !heap)
		return false;
	const auto isValidDsvFormat = [](DXGI_FORMAT f) {
		return f == DXGI_FORMAT_D16_UNORM || f == DXGI_FORMAT_D24_UNORM_S8_UINT ||
			f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	};
	D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
	switch (desc.Format) {
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R16_UNORM:
		dsvDesc.Format = DXGI_FORMAT_D16_UNORM; break;
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
		dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; break;
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; break;
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT:
		dsvDesc.Format = DXGI_FORMAT_D32_FLOAT; break;
	default:
		dsvDesc.Format = desc.Format; break;
	}
	if (isValidDsvFormat(preferredFormat) &&
		DirectX::MakeTypeless(preferredFormat) == DirectX::MakeTypeless(desc.Format))
		dsvDesc.Format = preferredFormat;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
		if (desc.DepthOrArraySize > 1) {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
			dsvDesc.Texture1DArray.ArraySize = desc.DepthOrArraySize;
		} else {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
		}
	} else if (desc.SampleDesc.Count > 1) {
		if (desc.DepthOrArraySize > 1) {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
			dsvDesc.Texture2DMSArray.ArraySize = desc.DepthOrArraySize;
		} else {
			dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
		}
	} else if (desc.DepthOrArraySize > 1) {
		dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
		dsvDesc.Texture2DArray.ArraySize = desc.DepthOrArraySize;
	} else {
		dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	}
	const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
	rawDev->CreateDepthStencilView(rawRes, &dsvDesc, cpu);
	outDsv = cpu;
	outHeap = std::move(heap);
	return true;
}

bool DX12EnsureStreamOutputCounterForBuffer(ID3D12Device *device, ID3D12Resource *buffer,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outCounter)
{
	outCounter.Reset();
	if (!device || !buffer)
		return false;
	const auto desc = buffer->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc.Width)
		return false;
	const D3D12_GPU_VIRTUAL_ADDRESS baseVa = buffer->GetGPUVirtualAddress();
	if (!baseVa)
		return false;
	auto *rawDev = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	const UINT64 gen = DX12ModGetReloadGenerationFast();
	{
		std::lock_guard lock(gDynamicSoCounterMutex);
		std::erase_if(gDynamicSoCounters, [gen](const DX12DynamicSoCounterEntry &e) {
			return e.generation != gen;
		});
		for (const auto &e : gDynamicSoCounters) {
			if (e.device == rawDev && e.baseVa == baseVa && e.byteWidth == desc.Width && e.counter) {
				outCounter = e.counter;
				return true;
			}
		}
	}
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC counterDesc{};
	counterDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	counterDesc.Width = 256;
	counterDesc.Height = 1;
	counterDesc.DepthOrArraySize = 1;
	counterDesc.MipLevels = 1;
	counterDesc.SampleDesc.Count = 1;
	counterDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<ID3D12Resource> counter;
	if (FAILED(rawDev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &counterDesc,
			D3D12_RESOURCE_STATE_STREAM_OUT, nullptr, IID_PPV_ARGS(&counter))) || !counter)
		return false;
	{
		std::lock_guard lock(gDynamicSoCounterMutex);
		if (gDynamicSoCounters.size() >= 128)
			gDynamicSoCounters.erase(gDynamicSoCounters.begin());
		gDynamicSoCounters.push_back({ rawDev, baseVa, desc.Width, gen, counter });
	}
	outCounter = std::move(counter);
	return true;
}

bool DX12FindNamedStreamOutputCounter(D3D12_GPU_VIRTUAL_ADDRESS bufferVa,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outCounter, UINT64 &outCounterOffset)
{
	if (!bufferVa)
		return false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	bool found = false;
	for (const auto &[name, entry] : gLoadedResources) {
		if (!entry.soBuffer || !entry.soCounter || !entry.soByteWidth)
			continue;
		const D3D12_GPU_VIRTUAL_ADDRESS baseVa = entry.soBuffer->GetGPUVirtualAddress();
		if (bufferVa >= baseVa && bufferVa < baseVa + entry.soByteWidth) {
			outCounter = entry.soCounter;
			outCounterOffset = 0;
			found = true;
			break;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	if (found)
		return true;
	const UINT64 gen = DX12ModGetReloadGenerationFast();
	std::lock_guard lock(gDynamicSoCounterMutex);
	for (const auto &e : gDynamicSoCounters) {
		if (e.generation == gen && e.counter && bufferVa >= e.baseVa && bufferVa < e.baseVa + e.byteWidth) {
			outCounter = e.counter;
			outCounterOffset = 0;
			return true;
		}
	}
	return false;
}

void DX12ZeroStreamOutputCounter(ID3D12GraphicsCommandList *list, ID3D12Resource *counter)
{
	if (!list || !counter)
		return;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return;
	static std::mutex sZeroMutex;
	static ID3D12Device *sZeroOwner = nullptr;
	static Microsoft::WRL::ComPtr<ID3D12Resource> sZeroUpload;
	Microsoft::WRL::ComPtr<ID3D12Resource> zeroUpload;
	{
		std::lock_guard lock(sZeroMutex);
		if (sZeroOwner == device.Get() && sZeroUpload) {
			zeroUpload = sZeroUpload;
		} else {
			D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
			uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = 256;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			Microsoft::WRL::ComPtr<ID3D12Resource> buf;
			if (SUCCEEDED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buf)))) {
				void *mapped = nullptr;
				const D3D12_RANGE noRead{ 0, 0 };
				if (SUCCEEDED(buf->Map(0, &noRead, &mapped)) && mapped) {
					std::memset(mapped, 0, 256);
					const D3D12_RANGE written{ 0, 256 };
					buf->Unmap(0, &written);
				}
				sZeroOwner = device.Get();
				sZeroUpload = buf;
				zeroUpload = std::move(buf);
			}
		}
	}
	if (!zeroUpload)
		return;
	auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	auto *rawCounter = DX12WrapperRuntimeUtils::UnwrapResource(counter);
	auto *rawZero = DX12WrapperRuntimeUtils::UnwrapResource(zeroUpload.Get());
	D3D12_RESOURCE_BARRIER b{};
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition = { rawCounter, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_DEST };
	rawList->ResourceBarrier(1, &b);
	rawList->CopyBufferRegion(rawCounter, 0, rawZero, 0, sizeof(UINT64));
	std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
	rawList->ResourceBarrier(1, &b);
}

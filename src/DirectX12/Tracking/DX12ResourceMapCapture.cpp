// DX12ResourceMapCapture: CPU-mappable registry and Map/Unmap write capture.
// Split from DX12ResourceTracking.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <intrin.h>


static SRWLOCK gCpuMappableResourceLock = SRWLOCK_INIT;
static std::unordered_set<ID3D12Resource*> gCpuMappableResources;
static std::atomic<UINT64> gCpuMappableResourceGeneration{1};

void RegisterCpuMappableResource(ID3D12Resource *resource)
{
	if (!resource)
		return;
	AcquireSRWLockExclusive(&gCpuMappableResourceLock);
	if (gCpuMappableResources.insert(resource).second)
		gCpuMappableResourceGeneration.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&gCpuMappableResourceLock);
	{
		static volatile LONG registerLogCounter = 0;
		if ((InterlockedIncrement(&registerLogCounter) & 0xFFF) == 1) {
			DX12_LOG("DX12BufferCaptureRegister",
				"stage=registered,resource=%p",
				resource);
		}
	}
}

void UnregisterCpuMappableResource(ID3D12Resource *resource, ID3D12Resource *canonical)
{
	AcquireSRWLockExclusive(&gCpuMappableResourceLock);
	bool removed = resource && gCpuMappableResources.erase(resource) != 0;
	if (canonical && canonical != resource)
		removed = gCpuMappableResources.erase(canonical) != 0 || removed;
	if (removed)
		gCpuMappableResourceGeneration.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&gCpuMappableResourceLock);
}


// RecordDescriptorMerged removed - dead code.  Hooks now call
// DX12DescriptorHeapShadowUtils::RecordDescriptor directly.

// Buffer Content Capture via Map/Unmap hooks
// Like DX11: capture UPLOAD buffer data at Unmap time so Tier 1
// (content CRC32) hashing works.  Maps are tracked per-thread.
struct DX12ResourceMapTracking
{
	ID3D12Resource *resource = nullptr;
	void *data = nullptr;
	UINT subresource = 0;
	UINT mapDepth = 1;
};

struct DX12ResourceMapShard
{
	SRWLOCK lock = SRWLOCK_INIT;
	std::vector<DX12ResourceMapTracking> entries;
};

static constexpr size_t kActiveMapShardCount = 16;
static DX12ResourceMapShard gActiveMapShards[kActiveMapShardCount];
static std::atomic<size_t> gActiveMapCount{ 0 };

static DX12ResourceMapShard &ActiveMapShardFor(ID3D12Resource *resource)
{
	const uintptr_t bits = reinterpret_cast<uintptr_t>(resource);
	return gActiveMapShards[(bits >> 6) & (kActiveMapShardCount - 1)];
}

static void TrackResourceMap(
	ID3D12Resource *resource, UINT subresource, void *data)
{
	DX12ResourceMapShard &shard = ActiveMapShardFor(resource);
	AcquireSRWLockExclusive(&shard.lock);
	for (DX12ResourceMapTracking &active : shard.entries) {
		if (active.resource == resource && active.subresource == subresource) {
			active.data = data;
			if (active.mapDepth != UINT_MAX)
				++active.mapDepth;
			ReleaseSRWLockExclusive(&shard.lock);
			return;
		}
	}
	DX12ResourceMapTracking active;
	active.resource = resource;
	active.data = data;
	active.subresource = subresource;
	shard.entries.push_back(active);
	gActiveMapCount.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&shard.lock);
}

static bool TakeResourceMap(
	ID3D12Resource *resource, UINT subresource, DX12ResourceMapTracking *mapping)
{
	if (!mapping)
		return false;
	DX12ResourceMapShard &shard = ActiveMapShardFor(resource);
	AcquireSRWLockExclusive(&shard.lock);
	for (auto it = shard.entries.begin(); it != shard.entries.end(); ++it) {
		if (it->resource != resource || it->subresource != subresource)
			continue;
		*mapping = *it;
		if (it->mapDepth > 1) {
			--it->mapDepth;
		} else {
			shard.entries.erase(it);
			gActiveMapCount.fetch_sub(1, std::memory_order_release);
		}
		ReleaseSRWLockExclusive(&shard.lock);
		return mapping->data != nullptr;
	}
	ReleaseSRWLockExclusive(&shard.lock);
	return false;
}

// Content capture must not read driver-synchronized (CUDA/DLSS-shared)
// mapped memory: the read blocks until the owning CUDA context is free, but
// that context is held by the middleware call that is waiting for our Unmap
// to return (observed hung 8+ s in the page memcmp loop; no TDR). Restrict
// the capture to Unmaps issued by the game's own modules; middleware
// (nvngx_dlss, sl_*, ...) mappings are never read. The check is cached per
// module so the hot path stays cheap.
struct CallerPageCacheEntry
{
	uintptr_t page = 0;
	bool allowed = false;
};

struct CallerModuleCacheEntry
{
	HMODULE module = nullptr;
	bool allowed = false;
};

static bool IsMiddlewareOrDriverModule(const wchar_t *fullPath, const wchar_t *base)
{
	if (!base || !base[0])
		return true;
	auto startsWithI = [](const wchar_t *s, const wchar_t *prefix) {
		return _wcsnicmp(s, prefix, wcslen(prefix)) == 0;
	};
	static constexpr const wchar_t *kBlockedPrefixes[] = {
		L"nvngx", L"sl.", L"sl_", L"xess", L"ffx_", L"amd_fidelityfx",
		L"dlss", L"cuda", L"nvcuda", L"nvwgf", L"nvldumdx", L"nvapi",
		L"amdxc", L"atidxx", L"igd12", L"igc", L"d3d12core", L"d3d12sdklayers",
		L"dxil", L"dxcompiler"
	};
	for (const wchar_t *prefix : kBlockedPrefixes) {
		if (startsWithI(base, prefix))
			return true;
	}
	if (_wcsicmp(base, L"d3d12.dll") == 0 || _wcsicmp(base, L"dxgi.dll") == 0)
		return true;
	// Never capture mappings triggered from OS/driver system directories
	// (CUDA/GPU driver/D3D runtime DLLs).
	if (fullPath && fullPath[0]) {
		wchar_t lowerPath[MAX_PATH] = {};
		for (size_t i = 0; i + 1 < MAX_PATH && fullPath[i]; ++i)
			lowerPath[i] = static_cast<wchar_t>(towlower(fullPath[i]));
		if (wcsstr(lowerPath, L"\\windows\\system32\\") != nullptr ||
			wcsstr(lowerPath, L"\\windows\\syswow64\\") != nullptr ||
			wcsstr(lowerPath, L"\\driverstore\\") != nullptr)
			return true;
	}
	return false;
}

static bool CaptureAllowedForCaller(const void *caller)
{
	if (!caller)
		return false;
	// Check a page-aligned return-address cache BEFORE GetModuleHandleExW so
	// hot Unmap call sites do not hammer the OS LdrpLoaderLock.
	const uintptr_t page = reinterpret_cast<uintptr_t>(caller) >> 12;
	static thread_local CallerPageCacheEntry sPageCache[16];
	static thread_local UINT sPageCacheNext = 0;
	for (const CallerPageCacheEntry &entry : sPageCache) {
		if (entry.page == page)
			return entry.allowed;
	}

	HMODULE module = nullptr;
	if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(caller), &module) ||
	    !module)
		return false;

	static thread_local CallerModuleCacheEntry sCache[8];
	static thread_local UINT sCacheNext = 0;
	for (const CallerModuleCacheEntry &entry : sCache) {
		if (entry.module == module) {
			CallerPageCacheEntry &pageEntry = sPageCache[sPageCacheNext++ & 15];
			pageEntry.page = page;
			pageEntry.allowed = entry.allowed;
			return entry.allowed;
		}
	}

	wchar_t name[MAX_PATH] = {};
	static const HMODULE processModule = GetModuleHandleW(nullptr);
	bool allowed = module == processModule;
	if (!allowed && GetModuleFileNameW(module, name, MAX_PATH)) {
		const wchar_t *base = wcsrchr(name, L'\\');
		base = base ? base + 1 : name;
		// Allow game/engine modules (Unity, Unreal, RE Engine, Godot, etc.) while
		// strictly blocking CUDA/DLSS/Streamline/XeSS/FSR/GPU-driver/system DLLs
		// so driver-synchronized mappings cannot deadlock in Unmap.
		allowed = !IsMiddlewareOrDriverModule(name, base);
		if (!allowed) {
			// Rate-limited diagnostic so the guard's effect is visible in the
			// log (one line per skipped module).
			static volatile LONG skipLogCounter = 0;
			if ((InterlockedIncrement(&skipLogCounter) & 0x3FF) == 1) {
				DX12_LOG("DX12BufferCaptureSkip",
					"\"module\":\"%S\",\"allowed\":%s",
					name, allowed ? "true" : "false");
			}
		}
	}
	CallerModuleCacheEntry &entry = sCache[sCacheNext++ % 8];
	entry.module = module;
	entry.allowed = allowed;
	CallerPageCacheEntry &pageEntry = sPageCache[sPageCacheNext++ & 15];
	pageEntry.page = page;
	pageEntry.allowed = allowed;
	return allowed;
}

struct DX12CpuMappableLookupCache
{
	ID3D12Resource *resource = nullptr;
	UINT64 generation = 0;
	bool eligible = false;
	bool isUpload = false;
};

static thread_local DX12CpuMappableLookupCache gCpuMappableLookupCache;

static bool IsCpuWritableHeap(const D3D12_HEAP_PROPERTIES &heapProps)
{
	if (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
		heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD)
		return true;
	return heapProps.Type == D3D12_HEAP_TYPE_CUSTOM &&
		(heapProps.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
		 heapProps.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
}

static bool IsCpuMappableHeap(const D3D12_HEAP_PROPERTIES &heapProps)
{
	return IsCpuWritableHeap(heapProps) || heapProps.Type == D3D12_HEAP_TYPE_READBACK;
}

static bool IsCpuMappableTrackedResource(ID3D12Resource *resource)
{
	const UINT64 generation =
		gCpuMappableResourceGeneration.load(std::memory_order_acquire);
	if (gCpuMappableLookupCache.resource == resource &&
		gCpuMappableLookupCache.generation == generation) {
		return gCpuMappableLookupCache.eligible;
	}

	AcquireSRWLockShared(&gCpuMappableResourceLock);
	const bool eligible = gCpuMappableResources.find(resource) != gCpuMappableResources.end();
	const UINT64 resolvedGeneration =
		gCpuMappableResourceGeneration.load(std::memory_order_relaxed);
	ReleaseSRWLockShared(&gCpuMappableResourceLock);
	gCpuMappableLookupCache.resource = resource;
	gCpuMappableLookupCache.generation = resolvedGeneration;
	gCpuMappableLookupCache.eligible = eligible;
	bool isUpload = false;
	if (eligible) {
		D3D12_HEAP_PROPERTIES heapProps = {};
		D3D12_HEAP_FLAGS heapFlags = {};
		if (SUCCEEDED(resource->GetHeapProperties(&heapProps, &heapFlags)))
			isUpload = IsCpuWritableHeap(heapProps);
	}
	gCpuMappableLookupCache.isUpload = isUpload;
	return eligible;
}

// Upload-heap check for the async capture path. Reuses the TLS lookup cache
// populated by IsCpuMappableTrackedResource so the capture path pays at most
// one cached load beyond the eligibility check.
static bool IsCpuMappableUploadResource(ID3D12Resource *resource)
{
	if (!IsCpuMappableTrackedResource(resource))
		return false;
	return gCpuMappableLookupCache.isUpload;
}

static bool ShouldCaptureMapWrites(bool *dumpOnUnmapOut = nullptr)
{
	const bool dumpOnUnmap = DX12FrameAnalysisState::IsCapturing() &&
		(DX12AnalysisOptions::ActiveOptionsFast() & DX12AnalysisOptions::DumpOnUnmap) != 0;
	if (dumpOnUnmapOut)
		*dumpOnUnmapOut = dumpOnUnmap;
	return dumpOnUnmap ||
		DX12ResourceTrackingPolicyUtils::NeedsDumpOrHuntingTracking() ||
		DX12ResourceTrackingPolicyUtils::NeedsIaContentTracking();
}

static void CaptureResourceMapWrites(
	ID3D12Resource *resource, UINT subresource,
	const D3D12_RANGE *writtenRange, UINT64 resourceWidth, const void *caller)
{
	DX12ResourceMapTracking mapping;
	if (!TakeResourceMap(resource, subresource, &mapping))
		return;
	bool dumpOnUnmap = false;
	if (!ShouldCaptureMapWrites(&dumpOnUnmap))
		return;
	// A null range means the whole subresource may have changed. An empty
	// range explicitly means no CPU writes and must not update generations.
	if (writtenRange && writtenRange->End <= writtenRange->Begin)
		return;
	if (!CaptureAllowedForCaller(caller)) {
		// Never read driver-synchronized mappings from middleware; keep the
		// cache coherent by dropping the entry instead of serving stale data.
		DX12InvalidateBufferContent(resource);
		return;
	}
	UINT64 offset = 0;
	UINT64 bytes = 0;
	if (writtenRange) {
		offset = writtenRange->Begin;
		bytes = writtenRange->End - writtenRange->Begin;
	} else {
		bytes = resourceWidth;
	}
	if (!bytes || bytes > SIZE_MAX)
		return;
	// Size bound is only a memory sanity net for the content cache; the
	// deadlock guard is the caller-module allowlist above. Large game-side
	// buffers (upload arenas, big meshes) must still be capturable, so the
	// bound is deliberately loose. Oversized ranges are invalidated instead.
	constexpr UINT64 kMaxCaptureBytes = 256ull * 1024 * 1024;
	if (bytes > kMaxCaptureBytes || offset > kMaxCaptureBytes) {
		DX12InvalidateBufferContent(resource);
		return;
	}
	// CPU upload memory may be overwritten immediately after Unmap. Capture
	// the caller-owned written range while this mapping is still valid.
	bool isUpload = IsCpuMappableUploadResource(resource);
	if (!isUpload && dumpOnUnmap) {
		D3D12_HEAP_PROPERTIES heapProps{};
		D3D12_HEAP_FLAGS heapFlags{};
		if (SUCCEEDED(resource->GetHeapProperties(&heapProps, &heapFlags)) &&
			IsCpuWritableHeap(heapProps)) {
			isUpload = true;
		}
	}
	if (!isUpload) {
		static volatile LONG captureSkipLogCounter = 0;
		if ((InterlockedIncrement(&captureSkipLogCounter) & 0xFF) == 1) {
			DX12_LOG("DX12BufferCaptureSkip",
				"stage=not_upload_or_untracked,resource=%p,offset=%llu,bytes=%llu",
				resource,
				static_cast<unsigned long long>(offset),
				static_cast<unsigned long long>(bytes));
		}
		return;
	}
	if (offset <= resourceWidth && bytes <= resourceWidth - offset) {
		const auto *data = static_cast<const uint8_t *>(mapping.data) + offset;
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::UploadSample, nullptr, resource,
				nullptr, offset, 0, bytes, subresource, 0, 0, data);
		DX12CacheBufferContentRange(resource, offset, data, static_cast<size_t>(bytes));
		if (dumpOnUnmap) {
			DX12FrameAnalysis::WriteImmediateUpdateBuffer(
				L"unmap", resource, data, bytes, DX12AnalysisOptions::ActiveOptionsFast());
		}
	}
}


// Wrapper-mode Map interception. ResourceWrapper::Map routes here so buffer
// content capture works without any code patching (RenderDoc-style).
HRESULT DX12ResourceTrackerHookRuntime::WrappedResourceMap(
	ID3D12Resource *resource, UINT subresource, const D3D12_RANGE *readRange, void **data)
{
	if (!resource)
		return E_POINTER;
	if (DX12HasDenyCpuReadOverrides() &&
		(!readRange || readRange->End > readRange->Begin) &&
		DX12ModShouldDenyCpuRead(resource)) {
		if (data)
			*data = nullptr;
		return E_ACCESSDENIED;
	}

	HRESULT hr = E_FAIL;
	{
		DX12_PROF_CREATE_SCOPE(ResourceMapHook, Original);
		hr = resource->Map(subresource, readRange, data);
	}
	{
		DX12_PROF_CREATE_SCOPE(ResourceMapHook, Record);
		if (SUCCEEDED(hr) && data && *data) {
			bool dumpOnUnmap = false;
			if (ShouldCaptureMapWrites(&dumpOnUnmap)) {
				if (!dumpOnUnmap && !IsCpuMappableTrackedResource(resource))
					InstallMapUnmapHooks(resource);
				if (dumpOnUnmap || IsCpuMappableTrackedResource(resource))
					TrackResourceMap(resource, subresource, *data);
			}
		}
	}
	return hr;
}

// Wrapper-mode Unmap interception. ResourceWrapper::Unmap routes here.
void DX12ResourceTrackerHookRuntime::WrappedResourceUnmap(
	ID3D12Resource *resource, UINT subresource,
	const D3D12_RANGE *writtenRange, UINT64 resourceWidth, const void *caller)
{
	if (!resource)
		return;

	if (gActiveMapCount.load(std::memory_order_acquire) != 0) {
		DX12_PROF_CREATE_SCOPE(ResourceUnmapHook, Record);
		CaptureResourceMapWrites(resource, subresource, writtenRange, resourceWidth, caller);
	} else if ((!writtenRange || writtenRange->End > writtenRange->Begin) &&
			DX12HasAnyCachedBufferContent()) {
		DX12InvalidateBufferContent(resource);
	}

	{
		DX12_PROF_CREATE_SCOPE(ResourceUnmapHook, Original);
		resource->Unmap(subresource, writtenRange);
	}
}

// Resource VTable Hook Installation
void DX12ResourceTrackerHookRuntime::InstallMapUnmapHooks(ID3D12Resource *resource)
{
	if (!resource)
		return;

	// DX11 keeps CPU-side buffer content for region hashing; DX12 needs the same
	// data when IA texture overrides are active, not only during dump/hunt.
	if (!DX12ResourceTrackingPolicyUtils::NeedsDumpOrHuntingTracking() &&
	    !DX12ResourceTrackingPolicyUtils::NeedsIaContentTracking())
		return;

	D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return;

	// Hook CPU-mappable buffers (UPLOAD, GPU_UPLOAD, READBACK, and CPU-writable CUSTOM heaps)
	D3D12_HEAP_PROPERTIES heapProps = {};
	D3D12_HEAP_FLAGS heapFlags = {};
	HRESULT hr = resource->GetHeapProperties(&heapProps, &heapFlags);
	if (FAILED(hr))
		return;
	if (!IsCpuMappableHeap(heapProps))
		return;
	RegisterCpuMappableResource(resource);

	// Wrapper-only mode: ResourceWrapper::Map/Unmap perform the same capture via
	// DX12ResourceTrackerHookRuntime::WrappedResourceMap/WrappedResourceUnmap;
	// vtable patching was removed (DLSS FG compat).
}

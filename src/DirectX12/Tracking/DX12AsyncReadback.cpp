// Copies are recorded in the producer list. A recording owns its readback
// pages until Reset/Release AND the last GPU submission/CPU reader retire.
#include "DX12SubmittedTextureLayouts.h"
#include "DX12CommandBufferReadback.h"
#include "Runtime/DX12Mcp.h"
#include "Runtime/DX12McpReadback.h"
#include "Runtime/DX12SubmitWakeTrace.h"
#include "Runtime/DX12GpuTimeline.h"
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include <wrl/client.h>
#include <deque>
#include <memory>
#include <mutex>

namespace
{
using Microsoft::WRL::ComPtr;
constexpr UINT64 MaxCapture = 64ull << 20;
constexpr UINT64 PageBudget = 512ull << 20;
constexpr UINT64 SparePageBudget = 32ull << 20;
constexpr UINT64 PageAlignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

struct Page
{
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12Resource> buffer;
	UINT64 capacity = 0;
};

// A miss on an already-bound texture is retried at a legal copy or a
// transition of subresource zero. Resource destruction removes the weak key.
std::mutex wantedLock;
std::unordered_map<ID3D12Resource*, ULONGLONG> wanted;
ULONGLONG lastWantedSweep = 0;
auto &wantedCount = gDX12ReadbackWantedCount;

std::mutex pageLock;
std::vector<std::unique_ptr<Page>> sparePages;
UINT64 allocatedBytes = 0;
UINT64 spareBytes = 0;

size_t ReclaimOrphanedPendingStrips(bool forceAll);

void ReturnPage(Page *page)
{
	if (!page)
		return;
	std::unique_ptr<Page> owned(page);
	std::vector<std::unique_ptr<Page>> trimmed;
	{
		std::lock_guard lock(pageLock);
		if (owned->capacity > SparePageBudget) {
			allocatedBytes = allocatedBytes >= owned->capacity ? (allocatedBytes - owned->capacity) : 0;
			DX12StaticTexDiag::readbackAllocBytes.store(allocatedBytes, std::memory_order_relaxed);
		} else {
			while (spareBytes + owned->capacity > SparePageBudget && !sparePages.empty()) {
				auto victim = std::move(sparePages.front());
				sparePages.erase(sparePages.begin());
				spareBytes = spareBytes >= victim->capacity ? (spareBytes - victim->capacity) : 0;
				allocatedBytes = allocatedBytes >= victim->capacity ? (allocatedBytes - victim->capacity) : 0;
				trimmed.push_back(std::move(victim));
			}
			spareBytes += owned->capacity;
			sparePages.push_back(std::move(owned));
			DX12StaticTexDiag::readbackAllocBytes.store(allocatedBytes, std::memory_order_relaxed);
		}
	}
	// owned / trimmed release D3D12 readback buffers outside pageLock.
}

std::shared_ptr<Page> AcquirePage(ID3D12Device *device, UINT64 bytes)
{
	const UINT64 capacity = (bytes + PageAlignment - 1) & ~(PageAlignment - 1);
	std::unique_ptr<Page> page;
	for (int attempt = 0; attempt < 3; ++attempt) {
		bool needHarvest = false;
		bool tryReclaimStrips = false;
		std::vector<std::unique_ptr<Page>> evictedSpares;
		{
			std::lock_guard lock(pageLock);
			auto best = sparePages.end();
			for (auto it = sparePages.begin(); it != sparePages.end(); ++it) {
				if ((*it)->device.Get() == device && (*it)->capacity >= capacity &&
					(best == sparePages.end() || (*it)->capacity < (*best)->capacity))
					best = it;
			}
			if (best != sparePages.end()) {
				page = std::move(*best);
				spareBytes = spareBytes >= page->capacity ? (spareBytes - page->capacity) : 0;
				sparePages.erase(best);
				break;
			}
			while (allocatedBytes + capacity > PageBudget && !sparePages.empty()) {
				auto victim = std::move(sparePages.back());
				sparePages.pop_back();
				spareBytes = spareBytes >= victim->capacity ? (spareBytes - victim->capacity) : 0;
				allocatedBytes = allocatedBytes >= victim->capacity ? (allocatedBytes - victim->capacity) : 0;
				evictedSpares.push_back(std::move(victim));
			}
			if (allocatedBytes + capacity <= PageBudget) {
				allocatedBytes += capacity;
				DX12StaticTexDiag::readbackAllocBytes.store(allocatedBytes, std::memory_order_relaxed);
				break;
			}
			needHarvest = attempt < 2 && DX12ReadbackAwaitingPublication();
			tryReclaimStrips = attempt < 2;
			if (!needHarvest && !tryReclaimStrips) {
				DX12StaticTexDiag::readbackAllocBytes.store(allocatedBytes, std::memory_order_relaxed);
				return {};
			}
		}
		bool reclaimedAny = false;
		if (tryReclaimStrips)
			reclaimedAny = ReclaimOrphanedPendingStrips(attempt == 1) > 0;
		if (needHarvest)
			DX12ReadbackPublishReady();
		if (!needHarvest && !reclaimedAny && attempt == 1) {
			std::lock_guard lock(pageLock);
			DX12StaticTexDiag::readbackAllocBytes.store(allocatedBytes, std::memory_order_relaxed);
			return {};
		}
	}
	if (!page) {
		page = std::make_unique<Page>();
		page->device = device;
		page->capacity = capacity;
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = capacity;
		desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
			&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&page->buffer)))) {
			std::lock_guard lock(pageLock);
			allocatedBytes -= capacity;
			DX12StaticTexDiag::readbackAllocBytes.store(allocatedBytes, std::memory_order_relaxed);
			return {};
		}
	}
	return {page.release(), ReturnPage};
}

std::atomic<size_t> activeTextureCaptureCount{0};

struct ActiveTextureCaptureToken
{
	bool active = false;
	ActiveTextureCaptureToken() = default;
	explicit ActiveTextureCaptureToken(bool on) : active(on)
	{
		if (active)
			activeTextureCaptureCount.fetch_add(1, std::memory_order_release);
	}
	ActiveTextureCaptureToken(const ActiveTextureCaptureToken &) = delete;
	ActiveTextureCaptureToken &operator=(const ActiveTextureCaptureToken &) = delete;
	ActiveTextureCaptureToken(ActiveTextureCaptureToken &&other) noexcept : active(other.active)
	{
		other.active = false;
	}
	ActiveTextureCaptureToken &operator=(ActiveTextureCaptureToken &&other) noexcept
	{
		if (this != &other) {
			Release();
			active = other.active;
			other.active = false;
		}
		return *this;
	}
	void Release() noexcept
	{
		if (active) {
			active = false;
			activeTextureCaptureCount.fetch_sub(1, std::memory_order_release);
		}
	}
	~ActiveTextureCaptureToken() { Release(); }
};

struct Capture
{
	// The original copy/barrier already names this operand. D3D12 requires
	// the application to keep it alive for each execution. Acquire a strong
	// reference only at submit so an idle recording cannot pin a back buffer.
	ID3D12Resource *target = nullptr;
	std::shared_ptr<Page> page;
	UINT64 offset = 0;
	UINT64 size = 0;
	UINT64 targetOffset = 0;
	D3D12_RESOURCE_DESC desc = {};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
	UINT rows = 0;
	UINT64 rowBytes = 0;
	bool retryTextureHash = true;
	bool isStripKeepAlive = false;
	ActiveTextureCaptureToken textureCaptureToken;
	DX12Mcp::LiveCopy live;
	std::optional<std::weak_ptr<DX12CommandBufferReadback>> command;
	DXGI_FORMAT sampleFormat = DXGI_FORMAT_UNKNOWN;
	ComPtr<ID3D12Resource> liveResource;
};

struct DeferredCommandReadback
{
	ComPtr<ID3D12Resource> resource;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
	UINT64 offset = 0;
	UINT64 bytes = 0;
	bool isTexture = false;
	UINT subresource = 0;
	std::shared_ptr<DX12CommandBufferReadback> job;
};

struct Recording
{
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12CommandAllocator> liveAllocator;
	std::vector<Capture> captures;
	std::vector<DeferredCommandReadback> deferredRenderPassReads;
	std::vector<std::shared_ptr<const Bunny::PresetCommand>> presets;
	std::shared_ptr<Page> currentPage;
	UINT64 nextOffset = 0;
	std::unordered_map<ID3D12Resource*, bool> targets;
	// A repeated execution can write these pages again. Exclude a CPU reader
	// before forwarding the repeat, and publish only its newest execution.
	std::mutex publishLock;
	UINT64 execution = 0;
};

struct SubmittedRecording
{
	std::shared_ptr<Recording> recording;
	UINT64 execution;
};

struct Submission
{
	ComPtr<ID3D12Fence> fence;
	ComPtr<ID3D12CommandQueue> queue;
	std::vector<SubmittedRecording> recordings;
	std::vector<ComPtr<ID3D12Resource>> targets;
	UINT64 value = 0;
	UINT retryCount = 0;
	ULONGLONG signalFailedAt = 0;
};

struct ReadbackRetirement
{
	Submission submission;
	ULONGLONG retryAfter = 0;
};

constexpr UINT ReadbackSignalRetryLimit = 100;
constexpr ULONGLONG ReadbackSignalRetryBudgetMs = 200;

std::mutex recordsLock;
std::unordered_map<ID3D12CommandList*, std::shared_ptr<Recording>> recordings;
std::atomic<size_t> recordingCount{0};
// Each queue owns its timeline fence. Values are allocated under submitLock so
// submissions on one queue cannot signal a lower value after a higher one.
constexpr GUID queueFenceKey = {0x6b8d33ed, 0x1476, 0x4e18, {0x87, 0x65, 0x35, 0xbd, 0xc4, 0xe4, 0x15, 0xfa}};
UINT64 nextFenceValue = 0;
std::mutex submitLock;
std::deque<Submission> pending;
std::atomic<size_t> pendingCount{0};
std::deque<ReadbackRetirement> waitingForGpu;
std::atomic<bool> retirementPending{false};

// A later successful signal on the same queue also covers this batch.
bool RecoverCompletionFence(Submission &submission)
{
	for (const auto &later : pending) {
		if (later.queue == submission.queue && later.fence && later.value >= submission.value) {
			submission.fence = later.fence;
			submission.value = later.value;
			return true;
		}
	}
	// A private fence cannot rewind the queue's shared timeline.
	auto *device = submission.recordings.front().recording->device.Get();
	ComPtr<ID3D12Fence> retry;
	if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&retry))) ||
		FAILED(submission.queue->Signal(retry.Get(), 1)))
		return false;
	submission.fence = std::move(retry);
	submission.value = 1;
	return true;
}

void RetireUnpublishedReadbacks()
{
	if (!retirementPending.load(std::memory_order_acquire))
		return;

	// Move completed owners out before releasing COM objects and pages.
	std::vector<Submission> retired;
	std::lock_guard lock(submitLock);
	const ULONGLONG now = GetTickCount64();
	for (auto it = waitingForGpu.begin(); it != waitingForGpu.end(); ) {
		auto &submission = it->submission;
		auto *device = submission.recordings.front().recording->device.Get();
		const bool removed = FAILED(device->GetDeviceRemovedReason());
		if (!removed && !submission.fence && now >= it->retryAfter) {
			RecoverCompletionFence(submission);
			it->retryAfter = now + 1000;
		}
		if (removed || (submission.fence && submission.fence->GetCompletedValue() >= submission.value)) {
			retired.push_back(std::move(submission));
			it = waitingForGpu.erase(it);
		} else {
			++it;
		}
	}
	retirementPending.store(!waitingForGpu.empty(), std::memory_order_release);
}

std::shared_ptr<Recording> GetRecording(ID3D12GraphicsCommandList *list)
{
	std::lock_guard lock(recordsLock);
	auto &record = recordings[list];
	if (!record) {
		record = std::make_shared<Recording>();
		list->GetDevice(IID_PPV_ARGS(&record->device));
		recordingCount.store(recordings.size(), std::memory_order_release);
	}
	return record;
}

bool Reserve(Recording &record, Capture &capture)
{
	if (!record.device || !capture.size || capture.size > MaxCapture)
		return false;
	if (!record.currentPage || record.nextOffset + capture.size > record.currentPage->capacity) {
		auto page = AcquirePage(record.device.Get(), capture.size);
		if (!page)
			return false;
		record.currentPage = std::move(page);
		record.nextOffset = 0;
	}
	capture.page = record.currentPage;
	capture.offset = record.nextOffset;
	record.nextOffset = (capture.offset + capture.size + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
		~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
	return true;
}

using CommandPhase = DX12CommandBufferReadback::Phase;

void SkipCommandLocked(DX12CommandBufferReadback &job, const char *reason)
{
	job.reason = reason;
	job.phase = CommandPhase::Skipped;
	job.changed.notify_all();
}

void SubmitCommand(const std::weak_ptr<DX12CommandBufferReadback> &ticket)
{
	if (auto job = ticket.lock()) {
		std::lock_guard lock(job->lock);
		if (job->phase == CommandPhase::Recorded)
			job->phase = CommandPhase::Submitted;
		else if (job->phase == CommandPhase::Submitted)
			SkipCommandLocked(*job, "replayed_before_readback");
	}
}

void PublishCommand(const Capture &capture, const char *failure = nullptr)
{
	auto job = capture.command->lock();
	if (!job)
		return;
	std::lock_guard lock(job->lock);
	if (job->phase != CommandPhase::Submitted)
		return;
	if (failure) {
		SkipCommandLocked(*job, failure);
		return;
	}
	const D3D12_RANGE range{SIZE_T(capture.offset), SIZE_T(capture.offset + capture.size)}, noWrites{};
	void *mapped = nullptr;
	if (FAILED(capture.page->buffer->Map(0, &range, &mapped))) {
		SkipCommandLocked(*job, "readback_map_failed");
		return;
	}
	const auto *bytes = static_cast<const uint8_t *>(mapped) + capture.offset;
	job->bytes.assign(bytes, bytes + capture.size);
	capture.page->buffer->Unmap(0, &noWrites);
	job->phase = CommandPhase::Ready;
	job->changed.notify_all();
}

void Publish(const SubmittedRecording &submitted)
{
	std::lock_guard lock(submitted.recording->publishLock);
	if (submitted.recording->execution != submitted.execution)
		return;
	for (const Capture &capture : submitted.recording->captures) {
		if (capture.isStripKeepAlive)
			continue;
		if (capture.command) {
			PublishCommand(capture);
			continue;
		}
		if (capture.live.id && !DX12Mcp::LiveWantsResult(capture.live.id))
			continue;
		if (!capture.page) {
			if (capture.size)
				DX12InvalidateBufferContentRange(capture.target, capture.targetOffset, capture.size);
			else {
				DX12InvalidateTextureHash(capture.target);
				if (capture.retryTextureHash)
					DX12MarkTextureHashWanted(capture.target);
			}
			continue;
		}
		const D3D12_RANGE range = {static_cast<SIZE_T>(capture.offset),
			static_cast<SIZE_T>(capture.offset + capture.size)};
		void *mapped = nullptr;
		if (FAILED(capture.page->buffer->Map(0, &range, &mapped))) {
			if (capture.live.id)
				DX12Mcp::LiveFail(capture.live.id, "readback_map_failed");
			else if (capture.rows)
				DX12InvalidateTextureHash(capture.target);
			else
				DX12InvalidateBufferContentRange(capture.target, capture.targetOffset, capture.size);
			continue;
		}
		const auto *bytes = static_cast<const uint8_t*>(mapped) + capture.offset;
		if (capture.live.id) {
			const auto &footprint = capture.footprint.Footprint;
			DX12Mcp::LivePublish(capture.live, bytes, static_cast<size_t>(capture.size),
				capture.sampleFormat, footprint.Width, footprint.Height, footprint.RowPitch);
		} else if (capture.rows) {
			uint32_t hash = 0;
			uint32_t dataHash = 0;
			uint32_t legacyDataHash = 0;
			const bool wantDx11HashCompat =
				capture.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
				(DX12HasStaticTextureReplacements() || DX12HasDynamicTextureOverrideHashes());
			const UINT64 slicePitch = static_cast<UINT64>(capture.footprint.Footprint.RowPitch) * capture.rows;
			if (DX12TextureHashUtils::TextureTopMipHashFromLayout(capture.desc,
				bytes, capture.footprint.Footprint.RowPitch, slicePitch, capture.rowBytes, capture.rows, &hash,
				wantDx11HashCompat ? &dataHash : nullptr,
				wantDx11HashCompat ? &legacyDataHash : nullptr)) {
				if (wantDx11HashCompat) {
					hash = DX12TextureHashUtils::ResolveDx11StyleTexture2DHashVariant(
						capture.desc, hash, dataHash, legacyDataHash, DX12HasAnyTextureOverrideHash);
				}
				if (wantDx11HashCompat && DX12HasDynamicTextureOverrideHashes() &&
					!DX12HasStaticTextureReplacementHash(hash) && DX12HasAnyTextureOverrideHash(hash)) {
					DX12StaticTexDiag::dynHashMatches.fetch_add(1, std::memory_order_relaxed);
				}
				DX12CacheTextureHash(capture.target, hash, &capture.desc, "async_readback");
			}
		} else {
			if (!DX12CacheBufferContentRange(capture.target, capture.targetOffset,
				bytes, static_cast<size_t>(capture.size)))
				DX12InvalidateBufferContentRange(capture.target, capture.targetOffset, capture.size);
		}
		const D3D12_RANGE noWrites = {};
		capture.page->buffer->Unmap(0, &noWrites);
	}
}


}

bool DX12ReadbackAwaitingPublication()
{
	return pendingCount.load(std::memory_order_acquire) != 0;
}

bool DX12ReadbackRetirementPending()
{
	return retirementPending.load(std::memory_order_acquire);
}

// Called by the resource collection worker. A busy GPU never blocks
// resource metadata processing. Retire in submission order across queues.
void DX12ReadbackPublishReady()
{
	RetireUnpublishedReadbacks();
	while (DX12ReadbackAwaitingPublication()) {
		Submission completed;
		bool publish = false;
		bool abandoned = false;
		{
			std::lock_guard lock(submitLock);
			if (pending.empty())
				return;
			auto &front = pending.front();
			auto *device = front.recordings.front().recording->device.Get();
			if (!front.fence && !RecoverCompletionFence(front) &&
				SUCCEEDED(device->GetDeviceRemovedReason())) {
				const ULONGLONG now = GetTickCount64();
				if (++front.retryCount < ReadbackSignalRetryLimit &&
					now - front.signalFailedAt < ReadbackSignalRetryBudgetMs)
					return;
				abandoned = true;
				DX12_LOG("DX12Readback", "signal_retry_exhausted,retries=%u,queue=%p,pending=%zu",
					front.retryCount, static_cast<void*>(front.queue.Get()), pending.size());
			}
			const UINT64 value = front.fence ? front.fence->GetCompletedValue() : UINT64_MAX;
			if (value < front.value)
				return;
			publish = value != UINT64_MAX;
			completed = std::move(front);
			pending.pop_front();
			pendingCount.store(pending.size(), std::memory_order_release);
		}
		for (const auto &entry : completed.recordings) {
			if (publish)
				Publish(entry);
			else {
				const char *reason = abandoned ? "readback_signal_failed" : "device_removed";
				std::lock_guard lock(entry.recording->publishLock);
				if (entry.recording->execution == entry.execution) {
					for (const auto &capture : entry.recording->captures) {
						if (capture.command)
							PublishCommand(capture, reason);
						else if (capture.live.id)
							DX12Mcp::LiveFail(capture.live.id, reason);
					}
				}
			}
			for (const auto &[resource, texture] : entry.recording->targets) {
				if (!publish) {
					if (texture)
						DX12InvalidateTextureHash(resource);
					else
						DX12InvalidateBufferContent(resource);
				}
				DX12SetReadbackPending(resource, texture, false);
			}
		}
		// CPU consumers have been notified. Keep any recorded GPU copies alive
		// until a fence covers them or the device reports removal.
		if (abandoned && std::any_of(completed.recordings.begin(), completed.recordings.end(),
				[](const SubmittedRecording &entry) {
					return std::any_of(entry.recording->captures.begin(), entry.recording->captures.end(),
						[](const Capture &capture) { return capture.page != nullptr; });
				})) {
			std::lock_guard lock(submitLock);
			waitingForGpu.push_back({std::move(completed), GetTickCount64() + 1000});
			retirementPending.store(true, std::memory_order_release);
		}
	}
}

void DX12MarkTextureHashWanted(ID3D12Resource *texture)
{
	if (!texture)
		return;
	std::lock_guard lock(wantedLock);
	const ULONGLONG now = GetTickCount64();
	if (now - lastWantedSweep >= 1000) {
		std::erase_if(wanted, [now](const auto &entry) { return entry.second <= now; });
		lastWantedSweep = now;
	}
	if (wanted.size() < 4096 || wanted.contains(texture))
		wanted[texture] = now + 20000;
	wantedCount.store(wanted.size(), std::memory_order_release);
}

void DX12ReadbackForgetWantedTexture(ID3D12Resource *resource, bool resourceDying)
{
	if (resourceDying && resource) {
		DX12ForgetPendingStaticTextureSrvs(resource);
		DX12ForgetPendingStripTextureCapture(resource);
	}
	if (!wantedCount.load(std::memory_order_acquire))
		return;
	std::lock_guard lock(wantedLock);
	wanted.erase(resource);
	wantedCount.store(wanted.size(), std::memory_order_release);
}

void DX12ReadbackRecordBuffer(ID3D12GraphicsCommandList *list, ID3D12Resource *target,
	UINT64 targetOffset, ID3D12Resource *source, UINT64 sourceOffset, UINT64 size)
{
	if (!list || !target || !size)
		return;
	auto record = GetRecording(list);
	Capture capture;
	capture.target = target;
	capture.targetOffset = targetOffset;
	capture.size = size;
	if (!source || !Reserve(*record, capture)) {
		record->captures.push_back(std::move(capture));
		return;
	}
	// The game's source is already legal for COPY_SOURCE, including upload heaps.
	list->CopyBufferRegion(capture.page->buffer.Get(), capture.offset, source, sourceOffset, size);
	record->captures.push_back(std::move(capture));
}

namespace
{
bool IsWanted(ID3D12Resource *resource)
{
	if (!wantedCount.load(std::memory_order_acquire))
		return false;
	std::lock_guard lock(wantedLock);
	return wanted.contains(resource);
}

bool IsHashableTopMip(const D3D12_RESOURCE_DESC &desc)
{
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
		return DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, static_cast<UINT>(desc.Width)) != 0;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
		return desc.SampleDesc.Count == 1 &&
			DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, static_cast<UINT>(desc.Width)) != 0;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
		return desc.DepthOrArraySize > 0 &&
			DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, static_cast<UINT>(desc.Width)) != 0;
	return false;
}

// Sample the same source bytes as the game's top-mip write. For a partial
// write a later explicit transition provides the state of the whole texture.
template<class Copy>
bool CaptureTexture(ID3D12GraphicsCommandList *list, ID3D12Resource *target,
	const D3D12_RESOURCE_DESC &desc, UINT sourcePitch, Copy copy)
{
	Capture capture;
	capture.desc = desc;
	auto record = GetRecording(list);
	if (!record->device)
		return false;
	record->device->GetCopyableFootprints(&capture.desc, 0, 1, 0, &capture.footprint,
		&capture.rows, &capture.rowBytes, &capture.size);
	if (sourcePitch) {
		if (sourcePitch < capture.rowBytes || !capture.rows)
			return false;
		capture.footprint.Footprint.RowPitch = sourcePitch;
		const UINT depth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc.DepthOrArraySize ?
			static_cast<UINT>(desc.DepthOrArraySize) : 1u;
		const UINT64 slicePitch = static_cast<UINT64>(capture.rows) * sourcePitch;
		capture.size = static_cast<UINT64>(depth - 1) * slicePitch +
			static_cast<UINT64>(capture.rows - 1) * sourcePitch + capture.rowBytes;
	}
	if (!Reserve(*record, capture))
		return false;
	capture.target = target;
	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = capture.page->buffer.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = capture.footprint;
	dst.PlacedFootprint.Offset = capture.offset;
	if constexpr (std::is_same_v<std::invoke_result_t<Copy, const D3D12_TEXTURE_COPY_LOCATION &, UINT64>, bool>) {
		if (!copy(dst, capture.size))
			return false;
	} else {
		copy(dst, capture.size);
	}
	capture.textureCaptureToken = ActiveTextureCaptureToken(true);
	record->captures.push_back(std::move(capture));
	return true;
}

template<class Copy>
bool CaptureTexture(ID3D12GraphicsCommandList *list, ID3D12Resource *target, UINT sourcePitch, Copy copy)
{
	const auto desc = target->GetDesc();
	return IsHashableTopMip(desc) && CaptureTexture(list, target, desc, sourcePitch, copy);
}

void DeferTexture(ID3D12GraphicsCommandList *list, ID3D12Resource *target, bool requestHash = true)
{
	if (requestHash)
		DX12MarkTextureHashWanted(target);
	Capture dirty;
	dirty.target = target;
	dirty.retryTextureHash = requestHash;
	GetRecording(list)->captures.push_back(std::move(dirty));
}

struct PendingStripCapture {
	std::shared_ptr<Page> page;
	D3D12_RESOURCE_DESC desc{};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
	UINT totalRows = 0;
	UINT64 rowBytes = 0;
	UINT64 totalSize = 0;
	UINT nextY = 0;
	ULONGLONG startedTick = 0;
};

struct PendingStripState {
	std::atomic<bool> alive{true};
	std::atomic<size_t> count{0};
	std::mutex lock;
	std::unordered_map<ID3D12Resource*, PendingStripCapture> byResource;

	~PendingStripState()
	{
		alive.store(false, std::memory_order_release);
		count.store(0, std::memory_order_release);
	}
};

PendingStripState gPendingStrips;

size_t ReclaimOrphanedPendingStrips(bool forceAll)
{
	if (!gPendingStrips.alive.load(std::memory_order_acquire) ||
		!gPendingStrips.count.load(std::memory_order_acquire))
		return 0;
	std::vector<std::shared_ptr<Page>> releasedPages;
	{
		std::lock_guard sLock(gPendingStrips.lock);
		if (!gPendingStrips.alive.load(std::memory_order_relaxed))
			return 0;
		const ULONGLONG now = GetTickCount64();
		for (auto it = gPendingStrips.byResource.begin(); it != gPendingStrips.byResource.end();) {
			if (forceAll || (now >= it->second.startedTick && now - it->second.startedTick > 500)) {
				if (it->second.page)
					releasedPages.push_back(std::move(it->second.page));
				it = gPendingStrips.byResource.erase(it);
			} else {
				++it;
			}
		}
		gPendingStrips.count.store(gPendingStrips.byResource.size(), std::memory_order_release);
		DX12StaticTexDiag::pendingStripsActive.store(gPendingStrips.byResource.size(), std::memory_order_relaxed);
	}
	return releasedPages.size();
}

bool CopyUploadRowsToReadbackBuffer(
	ID3D12GraphicsCommandList *list,
	ID3D12Resource *dstBuffer,
	UINT64 dstCapacity,
	UINT64 dstBaseOffset,
	UINT dstRowStart,
	UINT dstPitch,
	ID3D12Resource *srcBuffer,
	UINT64 srcStartOffset,
	UINT srcPitch,
	UINT stripRows,
	UINT64 rowBytes)
{
	if (!list || !dstBuffer || !srcBuffer || !stripRows || !rowBytes || srcPitch < rowBytes || dstPitch < rowBytes)
		return false;
	const auto srcBufDesc = srcBuffer->GetDesc();
	if (srcBufDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return false;
	const UINT64 srcNeeded = static_cast<UINT64>(stripRows - 1) * srcPitch + rowBytes;
	const UINT64 dstFirstByte = dstBaseOffset + static_cast<UINT64>(dstRowStart) * dstPitch;
	const UINT64 dstNeeded = static_cast<UINT64>(stripRows - 1) * dstPitch + rowBytes;
	if (srcStartOffset > srcBufDesc.Width || srcNeeded > srcBufDesc.Width - srcStartOffset)
		return false;
	if (dstFirstByte > dstCapacity || dstNeeded > dstCapacity - dstFirstByte)
		return false;
	if (srcPitch == dstPitch) {
		list->CopyBufferRegion(dstBuffer, dstFirstByte, srcBuffer, srcStartOffset, dstNeeded);
		return true;
	}
	for (UINT r = 0; r < stripRows; ++r) {
		list->CopyBufferRegion(
			dstBuffer,
			dstFirstByte + static_cast<UINT64>(r) * dstPitch,
			srcBuffer,
			srcStartOffset + static_cast<UINT64>(r) * srcPitch,
			rowBytes);
	}
	return true;
}

D3D12_TEXTURE_COPY_LOCATION TopMip(ID3D12Resource *resource)
{
	D3D12_TEXTURE_COPY_LOCATION location = {};
	location.pResource = resource;
	location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	return location;
}
}

void DX12ForgetPendingStripTextureCapture(ID3D12Resource *resource)
{
	if (!resource || !gPendingStrips.alive.load(std::memory_order_acquire) ||
		!gPendingStrips.count.load(std::memory_order_acquire))
		return;
	std::shared_ptr<Page> droppedPage;
	{
		std::lock_guard lock(gPendingStrips.lock);
		if (!gPendingStrips.alive.load(std::memory_order_relaxed))
			return;
		const auto it = gPendingStrips.byResource.find(resource);
		if (it != gPendingStrips.byResource.end()) {
			droppedPage = std::move(it->second.page);
			gPendingStrips.byResource.erase(it);
			gPendingStrips.count.store(gPendingStrips.byResource.size(), std::memory_order_release);
			DX12StaticTexDiag::pendingStripsActive.store(gPendingStrips.byResource.size(), std::memory_order_relaxed);
		}
	}
}

void DX12ClearPendingStripTextureCaptures()
{
	ReclaimOrphanedPendingStrips(true);
}

void DX12ReadbackRecordTextureCopy(ID3D12GraphicsCommandList *list, ID3D12Resource *target,
	UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *location, const D3D12_BOX *box)
{
	if (!list || !target)
		return;
	const auto desc = target->GetDesc();
	if (!IsHashableTopMip(desc))
		return;
	// [Rendering] track_texture_updates=0 or 2 preserves the initial texture hash once
	// established, while still hashing the initial D3D12 upload (no pInitialData).
	if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) != 1 &&
		DX12HasCachedTextureHash(target))
		return;
	const UINT64 workFlags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
	constexpr UINT64 captureFlags = DX12HotPathState::FLAG_HUNT_ENABLED |
		DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE | DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE;
	constexpr UINT64 unfilteredEagerFlags = captureFlags |
		DX12HotPathState::FLAG_TEXTURE_FILTER_HASH | DX12HotPathState::FLAG_SKIN_PROBE |
		DX12HotPathState::FLAG_SHADER_DESCRIPTOR_TRACK | DX12HotPathState::FLAG_DUMP_USAGE |
		DX12HotPathState::FLAG_AUTO_CHECK_COMPUTE | DX12HotPathState::FLAG_AUTO_CHECK_GRAPHICS;
	constexpr D3D12_RESOURCE_FLAGS kDynamicGpuWriteFlags =
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
		D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const bool isNonUiNormalOrHdrFormat = [](DXGI_FORMAT fmt) noexcept -> bool {
		switch (fmt) {
		case DXGI_FORMAT_BC4_TYPELESS:
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
		case DXGI_FORMAT_BC5_TYPELESS:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
		case DXGI_FORMAT_BC6H_TYPELESS:
		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
			return true;
		default:
			return false;
		}
	}(desc.Format);
	const bool isStaticTextureAsset =
		desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		desc.DepthOrArraySize == 1 &&
		(desc.Flags & kDynamicGpuWriteFlags) == 0 &&
		!isNonUiNormalOrHdrFormat &&
		desc.Width <= 4096 && desc.Height <= 4096;
	const bool isEligibleStrip2dAsset = isStaticTextureAsset;
	// Auto-gate eager texture readback: unfiltered consumers (capture/hunt/FA/dump,
	// deny_cpu_read/expand_region_copy, filter_index hash, skin probe, shader
	// descriptor tracking, auto_check, or direct unit-test calls) hash all textures;
	// static/dynamic texture overrides hash <=4K immutable/default texture assets
	// (including BC4/BC5/BC6H normal/mask maps) while restricting multi-strip
	// streaming ring-buffer accumulation to non-normal/non-HDR <=4K 2D assets.
	const bool unfilteredEagerConsumer =
		DX12HasDenyCpuReadOverrides() ||
		DX12HasExpandRegionCopyOverrides() ||
		DX12HotPathState::HasAnyFlag(workFlags, unfilteredEagerFlags) ||
		!DX12HotPathState::NeedsTextureHashTracking(workFlags);
	const bool filtered2dOverrideConsumer =
		isStaticTextureAsset &&
		(DX12HasStaticTextureReplacements() ||
		 DX12HasDynamicTextureOverrideHashes());
	const bool eagerNeeded = DX12StageGates::Enabled(DX12StageGates::Gate::TextureHashEager) &&
		(unfilteredEagerConsumer || filtered2dOverrideConsumer);
	if (!eagerNeeded && !(workFlags & captureFlags) && !IsWanted(target)) {
		// Invalidate in submission order even when no GPU copy is recorded.
		// A late hash from an older submission must not match the new contents.
		// Skip deferral completely when no texture hashes are cached and no
		// texture readbacks are in flight.
		DX12_PROF_COUNT("Rm.TextureHashUnrequestedCopies");
		if (DX12HasAnyCachedTextureHashes() ||
			activeTextureCaptureCount.load(std::memory_order_acquire) != 0)
			DeferTexture(list, target, false);
		return;
	}
	if (!location || !location->pResource) {
		DeferTexture(list, target);
		return;
	}
	const auto &source = *location;
	UINT64 width;
	UINT height, depth;
	const bool buffer = source.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	if (box) {
		width = box->right - box->left;
		height = box->bottom - box->top;
		depth = box->back - box->front;
	} else if (buffer) {
		width = source.PlacedFootprint.Footprint.Width;
		height = source.PlacedFootprint.Footprint.Height;
		depth = source.PlacedFootprint.Footprint.Depth;
	} else {
		const auto srcDesc = source.pResource->GetDesc();
		if ((srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
		     srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		     srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) || !srcDesc.MipLevels) {
			DeferTexture(list, target);
			return;
		}
		const UINT mip = source.SubresourceIndex % srcDesc.MipLevels;
		width = (std::max)(UINT64(1), srcDesc.Width >> mip);
		height = srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ?
			1u : (std::max)(1u, srcDesc.Height >> mip);
		depth = srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
			(std::max)(1u, static_cast<UINT>(srcDesc.DepthOrArraySize) >> mip) : 1u;
	}
	const UINT expectedHeight = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1u : desc.Height;
	const UINT expectedDepth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
		static_cast<UINT>(desc.DepthOrArraySize) : 1u;
	if (!x && !y && !z && width == desc.Width && height == expectedHeight && depth == expectedDepth &&
		(!buffer || !box || (!box->left && !box->top && !box->front))) {
		const UINT pitch = buffer ? source.PlacedFootprint.Footprint.RowPitch : 0;
		if (CaptureTexture(list, target, desc, pitch, [&](const auto &dst, UINT64 size) {
			if (buffer)
				list->CopyBufferRegion(dst.pResource, dst.PlacedFootprint.Offset,
					source.pResource, source.PlacedFootprint.Offset, size);
			else
				list->CopyTextureRegion(&dst, 0, 0, 0, &source, box);
		})) {
			return;
		}
	}

	// Support boxed or multi-strip PLACED_FOOTPRINT uploads for immutable/static 2D assets
	// (e.g. Unity AsyncUploadManager ring-buffer slices on D3D12_COMMAND_LIST_TYPE_COPY where
	// no transition barrier follows). Exclude RT/DS/UAV, BC4/BC5/BC6H, and >4K scene textures,
	// bound concurrent incomplete strip buffers to <=8 / 500ms TTL so sub-box atlas updates never
	// hoard readback pages, and retain every in-flight page until its queue fence completes.
	if (buffer && (DX12HasStaticTextureReplacements() || DX12HasDynamicTextureOverrideHashes()) &&
		desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		isStaticTextureAsset &&
		!x && !z && width == desc.Width && depth == 1 && height > 0 && y + height <= expectedHeight) {
		const bool bc = DX12TextureHashUtils::IsBlockCompressedFormat(desc.Format);
		const UINT blockW = bc ? 4u : 1u;
		const UINT blockH = bc ? 4u : 1u;
		const uint32_t bpp = DX12TextureHashUtils::BitsPerPixel(desc.Format);
		const UINT64 unitBytes = bc ? (bpp == 4 ? 8ull : 16ull) : (bpp / 8ull);
		const UINT boxLeft = box ? box->left : 0u;
		const UINT boxTop = box ? box->top : 0u;
		const UINT boxFront = box ? box->front : 0u;
		const bool aligned = unitBytes > 0 &&
			(y % blockH) == 0 &&
			((height % blockH) == 0 || (y + height == expectedHeight)) &&
			(boxLeft % blockW) == 0 &&
			(boxTop % blockH) == 0;
		if (aligned) {
			const UINT srcPitch = source.PlacedFootprint.Footprint.RowPitch;
			const UINT srcSliceRows = DX12TextureHashUtils::Texture2DTopMipRowCount(
				desc.Format, source.PlacedFootprint.Footprint.Height);
			const UINT64 srcStartRow = static_cast<UINT64>(boxFront) * srcSliceRows + (boxTop / blockH);
			const UINT64 srcColBytes = static_cast<UINT64>(boxLeft / blockW) * unitBytes;
			const UINT64 srcStartOffset = source.PlacedFootprint.Offset + srcStartRow * srcPitch + srcColBytes;
			const UINT dstRowStart = y / blockH;
			const UINT stripRows = DX12TextureHashUtils::Texture2DTopMipRowCount(desc.Format, height);

			// Single full-frame boxed upload (y == 0 && height == expectedHeight)
			if (y == 0 && height == expectedHeight) {
				if (CaptureTexture(list, target, desc, 0, [&](const auto &dst, UINT64 size) -> bool {
					return CopyUploadRowsToReadbackBuffer(
						list, dst.pResource, dst.PlacedFootprint.Offset + size,
						dst.PlacedFootprint.Offset, 0,
						dst.PlacedFootprint.Footprint.RowPitch,
						source.pResource, srcStartOffset, srcPitch,
						stripRows, DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, static_cast<UINT>(desc.Width)));
				})) {
					return;
				}
			} else if (isEligibleStrip2dAsset) {
				// Multi-strip streaming upload across one or more command lists on the same queue type
				auto record = GetRecording(list);
				const D3D12_COMMAND_LIST_TYPE listType = list->GetType();
				if (record && record->device && gPendingStrips.alive.load(std::memory_order_acquire)) {
					if (y == 0) {
						ReclaimOrphanedPendingStrips(false);
						PendingStripCapture state{};
						state.desc = desc;
						state.listType = listType;
						state.startedTick = GetTickCount64();
						record->device->GetCopyableFootprints(
							&state.desc, 0, 1, 0, &state.footprint, &state.totalRows, &state.rowBytes, &state.totalSize);
						if (state.totalSize > 0 && state.totalSize <= MaxCapture)
							state.page = AcquirePage(record->device.Get(), state.totalSize);
						std::shared_ptr<Page> evictedPage;
						if (state.page) {
							std::unique_lock sLock(gPendingStrips.lock);
							if (CopyUploadRowsToReadbackBuffer(
									list, state.page->buffer.Get(), state.page->capacity, 0, 0,
									state.footprint.Footprint.RowPitch,
									source.pResource, srcStartOffset, srcPitch,
									stripRows, state.rowBytes)) {
								auto existingIt = gPendingStrips.byResource.find(target);
								if (existingIt != gPendingStrips.byResource.end()) {
									evictedPage = std::move(existingIt->second.page);
									gPendingStrips.byResource.erase(existingIt);
								} else if (gPendingStrips.byResource.size() >= 8) {
									auto oldest = gPendingStrips.byResource.begin();
									for (auto it = gPendingStrips.byResource.begin(); it != gPendingStrips.byResource.end(); ++it) {
										if (it->second.startedTick < oldest->second.startedTick)
											oldest = it;
									}
									evictedPage = std::move(oldest->second.page);
									gPendingStrips.byResource.erase(oldest);
								}
								auto keepPage = state.page;
								state.nextY = height;
								gPendingStrips.byResource.emplace(target, std::move(state));
								gPendingStrips.count.store(gPendingStrips.byResource.size(), std::memory_order_release);
								DX12StaticTexDiag::pendingStripsActive.store(gPendingStrips.byResource.size(), std::memory_order_relaxed);
								sLock.unlock();
								evictedPage.reset();
								Capture keepAlive{};
								keepAlive.target = target;
								keepAlive.page = std::move(keepPage);
								keepAlive.rows = 1;
								keepAlive.isStripKeepAlive = true;
								record->captures.push_back(std::move(keepAlive));
								return;
							}
							auto oldIt = gPendingStrips.byResource.find(target);
							if (oldIt != gPendingStrips.byResource.end()) {
								evictedPage = std::move(oldIt->second.page);
								gPendingStrips.byResource.erase(oldIt);
								gPendingStrips.count.store(gPendingStrips.byResource.size(), std::memory_order_release);
								DX12StaticTexDiag::pendingStripsActive.store(gPendingStrips.byResource.size(), std::memory_order_relaxed);
							}
						}
						evictedPage.reset();
					} else {
						std::shared_ptr<Page> evictedPage;
						std::unique_lock sLock(gPendingStrips.lock);
						auto it = gPendingStrips.byResource.find(target);
						if (it != gPendingStrips.byResource.end() && it->second.listType == listType &&
							it->second.nextY == y && it->second.page) {
							if (CopyUploadRowsToReadbackBuffer(
									list, it->second.page->buffer.Get(), it->second.page->capacity, 0, dstRowStart,
									it->second.footprint.Footprint.RowPitch,
									source.pResource, srcStartOffset, srcPitch,
									stripRows, it->second.rowBytes)) {
								it->second.nextY = y + height;
								if (it->second.nextY == expectedHeight) {
									Capture capture{};
									capture.target = target;
									capture.desc = it->second.desc;
									capture.footprint = it->second.footprint;
									capture.rows = it->second.totalRows;
									capture.rowBytes = it->second.rowBytes;
									capture.size = it->second.totalSize;
									capture.page = std::move(it->second.page);
									capture.offset = 0;
									capture.textureCaptureToken = ActiveTextureCaptureToken(true);
									gPendingStrips.byResource.erase(it);
									gPendingStrips.count.store(gPendingStrips.byResource.size(), std::memory_order_release);
									DX12StaticTexDiag::pendingStripsActive.store(gPendingStrips.byResource.size(), std::memory_order_relaxed);
									sLock.unlock();
									record->captures.push_back(std::move(capture));
									return;
								}
								auto keepPage = it->second.page;
								sLock.unlock();
								Capture keepAlive{};
								keepAlive.target = target;
								keepAlive.page = std::move(keepPage);
								keepAlive.rows = 1;
								keepAlive.isStripKeepAlive = true;
								record->captures.push_back(std::move(keepAlive));
								return;
							}
							evictedPage = std::move(it->second.page);
							gPendingStrips.byResource.erase(it);
							gPendingStrips.count.store(gPendingStrips.byResource.size(), std::memory_order_release);
							DX12StaticTexDiag::pendingStripsActive.store(gPendingStrips.byResource.size(), std::memory_order_relaxed);
						}
						sLock.unlock();
						evictedPage.reset();
					}
				}
			}
		}
	}

	DeferTexture(list, target);
}

void DX12ReadbackRecordTexture(ID3D12GraphicsCommandList *list, ID3D12Resource *target, ID3D12Resource *source)
{
	const auto src = TopMip(source);
	DX12ReadbackRecordTextureCopy(list, target, 0, 0, 0, &src, nullptr);
}

void DX12ReadbackForwardBarriers(ID3D12GraphicsCommandList *list, UINT count,
	const D3D12_RESOURCE_BARRIER *barriers,
	void (STDMETHODCALLTYPE *original)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*))
{
	auto forward = [&](UINT n, const D3D12_RESOURCE_BARRIER *data) {
		if (original)
			original(list, n, data);
		else
			list->ResourceBarrier(n, data);
	};
	UINT first = 0;
	if (barriers && wantedCount.load(std::memory_order_acquire)) {
		for (UINT i = 0; i < count; ++i) {
			const auto &barrier = barriers[i];
			const auto &transition = barrier.Transition;
			if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
				barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY ||
				(transition.Subresource && transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) ||
				!IsWanted(transition.pResource))
				continue;
			CaptureTexture(list, transition.pResource, 0, [&](const auto &dst, UINT64) {
				forward(i + 1 - first, barriers + first);
				first = i + 1;
				auto temporary = barrier;
				temporary.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
				temporary.Transition.Subresource = 0;
				temporary.Transition.StateBefore = transition.StateAfter;
				temporary.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
				const bool change = !(transition.StateAfter & D3D12_RESOURCE_STATE_COPY_SOURCE);
				if (change)
					forward(1, &temporary);
				const auto src = TopMip(transition.pResource);
				list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
				if (change) {
					std::swap(temporary.Transition.StateBefore, temporary.Transition.StateAfter);
					forward(1, &temporary);
				}
			});
		}
	}
	if (!first || first < count)
		forward(count - first, first ? barriers + first : barriers);
}

void DX12ReadbackForwardEnhancedBarriers(ID3D12GraphicsCommandList *owner, ID3D12GraphicsCommandList7 *list, UINT count,
	const D3D12_BARRIER_GROUP *groups)
{
	UINT firstGroup = 0;
	if (groups && wantedCount.load(std::memory_order_acquire)) {
		for (UINT g = 0; g < count; ++g) {
			const auto &group = groups[g];
			if (group.Type != D3D12_BARRIER_TYPE_TEXTURE)
				continue;
			UINT first = 0;
			auto forwardRange = [&](UINT end) {
				auto slice = group;
				slice.pTextureBarriers += first;
				slice.NumBarriers = end - first;
				list->Barrier(1, &slice);
				first = end;
			};
			for (UINT i = 0; i < group.NumBarriers; ++i) {
				const auto &barrier = group.pTextureBarriers[i];
				const auto &range = barrier.Subresources;
				if (barrier.SyncAfter == D3D12_BARRIER_SYNC_SPLIT ||
					barrier.LayoutAfter == D3D12_BARRIER_LAYOUT_UNDEFINED ||
					barrier.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS ||
					barrier.Flags == D3D12_TEXTURE_BARRIER_FLAG_DISCARD ||
					(range.IndexOrFirstMipLevel != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
					 (range.IndexOrFirstMipLevel || (range.NumMipLevels && (range.FirstArraySlice || range.FirstPlane)))) ||
					!IsWanted(barrier.pResource))
					continue;
				CaptureTexture(owner, barrier.pResource, 0, [&](const auto &dst, UINT64) {
					if (firstGroup < g)
						list->Barrier(g - firstGroup, groups + firstGroup);
					firstGroup = g + 1;
					forwardRange(i + 1);
					auto temporary = barrier;
					temporary.Subresources = {}; // subresource index zero
					temporary.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
					temporary.SyncBefore = temporary.SyncAfter = D3D12_BARRIER_SYNC_ALL;
					temporary.AccessBefore = barrier.AccessAfter;
					temporary.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
					temporary.LayoutBefore = barrier.LayoutAfter;
					temporary.LayoutAfter = list->GetType() == D3D12_COMMAND_LIST_TYPE_COPY
						? D3D12_BARRIER_LAYOUT_COMMON : D3D12_BARRIER_LAYOUT_COPY_SOURCE;
					D3D12_BARRIER_GROUP one = {};
					one.Type = D3D12_BARRIER_TYPE_TEXTURE;
					one.NumBarriers = 1;
					one.pTextureBarriers = &temporary;
					list->Barrier(1, &one);
					const auto src = TopMip(barrier.pResource);
					list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
					std::swap(temporary.AccessBefore, temporary.AccessAfter);
					std::swap(temporary.LayoutBefore, temporary.LayoutAfter);
					list->Barrier(1, &one);
				});
			}
			if (first && first < group.NumBarriers)
				forwardRange(group.NumBarriers);
		}
	}
	if (!firstGroup || firstGroup < count)
		list->Barrier(count - firstGroup, firstGroup ? groups + firstGroup : groups);
}

static bool RecordReadbackCopy(ID3D12GraphicsCommandList *list, const DX12Mcp::LiveSource &source,
	DX12Mcp::LiveCopy copy, ID3D12CommandAllocator *allocator, const std::shared_ptr<DX12CommandBufferReadback> &job)
{
	auto record = GetRecording(list);
	if (!record || !record->device)
		return false;
	Capture capture;
	capture.target = source.resource.Get();
	capture.liveResource = source.resource;
	capture.live = copy;
	if (job)
		capture.command = job;
	capture.desc = capture.target->GetDesc();
	capture.sampleFormat = source.sampleFormat;
	const bool texture = source.sampleFormat != DXGI_FORMAT_UNKNOWN;
	if (texture) {
		D3D12_FEATURE_DATA_FORMAT_INFO info{capture.desc.Format};
		if (FAILED(record->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))) ||
			(info.PlaneCount != 1 && (!job || source.subresource != 0)))
			return false;
		record->device->GetCopyableFootprints(&capture.desc, source.subresource, 1, 0,
			&capture.footprint, &capture.rows, &capture.rowBytes, &capture.size);
		if (!capture.size || capture.size == UINT64_MAX)
			return false;
		if (job) {
			job->isTexture = true;
			job->textureDesc = capture.desc;
			job->textureFootprint = capture.footprint;
			job->textureFootprint.Offset = 0;
			job->textureRows = capture.rows;
			job->textureRowBytes = capture.rowBytes;
		}
	} else {
		if (capture.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !source.bytes ||
			source.offset >= capture.desc.Width || source.bytes > capture.desc.Width - source.offset)
			return false;
		capture.size = source.bytes;
	}
	if ((!job && capture.size > (16ull << 20)) || !Reserve(*record, capture))
		return false;
	capture.footprint.Offset = capture.offset;
	if (allocator)
		record->liveAllocator = allocator;
	ID3D12Resource *const dstBuffer = capture.page->buffer.Get();
	const UINT64 dstOffset = capture.offset;
	const D3D12_PLACED_SUBRESOURCE_FOOTPRINT dstFootprint = capture.footprint;
	record->captures.push_back(std::move(capture));
	bool heapForbidsBarrier = false;
	D3D12_HEAP_PROPERTIES heapProps{};
	D3D12_HEAP_FLAGS heapFlags{};
	if (SUCCEEDED(source.resource->GetHeapProperties(&heapProps, &heapFlags)) &&
		(heapProps.Type == D3D12_HEAP_TYPE_UPLOAD || heapProps.Type == D3D12_HEAP_TYPE_READBACK)) {
		heapForbidsBarrier = true;
	}
	const bool transition = !heapForbidsBarrier &&
		(source.state != D3D12_RESOURCE_STATE_COMMON || source.transitionFromCommon) &&
		!(source.state & D3D12_RESOURCE_STATE_COPY_SOURCE);
	D3D12_RESOURCE_BARRIER barrier{};
	if (transition) {
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {source.resource.Get(), texture ? source.subresource : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			source.state, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &barrier);
	}
	if (texture) {
		D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
		src.pResource = source.resource.Get();
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.SubresourceIndex = source.subresource;
		dst.pResource = dstBuffer;
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = dstFootprint;
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	} else {
		list->CopyBufferRegion(dstBuffer, dstOffset, source.resource.Get(), source.offset, source.bytes);
	}
	if (transition) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	}
	return true;
}

bool DX12Mcp::RecordLiveCopy(ID3D12GraphicsCommandList *list, const LiveSource &source, LiveCopy copy,
	ID3D12CommandAllocator *allocator)
{
	return RecordReadbackCopy(list, source, copy, allocator, {});
}

void DX12RecordCommandBufferReadback(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
	D3D12_RESOURCE_STATES state, UINT64 offset, UINT64 bytes, const std::shared_ptr<DX12CommandBufferReadback> &job)
{
	std::lock_guard lock(job->lock);
	if (job->phase != CommandPhase::Recorded)
		return;
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!list || !resource || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !runtime) {
		SkipCommandLocked(*job, "unsafe_copy_scope");
		return;
	}
	if (runtime->inRenderPass) {
		if (runtime->renderPassSuspends) {
			SkipCommandLocked(*job, "unsafe_copy_scope");
			return;
		}
		auto record = GetRecording(list);
		DeferredCommandReadback deferred;
		deferred.resource = resource;
		deferred.state = state;
		deferred.offset = offset;
		deferred.bytes = bytes;
		deferred.isTexture = false;
		deferred.job = job;
		record->deferredRenderPassReads.push_back(std::move(deferred));
		DX12FrameAnalysis::LogJsonFunc("RenderPassReadbackDeferred",
			"\"occurrence\":%llu,\"kind\":\"buffer\",\"offset\":%llu,\"bytes\":%llu",
			static_cast<unsigned long long>(job->occurrence),
			static_cast<unsigned long long>(offset),
			static_cast<unsigned long long>(bytes));
		return;
	}
	if (!runtime->independentComputeAllowed) {
		SkipCommandLocked(*job, "unsafe_copy_scope");
		return;
	}
	DX12Mcp::LiveSource source;
	source.resource = resource;
	source.state = state;
	source.offset = offset;
	source.bytes = bytes;
	if (!RecordReadbackCopy(list, source, {}, nullptr, job))
		SkipCommandLocked(*job, "readback_budget");
}

void DX12RecordCommandTextureReadback(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
	D3D12_RESOURCE_STATES state, UINT subresource, const std::shared_ptr<DX12CommandBufferReadback> &job)
{
	std::lock_guard lock(job->lock);
	if (job->phase != CommandPhase::Recorded)
		return;
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!list || !resource || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !runtime) {
		SkipCommandLocked(*job, "unsafe_copy_scope");
		return;
	}
	const D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
		desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
		SkipCommandLocked(*job, "unsupported_texture_dimension");
		return;
	}
	if (desc.SampleDesc.Count > 1) {
		SkipCommandLocked(*job, "unsupported_texture_dimension");
		return;
	}
	if (runtime->inRenderPass) {
		if (runtime->renderPassSuspends) {
			SkipCommandLocked(*job, "unsafe_copy_scope");
			return;
		}
		auto record = GetRecording(list);
		DeferredCommandReadback deferred;
		deferred.resource = resource;
		deferred.state = state;
		deferred.isTexture = true;
		deferred.subresource = subresource;
		deferred.job = job;
		record->deferredRenderPassReads.push_back(std::move(deferred));
		DX12FrameAnalysis::LogJsonFunc("RenderPassReadbackDeferred",
			"\"occurrence\":%llu,\"kind\":\"texture\",\"subresource\":%u",
			static_cast<unsigned long long>(job->occurrence), subresource);
		return;
	}
	if (!runtime->independentComputeAllowed) {
		SkipCommandLocked(*job, "unsafe_copy_scope");
		return;
	}
	DX12Mcp::LiveSource source;
	source.resource = resource;
	source.state = state;
	source.subresource = subresource;
	source.sampleFormat = desc.Format != DXGI_FORMAT_UNKNOWN ? desc.Format : DXGI_FORMAT_R8G8B8A8_UNORM;
	if (!RecordReadbackCopy(list, source, {}, nullptr, job))
		SkipCommandLocked(*job, "readback_budget");
}

void DX12FlushDeferredRenderPassReadbacks(ID3D12GraphicsCommandList *list)
{
	if (!list || !recordingCount.load(std::memory_order_acquire))
		return;
	std::shared_ptr<Recording> record;
	{
		std::lock_guard lock(recordsLock);
		const auto it = recordings.find(list);
		if (it == recordings.end())
			return;
		record = it->second;
	}
	if (record->deferredRenderPassReads.empty())
		return;
	std::vector<DeferredCommandReadback> items;
	items.swap(record->deferredRenderPassReads);
	for (auto &item : items) {
		if (!item.job || !item.resource)
			continue;
		std::lock_guard lock(item.job->lock);
		if (item.job->phase != CommandPhase::Recorded)
			continue;
		DX12Mcp::LiveSource source;
		source.resource = item.resource;
		source.state = item.state;
		source.offset = item.offset;
		source.bytes = item.bytes;
		source.subresource = item.subresource;
		if (item.isTexture) {
			const D3D12_RESOURCE_DESC desc = item.resource->GetDesc();
			source.sampleFormat = desc.Format != DXGI_FORMAT_UNKNOWN ? desc.Format : DXGI_FORMAT_R8G8B8A8_UNORM;
		}
		if (!RecordReadbackCopy(list, source, {}, nullptr, item.job))
			SkipCommandLocked(*item.job, "readback_budget");
	}
}

void DX12DiscardDeferredRenderPassReadbacks(ID3D12GraphicsCommandList *list, const char *reason)
{
	if (!list || !recordingCount.load(std::memory_order_acquire))
		return;
	std::shared_ptr<Recording> record;
	{
		std::lock_guard lock(recordsLock);
		const auto it = recordings.find(list);
		if (it == recordings.end())
			return;
		record = it->second;
	}
	if (record->deferredRenderPassReads.empty())
		return;
	std::vector<DeferredCommandReadback> items;
	items.swap(record->deferredRenderPassReads);
	for (auto &item : items) {
		if (!item.job)
			continue;
		std::lock_guard lock(item.job->lock);
		if (item.job->phase == CommandPhase::Recorded)
			SkipCommandLocked(*item.job, reason ? reason : "unsafe_copy_scope");
	}
}

void DX12FrameAnalysis::FinishCommandReadbacks(const wchar_t *directory, UINT64 captureId)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	for (const auto &job : DX12FrameAnalysisState::TakeCommandReadbacks(captureId)) {
		std::unique_lock lock(job->lock);
		if (job->phase == CommandPhase::Recorded)
			SkipCommandLocked(*job, "not_submitted");
		else if (job->phase == CommandPhase::Submitted &&
			!job->changed.wait_until(lock, deadline, [&] { return job->phase != CommandPhase::Submitted; }))
			SkipCommandLocked(*job, "readback_timeout");
		if (!job->ignoreReloadGeneration && job->generation != DX12ModGetReloadGenerationFast())
			SkipCommandLocked(*job, "configuration_reloaded");
		const auto *reason = job->reason;
		auto bytes = std::move(job->bytes);
		const bool isTexture = job->isTexture;
		const auto texDesc = job->textureDesc;
		const auto texFootprint = job->textureFootprint;
		const UINT texRows = job->textureRows;
		const UINT64 texRowBytes = job->textureRowBytes;
		const std::wstring prefix = job->filePrefix;
		const UINT64 publishGen = job->ignoreReloadGeneration ? 0 : job->generation;
		lock.unlock();
		if (!reason) {
			const wchar_t *prefixPtr = prefix.empty() ? nullptr : prefix.c_str();
			const bool ok = isTexture ?
				WriteCommandTextureReadback(directory, job->occurrence, job->label, job->formats,
					texDesc, texFootprint, texRows, texRowBytes, bytes.data(), bytes.size(),
					captureId, publishGen, prefixPtr) :
				WriteCommandBuffer(directory, job->occurrence, job->label, job->formats,
					bytes.data(), bytes.size(), job->stride, captureId, publishGen, prefixPtr,
					static_cast<uint8_t>(job->indirectKind), job->indirectArgsOffset);
			if (!ok) {
				reason = (!job->ignoreReloadGeneration && job->generation != DX12ModGetReloadGenerationFast()) ?
					"configuration_reloaded" : (isTexture ? "texture_write_failed" : "buffer_write_failed");
			}
		}
		if (reason)
			LogCommandDumpSkip(directory, job->occurrence, job->label, reason, captureId);
	}
}

void DX12RecordGameShaderPresets(ID3D12GraphicsCommandList *list, const std::vector<std::shared_ptr<const Bunny::PresetCommand>> &commands)
{
	auto recording = GetRecording(list);
	for (const auto &command : commands) {
		if (std::find(recording->presets.begin(), recording->presets.end(), command) == recording->presets.end())
			recording->presets.push_back(command);
	}
}

void DX12ReadbackForgetRecording(ID3D12CommandList *list)
{
	DX12ForgetLiveComputeViews(list);
	DX12Mcp::ForgetList(list);
	DX12GpuTimeline::Forget(list);
	if (!recordingCount.load(std::memory_order_acquire))
		return;
	std::shared_ptr<Recording> retired;
	{
		std::lock_guard lock(recordsLock);
		auto it = recordings.find(list);
		if (it == recordings.end())
			return;
		retired = std::move(it->second);
		recordings.erase(it);
		recordingCount.store(recordings.size(), std::memory_order_release);
	}
	for (const auto &capture : retired->captures) {
		if (capture.command) {
			if (auto job = capture.command->lock()) {
				std::lock_guard lock(job->lock);
				if (job->phase == CommandPhase::Recorded)
					SkipCommandLocked(*job, "recording_discarded");
			}
		}
	}
	for (const auto &deferred : retired->deferredRenderPassReads) {
		if (deferred.job) {
			std::lock_guard lock(deferred.job->lock);
			if (deferred.job->phase == CommandPhase::Recorded)
				SkipCommandLocked(*deferred.job, "recording_discarded");
		}
	}
}

void DX12ReadbackExecute(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists,
	void (STDMETHODCALLTYPE *execute)(ID3D12CommandQueue*, UINT, ID3D12CommandList *const *))
{
	std::vector<std::shared_ptr<Recording>> presetLists;
	const auto submit = [&] {
		std::optional<DX12SubmittedTextureLayouts::SubmissionScope> submission;
		if (DX12SubmittedTextureLayouts::NeedsSubmission(queue)) {
			DX12_PROF_STAGE_SCOPE(QueuePreSubmitLayouts);
			submission.emplace();
			submission->BeforeSubmit(queue);
		}
		const auto ticket = DX12SubmitWakeTrace::Begin();
		{
			DX12_PROF_STAGE_SCOPE(QueueExecuteNative);
			if (DX12GpuTimeline::Active.load(std::memory_order_relaxed) ||
					DX12GpuTimeline::TaggedLists.load(std::memory_order_relaxed))
				DX12GpuTimeline::Execute(queue, count, lists, execute);
			else
				execute(queue, count, lists);
		}
		if (submission) {
			DX12_PROF_STAGE_SCOPE(QueuePostSubmitLayouts);
			submission->Submitted(queue, count, lists);
		}
		DX12SubmitWakeTrace::End(ticket, DX12SubmitWakeTrace::Operation::Submit, queue, 0, nullptr, count);
		for (const auto &record : presetLists)
			for (const auto &preset : record->presets)
				preset->Run();
	};
	{
		DX12_PROF_STAGE_SCOPE(QueuePreSubmitLiveViews);
		DX12RefreshLiveComputeViews(count, lists);
	}
	{
		DX12_PROF_STAGE_SCOPE(QueuePreSubmitCapture);
		DX12Mcp::Submit(queue, count, lists);
	}
	if (!recordingCount.load(std::memory_order_acquire) || !lists) {
		submit();
		return;
	}
	Submission batch;
	{
		std::lock_guard lock(recordsLock);
		for (UINT i = 0; i < count; ++i) {
			auto it = recordings.find(lists[i]);
			if (it == recordings.end())
				continue;
			if (!it->second->captures.empty())
				batch.recordings.push_back({it->second, 0});
			if (!it->second->presets.empty())
				presetLists.push_back(it->second);
		}
	}
	if (batch.recordings.empty()) {
		submit();
		return;
	}
	std::unique_lock lock(submitLock);
	for (auto &entry : batch.recordings) {
		std::lock_guard readerLock(entry.recording->publishLock);
		if (entry.recording->targets.empty()) {
			for (const Capture &capture : entry.recording->captures)
				if (!capture.live.id && !capture.command)
					entry.recording->targets.emplace(capture.target, capture.rows || !capture.size);
		}
		for (const auto &[resource, texture] : entry.recording->targets) {
			batch.targets.emplace_back(resource);
			DX12SetReadbackPending(resource, texture, true);
		}
		entry.execution = ++entry.recording->execution;
		for (const auto &capture : entry.recording->captures)
			if (capture.command)
				SubmitCommand(*capture.command);
			else if (capture.live.id)
				DX12Mcp::LiveSubmitted(capture.live);
	}
	batch.queue = queue;
	auto *device = batch.recordings.front().recording->device.Get();
	UINT fenceSize = sizeof(ID3D12Fence*);
	if (FAILED(queue->GetPrivateData(queueFenceKey, &fenceSize, batch.fence.GetAddressOf())) &&
		SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&batch.fence))))
		queue->SetPrivateDataInterface(queueFenceKey, batch.fence.Get());
	batch.value = ++nextFenceValue;
	submit();
	if (batch.fence && FAILED(queue->Signal(batch.fence.Get(), batch.value)))
		batch.fence.Reset();
	if (!batch.fence)
		batch.signalFailedAt = GetTickCount64();
	const bool wake = pending.empty();
	pending.push_back(std::move(batch));
	pendingCount.store(pending.size(), std::memory_order_release);
	lock.unlock();
	if (wake)
		DX12ResourceCollectQueue::WakeForReadback();
}

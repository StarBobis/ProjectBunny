#pragma once

#include "DX12CapturedTexture.h"

// DDS decode and the texture-load throat for [ResourceX] sections: decode a DDS
// blob into a D3D12 texture, and build the SRV/UAV views a loaded record owns.
//
// This used to be a fragment spliced into ModRuntime/DX12ModRuntimeInternal.h at
// a fixed line, which meant it could only see the declarations that happened to
// precede that line. It now carries its own includes and can be read on its own.
#include "../Config/DX12Config.h"
#include "../DX12Core.h"
#include "DxgiFormatInfo.h"
#include "DX12DrawTextureSrvViewUtils.h"
#include "DX12DdsLayout.h"
#include "DX12ResourceAliasStore.h"
#include "DX12WicTextureDecodeUtils.h"

#include <d3d12.h>
#include <string>
#include <unordered_map>
#include <vector>


class DX12DdsTextureLoadUtils
{
public:
	static bool PathLooksLikeDds(const std::wstring &path)
	{
		std::wstring lower = Bunny::IniDocumentText::ToLower(path);
		return lower.size() >= 4 && lower.compare(lower.size() - 4, 4, L".dds") == 0;
	}

	// Image formats the loader can actually turn into an SRV: DDS goes
	// through the DDS layout reader, everything else through the WIC decode path.
	static bool PathLooksLikeLoadableImage(const std::wstring &path)
	{
		if (PathLooksLikeDds(path))
			return true;
		std::wstring lower = Bunny::IniDocumentText::ToLower(path);
		static const wchar_t *const kWicExtensions[] = {
			L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff",
			L".ico", L".jxr", L".wdp", L".webp"
		};
		for (const wchar_t *ext : kWicExtensions) {
			const size_t len = wcslen(ext);
			if (lower.size() >= len && lower.compare(lower.size() - len, len, ext) == 0)
				return true;
		}
		return false;
	}

	static bool PathLooksLikeBufferExtension(const std::wstring &path)
	{
		std::wstring lower = Bunny::IniDocumentText::ToLower(path);
		static const wchar_t *const kBufferExtensions[] = {
			L".buf", L".ib", L".vb", L".cb", L".raw", L".bin"
		};
		for (const wchar_t *ext : kBufferExtensions) {
			const size_t len = wcslen(ext);
			if (lower.size() >= len && lower.compare(lower.size() - len, len, ext) == 0)
				return true;
		}
		return false;
	}

	static bool ResourceConfigLooksLikeTexture(const Bunny::ResourceConfig &config)
	{
		std::wstring type = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(config.type));
		if (type == L"texture" || type == L"texture1d" || type == L"texture1darray" ||
			type == L"texture2d" || type == L"texture2darray" || type == L"texture3d" ||
			type == L"texturecube" || type == L"texturecubearray" ||
			type == L"rwtexture1d" || type == L"rwtexture1darray" ||
			type == L"rwtexture2d" || type == L"rwtexture2darray" || type == L"rwtexture3d")
			return true;
		if (!type.empty())
			return false;
		if (DX12DdsTextureLoadUtils::PathLooksLikeLoadableImage(config.filename))
			return true;
		// DX11 parity: CustomResource::LoadFromFile passes any non-buffer, non-.dds
		// filename unconditionally to WIC. Preserve DX12's untyped buffer-file convention
		// (.buf/.ib/.vb/... or explicit stride/byte_width/array/format).
		return !config.filename.empty() &&
			!config.hasStride && !config.hasByteWidth && !config.hasArraySize &&
			config.format.empty() && !PathLooksLikeBufferExtension(config.filename);
	}

	static bool LoadTextureBytesForResource(
		const std::wstring &name,
		DX12LoadedResource *resource,
		std::vector<unsigned char> *bytes,
		std::wstring *path)
	{
		if (!bytes || !path)
			return false;
		bytes->clear();
		path->clear();
		if (resource && !resource->path.empty()) {
			*path = resource->path;
			if (ReadFileBytes(resource->path.c_str(), bytes))
				return true;
		}

		Bunny::ResourceConfig config;
		std::wstring baseDir;
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		Bunny::ResourceMap::iterator configIt = gModResources.find(name);
		if (configIt != gModResources.end()) {
			config = configIt->second;
			baseDir = gBaseDir;
		}
		ReleaseSRWLockShared(&gModLock);
		if (config.section.empty())
			return false;
		return LoadResourceBytes(config, baseDir, bytes, path);
	}

	// Upload channel for DDS textures. Mirrors DX11's immediate-context
	// upload semantics without the CPU stall: the copy and state transition
	// execute on a private queue, and the game's queue waits on the upload
	// fence at its next ExecuteCommandLists (GPU-side wait, no CPU block),
	// so the game's command list is never polluted with mod upload commands
	// (which previously added a large CopyTextureRegion + barrier into the
	// middle of the game's recording).
	// Created lazily on first upload and reused for the mod's lifetime.
	// A small allocator ring allows several uploads per frame to overlap:
	// slot i is only reused after its fence value completes.
	inline static constexpr UINT kUploadChannelSlots = 32;
	struct UploadChannelSlot
	{
		ID3D12CommandAllocator *allocator = nullptr;
		ID3D12GraphicsCommandList *list = nullptr;
		UINT64 busyUntilFence = 0; // 0 = never used / free
		bool everUsed = false;     // first use skips Reset (see below)
		ID3D12Resource *inFlightDst = nullptr;
		ID3D12Resource *inFlightSrc = nullptr;
		UINT64 privateTextureUploadBytes = 0;
		ID3D12Resource *unfencedTexture = nullptr;
		ID3D12Resource *unfencedUpload = nullptr;

		void ReleaseInFlightResources()
		{
			privateTextureUploadBytes = 0;
			if (inFlightSrc) {
				inFlightSrc->Release();
				inFlightSrc = nullptr;
			}
			if (inFlightDst) {
				inFlightDst->Release();
				inFlightDst = nullptr;
			}
		}

		void ReleaseUnfencedResources()
		{
			if (!unfencedUpload)
				return;
			unfencedUpload->Release();
			unfencedTexture->Release();
			unfencedUpload = unfencedTexture = nullptr;
		}
	};
	inline static SRWLOCK s_uploadLock = SRWLOCK_INIT;
	inline static ID3D12CommandQueue *s_uploadQueue = nullptr;
	inline static IUnknown *s_uploadDevice = nullptr;
	inline static UploadChannelSlot s_uploadSlots[kUploadChannelSlots];
	inline static ID3D12Fence *s_uploadFence = nullptr;
	inline static UINT64 s_uploadFenceValue = 0;
	// Pending-upload publication for the game-queue wait (read by the
	// ExecuteCommandLists wrapper on the game thread under s_uploadLock).
	inline static UINT64 s_uploadPendingFenceValue = 0;
	inline static std::atomic<bool> s_uploadHasPending{false};
	inline static std::atomic<bool> s_uploadHasInFlightResources{false};
	// A queue only needs one GPU-side wait for a given upload fence value. Keep
	// the queues alive while the value is pending so a recycled COM address can
	// never make us incorrectly suppress a required wait.
	struct UploadQueueWait
	{
		ID3D12CommandQueue *queue = nullptr;
		UINT64 fenceValue = 0;
	};
	inline static std::vector<UploadQueueWait> s_uploadQueueWaits;

	// Set while a thread submits upload work with s_uploadLock held. The
	// upload queue goes through the same ExecuteCommandLists wrapper as game
	// queues, and the wrapper's upload-wait bookkeeping takes s_uploadLock
	// (non-recursive SRWLOCK) - without this flag the loader thread
	// self-deadlocks on exactly the second texture upload. A pointer compare
	// against s_uploadQueue cannot express this: the channel queue may be a
	// wrapper object while the wrapper passes the raw queue pointer down, so
	// the two forms never compare equal. Thread-local reentry detection is
	// exact and has no cross-layer dependency.
	inline static thread_local bool t_uploadSubmitInLock = false;

	static void ClearUploadQueueWaitsLocked()
	{
		for (UploadQueueWait &wait : s_uploadQueueWaits) {
			if (wait.queue)
				wait.queue->Release();
		}
		s_uploadQueueWaits.clear();
	}

	static bool EnsureUploadChannel(ID3D12Device *device)
	{
		if (!device)
			return false;
		IUnknown *deviceIdentity = DX12Wrapper::Unwrap(device);
		ID3D12Device *rawDevice = static_cast<ID3D12Device *>(deviceIdentity);
		if (!rawDevice)
			return false;
		if (s_uploadQueue && s_uploadFence &&
		    s_uploadSlots[0].allocator && s_uploadSlots[0].list) {
			if (deviceIdentity == s_uploadDevice)
				return true;
			DX12_LOG("DX12TextureUpload", "stage=foreign_device,device=%p,owner=%p",
				deviceIdentity, s_uploadDevice);
			return false;
		}
		D3D12_COMMAND_QUEUE_DESC queueDesc = {};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		HRESULT hr = rawDevice->CreateCommandQueue(
			&queueDesc, IID_PPV_ARGS(&s_uploadQueue));
		if (FAILED(hr) || !s_uploadQueue) {
			DX12_LOG("DX12TextureUpload",
				"stage=ensure_channel_failed,step=create_queue,hr=0x%lx",
				hr);
			return false;
		}
		for (UINT i = 0; i < kUploadChannelSlots; ++i) {
			hr = rawDevice->CreateCommandAllocator(
				D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_uploadSlots[i].allocator));
			if (FAILED(hr) || !s_uploadSlots[i].allocator) {
				DX12_LOG("DX12TextureUpload",
					"stage=ensure_channel_failed,step=create_allocator,slot=%u,hr=0x%lx",
					i, hr);
				goto upload_channel_failed;
			}
			hr = rawDevice->CreateCommandList(
				0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_uploadSlots[i].allocator,
				nullptr, IID_PPV_ARGS(&s_uploadSlots[i].list));
			if (FAILED(hr) || !s_uploadSlots[i].list) {
				DX12_LOG("DX12TextureUpload",
					"stage=ensure_channel_failed,step=create_list,slot=%u,hr=0x%lx",
					i, hr);
				goto upload_channel_failed;
			}
		}
		hr = rawDevice->CreateFence(
			0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_uploadFence));
		if (FAILED(hr) || !s_uploadFence) {
			DX12_LOG("DX12TextureUpload",
				"stage=ensure_channel_failed,step=create_fence,hr=0x%lx",
				hr);
			goto upload_channel_failed;
		}
		s_uploadDevice = deviceIdentity;
		return true;

	upload_channel_failed:
		for (UINT i = 0; i < kUploadChannelSlots; ++i) {
			if (s_uploadSlots[i].list) {
				s_uploadSlots[i].list->Release();
				s_uploadSlots[i].list = nullptr;
			}
			if (s_uploadSlots[i].allocator) {
				s_uploadSlots[i].allocator->Release();
				s_uploadSlots[i].allocator = nullptr;
			}
		}
		if (s_uploadFence) {
			s_uploadFence->Release();
			s_uploadFence = nullptr;
		}
		if (s_uploadQueue) {
			s_uploadQueue->Release();
			s_uploadQueue = nullptr;
		}
		return false;
	}

	static bool WaitUploadFence(UINT64 fenceValue, DWORD timeoutMs)
	{
		if (!s_uploadFence)
			return false;
		if (s_uploadFence->GetCompletedValue() >= fenceValue)
			return true;
		HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		bool completed = false;
		if (event) {
			if (SUCCEEDED(s_uploadFence->SetEventOnCompletion(
					fenceValue, event))) {
				completed =
					WaitForSingleObject(event, timeoutMs) == WAIT_OBJECT_0;
			}
			CloseHandle(event);
		} else {
			completed = s_uploadFence->GetCompletedValue() >= fenceValue;
		}
		return completed;
	}

	static void ReleaseCompletedSlotResourcesLocked(UINT64 completedValue)
	{
		bool anyInFlight = false;
		for (UploadChannelSlot &slot : s_uploadSlots) {
			if (slot.inFlightSrc || slot.inFlightDst) {
				if (slot.busyUntilFence == 0 || completedValue >= slot.busyUntilFence) {
					slot.ReleaseInFlightResources();
					// Reset the completed upload allocator/list immediately so neither
					// D3D12 nor the command-list wrapper retains references to staging
					// UPLOAD buffers or retired DEFAULT targets after fence completion.
					if (slot.everUsed && slot.allocator && slot.list) {
						if (SUCCEEDED(slot.allocator->Reset()) &&
						    SUCCEEDED(slot.list->Reset(slot.allocator, nullptr))) {
							slot.everUsed = false;
							slot.busyUntilFence = 0;
						}
					}
				} else {
					anyInFlight = true;
				}
			}
		}
		s_uploadHasInFlightResources.store(anyInFlight, std::memory_order_release);
	}

	static void DrainCompletedUploads()
	{
		if (!s_uploadHasInFlightResources.load(std::memory_order_acquire) &&
		    !s_uploadHasPending.load(std::memory_order_acquire))
			return;
		if (t_uploadSubmitInLock)
			return;
		AcquireSRWLockExclusive(&s_uploadLock);
		if (s_uploadFence) {
			const UINT64 completedValue = s_uploadFence->GetCompletedValue();
			if (completedValue != UINT64_MAX) {
				ReleaseCompletedSlotResourcesLocked(completedValue);
				if (s_uploadHasPending.load(std::memory_order_relaxed) &&
				    s_uploadPendingFenceValue &&
				    completedValue >= s_uploadPendingFenceValue) {
					s_uploadHasPending.store(false, std::memory_order_release);
					ClearUploadQueueWaitsLocked();
				}
			}
		}
		ReleaseSRWLockExclusive(&s_uploadLock);
	}

	// ExecuteCommandLists has already accepted the operands. A failed signal
	// must protect their lifetime without publishing a wait to any consumer.
	static bool FinishUploadLocked(UploadChannelSlot &slot, ID3D12Resource *texture,
		ID3D12Resource *upload, UINT64 value, HRESULT signal)
	{
		slot.ReleaseInFlightResources();
		slot.busyUntilFence = value;
		if (FAILED(signal)) {
			texture->AddRef();
			upload->AddRef();
			slot.unfencedTexture = texture;
			slot.unfencedUpload = upload;
			return false;
		}
		texture->AddRef();
		upload->AddRef();
		slot.inFlightDst = texture;
		slot.inFlightSrc = upload;
		s_uploadHasInFlightResources.store(true, std::memory_order_release);
		ClearUploadQueueWaitsLocked();
		s_uploadPendingFenceValue = value;
		s_uploadHasPending.store(true, std::memory_order_release);
		return true;
	}

	// Caller holds s_uploadLock exclusively on entry; on failure this helper
	// releases s_uploadLock before returning false.
	static bool AcquireUploadSlotLocked(ID3D12Device *device, UINT *slotIndexOut)
	{
		if (!slotIndexOut || !EnsureUploadChannel(device)) {
			ReleaseSRWLockExclusive(&s_uploadLock);
			return false;
		}
#if DX12_TIMING_BUILD
		static bool sWrapStatusLogged = false;
		if (!sWrapStatusLogged) {
			sWrapStatusLogged = true;
			DX12_LOG_FLUSH("DX12TextureUpload",
				"stage=wrap_status,queue=%p,queueRaw=%p,device=%p,deviceRaw=%p",
				s_uploadQueue,
				s_uploadQueue ? DX12Wrapper::Unwrap(s_uploadQueue) : nullptr,
				device,
				device ? DX12Wrapper::Unwrap(device) : nullptr);
		}
#endif

		// Select under the lock, but never wait for GPU progress while holding
		// it. Release, wait, then reselect after reacquiring so another
		// producer can submit work in the meantime.
		UINT slotIndex = UINT_MAX;
		for (;;) {
			UINT64 oldestValue = UINT64_MAX;
			const UINT64 completedValue = s_uploadFence->GetCompletedValue();
			if (completedValue == UINT64_MAX) {
				for (auto &slot : s_uploadSlots) {
					slot.ReleaseInFlightResources();
					slot.ReleaseUnfencedResources();
				}
				s_uploadHasInFlightResources.store(false, std::memory_order_release);
				ReleaseSRWLockExclusive(&s_uploadLock);
				return false;
			}
			ReleaseCompletedSlotResourcesLocked(completedValue);
			for (UINT i = 0; i < kUploadChannelSlots; ++i) {
				UploadChannelSlot &slot = s_uploadSlots[i];
				if (slot.unfencedUpload) {
					if (completedValue < slot.busyUntilFence)
						continue;
					slot.ReleaseUnfencedResources();
				}
				if (slot.busyUntilFence == 0 || completedValue >= slot.busyUntilFence) {
					slotIndex = i;
					break;
				}
				if (slot.busyUntilFence < oldestValue)
					oldestValue = slot.busyUntilFence;
			}
			if (slotIndex != UINT_MAX)
				break;

			if (oldestValue == UINT64_MAX) {
				oldestValue = ++s_uploadFenceValue;
				if (FAILED(s_uploadQueue->Signal(s_uploadFence, oldestValue))) {
					ReleaseSRWLockExclusive(&s_uploadLock);
					return false;
				}
			}
			ReleaseSRWLockExclusive(&s_uploadLock);
			DX12MarkStage("upload_slot_wait");
			const bool completed = WaitUploadFence(oldestValue, 5000);
			AcquireSRWLockExclusive(&s_uploadLock);
			if (!completed) {
				DX12_LOG_FLUSH("DX12TextureUpload",
					"stage=slot_wait_failed,fenceValue=%llu",
					static_cast<unsigned long long>(oldestValue));
				ReleaseSRWLockExclusive(&s_uploadLock);
				return false;
			}
			slotIndex = UINT_MAX;
		}

		UploadChannelSlot &slot = s_uploadSlots[slotIndex];
		if (slot.everUsed) {
			const HRESULT allocatorResetHr = slot.allocator->Reset();
			const HRESULT listResetHr = slot.list->Reset(slot.allocator, nullptr);
			if (FAILED(allocatorResetHr) || FAILED(listResetHr)) {
				DX12_LOG_FLUSH("DX12TextureUpload",
					"stage=reset_failed,slot=%u,allocatorHr=0x%lx,listHr=0x%lx",
					slotIndex, allocatorResetHr, listResetHr);
				ReleaseSRWLockExclusive(&s_uploadLock);
				return false;
			}
		} else {
			slot.everUsed = true;
		}
		*slotIndexOut = slotIndex;
		return true;
	}

	static bool ExecuteBufferUpload(
		ID3D12Device *device,
		ID3D12Resource *dstBuffer,
		ID3D12Resource *srcBuffer,
		UINT64 byteWidth,
		D3D12_RESOURCE_STATES afterState = D3D12_RESOURCE_STATE_GENERIC_READ)
	{
		if (!device || !dstBuffer || !srcBuffer || byteWidth == 0)
			return false;
		AcquireSRWLockExclusive(&s_uploadLock);
		UINT slotIndex = UINT_MAX;
		if (!AcquireUploadSlotLocked(device, &slotIndex))
			return false;

		ID3D12Resource *rawDst = static_cast<ID3D12Resource *>(DX12Wrapper::Unwrap(dstBuffer));
		ID3D12Resource *rawSrc = static_cast<ID3D12Resource *>(DX12Wrapper::Unwrap(srcBuffer));
		if (!rawDst || !rawSrc) {
			ReleaseSRWLockExclusive(&s_uploadLock);
			return false;
		}
		UploadChannelSlot &slot = s_uploadSlots[slotIndex];
		const UINT64 fenceValue = ++s_uploadFenceValue;
		slot.list->CopyBufferRegion(rawDst, 0, rawSrc, 0, byteWidth);
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = rawDst;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		barrier.Transition.StateAfter = afterState;
		slot.list->ResourceBarrier(1, &barrier);
		const HRESULT closeHr = slot.list->Close();
		if (FAILED(closeHr)) {
			ReleaseSRWLockExclusive(&s_uploadLock);
			return false;
		}

		t_uploadSubmitInLock = true;
		DX12InternalReplayState::Enter();
		ID3D12CommandList *lists[] = { slot.list };
		s_uploadQueue->ExecuteCommandLists(1, lists);
		const HRESULT signalHr = s_uploadQueue->Signal(s_uploadFence, fenceValue);
		DX12InternalReplayState::Leave();
		t_uploadSubmitInLock = false;
		const bool submitted = FinishUploadLocked(slot, rawDst, rawSrc, fenceValue, signalHr);
		ReleaseSRWLockExclusive(&s_uploadLock);
		return submitted;
	}

	// Reuse only a private file-load buffer that has finished GPU work but
	// has not been drained yet. Never retain spare resources or wait for one.
	static ID3D12Resource *TryTakeTextureUpload(ID3D12Device *device, UINT64 bytes)
	{
		if (!device || !bytes || t_uploadSubmitInLock ||
		    !s_uploadHasInFlightResources.load(std::memory_order_acquire))
			return nullptr;
		if (!TryAcquireSRWLockExclusive(&s_uploadLock))
			return nullptr;

		ID3D12Resource *upload = nullptr;
		// Wrapped devices must still observe the original creation and map calls.
		if (s_uploadDevice == device && s_uploadFence) {
			const UINT64 completed = s_uploadFence->GetCompletedValue();
			if (completed != UINT64_MAX) {
				for (auto &slot : s_uploadSlots) {
					if (slot.privateTextureUploadBytes != bytes || !slot.inFlightSrc ||
					    slot.unfencedUpload || !slot.busyUntilFence || slot.busyUntilFence > completed)
						continue;
					upload = slot.inFlightSrc;
					slot.inFlightSrc = nullptr;
					slot.privateTextureUploadBytes = 0;
					// inFlightDst stays live for normal allocator/list retirement.
					break;
				}
			}
		}
		ReleaseSRWLockExclusive(&s_uploadLock);
		return upload;
	}

	// A nonzero privateUploadBytes transfers exclusive use of an exact-size
	// staging buffer after submission. Borrowed uploads must leave it zero.
	static bool ExecuteTextureUpload(
		ID3D12Device *device,
		ID3D12Resource *texture,
		ID3D12Resource *upload,
		UINT subresourceCount,
		const std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> &layouts,
		UINT64 privateUploadBytes = 0)
	{
		if (!device || !texture || !upload || subresourceCount == 0) {
			DX12_LOG_FLUSH("DX12TextureUpload",
				"stage=invalid_args,device=%d,texture=%d,upload=%d,subresources=%u",
				device != nullptr, texture != nullptr, upload != nullptr,
				subresourceCount);
			return false;
		}
		DX12MarkStage("upload_wait_lock");
		AcquireSRWLockExclusive(&s_uploadLock);
		DX12_LOG("DX12TextureUpload", "stage=lock_acquired,tid=%lu",
			GetCurrentThreadId());
		UINT slotIndex = UINT_MAX;
		if (!AcquireUploadSlotLocked(device, &slotIndex))
			return false;

		ID3D12Resource *rawTexture = static_cast<ID3D12Resource *>(DX12Wrapper::Unwrap(texture));
		ID3D12Resource *rawUpload = static_cast<ID3D12Resource *>(DX12Wrapper::Unwrap(upload));
		if (!rawTexture || !rawUpload) {
			ReleaseSRWLockExclusive(&s_uploadLock);
			return false;
		}
		UploadChannelSlot &slot = s_uploadSlots[slotIndex];
		DX12_LOG("DX12TextureUpload",
			"stage=slot_selected,slot=%u,everUsed=%d,completed=%llu,tid=%lu",
			slotIndex, slot.everUsed ? 1 : 0,
			static_cast<unsigned long long>(s_uploadFence->GetCompletedValue()),
			GetCurrentThreadId());
		const UINT64 fenceValue = ++s_uploadFenceValue;
		for (UINT index = 0; index < subresourceCount; ++index) {
			D3D12_TEXTURE_COPY_LOCATION dst = {};
			dst.pResource = rawTexture;
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst.SubresourceIndex = index;
			D3D12_TEXTURE_COPY_LOCATION src = {};
			src.pResource = rawUpload;
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint = layouts[index];
			slot.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		}
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = rawTexture;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		barrier.Transition.StateAfter = DX12ModTextureReadState;
		slot.list->ResourceBarrier(1, &barrier);
		const HRESULT closeHr = slot.list->Close();
		if (FAILED(closeHr)) {
			DX12_LOG_FLUSH("DX12TextureUpload",
				"stage=close_failed,slot=%u,hr=0x%lx",
				slotIndex, closeHr);
			ReleaseSRWLockExclusive(&s_uploadLock);
			return false;
		}
		DX12_LOG("DX12TextureUpload",
			"stage=list_closed,slot=%u,fence=%llu,tid=%lu",
			slotIndex, static_cast<unsigned long long>(fenceValue),
			GetCurrentThreadId());

		t_uploadSubmitInLock = true;
		DX12InternalReplayState::Enter();
		DX12MarkStage("upload_submit");
		ID3D12CommandList *lists[] = { slot.list };
		s_uploadQueue->ExecuteCommandLists(1, lists);
		const HRESULT signalHr = s_uploadQueue->Signal(s_uploadFence, fenceValue);
		DX12InternalReplayState::Leave();
		t_uploadSubmitInLock = false;
		const bool submitted = FinishUploadLocked(slot, rawTexture, rawUpload, fenceValue, signalHr);
		if (submitted && device == s_uploadDevice && upload == rawUpload)
			slot.privateTextureUploadBytes = privateUploadBytes;
		ReleaseSRWLockExclusive(&s_uploadLock);
		if (!submitted)
			DX12_LOG_FLUSH("DX12TextureUpload", "stage=signal_failed,hr=0x%lx", signalHr);
		else
			DX12_LOG("DX12TextureUpload", "stage=submitted,slot=%u,fence=%llu,tid=%lu",
				slotIndex, static_cast<unsigned long long>(fenceValue), GetCurrentThreadId());
		return submitted;
	}

	// Caller holds gModLock exclusively.
	static DX12LoadedResource *FindTextureRecordLocked(const std::wstring &name)
	{
		if (auto it = gLoadedResources.find(name); it != gLoadedResources.end())
			return it->second.failed ? nullptr : &it->second;
		const auto config = gModResources.find(name);
		if (config == gModResources.end() || !ResourceConfigLooksLikeTexture(config->second))
			return nullptr;
		auto &record = gLoadedResources.try_emplace(name).first->second;
		record.name = name;
		// Empty sections are capture destinations. A later capture fills the record.
		record.failed = config->second.filename.empty() && config->second.data.empty();
		if (record.failed)
			return nullptr;
		record.path = ResolveResourcePath(config->second, gBaseDir, false);
		return &record;
	}

	static bool IsBlockCompressedFormat(DXGI_FORMAT format)
	{
		return migoto::IsBlockCompressedFormat(format);
	}

	inline static std::atomic<UINT64> sMip0SkipCount{0};
	inline static std::atomic<UINT64> sMip0SavedBytes{0};

	static bool TrySkipOversizedDdsTopMips(DX12DdsTextureInfo &info, const std::wstring &resourceName)
	{
		constexpr UINT kMaxAutoLoadDimension = 4096u;
		if (info.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
			info.arraySize != 1u ||
			info.cube ||
			info.mipLevels <= 1u ||
			info.subresources.size() != info.mipLevels ||
			(info.width <= kMaxAutoLoadDimension && info.height <= kMaxAutoLoadDimension)) {
			return false;
		}
		const UINT origWidth = info.width;
		const UINT origHeight = info.height;
		const UINT origMips = info.mipLevels;
		const bool blockCompressed = IsBlockCompressedFormat(info.format);
		bool skipped = false;
		UINT64 savedBytes = 0;
		while ((info.width > kMaxAutoLoadDimension || info.height > kMaxAutoLoadDimension) &&
			info.mipLevels > 1u &&
			info.subresources.size() > 1u) {
			if (info.width <= 1u || info.height <= 1u)
				break;
			const UINT nextWidth = (std::max)(1u, info.width >> 1);
			const UINT nextHeight = (std::max)(1u, info.height >> 1);
			if (blockCompressed && (nextWidth < 4u || nextHeight < 4u || (nextWidth % 4u) != 0u || (nextHeight % 4u) != 0u))
				break;
			savedBytes += info.subresources.front().rowBytes * info.subresources.front().numRows;
			info.width = nextWidth;
			info.height = nextHeight;
			--info.mipLevels;
			info.subresources.erase(info.subresources.begin());
			skipped = true;
		}
		if (skipped) {
			sMip0SkipCount.fetch_add(1, std::memory_order_relaxed);
			sMip0SavedBytes.fetch_add(savedBytes, std::memory_order_relaxed);
			DX12_LOG("DX12DrawSrvReplacement",
				"stage=dds_mip0_skip,resource=%S,orig=%ux%u,origMips=%u,new=%ux%u,newMips=%u,format=%u",
				resourceName.c_str(), origWidth, origHeight, origMips,
				info.width, info.height, info.mipLevels, static_cast<UINT>(info.format));
		}
		return skipped;
	}

	static bool EnsureTextureSrv(
		ID3D12Device *device,
		Bunny::TextureColorSpace colorSpace,
		DX12LoadedResource *resource)
	{
		if (!device || !resource)
			return false;
		if (resource->drawSrvTextureResource && resource->drawSrvCpu.ptr)
			return true;

#if DX12_TIMING_BUILD
		// LogFlush on purpose: this is the session's first draw-time SRV
		// creation for this resource (file read + WIC/DDS parse + GPU upload
		// on the calling thread). If any step deadlocks, TLS-buffered log
		// lines would never publish and the trail would end without naming
		// the resource.
		DX12_LOG_FLUSH("DX12DrawSrvReplacement",
			"stage=ensure_srv_enter,resource=%S", resource->name.c_str());
#endif
		std::vector<unsigned char> bytes;
		std::wstring path;
		DX12MarkStage("tex_read");
		if (!DX12DdsTextureLoadUtils::LoadTextureBytesForResource(resource->name, resource, &bytes, &path)) {
			DX12_LOG_FLUSH("DX12DrawSrvReplacement",
				"stage=texture_load_fail,reason=read_failed,resource=%S,path=%S",
				resource->name.c_str(), path.c_str());
			return false;
		}
		DX12DdsTextureInfo info;
		std::string parseReason;
		// Non-DDS formats (PNG/JPG/BMP/...) decode through WIC into straight
		// RGBA32, mirroring the DX11 loader (DirectXTK WIC). `pixels` then
		// points at whichever buffer holds the uploadable rows.
		std::vector<unsigned char> decodedPixels;
		const unsigned char *pixels = bytes.data();
		DX12MarkStage("tex_parse_or_wic");
		if (info.Parse(bytes, parseReason)) {
			if (colorSpace == Bunny::TextureColorSpace::Srgb || colorSpace == Bunny::TextureColorSpace::Linear)
				info.SetSrgb(colorSpace == Bunny::TextureColorSpace::Srgb);
			TrySkipOversizedDdsTopMips(info, resource->name);
		} else {
			bool srgb = false;
			unsigned decodedWidth = 0, decodedHeight = 0;
			const bool flat = info.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && info.arraySize == 1 && info.mipLevels == 1;
			const bool allowWicFallback = !PathLooksLikeDds(path) ||
				parseReason == "not_dds" || (flat && parseReason == "unsupported_format");
			if (!allowWicFallback ||
				!DX12WicTextureDecodeUtils::DecodeToRgba32(bytes, &decodedPixels, &decodedWidth, &decodedHeight, colorSpace, srgb, &parseReason)) {
				DX12_LOG_FLUSH("DX12DrawSrvReplacement",
					"stage=texture_load_fail,reason=%s,resource=%S,path=%S,bytes=%zu",
					parseReason.c_str(), resource->name.c_str(), path.c_str(), bytes.size());
				return false;
			}
			DX12DdsSubresourceInfo subresource = {};
			info = {};
			subresource.rowBytes = static_cast<UINT64>(decodedWidth) * 4;
			subresource.numRows = decodedHeight;
			subresource.dataOffset = 0;
			info.subresources.push_back(subresource);
			info.width = decodedWidth;
			info.height = decodedHeight;
			info.mipLevels = 1;
			info.format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
			pixels = decodedPixels.data();
			DX12_LOG_FLUSH("DX12DrawSrvReplacement",
				"stage=wic_decoded,resource=%S,path=%S,width=%u,height=%u",
				resource->name.c_str(), path.c_str(), decodedWidth, decodedHeight);
		}

		D3D12_RESOURCE_DESC textureDesc = {};
		textureDesc.Dimension = info.dimension;
		textureDesc.Alignment = 0;
		textureDesc.Width = info.width;
		textureDesc.Height = info.height;
		textureDesc.DepthOrArraySize = static_cast<UINT16>((std::max)(info.depth, info.arraySize));
		textureDesc.MipLevels = static_cast<UINT16>(info.mipLevels);
		textureDesc.Format = info.format;
		textureDesc.SampleDesc.Count = 1;
		textureDesc.SampleDesc.Quality = 0;
		textureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		textureDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

		D3D12_FEATURE_DATA_FORMAT_INFO planes{info.format};
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{info.format};
		if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &planes, sizeof(planes))) || planes.PlaneCount != 1 ||
			FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
			!(support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD)))
			return false;

		{
			Bunny::ResourceConfig cfg;
			bool hasCfg = false;
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			if (const auto it = gModResources.find(resource->name); it != gModResources.end()) {
				cfg = it->second;
				hasCfg = true;
			}
			ReleaseSRWLockShared(&gModLock);
			if (hasCfg) {
				const bool wantRt = (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)) != 0;
				const bool wantUav = cfg.modeUav ||
					(cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0;
				const bool wantDs = (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL)) != 0;
				if (wantDs && (support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) {
					textureDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
				} else {
					if (wantRt && (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET))
						textureDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
					if (wantUav && (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW))
						textureDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				}
			}
		}

		D3D12_HEAP_PROPERTIES defaultHeap = {};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		defaultHeap.CreationNodeMask = 1;
		defaultHeap.VisibleNodeMask = 1;

		ID3D12Resource *texture = nullptr;
		DX12MarkStage("tex_create_resource");
		HRESULT hr = device->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture));
		if (FAILED(hr) || !texture) {
			DX12_LOG_FLUSH("DX12DrawSrvReplacement",
				"stage=texture_load_fail,reason=create_texture_failed,hr=0x%lx,resource=%S",
				hr, resource->name.c_str());
			return false;
		}

		const UINT subresourceCount = static_cast<UINT>(info.subresources.size());
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(subresourceCount);
		std::vector<UINT> rowCounts(subresourceCount);
		std::vector<UINT64> rowSizes(subresourceCount);
		UINT64 uploadBytes = 0;
		device->GetCopyableFootprints(
			&textureDesc, 0, subresourceCount, 0,
			layouts.data(), rowCounts.data(), rowSizes.data(), &uploadBytes);
		bool layoutMatches = uploadBytes && uploadBytes <= SIZE_MAX && uploadBytes != UINT64_MAX;
		for (UINT i = 0; layoutMatches && i < subresourceCount; ++i) {
			const auto &source = info.subresources[i];
			layoutMatches = source.rowBytes == rowSizes[i] && source.numRows == rowCounts[i] &&
				source.depth == layouts[i].Footprint.Depth;
		}
		if (!layoutMatches) {
			texture->Release();
			DX12_LOG_FLUSH("DX12DrawSrvReplacement",
				"stage=texture_load_fail,reason=incompatible_upload_footprint,resource=%S",
				resource->name.c_str());
			return false;
		}

		D3D12_RESOURCE_DESC uploadDesc = {};
		uploadDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		uploadDesc.Width = uploadBytes;
		uploadDesc.Height = 1;
		uploadDesc.DepthOrArraySize = 1;
		uploadDesc.MipLevels = 1;
		uploadDesc.Format = DXGI_FORMAT_UNKNOWN;
		uploadDesc.SampleDesc.Count = 1;
		uploadDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		D3D12_HEAP_PROPERTIES uploadHeap = {};
		uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		uploadHeap.CreationNodeMask = 1;
		uploadHeap.VisibleNodeMask = 1;

		ID3D12Resource *upload = TryTakeTextureUpload(device, uploadBytes);
		void *mapped = nullptr;
		D3D12_RANGE readRange = {};
		if (upload) {
			hr = upload->Map(0, &readRange, &mapped);
			if (FAILED(hr) || !mapped) {
				upload->Release();
				upload = nullptr;
				mapped = nullptr;
			}
		}
		if (!upload) {
			hr = device->CreateCommittedResource(
				&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload));
			if (FAILED(hr) || !upload) {
				texture->Release();
				DX12_LOG_FLUSH("DX12DrawSrvReplacement",
					"stage=texture_load_fail,reason=create_upload_failed,hr=0x%lx,resource=%S,bytes=%llu",
					hr, resource->name.c_str(), static_cast<unsigned long long>(uploadBytes));
				return false;
			}
			hr = upload->Map(0, &readRange, &mapped);
		}
		if (FAILED(hr) || !mapped) {
			upload->Release();
			texture->Release();
			DX12_LOG_FLUSH("DX12DrawSrvReplacement",
				"stage=texture_load_fail,reason=map_upload_failed,hr=0x%lx,resource=%S",
				hr, resource->name.c_str());
			return false;
		}
		unsigned char *uploadBase = static_cast<unsigned char*>(mapped);
		for (UINT index = 0; index < subresourceCount; ++index) {
			const DX12DdsSubresourceInfo &subresource = info.subresources[index];
			const unsigned char *src = pixels + subresource.dataOffset;
			unsigned char *dst = uploadBase + layouts[index].Offset;
			const UINT64 dstRowPitch = layouts[index].Footprint.RowPitch;
			const UINT64 rowCount = subresource.numRows * subresource.depth;
			if (dstRowPitch == subresource.rowBytes) {
				memcpy(dst, src, static_cast<size_t>(subresource.rowBytes * rowCount));
			} else {
				const size_t padBytes = dstRowPitch > subresource.rowBytes
					? static_cast<size_t>(dstRowPitch - subresource.rowBytes)
					: 0;
				for (UINT64 row = 0; row < rowCount; ++row) {
					unsigned char *rowDst = dst + row * dstRowPitch;
					memcpy(rowDst, src + row * subresource.rowBytes, static_cast<size_t>(subresource.rowBytes));
					// The final row of a footprint need not include trailing padding.
					if (padBytes && row + 1 < rowCount)
						memset(rowDst + subresource.rowBytes, 0, padBytes);
				}
			}
		}
		upload->Unmap(0, nullptr);

		ID3D12DescriptorHeap *srvHeap = nullptr;
		if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, &srvHeap)) {
			upload->Release();
			texture->Release();
			DX12_LOG_FLUSH("DX12DrawSrvReplacement",
				"stage=texture_load_fail,reason=create_srv_heap_failed,resource=%S",
				resource->name.c_str());
			return false;
		}

		D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();

		DX12_LOG("DX12TextureUpload",
			"stage=upload_call,resource=%S,tid=%lu",
			resource->name.c_str(), GetCurrentThreadId());
		// The private upload channel records the copy and transition. The game
		// queue waits on the upload fence before it executes work using the SRV.
		DX12MarkStage("tex_upload");
		if (!ExecuteTextureUpload(
				device, texture, upload, subresourceCount, layouts, uploadBytes)) {
			upload->Release();
			texture->Release();
			srvHeap->Release();
			DX12_LOG_FLUSH("DX12DrawSrvReplacement",
				"stage=texture_load_fail,reason=upload_failed,resource=%S",
				resource->name.c_str());
			return false;
		}
#if DX12_TIMING_BUILD
		// SRV-tail breadcrumbs (log flush): the panel-open freeze lands
		// somewhere between the upload submit and the next element record;
		// these step markers shrink that window to one call.
		DX12MarkStage("tex_uploaded");
		DX12_LOG_FLUSH("DX12TextureUpload",
			"stage=tail_uploaded,resource=%S", resource->name.c_str());
#endif

		// Staging upload ownership transferred to the upload channel slot until
		// the upload fence completes; drop our ref now so huge textures do not
		// pin GBs of UPLOAD-heap memory for the entire session.
		upload->Release();
		upload = nullptr;

		const D3D12_RESOURCE_ALLOCATION_INFO allocInfo =
			device->GetResourceAllocationInfo(0, 1, &textureDesc);
		const UINT64 estimatedVramBytes =
			(allocInfo.SizeInBytes != 0 && allocInfo.SizeInBytes != UINT64_MAX)
				? allocInfo.SizeInBytes
				: uploadBytes;

		resource->drawSrvTextureResource = texture;
		resource->drawSrvUploadResource = nullptr;
		resource->drawSrvHeap = srvHeap;
		resource->drawSrvCpu = srvCpu;
		resource->drawSrvFormat = info.format;
		resource->drawSrvWidth = info.width;
		resource->drawSrvHeight = info.height;
		resource->drawSrvMipLevels = info.mipLevels;
		resource->estimatedVramBytes = estimatedVramBytes;
		resource->evictableFileTexture =
			(textureDesc.Flags == D3D12_RESOURCE_FLAG_NONE &&
			 !resource->name.empty() &&
			 !path.empty() &&
			 path != L"<captured>" &&
			 path != L"<render_target>" &&
			 path != L"<depth_stencil>");
		resource->path = path;
		DX12MarkStage("tex_srv_create");
		const auto view = info.View();
		resource->drawSrvDimension = view.ViewDimension;
		device->CreateShaderResourceView(texture, &view, srvCpu);
		auto primary = std::make_shared<DX12TextureView>(device, texture, view, srvHeap, 0);
		primary->isFileTexture = true;
		resource->primaryTextureView = std::move(primary);
#if DX12_TIMING_BUILD
		DX12MarkStage("tex_srv_created");
		DX12_LOG_FLUSH("DX12TextureUpload",
			"stage=tail_srv_created,resource=%S", resource->name.c_str());
#endif
		if (info.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && !info.subresources.empty()) {
			const DX12DdsSubresourceInfo &topMip = info.subresources.front();
			uint32_t textureHash = 0;
			// Hash the uploadable rows via `pixels`, NEVER bytes.data(): for
			// WIC-decoded formats `bytes` holds the compressed source file
			// (a few KB) while the rows live in `decodedPixels`, so hashing
			// rowCount*rowBytes (hundreds of KB) from bytes.data() reads far
			// past the vector and access-violates - the frozen "deadlock"
			// reported on first panel open was exactly this AV. The upload
			// copy loop below already uses `pixels` for the same reason; the
			// DDS path is unaffected because there pixels == bytes.data().
			if (DX12TextureHashUtils::Texture2DTopMipHashFromRows(
					textureDesc,
					pixels + topMip.dataOffset,
					topMip.rowBytes,
					topMip.rowBytes,
					topMip.numRows,
					&textureHash) &&
			    textureHash) {
				DX12MarkStage("tex_hash_cache");
				DX12ObjectLifetimeTrackerUtils::InstallResourceReleaseTrackerIfMissing(texture);
				DX12CacheTextureHash(
					texture,
					textureHash,
					&textureDesc,
					"mod_resource_load");
#if DX12_TIMING_BUILD
				DX12MarkStage("tex_hash_cached");
				DX12_LOG_FLUSH("DX12TextureUpload",
					"stage=tail_hash_cached,resource=%S", resource->name.c_str());
#endif
			}
		}
		DX12_LOG("DX12DrawSrvReplacement",
			"stage=dds_loaded,resource=%S,path=%S,width=%u,height=%u,mips=%u,format=%u,uploadBytes=%llu",
			resource->name.c_str(), path.c_str(), info.width, info.height,
			info.mipLevels, static_cast<UINT>(info.format),
			static_cast<unsigned long long>(uploadBytes));
		return true;
	}

	static DX12LoadedResource *EnsureResidentTexture(ID3D12Device *device, const std::wstring &name, bool allowBuffer = false,
		std::shared_ptr<const DX12TextureView> *view = nullptr);

	static DX12LoadedResource *EnsureLoadedDrawTextureSrv(
		ID3D12Device *device,
		ID3D12GraphicsCommandList *commandList,
		const std::wstring &name, bool resolved = false, std::shared_ptr<const DX12TextureView> *view = nullptr,
		std::wstring *selectedName = nullptr)
	{
		if (!device || !commandList || name.empty())
			return nullptr;
		// "ref X" binding values keep the DX11 prefix into the runtime name;
		// strip it so alias resolution and the loaded-resource lookup see X.
		// Resource alias resolution (phase 3): names assigned through
		// "ResourceX = ref ResourceY" map to their final target before
		// loading. The gate keeps this at one relaxed load when the loaded
		// mods register no aliases.
		std::wstring resolvedName =
			Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(name);
		if (!resolved && gResourceAliases.HasAny())
			resolvedName = gResourceAliases.Resolve(resolvedName);
		if (resolvedName.empty())
			return nullptr;
		auto *record = EnsureResidentTexture(device, resolvedName, true, view);
		if (record && selectedName)
			*selectedName = std::move(resolvedName);
		return record;
	}

	static std::shared_ptr<const DX12TextureView> LoadDrawTextureView(ID3D12Device *device,
		ID3D12GraphicsCommandList *list, const std::wstring &name, std::wstring *selectedName = nullptr, bool resolved = false)
	{
		std::shared_ptr<const DX12TextureView> view;
		EnsureLoadedDrawTextureSrv(device, list, name, resolved, &view, selectedName);
		return view && view->device == device ? view : nullptr;
	}
};

#pragma once

// GPU readback/copy machinery for resource dumps.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include "Tracking/DX12SubmittedTextureLayouts.h"
#include <d3d11.h>
#include <span>

class DX12ResourceDumpGpuCopy
{
public:
class RetiredCopy
{
public:
	ID3D12Fence *fence = nullptr;
	ID3D12Device *device = nullptr;
	HANDLE eventHandle = nullptr;
	ID3D12GraphicsCommandList *commandList = nullptr;
	ID3D12CommandAllocator *allocator = nullptr;
	std::vector<ID3D12Resource*> sources;
	std::vector<ID3D12Resource*> readbacks;
};

inline static SRWLOCK RetiredCopyLock = SRWLOCK_INIT;
inline static std::vector<RetiredCopy> RetiredCopies;
inline static std::atomic<size_t> RetiredCopyCount{0};

static void ReleaseRetiredCopy(RetiredCopy *copy)
{
	if (!copy)
		return;
	if (copy->eventHandle)
		CloseHandle(copy->eventHandle);
	if (copy->fence)
		copy->fence->Release();
	if (copy->device)
		copy->device->Release();
	if (copy->commandList)
		copy->commandList->Release();
	if (copy->allocator)
		copy->allocator->Release();
	for (ID3D12Resource *source : copy->sources) {
		if (source)
			DX12ReleaseRetainedResource(source);
	}
	for (ID3D12Resource *readback : copy->readbacks) {
		if (readback)
			readback->Release();
	}
	copy->sources.clear();
	copy->readbacks.clear();
	*copy = RetiredCopy();
}

static void DrainRetiredCopies()
{
	if (RetiredCopyCount.load(std::memory_order_acquire) == 0)
		return;
	AcquireSRWLockExclusive(&RetiredCopyLock);
	for (size_t i = 0; i < RetiredCopies.size();) {
		const UINT64 completed = RetiredCopies[i].fence ?
			RetiredCopies[i].fence->GetCompletedValue() : 0;
		const bool deviceRemoved = RetiredCopies[i].device &&
			FAILED(RetiredCopies[i].device->GetDeviceRemovedReason());
		if (completed < 1 && completed != UINT64_MAX && !deviceRemoved) {
			++i;
			continue;
		}
		ReleaseRetiredCopy(&RetiredCopies[i]);
		RetiredCopies[i] = RetiredCopies.back();
		RetiredCopies.pop_back();
	}
	RetiredCopyCount.store(RetiredCopies.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&RetiredCopyLock);
}

static void Retire(RetiredCopy &&copy)
{
	AcquireSRWLockExclusive(&RetiredCopyLock);
	RetiredCopies.push_back(std::move(copy));
	RetiredCopyCount.store(RetiredCopies.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&RetiredCopyLock);
}

static void RetireCopy(
	DumpTask *task,
	ID3D12GraphicsCommandList *commandList,
	ID3D12CommandAllocator *allocator,
	ID3D12Fence *fence,
	HANDLE eventHandle,
	ID3D12Device *device)
{
	RetiredCopy copy;
	copy.fence = fence;
	copy.device = device;
	if (copy.device)
		copy.device->AddRef();
	copy.eventHandle = eventHandle;
	copy.commandList = commandList;
	copy.allocator = allocator;
	if (task) {
		copy.sources.push_back(task->sourceRetained ? task->source : nullptr);
		copy.readbacks.push_back(task->readback);
		if (task->resolveTarget) {
			copy.readbacks.push_back(task->resolveTarget);
			task->resolveTarget = nullptr;
		}
		task->source = nullptr;
		task->sourceRetained = false;
		task->readback = nullptr;
		task->keepReadbackAlive = false;
	}
	Retire(std::move(copy));
}

static void RetireCopyBatch(
	const std::vector<DumpTask*> &tasks,
	ID3D12GraphicsCommandList *commandList,
	ID3D12CommandAllocator *allocator,
	ID3D12Fence *fence,
	HANDLE eventHandle,
	ID3D12Device *device)
{
	RetiredCopy copy;
	copy.fence = fence;
	copy.device = device;
	if (copy.device)
		copy.device->AddRef();
	copy.eventHandle = eventHandle;
	copy.commandList = commandList;
	copy.allocator = allocator;
	copy.sources.reserve(tasks.size());
	copy.readbacks.reserve(tasks.size());
	for (DumpTask *task : tasks) {
		if (!task)
			continue;
		copy.sources.push_back(task->sourceRetained ? task->source : nullptr);
		copy.readbacks.push_back(task->readback);
		if (task->resolveTarget) {
			copy.readbacks.push_back(task->resolveTarget);
			task->resolveTarget = nullptr;
		}
		task->source = nullptr;
		task->sourceRetained = false;
		task->readback = nullptr;
		task->keepReadbackAlive = false;
	}
	Retire(std::move(copy));
}

static DWORD CopyFenceTimeoutMs()
{
	return 2000;
}

static const char *WaitResultName(DWORD waitResult)
{
	switch (waitResult) {
	case WAIT_OBJECT_0:
		return "signaled";
	case WAIT_TIMEOUT:
		return "timeout";
	case WAIT_FAILED:
		return "wait_failed";
	default:
		return "unexpected_wait_result";
	}
}

static bool DeviceRemoved(ID3D12Device *device, HRESULT *hrOut = nullptr)
{
	HRESULT hr = device ? device->GetDeviceRemovedReason() : E_POINTER;
	if (hrOut)
		*hrOut = hr;
	return FAILED(hr);
}

static void WriteResourceBarrier(
	ID3D12GraphicsCommandList *commandList, ID3D12Resource *resource,
	D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
	if (!commandList || !resource || beforeState == afterState)
		return;

	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = beforeState;
	barrier.Transition.StateAfter = afterState;
	commandList->ResourceBarrier(1, &barrier);
}

static bool WaitForFence(
	ID3D12CommandQueue *queue,
	ID3D12Device *device,
	UINT64 ticket,
	DWORD *waitResultOut = nullptr,
	ID3D12Fence **pendingFenceOut = nullptr,
	HANDLE *pendingEventOut = nullptr)
{
	if (pendingFenceOut)
		*pendingFenceOut = nullptr;
	if (pendingEventOut)
		*pendingEventOut = nullptr;
	ID3D12Fence *fence = nullptr;
	HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
	if (FAILED(hr) || !fence)
		return false;

	HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!eventHandle) {
		fence->Release();
		return false;
	}

	DWORD waitResult = WAIT_OBJECT_0;
	DWORD waitError = 0;
	UINT64 completedValue = 0;
	DX12_DIAG_FENCE_VALUE_VAR(completedBeforeSignal, fence);
	DX12_DIAG_QPC(signalBegin);
	hr = queue->Signal(fence, 1);
	const UINT64 completedAfterSignal = fence->GetCompletedValue();
	DX12_PROF_ADD_US("Fence.op", DX12_DIAG_ELAPSED_US(signalBegin));
	if (ticket && SUCCEEDED(hr))
		DX12SubmittedTextureLayouts::RecordDumpFence(queue, ticket, fence);
	if (SUCCEEDED(hr) && completedAfterSignal < 1) {
		DX12_DIAG_QPC(setEventBegin);
		hr = fence->SetEventOnCompletion(1, eventHandle);
		DX12_DIAG_FENCE_VALUE_VAR(completedAfterSetEvent, fence);
		DX12_PROF_ADD_US("Fence.op", DX12_DIAG_ELAPSED_US(setEventBegin));
		if (SUCCEEDED(hr)) {
			DX12_DIAG_QPC(waitBegin);
			waitResult = WaitForSingleObject(eventHandle, CopyFenceTimeoutMs());
			if (waitResult == WAIT_FAILED)
				waitError = GetLastError();
			DX12_PROF_ADD_US("Wait.event", DX12_DIAG_ELAPSED_US(waitBegin));
		}
	}
	DX12_DIAG_QPC(completedBegin);
	completedValue = fence->GetCompletedValue();
	DX12_PROF_ADD_US("Fence.op", DX12_DIAG_ELAPSED_US(completedBegin));

	if (waitResultOut)
		*waitResultOut = waitResult;

	const bool completed = completedValue != UINT64_MAX && completedValue >= 1;
	const bool ok = SUCCEEDED(hr) && waitResult == WAIT_OBJECT_0 && completed;
	if (!ok) {
		HRESULT removedHr = S_OK;
		DeviceRemoved(device, &removedHr);
		DX12FrameAnalysis::LogJsonFunc("ResourceCopyFenceWaitFailed",
			"\"hr\":\"0x%lx\",\"deviceHr\":\"0x%lx\",\"wait\":\"%s\",\"waitResult\":%lu,\"waitError\":%lu,\"completed\":%llu,\"timeoutMs\":%lu",
			hr, removedHr, WaitResultName(waitResult), waitResult, waitError,
			static_cast<unsigned long long>(completedValue),
			CopyFenceTimeoutMs());
	}
	if (ok || !pendingFenceOut || !pendingEventOut) {
		CloseHandle(eventHandle);
		fence->Release();
	} else {
		*pendingFenceOut = fence;
		*pendingEventOut = eventHandle;
	}
	return ok;
}


static void RecordReadbackPayload(ID3D12GraphicsCommandList *list, const DumpTask &task)
{
	if (!task.isTexture) {
		list->CopyBufferRegion(task.readback, 0, task.source, task.sourceOffset, task.copyBytes);
		return;
	}
	ID3D12Resource *copySource = task.source;
	if (task.needsMsaaResolve && task.resolveTarget) {
		for (UINT slice = 0; slice < task.textureLayouts.size(); ++slice)
			list->ResolveSubresource(task.resolveTarget, slice, task.source, slice, task.resolveFormat);
		WriteResourceBarrier(list, task.resolveTarget,
			D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		copySource = task.resolveTarget;
	}
	D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
	source.pResource = copySource;
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	destination.pResource = task.readback;
	destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	for (UINT index = 0; index < task.textureLayouts.size(); ++index) {
		source.SubresourceIndex = index;
		destination.PlacedFootprint = task.textureLayouts[index];
		list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
	}
	if (task.needsMsaaResolve && task.resolveTarget) {
		WriteResourceBarrier(list, task.resolveTarget,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RESOLVE_DEST);
	}
}

static void TransitionEnhancedReadback(ID3D12GraphicsCommandList7 *list, ID3D12Resource *resource,
	D3D12_BARRIER_LAYOUT originalLayout, bool restore, bool resolveSource = false)
{
	const D3D12_BARRIER_SYNC targetSync = resolveSource ? D3D12_BARRIER_SYNC_RESOLVE : D3D12_BARRIER_SYNC_COPY;
	const D3D12_BARRIER_ACCESS targetAccess = resolveSource ? D3D12_BARRIER_ACCESS_RESOLVE_SOURCE : D3D12_BARRIER_ACCESS_COPY_SOURCE;
	const D3D12_BARRIER_LAYOUT targetLayout = resolveSource ? D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE : D3D12_BARRIER_LAYOUT_COPY_SOURCE;
	D3D12_TEXTURE_BARRIER barrier{};
	barrier.pResource = resource;
	barrier.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	// The dedicated ExecuteCommandLists scope only reads this resource. Its first
	// and last barriers enclose every captured view of the same physical texture.
	barrier.SyncBefore = restore ? targetSync : D3D12_BARRIER_SYNC_NONE;
	barrier.SyncAfter = restore ? D3D12_BARRIER_SYNC_NONE : targetSync;
	barrier.AccessBefore = restore ? targetAccess : D3D12_BARRIER_ACCESS_NO_ACCESS;
	barrier.AccessAfter = restore ? D3D12_BARRIER_ACCESS_NO_ACCESS : targetAccess;
	barrier.LayoutBefore = restore ? targetLayout : originalLayout;
	barrier.LayoutAfter = restore ? originalLayout : targetLayout;
	D3D12_BARRIER_GROUP group{};
	group.Type = D3D12_BARRIER_TYPE_TEXTURE;
	group.NumBarriers = 1;
	group.pTextureBarriers = &barrier;
	list->Barrier(1, &group);
}

static bool RecordReadbacks(const DX12SubmittedTextureLayouts::SubmissionScope &submission,
	ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list, std::span<DumpTask *const> tasks, bool &tracked)
{
	using namespace DX12SubmittedTextureLayouts;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> enhanced;
	std::unordered_map<ID3D12Resource *, std::pair<D3D12_BARRIER_LAYOUT, bool>> restore;
	for (DumpTask *task : tasks) {
		if (!task || !task->source || !task->readback)
			return false;
		const D3D12_RESOURCE_STATES copySrcState = task->needsMsaaResolve ?
			D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
		if (task->isTexture) {
			const State state = submission.Lookup(queue, task->source);
			task->enhancedLayout = D3D12_BARRIER_LAYOUT_UNDEFINED;
			if (state.kind == Kind::Unsafe) {
				task->stateKnown = false;
				task->skipNote = "unresolved_texture_layout";
				task->ready = false;
				return false;
			}
			if (state.kind == Kind::Enhanced) {
				tracked = true;
				task->stateKnown = false;
				task->enhancedLayout = state.layout;
				const D3D12_BARRIER_LAYOUT targetLayout = task->needsMsaaResolve ?
					D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE : D3D12_BARRIER_LAYOUT_COPY_SOURCE;
				if (state.layout != targetLayout &&
					restore.emplace(task->source, std::pair{ state.layout, task->needsMsaaResolve }).second) {
					if (!enhanced && FAILED(list->QueryInterface(IID_PPV_ARGS(&enhanced)))) {
						task->skipNote = "enhanced_barriers_unavailable";
						task->ready = false;
						return false;
					}
					TransitionEnhancedReadback(enhanced.Get(), task->source, state.layout, false, task->needsMsaaResolve);
				}
				RecordReadbackPayload(list, *task);
				continue;
			}
			if (state.kind == Kind::Legacy) {
				tracked = true;
				task->sourceState = state.legacy;
				task->stateKnown = true;
				task->needsBarrier = !(state.legacy & copySrcState);
			}
		}
		if (task->needsBarrier)
			WriteResourceBarrier(list, task->source, task->sourceState, copySrcState);
		RecordReadbackPayload(list, *task);
		if (task->needsBarrier)
			WriteResourceBarrier(list, task->source, copySrcState, task->sourceState);
	}
	for (const auto &[resource, entry] : restore)
		TransitionEnhancedReadback(enhanced.Get(), resource, entry.first, true, entry.second);
	return true;
}

static void RecordCopyFailure(std::span<DumpTask *const> tasks, const char *reason, DWORD code)
{
	for (DumpTask *task : tasks) {
		if (task && !task->skipNote)
			task->skipNote = reason;
	}
	const auto *first = tasks.empty() ? nullptr : tasks.front();
	DX12FrameAnalysis::LogJsonFunc("ResourceCopyTaskFailed",
		"\"source\":\"%p\",\"tasks\":%zu,\"code\":\"0x%lx\",\"note\":\"%s\"",
		first ? first->source : nullptr, tasks.size(), code, reason);
}

static HRESULT RecordAndExecuteGuarded(const DX12SubmittedTextureLayouts::SubmissionScope &submission,
	ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list, std::span<DumpTask *const> tasks, bool &started, UINT64 &ticket)
{
	__try {
		bool tracked = false;
		if (!RecordReadbacks(submission, queue, list, tasks, tracked))
			return E_FAIL;
		const HRESULT closed = list->Close();
		if (FAILED(closed)) {
			RecordCopyFailure(tasks, "copy_close_failed", static_cast<DWORD>(closed));
			return closed;
		}
		if (tracked && !submission.PrepareCopy(queue)) {
			RecordCopyFailure(tasks, "frame_readback_fence_unavailable", E_FAIL);
			return E_FAIL;
		}
		ID3D12CommandList *lists[]{list};
		DX12_DIAG_QPC(executeBegin);
		started = true;
		queue->ExecuteCommandLists(1, lists);
		DX12_PROF_ADD_US(tasks.size() == 1 ? "Queue.dump_copy_execute" : "Queue.dump_copy_execute_batch",
			DX12_DIAG_ELAPSED_US(executeBegin));
		if (tracked) {
			const HRESULT handoff = submission.CopySubmitted(queue, &ticket);
			if (FAILED(handoff))
				DX12FrameAnalysis::LogJsonFunc("FrameReadbackFence",
					"\"status\":\"signal_pending\",\"hr\":\"0x%lx\"", handoff);
		}
		return S_OK;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		RecordCopyFailure(tasks, started ? "copy_execute_exception" : "copy_record_exception", GetExceptionCode());
		return E_FAIL;
	}
}

static HRESULT RecordAndExecute(ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list,
	std::span<DumpTask *const> tasks, bool &started, UINT64 &ticket)
{
	DX12SubmittedTextureLayouts::SubmissionScope submission;
	return RecordAndExecuteGuarded(submission, queue, list, tasks, started, ticket);
}

static bool ExecuteCopyTask(
	ID3D12Device *device, ID3D12CommandQueue *queue, DumpTask *task)
{
	if (!device || !queue || !task || !task->ready || !task->readback)
		return false;
	DrainRetiredCopies();
	task->copied = false;

	ID3D12CommandAllocator *allocator = nullptr;
	ID3D12GraphicsCommandList *commandList = nullptr;
	HRESULT hr = S_OK;
	if (DX12ResourceDumpGpuCopy::DeviceRemoved(device, &hr)) {
		task->skipNote = "device_removed";
		DX12FrameAnalysis::LogJsonFunc("ResourceCopySkipped",
			"\"reason\":\"device_removed\",\"hr\":\"0x%lx\"", hr);
		return false;
	}

	hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
	if (SUCCEEDED(hr))
		hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&commandList));
	if (FAILED(hr) || !allocator || !commandList) {
		DX12FrameAnalysis::LogJsonFunc("ResourceCopySetupFailed",
			"\"hr\":\"0x%lx\",\"source\":\"%p\",\"texture\":%u,\"offset\":%llu,\"bytes\":%llu",
			hr, task->source, task->isTexture ? 1 : 0,
			static_cast<unsigned long long>(task->sourceOffset),
			static_cast<unsigned long long>(task->copyBytes));
		if (commandList)
			commandList->Release();
		if (allocator)
			allocator->Release();
		return false;
	}

	bool started = false;
	UINT64 ticket = 0;
	hr = RecordAndExecute(queue, commandList, {&task, 1}, started, ticket);
	if (FAILED(hr) && !started) {
		if (!task->skipNote)
			task->skipNote = "copy_record_failed";
		commandList->Release();
		allocator->Release();
		return false;
	}
	bool queueCompleted = false;
	DWORD waitResult = WAIT_FAILED;
	ID3D12Fence *pendingFence = nullptr;
	HANDLE pendingEvent = nullptr;
	__try {
		queueCompleted = DX12ResourceDumpGpuCopy::WaitForFence(
			queue, device, ticket, &waitResult, &pendingFence, &pendingEvent);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		task->skipNote = "copy_execute_exception";
		DX12FrameAnalysis::LogJsonFunc("ResourceCopyTaskFailed",
			"\"exception\":\"0x%lx\",\"source\":\"%p\",\"texture\":%u,\"offset\":%llu,\"bytes\":%llu,\"state\":\"0x%x\",\"note\":\"copy_execute_exception\"",
			GetExceptionCode(), task->source, task->isTexture ? 1 : 0,
			static_cast<unsigned long long>(task->sourceOffset),
			static_cast<unsigned long long>(task->copyBytes),
			static_cast<UINT>(task->sourceState));
		queueCompleted = false;
	}

	DX12SubmittedTextureLayouts::RetireCopies(queue, queueCompleted ? ticket : 0);
	if (!queueCompleted || FAILED(hr)) {
		HRESULT removedHr = S_OK;
		const bool deviceRemoved = DX12ResourceDumpGpuCopy::DeviceRemoved(device, &removedHr);
		if (deviceRemoved)
			task->skipNote = "device_removed";
		else if (!task->skipNote && waitResult == WAIT_TIMEOUT)
			task->skipNote = "copy_wait_timeout";
		else if (!task->skipNote)
			task->skipNote = "copy_execute_failed";
		DX12FrameAnalysis::LogJsonFunc("ResourceCopyTaskFailed",
			"\"source\":\"%p\",\"taskSource\":\"%s\",\"bind\":\"%s\",\"texture\":%u,\"width\":%llu,\"height\":%u,\"depthOrArray\":%u,\"mips\":%u,\"format\":%u,\"offset\":%llu,\"bytes\":%llu,\"state\":\"0x%x\",\"stateKnown\":%u,\"stateTrackedByBarrier\":%u,\"note\":\"%s\",\"deviceHr\":\"0x%lx\",\"wait\":\"%s\"",
			task->source,
			DX12ResourceDumpCore::DumpTaskSourceName(task->sourceKind),
			task->binding.bindSpace.c_str(),
			task->isTexture ? 1 : 0,
			static_cast<unsigned long long>(task->desc.Width),
			static_cast<UINT>(task->desc.Height),
			static_cast<UINT>(task->desc.DepthOrArraySize),
			static_cast<UINT>(task->desc.MipLevels),
			static_cast<UINT>(task->desc.Format),
			static_cast<unsigned long long>(task->sourceOffset),
			static_cast<unsigned long long>(task->copyBytes),
			static_cast<UINT>(task->sourceState),
			task->stateKnown ? 1 : 0,
			task->binding.descriptor.stateTrackedByBarrier ? 1 : 0,
			task->skipNote ? task->skipNote : "copy_execute_failed",
			removedHr,
			WaitResultName(waitResult));
		if (queueCompleted || deviceRemoved) {
			if (pendingEvent)
				CloseHandle(pendingEvent);
			if (pendingFence)
				pendingFence->Release();
			commandList->Release();
			allocator->Release();
		} else {
			ID3D12Resource *retiredSource = task->source;
			RetireCopy(
				task, commandList, allocator, pendingFence, pendingEvent, device);
			DX12FrameAnalysis::LogJsonFunc("ResourceCopyObjectsRetained",
				"\"reason\":\"gpu_work_not_completed\",\"source\":\"%p\",\"bytes\":%llu",
				retiredSource, static_cast<unsigned long long>(task->copyBytes));
		}
		return false;
	}

	commandList->Release();
	allocator->Release();
	task->copied = true;
	task->skipNote = nullptr;
	return true;
}

static bool TryExecuteCopyBatch(
	ID3D12Device *device,
	ID3D12CommandQueue *queue,
	const std::vector<DumpTask*> &eligibleTasks,
	bool *readbackOkOut,
	bool *batchAbortedOut,
	size_t *copiedOut)
{
	if (readbackOkOut)
		*readbackOkOut = true;
	if (batchAbortedOut)
		*batchAbortedOut = false;
	if (copiedOut)
		*copiedOut = 0;
	if (!device || !queue || eligibleTasks.size() <= 1)
		return false;

	DrainRetiredCopies();

	ID3D12CommandAllocator *allocator = nullptr;
	ID3D12GraphicsCommandList *commandList = nullptr;
	HRESULT hr = S_OK;
	if (!DX12ResourceDumpGpuCopy::DeviceRemoved(device, &hr)) {
		hr = device->CreateCommandAllocator(
			D3D12_COMMAND_LIST_TYPE_DIRECT,
			IID_PPV_ARGS(&allocator));
		if (SUCCEEDED(hr)) {
			hr = device->CreateCommandList(
				0,
				D3D12_COMMAND_LIST_TYPE_DIRECT,
				allocator,
				nullptr,
				IID_PPV_ARGS(&commandList));
		}
	}

	if (FAILED(hr) || !allocator || !commandList) {
		if (commandList)
			commandList->Release();
		if (allocator)
			allocator->Release();
		return false;
	}

	bool started = false;
	UINT64 ticket = 0;
	hr = RecordAndExecute(queue, commandList, eligibleTasks, started, ticket);
	if (FAILED(hr) && !started) {
		commandList->Release();
		allocator->Release();
		return false;
	}

	DWORD waitResult = WAIT_FAILED;
	ID3D12Fence *pendingFence = nullptr;
	HANDLE pendingEvent = nullptr;
	bool queueCompleted = false;
	__try {
		queueCompleted = DX12ResourceDumpGpuCopy::WaitForFence(
			queue, device, ticket, &waitResult, &pendingFence, &pendingEvent);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		queueCompleted = false;
	}

	DX12SubmittedTextureLayouts::RetireCopies(queue, queueCompleted ? ticket : 0);
	if (queueCompleted && SUCCEEDED(hr)) {
		commandList->Release();
		allocator->Release();
		for (DumpTask *task : eligibleTasks) {
			task->copied = true;
			task->skipNote = nullptr;
		}
		if (copiedOut)
			*copiedOut = eligibleTasks.size();
		DX12FrameAnalysis::LogJsonFunc(
			"ResourceCopyResultDetail",
			"\"mode\":\"batched\",\"eligible\":%zu,\"copied\":%zu,\"failed\":0",
			eligibleTasks.size(),
			eligibleTasks.size());
		return true;
	}

	HRESULT removedHr = S_OK;
	const bool deviceRemoved =
		DX12ResourceDumpGpuCopy::DeviceRemoved(device, &removedHr);
	const bool timedOut = waitResult == WAIT_TIMEOUT;
	const char *failureNote = deviceRemoved ?
		"copy_aborted_device_removed" :
		(timedOut ? "copy_aborted_wait_timeout" : "copy_execute_failed");
	for (DumpTask *task : eligibleTasks) {
		if (!task->skipNote)
			task->skipNote = failureNote;
	}
	if (readbackOkOut)
		*readbackOkOut = false;
	if (batchAbortedOut)
		*batchAbortedOut = deviceRemoved || timedOut;

	if (queueCompleted || deviceRemoved) {
		if (pendingEvent)
			CloseHandle(pendingEvent);
		if (pendingFence)
			pendingFence->Release();
		commandList->Release();
		allocator->Release();
	} else {
		RetireCopyBatch(
			eligibleTasks,
			commandList,
			allocator,
			pendingFence,
			pendingEvent,
			device);
		DX12FrameAnalysis::LogJsonFunc(
			"ResourceCopyObjectsRetained",
			"\"reason\":\"gpu_work_not_completed\",\"tasks\":%zu,\"mode\":\"batched\"",
			eligibleTasks.size());
	}

	DX12FrameAnalysis::LogJsonFunc(
		"ResourceCopyResultDetail",
		"\"mode\":\"batched\",\"eligible\":%zu,\"copied\":0,\"failed\":%zu",
		eligibleTasks.size(),
		eligibleTasks.size());
	return true;
}

static size_t ExecuteReadbackCopyTasks(
	ID3D12Device *device, ID3D12CommandQueue *queue, std::vector<DumpTask> *tasks,
	bool *readbackOkOut, bool *batchAbortedOut)
{
	if (readbackOkOut)
		*readbackOkOut = true;
	if (batchAbortedOut)
		*batchAbortedOut = false;
	if (!tasks)
		return 0;

	std::vector<DumpTask*> eligibleTasks;
	eligibleTasks.reserve(tasks->size());
	for (DumpTask &task : *tasks) {
		if (!task.directMap && task.ready && task.readback) {
			task.copied = false;
			eligibleTasks.push_back(&task);
		}
	}
	if (eligibleTasks.empty())
		return DX12ResourceDumpPrepare::CountCopiedTasks(*tasks);

	size_t batchCopied = 0;
	if (TryExecuteCopyBatch(
			device,
			queue,
			eligibleTasks,
			readbackOkOut,
			batchAbortedOut,
			&batchCopied)) {
		return batchCopied;
	}

	size_t eligible = 0;
	size_t copied = 0;
	for (size_t i = 0; i < tasks->size(); ++i) {
		DumpTask &task = (*tasks)[i];
		if (task.directMap || !task.ready || !task.readback)
			continue;
		eligible++;
		if (DX12ResourceDumpGpuCopy::ExecuteCopyTask(device, queue, &task)) {
			copied++;
			continue;
		}

		HRESULT removedHr = S_OK;
		const bool deviceRemoved = DX12ResourceDumpGpuCopy::DeviceRemoved(device, &removedHr);
		const bool timedOut = task.skipNote && !strcmp(task.skipNote, "copy_wait_timeout");
		if (deviceRemoved || timedOut) {
			const char *abortNote = deviceRemoved ?
				"copy_aborted_device_removed" : "copy_aborted_wait_timeout";
			for (size_t j = i + 1; j < tasks->size(); ++j) {
				DumpTask &pending = (*tasks)[j];
				if (!pending.directMap && pending.ready && pending.readback)
					pending.skipNote = abortNote;
			}
			if (batchAbortedOut)
				*batchAbortedOut = true;
			DX12FrameAnalysis::LogJsonFunc("ResourceCopyBatchAborted",
				"\"reason\":\"%s\",\"deviceHr\":\"0x%lx\",\"copied\":%zu,\"eligibleSeen\":%zu,\"tasks\":%zu",
				abortNote, removedHr, copied, eligible, tasks->size());
			break;
		}
	}

	if (eligible == 0)
		return DX12ResourceDumpPrepare::CountCopiedTasks(*tasks);

	if (readbackOkOut)
		*readbackOkOut = eligible == copied;
	DX12FrameAnalysis::LogJsonFunc("ResourceCopyResultDetail",
		"\"mode\":\"per_resource\",\"eligible\":%zu,\"copied\":%zu,\"failed\":%zu",
		eligible, copied, eligible >= copied ? eligible - copied : 0);
	return DX12ResourceDumpPrepare::CountCopiedTasks(*tasks);
}


};



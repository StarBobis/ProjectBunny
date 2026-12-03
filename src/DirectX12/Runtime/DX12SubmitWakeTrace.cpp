#include "DX12Presentation.h"
#include "Runtime/DX12SubmitWakeTrace.h"

#if DX12_TIMING_BUILD
#include <MinHook.h>
#include <array>
#include <cwchar>
#include <memory>
#include <mutex>
#include <tlhelp32.h>
#include <winternl.h>
#endif

namespace DX12SubmitWakeTrace
{
#if DX12_TIMING_BUILD
std::atomic<unsigned> Active{0};
std::atomic<unsigned> CpuTraceId{0};
std::atomic<unsigned> DescriptorTraceId{0};

namespace
{
constexpr size_t Capacity = 4096;
constexpr size_t PageSize = 12;
constexpr size_t StageCount = static_cast<size_t>(CpuStage::Count);
constexpr auto StageNames = std::to_array<const char *>({
	"CopyDescriptors.Original", "CopyDescriptors.Record", "CopyDescriptorsSimple.Original",
	"CopyDescriptorsSimple.Record", "CreateConstantBufferView.Record", "ResourceBarrier.unwrap",
	"ResourceBarrier.capture", "ResourceBarrier.forward", "EnhancedBarrier", "SetPipelineState",
	"CopyBufferRegion", "CopyTextureRegion", "CopyResource", "ResetCommandList", "CloseCommandList",
	"Draw", "Dispatch", "RootSignature", "RootDescriptorTable", "RootValues", "SetDescriptorHeaps",
	"InputAssembler", "OutputMerger", "Rasterizer", "ExecuteIndirect", "ExecuteBundle",
	"CopyDetail.Sample", "CopyDetail.HeapResolve", "CopyDetail.MirrorSetup", "CopyDetail.MirrorDriver",
	"CopyDetail.VersionProbe", "CopyDetail.SlotStore", "CopyDetail.Publish", "CopyDetail.Fallback", "CopyDetail.Commit",
	"CbvDetail.Sample", "CbvDetail.HeapResolve", "CbvDetail.Hash", "CbvDetail.VersionProbe", "CbvDetail.Store", "CbvDetail.Mirror",
	"Draw.IndexBindingPassthrough", "CopyDescriptors.NativePalette", "CopyDescriptorsSimple.NativePalette"
});
static_assert(StageNames.size() == StageCount);

struct CpuStageSample
{
	LONGLONG ticks = 0;
	unsigned calls = 0;
};

using CpuStages = std::array<CpuStageSample, StageCount>;

struct CpuInterval
{
	unsigned traceId = 0;
	bool insideStage = false;
	bool sampledWorker = false;
	CpuStages stages{};
};

thread_local CpuInterval cpuInterval;
std::atomic<DWORD> sampledThread{0};
std::atomic<CpuStage> sampledStage{CpuStage::Count};

struct WorkerSample
{
	LONGLONG timestamp;
	LONGLONG suspendTicks;
	ULONG64 threadCycles;
	void *instruction;
	CpuStage stage;
};

struct WorkerJob
{
	HANDLE thread;
	HMODULE module;
	unsigned traceId;
	ULONGLONG deadline;
};

struct Event
{
	Ticket ticket;
	Operation operation;
	LONGLONG end;
	DWORD thread;
	const void *object;
	DWORD result;
	const void *related;
	UINT64 value;
	UINT64 threadCpuUs = 0;
	unsigned queueType = 0; // Zero is absent. D3D12 enum values are stored plus one.
	CpuStages cpuStages{};
	std::array<void *, 12> stack{};
	USHORT frames = 0;
};

std::mutex lock;
std::array<Event, Capacity> events{};
std::array<WorkerSample, 2048> workerSamples{};
size_t workerSampleCount = 0;
size_t eventCount = 0;
unsigned lastId = 0;
ULONGLONG deadline = 0;
const char *state = "idle";
std::atomic<DWORD> waitThread{0};
std::atomic<HANDLE> waitHandle{nullptr};
std::atomic<DWORD> handoffThread{0};
std::atomic<HANDLE> handoffHandle{nullptr};
thread_local bool insideTrackedWait = false;
std::wstring objectType;

using SetEventFn = BOOL(WINAPI *)(HANDLE);
using ReleaseSemaphoreFn = BOOL(WINAPI *)(HANDLE, LONG, LPLONG);
SetEventFn originalSetEvent = nullptr;
ReleaseSemaphoreFn originalReleaseSemaphore = nullptr;
std::once_flag installFlag;
std::atomic<bool> signalHooksInitialized{false};
MH_STATUS setEventInstall = MH_ERROR_NOT_INITIALIZED;
MH_STATUS releaseSemaphoreInstall = MH_ERROR_NOT_INITIALIZED;

Ticket BeginSignal(HANDLE handle)
{
	if (!handle || !Active.load(std::memory_order_relaxed) ||
		(handle != waitHandle.load(std::memory_order_acquire) &&
		 handle != handoffHandle.load(std::memory_order_acquire)))
		return {};
	const Ticket ticket = Begin();
	return handle == waitHandle.load(std::memory_order_acquire) ||
		handle == handoffHandle.load(std::memory_order_acquire) ? ticket : Ticket{};
}

BOOL WINAPI SetEventHook(HANDLE handle)
{
	const Ticket ticket = BeginSignal(handle);
	const BOOL result = originalSetEvent(handle);
	if (ticket.traceId) {
		const DWORD error = GetLastError();
		End(ticket, Operation::SetEvent, handle, result != FALSE);
		SetLastError(error);
	}
	return result;
}

BOOL WINAPI ReleaseSemaphoreHook(HANDLE handle, LONG count, LPLONG previous)
{
	const Ticket ticket = BeginSignal(handle);
	const BOOL result = originalReleaseSemaphore(handle, count, previous);
	if (ticket.traceId) {
		const DWORD error = GetLastError();
		End(ticket, Operation::ReleaseSemaphore, handle, result != FALSE, nullptr,
			static_cast<UINT64>(count));
		SetLastError(error);
	}
	return result;
}

MH_STATUS InstallSignalHook(HMODULE module, const char *name, void *hook, void **original)
{
	auto *target = reinterpret_cast<void *>(GetProcAddress(module, name));
	if (!target)
		return MH_ERROR_FUNCTION_NOT_FOUND;
	MH_STATUS status = MH_CreateHook(target, hook, original);
	if (status == MH_OK) {
		status = MH_EnableHook(target);
		if (status != MH_OK)
			MH_RemoveHook(target);
	}
	return status;
}

void InstallSignalHooks()
{
	const MH_STATUS initialized = MH_Initialize();
	if (initialized != MH_OK) {
		setEventInstall = releaseSemaphoreInstall = initialized;
		return;
	}
	signalHooksInitialized.store(true, std::memory_order_release);
	// These exports contain RIP-relative calls. Use MinHook's x64 relocation
	// for those instructions, including calls reached via kernel32 forwarders.
	HMODULE kernelBase = GetModuleHandleW(L"KernelBase.dll");
	setEventInstall = InstallSignalHook(kernelBase, "SetEvent", reinterpret_cast<void *>(SetEventHook),
		reinterpret_cast<void **>(&originalSetEvent));
	releaseSemaphoreInstall = InstallSignalHook(kernelBase, "ReleaseSemaphore", reinterpret_cast<void *>(ReleaseSemaphoreHook),
		reinterpret_cast<void **>(&originalReleaseSemaphore));
}

std::wstring ThreadName(DWORD id)
{
	HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
	if (!thread)
		return {};
	PWSTR name = nullptr;
	const HRESULT hr = GetThreadDescription(thread, &name);
	CloseHandle(thread);
	std::wstring result;
	if (SUCCEEDED(hr) && name)
		result = name;
	LocalFree(name);
	return result;
}

DWORD FindThread(std::wstring_view name)
{
	if (!name.empty() && name.front() == L'#') {
		const std::wstring idText(name.substr(1));
		if (idText.empty() || idText.find_first_not_of(L"0123456789") != std::wstring::npos)
			return 0;
		const auto candidate = std::wcstoull(idText.c_str(), nullptr, 10);
		if (!candidate || candidate > MAXDWORD)
			return 0;
		const auto id = static_cast<DWORD>(candidate);
		HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
		if (!thread)
			return 0;
		const bool owned = GetProcessIdOfThread(thread) == GetCurrentProcessId();
		CloseHandle(thread);
		return owned ? id : 0;
	}
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (snapshot == INVALID_HANDLE_VALUE)
		return 0;
	const DWORD process = GetCurrentProcessId();
	DWORD id = 0;
	THREADENTRY32 entry{};
	entry.dwSize = sizeof(entry);
	for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
		if (entry.th32OwnerProcessID == process && name == ThreadName(entry.th32ThreadID)) {
			id = entry.th32ThreadID;
			break;
		}
	}
	CloseHandle(snapshot);
	return id;
}

DWORD WINAPI SampleWorker(void *data)
{
	std::unique_ptr<WorkerJob> job(static_cast<WorkerJob *>(data));
	const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
		TIMER_MODIFY_STATE | SYNCHRONIZE);
	ULONG64 previousCycles = 0;
	QueryThreadCycleTime(job->thread, &previousCycles);
	for (unsigned sample = 0; Active.load(std::memory_order_acquire) == job->traceId; ++sample) {
		const DWORD interval = 3 + sample % 4;
		LARGE_INTEGER due;
		due.QuadPart = -10000LL * interval;
		if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
			WaitForSingleObject(timer, INFINITE);
		else
			Sleep(interval);
		if (Active.load(std::memory_order_acquire) != job->traceId || GetTickCount64() >= job->deadline)
			break;
		ULONG64 cycles = 0;
		if (!QueryThreadCycleTime(job->thread, &cycles))
			break;
		CONTEXT context{};
		context.ContextFlags = CONTEXT_CONTROL;
		LARGE_INTEGER before, after;
		QueryPerformanceCounter(&before);
		const DWORD suspended = SuspendThread(job->thread);
		if (suspended == MAXDWORD)
			break;
		// Resume before taking a lock, allocating, or resolving symbols.
		const BOOL valid = !suspended && GetThreadContext(job->thread, &context);
		const CpuStage stage = sampledStage.load(std::memory_order_relaxed);
		ResumeThread(job->thread);
		QueryPerformanceCounter(&after);
		const ULONG64 delta = cycles - previousCycles;
		previousCycles = cycles;
		if (!valid)
			continue;
#if defined(_M_X64)
		void *instruction = reinterpret_cast<void *>(context.Rip);
#elif defined(_M_ARM64)
		void *instruction = reinterpret_cast<void *>(context.Pc);
#else
		void *instruction = reinterpret_cast<void *>(context.Eip);
#endif
		std::lock_guard guard(lock);
		if (Active.load(std::memory_order_relaxed) != job->traceId || workerSampleCount == workerSamples.size())
			break;
		workerSamples[workerSampleCount++] = {before.QuadPart, after.QuadPart - before.QuadPart, delta, instruction, stage};
	}
	if (timer)
		CloseHandle(timer);
	CloseHandle(job->thread);
	const HMODULE module = job->module;
	job.reset();
	FreeLibraryAndExitThread(module, 0);
}

bool StartWorkerSampling(DWORD tid, unsigned traceId, ULONGLONG deadline)
{
	HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
	if (!thread)
		return false;
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(SampleWorker), &module)) {
		CloseHandle(thread);
		return false;
	}
	auto *job = new (std::nothrow) WorkerJob{thread, module, traceId, deadline};
	HANDLE sampler = job ? CreateThread(nullptr, 0, SampleWorker, job, 0, nullptr) : nullptr;
	if (!sampler) {
		delete job;
		CloseHandle(thread);
		FreeLibrary(module);
		return false;
	}
	CloseHandle(sampler);
	return true;
}

std::wstring ObjectType(HANDLE handle)
{
	using QueryObject = NTSTATUS(NTAPI *)(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
	auto *query = reinterpret_cast<QueryObject>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
	alignas(UNICODE_STRING) std::array<unsigned char, 1024> data{};
	if (!query || query(handle, static_cast<OBJECT_INFORMATION_CLASS>(2), data.data(),
		static_cast<ULONG>(data.size()), nullptr) < 0)
		return {};
	const auto &name = *reinterpret_cast<const UNICODE_STRING *>(data.data());
	return std::wstring(name.Buffer, name.Length / sizeof(wchar_t));
}

UINT64 ThreadCpuUs()
{
	FILETIME creation{}, exit{}, kernel{}, user{};
	if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
		return 0;
	const UINT64 kernelTicks = (static_cast<UINT64>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
	const UINT64 userTicks = (static_cast<UINT64>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
	return (kernelTicks + userTicks) / 10;
}

void StopLocked(const char *reason)
{
	DescriptorTraceId.store(0, std::memory_order_relaxed);
	CpuTraceId.store(0, std::memory_order_relaxed);
	Active.store(0, std::memory_order_release);
	state = reason;
}

void CheckDeadlineLocked()
{
	if (Active.load(std::memory_order_relaxed) && GetTickCount64() >= deadline)
		StopLocked("complete");
}

std::string StatusLocked()
{
	LARGE_INTEGER frequency{};
	QueryPerformanceFrequency(&frequency);
	return "{\"trace_id\":" + std::to_string(lastId) + ",\"state\":" + DX12Mcp::Quote(state) +
		",\"thread\":" + std::to_string(waitThread.load(std::memory_order_relaxed)) +
		",\"handoff_thread\":" + std::to_string(handoffThread.load(std::memory_order_relaxed)) +
		",\"handle\":" + DX12Mcp::Pointer(waitHandle.load(std::memory_order_relaxed)) +
		",\"object_type\":" + DX12Mcp::Quote(objectType) + ",\"events\":" + std::to_string(eventCount) +
		",\"worker_samples\":" + std::to_string(workerSampleCount) + ",\"sampled_thread\":" +
		std::to_string(sampledThread.load(std::memory_order_relaxed)) +
		",\"qpc_frequency\":" + std::to_string(frequency.QuadPart) +
		",\"SetEvent_install_result\":" + std::to_string(setEventInstall) +
		",\"ReleaseSemaphore_install_result\":" + std::to_string(releaseSemaphoreInstall) + "}";
}

const char *Name(Operation operation)
{
	switch (operation) {
	case Operation::Wait: return "WaitForSingleObject";
	case Operation::WaitEx: return "WaitForSingleObjectEx";
	case Operation::SetEvent: return "SetEvent";
	case Operation::ReleaseSemaphore: return "ReleaseSemaphore";
	case Operation::Submit: return "ExecuteCommandLists";
	case Operation::QueueSignal: return "ID3D12CommandQueue::Signal";
	case Operation::QueueWait: return "ID3D12CommandQueue::Wait";
	case Operation::PostPresent: return "post_present";
	case Operation::FenceEvent: return "ID3D12Fence::SetEventOnCompletion";
	}
	return "unknown";
}

std::string StackFrame(void *address)
{
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(address), &module))
		return "{\"address\":" + DX12Mcp::Pointer(address) + "}";
	wchar_t path[MAX_PATH]{};
	GetModuleFileNameW(module, path, ARRAYSIZE(path));
	std::wstring_view name(path);
	name.remove_prefix(name.find_last_of(L"\\/") + 1);
	return "{\"module\":" + DX12Mcp::Quote(name) + ",\"rva\":" +
		std::to_string(reinterpret_cast<UINT_PTR>(address) - reinterpret_cast<UINT_PTR>(module)) + "}";
}

std::string Describe(const Event &event)
{
	std::string result = "{\"call\":" + DX12Mcp::Quote(Name(event.operation)) +
		",\"begin_qpc\":" + std::to_string(event.ticket.begin) + ",\"end_qpc\":" + std::to_string(event.end) +
		",\"thread\":" + std::to_string(event.thread) + ",\"thread_name\":" + DX12Mcp::Quote(ThreadName(event.thread)) +
		",\"object\":" + DX12Mcp::Pointer(event.object) + ",\"result\":" + std::to_string(event.result) +
		",\"related\":" + DX12Mcp::Pointer(event.related) + ",\"value\":" + std::to_string(event.value);
	if (event.operation == Operation::Submit || event.threadCpuUs)
		result += ",\"thread_cpu_us\":" + std::to_string(event.threadCpuUs);
	if (event.queueType)
		result += ",\"queue_type\":" + std::to_string(event.queueType - 1);
	bool hasStages = false;
	for (size_t i = 0; i < event.cpuStages.size(); ++i) {
		const auto &sample = event.cpuStages[i];
		if (!sample.calls)
			continue;
		result += hasStages ? "," : ",\"cpu_stages\":[";
		hasStages = true;
		result += "{\"stage\":" + DX12Mcp::Quote(StageNames[i]) + ",\"calls\":" +
			std::to_string(sample.calls) + ",\"ticks\":" + std::to_string(sample.ticks) + "}";
	}
	if (hasStages)
		result += ']';
	result += ",\"stack\":[";
	for (USHORT i = 0; i < event.frames; ++i) {
		if (i)
			result += ',';
		result += StackFrame(event.stack[i]);
	}
	return result + "]}";
}
}

Ticket TrackWait(HANDLE handle)
{
	const unsigned traceId = Active.load(std::memory_order_acquire);
	if (!traceId || insideTrackedWait)
		return {};
	const DWORD thread = GetCurrentThreadId();
	const bool primary = thread == waitThread.load(std::memory_order_relaxed);
	if (!primary && thread != handoffThread.load(std::memory_order_relaxed))
		return {};
	insideTrackedWait = true;
	const DWORD error = GetLastError();
	auto &slot = primary ? waitHandle : handoffHandle;
	if (handle != slot.load(std::memory_order_relaxed)) {
		std::lock_guard guard(lock);
		if (traceId == Active.load(std::memory_order_relaxed)) {
			if (primary)
				objectType = ObjectType(handle);
			slot.store(handle, std::memory_order_release);
		}
	}
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	SetLastError(error);
	return {traceId, now.QuadPart};
}

Ticket BeginFenceEvent()
{
	return handoffThread.load(std::memory_order_relaxed) ? Begin() : Ticket{};
}

Ticket BeginCpuStage(unsigned traceId, CpuStage stage)
{
	if (cpuInterval.insideStage) {
		// This is a classification of the enclosing Draw, so count it only.
		// The outer scope already owns its time and worker sample attribution.
		if (stage == CpuStage::BoundIndexPassthrough && cpuInterval.traceId == traceId)
			++cpuInterval.stages[static_cast<size_t>(stage)].calls;
		return {};
	}
	if (cpuInterval.traceId != traceId) {
		cpuInterval.traceId = traceId;
		cpuInterval.stages = {};
		const DWORD worker = sampledThread.load(std::memory_order_relaxed);
		cpuInterval.sampledWorker = worker && worker == GetCurrentThreadId();
	}
	cpuInterval.insideStage = true;
	if (cpuInterval.sampledWorker)
		sampledStage.store(stage, std::memory_order_relaxed);
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return {traceId, now.QuadPart};
}

void EndCpuStage(Ticket ticket, CpuStage stage)
{
	cpuInterval.insideStage = false;
	if (CpuTraceId.load(std::memory_order_relaxed) != ticket.traceId)
		return;
	if (cpuInterval.sampledWorker)
		sampledStage.store(CpuStage::Count, std::memory_order_relaxed);
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	auto &sample = cpuInterval.stages[static_cast<size_t>(stage)];
	sample.ticks += now.QuadPart - ticket.begin;
	++sample.calls;
}

Ticket SelectDescriptorSample(unsigned traceId)
{
	// Rotate through the sample points without locking to a power-of-two ring.
	static thread_local unsigned phase = 0;
	phase += 0x9e3779b9u;
	if ((phase >> 25) || cpuInterval.traceId != traceId)
		return {};
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return {traceId, now.QuadPart};
}

void EndDescriptorPart(Ticket ticket, CpuStage stage)
{
	if (DescriptorTraceId.load(std::memory_order_relaxed) != ticket.traceId)
		return;
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	auto &sample = cpuInterval.stages[static_cast<size_t>(stage)];
	sample.ticks += now.QuadPart - ticket.begin;
	++sample.calls;
}

void Record(Ticket ticket, Operation operation, const void *object, DWORD result, const void *related, UINT64 value)
{
	const bool isWait = operation == Operation::Wait || operation == Operation::WaitEx;
	if (isWait)
		insideTrackedWait = false;
	if (ticket.traceId != Active.load(std::memory_order_relaxed))
		return;
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	Event event{ticket, operation, now.QuadPart, GetCurrentThreadId(), object, result, related, value};
	const bool signal = operation == Operation::SetEvent || operation == Operation::ReleaseSemaphore;
	if ((signal || isWait) && handoffThread.load(std::memory_order_relaxed))
		event.threadCpuUs = ThreadCpuUs();
	if (operation == Operation::Submit) {
		event.threadCpuUs = ThreadCpuUs();
		if (cpuInterval.traceId == ticket.traceId) {
			event.cpuStages = cpuInterval.stages;
			cpuInterval.stages = {};
		}
	}
	if (object && (operation == Operation::Submit || operation == Operation::QueueSignal || operation == Operation::QueueWait)) {
		auto *queue = static_cast<ID3D12CommandQueue *>(const_cast<void *>(object));
		event.queueType = 1 + static_cast<unsigned>(queue->GetDesc().Type);
	}
	if (isWait || signal) {
		event.frames = CaptureStackBackTrace(1, static_cast<DWORD>(event.stack.size()), event.stack.data(), nullptr);
	}
	std::lock_guard guard(lock);
	if (ticket.traceId != Active.load(std::memory_order_relaxed))
		return;
	CheckDeadlineLocked();
	if (!Active.load(std::memory_order_relaxed))
		return;
	events[eventCount++] = event;
	if (eventCount == Capacity)
		StopLocked("full");
}

std::string Arm(std::wstring_view threadName, unsigned durationMs, bool cpuStages,
	bool descriptorDetails, std::wstring_view workerName, std::wstring_view handoffThreadName)
{
	if (threadName.empty() || durationMs < 250 || durationMs > 10000)
		return DX12Mcp::Error("Expected a thread name and 250 to 10000 milliseconds.");
	const DWORD thread = FindThread(threadName);
	if (!thread)
		return DX12Mcp::Error("The requested wait thread is unavailable in this process.");
	const DWORD handoff = handoffThreadName.empty() ? 0 : FindThread(handoffThreadName);
	if (!handoffThreadName.empty() && (!handoff || handoff == thread))
		return DX12Mcp::Error("Expected a different handoff thread in this process.");
	const DWORD worker = workerName.empty() ? 0 : FindThread(workerName);
	// Sampling runs on its own thread. The target may also be the thread
	// servicing the MCP request, as it is for Unity's graphics worker.
	if (!workerName.empty() && !worker)
		return DX12Mcp::Error("The requested CPU sample thread is unavailable.");
	std::lock_guard guard(lock);
	CheckDeadlineLocked();
	if (Active.load(std::memory_order_relaxed))
		return DX12Mcp::Error("A submit wake trace is already running.");
	std::call_once(installFlag, InstallSignalHooks);
	if (setEventInstall != MH_OK && releaseSemaphoreInstall != MH_OK)
		return DX12Mcp::Error("Both signal hooks failed to install.");
	waitThread.store(thread, std::memory_order_relaxed);
	waitHandle.store(nullptr, std::memory_order_relaxed);
	handoffThread.store(handoff, std::memory_order_relaxed);
	handoffHandle.store(nullptr, std::memory_order_relaxed);
	objectType.clear();
	eventCount = 0;
	workerSampleCount = 0;
	sampledThread.store(worker, std::memory_order_relaxed);
	sampledStage.store(CpuStage::Count, std::memory_order_relaxed);
	if (++lastId == 0)
		++lastId;
	deadline = GetTickCount64() + durationMs;
	state = "running";
	Active.store(lastId, std::memory_order_release);
	if (cpuStages || descriptorDetails || worker)
		CpuTraceId.store(lastId, std::memory_order_release);
	if (descriptorDetails)
		DescriptorTraceId.store(lastId, std::memory_order_release);
	if (worker && !StartWorkerSampling(worker, lastId, deadline)) {
		StopLocked("failed");
		return DX12Mcp::Error("Failed to start CPU worker sampling.");
	}
	return StatusLocked();
}

std::string Status(bool stop)
{
	std::lock_guard guard(lock);
	CheckDeadlineLocked();
	if (stop && Active.load(std::memory_order_relaxed))
		StopLocked("stopped");
	return StatusLocked();
}

std::string Read(unsigned traceId, unsigned offset)
{
	std::array<Event, PageSize> page;
	size_t count;
	size_t total;
	{
		std::lock_guard guard(lock);
		CheckDeadlineLocked();
		if (!traceId || traceId != lastId || offset > eventCount)
			return DX12Mcp::Error("Unknown trace ID or invalid offset.");
		if (Active.load(std::memory_order_relaxed))
			return DX12Mcp::Error("Wait for the trace to finish before reading events.");
		total = eventCount;
		count = (std::min)(PageSize, total - offset);
		std::copy_n(events.begin() + offset, count, page.begin());
	}
	std::string result = "{\"next_offset\":" + std::to_string(offset + count) +
		",\"total\":" + std::to_string(total) + ",\"events\":[";
	for (size_t i = 0; i < count; ++i) {
		if (i)
			result += ',';
		result += Describe(page[i]);
	}
	return result + "]}";
}

std::string ReadWorkerSamples(unsigned traceId, unsigned offset)
{
	std::array<WorkerSample, 64> page;
	size_t count, total;
	{
		std::lock_guard guard(lock);
		CheckDeadlineLocked();
		if (!traceId || traceId != lastId || offset > workerSampleCount)
			return DX12Mcp::Error("Unknown trace ID or invalid sample offset.");
		if (Active.load(std::memory_order_relaxed))
			return DX12Mcp::Error("Wait for the trace to finish before reading samples.");
		total = workerSampleCount;
		count = (std::min)(page.size(), total - offset);
		std::copy_n(workerSamples.begin() + offset, count, page.begin());
	}
	std::string result = "{\"next_offset\":" + std::to_string(offset + count) +
		",\"total\":" + std::to_string(total) + ",\"samples\":[";
	for (size_t i = 0; i < count; ++i) {
		const auto &sample = page[i];
		if (i)
			result += ',';
		const char *stage = sample.stage == CpuStage::Count ? "outside_instrumented_calls" :
			StageNames[static_cast<size_t>(sample.stage)];
		result += "{\"qpc\":" + std::to_string(sample.timestamp) +
			",\"suspend_ticks\":" + std::to_string(sample.suspendTicks) +
			",\"cycles_since_previous\":" + std::to_string(sample.threadCycles) +
			",\"stage\":" + DX12Mcp::Quote(stage) + ",\"instruction\":" + StackFrame(sample.instruction) + "}";
	}
	return result + "]}";
}

void Shutdown()
{
	DescriptorTraceId.store(0, std::memory_order_relaxed);
	CpuTraceId.store(0, std::memory_order_relaxed);
	Active.store(0, std::memory_order_release);
	if (signalHooksInitialized.exchange(false, std::memory_order_acq_rel))
		MH_Uninitialize();
}
#else
std::string Arm(std::wstring_view, unsigned, bool, bool, std::wstring_view, std::wstring_view)
{
	return DX12Mcp::Error("Requires a TIMING build.");
}
std::string Status(bool) { return DX12Mcp::Error("Requires a TIMING build."); }
std::string Read(unsigned, unsigned) { return DX12Mcp::Error("Requires a TIMING build."); }
std::string ReadWorkerSamples(unsigned, unsigned) { return DX12Mcp::Error("Requires a TIMING build."); }
void Shutdown() {}
#endif
}

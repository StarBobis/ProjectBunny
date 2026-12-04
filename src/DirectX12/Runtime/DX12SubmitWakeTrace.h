#pragma once

#include <Windows.h>
#include <atomic>
#include <string>
#include <string_view>

namespace DX12SubmitWakeTrace
{
enum class Operation { Wait, WaitEx, SetEvent, ReleaseSemaphore, Submit, QueueSignal, QueueWait, PostPresent, FenceEvent };

enum class CpuStage {
	DescriptorCopy, DescriptorCopyRecord, DescriptorCopySimple, DescriptorCopySimpleRecord, CbvRecord,
	BarrierUnwrap, BarrierCapture, BarrierForward, EnhancedBarrier, PipelineState,
	CopyBuffer, CopyTexture, CopyResource, Reset, Close, Draw, Dispatch,
	RootSignature, RootTable, RootValues, DescriptorHeaps, InputAssembly,
	OutputMerger, Rasterizer, ExecuteIndirect, ExecuteBundle,
	CopyDetail, CopyHeapResolve, CopyMirrorSetup, CopyMirrorDriver, CopyVersionProbe,
	CopySlotStore, CopyPublish, CopyFallback, CopyCommit,
	CbvDetail, CbvResolve, CbvHash, CbvVersionProbe, CbvStore, CbvMirror, BoundIndexPassthrough,
	PaletteCopy, PaletteCopySimple, Count
};

struct Ticket
{
	unsigned traceId = 0;
	LONGLONG begin = 0;
};

#if defined(DX12_RELEASE_TIMING)
extern std::atomic<unsigned> Active;
extern std::atomic<unsigned> CpuTraceId;
extern std::atomic<unsigned> DescriptorTraceId;
Ticket TrackWait(HANDLE handle);
Ticket BeginFenceEvent();
Ticket BeginCpuStage(unsigned traceId, CpuStage stage);
void EndCpuStage(Ticket ticket, CpuStage stage);
Ticket SelectDescriptorSample(unsigned traceId);
void EndDescriptorPart(Ticket ticket, CpuStage stage);
void Record(Ticket ticket, Operation operation, const void *object, DWORD result,
	const void *related = nullptr, UINT64 value = 0);

inline Ticket Begin()
{
	const unsigned traceId = Active.load(std::memory_order_acquire);
	if (!traceId)
		return {};
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return {traceId, now.QuadPart};
}

inline Ticket BeginWait(HANDLE handle, DWORD timeout)
{
	return timeout && Active.load(std::memory_order_relaxed) ? TrackWait(handle) : Ticket{};
}

inline void End(Ticket ticket, Operation operation, const void *object, DWORD result,
	const void *related = nullptr, UINT64 value = 0)
{
	if (ticket.traceId)
		Record(ticket, operation, object, result, related, value);
}

inline Ticket BeginDescriptorSample()
{
	const unsigned traceId = DescriptorTraceId.load(std::memory_order_relaxed);
	return traceId ? SelectDescriptorSample(traceId) : Ticket{};
}

template<bool Enabled>
class DescriptorPart
{
public:
	DescriptorPart(Ticket sample, CpuStage part, bool whole = false) : sample(sample), part(part)
	{
		if constexpr (Enabled) {
			if (!whole) {
				LARGE_INTEGER now;
				QueryPerformanceCounter(&now);
				this->sample.begin = now.QuadPart;
			}
		}
	}
	~DescriptorPart()
	{
		if constexpr (Enabled)
			EndDescriptorPart(sample, part);
	}
	DescriptorPart(const DescriptorPart &) = delete;
	DescriptorPart &operator=(const DescriptorPart &) = delete;
private:
	Ticket sample;
	CpuStage part;
};

class CpuScope
{
public:
	explicit CpuScope(CpuStage stage) : stage(stage)
	{
		const unsigned traceId = CpuTraceId.load(std::memory_order_relaxed);
		if (traceId)
			ticket = BeginCpuStage(traceId, stage);
	}
	~CpuScope()
	{
		if (ticket.traceId)
			EndCpuStage(ticket, stage);
	}
	CpuScope(const CpuScope &) = delete;
	CpuScope &operator=(const CpuScope &) = delete;
private:
	CpuStage stage;
	Ticket ticket;
};
#else
inline Ticket Begin() { return {}; }
inline Ticket BeginFenceEvent() { return {}; }
inline void End(Ticket, Operation, const void *, DWORD, const void * = nullptr, UINT64 = 0) {}
inline Ticket BeginDescriptorSample() { return {}; }
template<bool Enabled> class DescriptorPart { public: DescriptorPart(Ticket, CpuStage, bool = false) {} };
class CpuScope { public: explicit CpuScope(CpuStage) {} };
#endif

std::string Arm(std::wstring_view threadName, unsigned durationMs, bool cpuStages = false,
	bool descriptorDetails = false, std::wstring_view workerName = {}, std::wstring_view handoffThreadName = {});
std::string Status(bool stop = false);
std::string Read(unsigned traceId, unsigned offset);
std::string ReadWorkerSamples(unsigned traceId, unsigned offset);
void Shutdown();
}

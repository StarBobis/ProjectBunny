#pragma once

#include <d3d12.h>
#include <atomic>
#include <memory>
#include <string>
#include <string_view>

namespace DX12GpuTimeline
{
enum class Kind {
	Packet, QueueWait, Draw, DrawIndexed, Dispatch, CopyBuffer, CopyTexture, CopyResource,
	CopyTiles, Resolve, Barrier, EnhancedBarrier, ClearColor, ClearDepth, ClearUav, Discard,
	ExecuteIndirect, ExecuteBundle, WriteImmediate, BuildAcceleration, EmitAccelerationInfo,
	CopyAcceleration, DispatchRays, DispatchMesh, DispatchGraph,
	ModDispatch, ModIndexSample, ModVertexSample, ModGateCopy, ModDraw
};

struct Recording;
using RecordingPtr = std::shared_ptr<Recording>;
using ExecuteFn = void (STDMETHODCALLTYPE *)(ID3D12CommandQueue *, UINT, ID3D12CommandList *const *);
using WaitFn = HRESULT (STDMETHODCALLTYPE *)(ID3D12CommandQueue *, ID3D12Fence *, UINT64);

extern std::atomic<unsigned> Active;
extern std::atomic<unsigned> TaggedLists;

class Scope
{
public:
	Scope(RecordingPtr &recording, ID3D12GraphicsCommandList *list, ID3D12Device *device,
		bool suitable, Kind kind, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0)
	{
		const unsigned epoch = Active.load(std::memory_order_relaxed);
		if (epoch)
			Begin(epoch, recording, list, device, suitable, kind, a, b, c);
	}
	Scope(ID3D12GraphicsCommandList *list, Kind kind, std::wstring_view label,
		UINT64 a = 0, UINT64 b = 0, UINT64 c = 0)
	{
		const unsigned epoch = Active.load(std::memory_order_relaxed);
		if (epoch)
			BeginNested(epoch, list, kind, label, a, b, c);
	}
	~Scope() { if (list) End(); }
	Scope(const Scope &) = delete;
	Scope &operator=(const Scope &) = delete;

private:
	void Begin(unsigned epoch, RecordingPtr &recording, ID3D12GraphicsCommandList *list,
		ID3D12Device *device, bool suitable, Kind kind, UINT64 a, UINT64 b, UINT64 c);
	void BeginNested(unsigned epoch, ID3D12GraphicsCommandList *list, Kind kind,
		std::wstring_view label, UINT64 a, UINT64 b, UINT64 c);
	void BeginEntry(Recording &recording, ID3D12GraphicsCommandList *list, Kind kind,
		std::wstring_view label, UINT64 a, UINT64 b, UINT64 c);
	void End();
	ID3D12GraphicsCommandList *list = nullptr;
	Recording *recording = nullptr;
	Scope *parent = nullptr;
	UINT last = 0;
};

void Seal(const RecordingPtr &recording, HRESULT result);
void Forget(ID3D12CommandList *list);
void Execute(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists, ExecuteFn execute);
HRESULT Wait(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value, WaitFn original);
void Tick();
void Stop();
#ifdef PROJECTBUNNY_DX12_AUDIT
void FailNextSignalForAudit();
unsigned PendingForAudit();
#endif
std::string Arm(unsigned frames, bool waits);
std::string Status(bool stop = false);
std::string Read(unsigned id, unsigned offset);
}

#pragma once

#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct ID3D12CommandList;
struct ID3D12GraphicsCommandList;
struct ID3D12PipelineState;
struct IDXGISwapChain;
struct ID3D12CommandQueue;
struct ID3D12Resource;
class DX12SimulateContext;

namespace DX12Mcp
{
void Configure(bool enabled, unsigned startupTraceFrames = 0);
void ServicePresent(IDXGISwapChain *swapChain = nullptr);
void Close();
std::string Quote(std::string_view value);
std::string Quote(std::wstring_view value);
std::string Pointer(const void *value);
std::string Error(std::string_view text);
bool MetadataOnlyFrame(const wchar_t *directory);

std::string ModHotkeys(unsigned offset);
std::string ModKey(std::wstring_view id, unsigned trigger, std::string_view phase, IDXGISwapChain *swapChain);
std::string CommandLists(unsigned offset);
std::string CommandList(std::wstring_view name, unsigned offset);
std::string ModResources(unsigned offset);
std::string CustomBuffer(std::wstring_view name, UINT64 offset, unsigned length);
std::string Shaders(unsigned offset);
std::string Shader(UINT64 id);
std::string ShaderBytes(UINT64 id, unsigned offset, unsigned length);
std::string Customs(unsigned offset);
std::string Custom(std::wstring_view name, UINT64 offset, unsigned length);
#if defined(PROJECTBUNNY_DX12_AUDIT)
std::string DispatchForAudit(std::string_view request, IDXGISwapChain *swapChain = nullptr);
#endif

extern std::atomic<bool> Tracing;
extern std::atomic<UINT64> LiveCaptureId;
extern std::atomic<bool> SkinProbeActive;

enum class Operation {
	Create, Destroy, Map, Unmap, UploadSample, WriteSubresource,
	CopyBuffer, CopyResource, CopyTexture, Draw, DrawIndexed,
	Dispatch, ExecuteIndirect, DispatchMesh, DispatchRays, ExecuteBundle, Reset, Submit, Signal, Wait,
	Transition, Pipeline, RenderTargets, BeginPass, EndPass, ClearColor, ClearDepth
};

// Copy coordinates and sizes use byte ranges for buffers. Texture copies
// carry their subresource or placed-footprint offsets and have unknown size.
void Record(Operation operation, const void *list = nullptr, const void *resource = nullptr,
	const void *source = nullptr, UINT64 offset = 0, UINT64 sourceOffset = 0, UINT64 size = 0,
	UINT64 arg0 = 0, UINT64 arg1 = 0, UINT64 arg2 = 0, const void *sample = nullptr,
	uint32_t indexHash = 0);
void RecordCall(Operation operation, ID3D12GraphicsCommandList *list, const DX12SimulateContext &runtime,
	UINT64 offset = 0, UINT64 sourceOffset = 0, UINT64 arg0 = 0, UINT64 arg1 = 0, UINT64 arg2 = 0,
	const void *resource = nullptr, const void *source = nullptr, uint32_t indexHash = 0,
	bool isComputeIndirect = false);
void RecordModDispatch(ID3D12GraphicsCommandList *list, ID3D12PipelineState *pipeline,
	const UINT groups[3], const std::vector<const void *> &reads,
	const std::vector<const void *> &writes);
struct TraceFilter
{
	bool hasOperation = false;
	Operation operation = Operation::Draw;
	const void *resource = nullptr;
	UINT64 shader = 0;
	uint32_t indexHash = 0;
};

void ForgetList(ID3D12CommandList *list);
void Submit(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists);
void TickTrace();
std::string ArmTrace(unsigned frames, bool stacks, bool samples);
std::string ArmTrace(unsigned frames, bool stacks, bool samples, const TraceFilter &filter);
std::string TraceStatus();
std::string StopTrace();
std::string TraceEvents(UINT64 id, unsigned offset);
std::string TraceEvent(UINT64 id, unsigned event);
std::string TraceChain(UINT64 id, unsigned event);
std::string TraceBytes(UINT64 id, unsigned event);
}

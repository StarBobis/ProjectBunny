#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <string>
#include <string_view>
#include <vector>

class DX12SimulateContext;

namespace DX12Mcp
{
enum class Call { Draw, DrawIndexed, Dispatch, ExecuteIndirect };
enum class Binding { Ib, Vb, Cbv, Srv, Uav, Texture, So, Indirect, Draw };
enum class ReadPhase : unsigned { Before, After };
enum class SourceFilter : unsigned { Any = 0, Game = 1, Mod = 2 };

struct LiveSelector
{
	Call call{};
	Binding binding{};
	unsigned slot = 0;
	std::vector<unsigned> slots;
	unsigned space = 0;
	unsigned ordinal = 1;
	unsigned frames = 30;
	unsigned mipMin = 256;
	const void *commandList = nullptr;
	const void *resource = nullptr;
	UINT64 offset = 0;
	unsigned length = 0;
	bool indexedRange = false;
	bool before = true;
	bool after = true;
	UINT64 shader = 0;
	uint32_t ibHash = 0;
	uint32_t bufferHash = 0;
	SourceFilter sourceFilter = SourceFilter::Any;
	unsigned elementCount = 0;
};

struct LiveSource
{
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	UINT64 offset = 0;
	UINT64 bytes = 0;
	UINT subresource = 0;
	unsigned matchedSlot = 0;
	DXGI_FORMAT sampleFormat = DXGI_FORMAT_UNKNOWN;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
	bool transitionFromCommon = false;
};

struct LiveCopy
{
	UINT64 id = 0;
	ReadPhase phase = ReadPhase::Before;
};

extern std::atomic<UINT64> LiveCaptureId;

class ReadbackRecording
{
	struct Transition
	{
		ID3D12Resource *resource;
		UINT subresource;
		D3D12_RESOURCE_STATES after;
		bool known;
	};

	UINT64 id = 0;
	bool unknown = false;
	std::vector<Transition> transitions;

public:
	ReadbackRecording();
	void Reset();
	void Observe(const D3D12_RESOURCE_BARRIER &barrier);
	void Invalidate();
	bool TryState(UINT64 request, ID3D12Resource *resource, UINT subresource, D3D12_RESOURCE_STATES &state) const;
	bool IsFresh(UINT64 request) const { return id == request && !unknown; }
};

class LiveCall
{
	ID3D12GraphicsCommandList *list = nullptr;
	LiveSource source;
	UINT64 request = 0;
	bool after = false;
	D3D12_RESOURCE_STATES afterState = D3D12_RESOURCE_STATE_COMMON;
	bool afterTransitionFromCommon = false;

public:
	LiveCall() = default;
	LiveCall(ID3D12GraphicsCommandList *list, const DX12SimulateContext &runtime,
		const ReadbackRecording &recording, Call call, unsigned count, unsigned first, bool allowed,
		ID3D12Resource *indirectArgumentBuffer = nullptr, UINT64 indirectArgumentOffset = 0);
	~LiveCall();
	LiveCall(const LiveCall &) = delete;
	LiveCall &operator=(const LiveCall &) = delete;
};

std::string LiveArm(const LiveSelector &selector);
std::string LiveReadBuffer(UINT64 address, unsigned bytes);
std::string LiveStatus(UINT64 id);
std::string LiveCancel(UINT64 id);
std::string LiveBytes(UINT64 id, ReadPhase phase, unsigned offset, unsigned length);
void LivePresent();
void LiveStop();
void LiveSubmitted(LiveCopy copy);
bool LiveWantsResult(UINT64 id);
void LivePublish(LiveCopy copy, const void *data, size_t size, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN,
	UINT width = 0, UINT height = 0, UINT rowPitch = 0);
void LiveFail(UINT64 id, const char *reason);

bool RecordLiveCopy(ID3D12GraphicsCommandList *list, const LiveSource &source, LiveCopy copy,
	ID3D12CommandAllocator *allocator = nullptr);
}

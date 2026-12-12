#pragma once

#include <atomic>
#include <d3d12.h>
#include <wrl/client.h>

namespace DX12SubmittedTextureLayouts {

inline std::atomic<bool> gHasEnhancedTextures{false};

inline bool HasEnhancedTextures()
{
	return gHasEnhancedTextures.load(std::memory_order_relaxed);
}

enum class Kind { Unsafe, Untracked, Legacy, Enhanced };

struct State {
	Kind kind = Kind::Unsafe;
	D3D12_RESOURCE_STATES legacy = D3D12_RESOURCE_STATE_COMMON;
	D3D12_BARRIER_LAYOUT layout = D3D12_BARRIER_LAYOUT_UNDEFINED;
};

// Hold from the final lookup through native ExecuteCommandLists. Release before waiting on the GPU.
class SubmissionScope {
public:
	SubmissionScope();
	~SubmissionScope();
	SubmissionScope(const SubmissionScope &) = delete;
	SubmissionScope &operator=(const SubmissionScope &) = delete;
	State Lookup(ID3D12CommandQueue *nativeQueue, ID3D12Resource *nativeResource) const;
	bool PrepareCopy(ID3D12CommandQueue *nativeQueue) const;
	HRESULT CopySubmitted(ID3D12CommandQueue *nativeQueue, UINT64 *ticket = nullptr) const;
	void BeforeSubmit(ID3D12CommandQueue *nativeQueue) const;
	void Submitted(ID3D12CommandQueue *nativeQueue, UINT count, ID3D12CommandList *const *nativeLists) const;

private:
	mutable Microsoft::WRL::ComPtr<ID3D12Fence> prepared;
	mutable ID3D12CommandQueue *preparedOn = nullptr;
};

// A successful independent signal on this queue covers this exact copy ticket.
void RecordDumpFence(ID3D12CommandQueue *nativeQueue, UINT64 ticket, ID3D12Fence *fence);

// Called after the dump's own completion fence has been waited. Releases any completed hand-off.
void RetireCopies(ID3D12CommandQueue *nativeQueue, UINT64 completedTicket = 0);
void Created(IUnknown *createdObject, const D3D12_RESOURCE_DESC &desc, D3D12_BARRIER_LAYOUT layout, bool committed);

class QueueUse {
public:
	void Attach(ID3D12CommandQueue *queue);
	void Observe() const;
private:
	Microsoft::WRL::ComPtr<IUnknown> identity;
};

bool HasTextureHistory(ID3D12Resource *nativeResource);
bool NeedsSubmission(ID3D12CommandQueue *nativeQueue);

#ifdef PROJECTBUNNY_DX12_AUDIT
struct Activity { UINT64 scopes, listReads, recordingLocks, signalRetries, queueWaits, slowHandoffs; };
Activity GetActivity();
void FailNextCopySignal();
void FailNextCopySignals(unsigned count);
#endif

class Recording {
public:
	void Attach(ID3D12GraphicsCommandList *list);
	void Reset();
	void Close(HRESULT result);
	void Legacy(UINT count, const D3D12_RESOURCE_BARRIER *barriers);
	void Enhanced(UINT count, const D3D12_BARRIER_GROUP *groups);

private:
	Microsoft::WRL::ComPtr<IUnknown> journal;
};

} // namespace DX12SubmittedTextureLayouts

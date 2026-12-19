#include "DX12ModRuntimeInternal.h"
#include <wrl/implements.h>

namespace {
constexpr GUID LifetimeKey{0x2926b34a, 0x7ff6, 0x45c0, {0x83,0x7e,0x96,0xa4,0xbd,0xf0,0xf9,0x6b}};

struct RetiredPipeline {
	ID3D12PipelineState *address;
	UINT64 index;
	RetiredPipeline *next = nullptr;
};

std::atomic<RetiredPipeline *> pending{nullptr};

constexpr size_t kRetiredPipelineRingSize = 64;
constexpr size_t kRetiredPipelineRingMask = kRetiredPipelineRingSize - 1;

struct RetiredPipelineRingSlot {
	std::atomic<UINT64> publishedSeq{0};
	std::atomic<ID3D12PipelineState *> pipeline{nullptr};
};

// Ticket matches post-increment values of DX12PipelineRetirementGeneration (which starts at 1).
std::atomic<UINT64> gRetiredPipelineRingTicket{2};
RetiredPipelineRingSlot gRetiredPipelineRing[kRetiredPipelineRingSize];

void RecordRetiredPipeline(ID3D12PipelineState *pipeline)
{
	const UINT64 seq = gRetiredPipelineRingTicket.fetch_add(1, std::memory_order_relaxed);
	RetiredPipelineRingSlot &slot = gRetiredPipelineRing[seq & kRetiredPipelineRingMask];
	slot.publishedSeq.store(0, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_release);
	slot.pipeline.store(pipeline, std::memory_order_relaxed);
	slot.publishedSeq.store(seq, std::memory_order_release);
	DX12PipelineRetirementGeneration.fetch_add(1, std::memory_order_release);
}

class PipelineLifetime final : public Microsoft::WRL::RuntimeClass<
	Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
	std::unique_ptr<RetiredPipeline> entry;

	~PipelineLifetime()
	{
		auto *node = entry.release();
		if (!node)
			return;
		// This can run under a driver or runtime lock. Allocate nothing and
		// release no other COM objects from the native destruction path.
		RecordRetiredPipeline(node->address);
		node->next = pending.load(std::memory_order_relaxed);
		while (!pending.compare_exchange_weak(node->next, node,
			std::memory_order_release, std::memory_order_relaxed)) {}
	}
};
}

bool DX12TryReadRetiredPipelinesSince(
	UINT64 sinceVersion,
	UINT64 currentVersion,
	ID3D12PipelineState **outPipelines,
	size_t maxCount,
	size_t *outCount)
{
	if (!outPipelines || !outCount)
		return false;
	*outCount = 0;
	if (sinceVersion == 0 || currentVersion <= sinceVersion)
		return false;
	const UINT64 delta = currentVersion - sinceVersion;
	if (delta > kRetiredPipelineRingSize || delta > maxCount)
		return false;
	if (gRetiredPipelineRingTicket.load(std::memory_order_acquire) != currentVersion + 1)
		return false;
	size_t count = 0;
	for (UINT64 seq = sinceVersion + 1; seq <= currentVersion; ++seq) {
		const RetiredPipelineRingSlot &slot = gRetiredPipelineRing[seq & kRetiredPipelineRingMask];
		if (slot.publishedSeq.load(std::memory_order_acquire) != seq)
			return false;
		ID3D12PipelineState *pipeline = slot.pipeline.load(std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_acquire);
		if (slot.publishedSeq.load(std::memory_order_relaxed) != seq || !pipeline)
			return false;
		outPipelines[count++] = pipeline;
	}
	if (gRetiredPipelineRingTicket.load(std::memory_order_acquire) != currentVersion + 1)
		return false;
	*outCount = count;
	return true;
}

// Called with the shader registry lock, before making the new index visible.
// A library can return the same native pipeline more than once.
bool DX12TrackPipelineLifetimeLocked(ID3D12PipelineState *pipeline, UINT64 index)
{
	if (!pipeline)
		return false;
	Microsoft::WRL::ComPtr<IUnknown> previous;
	UINT size = sizeof(IUnknown *);
	if (SUCCEEDED(pipeline->GetPrivateData(LifetimeKey, &size, previous.GetAddressOf())) && previous) {
		static_cast<PipelineLifetime *>(previous.Get())->entry->index = index;
		return true;
	}
	auto owner = Microsoft::WRL::Make<PipelineLifetime>();
	auto entry = std::unique_ptr<RetiredPipeline>(new (std::nothrow) RetiredPipeline{pipeline, index});
	if (!owner || !entry || FAILED(pipeline->SetPrivateDataInterface(LifetimeKey, owner.Get())))
		return false;
	owner->entry = std::move(entry);
	return true;
}

static void RetirePipeline(ID3D12PipelineState *pipeline, UINT64 index)
{
	DX12StoredPso previous;
	AcquireSRWLockExclusive(&gModLock);
	// Another native object can already occupy the address by the time we collect.
	if (DX12ForgetPipelineShaderInfo(pipeline, index))
		DX12DetachPipelineRecordLocked(pipeline, previous);
	ReleaseSRWLockExclusive(&gModLock);
	DX12ForgetPsoRootSignature(index, pipeline);
	ReleaseStoredPso(&previous);
	DX12ForgetDirectDrawVariants(pipeline, index);
	DX12ModForgetHuntMarkingPipeline(pipeline);
}

void DX12DiscardUntrackedPipeline(ID3D12PipelineState *pipeline, UINT64 index)
{
	if (!pipeline)
		return;
	RecordRetiredPipeline(pipeline);
	ClearShaderOverrideNegativeCache();
	RetirePipeline(pipeline, index);
	DX12_LOG("DX12PipelineLifetime", "status=lifetime_unavailable,psoIndex=%llu",
		static_cast<unsigned long long>(index));
}

void DX12CollectRetiredPipelines()
{
	if (!pending.load(std::memory_order_acquire) || DX12InternalReplayState::IsActive())
		return;
	auto *node = pending.exchange(nullptr, std::memory_order_acquire);
	if (node)
		ClearShaderOverrideNegativeCache();
	while (node) {
		std::unique_ptr<RetiredPipeline> retired(node);
		node = node->next;
		RetirePipeline(retired->address, retired->index);
	}
}

#include "DX12ModRuntimeInternal.h"
#include "DX12CustomShaderCompile.h"
#include "DX12DirectDrawSrv.h"
#include "DX12CustomCompute.h"
#include "Core/DX12DirectDrawConfig.h"
#include "Core/DX12RecordingVariants.h"
#include "Core/Models/DX12ShaderStageAccess.h"
#include "Runtime/DX12GpuTimeline.h"
#include "IaBufferElementCount.h"
#include <intrin.h>
#include <mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <wrl/implements.h>

using Microsoft::WRL::ComPtr;
using Patch = DX12ModIaReplacement::DrawSrvTablePatch;
void CopyPsoCreationSnapshot(const DX12StoredPso &source, DX12StoredPso *target);

namespace {

struct DirectDrawPatchListPool
{
	static constexpr size_t kMaxPooledLists = 64;
	static constexpr size_t kMaxPooledCapacity = 64;
	static constexpr size_t kInitialReserve = 4;
	std::mutex mutex;
	std::vector<std::unique_ptr<DX12DirectDrawPatchList>> freeLists;
};

const std::shared_ptr<DirectDrawPatchListPool> &GetDirectDrawPatchListPool()
{
	static const auto pool = std::make_shared<DirectDrawPatchListPool>();
	return pool;
}

void RecycleDirectDrawPatchList(const std::weak_ptr<DirectDrawPatchListPool> &weakPool,
	DX12DirectDrawPatchList *ptr)
{
	if (!ptr)
		return;
	// Release TextureView/ComPtr references before taking the pool mutex to avoid
	// lock-order inversions and long critical sections.
	ptr->clear();
	if (ptr->capacity() <= DirectDrawPatchListPool::kMaxPooledCapacity) {
		if (auto pool = weakPool.lock()) {
			std::lock_guard<std::mutex> lock(pool->mutex);
			if (pool->freeLists.size() < DirectDrawPatchListPool::kMaxPooledLists) {
				pool->freeLists.emplace_back(ptr);
				return;
			}
		}
	}
	delete ptr;
}

struct RejectionDiagEntry
{
	UINT64 count = 0;
	UINT64 derivedCount = 0;
	UINT lastSlots = 0;
	UINT lastFirstReg = UINT_MAX;
	HRESULT lastHr = S_OK;
};

std::mutex gDirectDrawDiagMutex;
std::unordered_map<std::string, RejectionDiagEntry> gDirectDrawRejections;

void RecordDirectDrawRejectionDiag(const char *reason, bool isDerived = false,
	UINT slots = 0, UINT firstReg = UINT_MAX, HRESULT hr = S_OK)
{
	if (!reason)
		reason = "Rm.DirectDrawSrvUnknown";
	std::lock_guard lock(gDirectDrawDiagMutex);
	auto &entry = gDirectDrawRejections[reason];
	++entry.count;
	if (isDerived)
		++entry.derivedCount;
	entry.lastSlots = slots;
	entry.lastFirstReg = firstReg;
	if (FAILED(hr))
		entry.lastHr = hr;
}

void CountDirectDrawRejection(const char *reason, bool isDerived = false,
	UINT slots = 0, UINT firstReg = UINT_MAX, HRESULT hr = S_OK)
{
	DX12_PROF_COUNT(reason);
	RecordDirectDrawRejectionDiag(reason, isDerived, slots, firstReg, hr);
#ifdef PROJECTBUNNY_DX12_AUDIT
	static thread_local const char *lastReason = nullptr;
	if (lastReason != reason) {
		lastReason = reason;
		std::fprintf(stderr, "direct draw unavailable: %s\n", reason);
	}
#endif
}

constexpr GUID DirectHeapSlots{0x42a90211, 0x847e, 0x4fea, {0xb8, 0x64, 0xb7, 0xce, 0x31, 0x57, 0x92, 0x17}};

class ReservedSrvEntry final : public IUnknown
{
public:
	ReservedSrvEntry() : viewIdentity(0) {}
	explicit ReservedSrvEntry(const DX12TextureView &view) : viewIdentity(view.identity), resource(view.resource) {}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
	{
		if (!object)
			return E_POINTER;
		*object = nullptr;
		if (!IsEqualIID(iid, __uuidof(IUnknown)))
			return E_NOINTERFACE;
		*object = static_cast<IUnknown *>(this);
		AddRef();
		return S_OK;
	}

	ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = --references;
		if (!remaining)
			delete this;
		return remaining;
	}

	bool Matches(const DX12TextureView &view) const
	{
		return viewIdentity == view.identity && resource.Get() == view.resource.Get();
	}

	UINT64 ViewIdentity() const { return viewIdentity; }

	bool CanReuse() const
	{
		return references.load(std::memory_order_acquire) == 1 && !pinned.load(std::memory_order_relaxed);
	}

	void Pin() { pinned.store(true, std::memory_order_relaxed); }

private:
	std::atomic<ULONG> references{1};
	std::atomic<bool> pinned{false};
	const UINT64 viewIdentity;
	const ComPtr<ID3D12Resource> resource;
};

// A reserved slot stays immutable while any replayable recording owns it.
// A reload can reuse idle slots without touching descriptors still in use.
class ReservedSrvSlots final : public IUnknown
{
public:
	ReservedSrvSlots(ID3D12DescriptorHeap *heap, UINT first, UINT count)
		: firstSlot(first)
		, capacity(count)
		, cpuStart(heap ? heap->GetCPUDescriptorHandleForHeapStart().ptr : 0)
		, gpuStart(heap ? heap->GetGPUDescriptorHandleForHeapStart().ptr : 0)
	{
		InitializeSRWLock(&srwLock);
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
	{
		if (!object)
			return E_POINTER;
		*object = nullptr;
		if (!IsEqualIID(iid, __uuidof(IUnknown)))
			return E_NOINTERFACE;
		*object = static_cast<IUnknown *>(this);
		AddRef();
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = --references;
		if (!remaining)
			delete this;
		return remaining;
	}

	UINT Stride(ID3D12Device *device)
	{
		UINT s = cachedStride.load(std::memory_order_relaxed);
		if (!s && device) {
			s = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			cachedStride.store(s, std::memory_order_relaxed);
		}
		return s;
	}

	ComPtr<ReservedSrvEntry> Resolve(ID3D12Device *device, ID3D12DescriptorHeap *heap, const Patch &patch,
		D3D12_GPU_DESCRIPTOR_HANDLE &handle)
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawResolveReservedSlot);
		if (!patch.textureView || !patch.replacementCpu.ptr)
			return {};
		const UINT stride = Stride(device);
		const UINT64 id = patch.textureView->identity;
		// Fast shared-lock O(1) lookup for already-resident texture views.
		AcquireSRWLockShared(&srwLock);
		if (const auto it = identityToIndex.find(id); it != identityToIndex.end()) {
			const UINT idx = it->second;
			if (idx < entries.size() && entries[idx]->Matches(*patch.textureView)) {
				handle.ptr = gpuStart + UINT64(firstSlot + idx) * stride;
				ComPtr<ReservedSrvEntry> hit = entries[idx];
				ReleaseSRWLockShared(&srwLock);
				return hit;
			}
		}
		ReleaseSRWLockShared(&srwLock);

		ComPtr<ReservedSrvEntry> retired;
		AcquireSRWLockExclusive(&srwLock);
		if (const auto it = identityToIndex.find(id); it != identityToIndex.end()) {
			const UINT idx = it->second;
			if (idx < entries.size() && entries[idx]->Matches(*patch.textureView)) {
				handle.ptr = gpuStart + UINT64(firstSlot + idx) * stride;
				ComPtr<ReservedSrvEntry> hit = entries[idx];
				ReleaseSRWLockExclusive(&srwLock);
				return hit;
			}
		}
		const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto &item) {
			return item->Matches(*patch.textureView);
		});
		UINT index = static_cast<UINT>(found - entries.begin());
		if (found == entries.end()) {
			const auto idle = std::find_if(entries.begin(), entries.end(), [](const auto &item) { return item->CanReuse(); });
			if (idle != entries.end())
				index = static_cast<UINT>(idle - entries.begin());
			else if (index >= capacity) {
				ReleaseSRWLockExclusive(&srwLock);
				return {};
			}
			const SIZE_T dstCpu = cpuStart ? cpuStart : heap->GetCPUDescriptorHandleForHeapStart().ptr;
			ComPtr<ReservedSrvEntry> lease;
			lease.Attach(new ReservedSrvEntry(*patch.textureView));
			device->CopyDescriptorsSimple(1, {dstCpu + SIZE_T(firstSlot + index) * stride},
				patch.replacementCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			if (idle != entries.end()) {
				const UINT64 oldId = (*idle)->ViewIdentity();
				if (const auto oldIt = identityToIndex.find(oldId); oldIt != identityToIndex.end() && oldIt->second == index)
					identityToIndex.erase(oldIt);
				EraseOverlappingBlockKeysLocked(index, 1u);
				retired = std::move(*idle);
				*idle = std::move(lease);
			} else {
				entries.push_back(std::move(lease));
				DX12DirectDraw::ObserveReservationUse(index + 1);
			}
			identityToIndex[id] = index;
#ifdef PROJECTBUNNY_DX12_AUDIT
			DX12DirectDraw::auditedSlotWrites.fetch_add(1, std::memory_order_relaxed);
#endif
			DX12_PROF_COUNT("Rm.DirectDrawSrvSlotWrites");
		}
		const UINT64 gpuBase = gpuStart ? gpuStart : heap->GetGPUDescriptorHandleForHeapStart().ptr;
		handle.ptr = gpuBase + UINT64(firstSlot + index) * stride;
		ComPtr<ReservedSrvEntry> result = entries[index];
		ReleaseSRWLockExclusive(&srwLock);
		return result;
	}

	bool ResolveContiguousBlock(ID3D12Device *device, ID3D12DescriptorHeap *heap,
		std::span<const std::shared_ptr<const DX12TextureView>> views,
		D3D12_GPU_DESCRIPTOR_HANDLE &handle,
		std::vector<ComPtr<ReservedSrvEntry>> &outLeases)
	{
		outLeases.clear();
		if (!device || !heap || views.empty() || views.size() > 16)
			return false;
		const UINT count = static_cast<UINT>(views.size());
		const UINT stride = Stride(device);
		if (!stride)
			return false;

		uint64_t blockKey = 14695981039346656037ull ^ (uint64_t(count) << 56);
		for (const auto &v : views) {
			const uint64_t id = (v && v->cpu.ptr) ? v->identity : 0ull;
			blockKey ^= id + 0x9e3779b97f4a7c15ull;
			blockKey *= 1099511628211ull;
		}

		const auto blockMatches = [&](UINT baseIdx) -> bool {
			if (baseIdx + count > entries.size())
				return false;
			for (UINT k = 0; k < count; ++k) {
				if (!entries[baseIdx + k])
					return false;
				if (views[k] && views[k]->cpu.ptr) {
					if (!entries[baseIdx + k]->Matches(*views[k]))
						return false;
				} else if (entries[baseIdx + k]->ViewIdentity() != 0) {
					return false;
				}
			}
			return true;
		};

		const UINT64 gpuBase = gpuStart ? gpuStart : heap->GetGPUDescriptorHandleForHeapStart().ptr;
		AcquireSRWLockShared(&srwLock);
		if (const auto it = blockKeyToIndex.find(blockKey); it != blockKeyToIndex.end() &&
			it->second.count == count && blockMatches(it->second.baseIdx)) {
			const UINT idx = it->second.baseIdx;
			outLeases.reserve(count);
			for (UINT k = 0; k < count; ++k)
				outLeases.push_back(entries[idx + k]);
			handle.ptr = gpuBase + UINT64(firstSlot + idx) * stride;
			ReleaseSRWLockShared(&srwLock);
			return true;
		}
		ReleaseSRWLockShared(&srwLock);

		std::vector<ComPtr<ReservedSrvEntry>> retired;
		AcquireSRWLockExclusive(&srwLock);
		if (const auto it = blockKeyToIndex.find(blockKey); it != blockKeyToIndex.end() &&
			it->second.count == count && blockMatches(it->second.baseIdx)) {
			const UINT idx = it->second.baseIdx;
			outLeases.reserve(count);
			for (UINT k = 0; k < count; ++k)
				outLeases.push_back(entries[idx + k]);
			handle.ptr = gpuBase + UINT64(firstSlot + idx) * stride;
			ReleaseSRWLockExclusive(&srwLock);
			return true;
		}

		// Find a contiguous run of `count` reusable slots, or append `count` new slots.
		UINT baseIdx = UINT_MAX;
		for (UINT start = 0; start + count <= entries.size(); ++start) {
			bool allIdle = true;
			for (UINT k = 0; k < count; ++k) {
				if (!entries[start + k] || !entries[start + k]->CanReuse()) {
					allIdle = false;
					break;
				}
			}
			if (allIdle) {
				baseIdx = start;
				break;
			}
		}
		const bool appending = (baseIdx == UINT_MAX);
		if (appending) {
			if (entries.size() + count > capacity) {
				ReleaseSRWLockExclusive(&srwLock);
				return false;
			}
			baseIdx = static_cast<UINT>(entries.size());
			entries.resize(baseIdx + count);
			DX12DirectDraw::ObserveReservationUse(baseIdx + count);
		}

		const SIZE_T dstCpuBase = cpuStart ? cpuStart : heap->GetCPUDescriptorHandleForHeapStart().ptr;
		D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
		nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		nullSrv.Texture2D.MipLevels = 1;

		outLeases.reserve(count);
		for (UINT k = 0; k < count; ++k) {
			const UINT slotIdx = baseIdx + k;
			D3D12_CPU_DESCRIPTOR_HANDLE dstCpu{ dstCpuBase + SIZE_T(firstSlot + slotIdx) * stride };
			ComPtr<ReservedSrvEntry> lease;
			if (views[k] && views[k]->cpu.ptr) {
				lease.Attach(new ReservedSrvEntry(*views[k]));
				device->CopyDescriptorsSimple(1, dstCpu, views[k]->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			} else {
				lease.Attach(new ReservedSrvEntry());
				device->CreateShaderResourceView(nullptr, &nullSrv, dstCpu);
			}
			if (!appending && entries[slotIdx]) {
				const UINT64 oldId = entries[slotIdx]->ViewIdentity();
				if (const auto oldIt = identityToIndex.find(oldId); oldIt != identityToIndex.end() && oldIt->second == slotIdx)
					identityToIndex.erase(oldIt);
				retired.push_back(std::move(entries[slotIdx]));
			}
			entries[slotIdx] = lease;
			outLeases.push_back(std::move(lease));
		}
		if (!appending)
			EraseOverlappingBlockKeysLocked(baseIdx, count);
		blockKeyToIndex[blockKey] = { baseIdx, count };
		handle.ptr = gpuBase + UINT64(firstSlot + baseIdx) * stride;
		ReleaseSRWLockExclusive(&srwLock);
		return true;
	}

private:
	struct BlockRangeEntry {
		UINT baseIdx = 0;
		UINT count = 0;
	};

	void EraseOverlappingBlockKeysLocked(UINT rangeStart, UINT rangeCount)
	{
		if (blockKeyToIndex.empty())
			return;
		const UINT rangeEnd = rangeStart + rangeCount;
		for (auto it = blockKeyToIndex.begin(); it != blockKeyToIndex.end(); ) {
			const UINT entryStart = it->second.baseIdx;
			const UINT entryEnd = entryStart + it->second.count;
			if (entryStart < rangeEnd && rangeStart < entryEnd)
				it = blockKeyToIndex.erase(it);
			else
				++it;
		}
	}

	std::atomic<ULONG> references{1};
	const UINT firstSlot;
	const UINT capacity;
	const SIZE_T cpuStart;
	const UINT64 gpuStart;
	std::atomic<UINT> cachedStride{0};
	SRWLOCK srwLock;
	std::vector<ComPtr<ReservedSrvEntry>> entries;
	std::unordered_map<UINT64, UINT> identityToIndex;
	std::unordered_map<UINT64, BlockRangeEntry> blockKeyToIndex;
};

ComPtr<ReservedSrvSlots> GetSlots(ID3D12DescriptorHeap *heap)
{
	const auto read = [heap] {
		IUnknown *owner = nullptr;
		UINT bytes = sizeof(owner);
		ComPtr<ReservedSrvSlots> result;
		if (SUCCEEDED(heap->GetPrivateData(DirectHeapSlots, &bytes, &owner)) && owner && bytes == sizeof(owner))
			result.Attach(static_cast<ReservedSrvSlots *>(owner));
		return result;
	};
	if (auto slots = read())
		return slots;
	const UINT logicalCount = DX12DirectDraw::GetLogicalHeapCount(heap);
	const UINT physicalCount = heap->GetDesc().NumDescriptors;
	if (!logicalCount || physicalCount <= logicalCount || physicalCount - logicalCount > DX12DirectDraw::MaximumReservation)
		return {};
	static std::mutex initialization;
	std::lock_guard lock(initialization);
	if (auto slots = read())
		return slots;
	ComPtr<ReservedSrvSlots> slots;
	slots.Attach(new ReservedSrvSlots(heap, logicalCount, physicalCount - logicalCount));
	if (FAILED(heap->SetPrivateDataInterface(DirectHeapSlots, slots.Get())))
		return {};
	return slots;
}

void RetainDirectDrawSlot(ID3D12GraphicsCommandList *list, DX12SimulateContext *runtime, ReservedSrvEntry *lease)
{
	DX12RetainRecordedPipelineObject(list, runtime, lease);
	// Submission fences alone do not cover replay of a closed list whose
	// allocator was never observed.
	if (!runtime || !runtime->recordingPipelines)
		lease->Pin();
}

struct SlotKey
{
	UINT root;
	UINT range;
	UINT offset;
	UINT reg;
	UINT space;
	D3D12_SHADER_VISIBILITY layoutOnlyStage;
	D3D12_SRV_DIMENSION viewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	bool operator==(const SlotKey &) const = default;
};

SlotKey KeyFor(const Patch &patch)
{
	const auto &b = patch.binding;
	const D3D12_SRV_DIMENSION dim = patch.textureView ?
		patch.textureView->desc.ViewDimension : D3D12_SRV_DIMENSION_TEXTURE2D;
	return {b.rootParameterIndex, b.rangeIndex, b.descriptorOffset, b.shaderRegister, b.registerSpace, patch.layoutOnlyStage, dim};
}

void StoreDirectDrawTexturePatch(std::shared_ptr<DX12DirectDrawPatchList> &patches,
	Patch patch, bool repeatWork)
{
	if (patches) {
		const auto key = KeyFor(patch);
		const auto found = std::find_if(patches->cbegin(), patches->cend(),
			[&](const auto &existing) { return KeyFor(existing) == key; });
		if (found != patches->cend()) {
			// The stage in the key identifies a layout-only patch. Reuse its
			// immutable view without triggering COW when binding & target match exactly.
			if (!repeatWork &&
				found->binding.tableHeap == patch.binding.tableHeap &&
				found->binding.rootParameterIndex == patch.binding.rootParameterIndex &&
				found->binding.rangeIndex == patch.binding.rangeIndex &&
				found->binding.descriptorOffset == patch.binding.descriptorOffset &&
				found->binding.shaderRegister == patch.binding.shaderRegister &&
				found->binding.registerSpace == patch.binding.registerSpace &&
				found->binding.tableGpuStart.ptr == patch.binding.tableGpuStart.ptr &&
				found->binding.tableCpuStart == patch.binding.tableCpuStart &&
				found->binding.descriptorIncrement == patch.binding.descriptorIncrement &&
				found->binding.shaderVisibility == patch.binding.shaderVisibility &&
				found->binding.rootDescriptor == patch.binding.rootDescriptor &&
				found->binding.gpuVirtualAddress == patch.binding.gpuVirtualAddress &&
				found->textureView.get() == patch.textureView.get() &&
				found->replacementCpu.ptr == patch.replacementCpu.ptr &&
				found->replacementViewFormat == patch.replacementViewFormat &&
				found->layoutOnlyStage == patch.layoutOnlyStage &&
				found->compute == patch.compute) {
				DX12_PROF_COUNT("Rm.DirectDrawIdenticalTexturePatch");
				return;
			}
			const auto index = static_cast<size_t>(found - patches->cbegin());
			DX12WriteDirectDrawPatches(patches)[index] = std::move(patch);
			return;
		}
	}
	DX12WriteDirectDrawPatches(patches).push_back(std::move(patch));
}

struct SplitSlot
{
	SlotKey key{};
	UINT targetRoot = UINT_MAX;
};

class Variant
{
public:
	ID3D12PipelineState *original = nullptr;
	ComPtr<ID3D12PipelineState> derivedOwner;
	UINT64 originalIndex = 0;
	UINT64 retirementVersion = 0;
	ComPtr<ID3D12RootSignature> originalRoot;
	ComPtr<ID3D12RootSignature> root;
	ComPtr<ID3D12PipelineState> pso;
	std::vector<SplitSlot> slots;
	bool noOp = false;
	const char *failure = "Rm.DirectDrawSrvUnknownVariantFailure";
};

bool ReadRootBlob(ID3D12RootSignature *root, std::vector<unsigned char> &bytes)
{
	UINT size = 0;
	root->GetPrivateData(DX12DirectDraw::NativeRootBlob, &size, nullptr);
	if (!size || size > 64 * 1024)
		return false;
	bytes.resize(size);
	return SUCCEEDED(root->GetPrivateData(DX12DirectDraw::NativeRootBlob, &size, bytes.data())) && size == bytes.size();
}

struct VisibleShader
{
	D3D12_SHADER_VISIBILITY visibility;
	D3D12_SHADER_BYTECODE bytecode;
};

enum class FixedRegisterStatus
{
	Supported,
	Unused,
	Rejected
};

// A table can be split across shader registers that are independently
// declared. Resource arrays keep their original contiguous range.
// Registers not declared by any visible shader stage (for example t4..t6
// inherited from SetTextures during a t3-only custom PS like RFXCaptureGlow)
// are safely left unsplit instead of rejecting the whole DirectDraw batch.
FixedRegisterStatus CheckFixedRegisterUsage(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &pso, const SlotKey &key,
	D3D12_SHADER_VISIBILITY visibility)
{
	bool declared = false;
	const bool layoutOnly = key.layoutOnlyStage != D3D12_SHADER_VISIBILITY_ALL;
	const VisibleShader stages[]{
		{D3D12_SHADER_VISIBILITY_VERTEX, pso.VS}, {D3D12_SHADER_VISIBILITY_PIXEL, pso.PS},
		{D3D12_SHADER_VISIBILITY_HULL, pso.HS}, {D3D12_SHADER_VISIBILITY_DOMAIN, pso.DS},
		{D3D12_SHADER_VISIBILITY_GEOMETRY, pso.GS},
	};
	for (const auto &stage : stages) {
		if (!stage.bytecode.BytecodeLength || (visibility != D3D12_SHADER_VISIBILITY_ALL && visibility != stage.visibility))
			continue;
		ComPtr<ID3D12ShaderReflection> reflection;
		D3D12_SHADER_DESC shader{};
		HRESULT reflHr = Bunny::DX12CustomShaderCompile::Reflect(stage.bytecode.pShaderBytecode,
			stage.bytecode.BytecodeLength, &reflection);
		if (FAILED(reflHr) || FAILED(reflHr = reflection->GetDesc(&shader))) {
			DX12PerfDiag::variantBuildFailHr.store(static_cast<UINT64>(static_cast<uint32_t>(reflHr)), std::memory_order_relaxed);
			DX12PerfDiag::variantBuildFailStage.store(static_cast<UINT64>(stage.visibility), std::memory_order_relaxed);
			DX12PerfDiag::variantBuildFailReg.store(key.reg, std::memory_order_relaxed);
			DX12PerfDiag::variantBuildFailTypeDim.store(0xFFFFu, std::memory_order_relaxed);
			return FixedRegisterStatus::Rejected;
		}
		for (UINT index = 0; index < shader.BoundResources; ++index) {
			D3D12_SHADER_INPUT_BIND_DESC binding{};
			if (FAILED(reflection->GetResourceBindingDesc(index, &binding)))
				return FixedRegisterStatus::Rejected;
			const bool srv = binding.Type == D3D_SIT_TEXTURE || binding.Type == D3D_SIT_STRUCTURED ||
				binding.Type == D3D_SIT_BYTEADDRESS;
			if (!srv || binding.Space != key.space || binding.BindPoint > key.reg ||
				(binding.BindCount && key.reg - binding.BindPoint >= binding.BindCount))
				continue;
			const D3D_SRV_DIMENSION expectedShaderDim =
				key.viewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY ?
					D3D_SRV_DIMENSION_TEXTURE2DARRAY : D3D_SRV_DIMENSION_TEXTURE2D;
			if (binding.BindCount != 1 || (layoutOnly &&
				(binding.Type != D3D_SIT_TEXTURE || binding.Dimension != expectedShaderDim ||
				stage.visibility != key.layoutOnlyStage))) {
				DX12PerfDiag::variantBuildFailStage.store(
					(static_cast<UINT64>(stage.visibility) << 16) | static_cast<UINT64>(key.layoutOnlyStage),
					std::memory_order_relaxed);
				DX12PerfDiag::variantBuildFailReg.store(key.reg, std::memory_order_relaxed);
				DX12PerfDiag::variantBuildFailTypeDim.store(
					(static_cast<UINT64>(binding.BindCount) << 32) |
					(static_cast<UINT64>(binding.Type) << 16) |
					static_cast<UINT64>(binding.Dimension),
					std::memory_order_relaxed);
				return FixedRegisterStatus::Rejected;
			}
			declared = true;
		}
	}
	if (declared || !layoutOnly)
		return FixedRegisterStatus::Supported;
	return FixedRegisterStatus::Unused;
}

struct ReservedRange
{
	D3D12_DESCRIPTOR_RANGE1 range{};
	D3D12_SHADER_VISIBILITY visibility{};
	bool unused = false;
};

void AppendSegment(std::vector<D3D12_DESCRIPTOR_RANGE1> &destination, D3D12_DESCRIPTOR_RANGE1 range,
	UINT start, UINT count)
{
	if (!count)
		return;
	range.NumDescriptors = count;
	range.BaseShaderRegister += start;
	range.OffsetInDescriptorsFromTableStart += start;
	destination.push_back(range);
}

bool SplitTable(const D3D12_ROOT_PARAMETER1 &source, UINT root,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC &pso, Variant &variant,
	std::vector<D3D12_DESCRIPTOR_RANGE1> &remaining, std::vector<ReservedRange> &removed)
{
	UINT nextOffset = 0;
	for (UINT index = 0; index < source.DescriptorTable.NumDescriptorRanges; ++index) {
		auto range = source.DescriptorTable.pDescriptorRanges[index];
		if (range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
			range.OffsetInDescriptorsFromTableStart = nextOffset;
		if (range.NumDescriptors != UINT_MAX &&
			range.NumDescriptors > UINT_MAX - range.OffsetInDescriptorsFromTableStart)
			return false;
		nextOffset = range.NumDescriptors == UINT_MAX ? UINT_MAX :
			range.OffsetInDescriptorsFromTableStart + range.NumDescriptors;
		UINT start = 0;
		for (size_t i = 0; i < variant.slots.size(); ++i) {
			const auto &key = variant.slots[i].key;
			if (key.root != root || key.range != index)
				continue;
			if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.RegisterSpace != key.space ||
				key.offset < range.OffsetInDescriptorsFromTableStart ||
				key.reg < range.BaseShaderRegister ||
				key.reg - range.BaseShaderRegister != key.offset - range.OffsetInDescriptorsFromTableStart)
				return false;
			const auto status = CheckFixedRegisterUsage(pso, key, source.ShaderVisibility);
			if (status == FixedRegisterStatus::Rejected) {
				variant.failure = "Rm.DirectDrawSrvShaderLayoutUnsupported";
				return false;
			}
			if (status == FixedRegisterStatus::Unused) {
				removed[i].unused = true;
				continue;
			}
			const UINT offset = key.reg - range.BaseShaderRegister;
			if (offset < start || offset >= range.NumDescriptors)
				return false;
			AppendSegment(remaining, range, start, offset - start);
			removed[i] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, key.reg, key.space, range.Flags, 0},
				source.ShaderVisibility};
			start = offset + 1;
		}
		AppendSegment(remaining, range, start, range.NumDescriptors == UINT_MAX ? UINT_MAX : range.NumDescriptors - start);
	}
	return true;
}

bool BuildVariant(ID3D12Device *device, DX12StoredPso &native, Variant &variant,
	Bunny::DX12ExtendedPipelineOverrides overrides = {})
{
	DX12_PROF_STAGE_SCOPE(DirectDrawBuildVariant);
	variant.failure = "Rm.DirectDrawSrvMissingRootBlob";
	std::vector<unsigned char> blob;
	if (!ReadRootBlob(variant.originalRoot.Get(), blob))
		return false;
	ComPtr<ID3D12VersionedRootSignatureDeserializer> unpacked;
	variant.failure = "Rm.DirectDrawSrvRootDecodeFailed";
	if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob.data(), blob.size(), IID_PPV_ARGS(&unpacked))))
		return false;
	const auto *unconverted = unpacked->GetUnconvertedRootSignatureDesc();
	const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *loaded = nullptr;
	if (!unconverted || unconverted->Version > D3D_ROOT_SIGNATURE_VERSION_1_1 ||
		FAILED(unpacked->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &loaded)))
		return false;
	const auto &source = loaded->Desc_1_1;
	variant.failure = "Rm.DirectDrawSrvRootLayoutUnsupported";
	if (!source.NumParameters || source.NumParameters > 64)
		return false;
	std::vector<D3D12_ROOT_PARAMETER1> parameters(source.pParameters, source.pParameters + source.NumParameters);
	std::array<std::vector<D3D12_DESCRIPTOR_RANGE1>, 64> ranges;
	std::vector<ReservedRange> removed(variant.slots.size());
	for (UINT root = 0; root < source.NumParameters; ++root) {
		auto &parameter = parameters[root];
		if (parameter.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			continue;
		if (!SplitTable(parameter, root, native.graphicsDesc, variant, ranges[root], removed))
			return false;
		parameter.DescriptorTable = {static_cast<UINT>(ranges[root].size()), ranges[root].data()};
	}
	bool anyUsedSlot = false;
	for (size_t i = 0; i < variant.slots.size(); ++i) {
		auto &slot = variant.slots[i];
		if (removed[i].unused) {
			slot.targetRoot = UINT_MAX;
			continue;
		}
		if (slot.key.root >= source.NumParameters || removed[i].range.NumDescriptors != 1)
			return false;
		const auto &old = parameters[slot.key.root];
		if (old.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			return false;
		if (!old.DescriptorTable.NumDescriptorRanges) {
			slot.targetRoot = slot.key.root;
		} else {
			if (parameters.size() >= 64)
				return false;
			slot.targetRoot = static_cast<UINT>(parameters.size());
			parameters.emplace_back();
		}
		auto &parameter = parameters[slot.targetRoot];
		parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameter.ShaderVisibility = removed[i].visibility;
		parameter.DescriptorTable = {1, &removed[i].range};
		anyUsedSlot = true;
	}
	if (!anyUsedSlot) {
		variant.noOp = true;
		variant.root = variant.originalRoot;
		variant.pso = variant.original;
		return true;
	}
	UINT cost = 0;
	for (const auto &parameter : parameters) {
		if (parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			++cost;
		else if (parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
			cost += parameter.Constants.Num32BitValues;
		else
			cost += 2;
	}
	if (cost > 64)
		return false;
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC split{};
	split.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	split.Desc_1_1 = {static_cast<UINT>(parameters.size()), parameters.data(),
		source.NumStaticSamplers, source.pStaticSamplers, source.Flags};
	ComPtr<ID3DBlob> encoded;
	variant.failure = "Rm.DirectDrawSrvRootSerializeFailed";
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawCreateRootSignature);
		HRESULT hr = D3D12SerializeVersionedRootSignature(&split, &encoded, nullptr);
		if (SUCCEEDED(hr))
			hr = device->CreateRootSignature(native.graphicsDesc.NodeMask, encoded->GetBufferPointer(),
				encoded->GetBufferSize(), IID_PPV_ARGS(&variant.root));
		if (FAILED(hr)) {
			DX12PerfDiag::variantBuildFailHr.store(static_cast<UINT64>(static_cast<uint32_t>(hr)), std::memory_order_relaxed);
			return false;
		}
	}
	native.graphicsDesc.pRootSignature = variant.root.Get();
	native.graphicsDesc.CachedPSO = {};
	variant.failure = "Rm.DirectDrawSrvPsoCreateFailed";
	DX12_PROF_STAGE_SCOPE(DirectDrawCreateGraphicsPipelineState);
	const HRESULT psoHr = DX12CreateDerivedGraphicsPipeline(native, native.graphicsDesc, variant.pso.GetAddressOf(), overrides);
	if (FAILED(psoHr)) {
		DX12PerfDiag::variantBuildFailHr.store(static_cast<UINT64>(static_cast<uint32_t>(psoHr)), std::memory_order_relaxed);
		return false;
	}
	return true;
}

std::mutex variantLock;
std::vector<std::shared_ptr<Variant>> variants;
UINT64 variantGeneration = 0;

struct TlsVariantCache
{
	UINT64 generation = 0;
	UINT64 retirement = 0;
	std::vector<std::weak_ptr<const Variant>> items;
};

struct ClearLeasesGuard
{
	std::vector<ComPtr<ReservedSrvEntry>> &v;
	~ClearLeasesGuard() { v.clear(); }
};

std::shared_ptr<const Variant> ResolveVariant(ID3D12Device *device,
	ID3D12PipelineState *effectivePso, ID3D12RootSignature *originalRoot,
	std::span<const SlotKey> keys, UINT64 generation, bool isDerivedCallerPso)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawResolveVariant);
	const UINT64 retirement = DX12PipelineRetirementVersion();
	// Lock-free thread_local weak_ptr cache (holds zero strong D3D12 refs).
	static thread_local TlsVariantCache tlsVariants;
	if (tlsVariants.generation != generation || tlsVariants.retirement != retirement) {
		tlsVariants.items.clear();
		tlsVariants.generation = generation;
		tlsVariants.retirement = retirement;
	}
	const auto matchesVariant = [&](const Variant &item) -> bool {
		return item.original == effectivePso && item.originalRoot.Get() == originalRoot &&
			item.slots.size() == keys.size() &&
			std::equal(item.slots.begin(), item.slots.end(), keys.begin(), [](const auto &slot, const auto &key) {
				return slot.key == key;
			});
	};
	for (const auto &weak : tlsVariants.items) {
		if (auto item = weak.lock()) {
			if (matchesVariant(*item)) {
				if (!item->pso)
					CountDirectDrawRejection(item->failure);
				return item->pso ? item : nullptr;
			}
		}
	}
	auto rememberTls = [&](const std::shared_ptr<const Variant> &v) {
		if (!v)
			return;
		if (tlsVariants.items.size() >= 64)
			tlsVariants.items.erase(tlsVariants.items.begin());
		tlsVariants.items.push_back(v);
	};

	std::lock_guard lock(variantLock);
	if (variantGeneration != generation) {
		variants.clear();
		variantGeneration = generation;
	}
	for (const auto &item : variants) {
		if (matchesVariant(*item)) {
			if (!item->derivedOwner && item->retirementVersion != retirement) {
				if (item->originalIndex != DX12GetPipelineIndex(effectivePso))
					continue;
				item->retirementVersion = retirement;
			}
			rememberTls(item);
			if (!item->pso)
				CountDirectDrawRejection(item->failure);
			return item->pso ? item : nullptr;
		}
	}
	DX12StoredPso native;
	Bunny::DX12ExtendedPipelineOverrides overrides{};
	bool foundSource = false;
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto found = gPsoRecords.find(effectivePso);
		if (found != gPsoRecords.end() && found->second.kind == DX12PsoKind::Graphics &&
			!found->second.vsBytecode.empty() &&
			DX12WrapperRuntimeUtils::UnwrapRootSignature(found->second.graphicsRootSignature) == originalRoot) {
			CopyPsoCreationSnapshot(found->second, &native);
			foundSource = true;
		}
		ReleaseSRWLockShared(&gModLock);
	}
	if (!foundSource && isDerivedCallerPso) {
		if (DX12TryCopyDerivedCallerPsoSnapshot(effectivePso, &native, &overrides) &&
			native.kind == DX12PsoKind::Graphics &&
			!native.vsBytecode.empty() &&
			DX12WrapperRuntimeUtils::UnwrapRootSignature(native.graphicsRootSignature) == originalRoot) {
			foundSource = true;
		}
	}
	if (!foundSource) {
		CountDirectDrawRejection(isDerivedCallerPso ? "Rm.DirectDrawSrvMissingDerivedPso" : "Rm.DirectDrawSrvMissingGraphicsPso",
			isDerivedCallerPso, static_cast<UINT>(keys.size()), keys.empty() ? UINT_MAX : keys[0].reg);
		return {};
	}
	auto variant = std::make_shared<Variant>();
	variant->original = effectivePso;
	if (isDerivedCallerPso)
		variant->derivedOwner = effectivePso;
	variant->originalIndex = isDerivedCallerPso ? 0 : DX12GetPipelineIndex(effectivePso);
	variant->retirementVersion = retirement;
	variant->originalRoot = originalRoot;
	variant->slots.reserve(keys.size());
	for (const auto &key : keys)
		variant->slots.push_back({key});
	if (!BuildVariant(device, native, *variant, overrides)) {
		CountDirectDrawRejection(variant->failure, isDerivedCallerPso,
			static_cast<UINT>(keys.size()), keys.empty() ? UINT_MAX : keys[0].reg,
			static_cast<HRESULT>(static_cast<uint32_t>(DX12PerfDiag::variantBuildFailHr.load(std::memory_order_relaxed))));
		variant->pso.Reset();
	}
	if (variants.size() >= 256)
		variants.erase(variants.begin());
	variants.push_back(variant);
	rememberTls(variant);
	return variant->pso ? variant : nullptr;
}

struct OriginalGraphicsTable
{
	UINT root;
	D3D12_GPU_DESCRIPTOR_HANDLE handle;
};

struct VertexStreamProgram
{
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12RootSignature> root;
	ComPtr<ID3D12PipelineState> pipeline;
	ComPtr<ID3D12Resource> zero;
};

ComPtr<ID3D12Resource> AllocateVertexStreamBuffer(ID3D12Device *device, UINT64 bytes,
	D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawAllocateVertexStreamBuffer);
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = type;
	D3D12_RESOURCE_DESC description{};
	description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	description.Width = bytes;
	description.Height = 1;
	description.DepthOrArraySize = 1;
	description.MipLevels = 1;
	description.SampleDesc.Count = 1;
	description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	description.Flags = flags;
	ComPtr<ID3D12Resource> resource;
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
		state, nullptr, IID_PPV_ARGS(&resource))))
		return {};
	return resource;
}

constexpr GUID recordedStreamBuffersKey{0xd6e75a07, 0xbb56, 0x400b, {0x8f,0xfd,0x64,0x63,0x1f,0xf7,0x20,0x85}};
std::atomic<UINT> recordedStreamPools{0};
std::atomic<UINT64> recordedScratchBytes{0};
std::atomic<UINT64> recordedLargeComputeBytes{0};

struct RecordedStreamBuffer
{
	ComPtr<ID3D12Resource> resource;
	UINT64 bytes = 0;
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
	bool used = false;
	unsigned idleResets = 0;
	D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON;
};

bool ReserveRecordedScratchBytes(std::atomic<UINT64> &total, UINT64 bytes, UINT64 limit)
{
	UINT64 current = total.load(std::memory_order_relaxed);
	do {
		if (bytes > limit - current)
			return false;
	} while (!total.compare_exchange_weak(current, current + bytes, std::memory_order_relaxed));
	return true;
}

class RecordedStreamBuffers final : public Microsoft::WRL::RuntimeClass<
	Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown>
{
public:
	RecordedStreamBuffers() { recordedStreamPools.fetch_add(1, std::memory_order_relaxed); }
	~RecordedStreamBuffers()
	{
		recordedScratchBytes.fetch_sub(allocatedBytes, std::memory_order_relaxed);
		recordedLargeComputeBytes.fetch_sub(largeAllocatedBytes, std::memory_order_relaxed);
		recordedStreamPools.fetch_sub(1, std::memory_order_relaxed);
	}

	ComPtr<ID3D12Resource> Acquire(ID3D12Device *device, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
		D3D12_RESOURCE_STATES initialState)
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawAcquireStreamBuffer);
		const bool stream = flags == D3D12_RESOURCE_FLAG_NONE && initialState == D3D12_RESOURCE_STATE_COMMON;
		const bool drawArguments = initialState == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
		const UINT64 allocationBytes = AlignedBytes(bytes);
		// Stream Output and its SRV use the requested byte count, so they can
		// share backing buffers across different index counts. Keep the UAV
		// path's exact-width allocation contract.
		const UINT64 capacity = stream ? allocationBytes : bytes;
		auto position = entries.end();
		for (auto it = entries.begin(); it != entries.end(); ++it) {
			if (it->used || it->flags != flags || it->initialState != initialState || it->bytes < capacity)
				continue;
			if (it->bytes == capacity) {
				position = it;
				break;
			}
			if (stream && (position == entries.end() || it->bytes < position->bytes))
				position = it;
		}
		if (position != entries.end()) {
			position->used = true;
			if (allocationBytes > MaximumBytes)
				DX12_PROF_COUNT("Rm.RecordingLargeComputeBufferReused");
			DX12_PROF_COUNT(drawArguments ? "Rm.RecordingDrawArgumentPageReused" :
				stream ? "Rm.DirectDrawStreamBufferReused" : "Rm.RecordingComputeBufferReused");
			return position->resource;
		}
		if (allocationBytes > MaximumBytes)
			return AllocateLargeComputeBuffer(device, capacity, allocationBytes, flags);
		const UINT64 regularBytes = allocatedBytes - additionalStreamBytes;
		const bool useAdditional = allocationBytes > MaximumBytes - regularBytes;
		constexpr UINT64 additionalLimit = 2 * 1024 * 1024;
		if (entries.size() - largeEntries >= 32 ||
			(useAdditional && (!stream || allocationBytes > additionalLimit - additionalStreamBytes))) {
			DX12_PROF_COUNT("Rm.RecordedStreamAllocatorBudgetMisses");
			return {};
		}
		constexpr UINT64 maximumTotalBytes = 64 * 1024 * 1024;
		if (!ReserveRecordedScratchBytes(recordedScratchBytes, allocationBytes, maximumTotalBytes)) {
			DX12_PROF_COUNT("Rm.RecordedStreamTotalBudgetMisses");
			return {};
		}
		auto resource = AllocateVertexStreamBuffer(device, capacity, D3D12_HEAP_TYPE_DEFAULT, initialState, flags);
		if (resource) {
			allocatedBytes += allocationBytes;
			if (useAdditional) {
				additionalStreamBytes += allocationBytes;
				DX12_PROF_COUNT("Rm.RecordedStreamAdditionalBuffers");
			}
			entries.push_back({resource, capacity, flags, true, 0, initialState});
			if (drawArguments)
				DX12_PROF_COUNT("Rm.RecordingDrawArgumentPageAllocated");
		} else {
			recordedScratchBytes.fetch_sub(allocationBytes, std::memory_order_relaxed);
		}
		return resource;
	}

	void Reset()
	{
		for (auto &entry : entries) {
			if (entry.bytes > MaximumBytes)
				entry.idleResets = entry.used ? 0 : entry.idleResets + 1;
			entry.used = false;
		}
		if (largeEntries) {
			std::erase_if(entries, [this](const RecordedStreamBuffer &entry) {
				if (entry.bytes <= MaximumBytes || entry.idleResets < 6)
					return false;
				const UINT64 reserved = AlignedBytes(entry.bytes);
				largeAllocatedBytes -= reserved;
				--largeEntries;
				recordedLargeComputeBytes.fetch_sub(reserved, std::memory_order_relaxed);
				return true;
			});
		}
	}

	static constexpr UINT64 MaximumBytes = 4 * 1024 * 1024;
	static constexpr UINT64 MaximumComputeBufferBytes = 16 * 1024 * 1024;

private:
	static UINT64 AlignedBytes(UINT64 bytes)
	{
		constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		return (bytes + alignment - 1) & ~(alignment - 1);
	}

	ComPtr<ID3D12Resource> AllocateLargeComputeBuffer(ID3D12Device *device, UINT64 capacity, UINT64 bytes,
		D3D12_RESOURCE_FLAGS flags)
	{
		constexpr UINT64 maximumAllocatorBytes = 32 * 1024 * 1024;
		constexpr UINT64 maximumTotalBytes = 192 * 1024 * 1024;
		if (bytes > maximumAllocatorBytes - largeAllocatedBytes ||
			!ReserveRecordedScratchBytes(recordedLargeComputeBytes, bytes, maximumTotalBytes)) {
			DX12_PROF_COUNT("Rm.RecordingLargeComputeBufferBudgetMisses");
			return {};
		}
		auto resource = AllocateVertexStreamBuffer(device, capacity, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_COMMON, flags);
		if (resource) {
			entries.push_back({resource, capacity, flags, true});
			largeAllocatedBytes += bytes;
			++largeEntries;
			DX12_PROF_COUNT("Rm.RecordingLargeComputeBufferAllocated");
		} else {
			recordedLargeComputeBytes.fetch_sub(bytes, std::memory_order_relaxed);
		}
		return resource;
	}

	UINT64 allocatedBytes = 0;
	UINT64 additionalStreamBytes = 0;
	UINT64 largeAllocatedBytes = 0;
	size_t largeEntries = 0;
	std::vector<RecordedStreamBuffer> entries;
};

ComPtr<RecordedStreamBuffers> FindRecordedStreamBuffers(ID3D12CommandAllocator *allocator)
{
	ComPtr<RecordedStreamBuffers> result;
	IUnknown *owner = nullptr;
	UINT bytes = sizeof(owner);
	if (SUCCEEDED(allocator->GetPrivateData(recordedStreamBuffersKey, &bytes, &owner)) && owner)
		result.Attach(static_cast<RecordedStreamBuffers *>(owner));
	return result;
}

ComPtr<ID3D12Resource> AcquireRecordedStreamBuffer(ID3D12Device *device, const DX12SimulateContext &runtime, UINT64 bytes,
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE,
	D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON)
{
	auto *allocator = runtime.recordingAllocator;
	const UINT64 limit = flags == D3D12_RESOURCE_FLAG_NONE ?
		RecordedStreamBuffers::MaximumBytes : RecordedStreamBuffers::MaximumComputeBufferBytes;
	if (!allocator || !bytes || bytes > limit)
		return {};
	// Each allocator permits one recorder at a time. Keep every slot distinct
	// until Reset so a closed list can be submitted again or in a different order.
	auto pool = FindRecordedStreamBuffers(allocator);
	if (!pool) {
		pool = Microsoft::WRL::Make<RecordedStreamBuffers>();
		if (!pool || FAILED(allocator->SetPrivateDataInterface(recordedStreamBuffersKey, pool.Get())))
			return {};
	}
	return pool->Acquire(device, bytes, flags, initialState);
}

ComPtr<ID3D12Resource> CopyKnownVertexStream(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, const D3D12_VERTEX_BUFFER_VIEW &view)
{
	DX12BufferResourceSummary source{};
	D3D12_RESOURCE_STATES sourceState{};
	if (!DX12ResolveBufferResourceByGpuVa(view.BufferLocation, view.SizeInBytes, &source) ||
		!source.resource || !DX12GetBufferSnapshotReadState(list, source, sourceState) ||
		!(sourceState & D3D12_RESOURCE_STATE_COPY_SOURCE))
		return {};

	DX12_PROF_STAGE_SCOPE(DirectDrawCopyVertexRows);
	auto output = AllocateVertexStreamBuffer(device, view.SizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_COPY_DEST);
	if (!output)
		return {};

	auto *from = DX12WrapperRuntimeUtils::UnwrapResource(source.resource);
	auto *to = DX12WrapperRuntimeUtils::UnwrapResource(output.Get());
	DX12InternalReplayScope replay;
	const DX12GpuTimeline::Scope gpu(list, DX12GpuTimeline::Kind::ModVertexSample, L"copy vb", view.SizeInBytes);
	list->CopyBufferRegion(to, 0, from, source.resourceOffset, view.SizeInBytes);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {to, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
	list->ResourceBarrier(1, &barrier);

	source.resource->AddRef();
	RetirePreSkinResourceForCommandList(list, source.resource);
#ifdef PROJECTBUNNY_DX12_AUDIT
	DX12DirectDraw::auditedVertexSampleCopies.fetch_add(1, std::memory_order_relaxed);
#endif
	DX12_PROF_COUNT("Rm.DirectDrawVertexStreamsCopied");
	return output;
}

bool CreateVertexStreamProgram(ID3D12Device *device, VertexStreamProgram &program, bool indexed)
{
	constexpr std::string_view vertexShader = R"(
		struct Vertex { float3 position : POSITION; float3 normal : NORMAL; float4 tangent : TANGENT; };
		struct Sample { Vertex row; float4 clip : SV_Position; };
		Sample main(Vertex v) { Sample s; s.row = v; s.clip = float4(v.position, 1); return s; }
	)";
	constexpr std::string_view indexShader = R"(
		struct Sample { uint index : TEXCOORD; float4 clip : SV_Position; };
		Sample main(uint index : SV_VertexID) { Sample s; s.index = index; s.clip = float4(0, 0, 0, 1); return s; }
	)";
	const auto shader = indexed ? indexShader : vertexShader;
	ComPtr<ID3DBlob> bytecode;
	if (device->GetNodeCount() != 1 || FAILED(D3DCompile(shader.data(), shader.size(), nullptr, nullptr, nullptr,
		"main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bytecode, nullptr)))
		return false;
	D3D12_ROOT_SIGNATURE_DESC root{};
	root.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
	ComPtr<ID3DBlob> serialized;
	if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr)) ||
		FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&program.root))))
		return false;
	constexpr D3D12_INPUT_ELEMENT_DESC input[]{
		{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TANGENT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	};
	constexpr D3D12_SO_DECLARATION_ENTRY output[]{
		{0, "POSITION", 0, 0, 3, 0}, {0, "NORMAL", 0, 0, 3, 0}, {0, "TANGENT", 0, 0, 4, 0},
	};
	constexpr D3D12_SO_DECLARATION_ENTRY indexOutput{0, "TEXCOORD", 0, 0, 1, 0};
	const UINT stride = indexed ? sizeof(UINT) : 40;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &pipeline);
	pipeline.pRootSignature = program.root.Get();
	pipeline.VS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
	pipeline.StreamOutput = {indexed ? &indexOutput : output, indexed ? 1u : ARRAYSIZE(output),
		&stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
	pipeline.SampleMask = UINT_MAX;
	pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pipeline.NumRenderTargets = 0;
	if (!indexed)
		pipeline.InputLayout = {input, ARRAYSIZE(input)};
	pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
	pipeline.SampleDesc.Count = 1;
	const HRESULT created = DX12DeviceHooks::CreateGraphicsPipelineStateOriginal(device, &pipeline, IID_PPV_ARGS(&program.pipeline));
	if (FAILED(created)) {
		DX12_LOG_FLUSH("DX12VertexStreamSample", "status=pipeline_creation_failed,hr=0x%08lx", static_cast<unsigned long>(created));
		return false;
	}
	program.zero = AllocateVertexStreamBuffer(device, sizeof(UINT64), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	void *mapped = nullptr;
	const D3D12_RANGE noReads{0, 0};
	if (!program.zero || FAILED(program.zero->Map(0, &noReads, &mapped)))
		return false;
	std::memset(mapped, 0, sizeof(UINT64));
	const D3D12_RANGE written{0, sizeof(UINT64)};
	program.zero->Unmap(0, &written);
	program.device = device;
	return true;
}

struct DirectTexturePassSample
{
	const ID3D12PipelineState *pipeline = nullptr;
	const ID3D12RootSignature *root = nullptr;
	const char *result = nullptr;
	UINT slot = 0;
	D3D12_SHADER_VISIBILITY stage = D3D12_SHADER_VISIBILITY_ALL;
	bool operator==(const DirectTexturePassSample &) const = default;
};

DX12DirectDrawPassLayout ReadPassLayout(ID3D12PipelineState *pipeline)
{
	DX12DirectDrawPassLayout layout;
	std::vector<unsigned char> pixelShader;
	AcquireSRWLockShared(&gModLock);
	const auto pso = gPsoRecords.find(pipeline);
	if (pso != gPsoRecords.end() && pso->second.kind == DX12PsoKind::Graphics) {
		const auto &desc = pso->second.graphicsDesc;
		layout.colorTargets = desc.NumRenderTargets;
		layout.depthFormat = desc.DSVFormat;
		layout.depthWrite = desc.DepthStencilState.DepthWriteMask;
		pixelShader = pso->second.psBytecode;
	}
	ReleaseSRWLockShared(&gModLock);
	ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if (pixelShader.empty() || FAILED(Bunny::DX12CustomShaderCompile::Reflect(
			pixelShader.data(), pixelShader.size(), &reflection)) || FAILED(reflection->GetDesc(&desc)))
		return layout;
	for (UINT index = 0; index < desc.BoundResources; ++index) {
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if (FAILED(reflection->GetResourceBindingDesc(index, &binding)))
			return layout;
		if (binding.Space || binding.Type != D3D_SIT_TEXTURE || binding.BindPoint >= 64)
			continue;
		const UINT count = binding.BindCount ? (std::min)(binding.BindCount, 64u - binding.BindPoint) :
			64u - binding.BindPoint;
		for (UINT offset = 0; offset < count; ++offset)
			layout.pixelTextures |= UINT64{1} << (binding.BindPoint + offset);
	}
	layout.pixelReflected = true;
	return layout;
}

struct CachedPassLayout
{
	ID3D12PipelineState *pipeline = nullptr;
	UINT64 retirementVersion = 0;
	DX12DirectDrawPassLayout layout;
};

std::mutex gPassLayoutCacheMutex;
UINT64 gPassLayoutCacheRetirement = 0;
std::unordered_map<ID3D12PipelineState *, DX12DirectDrawPassLayout> gPassLayoutCache;

const DX12RootSignatureSummary *GraphicsSrvLayout(ID3D12RootSignature *root)
{
	if (!root)
		return nullptr;
	static thread_local ComPtr<ID3D12RootSignature> cachedRoot;
	static thread_local DX12RootSignatureSummary layout;
	if (cachedRoot.Get() != root) {
		if (!DX12GetRootSignatureSummary(root, &layout) || !layout.parsed) {
			cachedRoot.Reset();
			return nullptr;
		}
		cachedRoot = root;
	}
	return &layout;
}

void TraceDirectTexturePass(const DX12SimulateContext *state, UINT slot, D3D12_SHADER_VISIBILITY stage,
	const char *result)
{
#if DX12_TIMING_BUILD
	if (!state || !DX12DiagProf::Enabled() || !DX12DiagLog::DebugEnabled())
		return;
	const auto generation = DX12ModGetReloadGenerationFast();
	static thread_local UINT64 sampledGeneration = 0;
	static thread_local size_t cursor = 0;
	static thread_local std::array<DirectTexturePassSample, 32> samples;
	if (sampledGeneration != generation) {
		samples = {};
		cursor = 0;
		sampledGeneration = generation;
	}
	const DirectTexturePassSample sample{state->pipelineState, state->graphicsRootSignature, result, slot, stage};
	if (std::find(samples.begin(), samples.end(), sample) != samples.end())
		return;
	samples[cursor++ % samples.size()] = sample;
	DX12PsoShaderInfo shaders{};
	const bool shaderInfo = DX12GetPipelineStateShaderInfo(state->pipelineState, &shaders);
	DX12RootSignatureSummary root{};
	const bool rootInfo = DX12GetRootSignatureSummary(state->graphicsRootSignature, &root);
	const auto layout = DX12GetDirectDrawPassLayout(state->pipelineState);
	DX12_LOG("DX12DirectTexturePass",
		"result=%s,stage=%u,slot=%u,pso=%p,psoIndex=%llu,hasShaderInfo=%d,vs=%016llx,ps=%016llx,hasPS=%d,"
		"root=%p,rootHash=%016llx,hasRootInfo=%d,colorTargets=%u,depthFormat=%u,depthWrite=%u,reflected=%d,psTextures=%016llx",
		result, static_cast<UINT>(stage), slot, state->pipelineState,
		static_cast<unsigned long long>(shaders.psoIndex), shaderInfo ? 1 : 0,
		static_cast<unsigned long long>(shaders.vs), static_cast<unsigned long long>(shaders.ps), shaders.hasPS ? 1 : 0,
		state->graphicsRootSignature, static_cast<unsigned long long>(root.hash), rootInfo ? 1 : 0,
		layout.colorTargets, layout.depthFormat, layout.depthWrite, layout.pixelReflected ? 1 : 0,
		static_cast<unsigned long long>(layout.pixelTextures));
#endif
}

} // namespace

void DX12ForgetDirectDrawVariants(ID3D12PipelineState *pipeline, UINT64 lastIndex)
{
	std::lock_guard lock(variantLock);
	std::erase_if(variants, [=](const auto &variant) {
		return variant->original == pipeline && variant->originalIndex <= lastIndex;
	});
}

DX12DirectDrawPassLayout DX12GetDirectDrawPassLayout(ID3D12PipelineState *pipeline)
{
	if (!pipeline)
		return {};
	static constexpr size_t kTlsPassLayoutSlots = 128;
	static thread_local std::array<CachedPassLayout, kTlsPassLayoutSlots> cache{};
	const UINT64 retirement = DX12PipelineRetirementVersion();
	const uintptr_t ptr = reinterpret_cast<uintptr_t>(pipeline);
	const size_t slot = ((ptr >> 4) ^ (ptr >> 11)) & (kTlsPassLayoutSlots - 1);
	auto &entry = cache[slot];
	if (entry.pipeline == pipeline && entry.retirementVersion == retirement)
		return entry.layout;
	{
		std::lock_guard lock(gPassLayoutCacheMutex);
		if (gPassLayoutCacheRetirement < retirement) {
			gPassLayoutCache.clear();
			gPassLayoutCacheRetirement = retirement;
		}
		if (gPassLayoutCacheRetirement == retirement) {
			if (const auto it = gPassLayoutCache.find(pipeline); it != gPassLayoutCache.end()) {
				entry.pipeline = pipeline;
				entry.retirementVersion = retirement;
				entry.layout = it->second;
				return entry.layout;
			}
		}
	}
	const DX12DirectDrawPassLayout computed = ReadPassLayout(pipeline);
	if (DX12PipelineRetirementVersion() == retirement) {
		std::lock_guard lock(gPassLayoutCacheMutex);
		if (gPassLayoutCacheRetirement < retirement) {
			gPassLayoutCache.clear();
			gPassLayoutCacheRetirement = retirement;
		}
		if (gPassLayoutCacheRetirement == retirement) {
			gPassLayoutCache.emplace(pipeline, computed);
			entry.pipeline = pipeline;
			entry.retirementVersion = retirement;
			entry.layout = computed;
		}
	}
	return computed;
}

bool DX12GraphicsSrvStageDenied(ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage)
{
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->srvObservations[0].HasSignature(DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed)))
		return false;
	const auto *layout = GraphicsSrvLayout(state->graphicsRootSignature);
	return layout && (layout->flags & DX12ShaderStageAccess(stage).second);
}

bool DX12QueueDirectDrawTexture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const Bunny::CommandListTarget &target, const std::wstring &resourceName, UINT64 generation,
	std::shared_ptr<DX12DirectDrawPatchList> &patches, bool *outSlotAbsentInRoot)
{
	if (outSlotAbsentInRoot)
		*outSlotAbsentInRoot = false;
	const bool repeatWork = DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::RepeatRecordingWork);
	// A failed first assignment still creates an empty ordered snapshot,
	// which is distinct from using shared replacement bindings.
	if (repeatWork || !patches)
		DX12WriteDirectDrawPatches(patches);
	DX12_PROF_STAGE_SCOPE(DirectDrawQueueTextureByLayout);
	if (!device || target.kind != Bunny::CommandListTargetKind::ShaderResource ||
		!Bunny::IsGraphicsShaderStage(target.stage))
		return false;
	const auto [stage, denied] = DX12ShaderStageAccess(target.stage);
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	const auto reject = [&](const char *reason) {
		TraceDirectTexturePass(state, target.slot, stage, reason);
		return false;
	};
	if (!state || !state->graphicsRootSignature)
		return reject("root_or_heap_unbound");
	const auto epoch = DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed);
	const auto &observed = state->srvObservations[0];
	if (!observed.HasSignature(epoch))
		return reject("root_or_heap_unobserved");
	const auto *layout = GraphicsSrvLayout(state->graphicsRootSignature);
	if (!layout)
		return reject("root_layout_unavailable");
	if (layout->flags & denied)
		return reject("stage_access_denied");
	const bool hasHeap = state->cbvSrvUavHeap && observed.heap;
	const UINT reservedLogicalCount = hasHeap ? DX12DirectDraw::GetLogicalHeapCount(state->cbvSrvUavHeap) : 0;
	const UINT logicalCount = reservedLogicalCount ? reservedLogicalCount :
		(hasHeap && DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) ?
			state->cbvSrvUavHeap->GetDesc().NumDescriptors : 0);
	const UINT stride = logicalCount ? device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) : 0;
	const UINT64 heapStart = logicalCount ? state->cbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
	DX12CurrentShaderResourceBinding binding;
	bool slotDeclared = false;
	for (const auto &parameter : layout->parameters) {
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
			(parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
			parameter.shaderVisibility != stage) ||
			parameter.rootParameterIndex >= MaxRootParameters)
			continue;
		const auto &table = state->graphicsRootTables[parameter.rootParameterIndex];
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.registerSpace != 0 ||
				target.slot < range.baseShaderRegister || target.slot - range.baseShaderRegister >= range.numDescriptors)
				continue;
			slotDeclared = true;
			if (!logicalCount || !observed.CanRead(epoch, parameter.rootParameterIndex, false) ||
				!table.valid || table.baseDescriptor.ptr < heapStart || !stride ||
				(table.baseDescriptor.ptr - heapStart) % stride != 0)
				continue;
			const UINT64 offset = UINT64(range.effectiveOffset) + target.slot - range.baseShaderRegister;
			if ((table.baseDescriptor.ptr - heapStart) / stride + offset >= logicalCount)
				return reject("slot_outside_native_heap");
			if (binding.tableHeap)
				return reject("ambiguous_slot");
			binding.rootParameterIndex = parameter.rootParameterIndex;
			binding.rangeIndex = range.rangeIndex;
			binding.shaderVisibility = parameter.shaderVisibility;
			binding.shaderRegister = target.slot;
			binding.descriptorOffset = static_cast<UINT>(offset);
			binding.tableGpuStart = table.baseDescriptor;
			binding.tableHeap = state->cbvSrvUavHeap;
		}
	}
	if (!slotDeclared) {
		if (outSlotAbsentInRoot)
			*outSlotAbsentInRoot = true;
		return reject("slot_not_declared");
	}
	if (!state->cbvSrvUavHeap)
		return reject("root_or_heap_unbound");
	if (!observed.heap)
		return reject("root_or_heap_unobserved");
	if (!logicalCount)
		return reject("heap_not_reserved");
	if (!binding.tableHeap)
		return reject("slot_table_unbound");
	const auto view = !_wcsicmp(resourceName.c_str(), L"null") ?
		DX12DrawTextureCaptureUtils::NullView(device, list, target, nullptr, generation) :
		DX12DdsTextureLoadUtils::LoadDrawTextureView(device, list, resourceName, nullptr, true);
	if (!view)
		return reject("mod_texture_unavailable");
	const bool supported2d = view->desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
		(!view->resource || view->resource->GetDesc().DepthOrArraySize == 1);
	const bool supported2dArray = view->desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
		(!view->resource || view->resource->GetDesc().DepthOrArraySize >= 1);
	if (!supported2d && !supported2dArray)
		return reject("mod_texture_layout_unsupported");
	Patch patch;
	patch.binding = binding;
	patch.replacementCpu = view->cpu;
	patch.textureView = view;
	patch.replacementViewFormat = view->desc.Format;
	patch.layoutOnlyStage = stage;
	StoreDirectDrawTexturePatch(patches, std::move(patch), repeatWork);
	TraceDirectTexturePass(state, target.slot, stage, "queued");
	return true;
}

class DX12DirectDrawBatch
{
public:
	bool tablesOnly = false;
	size_t slotStride = 0;
	std::shared_ptr<const Variant> pipeline;
	ComPtr<ID3D12PipelineState> original;
	std::vector<OriginalGraphicsTable> originalTables;
	std::vector<RootDescriptorState> originalDescriptors;
	std::vector<RootConstantsState> originalConstants;
	std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> replacements;
#ifdef PROJECTBUNNY_DX12_AUDIT
	size_t reusedRows = 0;
#endif

	void ResetForReuse()
	{
		tablesOnly = false;
		slotStride = 0;
		pipeline.reset();
		original.Reset();
		originalTables.clear();
		originalDescriptors.clear();
		originalConstants.clear();
		replacements.clear();
#ifdef PROJECTBUNNY_DX12_AUDIT
		reusedRows = 0;
#endif
	}

	void CaptureOriginalArguments(const CommandListBindingState &snapshot)
	{
		for (UINT root = 0; root < MaxRootParameters; ++root) {
			if (snapshot.graphicsTables[root].valid)
				originalTables.push_back({root, snapshot.graphicsTables[root].baseDescriptor});
			if (snapshot.graphicsRootDescriptors[root].valid)
				originalDescriptors.push_back(snapshot.graphicsRootDescriptors[root]);
			if (snapshot.graphicsRootConstants[root].valid)
				originalConstants.push_back(snapshot.graphicsRootConstants[root]);
		}
	}

	void CaptureOriginalArgumentsFromRuntime(const DX12SimulateContext &runtime)
	{
		unsigned long bit = 0;
		UINT64 mask = runtime.graphicsRootTableValidMask;
		while (_BitScanForward64(&bit, mask)) {
			mask &= mask - 1;
			if (bit < MaxRootParameters && runtime.graphicsRootTables[bit].valid)
				originalTables.push_back({static_cast<UINT>(bit), runtime.graphicsRootTables[bit].baseDescriptor});
		}
		mask = runtime.graphicsRootDescriptorValidMask;
		while (_BitScanForward64(&bit, mask)) {
			mask &= mask - 1;
			if (bit < MaxRootParameters && runtime.graphicsRootDescriptors[bit].valid)
				originalDescriptors.push_back(runtime.graphicsRootDescriptors[bit]);
		}
		mask = runtime.graphicsRootConstantValidMask;
		while (_BitScanForward64(&bit, mask)) {
			mask &= mask - 1;
			if (bit < MaxRootParameters && runtime.graphicsRootConstants[bit].valid)
				originalConstants.push_back(runtime.graphicsRootConstants[bit]);
		}
	}

	void ApplyOriginalArguments(ID3D12GraphicsCommandList *list) const
	{
		{
			DX12_PROF_STAGE_SCOPE(DirectDrawBindOriginalTables);
			DX12_PROF_ADD_ITEMS("Rm.DirectDrawOriginalTableBindings", originalTables.size());
			for (const auto &table : originalTables)
				list->SetGraphicsRootDescriptorTable(table.root, table.handle);
		}
		DX12_PROF_STAGE_SCOPE(DirectDrawBindRootValues);
		for (const auto &descriptor : originalDescriptors) {
			if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
				list->SetGraphicsRootConstantBufferView(descriptor.rootParameterIndex, descriptor.address);
			else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_SRV)
				list->SetGraphicsRootShaderResourceView(descriptor.rootParameterIndex, descriptor.address);
			else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_UAV)
				list->SetGraphicsRootUnorderedAccessView(descriptor.rootParameterIndex, descriptor.address);
		}
		for (const auto &constants : originalConstants) {
			for (UINT begin = 0; begin < constants.maxSet;) {
				if (!constants.valueValid[begin]) {
					++begin;
					continue;
				}
				UINT end = begin + 1;
				while (end < constants.maxSet && constants.valueValid[end])
					++end;
				list->SetGraphicsRoot32BitConstants(constants.rootParameterIndex, end - begin,
					constants.values + begin, begin);
				begin = end;
			}
		}
	}
};

static ComPtr<ID3D12Resource> RecordIaStream(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12SimulateContext &runtime, const D3D12_VERTEX_BUFFER_VIEW *view, UINT first, UINT count, UINT64 bytes)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawStreamOutputVertexRows);
	static thread_local std::array<VertexStreamProgram, 2> programs;
	const bool indexed = view == nullptr;
	auto &program = programs[indexed ? 1 : 0];
	if (program.device.Get() != device) {
		VertexStreamProgram created;
		if (!CreateVertexStreamProgram(device, created, indexed)) {
			DX12_LOG_FLUSH("DX12VertexStreamSample", "status=program_creation_failed");
			return {};
		}
		program = std::move(created);
	}
	const UINT64 counterOffset = (bytes + 7) & ~UINT64{7};
	const UINT64 outputBytes = counterOffset + sizeof(UINT64);
	auto output = AcquireRecordedStreamBuffer(device, runtime, outputBytes);
	if (!output) {
		DX12_PROF_COUNT("Rm.DirectDrawStreamOverflowCreates");
		output = AllocateVertexStreamBuffer(device, outputBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_COPY_DEST);
	}
	static thread_local CommandListBindingState snapshot;
	if (!output || !DX12BindingTracker::SnapshotBindingState(list, &snapshot))
		return {};
	DX12DirectDrawBatch arguments;
	arguments.CaptureOriginalArguments(snapshot);
	const auto vb = runtime.ia.vertexBuffers[0];
	const auto topology = runtime.ia.primitiveTopology;
	const auto root = runtime.graphicsRootSignature;
	const auto pso = runtime.BoundPipeline();
	const UINT64 outputAddress = output->GetGPUVirtualAddress();
	const D3D12_STREAM_OUTPUT_BUFFER_VIEW target{outputAddress, bytes, outputAddress + counterOffset};
	const D3D12_STREAM_OUTPUT_BUFFER_VIEW unbound{};
	DX12InternalReplayScope replay;
	const DX12GpuTimeline::Scope gpu(list, indexed ? DX12GpuTimeline::Kind::ModIndexSample :
		DX12GpuTimeline::Kind::ModVertexSample, L"Stream Output", count, first, bytes);
	// For a pooled buffer, the first copy promotes COMMON to COPY_DEST.
	// Buffers decay to COMMON after the submitted command lists finish.
	list->CopyBufferRegion(output.Get(), counterOffset, program.zero.Get(), 0, sizeof(UINT64));
	D3D12_RESOURCE_BARRIER transition{};
	transition.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT};
	list->ResourceBarrier(1, &transition);
	list->SetPipelineState(program.pipeline.Get());
	list->SetGraphicsRootSignature(program.root.Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
	if (view)
		list->IASetVertexBuffers(0, 1, view);
	list->SOSetTargets(0, 1, &target);
	if (indexed)
		list->DrawIndexedInstanced(count, 1, first, 0, 0);
	else
		list->DrawInstanced(count, 1, first, 0);
	list->SOSetTargets(0, 1, &unbound);
	if (view)
		list->IASetVertexBuffers(0, 1, &vb);
	list->IASetPrimitiveTopology(topology);
	list->SetPipelineState(pso);
	list->SetGraphicsRootSignature(root);
	arguments.ApplyOriginalArguments(list);
	transition.Transition.StateBefore = D3D12_RESOURCE_STATE_STREAM_OUT;
	transition.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	list->ResourceBarrier(1, &transition);
	for (IUnknown *keep : {static_cast<IUnknown *>(program.root.Get()),
		static_cast<IUnknown *>(program.pipeline.Get()), static_cast<IUnknown *>(program.zero.Get())})
		DX12RetainRecordedPipelineObject(list, &runtime, keep);
	DX12_PROF_COUNT(indexed ? "Rm.DrawIndexStreamsSampled" : "Rm.DirectDrawVertexStreamsSampled");
	return output;
}

static DX12SimulateContext *CanRecordIaStream(ID3D12GraphicsCommandList *list)
{
	auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	return runtime && runtime->streamOutputTracked && !runtime->streamOutputMask &&
		runtime->independentComputeAllowed && runtime->graphicsRootSignature && runtime->pipelineState &&
		runtime->ia.primitiveTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ? runtime : nullptr;
}

ComPtr<ID3D12Resource> DX12SampleDrawVertexRows(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const D3D12_VERTEX_BUFFER_VIEW &view)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawSampleVertexRows);
	device = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	constexpr UINT rowBytes = 40;
	auto *runtime = CanRecordIaStream(list);
	if (!runtime || !runtime->ia.hasVertexBuffer[0] || !view.BufferLocation ||
		!view.SizeInBytes || view.StrideInBytes != rowBytes || view.SizeInBytes % rowBytes)
		return {};
	if (auto output = CopyKnownVertexStream(device, list, view))
		return output;
	return RecordIaStream(device, list, *runtime, &view, 0, view.SizeInBytes / rowBytes, view.SizeInBytes);
}

ComPtr<ID3D12Resource> DX12SampleDrawIndices(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	UINT firstIndex, UINT indexCount)
{
	device = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	auto *runtime = CanRecordIaStream(list);
	if (!runtime || !runtime->ia.hasIndexBuffer || !runtime->ia.indexBuffer.BufferLocation || !indexCount)
		return {};
	const auto &ib = runtime->ia.indexBuffer;
	const UINT available = migoto::IndexCount(ib.SizeInBytes, 0, ib.Format);
	if (firstIndex > available || indexCount > available - firstIndex)
		return {};
	return RecordIaStream(device, list, *runtime, nullptr, firstIndex, indexCount, UINT64{indexCount} * sizeof(UINT));
}

void DX12ResetRecordedStreamBuffers(ID3D12CommandAllocator *allocator)
{
	if (recordedStreamPools.load(std::memory_order_relaxed)) {
		if (auto pool = FindRecordedStreamBuffers(allocator))
			pool->Reset();
	}
}

ComPtr<ID3D12Resource> DX12AcquireRecordedComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list, UINT64 bytes)
{
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	return runtime ? AcquireRecordedStreamBuffer(device, *runtime, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) :
		ComPtr<ID3D12Resource>{};
}

ComPtr<ID3D12Resource> DX12AcquireRecordedDrawArgumentPage(ID3D12Device *device, ID3D12GraphicsCommandList *list)
{
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	return runtime ? AcquireRecordedStreamBuffer(device, *runtime, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) : ComPtr<ID3D12Resource>{};
}

#ifdef PROJECTBUNNY_DX12_AUDIT
ComPtr<ID3D12Resource> DX12AuditAcquireRecordedStreamBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list, UINT64 bytes)
{
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	return runtime ? AcquireRecordedStreamBuffer(device, *runtime, bytes) : ComPtr<ID3D12Resource>{};
}
#endif

namespace {
struct DirectDrawBatchPool
{
	static constexpr size_t kMaxPooledBatches = 64;
	std::mutex mutex;
	std::vector<std::unique_ptr<DX12DirectDrawBatch>> freeBatches;
};

const std::shared_ptr<DirectDrawBatchPool> &GetDirectDrawBatchPool()
{
	static const auto pool = std::make_shared<DirectDrawBatchPool>();
	return pool;
}

std::shared_ptr<DX12DirectDrawBatch> AcquireDirectDrawBatch()
{
	const auto &pool = GetDirectDrawBatchPool();
	std::unique_ptr<DX12DirectDrawBatch> item;
	{
		std::lock_guard<std::mutex> lock(pool->mutex);
		if (!pool->freeBatches.empty()) {
			item = std::move(pool->freeBatches.back());
			pool->freeBatches.pop_back();
		}
	}
	if (!item)
		item = std::make_unique<DX12DirectDrawBatch>();
	else
		item->ResetForReuse();
	std::weak_ptr<DirectDrawBatchPool> weakPool = pool;
	return std::shared_ptr<DX12DirectDrawBatch>(
		item.release(),
		[weakPool](DX12DirectDrawBatch *ptr) {
			if (!ptr)
				return;
			ptr->ResetForReuse();
			if (auto p = weakPool.lock()) {
				std::lock_guard<std::mutex> lock(p->mutex);
				if (p->freeBatches.size() < DirectDrawBatchPool::kMaxPooledBatches) {
					p->freeBatches.emplace_back(ptr);
					return;
				}
			}
			delete ptr;
		});
}
}

bool DX12PrepareDirectDrawBatch(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	std::span<const DX12DirectDrawPatches> patches, DX12OrderedDrawBatch &batch,
	ID3D12PipelineState *pipelineOverride)
{
	DX12_PROF_STAGE_SCOPE(DrawSrvPrepareDirectBatch);
	const auto reject = [](const char *counter) {
		CountDirectDrawRejection(counter);
		return false;
	};
	if (!DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed))
		return reject("Rm.DirectDrawSrvStartupDisabled");
	if (DX12FrameAnalysisState::CapturesDraws() || DX12Mcp::Tracing.load(std::memory_order_relaxed))
		return reject("Rm.DirectDrawSrvCaptureInProgress");
	auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!runtime)
		return reject("Rm.DirectDrawSrvNoRuntimeState");
	if (runtime->boundReplacement)
		return reject("Rm.DirectDrawSrvShaderReplacement");
	if (!runtime->cbvSrvUavHeap || !runtime->graphicsRootSignature || !runtime->pipelineState)
		return reject("Rm.DirectDrawSrvMissingBindings");
	if (!runtime->cbvSrvUavHeapHasReservedSlots) {
		if (runtime->cbvSrvUavHeap->GetDesc().NumDescriptors == D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
			DX12_PROF_COUNT("Rm.DirectDrawSrvUnreservedMillionSlotHeap");
		return reject("Rm.DirectDrawSrvNoReservedHeap");
	}
	DX12ModFlushDrawSrvReplacement(list);
	const auto &observed = runtime->srvObservations[0];
	const auto epoch = DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed);
	if (!observed.HasSignature(epoch) || !observed.heap)
		return reject("Rm.DirectDrawSrvUnobservedTable");
	const auto unobserved = runtime->graphicsRootTableValidMask & ~observed.roots;
	ID3D12DescriptorHeap *const heap = runtime->cbvSrvUavHeap;
	ID3D12RootSignature *const graphicsRootSig = runtime->graphicsRootSignature;
	ID3D12PipelineState *const effectivePso = pipelineOverride ? pipelineOverride : runtime->pipelineState;
	const bool isDerivedCallerPso = (pipelineOverride != nullptr && pipelineOverride != runtime->pipelineState);
	ComPtr<ReservedSrvSlots> reserved;
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawGetReservedSlots);
		reserved = GetSlots(heap);
	}
	if (!reserved) {
		if (heap->GetDesc().NumDescriptors == D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
			DX12_PROF_COUNT("Rm.DirectDrawSrvUnreservedMillionSlotHeap");
		return reject("Rm.DirectDrawSrvNoReservedHeap");
	}
	static thread_local std::vector<SlotKey> keys;
	keys.clear();
	// Consecutive draws can share an immutable ordered patch list. Compare
	// the exact span only inside this preparation, never across batches.
	const bool allowReuse = DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawReuseSrvRows);
	const auto repeatsPrevious = [&](size_t draw) {
		return allowReuse && draw && patches[draw].data() == patches[draw - 1].data() &&
			patches[draw].size() == patches[draw - 1].size();
	};
	for (size_t draw = 0; draw < patches.size(); ++draw) {
		if (repeatsPrevious(draw))
			continue;
		for (const auto &patch : patches[draw]) {
			if (patch.compute || patch.binding.rootDescriptor ||
				patch.binding.rootParameterIndex >= MaxRootParameters)
				return reject("Rm.DirectDrawSrvUnsupportedBinding");
			if (!patch.textureView)
				return reject("Rm.DirectDrawSrvMissingResource");
			if (patch.binding.tableHeap != heap)
				return reject("Rm.DirectDrawSrvHeapChanged");
			if (unobserved & (UINT64{1} << patch.binding.rootParameterIndex))
				return reject("Rm.DirectDrawSrvUnobservedTable");
			const auto &table = runtime->graphicsRootTables[patch.binding.rootParameterIndex];
			if (!table.valid || table.baseDescriptor.ptr != patch.binding.tableGpuStart.ptr)
				return reject("Rm.DirectDrawSrvTableChanged");
			keys.push_back(KeyFor(patch));
		}
	}
	if (keys.size() > 1) {
		std::sort(keys.begin(), keys.end(), [](const auto &a, const auto &b) {
			return std::tie(a.root, a.range, a.offset, a.reg, a.space, a.layoutOnlyStage, a.viewDimension) <
				std::tie(b.root, b.range, b.offset, b.reg, b.space, b.layoutOnlyStage, b.viewDimension);
		});
		keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	}
	if (keys.empty() || keys.size() > 64)
		return reject("Rm.DirectDrawSrvInvalidSlotCount");
	const UINT64 generation = DX12ModGetReloadGenerationFast();
	auto pipeline = ResolveVariant(device, effectivePso, graphicsRootSig, keys, generation, isDerivedCallerPso);
	if (!pipeline) {
		DX12_PROF_COUNT("Rm.DirectDrawSrvVariantUnavailable");
		return false;
	}
	auto result = AcquireDirectDrawBatch();
	result->pipeline = pipeline;
	result->original = effectivePso;
	if (pipeline->noOp) {
		result->tablesOnly = true;
		result->slotStride = 0;
		batch.direct = std::move(result);
#ifdef PROJECTBUNNY_DX12_AUDIT
		DX12DirectDraw::auditedBatches.fetch_add(1, std::memory_order_relaxed);
#endif
		DX12_PROF_COUNT("Rm.DirectDrawSrvBatches");
		return true;
	}
	if (unobserved) {
		// A signature switch would replay tables last seen before F10.
		// A validated one-slot table can be redirected in place without
		// disturbing any of the game's other root arguments.
		for (const auto &slot : pipeline->slots) {
			if (slot.targetRoot == UINT_MAX)
				continue;
			if (slot.targetRoot != slot.key.root || slot.key.offset)
				return reject("Rm.DirectDrawSrvUnobservedTable");
			result->originalTables.push_back({slot.key.root, runtime->graphicsRootTables[slot.key.root].baseDescriptor});
		}
		result->tablesOnly = true;
	}
	const size_t slotCount = pipeline->slots.size();
	result->slotStride = slotCount;
	result->replacements.resize(patches.size() * slotCount);
	static thread_local std::vector<ComPtr<ReservedSrvEntry>> slotLeases;
	slotLeases.clear();
	ClearLeasesGuard leasesGuard{slotLeases};
	const UINT stride = reserved->Stride(device);
	for (size_t draw = 0; draw < patches.size(); ++draw) {
		const size_t rowBase = draw * slotCount;
		if (slotCount && repeatsPrevious(draw)) {
			// slotLeases keeps the previous row's descriptors live until
			// ownership is transferred to the recording below.
			auto *row = result->replacements.data() + rowBase;
			std::copy_n(row - slotCount, slotCount, row);
#ifdef PROJECTBUNNY_DX12_AUDIT
			++result->reusedRows;
#endif
			continue;
		}
		for (size_t s = 0; s < slotCount; ++s) {
			const auto &slot = pipeline->slots[s];
			if (slot.targetRoot == UINT_MAX) {
				result->replacements[rowBase + s] = {0};
				continue;
			}
			const auto &table = runtime->graphicsRootTables[slot.key.root];
			D3D12_GPU_DESCRIPTOR_HANDLE handle{table.baseDescriptor.ptr + UINT64(slot.key.offset) * stride};
			const auto patch = std::find_if(patches[draw].begin(), patches[draw].end(),
				[&](const Patch &item) { return KeyFor(item) == slot.key; });
			if (patch != patches[draw].end()) {
				auto lease = reserved->Resolve(device, heap, *patch, handle);
				if (!lease)
					return reject("Rm.DirectDrawSrvSlotUnavailable");
				if (std::none_of(slotLeases.begin(), slotLeases.end(), [&](const auto &item) { return item.Get() == lease.Get(); }))
					slotLeases.push_back(std::move(lease));
			}
			result->replacements[rowBase + s] = handle;
		}
	}
	if (!result->tablesOnly)
		result->CaptureOriginalArgumentsFromRuntime(*runtime);
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawRetainBindings);
		RetainPreSkinDescriptorHeapForCommandList(list, heap);
		DX12RetainRecordedPipelineObject(list, runtime, heap);
		for (const auto &lease : slotLeases)
			RetainDirectDrawSlot(list, runtime, lease.Get());
		DX12RetainRecordedPipelineObject(list, runtime, pipeline->root.Get());
		DX12RetainRecordedPipelineObject(list, runtime, pipeline->pso.Get());
	}
	batch.direct = std::move(result);
	DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::DirectBatches>();
	if (isDerivedCallerPso)
		DX12PerfDiag::Counts::Mark<DX12PerfDiag::Counts::DerivedBatches>();
#ifdef PROJECTBUNNY_DX12_AUDIT
	DX12DirectDraw::auditedBatches.fetch_add(1, std::memory_order_relaxed);
#endif
	DX12_PROF_COUNT("Rm.DirectDrawSrvBatches");
	return true;
}

namespace {
	std::mutex gIndepBlockDetailMutex;
	std::string gIndepBlockDetail;
}

void DX12PerfDiagSetIndepCacheBlockDetail(std::wstring_view detail)
{
	std::string utf8;
	utf8.reserve((std::min)(detail.size(), size_t(128)));
	const size_t start = detail.size() > 120 ? detail.size() - 120 : 0;
	for (size_t i = start; i < detail.size(); ++i) {
		const wchar_t c = detail[i];
		if (c >= 0x20 && c <= 0x7e) {
			if (c == L'\\' || c == L'"')
				utf8.push_back('/');
			else
				utf8.push_back(static_cast<char>(c));
		} else {
			utf8.push_back('?');
		}
	}
	std::lock_guard lock(gIndepBlockDetailMutex);
	gIndepBlockDetail = std::move(utf8);
}

std::string DX12ModDirectDrawDiagJson(bool reset)
{
	std::string json = "{";
	auto loadCounter = [reset](std::atomic<UINT64> &a) -> UINT64 {
		return reset ? a.exchange(0, std::memory_order_relaxed) : a.load(std::memory_order_relaxed);
	};
	const auto metrics = DX12PerfDiag::Counts::ReadMetrics(reset);
	json += "\"direct_batches\":" + std::to_string(metrics[DX12PerfDiag::Counts::DirectBatches]);
	json += ",\"direct_derived_batches\":" + std::to_string(metrics[DX12PerfDiag::Counts::DerivedBatches]);
	json += ",\"direct_scoped_attempts\":" + std::to_string(metrics[DX12PerfDiag::Counts::ScopedAttempts]);
	json += ",\"direct_scoped_success\":" + std::to_string(metrics[DX12PerfDiag::Counts::ScopedSuccess]);
	json += ",\"legacy_ordered_calls\":" + std::to_string(metrics[DX12PerfDiag::Counts::LegacyOrdered]);
	json += ",\"indep_cache\":{";
	json += "\"hits\":" + std::to_string(metrics[DX12PerfDiag::Counts::IndependentHits]);
	json += ",\"stores\":" + std::to_string(metrics[DX12PerfDiag::Counts::IndependentStores]);
	json += ",\"valid_fails\":" + std::to_string(loadCounter(DX12PerfDiag::indepCacheValidFails));
	json += ",\"rebind_fails\":" + std::to_string(loadCounter(DX12PerfDiag::indepCacheRebindFails));
	json += ",\"blocked\":" + std::to_string(loadCounter(DX12PerfDiag::indepCacheBlocked));
	json += ",\"last_block_line\":" + std::to_string(loadCounter(DX12PerfDiag::indepCacheLastBlockLine));
	{
		std::lock_guard lock(gIndepBlockDetailMutex);
		json += ",\"last_block_detail\":\"" + gIndepBlockDetail + "\"";
		if (reset)
			gIndepBlockDetail.clear();
	}
	json += ",\"outer_skip\":" + std::to_string(loadCounter(DX12PerfDiag::indepCacheOuterSkip));
	json += ",\"last_skip_mask\":" + std::to_string(loadCounter(DX12PerfDiag::indepCacheLastSkipMask));
	json += "}";
	char hexBuf[32]{};
	std::snprintf(hexBuf, sizeof(hexBuf), "0x%08x",
		static_cast<unsigned>(loadCounter(DX12PerfDiag::variantBuildFailHr)));
	json += ",\"variant_fail_hr\":\"" + std::string(hexBuf) + "\"";
	json += ",\"variant_fail_stage\":" + std::to_string(loadCounter(DX12PerfDiag::variantBuildFailStage));
	json += ",\"variant_fail_reg\":" + std::to_string(loadCounter(DX12PerfDiag::variantBuildFailReg));
	json += ",\"variant_fail_typedim\":" + std::to_string(loadCounter(DX12PerfDiag::variantBuildFailTypeDim));
	json += ",\"rejections\":[";
	{
		std::lock_guard lock(gDirectDrawDiagMutex);
		bool first = true;
		for (const auto &[reason, entry] : gDirectDrawRejections) {
			if (!first)
				json += ",";
			first = false;
			char hrBuf[32]{};
			std::snprintf(hrBuf, sizeof(hrBuf), "0x%08x", static_cast<unsigned>(entry.lastHr));
			json += "{\"reason\":\"" + reason + "\",\"count\":" + std::to_string(entry.count) +
				",\"derived\":" + std::to_string(entry.derivedCount) +
				",\"slots\":" + std::to_string(entry.lastSlots) +
				",\"reg\":" + std::to_string(entry.lastFirstReg) +
				",\"hr\":\"" + std::string(hrBuf) + "\"}";
		}
		if (reset)
			gDirectDrawRejections.clear();
	}
	json += "]";
	DX12AppendVramDiagJson(json);
	{
		const auto st = LoadStaticTextureReplacementSnapshot();
		const size_t stCount = st ? st->byHash.size() : 0;
		const bool stEnabled = st && st->enabled;
		json += ",\"static_tex\":{";
		json += "\"gate\":" + std::to_string(DX12HasStaticTextureReplacements() ? 1 : 0);
		json += ",\"table_enabled\":" + std::to_string(stEnabled ? 1 : 0);
		json += ",\"table_entries\":" + std::to_string(stCount);
		json += ",\"cached_hashes\":" + std::to_string(gDX12CachedTextureHashCount.load(std::memory_order_relaxed));
		json += ",\"srv_recorded\":" + std::to_string(DX12StaticTexDiag::totalSrvRecorded.load(std::memory_order_relaxed));
		json += ",\"readback_alloc_mb\":" + std::to_string(DX12StaticTexDiag::readbackAllocBytes.load(std::memory_order_relaxed) >> 20);
		json += ",\"notify_matches\":" + std::to_string(DX12StaticTexDiag::notifyHashMatches.load(std::memory_order_relaxed));
		json += ",\"notify_pending_srvs\":" + std::to_string(DX12StaticTexDiag::notifyPendingSrvEntries.load(std::memory_order_relaxed));
		json += ",\"srv_rewrites\":" + std::to_string(DX12StaticTexDiag::srvRewritesApplied.load(std::memory_order_relaxed));
		json += ",\"dyn_matches\":" + std::to_string(DX12StaticTexDiag::dynHashMatches.load(std::memory_order_relaxed));
		json += ",\"pending_strips\":" + std::to_string(DX12StaticTexDiag::pendingStripsActive.load(std::memory_order_relaxed));
		json += "}";
	}
	json += "}";
	return json;
}

std::shared_ptr<DX12DirectDrawPatchList> DX12AcquireDirectDrawPatchList(
	const DX12DirectDrawPatchList *copyFrom)
{
	const auto &pool = GetDirectDrawPatchListPool();
	std::unique_ptr<DX12DirectDrawPatchList> list;
	{
		std::lock_guard<std::mutex> lock(pool->mutex);
		if (!pool->freeLists.empty()) {
			list = std::move(pool->freeLists.back());
			pool->freeLists.pop_back();
		}
	}
	if (!list) {
		list = std::make_unique<DX12DirectDrawPatchList>();
		if (!copyFrom)
			list->reserve(DirectDrawPatchListPool::kInitialReserve);
	}
	if (copyFrom) {
		list->reserve(copyFrom->size());
		*list = *copyFrom;
	} else {
		list->clear();
	}
	std::weak_ptr<DirectDrawPatchListPool> weakPool = pool;
	return std::shared_ptr<DX12DirectDrawPatchList>(
		list.release(),
		[weakPool](DX12DirectDrawPatchList *ptr) {
			RecycleDirectDrawPatchList(weakPool, ptr);
		});
}

bool DX12PrepareDirectDrawRunForIndices(ID3D12GraphicsCommandList *commandList,
	const DX12ModIaReplacement &base, std::span<const size_t> drawIndices,
	DX12OrderedDrawBatch &batch, ID3D12PipelineState *pipelineOverride, bool allowPipelineScope)
{
	if (!commandList || !DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed) ||
		commandList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) || drawIndices.empty())
		return false;
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtime || !runtime->cbvSrvUavHeapHasReservedSlots)
		return false;
	ComPtr<ID3D12Device> device;
	device.Attach(AcquireModDevice(commandList));
	if (!device)
		return false;
	const size_t count = drawIndices.size();
	std::vector<std::vector<Patch>> merged;
	if (!base.drawSrvPatches.empty())
		merged.resize(count);
	std::array<DX12DirectDrawPatches, 32> stackPatches{};
	std::vector<DX12DirectDrawPatches> heapPatches;
	DX12DirectDrawPatches *patchesPtr = stackPatches.data();
	if (count > stackPatches.size()) {
		heapPatches.resize(count);
		patchesPtr = heapPatches.data();
	}
	bool anyPatch = false;
	for (size_t i = 0; i < count; ++i) {
		const size_t drawIdx = drawIndices[i];
		if (drawIdx >= base.draws.size())
			return false;
		const auto &draw = base.draws[drawIdx];
		if (draw.deferToRenderPassEnd || draw.clearRenderTarget || draw.inlineCustomDraw)
			return false;
		if (!allowPipelineScope) {
			if (draw.requiresCallerPipeline || draw.callerPipeline || draw.blendFactorMask)
				return false;
		} else {
			if (draw.callerRootSignature || !draw.graphicsRootCbvPatches.empty() ||
				(draw.streamOutputOverride && draw.streamOutputOverride->Any()))
				return false;
		}
		if (base.drawSrvPatches.empty()) {
			if (draw.orderedSrvPatches && !draw.orderedSrvPatches->empty()) {
				patchesPtr[i] = *draw.orderedSrvPatches;
				anyPatch = true;
			}
		} else {
			merged[i] = base.drawSrvPatches;
			if (draw.orderedSrvPatches) {
				for (const auto &patch : *draw.orderedSrvPatches) {
					const auto binding = DX12DrawSrvReplacementUtils::BindingKey(patch.binding, patch.compute);
					const auto existing = std::find_if(merged[i].begin(), merged[i].end(),
						[binding](const auto &candidate) {
							return DX12DrawSrvReplacementUtils::BindingKey(candidate.binding, candidate.compute) == binding;
						});
					if (existing == merged[i].end())
						merged[i].push_back(patch);
					else
						*existing = patch;
				}
			}
			patchesPtr[i] = merged[i];
			if (!merged[i].empty())
				anyPatch = true;
		}
	}
	if (!anyPatch)
		return false;
	if (!DX12PrepareDirectDrawBatch(device.Get(), commandList,
			std::span<const DX12DirectDrawPatches>(patchesPtr, count), batch, pipelineOverride))
		return false;
	DX12_PROF_COUNT("Rm.DirectDrawGroups");
	return true;
}

#ifdef PROJECTBUNNY_DX12_AUDIT
std::span<const D3D12_GPU_DESCRIPTOR_HANDLE> DX12AuditDirectDrawRows(
	const DX12DirectDrawBatch &batch, size_t &reused)
{
	reused = batch.reusedRows;
	return batch.replacements;
}

void DX12AuditStoreDirectDrawPatch(std::shared_ptr<DX12DirectDrawPatchList> &patches, Patch patch)
{
	StoreDirectDrawTexturePatch(patches, std::move(patch), false);
}

bool DX12AuditResolveDirectSrvSlot(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	ID3D12DescriptorHeap *heap, const DX12ModIaReplacement::DrawSrvTablePatch &patch,
	D3D12_GPU_DESCRIPTOR_HANDLE &handle)
{
	const auto slots = GetSlots(heap);
	if (!slots)
		return false;
	const auto lease = slots->Resolve(device, heap, patch, handle);
	if (!lease)
		return false;
	auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	DX12RetainRecordedPipelineObject(list, runtime, heap);
	RetainDirectDrawSlot(list, runtime, lease.Get());
	return true;
}
#endif

bool DX12AcquireReservedSrvBlock(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12SimulateContext *runtime, ID3D12DescriptorHeap *heap,
	std::span<const std::shared_ptr<const DX12TextureView>> views,
	D3D12_GPU_DESCRIPTOR_HANDLE &outHandle)
{
	outHandle = {};
	if (!device || !list || !heap || views.empty())
		return false;
	auto reserved = GetSlots(heap);
	if (!reserved)
		return false;
	std::vector<ComPtr<ReservedSrvEntry>> leases;
	if (!reserved->ResolveContiguousBlock(device, heap, views, outHandle, leases))
		return false;
	for (const auto &lease : leases) {
		if (lease)
			RetainDirectDrawSlot(list, runtime, lease.Get());
	}
	for (const auto &v : views) {
		if (v) {
			if (v->resource)
				DX12RetainRecordedPipelineObject(list, runtime, v->resource.Get());
			if (v->heap)
				DX12RetainRecordedPipelineObject(list, runtime, v->heap.Get());
		}
	}
	return true;
}

bool DX12DirectDrawBatchBindsPipeline(const DX12DirectDrawBatch &batch)
{
	return !batch.tablesOnly;
}

void DX12BindDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch, size_t draw)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawBind);
	DX12InternalReplayScope internalReplay;
	if (draw == 0 && !batch.tablesOnly) {
		{
			DX12_PROF_STAGE_SCOPE(DirectDrawSetPipelineState);
			list->SetPipelineState(batch.pipeline->pso.Get());
		}
		{
			DX12_PROF_STAGE_SCOPE(DirectDrawSetGraphicsRootSignature);
			list->SetGraphicsRootSignature(batch.pipeline->root.Get());
		}
		batch.ApplyOriginalArguments(list);
	}
	DX12_PROF_STAGE_SCOPE(DirectDrawBindPatchedTables);
	const size_t stride = batch.slotStride;
	const size_t rowBase = draw * stride;
	const size_t prevBase = draw ? (draw - 1) * stride : 0;
	for (size_t i = 0; i < stride; ++i) {
		const UINT targetRoot = batch.pipeline->slots[i].targetRoot;
		if (targetRoot == UINT_MAX)
			continue;
		const auto gpu = batch.replacements[rowBase + i];
		if (draw == 0 || gpu.ptr != batch.replacements[prevBase + i].ptr) {
			DX12_PROF_COUNT("Rm.DirectDrawPatchedTableBindings");
			if (DX12ProfilingHud::IsEnabled())
				DX12ProfilingHud::AddModOpTextureOverride();
			list->SetGraphicsRootDescriptorTable(targetRoot, gpu);
		}
	}
}

void DX12RestoreDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawRestore);
	DX12InternalReplayScope internalReplay;
	if (batch.tablesOnly) {
		batch.ApplyOriginalArguments(list);
		return;
	}
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawRestorePipelineState);
		list->SetPipelineState(batch.original.Get());
	}
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawRestoreGraphicsRootSignature);
		list->SetGraphicsRootSignature(batch.pipeline->originalRoot.Get());
	}
	batch.ApplyOriginalArguments(list);
}

#include "DX12ModRuntimeInternal.h"
#include "DX12CustomShaderCompile.h"
#include "DX12DirectDrawSrv.h"
#include "DX12CustomCompute.h"
#include "Core/DX12DirectDrawConfig.h"
#include "Core/DX12RecordingVariants.h"
#include "Core/Models/DX12ShaderStageAccess.h"
#include "Runtime/DX12GpuTimeline.h"
#include "IaBufferElementCount.h"
#include <string_view>
#include <tuple>
#include <wrl/implements.h>

using Microsoft::WRL::ComPtr;
using Patch = DX12ModIaReplacement::DrawSrvTablePatch;
void CopyPsoCreationSnapshot(const DX12StoredPso &source, DX12StoredPso *target);

namespace {

void CountDirectDrawRejection(const char *reason)
{
	DX12_PROF_COUNT(reason);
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
	ReservedSrvSlots(UINT first, UINT count) : firstSlot(first), capacity(count) {}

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

	ComPtr<ReservedSrvEntry> Resolve(ID3D12Device *device, ID3D12DescriptorHeap *heap, const Patch &patch,
		D3D12_GPU_DESCRIPTOR_HANDLE &handle)
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawResolveReservedSlot);
		if (!patch.textureView || !patch.replacementCpu.ptr)
			return {};
		ComPtr<ReservedSrvEntry> retired;
		std::lock_guard lock(mutex);
		const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto &item) {
			return item->Matches(*patch.textureView);
		});
		UINT index = static_cast<UINT>(found - entries.begin());
		const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		if (found == entries.end()) {
			const auto idle = std::find_if(entries.begin(), entries.end(), [](const auto &item) { return item->CanReuse(); });
			if (idle != entries.end())
				index = static_cast<UINT>(idle - entries.begin());
			else if (index >= capacity)
				return {};
			const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
			ComPtr<ReservedSrvEntry> lease;
			lease.Attach(new ReservedSrvEntry(*patch.textureView));
			device->CopyDescriptorsSimple(1, {cpu.ptr + SIZE_T(firstSlot + index) * stride},
				patch.replacementCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			if (idle != entries.end()) {
				retired = std::move(*idle);
				*idle = std::move(lease);
			} else {
				entries.push_back(std::move(lease));
				DX12DirectDraw::ObserveReservationUse(index + 1);
			}
#ifdef PROJECTBUNNY_DX12_AUDIT
			DX12DirectDraw::auditedSlotWrites.fetch_add(1, std::memory_order_relaxed);
#endif
			DX12_PROF_COUNT("Rm.DirectDrawSrvSlotWrites");
		}
		const auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
		handle.ptr = gpu.ptr + UINT64(firstSlot + index) * stride;
		return entries[index];
	}

private:
	std::atomic<ULONG> references{1};
	const UINT firstSlot;
	const UINT capacity;
	std::mutex mutex;
	std::vector<ComPtr<ReservedSrvEntry>> entries;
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
	slots.Attach(new ReservedSrvSlots(logicalCount, physicalCount - logicalCount));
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
	bool operator==(const SlotKey &) const = default;
};

SlotKey KeyFor(const Patch &patch)
{
	const auto &b = patch.binding;
	return {b.rootParameterIndex, b.rangeIndex, b.descriptorOffset, b.shaderRegister, b.registerSpace, patch.layoutOnlyStage};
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
			// immutable view only while the live heap and root table agree.
			if (!repeatWork && found->binding.tableHeap == patch.binding.tableHeap &&
				found->binding.tableGpuStart.ptr == patch.binding.tableGpuStart.ptr &&
				found->binding.shaderVisibility == patch.binding.shaderVisibility &&
				found->textureView == patch.textureView && found->replacementCpu.ptr == patch.replacementCpu.ptr &&
				found->replacementViewFormat == patch.replacementViewFormat) {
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
	UINT64 originalIndex = 0;
	UINT64 retirementVersion = 0;
	ComPtr<ID3D12RootSignature> originalRoot;
	ComPtr<ID3D12RootSignature> root;
	ComPtr<ID3D12PipelineState> pso;
	std::vector<SplitSlot> slots;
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

// A table can be split across shader registers that are independently
// declared. Resource arrays keep their original contiguous range.
bool UsesOnlyFixedRegister(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &pso, const SlotKey &key,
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
		if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(stage.bytecode.pShaderBytecode,
				stage.bytecode.BytecodeLength, &reflection)) || FAILED(reflection->GetDesc(&shader)))
			return false;
		for (UINT index = 0; index < shader.BoundResources; ++index) {
			D3D12_SHADER_INPUT_BIND_DESC binding{};
			if (FAILED(reflection->GetResourceBindingDesc(index, &binding)))
				return false;
			const bool srv = binding.Type == D3D_SIT_TEXTURE || binding.Type == D3D_SIT_STRUCTURED ||
				binding.Type == D3D_SIT_BYTEADDRESS;
			if (!srv || binding.Space != key.space || binding.BindPoint > key.reg ||
				(binding.BindCount && key.reg - binding.BindPoint >= binding.BindCount))
				continue;
			if (binding.BindCount != 1 || (layoutOnly &&
				(binding.Type != D3D_SIT_TEXTURE || binding.Dimension != D3D_SRV_DIMENSION_TEXTURE2D ||
				stage.visibility != key.layoutOnlyStage)))
				return false;
			declared = true;
		}
	}
	return declared || !layoutOnly;
}

struct ReservedRange
{
	D3D12_DESCRIPTOR_RANGE1 range{};
	D3D12_SHADER_VISIBILITY visibility{};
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
			if (!UsesOnlyFixedRegister(pso, key, source.ShaderVisibility)) {
				variant.failure = "Rm.DirectDrawSrvShaderLayoutUnsupported";
				return false;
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

bool BuildVariant(ID3D12Device *device, DX12StoredPso &native, Variant &variant)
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
	for (size_t i = 0; i < variant.slots.size(); ++i) {
		auto &slot = variant.slots[i];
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
		if (FAILED(D3D12SerializeVersionedRootSignature(&split, &encoded, nullptr)) ||
			FAILED(device->CreateRootSignature(native.graphicsDesc.NodeMask, encoded->GetBufferPointer(),
				encoded->GetBufferSize(), IID_PPV_ARGS(&variant.root))))
			return false;
	}
	native.graphicsDesc.pRootSignature = variant.root.Get();
	native.graphicsDesc.CachedPSO = {};
	variant.failure = "Rm.DirectDrawSrvPsoCreateFailed";
	DX12_PROF_STAGE_SCOPE(DirectDrawCreateGraphicsPipelineState);
	return SUCCEEDED(DX12CreateDerivedGraphicsPipeline(native, native.graphicsDesc, variant.pso.GetAddressOf()));
}

std::mutex variantLock;
std::vector<std::shared_ptr<Variant>> variants;
UINT64 variantGeneration = 0;

std::shared_ptr<const Variant> ResolveVariant(ID3D12Device *device, const CommandListBindingState &snapshot,
	const std::vector<SlotKey> &keys, UINT64 generation)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawResolveVariant);
	std::lock_guard lock(variantLock);
	if (variantGeneration != generation) {
		variants.clear();
		variantGeneration = generation;
	}
	const UINT64 retirement = DX12PipelineRetirementVersion();
	for (const auto &item : variants) {
		if (item->original == snapshot.pipelineState && item->originalRoot.Get() == snapshot.graphicsRootSignature &&
			item->slots.size() == keys.size() &&
			std::equal(item->slots.begin(), item->slots.end(), keys.begin(), [](const auto &slot, const auto &key) {
				return slot.key == key;
			})) {
			if (item->retirementVersion != retirement) {
				if (item->originalIndex != DX12GetPipelineIndex(snapshot.pipelineState))
					continue;
				item->retirementVersion = retirement;
			}
			if (!item->pso)
				CountDirectDrawRejection(item->failure);
			return item->pso ? item : nullptr;
		}
	}
	DX12StoredPso native;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto found = gPsoRecords.find(snapshot.pipelineState);
	if (found == gPsoRecords.end() || found->second.kind != DX12PsoKind::Graphics ||
		found->second.vsBytecode.empty() ||
		DX12WrapperRuntimeUtils::UnwrapRootSignature(found->second.graphicsRootSignature) != snapshot.graphicsRootSignature) {
		ReleaseSRWLockShared(&gModLock);
		CountDirectDrawRejection("Rm.DirectDrawSrvMissingGraphicsPso");
		return {};
	}
	CopyPsoCreationSnapshot(found->second, &native);
	ReleaseSRWLockShared(&gModLock);
	auto variant = std::make_shared<Variant>();
	variant->original = snapshot.pipelineState;
	variant->originalIndex = DX12GetPipelineIndex(snapshot.pipelineState);
	variant->retirementVersion = retirement;
	variant->originalRoot = snapshot.graphicsRootSignature;
	for (const auto &key : keys)
		variant->slots.push_back({key});
	if (!BuildVariant(device, native, *variant)) {
		CountDirectDrawRejection(variant->failure);
		variant->pso.Reset();
	}
	if (variants.size() >= 64)
		variants.erase(variants.begin());
	variants.push_back(variant);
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
	if (!state || !DX12DiagProf::Enabled())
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
	static thread_local std::array<CachedPassLayout, 16> cache;
	static thread_local size_t cursor = 0;
	const UINT64 retirement = DX12PipelineRetirementVersion();
	const auto same = [=](const CachedPassLayout &entry) {
		return entry.pipeline == pipeline && entry.retirementVersion == retirement;
	};
	if (const auto found = std::find_if(cache.begin(), cache.end(), same); found != cache.end())
		return found->layout;
	auto &entry = cache[cursor++ % cache.size()];
	entry.pipeline = pipeline;
	entry.retirementVersion = retirement;
	entry.layout = ReadPassLayout(pipeline);
	return entry.layout;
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
	if (view->desc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		(view->resource && view->resource->GetDesc().DepthOrArraySize != 1))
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
	std::shared_ptr<const Variant> pipeline;
	ComPtr<ID3D12PipelineState> original;
	std::vector<OriginalGraphicsTable> originalTables;
	std::vector<RootDescriptorState> originalDescriptors;
	std::vector<RootConstantsState> originalConstants;
	std::vector<std::vector<D3D12_GPU_DESCRIPTOR_HANDLE>> replacements;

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

bool DX12PrepareDirectDrawBatch(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	std::span<const DX12DirectDrawPatches> patches, DX12OrderedDrawBatch &batch)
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
	if (!runtime->cbvSrvUavHeap)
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
	static thread_local CommandListBindingState snapshot;
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawSnapshotBindings);
		if (!DX12BindingTracker::SnapshotBindingState(list, &snapshot) || !snapshot.pipelineState ||
			!snapshot.cbvSrvUavHeap || !snapshot.graphicsRootSignature)
			return reject("Rm.DirectDrawSrvMissingBindings");
	}
	ComPtr<ReservedSrvSlots> reserved;
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawGetReservedSlots);
		reserved = GetSlots(snapshot.cbvSrvUavHeap);
	}
	if (!reserved) {
		if (snapshot.cbvSrvUavHeap->GetDesc().NumDescriptors == D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
			DX12_PROF_COUNT("Rm.DirectDrawSrvUnreservedMillionSlotHeap");
		return reject("Rm.DirectDrawSrvNoReservedHeap");
	}
	std::vector<SlotKey> keys;
	for (const auto &variant : patches) {
		for (const auto &patch : variant) {
			if (patch.compute || patch.binding.rootDescriptor ||
				patch.binding.rootParameterIndex >= MaxRootParameters)
				return reject("Rm.DirectDrawSrvUnsupportedBinding");
			if (!patch.textureView)
				return reject("Rm.DirectDrawSrvMissingResource");
			if (patch.binding.tableHeap != snapshot.cbvSrvUavHeap)
				return reject("Rm.DirectDrawSrvHeapChanged");
			if (unobserved & (UINT64{1} << patch.binding.rootParameterIndex))
				return reject("Rm.DirectDrawSrvUnobservedTable");
			const auto &table = snapshot.graphicsTables[patch.binding.rootParameterIndex];
			if (!table.valid || table.baseDescriptor.ptr != patch.binding.tableGpuStart.ptr)
				return reject("Rm.DirectDrawSrvTableChanged");
			keys.push_back(KeyFor(patch));
		}
	}
	std::sort(keys.begin(), keys.end(), [](const auto &a, const auto &b) {
		return std::tie(a.root, a.range, a.offset, a.reg, a.space, a.layoutOnlyStage) <
			std::tie(b.root, b.range, b.offset, b.reg, b.space, b.layoutOnlyStage);
	});
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	if (keys.empty() || keys.size() > 64)
		return reject("Rm.DirectDrawSrvInvalidSlotCount");
	const UINT64 generation = DX12ModGetReloadGenerationFast();
	auto pipeline = ResolveVariant(device, snapshot, keys, generation);
	if (!pipeline) {
		DX12_PROF_COUNT("Rm.DirectDrawSrvVariantUnavailable");
		return false;
	}
	auto result = std::make_shared<DX12DirectDrawBatch>();
	result->pipeline = pipeline;
	result->original = snapshot.pipelineState;
	if (unobserved) {
		// A signature switch would replay tables last seen before F10.
		// A validated one-slot table can be redirected in place without
		// disturbing any of the game's other root arguments.
		for (const auto &slot : pipeline->slots) {
			if (slot.targetRoot != slot.key.root || slot.key.offset)
				return reject("Rm.DirectDrawSrvUnobservedTable");
			result->originalTables.push_back({slot.key.root, snapshot.graphicsTables[slot.key.root].baseDescriptor});
		}
		result->tablesOnly = true;
	}
	result->replacements.resize(patches.size());
	std::vector<ComPtr<ReservedSrvEntry>> slotLeases;
	slotLeases.reserve(keys.size());
	const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (size_t draw = 0; draw < patches.size(); ++draw) {
		for (const auto &slot : pipeline->slots) {
			const auto &table = snapshot.graphicsTables[slot.key.root];
			D3D12_GPU_DESCRIPTOR_HANDLE handle{table.baseDescriptor.ptr + UINT64(slot.key.offset) * stride};
			const auto patch = std::find_if(patches[draw].begin(), patches[draw].end(),
				[&](const Patch &item) { return KeyFor(item) == slot.key; });
			if (patch != patches[draw].end()) {
				auto lease = reserved->Resolve(device, snapshot.cbvSrvUavHeap, *patch, handle);
				if (!lease)
					return reject("Rm.DirectDrawSrvSlotUnavailable");
				if (std::none_of(slotLeases.begin(), slotLeases.end(), [&](const auto &item) { return item.Get() == lease.Get(); }))
					slotLeases.push_back(std::move(lease));
			}
			result->replacements[draw].push_back(handle);
		}
	}
	if (!result->tablesOnly)
		result->CaptureOriginalArguments(snapshot);
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawRetainBindings);
		RetainPreSkinDescriptorHeapForCommandList(list, snapshot.cbvSrvUavHeap);
		DX12RetainRecordedPipelineObject(list, runtime, snapshot.cbvSrvUavHeap);
		for (const auto &lease : slotLeases)
			RetainDirectDrawSlot(list, runtime, lease.Get());
		DX12RetainRecordedPipelineObject(list, runtime, pipeline->root.Get());
		DX12RetainRecordedPipelineObject(list, runtime, pipeline->pso.Get());
	}
	batch.direct = std::move(result);
#ifdef PROJECTBUNNY_DX12_AUDIT
	DX12DirectDraw::auditedBatches.fetch_add(1, std::memory_order_relaxed);
#endif
	DX12_PROF_COUNT("Rm.DirectDrawSrvBatches");
	return true;
}

#ifdef PROJECTBUNNY_DX12_AUDIT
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
	for (size_t i = 0; i < batch.pipeline->slots.size(); ++i) {
		const auto gpu = batch.replacements[draw][i];
		if (draw == 0 || gpu.ptr != batch.replacements[draw - 1][i].ptr) {
			DX12_PROF_COUNT("Rm.DirectDrawPatchedTableBindings");
			if (DX12ProfilingHud::IsEnabled())
				DX12ProfilingHud::AddModOpTextureOverride();
			list->SetGraphicsRootDescriptorTable(batch.pipeline->slots[i].targetRoot, gpu);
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

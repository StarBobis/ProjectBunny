#include "DX12ModRuntimeInternal.h"
#include "DX12CustomShaderCompile.h"
#include "DX12DirectDrawSrv.h"
#include "DX12CustomCompute.h"
#include "Core/DX12DirectDrawConfig.h"
#include <tuple>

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

class ReservedSrvEntry
{
public:
	UINT64 generation = 0;
	UINT64 viewIdentity = 0;
	ComPtr<ID3D12Resource> resource;
};

// A tail descriptor is immutable for the lifetime of the native heap.
// Keeping its resource here also covers in-flight lists across an INI reload.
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

	bool Resolve(ID3D12Device *device, ID3D12DescriptorHeap *heap, const Patch &patch, UINT64 generation,
		D3D12_GPU_DESCRIPTOR_HANDLE &handle)
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawResolveReservedSlot);
		if (!patch.textureView || !patch.replacementCpu.ptr)
			return false;
		std::lock_guard lock(mutex);
		const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto &item) {
			return item.generation == generation && item.viewIdentity == patch.textureView->identity &&
				item.resource.Get() == patch.textureView->resource.Get();
		});
		const UINT index = static_cast<UINT>(found - entries.begin());
		const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		if (found == entries.end()) {
			if (index >= capacity)
				return false;
			const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
			device->CopyDescriptorsSimple(1, {cpu.ptr + SIZE_T(firstSlot + index) * stride},
				patch.replacementCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			entries.push_back({generation, patch.textureView->identity, patch.textureView->resource});
			DX12DirectDraw::ObserveReservationUse(index + 1);
#ifdef PROJECTBUNNY_DX12_AUDIT
			DX12DirectDraw::auditedSlotWrites.fetch_add(1, std::memory_order_relaxed);
#endif
			DX12_PROF_COUNT("Rm.DirectDrawSrvSlotWrites");
		}
		const auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
		handle.ptr = gpu.ptr + UINT64(firstSlot + index) * stride;
		return true;
	}

private:
	std::atomic<ULONG> references{1};
	const UINT firstSlot;
	const UINT capacity;
	std::mutex mutex;
	std::vector<ReservedSrvEntry> entries;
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
	D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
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
	ComPtr<ID3D12Resource> resource;
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
		state, nullptr, IID_PPV_ARGS(&resource))))
		return {};
	return resource;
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

bool CreateVertexStreamProgram(ID3D12Device *device, VertexStreamProgram &program)
{
	constexpr char shader[] = R"(
		struct Vertex { float3 position : POSITION; float3 normal : NORMAL; float4 tangent : TANGENT; };
		struct Sample { Vertex row; float4 clip : SV_Position; };
		Sample main(Vertex v) { Sample s; s.row = v; s.clip = float4(v.position, 1); return s; }
	)";
	ComPtr<ID3DBlob> bytecode;
	if (device->GetNodeCount() != 1 || FAILED(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr,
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
	constexpr UINT stride = 40;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &pipeline);
	pipeline.pRootSignature = program.root.Get();
	pipeline.VS = {bytecode->GetBufferPointer(), bytecode->GetBufferSize()};
	pipeline.StreamOutput = {output, ARRAYSIZE(output), &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
	pipeline.SampleMask = UINT_MAX;
	pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pipeline.NumRenderTargets = 0;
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

bool DX12QueueDirectDrawTexture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const Bunny::CommandListTarget &target, const std::wstring &resourceName, UINT64 generation, std::vector<Patch> &patches)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawQueueTextureByLayout);
	if (!device || target.kind != Bunny::CommandListTargetKind::ShaderResource ||
		(target.stage != Bunny::CommandListShaderStage::Pixel && target.stage != Bunny::CommandListShaderStage::Vertex))
		return false;
	const auto stage = target.stage == Bunny::CommandListShaderStage::Pixel ?
		D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	const auto reject = [&](const char *reason) {
		TraceDirectTexturePass(state, target.slot, stage, reason);
		return false;
	};
	if (!state || !state->graphicsRootSignature || !state->cbvSrvUavHeap)
		return reject("root_or_heap_unbound");
	const auto logicalCount = DX12DirectDraw::GetLogicalHeapCount(state->cbvSrvUavHeap);
	if (!logicalCount)
		return reject("heap_not_reserved");
	static thread_local ComPtr<ID3D12RootSignature> cachedRoot;
	static thread_local DX12RootSignatureSummary layout;
	if (cachedRoot.Get() != state->graphicsRootSignature) {
		if (!DX12GetRootSignatureSummary(state->graphicsRootSignature, &layout) || !layout.parsed) {
			cachedRoot.Reset();
			return reject("root_layout_unavailable");
		}
		cachedRoot = state->graphicsRootSignature;
	}
	const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const UINT64 heapStart = state->cbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart().ptr;
	DX12CurrentShaderResourceBinding binding;
	bool slotDeclared = false;
	for (const auto &parameter : layout.parameters) {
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
			if (!table.valid || table.baseDescriptor.ptr < heapStart || !stride ||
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
	if (!binding.tableHeap)
		return reject(slotDeclared ? "slot_table_unbound" : "slot_not_declared");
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
	const auto found = std::find_if(patches.begin(), patches.end(), [&](const auto &existing) {
		return KeyFor(existing) == KeyFor(patch);
	});
	if (found == patches.end())
		patches.push_back(std::move(patch));
	else
		*found = std::move(patch);
	TraceDirectTexturePass(state, target.slot, stage, "queued");
	return true;
}

class DX12DirectDrawBatch
{
public:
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

ComPtr<ID3D12Resource> DX12SampleDrawVertexRows(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const D3D12_VERTEX_BUFFER_VIEW &view)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawSampleVertexRows);
	constexpr UINT rowBytes = 40;
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!runtime || !runtime->streamOutputTracked || runtime->streamOutputMask || !runtime->independentComputeAllowed ||
		!runtime->graphicsRootSignature || !runtime->pipelineState || !runtime->ia.hasVertexBuffer[0] ||
		runtime->ia.primitiveTopology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED || !view.BufferLocation ||
		!view.SizeInBytes || view.StrideInBytes != rowBytes || view.SizeInBytes % rowBytes)
		return {};
	// Keep the source state intact. When copying is already legal, record
	// the same snapshot without changing the graphics bindings.
	if (auto output = CopyKnownVertexStream(device, list, view))
		return output;
	DX12_PROF_STAGE_SCOPE(DirectDrawStreamOutputVertexRows);
	static thread_local VertexStreamProgram program;
	if (program.device.Get() != device) {
		VertexStreamProgram created;
		if (!CreateVertexStreamProgram(device, created)) {
			DX12_LOG_FLUSH("DX12VertexStreamSample", "status=program_creation_failed");
			return {};
		}
		program = std::move(created);
	}
	const UINT64 rowStorage = view.SizeInBytes;
	auto output = AllocateVertexStreamBuffer(device, rowStorage + sizeof(UINT64), D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_COPY_DEST);
	static thread_local CommandListBindingState snapshot;
	if (!output || !DX12BindingTracker::SnapshotBindingState(list, &snapshot))
		return {};
	DX12DirectDrawBatch arguments;
	arguments.CaptureOriginalArguments(snapshot);
	const auto vb = runtime->ia.vertexBuffers[0];
	const auto topology = runtime->ia.primitiveTopology;
	const auto root = runtime->graphicsRootSignature;
	const auto pso = runtime->BoundPipeline();
	const UINT64 outputAddress = output->GetGPUVirtualAddress();
	const D3D12_STREAM_OUTPUT_BUFFER_VIEW target{outputAddress, rowStorage, outputAddress + rowStorage};
	const D3D12_STREAM_OUTPUT_BUFFER_VIEW unbound{};
	DX12InternalReplayScope replay;
	list->CopyBufferRegion(output.Get(), rowStorage, program.zero.Get(), 0, sizeof(UINT64));
	D3D12_RESOURCE_BARRIER transition{};
	transition.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT};
	list->ResourceBarrier(1, &transition);
	list->SetPipelineState(program.pipeline.Get());
	list->SetGraphicsRootSignature(program.root.Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
	list->IASetVertexBuffers(0, 1, &view);
	list->SOSetTargets(0, 1, &target);
	list->DrawInstanced(view.SizeInBytes / rowBytes, 1, 0, 0);
	list->SOSetTargets(0, 1, &unbound);
	list->IASetVertexBuffers(0, 1, &vb);
	list->IASetPrimitiveTopology(topology);
	list->SetPipelineState(pso);
	list->SetGraphicsRootSignature(root);
	arguments.ApplyOriginalArguments(list);
	transition.Transition.StateBefore = D3D12_RESOURCE_STATE_STREAM_OUT;
	transition.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	list->ResourceBarrier(1, &transition);
	for (IUnknown *keep : {static_cast<IUnknown *>(program.root.Get()),
		static_cast<IUnknown *>(program.pipeline.Get()), static_cast<IUnknown *>(program.zero.Get())}) {
		keep->AddRef();
		RetirePreSkinResourceForCommandList(list, keep);
	}
	DX12_PROF_COUNT("Rm.DirectDrawVertexStreamsSampled");
	return output;
}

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
	DX12ModFlushDrawSrvReplacement(list);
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
	result->replacements.resize(patches.size());
	const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (size_t draw = 0; draw < patches.size(); ++draw) {
		for (const auto &slot : pipeline->slots) {
			const auto &table = snapshot.graphicsTables[slot.key.root];
			D3D12_GPU_DESCRIPTOR_HANDLE handle{table.baseDescriptor.ptr + UINT64(slot.key.offset) * stride};
			const auto patch = std::find_if(patches[draw].begin(), patches[draw].end(),
				[&](const Patch &item) { return KeyFor(item) == slot.key; });
			if (patch != patches[draw].end() && !reserved->Resolve(device, snapshot.cbvSrvUavHeap, *patch, generation, handle))
				return reject("Rm.DirectDrawSrvSlotUnavailable");
			result->replacements[draw].push_back(handle);
		}
	}
	result->CaptureOriginalArguments(snapshot);
	{
		DX12_PROF_STAGE_SCOPE(DirectDrawRetainBindings);
		RetainPreSkinDescriptorHeapForCommandList(list, snapshot.cbvSrvUavHeap);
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

void DX12BindDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch, size_t draw)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawBind);
	DX12InternalReplayScope internalReplay;
	if (draw == 0) {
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
			list->SetGraphicsRootDescriptorTable(batch.pipeline->slots[i].targetRoot, gpu);
		}
	}
}

void DX12RestoreDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch)
{
	DX12_PROF_STAGE_SCOPE(DirectDrawRestore);
	DX12InternalReplayScope internalReplay;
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

#include "DX12ModRuntimeInternal.h"
#include "DX12CustomCompute.h"
#include "Tracking/DX12CommandBufferReadback.h"
#include "../Core/Models/DX12ShaderStageAccess.h"
#include "Runtime/DX12IndirectCommand.h"
#include "DX12ComputeDescriptorTables.h"
#include "IniStoreIndex.h"
#include "IaBufferElementCount.h"
#include "DX12DispatchConstantBuffer.h"
#include "DX12InheritedComputeViews.h"
#include "DX12CustomShaderCompile.h"
#include "DX12DirectDrawSrv.h"
#include "DX12UploadPageAllocator.h"
#include "Resources/Dump/DX12PsoInputLayoutUtils.h"

std::mutex gDX12ComputeBindingMutex;

DX12ComputeResourceRef DX12ComputeResourceRef::Capture(const std::wstring &value)
{
	auto view = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(value);
	auto name = gResourceAliases.HasAny() ? gResourceAliases.Resolve(view) : view;
	return {std::move(view), std::move(name)};
}

class DX12RecordingBufferSnapshots
{
public:
	// The owner of this store resets it whenever the native list is rerecorded.
	UINT64 reloadGeneration = 0;
	LONG present = -1;
	std::map<std::wstring, DX12ComputeBufferSnapshot> buffers;
};

struct DX12RecordingComputeTexture
{
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
	D3D_SRV_DIMENSION dimension = D3D_SRV_DIMENSION_UNKNOWN;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT slices = 0;
};

class DX12RecordingComputeResources
{
public:
	using Key = std::pair<UINT64, std::wstring>;
	std::map<Key, std::shared_ptr<DX12RecordingComputeBuffer>> buffers;
	std::map<Key, std::shared_ptr<DX12RecordingComputeTexture>> textures;
	Microsoft::WRL::ComPtr<ID3D12Resource> indirectArguments;
	DX12GpuDrawArgumentPage drawArguments, indexedDrawArguments;
	std::shared_ptr<const DX12IndexedDrawBounds> indexedDrawBounds;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> drawSignature, indexedDrawSignature;
};

namespace {
using Microsoft::WRL::ComPtr;

struct ComputeBinding
{
	D3D12_DESCRIPTOR_RANGE_TYPE type;
	UINT slot;
	bool parameters;
	bool structured;
	D3D_SRV_DIMENSION dimension;
	bool raw = false;
	UINT constantWindow = 0;
	UINT64 usedInlineWords = ~UINT64{0};
	DX12ComputeViewLayout layout{};
};

struct ComputeProgram
{
	ComPtr<ID3D12RootSignature> root;
	ComPtr<ID3D12PipelineState> pipeline;
	std::vector<ComputeBinding> bindings;
	std::vector<DX12ComputeSamplerSlot> samplers;
};

std::mutex programLock;
UINT64 programGeneration = 0;
std::map<std::pair<ID3D12Device *, std::wstring>, std::shared_ptr<const ComputeProgram>> programs;
std::mutex uploadLock;
DX12UploadPageAllocator uploads;

// Reflection marks whole used variables. Offsets include HLSL packing holes.
UINT64 UsedInlineWords(ID3D12ShaderReflectionConstantBuffer *block, UINT variables)
{
	UINT64 mask = 0;
	bool anyUsed = false;
	for (UINT i = 0; i < variables; ++i) {
		auto *variable = block->GetVariableByIndex(i);
		D3D12_SHADER_VARIABLE_DESC desc{};
		if (!variable || FAILED(variable->GetDesc(&desc)))
			return ~UINT64{0};
		if (!(desc.uFlags & D3D_SVF_USED))
			continue;
		anyUsed = true;
		const UINT first = desc.StartOffset / sizeof(UINT);
		const UINT64 endByte = UINT64(desc.StartOffset) + desc.Size;
		const UINT last = static_cast<UINT>((std::min)(UINT64{64}, (endByte + sizeof(UINT) - 1) / sizeof(UINT)));
		if (first < last)
			mask |= (~UINT64{0} >> (64 - (last - first))) << first;
	}
	return anyUsed ? mask : ~UINT64{0};
}

std::shared_ptr<const ComputeProgram> LoadProgram(ID3D12Device *device,
	const Bunny::DX12CustomShaderElementSpec &spec)
{
	const auto path = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(spec.stageFiles[5],
		spec.sourceDir, L"");
	if (path.empty())
		return {};
	Bunny::DX12CustomShaderBytecode compiled;
	std::vector<unsigned char> file;
	if (std::filesystem::path(path).extension() == L".hlsl") {
		std::wstring errors;
		compiled = Bunny::DX12CustomShaderCompile::CompileStage(path, 5, &errors);
		if (!compiled) {
			DX12_LOG("DX12CustomCompute", "status=compile_failed,section=%S,error=%S",
				spec.section.c_str(), errors.c_str());
			return {};
		}
	} else if (!ReadFileBytes(path.c_str(), &file)) {
		return {};
	}
	const void *bytes = compiled ? compiled.data : file.data();
	const SIZE_T size = compiled ? compiled.size : file.size();
	ComPtr<ID3D12ShaderReflection> reflection;
	if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes, size, &reflection)))
		return {};
	D3D12_SHADER_DESC shader{};
	constexpr UINT maxBindings = 160;
	if (FAILED(reflection->GetDesc(&shader)) || shader.BoundResources > maxBindings)
		return {};

	auto program = std::make_shared<ComputeProgram>();
	std::vector<D3D12_DESCRIPTOR_RANGE> ranges, samplerRanges;
	std::optional<D3D12_SHADER_INPUT_BIND_DESC> unboundedSampler;
	for (UINT index = 0; index < shader.BoundResources; ++index) {
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if (FAILED(reflection->GetResourceBindingDesc(index, &binding)) || binding.Space)
			return {};
		if (binding.Type == D3D_SIT_SAMPLER && (!binding.BindCount || binding.BindCount == UINT_MAX)) {
			if (unboundedSampler || D3D12_SHVER_GET_MAJOR(shader.Version) != 6 || D3D12_SHVER_GET_MINOR(shader.Version) > 5)
				return {};
			unboundedSampler = binding;
			continue;
		}
		if (!binding.BindCount || binding.BindCount - 1 > UINT_MAX - binding.BindPoint)
			return {};
		if (binding.Type == D3D_SIT_SAMPLER) {
			if (binding.BindCount > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE - program->samplers.size())
				return {};
			samplerRanges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, binding.BindCount, binding.BindPoint,
				0, static_cast<UINT>(program->samplers.size())});
			for (UINT i = 0; i < binding.BindCount; ++i)
				program->samplers.push_back({binding.BindPoint + i, (binding.uFlags & D3D_SIF_COMPARISON_SAMPLER) != 0});
			continue;
		}
		if (binding.BindCount > maxBindings - program->bindings.size())
			return {};
		const bool iniParamsType = binding.Type == D3D_SIT_TEXTURE && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE1D &&
			binding.ReturnType == D3D_RETURN_TYPE_FLOAT;
		const bool buffer = binding.Dimension == D3D_SRV_DIMENSION_BUFFER;
		const bool texture = binding.Dimension == D3D_SRV_DIMENSION_TEXTURE1D || binding.Dimension == D3D_SRV_DIMENSION_TEXTURE1DARRAY ||
			binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D || binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY ||
			binding.Dimension == D3D_SRV_DIMENSION_TEXTURE3D;
		const bool raw = binding.Type == D3D_SIT_BYTEADDRESS || binding.Type == D3D_SIT_UAV_RWBYTEADDRESS;
		const bool counter = binding.Type == D3D_SIT_UAV_APPEND_STRUCTURED || binding.Type == D3D_SIT_UAV_CONSUME_STRUCTURED ||
			binding.Type == D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER;
		const bool srv = (binding.Type == D3D_SIT_TEXTURE && binding.Dimension >= D3D_SRV_DIMENSION_BUFFER &&
			binding.Dimension <= D3D_SRV_DIMENSION_TEXTURECUBEARRAY) || (buffer && (binding.Type == D3D_SIT_BYTEADDRESS || binding.Type == D3D_SIT_STRUCTURED));
		const bool uav = ((buffer || texture) && binding.Type == D3D_SIT_UAV_RWTYPED) ||
			(buffer && (counter || binding.Type == D3D_SIT_UAV_RWSTRUCTURED || binding.Type == D3D_SIT_UAV_RWBYTEADDRESS));
		const bool cbv = binding.Type == D3D_SIT_CBUFFER;
		if (!cbv && !srv && !uav)
			return {};
		const auto type = cbv ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
			srv ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges.push_back({type, binding.BindCount, binding.BindPoint, 0, static_cast<UINT>(program->bindings.size())});
		const bool structured = counter || binding.Type == D3D_SIT_STRUCTURED ||
			binding.Type == D3D_SIT_UAV_RWSTRUCTURED;
		UINT constantWindow = 0;
		UINT64 usedInlineWords = ~UINT64{0};
		if (cbv) {
			constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
			constexpr UINT limit = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
			auto *block = reflection->GetConstantBufferByName(binding.Name);
			D3D12_SHADER_BUFFER_DESC desc{};
			constantWindow = limit;
			if (block && SUCCEEDED(block->GetDesc(&desc)) && desc.Size && desc.Size <= limit) {
				constantWindow = (desc.Size + alignment - 1) / alignment * alignment;
				usedInlineWords = UsedInlineWords(block, desc.Variables);
			}
		}
		const auto layout = srv || uav ? DX12ComputeViewLayout::FromReflection(binding, structured, raw, counter) : DX12ComputeViewLayout{};
		for (UINT element = 0; element < binding.BindCount; ++element) {
			const UINT slot = binding.BindPoint + element;
			const bool params = iniParamsType && spec.iniParamsRegister >= 0 && slot == static_cast<UINT>(spec.iniParamsRegister);
			program->bindings.push_back({type, slot, params, structured, binding.Dimension, raw, constantWindow, usedInlineWords, layout});
		}
	}
	if (unboundedSampler && !DX12AppendStaticSamplerIndices({static_cast<const uint8_t *>(bytes), size},
			*unboundedSampler, samplerRanges, program->samplers))
		return {};
	std::array<D3D12_ROOT_PARAMETER, 2> tables{};
	UINT tableCount = 0;
	for (const auto *layout : {&ranges, &samplerRanges}) {
		if (layout->empty())
			continue;
		auto &table = tables[tableCount++];
		table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		table.DescriptorTable = {static_cast<UINT>(layout->size()), layout->data()};
	}
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{tableCount, tables.data()};
	ComPtr<ID3DBlob> serialized;
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr)) ||
		FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
			IID_PPV_ARGS(&program->root))))
		return {};
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
	pipeline.CS = {bytes, size};
	pipeline.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(program->root.Get());
	if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&program->pipeline))))
		return {};
	return program;
}

std::shared_ptr<const ComputeProgram> ProgramFor(ID3D12Device *device,
	const Bunny::DX12CustomShaderElementSpec &spec, UINT64 generation)
{
	std::lock_guard lock(programLock);
	if (generation != DX12ModGetReloadGenerationFast())
		return {};
	if (programGeneration != generation) {
		programs.clear();
		programGeneration = generation;
	}
	const auto [entry, inserted] = programs.try_emplace({device, spec.section});
	if (inserted)
		entry->second = LoadProgram(device, spec);
	return entry->second;
}

struct ResolvedBinding
{
	ComPtr<ID3D12Resource> resource;
	ComPtr<ID3D12DescriptorHeap> descriptorHeap;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT stride = 0;
	UINT elements = 0;
	UINT slices = 0;
	UINT64 firstElement = 0;
	bool workingRead = false;
	bool workingWrite = false;
	D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	std::shared_ptr<DX12RecordingComputeBuffer> recordingBuffer;
	std::shared_ptr<DX12RecordingComputeTexture> recordingTexture;
	std::wstring recordingName;

	D3D12_RESOURCE_STATES *RecordingState() const
	{
		if (recordingBuffer)
			return &recordingBuffer->state;
		return recordingTexture ? &recordingTexture->state : nullptr;
	}
};

struct ComputeBufferLayout
{
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT stride = 0;
};

struct WorkingResourceUse
{
	bool write;
	D3D12_RESOURCE_STATES initialState, readState;
};

std::wstring SnapshotKey(const std::wstring &name)
{
	return Bunny::IniDocumentText::ToLower(name);
}

DX12RecordingBufferSnapshots *RecordingSnapshots(ID3D12GraphicsCommandList *list, bool create)
{
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state)
		return nullptr;
	auto &recording = state->recordingBufferSnapshots;
	if (!recording && !create)
		return nullptr;
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto present = DX12RuntimeState::GetPresentCount();
	if (recording && recording->reloadGeneration == generation && recording->present == present)
		return recording.get();
	if (!create)
		return nullptr;
	recording = std::make_shared<DX12RecordingBufferSnapshots>();
	recording->reloadGeneration = generation;
	recording->present = present;
	return recording.get();
}

std::shared_ptr<const DX12RecordingBufferSnapshots> CurrentRecordingSnapshots(const DX12SimulateContext *state)
{
	const auto recording = state ? state->recordingBufferSnapshots : nullptr;
	return recording && recording->reloadGeneration == DX12ModGetReloadGenerationFast() &&
		recording->present == DX12RuntimeState::GetPresentCount() ? recording : nullptr;
}

const DX12ComputeBufferSnapshot *FindBufferSnapshot(const DX12RecordingBufferSnapshots *recording,
	const std::wstring &key, const DX12CustomComputeSession *session)
{
	if (session) {
		const auto local = session->snapshots.find(key);
		if (local != session->snapshots.end())
			return &local->second;
	}
	if (recording) {
		const auto found = recording->buffers.find(key);
		if (found != recording->buffers.end())
			return &found->second;
	}
	return nullptr;
}

UINT UploadBufferElementSize(const DX12LoadedResource &resource)
{
	if (resource.format != DXGI_FORMAT_UNKNOWN)
		return DX12PsoInputLayoutUtils::FormatSize(resource.format);
	return resource.stride ? resource.stride : 4;
}

ComputeBufferLayout DeclaredLayout(const std::wstring &name, ComputeBufferLayout fallback, UINT *copyStructureStride = nullptr)
{
	AcquireSRWLockShared(&gModLock);
	const auto entry = gModResources.find(name);
	if (entry != gModResources.end()) {
		const auto &config = entry->second;
		if (!config.format.empty()) {
			fallback.format = ParseDx12ResourceFormat(config.format);
			fallback.stride = DX12PsoInputLayoutUtils::FormatSize(fallback.format);
		} else if (config.hasStride) {
			fallback = {DXGI_FORMAT_UNKNOWN, config.stride};
		}
		if (copyStructureStride && (*copyStructureStride || IsStructuredBufferType(config.type))) {
			if (config.hasStride)
				*copyStructureStride = config.stride;
			else if (!config.format.empty() || !*copyStructureStride)
				*copyStructureStride = fallback.stride;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return fallback;
}

bool SetView(ResolvedBinding &resolved, const ComputeBinding &binding,
	ComputeBufferLayout layout, UINT64 bytes, bool allowPartialTypedElement = false)
{
	if (binding.raw)
		layout = {DXGI_FORMAT_R32_TYPELESS, 4};
	if ((!binding.raw && binding.structured != (layout.format == DXGI_FORMAT_UNKNOWN)) ||
		!layout.stride || bytes < layout.stride || bytes / layout.stride > UINT_MAX ||
		(bytes % layout.stride && !(allowPartialTypedElement && !binding.raw && !binding.structured)))
		return false;
	resolved.format = layout.format;
	resolved.stride = layout.stride;
	resolved.elements = static_cast<UINT>(bytes / layout.stride);
	return true;
}

static bool RecordingBufferLayout(const std::wstring &name, DX12ComputeBufferSnapshot &view)
{
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto entry = gModResources.find(name);
	const bool scoped = entry != gModResources.end() && entry->second.recordingComputeResource;
	if (scoped) {
		const auto &config = entry->second;
		if (ResourceConfigLooksLikeBuffer(config) && config.filename.empty() && config.data.empty()) {
			const auto layout = ResolveModBufferLayout(config, 0);
			view.format = layout.format;
			view.stride = config.format.empty() ? layout.stride : DX12PsoInputLayoutUtils::FormatSize(view.format);
			view.byteWidth = layout.byteWidth;
			view.structureStride = layout.structureStride;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return scoped;
}

static std::shared_ptr<DX12RecordingComputeBuffer> CreateRecordingComputeBuffer(
	ID3D12Device *device, DX12ComputeBufferSnapshot view)
{
	if (view.format != DXGI_FORMAT_UNKNOWN && !SupportsModBufferView(device, view.format, true))
		return {};
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = view.byteWidth;
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&view.resource))))
		return {};
	auto buffer = std::make_shared<DX12RecordingComputeBuffer>();
	buffer->view = std::move(view);
	return buffer;
}

static DX12RecordingComputeResources *RecordingResources(ID3D12GraphicsCommandList *list)
{
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state)
		return nullptr;
	auto &recording = state->recordingComputeResources;
	if (!recording)
		recording = std::make_shared<DX12RecordingComputeResources>();
	return recording.get();
}

static bool ResolveRecordingBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const ComputeBinding &binding, const std::wstring &name, const DX12ComputeBufferSnapshot &view,
	ComputeBufferLayout descriptorLayout, const DX12CustomComputeSession &session, ResolvedBinding &resolved)
{
	if (!SetView(resolved, binding, descriptorLayout, view.byteWidth))
		return false;
	auto key = SnapshotKey(name);
	const bool write = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	if (descriptorLayout.format != view.format && !SupportsModBufferView(device, descriptorLayout.format, write))
		return false;
	if (write) {
		auto *recording = RecordingResources(list);
		if (!recording)
			return false;
		auto &buffer = recording->buffers[{DX12ModGetReloadGenerationFast(), key}];
		if (!buffer)
			buffer = CreateRecordingComputeBuffer(device, view);
		if (buffer && buffer->state == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER &&
			DX12FindWrittenComputeBuffer(&session, name) == buffer.get())
			return false;
		resolved.recordingBuffer = buffer;
	} else {
		const auto found = session.writtenBuffers.find(key);
		if (found != session.writtenBuffers.end())
			resolved.recordingBuffer = found->second;
	}
	if (!resolved.recordingBuffer)
		return false;
	resolved.recordingName = std::move(key);
	resolved.resource = resolved.recordingBuffer->view.resource;
	resolved.workingWrite = write;
	resolved.workingRead = !write;
	return true;
}

bool ResolveBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const ComputeBinding &binding, const DX12ComputeResourceRef &reference,
	const DX12CustomComputeSession &session, const DX12RecordingBufferSnapshots *recording,
	ResolvedBinding &resolved)
{
	if (reference.texture)
		return false;
	const auto &requested = reference.view;
	const auto &resolvedName = reference.name;
	if (const auto *copy = FindBufferSnapshot(recording, SnapshotKey(resolvedName), &session)) {
		const bool partialTypedView = copy->format != DXGI_FORMAT_UNKNOWN && copy->stride && copy->byteWidth % copy->stride;
		if (!copy->resource || binding.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
			!SetView(resolved, binding, DeclaredLayout(requested, {copy->format, copy->stride}), copy->byteWidth, partialTypedView) ||
			copy->resourceOffset % resolved.stride)
			return false;
		resolved.resource = copy->resource;
		resolved.workingRead = true;
		resolved.initialState = copy->immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		resolved.firstElement = copy->resourceOffset / resolved.stride;
		return true;
	}
	DX12ComputeBufferSnapshot localView;
	if (RecordingBufferLayout(resolvedName, localView)) {
		const ComputeBufferLayout layout{localView.format, localView.stride};
		return ResolveRecordingBuffer(device, list, binding, resolvedName, localView,
			requested == resolvedName ? layout : DeclaredLayout(requested, layout), session, resolved);
	}
	auto *resource = EnsureLoadedResourceForPreSkin(device, resolvedName);
	if (!resource)
		return false;
	if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
		if (!EnsureResourceUavLocked(device, list, resource, resource->stride, 0, true,
			nullptr, resource->format) ||
			resource->uavState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			return false;
		resolved.resource = resource->uavResource;
		resolved.workingWrite = true;
		const ComputeBufferLayout current{resource->uavFormat, resource->uavStride};
		const auto view = requested == resolvedName ? current : DeclaredLayout(requested, current);
		if (!SetView(resolved, binding, view, resource->uavByteWidth))
			return false;
		if (!binding.raw && view.format == current.format && view.stride == current.stride) {
			resolved.descriptorHeap = resource->uavHeap;
			resolved.cpu = resource->uavCpu;
		}
		return true;
	}
	if (resource->uavResource) {
		if (resource->uavState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			return false;
		resolved.resource = resource->uavResource;
		resolved.workingRead = true;
		return SetView(resolved, binding,
			DeclaredLayout(requested, {resource->uavFormat, resource->uavStride}), resource->uavByteWidth);
	}
	const auto layout = DeclaredLayout(requested, {resource->format, UploadBufferElementSize(*resource)});
	if (!SetView(resolved, binding, layout, resource->byteWidth))
		return false;
	if (binding.raw) {
		resolved.resource = resource->resource;
		return true;
	}
	if (!EnsureResourceSrvLocked(device, resource, layout.stride, 0, layout.format))
		return false;
	resolved.resource = resource->srvResource ? resource->srvResource : resource->resource;
	resolved.descriptorHeap = resource->srvHeap;
	resolved.cpu = resource->srvCpu;
	return true;
}

static std::shared_ptr<DX12RecordingComputeTexture> CreateRecordingTexture(
	ID3D12Device *device, const std::wstring &name, D3D_SRV_DIMENSION dimension)
{
	D3D12_RESOURCE_DESC desc{};
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto entry = gModResources.find(name);
	if (entry != gModResources.end()) {
		const auto &config = entry->second;
		const bool array = dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY;
		const auto type = array ? L"RWTexture2DArray" : L"RWTexture2D";
		const UINT slices = config.hasArraySize ? config.arraySize : 1;
		if (config.recordingComputeResource && !_wcsicmp(config.type.c_str(), type) &&
			config.filename.empty() && config.data.empty() &&
			config.textureWidth && config.textureWidth <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
			config.textureHeight && config.textureHeight <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
			slices && slices <= D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION && (array || slices == 1)) {
			desc.Width = config.textureWidth;
			desc.Height = config.textureHeight;
			desc.DepthOrArraySize = static_cast<UINT16>(slices);
			desc.Format = ParseDx12ResourceFormat(config.format);
		}
	}
	ReleaseSRWLockShared(&gModLock);
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
	constexpr auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
	if (desc.Format == DXGI_FORMAT_UNKNOWN ||
		FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
		(support.Support1 & required) != required || !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
		return {};

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	auto texture = std::make_shared<DX12RecordingComputeTexture>();
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			texture->state, nullptr, IID_PPV_ARGS(&texture->resource))))
		return {};
	texture->dimension = dimension;
	texture->format = desc.Format;
	texture->slices = desc.DepthOrArraySize;
	return texture;
}

static bool ResolveTexture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, const ComputeBinding &binding, const DX12ComputeResourceRef &reference,
	const DX12CustomComputeSession *session, UINT64 generation, DX12CapturedTextureReads &reads, ResolvedBinding &resolved)
{
	if (const auto &view = reference.texture) {
		if (view->device != device || !view->resource || binding.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
			view->desc.ViewDimension != static_cast<D3D12_SRV_DIMENSION>(binding.dimension))
			return false;
		const auto desc = view->resource->GetDesc();
		if (binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN &&
			(!binding.layout.Matches(view->desc.ViewDimension, view->desc.Format, 0, false) ||
			(binding.layout.sampleCount && desc.SampleDesc.Count != binding.layout.sampleCount)))
			return false;
		if (view->gameAllocation) {
			DX12CapturedTextureRange range;
			if (state.computeBufferStateGeneration != generation || !range.Set(desc, view->desc, view->gameAllocation) ||
				!reads.Add(state.capturedTextureStates, view->resource.Get(), range, list->GetType()))
				return false;
		}
		resolved.resource = view->resource;
		resolved.descriptorHeap = view->heap;
		resolved.cpu = view->cpu;
		resolved.format = view->desc.Format;
		return true;
	}
	const auto &name = reference.name;
	const auto key = SnapshotKey(name);
	const bool write = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	if (write) {
		if (binding.dimension != D3D_SRV_DIMENSION_TEXTURE2D && binding.dimension != D3D_SRV_DIMENSION_TEXTURE2DARRAY)
			return false;
		auto *recording = RecordingResources(list);
		if (!recording)
			return false;
		auto &texture = recording->textures[{generation, key}];
		if (!texture)
			texture = CreateRecordingTexture(device, name, binding.dimension);
		resolved.recordingTexture = texture;
	} else {
		if (!session)
			return false;
		const auto previous = session->writtenTextures.find(key);
		if (previous == session->writtenTextures.end())
			return false;
		if (!state.recordingComputeResources)
			return false;
		const auto &textures = state.recordingComputeResources->textures;
		const auto owned = textures.find({generation, key});
		if (owned == textures.end() || owned->second != previous->second)
			return false;
		resolved.recordingTexture = previous->second;
	}
	const auto &texture = resolved.recordingTexture;
	if (!texture || texture->dimension != binding.dimension)
		return false;
	resolved.resource = texture->resource;
	resolved.format = texture->format;
	resolved.slices = texture->slices;
	resolved.recordingName = key;
	resolved.workingWrite = write;
	resolved.workingRead = !write;
	return true;
}

static void WriteComputeDescriptor(ID3D12Device *device, const ComputeBinding &binding,
	const ResolvedBinding &slot, D3D12_CPU_DESCRIPTOR_HANDLE cpu)
{
	if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
		device->CreateConstantBufferView(slot.resource ? &slot.cbv : nullptr, cpu);
		return;
	}
	if (!slot.resource && binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN) {
		const auto null = binding.layout.NullUav();
		device->CreateUnorderedAccessView(nullptr, nullptr, &null, cpu);
		return;
	}
	if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && !slot.resource && binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN) {
		const auto null = binding.layout.NullView();
		device->CreateShaderResourceView(nullptr, &null, cpu);
		return;
	}
	if (slot.cpu.ptr) {
		device->CopyDescriptorsSimple(1, cpu, slot.cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		return;
	}
	if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
		view.Format = slot.format;
		if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2D) {
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY) {
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			view.Texture2DArray.ArraySize = slot.slices;
		} else {
			view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			view.Buffer.FirstElement = slot.firstElement;
			view.Buffer.NumElements = slot.elements;
			view.Buffer.Flags = binding.raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
			view.Buffer.StructureByteStride = slot.format == DXGI_FORMAT_UNKNOWN ? slot.stride : 0;
		}
		device->CreateUnorderedAccessView(slot.resource.Get(), nullptr, &view, cpu);
		return;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Format = slot.format;
	if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2D) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = 1;
	} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		view.Texture2DArray.MipLevels = 1;
		view.Texture2DArray.ArraySize = slot.slices;
	} else {
		view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		view.Buffer.Flags = binding.raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
		view.Buffer.FirstElement = slot.firstElement;
		view.Buffer.NumElements = slot.elements;
		view.Buffer.StructureByteStride = slot.format == DXGI_FORMAT_UNKNOWN ? slot.stride : 0;
	}
	device->CreateShaderResourceView(slot.resource.Get(), &view, cpu);
}

void Retain(ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session, IUnknown *object)
{
	if (object && session.retained.insert(object).second)
		DX12RetainRecordedPipelineObject(list, DX12CommandListRuntime::GetStatePtrFast(list), object);
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *resource,
	D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	return barrier;
}

bool PrepareParameters(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12CustomComputeSession &session, const float *localIniParams)
{
	static_assert(Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count == 512);
	std::array<float, 2048> globalValues;
	const float *values = localIniParams;
	if (!values) {
		std::unordered_map<std::wstring, double> globals;
		MigotoCommandVmUtils::CopyGlobals(&globals);
		globalValues.fill(0.f);
		const std::wstring_view components = L"xyzw";
		for (const auto &[name, value] : globals) {
			if (name.size() < 2 || name.size() > 4)
				continue;
			const size_t component = components.find(name.front());
			if (component == std::wstring_view::npos)
				continue;
			unsigned slot = 0;
			bool numeric = true;
			for (size_t i = 1; i < name.size(); ++i) {
				if (name[i] < L'0' || name[i] > L'9') {
					numeric = false;
					break;
				}
				slot = slot * 10 + static_cast<unsigned>(name[i] - L'0');
			}
			if (numeric && slot < 512)
				globalValues[slot * 4 + component] = static_cast<float>(value);
		}
		values = globalValues.data();
	}
	if (session.parametersWritten &&
		memcmp(values, session.parameterValues.data(), sizeof(session.parameterValues)) == 0)
		return true;
	if (!session.parameters) {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		desc.Width = 512;
		desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&session.parameters))))
			return false;
	}
	ComPtr<ID3D12Resource> upload;
	D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	{
		std::lock_guard lock(uploadLock);
		if (!uploads.Allocate(device, values, sizeof(session.parameterValues), &upload,
			&address, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, 2 * 1024 * 1024))
			return false;
	}
	constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	constexpr auto copy = D3D12_RESOURCE_STATE_COPY_DEST;
	if (session.parametersWritten) {
		const auto barrier = Transition(session.parameters.Get(), read, copy);
		list->ResourceBarrier(1, &barrier);
	}
	D3D12_TEXTURE_COPY_LOCATION source{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	source.PlacedFootprint.Offset = address - upload->GetGPUVirtualAddress();
	source.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 512, 1, 1,
		sizeof(session.parameterValues)};
	D3D12_TEXTURE_COPY_LOCATION dest{session.parameters.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	list->CopyTextureRegion(&dest, 0, 0, 0, &source, nullptr);
	const auto barrier = Transition(session.parameters.Get(), copy, read);
	list->ResourceBarrier(1, &barrier);
	Retain(list, session, upload.Get());
	Retain(list, session, session.parameters.Get());
	memcpy(session.parameterValues.data(), values, sizeof(session.parameterValues));
	session.parametersWritten = true;
	return true;
}

class SavedComputeBindings
{
public:
	enum class Scope { ComputePipelineAndHeaps, ComputePipeline, DescriptorHeaps };

	explicit SavedComputeBindings(const DX12SimulateContext &state, Scope scope = Scope::ComputePipelineAndHeaps)
		: scope(scope), pipeline(state.BoundPipeline()), root(state.computeRootSignature),
		  resourceHeap(state.cbvSrvUavHeap), samplerHeap(state.samplerHeap)
	{
		for (UINT i = 0; i < std::size(state.graphicsRootTables); ++i) {
			if (scope != Scope::ComputePipeline && state.graphicsRootTables[i].valid)
				graphics.push_back(state.graphicsRootTables[i]);
			if (state.computeRootTables[i].valid)
				compute.push_back(state.computeRootTables[i]);
			if (scope == Scope::DescriptorHeaps)
				continue;
			if (state.computeRootDescriptors[i].valid)
				descriptors.push_back(state.computeRootDescriptors[i]);
			if (state.computeRootConstants[i].valid)
				constants.push_back(state.computeRootConstants[i]);
		}
	}

	void Restore(ID3D12GraphicsCommandList *list) const
	{
		std::array<ID3D12DescriptorHeap *, 2> heaps{};
		UINT count = 0;
		if (resourceHeap)
			heaps[count++] = resourceHeap;
		if (samplerHeap)
			heaps[count++] = samplerHeap;
		if (scope != Scope::ComputePipeline)
			list->SetDescriptorHeaps(count, heaps.data());
		if (scope != Scope::DescriptorHeaps)
			list->SetComputeRootSignature(root);
		for (const auto &table : graphics)
			list->SetGraphicsRootDescriptorTable(table.rootParameterIndex, table.baseDescriptor);
		for (const auto &table : compute)
			list->SetComputeRootDescriptorTable(table.rootParameterIndex, table.baseDescriptor);
		if (scope == Scope::DescriptorHeaps)
			return;
		for (const auto &descriptor : descriptors) {
			if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
				list->SetComputeRootConstantBufferView(descriptor.rootParameterIndex, descriptor.address);
			else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_SRV)
				list->SetComputeRootShaderResourceView(descriptor.rootParameterIndex, descriptor.address);
			else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_UAV)
				list->SetComputeRootUnorderedAccessView(descriptor.rootParameterIndex, descriptor.address);
		}
		for (const auto &constant : constants)
			for (UINT i = 0; i < constant.maxSet; ++i)
				if (constant.valueValid[i])
					list->SetComputeRoot32BitConstant(constant.rootParameterIndex, constant.values[i], i);
		list->SetPipelineState(pipeline);
	}

private:
	const Scope scope;
	ID3D12PipelineState *pipeline;
	ID3D12RootSignature *root;
	ID3D12DescriptorHeap *resourceHeap;
	ID3D12DescriptorHeap *samplerHeap;
	std::vector<RootTableState> graphics, compute;
	std::vector<RootDescriptorState> descriptors;
	std::vector<RootConstantsState> constants;
};
}

static ID3D12GraphicsCommandList *FindBufferCopyList(ID3D12GraphicsCommandList *commandList)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->independentComputeAllowed ||
		(list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE))
		return nullptr;
	return list;
}

// DX11's integer clear copies channel bits even for a floating-point view.
// Use the corresponding unsigned view on DX12. Structured buffers take the
// first word for every DWORD and cannot be cleared through a structured UAV.
static DXGI_FORMAT UintClearFormat(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_UNKNOWN:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R32_UINT:
	case DXGI_FORMAT_R32_SINT:
		return DXGI_FORMAT_R32_UINT;
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R32G32_SINT:
		return DXGI_FORMAT_R32G32_UINT;
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32A32_SINT:
		return DXGI_FORMAT_R32G32B32A32_UINT;
	default:
		return DXGI_FORMAT_UNKNOWN;
	}
}

bool DX12ClearNamedComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList, const std::wstring &name,
	const migoto::UavClearValues &values, DX12CustomComputeSession &session, UINT64 generation)
{
	auto *list = FindBufferCopyList(commandList);
	if (!list || !device || !DX12StageGates::Enabled(DX12StageGates::Gate::ModCustomCompute))
		return false;
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	std::unique_lock lock(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	const auto reference = DX12ComputeResourceRef::Capture(name);
	AcquireSRWLockShared(&gModLock);
	const auto config = gModResources.find(reference.name);
	const bool writable = config != gModResources.end() &&
		(!_wcsicmp(config->second.type.c_str(), L"RWBuffer") || !_wcsicmp(config->second.type.c_str(), L"RWStructuredBuffer"));
	ReleaseSRWLockShared(&gModLock);
	if (!writable)
		return false;
	auto layout = DeclaredLayout(reference.name, {});
	if (reference.name != reference.view)
		layout = DeclaredLayout(reference.view, layout);
	const auto uintFormat = UintClearFormat(layout.format);
	if (uintFormat == DXGI_FORMAT_UNKNOWN || !layout.stride || (layout.format == DXGI_FORMAT_UNKNOWN &&
		(layout.stride % sizeof(UINT) || layout.stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)))
		return false;
	const bool asFloat = !values.useInteger && (layout.format == DXGI_FORMAT_R32_FLOAT ||
		layout.format == DXGI_FORMAT_R32G32_FLOAT || layout.format == DXGI_FORMAT_R32G32B32A32_FLOAT);
	const auto format = asFloat ? layout.format : uintFormat;
	if (!SupportsModBufferView(device, format, true))
		return false;
	const ComputeBinding binding{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0, false,
		layout.format == DXGI_FORMAT_UNKNOWN, D3D_SRV_DIMENSION_BUFFER};
	ResolvedBinding output;
	const auto snapshots = CurrentRecordingSnapshots(state);
	if (!ResolveBuffer(device, list, binding, reference, session, snapshots.get(), output))
		return false;
	auto *resource = DX12WrapperRuntimeUtils::UnwrapResource(output.resource.Get());
	if (!output.recordingBuffer) {
		ComPtr<ID3D12Device> owner;
		if (FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
			return false;
	}
	const UINT64 bytes = UINT64(output.elements) * output.stride;
	const UINT elementBytes = DX12PsoInputLayoutUtils::FormatSize(format);
	if (!elementBytes || bytes % elementBytes || bytes / elementBytes > UINT_MAX || output.firstElement)
		return false;
	constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	if (!session.clearCpuHeap) {
		const D3D12_DESCRIPTOR_HEAP_DESC desc{heapType, 1};
		if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&session.clearCpuHeap))))
			return false;
	}
	D3D12_CPU_DESCRIPTOR_HANDLE visible{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	ID3D12DescriptorHeap *heap = nullptr;
	UINT increment = 0;
	if (!DX12AllocateInheritedComputeTable(device, heapType, 1, visible, gpu, increment, heap))
		return false;
	const auto cpu = session.clearCpuHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
	desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	desc.Format = format;
	desc.Buffer.NumElements = static_cast<UINT>(bytes / elementBytes);
	device->CreateUnorderedAccessView(resource, nullptr, &desc, cpu);
	device->CopyDescriptorsSimple(1, visible, cpu, heapType);
	Retain(list, session, heap);
	Retain(list, session, resource);
	lock.unlock();

	DX12ModFlushDrawSrvReplacement(list);
	SavedComputeBindings saved(*state, SavedComputeBindings::Scope::DescriptorHeaps);
	DX12InternalReplayScope replay;
	constexpr auto uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	D3D12_RESOURCE_BARRIER order{};
	order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	order.UAV.pResource = resource;
	const auto before = output.recordingBuffer && output.recordingBuffer->state != uavState ?
		Transition(resource, output.recordingBuffer->state, uavState) : order;
	list->ResourceBarrier(1, &before);
	list->SetDescriptorHeaps(1, &heap);
	if (asFloat)
		list->ClearUnorderedAccessViewFloat(gpu, cpu, resource, values.floating, 0, nullptr);
	else
		list->ClearUnorderedAccessViewUint(gpu, cpu, resource, values.integer, 0, nullptr);
	list->ResourceBarrier(1, &order);
	saved.Restore(list);
	if (output.recordingBuffer) {
		output.recordingBuffer->state = uavState;
		session.writtenBuffers.insert_or_assign(output.recordingName, output.recordingBuffer);
	}
	return true;
}

static bool RecordBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const std::wstring &destination, const DX12ComputeBufferSnapshot &input, UINT64 inputOffset,
	D3D12_RESOURCE_STATES inputState, ComputeBufferLayout layout, DX12CustomComputeSession &session,
	bool publish = false, Bunny::ResourceCopyAdmission *admission = nullptr, UINT64 destinationBytes = 0)
{
	if (!input.resource || !input.byteWidth)
		return false;
	const auto sourceDesc = input.resource->GetDesc();
	if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || inputOffset > sourceDesc.Width ||
		input.byteWidth > sourceDesc.Width - inputOffset)
		return false;

	const UINT64 allocationBytes = destinationBytes ? destinationBytes : input.byteWidth;
	if (admission && !admission->Enter())
		return false;
	const auto key = SnapshotKey(destination);
	UINT structureStride = input.structureStride;
	layout = DeclaredLayout(destination, layout, &structureStride);
	if (!layout.stride || (!destinationBytes && allocationBytes % layout.stride) ||
		(destinationBytes && structureStride && (structureStride % 4 || allocationBytes % structureStride ||
			structureStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)))
		return false;
	auto *recording = publish ? RecordingSnapshots(list, true) : nullptr;
	if (publish && !recording)
		return false;
	if (const auto *previous = FindBufferSnapshot(recording, key, nullptr))
		session.snapshots.try_emplace(key, *previous);
	const auto existing = session.snapshots.find(key);
	DX12ComputeBufferSnapshot copy;
	const bool reuse = existing != session.snapshots.end() &&
		!existing->second.immutableUpload && existing->second.resource != input.resource &&
		existing->second.byteWidth == allocationBytes;
	if (reuse) {
		copy = existing->second;
	} else {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = allocationBytes;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copy.resource))))
			return false;
	}
	copy.byteWidth = allocationBytes;
	copy.stride = layout.stride;
	copy.format = layout.format;
	copy.structureStride = structureStride;
	auto *from = DX12WrapperRuntimeUtils::UnwrapResource(input.resource.Get());
	auto *to = DX12WrapperRuntimeUtils::UnwrapResource(copy.resource.Get());

	DX12InternalReplayScope internalReplay;
	const bool transitionSource = !(inputState & D3D12_RESOURCE_STATE_COPY_SOURCE);
	if (transitionSource) {
		const auto barrier = Transition(from, inputState, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->ResourceBarrier(1, &barrier);
	}
	constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if (reuse) {
		const auto barrier = Transition(to, read, D3D12_RESOURCE_STATE_COPY_DEST);
		list->ResourceBarrier(1, &barrier);
	}
	if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
		DX12Mcp::Record(DX12Mcp::Operation::CopyBuffer, list, to, from, 0, inputOffset, input.byteWidth);
	list->CopyBufferRegion(to, 0, from, inputOffset, input.byteWidth);
	std::array barriers{
		Transition(to, D3D12_RESOURCE_STATE_COPY_DEST, read),
		Transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, inputState)
	};
	list->ResourceBarrier(transitionSource ? 2 : 1, barriers.data());
	Retain(list, session, input.resource.Get());
	Retain(list, session, copy.resource.Get());
	if (recording)
		recording->buffers.insert_or_assign(key, copy);
	session.snapshots.insert_or_assign(key, std::move(copy));
	gResourceAliases.Remove(destination);
	return true;
}

static DX12StoreCbv::Recording &StoreRecording(DX12SimulateContext &state)
{
	const auto generation = DX12ModGetReloadGenerationFast();
	auto &record = state.storeCbv;
	if (!record || record->generation != generation) {
		record = std::make_shared<DX12StoreCbv::Recording>();
		record->generation = generation;
	}
	return *record;
}

void DX12StoreCbv::ObserveHeap(DX12SimulateContext &state, ID3D12DescriptorHeap *heap)
{
	if (!state.recordingClosed)
		StoreRecording(state).heap = heap;
}

void DX12StoreCbv::Observe(DX12SimulateContext &state, bool graphics, UINT rootIndex, UINT64 identity)
{
	if (state.recordingClosed || rootIndex >= MaxRootParameters)
		return;
	auto &record = StoreRecording(state);
	(graphics ? record.graphics : record.compute)[rootIndex] = identity;
}

static ComPtr<ID3D12Resource> BoundStoreUpload(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const Bunny::CommandListTarget &target, UINT64 generation, UINT64 &bytes)
{
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || state->recordingClosed || !state->storeCbv || state->storeCbv->generation != generation)
		return {};
	const bool graphics = target.stage != Bunny::CommandListShaderStage::Compute;
	const auto [visibility, denyAccess] = DX12ShaderStageAccess(target.stage);
	const auto &observed = graphics ? state->storeCbv->graphics : state->storeCbv->compute;
	DX12RootSignatureSummary root;
	if (!DX12GetRootSignatureSummary(graphics ? state->graphicsRootSignature : state->computeRootSignature, &root) || !root.parsed ||
		(root.flags & denyAccess))
		return {};
	UINT64 address = 0, identity = 0;
	UINT required = 1;
	for (const auto &parameter : root.parameters) {
		const auto index = parameter.rootParameterIndex;
		if (index >= observed.size() || !observed[index] ||
			(parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && parameter.shaderVisibility != visibility))
			continue;
		if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && parameter.shaderRegister == target.slot && !parameter.registerSpace) {
			const auto &binding = graphics ? state->graphicsRootDescriptors[index] : state->computeRootDescriptors[index];
			if (identity || observed[index] == DX12StoreCbv::Table || !binding.valid || binding.type != D3D12_ROOT_PARAMETER_TYPE_CBV)
				return {};
			address = binding.address;
			identity = observed[index];
			continue;
		}
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || observed[index] != DX12StoreCbv::Table)
			continue;
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || range.registerSpace || target.slot < range.baseShaderRegister ||
				target.slot - range.baseShaderRegister >= range.numDescriptors)
				continue;
			D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
			DescriptorRecord descriptor;
			if (identity || !state->storeCbv->heap || state->storeCbv->heap.Get() != state->cbvSrvUavHeap ||
				!DX12BoundTableSource(device, *state, range, target.slot, cpu, graphics) ||
				!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(cpu.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &descriptor) ||
				descriptor.kindId != DescriptorKind::CBV_ID || !descriptor.viewResourceGeneration ||
				!DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(descriptor.cbv))
				return {};
			address = descriptor.cbv.BufferLocation;
			required = descriptor.cbv.SizeInBytes;
			identity = descriptor.viewResourceGeneration;
		}
	}
	if (!identity || !address || address % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
		return {};
	// DX11 Store indexes the underlying allocation from byte zero, even when a
	// CBV begins later or covers only part of the resource.
	return DX12StoreCbv::AcquireUpload(address, required, identity, bytes);
}

static DX12ComputeBufferSnapshot ResolveNamedReadOnlyUploadLocked(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, const DX12ComputeResourceRef &reference,
	std::shared_ptr<const DX12TextureView> *texture = nullptr, bool requireReadOnlyDeclaration = false, bool *nullSource = nullptr)
{
	if (nullSource)
		*nullSource = false;
	if (generation != DX12ModGetReloadGenerationFast())
		return {};
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto name = SnapshotKey(reference.name);
	if (const auto *copy = FindBufferSnapshot(RecordingSnapshots(list, false), name, session)) {
		if (nullSource)
			*nullSource = !copy->resource;
		return {};
	}
	if (session && (session->writtenBuffers.contains(name) || session->writtenTextures.contains(name)))
		return {};

	// A GPU-owned working resource supersedes its initialization upload. Only
	// pin authoritative immutable bytes, never wait for this recording to execute.
	std::shared_ptr<const DX12TextureView> view;
	if (texture || nullSource) {
		// Recording/session overrides were checked above. A file view can also
		// be the pinned value of a reference whose source name has since changed.
		const auto result = DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, reference.name, view);
		if (nullSource) {
			*nullSource = result == DX12NamedTextureResult::MissingFile || (result == DX12NamedTextureResult::Resolved && !view);
			if (result != DX12NamedTextureResult::OtherResource)
				return {}; // A live texture cannot provide an IA buffer view.
		}
		if (result != DX12NamedTextureResult::OtherResource &&
			(result != DX12NamedTextureResult::Resolved || !view || !view->resource))
			return {};
	}
	if (!view && !EnsureLoadedResourceForCommandList(device, reference.name)) {
		if (nullSource) {
			// Failed initialization leaves no physical resource. A live GPU-owned
			// allocation or a declaration reserved for compute must still reject the draw.
			AcquireSRWLockShared(&gModLock);
			const auto loaded = gLoadedResources.find(reference.name);
			*nullSource = generation == gReloadGeneration && loaded != gLoadedResources.end() && loaded->second.failed &&
				!loaded->second.resource && !loaded->second.uavResource && !loaded->second.srvResource && !loaded->second.primaryTextureView;
			ReleaseSRWLockShared(&gModLock);
		}
		return {};
	}
	DX12ComputeBufferSnapshot upload;
	AcquireSRWLockShared(&gModLock);
	const auto config = gModResources.find(reference.name);
	const auto loaded = gLoadedResources.find(reference.name);
	if (generation == gReloadGeneration && config != gModResources.end() && !config->second.recordingComputeResource &&
		(!requireReadOnlyDeclaration || !MigotoIniCommandListUtils::StartsWithI(config->second.type, L"RW")) &&
		loaded != gLoadedResources.end() && !loaded->second.uavResource) {
		if (texture && view && view == loaded->second.primaryTextureView)
			*texture = std::move(view);
		else if (!view && !loaded->second.primaryTextureView)
			upload = {loaded->second.resource, loaded->second.byteWidth, loaded->second.stride, loaded->second.format};
	}
	ReleaseSRWLockShared(&gModLock);
	ComPtr<ID3D12Device> owner;
	if (!upload.resource || !upload.byteWidth || upload.resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		FAILED(upload.resource->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
		return {};
	return upload;
}

std::optional<DX12ComputeBufferSnapshot> DX12CaptureGameIaBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, UINT64 generation, const Bunny::CommandListAction &action)
{
	if (!_wcsicmp(action.resource.c_str(), L"null"))
		return DX12ComputeBufferSnapshot{};
	std::lock_guard bindings(gDX12ComputeBindingMutex);
	const auto reference = DX12ComputeResourceRef::Capture(action.resource);
	if (!_wcsicmp(reference.name.c_str(), L"null"))
		return DX12ComputeBufferSnapshot{};
	const bool vertex = action.kind == Bunny::CommandListActionKind::SetVertexBuffer;
	bool nullSource = false;
	auto buffer = ResolveNamedReadOnlyUploadLocked(device, list, session, generation, reference, nullptr, vertex,
		action.preserveIaOnNull ? &nullSource : nullptr);
	if (nullSource)
		return DX12ComputeBufferSnapshot{};
	if (!buffer.resource || buffer.byteWidth > UINT_MAX)
		return std::nullopt;
	if (vertex) {
		buffer.stride = migoto::BufferBindingStride(buffer.stride, buffer.format, static_cast<UINT>(buffer.byteWidth));
		if (!buffer.stride || buffer.stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
			return std::nullopt;
	} else {
		const UINT indexBytes = buffer.format == DXGI_FORMAT_R16_UINT ? 2 : buffer.format == DXGI_FORMAT_R32_UINT ? 4 : 0;
		if (!indexBytes || buffer.byteWidth % indexBytes)
			return std::nullopt;
	}
	return buffer;
}

static const char *TexturePixelDumpSkipReason(const DX12TextureView &view, const D3D12_RESOURCE_DESC &desc)
{
	if ((desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
		desc.SampleDesc.Count != 1)
		return "unsupported_texture_dimension";
	DX12CapturedTextureRange range;
	if (!range.Set(desc, view.desc, view.gameAllocation) || range.firstSubresource ||
		range.mipCount != desc.MipLevels || range.sliceCount != desc.DepthOrArraySize || view.desc.Format != desc.Format)
		return "partial_or_reinterpreted_view";
	if (!view.fileUpload || view.gameAllocation || desc.Flags != D3D12_RESOURCE_FLAG_NONE)
		return "no_immutable_texture_upload";
	return nullptr;
}

static DX12ComputeBufferSnapshot WrittenBufferForDump(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, const DX12ComputeResourceRef &reference, D3D12_RESOURCE_STATES &resourceState)
{
	if (!session || session->writtenBuffers.empty() || generation != DX12ModGetReloadGenerationFast())
		return {};
	const auto key = SnapshotKey(reference.name);
	const auto written = session->writtenBuffers.find(key);
	if (written == session->writtenBuffers.end())
		return {};
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *copies = RecordingSnapshots(list, false);
	if (FindBufferSnapshot(copies, key, session) ||
		(reference.view != reference.name && FindBufferSnapshot(copies, SnapshotKey(reference.view), session)))
		return {};
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->recordingComputeResources)
		return {};
	// A session can only describe the allocation published by this recording and configuration.
	const auto &buffers = state->recordingComputeResources->buffers;
	const auto allocation = buffers.find({generation, key});
	if (allocation == buffers.end() || allocation->second != written->second)
		return {};
	const auto &view = written->second->view;
	ComPtr<ID3D12Device> owner;
	if (!view.resource || FAILED(view.resource->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
		return {};
	resourceState = written->second->state;
	return view;
}

void DX12DumpNamedResource(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, const Bunny::CommandListAction &action)
{
	wchar_t directory[MAX_PATH];
	UINT64 number = 0, captureId = 0;
	if (!device || !commandList || !action.dump || !DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
		return;
	const unsigned formats = action.dump->formats;
	DX12ComputeBufferSnapshot buffer;
	bool gpuWritten = false;
	D3D12_RESOURCE_STATES resourceState{};
	std::shared_ptr<const DX12TextureView> texture;
	{
		std::lock_guard bindings(gDX12ComputeBindingMutex);
		const auto reference = DX12ComputeResourceRef::Capture(action.resource);
		if (formats & (DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_DESC) | DX12AnalysisOptions::BothFormats)) {
			buffer = WrittenBufferForDump(device, commandList, session, generation, reference, resourceState);
			gpuWritten = buffer.resource != nullptr;
		}
		if (!gpuWritten)
			buffer = ResolveNamedReadOnlyUploadLocked(device, commandList, session, generation, reference, &texture);
	}
	ID3D12Resource *resource = texture ? texture->resource.Get() : buffer.resource.Get();
	if (!resource) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, action.dump->label, "no_immutable_upload", captureId);
		return;
	}
	const auto desc = resource->GetDesc();
	const char *pixelSkip = nullptr;
	if (texture) {
		const bool captured2D = texture->gameAllocation && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		pixelSkip = TexturePixelDumpSkipReason(*texture, desc);
		if (pixelSkip && !captured2D) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, action.dump->label, pixelSkip, captureId);
			return;
		}
	} else if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || buffer.byteWidth > SIZE_MAX || buffer.byteWidth > desc.Width) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, action.dump->label, "no_immutable_upload", captureId);
		return;
	}
	if (formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_DESC)) {
		if (!DX12FrameAnalysis::WriteCommandDescription(directory, number, action.dump->label, desc,
			gpuWritten ? buffer.structureStride : buffer.stride, captureId))
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, action.dump->label, "description_write_failed", captureId);
	}
	if (texture) {
		if (!(formats & DX12AnalysisOptions::Bits(FrameAnalysisOptions::FMT_2D_DDS)))
			return;
		if (pixelSkip)
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, action.dump->label, pixelSkip, captureId);
		else if (!DX12FrameAnalysis::WriteCommandTexture(directory, number, action.dump->label, *texture, captureId))
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, action.dump->label, "texture_write_failed", captureId);
		return;
	}
	if (!(formats & DX12AnalysisOptions::BothFormats))
		return;
	if (gpuWritten) {
		auto job = std::make_shared<DX12CommandBufferReadback>();
		job->label = action.dump->label;
		job->generation = generation;
		job->formats = formats;
		job->stride = buffer.stride;
		job->occurrence = number;
		if (const auto *reason = DX12FrameAnalysisState::RegisterCommandReadback(captureId, buffer.byteWidth, job))
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, action.dump->label, reason, captureId);
		else {
			auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
			DX12InternalReplayScope replay;
			DX12RecordCommandBufferReadback(list, DX12WrapperRuntimeUtils::UnwrapResource(resource), resourceState, buffer.byteWidth, job);
		}
		return;
	}
	const D3D12_RANGE range{0, static_cast<SIZE_T>(buffer.byteWidth)}, noWrite{};
	void *mapped = nullptr;
	if (FAILED(buffer.resource->Map(0, &range, &mapped)))
		return;
	const bool written = DX12FrameAnalysis::WriteCommandBuffer(directory, number, action.dump->label,
		formats, mapped, buffer.byteWidth, buffer.stride, captureId);
	buffer.resource->Unmap(0, &noWrite);
	if (!written)
		DX12_LOG("DX12CommandDump", "event=write_failed directory=%S occurrence=%llu", directory, number);
}

void DX12StoreBufferFloat(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, MigotoCommandVmUtils::State &vm,
	const Bunny::CommandListAction &action)
{
	if (!device || !commandList)
		return;
	const auto context = vm.Context(action.iniNamespace);
	auto *local = MigotoCommandVmUtils::FindLocal(context, action.key);
	if (!local) {
		bool missing = false;
		MigotoCommandVmUtils::LookupVariable(context, action.key, nullptr, &missing);
		if (missing || MigotoCommandVmUtils::IsLockedGlobal(context, action.key))
			return;
	}
	// DX11 binds every variable in the index before executing the command.
	// Validate names without evaluating an operand (which may sample random).
	for (auto pos = action.value.find(L'$'); pos != std::wstring::npos; pos = action.value.find(L'$', pos)) {
		const auto end = migoto::VariableTokenEnd(action.value, pos + 1, true);
		bool missing = false;
		MigotoCommandVmUtils::LookupVariable(context, action.value.substr(pos, end - pos), nullptr, &missing);
		if (missing)
			return;
		pos = end;
	}
	MigotoCommandVmUtils::ExpressionParser index(action.value, context);
	const auto offset = migoto::StoreByteOffset(index.Parse());
	if (!index.ok || !offset)
		return;
	std::lock_guard bindings(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return;
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	UINT64 bytes = 0;
	ComPtr<ID3D12Resource> upload;
	if (action.target.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
		upload = BoundStoreUpload(device, list, action.target, generation, bytes);
		ComPtr<ID3D12Device> owner;
		if (!upload || !bytes || upload->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
			FAILED(upload->GetDevice(IID_PPV_ARGS(&owner))) ||
			DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
			return;
	} else {
		auto named = ResolveNamedReadOnlyUploadLocked(device, commandList, session, generation, DX12ComputeResourceRef::Capture(action.resource));
		if (!named.resource)
			return;
		upload = std::move(named.resource);
		bytes = named.byteWidth;
	}
	float value = 0;
	if (*offset + sizeof(value) <= bytes && !DX12ReadUploadBytes(upload.Get(), *offset, sizeof(value), &value))
		return;
	if (local)
		*local = value;
	else
		MigotoCommandVmUtils::SetScopedGlobal(context, action.key, value, true);
}

static bool IsUploadHeap(D3D12_HEAP_TYPE type)
{
	return type == D3D12_HEAP_TYPE_UPLOAD || type == D3D12_HEAP_TYPE_GPU_UPLOAD;
}

static bool ResolveComputeBufferSource(ID3D12Device *device, const std::wstring &name,
	const DX12RecordingBufferSnapshots *recording, const DX12CustomComputeSession &session, DX12ComputeBufferSource &result)
{
	auto &input = result.view;
	auto &inputState = result.state;
	if (const auto *previous = FindBufferSnapshot(recording, SnapshotKey(name), &session)) {
		input = *previous;
		if (input.immutableUpload)
			inputState = D3D12_RESOURCE_STATE_GENERIC_READ;
	} else if (const auto *buffer = DX12FindWrittenComputeBuffer(&session, name)) {
		input = buffer->view;
		inputState = buffer->state;
	} else {
		const auto *loaded = EnsureLoadedResourceForPreSkin(device, name);
		if (!loaded)
			return false;
		if (loaded->uavResource) {
			if (loaded->uavState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				return false;
			input = {loaded->uavResource, loaded->uavByteWidth, loaded->uavStride, loaded->uavFormat};
			inputState = loaded->uavState;
		} else {
			input = {loaded->resource, loaded->byteWidth, UploadBufferElementSize(*loaded), loaded->format};
			D3D12_HEAP_PROPERTIES properties{};
			D3D12_HEAP_FLAGS flags{};
			if (!input.resource || FAILED(input.resource->GetHeapProperties(&properties, &flags)) ||
				!IsUploadHeap(properties.Type))
				return false;
			inputState = D3D12_RESOURCE_STATE_GENERIC_READ;
			result.residentUpload = true;
		}
		input.structureStride = loaded->structureStride;
	}
	return input.resource && input.byteWidth;
}

static UINT64 RegionDestinationSize(const std::wstring &destination, UINT64 selectedBytes, UINT sourceStructureStride)
{
	AcquireSRWLockShared(&gModLock);
	const auto found = gModResources.find(destination);
	UINT64 bytes = 0;
	if (found != gModResources.end() && ResourceConfigLooksLikeBuffer(found->second)) {
		const auto &config = found->second;
		bytes = selectedBytes;
		if (config.hasByteWidth)
			bytes = config.byteWidth;
		else if (config.hasArraySize) {
			const UINT stride = config.hasStride ? config.stride : config.format.empty() ?
				sourceStructureStride : DX12PsoInputLayoutUtils::FormatSize(ParseDx12ResourceFormat(config.format));
			bytes = config.negativeArraySize ? 0 : UINT64{stride} * config.arraySize;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return bytes <= UINT_MAX ? bytes : 0;
}

static bool RecordRegionSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *list, const std::wstring &destination,
	DX12ComputeBufferSnapshot input, D3D12_RESOURCE_STATES sourceState, ComputeBufferLayout layout,
	const migoto::BufferRegion &region, DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission)
{
	// The origin is the physical allocation, including when IA binds only a later window.
	const UINT64 width = input.byteWidth;
	if (input.resourceOffset || width != input.resource->GetDesc().Width || width > UINT_MAX || region.offset >= width)
		return false;
	const UINT structureStride = input.structureStride;
	if (structureStride && (region.offset % structureStride || region.length % structureStride))
		return false;
	const UINT64 selectedBytes = (std::min)(UINT64{region.length}, width);
	const UINT64 destinationBytes = RegionDestinationSize(destination, selectedBytes, structureStride);
	input.byteWidth = region.ClippedCopyLength(width, destinationBytes);
	if (!input.byteWidth || (structureStride && input.byteWidth % structureStride))
		return false;
	return RecordBufferSnapshot(device, list, destination, input, region.offset, sourceState, layout,
		session, false, admission, destinationBytes);
}

bool DX12CopyCustomComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const std::wstring &source, DX12CustomComputeSession &session,
	Bunny::ResourceCopyAdmission *admission, const migoto::BufferRegion *region)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || source.empty())
		return false;
	const auto name = gResourceAliases.HasAny() ? gResourceAliases.Resolve(source) : source;
	DX12ComputeBufferSource input;
	if (!ResolveComputeBufferSource(device, name, RecordingSnapshots(list, false), session, input))
		return false;
	const auto layout = DeclaredLayout(source, {input.view.format, input.view.stride});
	if (region)
		return RecordRegionSnapshot(device, list, destination, input.view, input.state, layout, *region, session, admission);
	return RecordBufferSnapshot(device, list, destination, input.view, input.view.resourceOffset, input.state,
		layout, session, false, admission);
}

static bool GetBufferCopyState(ID3D12GraphicsCommandList *list,
	const DX12BufferResourceSummary &source, D3D12_RESOURCE_STATES &sourceState,
	D3D12_RESOURCE_STATES required = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)
{
	D3D12_HEAP_PROPERTIES properties{};
	D3D12_HEAP_FLAGS flags{};
	const bool upload = source.hasResourceHeapType ?
		IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(source.resourceHeapType)) :
		SUCCEEDED(source.resource->GetHeapProperties(&properties, &flags)) && IsUploadHeap(properties.Type);
	if (upload) {
		sourceState = D3D12_RESOURCE_STATE_GENERIC_READ;
		return (sourceState & required) == required;
	}
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!runtime || runtime->computeBufferStateGeneration != DX12ModGetReloadGenerationFast())
		return false;
	const auto known = runtime->computeBufferStates.find(source.resource);
	// The GPU-VA wrapper cache carries the buffer range. The native
	// tracker supplies the allocation generation that guards reuse.
	if (known == runtime->computeBufferStates.end() || !(known->second.state & required) ||
		known->second.resourceGeneration != DX12TrackedBufferGeneration(source.resource))
		return false;
	sourceState = known->second.state;
	return true;
}

static bool CopyIaBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, D3D12_GPU_VIRTUAL_ADDRESS address, UINT viewBytes, ComputeBufferLayout layout,
	D3D12_RESOURCE_STATES required, DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission,
	const migoto::BufferRegion *region, ID3D12Resource *boundAllocation)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || !address || !viewBytes)
		return false;
	DX12BufferResourceSummary source;
	ComPtr<ID3D12Resource> allocation;
	if (boundAllocation) {
		source.resource = DX12WrapperRuntimeUtils::UnwrapResource(boundAllocation);
		source.resourceDesc = source.resource->GetDesc();
		source.hasResourceDesc = true;
		const UINT64 base = source.resource->GetGPUVirtualAddress();
		if (address < base || address - base >= source.resourceDesc.Width || viewBytes > source.resourceDesc.Width - (address - base))
			return false;
		source.resourceOffset = address - base;
	} else if (region) {
		allocation.Attach(DX12AcquireUniqueBufferAllocation(address, source, viewBytes));
		if (!allocation)
			return false;
	} else if (!DX12ResolveBufferResourceByGpuVa(address, viewBytes, &source) || !source.resource) {
		return false;
	}
	D3D12_RESOURCE_STATES sourceState{};
	if (!GetBufferCopyState(list, source, sourceState, required))
		return false;
	DX12ComputeBufferSnapshot input{source.resource, viewBytes, layout.stride, layout.format};
	if (region) {
		input.byteWidth = source.hasResourceDesc ? source.resourceDesc.Width : source.resource->GetDesc().Width;
		return RecordRegionSnapshot(device, list, destination, input, sourceState, layout, *region, session, admission);
	}
	return RecordBufferSnapshot(device, list, destination, input, source.resourceOffset, sourceState, layout, session, false, admission);
}

bool DX12CopyCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, const migoto::BufferRegion *region, ID3D12Resource *boundAllocation)
{
	return CopyIaBuffer(device, commandList, destination, view.BufferLocation, view.SizeInBytes,
		{DXGI_FORMAT_UNKNOWN, view.StrideInBytes}, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, session, admission, region, boundAllocation);
}

bool DX12CopyCustomComputeIndexRegion(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_INDEX_BUFFER_VIEW &view, const migoto::BufferRegion &region,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, ID3D12Resource *boundAllocation)
{
	if (view.Format != DXGI_FORMAT_R16_UINT && view.Format != DXGI_FORMAT_R32_UINT)
		return false;
	return CopyIaBuffer(device, commandList, destination, view.BufferLocation, view.SizeInBytes,
		{view.Format, migoto::DxgiFormatSize(view.Format)}, D3D12_RESOURCE_STATE_INDEX_BUFFER, session, admission, &region, boundAllocation);
}

bool DX12SampleCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return false;
	if (!view.BufferLocation || !view.SizeInBytes || (admission && !admission->Enter()))
		return false;
	const auto layout = DeclaredLayout(destination, {DXGI_FORMAT_UNKNOWN, view.StrideInBytes});
	if (layout.stride != view.StrideInBytes || layout.format != DXGI_FORMAT_UNKNOWN)
		return false;
	auto sampled = DX12SampleDrawVertexRows(device, list, view);
	if (!sampled)
		return false;
	Retain(list, session, sampled.Get());
	gResourceAliases.Remove(destination);
	session.snapshots.insert_or_assign(SnapshotKey(destination), DX12ComputeBufferSnapshot{
		std::move(sampled), view.SizeInBytes, layout.stride, layout.format});
	return true;
}

bool DX12CopyCustomComputeNativePalette(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, bool recording, Bunny::ResourceCopyAdmission *admission)
{
	auto *list = FindBufferCopyList(commandList);
	DX12NativeDrawPaletteUpload upload;
	if (!list || destination.empty() || !DX12AcquireNativeDrawPalette(device, view, &upload))
		return false;
	const DX12ComputeBufferSnapshot input{upload.resource, upload.byteWidth, upload.stride, DXGI_FORMAT_UNKNOWN};
	if (admission && !admission->Enter())
		return false;
	const auto layout = DeclaredLayout(destination, {input.format, input.stride});
	if (!layout.stride || upload.byteWidth % layout.stride)
		return false;
	if (upload.resourceOffset % layout.stride) {
		return RecordBufferSnapshot(device, list, destination, input, upload.resourceOffset,
			D3D12_RESOURCE_STATE_GENERIC_READ, layout, session, recording);
	}

	// AcquireNativeDrawPalette publishes an append-only upload slice. The
	// small compute table can read it directly for the same snapshot semantics.
	auto *snapshots = recording ? RecordingSnapshots(list, true) : nullptr;
	if (recording && !snapshots)
		return false;
	const auto key = SnapshotKey(destination);
	DX12ComputeBufferSnapshot slice{
		std::move(upload.resource), upload.byteWidth, layout.stride, layout.format, upload.resourceOffset, true};
	Retain(list, session, slice.resource.Get());
	if (snapshots)
		snapshots->buffers.insert_or_assign(key, slice);
	session.snapshots.insert_or_assign(key, std::move(slice));
	gResourceAliases.Remove(destination);
	DX12_PROF_COUNT("NativePaletteDirectView");
	return true;
}

bool DX12CopyCustomComputeConstantBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, Bunny::CommandListShaderStage stage, UINT slot,
	DX12CustomComputeSession &session, bool recording, Bunny::ResourceCopyAdmission *admission)
{
	using Stage = Bunny::CommandListShaderStage;
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || stage == Stage::Unknown)
		return false;
	const bool compute = stage == Stage::Compute;
	const auto visibility = stage == Stage::Vertex ? D3D12_SHADER_VISIBILITY_VERTEX :
		stage == Stage::Pixel ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_ALL;
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindings(
			list, compute, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, &bindings))
		return false;
	UINT64 address = 0;
	UINT size = 0;
	for (const auto &binding : bindings) {
		if (binding.shaderRegister != slot || binding.registerSpace != 0 ||
			(binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && binding.shaderVisibility != visibility))
			continue;
		// A root descriptor supplies an address but no view length.
		const auto &descriptor = binding.descriptor;
		if (binding.rootDescriptor || !binding.hasDescriptor ||
			!descriptor.gpuVirtualAddress || !descriptor.cbvSize)
			return false;
		if (address && (address != descriptor.gpuVirtualAddress || size != descriptor.cbvSize))
			return false;
		address = descriptor.gpuVirtualAddress;
		size = descriptor.cbvSize;
	}
	DX12BufferResourceSummary source;
	D3D12_RESOURCE_STATES sourceState{};
	if (!address || !DX12ResolveTrackedBufferResourceByGpuVa(address, size, &source) ||
		!source.resource || source.viewSize < size || !GetBufferCopyState(list, source, sourceState))
		return false;
	const DX12ComputeBufferSnapshot input{source.resource, size, 16, DXGI_FORMAT_R32G32B32A32_FLOAT};
	return RecordBufferSnapshot(device, list, destination, input, source.resourceOffset,
		sourceState, {input.format, input.stride}, session, recording, admission);
}

void DX12ForgetRecordingBufferSnapshot(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, bool normalized)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (auto *recording = RecordingSnapshots(list, false)) {
		if (normalized)
			recording->buffers.erase(name);
		else
			recording->buffers.erase(SnapshotKey(name));
	}
}

bool DX12NamedBufferReferenceExists(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto key = SnapshotKey(name);
	if (const auto *snapshot = FindBufferSnapshot(RecordingSnapshots(list, false), key, session))
		return bool(snapshot->resource);
	if (DX12FindWrittenComputeBuffer(session, name) || (session && session->writtenTextures.contains(key)))
		return true;
	return EnsureLoadedResourceForCommandList(device, name);
}

UINT64 DX12CustomComputeBufferSnapshotSize(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *copy = FindBufferSnapshot(RecordingSnapshots(list, false), SnapshotKey(name), session);
	if (copy)
		return copy->resource ? copy->byteWidth : 0;
	const auto *buffer = DX12FindWrittenComputeBuffer(session, name);
	return buffer ? buffer->view.byteWidth : 0;
}

DX12RecordingComputeBuffer *DX12FindWrittenComputeBuffer(
	const DX12CustomComputeSession *session, const std::wstring &name)
{
	if (!session || session->writtenBuffers.empty())
		return nullptr;
	const auto resource = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(name);
	const auto key = SnapshotKey(gResourceAliases.HasAny() ? gResourceAliases.Resolve(resource) : resource);
	const auto it = session->writtenBuffers.find(key);
	return it == session->writtenBuffers.end() ? nullptr : it->second.get();
}

std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDraw(ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList, DX12CustomComputeSession &session, const std::wstring &name, UINT byteOffset, bool indexed)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || session.writtenBuffers.empty())
		return {};
	const auto key = SnapshotKey(DX12ComputeResourceRef::Capture(name).name);
	const auto entry = session.writtenBuffers.find(key);
	if (entry == session.writtenBuffers.end() || !entry->second->unconditionalWrite ||
		FindBufferSnapshot(RecordingSnapshots(list, false), key, &session))
		return {};
	const auto &written = entry->second;
	auto *storage = RecordingResources(list);
	if (!storage)
		return {};
	auto &signature = indexed ? storage->indexedDrawSignature : storage->drawSignature;
	if (!signature) {
		signature = indexed ?
			DX12IndirectCommand::CreateSignature(device, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)) :
			DX12IndirectCommand::CreateSignature(device, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(D3D12_DRAW_ARGUMENTS));
		if (!signature)
			return {};
	}
	auto draw = std::make_shared<DX12IndirectCommand::Draw>();
	draw->signature = signature;
	if (indexed && !storage->indexedDrawBounds) {
		ComPtr<ID3D12Device> native;
		if (FAILED(list->GetDevice(IID_PPV_ARGS(&native))))
			return {};
		storage->indexedDrawBounds = DX12IndexedDrawBounds::ForDevice(native.Get());
		if (!storage->indexedDrawBounds)
			return {};
	}
	if (indexed)
		draw->bounds = storage->indexedDrawBounds;
	DX12InternalReplayScope replay;
	DX12ComputeBufferSource source{written->view, written->state};
	source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
	auto &page = indexed ? storage->indexedDrawArguments : storage->drawArguments;
	if (!page.Capture(list, std::move(source), byteOffset, *draw))
		return {};
	if (indexed) {
		Retain(list, session, draw->bounds->pipeline.Get());
		Retain(list, session, draw->bounds->root.Get());
	}
	Retain(list, session, written->view.resource.Get());
	Retain(list, session, draw->arguments.Get());
	Retain(list, session, draw->signature.Get());
	return draw;
}

bool DX12IndirectCommand::Draw::ValidateIndexRange(ID3D12GraphicsCommandList *commandList, UINT capacity) const
{
	if (!bounds || !capacity)
		return false;
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(native);
	if (!state || !state->BoundPipeline() || !state->independentComputeAllowed || state->unknownIndirectRoots)
		return false;
	// Ordered graphics patches can own the current heaps. The guard uses root
	// descriptors only, before this draw's caller PSO/graphics patches are bound.
	SavedComputeBindings saved(*state, SavedComputeBindings::Scope::ComputePipeline);
	DX12InternalReplayScope replay;
	auto *buffer = DX12WrapperRuntimeUtils::UnwrapResource(arguments.Get());
	auto barrier = Transition(buffer, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	native->ResourceBarrier(1, &barrier);
	bounds->Record(native, buffer, offset, capacity);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	native->ResourceBarrier(1, &barrier);
	saved.Restore(native);
	return true;
}

void DX12IndirectCommand::Draw::Execute(ID3D12GraphicsCommandList *commandList) const
{
	DX12InternalReplayScope replay;
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	auto *buffer = DX12WrapperRuntimeUtils::UnwrapResource(arguments.Get());
	native->ExecuteIndirect(DX12WrapperRuntimeUtils::UnwrapCommandSignature(signature.Get()), 1, buffer, offset,
		bounds ? buffer : nullptr, bounds ? offset + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : 0);
}

std::optional<DX12ComputeResourceRef> DX12ComputeResourceRef::CaptureSlot(D3D12_DESCRIPTOR_RANGE_TYPE type,
	const std::wstring &value, ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, bool unlessNull)
{
	auto reference = Capture(value);
	if (type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || !_wcsicmp(reference.view.c_str(), L"null"))
		return reference; // DX11 processes an explicit EMPTY before checking unless_null.
	if (unlessNull) {
		const auto key = SnapshotKey(reference.name);
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		if (const auto *copy = FindBufferSnapshot(RecordingSnapshots(native, false), key, session)) {
			if (!copy->resource)
				return {};
			return reference;
		}
	}
	const auto source = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, reference.name, reference.texture);
	if (source == DX12NamedTextureResult::Resolved && !reference.texture)
		reference.name = L"null";
	if (unlessNull && (!reference.texture || source != DX12NamedTextureResult::Resolved)) {
		if (source != DX12NamedTextureResult::OtherResource)
			return {};
		const auto key = SnapshotKey(reference.name);
		if (!(session && (session->writtenTextures.contains(key) || session->writtenBuffers.contains(key))) &&
			!EnsureLoadedResourceForCommandList(device, reference.name))
			return {};
	}
	return reference;
}

static auto FindResourceDeclaration(const DX12CommandExecutionRuntimeSnapshot &config,
	const std::wstring &name, std::wstring_view iniNamespace)
{
	const auto scoped = Bunny::MigotoCommandListParserText::ResolveResourceReference(name, std::wstring(iniNamespace));
	auto entry = config.resourceProperties.find(SnapshotKey(scoped));
	if (entry == config.resourceProperties.end() && scoped != name)
		entry = config.resourceProperties.find(SnapshotKey(name));
	return entry;
}

bool DX12NamedResourceDeclared(const std::wstring &name, std::wstring_view iniNamespace)
{
	const auto *config = LoadCommandExecutionRuntimeSnapshot();
	return config && FindResourceDeclaration(*config, name, iniNamespace) != config->resourceProperties.end();
}

static float ResourceFormatResult(DXGI_FORMAT format)
{
	return format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_FORCE_UINT
		? ResourcePropertyResult::UNKNOWN : static_cast<float>(format);
}

static float BufferViewProperty(const DX12BufferProperties &buffer, migoto::ResourceProperty property)
{
	switch (property) {
	case migoto::ResourceProperty::ByteSize: return ResourcePropertyResult::BufferSize(buffer.byteWidth);
	case migoto::ResourceProperty::Stride: return buffer.stride ? static_cast<float>(buffer.stride) : ResourcePropertyResult::UNKNOWN;
	case migoto::ResourceProperty::Format: return ResourceFormatResult(buffer.format);
	default: return ResourcePropertyResult::NOT_A_TEXTURE;
	}
}

float DX12ViewProperty(ID3D12Resource *resource, DXGI_FORMAT viewFormat, migoto::ResourceProperty property, UINT structureStride)
{
	if (!resource)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	// A typed view can interpret a typeless allocation. Dimensions always describe the allocation.
	if (property == migoto::ResourceProperty::Format && viewFormat != DXGI_FORMAT_UNKNOWN)
		return ResourceFormatResult(viewFormat);
	const auto desc = resource->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		return BufferViewProperty({viewFormat, desc.Width, structureStride}, property);
	switch (property) {
	case migoto::ResourceProperty::Width: return static_cast<float>(desc.Width);
	case migoto::ResourceProperty::Height: return static_cast<float>(desc.Height);
	case migoto::ResourceProperty::ArraySize:
		return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
			? ResourcePropertyResult::NOT_A_TEXTURE : static_cast<float>(desc.DepthOrArraySize);
	case migoto::ResourceProperty::MipLevels: return static_cast<float>(desc.MipLevels);
	case migoto::ResourceProperty::Format: return ResourceFormatResult(desc.Format);
	case migoto::ResourceProperty::ByteSize:
	case migoto::ResourceProperty::Stride: return ResourcePropertyResult::NOT_A_BUFFER;
	}
	return ResourcePropertyResult::UNKNOWN;
}

static UINT64 RootBufferRemainingBytes(const DX12BufferResourceSummary &allocation)
{
	if (!allocation.hasResourceDesc || allocation.resourceOffset >= allocation.resourceDesc.Width)
		return 0;
	return allocation.resourceDesc.Width - allocation.resourceOffset;
}

static bool CoversRawRootWindow(UINT64 byteWidth, UINT64 originalWindow)
{
	constexpr UINT elementBytes = sizeof(UINT);
	return originalWindow && byteWidth >= originalWindow && byteWidth % elementBytes == 0 && byteWidth / elementBytes <= UINT_MAX;
}

static float GpuAddressSrvProperty(D3D12_GPU_VIRTUAL_ADDRESS address, migoto::ResourceProperty property,
	const std::optional<DX12BufferProperties> &assignedBuffer = std::nullopt)
{
	if (!address)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (property != migoto::ResourceProperty::ByteSize)
		return BufferViewProperty({DXGI_FORMAT_UNKNOWN, 0}, property);
	DX12BufferResourceSummary allocation{};
	if (!DX12ResolveTrackedBufferResourceByGpuVa(address, 1, &allocation))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const UINT64 originalWindow = RootBufferRemainingBytes(allocation);
	if (!originalWindow)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (assignedBuffer && CoversRawRootWindow(assignedBuffer->byteWidth, originalWindow))
		return ResourcePropertyResult::BufferSize(assignedBuffer->byteWidth);
	return ResourcePropertyResult::BufferSize(allocation.resourceDesc.Width);
}

static bool CompatibleCallerTextureFormat(DXGI_FORMAT assigned, DXGI_FORMAT original, bool write)
{
	return assigned == original || (!write && DX12TextureHashUtils::FormatsDifferOnlyBySrgb(assigned, original));
}

struct CallerTextureSource
{
	ID3D12Device *device;
	const DX12ComputeResourceRef &reference;
	const DX12CustomComputeSession *session;

	std::optional<float> Property(ID3D12GraphicsCommandList *list, const DX12SimulateContext &state, UINT slot,
		DescriptorRecord &original, migoto::ResourceProperty property) const
	{
		if (!DX12ComputeDescriptorTables::DescribeCallerView(original))
			return {};
		const auto dimension = static_cast<D3D_SRV_DIMENSION>(original.srv.ViewDimension);
		const ComputeBinding binding{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, false, false, dimension};
		ResolvedBinding replacement;
		DX12CapturedTextureReads reads;
		if (dimension == D3D_SRV_DIMENSION_BUFFER ||
			!ResolveTexture(device, list, state, binding, reference, session, DX12ModGetReloadGenerationFast(), reads, replacement) ||
			!CompatibleCallerTextureFormat(replacement.format, original.srv.Format, false))
			return {};
		return DX12ViewProperty(replacement.resource.Get(), replacement.format, property);
	}
};

static const DX12CurrentShaderResourceBinding *FindObservedBinding(ID3D12GraphicsCommandList *list,
	Bunny::CommandListShaderStage stage, UINT slot, D3D12_DESCRIPTOR_RANGE_TYPE type,
	const DX12SimulateContext *state, std::vector<DX12CurrentShaderResourceBinding> &bindings)
{
	const bool compute = stage == Bunny::CommandListShaderStage::Compute;
	const auto [visibility, denied] = DX12ShaderStageAccess(stage);
	const UINT64 epoch = DX12HotPathState::srvPropertyEpoch[compute].load(std::memory_order_relaxed);
	if (!state || !(epoch & 1) || state->srvObservations[compute].epoch != epoch)
		return nullptr;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(list, compute,
		type, slot, 0, &bindings, denied, type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV))
		return nullptr;
	for (const auto &binding : bindings) {
		if (binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
			binding.shaderVisibility != visibility)
			continue;
		if (!state->srvObservations[compute].CanRead(epoch, binding.rootParameterIndex, binding.rootDescriptor) ||
			(compute && (state->unknownIndirectRoots & (UINT64{1} << binding.rootParameterIndex))))
			continue;
		return &binding;
	}
	return nullptr;
}

static float CurrentSrvProperty(ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage, UINT slot,
	migoto::ResourceProperty property, std::optional<DX12BufferProperties> assignedBuffer, const CallerTextureSource *texture = nullptr)
{
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	const auto *current = FindObservedBinding(list, stage, slot, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, state, bindings);
	if (!current)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto &binding = *current;
	if (binding.rootDescriptor)
		return GpuAddressSrvProperty(binding.gpuVirtualAddress, property, assignedBuffer);
	DescriptorRecord record;
	if (!binding.hasDescriptor || !DX12DescriptorHeapShadowUtils::FindLatestDescriptor(binding.descriptor.cpuHandle, &record))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	// The physical replacement and its SRV must come from the same descriptor write.
	float result = ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (record.kindId == DescriptorKind::SRV_ID) {
		const auto assigned = texture ? texture->Property(list, *state, slot, record, property) : std::nullopt;
		if (assigned) {
			ReleaseDescriptorRecordResources(&record);
			return *assigned;
		}
		ComPtr<ID3D12Resource> resource;
		DXGI_FORMAT format = record.hasDesc ? record.srv.Format : DXGI_FORMAT_UNKNOWN;
		if (record.staticReplacement) {
			resource = record.staticReplacement->resource;
			format = record.staticReplacement->desc.Format;
		} else {
			resource.Attach(DX12AcquireTrackedViewResource(record.resource, record.viewResourceGeneration));
		}
		const bool bufferView = record.hasDesc && record.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER && !record.staticReplacement;
		const UINT structureStride = bufferView ? record.srv.Buffer.StructureByteStride : 0;
		if (assignedBuffer && bufferView) {
			// The caller keeps its buffer SRV layout, including raw views and typed null templates.
			const DXGI_FORMAT replacement = record.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW
				? DXGI_FORMAT_R32_TYPELESS : assignedBuffer->format;
			if (replacement == format && (!structureStride || structureStride == assignedBuffer->stride))
				result = BufferViewProperty({replacement, assignedBuffer->byteWidth, structureStride}, property);
			else if (resource)
				result = DX12ViewProperty(resource.Get(), format, property, structureStride);
		} else if (resource)
			result = DX12ViewProperty(resource.Get(), format, property, structureStride);
		else if (record.hasDesc && record.srv.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
			record.srv.RaytracingAccelerationStructure.Location)
			result = GpuAddressSrvProperty(record.srv.RaytracingAccelerationStructure.Location, property);
	}
	ReleaseDescriptorRecordResources(&record);
	return result;
}

float DX12BoundSrvProperty(ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage, UINT slot, migoto::ResourceProperty property)
{
	return CurrentSrvProperty(list, stage, slot, property, std::nullopt);
}

float DX12AssignedComputeSrvProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12ComputeResourceRef &reference, migoto::ResourceProperty property, UINT callerSlot)
{
	const auto readTexture = [&](ID3D12Resource *resource, DXGI_FORMAT format) {
		if (callerSlot == UINT_MAX)
			return DX12ViewProperty(resource, format, property);
		const CallerTextureSource texture{device, reference, session};
		return CurrentSrvProperty(list, Bunny::CommandListShaderStage::Compute, callerSlot, property, std::nullopt, &texture);
	};
	if (reference.texture && reference.texture->resource)
		return readTexture(reference.texture->resource.Get(), reference.texture->desc.Format);
	if (!_wcsicmp(reference.name.c_str(), L"null"))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto key = SnapshotKey(reference.name);
	const auto *copies = RecordingSnapshots(list, false);
	const auto *buffer = FindBufferSnapshot(copies, key, session);
	DX12BufferProperties source;
	if (session && !buffer) {
		const auto texture = session->writtenTextures.find(key);
		if (texture != session->writtenTextures.end())
			return readTexture(texture->second->resource.Get(), texture->second->format);
		const auto written = session->writtenBuffers.find(key);
		if (written != session->writtenBuffers.end())
			buffer = &written->second->view;
	}
	if (buffer) {
		if (!buffer->resource)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		source = {buffer->format, buffer->byteWidth, buffer->stride};
	} else if (!EnsureLoadedResourceForCommandList(device, reference.name, &source)) {
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	const auto layout = DeclaredLayout(reference.view, {source.format, source.stride ? source.stride : 4});
	source.format = layout.format;
	source.stride = layout.format == DXGI_FORMAT_UNKNOWN ? layout.stride : 0;
	return callerSlot == UINT_MAX ? BufferViewProperty(source, property) :
		CurrentSrvProperty(list, Bunny::CommandListShaderStage::Compute, callerSlot, property, source);
}

static float ReadBufferProperty(const DX12ComputeBufferSnapshot &buffer, migoto::ResourceProperty property)
{
	if (!buffer.resource)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	return BufferViewProperty({buffer.format, buffer.byteWidth, buffer.stride}, property);
}

std::optional<float> DX12ReadNamedResourceProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name, std::wstring_view iniNamespace, migoto::ResourceProperty property)
{
	const auto config = CommandExecutionRuntimeSnapshotTlsRef();
	if (!config)
		return {};
	const auto entry = FindResourceDeclaration(*config, name, iniNamespace);
	if (entry == config->resourceProperties.end())
		return {}; // DX11 rejects a resource section that was never declared.
	const uint32_t declared = entry->second.DeclaredProperty(property);
	if (declared != UINT32_MAX)
		return property == migoto::ResourceProperty::Format ? static_cast<float>(declared) : static_cast<float>(static_cast<int32_t>(declared));

	// A failed recording-local buffer copy masks an older referent of the same name.
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	const auto *copies = RecordingSnapshots(native, false);
	if (const auto *copy = FindBufferSnapshot(copies, entry->first, session))
		return ReadBufferProperty(*copy, property);
	auto resource = gResourceAliases.Resolve(entry->second.name);
	if (!_wcsicmp(resource.c_str(), L"null"))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto key = SnapshotKey(resource);
	if (resource != entry->second.name) {
		const auto target = config->resourceProperties.find(key);
		if (target != config->resourceProperties.end())
			resource = target->second.name;
		if (const auto *copy = FindBufferSnapshot(copies, key, session))
			return ReadBufferProperty(*copy, property);
	}
	if (session) {
		const auto buffer = session->writtenBuffers.find(key);
		if (buffer != session->writtenBuffers.end())
			return ReadBufferProperty(buffer->second->view, property);
		const auto texture = session->writtenTextures.find(key);
		if (texture != session->writtenTextures.end())
			return DX12ViewProperty(texture->second->resource.Get(), texture->second->format, property);
	}
	std::shared_ptr<const DX12TextureView> view;
	const auto result = DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, resource, view);
	if (result == DX12NamedTextureResult::Resolved && view)
		return DX12ViewProperty(view->resource.Get(), view->desc.Format, property);
	DX12BufferProperties source;
	if (result != DX12NamedTextureResult::OtherResource || !EnsureLoadedResourceForCommandList(device, resource, &source))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (property == migoto::ResourceProperty::Stride && !source.stride && source.format != DXGI_FORMAT_UNKNOWN)
		source.stride = migoto::DxgiFormatSize(source.format);
	return BufferViewProperty(source, property);
}

void DX12FinishRecordingComputeResources(ID3D12GraphicsCommandList *list, DX12RecordingComputeResources &recording)
{
	std::vector<D3D12_RESOURCE_BARRIER> barriers;
	const auto finish = [&barriers](ID3D12Resource *resource, D3D12_RESOURCE_STATES &state) {
		if (state == D3D12_RESOURCE_STATE_COMMON)
			return;
		barriers.push_back(Transition(DX12WrapperRuntimeUtils::UnwrapResource(resource),
			state, D3D12_RESOURCE_STATE_COMMON));
		state = D3D12_RESOURCE_STATE_COMMON;
	};
	for (auto &[key, buffer] : recording.buffers) {
		if (buffer)
			finish(buffer->view.resource.Get(), buffer->state);
	}
	for (auto &[key, texture] : recording.textures) {
		if (texture)
			finish(texture->resource.Get(), texture->state);
	}
	if (!barriers.empty()) {
		DX12InternalReplayScope internalReplay;
		list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	}
}

using ComputeUses = std::unordered_map<ID3D12Resource *, WorkingResourceUse>;

static bool AddComputeUse(ComputeUses &working, const ResolvedBinding &slot)
{
	if (!slot.workingRead && !slot.workingWrite)
		return true;
	const auto current = slot.RecordingState() ? *slot.RecordingState() : slot.initialState;
	auto *resource = DX12WrapperRuntimeUtils::UnwrapResource(slot.resource.Get());
	const auto [entry, inserted] = working.try_emplace(resource, WorkingResourceUse{slot.workingWrite, current, slot.readState});
	if (!inserted && (entry->second.write || slot.workingWrite || entry->second.initialState != current))
		return false;
	entry->second.readState |= slot.readState;
	return true;
}

// Acquire the native resource while its wrapper registration is locked. Resources
// observed only by the native tracker must still match the recorded allocation generation.
static ComPtr<ID3D12Resource> AcquireRootBuffer(ID3D12Device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
	DX12BufferResourceSummary &allocation)
{
	ComPtr<ID3D12Resource> resource;
	if (!DX12TryResolveFromGpuVaWrapper(address, 1, &allocation, resource.GetAddressOf())) {
		if (!DX12ResolveTrackedBufferResourceByGpuVa(address, 1, &allocation))
			return {};
		resource.Attach(DX12AcquireTrackedViewResource(allocation.resource, allocation.resourceGeneration));
	}
	ComPtr<ID3D12Device> owner;
	if (!resource || !allocation.hasResourceDesc || allocation.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		allocation.resourceOffset >= allocation.resourceDesc.Width || allocation.resourceOffset > address ||
		address - allocation.resourceOffset != resource->GetGPUVirtualAddress() ||
		FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device)
		return {};
	return resource;
}

float DX12BoundCbvProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage,
	UINT slot, migoto::ResourceProperty property, const DX12DispatchSlotMap &assignments)
{
	if (stage == Bunny::CommandListShaderStage::Compute) {
		const auto assigned = assignments.find({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, slot});
		if (assigned != assignments.end()) {
			// The physical view is prepared only when the dispatch is issued. Do not
			// expose the old game window as the window of a pending substitution.
			return !_wcsicmp(assigned->second.name.c_str(), L"null") ?
				ResourcePropertyResult::RESOURCE_NOT_FOUND : ResourcePropertyResult::UNKNOWN;
		}
	}
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	const auto *binding = FindObservedBinding(list, stage, slot, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, state, bindings);
	if (!binding)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	auto address = binding->gpuVirtualAddress;
	UINT viewBytes = 0;
	if (!binding->rootDescriptor) {
		const auto &descriptor = binding->descriptor;
		const D3D12_CONSTANT_BUFFER_VIEW_DESC view{descriptor.gpuVirtualAddress, descriptor.cbvSize};
		if (!binding->hasDescriptor || !DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(view))
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		address = view.BufferLocation;
		viewBytes = view.SizeInBytes;
	}
	if (!address || address % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	DX12BufferResourceSummary allocation;
	ComPtr<ID3D12Resource> resource;
	resource.Attach(DX12AcquireUniqueBufferAllocation(address, allocation));
	ComPtr<ID3D12Device> owner;
	if (!resource || FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const UINT64 available = RootBufferRemainingBytes(allocation);
	if (viewBytes > available)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (property == migoto::ResourceProperty::Offset)
		return static_cast<float>(allocation.resourceOffset);
	// A root CBV carries no size. Only the remaining allocation, capped at the
	// shader's 4096 float4 constants, is addressable through this register.
	constexpr UINT64 maxWindow = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * ResourcePropertyResult::ConstantBufferStride;
	return ResourcePropertyResult::BufferSize(viewBytes ? viewBytes : (std::min)(available, maxWindow));
}

class ComputeBufferBindings {
public:
	ComputeBufferBindings(ID3D12Device *device, const DX12RecordingBufferSnapshots *recording, DX12CustomComputeSession &session)
		: device(device), recording(recording), session(session) {}

	bool Prepare(const std::wstring &name, ResolvedBinding &slot, bool fullWindow = false, bool staticData = false)
	{
		const bool null = !_wcsicmp(name.c_str(), L"null");
		DX12ComputeBufferSource source;
		if (!null && !ResolveComputeBufferSource(device, name, recording, session, source))
			return false;
		if (source.view.resource)
			source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
		return PrepareSource(null ? std::wstring{} : name, source, slot, fullWindow, staticData);
	}

	bool PrepareGameRoot(ID3D12GraphicsCommandList *list, DX12InheritedComputeView &game, const ComputeBinding &binding, ResolvedBinding &slot)
	{
		DX12BufferResourceSummary allocation;
		const auto address = game.rootAddress;
		auto resource = AcquireRootBuffer(device, address, allocation);
		if (!resource)
			return false;
		if (binding.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
				game.resource = resource;
			return PrepareRootView(list, binding, allocation, resource, slot);
		}

		constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		const UINT window = binding.constantWindow;
		if (address % alignment || !window)
			return false;
		const auto bytes = (std::min)(UINT64(window), allocation.resourceDesc.Width - allocation.resourceOffset);
		if (bytes % alignment == 0) {
			// The native binding already permits constant reads. Keep its complete read state intact.
			slot.cbv = {address, static_cast<UINT>(bytes)};
			slot.resource = resource;
			return true;
		}
		DX12ComputeBufferSource source;
		if (!GetBufferCopyState(list, allocation, source.state))
			return false;
		source.view = {resource, bytes, 0, DXGI_FORMAT_UNKNOWN, allocation.resourceOffset};
		return PrepareSource({}, source, slot, false, false);
	}

	bool CanCopy(const ComputeUses &working) const
	{
		return std::ranges::none_of(copies, [&](const auto &buffer) {
			const auto input = working.find(buffer.copy.view.resource.Get());
			return input != working.end() && input->second.write;
		});
	}

	void RecordCopies(ID3D12GraphicsCommandList *list) const
	{
		for (const auto &buffer : copies) {
			buffer.RecordCopy(list);
			Retain(list, session, buffer.copy.view.resource.Get());
			Retain(list, session, buffer.zero.Get());
		}
	}

	void AppendCopyRestores(std::vector<D3D12_RESOURCE_BARRIER> &after) const
	{
		// A closed list can be replayed with new game data.
		for (const auto &buffer : copies)
			if (buffer.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				after.push_back(Transition(buffer.buffer.Get(), buffer.state, D3D12_RESOURCE_STATE_COPY_DEST));
	}

	void WriteBackOutputs(ID3D12GraphicsCommandList *list) const
	{
		for (const auto &buffer : copies)
			if (buffer.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				buffer.WriteBack(list);
	}

	void AddCopyReads(DX12ComputeResourceSet &reads) const
	{
		for (const auto &buffer : copies)
			if (buffer.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				reads.Add(buffer.copy.view.resource.Get());
	}

private:
	bool PrepareRootView(ID3D12GraphicsCommandList *list, const ComputeBinding &binding,
		const DX12BufferResourceSummary &allocation, const ComPtr<ID3D12Resource> &resource, ResolvedBinding &slot)
	{
		const UINT stride = binding.raw ? sizeof(UINT) : binding.layout.stride;
		const bool write = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		const auto flags = allocation.resourceDesc.Flags;
		if ((!binding.structured && !binding.raw) || !stride || stride % sizeof(UINT) ||
			(write ? !(flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : (flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) ||
			(flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) ||
			(allocation.hasCurrentState && allocation.currentState == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE))
			return false;
		const UINT64 offset = allocation.resourceOffset;
		const UINT64 elements = (allocation.resourceDesc.Width - offset) / stride;
		if (!SetView(slot, binding, {DXGI_FORMAT_UNKNOWN, stride}, elements * stride))
			return false;
		if (offset % stride == 0 && (!binding.raw || offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0)) {
			slot.resource = resource;
			slot.firstElement = offset / stride;
			return true;
		}
		// FirstElement is measured in whole structures. Preserve the game's exact
		// byte origin on each replay when a table descriptor cannot express it.
		DX12ComputeBufferSource source;
		if (!GetBufferCopyState(list, allocation, source.state,
			write ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			return false;
		source.view = {resource, elements * stride, stride, slot.format, offset};
		DX12DispatchBuffer copy;
		if (!copy.PrepareViewCopy(device, std::move(source), write))
			return false;
		slot.resource = copy.buffer;
		copies.push_back(std::move(copy));
		return true;
	}

	bool PrepareSource(const std::wstring &name, const DX12ComputeBufferSource &source, ResolvedBinding &slot, bool fullWindow, bool staticData)
	{
		DX12DispatchBuffer constant;
		if (!constant.PrepareConstant(device, name, source, fullWindow, staticData))
			return false;
		slot.cbv = constant.descriptor;
		slot.resource = constant.buffer;
		slot.workingRead = slot.resource != nullptr;
		slot.initialState = constant.state;
		slot.readState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		if (constant.copy.view.resource)
			copies.push_back(std::move(constant));
		return true;
	}

	ID3D12Device *device;
	const DX12RecordingBufferSnapshots *recording;
	DX12CustomComputeSession &session;
	std::vector<DX12DispatchBuffer> copies;
};

static void BuildComputeBarriers(const ComputeUses &working, std::vector<D3D12_RESOURCE_BARRIER> &before,
	std::vector<D3D12_RESOURCE_BARRIER> &after)
{
	for (const auto &[resource, use] : working) {
		constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		const auto current = use.initialState;
		if (use.write && current == uav) {
			D3D12_RESOURCE_BARRIER order{};
			order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			order.UAV.pResource = resource;
			before.push_back(order);
		} else if (use.write) {
			before.push_back(Transition(resource, current, uav));
		} else if ((current & use.readState) != use.readState) {
			before.push_back(Transition(resource, current, use.readState));
			after.push_back(Transition(resource, use.readState, current));
		}
	}
}

static void PublishComputeWrites(const std::vector<ResolvedBinding> &resolved, DX12CustomComputeSession &session, bool unconditional)
{
	for (const auto &slot : resolved) {
		if (!slot.workingWrite)
			continue;
		if (slot.recordingBuffer) {
			slot.recordingBuffer->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			slot.recordingBuffer->unconditionalWrite = unconditional;
			session.writtenBuffers.insert_or_assign(slot.recordingName, slot.recordingBuffer);
		} else if (slot.recordingTexture) {
			slot.recordingTexture->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			session.writtenTextures.insert_or_assign(slot.recordingName, slot.recordingTexture);
		}
	}
}

bool DX12RunCustomCompute(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::DX12CustomShaderElementSpec &spec, const DX12DispatchSlotMap &resources,
	const std::array<UINT, 3> &groups, DX12CustomComputeSession &session, const float *localIniParams, UINT64 generation,
	const DX12NamedDispatchOffset *indirect)
{
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModCustomCompute) || !device || !commandList ||
		(!indirect && std::any_of(groups.begin(), groups.end(), [](UINT group) { return !group || group > 65535; })))
		return false;
	auto *list = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->pipelineState || !state->independentComputeAllowed || state->unknownIndirectRoots ||
		(list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
		DX12_LOG("DX12CustomCompute", "status=recording_state_unavailable,section=%S", spec.section.c_str());
		return false;
	}
	const auto reloadGeneration = generation ? generation : DX12ModGetReloadGenerationFast();
	const auto program = ProgramFor(device, spec, reloadGeneration);
	if (!program) {
		DX12_LOG("DX12CustomCompute", "status=pipeline_unavailable,section=%S", spec.section.c_str());
		return false;
	}

	std::unique_lock bindingLock(gDX12ComputeBindingMutex);
	if (reloadGeneration != DX12ModGetReloadGenerationFast())
		return false;
	std::vector<ResolvedBinding> resolved(program->bindings.size());
	ComputeUses working;
	DX12CapturedTextureReads capturedReads;
	const auto recording = CurrentRecordingSnapshots(state);
	std::optional<DX12GpuDispatchArguments> arguments;
	if (indirect) {
		const auto name = gResourceAliases.HasAny() ? gResourceAliases.Resolve(indirect->resource) : indirect->resource;
		DX12ComputeBufferSource source;
		if (!ResolveComputeBufferSource(device, name, recording.get(), session, source))
			return false;
		source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
		auto *storage = RecordingResources(list);
		arguments.emplace();
		if (!storage || !arguments->Prepare(device, std::move(source), indirect->byteOffset, storage->indirectArguments))
			return false;
		arguments->signature = DX12GetComputeDispatchSignature(device);
		if (!arguments->signature)
			return false;
	}
	ComputeBufferBindings buffers(device, recording.get(), session);
	DX12InheritedComputeViews gameViews;
	std::vector<std::pair<size_t, DX12InheritedComputeView>> inherited;
	bool parameters = false;
	for (size_t i = 0; i < program->bindings.size(); ++i) {
		const auto &binding = program->bindings[i];
		auto &slot = resolved[i];
		if (binding.parameters) {
			parameters = true;
			continue;
		}
		const auto named = resources.find({binding.type, binding.slot});
		if (named == resources.end()) {
			DX12InheritedComputeView game;
			game.layout = binding.layout;
			if (!gameViews.Resolve(device, *state, binding.type, binding.slot, binding.usedInlineWords, game, slot.resource))
				return false;
			if (game.rootAddress) {
				if (binding.layout.requiresCounter || !buffers.PrepareGameRoot(list, game, binding, slot))
					return false;
				game.view = slot.cbv;
			}
			inherited.emplace_back(i, game);
			continue;
		}
		const auto &reference = named->second;
		// Named Mod resources currently expose data-only UAVs.
		if (binding.layout.requiresCounter)
			return false;
		if (binding.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV && !_wcsicmp(reference.name.c_str(), L"null"))
			continue;
		const bool bound = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? buffers.Prepare(reference.name, slot) :
			binding.dimension == D3D_SRV_DIMENSION_BUFFER ?
			ResolveBuffer(device, list, binding, reference, session, recording.get(), slot) :
			ResolveTexture(device, list, *state, binding, reference, &session, reloadGeneration, capturedReads, slot);
		if (!bound) {
			DX12_LOG("DX12CustomCompute", "status=binding_unavailable,section=%S,kind=%u,slot=%u",
				spec.section.c_str(), static_cast<UINT>(binding.type), binding.slot);
			return false;
		}
		if (!AddComputeUse(working, slot))
			return false;
	}
	if (reloadGeneration != DX12ModGetReloadGenerationFast() || !buffers.CanCopy(working))
		return false;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	UINT increment = 0;
	ID3D12DescriptorHeap *heap = nullptr;
	DX12ComputeViewAccess fixed;
	const bool inheritsUav = std::ranges::any_of(inherited, [&](const auto &entry) {
		return program->bindings[entry.first].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	});
	if (!inherited.empty()) {
		for (const auto &[resource, use] : working)
			if (use.write)
				fixed.writes.Add(resource);
		if (inheritsUav) {
			buffers.AddCopyReads(fixed.reads);
			for (size_t i = 0; i < resolved.size(); ++i)
				if (program->bindings[i].type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV && resolved[i].resource)
					fixed.reads.Add(DX12WrapperRuntimeUtils::UnwrapResource(resolved[i].resource.Get()));
		}
		for (const auto &[index, game] : inherited) {
			if (program->bindings[index].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
				continue;
			const auto &slot = resolved[index];
			const UINT64 bytes = game.rootAddress && program->bindings[index].type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ?
				UINT64(slot.elements) * slot.stride : 1;
			if (fixed.writes.Overlaps(game.rootAddress ? game.rootAddress : game.view.BufferLocation, (std::max)(bytes, UINT64(game.view.SizeInBytes))))
				return false;
			if (game.rootAddress) {
				if (inheritsUav)
					fixed.reads.buffers.push_back({game.rootAddress, bytes});
				auto read = working.find(slot.resource.Get());
				if (read != working.end())
					read->second.readState |= program->bindings[index].type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ?
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			}
		}
		if (state->cbvSrvUavHeap)
			DX12RetainRecordedPipelineObject(list, state, state->cbvSrvUavHeap);
	}
	if (!resolved.empty()) {
		if (!DX12AllocateInheritedComputeTable(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
			static_cast<UINT>(resolved.size()), cpu, gpu, increment, heap))
			return false;
		DX12RetainRecordedPipelineObject(list, state, heap);
	}

	DX12ComputeSamplerTable samplers;
	if (!program->samplers.empty()) {
		if (!samplers.Prepare(device, *state, gameViews.Root(*state), program->samplers))
			return false;
		DX12RetainRecordedPipelineObject(list, state, samplers.heap);
		if (!samplers.live.empty())
			DX12RetainRecordedPipelineObject(list, state, state->samplerHeap);
	}
	bindingLock.unlock();
	DX12ModFlushDrawSrvReplacement(list);
	SavedComputeBindings saved(*state);
	DX12InternalReplayScope internalReplay;
	if (parameters && !PrepareParameters(device, list, session, localIniParams))
		return false;
	std::vector<DX12InheritedComputeView> liveViews, outputs;
	bool hasVolatileSrv = false;
	auto nextInherited = inherited.begin();
	for (size_t i = 0; i < program->bindings.size(); ++i) {
		const auto &slot = resolved[i];
		if (nextInherited != inherited.end() && nextInherited->first == i) {
			auto &game = nextInherited->second;
			game.destination = cpu;
			if (program->bindings[i].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
				if (game.rootAddress) {
					WriteComputeDescriptor(device, program->bindings[i], slot, cpu);
					if (game.resource != slot.resource)
						Retain(list, session, slot.resource.Get());
				}
				outputs.push_back(std::move(game));
				++nextInherited;
				cpu.ptr += increment;
				continue;
			}
			if (game.layout.dimension == D3D12_SRV_DIMENSION_UNKNOWN) {
				device->CreateConstantBufferView(game.view.BufferLocation ? &game.view : nullptr, cpu);
			} else if (game.rootAddress) {
				WriteComputeDescriptor(device, program->bindings[i], slot, cpu);
			} else {
				if (!DX12WriteInheritedSrv(device, game, fixed.writes, true))
					return false;
				if (game.volatileDescriptor) {
					hasVolatileSrv = true;
				} else {
					auto read = working.find(game.resource.Get());
					if (read != working.end())
						read->second.readState |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
					Retain(list, session, game.resource.Get());
				}
			}
			if (game.volatileDescriptor)
				liveViews.push_back(std::move(game));
			else if (inheritsUav)
				DX12AddInheritedRead(fixed.reads, game);
			++nextInherited;
		} else if (program->bindings[i].parameters)
			device->CreateShaderResourceView(session.parameters.Get(), nullptr, cpu);
		else
			WriteComputeDescriptor(device, program->bindings[i], slot, cpu);
		Retain(list, session, slot.resource.Get());
		cpu.ptr += increment;
	}
	// A volatile SRV can be rebound to a named constant buffer after Close.
	// Its recorded transition must permit both reads for every legal replay.
	if (hasVolatileSrv) {
		for (auto &[resource, use] : working)
			if (!use.write && !(use.readState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
				!(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
				use.readState |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	}
	std::vector<D3D12_RESOURCE_BARRIER> before;
	std::shared_ptr<DX12ConditionalComputeDispatch> conditional;
	if (!DX12RecordInheritedComputeViews(list, device, std::move(liveViews), std::move(outputs),
		std::move(samplers.live), std::move(fixed), before, groups, conditional))
		return false;
	if (arguments) {
		Retain(list, session, arguments->signature.Get());
		Retain(list, session, arguments->buffer.Get());
		Retain(list, session, arguments->copy.view.resource.Get());
		arguments->Record(list);
	}
	auto after = before;
	capturedReads.Append(before, after);
	buffers.RecordCopies(list);
	BuildComputeBarriers(working, before, after);
	buffers.AppendCopyRestores(after);
	if (!before.empty())
		list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
	ID3D12DescriptorHeap *heaps[]{heap, samplers.heap};
	if (heap || samplers.heap)
		list->SetDescriptorHeaps(heap && samplers.heap ? 2 : 1, heap ? heaps : heaps + 1);
	list->SetComputeRootSignature(DX12WrapperRuntimeUtils::UnwrapRootSignature(program->root.Get()));
	list->SetPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(program->pipeline.Get()));
	if (heap)
		list->SetComputeRootDescriptorTable(0, gpu);
	if (samplers.heap)
		list->SetComputeRootDescriptorTable(heap ? 1 : 0, samplers.gpu);
	const bool tracing = DX12Mcp::Tracing.load(std::memory_order_relaxed);
	if (tracing) {
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list,
			DX12WrapperRuntimeUtils::UnwrapPipelineState(program->pipeline.Get()));
		if (!arguments)
			DX12Mcp::Record(DX12Mcp::Operation::Dispatch, list, nullptr, nullptr, 0, 0, 0,
				groups[0], groups[1], groups[2]);
	}
	DX12IssueCustomDispatch(list, groups, conditional, arguments ? &*arguments : nullptr);
	if (arguments)
		arguments->Restore(list);
	if (!after.empty())
		list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
	buffers.WriteBackOutputs(list);
	saved.Restore(list);
	PublishComputeWrites(resolved, session, !arguments && !conditional);
	if (tracing)
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list, state->BoundPipeline());
	Retain(list, session, program->root.Get());
	Retain(list, session, program->pipeline.Get());
	DX12_PROF_COUNT("CustomComputeDispatch");
	return true;
}

bool DX12DispatchWithResourceBindings(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12DispatchSlotMap &resources, DX12CustomComputeSession &session, UINT64 generation,
	const std::array<UINT, 3> &groups, const DX12DispatchIssuer &issue)
{
	list = FindBufferCopyList(list);
	if (!device || !list)
		return false;
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	DX12ComputeDescriptorTables tables;
	if (!state || !tables.Prepare(device, *state, resources, generation))
		return false;
	std::unique_lock bindingLock(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	const auto recording = CurrentRecordingSnapshots(state);
	std::vector<ResolvedBinding> resolved(tables.patches.size() + tables.roots.size());
	std::vector<ComputeBinding> views(tables.patches.size());
	DX12CapturedTextureReads capturedReads;
	ComputeUses working;
	ComputeBufferBindings buffers(device, recording.get(), session);
	DX12IndirectConstantDispatch indirect;
	for (auto &patch : tables.inlineConstants) {
		const auto &name = resources.at({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, patch.slot}).name;
		if (!_wcsicmp(name.c_str(), L"null"))
			continue;
		DX12ComputeBufferSource source;
		if (!ResolveComputeBufferSource(device, name, recording.get(), session, source))
			return false;
		const UINT count = static_cast<UINT>(patch.replacement.size());
		if (source.residentUpload || source.view.immutableUpload) {
			if (!DX12ReadDispatchInlineConstants(device, name, source, patch.replacement.data(), count))
				return false;
		} else {
			source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
			if (!indirect.Add(patch.root, count, std::move(source)))
				return false;
			patch.replacement.clear();
		}
	}
	for (size_t i = 0; i < tables.patches.size(); ++i) {
		auto &patch = tables.patches[i];
		const auto &original = patch.original;
		const bool write = patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		const auto &reference = resources.at({patch.type, patch.slot});
		if (patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			if (!buffers.Prepare(reference.name, resolved[i], patch.fullConstantWindow, patch.staticData) || !AddComputeUse(working, resolved[i]))
				return false;
			continue;
		}
		const auto &target = reference.name;
		if (!_wcsicmp(target.c_str(), L"null"))
			continue;
		const auto dimension = write ? static_cast<D3D_SRV_DIMENSION>(original.uav.ViewDimension) : static_cast<D3D_SRV_DIMENSION>(original.srv.ViewDimension);
		const bool buffer = dimension == D3D_SRV_DIMENSION_BUFFER;
		const UINT stride = !buffer ? 0 : write ? original.uav.Buffer.StructureByteStride : original.srv.Buffer.StructureByteStride;
		const bool raw = buffer && (write ? (original.uav.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) :
			(original.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW));
		const auto format = write ? original.uav.Format : original.srv.Format;
		auto &binding = views[i];
		binding = {patch.type, patch.slot, false, stride != 0, dimension, raw};
		auto &slot = resolved[i];
		if (buffer) {
			if ((write && original.counterResource) || !ResolveBuffer(device, list, binding, reference, session, recording.get(), slot) ||
				(stride && slot.stride != stride) || slot.format != format)
				return false;
		} else {
			if (!ResolveTexture(device, list, *state, binding, reference, &session, generation, capturedReads, slot))
				return false;
			if (!CompatibleCallerTextureFormat(slot.format, format, write))
				return false;
		}
		if (!AddComputeUse(working, slot))
			return false;
	}
	for (size_t i = 0; i < tables.roots.size(); ++i) {
		auto &root = tables.roots[i];
		auto &slot = resolved[tables.patches.size() + i];
		if (root.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			if (!buffers.Prepare(resources.at({root.type, root.slot}).name, slot, true, root.staticData) || !AddComputeUse(working, slot))
				return false;
			root.replacement = slot.cbv.BufferLocation;
			continue;
		}
		const ComputeBinding binding{root.type, root.slot, false, false, D3D_SRV_DIMENSION_BUFFER, true};
		DX12BufferResourceSummary original;
		if (!DX12ResolveBufferResourceByGpuVa(root.original, 1, &original))
			return false;
		const UINT64 originalWindow = RootBufferRemainingBytes(original);
		if (!originalWindow || !ResolveBuffer(device, list, binding, resources.at({root.type, root.slot}), session, recording.get(), slot) ||
			!CoversRawRootWindow(UINT64(slot.elements) * sizeof(UINT), originalWindow) || !AddComputeUse(working, slot))
			return false;
		root.replacement = slot.resource->GetGPUVirtualAddress() + slot.firstElement * 4;
	}
	if (!indirect.inputs.empty()) {
		auto *storage = RecordingResources(list);
		auto *root = DX12WrapperRuntimeUtils::UnwrapRootSignature(state->computeRootSignature);
		if (!storage || !indirect.Prepare(device, root, groups, storage->indirectArguments))
			return false;
	}
	bindingLock.unlock();
	if (!buffers.CanCopy(working) || !tables.CopyTables(device, list))
		return false;
	DX12InternalReplayScope replay;
	if (indirect.signature) {
		// Copies finish and sources regain their initial states before any UAV
		// work. The shader may therefore write the same source in this dispatch.
		for (const auto &input : indirect.inputs)
			DX12RetainRecordedPipelineObject(list, state, input.source.view.resource.Get());
		DX12RetainRecordedPipelineObject(list, state, indirect.arguments.Get());
		DX12RetainRecordedPipelineObject(list, state, indirect.upload.Get());
		DX12RetainRecordedPipelineObject(list, state, indirect.signature.Get());
		DX12RetainRecordedPipelineObject(list, state, state->computeRootSignature);
		indirect.RecordArguments(list);
	}
	buffers.RecordCopies(list);
	std::vector<D3D12_RESOURCE_BARRIER> before, after;
	capturedReads.Append(before, after);
	BuildComputeBarriers(working, before, after);
	buffers.AppendCopyRestores(after);
	if (!before.empty())
		list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
	for (size_t i = 0; i < tables.patches.size(); ++i) {
		const auto &patch = tables.patches[i];
		const auto cpu = tables.Cpu(patch.offset);
		if (patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			device->CreateConstantBufferView(resolved[i].resource ? &resolved[i].cbv : nullptr, cpu);
		} else if (resolved[i].resource) {
			WriteComputeDescriptor(device, views[i], resolved[i], cpu);
		} else if (patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
			device->CreateShaderResourceView(nullptr, &patch.original.srv, cpu);
		} else {
			auto nullView = patch.original.uav;
			if (nullView.ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
				nullView.Buffer.CounterOffsetInBytes = 0;
			device->CreateUnorderedAccessView(nullptr, nullptr, &nullView, cpu);
		}
	}
	for (const auto &slot : resolved)
		Retain(list, session, slot.resource.Get());
	tables.Bind(list, *state);
	issue(indirect.signature.Get(), indirect.arguments.Get());
	if (indirect.signature)
		indirect.RestoreScratch(list);
	if (!after.empty())
		list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
	tables.Restore(list, *state);
	PublishComputeWrites(resolved, session, false);
	return true;
}

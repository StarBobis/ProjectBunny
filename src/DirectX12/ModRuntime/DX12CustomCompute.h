#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "ResourcePropertyResult.h"
#include "DrawCallParameters.h"
#include "IniBufferRegion.h"
#include <unordered_set>

class DX12BufferResourceSummary;
class DX12SimulateContext;
bool DX12GetBufferSnapshotReadState(ID3D12GraphicsCommandList *list,
	const DX12BufferResourceSummary &source, D3D12_RESOURCE_STATES &sourceState);

namespace Bunny {
class CommandListAction;
class CommandListTarget;
class DX12CustomShaderElementSpec;
class ResourceCopyAdmission;
enum class CommandListShaderStage;
}

namespace migoto { struct UavClearValues; }

class DX12DescriptorSummary;
struct DX12TextureView;
class DX12CustomComputeSession;
struct DX12GpuDrawGate;
namespace DX12IndirectCommand { struct Draw; }

// Keep the requested buffer layout and the resolved name. Texture SRVs also
// own their selected physical view until their descriptor has been recorded.
struct DX12ComputeBufferSnapshot
{
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	UINT64 byteWidth = 0;
	UINT stride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT64 resourceOffset = 0;
	bool immutableUpload = false;
	D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	Microsoft::WRL::ComPtr<IUnknown> gpuSlot;
	UINT structureStride = 0;
	UINT sourceStride = 0;
	bool ownsCopy = false;
	bool writableRegionRef = false;
	bool rawView = false;
	std::optional<uint32_t> matchFormat;
	std::shared_ptr<const std::vector<unsigned char>> immutableCpuBytes;
};

bool DX12CanReadImmutableBufferBytes(const DX12ComputeBufferSnapshot &view);
bool DX12ReadImmutableBufferBytes(const DX12ComputeBufferSnapshot &view, UINT64 offset, UINT bytes, void *destination);

struct DX12ComputeResourceRef {
	std::wstring view, name;
	std::shared_ptr<const DX12TextureView> texture;
	std::optional<DX12ComputeBufferSnapshot> directRegion;
	bool rawView = false;
	static DX12ComputeResourceRef Capture(const std::wstring &value);
	static std::optional<DX12ComputeResourceRef> CaptureSlot(D3D12_DESCRIPTOR_RANGE_TYPE type, const std::wstring &value,
		ID3D12Device *device, ID3D12GraphicsCommandList *list, const DX12CustomComputeSession *session, bool unlessNull);
};
using DX12DispatchSlotMap = std::map<std::pair<D3D12_DESCRIPTOR_RANGE_TYPE, UINT>, DX12ComputeResourceRef>;

// Serializes preparation of mutable compute views with config publication.
// GPU execution and the application's dispatch callback run outside it.
extern std::mutex gDX12ComputeBindingMutex;

// An empty snapshot represents a null source. nullopt marks a non-usable binding.
std::optional<DX12ComputeBufferSnapshot> DX12CaptureGameIaBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, UINT64 generation, const Bunny::CommandListAction &action);
// Scoped to one named PreSkin invocation. Only an actual write in that
// invocation can make its output eligible for IA redirection.
struct DX12PreSkinComputeInvocation
{
	std::wstring paletteName, outputName;
	DX12ComputeBufferSnapshot palette, output;
	// Optional direct-to-resized-output target provided by ExecuteNativePreSkinCommandList
	// so ResolveRecordingBuffer can write directly into the cached resizedVertex UAV buffer
	// instead of allocating a temporary recording buffer and emitting a full-mesh CopyBufferRegion.
	ID3D12Device *directOutputDevice = nullptr;
	ID3D12Resource *directOutputOriginal = nullptr;
	UINT64 directOutputOriginalByteWidth = 0;
	Microsoft::WRL::ComPtr<ID3D12Resource> directOutputResource;
	UINT64 directOutputByteWidth = 0;
	UINT directOutputStride = 0;
};

struct DX12DirectPreSkinSlotDesc
{
	D3D12_DESCRIPTOR_RANGE_TYPE type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	UINT slot = 0;
	std::wstring resourceName;
	std::wstring viewName;
	bool rawView = false;
};

struct DX12DirectPreSkinCommandDesc
{
	const Bunny::DX12CustomShaderElementSpec *spec = nullptr;
	std::array<UINT, 3> groups{0, 0, 0};
	std::vector<DX12DirectPreSkinSlotDesc> slots;
};

bool DX12TryRunDirectPreSkinCompute(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	const DX12DirectPreSkinCommandDesc &desc,
	UINT64 generation,
	DX12PreSkinComputeInvocation &invocation);

void DX12ReleaseTlsDirectPreSkinBufferResource();

struct DX12RecordingComputeBuffer
{
	DX12ComputeBufferSnapshot view;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
	bool unconditionalWrite = false;
	bool publishToLaterDraws = false;
};

struct DX12RecordingComputeTexture;

class DX12CustomComputeSession
{
public:
	DX12PreSkinComputeInvocation *preSkin = nullptr;
	Microsoft::WRL::ComPtr<ID3D12Resource> parameters;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> clearCpuHeap;
	std::unordered_set<IUnknown *> retained;
	std::map<std::wstring, DX12ComputeBufferSnapshot> snapshots;
	std::map<std::wstring, std::shared_ptr<DX12RecordingComputeBuffer>> writtenBuffers;
	std::map<std::wstring, std::shared_ptr<DX12RecordingComputeTexture>> writtenTextures;
	std::vector<float> parameterValues;
	UINT parametersWidth = 0;
	bool parametersWritten = false;
};

struct DX12NamedDispatchOffset {
	const std::wstring &resource;
	UINT byteOffset;
	std::optional<DX12ComputeBufferSnapshot> explicitBuffer = std::nullopt;
};

bool DX12RunCustomCompute(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::DX12CustomShaderElementSpec &spec, const DX12DispatchSlotMap &resources,
	const std::array<UINT, 3> &groups, DX12CustomComputeSession &session, const float *localIniParams, UINT64 generation = 0,
	const DX12NamedDispatchOffset *indirect = nullptr);

// A null signature selects the original direct call. A non-null signature and
// argument buffer issue the same groups with GPU-sourced root constants.
using DX12DispatchIssuer = std::function<void(ID3D12CommandSignature *, ID3D12Resource *)>;
bool DX12DispatchWithResourceBindings(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12DispatchSlotMap &resources, DX12CustomComputeSession &session, UINT64 generation,
	const std::array<UINT, 3> &groups, const DX12DispatchIssuer &issue);

bool DX12ClearNamedComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list, const std::wstring &name,
	const migoto::UavClearValues &values, DX12CustomComputeSession &session, UINT64 generation,
	const migoto::BufferRegion *region = nullptr);

void DX12ClearPersistentCopyBuffers();
void DX12NoteCopyBufferStateOnList(ID3D12GraphicsCommandList *commandList, ID3D12Resource *resource,
	D3D12_RESOURCE_STATES state);

bool DX12PrepareComputeUavCopy(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	UINT slot, const std::wstring &source, DX12CustomComputeSession &session,
	DX12ComputeBufferSnapshot &outSnapshot, bool copyDesc = false, bool rawView = false);

bool DX12CopyCustomComputeSlot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const DX12ComputeResourceRef &slotRef,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission = nullptr,
	bool recording = false, bool copyDesc = false);

bool DX12CopyCustomComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const std::wstring &source, DX12CustomComputeSession &session,
	Bunny::ResourceCopyAdmission *admission = nullptr, const migoto::BufferRegion *region = nullptr, bool recording = false,
	bool copyDesc = false);

bool DX12CopyCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission = nullptr,
	const migoto::BufferRegion *region = nullptr, ID3D12Resource *boundAllocation = nullptr, bool copyDesc = false,
	D3D12_RESOURCE_STATES boundState = D3D12_RESOURCE_STATE_GENERIC_READ);
bool DX12CopyCustomComputeIndexRegion(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_INDEX_BUFFER_VIEW &view, const migoto::BufferRegion &region,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, ID3D12Resource *boundAllocation = nullptr,
	bool copyDesc = false, D3D12_RESOURCE_STATES boundState = D3D12_RESOURCE_STATE_GENERIC_READ);
bool DX12CopyCustomComputeIndexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_INDEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission = nullptr,
	ID3D12Resource *boundAllocation = nullptr, bool copyDesc = false,
	D3D12_RESOURCE_STATES boundState = D3D12_RESOURCE_STATE_GENERIC_READ);
bool DX12CopyBoundShaderSlotBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const Bunny::CommandListTarget &sourceTarget,
	const DX12DispatchSlotMap *computeResources, DX12CustomComputeSession &session,
	Bunny::ResourceCopyAdmission *admission = nullptr, const migoto::BufferRegion *region = nullptr,
	bool recording = false, bool copyDesc = false);
bool DX12CaptureBoundSlotBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListTarget &sourceTarget, const DX12DispatchSlotMap *computeResources,
	DX12CustomComputeSession &session, DX12ComputeBufferSnapshot &outSnapshot);
bool DX12ResolveBufferRegionRef(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &sourceName, const Bunny::CommandListTarget &sourceTarget, const migoto::BufferRegion &region,
	bool requireCbvAlignment, bool rawView, DX12CustomComputeSession &session,
	DX12ComputeBufferSnapshot &outSnapshot, const D3D12_VERTEX_BUFFER_VIEW *vbView = nullptr,
	const D3D12_INDEX_BUFFER_VIEW *ibView = nullptr, ID3D12Resource *boundAllocation = nullptr,
	D3D12_RESOURCE_STATES boundState = D3D12_RESOURCE_STATE_GENERIC_READ,
	const DX12DispatchSlotMap *computeResources = nullptr);
bool DX12ResolveBufferFullRef(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &sourceName, const Bunny::CommandListTarget &sourceTarget,
	bool requireCbvAlignment, bool rawView, DX12CustomComputeSession &session,
	DX12ComputeBufferSnapshot &outSnapshot, const D3D12_VERTEX_BUFFER_VIEW *vbView = nullptr,
	const D3D12_INDEX_BUFFER_VIEW *ibView = nullptr, ID3D12Resource *boundAllocation = nullptr,
	D3D12_RESOURCE_STATES boundState = D3D12_RESOURCE_STATE_GENERIC_READ,
	const DX12DispatchSlotMap *computeResources = nullptr);
bool DX12StoreBufferRegionRef(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const DX12ComputeBufferSnapshot &snapshot,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission = nullptr);
bool DX12SampleCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission = nullptr, bool reuse = false);
bool DX12CaptureCustomComputeIndices(ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, UINT firstIndex, UINT indexCount,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, bool typed = false, bool reuse = false);
void DX12InvalidateRecordingIaSamples(DX12SimulateContext &state, ID3D12Resource *resource = nullptr);
void DX12InvalidateRecordingIaSamplesForBarriers(DX12SimulateContext &state, UINT count,
	const D3D12_RESOURCE_BARRIER *barriers);
DX12GpuDrawGate DX12CaptureGpuDrawGate(ID3D12GraphicsCommandList *commandList,
	DX12CustomComputeSession &session, const std::wstring &name);
bool DX12CopyCustomComputeNativePalette(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, bool recording = false, bool previousFrame = false,
	Bunny::ResourceCopyAdmission *admission = nullptr, bool peer = false);

bool DX12CopyCustomComputeConstantBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, Bunny::CommandListShaderStage stage, UINT slot,
	DX12CustomComputeSession &session, bool recording = false, Bunny::ResourceCopyAdmission *admission = nullptr,
	const migoto::BufferRegion *region = nullptr, bool copyDesc = false);

void DX12ForgetRecordingBufferSnapshot(
	ID3D12GraphicsCommandList *commandList, const std::wstring &name, bool normalized = false);
bool DX12NamedBufferReferenceExists(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const std::wstring &name, const DX12CustomComputeSession *session, bool *nullSource = nullptr);
bool DX12HasInputBufferSnapshot(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session);
bool DX12TryGetInputBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session, DX12ComputeBufferSnapshot &outSnapshot,
	bool *nullMasked = nullptr);
UINT64 DX12CustomComputeBufferSnapshotSize(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session);
float DX12ViewProperty(ID3D12Resource *resource, DXGI_FORMAT format, migoto::ResourceProperty property, UINT structureStride = 0);
uint32_t DX12InferD3D11BindFlags(ID3D12Resource *resource, uint32_t extraFlags = 0);
float DX12BoundCbvOrUavProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage,
	UINT slot, migoto::ResourceProperty property, migoto::BoundView kind, const DX12DispatchSlotMap &assignments,
	const DX12CustomComputeSession *session = nullptr);
float DX12BoundSrvProperty(ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage, UINT slot, migoto::ResourceProperty property);
float DX12BoundSrvPropertyWithState(const DX12SimulateContext *state, ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage, UINT slot, migoto::ResourceProperty property);
float DX12NativeTexture2DSrvSummaryProperty(const DX12DescriptorSummary &summary, migoto::ResourceProperty property);
bool DX12ResolveBoundGraphicsSrvTableSlot(ID3D12GraphicsCommandList *list, const DX12SimulateContext *state,
	Bunny::CommandListShaderStage stage, UINT slot, UINT *outRootParam, UINT *outDescriptorOffset);
float DX12AssignedComputeSrvProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12ComputeResourceRef &reference, migoto::ResourceProperty property, UINT callerSlot = UINT_MAX);
struct DX12ThisTargetInfo
{
	ID3D12Resource *resource = nullptr;
	DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
	UINT structureStride = 0;
	UINT64 bufferOffset = 0;
	UINT64 bufferBytes = 0;
	bool hasBufferOffset = false;
	uint32_t extraBindFlags = 0;
	uint32_t huntHash = 0;
	const DX12DescriptorSummary *descriptorSummary = nullptr;
	D3D12_RESOURCE_STATES fallbackState = D3D12_RESOURCE_STATE_COMMON;
	bool hasFallbackState = false;
};

float DX12ReadBoundRtDimension(ID3D12GraphicsCommandList *list, ID3D12Resource *overrideRt0, bool hasOverrideRt0, bool height);
float DX12EvaluateTargetPoolIndex(const void *, std::wstring_view targetName, std::wstring_view iniNamespace);
float DX12EvaluateTargetTextureFilter(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace,
	const DrawCallParameters &call, bool candidateOnly, const DX12ThisTargetInfo *thisTarget = nullptr);
float DX12EvaluateOutputProperty(ID3D12GraphicsCommandList *list, std::wstring_view targetName, migoto::ResourceProperty property,
	const DX12ThisTargetInfo *thisTarget = nullptr);
float DX12EvaluateTargetIdentity(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace, const DX12ThisTargetInfo *thisTarget = nullptr);
float DX12EvaluateBufferRegionOrSpatialHash(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace,
	const migoto::BufferHashQuery &query, const DrawCallParameters *call, const DX12ThisTargetInfo *thisTarget = nullptr);
float DX12EvaluateHammingDistanceForTexture(ID3D12Device *device, ID3D12Resource *texture,
	DXGI_FORMAT srvFormat, D3D12_RESOURCE_STATES fallbackState, bool hasFallbackState,
	std::wstring_view iniNamespace, std::wstring_view argName,
	UINT mostDetailedMip = 0, UINT mipLevels = UINT_MAX);
float DX12EvaluateHammingDistance(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace, std::wstring_view argName,
	const DX12ThisTargetInfo *thisTarget = nullptr);

bool DX12NamedResourceDeclared(const void *, const std::wstring &name, std::wstring_view iniNamespace, bool matchFormatOnly);
bool DX12CpuResourceMatchFormatDeclared(const void *, const std::wstring &name, std::wstring_view iniNamespace, bool matchFormatOnly);
std::optional<float> DX12CpuResourceMatchFormat(const void *, const std::wstring &name, std::wstring_view iniNamespace, migoto::ResourceProperty property);
uint32_t DX12NamedMatchFormat(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name);
std::optional<float> DX12ReadNamedResourceProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name, std::wstring_view iniNamespace, migoto::ResourceProperty property);
DX12RecordingComputeBuffer *DX12FindWrittenComputeBuffer(
	const DX12CustomComputeSession *session, const std::wstring &name);
DX12RecordingComputeBuffer *DX12FindComputeVertexBuffer(ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name);
std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDraw(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session, const std::wstring &source,
	UINT byteOffset, bool indexed, std::optional<UINT> maxCount = std::nullopt);
std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDrawFromSnapshot(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session, const DX12ComputeBufferSnapshot &sourceSnapshot,
	UINT byteOffset, bool indexed, std::optional<UINT> maxCount = std::nullopt);
std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDispatch(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session, const std::wstring &source,
	UINT byteOffset);
std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDispatchFromSnapshot(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session, const DX12ComputeBufferSnapshot &sourceSnapshot,
	UINT byteOffset);
std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureDrawAuto(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session,
	D3D12_GPU_VIRTUAL_ADDRESS vb0Va, UINT vb0Size, UINT vb0Stride);
bool DX12ResolveIndirectSourceSlot(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	const Bunny::CommandListTarget &target, const DX12ThisTargetInfo *thisInfo,
	DX12ComputeBufferSnapshot &outSnapshot);
bool DX12ExecuteCallerDispatchIndirect(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12CustomComputeSession &session, const DX12DispatchSlotMap *callerResources, UINT64 generation,
	const std::wstring &namedResource, const DX12ComputeBufferSnapshot *explicitSource, UINT byteOffset);

class DX12RecordingComputeResources;
void DX12FinishRecordingComputeResources(ID3D12GraphicsCommandList *list, DX12RecordingComputeResources &recording);

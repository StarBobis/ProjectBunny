#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>

class DX12BufferResourceSummary;
bool DX12GetBufferSnapshotReadState(ID3D12GraphicsCommandList *list,
	const DX12BufferResourceSummary &source, D3D12_RESOURCE_STATES &sourceState);

namespace Bunny {
class DX12CustomShaderElementSpec;
enum class CommandListShaderStage;
}

using DX12ComputeResources = std::map<std::pair<D3D12_DESCRIPTOR_RANGE_TYPE, UINT>, std::wstring>;

struct DX12ComputeBufferSnapshot
{
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	UINT64 byteWidth = 0;
	UINT stride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT64 resourceOffset = 0;
	bool immutableUpload = false;
};

struct DX12RecordingComputeBuffer
{
	DX12ComputeBufferSnapshot view;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct DX12RecordingComputeTexture;

class DX12CustomComputeSession
{
public:
	Microsoft::WRL::ComPtr<ID3D12Resource> parameters;
	std::unordered_set<IUnknown *> retained;
	std::map<std::wstring, DX12ComputeBufferSnapshot> snapshots;
	std::map<std::wstring, std::shared_ptr<DX12RecordingComputeBuffer>> writtenBuffers;
	std::map<std::wstring, std::shared_ptr<DX12RecordingComputeTexture>> writtenTextures;
	std::array<float, 2048> parameterValues{};
	bool parametersWritten = false;
};

bool DX12RunCustomCompute(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::DX12CustomShaderElementSpec &spec, const DX12ComputeResources &resources,
	const std::array<UINT, 3> &groups, DX12CustomComputeSession &session, const float *localIniParams);

bool DX12CopyCustomComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const std::wstring &source, DX12CustomComputeSession &session);

bool DX12CopyCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session);
bool DX12SampleCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session);
bool DX12CopyCustomComputeNativePalette(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, bool recording = false);

bool DX12CopyCustomComputeConstantBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, Bunny::CommandListShaderStage stage, UINT slot,
	DX12CustomComputeSession &session, bool recording = false);

void DX12ForgetRecordingBufferSnapshot(
	ID3D12GraphicsCommandList *commandList, const std::wstring &name, bool normalized = false);
UINT64 DX12CustomComputeBufferSnapshotSize(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session);
DX12RecordingComputeBuffer *DX12FindWrittenComputeBuffer(
	const DX12CustomComputeSession *session, const std::wstring &name);
class DX12RecordingComputeResources;
void DX12FinishRecordingComputeResources(ID3D12GraphicsCommandList *list, DX12RecordingComputeResources &recording);

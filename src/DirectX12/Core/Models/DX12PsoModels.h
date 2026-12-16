#pragma once

// Pipeline state, root signature, and descriptor summary data models.
// Split out of Core/DX12CoreModels.h; include that umbrella header from existing code.
#include "../DX12Platform.h"
#include "DX12PipelineLifetime.h"
#include "../../../common/GraphicsShaderStages.h"

class DX12PsoInputElementInfo
{
public:
	std::string semanticName;
	UINT semanticIndex = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT inputSlot = 0;
	UINT alignedByteOffset = 0;
	bool appendAlignedElement = false;
	UINT resolvedByteOffset = 0;
	D3D12_INPUT_CLASSIFICATION inputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
	UINT instanceDataStepRate = 0;
};

class DX12PsoInputLayoutInfo
{
public:
	UINT64 psoIndex = 0;
	std::vector<DX12PsoInputElementInfo> elements;
};

struct DX12ShaderIdentity {
	UINT64 hash = 0;
	std::string model;
};

struct DX12TessellationAndGeometryShaders {
	DX12ShaderIdentity hull;
	DX12ShaderIdentity domain;
	DX12ShaderIdentity geometry;
};

class DX12PsoShaderInfo
{
public:
	UINT64 psoIndex = 0;
	bool hasVS = false;
	bool hasPS = false;
	bool hasCS = false;
	UINT64 vs = 0;
	UINT64 ps = 0;
	UINT64 cs = 0;
	std::string vsModel;
	std::string psModel;
	std::string csModel;
	std::shared_ptr<const DX12TessellationAndGeometryShaders> extraGraphics;

	template<class Visit>
	void VisitGraphicsStages(Visit &&visit) const
	{
		using Stage = migoto::GraphicsShaderStage;
		const auto *extra = extraGraphics.get();
		migoto::VisitDrawShaderHashes(vs, extra ? extra->hull.hash : 0, extra ? extra->domain.hash : 0,
			extra ? extra->geometry.hash : 0, ps, [&](Stage stage, UINT64 hash) {
				switch (stage) {
				case Stage::Vertex: if (hasVS) visit(stage, "vs", hash, vsModel); break;
				case Stage::Hull: visit(stage, "hs", hash, extra->hull.model); break;
				case Stage::Domain: visit(stage, "ds", hash, extra->domain.model); break;
				case Stage::Geometry: visit(stage, "gs", hash, extra->geometry.model); break;
				case Stage::Pixel: if (hasPS) visit(stage, "ps", hash, psModel); break;
				}
			});
	}

	template<class Visit>
	void VisitGraphics(Visit &&visit) const
	{
		VisitGraphicsStages([&](migoto::GraphicsShaderStage, const char *name, UINT64 hash, const std::string &model) {
			visit(name, hash, model);
		});
	}
};

using DX12PsoShaderSummary = DX12PsoShaderInfo;

class DX12RootDescriptorRangeSummary
{
public:
	UINT rootParameterIndex = 0;
	UINT rangeIndex = 0;
	UINT rangeType = 0;
	UINT numDescriptors = 0;
	UINT baseShaderRegister = 0;
	UINT registerSpace = 0;
	UINT flags = 0;
	UINT effectiveOffset = 0;
	UINT shaderVisibility = 0;
};

class DX12RootParameterSummary
{
public:
	UINT rootParameterIndex = 0;
	UINT parameterType = 0;
	UINT shaderVisibility = 0;
	UINT shaderRegister = 0;
	UINT registerSpace = 0;
	std::vector<DX12RootDescriptorRangeSummary> ranges;
	UINT descriptorFlags = 0;
	UINT num32BitValues = 0;
};

class DX12RootSignatureSummary
{
public:
	ID3D12RootSignature *rootSignature = nullptr;
	UINT64 hash = 0;
	SIZE_T size = 0;
	UINT nodeMask = 0;
	UINT version = 0; // Serialized D3D root signature format.
	UINT64 registrationGeneration = 0;
	UINT flags = 0;
	bool parsed = false;
	std::vector<DX12RootParameterSummary> parameters;
	std::shared_ptr<const std::vector<D3D12_STATIC_SAMPLER_DESC1>> staticSamplers;
};

class DescriptorKind
{
public:
	static constexpr std::string_view CBV = "CBV";
	static constexpr std::string_view SRV = "SRV";
	static constexpr std::string_view UAV = "UAV";
	static constexpr std::string_view RTV = "RTV";
	static constexpr std::string_view DSV = "DSV";
	static constexpr std::string_view Sampler = "Sampler";
	static constexpr UINT CBV_ID = 1;
	static constexpr UINT SRV_ID = 2;
	static constexpr UINT UAV_ID = 3;
	static constexpr UINT RTV_ID = 4;
	static constexpr UINT DSV_ID = 5;
	static constexpr UINT Sampler_ID = 6;
	static constexpr std::string_view CONSTANT_BUFFER_VIEW = "CONSTANT_BUFFER_VIEW";
	static constexpr std::string_view SHADER_RESOURCE_VIEW = "SHADER_RESOURCE_VIEW";
	static constexpr std::string_view UNORDERED_ACCESS_VIEW = "UNORDERED_ACCESS_VIEW";
	static constexpr std::string_view RENDER_TARGET_VIEW = "RENDER_TARGET_VIEW";
	static constexpr std::string_view DEPTH_STENCIL_VIEW = "DEPTH_STENCIL_VIEW";
};

class IaBufferRole
{
public:
	static constexpr std::string_view IB = "IB";
	static constexpr std::string_view VB = "VB";
};

class DX12DescriptorSummary
{
public:
	std::string kind;
	SIZE_T cpuHandle = 0;
	ID3D12Resource *resource = nullptr;
	UINT64 viewResourceGeneration = 0;
	ID3D12Resource *counterResource = nullptr;
	D3D12_RESOURCE_DESC resourceDesc = {};
	bool hasResourceDesc = false;
	UINT resourceHeapType = 0;
	bool hasResourceHeapType = false;
	UINT64 gpuVirtualAddress = 0;
	UINT64 resourceOffset = 0;
	UINT64 viewSize = 0;
	// Hunt/override content hash cached at descriptor write time; 0 = not
	// cached (the draw path recomputes).
	uint32_t huntHash = 0;
	UINT currentState = 0;
	bool hasCurrentState = false;
	bool stateTrackedByBarrier = false;
	bool hasDesc = false;
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	bool hasSrvDesc = false;
	UINT viewFormat = 0;
	UINT viewDimension = 0;
	UINT cbvSize = 0;
	UINT64 firstElement = 0;
	UINT numElements = 0;
	UINT structureByteStride = 0;
	bool bufferViewRaw = false;
	UINT64 bufferViewOffset = 0;
	UINT64 bufferViewBytes = 0;
};

class DX12DescriptorHeapSummary
{
public:
	ID3D12DescriptorHeap *heap = nullptr;
	UINT type = 0;
	UINT numDescriptors = 0;
	UINT flags = 0;
	UINT nodeMask = 0;
	SIZE_T cpuStart = 0;
	UINT64 gpuStart = 0;
	UINT increment = 0;
	UINT64 version = 0;
};

class DX12PsoRootSummary
{
public:
	UINT64 psoIndex = 0;
	std::string kind;
	ID3D12PipelineState *pipelineState = nullptr;
	ID3D12RootSignature *rootSignature = nullptr;
};

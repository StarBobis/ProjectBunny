#include "DX12ModRuntimeInternal.h"
#include "Core/Models/DX12PipelineStream.h"

namespace dx12stream {
namespace {
constexpr size_t Align(size_t size, size_t alignment)
{
	return (size + alignment - 1) & ~(alignment - 1);
}

struct PairLayout {
	size_t payload;
	size_t size;
};

template<class T>
constexpr PairLayout Measure(Field<T>)
{
	const size_t payload = Align(sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE), alignof(T));
	return {payload, Align(payload + sizeof(T), alignof(void *))};
}

constexpr auto pairLayouts = [] {
	std::array<PairLayout, MaxKnownSubobjectType> result{};
	const auto add = [&](auto field) { result[static_cast<size_t>(field.type)] = Measure(field); };
	add(Root); add(VS); add(PS); add(DS); add(HS); add(GS); add(CS);
	add(Output); add(Blend); add(Mask); add(Raster); add(Depth); add(Input);
	add(Strip); add(Topology); add(Targets); add(DepthFormat); add(Samples); add(Node);
	add(Cache); add(Flags); add(Depth1); add(Views); add(AS);
	add(MS); add(Depth2); add(Raster1); add(Raster2); add(SerializedRoot);
	return result;
}();
}

bool ReadSubobject(const D3D12_PIPELINE_STATE_STREAM_DESC &desc, size_t offset, Subobject &item)
{
	const auto *base = static_cast<const std::byte *>(desc.pPipelineStateSubobjectStream);
	if (!base || reinterpret_cast<uintptr_t>(base) % alignof(void *) ||
		offset > desc.SizeInBytes || desc.SizeInBytes - offset < sizeof(item.type))
		return false;
	std::memcpy(&item.type, base + offset, sizeof(item.type));
	const size_t index = static_cast<size_t>(item.type);
	if (index >= pairLayouts.size())
		return false;
	const auto pair = pairLayouts[index];
	if (!pair.size || pair.size > desc.SizeInBytes - offset)
		return false;
	item.payload = offset + pair.payload;
	item.next = offset + pair.size;
	return true;
}

Layout::Layout(const D3D12_PIPELINE_STATE_STREAM_DESC *desc)
{
	if (!desc || !desc->SizeInBytes)
		return;
	while (parsedBytes < desc->SizeInBytes) {
		Subobject item;
		if (!ReadSubobject(*desc, parsedBytes, item) || offsets[item.type])
			return;
		offsets[item.type] = item.payload;
		parsedBytes = item.next;
	}
	complete = true;
}

void Layout::AppendSubobject(std::vector<std::byte> &bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type,
	const void *value, size_t alignment, size_t size)
{
	const size_t start = bytes.size();
	const size_t payload = Align(sizeof(type), alignment);
	bytes.resize(start + Align(payload + size, alignof(void *)));
	std::memcpy(bytes.data() + start, &type, sizeof(type));
	std::memcpy(bytes.data() + start + payload, value, size);
}

NativeDesc::NativeDesc(const D3D12_PIPELINE_STATE_STREAM_DESC *source) : active(source)
{
	if (!source)
		return;
	const auto *bytes = static_cast<const std::byte *>(source->pPipelineStateSubobjectStream);
	Subobject item;
	for (size_t offset = 0; ReadSubobject(*source, offset, item); offset = item.next) {
		if (item.type != Root.type)
			continue;
		ID3D12RootSignature *root;
		std::memcpy(&root, bytes + item.payload, sizeof(root));
		auto *unwrapped = DX12WrapperRuntimeUtils::UnwrapRootSignature(root);
		if (unwrapped != root) {
			storage.assign(bytes, bytes + source->SizeInBytes);
			std::memcpy(storage.data() + item.payload, &unwrapped, sizeof(unwrapped));
			native = {storage.size(), storage.data()};
			active = &native;
		}
		break;
	}
}
}

using namespace dx12stream;

namespace {
D3D12_BLEND_DESC DefaultBlend()
{
	D3D12_BLEND_DESC desc{};
	for (auto &target : desc.RenderTarget)
		target = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
			D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP,
			D3D12_COLOR_WRITE_ENABLE_ALL};
	return desc;
}

D3D12_RASTERIZER_DESC DefaultRasterizer()
{
	D3D12_RASTERIZER_DESC desc{};
	desc.FillMode = D3D12_FILL_MODE_SOLID;
	desc.CullMode = D3D12_CULL_MODE_BACK;
	desc.DepthClipEnable = TRUE;
	return desc;
}

// Extended rasterizers store a float DepthBias. Keep it in the original
// stream until a CustomShader explicitly supplies an integer replacement.
template<class To, class From>
void CopyRasterFields(To &to, const From &from)
{
	to.FillMode = from.FillMode;
	to.CullMode = from.CullMode;
	to.FrontCounterClockwise = from.FrontCounterClockwise;
	to.DepthClipEnable = from.DepthClipEnable;
	to.DepthBiasClamp = from.DepthBiasClamp;
	to.SlopeScaledDepthBias = from.SlopeScaledDepthBias;
	if constexpr (requires { to.MultisampleEnable; from.MultisampleEnable; }) {
		to.MultisampleEnable = from.MultisampleEnable;
		to.AntialiasedLineEnable = from.AntialiasedLineEnable;
	}
}

template<class To, class From>
void CopyDepthFields(To &to, const From &from)
{
	to.DepthEnable = from.DepthEnable;
	to.DepthWriteMask = from.DepthWriteMask;
	to.DepthFunc = from.DepthFunc;
	to.StencilEnable = from.StencilEnable;
	// Round-trip the operations in both directions. DEPTH_STENCIL2 stores
	// independent masks alongside them, which must stay on the original faces.
	const auto copyFace = [](auto &dst, const auto &src) {
		dst.StencilFunc = src.StencilFunc;
		dst.StencilPassOp = src.StencilPassOp;
		dst.StencilDepthFailOp = src.StencilDepthFailOp;
		dst.StencilFailOp = src.StencilFailOp;
	};
	copyFace(to.FrontFace, from.FrontFace);
	copyFace(to.BackFace, from.BackFace);
	if constexpr (requires { to.StencilReadMask; from.StencilReadMask; }) {
		to.StencilReadMask = from.StencilReadMask;
		to.StencilWriteMask = from.StencilWriteMask;
	}
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC GraphicsDesc(const Layout &layout, const void *base)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = layout.Read(base, Root);
	desc.VS = layout.Read(base, VS);
	desc.PS = layout.Read(base, PS);
	desc.DS = layout.Read(base, DS);
	desc.HS = layout.Read(base, HS);
	desc.GS = layout.Read(base, GS);
	desc.InputLayout = layout.Read(base, Input);
	desc.StreamOutput = layout.Read(base, Output);
	desc.DSVFormat = layout.Read(base, DepthFormat);
	const auto targets = layout.Read(base, Targets);
	desc.NumRenderTargets = targets.NumRenderTargets;
	std::copy(std::begin(targets.RTFormats), std::end(targets.RTFormats), desc.RTVFormats);
	desc.PrimitiveTopologyType = layout.Read(base, Topology, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
	desc.IBStripCutValue = layout.Read(base, Strip);
	desc.SampleDesc = layout.Read(base, Samples, DXGI_SAMPLE_DESC{1,0});
	desc.NodeMask = layout.Read(base, Node);
	desc.Flags = layout.Read(base, Flags);
	desc.SampleMask = layout.Read(base, Mask, UINT_MAX);
	desc.BlendState = layout.Read(base, Blend, DefaultBlend());
	desc.RasterizerState = layout.Read(base, Raster, DefaultRasterizer());
	desc.DepthStencilState = layout.Read(base, Depth,
		Bunny::DX12CustomShaderPipelineAssembler::DefaultCallerDepth(desc.DSVFormat));
	if (layout.offsets[Raster1.type])
		CopyRasterFields(desc.RasterizerState, layout.Read(base, Raster1));
	if (layout.offsets[Raster2.type]) {
		const auto raster = layout.Read(base, Raster2);
		CopyRasterFields(desc.RasterizerState, raster);
		ReadLegacyLineSettings(raster.LineRasterizationMode, desc.RasterizerState);
	}
	if (layout.offsets[Depth1.type])
		CopyDepthFields(desc.DepthStencilState, layout.Read(base, Depth1));
	if (layout.offsets[Depth2.type])
		CopyDepthFields(desc.DepthStencilState, layout.Read(base, Depth2));
	return desc;
}

std::vector<unsigned char> CopyShader(const D3D12_SHADER_BYTECODE &shader)
{
	const auto *data = static_cast<const unsigned char *>(shader.pShaderBytecode);
	return data && shader.BytecodeLength ? std::vector<unsigned char>(data, data + shader.BytecodeLength) :
		std::vector<unsigned char>{};
}
}

class DX12GraphicsStreamState {
public:
	DX12GraphicsStreamState(const Layout &layout, const D3D12_PIPELINE_STATE_STREAM_DESC &source)
		: layout(layout)
	{
		const auto *base = static_cast<const std::byte *>(source.pPipelineStateSubobjectStream);
		bytes.assign(base, base + source.SizeInBytes);
		amplification = CopyShader(layout.Read(base, AS));
		mesh = CopyShader(layout.Read(base, MS));
		const auto views = layout.Read(base, Views);
		if (views.ViewInstanceCount)
			locations.assign(views.pViewInstanceLocations, views.pViewInstanceLocations + views.ViewInstanceCount);
		const auto serializedRoot = layout.Read(base, SerializedRoot);
		if (serializedRoot.pSerializedBlob && serializedRoot.SerializedBlobSizeInBytes) {
			const auto *blobBytes = static_cast<const unsigned char *>(serializedRoot.pSerializedBlob);
			serializedRootBlob.assign(blobBytes, blobBytes + serializedRoot.SerializedBlobSizeInBytes);
		}
		// The ordinary stages, layout, stream output and root are owned by DX12StoredPso.
		// Keep no pointers into the caller's stream, including unused shader or driver cache slots.
		for (auto field : {VS, PS, DS, HS, GS, CS, AS, MS})
			layout.Write(bytes, field, {});
		layout.Write(bytes, Root, {});
		layout.Write(bytes, SerializedRoot, {});
		layout.Write(bytes, Input, {});
		layout.Write(bytes, Output, {});
		layout.Write(bytes, Cache, {});
		layout.Write(bytes, Views, D3D12_VIEW_INSTANCING_DESC{views.ViewInstanceCount, nullptr, views.Flags});
	}

	HRESULT Create(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc,
		ID3D12PipelineState **result, Bunny::DX12ExtendedPipelineOverrides overrides) const
	{
		Microsoft::WRL::ComPtr<ID3D12Device2> device2;
		const HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device2));
		if (FAILED(hr))
			return hr;
		auto data = bytes;
		if (!serializedRootBlob.empty() && !desc.pRootSignature) {
			layout.Write(data, SerializedRoot, SerializedRootBlobDesc{
				serializedRootBlob.data(), serializedRootBlob.size()});
		} else {
			layout.Write(data, Root, desc.pRootSignature, desc.pRootSignature != nullptr);
		}
		layout.Write(data, VS, desc.VS, desc.VS.BytecodeLength != 0);
		layout.Write(data, PS, desc.PS, desc.PS.BytecodeLength != 0);
		layout.Write(data, GS, desc.GS, desc.GS.BytecodeLength != 0);
		layout.Write(data, DS, desc.DS, desc.DS.BytecodeLength != 0);
		layout.Write(data, HS, desc.HS, desc.HS.BytecodeLength != 0);
		layout.Write(data, AS, D3D12_SHADER_BYTECODE{amplification.empty() ? nullptr : amplification.data(), amplification.size()});
		layout.Write(data, MS, D3D12_SHADER_BYTECODE{mesh.empty() ? nullptr : mesh.data(), mesh.size()});
		layout.Write(data, Input, desc.InputLayout);
		layout.Write(data, Output, desc.StreamOutput, overrides.streamOutputChanged || desc.StreamOutput.NumEntries != 0);
		if (overrides.renderTargetsChanged) {
			D3D12_RT_FORMAT_ARRAY rtFormats{};
			rtFormats.NumRenderTargets = desc.NumRenderTargets;
			std::copy(std::begin(desc.RTVFormats), std::end(desc.RTVFormats), rtFormats.RTFormats);
			layout.Write(data, Targets, rtFormats, true);
			layout.Write(data, DepthFormat, desc.DSVFormat, desc.DSVFormat != DXGI_FORMAT_UNKNOWN);
		}
		auto views = layout.Read(bytes.data(), Views);
		views.pViewInstanceLocations = locations.empty() ? nullptr : locations.data();
		layout.Write(data, Views, views);
		layout.Write(data, Topology, desc.PrimitiveTopologyType, desc.PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
		layout.Write(data, Mask, desc.SampleMask, desc.SampleMask != UINT_MAX);
		const bool customBlend = desc.BlendState.AlphaToCoverageEnable || desc.BlendState.IndependentBlendEnable ||
			std::any_of(std::begin(desc.BlendState.RenderTarget), std::end(desc.BlendState.RenderTarget),
				[](const auto &target) {
					return target.BlendEnable || target.LogicOpEnable ||
						target.RenderTargetWriteMask != D3D12_COLOR_WRITE_ENABLE_ALL;
				});
		layout.Write(data, Blend, desc.BlendState, customBlend);
		if (layout.offsets[Raster1.type]) {
			auto raster = layout.Read(bytes.data(), Raster1);
			CopyRasterFields(raster, desc.RasterizerState);
			if (overrides.depthBias)
				raster.DepthBias = static_cast<float>(desc.RasterizerState.DepthBias);
			layout.Write(data, Raster1, raster);
		} else if (layout.offsets[Raster2.type]) {
			auto raster = layout.Read(bytes.data(), Raster2);
			CopyRasterFields(raster, desc.RasterizerState);
			if (overrides.depthBias)
				raster.DepthBias = static_cast<float>(desc.RasterizerState.DepthBias);
			raster.LineRasterizationMode = MergeLineMode(raster.LineRasterizationMode, desc.RasterizerState, overrides.multisampleEnable);
			layout.Write(data, Raster2, raster);
		} else {
			const auto &raster = desc.RasterizerState;
			const auto defaults = DefaultRasterizer();
			const bool changed = raster.FillMode != defaults.FillMode || raster.CullMode != defaults.CullMode ||
				raster.FrontCounterClockwise != defaults.FrontCounterClockwise || raster.DepthClipEnable != defaults.DepthClipEnable ||
				raster.DepthBias != 0 || raster.DepthBiasClamp != 0.0f || raster.SlopeScaledDepthBias != 0.0f ||
				raster.MultisampleEnable || raster.AntialiasedLineEnable;
			layout.Write(data, Raster, raster, changed);
		}
		if (layout.offsets[Depth1.type]) {
			auto depth = layout.Read(bytes.data(), Depth1);
			CopyDepthFields(depth, desc.DepthStencilState);
			if (overrides.resetDepthBounds)
				depth.DepthBoundsTestEnable = FALSE;
			layout.Write(data, Depth1, depth);
		} else if (layout.offsets[Depth2.type]) {
			auto depth = layout.Read(bytes.data(), Depth2);
			CopyDepthFields(depth, desc.DepthStencilState);
			if (overrides.resetDepthBounds)
				depth.DepthBoundsTestEnable = FALSE;
			// DEPTH_STENCIL2 can have distinct masks per face. Leave both originals
			// untouched unless a mask was supplied or the whole state was reset.
			if (overrides.stencilReadMask)
				depth.FrontFace.StencilReadMask = depth.BackFace.StencilReadMask = desc.DepthStencilState.StencilReadMask;
			if (overrides.stencilWriteMask)
				depth.FrontFace.StencilWriteMask = depth.BackFace.StencilWriteMask = desc.DepthStencilState.StencilWriteMask;
			layout.Write(data, Depth2, depth);
		} else {
			const auto &depth = desc.DepthStencilState;
			const auto defaults = Bunny::DX12CustomShaderPipelineAssembler::DefaultCallerDepth(desc.DSVFormat);
			const auto changedFace = [&](const D3D12_DEPTH_STENCILOP_DESC &face) {
				const auto &initial = defaults.FrontFace; // Both defaults are ALWAYS / KEEP.
				return face.StencilFunc != initial.StencilFunc || face.StencilPassOp != initial.StencilPassOp ||
					face.StencilDepthFailOp != initial.StencilDepthFailOp || face.StencilFailOp != initial.StencilFailOp;
			};
			const bool changed = depth.DepthEnable != defaults.DepthEnable || depth.DepthWriteMask != defaults.DepthWriteMask ||
				depth.DepthFunc != defaults.DepthFunc || depth.StencilEnable != defaults.StencilEnable ||
				depth.StencilReadMask != defaults.StencilReadMask || depth.StencilWriteMask != defaults.StencilWriteMask ||
				changedFace(depth.FrontFace) || changedFace(depth.BackFace);
			layout.Write(data, Depth, depth, changed);
		}
		const D3D12_PIPELINE_STATE_STREAM_DESC stream{data.size(), data.data()};
		return device2->CreatePipelineState(&stream, IID_PPV_ARGS(result));
	}
private:
	Layout layout;
	std::vector<std::byte> bytes;
	std::vector<unsigned char> amplification, mesh, serializedRootBlob;
	std::vector<D3D12_VIEW_INSTANCE_LOCATION> locations;
};

HRESULT DX12CreateDerivedGraphicsPipeline(const DX12StoredPso &source,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, ID3D12PipelineState **result, Bunny::DX12ExtendedPipelineOverrides overrides)
{
	if (source.stream)
		return source.stream->Create(source.device, desc, result, overrides);
	return DX12DeviceHooks::CreateGraphicsPipelineStateOriginal(source.device, &desc, IID_PPV_ARGS(result));
}

void dx12stream::RecordModPipeline(ID3D12PipelineState *pipeline, const D3D12_PIPELINE_STATE_STREAM_DESC &desc)
{
	if (!pipeline)
		return;
	const Layout layout(&desc);
	if (!layout.complete) {
		// A new native PSO can reuse an address formerly occupied by a rebuildable one.
		DX12StoredPso previous;
		AcquireSRWLockExclusive(&gModLock);
		DX12DetachPipelineRecordLocked(pipeline, previous);
		ReleaseSRWLockExclusive(&gModLock);
		ReleaseStoredPso(&previous);
		return;
	}
	const void *base = desc.pPipelineStateSubobjectStream;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (FAILED(pipeline->GetDevice(IID_PPV_ARGS(&device))))
		return;
	const auto cs = layout.Read(base, CS);
	if (cs.pShaderBytecode) {
		D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
		compute.pRootSignature = layout.Read(base, Root);
		compute.CS = cs;
		compute.NodeMask = layout.Read(base, Node);
		compute.Flags = layout.Read(base, Flags);
		DX12ModRecordComputePipelineState(device.Get(), pipeline, &compute);
	} else {
		const auto graphics = GraphicsDesc(layout, base);
		auto state = std::make_shared<DX12GraphicsStreamState>(layout, desc);
		DX12ModRecordGraphicsPipelineState(device.Get(), pipeline, &graphics, std::move(state));
	}
}

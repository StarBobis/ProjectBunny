#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12DHashGpu.h"
#include "ModRuntime/DX12CustomShaderDevice.h"
#include "ModRuntime/DX12DerivedRootSignature.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "ModRuntime/DX12ShaderFixIndex.h"
#include "Runtime/DX12Mcp.h"
#include "Runtime/DX12McpReadback.h"
#include "D3D_Shaders/stdafx.h"
#include "ShaderTools/DX12DxbcDisassembly.h"
#include "ShaderTools/DX12DxilPsEpilogue.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include "ShaderTools/DX12HlslDecompile.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

extern bool DX12NativeOverlayProbeH752ForAudit(
	ID3D12Device *device,
	ID3D12CommandQueue *queue,
	ID3D12GraphicsCommandList *commandList,
	D3D12_CPU_DESCRIPTOR_HANDLE rtv,
	DXGI_FORMAT format,
	const wchar_t *monoCjkNotice,
	float *outCellW,
	float *outMonoCjkWidth,
	UINT *outDynamicQuads,
	UINT *outQuestionQuads,
	UINT *outOverlappingNoticeQuads,
	UINT *outDrawnIndices);

namespace {

void H7Require(bool ok, const char *message)
{
	if (!ok) {
		std::fprintf(stderr, "FAIL parity-h7: %s\n", message ? message : "(null)");
		std::fflush(stderr);
		throw std::runtime_error(message ? message : "parity-h7 assertion failed");
	}
}

void H7CheckHr(HRESULT hr, const char *message)
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "FAIL parity-h7 hr=0x%08lx: %s\n",
			static_cast<unsigned long>(hr), message ? message : "(null)");
		std::fflush(stderr);
		throw std::runtime_error(message ? message : "HRESULT failure");
	}
}

class H7GpuContext
{
public:
	ComPtr<ID3D12Device> nativeDevice;
	ComPtr<ID3D12Device> wrappedDevice;
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	ComPtr<ID3D12Fence> fence;
	UINT64 fenceValue = 0;
	HANDLE fenceEvent = nullptr;
	mutable UINT64 debugErrorCount = 0;

	explicit H7GpuContext(ID3D12Device *device)
		: nativeDevice(device)
	{
		ComPtr<ID3D12Device> raw = device;
		void *ptr = raw.Detach();
		H7Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap D3D12 device");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		H7CheckHr(wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "create direct queue");
		H7CheckHr(wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
			"create command allocator");
		H7CheckHr(wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(&list)), "create command list");
		H7CheckHr(list->Close(), "close initial command list");
		H7CheckHr(wrappedDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		H7Require(fenceEvent != nullptr, "create fence event");
	}

	~H7GpuContext()
	{
		if (std::uncaught_exceptions() > 0)
			DumpDebugMessages();
		if (fenceEvent)
			CloseHandle(fenceEvent);
	}

	void Reset()
	{
		H7CheckHr(allocator->Reset(), "reset allocator");
		H7CheckHr(list->Reset(allocator.Get(), nullptr), "reset command list");
	}

	void WaitIdle()
	{
		++fenceValue;
		H7CheckHr(queue->Signal(fence.Get(), fenceValue), "signal fence idle");
		if (fence->GetCompletedValue() < fenceValue) {
			H7CheckHr(fence->SetEventOnCompletion(fenceValue, fenceEvent), "set fence idle event");
			H7Require(WaitForSingleObject(fenceEvent, 15000) == WAIT_OBJECT_0, "wait for fence idle");
		}
	}

	void ExecuteAndWait()
	{
		H7CheckHr(list->Close(), "close command list");
		ID3D12CommandList *lists[] = { list.Get() };
		queue->ExecuteCommandLists(1, lists);
		WaitIdle();
	}

	void DumpDebugMessages() const
	{
		ComPtr<ID3D12InfoQueue> iq;
		if (FAILED(nativeDevice.As(&iq)) || !iq)
			return;
		const UINT64 count = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
		for (UINT64 i = 0; i < count; ++i) {
			SIZE_T len = 0;
			iq->GetMessage(i, nullptr, &len);
			if (!len)
				continue;
			std::vector<uint8_t> buf(len);
			auto *msg = reinterpret_cast<D3D12_MESSAGE *>(buf.data());
			if (SUCCEEDED(iq->GetMessage(i, msg, &len))) {
				if (msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
				    msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
					++debugErrorCount;
					std::fprintf(stderr, "D3D12 DEBUG ERROR [%d]: %s\n", static_cast<int>(msg->ID), msg->pDescription);
				}
			}
		}
		iq->ClearStoredMessages();
	}
};

ComPtr<ID3D12Resource> CreateH7UploadBuffer(ID3D12Device *dev, UINT64 size, const void *data = nullptr)
{
	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rd.Width = size;
	rd.Height = 1;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> buf;
	H7CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buf)), "create upload buffer");
	if (data) {
		void *mapped = nullptr;
		H7CheckHr(buf->Map(0, nullptr, &mapped), "map upload buffer");
		std::memcpy(mapped, data, static_cast<size_t>(size));
		buf->Unmap(0, nullptr);
	}
	return buf;
}

ComPtr<ID3D12Resource> CreateH7ReadbackBuffer(ID3D12Device *dev, UINT64 size)
{
	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rd.Width = size;
	rd.Height = 1;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> buf;
	H7CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)), "create readback buffer");
	return buf;
}

ComPtr<ID3D12Resource> CreateH7Texture2D(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
	D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = w;
	rd.Height = h;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.Format = fmt;
	rd.SampleDesc.Count = 1;
	rd.Flags = flags;
	ComPtr<ID3D12Resource> tex;
	H7CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&tex)),
		"create texture2d");
	return tex;
}

void UploadH7Texture2DRgba8(H7GpuContext &ctx, ID3D12Resource *dstTex, UINT w, UINT h,
	const std::array<uint8_t, 4> &rgba, D3D12_RESOURCE_STATES afterState)
{
	const UINT rowPitch = (w * 4u + 255u) & ~255u;
	std::vector<uint8_t> pixels(static_cast<size_t>(rowPitch) * h, 0);
	for (UINT y = 0; y < h; ++y) {
		for (UINT x = 0; x < w; ++x) {
			uint8_t *p = pixels.data() + static_cast<size_t>(y) * rowPitch + static_cast<size_t>(x) * 4u;
			p[0] = rgba[0];
			p[1] = rgba[1];
			p[2] = rgba[2];
			p[3] = rgba[3];
		}
	}
	ComPtr<ID3D12Resource> upload = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), pixels.size(), pixels.data());
	ctx.Reset();
	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = dstTex;
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dstLoc.SubresourceIndex = 0;
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = upload.Get();
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	srcLoc.PlacedFootprint.Offset = 0;
	srcLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srcLoc.PlacedFootprint.Footprint.Width = w;
	srcLoc.PlacedFootprint.Footprint.Height = h;
	srcLoc.PlacedFootprint.Footprint.Depth = 1;
	srcLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;
	ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
	if (afterState != D3D12_RESOURCE_STATE_COPY_DEST) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = dstTex;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		b.Transition.StateAfter = afterState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();
}

std::array<uint8_t, 4> ReadbackH7PixelRgba8(H7GpuContext &ctx, ID3D12Resource *tex,
	D3D12_RESOURCE_STATES beforeState)
{
	ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 256);
	ctx.Reset();
	if (beforeState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = tex;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = beforeState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		ctx.list->ResourceBarrier(1, &b);
	}
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = tex;
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	srcLoc.SubresourceIndex = 0;
	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = rb.Get();
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dstLoc.PlacedFootprint.Offset = 0;
	dstLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	dstLoc.PlacedFootprint.Footprint.Width = 1;
	dstLoc.PlacedFootprint.Footprint.Height = 1;
	dstLoc.PlacedFootprint.Footprint.Depth = 1;
	dstLoc.PlacedFootprint.Footprint.RowPitch = 256;
	D3D12_BOX box{ 0, 0, 0, 1, 1, 1 };
	ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &box);
	if (beforeState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = tex;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = beforeState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();
	std::array<uint8_t, 4> px{};
	void *mapped = nullptr;
	D3D12_RANGE range{ 0, 4 };
	H7CheckHr(rb->Map(0, &range, &mapped), "map pixel readback");
	std::memcpy(px.data(), mapped, 4);
	D3D12_RANGE empty{ 0, 0 };
	rb->Unmap(0, &empty);
	return px;
}

ComPtr<ID3DBlob> CompileH7Shader(const char *src, const char *entry, const char *target)
{
	ComPtr<ID3DBlob> blob, err;
	const HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &blob, &err);
	if (FAILED(hr)) {
		if (err)
			std::fprintf(stderr, "CompileH7Shader failed: %.*s\n",
				static_cast<int>(err->GetBufferSize()), static_cast<const char *>(err->GetBufferPointer()));
		H7CheckHr(hr, "D3DCompile");
	}
	return blob;
}

std::string HexHash64(uint64_t hash)
{
	std::ostringstream oss;
	oss << std::hex << std::setfill('0') << std::setw(16) << hash;
	return oss.str();
}

std::string HexHash32(uint32_t hash)
{
	std::ostringstream oss;
	oss << std::hex << std::setfill('0') << std::setw(8) << hash;
	return oss.str();
}

void WriteH7TextFile(const std::filesystem::path &path, const std::string &utf8)
{
	std::filesystem::create_directories(path.parent_path());
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	H7Require(f.good(), "open utf8 file");
	f.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
	H7Require(f.good(), "write utf8 file");
}

void LoadH7Ini(const std::filesystem::path &path, const char *label)
{
	H7Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), label);
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();
}

void ReloadEmptyH7Ini(const std::filesystem::path &dir)
{
	const auto emptyIni = dir / L"empty_cleanup.ini";
	WriteH7TextFile(emptyIni, "[Constants]\n");
	LoadH7Ini(emptyIni, "H7 cleanup empty INI");
}

void TestH701CompiledAbortParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / ("dx12_h7_01_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const char *vsSrc =
		"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[vid], 0, 1);\n"
		"}\n";
	const char *psSrc =
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main(float4 pos : SV_Position) : SV_Target {\n"
		"  return t0.Load(int3(0, 0, 0));\n"
		"}\n";
	ComPtr<ID3DBlob> vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	ComPtr<ID3DBlob> psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp.DescriptorTable.NumDescriptorRanges = 1;
	rp.DescriptorTable.pDescriptorRanges = &srvRange;
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsd{};
	rsd.NumParameters = 1;
	rsd.pParameters = &rp;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "create RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = rs.Get();
	psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	psoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "create PSO");

	DX12PsoShaderInfo shaderInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &shaderInfo) &&
		shaderInfo.hasPS && shaderInfo.hasVS, "H7-01 PSO shader hashes available");

	// Load a minimal TextureOverride INI first so production texture upload hashing is active.
	{
		const auto bootIni = dir / L"boot_hash.ini";
		WriteH7TextFile(bootIni, "[TextureOverrideBoot]\nhash = deadbeef\n");
		LoadH7Ini(bootIni, "H7-01 load boot_hash.ini");
	}

	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	ComPtr<ID3D12Resource> redTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	ComPtr<ID3D12Resource> blueTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12Resource *rawRed = DX12WrapperRuntimeUtils::UnwrapResource(redTex.Get());
	ID3D12Resource *rawBlue = DX12WrapperRuntimeUtils::UnwrapResource(blueTex.Get());
	DX12MarkTextureHashWanted(rawRed);
	DX12MarkTextureHashWanted(rawBlue);
	UploadH7Texture2DRgba8(ctx, redTex.Get(), 4, 4, { 255, 0, 0, 255 }, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	UploadH7Texture2DRgba8(ctx, blueTex.Get(), 4, 4, { 0, 0, 255, 255 }, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	DX12ReadbackPublishReady();

	uint32_t redHash = 0;
	H7Require(DX12TryGetTextureHash(rawRed, &redHash) && redHash != 0,
		"H7-01 red texture hash computed");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{};
	rtvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtvHd.NumDescriptors = 1;
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_DESCRIPTOR_HEAP_DESC srvHd{};
	srvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	srvHd.NumDescriptors = 2;
	srvHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "create SRV heap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE srv0Cpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_CPU_DESCRIPTOR_HANDLE srv1Cpu{ srv0Cpu.ptr + srvInc };
	ctx.wrappedDevice->CreateShaderResourceView(redTex.Get(), nullptr, srv0Cpu);
	ctx.wrappedDevice->CreateShaderResourceView(blueTex.Get(), nullptr, srv1Cpu);

	const auto runDrawWithSrv = [&](UINT srvIdx) -> std::array<uint8_t, 4> {
		ctx.Reset();
		const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.list->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle = srvHeap->GetGPUDescriptorHandleForHeapStart();
		gpuHandle.ptr += SIZE_T(srvIdx) * srvInc;
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuHandle);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		return ReadbackH7PixelRgba8(ctx, rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
	};

	// Case 1: Compiled ShaderOverride runs checktextureoverride=ps-t0 -> TextureOverride aborts -> trailing handling=skip MUST NOT execute.
	{
		const auto iniPath = dir / L"compiled_abort.ini";
		std::ostringstream ini;
		ini << "[ShaderOverrideCompiledPS]\n"
			<< "hash = " << HexHash64(shaderInfo.ps) << "\n"
			<< "checktextureoverride = ps-t0\n"
			<< "handling = skip\n\n"
			<< "[TextureOverrideAbortRed]\n"
			<< "hash = " << HexHash32(redHash) << "\n"
			<< "handling = abort\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-01 load compiled_abort.ini");

		// Warm up / verify both first draw (fallback path) AND second draw (compiled PSO plan cache path).
		const auto pxFirst = runDrawWithSrv(0);
		H7Require(pxFirst[0] == 255 && pxFirst[1] == 0 && pxFirst[2] == 0 && pxFirst[3] == 255,
			"H7-01 first draw aborted before handling=skip (red rendered)");
		const auto pxCached = runDrawWithSrv(0);
		H7Require(pxCached[0] == 255 && pxCached[1] == 0 && pxCached[2] == 0 && pxCached[3] == 255,
			"H7-01 compiled-plan cached draw aborted before handling=skip (red rendered)");

		// Non-matching blue texture does NOT abort -> handling=skip runs -> RT stays clear black.
		const auto pxBlue = runDrawWithSrv(1);
		H7Require(pxBlue[0] == 0 && pxBlue[1] == 0 && pxBlue[2] == 0 && pxBlue[3] == 0,
			"H7-01 non-matching texture executes trailing handling=skip");
	}

	// Case 2: Same-stage abort from ShaderOverride stops trailing ShaderRegex on PS, while VS ShaderOverride still executes.
	{
		const auto iniPath = dir / L"stage_abort.ini";
		std::ostringstream ini;
		ini << "[ShaderOverridePS]\n"
			<< "hash = " << HexHash64(shaderInfo.ps) << "\n"
			<< "checktextureoverride = ps-t0\n\n"
			<< "[ShaderRegexSkipPS]\n"
			<< "shader_model = ps_5_0\n"
			<< "handling = skip\n"
			<< "[ShaderRegexSkipPS.Pattern]\n"
			<< "ld_indexable\n\n"
			<< "[TextureOverrideAbortRed]\n"
			<< "hash = " << HexHash32(redHash) << "\n"
			<< "handling = abort\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-01 load stage_abort.ini");

		// Red texture triggers abort in ShaderOverridePS -> ShaderRegexSkipPS on same PS stage must be skipped.
		const auto pxRed1 = runDrawWithSrv(0);
		H7Require(pxRed1[0] == 255 && pxRed1[1] == 0 && pxRed1[2] == 0 && pxRed1[3] == 255,
			"H7-01 PS abort blocks trailing PS ShaderRegex (first draw)");
		const auto pxRed2 = runDrawWithSrv(0);
		H7Require(pxRed2[0] == 255 && pxRed2[1] == 0 && pxRed2[2] == 0 && pxRed2[3] == 255,
			"H7-01 PS abort blocks trailing PS ShaderRegex (cached draw)");

		// Blue texture does NOT abort -> ShaderRegexSkipPS runs handling=skip -> black.
		const auto pxBlue = runDrawWithSrv(1);
		H7Require(pxBlue[0] == 0 && pxBlue[1] == 0 && pxBlue[2] == 0 && pxBlue[3] == 0,
			"H7-01 non-aborting draw runs trailing PS ShaderRegex skip");
	}

	// Case 3: PS abort must NOT block an independent VS ShaderOverride on the same PSO.
	{
		const auto iniPath = dir / L"cross_stage_abort.ini";
		std::ostringstream ini;
		ini << "[ShaderOverridePS]\n"
			<< "hash = " << HexHash64(shaderInfo.ps) << "\n"
			<< "checktextureoverride = ps-t0\n\n"
			<< "[ShaderOverrideVS]\n"
			<< "hash = " << HexHash64(shaderInfo.vs) << "\n"
			<< "handling = skip\n\n"
			<< "[TextureOverrideAbortRed]\n"
			<< "hash = " << HexHash32(redHash) << "\n"
			<< "handling = abort\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-01 load cross_stage_abort.ini");

		const auto pxRed = runDrawWithSrv(0);
		H7Require(pxRed[0] == 0 && pxRed[1] == 0 && pxRed[2] == 0 && pxRed[3] == 0,
			"H7-01 PS abort does not suppress independent VS ShaderOverride skip");
	}

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-01 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-01 Compiled-Plan & Stage Abort Propagation Parity");
}

void TestH702CompiledUnlessNullParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / ("dx12_h7_02_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const char *vsSrc =
		"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[vid], 0, 1);\n"
		"}\n";
	const char *psSrc =
		"cbuffer cb0 : register(b0) { float4 color; };\n"
		"float4 main(float4 pos : SV_Position) : SV_Target { return color; }\n";
	ComPtr<ID3DBlob> vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	ComPtr<ID3DBlob> psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rp.Descriptor.ShaderRegister = 0;
	rp.Descriptor.RegisterSpace = 0;
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsd{};
	rsd.NumParameters = 1;
	rsd.pParameters = &rp;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "create RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = rs.Get();
	psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	psoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "create PSO");

	DX12PsoShaderInfo shaderInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &shaderInfo) &&
		shaderInfo.hasPS, "H7-02 PSO PS hash available");

	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	float gameColor[64] = { 0.0f, 0.0f, 1.0f, 1.0f };
	ComPtr<ID3D12Resource> gameCb = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 256, gameColor);

	const auto iniPath = dir / L"compiled_unless_null.ini";
	std::ostringstream ini;
	ini << "[ResourceRedCb]\n"
		<< "type = Buffer\n"
		<< "format = R32G32B32A32_FLOAT\n"
		<< "data = 1.0 0.0 0.0 1.0\n\n"
		<< "[ResourceEmptyCb]\n"
		<< "type = Buffer\n\n"
		<< "[ResourceEmptyUav]\n"
		<< "type = RWBuffer\n\n"
		<< "[CommandListCompiledCbvUav]\n"
		<< "ps-cb0 = ResourceRedCb\n"
		<< "ps-cb0 = unless_null ResourceEmptyCb\n"
		<< "cs-cb0 = unless_null ResourceEmptyCb\n"
		<< "cs-u0 = unless_null ResourceEmptyUav\n\n"
		<< "[ShaderOverrideCompiledUnlessNull]\n"
		<< "hash = " << HexHash64(shaderInfo.ps) << "\n"
		<< "run = CommandListCompiledCbvUav\n";
	WriteH7TextFile(iniPath, ini.str());
	LoadH7Ini(iniPath, "H7-02 load compiled_unless_null.ini");

	// Directly verify compiled plan preserved preserveSrvOnNull for SetConstantBuffer and SetUnorderedAccessView.
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "H7-02.Lock");
		const auto it = gCompiledCommandListPlans.find(L"CommandListCompiledCbvUav");
		H7Require(it != gCompiledCommandListPlans.end() && !it->second.unsupported,
			"H7-02 CommandListCompiledCbvUav compiled into static plan");
		bool sawPsCbvUnlessNull = false;
		bool sawCsCbvUnlessNull = false;
		bool sawCsUavUnlessNull = false;
		for (const auto &op : it->second.ops) {
			if (op.kind == DX12CompiledCommandListPlan::Op::Kind::SetConstantBuffer &&
				op.target.stage == Bunny::CommandListShaderStage::Pixel && op.preserveSrvOnNull)
				sawPsCbvUnlessNull = true;
			if (op.kind == DX12CompiledCommandListPlan::Op::Kind::SetConstantBuffer &&
				op.target.stage == Bunny::CommandListShaderStage::Compute && op.preserveSrvOnNull)
				sawCsCbvUnlessNull = true;
			if (op.kind == DX12CompiledCommandListPlan::Op::Kind::SetUnorderedAccessView &&
				op.target.stage == Bunny::CommandListShaderStage::Compute && op.preserveSrvOnNull)
				sawCsUavUnlessNull = true;
		}
		ReleaseSRWLockShared(&gModLock);
		H7Require(sawPsCbvUnlessNull && sawCsCbvUnlessNull && sawCsUavUnlessNull,
			"H7-02 compiled plan ops preserved preserveSrvOnNull on CBV and UAV");
	}

	const auto runDraw = [&]() -> std::array<uint8_t, 4> {
		ctx.Reset();
		const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.list->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootConstantBufferView(0, gameCb->GetGPUVirtualAddress());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		return ReadbackH7PixelRgba8(ctx, rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
	};

	const auto px1 = runDraw();
	H7Require(px1[0] == 255 && px1[1] == 0 && px1[2] == 0 && px1[3] == 255,
		"H7-02 first draw preserves ResourceRedCb across unless_null empty CBV");
	const auto px2 = runDraw();
	H7Require(px2[0] == 255 && px2[1] == 0 && px2[2] == 0 && px2[3] == 255,
		"H7-02 compiled cached draw preserves ResourceRedCb across unless_null empty CBV");

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-02 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-02 Compiled-Plan unless_null CBV/UAV Parity");
}

void TestH721ResourceDataPrecedenceParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / ("dx12_h7_21_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const auto dummyBin = dir / L"dummy.bin";
	WriteH7TextFile(dummyBin, "ABCD");

	DX12OverlayStatusState::ClearNotices();
	const auto iniPath = dir / L"resource_data.ini";
	std::ostringstream ini;
	ini << "[ResourceFloat4Ints]\n"
		<< "type = Buffer\n"
		<< "format = R32_FLOAT\n"
		<< "data = 10 20 30 40\n\n"
		<< "[ResourceRedOneZero]\n"
		<< "type = Buffer\n"
		<< "format = R32G32B32A32_FLOAT\n"
		<< "data = 1 0 0 1\n\n"
		<< "[ResourceSingleUint]\n"
		<< "type = Buffer\n"
		<< "format = R32_UINT\n"
		<< "data = 42\n\n"
		<< "[ResourceLegacyHexFloat]\n"
		<< "type = Buffer\n"
		<< "format = R32_FLOAT\n"
		<< "data = 000088c1\n\n"
		<< "[ResourceLegacyHexUint]\n"
		<< "type = Buffer\n"
		<< "format = R32_UINT\n"
		<< "data = 01000000\n\n"
		<< "[ResourceUntypedHex]\n"
		<< "type = Buffer\n"
		<< "stride = 4\n"
		<< "data = 01020304\n\n"
		<< "[ResourceConflict]\n"
		<< "type = Buffer\n"
		<< "format = R32_UINT\n"
		<< "filename = dummy.bin\n"
		<< "data = 99\n";
	WriteH7TextFile(iniPath, ini.str());
	std::wstring loadStatus;
	bool loadHasWarnings = false;
	bool loadHasErrors = false;
	H7Require(DX12ModRuntimeLoad(iniPath.c_str(), &loadStatus, &loadHasWarnings, &loadHasErrors, DX12ModLoadReason::UserReload),
		"H7-21 load resource_data.ini");
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();
	H7Require(loadHasWarnings && !loadHasErrors && loadStatus.find(L"warning") != std::wstring::npos,
		"H7-21 filename+data conflict reported in INI load warnings");

	const auto checkBytes = [&](const wchar_t *name, size_t expectedBytes) -> std::vector<unsigned char> {
		Bunny::ResourceConfig cfg;
		{
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "H7-21.Lock");
			const auto it = gModResources.find(name);
			H7Require(it != gModResources.end(), "H7-21 resource config found");
			cfg = it->second;
			ReleaseSRWLockShared(&gModLock);
		}
		std::vector<unsigned char> out;
		H7Require(LoadResourceBytes(cfg, dir.wstring(), &out, nullptr), "H7-21 LoadResourceBytes succeeded");
		H7Require(out.size() == expectedBytes, "H7-21 loaded byte count matches");
		return out;
	};

	{
		const auto bytes = checkBytes(L"ResourceFloat4Ints", 16);
		float vals[4]{};
		std::memcpy(vals, bytes.data(), 16);
		H7Require(vals[0] == 10.0f && vals[1] == 20.0f && vals[2] == 30.0f && vals[3] == 40.0f,
			"H7-21 format=R32_FLOAT data=10 20 30 40 parses as 4 floats, not 4 hex bytes");
	}
	{
		const auto bytes = checkBytes(L"ResourceRedOneZero", 16);
		float vals[4]{};
		std::memcpy(vals, bytes.data(), 16);
		H7Require(vals[0] == 1.0f && vals[1] == 0.0f && vals[2] == 0.0f && vals[3] == 1.0f,
			"H7-21 format=R32G32B32A32_FLOAT data=1 0 0 1 parses as 4 floats");
	}
	{
		const auto bytes = checkBytes(L"ResourceSingleUint", 4);
		uint32_t v = 0;
		std::memcpy(&v, bytes.data(), 4);
		H7Require(v == 42u, "H7-21 format=R32_UINT data=42 parses as decimal 42, not 0x42");
	}
	{
		const auto bytes = checkBytes(L"ResourceLegacyHexFloat", 4);
		float v = 0.0f;
		std::memcpy(&v, bytes.data(), 4);
		H7Require(v == -17.0f, "H7-21 legacy 8-char hex blob 000088c1 still parses as -17.0f");
	}
	{
		const auto bytes = checkBytes(L"ResourceLegacyHexUint", 4);
		uint32_t v = 0;
		std::memcpy(&v, bytes.data(), 4);
		H7Require(v == 1u, "H7-21 legacy 8-char hex blob 01000000 still parses as 1u");
	}
	{
		const auto bytes = checkBytes(L"ResourceUntypedHex", 4);
		H7Require(bytes[0] == 1 && bytes[1] == 2 && bytes[2] == 3 && bytes[3] == 4,
			"H7-21 untyped hex data=01020304 still parses as raw bytes");
	}
	// Also confirm a clean typed-numeric data= resource produces zero warnings.
	{
		const auto cleanIni = dir / L"resource_data_clean.ini";
		WriteH7TextFile(cleanIni, "[ResourceClean]\ntype = Buffer\nformat = R32_FLOAT\ndata = 10 20 30 40\n");
		std::wstring cleanStatus;
		bool cleanWarn = false;
		bool cleanErr = false;
		H7Require(DX12ModRuntimeLoad(cleanIni.c_str(), &cleanStatus, &cleanWarn, &cleanErr, DX12ModLoadReason::UserReload),
			"H7-21 load clean typed data INI");
		H7Require(!cleanWarn && !cleanErr, "H7-21 clean typed data INI has zero warnings");
	}

	DX12OverlayStatusState::ClearNotices();
	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-21 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-21 Typed Inline Resource data= Precedence & Conflict Warning");
}

void TestH722DepthSrvFirstParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / ("dx12_h7_22_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const auto iniPath = dir / L"depth_srv_first.ini";
	WriteH7TextFile(iniPath,
		"[ResourceDepth32]\n"
		"type = Texture2D\n"
		"format = D32_FLOAT\n"
		"width = 16\n"
		"height = 16\n"
		"bind_flags = depth_stencil shader_resource\n\n"
		"[ResourceDepth24S8]\n"
		"type = Texture2D\n"
		"format = D24_UNORM_S8_UINT\n"
		"width = 16\n"
		"height = 16\n"
		"bind_flags = depth_stencil shader_resource\n");
	LoadH7Ini(iniPath, "H7-22 load depth_srv_first.ini");

	// Read SRV FIRST before any oD/DSV creation — must allocate TYPELESS backing + typed SRV format.
	std::shared_ptr<const DX12TextureView> srv32, srv24;
	H7Require(DX12DrawTextureCaptureUtils::ReadNamedView(ctx.nativeDevice.Get(), nullptr, nullptr, L"ResourceDepth32", srv32) ==
		DX12NamedTextureResult::Resolved && srv32 && srv32->resource,
		"H7-22 SRV-first creation of D32_FLOAT succeeded");
	H7Require(srv32->resource->GetDesc().Format == DXGI_FORMAT_R32_TYPELESS &&
		(srv32->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
		srv32->desc.Format == DXGI_FORMAT_R32_FLOAT,
		"H7-22 D32_FLOAT SRV-first uses R32_TYPELESS backing + R32_FLOAT SRV");

	H7Require(DX12DrawTextureCaptureUtils::ReadNamedView(ctx.nativeDevice.Get(), nullptr, nullptr, L"ResourceDepth24S8", srv24) ==
		DX12NamedTextureResult::Resolved && srv24 && srv24->resource,
		"H7-22 SRV-first creation of D24_UNORM_S8_UINT succeeded");
	H7Require(srv24->resource->GetDesc().Format == DXGI_FORMAT_R24G8_TYPELESS &&
		(srv24->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
		srv24->desc.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
		"H7-22 D24_UNORM_S8_UINT SRV-first uses R24G8_TYPELESS backing + R24_UNORM_X8_TYPELESS SRV");

	// Now bind the SAME resources as DSV (oD) and confirm they reuse the same backing resource cleanly!
	ComPtr<ID3D12Resource> dsvRes32, dsvRes24;
	D3D12_CPU_DESCRIPTOR_HANDLE dsvCpu32{}, dsvCpu24{};
	ComPtr<ID3D12DescriptorHeap> dsvHeap32, dsvHeap24;
	D3D12_RESOURCE_STATES restore32{}, restore24{};
	H7Require(DX12EnsureNamedDepthStencilView(ctx.nativeDevice.Get(), L"ResourceDepth32", dsvRes32, dsvCpu32, dsvHeap32, restore32) &&
		dsvRes32.Get() == srv32->resource.Get() && dsvCpu32.ptr != 0,
		"H7-22 D32_FLOAT DSV reuses SRV-first typeless backing resource");
	H7Require(DX12EnsureNamedDepthStencilView(ctx.nativeDevice.Get(), L"ResourceDepth24S8", dsvRes24, dsvCpu24, dsvHeap24, restore24) &&
		dsvRes24.Get() == srv24->resource.Get() && dsvCpu24.ptr != 0,
		"H7-22 D24_UNORM_S8_UINT DSV reuses SRV-first typeless backing resource");

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-22 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-22 SRV-First Depth Resource Typeless Creation Parity");
}

void TestH723CubeCopyDescAndLargeUavInitParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / ("dx12_h7_23_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Create a >64 KiB binary initial data file (70 KiB) filled with known uint32 sentinel values.
	const auto bigBin = dir / L"big70k.bin";
	{
		std::vector<uint32_t> words(17920u, 0x11223344u);
		words[0] = 0xCAFEBABEu;
		words[17919] = 0xDEADBEEFu;
		std::ofstream out(bigBin, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char *>(words.data()), static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
	}

	// Write a minimal 1x1 24-bit BMP under a non-standard ".tex" extension to verify unconditional WIC fallback.
	{
		const unsigned char bmp1x1[58] = {
			0x42, 0x4D, 0x3A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x00,
			0x28, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00,
			0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0xFF, 0x00, 0x00
		};
		std::ofstream bf(dir / L"custom_icon.tex", std::ios::binary | std::ios::trunc);
		bf.write(reinterpret_cast<const char *>(bmp1x1), sizeof(bmp1x1));
		H7Require(bf.good(), "write custom_icon.tex");
	}

	const auto iniPath = dir / L"cube_copydesc_uav.ini";
	WriteH7TextFile(iniPath,
		"[ResourceWicFallback]\n"
		"filename = custom_icon.tex\n\n"
		"[ResourceCube6]\n"
		"type = TextureCube\n"
		"format = R8G8B8A8_UNORM\n"
		"width = 8\n"
		"height = 8\n"
		"array = 6\n"
		"width_multiply = 1.9\n"
		"height_multiply = 1.9\n\n"
		"[ResourceCopyDescFullMip]\n"
		"type = TextureCube\n"
		"array = 2\n"
		"mips = 0\n"
		"width_multiply = 0.7\n"
		"height_multiply = 0.7\n\n"
		"[ResourceResolveTyped]\n"
		"format = R8G8B8A8_UNORM\n\n"
		"[ResourceLargeNonRw]\n"
		"type = Buffer\n"
		"format = R32_UINT\n"
		"stride = 4\n"
		"filename = big70k.bin\n");
	LoadH7Ini(iniPath, "H7-23 load cube_copydesc_uav.ini");

	// 1. TextureCube array=6 -> 36 slices (not 6!), and width_multiply=1.9 on 8 truncates to 15 (not rounded to 15/16; 8*1.9=15.2 -> 15; test 5*1.9=9.5 -> 9!).
	{
		std::shared_ptr<const DX12TextureView> cubeView;
		H7Require(DX12DrawTextureCaptureUtils::ReadNamedView(ctx.nativeDevice.Get(), nullptr, nullptr, L"ResourceCube6", cubeView) ==
			DX12NamedTextureResult::Resolved && cubeView && cubeView->resource,
			"H7-23 TextureCube array=6 created");
		const auto cd = cubeView->resource->GetDesc();
		H7Require(cd.DepthOrArraySize == 36, "H7-23 TextureCube array=6 produces 36 array slices (6 cubes)");
		H7Require(cubeView->desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY &&
			cubeView->desc.TextureCubeArray.NumCubes == 6,
			"H7-23 TextureCube array=6 SRV has NumCubes=6");
	}

	// 2. copy_desc: mips=0 full mip chain, TextureCube array=2 -> 12 slices, width_multiply=0.7 on 10 -> floor(7.0)=7, on 9 -> floor(6.3)=6, on 8 -> floor(5.6)=5 (vs round=6!).
	{
		ComPtr<ID3D12Resource> srcTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, DX12ModTextureReadState);
		D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> srcHeap;
		H7CheckHr(ctx.nativeDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srcHeap)), "create src srv heap");
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		ctx.nativeDevice->CreateShaderResourceView(DX12WrapperRuntimeUtils::UnwrapResource(srcTex.Get()), &srvDesc,
			srcHeap->GetCPUDescriptorHandleForHeapStart());
		DX12TextureView srcView(ctx.nativeDevice.Get(), DX12WrapperRuntimeUtils::UnwrapResource(srcTex.Get()), srvDesc, srcHeap.Get(), 0);

		ctx.Reset();
		const std::wstring dstName = L"ResourceCopyDescFullMip";
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		auto copied = DX12DrawTextureCaptureUtils::Copy(ctx.nativeDevice.Get(),
			rawList, srcView,
			DX12ModGetReloadGenerationFast(), DX12GraphicsTextureSource::Operation::CopyDesc, &dstName);
		ctx.ExecuteAndWait();
		H7Require(copied && copied->resource, "H7-23 copy_desc with mips=0 & TextureCube array=2 succeeded");
		const auto cd = copied->resource->GetDesc();
		H7Require(cd.Width == 5 && cd.Height == 5,
			"H7-23 width_multiply=0.7 on 8 truncates 5.6 -> 5 (DX11 parity, not llround 6)");
		H7Require(cd.DepthOrArraySize == 12, "H7-23 copy_desc TextureCube array=2 -> 12 slices");
		H7Require(cd.MipLevels == 3, "H7-23 copy_desc mips=0 expands 5x5 to full 3-level mip chain");
	}

	// 3. resolve_msaa from TYPELESS MSAA texture into destination with concrete format=R8G8B8A8_UNORM.
	{
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC msDesc{};
		msDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		msDesc.Width = 4;
		msDesc.Height = 4;
		msDesc.DepthOrArraySize = 1;
		msDesc.MipLevels = 1;
		msDesc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
		msDesc.SampleDesc = { 4, 0 };
		msDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> msTex;
		H7CheckHr(ctx.nativeDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &msDesc,
			DX12ModTextureReadState | D3D12_RESOURCE_STATE_RESOLVE_SOURCE, nullptr, IID_PPV_ARGS(&msTex)), "create typeless msaa");
		D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> msHeap;
		H7CheckHr(ctx.nativeDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&msHeap)), "create ms heap");
		D3D12_SHADER_RESOURCE_VIEW_DESC msSrv{};
		msSrv.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; // intentionally typeless to prove destination format override wins
		msSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
		msSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		DX12TextureView msView(ctx.nativeDevice.Get(), msTex.Get(), msSrv, msHeap.Get(), 0);

		ctx.Reset();
		const std::wstring dstName = L"ResourceResolveTyped";
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		auto resolved = DX12DrawTextureCaptureUtils::Copy(ctx.nativeDevice.Get(),
			rawList, msView,
			DX12ModGetReloadGenerationFast(), DX12GraphicsTextureSource::Operation::ResolveMsaa, &dstName);
		ctx.ExecuteAndWait();
		H7Require(resolved && resolved->resource && resolved->resource->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
			resolved->resource->GetDesc().SampleDesc.Count == 1,
			"H7-23 resolve_msaa resolves typeless MSAA source using destination format override");
	}

	// 4. Large (>64 KiB) non-RW initial-data buffer promoted to UAV must retain its initial bytes!
	{
		H7Require(EnsureLoadedResourceForCommandList(ctx.nativeDevice.Get(), L"ResourceLargeNonRw"),
			"H7-23 loaded 70 KiB buffer");
		ComPtr<ID3D12Resource> uavRes;
		{
			ctx.Reset();
			auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
			AcquireSRWLockExclusive(&gModLock);
			auto it = gLoadedResources.find(L"ResourceLargeNonRw");
			H7Require(it != gLoadedResources.end() && it->second.resource && it->second.byteWidth == 17920u * 4u,
				"H7-23 loaded 70 KiB buffer record");
			H7Require(!it->second.immutableCpuBytes, "H7-23 >64 KiB non-RW buffer has no CPU shadow copy");
			const bool uavOk = EnsureResourceUavLocked(ctx.nativeDevice.Get(), rawList, &it->second,
				4, it->second.byteWidth, true, nullptr, DXGI_FORMAT_R32_UINT, false);
			if (uavOk && it->second.uavResource)
				uavRes = it->second.uavResource;
			ReleaseSRWLockExclusive(&gModLock);
			H7Require(uavOk && uavRes, "H7-23 EnsureResourceUavLocked succeeded for >64 KiB non-RW buffer");
			ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(ctx.nativeDevice.Get(), 17920u * 4u);
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition = { uavRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
			rawList->ResourceBarrier(1, &toCopy);
			rawList->CopyBufferRegion(rb.Get(), 0, uavRes.Get(), 0, 17920u * 4u);
			std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
			rawList->ResourceBarrier(1, &toCopy);
			ctx.ExecuteAndWait();
			void *mapped = nullptr;
			D3D12_RANGE rng{ 0, 17920u * 4u };
			H7CheckHr(rb->Map(0, &rng, &mapped), "map large uav readback");
			const auto *words = static_cast<const uint32_t *>(mapped);
			H7Require(words[0] == 0xCAFEBABEu && words[100] == 0x11223344u && words[17919] == 0xDEADBEEFu,
				"H7-23 >64 KiB non-RW buffer preserved initial data when promoted to UAV");
			D3D12_RANGE empty{ 0, 0 };
			rb->Unmap(0, &empty);
		}
	}

	// 5. Unconditional WIC fallback for non-standard extension (custom_icon.tex without type=).
	{
		std::shared_ptr<const DX12TextureView> wicView;
		const auto res = DX12DrawTextureCaptureUtils::ReadNamedView(
			ctx.nativeDevice.Get(), nullptr, nullptr, L"ResourceWicFallback", wicView);
		H7Require(res == DX12NamedTextureResult::Resolved && wicView && wicView->resource,
			"H7-23 WIC fallback decodes non-standard .tex image file without explicit type=");
		const auto wd = wicView->resource->GetDesc();
		H7Require(wd.Width == 1 && wd.Height == 1, "H7-23 WIC fallback decoded 1x1 texture dimensions");
	}

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-23 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-23 TextureCube array*6, copy_desc/resolve_msaa & Large UAV Init Parity");
}

// ============================================================================
// H7-03: Standalone dispatchindirect in CommandListExecutor & ExecuteDispatches
// ============================================================================
void TestH703StandaloneDispatchIndirectParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_03_dispatchindirect";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const auto iniPath = dir / L"dispatchindirect.ini";
	WriteH7TextFile(iniPath,
		"[ResourceArgs]\n"
		"type = Buffer\n"
		"format = R32_UINT\n"
		"stride = 4\n"
		"data = 3 1 1 2 1 1\n\n"
		"[CommandListIndirect0]\n"
		"dispatchindirect = ResourceArgs, 0\n\n"
		"[CommandListIndirect12]\n"
		"dispatchindirect = ResourceArgs, 12\n\n"
		"[CommandListIndirectUnaligned]\n"
		"dispatchindirect = ResourceArgs, 2\n");
	LoadH7Ini(iniPath, "H7-03 load dispatchindirect.ini");

	// Root signature with a single root UAV (u0).
	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	rp.Descriptor = { 0, 0 };
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> sigBlob, errBlob;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob),
		"H7-03 serialize compute root sig");
	ComPtr<ID3D12RootSignature> csRootSig;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRootSig)), "H7-03 create compute root sig");

	const char *csSrc =
		"RWByteAddressBuffer gOut : register(u0);\n"
		"[numthreads(1,1,1)]\n"
		"void main(uint3 gid : SV_GroupID) {\n"
		"  uint prev;\n"
		"  gOut.InterlockedAdd(0, 1, prev);\n"
		"  gOut.Store((gid.x + 1) * 4, gid.x + 10);\n"
		"}\n";
	ComPtr<ID3DBlob> csBlob = CompileH7Shader(csSrc, "main", "cs_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
	csDesc.pRootSignature = csRootSig.Get();
	csDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(&csPso)), "H7-03 create cs pso");

	// Create UAV counter buffer (64 bytes, zeroed via upload).
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC uavBufDesc{};
	uavBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	uavBufDesc.Width = 64;
	uavBufDesc.Height = 1;
	uavBufDesc.DepthOrArraySize = 1;
	uavBufDesc.MipLevels = 1;
	uavBufDesc.SampleDesc = { 1, 0 };
	uavBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	uavBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> uavBuf;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&uavBuf)), "H7-03 create uav buf");
	const std::vector<uint32_t> zeros(16, 0u);
	ComPtr<ID3D12Resource> zeroUp = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 64, zeros.data());
	ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(ctx.nativeDevice.Get(), 64);

	auto readWords = [&]() -> std::array<uint32_t, 4> {
		ctx.Reset();
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		ID3D12Resource *rawUav = DX12WrapperRuntimeUtils::UnwrapResource(uavBuf.Get());
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { rawUav, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		rawList->ResourceBarrier(1, &b);
		rawList->CopyBufferRegion(rb.Get(), 0, rawUav, 0, 64);
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		rawList->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		void *mapped = nullptr;
		D3D12_RANGE rng{ 0, 64 };
		H7CheckHr(rb->Map(0, &rng, &mapped), "H7-03 map rb");
		std::array<uint32_t, 4> out{};
		std::memcpy(out.data(), mapped, sizeof(out));
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return out;
	};

	// Zero-init UAV buffer -> UNORDERED_ACCESS.
	ctx.Reset();
	ctx.list->CopyBufferRegion(uavBuf.Get(), 0, zeroUp.Get(), 0, 64);
	{
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();

	DX12IaReplacementExecutorCallbacks callbacks{};
	callbacks.dispatch = [](ID3D12GraphicsCommandList *cl, UINT x, UINT y, UINT z) { cl->Dispatch(x, y, z); };
	UINT dispatchCounter = 0;
	static UINT *sCounterPtr = nullptr;
	sCounterPtr = &dispatchCounter;
	callbacks.recordReplacementDispatch = []() {
		if (sCounterPtr)
			++(*sCounterPtr);
	};

	// 1. Offset 0 -> (3, 1, 1) -> adds 3 to word[0] and writes 10, 11, 12 to words[1..3].
	{
		ctx.Reset();
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootSignature(csRootSig.Get());
		ctx.list->SetComputeRootUnorderedAccessView(0, uavBuf->GetGPUVirtualAddress());
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		DX12ModIaReplacement rep;
		std::vector<DX12PendingResourceViewRequest> pending;
		H7Require(RunNamedCommandList(
			ctx.nativeDevice.Get(), rawList, L"CommandListIndirect0", &rep, &pending),
			"H7-03 RunNamedCommandList CommandListIndirect0");
		H7Require(rep.dispatches.size() == 1 && rep.dispatches[0].indirect,
			"H7-03 standalone dispatchindirect queued indirect dispatch");
		DX12IaReplacementDrawExecutor drawExec(rawList, callbacks);
		drawExec.ExecuteDispatches(rep);
		ctx.ExecuteAndWait();
		const auto words = readWords();
		H7Require(dispatchCounter == 1 && words[0] == 3u && words[1] == 10u && words[2] == 11u && words[3] == 12u,
			"H7-03 standalone dispatchindirect offset 0 executed 3 threadgroups on WARP");
	}

	// 2. Offset 12 -> (2, 1, 1) -> adds 2 more (word[0] == 5).
	{
		ctx.Reset();
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootSignature(csRootSig.Get());
		ctx.list->SetComputeRootUnorderedAccessView(0, uavBuf->GetGPUVirtualAddress());
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		DX12ModIaReplacement rep;
		std::vector<DX12PendingResourceViewRequest> pending;
		H7Require(RunNamedCommandList(
			ctx.nativeDevice.Get(), rawList, L"CommandListIndirect12", &rep, &pending),
			"H7-03 RunNamedCommandList CommandListIndirect12");
		H7Require(rep.dispatches.size() == 1 && rep.dispatches[0].indirect,
			"H7-03 standalone dispatchindirect offset 12 queued indirect dispatch");
		DX12IaReplacementDrawExecutor drawExec(rawList, callbacks);
		drawExec.ExecuteDispatches(rep);
		ctx.ExecuteAndWait();
		const auto words = readWords();
		H7Require(dispatchCounter == 2 && words[0] == 5u,
			"H7-03 standalone dispatchindirect offset 12 executed 2 more threadgroups");
	}

	// 3. Unaligned offset 2 -> fails cleanly without queuing broken dispatch.
	{
		ctx.Reset();
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootSignature(csRootSig.Get());
		ctx.list->SetComputeRootUnorderedAccessView(0, uavBuf->GetGPUVirtualAddress());
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		DX12ModIaReplacement rep;
		std::vector<DX12PendingResourceViewRequest> pending;
		RunNamedCommandList(
			ctx.nativeDevice.Get(), rawList, L"CommandListIndirectUnaligned", &rep, &pending);
		H7Require(rep.dispatches.empty(), "H7-03 unaligned dispatchindirect offset rejected cleanly");
		ctx.ExecuteAndWait();
	}

	// 4. Graphics PSO bound (no CS) -> ExecuteDispatches skips indirect dispatch safely (0 debug errors).
	{
		D3D12_ROOT_SIGNATURE_DESC emptyRs{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> ersBlob, eerrBlob;
		H7CheckHr(D3D12SerializeRootSignature(&emptyRs, D3D_ROOT_SIGNATURE_VERSION_1, &ersBlob, &eerrBlob), "H7-03 empty rs");
		ComPtr<ID3D12RootSignature> gfxRs;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, ersBlob->GetBufferPointer(), ersBlob->GetBufferSize(),
			IID_PPV_ARGS(&gfxRs)), "H7-03 gfx rs");
		ComPtr<ID3DBlob> vs = CompileH7Shader(
			"float4 main(uint id : SV_VertexID) : SV_Position { return float4(0,0,0,1); }", "main", "vs_5_0");
		ComPtr<ID3DBlob> ps = CompileH7Shader(
			"float4 main() : SV_Target { return float4(1,0,0,1); }", "main", "ps_5_0");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
		gd.pRootSignature = gfxRs.Get();
		gd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
		gd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gd.SampleMask = UINT_MAX;
		gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 1;
		gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gd.SampleDesc = { 1, 0 };
		ComPtr<ID3D12PipelineState> gfxPso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&gfxPso)), "H7-03 gfx pso");

		ctx.Reset();
		ctx.list->SetPipelineState(gfxPso.Get());
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		DX12ModIaReplacement rep;
		std::vector<DX12PendingResourceViewRequest> pending;
		H7Require(RunNamedCommandList(
			ctx.nativeDevice.Get(), rawList, L"CommandListIndirect0", &rep, &pending),
			"H7-03 queue under gfx pso");
		DX12IaReplacementDrawExecutor drawExec(rawList, callbacks);
		drawExec.ExecuteDispatches(rep);
		ctx.ExecuteAndWait();
		H7Require(dispatchCounter == 2, "H7-03 indirect dispatch skipped cleanly when non-CS PSO is bound");
	}

	sCounterPtr = nullptr;
	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-03 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-03 Standalone dispatchindirect Parity");
}

// ============================================================================
// H7-24: Non-lazy pool bind-flag propagation, UsesMissingTemplate properties & static pool hazards
// ============================================================================
void TestH724NonLazyPoolAndHazardParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_24_pool_bindflags";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1 & 2. Clean INI: non-lazy pool RT bind propagation + FIFO missing-key template property queries + distinct slots (no hazard).
	const auto cleanIni = dir / L"pool_clean.ini";
	WriteH7TextFile(cleanIni,
		"[PoolNonLazy]\n"
		"pool_lazy_initialization = 0\n"
		"pool_size = 2\n"
		"type = Texture2D\n"
		"format = R8G8B8A8_UNORM\n"
		"width = 4\n"
		"height = 4\n\n"
		"[PoolFifoTemplate]\n"
		"pool_index_type = fifo\n"
		"pool_size = 2\n"
		"pool_allocate_on_read = 0\n"
		"type = Texture2D\n"
		"format = R8G8B8A8_UNORM\n"
		"width = 64\n"
		"height = 32\n\n"
		"[Constants]\n"
		"global $miss_w = 0\n"
		"global $miss_h = 0\n"
		"$miss_w = PoolFifoTemplate[999]->width\n"
		"$miss_h = PoolFifoTemplate[999]->height\n\n"
		"[CommandListBindDistinct]\n"
		"ps-t0 = PoolNonLazy[0]\n"
		"o0 = PoolNonLazy[1]\n");

	std::wstring status;
	bool hasWarnings = false, hasErrors = false;
	H7Require(DX12ModRuntimeLoad(cleanIni.c_str(), &status, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
		"H7-24 load pool_clean.ini");
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();
	H7Require(!hasWarnings && !hasErrors, "H7-24 distinct static pool slots emit zero bind hazard warnings");

	// Check propagated RENDER_TARGET bind flag on BOTH materialized non-lazy slots!
	{
		AcquireSRWLockShared(&gModLock);
		const auto it0 = gModResources.find(L"\x1fpoolnonlazy[0]");
		const auto it1 = gModResources.find(L"\x1fpoolnonlazy[1]");
		const bool ok0 = it0 != gModResources.end() &&
			(it0->second.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)) != 0;
		const bool ok1 = it1 != gModResources.end() &&
			(it1->second.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)) != 0;
		ReleaseSRWLockShared(&gModLock);
		H7Require(ok0 && ok1, "H7-24 non-lazy pool slots inherited propagated RENDER_TARGET bind flag");

		ComPtr<ID3D12Resource> rtRes;
		D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
		H7Require(DX12EnsureNamedRenderTargetView(ctx.nativeDevice.Get(), L"\x1fpoolnonlazy[0]",
			rtRes, rtv, rtvHeap, restoreState) && rtRes && rtv.ptr,
			"H7-24 non-lazy pool slot 0 creates valid RTV with propagated bind flag");
	}

	// Check FIFO missing-key UsesMissingTemplate property reads!
	{
		MigotoCommandVmUtils::State vm;
		H7Require(std::fabs(MigotoCommandVmUtils::LookupVariable(vm.Context(), L"$miss_w") - 64.0f) < 0.01f &&
			std::fabs(MigotoCommandVmUtils::LookupVariable(vm.Context(), L"$miss_h") - 32.0f) < 0.01f,
			"H7-24 FIFO missing key honors UsesMissingTemplate declared width/height");
	}

	// 3. Static pool slot bind hazard: ps-t0 = PoolNonLazy[0] + o0 = PoolNonLazy[0] must warn!
	{
		const auto hazardIni = dir / L"pool_hazard.ini";
		WriteH7TextFile(hazardIni,
			"[PoolNonLazy]\n"
			"pool_lazy_initialization = 0\n"
			"pool_size = 2\n"
			"type = Texture2D\n"
			"format = R8G8B8A8_UNORM\n"
			"width = 4\n"
			"height = 4\n\n"
			"[CommandListHazard]\n"
			"ps-t0 = PoolNonLazy[0]\n"
			"o0 = PoolNonLazy[0]\n");
		status.clear();
		hasWarnings = false;
		hasErrors = false;
		H7Require(DX12ModRuntimeLoad(hazardIni.c_str(), &status, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
			"H7-24 load pool_hazard.ini");
		H7Require(hasWarnings && !hasErrors,
			"H7-24 static pool slot simultaneous SRV+RTV emits bind hazard warning");
	}

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-24 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-24 Non-Lazy Pool Bind Flags, Missing Template Props & Static Pool Hazards");
}

// ============================================================================
// H7-16: [Clear*] BindHazards, PropagateResourceBindFlags, content-hash this & draw_3dmigoto_overlay
// ============================================================================
void TestH716ClearSectionsParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_16_clear_sections";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Bind-flag propagation from [ClearRenderTargetView] and bind-hazard audit in [Clear*].
	{
		const auto iniClean = dir / L"clear_clean.ini";
		WriteH7TextFile(iniClean,
			"[ResourceClearUav]\n"
			"type = Texture2D\n"
			"format = R8G8B8A8_UNORM\n"
			"width = 4\n"
			"height = 4\n\n"
			"[ClearRenderTargetView]\n"
			"cs-u0 = ResourceClearUav\n");
		std::wstring status;
		bool hasWarnings = false, hasErrors = false;
		H7Require(DX12ModRuntimeLoad(iniClean.c_str(), &status, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
			"H7-16 load clear_clean.ini");
		H7Require(!hasWarnings && !hasErrors, "H7-16 clean [ClearRenderTargetView] has zero warnings");
		AcquireSRWLockShared(&gModLock);
		const auto it = gModResources.find(L"ResourceClearUav");
		const bool hasUav = it != gModResources.end() &&
			(it->second.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0;
		ReleaseSRWLockShared(&gModLock);
		H7Require(hasUav, "H7-16 PropagateResourceBindFlags propagated UNORDERED_ACCESS from [ClearRenderTargetView]");
	}
	{
		const auto iniHazard = dir / L"clear_hazard.ini";
		WriteH7TextFile(iniHazard,
			"[ResourceClearConflict]\n"
			"type = Texture2D\n"
			"format = R8G8B8A8_UNORM\n"
			"width = 4\n"
			"height = 4\n\n"
			"[ClearRenderTargetView]\n"
			"ps-t0 = ResourceClearConflict\n"
			"o0 = ResourceClearConflict\n");
		std::wstring status;
		bool hasWarnings = false, hasErrors = false;
		H7Require(DX12ModRuntimeLoad(iniHazard.c_str(), &status, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
			"H7-16 load clear_hazard.ini");
		H7Require(hasWarnings && !hasErrors, "H7-16 AuditActionListBindHazards detected conflict inside [ClearRenderTargetView]");
	}

	// 2. [ClearRenderTargetView] checktextureoverride = this matches Texture2D by content hash + draw_3dmigoto_overlay.
	{
		// Bootstrap texture hashing with a dummy TextureOverride first so upload computes content hash.
		const auto bootIni = dir / L"boot.ini";
		WriteH7TextFile(bootIni, "[TextureOverrideBoot]\nhash = 12345678\n");
		LoadH7Ini(bootIni, "H7-16 boot hash tracking");

		ComPtr<ID3D12Resource> rtTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12Resource *rawRt = DX12WrapperRuntimeUtils::UnwrapResource(rtTex.Get());
		DX12MarkTextureHashWanted(rawRt);

		// Upload distinctive pixel pattern so content hash != desc hash.
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
		UINT numRows = 0;
		UINT64 rowBytes = 0, totalBytes = 0;
		const auto td = rawRt->GetDesc();
		ctx.nativeDevice->GetCopyableFootprints(&td, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);
		std::vector<uint8_t> initBytes(static_cast<size_t>(totalBytes), 0u);
		for (UINT y = 0; y < 4; ++y) {
			for (UINT x = 0; x < 4; ++x) {
				uint8_t *px = initBytes.data() + y * fp.Footprint.RowPitch + x * 4;
				px[0] = static_cast<uint8_t>(0x30 + x * 17 + y * 5);
				px[1] = static_cast<uint8_t>(0x70 + y * 23);
				px[2] = 0xC5;
				px[3] = 0xFF;
			}
		}
		ComPtr<ID3D12Resource> upBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), totalBytes, initBytes.data());
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION dstLoc{ rtTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
		dstLoc.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION srcLoc{ upBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		srcLoc.PlacedFootprint = fp;
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		D3D12_RESOURCE_BARRIER toRt{};
		toRt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toRt.Transition = { rtTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &toRt);
		ctx.ExecuteAndWait();
		DX12ReadbackPublishReady();

		uint32_t contentHash = 0;
		H7Require(DX12TryGetTextureHash(rawRt, &contentHash) && contentHash != 0,
			"H7-16 RT texture content hash computed");

		// Create RTV through wrapped device so ClearRenderTargetView sees the descriptor summary.
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-16 create rtv heap");
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

		char hexBuf[16];
		std::snprintf(hexBuf, sizeof(hexBuf), "%08x", contentHash);
		const auto clearIni = dir / L"clear_content_match.ini";
		WriteH7TextFile(clearIni,
			std::string("[Constants]\n") +
			"global $clear_hit = 0\n\n" +
			"[ClearRenderTargetView]\n" +
			"checktextureoverride = this\n" +
			"draw_3dmigoto_overlay\n\n" +
			"[TextureOverrideClearContent]\n" +
			"hash = " + hexBuf + "\n" +
			"$clear_hit = 42\n");
		LoadH7Ini(clearIni, "H7-16 load clear_content_match.ini");

		ctx.Reset();
		const float clearColor[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
		ctx.list->ClearRenderTargetView(rtvHeap->GetCPUDescriptorHandleForHeapStart(), clearColor, 0, nullptr);
		ctx.ExecuteAndWait();

		MigotoCommandVmUtils::State vm;
		H7Require(std::fabs(MigotoCommandVmUtils::LookupVariable(vm.Context(), L"$clear_hit") - 42.0f) < 0.01f,
			"H7-16 [ClearRenderTargetView] checktextureoverride=this matched Texture2D by content hash");
	}

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-16 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-16 Clear* BindHazards, BindFlags, Content-Hash Matching & DrawOverlay Parity");
}

// ============================================================================
// H7-28: DX12DHashGpu cache count leak fix, F10 reload generation retention,
//        uninitialized-first-hash rehash & isolated Live cache
// ============================================================================
void TestH728DHashGpuCacheAndReloadParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_28_dhash_cache";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	auto uploadGradient = [&](ID3D12Resource *wrappedTex, UINT mip, bool rightToLeft) {
		ID3D12Resource *raw = DX12WrapperRuntimeUtils::UnwrapResource(wrappedTex);
		const auto td = raw->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
		UINT numRows = 0;
		UINT64 rowBytes = 0, totalBytes = 0;
		ctx.nativeDevice->GetCopyableFootprints(&td, mip, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);
		std::vector<uint8_t> bytes(static_cast<size_t>(totalBytes), 0u);
		for (UINT y = 0; y < fp.Footprint.Height; ++y) {
			for (UINT x = 0; x < fp.Footprint.Width; ++x) {
				const uint8_t v = rightToLeft ?
					static_cast<uint8_t>(255u - (x * 255u) / (fp.Footprint.Width > 1 ? fp.Footprint.Width - 1u : 1u)) :
					static_cast<uint8_t>((x * 255u) / (fp.Footprint.Width > 1 ? fp.Footprint.Width - 1u : 1u));
				uint8_t *px = bytes.data() + y * fp.Footprint.RowPitch + x * 4;
				px[0] = v; px[1] = v; px[2] = v; px[3] = 255;
			}
		}
		ComPtr<ID3D12Resource> up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), totalBytes, bytes.data());
		ctx.Reset();
		D3D12_RESOURCE_BARRIER toDst{};
		toDst.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toDst.Transition = { wrappedTex, mip,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST };
		ctx.list->ResourceBarrier(1, &toDst);
		D3D12_TEXTURE_COPY_LOCATION dstLoc{ wrappedTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
		dstLoc.SubresourceIndex = mip;
		D3D12_TEXTURE_COPY_LOCATION srcLoc{ up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		srcLoc.PlacedFootprint = fp;
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		std::swap(toDst.Transition.StateBefore, toDst.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &toDst);
		ctx.ExecuteAndWait();
	};

	// 1. gDHashCacheCount leak fix: insert ONLY via DX12DHashGetForTexture -> ForgetResource must erase it!
	{
		DX12DHashSetActive(false);
		DX12DHashClearCache();
		ComPtr<ID3D12Resource> untracked = CreateH7Texture2D(ctx.wrappedDevice.Get(), 16, 16,
			DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		uploadGradient(untracked.Get(), 0, true);
		uint64_t h = 0;
		H7Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), untracked.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &h, 0, 1, DX12DHashReadPolicy::Cached),
			"H7-28 untracked texture hash succeeded");
		H7Require(h == UINT64_MAX, "H7-28 right-to-left gradient produces UINT64_MAX dHash");
		uint64_t gen = 0;
		std::vector<uint64_t> subs;
		H7Require(DX12DHashGetUploadStateSnapshot(untracked.Get(), &gen, &subs),
			"H7-28 entry present in cache after GetForTexture");
		DX12DHashForgetResource(DX12WrapperRuntimeUtils::UnwrapResource(untracked.Get()));
		H7Require(!DX12DHashGetUploadStateSnapshot(untracked.Get(), &gen, &subs),
			"H7-28 ForgetResource actually erased GetForTexture-inserted entry (gDHashCacheCount updated)");
	}

	// 2. F10 reload preserves upload generations + 3. pre-init hash rehashes on first upload + 4. isolated Live cache.
	{
		DX12DHashSetActive(true);
		DX12DHashClearCache();
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC md{};
		md.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		md.Width = 16; md.Height = 16; md.DepthOrArraySize = 1; md.MipLevels = 2;
		md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		md.SampleDesc = { 1, 0 };
		ComPtr<ID3D12Resource> mipTex;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &md,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&mipTex)), "H7-28 create mipTex");

		// Hash while completely uninitialized (gen == 0).
		uint64_t preInitHash = 0;
		H7Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &preInitHash, 1, 1, DX12DHashReadPolicy::Cached),
			"H7-28 hash before first upload");

		// Upload ONLY mip 1 with right-to-left gradient (UINT64_MAX).
		uploadGradient(mipTex.Get(), 1, true);

		// Even with allowRehash=false, pre-init hash (gen 0) must re-hash once texture gets its first upload!
		uint64_t afterFirstInit = 0;
		H7Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &afterFirstInit, 1, 1, DX12DHashReadPolicy::Cached),
			"H7-28 hash after first upload with allowRehash=false");
		H7Require(afterFirstInit == UINT64_MAX,
			"H7-28 first real upload invalidates pre-init gen=0 cached hash even when allowRehash=false");

		// Overwrite mip 1 with L->R gradient (0) — allowRehash=false keeps cached UINT64_MAX, while Live sees 0 (and caches it separately!).
		uploadGradient(mipTex.Get(), 1, false);
		uint64_t live1 = 123, live2 = 456, cachedStill = 0;
		H7Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &live1, 1, 1, DX12DHashReadPolicy::Live),
			"H7-28 Live read 1");
		H7Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &live2, 1, 1, DX12DHashReadPolicy::Live),
			"H7-28 Live read 2 (same gen cache hit)");
		H7Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &cachedStill, 1, 1, DX12DHashReadPolicy::Cached),
			"H7-28 Cached read after Live");
		H7Require(live1 != UINT64_MAX && live1 == live2 && cachedStill == UINT64_MAX,
			"H7-28 Live cache returns consistent fresh hash without clobbering Cached entry");

		// Perform F10 reload — upload generations (mip0=0, mip1>0) MUST survive reload!
		const auto reloadIni = dir / L"reload.ini";
		WriteH7TextFile(reloadIni, "[Constants]\n");
		LoadH7Ini(reloadIni, "H7-28 F10 reload");

		uint64_t genAfterReload = 0;
		std::vector<uint64_t> subsAfterReload;
		H7Require(DX12DHashGetUploadStateSnapshot(mipTex.Get(), &genAfterReload, &subsAfterReload) &&
			subsAfterReload.size() == 2 && subsAfterReload[0] == 0 && subsAfterReload[1] > 0,
			"H7-28 F10 reload preserved per-subresource upload generations (mip0=0, mip1>0)");
	}

	DX12DHashSetActive(false);
	DX12DHashClearCache();
	DX12DHashResetDeviceContext();
	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-28 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-28 DHash Cache Leak, Reload Retention, Pre-Init Rehash & Live Cache Parity");
}

// ============================================================================
// H7-29: track_region_hashes F10 reload resilience & computeResources in region_hash
// ============================================================================
void TestH729RegionHashReloadAndModBuffersParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_29_region_hash";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const auto iniPath = dir / L"region_hash.ini";
	WriteH7TextFile(iniPath,
		"[Rendering]\n"
		"track_region_hashes = 1\n\n"
		"[TextureOverrideRegionBoot]\n"
		"hash = deadbeef\n\n"
		"[Constants]\n"
		"global $mod_cs_hash = 0\n\n"
		"[ResourceModRegionBuf]\n"
		"type = Buffer\n"
		"format = R32_UINT\n"
		"stride = 4\n"
		"data = 11 22 33 44 55 66 77 88\n\n"
		"[CommandListHashModCs]\n"
		"cs-t0 = ResourceModRegionBuf\n"
		"$mod_cs_hash = cs-t0->HashRegion(0, 16)\n");
	LoadH7Ini(iniPath, "H7-29 load region_hash.ini");

	// 1. Upload a static DEFAULT buffer while track_region_hashes=1, reload INI (F10),
	//    and verify DX12ComputeOrCachedBufferRegionCrc32c STILL computes the exact CRC32C!
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC bd{};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = 64; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
	bd.SampleDesc = { 1, 0 };
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> defBuf;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&defBuf)), "H7-29 create default buf");
	const std::array<uint32_t, 16> payload = {
		0x10203040u, 0x50607080u, 0x90A0B0C0u, 0xD0E0F001u,
		1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12
	};
	ComPtr<ID3D12Resource> upBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 64, payload.data());
	ctx.Reset();
	ctx.list->CopyBufferRegion(defBuf.Get(), 0, upBuf.Get(), 0, 64);
	{
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { defBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();

	const D3D12_GPU_VIRTUAL_ADDRESS va = defBuf->GetGPUVirtualAddress();
	uint32_t crcBefore = 0;
	H7Require(DX12ComputeOrCachedBufferRegionCrc32c(va, 0, 16, &crcBefore) && crcBefore != 0,
		"H7-29 region CRC computed before F10 reload");

	// Simulate F10 reload with track_region_hashes still enabled!
	LoadH7Ini(iniPath, "H7-29 F10 reload");

	uint32_t crcAfter = 0;
	H7Require(DX12ComputeOrCachedBufferRegionCrc32c(va, 0, 16, &crcAfter) && crcAfter == crcBefore,
		"H7-29 DEFAULT buffer region CRC preserved across F10 reload");

	// 2. cs-t0 = ResourceModRegionBuf followed by cs-t0->region_hash(0, 16) must read mod computeResources!
	{
		ctx.Reset();
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));
		DX12ModIaReplacement rep;
		std::vector<DX12PendingResourceViewRequest> pending;
		RunNamedCommandList(ctx.nativeDevice.Get(), rawList, L"CommandListHashModCs", &rep, &pending);
		ctx.ExecuteAndWait();

		const std::array<uint32_t, 4> expectedWords = { 11u, 22u, 33u, 44u };
		const uint32_t expectedCrc = crc32c_append(0, reinterpret_cast<const uint8_t *>(expectedWords.data()), sizeof(expectedWords));
		MigotoCommandVmUtils::State vm;
		const float got = static_cast<float>(MigotoCommandVmUtils::LookupVariable(vm.Context(), L"$mod_cs_hash"));
		migoto::BufferHashQuery q{};
		q.kind = migoto::BufferRegionHashKind::RegionHash;
		q.args[0] = 0.0;
		q.args[1] = 16.0;
		const float direct = DX12EvaluateBufferRegionOrSpatialHash(ctx.nativeDevice.Get(), rawList, nullptr, nullptr,
			L"ResourceModRegionBuf", {}, q, nullptr, nullptr);
		H7Require(got != ResourcePropertyResult::RESOURCE_NOT_FOUND && got == direct && expectedCrc != 0,
			"H7-29 cs-t0->region_hash honors mod-overridden computeResources binding");
	}

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-29 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-29 Region Hash Reload Resilience & Mod Compute Buffer Hashing Parity");
}

// ============================================================================
// H7-19: DX12ModAdjustUavDesc scoped strictly to VLR-resized buffers + exactHashRules
// ============================================================================
void TestH719ScopedVlrUavExpansionParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_19_vlr_uav_scope";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Compute exact DX11-style desc hash for a 64-byte DEFAULT UAV buffer.
	D3D12_RESOURCE_DESC targetDesc{};
	targetDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	targetDesc.Width = 64;
	targetDesc.Height = 1;
	targetDesc.DepthOrArraySize = 1;
	targetDesc.MipLevels = 1;
	targetDesc.SampleDesc = { 1, 0 };
	targetDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	targetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const uint32_t exactHash = DX12TextureHashUtils::Dx11StyleBufferDescHash(
		targetDesc, static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT), 0);
	H7Require(exactHash != 0, "H7-19 computed exact buffer desc hash");

	char hexBuf[16];
	std::snprintf(hexBuf, sizeof(hexBuf), "%08x", exactHash);
	const auto iniPath = dir / L"vlr_exact_scope.ini";
	WriteH7TextFile(iniPath,
		std::string("[TextureOverrideExactVlr]\n") +
		"hash = " + hexBuf + "\n" +
		"override_byte_stride = 16\n" +
		"override_vertex_count = 16\n" +
		"uav_byte_stride = 16\n");
	LoadH7Ini(iniPath, "H7-19 load vlr_exact_scope.ini");

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };

	// 1. Buffer matching exactHashRules gets resized 64 -> 256 AND its UAV expands 4 -> 16!
	ComPtr<ID3D12Resource> resizedBuf;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &targetDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resizedBuf)), "H7-19 create resized buf");
	H7Require(resizedBuf->GetDesc().Width == 256, "H7-19 exact-hash VLR resized buffer 64 -> 256");
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav.Format = DXGI_FORMAT_UNKNOWN;
		uav.Buffer.FirstElement = 0;
		uav.Buffer.NumElements = 4;
		uav.Buffer.StructureByteStride = 16;
		auto *rawResized = DX12WrapperRuntimeUtils::UnwrapResource(resizedBuf.Get());
		H7Require(DX12ModAdjustUavDesc(rawResized, &uav, "H7-19_exact") && uav.Buffer.NumElements == 16,
			"H7-19 exact-hash VLR resized buffer expanded UAV 4 -> 16");
		UINT64 expandedW = 0;
		H7Require(DX12ModResolveExpandedPreSkinBufferWidth(rawResized, 16, &expandedW) && expandedW == 256,
			"H7-19 DX12ModResolveExpandedPreSkinBufferWidth honors exactHashRules");
	}

	// 2. Unrelated large 4096-byte buffer (NOT resized by VLR!) must NOT have its 4-element UAV over-expanded!
	D3D12_RESOURCE_DESC unrelatedDesc = targetDesc;
	unrelatedDesc.Width = 4096;
	ComPtr<ID3D12Resource> unrelatedBuf;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &unrelatedDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&unrelatedBuf)), "H7-19 create unrelated buf");
	H7Require(unrelatedBuf->GetDesc().Width == 4096, "H7-19 unrelated buffer stayed 4096 bytes");
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav.Format = DXGI_FORMAT_UNKNOWN;
		uav.Buffer.FirstElement = 0;
		uav.Buffer.NumElements = 4;
		uav.Buffer.StructureByteStride = 16;
		auto *rawUnrelated = DX12WrapperRuntimeUtils::UnwrapResource(unrelatedBuf.Get());
		H7Require(!DX12ModAdjustUavDesc(rawUnrelated, &uav, "H7-19_unrelated") && uav.Buffer.NumElements == 4,
			"H7-19 unrelated large buffer UAV was NOT over-expanded");
	}

	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-19 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-19 Scoped VLR UAV Expansion & Exact-Hash Rules Parity");
}

void UploadH7PatternTexture2DRgba8(H7GpuContext &ctx, ID3D12Resource *dstTex, UINT w, UINT h,
	bool horizontalGradient, D3D12_RESOURCE_STATES afterState)
{
	const UINT rowPitch = (w * 4u + 255u) & ~255u;
	std::vector<uint8_t> pixels(static_cast<size_t>(rowPitch) * h, 0);
	for (UINT y = 0; y < h; ++y) {
		for (UINT x = 0; x < w; ++x) {
			uint8_t *p = pixels.data() + static_cast<size_t>(y) * rowPitch + static_cast<size_t>(x) * 4u;
			if (horizontalGradient) {
				const uint8_t v = static_cast<uint8_t>((x * 255u) / (w > 1 ? w - 1 : 1));
				p[0] = v;
				p[1] = static_cast<uint8_t>(255u - v);
				p[2] = (x < w / 2) ? 20u : 230u;
				p[3] = 255u;
			} else {
				const uint8_t v = static_cast<uint8_t>((y * 255u) / (h > 1 ? h - 1 : 1));
				p[0] = (y < h / 2) ? 240u : 15u;
				p[1] = v;
				p[2] = static_cast<uint8_t>(255u - v);
				p[3] = 255u;
			}
		}
	}
	ComPtr<ID3D12Resource> upload = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), pixels.size(), pixels.data());
	ctx.Reset();
	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = dstTex;
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dstLoc.SubresourceIndex = 0;
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = upload.Get();
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	srcLoc.PlacedFootprint.Offset = 0;
	srcLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srcLoc.PlacedFootprint.Footprint.Width = w;
	srcLoc.PlacedFootprint.Footprint.Height = h;
	srcLoc.PlacedFootprint.Footprint.Depth = 1;
	srcLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;
	ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
	if (afterState != D3D12_RESOURCE_STATE_COPY_DEST) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = dstTex;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		b.Transition.StateAfter = afterState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();
}

std::string ExtractJsonStringField(const std::string &json, size_t startPos, const std::string &key)
{
	const std::string needle = "\"" + key + "\":\"";
	const size_t pos = json.find(needle, startPos);
	if (pos == std::string::npos)
		return {};
	const size_t begin = pos + needle.size();
	const size_t end = json.find('"', begin);
	if (end == std::string::npos)
		return {};
	return json.substr(begin, end - begin);
}

void TestH756McpTextureDHashMultiSlotParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	DX12Mcp::LiveStop();

	const UINT texW = 32, texH = 32;
	ComPtr<ID3D12Resource> tex0 = CreateH7Texture2D(ctx.wrappedDevice.Get(), texW, texH,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	ComPtr<ID3D12Resource> tex2 = CreateH7Texture2D(ctx.wrappedDevice.Get(), texW, texH,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadH7PatternTexture2DRgba8(ctx, tex0.Get(), texW, texH, true, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadH7PatternTexture2DRgba8(ctx, tex2.Get(), texW, texH, false, D3D12_RESOURCE_STATE_COPY_DEST);

	const uint32_t bufData[4] = { 1, 2, 3, 4 };
	ComPtr<ID3D12Resource> buf1 = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(bufData), bufData);

	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 16, 16,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
	rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtvHeapDesc.NumDescriptors = 1;
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-56 RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
	srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	srvHeapDesc.NumDescriptors = 3;
	srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "H7-56 SRV heap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto srvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();

	D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
	texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	texSrv.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(tex0.Get(), &texSrv, srvCpu);

	D3D12_SHADER_RESOURCE_VIEW_DESC bufSrv{};
	bufSrv.Format = DXGI_FORMAT_R32_UINT;
	bufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	bufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	bufSrv.Buffer.FirstElement = 0;
	bufSrv.Buffer.NumElements = 4;
	D3D12_CPU_DESCRIPTOR_HANDLE srvCpu1{ srvCpu.ptr + srvInc };
	ctx.wrappedDevice->CreateShaderResourceView(buf1.Get(), &bufSrv, srvCpu1);

	D3D12_CPU_DESCRIPTOR_HANDLE srvCpu2{ srvCpu.ptr + 2 * srvInc };
	ctx.wrappedDevice->CreateShaderResourceView(tex2.Get(), &texSrv, srvCpu2);

	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 3;
	srvRange.BaseShaderRegister = 0;
	srvRange.RegisterSpace = 0;
	srvRange.OffsetInDescriptorsFromTableStart = 0;
	D3D12_ROOT_PARAMETER rootParam{};
	rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParam.DescriptorTable.NumDescriptorRanges = 1;
	rootParam.DescriptorTable.pDescriptorRanges = &srvRange;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.NumParameters = 1;
	rsDesc.pParameters = &rootParam;
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-56 serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-56 create RS");

	const char *vsSrc = R"(
		float4 main(uint id : SV_VertexID) : SV_Position {
			float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
			return float4(p, 0.0, 1.0);
		}
	)";
	const char *psSrc = R"(
		Texture2D<float4> t0 : register(t0);
		Buffer<uint> t1 : register(t1);
		Texture2D<float4> t2 : register(t2);
		float4 main() : SV_Target {
			return t0.Load(int3(0, 0, 0)) + t2.Load(int3(0, 0, 0)) + float(t1[0]) * 0.001;
		}
	)";
	auto vs = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto ps = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = rs.Get();
	psoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	psoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "H7-56 create PSO");

	const uint16_t indices[3] = { 0, 1, 2 };
	ComPtr<ID3D12Resource> ib = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(indices), indices);
	const D3D12_INDEX_BUFFER_VIEW ibv{ ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT };

	// 1. Arm multi-slot TEXTURE_DHASH for slots 0,1,2,3 (0=Tex2D, 1=Buffer, 2=Tex2D, 3=Unbound)
	const std::string arm1 = DX12Mcp::DispatchForAudit("TEXTURE_DHASH\tdraw_indexed\t0,1,2,3\t0\t1\t5\t0\t0");
	const size_t idPos1 = arm1.find("\"capture_id\":");
	H7Require(idPos1 != std::string::npos && arm1.find("\"state\":\"searching\"") != std::string::npos,
		"H7-56 TEXTURE_DHASH 0,1,2,3 armed");
	const UINT64 capId1 = std::strtoull(arm1.c_str() + idPos1 + 13, nullptr, 10);

	ctx.Reset();
	D3D12_RESOURCE_BARRIER toSrv[2]{};
	toSrv[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	toSrv[0].Transition = { tex0.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
	toSrv[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	toSrv[1].Transition = { tex2.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
	ctx.list->ResourceBarrier(2, toSrv);

	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetPipelineState(pso.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	D3D12_VIEWPORT vp{ 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
	D3D12_RECT sc{ 0, 0, 16, 16 };
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetIndexBuffer(&ibv);
	ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();

	const std::string status1 = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId1));
	if (status1.find("\"state\":\"ready\"") == std::string::npos)
		std::fprintf(stderr, "H7-56 status1=%s\n", status1.c_str());
	H7Require(status1.find("\"state\":\"ready\"") != std::string::npos, "H7-56 multi-slot capture reached ready");
	H7Require(status1.find("\"slot\":0,") != std::string::npos, "H7-56 top-level slot is lowest captured slot (0)");
	const size_t slotsPos = status1.find("\"slots\":[");
	H7Require(slotsPos != std::string::npos, "H7-56 status includes slots array");

	const size_t s0Pos = status1.find("{\"slot\":0,", slotsPos);
	const size_t s1Pos = status1.find("{\"slot\":1,", slotsPos);
	const size_t s2Pos = status1.find("{\"slot\":2,", slotsPos);
	const size_t s3Pos = status1.find("{\"slot\":3,", slotsPos);
	H7Require(s0Pos != std::string::npos && s1Pos != std::string::npos &&
		s2Pos != std::string::npos && s3Pos != std::string::npos,
		"H7-56 all 4 requested slots reported in slots array");

	const std::string s0State = ExtractJsonStringField(status1, s0Pos, "state");
	const std::string s0Hash = ExtractJsonStringField(status1, s0Pos, "dhash");
	const std::string s1State = ExtractJsonStringField(status1, s1Pos, "state");
	const std::string s2State = ExtractJsonStringField(status1, s2Pos, "state");
	const std::string s2Hash = ExtractJsonStringField(status1, s2Pos, "dhash");
	const std::string s3State = ExtractJsonStringField(status1, s3Pos, "state");
	const std::string topHash = ExtractJsonStringField(status1, 0, "dhash");

	H7Require(s0State == "ready" && s0Hash.size() == 16, "H7-56 slot 0 ready with 64-bit dHash");
	H7Require(s1State == "not_texture2d", "H7-56 slot 1 buffer SRV reported as not_texture2d");
	H7Require(s2State == "ready" && s2Hash.size() == 16, "H7-56 slot 2 ready with 64-bit dHash");
	H7Require(s0Hash != s2Hash, "H7-56 distinct textures in slots 0 and 2 produce distinct dHashes");
	H7Require(s3State == "unbound", "H7-56 unbound slot 3 reported as unbound");
	H7Require(topHash == s0Hash, "H7-56 top-level backward-compatible dhash matches lowest captured slot");

	// 2. Duplicate / reversed slot list ("2,0,2") deduplicates and matches previous hashes cleanly
	const std::string arm2 = DX12Mcp::DispatchForAudit("TEXTURE_DHASH\tdraw_indexed\t2,0,2\t0\t1\t5\t0\t0");
	const size_t idPos2 = arm2.find("\"capture_id\":");
	H7Require(idPos2 != std::string::npos, "H7-56 TEXTURE_DHASH 2,0,2 armed");
	const UINT64 capId2 = std::strtoull(arm2.c_str() + idPos2 + 13, nullptr, 10);

	ctx.Reset();
	// Re-observe SRV state on fresh recording via COPY_SOURCE -> PIXEL_SHADER_RESOURCE roundtrip
	D3D12_RESOURCE_BARRIER bounceA[2]{};
	bounceA[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	bounceA[0].Transition = { tex0.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE };
	bounceA[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	bounceA[1].Transition = { tex2.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE };
	ctx.list->ResourceBarrier(2, bounceA);
	D3D12_RESOURCE_BARRIER bounceB[2] = { bounceA[0], bounceA[1] };
	std::swap(bounceB[0].Transition.StateBefore, bounceB[0].Transition.StateAfter);
	std::swap(bounceB[1].Transition.StateBefore, bounceB[1].Transition.StateAfter);
	ctx.list->ResourceBarrier(2, bounceB);
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetPipelineState(pso.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetIndexBuffer(&ibv);
	ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();

	const std::string status2 = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId2));
	H7Require(status2.find("\"state\":\"ready\"") != std::string::npos, "H7-56 dedup multi-slot capture ready");
	const size_t slotsPos2 = status2.find("\"slots\":[");
	H7Require(slotsPos2 != std::string::npos, "H7-56 dedup capture has slots array");
	const size_t d2Pos = status2.find("{\"slot\":2,", slotsPos2);
	const size_t d0Pos = status2.find("{\"slot\":0,", slotsPos2);
	H7Require(d2Pos != std::string::npos && d0Pos != std::string::npos && d2Pos < d0Pos,
		"H7-56 preserves requested slot order (2 before 0)");
	H7Require(status2.find("{\"slot\":2,", d2Pos + 1) == std::string::npos,
		"H7-56 deduplicates repeated slot 2");
	H7Require(ExtractJsonStringField(status2, d2Pos, "dhash") == s2Hash &&
		ExtractJsonStringField(status2, d0Pos, "dhash") == s0Hash,
		"H7-56 dedup capture hashes match first capture identically");
	H7Require(status2.find("\"slot\":0,") != std::string::npos &&
		ExtractJsonStringField(status2, 0, "dhash") == s0Hash,
		"H7-56 top-level slot/dhash still picks lowest captured slot (0)");

	DX12Mcp::LiveStop();
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-56 zero D3D12 debug layer errors");
	std::puts("PASS DX12 H7-56 MCP TEXTURE_DHASH True Multi-Slot Capture Parity");
}

bool ContainsColumnMarkers(std::string_view text)
{
	for (char ch : text) {
		const unsigned char u = static_cast<unsigned char>(ch);
		if (u >= DX12ProfilingLayout::kColumnMark &&
			u < DX12ProfilingLayout::kColumnMark + DX12ProfilingLayout::kColumnCount)
			return true;
	}
	return false;
}

void TestH751ProfilingPlainExportParity(ID3D12Device *device)
{
	(void)device;
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_51_prof_plain";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	if (DX12ProfilingHud::IsFrozen())
		DX12ProfilingHud::ToggleFreeze();
	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Overview);

	// 1. Construct a multi-column report containing real 0x01/0x02/0x03 markers
	// including empty middle column, leading col1-only line, and trailing empty marker.
	const std::string taggedReport =
		"Header Full Width\n"
		"\x01" "ColA" "\x02" "ColB" "\x03" "ColC\n"
		"\x01" "LeftOnly" "\x02" "\x03" "RightOnly\n"
		"\x02" "MidOnly\n"
		"\x01" "Trail" "\x02\n";
	const std::string expectedPlain =
		"Header Full Width\n"
		"ColA | ColB | ColC\n"
		"LeftOnly | RightOnly\n"
		"MidOnly\n"
		"Trail\n";

	DX12ProfilingHud::Publish(taggedReport.data(), taggedReport.size());

	// Overlay transport CopyCurrentReport MUST still keep raw markers intact.
	char rawCopy[DX12ProfilingHud::kTextBytes]{};
	const size_t rawLen = DX12ProfilingHud::CopyCurrentReport(rawCopy, sizeof(rawCopy));
	H7Require(rawLen == taggedReport.size() && std::string_view(rawCopy, rawLen) == taggedReport,
		"H7-51 CopyCurrentReport preserves raw column markers for NativeOverlay renderer");

	// 2. MCP PROFILE returns stripped plain text with zero 0x01/0x02/0x03 control bytes.
	const std::string mcpProf = DX12Mcp::DispatchForAudit("PROFILE");
	H7Require(mcpProf.find("ColA | ColB | ColC") != std::string::npos &&
		mcpProf.find("LeftOnly | RightOnly") != std::string::npos &&
		mcpProf.find("MidOnly") != std::string::npos &&
		mcpProf.find("Trail\\u000a") != std::string::npos,
		"H7-51 MCP PROFILE formats column segments cleanly");
	H7Require(!ContainsColumnMarkers(mcpProf) &&
		mcpProf.find("\\u0001") == std::string::npos &&
		mcpProf.find("\\u0002") == std::string::npos &&
		mcpProf.find("\\u0003") == std::string::npos,
		"H7-51 MCP PROFILE contains zero column marker control bytes or JSON escapes");

	// 3. MCP PROFILE_BEGIN / PROFILE_META / PROFILE_READ stream exact stripped plain text.
	const std::string profBegin = DX12Mcp::DispatchForAudit("PROFILE_BEGIN");
	const size_t snapPos = profBegin.find("\"snapshot_id\":");
	const size_t bytesPos = profBegin.find("\"bytes\":");
	H7Require(snapPos != std::string::npos && bytesPos != std::string::npos,
		"H7-51 MCP PROFILE_BEGIN returns metadata");
	const UINT64 snapId = std::strtoull(profBegin.c_str() + snapPos + 14, nullptr, 10);
	const UINT64 totalBytes = std::strtoull(profBegin.c_str() + bytesPos + 8, nullptr, 10);
	H7Require(totalBytes == expectedPlain.size(), "H7-51 PROFILE_BEGIN total_bytes matches stripped length");
	const std::string profRead = DX12Mcp::DispatchForAudit(
		"PROFILE_READ\t" + std::to_string(snapId) + "\t0\t" + std::to_string(totalBytes));
	H7Require(profRead.size() == 1 + expectedPlain.size() && profRead[0] == 'B' &&
		profRead.substr(1) == expectedPlain && !ContainsColumnMarkers(profRead),
		"H7-51 PROFILE_READ returns exact stripped plain text");

	// 4. F12 freeze log export strips markers from both synthetic & real DX12ProfilingText::Format output.
	DX12DiagLog::SetUnbuffered(true);
	H7Require(DX12DiagLog::ApplyVerbosity(migoto::LogVerbosity::INFO, dir.c_str()),
		"H7-51 open temp diag log");
	DX12UiActions::HandleProfilingHudFreeze();
	H7Require(DX12ProfilingHud::IsFrozen(), "H7-51 freeze toggled on");
	DX12DiagLog::Close();
	{
		std::ifstream ifs(dir / "d3d12_log.txt", std::ios::binary);
		const std::string logText((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
		H7Require(logText.find("ColA | ColB | ColC") != std::string::npos &&
			logText.find("LeftOnly | RightOnly") != std::string::npos &&
			!ContainsColumnMarkers(logText),
			"H7-51 F12 freeze log contains clean stripped text with zero column markers");
	}
	DX12UiActions::HandleProfilingHudFreeze(); // unfreeze

	// Also verify real DX12ProfilingText::Format(Mode::Overview) output has markers before stripping
	// and zero markers after exporting through MCP PROFILE_BEGIN/READ.
	DX12ProfilingWindow win{};
	win.frames = 60;
	win.frameIntervalUs = 1000000;
	char realFormatted[DX12ProfilingHud::kTextBytes]{};
	const size_t realLen = DX12ProfilingText::Format(
		realFormatted, sizeof(realFormatted), DX12ProfilingHud::Mode::Overview, win, nullptr, 0);
	H7Require(realLen > 0 && ContainsColumnMarkers(std::string_view(realFormatted, realLen)),
		"H7-51 real Overview HUD report emits internal column markers");
	DX12ProfilingHud::Publish(realFormatted, realLen);
	const std::string realBegin = DX12Mcp::DispatchForAudit("PROFILE_BEGIN");
	const size_t realSnapPos = realBegin.find("\"snapshot_id\":");
	const size_t realBytesPos = realBegin.find("\"bytes\":");
	H7Require(realSnapPos != std::string::npos && realBytesPos != std::string::npos,
		"H7-51 real Detailed PROFILE_BEGIN succeeds");
	const UINT64 realSnapId = std::strtoull(realBegin.c_str() + realSnapPos + 14, nullptr, 10);
	const UINT64 realTotalBytes = std::strtoull(realBegin.c_str() + realBytesPos + 8, nullptr, 10);
	H7Require(realTotalBytes > 0 && realTotalBytes < realLen + 1024, "H7-51 real Detailed total_bytes valid");
	const std::string realRead = DX12Mcp::DispatchForAudit(
		"PROFILE_READ\t" + std::to_string(realSnapId) + "\t0\t" + std::to_string(realTotalBytes));
	H7Require(realRead.size() == 1 + realTotalBytes && realRead[0] == 'B' &&
		!ContainsColumnMarkers(realRead.substr(1)),
		"H7-51 real Detailed HUD export through MCP contains zero column marker bytes");

	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
	DX12DiagLog::SetUnbuffered(false);
	DX12DiagLog::ApplyVerbosity(migoto::LogVerbosity::DISABLED);
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-51 Profiling HUD Plain-Text Export & Column-Marker Stripping Parity");
}

UINT64 FindShaderIdByHashInCatalog(const std::string &catalogJson, const std::string &hashHex)
{
	const std::string hashNeedle = "\"hash\":\"" + hashHex + "\"";
	const size_t hashPos = catalogJson.find(hashNeedle);
	if (hashPos == std::string::npos)
		return 0;
	const size_t idPos = catalogJson.rfind("\"shader_id\":", hashPos);
	if (idPos == std::string::npos)
		return 0;
	return std::strtoull(catalogJson.c_str() + idPos + 12, nullptr, 10);
}

void TestH758McpShadersAndLiveArmParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	DX12Mcp::LiveStop();

	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_58_mcp";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Load minimal INI with a TextureOverride so buffer upload content caching is active for hash=<hex32>.
	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ofstream ofs(iniPath, std::ios::binary);
		ofs << "[Constants]\n"
			<< "[TextureOverrideH758Dummy]\n"
			<< "hash = 01020304\n";
	}
	DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();

	// Graphics RS: 1 SRV table (t0)
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER gfxParam{};
	gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParam.DescriptorTable.NumDescriptorRanges = 1;
	gfxParam.DescriptorTable.pDescriptorRanges = &srvRange;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{};
	gfxRsDesc.NumParameters = 1;
	gfxRsDesc.pParameters = &gfxParam;
	gfxRsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> gfxRsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &rsErr), "H7-58 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&gfxRs)), "H7-58 create gfx RS");

	const char *vsSrc = R"(
		struct VSIn { float4 pos : POSITION; };
		float4 main(VSIn i) : SV_Position { return i.pos; }
	)";
	const char *psSrc = R"(
		Texture2D<float4> t0 : register(t0);
		float4 main() : SV_Target { return t0.Load(int3(0, 0, 0)); }
	)";
	const char *csSrc = R"(
		RWByteAddressBuffer u0 : register(u0);
		[numthreads(1, 1, 1)]
		void main() { u0.Store(0, 0xCAFEBABEu); }
	)";
	auto vs = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto ps = CompileH7Shader(psSrc, "main", "ps_5_0");
	auto cs = CompileH7Shader(csSrc, "main", "cs_5_0");

	D3D12_INPUT_ELEMENT_DESC ieDesc{};
	ieDesc.SemanticName = "POSITION";
	ieDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	ieDesc.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxPsoDesc{};
	gfxPsoDesc.pRootSignature = gfxRs.Get();
	gfxPsoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	gfxPsoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
	gfxPsoDesc.InputLayout = { &ieDesc, 1 };
	gfxPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gfxPsoDesc.SampleMask = UINT_MAX;
	gfxPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gfxPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gfxPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gfxPsoDesc.NumRenderTargets = 1;
	gfxPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gfxPsoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> gfxPso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gfxPsoDesc, IID_PPV_ARGS(&gfxPso)), "H7-58 gfx PSO");

	// 1. SHADERS stable monotonic shader IDs: snapshot VS & PS IDs before creating CS PSO
	DX12PsoShaderInfo gfxInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(gfxPso.Get()), &gfxInfo) &&
		gfxInfo.hasVS && gfxInfo.hasPS, "H7-58 gfx PSO shader info available");
	const std::string vsHashHex = HexHash64(gfxInfo.vs);
	const std::string psHashHex = HexHash64(gfxInfo.ps);
	const std::string catBefore = DX12Mcp::DispatchForAudit("SHADERS\t0");
	const UINT64 vsIdBefore = FindShaderIdByHashInCatalog(catBefore, vsHashHex);
	const UINT64 psIdBefore = FindShaderIdByHashInCatalog(catBefore, psHashHex);
	H7Require(vsIdBefore > 0 && psIdBefore > 0 && vsIdBefore != psIdBefore,
		"H7-58 SHADERS assigns distinct positive IDs to VS and PS");

	// Compute RS: root UAV u0
	D3D12_ROOT_PARAMETER csParam{};
	csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	csParam.Descriptor.ShaderRegister = 0;
	csParam.Descriptor.RegisterSpace = 0;
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{};
	csRsDesc.NumParameters = 1;
	csRsDesc.pParameters = &csParam;
	ComPtr<ID3DBlob> csRsBlob;
	H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr), "H7-58 cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRs)), "H7-58 create cs RS");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
	csPsoDesc.pRootSignature = csRs.Get();
	csPsoDesc.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "H7-58 cs PSO");

	DX12PsoShaderInfo csInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get()), &csInfo) &&
		csInfo.hasCS, "H7-58 cs PSO shader info available");
	const std::string csHashHex = HexHash64(csInfo.cs);
	const std::string catAfter = DX12Mcp::DispatchForAudit("SHADERS\t0");
	const UINT64 vsIdAfter = FindShaderIdByHashInCatalog(catAfter, vsHashHex);
	const UINT64 psIdAfter = FindShaderIdByHashInCatalog(catAfter, psHashHex);
	const UINT64 csIdAfter = FindShaderIdByHashInCatalog(catAfter, csHashHex);
	H7Require(vsIdAfter == vsIdBefore && psIdAfter == psIdBefore,
		"H7-58 existing SHADERS IDs stay stable after new shaders register");
	H7Require(csIdAfter > (std::max)(vsIdBefore, psIdBefore),
		"H7-58 newly registered CS receives strictly larger monotonic ID");
	const std::string csDetail = DX12Mcp::DispatchForAudit("SHADER\t" + std::to_string(csIdAfter));
	H7Require(csDetail.find("\"hash\":\"" + csHashHex + "\"") != std::string::npos,
		"H7-58 SHADER O(1) lookup returns exact CS record");
	const std::string csBytes = DX12Mcp::DispatchForAudit("SHADER_BYTES\t" + std::to_string(csIdAfter) + "\t0\t4");
	H7Require(csBytes.size() == 5 && csBytes[0] == 'B' &&
		std::memcmp(csBytes.data() + 1, cs->GetBufferPointer(), 4) == 0,
		"H7-58 SHADER_BYTES returns exact DXBC header bytes");

	// Common GPU resources for draw/dispatch tests
	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 16, 16,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-58 RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	ComPtr<ID3D12Resource> tex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 32, 32,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadH7PatternTexture2DRgba8(ctx, tex.Get(), 32, 32, true, D3D12_RESOURCE_STATE_COPY_DEST);

	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "H7-58 SRV heap");
	D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
	texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	texSrv.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(tex.Get(), &texSrv, srvHeap->GetCPUDescriptorHandleForHeapStart());

	// Default-heap VB (48 bytes = 3 float4 vertices) populated via CopyBufferRegion
	const float verts[12] = { -1.0f, -1.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f, -1.0f, 3.0f, 0.0f, 1.0f };
	ComPtr<ID3D12Resource> vbUpload = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(verts), verts);
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC bufDesc{};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = sizeof(verts);
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> vbDefault;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&vbDefault)), "H7-58 create default VB");

	const uint16_t idxA[3] = { 0, 1, 2 };
	const uint16_t idxB[6] = { 0, 2, 1, 0, 2, 1 };
	ComPtr<ID3D12Resource> ibA = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(idxA), idxA);
	ComPtr<ID3D12Resource> ibB = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(idxB), idxB);
	DX12CacheBufferContent(DX12WrapperRuntimeUtils::UnwrapResource(ibA.Get()), idxA, sizeof(idxA));
	DX12CacheBufferContent(DX12WrapperRuntimeUtils::UnwrapResource(ibB.Get()), idxB, sizeof(idxB));

	const D3D12_VERTEX_BUFFER_VIEW vbv{ vbDefault->GetGPUVirtualAddress(), sizeof(verts), 16 };
	const D3D12_INDEX_BUFFER_VIEW ibvA{ ibA->GetGPUVirtualAddress(), sizeof(idxA), DXGI_FORMAT_R16_UINT };
	const D3D12_INDEX_BUFFER_VIEW ibvB{ ibB->GetGPUVirtualAddress(), sizeof(idxB), DXGI_FORMAT_R16_UINT };
	const uint32_t ibAHash = DX12HashIaBufferContentView(ibvA.BufferLocation, ibvA.SizeInBytes, 0, ibvA.Format, 0);
	const uint32_t ibBHash = DX12HashIaBufferContentView(ibvB.BufferLocation, ibvB.SizeInBytes, 0, ibvB.Format, 0);
	H7Require(ibAHash != 0 && ibBHash != 0 && ibAHash != ibBHash, "H7-58 distinct IB content hashes");

	// Seed vbDefault via CopyBufferRegion (implicitly promotes COMMON->COPY_DEST, decays back to COMMON on Execute!)
	ctx.Reset();
	ctx.list->CopyBufferRegion(vbDefault.Get(), 0, vbUpload.Get(), 0, sizeof(verts));
	ctx.ExecuteAndWait();

	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
	const D3D12_VIEWPORT vp{ 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
	const D3D12_RECT sc{ 0, 0, 16, 16 };
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();

	auto bindGfxState = [&]() {
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
	};

	// 2. LIVE_ARM kind=draw metadata capture + source=mod filtering
	{
		const std::string armMod = DX12Mcp::DispatchForAudit(
			"LIVE_ARM\tdraw_indexed\tdraw\t0\t0\t1\t5\tbefore\t0\t0\t0\t0\t0\t0\t0\t0\tsource=mod");
		const size_t idPos = armMod.find("\"capture_id\":");
		H7Require(idPos != std::string::npos, "H7-58 LIVE_ARM draw source=mod armed");
		const UINT64 capId = std::strtoull(armMod.c_str() + idPos + 13, nullptr, 10);

		ctx.Reset();
		// First transition tex COPY_DEST -> COMMON (also tests COMMON texture draw)
		D3D12_RESOURCE_BARRIER texToCommon{};
		texToCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		texToCommon.Transition = { tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON };
		ctx.list->ResourceBarrier(1, &texToCommon);
		bindGfxState();
		// Draw #1: game draw with ibA, count=3 (must be skipped by source=mod!)
		ctx.list->IASetIndexBuffer(&ibvA);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		// Draw #2: mod draw inside DX12InternalReplayScope with ibB, count=6 (must be captured!)
		ctx.list->IASetIndexBuffer(&ibvB);
		{
			DX12InternalReplayScope modScope;
			ctx.list->DrawIndexedInstanced(6, 1, 0, 0, 0);
		}
		ctx.ExecuteAndWait();

		const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
		char ibBHex[16]{};
		sprintf_s(ibBHex, "%08x", ibBHash);
		const bool drawModOk = st.find("\"state\":\"ready\"") != std::string::npos &&
			st.find("\"source\":\"mod\"") != std::string::npos &&
			st.find("\"draw\":{") != std::string::npos &&
			st.find("\"count\":6,") != std::string::npos &&
			st.find("\"hash\":\"" + std::string(ibBHex) + "\"") != std::string::npos &&
			st.find("\"vbs\":[{\"slot\":0") != std::string::npos;
		if (!drawModOk)
			std::fprintf(stderr, "H7-58 drawMod st=%s ibBHex=%s\n", st.c_str(), ibBHex);
		H7Require(drawModOk,
			"H7-58 LIVE_ARM kind=draw + source=mod skips game draw and captures mod draw inventory immediately");
	}

	// 3. LIVE_ARM hash=<hex32> filtering + source=game filtering
	{
		char ibBHex[16]{};
		sprintf_s(ibBHex, "%08x", ibBHash);
		const std::string armHash = DX12Mcp::DispatchForAudit(
			std::string("LIVE_ARM\tdraw_indexed\tib\t0\t0\t1\t5\tbefore\t0\t6\t0\t0\t0\t0\t0\t0\thash=") +
			ibBHex + "\tsource=game");
		const size_t idPos = armHash.find("\"capture_id\":");
		H7Require(idPos != std::string::npos, "H7-58 LIVE_ARM hash + source=game armed");
		const UINT64 capId = std::strtoull(armHash.c_str() + idPos + 13, nullptr, 10);

		ctx.Reset();
		bindGfxState();
		// Draw #1: mod draw with ibB (skipped by source=game)
		ctx.list->IASetIndexBuffer(&ibvB);
		{
			DX12InternalReplayScope modScope;
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		}
		// Draw #2: game draw with ibA (skipped by hash=ibBHash)
		ctx.list->IASetIndexBuffer(&ibvA);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		// Draw #3: game draw with ibB (MATCH!)
		ctx.list->IASetIndexBuffer(&ibvB);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
		DX12ReadbackPublishReady();

		const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
		H7Require(st.find("\"state\":\"ready\"") != std::string::npos &&
			st.find("\"source\":\"game\"") != std::string::npos,
			"H7-58 LIVE_ARM hash + source=game reached ready on matching game draw");
		const std::string bytes = DX12Mcp::DispatchForAudit("LIVE_BYTES\t" + std::to_string(capId) + "\t0\t0\t6");
		H7Require(bytes.size() == 7 && bytes[0] == 'B' &&
			std::memcmp(bytes.data() + 1, idxB, 6) == 0,
			"H7-58 LIVE_ARM hash filter captured exact ibB bytes");
	}

	// 4a. COMMON implicit-promotion readback: decayed DEFAULT VB with NO barrier on fresh command list (both before & after)
	{
		const std::string armVb = DX12Mcp::DispatchForAudit(
			"LIVE_ARM\tdraw_indexed\tvb\t0\t0\t1\t5\tboth\t0\t16\t0\t0\t0\t0\t0\t0");
		const size_t idPos = armVb.find("\"capture_id\":");
		H7Require(idPos != std::string::npos, "H7-58 decayed COMMON VB capture armed");
		const UINT64 capId = std::strtoull(armVb.c_str() + idPos + 13, nullptr, 10);

		ctx.Reset();
		bindGfxState();
		ctx.list->IASetIndexBuffer(&ibvA);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
		DX12ReadbackPublishReady();

		const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
		H7Require(st.find("\"state\":\"ready\"") != std::string::npos,
			"H7-58 decayed COMMON DEFAULT VB readback reached ready");
		const std::string b0 = DX12Mcp::DispatchForAudit("LIVE_BYTES\t" + std::to_string(capId) + "\t0\t0\t16");
		const std::string b1 = DX12Mcp::DispatchForAudit("LIVE_BYTES\t" + std::to_string(capId) + "\t1\t0\t16");
		H7Require(b0.size() == 17 && b1.size() == 17 &&
			std::memcmp(b0.data() + 1, verts, 16) == 0 &&
			std::memcmp(b1.data() + 1, verts, 16) == 0,
			"H7-58 decayed COMMON DEFAULT VB before & after bytes match vertex data");
	}

	// 4b. COMMON implicit-promotion readback: DEFAULT Texture2D explicitly transitioned to COMMON before draw
	{
		const std::string armTex = DX12Mcp::DispatchForAudit(
			"TEXTURE_DHASH\tdraw_indexed\t0\t0\t1\t5\t0\t0");
		const size_t idPos = armTex.find("\"capture_id\":");
		H7Require(idPos != std::string::npos, "H7-58 COMMON texture dHash armed");
		const UINT64 capId = std::strtoull(armTex.c_str() + idPos + 13, nullptr, 10);

		ctx.Reset();
		// Explicit transition PSR -> COMMON -> draw implicitly promotes COMMON -> PSR
		D3D12_RESOURCE_BARRIER bToPsr{};
		bToPsr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		bToPsr.Transition = { tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &bToPsr);
		D3D12_RESOURCE_BARRIER bToCommon = bToPsr;
		std::swap(bToCommon.Transition.StateBefore, bToCommon.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &bToCommon);
		bindGfxState();
		ctx.list->IASetIndexBuffer(&ibvA);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
		DX12ReadbackPublishReady();

		const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
		const std::string dhash = ExtractJsonStringField(st, 0, "dhash");
		H7Require(st.find("\"state\":\"ready\"") != std::string::npos && dhash.size() == 16,
			"H7-58 COMMON DEFAULT Texture2D dHash readback reached ready without implicit-promotion error");
	}

	// 4c. COMMON implicit-promotion readback: DEFAULT UAV explicitly transitioned to COMMON before Dispatch (both before & after)
	{
		const uint32_t uavSeed[4] = { 0x11223344u, 0x55667788u, 0, 0 };
		ComPtr<ID3D12Resource> uavUpload = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(uavSeed), uavSeed);
		D3D12_RESOURCE_DESC uavDesc = bufDesc;
		uavDesc.Width = 64;
		uavDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> uavBuf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&uavBuf)), "H7-58 create default UAV");

		const std::string armUav = DX12Mcp::DispatchForAudit(
			"LIVE_ARM\tdispatch\tuav\t0\t0\t1\t5\tboth\t0\t4\t0\t0\t0\t0\t0\t0");
		const size_t idPos = armUav.find("\"capture_id\":");
		H7Require(idPos != std::string::npos, "H7-58 COMMON UAV both-phase readback armed");
		const UINT64 capId = std::strtoull(armUav.c_str() + idPos + 13, nullptr, 10);

		ctx.Reset();
		ctx.list->CopyBufferRegion(uavBuf.Get(), 0, uavUpload.Get(), 0, sizeof(uavSeed));
		D3D12_RESOURCE_BARRIER uavToCommon{};
		uavToCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		uavToCommon.Transition = { uavBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON };
		ctx.list->ResourceBarrier(1, &uavToCommon);
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootUnorderedAccessView(0, uavBuf->GetGPUVirtualAddress());
		ctx.list->Dispatch(1, 1, 1);
		ctx.ExecuteAndWait();
		DX12ReadbackPublishReady();

		const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
		H7Require(st.find("\"state\":\"ready\"") != std::string::npos,
			"H7-58 COMMON UAV both-phase readback reached ready");
		const std::string b0 = DX12Mcp::DispatchForAudit("LIVE_BYTES\t" + std::to_string(capId) + "\t0\t0\t4");
		const std::string b1 = DX12Mcp::DispatchForAudit("LIVE_BYTES\t" + std::to_string(capId) + "\t1\t0\t4");
		uint32_t beforeVal = 0, afterVal = 0;
		H7Require(b0.size() == 5 && b1.size() == 5, "H7-58 COMMON UAV before/after byte chunks returned");
		std::memcpy(&beforeVal, b0.data() + 1, 4);
		std::memcpy(&afterVal, b1.data() + 1, 4);
		H7Require(beforeVal == 0x11223344u && afterVal == 0xCAFEBABEu,
			"H7-58 COMMON UAV before sees seed and after sees compute-written 0xCAFEBABE");
	}

	DX12Mcp::LiveStop();
	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-58 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-58 MCP Stable Shader IDs, LIVE_ARM kind=draw/hash/source & COMMON Readback Parity");
}

unsigned FindLastTraceEventByKind(const std::string &traceListJson, const std::string &kind, bool requireSubmitted)
{
	const std::string kindNeedle = "\"kind\":\"" + kind + "\"";
	unsigned found = 0;
	size_t pos = 0;
	while ((pos = traceListJson.find(kindNeedle, pos)) != std::string::npos) {
		const size_t evPos = traceListJson.rfind("\"event\":", pos);
		const size_t subPos = traceListJson.find("\"submission\":", pos);
		if (evPos != std::string::npos && subPos != std::string::npos) {
			const unsigned evId = static_cast<unsigned>(std::strtoul(traceListJson.c_str() + evPos + 8, nullptr, 10));
			const unsigned subId = static_cast<unsigned>(std::strtoul(traceListJson.c_str() + subPos + 13, nullptr, 10));
			if (!requireSubmitted || subId != 0)
				found = evId;
		}
		pos += kindNeedle.size();
	}
	return found;
}

void TestH757McpTraceShaderAndChainParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	DX12Mcp::StopTrace();
	DX12Mcp::LiveStop();
	DX12HotPathState::Update();

	// Compute pipeline: SRV root descriptor t0 (srcBuf) -> UAV root descriptor u0 (skinnedVb)
	D3D12_ROOT_PARAMETER csParams[2]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	csParams[0].Descriptor = { 0, 0 };
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	csParams[1].Descriptor = { 0, 0 };
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 2, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> csRsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr), "H7-57 cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRs)), "H7-57 create cs RS");

	const char *csSrc = R"(
		ByteAddressBuffer src : register(t0);
		RWByteAddressBuffer dst : register(u0);
		[numthreads(1, 1, 1)]
		void main() {
			for (uint i = 0; i < 48; i += 4)
				dst.Store(i, src.Load(i));
		}
	)";
	auto cs = CompileH7Shader(csSrc, "main", "cs_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{ csRs.Get(), { cs->GetBufferPointer(), cs->GetBufferSize() } };
	ComPtr<ID3D12PipelineState> csPso;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "H7-57 cs PSO");

	// Graphics pipeline: consumes VB0 (skinnedVb) + IB -> RTV
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> gfxRsBlob;
	H7CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &rsErr), "H7-57 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&gfxRs)), "H7-57 create gfx RS");

	const char *vsSrc = R"(
		struct VSIn { float4 pos : POSITION; };
		float4 main(VSIn i) : SV_Position { return i.pos; }
	)";
	const char *psSrc = R"(
		float4 main() : SV_Target { return float4(0.25, 0.75, 0.5, 1.0); }
	)";
	auto vs = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto ps = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_INPUT_ELEMENT_DESC ieDesc{};
	ieDesc.SemanticName = "POSITION";
	ieDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	ieDesc.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxPsoDesc{};
	gfxPsoDesc.pRootSignature = gfxRs.Get();
	gfxPsoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	gfxPsoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
	gfxPsoDesc.InputLayout = { &ieDesc, 1 };
	gfxPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gfxPsoDesc.SampleMask = UINT_MAX;
	gfxPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gfxPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gfxPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gfxPsoDesc.NumRenderTargets = 1;
	gfxPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gfxPsoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> gfxPso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gfxPsoDesc, IID_PPV_ARGS(&gfxPso)), "H7-57 gfx PSO");

	DX12PsoShaderInfo csInfo{}, gfxInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get()), &csInfo) &&
		csInfo.hasCS, "H7-57 CS shader hash available");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(gfxPso.Get()), &gfxInfo) &&
		gfxInfo.hasPS, "H7-57 PS shader hash available");
	const std::string csHashHex = HexHash64(csInfo.cs);
	const std::string psHashHex = HexHash64(gfxInfo.ps);

	const float verts[12] = { -1.0f, -1.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f, -1.0f, 3.0f, 0.0f, 1.0f };
	ComPtr<ID3D12Resource> uploadSrc = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(verts), verts);
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC bufDesc{};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = 64;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> srcBuf;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&srcBuf)), "H7-57 create srcBuf");

	D3D12_RESOURCE_DESC uavDesc = bufDesc;
	uavDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> skinnedVb;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&skinnedVb)), "H7-57 create skinnedVb");

	const uint16_t indices[3] = { 0, 1, 2 };
	ComPtr<ID3D12Resource> ibBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(indices), indices);

	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 16, 16,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-57 RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	const D3D12_VERTEX_BUFFER_VIEW vbv{ skinnedVb->GetGPUVirtualAddress(), sizeof(verts), 16 };
	const D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT };
	const D3D12_VIEWPORT vp{ 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
	const D3D12_RECT sc{ 0, 0, 16, 16 };
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();

	auto runPipeline = [&]() {
		ctx.Reset();
		// 1. CopyBufferRegion uploadSrc -> srcBuf
		ctx.list->CopyBufferRegion(srcBuf.Get(), 0, uploadSrc.Get(), 0, sizeof(verts));
		D3D12_RESOURCE_BARRIER bSrc{};
		bSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		bSrc.Transition = { srcBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &bSrc);

		// 2. Dispatch skinning CS: srcBuf (t0) -> skinnedVb (u0)
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootShaderResourceView(0, srcBuf->GetGPUVirtualAddress());
		ctx.list->SetComputeRootUnorderedAccessView(1, skinnedVb->GetGPUVirtualAddress());
		ctx.list->Dispatch(1, 1, 1);

		// 3. Transition skinnedVb UAV -> VERTEX_AND_CONSTANT_BUFFER
		D3D12_RESOURCE_BARRIER bSkin{};
		bSkin.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		bSkin.Transition = { skinnedVb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
		ctx.list->ResourceBarrier(1, &bSkin);

		// 4. DrawIndexed consuming skinnedVb + ibBuf
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
	};

	// Test 1: TRACE_ARM shader=<csHash> filters strictly to Dispatch events matching csHash
	{
		const std::string arm = DX12Mcp::DispatchForAudit("TRACE_ARM\t2\t0\t0\tshader=" + csHashHex);
		const size_t tidPos = arm.find("\"trace_id\":");
		H7Require(tidPos != std::string::npos, "H7-57 TRACE_ARM shader=<cs> armed");
		const UINT64 tid = std::strtoull(arm.c_str() + tidPos + 11, nullptr, 10);
		runPipeline();
		DX12Mcp::DispatchForAudit("TRACE_CANCEL");
		const std::string list = DX12Mcp::DispatchForAudit("TRACE_LIST\t" + std::to_string(tid) + "\t0");
		H7Require(list.find("\"kind\":\"dispatch\"") != std::string::npos &&
			list.find("\"cs\":\"" + csHashHex + "\"") != std::string::npos &&
			list.find("\"kind\":\"draw_indexed\"") == std::string::npos &&
			list.find("\"kind\":\"copy_buffer\"") == std::string::npos,
			"H7-57 TRACE_ARM shader=<cs> captures only matching CS Dispatch events");
	}

	// Test 2: TRACE_ARM shader=<psHash> filters strictly to DrawIndexed events matching psHash
	{
		const std::string arm = DX12Mcp::DispatchForAudit("TRACE_ARM\t2\t0\t0\tshader=" + psHashHex);
		const size_t tidPos = arm.find("\"trace_id\":");
		H7Require(tidPos != std::string::npos, "H7-57 TRACE_ARM shader=<ps> armed");
		const UINT64 tid = std::strtoull(arm.c_str() + tidPos + 11, nullptr, 10);
		runPipeline();
		DX12Mcp::DispatchForAudit("TRACE_CANCEL");
		const std::string list = DX12Mcp::DispatchForAudit("TRACE_LIST\t" + std::to_string(tid) + "\t0");
		H7Require(list.find("\"kind\":\"draw_indexed\"") != std::string::npos &&
			list.find("\"ps\":\"" + psHashHex + "\"") != std::string::npos &&
			list.find("\"kind\":\"dispatch\"") == std::string::npos,
			"H7-57 TRACE_ARM shader=<ps> captures only matching PS DrawIndexed events");
	}

	// Test 3: TRACE_CHAIN reconstructs CopyBuffer -> Dispatch (UAV) -> DrawIndexed (VB) across Transition barriers
	{
		const std::string arm = DX12Mcp::DispatchForAudit("TRACE_ARM\t2\t0\t0");
		const size_t tidPos = arm.find("\"trace_id\":");
		H7Require(tidPos != std::string::npos, "H7-57 unfiltered TRACE_ARM armed");
		const UINT64 tid = std::strtoull(arm.c_str() + tidPos + 11, nullptr, 10);
		runPipeline();
		DX12Mcp::DispatchForAudit("TRACE_CANCEL");
		const std::string list = DX12Mcp::DispatchForAudit("TRACE_LIST\t" + std::to_string(tid) + "\t0");
		const unsigned copyEv = FindLastTraceEventByKind(list, "copy_buffer", true);
		const unsigned dispEv = FindLastTraceEventByKind(list, "dispatch", true);
		const unsigned drawEv = FindLastTraceEventByKind(list, "draw_indexed", true);
		H7Require(copyEv > 0 && dispEv > copyEv && drawEv > dispEv,
			"H7-57 trace recorded submitted copy_buffer, dispatch, and draw_indexed in order");

		const std::string chain = DX12Mcp::DispatchForAudit(
			"TRACE_CHAIN\t" + std::to_string(tid) + "\t" + std::to_string(drawEv));
		const std::string edgeDispToDraw = "{\"from\":" + std::to_string(dispEv) + ",\"to\":" + std::to_string(drawEv) + "}";
		const std::string edgeCopyToDisp = "{\"from\":" + std::to_string(copyEv) + ",\"to\":" + std::to_string(dispEv) + "}";
		const bool chainOk = chain.find("\"anchor\":" + std::to_string(drawEv)) != std::string::npos &&
			chain.find(edgeDispToDraw) != std::string::npos &&
			chain.find(edgeCopyToDisp) != std::string::npos;
		if (!chainOk)
			std::fprintf(stderr, "H7-57 chain mismatch copy=%u disp=%u draw=%u chain=%s\n", copyEv, dispEv, drawEv, chain.c_str());
		H7Require(chainOk,
			"H7-57 TRACE_CHAIN reconstructs causal CopyBuffer -> Dispatch -> DrawIndexed lineage across Transition barriers");
	}

	DX12Mcp::StopTrace();
	DX12HotPathState::Update();
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-57 zero D3D12 debug layer errors");
	std::puts("PASS DX12 H7-57 MCP TRACE_ARM Shader Filter & TRACE_CHAIN Draw/Dispatch Causal Lineage Parity");
}

const DX12ProfilingCommandEntry *FindProfileEntry(
	const std::vector<DX12ProfilingCommandEntry> &entries, const std::string &exactLabel)
{
	for (const auto &e : entries) {
		if (e.label == exactLabel)
			return &e;
	}
	return nullptr;
}

const DX12ProfilingCommandEntry *FindProfileEntryContaining(
	const std::vector<DX12ProfilingCommandEntry> &entries, const std::string &substr)
{
	for (const auto &e : entries) {
		if (e.label.find(substr) != std::string::npos)
			return &e;
	}
	return nullptr;
}

void BusySpinUs(LONG64 targetUs)
{
	LARGE_INTEGER start{};
	QueryPerformanceCounter(&start);
	while (DX12ProfilingHud::ElapsedUs(start) < targetUs) {
		YieldProcessor();
	}
}

void TestH750TopCommandListsAllExecutorsParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_50_prof_cmds";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Create CS PSO first to know its hash for [ShaderOverrideH750Cs]
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> csRsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr), "H7-50 cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRs)), "H7-50 create cs RS");
	const char *csSrc = "[numthreads(1, 1, 1)] void main() {}";
	auto cs = CompileH7Shader(csSrc, "main", "cs_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{ csRs.Get(), { cs->GetBufferPointer(), cs->GetBufferSize() } };
	ComPtr<ID3D12PipelineState> csPso;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "H7-50 cs PSO");
	DX12PsoShaderInfo csInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get()), &csInfo) &&
		csInfo.hasCS, "H7-50 CS shader hash resolved");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ofstream ofs(iniPath, std::ios::binary);
		ofs << "[Constants]\n"
			<< "global $p = 0\n"
			<< "global $c = 0\n"
			<< "global $k = 0\n"
			<< "global $d = 0\n"
			<< "[Present]\n"
			<< "$p = $p + 1\n"
			<< "run = CommandListPresentChild\n"
			<< "post $p = $p + 10\n"
			<< "[CommandListPresentChild]\n"
			<< "$p = $p + 2\n"
			<< "post $p = $p + 20\n"
			<< "[ClearRenderTargetView]\n"
			<< "$c = $c + 1\n"
			<< "post $c = $c + 10\n"
			<< "[KeyH750]\n"
			<< "key = no_modifiers F7\n"
			<< "type = hold\n"
			<< "run = CommandListKeyAction\n"
			<< "[CommandListKeyAction]\n"
			<< "$k = $k + 1\n"
			<< "post $k = $k + 10\n"
			<< "[ShaderOverrideH750Cs]\n"
			<< "hash = " << HexHash64(csInfo.cs) << "\n"
			<< "$d = $d + 1\n"
			<< "post $d = $d + 10\n";
	}
	DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();

	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::TopCommandLists);
	DX12ProfilingHud::ClearCommandSamples();

	// 1. Present executor (pre + post + nested child)
	DX12PresentCall presentCall{};
	DX12ModRunPresentPhase(nullptr, presentCall, false);
	DX12ModRunPresentPhase(nullptr, presentCall, true);

	// 2. Key executor (pre on press + post on release)
	const std::string keyResp = DX12Mcp::ModKey(L"KeyH750", 0, "tap", nullptr);
	H7Require(keyResp.find("\"error\"") == std::string::npos, "H7-50 KeyH750 tap executed cleanly");

	// 3. Clear + Dispatch executors on real WARP GPU command list
	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-50 RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
	const float clearColor[4] = { 0.1f, 0.2f, 0.3f, 1.0f };

	ctx.Reset();
	ctx.list->ClearRenderTargetView(rtvHeap->GetCPUDescriptorHandleForHeapStart(), clearColor, 0, nullptr);
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetPipelineState(csPso.Get());
	ctx.list->Dispatch(1, 1, 1);
	ctx.ExecuteAndWait();

	std::vector<DX12ProfilingCommandEntry> cmdLists;
	std::vector<DX12ProfilingCommandEntry> cmds;
	DX12ProfilingHud::DrainCommandLists(cmdLists);
	DX12ProfilingHud::DrainCommands(cmds);

	// Verify all four executors + pre/post separation in TopCommandLists
	const auto *ePresPre = FindProfileEntry(cmdLists, "Present");
	const auto *ePresPost = FindProfileEntry(cmdLists, "post Present");
	const auto *eChildPre = FindProfileEntry(cmdLists, "CommandListPresentChild");
	const auto *eChildPost = FindProfileEntry(cmdLists, "post CommandListPresentChild");
	const auto *eClearPre = FindProfileEntry(cmdLists, "ClearRenderTargetView");
	const auto *eClearPost = FindProfileEntry(cmdLists, "post ClearRenderTargetView");
	const auto *eKeyPre = FindProfileEntry(cmdLists, "CommandListKeyAction");
	const auto *eKeyPost = FindProfileEntry(cmdLists, "post CommandListKeyAction");
	const auto *eDispPre = FindProfileEntry(cmdLists, "ShaderOverrideH750Cs");
	const auto *eDispPost = FindProfileEntry(cmdLists, "post ShaderOverrideH750Cs");

	H7Require(ePresPre && ePresPre->calls >= 1 && !ePresPre->post, "H7-50 Present pre recorded in TopCommandLists");
	H7Require(ePresPost && ePresPost->calls >= 1 && ePresPost->post, "H7-50 Present post recorded in TopCommandLists");
	H7Require(eChildPre && eChildPre->calls >= 1, "H7-50 Present child pre recorded");
	H7Require(eChildPost && eChildPost->calls >= 1 && eChildPost->post, "H7-50 Present child post recorded");
	H7Require(eClearPre && eClearPre->calls >= 1 && eClearPost && eClearPost->calls >= 1,
		"H7-50 ClearRenderTargetView pre & post recorded in TopCommandLists");
	H7Require(eKeyPre && eKeyPre->calls >= 1 && eKeyPost && eKeyPost->calls >= 1,
		"H7-50 Key command list pre & post recorded in TopCommandLists");
	H7Require(eDispPre && eDispPre->calls >= 1 && eDispPost && eDispPost->calls >= 1,
		"H7-50 Dispatch ShaderOverride pre & post recorded in TopCommandLists");

	// Verify TopCommands captured commands from all four executors with pre/post counts
	const auto *cPresPre = FindProfileEntryContaining(cmds, "Present: $p = $p + 1");
	const auto *cPresPost = FindProfileEntryContaining(cmds, "Present: $p = $p + 10");
	const auto *cClearPre = FindProfileEntryContaining(cmds, "ClearRenderTargetView: $c = $c + 1");
	const auto *cKeyPost = FindProfileEntryContaining(cmds, "CommandListKeyAction: $k = $k + 10");
	const auto *cDispPost = FindProfileEntryContaining(cmds, "ShaderOverrideH750Cs: $d = $d + 10");
	H7Require(cPresPre && cPresPre->preCalls >= 1 && cPresPre->postCalls == 0,
		"H7-50 TopCommands tracks Present pre command");
	H7Require(cPresPost && cPresPost->postCalls >= 1,
		"H7-50 TopCommands tracks Present post command");
	H7Require(cClearPre && cClearPre->preCalls >= 1,
		"H7-50 TopCommands tracks Clear command");
	H7Require(cKeyPost && cKeyPost->postCalls >= 1,
		"H7-50 TopCommands tracks Key post command");
	H7Require(cDispPost && cDispPost->postCalls >= 1,
		"H7-50 TopCommands tracks Dispatch post command");

	// 4. Verify exclusive time subtraction across nested DX12CommandListProfileScope
	DX12ProfilingHud::ClearCommandSamples();
	{
		DX12CommandListProfileScope parentScope(L"H750Parent", false);
		BusySpinUs(2000);
		{
			DX12CommandListProfileScope childScope(L"H750Child", false);
			BusySpinUs(5000);
		}
	}
	DX12ProfilingHud::DrainCommandLists(cmdLists);
	const auto *eParent = FindProfileEntry(cmdLists, "H750Parent");
	const auto *eChild = FindProfileEntry(cmdLists, "H750Child");
	H7Require(eParent && eChild, "H7-50 nested parent & child scopes recorded");
	H7Require(eChild->totalUs >= 4000 && eChild->exclusiveUs == eChild->totalUs,
		"H7-50 leaf child exclusiveUs equals inclusive totalUs");
	H7Require(eParent->totalUs >= eChild->totalUs + 1000 &&
		eParent->exclusiveUs < eParent->totalUs &&
		eParent->exclusiveUs + eChild->totalUs <= eParent->totalUs + 100,
		"H7-50 parent exclusiveUs subtracts nested child duration");

	// 5. Verify DX12ProfilingText formatting renders incl/s, excl/s, pre/s, post/s columns
	DX12ProfilingWindow win{};
	win.frames = 60;
	win.frameIntervalUs = 1000000;
	char buf[DX12ProfilingHud::kTextBytes]{};
	const size_t listLen = DX12ProfilingText::Format(buf, sizeof(buf),
		DX12ProfilingHud::Mode::TopCommandLists, win, nullptr, 0,
		cmdLists.data(), static_cast<UINT>(cmdLists.size()), nullptr, 0);
	const std::string listTxt(buf, listLen);
	H7Require(listTxt.find("incl/s") != std::string::npos &&
		listTxt.find("excl/s") != std::string::npos &&
		listTxt.find("H750Parent") != std::string::npos,
		"H7-50 TopCommandLists HUD formats inclusive and exclusive columns");

	const size_t cmdLen = DX12ProfilingText::Format(buf, sizeof(buf),
		DX12ProfilingHud::Mode::TopCommands, win, nullptr, 0,
		nullptr, 0, cmds.data(), static_cast<UINT>(cmds.size()));
	const std::string cmdTxt(buf, cmdLen);
	H7Require(cmdTxt.find("pre/s") != std::string::npos &&
		cmdTxt.find("post/s") != std::string::npos,
		"H7-50 TopCommands HUD formats pre and post columns");

	DX12ProfilingHud::ClearCommandSamples();
	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-50 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-50 TopCommandLists/TopCommands All-Executor, Exclusive & Pre/Post Profiling Parity");
}

void TestH749ModOpsLiveCountersParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_49_mod_ops";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Write a tiny compute custom shader
	const auto csPath = dir / L"custom_h749.hlsl";
	{
		std::ofstream ofs(csPath, std::ios::binary);
		ofs << "[numthreads(1, 1, 1)] void main() {}\n";
	}

	// Build a graphics PSO + IB so we can trigger real ShaderOverride, TextureOverride,
	// CustomShader, CommandList, and ResourceCopy through live execution.
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-49 RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-49 create RS");

	const char *vsSrc = "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0, 0, 0, 1); }";
	const char *psSrc = "float4 main() : SV_Target { return float4(1, 0, 0, 1); }";
	auto vs = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto ps = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = rs.Get();
	psoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	psoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "H7-49 PSO");

	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) &&
		psoInfo.hasPS, "H7-49 PS hash available");

	const uint16_t indices[3] = { 0, 1, 2 };
	ComPtr<ID3D12Resource> ib = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(indices), indices);
	const D3D12_INDEX_BUFFER_VIEW ibv{ ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT };
	const uint32_t ibHash = DX12HashIaBufferContentView(ibv.BufferLocation, ibv.SizeInBytes, 0, ibv.Format, 0);
	H7Require(ibHash != 0, "H7-49 IB hash computed");

	char ibHashHex[16]{};
	sprintf_s(ibHashHex, "%08x", ibHash);

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ofstream ofs(iniPath, std::ios::binary);
		ofs << "[Constants]\n"
			<< "global $hit = 0\n"
			<< "[ResourceSrc]\n"
			<< "type = Buffer\n"
			<< "stride = 4\n"
			<< "data = 1 2 3 4\n"
			<< "[ResourceDst]\n"
			<< "[CustomShaderH749]\n"
			<< "cs = custom_h749.hlsl\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[CommandListH749Work]\n"
			<< "$hit = $hit + 1\n"
			<< "ResourceDst = copy ResourceSrc\n"
			<< "run = CustomShaderH749\n"
			<< "[TextureOverrideH749Ib]\n"
			<< "hash = " << ibHashHex << "\n"
			<< "match_first_index = 0\n"
			<< "run = CommandListH749Work\n"
			<< "[ShaderOverrideH749Ps]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "checktextureoverride = ib\n"
			<< "$hit = $hit + 10\n";
	}
	DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();

	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8,
		DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-49 RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_VIEWPORT vp{ 0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f };
	const D3D12_RECT sc{ 0, 0, 8, 8 };

	auto runDraw = [&]() {
		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
	};

	// 1. When HUD is Off, hot-path mod-op counters must stay 0 (zero atomic overhead).
	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
	DX12ProfilingHud::ResetModSummary();
	runDraw();
	{
		const auto offSummary = DX12ProfilingHud::SnapshotModSummary();
		H7Require(offSummary.shaderOverrideRuns == 0 && offSummary.textureOverrideRuns == 0 &&
			offSummary.customShaderRuns == 0 && offSummary.commandListRuns == 0 &&
			offSummary.resourceCopyRuns == 0,
			"H7-49 mod-op counters stay zero when Profiling HUD is Off");
	}

	// 2. When HUD is enabled (Counters mode), all 5 counters increment live from real execution!
	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Counters);
	DX12ProfilingHud::ResetModSummary();
	runDraw();
	{
		const auto liveSummary = DX12ProfilingHud::SnapshotModSummary();
		const bool allLive = liveSummary.shaderOverrideRuns >= 1 &&
			liveSummary.textureOverrideRuns >= 1 &&
			liveSummary.customShaderRuns >= 1 &&
			liveSummary.commandListRuns >= 1 &&
			liveSummary.resourceCopyRuns >= 1;
		if (!allLive) {
			std::fprintf(stderr, "H7-49 counters so=%lld to=%lld cs=%lld cl=%lld copy=%lld\n",
				static_cast<long long>(liveSummary.shaderOverrideRuns),
				static_cast<long long>(liveSummary.textureOverrideRuns),
				static_cast<long long>(liveSummary.customShaderRuns),
				static_cast<long long>(liveSummary.commandListRuns),
				static_cast<long long>(liveSummary.resourceCopyRuns));
		}
		H7Require(allLive, "H7-49 all five mod-op counters increment from real production hot paths");

		// Verify Counters page text renders non-zero live mod ops line
		DX12ProfilingWindow win{};
		win.frames = 60;
		win.frameIntervalUs = 1000000;
		char buf[DX12ProfilingHud::kTextBytes]{};
		const size_t len = DX12ProfilingText::Format(buf, sizeof(buf),
			DX12ProfilingHud::Mode::Counters, win, nullptr, 0);
		const std::string plain = DX12ProfilingHud::StripColumnMarkers(std::string_view(buf, len));
		H7Require(plain.find("mod ops: so=0") == std::string::npos &&
			plain.find("mod ops: so=") != std::string::npos,
			"H7-49 Counters HUD renders live non-zero mod ops summary");
	}

	DX12ProfilingHud::ResetModSummary();
	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
	ReloadEmptyH7Ini(dir);
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-49 zero D3D12 debug layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H7-49 Profiling HUD Live Mod-Op Counters Parity");
}

void TestH752OverlayCjkAndNoticesParity(ID3D12Device *device)
{
	// 1. UTF-8 preservation & control-byte sanitization in DX12ProfilingHud + DX12ProfilingText
	const DX12ProfilingHud::Mode prevHudMode = DX12ProfilingHud::GetMode();
	const bool prevFrozen = DX12ProfilingHud::IsFrozen();
	if (prevFrozen)
		DX12ProfilingHud::ToggleFreeze();
	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::TopCommandLists);
	DX12ProfilingHud::ClearCommandSamples();

	// Wide strings with CJK characters and injected column-marker control bytes (0x01/0x02/tab).
	const std::wstring cjkSection = L"CommandList\x89D2\x8272\x6362\x88C5"; // CommandList角色换装
	const std::wstring ctrlSection = L"Sec\x0001\x0002Name\tTab";
	const std::wstring cjkCmd = L"ps-t0 = Resource\x8D34\x56FE\x4E2D\x6587"; // ps-t0 = Resource贴图中文
	DX12ProfilingHud::RecordCommandListSample(cjkSection, 1500, 900, false);
	DX12ProfilingHud::RecordCommandListSample(ctrlSection, 500, 500, false);
	DX12ProfilingHud::RecordCommandSample(cjkSection, cjkCmd, 400, false);

	std::vector<DX12ProfilingCommandEntry> lists;
	std::vector<DX12ProfilingCommandEntry> cmds;
	DX12ProfilingHud::DrainCommandLists(lists);
	DX12ProfilingHud::DrainCommands(cmds);
	H7Require(lists.size() == 2, "H7-52 drained 2 command list samples");
	const std::string utf8Role = "\xE8\xA7\x92\xE8\x89\xB2\xE6\x8D\xA2\xE8\xA3\x85"; // UTF-8 角色换装
	const std::string utf8Tex = "\xE8\xB4\xB4\xE5\x9B\xBE\xE4\xB8\xAD\xE6\x96\x87";  // UTF-8 贴图中文
	H7Require(lists[0].label.find(utf8Role) != std::string::npos,
		"H7-52 TopCommandLists preserves UTF-8 CJK section name without '?'");
	H7Require(lists[0].label.find('?') == std::string::npos,
		"H7-52 TopCommandLists CJK section has no '?' replacement");
	H7Require(lists[1].label.find('\x01') == std::string::npos && lists[1].label.find('\x02') == std::string::npos &&
		lists[1].label.find('\t') == std::string::npos,
		"H7-52 EncodeUtf8Safe neutralizes control bytes and column markers");
	H7Require(cmds.size() == 1 && cmds[0].label.find(utf8Tex) != std::string::npos && cmds[0].label.find('?') == std::string::npos,
		"H7-52 TopCommands preserves UTF-8 CJK command line");

	// Verify DX12ProfilingText::Format outputs separate lines with intact UTF-8 CJK labels.
	DX12ProfilingWindow win{};
	win.frames = 60;
	win.frameIntervalUs = 1000000;
	char reportBuf[DX12ProfilingHud::kTextBytes] = {};
	const size_t reportLen = DX12ProfilingText::Format(
		reportBuf, sizeof(reportBuf), DX12ProfilingHud::Mode::TopCommandLists,
		win, nullptr, 0, lists.data(), static_cast<UINT>(lists.size()),
		cmds.data(), static_cast<UINT>(cmds.size()));
	const std::string reportStr(reportBuf, reportLen);
	H7Require(reportStr.find(utf8Role) != std::string::npos,
		"H7-52 formatted TopCommandLists report preserves UTF-8 CJK label");
	H7Require(reportStr.find("Top CommandLists (ranked by total time)\n") != std::string::npos,
		"H7-52 formatted TopCommandLists separates lines with newlines");
	// Verify narrow-budget truncation never splits multi-byte UTF-8 sequences.
	{
		const DX12ProfilingBudget prevBudget = DX12ProfilingHud::GetBudget();
		DX12ProfilingBudget narrowBudget = prevBudget;
		narrowBudget.lineChars = 46; // nameW = 46 - 33 = 13 (odd cell width on 2-cell CJK)
		DX12ProfilingHud::PublishBudget(narrowBudget);
		DX12ProfilingCommandEntry longCjk{};
		longCjk.label = "CommandList\xE8\xA7\x92\xE8\x89\xB2\xE6\x8D\xA2\xE8\xA3\x85\xE6\xB5\x8B\xE8\xAF\x95";
		longCjk.calls = 5;
		longCjk.totalUs = 1000;
		longCjk.exclusiveUs = 800;
		longCjk.maxUs = 300;
		char narrowBuf[DX12ProfilingHud::kTextBytes] = {};
		const size_t narrowLen = DX12ProfilingText::Format(
			narrowBuf, sizeof(narrowBuf), DX12ProfilingHud::Mode::TopCommandLists,
			win, nullptr, 0, &longCjk, 1, nullptr, 0);
		DX12ProfilingHud::PublishBudget(prevBudget);
		H7Require(narrowLen > 0, "H7-52 narrow TopCommandLists formatted non-empty report");
		const int wideCheck = MultiByteToWideChar(
			CP_UTF8, MB_ERR_INVALID_CHARS, narrowBuf, static_cast<int>(narrowLen), nullptr, 0);
		H7Require(wideCheck > 0,
			"H7-52 narrow TopCommandLists truncation never splits multi-byte UTF-8 sequences");
	}

	// 2. Real GPU WARP overlay render: CJK Profiling HUD + WarningMonospace double-wide CJK advance.
	DX12ProfilingHud::Publish(reportBuf, reportLen);
	{
		H7GpuContext ctx(device);
		ComPtr<ID3D12Resource> rt = CreateH7Texture2D(
			ctx.wrappedDevice.Get(), 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
		rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHeapDesc.NumDescriptors = 1;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)),
			"H7-52 create RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHandle);

		ctx.Reset();
		// 6 CJK chars (12 cells) + 4 ASCII chars (4 cells) = 16 monospace cells; zero '?' characters.
		const wchar_t *monoCjk = L"\x8B66\x544A: \x4E2D\x6587\x6D4B\x8BD5" L"AB";
		float cellW = 0.0f;
		float monoWidth = 0.0f;
		UINT dynamicQuads = 0;
		UINT questionQuads = 0;
		UINT overlappingNoticeQuads = 0;
		UINT drawnIndices = 0;
		const bool probed = DX12NativeOverlayProbeH752ForAudit(
			ctx.wrappedDevice.Get(), ctx.queue.Get(), ctx.list.Get(),
			rtvHandle, DXGI_FORMAT_R8G8B8A8_UNORM, monoCjk,
			&cellW, &monoWidth, &dynamicQuads, &questionQuads,
			&overlappingNoticeQuads, &drawnIndices);
		H7Require(probed && drawnIndices > 0, "H7-52 overlay recorded draw indices on WARP GPU");
		ctx.ExecuteAndWait();
		ctx.DumpDebugMessages();
		H7Require(ctx.debugErrorCount == 0, "H7-52 WARP overlay render + dynamic CJK upload had 0 debug errors");
		H7Require(cellW > 0.0f, "H7-52 measured positive font cell width");
		// 6 CJK (2 cells each) + 4 ASCII (1 cell each) = 16 * cellW.
		const float expectedMonoW = 16.0f * cellW;
		H7Require(std::fabs(monoWidth - expectedMonoW) < 0.01f,
			"H7-52 WarningMonospace measures CJK characters as double-wide (2 * mCellW)");
		// 4 CJK chars in Profiling HUD + 6 CJK chars in WarningMonospace = at least 10 dynamic quads.
		H7Require(dynamicQuads >= 10,
			"H7-52 both Profiling HUD and WarningMonospace emit dynamic CJK glyph quads");
		H7Require(questionQuads == 0,
			"H7-52 zero '?' fallback quads emitted for CJK text in Profiling HUD or notices");
		H7Require(overlappingNoticeQuads == 0,
			"H7-52 zero overlapping glyph quads in WarningMonospace with CJK characters");
	}
	DX12ProfilingHud::ClearCommandSamples();
	DX12ProfilingHud::SetMode(prevHudMode);
	if (prevFrozen)
		DX12ProfilingHud::ToggleFreeze();

	// 3. PostNotice UTF-8 log mirroring even when show_warnings = 0.
	const std::filesystem::path logDir = std::filesystem::temp_directory_path() / "pb_h7_52_overlay_log";
	std::error_code ec;
	std::filesystem::remove_all(logDir, ec);
	std::filesystem::create_directories(logDir, ec);
	const auto prevVerbosity = DX12DiagLog::GetVerbosity();
	const bool prevShowWarnings = DX12OverlayStatusState::ShowWarningsEnabled();
	DX12OverlayStatusState::ClearNotices();
	DX12DiagLog::Close();
	DX12DiagLog::SetVerbosity(migoto::LogVerbosity::INFO);
	H7Require(DX12DiagLog::Open(logDir.c_str()), "H7-52 open temp diagnostic log");
	DX12OverlayStatusState::SetShowWarnings(false);
	DX12OverlayStatusState::PostNotice(
		DX12OverlayNoticeSeverity::WarningMonospace,
		L"\x544A\x8B66\x4E2D\x6587\x6D4B\x8BD5: ps-t0"); // 告警中文测试: ps-t0
	H7Require(!DX12OverlayStatusState::HasActiveNotices(),
		"H7-52 show_warnings=0 suppresses on-screen warning queue");
	DX12DiagLog::Close();
	DX12OverlayStatusState::SetShowWarnings(prevShowWarnings);
	DX12DiagLog::SetVerbosity(prevVerbosity);
	{
		std::ifstream ifs(logDir / "d3d12_log.txt", std::ios::binary);
		std::string logText((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
		const std::string expectedUtf8 = "\xE5\x91\x8A\xE8\xAD\xA6\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95: ps-t0";
		H7Require(logText.find("DX12OverlayNotice") != std::string::npos &&
			logText.find("warning_monospace") != std::string::npos &&
			logText.find(expectedUtf8) != std::string::npos,
			"H7-52 PostNotice mirrors UTF-8 CJK notice to d3d12_log.txt even when show_warnings=0");
	}
	std::filesystem::remove_all(logDir, ec);

	// 4. ClearNotices() on ReloadFixes and MarkShaderEnd (DX12HuntCopySelectedHash).
	DX12OverlayStatusState::ClearNotices();
	DX12OverlayStatusState::SetWarning(L"H752_STALE_BEFORE_RELOAD_FIXES");
	H7Require(DX12OverlayStatusState::HasActiveNotices(), "H7-52 stale notice active before ReloadFixes");
	(void)DX12ModReloadShaderFixesOnly(false);
	{
		std::vector<DX12OverlayNotice> notices;
		DX12OverlayStatusState::CollectActiveNotices(notices);
		for (const auto &n : notices) {
			H7Require(n.text.find(L"H752_STALE_BEFORE_RELOAD_FIXES") == std::wstring::npos,
				"H7-52 ReloadFixes cleared stale notices before posting new status");
		}
	}

	const unsigned prevHuntMode = DX12HuntGetMode();
	DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED);
	H7Require(DX12HuntIsEnabled(), "H7-52 hunting mode enabled for MarkShaderEnd test");
	DX12HuntResetSelection();
	{
		H7GpuContext huntCtx(device);
		const ComPtr<ID3DBlob> vsBlob = CompileH7Shader(
			"float4 main(uint vid : SV_VertexID) : SV_Position { return float4(0,0,0,1); }",
			"main", "vs_5_0");
		const ComPtr<ID3DBlob> psBlob = CompileH7Shader(
			"float4 main() : SV_Target { return float4(0.25, 0.5, 0.75, 1.0); }",
			"main", "ps_5_0");

		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr),
			"H7-52 serialize empty RS");
		ComPtr<ID3D12RootSignature> rs;
		H7CheckHr(huntCtx.wrappedDevice->CreateRootSignature(
			0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)),
			"H7-52 create empty RS");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = rs.Get();
		psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		psoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		psoDesc.SampleMask = UINT_MAX;
		psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.NumRenderTargets = 1;
		psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		psoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(huntCtx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)),
			"H7-52 create hunt PSO");
		DX12PsoShaderInfo shaderInfo{};
		H7Require(DX12GetPipelineStateShaderInfo(
			DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &shaderInfo) && shaderInfo.hasPS,
			"H7-52 hunt PSO PS hash available");
		const std::string psHashHex = HexHash64(shaderInfo.ps);
		const std::wstring psHashW(psHashHex.begin(), psHashHex.end());

		ComPtr<ID3D12Resource> rt = CreateH7Texture2D(
			huntCtx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
		rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHeapDesc.NumDescriptors = 1;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(huntCtx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)),
			"H7-52 create hunt RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		huntCtx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

		DX12HuntNextPS(); // Arm kCatPS category before drawing (DX12 hunting lazy-arms categories)
		huntCtx.Reset();
		huntCtx.list->SetGraphicsRootSignature(rs.Get());
		huntCtx.list->SetPipelineState(pso.Get());
		huntCtx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		D3D12_VIEWPORT vp{ 0, 0, 16, 16, 0, 1 };
		D3D12_RECT sc{ 0, 0, 16, 16 };
		huntCtx.list->RSSetViewports(1, &vp);
		huntCtx.list->RSSetScissorRects(1, &sc);
		huntCtx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		huntCtx.list->DrawInstanced(3, 1, 0, 0);
		huntCtx.ExecuteAndWait();
		huntCtx.DumpDebugMessages();
		H7Require(huntCtx.debugErrorCount == 0, "H7-52 hunt draw had 0 debug errors");
		DX12HuntOnPresent();

		DX12OverlayStatusState::ClearNotices();
		DX12OverlayStatusState::SetWarning(L"H752_STALE_BEFORE_MARK");
		const uint32_t prevActions = DX12HuntGetMarkingActions();
		DX12HuntSetMarkingActions(0); // avoid clipboard/file side effects during test
		DX12HuntCopySelectedHash(HuntCopyTarget::PS);
		DX12HuntSetMarkingActions(prevActions);
		{
			std::vector<DX12OverlayNotice> notices;
			DX12OverlayStatusState::CollectActiveNotices(notices);
			bool sawMarked = false;
			for (const auto &n : notices) {
				H7Require(n.text.find(L"H752_STALE_BEFORE_MARK") == std::wstring::npos,
					"H7-52 MarkShaderEnd cleared stale notices before posting mark result");
				if (n.text.find(psHashW) != std::wstring::npos)
					sawMarked = true;
			}
			H7Require(sawMarked, "H7-52 MarkShaderEnd posted fresh marked PS hash notice");
		}
	}
	DX12HuntResetSelection();
	DX12HuntApplyConfiguration(prevHuntMode);
	DX12OverlayStatusState::ClearNotices();

	std::printf("PASS parity-h7-52-overlay-cjk-and-notices\n");
}

void TestH753AnalyseOptionsOutsideDrawAndPostParity(ID3D12Device *device)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path() / "pb_h7_53_analyse_options";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);
	const ComPtr<ID3DBlob> vsBlob = CompileH7Shader(
		"float4 main(uint vid : SV_VertexID) : SV_Position { return float4(0, 0, 0, 1); }",
		"main", "vs_5_0");
	const ComPtr<ID3DBlob> psPlainBlob = CompileH7Shader(
		"float4 main() : SV_Target { return float4(0.1, 0.2, 0.3, 1.0); }",
		"main", "ps_5_0");
	const ComPtr<ID3DBlob> psPostOneShotBlob = CompileH7Shader(
		"float4 main() : SV_Target { return float4(0.4, 0.5, 0.6, 1.0); }",
		"main", "ps_5_0");
	const ComPtr<ID3DBlob> psPreOnePostPersistBlob = CompileH7Shader(
		"float4 main() : SV_Target { return float4(0.7, 0.8, 0.9, 1.0); }",
		"main", "ps_5_0");
	const ComPtr<ID3DBlob> psPreAndPostOneShotBlob = CompileH7Shader(
		"float4 main() : SV_Target { return float4(0.2, 0.9, 0.4, 1.0); }",
		"main", "ps_5_0");
	const ComPtr<ID3DBlob> psIndirectBlob = CompileH7Shader(
		"float4 main() : SV_Target { return float4(0.9, 0.1, 0.5, 1.0); }",
		"main", "ps_5_0");
	const ComPtr<ID3DBlob> csPostBlob = CompileH7Shader(
		"[numthreads(1,1,1)] void main() {}",
		"main", "cs_5_0");

	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr),
		"H7-53 serialize empty RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(
		0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)),
		"H7-53 create empty RS");

	auto makeGfxPso = [&](ID3DBlob *psBlob, uint64_t &outPsHash) -> ComPtr<ID3D12PipelineState> {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rs.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)),
			"H7-53 create gfx PSO");
		DX12PsoShaderInfo info{};
		H7Require(DX12GetPipelineStateShaderInfo(
			DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &info) && info.hasPS,
			"H7-53 gfx PSO PS hash available");
		outPsHash = info.ps;
		return pso;
	};

	uint64_t psPlainHash = 0, psPostOneShotHash = 0, psPreOnePostPersistHash = 0;
	uint64_t psPreAndPostOneShotHash = 0, psIndirectHash = 0;
	ComPtr<ID3D12PipelineState> psoPlain = makeGfxPso(psPlainBlob.Get(), psPlainHash);
	ComPtr<ID3D12PipelineState> psoPostOneShot = makeGfxPso(psPostOneShotBlob.Get(), psPostOneShotHash);
	ComPtr<ID3D12PipelineState> psoPreOnePostPersist = makeGfxPso(psPreOnePostPersistBlob.Get(), psPreOnePostPersistHash);
	ComPtr<ID3D12PipelineState> psoPreAndPostOneShot = makeGfxPso(psPreAndPostOneShotBlob.Get(), psPreAndPostOneShotHash);
	ComPtr<ID3D12PipelineState> psoIndirect = makeGfxPso(psIndirectBlob.Get(), psIndirectHash);

	D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
	cpd.pRootSignature = rs.Get();
	cpd.CS = { csPostBlob->GetBufferPointer(), csPostBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> psoCsPost;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&psoCsPost)),
		"H7-53 create cs PSO");
	DX12PsoShaderInfo csInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(
		DX12WrapperRuntimeUtils::UnwrapPipelineState(psoCsPost.Get()), &csInfo) && csInfo.hasCS,
		"H7-53 cs PSO CS hash available");

	ComPtr<ID3D12Resource> rt = CreateH7Texture2D(
		ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
	rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtvHeapDesc.NumDescriptors = 1;
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)),
		"H7-53 create RTV heap");
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	const D3D12_DRAW_ARGUMENTS drawArgs{ 3, 1, 0, 0 };
	ComPtr<ID3D12Resource> indirectArgBuf = CreateH7UploadBuffer(
		ctx.wrappedDevice.Get(), sizeof(drawArgs), &drawArgs);
	D3D12_INDIRECT_ARGUMENT_DESC indArgDesc{};
	indArgDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
	D3D12_COMMAND_SIGNATURE_DESC cmdSigDesc{};
	cmdSigDesc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
	cmdSigDesc.NumArgumentDescs = 1;
	cmdSigDesc.pArgumentDescs = &indArgDesc;
	ComPtr<ID3D12CommandSignature> drawIndirectSig;
	H7CheckHr(ctx.wrappedDevice->CreateCommandSignature(&cmdSigDesc, nullptr, IID_PPV_ARGS(&drawIndirectSig)),
		"H7-53 create DrawInstancedIndirect command signature");

	// Write INI covering [Constants], [Present], [ClearRenderTargetView], [Key*],
	// ExecuteIndirect ShaderOverride, and pre/post analyse_options ShaderOverrides.
	const auto iniPath = dir / L"h7_53.ini";
	{
		std::ostringstream ini;
		ini << "[Hunting]\n"
			<< "hunting = 1\n"
			<< "analyse_options = dump_ib\n"
			<< "[Constants]\n"
			<< "global $present_mode = 0\n"
			<< "global $clear_mode = 0\n"
			<< "global $indirect_mode = 0\n"
			<< "analyse_options = dump_vb persist\n"
			<< "[Present]\n"
			<< "if $present_mode == 1\n"
			<< "  analyse_options = dump_rt persist\n"
			<< "elif $present_mode == 2\n"
			<< "  analyse_options = dump_cb\n"
			<< "endif\n"
			<< "[ClearRenderTargetView]\n"
			<< "if $clear_mode == 1\n"
			<< "  analyse_options = dump_tex persist\n"
			<< "elif $clear_mode == 2\n"
			<< "  post analyse_options = dump_cb\n"
			<< "endif\n"
			<< "[KeyH753Trigger]\n"
			<< "key = F16\n"
			<< "run = CommandListH753Key\n"
			<< "[CommandListH753Key]\n"
			<< "analyse_options = dump_rt dump_cb persist\n"
			<< "[ShaderOverridePostOneShot]\n"
			<< "hash = " << HexHash64(psPostOneShotHash) << "\n"
			<< "post analyse_options = dump_rt\n"
			<< "[ShaderOverridePreOnePostPersist]\n"
			<< "hash = " << HexHash64(psPreOnePostPersistHash) << "\n"
			<< "analyse_options = dump_cb\n"
			<< "post analyse_options = dump_vb persist\n"
			<< "[ShaderOverridePreAndPostOneShot]\n"
			<< "hash = " << HexHash64(psPreAndPostOneShotHash) << "\n"
			<< "analyse_options = dump_cb\n"
			<< "post analyse_options = dump_rt\n"
			<< "[ShaderOverrideIndirect]\n"
			<< "hash = " << HexHash64(psIndirectHash) << "\n"
			<< "if $indirect_mode == 1\n"
			<< "  analyse_options = dump_indirect\n"
			<< "elif $indirect_mode == 2\n"
			<< "  post analyse_options = dump_vb persist\n"
			<< "endif\n"
			<< "[ShaderOverrideCsPost]\n"
			<< "hash = " << HexHash64(csInfo.cs) << "\n"
			<< "post analyse_options = dump_cb\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-53 initial load");

	// Start a real Frame Analysis capture session with default = dump_ib.
	const auto faDir = dir / L"FrameAnalysis-h7-53";
	wchar_t faDirBuf[MAX_PATH]{};
	UINT64 faSession = 0;
	H7Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faDir.c_str()), "H7-53 begin FA dir");
	DX12FrameAnalysis::RequestCapture();
	DX12FrameAnalysis::BeginCapture();
	H7Require(DX12FrameAnalysisState::GetPath(faDirBuf, ARRAYSIZE(faDirBuf), &faSession), "H7-53 FA path active");
	DX12CaptureLedger::BeginCapture(faSession);
	const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();
	DX12AnalysisOptions::CaptureSettings baseSettings{};
	baseSettings.options = DX12AnalysisOptions::Ib;
	DX12AnalysisOptions::Reset(ledgerId, baseSettings);
	DX12HotPathState::Update();

	auto resetCaptureToIb = [&]() {
		DX12AnalysisOptions::Reset(ledgerId, baseSettings);
	};

	// 1. [Constants] analyse_options = dump_vb persist without any active Draw/Dispatch Call!
	resetCaptureToIb();
	LoadH7Ini(iniPath, "H7-53 reload [Constants] during active FA");
	H7Require(DX12AnalysisOptions::ActiveOptionsFast() == DX12AnalysisOptions::Vb,
		"H7-53 [Constants] persist analyse_options applies outside Draw/Dispatch");

	// 2. [Present] persist + one-shot outside Draw/Dispatch.
	resetCaptureToIb();
	DX12PresentCall presCall{};
	MigotoCommandVmUtils::SetGlobal(L"$present_mode", 1.0);
	DX12ModRunPresentPhase(nullptr, presCall, false);
	H7Require(DX12AnalysisOptions::ActiveOptionsFast() == DX12AnalysisOptions::Rt,
		"H7-53 [Present] persist analyse_options updates ActiveOptionsFast");

	// [Present] one-shot (dump_cb) should apply ONLY to the next draw, then revert to persistent (dump_rt).
	MigotoCommandVmUtils::SetGlobal(L"$present_mode", 2.0);
	DX12ModRunPresentPhase(nullptr, presCall, false);
	H7Require(DX12AnalysisOptions::ActiveOptionsFast() == DX12AnalysisOptions::Rt,
		"H7-53 [Present] one-shot does not clobber persistent options");
	H7Require(DX12AnalysisOptions::CurrentCallOptionsFast() == DX12AnalysisOptions::Cb,
		"H7-53 [Present] one-shot visible via CurrentCallOptionsFast before next draw");

	const D3D12_VIEWPORT vp{ 0, 0, 16, 16, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 16, 16 };
	auto recordPlainDraw = [&](ID3D12PipelineState *pso) -> UINT64 {
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(pso);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		const UINT64 before = static_cast<UINT64>(DX12BindingTrackerState::GlobalDrawSerial);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		const UINT64 after = static_cast<UINT64>(DX12BindingTrackerState::GlobalDrawSerial);
		H7Require(after > before, "H7-53 draw recorded binding serial");
		return after;
	};

	ctx.Reset();
	const UINT64 drawAfterPresentOneShot = recordPlainDraw(psoPlain.Get());
	const UINT64 drawAfterPresentRevert = recordPlainDraw(psoPlain.Get());

	// 3. [Key*] persist outside Draw/Dispatch.
	H7Require(DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListH753Key", false),
		"H7-53 RunKeyCommandPhase executed");
	H7Require(DX12AnalysisOptions::ActiveOptionsFast() == (DX12AnalysisOptions::Rt | DX12AnalysisOptions::Cb),
		"H7-53 [Key*] persist analyse_options applies outside Draw/Dispatch");
	const UINT64 drawAfterKeyPersist = recordPlainDraw(psoPlain.Get());

	// 4. [ClearRenderTargetView] persist + post one-shot outside Draw/Dispatch.
	const float clearColor[4] = { 0, 0, 0, 1 };
	MigotoCommandVmUtils::SetGlobal(L"$clear_mode", 1.0);
	ctx.list->ClearRenderTargetView(rtvH, clearColor, 0, nullptr);
	H7Require(DX12AnalysisOptions::ActiveOptionsFast() == DX12AnalysisOptions::Srv,
		"H7-53 [ClearRenderTargetView] persist analyse_options updates ActiveOptionsFast");
	const UINT64 drawAfterClearPersist = recordPlainDraw(psoPlain.Get());

	MigotoCommandVmUtils::SetGlobal(L"$clear_mode", 2.0);
	ctx.list->ClearRenderTargetView(rtvH, clearColor, 0, nullptr);
	const UINT64 drawAfterClearPostOneShot = recordPlainDraw(psoPlain.Get());
	const UINT64 drawAfterClearPostRevert = recordPlainDraw(psoPlain.Get());
	MigotoCommandVmUtils::SetGlobal(L"$clear_mode", 0.0);

	// 5. post analyse_options timing parity on direct Draw & Compute Dispatch.
	ctx.ExecuteAndWait();
	{
		const auto snap = DX12AnalysisOptions::Snapshot();
		H7Require(snap.Options(drawAfterPresentOneShot, 0) == DX12AnalysisOptions::Cb,
			"H7-53 draw 1 consumes [Present] pending one-shot (dump_cb)");
		H7Require(snap.Options(drawAfterPresentRevert, 0) == DX12AnalysisOptions::Rt,
			"H7-53 draw 2 reverts to [Present] persistent (dump_rt)");
		H7Require(snap.Options(drawAfterKeyPersist, 0) == (DX12AnalysisOptions::Rt | DX12AnalysisOptions::Cb),
			"H7-53 draw 3 inherits [Key*] persistent (dump_rt | dump_cb)");
		H7Require(snap.Options(drawAfterClearPersist, 0) == DX12AnalysisOptions::Srv,
			"H7-53 draw 4 inherits [Clear*] persistent (dump_srv)");
		H7Require(snap.Options(drawAfterClearPostOneShot, 0) == DX12AnalysisOptions::Cb,
			"H7-53 draw 5 consumes [Clear*] post one-shot (dump_cb)");
		H7Require(snap.Options(drawAfterClearPostRevert, 0) == DX12AnalysisOptions::Srv,
			"H7-53 draw 6 reverts to [Clear*] persistent (dump_srv)");
	}

	resetCaptureToIb();
	ctx.Reset();
	// 5a: post-only one-shot (dump_rt) applies to this draw, NOT next draw.
	const UINT64 drawPostOneShot = recordPlainDraw(psoPostOneShot.Get());
	const UINT64 drawAfterPostOneShot = recordPlainDraw(psoPlain.Get());
	// 5b: pre one-shot (dump_cb) + post persist (dump_vb persist): this draw gets dump_cb, next gets dump_vb.
	const UINT64 drawPreOnePostPersist = recordPlainDraw(psoPreOnePostPersist.Get());
	const UINT64 drawAfterPreOnePostPersist = recordPlainDraw(psoPlain.Get());
	// 5c: pre one-shot (dump_cb) + post one-shot (dump_rt): this draw gets dump_cb|dump_rt, next reverts to dump_vb.
	const UINT64 drawPreAndPostOneShot = recordPlainDraw(psoPreAndPostOneShot.Get());
	const UINT64 drawAfterPreAndPostOneShot = recordPlainDraw(psoPlain.Get());
	// 5d: compute Dispatch with post one-shot (dump_cb).
	ctx.list->SetComputeRootSignature(rs.Get());
	ctx.list->SetPipelineState(psoCsPost.Get());
	const UINT64 dispBefore = static_cast<UINT64>(DX12BindingTrackerState::GlobalDispatchSerial);
	ctx.list->Dispatch(1, 1, 1);
	const UINT64 dispPostOneShot = static_cast<UINT64>(DX12BindingTrackerState::GlobalDispatchSerial);
	H7Require(dispPostOneShot > dispBefore, "H7-53 dispatch recorded binding serial");
	ctx.ExecuteAndWait();
	{
		const auto snap = DX12AnalysisOptions::Snapshot();
		H7Require(snap.Options(drawPostOneShot, 0) == DX12AnalysisOptions::Rt,
			"H7-53 post analyse_options one-shot applies to its own draw");
		H7Require(snap.Options(drawAfterPostOneShot, 0) == DX12AnalysisOptions::Ib,
			"H7-53 post analyse_options one-shot does not leak to next draw");
		H7Require(snap.Options(drawPreOnePostPersist, 0) == DX12AnalysisOptions::Cb,
			"H7-53 pre one-shot wins over post persist on same draw");
		H7Require(snap.Options(drawAfterPreOnePostPersist, 0) == DX12AnalysisOptions::Vb,
			"H7-53 post persist applies to subsequent draw");
		H7Require(snap.Options(drawPreAndPostOneShot, 0) == (DX12AnalysisOptions::Cb | DX12AnalysisOptions::Rt),
			"H7-53 pre + post one-shots merge on same draw");
		H7Require(snap.Options(drawAfterPreAndPostOneShot, 0) == DX12AnalysisOptions::Vb,
			"H7-53 merged pre+post one-shots do not leak to next draw");
		H7Require(snap.Options(0, dispPostOneShot) == DX12AnalysisOptions::Cb,
			"H7-53 compute Dispatch post analyse_options one-shot applies to dispatch");
	}

	// 6. ExecuteIndirect: pre one-shot dump_indirect triggers indirect arg readback without leaking,
	//    and post persist updates ActiveOptionsFast for subsequent draws.
	resetCaptureToIb();
	ctx.Reset();
	MigotoCommandVmUtils::SetGlobal(L"$indirect_mode", 1.0);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetPipelineState(psoIndirect.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->ExecuteIndirect(drawIndirectSig.Get(), 1, indirectArgBuf.Get(), 0, nullptr, 0);
	const UINT64 drawAfterIndirectOneShot = recordPlainDraw(psoPlain.Get());

	MigotoCommandVmUtils::SetGlobal(L"$indirect_mode", 2.0);
	ctx.list->SetPipelineState(psoIndirect.Get());
	ctx.list->ExecuteIndirect(drawIndirectSig.Get(), 1, indirectArgBuf.Get(), 0, nullptr, 0);
	H7Require(DX12AnalysisOptions::ActiveOptionsFast() == DX12AnalysisOptions::Vb,
		"H7-53 ExecuteIndirect post persist updates ActiveOptionsFast");
	const UINT64 drawAfterIndirectPersist = recordPlainDraw(psoPlain.Get());

	ctx.ExecuteAndWait();
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-53 WARP draws/clears/ExecuteIndirect had 0 debug errors");

	{
		const auto snap = DX12AnalysisOptions::Snapshot();
		H7Require(snap.Options(drawAfterIndirectOneShot, 0) == DX12AnalysisOptions::Ib,
			"H7-53 ExecuteIndirect one-shot dump_indirect does not leak to next draw");
		H7Require(snap.Options(drawAfterIndirectPersist, 0) == DX12AnalysisOptions::Vb,
			"H7-53 ExecuteIndirect post persist applies to subsequent draw");
	}
	DX12FrameAnalysis::EndCapture(faSession);
	{
		const auto jobs = DX12FrameAnalysisState::TakeCommandReadbacks(faSession);
		bool sawIndirectArgs = false;
		for (const auto &job : jobs) {
			if (job && job->filePrefix == L"indirect" && job->label == L"args")
				sawIndirectArgs = true;
		}
		H7Require(sawIndirectArgs,
			"H7-53 ExecuteIndirect pre one-shot analyse_options = dump_indirect captured indirect args");
	}

	// Clean up Frame Analysis state & reload empty INI.
	DX12AnalysisOptions::EndCapture();
	DX12CaptureLedger::EndCapture(ledgerId, faSession);
	DX12CaptureLedger::Clear(ledgerId);
	DX12FrameAnalysis::End(faSession);
	DX12AnalysisOptions::Reset(0);
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-53-analyse-options-outside-draw-and-post\n");
}

void TestH754FaClearRtAndDumpIndirectParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h7_54_fa_clear_rt_indirect";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Shaders:
	//    - Graphics VS/PS: draws a 1x1 pixel at (0,0) into 4x4 RTV (green) and writes u0[0] = 0xCAFEBABEu.
	//    - Graphics PS2 (second draw): draws pixel (1,1) into same RTV (blue) and writes u0[2] = 0x55667788u.
	//    - Compute CS1 (override): writes u0[0] = 0xABCD1234u and u1[(0,0)] = float4(0,1,0,1).
	//    - Compute CS2 (plain, no override): writes u0[0] = 0x00000042u.
	const char *vsSrc = R"(
		float4 main(uint id : SV_VertexID) : SV_Position {
			float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
			return float4(p[id % 3], 0.0f, 1.0f);
		}
	)";
	const char *psDraw1Src = R"(
		RWStructuredBuffer<uint> gOut : register(u1);
		float4 main(float4 pos : SV_Position) : SV_Target {
			gOut[0] = 0xCAFEBABEu;
			return float4(0.0f, 1.0f, 0.0f, 1.0f);
		}
	)";
	const char *psDraw2Src = R"(
		RWStructuredBuffer<uint> gOut : register(u1);
		float4 main(float4 pos : SV_Position) : SV_Target {
			gOut[2] = 0x55667788u;
			return float4(0.0f, 0.0f, 1.0f, 1.0f);
		}
	)";
	const char *csClearSrc = R"(
		RWStructuredBuffer<uint> gBuf : register(u0);
		RWTexture2D<unorm float4> gTex : register(u1);
		[numthreads(1, 1, 1)]
		void main(uint3 tid : SV_DispatchThreadID) {
			gBuf[0] = 0xABCD1234u;
			gTex[uint2(0, 0)] = float4(0.0f, 1.0f, 0.0f, 1.0f);
		}
	)";
	const char *csPlainSrc = R"(
		RWStructuredBuffer<uint> gBuf : register(u0);
		[numthreads(1, 1, 1)]
		void main(uint3 tid : SV_DispatchThreadID) {
			gBuf[0] = 0x00000042u;
		}
	)";

	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto ps1Blob = CompileH7Shader(psDraw1Src, "main", "ps_5_0");
	auto ps2Blob = CompileH7Shader(psDraw2Src, "main", "ps_5_0");
	auto cs1Blob = CompileH7Shader(csClearSrc, "main", "cs_5_0");
	auto cs2Blob = CompileH7Shader(csPlainSrc, "main", "cs_5_0");

	// Graphics root signature: param 0 = 1 root constant (b0) for padded DrawIndexed indirect test,
	// param 1 = UAV descriptor table (u0).
	D3D12_DESCRIPTOR_RANGE gfxUavRange{};
	gfxUavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	gfxUavRange.NumDescriptors = 1;
	gfxUavRange.BaseShaderRegister = 1;
	D3D12_ROOT_PARAMETER gfxParams[2]{};
	gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	gfxParams[0].Constants.ShaderRegister = 0;
	gfxParams[0].Constants.RegisterSpace = 0;
	gfxParams[0].Constants.Num32BitValues = 1;
	gfxParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[1].DescriptorTable.NumDescriptorRanges = 1;
	gfxParams[1].DescriptorTable.pDescriptorRanges = &gfxUavRange;
	gfxParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{};
	gfxRsDesc.NumParameters = 2;
	gfxRsDesc.pParameters = gfxParams;
	ComPtr<ID3DBlob> gfxRsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &rsErr),
		"serialize gfx root sig");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&gfxRs)), "create gfx root sig");

	// Compute root signature: param 0 = UAV descriptor table (u0..u1).
	D3D12_DESCRIPTOR_RANGE csUavRange{};
	csUavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	csUavRange.NumDescriptors = 2;
	csUavRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER csParam{};
	csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParam.DescriptorTable.NumDescriptorRanges = 1;
	csParam.DescriptorTable.pDescriptorRanges = &csUavRange;
	csParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{};
	csRsDesc.NumParameters = 1;
	csRsDesc.pParameters = &csParam;
	ComPtr<ID3DBlob> csRsBlob;
	H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr),
		"serialize cs root sig");
	ComPtr<ID3D12RootSignature> csRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRs)), "create cs root sig");

	auto makeGfxPso = [&](ID3DBlob *ps) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = gfxRs.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "create gfx pso");
		return pso;
	};
	auto makeCsPso = [&](ID3DBlob *cs) {
		D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = csRs.Get();
		pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), "create cs pso");
		return pso;
	};

	auto psoDraw1 = makeGfxPso(ps1Blob.Get());
	auto psoDraw2 = makeGfxPso(ps2Blob.Get());
	auto psoCs1 = makeCsPso(cs1Blob.Get());
	auto psoCs2 = makeCsPso(cs2Blob.Get());

	DX12PsoShaderInfo ps1Info{}, cs1Info{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoDraw1.Get()), &ps1Info) && ps1Info.ps,
		"H7-54 ps1 hash");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoCs1.Get()), &cs1Info) && cs1Info.cs,
		"H7-54 cs1 hash");

	// Write INI: [ShaderOverrideDrawClearRt] triggers one-shot clear_rt in pre-phase,
	//            [ShaderOverrideCsClearRt] triggers one-shot clear_rt in pre-phase.
	std::ostringstream ini;
	ini << "[Constants]\n"
		<< "[ShaderOverrideDrawClearRt]\n"
		<< "hash = " << HexHash64(ps1Info.ps) << "\n"
		<< "analyse_options = clear_rt\n"
		<< "[ShaderOverrideCsClearRt]\n"
		<< "hash = " << HexHash64(cs1Info.cs) << "\n"
		<< "analyse_options = clear_rt\n";
	const auto iniPath = dir / L"d3dx.ini";
	WriteH7TextFile(iniPath, ini.str());
	LoadH7Ini(iniPath, "H7-54 load ini");

	// Create RTV (4x4), graphics UAV buffer (4 uints), compute UAV buffer1 (4 uints),
	// compute UAV texture (4x4), compute UAV buffer2 (4 uints for non-overridden persistent clear_rt).
	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
	auto csUavTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);

	auto createUavBuf = [&](uint32_t fillVal) {
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = 16;
		rd.Height = 1;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> buf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)), "create uav buf");
		const std::array<uint32_t, 4> init{ fillVal, fillVal, fillVal, fillVal };
		auto up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(init), init.data());
		ctx.Reset();
		ctx.list->CopyBufferRegion(buf.Get(), 0, up.Get(), 0, sizeof(init));
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		return buf;
	};
	auto readbackBuf4 = [&](ID3D12Resource *buf, D3D12_RESOURCE_STATES state) {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 16);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		ctx.list->CopyBufferRegion(rb.Get(), 0, buf, 0, 16);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, state };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint32_t, 4> out{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 16 };
		H7CheckHr(rb->Map(0, &rng, &p), "map uav readback");
		std::memcpy(out.data(), p, 16);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return out;
	};
	auto readbackTexPixelAt = [&](ID3D12Resource *tex, D3D12_RESOURCE_STATES state, UINT x, UINT y) {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{};
		src.pResource = tex;
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION dst{};
		dst.pResource = rb.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, state };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 };
		H7CheckHr(rb->Map(0, &rng, &p), "map tex readback");
		std::memcpy(px.data(), static_cast<const uint8_t *>(p) + y * 256u + x * 4u, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	UploadH7Texture2DRgba8(ctx, rtvTex.Get(), 4, 4, { 255, 0, 255, 255 }, D3D12_RESOURCE_STATE_RENDER_TARGET);
	UploadH7Texture2DRgba8(ctx, csUavTex.Get(), 4, 4, { 255, 0, 255, 255 }, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	auto gfxUavBuf = createUavBuf(0x11223344u);
	auto csUavBuf1 = createUavBuf(0x22334455u);
	auto csUavBuf2 = createUavBuf(0x33445566u);

	// Descriptor heaps: RTV heap (1 slot), shader-visible CBV/SRV/UAV heap (5 slots):
	// slot 0: gfxUavBuf, slot 1: csUavBuf1, slot 2: csUavTex, slot 3: csUavBuf2, slot 4: csUavTex (for cs2).
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "create rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	D3D12_DESCRIPTOR_HEAP_DESC uavHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> uavHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&uavHd, IID_PPV_ARGS(&uavHeap)), "create uav heap");
	const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto uavCpu = [&](UINT slot) {
		auto h = uavHeap->GetCPUDescriptorHandleForHeapStart();
		h.ptr += static_cast<SIZE_T>(slot) * inc;
		return h;
	};
	auto uavGpu = [&](UINT slot) {
		auto h = uavHeap->GetGPUDescriptorHandleForHeapStart();
		h.ptr += static_cast<UINT64>(slot) * inc;
		return h;
	};
	D3D12_UNORDERED_ACCESS_VIEW_DESC bufUavDesc{};
	bufUavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	bufUavDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufUavDesc.Buffer.FirstElement = 0;
	bufUavDesc.Buffer.NumElements = 4;
	bufUavDesc.Buffer.StructureByteStride = 4;
	ctx.wrappedDevice->CreateUnorderedAccessView(gfxUavBuf.Get(), nullptr, &bufUavDesc, uavCpu(0));
	ctx.wrappedDevice->CreateUnorderedAccessView(csUavBuf1.Get(), nullptr, &bufUavDesc, uavCpu(1));
	D3D12_UNORDERED_ACCESS_VIEW_DESC texUavDesc{};
	texUavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	texUavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	ctx.wrappedDevice->CreateUnorderedAccessView(csUavTex.Get(), nullptr, &texUavDesc, uavCpu(2));
	ctx.wrappedDevice->CreateUnorderedAccessView(csUavBuf2.Get(), nullptr, &bufUavDesc, uavCpu(3));
	ctx.wrappedDevice->CreateUnorderedAccessView(csUavTex.Get(), nullptr, &texUavDesc, uavCpu(4));

	// Start Frame Analysis session #1 (clear_rt tests) with baseline dump_ib (NO clear_rt yet!).
	const auto faDir1 = dir / L"fa_clear_rt";
	wchar_t faDirBuf[MAX_PATH]{};
	UINT64 faSession1 = 0;
	H7Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faDir1.c_str()), "H7-54 begin FA dir 1");
	DX12FrameAnalysis::RequestCapture();
	DX12FrameAnalysis::BeginCapture();
	H7Require(DX12FrameAnalysisState::GetPath(faDirBuf, ARRAYSIZE(faDirBuf), &faSession1), "H7-54 FA dir 1 active");
	DX12CaptureLedger::BeginCapture(faSession1);
	const UINT64 ledgerId1 = DX12CaptureLedger::CurrentCaptureSessionId();
	DX12AnalysisOptions::CaptureSettings baseIbSettings{};
	baseIbSettings.options = DX12AnalysisOptions::Ib;
	DX12AnalysisOptions::Reset(ledgerId1, baseIbSettings);
	DX12HotPathState::Update();

	ctx.Reset();
	ID3D12DescriptorHeap *heaps[] = { uavHeap.Get() };
	ctx.list->SetDescriptorHeaps(1, heaps);

	// 1a. Pre-command ShaderOverride triggers one-shot clear_rt on Draw #1 -> clears rtvTex AND gfxUavBuf,
	//     then Draw #1 writes pixel (0,0) = green and gfxUavBuf[0] = 0xCAFEBABEu.
	D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	D3D12_RECT sc00{ 0, 0, 1, 1 };
	D3D12_RECT sc11{ 1, 1, 2, 2 };
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(1, uavGpu(0));
	ctx.list->SetPipelineState(psoDraw1.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc00);
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->DrawInstanced(3, 1, 0, 0);

	// 1b. Second Draw on SAME rtvTex & gfxUavBuf with persistent clear_rt -> MUST NOT re-clear pixel (0,0) or u0[0]!
	DX12AnalysisOptions::Call::Trigger(DX12AnalysisOptions::Persist | DX12AnalysisOptions::ClearRt);
	ctx.list->SetPipelineState(psoDraw2.Get());
	ctx.list->RSSetScissorRects(1, &sc11);
	ctx.list->DrawInstanced(3, 1, 0, 0);

	// 1c. Reset active options back to Ib (no clear_rt), then Dispatch CS1 whose pre-command triggers clear_rt:
	//     clears csUavBuf1 AND csUavTex before CS1 writes csUavBuf1[0] and csUavTex(0,0).
	DX12AnalysisOptions::Call::Trigger(DX12AnalysisOptions::Persist | DX12AnalysisOptions::Ib);
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetComputeRootDescriptorTable(0, uavGpu(1));
	ctx.list->SetPipelineState(psoCs1.Get());
	ctx.list->Dispatch(1, 1, 1);

	// 1d. Enable persistent clear_rt and Dispatch non-overridden CS2 -> clears csUavBuf2 before CS2 writes [0].
	DX12AnalysisOptions::Call::Trigger(DX12AnalysisOptions::Persist | DX12AnalysisOptions::ClearRt);
	ctx.list->SetComputeRootDescriptorTable(0, uavGpu(3));
	ctx.list->SetPipelineState(psoCs2.Get());
	ctx.list->Dispatch(1, 1, 1);

	ctx.ExecuteAndWait();
	DX12FrameAnalysis::EndCapture(faSession1);
	DX12AnalysisOptions::EndCapture();
	DX12CaptureLedger::EndCapture(ledgerId1, faSession1);
	DX12CaptureLedger::Clear(ledgerId1);
	DX12FrameAnalysis::End(faSession1);

	// Verify GPU readbacks for clear_rt!
	const auto rtvPx00 = readbackTexPixelAt(rtvTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 0);
	const auto rtvPx11 = readbackTexPixelAt(rtvTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	const auto rtvPx22 = readbackTexPixelAt(rtvTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 2, 2);
	H7Require(rtvPx22[0] == 0 && rtvPx22[1] == 0 && rtvPx22[2] == 0 && rtvPx22[3] == 0,
		"H7-54 pre-command clear_rt cleared RTV untouched pixel (2,2) to zero");
	H7Require(rtvPx00[1] == 255 && rtvPx00[0] == 0,
		"H7-54 clear_rt ran before draw 1 and did not re-clear on draw 2 (pixel 0,0 stays green)");
	H7Require(rtvPx11[2] == 255 && rtvPx11[0] == 0,
		"H7-54 draw 2 wrote pixel (1,1) blue cleanly");

	const auto gfxUavData = readbackBuf4(gfxUavBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	H7Require(gfxUavData[0] == 0xCAFEBABEu,
		"H7-54 graphics UAV cleared before draw 1 and preserved across draw 2");
	H7Require(gfxUavData[1] == 0u && gfxUavData[3] == 0u,
		"H7-54 graphics UAV untouched elements cleared to 0 by clear_rt");
	H7Require(gfxUavData[2] == 0x55667788u,
		"H7-54 graphics UAV element 2 written by draw 2");

	const auto csBuf1Data = readbackBuf4(csUavBuf1.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	H7Require(csBuf1Data[0] == 0xABCD1234u && csBuf1Data[1] == 0u && csBuf1Data[2] == 0u && csBuf1Data[3] == 0u,
		"H7-54 pre-command clear_rt cleared compute UAV buffer before CS1 wrote element 0");
	const auto csTexPx00 = readbackTexPixelAt(csUavTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0, 0);
	const auto csTexPx22 = readbackTexPixelAt(csUavTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 2, 2);
	H7Require(csTexPx22[0] == 0 && csTexPx22[1] == 0 && csTexPx22[2] == 0 && csTexPx22[3] == 0,
		"H7-54 pre-command clear_rt cleared compute UAV texture pixel (2,2) to zero");
	H7Require(csTexPx00[1] == 255 && csTexPx00[0] == 0,
		"H7-54 pre-command clear_rt ran before CS1 wrote pixel (0,0) green");

	const auto csBuf2Data = readbackBuf4(csUavBuf2.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	H7Require(csBuf2Data[0] == 0x00000042u && csBuf2Data[1] == 0u && csBuf2Data[2] == 0u && csBuf2Data[3] == 0u,
		"H7-54 persistent clear_rt cleared non-overridden compute UAV buffer before CS2");

	// 2. dump_indirect tests:
	//    2a. dump_ib (WITHOUT dump_indirect) triggers DrawIndexedInstancedIndirect arg readback
	//        with padded multi-arg command signature ([CONSTANT(1), DRAW_INDEXED], stride=32, args offset=4).
	//    2b. dump_indirect triggers DrawInstancedIndirect + countBuffer AND DispatchIndirect,
	//        writing human-readable .txt files matching DX11 indirect format.
	D3D12_INDIRECT_ARGUMENT_DESC drawIndexedArgsDesc[2]{};
	drawIndexedArgsDesc[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
	drawIndexedArgsDesc[0].Constant.RootParameterIndex = 0;
	drawIndexedArgsDesc[0].Constant.DestOffsetIn32BitValues = 0;
	drawIndexedArgsDesc[0].Constant.Num32BitValuesToSet = 1;
	drawIndexedArgsDesc[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
	D3D12_COMMAND_SIGNATURE_DESC sigIndexedDesc{};
	sigIndexedDesc.ByteStride = 32; // 4B constant + 20B draw_indexed + 8B trailing padding
	sigIndexedDesc.NumArgumentDescs = 2;
	sigIndexedDesc.pArgumentDescs = drawIndexedArgsDesc;
	ComPtr<ID3D12CommandSignature> sigDrawIndexed;
	H7CheckHr(ctx.wrappedDevice->CreateCommandSignature(&sigIndexedDesc, gfxRs.Get(), IID_PPV_ARGS(&sigDrawIndexed)),
		"create padded draw indexed command signature");

	D3D12_INDIRECT_ARGUMENT_DESC drawArgDesc{};
	drawArgDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
	D3D12_COMMAND_SIGNATURE_DESC sigDrawDesc{ sizeof(D3D12_DRAW_ARGUMENTS), 1, &drawArgDesc, 0 };
	ComPtr<ID3D12CommandSignature> sigDraw;
	H7CheckHr(ctx.wrappedDevice->CreateCommandSignature(&sigDrawDesc, nullptr, IID_PPV_ARGS(&sigDraw)),
		"create draw command signature");

	D3D12_INDIRECT_ARGUMENT_DESC dispArgDesc{};
	dispArgDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	D3D12_COMMAND_SIGNATURE_DESC sigDispDesc{ sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &dispArgDesc, 0 };
	ComPtr<ID3D12CommandSignature> sigDisp;
	H7CheckHr(ctx.wrappedDevice->CreateCommandSignature(&sigDispDesc, nullptr, IID_PPV_ARGS(&sigDisp)),
		"create dispatch command signature");

	// Index buffer with 12 uint16 indices so StartIndexLocation=3, IndexCountPerInstance=6 is valid.
	const std::array<uint16_t, 12> ibData{ 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2 };
	auto ibBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(ibData), ibData.data());
	D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), sizeof(ibData), DXGI_FORMAT_R16_UINT };

	// Padded DrawIndexed indirect buffer: [uint32 constant=77, D3D12_DRAW_INDEXED_ARGUMENTS, 8B pad]
	std::array<uint8_t, 32> drawIndexedBytes{};
	const uint32_t rootConstVal = 77u;
	D3D12_DRAW_INDEXED_ARGUMENTS drawIdxArgs{ 6u, 2u, 3u, -1, 4u };
	std::memcpy(drawIndexedBytes.data(), &rootConstVal, sizeof(rootConstVal));
	std::memcpy(drawIndexedBytes.data() + 4, &drawIdxArgs, sizeof(drawIdxArgs));
	auto drawIndexedArgBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), drawIndexedBytes.size(), drawIndexedBytes.data());

	const D3D12_DRAW_ARGUMENTS drawArgs{ 3u, 1u, 0u, 2u };
	auto drawArgBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(drawArgs), &drawArgs);
	const uint32_t cmdCount = 1u;
	auto countBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(cmdCount), &cmdCount);
	const D3D12_DISPATCH_ARGUMENTS dispArgs{ 2u, 3u, 4u };
	auto dispArgBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(dispArgs), &dispArgs);

	auto readAllIndirectTxt = [](const std::filesystem::path &faDirectory) {
		std::vector<std::pair<std::wstring, std::string>> files;
		for (const auto &entry : std::filesystem::directory_iterator(faDirectory)) {
			if (!entry.is_regular_file())
				continue;
			const auto name = entry.path().filename().wstring();
			if (name.find(L"indirect-") != std::wstring::npos && entry.path().extension() == L".txt") {
				std::ifstream in(entry.path());
				std::ostringstream ss;
				ss << in.rdbuf();
				files.emplace_back(name, ss.str());
			}
		}
		return files;
	};

	// 2a. Capture with ONLY dump_ib (no dump_indirect) -> DrawIndexedInstancedIndirect still dumps!
	const auto faDir2 = dir / L"fa_dump_ib_indirect";
	UINT64 faSession2 = 0;
	H7Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faDir2.c_str()), "H7-54 begin FA dir 2");
	DX12FrameAnalysis::RequestCapture();
	DX12FrameAnalysis::BeginCapture();
	H7Require(DX12FrameAnalysisState::GetPath(faDirBuf, ARRAYSIZE(faDirBuf), &faSession2), "H7-54 FA dir 2 active");
	DX12CaptureLedger::BeginCapture(faSession2);
	const UINT64 ledgerId2 = DX12CaptureLedger::CurrentCaptureSessionId();
	DX12AnalysisOptions::Reset(ledgerId2, baseIbSettings);
	DX12HotPathState::Update();

	ctx.Reset();
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(1, uavGpu(0));
	ctx.list->SetPipelineState(psoDraw2.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetIndexBuffer(&ibv);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc00);
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->ExecuteIndirect(sigDrawIndexed.Get(), 1, drawIndexedArgBuf.Get(), 0, nullptr, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();
	DX12FrameAnalysis::EndCapture(faSession2);
	DX12FrameAnalysis::FinishCommandReadbacks(faDir2.c_str(), faSession2);
	DX12AnalysisOptions::EndCapture();
	DX12CaptureLedger::EndCapture(ledgerId2, faSession2);
	DX12CaptureLedger::Clear(ledgerId2);
	DX12FrameAnalysis::End(faSession2);

	{
		const auto txts = readAllIndirectTxt(faDir2);
		H7Require(txts.size() == 1, "H7-54 dump_ib captured DrawIndexedInstancedIndirect args .txt");
		const std::string &text = txts[0].second;
		H7Require(text.find("index count per instance: 6\n") != std::string::npos, "H7-54 DrawIndexed index count");
		H7Require(text.find("instance count: 2\n") != std::string::npos, "H7-54 DrawIndexed instance count");
		H7Require(text.find("first index: 3\n") != std::string::npos, "H7-54 DrawIndexed first index");
		H7Require(text.find("base vertex: -1\n") != std::string::npos, "H7-54 DrawIndexed base vertex");
		H7Require(text.find("first instance: 4\n") != std::string::npos, "H7-54 DrawIndexed first instance");
	}

	// 2b. Capture with dump_indirect -> DrawInstancedIndirect (+ countBuffer) and DispatchIndirect!
	const auto faDir3 = dir / L"fa_dump_indirect_all";
	UINT64 faSession3 = 0;
	H7Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faDir3.c_str()), "H7-54 begin FA dir 3");
	DX12FrameAnalysis::RequestCapture();
	DX12FrameAnalysis::BeginCapture();
	H7Require(DX12FrameAnalysisState::GetPath(faDirBuf, ARRAYSIZE(faDirBuf), &faSession3), "H7-54 FA dir 3 active");
	DX12CaptureLedger::BeginCapture(faSession3);
	const UINT64 ledgerId3 = DX12CaptureLedger::CurrentCaptureSessionId();
	DX12AnalysisOptions::CaptureSettings indirectSettings{};
	indirectSettings.options = DX12AnalysisOptions::Indirect;
	DX12AnalysisOptions::Reset(ledgerId3, indirectSettings);
	DX12HotPathState::Update();

	ctx.Reset();
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(1, uavGpu(0));
	ctx.list->SetPipelineState(psoDraw2.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc00);
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->ExecuteIndirect(sigDraw.Get(), 1, drawArgBuf.Get(), 0, countBuf.Get(), 0);

	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetComputeRootDescriptorTable(0, uavGpu(3));
	ctx.list->SetPipelineState(psoCs2.Get());
	ctx.list->ExecuteIndirect(sigDisp.Get(), 1, dispArgBuf.Get(), 0, nullptr, 0);

	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();
	DX12FrameAnalysis::EndCapture(faSession3);
	DX12FrameAnalysis::FinishCommandReadbacks(faDir3.c_str(), faSession3);
	DX12AnalysisOptions::EndCapture();
	DX12CaptureLedger::EndCapture(ledgerId3, faSession3);
	DX12CaptureLedger::Clear(ledgerId3);
	DX12FrameAnalysis::End(faSession3);

	{
		const auto txts = readAllIndirectTxt(faDir3);
		bool sawDraw = false;
		bool sawCount = false;
		bool sawDispatch = false;
		for (const auto &[name, text] : txts) {
			if (name.find(L"-count.txt") != std::wstring::npos &&
				text.find("command count: 1\n") != std::string::npos) {
				sawCount = true;
			}
			if (text.find("vertex count per instance: 3\n") != std::string::npos &&
				text.find("instance count: 1\n") != std::string::npos &&
				text.find("first vertex: 0\n") != std::string::npos &&
				text.find("first instance: 2\n") != std::string::npos) {
				sawDraw = true;
			}
			if (text.find("thread group count X: 2\n") != std::string::npos &&
				text.find("thread group count Y: 3\n") != std::string::npos &&
				text.find("thread group count Z: 4\n") != std::string::npos) {
				sawDispatch = true;
			}
		}
		H7Require(sawDraw, "H7-54 dump_indirect formatted DrawInstancedIndirect .txt");
		H7Require(sawCount, "H7-54 dump_indirect formatted indirect count .txt");
		H7Require(sawDispatch, "H7-54 dump_indirect formatted DispatchIndirect .txt");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-54 WARP clear_rt + dump_indirect had 0 debug errors");

	DX12AnalysisOptions::Reset(0);
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-54-fa-clear-rt-and-dump-indirect\n");
}

void TestH755HuntingParityDetails(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h7_55_hunting_parity";
	const auto sfDir = dir / L"ShaderFixes";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(sfDir, ec);

	// 1. Shaders: VS reads float2 POSITION from VB0; PS outputs green.
	const char *vsSrc = R"(
		float4 main(float2 pos : POSITION) : SV_Position {
			return float4(pos, 0.0f, 1.0f);
		}
	)";
	const char *psSrc = R"(
		float4 main() : SV_Target {
			return float4(0.0f, 1.0f, 0.0f, 1.0f);
		}
	)";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-55 serialize rs");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-55 create rs");

	D3D12_INPUT_ELEMENT_DESC ie{};
	ie.SemanticName = "POSITION";
	ie.Format = DXGI_FORMAT_R32G32_FLOAT;
	ie.InputSlot = 0;
	ie.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.InputLayout = { &ie, 1 };
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-55 create pso");

	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-55 pso ps hash");

	// Left-half triangle (x in [-1, 0], covers pixels x=0..1) and Right-half replacement triangle (x in [0, 1], covers pixels x=2..3).
	const std::array<float, 6> leftVerts{ -1.0f, -1.0f, -1.0f, 3.0f, 0.0f, -1.0f };
	const std::array<float, 6> rightVerts{ 0.0f, -1.0f, 0.0f, 3.0f, 2.0f, -1.0f };
	const std::array<float, 8> slot1Verts{ -1.0f, -1.0f, -1.0f, -1.0f, -1.0f, 3.0f, 0.0f, -1.0f };
	const std::array<uint16_t, 3> ibData{ 0, 1, 2 };
	auto vbLeft = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(leftVerts), leftVerts.data());
	auto vbSlot1 = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(slot1Verts), slot1Verts.data());
	auto ibBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(ibData), ibData.data());
	D3D12_VERTEX_BUFFER_VIEW vbvLeft{ vbLeft->GetGPUVirtualAddress(), sizeof(leftVerts), 8 };
	D3D12_VERTEX_BUFFER_VIEW vbvSlot1{ vbSlot1->GetGPUVirtualAddress(), sizeof(slot1Verts), 8 };
	D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), sizeof(ibData), DXGI_FORMAT_R16_UINT };

	// Write raw binary VB file for ResourceRightHalf.
	const auto rightVbPath = dir / L"right_half.buf";
	{
		std::ofstream f(rightVbPath, std::ios::binary | std::ios::trunc);
		H7Require(f.good(), "H7-55 open right_half.buf");
		f.write(reinterpret_cast<const char *>(rightVerts.data()), sizeof(rightVerts));
	}

	// Write ShaderFix with top comment line for verbose_overlay ShaderFix info text check.
	WriteH7TextFile(sfDir / (HexHash64(psoInfo.ps) + "-ps_replace.txt"),
		"// H7-55 custom PS info\n"
		"float4 main() : SV_Target { return float4(0.0f, 1.0f, 0.0f, 1.0f); }\n");

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-55 create rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	auto readPixelAt = [&](UINT x, UINT y) {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rtvTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-55 map rb");
		std::memcpy(px.data(), static_cast<const uint8_t *>(p) + y * 256u + x * 4u, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Rendering]\noverride_directory = " << sfDir.string() << "\n"
			<< "[Hunting]\nhunting = 1\nverbose_overlay = 1\nmarking_mode = pink\nshow_original = VK_F21\n"
			<< "[ResourceRightHalf]\ntype = Buffer\nstride = 8\nfilename = right_half.buf\n"
			<< "[ShaderOverrideModMesh]\nhash = " << HexHash64(psoInfo.ps) << "\n"
			<< "vb0 = ResourceRightHalf\nhandling = skip\ndraw = 3, 0\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-55 load pink/modded hunting ini");
	DX12HuntResetSelection();
	DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED, -1, true, false, 1.0f, DX12HuntMarkingMode::Pink);
	DX12HotPathState::Update();

	auto renderWithClear = [&](const std::array<float, 4> &clearCol, bool bindSlot2Too) {
		ctx.Reset();
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandle, clearCol.data(), 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbvLeft);
		if (bindSlot2Too)
			ctx.list->IASetVertexBuffers(2, 1, &vbvLeft);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
		DX12HuntOnPresent();
	};

	// Baseline modded draw (no hunting target selected yet): right half (3,2) = green, left half (0,2) = black.
	renderWithClear({ 0.0f, 0.0f, 0.0f, 1.0f }, true);
	{
		const auto leftPx = readPixelAt(0, 2);
		const auto rightPx = readPixelAt(3, 2);
		H7Require(leftPx[1] == 0 && rightPx[1] == 255 && rightPx[0] == 0,
			"H7-55 baseline modded draw renders replacement right-half mesh in green");
	}

	// Arm PS + VB + IB hunting and run one draw so selections populate, then select PS/VB/IB.
	DX12HuntNextPS();
	DX12HuntNextVB();
	DX12HuntNextIB();
	renderWithClear({ 0.0f, 0.0f, 0.0f, 1.0f }, true);

	// 1a. marking_mode = pink with modded ShaderOverride replacement:
	//     Right half (modded mesh!) MUST be pink (255,0,255,255), left half MUST remain black!
	DX12HuntSetMarkingMode(DX12HuntMarkingMode::Pink);
	renderWithClear({ 0.0f, 0.0f, 0.0f, 1.0f }, true);
	{
		const auto leftPx = readPixelAt(0, 2);
		const auto rightPx = readPixelAt(3, 2);
		H7Require(leftPx[0] == 0 && leftPx[1] == 0 && leftPx[2] == 0,
			"H7-55 marking_mode=pink preserves handling=skip on original left-half mesh");
		H7Require(rightPx[0] == 255 && rightPx[1] == 0 && rightPx[2] == 255 && rightPx[3] == 255,
			"H7-55 marking_mode=pink renders modded replacement right-half mesh in bright pink");
	}

	// 1b. marking_mode = zero with modded ShaderOverride replacement:
	//     Clear to red -> right half MUST be zeroed (0,0,0,0), left half stays red (255,0,0,255)!
	DX12HuntSetMarkingMode(DX12HuntMarkingMode::Zero);
	renderWithClear({ 1.0f, 0.0f, 0.0f, 1.0f }, true);
	{
		const auto leftPx = readPixelAt(0, 2);
		const auto rightPx = readPixelAt(3, 2);
		H7Require(leftPx[0] == 255 && leftPx[1] == 0 && leftPx[2] == 0,
			"H7-55 marking_mode=zero preserves handling=skip on original left-half mesh");
		H7Require(rightPx[0] == 0 && rightPx[1] == 0 && rightPx[2] == 0 && rightPx[3] == 0,
			"H7-55 marking_mode=zero renders modded replacement right-half mesh as (0,0,0,0)");
	}

	// 1c. marking_mode = original:
	//     Reverts to original unmodded left-half mesh in green; right half stays black!
	DX12HuntSetMarkingMode(DX12HuntMarkingMode::Original);
	renderWithClear({ 0.0f, 0.0f, 0.0f, 1.0f }, true);
	{
		const auto leftPx = readPixelAt(0, 2);
		const auto rightPx = readPixelAt(3, 2);
		H7Require(leftPx[0] == 0 && leftPx[1] == 255 && leftPx[2] == 0,
			"H7-55 marking_mode=original restores unmodded original left-half mesh in green");
		H7Require(rightPx[0] == 0 && rightPx[1] == 0 && rightPx[2] == 0,
			"H7-55 marking_mode=original skips ShaderOverride replacement draw");
	}

	// 2. verbose_overlay = 1: verify [slots:0/2], VB(IndexCount:3,FirstIndex:0), IB(IndexCount:3,FirstIndex:0),
	//    and PS info line!
	{
		wchar_t overlay[2048]{};
		DX12HuntComposeOverlayText(overlay, ARRAYSIZE(overlay));
		const std::wstring text(overlay);
		H7Require(text.find(L"[slots:0/2]") != std::wstring::npos,
			"H7-55 verbose_overlay reports visited VB slot list [slots:0/2]");
		H7Require(text.find(L"VB(IndexCount:3,FirstIndex:0)") != std::wstring::npos,
			"H7-55 verbose_overlay reports real IndexCount/FirstIndex for indexed-only VB");
		H7Require(text.find(L"IB(IndexCount:3,FirstIndex:0)") != std::wstring::npos,
			"H7-55 verbose_overlay reports IB(IndexCount:3,FirstIndex:0)");
		H7Require(text.find(L"PS: H7-55 custom PS info") != std::wstring::npos,
			"H7-55 verbose_overlay includes ShaderFix info line");
	}

	// 2b. Non-indexed draw on VB slot 1: verify [slots:1] and VB(VertexCount:3,FirstVertex:1).
	DX12HuntResetSelection();
	DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED, -1, true, false, 1.0f, DX12HuntMarkingMode::Skip);
	DX12HuntNextVB();
	{
		ctx.Reset();
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(1, 1, &vbvSlot1);
		ctx.list->DrawInstanced(3, 1, 1, 0);
		ctx.ExecuteAndWait();
		DX12HuntOnPresent();

		wchar_t overlay[2048]{};
		DX12HuntComposeOverlayText(overlay, ARRAYSIZE(overlay));
		const std::wstring text(overlay);
		H7Require(text.find(L"[slots:1]") != std::wstring::npos &&
			text.find(L"VB(VertexCount:3,FirstVertex:1)") != std::wstring::npos,
			"H7-55 verbose_overlay reports [slots:1] and VB(VertexCount:3,FirstVertex:1) for non-indexed draw");
	}

	// 3. show_original gating: works in hunting=2 (soft disabled), blocked and cleared in hunting=0 (disabled).
	{
		std::ostringstream iniSoft;
		iniSoft << "[Hunting]\nhunting = 2\nshow_original = VK_F21\n";
		WriteH7TextFile(iniPath, iniSoft.str());
		LoadH7Ini(iniPath, "H7-55 load hunting=2");
		InterlockedExchange64(&DX12UiActions::PendingActions, 0);
		DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F21; }, 40000);
		DX12UiActions::Consume();
		H7Require(DX12HuntIsShowingOriginal(), "H7-55 show_original works under hunting=2");

		std::ostringstream iniOff;
		iniOff << "[Hunting]\nhunting = 0\nshow_original = VK_F21\n";
		WriteH7TextFile(iniPath, iniOff.str());
		LoadH7Ini(iniPath, "H7-55 load hunting=0");
		H7Require(!DX12HuntIsShowingOriginal(),
			"H7-55 reloading to hunting=0 clears active show_original");
		InterlockedExchange64(&DX12UiActions::PendingActions, 0);
		DX12UiActions::PollKeyboard([](int) { return false; }, 40100);
		DX12UiActions::Consume();
		DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F21; }, 40200);
		DX12UiActions::Consume();
		H7Require(!DX12HuntIsShowingOriginal(),
			"H7-55 show_original hotkey is disabled when hunting=0");
		DX12UiActions::PollKeyboard([](int) { return false; }, 40300);
		DX12UiActions::Consume();
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-55 WARP hunting parity had 0 debug errors");

	DX12HuntSetShowOriginal(false);
	DX12HuntResetSelection();
	DX12HuntApplyConfiguration(HUNTING_MODE_DISABLED);
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-55-hunting-parity-details\n");
}

void TestH704DirectSlotToIaParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h7_04_direct_slot_to_ia";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// VS reads float2 POSITION from VB0; PS outputs solid green.
	const char *vsSrc = R"(
		float4 main(float2 pos : POSITION) : SV_Position {
			return float4(pos, 0.0f, 1.0f);
		}
	)";
	const char *psSrc = R"(
		float4 main() : SV_Target {
			return float4(0.0f, 1.0f, 0.0f, 1.0f);
		}
	)";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");

	// Root signature with 1 root CBV (b0) and 1 SRV table (t0) so ps-cb0 and ps-t0 can be bound as IA sources.
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER params[2]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[0].Descriptor = { 0, 0 };
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[1].DescriptorTable = { 1, &srvRange };
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.NumParameters = 2;
	rsDesc.pParameters = params;
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-04 serialize rs");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-04 create rs");

	D3D12_INPUT_ELEMENT_DESC ie{};
	ie.SemanticName = "POSITION";
	ie.Format = DXGI_FORMAT_R32G32_FLOAT;
	ie.InputSlot = 0;
	ie.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.InputLayout = { &ie, 1 };
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-04 create pso");

	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-04 ps hash");

	// Geometry buffers:
	// - vbLeftRight (6 vertices): verts 0..2 = left half (x in [-1, 0]), verts 3..5 = right half (x in [0, 1]).
	// - vbRight (3 vertices): right half (x in [0, 1]).
	// - cbRight (256B CBV): starts with right-half vertices (float2[3]).
	// - soRight (DEFAULT buffer in STREAM_OUT state): contains right-half vertices (float2[3]).
	// - srvRight (DEFAULT buffer in PIXEL_SHADER_RESOURCE state): contains right-half vertices for `this` match.
	// - ibLeft (indices 0,1,2) and vbIdxRight (indices 3,4,5 stored in a VB for `ib = vb1`).
	const std::array<float, 12> leftRightVerts{
		-1.0f, -1.0f, -1.0f, 3.0f, 0.0f, -1.0f,
		 0.0f, -1.0f,  0.0f, 3.0f, 2.0f, -1.0f
	};
	const std::array<float, 6> rightVerts{ 0.0f, -1.0f, 0.0f, 3.0f, 2.0f, -1.0f };
	std::array<uint8_t, 256> cbBytes{};
	std::memcpy(cbBytes.data(), rightVerts.data(), sizeof(rightVerts));
	const std::array<uint16_t, 3> idxLeft{ 0, 1, 2 };
	const std::array<uint16_t, 3> idxRight{ 3, 4, 5 };

	auto vbLeftRight = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(leftRightVerts), leftRightVerts.data());
	auto vbRight = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(rightVerts), rightVerts.data());
	auto cbRight = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), cbBytes.size(), cbBytes.data());
	auto ibLeft = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(idxLeft), idxLeft.data());
	auto vbIdxRight = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(idxRight), idxRight.data());

	auto createDefaultBuf = [&](const void *srcData, UINT64 bytes, D3D12_RESOURCE_STATES finalState) {
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = bytes;
		rd.Height = 1;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> buf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)), "H7-04 create default buf");
		auto up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), bytes, srcData);
		ctx.Reset();
		ctx.list->CopyBufferRegion(buf.Get(), 0, up.Get(), 0, bytes);
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, finalState };
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		return buf;
	};
	auto soRight = createDefaultBuf(rightVerts.data(), sizeof(rightVerts), D3D12_RESOURCE_STATE_STREAM_OUT);
	const uint64_t zeroCounter = 0;
	auto soCounter = createDefaultBuf(&zeroCounter, sizeof(zeroCounter), D3D12_RESOURCE_STATE_STREAM_OUT);
	auto srvRight = createDefaultBuf(rightVerts.data(), sizeof(rightVerts), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-04 create srv heap");
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Format = DXGI_FORMAT_UNKNOWN;
	srvDesc.Buffer.FirstElement = 0;
	srvDesc.Buffer.NumElements = 3;
	srvDesc.Buffer.StructureByteStride = 8;
	ctx.wrappedDevice->CreateShaderResourceView(srvRight.Get(), &srvDesc, srvHeap->GetCPUDescriptorHandleForHeapStart());

	// Compute the exact IA hash of vbRight for [TextureOverrideThisVb] (`vb0 = this`).
	const uint32_t vbRightHash = DX12HashIaBufferContentView(
		vbRight->GetGPUVirtualAddress(), sizeof(rightVerts), 8, 0, 1);
	H7Require(vbRightHash != 0, "H7-04 vbRight IA hash");

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-04 create rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	auto readPixelAt = [&](UINT x, UINT y) {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rtvTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-04 map rb");
		std::memcpy(px.data(), static_cast<const uint8_t *>(p) + y * 256u + x * 4u, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $mode = 0\n"
			<< "[ShaderOverrideDirectSlotIa]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  vb0 = vb1\n"
			<< "elif $mode == 2\n"
			<< "  vb0 = ps-cb0\n"
			<< "elif $mode == 3\n"
			<< "  vb0 = so0\n"
			<< "elif $mode == 4\n"
			<< "  ib = vb1\n"
			<< "elif $mode == 5\n"
			<< "  vb0 = ps-t0\n"
			<< "elif $mode == 6\n"
			<< "  checktextureoverride = vb1\n"
			<< "elif $mode == 7\n"
			<< "  vb0 = unless_null vb3\n"
			<< "elif $mode == 8\n"
			<< "  vb0 = vb3\n"
			<< "endif\n"
			<< "[TextureOverrideThisVb]\n"
			<< "hash = " << HexHash32(vbRightHash) << "\n"
			<< "vb0 = this\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-04 load ini");
	// Re-upload vbRight after INI load so its bytes are present in the live buffer content cache
	// (LoadH7Ini clears the content cache when data_cache_bind_flags/track_region_hashes are off).
	{
		void *mapped = nullptr;
		H7CheckHr(vbRight->Map(0, nullptr, &mapped), "H7-04 remap vbRight");
		std::memcpy(mapped, rightVerts.data(), sizeof(rightVerts));
		vbRight->Unmap(0, nullptr);
	}

	D3D12_VERTEX_BUFFER_VIEW vbvLeftRight{ vbLeftRight->GetGPUVirtualAddress(), sizeof(leftRightVerts), 8 };
	D3D12_VERTEX_BUFFER_VIEW vbvRight{ vbRight->GetGPUVirtualAddress(), sizeof(rightVerts), 8 };
	D3D12_VERTEX_BUFFER_VIEW vbvIdxRight{ vbIdxRight->GetGPUVirtualAddress(), sizeof(idxRight), 2 };
	D3D12_INDEX_BUFFER_VIEW ibvLeft{ ibLeft->GetGPUVirtualAddress(), sizeof(idxLeft), DXGI_FORMAT_R16_UINT };
	D3D12_STREAM_OUTPUT_BUFFER_VIEW sovRight{ soRight->GetGPUVirtualAddress(), sizeof(rightVerts), soCounter->GetGPUVirtualAddress() };

	auto runCase = [&](int mode, const D3D12_VERTEX_BUFFER_VIEW *vb1View, bool bindSo, bool indexed) {
		MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
		const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandle, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootConstantBufferView(0, cbRight->GetGPUVirtualAddress());
		ctx.list->SetGraphicsRootDescriptorTable(1, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbvLeftRight);
		if (vb1View)
			ctx.list->IASetVertexBuffers(1, 1, vb1View);
		if (bindSo)
			ctx.list->SOSetTargets(0, 1, &sovRight);
		if (indexed) {
			ctx.list->IASetIndexBuffer(&ibvLeft);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		} else {
			ctx.list->DrawInstanced(3, 1, 0, 0);
		}
		ctx.ExecuteAndWait();
	};

	// Baseline ($mode=0): draws left half only.
	runCase(0, &vbvRight, false, false);
	H7Require(readPixelAt(0, 2)[1] == 255 && readPixelAt(3, 2)[1] == 0, "H7-04 baseline draws left half");

	// Mode 1: vb0 = vb1 -> draws right half!
	runCase(1, &vbvRight, false, false);
	H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 255, "H7-04 direct vb0 = vb1 binds right half");

	// Mode 2: vb0 = ps-cb0 -> draws right half!
	runCase(2, nullptr, false, false);
	H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 255, "H7-04 direct vb0 = ps-cb0 binds right half");

	// Mode 3: vb0 = so0 (with automatic STREAM_OUT <-> VERTEX_AND_CONSTANT_BUFFER barrier) -> draws right half!
	runCase(3, nullptr, true, false);
	H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 255, "H7-04 direct vb0 = so0 binds right half with barrier");

	// Mode 4: ib = vb1 (indices {3,4,5} stored in VB1) -> indexed draw renders right half!
	runCase(4, &vbvIdxRight, false, true);
	H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 255, "H7-04 direct ib = vb1 renders right half");

	// Mode 5: vb0 = ps-t0 (structured buffer SRV) -> draws right half!
	runCase(5, nullptr, false, false);
	H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 255, "H7-04 direct vb0 = ps-t0 binds right half");

	// Mode 6: checktextureoverride = vb1 -> [TextureOverrideThisVb] vb0 = this -> draws right half!
	runCase(6, &vbvRight, false, false);
	H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 255, "H7-04 direct vb0 = this binds right half");

	// Mode 7: vb0 = unless_null vb3 (unbound vb3) -> preserves original left-half vb0!
	runCase(7, nullptr, false, false);
	H7Require(readPixelAt(0, 2)[1] == 255 && readPixelAt(3, 2)[1] == 0,
		"H7-04 vb0 = unless_null vb3 preserves original vb0 when vb3 unbound");

	// Mode 8: vb0 = vb3 (unbound vb3 without unless_null) -> unbinds vb0, draws nothing!
	runCase(8, nullptr, false, false);
	H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 0,
		"H7-04 vb0 = vb3 unbinds vb0 when vb3 unbound without unless_null");

	// Mode 9: standalone [TextureOverride*] with top-level `vb0 = vb1` (no [ShaderOverride])
	// must NOT be hijacked by BuildDx12StaticIaReplacementTable as a literal named resource "vb1"!
	{
		auto uploadVbLeftRight = [&]() {
			void *mapped = nullptr;
			H7CheckHr(vbLeftRight->Map(0, nullptr, &mapped), "H7-04 remap vbLeftRight");
			std::memcpy(mapped, leftRightVerts.data(), sizeof(leftRightVerts));
			vbLeftRight->Unmap(0, nullptr);
		};
		uploadVbLeftRight();
		const uint32_t vbLeftRightHash = DX12HashIaBufferContentView(
			vbLeftRight->GetGPUVirtualAddress(), sizeof(leftRightVerts), 8, 0, 0);
		H7Require(vbLeftRightHash != 0, "H7-04 vbLeftRight IA hash");
		std::ostringstream standaloneIni;
		standaloneIni << "[Rendering]\n"
			<< "auto_check_texture_slots = vb0\n"
			<< "[TextureOverrideStandaloneSlotIa]\n"
			<< "hash = " << HexHash32(vbLeftRightHash) << "\n"
			<< "vb0 = vb1\n";
		WriteH7TextFile(iniPath, standaloneIni.str());
		LoadH7Ini(iniPath, "H7-04 load standalone TextureOverride ini");
		uploadVbLeftRight();
		runCase(0, &vbvRight, false, false);
		H7Require(readPixelAt(0, 2)[1] == 0 && readPixelAt(3, 2)[1] == 255,
			"H7-04 standalone [TextureOverride*] top-level vb0 = vb1 binds right half");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-04 WARP direct slot-to-IA bindings had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-04-direct-slot-to-ia\n");
}

void TestH705GraphicsTextureToComputeSrvParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h7_05_gfx_tex_to_cs";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const char *vsSrc = R"(
		float4 main(uint vid : SV_VertexID) : SV_Position {
			float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);
			return float4(p, 0.0f, 1.0f);
		}
	)";
	const char *psSrc = R"(
		Texture2D<float4> t0 : register(t0);
		Texture2D<float4> t1 : register(t1);
		Texture2D<float4> t2 : register(t2);
		float4 main(float4 pos : SV_Position) : SV_Target {
			int x = (int)pos.x;
			if (x == 0) return t0.Load(int3(0, 0, 0));
			if (x == 1) return t1.Load(int3(0, 0, 0));
			return t2.Load(int3(0, 0, 0));
		}
	)";
	const char *csSrc = R"(
		Texture2D<float4> t0 : register(t0);
		Texture2D<float4> t1 : register(t1);
		Texture2D<float4> t2 : register(t2);
		RWTexture2D<float4> outTex : register(u0);
		[numthreads(1, 1, 1)]
		void main(uint3 id : SV_DispatchThreadID) {
			outTex[uint2(0, 0)] = t0.Load(int3(0, 0, 0));
			outTex[uint2(1, 0)] = t1.Load(int3(0, 0, 0));
			outTex[uint2(2, 0)] = t2.Load(int3(0, 0, 0));
		}
	)";
	WriteH7TextFile(dir / L"copy_tex.hlsl", csSrc);

	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 3;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp.DescriptorTable = { 1, &srvRange };
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-05 serialize rs");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-05 create rs");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-05 create pso");

	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-05 ps hash");

	const char *readOutPsSrc = R"(
		Texture2D<float4> outTex : register(t0);
		float4 main(float4 pos : SV_Position) : SV_Target {
			return outTex.Load(int3((int)pos.x, 0, 0));
		}
	)";
	auto readOutPsBlob = CompileH7Shader(readOutPsSrc, "main", "ps_5_0");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pdRead = pd;
	pdRead.PS = { readOutPsBlob->GetBufferPointer(), readOutPsBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> psoRead;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pdRead, IID_PPV_ARGS(&psoRead)), "H7-05 create read pso");
	DX12PsoShaderInfo readPsoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoRead.Get()), &readPsoInfo) && readPsoInfo.ps,
		"H7-05 read ps hash");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $mode = 0\n"
			<< "[ResourceOut]\n"
			<< "type = RWTexture2D\n"
			<< "format = R8G8B8A8_UNORM\n"
			<< "width = 4\n"
			<< "height = 1\n"
			<< "[CustomShaderReadExt]\n"
			<< "cs = copy_tex.hlsl\n"
			<< "cs-u0 = ResourceOut\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[CustomShaderReadSingle]\n"
			<< "cs = copy_tex.hlsl\n"
			<< "cs-t0 = ps-t2\n"
			<< "cs-t1 = ps-t0\n"
			<< "cs-t2 = ps-t1\n"
			<< "cs-u0 = ResourceOut\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[CustomShaderReadRange]\n"
			<< "cs = copy_tex.hlsl\n"
			<< "cs-t[0:2] = ps-t[0:2]\n"
			<< "cs-u0 = ResourceOut\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[CustomShaderReadBroadcast]\n"
			<< "cs = copy_tex.hlsl\n"
			<< "cs-t[0:2] = ps-t2\n"
			<< "cs-u0 = ResourceOut\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[ShaderOverrideGfxTexToCs]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  cs-t0 = ps-t0\n"
			<< "  cs-t1 = ps-t1\n"
			<< "  cs-t2 = ps-t2\n"
			<< "  run = CustomShaderReadExt\n"
			<< "elif $mode == 2\n"
			<< "  cs-t[0:2] = ps-t[0:2]\n"
			<< "  run = CustomShaderReadExt\n"
			<< "elif $mode == 3\n"
			<< "  cs-t[0:2] = ps-t1\n"
			<< "  run = CustomShaderReadExt\n"
			<< "elif $mode == 4\n"
			<< "  run = CustomShaderReadSingle\n"
			<< "elif $mode == 5\n"
			<< "  run = CustomShaderReadRange\n"
			<< "elif $mode == 6\n"
			<< "  run = CustomShaderReadBroadcast\n"
			<< "elif $mode == 7\n"
			<< "  cs-t0 = ps-t0\n"
			<< "  cs-t0 = unless_null ps-t5\n"
			<< "  cs-t1 = ps-t1\n"
			<< "  cs-t2 = ps-t2\n"
			<< "  run = CustomShaderReadExt\n"
			<< "endif\n"
			<< "[ShaderOverrideReadOut]\n"
			<< "hash = " << HexHash64(readPsoInfo.ps) << "\n"
			<< "ps-t0 = ResourceOut\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-05 load ini");

	// Create 3 distinct 4x1 PS textures AFTER INI load so transition tracking observes them.
	// tex0 (red) and tex1 (green) are transitioned on a prior command list; tex2 (blue) is transitioned on the draw list.
	auto makeColorTex = [&](uint8_t r, uint8_t g, uint8_t b, bool transitionNow) {
		auto tex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
		std::array<uint8_t, 256> row{};
		for (int x = 0; x < 4; ++x) {
			row[x * 4 + 0] = r;
			row[x * 4 + 1] = g;
			row[x * 4 + 2] = b;
			row[x * 4 + 3] = 255;
		}
		auto up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 256, row.data());
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION src{ up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 1, 256 };
		D3D12_TEXTURE_COPY_LOCATION dst{ tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		if (transitionNow) {
			D3D12_RESOURCE_BARRIER tr{};
			tr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			tr.Transition = { tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
			ctx.list->ResourceBarrier(1, &tr);
		}
		ctx.ExecuteAndWait();
		return tex;
	};
	auto tex0 = makeColorTex(255, 0, 0, true);
	auto tex1 = makeColorTex(0, 255, 0, true);
	auto tex2 = makeColorTex(0, 0, 255, false);

	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-05 create srv heap");
	const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const auto srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(tex0.Get(), &srvDesc, { srvCpu0.ptr + 0 * inc });
	ctx.wrappedDevice->CreateShaderResourceView(tex1.Get(), &srvDesc, { srvCpu0.ptr + 1 * inc });
	ctx.wrappedDevice->CreateShaderResourceView(tex2.Get(), &srvDesc, { srvCpu0.ptr + 2 * inc });

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-05 create rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	bool tex2Transitioned = false;
	auto runAndRead3 = [&](int mode) {
		MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
		const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 1.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 1 };
		ctx.Reset();
		if (!tex2Transitioned) {
			D3D12_RESOURCE_BARRIER tr{};
			tr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			tr.Transition = { tex2.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
			ctx.list->ResourceBarrier(1, &tr);
			tex2Transitioned = true;
		}
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandle, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		// Draw 1 triggers [ShaderOverrideGfxTexToCs] which binds ps-t* -> cs-t* and dispatches CustomShader.
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw 2 triggers [ShaderOverrideReadOut] (`ps-t0 = ResourceOut`) to blit ResourceOut into rtvTex.
		ctx.list->ClearRenderTargetView(rtvHandle, black, 0, nullptr);
		ctx.list->SetPipelineState(psoRead.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Readback rtvTex.
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION srcLoc{ rtvTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 1, 256 };
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<std::array<uint8_t, 4>, 3> out{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 256 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-05 map rb");
		for (int i = 0; i < 3; ++i)
			std::memcpy(out[i].data(), static_cast<const uint8_t *>(p) + i * 4, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return out;
	};

	auto eqRgb = [](const std::array<uint8_t, 4> &px, uint8_t r, uint8_t g, uint8_t b) {
		return px[0] == r && px[1] == g && px[2] == b;
	};

	// Mode 1: single cs-tN = ps-tN in [ShaderOverride] before run = CustomShader
	{
		const auto px = runAndRead3(1);
		H7Require(eqRgb(px[0], 255, 0, 0) && eqRgb(px[1], 0, 255, 0) && eqRgb(px[2], 0, 0, 255),
			"H7-05 mode1 single cs-tN = ps-tN copies RGB textures");
	}
	// Mode 2: range cs-t[0:2] = ps-t[0:2] in [ShaderOverride]
	{
		const auto px = runAndRead3(2);
		H7Require(eqRgb(px[0], 255, 0, 0) && eqRgb(px[1], 0, 255, 0) && eqRgb(px[2], 0, 0, 255),
			"H7-05 mode2 range cs-t[0:2] = ps-t[0:2] copies RGB textures");
	}
	// Mode 3: broadcast cs-t[0:2] = ps-t1 in [ShaderOverride]
	{
		const auto px = runAndRead3(3);
		H7Require(eqRgb(px[0], 0, 255, 0) && eqRgb(px[1], 0, 255, 0) && eqRgb(px[2], 0, 255, 0),
			"H7-05 mode3 broadcast cs-t[0:2] = ps-t1 copies green to all 3 slots");
	}
	// Mode 4: single cs-tN = ps-tM inside [CustomShader*] (swizzled B, R, G)
	{
		const auto px = runAndRead3(4);
		H7Require(eqRgb(px[0], 0, 0, 255) && eqRgb(px[1], 255, 0, 0) && eqRgb(px[2], 0, 255, 0),
			"H7-05 mode4 CustomShader single cs-tN = ps-tM copies swizzled BRG textures");
	}
	// Mode 5: range cs-t[0:2] = ps-t[0:2] inside [CustomShader*]
	{
		const auto px = runAndRead3(5);
		H7Require(eqRgb(px[0], 255, 0, 0) && eqRgb(px[1], 0, 255, 0) && eqRgb(px[2], 0, 0, 255),
			"H7-05 mode5 CustomShader range cs-t[0:2] = ps-t[0:2] copies RGB textures");
	}
	// Mode 6: broadcast cs-t[0:2] = ps-t2 inside [CustomShader*]
	{
		const auto px = runAndRead3(6);
		H7Require(eqRgb(px[0], 0, 0, 255) && eqRgb(px[1], 0, 0, 255) && eqRgb(px[2], 0, 0, 255),
			"H7-05 mode6 CustomShader broadcast cs-t[0:2] = ps-t2 copies blue to all 3 slots");
	}
	// Mode 7: cs-t0 = unless_null ps-t5 (unbound) preserves prior cs-t0 = ps-t0 (red)
	{
		const auto px = runAndRead3(7);
		H7Require(eqRgb(px[0], 255, 0, 0) && eqRgb(px[1], 0, 255, 0) && eqRgb(px[2], 0, 0, 255),
			"H7-05 mode7 unless_null ps-t5 preserves prior cs-t0 red texture");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-05 WARP graphics texture -> compute SRV had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-05-gfx-tex-to-compute-srv\n");
}

void TestH706GraphicsPixelUavParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h7_06_gfx_ps_uav";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const char *vsSrc = R"(
		float4 main(uint vid : SV_VertexID) : SV_Position {
			float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);
			return float4(p, 0.0f, 1.0f);
		}
	)";
	const char *psWriteSrc = R"(
		RWTexture2D<float4> uTex : register(u1);
		RWByteAddressBuffer uBuf : register(u2);
		float4 main(float4 pos : SV_Position) : SV_Target0 {
			if ((int)pos.x == 0 && (int)pos.y == 0) {
				uTex[uint2(0, 0)] = float4(64.0f / 255.0f, 128.0f / 255.0f, 255.0f / 255.0f, 1.0f);
				uBuf.Store(0, 0x00FF8040u);
			}
			return float4(0.0f, 1.0f, 0.0f, 1.0f);
		}
	)";
	const char *psReadTexSrc = R"(
		Texture2D<float4> srcTex : register(t0);
		float4 main(float4 pos : SV_Position) : SV_Target0 {
			return srcTex.Load(int3(0, 0, 0));
		}
	)";
	const char *psReadBufSrc = R"(
		ByteAddressBuffer srcBuf : register(t0);
		float4 main(float4 pos : SV_Position) : SV_Target0 {
			uint v = srcBuf.Load(0);
			return float4((v & 0xFFu) / 255.0f, ((v >> 8) & 0xFFu) / 255.0f, ((v >> 16) & 0xFFu) / 255.0f, 1.0f);
		}
	)";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psWriteBlob = CompileH7Shader(psWriteSrc, "main", "ps_5_0");
	auto psReadTexBlob = CompileH7Shader(psReadTexSrc, "main", "ps_5_0");
	auto psReadBufBlob = CompileH7Shader(psReadBufSrc, "main", "ps_5_0");

	D3D12_DESCRIPTOR_RANGE uavRange{};
	uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	uavRange.NumDescriptors = 1;
	uavRange.BaseShaderRegister = 1;
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;

	D3D12_ROOT_PARAMETER params[3]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[0].DescriptorTable = { 1, &uavRange };
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	params[1].Descriptor = { 2, 0 };
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[2].DescriptorTable = { 1, &srvRange };
	params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-06 serialize rs");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-06 create rs");

	auto makePso = [&](ID3DBlob *psBlob) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rs.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> out;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&out)), "H7-06 create pso");
		return out;
	};
	auto psoWrite = makePso(psWriteBlob.Get());
	auto psoReadTex = makePso(psReadTexBlob.Get());
	auto psoReadBuf = makePso(psReadBufBlob.Get());

	DX12PsoShaderInfo writeInfo{}, readTexInfo{}, readBufInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoWrite.Get()), &writeInfo) && writeInfo.ps, "H7-06 write ps hash");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoReadTex.Get()), &readTexInfo) && readTexInfo.ps, "H7-06 readTex ps hash");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoReadBuf.Get()), &readBufInfo) && readBufInfo.ps, "H7-06 readBuf ps hash");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $mode = 0\n"
			<< "global $readSlot = 0\n"
			<< "[ResourceModRwTex1]\n"
			<< "type = RWTexture2D\n"
			<< "format = R8G8B8A8_UNORM\n"
			<< "width = 4\n"
			<< "height = 4\n"
			<< "[ResourceModRwTex2]\n"
			<< "type = RWTexture2D\n"
			<< "format = R8G8B8A8_UNORM\n"
			<< "width = 4\n"
			<< "height = 4\n"
			<< "[ResourceModRwBuf1]\n"
			<< "type = RWByteAddressBuffer\n"
			<< "stride = 4\n"
			<< "data = R32_UINT 0 0 0 0\n"
			<< "[ResourceModRwBuf2]\n"
			<< "type = RWByteAddressBuffer\n"
			<< "stride = 4\n"
			<< "data = R32_UINT 0 0 0 0\n"
			<< "[ShaderOverrideWriteUav]\n"
			<< "hash = " << HexHash64(writeInfo.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  ps-u1 = ResourceModRwTex1\n"
			<< "  ps-u2 = ResourceModRwBuf1\n"
			<< "elif $mode == 2\n"
			<< "  o-u1 = ResourceModRwTex2\n"
			<< "elif $mode == 3\n"
			<< "  ps-u1 = null\n"
			<< "elif $mode == 4\n"
			<< "  ps-u1 = unless_null ResourceMissing\n"
			<< "  ps-u2 = unless_null ResourceMissing\n"
			<< "elif $mode == 5\n"
			<< "  cs-u0 = ResourceModRwBuf2\n"
			<< "  ps-u2 = cs-u0\n"
			<< "endif\n"
			<< "[ShaderOverrideReadTex]\n"
			<< "hash = " << HexHash64(readTexInfo.ps) << "\n"
			<< "if $readSlot == 1\n"
			<< "  ps-t0 = ResourceModRwTex1\n"
			<< "elif $readSlot == 2\n"
			<< "  ps-t0 = ResourceModRwTex2\n"
			<< "endif\n"
			<< "[ShaderOverrideReadBuf]\n"
			<< "hash = " << HexHash64(readBufInfo.ps) << "\n"
			<< "if $readSlot == 1\n"
			<< "  ps-t0 = raw ResourceModRwBuf1\n"
			<< "elif $readSlot == 2\n"
			<< "  ps-t0 = raw ResourceModRwBuf2\n"
			<< "endif\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-06 load ini");

	// Game UAVs + RTV + dummy SRV
	auto gameTexUav = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	auto dummyTexSrv = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);

	D3D12_HEAP_PROPERTIES defHp{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC bufRd{};
	bufRd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufRd.Width = 64;
	bufRd.Height = 1;
	bufRd.DepthOrArraySize = 1;
	bufRd.MipLevels = 1;
	bufRd.SampleDesc.Count = 1;
	bufRd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	bufRd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> gameBufUav;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bufRd,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&gameBufUav)), "H7-06 create gameBufUav");

	D3D12_DESCRIPTOR_HEAP_DESC gpuHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> gpuHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&gpuHd, IID_PPV_ARGS(&gpuHeap)), "H7-06 create gpu heap");
	const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const auto gpuCpu0 = gpuHeap->GetCPUDescriptorHandleForHeapStart();
	const auto gpuGpu0 = gpuHeap->GetGPUDescriptorHandleForHeapStart();

	D3D12_UNORDERED_ACCESS_VIEW_DESC texUavDesc{};
	texUavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texUavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	ctx.wrappedDevice->CreateUnorderedAccessView(gameTexUav.Get(), nullptr, &texUavDesc, { gpuCpu0.ptr + 0 * inc });

	D3D12_SHADER_RESOURCE_VIEW_DESC dummySrvDesc{};
	dummySrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	dummySrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	dummySrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	dummySrvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(dummyTexSrv.Get(), &dummySrvDesc, { gpuCpu0.ptr + 1 * inc });

	D3D12_DESCRIPTOR_HEAP_DESC cpuUavHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> cpuClearHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&cpuUavHd, IID_PPV_ARGS(&cpuClearHeap)), "H7-06 create clear heap");
	ctx.wrappedDevice->CreateUnorderedAccessView(gameTexUav.Get(), nullptr, &texUavDesc, cpuClearHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-06 create rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	auto zeroBufUpload = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 64);
	{
		void *p = nullptr;
		H7CheckHr(zeroBufUpload->Map(0, nullptr, &p), "H7-06 map zero upload");
		std::memset(p, 0, 64);
		zeroBufUpload->Unmap(0, nullptr);
	}

	auto clearGameUavs = [&]() {
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { gpuHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		const float zeroF[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		ctx.list->ClearUnorderedAccessViewFloat(gpuGpu0, cpuClearHeap->GetCPUDescriptorHandleForHeapStart(),
			gameTexUav.Get(), zeroF, 0, nullptr);
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { gameBufUav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST };
		ctx.list->ResourceBarrier(1, &b1);
		ctx.list->CopyBufferRegion(gameBufUav.Get(), 0, zeroBufUpload.Get(), 0, 64);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { gameBufUav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
	};

	auto readGameTexPixel = [&]() {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { gameTexUav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ gameTexUav.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { gameTexUav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 256 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-06 map gameTex rb");
		std::memcpy(px.data(), p, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	auto readGameBufWord = [&]() {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 64);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { gameBufUav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		ctx.list->CopyBufferRegion(rb.Get(), 0, gameBufUav.Get(), 0, 64);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { gameBufUav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		uint32_t word = 0;
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 64 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-06 map gameBuf rb");
		std::memcpy(&word, p, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return word;
	};

	auto runWriteAndOptionalRead = [&](int mode, ID3D12PipelineState *readPso, int readSlot) {
		clearGameUavs();
		MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
		MigotoCommandVmUtils::SetGlobal(L"$readSlot", static_cast<double>(readSlot));
		const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { gpuHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandle, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpuGpu0.ptr + 0 * inc });
		ctx.list->SetGraphicsRootUnorderedAccessView(1, gameBufUav->GetGPUVirtualAddress());
		ctx.list->SetGraphicsRootDescriptorTable(2, { gpuGpu0.ptr + 1 * inc });
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(psoWrite.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		if (readPso) {
			ctx.list->ClearRenderTargetView(rtvHandle, black, 0, nullptr);
			ctx.list->SetPipelineState(readPso);
			ctx.list->DrawInstanced(3, 1, 0, 0);
		}
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rtvTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> rtvPx{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 256 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-06 map rtv rb");
		std::memcpy(rtvPx.data(), p, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return rtvPx;
	};

	auto eqRgb = [](const std::array<uint8_t, 4> &px, uint8_t r, uint8_t g, uint8_t b) {
		return px[0] == r && px[1] == g && px[2] == b;
	};

	// Mode 0 (baseline): PS writes directly into gameTexUav and gameBufUav.
	runWriteAndOptionalRead(0, nullptr, 0);
	H7Require(eqRgb(readGameTexPixel(), 64, 128, 255), "H7-06 baseline writes gameTexUav");
	H7Require(readGameBufWord() == 0x00FF8040u, "H7-06 baseline writes gameBufUav");

	// Mode 1: ps-u1 = ResourceModRwTex1 (descriptor table) & ps-u2 = ResourceModRwBuf1 (root UAV).
	{
		const auto modTexPx = runWriteAndOptionalRead(1, psoReadTex.Get(), 1);
		H7Require(eqRgb(readGameTexPixel(), 0, 0, 0), "H7-06 mode1 ps-u1 redirects away from gameTexUav");
		H7Require(readGameBufWord() == 0u, "H7-06 mode1 ps-u2 redirects away from gameBufUav");
		H7Require(eqRgb(modTexPx, 64, 128, 255), "H7-06 mode1 ResourceModRwTex1 received PS UAV texture write");

		// Read back ResourceModRwBuf1 via raw SRV blit.
		const auto modBufPx = runWriteAndOptionalRead(1, psoReadBuf.Get(), 1);
		H7Require(eqRgb(modBufPx, 0x40, 0x80, 0xFF), "H7-06 mode1 ResourceModRwBuf1 received PS root UAV write");
	}

	// Mode 2: o-u1 = ResourceModRwTex2 alias redirects pixel UAV table slot 1.
	{
		const auto modTex2Px = runWriteAndOptionalRead(2, psoReadTex.Get(), 2);
		H7Require(eqRgb(readGameTexPixel(), 0, 0, 0), "H7-06 mode2 o-u1 redirects away from gameTexUav");
		H7Require(readGameBufWord() == 0x00FF8040u, "H7-06 mode2 leaves gameBufUav bound");
		H7Require(eqRgb(modTex2Px, 64, 128, 255), "H7-06 mode2 ResourceModRwTex2 received o-u1 write");
	}

	// Mode 3: ps-u1 = null unbinds descriptor-table UAV safely (writes dropped).
	runWriteAndOptionalRead(3, nullptr, 0);
	H7Require(eqRgb(readGameTexPixel(), 0, 0, 0), "H7-06 mode3 ps-u1 = null drops writes to gameTexUav");
	H7Require(readGameBufWord() == 0x00FF8040u, "H7-06 mode3 leaves gameBufUav intact");

	// Mode 4: ps-u1/ps-u2 = unless_null ResourceMissing preserves game UAVs.
	runWriteAndOptionalRead(4, nullptr, 0);
	H7Require(eqRgb(readGameTexPixel(), 64, 128, 255), "H7-06 mode4 unless_null preserves gameTexUav");
	H7Require(readGameBufWord() == 0x00FF8040u, "H7-06 mode4 unless_null preserves gameBufUav");

	// Mode 5: cs-u0 = ResourceModRwBuf2; ps-u2 = cs-u0 (slot-to-slot UAV binding).
	{
		const auto modBuf2Px = runWriteAndOptionalRead(5, psoReadBuf.Get(), 2);
		H7Require(readGameBufWord() == 0u, "H7-06 mode5 ps-u2 = cs-u0 redirects away from gameBufUav");
		H7Require(eqRgb(modBuf2Px, 0x40, 0x80, 0xFF), "H7-06 mode5 ResourceModRwBuf2 received slot-to-slot PS UAV write");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-06 WARP graphics pixel UAV had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-06-graphics-pixel-uav\n");
}

void WriteH7SolidRgbaDds(const std::filesystem::path &path, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255)
{
	// Standard 128-byte DDS header (DDS_MAGIC + DDS_HEADER with DDPF_RGB|DDPF_ALPHAPIXELS 32bpp ABGR) + 4-byte 1x1 pixel.
	std::array<uint32_t, 33> words{};
	words[0] = 0x20534444u; // "DDS "
	words[1] = 124u;        // dwSize
	words[2] = 0x0002100Fu; // DDSD_CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|MIPMAPCOUNT
	words[3] = 1u;          // dwHeight
	words[4] = 1u;          // dwWidth
	words[5] = 4u;          // dwPitchOrLinearSize
	words[7] = 1u;          // dwMipMapCount
	words[19] = 32u;        // ddspf.dwSize
	words[20] = 0x00000041u;// DDPF_RGB | DDPF_ALPHAPIXELS
	words[22] = 32u;        // dwRGBBitCount
	words[23] = 0x000000FFu;// R mask
	words[24] = 0x0000FF00u;// G mask
	words[25] = 0x00FF0000u;// B mask
	words[26] = 0xFF000000u;// A mask
	words[27] = 0x00001000u;// DDSCAPS_TEXTURE
	words[32] = uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24);
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out.write(reinterpret_cast<const char *>(words.data()), sizeof(words));
	H7Require(out.good(), "write H7 solid DDS");
}

void TestH707TopLevelThisParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h7_07_top_level_this";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	WriteH7SolidRgbaDds(dir / L"red.dds", 255, 0, 0);
	WriteH7SolidRgbaDds(dir / L"green.dds", 0, 255, 0);
	WriteH7SolidRgbaDds(dir / L"blue.dds", 0, 0, 255);

	const char *vsSrc = R"(
		float4 main(float2 pos : POSITION) : SV_Position {
			return float4(pos, 0.0f, 1.0f);
		}
	)";
	const char *psTexSrc = R"(
		Texture2D<float4> srcTex : register(t0);
		cbuffer CbColor : register(b0) { float4 cbMul; };
		float4 main() : SV_Target {
			return srcTex.Load(int3(0, 0, 0)) * cbMul;
		}
	)";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psTexSrc, "main", "ps_5_0");

	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER params[2]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[0].DescriptorTable = { 1, &srvRange };
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[1].Descriptor = { 0, 0 };
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-07 serialize rs");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-07 create rs");

	D3D12_INPUT_ELEMENT_DESC ie{};
	ie.SemanticName = "POSITION";
	ie.Format = DXGI_FORMAT_R32G32_FLOAT;
	ie.InputSlot = 0;
	ie.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.InputLayout = { &ie, 1 };
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-07 create pso");
	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-07 ps hash");

	// Left-half verts [0..2] + right-half verts [3..5].
	const std::array<float, 12> vertsBoth{
		-1.0f, -1.0f, -1.0f, 3.0f, 0.0f, -1.0f,
		 0.0f, -1.0f,  0.0f, 3.0f, 2.0f, -1.0f
	};
	const std::array<float, 6> vertsLeft{ -1.0f, -1.0f, -1.0f, 3.0f, 0.0f, -1.0f };
	const std::array<float, 6> vertsRight{ 0.0f, -1.0f, 0.0f, 3.0f, 2.0f, -1.0f };
	auto vbBoth = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(vertsBoth), vertsBoth.data());
	auto vbLeft = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(vertsLeft), vertsLeft.data());
	{
		std::ofstream out(dir / L"right_vb.bin", std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char *>(vertsRight.data()), sizeof(vertsRight));
		H7Require(out.good(), "H7-07 write right_vb.bin");
	}

	std::array<float, 64> cbWhite{};
	cbWhite[0] = 1.0f; cbWhite[1] = 1.0f; cbWhite[2] = 1.0f; cbWhite[3] = 1.0f;
	auto cbBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 256, cbWhite.data());

	// Load a minimal TextureOverride INI first so production texture upload hashing is active.
	{
		const auto bootIni = dir / L"boot_hash.ini";
		WriteH7TextFile(bootIni, "[TextureOverrideBoot]\nhash = deadbeef\n");
		LoadH7Ini(bootIni, "H7-07 load boot_hash.ini");
	}

	// 3 distinct game textures (distinct dimensions so hashes differ cleanly):
	auto makeWhiteTex = [&](UINT w, UINT h) {
		auto tex = CreateH7Texture2D(ctx.wrappedDevice.Get(), w, h, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
		DX12MarkTextureHashWanted(DX12WrapperRuntimeUtils::UnwrapResource(tex.Get()));
		const UINT pitch = 256;
		std::vector<uint8_t> pixels(static_cast<size_t>(pitch) * h, 255u);
		auto up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), pixels.size(), pixels.data());
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION src{ up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch };
		D3D12_TEXTURE_COPY_LOCATION dst{ tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER tr{};
		tr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		tr.Transition = { tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &tr);
		ctx.ExecuteAndWait();
		return tex;
	};
	auto gameTexCond = makeWhiteTex(2, 2);
	auto gameTexSplit = makeWhiteTex(4, 2);
	auto gameTexStatic = makeWhiteTex(2, 4);
	DX12ReadbackPublishReady();
	uint32_t hashCond = 0, hashSplit = 0, hashStatic = 0;
	H7Require(DX12TryGetTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(gameTexCond.Get()), &hashCond) && hashCond, "H7-07 hashCond");
	H7Require(DX12TryGetTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(gameTexSplit.Get()), &hashSplit) && hashSplit, "H7-07 hashSplit");
	H7Require(DX12TryGetTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(gameTexStatic.Get()), &hashStatic) && hashStatic, "H7-07 hashStatic");
	H7Require(hashCond != hashSplit && hashSplit != hashStatic && hashCond != hashStatic, "H7-07 distinct tex hashes");

	const uint32_t vbLeftHash = DX12HashIaBufferContentView(vbLeft->GetGPUVirtualAddress(), sizeof(vertsLeft), 8, 0, 0);
	H7Require(vbLeftHash != 0, "H7-07 vbLeftHash");

	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-07 create srv heap");
	const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const auto srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
	const auto srvGpu0 = srvHeap->GetGPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sd.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(gameTexCond.Get(), &sd, { srvCpu0.ptr + 0 * inc });
	ctx.wrappedDevice->CreateShaderResourceView(gameTexSplit.Get(), &sd, { srvCpu0.ptr + 1 * inc });
	ctx.wrappedDevice->CreateShaderResourceView(gameTexStatic.Get(), &sd, { srvCpu0.ptr + 2 * inc });

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-07 create rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $useBlue = 0\n"
			<< "global $checkMode = 0\n"
			<< "[ResourceRed]\n"
			<< "filename = red.dds\n"
			<< "[ResourceGreen]\n"
			<< "filename = green.dds\n"
			<< "[ResourceBlue]\n"
			<< "filename = blue.dds\n"
			<< "[ResourceRightVb]\n"
			<< "type = Buffer\n"
			<< "stride = 8\n"
			<< "filename = right_vb.bin\n"
			<< "[ShaderOverrideCheckThis]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "if $checkMode == 1\n"
			<< "  checktextureoverride = ps-t0\n"
			<< "elif $checkMode == 2\n"
			<< "  checktextureoverride = vb0\n"
			<< "endif\n"
			<< "[TextureOverrideCondOrder]\n"
			<< "hash = " << HexHash32(hashCond) << "\n"
			<< "this = ResourceRed\n"
			<< "if $useBlue == 1\n"
			<< "  this = ResourceBlue\n"
			<< "endif\n"
			<< "[TextureOverrideDrawSplit]\n"
			<< "hash = " << HexHash32(hashSplit) << "\n"
			<< "this = ResourceRed\n"
			<< "draw = 3, 0\n"
			<< "this = ResourceBlue\n"
			<< "draw = 3, 3\n"
			<< "handling = skip\n"
			<< "[TextureOverrideStaticSrv]\n"
			<< "hash = " << HexHash32(hashStatic) << "\n"
			<< "this = ResourceGreen\n"
			<< "[TextureOverrideStaticVbThis]\n"
			<< "hash = " << HexHash32(vbLeftHash) << "\n"
			<< "this = ResourceRightVb\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-07 load ini");
	{
		void *mapped = nullptr;
		H7CheckHr(vbLeft->Map(0, nullptr, &mapped), "H7-07 remap vbLeft");
		std::memcpy(mapped, vertsLeft.data(), sizeof(vertsLeft));
		vbLeft->Unmap(0, nullptr);
	}

	auto drawAndRead = [&](int checkMode, int useBlue, UINT texSlot, ID3D12Resource *vb, UINT vbBytes, UINT vcount) {
		MigotoCommandVmUtils::SetGlobal(L"$checkMode", static_cast<double>(checkMode));
		MigotoCommandVmUtils::SetGlobal(L"$useBlue", static_cast<double>(useBlue));
		const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		D3D12_VERTEX_BUFFER_VIEW vbv{ vb->GetGPUVirtualAddress(), vbBytes, 8 };
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandle, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { srvGpu0.ptr + texSlot * inc });
		ctx.list->SetGraphicsRootConstantBufferView(1, cbBuf->GetGPUVirtualAddress());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->DrawInstanced(vcount, 1, 0, 0);
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rtvTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::pair<std::array<uint8_t, 4>, std::array<uint8_t, 4>> out{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-07 map rb");
		std::memcpy(out.first.data(), static_cast<const uint8_t *>(p) + 2u * 256u + 0u * 4u, 4);
		std::memcpy(out.second.data(), static_cast<const uint8_t *>(p) + 2u * 256u + 3u * 4u, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return out;
	};
	auto eqRgb = [](const std::array<uint8_t, 4> &px, uint8_t r, uint8_t g, uint8_t b) {
		return px[0] == r && px[1] == g && px[2] == b;
	};

	// 1. Top-level `this = ResourceRed` + `if $useBlue == 1; this = ResourceBlue; endif` via `checktextureoverride = ps-t0`.
	{
		const auto [pL0, pR0] = drawAndRead(1, 0, 0, vbLeft.Get(), sizeof(vertsLeft), 3);
		H7Require(eqRgb(pL0, 255, 0, 0), "H7-07 cond order $useBlue=0 renders RED");
		const auto [pL1, pR1] = drawAndRead(1, 1, 0, vbLeft.Get(), sizeof(vertsLeft), 3);
		H7Require(eqRgb(pL1, 0, 0, 255), "H7-07 cond order $useBlue=1 renders BLUE (not clobbered by top-level this=)");
	}

	// 2. Top-level `this = ResourceRed; draw = 3, 0; this = ResourceBlue; draw = 3, 3; handling = skip` via `checktextureoverride = ps-t0`.
	{
		const auto [pL, pR] = drawAndRead(1, 0, 1, vbBoth.Get(), sizeof(vertsBoth), 6);
		H7Require(eqRgb(pL, 255, 0, 0) && eqRgb(pR, 0, 0, 255),
			"H7-07 per-draw INI order renders left=RED and right=BLUE");
	}

	// 3. Pure static SRV `[TextureOverrideStaticSrv] this = ResourceGreen` still works!
	{
		const auto [pL, pR] = drawAndRead(1, 0, 2, vbLeft.Get(), sizeof(vertsLeft), 3);
		H7Require(eqRgb(pL, 0, 255, 0), "H7-07 pure static SRV this = ResourceGreen renders GREEN");
	}

	// 4. Pure static top-level `this = ResourceRightVb` on non-SRV target (`checktextureoverride = vb0`)!
	{
		const auto [pL, pR] = drawAndRead(2, 0, 0, vbLeft.Get(), sizeof(vertsLeft), 3);
		H7Require(eqRgb(pL, 0, 0, 0) && eqRgb(pR, 255, 255, 255),
			"H7-07 pure static top-level this = ResourceRightVb on vb0 renders right half");
	}

	// 5. Also verify via `[Rendering] auto_check_texture_slots = ps-t0` with NO [ShaderOverride*].
	{
		const auto autoIniPath = dir / L"auto_d3dx.ini";
		std::ostringstream ini;
		ini << "[Rendering]\n"
			<< "auto_check_texture_slots = ps-t0\n"
			<< "[Constants]\n"
			<< "global $useBlue = 0\n"
			<< "[ResourceRed]\n"
			<< "filename = red.dds\n"
			<< "[ResourceGreen]\n"
			<< "filename = green.dds\n"
			<< "[ResourceBlue]\n"
			<< "filename = blue.dds\n"
			<< "[TextureOverrideCondOrder]\n"
			<< "hash = " << HexHash32(hashCond) << "\n"
			<< "this = ResourceRed\n"
			<< "if $useBlue == 1\n"
			<< "  this = ResourceBlue\n"
			<< "endif\n"
			<< "[TextureOverrideDrawSplit]\n"
			<< "hash = " << HexHash32(hashSplit) << "\n"
			<< "this = ResourceRed\n"
			<< "draw = 3, 0\n"
			<< "this = ResourceBlue\n"
			<< "draw = 3, 3\n"
			<< "handling = skip\n"
			<< "[TextureOverrideStaticSrv]\n"
			<< "hash = " << HexHash32(hashStatic) << "\n"
			<< "this = ResourceGreen\n";
		WriteH7TextFile(autoIniPath, ini.str());
		LoadH7Ini(autoIniPath, "H7-07 load auto_d3dx.ini");
		const auto [aL0, aR0] = drawAndRead(0, 0, 0, vbLeft.Get(), sizeof(vertsLeft), 3);
		H7Require(eqRgb(aL0, 255, 0, 0), "H7-07 auto_check cond order $useBlue=0 renders RED");
		const auto [aL1, aR1] = drawAndRead(0, 1, 0, vbLeft.Get(), sizeof(vertsLeft), 3);
		H7Require(eqRgb(aL1, 0, 0, 255), "H7-07 auto_check cond order $useBlue=1 renders BLUE");
		const auto [sL, sR] = drawAndRead(0, 0, 1, vbBoth.Get(), sizeof(vertsBoth), 6);
		H7Require(eqRgb(sL, 255, 0, 0) && eqRgb(sR, 0, 0, 255), "H7-07 auto_check per-draw order renders RED+BLUE");
		const auto [gL, gR] = drawAndRead(0, 0, 2, vbLeft.Get(), sizeof(vertsLeft), 3);
		H7Require(eqRgb(gL, 0, 255, 0), "H7-07 auto_check static SRV renders GREEN");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-07 WARP top-level this= parity had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-07-top-level-this-parity\n");
}

void TestH708UnboundSourceNullClearParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_08_unbound_null";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const char *vsSrc = R"(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint vid : SV_VertexID) {
	float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };
	VSOut o; o.pos = float4(p[vid], 0, 1); return o;
}
)";
	const char *psTexSrc = R"(
Texture2D<float4> t0 : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target {
	return t0.Load(int3(0, 0, 0));
}
)";
	const char *psCbSrc = R"(
cbuffer CB0 : register(b0) { float4 c0; };
cbuffer CB1 : register(b1) { float4 c1; };
float4 main(float4 pos : SV_Position) : SV_Target {
	return float4(c0.r, c1.g, c0.g, 1.0f);
}
)";
	const char *csSrc = R"(
cbuffer CB0 : register(b0) { float4 c0; };
cbuffer CB1 : register(b1) { float4 c1; };
RWByteAddressBuffer outBuf : register(u0);
[numthreads(1,1,1)]
void main() {
	outBuf.Store(0, asuint(c0.x));
	outBuf.Store(4, asuint(c1.x));
}
)";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psTexBlob = CompileH7Shader(psTexSrc, "main", "ps_5_0");
	auto psCbBlob = CompileH7Shader(psCbSrc, "main", "ps_5_0");
	auto csBlob = CompileH7Shader(csSrc, "main", "cs_5_0");
	WriteH7TextFile(dir / L"h708_cs.hlsl", csSrc);

	// Root signature for texture PSO: param 0 = SRV table t0 (1 desc).
	D3D12_DESCRIPTOR_RANGE texRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER texParam{};
	texParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	texParam.DescriptorTable = { 1, &texRange };
	texParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC texRsDesc{ 1, &texParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> texRsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&texRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &texRsBlob, &rsErr), "H7-08 ser tex rs");
	ComPtr<ID3D12RootSignature> texRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, texRsBlob->GetBufferPointer(), texRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&texRs)), "H7-08 create tex rs");

	// Root signature for CBV PSO: param 0 = root CBV b0, param 1 = root CBV b1.
	D3D12_ROOT_PARAMETER cbParams[2]{};
	cbParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	cbParams[0].Descriptor = { 0, 0 };
	cbParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	cbParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	cbParams[1].Descriptor = { 1, 0 };
	cbParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC cbRsDesc{ 2, cbParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> cbRsBlob;
	H7CheckHr(D3D12SerializeRootSignature(&cbRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &cbRsBlob, &rsErr), "H7-08 ser cb rs");
	ComPtr<ID3D12RootSignature> cbRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, cbRsBlob->GetBufferPointer(), cbRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&cbRs)), "H7-08 create cb rs");

	auto makePso = [&](ID3D12RootSignature *rsPtr, ID3DBlob *ps) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rsPtr;
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-08 create pso");
		return pso;
	};
	auto psoTex = makePso(texRs.Get(), psTexBlob.Get());
	auto psoCb = makePso(cbRs.Get(), psCbBlob.Get());
	DX12PsoShaderInfo texPsoInfo{}, cbPsoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoTex.Get()), &texPsoInfo) && texPsoInfo.ps,
		"H7-08 tex ps hash");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoCb.Get()), &cbPsoInfo) && cbPsoInfo.ps,
		"H7-08 cb ps hash");

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-08 rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $mode = 0\n"
			<< "global $cs0 = -1\n"
			<< "global $cs1 = -1\n"
			<< "[ResourceSavedTex]\n"
			<< "[PoolGen]\n"
			<< "type = Buffer\n"
			<< "[ResourceCsCbA]\n"
			<< "type = Buffer\n"
			<< "data = R32_FLOAT 11 0 0 0\n"
			<< "[ResourceCsCbB]\n"
			<< "type = Buffer\n"
			<< "data = R32_FLOAT 22 0 0 0\n"
			<< "[ResourceCsOut]\n"
			<< "type = RWByteAddressBuffer\n"
			<< "data = R32_UINT 0 0 0 0\n"
			<< "[CustomShaderH708Cs]\n"
			<< "cs = h708_cs.hlsl\n"
			<< "cs-u0 = ResourceCsOut\n"
			<< "cs-cb0 = ResourceCsCbA\n"
			<< "cs-cb1 = ResourceCsCbB\n"
			<< "if $mode == 20\n"
			<< "  cs-cb[0:2] = unless_null cs-cb[1:3]\n"
			<< "elif $mode == 21\n"
			<< "  cs-cb[0:2] = cs-cb[1:3]\n"
			<< "elif $mode == 23\n"
			<< "  cs-cb1 = cs-cb5\n"
			<< "endif\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[ShaderOverrideTex]\n"
			<< "hash = " << HexHash64(texPsoInfo.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  ResourceSavedTex = ps-t0\n"
			<< "  ps-t0 = ResourceSavedTex\n"
			<< "elif $mode == 2\n"
			<< "  ResourceSavedTex = unless_null ps-t5\n"
			<< "  ps-t0 = ResourceSavedTex\n"
			<< "elif $mode == 3\n"
			<< "  ResourceSavedTex = ps-t5\n"
			<< "  ps-t0 = ResourceSavedTex\n"
			<< "elif $mode == 4\n"
			<< "  PoolGen[0] = ps-t0\n"
			<< "  ps-t0 = PoolGen[0]\n"
			<< "elif $mode == 5\n"
			<< "  PoolGen[0] = unless_null ps-t5\n"
			<< "  ps-t0 = PoolGen[0]\n"
			<< "elif $mode == 6\n"
			<< "  PoolGen[0] = ps-t5\n"
			<< "  ps-t0 = PoolGen[0]\n"
			<< "elif $mode == 20 || $mode == 21 || $mode == 23\n"
			<< "  run = CustomShaderH708Cs\n"
			<< "elif $mode == 22\n"
			<< "  store = $cs0, ResourceCsOut, 0\n"
			<< "  store = $cs1, ResourceCsOut, 1\n"
			<< "endif\n"
			<< "[ShaderOverrideCb]\n"
			<< "hash = " << HexHash64(cbPsoInfo.ps) << "\n"
			<< "if $mode == 10\n"
			<< "  PoolGen[1] = ps-cb0\n"
			<< "  ps-cb0 = PoolGen[1]\n"
			<< "elif $mode == 11\n"
			<< "  PoolGen[1] = ps-cb0\n"
			<< "  PoolGen[1] = unless_null ps-cb5\n"
			<< "  ps-cb0 = PoolGen[1]\n"
			<< "elif $mode == 12\n"
			<< "  PoolGen[1] = ps-cb0\n"
			<< "  PoolGen[1] = ps-cb5\n"
			<< "  ps-cb0 = PoolGen[1]\n"
			<< "elif $mode == 13\n"
			<< "  ps-cb[0:2] = unless_null ps-cb[1:3]\n"
			<< "elif $mode == 14\n"
			<< "  ps-cb[0:2] = ps-cb[1:3]\n"
			<< "elif $mode == 15\n"
			<< "  ps-cb0 = ps-cb5\n"
			<< "endif\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-08 load ini");

	// Create game textures/CBVs/SRV heap AFTER INI load so texture-capture & barrier tracking observe them.
	auto greenTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadH7Texture2DRgba8(ctx, greenTex.Get(), 4, 4, { 0, 255, 0, 255 }, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-08 srv heap");
	D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sd.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(greenTex.Get(), &sd, srvHeap->GetCPUDescriptorHandleForHeapStart());

	std::array<float, 64> cb0Data{}, cb1Data{};
	cb0Data[0] = 1.0f; cb0Data[1] = 0.0f; cb0Data[2] = 0.0f; cb0Data[3] = 1.0f;
	cb1Data[0] = 0.0f; cb1Data[1] = 1.0f; cb1Data[2] = 0.0f; cb1Data[3] = 1.0f;
	auto cb0Buf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 256, cb0Data.data());
	auto cb1Buf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 256, cb1Data.data());

	auto drawAndReadPixel = [&](int mode, bool useCbPso) {
		MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
		const float clearBlue[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandle, clearBlue, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		if (useCbPso) {
			ctx.list->SetGraphicsRootSignature(cbRs.Get());
			ctx.list->SetGraphicsRootConstantBufferView(0, cb0Buf->GetGPUVirtualAddress());
			ctx.list->SetGraphicsRootConstantBufferView(1, cb1Buf->GetGPUVirtualAddress());
			ctx.list->SetPipelineState(psoCb.Get());
		} else {
			ctx.list->SetGraphicsRootSignature(texRs.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetPipelineState(psoTex.Get());
		}
		ctx.list->DrawInstanced(3, 1, 0, 0);
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rtvTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rtvTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-08 map rb");
		std::memcpy(px.data(), static_cast<const uint8_t *>(p) + 2u * 256u + 2u * 4u, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};
	auto eqRgb = [](const std::array<uint8_t, 4> &px, uint8_t r, uint8_t g, uint8_t b) {
		return px[0] == r && px[1] == g && px[2] == b;
	};

	// 0. Sanity baseline: greenTex on ps-t0 renders green.
	H7Require(eqRgb(drawAndReadPixel(0, false), 0, 255, 0), "H7-08 baseline ps-t0 renders green");

	// 1. Named texture resource: populate -> unless_null unbound preserves -> unbound clears to null.
	H7Require(eqRgb(drawAndReadPixel(1, false), 0, 255, 0), "H7-08 ResourceSavedTex populated from ps-t0");
	H7Require(eqRgb(drawAndReadPixel(2, false), 0, 255, 0), "H7-08 ResourceSavedTex = unless_null ps-t5 preserves green");
	H7Require(eqRgb(drawAndReadPixel(3, false), 0, 0, 0), "H7-08 ResourceSavedTex = ps-t5 clears to null");

	// 2. General pool texture slot: populate -> unless_null unbound preserves -> unbound clears to null.
	H7Require(eqRgb(drawAndReadPixel(4, false), 0, 255, 0), "H7-08 PoolGen[0] populated from ps-t0");
	H7Require(eqRgb(drawAndReadPixel(5, false), 0, 255, 0), "H7-08 PoolGen[0] = unless_null ps-t5 preserves green");
	H7Require(eqRgb(drawAndReadPixel(6, false), 0, 0, 0), "H7-08 PoolGen[0] = ps-t5 clears to null");

	// 3. General pool buffer/CBV slot: populate -> unless_null unbound preserves -> unbound clears to null.
	H7Require(eqRgb(drawAndReadPixel(10, true), 255, 255, 0), "H7-08 PoolGen[1] populated from ps-cb0 (red+green)");
	H7Require(eqRgb(drawAndReadPixel(11, true), 255, 255, 0), "H7-08 PoolGen[1] = unless_null ps-cb5 preserves cb0");
	H7Require(eqRgb(drawAndReadPixel(12, true), 0, 255, 0), "H7-08 PoolGen[1] = ps-cb5 clears cb0 to null");

	// 4. Graphics CBV slot-range transfer: unless_null preserves unbound slot, plain clears unbound slot to 0.
	H7Require(eqRgb(drawAndReadPixel(13, true), 0, 255, 255), "H7-08 ps-cb[0:2] = unless_null ps-cb[1:3] preserves cb1");
	H7Require(eqRgb(drawAndReadPixel(14, true), 0, 0, 255), "H7-08 ps-cb[0:2] = ps-cb[1:3] clears cb1 to null");
	H7Require(eqRgb(drawAndReadPixel(15, true), 0, 255, 0), "H7-08 ps-cb0 = ps-cb5 clears single graphics CBV to null");

	// 5. Compute CBV slot-range & single-slot transfers in [CustomShader*]: unless_null preserves cs-cb1, plain clears to 0.
	{
		drawAndReadPixel(20, false);
		drawAndReadPixel(22, false);
		const double f0Keep = MigotoCommandVmUtils::LookupVariable({}, L"$cs0");
		const double f1Keep = MigotoCommandVmUtils::LookupVariable({}, L"$cs1");
		H7Require(f0Keep == 22.0 && f1Keep == 22.0, "H7-08 cs-cb[0:2] = unless_null cs-cb[1:3] preserves cs-cb1");

		drawAndReadPixel(21, false);
		drawAndReadPixel(22, false);
		const double f0Clr = MigotoCommandVmUtils::LookupVariable({}, L"$cs0");
		const double f1Clr = MigotoCommandVmUtils::LookupVariable({}, L"$cs1");
		H7Require(f0Clr == 22.0 && f1Clr == 0.0, "H7-08 cs-cb[0:2] = cs-cb[1:3] clears unbound cs-cb1 to null");

		drawAndReadPixel(23, false);
		drawAndReadPixel(22, false);
		const double f0Single = MigotoCommandVmUtils::LookupVariable({}, L"$cs0");
		const double f1Single = MigotoCommandVmUtils::LookupVariable({}, L"$cs1");
		H7Require(f0Single == 11.0 && f1Single == 0.0, "H7-08 single cs-cb1 = cs-cb5 clears unbound cs-cb1 to null");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-08 WARP unbound source null-clear had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-08-unbound-source-null-clear\n");
}

void TestH709NamespacedStoreParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_09_ns_store";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir / L"sub", ec);

	// 1. Parse-level checks: valid namespaced destination accepted, malformed rejected.
	{
		Bunny::CommandListAction okAction{};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(
			L"store", L"$\\ChildNs\\Result, ResourceData, 0", &okAction),
			"H7-09 parse accepts store = $\\ChildNs\\Result");
		H7Require(okAction.kind == Bunny::CommandListActionKind::StoreBufferFloat &&
			okAction.key == L"$\\childns\\result",
			"H7-09 parsed namespaced destination key normalized");

		Bunny::CommandListAction nestedOk{};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(
			L"store", L"$\\sub\\child.ini\\val, ps-cb0, 1", &nestedOk),
			"H7-09 parse accepts nested path namespace store destination");

		Bunny::CommandListAction badEmptyLeaf{};
		H7Require(!Bunny::MigotoCommandListParser::ParseActionFromEntry(
			L"store", L"$\\ChildNs\\, ResourceData, 0", &badEmptyLeaf),
			"H7-09 parse rejects empty leaf in namespaced store destination");

		Bunny::CommandListAction badEmptyNs{};
		H7Require(!Bunny::MigotoCommandListParser::ParseActionFromEntry(
			L"store", L"$\\\\val, ResourceData, 0", &badEmptyNs),
			"H7-09 parse rejects empty namespace in store destination");
	}

	// 2. Runtime WARP + Present & Draw execution storing into explicit and path-based namespaced globals.
	const char *vsSrc = R"(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint vid : SV_VertexID) {
	float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };
	VSOut o; o.pos = float4(p[vid], 0, 1); return o;
}
)";
	const char *psSrc = R"(
cbuffer CB0 : register(b0) { float4 c0; };
float4 main(float4 pos : SV_Position) : SV_Target { return c0; }
)";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");
	D3D12_ROOT_PARAMETER cbParam{};
	cbParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	cbParam.Descriptor = { 0, 0 };
	cbParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &cbParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-09 ser rs");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-09 create rs");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-09 create pso");
	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-09 ps hash");

	WriteH7TextFile(dir / L"sub" / L"child_ns.ini",
		"namespace = child_ns\n"
		"[Constants]\n"
		"global $fromBuf = -1\n"
		"global $fromCb = -1\n"
		"global locked $locked = 77\n");
	WriteH7TextFile(dir / L"sub" / L"path_child.ini",
		"[Constants]\n"
		"global $pathVal = -1\n");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Include]\n"
			<< "include = sub\\child_ns.ini\n"
			<< "include = sub\\path_child.ini\n"
			<< "[ResourceBuf]\n"
			<< "type = Buffer\n"
			<< "data = R32_FLOAT 12.5 34.25 99.0 0.0\n"
			<< "[ShaderOverrideH709]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "store = $\\Child_Ns\\FromBuf, ResourceBuf, 0\n"
			<< "store = $\\child_ns\\fromCb, ps-cb0, 1\n"
			<< "store = $\\child_ns\\locked, ResourceBuf, 2\n"
			<< "store = $\\child_ns\\undeclared, ResourceBuf, 2\n"
			<< "store = $\\sub\\path_child.ini\\pathVal, ResourceBuf, 1\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-09 load ini");

	std::array<float, 64> cbData{};
	cbData[0] = 3.0f; cbData[1] = 42.5f; cbData[2] = 0.0f; cbData[3] = 1.0f;
	auto cbBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 256, cbData.data());
	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-09 rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	D3D12_RECT sc{ 0, 0, 4, 4 };
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetGraphicsRootConstantBufferView(0, cbBuf->GetGPUVirtualAddress());
	ctx.list->SetPipelineState(pso.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$\\child_ns\\frombuf") == 12.5,
		"H7-09 store = $\\child_ns\\frombuf wrote buffer float 12.5");
	H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$\\child_ns\\fromcb") == 42.5,
		"H7-09 store = $\\child_ns\\fromcb wrote ps-cb0 float 42.5");
	H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$\\child_ns\\locked") == 77.0,
		"H7-09 store = $\\child_ns\\locked preserved const global");
	bool missingUndeclared = false;
	MigotoCommandVmUtils::LookupVariable({}, L"$\\child_ns\\undeclared", nullptr, &missingUndeclared);
	H7Require(missingUndeclared, "H7-09 store into undeclared namespaced global did not create it");
	H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$\\sub\\path_child.ini\\pathval") == 34.25,
		"H7-09 store = $\\sub\\path_child.ini\\pathval wrote path-namespaced global 34.25");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-09 WARP namespaced store had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-09-namespaced-store\n");
}

void TestH710ClearBufferSlotsParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_10_clear_slots";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Parse-level checks for vbN, ib, soN, *-cbN (with and without ->region).
	{
		Bunny::CommandListAction a{};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"clear", L"vb0 77 int", &a) &&
			a.kind == Bunny::CommandListActionKind::ClearUav &&
			a.target.kind == Bunny::CommandListTargetKind::VertexBuffer && a.target.slot == 0,
			"H7-10 parse clear = vb0");
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"clear", L"ib 55 int", &a) &&
			a.target.kind == Bunny::CommandListTargetKind::IndexBuffer,
			"H7-10 parse clear = ib");
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"clear", L"so0 66 int", &a) &&
			a.target.kind == Bunny::CommandListTargetKind::StreamOutput && a.target.slot == 0,
			"H7-10 parse clear = so0");
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"clear", L"ps-cb0 88 int", &a) &&
			a.target.kind == Bunny::CommandListTargetKind::ConstantBuffer &&
			a.target.stage == Bunny::CommandListShaderStage::Pixel && a.target.slot == 0,
			"H7-10 parse clear = ps-cb0");
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"clear", L"vb0->region(4, 8) 99 int", &a) &&
			a.clearSpec && a.clearSpec->hasRegion,
			"H7-10 parse clear = vb0->region(4, 8)");
	}

	// 2. WARP GPU pipeline setup.
	const char *vsSrc = R"(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint vid : SV_VertexID) {
	float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };
	VSOut o; o.pos = float4(p[vid], 0, 1); return o;
}
)";
	const char *psSrc = R"(
cbuffer CB0 : register(b0) { uint4 c0; };
float4 main(float4 pos : SV_Position) : SV_Target { return float4(c0) / 255.0f; }
)";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");
	D3D12_ROOT_PARAMETER cbParam{};
	cbParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	cbParam.Descriptor = { 0, 0 };
	cbParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &cbParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-10 ser rs");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rs)), "H7-10 create rs");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-10 create pso");
	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-10 ps hash");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $mode = 0\n"
			<< "[ShaderOverrideH710]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  clear = vb0 77 int\n"
			<< "  clear = ib 55 int\n"
			<< "  clear = so0 66 int\n"
			<< "  clear = ps-cb0 88 int\n"
			<< "  clear = vb1 44 int\n"
			<< "elif $mode == 2\n"
			<< "  clear = vb0->region(4, 8) 99 int\n"
			<< "endif\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-10 load ini");

	auto makeDefaultUavBuf = [&](UINT byteSize, uint32_t initWord, D3D12_RESOURCE_STATES finalState) {
		D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
		defHeap.CreationNodeMask = defHeap.VisibleNodeMask = 1;
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = byteSize;
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> buf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)), "H7-10 create uav buf");
		std::vector<uint32_t> init(byteSize / 4u, initWord);
		auto up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), byteSize, init.data());
		ctx.Reset();
		ctx.list->CopyBufferRegion(buf.Get(), 0, up.Get(), 0, byteSize);
		D3D12_RESOURCE_BARRIER tr{};
		tr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		tr.Transition = { buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, finalState };
		ctx.list->ResourceBarrier(1, &tr);
		ctx.ExecuteAndWait();
		return buf;
	};
	auto readbackDwords = [&](ID3D12Resource *buf, UINT count, D3D12_RESOURCE_STATES state) {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), count * 4u);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		ctx.list->CopyBufferRegion(rb.Get(), 0, buf, 0, count * 4u);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, state };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::vector<uint32_t> out(count, 0);
		void *p = nullptr;
		D3D12_RANGE rng{ 0, count * 4u };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-10 map rb");
		std::memcpy(out.data(), p, count * 4u);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return out;
	};

	auto vb0Buf = makeDefaultUavBuf(16, 11u, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	auto ibBuf = makeDefaultUavBuf(16, 22u, D3D12_RESOURCE_STATE_INDEX_BUFFER);
	auto soBuf = makeDefaultUavBuf(16, 33u, D3D12_RESOURCE_STATE_STREAM_OUT);
	auto cbBuf = makeDefaultUavBuf(256, 44u, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	const uint64_t zeroCounter = 0;
	auto soCounterBuf = makeDefaultUavBuf(8, 0u, D3D12_RESOURCE_STATE_STREAM_OUT);
	(void)zeroCounter;
	const std::array<uint32_t, 4> nonUavInit{ 101u, 102u, 103u, 104u };
	auto vb1NonUav = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(nonUavInit), nonUavInit.data());

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-10 rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	auto runDraw = [&](int mode) {
		MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		D3D12_VERTEX_BUFFER_VIEW vbViews[2]{
			{ vb0Buf->GetGPUVirtualAddress(), 16, 4 },
			{ vb1NonUav->GetGPUVirtualAddress(), 16, 4 }
		};
		D3D12_INDEX_BUFFER_VIEW ibView{ ibBuf->GetGPUVirtualAddress(), 16, DXGI_FORMAT_R32_UINT };
		D3D12_STREAM_OUTPUT_BUFFER_VIEW soView{ soBuf->GetGPUVirtualAddress(), 16, soCounterBuf->GetGPUVirtualAddress() };
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 2, vbViews);
		ctx.list->IASetIndexBuffer(&ibView);
		ctx.list->SOSetTargets(0, 1, &soView);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootConstantBufferView(0, cbBuf->GetGPUVirtualAddress());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
	};

	// Mode 1: full clear of vb0 (77), ib (55), so0 (66), ps-cb0 (88); non-UAV vb1 stays unchanged.
	runDraw(1);
	const auto vb0Vals = readbackDwords(vb0Buf.Get(), 4, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	const auto ibVals = readbackDwords(ibBuf.Get(), 4, D3D12_RESOURCE_STATE_INDEX_BUFFER);
	const auto soVals = readbackDwords(soBuf.Get(), 4, D3D12_RESOURCE_STATE_STREAM_OUT);
	const auto cbVals = readbackDwords(cbBuf.Get(), 4, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	H7Require(vb0Vals[0] == 77u && vb0Vals[1] == 77u && vb0Vals[2] == 77u && vb0Vals[3] == 77u,
		"H7-10 clear = vb0 cleared all dwords to 77");
	H7Require(ibVals[0] == 55u && ibVals[1] == 55u && ibVals[2] == 55u && ibVals[3] == 55u,
		"H7-10 clear = ib cleared all dwords to 55");
	H7Require(soVals[0] == 66u && soVals[1] == 66u && soVals[2] == 66u && soVals[3] == 66u,
		"H7-10 clear = so0 cleared all dwords to 66");
	H7Require(cbVals[0] == 88u && cbVals[1] == 88u && cbVals[2] == 88u && cbVals[3] == 88u,
		"H7-10 clear = ps-cb0 cleared all dwords to 88");
	{
		void *p = nullptr;
		D3D12_RANGE rng{ 0, sizeof(nonUavInit) };
		H7CheckHr(vb1NonUav->Map(0, &rng, &p), "H7-10 map vb1NonUav");
		const auto *words = static_cast<const uint32_t *>(p);
		H7Require(words[0] == 101u && words[3] == 104u, "H7-10 non-UAV vb1 skipped cleanly");
		D3D12_RANGE empty{ 0, 0 };
		vb1NonUav->Unmap(0, &empty);
	}

	// Mode 2: sub-region clear `clear = vb0->region(4, 8), 99, int` modifies only dwords [1..2].
	runDraw(2);
	const auto vb0RegVals = readbackDwords(vb0Buf.Get(), 4, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	H7Require(vb0RegVals[0] == 77u && vb0RegVals[1] == 99u && vb0RegVals[2] == 99u && vb0RegVals[3] == 77u,
		"H7-10 clear = vb0->region(4, 8) cleared only middle 2 dwords");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-10 WARP clear buffer slots had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-10-clear-buffer-slots\n");
}

void TestH711CheckTextureOverrideSpecialTargetsParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	H7Require(factory != nullptr && device != nullptr, "H7-11 factory and device valid");

	// 1. Parse-time check for all 6 special checktextureoverride targets.
	{
		Bunny::CommandListAction act{};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"checktextureoverride", L"bb", &act) &&
			act.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
			act.target.kind == Bunny::CommandListTargetKind::BackBuffer &&
			act.target.slot == static_cast<uint32_t>(DX12BackBufferSelect::Active),
			"H7-11 parse checktextureoverride = bb");
		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"checktextureoverride", L"r_bb", &act) &&
			act.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
			act.target.kind == Bunny::CommandListTargetKind::BackBuffer &&
			act.target.slot == static_cast<uint32_t>(DX12BackBufferSelect::Real),
			"H7-11 parse checktextureoverride = r_bb");
		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"checktextureoverride", L"f_bb", &act) &&
			act.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
			act.target.kind == Bunny::CommandListTargetKind::BackBuffer &&
			act.target.slot == static_cast<uint32_t>(DX12BackBufferSelect::Fake),
			"H7-11 parse checktextureoverride = f_bb");
		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"checktextureoverride", L"cursor_mask", &act) &&
			act.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
			act.target.kind == Bunny::CommandListTargetKind::CursorMask,
			"H7-11 parse checktextureoverride = cursor_mask");
		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"checktextureoverride", L"cursor_color", &act) &&
			act.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
			act.target.kind == Bunny::CommandListTargetKind::CursorColor,
			"H7-11 parse checktextureoverride = cursor_color");
		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"checktextureoverride", L"iniparams", &act) &&
			act.kind == Bunny::CommandListActionKind::CheckTextureOverride &&
			act.target.kind == Bunny::CommandListTargetKind::IniParams,
			"H7-11 parse checktextureoverride = iniparams");
	}

	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_11_special_cto";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);

	// Create wrapped DXGI factory + upscaled swapchain (real=128x128, fake=64x64) so r_bb, f_bb, and bb are distinct!
	ComPtr<IDXGIFactory4> rawFactory = factory;
	void *wfPtr = rawFactory.Detach();
	H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &wfPtr), "H7-11 wrap factory");
	ComPtr<IDXGIFactory4> wf;
	wf.Attach(static_cast<IDXGIFactory4 *>(wfPtr));

	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"DX12H711SpecialCtoWnd";
	RegisterClassExW(&wc);
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H711", WS_POPUP, 0, 0, 128, 128,
		nullptr, nullptr, wc.hInstance, nullptr);
	H7Require(hwnd != nullptr, "H7-11 test HWND");

	DX12DeviceConfig::Reset();
	DX12DeviceSettings upSettings{};
	upSettings.upscaling = 1;
	upSettings.upscaleMode = 1;
	upSettings.width = 128;
	upSettings.height = 128;
	DX12DeviceConfig::Apply(upSettings);

	DXGI_SWAP_CHAIN_DESC1 scDesc{};
	scDesc.Width = 64;
	scDesc.Height = 64;
	scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scDesc.SampleDesc.Count = 1;
	scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scDesc.BufferCount = 3;
	scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

	ComPtr<IDXGISwapChain1> sc1;
	H7CheckHr(wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
		"H7-11 CreateSwapChainForHwnd");
	ComPtr<IDXGISwapChain3> sc3;
	H7CheckHr(sc1.As(&sc3), "H7-11 QI IDXGISwapChain3");
	IDXGISwapChain *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc3.Get()));
	H7Require(DX12DeviceConfig::IsFakeSwapChainActive(nativeSc), "H7-11 fake swapchain active");
	DX12RuntimeState::SetActiveSwapChain(nativeSc);

	// Simple graphics PSO for draw-context checks.
	const char *vsSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0, 1);\n"
		"}\n";
	const char *psSrc =
		"float4 main() : SV_Target { return float4(0.25, 0.5, 0.75, 1.0); }\n";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_ROOT_SIGNATURE_DESC rsd{};
	rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-11 serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H7-11 create RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-11 create PSO");

	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-11 pso ps hash");

	// Compute expected exact desc hash for IniParams (1D 512x1 R32G32B32A32_FLOAT).
	D3D12_RESOURCE_DESC iniParamsDesc{};
	iniParamsDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
	iniParamsDesc.Width = Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count;
	iniParamsDesc.Height = 1;
	iniParamsDesc.DepthOrArraySize = 1;
	iniParamsDesc.MipLevels = 1;
	iniParamsDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	iniParamsDesc.SampleDesc.Count = 1;
	const uint32_t iniParamsHash = DX12TextureHashUtils::Dx11StyleTexture1DDescHash(iniParamsDesc, 0);
	H7Require(iniParamsHash != 0, "H7-11 IniParams 1D desc hash non-zero");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Device]\n"
			<< "upscaling = 1\n"
			<< "upscale_mode = 1\n"
			<< "width = 128\n"
			<< "height = 128\n"
			<< "[Constants]\n"
			<< "global $mode = 0\n"
			<< "global $hit_rbb = 0\n"
			<< "global $hit_fbb = 0\n"
			<< "global $hit_iniparams = 0\n"
			<< "global $hit_cursor_mask = 0\n"
			<< "global $last_rbb_w = 0\n"
			<< "global $last_fbb_w = 0\n"
			<< "global $last_ini_w = 0\n"
			<< "global $last_cursor_w = 0\n"
			<< "global $present_abort_flag = 0\n"
			<< "global $present_after_abort = 0\n"
			<< "global $present_post_rbb = 0\n"
			<< "[TextureOverrideRealBB]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 128\n"
			<< "match_height = 128\n"
			<< "match_bind_flags = +render_target\n"
			<< "$hit_rbb = $hit_rbb + 1\n"
			<< "$last_rbb_w = this->width\n"
			<< "post $present_post_rbb = $present_post_rbb + 1\n"
			<< "if $present_abort_flag == 1\n"
			<< "  handling = abort\n"
			<< "endif\n"
			<< "[TextureOverrideFakeBB]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 64\n"
			<< "match_height = 64\n"
			<< "match_bind_flags = +render_target\n"
			<< "$hit_fbb = $hit_fbb + 1\n"
			<< "$last_fbb_w = this->width\n"
			<< "[TextureOverrideIniParams]\n"
			<< "hash = " << HexHash32(iniParamsHash) << "\n"
			<< "$hit_iniparams = $hit_iniparams + 1\n"
			<< "$last_ini_w = this->width\n"
			<< "[TextureOverrideCursorMask]\n"
			<< "match_type = Texture2D\n"
			<< "match_format = R8G8B8A8_UNORM\n"
			<< "match_bind_flags = +shader_resource -render_target\n"
			<< "$hit_cursor_mask = $hit_cursor_mask + 1\n"
			<< "$last_cursor_w = this->width\n"
			<< "[ShaderOverrideDraw]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  checktextureoverride = r_bb\n"
			<< "elif $mode == 2\n"
			<< "  checktextureoverride = f_bb\n"
			<< "elif $mode == 3\n"
			<< "  checktextureoverride = bb\n"
			<< "  special = upscaling_switch_bb\n"
			<< "  checktextureoverride = bb\n"
			<< "elif $mode == 4\n"
			<< "  checktextureoverride = iniparams\n"
			<< "elif $mode == 5\n"
			<< "  checktextureoverride = cursor_mask\n"
			<< "  checktextureoverride = cursor_color\n"
			<< "endif\n"
			<< "[Present]\n"
			<< "checktextureoverride = r_bb\n"
			<< "$present_after_abort = $present_after_abort + 1\n"
			<< "checktextureoverride = iniparams\n"
			<< "[KeyCheckSpecial]\n"
			<< "key = VK_F20\n"
			<< "run = CommandListKeySpecial\n"
			<< "[CommandListKeySpecial]\n"
			<< "checktextureoverride = f_bb\n"
			<< "checktextureoverride = iniparams\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-11 load special checktextureoverride ini");
	DX12HotPathState::Update();

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-11 rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	auto runDraw = [&](int mode) {
		MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
	};
	auto getVar = [](const wchar_t *name) {
		return MigotoCommandVmUtils::LookupVariable({}, name);
	};

	// Mode 1: r_bb matches RealBB (128x128) only.
	runDraw(1);
	H7Require(getVar(L"$hit_rbb") == 1.0 && getVar(L"$last_rbb_w") == 128.0 && getVar(L"$hit_fbb") == 0.0,
		"H7-11 draw checktextureoverride = r_bb matched real 128x128 backbuffer");

	// Mode 2: f_bb matches FakeBB (64x64) only.
	runDraw(2);
	H7Require(getVar(L"$hit_fbb") == 1.0 && getVar(L"$last_fbb_w") == 64.0 && getVar(L"$hit_rbb") == 1.0,
		"H7-11 draw checktextureoverride = f_bb matched fake 64x64 backbuffer");

	// Mode 3: bb -> FakeBB (64), upscaling_switch_bb, bb -> RealBB (128) in the SAME draw (no stale cache!).
	DX12DeviceConfig::ResetBbIsUpscalingBbForFrame();
	runDraw(3);
	H7Require(getVar(L"$hit_fbb") == 2.0 && getVar(L"$hit_rbb") == 2.0,
		"H7-11 draw checktextureoverride = bb switched from fake to real across upscaling_switch_bb");

	// Mode 4: iniparams matches 1D 512x1 R32G32B32A32_FLOAT by exact 1D desc hash and reports this->width == 512.
	runDraw(4);
	H7Require(getVar(L"$hit_iniparams") == 1.0 && getVar(L"$last_ini_w") == 512.0,
		"H7-11 draw checktextureoverride = iniparams matched exact 1D desc hash and this->width==512");

	// Mode 5: cursor_mask & cursor_color execute cleanly and cursor_mask matches a valid cursor texture.
	runDraw(5);
	H7Require(getVar(L"$hit_cursor_mask") >= 1.0 && getVar(L"$last_cursor_w") > 0.0,
		"H7-11 draw checktextureoverride = cursor_mask matched cursor bitmap texture");

	// 2. [Present] pre & post checktextureoverride = r_bb + iniparams + handling = abort propagation.
	DX12PresentCall presCall{};
	DX12ModRunPresentPhase(nativeSc, presCall, false);
	H7Require(getVar(L"$hit_rbb") == 3.0 && getVar(L"$present_after_abort") == 1.0 && getVar(L"$hit_iniparams") == 2.0,
		"H7-11 [Present] pre ran checktextureoverride = r_bb and iniparams");
	DX12ModRunPresentPhase(nativeSc, presCall, true);
	H7Require(getVar(L"$present_post_rbb") >= 1.0,
		"H7-11 [Present] post ran TextureOverride post actions for r_bb");

	// Verify handling = abort inside matched TextureOverride aborts subsequent [Present] pre commands.
	MigotoCommandVmUtils::SetGlobal(L"$present_abort_flag", 1.0);
	DX12ModRunPresentPhase(nativeSc, presCall, false);
	H7Require(getVar(L"$hit_rbb") == 4.0 && getVar(L"$present_after_abort") == 1.0 && getVar(L"$hit_iniparams") == 2.0,
		"H7-11 [Present] checktextureoverride = r_bb propagated handling = abort");
	MigotoCommandVmUtils::SetGlobal(L"$present_abort_flag", 0.0);

	// 3. [Key*] command list checktextureoverride = f_bb + iniparams.
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListKeySpecial", false, 0, nativeSc);
	H7Require(getVar(L"$hit_fbb") == 3.0 && getVar(L"$hit_iniparams") == 3.0,
		"H7-11 [Key*] ran checktextureoverride = f_bb and iniparams");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-11 WARP special checktextureoverride targets had 0 debug errors");

	DX12RuntimeState::SetActiveSwapChain(nullptr);
	ctx.WaitIdle();
	sc3.Reset();
	sc1.Reset();
	wf.Reset();
	DestroyWindow(hwnd);
	UnregisterClassW(wc.lpszClassName, wc.hInstance);
	DX12DeviceConfig::Reset();
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-11-checktextureoverride-special-targets\n");
}

void TestH712DumpOptionsAndPoolSelectSlotParity(ID3D12Device *device)
{
	H7Require(device != nullptr, "H7-12 device valid");

	// 1. Parse-time check: dump accepts ALL valid FrameAnalysisOptionNames flags before target,
	//    while still rejecting unknown tokens.
	{
		Bunny::CommandListAction act{};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"dump", L"mono ResourceTex", &act, nullptr, L"ShaderOverrideTest") &&
			act.kind == Bunny::CommandListActionKind::DumpResource && act.dump &&
			(act.dump->formats & DX12AnalysisOptions::Mono) != 0 &&
			(act.dump->formats & DX12AnalysisOptions::Fmt2dDds) != 0,
			"H7-12 parse dump = mono ResourceTex");

		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"dump", L"share_dupes symlink dds ResourceTex", &act, nullptr, L"ShaderOverrideTest") &&
			act.dump &&
			(act.dump->formats & DX12AnalysisOptions::ShareDeduped) != 0 &&
			(act.dump->formats & DX12AnalysisOptions::Symlink) != 0 &&
			(act.dump->formats & DX12AnalysisOptions::Fmt2dDds) != 0,
			"H7-12 parse dump = share_dupes symlink dds ResourceTex");

		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"dump", L"dump_rt_dds o0", &act, nullptr, L"ShaderOverrideTest") &&
			act.dump &&
			(act.dump->formats & DX12AnalysisOptions::Rt) != 0 &&
			(act.dump->formats & DX12AnalysisOptions::Fmt2dDds) != 0,
			"H7-12 parse dump = dump_rt_dds o0");

		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"dump", L"dump_tex_jps ps-t0", &act, nullptr, L"ShaderOverrideTest") &&
			act.dump &&
			(act.dump->formats & DX12AnalysisOptions::Srv) != 0 &&
			(act.dump->formats & DX12AnalysisOptions::Fmt2dJps) != 0,
			"H7-12 parse dump = dump_tex_jps ps-t0");

		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"dump", L"dump_cb_txt ps-cb0", &act, nullptr, L"ShaderOverrideTest") &&
			act.dump &&
			(act.dump->formats & DX12AnalysisOptions::Cb) != 0 &&
			(act.dump->formats & DX12AnalysisOptions::Text) != 0,
			"H7-12 parse dump = dump_cb_txt ps-cb0");

		act = {};
		H7Require(Bunny::MigotoCommandListParser::ParseActionFromEntry(L"dump", L"deferred_ctx_immediate log buf PoolBuf[-1]", &act, nullptr, L"ShaderOverrideTest") &&
			act.dump && act.dump->targetKind == Bunny::DumpTargetKind::PoolSlot &&
			(act.dump->formats & DX12AnalysisOptions::Binary) != 0,
			"H7-12 parse dump = deferred_ctx_immediate log buf PoolBuf[-1]");

		act = {};
		H7Require(!Bunny::MigotoCommandListParser::ParseActionFromEntry(L"dump", L"totally_bogus_opt ResourceTex", &act, nullptr, L"ShaderOverrideTest"),
			"H7-12 reject unknown dump option token");
	}

	// 2. Runtime WARP Frame Analysis verification for FIFO/Ring general & texture pools + full dump flags.
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_12_dump_pool";
	const auto faDir = dir / L"FrameAnalysis";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);

	const char *vsSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0, 1);\n"
		"}\n";
	const char *psSrc =
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0, 0, 0)); }\n";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileH7Shader(psSrc, "main", "ps_5_0");

	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp.DescriptorTable = { 1, &srvRange };
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsd{};
	rsd.NumParameters = 1;
	rsd.pParameters = &rp;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-12 serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H7-12 create RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-12 create PSO");

	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
		"H7-12 ps hash");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Hunting]\nhunting = 1\n"
			<< "[ResourceBufA]\ntype = Buffer\nformat = R32_FLOAT\nstride = 4\ndata = R32_FLOAT 11.25 22.5 33.75 44.0\n"
			<< "[ResourceBufB]\ntype = Buffer\nformat = R32_FLOAT\nstride = 4\ndata = R32_FLOAT 55.5 66.25 77.0 88.5\n"
			<< "[PoolBufFifo]\npool_size = 4\npool_index_type = fifo\ntype = Buffer\n"
			<< "[PoolBufRing]\npool_size = 4\npool_index_type = ring\ntype = Buffer\n"
			<< "[PoolTexFifo]\npool_size = 4\npool_index_type = fifo\n"
			<< "[ShaderOverrideDumpPool]\nhash = " << HexHash64(psoInfo.ps) << "\n"
			<< "PoolBufFifo[100] = ResourceBufA\n"
			<< "PoolBufFifo[200] = ResourceBufB\n"
			<< "PoolBufRing[3] = ResourceBufA\n"
			<< "PoolBufRing[0] = ResourceBufB\n"
			<< "PoolTexFifo[50] = copy ps-t0\n"
			<< "dump = mono txt PoolBufFifo[100]\n"
			<< "dump = dump_cb_txt PoolBufFifo[200]\n"
			<< "dump = txt PoolBufFifo[999]\n"
			<< "dump = txt PoolBufRing[-1]\n"
			<< "dump = txt PoolBufRing[3:4]\n"
			<< "dump = share_dupes dds PoolTexFifo[50]\n"
			<< "dump = dds PoolTexFifo[777]\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-12 load dump pool ini");
	DX12HotPathState::Update();

	// Create 4x4 green SRV texture + RTV.
	auto greenTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	{
		std::vector<uint8_t> uploadBytes(4u * 256u, 0);
		for (UINT y = 0; y < 4; ++y) {
			for (UINT x = 0; x < 4; ++x) {
				auto *px = uploadBytes.data() + y * 256u + x * 4u;
				px[0] = 0; px[1] = 255; px[2] = 0; px[3] = 255;
			}
		}
		auto up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), uploadBytes.size(), uploadBytes.data());
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION src{ up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		D3D12_TEXTURE_COPY_LOCATION dst{ greenTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { greenTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
	}
	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-12 srv heap");
	ctx.wrappedDevice->CreateShaderResourceView(greenTex.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());

	auto rtvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-12 rtv heap");
	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtvTex.Get(), nullptr, rtvHandle);

	H7Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faDir.c_str()), "H7-12 begin FA dir");
	DX12FrameAnalysis::RequestCapture();
	DX12FrameAnalysis::BeginCapture();
	wchar_t faPathBuf[MAX_PATH]{};
	UINT64 faSession = 0;
	H7Require(DX12FrameAnalysisState::GetPath(faPathBuf, ARRAYSIZE(faPathBuf), &faSession), "H7-12 FA active");

	D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	D3D12_RECT sc{ 0, 0, 4, 4 };
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(pso.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();

	DX12FrameAnalysis::EndCapture(faSession);
	DX12FrameAnalysis::FinishCommandReadbacks(faDir.c_str(), faSession);
	DX12FrameAnalysis::End(faSession);

	bool foundFifo100 = false, foundFifo200 = false, foundRingNeg1 = false;
	bool foundRingWrapA = false, foundRingWrapB = false, foundTexFifo50 = false;
	int skipCount = 0;
	for (const auto &entry : std::filesystem::directory_iterator(faDir, ec)) {
		if (!entry.is_regular_file())
			continue;
		const auto fname = entry.path().filename().wstring();
		const auto lower = Bunny::IniDocumentText::ToLower(fname);
		if (lower == L"log.jsonl" || lower == L"log.txt") {
			std::ifstream f(entry.path());
			std::string line;
			while (std::getline(f, line)) {
				if (line.find("CommandDumpSkipped") != std::string::npos &&
					(line.find("PoolBufFifo[999]") != std::string::npos ||
					 line.find("PoolTexFifo[777]") != std::string::npos))
					++skipCount;
			}
			continue;
		}
		if (lower.ends_with(L".txt")) {
			std::ifstream f(entry.path());
			std::ostringstream ss;
			ss << f.rdbuf();
			const std::string text = ss.str();
			const bool hasA = text.find("11.25") != std::string::npos;
			const bool hasB = text.find("55.5") != std::string::npos;
			if (lower.find(L"poolbuffifo[100]") != std::wstring::npos && hasA)
				foundFifo100 = true;
			if (lower.find(L"poolbuffifo[200]") != std::wstring::npos && hasB)
				foundFifo200 = true;
			if (lower.find(L"poolbufring[-1]") != std::wstring::npos && hasA)
				foundRingNeg1 = true;
			if (lower.find(L"poolbufring[3]") != std::wstring::npos && hasA)
				foundRingWrapA = true;
			if (lower.find(L"poolbufring[0]") != std::wstring::npos && hasB)
				foundRingWrapB = true;
		} else if (lower.ends_with(L".dds")) {
			if (lower.find(L"pooltexfifo[50]") != std::wstring::npos && entry.file_size() >= 128)
				foundTexFifo50 = true;
		}
	}

	H7Require(foundFifo100, "H7-12 dump = mono txt PoolBufFifo[100] dumped FIFO key 100 (11.25)");
	H7Require(foundFifo200, "H7-12 dump = dump_cb_txt PoolBufFifo[200] dumped FIFO key 200 (55.5)");
	H7Require(foundRingNeg1, "H7-12 dump = txt PoolBufRing[-1] wrapped negative ring index to slot 3 (11.25)");
	H7Require(foundRingWrapA && foundRingWrapB, "H7-12 dump = txt PoolBufRing[3:4] dumped wrapping ring range slots 3 and 0");
	H7Require(foundTexFifo50, "H7-12 dump = share_dupes dds PoolTexFifo[50] dumped FIFO texture key 50");
	H7Require(skipCount >= 2, "H7-12 missing FIFO keys 999 and 777 logged pool_slot_not_found cleanly");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-12 WARP dump options and pool SelectSlot had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-12-dump-options-and-pool-selectslot\n");
}

void TestH713LocalSemanticsAndLastframeParity(ID3D12Device *device)
{
	// 1. Parse-time checks: non-CommandList local redeclaration (ShaderOverride, TextureOverride,
	//    ShaderRegex, Present) and CompilePhasedCommandLists + undeclared ResourceFoo->lastframe.
	{
		Bunny::IniDocument doc;
		std::wstring iniText =
			L"[Constants]\n"
			L"global $g = 1\n"
			L"[ResourceKnown]\n"
			L"type = Buffer\n"
			L"format = R32_FLOAT\n"
			L"stride = 4\n"
			L"data = R32_FLOAT 1.0\n"
			L"[ShaderRegexH713]\n"
			L"shader_model = ps_5_0\n"
			L"local $rdup = 5\n"
			L"local $rdup = 9\n"
			L"if 1\n"
			L"  local $rdup = 12\n"
			L"  local $rarm = 3\n"
			L"else\n"
			L"  local $rarm = 4\n"
			L"endif\n"
			L"[ShaderOverrideH713Parse]\n"
			L"hash = 123456789abcdef0\n"
			L"local $sdup = 10\n"
			L"local $sdup = 20\n"
			L"post local $sdup = 30\n"
			L"[TextureOverrideH713Parse]\n"
			L"hash = 11223344\n"
			L"local $tdup = 1\n"
			L"local $tdup = 2\n"
			L"if 1\n"
			L"  local $tdup = 3\n"
			L"endif\n"
			L"[Present]\n"
			L"local $pdup = 7\n"
			L"local $pdup = 8\n";
		H7Require(doc.Parse(iniText.c_str()), "H7-13 parse INI text");

		Bunny::ShaderRegexMap regexes;
		std::vector<std::wstring> warnings;
		Bunny::MigotoShaderRegexParser::ParseSections(doc, &regexes, warnings);
		H7Require(regexes.contains(L"ShaderRegexH713"), "H7-13 ShaderRegex parsed");
		size_t rdupDecls = 0, rarmDecls = 0;
		for (const auto &a : regexes.at(L"ShaderRegexH713").actions) {
			if (a.kind == Bunny::CommandListActionKind::LocalVariableAssignment) {
				const auto v = MigotoCommandVmUtils::ExtractVariableName(a.key);
				if (v == L"$rdup") ++rdupDecls;
				if (v == L"$rarm") ++rarmDecls;
			}
		}
		H7Require(rdupDecls == 1, "H7-13 ShaderRegex rejects duplicate/nested local $rdup redeclaration");
		H7Require(rarmDecls == 2, "H7-13 ShaderRegex allows sibling if/else local $rarm declarations");

		Bunny::ShaderOverrideMap soMap;
		Bunny::MigotoShaderOverrideParser::ParseSections(doc, &soMap, &warnings);
		H7Require(soMap.contains(0x123456789abcdef0ull), "H7-13 ShaderOverride parsed");
		size_t sdupDecls = 0;
		for (const auto &a : soMap.at(0x123456789abcdef0ull).actions) {
			if (a.kind == Bunny::CommandListActionKind::LocalVariableAssignment)
				++sdupDecls;
		}
		H7Require(sdupDecls == 1, "H7-13 ShaderOverride rejects duplicate & post local redeclaration");

		Bunny::TextureOverrideMap toMap;
		Bunny::MigotoTextureOverrideParser::ParseSections(doc, &toMap, &warnings);
		H7Require(toMap.contains(0x11223344u) && toMap.at(0x11223344u).size() == 1, "H7-13 TextureOverride parsed");
		size_t tdupDecls = 0;
		for (const auto &a : toMap.at(0x11223344u)[0].actions) {
			if (a.kind == Bunny::CommandListActionKind::LocalVariableAssignment)
				++tdupDecls;
		}
		H7Require(tdupDecls == 1, "H7-13 TextureOverride rejects duplicate & nested local redeclaration");

		Bunny::CommandListMap clMap;
		Bunny::MigotoCommandListParser::ParseSections(doc, &clMap);
		H7Require(clMap.contains(L"Present"), "H7-13 Present parsed");
		size_t pdupDecls = 0;
		for (const auto &a : clMap.at(L"Present").actions) {
			if (a.kind == Bunny::CommandListActionKind::LocalVariableAssignment)
				++pdupDecls;
		}
		H7Require(pdupDecls == 1, "H7-13 Present rejects duplicate local redeclaration");

		// Early-INI evaluation must reject ResourceKnown->lastframe.
		MigotoCommandVmUtils::ExpressionContext earlyCtx{};
		earlyCtx.iniEvaluation = MigotoCommandVmUtils::IniEvaluation::Setting;
		MigotoCommandVmUtils::ExpressionParser earlyParser(L"ResourceKnown->lastframe", earlyCtx);
		(void)earlyParser.Parse();
		H7Require(!earlyParser.ok, "H7-13 early INI rejects ResourceKnown->lastframe");
	}

	// 2. Runtime WARP verification:
	//    - DynamicShaderDrawMatch pre->post TextureOverride locals (both shader without own locals & with own locals,
	//      plus multi-match FIFO order across ps-t0 & ps-t1, plus explicit post checktextureoverride isolation)
	//    - Non-CommandList local redeclaration at runtime in ShaderOverride, TextureOverride, and Present
	//    - Undeclared ResourceMissing->lastframe rejected while declared ResourceKnown->lastframe / null->lastframe / ps-t0->lastframe == -1
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_13_locals_lastframe";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);

	const char *vsSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0, 1);\n"
		"}\n";
	const char *psA =
		"Texture2D<float4> t0 : register(t0);\n"
		"Texture2D<float4> t1 : register(t1);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)) + t1.Load(int3(0,0,0)); }\n";
	const char *psB =
		"Texture2D<float4> t0 : register(t0);\n"
		"Texture2D<float4> t1 : register(t1);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)) * 0.5 + t1.Load(int3(0,0,0)) * 0.5; }\n";
	const char *psC =
		"Texture2D<float4> t0 : register(t0);\n"
		"Texture2D<float4> t1 : register(t1);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)) * 0.25 + t1.Load(int3(0,0,0)) * 0.75; }\n";
	auto vsBlob = CompileH7Shader(vsSrc, "main", "vs_5_0");
	auto psABlob = CompileH7Shader(psA, "main", "ps_5_0");
	auto psBBlob = CompileH7Shader(psB, "main", "ps_5_0");
	auto psCBlob = CompileH7Shader(psC, "main", "ps_5_0");

	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 2;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp.DescriptorTable = { 1, &srvRange };
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsd{};
	rsd.NumParameters = 1;
	rsd.pParameters = &rp;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-13 serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H7-13 create RS");

	auto makePso = [&](ID3DBlob *psBlob) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rs.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-13 create PSO");
		return pso;
	};
	auto psoA = makePso(psABlob.Get());
	auto psoB = makePso(psBBlob.Get());
	auto psoC = makePso(psCBlob.Get());

	DX12PsoShaderInfo infoA{}, infoB{}, infoC{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoA.Get()), &infoA) && infoA.ps, "H7-13 psA hash");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoB.Get()), &infoB) && infoB.ps, "H7-13 psB hash");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoC.Get()), &infoC) && infoC.ps, "H7-13 psC hash");
	H7Require(infoA.ps != infoB.ps && infoA.ps != infoC.ps && infoB.ps != infoC.ps, "H7-13 distinct PS hashes");

	auto tex0 = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	auto tex1 = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-13 srv heap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
	auto srvCpu1 = D3D12_CPU_DESCRIPTOR_HANDLE{ srvCpu0.ptr + srvInc };
	ctx.wrappedDevice->CreateShaderResourceView(tex0.Get(), nullptr, srvCpu0);
	ctx.wrappedDevice->CreateShaderResourceView(tex1.Get(), nullptr, srvCpu1);

	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-13 rtv heap");
	auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $mode = 1\n"
			<< "global $idx = 0\n"
			<< "global $to_post_seq = 0\n"
			<< "global $to_dup_seen = 0\n"
			<< "global $to_arm_else = 0\n"
			<< "global $so_own_post = 0\n"
			<< "global $so_dup_pre = 0\n"
			<< "global $so_dup_post = 0\n"
			<< "global $so_v_isolated = 0\n"
			<< "global $dyn_no_loc_post = 0\n"
			<< "global $pres_dup = 0\n"
			<< "global $pres_else = 0\n"
			<< "global $lf_known = 99\n"
			<< "global $lf_missing = 77\n"
			<< "global $lf_null = 99\n"
			<< "global $lf_slot = 99\n"
			<< "[ResourceKnownBuf]\n"
			<< "type = Buffer\n"
			<< "format = R32_FLOAT\n"
			<< "stride = 4\n"
			<< "data = R32_FLOAT 1.0\n"
			<< "[TextureOverrideDynLoc]\n"
			<< "match_width = 8\n"
			<< "match_height = 8\n"
			<< "$idx = $idx + 1\n"
			<< "local $v = $idx * 10\n"
			<< "local $v = 999\n"
			<< "if 1\n"
			<< "  local $v = 888\n"
			<< "endif\n"
			<< "$to_dup_seen = $v\n"
			<< "if 0\n"
			<< "  local $arm = 11\n"
			<< "else\n"
			<< "  local $arm = 37\n"
			<< "  $to_arm_else = $arm\n"
			<< "endif\n"
			<< "post $to_post_seq = $to_post_seq * 100 + $v\n"
			// ShaderOverride A: fallback path (QueuePostTextureOverride -> RunQueuedPostTextureOverride)
			<< "[ShaderOverrideFallbackQueued]\n"
			<< "hash = " << HexHash64(infoA.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  checktextureoverride = ps-t0\n"
			<< "  checktextureoverride = ps-t1\n"
			<< "  $lf_known = ResourceKnownBuf->lastframe\n"
			<< "  $lf_missing = ResourceMissingBuf->lastframe\n"
			<< "  $lf_null = null->lastframe\n"
			<< "  $lf_slot = ps-t0->lastframe\n"
			<< "endif\n"
			// ShaderOverride B: DynamicShaderDrawMatch WITH own locals + duplicate/post local rejection + checktextureoverride
			<< "[ShaderOverrideDynWithLocals]\n"
			<< "hash = " << HexHash64(infoB.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  local $sdup = 15\n"
			<< "  local $sdup = 99\n"
			<< "  post local $sdup = 88\n"
			<< "  $so_dup_pre = $sdup\n"
			<< "  post $so_dup_post = $sdup\n"
			<< "  local $own = 63\n"
			<< "  local $v = 777\n"
			<< "  checktextureoverride = ps-t0\n"
			<< "  post $so_own_post = $own\n"
			<< "  post $so_v_isolated = $v\n"
			<< "endif\n"
			// ShaderOverride C: DynamicShaderDrawMatch WITHOUT own locals (post phase only) + multi-slot checktextureoverride
			<< "[ShaderOverrideDynNoOwnLocals]\n"
			<< "hash = " << HexHash64(infoC.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  checktextureoverride = ps-t0\n"
			<< "  checktextureoverride = ps-t1\n"
			<< "  post $dyn_no_loc_post = 1\n"
			<< "endif\n"
			<< "[Present]\n"
			<< "local $pdup = 25\n"
			<< "local $pdup = 99\n"
			<< "$pres_dup = $pdup\n"
			<< "if 0\n"
			<< "  local $pbranch = 1\n"
			<< "else\n"
			<< "  local $pbranch = 41\n"
			<< "  $pres_else = $pbranch\n"
			<< "endif\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-13 load runtime ini");
	DX12HotPathState::Update();

	const D3D12_VIEWPORT vp{ 0, 0, 8, 8, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 8, 8 };
	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

	// Draw A: DynamicShaderDrawMatch with NO own locals + two checktextureoverride matches (ps-t0 -> 10, ps-t1 -> 20).
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoA.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	auto getG = [](const wchar_t *n) {
		return MigotoCommandVmUtils::LookupVariable({}, n);
	};
	H7Require(getG(L"$to_dup_seen") == 20.0, "H7-13 TextureOverride rejected duplicate/nested local redeclaration ($v remained 20)");
	H7Require(getG(L"$to_arm_else") == 37.0, "H7-13 TextureOverride sibling else-arm local declaration succeeded");
	H7Require(getG(L"$to_post_seq") == 1020.0, "H7-13 DynamicShaderDrawMatch preserved TextureOverride pre->post locals in FIFO order (10 then 20 -> 1020)");
	H7Require(getG(L"$lf_known") == -1.0, "H7-13 declared ResourceKnownBuf->lastframe == -1");
	H7Require(getG(L"$lf_missing") == 77.0, "H7-13 undeclared ResourceMissingBuf->lastframe failed without overwriting $lf_missing");
	H7Require(getG(L"$lf_null") == -1.0, "H7-13 null->lastframe == -1");
	H7Require(getG(L"$lf_slot") == -1.0, "H7-13 ps-t0->lastframe == -1");

	// Draw B: DynamicShaderDrawMatch WITH own locals + checktextureoverride on ps-t0 ($idx becomes 3 -> $v == 30).
	MigotoCommandVmUtils::SetGlobal(L"$to_post_seq", 0.0);
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoB.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	H7Require(getG(L"$so_dup_pre") == 15.0 && getG(L"$so_dup_post") == 15.0,
		"H7-13 dynamic ShaderOverride rejected duplicate and post local redeclaration");
	H7Require(getG(L"$so_own_post") == 63.0,
		"H7-13 dynamic ShaderOverride preserved its own pre->post local alongside TextureOverride locals");
	H7Require(getG(L"$so_v_isolated") == 777.0,
		"H7-13 TextureOverride post local $v did not clobber caller ShaderOverride local $v");
	H7Require(getG(L"$to_post_seq") == 30.0,
		"H7-13 dynamic ShaderOverride with own locals also preserved TextureOverride pre->post local (30)");

	// Draw C: DynamicShaderDrawMatch WITHOUT own locals (post phase triggered by post $dyn_no_loc_post = 1)
	//         matching ps-t0 ($idx=4 -> $v=40) and ps-t1 ($idx=5 -> $v=50) -> FIFO 4050.
	MigotoCommandVmUtils::SetGlobal(L"$to_post_seq", 0.0);
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoC.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	H7Require(getG(L"$dyn_no_loc_post") == 1.0, "H7-13 DynamicShaderDrawMatch without own locals executed post phase");
	H7Require(getG(L"$to_post_seq") == 4050.0,
		"H7-13 DynamicShaderDrawMatch without own locals preserved TextureOverride pre->post locals in FIFO order (40 then 50 -> 4050)");

	// Present non-CommandList local redeclaration check.
	DX12PresentCall presCall{};
	DX12ModRunPresentPhase(nullptr, presCall, false);
	H7Require(getG(L"$pres_dup") == 25.0, "H7-13 [Present] rejected duplicate local redeclaration");
	H7Require(getG(L"$pres_else") == 41.0, "H7-13 [Present] allowed sibling else-arm local declaration");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-13 WARP local semantics & lastframe test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-13-local-semantics-and-lastframe\n");
}

void TestH714KeyPresetFixesParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	// 1. Key binding parser & execution semantics:
	//    - Unknown type= emits warning and falls back to Activate
	//    - Non-cycle $var does not split commas (min(3, 7) evaluates to 3)
	//    - Duplicate $var entries deduplicate (first wins) for both non-cycle (with hold save/restore) and cycle
	//    - ConditionActive unified truthiness on cycle & non-cycle
	{
		Bunny::IniDocument doc;
		const std::wstring iniText =
			L"[Constants]\n"
			L"global $expr_v = 0\n"
			L"global $dup_hold = 5\n"
			L"global $dup_cyc = 0\n"
			L"global $bad_type_v = 0\n"
			L"global $cond_v = 1\n"
			L"[KeyExprActivate]\n"
			L"key = F1\n"
			L"type = activate\n"
			L"$expr_v = null->HashRegion(0, 16)\n"
			L"[KeyDupHold]\n"
			L"key = F2\n"
			L"type = hold\n"
			L"$dup_hold = 11\n"
			L"$dup_hold = 99\n"
			L"[KeyDupCycle]\n"
			L"key = F3\n"
			L"type = cycle\n"
			L"condition = $cond_v\n"
			L"$dup_cyc = 1, 2\n"
			L"$dup_cyc = 8, 9\n"
			L"[KeyUnknownType]\n"
			L"key = F4\n"
			L"type = bogus_key_mode\n"
			L"$bad_type_v = 42\n";
		H7Require(doc.Parse(iniText.c_str()), "H7-14 parse key INI");
		Bunny::DX12ConstantsVmUtils::Initialize(doc);

		std::vector<std::wstring> warnings;
		std::vector<Bunny::MigotoKeyBindingUtils::Binding> bindings;
		Bunny::MigotoKeyBindingUtils::ParseSections(doc, &bindings, &warnings);

		bool warnedUnknownType = false;
		for (const auto &w : warnings) {
			if (w.find(L"unknown key type") != std::wstring::npos && w.find(L"bogus_key_mode") != std::wstring::npos)
				warnedUnknownType = true;
		}
		H7Require(warnedUnknownType, "H7-14 unknown key type= emits warning");

		for (const auto &b : bindings) {
			if (b.section == L"KeyUnknownType")
				H7Require(b.type == Bunny::MigotoKeyBindingUtils::BindingType::Activate, "H7-14 unknown type falls back to Activate");
			if (b.section == L"KeyExprActivate")
				H7Require(b.variables.size() == 1 && b.variables[0].values.size() == 1 && b.variables[0].values[0].expression == L"null->HashRegion(0, 16)",
					"H7-14 non-cycle $var does not comma-split null->HashRegion(0, 16)");
			if (b.section == L"KeyDupHold")
				H7Require(b.variables.size() == 1 && b.variables[0].values.size() == 1 && b.variables[0].values[0].expression == L"11",
					"H7-14 non-cycle duplicate $var deduplicated (first wins)");
			if (b.section == L"KeyDupCycle")
				H7Require(b.variables.size() == 1 && b.variables[0].values.size() == 2 && b.variables[0].values[0].expression == L"1",
					"H7-14 cycle duplicate $var deduplicated (first wins)");
		}

		Bunny::MigotoKeyBindingUtils::FrameState state;
		migoto::XInputSnapshot pads;
		ULONGLONG tick = 1000;
		auto stepKeys = [&](std::initializer_list<int> downKeys) {
			auto readKey = [&](int vk) -> bool {
				for (int k : downKeys)
					if (k == vk) return true;
				return false;
			};
			tick += 16;
			Bunny::MigotoKeyBindingUtils::ProcessBindings(bindings, state, readKey, pads,
				[](const std::wstring &, bool) {}, [&]() { return tick; });
		};

		// Press F1: $expr_v = null->HashRegion(0, 16) -> RESOURCE_NOT_FOUND (-2)
		stepKeys({ VK_F1 });
		stepKeys({});
		H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$expr_v") == ResourcePropertyResult::RESOURCE_NOT_FOUND,
			"H7-14 non-cycle $expr_v = null->HashRegion(0, 16) evaluated to RESOURCE_NOT_FOUND (-2) without comma split");

		// Hold F2: $dup_hold becomes 11, release F2 restores 5 cleanly with empty save map
		stepKeys({ VK_F2 });
		H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$dup_hold") == 11.0,
			"H7-14 duplicate hold $dup_hold activated to first value 11");
		stepKeys({});
		H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$dup_hold") == 5.0 && state.saves.empty(),
			"H7-14 duplicate hold $dup_hold restored cleanly to 5 without refcount leak");

		// Cycle F3: cycles 1 -> 2 -> 1
		stepKeys({ VK_F3 });
		stepKeys({});
		H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$dup_cyc") == 1.0, "H7-14 cycle step 0 == 1");
		stepKeys({ VK_F3 });
		stepKeys({});
		H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$dup_cyc") == 2.0, "H7-14 cycle step 1 == 2");

		// Press F4 (unknown type -> Activate): sets $bad_type_v = 42
		stepKeys({ VK_F4 });
		stepKeys({});
		H7Require(MigotoCommandVmUtils::LookupVariable({}, L"$bad_type_v") == 42.0,
			"H7-14 unknown type= defaulted to Activate and ran variable assignment");
	}

	// 2. WARP runtime verification for DX12KeyCommandLists:
	//    - o0 = f_bb renders custom shader output directly to the upscaling fake backbuffer
	//    - so0 = ResourceKeySo captures stream-output vertices via CustomShader invoked from Key command list
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_14_key_cmdlists";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);

	ComPtr<IDXGIFactory4> wf = factory;
	void *rawFactory = wf.Detach();
	H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &rawFactory), "H7-14 wrap factory");
	wf.Attach(static_cast<IDXGIFactory4 *>(rawFactory));

	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"DX12H714KeyCmdWnd";
	RegisterClassExW(&wc);
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H714", WS_POPUP, 0, 0, 128, 128,
		nullptr, nullptr, wc.hInstance, nullptr);
	H7Require(hwnd != nullptr, "H7-14 test HWND");

	DX12DeviceConfig::Reset();
	DX12DeviceSettings upSettings{};
	upSettings.upscaling = 1;
	upSettings.upscaleMode = 1;
	upSettings.width = 128;
	upSettings.height = 128;
	DX12DeviceConfig::Apply(upSettings);

	DXGI_SWAP_CHAIN_DESC1 scDesc{};
	scDesc.Width = 64;
	scDesc.Height = 64;
	scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scDesc.SampleDesc.Count = 1;
	scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scDesc.BufferCount = 3;
	scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

	ComPtr<IDXGISwapChain1> sc1;
	H7CheckHr(wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
		"H7-14 CreateSwapChainForHwnd");
	ComPtr<IDXGISwapChain3> sc3;
	H7CheckHr(sc1.As(&sc3), "H7-14 QI IDXGISwapChain3");
	IDXGISwapChain *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc3.Get()));
	H7Require(DX12DeviceConfig::IsFakeSwapChainActive(nativeSc), "H7-14 fake swapchain active");
	DX12RuntimeState::SetActiveSwapChain(nativeSc);

	// Write HLSL shaders for CustomShaderKeyFakeBb (VS+PS solid magenta) and CustomShaderKeySo (VS+GS stream out).
	WriteH7TextFile(dir / L"key_fbb_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0, 1);\n"
		"}\n");
	WriteH7TextFile(dir / L"key_fbb_ps.hlsl",
		"float4 main() : SV_Target { return float4(1.0, 0.0, 1.0, 1.0); }\n");
	WriteH7TextFile(dir / L"key_so_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  return float4(float(id) + 1.0, 2.0, 3.0, 4.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"key_so_gs.hlsl",
		"struct Out { float4 pos : SV_Position; };\n"
		"[maxvertexcount(3)]\n"
		"void main(triangle float4 inp[3] : SV_Position, inout PointStream<Out> stream) {\n"
		"  Out o;\n"
		"  o.pos = inp[0]; stream.Append(o);\n"
		"  o.pos = inp[1]; stream.Append(o);\n"
		"  o.pos = inp[2]; stream.Append(o);\n"
		"}\n");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Device]\n"
			<< "upscaling = 1\n"
			<< "upscale_mode = 1\n"
			<< "width = 128\n"
			<< "height = 128\n"
			<< "[ResourceKeySo]\n"
			<< "type = Buffer\n"
			<< "stride = 16\n"
			<< "array = 4\n"
			<< "[CustomShaderKeyFakeBb]\n"
			<< "vs = key_fbb_vs.hlsl\n"
			<< "ps = key_fbb_ps.hlsl\n"
			<< "cull = none\n"
			<< "o0 = f_bb\n"
			<< "draw = 3, 0\n"
			<< "[CustomShaderKeySo]\n"
			<< "vs = key_so_vs.hlsl\n"
			<< "gs = key_so_gs.hlsl\n"
			<< "topology = triangle_list\n"
			<< "so0 = ResourceKeySo\n"
			<< "o0 = null\n"
			<< "draw = 3, 0\n"
			<< "[CommandListKeyFbb]\n"
			<< "run = CustomShaderKeyFakeBb\n"
			<< "[CommandListKeySo]\n"
			<< "run = CustomShaderKeySo\n"
			<< "[KeyTriggerFbb]\n"
			<< "key = F6\n"
			<< "run = CommandListKeyFbb\n"
			<< "[KeyTriggerSo]\n"
			<< "key = F7\n"
			<< "run = CommandListKeySo\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-14 load key cmdlists ini");
	DX12HotPathState::Update();

	// Clear fake backbuffer to black first, then run CommandListKeyFbb and verify magenta pixel in fake BB!
	ComPtr<ID3D12Resource> fakeBb;
	H7Require(DX12RuntimeState::AcquireCurrentBackBuffer(&fakeBb, DX12BackBufferSelect::Fake) && fakeBb,
		"H7-14 acquire fake backbuffer");
	{
		D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)), "H7-14 clear rtv heap");
		device->CreateRenderTargetView(fakeBb.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { fakeBb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b);
		const float black[4] = { 0, 0, 0, 1 };
		ctx.list->ClearRenderTargetView(rtvHeap->GetCPUDescriptorHandleForHeapStart(), black, 0, nullptr);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
	}

	H7Require(DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListKeyFbb", false),
		"H7-14 RunKeyCommandPhase(CommandListKeyFbb) succeeded");
	{
		auto rb = CreateH7ReadbackBuffer(device, 256);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { fakeBb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b);
		D3D12_TEXTURE_COPY_LOCATION src{ fakeBb.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256 };
		D3D12_BOX box{ 16, 16, 0, 17, 17, 1 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		D3D12_RANGE rng{ 0, 4 }, empty{};
		void *mapped = nullptr;
		H7CheckHr(rb->Map(0, &rng, &mapped), "H7-14 map fake BB readback");
		uint8_t bytes[4] = {};
		std::memcpy(bytes, mapped, 4);
		rb->Unmap(0, &empty);
		H7Require(bytes[0] == 255 && bytes[1] == 0 && bytes[2] == 255 && bytes[3] == 255,
			"H7-14 Key CustomShader o0 = f_bb rendered MAGENTA directly to fake backbuffer");
	}

	// Run CommandListKeySo and read back ResourceKeySo to verify stream-output vertices were written!
	H7Require(DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListKeySo", false),
		"H7-14 RunKeyCommandPhase(CommandListKeySo) succeeded");
	{
		ComPtr<ID3D12Resource> soBuf, soCounter;
		UINT64 soBytes = 0;
		D3D12_RESOURCE_STATES soRestore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		H7Require(DX12EnsureNamedStreamOutputBuffer(device, L"ResourceKeySo", soBuf, soCounter, soBytes, soRestore) && soBuf,
			"H7-14 acquire ResourceKeySo after key draw");
		auto rb = CreateH7ReadbackBuffer(device, 64);
		ctx.Reset();
		if (soRestore != D3D12_RESOURCE_STATE_COPY_SOURCE) {
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { soBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				soRestore, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b);
		}
		ctx.list->CopyBufferRegion(rb.Get(), 0, soBuf.Get(), 0, 48);
		if (soRestore != D3D12_RESOURCE_STATE_COPY_SOURCE) {
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { soBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_SOURCE, soRestore };
			ctx.list->ResourceBarrier(1, &b);
		}
		ctx.ExecuteAndWait();
		D3D12_RANGE rng{ 0, 48 }, empty{};
		void *mapped = nullptr;
		H7CheckHr(rb->Map(0, &rng, &mapped), "H7-14 map SO readback");
		float vals[12] = {};
		std::memcpy(vals, mapped, 48);
		rb->Unmap(0, &empty);
		H7Require(vals[0] == 1.0f && vals[1] == 2.0f && vals[2] == 3.0f && vals[3] == 4.0f &&
			vals[4] == 2.0f && vals[8] == 3.0f,
			"H7-14 Key CustomShader so0 = ResourceKeySo wrote stream-output vertices");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-14 WARP Key o0=f_bb and so0=ResourceKeySo had 0 debug errors");

	DX12RuntimeState::SetActiveSwapChain(nullptr);
	sc3.Reset();
	sc1.Reset();
	DestroyWindow(hwnd);
	UnregisterClassW(wc.lpszClassName, wc.hInstance);
	DX12DeviceConfig::Reset();
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-14-key-preset-fixes\n");
}

void TestH715ComputeOverridesAndCustomShaderParity(ID3D12Device *device)
{
	const auto dir = std::filesystem::temp_directory_path() / L"dx12_h7_15_compute_parity";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir / L"submod", ec);

	H7GpuContext ctx(device);

	// 1. Game compute shader (reads t0, writes u0) + two distinct game compute shaders for duplicate/indirect tests.
	const char *gameCsSrc =
		"Buffer<float> gIn : register(t0);\n"
		"RWBuffer<float> gOut : register(u0);\n"
		"[numthreads(1,1,1)] void main() { gOut[0] = gIn[0] + 1.0f; }\n";
	const char *gameCsAutoSrc =
		"Buffer<float> gIn : register(t0);\n"
		"RWBuffer<float> gOut : register(u0);\n"
		"[numthreads(1,1,1)] void main() { gOut[0] = gIn[0] + 2.0f; }\n";
	auto gameCsBlob = CompileH7Shader(gameCsSrc, "main", "cs_5_0");
	auto gameCsAutoBlob = CompileH7Shader(gameCsAutoSrc, "main", "cs_5_0");

	D3D12_DESCRIPTOR_RANGE csRanges[2]{};
	csRanges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	csRanges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 };
	D3D12_ROOT_PARAMETER csRp{};
	csRp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csRp.DescriptorTable = { 2, csRanges };
	D3D12_ROOT_SIGNATURE_DESC csRsd{ 1, &csRp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> csRsBlob, csRsErr;
	H7CheckHr(D3D12SerializeRootSignature(&csRsd, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &csRsErr), "H7-15 serialize CS RS");
	ComPtr<ID3D12RootSignature> csRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "H7-15 create CS RS");

	auto makeCsPso = [&](ID3DBlob *blob) {
		D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
		cd.pRootSignature = csRs.Get();
		cd.CS = { blob->GetBufferPointer(), blob->GetBufferSize() };
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso)), "H7-15 create CS PSO");
		return pso;
	};
	auto psoGameCs = makeCsPso(gameCsBlob.Get());
	auto psoGameCsAuto = makeCsPso(gameCsAutoBlob.Get());

	DX12PsoShaderInfo infoGameCs{}, infoGameCsAuto{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGameCs.Get()), &infoGameCs) && infoGameCs.cs, "H7-15 cs hash");
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGameCsAuto.Get()), &infoGameCsAuto) && infoGameCsAuto.cs, "H7-15 csAuto hash");
	H7Require(infoGameCs.cs != infoGameCsAuto.cs, "H7-15 distinct CS hashes");

	// Graphics PSO to test [TextureOverride*] -> run = CustomShaderFromTo with cs-t0 = this and child store = ..., this, 0.
	const char *gfxVsSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0, 1);\n"
		"}\n";
	const char *gfxPsSrc =
		"Buffer<float> t0 : register(t0);\n"
		"float4 main() : SV_Target { return float4(t0[0], 0, 0, 1); }\n";
	auto gfxVsBlob = CompileH7Shader(gfxVsSrc, "main", "vs_5_0");
	auto gfxPsBlob = CompileH7Shader(gfxPsSrc, "main", "ps_5_0");
	D3D12_DESCRIPTOR_RANGE gfxSrvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER gfxRp{};
	gfxRp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxRp.DescriptorTable = { 1, &gfxSrvRange };
	gfxRp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsd{ 1, &gfxRp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> gfxRsBlob, gfxRsErr;
	H7CheckHr(D3D12SerializeRootSignature(&gfxRsd, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &gfxRsErr), "H7-15 serialize GFX RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H7-15 create GFX RS");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
	gpd.pRootSignature = gfxRs.Get();
	gpd.VS = { gfxVsBlob->GetBufferPointer(), gfxVsBlob->GetBufferSize() };
	gpd.PS = { gfxPsBlob->GetBufferPointer(), gfxPsBlob->GetBufferSize() };
	gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpd.SampleMask = UINT_MAX;
	gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpd.NumRenderTargets = 1;
	gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoGfx;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&psoGfx)), "H7-15 create GFX PSO");
	DX12PsoShaderInfo infoGfx{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGfx.Get()), &infoGfx) && infoGfx.ps, "H7-15 gfx ps hash");

	// Custom compute shaders written to disk.
	WriteH7TextFile(dir / L"cs_write_77.hlsl",
		"RWBuffer<float> u0 : register(u0);\n"
		"[numthreads(1,1,1)] void main() { u0[0] = 77.5f; }\n");
	WriteH7TextFile(dir / L"cs_double_this.hlsl",
		"Buffer<float> t0 : register(t0);\n"
		"RWBuffer<float> u0 : register(u0);\n"
		"[numthreads(1,1,1)] void main() { u0[0] = t0[0] * 2.0f; }\n");

	// Create game buffers: inBuf (16B, float 12.25f) and outBuf (16B UAV) + indirect dispatch args buffer (1,1,1).
	auto makeDefaultBuf = [&](UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initState) {
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		d.Width = size;
		d.Height = 1;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		d.Flags = flags;
		ComPtr<ID3D12Resource> b;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initState, nullptr, IID_PPV_ARGS(&b)),
			"H7-15 create default buffer");
		return b;
	};
	const float initIn[4] = { 12.25f, 0.0f, 0.0f, 0.0f };
	auto upIn = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 16, initIn);
	auto inBuf = makeDefaultBuf(16, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	auto outBuf = makeDefaultBuf(16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const UINT dispArgs[3] = { 1, 1, 1 };
	auto upArgs = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), 12, dispArgs);
	auto argBuf = makeDefaultBuf(16, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	{
		ctx.Reset();
		ctx.list->CopyBufferRegion(inBuf.Get(), 0, upIn.Get(), 0, 16);
		ctx.list->CopyBufferRegion(argBuf.Get(), 0, upArgs.Get(), 0, 12);
		D3D12_RESOURCE_BARRIER bs[2]{};
		bs[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		bs[0].Transition = { inBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		bs[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		bs[1].Transition = { argBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT };
		ctx.list->ResourceBarrier(2, bs);
		ctx.ExecuteAndWait();
	}

	// Descriptor heap for compute (t0 = inBuf, u0 = outBuf) and graphics (t0 = inBuf).
	D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> descHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&descHeap)), "H7-15 desc heap");
	const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto cpu0 = descHeap->GetCPUDescriptorHandleForHeapStart();
	auto cpu1 = D3D12_CPU_DESCRIPTOR_HANDLE{ cpu0.ptr + inc };
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Buffer = { 0, 4, 0, D3D12_BUFFER_SRV_FLAG_NONE };
	ctx.wrappedDevice->CreateShaderResourceView(inBuf.Get(), &srvDesc, cpu0);
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer = { 0, 4, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE };
	ctx.wrappedDevice->CreateUnorderedAccessView(outBuf.Get(), nullptr, &uavDesc, cpu1);

	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-15 rtv heap");
	auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	D3D12_INDIRECT_ARGUMENT_DESC indArg{};
	indArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
	sigDesc.ByteStride = 12;
	sigDesc.NumArgumentDescs = 1;
	sigDesc.pArgumentDescs = &indArg;
	ComPtr<ID3D12CommandSignature> cmdSig;
	H7CheckHr(ctx.wrappedDevice->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&cmdSig)), "H7-15 cmd sig");

	// Submod namespaced INI testing ResourceNsBuf->size inside ExecuteIndirect validComputeExpr.
	WriteH7TextFile(dir / L"submod" / L"ns.ini",
		"namespace = submod\n"
		"[ResourceNsBuf]\n"
		"type = Buffer\n"
		"format = R32_FLOAT\n"
		"stride = 4\n"
		"data = R32_FLOAT 1.0 2.0 3.0 4.0\n"
		"[CommandListNsIndirect]\n"
		"$ns_buf_sz = ResourceNsBuf->size\n");

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Include]\n"
			<< "include = submod\\ns.ini\n"
			<< "[Rendering]\n"
			<< "auto_check_texture_slots = cs-t0\n"
			<< "[Constants]\n"
			<< "global $cs_srv_stored = 0\n"
			<< "global $cs_stored = 0\n"
			<< "global $cs_pass = 1\n"
			<< "global $dup_pa = 0\n"
			<< "global $dup_pb = 0\n"
			<< "global $ps_named_sz = 0\n"
			<< "global $ns_buf_sz = 0\n"
			<< "global $auto_cs_hits = 0\n"
			<< "global $this_doubled = 0\n"
			<< "global $child_this_stored = 0\n"
			<< "[ResourcePs-Foo]\n"
			<< "type = Buffer\n"
			<< "format = R32_FLOAT\n"
			<< "stride = 4\n"
			<< "data = R32_FLOAT 5.0 6.0\n"
			<< "[ResourceModSrc]\n"
			<< "type = Buffer\n"
			<< "format = R32_FLOAT\n"
			<< "stride = 4\n"
			<< "data = R32_FLOAT 33.25\n"
			<< "[ResourceModUav]\n"
			<< "type = RWBuffer\n"
			<< "format = R32_FLOAT\n"
			<< "array = 4\n"
			<< "[ResourceThisOut]\n"
			<< "type = RWBuffer\n"
			<< "format = R32_FLOAT\n"
			<< "data = R32_FLOAT 0.0 0.0 0.0 0.0\n"
			<< "[CustomShaderStoreFromModUav]\n"
			<< "cs = cs_write_77.hlsl\n"
			<< "cs-t0 = ResourceModSrc\n"
			<< "cs-u0 = ResourceModUav\n"
			<< "if $cs_pass == 1\n"
			<< "  dispatch = 1, 1, 1\n"
			<< "  store = $cs_srv_stored, cs-t0, 0\n"
			<< "else\n"
			<< "  store = $cs_stored, cs-u0, 0\n"
			<< "endif\n"
			<< "[CommandListChildFromCs]\n"
			<< "store = $child_this_stored, this, 0\n"
			<< "[CustomShaderFromTo]\n"
			<< "cs = cs_double_this.hlsl\n"
			<< "cs-t0 = this\n"
			<< "cs-u0 = ResourceThisOut\n"
			<< "dispatch = 1, 1, 1\n"
			<< "run = CommandListChildFromCs\n"
			// Duplicate compute ShaderOverrides sharing hash infoGameCs.cs with independent branch locals + validComputeExpr checks
			<< "[ShaderOverrideCompDupA]\n"
			<< "hash = " << HexHash64(infoGameCs.cs) << "\n"
			<< "allow_duplicate_hash = true\n"
			<< "if 1\n"
			<< "  local $a = 11\n"
			<< "  post $dup_pa = $a\n"
			<< "endif\n"
			<< "$ps_named_sz = ResourcePs-Foo->size\n"
			<< "run = CommandList\\submod\\NsIndirect\n"
			<< "run = CustomShaderStoreFromModUav\n"
			<< "[ShaderOverrideCompDupB]\n"
			<< "hash = " << HexHash64(infoGameCs.cs) << "\n"
			<< "allow_duplicate_hash = true\n"
			<< "if 1\n"
			<< "  local $b = 22\n"
			<< "  post $dup_pb = $b\n"
			<< "endif\n"
			// Auto-check compute TextureOverride matching 16-byte inBuf on cs-t0 during ExecuteIndirect!
			<< "[TextureOverrideAutoCs]\n"
			<< "match_type = Buffer\n"
			<< "match_byte_width = 16\n"
			<< "if draw_type == 9\n"
			<< "  $auto_cs_hits = $auto_cs_hits + 1\n"
			<< "endif\n"
			<< "if draw_type == 3\n"
			<< "  run = CustomShaderFromTo\n"
			<< "endif\n"
			<< "[ShaderOverrideGfxThis]\n"
			<< "hash = " << HexHash64(infoGfx.ps) << "\n"
			<< "checktextureoverride = ps-t0\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-15 load compute parity ini");
	DX12HotPathState::Update();

	auto getG = [](const wchar_t *n) { return MigotoCommandVmUtils::LookupVariable({}, n); };
	ID3D12DescriptorHeap *heaps[] = { descHeap.Get() };

	// Test A: ExecuteIndirect on psoGameCs -> verifies validComputeExpr (ResourcePs-Foo->size & namespaced ResourceNsBuf->size),
	//         duplicate ShaderOverride local merge ($dup_pa == 11, $dup_pb == 22), and CustomShader store from cs-u0 ($cs_stored == 77.5)!
	ctx.Reset();
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetComputeRootDescriptorTable(0, descHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoGameCs.Get());
	ctx.list->ExecuteIndirect(cmdSig.Get(), 1, argBuf.Get(), 0, nullptr, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();

	H7Require(getG(L"$ps_named_sz") == 8.0, "H7-15 ExecuteIndirect validComputeExpr did not false-positive on ResourcePs-Foo->size");
	H7Require(getG(L"$ns_buf_sz") == 16.0, "H7-15 ExecuteIndirect validComputeExpr resolved namespaced ResourceNsBuf->size");
	H7Require(getG(L"$dup_pa") == 11.0 && getG(L"$dup_pb") == 22.0,
		"H7-15 duplicate compute ShaderOverrides preserved both branch locals without slot collision");
	H7Require(getG(L"$cs_srv_stored") == 33.25,
		"H7-15 StoreBufferFloat inside compute CustomShader read executor.mComputeResources cs-t0 (33.25)");

	// Pass 2 on a fresh command list after ResourceModUav submission: reads cs-u0 = 77.5 from executor.mComputeResources!
	MigotoCommandVmUtils::SetGlobal(L"$cs_pass", 2.0);
	ctx.Reset();
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetComputeRootDescriptorTable(0, descHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoGameCs.Get());
	ctx.list->ExecuteIndirect(cmdSig.Get(), 1, argBuf.Get(), 0, nullptr, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();
	H7Require(getG(L"$cs_stored") == 77.5,
		"H7-15 StoreBufferFloat inside compute CustomShader read submitted executor.mComputeResources cs-u0 (77.5)");

	// Test B: ExecuteIndirect on psoGameCsAuto (NO ShaderOverride for this CS, ONLY auto_check_texture_slots = 1!)
	MigotoCommandVmUtils::SetGlobal(L"$auto_cs_hits", 0.0);
	ctx.Reset();
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetComputeRootDescriptorTable(0, descHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoGameCsAuto.Get());
	ctx.list->ExecuteIndirect(cmdSig.Get(), 1, argBuf.Get(), 0, nullptr, 0);
	ctx.ExecuteAndWait();
	H7Require(getG(L"$auto_cs_hits") >= 1.0,
		"H7-15 ExecuteIndirect honored auto_check_texture_slots on cs-t0 without a direct ShaderOverride");

	// Test C: Graphics draw triggering [TextureOverrideAutoCs] -> run = CustomShaderFromTo -> cs-t0 = this + child store = ..., this, 0
	const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 4, 4 };
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, descHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoGfx.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();

	H7Require(getG(L"$child_this_stored") == 12.25,
		"H7-15 RunCustomCompute forwarded mCurrentThisMatch to child CommandList store = ..., this, 0");
	// Verify ResourceThisOut written by cs_double_this.hlsl reading cs-t0 = this (12.25 * 2 = 24.5) via GPU readback.
	{
		auto loaded = EnsureLoadedResourceForPreSkin(device, L"ResourceThisOut");
		H7Require(loaded && loaded->uavResource, "H7-15 ResourceThisOut UAV allocated");
		auto rb = CreateH7ReadbackBuffer(device, 16);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { loaded->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b);
		ctx.list->CopyBufferRegion(rb.Get(), 0, loaded->uavResource, 0, 16);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		D3D12_RANGE rng{ 0, 4 }, empty{};
		void *mapped = nullptr;
		H7CheckHr(rb->Map(0, &rng, &mapped), "H7-15 map ResourceThisOut readback");
		float outVal = 0.0f;
		std::memcpy(&outVal, mapped, sizeof(float));
		rb->Unmap(0, &empty);
		H7Require(outVal == 24.5f, "H7-15 RunCustomCompute bound buffer `this` to cs-t0 and computed 12.25 * 2 = 24.5");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-15 WARP compute override & CustomShader test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-15-compute-overrides-and-customshader\n");
}

void TestH717ExpressionPropertyEdgeParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_17_expr_prop";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Build graphics PSO (VS with POSITION + COLOR -> PS sampling t0 buffer and outputting red)
	// and compute PSO (CS sampling t0 buffer).
	D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp.DescriptorTable = { 1, &srvRange };
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> rsBlob, errBlob;
	H7CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob), "H7-17 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H7-17 create gfx RS");

	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> csRsBlob;
	H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &errBlob), "H7-17 cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "H7-17 create cs RS");

	auto vsBlob = CompileH7Shader(
		"struct VSIn { float3 pos : POSITION; float4 col : COLOR; };\n"
		"float4 main(VSIn i) : SV_Position { return float4(i.pos, 1.0); }\n", "main", "vs_5_0");
	auto psBlob = CompileH7Shader(
		"Buffer<float> t0 : register(t0);\n"
		"float4 main() : SV_Target { return float4(1.0 + t0[0] * 0.0, 0.0, 0.0, 1.0); }\n", "main", "ps_5_0");
	auto csBlob = CompileH7Shader(
		"Buffer<float> t0 : register(t0);\n"
		"[numthreads(1,1,1)] void main() { float x = t0[0]; }\n", "main", "cs_5_0");

	D3D12_INPUT_ELEMENT_DESC elems[2]{};
	elems[0] = { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	elems[1] = { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
	gpd.pRootSignature = gfxRs.Get();
	gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gpd.InputLayout = { elems, 2 };
	gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpd.SampleMask = UINT_MAX;
	gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpd.NumRenderTargets = 1;
	gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoGfx;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&psoGfx)), "H7-17 gfx PSO");
	DX12PsoShaderInfo infoGfx{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGfx.Get()), &infoGfx) && infoGfx.ps, "H7-17 gfx ps hash");

	D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{ csRs.Get(), { csBlob->GetBufferPointer(), csBlob->GetBufferSize() } };
	ComPtr<ID3D12PipelineState> psoCs;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&psoCs)), "H7-17 cs PSO");
	DX12PsoShaderInfo infoCs{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoCs.Get()), &infoCs) && infoCs.cs, "H7-17 cs hash");

	// Game buffers: full-screen triangle VB (stride 28) + game SRV buffer (16B float).
	const float verts[21] = {
		-1.0f, -1.0f, 0.0f,  1, 0, 0, 1,
		 3.0f, -1.0f, 0.0f,  1, 0, 0, 1,
		-1.0f,  3.0f, 0.0f,  1, 0, 0, 1,
	};
	auto vbBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(verts), verts);
	const float srvData[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
	auto srvBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(srvData), srvData);

	D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)), "H7-17 srv heap");
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Buffer = { 0, 4, 0, D3D12_BUFFER_SRV_FLAG_NONE };
	ctx.wrappedDevice->CreateShaderResourceView(srvBuf.Get(), &srvDesc, srvHeap->GetCPUDescriptorHandleForHeapStart());

	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-17 rtv heap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $dup_flag = 1\n"
			<< "global $vb_mf = 0\n"
			<< "global $vb_ss = 0\n"
			<< "global $pst0_mf = 0\n"
			<< "global $pst0_ss = 0\n"
			<< "global $cst0_mf = 0\n"
			<< "global $cst0_ss = 0\n"
			<< "global $cs_pst0_flt = 99\n"
			<< "global $cs_pst0_cand = 99\n"
			<< "global $gfx_unbound_flt = 99\n"
			<< "global $dup_a = 0\n"
			<< "global $dup_b = 0\n"
			<< "global $eo_post = 0\n"
			<< "global $eo_pre = 0\n"
			<< "global $run_pre_layout = 0\n"
			<< "[ShaderOverrideGfxA]\n"
			<< "hash = " << HexHash64(infoGfx.ps) << "\n"
			<< "allow_duplicate_hash = $dup_flag\n"
			<< "disable_scissor = 1 && $dup_flag\n"
			<< "$dup_a = 1\n"
			<< "$vb_mf = vb0->getmatchformat\n"
			<< "$vb_ss = vb0->sourcestride\n"
			<< "$pst0_mf = ps-t0->originalformat\n"
			<< "$pst0_ss = ps-t0->sourcestride\n"
			<< "$gfx_unbound_flt = ps-t5\n"
			<< "if $run_pre_layout\n"
			<< "  vb0->ElementOffset(COLOR, 0) = 16\n"
			<< "  $eo_pre = vb0->ElementOffset(COLOR, 0)\n"
			<< "endif\n"
			<< "post vb0->ElementOffset(COLOR, 0) = 20\n"
			<< "post $eo_post = vb0->ElementOffset(COLOR, 0)\n"
			<< "[ShaderOverrideGfxB]\n"
			<< "hash = " << HexHash64(infoGfx.ps) << "\n"
			<< "allow_duplicate_hash = 1 + 1\n"
			<< "$dup_b = 2\n"
			<< "[ShaderOverrideCs]\n"
			<< "hash = " << HexHash64(infoCs.cs) << "\n"
			<< "$cst0_mf = cs-t0->getmatchformat\n"
			<< "$cst0_ss = cs-t0->sourcestride\n"
			<< "$cs_pst0_flt = ps-t0\n"
			<< "$cs_pst0_cand = ps-t0->tocandidate\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	bool hasWarnings = false;
	bool hasErrors = false;
	std::wstring status;
	H7Require(DX12ModRuntimeLoad(iniPath.c_str(), &status, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
		"H7-17 load ini");
	H7Require(!hasWarnings && !hasErrors, "H7-17 static expressions in allow_duplicate_hash and disable_scissor produced no warnings");
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();

	auto getG = [](const wchar_t *n) { return MigotoCommandVmUtils::LookupVariable({}, n); };
	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
	const D3D12_VERTEX_BUFFER_VIEW vbv{ vbBuf->GetGPUVirtualAddress(), sizeof(verts), 28 };
	const D3D12_VIEWPORT vp{ 0, 0, 16, 16, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 4, 4 };
	const float clearBlack[4] = { 0, 0, 0, 1 };

	// Pass 1: Graphics draw (tests BufferViewProperty, static allow_duplicate_hash, static disable_scissor, post vb0->ElementOffset guard)
	//         + Compute dispatch (tests cs-t0->getmatchformat/sourcestride and cross-stage ps-t0 filter returning -0.0f).
	ctx.Reset();
	ctx.list->ClearRenderTargetView(rtvH, clearBlack, 0, nullptr);
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoGfx.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);

	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetComputeRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoCs.Get());
	ctx.list->Dispatch(1, 1, 1);
	ctx.ExecuteAndWait();

	// 1. BufferViewProperty -> UNKNOWN (-1.0) on non-custom buffers (vb0, ps-t0, cs-t0).
	H7Require(getG(L"$vb_mf") == -1.0 && getG(L"$vb_ss") == -1.0,
		"H7-17 vb0->getmatchformat and vb0->sourcestride return UNKNOWN (-1)");
	H7Require(getG(L"$pst0_mf") == -1.0 && getG(L"$pst0_ss") == -1.0,
		"H7-17 ps-t0 buffer ->originalformat and ->sourcestride return UNKNOWN (-1)");
	H7Require(getG(L"$cst0_mf") == -1.0 && getG(L"$cst0_ss") == -1.0,
		"H7-17 cs-t0 buffer ->getmatchformat and ->sourcestride return UNKNOWN (-1)");

	// 2. Cross-stage & unbound texture filters return -0.0f (not NaN); ->tocandidate returns +0.0f.
	const float csPst0Flt = static_cast<float>(getG(L"$cs_pst0_flt"));
	const float csPst0Cand = static_cast<float>(getG(L"$cs_pst0_cand"));
	const float gfxUnboundFlt = static_cast<float>(getG(L"$gfx_unbound_flt"));
	H7Require(!std::isnan(csPst0Flt) && csPst0Flt == 0.0f && std::signbit(csPst0Flt),
		"H7-17 cross-stage ps-t0 filter in CS returns -0.0f instead of NaN");
	H7Require(!std::isnan(csPst0Cand) && csPst0Cand == 0.0f && !std::signbit(csPst0Cand),
		"H7-17 cross-stage ps-t0->tocandidate in CS returns +0.0f");
	H7Require(!std::isnan(gfxUnboundFlt) && gfxUnboundFlt == 0.0f && std::signbit(gfxUnboundFlt),
		"H7-17 unbound ps-t5 filter in GFX returns -0.0f");

	// 3. Static allow_duplicate_hash merged both overrides & static disable_scissor painted outside {0,0,4,4} at (12,12).
	H7Require(getG(L"$dup_a") == 1.0 && getG(L"$dup_b") == 2.0,
		"H7-17 static expression allow_duplicate_hash merged both ShaderOverrides");
	{
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 4096);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> pxOut{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 4096 }, empty{ 0, 0 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-17 map rb");
		std::memcpy(pxOut.data(), static_cast<const uint8_t *>(p) + 12u * 256u + 12u * 4u, 4);
		rb->Unmap(0, &empty);
		H7Require(pxOut[0] == 255 && pxOut[1] == 0 && pxOut[2] == 0,
			"H7-17 static expression disable_scissor = 1 && $dup_flag disabled scissor clipping at (12,12)");
	}

	// 4. post vb0->ElementOffset(COLOR, 0) = 20 ignored in post pass (stays 12), while pre-phase works (16).
	H7Require(getG(L"$eo_post") == 12.0,
		"H7-17 post vb0->ElementOffset did not mutate input layout in post pass");
	MigotoCommandVmUtils::SetGlobal(L"$run_pre_layout", 1.0);
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoGfx.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	H7Require(getG(L"$eo_pre") == 16.0, "H7-17 pre-phase vb0->ElementOffset(COLOR, 0) = 16 still applies");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-17 WARP expression/property edge parity test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-17-expression-property-edge-parity\n");
}

void TestH718FuzzyBufferIaAndMatchCsParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_18_fuzzy_ia";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Graphics PSO consuming VB0 (float4 POSITION) + IB (R16_UINT).
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> rsBlob, errBlob;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob), "H7-18 RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H7-18 create RS");

	auto vsBlob = CompileH7Shader(
		"struct VSIn { float4 pos : POSITION; };\n"
		"float4 main(VSIn i) : SV_Position { return i.pos; }\n", "main", "vs_5_0");
	auto psBlob = CompileH7Shader(
		"float4 main() : SV_Target { return float4(0.2, 0.8, 0.4, 1.0); }\n", "main", "ps_5_0");

	D3D12_INPUT_ELEMENT_DESC elem = { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
	gpd.pRootSignature = gfxRs.Get();
	gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gpd.InputLayout = { &elem, 1 };
	gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpd.SampleMask = UINT_MAX;
	gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpd.NumRenderTargets = 1;
	gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoGfx;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&psoGfx)), "H7-18 PSO");
	DX12PsoShaderInfo infoGfx{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGfx.Get()), &infoGfx) && infoGfx.ps, "H7-18 ps hash");

	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-18 rtv heap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	// Matching IA buffers: vb48 (48 bytes = 3 float4 verts), ib12 (12 bytes = 6 uint16 indices).
	// Control non-matching IA buffers: vb64 (64 bytes), ib16 (16 bytes).
	const float verts3[12] = { -1,-1,0,1,  3,-1,0,1,  -1,3,0,1 };
	const float verts4[16] = { -1,-1,0,1,  3,-1,0,1,  -1,3,0,1,  0,0,0,1 };
	const uint16_t idx6[6] = { 0, 1, 2, 0, 1, 2 };
	const uint16_t idx8[8] = { 0, 1, 2, 0, 1, 2, 0, 1 };
	auto vb48 = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(verts3), verts3);
	auto vb64 = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(verts4), verts4);
	auto ib12 = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(idx6), idx6);
	auto ib16 = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(idx8), idx8);

	const D3D12_VIEWPORT vp{ 0, 0, 8, 8, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 8, 8 };
	auto getG = [](const wchar_t *n) { return MigotoCommandVmUtils::LookupVariable({}, n); };

	// Part 1: Pure fuzzy-buffer TextureOverrides (ZERO exact-hash overrides!) on a direct-checks-only ShaderOverride
	//         (exercises IaStateNegCache, IaSnapshotDefinitelyAbsent, HasAnyPotentialDirectIa, HasAnyDirectIa,
	//          FilterIaHashTargetPlanForDrawCounts, and gIndexedDrawCandidates) + match_cs gating!
	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $ib_hits = 0\n"
			<< "global $vb_hits = 0\n"
			<< "global $cs_gated_hits = 0\n"
			<< "[ShaderOverrideDirectIa]\n"
			<< "hash = " << HexHash64(infoGfx.ps) << "\n"
			<< "checktextureoverride = ib\n"
			<< "checktextureoverride = vb0\n"
			<< "[TextureOverrideFuzzyIb]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = dynamic\n"
			<< "match_byte_width = 12\n"
			<< "match_bind_flags = +index_buffer\n"
			<< "$ib_hits = $ib_hits + 1\n"
			<< "[TextureOverrideFuzzyVb]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = dynamic\n"
			<< "match_byte_width = 48\n"
			<< "match_bind_flags = +vertex_buffer\n"
			<< "$vb_hits = $vb_hits + 1\n"
			<< "[TextureOverrideFuzzyVbUnmatchedCs]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = dynamic\n"
			<< "match_byte_width = 48\n"
			<< "match_cs = 123456789abcdef0\n"
			<< "$cs_gated_hits = $cs_gated_hits + 1\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-18 load pure fuzzy IA ini");
	DX12HotPathState::Update();

	const D3D12_VERTEX_BUFFER_VIEW vbv48{ vb48->GetGPUVirtualAddress(), sizeof(verts3), 16 };
	const D3D12_VERTEX_BUFFER_VIEW vbv64{ vb64->GetGPUVirtualAddress(), sizeof(verts4), 16 };
	const D3D12_INDEX_BUFFER_VIEW ibv12{ ib12->GetGPUVirtualAddress(), sizeof(idx6), DXGI_FORMAT_R16_UINT };
	const D3D12_INDEX_BUFFER_VIEW ibv16{ ib16->GetGPUVirtualAddress(), sizeof(idx8), DXGI_FORMAT_R16_UINT };

	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(psoGfx.Get());
	// Draw 1: matching vb48 + ib12 -> hits both fuzzy IB and fuzzy VB, NOT unmatched match_cs!
	ctx.list->IASetVertexBuffers(0, 1, &vbv48);
	ctx.list->IASetIndexBuffer(&ibv12);
	ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
	// Draw 2: non-matching vb64 + ib16 -> hits neither!
	ctx.list->IASetVertexBuffers(0, 1, &vbv64);
	ctx.list->IASetIndexBuffer(&ibv16);
	ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
	ctx.ExecuteAndWait();

	H7Require(getG(L"$ib_hits") == 1.0, "H7-18 direct checktextureoverride=ib matched pure fuzzy buffer rule once");
	H7Require(getG(L"$vb_hits") == 1.0, "H7-18 direct checktextureoverride=vb0 matched pure fuzzy buffer rule once");
	H7Require(getG(L"$cs_gated_hits") == 0.0, "H7-18 fuzzy VB TextureOverride with inactive match_cs did not match");

	// Part 2: draw_has_override gate on vb0 respects match_cs on fuzzy buffer TextureOverride.
	{
		std::ostringstream ini;
		ini << "[Rendering]\n"
			<< "draw_has_override_slots = vb0\n"
			<< "[Constants]\n"
			<< "global $gate_saw = -1\n"
			<< "[ShaderOverrideGate]\n"
			<< "hash = " << HexHash64(infoGfx.ps) << "\n"
			<< "$gate_saw = draw_has_override\n"
			<< "[TextureOverrideFuzzyOnlyUnmatchedCs]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = dynamic\n"
			<< "match_byte_width = 48\n"
			<< "match_cs = 123456789abcdef0\n"
			<< "handling = skip\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-18 load draw_has_override match_cs ini");
	DX12HotPathState::Update();

	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(psoGfx.Get());
	ctx.list->IASetVertexBuffers(0, 1, &vbv48);
	ctx.list->IASetIndexBuffer(&ibv12);
	ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
	ctx.ExecuteAndWait();

	H7Require(getG(L"$gate_saw") == 0.0, "H7-18 draw_has_override rejected fuzzy IA rule with inactive match_cs");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-18 WARP fuzzy IA & match_cs test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-18-fuzzy-buffer-ia-and-matchcs\n");
}

void TestH720DenyCpuReadExpandRegionParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_20_behavior_f10";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const auto iniPath = dir / L"d3dx.ini";
	const std::string iterDenyIni =
		"[TextureOverrideIterDeny]\n"
		"match_usage = staging\n"
		"match_cpu_access_flags = +read\n"
		"match_byte_width = 96\n"
		"iteration = 2\n"
		"deny_cpu_read = 1\n"
		"[TextureOverrideExpand1D]\n"
		"match_type = Texture1D\n"
		"match_width = 8\n"
		"expand_region_copy = 1\n"
		"[TextureOverrideExpand3D]\n"
		"match_type = Texture3D\n"
		"match_width = 8\n"
		"match_height = 2\n"
		"match_depth = 2\n"
		"expand_region_copy = 1\n";

	WriteH7TextFile(iniPath, iterDenyIni);
	LoadH7Ini(iniPath, "H7-20 load initial behavior ini");
	DX12HotPathState::Update();

	// Part 1: iteration = 1 deny_cpu_read survives F10 reload and responds to disable/re-enable reloads.
	D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = 96;
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	ComPtr<ID3D12Resource> rb0, rb1;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb0)), "H7-20 create rb0 (iter 0)");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb1)), "H7-20 create rb1 (iter 1)");

	auto checkMapAllowed = [](ID3D12Resource *res) {
		void *p = nullptr;
		const HRESULT hr = res->Map(0, nullptr, &p);
		if (SUCCEEDED(hr)) {
			D3D12_RANGE empty{ 0, 0 };
			res->Unmap(0, &empty);
			return p != nullptr;
		}
		return false;
	};
	auto checkMapDenied = [](ID3D12Resource *res) {
		void *p = reinterpret_cast<void *>(0x1);
		const HRESULT hr = res->Map(0, nullptr, &p);
		return hr == E_ACCESSDENIED && p == nullptr;
	};

	H7Require(checkMapAllowed(rb0.Get()), "H7-20 iter 0 buffer Map allowed before reload");
	H7Require(checkMapDenied(rb1.Get()), "H7-20 iter 1 buffer Map denied before reload");

	// F10 reload #1 (same INI): creation-time iteration=1 deny_cpu_read MUST persist!
	LoadH7Ini(iniPath, "H7-20 F10 reload #1 (same ini)");
	H7Require(checkMapAllowed(rb0.Get()), "H7-20 iter 0 buffer Map still allowed after F10 reload");
	H7Require(checkMapDenied(rb1.Get()), "H7-20 iter 1 buffer Map STILL denied after F10 reload");

	// F10 reload #2 (empty INI): deny_cpu_read disabled -> rb1 allowed!
	ReloadEmptyH7Ini(dir);
	H7Require(checkMapAllowed(rb1.Get()), "H7-20 iter 1 buffer Map allowed when F10 reload removes override");

	// F10 reload #3 (restore INI): creation-time iteration=1 metadata re-activates denial on rb1!
	LoadH7Ini(iniPath, "H7-20 F10 reload #3 (restore ini)");
	H7Require(checkMapAllowed(rb0.Get()), "H7-20 iter 0 buffer Map still allowed after restore reload");
	H7Require(checkMapDenied(rb1.Get()), "H7-20 iter 1 buffer Map denied again after restore reload");

	// Part 2: 1D and 3D texture expand_region_copy = 1 verified via real GPU CopyTextureRegion + readback.
	D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC t1Desc{};
	t1Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
	t1Desc.Width = 8;
	t1Desc.Height = 1;
	t1Desc.DepthOrArraySize = 1;
	t1Desc.MipLevels = 1;
	t1Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	t1Desc.SampleDesc.Count = 1;
	t1Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	ComPtr<ID3D12Resource> src1D, dst1D;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &t1Desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&src1D)), "H7-20 create src1D");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &t1Desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dst1D)), "H7-20 create dst1D");

	D3D12_RESOURCE_DESC t3Desc{};
	t3Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	t3Desc.Width = 8;
	t3Desc.Height = 2;
	t3Desc.DepthOrArraySize = 2;
	t3Desc.MipLevels = 1;
	t3Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	t3Desc.SampleDesc.Count = 1;
	t3Desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	ComPtr<ID3D12Resource> src3D, dst3D;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &t3Desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&src3D)), "H7-20 create src3D");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &t3Desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dst3D)), "H7-20 create dst3D");

	// Prepare upload data: rowPitch = 256, 4 rows (2 height * 2 depth) = 1024 bytes.
	// Texel x=0 is red (255,0,0,255), x=7 is blue (0,0,255,255), middle x=2..4 is green (0,255,0,255).
	std::vector<uint8_t> srcData(1024, 0);
	std::vector<uint8_t> zeroData(1024, 0);
	for (UINT row = 0; row < 4; ++row) {
		uint8_t *r = srcData.data() + row * 256u;
		r[0] = 255; r[3] = 255; // x=0 red
		for (UINT x = 2; x < 5; ++x) { r[x * 4 + 1] = 255; r[x * 4 + 3] = 255; } // x=2..4 green
		r[7 * 4 + 2] = 255; r[7 * 4 + 3] = 255; // x=7 blue
	}
	auto upSrc = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), srcData.size(), srcData.data());
	auto upZero = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), zeroData.size(), zeroData.data());
	auto rb1D = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 256);
	auto rb3D = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);

	ctx.Reset();
	// Initialize src1D, dst1D, src3D, dst3D.
	{
		D3D12_TEXTURE_COPY_LOCATION d{ src1D.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION s{ upSrc.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		s.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 1, 1, 256 };
		ctx.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
		d.pResource = dst1D.Get();
		s.pResource = upZero.Get();
		ctx.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);

		d.pResource = src3D.Get();
		s.pResource = upSrc.Get();
		s.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 2, 2, 256 };
		ctx.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
		d.pResource = dst3D.Get();
		s.pResource = upZero.Get();
		ctx.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
	}
	D3D12_RESOURCE_BARRIER bSrc[2]{};
	bSrc[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	bSrc[0].Transition = { src1D.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
	bSrc[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	bSrc[1].Transition = { src3D.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
	ctx.list->ResourceBarrier(2, bSrc);

	// Partial copies [2..5) into DstX=2 -> expand_region_copy=1 expands to [0..8) at DstX=0!
	{
		D3D12_BOX box1D{ 2, 0, 0, 5, 1, 1 };
		D3D12_TEXTURE_COPY_LOCATION d{ dst1D.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION s{ src1D.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		ctx.list->CopyTextureRegion(&d, 2, 0, 0, &s, &box1D);

		D3D12_BOX box3D{ 2, 0, 0, 5, 2, 2 };
		d.pResource = dst3D.Get();
		s.pResource = src3D.Get();
		ctx.list->CopyTextureRegion(&d, 2, 0, 0, &s, &box3D);
	}
	D3D12_RESOURCE_BARRIER bDst[2]{};
	bDst[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	bDst[0].Transition = { dst1D.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
	bDst[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	bDst[1].Transition = { dst3D.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
	ctx.list->ResourceBarrier(2, bDst);

	// Copy to readback buffers.
	{
		D3D12_TEXTURE_COPY_LOCATION s{ dst1D.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION d{ rb1D.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		d.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 1, 1, 256 };
		ctx.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);

		s.pResource = dst3D.Get();
		d.pResource = rb3D.Get();
		d.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 2, 2, 256 };
		ctx.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
	}
	ctx.ExecuteAndWait();

	{
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 256 }, empty{ 0, 0 };
		H7CheckHr(rb1D->Map(0, &rng, &p), "H7-20 map rb1D");
		const auto *b = static_cast<const uint8_t *>(p);
		H7Require(b[0] == 255 && b[1] == 0 && b[2] == 0, "H7-20 Texture1D expand_region_copy copied x=0 (red)");
		H7Require(b[7 * 4] == 0 && b[7 * 4 + 1] == 0 && b[7 * 4 + 2] == 255, "H7-20 Texture1D expand_region_copy copied x=7 (blue)");
		rb1D->Unmap(0, &empty);
	}
	{
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 }, empty{ 0, 0 };
		H7CheckHr(rb3D->Map(0, &rng, &p), "H7-20 map rb3D");
		const auto *slice1Row1 = static_cast<const uint8_t *>(p) + 3u * 256u; // z=1, y=1
		H7Require(slice1Row1[0] == 255 && slice1Row1[1] == 0 && slice1Row1[2] == 0,
			"H7-20 Texture3D expand_region_copy copied x=0 (red) on slice z=1, y=1");
		H7Require(slice1Row1[7 * 4] == 0 && slice1Row1[7 * 4 + 1] == 0 && slice1Row1[7 * 4 + 2] == 255,
			"H7-20 Texture3D expand_region_copy copied x=7 (blue) on slice z=1, y=1");
		rb3D->Unmap(0, &empty);
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-20 WARP deny_cpu_read F10 & 1D/3D expand_region_copy had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-20-deny-cpu-read-expand-region-f10-and-1d3d\n");
}

void TestH725PoolCheckTextureOverrideParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_25_pool_cto";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Simple graphics PSO to trigger ShaderOverride.
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, errBlob;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob), "H7-25 RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H7-25 create RS");

	auto vsBlob = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id << 1) & 2, id & 2);\n"
		"  return float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
		"}\n", "main", "vs_5_0");
	auto psBlob = CompileH7Shader("float4 main() : SV_Target { return float4(1,0,0,1); }\n", "main", "ps_5_0");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
	gpd.pRootSignature = gfxRs.Get();
	gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpd.SampleMask = UINT_MAX;
	gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpd.NumRenderTargets = 1;
	gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoGfx;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&psoGfx)), "H7-25 PSO");
	DX12PsoShaderInfo infoGfx{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGfx.Get()), &infoGfx) && infoGfx.ps, "H7-25 ps hash");

	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-25 rtv heap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	// Write a small 4x4 RGBA8 DDS file for the FileTexturePool slot (tests viewFormat on FileTexturePool).
	{
		const std::array<uint8_t, 4> px = { 255, 128, 64, 255 };
		std::vector<uint8_t> dds(128 + 4 * 4 * 4, 0);
		dds[0] = 'D'; dds[1] = 'D'; dds[2] = 'S'; dds[3] = ' ';
		auto putU32 = [&](size_t off, uint32_t v) { std::memcpy(dds.data() + off, &v, 4); };
		putU32(4, 124);         // dwSize
		putU32(8, 0x1007);      // DDSD_CAPS | HEIGHT | WIDTH | PIXELFORMAT
		putU32(12, 4);          // height
		putU32(16, 4);          // width
		putU32(28, 1);          // mipCount
		putU32(76, 32);         // pf.dwSize
		putU32(80, 0x41);       // DDPF_RGB | DDPF_ALPHAPIXELS
		putU32(88, 32);         // RGBBitCount
		putU32(92, 0x000000FF); // R mask
		putU32(96, 0x0000FF00); // G mask
		putU32(100, 0x00FF0000);// B mask
		putU32(104, 0xFF000000);// A mask
		putU32(108, 0x1000);    // DDSCAPS_TEXTURE
		for (size_t i = 0; i < 16; ++i)
			std::memcpy(dds.data() + 128 + i * 4, px.data(), 4);
		std::ofstream ofs(dir / L"tex0.dds", std::ios::binary);
		ofs.write(reinterpret_cast<const char *>(dds.data()), static_cast<std::streamsize>(dds.size()));
	}

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $buf16_hits = 0\n"
			<< "global $buf32_hits = 0\n"
			<< "global $tex_hits = 0\n"
			<< "global $tex_fmt = 0\n"
			<< "global $seq = 0\n"
			<< "global $seq_pre = 0\n"
			<< "global $seq_after_range_post = 0\n"
			<< "global $seq_post = 0\n"
			<< "global $la_out = 0\n"
			<< "global $lb_out = 0\n"
			<< "[ResourceBuf16]\n"
			<< "type = Buffer\n"
			<< "format = R32_FLOAT\n"
			<< "data = R32_FLOAT 1 2 3 4\n"
			<< "[ResourceBuf32]\n"
			<< "type = Buffer\n"
			<< "format = R32_FLOAT\n"
			<< "data = R32_FLOAT 1 2 3 4 5 6 7 8\n"
			<< "[PoolBuf]\n"
			<< "pool_index_type = ring\n"
			<< "pool_size = 2\n"
			<< "type = Buffer\n"
			<< "format = R32_FLOAT\n"
			<< "[PoolTex]\n"
			<< "type = Texture2D\n"
			<< "pool_index_type = ring\n"
			<< "pool_size = 1\n"
			<< "filename = tex0.dds\n"
			<< "[TextureOverridePoolBuf16A]\n"
			<< "match_type = Buffer\n"
			<< "match_byte_width = 16\n"
			<< "match_priority = 1\n"
			<< "local $la = 10\n"
			<< "$buf16_hits = $buf16_hits + 1\n"
			<< "$seq = $seq * 10 + 1\n"
			<< "post $seq = $seq * 10 + 3\n"
			<< "post $la_out = $la\n"
			<< "[TextureOverridePoolBuf16B]\n"
			<< "match_type = Buffer\n"
			<< "match_byte_width = 16\n"
			<< "match_priority = 2\n"
			<< "local $lb = 20\n"
			<< "$seq = $seq * 10 + 2\n"
			<< "post $seq = $seq * 10 + 4\n"
			<< "post $lb_out = $lb\n"
			<< "[TextureOverridePoolBuf32]\n"
			<< "match_type = Buffer\n"
			<< "match_byte_width = 32\n"
			<< "$buf32_hits = $buf32_hits + 1\n"
			<< "[TextureOverridePoolTex4x4]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 4\n"
			<< "match_height = 4\n"
			<< "match_format = R8G8B8A8_UNORM\n"
			<< "$tex_hits = $tex_hits + 1\n"
			<< "$tex_fmt = this->format\n"
			<< "[ShaderOverridePoolCto]\n"
			<< "hash = " << HexHash64(infoGfx.ps) << "\n"
			<< "PoolBuf[0] = ref ResourceBuf16\n"
			<< "PoolBuf[1] = ref ResourceBuf32\n"
			<< "checktextureoverride = PoolBuf[0:1]\n"
			<< "$seq_pre = $seq\n"
			<< "checktextureoverride = PoolTex[0]\n"
			<< "post $seq_after_range_post = $seq\n"
			<< "post $seq = 0\n"
			<< "post checktextureoverride = PoolBuf[0]\n"
			<< "post $seq_post = $seq\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-25 load pool cto ini");
	DX12HotPathState::Update();

	const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 4, 4 };
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(psoGfx.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	auto getG = [](const wchar_t *n) { return MigotoCommandVmUtils::LookupVariable({}, n); };
	// Pre checktextureoverride = PoolBuf[0:1] matched Buf16 (1x) + Buf32 (1x) and queued post;
	// Post checktextureoverride = PoolBuf[0] matched Buf16A & Buf16B with all-pre-then-all-post (1,2 -> 3,4)!
	H7Require(getG(L"$buf16_hits") == 2.0, "H7-25 PoolBuf[0] and PoolBuf[0:1] both matched 16B buffer pool element");
	H7Require(getG(L"$buf32_hits") == 1.0, "H7-25 PoolBuf[0:1] matched 32B buffer pool element at slot 1");
	H7Require(getG(L"$tex_hits") == 1.0 && getG(L"$tex_fmt") == static_cast<double>(DXGI_FORMAT_R8G8B8A8_UNORM),
		"H7-25 FileTexturePool checktextureoverride passed viewFormat R8G8B8A8_UNORM");
	// Pre PoolBuf[0:1] runs pre A(1), pre B(2) => $seq_pre == 12.
	// Post pass of PoolBuf[0:1] runs post A(3), post B(4) => $seq_after_range_post == 1234.
	// Explicit post checktextureoverride = PoolBuf[0] (after post $seq = 0) runs all-pre then all-post (1,2,3,4) => $seq_post == 1234.
	H7Require(getG(L"$seq_pre") == 12.0,
		"H7-25 pre checktextureoverride = PoolBuf[0:1] ran pre A then pre B (12)");
	H7Require(getG(L"$seq_after_range_post") == 1234.0,
		"H7-25 post pass of checktextureoverride = PoolBuf[0:1] ran post A then post B (1234)");
	H7Require(getG(L"$seq_post") == 1234.0 && getG(L"$seq") == 1234.0,
		"H7-25 explicit post checktextureoverride on pool ran all-pre then all-post (1234, not 1324)");
	H7Require(getG(L"$la_out") == 10.0 && getG(L"$lb_out") == 20.0,
		"H7-25 explicit post checktextureoverride on pool preserved per-match locals from pre to post");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-25 WARP pool checktextureoverride test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-25-pool-checktextureoverride\n");
}

void TestH726UavBytesAndTieBreakerParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);

	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_26_uav_tie";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Compute root signature with root UAV at slot 0 (u0) AND descriptor table UAV at slot 1 (u1).
	D3D12_DESCRIPTOR_RANGE uavRange{};
	uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	uavRange.NumDescriptors = 1;
	uavRange.BaseShaderRegister = 1;
	uavRange.OffsetInDescriptorsFromTableStart = 0;

	D3D12_ROOT_PARAMETER csParams[2]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	csParams[0].Descriptor.ShaderRegister = 0;
	csParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[1].DescriptorTable.NumDescriptorRanges = 1;
	csParams[1].DescriptorTable.pDescriptorRanges = &uavRange;
	csParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 2, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> csRsBlob, csRsErr;
	H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &csRsErr), "H7-26 serialize cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "H7-26 create cs RS");

	auto csBlob = CompileH7Shader(
		"RWByteAddressBuffer u0 : register(u0);\n"
		"RWByteAddressBuffer u1 : register(u1);\n"
		"[numthreads(1,1,1)] void main() { u0.Store(0, u0.Load(0)); u1.Store(0, u1.Load(0)); }\n",
		"main", "cs_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
	cpd.pRootSignature = csRs.Get();
	cpd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso)), "H7-26 create cs PSO");
	DX12PsoShaderInfo csInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get()), &csInfo) && csInfo.cs, "H7-26 cs hash");

	// Graphics PSO with SRV t0 + IB for case-insensitive tie-breaker verification across descriptor & IA paths.
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER gfxParam{};
	gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParam.DescriptorTable.NumDescriptorRanges = 1;
	gfxParam.DescriptorTable.pDescriptorRanges = &srvRange;
	gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 1, &gfxParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> gfxRsBlob, gfxRsErr;
	H7CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &gfxRsErr), "H7-26 serialize gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H7-26 create gfx RS");

	auto vsBlob = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id << 1) & 2, id & 2);\n"
		"  return float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
		"}\n", "main", "vs_5_0");
	auto psBlob = CompileH7Shader(
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)); }\n", "main", "ps_5_0");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
	gpd.pRootSignature = gfxRs.Get();
	gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpd.SampleMask = UINT_MAX;
	gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpd.NumRenderTargets = 1;
	gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> gfxPso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&gfxPso)), "H7-26 create gfx PSO");
	DX12PsoShaderInfo gfxInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(gfxPso.Get()), &gfxInfo) && gfxInfo.ps, "H7-26 ps hash");

	// Enable buffer content tracking before creating/uploading uavBuf1 & uavBuf2 so real Map/Unmap+CopyBufferRegion hashes are captured.
	const auto bootIni = dir / L"boot.ini";
	WriteH7TextFile(bootIni, "[Hunting]\nhunting = 1\n");
	LoadH7Ini(bootIni, "H7-26 bootstrap hunting ini for content hashing");

	// Create two distinct UAV buffers on DEFAULT heap (64B for root UAV u0, 128B for 32B-view table UAV u1).
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC uavBufDesc1{};
	uavBufDesc1.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	uavBufDesc1.Width = 64;
	uavBufDesc1.Height = 1;
	uavBufDesc1.DepthOrArraySize = 1;
	uavBufDesc1.MipLevels = 1;
	uavBufDesc1.Format = DXGI_FORMAT_UNKNOWN;
	uavBufDesc1.SampleDesc.Count = 1;
	uavBufDesc1.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	uavBufDesc1.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_RESOURCE_DESC uavBufDesc2 = uavBufDesc1;
	uavBufDesc2.Width = 128;
	ComPtr<ID3D12Resource> uavBuf1, uavBuf2;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc1,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavBuf1)), "H7-26 create uavBuf1");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc2,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavBuf2)), "H7-26 create uavBuf2");

	// Compute the exact hashes matching DX12TextureOverrideMatching for uavBuf1 (64B root UAV) and uavBuf2 (32B view on 128B buffer).
	const D3D12_GPU_VIRTUAL_ADDRESS uavVa1 = uavBuf1->GetGPUVirtualAddress();
	DX12BufferResourceSummary uavSummary1{};
	H7Require(DX12ResolveBufferResourceByGpuVa(uavVa1, 1, &uavSummary1), "H7-26 resolve uavBuf1 VA");
	const uint32_t uavHash64 = DX12HashBufferResourceView(&uavSummary1, uavVa1, 64);

	// Create descriptor heap: slot 0 = 32-byte raw UAV on uavBuf2 (for u1), slot 1 = SRV of 4x4 tex (for ps-t0).
	D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> heap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "H7-26 create srv/uav heap");
	const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto cpuH = heap->GetCPUDescriptorHandleForHeapStart();
	auto gpuH = heap->GetGPUDescriptorHandleForHeapStart();

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav32Desc{};
	uav32Desc.Format = DXGI_FORMAT_R32_TYPELESS;
	uav32Desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav32Desc.Buffer.FirstElement = 0;
	uav32Desc.Buffer.NumElements = 8; // 8 * 4 = 32 bytes (on a 128-byte buffer)!
	uav32Desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	ctx.wrappedDevice->CreateUnorderedAccessView(uavBuf2.Get(), nullptr, &uav32Desc, cpuH);

	DX12DescriptorSummary uav32Summary{};
	H7Require(DX12FindDescriptorSummaryByCpuHandle(cpuH.ptr, &uav32Summary), "H7-26 lookup uav32 descriptor");
	const uint32_t uavHash32 = uav32Summary.huntHash ? uav32Summary.huntHash :
		DX12TextureHashUtils::DescriptorHuntHash(ctx.nativeDevice.Get(), uav32Summary);
	H7Require(uavHash64 != 0 && uavHash32 != 0 && uavHash64 != uavHash32, "H7-26 distinct uav buffer hashes nonzero");

	auto srvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	D3D12_CPU_DESCRIPTOR_HANDLE srvCpu{ cpuH.ptr + inc };
	D3D12_GPU_DESCRIPTOR_HANDLE srvGpu{ gpuH.ptr + inc };
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(srvTex.Get(), &srvDesc, srvCpu);

	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-26 rtv heap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	const std::array<uint16_t, 6> ibData{ 0, 1, 2, 0, 1, 2 };
	auto ibBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(ibData), ibData.data());
	D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), sizeof(ibData), DXGI_FORMAT_R16_UINT };

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $root_uav_ok = 0\n"
			<< "global $root_uav_wrong = 0\n"
			<< "global $tbl_uav_ok = 0\n"
			<< "global $tbl_uav_wrong = 0\n"
			<< "global $tbl_uav_filter = 0\n"
			<< "global $tex_tie_filter = 0\n"
			<< "global $ib_tie_filter = 0\n"
			<< "global $tex_tie_seq = 0\n"
			<< "global $ib_tie_seq = 0\n"
			// Exact-hash match_uav_bytes on root UAV (64 bytes):
			<< "[TextureOverrideRootUavWrong]\n"
			<< "hash = " << HexHash32(uavHash64) << "\n"
			<< "match_uav_bytes = 32\n"
			<< "filter_index = 91\n"
			<< "$root_uav_wrong = $root_uav_wrong + 1\n"
			<< "[TextureOverrideRootUavRight]\n"
			<< "hash = " << HexHash32(uavHash64) << "\n"
			<< "match_uav_bytes = 64\n"
			<< "filter_index = 64\n"
			<< "$root_uav_ok = $root_uav_ok + 1\n"
			// Exact-hash match_uav_bytes on 32-byte descriptor UAV (u1 on 128B buffer):
			<< "[TextureOverrideTblUavWrong]\n"
			<< "hash = " << HexHash32(uavHash32) << "\n"
			<< "match_uav_bytes = 128\n"
			<< "filter_index = 99\n"
			<< "$tbl_uav_wrong = $tbl_uav_wrong + 1\n"
			<< "[TextureOverrideTblUavRight]\n"
			<< "hash = " << HexHash32(uavHash32) << "\n"
			<< "match_uav_bytes = 32\n"
			<< "filter_index = 32\n"
			<< "$tbl_uav_ok = $tbl_uav_ok + 1\n"
			// DX11 TextureOverrideLess tie-breaker (std::wstring operator<) on fuzzy Texture2D (same match_priority=0):
			// Code-point order 'Z'(90) < 'a'(97), so _Z runs first and _a runs last and wins filter_index.
			<< "[TextureOverrideTexTie_Z]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 4\n"
			<< "match_height = 4\n"
			<< "match_priority = 0\n"
			<< "filter_index = 11\n"
			<< "$tex_tie_seq = $tex_tie_seq * 10 + 1\n"
			<< "[TextureOverrideTexTie_a]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 4\n"
			<< "match_height = 4\n"
			<< "match_priority = 0\n"
			<< "filter_index = 22\n"
			<< "$tex_tie_seq = $tex_tie_seq * 10 + 2\n"
			// Case-insensitive tie-breaker on fuzzy Buffer IB (same match_priority=0):
			<< "[TextureOverrideIbTie_Z]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = dynamic\n"
			<< "match_byte_width = 12\n"
			<< "match_priority = 0\n"
			<< "filter_index = 33\n"
			<< "$ib_tie_seq = $ib_tie_seq * 10 + 3\n"
			<< "[TextureOverrideIbTie_a]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = dynamic\n"
			<< "match_byte_width = 12\n"
			<< "match_priority = 0\n"
			<< "filter_index = 44\n"
			<< "$ib_tie_seq = $ib_tie_seq * 10 + 4\n"
			<< "[ShaderOverrideCsUav]\n"
			<< "hash = " << HexHash64(csInfo.cs) << "\n"
			<< "checktextureoverride = cs-u0\n"
			<< "checktextureoverride = cs-u1\n"
			<< "$tbl_uav_filter = cs-u1\n"
			<< "[ShaderOverrideGfxTie]\n"
			<< "hash = " << HexHash64(gfxInfo.ps) << "\n"
			<< "checktextureoverride = ps-t0\n"
			<< "checktextureoverride = ib\n"
			<< "$tex_tie_filter = ps-t0\n"
			<< "$ib_tie_filter = ib\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-26 load uav bytes and tie-breaker ini");
	DX12HotPathState::Update();

	ID3D12DescriptorHeap *heaps[] = { heap.Get() };
	const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 4, 4 };
	ctx.Reset();
	ctx.list->SetDescriptorHeaps(1, heaps);
	// Dispatch with root UAV (u0 = 64B) and table UAV (u1 = 32B).
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetPipelineState(csPso.Get());
	ctx.list->SetComputeRootUnorderedAccessView(0, uavVa1);
	ctx.list->SetComputeRootDescriptorTable(1, gpuH);
	ctx.list->Dispatch(1, 1, 1);
	// Graphics draw with 4x4 SRV (t0) and 12B IB for case-insensitive tie-breaker.
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetIndexBuffer(&ibv);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(gfxPso.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu);
	ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
	ctx.ExecuteAndWait();

	auto getG = [](const wchar_t *n) { return MigotoCommandVmUtils::LookupVariable({}, n); };
	H7Require(getG(L"$root_uav_ok") == 1.0 && getG(L"$root_uav_wrong") == 0.0,
		"H7-26 exact-hash match_uav_bytes matched 64B root UAV and rejected 32B rule");
	H7Require(getG(L"$tbl_uav_ok") == 1.0 && getG(L"$tbl_uav_wrong") == 0.0 && getG(L"$tbl_uav_filter") == 32.0,
		"H7-26 exact-hash match_uav_bytes matched 32B descriptor UAV and filter_index=32");
	H7Require(getG(L"$tex_tie_seq") == 12.0 && getG(L"$tex_tie_filter") == 22.0,
		"H7-26 DX11 TextureOverrideLess tie-breaker ordered TexTie_Z before TexTie_a (seq=12, filter=22)");
	H7Require(getG(L"$ib_tie_seq") == 34.0 && getG(L"$ib_tie_filter") == 44.0,
		"H7-26 DX11 TextureOverrideLess tie-breaker ordered IbTie_Z before IbTie_a (seq=34, filter=44)");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-26 WARP uav bytes & tie-breaker test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-26-uav-bytes-and-tiebreaker\n");
}

void TestH727OutputSoCheckTextureOverrideParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_27_output_so_cto";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, errBlob;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob), "H7-27 RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H7-27 create RS");

	auto vsBlob = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id << 1) & 2, id & 2);\n"
		"  return float4(p * 2.0 - 1.0, 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	auto psBlob = CompileH7Shader("float4 main() : SV_Target { return float4(0,1,0,1); }\n", "main", "ps_5_0");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
	gpd.pRootSignature = gfxRs.Get();
	gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpd.SampleMask = UINT_MAX;
	gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpd.NumRenderTargets = 1;
	gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	gpd.DepthStencilState.DepthEnable = TRUE;
	gpd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	gpd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	gpd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoGfx;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&psoGfx)), "H7-27 PSO");
	DX12PsoShaderInfo infoGfx{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGfx.Get()), &infoGfx) && infoGfx.ps, "H7-27 ps hash");

	// Caller 4x4 RT, 4x4 D32_FLOAT DSV, and 48B SO buffer.
	auto callerRt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto callerDsv = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_D32_FLOAT,
		D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-27 rtv heap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(callerRt.Get(), nullptr, rtvH);

	D3D12_DESCRIPTOR_HEAP_DESC dsvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)), "H7-27 dsv heap");
	const auto dsvH = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateDepthStencilView(callerDsv.Get(), nullptr, dsvH);

	// Cache a deterministic texture content hash on callerRt (distinct from its desc hash).
	constexpr uint32_t kCallerRtContentHash = 0x7A5C2701u;
	const D3D12_RESOURCE_DESC callerRtDesc = callerRt->GetDesc();
	DX12CacheTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(callerRt.Get()), kCallerRtContentHash, &callerRtDesc, "h7_27");

	// Caller 48B SO buffer + 8B counter buffer.
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC soDesc{};
	soDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	soDesc.Width = 48;
	soDesc.Height = 1;
	soDesc.DepthOrArraySize = 1;
	soDesc.MipLevels = 1;
	soDesc.Format = DXGI_FORMAT_UNKNOWN;
	soDesc.SampleDesc.Count = 1;
	soDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> callerSo, callerSoCounter;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &soDesc,
		D3D12_RESOURCE_STATE_STREAM_OUT, nullptr, IID_PPV_ARGS(&callerSo)), "H7-27 callerSo");
	soDesc.Width = 8;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &soDesc,
		D3D12_RESOURCE_STATE_STREAM_OUT, nullptr, IID_PPV_ARGS(&callerSoCounter)), "H7-27 callerSoCounter");
	D3D12_STREAM_OUTPUT_BUFFER_VIEW callerSoView{
		callerSo->GetGPUVirtualAddress(), 48, callerSoCounter->GetGPUVirtualAddress()
	};

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $caller_rt_hits = 0\n"
			<< "global $mod_rt_hits = 0\n"
			<< "global $caller_dsv_hits = 0\n"
			<< "global $mod_dsv_hits = 0\n"
			<< "global $caller_so_hits = 0\n"
			<< "global $mod_so_hits = 0\n"
			<< "global $caller_rt_filter = 0\n"
			<< "global $mod_so_filter = 0\n"
			<< "[ResourceModRt]\n"
			<< "type = Texture2D\n"
			<< "width = 8\n"
			<< "height = 8\n"
			<< "format = R8G8B8A8_UNORM\n"
			<< "bind_flags = render_target shader_resource\n"
			<< "[ResourceModDsv]\n"
			<< "type = Texture2D\n"
			<< "width = 8\n"
			<< "height = 8\n"
			<< "format = D32_FLOAT\n"
			<< "bind_flags = depth_stencil\n"
			<< "[ResourceModSo]\n"
			<< "type = Buffer\n"
			<< "stride = 16\n"
			<< "array = 6\n"
			<< "bind_flags = stream_output\n"
			<< "[TextureOverrideCallerRtContent]\n"
			<< "hash = " << HexHash32(kCallerRtContentHash) << "\n"
			<< "filter_index = 41\n"
			<< "$caller_rt_hits = $caller_rt_hits + 1\n"
			<< "[TextureOverrideModRt8x8]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 8\n"
			<< "match_height = 8\n"
			<< "match_bind_flags = +render_target\n"
			<< "$mod_rt_hits = $mod_rt_hits + 1\n"
			<< "[TextureOverrideCallerDsv4x4]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 4\n"
			<< "match_height = 4\n"
			<< "match_bind_flags = +depth_stencil\n"
			<< "$caller_dsv_hits = $caller_dsv_hits + 1\n"
			<< "[TextureOverrideModDsv8x8]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 8\n"
			<< "match_height = 8\n"
			<< "match_bind_flags = +depth_stencil\n"
			<< "$mod_dsv_hits = $mod_dsv_hits + 1\n"
			<< "[TextureOverrideCallerSo48]\n"
			<< "match_type = Buffer\n"
			<< "match_byte_width = 48\n"
			<< "match_bind_flags = +stream_output\n"
			<< "$caller_so_hits = $caller_so_hits + 1\n"
			<< "[TextureOverrideModSo96]\n"
			<< "match_type = Buffer\n"
			<< "match_byte_width = 96\n"
			<< "match_bind_flags = +stream_output\n"
			<< "filter_index = 96\n"
			<< "$mod_so_hits = $mod_so_hits + 1\n"
			<< "[ShaderOverrideOutSo]\n"
			<< "hash = " << HexHash64(infoGfx.ps) << "\n"
			// 1) Caller outputs & SO (before override):
			<< "checktextureoverride = o0\n"
			<< "$caller_rt_filter = o0\n"
			<< "checktextureoverride = oD\n"
			<< "checktextureoverride = so0\n"
			// 2) Override o0, oD, so0 with mod resources and re-check (must honor overrides, not stale cache or caller!):
			<< "o0 = ResourceModRt\n"
			<< "oD = ResourceModDsv\n"
			<< "so0 = ResourceModSo\n"
			<< "checktextureoverride = o0\n"
			<< "checktextureoverride = oD\n"
			<< "checktextureoverride = so0\n"
			<< "$mod_so_filter = so0\n"
			// 3) Null out o0, oD, so0 and re-check (must NOT fall back to caller!):
			<< "o0 = null\n"
			<< "oD = null\n"
			<< "so0 = null\n"
			<< "checktextureoverride = o0\n"
			<< "checktextureoverride = oD\n"
			<< "checktextureoverride = so0\n"
			// Restore caller bindings before actual draw so PSO formats match cleanly.
			<< "o0 = caller\n"
			<< "oD = caller\n"
			<< "so0 = caller\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-27 load output/SO checktextureoverride ini");
	DX12HotPathState::Update();

	const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
	const D3D12_RECT sc{ 0, 0, 4, 4 };
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, &dsvH);
	ctx.list->SOSetTargets(0, 1, &callerSoView);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(psoGfx.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	auto getG = [](const wchar_t *n) { return MigotoCommandVmUtils::LookupVariable({}, n); };
	H7Require(getG(L"$caller_rt_hits") == 1.0 && getG(L"$caller_rt_filter") == 41.0,
		"H7-27 checktextureoverride=o0 and $f=o0 matched caller RT via content hash (not null fallback)");
	H7Require(getG(L"$mod_rt_hits") == 1.0,
		"H7-27 checktextureoverride=o0 honored mod-overridden ResourceModRt (8x8)");
	H7Require(getG(L"$caller_dsv_hits") == 1.0 && getG(L"$mod_dsv_hits") == 1.0,
		"H7-27 checktextureoverride=oD matched caller 4x4 DSV then mod-overridden 8x8 ResourceModDsv");
	H7Require(getG(L"$caller_so_hits") == 1.0 && getG(L"$mod_so_hits") == 1.0 && getG(L"$mod_so_filter") == 96.0,
		"H7-27 checktextureoverride=so0 and $f=so0 matched caller 48B SO then mod-overridden 96B ResourceModSo");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-27 WARP output/SO checktextureoverride test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-27-output-so-checktextureoverride\n");
}

void TestH730MatchTexturesTieAndPoolOptionsParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_30_match_tex";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Root signature with 2 SRVs (t0, t1).
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 2;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER param{};
	param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	param.DescriptorTable.NumDescriptorRanges = 1;
	param.DescriptorTable.pDescriptorRanges = &srvRange;
	param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-30 RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H7-30 create RS");

	auto vsBlob = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id << 1) & 2, id & 2);\n"
		"  return float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
		"}\n", "main", "vs_5_0");
	// Output R = t0.g, G = t1.g, B = t0.r, A = 1 so we observe both tied slots t0 and t1 independently.
	auto psBlob = CompileH7Shader(
		"Texture2D<float4> t0 : register(t0);\n"
		"Texture2D<float4> t1 : register(t1);\n"
		"float4 main() : SV_Target {\n"
		"  float4 a = t0.Load(int3(0,0,0));\n"
		"  float4 b = t1.Load(int3(0,0,0));\n"
		"  return float4(a.g, b.g, a.r, 1.0);\n"
		"}\n", "main", "ps_5_0");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
	gpd.pRootSignature = gfxRs.Get();
	gpd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gpd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpd.SampleMask = UINT_MAX;
	gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpd.NumRenderTargets = 1;
	gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&pso)), "H7-30 PSO");
	DX12PsoShaderInfo psoInfo{};
	H7Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps, "H7-30 ps hash");

	auto writeDds = [](const std::filesystem::path &path, UINT w, UINT h, const std::vector<uint8_t> &rgba) {
		std::vector<uint8_t> dds(128 + rgba.size(), 0);
		dds[0] = 'D'; dds[1] = 'D'; dds[2] = 'S'; dds[3] = ' ';
		auto putU32 = [&](size_t off, uint32_t v) { std::memcpy(dds.data() + off, &v, 4); };
		putU32(4, 124);
		putU32(8, 0x1007);
		putU32(12, h);
		putU32(16, w);
		putU32(28, 1);
		putU32(76, 32);
		putU32(80, 0x41);
		putU32(88, 32);
		putU32(92, 0x000000FF);
		putU32(96, 0x0000FF00);
		putU32(100, 0x00FF0000);
		putU32(104, 0xFF000000);
		putU32(108, 0x1000);
		std::memcpy(dds.data() + 128, rgba.data(), rgba.size());
		std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
		H7Require(ofs.good(), "H7-30 open dds");
		ofs.write(reinterpret_cast<const char *>(dds.data()), static_cast<std::streamsize>(dds.size()));
	};

	// 16x16 horizontal descending grayscale gradient -> exact 0xFFFFFFFFFFFFFFFF dHash on both t0 and t1 (tied dist = 0).
	std::vector<uint8_t> gradPixels(16 * 16 * 4, 0);
	for (UINT y = 0; y < 16; ++y) {
		for (UINT x = 0; x < 16; ++x) {
			const uint8_t v = static_cast<uint8_t>(255u - (x * 255u) / 15u);
			const size_t idx = (y * 16u + x) * 4u;
			gradPixels[idx + 0] = v;
			gradPixels[idx + 1] = v;
			gradPixels[idx + 2] = v;
			gradPixels[idx + 3] = 255u;
		}
	}
	writeDds(dir / L"grad_ref.dds", 16, 16, gradPixels);

	// 2x2 solid green texture for FileTexturePool[0] (smaller than 8x8 RT so set_viewport is observable!).
	std::vector<uint8_t> green2x2(2 * 2 * 4, 0);
	for (size_t i = 0; i < 4; ++i) {
		green2x2[i * 4 + 0] = 0;
		green2x2[i * 4 + 1] = 255;
		green2x2[i * 4 + 2] = 0;
		green2x2[i * 4 + 3] = 255;
	}
	writeDds(dir / L"pool_green_2x2.dds", 2, 2, green2x2);

	// Upload two identical 16x16 gradient textures for t0 and t1.
	auto uploadGrad16 = [&](ID3D12Resource *dstTex) {
		std::vector<uint8_t> pitched(16 * 256, 0);
		for (UINT y = 0; y < 16; ++y)
			std::memcpy(pitched.data() + y * 256u, gradPixels.data() + y * 64u, 64u);
		auto up = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), pitched.size(), pitched.data());
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION dstLoc{ dstTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION srcLoc{ up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, 256 };
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { dstTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
	};
	auto gradTex0 = CreateH7Texture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	auto gradTex1 = CreateH7Texture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	uploadGrad16(gradTex0.Get());
	uploadGrad16(gradTex1.Get());

	D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)), "H7-30 srv heap");
	const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto srvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
	auto srvGpu = srvHeap->GetGPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(gradTex0.Get(), &srvDesc, srvCpu);
	ctx.wrappedDevice->CreateShaderResourceView(gradTex1.Get(), &srvDesc, { srvCpu.ptr + inc });

	// 8x8 render target.
	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-30 rtv heap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

	auto readPixelAt = [&](UINT x, UINT y) {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 8 * 256);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER b2{};
		b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b2.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b2);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 8 * 256 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-30 map rb");
		std::memcpy(px.data(), static_cast<const uint8_t *>(p) + y * 256u + x * 4u, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Rendering]\n"
			<< "dhash_mip_size = 0\n"
			<< "[Constants]\n"
			<< "global $mode = 0\n"
			<< "[ResourceRefGrad]\n"
			<< "filename = grad_ref.dds\n"
			<< "match_dhash = FFFFFFFFFFFFFFFF\n"
			<< "match_confidence = 0.9\n"
			<< "[PoolFile]\n"
			<< "type = Texture2D\n"
			<< "pool_index_type = ring\n"
			<< "pool_size = 1\n"
			<< "filename = pool_green_2x2.dds\n"
			<< "[PoolEmpty]\n"
			<< "type = Texture2D\n"
			<< "pool_index_type = fifo\n"
			<< "pool_size = 2\n"
			<< "[ShaderOverrideMatchTie]\n"
			<< "hash = " << HexHash64(psoInfo.ps) << "\n"
			<< "if $mode == 0\n"
			<< "  ps->MatchTextures(ResourceRefGrad) = set_viewport PoolFile[0]\n"
			<< "else\n"
			<< "  ps->MatchTextures(ResourceRefGrad) = PoolEmpty[99]\n"
			<< "endif\n";
		WriteH7TextFile(iniPath, ini.str());
	}
	LoadH7Ini(iniPath, "H7-30 load match textures ini");
	DX12HotPathState::Update();

	auto runDraw = [&]() {
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		const D3D12_VIEWPORT vp{ 0, 0, 8, 8, 0, 1 };
		const D3D12_RECT sc{ 0, 0, 8, 8 };
		const float black[4] = { 0, 0, 0, 1 };
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvH, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
	};

	// Mode 0: tied slots t0 & t1 both receive FileTexturePool[0] (2x2 green) AND set_viewport shrinks draw to 2x2!
	runDraw();
	{
		const auto inside = readPixelAt(0, 0);
		const auto outside = readPixelAt(6, 6);
		H7Require(inside[0] == 255 && inside[1] == 255 && inside[2] == 0,
			"H7-30 tied t0 and t1 both bound FileTexturePool[0] green texture (output yellow at 0,0)");
		H7Require(outside[0] == 0 && outside[1] == 0 && outside[2] == 0,
			"H7-30 set_viewport forwarded for FileTexturePool left pixel (6,6) outside 2x2 viewport untouched black");
	}

	// Mode 1: missing FIFO pool slot without unless_null clears both tied slots to null (0,0,0,1).
	MigotoCommandVmUtils::SetGlobal(L"$mode", 1.0);
	runDraw();
	{
		const auto px = readPixelAt(0, 0);
		H7Require(px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 255,
			"H7-30 missing pool slot without unless_null cleared both tied slots to null");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-30 WARP MatchTextures tie & pool copy options test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12DHashResetDeviceContext();
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-30-match-textures-tie-and-pool-options\n");
}

void TestH731HashAndTrackingFixesParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_31_hash_track";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. DENY_SHADER_RESOURCE respected in FillD3D11Texture{1D,2D,3D}Desc and Dx11StyleTexture*DescHash.
	{
		D3D12_RESOURCE_DESC d1{};
		d1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		d1.Width = 64;
		d1.Height = 1;
		d1.DepthOrArraySize = 1;
		d1.MipLevels = 1;
		d1.Format = DXGI_FORMAT_D32_FLOAT;
		d1.SampleDesc.Count = 1;
		d1.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		D3D12_RESOURCE_DESC d1Deny = d1;
		d1Deny.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
		D3D11_TEXTURE1D_DESC dx11_1a{}, dx11_1b{};
		H7Require(DX12TextureHashUtils::FillD3D11Texture1DDesc(d1, &dx11_1a) &&
			DX12TextureHashUtils::FillD3D11Texture1DDesc(d1Deny, &dx11_1b), "H7-31 FillD3D11Texture1DDesc");
		H7Require((dx11_1a.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
			(dx11_1b.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 &&
			(dx11_1b.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0,
			"H7-31 1D DENY_SHADER_RESOURCE omitted D3D11_BIND_SHADER_RESOURCE");
		H7Require(DX12TextureHashUtils::Dx11StyleTexture1DDescHash(d1, 0) !=
			DX12TextureHashUtils::Dx11StyleTexture1DDescHash(d1Deny, 0),
			"H7-31 1D DENY_SHADER_RESOURCE changes Dx11StyleTexture1DDescHash");

		D3D12_RESOURCE_DESC d2 = d1;
		d2.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d2.Height = 64;
		D3D12_RESOURCE_DESC d2Deny = d2;
		d2Deny.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
		D3D11_TEXTURE2D_DESC dx11_2a{}, dx11_2b{};
		H7Require(DX12TextureHashUtils::FillD3D11Texture2DDesc(d2, &dx11_2a) &&
			DX12TextureHashUtils::FillD3D11Texture2DDesc(d2Deny, &dx11_2b), "H7-31 FillD3D11Texture2DDesc");
		H7Require((dx11_2a.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
			(dx11_2b.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 &&
			(dx11_2b.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0,
			"H7-31 2D DENY_SHADER_RESOURCE omitted D3D11_BIND_SHADER_RESOURCE");
		H7Require(DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2, 0) !=
			DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2Deny, 0),
			"H7-31 2D DENY_SHADER_RESOURCE changes Dx11StyleTexture2DDescHash");

		D3D12_RESOURCE_DESC d3{};
		d3.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		d3.Width = 16;
		d3.Height = 16;
		d3.DepthOrArraySize = 4;
		d3.MipLevels = 1;
		d3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d3.SampleDesc.Count = 1;
		d3.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		D3D12_RESOURCE_DESC d3Deny = d3;
		d3Deny.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
		D3D11_TEXTURE3D_DESC dx11_3a{}, dx11_3b{};
		H7Require(DX12TextureHashUtils::FillD3D11Texture3DDesc(d3, &dx11_3a) &&
			DX12TextureHashUtils::FillD3D11Texture3DDesc(d3Deny, &dx11_3b), "H7-31 FillD3D11Texture3DDesc");
		H7Require((dx11_3a.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
			(dx11_3b.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 &&
			(dx11_3b.BindFlags & D3D11_BIND_RENDER_TARGET) != 0,
			"H7-31 3D DENY_SHADER_RESOURCE omitted D3D11_BIND_SHADER_RESOURCE");
		H7Require(DX12TextureHashUtils::Dx11StyleTexture3DDescHash(d3, 0) !=
			DX12TextureHashUtils::Dx11StyleTexture3DDescHash(d3Deny, 0),
			"H7-31 3D DENY_SHADER_RESOURCE changes Dx11StyleTexture3DDescHash");
	}

	// Bootstrap IA content tracking so InstallMapUnmapHooks activates for CPU-mappable buffers.
	const auto bootIni = dir / L"boot.ini";
	WriteH7TextFile(bootIni, "[Rendering]\ntrack_region_hashes = 1\n");
	LoadH7Ini(bootIni, "H7-31 load track_region_hashes ini");
	DX12HotPathState::Update();

	// 2. CPU-writable CUSTOM heap (WRITE_BACK + L0) buffer Map/Unmap content capture.
	{
		D3D12_HEAP_PROPERTIES customHeap{};
		customHeap.Type = D3D12_HEAP_TYPE_CUSTOM;
		customHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
		customHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = 64;
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> customBuf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&customHeap, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&customBuf)), "H7-31 create CUSTOM buffer");
		std::array<uint32_t, 16> pattern{};
		for (size_t i = 0; i < pattern.size(); ++i)
			pattern[i] = 0x11223344u + static_cast<uint32_t>(i * 0x01020304u);
		void *mapped = nullptr;
		H7CheckHr(customBuf->Map(0, nullptr, &mapped), "H7-31 map CUSTOM buffer");
		std::memcpy(mapped, pattern.data(), sizeof(pattern));
		customBuf->Unmap(0, nullptr);

		std::array<uint32_t, 16> cached{};
		ID3D12Resource *rawCustom = DX12WrapperRuntimeUtils::UnwrapResource(customBuf.Get());
		H7Require(DX12ReadCachedBufferBytes(rawCustom, 0, sizeof(cached), cached.data()) && cached == pattern,
			"H7-31 CPU-writable CUSTOM heap buffer captured written bytes on Unmap");
	}

	// 3. ResolveQueryData invalidates destination buffer content cache.
	{
		D3D12_QUERY_HEAP_DESC qhd{};
		qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		qhd.Count = 1;
		ComPtr<ID3D12QueryHeap> qHeap;
		H7CheckHr(ctx.wrappedDevice->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qHeap)), "H7-31 create query heap");

		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = 64;
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> qDst;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qDst)), "H7-31 create query dst buffer");

		ID3D12Resource *rawQDst = DX12WrapperRuntimeUtils::UnwrapResource(qDst.Get());
		const std::array<uint8_t, 64> seed{};
		DX12CacheBufferContent(rawQDst, seed.data(), seed.size());
		std::array<uint8_t, 8> probe{};
		H7Require(DX12ReadCachedBufferBytes(rawQDst, 0, probe.size(), probe.data()),
			"H7-31 seeded query dst buffer cache readable before ResolveQueryData");

		ctx.Reset();
		ctx.list->EndQuery(qHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
		ctx.list->ResolveQueryData(qHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, qDst.Get(), 0);
		ctx.ExecuteAndWait();

		H7Require(!DX12ReadCachedBufferBytes(rawQDst, 0, probe.size(), probe.data()),
			"H7-31 ResolveQueryData invalidated destination buffer content cache");
	}

	// 4. AtomicCopyBufferUINT and AtomicCopyBufferUINT64 invalidate destination buffer content range.
	{
		ComPtr<ID3D12GraphicsCommandList1> list1;
		H7CheckHr(ctx.list.As(&list1), "H7-31 QI ID3D12GraphicsCommandList1");
		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = 64;
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> srcBuf, dstBuf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&srcBuf)), "H7-31 create atomic src");
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dstBuf)), "H7-31 create atomic dst");

		ID3D12Resource *rawDst = DX12WrapperRuntimeUtils::UnwrapResource(dstBuf.Get());
		std::array<uint8_t, 64> seed{};
		seed.fill(0x5Au);
		std::array<uint8_t, 8> probe{};

		// AtomicCopyBufferUINT at offset 16 (4 bytes):
		DX12CacheBufferContent(rawDst, seed.data(), seed.size());
		H7Require(DX12ReadCachedBufferBytes(rawDst, 16, 4, probe.data()),
			"H7-31 seeded dst cache readable before AtomicCopyBufferUINT");
		ctx.Reset();
		list1->AtomicCopyBufferUINT(dstBuf.Get(), 16, srcBuf.Get(), 0, 0, nullptr, nullptr);
		ctx.ExecuteAndWait();
		H7Require(!DX12ReadCachedBufferBytes(rawDst, 16, 4, probe.data()),
			"H7-31 AtomicCopyBufferUINT invalidated destination buffer range [16..20)");

		// AtomicCopyBufferUINT64 at offset 32 (8 bytes):
		DX12CacheBufferContent(rawDst, seed.data(), seed.size());
		H7Require(DX12ReadCachedBufferBytes(rawDst, 32, 8, probe.data()),
			"H7-31 seeded dst cache readable before AtomicCopyBufferUINT64");
		ctx.Reset();
		list1->AtomicCopyBufferUINT64(dstBuf.Get(), 32, srcBuf.Get(), 0, 0, nullptr, nullptr);
		ctx.ExecuteAndWait();
		H7Require(!DX12ReadCachedBufferBytes(rawDst, 32, 8, probe.data()),
			"H7-31 AtomicCopyBufferUINT64 invalidated destination buffer range [32..40)");
	}

	// 5. Untracked (e.g., mod-loaded) textures cached via DX12CacheTextureHash must
	// automatically evict their texture hash on final Release so pointer reuse never
	// poisons newly allocated resources.
	{
		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC td{};
		td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		td.Width = 4;
		td.Height = 4;
		td.DepthOrArraySize = 1;
		td.MipLevels = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> untrackedTex;
		H7CheckHr(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &td,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&untrackedTex)),
			"H7-31 create untracked native texture");
		ID3D12Resource *rawPtr = untrackedTex.Get();
		H7CheckHr(DX12ObjectLifetimeTrackerUtils::InstallResourceReleaseTrackerIfMissing(rawPtr),
			"H7-31 install release tracker on untracked native texture");
		H7Require(DX12CacheTextureHash(rawPtr, 0xCAFEBEEFu, &td, "h7_31_untracked"),
			"H7-31 cache hash on untracked native texture");
		H7Require(DX12HasCachedTextureHash(rawPtr),
			"H7-31 untracked texture hash present while alive");
		untrackedTex.Reset();
		H7Require(!DX12HasCachedTextureHash(rawPtr),
			"H7-31 untracked texture hash automatically evicted upon destruction");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-31 WARP hash & tracking fixes test had 0 debug errors");

	DX12HuntResetSelection();
	DX12HuntApplyConfiguration(HUNTING_MODE_DISABLED, -1, false, false, 1.0f, DX12HuntMarkingMode::Skip);
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);

	std::printf("PASS parity-h7-31-hash-and-tracking-fixes\n");
}

void TestH732CustomShaderStateMergeParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_32_state_merge";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / "d3dx.ini";

	const auto vs = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto psWhite = CompileH7Shader(
		"float4 main() : SV_Target { return float4(1, 1, 1, 1); }\n", "main", "ps_5_0");
	const uint64_t psHash = DX12ModHashShaderBytecode(psWhite->GetBufferPointer(), psWhite->GetBufferSize());

	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-32 serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H7-32 create RS");

	// RT (4x4 RGBA8) + DSV (4x4 D24S8)
	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto dsvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_D24_UNORM_S8_UINT,
		D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC dsvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-32 rtvHeap");
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)), "H7-32 dsvHeap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const auto dsvH = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);
	ctx.wrappedDevice->CreateDepthStencilView(dsvTex.Get(), nullptr, dsvH);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	pd.PS = { psWhite->GetBufferPointer(), psWhite->GetBufferSize() };
	pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
	pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_BLEND_FACTOR;
	pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
	pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
	pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
	pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
	pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.RasterizerState.DepthClipEnable = TRUE;
	pd.DepthStencilState.DepthEnable = FALSE;
	pd.DepthStencilState.StencilEnable = TRUE;
	pd.DepthStencilState.StencilReadMask = 0xFF;
	pd.DepthStencilState.StencilWriteMask = 0xFF;
	pd.DepthStencilState.FrontFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL };
	pd.DepthStencilState.BackFace = pd.DepthStencilState.FrontFace;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-32 create PSO");

	auto readPx = [&](UINT x, UINT y) {
		ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 256);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b);
		D3D12_TEXTURE_COPY_LOCATION srcLoc{}, dstLoc{};
		srcLoc.pResource = rt.Get();
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLoc.pResource = rb.Get();
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256 };
		D3D12_BOX box{ x, y, 0, x + 1, y + 1, 1 };
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &box);
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *mapped = nullptr;
		D3D12_RANGE range{ 0, 4 };
		H7CheckHr(rb->Map(0, &range, &mapped), "H7-32 map rb");
		std::memcpy(px.data(), mapped, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	auto runCase = [&](const std::string &customSection, const D3D12_RECT &scissor, UINT callerStencilRef, UINT8 clearStencil) {
		std::ostringstream ini;
		ini << "[ShaderOverrideH732]\nhash = " << std::hex << psHash << std::dec << "\n"
			<< "handling = skip\nrun = CustomShaderH732\n"
			<< "[CustomShaderH732]\n" << customSection << "\ndraw = from_caller\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-32 reload");
		DX12HotPathState::Update();

		const float black[4] = { 0, 0, 0, 0 };
		const float callerFactor[4] = { 1, 1, 1, 1 };
		const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, black, 0, nullptr);
		ctx.list->ClearDepthStencilView(dsvH, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, clearStencil, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, &dsvH);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &scissor);
		ctx.list->OMSetBlendFactor(callerFactor);
		ctx.list->OMSetStencilRef(callerStencilRef);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
	};

	// 1. blend_state_merge = false resets unspecified blend_factor channels from caller's 1.0 to 0.0.
	const D3D12_RECT fullSc{ 0, 0, 4, 4 };
	runCase("blend_state_merge = true\nblend_factor[0] = 1.0\n", fullSc, 0, 0);
	const auto pxBlendTrue = readPx(1, 1);
	H7Require(pxBlendTrue[0] == 255 && pxBlendTrue[1] == 255 && pxBlendTrue[2] == 255,
		"H7-32 blend_state_merge=true preserved caller blend_factor G/B=1.0");

	runCase("blend_state_merge = false\nblend = ADD BLEND_FACTOR ZERO\nblend_factor[0] = 1.0\n", fullSc, 0, 0);
	const auto pxBlendFalse = readPx(1, 1);
	H7Require(pxBlendFalse[0] == 255 && pxBlendFalse[1] == 0 && pxBlendFalse[2] == 0,
		"H7-32 blend_state_merge=false reset unspecified blend_factor G/B channels to 0.0");

	// 2. depth_stencil_state_merge = false resets stencil_ref from caller's 7 to 0.
	runCase("depth_stencil_state_merge = true\ndepth_enable = false\n", fullSc, 7, 0);
	const auto pxDsTrue = readPx(1, 1);
	H7Require(pxDsTrue[0] == 0 && pxDsTrue[1] == 0 && pxDsTrue[2] == 0,
		"H7-32 depth_stencil_state_merge=true preserved caller stencil_ref=7 (EQUAL against 0 rejected)");

	runCase("depth_stencil_state_merge = false\ndepth_enable = false\nstencil_enable = true\n"
		"stencil_front = EQUAL KEEP KEEP KEEP\nstencil_back = EQUAL KEEP KEEP KEEP\n", fullSc, 7, 0);
	const auto pxDsFalse = readPx(1, 1);
	H7Require(pxDsFalse[0] == 255 && pxDsFalse[1] == 255 && pxDsFalse[2] == 255,
		"H7-32 depth_stencil_state_merge=false reset stencil_ref to 0 (EQUAL against 0 passed)");

	// 3. rasterizer_state_merge = false resets scissor_enable to false (disabling caller's tight 1x1 scissor).
	const D3D12_RECT tightSc{ 0, 0, 1, 1 };
	runCase("rasterizer_state_merge = true\ncull = none\n", tightSc, 0, 0);
	const auto pxRsTrue = readPx(3, 3);
	H7Require(pxRsTrue[0] == 0 && pxRsTrue[1] == 0 && pxRsTrue[2] == 0,
		"H7-32 rasterizer_state_merge=true preserved caller 1x1 scissor rect (pixel 3,3 clipped)");

	runCase("rasterizer_state_merge = false\ncull = none\n", tightSc, 0, 0);
	const auto pxRsFalse = readPx(3, 3);
	H7Require(pxRsFalse[0] == 255 && pxRsFalse[1] == 255 && pxRsFalse[2] == 255,
		"H7-32 rasterizer_state_merge=false reset scissor_enable=false (pixel 3,3 rendered)");

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-32 WARP state merge test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-32-customshader-state-merge\n");
}

struct H733Vertex
{
	float x, y;
	float r, g, b, a;
};

void TestH733StandaloneInputLayoutAndDepthOnlyParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_33_il_depth";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / "d3dx.ini";

	// Shaders for Part 1 (VS with POSITION + COLOR0 vertex attributes) and Part 2 (ps=null depth-only + depth sample).
	WriteH7TextFile(dir / L"il_vs.hlsl",
		"struct Vin { float2 pos : POSITION; float4 col : COLOR0; };\n"
		"struct Vout { float4 pos : SV_Position; float4 col : COLOR0; };\n"
		"Vout main(Vin v) { Vout o; o.pos = float4(v.pos, 0.5, 1.0); o.col = v.col; return o; }\n");
	WriteH7TextFile(dir / L"il_ps.hlsl",
		"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return col; }\n");
	WriteH7TextFile(dir / L"depth_only_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.25, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"sample_depth_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"sample_depth_ps.hlsl",
		"Texture2D<float> depthTex : register(t0);\n"
		"float4 main() : SV_Target {\n"
		"  float d = depthTex.Load(int3(1, 1, 0));\n"
		"  return float4(d, d, d, 1.0);\n"
		"}\n");

	// Part 1: Standalone EnsurePipelineEx reflects VS InputLayout (POSITION + COLOR0) and renders real VB data.
	{
		WriteH7TextFile(iniPath,
			"[CustomShaderH733Input]\n"
			"vs = il_vs.hlsl\n"
			"ps = il_ps.hlsl\n"
			"cull = none\n"
			"draw = 3, 0\n");
		LoadH7Ini(iniPath, "H7-33 load InputLayout custom shader");
		DX12HotPathState::Update();

		const auto elements = gCustomShaderElementSnapshot.load();
		H7Require(elements != nullptr, "H7-33 custom shader snapshot loaded");
		const auto it = std::find_if(elements->begin(), elements->end(), [](const auto &item) {
			return _wcsicmp(item.first.c_str(), L"CustomShaderH733Input") == 0;
		});
		H7Require(it != elements->end(), "H7-33 found CustomShaderH733Input spec");

		std::array<DXGI_FORMAT, 8> rtvFmts{};
		rtvFmts[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		const auto pipe = Bunny::DX12CustomShaderPipelineCache::EnsurePipelineEx(
			device, it->second, 1, rtvFmts, DXGI_FORMAT_UNKNOWN, false);
		H7Require(pipe.state != nullptr, "H7-33 EnsurePipelineEx built PSO with reflected VS InputLayout");
		ID3D12RootSignature *rootSig = pipe.rootSignature ?
			pipe.rootSignature : Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device);
		H7Require(rootSig != nullptr, "H7-33 standalone root signature available");

		const H733Vertex verts[3] = {
			{ -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f },
			{ -1.0f,  3.0f, 0.0f, 1.0f, 0.0f, 1.0f },
			{  3.0f, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f },
		};
		auto vb = CreateH7UploadBuffer(device, sizeof(verts), verts);
		const D3D12_VERTEX_BUFFER_VIEW vbv{ vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(H733Vertex) };

		auto rt = CreateH7Texture2D(device, 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(device->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-33 create RTV heap");
		const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		device->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

		const float black[4] = { 0, 0, 0, 0 };
		const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.Reset();
		ID3D12GraphicsCommandList *rawList = static_cast<ID3D12GraphicsCommandList *>(
			DX12WrapperRuntimeUtils::UnwrapCommandList(ctx.list.Get()));
		rawList->ClearRenderTargetView(rtvH, black, 0, nullptr);
		rawList->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		rawList->RSSetViewports(1, &vp);
		rawList->RSSetScissorRects(1, &sc);
		rawList->SetGraphicsRootSignature(rootSig);
		rawList->SetPipelineState(pipe.state);
		rawList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		rawList->IASetVertexBuffers(0, 1, &vbv);
		rawList->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();

		const auto px = ReadbackH7PixelRgba8(ctx, rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
		H7Require(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255,
			"H7-33 standalone reflected InputLayout rendered vertex COLOR0=(0,1,0,1)");
	}

	// Part 2: Depth-only (ps = null) CustomShader in [Present] writes z=0.25 to oD=ResourceDepthH733,
	// then a second Present CustomShader samples ResourceDepthH733 onto the backbuffer.
	{
		WNDCLASSW wc{};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"H733DepthOnlyWindow";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H733", WS_OVERLAPPEDWINDOW,
			0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
		H7Require(hwnd != nullptr, "H7-33 create hidden window");

		ComPtr<IDXGIFactory4> wf = factory;
		void *rawFactory = wf.Detach();
		H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &rawFactory), "H7-33 wrap factory");
		wf.Attach(static_cast<IDXGIFactory4 *>(rawFactory));
		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 4;
		scDesc.Height = 4;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		ComPtr<IDXGISwapChain1> sc1;
		H7CheckHr(wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
			"H7-33 CreateSwapChainForHwnd");
		ComPtr<IDXGISwapChain3> sc3;
		H7CheckHr(sc1.As(&sc3), "H7-33 QI IDXGISwapChain3");

		WriteH7TextFile(iniPath,
			"[ResourceDepthH733]\n"
			"type = Texture2D\n"
			"format = D32_FLOAT\n"
			"width = 4\n"
			"height = 4\n"
			"bind_flags = depth_stencil shader_resource\n"
			"[CustomShaderH733DepthOnly]\n"
			"vs = depth_only_vs.hlsl\n"
			"ps = null\n"
			"cull = none\n"
			"o0 = null\n"
			"oD = ResourceDepthH733\n"
			"depth_enable = true\n"
			"depth_write_mask = all\n"
			"depth_func = always\n"
			"draw = 3, 0\n"
			"[CustomShaderH733SampleDepth]\n"
			"vs = sample_depth_vs.hlsl\n"
			"ps = sample_depth_ps.hlsl\n"
			"cull = none\n"
			"ps-t0 = ResourceDepthH733\n"
			"o0 = bb\n"
			"oD = null\n"
			"draw = 3, 0\n"
			"[Present]\n"
			"post run = CustomShaderH733DepthOnly\n"
			"post run = CustomShaderH733SampleDepth\n");
		LoadH7Ini(iniPath, "H7-33 load Present depth-only ini");
		DX12HotPathState::Update();
		H7Require(!DX12ModPresentReplacementPendingForCurrentPresent(),
			"H7-33 depth-only ps=null CustomShader accepted by Present fast path");

		H7CheckHr(sc3->Present(0, 0), "H7-33 Present depth-only + sample");
		const UINT backIdx = sc3->GetCurrentBackBufferIndex();
		ComPtr<ID3D12Resource> bb;
		H7CheckHr(sc3->GetBuffer(backIdx, IID_PPV_ARGS(&bb)), "H7-33 GetBuffer");
		const auto px = ReadbackH7PixelRgba8(ctx, DX12WrapperRuntimeUtils::UnwrapResource(bb.Get()),
			D3D12_RESOURCE_STATE_PRESENT);
		// z = 0.25 -> ~64/255 (allow +/-2 rounding tolerance)
		if (px[0] < 62 || px[0] > 66 || px[1] < 62 || px[1] > 66 || px[2] < 62 || px[2] > 66)
			std::fprintf(stderr, "H7-33 depth sample pixel got (%u,%u,%u,%u) expected ~64\n", px[0], px[1], px[2], px[3]);
		H7Require(px[0] >= 62 && px[0] <= 66 && px[1] >= 62 && px[1] <= 66 && px[2] >= 62 && px[2] <= 66,
			"H7-33 ps=null depth-only Present CustomShader wrote depth 0.25 into ResourceDepthH733");

		DX12RuntimeState::SetActiveSwapChain(nullptr);
		sc3.Reset();
		sc1.Reset();
		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-33 WARP InputLayout & depth-only test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-33-standalone-inputlayout-and-depth-only\n");
}

void TestH734PresentCbvMrtAndCapacityParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_34_cbv_mrt_cap";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / "d3dx.ini";

	WriteH7TextFile(dir / L"fs_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"small_cb_ps.hlsl",
		"cbuffer Cb0 : register(b0) { float4 val; };\n"
		"float4 main() : SV_Target { return val; }\n");
	WriteH7TextFile(dir / L"sparse_mrt_ps.hlsl",
		"struct Out { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
		"Out main() { Out o; o.c0 = float4(1, 0, 0, 1); o.c1 = float4(0, 1, 0, 1); return o; }\n");
	WriteH7TextFile(dir / L"sample_rt1_ps.hlsl",
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main() : SV_Target { return tex0.Load(int3(1, 1, 0)); }\n");
	WriteH7TextFile(dir / L"iniparams_ps.hlsl",
		"Texture1D<float4> IniParams : register(t120);\n"
		"float4 main() : SV_Target { return float4(IniParams.Load(int2(0, 0)).x, 0, 0, 1); }\n");

	WNDCLASSW wc{};
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"H734PresentWindow";
	RegisterClassW(&wc);
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H734", WS_OVERLAPPEDWINDOW,
		0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
	H7Require(hwnd != nullptr, "H7-34 create hidden window");

	ComPtr<IDXGIFactory4> wf = factory;
	void *rawFactory = wf.Detach();
	H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &rawFactory), "H7-34 wrap factory");
	wf.Attach(static_cast<IDXGIFactory4 *>(rawFactory));

	DXGI_SWAP_CHAIN_DESC1 scDesc{};
	scDesc.Width = 4;
	scDesc.Height = 4;
	scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scDesc.SampleDesc.Count = 1;
	scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scDesc.BufferCount = 2;
	scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	ComPtr<IDXGISwapChain1> sc1;
	H7CheckHr(wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
		"H7-34 CreateSwapChainForHwnd");
	ComPtr<IDXGISwapChain3> sc3;
	H7CheckHr(sc1.As(&sc3), "H7-34 QI IDXGISwapChain3");

	auto presentAndRead = [&]() {
		H7CheckHr(sc3->Present(0, 0), "H7-34 Present");
		const UINT idx = sc3->GetCurrentBackBufferIndex();
		ComPtr<ID3D12Resource> bb;
		H7CheckHr(sc3->GetBuffer(idx, IID_PPV_ARGS(&bb)), "H7-34 GetBuffer");
		return ReadbackH7PixelRgba8(ctx, DX12WrapperRuntimeUtils::UnwrapResource(bb.Get()),
			D3D12_RESOURCE_STATE_PRESENT);
	};

	// 1. Non-256B CBV staging (16-byte buffer bound to ps-cb0 in Present CustomShader).
	{
		WriteH7TextFile(iniPath,
			"[ResourceSmallCb]\n"
			"type = Buffer\n"
			"format = R32G32B32A32_FLOAT\n"
			"data = 0.25 0.5 0.75 1.0\n"
			"[CustomShaderSmallCb]\n"
			"vs = fs_vs.hlsl\n"
			"ps = small_cb_ps.hlsl\n"
			"cull = none\n"
			"ps-cb0 = ResourceSmallCb\n"
			"o0 = bb\n"
			"draw = 3, 0\n"
			"[Present]\n"
			"post run = CustomShaderSmallCb\n");
		LoadH7Ini(iniPath, "H7-34 load non-256B CBV ini");
		DX12HotPathState::Update();
		const auto px = presentAndRead();
		if (px[0] < 62 || px[0] > 66 || px[1] < 126 || px[1] > 130 || px[2] < 189 || px[2] > 193)
			std::fprintf(stderr, "H7-34 small CBV got (%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
		H7Require(px[0] >= 62 && px[0] <= 66 && px[1] >= 126 && px[1] <= 130 &&
			px[2] >= 189 && px[2] <= 193 && px[3] == 255,
			"H7-34 16-byte non-256B CBV staged and read (0.25, 0.5, 0.75, 1.0) in Present CustomShader");
	}

	// 2. Sparse MRT preservation: o0 = null, o1 = ResourceRt1 writes green to o1 without truncating at o0.
	{
		WriteH7TextFile(iniPath,
			"[ResourceRt1]\n"
			"type = Texture2D\n"
			"format = R8G8B8A8_UNORM\n"
			"width = 4\n"
			"height = 4\n"
			"bind_flags = render_target shader_resource\n"
			"[CustomShaderSparseMrt]\n"
			"vs = fs_vs.hlsl\n"
			"ps = sparse_mrt_ps.hlsl\n"
			"cull = none\n"
			"o0 = null\n"
			"o1 = ResourceRt1\n"
			"draw = 3, 0\n"
			"[CustomShaderReadRt1]\n"
			"vs = fs_vs.hlsl\n"
			"ps = sample_rt1_ps.hlsl\n"
			"cull = none\n"
			"ps-t0 = ResourceRt1\n"
			"o0 = bb\n"
			"o1 = null\n"
			"draw = 3, 0\n"
			"[Present]\n"
			"post run = CustomShaderSparseMrt\n"
			"post run = CustomShaderReadRt1\n");
		LoadH7Ini(iniPath, "H7-34 load sparse MRT ini");
		DX12HotPathState::Update();
		const auto px = presentAndRead();
		if (px[0] != 0 || px[1] != 255 || px[2] != 0)
			std::fprintf(stderr, "H7-34 sparse MRT got (%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
		H7Require(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255,
			"H7-34 sparse MRT (o0=null, o1=ResourceRt1) rendered green into slot 1");
	}

	// 3. >64 CustomShader elements per Present frame (70 draws; draw #69 writes x0 = 0.75).
	{
		std::ostringstream ini;
		ini << "[CustomShaderMany]\n"
			<< "vs = fs_vs.hlsl\n"
			<< "ps = iniparams_ps.hlsl\n"
			<< "cull = none\n"
			<< "o0 = bb\n"
			<< "draw = 3, 0\n"
			<< "[Present]\n";
		for (int i = 0; i < 69; ++i)
			ini << "post x0 = 0.1\npost run = CustomShaderMany\n";
		ini << "post x0 = 0.75\npost run = CustomShaderMany\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-34 load 70-element Present ini");
		DX12HotPathState::Update();
		const auto px = presentAndRead();
		if (px[0] < 189 || px[0] > 193)
			std::fprintf(stderr, "H7-34 70-element Present got (%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
		H7Require(px[0] >= 189 && px[0] <= 193 && px[1] == 0 && px[2] == 0 && px[3] == 255,
			"H7-34 70th Present CustomShader element (past 64 cap) executed with its own IniParams x0=0.75");
	}

	DX12RuntimeState::SetActiveSwapChain(nullptr);
	sc3.Reset();
	sc1.Reset();
	DestroyWindow(hwnd);
	UnregisterClassW(wc.lpszClassName, wc.hInstance);

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-34 WARP Present CBV/MRT/capacity test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-34-present-cbv-mrt-and-capacity\n");
}

void TestH735GeneralizedCustomShaderAndMixedComputeParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_35_general_mixed";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / "d3dx.ini";

	WriteH7SolidRgbaDds(dir / L"green.dds", 0, 255, 0, 255);
	WriteH7TextFile(dir / L"custom_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"custom_tex_params_ps.hlsl",
		"Texture2D<float4> tex0 : register(t0);\n"
		"Texture1D<float4> IniParams : register(t120);\n"
		"float4 main() : SV_Target {\n"
		"  float4 t = tex0.Load(int3(0, 0, 0));\n"
		"  float x = IniParams.Load(int2(0, 0)).x;\n"
		"  return float4(x, t.g, t.b, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"mixed_cs.hlsl",
		"RWStructuredBuffer<float4> outBuf : register(u0);\n"
		"[numthreads(1,1,1)]\n"
		"void main() { outBuf[0] = float4(0.25, 0.75, 1.0, 1.0); }\n");
	WriteH7TextFile(dir / L"mixed_ps.hlsl",
		"StructuredBuffer<float4> inBuf : register(t0);\n"
		"float4 main() : SV_Target { return inBuf[0]; }\n");
	WriteH7TextFile(dir / L"mixed_present_cs.hlsl",
		"RWStructuredBuffer<float4> outBuf : register(u0);\n"
		"[numthreads(1,1,1)]\n"
		"void main() { outBuf[0] = float4(0.5, 0.25, 1.0, 1.0); }\n");
	WriteH7TextFile(dir / L"mixed_present_ps.hlsl",
		"cbuffer Cb0 : register(b0) { float4 val; };\n"
		"float4 main() : SV_Target { return val; }\n");

	// Game pipeline with t0 SRV table so ps-t0 overrides patch cleanly.
	const auto gameVs = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto gamePs = CompileH7Shader(
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)); }\n", "main", "ps_5_0");
	const uint64_t gamePsHash = DX12ModHashShaderBytecode(gamePs->GetBufferPointer(), gamePs->GetBufferSize());

	D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rp{};
	rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp.DescriptorTable = { 1, &srvRange };
	rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-35 serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H7-35 create RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { gameVs->GetBufferPointer(), gameVs->GetBufferSize() };
	pd.PS = { gamePs->GetBufferPointer(), gamePs->GetBufferSize() };
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.RasterizerState.DepthClipEnable = TRUE;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> pso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-35 create game PSO");

	auto rt = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto dummyTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap, srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-35 rtvHeap");
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-35 srvHeap");
	const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);
	ctx.wrappedDevice->CreateShaderResourceView(dummyTex.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());

	auto runGameDraw = [&]() {
		const float black[4] = { 0, 0, 0, 0 };
		const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc{ 0, 0, 4, 4 };
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		return ReadbackH7PixelRgba8(ctx, rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
	};

	// 1. Generalized VS+PS CustomShader with ps-t0 + x0 + draw inside game ShaderOverride (not dropped by BuildGameDrawBody).
	{
		std::ostringstream ini;
		ini << "[ResourceGreen]\nfilename = green.dds\n"
			<< "[CustomShaderGenVsPs]\n"
			<< "vs = custom_vs.hlsl\n"
			<< "ps = custom_tex_params_ps.hlsl\n"
			<< "cull = none\n"
			<< "ps-t0 = ResourceGreen\n"
			<< "x0 = 0.5\n"
			<< "draw = 3, 0\n"
			<< "[ShaderOverrideGame]\n"
			<< "hash = " << std::hex << gamePsHash << std::dec << "\n"
			<< "handling = skip\n"
			<< "run = CustomShaderGenVsPs\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-35 load generalized VS+PS ini");
		DX12HotPathState::Update();
		const auto px = runGameDraw();
		if (px[0] < 126 || px[0] > 130 || px[1] != 255 || px[2] != 0)
			std::fprintf(stderr, "H7-35 generalized VS+PS got (%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
		H7Require(px[0] >= 126 && px[0] <= 130 && px[1] == 255 && px[2] == 0 && px[3] == 255,
			"H7-35 generalized VS+PS CustomShader with ps-t0 + x0 executed in game draw");
	}

	// 2. Mixed graphics + compute CustomShader (cs + vs + ps, dispatch + draw) inside game ShaderOverride.
	{
		std::ostringstream ini;
		ini << "[ResourceMixedBuf]\n"
			<< "type = RWStructuredBuffer\n"
			<< "stride = 16\n"
			<< "array = 1\n"
			<< "[CustomShaderMixedGfxCs]\n"
			<< "cs = mixed_cs.hlsl\n"
			<< "vs = custom_vs.hlsl\n"
			<< "ps = mixed_ps.hlsl\n"
			<< "cull = none\n"
			<< "cs-u0 = ResourceMixedBuf\n"
			<< "dispatch = 1, 1, 1\n"
			<< "ps-t0 = ResourceMixedBuf\n"
			<< "draw = 3, 0\n"
			<< "[ShaderOverrideGameMixed]\n"
			<< "hash = " << std::hex << gamePsHash << std::dec << "\n"
			<< "handling = skip\n"
			<< "run = CustomShaderMixedGfxCs\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-35 load mixed graphics+compute ini");
		DX12HotPathState::Update();
		const auto px = runGameDraw();
		if (px[0] < 62 || px[0] > 66 || px[1] < 189 || px[1] > 193 || px[2] != 255)
			std::fprintf(stderr, "H7-35 mixed game CustomShader got (%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
		H7Require(px[0] >= 62 && px[0] <= 66 && px[1] >= 189 && px[1] <= 193 && px[2] == 255 && px[3] == 255,
			"H7-35 mixed graphics+compute CustomShader ran CS dispatch then VS+PS draw in game draw");
	}

	// 3. Mixed graphics + compute CustomShader in [Present].
	{
		WNDCLASSW wc{};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"H735PresentMixedWindow";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H735", WS_OVERLAPPEDWINDOW,
			0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
		H7Require(hwnd != nullptr, "H7-35 create window");

		ComPtr<IDXGIFactory4> wf = factory;
		void *rawFactory = wf.Detach();
		H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &rawFactory), "H7-35 wrap factory");
		wf.Attach(static_cast<IDXGIFactory4 *>(rawFactory));

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 4;
		scDesc.Height = 4;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		ComPtr<IDXGISwapChain1> sc1;
		H7CheckHr(wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
			"H7-35 CreateSwapChainForHwnd");
		ComPtr<IDXGISwapChain3> sc3;
		H7CheckHr(sc1.As(&sc3), "H7-35 QI IDXGISwapChain3");

		WriteH7TextFile(iniPath,
			"[ResourceMixedPresent]\n"
			"type = RWStructuredBuffer\n"
			"stride = 16\n"
			"array = 1\n"
			"[CustomShaderPresentMixed]\n"
			"cs = mixed_present_cs.hlsl\n"
			"vs = custom_vs.hlsl\n"
			"ps = mixed_present_ps.hlsl\n"
			"cull = none\n"
			"cs-u0 = ResourceMixedPresent\n"
			"dispatch = 1, 1, 1\n"
			"ps-cb0 = ResourceMixedPresent\n"
			"o0 = bb\n"
			"draw = 3, 0\n"
			"[Present]\n"
			"post run = CustomShaderPresentMixed\n");
		LoadH7Ini(iniPath, "H7-35 load Present mixed ini");
		DX12HotPathState::Update();
		H7Require(!DX12ModPresentReplacementPendingForCurrentPresent(),
			"H7-35 Present accepted mixed graphics+compute CustomShader");

		H7CheckHr(sc3->Present(0, 0), "H7-35 Present");
		const UINT idx = sc3->GetCurrentBackBufferIndex();
		ComPtr<ID3D12Resource> bb;
		H7CheckHr(sc3->GetBuffer(idx, IID_PPV_ARGS(&bb)), "H7-35 GetBuffer");
		const auto px = ReadbackH7PixelRgba8(ctx, DX12WrapperRuntimeUtils::UnwrapResource(bb.Get()),
			D3D12_RESOURCE_STATE_PRESENT);
		if (px[0] < 126 || px[0] > 130 || px[1] < 62 || px[1] > 66 || px[2] != 255)
			std::fprintf(stderr, "H7-35 Present mixed got (%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
		H7Require(px[0] >= 126 && px[0] <= 130 && px[1] >= 62 && px[1] <= 66 && px[2] == 255 && px[3] == 255,
			"H7-35 Present mixed graphics+compute CustomShader ran CS then VS+PS draw");

		DX12RuntimeState::SetActiveSwapChain(nullptr);
		sc3.Reset();
		sc1.Reset();
		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-35 WARP generalized/mixed CustomShader test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-35-generalized-customshader-and-mixed-compute\n");
}

void TestH736InlineCustomDrawParity(ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_36_inline_draw";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / "d3dx.ini";

	WriteH7TextFile(dir / L"fs_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"rich_ps.hlsl",
		"Texture1D<float4> IniParams : register(t120);\n"
		"cbuffer Cb0 : register(b0) { float4 cval; };\n"
		"RWStructuredBuffer<uint> outUav : register(u0);\n"
		"float4 main(float4 pos : SV_Position) : SV_Target0 {\n"
		"  if (pos.x < 1.0 && pos.y < 1.0) outUav[0] = 0x12345678u;\n"
		"  float x = IniParams.Load(int2(0, 0)).x;\n"
		"  return float4(x, cval.g, cval.b, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"mrt_ps.hlsl",
		"struct Out { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
		"Out main() {\n"
		"  Out o;\n"
		"  o.c0 = float4(1.0, 0.0, 0.0, 1.0);\n"
		"  o.c1 = float4(0.0, 0.0, 1.0, 1.0);\n"
		"  return o;\n"
		"}\n");
	WriteH7TextFile(dir / L"idx_vs.hlsl",
		"float4 main(float2 pos : POSITION) : SV_Position {\n"
		"  return float4(pos, 0.5, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"green_ps.hlsl",
		"float4 main() : SV_Target0 { return float4(0.0, 1.0, 0.0, 1.0); }\n");

	const auto gameVs = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto gamePs = CompileH7Shader(
		"float4 main() : SV_Target0 { return float4(1.0, 1.0, 0.0, 1.0); }\n", "main", "ps_5_0");
	const uint64_t gamePsHash = DX12ModHashShaderBytecode(gamePs->GetBufferPointer(), gamePs->GetBufferSize());
	const auto gameMrtPs = CompileH7Shader(
		"struct Out { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
		"Out main() { Out o; o.c0 = float4(0,0,0,1); o.c1 = float4(0,0,0,1); return o; }\n", "main", "ps_5_0");
	const uint64_t gameMrtPsHash = DX12ModHashShaderBytecode(gameMrtPs->GetBufferPointer(), gameMrtPs->GetBufferSize());

	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-36 ser RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H7-36 RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { gameVs->GetBufferPointer(), gameVs->GetBufferSize() };
	pd.PS = { gamePs->GetBufferPointer(), gamePs->GetBufferSize() };
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoSingle;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoSingle)), "H7-36 psoSingle");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pdMrt = pd;
	pdMrt.PS = { gameMrtPs->GetBufferPointer(), gameMrtPs->GetBufferSize() };
	pdMrt.NumRenderTargets = 2;
	pdMrt.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pdMrt.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pdMrt.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	ComPtr<ID3D12PipelineState> psoMrt;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pdMrt, IID_PPV_ARGS(&psoMrt)), "H7-36 psoMrt");

	auto rt0 = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto rt1 = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto dsvTex = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_D24_UNORM_S8_UINT,
		D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC dsvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-36 rtvHeap");
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)), "H7-36 dsvHeap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvH[2] = {
		rtvHeap->GetCPUDescriptorHandleForHeapStart(),
		{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + rtvInc }
	};
	const D3D12_CPU_DESCRIPTOR_HANDLE dsvH = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt0.Get(), nullptr, rtvH[0]);
	ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rtvH[1]);
	ctx.wrappedDevice->CreateDepthStencilView(dsvTex.Get(), nullptr, dsvH);

	auto readPxAt = [&](ID3D12Resource *tex, UINT x, UINT y) {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		std::swap(b1.Transition.StateBefore, b1.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &b1);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-36 map rb");
		std::memcpy(px.data(), static_cast<const uint8_t *>(p) + y * 256u + x * 4u, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	// 1. Control flow (if/endif) + IniParams (x0) + non-256B ps-cb0 + ps-u0 UAV write in scope=inline.
	{
		const float cbData[4] = { 0.0f, 1.0f, 0.25f, 1.0f };
		{
			std::ofstream f(dir / L"inline_cb.bin", std::ios::binary | std::ios::trunc);
			f.write(reinterpret_cast<const char *>(cbData), sizeof(cbData));
		}
		std::ostringstream ini;
		ini << "[Constants]\nglobal $enable = 0\nglobal $uavRead = 0\n"
			<< "[ResourceInlineCb]\ntype = Buffer\nstride = 16\nfilename = inline_cb.bin\n"
			<< "[ResourceInlineUav]\ntype = RWStructuredBuffer\nstride = 4\narray = 1\n"
			<< "[CustomShaderInlineRich]\nscope = inline\n"
			<< "vs = fs_vs.hlsl\nps = rich_ps.hlsl\ncull = none\n"
			<< "if $enable == 1\n"
			<< "  x0 = 0.5\n"
			<< "  ps-cb0 = ResourceInlineCb\n"
			<< "  ps-u0 = ResourceInlineUav\n"
			<< "  draw = 3, 0\n"
			<< "endif\n"
			<< "[ShaderOverrideInlineRich]\nhash = " << std::hex << gamePsHash << std::dec << "\n"
			<< "handling = skip\nrun = CustomShaderInlineRich\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-36 load rich inline ini");
		DX12HotPathState::Update();

		auto runSingle = [&](double en) {
			MigotoCommandVmUtils::SetGlobal(L"$enable", en);
			const float zero[4] = { 0, 0, 0, 0 };
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtvH[0], zero, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtvH[0], FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->SetGraphicsRootSignature(rs.Get());
			ctx.list->SetPipelineState(psoSingle.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();
			return readPxAt(rt0.Get(), 0, 0);
		};

		const auto offPx = runSingle(0.0);
		H7Require(offPx[0] == 0 && offPx[1] == 0 && offPx[2] == 0 && offPx[3] == 0,
			"H7-36 scope=inline respects if-branch and skips draw when false");

		const auto onPx = runSingle(1.0);
		if (onPx[0] < 126 || onPx[0] > 130 || onPx[1] != 255 || onPx[2] < 62 || onPx[2] > 66)
			std::fprintf(stderr, "H7-36 rich inline got (%u,%u,%u,%u)\n", onPx[0], onPx[1], onPx[2], onPx[3]);
		H7Require(onPx[0] >= 126 && onPx[0] <= 130 && onPx[1] == 255 && onPx[2] >= 62 && onPx[2] <= 66 && onPx[3] == 255,
			"H7-36 scope=inline bound IniParams x0 + non-256B ps-cb0");

		// Verify ps-u0 UAV actually received 0x12345678 on GPU!
		const auto loadedUav = EnsureLoadedResourceForPreSkin(ctx.nativeDevice.Get(), L"ResourceInlineUav");
		H7Require(loadedUav && loadedUav->uavResource, "H7-36 ResourceInlineUav created");
		auto rbUav = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 256);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER ub1{};
		ub1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		ub1.Transition = { loadedUav->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &ub1);
		ctx.list->CopyBufferRegion(rbUav.Get(), 0, loadedUav->uavResource, 0, 4);
		std::swap(ub1.Transition.StateBefore, ub1.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &ub1);
		ctx.ExecuteAndWait();
		void *up = nullptr;
		uint32_t uavVal = 0;
		D3D12_RANGE ur{ 0, 4 };
		H7CheckHr(rbUav->Map(0, &ur, &up), "H7-36 map uav rb");
		std::memcpy(&uavVal, up, 4);
		D3D12_RANGE empty{ 0, 0 };
		rbUav->Unmap(0, &empty);
		H7Require(uavVal == 0x12345678u, "H7-36 scope=inline ps-u0 wrote 0x12345678 to UAV buffer");
	}

	// 2. Multi-RTV (o0 + o1) + DSV stencil test (stencil_ref = 5 vs 9) outside RenderPass.
	{
		std::ostringstream ini;
		ini << "[Constants]\nglobal $passRef = 0\n"
			<< "[CustomShaderInlineMrtFail]\nscope = inline\n"
			<< "vs = fs_vs.hlsl\nps = mrt_ps.hlsl\ncull = none\n"
			<< "depth_enable = false\nstencil_enable = true\n"
			<< "stencil_front = equal keep keep keep\nstencil_back = equal keep keep keep\n"
			<< "stencil_ref = 9\ndraw = 3, 0\n"
			<< "[CustomShaderInlineMrtPass]\nscope = inline\n"
			<< "vs = fs_vs.hlsl\nps = mrt_ps.hlsl\ncull = none\n"
			<< "depth_enable = false\nstencil_enable = true\n"
			<< "stencil_front = equal keep keep keep\nstencil_back = equal keep keep keep\n"
			<< "stencil_ref = 5\ndraw = 3, 0\n"
			<< "[ShaderOverrideInlineMrt]\nhash = " << std::hex << gameMrtPsHash << std::dec << "\n"
			<< "handling = skip\n"
			<< "if $passRef == 1\n  run = CustomShaderInlineMrtPass\nelse\n  run = CustomShaderInlineMrtFail\nendif\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-36 load MRT+stencil inline ini");
		DX12HotPathState::Update();

		auto runMrt = [&](double passFlag) {
			MigotoCommandVmUtils::SetGlobal(L"$passRef", passFlag);
			const float zero[4] = { 0, 0, 0, 0 };
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtvH[0], zero, 0, nullptr);
			ctx.list->ClearRenderTargetView(rtvH[1], zero, 0, nullptr);
			ctx.list->ClearDepthStencilView(dsvH, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 5, 0, nullptr);
			ctx.list->OMSetRenderTargets(2, rtvH, FALSE, &dsvH);
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->SetGraphicsRootSignature(rs.Get());
			ctx.list->SetPipelineState(psoMrt.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();
		};

		runMrt(0.0);
		H7Require(readPxAt(rt0.Get(), 1, 1)[0] == 0 && readPxAt(rt1.Get(), 1, 1)[2] == 0,
			"H7-36 scope=inline stencil_ref=9 rejected against caller DSV stencil=5");

		runMrt(1.0);
		const auto p0 = readPxAt(rt0.Get(), 1, 1);
		const auto p1 = readPxAt(rt1.Get(), 1, 1);
		H7Require(p0[0] == 255 && p0[1] == 0 && p0[2] == 0 && p1[0] == 0 && p1[1] == 0 && p1[2] == 255,
			"H7-36 scope=inline stencil_ref=5 passed DSV test and wrote both MRT o0 (red) and o1 (blue)");
	}

	// 3. DrawIndexedInstanced (ib + vb0 + ReflectInputLayout) + scissor_enable = false bypassing tight caller scissor.
	{
		const std::array<float, 6> verts{ -1.0f, -1.0f, -1.0f, 3.0f, 3.0f, -1.0f };
		const std::array<uint16_t, 3> inds{ 0, 1, 2 };
		{
			std::ofstream f(dir / L"inline_vb.bin", std::ios::binary | std::ios::trunc);
			f.write(reinterpret_cast<const char *>(verts.data()), sizeof(verts));
		}
		{
			std::ofstream f(dir / L"inline_ib.bin", std::ios::binary | std::ios::trunc);
			f.write(reinterpret_cast<const char *>(inds.data()), sizeof(inds));
		}
		std::ostringstream ini;
		ini << "[Constants]\nglobal $runInline = 1\n"
			<< "[ResourceInlineVb]\ntype = Buffer\nstride = 8\nfilename = inline_vb.bin\n"
			<< "[ResourceInlineIb]\ntype = Buffer\nformat = R16_UINT\nfilename = inline_ib.bin\n"
			<< "[CustomShaderInlineIdxScissor]\nscope = inline\n"
			<< "vs = idx_vs.hlsl\nps = green_ps.hlsl\ncull = none\n"
			<< "scissor_enable = false\n"
			<< "vb0 = ResourceInlineVb\nib = ResourceInlineIb\n"
			<< "drawindexed = 3, 0, 0\n"
			<< "[ShaderOverrideInlineIdx]\nhash = " << std::hex << gamePsHash << std::dec << "\n"
			<< "if $runInline == 1\n"
			<< "  $runInline = 0\n"
			<< "  handling = skip\n"
			<< "  run = CustomShaderInlineIdxScissor\n"
			<< "endif\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-36 load indexed+scissor inline ini");
		DX12HotPathState::Update();

		const float zero[4] = { 0, 0, 0, 0 };
		const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT tightSc{ 0, 0, 1, 1 }; // Only pixel (0,0) unclipped for caller draw!
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH[0], zero, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH[0], FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &tightSc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(psoSingle.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		// Draw 1: inline DrawIndexedInstanced + scissor_enable=false paints full 4x4 green.
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw 2 (no RSSetScissorRects in between): normal game draw paints yellow ONLY at (0,0),
		// proving inline restored caller's tight scissor {0,0,1,1}.
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();

		const auto corner = readPxAt(rt0.Get(), 0, 0);
		const auto outside = readPxAt(rt0.Get(), 3, 3);
		H7Require(outside[0] == 0 && outside[1] == 255 && outside[2] == 0,
			"H7-36 scope=inline DrawIndexedInstanced + scissor_enable=false painted (3,3) green");
		H7Require(corner[0] == 255 && corner[1] == 255 && corner[2] == 0,
			"H7-36 caller draw after inline restored tight scissor (yellow at (0,0), clipped at (3,3))");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-36 WARP scope=inline parity test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-36-inline-custom-draw-parity\n");
}

void TestH737DxilInsertDeclarationsBindingParity(ID3D12Device *device)
{
	std::printf("RUN parity-h7-37-dxil-insert-declarations-binding\n");
	H7Require(device != nullptr, "H7-37 requires valid D3D12 device");

	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_37_dxil_binding";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / L"d3dx.ini";

	H7GpuContext ctx(device);

	// Helper to compile SM6 DXIL via DX12CustomShaderCompile::CompileReplacementDxil.
	const auto compileDxil = [&](const char *hlsl, const wchar_t *name, const char *target) {
		std::string diag;
		auto code = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
			std::string(hlsl), (dir / name).wstring(), target, diag);
		if (!code) {
			std::fprintf(stderr, "H7-37 compile %ls (%s) failed: %s\n", name, target, diag.c_str());
		}
		H7Require(bool(code), "H7-37 DXIL compile succeeded");
		return code;
	};

	const auto createUavBuffer = [&](UINT64 size) {
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = size;
		rd.Height = 1;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> buf;
		H7CheckHr(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&buf)), "H7-37 create UAV buffer");
		return buf;
	};

	const auto readBufferU32 = [&](ID3D12Resource *gpuBuf, UINT byteOffset = 0) -> uint32_t {
		ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 256);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { gpuBuf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b);
		ctx.list->CopyBufferRegion(rb.Get(), 0, gpuBuf, byteOffset, sizeof(uint32_t));
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		void *mapped = nullptr;
		const D3D12_RANGE rng{ 0, sizeof(uint32_t) };
		H7CheckHr(rb->Map(0, &rng, &mapped), "H7-37 map rb");
		const uint32_t val = *static_cast<const uint32_t *>(mapped);
		rb->Unmap(0, nullptr);
		return val;
	};

	// =========================================================================
	// Part 1: SM6 cs_6_0 with existing SRV t0 + embedded [RootSignature] ->
	// inject dcl_resource_texture1d (float,float,float,float) t120 and use ${iniparams_id}
	// =========================================================================
	{
		const char *csHlsl =
			"Buffer<uint> src : register(t0);\n"
			"RWByteAddressBuffer dst : register(u0);\n"
			"[RootSignature(\"DescriptorTable(SRV(t0)), UAV(u0)\")]\n"
			"[numthreads(1,1,1)]\n"
			"void main() {\n"
			"  dst.Store(0, src[0] + 17u);\n"
			"}\n";
		const auto csCode = compileDxil(csHlsl, L"cs_t0_u0.hlsl", "cs_6_0");

		ComPtr<ID3D12RootSignature> csRoot;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csCode.data, csCode.size, IID_PPV_ARGS(&csRoot)),
			"H7-37 csRoot from embedded RTS0");

		D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
		cpd.pRootSignature = csRoot.Get();
		cpd.CS = { csCode.data, csCode.size };
		ComPtr<ID3D12PipelineState> csPso;
		H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso)), "H7-37 csPso");
		auto *nativeCsPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get());

		const uint32_t srcInit = 5u;
		ComPtr<ID3D12Resource> srcBuf = CreateH7UploadBuffer(device, 256, nullptr);
		{
			void *p = nullptr;
			H7CheckHr(srcBuf->Map(0, nullptr, &p), "H7-37 map srcBuf");
			*static_cast<uint32_t *>(p) = srcInit;
			srcBuf->Unmap(0, nullptr);
		}
		ComPtr<ID3D12Resource> dstBuf = createUavBuffer(256);

		ComPtr<ID3D12DescriptorHeap> srvHeap;
		D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap)), "H7-37 srvHeap");
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R32_UINT;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = 1;
		ctx.wrappedDevice->CreateShaderResourceView(srcBuf.Get(), &srvDesc, srvHeap->GetCPUDescriptorHandleForHeapStart());

		const auto runCs = [&]() -> uint32_t {
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetComputeRootSignature(csRoot.Get());
			ctx.list->SetComputeRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetComputeRootUnorderedAccessView(1, dstBuf->GetGPUVirtualAddress());
			ctx.list->SetPipelineState(csPso.Get());
			ctx.list->Dispatch(1, 1, 1);
			ctx.ExecuteAndWait();
			return readBufferU32(dstBuf.Get());
		};

		// Baseline without regex: 5 + 17 = 22
		ReloadEmptyH7Ini(dir);
		H7Require(runCs() == 22u, "H7-37 Part 1 baseline cs_6_0 wrote 5 + 17 = 22");

		// Inject Texture1D<float4> IniParams at t120 using ${iniparams_id} (must resolve to rangeId 1 since t0 is rangeId 0!)
		WriteH7TextFile(iniPath,
			"[Constants]\n"
			"global $val = 100\n"
			"[ShaderRegexH737CsInject]\n"
			"shader_model = cs_6_0\n"
			"x0 = $val\n"
			"[ShaderRegexH737CsInject.Pattern]\n"
			"([ \\t]*%\\w+ = add i32 %\\w+, )17\n"
			"[ShaderRegexH737CsInject.Pattern.Replace]\n"
			"%h37 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ${iniparams_id}, i32 120, i1 false)\\n"
			"%r37 = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %h37, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\\n"
			"%f37 = extractvalue %dx.types.ResRet.f32 %r37, 0\\n"
			"%u37 = fptoui float %f37 to i32\\n"
			"${1}%u37\n"
			"[ShaderRegexH737CsInject.InsertDeclarations]\n"
			"dcl_resource_texture1d (float,float,float,float) t120\n");
		LoadH7Ini(iniPath, "H7-37 Part 1 load cs IniParams injection ini");
		const uint32_t got105 = runCs();
		if (got105 != 105u)
			std::fprintf(stderr, "H7-37 Part 1 got=%u expected=105\n", got105);
		H7Require(got105 == 105u, "H7-37 Part 1 cs_6_0 with existing t0 + embedded RTS0 read IniParams x0=100 -> 105");

		const auto selected = DX12ModGetReplacementPipelineState(nativeCsPso);
		H7Require(selected && selected->augmentedRootSignature && selected->shaders.back() && selected->shaders.back()->FromRegex(),
			"H7-37 Part 1 replacement PSO bound augmented root signature from regex patch");
		H7Require(DX12ValidateCachedDxilReplacement(
			{ static_cast<const uint8_t *>(csCode.data), csCode.size }, selected->shaders.back()->bytes, 120),
			"H7-37 Part 1 cached DXIL validator accepts signed IniParams-augmented patch");

		// Verify live IniParams update (x0 = 200 -> 205)
		MigotoCommandVmUtils::SetGlobal(L"$val", 200.0);
		H7Require(runCs() == 205u, "H7-37 Part 1 updated IniParams x0=200 -> 205");

		// Also verify execution on a D3D12_COMMAND_LIST_TYPE_COMPUTE queue (no PIXEL_SHADER_RESOURCE barrier error!)
		{
			ComPtr<ID3D12CommandQueue> compQueue;
			D3D12_COMMAND_QUEUE_DESC qd{};
			qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
			H7CheckHr(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&compQueue)), "H7-37 compute queue");
			ComPtr<ID3D12CommandAllocator> compAlloc;
			H7CheckHr(ctx.wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&compAlloc)),
				"H7-37 compute alloc");
			ComPtr<ID3D12GraphicsCommandList> compList;
			H7CheckHr(ctx.wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, compAlloc.Get(), nullptr,
				IID_PPV_ARGS(&compList)), "H7-37 compute list");
			MigotoCommandVmUtils::SetGlobal(L"$val", 300.0);
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
			compList->SetDescriptorHeaps(1, heaps);
			compList->SetComputeRootSignature(csRoot.Get());
			compList->SetComputeRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
			compList->SetComputeRootUnorderedAccessView(1, dstBuf->GetGPUVirtualAddress());
			compList->SetPipelineState(csPso.Get());
			compList->Dispatch(1, 1, 1);
			H7CheckHr(compList->Close(), "H7-37 close compute list");
			ID3D12CommandList *rawList[] = { DX12WrapperRuntimeUtils::UnwrapCommandList(compList.Get()) };
			compQueue->ExecuteCommandLists(1, rawList);
			ComPtr<ID3D12Fence> cf;
			H7CheckHr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cf)), "H7-37 compute fence");
			H7CheckHr(compQueue->Signal(cf.Get(), 1), "H7-37 compute signal");
			HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			H7CheckHr(cf->SetEventOnCompletion(1, ev), "H7-37 compute wait");
			WaitForSingleObject(ev, 5000);
			CloseHandle(ev);
			H7Require(readBufferU32(dstBuf.Get()) == 305u,
				"H7-37 Part 1 async COMPUTE queue executed IniParams Texture1D patch -> 305");
		}
	}

	// =========================================================================
	// Part 2: SM6 ps_6_0 with ZERO original resources (no !dx.resources at all)
	// Test BOTH dcl_resource_texture1d AND dcl_resource_buffer variants!
	// =========================================================================
	{
		const char *vsHlsl =
			"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
			"  float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? 3.0 : -1.0);\n"
			"  return float4(p, 0.0, 1.0);\n"
			"}\n";
		const char *psHlsl =
			"float4 main() : SV_Target {\n"
			"  return float4(1.0, 0.0, 0.0, 1.0);\n"
			"}\n";
		const auto vsCode = compileDxil(vsHlsl, L"vs_nores.hlsl", "vs_6_0");
		const auto psCode = compileDxil(psHlsl, L"ps_nores.hlsl", "ps_6_0");

		D3D12_ROOT_SIGNATURE_DESC emptyRs{};
		emptyRs.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
		ComPtr<ID3DBlob> rsBlob;
		H7CheckHr(D3D12SerializeRootSignature(&emptyRs, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr), "H7-37 empty RS");
		ComPtr<ID3D12RootSignature> emptyRoot;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&emptyRoot)), "H7-37 create emptyRoot");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
		gpd.pRootSignature = emptyRoot.Get();
		gpd.VS = { vsCode.data, vsCode.size };
		gpd.PS = { psCode.data, psCode.size };
		gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gpd.SampleMask = UINT_MAX;
		gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gpd.NumRenderTargets = 1;
		gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gpd.SampleDesc = { 1, 0 };
		ComPtr<ID3D12PipelineState> psPso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&psPso)), "H7-37 psPso");
		auto *nativePsPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(psPso.Get());

		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 4;
		rtDesc.Height = 4;
		rtDesc.DepthOrArraySize = 1;
		rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rtDesc.SampleDesc = { 1, 0 };
		rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
		ComPtr<ID3D12Resource> rt;
		H7CheckHr(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt)), "H7-37 rt");
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		D3D12_DESCRIPTOR_HEAP_DESC rhd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtvHeap)), "H7-37 rtvHeap");
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

		const auto drawAndReadPx = [&]() -> std::array<uint8_t, 4> {
			ctx.Reset();
			const float clr[4] = { 0, 0, 0, 0 };
			const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
			ctx.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->SetGraphicsRootSignature(emptyRoot.Get());
			ctx.list->SetPipelineState(psPso.Get());
			ctx.list->DrawInstanced(3, 1, 0, 0);
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b);
			ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 1024);
			D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
			D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
			dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
			ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &b);
			ctx.ExecuteAndWait();
			void *p = nullptr;
			const D3D12_RANGE rng{ 0, 1024 };
			H7CheckHr(rb->Map(0, &rng, &p), "H7-37 map rt rb");
			std::array<uint8_t, 4> px{};
			std::memcpy(px.data(), p, 4);
			rb->Unmap(0, nullptr);
			return px;
		};

		// 2a: Texture1D<float4> injected into resource-less ps_6_0
		WriteH7TextFile(iniPath,
			"[Constants]\n"
			"x0 = 0.0\n"
			"y0 = 1.0\n"
			"z0 = 0.5\n"
			"w0 = 1.0\n"
			"[ShaderRegexH737PsTex1D]\n"
			"shader_model = ps_6_0\n"
			"[ShaderRegexH737PsTex1D.Pattern]\n"
			"call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 0, float 1\\.000000e\\+00\\)[^\\n]*\\n"
			"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 1, float 0\\.000000e\\+00\\)[^\\n]*\\n"
			"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 2, float 0\\.000000e\\+00\\)[^\\n]*\n"
			"[ShaderRegexH737PsTex1D.Pattern.Replace]\n"
			"%h37p = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ${iniparams_id}, i32 120, i1 false)\\n"
			"%r37p = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %h37p, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\\n"
			"%c0 = extractvalue %dx.types.ResRet.f32 %r37p, 0\\n"
			"%c1 = extractvalue %dx.types.ResRet.f32 %r37p, 1\\n"
			"%c2 = extractvalue %dx.types.ResRet.f32 %r37p, 2\\n"
			"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %c0)\\n"
			"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %c1)\\n"
			"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %c2)\n"
			"[ShaderRegexH737PsTex1D.InsertDeclarations]\n"
			"dcl_resource_texture1d (float,float,float,float) t120\n");
		LoadH7Ini(iniPath, "H7-37 Part 2a load ps_6_0 Texture1D injection ini");
		const auto pxTex = drawAndReadPx();
		if (pxTex[0] != 0 || pxTex[1] != 255 || pxTex[2] < 126 || pxTex[2] > 129)
			std::fprintf(stderr, "H7-37 Part 2a got (%u,%u,%u,%u)\n", pxTex[0], pxTex[1], pxTex[2], pxTex[3]);
		H7Require(pxTex[0] == 0 && pxTex[1] == 255 && pxTex[2] >= 126 && pxTex[2] <= 129 && pxTex[3] == 255,
			"H7-37 Part 2a resource-less ps_6_0 injected Texture1D IniParams -> (0,255,128,255)");
		{
			const auto sel = DX12ModGetReplacementPipelineState(nativePsPso);
			H7Require(sel && sel->augmentedRootSignature && sel->shaders[4] &&
				DX12ValidateCachedDxilReplacement({ static_cast<const uint8_t *>(psCode.data), psCode.size },
					sel->shaders[4]->bytes, 120),
				"H7-37 Part 2a cached DXIL validation passes for resource-less ps_6_0 Texture1D injection");
		}

		// 2a-RP: Native D3D12 BeginRenderPass..EndRenderPass with fresh Texture1D IniParams values
		// (exercises deferred DEFAULT-heap Texture1D pre-submit upload + Bind failure fallback to GamePipeline)
		{
			ComPtr<ID3D12GraphicsCommandList4> list4;
			if (SUCCEEDED(ctx.list->QueryInterface(IID_PPV_ARGS(&list4))) && list4) {
				WriteH7TextFile(iniPath,
					"[Constants]\n"
					"x0 = 0.25\n"
					"y0 = 0.75\n"
					"z0 = 1.0\n"
					"w0 = 1.0\n"
					"[ShaderRegexH737PsTex1DRp]\n"
					"shader_model = ps_6_0\n"
					"[ShaderRegexH737PsTex1DRp.Pattern]\n"
					"call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 0, float 1\\.000000e\\+00\\)[^\\n]*\\n"
					"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 1, float 0\\.000000e\\+00\\)[^\\n]*\\n"
					"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 2, float 0\\.000000e\\+00\\)[^\\n]*\n"
					"[ShaderRegexH737PsTex1DRp.Pattern.Replace]\n"
					"%h37rp = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ${iniparams_id}, i32 120, i1 false)\\n"
					"%r37rp = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %h37rp, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\\n"
					"%c0 = extractvalue %dx.types.ResRet.f32 %r37rp, 0\\n"
					"%c1 = extractvalue %dx.types.ResRet.f32 %r37rp, 1\\n"
					"%c2 = extractvalue %dx.types.ResRet.f32 %r37rp, 2\\n"
					"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %c0)\\n"
					"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %c1)\\n"
					"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %c2)\n"
					"[ShaderRegexH737PsTex1DRp.InsertDeclarations]\n"
					"dcl_resource_texture1d (float,float,float,float) t120\n");
				LoadH7Ini(iniPath, "H7-37 Part 2a-RP load ps_6_0 Texture1D RenderPass ini");

				const auto drawInRenderPass = [&]() -> std::array<uint8_t, 4> {
					ctx.Reset();
					D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt{};
					rpRt.cpuDescriptor = rtvHeap->GetCPUDescriptorHandleForHeapStart();
					rpRt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
					rpRt.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
					rpRt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
					list4->BeginRenderPass(1, &rpRt, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
					const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
					const D3D12_RECT sc{ 0, 0, 4, 4 };
					ctx.list->RSSetViewports(1, &vp);
					ctx.list->RSSetScissorRects(1, &sc);
					ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
					ctx.list->SetGraphicsRootSignature(emptyRoot.Get());
					ctx.list->SetPipelineState(psPso.Get());
					ctx.list->DrawInstanced(3, 1, 0, 0);
					list4->EndRenderPass();

					D3D12_RESOURCE_BARRIER b{};
					b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
					ctx.list->ResourceBarrier(1, &b);
					ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 1024);
					D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
					D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
					dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
					ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
					std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
					ctx.list->ResourceBarrier(1, &b);
					ctx.ExecuteAndWait();
					void *p = nullptr;
					const D3D12_RANGE rng{ 0, 1024 };
					H7CheckHr(rb->Map(0, &rng, &p), "H7-37 map rp rt rb");
					std::array<uint8_t, 4> px{};
					std::memcpy(px.data(), p, 4);
					rb->Unmap(0, nullptr);
					return px;
				};

				const auto pxRp = drawInRenderPass();
				if (pxRp[0] < 62 || pxRp[0] > 66 || pxRp[1] < 189 || pxRp[1] > 193 || pxRp[2] != 255)
					std::fprintf(stderr, "H7-37 Part 2a-RP got (%u,%u,%u,%u)\n", pxRp[0], pxRp[1], pxRp[2], pxRp[3]);
				H7Require(pxRp[0] >= 62 && pxRp[0] <= 66 && pxRp[1] >= 189 && pxRp[1] <= 193 && pxRp[2] == 255 && pxRp[3] == 255,
					"H7-37 Part 2a-RP BeginRenderPass Texture1D IniParams pre-submit upload -> (64,191,255,255)");

				// Force Bind() failure: must safely revert to unaugmented GamePipeline (red 255,0,0,255) without TDR!
				DX12SetForceFailAugmentedRootBindForTest(true);
				const auto pxFallback = drawInRenderPass();
				DX12SetForceFailAugmentedRootBindForTest(false);
				H7Require(pxFallback[0] == 255 && pxFallback[1] == 0 && pxFallback[2] == 0 && pxFallback[3] == 255,
					"H7-37 Part 2a-RP augmented root Bind failure safely reverts to GamePipeline without TDR");

				const auto pxRecovered = drawInRenderPass();
				H7Require(pxRecovered[0] >= 62 && pxRecovered[0] <= 66 && pxRecovered[1] >= 189 && pxRecovered[1] <= 193 && pxRecovered[2] == 255,
					"H7-37 Part 2a-RP recovers patched PSO after Bind failure clears");

				// Discard first command list without submitting, then record a second command list hitting
				// the same cached Texture1D IniParams value: must still upload pre-submit and render cleanly!
				{
					ctx.Reset();
					const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
					const float clr[4] = { 0, 0, 0, 0 };
					ctx.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
					ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
					const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
					const D3D12_RECT sc{ 0, 0, 4, 4 };
					ctx.list->RSSetViewports(1, &vp);
					ctx.list->RSSetScissorRects(1, &sc);
					ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
					ctx.list->SetGraphicsRootSignature(emptyRoot.Get());
					ctx.list->SetPipelineState(psPso.Get());
					// Fresh IniParams value via reload so cache misses on the discarded list
					WriteH7TextFile(iniPath,
						"[Constants]\n"
						"x0 = 0.75\n"
						"y0 = 0.25\n"
						"z0 = 0.50\n"
						"w0 = 1.0\n"
						"[ShaderRegexH737PsTex1DRp]\n"
						"shader_model = ps_6_0\n"
						"[ShaderRegexH737PsTex1DRp.Pattern]\n"
						"call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 0, float 1\\.000000e\\+00\\)[^\\n]*\\n"
						"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 1, float 0\\.000000e\\+00\\)[^\\n]*\\n"
						"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 2, float 0\\.000000e\\+00\\)[^\\n]*\n"
						"[ShaderRegexH737PsTex1DRp.Pattern.Replace]\n"
						"%h37rp = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ${iniparams_id}, i32 120, i1 false)\\n"
						"%r37rp = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %h37rp, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\\n"
						"%c0 = extractvalue %dx.types.ResRet.f32 %r37rp, 0\\n"
						"%c1 = extractvalue %dx.types.ResRet.f32 %r37rp, 1\\n"
						"%c2 = extractvalue %dx.types.ResRet.f32 %r37rp, 2\\n"
						"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %c0)\\n"
						"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %c1)\\n"
						"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %c2)\n"
						"[ShaderRegexH737PsTex1DRp.InsertDeclarations]\n"
						"dcl_resource_texture1d (float,float,float,float) t120\n");
					LoadH7Ini(iniPath, "H7-37 Part 2a-RP discard-CL fresh Texture1D value");
					ctx.list->SetPipelineState(psPso.Get());
					ctx.list->DrawInstanced(3, 1, 0, 0);
					// Deliberately close & reset without executing!
					H7CheckHr(ctx.list->Close(), "H7-37 close discarded list");
					const auto pxAfterDiscard = drawInRenderPass();
					H7Require(pxAfterDiscard[0] >= 189 && pxAfterDiscard[0] <= 193 &&
						pxAfterDiscard[1] >= 62 && pxAfterDiscard[1] <= 66 &&
						pxAfterDiscard[2] >= 126 && pxAfterDiscard[2] <= 130,
						"H7-37 Part 2a-RP discarded CL does not leave cached Texture1D unuploaded -> (191,64,128,255)");
				}
			}
		}

		// 2a-EP: CustomShader scope=caller + ps_epilogue (.dxilp) with auto_unpremultiply & IB isolation
		{
			const char *premulPsHlsl =
				"cbuffer C : register(b0) { float4 baseAndAlpha; };\n"
				"float4 main() : SV_Target {\n"
				"  float3 unpremul = baseAndAlpha.rgb;\n"
				"  float a = baseAndAlpha.a;\n"
				"  return float4(unpremul * a, a);\n"
				"}\n";
			const auto premulPsCode = compileDxil(premulPsHlsl, L"ps_premul.hlsl", "ps_6_0");

			D3D12_ROOT_PARAMETER cbvParam{};
			cbvParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			cbvParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
			cbvParam.Constants = { 0, 0, 4 };
			D3D12_ROOT_SIGNATURE_DESC cbvRsDesc{ 1, &cbvParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			ComPtr<ID3DBlob> cbvRsBlob;
			H7CheckHr(D3D12SerializeRootSignature(&cbvRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &cbvRsBlob, nullptr), "H7-37 cbv RS");
			ComPtr<ID3D12RootSignature> cbvRoot;
			H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, cbvRsBlob->GetBufferPointer(), cbvRsBlob->GetBufferSize(),
				IID_PPV_ARGS(&cbvRoot)), "H7-37 create cbvRoot");

			auto premulGpd = gpd;
			premulGpd.pRootSignature = cbvRoot.Get();
			premulGpd.PS = { premulPsCode.data, premulPsCode.size };
			ComPtr<ID3D12PipelineState> premulPso;
			H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&premulGpd, IID_PPV_ARGS(&premulPso)), "H7-37 premulPso");

			// Activate IA buffer tracking before creating/mapping test index buffers so DX12HashIaBufferContentView resolves CPU data.
			WriteH7TextFile(iniPath, "[TextureOverrideWarmupIa]\nhash = 12345678\nmatch_indexed_draw = 1\n");
			LoadH7Ini(iniPath, "H7-37 Part 2a-EP warmup IA tracking");

			// Index buffer A (6 indices = 12 bytes, matched by TextureOverride) and Index buffer B (12 indices = 24 bytes, unmatched!)
			const uint16_t ibDataA[6] = { 0, 1, 2, 0, 2, 1 };
			const uint16_t ibDataB[12] = { 0, 1, 2, 1, 2, 0, 0, 1, 2, 0, 1, 2 };
			D3D12_HEAP_PROPERTIES upHeap{ D3D12_HEAP_TYPE_UPLOAD };
			D3D12_RESOURCE_DESC ibDescA{};
			ibDescA.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			ibDescA.Width = sizeof(ibDataA);
			ibDescA.Height = 1;
			ibDescA.DepthOrArraySize = 1;
			ibDescA.MipLevels = 1;
			ibDescA.SampleDesc = { 1, 0 };
			ibDescA.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			D3D12_RESOURCE_DESC ibDescB = ibDescA;
			ibDescB.Width = sizeof(ibDataB);
			ComPtr<ID3D12Resource> ibResA, ibResB;
			H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &ibDescA,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ibResA)), "H7-37 ibResA");
			H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &ibDescB,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ibResB)), "H7-37 ibResB");
			void *mapped = nullptr;
			H7CheckHr(ibResA->Map(0, nullptr, &mapped), "map ibA");
			std::memcpy(mapped, ibDataA, sizeof(ibDataA));
			ibResA->Unmap(0, nullptr);
			H7CheckHr(ibResB->Map(0, nullptr, &mapped), "map ibB");
			std::memcpy(mapped, ibDataB, sizeof(ibDataB));
			ibResB->Unmap(0, nullptr);

			const uint32_t ibHashA = DX12HashIaBufferContentView(
				ibResA->GetGPUVirtualAddress(), sizeof(ibDataA), 0, DXGI_FORMAT_R16_UINT, 0);
			H7Require(ibHashA != 0, "H7-37 Part 2a-EP ibHashA resolved non-zero");
			char hashBuf[16]{};
			std::snprintf(hashBuf, sizeof(hashBuf), "%08x", ibHashA);

			const auto epiloguePath = dir / L"flag_epilogue.dxilp";
			WriteH7TextFile(epiloguePath,
				"; PB_DXIL_EPILOGUE_V1\n"
				"uses_iniparams_buffer = 1\n"
				"space = auto_unpremultiply\n"
				"declare = declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32, %dx.types.Handle, i32, i32) nounwind readonly\n"
				"out_r = %pb_ep_r\n"
				"out_g = %pb_ep_g\n"
				"out_b = %pb_ep_b\n"
				"out_a = ${in_a}\n"
				"[Body]\n"
				"%pb_ep_p54 = call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle ${iniparams_handle}, i32 54, i32 undef)\n"
				"%pb_ep_dr = extractvalue %dx.types.ResRet.f32 %pb_ep_p54, 0\n"
				"%pb_ep_dg = extractvalue %dx.types.ResRet.f32 %pb_ep_p54, 1\n"
				"%pb_ep_db = extractvalue %dx.types.ResRet.f32 %pb_ep_p54, 2\n"
				"%pb_ep_r = fadd fast float ${in_r}, %pb_ep_dr\n"
				"%pb_ep_g = fadd fast float ${in_g}, %pb_ep_dg\n"
				"%pb_ep_b = fadd fast float ${in_b}, %pb_ep_db\n");

			{
				std::vector<uint8_t> directPatched;
				std::string directDiag;
				const bool epOk = DX12ApplyDxilPsEpilogueFile(
					{ static_cast<const uint8_t *>(premulPsCode.data), premulPsCode.size },
					epiloguePath.wstring(), 120, directPatched, directDiag);
				if (!epOk)
					std::fprintf(stderr, "H7-37 Part 2a-EP DX12ApplyDxilPsEpilogueFile failed: %s\n", directDiag.c_str());
				H7Require(epOk && !directPatched.empty(),
					"H7-37 Part 2a-EP DX12ApplyDxilPsEpilogueFile produces retail-signed patched DXIL");
			}

			WriteH7TextFile(iniPath,
				std::string("[TextureOverrideFlagEp]\n") +
				"hash = " + hashBuf + "\n"
				"match_indexed_draw = 1\n"
				"match_first_index = 0\n"
				"match_index_count = 3\n"
				"handling = skip\n"
				"x54 = 0.50\n"
				"y54 = 0.00\n"
				"z54 = -0.60\n"
				"w54 = 0.00\n"
				"run = CustomShaderFlagCallerEp\n"
				"x54 = 0\n"
				"z54 = 0\n"
				"[CustomShaderFlagCallerEp]\n"
				"scope = caller\n"
				"ps_epilogue = flag_epilogue.dxilp\n"
				"drawindexed = 3, 0, 0\n");
			LoadH7Ini(iniPath, "H7-37 Part 2a-EP load caller ps_epilogue ini");

			const auto drawWithIb = [&](ID3D12Resource *ibRes, UINT ibByteSize) -> std::array<uint8_t, 4> {
				ctx.Reset();
				const float clr[4] = { 0, 0, 0, 0 };
				const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
				ctx.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
				ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
				const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
				const D3D12_RECT sc{ 0, 0, 4, 4 };
				ctx.list->RSSetViewports(1, &vp);
				ctx.list->RSSetScissorRects(1, &sc);
				ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				ctx.list->SetGraphicsRootSignature(cbvRoot.Get());
				const float c[4] = { 0.10f, 0.20f, 0.80f, 0.50f };
				ctx.list->SetGraphicsRoot32BitConstants(0, 4, c, 0);
				ctx.list->SetPipelineState(premulPso.Get());
				D3D12_INDEX_BUFFER_VIEW ibv{ ibRes->GetGPUVirtualAddress(), ibByteSize, DXGI_FORMAT_R16_UINT };
				ctx.list->IASetIndexBuffer(&ibv);
				ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
					D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
				ctx.list->ResourceBarrier(1, &b);
				ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 1024);
				D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
				D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
				dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
				ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
				std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
				ctx.list->ResourceBarrier(1, &b);
				ctx.ExecuteAndWait();
				void *p = nullptr;
				const D3D12_RANGE rng{ 0, 1024 };
				H7CheckHr(rb->Map(0, &rng, &p), "H7-37 map ep rt rb");
				std::array<uint8_t, 4> px{};
				std::memcpy(px.data(), p, 4);
				rb->Unmap(0, nullptr);
				return px;
			};

			// Matched IB A: unpremul (0.10,0.20,0.80) + (0.50,0.00,-0.60) = (0.60,0.20,0.20) * alpha(0.50) = (0.30,0.10,0.10,0.50) -> ~(77,26,26,128)
			const auto pxTinted = drawWithIb(ibResA.Get(), sizeof(ibDataA));
			if (pxTinted[0] < 74 || pxTinted[0] > 79 || pxTinted[1] < 23 || pxTinted[1] > 28 || pxTinted[2] < 23 || pxTinted[2] > 28)
				std::fprintf(stderr, "H7-37 Part 2a-EP tinted got (%u,%u,%u,%u)\n", pxTinted[0], pxTinted[1], pxTinted[2], pxTinted[3]);
			H7Require(pxTinted[0] >= 74 && pxTinted[0] <= 79 &&
				pxTinted[1] >= 23 && pxTinted[1] <= 28 &&
				pxTinted[2] >= 23 && pxTinted[2] <= 28 &&
				pxTinted[3] >= 126 && pxTinted[3] <= 129,
				"H7-37 Part 2a-EP caller ps_epilogue auto-unpremultiplies RGB before tinting and re-premultiplies -> (77,26,26,128)");

			// Unmatched IB B on the SAME native PSO must remain completely untinted: (0.05,0.10,0.40,0.50) -> ~(13,26,102,128)
			const auto pxUntinted = drawWithIb(ibResB.Get(), sizeof(ibDataB));
			if (pxUntinted[0] < 11 || pxUntinted[0] > 15 || pxUntinted[2] < 100 || pxUntinted[2] > 104)
				std::fprintf(stderr, "H7-37 Part 2a-EP untinted got (%u,%u,%u,%u)\n", pxUntinted[0], pxUntinted[1], pxUntinted[2], pxUntinted[3]);
			H7Require(pxUntinted[0] >= 11 && pxUntinted[0] <= 15 &&
				pxUntinted[1] >= 23 && pxUntinted[1] <= 28 &&
				pxUntinted[2] >= 100 && pxUntinted[2] <= 104 &&
				pxUntinted[3] >= 126 && pxUntinted[3] <= 129,
				"H7-37 Part 2a-EP caller ps_epilogue isolates derived PSO by IB without polluting native PSO");

			// 2a-EP-Bindless: Reproduces a >2048-slot bindless SRV table bound near the end of a large
			// CBV_SRV_UAV heap (16384-descriptor range bound at baseIndex = 12000 -> end > 2048 and
			// baseIndex + rangeCount > capacity), combined with BOTH `ps-t0 = ResourceCustomCrest`
			// (ModDrawSrvLegacy descriptor_mirror) AND `ps_epilogue` (Root CBV b0, space120) inside a
			// native D3D12 RenderPass, across ps_6_0 and ps_6_6!
			{
				WriteH7SolidRgbaDds(dir / L"custom_crest.dds", 51, 102, 26, 128); // ~(0.20, 0.40, 0.10, 0.50)

				// Create vanilla t0 texture: (26, 51, 204, 128) -> ~(0.10, 0.20, 0.80, 0.50)
				D3D12_RESOURCE_DESC texDesc{};
				texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				texDesc.Width = 1;
				texDesc.Height = 1;
				texDesc.DepthOrArraySize = 1;
				texDesc.MipLevels = 1;
				texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				texDesc.SampleDesc = { 1, 0 };
				D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
				ComPtr<ID3D12Resource> vanillaTex;
				H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&vanillaTex)), "H7-37 vanillaTex");
				ComPtr<ID3D12Resource> texUpload;
				D3D12_RESOURCE_DESC upDesc = ibDescA;
				upDesc.Width = 256;
				H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&texUpload)), "H7-37 texUpload");
				void *upPtr = nullptr;
				H7CheckHr(texUpload->Map(0, nullptr, &upPtr), "map texUpload");
				const uint8_t vanillaPx[4] = { 26, 51, 204, 128 };
				std::memset(upPtr, 0, 256);
				std::memcpy(upPtr, vanillaPx, 4);
				texUpload->Unmap(0, nullptr);
				{
					ctx.Reset();
					D3D12_TEXTURE_COPY_LOCATION dstL{ vanillaTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
					D3D12_TEXTURE_COPY_LOCATION srcL{ texUpload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
					srcL.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256 };
					ctx.list->CopyTextureRegion(&dstL, 0, 0, 0, &srcL, nullptr);
					D3D12_RESOURCE_BARRIER tb{};
					tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					tb.Transition = { vanillaTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
					ctx.list->ResourceBarrier(1, &tb);
					ctx.ExecuteAndWait();
				}

				static constexpr UINT kBindlessHeapSlots = 16384;
				static constexpr UINT kBindlessBaseIndex = 12000;
				D3D12_DESCRIPTOR_HEAP_DESC bigHeapDesc{};
				bigHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				bigHeapDesc.NumDescriptors = kBindlessHeapSlots;
				bigHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
				ComPtr<ID3D12DescriptorHeap> bigHeap;
				H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&bigHeapDesc, IID_PPV_ARGS(&bigHeap)), "H7-37 bigHeap");
				const UINT srvStride = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				D3D12_CPU_DESCRIPTOR_HANDLE t0Cpu = bigHeap->GetCPUDescriptorHandleForHeapStart();
				t0Cpu.ptr += SIZE_T(kBindlessBaseIndex) * srvStride;
				D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srvDesc.Texture2D.MipLevels = 1;
				ctx.wrappedDevice->CreateShaderResourceView(vanillaTex.Get(), &srvDesc, t0Cpu);

				D3D12_DESCRIPTOR_RANGE1 bigRange{};
				bigRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				bigRange.NumDescriptors = kBindlessHeapSlots; // 16384 > 2048!
				bigRange.BaseShaderRegister = 0;
				bigRange.RegisterSpace = 0;
				bigRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
				bigRange.OffsetInDescriptorsFromTableStart = 0;
				D3D12_ROOT_PARAMETER1 bigRp{};
				bigRp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				bigRp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				bigRp.DescriptorTable = { 1, &bigRange };
				D3D12_VERSIONED_ROOT_SIGNATURE_DESC bigRsDesc{};
				bigRsDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
				bigRsDesc.Desc_1_1.NumParameters = 1;
				bigRsDesc.Desc_1_1.pParameters = &bigRp;
				bigRsDesc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
				ComPtr<ID3DBlob> bigRsBlob, bigRsErr;
				H7CheckHr(D3D12SerializeVersionedRootSignature(&bigRsDesc, &bigRsBlob, &bigRsErr), "H7-37 serialize bigRs");
				ComPtr<ID3D12RootSignature> bigRoot;
				H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, bigRsBlob->GetBufferPointer(), bigRsBlob->GetBufferSize(),
					IID_PPV_ARGS(&bigRoot)), "H7-37 create bigRoot");

				const char *bindlessPremulPsHlsl =
					"Texture2D<float4> gTex0 : register(t0);\n"
					"float4 main() : SV_Target {\n"
					"  float4 s = gTex0.Load(int3(0, 0, 0));\n"
					"  return float4(s.rgb * s.a, s.a);\n"
					"}\n";

				WriteH7TextFile(iniPath,
					std::string("[ResourceCustomCrest]\nfilename = custom_crest.dds\n") +
					"[TextureOverrideFlagEpBindless]\n"
					"hash = " + hashBuf + "\n"
					"match_indexed_draw = 1\n"
					"match_first_index = 0\n"
					"match_index_count = 3\n"
					"handling = skip\n"
					"ps-t0 = ResourceCustomCrest\n"
					"x54 = 0.50\n"
					"y54 = 0.00\n"
					"z54 = 0.30\n"
					"w54 = 0.00\n"
					"run = CustomShaderFlagCallerEpBindless\n"
					"x54 = 0\n"
					"z54 = 0\n"
					"[CustomShaderFlagCallerEpBindless]\n"
					"scope = caller\n"
					"ps_epilogue = flag_epilogue.dxilp\n"
					"drawindexed = 3, 0, 0\n");
				LoadH7Ini(iniPath, "H7-37 Part 2a-EP-Bindless load ps-t0 + ps_epilogue ini");

				D3D12_FEATURE_DATA_SHADER_MODEL smCheck{ D3D_SHADER_MODEL_6_6 };
				const bool supportsSm66 = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &smCheck, sizeof(smCheck))) &&
					smCheck.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
				const std::vector<const char *> psProfiles = supportsSm66 ?
					std::vector<const char *>{ "ps_6_0", "ps_6_6" } : std::vector<const char *>{ "ps_6_0" };

				for (const char *profile : psProfiles) {
					const auto blPsCode = compileDxil(bindlessPremulPsHlsl, L"ps_bindless_premul.hlsl", profile);
					auto blGpd = gpd;
					blGpd.pRootSignature = bigRoot.Get();
					blGpd.PS = { blPsCode.data, blPsCode.size };
					ComPtr<ID3D12PipelineState> blPso;
					H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&blGpd, IID_PPV_ARGS(&blPso)), "H7-37 blPso");

					const auto drawBindlessInRenderPass = [&](ID3D12Resource *ibRes, UINT ibByteSize) -> std::array<uint8_t, 4> {
						ctx.Reset();
						ComPtr<ID3D12GraphicsCommandList4> list4;
						(void)ctx.list.As(&list4);
						const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
						if (list4) {
							D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt{};
							rpRt.cpuDescriptor = rtv;
							rpRt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
							rpRt.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
							rpRt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
							list4->BeginRenderPass(1, &rpRt, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
						} else {
							const float clr[4] = { 0, 0, 0, 0 };
							ctx.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
							ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
						}
						const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
						const D3D12_RECT sc{ 0, 0, 4, 4 };
						ctx.list->RSSetViewports(1, &vp);
						ctx.list->RSSetScissorRects(1, &sc);
						ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
						ID3D12DescriptorHeap *heaps[] = { bigHeap.Get() };
						ctx.list->SetDescriptorHeaps(1, heaps);
						ctx.list->SetGraphicsRootSignature(bigRoot.Get());
						D3D12_GPU_DESCRIPTOR_HANDLE t0Gpu = bigHeap->GetGPUDescriptorHandleForHeapStart();
						t0Gpu.ptr += UINT64(kBindlessBaseIndex) * srvStride;
						ctx.list->SetGraphicsRootDescriptorTable(0, t0Gpu);
						ctx.list->SetPipelineState(blPso.Get());
						D3D12_INDEX_BUFFER_VIEW ibv{ ibRes->GetGPUVirtualAddress(), ibByteSize, DXGI_FORMAT_R16_UINT };
						ctx.list->IASetIndexBuffer(&ibv);
						ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
						if (list4)
							list4->EndRenderPass();

						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
							D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
						ctx.list->ResourceBarrier(1, &b);
						ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 1024);
						D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
						D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
						dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
						ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
						std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
						ctx.list->ResourceBarrier(1, &b);
						ctx.ExecuteAndWait();
						void *p = nullptr;
						const D3D12_RANGE rng{ 0, 1024 };
						H7CheckHr(rb->Map(0, &rng, &p), "H7-37 map bindless ep rt rb");
						std::array<uint8_t, 4> px{};
						std::memcpy(px.data(), p, 4);
						rb->Unmap(0, nullptr);
						return px;
					};

					// Matched IB A: custom_crest (0.20, 0.40, 0.10, a=0.50) + epilogue (0.50, 0.00, 0.30)
					// = (0.70, 0.40, 0.40) * 0.50 = (0.35, 0.20, 0.20, 0.50) -> ~(89, 51, 51, 128)
					const auto pxBlMod = drawBindlessInRenderPass(ibResA.Get(), sizeof(ibDataA));
					if (pxBlMod[0] < 86 || pxBlMod[0] > 93 || pxBlMod[1] < 48 || pxBlMod[1] > 54 || pxBlMod[2] < 48 || pxBlMod[2] > 54) {
						std::fprintf(stderr, "H7-37 Part 2a-EP-Bindless (%s) mod got (%u,%u,%u,%u)\n",
							profile, pxBlMod[0], pxBlMod[1], pxBlMod[2], pxBlMod[3]);
					}
					H7Require(pxBlMod[0] >= 86 && pxBlMod[0] <= 93 &&
						pxBlMod[1] >= 48 && pxBlMod[1] <= 54 &&
						pxBlMod[2] >= 48 && pxBlMod[2] <= 54 &&
						pxBlMod[3] >= 126 && pxBlMod[3] <= 130,
						"H7-37 Part 2a-EP-Bindless >2048 bindless heap applies BOTH ps-t0 custom texture AND Root CBV ps_epilogue inside RenderPass");

					// Unmatched IB B: vanillaTex (0.10, 0.20, 0.80, a=0.50) premul -> (0.05, 0.10, 0.40, 0.50) -> ~(13, 26, 102, 128)
					const auto pxBlOrig = drawBindlessInRenderPass(ibResB.Get(), sizeof(ibDataB));
					if (pxBlOrig[0] < 10 || pxBlOrig[0] > 16 || pxBlOrig[2] < 99 || pxBlOrig[2] > 105) {
						std::fprintf(stderr, "H7-37 Part 2a-EP-Bindless (%s) orig got (%u,%u,%u,%u)\n",
							profile, pxBlOrig[0], pxBlOrig[1], pxBlOrig[2], pxBlOrig[3]);
					}
					H7Require(pxBlOrig[0] >= 10 && pxBlOrig[0] <= 16 &&
						pxBlOrig[1] >= 23 && pxBlOrig[1] <= 28 &&
						pxBlOrig[2] >= 99 && pxBlOrig[2] <= 105 &&
						pxBlOrig[3] >= 126 && pxBlOrig[3] <= 130,
						"H7-37 Part 2a-EP-Bindless unmatched IB restores vanilla texture and native PSO cleanly");
				}

				// 2a-EP-RetailIldnAndSymbolDedup: Verify retail DXIL containers containing an ILDN debug-name
				// part and attribute-group declarations (`declare float @dx.op.binary.f32(...) #0`) splice
				// cleanly with .dxilp epilogues declaring `nounwind readnone` prototypes.
				{
					const char *retailLikePsHlsl =
						"Texture2D<float4> gTex0 : register(t0);\n"
						"cbuffer G0 : register(b0) { float4 gScale; };\n"
						"float4 main() : SV_Target {\n"
						"  float4 s = max(gTex0.Load(int3(0, 0, 0)), 0.0) * max(gScale, 0.5);\n"
						"  return float4(s.rgb * s.a, s.a);\n"
						"}\n";
					// Compile with -Zs so DXC emits an ILDN (shader debug name) part and #0/#1/#2 attribute groups,
					// matching retail DXIL containers.
					ComPtr<IDxcUtils> dxcUtils;
					ComPtr<IDxcCompiler3> dxcComp;
					const auto dxcFactory = DX12DxilToolFactory();
					H7Require(dxcFactory && SUCCEEDED(dxcFactory(CLSID_DxcUtils, IID_PPV_ARGS(&dxcUtils))) &&
						SUCCEEDED(dxcFactory(CLSID_DxcCompiler, IID_PPV_ARGS(&dxcComp))), "H7-37 dxc compiler3");
					DxcBuffer srcBuf{ retailLikePsHlsl, std::strlen(retailLikePsHlsl), DXC_CP_UTF8 };
					LPCWSTR args[] = { L"retail_ildn.hlsl", L"-E", L"main", L"-T", L"ps_6_0", L"-O3", L"-Zs", L"-Qstrip_reflect" };
					ComPtr<IDxcResult> compRes;
					H7CheckHr(dxcComp->Compile(&srcBuf, args, _countof(args), nullptr, IID_PPV_ARGS(&compRes)), "H7-37 compile -Zs");
					ComPtr<IDxcBlob> retailBlob;
					H7CheckHr(compRes->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&retailBlob), nullptr), "H7-37 get -Zs object");

					const auto dupDeclEpPath = dir / L"dup_decl_epilogue.dxilp";
					WriteH7TextFile(dupDeclEpPath,
						"; PB_DXIL_EPILOGUE_V1\n"
						"uses_iniparams_buffer = 1\n"
						"space = auto_unpremultiply\n"
						"declare = declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32, %dx.types.Handle, i32, i32) nounwind readonly\n"
						"declare = declare float @dx.op.binary.f32(i32, float, float) nounwind readnone\n"
						"declare = declare float @dx.op.unary.f32(i32, float) nounwind readnone\n"
						"declare = declare float @dx.op.tertiary.f32(i32, float, float, float) nounwind readnone\n"
						"out_r = %pb_ep_r\n"
						"out_g = %pb_ep_g\n"
						"out_b = ${in_b}\n"
						"out_a = ${in_a}\n"
						"[Body]\n"
						"%pb_ep_p54 = call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle ${iniparams_handle}, i32 54, i32 undef)\n"
						"%pb_ep_dr = extractvalue %dx.types.ResRet.f32 %pb_ep_p54, 0\n"
						"%pb_ep_r0 = call float @dx.op.binary.f32(i32 35, float ${in_r}, float 0.000000e+00)\n"
						"%pb_ep_r = call float @dx.op.tertiary.f32(i32 46, float %pb_ep_r0, float 1.000000e+00, float %pb_ep_dr)\n"
						"%pb_ep_g = call float @dx.op.unary.f32(i32 7, float ${in_g})\n");

					std::vector<uint8_t> patchedRetail;
					std::string retailDiag;
					const std::span<const uint8_t> origSpan(
						static_cast<const uint8_t *>(retailBlob->GetBufferPointer()), retailBlob->GetBufferSize());
					const bool retailOk = DX12ApplyDxilPsEpilogueFile(
						origSpan, dupDeclEpPath.wstring(), 120, patchedRetail, retailDiag);
					if (!retailOk)
						std::fprintf(stderr, "H7-37 2a-EP-RetailIldn failed: %s\n", retailDiag.c_str());
					UINT detReg = 999;
					bool detBuf = true, detRootCbv = false;
					H7Require(retailOk && !patchedRetail.empty() &&
						DX12ShaderDetectIniParams(patchedRetail.data(), patchedRetail.size(), 120, &detReg, &detBuf, &detRootCbv) &&
						detRootCbv && !detBuf && detReg == 0u &&
						DX12ValidateCachedDxilReplacement(origSpan, patchedRetail, 120),
						"H7-37 2a-EP-RetailIldn -Zs -Qstrip_reflect container with #0 declares splices & validates cleanly as Root CBV");

					// 2a-EP-MidShaderUvMaskAndRgbaSample: Verify generic mid-shader UV _ST override (`tex_uv_st_override`),
					// single-channel icb mask override (`tex_mask_override`), and `${tex3_r/g/b/a}` full-color RGBA sample
					// splicing on SM 6.0..6.6 WARP GPU execution.
					{
						const auto fullArtEpPath = dir / L"full_art_star_epilogue.dxilp";
						WriteH7TextFile(fullArtEpPath,
							"; PB_DXIL_EPILOGUE_V1\n"
							"uses_iniparams_buffer = 1\n"
							"space = auto_unpremultiply\n"
							"tex_sample_slot = 3\n"
							"tex_uv_st_override = slot=3, cond_slot=55, cond_comp=1, cond_op=ogt, cond_val=1.500000e+00, uv_slot=76\n"
							"tex_mask_override = slot=3, cond_slot=55, cond_comp=1, cond_op=ogt, cond_val=1.500000e+00, src_comp=3\n"
							"declare = declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32, %dx.types.Handle, i32, i32) nounwind readonly\n"
							"out_r = %pb_ep_or\n"
							"out_g = %pb_ep_og\n"
							"out_b = %pb_ep_ob\n"
							"out_a = ${in_a}\n"
							"[Body]\n"
							"%pb_ep_p54 = call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle ${iniparams_handle}, i32 54, i32 undef)\n"
							"%pb_ep_tr = extractvalue %dx.types.ResRet.f32 %pb_ep_p54, 0\n"
							"%pb_ep_tg = extractvalue %dx.types.ResRet.f32 %pb_ep_p54, 1\n"
							"%pb_ep_tb = extractvalue %dx.types.ResRet.f32 %pb_ep_p54, 2\n"
							"%pb_ep_p55 = call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle ${iniparams_handle}, i32 55, i32 undef)\n"
							"%pb_ep_xon = extractvalue %dx.types.ResRet.f32 %pb_ep_p55, 0\n"
							"%pb_ep_ymode = extractvalue %dx.types.ResRet.f32 %pb_ep_p55, 1\n"
							"%pb_ep_zgain = extractvalue %dx.types.ResRet.f32 %pb_ep_p55, 2\n"
							"%pb_ep_is_art = fcmp fast ogt float %pb_ep_ymode, 1.500000e+00\n"
							"%pb_ep_is_tint = fcmp fast ogt float %pb_ep_xon, 5.000000e-01\n"
							"%pb_ep_ar = fmul fast float ${tex3_r}, %pb_ep_zgain\n"
							"%pb_ep_ag = fmul fast float ${tex3_g}, %pb_ep_zgain\n"
							"%pb_ep_ab = fmul fast float ${tex3_b}, %pb_ep_zgain\n"
							"%pb_ep_cr = select i1 %pb_ep_is_tint, float %pb_ep_tr, float ${in_r}\n"
							"%pb_ep_cg = select i1 %pb_ep_is_tint, float %pb_ep_tg, float ${in_g}\n"
							"%pb_ep_cb = select i1 %pb_ep_is_tint, float %pb_ep_tb, float ${in_b}\n"
							"%pb_ep_or = select i1 %pb_ep_is_art, float %pb_ep_ar, float %pb_ep_cr\n"
							"%pb_ep_og = select i1 %pb_ep_is_art, float %pb_ep_ag, float %pb_ep_cg\n"
							"%pb_ep_ob = select i1 %pb_ep_is_art, float %pb_ep_ab, float %pb_ep_cb\n");

						// Build a 2x1 RGBA8 texture for t3:
						// Texel 0 (u=0.25): (R=204 [0.80], G=0, B=0, A=0) -> non-zero red background with ZERO alpha!
						// Texel 1 (u=0.75): (R=230 [0.90], G=179 [0.70], B=77 [0.30], A=128 [0.50]) -> crimson/gold crest with 0.50 alpha!
						D3D12_RESOURCE_DESC artDesc{};
						artDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
						artDesc.Width = 2;
						artDesc.Height = 1;
						artDesc.DepthOrArraySize = 1;
						artDesc.MipLevels = 1;
						artDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
						artDesc.SampleDesc.Count = 1;
						const D3D12_HEAP_PROPERTIES defHp{ D3D12_HEAP_TYPE_DEFAULT };
						ComPtr<ID3D12Resource> artTex;
						H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &artDesc,
							D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&artTex)), "H7-37 create artTex");
						ComPtr<ID3D12Resource> artUpload;
						D3D12_RESOURCE_DESC upResDesc = ibDescA;
						upResDesc.Width = 512;
						H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upResDesc,
							D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&artUpload)), "H7-37 create artUpload");
						{
							void *upPtr = nullptr;
							H7CheckHr(artUpload->Map(0, nullptr, &upPtr), "H7-37 map artUpload");
							std::memset(upPtr, 0, 512);
							const uint8_t texels[8] = {
								204, 0, 0, 0,
								230, 179, 77, 128
							};
							std::memcpy(upPtr, texels, sizeof(texels));
							artUpload->Unmap(0, nullptr);
							ctx.Reset();
							D3D12_TEXTURE_COPY_LOCATION dstL{ artTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
							D3D12_TEXTURE_COPY_LOCATION srcL{ artUpload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
							srcL.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 2, 1, 1, 256 };
							ctx.list->CopyTextureRegion(&dstL, 0, 0, 0, &srcL, nullptr);
							D3D12_RESOURCE_BARRIER tb{};
							tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
							tb.Transition = { artTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
								D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
							ctx.list->ResourceBarrier(1, &tb);
							ctx.ExecuteAndWait();
						}

						D3D12_DESCRIPTOR_HEAP_DESC starHeapDesc{};
						starHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
						starHeapDesc.NumDescriptors = 8;
						starHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
						ComPtr<ID3D12DescriptorHeap> starHeap;
						H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&starHeapDesc, IID_PPV_ARGS(&starHeap)), "H7-37 starHeap");
						D3D12_CPU_DESCRIPTOR_HANDLE t3Cpu = starHeap->GetCPUDescriptorHandleForHeapStart();
						t3Cpu.ptr += 3ull * srvStride;
						D3D12_SHADER_RESOURCE_VIEW_DESC t3Srv{};
						t3Srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
						t3Srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
						t3Srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
						t3Srv.Texture2D.MipLevels = 1;
						ctx.wrappedDevice->CreateShaderResourceView(artTex.Get(), &t3Srv, t3Cpu);

						D3D12_DESCRIPTOR_RANGE1 starSrvRange{};
						starSrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
						starSrvRange.NumDescriptors = 4;
						starSrvRange.BaseShaderRegister = 0;
						starSrvRange.RegisterSpace = 0;
						starSrvRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
						starSrvRange.OffsetInDescriptorsFromTableStart = 0;

						D3D12_ROOT_PARAMETER1 starParams[2]{};
						starParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
						starParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
						starParams[0].Constants = { 1, 0, 8 }; // cb1 : register(b1) (2 float4s)
						starParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
						starParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
						starParams[1].DescriptorTable = { 1, &starSrvRange };

						D3D12_STATIC_SAMPLER_DESC s3Static{};
						s3Static.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
						s3Static.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
						s3Static.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
						s3Static.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
						s3Static.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
						s3Static.MaxLOD = D3D12_FLOAT32_MAX;
						s3Static.ShaderRegister = 3;
						s3Static.RegisterSpace = 0;
						s3Static.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

						D3D12_VERSIONED_ROOT_SIGNATURE_DESC starRsDesc{};
						starRsDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
						starRsDesc.Desc_1_1.NumParameters = 2;
						starRsDesc.Desc_1_1.pParameters = starParams;
						starRsDesc.Desc_1_1.NumStaticSamplers = 1;
						starRsDesc.Desc_1_1.pStaticSamplers = &s3Static;
						starRsDesc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
						ComPtr<ID3DBlob> starRsBlob, starRsErr;
						H7CheckHr(D3D12SerializeVersionedRootSignature(&starRsDesc, &starRsBlob, &starRsErr), "H7-37 starRsBlob");
						ComPtr<ID3D12RootSignature> starRoot;
						H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, starRsBlob->GetBufferPointer(), starRsBlob->GetBufferSize(),
							IID_PPV_ARGS(&starRoot)), "H7-37 starRoot");

						const char *starVsHlsl =
							"struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
							"VOut main(uint vid : SV_VertexID) {\n"
							"  VOut o;\n"
							"  float2 p = float2((vid << 1) & 2, vid & 2);\n"
							"  o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
							"  o.uv = float2(0.5, 0.5);\n"
							"  return o;\n"
							"}\n";
						const char *starPsHlsl =
							"Texture2D<float4> t3 : register(t3);\n"
							"SamplerState s3 : register(s3);\n"
							"cbuffer cb1 : register(b1) { float4 cbSt; float4 cbBlueChan; };\n"
							"float4 main(float4 pos : SV_Position, float2 vUv : TEXCOORD0) : SV_Target {\n"
							"  float2 uv = vUv * cbSt.xy + cbSt.zw;\n"
							"  float4 s = t3.Sample(s3, uv);\n"
							"  float ch[4] = { s.x, s.y, s.z, s.w };\n"
							"  uint idx = min((uint)cbBlueChan.w, 3u);\n"
							"  float mask = ch[idx];\n"
							"  float3 col = cbBlueChan.xyz * s.x;\n"
							"  return float4(col * mask, mask);\n"
							"}\n";

						const auto starVsCode = compileDxil(starVsHlsl, L"vs_star_ep.hlsl", "vs_6_0");
						for (const char *profile : psProfiles) {
							const auto starPsCode = compileDxil(starPsHlsl, L"ps_star_ep.hlsl", profile);
							auto starGpd = gpd;
							starGpd.pRootSignature = starRoot.Get();
							starGpd.VS = { starVsCode.data, starVsCode.size };
							starGpd.PS = { starPsCode.data, starPsCode.size };
							ComPtr<ID3D12PipelineState> starPso;
							H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&starGpd, IID_PPV_ARGS(&starPso)), "H7-37 starPso");

							const auto drawStarMode = [&](const std::string &modeIniBlock) -> std::array<uint8_t, 4> {
								WriteH7TextFile(iniPath,
									std::string("[TextureOverrideStarFullArt]\n") +
									"hash = " + hashBuf + "\n"
									"match_indexed_draw = 1\n"
									"match_first_index = 0\n"
									"match_index_count = 3\n"
									"handling = skip\n" +
									modeIniBlock +
									"run = CustomShaderStarFullArt\n"
									"x55 = 0\n"
									"y55 = 0\n"
									"z55 = 0\n"
									"[CustomShaderStarFullArt]\n"
									"scope = caller\n"
									"ps_epilogue = full_art_star_epilogue.dxilp\n"
									"drawindexed = 3, 0, 0\n");
								LoadH7Ini(iniPath, "H7-37 load star full-art ini");

								ctx.Reset();
								const float clr[4] = { 0, 0, 0, 0 };
								const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
								ctx.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
								ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
								const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
								const D3D12_RECT sc{ 0, 0, 4, 4 };
								ctx.list->RSSetViewports(1, &vp);
								ctx.list->RSSetScissorRects(1, &sc);
								ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
								ID3D12DescriptorHeap *heaps[] = { starHeap.Get() };
								ctx.list->SetDescriptorHeaps(1, heaps);
								ctx.list->SetGraphicsRootSignature(starRoot.Get());
								// Vanilla cbSt = (0.0, 1.0, 0.25, 0.0) -> samples texel 0 (u=0.25: R=0.80, G=0, B=0, A=0)!
								// cbBlueChan = (0.0, 0.25, 1.0, 0.0) -> electric blue, channel 0 (R)!
								const float cb1Data[8] = { 0.0f, 1.0f, 0.25f, 0.0f, 0.0f, 0.25f, 1.0f, 0.0f };
								ctx.list->SetGraphicsRoot32BitConstants(0, 8, cb1Data, 0);
								ctx.list->SetGraphicsRootDescriptorTable(1, starHeap->GetGPUDescriptorHandleForHeapStart());
								ctx.list->SetPipelineState(starPso.Get());
								D3D12_INDEX_BUFFER_VIEW ibv{ ibResA->GetGPUVirtualAddress(), sizeof(ibDataA), DXGI_FORMAT_R16_UINT };
								ctx.list->IASetIndexBuffer(&ibv);
								ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

								D3D12_RESOURCE_BARRIER b{};
								b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
								b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
									D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
								ctx.list->ResourceBarrier(1, &b);
								ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 1024);
								D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
								D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
								dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
								ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
								std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
								ctx.list->ResourceBarrier(1, &b);
								ctx.ExecuteAndWait();
								void *p = nullptr;
								const D3D12_RANGE rng{ 0, 1024 };
								H7CheckHr(rb->Map(0, &rng, &p), "H7-37 map star rt rb");
								std::array<uint8_t, 4> px{};
								std::memcpy(px.data(), p, 4);
								rb->Unmap(0, nullptr);
								return px;
							};

							// Case 1 (y55 = 1 monochrome tint): uses vanilla cbSt (texel 0: R=0.80), R-channel mask=0.80,
							// green tint (0.10, 0.90, 0.20) * mask(0.80) = (0.08, 0.72, 0.16, 0.80) -> ~(20, 184, 41, 204)
							const auto pxMonoGreen = drawStarMode(
								"x54 = 0.10\ny54 = 0.90\nz54 = 0.20\nx55 = 1\ny55 = 1\n");
							if (pxMonoGreen[1] < 178 || pxMonoGreen[1] > 190 || pxMonoGreen[3] < 200 || pxMonoGreen[3] > 208) {
								std::fprintf(stderr, "H7-37 StarMode1 (%s) got (%u,%u,%u,%u)\n",
									profile, pxMonoGreen[0], pxMonoGreen[1], pxMonoGreen[2], pxMonoGreen[3]);
							}
							H7Require(pxMonoGreen[0] >= 17 && pxMonoGreen[0] <= 24 &&
								pxMonoGreen[1] >= 178 && pxMonoGreen[1] <= 190 &&
								pxMonoGreen[2] >= 37 && pxMonoGreen[2] <= 45 &&
								pxMonoGreen[3] >= 200 && pxMonoGreen[3] <= 208,
								"H7-37 MidShader+Epilogue y55=1 monochrome mode preserves R-channel mask and dyes green");

							// Case 2 (y55 = 2 full-color mode at texel 0 where R=0.80 but Alpha=0.0):
							// tex_mask_override switches mask to Alpha=0.0 -> output MUST be (0,0,0,0), NOT glowing box!
							const auto pxArtCutout = drawStarMode(
								"x54 = 0.10\ny54 = 0.90\nz54 = 0.20\nx55 = 1\ny55 = 2\nz55 = 1.0\n"
								"x76 = 0.0\ny76 = 1.0\nz76 = 0.25\nw76 = 0.0\n");
							if (pxArtCutout[0] > 1 || pxArtCutout[1] > 1 || pxArtCutout[2] > 1 || pxArtCutout[3] > 1) {
								std::fprintf(stderr, "H7-37 StarMode2Cutout (%s) got (%u,%u,%u,%u)\n",
									profile, pxArtCutout[0], pxArtCutout[1], pxArtCutout[2], pxArtCutout[3]);
							}
							H7Require(pxArtCutout[0] <= 1 && pxArtCutout[1] <= 1 && pxArtCutout[2] <= 1 && pxArtCutout[3] <= 1,
								"H7-37 MidShader+Epilogue y55=2 full-color mode uses Alpha=0 cutout instead of R=0.80 background rectangle");

							// Case 3 (y55 = 2 full-color mode with IniParams[76] UV remapping to texel 1: RGB=(0.90,0.70,0.30), A=0.50):
							// Output MUST be full-color * z55(1.0) * A(0.50) = (0.45, 0.35, 0.15, 0.50) -> ~(115, 89, 38, 128)!
							const auto pxArtCrest = drawStarMode(
								"x54 = 0.10\ny54 = 0.90\nz54 = 0.20\nx55 = 1\ny55 = 2\nz55 = 1.0\n"
								"x76 = 0.0\ny76 = 1.0\nz76 = 0.75\nw76 = 0.0\n");
							if (pxArtCrest[0] < 111 || pxArtCrest[0] > 119 || pxArtCrest[1] < 85 || pxArtCrest[1] > 94 || pxArtCrest[3] < 125 || pxArtCrest[3] > 131) {
								std::fprintf(stderr, "H7-37 StarMode3Crest (%s) got (%u,%u,%u,%u)\n",
									profile, pxArtCrest[0], pxArtCrest[1], pxArtCrest[2], pxArtCrest[3]);
							}
							H7Require(pxArtCrest[0] >= 111 && pxArtCrest[0] <= 119 &&
								pxArtCrest[1] >= 85 && pxArtCrest[1] <= 94 &&
								pxArtCrest[2] >= 35 && pxArtCrest[2] <= 42 &&
								pxArtCrest[3] >= 125 && pxArtCrest[3] <= 131,
								"H7-37 MidShader+Epilogue y55=2 full-color mode remaps UV via IniParams[76] and outputs true RGBA crest");
						}

						// 2a-EP-AuditEdgeCases: non-dyadic decimal cond_val (0.1 / -0.3), ini_params=-1 rejection,
						// game-owned b0,space120 collision rejection, out-of-range CBV slot & invalid float rejection.
						{
							const auto starPsSm60 = compileDxil(starPsHlsl, L"ps_star_audit.hlsl", "ps_6_0");
							const std::span<const uint8_t> starSpan(
								static_cast<const uint8_t *>(starPsSm60.data), starPsSm60.size);

							DX12ParsedPsEpilogue parsedNonDyadic{};
							std::string diag;
							H7Require(DX12ParseDxilPsEpilogue(
								"; PB_DXIL_EPILOGUE_V1\n"
								"uses_iniparams_buffer = 1\n"
								"tex_uv_st_override = slot=3, cond_slot=55, cond_comp=1, cond_op=ogt, cond_val=0.1, uv_slot=76\n"
								"tex_mask_override = slot=3, cond_slot=55, cond_comp=1, cond_op=ogt, cond_val=-0.3, src_comp=3\n"
								"[Body]\n", parsedNonDyadic, diag),
								"H7-37 audit: non-dyadic decimals (0.1, -0.3) parse cleanly into IEEE-754 hex float literals");
							const auto nonDyadicBlob = DX12ApplyDxilPsEpilogueFromSpec(starSpan, parsedNonDyadic, 120, diag);
							if (!nonDyadicBlob)
								std::fprintf(stderr, "H7-37 audit non-dyadic failed: %s\n", diag.c_str());
							H7Require(nonDyadicBlob && nonDyadicBlob->GetBufferSize() > 0,
								"H7-37 audit: non-dyadic decimal cond_val (0.1, -0.3) assembles & validates in DXC LLVM 3.7");

							// ini_params = -1 must cleanly reject epilogues requiring IniParams.
							diag.clear();
							const auto disabledIniBlob = DX12ApplyDxilPsEpilogueFromSpec(starSpan, parsedNonDyadic, -1, diag);
							H7Require(!disabledIniBlob && diag.find("ini_params = -1") != std::string::npos,
								"H7-37 audit: ini_params=-1 cleanly rejects ps_epilogue requiring IniParams");

							// Invalid cond_val (IR injection attempt) and out-of-range CBV slot >= 512 must be rejected.
							DX12ParsedPsEpilogue badSpec{};
							H7Require(!DX12ParseDxilPsEpilogue(
								"; PB_DXIL_EPILOGUE_V1\n"
								"tex_uv_st_override = slot=3, cond_slot=55, cond_comp=1, cond_op=ogt, cond_val=bogus_ir, uv_slot=76\n"
								"[Body]\n", badSpec, diag),
								"H7-37 audit: rejects non-numeric cond_val in tex_uv_st_override");
							H7Require(!DX12ParseDxilPsEpilogue(
								"; PB_DXIL_EPILOGUE_V1\n"
								"tex_uv_st_override = slot=3, cond_slot=512, cond_comp=1, cond_op=ogt, cond_val=1.0, uv_slot=76\n"
								"[Body]\n", badSpec, diag),
								"H7-37 audit: rejects out-of-bounds cond_slot >= 512");

							// Game shader already binding b0, space120 must be rejected instead of hijacked.
							const char *gameSpace120PsHlsl =
								"cbuffer GameOwn : register(b0, space120) { float4 gameTint; };\n"
								"float4 main() : SV_Target { return gameTint; }\n";
							const auto space120Code = compileDxil(gameSpace120PsHlsl, L"ps_space120.hlsl", "ps_6_0");
							DX12ParsedPsEpilogue simpleIniEp{};
							H7Require(DX12ParseDxilPsEpilogue(
								"; PB_DXIL_EPILOGUE_V1\n"
								"uses_iniparams_buffer = 1\n"
								"[Body]\n", simpleIniEp, diag),
								"H7-37 audit: parse simple IniParams epilogue");
							const auto collisionBlob = DX12ApplyDxilPsEpilogueFromSpec(
								{ static_cast<const uint8_t *>(space120Code.data), space120Code.size },
								simpleIniEp, 120, diag);
							H7Require(!collisionBlob,
								"H7-37 audit: refuses to hijack game shader's own CBV at b0, space120");
							DX12ClearDxilPsEpilogueCache();
						}
					}
				}
			}

			// 2a-EP-AlbedoOptics: Phase 3 real-time view-dependent 3-node sqrt(|dot(N,V)|) optical basis
			// across >2048 bindless SRV heap (16384 slots) + ps-t3 legacy mirror + space120 ps_aux0/ps_aux1,
			// matching ZZZ Character Main PS exact ordering (t3 SampleBias -> cb3 tint -> t4 TBN N -> cb0 camPos - WorldPos V).
			{
				const auto opticsPath = dir / L"pb_albedo_optics_v1.dxilp";
				WriteH7TextFile(opticsPath,
					"; PB_DXIL_EPILOGUE_V1\n"
					"uses_iniparams_buffer = 0\n"
					"albedo_ndv_basis = slot=3, n0=0.08, n1=0.55, n2=1.0, aux_graze=0, aux_face=1\n");

				// 1. Verify safe fallback (returns false) on a non-matching PS without t3/N/V.
				{
					std::vector<uint8_t> fallbackOut;
					std::string fallbackDiag;
					const bool fallbackOk = DX12ApplyDxilPsEpilogueFile(
						{ static_cast<const uint8_t *>(premulPsCode.data), premulPsCode.size },
						opticsPath.wstring(), 120, fallbackOut, fallbackDiag);
					H7Require(!fallbackOk && fallbackOut.empty(),
						"H7-37 Part 2a-EP-AlbedoOptics cleanly declines non-matching PS for safe Phase 1 fallback");
				}

				// 2. Build realistic ZZZ-anatomy VS + PS (t3 Diffuse + t4 NormalMap + TBN/WorldPos + cb0 camPos + cb3 tint).
				const char *zzzCharVsHlsl =
					"struct VsOut {\n"
					"  float4 pos : SV_Position;\n"
					"  float2 uv  : TEXCOORD0;\n"
					"  float4 t0  : TEXCOORD2;\n"
					"  float4 t1  : TEXCOORD3;\n"
					"  float4 t2  : TEXCOORD4;\n"
					"};\n"
					"VsOut main(uint id : SV_VertexID) {\n"
					"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);\n"
					"  VsOut o;\n"
					"  o.pos = float4(p, 0.0, 1.0);\n"
					"  o.uv = float2(0.5, 0.5);\n"
					"  o.t0 = float4(1.0, 0.0, 0.0, 0.0);\n"
					"  o.t1 = float4(0.0, 1.0, 0.0, 0.0);\n"
					"  o.t2 = float4(0.0, 0.0, 1.0, 0.0);\n"
					"  return o;\n"
					"}\n";
				const char *zzzCharPsHlsl =
					"cbuffer CbCam : register(b0) { float4 gCamPos; };\n"
					"cbuffer CbMat : register(b3) { float4 gTint; };\n"
					"Texture2D<float4> gDiff : register(t3);\n"
					"Texture2D<float4> gNorm : register(t4);\n"
					"SamplerState gSamp : register(s0);\n"
					"struct PsIn {\n"
					"  float4 pos : SV_Position;\n"
					"  float2 uv  : TEXCOORD0;\n"
					"  float4 t0  : TEXCOORD2;\n"
					"  float4 t1  : TEXCOORD3;\n"
					"  float4 t2  : TEXCOORD4;\n"
					"};\n"
					"float4 main(PsIn i) : SV_Target {\n"
					"  float4 diff = gDiff.SampleBias(gSamp, i.uv, 0.0);\n"
					"  float3 tinted = diff.rgb * gTint.rgb;\n"
					"  float3 nm = gNorm.SampleBias(gSamp, i.uv, 0.0).xyz * 2.0 - 1.0;\n"
					"  float3 N = normalize(nm.x * i.t0.xyz + nm.y * i.t1.xyz + nm.z * i.t2.xyz);\n"
					"  float3 wp = float3(i.t0.w, i.t1.w, i.t2.w);\n"
					"  float3 V = normalize(gCamPos.xyz - wp);\n"
					"  float keep = saturate(dot(N, V)) * 0.0001;\n"
					"  return float4(tinted + keep, 1.0);\n"
					"}\n";

				const auto charVsCode = compileDxil(zzzCharVsHlsl, L"vs_zzz_char.hlsl", "vs_6_0");

				// Textures: Mid (ps-t3) = (0.50, 0.30, 0.20), Graze (ps_aux0) = (0.10, 0.05, 0.05), Face (ps_aux1) = (0.90, 0.70, 0.60)
				WriteH7SolidRgbaDds(dir / L"opt_mid.dds", 128, 77, 51, 255);
				WriteH7SolidRgbaDds(dir / L"opt_graze.dds", 26, 13, 13, 255);
				WriteH7SolidRgbaDds(dir / L"opt_face.dds", 230, 179, 153, 255);

				// Flat tangent-space normal map (0.5, 0.5, 1.0) -> world N = (0, 0, 1)
				D3D12_RESOURCE_DESC nmDesc{};
				nmDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				nmDesc.Width = 1;
				nmDesc.Height = 1;
				nmDesc.DepthOrArraySize = 1;
				nmDesc.MipLevels = 1;
				nmDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				nmDesc.SampleDesc = { 1, 0 };
				D3D12_HEAP_PROPERTIES defHeapOpt{ D3D12_HEAP_TYPE_DEFAULT };
				ComPtr<ID3D12Resource> flatNmTex, vanillaDiffTex;
				H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeapOpt, D3D12_HEAP_FLAG_NONE, &nmDesc,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&flatNmTex)), "H7-37 opt flatNmTex");
				H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeapOpt, D3D12_HEAP_FLAG_NONE, &nmDesc,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&vanillaDiffTex)), "H7-37 opt vanillaDiffTex");
				ComPtr<ID3D12Resource> optTexUp;
				D3D12_RESOURCE_DESC upOptDesc = ibDescA;
				upOptDesc.Width = 512;
				H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upOptDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&optTexUp)), "H7-37 optTexUp");
				{
					void *p = nullptr;
					H7CheckHr(optTexUp->Map(0, nullptr, &p), "map optTexUp");
					std::memset(p, 0, 512);
					const uint8_t nmPx[4] = { 128, 128, 255, 255 };
					const uint8_t vdPx[4] = { 20, 20, 20, 255 };
					std::memcpy(p, nmPx, 4);
					std::memcpy(static_cast<uint8_t *>(p) + 256, vdPx, 4);
					optTexUp->Unmap(0, nullptr);
					ctx.Reset();
					D3D12_TEXTURE_COPY_LOCATION d0{ flatNmTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
					D3D12_TEXTURE_COPY_LOCATION s0{ optTexUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
					s0.PlacedFootprint.Offset = 0;
					s0.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256 };
					ctx.list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
					D3D12_TEXTURE_COPY_LOCATION d1{ vanillaDiffTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
					D3D12_TEXTURE_COPY_LOCATION s1{ optTexUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
					s1.PlacedFootprint.Offset = 256;
					s1.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256 };
					ctx.list->CopyTextureRegion(&d1, 0, 0, 0, &s1, nullptr);
					D3D12_RESOURCE_BARRIER bs[2]{};
					bs[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					bs[0].Transition = { flatNmTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
					bs[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					bs[1].Transition = { vanillaDiffTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
					ctx.list->ResourceBarrier(2, bs);
					ctx.ExecuteAndWait();
				}

				// Upload CBVs: cb0 (camPos), cb3 (tint = 1,1,1,1)
				ComPtr<ID3D12Resource> camCb, tintCb;
				D3D12_RESOURCE_DESC cbDesc = ibDescA;
				cbDesc.Width = 256;
				H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&camCb)), "H7-37 opt camCb");
				H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&tintCb)), "H7-37 opt tintCb");
				{
					void *p = nullptr;
					H7CheckHr(tintCb->Map(0, nullptr, &p), "map tintCb");
					const float t[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
					std::memset(p, 0, 256);
					std::memcpy(p, t, sizeof(t));
					tintCb->Unmap(0, nullptr);
				}

				// >2048 bindless heap (16384 slots, baseIndex = 12000) + static s0 + root CBVs b0, b3
				static constexpr UINT kOptHeapSlots = 16384;
				static constexpr UINT kOptBaseIdx = 12000;
				D3D12_DESCRIPTOR_HEAP_DESC optHeapDesc{};
				optHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				optHeapDesc.NumDescriptors = kOptHeapSlots;
				optHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
				ComPtr<ID3D12DescriptorHeap> optHeap;
				H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&optHeapDesc, IID_PPV_ARGS(&optHeap)), "H7-37 optHeap");
				const UINT optInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				D3D12_SHADER_RESOURCE_VIEW_DESC optSrvDesc{};
				optSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				optSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				optSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				optSrvDesc.Texture2D.MipLevels = 1;
				D3D12_CPU_DESCRIPTOR_HANDLE optCpu = optHeap->GetCPUDescriptorHandleForHeapStart();
				ctx.wrappedDevice->CreateShaderResourceView(vanillaDiffTex.Get(), &optSrvDesc,
					{ optCpu.ptr + SIZE_T(kOptBaseIdx + 3) * optInc });
				ctx.wrappedDevice->CreateShaderResourceView(flatNmTex.Get(), &optSrvDesc,
					{ optCpu.ptr + SIZE_T(kOptBaseIdx + 4) * optInc });

				D3D12_DESCRIPTOR_RANGE1 optRange{};
				optRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				optRange.NumDescriptors = kOptHeapSlots;
				optRange.BaseShaderRegister = 0;
				optRange.RegisterSpace = 0;
				optRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
				D3D12_ROOT_PARAMETER1 optRps[3]{};
				optRps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				optRps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				optRps[0].DescriptorTable = { 1, &optRange };
				optRps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
				optRps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				optRps[1].Descriptor = { 0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE };
				optRps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
				optRps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				optRps[2].Descriptor = { 3, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE };
				D3D12_STATIC_SAMPLER_DESC optSamp{};
				optSamp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
				optSamp.AddressU = optSamp.AddressV = optSamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
				optSamp.ShaderRegister = 0;
				optSamp.RegisterSpace = 0;
				optSamp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				D3D12_VERSIONED_ROOT_SIGNATURE_DESC optRsDesc{};
				optRsDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
				optRsDesc.Desc_1_1 = { 3, optRps, 1, &optSamp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
				ComPtr<ID3DBlob> optRsBlob, optRsErr;
				H7CheckHr(D3D12SerializeVersionedRootSignature(&optRsDesc, &optRsBlob, &optRsErr), "H7-37 serialize optRs");
				ComPtr<ID3D12RootSignature> optRoot;
				H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, optRsBlob->GetBufferPointer(), optRsBlob->GetBufferSize(),
					IID_PPV_ARGS(&optRoot)), "H7-37 create optRoot");

				WriteH7TextFile(iniPath,
					std::string("[ResourceOptMid]\nfilename = opt_mid.dds\n") +
					"[ResourceOptGraze]\nfilename = opt_graze.dds\n"
					"[ResourceOptFace]\nfilename = opt_face.dds\n"
					"[TextureOverrideAlbedoOptics]\n"
					"hash = " + hashBuf + "\n"
					"match_indexed_draw = 1\n"
					"match_first_index = 0\n"
					"match_index_count = 3\n"
					"handling = skip\n"
					"ps-t3 = ResourceOptMid\n"
					"run = CustomShaderAlbedoOptics\n"
					"[CustomShaderAlbedoOptics]\n"
					"scope = caller\n"
					"ps_epilogue = pb_albedo_optics_v1.dxilp\n"
					"ps_aux0 = ResourceOptGraze\n"
					"ps_aux1 = ResourceOptFace\n"
					"drawindexed = 3, 0, 0\n");
				LoadH7Ini(iniPath, "H7-37 Part 2a-EP-AlbedoOptics load optics ini");

				D3D12_FEATURE_DATA_SHADER_MODEL smOptCheck{ D3D_SHADER_MODEL_6_6 };
				const bool optSm66 = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &smOptCheck, sizeof(smOptCheck))) &&
					smOptCheck.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
				const std::vector<const char *> optProfiles = optSm66 ?
					std::vector<const char *>{ "ps_6_0", "ps_6_6" } : std::vector<const char *>{ "ps_6_0" };

				for (const char *profile : optProfiles) {
					const auto charPsCode = compileDxil(zzzCharPsHlsl, L"ps_zzz_char.hlsl", profile);
					// Direct DXIL patch & reflection verification
					{
						std::vector<uint8_t> patchedOpt;
						std::string optDiag;
						const bool patchOk = DX12ApplyDxilPsEpilogueFile(
							{ static_cast<const uint8_t *>(charPsCode.data), charPsCode.size },
							opticsPath.wstring(), 120, patchedOpt, optDiag);
						if (!patchOk)
							std::fprintf(stderr, "H7-37 AlbedoOptics (%s) patch failed: %s\n", profile, optDiag.c_str());
						UINT detReg = 999u;
						bool detBuf = true, detRootCbv = true;
						H7Require(patchOk && !patchedOpt.empty() &&
							DX12ShaderDetectAuxSrvs(patchedOpt.data(), patchedOpt.size()) == 2u &&
							!DX12ShaderDetectIniParams(patchedOpt.data(), patchedOpt.size(), 120, &detReg, &detBuf, &detRootCbv),
							"H7-37 Part 2a-EP-AlbedoOptics patches ZZZ-style PS with 2 space120 Aux SRVs and 0 IniParams overhead");
					}

					auto optGpd = gpd;
					optGpd.pRootSignature = optRoot.Get();
					optGpd.VS = { charVsCode.data, charVsCode.size };
					optGpd.PS = { charPsCode.data, charPsCode.size };
					ComPtr<ID3D12PipelineState> optPso;
					H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&optGpd, IID_PPV_ARGS(&optPso)), "H7-37 optPso");

					const auto drawAtCam = [&](float cx, float cy, float cz) -> std::array<uint8_t, 4> {
						void *cp = nullptr;
						H7CheckHr(camCb->Map(0, nullptr, &cp), "map camCb");
						const float cam[4] = { cx, cy, cz, 1.0f };
						std::memcpy(cp, cam, sizeof(cam));
						camCb->Unmap(0, nullptr);

						ctx.Reset();
						const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
						const float clr[4] = { 0, 0, 0, 0 };
						ctx.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
						ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
						const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
						const D3D12_RECT sc{ 0, 0, 4, 4 };
						ctx.list->RSSetViewports(1, &vp);
						ctx.list->RSSetScissorRects(1, &sc);
						ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
						ID3D12DescriptorHeap *heaps[] = { optHeap.Get() };
						ctx.list->SetDescriptorHeaps(1, heaps);
						ctx.list->SetGraphicsRootSignature(optRoot.Get());
						D3D12_GPU_DESCRIPTOR_HANDLE tblGpu = optHeap->GetGPUDescriptorHandleForHeapStart();
						tblGpu.ptr += UINT64(kOptBaseIdx) * optInc;
						ctx.list->SetGraphicsRootDescriptorTable(0, tblGpu);
						ctx.list->SetGraphicsRootConstantBufferView(1, camCb->GetGPUVirtualAddress());
						ctx.list->SetGraphicsRootConstantBufferView(2, tintCb->GetGPUVirtualAddress());
						ctx.list->SetPipelineState(optPso.Get());
						D3D12_INDEX_BUFFER_VIEW ibv{ ibResA->GetGPUVirtualAddress(), sizeof(ibDataA), DXGI_FORMAT_R16_UINT };
						ctx.list->IASetIndexBuffer(&ibv);
						ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
							D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
						ctx.list->ResourceBarrier(1, &b);
						ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 1024);
						D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
						D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
						dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
						ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
						std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
						ctx.list->ResourceBarrier(1, &b);
						ctx.ExecuteAndWait();
						void *p = nullptr;
						const D3D12_RANGE rng{ 0, 1024 };
						H7CheckHr(rb->Map(0, &rng, &p), "H7-37 map opt rb");
						std::array<uint8_t, 4> px{};
						std::memcpy(px.data(), p, 4);
						rb->Unmap(0, nullptr);
						return px;
					};

					// Angle 1: Grazing (N=(0,0,1), V=(0.9968,0,0.08) -> ndv=0.08) => opt_graze (26,13,13)
					const auto pxGraze = drawAtCam(0.9968f, 0.0f, 0.08f);
					// Angle 2: Mid (ndv=0.55) => opt_mid (128,77,51)
					const auto pxMid = drawAtCam(0.8352f, 0.0f, 0.55f);
					// Angle 3: Facing (ndv=1.00) => opt_face (230,179,153)
					const auto pxFace = drawAtCam(0.0f, 0.0f, 1.0f);

					if (pxGraze[0] < 22 || pxGraze[0] > 30 || pxMid[0] < 124 || pxMid[0] > 132 || pxFace[0] < 226 || pxFace[0] > 234) {
						std::fprintf(stderr, "H7-37 AlbedoOptics (%s) graze=(%u,%u,%u) mid=(%u,%u,%u) face=(%u,%u,%u)\n",
							profile, pxGraze[0], pxGraze[1], pxGraze[2],
							pxMid[0], pxMid[1], pxMid[2], pxFace[0], pxFace[1], pxFace[2]);
					}
					H7Require(pxGraze[0] >= 22 && pxGraze[0] <= 30 && pxGraze[1] >= 10 && pxGraze[1] <= 17 &&
						pxMid[0] >= 124 && pxMid[0] <= 132 && pxMid[1] >= 73 && pxMid[1] <= 81 &&
						pxFace[0] >= 226 && pxFace[0] <= 234 && pxFace[1] >= 175 && pxFace[1] <= 183,
						"H7-37 Part 2a-EP-AlbedoOptics dynamically interpolates Graze/Mid/Face across camera angles on >2048 bindless heap");
				}
			}
		}

		// 2b: Buffer<float4> injected into resource-less ps_6_0
		WriteH7TextFile(iniPath,
			"[Constants]\n"
			"x0 = 0.5\n"
			"y0 = 0.25\n"
			"z0 = 1.0\n"
			"w0 = 1.0\n"
			"[ShaderRegexH737PsBuf]\n"
			"shader_model = ps_6_0\n"
			"[ShaderRegexH737PsBuf.Pattern]\n"
			"call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 0, float 1\\.000000e\\+00\\)[^\\n]*\\n"
			"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 1, float 0\\.000000e\\+00\\)[^\\n]*\\n"
			"[ \\t]*call void @dx\\.op\\.storeOutput\\.f32\\(i32 5, i32 0, i32 0, i8 2, float 0\\.000000e\\+00\\)[^\\n]*\n"
			"[ShaderRegexH737PsBuf.Pattern.Replace]\n"
			"%h37b = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ${iniparams_id}, i32 120, i1 false)\\n"
			"%r37b = call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle %h37b, i32 0, i32 undef)\\n"
			"%c0 = extractvalue %dx.types.ResRet.f32 %r37b, 0\\n"
			"%c1 = extractvalue %dx.types.ResRet.f32 %r37b, 1\\n"
			"%c2 = extractvalue %dx.types.ResRet.f32 %r37b, 2\\n"
			"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %c0)\\n"
			"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %c1)\\n"
			"call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %c2)\n"
			"[ShaderRegexH737PsBuf.InsertDeclarations]\n"
			"dcl_resource_buffer (float,float,float,float) t120\n");
		LoadH7Ini(iniPath, "H7-37 Part 2b load ps_6_0 Buffer injection ini");
		const auto pxBuf = drawAndReadPx();
		if (pxBuf[0] < 126 || pxBuf[0] > 129 || pxBuf[1] < 63 || pxBuf[1] > 65 || pxBuf[2] != 255)
			std::fprintf(stderr, "H7-37 Part 2b got (%u,%u,%u,%u)\n", pxBuf[0], pxBuf[1], pxBuf[2], pxBuf[3]);
		H7Require(pxBuf[0] >= 126 && pxBuf[0] <= 129 && pxBuf[1] >= 63 && pxBuf[1] <= 65 && pxBuf[2] == 255 && pxBuf[3] == 255,
			"H7-37 Part 2b resource-less ps_6_0 injected Buffer<float4> IniParams -> (128,64,255,255)");
		{
			const auto sel = DX12ModGetReplacementPipelineState(nativePsPso);
			H7Require(sel && sel->augmentedRootSignature && sel->iniParamsIsBuffer && sel->shaders[4] &&
				DX12ValidateCachedDxilReplacement({ static_cast<const uint8_t *>(psCode.data), psCode.size },
					sel->shaders[4]->bytes, 120),
				"H7-37 Part 2b cached DXIL validation passes for Buffer<float4> IniParams injection");
		}
	}

	// =========================================================================
	// Part 3: Structured UAV (stride=4) + IniParams injection (and stride tamper rejection!)
	// =========================================================================
	{
		const char *structHlsl =
			"RWStructuredBuffer<uint> outBuf : register(u0);\n"
			"[RootSignature(\"UAV(u0)\")]\n"
			"[numthreads(1,1,1)]\n"
			"void main() { outBuf[1] = 17u; }\n";
		const auto sCode = compileDxil(structHlsl, L"cs_struct.hlsl", "cs_6_0");

		ComPtr<ID3D12RootSignature> sRoot;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, sCode.data, sCode.size, IID_PPV_ARGS(&sRoot)), "H7-37 sRoot");
		D3D12_COMPUTE_PIPELINE_STATE_DESC spd{};
		spd.pRootSignature = sRoot.Get();
		spd.CS = { sCode.data, sCode.size };
		ComPtr<ID3D12PipelineState> sPso;
		H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&spd, IID_PPV_ARGS(&sPso)), "H7-37 sPso");
		auto *nativeSPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(sPso.Get());

		ComPtr<ID3D12Resource> sBuf = createUavBuffer(256);

		const auto runStruct = [&]() -> uint32_t {
			ctx.Reset();
			ctx.list->SetComputeRootSignature(sRoot.Get());
			ctx.list->SetComputeRootUnorderedAccessView(0, sBuf->GetGPUVirtualAddress());
			ctx.list->SetPipelineState(sPso.Get());
			ctx.list->Dispatch(1, 1, 1);
			ctx.ExecuteAndWait();
			return readBufferU32(sBuf.Get(), sizeof(uint32_t));
		};

		WriteH7TextFile(iniPath,
			"[Constants]\n"
			"x0 = 77\n"
			"[ShaderRegexH737StructOk]\n"
			"shader_model = cs_6_0\n"
			"[ShaderRegexH737StructOk.Pattern]\n"
			"(call void @dx\\.op\\.bufferStore\\.i32[^\\n]*?i32 0, i32 )17(, i32 undef)\n"
			"[ShaderRegexH737StructOk.Pattern.Replace]\n"
			"%h37s = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ${iniparams_id}, i32 120, i1 false)\\n"
			"%r37s = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %h37s, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\\n"
			"%f37s = extractvalue %dx.types.ResRet.f32 %r37s, 0\\n"
			"%u37s = fptoui float %f37s to i32\\n"
			"${1}%u37s${2}\n"
			"[ShaderRegexH737StructOk.InsertDeclarations]\n"
			"dcl_resource_texture1d (float,float,float,float) t120\n");
		LoadH7Ini(iniPath, "H7-37 Part 3 structured UAV + IniParams");
		H7Require(runStruct() == 77u, "H7-37 Part 3 structured UAV preserved stride=4 alongside injected IniParams (77)");

		// Tampering structured UAV stride from 4 -> 8 MUST STILL BE REJECTED even when adding IniParams!
		WriteH7TextFile(iniPath,
			"[Constants]\n"
			"x0 = 77\n"
			"[ShaderRegex0BadStride]\n"
			"shader_model = cs_6_0\n"
			"[ShaderRegex0BadStride.Pattern]\n"
			"!\\{i32 1, i32 4\\}\n"
			"[ShaderRegex0BadStride.Pattern.Replace]\n"
			"!{i32 1, i32 8}\n"
			"[ShaderRegexH737StructOk]\n"
			"shader_model = cs_6_0\n"
			"[ShaderRegexH737StructOk.Pattern]\n"
			"(call void @dx\\.op\\.bufferStore\\.i32[^\\n]*?i32 0, i32 )17(, i32 undef)\n"
			"[ShaderRegexH737StructOk.Pattern.Replace]\n"
			"%h37s = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ${iniparams_id}, i32 120, i1 false)\\n"
			"%r37s = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %h37s, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\\n"
			"%f37s = extractvalue %dx.types.ResRet.f32 %r37s, 0\\n"
			"%u37s = fptoui float %f37s to i32\\n"
			"${1}%u37s${2}\n"
			"[ShaderRegexH737StructOk.InsertDeclarations]\n"
			"dcl_resource_texture1d (float,float,float,float) t120\n");
		LoadH7Ini(iniPath, "H7-37 Part 3 tampered structured stride + IniParams");
		H7Require(runStruct() == 17u && !DX12ModGetReplacementPipelineState(nativeSPso),
			"H7-37 Part 3 tampered structured UAV stride rejected even with IniParams addition");

		// Unused dcl_resource_texture1d alone must NOT create a replacement PSO
		WriteH7TextFile(iniPath,
			"[ShaderRegexH737UnusedRes]\n"
			"shader_model = cs_6_0\n"
			"[ShaderRegexH737UnusedRes.Pattern]\n"
			"^define void @main\n"
			"[ShaderRegexH737UnusedRes.InsertDeclarations]\n"
			"dcl_resource_texture1d (float,float,float,float) t120\n");
		LoadH7Ini(iniPath, "H7-37 Part 3 unused dcl_resource_texture1d");
		H7Require(runStruct() == 17u && !DX12ModGetReplacementPipelineState(nativeSPso),
			"H7-37 Part 3 unused dcl_resource_texture1d preserves game PSO without replacement");
	}

	// =========================================================================
	// Part 4: Negative parser & validator safety contracts
	// =========================================================================
	{
		// Shared dcl_resource_texture1d works with BOTH ps_5_0 and ps_6_0 in one group without warnings
		Bunny::IniDocument doc;
		std::vector<std::wstring> warns;
		Bunny::ShaderRegexMap parsed;
		WriteH7TextFile(iniPath,
			"[ShaderRegexSharedModel]\n"
			"shader_model = ps_5_0 ps_6_0\n"
			"[ShaderRegexSharedModel.Pattern]\n"
			"main\n"
			"[ShaderRegexSharedModel.InsertDeclarations]\n"
			"dcl_resource_texture1d (float,float,float,float) t120\n");
		H7Require(doc.LoadFromFile(iniPath.c_str()), "H7-37 Part 4 load shared model ini");
		Bunny::MigotoShaderRegexParser::ParseSections(doc, &parsed, warns);
		H7Require(warns.empty() && parsed.contains(L"ShaderRegexSharedModel") &&
			parsed[L"ShaderRegexSharedModel"].shaderModels.size() == 2,
			"H7-37 Part 4 shared dcl_resource_texture1d preserves both ps_5_0 and ps_6_0");

		// Reserved !dx.* metadata in InsertDeclarations remains rejected
		warns.clear();
		parsed.clear();
		WriteH7TextFile(iniPath,
			"[ShaderRegexBadDxMeta]\n"
			"shader_model = cs_6_0\n"
			"[ShaderRegexBadDxMeta.Pattern]\n"
			"main\n"
			"[ShaderRegexBadDxMeta.InsertDeclarations]\n"
			"!dx.resources = !{}\n");
		H7Require(doc.LoadFromFile(iniPath.c_str()), "H7-37 Part 4 load bad dx meta ini");
		Bunny::MigotoShaderRegexParser::ParseSections(doc, &parsed, warns);
		H7Require(!warns.empty() && !parsed.contains(L"ShaderRegexBadDxMeta"),
			"H7-37 Part 4 reserved !dx.resources in InsertDeclarations remains rejected");

		// Non-IniParams binding addition (Texture2D at t5) MUST be rejected by DX12ValidateCachedDxilReplacement
		const auto basePs = compileDxil("float4 main() : SV_Target { return float4(1,0,0,1); }", L"neg_base.hlsl", "ps_6_0");
		const auto badTex2dPs = compileDxil(
			"Texture2D<float4> bad : register(t5); float4 main() : SV_Target { return bad.Load(int3(0,0,0)); }",
			L"neg_tex2d.hlsl", "ps_6_0");
		H7Require(!DX12ValidateCachedDxilReplacement(
			{ static_cast<const uint8_t *>(basePs.data), basePs.size },
			{ static_cast<const uint8_t *>(badTex2dPs.data), badTex2dPs.size }, 120),
			"H7-37 Part 4 non-IniParams Texture2D t5 addition rejected");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-37 WARP DXIL InsertDeclarations binding injection had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-37-dxil-insert-declarations-binding\n");
}

void RunParityH7_38_DxilInlineSeseShaderRegex(ID3D12Device *device)
{
	std::printf("RUN parity-h7-38-dxil-inline-sese-shaderregex\n");
	H7Require(device != nullptr, "H7-38a requires valid D3D12 device");

	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_38a_aux16";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / L"d3dx.ini";

	H7GpuContext ctx(device);

	// 1. Unit-check DX12CustomShaderElementSpec parsing for ps_aux0..15, ps-tM, ref ps-tM, null, and ps_aux_slots.
	{
		Bunny::CommandListConfig cfg;
		cfg.section = L"CustomShaderParseTest";
		cfg.originalSection = cfg.section;
		Bunny::CommandListAction a{};
		a.kind = Bunny::CommandListActionKind::SetRenderState;
		a.key = L"ps_aux0"; a.value = L"ResourceA"; cfg.actions.push_back(a);
		a.key = L"ps_aux1"; a.value = L"ps-t72"; cfg.actions.push_back(a);
		a.key = L"ps_aux2"; a.value = L"REF PS-T73"; cfg.actions.push_back(a);
		a.key = L"ps_aux15"; a.value = L"ps-t127"; cfg.actions.push_back(a);
		a.key = L"ps_aux1"; a.value = L"null"; cfg.actions.push_back(a);
		Bunny::DX12CustomShaderElementSpec spec;
		H7Require(Bunny::DX12CustomShaderElementParser::BuildSpec(cfg, &spec, {}),
			"H7-38a BuildSpec accepts ps_aux0..ps_aux15 with ps-tM/ref ps-tM/null");
		H7Require(spec.psAuxMask == static_cast<uint16_t>((1u << 0) | (1u << 2) | (1u << 15)) &&
			spec.psAuxClearMask == static_cast<uint16_t>(1u << 1) &&
			spec.psAuxResources[0] == L"ResourceA" && spec.psAuxSourceSlots[0] == -1 &&
			spec.psAuxResources[1].empty() && spec.psAuxSourceSlots[1] == -1 &&
			spec.psAuxResources[2].empty() && spec.psAuxSourceSlots[2] == 73 &&
			spec.psAuxSourceSlots[15] == 127,
			"H7-38a ps_aux0..15 mask, clear mask, resources, and source slots parsed accurately");

		Bunny::CommandListConfig cfgClearOnly;
		cfgClearOnly.section = L"CustomShaderAuxClearOnly";
		cfgClearOnly.originalSection = cfgClearOnly.section;
		a.key = L"ps_aux0"; a.value = L"null"; cfgClearOnly.actions.push_back(a);
		Bunny::DX12CustomShaderElementSpec specClearOnly;
		H7Require(Bunny::DX12CustomShaderElementParser::BuildSpec(cfgClearOnly, &specClearOnly, {}) &&
			specClearOnly.psAuxMask == 0 && specClearOnly.psAuxClearMask == 1u,
			"H7-38a clear-only ps_aux0 = null builds valid caller state to override outer stacked bindings");

		Bunny::CommandListConfig cfgList;
		cfgList.section = L"CustomShaderSlotsListTest";
		cfgList.originalSection = cfgList.section;
		a.key = L"ps_aux_slots";
		a.value = L"72, 73, ps-t76, ref ps-t77, 78 79, 80, 81, 82, 83, 84, 85";
		cfgList.actions.push_back(a);
		Bunny::DX12CustomShaderElementSpec specList;
		H7Require(Bunny::DX12CustomShaderElementParser::BuildSpec(cfgList, &specList, {}),
			"H7-38a BuildSpec accepts ps_aux_slots shorthand");
		const int16_t expectedSlots[12] = { 72, 73, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85 };
		H7Require(specList.psAuxMask == 0x0FFFu, "H7-38a ps_aux_slots sets bits 0..11");
		for (size_t i = 0; i < 12; ++i) {
			H7Require(specList.psAuxSourceSlots[i] == expectedSlots[i] && specList.psAuxResources[i].empty(),
				"H7-38a ps_aux_slots maps each index to exact ps-t slot");
		}

		Bunny::CommandListConfig cfgSparse;
		cfgSparse.section = L"CustomShaderSlotsSparseNullTest";
		cfgSparse.originalSection = cfgSparse.section;
		a.key = L"ps_aux1"; a.value = L"ResourceOld"; cfgSparse.actions.push_back(a);
		a.key = L"ps_aux_slots"; a.value = L"72, null, 76"; cfgSparse.actions.push_back(a);
		Bunny::DX12CustomShaderElementSpec specSparse;
		H7Require(Bunny::DX12CustomShaderElementParser::BuildSpec(cfgSparse, &specSparse, {}) &&
			specSparse.psAuxMask == static_cast<uint16_t>((1u << 0) | (1u << 2)) &&
			specSparse.psAuxClearMask == static_cast<uint16_t>(1u << 1) &&
			specSparse.psAuxSourceSlots[0] == 72 &&
			specSparse.psAuxSourceSlots[1] == -1 && specSparse.psAuxResources[1].empty() &&
			specSparse.psAuxSourceSlots[2] == 76,
			"H7-38a ps_aux_slots null entry clears previously bound slot cleanly");
	}

	// 2. H7-38a: 12-slot space120 Aux SRV expansion + dynamic ps-tN forwarding + null 1x1 fallback SRV
	// on a >2048 bindless SRV heap (16384 slots, baseIndex = 12000).
	{
		const auto compileDxil = [&](const char *hlsl, const wchar_t *name, const char *target) {
			std::string diag;
			auto code = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
				std::string(hlsl), (dir / name).wstring(), target, diag);
			if (!code)
				std::fprintf(stderr, "H7-38a compile %ls (%s) failed: %s\n", name, target, diag.c_str());
			H7Require(bool(code), "H7-38a DXIL compile succeeded");
			return code;
		};

		const char *vsHlsl =
			"struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
			"VsOut main(uint id : SV_VertexID) {\n"
			"  VsOut o;\n"
			"  o.pos = float4((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0, 0.0, 1.0);\n"
			"  o.uv = float2(0.5, 0.5);\n"
			"  return o;\n"
			"}\n";
		const char *psHlsl =
			"Texture2D<float4> gBase : register(t0);\n"
			"SamplerState gSamp : register(s0);\n"
			"struct PsIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
			"float4 main(PsIn i) : SV_Target {\n"
			"  float4 b = gBase.SampleLevel(gSamp, i.uv, 0.0);\n"
			"  return float4(b.rgb * 0.001, 1.0);\n"
			"}\n";
		const auto vsCode = compileDxil(vsHlsl, L"h738a_vs.hlsl", "vs_6_0");

		// Each of the 12 solid textures carries a unique bit in R, G, or B (plus A = 1.0).
		const uint8_t colors[12][4] = {
			{  16,   0,   0, 255 }, // aux0  <- ps-t72
			{  32,   0,   0, 255 }, // aux1  <- ps-t73
			{  64,   0,   0, 255 }, // aux2  <- ps-t76 (nulled in branch 2)
			{ 128,   0,   0, 255 }, // aux3  <- ps-t77
			{   0,  16,   0, 255 }, // aux4  <- ps-t78
			{   0,  32,   0, 255 }, // aux5  <- ps-t79
			{   0,  64,   0, 255 }, // aux6  <- ps-t80
			{   0, 128,   0, 255 }, // aux7  <- ps-t81
			{   0,   0,  16, 255 }, // aux8  <- ps-t82
			{   0,   0,  32, 255 }, // aux9  <- ps-t83
			{   0,   0,  64, 255 }, // aux10 <- ps-t84 (nulled in branch 2)
			{   0,   0, 128, 255 }, // aux11 <- ps-t85
		};
		const int slotNums[12] = { 72, 73, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85 };

		std::string ini;
		ini += "[Constants]\nglobal $mode = 0\n";
		for (int i = 0; i < 12; ++i) {
			const std::string fname = "h738a_aux_" + std::to_string(i) + ".dds";
			WriteH7SolidRgbaDds(dir / fname, colors[i][0], colors[i][1], colors[i][2], colors[i][3]);
			ini += "[ResourceH738aAux" + std::to_string(i) + "]\nfilename = " + fname + "\n";
		}

		// Build PB_DXIL_EPILOGUE_V1 declaring 12 space120 aux SRVs and summing RGBA across all 12.
		std::string epText =
			"; PB_DXIL_EPILOGUE_V1\n"
			"uses_iniparams_buffer = 0\n"
			"aux_srv_count = 12\n"
			"space = direct\n"
			"declare = declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) nounwind readonly\n"
			"out_r = %pb_s11_r\n"
			"out_g = %pb_s11_g\n"
			"out_b = %pb_s11_b\n"
			"out_a = %pb_sa_scaled\n"
			"[Body]\n";
		for (int i = 0; i < 12; ++i) {
			const std::string si = std::to_string(i);
			epText += "%pb_l" + si + " = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %pb_ep_auxh_" + si +
				", i32 0, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef)\n";
			epText += "%pb_r" + si + " = extractvalue %dx.types.ResRet.f32 %pb_l" + si + ", 0\n";
			epText += "%pb_g" + si + " = extractvalue %dx.types.ResRet.f32 %pb_l" + si + ", 1\n";
			epText += "%pb_b" + si + " = extractvalue %dx.types.ResRet.f32 %pb_l" + si + ", 2\n";
			epText += "%pb_a" + si + " = extractvalue %dx.types.ResRet.f32 %pb_l" + si + ", 3\n";
			if (i == 0) {
				epText += "%pb_s0_r = fadd fast float %pb_r0, 0.000000e+00\n";
				epText += "%pb_s0_g = fadd fast float %pb_g0, 0.000000e+00\n";
				epText += "%pb_s0_b = fadd fast float %pb_b0, 0.000000e+00\n";
				epText += "%pb_s0_a = fadd fast float %pb_a0, 0.000000e+00\n";
			} else {
				const std::string sp = std::to_string(i - 1);
				epText += "%pb_s" + si + "_r = fadd fast float %pb_s" + sp + "_r, %pb_r" + si + "\n";
				epText += "%pb_s" + si + "_g = fadd fast float %pb_s" + sp + "_g, %pb_g" + si + "\n";
				epText += "%pb_s" + si + "_b = fadd fast float %pb_s" + sp + "_b, %pb_b" + si + "\n";
				epText += "%pb_s" + si + "_a = fadd fast float %pb_s" + sp + "_a, %pb_a" + si + "\n";
			}
		}
		// Scale alpha sum by 1/16 (0.0625): 12 live -> 0.75 (191), 10 live + 2 null -> 0.625 (159).
		epText += "%pb_sa_scaled = fmul fast float %pb_s11_a, 6.250000e-02\n";
		const auto epPath = dir / L"pb_h738a_12aux.dxilp";
		WriteH7TextFile(epPath, epText);

		// Activate IA buffer tracking before creating/mapping test index buffers so DX12HashIaBufferContentView resolves CPU data.
		WriteH7TextFile(iniPath, "[TextureOverrideWarmupIa]\nhash = 12345678\nmatch_indexed_draw = 1\n");
		LoadH7Ini(iniPath, "H7-38a warmup IA tracking");

		// Create index buffer on wrapped device and hash for TextureOverride matching.
		const uint16_t ibData[3] = { 0, 1, 2 };
		D3D12_HEAP_PROPERTIES upHeap{ D3D12_HEAP_TYPE_UPLOAD };
		D3D12_RESOURCE_DESC ibDesc{};
		ibDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		ibDesc.Width = sizeof(ibData);
		ibDesc.Height = 1;
		ibDesc.DepthOrArraySize = 1;
		ibDesc.MipLevels = 1;
		ibDesc.SampleDesc = { 1, 0 };
		ibDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> ibRes;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &ibDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ibRes)), "H7-38a ibRes");
		{
			void *p = nullptr;
			H7CheckHr(ibRes->Map(0, nullptr, &p), "H7-38a map ibRes");
			std::memcpy(p, ibData, sizeof(ibData));
			ibRes->Unmap(0, nullptr);
		}
		const uint32_t ibHash = DX12HashIaBufferContentView(
			ibRes->GetGPUVirtualAddress(), sizeof(ibData), 0, DXGI_FORMAT_R16_UINT, 0);
		H7Require(ibHash != 0, "H7-38a ibHash resolved non-zero");
		char hashBuf[16]{};
		std::snprintf(hashBuf, sizeof(hashBuf), "%08x", ibHash);

		// Create 4x4 RGBA8 RT + RTV heap + dummy game base texture on a 16384-slot bindless SRV heap (baseIndex = 12000).
		D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 4;
		rtDesc.Height = 4;
		rtDesc.DepthOrArraySize = 1;
		rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rtDesc.SampleDesc = { 1, 0 };
		rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> rt, baseTex;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt)), "H7-38a rt");
		D3D12_RESOURCE_DESC baseDesc = rtDesc;
		baseDesc.Width = 1;
		baseDesc.Height = 1;
		baseDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &baseDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&baseTex)), "H7-38a baseTex");

		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-38a rtvHeap");
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

		static constexpr UINT kHeapSlots = 16384;
		static constexpr UINT kBaseIdx = 12000;
		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "H7-38a srvHeap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC baseSrv{};
		baseSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		baseSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		baseSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		baseSrv.Texture2D.MipLevels = 1;
		ctx.wrappedDevice->CreateShaderResourceView(baseTex.Get(), &baseSrv,
			{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(kBaseIdx) * srvInc });

		D3D12_DESCRIPTOR_RANGE1 srvRange{};
		srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		srvRange.NumDescriptors = kHeapSlots;
		srvRange.BaseShaderRegister = 0;
		srvRange.RegisterSpace = 0;
		srvRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
		D3D12_ROOT_PARAMETER1 rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		rootParam.DescriptorTable = { 1, &srvRange };
		D3D12_STATIC_SAMPLER_DESC samp{};
		samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
		samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		samp.ShaderRegister = 0;
		samp.RegisterSpace = 0;
		samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
		rsDesc.Desc_1_1 = { 1, &rootParam, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H7CheckHr(D3D12SerializeVersionedRootSignature(&rsDesc, &rsBlob, &rsErr), "H7-38a serialize root sig");
		ComPtr<ID3D12RootSignature> rootSig;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&rootSig)), "H7-38a create root sig");

		// Configure TextureOverride with dynamic $mode branching across ps-t72..ps-t85.
		ini += "[TextureOverrideH738a]\n";
		ini += std::string("hash = ") + hashBuf + "\n";
		ini += "match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 3\n"
			"handling = skip\n"
			"if $mode == 0\n";
		for (int i = 0; i < 12; ++i)
			ini += "  ps-t" + std::to_string(slotNums[i]) + " = ResourceH738aAux" + std::to_string(i) + "\n";
		ini += "else\n";
		for (int i = 0; i < 12; ++i) {
			if (slotNums[i] == 76 || slotNums[i] == 84)
				ini += "  ps-t" + std::to_string(slotNums[i]) + " = null\n";
			else
				ini += "  ps-t" + std::to_string(slotNums[i]) + " = ResourceH738aAux" + std::to_string(i) + "\n";
		}
		ini += "endif\n"
			"run = CustomShaderH738a\n"
			"[CustomShaderH738a]\n"
			"scope = caller\n"
			"ps_epilogue = pb_h738a_12aux.dxilp\n"
			"ps_aux_slots = 72, 73, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85\n"
			"drawindexed = 3, 0, 0\n";
		WriteH7TextFile(iniPath, ini);
		LoadH7Ini(iniPath, "H7-38a load 12-slot aux forwarding ini");

		D3D12_FEATURE_DATA_SHADER_MODEL smCheck{ D3D_SHADER_MODEL_6_6 };
		const bool hasSm66 = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &smCheck, sizeof(smCheck))) &&
			smCheck.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
		const std::vector<const char *> profiles = hasSm66 ?
			std::vector<const char *>{ "ps_6_0", "ps_6_6" } : std::vector<const char *>{ "ps_6_0" };

		for (const char *profile : profiles) {
			const auto psCode = compileDxil(psHlsl, L"h738a_ps.hlsl", profile);

			// Verify DXIL patching + 12-slot space120 reflection + cached validation.
			{
				std::vector<uint8_t> patched;
				std::string diag;
				const bool ok = DX12ApplyDxilPsEpilogueFile(
					{ static_cast<const uint8_t *>(psCode.data), psCode.size },
					epPath.wstring(), 120, patched, diag);
				if (!ok)
					std::fprintf(stderr, "H7-38a (%s) epilogue patch failed: %s\n", profile, diag.c_str());
				UINT detReg = 999u;
				bool detBuf = true, detRootCbv = true;
				H7Require(ok && !patched.empty() &&
					DX12ShaderDetectAuxSrvs(patched.data(), patched.size()) == 12u &&
					!DX12ShaderDetectIniParams(patched.data(), patched.size(), 120, &detReg, &detBuf, &detRootCbv) &&
					DX12ValidateCachedDxilReplacement({ static_cast<const uint8_t *>(psCode.data), psCode.size },
						patched, 120),
					"H7-38a patches PS with 12 space120 Aux SRVs, 0 IniParams overhead, and passes validation");
			}

			D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
			gpd.pRootSignature = rootSig.Get();
			gpd.VS = { vsCode.data, vsCode.size };
			gpd.PS = { psCode.data, psCode.size };
			gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			gpd.SampleMask = UINT_MAX;
			gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
			gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
			gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			gpd.NumRenderTargets = 1;
			gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
			gpd.SampleDesc = { 1, 0 };
			ComPtr<ID3D12PipelineState> pso;
			H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&pso)), "H7-38a create pso");

			const auto drawMode = [&](int mode) -> std::array<uint8_t, 4> {
				MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
				ctx.Reset();
				const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
				const float clr[4] = { 0, 0, 0, 0 };
				ctx.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
				ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
				const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
				const D3D12_RECT sc{ 0, 0, 4, 4 };
				ctx.list->RSSetViewports(1, &vp);
				ctx.list->RSSetScissorRects(1, &sc);
				ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
				ctx.list->SetDescriptorHeaps(1, heaps);
				ctx.list->SetGraphicsRootSignature(rootSig.Get());
				D3D12_GPU_DESCRIPTOR_HANDLE tblGpu = srvHeap->GetGPUDescriptorHandleForHeapStart();
				tblGpu.ptr += UINT64(kBaseIdx) * srvInc;
				ctx.list->SetGraphicsRootDescriptorTable(0, tblGpu);
				ctx.list->SetPipelineState(pso.Get());
				D3D12_INDEX_BUFFER_VIEW ibv{ ibRes->GetGPUVirtualAddress(), sizeof(ibData), DXGI_FORMAT_R16_UINT };
				ctx.list->IASetIndexBuffer(&ibv);
				ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
					D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
				ctx.list->ResourceBarrier(1, &b);
				ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 1024);
				D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
				D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
				dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
				ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
				std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
				ctx.list->ResourceBarrier(1, &b);
				ctx.ExecuteAndWait();
				void *p = nullptr;
				const D3D12_RANGE rng{ 0, 1024 };
				H7CheckHr(rb->Map(0, &rng, &p), "H7-38a map rb");
				std::array<uint8_t, 4> px{};
				std::memcpy(px.data(), p, 4);
				rb->Unmap(0, nullptr);
				return px;
			};

			const auto pxFull = drawMode(0);
			const auto pxNull = drawMode(1);
			const auto pxBack = drawMode(0);
			const auto nearPx = [](const std::array<uint8_t, 4> &got, int r, int g, int b, int a) {
				return std::abs(int(got[0]) - r) <= 2 &&
					std::abs(int(got[1]) - g) <= 2 &&
					std::abs(int(got[2]) - b) <= 2 &&
					std::abs(int(got[3]) - a) <= 2;
			};
			if (!nearPx(pxFull, 240, 240, 240, 191) || !nearPx(pxNull, 176, 240, 176, 159) ||
				!nearPx(pxBack, 240, 240, 240, 191)) {
				ctx.DumpDebugMessages();
				std::fprintf(stderr,
					"H7-38a (%s) mismatch: full=(%u,%u,%u,%u) null=(%u,%u,%u,%u) back=(%u,%u,%u,%u)\n",
					profile,
					pxFull[0], pxFull[1], pxFull[2], pxFull[3],
					pxNull[0], pxNull[1], pxNull[2], pxNull[3],
					pxBack[0], pxBack[1], pxBack[2], pxBack[3]);
			}
			H7Require(nearPx(pxFull, 240, 240, 240, 191),
				"H7-38a branch 0 forwards all 12 live ps-t72..85 textures to space120 t0..t11 -> (240,240,240,191)");
			H7Require(nearPx(pxNull, 176, 240, 176, 159),
				"H7-38a branch 1 binds null 1x1 (0,0,0,0) fallback SRVs for ps-t76 & ps-t84 -> (176,240,176,159)");
			H7Require(nearPx(pxBack, 240, 240, 240, 191),
				"H7-38a switching back to branch 0 restores live ps-t76 & ps-t84 without stale cache -> (240,240,240,191)");
		}
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-38a WARP 12-slot aux SRV forwarding had 0 debug errors");

	// =========================================================================
	// 3. H7-38b: PB_DXIL_INLINE_V2 SESE Sub-CFG DXIL Inliner & 6-Anchor Resolver
	//    (WARP GPU end-to-end ps_6_0 + ps_6_6, plus optional real retail ZZZ 3.4 check)
	// =========================================================================
	{
		const auto compileDxil = [&](const char *hlsl, const wchar_t *name, const char *target) {
			std::string diag;
			auto code = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
				std::string(hlsl), (dir / name).wstring(), target, diag);
			if (!code)
				std::fprintf(stderr, "H7-38b compile %ls (%s) failed: %s\n", name, target, diag.c_str());
			H7Require(bool(code), "H7-38b DXIL compile succeeded");
			return code;
		};

		// Shared fullscreen triangle VS supplying SV_Position, TEXCOORD0..2 (uv0, uv1, worldPos), TEXCOORD3 (tangent), TEXCOORD4 (normal)
		const char *vsHlsl =
			"struct VsOut {\n"
			"  float4 pos : SV_Position;\n"
			"  float2 uv0 : TEXCOORD0;\n"
			"  float2 uv1 : TEXCOORD1;\n"
			"  float3 wpos : TEXCOORD2;\n"
			"  float3 tang : TEXCOORD3;\n"
			"  float3 norm : TEXCOORD4;\n"
			"};\n"
			"VsOut main(uint id : SV_VertexID) {\n"
			"  VsOut o;\n"
			"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);\n"
			"  o.pos = float4(p, 0.0, 1.0);\n"
			"  o.uv0 = p * 0.5 + 0.5;\n"
			"  o.uv1 = p * 0.5 + 0.5;\n"
			"  o.wpos = float3(0.0, 0.0, 0.0);\n"
			"  o.tang = float3(1.0, 0.0, 0.0);\n"
			"  o.norm = float3(0.0, 0.0, 1.0);\n"
			"  return o;\n"
			"}\n";
		const auto vsCode = compileDxil(vsHlsl, L"h738b_vs.hlsl", "vs_6_0");

		// Realistic 4-MRT ZZZ @toonFragment PS containing all 5 toon anchors:
		//  (1) t3 Diffuse + cb3 tint + decal select
		//  (2) t4 NormalMap TBN -> perturbed N = (0.5, 0.0, 0.866)
		//  (3) cb0 camPos - worldPos -> normalized V
		//  (4) dot(N, L) -> shade -> +/-0.3333 ramp
		//  (5) 0.96 * (1 - metal) paint blend
		//  (6) SV_Target1.rgb = min(sqrt(max(0, rim)) * 0.2, 1.0)
		//  (7) SV_Target2.w = o2w
		const char *toonPsHlsl =
			"Texture2D<float4> gT3 : register(t3);\n"
			"Texture2D<float4> gT4 : register(t4);\n"
			"Texture2D<float4> gT5 : register(t5);\n"
			"Texture2D<float4> gT6 : register(t6);\n"
			"SamplerState gS0 : register(s0);\n"
			"cbuffer CbCam : register(b0) {\n"
			"  float4 gCamPos;\n"
			"  float4 gLightDir;\n"
			"  float4 gParams;\n" // x=metal, y=decalEn, z=o2w, w=rimBase
			"};\n"
			"cbuffer CbMat : register(b3) {\n"
			"  float4 gTint;\n"
			"};\n"
			"struct PsIn {\n"
			"  float4 pos : SV_Position;\n"
			"  float2 uv0 : TEXCOORD0;\n"
			"  float2 uv1 : TEXCOORD1;\n"
			"  float3 wpos : TEXCOORD2;\n"
			"  float3 tang : TEXCOORD3;\n"
			"  float3 norm : TEXCOORD4;\n"
			"};\n"
			"struct PsOut {\n"
			"  float4 t0 : SV_Target0;\n"
			"  float4 t1 : SV_Target1;\n"
			"  float4 t2 : SV_Target2;\n"
			"  float4 t3 : SV_Target3;\n"
			"};\n"
			"PsOut toonFragment(PsIn i) {\n"
			"  PsOut o;\n"
			"  float3 rawDiff = gT3.Sample(gS0, i.uv0).rgb;\n"
			"  float3 tinted = rawDiff * gTint.rgb;\n"
			"  float3 decRaw = gT6.Sample(gS0, i.uv0).rgb;\n"
			"  float3 decMix = max(float3(0.0, 0.0, 0.0), tinted - 0.5 + decRaw);\n"
			"  float3 dreg = (gParams.y > 0.5) ? decMix : tinted;\n"
			"  float3 nTex = saturate(gT4.Sample(gS0, i.uv0).rgb) * 2.0 - 1.0;\n"
			"  float3 bitang = float3(0.0, 1.0, 0.0);\n"
			"  float3 N = normalize(nTex.x * i.tang + nTex.y * bitang + nTex.z * i.norm);\n"
			"  float3 V = normalize(gCamPos.xyz - i.wpos);\n"
			"  float3 L = normalize(gLightDir.xyz);\n"
			"  float ndl = dot(N, L);\n"
			"  float m5 = saturate(gT5.Sample(gS0, i.uv0).g);\n"
			"  float shade = ndl * 0.5 + m5 * 0.25;\n"
			"  float sHi = saturate(shade + 0.3333);\n"
			"  float sLo = saturate(shade - 0.3333);\n"
			"  float ramp = lerp(sLo, sHi, 0.5);\n"
			"  float3 paint = dreg * ramp;\n"
			"  float m96 = gParams.x * 0.96;\n"
			"  float invM = 0.96 - m96;\n"
			"  float3 lit = paint * invM + saturate(dot(N, V)) * 0.01;\n"
			"  float3 rimSrc = max(float3(0.0, 0.0, 0.0), float3(gParams.w, gParams.w, gParams.w));\n"
			"  float3 rim = sqrt(rimSrc) * 0.2;\n"
			"  o.t0 = float4(saturate(lit), 1.0);\n"
			"  o.t1 = float4(min(rim, 1.0), shade * 0.3333);\n"
			"  o.t2 = float4(0.1, 0.2, 0.3, gParams.z);\n"
			"  o.t3 = float4(N * 0.5 + 0.5, 1.0);\n"
			"  return o;\n"
			"}\n";

		// Realistic @outlineFragment PS with TEXCOORD1, SV_Target0.rgb and SV_Target1.w
		const char *outlinePsHlsl =
			"Texture2D<float4> gT2 : register(t2);\n"
			"SamplerState gS0 : register(s0);\n"
			"struct PsIn {\n"
			"  float4 pos : SV_Position;\n"
			"  float2 uv0 : TEXCOORD0;\n"
			"  float2 uv1 : TEXCOORD1;\n"
			"};\n"
			"struct PsOut {\n"
			"  float4 t0 : SV_Target0;\n"
			"  float4 t1 : SV_Target1;\n"
			"};\n"
			"PsOut outlineFragment(PsIn i) {\n"
			"  PsOut o;\n"
			"  float3 c = gT2.Sample(gS0, i.uv0).rgb;\n"
			"  o.t0 = float4(c, 1.0);\n"
			"  o.t1 = float4(0.0, 0.0, 0.0, 0.8);\n"
			"  return o;\n"
			"}\n";

		// 6 helper stages implementing PB_DXIL_INLINE_V2 ABI
		const char *stageAlbedoHlsl =
			"cbuffer PbIniParams : register(b0, space120) { float4 pb_ini[512]; };\n"
			"Texture2D<float4> pb_aux0 : register(t0, space120);\n"
			"Texture2D<float4> pb_aux1 : register(t1, space120);\n"
			"Texture2D<float4> pb_aux2 : register(t2, space120);\n"
			"SamplerState pb_s0 : register(s0, space0);\n"
			"struct PbStageIn {\n"
			"  float4 uv01 : TEXCOORD0;\n"
			"  float4 norm : TEXCOORD1;\n"
			"  float4 view : TEXCOORD2;\n"
			"  float4 light : TEXCOORD3;\n"
			"  float4 val0 : TEXCOORD4;\n"
			"};\n"
			"struct PbStageOut {\n"
			"  float4 out0 : SV_Target0;\n"
			"  float4 carry0 : SV_Target1;\n"
			"};\n"
			"PbStageOut main(PbStageIn inp) {\n"
			"  PbStageOut o;\n"
			"  float du = ddx_coarse(inp.uv01.x) + ddy_coarse(inp.uv01.y);\n"
			"  float mask = pb_aux0.SampleLevel(pb_s0, inp.uv01.xy, 0.0).r;\n"
			"  float gain = pb_ini[0].x;\n"
			"  float3 rgb = inp.val0.rgb;\n"
			"  float spec = 0.0;\n"
			"  if (mask > 0.5) {\n"
			"    float3 N = normalize(inp.norm.xyz);\n"
			"    float3 V = normalize(inp.view.xyz);\n"
			"    float3 L = normalize(inp.light.xyz);\n"
			"    float3 H = normalize(L + V);\n"
			"    float ndh = saturate(dot(N, H));\n"
			"    spec = pow(ndh, 8.0) * gain + du * 0.0;\n"
			"    float3 tint1 = pb_aux1.SampleLevel(pb_s0, inp.uv01.xy, 0.0).rgb;\n"
			"    float3 tint2 = pb_aux2.SampleLevel(pb_s0, inp.uv01.xy, 0.0).rgb;\n"
			"    rgb = saturate(tint1 * 0.2 + tint2 * 0.05 + spec);\n"
			"  }\n"
			"  o.out0 = float4(rgb, 1.0);\n"
			"  o.carry0 = float4(mask, spec, 0.0, 1.0);\n"
			"  return o;\n"
			"}\n";

		const char *stageCelShadeHlsl =
			"struct PbStageIn {\n"
			"  float4 uv01 : TEXCOORD0;\n"
			"  float4 norm : TEXCOORD1;\n"
			"  float4 view : TEXCOORD2;\n"
			"  float4 light : TEXCOORD3;\n"
			"  float4 val0 : TEXCOORD4;\n"
			"  float4 carry0 : TEXCOORD5;\n"
			"};\n"
			"struct PbStageOut { float4 out0 : SV_Target0; };\n"
			"PbStageOut main(PbStageIn inp) {\n"
			"  PbStageOut o;\n"
			"  float s = inp.val0.x;\n"
			"  if (inp.carry0.x > 0.5) s = lerp(s, 0.9, 0.5);\n"
			"  o.out0 = float4(s, 0.0, 0.0, 0.0);\n"
			"  return o;\n"
			"}\n";

		const char *stagePaintHlsl =
			"struct PbStageIn {\n"
			"  float4 uv01 : TEXCOORD0;\n"
			"  float4 norm : TEXCOORD1;\n"
			"  float4 view : TEXCOORD2;\n"
			"  float4 light : TEXCOORD3;\n"
			"  float4 val0 : TEXCOORD4;\n"
			"  float4 carry0 : TEXCOORD5;\n"
			"};\n"
			"struct PbStageOut { float4 out0 : SV_Target0; };\n"
			"PbStageOut main(PbStageIn inp) {\n"
			"  PbStageOut o;\n"
			"  float3 p = inp.val0.rgb;\n"
			"  if (inp.carry0.x > 0.5) p = saturate(float3(0.05, 0.05, 0.05) + inp.carry0.y);\n"
			"  o.out0 = float4(p, 0.0);\n"
			"  return o;\n"
			"}\n";

		const char *stageRimHlsl =
			"Texture2D<float4> pb_aux0 : register(t0, space120);\n"
			"SamplerState pb_s0 : register(s0, space0);\n"
			"struct PbStageIn {\n"
			"  float4 uv01 : TEXCOORD0;\n"
			"  float4 norm : TEXCOORD1;\n"
			"  float4 view : TEXCOORD2;\n"
			"  float4 light : TEXCOORD3;\n"
			"  float4 val0 : TEXCOORD4;\n"
			"  float4 carry0 : TEXCOORD5;\n"
			"};\n"
			"struct PbStageOut { float4 out0 : SV_Target0; };\n"
			"PbStageOut main(PbStageIn inp) {\n"
			"  PbStageOut o;\n"
			"  float m = pb_aux0.SampleLevel(pb_s0, inp.uv01.xy, 0.0).r;\n"
			"  float3 r = (m > 0.5) ? (inp.val0.rgb * 0.06) : inp.val0.rgb;\n"
			"  o.out0 = float4(r, 0.0);\n"
			"  return o;\n"
			"}\n";

		const char *stageO2wHlsl =
			"Texture2D<float4> pb_aux0 : register(t0, space120);\n"
			"SamplerState pb_s0 : register(s0, space0);\n"
			"struct PbStageIn {\n"
			"  float4 uv01 : TEXCOORD0;\n"
			"  float4 norm : TEXCOORD1;\n"
			"  float4 view : TEXCOORD2;\n"
			"  float4 light : TEXCOORD3;\n"
			"  float4 val0 : TEXCOORD4;\n"
			"  float4 carry0 : TEXCOORD5;\n"
			"};\n"
			"struct PbStageOut { float4 out0 : SV_Target0; };\n"
			"PbStageOut main(PbStageIn inp) {\n"
			"  PbStageOut o;\n"
			"  float m = pb_aux0.SampleLevel(pb_s0, inp.uv01.xy, 0.0).r;\n"
			"  float w = (m > 0.5) ? 0.0 : inp.val0.x;\n"
			"  o.out0 = float4(w, 0.0, 0.0, 0.0);\n"
			"  return o;\n"
			"}\n";

		const char *stageOutlineHlsl =
			"Texture2D<float4> pb_aux0 : register(t0, space120);\n"
			"SamplerState pb_s0 : register(s0, space0);\n"
			"struct PbStageIn {\n"
			"  float4 uv01 : TEXCOORD0;\n"
			"  float4 norm : TEXCOORD1;\n"
			"  float4 view : TEXCOORD2;\n"
			"  float4 light : TEXCOORD3;\n"
			"  float4 val0 : TEXCOORD4;\n"
			"};\n"
			"struct PbStageOut { float4 out0 : SV_Target0; };\n"
			"PbStageOut main(PbStageIn inp) {\n"
			"  PbStageOut o;\n"
			"  float m = pb_aux0.SampleLevel(pb_s0, inp.uv01.zw, 0.0).r;\n"
			"  float3 rgb = (m > 0.5) ? (inp.val0.rgb * 0.25) : inp.val0.rgb;\n"
			"  float o1w = (m > 0.5) ? 0.0 : inp.val0.w;\n"
			"  o.out0 = float4(rgb, o1w);\n"
			"  return o;\n"
			"}\n";

		const auto writeBin = [&](const wchar_t *name, const auto &code) {
			std::ofstream ofs(dir / name, std::ios::binary);
			H7Require(bool(ofs), "H7-38b write stage dxil");
			ofs.write(reinterpret_cast<const char *>(code.data), static_cast<std::streamsize>(code.size));
		};
		writeBin(L"pb_inl_t_albedo.dxil", compileDxil(stageAlbedoHlsl, L"pb_inl_t_albedo.hlsl", "ps_6_0"));
		writeBin(L"pb_inl_t_cel.dxil", compileDxil(stageCelShadeHlsl, L"pb_inl_t_cel.hlsl", "ps_6_0"));
		writeBin(L"pb_inl_t_paint.dxil", compileDxil(stagePaintHlsl, L"pb_inl_t_paint.hlsl", "ps_6_0"));
		writeBin(L"pb_inl_t_rim.dxil", compileDxil(stageRimHlsl, L"pb_inl_t_rim.hlsl", "ps_6_0"));
		writeBin(L"pb_inl_t_o2w.dxil", compileDxil(stageO2wHlsl, L"pb_inl_t_o2w.hlsl", "ps_6_0"));
		writeBin(L"pb_inl_t_outline.dxil", compileDxil(stageOutlineHlsl, L"pb_inl_t_outline.hlsl", "ps_6_0"));

		const auto mainDxilpPath = dir / L"pb_inline_t_main.dxilp";
		WriteH7TextFile(mainDxilpPath,
			"; PB_DXIL_INLINE_V2\n"
			"uses_iniparams_buffer = 1\n"
			"aux_srv_count = 3\n"
			"carry_float4_count = 1\n"
			"stage = toon_albedo, blob=pb_inl_t_albedo.dxil\n"
			"stage = toon_cel_shade, blob=pb_inl_t_cel.dxil, optional=1\n"
			"stage = toon_paint, blob=pb_inl_t_paint.dxil, optional=1\n"
			"stage = toon_rim, blob=pb_inl_t_rim.dxil, optional=1\n"
			"stage = toon_mrt_o2w, blob=pb_inl_t_o2w.dxil, optional=1\n");
		const auto outlineDxilpPath = dir / L"pb_inline_t_outline.dxilp";
		WriteH7TextFile(outlineDxilpPath,
			"; PB_DXIL_INLINE_V2\n"
			"uses_iniparams_buffer = 1\n"
			"aux_srv_count = 1\n"
			"carry_float4_count = 0\n"
			"stage = outline_main, blob=pb_inl_t_outline.dxil\n");

		// Textures: mask=0 / mask=255, aux1/aux2 tints, diffuse (0.5,0.5,0.5), normalMap N=(0.5,0,0.866) -> (191,128,238)
		WriteH7SolidRgbaDds(dir / L"h738b_mask_on.dds", 255, 255, 255, 255);
		WriteH7SolidRgbaDds(dir / L"h738b_mask_off.dds", 0, 0, 0, 0);
		WriteH7SolidRgbaDds(dir / L"h738b_aux1.dds", 255, 128, 64, 255);
		WriteH7SolidRgbaDds(dir / L"h738b_aux2.dds", 128, 128, 128, 255);

		// Create index buffer for TextureOverride matching (two distinct index ranges: toon=0..2, outline=3..5)
		const uint16_t ibDataB[6] = { 0, 1, 2, 0, 1, 2 };
		D3D12_HEAP_PROPERTIES upHeap{ D3D12_HEAP_TYPE_UPLOAD };
		D3D12_RESOURCE_DESC ibDesc{};
		ibDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		ibDesc.Width = sizeof(ibDataB);
		ibDesc.Height = 1; ibDesc.DepthOrArraySize = 1; ibDesc.MipLevels = 1;
		ibDesc.SampleDesc = { 1, 0 }; ibDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> ibResB;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &ibDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ibResB)), "H7-38b ibResB");
		{ void *p = nullptr; H7CheckHr(ibResB->Map(0, nullptr, &p), "map"); std::memcpy(p, ibDataB, sizeof(ibDataB)); ibResB->Unmap(0, nullptr); }
		const uint32_t ibHashB = DX12HashIaBufferContentView(
			ibResB->GetGPUVirtualAddress(), sizeof(ibDataB), 0, DXGI_FORMAT_R16_UINT, 0);
		char hashBufB[16]{};
		std::snprintf(hashBufB, sizeof(hashBufB), "%08x", ibHashB);

		// Upload CBVs (b0 Cam, b3 Mat)
		ComPtr<ID3D12Resource> cbCam = CreateH7UploadBuffer(device, 256);
		ComPtr<ID3D12Resource> cbMat = CreateH7UploadBuffer(device, 256);
		{
			const float mat[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			void *p = nullptr; H7CheckHr(cbMat->Map(0, nullptr, &p), "map mat");
			std::memcpy(p, mat, sizeof(mat)); cbMat->Unmap(0, nullptr);
		}
		const auto setCam = [&](float lx, float ly, float lz) {
			const float camData[12] = {
				0.0f, 0.0f, 1.0f, 1.0f, // camPos
				lx, ly, lz, 0.0f,       // lightDir
				0.0f, 1.0f, 0.8f, 16.0f // metal=0, decalEn=1, o2w=0.8, rimBase=16.0 -> sqrt(16)*0.2 = 0.8 (204)
			};
			void *p = nullptr; H7CheckHr(cbCam->Map(0, nullptr, &p), "map cam");
			std::memcpy(p, camData, sizeof(camData)); cbCam->Unmap(0, nullptr);
		};

		// 4 MRT render targets (4x4 RGBA8)
		D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 4; rtDesc.Height = 4; rtDesc.DepthOrArraySize = 1; rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rtDesc.SampleDesc = { 1, 0 }; rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		std::array<ComPtr<ID3D12Resource>, 4> mrts;
		D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)), "H7-38b rtvHeap");
		const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		for (UINT k = 0; k < 4; ++k) {
			H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
				D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&mrts[k])), "H7-38b mrt");
			ctx.wrappedDevice->CreateRenderTargetView(mrts[k].Get(), nullptr,
				{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(k) * rtvInc });
		}

		// Create textures t2, t3, t4, t5, t6
		D3D12_RESOURCE_DESC texDesc = rtDesc;
		texDesc.Width = 1; texDesc.Height = 1; texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		std::array<ComPtr<ID3D12Resource>, 8> hostTex;
		const std::array<uint8_t, 4> texColors[8] = {
			{ 0, 0, 0, 255 },       // t0
			{ 0, 0, 0, 255 },       // t1
			{ 200, 200, 200, 255 }, // t2 (outline color)
			{ 128, 128, 128, 255 }, // t3 (diffuse)
			{ 191, 128, 238, 255 }, // t4 (normalMap -> N ≈ (0.5, 0.0, 0.866))
			{ 128, 128, 128, 255 }, // t5
			{ 128, 128, 128, 255 }, // t6 (decal)
			{ 0, 0, 0, 255 },       // t7
		};
		D3D12_DESCRIPTOR_HEAP_DESC srvDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap)), "H7-38b srvHeap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sd.Texture2D.MipLevels = 1;
		for (UINT k = 0; k < 8; ++k) {
			H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&hostTex[k])), "H7-38b hostTex");
			UploadH7Texture2DRgba8(ctx, hostTex[k].Get(), 1, 1, texColors[k], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			ctx.wrappedDevice->CreateShaderResourceView(hostTex[k].Get(), &sd,
				{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(k) * srvInc });
		}

		// Root signature: param0 = CBV b0, param1 = CBV b3, param2 = SRV table t0..t7, static sampler s0
		D3D12_DESCRIPTOR_RANGE1 srvRng{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 8, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0 };
		D3D12_ROOT_PARAMETER1 rps[3]{};
		rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		rps[0].Descriptor = { 0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE };
		rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		rps[1].Descriptor = { 3, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE };
		rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		rps[2].DescriptorTable = { 1, &srvRng };
		D3D12_STATIC_SAMPLER_DESC samp{};
		samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
		samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		samp.ShaderRegister = 0; samp.RegisterSpace = 0;
		samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd{};
		rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
		rsd.Desc_1_1 = { 3, rps, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H7CheckHr(D3D12SerializeVersionedRootSignature(&rsd, &rsBlob, &rsErr), "H7-38b rs");
		ComPtr<ID3D12RootSignature> rs;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&rs)), "H7-38b create rs");

		// Mod INI with IniParams (x0=0.8), dynamic $mask switching ps-t72, and both toon + outline CustomShaders
		std::string iniB =
			"[Constants]\n"
			"global $mask = 1\n"
			"x0 = 0.8\n"
			"[ResourceH738bMaskOn]\nfilename = h738b_mask_on.dds\n"
			"[ResourceH738bMaskOff]\nfilename = h738b_mask_off.dds\n"
			"[ResourceH738bAux1]\nfilename = h738b_aux1.dds\n"
			"[ResourceH738bAux2]\nfilename = h738b_aux2.dds\n"
			"[TextureOverrideH738bToon]\n"
			"hash = " + std::string(hashBufB) + "\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 3\n"
			"handling = skip\n"
			"if $mask > 0.5\n"
			"  ps-t72 = ResourceH738bMaskOn\n"
			"else\n"
			"  ps-t72 = ResourceH738bMaskOff\n"
			"endif\n"
			"ps-t73 = ResourceH738bAux1\n"
			"ps-t76 = ResourceH738bAux2\n"
			"run = CustomShaderH738bToon\n"
			"[CustomShaderH738bToon]\n"
			"scope = caller\n"
			"ps_epilogue = pb_inline_t_main.dxilp\n"
			"ps_aux_slots = 72, 73, 76\n"
			"drawindexed = 3, 0, 0\n"
			"[TextureOverrideH738bOutline]\n"
			"hash = " + std::string(hashBufB) + "\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 3\n"
			"match_index_count = 3\n"
			"handling = skip\n"
			"if $mask > 0.5\n"
			"  ps-t72 = ResourceH738bMaskOn\n"
			"else\n"
			"  ps-t72 = ResourceH738bMaskOff\n"
			"endif\n"
			"run = CustomShaderH738bOutline\n"
			"[CustomShaderH738bOutline]\n"
			"scope = caller\n"
			"ps_epilogue = pb_inline_t_outline.dxilp\n"
			"ps_aux_slots = 72\n"
			"drawindexed = 3, 3, 0\n";
		WriteH7TextFile(iniPath, iniB);
		LoadH7Ini(iniPath, "H7-38b load inline v2 ini");

		D3D12_FEATURE_DATA_SHADER_MODEL smCheck{ D3D_SHADER_MODEL_6_6 };
		const bool hasSm66 = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &smCheck, sizeof(smCheck))) &&
			smCheck.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
		const std::vector<const char *> profiles = hasSm66 ?
			std::vector<const char *>{ "ps_6_0", "ps_6_6" } : std::vector<const char *>{ "ps_6_0" };

		const auto compileNamedEntry = [&](const char *hlsl, const wchar_t *entry, const wchar_t *target) -> std::vector<uint8_t> {
			const auto create = DX12DxilToolFactory();
			H7Require(create != nullptr, "H7-38b DXC factory available");
			ComPtr<IDxcUtils> utils;
			ComPtr<IDxcCompiler3> compiler;
			H7CheckHr(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)), "H7-38b DxcUtils");
			H7CheckHr(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)), "H7-38b DxcCompiler3");
			DxcBuffer src{ hlsl, std::strlen(hlsl), DXC_CP_UTF8 };
			const wchar_t *args[] = { L"-E", entry, L"-T", target, L"-O3" };
			ComPtr<IDxcResult> res;
			H7CheckHr(compiler->Compile(&src, args, static_cast<UINT32>(std::size(args)), nullptr, IID_PPV_ARGS(&res)),
				"H7-38b Compile named entry");
			HRESULT status = E_FAIL;
			H7CheckHr(res->GetStatus(&status), "H7-38b GetStatus");
			if (FAILED(status)) {
				ComPtr<IDxcBlobUtf8> err;
				if (SUCCEEDED(res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err), nullptr)) && err)
					std::fprintf(stderr, "H7-38b compile %ls (%ls) failed: %s\n", entry, target, err->GetStringPointer());
				H7Require(false, "H7-38b named entry DXIL compile succeeded");
			}
			ComPtr<IDxcBlob> obj;
			H7CheckHr(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr), "H7-38b GetOutput");
			const auto *p = static_cast<const uint8_t *>(obj->GetBufferPointer());
			return std::vector<uint8_t>(p, p + obj->GetBufferSize());
		};

		const auto readMrtPx = [&](UINT idx) -> std::array<uint8_t, 4> {
			return ReadbackH7PixelRgba8(ctx, mrts[idx].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
		};

		for (const char *profile : profiles) {
			std::string diag;
			const wchar_t *wProf = (std::strcmp(profile, "ps_6_6") == 0) ? L"ps_6_6" : L"ps_6_0";
			const auto toonCode = compileNamedEntry(toonPsHlsl, L"toonFragment", wProf);
			const auto outCode = compileNamedEntry(outlinePsHlsl, L"outlineFragment", wProf);

			// Validate both patched shaders with full retail IDxcValidator
			{
				std::vector<uint8_t> pToon, pOut;
				const bool okT = DX12ApplyDxilPsEpilogueFile(toonCode, mainDxilpPath.wstring(), 120, pToon, diag);
				if (!okT)
					std::fprintf(stderr, "H7-38b (%s) toon inline patch failed: %s\n", profile, diag.c_str());
				H7Require(okT && DX12ValidateCachedDxilReplacement(toonCode, pToon, 120),
					"H7-38b toonFragment PB_DXIL_INLINE_V2 passes retail IDxcValidator");

				const bool okO = DX12ApplyDxilPsEpilogueFile(outCode, outlineDxilpPath.wstring(), 120, pOut, diag);
				if (!okO)
					std::fprintf(stderr, "H7-38b (%s) outline inline patch failed: %s\n", profile, diag.c_str());
				H7Require(okO && DX12ValidateCachedDxilReplacement(outCode, pOut, 120),
					"H7-38b outlineFragment PB_DXIL_INLINE_V2 passes retail IDxcValidator");

				// Cross-guard: outline stage must decline toonFragment, toon stage must decline outlineFragment
				std::vector<uint8_t> declineA, declineB;
				std::string dDiag;
				H7Require(!DX12ApplyDxilPsEpilogueFile(toonCode, outlineDxilpPath.wstring(), 120, declineA, dDiag),
					"H7-38b outline_main cleanly declines toonFragment");
				H7Require(!DX12ApplyDxilPsEpilogueFile(outCode, mainDxilpPath.wstring(), 120, declineB, dDiag),
					"H7-38b toon_albedo cleanly declines outlineFragment");
			}

			const auto makePso = [&](const std::vector<uint8_t> &ps) {
				D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
				gpd.pRootSignature = rs.Get();
				gpd.VS = { vsCode.data, vsCode.size };
				gpd.PS = { ps.data(), ps.size() };
				gpd.SampleMask = UINT_MAX;
				gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
				gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
				gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
				gpd.NumRenderTargets = 4;
				for (UINT k = 0; k < 4; ++k) {
					gpd.BlendState.RenderTarget[k].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
					gpd.RTVFormats[k] = DXGI_FORMAT_R8G8B8A8_UNORM;
				}
				gpd.SampleDesc = { 1, 0 };
				ComPtr<ID3D12PipelineState> pso;
				H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&pso)), "H7-38b create pso");
				return pso;
			};
			const auto psoToon = makePso(toonCode);
			const auto psoOutline = makePso(outCode);

			const auto drawPass = [&](ID3D12PipelineState *pso, UINT startIdx, int maskVal, float lx, float ly, float lz) {
				MigotoCommandVmUtils::SetGlobal(L"$mask", static_cast<double>(maskVal));
				setCam(lx, ly, lz);
				ctx.Reset();
				const float clr[4] = { 0, 0, 0, 0 };
				D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4]{};
				for (UINT k = 0; k < 4; ++k) {
					rtvs[k] = { rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(k) * rtvInc };
					ctx.list->ClearRenderTargetView(rtvs[k], clr, 0, nullptr);
				}
				ctx.list->OMSetRenderTargets(4, rtvs, FALSE, nullptr);
				const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
				const D3D12_RECT sc{ 0, 0, 4, 4 };
				ctx.list->RSSetViewports(1, &vp);
				ctx.list->RSSetScissorRects(1, &sc);
				ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
				ctx.list->SetDescriptorHeaps(1, heaps);
				ctx.list->SetGraphicsRootSignature(rs.Get());
				ctx.list->SetGraphicsRootConstantBufferView(0, cbCam->GetGPUVirtualAddress());
				ctx.list->SetGraphicsRootConstantBufferView(1, cbMat->GetGPUVirtualAddress());
				ctx.list->SetGraphicsRootDescriptorTable(2, srvHeap->GetGPUDescriptorHandleForHeapStart());
				ctx.list->SetPipelineState(pso);
				D3D12_INDEX_BUFFER_VIEW ibv{ ibResB->GetGPUVirtualAddress(), sizeof(ibDataB), DXGI_FORMAT_R16_UINT };
				ctx.list->IASetIndexBuffer(&ibv);
				ctx.list->DrawIndexedInstanced(3, 1, startIdx, 0, 0);
				ctx.ExecuteAndWait();
			};

			// Sun-angle anisotropy test: L_left vs L_right on angled N=(0.5, 0, 0.866)
			drawPass(psoToon.Get(), 0, 1, -0.6f, 0.2f, 0.7746f);
			const auto t0Left = readMrtPx(0);
			const auto t1Masked = readMrtPx(1);
			const auto t2Masked = readMrtPx(2);

			drawPass(psoToon.Get(), 0, 1, 0.6f, 0.2f, 0.7746f);
			const auto t0Right = readMrtPx(0);

			drawPass(psoToon.Get(), 0, 0, 0.6f, 0.2f, 0.7746f);
			const auto t1Unmasked = readMrtPx(1);
			const auto t2Unmasked = readMrtPx(2);

			std::printf("  H7-38b (%s) toon: L_left=(%u,%u,%u) L_right=(%u,%u,%u) rimM=(%u) rimU=(%u) o2wM=(%u) o2wU=(%u)\n",
				profile, t0Left[0], t0Left[1], t0Left[2], t0Right[0], t0Right[1], t0Right[2],
				t1Masked[0], t1Unmasked[0], t2Masked[3], t2Unmasked[3]);

			H7Require(int(t0Right[0]) > int(t0Left[0]) + 40,
				"H7-38b sun-angle anisotropy shifts SV_Target0 strongly with real 3D light L");
			H7Require(t1Unmasked[0] >= 190 && t1Masked[0] <= 20,
				"H7-38b SV_Target1 rim suppressed to ~6% on masked texels and preserved on unmasked");
			H7Require(t2Masked[3] == 0 && t2Unmasked[3] >= 190,
				"H7-38b SV_Target2.w zeroed on masked texels and preserved on unmasked");

			// Outline PS test
			drawPass(psoOutline.Get(), 3, 1, 0.0f, 0.0f, 1.0f);
			const auto o0Masked = readMrtPx(0);
			const auto o1Masked = readMrtPx(1);
			drawPass(psoOutline.Get(), 3, 0, 0.0f, 0.0f, 1.0f);
			const auto o0Unmasked = readMrtPx(0);
			const auto o1Unmasked = readMrtPx(1);

			std::printf("  H7-38b (%s) outline: t0M=(%u,%u,%u) t0U=(%u,%u,%u) o1wM=(%u) o1wU=(%u)\n",
				profile, o0Masked[0], o0Masked[1], o0Masked[2], o0Unmasked[0], o0Unmasked[1], o0Unmasked[2],
				o1Masked[3], o1Unmasked[3]);

			H7Require(o0Masked[0] < o0Unmasked[0] / 2 && o1Masked[3] == 0 && o1Unmasked[3] >= 190,
				"H7-38b outline_main darkens SV_Target0.rgb and zeroes SV_Target1.w on masked v1.xy");
		}

		// Audit regression checks:
		// 1) Shared toon+outline .dxilp emits only the aux SRV count used by matched stages (1 on outline, not 3).
		// 2) Standalone toon_paint without toon_albedo passes validation without undefined N/V synthesis tokens.
		// 3) Repeated DX12ApplyDxilPsEpilogueFile hits inline spec cache cleanly without re-patching.
		{
			const auto sharedDxilpPath = dir / L"pb_inline_t_shared.dxilp";
			WriteH7TextFile(sharedDxilpPath,
				"; PB_DXIL_INLINE_V2\n"
				"uses_iniparams_buffer = 1\n"
				"aux_srv_count = 3\n"
				"stage = toon_albedo, blob=pb_inl_t_albedo.dxil, optional=1\n"
				"stage = outline_main, blob=pb_inl_t_outline.dxil, optional=1\n");
			const auto paintOnlyDxilpPath = dir / L"pb_inline_t_paintonly.dxilp";
			WriteH7TextFile(paintOnlyDxilpPath,
				"; PB_DXIL_INLINE_V2\n"
				"uses_iniparams_buffer = 0\n"
				"stage = toon_paint, blob=pb_inl_t_paint.dxil\n");

			const auto toonCode60 = compileNamedEntry(toonPsHlsl, L"toonFragment", L"ps_6_0");
			const auto outCode60 = compileNamedEntry(outlinePsHlsl, L"outlineFragment", L"ps_6_0");

			std::vector<uint8_t> sharedOut1, sharedOut2;
			std::string sDiag;
			const bool okShared1 = DX12ApplyDxilPsEpilogueFile(outCode60, sharedDxilpPath.wstring(), 120, sharedOut1, sDiag);
			H7Require(okShared1 && DX12ValidateCachedDxilReplacement(outCode60, sharedOut1, 120) &&
				DX12ShaderDetectAuxSrvs(sharedOut1.data(), sharedOut1.size()) == 1u,
				"H7-38b shared toon+outline .dxilp emits only matched stage aux SRV count (1) on outline PS");

			const bool okShared2 = DX12ApplyDxilPsEpilogueFile(outCode60, sharedDxilpPath.wstring(), 120, sharedOut2, sDiag);
			H7Require(okShared2 && sharedOut2 == sharedOut1,
				"H7-38b repeated PB_DXIL_INLINE_V2 apply returns cached patched DXIL identically");

			const auto celOnlyDxilpPath = dir / L"pb_inline_t_celonly.dxilp";
			WriteH7TextFile(celOnlyDxilpPath,
				"; PB_DXIL_INLINE_V2\n"
				"uses_iniparams_buffer = 0\n"
				"stage = toon_cel_shade, blob=pb_inl_t_cel.dxil\n");

			std::vector<uint8_t> celOnlyOut;
			std::string cDiag;
			const bool okCelOnly = DX12ApplyDxilPsEpilogueFile(toonCode60, celOnlyDxilpPath.wstring(), 120, celOnlyOut, cDiag);
			if (!okCelOnly)
				std::fprintf(stderr, "H7-38b standalone toon_cel_shade failed: %s\n", cDiag.c_str());
			H7Require(okCelOnly && DX12ValidateCachedDxilReplacement(toonCode60, celOnlyOut, 120) &&
				DX12ShaderDetectAuxSrvs(celOnlyOut.data(), celOnlyOut.size()) == 0u,
				"H7-38b standalone toon_cel_shade without toon_albedo validates cleanly with 0 aux SRVs");

			// Post-gamma toon PS where pow() prevents DXC from reassociating invM across channels.
			const char *toonPaintPsHlsl =
				"Texture2D<float4> gT3 : register(t3);\n"
				"SamplerState gS0 : register(s0);\n"
				"cbuffer CbCam : register(b0) { float4 gCamPos; float4 gParams; };\n"
				"struct PsIn { float4 pos : SV_Position; float2 uv0 : TEXCOORD0; float3 wpos : TEXCOORD2; };\n"
				"float4 main(PsIn i) : SV_Target0 {\n"
				"  float3 rawDiff = gT3.Sample(gS0, i.uv0).rgb;\n"
				"  float3 paint = pow(max(rawDiff, float3(0.0001, 0.0001, 0.0001)), 2.2);\n"
				"  float m96 = gParams.x * 0.96;\n"
				"  float invM = 0.96 - m96;\n"
				"  float3 lit = paint * invM + saturate(length(gCamPos.xyz - i.wpos)) * 0.01;\n"
				"  return float4(saturate(lit), 1.0);\n"
				"}\n";
			const auto toonPaintCode60 = compileNamedEntry(toonPaintPsHlsl, L"main", L"ps_6_0");
			std::vector<uint8_t> paintOnlyOut;
			std::string pDiag;
			const bool okPaintOnly = DX12ApplyDxilPsEpilogueFile(toonPaintCode60, paintOnlyDxilpPath.wstring(), 120, paintOnlyOut, pDiag);
			if (!okPaintOnly)
				std::fprintf(stderr, "H7-38b standalone toon_paint failed: %s\n", pDiag.c_str());
			H7Require(okPaintOnly && DX12ValidateCachedDxilReplacement(toonPaintCode60, paintOnlyOut, 120) &&
				DX12ShaderDetectAuxSrvs(paintOnlyOut.data(), paintOnlyOut.size()) == 0u,
				"H7-38b standalone toon_paint without toon_albedo validates cleanly with 0 aux SRVs");
		}
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-38b WARP PB_DXIL_INLINE_V2 had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-38-dxil-inline-sese-shaderregex\n");
}

void TestH738ShaderOverrideRegexExportsIniParamsPathsParity(ID3D12Device *device)
{
	std::printf("RUN parity-h7-38-shaderoverride-regex-exports-iniparams-paths\n");
	H7Require(device != nullptr, "H7-38 requires valid D3D12 device");

	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_38_parity";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / L"d3dx.ini";

	H7GpuContext ctx(device);

	// =========================================================================
	// Part 1: Compute explicitStages filter in FindShaderOverridesForPsoLocked
	// =========================================================================
	{
		const char *csSrc =
			"RWByteAddressBuffer outBuf : register(u0);\n"
			"[numthreads(1,1,1)] void main() { outBuf.Store(0, 11u); }\n";
		ComPtr<ID3DBlob> csBlob, errs;
		H7CheckHr(D3DCompile(csSrc, std::strlen(csSrc), nullptr, nullptr, nullptr,
			"main", "cs_5_0", 0, 0, &csBlob, &errs), "H7-38 Part 1 compile cs_5_0");
		const uint64_t csHash = DX12ModHashShaderBytecode(csBlob->GetBufferPointer(), csBlob->GetBufferSize());

		D3D12_ROOT_PARAMETER rp{};
		rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		rp.Descriptor = { 0, 0 };
		D3D12_ROOT_SIGNATURE_DESC rsd{ 1, &rp };
		ComPtr<ID3DBlob> rsBlob;
		H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr), "H7-38 Part 1 RS");
		ComPtr<ID3D12RootSignature> csRoot;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&csRoot)), "H7-38 Part 1 create RS");
		D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
		cpd.pRootSignature = csRoot.Get();
		cpd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
		ComPtr<ID3D12PipelineState> csPso;
		H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso)), "H7-38 Part 1 create PSO");
		auto *nativeCsPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get());

		std::ostringstream ini;
		ini << "[ShaderOverrideH738Cs]\nhash = " << std::hex << std::setw(16) << std::setfill('0') << csHash << "\n"
			<< "$cs_hit = 1\n"
			<< "[ShaderRegexH738Cs]\nshader_model = cs_5_0\n$cs_regex = 1\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-38 Part 1 load cs override + regex");

		DX12AcquireShaderOverrideMatchLock(nativeCsPso);
		std::vector<const Bunny::ShaderOverrideConfig *> allConfigs, explicitConfigs;
		FindShaderOverridesForPsoLocked(nativeCsPso, true, &allConfigs, 0);
		FindShaderOverridesForPsoLocked(nativeCsPso, true, &explicitConfigs, 1u << DX12ShaderFixIndex::compute);
		const size_t allCount = allConfigs.size();
		const size_t explicitCount = explicitConfigs.size();
		const std::wstring firstExplicit = explicitCount ? explicitConfigs.front()->section : L"";
		ReleaseSRWLockExclusive(&gModLock);

		H7Require(allCount == 2, "H7-38 Part 1 default explicitStages=0 returns both ShaderOverride and ShaderRegex");
		H7Require(explicitCount == 1 && !_wcsicmp(firstExplicit.c_str(), L"ShaderOverrideH738Cs"),
			"H7-38 Part 1 explicitStages compute bit suppresses ShaderRegex while keeping ShaderOverride");
	}

	// =========================================================================
	// Part 2: disassemble_undecipherable_custom_data in export_shaders & export_hlsl
	// =========================================================================
	{
		const auto makeOpaqueDxbc = [](const char *src) {
			ComPtr<ID3DBlob> compiled;
			H7CheckHr(D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr,
				"main", "cs_5_0", 0, 0, &compiled, nullptr), "H7-38 Part 2 compile base CS");
			std::vector<uint8_t> orig(static_cast<const uint8_t *>(compiled->GetBufferPointer()),
				static_cast<const uint8_t *>(compiled->GetBufferPointer()) + compiled->GetBufferSize());
			std::vector<uint8_t> asmListing;
			H7Require(DX12DisassembleDxbc(orig, asmListing, {}), "H7-38 Part 2 disassemble base CS");
			std::string asmText(asmListing.begin(), asmListing.end());
			const auto retPos = asmText.find("\nret");
			H7Require(retPos != std::string::npos, "H7-38 Part 2 find ret");
			asmText.insert(retPos, "\nundecipherable custom data 00001035 00000004 11223344 55667788");
			std::vector<char> asmChars(asmText.begin(), asmText.end());
			std::vector<AssemblerParseError> asmErrs;
			std::vector<uint8_t> opaqueBytes = AssembleFluganWithOptionalSignatureParsing(
				&asmChars, false, orig.data(), orig.size(), &asmErrs);
			H7Require(!opaqueBytes.empty() && asmErrs.empty(), "H7-38 Part 2 assemble opaque DXBC");
			return opaqueBytes;
		};
		const auto opaqueOffBytes = makeOpaqueDxbc(
			"cbuffer P : register(b0) { uint a; uint b; };\n"
			"RWByteAddressBuffer dst : register(u0);\n"
			"[numthreads(1,1,1)] void main() { dst.Store(0, b + 1u); }\n");
		const auto opaqueOnBytes = makeOpaqueDxbc(
			"cbuffer P : register(b0) { uint a; uint b; };\n"
			"RWByteAddressBuffer dst : register(u0);\n"
			"[numthreads(1,1,1)] void main() { dst.Store(0, b + 2u); }\n");
		const uint64_t opaqueOffHash = DX12ModHashShaderBytecode(opaqueOffBytes.data(), opaqueOffBytes.size());
		const uint64_t opaqueOnHash = DX12ModHashShaderBytecode(opaqueOnBytes.data(), opaqueOnBytes.size());

		D3D12_ROOT_PARAMETER rp[2]{};
		rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		rp[0].Constants = { 0, 0, 2 };
		rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		rp[1].Descriptor = { 0, 0 };
		D3D12_ROOT_SIGNATURE_DESC rsd{ 2, rp };
		ComPtr<ID3DBlob> rsBlob;
		H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr), "H7-38 Part 2 RS");
		ComPtr<ID3D12RootSignature> opRoot;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&opRoot)), "H7-38 Part 2 create RS");

		const auto cacheOff = dir / L"export_off";
		const auto cacheOn = dir / L"export_on";
		wchar_t stemOff[32], stemOn[32];
		swprintf_s(stemOff, L"%016llx-cs.txt", static_cast<unsigned long long>(opaqueOffHash));
		swprintf_s(stemOn, L"%016llx-cs.txt", static_cast<unsigned long long>(opaqueOnHash));

		const auto readText = [](const std::filesystem::path &p) {
			std::ifstream f(p, std::ios::binary);
			return std::string(std::istreambuf_iterator<char>(f), {});
		};

		// Off: export_shaders=1 + disassemble_undecipherable_custom_data=0
		WriteH7TextFile(iniPath,
			"[Rendering]\n"
			"cache_directory = " + cacheOff.string() + "\n"
			"export_shaders = 1\n"
			"disassemble_undecipherable_custom_data = 0\n");
		LoadH7Ini(iniPath, "H7-38 Part 2 load export_shaders custom_data=0");
		H7Require(!DX12GetShaderExportConfig().disassembleUndecipherableCustomData,
			"H7-38 Part 2 export config reflects disassemble_undecipherable_custom_data=0");
		{
			D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
			cpd.pRootSignature = opRoot.Get();
			cpd.CS = { opaqueOffBytes.data(), opaqueOffBytes.size() };
			ComPtr<ID3D12PipelineState> psoOff;
			H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&psoOff)), "H7-38 Part 2 create PSO off");
		}
		const std::string textOff = readText(cacheOff / stemOff);
		H7Require(!textOff.empty() && textOff.find("00001035 00000004 11223344 55667788") == std::string::npos,
			"H7-38 Part 2 export_shaders with disassemble_undecipherable_custom_data=0 omits raw opaque hex words");

		// On: export_shaders=1 + disassemble_undecipherable_custom_data=1
		WriteH7TextFile(iniPath,
			"[Rendering]\n"
			"cache_directory = " + cacheOn.string() + "\n"
			"export_shaders = 1\n"
			"disassemble_undecipherable_custom_data = 1\n");
		LoadH7Ini(iniPath, "H7-38 Part 2 load export_shaders custom_data=1");
		H7Require(DX12GetShaderExportConfig().disassembleUndecipherableCustomData,
			"H7-38 Part 2 export config reflects disassemble_undecipherable_custom_data=1");
		{
			D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
			cpd.pRootSignature = opRoot.Get();
			cpd.CS = { opaqueOnBytes.data(), opaqueOnBytes.size() };
			ComPtr<ID3D12PipelineState> psoOn;
			H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&psoOn)), "H7-38 Part 2 create PSO on");
		}
		const std::string textOn = readText(cacheOn / stemOn);
		H7Require(textOn.find("undecipherable custom data 00001035 00000004 11223344 55667788") != std::string::npos,
			"H7-38 Part 2 export_shaders with disassemble_undecipherable_custom_data=1 emits raw opaque hex words");
	}

	// =========================================================================
	// Part 3: Dynamic IniParams >512 float4s (x600, y1024, z1200) on WARP GPU
	// + Part 4: Relative shader path fallback from included sub/mod.ini to root dir
	// =========================================================================
	{
		const auto subDir = dir / L"sub";
		std::filesystem::create_directories(subDir, ec);

		// Place shader in ROOT dir (`dir`), NOT in `sub/`!
		const auto sharedCsPath = dir / L"h7_38_high_iniparams_cs.hlsl";
		WriteH7TextFile(sharedCsPath,
			"Texture1D<float4> IniParams : register(t120);\n"
			"RWByteAddressBuffer outBuf : register(u0);\n"
			"[numthreads(1,1,1)]\n"
			"void main() {\n"
			"  uint a = (uint)IniParams.Load(int2(600, 0)).x;\n"
			"  uint b = (uint)IniParams.Load(int2(1024, 0)).y;\n"
			"  uint c = (uint)IniParams.Load(int2(1200, 0)).z;\n"
			"  outBuf.Store(0, a + b + c);\n"
			"}\n");

		// Trigger compute shader from a dummy game dispatch
		const char *trigCs =
			"RWByteAddressBuffer dummy : register(u0);\n"
			"[numthreads(1,1,1)] void main() { dummy.Store(0, 1u); }\n";
		ComPtr<ID3DBlob> trigBlob;
		H7CheckHr(D3DCompile(trigCs, std::strlen(trigCs), nullptr, nullptr, nullptr,
			"main", "cs_5_0", 0, 0, &trigBlob, nullptr), "H7-38 Part 3 trigger CS");
		const uint64_t trigHash = DX12ModHashShaderBytecode(trigBlob->GetBufferPointer(), trigBlob->GetBufferSize());

		D3D12_ROOT_PARAMETER rp{};
		rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		rp.Descriptor = { 0, 0 };
		D3D12_ROOT_SIGNATURE_DESC rsd{ 1, &rp };
		ComPtr<ID3DBlob> rsBlob;
		H7CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr), "H7-38 Part 3 RS");
		ComPtr<ID3D12RootSignature> trigRoot;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&trigRoot)), "H7-38 Part 3 create RS");
		D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
		cpd.pRootSignature = trigRoot.Get();
		cpd.CS = { trigBlob->GetBufferPointer(), trigBlob->GetBufferSize() };
		ComPtr<ID3D12PipelineState> trigPso;
		H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&trigPso)), "H7-38 Part 3 create PSO");

		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = 256;
		bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> dummyBuf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&dummyBuf)), "H7-38 Part 3 dummyBuf");

		// Included sub-INI references `cs = h7_38_high_iniparams_cs.hlsl` (relative -> falls back to root dir!)
		{
			std::ostringstream subIni;
			subIni << "[CustomShaderH738HighIni]\n"
				<< "cs = h7_38_high_iniparams_cs.hlsl\n"
				<< "cs-u0 = cs-u0\n"
				<< "dispatch = 1, 1, 1\n"
				<< "[ShaderOverrideH738Trigger]\n"
				<< "hash = " << std::hex << std::setw(16) << std::setfill('0') << trigHash << "\n"
				<< "handling = skip\n"
				<< "run = CustomShaderH738HighIni\n";
			WriteH7TextFile(subDir / L"mod.ini", subIni.str());
		}

		std::ostringstream ini;
		ini << "[Include]\ninclude = sub\\mod.ini\n"
			<< "[Constants]\n"
			<< "global $ini_w = 0\n"
			<< "x600 = 42\n"
			<< "y1024 = 99\n"
			<< "z1200 = 7\n"
			<< "[ShaderOverrideH738Width]\n"
			<< "hash = " << std::hex << std::setw(16) << std::setfill('0') << trigHash << "\n"
			<< "allow_duplicate_hash = overrule\n"
			<< "$ini_w = iniparams->width\n"
			<< "handling = skip\n"
			<< "run = CustomShader\\sub\\mod.ini\\H738HighIni\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-38 Part 3/4 load high IniParams + included fallback shader");

		// Verify ResolveStageFilePath falls back from subDir to root config dir (`dir`)
		const std::wstring resolved = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(
			L"h7_38_high_iniparams_cs.hlsl", subDir.wstring(), L"");
		H7Require(!resolved.empty() && std::filesystem::equivalent(resolved, sharedCsPath, ec),
			"H7-38 Part 4 ResolveStageFilePath falls back to root config directory");

		H7Require(Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count() == 1201u,
			"H7-38 Part 3 ActiveIniParamsFloat4Count dynamically grew to 1201 for z1200");

		// Verify padded names remain rejected while unpadded high slots pack properly
		{
			std::unordered_map<std::wstring, double> g{
				{ L"x600", 42.0 }, { L"y1024", 99.0 }, { L"z1200", 7.0 }, { L"x0600", 999.0 }
			};
			std::vector<float> buf(1201u * 4u, 0.0f);
			Bunny::DX12CustomShaderRegisters::WriteGlobals(g, buf);
			H7Require(buf[600u * 4u + 0u] == 42.0f && buf[1024u * 4u + 1u] == 99.0f && buf[1200u * 4u + 2u] == 7.0f,
				"H7-38 Part 3 WriteGlobals packs >512 slots accurately and ignores padded x0600");
		}

		ctx.Reset();
		ctx.list->SetComputeRootSignature(trigRoot.Get());
		ctx.list->SetComputeRootUnorderedAccessView(0, dummyBuf->GetGPUVirtualAddress());
		ctx.list->SetPipelineState(trigPso.Get());
		ctx.list->Dispatch(1, 1, 1);
		ctx.ExecuteAndWait();

		H7Require(MigotoCommandVmUtils::State{}.Evaluate(L"$ini_w") == 1201.0,
			"H7-38 Part 3 iniparams.width reports dynamic 1201 float4 count");

		// Read back dummyBuf UAV written directly by CustomShaderH738HighIni (cs-u0 = cs-u0) on WARP GPU
		ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, 256);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { dummyBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b);
		ctx.list->CopyBufferRegion(rb.Get(), 0, dummyBuf.Get(), 0, sizeof(uint32_t));
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		void *p = nullptr;
		const D3D12_RANGE rng{ 0, sizeof(uint32_t) };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-38 Part 3 map rb");
		const uint32_t gpuSum = *static_cast<const uint32_t *>(p);
		rb->Unmap(0, nullptr);
		if (gpuSum != 148u)
			std::fprintf(stderr, "H7-38 Part 3 gpuSum=%u expected=148\n", gpuSum);
		H7Require(gpuSum == 148u, "H7-38 Part 3+4 WARP GPU read IniParams[600].x + [1024].y + [1200].z = 148 via fallback-resolved CS");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-38 WARP parity test had 0 debug errors");

	ReloadEmptyH7Ini(dir);
	H7Require(Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count() == Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count,
		"H7-38 reloading empty INI resets ActiveIniParamsFloat4Count back to default 512");
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-38-shaderoverride-regex-exports-iniparams-paths\n");
}

void TestH739DumpUsageContinuousRecordingParity(ID3D12Device *device)
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_39_dump_usage";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const std::filesystem::path shaderFixesDir = dir / L"ShaderFixes";
	std::filesystem::create_directories(shaderFixesDir, ec);

	H7GpuContext ctx(device);
	DX12ClearShaderRuntimeUsage();

	// Compile simple VS, PS (t0 + b0), and CS (u0 + b0)
	const char *vsSrc = R"(
float4 main(uint vid : SV_VertexID) : SV_Position {
	float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
	return float4(p[vid % 3], 0.5, 1.0);
}
)";
	const char *psSrc = R"(
Texture2D<float4> gTex : register(t0);
cbuffer Cb0 : register(b0) { float4 gTint; };
float4 main(float4 pos : SV_Position) : SV_Target0 {
	return gTex.Load(int3(0, 0, 0)) + gTint;
}
)";
	const char *csSrc = R"(
cbuffer Cb0 : register(b0) { uint4 gVal; };
RWBuffer<uint> gOut : register(u0);
[numthreads(1,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
	gOut[0] = gVal.x + 7u;
}
)";
	ComPtr<ID3DBlob> vsBlob, psBlob, csBlob, errBlob;
	H7CheckHr(D3DCompile(vsSrc, std::strlen(vsSrc), "h739_vs.hlsl", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob), "H7-39 compile VS");
	H7CheckHr(D3DCompile(psSrc, std::strlen(psSrc), "h739_ps.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &errBlob), "H7-39 compile PS");
	H7CheckHr(D3DCompile(csSrc, std::strlen(csSrc), "h739_cs.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &csBlob, &errBlob), "H7-39 compile CS");

	// Graphics root signature: [0]=DescriptorTable(SRV t0, PS), [1]=RootCBV(b0, PS)
	D3D12_DESCRIPTOR_RANGE gfxRange{};
	gfxRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	gfxRange.NumDescriptors = 1;
	gfxRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER gfxParams[2]{};
	gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[0].DescriptorTable = { 1, &gfxRange };
	gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	gfxParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[1].Descriptor = { 0, 0 };
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 2, gfxParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> gfxRsBlob, csRsBlob;
	H7CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &errBlob), "H7-39 serialize gfx RS");
	ComPtr<ID3D12RootSignature> gfxRootSig;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRootSig)), "H7-39 create gfx RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gpsoDesc{};
	gpsoDesc.pRootSignature = gfxRootSig.Get();
	gpsoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gpsoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gpsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gpsoDesc.SampleMask = UINT_MAX;
	gpsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gpsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gpsoDesc.DepthStencilState.DepthEnable = TRUE;
	gpsoDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	gpsoDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	gpsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gpsoDesc.NumRenderTargets = 1;
	gpsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gpsoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	gpsoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> gfxPso;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpsoDesc, IID_PPV_ARGS(&gfxPso)), "H7-39 create gfx PSO");

	// Compute root signature: [0]=DescriptorTable(UAV u0), [1]=RootCBV(b0)
	D3D12_DESCRIPTOR_RANGE csRange{};
	csRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	csRange.NumDescriptors = 1;
	csRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER csParams[2]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	csParams[0].DescriptorTable = { 1, &csRange };
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	csParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	csParams[1].Descriptor = { 0, 0 };
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 2, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &errBlob), "H7-39 serialize cs RS");
	ComPtr<ID3D12RootSignature> csRootSig;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(), IID_PPV_ARGS(&csRootSig)), "H7-39 create cs RS");

	D3D12_COMPUTE_PIPELINE_STATE_DESC cpsoDesc{};
	cpsoDesc.pRootSignature = csRootSig.Get();
	cpsoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso;
	H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpsoDesc, IID_PPV_ARGS(&csPso)), "H7-39 create cs PSO");

	// Resources (all via wrappedDevice so descriptor/resource tracking records them)
	D3D12_HEAP_PROPERTIES defHeap{};
	defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_HEAP_PROPERTIES uplHeap{};
	uplHeap.Type = D3D12_HEAP_TYPE_UPLOAD;

	D3D12_RESOURCE_DESC texDesc{};
	texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texDesc.Width = 16;
	texDesc.Height = 16;
	texDesc.DepthOrArraySize = 1;
	texDesc.MipLevels = 1;
	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12Resource> srvTex, copySrcTex, copyDstTex;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&srvTex)), "H7-39 srvTex");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
		D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&copySrcTex)), "H7-39 copySrcTex");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copyDstTex)), "H7-39 copyDstTex");

	D3D12_RESOURCE_DESC rtDesc = texDesc;
	rtDesc.Width = 32;
	rtDesc.Height = 32;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rtTex;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)), "H7-39 rtTex");

	D3D12_RESOURCE_DESC dsDesc = rtDesc;
	dsDesc.Format = DXGI_FORMAT_D32_FLOAT;
	dsDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> dsTex;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &dsDesc,
		D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&dsTex)), "H7-39 dsTex");

	D3D12_RESOURCE_DESC cbDesc{};
	cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	cbDesc.Width = 256;
	cbDesc.Height = 1;
	cbDesc.DepthOrArraySize = 1;
	cbDesc.MipLevels = 1;
	cbDesc.SampleDesc.Count = 1;
	cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> cbBuf, copySrcBuf, copyDstBuf;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&uplHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cbBuf)), "H7-39 cbBuf");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&uplHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&copySrcBuf)), "H7-39 copySrcBuf");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copyDstBuf)), "H7-39 copyDstBuf");

	D3D12_RESOURCE_DESC uavBufDesc = cbDesc;
	uavBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> uavBuf;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavBuf)), "H7-39 uavBuf");

	// Heaps & Views
	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
	srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	srvHeapDesc.NumDescriptors = 4;
	srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "H7-39 srvHeap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE uavCpu1{ srvCpu0.ptr + srvInc };
	const D3D12_GPU_DESCRIPTOR_HANDLE srvGpu0 = srvHeap->GetGPUDescriptorHandleForHeapStart();
	const D3D12_GPU_DESCRIPTOR_HANDLE uavGpu1{ srvGpu0.ptr + srvInc };

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(srvTex.Get(), &srvDesc, srvCpu0);

	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = DXGI_FORMAT_R32_UINT;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.FirstElement = 0;
	uavDesc.Buffer.NumElements = 64;
	ctx.wrappedDevice->CreateUnorderedAccessView(uavBuf.Get(), nullptr, &uavDesc, uavCpu1);

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-39 rtvHeap");
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvCpu);

	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "H7-39 dsvHeap");
	const D3D12_CPU_DESCRIPTOR_HANDLE dsvCpu = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateDepthStencilView(dsTex.Get(), nullptr, dsvCpu);

	auto runFrame = [&]() {
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);

		D3D12_VIEWPORT vp{ 0.f, 0.f, 32.f, 32.f, 0.f, 1.f };
		D3D12_RECT sc{ 0, 0, 32, 32 };
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, &dsvCpu);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(gfxRootSig.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu0);
		ctx.list->SetGraphicsRootConstantBufferView(1, cbBuf->GetGPUVirtualAddress());
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		ctx.list->SetComputeRootSignature(csRootSig.Get());
		ctx.list->SetComputeRootDescriptorTable(0, uavGpu1);
		ctx.list->SetComputeRootConstantBufferView(1, cbBuf->GetGPUVirtualAddress());
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->Dispatch(1, 1, 1);

		ctx.list->CopyResource(copyDstTex.Get(), copySrcTex.Get());
		ctx.list->CopyBufferRegion(copyDstBuf.Get(), 0, copySrcBuf.Get(), 0, 64);
		ctx.ExecuteAndWait();
	};

	// Phase 1: dump_usage = 0 -> hot-path flag OFF, nothing recorded, dump disabled
	{
		const std::filesystem::path iniPath = dir / L"d3dx_off.ini";
		std::ofstream out(iniPath, std::ios::binary);
		out << "[Rendering]\noverride_directory = " << shaderFixesDir.string() << "\ndump_usage = 0\n";
		out.close();
		LoadH7Ini(iniPath, "H7-39 load dump_usage=0 INI");
		DX12HotPathState::Update();
		H7Require(!DX12HotPathState::dumpUsageActive.load(std::memory_order_acquire), "H7-39 dumpUsageActive false when dump_usage=0");
		H7Require((DX12HotPathState::HookWorkFlags.load(std::memory_order_acquire) & DX12HotPathState::FLAG_DUMP_USAGE) == 0,
			"H7-39 FLAG_DUMP_USAGE cleared when dump_usage=0");
		DX12ClearShaderRuntimeUsage();
		runFrame();
		H7Require(!DX12DumpShaderUsageIfEnabled(), "H7-39 DX12DumpShaderUsageIfEnabled false when dump_usage=0");
		const std::filesystem::path probeDir = dir / L"probe_off";
		H7Require(DX12DumpShaderUsageToDirectory(probeDir.c_str()), "H7-39 direct dump probe_off");
		std::ifstream in(probeDir / L"ShaderUsage.txt", std::ios::binary);
		const std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		H7Require(xml.find("<CopySource ") == std::string::npos, "H7-39 dump_usage=0 did not record CopySource");
		H7Require(xml.find("<RenderTarget>") == std::string::npos, "H7-39 dump_usage=0 did not record RenderTarget usage");
	}

	// Phase 2: dump_usage = 1 WITHOUT F8 Frame Analysis -> continuous SRV/CBV/UAV/RT/DSV/CopySource recording
	{
		const std::filesystem::path iniPath = dir / L"d3dx_on.ini";
		std::ofstream out(iniPath, std::ios::binary);
		out << "[Rendering]\noverride_directory = " << shaderFixesDir.string() << "\ndump_usage = 1\n";
		out.close();
		LoadH7Ini(iniPath, "H7-39 load dump_usage=1 INI");
		DX12HotPathState::Update();
		H7Require(!DX12FrameAnalysisState::IsActive(), "H7-39 Frame Analysis is NOT active");
		H7Require(DX12HotPathState::dumpUsageActive.load(std::memory_order_acquire), "H7-39 dumpUsageActive true when dump_usage=1");
		H7Require((DX12HotPathState::HookWorkFlags.load(std::memory_order_acquire) & DX12HotPathState::FLAG_DUMP_USAGE) != 0,
			"H7-39 FLAG_DUMP_USAGE set when dump_usage=1");

		DX12ClearShaderRuntimeUsage();
		runFrame();
		H7Require(DX12DumpShaderUsageIfEnabled(), "H7-39 DX12DumpShaderUsageIfEnabled writes ShaderUsage.txt");

		std::ifstream in(shaderFixesDir / L"ShaderUsage.txt", std::ios::binary);
		H7Require(in.good(), "H7-39 open ShaderUsage.txt");
		const std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		H7Require(xml.find("<PixelShader ") != std::string::npos, "H7-39 ShaderUsage.txt contains PixelShader");
		H7Require(xml.find("<VertexShader ") != std::string::npos, "H7-39 ShaderUsage.txt contains VertexShader");
		H7Require(xml.find("<ComputeShader ") != std::string::npos, "H7-39 ShaderUsage.txt contains ComputeShader");
		// Populated (non-self-closing) per-shader register/UAV/output tags:
		H7Require(xml.find("id=\"t0\"") != std::string::npos && xml.find("</Register>") != std::string::npos,
			"H7-39 ShaderUsage.txt recorded populated t0 SRV binding");
		H7Require(xml.find("id=\"cb0\"") != std::string::npos,
			"H7-39 ShaderUsage.txt recorded cb0 CBV binding");
		H7Require(xml.find("id=\"u0\"") != std::string::npos && xml.find("</UAV>") != std::string::npos,
			"H7-39 ShaderUsage.txt recorded populated u0 UAV binding");
		H7Require(xml.find("  <RenderTarget>") != std::string::npos && xml.find("</RenderTarget>") != std::string::npos,
			"H7-39 ShaderUsage.txt recorded per-shader RenderTarget usage");
		H7Require(xml.find("  <DepthTarget>") != std::string::npos && xml.find("</DepthTarget>") != std::string::npos,
			"H7-39 ShaderUsage.txt recorded per-shader DepthTarget usage");
		// Top-level summary sections:
		H7Require(xml.find("<RenderTarget hash=\"") != std::string::npos, "H7-39 summary RenderTarget present");
		H7Require(xml.find("<DepthTarget hash=\"") != std::string::npos, "H7-39 summary DepthTarget present");
		H7Require(xml.find("<UAV hash=\"") != std::string::npos, "H7-39 summary UAV present");
		H7Require(xml.find("<Register hash=\"") != std::string::npos, "H7-39 summary Register present");
		H7Require(xml.find("<CopySource hash=\"") != std::string::npos, "H7-39 summary CopySource present");
		H7Require(xml.find("type=\"Texture2D\" width=\"16\" height=\"16\"") != std::string::npos,
			"H7-39 CopySource/Register captured Texture2D 16x16 metadata");
		H7Require(xml.find("type=\"Buffer\" byte_width=\"256\"") != std::string::npos,
			"H7-39 CopySource/UAV/Register captured Buffer 256B metadata");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-39 WARP parity test had 0 debug errors");

	DX12ClearShaderRuntimeUsage();
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	H7Require(!DX12HotPathState::dumpUsageActive.load(std::memory_order_acquire), "H7-39 reload empty resets dumpUsageActive");
	H7Require((DX12HotPathState::HookWorkFlags.load(std::memory_order_acquire) & DX12HotPathState::FLAG_DUMP_USAGE) == 0,
		"H7-39 reload empty clears FLAG_DUMP_USAGE");
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-39-dump-usage-continuous-recording\n");
}

void TestH740RasterizerDisableScissorRestoreGuardParity(ID3D12Device *device)
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_40_scissor_guard";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);

	const char *vsSrc = R"(
float4 main(uint vid : SV_VertexID) : SV_Position {
	float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
	return float4(p[vid % 3], 0.5, 1.0);
}
)";
	const char *psGreenSrc = R"(
float4 main(float4 pos : SV_Position) : SV_Target0 { return float4(0.0, 1.0, 0.0, 1.0); }
)";
	const char *psBlueSrc = R"(
float4 main(float4 pos : SV_Position) : SV_Target0 { return float4(0.0, 0.0, 1.0, 1.0); }
)";
	const char *psYellowSrc = R"(
float4 main(float4 pos : SV_Position) : SV_Target0 { return float4(1.0, 1.0, 0.0, 1.0); }
)";
	const std::filesystem::path inlineVsPath = dir / L"inline_vs.hlsl";
	const std::filesystem::path inlinePsRedPath = dir / L"inline_ps_red.hlsl";
	WriteH7TextFile(inlineVsPath, vsSrc);
	WriteH7TextFile(inlinePsRedPath,
		"float4 main(float4 pos : SV_Position) : SV_Target0 { return float4(1.0, 0.0, 0.0, 1.0); }\n");

	ComPtr<ID3DBlob> vsBlob, psGreenBlob, psBlueBlob, psYellowBlob, errBlob;
	H7CheckHr(D3DCompile(vsSrc, std::strlen(vsSrc), "h740_vs.hlsl", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob), "H7-40 VS");
	H7CheckHr(D3DCompile(psGreenSrc, std::strlen(psGreenSrc), "h740_psg.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psGreenBlob, &errBlob), "H7-40 PS green");
	H7CheckHr(D3DCompile(psBlueSrc, std::strlen(psBlueSrc), "h740_psb.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlueBlob, &errBlob), "H7-40 PS blue");
	H7CheckHr(D3DCompile(psYellowSrc, std::strlen(psYellowSrc), "h740_psy.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psYellowBlob, &errBlob), "H7-40 PS yellow");

	const uint64_t psBlueHash = DX12ModHashShaderBytecode(psBlueBlob->GetBufferPointer(), psBlueBlob->GetBufferSize());
	const uint64_t psYellowHash = DX12ModHashShaderBytecode(psYellowBlob->GetBufferPointer(), psYellowBlob->GetBufferSize());

	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob), "H7-40 RS blob");
	ComPtr<ID3D12RootSignature> rootSig;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rootSig)), "H7-40 RS");

	auto makePso = [&](ID3DBlob *ps) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rootSig.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H7-40 PSO");
		return pso;
	};
	ComPtr<ID3D12PipelineState> psoGreen = makePso(psGreenBlob.Get());
	ComPtr<ID3D12PipelineState> psoBlue = makePso(psBlueBlob.Get());
	ComPtr<ID3D12PipelineState> psoYellow = makePso(psYellowBlob.Get());

	D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC rtDesc{};
	rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rtDesc.Width = 4;
	rtDesc.Height = 4;
	rtDesc.DepthOrArraySize = 1;
	rtDesc.MipLevels = 1;
	rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtDesc.SampleDesc.Count = 1;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rt1, rt2;
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt1)), "H7-40 rt1");
	H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt2)), "H7-40 rt2");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H7-40 rtvHeap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv1 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv2{ rtv1.ptr + rtvInc };
	ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rtv1);
	ctx.wrappedDevice->CreateRenderTargetView(rt2.Get(), nullptr, rtv2);

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	UINT64 rbBytes = 0;
	device->GetCopyableFootprints(&rtDesc, 0, 1, 0, &fp, nullptr, nullptr, &rbBytes);
	ComPtr<ID3D12Resource> rb = CreateH7ReadbackBuffer(device, rbBytes);

	auto readPixel = [&](ID3D12Resource *rt, UINT x, UINT y) -> std::array<uint8_t, 4> {
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { rt, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b);
		D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
		srcLoc.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dstLoc.PlacedFootprint = fp;
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		void *p = nullptr;
		const D3D12_RANGE r{ 0, static_cast<SIZE_T>(rbBytes) };
		H7CheckHr(rb->Map(0, &r, &p), "H7-40 map rb");
		const uint8_t *row = static_cast<const uint8_t *>(p) + fp.Offset + y * fp.Footprint.RowPitch + x * 4u;
		const std::array<uint8_t, 4> px{ row[0], row[1], row[2], row[3] };
		rb->Unmap(0, nullptr);
		return px;
	};

	// Config with rasterizer_disable_scissor = 1, deferred pass draw, and inline scissor_enable = true draw
	const std::filesystem::path iniOnPath = dir / L"d3dx_on.ini";
	{
		std::ostringstream ini;
		ini << "[Rendering]\n"
			<< "rasterizer_disable_scissor = 1\n"
			<< "[CustomShaderH740Defer]\n"
			<< "defer = end_render_pass\n"
			<< "draw = from_caller\n"
			<< "[ShaderOverrideH740DeferTrigger]\n"
			<< "hash = " << std::hex << std::setw(16) << std::setfill('0') << psBlueHash << "\n"
			<< "handling = skip\n"
			<< "run = CustomShaderH740Defer\n"
			<< "[CustomShaderH740InlineScissorOn]\n"
			<< "scope = inline\n"
			<< "vs = inline_vs.hlsl\n"
			<< "ps = inline_ps_red.hlsl\n"
			<< "scissor_enable = true\n"
			<< "draw = 3, 0\n"
			<< "[ShaderOverrideH740InlineTrigger]\n"
			<< "hash = " << std::hex << std::setw(16) << std::setfill('0') << psYellowHash << "\n"
			<< "handling = skip\n"
			<< "run = CustomShaderH740InlineScissorOn\n";
		WriteH7TextFile(iniOnPath, ini.str());
	}
	LoadH7Ini(iniOnPath, "H7-40 load rasterizer_disable_scissor=1 INI");
	DX12HotPathState::Update();
	H7Require(DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_acquire),
		"H7-40 rasterizerDisableScissor active");

	const FLOAT black[4] = { 0.f, 0.f, 0.f, 1.f };
	const D3D12_VIEWPORT vp{ 0.f, 0.f, 4.f, 4.f, 0.f, 1.f };
	const D3D12_RECT tightSc{ 0, 0, 1, 1 };
	const D3D12_RECT fullSc{ 0, 0, 4, 4 };

	// Part A: Deferred RenderPass draw + FlushDeferredRenderPassDraws on OMSetRenderTargets must keep wide scissor
	{
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtv2, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &tightSc);
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(rootSig.Get());
		ctx.list->SetPipelineState(psoBlue.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0); // queued as deferred draw on rt1
		// Switch RT -> triggers FlushDeferredRenderPassDraws (draws blue to rt1, then restores caller state!)
		ctx.list->OMSetRenderTargets(1, &rtv2, FALSE, nullptr);
		// Draw green on rt2 WITHOUT re-calling RSSetScissorRects!
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();

		const auto rt1p33 = readPixel(rt1.Get(), 3, 3);
		const auto rt2p33 = readPixel(rt2.Get(), 3, 3);
		H7Require(rt1p33[2] >= 250 && rt1p33[0] == 0 && rt1p33[1] == 0,
			"H7-40 Part A deferred draw kept wide scissor at (3,3)");
		H7Require(rt2p33[1] >= 250 && rt2p33[0] == 0 && rt2p33[2] == 0,
			"H7-40 Part A FlushDeferredRenderPassDraws restored wide scissor for subsequent game draw at (3,3)");
	}

	// Part B + Part C: InternalReplay RSSetScissorRects does not clobber saved tightSc;
	// inline custom draw with scissor_enable=true clips to tightSc (0,0) only,
	// and restores wide scissor so subsequent game draw hits (3,3)!
	{
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtv2, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &tightSc);
		{
			DX12InternalReplayScope replay;
			ctx.list->RSSetScissorRects(1, &fullSc); // must NOT overwrite saved tightSc
		}
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(rootSig.Get());
		ctx.list->SetPipelineState(psoYellow.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0); // runs CustomShaderH740InlineScissorOn (red, scissor_enable=true -> tightSc)

		// Now switch to rt2 (no RSSetScissorRects!) and draw normal game green -> must hit (3,3) via restored wide scissor
		ctx.list->OMSetRenderTargets(1, &rtv2, FALSE, nullptr);
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();

		const auto rt1p00 = readPixel(rt1.Get(), 0, 0);
		const auto rt1p33 = readPixel(rt1.Get(), 3, 3);
		const auto rt2p33 = readPixel(rt2.Get(), 3, 3);
		H7Require(rt1p00[0] >= 250 && rt1p00[1] == 0, "H7-40 Part B/C inline scissor_enable=true drew red at (0,0)");
		H7Require(rt1p33[0] == 0 && rt1p33[1] == 0 && rt1p33[2] == 0,
			"H7-40 Part B/C inline scissor_enable=true clipped (3,3) using preserved tightSc (not clobbered by InternalReplay)");
		H7Require(rt2p33[1] >= 250 && rt2p33[0] == 0,
			"H7-40 Part B inline draw restored wide scissor for subsequent game draw at (3,3)");
	}

	// Part D: rasterizer_disable_scissor = 0 restores normal clipping
	{
		ReloadEmptyH7Ini(dir);
		DX12HotPathState::Update();
		H7Require(!DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_acquire),
			"H7-40 reload empty disables rasterizerDisableScissor");

		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &tightSc);
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(rootSig.Get());
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();

		const auto p00 = readPixel(rt1.Get(), 0, 0);
		const auto p33 = readPixel(rt1.Get(), 3, 3);
		H7Require(p00[1] >= 250, "H7-40 Part D disabled mode drew green at (0,0)");
		H7Require(p33[0] == 0 && p33[1] == 0 && p33[2] == 0, "H7-40 Part D disabled mode clipped (3,3)");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-40 WARP parity test had 0 debug errors");
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-40-rasterizer-disable-scissor-restore-guard\n");
}

void TestH741ExecuteIndirectThisAndReflectionFidelityParity(ID3D12Device *device)
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_41_indirect_and_reflection";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);

	// Part 1 & Part 2: ExecuteIndirect (DrawInstancedIndirect + DispatchIndirect) exposes argumentBuffer as `this`
	{
		const char *vsSrc = R"(
float4 main(uint vid : SV_VertexID) : SV_Position {
	float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
	return float4(p[vid % 3], 0.5, 1.0);
}
)";
		const char *psSrc = R"(
float4 main(float4 pos : SV_Position) : SV_Target0 { return float4(0.25, 0.5, 0.75, 1.0); }
)";
		const char *csSrc = R"(
RWBuffer<uint> gOut : register(u0);
[numthreads(1,1,1)]
void main(uint3 id : SV_DispatchThreadID) { gOut[0] = 0x41u; }
)";
		ComPtr<ID3DBlob> vsBlob, psBlob, csBlob, errBlob;
		H7CheckHr(D3DCompile(vsSrc, std::strlen(vsSrc), "h741_vs.hlsl", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob), "H7-41 VS");
		H7CheckHr(D3DCompile(psSrc, std::strlen(psSrc), "h741_ps.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &errBlob), "H7-41 PS");
		H7CheckHr(D3DCompile(csSrc, std::strlen(csSrc), "h741_cs.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &csBlob, &errBlob), "H7-41 CS");
		const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
		const uint64_t csHash = DX12ModHashShaderBytecode(csBlob->GetBufferPointer(), csBlob->GetBufferSize());

		D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> gfxRsBlob, csRsBlob;
		H7CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &errBlob), "H7-41 gfx RS blob");
		ComPtr<ID3D12RootSignature> gfxRootSig;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRootSig)), "H7-41 gfx RS");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC gpsoDesc{};
		gpsoDesc.pRootSignature = gfxRootSig.Get();
		gpsoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		gpsoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		gpsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gpsoDesc.SampleMask = UINT_MAX;
		gpsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gpsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gpsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gpsoDesc.NumRenderTargets = 1;
		gpsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gpsoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> gfxPso;
		H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpsoDesc, IID_PPV_ARGS(&gfxPso)), "H7-41 gfx PSO");

		D3D12_DESCRIPTOR_RANGE uavRange{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
		D3D12_ROOT_PARAMETER csParam{};
		csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		csParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		csParam.DescriptorTable = { 1, &uavRange };
		D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		H7CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &errBlob), "H7-41 cs RS blob");
		ComPtr<ID3D12RootSignature> csRootSig;
		H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(), IID_PPV_ARGS(&csRootSig)), "H7-41 cs RS");

		D3D12_COMPUTE_PIPELINE_STATE_DESC cpsoDesc{};
		cpsoDesc.pRootSignature = csRootSig.Get();
		cpsoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
		ComPtr<ID3D12PipelineState> csPso;
		H7CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpsoDesc, IID_PPV_ARGS(&csPso)), "H7-41 cs PSO");

		D3D12_INDIRECT_ARGUMENT_DESC drawArgDesc{};
		drawArgDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
		D3D12_COMMAND_SIGNATURE_DESC drawSigDesc{ sizeof(D3D12_DRAW_ARGUMENTS), 1, &drawArgDesc, 0 };
		ComPtr<ID3D12CommandSignature> drawCmdSig;
		H7CheckHr(ctx.wrappedDevice->CreateCommandSignature(&drawSigDesc, nullptr, IID_PPV_ARGS(&drawCmdSig)), "H7-41 draw cmd sig");

		D3D12_INDIRECT_ARGUMENT_DESC dispArgDesc{};
		dispArgDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
		D3D12_COMMAND_SIGNATURE_DESC dispSigDesc{ sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &dispArgDesc, 0 };
		ComPtr<ID3D12CommandSignature> dispCmdSig;
		H7CheckHr(ctx.wrappedDevice->CreateCommandSignature(&dispSigDesc, nullptr, IID_PPV_ARGS(&dispCmdSig)), "H7-41 disp cmd sig");

		// Upload-backed indirect argument buffers (GENERIC_READ includes INDIRECT_ARGUMENT + COPY_SOURCE!)
		auto makeArgBuf = [&](UINT64 byteWidth, const void *initData, size_t initBytes) {
			D3D12_HEAP_PROPERTIES upl{ D3D12_HEAP_TYPE_UPLOAD };
			D3D12_RESOURCE_DESC bd{};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = byteWidth;
			bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
			bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> res;
			H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upl, D3D12_HEAP_FLAG_NONE, &bd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&res)), "H7-41 argBuf");
			void *p = nullptr;
			H7CheckHr(res->Map(0, nullptr, &p), "H7-41 map argBuf");
			std::memset(p, 0, static_cast<size_t>(byteWidth));
			std::memcpy(p, initData, initBytes);
			res->Unmap(0, nullptr);
			return res;
		};
		std::array<uint32_t, 8> drawArgsData{};
		drawArgsData[0] = 3; drawArgsData[1] = 1; drawArgsData[2] = 0; drawArgsData[3] = 0;
		const float drawProbeVal = 42.5f;
		std::memcpy(&drawArgsData[4], &drawProbeVal, sizeof(float));
		ComPtr<ID3D12Resource> drawArgBuf = makeArgBuf(256, drawArgsData.data(), sizeof(drawArgsData));

		std::array<uint32_t, 8> dispArgsData{};
		dispArgsData[0] = 1; dispArgsData[1] = 1; dispArgsData[2] = 1;
		const float dispProbeVal = 77.25f;
		std::memcpy(&dispArgsData[4], &dispProbeVal, sizeof(float));
		ComPtr<ID3D12Resource> dispArgBuf = makeArgBuf(320, dispArgsData.data(), sizeof(dispArgsData));

		D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 4; rtDesc.Height = 4; rtDesc.DepthOrArraySize = 1; rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtDesc.SampleDesc.Count = 1;
		rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> rtTex;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)), "H7-41 rtTex");
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-41 rtvHeap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvCpu);

		D3D12_RESOURCE_DESC uavBd{};
		uavBd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		uavBd.Width = 64; uavBd.Height = uavBd.DepthOrArraySize = uavBd.MipLevels = uavBd.SampleDesc.Count = 1;
		uavBd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		uavBd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> uavBuf;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &uavBd,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavBuf)), "H7-41 uavBuf");
		D3D12_DESCRIPTOR_HEAP_DESC uavHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> uavHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&uavHd, IID_PPV_ARGS(&uavHeap)), "H7-41 uavHeap");
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_UINT;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = 16;
		ctx.wrappedDevice->CreateUnorderedAccessView(uavBuf.Get(), nullptr, &uavDesc, uavHeap->GetCPUDescriptorHandleForHeapStart());

		const std::filesystem::path iniPath = dir / L"d3dx.ini";
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $draw_this_w = 0\n"
			<< "global $draw_saved_w = 0\n"
			<< "global $draw_texov_hit = 0\n"
			<< "global $draw_arg_val = 0\n"
			<< "global $cs_this_w = 0\n"
			<< "global $cs_saved_w = 0\n"
			<< "global $cs_texov_hit = 0\n"
			<< "global $cs_arg_val = 0\n"
			<< "[ResourceSavedDrawArg]\n"
			<< "[ResourceSavedCsArg]\n"
			<< "[TextureOverrideH741DrawArg]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = Dynamic\n"
			<< "match_byte_width = 256\n"
			<< "$draw_texov_hit = 1\n"
			<< "[TextureOverrideH741CsArg]\n"
			<< "match_type = Buffer\n"
			<< "match_usage = Dynamic\n"
			<< "match_byte_width = 320\n"
			<< "$cs_texov_hit = 1\n"
			<< "[ShaderOverrideH741IndirectDraw]\n"
			<< "hash = " << std::hex << std::setw(16) << std::setfill('0') << psHash << "\n"
			<< "$draw_this_w = this->size\n"
			<< "ResourceSavedDrawArg = copy this\n"
			<< "$draw_saved_w = ResourceSavedDrawArg->size\n"
			<< "store = $draw_arg_val, this, 4\n"
			<< "checktextureoverride = this\n"
			<< "[ShaderOverrideH741IndirectCs]\n"
			<< "hash = " << std::hex << std::setw(16) << std::setfill('0') << csHash << "\n"
			<< "$cs_this_w = this->size\n"
			<< "ResourceSavedCsArg = copy this\n"
			<< "$cs_saved_w = ResourceSavedCsArg->size\n"
			<< "store = $cs_arg_val, this, 4\n"
			<< "checktextureoverride = this\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-41 load ExecuteIndirect this INI");
		DX12HotPathState::Update();

		ctx.Reset();
		D3D12_VIEWPORT vp{ 0.f, 0.f, 4.f, 4.f, 0.f, 1.f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(gfxRootSig.Get());
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->ExecuteIndirect(drawCmdSig.Get(), 1, drawArgBuf.Get(), 0, nullptr, 0);

		ID3D12DescriptorHeap *heaps[] = { uavHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetComputeRootSignature(csRootSig.Get());
		ctx.list->SetComputeRootDescriptorTable(0, uavHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->ExecuteIndirect(dispCmdSig.Get(), 1, dispArgBuf.Get(), 0, nullptr, 0);
		ctx.ExecuteAndWait();

		MigotoCommandVmUtils::State evalState;
		H7Require(evalState.Evaluate(L"$draw_this_w") == 256.0, "H7-41 DrawIndirect this->byte_width == 256");
		H7Require(evalState.Evaluate(L"$draw_saved_w") == 256.0, "H7-41 DrawIndirect copy this preserved 256B width");
		H7Require(evalState.Evaluate(L"$draw_texov_hit") == 1.0, "H7-41 DrawIndirect checktextureoverride = this matched argumentBuffer");
		H7Require(std::fabs(evalState.Evaluate(L"$draw_arg_val") - 42.5) < 1e-3, "H7-41 DrawIndirect store = $val, this, 16 read 42.5");
		H7Require(evalState.Evaluate(L"$cs_this_w") == 320.0, "H7-41 DispatchIndirect this->byte_width == 320");
		H7Require(evalState.Evaluate(L"$cs_saved_w") == 320.0, "H7-41 DispatchIndirect copy this preserved 320B width");
		H7Require(evalState.Evaluate(L"$cs_texov_hit") == 1.0, "H7-41 DispatchIndirect checktextureoverride = this matched argumentBuffer");
		H7Require(std::fabs(evalState.Evaluate(L"$cs_arg_val") - 77.25) < 1e-3, "H7-41 DispatchIndirect store = $val, this, 16 read 77.25");
	}

	// Part 3: SM 5.1 stripped-RDEF SHEX reflection fidelity (CB immediate vs dynamic, CB float4 size, structured stride, raw dim)
	{
		const char *sm51Src = R"(
cbuffer CbImm : register(b0) { float4 gImm[3]; };
cbuffer CbDyn : register(b2) { float4 gDyn[8]; };
struct Item48 { float4 a; float4 b; float4 c; };
StructuredBuffer<Item48> gStruct : register(t3);
ByteAddressBuffer gRaw : register(t5);
RWBuffer<float4> gOut : register(u0);
[numthreads(1,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint idx = gRaw.Load(0) & 7u;
	gOut[0] = gImm[2] + gDyn[idx] + gStruct[0].c;
}
)";
		ComPtr<ID3DBlob> rawBlob, strippedBlob, errBlob;
		H7CheckHr(D3DCompile(sm51Src, std::strlen(sm51Src), "h741_sm51.hlsl", nullptr, nullptr, "main", "cs_5_1",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &rawBlob, &errBlob), "H7-41 compile cs_5_1");
		H7CheckHr(D3DStripShader(rawBlob->GetBufferPointer(), rawBlob->GetBufferSize(),
			D3DCOMPILER_STRIP_REFLECTION_DATA | D3DCOMPILER_STRIP_DEBUG_INFO, &strippedBlob), "H7-41 strip cs_5_1 RDEF");

		const uint8_t *rdefCheck = nullptr;
		size_t rdefSize = 0;
		H7Require(!dx12_shader_reflection::detail::FindDxbcChunk(
			static_cast<const uint8_t *>(strippedBlob->GetBufferPointer()), strippedBlob->GetBufferSize(),
			dx12_shader_parse::MakeFourCC('R', 'D', 'E', 'F'), &rdefCheck, &rdefSize),
			"H7-41 Part 3 confirmed RDEF chunk stripped from cs_5_1");

		dx12_shader_reflection::ShaderResourceLayout layout{};
		H7Require(dx12_shader_reflection::ParseShaderResourceLayout(
			strippedBlob->GetBufferPointer(), strippedBlob->GetBufferSize(), &layout),
			"H7-41 Part 3 ParseShaderResourceLayout succeeded on stripped cs_5_1");
		H7Require(layout.cbSlots[0].type == dx12_shader_reflection::CbAccessType::ImmediateIndexed,
			"H7-41 Part 3 cs_5_1 b0 ImmediateIndexed");
		H7Require(layout.cbSlots[0].sizeInFloat4s == 3u, "H7-41 Part 3 cs_5_1 b0 sizeInFloat4s == 3");
		H7Require(layout.cbSlots[2].type == dx12_shader_reflection::CbAccessType::DynamicIndexed,
			"H7-41 Part 3 cs_5_1 b2 DynamicIndexed");
		H7Require(layout.cbSlots[2].sizeInFloat4s == 8u, "H7-41 Part 3 cs_5_1 b2 sizeInFloat4s == 8");
		H7Require(layout.srvSlots[3].type == dx12_shader_reflection::SrvBindingType::Structured &&
			layout.srvSlots[3].stride == 48u, "H7-41 Part 3 cs_5_1 t3 Structured stride == 48");
		H7Require(layout.srvSlots[5].type == dx12_shader_reflection::SrvBindingType::Raw &&
			layout.srvSlots[5].dimension == 11u, "H7-41 Part 3 cs_5_1 t5 Raw dimension == 11");
		H7Require(!layout.bindings.empty() && layout.FindBinding(dx12_shader_reflection::BindingClass::UAV, 0) != nullptr,
			"H7-41 Part 3 stripped cs_5_1 populated fallback bindings including UAV u0");
	}

	// Part 4: SM 6.0+ DXIL stripped-RDEF reflection fidelity (CB size, Immediate vs Dynamic, StructuredBuffer stride)
	{
		DxcCreateInstanceProc dxcCreate = DX12DxilToolFactory(false);
		H7Require(dxcCreate != nullptr, "H7-41 Part 4 dxcompiler available");
		ComPtr<IDxcCompiler3> compiler;
		H7CheckHr(dxcCreate(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)), "H7-41 Part 4 create IDxcCompiler3");
		const char *dxilSrc = R"(
cbuffer CbImm : register(b0) { float4 gImm[4]; };
cbuffer CbDyn : register(b1) { float4 gDyn[12]; };
struct Item36 { float vals[9]; };
StructuredBuffer<Item36> gStruct : register(t2);
RWBuffer<float4> gOut : register(u0);
[numthreads(1,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint idx = id.x & 11u;
	float s = gStruct[0].vals[8];
	gOut[0] = gImm[3] + gDyn[idx] + float4(s, 0, 0, 0);
}
)";
		const DxcBuffer srcBuf{ dxilSrc, std::strlen(dxilSrc), DXC_CP_UTF8 };
		const wchar_t *args[] = { L"-E", L"main", L"-T", L"cs_6_0", L"-Qstrip_reflect", L"-Qstrip_debug" };
		ComPtr<IDxcResult> result;
		H7CheckHr(compiler->Compile(&srcBuf, args, _countof(args), nullptr, IID_PPV_ARGS(&result)), "H7-41 Part 4 compile cs_6_0");
		HRESULT status = E_FAIL;
		H7CheckHr(result->GetStatus(&status), "H7-41 Part 4 get status");
		H7CheckHr(status, "H7-41 Part 4 cs_6_0 compile status");
		ComPtr<IDxcBlob> dxilObj;
		H7CheckHr(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&dxilObj), nullptr), "H7-41 Part 4 get object");

		const uint8_t *rdefCheck = nullptr;
		size_t rdefSize = 0;
		H7Require(!dx12_shader_reflection::detail::FindDxbcChunk(
			static_cast<const uint8_t *>(dxilObj->GetBufferPointer()), dxilObj->GetBufferSize(),
			dx12_shader_parse::MakeFourCC('R', 'D', 'E', 'F'), &rdefCheck, &rdefSize),
			"H7-41 Part 4 confirmed RDEF chunk stripped from cs_6_0 DXIL");

		const uint64_t dxilHash = DX12ModHashShaderBytecode(dxilObj->GetBufferPointer(), dxilObj->GetBufferSize());
		DX12RegisterShaderResourceLayout(dxilHash, dxilObj->GetBufferPointer(), dxilObj->GetBufferSize());
		const auto layout = DX12GetShaderResourceLayout(dxilHash);
		H7Require(layout != nullptr, "H7-41 Part 4 DX12GetShaderResourceLayout returned layout for stripped DXIL");
		H7Require(layout->cbSlots[0].type == dx12_shader_reflection::CbAccessType::ImmediateIndexed,
			"H7-41 Part 4 DXIL b0 ImmediateIndexed");
		H7Require(layout->cbSlots[0].sizeInFloat4s == 4u, "H7-41 Part 4 DXIL b0 sizeInFloat4s == 4");
		H7Require(layout->cbSlots[1].type == dx12_shader_reflection::CbAccessType::DynamicIndexed,
			"H7-41 Part 4 DXIL b1 DynamicIndexed");
		H7Require(layout->cbSlots[1].sizeInFloat4s == 12u, "H7-41 Part 4 DXIL b1 sizeInFloat4s == 12");
		H7Require(layout->srvSlots[2].type == dx12_shader_reflection::SrvBindingType::Structured &&
			layout->srvSlots[2].stride == 36u, "H7-41 Part 4 DXIL t2 Structured stride == 36");
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-41 WARP parity test had 0 debug errors");
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-41-execute-indirect-this-and-reflection\n");
}

void TestH742PresentPreKeyPresetOrderParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_42_present_order";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H7GpuContext ctx(device);
	ComPtr<IDXGIFactory4> wrappedFactory;
	{
		ComPtr<IDXGIFactory4> raw = factory;
		void *ptr = raw.Detach();
		H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &ptr), "H7-42 wrap DXGI factory");
		wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(ptr));
	}

	WNDCLASSW wc{};
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"ProjectBunnyH742PresentOrderWnd";
	RegisterClassW(&wc);
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H742", WS_POPUP, 0, 0, 64, 64,
		nullptr, nullptr, wc.hInstance, nullptr);
	H7Require(hwnd != nullptr, "H7-42 create HWND");

	DXGI_SWAP_CHAIN_DESC1 scDesc{};
	scDesc.Width = 64;
	scDesc.Height = 64;
	scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scDesc.SampleDesc.Count = 1;
	scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scDesc.BufferCount = 2;
	scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

	ComPtr<IDXGISwapChain1> sc1;
	H7CheckHr(wrappedFactory->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
		"H7-42 CreateSwapChainForHwnd");
	ComPtr<IDXGISwapChain3> sc3;
	H7CheckHr(sc1.As(&sc3), "H7-42 QI IDXGISwapChain3");
	IDXGISwapChain *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc3.Get()));
	DX12RuntimeState::SetActiveSwapChain(nativeSc);

	// Part 1: Real SwapChain::Present(0,0): [Present] pre signals preset -> [Preset] settles on SAME frame BEFORE Present() -> [Present] post sees it!
	{
		const std::filesystem::path iniPath = dir / L"d3dx_part1.ini";
		WriteH7TextFile(iniPath,
			"[Constants]\n"
			"global $seq = 0\n"
			"global $signal_preset = 1\n"
			"global $preset_val = 0\n"
			"global $post_saw_preset = 0\n"
			"[CommandListPresetStep]\n"
			"$seq = $seq * 10 + 3\n"
			"[PresetOrderPreset]\n"
			"$preset_val = 77\n"
			"run = CommandListPresetStep\n"
			"[Present]\n"
			"$seq = $seq * 10 + 1\n"
			"if $signal_preset == 1\n"
			"  preset = OrderPreset\n"
			"endif\n"
			"post $post_saw_preset = $preset_val\n"
			"post $seq = $seq * 10 + 4\n");
		LoadH7Ini(iniPath, "H7-42 Part 1 load INI");
		DX12HotPathState::Update();

		// Frame 1: Present pre (1) -> PresetOrderPreset (3) -> Present -> Present post (4) => seq == 134
		H7CheckHr(sc3->Present(0, 0), "H7-42 Part 1 Present frame 1");
		MigotoCommandVmUtils::State vm;
		H7Require(vm.Evaluate(L"$preset_val") == 77.0, "H7-42 Part 1 PresetOrderPreset activated on SAME frame as [Present] pre signal");
		H7Require(vm.Evaluate(L"$post_saw_preset") == 77.0, "H7-42 Part 1 [Present] post observed preset activated before Present()");
		H7Require(vm.Evaluate(L"$seq") == 134.0, "H7-42 Part 1 execution order was [Present] pre (1) -> [Preset] (3) -> [Present] post (4)");

		// Frame 2: Stop signaling preset -> PresetOrderPreset deactivates on same frame before post!
		MigotoCommandVmUtils::SetGlobal(L"$seq", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$signal_preset", 0.0);
		H7CheckHr(sc3->Present(0, 0), "H7-42 Part 1 Present frame 2");
		H7Require(vm.Evaluate(L"$preset_val") == 0.0, "H7-42 Part 1 PresetOrderPreset deactivated on Frame 2");
		H7Require(vm.Evaluate(L"$post_saw_preset") == 0.0, "H7-42 Part 1 [Present] post saw deactivated preset on Frame 2");
		H7Require(vm.Evaluate(L"$seq") == 14.0, "H7-42 Part 1 Frame 2 order was [Present] pre (1) -> [Present] post (4)");
	}

	// Part 2: [Present] pre sets $key_gate -> [KeyOrder] checks condition=$key_gate & signals [PresetAfterKey] -> [Present] post!
	{
		const std::filesystem::path iniPath = dir / L"d3dx_part2.ini";
		WriteH7TextFile(iniPath,
			"[Constants]\n"
			"global $seq = 0\n"
			"global $key_gate = 0\n"
			"global $key_fired = 0\n"
			"global $preset_after_key = 0\n"
			"[CommandListKeyStep]\n"
			"$seq = $seq * 10 + 2\n"
			"preset = AfterKey\n"
			"[CommandListPresetStep2]\n"
			"$seq = $seq * 10 + 3\n"
			"[PresetAfterKey]\n"
			"$preset_after_key = 99\n"
			"run = CommandListPresetStep2\n"
			"[KeyOrder]\n"
			"key = F24\n"
			"condition = $key_gate == 1\n"
			"$key_fired = 1\n"
			"run = CommandListKeyStep\n"
			"[Present]\n"
			"$key_gate = 1\n"
			"$seq = $seq * 10 + 1\n"
			"post $seq = $seq * 10 + 4\n");
		LoadH7Ini(iniPath, "H7-42 Part 2 load INI");
		DX12HotPathState::Update();

		// Prime key state as released, then run exact Present sequence with F24 pressed:
		DX12PresentCall call;
		std::optional<DX12FrameInput> released(std::in_place);
		released->generation = DX12ModGetReloadGenerationFast();
		released->keyboard.emplace();
		released->keyboard->tick = GetTickCount64();
		DX12ModProcessIdleFrameKeys(nativeSc, released);

		MigotoCommandVmUtils::SetGlobal(L"$seq", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$key_gate", 0.0);
		DX12ModRunPresentPhase(nativeSc, call, false); // [Present] pre -> sets $key_gate=1, $seq=1
		std::optional<DX12FrameInput> pressed(std::in_place);
		pressed->generation = DX12ModGetReloadGenerationFast();
		pressed->keyboard.emplace();
		pressed->keyboard->tick = GetTickCount64() + 50;
		pressed->keyboard->down.set(VK_F24, true);
		DX12ModProcessIdleFrameKeys(nativeSc, pressed); // [KeyOrder] (2) -> [PresetAfterKey] (3)
		DX12ModRunPresentPhase(nativeSc, call, true);  // [Present] post (4)

		MigotoCommandVmUtils::State vm;
		H7Require(vm.Evaluate(L"$key_fired") == 1.0, "H7-42 Part 2 [KeyOrder] saw $key_gate=1 set by [Present] pre");
		H7Require(vm.Evaluate(L"$preset_after_key") == 99.0, "H7-42 Part 2 [PresetAfterKey] activated after [KeyOrder]");
		H7Require(vm.Evaluate(L"$seq") == 1234.0, "H7-42 Part 2 order was [Present] pre (1) -> [Key] (2) -> [Preset] (3) -> [Present] post (4)");

		// Verify RunPresentPre itself executes [Present] pre BEFORE settling keys/presets and marks keysProcessed=true
		MigotoCommandVmUtils::SetGlobal(L"$seq", 0.0);
		std::optional<DX12FrameInput> runInput;
		bool keysProcessed = false;
		DX12PresentCall runCall;
		DX12WrapperRuntimeUtils::RunPresentPre(nativeSc, runCall, runInput, keysProcessed);
		H7Require(keysProcessed, "H7-42 Part 2 RunPresentPre settled keys/presets before Present()");
		H7Require(vm.Evaluate(L"$seq") == 1.0, "H7-42 Part 2 RunPresentPre ran [Present] pre cleanly");
	}

	ctx.WaitIdle();
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-42 WARP parity test had 0 debug errors");
	DXGIHookRuntime::ForgetSwapChain(nativeSc);
	sc3.Reset();
	sc1.Reset();
	DestroyWindow(hwnd);
	UnregisterClassW(wc.lpszClassName, wc.hInstance);
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-42-present-pre-key-preset-order\n");
}

void TestH743GetResolutionFromParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_43_get_resolution_from";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const UINT64 savedRes = DX12GetTextureMatchResolution();
	DX12DeviceConfig::Reset();
	DX12SetTextureMatchResolution(0, 0);

	H7GpuContext ctx(device);
	ComPtr<IDXGIFactory4> wrappedFactory;
	{
		ComPtr<IDXGIFactory4> raw = factory;
		void *ptr = raw.Detach();
		H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &ptr), "H7-43 wrap DXGI factory");
		wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(ptr));
	}

	// Part 1: AdjustForConstResolution ('SRES' / 'SR*2' / 'SR/2') is GATED on get_resolution_from != Invalid
	{
		D3D12_RESOURCE_DESC d720{};
		d720.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d720.Width = 1280;
		d720.Height = 720;
		d720.DepthOrArraySize = 1;
		d720.MipLevels = 1;
		d720.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d720.SampleDesc.Count = 1;
		d720.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

		D3D12_RESOURCE_DESC d1080 = d720;
		d1080.Width = 1920;
		d1080.Height = 1080;

		D3D12_RESOURCE_DESC d3_720 = d720;
		d3_720.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		d3_720.DepthOrArraySize = 4;
		d3_720.Flags = D3D12_RESOURCE_FLAG_NONE;
		D3D12_RESOURCE_DESC d3_1080 = d3_720;
		d3_1080.Width = 1920;
		d3_1080.Height = 1080;

		// With get_resolution_from unset (Invalid), even when texture match resolution is set, SRES MUST NOT trigger.
		DX12SetTextureMatchResolution(1280, 720);
		const uint32_t noOptIn2D_720 = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d720, 0);
		const uint32_t noOptIn3D_720 = DX12TextureHashUtils::Dx11StyleTexture3DDescHash(d3_720, 0);
		DX12SetTextureMatchResolution(1920, 1080);
		const uint32_t noOptIn2D_1080 = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d1080, 0);
		const uint32_t noOptIn3D_1080 = DX12TextureHashUtils::Dx11StyleTexture3DDescHash(d3_1080, 0);
		H7Require(noOptIn2D_720 != noOptIn2D_1080,
			"H7-43 Part 1 2D desc hash does NOT apply SRES when get_resolution_from is unset");
		H7Require(noOptIn3D_720 != noOptIn3D_1080,
			"H7-43 Part 1 3D desc hash does NOT apply SRES when get_resolution_from is unset");

		// With get_resolution_from = swap_chain, SRES DOES trigger and normalizes 720p == 1080p!
		DX12DeviceSettings scCfg{};
		scCfg.getResolutionFrom = DX12GetResolutionFrom::SwapChain;
		DX12DeviceConfig::Apply(scCfg);
		DX12SetTextureMatchResolution(1280, 720);
		const uint32_t optIn2D_720 = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d720, 0);
		DX12SetTextureMatchResolution(1920, 1080);
		const uint32_t optIn2D_1080 = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d1080, 0);
		H7Require(optIn2D_720 == optIn2D_1080 && optIn2D_720 != noOptIn2D_720,
			"H7-43 Part 1 get_resolution_from = swap_chain enables SRES normalization");
		DX12DeviceConfig::Reset();
	}

	// Part 2: heuristic_could_be_possible_resolution + CreateCommittedResource & DSV + SwapChain non-clobber
	{
		const std::filesystem::path iniPath = dir / L"d3dx_depth_res.ini";
		WriteH7TextFile(iniPath,
			"[Device]\n"
			"get_resolution_from = depth_stencil\n");
		LoadH7Ini(iniPath, "H7-43 Part 2 load depth_stencil INI");

		// Unit checks on heuristic predicate
		H7Require(!DX12DeviceConfig::CouldBePossibleResolution(80, 60), "H7-43 rejects < 640x480");
		H7Require(!DX12DeviceConfig::CouldBePossibleResolution(639, 480), "H7-43 rejects width < 640");
		H7Require(!DX12DeviceConfig::CouldBePossibleResolution(640, 479), "H7-43 rejects height < 480");
		H7Require(!DX12DeviceConfig::CouldBePossibleResolution(1024, 1024), "H7-43 rejects square shadow map");
		H7Require(!DX12DeviceConfig::CouldBePossibleResolution(16384, 4096), "H7-43 rejects 4:1 ultra shadow map");
		H7Require(!DX12DeviceConfig::CouldBePossibleResolution(2560, 640), "H7-43 rejects any width == height * 4");
		H7Require(DX12DeviceConfig::CouldBePossibleResolution(640, 480), "H7-43 accepts 640x480");
		H7Require(DX12DeviceConfig::CouldBePossibleResolution(1280, 720), "H7-43 accepts 1280x720");
		H7Require(DX12DeviceConfig::CouldBePossibleResolution(1920, 1080), "H7-43 accepts 1920x1080");

		D3D12_DESCRIPTOR_HEAP_DESC dsvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> dsvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)), "H7-43 create DSV heap");
		const auto dsvCpu = dsvHeap->GetCPUDescriptorHandleForHeapStart();

		auto createDepthTex = [&](UINT w, UINT h, bool createView) {
			D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
			D3D12_RESOURCE_DESC rd{};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			rd.Width = w;
			rd.Height = h;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.Format = DXGI_FORMAT_D32_FLOAT;
			rd.SampleDesc.Count = 1;
			rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
			ComPtr<ID3D12Resource> tex;
			H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
				D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&tex)), "H7-43 create depth tex");
			if (createView)
				ctx.wrappedDevice->CreateDepthStencilView(tex.Get(), nullptr, dsvCpu);
			return tex;
		};

		// Before any valid depth stencil exists, tiny/square/4:1 depth buffers MUST NOT set resolution!
		DX12SetTextureMatchResolution(0, 0);
		auto tinyDs = createDepthTex(80, 60, true);
		auto sqDs = createDepthTex(1024, 1024, true);
		auto wide4x1Ds = createDepthTex(2560, 640, true);
		UINT ovW = 0, ovH = 0;
		H7Require(!DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH),
			"H7-43 Part 2 rejected tiny (80x60), square (1024x1024), and 4:1 (2560x640) depth buffers");
		H7Require(DX12GetTextureMatchResolution() == 0,
			"H7-43 Part 2 invalid depth buffers did not pollute DX12GetTextureMatchResolution");

		// Creating a 1280x720 depth texture WITHOUT even creating a DSV yet sets resolution immediately (matching DX11 CreateTexture2D)!
		auto ds720 = createDepthTex(1280, 720, false);
		H7Require(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) && ovW == 1280 && ovH == 720,
			"H7-43 Part 2 CreateCommittedResource(ALLOW_DEPTH_STENCIL) recorded valid 1280x720 resolution");
		H7Require(DX12GetTextureMatchResolution() == ((UINT64(1280) << 32) | 720u),
			"H7-43 Part 2 CreateCommittedResource published 1280x720 to DX12GetTextureMatchResolution");

		// Subsequent square shadow map DSV MUST NOT clobber 1280x720!
		auto sqDs2 = createDepthTex(2048, 2048, true);
		H7Require(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) && ovW == 1280 && ovH == 720,
			"H7-43 Part 2 subsequent 2048x2048 square shadow map did not clobber 1280x720");
		H7Require(DX12GetTextureMatchResolution() == ((UINT64(1280) << 32) | 720u),
			"H7-43 Part 2 subsequent square shadow map did not clobber texture match resolution");

		// SwapChain creation, Present, ResizeBuffers, and ResizeBuffers1 MUST NOT clobber depth_stencil resolution!
		WNDCLASSW wc{};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"ProjectBunnyH743DepthResWnd";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H743", WS_POPUP, 0, 0, 64, 64,
			nullptr, nullptr, wc.hInstance, nullptr);
		H7Require(hwnd != nullptr, "H7-43 create HWND");

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 64;
		scDesc.Height = 64;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

		ComPtr<IDXGISwapChain1> sc1;
		H7CheckHr(wrappedFactory->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
			"H7-43 CreateSwapChainForHwnd");
		ComPtr<IDXGISwapChain3> sc3;
		H7CheckHr(sc1.As(&sc3), "H7-43 QI IDXGISwapChain3");
		IDXGISwapChain *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc3.Get()));

		H7CheckHr(sc3->Present(0, 0), "H7-43 Present");
		ctx.WaitIdle();
		H7Require(DX12GetTextureMatchResolution() == ((UINT64(1280) << 32) | 720u),
			"H7-43 Part 2 SwapChain creation & Present did not clobber depth_stencil 1280x720");
		H7CheckHr(sc3->ResizeBuffers(2, 96, 48, DXGI_FORMAT_R8G8B8A8_UNORM, 0), "H7-43 ResizeBuffers");
		H7Require(DX12GetTextureMatchResolution() == ((UINT64(1280) << 32) | 720u),
			"H7-43 Part 2 ResizeBuffers did not clobber depth_stencil 1280x720");
		UINT masks[2] = { 1, 1 };
		IUnknown *queues[2] = { ctx.queue.Get(), ctx.queue.Get() };
		H7CheckHr(sc3->ResizeBuffers1(2, 128, 64, DXGI_FORMAT_R8G8B8A8_UNORM, 0, masks, queues), "H7-43 ResizeBuffers1");
		H7Require(DX12GetTextureMatchResolution() == ((UINT64(1280) << 32) | 720u),
			"H7-43 Part 2 ResizeBuffers1 did not clobber depth_stencil 1280x720");
		H7Require(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) && ovW == 1280 && ovH == 720,
			"H7-43 Part 2 TryGetOverrideResolution still 1280x720 after SwapChain resize");

		// Verify depth_stencil resolution drives SRES desc hashing!
		D3D12_RESOURCE_DESC rt720{};
		rt720.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rt720.Width = 1280;
		rt720.Height = 720;
		rt720.DepthOrArraySize = 1;
		rt720.MipLevels = 1;
		rt720.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rt720.SampleDesc.Count = 1;
		rt720.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		const uint32_t sresFromDs720 = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(rt720, 0);

		auto ds1080 = createDepthTex(1920, 1080, true);
		H7Require(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) && ovW == 1920 && ovH == 1080,
			"H7-43 Part 2 valid 1920x1080 depth buffer updated resolution");
		D3D12_RESOURCE_DESC rt1080 = rt720;
		rt1080.Width = 1920;
		rt1080.Height = 1080;
		const uint32_t sresFromDs1080 = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(rt1080, 0);
		H7Require(sresFromDs720 == sresFromDs1080,
			"H7-43 Part 2 depth_stencil resolution drives consistent SRES desc hashes across 720p & 1080p");

		ctx.WaitIdle();
		DXGIHookRuntime::ForgetSwapChain(nativeSc);
		sc3.Reset();
		sc1.Reset();
		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
	}

	ctx.WaitIdle();
	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-43 WARP parity test had 0 debug errors");
	DX12DeviceConfig::Reset();
	DX12SetTextureMatchResolution(static_cast<UINT>(savedRes >> 32), static_cast<UINT>(savedRes & 0xFFFFFFFFu));
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-43-get-resolution-from-parity\n");
}

void TestH744LoaderProcessGateParity()
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_44_loader_gate";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Same-dir non-target EXE -> BootstrapOnly (native passthrough) when check_target_even_without_loader=0
	{
		const auto ini = dir / L"loader_same_dir.ini";
		WriteH7TextFile(ini,
			"[Loader]\n"
			"loader = 3DMigoto Loader.exe\n"
			"target = Game.exe\n");

		// Target itself -> TargetRuntime
		const auto dTarget = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll", L"C:\\Game\\Game.exe", ini.c_str());
		H7Require(dTarget.allowed && dTarget.role == D3D12ProcessGateRoleTargetRuntime,
			"H7-44 same-dir target EXE enters TargetRuntime");

		// Same-dir helper/launcher EXE -> BootstrapOnly (native passthrough instead of crashing DllMain)
		const auto dHelper = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll", L"C:\\Game\\LauncherHelper.exe", ini.c_str());
		H7Require(dHelper.allowed && dHelper.role == D3D12ProcessGateRoleBootstrapOnly,
			"H7-44 same-dir non-target EXE enters native passthrough (BootstrapOnly)");

		// Off-directory unrelated process -> still rejected
		const auto dOutside = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll", L"C:\\Other\\RandomApp.exe", ini.c_str());
		H7Require(!dOutside.allowed && dOutside.role == D3D12ProcessGateRoleReject,
			"H7-44 off-directory unrelated EXE is rejected");

		// Explicit check_target_even_without_loader = 1 still rejects same-dir non-target
		const auto strictIni = dir / L"loader_strict.ini";
		WriteH7TextFile(strictIni,
			"[Loader]\n"
			"target = Game.exe\n"
			"check_target_even_without_loader = 1\n");
		const auto dStrict = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll", L"C:\\Game\\LauncherHelper.exe", strictIni.c_str());
		H7Require(!dStrict.allowed && dStrict.role == D3D12ProcessGateRoleReject,
			"H7-44 check_target_even_without_loader=1 keeps rejecting same-dir non-target");
	}

	// 2. Directory-tree check: DLL located inside EXE's directory tree (DX11 parity) AND EXE inside DLL's tree
	{
		const auto noLoaderIni = dir / L"no_loader.ini";
		WriteH7TextFile(noLoaderIni, "[Constants]\n");

		// DLL inside EXE's tree: C:\Injector\Loader.exe loading C:\Injector\DX12\Bin\d3d12.dll
		const auto dDllInExeTree = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\DX12\\Bin\\d3d12.dll", L"C:\\Injector\\Loader.exe", noLoaderIni.c_str());
		H7Require(dDllInExeTree.allowed && dDllInExeTree.role == D3D12ProcessGateRoleTargetRuntime,
			"H7-44 DLL inside EXE directory tree is allowed (DX11 parity)");

		// Also works when [Loader] has target= without loader= and without check_target_even_without_loader
		const auto targetOnlyIni = dir / L"target_only.ini";
		WriteH7TextFile(targetOnlyIni, "[Loader]\ntarget = Game.exe\n");
		const auto dDllInExeTree2 = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\DX12\\d3d12.dll", L"C:\\Injector\\Helper.exe", targetOnlyIni.c_str());
		H7Require(dDllInExeTree2.allowed && dDllInExeTree2.role == D3D12ProcessGateRoleTargetRuntime,
			"H7-44 DLL inside EXE tree allowed when loader absent");

		// Sibling prefix dir MUST NOT false-match (C:\Injector2 vs C:\Injector)
		const auto dSiblingPrefix = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector2\\d3d12.dll", L"C:\\Injector\\Loader.exe", noLoaderIni.c_str());
		H7Require(!dSiblingPrefix.allowed && dSiblingPrefix.role == D3D12ProcessGateRoleReject,
			"H7-44 sibling prefix directory does not false-match directory tree");
	}

	// 3. Exact normalized full-path matching for [Loader] targets + case-insensitive \\?\UNC\ + invalid UTF-8 skip
	{
		const auto targetsIni = dir / L"exact_targets.ini";
		{
			std::ofstream out(targetsIni, std::ios::binary | std::ios::trunc);
			out << "[Loader]\n"
				<< "loader = 3DMigoto Loader.exe\n"
				<< "targets = \xFF\xFE/bad.exe | \\\\?\\D:/Games/MyGame.exe | \\\\?\\unc\\FileSrv/Share/NetGame.exe\n";
			H7Require(out.good(), "H7-44 write exact_targets.ini");
		}

		// Extended prefix + forward slashes normalize and exact-match
		const auto dExactDrive = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll", L"D:\\Games\\MyGame.exe", targetsIni.c_str());
		H7Require(dExactDrive.allowed && dExactDrive.role == D3D12ProcessGateRoleTargetRuntime,
			"H7-44 full-path target with \\\\?\\ and forward slashes matches exact process path");

		// Case-insensitive \\?\unc\ normalizes to \\FileSrv\Share\NetGame.exe
		const auto dExactUnc = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll", L"\\\\FileSrv\\Share\\NetGame.exe", targetsIni.c_str());
		H7Require(dExactUnc.allowed && dExactUnc.role == D3D12ProcessGateRoleTargetRuntime,
			"H7-44 case-insensitive \\\\?\\unc\\ target matches UNC process path");

		// Drive-rooted target MUST NOT match as a suffix inside another prefix path
		const auto dFalseSuffix = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll", L"E:\\Fake\\D:\\Games\\MyGame.exe", targetsIni.c_str());
		H7Require(!dFalseSuffix.allowed && dFalseSuffix.role == D3D12ProcessGateRoleReject,
			"H7-44 full-path target does not falsely match as a suffix");

		// Different drive rejects
		const auto dWrongDrive = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll", L"E:\\Games\\MyGame.exe", targetsIni.c_str());
		H7Require(!dWrongDrive.allowed && dWrongDrive.role == D3D12ProcessGateRoleReject,
			"H7-44 full-path target rejects mismatched drive");

		// MigotoConfig::Load works cleanly with dead LoaderConfig removed
		Bunny::MigotoConfig cfg;
		H7Require(cfg.Load(targetsIni.c_str()), "H7-44 MigotoConfig::Load succeeds cleanly");
		std::wstring parsedLoader;
		H7Require(cfg.Ini().GetString(L"Loader", L"loader", &parsedLoader) && parsedLoader == L"3DMigoto Loader.exe",
			"H7-44 MigotoConfig still exposes raw [Loader] INI keys via Ini()");
	}

	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-44-loader-process-gate-parity\n");
}

void TestH745LoadLibraryRedirectParity()
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_45_load_library_redirect";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	DX12LoadLibraryRedirect::ResetForTests();
	const std::wstring sysD3d12 = DX12LoadLibraryRedirect::SystemD3D12Path();
	H7Require(!sysD3d12.empty(), "H7-45 System32\\d3d12.dll path discovered");

	// 1. INI config parsing: default=2, explicit 0/1/2, invalid warning, proxy_d3d12 auto-disables redirect
	{
		const auto iniDefault = dir / L"default.ini";
		WriteH7TextFile(iniDefault, "[Constants]\n");
		LoadH7Ini(iniDefault, "H7-45 load default INI");
		H7Require(DX12LoadLibraryRedirect::ConfiguredMode() == 2 &&
			DX12LoadLibraryRedirect::EffectiveMode() == 2 &&
			!DX12LoadLibraryRedirect::ProxyChainingActive(),
			"H7-45 default load_library_redirect is 2");

		const auto iniOff = dir / L"off.ini";
		WriteH7TextFile(iniOff, "[System]\nload_library_redirect = 0\n");
		LoadH7Ini(iniOff, "H7-45 load off INI");
		H7Require(DX12LoadLibraryRedirect::EffectiveMode() == 0, "H7-45 load_library_redirect=0 disables redirect");

		const auto iniMode1 = dir / L"mode1.ini";
		WriteH7TextFile(iniMode1, "[System]\nload_library_redirect = 1\n");
		LoadH7Ini(iniMode1, "H7-45 load mode1 INI");
		H7Require(DX12LoadLibraryRedirect::EffectiveMode() == 1, "H7-45 load_library_redirect=1 parsed");

		const auto iniProxy = dir / L"proxy.ini";
		WriteH7TextFile(iniProxy, "[System]\nload_library_redirect = 2\nproxy_d3d12 = d3d12_chain.dll\n");
		LoadH7Ini(iniProxy, "H7-45 load proxy_d3d12 INI");
		H7Require(DX12LoadLibraryRedirect::ProxyChainingActive() &&
			DX12LoadLibraryRedirect::ConfiguredMode() == 2 &&
			DX12LoadLibraryRedirect::EffectiveMode() == 0,
			"H7-45 active proxy_d3d12 forces effective load_library_redirect=0");

		const auto iniBad = dir / L"bad.ini";
		WriteH7TextFile(iniBad, "[System]\nload_library_redirect = not_a_number\n");
		bool hasWarn = false;
		bool hasErr = false;
		H7Require(DX12ModRuntimeLoad(iniBad.c_str(), nullptr, &hasWarn, &hasErr, DX12ModLoadReason::UserReload) &&
			hasWarn && !hasErr,
			"H7-45 invalid load_library_redirect emits warning without failing load");
	}

	// 2. Request evaluation: mode gating, path normalization, original_d3d12, SUPPRESS_3DMIGOTO_REDIRECT, RAII scope
	{
		DX12LoadLibraryRedirect::ResetForTests();
		const std::wstring fakeModPath = (dir / L"d3d12.dll").wstring();
		DX12LoadLibraryRedirect::Configure(2, false, fakeModPath.c_str());

		std::wstring resolved;
		// Standard System32\d3d12.dll redirects to local module directory
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
			DX12LoadLibraryRedirectAction::RedirectToLocal &&
			_wcsicmp(resolved.c_str(), fakeModPath.c_str()) == 0,
			"H7-45 redirects System32\\d3d12.dll to local proxy path");

		// Forward slashes + \\?\ prefix + uppercase still match
		std::wstring slashExtended = L"\\\\?\\" + sysD3d12;
		for (wchar_t &ch : slashExtended)
			if (ch == L'\\')
				ch = L'/';
		slashExtended[0] = L'\\'; slashExtended[1] = L'\\'; slashExtended[2] = L'?'; slashExtended[3] = L'\\';
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(slashExtended.c_str(), &resolved, false) ==
			DX12LoadLibraryRedirectAction::RedirectToLocal &&
			_wcsicmp(resolved.c_str(), fakeModPath.c_str()) == 0,
			"H7-45 normalizes \\\\?\\ and forward slashes when matching System32\\d3d12.dll");

		// Unrelated DLL passes through
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(L"C:\\Windows\\System32\\dxgi.dll", &resolved, false) ==
			DX12LoadLibraryRedirectAction::PassThrough,
			"H7-45 unrelated system DLL passes through");

		// original_d3d12.dll bypasses directly to System32\d3d12.dll
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(L"original_d3d12.dll", &resolved, false) ==
			DX12LoadLibraryRedirectAction::LoadOriginalSystem &&
			_wcsicmp(resolved.c_str(), sysD3d12.c_str()) == 0,
			"H7-45 original_d3d12.dll resolves to System32\\d3d12.dll");

		// SUPPRESS_3DMIGOTO_REDIRECT suppresses exactly ONE subsequent call, then re-arms
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(L"SUPPRESS_3DMIGOTO_REDIRECT", &resolved, false) ==
			DX12LoadLibraryRedirectAction::SuppressSentinel,
			"H7-45 SUPPRESS_3DMIGOTO_REDIRECT returns SuppressSentinel");
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
			DX12LoadLibraryRedirectAction::PassThrough,
			"H7-45 call immediately after SUPPRESS_3DMIGOTO_REDIRECT passes through");
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
			DX12LoadLibraryRedirectAction::RedirectToLocal,
			"H7-45 redirect automatically re-arms after suppressed call");

		// Nested RAII DX12LoadLibraryRedirectSuppressScope suppresses internal LoadRealD3D12 calls
		{
			DX12LoadLibraryRedirectSuppressScope outer;
			H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
				DX12LoadLibraryRedirectAction::PassThrough,
				"H7-45 outer suppress scope passes through");
			{
				DX12LoadLibraryRedirectSuppressScope inner;
				H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
					DX12LoadLibraryRedirectAction::PassThrough,
					"H7-45 nested suppress scope passes through");
			}
			H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
				DX12LoadLibraryRedirectAction::PassThrough,
				"H7-45 outer suppress scope remains active after inner exits");
		}
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
			DX12LoadLibraryRedirectAction::RedirectToLocal,
			"H7-45 redirect resumes after suppress scope exits");

		// Mode 1 & Mode 0 do not redirect d3d12.dll
		DX12LoadLibraryRedirect::Configure(1, false, fakeModPath.c_str());
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
			DX12LoadLibraryRedirectAction::PassThrough,
			"H7-45 mode 1 does not redirect d3d12.dll");
		DX12LoadLibraryRedirect::Configure(0, false, fakeModPath.c_str());
		H7Require(DX12LoadLibraryRedirect::EvaluateRequest(sysD3d12.c_str(), &resolved, false) ==
			DX12LoadLibraryRedirectAction::PassThrough,
			"H7-45 mode 0 does not redirect d3d12.dll");
	}

	// 3. Live LoadLibraryExW hook end-to-end verification
	{
		DX12DbgHelpHooks::Install();
		DX12LoadLibraryRedirect::ResetForTests();

		// Stage a local benign PE file named d3d12.dll in our temp dir and load it as DATAFILE
		wchar_t sysDir[MAX_PATH] = {};
		H7Require(GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir)) > 0, "H7-45 GetSystemDirectoryW");
		const std::filesystem::path srcPe = std::filesystem::path(sysDir) / L"version.dll";
		const std::filesystem::path localFakeD3d12 = dir / L"d3d12.dll";
		std::filesystem::copy_file(srcPe, localFakeD3d12, std::filesystem::copy_options::overwrite_existing, ec);
		H7Require(!ec && std::filesystem::exists(localFakeD3d12), "H7-45 staged local PE datafile copy");

		DX12LoadLibraryRedirect::Configure(2, false, localFakeD3d12.c_str());

		// Live SUPPRESS_3DMIGOTO_REDIRECT -> returns NULL and bypasses next call
		const uint64_t suppBefore = DX12LoadLibraryRedirect::SuppressSentinelCount();
		const uint64_t redirBefore = DX12LoadLibraryRedirect::RedirectCount();
		HMODULE suppMod = LoadLibraryExW(L"SUPPRESS_3DMIGOTO_REDIRECT", nullptr, 0);
		H7Require(suppMod == nullptr && DX12LoadLibraryRedirect::SuppressSentinelCount() == suppBefore + 1,
			"H7-45 live LoadLibraryExW(SUPPRESS_3DMIGOTO_REDIRECT) returns NULL and arms suppression");

		HMODULE bypassed = LoadLibraryExW(sysD3d12.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
		H7Require(bypassed != nullptr && DX12LoadLibraryRedirect::RedirectCount() == redirBefore,
			"H7-45 live call immediately after sentinel bypassed redirect");
		FreeLibrary(bypassed);

		// Live redirected call -> hits HookedLoadLibraryExW and loads local d3d12.dll copy
		HMODULE redirected = LoadLibraryExW(sysD3d12.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
		H7Require(redirected != nullptr && DX12LoadLibraryRedirect::RedirectCount() == redirBefore + 1,
			"H7-45 live LoadLibraryExW(System32\\d3d12.dll) redirected to local proxy path");
		FreeLibrary(redirected);

		// Live original_d3d12.dll -> bypasses directly to System32\d3d12.dll
		const uint64_t origBefore = DX12LoadLibraryRedirect::OriginalBypassCount();
		HMODULE origMod = LoadLibraryExW(L"original_d3d12.dll", nullptr, LOAD_LIBRARY_AS_DATAFILE);
		H7Require(origMod != nullptr && DX12LoadLibraryRedirect::OriginalBypassCount() == origBefore + 1,
			"H7-45 live LoadLibraryExW(original_d3d12.dll) resolved System32\\d3d12.dll");
		FreeLibrary(origMod);

		// Disable redirect (mode 0) -> live call does NOT bump RedirectCount
		DX12LoadLibraryRedirect::Configure(0, false, localFakeD3d12.c_str());
		const uint64_t redirOffBefore = DX12LoadLibraryRedirect::RedirectCount();
		HMODULE unredirected = LoadLibraryExW(sysD3d12.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
		H7Require(unredirected != nullptr && DX12LoadLibraryRedirect::RedirectCount() == redirOffBefore,
			"H7-45 live LoadLibraryExW with mode=0 passes through unchanged");
		FreeLibrary(unredirected);
	}

	// 4. [System] extra_libraries parsing, self-load guard, isolated load, and coexistence classifiers
	{
		DX12ExtraLibraries::ResetForTests();
		wchar_t sysDir[MAX_PATH] = {};
		H7Require(GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir)) > 0, "H7-45 extra_libraries GetSystemDirectoryW");
		const std::filesystem::path srcPe = std::filesystem::path(sysDir) / L"version.dll";
		const std::filesystem::path extDir = dir / L"ext_isolated";
		std::filesystem::create_directories(extDir, ec);
		const std::filesystem::path stagedExtra = extDir / L"TestExtraPlugin.dll";
		std::filesystem::copy_file(srcPe, stagedExtra, std::filesystem::copy_options::overwrite_existing, ec);
		H7Require(!ec && std::filesystem::exists(stagedExtra), "H7-45 staged isolated extra plugin DLL");

		const std::wstring selfFake = (dir / L"d3d12.dll").wstring();
		const std::wstring rawList =
			L"\"" + stagedExtra.wstring() + L"\"; \"" + selfFake + L"\"; \"" + sysD3d12 + L"\"; \"" + stagedExtra.wstring() + L"\"";
		DX12ExtraLibraries::ConfigureList(rawList, selfFake);

		const auto configured = DX12ExtraLibraries::ConfiguredPathsSnapshot();
		H7Require(configured.size() == 1, "H7-45 extra_libraries deduplicates paths and blocks self/System32 d3d12.dll");
		H7Require(DX12ExtraLibraries::BlockedSelfCount() == 2, "H7-45 extra_libraries records 2 blocked self/system d3d12 entries");

		const size_t loadedFirst = DX12ExtraLibraries::LoadConfiguredLibraries();
		const size_t loadedSecond = DX12ExtraLibraries::LoadConfiguredLibraries();
		H7Require(loadedFirst == 1 && loadedSecond == 0, "H7-45 LoadConfiguredLibraries is idempotent across reloads");
		HMODULE loadedHandle = GetModuleHandleW(stagedExtra.c_str());
		H7Require(loadedHandle != nullptr && DX12ExtraLibraries::IsRegisteredExtraModule(loadedHandle),
			"H7-45 loaded extra module is registered");
		if (loadedHandle)
			FreeLibrary(loadedHandle);

		const char *label = nullptr;
		H7Require(DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"ReShade64.dll", &label) &&
			std::strcmp(label, "reshade") == 0,
			"H7-45 classifies ReShade64.dll as known graphics middleware");
		H7Require(DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"OptiScaler.dll", &label) &&
			std::strcmp(label, "optiscaler") == 0,
			"H7-45 classifies OptiScaler.dll as known graphics middleware");
		H7Require(DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"dlss5-feed.addon64", &label) &&
			std::strcmp(label, "reshade_addon") == 0,
			"H7-45 classifies .addon64 as known graphics middleware");
		H7Require(!DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"UnityPlayer.dll") &&
			!DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"AnyGame.exe") &&
			!DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"d3d12.dll") &&
			!DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"sl.interposer.dll") &&
			!DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"nvngx_dlss.dll") &&
			!DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"amd_fidelityfx_loader_dx12.dll") &&
			!DX12ExtraLibraries::IsKnownExternalGraphicsMiddlewareName(L"libxess.dll"),
			"H7-45 never classifies game executables or game-shipped DLLs (UnityPlayer/Streamline/NGX/FFX/XeSS) as external middleware");

		// Passing a directory in extra_libraries must fail cleanly without loading it.
		const uint64_t failBeforeDir = DX12ExtraLibraries::FailedLoadCount();
		DX12ExtraLibraries::ConfigureList(L"\"" + extDir.wstring() + L"\"", selfFake);
		H7Require(DX12ExtraLibraries::LoadConfiguredLibraries() == 0 &&
			DX12ExtraLibraries::FailedLoadCount() == failBeforeDir + 1,
			"H7-45 LoadConfiguredLibraries cleanly rejects directory paths");

		H7Require(!DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"ReShade64.dll") &&
			!DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"OptiScaler.dll") &&
			!DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"sl.interposer.dll") &&
			!DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"sl.common.dll") &&
			!DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"nvngx_dlss.dll"),
			"H7-45 ReShade64/OptiScaler/Streamline/NGX never bypass main game device wrapping");
		H7Require(DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"dlss5-feed.addon64") &&
			DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"deep-fried-chicken.addon64") &&
			DX12ExtraLibraries::IsPrivateHelperDeviceModuleName(L"LmxxfNrRuntime.dll"),
			"H7-45 addon64/AMDNR helper runtime classified as secondary private helper device modules");

		// Primary-device-first invariant: even a helper caller address cannot bypass before NotifyPrimaryDeviceWrapped()
		H7Require(!DX12ExtraLibraries::HasWrappedPrimaryDevice(), "H7-45 primary device initially unwrapped");
		H7Require(!DX12ExtraLibraries::ShouldLeaveCreatedDeviceUnwrappedForCaller(
			reinterpret_cast<const void*>(&DX12ExtraLibraries::ResetForTests)),
			"H7-45 private helper bypass strictly disabled before primary device is wrapped");
		DX12ExtraLibraries::NotifyPrimaryDeviceWrapped();
		H7Require(DX12ExtraLibraries::HasWrappedPrimaryDevice(), "H7-45 NotifyPrimaryDeviceWrapped records state");

		const auto iniFlags = dir / L"extra_flags.ini";
		WriteH7TextFile(iniFlags,
			"[System]\n"
			"allow_extra_swapchain_hooks = 0\n"
			"bypass_foreign_private_devices = 0\n");
		bool warn = false;
		bool err = false;
		H7Require(DX12ModRuntimeLoad(iniFlags.c_str(), nullptr, &warn, &err, DX12ModLoadReason::UserReload) &&
			!warn && !err,
			"H7-45 [System] coexistence flags parse cleanly with 0 warnings");
		H7Require(!DX12ExtraLibraries::AllowExtraSwapChainHooks() &&
			!DX12ExtraLibraries::BypassForeignPrivateDevices(),
			"H7-45 [System] coexistence flags applied");

		// 5. DX12ImGuiI18n UTF-8 JSON parser, exact/trimmed/prefix-suffix/fragments translation, merge & .pdata resolver
		const char *sampleJson =
			"{\n"
			"  \"locale\": \"zh-CN\",\n"
			"  \"version\": 1,\n"
			"  \"exact\": {\n"
			"    \"Upscaling\": \"\\u8d85\\u5206\\u8fa8\\u7387\",\n"
			"    \"Save Settings\": \"\\u4fdd\\u5b58\\u8bbe\\u7f6e\",\n"
			"    \"(model running, edit hidden)\": \"\\uff08\\u6a21\\u578b\\u8fd0\\u884c\\u4e2d\\uff09\"\n"
			"  },\n"
			"  \"prefixRules\": [\n"
			"    { \"prefix\": \"Frame time: \", \"replace\": \"\\u5e27\\u8017\\u65f6: \", \"priority\": 1 },\n"
			"    { \"prefix\": \"OptiScaler - \", \"replace\": \"OptiScaler \\u00b7 \", \"suffix\": \" for menu\", \"replace_suffix\": \" \\u952e\\u547c\\u51fa\\u83dc\\u5355\" }\n"
			"  ],\n"
			"  \"fragments\": {\n"
			"    \" per frame\": \" / \\u5e27\"\n"
			"  }\n"
			"}\n";
		H7Require(DX12ImGuiI18n::LoadDictionaryFromJsonUtf8(sampleJson),
			"H7-45 DX12ImGuiI18n parses UTF-8 JSON dictionary with fragments and unknown rule metadata");

		const char *trB = nullptr;
		const char *trE = nullptr;
		H7Require(DX12ImGuiI18n::TranslateSpan("Upscaling", nullptr, trB, trE) &&
			std::string_view(trB, static_cast<size_t>(trE - trB)) == "\xE8\xB6\x85\xE5\x88\x86\xE8\xBE\xA8\xE7\x8E\x87",
			"H7-45 DX12ImGuiI18n exact UTF-8 lookup translates 'Upscaling'");
		H7Require(!DX12ImGuiI18n::TranslateSpan(trB, trE, trB, trE),
			"H7-45 DX12ImGuiI18n fast-rejects already-CJK strings without double translation");
		H7Require(DX12ImGuiI18n::TranslateSpan("  (model running, edit hidden)", nullptr, trB, trE) &&
			std::string_view(trB, 2) == "  ",
			"H7-45 DX12ImGuiI18n preserves leading spaces on trimmed exact hit");
		H7Require(DX12ImGuiI18n::TranslateSpan("Frame time: 5.99 ms / 167.0 fps", nullptr, trB, trE) &&
			std::string_view(trB, static_cast<size_t>(trE - trB)).find("5.99 ms / 167.0 fps") != std::string_view::npos,
			"H7-45 DX12ImGuiI18n translates dynamic prefix 'Frame time: ...'");
		H7Require(DX12ImGuiI18n::TranslateSpan("Frame time: 2.0 ms per frame", nullptr, trB, trE) &&
			std::string_view(trB, static_cast<size_t>(trE - trB)).find(" / \xE5\xB8\xA7") != std::string_view::npos,
			"H7-45 DX12ImGuiI18n applies data-driven JSON inline fragments");
		H7Require(DX12ImGuiI18n::TranslateSpan("OptiScaler - INS for menu", nullptr, trB, trE) &&
			std::string_view(trB, static_cast<size_t>(trE - trB)).find("INS") != std::string_view::npos,
			"H7-45 DX12ImGuiI18n translates prefix+suffix rule 'OptiScaler - INS for menu'");
		H7Require(!DX12ImGuiI18n::TranslateSpan("167.0", nullptr, trB, trE),
			"H7-45 DX12ImGuiI18n skips numeric-only strings");

		// Multi-module dictionary merge preserves prior keys while adding new entries,
		// and malformed unpaired UTF-16 surrogates are cleanly rejected.
		const char *secondDictJson = "{\"exact\":{\"Sharpness\":\"\\u9510\\u5316\"}}";
		H7Require(DX12ImGuiI18n::LoadDictionaryFromJsonUtf8(secondDictJson, true) &&
			DX12ImGuiI18n::TranslateSpan("Upscaling", nullptr, trB, trE) &&
			DX12ImGuiI18n::TranslateSpan("Sharpness", nullptr, trB, trE),
			"H7-45 DX12ImGuiI18n merge mode combines dictionaries across multiple extra_libraries");
		H7Require(!DX12ImGuiI18n::LoadDictionaryFromJsonUtf8("{\"exact\":{\"Bad\":\"\\uD800\\u0041\"}}", true),
			"H7-45 DX12ImGuiI18n rejects unpaired UTF-16 high surrogate escape");

		HMODULE sysVerMod = LoadLibraryExW(srcPe.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
		if (sysVerMod) {
			const auto *verBase = reinterpret_cast<const uint8_t *>(sysVerMod);
			const auto *verDos = reinterpret_cast<const IMAGE_DOS_HEADER *>(verBase);
			const auto *verNt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(verBase + verDos->e_lfanew);
			DX12ImGuiI18n::ResolvedTargets dummyTargets{};
			H7Require(!DX12ImGuiI18n::ResolveMappedModuleTargets(verBase, verNt->OptionalHeader.SizeOfImage, dummyTargets),
				"H7-45 DX12ImGuiI18n safely rejects non-ImGui PE (version.dll)");
			FreeLibrary(sysVerMod);
		}

		// Deterministic synthetic x64 PE image with .text/.rdata/.pdata verifying call-graph
		// intersection resolves ImFont::CalcTextSizeA & ImFont::RenderText on every machine.
		{
			std::vector<uint8_t> pe(0x5000, 0);
			auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(pe.data());
			dos->e_magic = IMAGE_DOS_SIGNATURE;
			dos->e_lfanew = 0x80;
			auto *nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(pe.data() + 0x80);
			nt->Signature = IMAGE_NT_SIGNATURE;
			nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
			nt->FileHeader.NumberOfSections = 3;
			nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
			nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
			nt->OptionalHeader.SizeOfImage = static_cast<DWORD>(pe.size());
			nt->OptionalHeader.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
			nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress = 0x4000;
			nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size = 7 * 12;

			auto *secs = IMAGE_FIRST_SECTION(nt);
			std::memcpy(secs[0].Name, ".text", 5);
			secs[0].VirtualAddress = 0x1000;
			secs[0].Misc.VirtualSize = 0x2000;
			secs[0].Characteristics = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
			std::memcpy(secs[1].Name, ".rdata", 6);
			secs[1].VirtualAddress = 0x3000;
			secs[1].Misc.VirtualSize = 0x1000;
			secs[1].Characteristics = IMAGE_SCN_MEM_READ;
			std::memcpy(secs[2].Name, ".pdata", 6);
			secs[2].VirtualAddress = 0x4000;
			secs[2].Misc.VirtualSize = 0x1000;
			secs[2].Characteristics = IMAGE_SCN_MEM_READ;

			// Place substring false-positive before the true null-delimited anchor string.
			std::memcpy(pe.data() + 0x3010, "DoNotSave Settings\0", 19);
			const uint32_t anchorRva = 0x3040;
			std::memcpy(pe.data() + anchorRva, "Save Settings\0", 14);

			auto emitCall = [&](uint32_t atRva, uint32_t targetRva) {
				pe[atRva] = 0xE8;
				const int32_t disp = static_cast<int32_t>(static_cast<int64_t>(targetRva) - (static_cast<int64_t>(atRva) + 5));
				std::memcpy(pe.data() + atRva + 1, &disp, 4);
			};

			// Functions: caller(0x1000..0x1060), ButtonEx(0x1100..0x1200), helperA(0x1200..0x1280),
			// helperB(0x1280..0x1300), RenderTextClippedEx(0x1300..0x1500),
			// CalcTextSizeA(0x1600..0x1800, len=0x200=512), RenderText(0x1900..0x1D00, len=0x400=1024).
			const uint32_t leaRva = 0x1008;
			pe[leaRva + 0] = 0x48;
			pe[leaRva + 1] = 0x8D;
			pe[leaRva + 2] = 0x0D; // LEA RCX, [RIP + disp32]
			const int32_t leaDisp = static_cast<int32_t>(static_cast<int64_t>(anchorRva) - (static_cast<int64_t>(leaRva) + 7));
			std::memcpy(pe.data() + leaRva + 3, &leaDisp, 4);
			emitCall(leaRva + 10, 0x1100); // calls ButtonEx

			// ButtonEx calls helperA, CalcTextSizeA, RenderTextClippedEx
			emitCall(0x1110, 0x1200);
			emitCall(0x1120, 0x1600);
			emitCall(0x1130, 0x1300);

			// RenderTextClippedEx calls CalcTextSizeA, RenderText
			emitCall(0x1310, 0x1600);
			emitCall(0x1320, 0x1900);

			const uint32_t pdata[][3] = {
				{ 0x1000, 0x1060, 0x3F00 },
				{ 0x1100, 0x1200, 0x3F00 },
				{ 0x1200, 0x1280, 0x3F00 },
				{ 0x1280, 0x1300, 0x3F00 },
				{ 0x1300, 0x1500, 0x3F00 },
				{ 0x1600, 0x1800, 0x3F00 },
				{ 0x1900, 0x1D00, 0x3F00 },
			};
			std::memcpy(pe.data() + 0x4000, pdata, sizeof(pdata));

			DX12ImGuiI18n::ResolvedTargets synthTargets{};
			H7Require(DX12ImGuiI18n::ResolveMappedModuleTargets(pe.data(), pe.size(), synthTargets) &&
				synthTargets.calcTextSizeARva == 0x1600 && synthTargets.calcTextSizeASize == 0x200 &&
				synthTargets.renderTextRva == 0x1900 && synthTargets.renderTextSize == 0x400,
				"H7-45 DX12ImGuiI18n deterministically resolves CalcTextSizeA and RenderText from synthetic x64 PE");
		}
		DX12ImGuiI18n::ResetForTests();
		DX12ExtraLibraries::ResetForTests();
	}

	DX12LoadLibraryRedirect::ResetForTests();
	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-45-load-library-redirect-parity\n");
}

void TestH746IniParserAndIncludeParity()
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_46_ini_parser_include";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. DLL directory takes priority over CWD in FindDefaultConfigPathForDirs
	{
		const auto modDir = dir / L"dll_dir";
		const auto cwdDir = dir / L"cwd_dir";
		const auto emptyDir = dir / L"empty_dir";
		std::filesystem::create_directories(modDir, ec);
		std::filesystem::create_directories(cwdDir, ec);
		std::filesystem::create_directories(emptyDir, ec);
		WriteH7TextFile(modDir / L"d3dx.ini", "[Constants]\n");
		WriteH7TextFile(cwdDir / L"d3dx.ini", "[Constants]\n");

		const std::wstring both = Bunny::MigotoConfigLocator::FindDefaultConfigPathForDirs(
			modDir.c_str(), cwdDir.c_str());
		H7Require(_wcsicmp(both.c_str(), (modDir / L"d3dx.ini").c_str()) == 0,
			"H7-46 DLL directory d3dx.ini takes precedence over CWD d3dx.ini");

		const std::wstring fallbackCwd = Bunny::MigotoConfigLocator::FindDefaultConfigPathForDirs(
			emptyDir.c_str(), cwdDir.c_str());
		H7Require(_wcsicmp(fallbackCwd.c_str(), (cwdDir / L"d3dx.ini").c_str()) == 0,
			"H7-46 falls back to CWD d3dx.ini when DLL directory lacks one");

		const std::wstring fallbackDefault = Bunny::MigotoConfigLocator::FindDefaultConfigPathForDirs(
			emptyDir.c_str(), emptyDir.c_str());
		H7Require(fallbackDefault == L"d3dx.ini",
			"H7-46 returns bare d3dx.ini when neither directory contains one");
	}

	// 2. Startup IniDocument::LoadFromFile & MigotoConfig::Load reject UTF-16 LE and BE BOM
	{
		const auto utf16LePath = dir / L"startup_utf16le.ini";
		const auto utf16BePath = dir / L"startup_utf16be.ini";
		const unsigned char leBytes[] = { 0xFF, 0xFE, '[', 0, 'S', 0, ']', 0 };
		const unsigned char beBytes[] = { 0xFE, 0xFF, 0, '[', 0, 'S', 0, ']' };
		{
			std::ofstream f(utf16LePath, std::ios::binary | std::ios::trunc);
			f.write(reinterpret_cast<const char *>(leBytes), sizeof(leBytes));
		}
		{
			std::ofstream f(utf16BePath, std::ios::binary | std::ios::trunc);
			f.write(reinterpret_cast<const char *>(beBytes), sizeof(beBytes));
		}
		Bunny::MigotoConfig cfgLe, cfgBe;
		H7Require(!cfgLe.Load(utf16LePath.c_str()) && cfgLe.Error().find(L"UTF-16") != std::wstring::npos,
			"H7-46 startup MigotoConfig::Load rejects UTF-16 LE BOM");
		H7Require(!cfgBe.Load(utf16BePath.c_str()) && cfgBe.Error().find(L"UTF-16") != std::wstring::npos,
			"H7-46 startup MigotoConfig::Load rejects UTF-16 BE BOM");
	}

	// 3. Invalid UTF-8 uses U+FFFD replacement (preserving valid UTF-8 CJK elsewhere in file!)
	{
		const auto mixedUtf8Path = dir / L"mixed_utf8.ini";
		// Valid UTF-8 "中文" is \xE4\xB8\xAD\xE6\x96\x87; invalid UTF-8 byte \xFF on line 3
		const std::string bytes =
			"[ResourceCjk]\n"
			"filename = \xE4\xB8\xAD\xE6\x96\x87.dds\n"
			"bad_val = A\xFF" "B\n";
		{
			std::ofstream f(mixedUtf8Path, std::ios::binary | std::ios::trunc);
			f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		}

		Bunny::IniDocument startupDoc;
		H7Require(startupDoc.LoadFromFile(mixedUtf8Path.c_str()),
			"H7-46 startup IniDocument::LoadFromFile recovers invalid UTF-8 with U+FFFD");
		std::wstring cjkName, badVal;
		H7Require(startupDoc.GetString(L"ResourceCjk", L"filename", &cjkName) &&
			cjkName == L"\u4E2D\u6587.dds",
			"H7-46 startup LoadFromFile preserves valid UTF-8 CJK characters");
		H7Require(startupDoc.GetString(L"ResourceCjk", L"bad_val", &badVal) &&
			badVal == L"A\uFFFDB",
			"H7-46 startup LoadFromFile replaces invalid UTF-8 byte with U+FFFD");

		Bunny::MigotoIniLoadResult loadRes;
		H7Require(Bunny::MigotoIniLoader::LoadWithIncludes(mixedUtf8Path.c_str(), &loadRes),
			"H7-46 LoadWithIncludes recovers invalid UTF-8 with U+FFFD");
		std::wstring incCjk, incBad;
		H7Require(loadRes.document.GetString(L"ResourceCjk", L"filename", &incCjk) &&
			incCjk == L"\u4E2D\u6587.dds",
			"H7-46 LoadWithIncludes preserves valid UTF-8 CJK characters");
		H7Require(loadRes.document.GetString(L"ResourceCjk", L"bad_val", &incBad) &&
			incBad == L"A\uFFFDB",
			"H7-46 LoadWithIncludes replaces invalid UTF-8 byte with U+FFFD");
		bool sawLine3 = false;
		for (const auto &w : loadRes.warnings) {
			if (w.find(L":3") != std::wstring::npos && w.find(L"U+FFFD") != std::wstring::npos)
				sawLine3 = true;
		}
		H7Require(sawLine3, "H7-46 LoadWithIncludes warns with line :3 and U+FFFD replacement");
	}

	// 4. '#' is NOT a comment line, and [Section] allows trailing text/comments after ']' or unclosed '['
	{
		Bunny::IniDocument doc;
		H7Require(doc.Parse(
			L"[Device] ; trailing comment on section header\n"
			L"width = 1280\n"
			L"#hash_is_not_a_comment\n"
			L"[ResourceUnclosed\n"
			L"width = 64\n"),
			"H7-46 Parse trailing-comment and unclosed section headers");
		int w = 0;
		H7Require(doc.GetInt(L"Device", L"width", &w) && w == 1280,
			"H7-46 [Device] ; trailing comment parsed as [Device]");
		int rw = 0;
		H7Require(doc.GetInt(L"ResourceUnclosed", L"width", &rw) && rw == 64,
			"H7-46 unclosed [ResourceUnclosed opened section like DX11 GetPrivateProfileString");
		bool sawHashMalformed = false;
		for (const auto &warn : doc.Warnings()) {
			if (warn.find(L"Malformed line") != std::wstring::npos &&
				warn.find(L"#hash_is_not_a_comment") != std::wstring::npos)
				sawHashMalformed = true;
		}
		H7Require(sawHashMalformed,
			"H7-46 '#' line inside [Device] is not swallowed as a comment and triggers Malformed line warning");
	}

	// 5 & 6. Unknown [Include*] key warning + [Include]-only user_config
	{
		const auto modIni = dir / L"mod_sub.ini";
		WriteH7TextFile(modIni,
			"[Include]\n"
			"user_config = hijacked_by_mod.ini\n"
			"bad_mod_include_key = foo.ini\n"
			"[Constants]\n"
			"global $mod_ok = 1\n");

		const auto rootIni = dir / L"root_inc.ini";
		WriteH7TextFile(rootIni,
			"[Include]\n"
			"include = mod_sub.ini\n"
			"incude_typo = oops.ini\n"
			"[IncludeExtra]\n"
			"user_config = hijacked_by_extra.ini\n"
			"unknown_extra_key = bar.ini\n"
			"[Constants]\n"
			"global $root_ok = 1\n");

		Bunny::MigotoIniLoadResult res;
		H7Require(Bunny::MigotoIniLoader::LoadWithIncludes(rootIni.c_str(), &res),
			"H7-46 LoadWithIncludes with [Include*] tests");
		// user_config must default to d3dx_user.ini (ignoring both [IncludeExtra] and mod_sub.ini [Include])!
		const std::wstring expectedUserCfg = (dir / L"d3dx_user.ini").wstring();
		H7Require(_wcsicmp(res.userConfigPath.c_str(), expectedUserCfg.c_str()) == 0,
			"H7-46 user_config ignores [IncludeExtra] and namespaced mod [Include] sections");

		bool sawRootUnknown = false;
		bool sawExtraUnknown = false;
		bool sawModUnknown = false;
		for (const auto &warn : res.warnings) {
			if (warn.find(L"Unrecognised entry") != std::wstring::npos) {
				if (warn.find(L"incude_typo") != std::wstring::npos) sawRootUnknown = true;
				if (warn.find(L"unknown_extra_key") != std::wstring::npos) sawExtraUnknown = true;
				if (warn.find(L"bad_mod_include_key") != std::wstring::npos) sawModUnknown = true;
			}
		}
		H7Require(sawRootUnknown && sawExtraUnknown && sawModUnknown,
			"H7-46 unknown keys in [Include], [IncludeExtra], and mod [Include] all emit Unrecognised entry warnings");

		// Explicit user_config in exact root [Include] IS respected!
		const auto rootCustomIni = dir / L"root_custom_user.ini";
		WriteH7TextFile(rootCustomIni,
			"[Include]\n"
			"user_config = custom_user.ini\n"
			"[IncludeExtra]\n"
			"user_config = ignored_extra.ini\n");
		Bunny::MigotoIniLoadResult res2;
		H7Require(Bunny::MigotoIniLoader::LoadWithIncludes(rootCustomIni.c_str(), &res2),
			"H7-46 LoadWithIncludes with root [Include] user_config");
		H7Require(_wcsicmp(res2.userConfigPath.c_str(), (dir / L"custom_user.ini").c_str()) == 0,
			"H7-46 exact root [Include] user_config is honored");
	}

	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-46-ini-parser-and-include-parity\n");
}

std::atomic<int> gH747WaitForDebuggerCount{ 0 };
std::atomic<int> gH747WaitForDebuggerLastLevel{ 0 };

void H747RecordWaitForDebugger(int level)
{
	gH747WaitForDebuggerLastLevel.store(level, std::memory_order_release);
	gH747WaitForDebuggerCount.fetch_add(1, std::memory_order_acq_rel);
}

std::atomic<int> gH747ParentSetCursorCount{ 0 };
std::atomic<bool> gH747ParentHandleSetCursor{ false };

LRESULT CALLBACK H747ParentWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (msg == WM_SETCURSOR) {
		gH747ParentSetCursorCount.fetch_add(1, std::memory_order_acq_rel);
		if (gH747ParentHandleSetCursor.load(std::memory_order_acquire))
			return TRUE;
		return FALSE;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void TestH747SystemDeviceLifecycleParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_47_lifecycle";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Startup includes + deferred reload scheduling matrix (DX11 IniHandler.cpp:4603 + HackerDXGI.cpp:256)
	{
		H7Require(DX12Runtime::ShouldLoadIncludesSynchronouslyAtStartup(std::optional<int>(-1), true),
			"H7-47 delay=-1, skip=1 loads includes synchronously at startup");
		H7Require(!DX12Runtime::ShouldScheduleDeferredReload(std::optional<int>(-1)),
			"H7-47 delay=-1 disables deferred reload");

		H7Require(DX12Runtime::ShouldLoadIncludesSynchronouslyAtStartup(std::optional<int>(0), false),
			"H7-47 delay=0, skip=0 loads includes synchronously at startup");
		H7Require(DX12Runtime::ShouldScheduleDeferredReload(std::optional<int>(0)),
			"H7-47 delay=0 still schedules deferred reload");

		H7Require(!DX12Runtime::ShouldLoadIncludesSynchronouslyAtStartup(std::optional<int>(0), true),
			"H7-47 delay=0, skip=1 defers includes load");
		H7Require(DX12Runtime::ShouldLoadIncludesSynchronouslyAtStartup(std::optional<int>(5), false),
			"H7-47 delay=5, skip=0 loads includes synchronously AND schedules delayed reload");
		H7Require(DX12Runtime::ShouldScheduleDeferredReload(std::optional<int>(5)),
			"H7-47 delay=5 schedules deferred reload");
		H7Require(!DX12Runtime::ShouldLoadIncludesSynchronouslyAtStartup(std::optional<int>(5), true),
			"H7-47 delay=5, skip=1 defers includes load");
		H7Require(DX12Runtime::ShouldLoadIncludesSynchronouslyAtStartup(std::nullopt, false),
			"H7-47 unset delay, skip=0 loads includes synchronously");
		H7Require(!DX12Runtime::ShouldLoadIncludesSynchronouslyAtStartup(std::nullopt, true),
			"H7-47 unset delay, skip=1 defers includes load");
		H7Require(DX12Runtime::ShouldScheduleDeferredReload(std::nullopt),
			"H7-47 unset delay schedules deferred reload");

		// config_initialization_delay = 0 fires on first Present (even when presentCount == 0)
		const auto deferredIni = dir / L"deferred_zero.ini";
		WriteH7TextFile(deferredIni,
			"[Constants]\n"
			"global $h747_deferred_loaded = 42\n");
		ReloadEmptyH7Ini(dir);
		DX12ModScheduleInitialLoad(deferredIni.c_str(), std::optional<int>(0), true);
		DX12ModMaybeRunDeferredInitialLoad();
		MigotoCommandVmUtils::State vm;
		H7Require(vm.Evaluate(L"$h747_deferred_loaded") == 42.0,
			"H7-47 DX12ModMaybeRunDeferredInitialLoad ran immediately for delay=0 even at present==0");
	}

	// 2. Reload re-checks [Logging] waitfordebugger and live installs/uninstalls [Logging] crash
	{
		gH747WaitForDebuggerCount.store(0, std::memory_order_release);
		gH747WaitForDebuggerLastLevel.store(0, std::memory_order_release);
		DX12Runtime::WaitForDebuggerOverride.store(&H747RecordWaitForDebugger, std::memory_order_release);
		DX12CrashReportResetLegacyForTests();

		const auto dbgIni = dir / L"reload_logging.ini";
		WriteH7TextFile(dbgIni,
			"[Logging]\n"
			"waitfordebugger = 2\n"
			"crash = 2\n");
		LoadH7Ini(dbgIni, "H7-47 reload waitfordebugger=2 and crash=2");
		H7Require(gH747WaitForDebuggerCount.load(std::memory_order_acquire) == 1 &&
			gH747WaitForDebuggerLastLevel.load(std::memory_order_acquire) == 2,
			"H7-47 reload triggered HandleWaitForDebugger(2)");
		H7Require(DX12CrashReportLegacyLevel() == 2,
			"H7-47 reload installed legacy crash handler level 2");
		H7Require(DX12CrashReportHasStandbyWorker(),
			"H7-47 installing legacy crash handler pre-spawned standby dump worker");

		// Reload with waitfordebugger=0 and crash=0 -> must NOT re-trigger debugger wait and must uninstall legacy crash!
		WriteH7TextFile(dbgIni,
			"[Logging]\n"
			"waitfordebugger = 0\n"
			"crash = 0\n");
		LoadH7Ini(dbgIni, "H7-47 reload waitfordebugger=0 and crash=0");
		H7Require(gH747WaitForDebuggerCount.load(std::memory_order_acquire) == 1,
			"H7-47 waitfordebugger=0 did not invoke debugger wait");
		H7Require(DX12CrashReportLegacyLevel() == 0,
			"H7-47 reload with crash=0 uninstalled legacy crash handler");

		DX12Runtime::WaitForDebuggerOverride.store(nullptr, std::memory_order_release);
	}

	// 3. Pre-spawned standby crash-dump worker thread executes minidump without CreateThread
	{
		DX12CrashReportShutdownStandbyWorker();
		H7Require(!DX12CrashReportHasStandbyWorker(), "H7-47 standby worker shut down cleanly");

		DX12CrashReportInstall();
		H7Require(DX12CrashReportHasStandbyWorker(), "H7-47 DX12CrashReportInstall pre-spawned standby worker");
		const uint64_t beforeCount = DX12CrashReportStandbyDumpCount();
		wchar_t dumpPath[MAX_PATH] = {};
		const bool wrote = DX12CrashReportWriteMinidumpToDirectory(dir.c_str(), dumpPath, ARRAYSIZE(dumpPath));
		H7Require(wrote && dumpPath[0] != L'\0', "H7-47 standby worker wrote minidump");
		H7Require(DX12CrashReportStandbyDumpCount() == beforeCount + 1,
			"H7-47 minidump ran on pre-spawned standby worker thread");
		H7Require(std::filesystem::exists(dumpPath) && std::filesystem::file_size(dumpPath, ec) > 0,
			"H7-47 minidump file exists and is non-empty");

		DX12CrashReportShutdownStandbyWorker();
		H7Require(!DX12CrashReportHasStandbyWorker(), "H7-47 standby worker cleaned up after test");
	}

	// 4. WM_SETCURSOR parent-first forwarding + HTCLIENT class cursor tracking even when hide_cursor=0
	{
		const auto cursorIni = dir / L"cursor_hooks.ini";
		WriteH7TextFile(cursorIni,
			"[Device]\n"
			"hide_cursor = 1\n");
		LoadH7Ini(cursorIni, "H7-47 install mouse hooks");
		H7Require(DX12DeviceWindowHooks::AreMouseHooksInstalled(), "H7-47 mouse hooks installed");

		// Turn hide_cursor off while keeping mouse hooks installed (matches DX11 when hooks stay active).
		WriteH7TextFile(cursorIni,
			"[Device]\n"
			"hide_cursor = 0\n");
		LoadH7Ini(cursorIni, "H7-47 disable hide_cursor with hooks active");

		HCURSOR handCursor = LoadCursorW(nullptr, IDC_HAND);
		HCURSOR crossCursor = LoadCursorW(nullptr, IDC_CROSS);
		WNDCLASSEXW parentWc{};
		parentWc.cbSize = sizeof(parentWc);
		parentWc.lpfnWndProc = H747ParentWndProc;
		parentWc.hInstance = GetModuleHandleW(nullptr);
		parentWc.hCursor = handCursor;
		parentWc.lpszClassName = L"DX12H747ParentCursorWnd";
		RegisterClassExW(&parentWc);

		WNDCLASSEXW childWc{};
		childWc.cbSize = sizeof(childWc);
		childWc.lpfnWndProc = DefWindowProcW;
		childWc.hInstance = GetModuleHandleW(nullptr);
		childWc.hCursor = crossCursor;
		childWc.lpszClassName = L"DX12H747ChildCursorWnd";
		RegisterClassExW(&childWc);

		HWND parentHwnd = CreateWindowExW(
			0, parentWc.lpszClassName, L"H747Parent", WS_OVERLAPPEDWINDOW,
			0, 0, 128, 96, nullptr, nullptr, parentWc.hInstance, nullptr);
		HWND childHwnd = CreateWindowExW(
			0, childWc.lpszClassName, L"H747Child", WS_CHILD,
			0, 0, 64, 48, parentHwnd, nullptr, childWc.hInstance, nullptr);
		H7Require(parentHwnd != nullptr && childHwnd != nullptr, "H7-47 create parent and child windows");

		// Case A: Parent handles WM_SETCURSOR (returns TRUE) -> child DefWindowProcW returns TRUE and does NOT overwrite cursor!
		::SetCursor(handCursor);
		gH747ParentSetCursorCount.store(0, std::memory_order_release);
		gH747ParentHandleSetCursor.store(true, std::memory_order_release);
		const LRESULT handledRet = DefWindowProcW(
			childHwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(childHwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		H7Require(handledRet == TRUE, "H7-47 WM_SETCURSOR forwarded to parent and returned parent's TRUE");
		H7Require(gH747ParentSetCursorCount.load(std::memory_order_acquire) == 1,
			"H7-47 parent received WM_SETCURSOR from child DefWindowProcW");
		H7Require(DX12DeviceWindowHooks::TrackedCursor() == handCursor,
			"H7-47 child did not override cursor after parent handled WM_SETCURSOR");

		// Case B: Parent declines WM_SETCURSOR (returns FALSE) -> child HTCLIENT routes class cursor through ::SetCursor
		gH747ParentHandleSetCursor.store(false, std::memory_order_release);
		const LRESULT clientRet = DefWindowProcW(
			childHwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(childHwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		H7Require(clientRet == FALSE, "H7-47 HTCLIENT WM_SETCURSOR returns FALSE to match Win32/DX11 DefWindowProc");
		H7Require(gH747ParentSetCursorCount.load(std::memory_order_acquire) == 2,
			"H7-47 parent was still consulted before child HTCLIENT handling");
		H7Require(DX12DeviceWindowHooks::TrackedCursor() == crossCursor,
			"H7-47 child HTCLIENT class cursor routed through HookedSetCursor even when hide_cursor=0");

		// Case C: Non-client hit test (HTCAPTION) still forwards to parent first!
		gH747ParentHandleSetCursor.store(true, std::memory_order_release);
		const LRESULT ncRet = DefWindowProcW(
			childHwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(childHwnd), MAKELPARAM(HTCAPTION, WM_MOUSEMOVE));
		H7Require(ncRet == TRUE && gH747ParentSetCursorCount.load(std::memory_order_acquire) == 3,
			"H7-47 non-client WM_SETCURSOR also forwards to parent first");

		DestroyWindow(childHwnd);
		DestroyWindow(parentHwnd);
		UnregisterClassW(childWc.lpszClassName, childWc.hInstance);
		UnregisterClassW(parentWc.lpszClassName, parentWc.hInstance);
	}

	// 5. Upscaling ResizeBuffers failure rolls back upscaling state cleanly (no half-active upscaling)
	{
		H7GpuContext ctx(device);
		ComPtr<IDXGIFactory4> wrappedFactory;
		{
			ComPtr<IDXGIFactory4> raw = factory;
			void *ptr = raw.Detach();
			H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &ptr), "H7-47 wrap DXGI factory");
			wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(ptr));
		}

		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"DX12H747UpscaleWnd";
		RegisterClassExW(&wc);
		HWND hwnd = CreateWindowExW(
			0, wc.lpszClassName, L"H747Upscale", WS_OVERLAPPEDWINDOW,
			0, 0, 128, 96, nullptr, nullptr, wc.hInstance, nullptr);
		H7Require(hwnd != nullptr, "H7-47 create upscaling window");

		const auto upIni = dir / L"upscale_rollback.ini";
		WriteH7TextFile(upIni,
			"[Device]\n"
			"width = 128\n"
			"height = 96\n"
			"upscaling = 1\n"
			"upscale_mode = 0\n");
		LoadH7Ini(upIni, "H7-47 load upscaling ini");

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 64;
		scDesc.Height = 48;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

		ComPtr<IDXGISwapChain1> sc1;
		H7CheckHr(wrappedFactory->CreateSwapChainForHwnd(
			ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1), "H7-47 create upscaling swapchain");

		DXGI_SWAP_CHAIN_DESC1 activeDesc{};
		H7CheckHr(sc1->GetDesc1(&activeDesc), "H7-47 GetDesc1 before rollback");
		H7Require(activeDesc.Width == 64 && activeDesc.Height == 48,
			"H7-47 upscaling active initially (64x48 fake vs 128x96 real)");

		auto *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc1.Get()));
		DX12RuntimeState::SetActiveSwapChain(nativeSc);

		// Provoke invalid ResizeBuffers (exceeds D3D12 max texture dimension) -> must fail AND roll back upscaling state cleanly!
		const HRESULT badHr = sc1->ResizeBuffers(2, 100000, 100000, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
		H7Require(FAILED(badHr), "H7-47 invalid upscaling ResizeBuffers returned failure HRESULT");

		DXGI_SWAP_CHAIN_DESC1 rolledBackDesc{};
		H7CheckHr(sc1->GetDesc1(&rolledBackDesc), "H7-47 GetDesc1 after rollback");
		H7Require(rolledBackDesc.Width == 128 && rolledBackDesc.Height == 96,
			"H7-47 failed upscaling ResizeBuffers rolled back mUpscalingActive so GetDesc1 returns real 128x96 swapchain");

		ComPtr<ID3D12Resource> postRollbackBb0;
		H7CheckHr(sc1->GetBuffer(0, IID_PPV_ARGS(&postRollbackBb0)), "H7-47 GetBuffer(0) after rollback");
		H7Require(postRollbackBb0->GetDesc().Width == 128 && postRollbackBb0->GetDesc().Height == 96,
			"H7-47 GetBuffer(0) after upscaling rollback returns real 128x96 backbuffer");
		H7Require(!DX12DeviceConfig::IsFakeSwapChainActive(nativeSc),
			"H7-47 failed upscaling ResizeBuffers cleared FakeSwapChainActive");

		ComPtr<ID3D12Resource> fakeBb;
		H7Require(!DX12DeviceConfig::AcquireFakeBackBuffer(nativeSc, 0, &fakeBb),
			"H7-47 no stale fake backbuffers remain registered after rollback");
		H7Require(DX12RuntimeState::AcquireCurrentBackBuffer(&fakeBb, DX12BackBufferSelect::Fake) &&
			fakeBb->GetDesc().Width == 128 && fakeBb->GetDesc().Height == 96,
			"H7-47 f_bb falls back cleanly to real 128x96 backbuffer after rollback");
		fakeBb.Reset();

		ctx.WaitIdle();
		ctx.DumpDebugMessages();
		H7Require(ctx.debugErrorCount == 0, "H7-47 upscaling rollback had 0 D3D12 debug errors");

		postRollbackBb0.Reset();
		DX12RuntimeState::SetActiveSwapChain(nullptr);
		DXGIHookRuntime::ForgetSwapChain(nativeSc);
		sc1.Reset();
		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
	}

	ReloadEmptyH7Ini(dir);
	DX12DeviceConfig::Reset();
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-47-system-device-lifecycle-parity\n");
}

void TestH748DebugLocksAndHooksLogParity()
{
	std::error_code ec;
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / L"projectbunny_h7_48_locks_hooks_log";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. [Logging] debug_locks: CRITICAL_SECTION IAT hooks, DeleteCriticalSection cleanup,
	//    stack backtraces, and __debugbreak() policy/eligibility.
	{
		H7Require(DX12LockOrderChecker::BreakOnCycleWhenDebuggerAttached(),
			"H7-48 BreakOnCycleWhenDebuggerAttached defaults to true");
		DX12LockOrderChecker::SetBreakOnCycleWhenDebuggerAttached(false);
		DX12LockOrderChecker::Reset();
		DX12LockOrderChecker::SetEnabled(true);

		H7Require(DX12LockOrderChecker::SelfModuleHooksInstalled(),
			"H7-48 self-module lock IAT hooks installed");
		H7Require(DX12LockOrderChecker::CriticalSectionHooksInstalled(),
			"H7-48 CRITICAL_SECTION IAT hooks installed");

		CRITICAL_SECTION csA{};
		CRITICAL_SECTION csB{};
		InitializeCriticalSection(&csA);
		InitializeCriticalSection(&csB);

		// Recursive same-thread CRITICAL_SECTION entry must NOT report a cycle.
		DX12LockOrderChecker::HintNextLockName(&csA, "H748_CsA");
		EnterCriticalSection(&csA);
		EnterCriticalSection(&csA);
		H7Require(TryEnterCriticalSection(&csA) != FALSE, "H7-48 recursive TryEnterCriticalSection succeeded");
		LeaveCriticalSection(&csA);
		LeaveCriticalSection(&csA);
		LeaveCriticalSection(&csA);
		H7Require(DX12LockOrderChecker::CycleCount() == 0,
			"H7-48 recursive CRITICAL_SECTION acquisition produced 0 cycles");

		// Record order csA -> csB.
		DX12LockOrderChecker::HintNextLockName(&csA, "H748_CsA");
		EnterCriticalSection(&csA);
		DX12LockOrderChecker::HintNextLockName(&csB, "H748_CsB");
		EnterCriticalSection(&csB);
		LeaveCriticalSection(&csB);
		LeaveCriticalSection(&csA);
		H7Require(DX12LockOrderChecker::CycleCount() == 0,
			"H7-48 first csA -> csB order produced 0 cycles");

		// Non-blocking TryEnterCriticalSection cannot deadlock (DX11 lock.cpp parity):
		// taking csA via TryEnter while holding csB must produce 0 false-positive cycles.
		EnterCriticalSection(&csB);
		H7Require(TryEnterCriticalSection(&csA) != FALSE, "H7-48 TryEnterCriticalSection(&csA) succeeded");
		LeaveCriticalSection(&csA);
		LeaveCriticalSection(&csB);
		H7Require(DX12LockOrderChecker::CycleCount() == 0,
			"H7-48 non-blocking TryEnterCriticalSection produced 0 false-positive cycles");

		// Trigger real blocking AB-BA inversion csB -> csA via EnterCriticalSection.
		EnterCriticalSection(&csB);
		EnterCriticalSection(&csA);
		LeaveCriticalSection(&csA);
		LeaveCriticalSection(&csB);

		H7Require(DX12LockOrderChecker::CycleCount() == 1,
			"H7-48 CRITICAL_SECTION AB-BA inversion detected");
		const std::string lastCycle = DX12LockOrderChecker::LastCycle();
		H7Require(lastCycle.find("Lock-order inversion") != std::string::npos &&
			lastCycle.find("H748_CsA") != std::string::npos &&
			lastCycle.find("H748_CsB") != std::string::npos,
			"H7-48 LastCycle named both inverted CRITICAL_SECTION locks");
		const std::string backtrace = DX12LockOrderChecker::LastCycleBacktrace();
		H7Require(!backtrace.empty() &&
			backtrace.find("+0x") != std::string::npos &&
			backtrace.find("dx12_runtime_audit") != std::string::npos,
			"H7-48 LastCycleBacktrace captured formatted module+0xoffset stack frames");
		H7Require(DX12LockOrderChecker::BreakOnCycleEligibleCount() == 1,
			"H7-48 debugger-break eligibility incremented on cycle detection");

		// DeleteCriticalSection must purge csA from the dependency graph so address reuse
		// in the opposite order (csB -> csA) does NOT report a false cycle!
		DeleteCriticalSection(&csA);
		InitializeCriticalSection(&csA);
		EnterCriticalSection(&csB);
		EnterCriticalSection(&csA);
		LeaveCriticalSection(&csA);
		LeaveCriticalSection(&csB);
		H7Require(DX12LockOrderChecker::CycleCount() == 1,
			"H7-48 DeleteCriticalSection purged csA edges so reused address csB -> csA produced no false cycle");

		// Now csB -> csA is recorded, so taking csA -> csB detects the new cycle!
		EnterCriticalSection(&csA);
		EnterCriticalSection(&csB);
		LeaveCriticalSection(&csB);
		LeaveCriticalSection(&csA);
		H7Require(DX12LockOrderChecker::CycleCount() == 2,
			"H7-48 new reverse order csA -> csB after address reuse detected cleanly");

		DeleteCriticalSection(&csA);
		DeleteCriticalSection(&csB);

		DX12LockOrderChecker::Reset();
		H7Require(DX12LockOrderChecker::CycleCount() == 0 &&
			DX12LockOrderChecker::LastCycle().empty() &&
			DX12LockOrderChecker::LastCycleBacktrace().empty() &&
			DX12LockOrderChecker::BreakOnCycleEligibleCount() == 0,
			"H7-48 Reset cleared cycles, backtrace, and break counter");
		DX12LockOrderChecker::SetEnabled(false);
		DX12LockOrderChecker::SetBreakOnCycleWhenDebuggerAttached(true);
	}

	// 2. hooks_log.txt under [Logging] debug = 1 + hook event logging + sharing-violation rotation
	{
		DX12HooksLog::Close();
		DX12HooksLog::SetDirectoryOverride(dir.wstring());
		DX12DeviceWindowHooks::Shutdown();

		const std::wstring selfModDir = DX12HooksLog::ResolveModuleDirectory(GetModuleHandleW(nullptr));
		H7Require(!selfModDir.empty() && std::filesystem::exists(selfModDir),
			"H7-48 ResolveModuleDirectory resolves current executable directory");

		const auto iniOff = dir / L"debug_off.ini";
		WriteH7TextFile(iniOff,
			"[Logging]\n"
			"debug = 0\n");
		LoadH7Ini(iniOff, "H7-48 load debug=0 ini");
		H7Require(!DX12HooksLog::IsOpen(), "H7-48 hooks_log.txt stays closed when debug=0");

		const auto iniInfoOverride = dir / L"log_level_info.ini";
		WriteH7TextFile(iniInfoOverride,
			"[Logging]\n"
			"log_level = info\n"
			"debug = 1\n");
		LoadH7Ini(iniInfoOverride, "H7-48 load log_level=info overriding debug=1");
		H7Require(!DX12HooksLog::IsOpen(), "H7-48 explicit log_level=info keeps hooks_log.txt closed even if debug=1");

		const auto iniLogLevelDebug = dir / L"log_level_debug.ini";
		WriteH7TextFile(iniLogLevelDebug,
			"[Logging]\n"
			"log_level = debug\n");
		LoadH7Ini(iniLogLevelDebug, "H7-48 load log_level=debug ini");
		H7Require(DX12HooksLog::IsOpen(), "H7-48 log_level=debug opens hooks_log.txt");
		DX12HooksLog::Close();

		const auto iniOn = dir / L"debug_on.ini";
		WriteH7TextFile(iniOn,
			"[Logging]\n"
			"debug = 1\n"
			"[Device]\n"
			"full_screen = 2\n");
		LoadH7Ini(iniOn, "H7-48 load debug=1 + full_screen=2 ini");
		H7Require(DX12HooksLog::IsOpen(), "H7-48 hooks_log.txt opened when [Logging] debug=1");
		const std::filesystem::path logPath(DX12HooksLog::ActivePath());
		H7Require(_wcsicmp(logPath.filename().c_str(), L"hooks_log.txt") == 0,
			"H7-48 first hooks log file is hooks_log.txt");

		// Also exercise DX12HookRegistry logging (nullptr target fails fast with ERROR_PROC_NOT_FOUND,
		// so log a direct Nektra HookFunction attempt on a non-null dummy? Better: read SetWindowPos entry
		// AND exercise DX12HooksLog::Write + DX12DeviceWindowHooks::Shutdown removal log).
		DX12DeviceWindowHooks::Shutdown();
		DX12HooksLog::Close();

		std::ifstream ifs(logPath, std::ios::binary);
		H7Require(ifs.good(), "H7-48 hooks_log.txt readable on disk");
		const std::string logText((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
		ifs.close();
		H7Require(logText.find("3DMigoto DX12 hooks log opened") != std::string::npos,
			"H7-48 hooks_log.txt contains startup banner");
		H7Require(logText.find("Installed user32 hook SetWindowPos") != std::string::npos,
			"H7-48 hooks_log.txt recorded real user32 SetWindowPos MinHook installation");
		H7Require(logText.find("Removed user32 SetWindowPos hook") != std::string::npos,
			"H7-48 hooks_log.txt recorded real user32 SetWindowPos MinHook removal");

		// Sharing-violation rotation: lock hooks_log.txt and hooks_log1.txt -> must rotate to hooks_log2.txt!
		const auto lock0Path = dir / L"hooks_log.txt";
		const auto lock1Path = dir / L"hooks_log1.txt";
		HANDLE hLock0 = CreateFileW(lock0Path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
			nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		HANDLE hLock1 = CreateFileW(lock1Path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
			nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		H7Require(hLock0 != INVALID_HANDLE_VALUE && hLock1 != INVALID_HANDLE_VALUE,
			"H7-48 hold exclusive-write locks on hooks_log.txt and hooks_log1.txt");

		H7Require(DX12HooksLog::OpenInDirectory(dir.wstring()),
			"H7-48 OpenInDirectory succeeded via sharing-violation rotation");
		const std::filesystem::path rotatedPath(DX12HooksLog::ActivePath());
		H7Require(_wcsicmp(rotatedPath.filename().c_str(), L"hooks_log2.txt") == 0,
			"H7-48 sharing violations rotated to hooks_log2.txt");
		DX12HooksLog::Write("INFO", "H7-48 rotated entry check");

		// Reloading with debug=0 closes hooks_log2.txt cleanly.
		LoadH7Ini(iniOff, "H7-48 reload debug=0 closes hooks log");
		H7Require(!DX12HooksLog::IsOpen(), "H7-48 reload with debug=0 closed hooks_log2.txt");

		std::ifstream ifs2(rotatedPath, std::ios::binary);
		const std::string rotText((std::istreambuf_iterator<char>(ifs2)), std::istreambuf_iterator<char>());
		ifs2.close();
		H7Require(rotText.find("H7-48 rotated entry check") != std::string::npos,
			"H7-48 rotated hooks_log2.txt contains written entry");

		CloseHandle(hLock1);
		CloseHandle(hLock0);
		DX12HooksLog::SetDirectoryOverride(L"");
	}

	ReloadEmptyH7Ini(dir);
	DX12DeviceConfig::Reset();
	DX12HooksLog::SetDirectoryOverride(L"");
	DX12HooksLog::Close();
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-48-debug-locks-and-hooks-log-parity\n");
}

void WriteH7Rgba2SliceArrayDds(const std::filesystem::path &path,
	std::array<uint8_t, 4> slice0, std::array<uint8_t, 4> slice1)
{
	// DDS_MAGIC (4B) + DDS_HEADER (124B, DX10 FourCC) + DDS_HEADER_DXT10 (20B, arraySize=2) + 2 x 4B 1x1 RGBA8 slices.
	std::array<uint32_t, 39> words{};
	words[0] = 0x20534444u;  // "DDS "
	words[1] = 124u;         // dwSize
	words[2] = 0x0002100Fu;  // DDSD_CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|MIPMAPCOUNT
	words[3] = 1u;           // dwHeight
	words[4] = 1u;           // dwWidth
	words[5] = 4u;           // dwPitchOrLinearSize
	words[7] = 1u;           // dwMipMapCount
	words[19] = 32u;         // ddspf.dwSize
	words[20] = 0x00000004u; // DDPF_FOURCC
	words[21] = 0x30315844u; // "DX10"
	words[27] = 0x00001000u; // DDSCAPS_TEXTURE
	// DDS_HEADER_DXT10 starts at words[32]:
	words[32] = static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
	words[33] = 3u;          // D3D10_RESOURCE_DIMENSION_TEXTURE2D
	words[34] = 0u;          // miscFlag
	words[35] = 2u;          // arraySize = 2
	words[36] = 0u;          // miscFlags2
	words[37] = uint32_t(slice0[0]) | (uint32_t(slice0[1]) << 8) | (uint32_t(slice0[2]) << 16) | (uint32_t(slice0[3]) << 24);
	words[38] = uint32_t(slice1[0]) | (uint32_t(slice1[1]) << 8) | (uint32_t(slice1[2]) << 16) | (uint32_t(slice1[3]) << 24);
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out.write(reinterpret_cast<const char *>(words.data()), sizeof(words));
	H7Require(out.good(), "write H7 2-slice Texture2DArray DDS");
}

void TestH759NativePrimitivesP1ToP5Parity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	H7GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() / "pb_dx12_h7_59_native_p1_p5";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / "d3dx.ini";

	WriteH7TextFile(dir / L"fs_vs.hlsl",
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"fill_typed_cs.hlsl",
		"Texture1D<float4> IniParams : register(t120);\n"
		"RWBuffer<uint> outBuf : register(u0);\n"
		"[numthreads(1, 1, 1)]\n"
		"void main(uint3 dtid : SV_DispatchThreadID) {\n"
		"  float x = IniParams.Load(int2(0, 0)).x;\n"
		"  outBuf[0] = (uint)(x * 255.0 + 0.5);\n"
		"}\n");
	WriteH7TextFile(dir / L"buf_srv_ps.hlsl",
		"Buffer<uint> typedBuf : register(t0);\n"
		"StructuredBuffer<float2> structBuf : register(t1);\n"
		"ByteAddressBuffer rawBuf : register(t2);\n"
		"Buffer<float4> unboundBuf : register(t3);\n"
		"float4 main(float4 pos : SV_Position) : SV_Target0 {\n"
		"  float r = (float)typedBuf[0] / 255.0;\n"
		"  float g = structBuf[0].x;\n"
		"  float b = (float)(rawBuf.Load(0) & 0xFFu) / 255.0;\n"
		"  float4 extra = (pos.x < -100.0) ? unboundBuf[0] : float4(0, 0, 0, 0);\n"
		"  return float4(r, g, b, 1.0) + extra;\n"
		"}\n");
	WriteH7TextFile(dir / L"quad_vs.hlsl",
		"float4 main(float2 pos : POSITION) : SV_Position {\n"
		"  return float4(pos, 0.5, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"green_ps.hlsl",
		"float4 main() : SV_Target0 { return float4(0.0, 1.0, 0.0, 1.0); }\n");
	WriteH7TextFile(dir / L"present_bake_ps.hlsl",
		"Texture1D<float4> IniParams : register(t120);\n"
		"Buffer<uint> typedBuf : register(t28);\n"
		"float4 main() : SV_Target0 {\n"
		"  float x88 = IniParams.Load(int2(88, 0)).x;\n"
		"  float b = (float)typedBuf[0] / 255.0;\n"
		"  return float4(x88, 0.25, b, 1.0);\n"
		"}\n");
	WriteH7TextFile(dir / L"sample_tex0_ps.hlsl",
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main() : SV_Target0 { return tex0.Load(int3(0, 0, 0)); }\n");

	const auto gameVs = CompileH7Shader(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto gamePs = CompileH7Shader(
		"float4 main() : SV_Target0 { return float4(0.0, 0.0, 0.0, 1.0); }\n", "main", "ps_5_0");
	const uint64_t gamePsHash = DX12ModHashShaderBytecode(gamePs->GetBufferPointer(), gamePs->GetBufferSize());

	const auto gameQuadVs = CompileH7Shader(
		"float4 main(float2 pos : POSITION) : SV_Position {\n"
		"  return float4(pos, 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto gameQuadPs = CompileH7Shader(
		"float4 main() : SV_Target0 { return float4(0.0, 1.0, 0.0, 1.0); }\n", "main", "ps_5_0");
	const uint64_t gameQuadPsHash = DX12ModHashShaderBytecode(gameQuadPs->GetBufferPointer(), gameQuadPs->GetBufferSize());

	const auto gameArrPs = CompileH7Shader(
		"Texture2DArray<float4> arrTex : register(t0);\n"
		"float4 main() : SV_Target0 { return arrTex.Load(int4(0, 0, 1, 0)); }\n", "main", "ps_5_0");
	const uint64_t gameArrPsHash = DX12ModHashShaderBytecode(gameArrPs->GetBufferPointer(), gameArrPs->GetBufferSize());

	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;
	srvRange.RegisterSpace = 0;
	srvRange.OffsetInDescriptorsFromTableStart = 0;
	D3D12_ROOT_PARAMETER rootParam{};
	rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParam.DescriptorTable = { 1, &srvRange };
	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.NumParameters = 1;
	rsDesc.pParameters = &rootParam;
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H7CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H7-59 ser RS");
	ComPtr<ID3D12RootSignature> rs;
	H7CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H7-59 RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.VS = { gameVs->GetBufferPointer(), gameVs->GetBufferSize() };
	pd.PS = { gamePs->GetBufferPointer(), gamePs->GetBufferSize() };
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoSingle;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoSingle)), "H7-59 psoSingle");

	D3D12_INPUT_ELEMENT_DESC quadElem{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pdQuad = pd;
	pdQuad.InputLayout = { &quadElem, 1 };
	pdQuad.VS = { gameQuadVs->GetBufferPointer(), gameQuadVs->GetBufferSize() };
	pdQuad.PS = { gameQuadPs->GetBufferPointer(), gameQuadPs->GetBufferSize() };
	ComPtr<ID3D12PipelineState> psoQuad;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pdQuad, IID_PPV_ARGS(&psoQuad)), "H7-59 psoQuad");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pdArr = pd;
	pdArr.PS = { gameArrPs->GetBufferPointer(), gameArrPs->GetBufferSize() };
	ComPtr<ID3D12PipelineState> psoArr;
	H7CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pdArr, IID_PPV_ARGS(&psoArr)), "H7-59 psoArr");

	auto rt0 = CreateH7Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H7-59 rtvHeap");
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rt0.Get(), nullptr, rtvH);

	auto readRtPx = [&]() {
		auto rb = CreateH7ReadbackBuffer(ctx.wrappedDevice.Get(), 1024);
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b1{};
		b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1.Transition = { rt0.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b1);
		D3D12_TEXTURE_COPY_LOCATION src{ rt0.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		std::swap(b1.Transition.StateBefore, b1.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &b1);
		ctx.ExecuteAndWait();
		std::array<uint8_t, 4> px{};
		void *p = nullptr;
		D3D12_RANGE rng{ 0, 1024 };
		H7CheckHr(rb->Map(0, &rng, &p), "H7-59 map rb");
		std::memcpy(px.data(), p, 4);
		D3D12_RANGE empty{ 0, 0 };
		rb->Unmap(0, &empty);
		return px;
	};

	// --- Test 1: P1 (Typed/Structured/Raw Buffer SRV + Null Buffer SRV on graphics PS) + P4 (cache_on_iniparams + clear invalidation) ---
	{
		const float structData[2] = { 0.5f, 0.25f };
		{
			std::ofstream f(dir / L"struct_buf.bin", std::ios::binary | std::ios::trunc);
			f.write(reinterpret_cast<const char *>(structData), sizeof(structData));
		}
		const uint32_t rawWord = 0x000000C0u; // 192 -> 192/255
		{
			std::ofstream f(dir / L"raw_buf.bin", std::ios::binary | std::ios::trunc);
			f.write(reinterpret_cast<const char *>(reinterpret_cast<const uint8_t *>(&rawWord)), sizeof(rawWord));
		}
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $doclear = 0\n"
			<< "[ResourceTypedBuf]\ntype = RWBuffer\nformat = R32_UINT\narray = 4\n"
			<< "[ResourceStructBuf]\ntype = StructuredBuffer\nstride = 8\nfilename = struct_buf.bin\n"
			<< "[ResourceRawBuf]\ntype = ByteAddressBuffer\nstride = 4\nfilename = raw_buf.bin\n"
			<< "[CustomShaderFillTyped]\ncs = fill_typed_cs.hlsl\ncache_on_iniparams = auto\n"
			<< "cs-u0 = ResourceTypedBuf\ndispatch = 1, 1, 1\n"
			<< "[CustomShaderInlineBufSrv]\nscope = inline\nvs = fs_vs.hlsl\nps = buf_srv_ps.hlsl\ncull = none\n"
			<< "ps-t0 = ResourceTypedBuf\nps-t1 = ResourceStructBuf\nps-t2 = ResourceRawBuf\ndraw = 3, 0\n"
			<< "[ShaderOverrideP1P4]\nhash = " << std::hex << gamePsHash << std::dec << "\n"
			<< "handling = skip\n"
			<< "if $doclear == 1\n  clear = ResourceTypedBuf 0\nendif\n"
			<< "run = CustomShaderFillTyped\n"
			<< "run = CustomShaderInlineBufSrv\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-59 load P1+P4 ini");
		DX12HotPathState::Update();

		auto runP1P4 = [&](double x0Val, double doClearVal) {
			MigotoCommandVmUtils::SetGlobal(L"x0", x0Val);
			MigotoCommandVmUtils::SetGlobal(L"$doclear", doClearVal);
			const float zero[4] = { 0, 0, 0, 0 };
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtvH, zero, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->SetGraphicsRootSignature(rs.Get());
			ctx.list->SetPipelineState(psoSingle.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();
			return readRtPx();
		};

		const uint64_t hits0 = DX12GetIniParamsBakeCacheHitCount();
		const auto px1 = runP1P4(0.75, 0.0); // cold miss
		const uint64_t hits1 = DX12GetIniParamsBakeCacheHitCount();
		H7Require(hits1 == hits0, "H7-59 P4 cold compute dispatch misses bake cache");
		H7Require(px1[0] >= 189 && px1[0] <= 193 && px1[1] >= 126 && px1[1] <= 130 &&
			px1[2] >= 190 && px1[2] <= 194 && px1[3] == 255,
			"H7-59 P1 graphics PS read Typed Buffer<uint>, StructuredBuffer<float2>, ByteAddressBuffer, and unbound Buffer<float4>");

		const auto px2 = runP1P4(0.75, 0.0); // steady-state hit!
		const uint64_t hits2 = DX12GetIniParamsBakeCacheHitCount();
		H7Require(hits2 == hits1 + 1, "H7-59 P4 unchanged IniParams hits compute bake cache");
		H7Require(px2 == px1, "H7-59 P4 cached output buffer preserved identical pixels");

		const auto px3 = runP1P4(0.25, 0.0); // IniParams x0 changed -> miss!
		const uint64_t hits3 = DX12GetIniParamsBakeCacheHitCount();
		H7Require(hits3 == hits2, "H7-59 P4 changed IniParams invalidates compute bake cache");
		H7Require(px3[0] >= 62 && px3[0] <= 66, "H7-59 P4 recomputed R=64 after x0=0.25 change");

		const auto px4 = runP1P4(0.25, 1.0); // clear = ResourceTypedBuf bumps ContentGeneration -> miss & recompute!
		const uint64_t hits4 = DX12GetIniParamsBakeCacheHitCount();
		H7Require(hits4 == hits3, "H7-59 P4 clear = ResourceTypedBuf invalidates bake cache via ContentGeneration");
		H7Require(px4[0] >= 62 && px4[0] <= 66, "H7-59 P4 recomputed R=64 after clear invalidation");
	}

	// --- Test 2: P3 (`ib = ref ResourceCustomIb` + `vb0 = ref ResourceCustomVb` with zero resource aliases) ---
	{
		const float quadVerts[8] = { -1.f, -1.f, -1.f, 3.f, 3.f, -1.f, 0.f, 0.f };
		const uint16_t quadIdx[3] = { 0, 1, 2 };
		{
			std::ofstream fv(dir / L"quad_vb.bin", std::ios::binary | std::ios::trunc);
			fv.write(reinterpret_cast<const char *>(quadVerts), sizeof(quadVerts));
			std::ofstream fi(dir / L"quad_ib.bin", std::ios::binary | std::ios::trunc);
			fi.write(reinterpret_cast<const char *>(quadIdx), sizeof(quadIdx));
		}
		// Game binds degenerate zeroed VB/IB; Mod overrides with `vb0 = ref ResourceModVb` and `ib = ref ResourceModIb` without any aliases.
		const float zeroVerts[8] = {};
		const uint16_t zeroIdx[3] = { 0, 0, 0 };
		auto gameVb = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(zeroVerts), zeroVerts);
		auto gameIb = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(zeroIdx), zeroIdx);
		const D3D12_VERTEX_BUFFER_VIEW gVbv{ gameVb->GetGPUVirtualAddress(), sizeof(zeroVerts), 8 };
		const D3D12_INDEX_BUFFER_VIEW gIbv{ gameIb->GetGPUVirtualAddress(), sizeof(zeroIdx), DXGI_FORMAT_R16_UINT };

		std::ostringstream ini;
		ini << "[ResourceModVb]\ntype = Buffer\nstride = 8\nfilename = quad_vb.bin\n"
			<< "[ResourceModIb]\ntype = Buffer\nformat = DXGI_FORMAT_R16_UINT\nfilename = quad_ib.bin\n"
			<< "[ShaderOverrideP3RefIa]\nhash = " << std::hex << gameQuadPsHash << std::dec << "\n"
			<< "vb0 = ref ResourceModVb\n"
			<< "ib = ref ResourceModIb\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-59 load P3 ref IA ini");
		DX12HotPathState::Update();

		const float zero[4] = { 0, 0, 0, 0 };
		const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, zero, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(psoQuad.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &gVbv);
		ctx.list->IASetIndexBuffer(&gIbv);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
		const auto px = readRtPx();
		H7Require(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255,
			"H7-59 P3 stripped 'ref ' on ib = ref ResourceModIb and vb0 = ref ResourceModVb without aliases");
	}

	// --- Test 3: P5 (`Texture2DArray` Direct-Draw SRV replacement via reserved descriptor heap tail slots) ---
	{
		const bool prevReserve = DX12DirectDraw::reserveSlotsAtCreation.exchange(true);
		const uint64_t prevReqGates = DX12StageGates::requested.load(std::memory_order_relaxed);
		const uint64_t prevEffGates = DX12StageGates::effective.load(std::memory_order_relaxed);
		DX12DirectDraw::nextHeapReservation.store(DX12DirectDraw::MinimumReservation, std::memory_order_relaxed);
		Bunny::IniDocument directGates;
		H7Require(directGates.Parse(
			L"[DX12Gates]\n"
			L"descriptor_native_palette_views = 1\n"
			L"descriptor_logical = 0\n"
			L"descriptor_mirror = 0\n"
			L"mod_draw_srv_legacy = 0\n"
			L"mod_draw_srv_direct = 1\n"),
			"H7-59 parse NativePaletteViews + DirectDraw gates");
		DX12StageGates::Configure(directGates, false, true);

		WriteH7Rgba2SliceArrayDds(dir / L"mod_arr.dds", { 255, 0, 0, 255 }, { 0, 255, 0, 255 });

		std::ostringstream ini;
		ini << "[ResourceModArr]\nfilename = mod_arr.dds\n"
			<< "[TextureOverrideP5Dummy]\nhash = 11223344\nps-t0 = ResourceModArr\n"
			<< "[ShaderOverrideP5TexArray]\nhash = " << HexHash64(gameArrPsHash) << "\n"
			<< "checktextureoverride = ib\n"
			<< "ps-t0 = ResourceModArr\n";
		WriteH7TextFile(iniPath, ini.str());
		LoadH7Ini(iniPath, "H7-59 load P5 Texture2DArray ini");
		DX12ModRefreshRuntimeStateAfterReload();

		// Create a 2-slice game Texture2DArray where slice 1 is pure blue (0, 0, 255, 255).
		D3D12_RESOURCE_DESC arrDesc{};
		arrDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		arrDesc.Width = 1;
		arrDesc.Height = 1;
		arrDesc.DepthOrArraySize = 2;
		arrDesc.MipLevels = 1;
		arrDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		arrDesc.SampleDesc.Count = 1;
		D3D12_HEAP_PROPERTIES defHeap{};
		defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		ComPtr<ID3D12Resource> gameArrTex;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &arrDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&gameArrTex)), "H7-59 gameArrTex");
		uint8_t sliceUploadBytes[512]{};
		sliceUploadBytes[0] = 255; sliceUploadBytes[3] = 255; // slice 0 red
		sliceUploadBytes[256 + 2] = 255; sliceUploadBytes[256 + 3] = 255; // slice 1 blue
		auto arrUpload = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(sliceUploadBytes), sliceUploadBytes);
		ctx.Reset();
		for (UINT slice = 0; slice < 2; ++slice) {
			D3D12_TEXTURE_COPY_LOCATION dstLoc{ gameArrTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { slice } };
			D3D12_TEXTURE_COPY_LOCATION srcLoc{ arrUpload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
			srcLoc.PlacedFootprint.Offset = slice * 256u;
			srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256 };
			ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		}
		D3D12_RESOURCE_BARRIER toPsr{};
		toPsr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toPsr.Transition = { gameArrTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &toPsr);
		ctx.ExecuteAndWait();

		D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H7-59 direct-draw srvHeap");
		D3D12_SHADER_RESOURCE_VIEW_DESC arrSrv{};
		arrSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		arrSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		arrSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		arrSrv.Texture2DArray.MipLevels = 1;
		arrSrv.Texture2DArray.FirstArraySlice = 0;
		arrSrv.Texture2DArray.ArraySize = 2;
		ctx.wrappedDevice->CreateShaderResourceView(gameArrTex.Get(), &arrSrv, srvHeap->GetCPUDescriptorHandleForHeapStart());

		const UINT batchesBefore = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed);
		const float zero[4] = { 0, 0, 0, 0 };
		const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, zero, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ID3D12DescriptorHeap *heaps[1] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetPipelineState(psoArr.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();

		const UINT batchesAfter = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed);
		const auto px = readRtPx();
		DX12DirectDraw::reserveSlotsAtCreation.store(prevReserve);
		DX12StageGates::requested.store(prevReqGates, std::memory_order_relaxed);
		DX12StageGates::effective.store(prevEffGates, std::memory_order_relaxed);
		DX12ModRefreshRuntimeStateAfterReload();
		H7Require(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255,
			"H7-59 P5 Texture2DArray slice 1 replaced with green (0,255,0,255)");
		H7Require(batchesAfter > batchesBefore,
			"H7-59 P5 Texture2DArray took DX12DirectDrawSrv direct-draw fast path");
	}

	// --- Test 4: P2 + P1 + P4 (`[Present]` BuiltInCommandListUnbindAllRenderTargets + `set_viewport no_view_cache` + `ps-t28` Buffer SRV + `cache_on_iniparams`) ---
	if (factory) {
		WNDCLASSW wc{};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"H759PresentWindow";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H759", WS_OVERLAPPEDWINDOW,
			0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
		if (hwnd) {
			ComPtr<IDXGIFactory4> wf = factory;
			void *rawFactory = wf.Detach();
			H7Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &rawFactory), "H7-59 wrap factory");
			wf.Attach(static_cast<IDXGIFactory4 *>(rawFactory));

			DXGI_SWAP_CHAIN_DESC1 scDesc{};
			scDesc.Width = 4;
			scDesc.Height = 4;
			scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			scDesc.SampleDesc.Count = 1;
			scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			scDesc.BufferCount = 2;
			scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			ComPtr<IDXGISwapChain1> sc1;
			const HRESULT scHr = wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1);
			if (SUCCEEDED(scHr) && sc1) {
				ComPtr<IDXGISwapChain3> sc3;
				H7CheckHr(sc1.As(&sc3), "H7-59 QI IDXGISwapChain3");

				const uint32_t typedWord = 192u;
				{
					std::ofstream f(dir / L"present_typed.bin", std::ios::binary | std::ios::trunc);
					f.write(reinterpret_cast<const char *>(&typedWord), sizeof(typedWord));
				}
				WriteH7TextFile(iniPath,
					"namespace = H759\\OffscreenMod\n"
					"[ResourceOffscreenTex]\n"
					"type = Texture2D\n"
					"format = R8G8B8A8_UNORM\n"
					"width = 4\n"
					"height = 4\n"
					"bind_flags = render_target shader_resource\n"
					"[ResourcePresentBuf]\n"
					"type = Buffer\n"
					"format = R32_UINT\n"
					"filename = present_typed.bin\n"
					"[CustomShaderOffscreenBake]\n"
					"vs = fs_vs.hlsl\n"
					"ps = present_bake_ps.hlsl\n"
					"cull = none\n"
					"cache_on_iniparams = 88-88\n"
					"run = BuiltInCommandListUnbindAllRenderTargets\n"
					"o0 = set_viewport no_view_cache ResourceOffscreenTex\n"
					"ps-t28 = ResourcePresentBuf\n"
					"draw = 3, 0\n"
					"post run = BuiltInCommandListUnbindAllRenderTargets\n"
					"[CustomShaderBlitToBb]\n"
					"vs = fs_vs.hlsl\n"
					"ps = sample_tex0_ps.hlsl\n"
					"cull = none\n"
					"o0 = set_viewport no_view_cache bb\n"
					"ps-t0 = ResourceOffscreenTex\n"
					"draw = 3, 0\n"
					"[Present]\n"
					"post x88 = 0.5\n"
					"post run = CustomShaderOffscreenBake\n"
					"post run = CustomShaderBlitToBb\n");
				LoadH7Ini(iniPath, "H7-59 load Present P2+P1+P4 ini");
				DX12HotPathState::Update();

				auto presentRead = [&]() {
					H7CheckHr(sc3->Present(0, 0), "H7-59 Present");
					const UINT idx = sc3->GetCurrentBackBufferIndex();
					ComPtr<ID3D12Resource> bb;
					H7CheckHr(sc3->GetBuffer(idx, IID_PPV_ARGS(&bb)), "H7-59 GetBuffer");
					return ReadbackH7PixelRgba8(ctx, DX12WrapperRuntimeUtils::UnwrapResource(bb.Get()),
						D3D12_RESOURCE_STATE_PRESENT);
				};

				const uint64_t pHits0 = DX12GetIniParamsBakeCacheHitCount();
				const auto pPx1 = presentRead();
				const uint64_t pHits1 = DX12GetIniParamsBakeCacheHitCount();
				H7Require(pHits1 == pHits0, "H7-59 Present Frame 1 cold offscreen bake runs");
				H7Require(pPx1[0] >= 126 && pPx1[0] <= 130 && pPx1[1] >= 62 && pPx1[1] <= 66 &&
					pPx1[2] >= 190 && pPx1[2] <= 194 && pPx1[3] == 255,
					"H7-59 P2+P1 Present BuiltInCommandListUnbindAllRenderTargets + set_viewport no_view_cache + ps-t28 Buffer<uint>");

				const auto pPx2 = presentRead();
				const uint64_t pHits2 = DX12GetIniParamsBakeCacheHitCount();
				H7Require(pHits2 == pHits1 + 1, "H7-59 P4 Present Frame 2 hits cache_on_iniparams = 88-88");
				H7Require(pPx2 == pPx1, "H7-59 P4 Present Frame 2 blitted cached ResourceOffscreenTex cleanly");

				DX12RuntimeState::SetActiveSwapChain(nullptr);
			} else {
				H7Require(scHr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE,
					"H7-59 CreateSwapChainForHwnd only skipped if Session 0 lacks DWM");
			}
			sc1.Reset();
			DestroyWindow(hwnd);
		}
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
	}

	// --- Test 5: PR #31 review-fix regression guards (bake-cache ABA, malformed range tokens, NativeTex2DArray/NativeCbv, pending static SRV invalidation, MOD_KEYS_LOCK) ---
	{
		// 5a. Bake cache ABA protection: forgetting a resource invalidates cached bake entry and prevents same-address reuse hit.
		const UINT64 curGen = DX12ModGetReloadGenerationFast();
		const float params[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
		const std::vector<std::pair<uint16_t, uint16_t>> ranges = { { 0, 0 } };
		const void *fakeDev = ctx.wrappedDevice.Get();
		const void *fakeRes = rt0.Get();
		const std::vector<DX12BakeCacheResourceSlot> slots = {
			{ 0x1000u, true, fakeRes, 42u }
		};
		DX12CommitIniParamsBakeCache(fakeDev, curGen, L"CustomShaderAbaTest", 0x1234ull, ranges, params, 4, slots);
		H7Require(DX12MatchIniParamsBakeCache(fakeDev, curGen, L"CustomShaderAbaTest", 0x1234ull, ranges, params, 4, slots),
			"H7-59 5a committed bake cache matches before resource destruction");
		DX12ForgetResourceContentGeneration(fakeRes);
		H7Require(!DX12MatchIniParamsBakeCache(fakeDev, curGen, L"CustomShaderAbaTest", 0x1234ull, ranges, params, 4, slots),
			"H7-59 5a forgetting resource invalidates bake cache against ABA pointer reuse");

		// 5b. Malformed cache_on_iniparams range tokens ("-5", "10-") must be rejected cleanly.
		Bunny::IniDocument badRangeIni;
		H7Require(badRangeIni.Parse(
			L"[CustomShaderBadRange1]\ncs = fill_typed_cs.hlsl\ncache_on_iniparams = -5\n"
			L"[CustomShaderBadRange2]\ncs = fill_typed_cs.hlsl\ncache_on_iniparams = 10-\n"
			L"[CustomShaderGoodRange]\ncs = fill_typed_cs.hlsl\ncache_on_iniparams = 2-4, 88\n"),
			"H7-59 5b parse cache_on_iniparams INI");
		Bunny::CommandListMap badParsedLists;
		Bunny::MigotoCommandListParser::ParseSections(badRangeIni, &badParsedLists);
		Bunny::DX12CustomShaderElementSpec badSpec1{}, badSpec2{}, goodSpec{};
		H7Require(badParsedLists.contains(L"CustomShaderBadRange1") &&
			badParsedLists.contains(L"CustomShaderBadRange2") &&
			badParsedLists.contains(L"CustomShaderGoodRange"),
			"H7-59 5b parsed custom shader sections");
		Bunny::DX12CustomShaderElementParser::BuildSpec(badParsedLists.at(L"CustomShaderBadRange1"), &badSpec1);
		Bunny::DX12CustomShaderElementParser::BuildSpec(badParsedLists.at(L"CustomShaderBadRange2"), &badSpec2);
		Bunny::DX12CustomShaderElementParser::BuildSpec(badParsedLists.at(L"CustomShaderGoodRange"), &goodSpec);
		H7Require(!badSpec1.cacheOnIniParams && badSpec1.cacheIniParamRanges.empty(),
			"H7-59 5b '-5' rejected by cache_on_iniparams parser");
		H7Require(!badSpec2.cacheOnIniParams && badSpec2.cacheIniParamRanges.empty(),
			"H7-59 5b '10-' rejected by cache_on_iniparams parser");
		H7Require(goodSpec.cacheOnIniParams && goodSpec.cacheIniParamRanges.size() == 2 &&
			goodSpec.cacheIniParamRanges[0] == std::pair<uint16_t, uint16_t>{ 2, 4 } &&
			goodSpec.cacheIniParamRanges[1] == std::pair<uint16_t, uint16_t>{ 88, 88 },
			"H7-59 5b valid ranges '2-4, 88' parsed accurately");

		// 5c. NativePaletteViews: Texture2DArray mip clamping + FirstArraySlice>0 guard + NativeCbv lookup + pending static SRV overwrite/heap-destroy safety.
		const uint64_t prevReqGates = DX12StageGates::requested.load(std::memory_order_relaxed);
		const uint64_t prevEffGates = DX12StageGates::effective.load(std::memory_order_relaxed);
		Bunny::IniDocument npGates;
		H7Require(npGates.Parse(
			L"[DX12Gates]\n"
			L"descriptor_native_palette_views = 1\n"
			L"descriptor_logical = 0\n"
			L"descriptor_mirror = 0\n"),
			"H7-59 5c parse NativePaletteViews gates");
		DX12StageGates::Configure(npGates, false, false);

		D3D12_RESOURCE_DESC mipArrDesc{};
		mipArrDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		mipArrDesc.Width = 8;
		mipArrDesc.Height = 8;
		mipArrDesc.DepthOrArraySize = 3;
		mipArrDesc.MipLevels = 4;
		mipArrDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		mipArrDesc.SampleDesc.Count = 1;
		D3D12_HEAP_PROPERTIES defHp{ D3D12_HEAP_TYPE_DEFAULT };
		ComPtr<ID3D12Resource> mipArrTex;
		H7CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &mipArrDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&mipArrTex)), "H7-59 5c mipArrTex");

		const uint32_t cbData[64] = { 1, 2, 3, 4 };
		auto cbBuf = CreateH7UploadBuffer(ctx.wrappedDevice.Get(), sizeof(cbData), cbData);

		{
			D3D12_DESCRIPTOR_HEAP_DESC cpuHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			ComPtr<ID3D12DescriptorHeap> cpuHeap;
			H7CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&cpuHd, IID_PPV_ARGS(&cpuHeap)), "H7-59 5c cpuHeap");
			const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			const D3D12_CPU_DESCRIPTOR_HANDLE h0 = cpuHeap->GetCPUDescriptorHandleForHeapStart();
			const D3D12_CPU_DESCRIPTOR_HANDLE h1{ h0.ptr + inc };
			const D3D12_CPU_DESCRIPTOR_HANDLE h2{ h0.ptr + SIZE_T(2) * inc };

			// Slot 0: Texture2DArray with MostDetailedMip=2, MipLevels=UINT_MAX -> must clamp to 4-2 = 2!
			D3D12_SHADER_RESOURCE_VIEW_DESC srv0{};
			srv0.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srv0.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
			srv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv0.Texture2DArray.MostDetailedMip = 2;
			srv0.Texture2DArray.MipLevels = UINT_MAX;
			srv0.Texture2DArray.FirstArraySlice = 0;
			srv0.Texture2DArray.ArraySize = 3;
			ctx.wrappedDevice->CreateShaderResourceView(mipArrTex.Get(), &srv0, h0);
			DX12DescriptorSummary sum0{};
			H7Require(DX12FindNativeTexture2DSrv(h0.ptr, &sum0), "H7-59 5c find NativeTexture2DArray SRV");
			H7Require(sum0.viewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
				sum0.srvDesc.Texture2DArray.MostDetailedMip == 2 &&
				sum0.srvDesc.Texture2DArray.MipLevels == 2,
				"H7-59 5c Texture2DArray MipLevels=UINT_MAX clamped to remaining mips (resMips - mostDetailedMip)");

			// Slot 1: Texture2DArray with FirstArraySlice=1 -> must NOT report misleading FirstArraySlice=0.
			D3D12_SHADER_RESOURCE_VIEW_DESC srv1 = srv0;
			srv1.Texture2DArray.FirstArraySlice = 1;
			srv1.Texture2DArray.ArraySize = 1;
			ctx.wrappedDevice->CreateShaderResourceView(mipArrTex.Get(), &srv1, h1);
			DX12DescriptorSummary sum1{};
			H7Require(!DX12FindNativeTexture2DSrv(h1.ptr, &sum1),
				"H7-59 5c Texture2DArray FirstArraySlice>0 skipped instead of reporting wrong slice 0");

			// Slot 2: CBV recorded in NativePaletteViews and queryable via DX12FindNativeCbv.
			D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{ cbBuf->GetGPUVirtualAddress(), 256 };
			ctx.wrappedDevice->CreateConstantBufferView(&cbvDesc, h2);
			DX12DescriptorSummary sum2{};
			H7Require(DX12FindNativeCbv(h2.ptr, &sum2) && sum2.kind == DescriptorKind::CBV &&
				sum2.gpuVirtualAddress == cbvDesc.BufferLocation && sum2.cbvSize == 256,
				"H7-59 5c NativeCbv lookup returns exact BufferLocation and SizeInBytes");

			// Overwriting slot 0 with a CBV must clear any pending static SRV entry and return CBV cleanly.
			ctx.wrappedDevice->CreateConstantBufferView(&cbvDesc, h0);
			DX12DescriptorSummary sum0After{};
			H7Require(!DX12FindNativeTexture2DSrv(h0.ptr, &sum0After) && DX12FindNativeCbv(h0.ptr, &sum0After),
				"H7-59 5c CBV overwrite clears NativeTexture2DSrv and stores NativeCbv");
			// Destroy cpuHeap and trigger DX12NotifyStaticTextureHashReady -> must be safe (no UAF/crash).
			cpuHeap.Reset();
			DX12NotifyStaticTextureHashReady(DX12WrapperRuntimeUtils::UnwrapResource(mipArrTex.Get()), 0x11223344u);
		}

		// 5d. MOD_KEYS_LOCK live toggle via DX12StageGates::SetModKeysEnabled.
		const bool locked = !DX12StageGates::SetModKeysEnabled(false);
		H7Require(locked && !DX12StageGates::Enabled(DX12StageGates::Gate::ModKeys),
			"H7-59 5d SetModKeysEnabled(false) disables ModKeys gate");
		const bool unlocked = DX12StageGates::SetModKeysEnabled(true);
		H7Require(unlocked && DX12StageGates::Enabled(DX12StageGates::Gate::ModKeys),
			"H7-59 5d SetModKeysEnabled(true) restores ModKeys gate");

		DX12StageGates::requested.store(prevReqGates, std::memory_order_relaxed);
		DX12StageGates::effective.store(prevEffGates, std::memory_order_relaxed);
	}

	ctx.DumpDebugMessages();
	H7Require(ctx.debugErrorCount == 0, "H7-59 WARP P1-P5 test had 0 D3D12 Debug Layer errors");

	ReloadEmptyH7Ini(dir);
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h7-59-native-primitives-p1-to-p5\n");
}

} // namespace

bool RunDx12ParityH7AuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	if (argc == 2 && std::strcmp(argv[1], "--h7-01-compiled-abort") == 0) {
		TestH701CompiledAbortParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-02-compiled-unless-null") == 0) {
		TestH702CompiledUnlessNullParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-21-resource-data") == 0) {
		TestH721ResourceDataPrecedenceParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-22-depth-srv-first") == 0) {
		TestH722DepthSrvFirstParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-23-cube-copydesc-uavinit") == 0) {
		TestH723CubeCopyDescAndLargeUavInitParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-03-standalone-dispatchindirect") == 0) {
		TestH703StandaloneDispatchIndirectParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-24-pool-bindflags-hazards") == 0) {
		TestH724NonLazyPoolAndHazardParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-16-clear-sections-parity") == 0) {
		TestH716ClearSectionsParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-28-dhash-cache-reload") == 0) {
		TestH728DHashGpuCacheAndReloadParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-29-region-hash-reload-modbuf") == 0) {
		TestH729RegionHashReloadAndModBuffersParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-19-vlr-uav-scoping") == 0) {
		TestH719ScopedVlrUavExpansionParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-56-mcp-texture-dhash-multislot") == 0) {
		TestH756McpTextureDHashMultiSlotParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-51-profiling-plain-export") == 0) {
		TestH751ProfilingPlainExportParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-58-mcp-shaders-and-live-arm") == 0) {
		TestH758McpShadersAndLiveArmParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-57-mcp-trace-shader-and-chain") == 0) {
		TestH757McpTraceShaderAndChainParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-50-top-commandlists-all-executors") == 0) {
		TestH750TopCommandListsAllExecutorsParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-49-mod-ops-live-counters") == 0) {
		TestH749ModOpsLiveCountersParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-52-overlay-cjk-and-notices") == 0) {
		TestH752OverlayCjkAndNoticesParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-53-analyse-options-outside-draw-and-post") == 0) {
		TestH753AnalyseOptionsOutsideDrawAndPostParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-54-fa-clear-rt-and-dump-indirect") == 0) {
		TestH754FaClearRtAndDumpIndirectParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-55-hunting-parity-details") == 0) {
		TestH755HuntingParityDetails(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-04-direct-slot-to-ia") == 0) {
		TestH704DirectSlotToIaParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-05-gfx-tex-to-compute-srv") == 0) {
		TestH705GraphicsTextureToComputeSrvParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-06-graphics-pixel-uav") == 0) {
		TestH706GraphicsPixelUavParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-07-top-level-this-parity") == 0) {
		TestH707TopLevelThisParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-08-unbound-source-null-clear") == 0) {
		TestH708UnboundSourceNullClearParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-09-namespaced-store") == 0) {
		TestH709NamespacedStoreParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-10-clear-buffer-slots") == 0) {
		TestH710ClearBufferSlotsParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-11-checktextureoverride-special-targets") == 0) {
		TestH711CheckTextureOverrideSpecialTargetsParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-12-dump-options-and-pool-selectslot") == 0) {
		TestH712DumpOptionsAndPoolSelectSlotParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-13-local-semantics-and-lastframe") == 0) {
		TestH713LocalSemanticsAndLastframeParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-14-key-preset-fixes") == 0) {
		TestH714KeyPresetFixesParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-15-compute-overrides-and-customshader") == 0) {
		TestH715ComputeOverridesAndCustomShaderParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-17-expression-property-edge-parity") == 0) {
		TestH717ExpressionPropertyEdgeParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-18-fuzzy-buffer-ia-and-matchcs") == 0) {
		TestH718FuzzyBufferIaAndMatchCsParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-20-deny-cpu-read-expand-region-f10-and-1d3d") == 0) {
		TestH720DenyCpuReadExpandRegionParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-25-pool-checktextureoverride") == 0) {
		TestH725PoolCheckTextureOverrideParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-26-uav-bytes-and-tiebreaker") == 0) {
		TestH726UavBytesAndTieBreakerParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-27-output-so-checktextureoverride") == 0) {
		TestH727OutputSoCheckTextureOverrideParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-30-match-textures-tie-and-pool-options") == 0) {
		TestH730MatchTexturesTieAndPoolOptionsParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-31-hash-and-tracking-fixes") == 0) {
		TestH731HashAndTrackingFixesParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-32-customshader-state-merge") == 0) {
		TestH732CustomShaderStateMergeParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-33-standalone-inputlayout-and-depth-only") == 0) {
		TestH733StandaloneInputLayoutAndDepthOnlyParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-34-present-cbv-mrt-and-capacity") == 0) {
		TestH734PresentCbvMrtAndCapacityParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-35-generalized-customshader-and-mixed-compute") == 0) {
		TestH735GeneralizedCustomShaderAndMixedComputeParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-36-inline-custom-draw-parity") == 0) {
		TestH736InlineCustomDrawParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-37-dxil-insert-declarations-binding") == 0) {
		TestH737DxilInsertDeclarationsBindingParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-38-dxil-inline-sese-shaderregex") == 0) {
		RunParityH7_38_DxilInlineSeseShaderRegex(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-38-shaderoverride-regex-exports-iniparams-paths") == 0) {
		TestH738ShaderOverrideRegexExportsIniParamsPathsParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-39-dump-usage-continuous-recording") == 0) {
		TestH739DumpUsageContinuousRecordingParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-40-rasterizer-disable-scissor-restore-guard") == 0) {
		TestH740RasterizerDisableScissorRestoreGuardParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-41-execute-indirect-this-and-reflection") == 0) {
		TestH741ExecuteIndirectThisAndReflectionFidelityParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-42-present-pre-key-preset-order") == 0) {
		TestH742PresentPreKeyPresetOrderParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-43-get-resolution-from-parity") == 0) {
		TestH743GetResolutionFromParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-44-loader-process-gate-parity") == 0) {
		TestH744LoaderProcessGateParity();
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-45-load-library-redirect-parity") == 0) {
		TestH745LoadLibraryRedirectParity();
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-46-ini-parser-and-include-parity") == 0) {
		TestH746IniParserAndIncludeParity();
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-47-system-device-lifecycle-parity") == 0) {
		TestH747SystemDeviceLifecycleParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-48-debug-locks-and-hooks-log-parity") == 0) {
		TestH748DebugLocksAndHooksLogParity();
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h7-59-native-primitives-p1-to-p5") == 0) {
		TestH759NativePrimitivesP1ToP5Parity(factory, device);
		return true;
	}
	return false;
}

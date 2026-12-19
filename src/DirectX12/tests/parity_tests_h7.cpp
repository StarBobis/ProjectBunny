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
	return false;
}

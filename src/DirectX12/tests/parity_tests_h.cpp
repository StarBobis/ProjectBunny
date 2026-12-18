#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "Presentation/DX12DeviceWindowHooks.h"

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

void HRequire(bool ok, const char *message)
{
	if (!ok) {
		std::fprintf(stderr, "FAIL parity-h: %s\n", message ? message : "(null)");
		throw std::runtime_error(message ? message : "parity-h assertion failed");
	}
}

void HCheckHr(HRESULT hr, const char *message)
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "FAIL parity-h hr=0x%08lx: %s\n",
			static_cast<unsigned long>(hr), message ? message : "(null)");
		throw std::runtime_error(message ? message : "HRESULT failure");
	}
}

class HGpuContext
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

	explicit HGpuContext(ID3D12Device *device)
		: nativeDevice(device)
	{
		ComPtr<ID3D12Device> raw = device;
		void *ptr = raw.Detach();
		HRequire(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap D3D12 device");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		HCheckHr(wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "create direct queue");
		HCheckHr(wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
			"create command allocator");
		HCheckHr(wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(&list)), "create command list");
		HCheckHr(list->Close(), "close initial command list");
		HCheckHr(wrappedDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		HRequire(fenceEvent != nullptr, "create fence event");
	}

	~HGpuContext()
	{
		if (fenceEvent)
			CloseHandle(fenceEvent);
	}

	void Reset()
	{
		HCheckHr(allocator->Reset(), "reset allocator");
		HCheckHr(list->Reset(allocator.Get(), nullptr), "reset command list");
	}

	void ExecuteAndWait()
	{
		HCheckHr(list->Close(), "close command list");
		ID3D12CommandList *lists[] = { list.Get() };
		queue->ExecuteCommandLists(1, lists);
		++fenceValue;
		HCheckHr(queue->Signal(fence.Get(), fenceValue), "signal fence");
		if (fence->GetCompletedValue() < fenceValue) {
			HCheckHr(fence->SetEventOnCompletion(fenceValue, fenceEvent), "set fence event");
			HRequire(WaitForSingleObject(fenceEvent, 15000) == WAIT_OBJECT_0, "wait for fence");
		}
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

ComPtr<ID3D12Resource> CreateHUploadBuffer(ID3D12Device *dev, UINT64 size, const void *data = nullptr)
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
	HCheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buf)), "create upload buffer");
	if (data) {
		void *mapped = nullptr;
		HCheckHr(buf->Map(0, nullptr, &mapped), "map upload buffer");
		std::memcpy(mapped, data, static_cast<size_t>(size));
		buf->Unmap(0, nullptr);
	}
	return buf;
}

ComPtr<ID3D12Resource> CreateHDefaultBuffer(ID3D12Device *dev, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rd.Width = size;
	rd.Height = 1;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	rd.Flags = flags;
	ComPtr<ID3D12Resource> buf;
	HCheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&buf)),
		"create default buffer");
	return buf;
}

ComPtr<ID3D12Resource> CreateHTexture2D(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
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
	HCheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&tex)),
		"create texture2d");
	return tex;
}

void UploadHTexture2DRgba8(HGpuContext &ctx, ID3D12Resource *dst, UINT w, UINT h,
	const std::vector<uint8_t> &rgba, D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
	const auto desc = dst->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	UINT numRows = 0;
	UINT64 rowSize = 0, totalBytes = 0;
	ctx.wrappedDevice->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &numRows, &rowSize, &totalBytes);
	auto upload = CreateHUploadBuffer(ctx.wrappedDevice.Get(), totalBytes);
	void *mapped = nullptr;
	HCheckHr(upload->Map(0, nullptr, &mapped), "map tex upload");
	for (UINT y = 0; y < h; ++y) {
		std::memcpy(static_cast<uint8_t *>(mapped) + fp.Offset + y * fp.Footprint.RowPitch,
			rgba.data() + y * w * 4, w * 4);
	}
	upload->Unmap(0, nullptr);

	ctx.Reset();
	if (beforeState != D3D12_RESOURCE_STATE_COPY_DEST) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = dst;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = beforeState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
		ctx.list->ResourceBarrier(1, &b);
	}
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = upload.Get();
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	srcLoc.PlacedFootprint = fp;
	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = dst;
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dstLoc.SubresourceIndex = 0;
	ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
	if (afterState != D3D12_RESOURCE_STATE_COPY_DEST) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = dst;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		b.Transition.StateAfter = afterState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();
}

ComPtr<ID3DBlob> CompileHShader(const char *src, const char *entry, const char *target)
{
	ComPtr<ID3DBlob> code, err;
	const HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &err);
	if (FAILED(hr)) {
		if (err)
			std::fprintf(stderr, "HLSL error: %.*s\n", static_cast<int>(err->GetBufferSize()),
				static_cast<const char *>(err->GetBufferPointer()));
		HCheckHr(hr, "compile HLSL");
	}
	return code;
}

bool WriteHTempTextFile(const std::filesystem::path &path, const std::string &content)
{
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	if (!out)
		return false;
	out.write(content.data(), static_cast<std::streamsize>(content.size()));
	return out.good();
}

void TestH1ExpressionsParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	HGpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"projectbunny-h1-parity-" + std::to_wstring(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / L"d3dx.ini";

	auto reloadIni = [&](const std::string &text) {
		HRequire(WriteHTempTextFile(iniPath, text), "write H1 INI");
		HRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load H1 INI");
		DX12ModRefreshRuntimeStateAfterReload();
	};

	// Compile simple graphics VS+PS and compute CS for real DrawInstanced / Dispatch triggers.
	const char *vsSrc =
		"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[vid % 3], 0, 1);\n"
		"}\n";
	const char *psSrc =
		"Texture2D<float4> gTex0 : register(t0);\n"
		"Texture2D<float4> gTex1 : register(t1);\n"
		"cbuffer gCb0 : register(b0) { float4 gVals[4]; };\n"
		"float4 main(float4 pos : SV_Position) : SV_Target {\n"
		"  return gTex0.Load(int3(0,0,0)) + gTex1.Load(int3(0,0,0)) * 0.0 + gVals[0] * 0.0;\n"
		"}\n";
	const char *csSrc =
		"RWByteAddressBuffer gOut0 : register(u0);\n"
		"cbuffer gCb0 : register(b0) { float4 gC0[4]; };\n"
		"[numthreads(1,1,1)]\n"
		"void main() { gOut0.Store(0, asuint(gC0[0].x)); }\n";
	auto vsBlob = CompileHShader(vsSrc, "main", "vs_5_0");
	auto psBlob = CompileHShader(psSrc, "main", "ps_5_0");
	auto csBlob = CompileHShader(csSrc, "main", "cs_5_0");

	const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
	const uint64_t csHash = DX12ModHashShaderBytecode(csBlob->GetBufferPointer(), csBlob->GetBufferSize());
	auto hex16 = [](uint64_t h) {
		std::ostringstream oss;
		oss << std::hex << std::setw(16) << std::setfill('0') << h;
		return oss.str();
	};
	auto hex8 = [](uint32_t h) {
		std::ostringstream oss;
		oss << std::hex << std::setw(8) << std::setfill('0') << h;
		return oss.str();
	};

	// Root signature for graphics: [0] SRV table t0..t1, [1] CBV root b0
	D3D12_DESCRIPTOR_RANGE gfxSrvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
	D3D12_ROOT_PARAMETER gfxParams[2]{};
	gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[0].DescriptorTable = { 1, &gfxSrvRange };
	gfxParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	gfxParams[1].Descriptor = { 0, 0 };
	gfxParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 2, gfxParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	HCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)),
		"create gfx RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = gfxRs.Get();
	psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	psoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> gfxPso;
	HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&gfxPso)), "create gfx PSO");

	// Root signature for compute: [0] UAV table u0, [1] CBV root b0
	D3D12_DESCRIPTOR_RANGE csUavRange{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER csParams[2]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[0].DescriptorTable = { 1, &csUavRange };
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	csParams[1].Descriptor = { 0, 0 };
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 2, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	rsBlob.Reset();
	HCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)),
		"create cs RS");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
	csPsoDesc.pRootSignature = csRs.Get();
	csPsoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso;
	HCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "create cs PSO");

	// Warm texture hash and RTV tracking hooks before uploading tex0 so CopyTextureRegion records its content hash.
	reloadIni("[Hunting]\nhunting = 1\n[TextureOverrideWarm]\nhash = 12345678\nfilter_index = 2\n[ClearRenderTargetView]\n");

	// Create real GPU textures, RTVs, DSV, VB, IB, CB, UAV, and a real SwapChain for bb/r_bb/f_bb!
	auto rtA = CreateHTexture2D(ctx.wrappedDevice.Get(), 192, 128, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto rtB = CreateHTexture2D(ctx.wrappedDevice.Get(), 320, 240, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto tex0 = CreateHTexture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	auto tex1 = CreateHTexture2D(ctx.wrappedDevice.Get(), 32, 24, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

	std::vector<uint8_t> gradPx(16 * 16 * 4, 0);
	for (UINT y = 0; y < 16; ++y) {
		for (UINT x = 0; x < 16; ++x) {
			const uint8_t v = static_cast<uint8_t>((x * 16) + (y * 2));
			gradPx[(y * 16 + x) * 4 + 0] = v;
			gradPx[(y * 16 + x) * 4 + 1] = v;
			gradPx[(y * 16 + x) * 4 + 2] = v;
			gradPx[(y * 16 + x) * 4 + 3] = 255;
		}
	}
	ID3D12Resource *rawTex0 = DX12WrapperRuntimeUtils::UnwrapResource(tex0.Get());
	DX12MarkTextureHashWanted(rawTex0);
	UploadHTexture2DRgba8(ctx, tex0.Get(), 16, 16, gradPx, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	DX12ReadbackPublishReady();
	std::vector<uint8_t> solidPx(32 * 24 * 4, 180);
	UploadHTexture2DRgba8(ctx, tex1.Get(), 32, 24, solidPx, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

	// Compute real GPU dHash of tex0 so FilterGrad matches with distance 0!
	uint64_t tex0Dhash = 0;
	HRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), tex0.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, true, &tex0Dhash) && tex0Dhash != 0,
		"H1 compute real GPU dHash of tex0");

	// Create RTV heap, SRV/UAV heap before building INI so we can read the live RTV hunt hash.
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
	const UINT rtvStep = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const auto rtvA = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvB{ rtvA.ptr + rtvStep };
	ctx.wrappedDevice->CreateRenderTargetView(rtA.Get(), nullptr, rtvA);
	ctx.wrappedDevice->CreateRenderTargetView(rtB.Get(), nullptr, rtvB);

	// Compute exact Texture2D hash of rtA and tex0 for TextureOverride matching.
	uint32_t tex0Hash = 0;
	HRequire(DX12TryGetTextureHash(rawTex0, &tex0Hash) && tex0Hash != 0,
		"H1 tex0 content hash tracked");
	DX12DescriptorSummary rtAView{};
	HRequire(DX12FindDescriptorSummaryByCpuHandle(rtvA.ptr, &rtAView) && rtAView.hasResourceDesc,
		"H1 resolve live RTV A descriptor summary");
	uint32_t rtAHash = rtAView.huntHash;
	if (!rtAHash)
		rtAHash = DX12TextureHashUtils::DescriptorHuntHash(device, rtAView);
	if (!rtAHash)
		rtAHash = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(rtAView.resourceDesc, 0);
	HRequire(rtAHash != 0, "H1 resolve exact RTV A hash");

	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create SRV/UAV heap");
	const UINT cbvStep = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const auto srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu1{ srvCpu0.ptr + cbvStep };
	const D3D12_CPU_DESCRIPTOR_HANDLE uavCpu0{ srvCpu0.ptr + 2 * cbvStep };
	const auto srvGpu0 = srvHeap->GetGPUDescriptorHandleForHeapStart();
	const D3D12_GPU_DESCRIPTOR_HANDLE uavGpu0{ srvGpu0.ptr + 2 * cbvStep };

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(tex0.Get(), &srvDesc, srvCpu0);
	ctx.wrappedDevice->CreateShaderResourceView(tex1.Get(), &srvDesc, srvCpu1);

	auto uavBuf = CreateHDefaultBuffer(ctx.wrappedDevice.Get(), 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = 64;
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	ctx.wrappedDevice->CreateUnorderedAccessView(uavBuf.Get(), nullptr, &uavDesc, uavCpu0);

	// Create VB, IB, CB with known float payloads for ->Region(off,len)->HashRegion/SpatialHash & ->offset.
	std::array<float, 64> cbFloats{};
	for (size_t i = 0; i < cbFloats.size(); ++i)
		cbFloats[i] = static_cast<float>(i + 1) * 1.25f;
	auto cbBuf = CreateHUploadBuffer(ctx.wrappedDevice.Get(), 512, cbFloats.data());
	std::array<float, 16> vbFloats{};
	for (size_t i = 0; i < vbFloats.size(); ++i)
		vbFloats[i] = static_cast<float>(i + 10) * 0.5f;
	auto vbBuf = CreateHUploadBuffer(ctx.wrappedDevice.Get(), 64, vbFloats.data());
	const std::array<uint16_t, 6> ibData{ 0, 1, 2, 0, 1, 2 };
	auto ibBuf = CreateHUploadBuffer(ctx.wrappedDevice.Get(), 64, ibData.data());

	// Write a raw binary file for [ResourceRawBuf] (64 bytes = 16 floats).
	const auto rawBufPath = dir / L"rawbuf.bin";
	{
		std::ofstream bf(rawBufPath, std::ios::binary | std::ios::trunc);
		bf.write(reinterpret_cast<const char *>(vbFloats.data()), sizeof(vbFloats));
	}

	// Build comprehensive INI covering ALL H1 features!
	std::ostringstream ini;
	ini << "[Rendering]\n"
		<< "cache_resource_data = vertex_buffer index_buffer constant_buffer\n"
		<< "[Constants]\n"
		<< "global $rt_w_none = -99\n"
		<< "global $rt_h_none = -99\n"
		<< "global $rt_w_a = -99\n"
		<< "global $rt_h_a = -99\n"
		<< "global $rt_w_b = -99\n"
		<< "global $rt_h_b = -99\n"
		<< "global $rt_w_ovr = -99\n"
		<< "global $rt_h_ovr = -99\n"
		<< "global $rt_w_cs = -99\n"
		<< "global $rt_h_cs = -99\n"
		<< "global $cur_show = -99\n"
		<< "global $cur_vis = -99\n"
		<< "global $pool_all_0 = -99\n"
		<< "global $pool_all_3 = -99\n"
		<< "global $pool_clr_1 = -99\n"
		<< "global $pool_clr_2 = -99\n"
		<< "global $pool_clr_all_0 = -99\n"
		<< "global $pool_rewrite_2 = -99\n"
		<< "global $dyn_t0_w = -99\n"
		<< "global $dyn_t1_w = -99\n"
		<< "global $dyn_oob = -99\n"
		<< "global $dyn_vb_stride = -99\n"
		<< "global $dyn_o0_w = -99\n"
		<< "global $dyn_cb_sz = -99\n"
		<< "global $dyn_cb_fmt = -99\n"
		<< "global $dyn_cb_w = -99\n"
		<< "global $dyn_cb_stride = -99\n"
		<< "global $off_tex_srv = -99\n"
		<< "global $off_uav_buf = -99\n"
		<< "global $off_res_buf = -99\n"
		<< "global $off_res_tex_unalloc = -99\n"
		<< "global $off_res_tex = -99\n"
		<< "global $idx_plain_hash = -99\n"
		<< "global $idx_plain_mem = -99\n"
		<< "global $idx_pool_alias = -99\n"
		<< "global $idx_slot_hash = -99\n"
		<< "global $idx_null_hash = -99\n"
		<< "global $lf_plain = -99\n"
		<< "global $lf_slot = -99\n"
		<< "global $flt_o0 = -99\n"
		<< "global $flt_o0_cand = -99\n"
		<< "global $flt_o1_unbound = -99\n"
		<< "global $flt_o1_cand = -99\n"
		<< "global $flt_dyn_t0 = -99\n"
		<< "global $flt_dyn_t0_cand = -99\n"
		<< "global $flt_u0 = -99\n"
		<< "global $this_srv_w = -99\n"
		<< "global $this_srv_h = -99\n"
		<< "global $this_srv_id = -99\n"
		<< "global $this_srv_dhash = -99\n"
		<< "global $this_srv_flt = -99\n"
		<< "global $this_rt_w = -99\n"
		<< "global $this_rt_h = -99\n"
		<< "global $this_clear_w = -99\n"
		<< "global $this_clear_h = -99\n"
		<< "global $this_clear_flt = -99\n"
		<< "global $ini_w = -99\n"
		<< "global $ini_h = -99\n"
		<< "global $ini_fmt = -99\n"
		<< "global $ini_id = -99\n"
		<< "global $cur_mask_w = -99\n"
		<< "global $cur_mask_id = -99\n"
		<< "global $reg_h_direct = -99\n"
		<< "global $reg_h_prefix = -99\n"
		<< "global $reg_h_clamp_direct = -99\n"
		<< "global $reg_h_clamp_prefix = -99\n"
		<< "global $reg_h_oob = -99\n"
		<< "global $reg_s_direct = -99\n"
		<< "global $reg_s_prefix = -99\n"
		<< "global $ham_slot_arg = -99\n"
		<< "global $stage_mode = 0\n"
		<< "global $slot_idx = 0\n"
		<< "global $key_ran = 0\n"
		<< "global $key_res_sz = -99\n"
		<< "global $key_res_idx = -99\n"
		<< "global $key_ini_w = -99\n"
		<< "global $pres_res_sz = -99\n"
		<< "global $pres_res_idx = -99\n"
		<< "global $pres_ini_w = -99\n"
		<< "global $pres_reg_h = -99\n"
		<< "global $pres_bb_w = -99\n"
		<< "global $pres_bb_h = -99\n"
		<< "global $pres_rbb_w = -99\n"
		<< "global $pres_bb_id = -99\n"
		<< "\n"
		<< "[PoolVars]\n"
		<< "pool_size = 4\n"
		<< "\n"
		<< "[PoolGen]\n"
		<< "pool_size = 4\n"
		<< "type = Buffer\n"
		<< "stride = 4\n"
		<< "array = 16\n"
		<< "\n"
		<< "[ResourceRawBuf]\n"
		<< "type = Buffer\n"
		<< "stride = 4\n"
		<< "filename = rawbuf.bin\n"
		<< "\n"
		<< "[ResourceCustomRt]\n"
		<< "type = Texture2D\n"
		<< "format = R8G8B8A8_UNORM\n"
		<< "width = 64\n"
		<< "height = 48\n"
		<< "bind_flags = render_target shader_resource\n"
		<< "\n"
		<< "[ResourceEmpty]\n"
		<< "\n"
		<< "[ResourceAlias]\n"
		<< "\n"
		<< "[FilterGrad]\n"
		<< "match_dhash = " << hex16(tex0Dhash) << "\n"
		<< "\n"
		<< "[TextureOverrideTex0]\n"
		<< "hash = " << hex8(tex0Hash) << "\n"
		<< "filter_index = 77\n"
		<< "$this_srv_w = this->width\n"
		<< "$this_srv_h = this->height\n"
		<< "$this_srv_id = @this\n"
		<< "$this_srv_dhash = this->HammingDistance(FilterGrad)\n"
		<< "$this_srv_flt = this\n"
		<< "\n"
		<< "[TextureOverrideRtA]\n"
		<< "hash = " << hex8(rtAHash) << "\n"
		<< "filter_index = 88\n"
		<< "$this_rt_w = this->width\n"
		<< "$this_rt_h = this->height\n"
		<< "\n"
		<< "[ClearRenderTargetView]\n"
		<< "$this_clear_w = this->width\n"
		<< "$this_clear_h = this->height\n"
		<< "$this_clear_flt = this\n"
		<< "\n"
		<< "[ShaderOverrideGfx]\n"
		<< "hash = " << hex16(psHash) << "\n"
		<< "if $stage_mode == 0\n"
		<< "  $rt_w_none = rt_width\n"
		<< "  $rt_h_none = rt_height\n"
		<< "elif $stage_mode == 1\n"
		<< "  $rt_w_a = rt_width\n"
		<< "  $rt_h_a = rt_height\n"
		<< "  $cur_show = cursor_showing\n"
		<< "  $cur_vis = cursor_visible\n"
		<< "  $PoolVars[*] = 42\n"
		<< "  $pool_all_0 = $PoolVars[0]\n"
		<< "  $pool_all_3 = $PoolVars[3]\n"
		<< "  $PoolVars[1] = null\n"
		<< "  $pool_clr_1 = $PoolVars[1]\n"
		<< "  $pool_clr_2 = $PoolVars[2]\n"
		<< "  $PoolVars[*] = null\n"
		<< "  $pool_clr_all_0 = $PoolVars[0]\n"
		<< "  $PoolVars[2] = 99\n"
		<< "  $pool_rewrite_2 = $PoolVars[2]\n"
		<< "  $slot_idx = 0\n"
		<< "  $dyn_t0_w = ps-t[$slot_idx]->width\n"
		<< "  $flt_dyn_t0 = ps-t[$slot_idx]\n"
		<< "  $flt_dyn_t0_cand = ps-t[$slot_idx]->tocandidate\n"
		<< "  $slot_idx = 1\n"
		<< "  $dyn_t1_w = ps-t[$slot_idx]->width\n"
		<< "  $slot_idx = 999\n"
		<< "  $dyn_oob = ps-t[$slot_idx]->width\n"
		<< "  $slot_idx = 0\n"
		<< "  $dyn_vb_stride = vb[$slot_idx]->stride\n"
		<< "  $dyn_o0_w = o[$slot_idx]->width\n"
		<< "  $dyn_cb_sz = ps-cb[$slot_idx]->size\n"
		<< "  $dyn_cb_fmt = ps-cb[$slot_idx]->format\n"
		<< "  $dyn_cb_w = ps-cb[$slot_idx]->width\n"
		<< "  $dyn_cb_stride = ps-cb[$slot_idx]->stride\n"
		<< "  $off_tex_srv = ps-t0->offset\n"
		<< "  $off_res_buf = ResourceRawBuf->offset\n"
		<< "  $off_res_tex_unalloc = ResourceEmpty->offset\n"
		<< "  $idx_plain_hash = #ResourceRawBuf\n"
		<< "  $idx_plain_mem = ResourceRawBuf->index\n"
		<< "  ResourceAlias = ref PoolGen[2]\n"
		<< "  $idx_pool_alias = #ResourceAlias\n"
		<< "  $idx_slot_hash = #ps-t0\n"
		<< "  $idx_null_hash = #null\n"
		<< "  $lf_plain = ResourceRawBuf->lastframe\n"
		<< "  $lf_slot = ps-t0->lastframe\n"
		<< "  $flt_o0 = o0\n"
		<< "  $flt_o0_cand = o0->tocandidate\n"
		<< "  $flt_o1_unbound = o1\n"
		<< "  $flt_o1_cand = o1->tocandidate\n"
		<< "  checktextureoverride = ps-t0\n"
		<< "  checktextureoverride = o0\n"
		<< "  $ini_w = iniparams->width\n"
		<< "  $ini_h = iniparams->height\n"
		<< "  $ini_fmt = iniparams->format\n"
		<< "  $ini_id = @iniparams\n"
		<< "  $cur_mask_w = cursor_mask->width\n"
		<< "  $cur_mask_id = @cursor_mask\n"
		<< "  $reg_h_direct = ResourceRawBuf->HashRegion(16, 16)\n"
		<< "  $reg_h_prefix = ResourceRawBuf->Region(16, 32)->HashRegion(0, 16)\n"
		<< "  $reg_h_clamp_direct = ResourceRawBuf->HashRegion(16, 12)\n"
		<< "  $reg_h_clamp_prefix = ResourceRawBuf->Region(16, 12)->HashRegion(0, 32)\n"
		<< "  $reg_h_oob = ResourceRawBuf->Region(1000, 16)->HashRegion(0, 4)\n"
		<< "  $reg_s_direct = ResourceRawBuf->SpatialHash(4, 5, 6, 1.0)\n"
		<< "  $reg_s_prefix = ResourceRawBuf->Region(16, 16)->SpatialHash(0, 1, 2, 1.0)\n"
		<< "  $ham_slot_arg = ps-t0->HammingDistance(ps-t1)\n"
		<< "  o0 = ResourceCustomRt\n"
		<< "  $rt_w_ovr = rt_width\n"
		<< "  $rt_h_ovr = rt_height\n"
		<< "  $off_res_tex = ResourceCustomRt->offset\n"
		<< "elif $stage_mode == 2\n"
		<< "  $rt_w_b = rt_width\n"
		<< "  $rt_h_b = rt_height\n"
		<< "endif\n"
		<< "\n"
		<< "[ShaderOverrideCs]\n"
		<< "hash = " << hex16(csHash) << "\n"
		<< "$rt_w_cs = rt_width\n"
		<< "$rt_h_cs = rt_height\n"
		<< "$off_uav_buf = cs-u0->offset\n"
		<< "$flt_u0 = cs-u0\n"
		<< "\n"
		<< "[KeyCursorTest]\n"
		<< "key = F9\n"
		<< "condition = cursor_showing || !cursor_showing\n"
		<< "type = hold\n"
		<< "run = CommandListKeyEval\n"
		<< "\n"
		<< "[CommandListKeyEval]\n"
		<< "$key_ran = 1\n"
		<< "$key_res_sz = ResourceRawBuf->size\n"
		<< "$key_res_idx = #ResourceRawBuf\n"
		<< "$key_ini_w = iniparams->width\n"
		<< "\n"
		<< "[Present]\n"
		<< "$pres_res_sz = ResourceRawBuf->size\n"
		<< "$pres_res_idx = #ResourceRawBuf\n"
		<< "$pres_ini_w = iniparams->width\n"
		<< "$pres_reg_h = ResourceRawBuf->Region(16, 32)->HashRegion(0, 16)\n"
		<< "$pres_bb_w = bb->width\n"
		<< "$pres_bb_h = bb->height\n"
		<< "$pres_rbb_w = r_bb->width\n"
		<< "$pres_bb_id = @bb\n";

	reloadIni(ini.str());

	// Re-write descriptors after reload so the active tracking epoch sees all views cleanly.
	ctx.wrappedDevice->CreateRenderTargetView(rtA.Get(), nullptr, rtvA);
	ctx.wrappedDevice->CreateRenderTargetView(rtB.Get(), nullptr, rtvB);
	ctx.wrappedDevice->CreateShaderResourceView(tex0.Get(), &srvDesc, srvCpu0);
	ctx.wrappedDevice->CreateShaderResourceView(tex1.Get(), &srvDesc, srvCpu1);
	ctx.wrappedDevice->CreateUnorderedAccessView(uavBuf.Get(), nullptr, &uavDesc, uavCpu0);

	// 1) Draw with NO RTV bound -> rt_width == -1, rt_height == -1.
	{
		MigotoCommandVmUtils::SetGlobal(L"$stage_mode", 0.0);
		ctx.Reset();
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu0);
		ctx.list->SetGraphicsRootConstantBufferView(1, cbBuf->GetGPUVirtualAddress());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
	}

	// 2) Draw with rtA (192x128), VB0, IB, CB0, SRV0/1 + ClearRenderTargetView(rtA) + Dispatch(csPso).
	{
		MigotoCommandVmUtils::SetGlobal(L"$stage_mode", 1.0);
		ctx.Reset();
		const float clearColor[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
		ctx.list->ClearRenderTargetView(rtvA, clearColor, 0, nullptr);
		D3D12_VIEWPORT vp{ 0, 0, 192, 128, 0, 1 };
		D3D12_RECT sc{ 0, 0, 192, 128 };
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvA, FALSE, nullptr);
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu0);
		ctx.list->SetGraphicsRootConstantBufferView(1, cbBuf->GetGPUVirtualAddress());
		D3D12_VERTEX_BUFFER_VIEW vbv{ vbBuf->GetGPUVirtualAddress(), 64, 16 };
		D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R16_UINT };
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Compute Dispatch while rtA is still bound on this list
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0, uavGpu0);
		ctx.list->SetComputeRootConstantBufferView(1, cbBuf->GetGPUVirtualAddress());
		ctx.list->Dispatch(1, 1, 1);

		// Rebind rtB (320x240) and draw with $stage_mode == 2
		MigotoCommandVmUtils::SetGlobal(L"$stage_mode", 2.0);
		D3D12_VIEWPORT vpB{ 0, 0, 320, 240, 0, 1 };
		D3D12_RECT scB{ 0, 0, 320, 240 };
		ctx.list->RSSetViewports(1, &vpB);
		ctx.list->RSSetScissorRects(1, &scB);
		ctx.list->OMSetRenderTargets(1, &rtvB, FALSE, nullptr);
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu0);
		ctx.list->SetGraphicsRootConstantBufferView(1, cbBuf->GetGPUVirtualAddress());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		ctx.ExecuteAndWait();
	}

	// 3) Create a real SwapChain so [Present] and [Key*] can read bb / r_bb / ResourceRawBuf!
	WNDCLASSW wc{};
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"ProjectBunnyH1Window";
	RegisterClassW(&wc);
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H1", WS_OVERLAPPEDWINDOW,
		0, 0, 160, 120, nullptr, nullptr, wc.hInstance, nullptr);
	HRequire(hwnd != nullptr, "H1 create test HWND");
	DXGI_SWAP_CHAIN_DESC1 scd{};
	scd.Width = 160;
	scd.Height = 120;
	scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scd.SampleDesc.Count = 1;
	scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scd.BufferCount = 2;
	scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	ComPtr<IDXGISwapChain1> sc1;
	auto *nativeQueue = static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(ctx.queue.Get()));
	HCheckHr(factory->CreateSwapChainForHwnd(nativeQueue, hwnd, &scd, nullptr, nullptr, &sc1), "H1 create swapchain");
	DX12RuntimeState::SetActiveSwapChain(sc1.Get());

	// Execute Present command list directly via DX12ModRunPresentPhase
	DX12PresentCall presentCall;
	DX12ModRunPresentPhase(sc1.Get(), presentCall, false);
	// Execute Key command list directly
	HRequire(DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListKeyEval", false, 0, sc1.Get()),
		"H1 run Key command list");

	DX12RuntimeState::SetActiveSwapChain(nullptr);
	sc1.Reset();
	DestroyWindow(hwnd);
	UnregisterClassW(wc.lpszClassName, wc.hInstance);

	// Verify ALL assertions!
	MigotoCommandVmUtils::State vm;
	auto val = [&](const wchar_t *name) -> double {
		return vm.Evaluate(name);
	};

	// 1. Live rt_width / rt_height
	HRequire(val(L"$rt_w_none") == -1.0 && val(L"$rt_h_none") == -1.0, "H1 unbound RTV -> rt_width/rt_height == -1");
	HRequire(val(L"$rt_w_a") == 192.0 && val(L"$rt_h_a") == 128.0, "H1 RTV A (192x128) -> live rt_width/rt_height");
	HRequire(val(L"$rt_w_b") == 320.0 && val(L"$rt_h_b") == 240.0, "H1 RTV B (320x240) -> live rt_width/rt_height");
	HRequire(val(L"$rt_w_ovr") == 64.0 && val(L"$rt_h_ovr") == 48.0, "H1 o0=ResourceCustomRt -> live rt_width/rt_height 64x48");
	HRequire(val(L"$rt_w_cs") == 192.0 && val(L"$rt_h_cs") == 128.0, "H1 Dispatch inherits live RTV A rt_width/rt_height");

	// 2. Live cursor_showing / cursor_visible
	HRequire((val(L"$cur_show") == 0.0 || val(L"$cur_show") == 1.0) && val(L"$cur_show") == val(L"$cur_vis"),
		"H1 cursor_showing/cursor_visible live boolean parity");

	// 3. $Pool[*] = expr, $Pool[i] = null, $Pool[*] = null
	HRequire(val(L"$pool_all_0") == 42.0 && val(L"$pool_all_3") == 42.0, "H1 $PoolVars[*] = 42 broadcast");
	HRequire(val(L"$pool_clr_1") == 0.0 && val(L"$pool_clr_2") == 42.0, "H1 $PoolVars[1] = null resets only slot 1");
	HRequire(val(L"$pool_clr_all_0") == 0.0 && val(L"$pool_rewrite_2") == 99.0, "H1 $PoolVars[*] = null clears all and allows rewrite");

	// 4. Dynamic slot indexing & CBV properties
	HRequire(val(L"$dyn_t0_w") == 16.0 && val(L"$dyn_t1_w") == 32.0, "H1 dynamic ps-t[$i]->width");
	HRequire(val(L"$dyn_oob") == -2.0, "H1 out-of-range dynamic slot returns RESOURCE_NOT_FOUND (-2)");
	HRequire(val(L"$dyn_vb_stride") == 16.0 && val(L"$dyn_o0_w") == 192.0, "H1 dynamic vb[$i] and o[$i]");
	HRequire(val(L"$dyn_cb_sz") == 512.0 && val(L"$dyn_cb_fmt") == -1.0 &&
		val(L"$dyn_cb_w") == -4.0 && val(L"$dyn_cb_stride") == 16.0,
		"H1 dynamic ps-cb[$i]->size/format/width/stride parity");

	// 5. ->offset on non-IA/CB targets
	HRequire(val(L"$off_tex_srv") == -3.0, "H1 ps-t0->offset on Texture2D == NOT_A_BUFFER (-3)");
	HRequire(val(L"$off_uav_buf") == -1.0, "H1 cs-u0->offset on buffer UAV == UNKNOWN (-1)");
	HRequire(val(L"$off_res_buf") == -1.0, "H1 ResourceRawBuf->offset == UNKNOWN (-1)");
	HRequire(val(L"$off_res_tex_unalloc") == -2.0, "H1 empty ResourceEmpty->offset == RESOURCE_NOT_FOUND (-2)");
	HRequire(val(L"$off_res_tex") == -3.0, "H1 Texture2D ResourceCustomRt->offset == NOT_A_BUFFER (-3)");

	// 6. #target / target->index / target->lastframe
	HRequire(val(L"$idx_plain_hash") == -2.0 && val(L"$idx_plain_mem") == -2.0, "H1 #Resource / Resource->index == -2");
	HRequire(val(L"$idx_pool_alias") == 2.0, "H1 #ResourceAlias aliased to PoolGen[2] == 2");
	HRequire(val(L"$idx_slot_hash") == -3.0 && val(L"$idx_null_hash") == -3.0, "H1 #ps-t0 / #null == -3");
	HRequire(val(L"$lf_plain") == -1.0 && val(L"$lf_slot") == -1.0, "H1 non-pool ->lastframe == -1");

	// 7. Generalized texture filter & ->tocandidate
	HRequire(val(L"$flt_o0") == 88.0 && val(L"$flt_o0_cand") == 1.0, "H1 o0 and o0->tocandidate match TextureOverrideRtA");
	HRequire(val(L"$flt_o1_unbound") == 0.0 && std::signbit(val(L"$flt_o1_unbound")) && val(L"$flt_o1_cand") == 0.0,
		"H1 unbound o1 returns -0.0 and o1->tocandidate returns 0");
	HRequire(val(L"$flt_dyn_t0") == 77.0 && val(L"$flt_dyn_t0_cand") == 1.0, "H1 dynamic ps-t[$i] texture filter");
	HRequire(val(L"$flt_u0") == 0.0 && !std::signbit(val(L"$flt_u0")), "H1 bound unmatched cs-u0 returns +0.0");

	// 8. `this`, `iniparams`, `cursor_mask`, `bb`/`r_bb`
	HRequire(val(L"$this_srv_w") == 16.0 && val(L"$this_srv_h") == 16.0 && val(L"$this_srv_id") != 0.0 &&
		val(L"$this_srv_dhash") == 0.0 && val(L"$this_srv_flt") == 77.0,
		"H1 `this` inside SRV TextureOverride supports dims/@this/HammingDistance/filter");
	HRequire(val(L"$this_rt_w") == 192.0 && val(L"$this_rt_h") == 128.0, "H1 `this` inside RTV TextureOverride");
	HRequire(val(L"$this_clear_w") == 192.0 && val(L"$this_clear_h") == 128.0 && val(L"$this_clear_flt") == 88.0,
		"H1 `this` inside [ClearRenderTargetView]");
	HRequire(val(L"$ini_w") == static_cast<double>(Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count) &&
		val(L"$ini_h") == 1.0 && val(L"$ini_fmt") == static_cast<double>(DXGI_FORMAT_R32G32B32A32_FLOAT) &&
		val(L"$ini_id") != 0.0, "H1 iniparams metadata and @iniparams");
	HRequire(val(L"$cur_mask_w") > 0.0 && val(L"$cur_mask_id") != 0.0, "H1 cursor_mask metadata and @cursor_mask");

	// 9. ->Region(off,len)->HashRegion / SpatialHash
	HRequire(val(L"$reg_h_direct") > 0.0 && val(L"$reg_h_prefix") == val(L"$reg_h_direct"),
		"H1 ->Region(16,32)->HashRegion(0,16) matches ->HashRegion(16,16)");
	HRequire(val(L"$reg_h_clamp_direct") > 0.0 && val(L"$reg_h_clamp_prefix") == val(L"$reg_h_clamp_direct"),
		"H1 ->Region(16,12)->HashRegion(0,32) clamps to region length 12");
	HRequire(val(L"$reg_h_oob") == -1.0, "H1 out-of-bounds ->Region(1000,16)->HashRegion returns UNKNOWN (-1)");
	HRequire(val(L"$reg_s_prefix") == val(L"$reg_s_direct") && val(L"$reg_s_direct") != -1.0,
		"H1 ->Region(16,16)->SpatialHash(0,1,2,1.0) matches ->SpatialHash(4,5,6,1.0)");

	// 10. HammingDistance with slot arg returns UNKNOWN (-1) matching DX11
	HRequire(val(L"$ham_slot_arg") == -1.0, "H1 ps-t0->HammingDistance(ps-t1) parses and returns UNKNOWN (-1)");

	// 11. Key & Present context getters
	HRequire(val(L"$key_ran") == 1.0 && val(L"$key_res_sz") == 64.0 && val(L"$key_res_idx") == -2.0 &&
		val(L"$key_ini_w") == static_cast<double>(Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count),
		"H1 [Key*] resource/index/iniparams getters");
	HRequire(val(L"$pres_res_sz") == 64.0 && val(L"$pres_res_idx") == -2.0 &&
		val(L"$pres_ini_w") == static_cast<double>(Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count) &&
		val(L"$pres_reg_h") == val(L"$reg_h_direct"),
		"H1 [Present] resource/index/iniparams/Region->HashRegion getters");
	HRequire(val(L"$pres_bb_w") == 160.0 && val(L"$pres_bb_h") == 120.0 &&
		val(L"$pres_rbb_w") == 160.0 && val(L"$pres_bb_id") != 0.0,
		"H1 [Present] bb/r_bb dimensions and @bb identity");

	reloadIni("[Constants]\n");
	ctx.DumpDebugMessages();
	HRequire(ctx.debugErrorCount == 0, "H1 zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H1 Expressions, Getters, Dynamic Slots, Pool Variables, Region Hashes & Special Targets");
}

} // namespace

bool RunDx12ParityHAuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--h1-expressions-parity") == 0) {
		TestH1ExpressionsParity(factory, device);
		return true;
	}
	return false;
}

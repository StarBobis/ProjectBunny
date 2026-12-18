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

void WriteHSolidRgba8Dds(const std::filesystem::path &path, UINT width, UINT height,
	uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	std::vector<uint8_t> bytes(128 + static_cast<size_t>(width) * height * 4, 0);
	std::memcpy(bytes.data(), "DDS ", 4);
	auto put32 = [&](size_t offset, uint32_t value) {
		std::memcpy(bytes.data() + offset, &value, sizeof(value));
	};
	put32(4, 124);         // dwSize
	put32(8, 0x0002100Fu); // DDSD_CAPS | HEIGHT | WIDTH | PITCH | PIXELFORMAT | MIPMAPCOUNT
	put32(12, height);
	put32(16, width);
	put32(20, width * 4);  // dwPitchOrLinearSize
	put32(28, 1);          // dwMipMapCount
	put32(76, 32);         // ddspf.dwSize
	put32(80, 0x41u);      // DDPF_RGB | DDPF_ALPHAPIXELS
	put32(88, 32);         // dwRGBBitCount
	put32(92, 0x000000FFu);
	put32(96, 0x0000FF00u);
	put32(100, 0x00FF0000u);
	put32(104, 0xFF000000u);
	put32(108, 0x00001000u); // DDSCAPS_TEXTURE
	for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
		bytes[128 + i * 4 + 0] = r;
		bytes[128 + i * 4 + 1] = g;
		bytes[128 + i * 4 + 2] = b;
		bytes[128 + i * 4 + 3] = a;
	}
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	HRequire(static_cast<bool>(out), "open DDS file for writing");
	out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	HRequire(out.good(), "write DDS file");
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

std::vector<uint8_t> ReadbackHBuffer(HGpuContext &ctx, ID3D12Resource *src, UINT64 size,
	D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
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
	ComPtr<ID3D12Resource> rb;
	HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)), "create readback buffer");

	ctx.Reset();
	if (beforeState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = src;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = beforeState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.list->CopyBufferRegion(rb.Get(), 0, src, 0, size);
	if (afterState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = src;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = afterState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();

	std::vector<uint8_t> out(static_cast<size_t>(size));
	void *mapped = nullptr;
	D3D12_RANGE range{ 0, static_cast<SIZE_T>(size) };
	HCheckHr(rb->Map(0, &range, &mapped), "map readback buffer");
	std::memcpy(out.data(), mapped, out.size());
	D3D12_RANGE empty{};
	rb->Unmap(0, &empty);
	return out;
}

std::array<uint8_t, 4> ReadbackHTexturePixelRgba8(HGpuContext &ctx, ID3D12Resource *src, UINT x, UINT y,
	D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
	const auto desc = src->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	UINT numRows = 0;
	UINT64 rowSize = 0, totalBytes = 0;
	ctx.wrappedDevice->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &numRows, &rowSize, &totalBytes);

	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rd.Width = totalBytes;
	rd.Height = 1;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> rb;
	HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)), "create tex readback buffer");

	ctx.Reset();
	if (beforeState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = src;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = beforeState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		ctx.list->ResourceBarrier(1, &b);
	}
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = src;
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	srcLoc.SubresourceIndex = 0;
	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = rb.Get();
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dstLoc.PlacedFootprint = fp;
	ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
	if (afterState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = src;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = afterState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();

	std::array<uint8_t, 4> px{};
	void *mapped = nullptr;
	D3D12_RANGE range{ 0, static_cast<SIZE_T>(totalBytes) };
	HCheckHr(rb->Map(0, &range, &mapped), "map tex readback");
	const auto *base = static_cast<const uint8_t *>(mapped) + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
	std::memcpy(px.data(), base, 4);
	D3D12_RANGE empty{};
	rb->Unmap(0, &empty);
	return px;
}

void UploadHBufferBytes(HGpuContext &ctx, ID3D12Resource *dst, const void *data, UINT64 size,
	D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
	auto upload = CreateHUploadBuffer(ctx.wrappedDevice.Get(), size, data);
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
	ctx.list->CopyBufferRegion(dst, 0, upload.Get(), 0, size);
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

void TestH2CommandListDrawAutoParity(IDXGIFactory4 *, ID3D12Device *device)
{
	HGpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"projectbunny-h2-parity-" + std::to_wstring(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / L"d3dx.ini";

	auto reloadIni = [&](const std::string &text) {
		HRequire(WriteHTempTextFile(iniPath, text), "write H2 INI");
		HRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load H2 INI");
		DX12ModRefreshRuntimeStateAfterReload();
	};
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

	// 1. Compile shaders for main graphics pass, Stream-Out pass, DrawAuto pass, Indirect Draw pass, and Caller-CS DispatchIndirect pass.
	const char *gfxVsSrc =
		"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[vid % 3], 0, 1);\n"
		"}\n";
	const char *gfxPsSrc =
		"Texture2D<float4> gTex0 : register(t0);\n"
		"Texture2D<float4> gTex1 : register(t1);\n"
		"ByteAddressBuffer gBuf2 : register(t2);\n"
		"float4 main(float4 pos : SV_Position) : SV_Target {\n"
		"  uint b = gBuf2.Load(0);\n"
		"  return gTex1.Load(int3(0,0,0)) + gTex0.Load(int3(0,0,0)) * 0.0 + float4(b & 1, 0, 0, 0) * 0.0;\n"
		"}\n";
	// Stream-Out VS + GS emitting 3 fullscreen triangle vertices (float4 pos : POSITION, stride 16).
	const char *soVsSrc =
		"struct VOut { float4 pos : POSITION; };\n"
		"VOut main(uint vid : SV_VertexID) {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  VOut o; o.pos = float4(p[vid % 3], 0, 1); return o;\n"
		"}\n";
	const char *soGsSrc =
		"struct VIn { float4 pos : POSITION; };\n"
		"[maxvertexcount(3)]\n"
		"void main(triangle VIn inp[3], inout TriangleStream<VIn> stream) {\n"
		"  stream.Append(inp[0]); stream.Append(inp[1]); stream.Append(inp[2]);\n"
		"}\n";
	// DrawAuto VS (reads float4 POSITION from vb0 stride 16) + green PS.
	const char *daVsSrc =
		"float4 main(float4 pos : POSITION) : SV_Position { return pos; }\n";
	const char *daPsSrc =
		"float4 main(float4 pos : SV_Position) : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n";
	// Indirect Draw blue PS.
	const char *indPsSrc =
		"float4 main(float4 pos : SV_Position) : SV_Target { return float4(0.0, 0.0, 1.0, 1.0); }\n";
	// Caller-CS DispatchIndirect shader (writes 0x12345678 to u0, reads dummy t1 so t1 is declared in root sig).
	const char *callerCsSrc =
		"RWByteAddressBuffer gOut0 : register(u0);\n"
		"ByteAddressBuffer gArgs1 : register(t1);\n"
		"[numthreads(1,1,1)]\n"
		"void main() { uint dummy = gArgs1.Load(0); gOut0.Store(0, 0x12345678u ^ (dummy & 0u)); }\n";
	// Clear-time CustomShader CS (writes 0xCAFEBABE to u0).
	const char *clearCsSrc =
		"RWByteAddressBuffer gOut0 : register(u0);\n"
		"[numthreads(1,1,1)]\n"
		"void main() { gOut0.Store(0, 0xCAFEBABEu); }\n";
	const auto clearCsPath = dir / L"clear_cs.cso";
	auto clearCsBlob = CompileHShader(clearCsSrc, "main", "cs_5_0");
	{
		std::ofstream out(clearCsPath, std::ios::binary | std::ios::trunc);
		out.write(static_cast<const char *>(clearCsBlob->GetBufferPointer()),
			static_cast<std::streamsize>(clearCsBlob->GetBufferSize()));
		HRequire(out.good(), "write clear_cs.cso");
	}

	auto gfxVs = CompileHShader(gfxVsSrc, "main", "vs_5_0");
	auto gfxPs = CompileHShader(gfxPsSrc, "main", "ps_5_0");
	auto soVs = CompileHShader(soVsSrc, "main", "vs_5_0");
	auto soGs = CompileHShader(soGsSrc, "main", "gs_5_0");
	auto daVs = CompileHShader(daVsSrc, "main", "vs_5_0");
	auto daPs = CompileHShader(daPsSrc, "main", "ps_5_0");
	auto indPs = CompileHShader(indPsSrc, "main", "ps_5_0");
	auto callerCs = CompileHShader(callerCsSrc, "main", "cs_5_0");

	const uint64_t gfxPsHash = DX12ModHashShaderBytecode(gfxPs->GetBufferPointer(), gfxPs->GetBufferSize());
	const uint64_t soVsHash = DX12ModHashShaderBytecode(soVs->GetBufferPointer(), soVs->GetBufferSize());
	const uint64_t daPsHash = DX12ModHashShaderBytecode(daPs->GetBufferPointer(), daPs->GetBufferSize());
	const uint64_t indPsHash = DX12ModHashShaderBytecode(indPs->GetBufferPointer(), indPs->GetBufferSize());
	const uint64_t callerCsHash = DX12ModHashShaderBytecode(callerCs->GetBufferPointer(), callerCs->GetBufferSize());

	// Root signatures & PSOs.
	ComPtr<ID3DBlob> rsBlob, rsErr;
	D3D12_DESCRIPTOR_RANGE gfxSrvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 };
	D3D12_ROOT_PARAMETER gfxParam{};
	gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParam.DescriptorTable = { 1, &gfxSrvRange };
	gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 1, &gfxParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	HCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize H2 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "create H2 gfx RS");

	D3D12_ROOT_SIGNATURE_DESC emptyRsDesc{ 0, nullptr, 0, nullptr,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT };
	rsBlob.Reset();
	HCheckHr(D3D12SerializeRootSignature(&emptyRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize H2 SO RS");
	ComPtr<ID3D12RootSignature> soRs;
	HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&soRs)), "create H2 SO RS");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxPsoDesc{};
	gfxPsoDesc.pRootSignature = gfxRs.Get();
	gfxPsoDesc.VS = { gfxVs->GetBufferPointer(), gfxVs->GetBufferSize() };
	gfxPsoDesc.PS = { gfxPs->GetBufferPointer(), gfxPs->GetBufferSize() };
	gfxPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gfxPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gfxPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gfxPsoDesc.SampleMask = UINT_MAX;
	gfxPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gfxPsoDesc.NumRenderTargets = 1;
	gfxPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gfxPsoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> gfxPso;
	HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gfxPsoDesc, IID_PPV_ARGS(&gfxPso)), "create H2 gfx PSO");

	D3D12_SO_DECLARATION_ENTRY soEntry{};
	soEntry.Stream = 0;
	soEntry.SemanticName = "POSITION";
	soEntry.SemanticIndex = 0;
	soEntry.StartComponent = 0;
	soEntry.ComponentCount = 4;
	soEntry.OutputSlot = 0;
	UINT soStride = 16;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC soPsoDesc{};
	soPsoDesc.pRootSignature = soRs.Get();
	soPsoDesc.VS = { soVs->GetBufferPointer(), soVs->GetBufferSize() };
	soPsoDesc.GS = { soGs->GetBufferPointer(), soGs->GetBufferSize() };
	soPsoDesc.StreamOutput.pSODeclaration = &soEntry;
	soPsoDesc.StreamOutput.NumEntries = 1;
	soPsoDesc.StreamOutput.pBufferStrides = &soStride;
	soPsoDesc.StreamOutput.NumStrides = 1;
	soPsoDesc.StreamOutput.RasterizedStream = D3D12_SO_NO_RASTERIZED_STREAM;
	soPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	soPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	soPsoDesc.SampleMask = UINT_MAX;
	soPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	soPsoDesc.NumRenderTargets = 0;
	soPsoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> soPso;
	HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&soPsoDesc, IID_PPV_ARGS(&soPso)), "create H2 SO PSO");

	D3D12_INPUT_ELEMENT_DESC posElem{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	D3D12_GRAPHICS_PIPELINE_STATE_DESC daPsoDesc = gfxPsoDesc;
	daPsoDesc.pRootSignature = soRs.Get();
	daPsoDesc.InputLayout = { &posElem, 1 };
	daPsoDesc.VS = { daVs->GetBufferPointer(), daVs->GetBufferSize() };
	daPsoDesc.PS = { daPs->GetBufferPointer(), daPs->GetBufferSize() };
	ComPtr<ID3D12PipelineState> daPso;
	HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&daPsoDesc, IID_PPV_ARGS(&daPso)), "create H2 DrawAuto PSO");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC indPsoDesc = gfxPsoDesc;
	indPsoDesc.pRootSignature = soRs.Get();
	indPsoDesc.PS = { indPs->GetBufferPointer(), indPs->GetBufferSize() };
	ComPtr<ID3D12PipelineState> indPso;
	HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&indPsoDesc, IID_PPV_ARGS(&indPso)), "create H2 Indirect PSO");

	D3D12_DESCRIPTOR_RANGE csUavRange{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
	D3D12_DESCRIPTOR_RANGE csSrvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
	D3D12_ROOT_PARAMETER csParams[2]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[0].DescriptorTable = { 1, &csUavRange };
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[1].DescriptorTable = { 1, &csSrvRange };
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 2, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	rsBlob.Reset();
	HCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize H2 CS RS");
	ComPtr<ID3D12RootSignature> csRs;
	HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "create H2 CS RS");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
	csPsoDesc.pRootSignature = csRs.Get();
	csPsoDesc.CS = { callerCs->GetBufferPointer(), callerCs->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso;
	HCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "create H2 CS PSO");

	// Warm tracking hooks before uploading textures & buffers so hashes are recorded.
	reloadIni("[Hunting]\nhunting = 1\n[TextureOverrideWarm]\nhash = 12345678\nfilter_index = 2\n[ClearRenderTargetView]\n");

	// Create real GPU resources.
	auto rtMain = CreateHTexture2D(ctx.wrappedDevice.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto rtDrawAuto = CreateHTexture2D(ctx.wrappedDevice.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto rtIndPool = CreateHTexture2D(ctx.wrappedDevice.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	auto rtIndSlot = CreateHTexture2D(ctx.wrappedDevice.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);

	// tex0 (16x16 UAV-capable) for priority/exact-vs-fuzzy, pre checktextureoverride, clear = ps-t0.
	auto tex0 = CreateHTexture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
	// tex1 (24x24 UAV-capable) for clear = this, dump = txt this, conditional this = ResourceAltTex.
	auto tex1 = CreateHTexture2D(ctx.wrappedDevice.Get(), 24, 24, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);

	std::vector<uint8_t> tex0Px(16 * 16 * 4, 20);
	for (size_t i = 0; i < tex0Px.size(); i += 4) { tex0Px[i + 0] = 10; tex0Px[i + 1] = 20; tex0Px[i + 2] = 30; tex0Px[i + 3] = 255; }
	ID3D12Resource *rawTex0 = DX12WrapperRuntimeUtils::UnwrapResource(tex0.Get());
	DX12MarkTextureHashWanted(rawTex0);
	UploadHTexture2DRgba8(ctx, tex0.Get(), 16, 16, tex0Px, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST);

	std::vector<uint8_t> tex1Px(24 * 24 * 4, 40);
	for (size_t i = 0; i < tex1Px.size(); i += 4) { tex1Px[i + 0] = 200; tex1Px[i + 1] = 40; tex1Px[i + 2] = 40; tex1Px[i + 3] = 255; }
	ID3D12Resource *rawTex1 = DX12WrapperRuntimeUtils::UnwrapResource(tex1.Get());
	DX12MarkTextureHashWanted(rawTex1);
	UploadHTexture2DRgba8(ctx, tex1.Get(), 24, 24, tex1Px, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

	// Game buffers: storeBuf (16 bytes, float[1] = 3.5f for store = $this_stored, this, 4),
	// vb0 (64 bytes), ib0 (12 bytes), drawArgsBuf (D3D12_DRAW_ARGUMENTS{3,1,0,0}),
	// dispArgsBuf (D3D12_DISPATCH_ARGUMENTS{1,1,1}), csOutBuf (16 bytes UAV).
	const std::array<float, 4> storeFloats{ 1.25f, 3.5f, 7.0f, 9.0f };
	auto storeBuf = CreateHDefaultBuffer(ctx.wrappedDevice.Get(), 16, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadHBufferBytes(ctx, storeBuf.Get(), storeFloats.data(), sizeof(storeFloats),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

	const std::array<float, 16> vbBytes{
		-1.f, -1.f, 0.f, 1.f, -1.f, 3.f, 0.f, 1.f, 3.f, -1.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f
	};
	auto vbBuf = CreateHDefaultBuffer(ctx.wrappedDevice.Get(), sizeof(vbBytes), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadHBufferBytes(ctx, vbBuf.Get(), vbBytes.data(), sizeof(vbBytes),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);

	const std::array<uint16_t, 6> ibData{ 0, 1, 2, 0, 1, 2 };
	auto ibBuf = CreateHDefaultBuffer(ctx.wrappedDevice.Get(), sizeof(ibData), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadHBufferBytes(ctx, ibBuf.Get(), ibData.data(), sizeof(ibData),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);

	const D3D12_DRAW_ARGUMENTS drawArgs{ 3, 1, 0, 0 };
	auto drawArgsBuf = CreateHDefaultBuffer(ctx.wrappedDevice.Get(), sizeof(drawArgs), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadHBufferBytes(ctx, drawArgsBuf.Get(), &drawArgs, sizeof(drawArgs),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST);

	const D3D12_DISPATCH_ARGUMENTS dispArgs{ 1, 1, 1 };
	auto dispArgsBuf = CreateHDefaultBuffer(ctx.wrappedDevice.Get(), sizeof(dispArgs), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	UploadHBufferBytes(ctx, dispArgsBuf.Get(), &dispArgs, sizeof(dispArgs),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	auto csOutBuf = CreateHDefaultBuffer(ctx.wrappedDevice.Get(), 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const std::array<uint32_t, 4> zero4{ 0, 0, 0, 0 };
	UploadHBufferBytes(ctx, csOutBuf.Get(), zero4.data(), sizeof(zero4),
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

	DX12ReadbackPublishReady();

	uint32_t tex0Hash = 0, tex1Hash = 0, ibHash = 0, vbHash = 0;
	HRequire(DX12TryGetTextureHash(rawTex0, &tex0Hash) && tex0Hash != 0, "H2 tex0 hash tracked");
	HRequire(DX12TryGetTextureHash(rawTex1, &tex1Hash) && tex1Hash != 0, "H2 tex1 hash tracked");
	ibHash = DX12HashIaBufferContentView(ibBuf->GetGPUVirtualAddress(), sizeof(ibData), 0, DXGI_FORMAT_R16_UINT, 0);
	vbHash = DX12HashIaBufferContentView(vbBuf->GetGPUVirtualAddress(), sizeof(vbBytes), 16, DXGI_FORMAT_UNKNOWN, 0);
	HRequire(ibHash != 0 && vbHash != 0, "H2 ibBuf and vbBuf content hashes tracked");

	// Create RTV and SRV/UAV descriptor heaps.
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create H2 RTV heap");
	const UINT rtvStep = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvMain = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvDrawAuto{ rtvMain.ptr + rtvStep * 1 };
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvIndPool{ rtvMain.ptr + rtvStep * 2 };
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvIndSlot{ rtvMain.ptr + rtvStep * 3 };
	ctx.wrappedDevice->CreateRenderTargetView(rtMain.Get(), nullptr, rtvMain);
	ctx.wrappedDevice->CreateRenderTargetView(rtDrawAuto.Get(), nullptr, rtvDrawAuto);
	ctx.wrappedDevice->CreateRenderTargetView(rtIndPool.Get(), nullptr, rtvIndPool);
	ctx.wrappedDevice->CreateRenderTargetView(rtIndSlot.Get(), nullptr, rtvIndSlot);

	// Descriptor heap layout:
	// [0] tex0 SRV (ps-t0), [1] tex1 SRV (ps-t1), [2] storeBuf raw SRV (ps-t2),
	// [3] csOutBuf raw UAV (cs-u0), [4] storeBuf raw SRV (cs-t0), [5] dispArgsBuf raw SRV (cs-t1)
	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create H2 SRV/UAV heap");
	const UINT srvStep = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto cpuAt = [&](UINT idx) {
		return D3D12_CPU_DESCRIPTOR_HANDLE{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + srvStep * idx };
	};
	auto gpuAt = [&](UINT idx) {
		return D3D12_GPU_DESCRIPTOR_HANDLE{ srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + srvStep * idx };
	};
	ctx.wrappedDevice->CreateShaderResourceView(tex0.Get(), nullptr, cpuAt(0));
	ctx.wrappedDevice->CreateShaderResourceView(tex1.Get(), nullptr, cpuAt(1));
	D3D12_SHADER_RESOURCE_VIEW_DESC rawBufSrv{};
	rawBufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	rawBufSrv.Format = DXGI_FORMAT_R32_TYPELESS;
	rawBufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	rawBufSrv.Buffer.NumElements = 4;
	rawBufSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	ctx.wrappedDevice->CreateShaderResourceView(storeBuf.Get(), &rawBufSrv, cpuAt(2));
	ctx.wrappedDevice->CreateShaderResourceView(storeBuf.Get(), &rawBufSrv, cpuAt(4));
	D3D12_SHADER_RESOURCE_VIEW_DESC dispArgsSrv = rawBufSrv;
	dispArgsSrv.Buffer.NumElements = 3;
	ctx.wrappedDevice->CreateShaderResourceView(dispArgsBuf.Get(), &dispArgsSrv, cpuAt(5));
	D3D12_UNORDERED_ACCESS_VIEW_DESC csUavDesc{};
	csUavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	csUavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	csUavDesc.Buffer.NumElements = 4;
	csUavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	ctx.wrappedDevice->CreateUnorderedAccessView(csOutBuf.Get(), nullptr, &csUavDesc, cpuAt(3));

	DX12DescriptorSummary storeBufView{};
	HRequire(DX12FindDescriptorSummaryByCpuHandle(cpuAt(2).ptr, &storeBufView), "H2 resolve storeBuf SRV descriptor");
	uint32_t storeBufHash = storeBufView.huntHash;
	if (!storeBufHash)
		storeBufHash = DX12TextureHashUtils::DescriptorHuntHash(device, storeBufView);
	HRequire(storeBufHash != 0, "H2 storeBuf descriptor hash resolved");

	// Write alt texture (solid cyan RGBA8 0, 255, 255, 255) raw 2x2 DDS or simply a solid Texture2D resource via filename/buffer.
	// Write a minimal 16-byte raw binary file for ResourceRwBuf (filled with 0x11) and ResourceConstSrc (4 floats).
	const auto rwBufPath = dir / L"rwbuf_init.bin";
	{
		std::string initBytes(16, static_cast<char>(0x11));
		HRequire(WriteHTempTextFile(rwBufPath, initBytes), "write rwbuf_init.bin");
	}
	// Build a 30-level CommandList chain (depth > 16).
	std::ostringstream chainSections;
	for (int i = 0; i < 30; ++i) {
		chainSections << "[CommandListChain" << i << "]\n";
		if (i < 29)
			chainSections << "run = CommandListChain" << (i + 1) << "\n";
		else
			chainSections << "$chain_depth_30 = 30\n";
	}

	std::ostringstream ini;
	ini << "[Input]\n"
		<< "optimize_hotkey_dispatch = 1\n"
		<< "[Hunting]\n"
		<< "hunting = 1\n"
		<< "[Constants]\n"
		<< "global $stage = 0\n"
		<< "global $prio_seq = 0\n"
		<< "global $prio_flt = 0\n"
		<< "global $fuzzy_ran = 0\n"
		<< "global $ib_only_ran = 0\n"
		<< "global $vb_only_ran = 0\n"
		<< "global $chain_depth_30 = 0\n"
		<< "global $child_log = 0\n"
		<< "global $after_pre_run = 0\n"
		<< "global $post_child_ran = 0\n"
		<< "global $to_pre = 0\n"
		<< "global $to_post = 0\n"
		<< "global $to_post_count = 0\n"
		<< "global $so_pre = 0\n"
		<< "global $so_post = 0\n"
		<< "global $so_post_bare = 0\n"
		<< "global $named_cto_ran = 0\n"
		<< "global $this_stored = 0\n"
		<< "global $const_alias_sz = 0\n"
		<< "ResourceConstAlias = ref ResourceConstSrc\n"
		<< "reset_per_frame_limits\n"
		<< "analyse_options = persist dump_rt\n"
		<< "\n"
		<< "[ResourceConstSrc]\n"
		<< "type = Buffer\n"
		<< "stride = 4\n"
		<< "filename = rwbuf_init.bin\n"
		<< "[ResourceConstAlias]\n"
		<< "[ResourceRwBuf]\n"
		<< "type = RWBuffer\n"
		<< "format = R32_UINT\n"
		<< "array = 4\n"
		<< "filename = rwbuf_init.bin\n"
		<< "[ResourceDummyCsTex]\n"
		<< "type = Buffer\n"
		<< "stride = 4\n"
		<< "array = 4\n"
		<< "[ResourceNamedTex]\n"
		<< "[ResourceClearCsOut]\n"
		<< "type = RWByteAddressBuffer\n"
		<< "byte_width = 16\n"
		<< "[ResourceSoOut]\n"
		<< "type = RWBuffer\n"
		<< "stride = 16\n"
		<< "array = 6\n"
		<< "[PoolInd]\n"
		<< "type = Buffer\n"
		<< "pool_size = 4\n"
		<< "\n"
		<< "[CustomShaderClearCs]\n"
		<< "cs = clear_cs.cso\n"
		<< "cs-u0 = ResourceClearCsOut\n"
		<< "dispatch = 1, 1, 1\n"
		<< "\n"
		<< "[ClearRenderTargetView]\n"
		<< "if $stage == 1\n"
		<< "  run = CustomShaderClearCs\n"
		<< "endif\n"
		<< "if $stage == 7\n"
		<< "  dispatch = 1, 1, 1\n"
		<< "endif\n"
		<< "\n"
		<< "[CommandListChild]\n"
		<< "$child_log = $child_log * 10 + 1\n"
		<< "post $child_log = $child_log * 10 + 2\n"
		<< "[CommandListPostChild]\n"
		<< "$post_child_ran = 1\n"
		<< chainSections.str() << "\n"
		// 1) Exact-before-fuzzy & ascending priority on tex0:
		<< "[TextureOverridePrioHigh]\n"
		<< "hash = " << hex8(tex0Hash) << "\n"
		<< "match_priority = 5\n"
		<< "filter_index = 20\n"
		<< "if $stage == 1\n"
		<< "  $prio_seq = $prio_seq * 10 + 2\n"
		<< "endif\n"
		<< "[TextureOverridePrioLow]\n"
		<< "hash = " << hex8(tex0Hash) << "\n"
		<< "match_priority = 1\n"
		<< "filter_index = 10\n"
		<< "if $stage == 1\n"
		<< "  local $loc_to = 77\n"
		<< "  $prio_seq = $prio_seq * 10 + 1\n"
		<< "  $to_pre = $loc_to\n"
		<< "  post $to_post = $loc_to\n"
		<< "  post $to_post_count = $to_post_count + 1\n"
		<< "endif\n"
		<< "[TextureOverrideFuzzyTex0]\n"
		<< "match_width = 16\n"
		<< "match_height = 16\n"
		<< "match_priority = -5\n"
		<< "cs-t0 = ResourceDummyCsTex\n"
		<< "if $stage == 1\n"
		<< "  $prio_seq = $prio_seq * 10 + 3\n"
		<< "  $fuzzy_ran = 1\n"
		<< "endif\n"
		<< "if $stage == 2\n"
		<< "  $named_cto_ran = 1\n"
		<< "endif\n"
		// 2) Exact-hash IA-only TextureOverrides (no static ib=/vb0=):
		<< "[TextureOverrideIbOnly]\n"
		<< "hash = " << hex8(ibHash) << "\n"
		<< "if $stage == 1\n"
		<< "  $ib_only_ran = 1\n"
		<< "endif\n"
		<< "[TextureOverrideVbOnly]\n"
		<< "hash = " << hex8(vbHash) << "\n"
		<< "if $stage == 1\n"
		<< "  $vb_only_ran = 1\n"
		<< "endif\n"
		// 3) `this` actions on tex1 (clear = this, dump = txt this) and storeBuf (store = $this_stored, this, 4):
		<< "[TextureOverrideTex1Actions]\n"
		<< "hash = " << hex8(tex1Hash) << "\n"
		<< "if $stage == 3\n"
		<< "  clear = this 0 1 0 1\n"
		<< "  dump = dds this\n"
		<< "endif\n"
		<< "[TextureOverrideStoreBufThis]\n"
		<< "hash = " << hex8(storeBufHash) << "\n"
		<< "if $stage == 3\n"
		<< "  store = $this_stored, this, 1\n"
		<< "  dump = txt this\n"
		<< "endif\n"
		// 4) Main Graphics ShaderOverride exercising stages 1, 2, 3, 4:
		<< "[ShaderOverrideGfxMain]\n"
		<< "hash = " << hex16(gfxPsHash) << "\n"
		<< "if $stage == 1\n"
		<< "  $const_alias_sz = ResourceConstAlias->size\n"
		<< "  $prio_flt = ps-t0\n"
		<< "  local $loc_so = 55\n"
		<< "  $so_pre = $loc_so\n"
		<< "  post $so_post = $loc_so\n"
		<< "  post local $loc_bare = 88\n"
		<< "  post $so_post_bare = $loc_bare\n"
		<< "  run = CommandListChain0\n"
		<< "  pre run = CommandListChild\n"
		<< "  $after_pre_run = $child_log\n"
		<< "  post run = CommandListPostChild\n"
		<< "  pre checktextureoverride = ps-t0\n"
		<< "  checktextureoverride = ib\n"
		<< "  checktextureoverride = vb0\n"
		<< "  ResourceNamedTex = copy ps-t0\n"
		<< "  clear = ResourceRwBuf 0x11111111\n"
		<< "  clear = ResourceRwBuf->Region(4, 8) 0x55555555\n"
		<< "  clear = ps-t0 0.25 0.5 0.75 1.0\n"
		<< "endif\n"
		<< "if $stage == 2\n"
		<< "  checktextureoverride = ResourceNamedTex\n"
		<< "  ib = null\n"
		<< "  vb0 = null\n"
		<< "endif\n"
		<< "if $stage == 3\n"
		<< "  checktextureoverride = ps-t1\n"
		<< "  checktextureoverride = ps-t2\n"
		<< "endif\n"
		// 5) Stream-Out & DrawAuto ShaderOverrides:
		<< "[ShaderOverrideSoPass]\n"
		<< "hash = " << hex16(soVsHash) << "\n"
		<< "so0 = ResourceSoOut\n"
		<< "draw = 3, 0\n"
		<< "so0 = null\n"
		<< "handling = skip\n"
		<< "[ShaderOverrideDrawAutoPass]\n"
		<< "hash = " << hex16(daPsHash) << "\n"
		<< "vb0 = ResourceSoOut\n"
		<< "drawauto\n"
		<< "handling = skip\n"
		// 6) Indirect draw from Pool[0] (stage 5) and vb1 slot (stage 6):
		<< "[ShaderOverrideIndirectDraw]\n"
		<< "hash = " << hex16(indPsHash) << "\n"
		<< "if $stage == 5\n"
		<< "  PoolInd[0] = ref vb1\n"
		<< "  drawinstancedindirect = PoolInd[0], 0\n"
		<< "  handling = skip\n"
		<< "endif\n"
		<< "if $stage == 6\n"
		<< "  drawinstancedindirect = vb1, 0\n"
		<< "  handling = skip\n"
		<< "endif\n"
		// 7) Caller-CS dispatchindirect from cs-t1:
		<< "[ShaderOverrideCallerCs]\n"
		<< "hash = " << hex16(callerCsHash) << "\n"
		<< "dispatchindirect = cs-t1, 0\n"
		<< "handling = skip\n";

	{
		DX12AnalysisOptions::Reset(77);
		DX12AnalysisOptions::Call call;
		call.Bind(77, 1, false);
		reloadIni(ini.str());
		HRequire((DX12AnalysisOptions::ActiveOptionsFast() & DX12AnalysisOptions::Rt) != 0,
			"H2 [Constants] analyse_options = persist dump_rt applied");
	}
	DX12AnalysisOptions::Reset(0);

	D3D12_VIEWPORT vp{ 0, 0, 32, 32, 0, 1 };
	D3D12_RECT sc{ 0, 0, 32, 32 };
	D3D12_VERTEX_BUFFER_VIEW vbv{ vbBuf->GetGPUVirtualAddress(), static_cast<UINT>(sizeof(vbBytes)), 16 };
	D3D12_VERTEX_BUFFER_VIEW indVbv{ drawArgsBuf->GetGPUVirtualAddress(), static_cast<UINT>(sizeof(drawArgs)), 16 };
	D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), static_cast<UINT>(sizeof(ibData)), DXGI_FORMAT_R16_UINT };

	// Execute Stages 1, 2, 3 on gfxPso + ClearRenderTargetView (stage 1) + Caller-CS dispatchindirect.
	{
		ctx.Reset();
		D3D12_RESOURCE_BARRIER initBarriers[2]{};
		initBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		initBarriers[0].Transition = { tex0.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		initBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		initBarriers[1].Transition = { drawArgsBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
		ctx.list->ResourceBarrier(2, initBarriers);
		MigotoCommandVmUtils::SetGlobal(L"$stage", 1.0);
		const float redClear[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
		ctx.list->ClearRenderTargetView(rtvMain, redClear, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		// Stage 2: checktextureoverride = ResourceNamedTex + conditional ib=null / vb0=null.
		MigotoCommandVmUtils::SetGlobal(L"$stage", 2.0);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Stage 3: clear = this, dump = dds/txt this, store = $this_stored, this, 4.
		const auto capDirPath = dir / L"h2_cap";
		wchar_t capDirBuf[MAX_PATH] = {};
		UINT64 capId = 0;
		HRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(capDirPath.c_str()), "H2 begin capture dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		HRequire(DX12FrameAnalysisState::GetPath(capDirBuf, MAX_PATH, &capId), "H2 get capture dir");
		MigotoCommandVmUtils::SetGlobal(L"$stage", 3.0);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Stream-Out pass -> DrawAuto pass (same command list!).
		ctx.list->ClearRenderTargetView(rtvDrawAuto, redClear, 0, nullptr);
		ctx.list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		ctx.list->SetPipelineState(soPso.Get());
		ctx.list->SetGraphicsRootSignature(soRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		ctx.list->OMSetRenderTargets(1, &rtvDrawAuto, FALSE, nullptr);
		ctx.list->SetPipelineState(daPso.Get());
		ctx.list->SetGraphicsRootSignature(soRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Indirect draw from Pool[0] (stage 5) and vb1 slot (stage 6).
		ctx.list->ClearRenderTargetView(rtvIndPool, redClear, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtvIndSlot, redClear, 0, nullptr);
		ctx.list->SetPipelineState(indPso.Get());
		ctx.list->SetGraphicsRootSignature(soRs.Get());
		ctx.list->IASetVertexBuffers(1, 1, &indVbv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		MigotoCommandVmUtils::SetGlobal(L"$stage", 5.0);
		ctx.list->OMSetRenderTargets(1, &rtvIndPool, FALSE, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		MigotoCommandVmUtils::SetGlobal(L"$stage", 6.0);
		ctx.list->OMSetRenderTargets(1, &rtvIndSlot, FALSE, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Caller-CS dispatchindirect = cs-t1, 0 (triggers ExecuteIndirect CS writing 0x12345678).
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0, gpuAt(3));
		ctx.list->SetComputeRootDescriptorTable(1, gpuAt(4));
		ctx.list->Dispatch(1, 1, 1);

		ctx.ExecuteAndWait();
		DX12ReadbackPublishReady();
		DX12FrameAnalysis::EndCapture(capId);
		DX12FrameAnalysis::FinishCommandReadbacks(capDirBuf, capId);
		DX12FrameAnalysis::End(capId);
	}

	// Verify VM variable assertions!
	MigotoCommandVmUtils::State vm;
	auto val = [&](const wchar_t *name) -> double {
		return vm.Evaluate(name);
	};

	HRequire(val(L"$prio_seq") == 123.0, "H2 exact-before-fuzzy + ascending match_priority (Low=1, High=2, Fuzzy=3 -> 123)");
	HRequire(val(L"$prio_flt") == 20.0, "H2 filter_index selects highest-priority exact match (20)");
	HRequire(val(L"$fuzzy_ran") == 1.0, "H2 non-PreSkin cs-t0 TextureOverride preserves fuzzy rule");
	HRequire(val(L"$ib_only_ran") == 1.0, "H2 exact-hash IA-only TextureOverride matches IB");
	HRequire(val(L"$vb_only_ran") == 1.0, "H2 exact-hash IA-only TextureOverride matches VB");
	HRequire(val(L"$chain_depth_30") == 30.0, "H2 command list nesting depth 30 (> 16) executes cleanly");
	HRequire(val(L"$after_pre_run") == 12.0 && val(L"$child_log") == 12.0, "H2 conditional pre run runs child PRE+POST at call site");
	HRequire(val(L"$post_child_ran") == 1.0, "H2 conditional post run executes in post phase");
	HRequire(val(L"$to_pre") == 77.0 && val(L"$to_post") == 77.0 && val(L"$to_post_count") == 1.0,
		"H2 pre checktextureoverride runs PRE+POST at call site, preserves local, and does not double-run POST");
	HRequire(val(L"$so_pre") == 55.0 && val(L"$so_post") == 55.0 && val(L"$so_post_bare") == 88.0,
		"H2 ShaderOverride local PRE->POST and bare post local");
	HRequire(val(L"$named_cto_ran") == 1.0, "H2 checktextureoverride = ResourceNamedTex triggers TextureOverride");
	HRequire(std::fabs(val(L"$this_stored") - 3.5) < 1e-4, "H2 store = $this_stored, this, 1 reads 3.5f");
	HRequire(val(L"$const_alias_sz") == 16.0, "H2 [Constants] ResourceConstAlias = ref ResourceConstSrc");

	// Verify GPU readbacks!
	// 1) clear = ps-t0, 0.25, 0.5, 0.75, 1.0
	const auto tex0Cleared = ReadbackHTexturePixelRgba8(ctx, tex0.Get(), 0, 0,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	HRequire(std::abs(int(tex0Cleared[0]) - 64) <= 2 && std::abs(int(tex0Cleared[1]) - 128) <= 2 &&
		std::abs(int(tex0Cleared[2]) - 191) <= 2 && tex0Cleared[3] == 255,
		"H2 clear = ps-t0 wrote RGBA(0.25, 0.5, 0.75, 1.0)");

	// 2) clear = this, 0, 1, 0, 1 on tex1
	const auto tex1Cleared = ReadbackHTexturePixelRgba8(ctx, tex1.Get(), 0, 0,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	HRequire(tex1Cleared[0] == 0 && tex1Cleared[1] == 255 && tex1Cleared[2] == 0 && tex1Cleared[3] == 255,
		"H2 clear = this wrote green RGBA(0, 255, 0, 255)");

	// 3) dump = txt/dds this created non-empty dump files in capture dir.
	const auto capDir = dir / L"h2_cap";
	bool foundThisTxt = false;
	bool foundThisDds = false;
	for (const auto &entry : std::filesystem::directory_iterator(capDir, ec)) {
		if (!entry.is_regular_file() || entry.file_size(ec) == 0)
			continue;
		if (entry.path().extension() == L".txt")
			foundThisTxt = true;
		else if (entry.path().extension() == L".dds")
			foundThisDds = true;
	}
	HRequire(foundThisTxt && foundThisDds, "H2 dump = txt/dds this produced non-empty .txt and .dds dumps");

	// 4) clear = ResourceRwBuf->Region(4, 8), 0x55
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.h2TestRead");
		const auto rwIt = gLoadedResources.find(L"ResourceRwBuf");
		ID3D12Resource *rwRes = (rwIt != gLoadedResources.end() && rwIt->second.uavResource)
			? rwIt->second.uavResource : nullptr;
		const D3D12_RESOURCE_STATES rwState = (rwIt != gLoadedResources.end())
			? rwIt->second.uavState : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		ReleaseSRWLockShared(&gModLock);
		HRequire(rwRes != nullptr, "H2 ResourceRwBuf UAV allocated");
		const auto bytes = ReadbackHBuffer(ctx, rwRes, 16, rwState, rwState);
		bool regionOk = true;
		for (size_t i = 0; i < 4; ++i) regionOk = regionOk && (bytes[i] == 0x11);
		for (size_t i = 4; i < 12; ++i) regionOk = regionOk && (bytes[i] == 0x55);
		for (size_t i = 12; i < 16; ++i) regionOk = regionOk && (bytes[i] == 0x11);
		HRequire(regionOk, "H2 clear = ResourceRwBuf->Region(4, 8), 0x55 cleared only [4..12)");
	}

	// 5) Bare dispatch = 1, 1, 1 in [ClearRenderTargetView] wrote 0xCAFEBABE to ResourceClearCsOut.
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.h2TestClearCs");
		const auto csIt = gLoadedResources.find(L"ResourceClearCsOut");
		ID3D12Resource *res = (csIt != gLoadedResources.end() && csIt->second.uavResource)
			? csIt->second.uavResource : nullptr;
		const D3D12_RESOURCE_STATES st = (csIt != gLoadedResources.end())
			? csIt->second.uavState : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		ReleaseSRWLockShared(&gModLock);
		HRequire(res != nullptr, "H2 ResourceClearCsOut UAV allocated");
		const auto bytes = ReadbackHBuffer(ctx, res, 16, st, st);
		uint32_t marker = 0;
		std::memcpy(&marker, bytes.data(), sizeof(marker));
		HRequire(marker == 0xCAFEBABEu, "H2 bare dispatch in [ClearRenderTargetView] wrote 0xCAFEBABE");
	}

	// 6) End-to-end Stream-Out -> native drawauto rendered green triangle into rtDrawAuto!
	const auto daPx = ReadbackHTexturePixelRgba8(ctx, rtDrawAuto.Get(), 16, 16,
		D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	HRequire(daPx[0] == 0 && daPx[1] == 255 && daPx[2] == 0 && daPx[3] == 255,
		"H2 end-to-end GPU Stream-Out -> native drawauto rendered green triangle");

	// 7) Indirect draws from Pool[0] and vb1 slot rendered blue triangle into rtIndPool and rtIndSlot!
	const auto indPoolPx = ReadbackHTexturePixelRgba8(ctx, rtIndPool.Get(), 16, 16,
		D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	HRequire(indPoolPx[0] == 0 && indPoolPx[1] == 0 && indPoolPx[2] == 255 && indPoolPx[3] == 255,
		"H2 drawinstancedindirect = PoolInd[0], 0 rendered blue triangle");
	const auto indSlotPx = ReadbackHTexturePixelRgba8(ctx, rtIndSlot.Get(), 16, 16,
		D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	HRequire(indSlotPx[0] == 0 && indSlotPx[1] == 0 && indSlotPx[2] == 255 && indSlotPx[3] == 255,
		"H2 drawinstancedindirect = vb1, 0 rendered blue triangle");

	// 8) Caller-CS dispatchindirect = cs-t1, 0 wrote 0x12345678 to csOutBuf!
	const auto callerCsBytes = ReadbackHBuffer(ctx, csOutBuf.Get(), 16,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	uint32_t callerCsMarker = 0;
	std::memcpy(&callerCsMarker, callerCsBytes.data(), sizeof(callerCsMarker));
	HRequire(callerCsMarker == 0x12345678u, "H2 caller-CS dispatchindirect = cs-t1, 0 wrote 0x12345678");

	// 9) Bare dispatch = 1, 1, 1 inside [ClearRenderTargetView] while csPso is bound re-writes 0x12345678!
	UploadHBufferBytes(ctx, csOutBuf.Get(), zero4.data(), sizeof(zero4),
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	{
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0, gpuAt(3));
		ctx.list->SetComputeRootDescriptorTable(1, gpuAt(4));
		MigotoCommandVmUtils::SetGlobal(L"$stage", 7.0);
		const float redClear[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
		ctx.list->ClearRenderTargetView(rtvMain, redClear, 0, nullptr);
		ctx.ExecuteAndWait();
	}
	const auto bareClearCsBytes = ReadbackHBuffer(ctx, csOutBuf.Get(), 16,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	uint32_t bareClearCsMarker = 0;
	std::memcpy(&bareClearCsMarker, bareClearCsBytes.data(), sizeof(bareClearCsMarker));
	HRequire(bareClearCsMarker == 0x12345678u, "H2 bare dispatch = 1,1,1 in [ClearRenderTargetView] wrote 0x12345678");

	reloadIni("[Constants]\n");
	ctx.DumpDebugMessages();
	HRequire(ctx.debugErrorCount == 0, "H2 zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H2 CommandList, Priority, Local Scoping, Direct Targets, Indirect & Stream-Out DrawAuto");
}

void TestH3PoolsResourcesParity(IDXGIFactory4 *, ID3D12Device *device)
{
	HGpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"dx12_h3_parity_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()));
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / L"d3dx.ini";

	auto reloadIni = [&](const std::string &content) {
		{
			std::ofstream f(iniPath, std::ios::binary | std::ios::trunc);
			f.write(content.data(), static_cast<std::streamsize>(content.size()));
		}
		HRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H3 reload INI");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	auto writeBin = [&](const std::wstring &rel, const void *data, size_t bytes) {
		std::ofstream f(dir / rel, std::ios::binary | std::ios::trunc);
		f.write(static_cast<const char *>(data), static_cast<std::streamsize>(bytes));
	};
	auto hex16 = [](uint64_t h) {
		char b[32];
		std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(h));
		return std::string(b);
	};
	auto hex8 = [](uint32_t h) {
		char b[16];
		std::snprintf(b, sizeof(b), "%08x", h);
		return std::string(b);
	};

	// --- Part A: Pure config/pool/resource metadata & unit-level production logic checks ---
	{
		// 1. ResourceConfigLooksLikeTexture supports .ico/.jxr/.wdp/.webp & 1D/3D/Cube/RWTexture*
		Bunny::ResourceConfig rc;
		for (const wchar_t *ext : { L"a.ico", L"b.jxr", L"c.wdp", L"d.webp", L"e.dds" }) {
			rc = {};
			rc.filename = ext;
			HRequire(DX12DdsTextureLoadUtils::ResourceConfigLooksLikeTexture(rc),
				"H3 ResourceConfigLooksLikeTexture recognizes image extension");
		}
		for (const wchar_t *ty : { L"Texture1D", L"Texture1DArray", L"Texture3D", L"TextureCube", L"TextureCubeArray",
			L"RWTexture1D", L"RWTexture1DArray", L"RWTexture2DArray", L"RWTexture3D" }) {
			rc = {};
			rc.type = ty;
			HRequire(DX12DdsTextureLoadUtils::ResourceConfigLooksLikeTexture(rc),
				"H3 ResourceConfigLooksLikeTexture recognizes texture type");
		}

		// 2. FileTexturePool: CopyMetadataFrom copies persistVariables, ExpireElements preserves Mixed, ReadProperty NaN vs FIFO missing
		Bunny::FileTexturePool srcPool;
		srcPool.size = 4;
		srcPool.indexType = Bunny::PoolIndexType::Ring;
		srcPool.persistVariables = true;
		srcPool.resetElementType = false;
		srcPool.keepAliveFrames = 2;
		srcPool.resetExpiredElements = true;
		srcPool.variableDefault = -3.0f;
		srcPool.InitializeIndexState();

		Bunny::FileTexturePool dstPool;
		dstPool.CopyMetadataFrom(srcPool);
		HRequire(dstPool.persistVariables, "H3 CopyMetadataFrom copies persistVariables");

		// Mixed slot survives ExpireElements without clobbering elementType to None
		dstPool.SwitchElementType(0, Bunny::PoolElementType::Resource);
		HRequire(dstPool.indexTable[0].elementType == Bunny::PoolElementType::Mixed, "H3 Mixed slot initialized");
		dstPool.PostponeExpiration(0, true, 1);
		dstPool.ExpireElements(10);
		HRequire(dstPool.indexTable[0].elementType == Bunny::PoolElementType::Mixed,
			"H3 ExpireElements preserves Mixed elementType");

		// ReadProperty(Variable) on Ring pool with NaN returns NaN, while FIFO missing key returns variableDefault
		const float nanVal = dstPool.ReadProperty(std::numeric_limits<float>::quiet_NaN(),
			MigotoCommandVmUtils::PoolProperty::Variable, 10, 1.0f / 60.0f);
		HRequire(std::isnan(nanVal), "H3 Ring pool ReadProperty(Variable, NaN) returns NaN");

		Bunny::FileTexturePool fifoPool;
		fifoPool.size = 2;
		fifoPool.indexType = Bunny::PoolIndexType::Fifo;
		fifoPool.variableDefault = -7.0f;
		fifoPool.allocateOnRead = false;
		fifoPool.InitializeIndexState();
		const float fifoMissing = fifoPool.ReadProperty(99.0f,
			MigotoCommandVmUtils::PoolProperty::Variable, 1, 1.0f / 60.0f);
		HRequire(fifoMissing == -7.0f, "H3 FIFO pool ReadProperty(Variable, missing) returns variableDefault");

		// 3. BuildViewContractSrvDesc supports Texture1D and Texture3D
		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
		D3D12_RESOURCE_DESC tex1dDesc{};
		tex1dDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		tex1dDesc.Width = 8;
		tex1dDesc.Height = 1;
		tex1dDesc.DepthOrArraySize = 2;
		tex1dDesc.MipLevels = 2;
		tex1dDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		tex1dDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> tex1d;
		HCheckHr(ctx.nativeDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &tex1dDesc,
			DX12ModTextureReadState, nullptr, IID_PPV_ARGS(&tex1d)), "H3 create tex1d");
		DX12LoadedResource lr1d{};
		lr1d.drawSrvTextureResource = tex1d.Get();
		lr1d.drawSrvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		DX12DescriptorSummary orig1d{};
		orig1d.hasResourceDesc = true;
		orig1d.resourceDesc = tex1dDesc;
		D3D12_SHADER_RESOURCE_VIEW_DESC out1d{};
		HRequire(DX12DrawTextureSrvViewUtils::BuildViewContractSrvDesc(&lr1d, orig1d, &out1d, nullptr) &&
			out1d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY && out1d.Texture1DArray.ArraySize == 2,
			"H3 BuildViewContractSrvDesc accepts Texture1DArray");

		D3D12_RESOURCE_DESC tex3dDesc{};
		tex3dDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		tex3dDesc.Width = 4;
		tex3dDesc.Height = 4;
		tex3dDesc.DepthOrArraySize = 4;
		tex3dDesc.MipLevels = 2;
		tex3dDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		tex3dDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> tex3d;
		HCheckHr(ctx.nativeDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &tex3dDesc,
			DX12ModTextureReadState, nullptr, IID_PPV_ARGS(&tex3d)), "H3 create tex3d");
		DX12LoadedResource lr3d{};
		lr3d.drawSrvTextureResource = tex3d.Get();
		lr3d.drawSrvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		DX12DescriptorSummary orig3d{};
		orig3d.hasResourceDesc = true;
		orig3d.resourceDesc = tex3dDesc;
		D3D12_SHADER_RESOURCE_VIEW_DESC out3d{};
		HRequire(DX12DrawTextureSrvViewUtils::BuildViewContractSrvDesc(&lr3d, orig3d, &out3d, nullptr) &&
			out3d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D && out3d.Texture3D.MipLevels == 2,
			"H3 BuildViewContractSrvDesc accepts Texture3D");
	}

	// --- Part B: Real WARP GPU end-to-end verification ---
	// 1. Write DDS files & initial buffer data
	WriteHSolidRgba8Dds(dir / L"red4.dds", 4, 4, 255, 0, 0, 255);
	WriteHSolidRgba8Dds(dir / L"green4.dds", 4, 4, 0, 255, 0, 255);
	const float seedWords[4] = { 10.0f, 20.0f, 30.0f, 40.0f };
	writeBin(L"seed16.bin", seedWords, sizeof(seedWords));

	// Shaders:
	// - VS with POSITION + COLOR (so vb0->ElementOffset(COLOR, 0) == 16 tests comma-in-parens Region!)
	const auto vsLayout = CompileHShader(
		"struct VSIn { float4 pos : POSITION0; float4 col : COLOR0; };\n"
		"struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
		"VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.col = i.col; return o; }\n",
		"main", "vs_5_0");
	// - PS reading cb0 + cb1 + t0 (Texture2D) + t1 (StructuredBuffer<uint>) + u0 (RWStructuredBuffer<uint>)
	const auto psMain = CompileHShader(
		"cbuffer CB0 : register(b0) { float4 c0; };\n"
		"cbuffer CB1 : register(b1) { float4 c1; };\n"
		"Texture2D<float4> tex0 : register(t0);\n"
		"StructuredBuffer<uint> bufSrv : register(t1);\n"
		"RWStructuredBuffer<uint> psUav : register(u1);\n"
		"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target {\n"
		"  uint dummy = bufSrv[0];\n"
		"  if (dummy == 0xFFFFFFFFu) psUav[0] = 1u;\n"
		"  return c0 + c1 + tex0.Load(int3(0,0,0)) * 0.0f + col * 0.0f;\n"
		"}\n",
		"main", "ps_5_0");
	// - PS sampling t0 directly (for rendering resolved MSAA, inline data texture, etc.)
	const auto psSampleT0 = CompileHShader(
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target {\n"
		"  return tex0.Load(int3(0,0,0));\n"
		"}\n",
		"main", "ps_5_0");
	// - PS passing vertex color (for testing ib/vb0 unless_null)
	const auto psVertCol = CompileHShader(
		"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return col; }\n",
		"main", "ps_5_0");
	// - CS adding initial data in u0 (RWStructuredBuffer<uint>) + reading cb0/cb1 -> writing to u1
	const auto csInitAdd = CompileHShader(
		"cbuffer CB0 : register(b0) { uint4 a0; };\n"
		"cbuffer CB1 : register(b1) { uint4 a1; };\n"
		"RWStructuredBuffer<uint> u0 : register(u0);\n"
		"RWStructuredBuffer<uint> u1 : register(u1);\n"
		"[numthreads(1,1,1)] void main() {\n"
		"  u0[0] = u0[0] + 100u;\n"
		"  u1[0] = a0.x + a1.x;\n"
		"}\n",
		"main", "cs_5_0");
	// - CS using AppendStructuredBuffer (u0) and ConsumeStructuredBuffer (u0 in second CS)
	const auto csAppend = CompileHShader(
		"AppendStructuredBuffer<uint> app : register(u0);\n"
		"[numthreads(1,1,1)] void main() {\n"
		"  app.Append(0x11110001u);\n"
		"  app.Append(0x22220002u);\n"
		"}\n",
		"main", "cs_5_0");
	const auto csConsume = CompileHShader(
		"ConsumeStructuredBuffer<uint> con : register(u0);\n"
		"RWStructuredBuffer<uint> outBuf : register(u1);\n"
		"[numthreads(1,1,1)] void main() {\n"
		"  outBuf[0] = con.Consume();\n"
		"  outBuf[1] = con.Consume();\n"
		"}\n",
		"main", "cs_5_0");
	// - Caller CS reading t0/t1 (StructuredBuffer<uint>) and writing u0 (RWStructuredBuffer<uint>)
	const auto csCallerRange = CompileHShader(
		"StructuredBuffer<uint> t0 : register(t0);\n"
		"StructuredBuffer<uint> t1 : register(t1);\n"
		"StructuredBuffer<uint> t2 : register(t2);\n"
		"StructuredBuffer<uint> t3 : register(t3);\n"
		"RWStructuredBuffer<uint> u0 : register(u0);\n"
		"[numthreads(1,1,1)] void main() {\n"
		"  u0[0] = t0[0] + t1[0] + (t2[0] & 0u) + (t3[0] & 0u);\n"
		"}\n",
		"main", "cs_5_0");

	writeBin(L"cs_init_add.cso", csInitAdd->GetBufferPointer(), csInitAdd->GetBufferSize());
	writeBin(L"cs_append.cso", csAppend->GetBufferPointer(), csAppend->GetBufferSize());
	writeBin(L"cs_consume.cso", csConsume->GetBufferPointer(), csConsume->GetBufferSize());

	const uint64_t psMainHash = DX12ModHashShaderBytecode(psMain->GetBufferPointer(), psMain->GetBufferSize());
	const uint64_t psSampleHash = DX12ModHashShaderBytecode(psSampleT0->GetBufferPointer(), psSampleT0->GetBufferSize());
	const uint64_t psVertColHash = DX12ModHashShaderBytecode(psVertCol->GetBufferPointer(), psVertCol->GetBufferSize());
	const uint64_t csCallerHash = DX12ModHashShaderBytecode(csCallerRange->GetBufferPointer(), csCallerRange->GetBufferSize());

	// Root signature for graphics:
	// param 0: CBV table b0..b1 (PIXEL)
	// param 1: SRV table t0..t1 (PIXEL)
	// param 2: UAV table u0 (PIXEL)
	D3D12_DESCRIPTOR_RANGE gfxRanges[3]{};
	gfxRanges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 0, 0 };
	gfxRanges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
	gfxRanges[2] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0 };
	D3D12_ROOT_PARAMETER gfxParams[3]{};
	for (int i = 0; i < 3; ++i) {
		gfxParams[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		gfxParams[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		gfxParams[i].DescriptorTable = { 1, &gfxRanges[i] };
	}
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 3, gfxParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> sigBlob, errBlob;
	HCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob), "H3 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H3 create gfx RS");

	D3D12_INPUT_ELEMENT_DESC inElems[2] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
	};
	auto makeGfxPso = [&](ID3DBlob *ps) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
		d.pRootSignature = gfxRs.Get();
		d.VS = { vsLayout->GetBufferPointer(), vsLayout->GetBufferSize() };
		d.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		d.InputLayout = { inElems, 2 };
		d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		d.SampleMask = UINT_MAX;
		d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		d.NumRenderTargets = 1;
		d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)), "H3 gfx PSO");
		return pso;
	};
	const auto psoMain = makeGfxPso(psMain.Get());
	const auto psoSample = makeGfxPso(psSampleT0.Get());
	const auto psoVertCol = makeGfxPso(psVertCol.Get());

	// Root signature for caller CS: t0..t3 + u0
	D3D12_DESCRIPTOR_RANGE csRanges[2]{};
	csRanges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 };
	csRanges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER csParams[2]{};
	for (int i = 0; i < 2; ++i) {
		csParams[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		csParams[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		csParams[i].DescriptorTable = { 1, &csRanges[i] };
	}
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 2, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	sigBlob.Reset();
	HCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob), "H3 cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "H3 create cs RS");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{ csRs.Get(), { csCallerRange->GetBufferPointer(), csCallerRange->GetBufferSize() } };
	ComPtr<ID3D12PipelineState> csPso;
	HCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "H3 cs PSO");

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
	uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;

	auto createDefaultBuf = [&](UINT64 bytes, D3D12_RESOURCE_FLAGS flags, const void *initData, D3D12_RESOURCE_STATES finalState) {
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = bytes;
		bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		bd.Flags = flags;
		ComPtr<ID3D12Resource> res;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res)), "H3 create def buf");
		if (initData)
			UploadHBufferBytes(ctx, res.Get(), initData, bytes, D3D12_RESOURCE_STATE_COMMON, finalState);
		return res;
	};

	// Geometry: full-screen triangle with green vertex color, plus IB {0, 1, 2}
	const float verts[24] = {
		-1.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
		-1.0f,  3.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
		 3.0f, -1.0f, 0.0f, 1.0f,   0.0f, 1.0f, 0.0f, 1.0f,
	};
	const uint32_t indices[3] = { 0u, 1u, 2u };
	const auto gameVb = createDefaultBuf(sizeof(verts), D3D12_RESOURCE_FLAG_NONE, verts, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	const auto gameIb = createDefaultBuf(sizeof(indices), D3D12_RESOURCE_FLAG_NONE, indices, D3D12_RESOURCE_STATE_INDEX_BUFFER);

	// Game CBVs (b0 = red {1,0,0,0}, b1 = blue {0,0,1,0})
	std::array<float, 64> cb0Vals{}; cb0Vals[0] = 1.0f; cb0Vals[3] = 1.0f;
	std::array<float, 64> cb1Vals{}; cb1Vals[2] = 1.0f;
	const auto gameCb0 = createDefaultBuf(256, D3D12_RESOURCE_FLAG_NONE, cb0Vals.data(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	const auto gameCb1 = createDefaultBuf(256, D3D12_RESOURCE_FLAG_NONE, cb1Vals.data(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);

	// Game buffer SRV (ps-t1) and UAV (ps-u1) and compute buffers
	const float srvBufWords[4] = { 101.0f, 102.0f, 103.0f, 104.0f };
	const float psUavWords[4] = { 201.0f, 202.0f, 203.0f, 204.0f };
	const float csUavInitWords[4] = { 301.0f, 302.0f, 303.0f, 304.0f };
	const uint32_t csSrc2Words[4] = { 500u, 0u, 0u, 0u };
	const uint32_t csSrc3Words[4] = { 700u, 0u, 0u, 0u };
	const uint32_t zeroWords[4] = { 0u, 0u, 0u, 0u };
	const auto gameSrvBuf = createDefaultBuf(16, D3D12_RESOURCE_FLAG_NONE, srvBufWords, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	const auto gamePsUavBuf = createDefaultBuf(16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, psUavWords, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const auto gameCsT0 = createDefaultBuf(16, D3D12_RESOURCE_FLAG_NONE, zeroWords, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	const auto gameCsT1 = createDefaultBuf(16, D3D12_RESOURCE_FLAG_NONE, zeroWords, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	const auto gameCsT2 = createDefaultBuf(16, D3D12_RESOURCE_FLAG_NONE, csSrc2Words, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	const auto gameCsT3 = createDefaultBuf(16, D3D12_RESOURCE_FLAG_NONE, csSrc3Words, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	const auto gameCsUav = createDefaultBuf(16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, csUavInitWords, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

	// Game RT + single-sample cyan texture + 2x MSAA yellow texture
	auto createTex2D = [&](UINT w, UINT h, UINT sampleCount, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initState) {
		D3D12_RESOURCE_DESC td{};
		td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = sampleCount;
		td.Flags = flags;
		ComPtr<ID3D12Resource> t;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &td,
			initState, nullptr, IID_PPV_ARGS(&t)), "H3 create tex2d");
		return t;
	};
	const auto rtMain = createTex2D(8, 8, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	const auto texSingle = createTex2D(4, 4, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	const auto texMsaa = createTex2D(4, 4, 2, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H3 rtvHeap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvMain = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvSingle{ rtvMain.ptr + rtvInc };
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvMsaa{ rtvMain.ptr + 2 * rtvInc };
	ctx.wrappedDevice->CreateRenderTargetView(rtMain.Get(), nullptr, rtvMain);
	ctx.wrappedDevice->CreateRenderTargetView(texSingle.Get(), nullptr, rtvSingle);
	ctx.wrappedDevice->CreateRenderTargetView(texMsaa.Get(), nullptr, rtvMsaa);

	// Clear texSingle to CYAN (0, 255, 255, 255) and texMsaa to YELLOW (255, 255, 0, 255).
	// Keep both in RENDER_TARGET between submissions so each draw recording transitions them
	// explicitly and DX12TextureTransitions observes their exact live states.
	{
		ctx.Reset();
		const float cyan[4] = { 0.0f, 1.0f, 1.0f, 1.0f };
		const float yellow[4] = { 1.0f, 1.0f, 0.0f, 1.0f };
		ctx.list->ClearRenderTargetView(rtvSingle, cyan, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtvMsaa, yellow, 0, nullptr);
		ctx.ExecuteAndWait();
	}

	// Compute real dHash of texSingle so FilterCyan matches it
	uint64_t singleDhash = 0;
	HRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texSingle.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_STATE_RENDER_TARGET, true, 0, true, &singleDhash), "H3 dhash texSingle");

	// Shader-visible heap:
	// 0: CBV gameCb0, 1: CBV gameCb1
	// 2: SRV texSingle, 3: SRV gameSrvBuf
	// 4: UAV gamePsUavBuf
	// 5: SRV texMsaa
	// 6..9: SRV gameCsT0..T3, 10: UAV gameCsUav
	D3D12_DESCRIPTOR_HEAP_DESC shDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 12, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> shHeap;
	HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&shDesc, IID_PPV_ARGS(&shHeap)), "H3 shHeap");
	const UINT shInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto cpuAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ shHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(idx) * shInc }; };
	auto gpuAt = [&](UINT idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{ shHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(idx) * shInc }; };

	D3D12_CONSTANT_BUFFER_VIEW_DESC cbvD{ gameCb0->GetGPUVirtualAddress(), 256 };
	ctx.wrappedDevice->CreateConstantBufferView(&cbvD, cpuAt(0));
	cbvD.BufferLocation = gameCb1->GetGPUVirtualAddress();
	ctx.wrappedDevice->CreateConstantBufferView(&cbvD, cpuAt(1));
	ctx.wrappedDevice->CreateShaderResourceView(texSingle.Get(), nullptr, cpuAt(2));

	D3D12_SHADER_RESOURCE_VIEW_DESC bufSrvD{};
	bufSrvD.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	bufSrvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	bufSrvD.Buffer.NumElements = 4;
	bufSrvD.Buffer.StructureByteStride = 4;
	ctx.wrappedDevice->CreateShaderResourceView(gameSrvBuf.Get(), &bufSrvD, cpuAt(3));

	D3D12_UNORDERED_ACCESS_VIEW_DESC bufUavD{};
	bufUavD.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	bufUavD.Buffer.NumElements = 4;
	bufUavD.Buffer.StructureByteStride = 4;
	ctx.wrappedDevice->CreateUnorderedAccessView(gamePsUavBuf.Get(), nullptr, &bufUavD, cpuAt(4));

	D3D12_SHADER_RESOURCE_VIEW_DESC msaaSrvD{};
	msaaSrvD.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	msaaSrvD.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
	msaaSrvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	ctx.wrappedDevice->CreateShaderResourceView(texMsaa.Get(), &msaaSrvD, cpuAt(5));

	ctx.wrappedDevice->CreateShaderResourceView(gameCsT0.Get(), &bufSrvD, cpuAt(6));
	ctx.wrappedDevice->CreateShaderResourceView(gameCsT1.Get(), &bufSrvD, cpuAt(7));
	ctx.wrappedDevice->CreateShaderResourceView(gameCsT2.Get(), &bufSrvD, cpuAt(8));
	ctx.wrappedDevice->CreateShaderResourceView(gameCsT3.Get(), &bufSrvD, cpuAt(9));
	ctx.wrappedDevice->CreateUnorderedAccessView(gameCsUav.Get(), nullptr, &bufUavD, cpuAt(10));

	// Compute IB hash for [TextureOverrideIbThis]
	const D3D12_INDEX_BUFFER_VIEW gameIbv{ gameIb->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R32_UINT };
	const D3D12_VERTEX_BUFFER_VIEW gameVbv{ gameVb->GetGPUVirtualAddress(), sizeof(verts), 32 };
	DX12BufferResourceSummary ibSummary{};
	HRequire(DX12ResolveBufferResourceByGpuVa(gameIbv.BufferLocation, gameIbv.SizeInBytes, &ibSummary), "H3 resolve IB");
	const uint32_t ibHash = DX12HashIaBufferContentView(
		gameIbv.BufferLocation, gameIbv.SizeInBytes, 0, DXGI_FORMAT_R32_UINT, 0);

	std::ostringstream ini;
	ini << "[Constants]\n"
		<< "global $stage = 0\n"
		<< "global $bcast0 = 0\n"
		<< "global $bcast2 = 0\n"
		<< "global $bcast_cleared = 99\n"
		<< "global $uav_pool_ps = 0\n"
		<< "global $uav_pool_cs = 0\n"
		<< "global $region_paren_val = 0\n"
		<< "global $region_from_pool = 0\n"
		<< "global $region_to_pool = 0\n"
		<< "global $region_from_this = 0\n"
		<< "global $region_from_srv = 0\n"
		<< "global $region_from_uav = 0\n"
		<< "global $copy_ib_val = 0\n"
		<< "global $copy_srv_val = 0\n"
		<< "global $copy_psuav_val = 0\n"
		<< "global $copy_ouav_val = 0\n"
		<< "global $ham_unbound_pool = 99\n"
		<< "global $ham_empty_pool_tgt = 99\n"
		<< "global $ham_empty_pool_arg = 99\n"
		<< "global $pool_ring_nan = 0\n"
		<< "global $cb_range_pool0 = 0\n"
		<< "global $cb_range_pool1 = 0\n"
		<< "global $cs_init_result = 0\n"
		<< "global $cs_cb_range_sum = 0\n"
		<< "global $append_out0 = 0\n"
		<< "global $append_out1 = 0\n"

		<< "[FilterCyan]\n"
		<< "match_dhash = " << hex16(singleDhash) << "\n"
		<< "match_format = R8G8B8A8_UNORM\n"

		// Seed buffer, empty alias, and custom CBVs
		<< "[ResourceSeedBuf]\n"
		<< "type = StructuredBuffer\n"
		<< "stride = 4\n"
		<< "filename = seed16.bin\n"
		<< "[ResourceNullAlias]\n"
		<< "[ResourceCbA]\n"
		<< "type = Buffer\n"
		<< "format = R32G32B32A32_UINT\n"
		<< "byte_width = 256\n"
		<< "data = R32_UINT 11 0 0 0\n"
		<< "[ResourceCbB]\n"
		<< "type = Buffer\n"
		<< "format = R32G32B32A32_UINT\n"
		<< "byte_width = 256\n"
		<< "data = R32_UINT 22 0 0 0\n"

		// RWStructuredBuffer with initial data= (must copy initial data into uavResource!)
		<< "[ResourceRwInit]\n"
		<< "type = RWStructuredBuffer\n"
		<< "stride = 4\n"
		<< "data = R32_UINT 42 7 0 0\n"
		<< "[ResourceCsCbSumOut]\n"
		<< "type = RWStructuredBuffer\n"
		<< "stride = 4\n"
		<< "byte_width = 16\n"

		// AppendStructuredBuffer / ConsumeStructuredBuffer with UAV counter
		<< "[ResourceAppendBuf]\n"
		<< "type = AppendStructuredBuffer\n"
		<< "stride = 4\n"
		<< "byte_width = 64\n"
		<< "[ResourceAppendReadOut]\n"
		<< "type = RWStructuredBuffer\n"
		<< "stride = 4\n"
		<< "byte_width = 16\n"

		// Inline data= on Texture2D (solid MAGENTA 2x2 RGBA8)
		<< "[ResourceInlineTex]\n"
		<< "type = Texture2D\n"
		<< "width = 2\n"
		<< "height = 2\n"
		<< "format = R8G8B8A8_UNORM\n"
		<< "data = R8G8B8A8_UNORM 1 0 1 1  1 0 1 1  1 0 1 1  1 0 1 1\n"

		// File-backed texture with bind_flags = render_target unordered_access
		<< "[ResourceFileRtUav]\n"
		<< "filename = red4.dds\n"
		<< "bind_flags = render_target unordered_access shader_resource\n"

		// Copy destination with bind_flags = render_target (for Copy override + reuse pool check)
		<< "[ResourceCopyWithRt]\n"
		<< "bind_flags = render_target shader_resource\n"

		// Persistent textures: Cube, CubeArray, 1DArray, mips=0 full chain, RTV 3D, DSV 2DArray
		<< "[ResourceCubeTex]\n"
		<< "type = TextureCube\n"
		<< "width = 4\n"
		<< "height = 4\n"
		<< "mips = 0\n"
		<< "format = R8G8B8A8_UNORM\n"
		<< "[ResourceCubeArrTex]\n"
		<< "type = TextureCubeArray\n"
		<< "width = 4\n"
		<< "height = 4\n"
		<< "array = 2\n"
		<< "format = R8G8B8A8_UNORM\n"
		<< "[Resource1DArrRw]\n"
		<< "type = RWTexture1DArray\n"
		<< "width = 8\n"
		<< "array = 3\n"
		<< "format = R32_UINT\n"
		<< "[ResourceRt3D]\n"
		<< "type = Texture3D\n"
		<< "width = 4\n"
		<< "height = 4\n"
		<< "depth = 2\n"
		<< "mips = 0\n"
		<< "format = R8G8B8A8_UNORM\n"
		<< "bind_flags = render_target shader_resource\n"
		<< "[ResourceDsArr]\n"
		<< "type = Texture2DArray\n"
		<< "width = 4\n"
		<< "height = 4\n"
		<< "array = 2\n"
		<< "format = D32_FLOAT\n"
		<< "bind_flags = depth_stencil\n"

		// Pools
		<< "[PoolBuf]\n"
		<< "type = StructuredBuffer\n"
		<< "stride = 4\n"
		<< "byte_width = 16\n"
		<< "pool_size = 3\n"
		<< "[PoolUavCap]\n"
		<< "type = RWStructuredBuffer\n"
		<< "stride = 4\n"
		<< "byte_width = 16\n"
		<< "pool_size = 3\n"
		<< "[PoolCb]\n"
		<< "type = Buffer\n"
		<< "byte_width = 256\n"
		<< "pool_size = 4\n"
		<< "[PoolMsaa]\n"
		<< "pool_size = 2\n"
		<< "[PoolRefTex]\n"
		<< "type = Texture2D\n"
		<< "pool_size = 2\n"
		<< "filename = green4.dds\n"
		<< "match_dhash = " << hex16(singleDhash) << "\n"
		<< "[PoolEmpty]\n"
		<< "type = Texture2D\n"
		<< "pool_size = 2\n"

		// Copy/Region destination buffers
		<< "[ResourceRegParen]\n"
		<< "[ResourceRegFromPool]\n"
		<< "[ResourceRegFromThis]\n"
		<< "[ResourceRegFromSrv]\n"
		<< "[ResourceRegFromUav]\n"
		<< "[ResourceCopyIb]\n"
		<< "[ResourceCopySrv]\n"
		<< "[ResourceCopyPsUav]\n"
		<< "[ResourceCopyOUav]\n"
		<< "[ResourceSingleResolve]\n"

		// Custom compute shaders
		<< "[CustomShaderInitAndCbRange]\n"
		<< "cs = cs_init_add.cso\n"
		<< "PoolCb[2] = ref ResourceCbA\n"
		<< "PoolCb[3] = ref ResourceCbB\n"
		<< "cs-cb[0:1] = ref PoolCb[2:3]\n"
		<< "cs-u0 = ResourceRwInit\n"
		<< "cs-u1 = ResourceCsCbSumOut\n"
		<< "dispatch = 1, 1, 1\n"

		<< "[CustomShaderAppendTest]\n"
		<< "cs = cs_append.cso\n"
		<< "cs-u0 = ResourceAppendBuf\n"
		<< "dispatch = 1, 1, 1\n"

		<< "[CustomShaderConsumeTest]\n"
		<< "cs = cs_consume.cso\n"
		<< "cs-u0 = ResourceAppendBuf\n"
		<< "cs-u1 = ResourceAppendReadOut\n"
		<< "dispatch = 1, 1, 1\n"

		// TextureOverride on IB to test `this->Region(...)`
		<< "[TextureOverrideIbThis]\n"
		<< "hash = " << hex8(ibHash) << "\n"
		<< "ResourceRegFromThis = this->Region(4, 8)\n"

		// Main graphics override (stage 1: GPU copies/regions/pools/custom shaders; stage 11: post-submit store readbacks)
		<< "[ShaderOverrideMain]\n"
		<< "hash = " << hex16(psMainHash) << "\n"
		<< "if $stage == 1\n"
		<< "  ResourceNullAlias = null\n"
		// 1. General pool broadcast PoolBuf[*] = copy ResourceSeedBuf
		<< "  PoolBuf[*] = copy ResourceSeedBuf\n"
		// 2. Pool[i] = ps-u1
		<< "  PoolUavCap[0] = copy ps-u1\n"
		// 3. ->Region with comma-in-parens, Pool source, Pool dest, this source, SRV/UAV buffer source
		<< "  ResourceRegParen = ResourceSeedBuf->Region(vb0->ElementOffset(COLOR, 0) - 12, 8)\n"
		<< "  ResourceRegFromPool = PoolBuf[0]->Region(8, 8)\n"
		<< "  PoolBuf[1] = ResourceSeedBuf->Region(12, 4)\n"
		<< "  checktextureoverride = ib\n"
		<< "  ResourceRegFromSrv = ps-t1->Region(4, 8)\n"
		<< "  ResourceRegFromUav = ps-u1->Region(4, 8)\n"
		// 4. Resource = copy ib / ps-t1 (buffer SRV) / ps-u1 / o-u1
		<< "  ResourceCopyIb = copy ib\n"
		<< "  ResourceCopySrv = copy ps-t1\n"
		<< "  ResourceCopyPsUav = copy ps-u1\n"
		<< "  ResourceCopyOUav = copy o-u1\n"
		// 5. CBV slot range <-> Pool range copy
		<< "  PoolCb[0:1] = ps-cb[0:1]\n"
		// 6. HammingDistance Pool unbound/empty fallback + Ring NaN read
		<< "  PoolRefTex[0] = null\n"
		<< "  $ham_unbound_pool = PoolRefTex[0]->HammingDistance(FilterCyan)\n"
		<< "  $ham_empty_pool_tgt = PoolEmpty[0]->HammingDistance(FilterCyan)\n"
		<< "  $ham_empty_pool_arg = ps-t0->HammingDistance(PoolEmpty[0])\n"
		<< "  $pool_ring_nan = $PoolBuf[0/0]\n"
		// 7. resolve_msaa on single-sample texture preserves prior destination (matching DX11 ResolveSubresource)
		<< "  ResourceSingleResolve = copy ps-t0\n"
		<< "  ResourceSingleResolve = resolve_msaa ps-t0\n"
		// 8. Copy with destination bind_flags = render_target
		<< "  ResourceCopyWithRt = copy ps-t0\n"
		// 9. Custom shaders: initial-data UAV + cs-cb[0:1] = ref PoolCb[2:3] + Append/Consume UAV counter
		<< "  run = CustomShaderInitAndCbRange\n"
		<< "  run = CustomShaderAppendTest\n"
		<< "  run = CustomShaderConsumeTest\n"
		<< "elif $stage == 11\n"
		// Read back GPU-copied buffers after Stage 1 submission completed, then test PoolBuf[*] = null
		<< "  store = $bcast0, PoolBuf[0], 1\n"
		<< "  store = $bcast2, PoolBuf[2], 3\n"
		<< "  store = $uav_pool_ps, PoolUavCap[0], 0\n"
		<< "  store = $uav_pool_cs, PoolUavCap[1], 3\n"
		<< "  store = $region_paren_val, ResourceRegParen, 0\n"
		<< "  store = $region_from_pool, ResourceRegFromPool, 0\n"
		<< "  store = $region_to_pool, PoolBuf[1], 0\n"
		<< "  store = $region_from_this, ResourceRegFromThis, 0\n"
		<< "  store = $region_from_srv, ResourceRegFromSrv, 0\n"
		<< "  store = $region_from_uav, ResourceRegFromUav, 0\n"
		<< "  store = $copy_ib_val, ResourceCopyIb, 2\n"
		<< "  store = $copy_srv_val, ResourceCopySrv, 2\n"
		<< "  store = $copy_psuav_val, ResourceCopyPsUav, 1\n"
		<< "  store = $copy_ouav_val, ResourceCopyOUav, 2\n"
		<< "  store = $cb_range_pool0, PoolCb[0], 0\n"
		<< "  store = $cb_range_pool1, PoolCb[1], 2\n"
		<< "  PoolBuf[*] = null\n"
		<< "  store = $bcast_cleared, PoolBuf[0], 0\n"
		<< "elif $stage == 2\n"
		// Stage 2: ps-t0 is 2x MSAA yellow -> PoolMsaa[0] = resolve_msaa ps-t0!
		<< "  PoolMsaa[0] = resolve_msaa ps-t0\n"
		<< "elif $stage == 5\n"
		// Stage 5: re-copy into ResourceCopyWithRt to verify texture reuse pool!
		<< "  ResourceCopyWithRt = copy ps-t0\n"
		<< "endif\n"

		// Sample override for rendering resolved MSAA, single-sample resolve, and inline data texture
		<< "[ShaderOverrideSample]\n"
		<< "hash = " << hex16(psSampleHash) << "\n"
		<< "if $stage == 3\n"
		<< "  ps-t0 = PoolMsaa[0]\n"
		<< "elif $stage == 4\n"
		<< "  ps-t0 = ResourceSingleResolve\n"
		<< "elif $stage == 6\n"
		<< "  ps-t0 = ResourceInlineTex\n"
		<< "endif\n"

		// Vertex color override for testing ib/vb0 unless_null
		<< "[ShaderOverrideUnlessNull]\n"
		<< "hash = " << hex16(psVertColHash) << "\n"
		<< "if $stage == 7\n"
		<< "  ib = unless_null ResourceNullAlias\n"
		<< "  vb0 = unless_null ResourceNullAlias\n"
		<< "endif\n"

		// Caller compute override testing cs-t[0:1] = cs-t[2:3] range zip AND PoolUavCap[1] = cs-u0!
		<< "[ShaderOverrideCallerCs]\n"
		<< "hash = " << hex16(csCallerHash) << "\n"
		<< "PoolUavCap[1] = copy cs-u0\n"
		<< "cs-t[0:1] = cs-t[2:3]\n";

	reloadIni(ini.str());

	const D3D12_VIEWPORT vp8{ 0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f };
	const D3D12_RECT sc8{ 0, 0, 8, 8 };
	const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

	auto transitionTex = [&](ID3D12Resource *res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
		ctx.list->ResourceBarrier(1, &b);
	};

	// Submit Stage 1: Main draw + Stage 2 MSAA resolve + Caller CS dispatch
	{
		ctx.Reset();
		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		transitionTex(texMsaa.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		transitionTex(gameIb.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		transitionTex(gameCb0.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		transitionTex(gameCb1.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		ID3D12DescriptorHeap *heaps[] = { shHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
		ctx.list->SetGraphicsRootDescriptorTable(1, gpuAt(2));
		ctx.list->SetGraphicsRootDescriptorTable(2, gpuAt(4));
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &gameVbv);
		ctx.list->IASetIndexBuffer(&gameIbv);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvMain, black, 0, nullptr);

		MigotoCommandVmUtils::SetGlobal(L"$stage", 1.0);
		ctx.list->SetPipelineState(psoMain.Get());
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		// Stage 2: bind 2x MSAA texMsaa at t0 and resolve_msaa into PoolMsaa[0]
		MigotoCommandVmUtils::SetGlobal(L"$stage", 2.0);
		ctx.list->SetGraphicsRootDescriptorTable(1, gpuAt(5));
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		// Caller CS dispatch: cs-t[0:1] = cs-t[2:3] (500 + 700 = 1200) + PoolUavCap[1] = copy cs-u0
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0, gpuAt(6));
		ctx.list->SetComputeRootDescriptorTable(1, gpuAt(10));
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->Dispatch(1, 1, 1);

		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
		transitionTex(texMsaa.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
		ctx.ExecuteAndWait();
	}

	// Stage 11: post-submit store readbacks on GPU-copied buffers + PoolBuf[*] = null clear check
	{
		ctx.Reset();
		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		ID3D12DescriptorHeap *heaps[] = { shHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
		ctx.list->SetGraphicsRootDescriptorTable(1, gpuAt(2));
		ctx.list->SetGraphicsRootDescriptorTable(2, gpuAt(4));
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &gameVbv);
		ctx.list->IASetIndexBuffer(&gameIbv);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
		MigotoCommandVmUtils::SetGlobal(L"$stage", 11.0);
		ctx.list->SetPipelineState(psoMain.Get());
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
		ctx.ExecuteAndWait();
	}

	// Verify ResourceCopyWithRt got ALLOW_RENDER_TARGET and capture its resource pointer for reuse test
	ID3D12Resource *firstCopyPtr = nullptr;
	{
		std::shared_ptr<const DX12TextureView> copyView;
		HRequire(DX12DrawTextureCaptureUtils::ReadNamedView(ctx.nativeDevice.Get(), nullptr, nullptr,
			L"ResourceCopyWithRt", copyView) == DX12NamedTextureResult::Resolved && copyView && copyView->resource,
			"H3 ResourceCopyWithRt captured");
		const auto d = copyView->resource->GetDesc();
		HRequire((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0,
			"H3 Copy applied destination bind_flags = render_target");
		firstCopyPtr = copyView->resource.Get();
	}

	// Clear ResourceCopyWithRt reference, retire deferred GPU refs across a completed frame boundary,
	// and run Stage 5 (after Reset drops retainedObjects) -> verify reuse pool!
	DX12DrawTextureCaptureUtils::Save(L"ResourceCopyWithRt", {}, DX12ModGetReloadGenerationFast());
	ctx.Reset();
	ctx.ExecuteAndWait();
	DX12ModRunPresentMaintenance();
	{
		ctx.Reset();
		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		ID3D12DescriptorHeap *heaps[] = { shHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
		ctx.list->SetGraphicsRootDescriptorTable(1, gpuAt(2));
		ctx.list->SetGraphicsRootDescriptorTable(2, gpuAt(4));
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &gameVbv);
		ctx.list->IASetIndexBuffer(&gameIbv);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
		MigotoCommandVmUtils::SetGlobal(L"$stage", 5.0);
		ctx.list->SetPipelineState(psoMain.Get());
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
		ctx.ExecuteAndWait();
	}
	{
		std::shared_ptr<const DX12TextureView> copyView2;
		HRequire(DX12DrawTextureCaptureUtils::ReadNamedView(ctx.nativeDevice.Get(), nullptr, nullptr,
			L"ResourceCopyWithRt", copyView2) == DX12NamedTextureResult::Resolved && copyView2 && copyView2->resource,
			"H3 ResourceCopyWithRt second copy captured");
		HRequire(copyView2->resource.Get() == firstCopyPtr,
			"H3 compatible texture copy reused pooled ID3D12Resource allocation");
	}

	// Render Stages 3 (resolved MSAA PoolMsaa[0] -> YELLOW), 4 (single-sample resolve -> CYAN),
	// 6 (inline data= texture -> MAGENTA), and 7 (ib/vb0 unless_null -> GREEN)!
	auto runRenderCheck = [&](int stageNum, ID3D12PipelineState *pso) {
		ctx.Reset();
		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		ID3D12DescriptorHeap *heaps[] = { shHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
		ctx.list->SetGraphicsRootDescriptorTable(1, gpuAt(2));
		ctx.list->SetGraphicsRootDescriptorTable(2, gpuAt(4));
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &gameVbv);
		ctx.list->IASetIndexBuffer(&gameIbv);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvMain, black, 0, nullptr);
		MigotoCommandVmUtils::SetGlobal(L"$stage", static_cast<double>(stageNum));
		ctx.list->SetPipelineState(pso);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		transitionTex(texSingle.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
		ctx.ExecuteAndWait();
		return ReadbackHTexturePixelRgba8(ctx, rtMain.Get(), 4, 4,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	};

	const auto pxMsaa = runRenderCheck(3, psoSample.Get());
	HRequire(pxMsaa[0] == 255 && pxMsaa[1] == 255 && pxMsaa[2] == 0 && pxMsaa[3] == 255,
		"H3 PoolMsaa[0] = resolve_msaa ps-t0 resolved 2x MSAA YELLOW texture");

	const auto pxSingleResolve = runRenderCheck(4, psoSample.Get());
	HRequire(pxSingleResolve[0] == 0 && pxSingleResolve[1] == 255 && pxSingleResolve[2] == 255 && pxSingleResolve[3] == 255,
		"H3 resolve_msaa on single-sample texture preserved prior destination (CYAN)");

	const auto pxInlineTex = runRenderCheck(6, psoSample.Get());
	HRequire(pxInlineTex[0] == 255 && pxInlineTex[1] == 0 && pxInlineTex[2] == 255 && pxInlineTex[3] == 255,
		"H3 inline data= on Texture2D uploaded and rendered MAGENTA");

	const auto pxUnlessNull = runRenderCheck(7, psoVertCol.Get());
	HRequire(pxUnlessNull[0] == 0 && pxUnlessNull[1] == 255 && pxUnlessNull[2] == 0 && pxUnlessNull[3] == 255,
		"H3 ib/vb0 = unless_null ResourceNullAlias preserved game IB/VB and rendered GREEN");

	// Verify file-backed texture bind_flags, Cube/CubeArray/1DArray/mips=0, RTV 3D, DSV 2DArray
	{
		std::shared_ptr<const DX12TextureView> fileView;
		HRequire(DX12DdsTextureLoadUtils::EnsureResidentTexture(ctx.nativeDevice.Get(), L"ResourceFileRtUav", false, &fileView) != nullptr &&
			fileView && fileView->resource, "H3 file-backed ResourceFileRtUav loaded");
		const auto fd = fileView->resource->GetDesc();
		HRequire((fd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ==
			(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
			"H3 file-backed texture honored bind_flags = render_target unordered_access");

		std::shared_ptr<const DX12TextureView> cubeView, cubeArrView, arr1dView;
		HRequire(EnsurePersistentRwTexture(ctx.nativeDevice.Get(), L"ResourceCubeTex", &cubeView) && cubeView &&
			cubeView->desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE &&
			cubeView->resource->GetDesc().DepthOrArraySize == 6 &&
			cubeView->resource->GetDesc().MipLevels == 3,
			"H3 TextureCube created 6 slices and mips=0 computed full chain (3 mips for 4x4)");
		HRequire(EnsurePersistentRwTexture(ctx.nativeDevice.Get(), L"ResourceCubeArrTex", &cubeArrView) && cubeArrView &&
			cubeArrView->desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY &&
			cubeArrView->resource->GetDesc().DepthOrArraySize == 12,
			"H3 TextureCubeArray array=2 created 12 slices (2 cubes)");
		HRequire(EnsurePersistentRwTexture(ctx.nativeDevice.Get(), L"Resource1DArrRw", &arr1dView) && arr1dView &&
			arr1dView->desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY &&
			arr1dView->resource->GetDesc().DepthOrArraySize == 3,
			"H3 RWTexture1DArray array=3 created Texture1DArray");

		ComPtr<ID3D12Resource> rt3dRes, dsArrRes;
		ComPtr<ID3D12DescriptorHeap> rt3dHeap, dsArrHeap;
		D3D12_CPU_DESCRIPTOR_HANDLE rt3dCpu{}, dsArrCpu{};
		D3D12_RESOURCE_STATES rt3dState{}, dsArrState{};
		HRequire(DX12EnsureNamedRenderTargetView(ctx.nativeDevice.Get(), L"ResourceRt3D", rt3dRes, rt3dCpu, rt3dHeap, rt3dState) &&
			rt3dRes && rt3dRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
			rt3dRes->GetDesc().DepthOrArraySize == 2 && rt3dRes->GetDesc().MipLevels == 3,
			"H3 DX12EnsureNamedRenderTargetView created Texture3D with mips=0 full chain");
		HRequire(DX12EnsureNamedDepthStencilView(ctx.nativeDevice.Get(), L"ResourceDsArr", dsArrRes, dsArrCpu, dsArrHeap, dsArrState) &&
			dsArrRes && dsArrRes->GetDesc().DepthOrArraySize == 2,
			"H3 DX12EnsureNamedDepthStencilView created Texture2DArray DSV");
	}

	// Verify GPU compute outputs:
	// 1. ResourceRwInit had initial data=42 copied into uavResource, CS added 100 -> 142!
	// 2. ResourceCsCbSumOut received 11 + 22 = 33 from cs-cb[0:1] = ref PoolCb[2:3]!
	// 3. ResourceAppendReadOut received LIFO/FIFO consumed values {0x11110001, 0x22220002} via Append/Consume UAV counter!
	// 4. gameCsUav received 500 + 700 = 1200 from caller CS cs-t[0:1] = cs-t[2:3] range zip!
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.h3GpuRead");
		ID3D12Resource *rwInitRes = gLoadedResources.contains(L"ResourceRwInit") ? gLoadedResources[L"ResourceRwInit"].uavResource : nullptr;
		ID3D12Resource *cbSumRes = gLoadedResources.contains(L"ResourceCsCbSumOut") ? gLoadedResources[L"ResourceCsCbSumOut"].uavResource : nullptr;
		ID3D12Resource *appBufCounter = gLoadedResources.contains(L"ResourceAppendBuf") ? gLoadedResources[L"ResourceAppendBuf"].uavCounterResource : nullptr;
		ID3D12Resource *appOutRes = gLoadedResources.contains(L"ResourceAppendReadOut") ? gLoadedResources[L"ResourceAppendReadOut"].uavResource : nullptr;
		ReleaseSRWLockShared(&gModLock);

		HRequire(rwInitRes && cbSumRes && appBufCounter && appOutRes, "H3 GPU compute UAV buffers & counter allocated");
		const auto rwInitBytes = ReadbackHBuffer(ctx, rwInitRes, 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		uint32_t rw0 = 0, rw1 = 0;
		std::memcpy(&rw0, rwInitBytes.data(), 4);
		std::memcpy(&rw1, rwInitBytes.data() + 4, 4);
		HRequire(rw0 == 142u && rw1 == 7u, "H3 EnsureResourceUavLocked copied initial data= (42, 7) and CS incremented to 142");

		const auto cbSumBytes = ReadbackHBuffer(ctx, cbSumRes, 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		uint32_t cbSum = 0;
		std::memcpy(&cbSum, cbSumBytes.data(), 4);
		HRequire(cbSum == 33u, "H3 cs-cb[0:1] = ref PoolCb[2:3] bound 11 and 22 (sum=33)");

		const auto appBytes = ReadbackHBuffer(ctx, appOutRes, 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		uint32_t a0 = 0, a1 = 0;
		std::memcpy(&a0, appBytes.data(), 4);
		std::memcpy(&a1, appBytes.data() + 4, 4);
		HRequire((a0 == 0x22220002u && a1 == 0x11110001u) || (a0 == 0x11110001u && a1 == 0x22220002u),
			"H3 AppendStructuredBuffer/ConsumeStructuredBuffer UAV counter appended & consumed both markers");

		const auto csRangeBytes = ReadbackHBuffer(ctx, gameCsUav.Get(), 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		uint32_t csSum = 0;
		std::memcpy(&csSum, csRangeBytes.data(), 4);
		HRequire(csSum == 1200u, "H3 caller CS cs-t[0:1] = cs-t[2:3] zipped range (500 + 700 = 1200)");
	}

	// Verify VM variable results from Stage 1 / Stage 11
	auto asU32 = [](double v) {
		const float f = static_cast<float>(v);
		uint32_t u = 0;
		std::memcpy(&u, &f, 4);
		return u;
	};
	MigotoCommandVmUtils::State vm;
	auto val = [&](const wchar_t *name) { return vm.Evaluate(name); };

	HRequire(std::fabs(val(L"$bcast0") - 20.0) < 1e-4 && std::fabs(val(L"$bcast2") - 40.0) < 1e-4,
		"H3 PoolBuf[*] = copy ResourceSeedBuf broadcast to all general pool slots");
	HRequire(std::fabs(val(L"$bcast_cleared") - 99.0) < 1e-4,
		"H3 PoolBuf[*] = null cleared general pool slots (store left sentinel 99 intact)");
	HRequire(std::fabs(val(L"$uav_pool_ps") - 201.0) < 1e-4 && std::fabs(val(L"$uav_pool_cs") - 304.0) < 1e-4,
		"H3 PoolUavCap[0] = ps-u1 and PoolUavCap[1] = cs-u0 captured live UAV buffers");
	HRequire(std::fabs(val(L"$region_paren_val") - 20.0) < 1e-4,
		"H3 ->Region(vb0->ElementOffset(COLOR, 0) - 12, 8) parsed comma inside parens");
	HRequire(std::fabs(val(L"$region_from_pool") - 30.0) < 1e-4, "H3 Resource = PoolBuf[0]->Region(8, 8)");
	HRequire(std::fabs(val(L"$region_to_pool") - 40.0) < 1e-4, "H3 PoolBuf[1] = ResourceSeedBuf->Region(12, 4)");
	HRequire(asU32(val(L"$region_from_this")) == 1u, "H3 Resource = this->Region(4, 8) inside IB TextureOverride");
	HRequire(std::fabs(val(L"$region_from_srv") - 102.0) < 1e-4, "H3 Resource = ps-t1->Region(4, 8) from buffer SRV");
	HRequire(std::fabs(val(L"$region_from_uav") - 202.0) < 1e-4, "H3 Resource = ps-u1->Region(4, 8) from buffer UAV");
	HRequire(asU32(val(L"$copy_ib_val")) == 2u, "H3 Resource = copy ib copied index buffer");
	HRequire(std::fabs(val(L"$copy_srv_val") - 103.0) < 1e-4, "H3 Resource = copy ps-t1 copied buffer SRV");
	HRequire(std::fabs(val(L"$copy_psuav_val") - 202.0) < 1e-4, "H3 Resource = copy ps-u1 copied pixel UAV");
	HRequire(std::fabs(val(L"$copy_ouav_val") - 203.0) < 1e-4, "H3 Resource = copy o-u1 copied output UAV");
	HRequire(std::fabs(val(L"$cb_range_pool0") - 1.0) < 1e-4 && std::fabs(val(L"$cb_range_pool1") - 1.0) < 1e-4,
		"H3 PoolCb[0:1] = ps-cb[0:1] copied CBV slot range into pool range");
	HRequire(val(L"$ham_unbound_pool") == -2.0, "H3 PoolRefTex[0] = null -> HammingDistance returns RESOURCE_NOT_FOUND (-2)");
	HRequire(val(L"$ham_empty_pool_tgt") == -2.0, "H3 empty PoolEmpty[0]->HammingDistance returns -2");
	HRequire(val(L"$ham_empty_pool_arg") == -1.0, "H3 ps-t0->HammingDistance(PoolEmpty[0]) returns UNKNOWN (-1)");
	HRequire(std::isnan(val(L"$pool_ring_nan")), "H3 $PoolBuf[0/0] returns NaN matching DX11");

	reloadIni("[Constants]\n");
	ctx.DumpDebugMessages();
	HRequire(ctx.debugErrorCount == 0, "H3 zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H3 Pools, Slot Ranges, Region, Resource Loading, UAV Counter & resolve_msaa Parity");
}

} // namespace

bool RunDx12ParityHAuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--h1-expressions-parity") == 0) {
		TestH1ExpressionsParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h2-commandlist-drawauto-parity") == 0) {
		TestH2CommandListDrawAutoParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h3-pools-resources-parity") == 0) {
		TestH3PoolsResourcesParity(factory, device);
		return true;
	}
	return false;
}

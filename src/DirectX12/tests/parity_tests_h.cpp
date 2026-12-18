#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "Presentation/DX12DeviceWindowHooks.h"
#include "Core/DX12Version.h"
#include "Runtime/DX12McpReadback.h"

#if defined(PROJECTBUNNY_DX12_AUDIT)
bool DX12NativeOverlayRasterizeGlyphForAudit(
	wchar_t ch, UINT *outWidth, UINT *outHeight, UINT *outNonZeroPixels);
#endif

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
		std::fflush(stderr);
		throw std::runtime_error(message ? message : "parity-h assertion failed");
	}
}

void HCheckHr(HRESULT hr, const char *message)
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "FAIL parity-h hr=0x%08lx: %s\n",
			static_cast<unsigned long>(hr), message ? message : "(null)");
		std::fflush(stderr);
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

// ===========================================================================
// Batch H4: [Rendering] cache_resource_data + L2 region CRC cache,
// auto_check_texture_slots (graphics + compute + dedup + skip + warning),
// track_implicit_index_buffers, track_texture_updates (0/1/2 + warning),
// 1D & 3D texture content hashing, WriteToSubresource / ResolveSubresource /
// Clear* / DiscardResource / WriteBufferImmediate invalidations,
// creation override fallback retry, override_vertex_count warning, typed UAV
// VLR expansion, CopyResource buffer width mismatch rewrite, CUSTOM heap
// match_cpu_access_flags, DHash gen-0 mip skipping + SRV mip range clamping +
// Live read policy, SnapshotOriginalTextures staleness, static BindHazards.
// ===========================================================================
void TestH4RenderingTrackingParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	HGpuContext ctx(device);

	const auto dir = std::filesystem::temp_directory_path() /
		("dx12_h4_parity_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto iniPath = dir / "d3dx.ini";

	auto loadIni = [&](const std::string &text, bool *outWarnings = nullptr) {
		std::ofstream(iniPath) << text;
		bool hasWarnings = false;
		bool hasErrors = false;
		HRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
			"H4 load INI");
		HRequire(!hasErrors, "H4 INI had no parse errors");
		if (outWarnings)
			*outWarnings = hasWarnings;
		DX12ModRefreshRuntimeStateAfterReload();
	};

	auto getGlobal = [](const wchar_t *name) -> double {
		std::unordered_map<std::wstring, double> g;
		MigotoCommandVmUtils::CopyGlobals(&g);
		const auto it = g.find(name);
		return it == g.end() ? -9999.0 : it->second;
	};

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };

	// --- Part 1: Static BindHazards warnings, override_vertex_count warning, invalid setting warnings ---
	{
		bool hasWarnings = false;
		loadIni(
			"[ResourceTex]\n"
			"type = Texture2D\nwidth = 4\nheight = 4\nformat = R8G8B8A8_UNORM\n"
			"[CommandListHazard]\n"
			"ps-t0 = ResourceTex\n"
			"o0 = ResourceTex\n",
			&hasWarnings);
		HRequire(hasWarnings, "H4 BindHazards emitted warning for simultaneous ps-t0 + o0 static resource ref");

		hasWarnings = false;
		loadIni(
			"[ResourceTex]\n"
			"type = Texture2D\nwidth = 4\nheight = 4\nformat = R8G8B8A8_UNORM\n"
			"[CommandListSafePhases]\n"
			"o0 = ResourceTex\n"
			"post ps-t0 = ResourceTex\n",
			&hasWarnings);
		HRequire(!hasWarnings, "H4 BindHazards allowed separate pre/post phases without false positive");

		hasWarnings = false;
		loadIni(
			"[TextureOverrideBadVlr]\n"
			"hash = 12345678\n"
			"override_vertex_count = 100\n",
			&hasWarnings);
		HRequire(hasWarnings, "H4 override_vertex_count without override_byte_stride emitted warning");

		hasWarnings = false;
		loadIni(
			"[Rendering]\n"
			"auto_check_texture_slots = bogus_slot\n",
			&hasWarnings);
		HRequire(hasWarnings, "H4 invalid auto_check_texture_slots token emitted warning");

		hasWarnings = false;
		loadIni(
			"[Rendering]\n"
			"track_texture_updates = 2\n",
			&hasWarnings);
		HRequire(!hasWarnings && DX12HotPathState::trackTextureUpdates.load() == 2,
			"H4 track_texture_updates=2 parsed without warning and stored 2");

		hasWarnings = false;
		loadIni(
			"[Rendering]\n"
			"track_texture_updates = 99\n",
			&hasWarnings);
		HRequire(hasWarnings, "H4 invalid track_texture_updates emitted warning");
	}

	// --- Part 2: 1D & 3D texture content hashing + track_texture_updates (0 vs 1) + WriteToSubresource ---
	{
		loadIni(
			"[Rendering]\n"
			"track_texture_updates = 1\n"
			"auto_check_texture_slots = ps-t0\n"
			"[TextureOverrideEnableTexHash]\n"
			"hash = deadbeef\n");

		auto makeUploadBuf = [&](UINT64 bytes, const void *srcData) {
			D3D12_RESOURCE_DESC bd{};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
			bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> b;
			HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&b)), "H4 upload buf");
			void *p = nullptr;
			HCheckHr(b->Map(0, nullptr, &p), "H4 map upload");
			std::memcpy(p, srcData, static_cast<size_t>(bytes));
			b->Unmap(0, nullptr);
			return b;
		};

		// Texture1D (Width=8, R8G8B8A8_UNORM)
		D3D12_RESOURCE_DESC d1{};
		d1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		d1.Width = 8; d1.Height = 1; d1.DepthOrArraySize = 1; d1.MipLevels = 1;
		d1.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d1.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> tex1d;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &d1,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex1d)), "H4 tex1d");
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp1{};
		UINT rows1 = 0; UINT64 rowBytes1 = 0, total1 = 0;
		device->GetCopyableFootprints(&d1, 0, 1, 0, &fp1, &rows1, &rowBytes1, &total1);
		std::vector<uint8_t> bytes1(static_cast<size_t>(total1), 0);
		for (UINT i = 0; i < 32; ++i) bytes1[i] = static_cast<uint8_t>(0x10 + i * 3);
		const auto up1 = makeUploadBuf(total1, bytes1.data());

		// Texture3D (4x4x2, R8G8B8A8_UNORM)
		D3D12_RESOURCE_DESC d3{};
		d3.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		d3.Width = 4; d3.Height = 4; d3.DepthOrArraySize = 2; d3.MipLevels = 1;
		d3.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d3.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> tex3d;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &d3,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex3d)), "H4 tex3d");
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp3{};
		UINT rows3 = 0; UINT64 rowBytes3 = 0, total3 = 0;
		device->GetCopyableFootprints(&d3, 0, 1, 0, &fp3, &rows3, &rowBytes3, &total3);
		std::vector<uint8_t> bytes3(static_cast<size_t>(total3), 0);
		const UINT64 slicePitch3 = static_cast<UINT64>(fp3.Footprint.RowPitch) * rows3;
		for (UINT z = 0; z < 2; ++z)
			for (UINT r = 0; r < rows3; ++r)
				for (UINT c = 0; c < rowBytes3; ++c)
					bytes3[static_cast<size_t>(z * slicePitch3 + r * fp3.Footprint.RowPitch + c)] =
						static_cast<uint8_t>(0x20 + z * 64 + r * 8 + c);
		const auto up3 = makeUploadBuf(total3, bytes3.data());

		// Texture2D for track_texture_updates 0 vs 1
		D3D12_RESOURCE_DESC d2{};
		d2.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d2.Width = 4; d2.Height = 4; d2.DepthOrArraySize = 1; d2.MipLevels = 1;
		d2.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d2.SampleDesc.Count = 1;
		d2.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> tex2d;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &d2,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex2d)), "H4 tex2d");
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp2{};
		UINT rows2 = 0; UINT64 rowBytes2 = 0, total2 = 0;
		device->GetCopyableFootprints(&d2, 0, 1, 0, &fp2, &rows2, &rowBytes2, &total2);
		std::vector<uint8_t> bytes2A(static_cast<size_t>(total2), 0x33);
		std::vector<uint8_t> bytes2B(static_cast<size_t>(total2), 0x77);
		const auto up2A = makeUploadBuf(total2, bytes2A.data());
		const auto up2B = makeUploadBuf(total2, bytes2B.data());

		{
			ctx.Reset();
			D3D12_TEXTURE_COPY_LOCATION dst1{ tex1d.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src1{ up1.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp1 } };
			ctx.list->CopyTextureRegion(&dst1, 0, 0, 0, &src1, nullptr);

			D3D12_TEXTURE_COPY_LOCATION dst3{ tex3d.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src3{ up3.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp3 } };
			ctx.list->CopyTextureRegion(&dst3, 0, 0, 0, &src3, nullptr);

			D3D12_TEXTURE_COPY_LOCATION dst2{ tex2d.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src2{ up2A.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp2 } };
			ctx.list->CopyTextureRegion(&dst2, 0, 0, 0, &src2, nullptr);
			ctx.ExecuteAndWait();
			DX12ReadbackPublishReady();
		}

		auto *raw1d = DX12WrapperRuntimeUtils::UnwrapResource(tex1d.Get());
		auto *raw3d = DX12WrapperRuntimeUtils::UnwrapResource(tex3d.Get());
		auto *raw2d = DX12WrapperRuntimeUtils::UnwrapResource(tex2d.Get());
		uint32_t expected1 = 0, expected3 = 0, expected2A = 0, expected2B = 0;
		HRequire(DX12TextureHashUtils::Texture1DTopMipHashFromRows(d1, bytes1.data(), rowBytes1, &expected1), "H4 exp 1d");
		HRequire(DX12TextureHashUtils::Texture3DTopMipHashFromSlices(d3, bytes3.data(), fp3.Footprint.RowPitch, slicePitch3, rowBytes3, rows3, &expected3), "H4 exp 3d");
		HRequire(DX12TextureHashUtils::Texture2DTopMipHashFromRows(d2, bytes2A.data(), fp2.Footprint.RowPitch, rowBytes2, rows2, &expected2A), "H4 exp 2dA");
		HRequire(DX12TextureHashUtils::Texture2DTopMipHashFromRows(d2, bytes2B.data(), fp2.Footprint.RowPitch, rowBytes2, rows2, &expected2B), "H4 exp 2dB");
		HRequire(expected2A != expected2B, "H4 2dA != 2dB");

		uint32_t actual1 = 0, actual3 = 0, actual2 = 0;
		HRequire(DX12TryGetTextureHash(raw1d, &actual1) && actual1 == expected1, "H4 Texture1D content hash published");
		HRequire(DX12TryGetTextureHash(raw3d, &actual3) && actual3 == expected3, "H4 Texture3D content hash published");
		HRequire(DX12TryGetTextureHash(raw2d, &actual2) && actual2 == expected2A, "H4 Texture2D initial hash published");

		// track_texture_updates = 0 must preserve initial hash on subsequent update
		loadIni(
			"[Rendering]\n"
			"track_texture_updates = 0\n"
			"auto_check_texture_slots = ps-t0\n"
			"[TextureOverrideEnableTexHash]\n"
			"hash = deadbeef\n");
		{
			ctx.Reset();
			D3D12_TEXTURE_COPY_LOCATION dst2{ tex2d.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src2{ up2B.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp2 } };
			ctx.list->CopyTextureRegion(&dst2, 0, 0, 0, &src2, nullptr);
			ctx.ExecuteAndWait();
			DX12ReadbackPublishReady();
		}
		actual2 = 0;
		HRequire(DX12TryGetTextureHash(raw2d, &actual2) && actual2 == expected2A,
			"H4 track_texture_updates=0 preserved initial Texture2D hash on update");

		// track_texture_updates = 1 must rehash on subsequent update
		loadIni(
			"[Rendering]\n"
			"track_texture_updates = 1\n"
			"auto_check_texture_slots = ps-t0\n"
			"[TextureOverrideEnableTexHash]\n"
			"hash = deadbeef\n");
		{
			ctx.Reset();
			D3D12_TEXTURE_COPY_LOCATION dst2{ tex2d.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src2{ up2B.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp2 } };
			ctx.list->CopyTextureRegion(&dst2, 0, 0, 0, &src2, nullptr);
			ctx.ExecuteAndWait();
			DX12ReadbackPublishReady();
		}
		actual2 = 0;
		HRequire(DX12TryGetTextureHash(raw2d, &actual2) && actual2 == expected2B,
			"H4 track_texture_updates=1 updated Texture2D hash on copy");

		// ClearRenderTargetView invalidates texture hash when track_texture_updates=1
		D3D12_DESCRIPTOR_HEAP_DESC rtvHDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHDesc, IID_PPV_ARGS(&rtvHeap)), "H4 rtvHeap");
		const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(tex2d.Get(), nullptr, rtvHandle);
		{
			ctx.Reset();
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { tex2d.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET };
			ctx.list->ResourceBarrier(1, &b);
			const float clr[4] = { 1, 0, 0, 1 };
			ctx.list->ClearRenderTargetView(rtvHandle, clr, 0, nullptr);
			ctx.ExecuteAndWait();
		}
		HRequire(!DX12TryGetTextureHash(raw2d, &actual2), "H4 ClearRenderTargetView invalidated texture hash");

		// CUSTOM heap texture WriteToSubresource + match_cpu_access_flags = +read +write
		D3D12_HEAP_PROPERTIES customHeap{};
		customHeap.Type = D3D12_HEAP_TYPE_CUSTOM;
		customHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
		customHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
		loadIni(
			"[Rendering]\n"
			"track_texture_updates = 1\n"
			"auto_check_texture_slots = ps-t0\n"
			"[TextureOverrideCustomTexDenyRead]\n"
			"match_type = Texture2D\n"
			"match_usage = staging\n"
			"match_cpu_access_flags = +read +write\n"
			"match_width = 4\n"
			"match_height = 4\n"
			"deny_cpu_read = 1\n");
		D3D12_RESOURCE_DESC dCustom = d2;
		dCustom.Flags = D3D12_RESOURCE_FLAG_NONE;
		ComPtr<ID3D12Resource> customTex;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&customHeap, D3D12_HEAP_FLAG_NONE, &dCustom,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&customTex)), "H4 custom tex");
		std::vector<uint8_t> customPixels(64, 0x5A);
		HCheckHr(customTex->WriteToSubresource(0, nullptr, customPixels.data(), 16, 64), "H4 WriteToSubresource full");
		uint32_t expectedCustom = 0, actualCustom = 0;
		HRequire(DX12TextureHashUtils::Texture2DTopMipHashFromRows(dCustom, customPixels.data(), 16, 16, 4, &expectedCustom),
			"H4 exp custom");
		auto *rawCustom = DX12WrapperRuntimeUtils::UnwrapResource(customTex.Get());
		HRequire(DX12TryGetTextureHash(rawCustom, &actualCustom) && actualCustom == expectedCustom,
			"H4 WriteToSubresource published texture hash");
		// deny_cpu_read matched CUSTOM WRITE_BACK staging texture via match_cpu_access_flags = +read +write
		std::vector<uint8_t> readBackBuf(64, 0);
		HRequire(customTex->ReadFromSubresource(readBackBuf.data(), 16, 64, 0, nullptr) == E_ACCESSDENIED,
			"H4 match_usage=staging + match_cpu_access_flags=+read +write matched CUSTOM texture deny_cpu_read");
		// Partial WriteToSubresource invalidates hash
		D3D12_BOX partialBox{ 0, 0, 0, 2, 2, 1 };
		HCheckHr(customTex->WriteToSubresource(0, &partialBox, customPixels.data(), 8, 16), "H4 WriteToSubresource partial");
		HRequire(!DX12TryGetTextureHash(rawCustom, &actualCustom), "H4 partial WriteToSubresource invalidated texture hash");
	}

	// --- Part 3: Typed buffer UAV VLR expansion, CopyResource buffer width mismatch, creation fallback retry ---
	{
		loadIni(
			"[TextureOverrideTypedVlr]\n"
			"match_type = Buffer\n"
			"match_byte_width = 64\n"
			"override_byte_stride = 16\n"
			"override_vertex_count = 16\n"
			"uav_byte_stride = 16\n");
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = 64; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
		bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> expandedDst;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&expandedDst)), "H4 VLR expanded dst");
		HRequire(expandedDst->GetDesc().Width == 256, "H4 VLR resized 64B buffer to 16*16=256B");

		// Typed buffer UAV (StructureByteStride=0, Format=R32G32B32A32_FLOAT -> 16B stride) must expand NumElements!
		D3D12_UNORDERED_ACCESS_VIEW_DESC typedUav{};
		typedUav.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		typedUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		typedUav.Buffer.FirstElement = 0;
		typedUav.Buffer.NumElements = 4;
		typedUav.Buffer.StructureByteStride = 0;
		auto *rawExpanded = DX12WrapperRuntimeUtils::UnwrapResource(expandedDst.Get());
		HRequire(DX12ModAdjustUavDesc(rawExpanded, &typedUav, "H4_typed_uav") && typedUav.Buffer.NumElements == 16,
			"H4 DX12ModAdjustUavDesc expanded typed buffer UAV NumElements via DxgiFormatSize");

		// CopyResource between unresized 64B UPLOAD src and VLR-resized 256B DEFAULT dst must rewrite to CopyBufferRegion!
		D3D12_RESOURCE_DESC srcBd = bd;
		srcBd.Flags = D3D12_RESOURCE_FLAG_NONE;
		ComPtr<ID3D12Resource> smallSrc;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &srcBd,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&smallSrc)), "H4 small src");
		HRequire(smallSrc->GetDesc().Width == 64, "H4 upload buffer kept 64B width (default usage rule did not match upload)");
		uint32_t srcWords[16]{};
		for (uint32_t i = 0; i < 16; ++i) srcWords[i] = 0xCAFE0000u + i;
		void *mapped = nullptr;
		HCheckHr(smallSrc->Map(0, nullptr, &mapped), "H4 map smallSrc");
		std::memcpy(mapped, srcWords, sizeof(srcWords));
		smallSrc->Unmap(0, nullptr);

		D3D12_RESOURCE_DESC rbBd = srcBd;
		rbBd.Width = 256;
		D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
		ComPtr<ID3D12Resource> rbBuf;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbBd,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)), "H4 rbBuf");
		{
			ctx.Reset();
			ctx.list->CopyResource(expandedDst.Get(), smallSrc.Get());
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { expandedDst.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b);
			ctx.list->CopyBufferRegion(rbBuf.Get(), 0, expandedDst.Get(), 0, 64);
			ctx.ExecuteAndWait();
		}
		void *rbPtr = nullptr;
		HCheckHr(rbBuf->Map(0, nullptr, &rbPtr), "H4 map rbBuf");
		uint32_t readWords[16]{};
		std::memcpy(readWords, rbPtr, sizeof(readWords));
		rbBuf->Unmap(0, nullptr);
		HRequire(readWords[0] == 0xCAFE0000u && readWords[15] == 0xCAFE000Fu,
			"H4 CopyResource width mismatch rewrote to CopyBufferRegion(min width) cleanly");

		// Creation override fallback retry when modified desc fails creation (BC1_UNORM on non-block-aligned 7x5 with ALLOW_RENDER_TARGET).
		// Verify zero debug errors prior to the deliberate invalid-override attempt, then filter out only the
		// single expected D3D12_MESSAGE_ID_CREATERESOURCE_INVALIDFORMAT emitted during the failed first try.
		ctx.DumpDebugMessages();
		HRequire(ctx.debugErrorCount == 0, "H4 zero D3D12 Debug Layer errors before creation fallback test");
		loadIni(
			"[TextureOverrideInvalidFormat]\n"
			"match_type = Texture2D\n"
			"match_width = 7\n"
			"match_height = 5\n"
			"format = BC1_UNORM\n");
		ComPtr<ID3D12InfoQueue> fallbackIq;
		const bool hasFallbackIq = SUCCEEDED(ctx.nativeDevice.As(&fallbackIq)) && fallbackIq;
		if (hasFallbackIq) {
			D3D12_MESSAGE_ID denyIds[] = {
				D3D12_MESSAGE_ID_CREATERESOURCE_INVALIDFORMAT,
				static_cast<D3D12_MESSAGE_ID>(599) // CREATERESOURCE_INVALIDFORMAT for ALLOW_RENDER_TARGET
			};
			D3D12_INFO_QUEUE_FILTER filter{};
			filter.DenyList.NumIDs = _countof(denyIds);
			filter.DenyList.pIDList = denyIds;
			fallbackIq->PushStorageFilter(&filter);
		}
		D3D12_RESOURCE_DESC td{};
		td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		td.Width = 7; td.Height = 5; td.DepthOrArraySize = 1; td.MipLevels = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
		td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> fallbackTex;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &td,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&fallbackTex)),
			"H4 creation override fallback retry succeeded with original pDesc");
		if (hasFallbackIq)
			fallbackIq->PopStorageFilter();
		const D3D12_RESOURCE_DESC gotDesc = fallbackTex->GetDesc();
		HRequire(gotDesc.Width == 7 && gotDesc.Height == 5 && gotDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM,
			"H4 fallback created texture with original 7x5 R8G8B8A8_UNORM desc");
	}

	// --- Part 4: DHash gen-0 unuploaded mip skipping, SRV mip range clamping, and Live read policy ---
	{
		DX12DHashSetActive(true);
		DX12DHashClearCache();

		D3D12_RESOURCE_DESC mipDesc{};
		mipDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		mipDesc.Width = 32; mipDesc.Height = 32; mipDesc.DepthOrArraySize = 1; mipDesc.MipLevels = 2;
		mipDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; mipDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> mipTex;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &mipDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mipTex)), "H4 mipTex");

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2]{};
		UINT rows[2]{}; UINT64 rowBytes[2]{}; UINT64 totalBytes = 0;
		device->GetCopyableFootprints(&mipDesc, 0, 2, 0, fp, rows, rowBytes, &totalBytes);

		D3D12_RESOURCE_DESC upDesc{};
		upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		upDesc.Width = totalBytes; upDesc.Height = 1; upDesc.DepthOrArraySize = 1; upDesc.MipLevels = 1;
		upDesc.SampleDesc.Count = 1; upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> upBufA, upBufB;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBufA)), "H4 mip upA");
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBufB)), "H4 mip upB");

		// Pattern A (horizontal gradient L->R bright) on mip 0; Pattern B (reversed R->L bright) on mip 1
		auto fillMipPattern = [&](ID3D12Resource *buf, bool invertMip0, bool invertMip1) {
			uint8_t *p = nullptr;
			HCheckHr(buf->Map(0, nullptr, reinterpret_cast<void **>(&p)), "H4 map mip up");
			std::memset(p, 0, static_cast<size_t>(totalBytes));
			for (UINT m = 0; m < 2; ++m) {
				const UINT w = 32u >> m;
				const UINT h = 32u >> m;
				const bool inv = (m == 0) ? invertMip0 : invertMip1;
				for (UINT y = 0; y < h; ++y) {
					uint8_t *rowPtr = p + fp[m].Offset + y * fp[m].Footprint.RowPitch;
					for (UINT x = 0; x < w; ++x) {
						const uint8_t v = static_cast<uint8_t>(inv ? ((w - 1 - x) * 255 / (w - 1)) : (x * 255 / (w - 1)));
						rowPtr[x * 4 + 0] = v;
						rowPtr[x * 4 + 1] = v;
						rowPtr[x * 4 + 2] = v;
						rowPtr[x * 4 + 3] = 255;
					}
				}
			}
			buf->Unmap(0, nullptr);
		};
		fillMipPattern(upBufA.Get(), false, true);
		fillMipPattern(upBufB.Get(), true, false);

		// Upload ONLY mip 1 first (mip 0 remains unuploaded gen 0!)
		{
			ctx.Reset();
			D3D12_TEXTURE_COPY_LOCATION dst{ mipTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 1 } };
			D3D12_TEXTURE_COPY_LOCATION src{ upBufA.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp[1] } };
			ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { mipTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
			ctx.list->ResourceBarrier(1, &b);
			ctx.ExecuteAndWait();
		}

		// With mip 0 still gen 0, preferMipSize=0 must skip gen-0 mip 0 and sample mip 1 (inverted R->L gradient -> all 1s = ~0ULL)!
		uint64_t hashOnlyMip1 = 0;
		HRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, true, &hashOnlyMip1), "H4 dhash only mip1");
		HRequire(hashOnlyMip1 == UINT64_MAX,
			"H4 DHash skipped gen-0 unuploaded mip 0 and sampled uploaded mip 1 (R->L gradient = 0xffffffffffffffff)");

		// Now upload mip 0 (L->R gradient = all 0s -> thermometer fallback != UINT64_MAX)
		{
			ctx.Reset();
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition = { mipTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST };
			ctx.list->ResourceBarrier(1, &toCopy);
			D3D12_TEXTURE_COPY_LOCATION dst{ mipTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src{ upBufA.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp[0] } };
			ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			D3D12_RESOURCE_BARRIER toSrv = toCopy;
			std::swap(toSrv.Transition.StateBefore, toSrv.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &toSrv);
			ctx.ExecuteAndWait();
		}

		// Clamping SRV mip range: (mostDetailedMip=1, mipLevels=1) gives mip 1 (R->L), (mostDetailedMip=0, mipLevels=1) gives mip 0 (L->R).
		// Query (1, 1) first so (0, 1) remains the active cached key before the subsequent mip 0 update.
		uint64_t hashMip0 = 0, hashMip1Clamped = 0;
		HRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, true, &hashMip1Clamped, 1, 1), "H4 dhash mip1 clamped");
		HRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, true, &hashMip0, 0, 1), "H4 dhash mip0 clamped");
		HRequire(hashMip0 != UINT64_MAX && hashMip1Clamped == UINT64_MAX,
			"H4 DHash SRV mip range clamping distinguished mip 0 vs mip 1");

		// Update mip 0 to inverted pattern (upBufB); with allowRehash=false, Cached returns old hashMip0 while Live returns UINT64_MAX!
		{
			ctx.Reset();
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition = { mipTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST };
			ctx.list->ResourceBarrier(1, &toCopy);
			D3D12_TEXTURE_COPY_LOCATION dst{ mipTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src{ upBufB.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp[0] } };
			ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			D3D12_RESOURCE_BARRIER toSrv = toCopy;
			std::swap(toSrv.Transition.StateBefore, toSrv.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &toSrv);
			ctx.ExecuteAndWait();
		}
		// Seed cache at (0, 1) with hashMip0 first? Already seeded above; now verify Cached vs Live with allowRehash=false
		uint64_t cachedHash = 0, liveHash = 0;
		HRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &cachedHash, 0, 1, DX12DHashReadPolicy::Cached),
			"H4 dhash Cached");
		HRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), mipTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &liveHash, 0, 1, DX12DHashReadPolicy::Live),
			"H4 dhash Live");
		HRequire(cachedHash == hashMip0 && liveHash == UINT64_MAX,
			"H4 DX12DHashReadPolicy::Live bypassed cache while Cached preserved stale value with allowRehash=0");
	}

	// --- Part 5: cache_resource_data granularity + L2 region CRC cache + WriteBufferImmediate/ClearUAV/Discard invalidation,
	//             auto_check_texture_slots (graphics + compute + dedup + skip), and track_implicit_index_buffers ---
	{
		// Compile simple VS, PS (reads t0 StructuredBuffer + u1 RWStructuredBuffer), and CS (reads t0 StructuredBuffer + u0 RWStructuredBuffer)
		const auto vsBlob = CompileHShader(
			"struct VSOut { float4 pos : SV_Position; };\n"
			"VSOut main(uint id : SV_VertexID) {\n"
			"  VSOut o; o.pos = float4((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0, 0.0, 1.0); return o;\n"
			"}\n", "main", "vs_5_0");
		const auto psBlob = CompileHShader(
			"StructuredBuffer<uint> T0 : register(t0);\n"
			"RWStructuredBuffer<uint> U1 : register(u1);\n"
			"float4 main() : SV_Target0 { U1[0] = T0[0]; return float4(1, 0, 0, 1); }\n", "main", "ps_5_0");
		const auto ps2Blob = CompileHShader(
			"StructuredBuffer<uint> T0 : register(t0);\n"
			"RWStructuredBuffer<uint> U1 : register(u1);\n"
			"float4 main() : SV_Target0 { U1[0] = T0[0] + 1u; return float4(0, 1, 0, 1); }\n", "main", "ps_5_0");
		const auto csBlob = CompileHShader(
			"StructuredBuffer<uint> T0 : register(t0);\n"
			"RWStructuredBuffer<uint> U0 : register(u0);\n"
			"[numthreads(1,1,1)] void main() { U0[0] = T0[0]; }\n", "main", "cs_5_0");

		const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
		const uint64_t ps2Hash = DX12ModHashShaderBytecode(ps2Blob->GetBufferPointer(), ps2Blob->GetBufferSize());

		D3D12_DESCRIPTOR_RANGE gfxRanges[2]{};
		gfxRanges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		gfxRanges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 1 };
		D3D12_ROOT_PARAMETER gfxParam{};
		gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		gfxParam.DescriptorTable = { 2, gfxRanges };
		gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 1, &gfxParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		ComPtr<ID3DBlob> rsBlob, rsErr;
		HCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H4 ser gfx rs");
		ComPtr<ID3D12RootSignature> gfxRs;
		HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "H4 gfx rs");

		D3D12_DESCRIPTOR_RANGE csRanges[2]{};
		csRanges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		csRanges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 };
		D3D12_ROOT_PARAMETER csParam{};
		csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		csParam.DescriptorTable = { 2, csRanges };
		csParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		rsBlob.Reset();
		HCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H4 ser cs rs");
		ComPtr<ID3D12RootSignature> csRs;
		HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "H4 cs rs");

		auto makeGfxPso = [&](ID3DBlob *ps) {
			D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
			pd.pRootSignature = gfxRs.Get();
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
			HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H4 gfx pso");
			return pso;
		};
		const auto gfxPso1 = makeGfxPso(psBlob.Get());
		const auto gfxPso2 = makeGfxPso(ps2Blob.Get());

		D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
		cpd.pRootSignature = csRs.Get();
		cpd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
		ComPtr<ID3D12PipelineState> csPso;
		HCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso)), "H4 cs pso");

		// Buffers: VB (16B), IB (16B), SRV buf (16B), UAV buf (16B), SO buf (16B), CS SRV buf (16B), CS UAV buf (16B)
		auto makePopulatedBuf = [&](const uint32_t (&words)[4], D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
			D3D12_RESOURCE_DESC bd{};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = 16; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
			bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			bd.Flags = flags;
			ComPtr<ID3D12Resource> res;
			HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&res)), "H4 def buf");
			bd.Flags = D3D12_RESOURCE_FLAG_NONE;
			ComPtr<ID3D12Resource> up;
			HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up)), "H4 up buf");
			void *p = nullptr;
			HCheckHr(up->Map(0, nullptr, &p), "H4 map up");
			std::memcpy(p, words, sizeof(words));
			up->Unmap(0, nullptr);
			ctx.Reset();
			ctx.list->CopyBufferRegion(res.Get(), 0, up.Get(), 0, 16);
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { res.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, state };
			ctx.list->ResourceBarrier(1, &b);
			ctx.ExecuteAndWait();
			DX12CacheBufferContent(DX12WrapperRuntimeUtils::UnwrapResource(res.Get()), words, sizeof(words));
			return res;
		};
		const uint32_t vbWords[4] = { 11, 22, 33, 44 };
		const uint32_t ibWords[4] = { 0, 1, 2, 0 };
		const uint32_t srvWords[4] = { 101, 102, 103, 104 };
		const uint32_t uavWords[4] = { 201, 202, 203, 204 };
		const uint32_t soWords[4] = { 301, 302, 303, 304 };
		const uint32_t csSrvWords[4] = { 401, 402, 403, 404 };
		const auto vbBuf = makePopulatedBuf(vbWords, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		const auto ibBuf = makePopulatedBuf(ibWords, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		const auto srvBuf = makePopulatedBuf(srvWords, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		const auto uavBuf = makePopulatedBuf(uavWords, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		const auto soBuf = makePopulatedBuf(soWords, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_STREAM_OUT);
		const uint32_t zeroWords[4] = { 0, 0, 0, 0 };
		const auto soCountBuf = makePopulatedBuf(zeroWords, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_STREAM_OUT);
		const auto csSrvBuf = makePopulatedBuf(csSrvWords, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		const auto csUavBuf = makePopulatedBuf(uavWords, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 4; rtDesc.Height = 4; rtDesc.DepthOrArraySize = 1; rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtDesc.SampleDesc.Count = 1;
		rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> rtTex;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)), "H4 rtTex");
		D3D12_DESCRIPTOR_HEAP_DESC rtvHD{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvH;
		HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHD, IID_PPV_ARGS(&rtvH)), "H4 rtvH");
		const auto rtvCpu = rtvH->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvCpu);

		D3D12_DESCRIPTOR_HEAP_DESC shD{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> shH;
		HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&shD, IID_PPV_ARGS(&shH)), "H4 shH");
		const UINT shInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		auto cpuAt = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{ shH->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * shInc }; };
		auto gpuAt = [&](UINT i) { return D3D12_GPU_DESCRIPTOR_HANDLE{ shH->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * shInc }; };

		D3D12_SHADER_RESOURCE_VIEW_DESC srvD{};
		srvD.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvD.Buffer.NumElements = 4; srvD.Buffer.StructureByteStride = 4;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavD{};
		uavD.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavD.Buffer.NumElements = 4; uavD.Buffer.StructureByteStride = 4;

		D3D12_SHADER_RESOURCE_VIEW_DESC csSrvD = srvD;
		csSrvD.Buffer.NumElements = 3; // Distinct descriptor hash from srvBuf (4 elements)

		ctx.wrappedDevice->CreateShaderResourceView(srvBuf.Get(), &srvD, cpuAt(0));
		ctx.wrappedDevice->CreateUnorderedAccessView(uavBuf.Get(), nullptr, &uavD, cpuAt(1));
		ctx.wrappedDevice->CreateShaderResourceView(csSrvBuf.Get(), &csSrvD, cpuAt(2));
		ctx.wrappedDevice->CreateUnorderedAccessView(csUavBuf.Get(), nullptr, &uavD, cpuAt(3));

		const D3D12_VERTEX_BUFFER_VIEW vbv{ vbBuf->GetGPUVirtualAddress(), 16, 4 };
		const D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), 16, DXGI_FORMAT_R32_UINT };
		const D3D12_STREAM_OUTPUT_BUFFER_VIEW sov{ soBuf->GetGPUVirtualAddress(), 16, soCountBuf->GetGPUVirtualAddress() };

		// 5a: cache_resource_data = vertex_buffer MUST allow vb0->HashRegion and DENY ps-t0 / ps-u1 / so0
		std::ostringstream iniCacheVb;
		iniCacheVb << "[Rendering]\ncache_resource_data = vertex_buffer\n"
			<< "[Constants]\nglobal $h_vb = -99\nglobal $h_srv = -99\nglobal $h_uav = -99\nglobal $h_so = -99\n"
			<< "[ShaderOverrideGfx]\nhash = " << std::hex << std::setw(16) << std::setfill('0') << psHash << std::dec << "\n"
			<< "$h_vb = vb0->HashRegion(0, 16)\n"
			<< "$h_srv = ps-t0->HashRegion(0, 16)\n"
			<< "$h_uav = ps-u1->HashRegion(0, 16)\n"
			<< "$h_so = so0->HashRegion(0, 16)\n";
		loadIni(iniCacheVb.str());
		{
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { shH.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso1.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->SOSetTargets(0, 1, &sov);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			ctx.ExecuteAndWait();
		}
		const uint32_t expVbCrc = crc32c_hw(0, vbWords, sizeof(vbWords));
		const double expVbEnc = migoto::EncodeFloat30(migoto::HashUnsigned32(expVbCrc));
		HRequire(std::fabs(getGlobal(L"$h_vb") - expVbEnc) < 1e-4, "H4 cache_resource_data=vertex_buffer allowed vb0->HashRegion");
		HRequire(getGlobal(L"$h_srv") == -1.0, "H4 cache_resource_data=vertex_buffer denied ps-t0->HashRegion");
		HRequire(getGlobal(L"$h_uav") == -1.0, "H4 cache_resource_data=vertex_buffer denied ps-u1->HashRegion");
		HRequire(getGlobal(L"$h_so") == -1.0, "H4 cache_resource_data=vertex_buffer denied so0->HashRegion");

		// Verify L2 region CRC cache hit + WriteBufferImmediate invalidation!
		uint32_t cachedCrc = 0;
		auto *rawVb = DX12WrapperRuntimeUtils::UnwrapResource(vbBuf.Get());
		HRequire(DX12TryGetCachedBufferRegionCrc32c(rawVb, 0, 16, &cachedCrc) && cachedCrc == expVbCrc,
			"H4 L2 region CRC cache hit for vb0 after HashRegion");
		{
			ComPtr<ID3D12GraphicsCommandList2> list2;
			if (SUCCEEDED(ctx.list.As(&list2))) {
				ctx.Reset();
				D3D12_RESOURCE_BARRIER toDest{};
				toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				toDest.Transition = { vbBuf.Get(), 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST };
				ctx.list->ResourceBarrier(1, &toDest);
				D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wbi{ vbBuf->GetGPUVirtualAddress(), 999u };
				list2->WriteBufferImmediate(1, &wbi, nullptr);
				std::swap(toDest.Transition.StateBefore, toDest.Transition.StateAfter);
				ctx.list->ResourceBarrier(1, &toDest);
				ctx.ExecuteAndWait();
				HRequire(!DX12TryGetCachedBufferRegionCrc32c(rawVb, 0, 16, &cachedCrc),
					"H4 WriteBufferImmediate invalidated L2 region CRC cache");
				// Restore vbWords for subsequent tests
				DX12CacheBufferContent(rawVb, vbWords, sizeof(vbWords));
			}
		}

		// 5b: cache_resource_data = shader_resource unordered_access stream_output allows all three!
		std::ostringstream iniCacheSus;
		iniCacheSus << "[Rendering]\ncache_resource_data = shader_resource unordered_access stream_output\n"
			<< "[Constants]\nglobal $h_vb = -99\nglobal $h_srv = -99\nglobal $h_uav = -99\nglobal $h_so = -99\n"
			<< "[ShaderOverrideGfx]\nhash = " << std::hex << std::setw(16) << std::setfill('0') << psHash << std::dec << "\n"
			<< "$h_vb = vb0->HashRegion(0, 16)\n"
			<< "$h_srv = ps-t0->HashRegion(0, 16)\n"
			<< "$h_uav = ps-u1->HashRegion(0, 16)\n"
			<< "$h_so = so0->HashRegion(0, 16)\n";
		loadIni(iniCacheSus.str());
		{
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { shH.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso1.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->SOSetTargets(0, 1, &sov);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			ctx.ExecuteAndWait();
		}
		const double expSrvEnc = migoto::EncodeFloat30(migoto::HashUnsigned32(crc32c_hw(0, srvWords, sizeof(srvWords))));
		const double expUavEnc = migoto::EncodeFloat30(migoto::HashUnsigned32(crc32c_hw(0, uavWords, sizeof(uavWords))));
		const double expSoEnc = migoto::EncodeFloat30(migoto::HashUnsigned32(crc32c_hw(0, soWords, sizeof(soWords))));
		HRequire(getGlobal(L"$h_vb") == -1.0, "H4 cache_resource_data=srv/uav/so denied vb0->HashRegion");
		HRequire(std::fabs(getGlobal(L"$h_srv") - expSrvEnc) < 1e-4, "H4 shader_resource enabled ps-t0->HashRegion");
		HRequire(std::fabs(getGlobal(L"$h_uav") - expUavEnc) < 1e-4, "H4 unordered_access enabled ps-u1->HashRegion");
		HRequire(std::fabs(getGlobal(L"$h_so") - expSoEnc) < 1e-4, "H4 stream_output enabled so0->HashRegion");

		// 5c: auto_check_texture_slots (graphics without ShaderOverride + dedup with ShaderOverride + skip + compute)
		//     + track_implicit_index_buffers across two DrawIndexedInstanced calls with a single IASetIndexBuffer!
		const uint32_t vbHash = DX12HashIaBufferContentView(vbv.BufferLocation, vbv.SizeInBytes, vbv.StrideInBytes, 0, 0);
		const uint32_t ibHash = DX12HashIaBufferContentView(ibv.BufferLocation, ibv.SizeInBytes, 0, ibv.Format, 0);
		DX12DescriptorSummary srvView{}, csSrvView{};
		HRequire(DX12FindDescriptorSummaryByCpuHandle(cpuAt(0).ptr, &srvView), "H4 resolve srvBuf descriptor");
		HRequire(DX12FindDescriptorSummaryByCpuHandle(cpuAt(2).ptr, &csSrvView), "H4 resolve csSrvBuf descriptor");
		const uint32_t srvHash = srvView.huntHash ? srvView.huntHash : DX12TextureHashUtils::DescriptorHuntHash(device, srvView);
		const uint32_t csSrvHash = csSrvView.huntHash ? csSrvView.huntHash : DX12TextureHashUtils::DescriptorHuntHash(device, csSrvView);
		HRequire(srvHash != 0 && csSrvHash != 0 && srvHash != csSrvHash, "H4 distinct descriptor hashes resolved");

		// 5c-0: verify auto_check_texture_slots works even when ZERO [ShaderOverride] sections exist in the INI!
		{
			std::ostringstream iniAutoOnly;
			iniAutoOnly << "[Rendering]\n"
				<< "auto_check_texture_slots = ps-t0 cs-t0\n"
				<< "[Constants]\nglobal $only_gfx = 0\nglobal $only_cs = 0\n"
				<< "[TextureOverrideSrvOnly]\nhash = " << std::hex << std::setw(8) << std::setfill('0') << srvHash << std::dec << "\n"
				<< "$only_gfx = $only_gfx + 1\n"
				<< "[TextureOverrideCsOnly]\nhash = " << std::hex << std::setw(8) << std::setfill('0') << csSrvHash << std::dec << "\n"
				<< "$only_cs = $only_cs + 1\n";
			loadIni(iniAutoOnly.str());
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { shH.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso1.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			ctx.list->SetComputeRootSignature(csRs.Get());
			ctx.list->SetPipelineState(csPso.Get());
			ctx.list->SetComputeRootDescriptorTable(0, gpuAt(2));
			ctx.list->Dispatch(1, 1, 1);
			ctx.ExecuteAndWait();
			HRequire(getGlobal(L"$only_gfx") == 1.0 && getGlobal(L"$only_cs") == 1.0,
				"H4 auto_check_texture_slots worked with zero ShaderOverrides in INI");
		}

		std::ostringstream iniAuto;
		iniAuto << "[Rendering]\n"
			<< "auto_check_texture_slots = ps-t0 vb0 ib cs-t0\n"
			<< "track_implicit_index_buffers = 1\n"
			<< "[Constants]\n"
			<< "global $hit_srv = 0\n"
			<< "global $hit_vb = 0\n"
			<< "global $hit_ib = 0\n"
			<< "global $hit_cs = 0\n"
			<< "global $skip_draw = 0\n"
			<< "[TextureOverrideSrv]\nhash = " << std::hex << std::setw(8) << std::setfill('0') << srvHash << std::dec << "\n"
			<< "$hit_srv = $hit_srv + 1\n"
			<< "[TextureOverrideVb]\nhash = " << std::hex << std::setw(8) << std::setfill('0') << vbHash << std::dec << "\n"
			<< "$hit_vb = $hit_vb + 1\n"
			<< "[TextureOverrideIb]\nhash = " << std::hex << std::setw(8) << std::setfill('0') << ibHash << std::dec << "\n"
			<< "$hit_ib = $hit_ib + 1\n"
			<< "[TextureOverrideCsSrv]\nhash = " << std::hex << std::setw(8) << std::setfill('0') << csSrvHash << std::dec << "\n"
			<< "$hit_cs = $hit_cs + 1\n"
			<< "[ShaderOverrideDedupAndSkip]\nhash = " << std::hex << std::setw(16) << std::setfill('0') << ps2Hash << std::dec << "\n"
			<< "if $skip_draw == 1\n"
			<< "  handling = skip\n"
			<< "else\n"
			<< "  checktextureoverride = ps-t0\n"
			<< "endif\n";
		loadIni(iniAuto.str());

		// Draw 1 + Draw 2 on gfxPso1 (NO ShaderOverride on psHash!): single IASetIndexBuffer before Draw 1,
		// Draw 2 reuses IB implicitly (track_implicit_index_buffers = 1) -> both draws auto-check ps-t0, vb0, ib!
		{
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { shH.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso1.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			// Second indexed draw WITHOUT re-calling IASetIndexBuffer (tests track_implicit_index_buffers!)
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			// Compute dispatch WITHOUT any compute ShaderOverride (tests auto_check_texture_slots = cs-t0!)
			ctx.list->SetComputeRootSignature(csRs.Get());
			ctx.list->SetPipelineState(csPso.Get());
			ctx.list->SetComputeRootDescriptorTable(0, gpuAt(2));
			ctx.list->Dispatch(1, 1, 1);
			ctx.ExecuteAndWait();
		}
		HRequire(getGlobal(L"$hit_srv") == 2.0, "H4 auto_check_texture_slots matched ps-t0 without ShaderOverride (2 draws)");
		HRequire(getGlobal(L"$hit_vb") == 2.0, "H4 auto_check_texture_slots matched vb0 without ShaderOverride (2 draws)");
		HRequire(getGlobal(L"$hit_ib") == 2.0, "H4 auto_check_texture_slots + track_implicit_index_buffers matched ib on both draws");
		HRequire(getGlobal(L"$hit_cs") == 1.0, "H4 auto_check_texture_slots matched cs-t0 without compute ShaderOverride");

		// Draw 3 on gfxPso2 (WITH ShaderOverride that explicitly calls checktextureoverride = ps-t0):
		// ps-t0 must increment ONCE (deduped!), while vb0 and ib auto-check still fire!
		{
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { shH.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso2.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			ctx.ExecuteAndWait();
		}
		HRequire(getGlobal(L"$hit_srv") == 3.0, "H4 auto_check_texture_slots deduped explicit checktextureoverride=ps-t0");
		HRequire(getGlobal(L"$hit_vb") == 3.0 && getGlobal(L"$hit_ib") == 3.0,
			"H4 auto_check_texture_slots still ran unchecked vb0/ib alongside ShaderOverride");

		// Draw 4 on gfxPso2 with $skip_draw = 1 (handling = skip): auto_check_texture_slots must NOT run!
		MigotoCommandVmUtils::SetGlobal(L"$skip_draw", 1.0);
		{
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { shH.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso2.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			ctx.ExecuteAndWait();
		}
		HRequire(getGlobal(L"$hit_srv") == 3.0 && getGlobal(L"$hit_vb") == 3.0 && getGlobal(L"$hit_ib") == 3.0,
			"H4 auto_check_texture_slots skipped when ShaderOverride sets handling=skip");
	}

	loadIni("[Constants]\n");
	DX12DHashSetActive(false);
	DX12DHashClearCache();
	ctx.DumpDebugMessages();
	HRequire(ctx.debugErrorCount == 0, "H4 zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H4 Rendering Options, Tracking, VLR, DHash, 1D/3D Hash & BindHazards Parity");
}

// ============================================================================
// Batch H5a: ShaderOverride allow_duplicate_hash, CustomShader parity
// (sampler=null, #include, default -O3, disk .bin cache), FrameAnalysis parity
// (TEXTURE3D dump, MSAA resolve dump, analyse_frame abort, ShaderUsage.txt on
// Mark*/FA with runtime resources & RT/DS), and Hunting parity (60s timeout,
// shader_already_dumped conflict + mtime touch, Mark* peer/IA/RT log,
// overlay_buffer_hash_lifetime clamp + lower_bound stepping, verbose counts +
// shader // infoText).
// ============================================================================
void TestH5aShadersAnalysisHuntingParity(IDXGIFactory4 *, ID3D12Device *device)
{
	std::puts("=== Running DX12 H5a Shaders, CustomShaders, FrameAnalysis & Hunting Parity ===");
	HGpuContext ctx(device);
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() /
		(L"pb_dx12_h5a_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()));
	std::filesystem::create_directories(dir, ec);
	const auto shaderFixesDir = dir / L"ShaderFixes";
	std::filesystem::create_directories(shaderFixesDir, ec);

	auto writeText = [](const std::filesystem::path &p, const std::string &text) {
		std::error_code mkEc;
		std::filesystem::create_directories(p.parent_path(), mkEc);
		std::ofstream f(p, std::ios::binary | std::ios::trunc);
		HRequire(f.good(), "H5a write file");
		f.write(text.data(), static_cast<std::streamsize>(text.size()));
	};
	auto readText = [](const std::filesystem::path &p) -> std::string {
		std::ifstream f(p, std::ios::binary);
		if (!f)
			return {};
		return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
	};
	auto loadIni = [&](const std::string &iniText) {
		const auto iniPath = dir / L"d3dx.ini";
		writeText(iniPath, iniText);
		bool hasWarnings = false;
		bool hasErrors = false;
		HRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
			"H5a reload d3dx.ini");
		HRequire(!hasErrors, "H5a d3dx.ini had no parse errors");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	auto getGlobal = [](const wchar_t *name) -> double {
		std::unordered_map<std::wstring, double> g;
		MigotoCommandVmUtils::CopyGlobals(&g);
		const auto it = g.find(name);
		return it == g.end() ? -9999.0 : it->second;
	};

	// --- Part 1: [ShaderOverride*] allow_duplicate_hash (false/true/overrule + merge) ---
	{
		// 1a. Duplicate without allow_duplicate_hash warns and merges both sections.
		{
			Bunny::MigotoIniLoadResult loadRes;
			std::vector<std::wstring> parseWarns;
			const auto p = dir / L"dup_warn.ini";
			writeText(p,
				"[ShaderOverrideA]\n"
				"hash = 1122334455667788\n"
				"filter_index = 7\n"
				"x1 = 1\n"
				"[ShaderOverrideB]\n"
				"hash = 1122334455667788\n"
				"x2 = 2\n"
				"handling = skip\n");
			HRequire(Bunny::MigotoIniLoader::LoadWithIncludes(p.c_str(), &loadRes), "H5a load dup_warn");
			Bunny::ShaderOverrideMap map;
			Bunny::MigotoShaderOverrideParser::ParseSections(loadRes.document, &map, &parseWarns);
			HRequire(map.size() == 1, "H5a merged into one entry");
			const auto &cfg = map.at(0x1122334455667788ULL);
			HRequire(cfg.filterIndex == 7.0f, "H5a preserved earlier filter_index");
			HRequire(cfg.handlingSkip, "H5a merged handling=skip");
			HRequire(cfg.mergedSections.size() == 2, "H5a tracked both merged section names");
			HRequire(cfg.actions.size() >= 3, "H5a merged actions from both sections");
			bool hasConflictWarn = false;
			for (const auto &w : parseWarns) {
				if (w.find(L"Possible Mod Conflict") != std::wstring::npos)
					hasConflictWarn = true;
			}
			HRequire(hasConflictWarn, "H5a duplicate without allow_duplicate_hash emits conflict warning");
		}
		// 1b. Cooperative allow_duplicate_hash=true on BOTH suppresses warning; only ONE still warns.
		{
			Bunny::MigotoIniLoadResult loadRes;
			std::vector<std::wstring> parseWarns;
			const auto p = dir / L"dup_coop.ini";
			writeText(p,
				"[ShaderOverrideCoop1]\n"
				"hash = aabbccddeeff0011\n"
				"allow_duplicate_hash = true\n"
				"x1 = 1\n"
				"[ShaderOverrideCoop2]\n"
				"hash = aabbccddeeff0011\n"
				"allow_duplicate_hash = true\n"
				"x2 = 2\n"
				"[ShaderOverrideHalf1]\n"
				"hash = aabbccddeeff0022\n"
				"allow_duplicate_hash = true\n"
				"x1 = 1\n"
				"[ShaderOverrideHalf2]\n"
				"hash = aabbccddeeff0022\n"
				"x2 = 2\n"
				"[ShaderOverrideOverrule1]\n"
				"hash = aabbccddeeff0033\n"
				"x1 = 1\n"
				"[ShaderOverrideOverrule2]\n"
				"hash = aabbccddeeff0033\n"
				"allow_duplicate_hash = overrule\n"
				"x2 = 2\n"
				"[ShaderOverrideBadVal]\n"
				"hash = aabbccddeeff0044\n"
				"allow_duplicate_hash = banana\n");
			HRequire(Bunny::MigotoIniLoader::LoadWithIncludes(p.c_str(), &loadRes), "H5a load dup_coop");
			Bunny::ShaderOverrideMap map;
			Bunny::MigotoShaderOverrideParser::ParseSections(loadRes.document, &map, &parseWarns);
			bool coopWarn = false, halfWarn = false, overruleWarn = false, badValWarn = false;
			for (const auto &w : parseWarns) {
				if (w.find(L"aabbccddeeff0011") != std::wstring::npos) coopWarn = true;
				if (w.find(L"aabbccddeeff0022") != std::wstring::npos) halfWarn = true;
				if (w.find(L"aabbccddeeff0033") != std::wstring::npos) overruleWarn = true;
				if (w.find(L"invalid allow_duplicate_hash") != std::wstring::npos) badValWarn = true;
			}
			HRequire(!coopWarn, "H5a cooperative true+true suppresses conflict warning");
			HRequire(halfWarn, "H5a cooperative true+false still warns");
			HRequire(!overruleWarn, "H5a overrule suppresses conflict warning");
			HRequire(badValWarn, "H5a invalid allow_duplicate_hash warns");
		}
		// 1c. Real WARP draw executes merged pre AND post actions from both duplicate ShaderOverrides!
		{
			const char *vsSrc = "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0,0,0,1); }";
			const char *psSrc = "float4 main() : SV_Target { return float4(1,0,0,1); }";
			ComPtr<ID3DBlob> vsBlob, psBlob, err;
			HCheckHr(D3DCompile(vsSrc, std::strlen(vsSrc), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &err), "H5a compile vs");
			HCheckHr(D3DCompile(psSrc, std::strlen(psSrc), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &err), "H5a compile ps");
			const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
			char hexBuf[32];
			std::snprintf(hexBuf, sizeof(hexBuf), "%016llx", static_cast<unsigned long long>(psHash));

			loadIni(
				"[Constants]\n"
				"global $a_pre = 0\n"
				"global $b_pre = 0\n"
				"global $b_post = 0\n"
				"[ShaderOverrideMergeA]\n"
				"hash = " + std::string(hexBuf) + "\n"
				"allow_duplicate_hash = true\n"
				"$a_pre = $a_pre + 1\n"
				"[ShaderOverrideMergeB]\n"
				"hash = " + std::string(hexBuf) + "\n"
				"allow_duplicate_hash = true\n"
				"$b_pre = $b_pre + 10\n"
				"post $b_post = $b_post + 100\n");

			D3D12_ROOT_SIGNATURE_DESC rsDesc{};
			ComPtr<ID3DBlob> rsBlob;
			HCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &err), "H5a ser rs");
			ComPtr<ID3D12RootSignature> rs;
			HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H5a create rs");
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
			HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "H5a create pso");
			auto rt = CreateHTexture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
				D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
			D3D12_DESCRIPTOR_HEAP_DESC rtvH{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			ComPtr<ID3D12DescriptorHeap> rtvHeap;
			HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvH, IID_PPV_ARGS(&rtvHeap)), "H5a rtv heap");
			const auto rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
			ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvCpu);

			ctx.Reset();
			ctx.list->SetPipelineState(pso.Get());
			ctx.list->SetGraphicsRootSignature(rs.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();

			HRequire(getGlobal(L"$a_pre") == 1.0 && getGlobal(L"$b_pre") == 10.0 && getGlobal(L"$b_post") == 100.0,
				"H5a merged duplicate ShaderOverride executed pre and post actions from both sections");
		}
	}

	// --- Part 2: [CustomShader*] sampler=null, #include resolution, default -O3, disk .bin cache ---
	{
		// 2a. sampler = null parsing & root signature serialization (omits s0)
		Bunny::MigotoIniLoadResult loadRes;
		const auto csIni = dir / L"custom_sampler_null.ini";
		writeText(csIni,
			"[CustomShaderNullSampler]\n"
			"sampler = null\n"
			"blend = disable\n");
		HRequire(Bunny::MigotoIniLoader::LoadWithIncludes(csIni.c_str(), &loadRes), "H5a load custom_sampler_null");
		Bunny::CommandListMap clMap;
		Bunny::MigotoCommandListParser::ParseSections(loadRes.document, &clMap);
		std::unordered_map<std::wstring, Bunny::DX12CustomShaderElementSpec> reg;
		Bunny::DX12CustomShaderElementParser::BuildRegistry(clMap, &reg);
		HRequire(reg.contains(L"CustomShaderNullSampler"), "H5a built CustomShaderNullSampler spec");
		const auto &spec = reg.at(L"CustomShaderNullSampler");
		HRequire(spec.hasSamplerOverride && spec.samplerMode == Bunny::DX12CustomShaderSamplerMode::Null,
			"H5a parsed sampler = null");

		Bunny::DX12StandaloneRootLayout layout1{};
		layout1.samplerMode = Bunny::DX12CustomShaderSamplerMode::Null;
		layout1.samplerCount = 1;
		ComPtr<ID3DBlob> sig1, err1;
		HCheckHr(Bunny::DX12CustomShaderPipelineAssembler::SerializeCustomRootSignature(layout1, &sig1, &err1),
			"H5a serialize root sig sampler=null count=1");
		ComPtr<ID3D12RootSignatureDeserializer> deser1;
		HCheckHr(D3D12CreateRootSignatureDeserializer(sig1->GetBufferPointer(), sig1->GetBufferSize(), IID_PPV_ARGS(&deser1)),
			"H5a deser root sig 1");
		HRequire(deser1->GetRootSignatureDesc()->NumStaticSamplers == 0,
			"H5a sampler=null with samplerCount=1 emits 0 static samplers");

		Bunny::DX12StandaloneRootLayout layout2{};
		layout2.samplerMode = Bunny::DX12CustomShaderSamplerMode::Null;
		layout2.samplerCount = 2;
		ComPtr<ID3DBlob> sig2, err2;
		HCheckHr(Bunny::DX12CustomShaderPipelineAssembler::SerializeCustomRootSignature(layout2, &sig2, &err2),
			"H5a serialize root sig sampler=null count=2");
		ComPtr<ID3D12RootSignatureDeserializer> deser2;
		HCheckHr(D3D12CreateRootSignatureDeserializer(sig2->GetBufferPointer(), sig2->GetBufferSize(), IID_PPV_ARGS(&deser2)),
			"H5a deser root sig 2");
		HRequire(deser2->GetRootSignatureDesc()->NumStaticSamplers == 1 &&
			deser2->GetRootSignatureDesc()->pStaticSamplers[0].ShaderRegister == 1,
			"H5a sampler=null with samplerCount=2 omits s0 and starts at s1");

		// 2b. Relative & nested #include resolution + sibling disk .bin cache (SM6 DXC + SM5 FXC)
		const auto shDir = dir / L"custom_hlsl";
		writeText(shDir / L"sub" / L"nested.hlsli", "static const float kNestedVal = 0.25;\n");
		writeText(shDir / L"helper.hlsli", "#include \"sub/nested.hlsli\"\nfloat4 MakePos() { return float4(kNestedVal, 0, 0, 1); }\n");
		const auto mainHlsl = shDir / L"test_inc.hlsl";
		const std::string validHlsl = "#include \"helper.hlsli\"\nfloat4 main(uint id : SV_VertexID) : SV_Position { return MakePos(); }\n";
		writeText(mainHlsl, validHlsl);

		Bunny::DX12CustomShaderCompile::ClearCache();
		Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(true);
		std::wstring errText;
		auto sm6 = Bunny::DX12CustomShaderCompile::CompileStage(mainHlsl.native(), 0, &errText);
		HRequire(bool(sm6), "H5a SM6 DXC compile with nested relative #include succeeded");
		auto sm5 = Bunny::DX12CustomShaderCompile::CompileStageWithModel(mainHlsl.native(), 0, 5, &errText);
		HRequire(bool(sm5), "H5a SM5 FXC compile with nested relative #include succeeded");

		const auto sm6Bin = Bunny::DX12CustomShaderCompile::DiskCachePath(mainHlsl.native(), "vs_6_0");
		const auto sm5Bin = Bunny::DX12CustomShaderCompile::DiskCachePath(mainHlsl.native(), "vs_5_0");
		HRequire(std::filesystem::exists(sm6Bin), "H5a SM6 disk .bin cache created");
		HRequire(std::filesystem::exists(sm5Bin), "H5a SM5 disk .bin cache created");

		// Preserve original FILETIME, corrupt HLSL source, restore FILETIME -> must load from .bin cache!
		WIN32_FILE_ATTRIBUTE_DATA origAttr{};
		HRequire(GetFileAttributesExW(mainHlsl.c_str(), GetFileExInfoStandard, &origAttr) != 0, "H5a stat orig hlsl");
		writeText(mainHlsl, "THIS IS INVALID HLSL SYNTAX %%%;");
		{
			HANDLE fh = CreateFileW(mainHlsl.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			HRequire(fh != INVALID_HANDLE_VALUE, "H5a open hlsl for mtime restore");
			HRequire(SetFileTime(fh, nullptr, nullptr, &origAttr.ftLastWriteTime) != 0, "H5a restore hlsl mtime");
			CloseHandle(fh);
		}
		Bunny::DX12CustomShaderCompile::ClearCache();
		auto sm6Cached = Bunny::DX12CustomShaderCompile::CompileStage(mainHlsl.native(), 0, &errText);
		auto sm5Cached = Bunny::DX12CustomShaderCompile::CompileStageWithModel(mainHlsl.native(), 0, 5, &errText);
		HRequire(bool(sm6Cached) && sm6Cached.size == sm6.size, "H5a SM6 loaded from disk .bin cache on matching FILETIME");
		HRequire(bool(sm5Cached) && sm5Cached.size == sm5.size, "H5a SM5 loaded from disk .bin cache on matching FILETIME");

		// Bump HLSL FILETIME -> invalidates .bin cache -> compile fails on invalid syntax!
		{
			ULARGE_INTEGER ul{};
			ul.LowPart = origAttr.ftLastWriteTime.dwLowDateTime;
			ul.HighPart = origAttr.ftLastWriteTime.dwHighDateTime;
			ul.QuadPart += 20000000ULL; // +2 seconds
			FILETIME newer{ ul.LowPart, ul.HighPart };
			HANDLE fh = CreateFileW(mainHlsl.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			HRequire(fh != INVALID_HANDLE_VALUE, "H5a open hlsl for newer mtime");
			HRequire(SetFileTime(fh, nullptr, nullptr, &newer) != 0, "H5a set newer hlsl mtime");
			CloseHandle(fh);
		}
		Bunny::DX12CustomShaderCompile::ClearCache();
		auto sm6Stale = Bunny::DX12CustomShaderCompile::CompileStage(mainHlsl.native(), 0, &errText);
		auto sm5Stale = Bunny::DX12CustomShaderCompile::CompileStageWithModel(mainHlsl.native(), 0, 5, &errText);
		HRequire(!sm6Stale && !sm5Stale, "H5a stale disk .bin cache rejected when source mtime changes");

		// Restore valid HLSL, disable disk cache -> no .bin written
		writeText(mainHlsl, validHlsl);
		std::filesystem::remove(sm6Bin, ec);
		std::filesystem::remove(sm5Bin, ec);
		Bunny::DX12CustomShaderCompile::ClearCache();
		Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(false);
		HRequire(bool(Bunny::DX12CustomShaderCompile::CompileStage(mainHlsl.native(), 0, &errText)), "H5a recompile without disk cache");
		HRequire(!std::filesystem::exists(sm6Bin), "H5a cache_shaders=0 does not emit .bin");
	}

	// --- Part 3: FrameAnalysis TEXTURE3D + MSAA resolve dumping + analyse_frame abort ---
	{
		auto *rawDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(ctx.wrappedDevice.Get()));
		auto *rawQueue = static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(ctx.queue.Get()));
		DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode::Hunting);
		const auto dumpDir = dir / L"fa_dump";
		std::filesystem::create_directories(dumpDir, ec);

		// 3a. TEXTURE3D (4x4x3, 2 mips, R8G8B8A8_UNORM)
		D3D12_HEAP_PROPERTIES defHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC d3{};
		d3.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		d3.Width = 4;
		d3.Height = 4;
		d3.DepthOrArraySize = 3;
		d3.MipLevels = 2;
		d3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d3.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> tex3d;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &d3,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex3d)), "H5a create tex3d");

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp3[2]{};
		UINT rows3[2]{};
		UINT64 rowSizes3[2]{};
		UINT64 total3 = 0;
		ctx.wrappedDevice->GetCopyableFootprints(&d3, 0, 2, 0, fp3, rows3, rowSizes3, &total3);
		auto up3 = CreateHUploadBuffer(ctx.wrappedDevice.Get(), total3);
		void *up3Ptr = nullptr;
		HCheckHr(up3->Map(0, nullptr, &up3Ptr), "H5a map up3");
		// Fill mip 0 (4x4x3): pixel (x,y,z) = (x*10, y*20, (z+1)*50, 255)
		{
			auto *base = static_cast<uint8_t *>(up3Ptr) + fp3[0].Offset;
			const UINT slicePitch = rows3[0] * fp3[0].Footprint.RowPitch;
			for (UINT z = 0; z < 3; ++z) {
				for (UINT y = 0; y < 4; ++y) {
					auto *row = base + z * slicePitch + y * fp3[0].Footprint.RowPitch;
					for (UINT x = 0; x < 4; ++x) {
						row[x * 4 + 0] = static_cast<uint8_t>(x * 10);
						row[x * 4 + 1] = static_cast<uint8_t>(y * 20);
						row[x * 4 + 2] = static_cast<uint8_t>((z + 1) * 50);
						row[x * 4 + 3] = 255;
					}
				}
			}
		}
		// Fill mip 1 (2x2x1): constant (77, 88, 99, 255)
		{
			auto *base = static_cast<uint8_t *>(up3Ptr) + fp3[1].Offset;
			for (UINT y = 0; y < 2; ++y) {
				auto *row = base + y * fp3[1].Footprint.RowPitch;
				for (UINT x = 0; x < 2; ++x) {
					row[x * 4 + 0] = 77;
					row[x * 4 + 1] = 88;
					row[x * 4 + 2] = 99;
					row[x * 4 + 3] = 255;
				}
			}
		}
		up3->Unmap(0, nullptr);

		ctx.Reset();
		for (UINT mip = 0; mip < 2; ++mip) {
			D3D12_TEXTURE_COPY_LOCATION srcLoc{ up3.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
			srcLoc.PlacedFootprint = fp3[mip];
			D3D12_TEXTURE_COPY_LOCATION dstLoc{ tex3d.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
			dstLoc.SubresourceIndex = mip;
			ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		}
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { tex3d.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
			ctx.list->ResourceBarrier(1, &b);
		}
		ctx.ExecuteAndWait();

		DX12FrameResourceBinding b3{};
		b3.drawId = 1;
		b3.bindSpace = "graphics_cbv_srv_uav";
		b3.hasDescriptor = true;
		b3.descriptor.kind = "SRV";
		b3.descriptor.resource = DX12WrapperRuntimeUtils::UnwrapResource(tex3d.Get());
		b3.descriptor.resourceDesc = d3;
		b3.descriptor.hasResourceDesc = true;
		b3.descriptor.resourceHeapType = D3D12_HEAP_TYPE_DEFAULT;
		b3.descriptor.hasResourceHeapType = true;
		b3.descriptor.currentState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		b3.descriptor.hasCurrentState = true;
		DumpTask t3;
		t3.dumpMipmaps = true;
		t3.textureFormats = DX12AnalysisOptions::Fmt2dAuto;
		UINT64 rbBytes3 = 0;
		HRequire(DX12ResourceDumpPrepare::PrepareDescriptorTaskForCurrentMode(rawDevice, b3, &t3, &rbBytes3),
			"H5a prepare TEXTURE3D dump task");
		HRequire(DX12ResourceDumpGpuCopy::ExecuteCopyTask(rawDevice, rawQueue, &t3),
			"H5a execute TEXTURE3D GPU readback copy");
		DX12ResourceDumpFileWriter::TextViews tv3;
		std::vector<DumpTask *> noAliases;
		HRequire(DX12ResourceDumpFileWriter::MapAndWriteTask(dumpDir.c_str(), &t3, noAliases, tv3),
			"H5a write TEXTURE3D DDS under Fmt2dAuto (skips JPEG, writes DDS)");
		HRequire(!t3.primaryFile.empty() && t3.jpegFile.empty(), "H5a TEXTURE3D produced DDS without JPEG");

		DirectX::TexMetadata meta3{};
		DirectX::ScratchImage img3;
		HCheckHr(DirectX::LoadFromDDSFile((dumpDir / t3.primaryFile).c_str(), DirectX::DDS_FLAGS_NONE, &meta3, img3),
			"H5a load dumped TEXTURE3D DDS");
		HRequire(meta3.dimension == DirectX::TEX_DIMENSION_TEXTURE3D &&
			meta3.width == 4 && meta3.height == 4 && meta3.depth == 3 && meta3.mipLevels == 2,
			"H5a TEXTURE3D DDS metadata matches 4x4x3x2mips");
		for (size_t z = 0; z < 3; ++z) {
			const DirectX::Image *slice = img3.GetImage(0, 0, z);
			HRequire(slice != nullptr, "H5a TEXTURE3D mip0 slice present");
			const uint8_t *px = slice->pixels + 2 * slice->rowPitch + 3 * 4; // x=3, y=2
			HRequire(px[0] == 30 && px[1] == 40 && px[2] == static_cast<uint8_t>((z + 1) * 50) && px[3] == 255,
				"H5a TEXTURE3D mip0 voxel matches exact uploaded slice");
		}
		{
			const DirectX::Image *mip1 = img3.GetImage(1, 0, 0);
			HRequire(mip1 != nullptr, "H5a TEXTURE3D mip1 present");
			HRequire(mip1->pixels[0] == 77 && mip1->pixels[1] == 88 && mip1->pixels[2] == 99 && mip1->pixels[3] == 255,
				"H5a TEXTURE3D mip1 voxel matches");
		}
		DX12ResourceDumpPrepare::ReleaseTask(&t3);

		// 3b. MSAA 4x RenderTarget dump via ResolveSubresource
		D3D12_RESOURCE_DESC dMsaa{};
		dMsaa.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		dMsaa.Width = 4;
		dMsaa.Height = 4;
		dMsaa.DepthOrArraySize = 1;
		dMsaa.MipLevels = 1;
		dMsaa.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		dMsaa.SampleDesc.Count = 4;
		dMsaa.SampleDesc.Quality = 0;
		dMsaa.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		D3D12_CLEAR_VALUE clearVal{};
		clearVal.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		clearVal.Color[0] = 0.25f;
		clearVal.Color[1] = 0.50f;
		clearVal.Color[2] = 0.75f;
		clearVal.Color[3] = 1.0f;
		ComPtr<ID3D12Resource> msaaTex;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &dMsaa,
			D3D12_RESOURCE_STATE_RENDER_TARGET, &clearVal, IID_PPV_ARGS(&msaaTex)), "H5a create MSAA tex");
		D3D12_DESCRIPTOR_HEAP_DESC msaaRtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> msaaRtvHeap;
		HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&msaaRtvHeapDesc, IID_PPV_ARGS(&msaaRtvHeap)), "H5a msaa rtv heap");
		const auto msaaRtv = msaaRtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(msaaTex.Get(), nullptr, msaaRtv);
		ctx.Reset();
		ctx.list->ClearRenderTargetView(msaaRtv, clearVal.Color, 0, nullptr);
		ctx.ExecuteAndWait();

		DX12FrameResourceBinding bMsaa{};
		bMsaa.drawId = 1;
		bMsaa.bindSpace = "output";
		bMsaa.hasDescriptor = true;
		bMsaa.descriptor.kind = "RTV";
		bMsaa.descriptor.resource = DX12WrapperRuntimeUtils::UnwrapResource(msaaTex.Get());
		bMsaa.descriptor.resourceDesc = dMsaa;
		bMsaa.descriptor.hasResourceDesc = true;
		bMsaa.descriptor.resourceHeapType = D3D12_HEAP_TYPE_DEFAULT;
		bMsaa.descriptor.hasResourceHeapType = true;
		bMsaa.descriptor.currentState = D3D12_RESOURCE_STATE_RENDER_TARGET;
		bMsaa.descriptor.hasCurrentState = true;
		DumpTask tMsaa;
		tMsaa.dumpMipmaps = true;
		tMsaa.textureFormats = DX12AnalysisOptions::Fmt2dDds;
		UINT64 rbBytesMsaa = 0;
		HRequire(DX12ResourceDumpPrepare::PrepareDescriptorTaskForCurrentMode(rawDevice, bMsaa, &tMsaa, &rbBytesMsaa),
			"H5a prepare MSAA dump task");
		HRequire(tMsaa.needsMsaaResolve && tMsaa.resolveTarget != nullptr && tMsaa.resolveFormat == DXGI_FORMAT_R8G8B8A8_UNORM,
			"H5a MSAA task configured resolve target and format");
		HRequire(DX12ResourceDumpGpuCopy::ExecuteCopyTask(rawDevice, rawQueue, &tMsaa),
			"H5a execute MSAA ResolveSubresource + readback copy");
		HRequire(DX12ResourceDumpFileWriter::MapAndWriteTask(dumpDir.c_str(), &tMsaa, noAliases, tv3),
			"H5a write resolved MSAA DDS");
		DirectX::TexMetadata metaMsaa{};
		DirectX::ScratchImage imgMsaa;
		HCheckHr(DirectX::LoadFromDDSFile((dumpDir / tMsaa.primaryFile).c_str(), DirectX::DDS_FLAGS_NONE, &metaMsaa, imgMsaa),
			"H5a load dumped MSAA DDS");
		HRequire(metaMsaa.dimension == DirectX::TEX_DIMENSION_TEXTURE2D && metaMsaa.width == 4 && metaMsaa.height == 4,
			"H5a MSAA DDS dimensions match 4x4");
		{
			const DirectX::Image *im = imgMsaa.GetImage(0, 0, 0);
			HRequire(im != nullptr, "H5a MSAA image present");
			const uint8_t *px = im->pixels;
			HRequire(std::abs(int(px[0]) - 64) <= 1 && std::abs(int(px[1]) - 128) <= 1 &&
				std::abs(int(px[2]) - 191) <= 1 && px[3] == 255,
				"H5a resolved MSAA pixel matches cleared color");
		}
		DX12ResourceDumpPrepare::ReleaseTask(&tMsaa);

		// 3c. Unresolvable MSAA format (D24_UNORM_S8_UINT) skips cleanly
		D3D12_RESOURCE_DESC dMsaaDepth = dMsaa;
		dMsaaDepth.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
		dMsaaDepth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		ComPtr<ID3D12Resource> msaaDepth;
		HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &dMsaaDepth,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&msaaDepth)), "H5a create MSAA depth");
		DX12FrameResourceBinding bMsaaDepth{};
		bMsaaDepth.drawId = 1;
		bMsaaDepth.bindSpace = "output";
		bMsaaDepth.hasDescriptor = true;
		bMsaaDepth.descriptor.kind = "DSV";
		bMsaaDepth.descriptor.resource = DX12WrapperRuntimeUtils::UnwrapResource(msaaDepth.Get());
		bMsaaDepth.descriptor.resourceDesc = dMsaaDepth;
		bMsaaDepth.descriptor.hasResourceDesc = true;
		bMsaaDepth.descriptor.resourceHeapType = D3D12_HEAP_TYPE_DEFAULT;
		bMsaaDepth.descriptor.hasResourceHeapType = true;
		bMsaaDepth.descriptor.currentState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
		bMsaaDepth.descriptor.hasCurrentState = true;
		DumpTask tMsaaDepth;
		HRequire(!DX12ResourceDumpPrepare::PrepareDescriptorTaskForCurrentMode(rawDevice, bMsaaDepth, &tMsaaDepth, &rbBytesMsaa),
			"H5a unresolvable MSAA depth format skips cleanly");
		HRequire(tMsaaDepth.skipNote && std::strcmp(tMsaaDepth.skipNote, "multisampled_format_not_resolvable") == 0,
			"H5a unresolvable MSAA sets expected skipNote");

		// 3d. analyse_frame abort on second press
		const auto abortDir = dir / L"abort_fa";
		DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED);
		HRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(abortDir.c_str()), "H5a begin audit FA");
		DX12FrameAnalysis::RequestCapture();
		HRequire(DX12FrameAnalysis::IsActive(), "H5a FA active before abort");
		// abortIfActive=false must NOT abort
		HRequire(!DX12UiActions::RunFrameAnalysisRequest(false), "H5a RunFrameAnalysisRequest(false) returns false");
		HRequire(DX12FrameAnalysis::IsActive(), "H5a abortIfActive=false preserves active FA");
		// Second interactive press aborts cleanly
		DX12UiActions::RunFrameAnalysisRequest(true);
		HRequire(!DX12FrameAnalysis::IsActive(), "H5a second analyse_frame press aborts active FA");
		wchar_t statusBuf[256]{};
		DX12OverlayStatusState::GetTransientStatus(statusBuf, ARRAYSIZE(statusBuf), nullptr);
		HRequire(std::wstring(statusBuf).find(L"aborted") != std::wstring::npos, "H5a abort updates overlay status");
	}

	// --- Part 4: Hunting parity (ShaderUsage on Mark*, peer/IA/RT log, shader_already_dumped,
	//     verbose counts + // infoText, track_region_hashes lifetime clamp + lower_bound, 60s timeout) ---
	{
		const char *vsSrc = "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0.1,0.2,0,1); }";
		const char *psSrc = "float4 main() : SV_Target { return float4(0.3,0.4,0.5,1); }";
		ComPtr<ID3DBlob> vsBlob, psBlob, err;
		HCheckHr(D3DCompile(vsSrc, std::strlen(vsSrc), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &err), "H5a hunt vs");
		HCheckHr(D3DCompile(psSrc, std::strlen(psSrc), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &err), "H5a hunt ps");
		const uint64_t vsHash = DX12ModHashShaderBytecode(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize());
		const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());

		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		ComPtr<ID3DBlob> rsBlob;
		HCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &err), "H5a hunt ser rs");
		ComPtr<ID3D12RootSignature> rs;
		HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H5a hunt rs");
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
		HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "H5a hunt pso");
		auto *rawPso = static_cast<ID3D12PipelineState *>(DX12Wrapper::Unwrap(pso.Get()));
		auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));

		// Load INI with dump_usage=1, verbose_overlay=1, track_region_hashes=1
		// (omitting override_directory resolves ShaderFixes next to d3dx.ini in dir)
		loadIni(
			"[Rendering]\n"
			"dump_usage = 1\n"
			"track_region_hashes = 1\n"
			"[Hunting]\n"
			"hunting = 1\n"
			"verbose_overlay = 1\n"
			"marking_actions = clipboard asm\n");

		// Record runtime usage & outputs for vsHash
		DX12ClearShaderRuntimeUsage();
		DX12RecordShaderRuntimeUsage(vsHash, "t", 0, 0x12345678u);
		DX12RecordShaderRuntimeUsage(vsHash, "u", 2, 0xabcdef01u);
		DX12RecordShaderOutputUsage(vsHash, false, 0x55667788u);
		DX12RecordShaderOutputUsage(vsHash, true, 0x99aabbccu);

		// Create 3 distinct IBs and 1 VB and 1 RT so we can test draw counts, Mark* log, and lower_bound expiry!
		const std::array<uint16_t, 3> ibData1{ 0, 1, 2 };
		const std::array<uint16_t, 6> ibData2{ 0, 1, 2, 2, 1, 3 };
		const std::array<uint16_t, 9> ibData3{ 0, 1, 2, 1, 2, 3, 2, 3, 4 };
		const std::array<float, 12> vbData{ 0, 0, 0, 1, 1, 0, 0, 1, 0, 1, 0, 1 };
		auto ib1 = CreateHUploadBuffer(ctx.wrappedDevice.Get(), 64, ibData1.data());
		auto ib2 = CreateHUploadBuffer(ctx.wrappedDevice.Get(), 128, ibData2.data());
		auto ib3 = CreateHUploadBuffer(ctx.wrappedDevice.Get(), 192, ibData3.data());
		auto vb0 = CreateHUploadBuffer(ctx.wrappedDevice.Get(), 256, vbData.data());
		auto rtTex = CreateHTexture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtHeap;
		HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtHeapDesc, IID_PPV_ARGS(&rtHeap)), "H5a hunt rt heap");
		const auto rtCpu = rtHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtCpu);

		// Activate VS, PS, IB, VB, RT categories
		DX12HuntResetSelection();
		DX12HuntNextVS();
		DX12HuntNextPS();
		DX12HuntNextIB();
		DX12HuntNextVB();
		DX12HuntNextRT();

		auto recordHuntDraw = [&](ID3D12Resource *ibRes, UINT ibSize, UINT idxCount, UINT firstIdx, UINT vtxCount, UINT firstVtx) {
			ctx.Reset();
			ctx.list->SetPipelineState(pso.Get());
			ctx.list->SetGraphicsRootSignature(rs.Get());
			const D3D12_INDEX_BUFFER_VIEW ibv{ ibRes->GetGPUVirtualAddress(), ibSize, DXGI_FORMAT_R16_UINT };
			const D3D12_VERTEX_BUFFER_VIEW vbv{ vb0->GetGPUVirtualAddress(), 256, 16 };
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->OMSetRenderTargets(1, &rtCpu, FALSE, nullptr);
			DX12HuntObservePipelineState(rawPso);
			if (idxCount)
				DX12HuntRecordDraw(rawList, true, 0, idxCount, 0, firstIdx, 0);
			if (vtxCount)
				DX12HuntRecordDraw(rawList, false, vtxCount, 0, firstVtx, 0, 0);
			HCheckHr(ctx.list->Close(), "H5a close hunt list");
			DX12HuntPublishCommandList(rawList);
		};

		recordHuntDraw(ib1.Get(), 64, 36, 12, 24, 6);
		DX12HuntOnPresent();

		// 4a. Verbose overlay IB/VB draw counts + shader header // infoText
		char vsNameBuf[64];
		std::snprintf(vsNameBuf, sizeof(vsNameBuf), "%016llx-vs_replace.txt", static_cast<unsigned long long>(vsHash));
		const auto vsFixPath = shaderFixesDir / vsNameBuf;
		writeText(vsFixPath, "// Hero Rim Light Shader Fix\nfloat4 main() : SV_Position { return 0; }\n");
		DX12HuntClearShaderInfoCache();

		wchar_t overlayBuf[2048]{};
		DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
		const std::wstring overlayStr(overlayBuf);
		HRequire(overlayStr.find(L"IB(IndexCount:36,FirstIndex:12)") != std::wstring::npos,
			"H5a verbose overlay shows IB IndexCount and FirstIndex");
		HRequire(overlayStr.find(L"VB(VertexCount:24,FirstVertex:6)") != std::wstring::npos,
			"H5a verbose overlay shows VB VertexCount and FirstVertex");
		HRequire(overlayStr.find(L"VS: Hero Rim Light Shader Fix") != std::wstring::npos,
			"H5a overlay displays shader fix // header infoText");

		// 4b. Mark* logs peer shaders + visited IB/VB/RT AND triggers ShaderUsage.txt with runtime resources/RT/DS
		const auto usagePath = shaderFixesDir / L"ShaderUsage.txt";
		std::filesystem::remove(usagePath, ec);
		DX12HuntCopySelectedHash(HuntCopyTarget::VS);
		const std::string markLog = DX12HuntGetLastMarkLog();
		char psHex[32];
		std::snprintf(psHex, sizeof(psHex), "%016llx", static_cast<unsigned long long>(psHash));
		HRequire(markLog.find("peer_shaders=[") != std::string::npos && markLog.find(psHex) != std::string::npos,
			"H5a Mark* logs peer shader hashes");
		HRequire(markLog.find("visited_ib=[") != std::string::npos &&
			markLog.find("visited_vb=[") != std::string::npos &&
			markLog.find("visited_rt=[") != std::string::npos,
			"H5a Mark* logs visited IB, VB, and RT hashes");
		HRequire(std::filesystem::exists(usagePath), "H5a Mark* triggers ShaderUsage.txt dump");
		const std::string usageText = readText(usagePath);
		HRequire(usageText.find("<Register id=\"t0\"") != std::string::npos && usageText.find("12345678") != std::string::npos,
			"H5a ShaderUsage.txt contains runtime SRV t0 hash");
		HRequire(usageText.find("<UAV id=\"u2\"") != std::string::npos && usageText.find("abcdef01") != std::string::npos,
			"H5a ShaderUsage.txt contains runtime UAV u2 hash");
		HRequire(usageText.find("<RenderTarget>55667788 </RenderTarget>") != std::string::npos,
			"H5a ShaderUsage.txt contains runtime RenderTarget hash");
		HRequire(usageText.find("<DepthTarget>99aabbcc </DepthTarget>") != std::string::npos,
			"H5a ShaderUsage.txt contains runtime DepthTarget hash");

		// 4c. shader_already_dumped: mtime touch on existing .txt, conflict warning on .txt + _replace.txt, orphan .bin
		{
			SYSTEMTIME oldSys{};
			oldSys.wYear = 2020; oldSys.wMonth = 1; oldSys.wDay = 1;
			FILETIME oldFt{};
			HRequire(SystemTimeToFileTime(&oldSys, &oldFt) != 0, "H5a make 2020 FILETIME");
			{
				HANDLE fh = CreateFileW(vsFixPath.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
					nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
				HRequire(fh != INVALID_HANDLE_VALUE && SetFileTime(fh, nullptr, nullptr, &oldFt) != 0, "H5a age vsFixPath");
				CloseHandle(fh);
			}
			std::wstring dumpSummary;
			HRequire(DX12HuntDumpMarkedShader("vs", vsHash, DX12HuntMarkingAction::Asm, &dumpSummary),
				"H5a dump existing _replace.txt succeeds");
			HRequire(dumpSummary == L"already exists in ShaderFixes", "H5a existing fix summary");
			WIN32_FILE_ATTRIBUTE_DATA newAttr{};
			HRequire(GetFileAttributesExW(vsFixPath.c_str(), GetFileExInfoStandard, &newAttr) != 0, "H5a stat touched fix");
			HRequire(CompareFileTime(&newAttr.ftLastWriteTime, &oldFt) > 0, "H5a existing .txt mtime touched on Mark*");
			HRequire(readText(vsFixPath).find("Hero Rim Light") != std::string::npos, "H5a existing .txt not overwritten");

			// Create second conflicting file (<hash>-vs.txt alongside <hash>-vs_replace.txt)
			char vsAsmName[64];
			std::snprintf(vsAsmName, sizeof(vsAsmName), "%016llx-vs.txt", static_cast<unsigned long long>(vsHash));
			writeText(shaderFixesDir / vsAsmName, "// conflicting asm\n");
			HRequire(DX12HuntDumpMarkedShader("vs", vsHash, DX12HuntMarkingAction::Asm, &dumpSummary),
				"H5a conflicting fix returns true");
			HRequire(dumpSummary.find(L"conflict") != std::wstring::npos, "H5a conflict summary emitted");
			wchar_t warnText[256]{};
			DX12OverlayStatusState::GetTransientStatus(warnText, ARRAYSIZE(warnText), nullptr);
			HRequire(std::wstring(warnText).find(L"Conflicting ShaderFixes") != std::wstring::npos,
				"H5a conflict sets overlay warning");

			// Orphan .bin without .txt for psHash must NOT overwrite and must NOT touch .bin mtime
			char psBinName[64];
			std::snprintf(psBinName, sizeof(psBinName), "%016llx-ps.bin", static_cast<unsigned long long>(psHash));
			const auto psBinPath = shaderFixesDir / psBinName;
			writeText(psBinPath, "BIN");
			{
				HANDLE fh = CreateFileW(psBinPath.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
					nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
				HRequire(fh != INVALID_HANDLE_VALUE && SetFileTime(fh, nullptr, nullptr, &oldFt) != 0, "H5a age psBinPath");
				CloseHandle(fh);
			}
			HRequire(DX12HuntDumpMarkedShader("ps", psHash, DX12HuntMarkingAction::Asm, &dumpSummary),
				"H5a orphan .bin handled");
			HRequire(dumpSummary == L"cached .bin exists without .txt", "H5a orphan .bin summary");
			WIN32_FILE_ATTRIBUTE_DATA binAttr{};
			HRequire(GetFileAttributesExW(psBinPath.c_str(), GetFileExInfoStandard, &binAttr) != 0, "H5a stat psBinPath");
			HRequire(CompareFileTime(&binAttr.ftLastWriteTime, &oldFt) == 0, "H5a orphan .bin mtime NOT touched");
		}

		// 4d. track_region_hashes=1 clamped overlay_buffer_hash_lifetime to 0 + lower_bound stepping after expiry!
		{
			// Compute sorted order of the 3 distinct IBs so we expire the middle one cleanly.
			const std::array<std::pair<uint32_t, std::pair<ID3D12Resource *, UINT>>, 3> ibs = {{
				{ DX12HashIaBufferContentView(ib1->GetGPUVirtualAddress(), 64, 0, DXGI_FORMAT_R16_UINT, 0), { ib1.Get(), 64 } },
				{ DX12HashIaBufferContentView(ib2->GetGPUVirtualAddress(), 128, 0, DXGI_FORMAT_R16_UINT, 0), { ib2.Get(), 128 } },
				{ DX12HashIaBufferContentView(ib3->GetGPUVirtualAddress(), 192, 0, DXGI_FORMAT_R16_UINT, 0), { ib3.Get(), 192 } },
			}};
			auto sortedIbs = ibs;
			std::sort(sortedIbs.begin(), sortedIbs.end(),
				[](const auto &a, const auto &b) { return a.first < b.first; });
			HRequire(sortedIbs[0].first < sortedIbs[1].first && sortedIbs[1].first < sortedIbs[2].first,
				"H5a 3 distinct sorted IB hashes");

			DX12HuntResetSelection();
			DX12HuntNextIB();
			for (const auto &entry : sortedIbs)
				recordHuntDraw(entry.second.first, entry.second.second, 3, 0, 0, 0);
			DX12HuntOnPresent(); // IB:1/3 -> sortedIbs[0]
			DX12HuntNextIB();    // IB:2/3 -> sortedIbs[1] (the middle hash!)
			wchar_t midHex[32];
			swprintf_s(midHex, L"IB %08x", sortedIbs[1].first);
			DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
			HRequire(std::wstring(overlayBuf).find(midHex) != std::wstring::npos, "H5a selected middle IB hash");

			// Submit only sortedIbs[0] and sortedIbs[2] for 2 presents -> lifetime=0 expires sortedIbs[1]!
			for (int f = 0; f < 2; ++f) {
				recordHuntDraw(sortedIbs[0].second.first, sortedIbs[0].second.second, 3, 0, 0, 0);
				recordHuntDraw(sortedIbs[2].second.first, sortedIbs[2].second.second, 3, 0, 0, 0);
				DX12HuntOnPresent();
			}
			DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
			HRequire(std::wstring(overlayBuf).find(L"IB:0/2") != std::wstring::npos,
				"H5a track_region_hashes=1 clamped lifetime to 0 and expired middle IB");

			// Pressing Next after expiry must step via lower_bound(mid) to sortedIbs[2] (NOT sortedIbs[0])!
			DX12HuntNextIB();
			wchar_t hiHex[32], loHex[32];
			swprintf_s(hiHex, L"IB %08x", sortedIbs[2].first);
			swprintf_s(loHex, L"IB %08x", sortedIbs[0].first);
			DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
			HRequire(std::wstring(overlayBuf).find(hiHex) != std::wstring::npos,
				"H5a NextIB after expiry stepped via lower_bound to higher hash");

			// Now test PrevIB after expiry -> must step via lower_bound(mid) - 1 to sortedIbs[0]!
			recordHuntDraw(sortedIbs[1].second.first, sortedIbs[1].second.second, 3, 0, 0, 0);
			DX12HuntOnPresent();
			// Step to sortedIbs[1]
			for (int s = 0; s < 4; ++s) {
				DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
				if (std::wstring(overlayBuf).find(midHex) != std::wstring::npos)
					break;
				DX12HuntNextIB();
			}
			HRequire(std::wstring(overlayBuf).find(midHex) != std::wstring::npos, "H5a re-selected middle IB");
			for (int f = 0; f < 2; ++f) {
				recordHuntDraw(sortedIbs[0].second.first, sortedIbs[0].second.second, 3, 0, 0, 0);
				recordHuntDraw(sortedIbs[2].second.first, sortedIbs[2].second.second, 3, 0, 0, 0);
				DX12HuntOnPresent();
			}
			DX12HuntPreviousIB();
			DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
			HRequire(std::wstring(overlayBuf).find(loHex) != std::wstring::npos,
				"H5a PreviousIB after expiry stepped via lower_bound-1 to lower hash");
		}

		// 4e. 60-second TimeoutHuntingBuffers
		{
			DX12HuntNextVS();
			recordHuntDraw(ib1.Get(), 64, 3, 0, 0, 0);
			DX12HuntOnPresent();
			DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
			HRequire(std::wstring(overlayBuf).find(L"VS:1/1") != std::wstring::npos, "H5a VS visited before timeout");
			const ULONGLONG now = GetTickCount64();
			HRequire(!DX12HuntCheckBufferTimeout(now + 30000ULL), "H5a 30s idle does NOT timeout hunting buffers");
			DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
			HRequire(std::wstring(overlayBuf).find(L"VS:1/1") != std::wstring::npos, "H5a VS preserved before 60s");
			HRequire(DX12HuntCheckBufferTimeout(now + 65000ULL), "H5a >60s idle triggers TimeoutHuntingBuffers");
			DX12HuntComposeOverlayText(overlayBuf, ARRAYSIZE(overlayBuf));
			HRequire(std::wstring(overlayBuf).find(L"VS:0/0") != std::wstring::npos &&
				std::wstring(overlayBuf).find(L"IB:0/0") != std::wstring::npos,
				"H5a TimeoutHuntingBuffers cleared visited shader and buffer lists");
		}
	}

	DX12HuntResetSelection();
	DX12HuntApplyConfiguration(HUNTING_MODE_DISABLED);
	DX12ClearShaderRuntimeUsage();
	Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(false);
	loadIni("[Constants]\n");
	ctx.DumpDebugMessages();
	HRequire(ctx.debugErrorCount == 0, "H5a zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H5a Shaders, CustomShaders, FrameAnalysis & Hunting Parity");
}

static std::string gH5bLastLockCycleWarning;
static void H5bLockCycleCallback(const char *msg)
{
	gH5bLastLockCycleWarning = msg ? msg : "";
}

static UINT64 ParseJsonUint64Field(const std::string &json, const char *key)
{
	const std::string needle = std::string("\"") + key + "\":";
	const size_t pos = json.find(needle);
	if (pos == std::string::npos)
		return 0;
	size_t i = pos + needle.size();
	while (i < json.size() && (json[i] == ' ' || json[i] == '\t'))
		++i;
	UINT64 value = 0;
	while (i < json.size() && json[i] >= '0' && json[i] <= '9') {
		value = value * 10 + static_cast<UINT64>(json[i] - '0');
		++i;
	}
	return value;
}

void TestH5bRuntimeOverlayMcpParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	HGpuContext ctx(device);
	auto waitIdle = [&]() {
		++ctx.fenceValue;
		HCheckHr(ctx.queue->Signal(ctx.fence.Get(), ctx.fenceValue), "H5b waitIdle signal");
		if (ctx.fence->GetCompletedValue() < ctx.fenceValue) {
			HCheckHr(ctx.fence->SetEventOnCompletion(ctx.fenceValue, ctx.fenceEvent), "H5b waitIdle event");
			HRequire(WaitForSingleObject(ctx.fenceEvent, 15000) == WAIT_OBJECT_0, "H5b waitIdle wait");
		}
	};
	ID3D12CommandQueue *nativeQueue =
		reinterpret_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(ctx.queue.Get()));
	ID3D12GraphicsCommandList *nativeList =
		reinterpret_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get()));

	const auto dir = std::filesystem::temp_directory_path() /
		("dx12_h5b_parity_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	auto writeBytes = [](const std::filesystem::path &path, const void *data, size_t len) {
		std::error_code mkEc;
		std::filesystem::create_directories(path.parent_path(), mkEc);
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		HRequire(out.good(), "H5b writeBytes open");
		if (len > 0)
			out.write(static_cast<const char *>(data), static_cast<std::streamsize>(len));
		out.close();
		HRequire(out.good(), "H5b writeBytes flush");
	};
	auto writeText = [&](const std::filesystem::path &path, const std::string &text) {
		writeBytes(path, text.data(), text.size());
	};
	auto readText = [](const std::filesystem::path &path) -> std::string {
		std::ifstream in(path, std::ios::binary);
		if (!in.good())
			return {};
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	};
	auto loadIni = [&](const std::string &body, std::wstring *statusOut = nullptr,
		bool *warnOut = nullptr, bool *errOut = nullptr) -> bool {
		const auto iniPath = dir / "d3dx.ini";
		writeText(iniPath, body);
		const bool ok = DX12ModRuntimeLoad(iniPath.c_str(), statusOut, warnOut, errOut, DX12ModLoadReason::UserReload);
		if (ok)
			DX12ModRefreshRuntimeStateAfterReload();
		return ok;
	};

	// =========================================================================
	// 1. DLL Version Resource & Version String
	// =========================================================================
	{
		const char *ver = MigotoDx12FileVersionString();
		HRequire(ver && ver[0] != '\0', "H5b version string non-empty");
		int dots = 0;
		for (const char *p = ver; *p; ++p) {
			if (*p == '.')
				++dots;
			else
				HRequire(*p >= '0' && *p <= '9', "H5b version string digits and dots");
		}
		HRequire(dots == 3, "H5b version string has 4 numeric components (X.Y.Z.W)");
	}

	// =========================================================================
	// 2. 4-Tier Logging in Release & TIMING
	// =========================================================================
	{
		const auto logDir = dir / "log_test";
		std::filesystem::create_directories(logDir, ec);
		const auto logFile = logDir / "d3d12_log.txt";
		const auto iniPath = logDir / "d3dx.ini";

		// 2a. Disabled: opens no log file, emits nothing
		writeText(iniPath, "[Logging]\nlog_level = disabled\n");
		HRequire(DX12DiagLog::ConfigureFromIni(iniPath.c_str(), logDir.c_str()), "H5b log disabled configure");
		HRequire(DX12DiagLog::GetVerbosity() == migoto::LogVerbosity::DISABLED, "H5b log verbosity DISABLED");
		HRequire(!DX12DiagLog::IsLogOpen(), "H5b log disabled does not open file");
		HRequire(!DX12DiagLog::CanEmit(migoto::LogVerbosity::WARNING), "H5b disabled suppresses WARNING");
		HRequire(!std::filesystem::exists(logFile), "H5b disabled creates no d3d12_log.txt");

		// 2b. Warning tier: emits WARNING, suppresses INFO and DEBUG
		writeText(iniPath, "[Logging]\nlog_level = warning\nunbuffered = 1\n");
		DX12DiagLog::SetUnbuffered(true);
		HRequire(DX12DiagLog::ConfigureFromIni(iniPath.c_str(), logDir.c_str()), "H5b log warning configure");
		HRequire(DX12DiagLog::GetVerbosity() == migoto::LogVerbosity::WARNING, "H5b log verbosity WARNING");
		HRequire(DX12DiagLog::IsLogOpen(), "H5b warning opens d3d12_log.txt");
		DX12_LOG_WARNING("H5bWarnTier", "\"marker\":\"warn_only_visible\"");
		DX12_LOG("H5bInfoTier", "\"marker\":\"info_must_be_suppressed\"");
		DX12_LOG_DEBUG("H5bDebugTier", "\"marker\":\"debug_must_be_suppressed\"");
		DX12DiagLog::Close();
		const std::string warnLog = readText(logFile);
		HRequire(warnLog.find("warn_only_visible") != std::string::npos, "H5b WARNING tier emits warning line");
		HRequire(warnLog.find("info_must_be_suppressed") == std::string::npos, "H5b WARNING tier suppresses INFO line");
		HRequire(warnLog.find("debug_must_be_suppressed") == std::string::npos, "H5b WARNING tier suppresses DEBUG line");

		// 2c. Info tier (legacy calls=1): emits WARNING & INFO, suppresses DEBUG
		writeText(iniPath, "[Logging]\ncalls = 1\ndebug = 0\n");
		HRequire(DX12DiagLog::ConfigureFromIni(iniPath.c_str(), logDir.c_str()), "H5b log info configure");
		HRequire(DX12DiagLog::GetVerbosity() == migoto::LogVerbosity::INFO, "H5b calls=1 resolves to INFO");
		DX12_LOG_WARNING("H5bWarnTier", "\"marker\":\"info_tier_warn\"");
		DX12_LOG("H5bInfoTier", "\"marker\":\"info_tier_info\"");
		DX12_LOG_DEBUG("H5bDebugTier", "\"marker\":\"info_tier_debug_suppressed\"");
		DX12DiagLog::Close();
		const std::string infoLog = readText(logFile);
		HRequire(infoLog.find("info_tier_warn") != std::string::npos, "H5b INFO tier emits warning");
		HRequire(infoLog.find("info_tier_info") != std::string::npos, "H5b INFO tier emits info");
		HRequire(infoLog.find("info_tier_debug_suppressed") == std::string::npos, "H5b INFO tier suppresses debug");

		// 2d. Debug tier: emits WARNING, INFO, and DEBUG
		writeText(iniPath, "[Logging]\nlog_level = debug\n");
		HRequire(DX12DiagLog::ConfigureFromIni(iniPath.c_str(), logDir.c_str()), "H5b log debug configure");
		HRequire(DX12DiagLog::GetVerbosity() == migoto::LogVerbosity::DEBUG, "H5b log_level=debug resolves to DEBUG");
		DX12_LOG_DEBUG("H5bDebugTier", "\"marker\":\"debug_tier_visible\"");
		DX12DiagLog::Close();
		const std::string dbgLog = readText(logFile);
		HRequire(dbgLog.find("debug_tier_visible") != std::string::npos, "H5b DEBUG tier emits debug line");

		DX12DiagLog::SetUnbuffered(false);
		DX12DiagLog::ApplyVerbosity(migoto::LogVerbosity::DISABLED);
	}

	// =========================================================================
	// 3. Crash Diagnostics (CrashDumps directory, %TEMP% fallback, worker-thread MiniDump)
	// =========================================================================
	{
		const auto crashBase = dir / "crash_base";
		std::filesystem::create_directories(crashBase, ec);
		wchar_t resolvedDir[MAX_PATH] = {};
		HRequire(DX12CrashReportResolveDumpDirectory(crashBase.c_str(), resolvedDir, ARRAYSIZE(resolvedDir)),
			"H5b CrashDumps directory resolved");
		HRequire(std::wstring(resolvedDir).find(L"CrashDumps") != std::wstring::npos,
			"H5b CrashDumps path contains CrashDumps");

		// Unwritable / impossible base path must fall back to %TEMP%\3Dmigoto-DX12-CrashDumps
		wchar_t fallbackDir[MAX_PATH] = {};
		HRequire(DX12CrashReportResolveDumpDirectory(L"?:\\nonexistent_invalid_dir\\<>|", fallbackDir, ARRAYSIZE(fallbackDir)),
			"H5b unwritable base dir falls back to %TEMP% CrashDumps");
		HRequire(std::wstring(fallbackDir).find(L"3Dmigoto-DX12-CrashDumps") != std::wstring::npos,
			"H5b fallback path uses 3Dmigoto-DX12-CrashDumps");

		// Worker-thread MiniDumpWriteDump produces a real MDMP file
		wchar_t dumpPath[MAX_PATH] = {};
		HRequire(DX12CrashReportWriteMinidumpToDirectory(crashBase.c_str(), dumpPath, ARRAYSIZE(dumpPath)),
			"H5b worker-thread MiniDumpWriteDump succeeded");
		const std::string dumpBytes = readText(dumpPath);
		HRequire(dumpBytes.size() >= 64 && dumpBytes.compare(0, 4, "MDMP") == 0,
			"H5b minidump starts with valid MDMP magic header");
	}

	// =========================================================================
	// 4. [Logging] debug_locks Lock-Order Cycle Detector
	// =========================================================================
	{
		DX12LockOrderChecker::Reset();
		gH5bLastLockCycleWarning.clear();
		DX12LockOrderChecker::SetWarningCallback(&H5bLockCycleCallback);

		SRWLOCK lockA = SRWLOCK_INIT;
		SRWLOCK lockB = SRWLOCK_INIT;
		SRWLOCK lockC = SRWLOCK_INIT;

		// Disabled: zero-cost path reports no cycles even on AB-BA
		DX12LockOrderChecker::SetEnabled(false);
		{
			DX12ScopedSrwExclusiveLock a(&lockA, "LockA");
			DX12ScopedSrwExclusiveLock b(&lockB, "LockB");
		}
		{
			DX12ScopedSrwExclusiveLock b(&lockB, "LockB");
			DX12ScopedSrwExclusiveLock a(&lockA, "LockA");
		}
		HRequire(DX12LockOrderChecker::CycleCount() == 0, "H5b debug_locks=0 reports 0 cycles");

		// Enabled via d3dx.ini reload
		HRequire(loadIni("[Logging]\ndebug_locks = 1\n[Constants]\n"), "H5b reload with debug_locks=1");
		HRequire(DX12LockOrderChecker::IsEnabled(), "H5b debug_locks=1 enables DX12LockOrderChecker");

		// Direct AB-BA cycle detection
		{
			DX12ScopedSrwExclusiveLock a(&lockA, "LockA");
			DX12ScopedSrwExclusiveLock b(&lockB, "LockB");
		}
		HRequire(DX12LockOrderChecker::CycleCount() == 0, "H5b consistent A->B order has 0 cycles");
		{
			DX12ScopedSrwExclusiveLock b(&lockB, "LockB");
			DX12ScopedSrwExclusiveLock a(&lockA, "LockA");
		}
		HRequire(DX12LockOrderChecker::CycleCount() == 1, "H5b direct B->A inversion detected");
		HRequire(gH5bLastLockCycleWarning.find("LockA") != std::string::npos &&
			gH5bLastLockCycleWarning.find("LockB") != std::string::npos,
			"H5b lock cycle warning names both locks");

		// Transitive A -> B -> C -> A cycle detection
		{
			DX12ScopedSrwExclusiveLock b(&lockB, "LockB");
			DX12ScopedSrwExclusiveLock c(&lockC, "LockC");
		}
		HRequire(DX12LockOrderChecker::CycleCount() == 1, "H5b B->C introduces no cycle");
		{
			DX12ScopedSrwExclusiveLock c(&lockC, "LockC");
			DX12ScopedSrwExclusiveLock a(&lockA, "LockA");
		}
		HRequire(DX12LockOrderChecker::CycleCount() == 2, "H5b transitive C->A->B->C cycle detected");

		HRequire(loadIni("[Logging]\ndebug_locks = 0\n[Constants]\n"), "H5b reload with debug_locks=0");
		HRequire(!DX12LockOrderChecker::IsEnabled(), "H5b debug_locks=0 disables DX12LockOrderChecker");
		DX12LockOrderChecker::SetWarningCallback(nullptr);
		DX12LockOrderChecker::Reset();
	}

	// =========================================================================
	// 5. [Device] upscale_mode = 1, Window Hooks Lifecycle, force_full_screen_on_key
	// =========================================================================
	{
		// 5a. upscale_mode = 1 secondary swap chain on real WARP device
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
		wc.lpszClassName = L"DX12H5bUpscaleTestWnd";
		RegisterClassExW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H5b", WS_POPUP, 0, 0, 128, 128,
			nullptr, nullptr, wc.hInstance, nullptr);
		HRequire(hwnd != nullptr, "H5b test HWND created");

		DX12DeviceSettings devSettings{};
		devSettings.upscaling = 1;
		devSettings.upscaleMode = 1;
		devSettings.width = 128;
		devSettings.height = 128;
		DX12DeviceConfig::Apply(devSettings);

		ComPtr<IDXGIFactory4> rawFactory = factory;
		void *wrappedFactoryPtr = rawFactory.Detach();
		HRequire(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &wrappedFactoryPtr),
			"H5b wrap factory for upscale_mode=1");
		ComPtr<IDXGIFactory4> wf;
		wf.Attach(static_cast<IDXGIFactory4 *>(wrappedFactoryPtr));

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 64;
		scDesc.Height = 64;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

		ComPtr<IDXGISwapChain1> sc1;
		HCheckHr(wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
			"H5b CreateSwapChainForHwnd with upscale_mode=1");
		ComPtr<IDXGISwapChain3> sc3;
		HCheckHr(sc1.As(&sc3), "H5b QI IDXGISwapChain3");
		IDXGISwapChain *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc3.Get()));
		HRequire(DX12DeviceConfig::IsFakeSwapChainActive(nativeSc),
			"H5b upscale_mode=1 created real secondary swap chain");

		ComPtr<ID3D12Resource> fakeBb0;
		HCheckHr(sc3->GetBuffer(0, IID_PPV_ARGS(&fakeBb0)), "H5b GetBuffer(0) from secondary swapchain");
		HRequire(fakeBb0->GetDesc().Width == 64 && fakeBb0->GetDesc().Height == 64,
			"H5b secondary swapchain backbuffer matches game size 64x64");
		fakeBb0.Reset();

		HCheckHr(sc3->Present(0, 0), "H5b Present with upscale_mode=1 secondary swapchain");
		waitIdle();
		HCheckHr(sc3->ResizeBuffers(2, 96, 96, DXGI_FORMAT_R8G8B8A8_UNORM, 0),
			"H5b ResizeBuffers with upscale_mode=1 secondary swapchain");
		HRequire(DX12DeviceConfig::IsFakeSwapChainActive(nativeSc),
			"H5b secondary swapchain stays active after ResizeBuffers");
		ComPtr<ID3D12Resource> fakeBbResized;
		HCheckHr(sc3->GetBuffer(0, IID_PPV_ARGS(&fakeBbResized)), "H5b GetBuffer(0) after ResizeBuffers");
		HRequire(fakeBbResized->GetDesc().Width == 96 && fakeBbResized->GetDesc().Height == 96,
			"H5b resized secondary swapchain backbuffer is 96x96");
		fakeBbResized.Reset();
		waitIdle();
		sc3.Reset();
		sc1.Reset();
		wf.Reset();
		DX12DeviceConfig::Reset();

		// 5b. Window hooks: WM_SETCURSOR tracks cursor when hide_cursor=0, Shutdown unhooks cleanly
		DX12DeviceWindowHooks::InstallMouseHooksIfNeeded(false);
		HRequire(DX12DeviceWindowHooks::AreMouseHooksInstalled(), "H5b mouse hooks installed");
		DefWindowProcW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		HRequire(DX12DeviceWindowHooks::TrackedCursor() == wc.hCursor,
			"H5b DefWindowProcW WM_SETCURSOR tracks class cursor even with hide_cursor=0");
		DX12DeviceWindowHooks::Shutdown();
		HRequire(!DX12DeviceWindowHooks::AreMouseHooksInstalled(), "H5b Shutdown removes mouse hooks");
		HRequire(!DX12DeviceWindowHooks::IsSetWindowPosHooked(), "H5b Shutdown removes SetWindowPos hook");

		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);

		// 5c. force_full_screen_on_key posts error notice when no active swap chain exists
		DX12RuntimeState::SetActiveSwapChain(nullptr);
		DX12OverlayStatusState::SetShowWarnings(true);
		DX12OverlayStatusState::ClearNotices();
		DX12UiActions::Apply(static_cast<LONG64>(DX12UiActionBits::ForceFullScreen));
		wchar_t fsNotice[256] = {};
		HRequire(DX12OverlayStatusState::GetTransientStatus(fsNotice, ARRAYSIZE(fsNotice), nullptr),
			"H5b force_full_screen_on_key posts notice when swapchain absent");
		HRequire(std::wstring(fsNotice).find(L"no active swap chain") != std::wstring::npos,
			"H5b force_full_screen_on_key error explains missing swapchain");
		DX12OverlayStatusState::ClearNotices();
	}

	// =========================================================================
	// 6. [Loader], [System] proxy_d3d12, Conflicting d3dx.ini, UTF-16/UTF-8, [Input], [Key*]
	// =========================================================================
	{
		// 6a. ProcessGate: pipe-separated targets, UNC/\\?\ normalization, check_target_even_without_loader, subtree, rundll32
		const auto gateIni = dir / "gate_d3dx.ini";
		writeText(gateIni,
			"[Loader]\n"
			"targets = Alpha.exe | Beta.exe\n"
			"check_target_even_without_loader = 1\n");
		const auto dMatch = D3D12ProcessGateUtils::EvaluateForPaths(
			L"\\\\?\\C:\\Game\\d3d12.dll", L"\\\\?\\C:\\Game\\Bin\\Beta.exe", gateIni.c_str());
		HRequire(dMatch.allowed && dMatch.role == D3D12ProcessGateRoleTargetRuntime,
			"H5b ProcessGate matches pipe-separated targets with \\\\?\\ prefix");
		const auto dReject = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll", L"C:\\Game\\Gamma.exe", gateIni.c_str());
		HRequire(!dReject.allowed,
			"H5b ProcessGate check_target_even_without_loader=1 rejects non-target without loader=");
		const auto dRundll = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll", L"C:\\Windows\\System32\\rundll32.exe", gateIni.c_str());
		HRequire(dRundll.allowed && dRundll.role == D3D12ProcessGateRoleBootstrapOnly,
			"H5b ProcessGate allows rundll32.exe as bootstrap");

		writeText(gateIni, "[Loader]\ntarget = Alpha.exe\ncheck_target_even_without_loader = 0\n");
		const auto dSubtree = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll", L"C:\\Game\\Bin\\Win64\\Other.exe", gateIni.c_str());
		HRequire(dSubtree.allowed && dSubtree.role == D3D12ProcessGateRoleTargetRuntime,
			"H5b ProcessGate without loader allows subdirectory process");

		// 6b. [System] proxy_d3d12 resolution + self-load recursion guard
		const auto proxyDir = dir / "proxy_test";
		std::filesystem::create_directories(proxyDir, ec);
		const auto fakeSelfDll = proxyDir / "d3d12.dll";
		const auto customChainDll = proxyDir / "d3d12_chain.dll";
		const auto proxyIni = proxyDir / "d3dx.ini";
		writeText(fakeSelfDll, "stub");
		writeText(customChainDll, "stub");

		writeText(proxyIni, "[System]\nproxy_d3d12 = d3d12_chain.dll\n");
		std::wstring resolvedProxy;
		bool usedCustom = false;
		bool blockedSelf = false;
		HRequire(D3D12ProxyRuntime::ResolveTargetPath(
			fakeSelfDll.c_str(), proxyIni.c_str(), &resolvedProxy, &usedCustom, &blockedSelf),
			"H5b ResolveTargetPath custom proxy_d3d12");
		HRequire(usedCustom && !blockedSelf &&
			_wcsicmp(resolvedProxy.c_str(), customChainDll.c_str()) == 0,
			"H5b proxy_d3d12 resolves relative path next to module");

		writeText(proxyIni, "[System]\nproxy_d3d12 = d3d12.dll\n");
		HRequire(D3D12ProxyRuntime::ResolveTargetPath(
			fakeSelfDll.c_str(), proxyIni.c_str(), &resolvedProxy, &usedCustom, &blockedSelf),
			"H5b ResolveTargetPath self-load guard");
		HRequire(!usedCustom && blockedSelf &&
			resolvedProxy.find(L"d3d12.dll") != std::wstring::npos &&
			_wcsicmp(resolvedProxy.c_str(), fakeSelfDll.c_str()) != 0,
			"H5b proxy_d3d12 blocks self-load and falls back to System32\\d3d12.dll");

		// 6c. Conflicting d3dx.ini detection
		const auto dirA = dir / "conflict_a";
		const auto dirB = dir / "conflict_b";
		writeText(dirA / "d3dx.ini", "[Constants]\n");
		writeText(dirB / "d3dx.ini", "[Constants]\n");
		const std::wstring conflict = Bunny::MigotoConfigLocator::DetectConflictingConfigPaths(
			(dirA / "d3dx.ini").c_str(), dirA.c_str(), dirB.c_str());
		HRequire(!conflict.empty() && conflict.find(L"conflict_b") != std::wstring::npos,
			"H5b DetectConflictingConfigPaths flags second d3dx.ini");
		const std::wstring noConflict = Bunny::MigotoConfigLocator::DetectConflictingConfigPaths(
			(dirA / "d3dx.ini").c_str(), dirA.c_str(), dirA.c_str());
		HRequire(noConflict.empty(), "H5b DetectConflictingConfigPaths returns empty for same canonical ini");

		// 6d. UTF-16 BOM rejection & invalid UTF-8 line-number warning
		const auto utf16Path = dir / "utf16.ini";
		const unsigned char utf16Bytes[] = { 0xFF, 0xFE, '[', 0, 'C', 0, ']', 0 };
		writeBytes(utf16Path, utf16Bytes, sizeof(utf16Bytes));
		Bunny::MigotoIniLoadResult utf16Res;
		HRequire(Bunny::MigotoIniLoader::LoadWithIncludes(utf16Path.c_str(), &utf16Res),
			"H5b UTF-16 BOM load call returned");
		HRequire(utf16Res.loadedFiles.empty(), "H5b UTF-16 BOM ini rejected (not loaded)");
		HRequire(!utf16Res.errors.empty() &&
			utf16Res.errors.front().find(L"UTF-16") != std::wstring::npos,
			"H5b UTF-16 rejection reports UTF-16 error");

		const auto badUtf8Path = dir / "bad_utf8.ini";
		const std::string badUtf8 = "[Constants]\nglobal $ok = 1\n; line 3 invalid utf8 \xC3\x28\n";
		writeBytes(badUtf8Path, badUtf8.data(), badUtf8.size());
		Bunny::MigotoIniLoadResult badUtf8Res;
		HRequire(Bunny::MigotoIniLoader::LoadWithIncludes(badUtf8Path.c_str(), &badUtf8Res),
			"H5b invalid UTF-8 falls back cleanly to ANSI");
		bool sawLine3Warn = false;
		for (const auto &w : badUtf8Res.warnings) {
			if (w.find(L":3") != std::wstring::npos && w.find(L"UTF-8") != std::wstring::npos)
				sawLine3Warn = true;
		}
		HRequire(sawLine3Warn, "H5b invalid UTF-8 emits line-number warning (:3)");

		// 6e. [Input] optimize_hotkey_dispatch & [Key*] locked/undeclared $var warnings
		const auto keyIniPath = dir / "keys_test.ini";
		writeText(keyIniPath,
			"[Constants]\n"
			"global $cond = 0\n"
			"global $val = 0\n"
			"global $locked = 5\n"
			"[Input]\n"
			"optimize_hotkey_dispatch = 0\n"
			"[KeyOptTest]\n"
			"key = F2\n"
			"condition = $cond == 1\n"
			"$val = 1\n"
			"$locked = 9\n"
			"$undeclared_var = 7\n"
			"[KeyOptTest2]\n"
			"key = F2\n"
			"$val = 2\n");
		Bunny::MigotoIniLoadResult keyLoad;
		HRequire(Bunny::MigotoIniLoader::LoadWithIncludes(keyIniPath.c_str(), &keyLoad), "H5b keys_test load");
		std::vector<std::wstring> inputWarnings;
		DX12HuntingHotkeys::Bindings parsedInput;
		parsedInput.ReadInputSettings(keyLoad.document, inputWarnings, true);
		HRequire(!parsedInput.optimizeHotkeyDispatch, "H5b optimize_hotkey_dispatch = 0 parsed as false");

		MigotoCommandVmUtils::GlobalVariables testDecls;
		testDecls.values[L"$cond"] = 0.0;
		testDecls.values[L"$val"] = 0.0;
		testDecls.values[L"$locked"] = 5.0;
		testDecls.locked.insert(L"$locked");
		std::vector<std::wstring> keyWarnings;
		auto keyBindings = Bunny::MigotoKeyBindingUtils::ReadIniParamOverrides(
			keyLoad.document, &keyWarnings, 0, &testDecls);
		Bunny::MigotoKeyBindingUtils::ReadInputBindings(
			keyLoad.document, keyBindings, &keyWarnings, &testDecls);
		HRequire(keyBindings.size() == 2 && !keyBindings[0].condition.empty(),
			"H5b [Key*] condition validated against declaredGlobals");
		bool sawLockedWarn = false;
		bool sawUndeclaredWarn = false;
		bool sawFalseValWarn = false;
		for (const auto &w : keyWarnings) {
			HRequire(w.find(L"$$") == std::wstring::npos, "H5b [Key*] warning has no duplicate $$ prefix");
			if (w.find(L"locked global") != std::wstring::npos && w.find(L"$locked") != std::wstring::npos)
				sawLockedWarn = true;
			if (w.find(L"undeclared variable") != std::wstring::npos && w.find(L"$undeclared_var") != std::wstring::npos)
				sawUndeclaredWarn = true;
			if (w.find(L"$val") != std::wstring::npos)
				sawFalseValWarn = true;
		}
		HRequire(sawLockedWarn, "H5b [Key*] warns on locked global $locked");
		HRequire(sawUndeclaredWarn, "H5b [Key*] warns on undeclared $undeclared_var");
		HRequire(!sawFalseValWarn, "H5b [Key*] does not warn on declared unlocked $val");

		// Test ProcessBindings optimizeDispatch=true (1 VK read shared across both F2 bindings)
		// vs optimizeDispatch=false (2 per-binding VK reads), matching DX11 semantics.
		MigotoCommandVmUtils::SetGlobal(L"$cond", 0.0);
		Bunny::MigotoKeyBindingUtils::FrameState frameState;
		int pollCountOptOn = 0;
		Bunny::MigotoKeyBindingUtils::ProcessBindings(
			keyBindings, frameState,
			[&](int) { ++pollCountOptOn; return false; },
			{}, [](const std::wstring &, bool) {}, GetTickCount64,
			migoto::InputDisableScope::NONE, nullptr, true);
		HRequire(pollCountOptOn == 1, "H5b optimize_hotkey_dispatch=1 shares one VK read per frame across bindings");

		int pollCountOptOff = 0;
		Bunny::MigotoKeyBindingUtils::ProcessBindings(
			keyBindings, frameState,
			[&](int) { ++pollCountOptOff; return false; },
			{}, [](const std::wstring &, bool) {}, GetTickCount64,
			migoto::InputDisableScope::NONE, nullptr, false);
		HRequire(pollCountOptOff == 2, "H5b optimize_hotkey_dispatch=0 performs per-binding VK reads");
	}

	// =========================================================================
	// 7. Overlay: Stacked 10-Notice Queue, 5 Severities, show_warnings=0, First-Present Timer, CJK WARP Render
	// =========================================================================
	{
		DX12OverlayStatusState::SetShowWarnings(true);
		DX12OverlayStatusState::ClearNotices();

		// 7a. 10-slot cap
		for (int i = 0; i < 12; ++i) {
			const std::wstring msg = L"Notice #" + std::to_wstring(i);
			DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Notice, msg.c_str(), 5000);
		}
		std::vector<DX12OverlayNotice> active;
		HRequire(DX12OverlayStatusState::CollectActiveNotices(active, 10000ULL), "H5b stacked notices collected");
		HRequire(active.size() == DX12OverlayStatusState::kMaxNotices, "H5b notice queue capped at 10 slots");
		HRequire(active.front().text == L"Notice #2" && active.back().text == L"Notice #11",
			"H5b notice queue retains newest 10 entries in FIFO order");

		// 7b. First-Present timer start & expiration
		DX12OverlayStatusState::ClearNotices();
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Notice, L"Startup notice", 5000);
		// HasActiveNotices does NOT start timer; even far later before first Present it stays alive
		HRequire(DX12OverlayStatusState::HasActiveNotices(90000ULL), "H5b notice stays alive before first Present");
		HRequire(DX12OverlayStatusState::CollectActiveNotices(active, 100000ULL) && active.size() == 1,
			"H5b first Present starts expiration timer");
		HRequire(active[0].expireTick == 105000ULL, "H5b expiration tick = firstPresent + durationMs");
		HRequire(DX12OverlayStatusState::CollectActiveNotices(active, 104000ULL) && active.size() == 1,
			"H5b notice remains active before expiry");
		HRequire(!DX12OverlayStatusState::CollectActiveNotices(active, 105001ULL) && active.empty(),
			"H5b notice expires after durationMs");

		// 7c. show_warnings = 0 suppresses Dire/Warning/WarningMonospace/Notice but allows Info
		DX12OverlayStatusState::SetShowWarnings(false);
		DX12OverlayStatusState::SetError(L"Dire suppressed");
		DX12OverlayStatusState::SetWarning(L"Warning suppressed");
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::WarningMonospace, L"Mono suppressed");
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Notice, L"Notice suppressed");
		HRequire(!DX12OverlayStatusState::HasActiveNotices(), "H5b show_warnings=0 suppresses Dire/Warning/Mono/Notice");
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Info, L"Info allowed");
		HRequire(DX12OverlayStatusState::CollectActiveNotices(active, 200000ULL) && active.size() == 1 &&
			active[0].text == L"Info allowed", "H5b show_warnings=0 still shows Info");
		DX12OverlayStatusState::SetShowWarnings(true);

		// 7d. ClearNotices() on reload
		HRequire(loadIni("[Constants]\n"), "H5b reload clears stale overlay notices");
		HRequire(!DX12OverlayStatusState::HasActiveNotices(), "H5b reload cleared prior overlay notices");

		// 7e. CJK glyph rasterization + real WARP overlay render with CJK + outlined hunting HUD
		UINT glyphW = 0, glyphH = 0, glyphNonZero = 0;
		HRequire(DX12NativeOverlayRasterizeGlyphForAudit(L'\u4E2D', &glyphW, &glyphH, &glyphNonZero),
			"H5b CJK glyph rasterization succeeded");
		HRequire(glyphW > 0 && glyphH > 0 && glyphNonZero > 8,
			"H5b CJK glyph '中' rasterized non-zero alpha pixels");

		WNDCLASSEXW owc{};
		owc.cbSize = sizeof(owc);
		owc.lpfnWndProc = DefWindowProcW;
		owc.hInstance = GetModuleHandleW(nullptr);
		owc.lpszClassName = L"DX12H5bOverlayWnd";
		RegisterClassExW(&owc);
		HWND ohwnd = CreateWindowExW(0, owc.lpszClassName, L"H5bOverlay", WS_POPUP, 0, 0, 256, 256,
			nullptr, nullptr, owc.hInstance, nullptr);
		HRequire(ohwnd != nullptr, "H5b overlay HWND created");
		DXGI_SWAP_CHAIN_DESC1 oscDesc{};
		oscDesc.Width = 256;
		oscDesc.Height = 256;
		oscDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		oscDesc.SampleDesc.Count = 1;
		oscDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		oscDesc.BufferCount = 2;
		oscDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		ComPtr<IDXGISwapChain1> osc1;
		HCheckHr(factory->CreateSwapChainForHwnd(nativeQueue, ohwnd, &oscDesc, nullptr, nullptr, &osc1),
			"H5b overlay native swapchain");
		ComPtr<IDXGISwapChain3> osc3;
		HCheckHr(osc1.As(&osc3), "H5b overlay QI swapchain3");

		ComPtr<ID3D12Resource> rt;
		HCheckHr(osc3->GetBuffer(0, IID_PPV_ARGS(&rt)), "H5b overlay swapchain buffer 0");
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
		rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHeapDesc.NumDescriptors = 1;
		HCheckHr(ctx.nativeDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H5b overlay RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.nativeDevice->CreateRenderTargetView(rt.Get(), nullptr, rtv);

		DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED);
		DX12OverlayStatusState::ClearNotices();
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Warning, L"H5b \u4E2D\u6587\u6D4B\u8BD5 Warning");
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Info, L"H5b Second Stacked Notice");
		HRequire(DX12NativeOverlayPrepare(osc3.Get(), nativeQueue, DXGI_FORMAT_R8G8B8A8_UNORM),
			"H5b DX12NativeOverlayPrepare succeeded on WARP");

		ctx.Reset();
		D3D12_RESOURCE_BARRIER toRt{};
		toRt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toRt.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET };
		nativeList->ResourceBarrier(1, &toRt);
		const UINT drawnIndices = DX12NativeOverlayRecord(
			nativeList, osc3.Get(), nativeQueue, rtv,
			DXGI_FORMAT_R8G8B8A8_UNORM, 256, 256);
		HRequire(drawnIndices > 0, "H5b DX12NativeOverlayRecord emitted quads for outlined HUD + CJK notices");
		D3D12_RESOURCE_BARRIER toPres{};
		toPres.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toPres.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT };
		nativeList->ResourceBarrier(1, &toPres);
		ctx.ExecuteAndWait();
		DX12NativeOverlayOnSubmitted(osc3.Get(), nativeQueue);
		waitIdle();

		DX12NativeOverlayShutdown();
		DX12HuntApplyConfiguration(HUNTING_MODE_DISABLED);
		DX12OverlayStatusState::ClearNotices();
		rt.Reset();
		osc3.Reset();
		osc1.Reset();
		DestroyWindow(ohwnd);
		UnregisterClassW(owc.lpszClassName, owc.hInstance);
	}

	// =========================================================================
	// 8. Profiler: TopCommandLists & TopCommands Modes + Freeze-to-Log
	// =========================================================================
	{
		DX12ProfilingHud::PublishBudget(DX12ProfilingBudget{});
		DX12ProfilingHud::ClearCommandSamples();
		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
		HRequire(!DX12ProfilingHud::IsCommandProfilingActive(), "H5b command profiling inactive in Off mode");
		DX12ProfilingHud::RecordCommandListSample(L"CommandListIgnored", 999);

		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::TopCommandLists);
		HRequire(DX12ProfilingHud::IsCommandProfilingActive(), "H5b command profiling active in TopCommandLists");
		DX12ProfilingHud::RecordCommandListSample(L"CommandListSlow", 1200);
		DX12ProfilingHud::RecordCommandListSample(L"CommandListFast", 50);
		DX12ProfilingHud::RecordCommandSample(L"CommandListSlow", L"ps-t0 = ResourceTex", 900);
		DX12ProfilingHud::RecordCommandSample(L"CommandListFast", L"$x = 1", 20);

		std::vector<DX12ProfilingCommandEntry> cmdLists;
		std::vector<DX12ProfilingCommandEntry> cmds;
		DX12ProfilingHud::DrainCommandLists(cmdLists);
		DX12ProfilingHud::DrainCommands(cmds);
		HRequire(cmdLists.size() == 2 && cmdLists[0].label == "CommandListSlow" && cmdLists[0].totalUs == 1200,
			"H5b TopCommandLists drains sorted descending by totalUs");
		HRequire(cmds.size() == 2 && cmds[0].label.find("ps-t0 = ResourceTex") != std::string::npos,
			"H5b TopCommands drains sorted descending by totalUs");

		DX12ProfilingWindow win{};
		win.frames = 60;
		win.frameIntervalUs = 1000000;
		char formatted[DX12ProfilingHud::kTextBytes] = {};
		const size_t listLen = DX12ProfilingText::Format(
			formatted, sizeof(formatted), DX12ProfilingHud::Mode::TopCommandLists,
			win, nullptr, 0, cmdLists.data(), static_cast<UINT>(cmdLists.size()),
			cmds.data(), static_cast<UINT>(cmds.size()));
		HRequire(listLen > 0 && std::string(formatted, listLen).find("CommandListSlow") != std::string::npos,
			"H5b TopCommandLists formatted output contains ranked command list");

		const size_t cmdLen = DX12ProfilingText::Format(
			formatted, sizeof(formatted), DX12ProfilingHud::Mode::TopCommands,
			win, nullptr, 0, cmdLists.data(), static_cast<UINT>(cmdLists.size()),
			cmds.data(), static_cast<UINT>(cmds.size()));
		HRequire(cmdLen > 0 && std::string(formatted, cmdLen).find("ps-t0 = ResourceTex") != std::string::npos,
			"H5b TopCommands formatted output contains ranked command line");

		// Freeze writes current published report into d3d12_log.txt
		DX12ProfilingHud::Publish(formatted, cmdLen);
		const auto profLogDir = dir / "prof_freeze_log";
		std::filesystem::create_directories(profLogDir, ec);
		DX12DiagLog::SetUnbuffered(true);
		HRequire(DX12DiagLog::ApplyVerbosity(migoto::LogVerbosity::INFO, profLogDir.c_str()),
			"H5b open log for profiling freeze");
		if (DX12ProfilingHud::IsFrozen())
			DX12ProfilingHud::ToggleFreeze();
		DX12UiActions::HandleProfilingHudFreeze();
		HRequire(DX12ProfilingHud::IsFrozen(), "H5b HandleProfilingHudFreeze toggled freeze on");
		DX12DiagLog::Close();
		const std::string frozenLog = readText(profLogDir / "d3d12_log.txt");
		HRequire(frozenLog.find("ps-t0 = ResourceTex") != std::string::npos,
			"H5b HandleProfilingHudFreeze wrote frozen profiling snapshot to d3d12_log.txt");
		DX12UiActions::HandleProfilingHudFreeze(); // unfreeze
		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
		DX12DiagLog::SetUnbuffered(false);
		DX12DiagLog::ApplyVerbosity(migoto::LogVerbosity::DISABLED);
	}

	// =========================================================================
	// 9. MCP Cross-Game Commands (SHADERS, SHADER, CUSTOMS, CUSTOM, PROFILE_*, TEXTURE_DHASH, LIVE_ARM so/indirect, TRACE_EVENT/CHAIN)
	// =========================================================================
	{
		// 9a. STATUS includes version
		const std::string statusResp = DX12Mcp::DispatchForAudit("STATUS");
		HRequire(statusResp.find("\"version\":\"") != std::string::npos, "H5b MCP STATUS includes version");

		// 9b. Compile a real VS+PS PSO so DX12ShaderDump records shaders -> test SHADERS & SHADER
		const char *vsSrc = "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0,0,0,1); }";
		const char *psSrc = "float4 main() : SV_Target { return float4(1,0,0,1); }";
		ComPtr<ID3DBlob> vsBlob, psBlob, errBlob, rsBlob;
		HCheckHr(D3DCompile(vsSrc, strlen(vsSrc), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob),
			"H5b compile VS for MCP SHADERS");
		HCheckHr(D3DCompile(psSrc, strlen(psSrc), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &errBlob),
			"H5b compile PS for MCP SHADERS");
		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
		HCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob),
			"H5b serialize RS for MCP");
		ComPtr<ID3D12RootSignature> testRs;
		HCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&testRs)), "H5b create RS for MCP");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = testRs.Get();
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
		ComPtr<ID3D12PipelineState> testPso;
		HCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&testPso)),
			"H5b create PSO for MCP SHADERS");

		const std::string shadersResp = DX12Mcp::DispatchForAudit("SHADERS\t0");
		HRequire(shadersResp.find("\"shaders\":[") != std::string::npos &&
			shadersResp.find("\"shader_id\":1") != std::string::npos,
			"H5b MCP SHADERS lists recorded shaders");
		const std::string shader1Resp = DX12Mcp::DispatchForAudit("SHADER\t1");
		HRequire(shader1Resp.find("\"bytecode_hex\":\"") != std::string::npos &&
			shader1Resp.find("\"error\"") == std::string::npos,
			"H5b MCP SHADER 1 returns shader metadata and bytecode hex");

		// 9c. CUSTOMS & CUSTOM structured errors + live buffer readback
		const auto binFile = dir / "custom_buf.bin";
		const uint32_t customPayload[4] = { 0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u };
		writeBytes(binFile, customPayload, sizeof(customPayload));
		HRequire(loadIni(
			"[Constants]\n"
			"[ResourceMcpBuf]\n"
			"type = Buffer\n"
			"stride = 4\n"
			"filename = custom_buf.bin\n"
			"[ResourceMcpTex]\n"
			"type = Texture2D\n"
			"width = 4\n"
			"height = 4\n"
			"format = DXGI_FORMAT_R8G8B8A8_UNORM\n"),
			"H5b load INI with custom resources for MCP");
		const std::string customsResp = DX12Mcp::DispatchForAudit("CUSTOMS\t0");
		HRequire(customsResp.find("ResourceMcpBuf") != std::string::npos &&
			customsResp.find("ResourceMcpTex") != std::string::npos,
			"H5b MCP CUSTOMS lists declared mod resources");
		const std::string customMissing = DX12Mcp::DispatchForAudit("CUSTOM\tResourceDoesNotExist\t0\t16");
		HRequire(customMissing.find("CUSTOM_RESOURCE_NOT_FOUND") != std::string::npos,
			"H5b MCP CUSTOM returns CUSTOM_RESOURCE_NOT_FOUND");
		const std::string customUninit = DX12Mcp::DispatchForAudit("CUSTOM\tResourceMcpBuf\t0\t16");
		HRequire(customUninit.find("CUSTOM_RESOURCE_UNINITIALIZED") != std::string::npos,
			"H5b MCP CUSTOM returns CUSTOM_RESOURCE_UNINITIALIZED before GPU realization");

		// 9d. PROFILE_BEGIN / PROFILE_META / PROFILE_READ chunked streaming
		const std::string sampleReport = "H5b-Profile-Line-01\nH5b-Profile-Line-02\nH5b-Profile-Line-03\n";
		if (DX12ProfilingHud::IsFrozen())
			DX12ProfilingHud::ToggleFreeze();
		DX12ProfilingHud::Publish(sampleReport.data(), sampleReport.size());
		const std::string profBegin = DX12Mcp::DispatchForAudit("PROFILE_BEGIN");
		const UINT64 snapId = ParseJsonUint64Field(profBegin, "snapshot_id");
		HRequire(snapId > 0 && ParseJsonUint64Field(profBegin, "bytes") == sampleReport.size(),
			"H5b MCP PROFILE_BEGIN returns snapshot_id and byte length");
		const std::string profMeta = DX12Mcp::DispatchForAudit("PROFILE_META\t" + std::to_string(snapId));
		HRequire(ParseJsonUint64Field(profMeta, "snapshot_id") == snapId,
			"H5b MCP PROFILE_META returns matching metadata");
		const std::string profChunk = DX12Mcp::DispatchForAudit("PROFILE_READ\t" + std::to_string(snapId) + "\t0\t20");
		HRequire(profChunk.size() == 21 && profChunk[0] == 'B' &&
			profChunk.substr(1) == sampleReport.substr(0, 20),
			"H5b MCP PROFILE_READ streams exact binary chunk");
		const std::string profExpired = DX12Mcp::DispatchForAudit("PROFILE_META\t999999");
		HRequire(profExpired.find("PROFILE_SNAPSHOT_EXPIRED") != std::string::npos,
			"H5b MCP PROFILE_META rejects unknown snapshot_id with PROFILE_SNAPSHOT_EXPIRED");

		// 9e. Standalone TEXTURE_DHASH command
		const std::string dhashArm = DX12Mcp::DispatchForAudit("TEXTURE_DHASH\tdraw_indexed\t0\t0\t1\t5\t0");
		const UINT64 dhashId = ParseJsonUint64Field(dhashArm, "capture_id");
		HRequire(dhashId > 0 && dhashArm.find("\"state\":\"searching\"") != std::string::npos,
			"H5b MCP TEXTURE_DHASH arms texture dHash capture");
		const std::string dhashCancel = DX12Mcp::DispatchForAudit("LIVE_CANCEL\t" + std::to_string(dhashId));
		HRequire(dhashCancel.find("\"state\":\"cancelled\"") != std::string::npos,
			"H5b MCP TEXTURE_DHASH cancelled cleanly");

		// 9f. LIVE_ARM with `indirect` (ExecuteIndirect) and `so` (Stream Output) targets on real WARP!
		{
			// Small 4x4 render target so testPso (NumRenderTargets = 1) passes D3D12 Debug Layer cleanly.
			D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
			D3D12_RESOURCE_DESC rtDesc{};
			rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			rtDesc.Width = 4;
			rtDesc.Height = 4;
			rtDesc.DepthOrArraySize = 1;
			rtDesc.MipLevels = 1;
			rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rtDesc.SampleDesc.Count = 1;
			rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			ComPtr<ID3D12Resource> mcpRt;
			HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
				D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&mcpRt)), "H5b MCP RT");
			D3D12_DESCRIPTOR_HEAP_DESC mcpRtvHDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			ComPtr<ID3D12DescriptorHeap> mcpRtvHeap;
			HCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&mcpRtvHDesc, IID_PPV_ARGS(&mcpRtvHeap)), "H5b MCP RTV heap");
			const D3D12_CPU_DESCRIPTOR_HANDLE mcpRtv = mcpRtvHeap->GetCPUDescriptorHandleForHeapStart();
			ctx.wrappedDevice->CreateRenderTargetView(mcpRt.Get(), nullptr, mcpRtv);
			const D3D12_VIEWPORT mcpVp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
			const D3D12_RECT mcpSc{ 0, 0, 4, 4 };

			D3D12_DRAW_ARGUMENTS drawArgs{ 3, 1, 0, 0 };
			auto argBuf = CreateHUploadBuffer(ctx.wrappedDevice.Get(), sizeof(drawArgs), &drawArgs);
			// Stream-output buffer must be in DEFAULT heap and transitioned to STREAM_OUT, with a valid
			// 4-byte-aligned BufferFilledSizeLocation.
			uint8_t soSeed[128] = {};
			std::memcpy(soSeed, customPayload, sizeof(customPayload));
			auto soUpload = CreateHUploadBuffer(ctx.wrappedDevice.Get(), sizeof(soSeed), soSeed);
			D3D12_RESOURCE_DESC soBufDesc{};
			soBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			soBufDesc.Width = sizeof(soSeed);
			soBufDesc.Height = 1;
			soBufDesc.DepthOrArraySize = 1;
			soBufDesc.MipLevels = 1;
			soBufDesc.SampleDesc.Count = 1;
			soBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> soBuf;
			HCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &soBufDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&soBuf)), "H5b MCP SO default buffer");

			D3D12_INDIRECT_ARGUMENT_DESC indArg{};
			indArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
			D3D12_COMMAND_SIGNATURE_DESC cmdSigDesc{};
			cmdSigDesc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
			cmdSigDesc.NumArgumentDescs = 1;
			cmdSigDesc.pArgumentDescs = &indArg;
			ComPtr<ID3D12CommandSignature> cmdSig;
			HCheckHr(ctx.wrappedDevice->CreateCommandSignature(&cmdSigDesc, nullptr, IID_PPV_ARGS(&cmdSig)),
				"H5b CreateCommandSignature for MCP indirect readback");

			// Arm indirect readback
			const std::string armInd = DX12Mcp::DispatchForAudit(
				"LIVE_ARM\texecute_indirect\tindirect\t0\t0\t1\t10\tbefore\t0\t16\t0\t0\t0\t0\t0\t256");
			const UINT64 indId = ParseJsonUint64Field(armInd, "capture_id");
			HRequire(indId > 0 && armInd.find("\"state\":\"searching\"") != std::string::npos,
				"H5b MCP LIVE_ARM execute_indirect/indirect armed");

			ctx.Reset();
			ctx.list->SetGraphicsRootSignature(testRs.Get());
			ctx.list->SetPipelineState(testPso.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->RSSetViewports(1, &mcpVp);
			ctx.list->RSSetScissorRects(1, &mcpSc);
			ctx.list->OMSetRenderTargets(1, &mcpRtv, FALSE, nullptr);
			ctx.list->ExecuteIndirect(cmdSig.Get(), 1, argBuf.Get(), 0, nullptr, 0);
			ctx.ExecuteAndWait();
			DX12ReadbackPublishReady();
			DX12Mcp::LivePresent();
			const std::string indStatus = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(indId));
			HRequire(indStatus.find("\"state\":\"ready\"") != std::string::npos &&
				ParseJsonUint64Field(indStatus, "before_bytes") == 16,
				"H5b MCP LIVE_ARM indirect captured 16-byte DrawArguments on WARP");
			const std::string indBytes = DX12Mcp::DispatchForAudit(
				"LIVE_BYTES\t" + std::to_string(indId) + "\t0\t0\t16");
			HRequire(indBytes.size() == 17 && indBytes[0] == 'B' &&
				std::memcmp(indBytes.data() + 1, &drawArgs, sizeof(drawArgs)) == 0,
				"H5b MCP LIVE_BYTES indirect matches D3D12_DRAW_ARGUMENTS bytes");

			// Arm Stream-Out (`so`) readback
			const std::string armSo = DX12Mcp::DispatchForAudit(
				"LIVE_ARM\tdraw\tso\t0\t0\t1\t10\tbefore\t0\t16\t0\t0\t0\t0\t0\t256");
			const UINT64 soId = ParseJsonUint64Field(armSo, "capture_id");
			HRequire(soId > 0 && armSo.find("\"state\":\"searching\"") != std::string::npos,
				"H5b MCP LIVE_ARM draw/so armed");

			ctx.Reset();
			ctx.list->CopyBufferRegion(soBuf.Get(), 0, soUpload.Get(), 0, sizeof(soSeed));
			D3D12_RESOURCE_BARRIER soBarrier{};
			soBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			soBarrier.Transition = { soBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT };
			ctx.list->ResourceBarrier(1, &soBarrier);
			ctx.list->SetGraphicsRootSignature(testRs.Get());
			ctx.list->SetPipelineState(testPso.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->RSSetViewports(1, &mcpVp);
			ctx.list->RSSetScissorRects(1, &mcpSc);
			ctx.list->OMSetRenderTargets(1, &mcpRtv, FALSE, nullptr);
			D3D12_STREAM_OUTPUT_BUFFER_VIEW soView{};
			soView.BufferLocation = soBuf->GetGPUVirtualAddress();
			soView.SizeInBytes = 64;
			soView.BufferFilledSizeLocation = soBuf->GetGPUVirtualAddress() + 64;
			ctx.list->SOSetTargets(0, 1, &soView);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();
			DX12ReadbackPublishReady();
			DX12Mcp::LivePresent();
			const std::string soStatus = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(soId));
			HRequire(soStatus.find("\"state\":\"ready\"") != std::string::npos &&
				ParseJsonUint64Field(soStatus, "before_bytes") == 16,
				"H5b MCP LIVE_ARM so captured 16-byte stream-out buffer on WARP");
			const std::string soBytes = DX12Mcp::DispatchForAudit(
				"LIVE_BYTES\t" + std::to_string(soId) + "\t0\t0\t16");
			HRequire(soBytes.size() == 17 && soBytes[0] == 'B' &&
				std::memcmp(soBytes.data() + 1, customPayload, 16) == 0,
				"H5b MCP LIVE_BYTES so matches bound stream-out buffer payload");
		}

		// 9g. TRACE_EVENT & TRACE_CHAIN dependency lineage
		{
			const std::string armTrace = DX12Mcp::DispatchForAudit("TRACE_ARM\t2\t0\t0");
			const UINT64 traceId = ParseJsonUint64Field(armTrace, "trace_id");
			HRequire(traceId > 0, "H5b MCP TRACE_ARM succeeded");
			const void *fakeBufA = reinterpret_cast<const void *>(0x10000);
			const void *fakeBufB = reinterpret_cast<const void *>(0x20000);
			const void *fakeList = reinterpret_cast<const void *>(0x30000);
			DX12Mcp::Record(DX12Mcp::Operation::Create, nullptr, fakeBufA, nullptr, 0, 0, 256);
			DX12Mcp::Record(DX12Mcp::Operation::CopyBuffer, fakeList, fakeBufB, fakeBufA, 0, 0, 256);
			DX12Mcp::Record(DX12Mcp::Operation::Draw, fakeList, fakeBufB, nullptr, 0, 0, 0, 3, 1);
			DX12Mcp::DispatchForAudit("TRACE_CANCEL");

			const std::string ev2 = DX12Mcp::DispatchForAudit("TRACE_EVENT\t" + std::to_string(traceId) + "\t2");
			HRequire(ev2.find("\"kind\":\"copy_buffer\"") != std::string::npos &&
				ev2.find("\"event\":2") != std::string::npos,
				"H5b MCP TRACE_EVENT returns exact event JSON");
			const std::string chain3 = DX12Mcp::DispatchForAudit("TRACE_CHAIN\t" + std::to_string(traceId) + "\t3");
			HRequire(chain3.find("\"anchor\":3") != std::string::npos &&
				chain3.find("\"from\":1,\"to\":2") != std::string::npos &&
				chain3.find("\"from\":2,\"to\":3") != std::string::npos,
				"H5b MCP TRACE_CHAIN reconstructs causal lineage 1 -> 2 -> 3");
		}
	}

	DX12Mcp::LiveStop();
	DX12Mcp::StopTrace();
	loadIni("[Constants]\n");
	ctx.DumpDebugMessages();
	HRequire(ctx.debugErrorCount == 0, "H5b zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H5b Runtime, Overlay, Profiler, Version & MCP Parity");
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
	if (argc == 2 && std::strcmp(argv[1], "--h4-rendering-tracking-parity") == 0) {
		TestH4RenderingTrackingParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h5a-shaders-analysis-hunting-parity") == 0) {
		TestH5aShadersAnalysisHuntingParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h5b-runtime-overlay-mcp-parity") == 0) {
		TestH5bRuntimeOverlayMcpParity(factory, device);
		return true;
	}
	return false;
}

#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "SSMTOverlayText.h"
#include "ModRuntime/DX12CustomShaderDevice.h"
#include "ModRuntime/DX12DerivedRootSignature.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "Presentation/DX12WrapperCore.h"
#include "Presentation/DX12SwapChainOverrides.h"
#include "ShaderTools/DX12HlslDecompile.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <xmmintrin.h>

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

extern void DX12AdvanceVramEvictTestClockMs(UINT64 deltaMs);

namespace {

void H8Require(bool ok, const char *message)
{
	if (!ok) {
		std::fprintf(stderr, "FAIL parity-h8: %s\n", message ? message : "(null)");
		std::fflush(stderr);
		throw std::runtime_error(message ? message : "parity-h8 assertion failed");
	}
}

void H8CheckHr(HRESULT hr, const char *message)
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "FAIL parity-h8 hr=0x%08lx: %s\n",
			static_cast<unsigned long>(hr), message ? message : "(null)");
		std::fflush(stderr);
		throw std::runtime_error(message ? message : "HRESULT failure");
	}
}

class H8GpuContext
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

	explicit H8GpuContext(ID3D12Device *device)
		: nativeDevice(device)
	{
		ComPtr<ID3D12Device> raw = device;
		void *ptr = raw.Detach();
		H8Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap D3D12 device");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		H8CheckHr(wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "create direct queue");
		H8CheckHr(wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
			"create command allocator");
		H8CheckHr(wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(&list)), "create command list");
		H8CheckHr(list->Close(), "close initial command list");
		H8CheckHr(wrappedDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		H8Require(fenceEvent != nullptr, "create fence event");
	}

	~H8GpuContext()
	{
		if (fenceEvent)
			CloseHandle(fenceEvent);
	}

	void Reset()
	{
		H8CheckHr(allocator->Reset(), "reset allocator");
		H8CheckHr(list->Reset(allocator.Get(), nullptr), "reset list");
	}

	void WaitIdle()
	{
		const UINT64 target = ++fenceValue;
		H8CheckHr(queue->Signal(fence.Get(), target), "signal fence");
		if (fence->GetCompletedValue() < target) {
			H8CheckHr(fence->SetEventOnCompletion(target, fenceEvent), "set fence event");
			H8Require(WaitForSingleObject(fenceEvent, 15000) == WAIT_OBJECT_0, "wait fence");
		}
	}

	void ExecuteAndWait()
	{
		H8CheckHr(list->Close(), "close list");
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
					std::fprintf(stderr, "D3D12 DEBUG ERROR [%d]: %s\n",
						static_cast<int>(msg->ID), msg->pDescription ? msg->pDescription : "");
				}
			}
		}
		iq->ClearStoredMessages();
	}
};

ComPtr<ID3DBlob> CompileH8Shader(const char *source, const char *entry, const char *target)
{
	ComPtr<ID3DBlob> bytecode;
	ComPtr<ID3DBlob> errors;
	const HRESULT hr = D3DCompile(source, std::strlen(source), "h8.hlsl", nullptr, nullptr,
		entry, target, 0, 0, &bytecode, &errors);
	if (FAILED(hr)) {
		if (errors) {
			std::fprintf(stderr, "HLSL compile error: %.*s\n",
				static_cast<int>(errors->GetBufferSize()),
				static_cast<const char *>(errors->GetBufferPointer()));
		}
		H8CheckHr(hr, "D3DCompile");
	}
	return bytecode;
}

ComPtr<ID3D12Resource> CreateH8Texture2D(
	ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format,
	D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initialState)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags = flags;
	ComPtr<ID3D12Resource> tex;
	H8CheckHr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
		initialState, nullptr, IID_PPV_ARGS(&tex)), "create Texture2D");
	return tex;
}

void WriteH8TextFile(const std::filesystem::path &path, const std::string &content)
{
	std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
	H8Require(ofs.good(), "open temp file for write");
	ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	H8Require(ofs.good(), "write temp file");
}

void LoadH8Ini(const std::filesystem::path &iniPath, const char *label)
{
	H8Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), label);
	DX12ModRefreshRuntimeStateAfterReload();
	DX12HotPathState::Update();
}

void TestH801CriticalMemoryLockCrashHudParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	// 1. DX12ProfilingText: BuildRatioColumn no-OOB + DomainOf prefix grouping + CycleMode unfreeze/refresh
	{
		DX12ProfilingWindow win{};
		win.frames = 10;
		win.frameIntervalUs = 166667;
		DX12ProfilingRow rows[5] = {};
		rows[0] = { "Rm.PreSkinVerdictDispatchHits", 100, 1000, 200, 0, 1000 };
		rows[1] = { "Rm.PreSkinVerdictEarlyHits", 40, 400, 100, 0, 400 };
		rows[2] = { "Rm.PreSkinVerdictResidentHits", 30, 300, 80, 0, 300 };
		rows[3] = { "Dx12.DrawInstanced", 200, 2000, 300, 0, 2000 };
		rows[4] = { "Dx12.Present", 10, 500, 60, 0, 500 };

		char overviewBuf[DX12ProfilingHud::kTextBytes] = {};
		const size_t overviewLen = DX12ProfilingText::Format(
			overviewBuf, sizeof(overviewBuf), DX12ProfilingHud::Mode::Overview,
			win, rows, 5, nullptr, 0, nullptr, 0);
		H8Require(overviewLen > 0, "H8-01 Overview formatted cleanly without OOB");
		H8Require(std::strstr(overviewBuf, "VerdictDescriptorHits") == nullptr,
			"H8-01 removed bogus VerdictDescriptorHits label that caused stack OOB");
		H8Require(std::strstr(overviewBuf, "VerdictResidentHits") != nullptr,
			"H8-01 VerdictResidentHits rendered with matching field id");

		char bucketsBuf[DX12ProfilingHud::kTextBytes] = {};
		const size_t bucketsLen = DX12ProfilingText::Format(
			bucketsBuf, sizeof(bucketsBuf), DX12ProfilingHud::Mode::Buckets,
			win, rows, 5, nullptr, 0, nullptr, 0);
		H8Require(bucketsLen > 0, "H8-01 Buckets formatted cleanly");
		H8Require(std::strstr(bucketsBuf, "Rm\n") != nullptr || std::strstr(bucketsBuf, "Rm ") != nullptr,
			"H8-01 Buckets groups rows by Rm domain prefix");
		H8Require(std::strstr(bucketsBuf, "Dx12\n") != nullptr || std::strstr(bucketsBuf, "Dx12 ") != nullptr,
			"H8-01 Buckets groups rows by Dx12 domain prefix");
		H8Require(std::strstr(bucketsBuf, "Rm.PreSkinVerdictDispatchHits\n") == nullptr,
			"H8-01 Buckets does not emit full bucket name as domain header");

		// CycleMode unfreezes, clears stale published text, and requests immediate refresh.
		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Overview);
		DX12ProfilingHud::Publish("STALE_FROZEN_REPORT", 19);
		if (!DX12ProfilingHud::IsFrozen())
			DX12ProfilingHud::ToggleFreeze();
		H8Require(DX12ProfilingHud::IsFrozen(), "H8-01 HUD frozen before CycleMode");
		DX12ProfilingHud::CycleMode();
		H8Require(!DX12ProfilingHud::IsFrozen(), "H8-01 CycleMode unfreezes HUD");
		H8Require(DX12ProfilingHud::ConsumeForceRefresh(), "H8-01 CycleMode arms immediate refresh");
		UINT64 ver = 0;
		char copied[64] = {};
		size_t copiedLen = 999;
		DX12ProfilingHud::AcquireLatest(&ver, copied, sizeof(copied), &copiedLen);
		H8Require(copiedLen == 0, "H8-01 CycleMode cleared stale published text");
		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
	}

	// 2. DX12IniParamsTexture shrink safety (no heap over-read) + multi-device cleanup on wrapper release
	{
		H8GpuContext ctx(device);
		const UINT prevCount = Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
		Bunny::DX12CustomShaderRegisters::SetActiveIniParamsFloat4Count(64);
		auto *tex = Bunny::DX12IniParamsTexture::ForDevice(device);
		H8Require(tex != nullptr && tex->EnsureResources(), "H8-01 allocate 64-slot IniParams texture");

		// Shrink active count to 4 and pass a tight 4-float4 buffer (64 bytes).
		Bunny::DX12CustomShaderRegisters::SetActiveIniParamsFloat4Count(4);
		const std::array<float, 16> tightParams = {
			1.0f, 2.0f, 3.0f, 4.0f,
			5.0f, 6.0f, 7.0f, 8.0f,
			9.0f, 10.0f, 11.0f, 12.0f,
			13.0f, 14.0f, 15.0f, 16.0f
		};
		ctx.Reset();
		H8Require(tex->UpdateAndUpload(ctx.list.Get(), 0, 0, tightParams.data(), 4),
			"H8-01 UpdateAndUpload with shrunken 4-slot buffer succeeds cleanly");
		ctx.ExecuteAndWait();
		ctx.DumpDebugMessages();
		H8Require(ctx.debugErrorCount == 0, "H8-01 IniParams shrink upload had 0 debug errors");
		Bunny::DX12CustomShaderRegisters::SetActiveIniParamsFloat4Count(prevCount);

		// Multi-device destruction triggers DX12NotifyDeviceDestroyed without crash/leak.
		ComPtr<IDXGIAdapter> warp;
		if (factory && SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) && warp) {
			ComPtr<ID3D12Device> dev2;
			if (SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev2))) && dev2) {
				ID3D12Device *rawDev2Ptr = dev2.Get();
				void *wrappedPtr = dev2.Detach();
				H8Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &wrappedPtr),
					"H8-01 wrap second WARP device");
				ComPtr<ID3D12Device> wrappedDev2;
				wrappedDev2.Attach(static_cast<ID3D12Device *>(wrappedPtr));
				auto *tex2 = Bunny::DX12IniParamsTexture::ForDevice(rawDev2Ptr);
				H8Require(tex2 != nullptr && tex2->EnsureResources(), "H8-01 IniParams on second device");
				wrappedDev2.Reset(); // Triggers ~D3D12DeviceWrapper -> DX12NotifyDeviceDestroyed
			}
		}
	}

	// 3. Inline CustomShader inside BeginRenderPass IniParams upload (Map + WriteToSubresource + Unmap, 0 Debug errors)
	{
		H8GpuContext ctx(device);
		ComPtr<ID3D12GraphicsCommandList4> list4;
		if (SUCCEEDED(ctx.list.As(&list4)) && list4) {
			std::error_code ec;
			const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_01_renderpass_iniparams";
			std::filesystem::remove_all(dir, ec);
			std::filesystem::create_directories(dir, ec);

			const auto shaderPath = dir / L"inline_rp_iniparams.hlsl";
			WriteH8TextFile(shaderPath,
				"Texture1D<float4> IniParams : register(t120);\n"
				"#ifdef VERTEX_SHADER\n"
				"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
				"    float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };\n"
				"    return float4(p[vid], 0, 1);\n"
				"}\n"
				"#endif\n"
				"#ifdef PIXEL_SHADER\n"
				"float4 main() : SV_Target {\n"
				"    float4 p = IniParams.Load(int2(0, 0));\n"
				"    return float4(p.x, p.y, p.z, 1.0);\n"
				"}\n"
				"#endif\n");

			D3D12_ROOT_SIGNATURE_DESC rsDesc{};
			rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
			ComPtr<ID3DBlob> rsBlob, rsErr;
			H8CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H8-01 RS");
			ComPtr<ID3D12RootSignature> rs;
			H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
				IID_PPV_ARGS(&rs)), "H8-01 create RS");

			auto vs = CompileH8Shader("float4 main(uint id : SV_VertexID) : SV_Position { return float4(0,0,0,1); }", "main", "vs_5_0");
			auto ps = CompileH8Shader("float4 main() : SV_Target { return float4(0.1, 0.1, 0.1, 1); }", "main", "ps_5_0");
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
			H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "H8-01 PSO");

			DX12PsoShaderInfo info{};
			H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &info) && info.hasPS,
				"H8-01 PS hash");
			char hashBuf[32] = {};
			std::snprintf(hashBuf, sizeof(hashBuf), "%016llx", static_cast<unsigned long long>(info.ps));

			const auto iniPath = dir / L"d3dx.ini";
			WriteH8TextFile(iniPath,
				"[Constants]\n"
				"x0 = 0.25\n"
				"y0 = 0.50\n"
				"z0 = 0.75\n"
				"[ShaderOverrideH801RP]\n"
				"hash = " + std::string(hashBuf) + "\n"
				"run = CustomShaderH801InlineRP\n"
				"handling = skip\n"
				"[CustomShaderH801InlineRP]\n"
				"scope = inline\n"
				"vs = inline_rp_iniparams.hlsl\n"
				"ps = inline_rp_iniparams.hlsl\n"
				"draw = 3, 0\n");
			LoadH8Ini(iniPath, "H8-01 load RenderPass inline CustomShader INI");

			ComPtr<ID3D12Resource> rt = CreateH8Texture2D(
				ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
				D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
			D3D12_DESCRIPTOR_HEAP_DESC rtvHd{};
			rtvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
			rtvHd.NumDescriptors = 1;
			ComPtr<ID3D12DescriptorHeap> rtvHeap;
			H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-01 RTV heap");
			const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
			ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

			D3D12_HEAP_PROPERTIES rbHeap{};
			rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
			D3D12_RESOURCE_DESC rbDesc{};
			rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			rbDesc.Width = 256 * 8;
			rbDesc.Height = 1;
			rbDesc.DepthOrArraySize = 1;
			rbDesc.MipLevels = 1;
			rbDesc.SampleDesc.Count = 1;
			rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> rb;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)), "H8-01 readback");

			ctx.Reset();
			D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt{};
			rpRt.cpuDescriptor = rtvH;
			rpRt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
			rpRt.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rpRt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
			list4->BeginRenderPass(1, &rpRt, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
			list4->SetGraphicsRootSignature(rs.Get());
			list4->SetPipelineState(pso.Get());
			list4->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			D3D12_VIEWPORT vp{ 0, 0, 8, 8, 0, 1 };
			D3D12_RECT sc{ 0, 0, 8, 8 };
			list4->RSSetViewports(1, &vp);
			list4->RSSetScissorRects(1, &sc);
			list4->DrawInstanced(3, 1, 0, 0);
			list4->EndRenderPass();

			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
			list4->ResourceBarrier(1, &toCopy);
			D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
			dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, 256 };
			list4->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
			ctx.ExecuteAndWait();
			ctx.DumpDebugMessages();
			H8Require(ctx.debugErrorCount == 0,
				"H8-01 inline CustomShader IniParams inside BeginRenderPass had 0 D3D12 Debug Layer errors");

			void *mapped = nullptr;
			const D3D12_RANGE readRng{ 0, 256 };
			H8CheckHr(rb->Map(0, &readRng, &mapped), "H8-01 map readback");
			const auto *px = static_cast<const uint8_t *>(mapped);
			H8Require(px[0] >= 62 && px[0] <= 66 && px[1] >= 125 && px[1] <= 130 && px[2] >= 189 && px[2] <= 194,
				"H8-01 inline CustomShader inside BeginRenderPass read uploaded IniParams (0.25, 0.50, 0.75)");
			rb->Unmap(0, nullptr);

			const auto emptyIni = dir / L"empty.ini";
			WriteH8TextFile(emptyIni, "[Constants]\n");
			LoadH8Ini(emptyIni, "H8-01 reload empty ini");
			std::filesystem::remove_all(dir, ec);
		}
	}

	// 4. DX12LockOrderChecker: non-blocking TryAcquire must NOT trigger cycle; real AB-BA logs both stacks
	{
		const bool prevEnabled = DX12LockOrderChecker::IsEnabled();
		const bool prevBreak = DX12LockOrderChecker::BreakOnCycleWhenDebuggerAttached();
		DX12LockOrderChecker::Reset();
		DX12LockOrderChecker::SetEnabled(true);
		DX12LockOrderChecker::SetBreakOnCycleWhenDebuggerAttached(false);

		int lockA = 0;
		int lockB = 0;
		DX12LockOrderChecker::OnAcquire(&lockA, "LockA");
		DX12LockOrderChecker::OnAcquire(&lockB, "LockB");
		DX12LockOrderChecker::OnRelease(&lockB);
		DX12LockOrderChecker::OnRelease(&lockA);
		H8Require(DX12LockOrderChecker::CycleCount() == 0, "H8-01 initial A->B clean");

		// Reverse order via non-blocking TryAcquire must NOT produce a false-positive cycle.
		DX12LockOrderChecker::OnAcquire(&lockB, "LockB");
		DX12LockOrderChecker::OnTryAcquire(&lockA, "LockA");
		DX12LockOrderChecker::OnRelease(&lockA);
		DX12LockOrderChecker::OnRelease(&lockB);
		H8Require(DX12LockOrderChecker::CycleCount() == 0,
			"H8-01 non-blocking OnTryAcquire(A) while holding B produces zero false-positive cycles");

		// Real blocking B -> A must detect cycle and report both current and previous stacks.
		DX12LockOrderChecker::OnAcquire(&lockB, "LockB");
		const bool ok = DX12LockOrderChecker::OnAcquire(&lockA, "LockA");
		DX12LockOrderChecker::OnRelease(&lockA);
		DX12LockOrderChecker::OnRelease(&lockB);
		H8Require(!ok && DX12LockOrderChecker::CycleCount() == 1,
			"H8-01 real blocking B->A inversion detected");
		const std::string lastCycle = DX12LockOrderChecker::LastCycle();
		H8Require(lastCycle.find("[current: LockB -> LockA]") != std::string::npos &&
			lastCycle.find("[previous: LockA -> LockB]") != std::string::npos,
			"H8-01 lock inversion message includes both current and previous lock stacks");

		DX12LockOrderChecker::Reset();
		DX12LockOrderChecker::SetBreakOnCycleWhenDebuggerAttached(prevBreak);
		DX12LockOrderChecker::SetEnabled(prevEnabled);
	}

	// 5. ShouldOpenHooksLog + negative [Logging] crash + DX12McpMonitor::ConfigLoad
	{
		Bunny::IniDocument doc;
		H8Require(doc.Parse(L"[Logging]\ncalls = 0\ndebug = 1\n"), "H8-01 parse calls=0 debug=1");
		H8Require(!DX12Runtime::ShouldOpenHooksLog(doc),
			"H8-01 ShouldOpenHooksLog returns false when calls=0 and debug=1");

		H8Require(doc.Parse(L"[Logging]\nlog_level = verbose\ncalls = 1\ndebug = 1\n"), "H8-01 parse unknown log_level");
		H8Require(DX12Runtime::ShouldOpenHooksLog(doc),
			"H8-01 ShouldOpenHooksLog falls back to legacy debug=1 on unrecognized log_level");

		H8Require(doc.Parse(L"[Logging]\nlog_level = info\ndebug = 1\n"), "H8-01 parse log_level=info");
		H8Require(!DX12Runtime::ShouldOpenHooksLog(doc),
			"H8-01 ShouldOpenHooksLog respects explicit log_level=info over debug=1");

		H8Require(doc.Parse(L"[Logging]\ndebug = 1\n"), "H8-01 parse debug=1");
		H8Require(DX12Runtime::ShouldOpenHooksLog(doc),
			"H8-01 ShouldOpenHooksLog opens hooks_log for debug=1 when calls is omitted");

		DX12CrashReportInstallLegacy(-1);
		H8Require(DX12CrashReportLegacyLevel() == -1,
			"H8-01 DX12CrashReportInstallLegacy accepts negative non-zero level like DX11");
		DX12CrashReportUninstallLegacy();
		H8Require(DX12CrashReportLegacyLevel() == 0, "H8-01 legacy crash uninstalled cleanly");

		DX12McpMonitor::ConfigLoad scope;
		(void)scope;
	}

	// 6. Overlay: GetOverlayNoticeMessages, ClearNoticesOncePerFrame, >220 unique CJK atlas safety
	{
		DX12OverlayStatusState::ClearNotices();
		for (int i = 0; i < 4; ++i) {
			const std::wstring msg = L"H801_WARN_" + std::to_wstring(i);
			DX12OverlayStatusState::SetWarning(msg.c_str());
		}
		const auto queued = DX12OverlayStatusState::GetOverlayNoticeMessages(DX12OverlayNoticeSeverity::Warning);
		H8Require(queued.size() == 4 && queued.front() == L"H801_WARN_0" && queued.back() == L"H801_WARN_3",
			"H8-01 GetOverlayNoticeMessages returns queued notices in order");

		// Per-frame ClearNoticesOncePerFrame dedup guard:
		DX12OverlayStatusState::ClearNotices();
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
		DX12OverlayStatusState::SetWarning(L"H801_BEFORE_CLEAR");
		DX12OverlayStatusState::ClearNoticesOncePerFrame();
		DX12OverlayStatusState::SetWarning(L"H801_AFTER_FIRST_CLEAR");
		DX12OverlayStatusState::ClearNoticesOncePerFrame();
		const auto afterSecondClear = DX12OverlayStatusState::GetOverlayNoticeMessages(DX12OverlayNoticeSeverity::Warning);
		H8Require(afterSecondClear.size() == 1 && afterSecondClear[0] == L"H801_AFTER_FIRST_CLEAR",
			"H8-01 second ClearNoticesOncePerFrame on same frame preserves notices from first action");
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
		DX12OverlayStatusState::ClearNoticesOncePerFrame();
		H8Require(!DX12OverlayStatusState::HasActiveNotices(),
			"H8-01 ClearNoticesOncePerFrame on next frame clears previous notices");

		// Render >220 unique CJK characters in one overlay frame (exceeds old 208-slot atlas limit!)
		H8GpuContext ctx(device);
		ComPtr<ID3D12Resource> rt = CreateH8Texture2D(
			ctx.wrappedDevice.Get(), 1280, 720, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{};
		rtvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHd.NumDescriptors = 1;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-01 overlay RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

		std::wstring bigCjk;
		bigCjk.reserve(240);
		for (wchar_t ch = 0x4E00; ch < 0x4E00 + 230; ++ch)
			bigCjk.push_back(ch);

		float cellW = 0.0f;
		float monoWidth = 0.0f;
		UINT dynQuads = 0;
		UINT questionQuads = 0;
		UINT overlapping = 0;
		UINT drawnIndices = 0;
		ctx.Reset();
		const bool probed = DX12NativeOverlayProbeH752ForAudit(
			ctx.nativeDevice.Get(),
			static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(ctx.queue.Get())),
			DX12WrapperRuntimeUtils::UnwrapGraphicsCommandList(ctx.list.Get()),
			rtvH, DXGI_FORMAT_R8G8B8A8_UNORM, bigCjk.c_str(),
			&cellW, &monoWidth, &dynQuads, &questionQuads, &overlapping, &drawnIndices);
		ctx.ExecuteAndWait();
		ctx.DumpDebugMessages();
		H8Require(probed && drawnIndices > 0, "H8-01 overlay probe rendered >220 unique CJK chars");
		H8Require(dynQuads >= 230 && questionQuads == 0,
			"H8-01 expanded 464-slot fence-guarded atlas rendered all 230 unique CJK glyphs with zero fallback '?'");
		H8Require(ctx.debugErrorCount == 0, "H8-01 CJK overlay render had 0 D3D12 Debug Layer errors");
		DX12OverlayStatusState::ClearNotices();
	}

	std::printf("PASS parity-h8-01-critical-memory-lock-crash-hud\n");
}

struct H8ReShadeMockState
{
	int createCount = 0;
	int presentCount = 0;
	int destroyCount = 0;
	uint32_t lastApi = 0;
	void *lastDevice = nullptr;
	void *lastQueue = nullptr;
	void *lastSwapChain = nullptr;
	std::string lastConfig;
	int dummyHandle = 0x5253;
};

H8ReShadeMockState gH8ReShadeMock;

bool H8MockReShadeCreate(uint32_t api, void *opaqueDevice, void *opaqueQueue,
	void *opaqueSwapChain, const char *configPath, void **outRuntime)
{
	++gH8ReShadeMock.createCount;
	gH8ReShadeMock.lastApi = api;
	gH8ReShadeMock.lastDevice = opaqueDevice;
	gH8ReShadeMock.lastQueue = opaqueQueue;
	gH8ReShadeMock.lastSwapChain = opaqueSwapChain;
	gH8ReShadeMock.lastConfig = configPath ? configPath : "";
	if (outRuntime)
		*outRuntime = &gH8ReShadeMock.dummyHandle;
	return true;
}

void H8MockReShadeDestroy(void *runtime)
{
	if (runtime == &gH8ReShadeMock.dummyHandle)
		++gH8ReShadeMock.destroyCount;
}

void H8MockReShadeUpdateAndPresent(void *runtime)
{
	if (runtime == &gH8ReShadeMock.dummyHandle)
		++gH8ReShadeMock.presentCount;
}

class H8IdentityBreakingDeviceProxy final : public ID3D12Object
{
public:
	explicit H8IdentityBreakingDeviceProxy(ID3D12Object *target)
		: mTarget(target)
	{
		if (mTarget)
			mTarget->AddRef();
	}

	~H8IdentityBreakingDeviceProxy()
	{
		if (mTarget)
			mTarget->Release();
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
	{
		if (!ppvObject)
			return E_POINTER;
		if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(ID3D12Object))) {
			*ppvObject = static_cast<ID3D12Object *>(this);
			AddRef();
			return S_OK;
		}
		*ppvObject = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++mRefs); }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG r = static_cast<ULONG>(--mRefs);
		if (r == 0)
			delete this;
		return r;
	}

	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override
	{
		return mTarget ? mTarget->GetPrivateData(guid, pDataSize, pData) : E_FAIL;
	}
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override
	{
		return mTarget ? mTarget->SetPrivateData(guid, DataSize, pData) : E_FAIL;
	}
	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override
	{
		return mTarget ? mTarget->SetPrivateDataInterface(guid, pData) : E_FAIL;
	}
	HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override
	{
		return mTarget ? mTarget->SetName(Name) : E_FAIL;
	}

private:
	std::atomic<long> mRefs{ 1 };
	ID3D12Object *mTarget = nullptr;
};

class H8ScopedExtraLibrariesReset final
{
public:
	H8ScopedExtraLibrariesReset() { DX12ExtraLibraries::ResetForTests(); }
	~H8ScopedExtraLibrariesReset() { DX12ExtraLibraries::ResetForTests(); }
	H8ScopedExtraLibrariesReset(const H8ScopedExtraLibrariesReset &) = delete;
	H8ScopedExtraLibrariesReset &operator=(const H8ScopedExtraLibrariesReset &) = delete;
};

class H8ReShadeChainProxy final : public IUnknown
{
public:
	explicit H8ReShadeChainProxy(IUnknown *target)
		: mTarget(target)
	{
		if (mTarget)
			mTarget->AddRef();
	}

	~H8ReShadeChainProxy()
	{
		if (mTarget)
			mTarget->Release();
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
	{
		if (!ppvObject)
			return E_POINTER;
		*ppvObject = nullptr;
		if (IsEqualIID(riid, IID_ReShadeUnwrappedObject) && mTarget) {
			mTarget->AddRef();
			*ppvObject = mTarget;
			return S_OK;
		}
		if (IsEqualIID(riid, __uuidof(IUnknown))) {
			AddRef();
			*ppvObject = static_cast<IUnknown *>(this);
			return S_OK;
		}
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++mRefs); }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG r = static_cast<ULONG>(--mRefs);
		if (r == 0)
			delete this;
		return r;
	}

private:
	std::atomic<long> mRefs{ 1 };
	IUnknown *mTarget = nullptr;
};

void TestH802SsmtOverlayLanguageReshadeSwapChainParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_02_ssmt_parity";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. [Hunting] overlay_language + SSMTOverlayText localization
	{
		H8Require(SSMTOverlayText::ValidateTranslationFormatSpecifiers(),
			"H8-02 SSMTOverlayText format specifier table valid");

		const auto zhIni = dir / L"lang_zh.ini";
		WriteH8TextFile(zhIni, "[Hunting]\nhunting = 0\noverlay_language = zh-CN\n");
		LoadH8Ini(zhIni, "H8-02 load overlay_language=zh-CN");
		H8Require(SSMTOverlayText::UseChinese(), "H8-02 overlay_language=zh-CN enables Chinese overlay even when hunting=0");
		H8Require(DX12OverlayStatusState::LocalizeNoticeForDisplay(L"MODS: ON") == L"Mod \x5DF2\x5F00\x542F",
			"H8-02 DX12 overlay notice localized to Chinese when overlay_language=zh-CN");

		const auto enIni = dir / L"lang_en.ini";
		WriteH8TextFile(enIni, "[Hunting]\noverlay_language = en\n");
		LoadH8Ini(enIni, "H8-02 load overlay_language=en");
		H8Require(!SSMTOverlayText::UseChinese(), "H8-02 overlay_language=en switches overlay back to English");
		H8Require(DX12OverlayStatusState::LocalizeNoticeForDisplay(L"MODS: ON") == L"MODS: ON",
			"H8-02 DX12 overlay notice remains English when overlay_language=en");

		const auto badIni = dir / L"lang_bad.ini";
		WriteH8TextFile(badIni, "[Hunting]\noverlay_language = invalid_lang\n");
		bool hadWarnings = false;
		H8Require(DX12ModRuntimeLoad(badIni.c_str(), nullptr, &hadWarnings, nullptr, DX12ModLoadReason::UserReload),
			"H8-02 invalid overlay_language still loads INI");
		H8Require(hadWarnings, "H8-02 invalid overlay_language emits warning");
		SSMTOverlayText::Configure(L"en");
		DX12OverlayStatusState::ClearNotices();
	}

	// 2. Private Pass-Through Interop IIDs & COM-Identity-Violation GetPrivateData Recovery
	{
		H8GpuContext ctx(device);
		ID3D12Device *passDev = nullptr;
		H8CheckHr(ctx.wrappedDevice->QueryInterface(IID_GimiPassThroughDevice, reinterpret_cast<void **>(&passDev)),
			"H8-02 QI IID_GimiPassThroughDevice on device wrapper");
		H8Require(passDev == ctx.nativeDevice.Get(),
			"H8-02 IID_GimiPassThroughDevice returns native ID3D12Device*");
		passDev->Release();

		ID3D12Device *passDev2 = nullptr;
		H8CheckHr(ctx.wrappedDevice->QueryInterface(IID_DX12PassThroughObject, reinterpret_cast<void **>(&passDev2)),
			"H8-02 QI IID_DX12PassThroughObject on device wrapper");
		H8Require(passDev2 == ctx.nativeDevice.Get(),
			"H8-02 IID_DX12PassThroughObject returns native ID3D12Device*");
		passDev2->Release();

		ID3D12CommandQueue *passQueue = nullptr;
		H8CheckHr(ctx.queue->QueryInterface(IID_GimiPassThroughContext, reinterpret_cast<void **>(&passQueue)),
			"H8-02 QI IID_GimiPassThroughContext on queue wrapper");
		H8Require(passQueue == static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(ctx.queue.Get())),
			"H8-02 IID_GimiPassThroughContext returns native ID3D12CommandQueue*");
		passQueue->Release();

		// Standard ReShade / RenoDX / DLSS5-NR unwrap IID ({7F2C9A11-3B4E-4D6A-812F-5E9CD37A1B42})
		ID3D12Device *unwrappedDev = nullptr;
		H8CheckHr(ctx.wrappedDevice->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedDev)),
			"H8-02 QI IID_ReShadeUnwrappedObject on device wrapper");
		H8Require(unwrappedDev == ctx.nativeDevice.Get(),
			"H8-02 IID_ReShadeUnwrappedObject returns native ID3D12Device*");
		unwrappedDev->Release();

		ID3D12CommandQueue *unwrappedQueue = nullptr;
		H8CheckHr(ctx.queue->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedQueue)),
			"H8-02 QI IID_ReShadeUnwrappedObject on queue wrapper");
		H8Require(unwrappedQueue == static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(ctx.queue.Get())),
			"H8-02 IID_ReShadeUnwrappedObject returns native ID3D12CommandQueue*");
		unwrappedQueue->Release();

		ID3D12GraphicsCommandList *unwrappedList = nullptr;
		H8CheckHr(ctx.list->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedList)),
			"H8-02 QI IID_ReShadeUnwrappedObject on command list wrapper");
		H8Require(unwrappedList == static_cast<ID3D12GraphicsCommandList *>(DX12Wrapper::Unwrap(ctx.list.Get())),
			"H8-02 IID_ReShadeUnwrappedObject returns native ID3D12GraphicsCommandList*");
		unwrappedList->Release();

		ID3D12CommandAllocator *unwrappedAlloc = nullptr;
		H8CheckHr(ctx.allocator->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedAlloc)),
			"H8-02 QI IID_ReShadeUnwrappedObject on command allocator wrapper");
		H8Require(unwrappedAlloc == static_cast<ID3D12CommandAllocator *>(DX12Wrapper::Unwrap(ctx.allocator.Get())),
			"H8-02 IID_ReShadeUnwrappedObject returns native ID3D12CommandAllocator*");
		unwrappedAlloc->Release();

		ID3D12Fence *unwrappedFence = nullptr;
		H8CheckHr(ctx.fence->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedFence)),
			"H8-02 QI IID_ReShadeUnwrappedObject on fence wrapper");
		H8Require(unwrappedFence == static_cast<ID3D12Fence *>(DX12Wrapper::Unwrap(ctx.fence.Get())),
			"H8-02 IID_ReShadeUnwrappedObject returns native ID3D12Fence*");
		unwrappedFence->Release();

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
		srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		srvHeapDesc.NumDescriptors = 4;
		srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		ComPtr<ID3D12DescriptorHeap> wrappedSrvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&wrappedSrvHeap)),
			"H8-02 create descriptor heap for IID_ReShadeUnwrappedObject");
		ID3D12DescriptorHeap *unwrappedHeap = nullptr;
		H8CheckHr(wrappedSrvHeap->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedHeap)),
			"H8-02 QI IID_ReShadeUnwrappedObject on descriptor heap wrapper");
		H8Require(unwrappedHeap == static_cast<ID3D12DescriptorHeap *>(DX12Wrapper::Unwrap(wrappedSrvHeap.Get())),
			"H8-02 IID_ReShadeUnwrappedObject returns native ID3D12DescriptorHeap*");
		unwrappedHeap->Release();

		// Auxiliary debug wrappers (DX12DebugWrappers.h) also honor IID_ReShadeUnwrappedObject.
		ComPtr<ID3D12DebugDevice> wrappedDbgDev;
		if (SUCCEEDED(ctx.wrappedDevice.As(&wrappedDbgDev)) && wrappedDbgDev) {
			ID3D12DebugDevice *unwrappedDbgDev = nullptr;
			H8CheckHr(wrappedDbgDev->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedDbgDev)),
				"H8-02 QI IID_ReShadeUnwrappedObject on DebugDeviceWrapper");
			H8Require(unwrappedDbgDev != nullptr && unwrappedDbgDev != wrappedDbgDev.Get() &&
				unwrappedDbgDev == static_cast<ID3D12DebugDevice *>(DX12Wrapper::Unwrap(wrappedDbgDev.Get())),
				"H8-02 DebugDeviceWrapper unwraps to native ID3D12DebugDevice*");
			unwrappedDbgDev->Release();
		}
		ComPtr<ID3D12InfoQueue> wrappedInfoQueue;
		if (SUCCEEDED(ctx.wrappedDevice.As(&wrappedInfoQueue)) && wrappedInfoQueue) {
			ID3D12InfoQueue *unwrappedIq = nullptr;
			H8CheckHr(wrappedInfoQueue->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedIq)),
				"H8-02 QI IID_ReShadeUnwrappedObject on InfoQueueWrapper");
			H8Require(unwrappedIq != nullptr && unwrappedIq != wrappedInfoQueue.Get() &&
				unwrappedIq == static_cast<ID3D12InfoQueue *>(DX12Wrapper::Unwrap(wrappedInfoQueue.Get())),
				"H8-02 InfoQueueWrapper unwraps to native ID3D12InfoQueue*");
			unwrappedIq->Release();
		}
		ComPtr<ID3D12DebugCommandQueue> wrappedDbgQueue;
		if (SUCCEEDED(ctx.queue.As(&wrappedDbgQueue)) && wrappedDbgQueue) {
			ID3D12DebugCommandQueue *unwrappedDbgQ = nullptr;
			H8CheckHr(wrappedDbgQueue->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedDbgQ)),
				"H8-02 QI IID_ReShadeUnwrappedObject on DebugCommandQueueWrapper");
			H8Require(unwrappedDbgQ != nullptr && unwrappedDbgQ != wrappedDbgQueue.Get() &&
				unwrappedDbgQ == static_cast<ID3D12DebugCommandQueue *>(DX12Wrapper::Unwrap(wrappedDbgQueue.Get())),
				"H8-02 DebugCommandQueueWrapper unwraps to native ID3D12DebugCommandQueue*");
			unwrappedDbgQ->Release();
		}
		ComPtr<ID3D12DebugCommandList> wrappedDbgList;
		if (SUCCEEDED(ctx.list.As(&wrappedDbgList)) && wrappedDbgList) {
			ID3D12DebugCommandList *unwrappedDbgL = nullptr;
			H8CheckHr(wrappedDbgList->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedDbgL)),
				"H8-02 QI IID_ReShadeUnwrappedObject on DebugCommandListWrapper");
			H8Require(unwrappedDbgL != nullptr && unwrappedDbgL != wrappedDbgList.Get() &&
				unwrappedDbgL == static_cast<ID3D12DebugCommandList *>(DX12Wrapper::Unwrap(wrappedDbgList.Get())),
				"H8-02 DebugCommandListWrapper unwraps to native ID3D12DebugCommandList*");
			unwrappedDbgL->Release();
		}

		// Nested single-hop forwarding & null output guard on TryHandleReShadeUnwrappedObject.
		ComPtr<H8ReShadeChainProxy> chainProxy;
		chainProxy.Attach(new H8ReShadeChainProxy(ctx.nativeDevice.Get()));
		void *chainedRaw = nullptr;
		HRESULT chainedHr = E_FAIL;
		H8Require(DX12WrapperDetail::TryHandleReShadeUnwrappedObject(
			chainProxy.Get(), IID_ReShadeUnwrappedObject, &chainedRaw, chainedHr) &&
			chainedHr == S_OK && chainedRaw == ctx.nativeDevice.Get(),
			"H8-02 TryHandleReShadeUnwrappedObject forwards through nested ReShade proxy in one hop");
		static_cast<IUnknown *>(chainedRaw)->Release();
		HRESULT nullPtrHr = S_OK;
		H8Require(DX12WrapperDetail::TryHandleReShadeUnwrappedObject(
			ctx.nativeDevice.Get(), IID_ReShadeUnwrappedObject, nullptr, nullPtrHr) &&
			nullPtrHr == E_POINTER,
			"H8-02 TryHandleReShadeUnwrappedObject rejects null ppvObject with E_POINTER");

		D3D12_HEAP_PROPERTIES heapProps{};
		heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC bufDesc{};
		bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bufDesc.Width = 256;
		bufDesc.Height = 1;
		bufDesc.DepthOrArraySize = 1;
		bufDesc.MipLevels = 1;
		bufDesc.SampleDesc.Count = 1;
		bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> wrappedRes;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&wrappedRes)),
			"H8-02 create buffer for IID_ReShadeUnwrappedObject");
		ID3D12Resource *unwrappedRes = nullptr;
		H8CheckHr(wrappedRes->QueryInterface(IID_ReShadeUnwrappedObject, reinterpret_cast<void **>(&unwrappedRes)),
			"H8-02 QI IID_ReShadeUnwrappedObject on resource wrapper");
		H8Require(unwrappedRes != nullptr && unwrappedRes != wrappedRes.Get() &&
			unwrappedRes == static_cast<ID3D12Resource *>(DX12Wrapper::Unwrap(wrappedRes.Get())),
			"H8-02 IID_ReShadeUnwrappedObject returns native ID3D12Resource*");
		unwrappedRes->Release();

		// When external graphics middleware is loaded via extra_libraries, non-CPU-accessible
		// GPU textures (DEFAULT and CUSTOM/NOT_AVAILABLE heaps) stay native (covering RT/DS/UAV
		// and copy-only depth/guide textures passed into NGX/Streamline), while buffers and
		// CPU-accessible CUSTOM textures remain wrapped, and unwrapped textures preserve full
		// native gResourceByPtr tracking + SRV + CopyTextureRegion + lifetime eviction.
		{
			H8ScopedExtraLibrariesReset extraReset;
			H8Require(!DX12ExtraLibraries::HasLoadedModules(),
				"H8-02 HasLoadedModules false after reset");
			DX12ExtraLibraries::RegisterLoadedModule(GetModuleHandleW(nullptr), L"C:\\fake\\ReShade64.asi");
			H8Require(DX12ExtraLibraries::HasLoadedModules(),
				"H8-02 HasLoadedModules true after RegisterLoadedModule");

			D3D12_RESOURCE_DESC rtDesc{};
			rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			rtDesc.Width = 64;
			rtDesc.Height = 64;
			rtDesc.DepthOrArraySize = 1;
			rtDesc.MipLevels = 1;
			rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rtDesc.SampleDesc.Count = 1;
			rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			ComPtr<ID3D12Resource> rtTex;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
				&heapProps, D3D12_HEAP_FLAG_NONE, &rtDesc,
				D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)),
				"H8-02 create RT texture under extra_libraries");
			H8Require(DX12Wrapper::Unwrap(rtTex.Get()) == rtTex.Get(),
				"H8-02 default-heap RT texture stays unwrapped when extra_libraries loaded");

			D3D12_RESOURCE_DESC copyDepthDesc = rtDesc;
			copyDepthDesc.Format = DXGI_FORMAT_R32_FLOAT;
			copyDepthDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
			ComPtr<ID3D12Resource> copyDepthTex;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
				&heapProps, D3D12_HEAP_FLAG_NONE, &copyDepthDesc,
				D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&copyDepthTex)),
				"H8-02 create copy-only depth texture under extra_libraries");
			H8Require(DX12Wrapper::Unwrap(copyDepthTex.Get()) == copyDepthTex.Get(),
				"H8-02 default-heap copy-only GPU texture stays unwrapped when extra_libraries loaded");

			// Verify native tracking & release-sentinel eviction still work on unwrapped textures.
			DX12ResourceCollectQueue::DrainForSnapshot("h8_02_unwrapped_tex_create");
			D3D12_RESOURCE_DESC trackedDesc{};
			UINT64 trackedGen = 0;
			H8Require(DX12LookupTrackedResourceFast(copyDepthTex.Get(), &trackedDesc, nullptr, nullptr, nullptr, &trackedGen) &&
				trackedGen != 0 && trackedDesc.Width == 64 && trackedDesc.Format == DXGI_FORMAT_R32_FLOAT,
				"H8-02 unwrapped default-heap texture is still tracked in gResourceByPtr");
			ID3D12Resource *evictedTexPtr = copyDepthTex.Get();
			copyDepthTex.Reset();
			DX12ResourceCollectQueue::DrainForSnapshot("h8_02_unwrapped_tex_evict");
			H8Require(!DX12LookupTrackedResourceFast(evictedTexPtr, nullptr, nullptr, nullptr, nullptr, nullptr),
				"H8-02 unwrapped default-heap texture is evicted from gResourceByPtr on Release");

			// Verify unwrapped DEFAULT texture works cleanly with wrapped UPLOAD buffer CopyTextureRegion + SRV.
			D3D12_RESOURCE_DESC smallTexDesc{};
			smallTexDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			smallTexDesc.Width = 4;
			smallTexDesc.Height = 4;
			smallTexDesc.DepthOrArraySize = 1;
			smallTexDesc.MipLevels = 1;
			smallTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			smallTexDesc.SampleDesc.Count = 1;
			ComPtr<ID3D12Resource> assetTex;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
				&heapProps, D3D12_HEAP_FLAG_NONE, &smallTexDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&assetTex)),
				"H8-02 create 4x4 asset texture under extra_libraries");
			H8Require(DX12Wrapper::Unwrap(assetTex.Get()) == assetTex.Get(),
				"H8-02 default-heap 4x4 texture stays unwrapped under extra_libraries");

			D3D12_HEAP_PROPERTIES uploadProps{};
			uploadProps.Type = D3D12_HEAP_TYPE_UPLOAD;
			D3D12_RESOURCE_DESC uploadBufDesc = bufDesc;
			uploadBufDesc.Width = 4 * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
			ComPtr<ID3D12Resource> uploadBuf;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
				&uploadProps, D3D12_HEAP_FLAG_NONE, &uploadBufDesc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadBuf)),
				"H8-02 create upload buffer under extra_libraries");
			H8Require(DX12Wrapper::Unwrap(uploadBuf.Get()) != uploadBuf.Get(),
				"H8-02 upload buffer remains wrapped under extra_libraries");
			void *mapped = nullptr;
			H8CheckHr(uploadBuf->Map(0, nullptr, &mapped), "H8-02 map upload buffer");
			std::memset(mapped, 0x7F, static_cast<size_t>(uploadBufDesc.Width));
			uploadBuf->Unmap(0, nullptr);

			ctx.Reset();
			D3D12_TEXTURE_COPY_LOCATION dstLoc{};
			dstLoc.pResource = assetTex.Get();
			dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			D3D12_TEXTURE_COPY_LOCATION srcLoc{};
			srcLoc.pResource = uploadBuf.Get();
			srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			srcLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srcLoc.PlacedFootprint.Footprint.Width = 4;
			srcLoc.PlacedFootprint.Footprint.Height = 4;
			srcLoc.PlacedFootprint.Footprint.Depth = 1;
			srcLoc.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
			ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = assetTex.Get();
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
			barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			ctx.list->ResourceBarrier(1, &barrier);
			ctx.ExecuteAndWait();

			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Texture2D.MipLevels = 1;
			ctx.wrappedDevice->CreateShaderResourceView(
				assetTex.Get(), &srvDesc, wrappedSrvHeap->GetCPUDescriptorHandleForHeapStart());
			ctx.DumpDebugMessages();
			H8Require(ctx.debugErrorCount == 0,
				"H8-02 unwrapped default-heap texture CopyTextureRegion + SRV produces 0 Debug Layer errors");

			// GPU-only CUSTOM heap (NOT_AVAILABLE) stays unwrapped; CPU-accessible CUSTOM heap stays wrapped.
			D3D12_FEATURE_DATA_ARCHITECTURE arch{};
			const bool isUma = SUCCEEDED(ctx.nativeDevice->CheckFeatureSupport(
				D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch))) && arch.UMA != FALSE;
			D3D12_HEAP_PROPERTIES customGpuProps{};
			customGpuProps.Type = D3D12_HEAP_TYPE_CUSTOM;
			customGpuProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
			customGpuProps.MemoryPoolPreference = isUma ? D3D12_MEMORY_POOL_L0 : D3D12_MEMORY_POOL_L1;
			ComPtr<ID3D12Resource> customGpuTex;
			if (SUCCEEDED(ctx.wrappedDevice->CreateCommittedResource(
				&customGpuProps, D3D12_HEAP_FLAG_NONE, &smallTexDesc,
				D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&customGpuTex))) && customGpuTex) {
				H8Require(DX12Wrapper::Unwrap(customGpuTex.Get()) == customGpuTex.Get(),
					"H8-02 GPU-only CUSTOM/NOT_AVAILABLE texture stays unwrapped when extra_libraries loaded");
			}
			D3D12_HEAP_PROPERTIES customCpuProps{};
			customCpuProps.Type = D3D12_HEAP_TYPE_CUSTOM;
			customCpuProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
			customCpuProps.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
			ComPtr<ID3D12Resource> customCpuTex;
			if (SUCCEEDED(ctx.wrappedDevice->CreateCommittedResource(
				&customCpuProps, D3D12_HEAP_FLAG_NONE, &smallTexDesc,
				D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&customCpuTex))) && customCpuTex) {
				H8Require(DX12Wrapper::Unwrap(customCpuTex.Get()) != customCpuTex.Get(),
					"H8-02 CPU-accessible CUSTOM/WRITE_BACK texture remains wrapped when extra_libraries loaded");
			}

			ComPtr<ID3D12Resource> extraBuf;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
				&heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
				D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&extraBuf)),
				"H8-02 create buffer under extra_libraries");
			H8Require(DX12Wrapper::Unwrap(extraBuf.Get()) != extraBuf.Get(),
				"H8-02 buffer remains wrapped when extra_libraries loaded");
		}
		H8Require(!DX12ExtraLibraries::HasLoadedModules(),
			"H8-02 HasLoadedModules false after scoped reset");

		// Simulate a third-party layer that breaks COM identity while forwarding GetPrivateData.
		ComPtr<H8IdentityBreakingDeviceProxy> proxy;
		proxy.Attach(new H8IdentityBreakingDeviceProxy(ctx.nativeDevice.Get()));
		DX12WrapperDetail::WrapperBase *recovered =
			DX12WrapperDetail::WrapperBase::FindByIdentity(proxy.Get());
		H8Require(recovered != nullptr && recovered->GetObject() == ctx.nativeDevice.Get(),
			"H8-02 FindByIdentity recovers D3D12DeviceWrapper via IID_DX12WrapperSelfSentinel on identity break");
		if (recovered)
			recovered->ReleaseLookupReference();
	}

	// 3. [System] skip_swapchain_wrap + Hosted ReShade + Dynamic Multi-SwapChain Owner Election
	{
		const auto skipIni = dir / L"skip_sc.ini";
		WriteH8TextFile(skipIni, "[System]\nskip_swapchain_wrap = 1\n");
		LoadH8Ini(skipIni, "H8-02 load skip_swapchain_wrap=1");
		H8Require(DX12DeviceConfig::SkipSwapChainWrap(), "H8-02 SkipSwapChainWrap enabled by INI");

		if (factory) {
			H8GpuContext ctx(device);
			// Create a second idle queue to test dynamic multi-swapchain owner election.
			D3D12_COMMAND_QUEUE_DESC qd{};
			qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			ComPtr<ID3D12CommandQueue> idleQueue;
			H8CheckHr(ctx.wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&idleQueue)),
				"H8-02 create idle queue");

			ComPtr<IDXGIFactory4> rawFac = factory;
			void *facPtr = rawFac.Detach();
			H8Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &facPtr), "H8-02 wrap factory");
			ComPtr<IDXGIFactory4> wrappedFactory;
			wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(facPtr));

			HWND hwnd1 = CreateWindowExW(0, L"STATIC", L"H802_1", WS_OVERLAPPEDWINDOW,
				0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			HWND hwnd2 = CreateWindowExW(0, L"STATIC", L"H802_2", WS_OVERLAPPEDWINDOW,
				0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

			DXGI_SWAP_CHAIN_DESC1 scDesc{};
			scDesc.Width = 64;
			scDesc.Height = 64;
			scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			scDesc.SampleDesc.Count = 1;
			scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			scDesc.BufferCount = 2;
			scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

			// 3a. With skip_swapchain_wrap = 1, created swapchain must NOT be wrapped.
			ComPtr<IDXGISwapChain1> skippedSc;
			if (hwnd1 && SUCCEEDED(wrappedFactory->CreateSwapChainForHwnd(
					idleQueue.Get(), hwnd1, &scDesc, nullptr, nullptr, &skippedSc)) && skippedSc) {
				H8Require(DX12Wrapper::Unwrap(skippedSc.Get()) == skippedSc.Get(),
					"H8-02 skip_swapchain_wrap=1 returned unwrapped native swapchain");
				skippedSc.Reset();
			}

			// 3b. With skip_swapchain_wrap = 0, test wrapped swapchains, pass-through QI,
			// dynamic multi-swapchain promotion, and Hosted ReShade lifecycle.
			const auto wrapIni = dir / L"wrap_sc.ini";
			WriteH8TextFile(wrapIni, "[System]\nskip_swapchain_wrap = 0\n");
			LoadH8Ini(wrapIni, "H8-02 load skip_swapchain_wrap=0");
			H8Require(!DX12DeviceConfig::SkipSwapChainWrap(), "H8-02 SkipSwapChainWrap disabled");

			ComPtr<IDXGISwapChain1> idleSc;
			ComPtr<IDXGISwapChain1> renderSc;
			if (hwnd1 && hwnd2 &&
				SUCCEEDED(wrappedFactory->CreateSwapChainForHwnd(
					idleQueue.Get(), hwnd1, &scDesc, nullptr, nullptr, &idleSc)) && idleSc &&
				SUCCEEDED(wrappedFactory->CreateSwapChainForHwnd(
					ctx.queue.Get(), hwnd2, &scDesc, nullptr, nullptr, &renderSc)) && renderSc) {
				H8Require(DX12Wrapper::Unwrap(idleSc.Get()) != idleSc.Get(),
					"H8-02 skip_swapchain_wrap=0 wrapped idle swapchain");
				IDXGISwapChain *passSc = nullptr;
				H8CheckHr(renderSc->QueryInterface(IID_DX12PassThroughObject, reinterpret_cast<void **>(&passSc)),
					"H8-02 QI IID_DX12PassThroughObject on swapchain wrapper");
				H8Require(passSc == static_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(renderSc.Get())),
					"H8-02 SwapChain pass-through QI returns native IDXGISwapChain*");
				passSc->Release();

				IDXGISwapChain *nativeIdleSc = static_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(idleSc.Get()));
				IDXGISwapChain *nativeRenderSc = static_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(renderSc.Get()));

				// Reset primary owner before multi-swapchain election test.
				DXGIHookRuntime::ForgetSwapChain(nativeIdleSc);
				DXGIHookRuntime::ForgetSwapChain(nativeRenderSc);
				DXGIHookRuntime::ForgetQueue(static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(idleQueue.Get())));
				DXGIHookRuntime::ForgetQueue(static_cast<ID3D12CommandQueue *>(DX12Wrapper::Unwrap(ctx.queue.Get())));

				// Idle/splash swapchain presents first (no GPU commands on idleQueue) -> tentative owner.
				H8Require(DXGIHookRuntime::IsPrimarySwapChain("H802Test", nativeIdleSc),
					"H8-02 idle swapchain tentatively selected when no rendering swapchain exists");

				// Now renderQueue executes a command list -> renderSc MUST be dynamically promoted!
				ctx.Reset();
				ctx.ExecuteAndWait();
				H8Require(DXGIHookRuntime::IsPrimarySwapChain("H802Test", nativeRenderSc),
					"H8-02 rendering swapchain dynamically promoted over idle/splash swapchain");
				H8Require(!DXGIHookRuntime::IsPrimarySwapChain("H802Test", nativeIdleSc),
					"H8-02 idle swapchain demoted to secondary once rendering owner elected");

				// Hosted ReShade lifecycle on Present -> ResizeBuffers -> Present -> Release:
				gH8ReShadeMock = H8ReShadeMockState{};
				DX12HostedReShadeRuntime::TestHooks hooks{};
				hooks.create = &H8MockReShadeCreate;
				hooks.destroy = &H8MockReShadeDestroy;
				hooks.updateAndPresent = &H8MockReShadeUpdateAndPresent;
				hooks.configPath = "C:\\ssmt\\ReShade.ini";
				DX12HostedReShadeRuntime::SetTestHooks(&hooks);

				H8CheckHr(renderSc->Present(0, 0), "H8-02 Present 1 with Hosted ReShade");
				IUnknown *expectedDevId = nullptr;
				IUnknown *actualDevId = nullptr;
				if (ctx.nativeDevice)
					ctx.nativeDevice->QueryInterface(IID_PPV_ARGS(&expectedDevId));
				if (gH8ReShadeMock.lastDevice)
					static_cast<IUnknown *>(gH8ReShadeMock.lastDevice)->QueryInterface(IID_PPV_ARGS(&actualDevId));
				const bool sameDevice = (expectedDevId != nullptr && expectedDevId == actualDevId) ||
					gH8ReShadeMock.lastDevice == ctx.nativeDevice.Get();
				if (expectedDevId) expectedDevId->Release();
				if (actualDevId) actualDevId->Release();
				H8Require(gH8ReShadeMock.createCount == 1 && gH8ReShadeMock.presentCount == 1 &&
					gH8ReShadeMock.lastApi == DX12HostedReShadeRuntime::kReShadeD3D12Api &&
					sameDevice &&
					gH8ReShadeMock.lastQueue == DX12Wrapper::Unwrap(ctx.queue.Get()) &&
					gH8ReShadeMock.lastSwapChain == nativeRenderSc &&
					gH8ReShadeMock.lastConfig == "C:\\ssmt\\ReShade.ini",
					"H8-02 Hosted ReShade created with D3D12 API (0xc000), native device/queue/swapchain, and presented");

				ctx.WaitIdle();
				H8CheckHr(renderSc->ResizeBuffers(2, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, 0),
					"H8-02 ResizeBuffers resets Hosted ReShade");
				H8Require(gH8ReShadeMock.destroyCount == 1,
					"H8-02 ResizeBuffers cleanly destroyed Hosted ReShade runtime");

				H8CheckHr(renderSc->Present(0, 0), "H8-02 Present 2 re-initializes Hosted ReShade");
				H8Require(gH8ReShadeMock.createCount == 2 && gH8ReShadeMock.presentCount == 2,
					"H8-02 Hosted ReShade recreated cleanly after ResizeBuffers");

				ctx.WaitIdle();
				renderSc.Reset();
				H8Require(gH8ReShadeMock.destroyCount == 2,
					"H8-02 SwapChain destruction cleanly destroyed Hosted ReShade runtime");
				DX12HostedReShadeRuntime::SetTestHooks(nullptr);
				idleSc.Reset();
			}

			if (hwnd1) DestroyWindow(hwnd1);
			if (hwnd2) DestroyWindow(hwnd2);
			ctx.DumpDebugMessages();
			H8Require(ctx.debugErrorCount == 0, "H8-02 WARP swapchain & ReShade test had 0 D3D12 Debug Layer errors");
		}
	}

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-02 reload empty ini");
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-02-ssmt-overlay-language-reshade-swapchain\n");
}

void TestH803DxgiDeviceProxyIniParserParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_03_dxgi_proxy_ini";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. IniDocument::GetInt decimal-by-default (no octal misparsing of 08/09/010) + 0x hex
	{
		Bunny::IniDocument doc;
		H8Require(doc.Parse(
			L"[Test]\n"
			L"a = 08\n"
			L"b = 09\n"
			L"c = 010\n"
			L"d = -010\n"
			L"e = 0x10\n"
			L"f = -0X20\n"
			L"g = +0x1A\n"), "H8-03 parse GetInt test INI");
		int v = 0;
		H8Require(doc.GetInt(L"Test", L"a", &v) && v == 8, "H8-03 GetInt parses 08 as decimal 8");
		H8Require(doc.GetInt(L"Test", L"b", &v) && v == 9, "H8-03 GetInt parses 09 as decimal 9");
		H8Require(doc.GetInt(L"Test", L"c", &v) && v == 10, "H8-03 GetInt parses 010 as decimal 10 (not octal 8)");
		H8Require(doc.GetInt(L"Test", L"d", &v) && v == -10, "H8-03 GetInt parses -010 as decimal -10");
		H8Require(doc.GetInt(L"Test", L"e", &v) && v == 16, "H8-03 GetInt parses 0x10 as hex 16");
		H8Require(doc.GetInt(L"Test", L"f", &v) && v == -32, "H8-03 GetInt parses -0X20 as hex -32");
		H8Require(doc.GetInt(L"Test", L"g", &v) && v == 26, "H8-03 GetInt parses +0x1A as hex 26");
	}

	// 2. IniDocument::LoadFromFile emits line-numbered invalid UTF-8 warning while keeping valid UTF-8 CJK
	{
		const auto badUtf8Path = dir / L"startup_bad_utf8.ini";
		const std::string bytes =
			"[ResourceCjk]\n"
			"filename = \xE4\xB8\xAD\xE6\x96\x87.dds\n"
			"bad_line = A\xFF" "B\n";
		{
			std::ofstream ofs(badUtf8Path, std::ios::binary | std::ios::trunc);
			ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		}
		Bunny::IniDocument doc;
		H8Require(doc.LoadFromFile(badUtf8Path.c_str()), "H8-03 LoadFromFile recovers invalid UTF-8");
		bool sawLine3 = false;
		for (const auto &w : doc.Warnings()) {
			if (w.find(L":3") != std::wstring::npos && w.find(L"U+FFFD") != std::wstring::npos)
				sawLine3 = true;
		}
		H8Require(sawLine3, "H8-03 IniDocument::LoadFromFile emits :3 invalid UTF-8 warning");
		std::wstring fn;
		H8Require(doc.GetString(L"ResourceCjk", L"filename", &fn) && fn == L"\u4E2D\u6587.dds",
			"H8-03 IniDocument::LoadFromFile preserves valid UTF-8 CJK text");
	}

	// 3. D3D12ProxyRuntime::ResolveTargetPath UTF-8 Unicode path + CWD fallback
	{
		const auto dllDir = dir / L"proxy_dll_dir";
		const auto cwdDir = dir / L"proxy_cwd_dir";
		std::filesystem::create_directories(dllDir, ec);
		std::filesystem::create_directories(cwdDir, ec);
		const auto selfDll = dllDir / L"d3d12.dll";
		const auto utf8ChainDll = dllDir / L"\u6D4B\u8BD5_chain.dll";
		WriteH8TextFile(selfDll, "stub");
		WriteH8TextFile(utf8ChainDll, "stub");

		// Write UTF-8 (no BOM) d3dx.ini in cwdDir while dllDir has NO d3dx.ini.
		const auto cwdIni = cwdDir / L"d3dx.ini";
		WriteH8TextFile(cwdIni, "[System]\nproxy_d3d12 = \xE6\xB5\x8B\xE8\xAF\x95_chain.dll\n");

		wchar_t oldCwd[MAX_PATH] = {};
		const DWORD oldCwdLen = GetCurrentDirectoryW(ARRAYSIZE(oldCwd), oldCwd);
		H8Require(oldCwdLen > 0 && oldCwdLen < ARRAYSIZE(oldCwd), "H8-03 capture old CWD");
		H8Require(SetCurrentDirectoryW(cwdDir.c_str()) != FALSE, "H8-03 set temp CWD");
		std::wstring resolved;
		bool usedCustom = false;
		bool blockedSelf = false;
		const bool ok = D3D12ProxyRuntime::ResolveTargetPath(
			selfDll.c_str(), nullptr, &resolved, &usedCustom, &blockedSelf);
		SetCurrentDirectoryW(oldCwd);
		H8Require(ok && usedCustom && !blockedSelf &&
			_wcsicmp(resolved.c_str(), utf8ChainDll.c_str()) == 0,
			"H8-03 ResolveTargetPath reads UTF-8 Unicode proxy_d3d12 via CWD fallback");
	}

	// 4. Shared native/wrapped DXGI CreateSwapChain override helpers
	{
		DX12DeviceSettings s{};
		s.width = 1920;
		s.height = 1080;
		s.refreshRate = 120;
		s.fullScreen = 1;
		s.upscaling = 1;
		s.getResolutionFrom = DX12GetResolutionFrom::SwapChain;
		DX12DeviceConfig::Apply(s);

		DXGI_SWAP_CHAIN_DESC1 inDesc{};
		inDesc.Width = 1280;
		inDesc.Height = 720;
		inDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		inDesc.SampleDesc.Count = 1;
		inDesc.BufferCount = 2;
		inDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		DXGI_SWAP_CHAIN_DESC1 outDesc{};
		DXGI_SWAP_CHAIN_FULLSCREEN_DESC outFs{};
		const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *activeFs = nullptr;
		DX12SwapChainCreateOverrides::UpscalingPlan plan{};
		const DXGI_SWAP_CHAIN_DESC1 *prepared =
			DX12SwapChainCreateOverrides::PrepareCreateSwapChainForHwndDesc(
				nullptr, &inDesc, nullptr, outDesc, outFs, &activeFs, plan);
		H8Require(prepared == &outDesc && outDesc.Width == 1920 && outDesc.Height == 1080 &&
			plan.requested && plan.gameWidth == 1280 && plan.gameHeight == 720 &&
			plan.upscaleWidth == 1920 && plan.upscaleHeight == 1080 &&
			activeFs == &outFs && outFs.Windowed == TRUE &&
			outFs.RefreshRate.Numerator == 120 && outFs.RefreshRate.Denominator == 1,
			"H8-03 shared CreateSwapChainForHwnd override helper applies [Device] & upscaling plan");
		DX12DeviceConfig::Reset();
	}

	// 5. Real WARP swapchain: ResizeBuffers(0,0) updates resolution, upscale_mode=1 GetDesc & Rollback disarm,
	//    and ForceFullScreen resets Hosted ReShade + overlay before ResizeBuffers
	if (factory && device) {
		H8GpuContext ctx(device);
		ComPtr<IDXGIFactory4> rawFac = factory;
		void *facPtr = rawFac.Detach();
		H8Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &facPtr), "H8-03 wrap factory");
		ComPtr<IDXGIFactory4> wrappedFactory;
		wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(facPtr));

		HWND hwnd = CreateWindowExW(0, L"STATIC", L"H803_SC", WS_OVERLAPPEDWINDOW,
			0, 0, 128, 96, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
		H8Require(hwnd != nullptr, "H8-03 create test window");

		// 5a. Non-upscaling ResizeBuffers(2, 0, 0) refreshes recorded swapchain resolution
		{
			DX12DeviceSettings s{};
			s.getResolutionFrom = DX12GetResolutionFrom::SwapChain;
			DX12DeviceConfig::Apply(s);
			DXGI_SWAP_CHAIN_DESC1 scDesc{};
			scDesc.Width = 64;
			scDesc.Height = 48;
			scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			scDesc.SampleDesc.Count = 1;
			scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			scDesc.BufferCount = 2;
			scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

			ComPtr<IDXGISwapChain1> sc1;
			H8CheckHr(wrappedFactory->CreateSwapChainForHwnd(
				ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1), "H8-03 create swapchain");
			IDXGISwapChain *nativeSc = static_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc1.Get()));
			DXGIHookRuntime::ForgetSwapChain(nativeSc);
			H8Require(DXGIHookRuntime::IsPrimarySwapChain("H803Test", nativeSc), "H8-03 select primary swapchain");

			// Resize window client area and invoke ResizeBuffers(2, 0, 0, ...)
			SetWindowPos(hwnd, nullptr, 0, 0, 200, 150, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
			ctx.WaitIdle();
			H8CheckHr(sc1->ResizeBuffers(2, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0),
				"H8-03 ResizeBuffers(2,0,0) succeeds");
			DXGI_SWAP_CHAIN_DESC actualDesc{};
			H8CheckHr(nativeSc->GetDesc(&actualDesc), "H8-03 read native desc after ResizeBuffers(0,0)");
			UINT ovW = 0, ovH = 0;
			H8Require(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) &&
				ovW == actualDesc.BufferDesc.Width && ovH == actualDesc.BufferDesc.Height &&
				DX12DeviceConfig::GameInternalWidth() == actualDesc.BufferDesc.Width &&
				DX12DeviceConfig::GameInternalHeight() == actualDesc.BufferDesc.Height,
				"H8-03 ResizeBuffers(0,0) refreshed recorded swapchain override & internal resolution");

			// ForceFullScreen resets Hosted ReShade before ResizeBuffers
			gH8ReShadeMock = H8ReShadeMockState{};
			DX12HostedReShadeRuntime::TestHooks hooks{};
			hooks.create = &H8MockReShadeCreate;
			hooks.destroy = &H8MockReShadeDestroy;
			hooks.updateAndPresent = &H8MockReShadeUpdateAndPresent;
			hooks.configPath = "C:\\ssmt\\ReShade.ini";
			DX12HostedReShadeRuntime::SetTestHooks(&hooks);
			H8CheckHr(sc1->Present(0, 0), "H8-03 Present with Hosted ReShade");
			H8Require(gH8ReShadeMock.createCount == 1 && gH8ReShadeMock.destroyCount == 0,
				"H8-03 Hosted ReShade active before ForceFullScreen");
			ctx.WaitIdle();
			DX12RuntimeState::SetActiveSwapChain(nativeSc);
			DX12UiActions::Apply(static_cast<LONG64>(DX12UiActionBits::ForceFullScreen));
			H8Require(gH8ReShadeMock.destroyCount == 1,
				"H8-03 ForceFullScreen cleanly reset Hosted ReShade before ResizeBuffers");
			DX12HostedReShadeRuntime::SetTestHooks(nullptr);

			ctx.WaitIdle();
			DX12RuntimeState::SetActiveSwapChain(nullptr);
			DXGIHookRuntime::ForgetSwapChain(nativeSc);
			sc1.Reset();
		}

		// 5b. Upscaling upscale_mode=1 GetDesc delegation + RollbackUpscalingState disarms hooks & posts error notice
		{
			DX12DeviceSettings s{};
			s.width = 128;
			s.height = 96;
			s.upscaling = 1;
			s.upscaleMode = 1;
			DX12DeviceConfig::Apply(s);
			DX12DeviceConfig::SetUpscalingHooksArmed(true);

			DXGI_SWAP_CHAIN_DESC1 scDesc{};
			scDesc.Width = 64;
			scDesc.Height = 48;
			scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			scDesc.SampleDesc.Count = 1;
			scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			scDesc.BufferCount = 2;
			scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

			ComPtr<IDXGISwapChain1> sc1;
			H8CheckHr(wrappedFactory->CreateSwapChainForHwnd(
				ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1), "H8-03 create upscale_mode=1 swapchain");
			DXGI_SWAP_CHAIN_DESC desc{};
			H8CheckHr(sc1->GetDesc(&desc), "H8-03 upscale_mode=1 GetDesc");
			H8Require(desc.BufferDesc.Width == 64 && desc.BufferDesc.Height == 48 && desc.OutputWindow == hwnd,
				"H8-03 upscale_mode=1 GetDesc reports fake swapchain dimensions with real OutputWindow");

			DX12OverlayStatusState::SetShowWarnings(true);
			DX12OverlayStatusState::ClearNotices();
			const HRESULT failHr = sc1->ResizeBuffers(2, 100000, 100000, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
			H8Require(FAILED(failHr), "H8-03 invalid upscaling ResizeBuffers fails");
			H8Require(!DX12DeviceConfig::UpscalingHooksArmed(),
				"H8-03 RollbackUpscalingState disarmed upscaling hooks");
			const auto errs = DX12OverlayStatusState::GetOverlayNoticeMessages(DX12OverlayNoticeSeverity::Dire);
			H8Require(!errs.empty() && errs.back().find(L"Upscaling failed") != std::wstring::npos,
				"H8-03 RollbackUpscalingState posted dire overlay notice");
			DX12OverlayStatusState::ClearNotices();

			ctx.WaitIdle();
			sc1.Reset();
		}

		DestroyWindow(hwnd);
		ctx.DumpDebugMessages();
		H8Require(ctx.debugErrorCount == 0, "H8-03 WARP swapchain tests had 0 D3D12 Debug Layer errors");
	}

	DX12DeviceConfig::Reset();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-03-dxgi-device-proxy-ini-parser\n");
}

void TestH804ExpressionsConstantsKeysPresetsParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_04_expr_keys_presets";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Case-insensitive Setting/FileCondition identifiers + bogus stage slot rejection (px-t0, v9-cb0)
	{
		H8Require(Vm::ReadStaticIniExpression(L"HUNTING", {}, 0u).value_or(-1.0f) == 0.0f,
			"H8-04 uppercase HUNTING accepted statically when hunting is disabled");
		H8Require(!Vm::ReadStaticIniExpression(L"HUNTING", {}, 1u).has_value(),
			"H8-04 HUNTING is non-static when hunting is enabled (DX11 parity)");
		H8Require(Vm::ReadStaticIniExpression(L"SLI + STEREO_ACTIVE + STEREO_AVAILABLE").value_or(-1.0f) == 0.0f,
			"H8-04 uppercase SLI/STEREO_* accepted in Setting expression");
		H8Require(std::isinf(Vm::ReadStaticIniExpression(L"INF").value_or(0.0f)) &&
			std::isnan(Vm::ReadStaticIniExpression(L"NAN").value_or(0.0f)),
			"H8-04 uppercase INF/NAN accepted in Setting expression");
		H8Require(Vm::ReadIncludeCondition(L"HUNTING == 0", 0u) == migoto::IncludeDecision::Load &&
			Vm::ReadIncludeCondition(L"HUNTING == 1", 1u) == migoto::IncludeDecision::NotStatic,
			"H8-04 uppercase HUNTING follows DX11 static_evaluate in FileCondition");
		H8Require(Vm::ReadStaticIniExpression(L"TIME >= 0 && FRAME_NUMBER >= 0").has_value(),
			"H8-04 uppercase TIME/FRAME_NUMBER accepted in Setting expression");

		Vm::ExpressionContext strictCtx;
		strictCtx.requireDeclaredVariables = true;
		for (const wchar_t *badSlot : {
			L"px-t0", L"v9-cb0", L"c1-u0",
			L"#px-t0", L"@v9-cb0", L"px-t0->Width", L"v9-cb0->HashRegion(0, 16)",
			L"px-t0->HammingDistance(ps-t0)", L"ps-t0->HammingDistance(px-t0)" }) {
			H8Require(!Vm::ExpressionParser::ValidSyntax(badSlot, strictCtx),
				"H8-04 bogus stage slot (non-'s' second char) rejected");
		}
		H8Require(!Vm::ExpressionParser::ValidSyntax(L"ps-t0->HammingDistance(px-t0)"),
			"H8-04 HammingDistance argument rejects non-'s' stage slot even without strict mode");
		H8Require(Vm::ExpressionParser::ValidSyntax(L"ps-t0", strictCtx) &&
			Vm::ExpressionParser::ValidSyntax(L"vs-cb0->Size", strictCtx) &&
			Vm::ExpressionParser::ValidSyntax(L"cs-u0->Width", strictCtx),
			"H8-04 valid stage slots remain accepted");
	}

	// 2. Short-circuit IsSafeToSkipEvaluation parity (x0, ps, ps-t0 safe; ib, vb0, cs-u0 unsafe)
	{
		const auto scIni = dir / L"short_circuit.ini";
		WriteH8TextFile(scIni, "[Rendering]\nexpression_short_circuit = 1\n[Constants]\n");
		LoadH8Ini(scIni, "H8-04 load short_circuit ini");

		Vm::State vm;
		vm.PushLocalScope();
		vm.localScopes.back()[L"$snan_probe"] = std::bit_cast<double>(UINT64_C(0x7ff0000000000001));
		auto triggersRead = [&](const std::wstring &expr) -> bool {
			const auto saved = _mm_getcsr();
			_mm_setcsr((saved | _MM_MASK_INVALID) & ~_MM_EXCEPT_INVALID);
			(void)vm.Evaluate(expr);
			const bool invalid = (_mm_getcsr() & _MM_EXCEPT_INVALID) != 0;
			_mm_setcsr(saved);
			return invalid;
		};
		H8Require(!triggersRead(L"0 && (x0 == $snan_probe)"), "H8-04 x0 IniParam safe to skip");
		H8Require(!triggersRead(L"0 && (ps == $snan_probe)"), "H8-04 bare shader filter ps safe to skip");
		H8Require(!triggersRead(L"0 && (ps-t0 == $snan_probe)"), "H8-04 fixed ps-t0 safe to skip");
		H8Require(triggersRead(L"0 && (ib == $snan_probe)"), "H8-04 ib NOT safe to skip (DX11 parity)");
		H8Require(triggersRead(L"0 && (vb0 == $snan_probe)"), "H8-04 vb0 NOT safe to skip (DX11 parity)");
		H8Require(triggersRead(L"0 && (cs-u0 == $snan_probe)"), "H8-04 cs-u0 NOT safe to skip (DX11 parity)");
	}

	// 3. ScanExpressionForFrameVariables accumulates ALL bits (Window + Cursor + Other) across sections
	{
		const auto fvIni = dir / L"frame_vars_multi.ini";
		WriteH8TextFile(fvIni,
			"[Constants]\n"
			"global $w = 0\n"
			"global $cx = 0\n"
			"global $dpi = 0\n"
			"[CommandListA]\n"
			"$w = window_width\n"
			"[CommandListB]\n"
			"$cx = cursor_x\n"
			"[CommandListC]\n"
			"$dpi = effective_dpi\n");
		LoadH8Ini(fvIni, "H8-04 load multi-section frame vars");
		const int mask = Vm::VariableStore::frameVariableReferenced.load(std::memory_order_acquire);
		H8Require((mask & Vm::kFrameVarWindow) != 0 &&
			(mask & Vm::kFrameVarCursor) != 0 &&
			(mask & Vm::kFrameVarOther) != 0,
			"H8-04 frame variable scan accumulates Window | Cursor | Other across sections without early exit");
	}

	// 4. [Key*] undeclared $var does NOT create global, [Preset*] duplicate keeps first, [Hunting] root wins
	{
		const auto modIni = dir / L"mod_ns.ini";
		WriteH8TextFile(modIni,
			"namespace = ModNs\n"
			"[Constants]\n"
			"global $preset_v = 0\n"
			"global $key_ok = 0\n"
			"[PresetDup]\n"
			"$preset_v = 11\n"
			"$preset_v = 99\n"
			"[KeyUndeclTest]\n"
			"key = F15\n"
			"$key_ok = 5\n"
			"$never_declared_key_var = 123\n"
			"[Hunting]\n"
			"wipe_user_config = F21\n");
		const auto rootIni = dir / L"root_ns.ini";
		WriteH8TextFile(rootIni,
			"[Include]\n"
			"include = mod_ns.ini\n"
			"[Hunting]\n"
			"hunting = 1\n"
			"reload_config = F10\n"
			"reload_config = F19\n"
			"previous_vertexshader =\n"
			"wipe_user_config = CTRL ALT F10\n");

		Bunny::MigotoIniLoadResult loadRes;
		H8Require(Bunny::MigotoIniLoader::LoadWithIncludes(rootIni.c_str(), &loadRes), "H8-04 load root+mod");
		std::vector<std::wstring> huntWarns;
		auto huntBindings = DX12HuntingHotkeys::Parse(loadRes.document, huntWarns);
		auto &hotkeys = DX12HuntingHotkeys::Instance();
		hotkeys.Install(std::move(huntBindings), [](int) { return false; });
		const LONG64 f10Act = hotkeys.Poll([](int vk) { return vk == VK_F10; }, 10000);
		(void)hotkeys.Poll([](int) { return false; }, 10020);
		const LONG64 f19Act = hotkeys.Poll([](int vk) { return vk == VK_F19; }, 10040);
		(void)hotkeys.Poll([](int) { return false; }, 10060);
		const LONG64 prevVsAct = hotkeys.Poll([](int vk) { return vk == VK_NUMPAD4; }, 10070);
		(void)hotkeys.Poll([](int) { return false; }, 10075);
		const LONG64 wipeOldAct = hotkeys.Poll([](int vk) { return vk == VK_CONTROL || vk == VK_MENU || vk == VK_F10; }, 10080);
		(void)hotkeys.Poll([](int) { return false; }, 10100);
		const LONG64 f21Act = hotkeys.Poll([](int vk) { return vk == VK_F21; }, 10120);
		(void)hotkeys.Poll([](int) { return false; }, 10140);
		H8Require((f19Act & static_cast<LONG64>(DX12UiActionBits::ModReload)) != 0 && f10Act == 0,
			"H8-04 rebound [Hunting] reload_config replaces earlier binding");
		H8Require(prevVsAct == 0,
			"H8-04 empty root [Hunting] previous_vertexshader= unbinds default VK_NUMPAD4");
		H8Require((f21Act & static_cast<LONG64>(DX12UiActionBits::WipeUserConfig)) != 0 && wipeOldAct == 0,
			"H8-04 included [Hunting] non-empty override applies in load order (DX11 parity)");

		LoadH8Ini(rootIni, "H8-04 load runtime root+mod");
		// Press F15 via key binding processor -> $key_ok updates to 5, $never_declared_key_var stays absent!
		Bunny::MigotoKeyBindingUtils::ProcessBindings(
			gKeyBindings, gKeyFrame,
			[](int vk) { return vk == VK_F15; }, {},
			[](const std::wstring &, bool) {}, GetTickCount64);
		Bunny::MigotoKeyBindingUtils::ProcessBindings(
			gKeyBindings, gKeyFrame,
			[](int) { return false; }, {},
			[](const std::wstring &, bool) {}, GetTickCount64);
		H8Require(Vm::LookupVariable({}, L"$\\modns\\key_ok") == 5.0,
			"H8-04 declared key variable updated to 5");
		bool missingUndeclared = false;
		(void)Vm::LookupVariable({}, L"$\\modns\\never_declared_key_var", nullptr, &missingUndeclared);
		H8Require(missingUndeclared,
			"H8-04 [Key*] undeclared $var warned and was NOT created on press");

		// Verify [PresetDup] (namespaced as preset\modns\dup) kept first duplicate value (11), NOT second (99)!
		bool checkedPreset = false;
		for (const auto &[pname, preset] : gPresets) {
			if (pname == L"preset\\modns\\dup") {
				H8Require(preset.binding.variables.size() == 1 &&
					preset.binding.variables[0].values.size() == 1 &&
					preset.binding.variables[0].values[0].fixed.value_or(-1.0f) == 11.0f,
					"H8-04 namespaced [Preset*] duplicate key kept first value (11)");
				checkedPreset = true;
			}
		}
		H8Require(checkedPreset, "H8-04 found namespaced [PresetDup]");
	}

	// 5. [Constants] @Pool identity, post $PoolPersist dirty flag, Pool->SourceStride=-1,
	//    rt_width=-1 unbound, bare ps=-0.0f, draw_number/dispatch_number finite, reload live window_width
	{
		const auto poolIni = dir / L"constants_pool.ini";
		const auto userCfg = dir / L"d3dx_user.ini";
		std::filesystem::remove(userCfg, ec);
		WriteH8TextFile(poolIni,
			"[PoolPersist]\n"
			"pool_size = 2\n"
			"pool_index_type = ring\n"
			"pool_persist_variables = 1\n"
			"[Constants]\n"
			"global $pool_id = 0\n"
			"global $bad_ss = 99\n"
			"global $rt_w_out = 99\n"
			"global $ps_unbound = 99\n"
			"global $draw_n = -1\n"
			"global $disp_n = -1\n"
			"global $const_win_w = 0\n"
			"$pool_id = @PoolPersist\n"
			"$bad_ss = PoolPersist[99]->SourceStride\n"
			"$rt_w_out = rt_width\n"
			"$ps_unbound = ps\n"
			"$draw_n = draw_number\n"
			"$disp_n = dispatch_number\n"
			"$const_win_w = window_width\n"
			"post $PoolPersist[0] = 7\n"
			"[Present]\n"
			"$draw_n = draw_number\n"
			"$disp_n = dispatch_number\n");

		LoadH8Ini(poolIni, "H8-04 load constants_pool.ini");
		H8Require(Vm::LookupVariable({}, L"$pool_id") != 0.0,
			"H8-04 [Constants] @PoolPersist resolved non-zero pool identity");
		H8Require(Vm::LookupVariable({}, L"$bad_ss") == -1.0,
			"H8-04 PoolPersist[99]->SourceStride returns UNKNOWN (-1)");
		H8Require(Vm::LookupVariable({}, L"$rt_w_out") == -1.0,
			"H8-04 rt_width outside draw/dispatch returns -1.0");
		const float psUnbound = static_cast<float>(Vm::LookupVariable({}, L"$ps_unbound"));
		H8Require(psUnbound == 0.0f && std::signbit(psUnbound),
			"H8-04 bare shader filter ps without context returns -0.0f");
		H8Require(std::isnan(Vm::LookupVariable({}, L"$draw_n")) &&
			std::isnan(Vm::LookupVariable({}, L"$disp_n")),
			"H8-04 [Constants] draw_number/dispatch_number return NaN outside a game command-list recording context");
		H8Require(Vm::PersistDirty(),
			"H8-04 [Constants] post $PoolPersist[0] = 7 marked PersistDirty()");
		std::wstring savedUserCfgPath;
		H8Require(Vm::SaveCurrentIfDirty(savedUserCfgPath) && !Vm::PersistDirty(),
			"H8-04 SaveCurrentIfDirty flushed persistent pool variable and cleared PersistDirty()");

		// Run [Present] and confirm per-list counters stay NaN outside a game command-list recording context
		DX12PresentCall presCall{};
		DX12ModRunPresentPhase(nullptr, presCall, false);
		H8Require(std::isnan(Vm::LookupVariable({}, L"$draw_n")) &&
			std::isnan(Vm::LookupVariable({}, L"$disp_n")),
			"H8-04 [Present] draw_number/dispatch_number return NaN outside a game command-list recording context");

		// Reload with active swapchain -> [Constants] sees real live window_width!
		if (factory && device) {
			H8GpuContext ctx(device);
			ComPtr<IDXGIFactory4> rawFac = factory;
			void *facPtr = rawFac.Detach();
			H8Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &facPtr), "H8-04 wrap factory");
			ComPtr<IDXGIFactory4> wrappedFactory;
			wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(facPtr));
			HWND hwnd = CreateWindowExW(0, L"STATIC", L"H804_W", WS_POPUP,
				0, 0, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			if (hwnd) {
				DXGI_SWAP_CHAIN_DESC1 sd{};
				sd.Width = 800;
				sd.Height = 600;
				sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				sd.SampleDesc.Count = 1;
				sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
				sd.BufferCount = 2;
				sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
				ComPtr<IDXGISwapChain1> sc1;
				if (SUCCEEDED(wrappedFactory->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1)) && sc1) {
					IDXGISwapChain *nativeSc = static_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc1.Get()));
					DX12RuntimeState::SetActiveSwapChain(nativeSc);
					LoadH8Ini(poolIni, "H8-04 reload with active swapchain");
					H8Require(Vm::LookupVariable({}, L"$const_win_w") == 800.0,
						"H8-04 [Constants] on F10 reload reads live window_width=800 from active swapchain");
					DX12RuntimeState::SetActiveSwapChain(nullptr);
					DXGIHookRuntime::ForgetSwapChain(nativeSc);
					ctx.WaitIdle();
					sc1.Reset();
				}
				DestroyWindow(hwnd);
			}
			ctx.DumpDebugMessages();
			H8Require(ctx.debugErrorCount == 0, "H8-04 WARP test had 0 D3D12 Debug Layer errors");
		}
	}

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-04 reload empty ini");
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-04-expressions-constants-keys-presets\n");
}

void TestH805CommandListVmFastPathsLocalsAbortsParity(IDXGIFactory4 *, ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_05_vm_fastpaths_locals";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Bare `local $x` static persistence across invocations (DX11 static_vars parity)
	{
		Bunny::IniDocument doc;
		H8Require(doc.Parse(
			L"[Constants]\n"
			L"global $seen_static = 0\n"
			L"[CommandListStaticLocal]\n"
			L"local $counter\n"
			L"$counter = $counter + 1\n"
			L"$seen_static = $counter\n"),
			"H8-05 parse static local INI");
		Bunny::DX12ConstantsVmUtils::Initialize(doc);
		auto lists = Bunny::CompileCpuCommandLists(doc, { L"CommandListStaticLocal" });
		const auto runOnce = [&]() {
			return Bunny::RunCpuCommandPhase(lists, L"CommandListStaticLocal", false,
				[](const auto &) { return true; },
				[](Vm::State &vm, const Bunny::CommandListAction &action) {
					H8Require(ApplyDx12CommandVmAction(vm, action, false), "H8-05 apply static local action");
				});
		};
		H8Require(runOnce() && Vm::LookupVariable({}, L"$seen_static") == 1.0,
			"H8-05 first bare local $counter invocation saw 1");
		H8Require(runOnce() && Vm::LookupVariable({}, L"$seen_static") == 2.0,
			"H8-05 second bare local $counter invocation preserved value (2) instead of resetting to 0");
		Vm::ClearGlobals();
	}

	// 2. Range & dynamic CTO RequireTargetLocked + CompilePhasedCommandLists pre/post if rejection + disable_scissor deferred
	{
		DX12IaHashTargetPlan rangePlan;
		rangePlan.ResetKnown();
		Bunny::CommandListTarget vbRange{};
		vbRange.kind = Bunny::CommandListTargetKind::VertexBuffer;
		vbRange.rangeStartExpression = L"1";
		vbRange.rangeEndExpression = L"3";
		DX12ShaderOverrideIaTargetPlanUtils::RequireTargetLocked(vbRange, &rangePlan);
		H8Require(!rangePlan.requireAllIaBuffers && rangePlan.requireVertexBufferMask == ((1u << 1) | (1u << 2) | (1u << 3)),
			"H8-05 RequireTargetLocked expanded vb1-vb3 range into slots 1..3");

		DX12IaHashTargetPlan dynPlan;
		dynPlan.ResetKnown();
		Bunny::CommandListTarget dynVb{};
		dynVb.kind = Bunny::CommandListTargetKind::VertexBuffer;
		dynVb.slotExpression = L"$slot";
		DX12ShaderOverrideIaTargetPlanUtils::RequireTargetLocked(dynVb, &dynPlan);
		H8Require(dynPlan.requireAllIaBuffers,
			"H8-05 RequireTargetLocked marked dynamic slot target as RequireAll");

		Bunny::IniDocument doc;
		H8Require(doc.Parse(
			L"[CommandListBadPhaseIf]\n"
			L"pre if 1\n"
			L"post endif\n"
			L"[ShaderOverrideScissorOrder]\n"
			L"hash = 1122334455667788\n"
			L"disable_scissor = 1\n"
			L"run = CommandListEarly\n"
			L"[CommandListEarly]\n"
			L"x0 = 1\n"),
			"H8-05 parse phased control flow & disable_scissor INI");
		auto phased = Bunny::CompilePhasedCommandLists<Bunny::CpuCommandLists>(
			doc, { L"CommandListBadPhaseIf", L"ShaderOverrideScissorOrder" }, true,
			[](const auto &) { return true; }, [](const auto &) { return true; });
		H8Require(phased.at(L"commandlistbadphaseif").pre.empty() && phased.at(L"commandlistbadphaseif").post.empty(),
			"H8-05 CompilePhasedCommandLists rejected pre if / post endif");
		const auto &soPre = phased.at(L"shaderoverridescissororder").pre;
		H8Require(soPre.size() == 2 &&
			soPre[0].kind == Bunny::CommandListActionKind::Run &&
			MigotoIniCommandListUtils::EqualsI(soPre[0].commandList, L"CommandListEarly") &&
			soPre[1].kind == Bunny::CommandListActionKind::Run &&
			MigotoIniCommandListUtils::EqualsI(soPre[1].commandList, L"BuiltInCustomShaderDisableScissorClipping"),
			"H8-05 CompilePhasedCommandLists deferred disable_scissor to end of section");
	}

	// 3. Parse-time handlingSkip guard when preceded by ControlFlow / HandlingAbort
	{
		Bunny::IniDocument doc;
		H8Require(doc.Parse(
			L"[ShaderOverrideAbortBeforeSkip]\n"
			L"hash = aabbccdd11223344\n"
			L"if 1\n"
			L"  handling = abort\n"
			L"endif\n"
			L"handling = skip\n"
			L"[ShaderOverrideDirectSkip]\n"
			L"hash = aabbccdd11223355\n"
			L"handling = skip\n"),
			"H8-05 parse handlingSkip guard INI");
		Bunny::ShaderOverrideMap soMap;
		Bunny::MigotoShaderOverrideParser::ParseSections(doc, &soMap);
		H8Require(soMap.contains(0xaabbccdd11223344ull) && !soMap.at(0xaabbccdd11223344ull).handlingSkip,
			"H8-05 top-level handling=skip preceded by branch/abort does NOT set unconditional handlingSkip");
		H8Require(soMap.contains(0xaabbccdd11223355ull) && soMap.at(0xaabbccdd11223355ull).handlingSkip,
			"H8-05 unconditional top-level handling=skip still sets handlingSkip");
	}

	// 4. End-to-end WARP + D3D12 Debug Layer runtime verification:
	//    - Independent indexed-draw fast path does NOT bypass active PSO [ShaderOverride*]
	//    - Non-indexed draw with bound IB STILL matches checktextureoverride = ib
	//    - Child [CommandList*] locals survive [TextureOverride*] pre -> post
	//    - Compiled [TextureOverride*] bare checktextureoverride runs in post
	//    - Duplicate-hash [ShaderOverride*] merged branchLocalSlots do not collide
	//    - handling=abort before handling=skip honors runtime condition
	H8Require(device != nullptr, "H8-05 requires WARP D3D12 device");
	{
		H8GpuContext ctx(device);

		const char *vsSrc =
			"float4 main(float3 pos : POSITION) : SV_Position { return float4(pos, 1.0f); }\n";
		const char *psRedSrc =
			"float4 main() : SV_Target { return float4(1.0f, 0.0f, 0.0f, 1.0f); }\n";
		const char *psGreenSrc =
			"float4 main() : SV_Target { return float4(0.0f, 1.0f, 0.0f, 1.0f); }\n";
		const char *psBlueSrc =
			"float4 main() : SV_Target { return float4(0.0f, 0.0f, 1.0f, 1.0f); }\n";
		const char *psYellowSrc =
			"float4 main() : SV_Target { return float4(1.0f, 1.0f, 0.0f, 1.0f); }\n";

		auto vsBlob = CompileH8Shader(vsSrc, "main", "vs_5_0");
		auto psRedBlob = CompileH8Shader(psRedSrc, "main", "ps_5_0");
		auto psGreenBlob = CompileH8Shader(psGreenSrc, "main", "ps_5_0");
		auto psBlueBlob = CompileH8Shader(psBlueSrc, "main", "ps_5_0");
		auto psYellowBlob = CompileH8Shader(psYellowSrc, "main", "ps_5_0");

		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H8CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H8-05 serialize RS");
		ComPtr<ID3D12RootSignature> rs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H8-05 create RS");

		D3D12_INPUT_ELEMENT_DESC inputElem{};
		inputElem.SemanticName = "POSITION";
		inputElem.Format = DXGI_FORMAT_R32G32B32_FLOAT;
		inputElem.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

		auto makePso = [&](ID3DBlob *ps) {
			D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
			pd.pRootSignature = rs.Get();
			pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
			pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
			pd.InputLayout = { &inputElem, 1 };
			pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			pd.SampleMask = UINT_MAX;
			pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
			pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
			pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			pd.NumRenderTargets = 1;
			pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
			pd.SampleDesc.Count = 1;
			ComPtr<ID3D12PipelineState> pso;
			H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H8-05 create PSO");
			return pso;
		};

		auto psoIndep = makePso(psRedBlob.Get());
		auto psoNonIdx = makePso(psGreenBlob.Get());
		auto psoDup = makePso(psBlueBlob.Get());
		auto psoAbortSkip = makePso(psYellowBlob.Get());

		DX12PsoShaderInfo infoIndep{}, infoNonIdx{}, infoDup{}, infoAbortSkip{};
		H8Require(DX12GetPipelineStateShaderInfo(static_cast<ID3D12PipelineState *>(DX12Wrapper::Unwrap(psoIndep.Get())), &infoIndep) && infoIndep.hasPS,
			"H8-05 psoIndep shader info");
		H8Require(DX12GetPipelineStateShaderInfo(static_cast<ID3D12PipelineState *>(DX12Wrapper::Unwrap(psoNonIdx.Get())), &infoNonIdx) && infoNonIdx.hasPS,
			"H8-05 psoNonIdx shader info");
		H8Require(DX12GetPipelineStateShaderInfo(static_cast<ID3D12PipelineState *>(DX12Wrapper::Unwrap(psoDup.Get())), &infoDup) && infoDup.hasPS,
			"H8-05 psoDup shader info");
		H8Require(DX12GetPipelineStateShaderInfo(static_cast<ID3D12PipelineState *>(DX12Wrapper::Unwrap(psoAbortSkip.Get())), &infoAbortSkip) && infoAbortSkip.hasPS,
			"H8-05 psoAbortSkip shader info");

		auto createUploadBuf = [&](const void *data, UINT bytes) {
			D3D12_HEAP_PROPERTIES hp{};
			hp.Type = D3D12_HEAP_TYPE_UPLOAD;
			D3D12_RESOURCE_DESC bd{};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = bytes;
			bd.Height = 1;
			bd.DepthOrArraySize = 1;
			bd.MipLevels = 1;
			bd.SampleDesc.Count = 1;
			bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> res;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&res)), "H8-05 create upload buffer");
			void *mapped = nullptr;
			H8CheckHr(res->Map(0, nullptr, &mapped), "H8-05 map upload buffer");
			std::memcpy(mapped, data, bytes);
			res->Unmap(0, nullptr);
			return res;
		};

		const float verts[9] = { -1.f, -1.f, 0.f,  -1.f, 3.f, 0.f,  3.f, -1.f, 0.f };
		const uint32_t indices[3] = { 0, 1, 2 };
		auto vbRes = createUploadBuf(verts, sizeof(verts));
		auto ibRes = createUploadBuf(indices, sizeof(indices));

		D3D12_VERTEX_BUFFER_VIEW vbv{};
		vbv.BufferLocation = vbRes->GetGPUVirtualAddress();
		vbv.SizeInBytes = sizeof(verts);
		vbv.StrideInBytes = 12;

		D3D12_INDEX_BUFFER_VIEW ibv{};
		ibv.BufferLocation = ibRes->GetGPUVirtualAddress();
		ibv.SizeInBytes = sizeof(indices);
		ibv.Format = DXGI_FORMAT_R32_UINT;

		const uint32_t ibHash = DX12HashIaBufferContentView(ibv.BufferLocation, ibv.SizeInBytes, 0, static_cast<UINT>(ibv.Format), 0);
		const uint32_t vbHash = DX12HashIaBufferContentView(vbv.BufferLocation, vbv.SizeInBytes, vbv.StrideInBytes, 0, 0);
		H8Require(ibHash != 0 && vbHash != 0, "H8-05 IB and VB hashes non-zero");

		auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{};
		rtvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHd.NumDescriptors = 1;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-05 create RTV heap");
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

		char hexIndep[32], hexNonIdx[32], hexDup[32], hexAbortSkip[32], hexIb[16], hexVb[16];
		std::snprintf(hexIndep, sizeof(hexIndep), "%016llx", static_cast<unsigned long long>(infoIndep.ps));
		std::snprintf(hexNonIdx, sizeof(hexNonIdx), "%016llx", static_cast<unsigned long long>(infoNonIdx.ps));
		std::snprintf(hexDup, sizeof(hexDup), "%016llx", static_cast<unsigned long long>(infoDup.ps));
		std::snprintf(hexAbortSkip, sizeof(hexAbortSkip), "%016llx", static_cast<unsigned long long>(infoAbortSkip.ps));
		std::snprintf(hexIb, sizeof(hexIb), "%08x", ibHash);
		std::snprintf(hexVb, sizeof(hexVb), "%08x", vbHash);

		std::string ini;
		ini += "[Constants]\n";
		ini += "global $so_indep_ran = 0\n";
		ini += "global $to_indep_ran = 0\n";
		ini += "global $child_post_seen = 0\n";
		ini += "global $vb_post_seen = 0\n";
		ini += "global $nonidx_ib_ran = 0\n";
		ini += "global $dup_a = 0\n";
		ini += "global $dup_b = 0\n";
		ini += "global $do_abort = 1\n";
		ini += "global $after_abort_skip = 0\n";

		ini += "[ShaderOverrideIndep]\n";
		ini += "hash = " + std::string(hexIndep) + "\n";
		ini += "$so_indep_ran = $so_indep_ran + 1\n";
		ini += "checktextureoverride = ib\n";

		ini += "[CommandListChildLoc]\n";
		ini += "local $c = 17\n";
		ini += "post $child_post_seen = $c\n";

		ini += "[TextureOverrideIndepIb]\n";
		ini += "hash = " + std::string(hexIb) + "\n";
		ini += "match_first_index = 0\n";
		ini += "match_index_count = 3\n";
		ini += "$to_indep_ran = $to_indep_ran + 1\n";
		ini += "run = CommandListChildLoc\n";
		ini += "checktextureoverride = vb0\n";

		ini += "[TextureOverrideVbPost]\n";
		ini += "hash = " + std::string(hexVb) + "\n";
		ini += "post $vb_post_seen = 1\n";

		ini += "[ShaderOverrideNonIdx]\n";
		ini += "hash = " + std::string(hexNonIdx) + "\n";
		ini += "checktextureoverride = ib\n";

		ini += "[TextureOverrideNonIdxIb]\n";
		ini += "hash = " + std::string(hexIb) + "\n";
		ini += "match_index_count = 0\n";
		ini += "$nonidx_ib_ran = 1\n";

		ini += "[ShaderOverrideDupA]\n";
		ini += "hash = " + std::string(hexDup) + "\n";
		ini += "allow_duplicate_hash = 1\n";
		ini += "if 1\n";
		ini += "  local $a = 11\n";
		ini += "  post $dup_a = $a\n";
		ini += "endif\n";

		ini += "[ShaderOverrideDupB]\n";
		ini += "hash = " + std::string(hexDup) + "\n";
		ini += "allow_duplicate_hash = 1\n";
		ini += "if 1\n";
		ini += "  local $b = 22\n";
		ini += "  post $dup_b = $b\n";
		ini += "endif\n";

		ini += "[ShaderOverrideAbortSkip]\n";
		ini += "hash = " + std::string(hexAbortSkip) + "\n";
		ini += "if $do_abort\n";
		ini += "  handling = abort\n";
		ini += "endif\n";
		ini += "handling = skip\n";
		ini += "$after_abort_skip = 1\n";

		const auto runIni = dir / L"h8_05_runtime.ini";
		WriteH8TextFile(runIni, ini);
		LoadH8Ini(runIni, "H8-05 load runtime ini");

		ctx.Reset();
		D3D12_VIEWPORT vp{ 0.f, 0.f, 8.f, 8.f, 0.f, 1.f };
		D3D12_RECT sc{ 0, 0, 8, 8 };
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		const float clearClr[4] = { 0.f, 0.f, 0.f, 0.f };
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);

		// Draw 1: Independent indexed draw with active PSO ShaderOverride -> BOTH ShaderOverride AND TO run + child post local + nested vb0 post!
		ctx.list->SetPipelineState(psoIndep.Get());
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		// Draw 2: Non-indexed draw with IB still bound -> checktextureoverride = ib still matches!
		ctx.list->SetPipelineState(psoNonIdx.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Draw 3: Duplicate-hash ShaderOverride merged branchLocalSlots -> both $dup_a == 11 and $dup_b == 22!
		ctx.list->SetPipelineState(psoDup.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Draw 4: handling=abort before handling=skip with $do_abort=1 -> draw NOT skipped and $after_abort_skip stays 0!
		ctx.list->SetPipelineState(psoAbortSkip.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		ctx.ExecuteAndWait();

		H8Require(Vm::LookupVariable({}, L"$so_indep_ran") == 1.0 && Vm::LookupVariable({}, L"$to_indep_ran") == 1.0,
			"H8-05 independent indexed-draw fast path did NOT bypass active PSO [ShaderOverride*]");
		H8Require(Vm::LookupVariable({}, L"$child_post_seen") == 17.0,
			"H8-05 child [CommandList*] local survived [TextureOverride*] pre -> post");
		H8Require(Vm::LookupVariable({}, L"$vb_post_seen") == 1.0,
			"H8-05 nested checktextureoverride=vb0 inside [TextureOverride*] ran post");
		H8Require(Vm::LookupVariable({}, L"$nonidx_ib_ran") == 1.0,
			"H8-05 non-indexed draw with bound IB still matched checktextureoverride=ib");
		H8Require(Vm::LookupVariable({}, L"$dup_a") == 11.0 && Vm::LookupVariable({}, L"$dup_b") == 22.0,
			"H8-05 duplicate-hash merged [ShaderOverride*] branchLocalSlots did not collide");
		H8Require(Vm::LookupVariable({}, L"$after_abort_skip") == 0.0,
			"H8-05 handling=abort before handling=skip aborted before reaching skip");

		// Now flip $do_abort = 0 and verify handling=skip executes!
		Vm::SetGlobal(L"$do_abort", 0.0);
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->SetPipelineState(psoAbortSkip.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		H8Require(Vm::LookupVariable({}, L"$after_abort_skip") == 1.0,
			"H8-05 handling=skip ran when preceding conditional abort was false");

		ctx.DumpDebugMessages();
		H8Require(ctx.debugErrorCount == 0, "H8-05 WARP test had 0 D3D12 Debug Layer errors");
	}

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-05 reload empty ini");
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-05-commandlist-vm-fastpaths-locals-aborts\n");
}

void TestH806PresentClearKeyIndirectCallbacksParity(IDXGIFactory4 *, ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_06_present_clear_key_indirect";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. [Present]: undefined run=CommandListMissing tolerated, runs under show_original,
	//    and [CustomShader*] preset signal fires even when conditional draw emits 0 records.
	{
		const auto vsPath = dir / L"h806_vs.hlsl";
		const auto psPath = dir / L"h806_ps.hlsl";
		WriteH8TextFile(vsPath,
			"float4 main(uint id : SV_VertexID) : SV_Position { return float4(0,0,0,1); }\n");
		WriteH8TextFile(psPath,
			"float4 main() : SV_Target { return float4(1,0,0,1); }\n");
		const auto iniPath = dir / L"present_h806.ini";
		WriteH8TextFile(iniPath,
			"[Constants]\n"
			"global $present_ran = 0\n"
			"global $preset_val = 0\n"
			"[PresetNoDrawSignal]\n"
			"$preset_val = 77\n"
			"[CustomShaderPresetOnly]\n"
			"vs = h806_vs.hlsl\n"
			"ps = h806_ps.hlsl\n"
			"preset = NoDrawSignal\n"
			"if 0\n"
			"  draw = 3, 0\n"
			"endif\n"
			"[Present]\n"
			"run = CommandListDoesNotExist\n"
			"run = CustomShaderPresetOnly\n"
			"$present_ran = $present_ran + 1\n");

		LoadH8Ini(iniPath, "H8-06 load present ini");
		DX12HuntApplyConfiguration(HUNTING_MODE_SOFT_DISABLED);
		DX12HuntSetShowOriginal(true);
		DX12PresentCall presCall{};
		DX12ModRunPresentPhase(nullptr, presCall, false);
		DX12HuntSetShowOriginal(false);
		DX12HuntApplyConfiguration(HUNTING_MODE_DISABLED);

		H8Require(Vm::LookupVariable({}, L"$present_ran") == 1.0,
			"H8-06 standalone [Present] survived undefined run=CommandListDoesNotExist and ran during show_original");
		bool presetTriggered = false;
		for (const auto &[pname, preset] : gPresets) {
			if (pname == L"presetnodrawsignal" && preset.triggers) {
				std::vector<const void *> activeSources;
				if (preset.triggers->Consume())
					presetTriggered = true;
			}
		}
		H8Require(presetTriggered,
			"H8-06 [Present] [CustomShader*] preset signal fired even when 0 graphics draws were emitted");
	}

	// 2. [ClearRenderTargetView] upscaling_switch_bb scan + cyclic callback warning + [Key*] upscaling_switch_bb
	{
		const auto clearKeyIni = dir / L"clear_key_h806.ini";
		WriteH8TextFile(clearKeyIni,
			"[Device]\n"
			"upscaling = 1\n"
			"[Constants]\n"
			"global $key_ran = 0\n"
			"[ClearRenderTargetView]\n"
			"special = upscaling_switch_bb\n"
			"[CommandListCycleA]\n"
			"$key_ran = $key_ran + 1\n"
			"[CommandListCycleB]\n"
			"$key_ran = $key_ran + 10\n"
			"[CommandListKeyFlip]\n"
			"special = upscaling_switch_bb\n"
			"CommandListCycleA = ref CommandListCycleB\n"
			"CommandListCycleB = ref CommandListCycleA\n"
			"$key_ran = 5\n"
			"[KeyH806]\n"
			"key = F16\n"
			"run = CommandListKeyFlip\n");
		LoadH8Ini(clearKeyIni, "H8-06 load clear/key ini");
		H8Require(DX12DeviceConfig::ExplicitBbFlipUsed(),
			"H8-06 [ClearRenderTargetView] upscaling_switch_bb detected in hasExplicitUpscalingBbFlip");

		DX12DeviceConfig::SetUpscalingHooksArmed(true);
		DX12DeviceConfig::ResetBbIsUpscalingBbForFrame();
		H8Require(DX12DeviceConfig::BbIsUpscalingBb(), "H8-06 BbIsUpscalingBb starts true when armed");
		DX12OverlayStatusState::ClearNotices();
		DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListKeyFlip", false);
		H8Require(Vm::LookupVariable({}, L"$key_ran") == 5.0, "H8-06 Key command list ran");
		H8Require(!DX12DeviceConfig::BbIsUpscalingBb(), "H8-06 [Key*] upscaling_switch_bb flipped BbIsUpscalingBb to real");
		const auto warnMsgs = DX12OverlayStatusState::GetOverlayNoticeMessages(DX12OverlayNoticeSeverity::Warning);
		const bool hasCyclicWarn = std::any_of(warnMsgs.begin(), warnMsgs.end(), [](const std::wstring &m) {
			return m.find(L"Cyclic command list reference rejected") != std::wstring::npos;
		});
		H8Require(hasCyclicWarn,
			"H8-06 cyclic callback assignment emitted overlay warning");
		DX12DeviceConfig::SetUpscalingHooksArmed(false);
		DX12DeviceConfig::SetExplicitBbFlipUsed(false);
		DX12DeviceConfig::ResetBbIsUpscalingBbForFrame();
	}

	// 3. WARP + D3D12 Debug Layer: [ClearRenderTargetView] queuedPostTextureOverrides + ExecuteIndirect auto_check_texture_slots
	H8Require(device != nullptr, "H8-06 requires WARP D3D12 device");
	{
		H8GpuContext ctx(device);
		const char *vsSrc = "float4 main(float3 pos : POSITION) : SV_Position { return float4(pos, 1.0f); }\n";
		const char *psSrc = "float4 main() : SV_Target { return float4(0.25f, 0.5f, 0.75f, 1.0f); }\n";
		auto vsBlob = CompileH8Shader(vsSrc, "main", "vs_5_0");
		auto psBlob = CompileH8Shader(psSrc, "main", "ps_5_0");

		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H8CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H8-06 serialize RS");
		ComPtr<ID3D12RootSignature> rs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H8-06 create RS");

		D3D12_INPUT_ELEMENT_DESC inputElem{};
		inputElem.SemanticName = "POSITION";
		inputElem.Format = DXGI_FORMAT_R32G32B32_FLOAT;
		inputElem.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rs.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		pd.InputLayout = { &inputElem, 1 };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H8-06 create PSO");

		auto createUploadBuf = [&](const void *data, UINT bytes) {
			D3D12_HEAP_PROPERTIES hp{};
			hp.Type = D3D12_HEAP_TYPE_UPLOAD;
			D3D12_RESOURCE_DESC bd{};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = bytes;
			bd.Height = 1;
			bd.DepthOrArraySize = 1;
			bd.MipLevels = 1;
			bd.SampleDesc.Count = 1;
			bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> res;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&res)), "H8-06 create upload buffer");
			void *mapped = nullptr;
			H8CheckHr(res->Map(0, nullptr, &mapped), "H8-06 map upload buffer");
			std::memcpy(mapped, data, bytes);
			res->Unmap(0, nullptr);
			return res;
		};

		const float verts[9] = { -1.f, -1.f, 0.f,  -1.f, 3.f, 0.f,  3.f, -1.f, 0.f };
		auto vbRes = createUploadBuf(verts, sizeof(verts));
		D3D12_VERTEX_BUFFER_VIEW vbv{ vbRes->GetGPUVirtualAddress(), sizeof(verts), 12 };
		const uint32_t vbHash = DX12HashIaBufferContentView(vbv.BufferLocation, vbv.SizeInBytes, vbv.StrideInBytes, 0, 0);
		H8Require(vbHash != 0, "H8-06 VB hash non-zero");

		D3D12_DRAW_ARGUMENTS drawArgs{ 3, 1, 0, 0 };
		auto argBuf = createUploadBuf(&drawArgs, sizeof(drawArgs));
		D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
		argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
		D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
		sigDesc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
		sigDesc.NumArgumentDescs = 1;
		sigDesc.pArgumentDescs = &argDesc;
		ComPtr<ID3D12CommandSignature> cmdSig;
		H8CheckHr(ctx.wrappedDevice->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&cmdSig)), "H8-06 create cmd sig");

		auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{};
		rtvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHd.NumDescriptors = 1;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-06 create RTV heap");
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

		char hexVb[16];
		std::snprintf(hexVb, sizeof(hexVb), "%08x", vbHash);
		const auto gpuIni = dir / L"gpu_h806.ini";
		WriteH8TextFile(gpuIni,
			"[Rendering]\n"
			"auto_check_texture_slots = vb0\n"
			"[Constants]\n"
			"global $ind_vb_pre = 0\n"
			"global $ind_vb_post = 0\n"
			"global $clear_nested_post = 0\n"
			"global $clear_local_post = 0\n"
			"[TextureOverrideVbInd]\n"
			"hash = " + std::string(hexVb) + "\n"
			"$ind_vb_pre = $ind_vb_pre + 1\n"
			"post $ind_vb_post = $ind_vb_post + 1\n"
			"[ClearRenderTargetView]\n"
			"checktextureoverride = vb0\n"
			"[TextureOverrideClearVb]\n"
			"hash = " + std::string(hexVb) + "\n"
			"local $clr_loc = 42\n"
			"post $clear_nested_post = $clear_nested_post + 1\n"
			"post $clear_local_post = $clr_loc\n");
		LoadH8Ini(gpuIni, "H8-06 load GPU ini");

		ctx.Reset();
		D3D12_VIEWPORT vp{ 0.f, 0.f, 8.f, 8.f, 0.f, 1.f };
		D3D12_RECT sc{ 0, 0, 8, 8 };
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		const float clearClr[4] = { 0.f, 0.f, 0.f, 0.f };
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->ExecuteIndirect(cmdSig.Get(), 1, argBuf.Get(), 0, nullptr, 0);
		ctx.ExecuteAndWait();

		H8Require(Vm::LookupVariable({}, L"$ind_vb_pre") >= 1.0 && Vm::LookupVariable({}, L"$ind_vb_post") >= 1.0,
			"H8-06 ExecuteIndirect honored auto_check_texture_slots = vb0 without any [ShaderOverride*]");
		H8Require(Vm::LookupVariable({}, L"$clear_nested_post") == 2.0,
			"H8-06 [ClearRenderTargetView] + ExecuteIndirect ran TextureOverrideClearVb post exactly once per call");
		H8Require(Vm::LookupVariable({}, L"$clear_local_post") == 42.0,
			"H8-06 [ClearRenderTargetView] preserved local variable from pre to post");

		ctx.DumpDebugMessages();
		H8Require(ctx.debugErrorCount == 0, "H8-06 WARP test had 0 D3D12 Debug Layer errors");
	}

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-06 reload empty ini");
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-06-present-clear-key-indirect-callbacks\n");
}

static std::vector<uint8_t> StripDxbcChunk(const void *bytes, size_t size, uint32_t dropFourCC)
{
	const auto *src = static_cast<const uint8_t *>(bytes);
	if (!src || size < 32 || std::memcmp(src, "DXBC", 4) != 0)
		return {};
	uint32_t chunkCount = 0;
	std::memcpy(&chunkCount, src + 28, 4);
	std::vector<std::pair<uint32_t, std::vector<uint8_t>>> kept;
	for (uint32_t i = 0; i < chunkCount; ++i) {
		uint32_t off = 0;
		std::memcpy(&off, src + 32 + i * 4, 4);
		if (off + 8 > size) continue;
		uint32_t tag = 0, len = 0;
		std::memcpy(&tag, src + off, 4);
		std::memcpy(&len, src + off + 4, 4);
		if (tag == dropFourCC || off + 8 + len > size) continue;
		kept.emplace_back(tag, std::vector<uint8_t>(src + off + 8, src + off + 8 + len));
	}
	const uint32_t headerSize = 32u + static_cast<uint32_t>(kept.size()) * 4u;
	uint32_t totalSize = headerSize;
	for (const auto &[tag, payload] : kept)
		totalSize += 8u + static_cast<uint32_t>(payload.size());
	std::vector<uint8_t> out(totalSize, 0);
	std::memcpy(out.data(), src, 28);
	std::memcpy(out.data() + 24, &totalSize, 4);
	const uint32_t newCount = static_cast<uint32_t>(kept.size());
	std::memcpy(out.data() + 28, &newCount, 4);
	uint32_t cursor = headerSize;
	for (size_t i = 0; i < kept.size(); ++i) {
		std::memcpy(out.data() + 32 + i * 4, &cursor, 4);
		const uint32_t tag = kept[i].first;
		const uint32_t len = static_cast<uint32_t>(kept[i].second.size());
		std::memcpy(out.data() + cursor, &tag, 4);
		std::memcpy(out.data() + cursor + 4, &len, 4);
		if (len)
			std::memcpy(out.data() + cursor + 8, kept[i].second.data(), len);
		cursor += 8u + len;
	}
	return out;
}

void TestH807ShadersCustomShaderRegexDecompilerParity(IDXGIFactory4 *, ID3D12Device *device)
{
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_07_shaders_decompiler";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. DX12ShaderDetectIniParams (ini_params=-1 honored + SHEX fallback without RDEF)
	//    and DX12ShaderDetectSampler0 (SHEX fallback without RDEF)
	{
		const char *psSrc =
			"Texture1D<float4> IniParams : register(t120);\n"
			"Texture2D<float> DepthTex : register(t0);\n"
			"SamplerComparisonState CompSamp : register(s0);\n"
			"float4 main(float4 pos : SV_Position) : SV_Target {\n"
			"  float4 p = IniParams.Load(int2(0, 0));\n"
			"  float c = DepthTex.SampleCmpLevelZero(CompSamp, float2(0.5, 0.5), 0.5);\n"
			"  return p * c;\n"
			"}\n";
		auto psBlob = CompileH8Shader(psSrc, "main", "ps_5_0");
		UINT reg = 999;
		bool isBuf = true;
		H8Require(DX12ShaderDetectIniParams(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), 120, &reg, &isBuf) &&
			reg == 120 && !isBuf,
			"H8-07 DX12ShaderDetectIniParams detects t120 Texture1D via reflection");
		H8Require(!DX12ShaderDetectIniParams(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), -1, &reg, &isBuf),
			"H8-07 DX12ShaderDetectIniParams respects ini_params = -1 even when named IniParams");

		constexpr uint32_t kRdef = 'R' | ('D' << 8) | ('E' << 16) | ('F' << 24);
		auto stripped = StripDxbcChunk(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), kRdef);
		H8Require(!stripped.empty(), "H8-07 stripped RDEF from DXBC");
		reg = 999;
		isBuf = true;
		H8Require(DX12ShaderDetectIniParams(stripped.data(), stripped.size(), 120, &reg, &isBuf) &&
			reg == 120 && !isBuf,
			"H8-07 DX12ShaderDetectIniParams falls back to DXBC SHEX tokens when RDEF is absent");
		bool s0Decl = false, s0Comp = false;
		DX12ShaderDetectSampler0(stripped.data(), stripped.size(), &s0Decl, &s0Comp);
		H8Require(s0Decl && s0Comp,
			"H8-07 DX12ShaderDetectSampler0 falls back to DXBC SHEX tokens for comparison s0 when RDEF is absent");
	}

	// 2. [CustomShader*] unindexed blend= preserves earlier alpha= & mask=
	{
		Bunny::IniDocument blendIni;
		H8Require(blendIni.Parse(
			L"[CustomShaderBlendMerge]\n"
			L"alpha = MAX ONE ZERO\n"
			L"mask = 0x3\n"
			L"blend = ADD SRC_ALPHA INV_SRC_ALPHA\n"),
			"H8-07 parse CustomShaderBlendMerge ini");
		Bunny::CommandListMap clMap;
		std::vector<std::wstring> parseWarns;
		Bunny::MigotoCommandListParser::ParseSections(blendIni, &clMap, std::nullopt, &parseWarns);
		const Bunny::CommandListConfig *blendCfg = nullptr;
		for (const auto &[k, v] : clMap) {
			if (!_wcsicmp(k.c_str(), L"CustomShaderBlendMerge")) {
				blendCfg = &v;
				break;
			}
		}
		H8Require(blendCfg != nullptr, "H8-07 parsed CustomShaderBlendMerge section");
		Bunny::DX12CustomShaderElementSpec spec{};
		H8Require(Bunny::DX12CustomShaderElementParser::BuildSpec(*blendCfg, &spec),
			"H8-07 BuildSpec succeeded for CustomShaderBlendMerge");
		H8Require(!spec.blendSlots.empty() && spec.blendSlots[0].hasBlend && spec.blendSlots[0].hasAlpha &&
			spec.blendSlots[0].alphaOp == Bunny::DX12CustomShaderBlendOp::Max &&
			spec.blendSlots[0].alphaSrc == Bunny::DX12CustomShaderBlendFactor::One &&
			spec.blendSlots[0].alphaDst == Bunny::DX12CustomShaderBlendFactor::Zero &&
			spec.blendSlots[0].hasWriteMask && spec.blendSlots[0].writeMask == 0x3,
			"H8-07 unindexed blend= merged into blendSlots[0] without clobbering alpha= or mask=");
	}

	// 3. [ShaderRegex*] missing main section & missing shader_model warnings +
	//    19 [Rendering] decompiler auto-fix options + export_hlsl=1/2 HLSL error comments
	{
		const auto cfgIni = dir / L"decompile_regex_h807.ini";
		WriteH8TextFile(cfgIni,
			"[Rendering]\n"
			"export_hlsl = 2\n"
			"fix_sv_position = 1\n"
			"recompile_all_vs = 1\n"
			"fix_ZRepair_DepthTexture1 = t125.x\n"
			"fix_ZRepair_DepthTexture2 = t126.y\n"
			"fix_ZRepair_ZPosCalc1 = r0.x\n"
			"fix_ZRepair_ZPosCalc2 = r0.y\n"
			"fix_ZRepair_PositionTexture = t124\n"
			"fix_ZRepair_PositionCalc = r1.xyz\n"
			"fix_ZRepair_Dependencies1 = t1, t2\n"
			"fix_ZRepair_Dependencies2 = t3,t4\n"
			"fix_InvTransform = cb0[0], cb0[1]\n"
			"fix_ZRepair_DepthTextureHash = 1234abcd\n"
			"fix_BackProjectionTransform1 = cb1[0]\n"
			"fix_BackProjectionTransform2 = cb1[1]\n"
			"fix_ObjectPosition1 = cb2[0]\n"
			"fix_ObjectPosition2 = cb2[1]\n"
			"fix_ObjectPosition1Multiplier = 2.0\n"
			"fix_ObjectPosition2Multiplier = 3.0\n"
			"fix_MatrixOperand1 = cb3[0]\n"
			"fix_MatrixOperand1Multiplier = 4.0\n"
			"[ShaderRegexMissingModel]\n"
			"$x = 1\n"
			"[ShaderRegexOrphan.Pattern]\n"
			"^ret$\n");
		std::wstring statusMsg;
		bool hadWarnings = false;
		H8Require(DX12ModRuntimeLoad(cfgIni.c_str(), &statusMsg, &hadWarnings, nullptr, DX12ModLoadReason::UserReload),
			"H8-07 load decompiler+regex ini");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12HotPathState::Update();
		H8Require(hadWarnings && statusMsg.find(L"2 warning(s)") != std::wstring::npos,
			"H8-07 missing shader_model and orphan ShaderRegex.Pattern emitted exactly 2 warnings");

		const auto orphanOnlyIni = dir / L"orphan_only_h807.ini";
		WriteH8TextFile(orphanOnlyIni, "[ShaderRegexOrphanOnly.Pattern]\n^ret$\n");
		statusMsg.clear();
		hadWarnings = false;
		H8Require(DX12ModRuntimeLoad(orphanOnlyIni.c_str(), &statusMsg, &hadWarnings, nullptr, DX12ModLoadReason::UserReload),
			"H8-07 load orphan ShaderRegex ini");
		H8Require(hadWarnings && statusMsg.find(L"1 warning(s)") != std::wstring::npos,
			"H8-07 orphan [ShaderRegex*.Pattern] without main section emitted warning");

		const auto missingModelOnlyIni = dir / L"missing_model_only_h807.ini";
		WriteH8TextFile(missingModelOnlyIni, "[ShaderRegexNoModelOnly]\n$x = 1\n");
		statusMsg.clear();
		hadWarnings = false;
		H8Require(DX12ModRuntimeLoad(missingModelOnlyIni.c_str(), &statusMsg, &hadWarnings, nullptr, DX12ModLoadReason::UserReload),
			"H8-07 load missing shader_model ShaderRegex ini");
		H8Require(hadWarnings && statusMsg.find(L"1 warning(s)") != std::wstring::npos,
			"H8-07 [ShaderRegex*] missing shader_model emitted warning");

		// Reload cfgIni so exportConfig autoFix assertions below inspect its parsed values
		H8Require(DX12ModRuntimeLoad(cfgIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H8-07 reload decompiler ini");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12HotPathState::Update();

		const auto expCfg = DX12GetShaderExportConfig();
		H8Require(expCfg.autoFix.fixSvPosition && expCfg.autoFix.recompileVs &&
			expCfg.autoFix.zRepairDepthTexture1 == "t125" && expCfg.autoFix.zRepairDepthTextureReg1 == 'x' &&
			expCfg.autoFix.zRepairDepthTexture2 == "t126" && expCfg.autoFix.zRepairDepthTextureReg2 == 'y' &&
			expCfg.autoFix.zRepairZPosCalc1 == "r0.x" && expCfg.autoFix.zRepairZPosCalc2 == "r0.y" &&
			expCfg.autoFix.zRepairPositionTexture == "t124" && expCfg.autoFix.zRepairWorldPosCalc == "r1.xyz" &&
			expCfg.autoFix.zRepairDependencies1.size() == 2 && expCfg.autoFix.zRepairDependencies2.size() == 2 &&
			expCfg.autoFix.invTransforms.size() == 2 && expCfg.autoFix.zRepairDepthBuffer &&
			expCfg.autoFix.zBufferHashToInject == 0x1234abcd &&
			expCfg.autoFix.backProjectVector1 == "cb1[0]" && expCfg.autoFix.backProjectVector2 == "cb1[1]" &&
			expCfg.autoFix.objectPosId1 == "cb2[0]" && expCfg.autoFix.objectPosId2 == "cb2[1]" &&
			expCfg.autoFix.objectPosMul1 == "2.0" && expCfg.autoFix.objectPosMul2 == "3.0" &&
			expCfg.autoFix.matrixPosId1 == "cb3[0]" && expCfg.autoFix.matrixPosMul1 == "4.0",
			"H8-07 all 19 [Rendering] decompiler auto-fix options parsed into DX12ShaderExportConfig");

		// Verify export_hlsl=1 emits HLSL errors comment if recompile fails (e.g. invalid override shader model)
		auto simplePs = CompileH8Shader("float4 main() : SV_Target { return float4(1,0,0,1); }\n", "main", "ps_5_0");
		DX12HlslDecompileOptions decOpts;
		decOpts.exportLevel = 1;
		decOpts.overrideShaderModel = "vs_5_0"; // SV_Target is invalid in vs_5_0 -> forces FXC compile error!
		std::string hlslOut, diagOut;
		H8Require(DX12DecompileDxbcToHlsl(
			{ static_cast<const uint8_t *>(simplePs->GetBufferPointer()), simplePs->GetBufferSize() },
			decOpts, hlslOut, nullptr, &diagOut),
			"H8-07 DX12DecompileDxbcToHlsl level 1 succeeded");
		H8Require(hlslOut.find("HLSL errors") != std::string::npos && !diagOut.empty(),
			"H8-07 export_hlsl=1 emitted HLSL errors comment on failed FXC compile check");
	}

	// 4. WARP + D3D12 Debug Layer:
	//    (a) PrepareGameShader with topology=trianglelist survives F10 reload without re-calling IASetPrimitiveTopology
	//    (b) Inline [CustomShader*] inside [TextureOverride*] supports draw = from_caller AND draw = auto!
	H8Require(device != nullptr, "H8-07 requires WARP D3D12 device");
	{
		H8GpuContext ctx(device);
		const char *gameVsSrc = "float4 main(float3 pos : POSITION) : SV_Position { return float4(pos, 1.0f); }\n";
		const char *gamePsSrc = "float4 main() : SV_Target { return float4(0.1f, 0.1f, 0.1f, 1.0f); }\n";
		auto gameVs = CompileH8Shader(gameVsSrc, "main", "vs_5_0");
		auto gamePs = CompileH8Shader(gamePsSrc, "main", "ps_5_0");
		const uint64_t gamePsHash = DX12ModHashShaderBytecode(gamePs->GetBufferPointer(), gamePs->GetBufferSize());

		const auto customVsPath = dir / L"h807_inline_vs.hlsl";
		const auto customPsGreenPath = dir / L"h807_inline_ps_green.hlsl";
		const auto customPsBluePath = dir / L"h807_inline_ps_blue.hlsl";
		WriteH8TextFile(customVsPath,
			"float4 main(uint id : SV_VertexID) : SV_Position {\n"
			"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
			"  return float4(p[id % 3], 0.0, 1.0);\n"
			"}\n");
		WriteH8TextFile(customPsGreenPath,
			"float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n");
		WriteH8TextFile(customPsBluePath,
			"float4 main() : SV_Target { return float4(0.0, 0.0, 1.0, 1.0); }\n");

		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H8CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H8-07 serialize RS");
		ComPtr<ID3D12RootSignature> rs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)), "H8-07 create RS");

		D3D12_INPUT_ELEMENT_DESC inputElem{};
		inputElem.SemanticName = "POSITION";
		inputElem.Format = DXGI_FORMAT_R32G32B32_FLOAT;
		inputElem.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rs.Get();
		pd.VS = { gameVs->GetBufferPointer(), gameVs->GetBufferSize() };
		pd.PS = { gamePs->GetBufferPointer(), gamePs->GetBufferSize() };
		pd.InputLayout = { &inputElem, 1 };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H8-07 create PSO");

		const float verts[9] = { -1.f, -1.f, 0.f,  -1.f, 3.f, 0.f,  3.f, -1.f, 0.f };
		D3D12_HEAP_PROPERTIES upHp{};
		upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = sizeof(verts);
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> vbRes;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &bd,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vbRes)), "H8-07 create VB");
		void *mapped = nullptr;
		H8CheckHr(vbRes->Map(0, nullptr, &mapped), "H8-07 map VB");
		std::memcpy(mapped, verts, sizeof(verts));
		vbRes->Unmap(0, nullptr);
		D3D12_VERTEX_BUFFER_VIEW vbv{ vbRes->GetGPUVirtualAddress(), sizeof(verts), 12 };
		const uint32_t vbHash = DX12HashIaBufferContentView(vbv.BufferLocation, vbv.SizeInBytes, vbv.StrideInBytes, 0, 0);

		auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{};
		rtvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHd.NumDescriptors = 1;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-07 create RTV heap");
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();

		auto readCenterRgba = [&]() -> std::array<uint8_t, 4> {
			D3D12_HEAP_PROPERTIES rbHp{};
			rbHp.Type = D3D12_HEAP_TYPE_READBACK;
			D3D12_RESOURCE_DESC rbDesc{};
			rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			rbDesc.Width = 256 * 8;
			rbDesc.Height = 1;
			rbDesc.DepthOrArraySize = 1;
			rbDesc.MipLevels = 1;
			rbDesc.SampleDesc.Count = 1;
			rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> rb;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)), "H8-07 readback buf");
			ctx.Reset();
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b);
			D3D12_TEXTURE_COPY_LOCATION srcLoc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION dstLoc{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
			dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, 256 };
			ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &b);
			ctx.ExecuteAndWait();
			uint8_t *p = nullptr;
			H8CheckHr(rb->Map(0, nullptr, reinterpret_cast<void **>(&p)), "H8-07 map readback");
			std::array<uint8_t, 4> px{ p[4 * 256 + 4 * 4 + 0], p[4 * 256 + 4 * 4 + 1], p[4 * 256 + 4 * 4 + 2], p[4 * 256 + 4 * 4 + 3] };
			rb->Unmap(0, nullptr);
			return px;
		};

		char hexPs[32], hexVb[16];
		std::snprintf(hexPs, sizeof(hexPs), "%016llx", static_cast<unsigned long long>(gamePsHash));
		std::snprintf(hexVb, sizeof(hexVb), "%08x", vbHash);

		// (a) PrepareGameShader with topology=triangle_list rejects stale pre-F10 topology until re-bound,
		//     and runs cleanly once IASetPrimitiveTopology is observed in the active reload generation!
		const auto topoIni = dir / L"topo_h807.ini";
		WriteH8TextFile(topoIni,
			"[ShaderOverrideTopo]\n"
			"hash = " + std::string(hexPs) + "\n"
			"handling = skip\n"
			"run = CustomShaderTopoGreen\n"
			"[CustomShaderTopoGreen]\n"
			"vs = h807_inline_vs.hlsl\n"
			"ps = h807_inline_ps_green.hlsl\n"
			"topology = triangle_list\n"
			"draw = 3, 0\n");
		LoadH8Ini(topoIni, "H8-07 load topo ini");
		ctx.Reset();
		D3D12_VIEWPORT vp{ 0.f, 0.f, 8.f, 8.f, 0.f, 1.f };
		D3D12_RECT sc{ 0, 0, 8, 8 };
		const float clearClr[4] = { 0.f, 0.f, 0.f, 0.f };
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->SetPipelineState(pso.Get());
		// Simulate F10 reload while command list already has topology bound from previous generation:
		// PrepareGameShader must conservatively skip stale topology until topology is re-set!
		LoadH8Ini(topoIni, "H8-07 F10 reload topo ini while topology already bound");
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		const auto pxTopoStale = readCenterRgba();
		H8Require(pxTopoStale[0] == 0 && pxTopoStale[1] == 0 && pxTopoStale[2] == 0,
			"H8-07 PrepareGameShader skipped stale pre-F10 topology until re-bound");

		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		const auto pxTopo = readCenterRgba();
		H8Require(pxTopo[0] == 0 && pxTopo[1] == 255 && pxTopo[2] == 0,
			"H8-07 PrepareGameShader with topology=triangle_list rendered green once topology is bound in current generation");

		// (b) Inline [CustomShader*] inside [TextureOverride*] with draw = from_caller AND draw = auto
		const auto inlineIni = dir / L"inline_h807.ini";
		WriteH8TextFile(inlineIni,
			"[ShaderOverrideInline]\n"
			"hash = " + std::string(hexPs) + "\n"
			"checktextureoverride = vb0\n"
			"[TextureOverrideInlineVb]\n"
			"hash = " + std::string(hexVb) + "\n"
			"handling = skip\n"
			"run = CustomShaderInlineFromCaller\n"
			"[CustomShaderInlineFromCaller]\n"
			"vs = h807_inline_vs.hlsl\n"
			"ps = h807_inline_ps_blue.hlsl\n"
			"draw = from_caller\n");
		LoadH8Ini(inlineIni, "H8-07 load inline from_caller ini");
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		const auto pxFromCaller = readCenterRgba();
		H8Require(pxFromCaller[0] == 0 && pxFromCaller[1] == 0 && pxFromCaller[2] == 255,
			"H8-07 inline [CustomShader*] inside [TextureOverride*] rendered draw = from_caller");

		WriteH8TextFile(inlineIni,
			"[ShaderOverrideInline]\n"
			"hash = " + std::string(hexPs) + "\n"
			"checktextureoverride = vb0\n"
			"[TextureOverrideInlineVb]\n"
			"hash = " + std::string(hexVb) + "\n"
			"handling = skip\n"
			"run = CustomShaderInlineAuto\n"
			"[CustomShaderInlineAuto]\n"
			"vs = h807_inline_vs.hlsl\n"
			"ps = h807_inline_ps_green.hlsl\n"
			"draw = auto\n");
		LoadH8Ini(inlineIni, "H8-07 load inline auto ini");
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		const auto pxAuto = readCenterRgba();
		H8Require(pxAuto[0] == 0 && pxAuto[1] == 255 && pxAuto[2] == 0,
			"H8-07 [CustomShader*] inside [TextureOverride*] rendered draw = auto (gameDrawBody + iaPropertyEpoch)");

		WriteH8TextFile(inlineIni,
			"[ShaderOverrideInline]\n"
			"hash = " + std::string(hexPs) + "\n"
			"checktextureoverride = vb0\n"
			"[TextureOverrideInlineVb]\n"
			"hash = " + std::string(hexVb) + "\n"
			"handling = skip\n"
			"run = CustomShaderExplicitInlineAuto\n"
			"[CustomShaderExplicitInlineAuto]\n"
			"scope = inline\n"
			"vs = h807_inline_vs.hlsl\n"
			"ps = h807_inline_ps_blue.hlsl\n"
			"draw = auto\n");
		LoadH8Ini(inlineIni, "H8-07 load scope=inline auto ini");
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, clearClr, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		const auto pxInlineAuto = readCenterRgba();
		H8Require(pxInlineAuto[0] == 0 && pxInlineAuto[1] == 0 && pxInlineAuto[2] == 255,
			"H8-07 scope=inline [CustomShader*] rendered draw = auto via RecordInlineGraphicsElement");

		ctx.DumpDebugMessages();
		H8Require(ctx.debugErrorCount == 0, "H8-07 WARP test had 0 D3D12 Debug Layer errors");
	}

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-07 reload empty ini");
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-07-shaders-customshader-regex-decompiler\n");
}

void TestH808PoolsCopyRefClearDumpStoreParity(IDXGIFactory4 *, ID3D12Device *device)
{
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_08_pools_copy_ref_clear_dump_store";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H8GpuContext ctx(device);
	ctx.DumpDebugMessages();
	ctx.debugErrorCount = 0;

	// Compile shaders:
	// 1. Green solid PS (for copy o0 / copy_desc o0 / dump GPU copy / MSAA source)
	// 2. Texture sample PS (for reading back PoolMixed[0], PoolMsaaDst[0], ResourceTypelessColor, ResourceCopyO0Uav)
	// 3. Compute shader copying 4 floats from ByteAddressBuffer t0 -> RWByteAddressBuffer u0 (tests live ref vb0 & PoolMixed[1])
	// 4. Compute shader reading uint4 from Texture2D<uint4> t0 -> RWByteAddressBuffer u0 (tests uint UAV clear on RT+UAV texture)
	const auto vsBlob = CompileH8Shader(
		"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };\n"
		"  return float4(p[vid], 0, 1);\n"
		"}\n", "main", "vs_5_0");
	const auto psGreenBlob = CompileH8Shader(
		"float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n",
		"main", "ps_5_0");
	const auto psMagentaBlob = CompileH8Shader(
		"float4 main() : SV_Target { return float4(1.0, 0.0, 1.0, 1.0); }\n",
		"main", "ps_5_0");
	const auto psSampleBlob = CompileH8Shader(
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main(float4 pos : SV_Position) : SV_Target {\n"
		"  return tex0.Load(int3(0, 0, 0));\n"
		"}\n", "main", "ps_5_0");

	WriteH8TextFile(dir / L"h808_copy_buf_cs.hlsl",
		"ByteAddressBuffer srcBuf : register(t0);\n"
		"RWByteAddressBuffer dstBuf : register(u0);\n"
		"[numthreads(1,1,1)]\n"
		"void main() {\n"
		"  uint4 v = srcBuf.Load4(0);\n"
		"  dstBuf.Store4(0, v);\n"
		"}\n");
	WriteH8TextFile(dir / L"h808_read_uint_tex_cs.hlsl",
		"Texture2D<uint4> srcTex : register(t0);\n"
		"RWByteAddressBuffer dstBuf : register(u0);\n"
		"[numthreads(1,1,1)]\n"
		"void main() {\n"
		"  uint4 v = srcTex.Load(int3(0, 0, 0));\n"
		"  dstBuf.Store4(0, v);\n"
		"}\n");

	// Root signature with 1 SRV descriptor table at t0.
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
	H8CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H8-08 serialize RS");
	ComPtr<ID3D12RootSignature> rs;
	H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)),
		"H8-08 create RS");

	auto makePso = [&](ID3DBlob *ps, UINT sampleCount) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = rs.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = sampleCount;
		ComPtr<ID3D12PipelineState> pso;
		H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H8-08 create PSO");
		return pso;
	};
	const auto psoGreen = makePso(psGreenBlob.Get(), 1);
	const auto psoMsaaMagenta = makePso(psMagentaBlob.Get(), 4);
	const auto psoSample = makePso(psSampleBlob.Get(), 1);

	DX12PsoShaderInfo infoGreen{}, infoMsaa{}, infoSample{};
	H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoGreen.Get()), &infoGreen) && infoGreen.ps,
		"H8-08 green PS hash");
	H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoMsaaMagenta.Get()), &infoMsaa) && infoMsaa.ps,
		"H8-08 msaa PS hash");
	H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(psoSample.Get()), &infoSample) && infoSample.ps,
		"H8-08 sample PS hash");

	auto hex64 = [](uint64_t h) {
		char buf[32]{};
		std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
		return std::string(buf);
	};

	// Load INI BEFORE uploading/transitioning redTex so DX12 barrier state tracking is active (matching startup-with-mods).
	const auto iniPath = dir / L"d3dx.ini";
	{
		std::ostringstream ini;
		ini << "[Hunting]\nhunting = 1\n"
			<< "[Constants]\n"
			<< "global $mode = 0\n"
			<< "global $v0 = 0\n"
			<< "global $v1 = 0\n"
			<< "global $u0 = 0\n"
			<< "global $u1 = 0\n"
			<< "global $u2 = 0\n"
			<< "global $u3 = 0\n"
			<< "[PoolMixed]\npool_size = 4\npool_index_type = ring\n"
			<< "[PoolMsaaSrc]\npool_size = 2\npool_index_type = ring\n"
			<< "[PoolMsaaDst]\npool_size = 2\npool_index_type = ring\n"
			<< "[ResourceDescCopy]\n"
			<< "[ResourceCopyO0Uav]\nbind_flags = unordered_access\n"
			<< "[ResourceLiveVbRef]\n"
			<< "[ResourceOutBuf]\ntype = RWByteAddressBuffer\nstride = 4\narray = 4\n"
			<< "[ResourceTypelessDepth]\ntype = Texture2D\nwidth = 4\nheight = 4\nformat = R32_TYPELESS\nbind_flags = depth_stencil shader_resource\n"
			<< "[ResourceTypelessColor]\ntype = Texture2D\nwidth = 4\nheight = 4\nformat = R8G8B8A8_TYPELESS\nbind_flags = render_target shader_resource\n"
			<< "[ResourceRtUavTex]\ntype = Texture2D\nwidth = 4\nheight = 4\nformat = R32G32B32A32_UINT\nbind_flags = render_target unordered_access shader_resource\n"
			<< "[CustomShaderCopyBuf]\n"
			<< "cs = h808_copy_buf_cs.hlsl\n"
			<< "cs-u0 = ResourceOutBuf\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[CustomShaderReadUintTex]\n"
			<< "cs = h808_read_uint_tex_cs.hlsl\n"
			<< "cs-t0 = ResourceRtUavTex\n"
			<< "cs-u0 = ResourceOutBuf\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[ShaderOverrideGreen]\n"
			<< "hash = " << hex64(infoGreen.ps) << "\n"
			<< "post ResourceDescCopy = copy_desc o0\n"
			<< "post ResourceCopyO0Uav = copy o0\n"
			<< "post ResourceLiveVbRef = ref vb0\n"
			<< "post PoolMixed[0] = copy ps-t0\n"
			<< "post PoolMixed[1] = copy vb0\n"
			<< "post dump = dds ResourceCopyO0Uav\n"
			<< "post clear = ResourceTypelessDepth depth 0.5\n"
			<< "post clear = ResourceTypelessColor 0.25 0.5 0.75 1.0\n"
			<< "post clear = ResourceRtUavTex int 7 13 29 41\n"
			<< "[ShaderOverrideMsaa]\n"
			<< "hash = " << hex64(infoMsaa.ps) << "\n"
			<< "post PoolMsaaSrc[0] = copy o0\n"
			<< "post PoolMsaaDst[0:0] = resolve_msaa PoolMsaaSrc[0:0]\n"
			<< "[ShaderOverrideSample]\n"
			<< "hash = " << hex64(infoSample.ps) << "\n"
			<< "if $mode == 1\n"
			<< "  ps-t0 = PoolMixed[0]\n"
			<< "else if $mode == 2\n"
			<< "  ps-t0 = PoolMsaaDst[0]\n"
			<< "else if $mode == 3\n"
			<< "  ps-t0 = ResourceTypelessColor\n"
			<< "else if $mode == 4\n"
			<< "  ps-t0 = ResourceCopyO0Uav\n"
			<< "else if $mode == 5\n"
			<< "  cs-t0 = ResourceLiveVbRef\n"
			<< "  run = CustomShaderCopyBuf\n"
			<< "else if $mode == 6\n"
			<< "  cs-t0 = PoolMixed[1]\n"
			<< "  run = CustomShaderCopyBuf\n"
			<< "else if $mode == 7\n"
			<< "  run = CustomShaderReadUintTex\n"
			<< "else if $mode == 8\n"
			<< "  store = $v0, ResourceOutBuf, 0\n"
			<< "  store = $v1, ResourceOutBuf, 1\n"
			<< "  store = $u0, ResourceOutBuf, 0\n"
			<< "  store = $u1, ResourceOutBuf, 1\n"
			<< "  store = $u2, ResourceOutBuf, 2\n"
			<< "  store = $u3, ResourceOutBuf, 3\n"
			<< "endif\n";
		WriteH8TextFile(iniPath, ini.str());
	}
	LoadH8Ini(iniPath, "H8-08 load ini");
	DX12HotPathState::Update();

	// Create 4x4 single-sample RT, 4x4 4x-MSAA RT, 4x4 red SRV texture, and 512-byte upload VB (we bind offset 256!).
	const auto rt1x = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC msaaDesc{};
	msaaDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	msaaDesc.Width = 4;
	msaaDesc.Height = 4;
	msaaDesc.DepthOrArraySize = 1;
	msaaDesc.MipLevels = 1;
	msaaDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	msaaDesc.SampleDesc.Count = 4;
	msaaDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rt4x;
	H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &msaaDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt4x)), "H8-08 create 4x MSAA RT");

	const auto redTex = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_HEAP_PROPERTIES uploadHeap{};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC upDesc{};
	upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	upDesc.Width = 1024;
	upDesc.Height = 1;
	upDesc.DepthOrArraySize = 1;
	upDesc.MipLevels = 1;
	upDesc.SampleDesc.Count = 1;
	upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> redUpload;
	H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&redUpload)), "H8-08 create red upload");
	{
		uint8_t *mapped = nullptr;
		H8CheckHr(redUpload->Map(0, nullptr, reinterpret_cast<void **>(&mapped)), "H8-08 map red upload");
		for (UINT row = 0; row < 4; ++row) {
			for (UINT col = 0; col < 4; ++col) {
				uint8_t *p = mapped + row * 256 + col * 4;
				p[0] = 255; p[1] = 0; p[2] = 0; p[3] = 255;
			}
		}
		redUpload->Unmap(0, nullptr);
	}
	ctx.Reset();
	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = redTex.Get();
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = redUpload.Get();
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
	ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
	D3D12_RESOURCE_BARRIER toSrv{};
	toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	toSrv.Transition.pResource = redTex.Get();
	toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	ctx.list->ResourceBarrier(1, &toSrv);
	ctx.ExecuteAndWait();

	// Create 512-byte upload VB: offset 0 = sentinel (1,2,3,4), offset 256 = (11,22,33,44).
	ComPtr<ID3D12Resource> vbRes;
	H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vbRes)), "H8-08 create VB");
	auto writeVbPayload = [&](float a, float b, float c, float d) {
		float *mapped = nullptr;
		H8CheckHr(vbRes->Map(0, nullptr, reinterpret_cast<void **>(&mapped)), "H8-08 map VB");
		mapped[0] = 1.0f; mapped[1] = 2.0f; mapped[2] = 3.0f; mapped[3] = 4.0f;
		float *at256 = reinterpret_cast<float *>(reinterpret_cast<uint8_t *>(mapped) + 256);
		at256[0] = a; at256[1] = b; at256[2] = c; at256[3] = d;
		vbRes->Unmap(0, nullptr);
	};
	writeVbPayload(11.0f, 22.0f, 33.0f, 44.0f);
	D3D12_VERTEX_BUFFER_VIEW vbv{};
	vbv.BufferLocation = vbRes->GetGPUVirtualAddress() + 256;
	vbv.SizeInBytes = 16;
	vbv.StrideInBytes = 16;

	// Descriptor heaps
	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{};
	rtvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtvHd.NumDescriptors = 2;
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-08 RTV heap");
	const UINT rtvStep = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	D3D12_CPU_DESCRIPTOR_HANDLE rtv1xH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_CPU_DESCRIPTOR_HANDLE rtv4xH{ rtv1xH.ptr + rtvStep };
	ctx.wrappedDevice->CreateRenderTargetView(rt1x.Get(), nullptr, rtv1xH);
	ctx.wrappedDevice->CreateRenderTargetView(rt4x.Get(), nullptr, rtv4xH);

	D3D12_DESCRIPTOR_HEAP_DESC srvHd{};
	srvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	srvHd.NumDescriptors = 1;
	srvHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H8-08 SRV heap");
	ctx.wrappedDevice->CreateShaderResourceView(redTex.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());

	// Readback buffer for reading rt1x center pixel
	D3D12_HEAP_PROPERTIES rbHeap{};
	rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
	ComPtr<ID3D12Resource> rbBuf;
	H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)), "H8-08 readback buf");

	auto readRt1xPixel = [&]() -> std::array<uint8_t, 4> {
		ctx.Reset();
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = rt1x.Get();
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		ctx.list->ResourceBarrier(1, &b);
		D3D12_TEXTURE_COPY_LOCATION rbDst{};
		rbDst.pResource = rbBuf.Get();
		rbDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		rbDst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		D3D12_TEXTURE_COPY_LOCATION rtSrc{};
		rtSrc.pResource = rt1x.Get();
		rtSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		ctx.list->CopyTextureRegion(&rbDst, 0, 0, 0, &rtSrc, nullptr);
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		uint8_t *mapped = nullptr;
		D3D12_RANGE rr{ 0, 16 };
		H8CheckHr(rbBuf->Map(0, &rr, reinterpret_cast<void **>(&mapped)), "H8-08 map rb");
		std::array<uint8_t, 4> px{ mapped[0], mapped[1], mapped[2], mapped[3] };
		D3D12_RANGE wr{ 0, 0 };
		rbBuf->Unmap(0, &wr);
		return px;
	};

	const auto faDir = dir / L"FrameAnalysis-h8-08";
	H8Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faDir.c_str()), "H8-08 begin FA dir");
	DX12FrameAnalysis::RequestCapture();
	DX12FrameAnalysis::BeginCapture();
	wchar_t faPathBuf[MAX_PATH]{};
	UINT64 faSession = 0;
	H8Require(DX12FrameAnalysisState::GetPath(faPathBuf, ARRAYSIZE(faPathBuf), &faSession), "H8-08 FA active");

	D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	D3D12_RECT sc{ 0, 0, 4, 4 };
	const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

	// Pass 1: Draw green into rt1x (triggers copy_desc o0, copy o0 with UAV override, ref vb0, PoolMixed[0/1],
	// dump = dds ResourceCopyO0Uav, typeless DSV/RTV clear, and RT+UAV int clear) + draw 4x MSAA magenta (triggers resolve_msaa pool range).
	ctx.Reset();
	ctx.list->ClearRenderTargetView(rtv1xH, black, 0, nullptr);
	ctx.list->OMSetRenderTargets(1, &rtv1xH, FALSE, nullptr);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->SetGraphicsRootSignature(rs.Get());
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoGreen.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);

	ctx.list->ClearRenderTargetView(rtv4xH, black, 0, nullptr);
	ctx.list->OMSetRenderTargets(1, &rtv4xH, FALSE, nullptr);
	ctx.list->SetPipelineState(psoMsaaMagenta.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	DX12ReadbackPublishReady();

	DX12FrameAnalysis::EndCapture(faSession);
	DX12FrameAnalysis::FinishCommandReadbacks(faDir.c_str(), faSession);
	DX12FrameAnalysis::End(faSession);

	// 1. Verify copy_desc o0 produced TYPELESS color backing & typed SRV, and copy o0 honored destination UAV bind_flags override!
	{
		std::shared_ptr<const DX12TextureView> descView, uavView;
		H8Require(DX12DrawTextureCaptureUtils::ReadNamedView(
				ctx.wrappedDevice.Get(), nullptr, nullptr, L"ResourceDescCopy", descView) == DX12NamedTextureResult::Resolved &&
			descView && descView->resource, "H8-08 ResourceDescCopy view resolved");
		H8Require(descView->resource->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_TYPELESS,
			"H8-08 copy_desc o0 created R8G8B8A8_TYPELESS backing texture");
		H8Require(descView->desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM,
			"H8-08 copy_desc o0 preserved typed R8G8B8A8_UNORM SRV format");

		H8Require(DX12DrawTextureCaptureUtils::ReadNamedView(
				ctx.wrappedDevice.Get(), nullptr, nullptr, L"ResourceCopyO0Uav", uavView) == DX12NamedTextureResult::Resolved &&
			uavView && uavView->resource, "H8-08 ResourceCopyO0Uav view resolved");
		H8Require((uavView->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0,
			"H8-08 copy o0 honored destination [ResourceCopyO0Uav] bind_flags = unordered_access");
	}

	// 2. Verify dump = dds ResourceCopyO0Uav dumped real GPU pixels (no no_immutable_texture_upload skip!).
	{
		bool foundGpuCopyDds = false;
		bool sawImmutableSkip = false;
		for (const auto &entry : std::filesystem::directory_iterator(faDir, ec)) {
			if (!entry.is_regular_file())
				continue;
			const auto lower = Bunny::IniDocumentText::ToLower(entry.path().filename().wstring());
			if (lower == L"log.jsonl" || lower == L"log.txt") {
				std::ifstream f(entry.path());
				std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
				if (text.find("no_immutable_texture_upload") != std::string::npos)
					sawImmutableSkip = true;
			} else if (lower.ends_with(L".dds") && lower.find(L"resourcecopyo0uav") != std::wstring::npos) {
				std::ifstream f(entry.path(), std::ios::binary);
				std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
				// Standard DDS header is 128 bytes (or 148 with DX10); green RGBA pixel (0,255,0,255) must appear in payload.
				if (bytes.size() >= 128 + 16) {
					const size_t dataOff = (bytes.size() >= 148 && bytes[84] == 'D' && bytes[85] == 'X' && bytes[86] == '1' && bytes[87] == '0') ? 148 : 128;
					if (dataOff + 4 <= bytes.size() &&
						bytes[dataOff + 0] == 0 && bytes[dataOff + 1] == 255 &&
						bytes[dataOff + 2] == 0 && bytes[dataOff + 3] == 255)
						foundGpuCopyDds = true;
				}
			}
		}
		H8Require(!sawImmutableSkip, "H8-08 dump = dds ResourceCopyO0Uav did NOT log no_immutable_texture_upload");
		H8Require(foundGpuCopyDds, "H8-08 dump = dds ResourceCopyO0Uav wrote real green GPU-readback DDS pixels");
	}

	auto runSampleMode = [&](int mode) {
		MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(mode));
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv1xH, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv1xH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetPipelineState(psoSample.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
	};

	// 3. Mode 1: General untyped PoolMixed[0] (texture) renders red (255,0,0,255).
	runSampleMode(1);
	const auto pxPoolTex = readRt1xPixel();
	H8Require(pxPoolTex[0] == 255 && pxPoolTex[1] == 0 && pxPoolTex[2] == 0 && pxPoolTex[3] == 255,
		"H8-08 unified general pool texture read PoolMixed[0] rendered red");

	// 4. Mode 2: PoolMsaaDst[0:0] = resolve_msaa PoolMsaaSrc[0:0] resolved 4x MSAA magenta to 1x SRV.
	runSampleMode(2);
	const auto pxMsaaResolved = readRt1xPixel();
	H8Require(pxMsaaResolved[0] == 255 && pxMsaaResolved[1] == 0 && pxMsaaResolved[2] == 255 && pxMsaaResolved[3] == 255,
		"H8-08 pool range resolve_msaa resolved 4x MSAA magenta to single-sample PoolMsaaDst[0]");

	// 5. Mode 3: clear = ResourceTypelessColor 0.25 0.5 0.75 1.0 cleared typeless RTV cleanly.
	runSampleMode(3);
	const auto pxTypelessClr = readRt1xPixel();
	H8Require(std::abs(static_cast<int>(pxTypelessClr[0]) - 64) <= 2 &&
		std::abs(static_cast<int>(pxTypelessClr[1]) - 128) <= 2 &&
		std::abs(static_cast<int>(pxTypelessClr[2]) - 191) <= 2 &&
		pxTypelessClr[3] == 255,
		"H8-08 clear on R8G8B8A8_TYPELESS RTV produced ~(64,128,191,255)");

	// 6. Mode 4: ResourceCopyO0Uav contains green (0,255,0,255).
	runSampleMode(4);
	const auto pxCopyO0 = readRt1xPixel();
	H8Require(pxCopyO0[0] == 0 && pxCopyO0[1] == 255 && pxCopyO0[2] == 0 && pxCopyO0[3] == 255,
		"H8-08 copy o0 with UAV bind_flags override retained green pixels");

	// 7. Mode 5: ResourceLiveVbRef = ref vb0 reads live offset-256 VB data (11,22), AND mutating the VB in-place
	// WITHOUT re-running `ref vb0` immediately reflects (91,92) — proving live zero-copy reference!
	runSampleMode(5);
	runSampleMode(8);
	double v0 = MigotoCommandVmUtils::LookupVariable({}, L"$v0");
	double v1 = MigotoCommandVmUtils::LookupVariable({}, L"$v1");
	H8Require(std::fabs(v0 - 11.0) < 0.01 && std::fabs(v1 - 22.0) < 0.01,
		"H8-08 ref vb0 read initial offset-256 payload (11, 22)");

	writeVbPayload(91.0f, 92.0f, 93.0f, 94.0f);
	runSampleMode(5);
	runSampleMode(8);
	v0 = MigotoCommandVmUtils::LookupVariable({}, L"$v0");
	v1 = MigotoCommandVmUtils::LookupVariable({}, L"$v1");
	H8Require(std::fabs(v0 - 91.0) < 0.01 && std::fabs(v1 - 92.0) < 0.01,
		"H8-08 ref vb0 observed in-place VB mutation (91, 92) proving live zero-copy ref");

	// 8. Mode 6: General untyped PoolMixed[1] (buffer copy of vb0 BEFORE mutation!) still holds (11,22).
	runSampleMode(6);
	runSampleMode(8);
	v0 = MigotoCommandVmUtils::LookupVariable({}, L"$v0");
	v1 = MigotoCommandVmUtils::LookupVariable({}, L"$v1");
	H8Require(std::fabs(v0 - 11.0) < 0.01 && std::fabs(v1 - 22.0) < 0.01,
		"H8-08 unified general pool buffer copy PoolMixed[1] preserved snapshot (11, 22)");

	// 9. Mode 7: clear = ResourceRtUavTex int 7 13 29 41 used UAV uint clear on RT+UAV R32G32B32A32_UINT texture!
	runSampleMode(7);
	runSampleMode(8);
	const double u0 = MigotoCommandVmUtils::LookupVariable({}, L"$u0");
	const double u1 = MigotoCommandVmUtils::LookupVariable({}, L"$u1");
	const double u2 = MigotoCommandVmUtils::LookupVariable({}, L"$u2");
	const double u3 = MigotoCommandVmUtils::LookupVariable({}, L"$u3");
	const auto asUint = [](double d) {
		const float f = static_cast<float>(d);
		return std::bit_cast<uint32_t>(f);
	};
	H8Require(asUint(u0) == 7u && asUint(u1) == 13u && asUint(u2) == 29u && asUint(u3) == 41u,
		"H8-08 clear int on RT+UAV texture cleared exact uint4 (7, 13, 29, 41) via UAV");

	ctx.DumpDebugMessages();
	H8Require(ctx.debugErrorCount == 0, "H8-08 WARP test had 0 D3D12 Debug Layer errors");

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-08 reload empty ini");
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-08-pools-copy-ref-clear-dump-store\n");
}

void TestH809TextureOverrideRegionDHashTrackingParity(IDXGIFactory4 *, ID3D12Device *device)
{
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_09_texture_override_region_dhash_tracking";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H8GpuContext ctx(device);
	ctx.DumpDebugMessages();
	ctx.debugErrorCount = 0;

	const auto hex32 = [](uint32_t h) {
		char buf[16]{};
		std::snprintf(buf, sizeof(buf), "%08x", h);
		return std::string(buf);
	};

	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_HEAP_PROPERTIES readbackHeap{ D3D12_HEAP_TYPE_READBACK };

	// 1. Sub-4KB partial write cache + cross-thread Map (worker thread) -> Unmap (main thread)!
	{
		const auto bootIni = dir / L"boot_cache.ini";
		WriteH8TextFile(bootIni,
			"[Rendering]\n"
			"cache_resource_data = all\n"
			"track_region_hashes = 1\n"
			"[TextureOverrideBoot]\n"
			"hash = deadbeef\n");
		LoadH8Ini(bootIni, "H8-09 load cache_resource_data boot ini");
		DX12HotPathState::Update();

		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = 16384; // 4 pages
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> partialBuf;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&partialBuf)), "H8-09 create 16KB upload buf");

		std::array<uint8_t, 256> sliceA{};
		std::array<uint8_t, 256> sliceB{};
		for (size_t i = 0; i < 256; ++i) {
			sliceA[i] = static_cast<uint8_t>((i * 7 + 13) & 0xFF);
			sliceB[i] = static_cast<uint8_t>((i * 11 + 29) & 0xFF);
		}

		// Map on worker thread, write sliceA at [512, 768), Unmap on main thread!
		uint8_t *mappedPtr = nullptr;
		std::thread mapThread([&]() {
			void *p = nullptr;
			D3D12_RANGE noRead{ 0, 0 };
			if (SUCCEEDED(partialBuf->Map(0, &noRead, &p)) && p) {
				mappedPtr = static_cast<uint8_t *>(p);
				std::memcpy(mappedPtr + 512, sliceA.data(), sliceA.size());
			}
		});
		mapThread.join();
		H8Require(mappedPtr != nullptr, "H8-09 worker thread Map succeeded");
		const D3D12_RANGE writtenA{ 512, 768 };
		partialBuf->Unmap(0, &writtenA);

		std::array<uint8_t, 256> readBack{};
		H8Require(DX12ReadCachedBufferBytes(partialBuf.Get(), 512, 256, readBack.data()) &&
			std::memcmp(readBack.data(), sliceA.data(), 256) == 0,
			"H8-09 cross-thread Map/Unmap + sub-4KB partial range [512,768) readable from cache");
		H8Require(!DX12ReadCachedBufferBytes(partialBuf.Get(), 0, 256, readBack.data()),
			"H8-09 unwritten sub-page slice [0,256) stays invalid");

		// Write adjacent sliceB at [768, 1024) and verify merged [512, 1024) range reads cleanly!
		void *p2 = nullptr;
		D3D12_RANGE noRead{ 0, 0 };
		H8CheckHr(partialBuf->Map(0, &noRead, &p2), "H8-09 map sliceB");
		std::memcpy(static_cast<uint8_t *>(p2) + 768, sliceB.data(), sliceB.size());
		const D3D12_RANGE writtenB{ 768, 1024 };
		partialBuf->Unmap(0, &writtenB);

		std::array<uint8_t, 512> merged{};
		H8Require(DX12ReadCachedBufferBytes(partialBuf.Get(), 512, 512, merged.data()) &&
			std::memcmp(merged.data(), sliceA.data(), 256) == 0 &&
			std::memcmp(merged.data() + 256, sliceB.data(), 256) == 0,
			"H8-09 adjacent sub-4KB partial writes merged cleanly to [512,1024)");
	}

	// 2. track_region_hashes indexed-draw VB estimation + region-over-whole priority + vb1 filter_index!
	{
		D3D12_RESOURCE_DESC vbd{};
		vbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		vbd.Width = 256; // 16 vertices * 16 bytes
		vbd.Height = 1;
		vbd.DepthOrArraySize = 1;
		vbd.MipLevels = 1;
		vbd.SampleDesc.Count = 1;
		vbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> vbRes;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &vbd, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&vbRes)), "H8-09 create VB");

		std::array<uint32_t, 64> vbWords{};
		for (size_t i = 0; i < vbWords.size(); ++i)
			vbWords[i] = static_cast<uint32_t>(0xA0000000u + i * 17u);
		void *mapped = nullptr;
		H8CheckHr(vbRes->Map(0, nullptr, &mapped), "H8-09 map VB");
		std::memcpy(mapped, vbWords.data(), sizeof(vbWords));
		vbRes->Unmap(0, nullptr);

		const D3D12_GPU_VIRTUAL_ADDRESS vbVa = vbRes->GetGPUVirtualAddress();
		const uint32_t wholeVbHash = DX12HashIaBufferContentView(vbVa, 256, 16, DXGI_FORMAT_UNKNOWN, 0);
		// Indexed draw with firstVertex=6, indexCount=20 -> estVerts = (3*20+10)/20+3 = 6 -> offset=96, size=96.
		uint32_t estRegionHash = 0;
		H8Require(DX12ComputeOrCachedBufferRegionCrc32c(vbVa, 96, 96, &estRegionHash) &&
			estRegionHash != 0 && estRegionHash != wholeVbHash,
			"H8-09 computed distinct indexed-draw VB region hash");

		const auto regIni = dir / L"region_indexed.ini";
		{
			std::ostringstream ini;
			ini << "[Rendering]\n"
				<< "track_region_hashes = 1\n"
				<< "[TextureOverrideWholeVb]\n"
				<< "hash = " << hex32(wholeVbHash) << "\n"
				<< "filter_index = 11\n"
				<< "[TextureOverrideIndexedRegionVb]\n"
				<< "hash = " << hex32(estRegionHash) << "\n"
				<< "filter_index = 22\n";
			WriteH8TextFile(regIni, ini.str());
		}
		LoadH8Ini(regIni, "H8-09 load region_indexed.ini");
		DX12HotPathState::Update();

		DX12IaHashState iaState{};
		DX12IaBufferHash vbEntry{};
		vbEntry.slot = 0;
		vbEntry.vertexView = { vbVa, 256, 16 };
		vbEntry.hash = wholeVbHash;
		iaState.vertexBuffers.push_back(vbEntry);

		Bunny::CommandListTarget vbTarget{};
		vbTarget.kind = Bunny::CommandListTargetKind::VertexBuffer;
		vbTarget.slot = 0;

		std::vector<DX12TextureOverrideMatch> matches;
		H8Require(FindTargetTextureOverride(nullptr, iaState, vbTarget, 0, 20, 1, 6, 0, 0, &matches) &&
			matches.size() == 1 && matches[0].config->section == L"TextureOverrideIndexedRegionVb",
			"H8-09 track_region_hashes indexed draw estimated VB region & preferred region over whole-resource");

		// Unmatched sub-region falls back to whole-resource override cleanly.
		H8Require(FindTargetTextureOverride(nullptr, iaState, vbTarget, 0, 20, 1, 0, 0, 0, &matches) &&
			matches.size() == 1 && matches[0].config->section == L"TextureOverrideWholeVb",
			"H8-09 track_region_hashes fell back to whole-resource when sub-region had no match");

		// Verify `$fi = vb1` inside a real [ShaderOverride*] indexed draw call uses slot=1 & track_region_hashes!
		const auto vsBlob = CompileH8Shader(
			"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
			"  float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };\n"
			"  return float4(p[vid % 3], 0, 1);\n"
			"}\n", "main", "vs_5_0");
		const auto psBlob = CompileH8Shader(
			"float4 main() : SV_Target { return float4(0.2, 0.4, 0.6, 1.0); }\n",
			"main", "ps_5_0");
		D3D12_ROOT_SIGNATURE_DESC rsd{};
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H8CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H8-09 serialize RS");
		ComPtr<ID3D12RootSignature> rs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)),
			"H8-09 create RS");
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
		H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "H8-09 create PSO");
		DX12PsoShaderInfo psoInfo{};
		H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &psoInfo) && psoInfo.ps,
			"H8-09 ps hash");
		char psHex[32]{};
		std::snprintf(psHex, sizeof(psHex), "%016llx", static_cast<unsigned long long>(psoInfo.ps));

		{
			std::ostringstream ini;
			ini << "[Rendering]\n"
				<< "track_region_hashes = 1\n"
				<< "[Constants]\n"
				<< "global $fi_vb1 = 0\n"
				<< "[TextureOverrideWholeVb]\n"
				<< "hash = " << hex32(wholeVbHash) << "\n"
				<< "filter_index = 11\n"
				<< "[TextureOverrideIndexedRegionVb]\n"
				<< "hash = " << hex32(estRegionHash) << "\n"
				<< "filter_index = 22\n"
				<< "[ShaderOverrideVb1Filter]\n"
				<< "hash = " << psHex << "\n"
				<< "$fi_vb1 = vb1\n";
			WriteH8TextFile(regIni, ini.str());
		}
		LoadH8Ini(regIni, "H8-09 reload region_indexed with ShaderOverrideVb1Filter");
		DX12HotPathState::Update();

		D3D12_RESOURCE_DESC ibd = vbd;
		ibd.Width = 64;
		ComPtr<ID3D12Resource> ibRes;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &ibd, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&ibRes)), "H8-09 create IB");
		{
			uint16_t *ibMap = nullptr;
			H8CheckHr(ibRes->Map(0, nullptr, reinterpret_cast<void **>(&ibMap)), "H8-09 map IB");
			for (uint16_t i = 0; i < 20; ++i)
				ibMap[i] = static_cast<uint16_t>(i % 3);
			ibRes->Unmap(0, nullptr);
		}
		const auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-09 RTV heap");
		const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

		ctx.Reset();
		D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		D3D12_INDEX_BUFFER_VIEW ibv{ ibRes->GetGPUVirtualAddress(), 40, DXGI_FORMAT_R16_UINT };
		D3D12_VERTEX_BUFFER_VIEW vbv1{ vbVa, 256, 16 };
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->IASetVertexBuffers(1, 1, &vbv1);
		ctx.list->SetGraphicsRootSignature(rs.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->DrawIndexedInstanced(20, 1, 0, 6, 0);
		ctx.ExecuteAndWait();
		const double fiReg = MigotoCommandVmUtils::LookupVariable({}, L"$fi_vb1");
		H8Require(std::fabs(fiReg - 22.0) < 0.01,
			"H8-09 $fi_vb1 = vb1 inside [ShaderOverride*] used track_region_hashes indexed VB estimation -> 22");
	}

	// 3. DX12ModAdjustUavDesc with FirstElement > 0 on creation-resized VLR buffer (0 Debug Layer errors!)
	{
		const auto vlrIni = dir / L"vlr_first_elem.ini";
		WriteH8TextFile(vlrIni,
			"[Rendering]\n"
			"allow_buffer_resize = 1\n"
			"[TextureOverrideVlrFirstElem]\n"
			"match_type = buffer\n"
			"match_byte_width = 256\n"
			"override_byte_stride = 16\n"
			"override_vertex_count = 64\n");
		LoadH8Ini(vlrIni, "H8-09 load vlr_first_elem.ini");
		DX12HotPathState::Update();

		D3D12_RESOURCE_DESC uavBd{};
		uavBd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		uavBd.Width = 256; // resized to 64 * 16 = 1024
		uavBd.Height = 1;
		uavBd.DepthOrArraySize = 1;
		uavBd.MipLevels = 1;
		uavBd.SampleDesc.Count = 1;
		uavBd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		uavBd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> vlrBuf;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBd, D3D12_RESOURCE_STATE_COMMON,
			nullptr, IID_PPV_ARGS(&vlrBuf)), "H8-09 create VLR UAV buf");
		H8Require(vlrBuf->GetDesc().Width == 1024, "H8-09 VLR buffer resized 256 -> 1024");

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 16;
		uavDesc.Buffer.NumElements = 16;
		uavDesc.Buffer.StructureByteStride = 16;
		ID3D12Resource *rawVlr = DX12WrapperRuntimeUtils::UnwrapResource(vlrBuf.Get());
		H8Require(DX12ModAdjustUavDesc(rawVlr, &uavDesc, "h8_09"),
			"H8-09 DX12ModAdjustUavDesc adjusted FirstElement=16 UAV");
		H8Require(uavDesc.Buffer.NumElements == 48,
			"H8-09 DX12ModAdjustUavDesc set NumElements = 64 - 16 = 48 (in-bounds!)");

		D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> uavHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&uavHeap)), "H8-09 create UAV heap");
		ctx.wrappedDevice->CreateUnorderedAccessView(vlrBuf.Get(), nullptr, &uavDesc, uavHeap->GetCPUDescriptorHandleForHeapStart());
	}

	// 4. Creation overrides: exact-hash skips fuzzy, per-rule multiply overflow rollback preserves earlier rule,
	//    AND expand_region_copy = 1 on PLACED_FOOTPRINT upload copy!
	{
		D3D12_RESOURCE_DESC exactTexDesc{};
		exactTexDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		exactTexDesc.Width = 16;
		exactTexDesc.Height = 16;
		exactTexDesc.DepthOrArraySize = 1;
		exactTexDesc.MipLevels = 1;
		exactTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		exactTexDesc.SampleDesc.Count = 1;
		exactTexDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		const uint32_t exactDescHash = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(exactTexDesc, 0);

		const auto createIni = dir / L"creation_h809.ini";
		{
			std::ostringstream ini;
			ini << "[TextureOverrideExactCreate]\n"
				<< "hash = " << hex32(exactDescHash) << "\n"
				<< "Format = R16G16B16A16_FLOAT\n"
				<< "[TextureOverrideFuzzySkippedOnExact]\n"
				<< "match_type = Texture2D\n"
				<< "match_width = 16\n"
				<< "match_height = 16\n"
				<< "match_format = R8G8B8A8_UNORM\n"
				<< "match_bind_flags = +render_target\n"
				<< "Width = 64\n"
				<< "[TextureOverrideOverflowBase]\n"
				<< "match_type = Texture2D\n"
				<< "match_width = 32\n"
				<< "match_height = 32\n"
				<< "match_format = R8G8B8A8_UNORM\n"
				<< "match_priority = 1\n"
				<< "Width = 48\n"
				<< "[TextureOverrideOverflowBad]\n"
				<< "match_type = Texture2D\n"
				<< "match_width = 32\n"
				<< "match_height = 32\n"
				<< "match_format = R8G8B8A8_UNORM\n"
				<< "match_priority = 5\n"
				<< "width_multiply = 9999999999\n"
				<< "[TextureOverrideExpandFootprint]\n"
				<< "match_type = Texture2D\n"
				<< "match_width = 8\n"
				<< "match_height = 4\n"
				<< "match_format = R8G8B8A8_UNORM\n"
				<< "expand_region_copy = 1\n";
			WriteH8TextFile(createIni, ini.str());
		}
		LoadH8Ini(createIni, "H8-09 load creation_h809.ini");
		DX12HotPathState::Update();

		ComPtr<ID3D12Resource> exactRes;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &exactTexDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
			nullptr, IID_PPV_ARGS(&exactRes)), "H8-09 create exact-hash RT");
		const auto ed = exactRes->GetDesc();
		H8Require(ed.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && ed.Width == 16,
			"H8-09 exact creation hash override applied Format and skipped fuzzy Width=64");

		D3D12_RESOURCE_DESC ovDesc = exactTexDesc;
		ovDesc.Width = 32;
		ovDesc.Height = 32;
		ovDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		ComPtr<ID3D12Resource> ovRes;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &ovDesc, D3D12_RESOURCE_STATE_COMMON,
			nullptr, IID_PPV_ARGS(&ovRes)), "H8-09 create overflow-rollback tex");
		H8Require(ovRes->GetDesc().Width == 48,
			"H8-09 multiply overflow rolled back only overflowing rule, preserving Width=48");

		// Test expand_region_copy = 1 on PLACED_FOOTPRINT upload copy (8x4 RGBA8)!
		const auto expDst = CreateH8Texture2D(ctx.wrappedDevice.Get(), 8, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_RESOURCE_DESC fpBufDesc{};
		fpBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		fpBufDesc.Width = 1024;
		fpBufDesc.Height = 1;
		fpBufDesc.DepthOrArraySize = 1;
		fpBufDesc.MipLevels = 1;
		fpBufDesc.SampleDesc.Count = 1;
		fpBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> fpUpload, fpZero, fpRb;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &fpBufDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&fpUpload)), "H8-09 create fp upload");
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &fpBufDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&fpZero)), "H8-09 create fp zero");
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &fpBufDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&fpRb)), "H8-09 create fp readback");
		{
			uint8_t *p = nullptr;
			H8CheckHr(fpZero->Map(0, nullptr, reinterpret_cast<void **>(&p)), "H8-09 map zero");
			std::memset(p, 0, 1024);
			fpZero->Unmap(0, nullptr);
			H8CheckHr(fpUpload->Map(0, nullptr, reinterpret_cast<void **>(&p)), "H8-09 map upload");
			std::memset(p, 0, 1024);
			for (UINT y = 0; y < 4; ++y) {
				for (UINT x = 0; x < 8; ++x) {
					uint8_t *px = p + y * 256 + x * 4;
					px[0] = static_cast<uint8_t>(10 + x * 10);
					px[1] = static_cast<uint8_t>(20 + y * 10);
					px[2] = 0xAA;
					px[3] = 0xFF;
				}
			}
			fpUpload->Unmap(0, nullptr);
		}
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION dstLoc{ expDst.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION zeroLoc{};
		zeroLoc.pResource = fpZero.Get();
		zeroLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		zeroLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 8, 4, 1, 256 };
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &zeroLoc, nullptr);

		D3D12_TEXTURE_COPY_LOCATION upLoc = zeroLoc;
		upLoc.pResource = fpUpload.Get();
		const D3D12_BOX subBox{ 2, 1, 0, 4, 3, 1 }; // rows 1..2, cols 2..3 -> should expand to cols 0..7!
		ctx.list->CopyTextureRegion(&dstLoc, 2, 1, 0, &upLoc, &subBox);

		D3D12_RESOURCE_BARRIER toSrc{};
		toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toSrc.Transition = { expDst.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &toSrc);
		D3D12_TEXTURE_COPY_LOCATION rbLoc = zeroLoc;
		rbLoc.pResource = fpRb.Get();
		ctx.list->CopyTextureRegion(&rbLoc, 0, 0, 0, &dstLoc, nullptr);
		ctx.ExecuteAndWait();

		uint8_t *rbPtr = nullptr;
		D3D12_RANGE rr{ 0, 1024 };
		H8CheckHr(fpRb->Map(0, &rr, reinterpret_cast<void **>(&rbPtr)), "H8-09 map fp rb");
		H8Require(rbPtr[0 * 256 + 0 * 4 + 2] == 0, "H8-09 expand_region_copy footprint preserved untouched row y=0");
		H8Require(rbPtr[1 * 256 + 0 * 4 + 0] == 10 && rbPtr[1 * 256 + 0 * 4 + 2] == 0xAA,
			"H8-09 expand_region_copy footprint expanded left to x=0 on row y=1");
		H8Require(rbPtr[2 * 256 + 7 * 4 + 0] == 80 && rbPtr[2 * 256 + 7 * 4 + 2] == 0xAA,
			"H8-09 expand_region_copy footprint expanded right to x=7 on row y=2");
		D3D12_RANGE noW{ 0, 0 };
		fpRb->Unmap(0, &noW);
	}

	// 5. Full-size pSrcBox does NOT trigger false-positive hash_contaminated (partial box still does!)
	{
		const auto srcTex = CreateH8Texture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_SOURCE);
		const auto dstTex = CreateH8Texture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12Resource *rawSrc = DX12WrapperRuntimeUtils::UnwrapResource(srcTex.Get());
		ID3D12Resource *rawDst = DX12WrapperRuntimeUtils::UnwrapResource(dstTex.Get());
		const auto td = dstTex->GetDesc();

		const int prevTrackUpdates = DX12HotPathState::trackTextureUpdates.exchange(0, std::memory_order_relaxed);
		const UINT64 prevFlags = DX12HotPathState::HookWorkFlags.exchange(
			DX12HotPathState::FLAG_HUNT_ENABLED | DX12HotPathState::FLAG_NEEDS_MOD_WORK, std::memory_order_acq_rel);
		DX12ForgetResourceHashContamination(rawDst);
		DX12CacheTextureHash(rawSrc, 0xCAFE1234u, &td, "h809_src");
		DX12CacheTextureHash(rawDst, 0xCAFE1234u, &td, "h809_dst");

		D3D12_TEXTURE_COPY_LOCATION dLoc{ dstTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION sLoc{ srcTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		const D3D12_BOX fullBox{ 0, 0, 0, 16, 16, 1 };
		ctx.Reset();
		ctx.list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, &fullBox);
		ctx.ExecuteAndWait();

		uint32_t cFlags = 0;
		bool cContam = false;
		DX12GetResourceHashContamination(rawDst, &cFlags, &cContam);
		H8Require(!cContam, "H8-09 full-size pSrcBox with matching hash did NOT falsely set hash_contaminated");

		const D3D12_BOX partBox{ 0, 0, 0, 4, 4, 1 };
		ctx.Reset();
		ctx.list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, &partBox);
		ctx.ExecuteAndWait();
		DX12GetResourceHashContamination(rawDst, &cFlags, &cContam);
		H8Require(cContam, "H8-09 partial 4x4 pSrcBox properly set hash_contaminated");

		DX12HotPathState::trackTextureUpdates.store(prevTrackUpdates, std::memory_order_relaxed);
		DX12HotPathState::HookWorkFlags.store(prevFlags, std::memory_order_release);
	}

	ctx.DumpDebugMessages();
	H8Require(ctx.debugErrorCount == 0, "H8-09 WARP test had 0 D3D12 Debug Layer errors");

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-09 reload empty ini");
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-09-texture-override-region-dhash-tracking\n");
}

void TestH810HuntingFrameAnalysisMcpParity(IDXGIFactory4 *, ID3D12Device *device)
{
	std::error_code ec;
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_h8_10_hunting_fa_mcp";
	const auto sfDir = dir / L"ShaderFixes";
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(sfDir, ec);

	H8GpuContext ctx(device);
	ctx.DumpDebugMessages();
	ctx.debugErrorCount = 0;

	DX12Mcp::StopTrace();
	DX12Mcp::LiveStop();

	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_HEAP_PROPERTIES readbackHeap{ D3D12_HEAP_TYPE_READBACK };

	auto hex64 = [](uint64_t h) {
		char buf[32]{};
		std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
		return std::string(buf);
	};

	auto makeBufDesc = [](UINT64 width, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = width;
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		bd.Flags = flags;
		return bd;
	};

	auto createUploadBuf = [&](const void *data, size_t size) {
		const auto bd = makeBufDesc((std::max<size_t>)(size, 256));
		ComPtr<ID3D12Resource> res;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&res)), "H8-10 create upload buf");
		void *p = nullptr;
		H8CheckHr(res->Map(0, nullptr, &p), "H8-10 map upload buf");
		std::memset(p, 0, static_cast<size_t>(bd.Width));
		if (data && size)
			std::memcpy(p, data, size);
		res->Unmap(0, nullptr);
		return res;
	};

	// --- Part 1: Hunting parity (CS Pink/Zero != Skip, PS Skip still runs [ShaderOverride*], reload_fixes #include) ---
	{
		// Compute pipeline writing 0x55AA1234u to root UAV u0.
		D3D12_ROOT_PARAMETER csRp{};
		csRp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		csRp.Descriptor = { 0, 0 };
		D3D12_ROOT_SIGNATURE_DESC csRsd{ 1, &csRp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> csRsBlob, rsErr;
		H8CheckHr(D3D12SerializeRootSignature(&csRsd, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr), "H8-10 serialize cs RS");
		ComPtr<ID3D12RootSignature> csRs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
			IID_PPV_ARGS(&csRs)), "H8-10 create cs RS");
		auto csBlob = CompileH8Shader(
			"RWByteAddressBuffer dst : register(u0);\n"
			"[numthreads(1,1,1)] void main() { dst.Store(0, 0x55AA1234u); }\n",
			"main", "cs_5_0");
		D3D12_COMPUTE_PIPELINE_STATE_DESC csPd{ csRs.Get(), { csBlob->GetBufferPointer(), csBlob->GetBufferSize() } };
		ComPtr<ID3D12PipelineState> csPso;
		H8CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPd, IID_PPV_ARGS(&csPso)), "H8-10 create cs PSO");

		// Graphics pipeline drawing green fullscreen triangle.
		D3D12_ROOT_SIGNATURE_DESC gfxRsd{};
		ComPtr<ID3DBlob> gfxRsBlob;
		H8CheckHr(D3D12SerializeRootSignature(&gfxRsd, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &rsErr), "H8-10 serialize gfx RS");
		ComPtr<ID3D12RootSignature> gfxRs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(),
			IID_PPV_ARGS(&gfxRs)), "H8-10 create gfx RS");
		auto vsBlob = CompileH8Shader(
			"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
			"  float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };\n"
			"  return float4(p[vid % 3], 0, 1);\n"
			"}\n", "main", "vs_5_0");
		auto psBlob = CompileH8Shader(
			"float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n", "main", "ps_5_0");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxPd{};
		gfxPd.pRootSignature = gfxRs.Get();
		gfxPd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		gfxPd.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		gfxPd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gfxPd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gfxPd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gfxPd.SampleMask = UINT_MAX;
		gfxPd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gfxPd.NumRenderTargets = 1;
		gfxPd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gfxPd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> gfxPso;
		H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gfxPd, IID_PPV_ARGS(&gfxPso)), "H8-10 create gfx PSO");

		DX12PsoShaderInfo gfxInfo{}, csInfo{};
		H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(gfxPso.Get()), &gfxInfo) && gfxInfo.hasPS,
			"H8-10 gfx PS hash");
		H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get()), &csInfo) && csInfo.hasCS,
			"H8-10 CS hash");

		// Write an unobserved ShaderFix with #include "h810_inc.hlsl" to verify reload_fixes ID3DInclude!
		WriteH8TextFile(sfDir / L"h810_inc.hlsl", "float4 HelperColor() { return float4(0.1, 0.2, 0.3, 1.0); }\n");
		WriteH8TextFile(sfDir / L"0123456789abcdef-ps_replace.txt",
			"#include \"h810_inc.hlsl\"\n"
			"float4 main() : SV_Target { return HelperColor(); }\n");

		const auto huntIni = dir / L"hunt_h810.ini";
		{
			std::ostringstream ini;
			ini << "[Rendering]\noverride_directory = " << sfDir.string() << "\n"
				<< "[Hunting]\nhunting = 1\nmarking_mode = skip\n"
				<< "[Constants]\nglobal $skip_pre = 0\nglobal $skip_post = 0\n"
				<< "[ShaderOverrideSkipCheck]\n"
				<< "hash = " << hex64(gfxInfo.ps) << "\n"
				<< "$skip_pre = 77\n"
				<< "post $skip_post = 88\n"
				<< "draw = 3, 0\n";
			WriteH8TextFile(huntIni, ini.str());
		}
		LoadH8Ini(huntIni, "H8-10 load hunt_h810.ini");
		H8Require(DX12ModReloadShaderFixesOnly(true),
			"H8-10 reload_fixes compiled unobserved HLSL with #include via ID3DInclude");

		const auto uavBd = makeBufDesc(256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		ComPtr<ID3D12Resource> csOut;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBd,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&csOut)), "H8-10 create csOut");
		const uint32_t sentinel = 0x11111111u;
		auto zeroUp = createUploadBuf(&sentinel, sizeof(sentinel));
		ComPtr<ID3D12Resource> rbBuf;
		const auto rbBd = makeBufDesc(2048);
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbBd,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)), "H8-10 create rbBuf");

		auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-10 RTV heap");
		const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

		auto runCsAndDraw = [&]() -> std::pair<uint32_t, std::array<uint8_t, 4>> {
			ctx.Reset();
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { csOut.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST };
			ctx.list->ResourceBarrier(1, &b);
			ctx.list->CopyBufferRegion(csOut.Get(), 0, zeroUp.Get(), 0, 4);
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			ctx.list->ResourceBarrier(1, &b);

			ctx.list->SetComputeRootSignature(csRs.Get());
			ctx.list->SetPipelineState(csPso.Get());
			ctx.list->SetComputeRootUnorderedAccessView(0, csOut->GetGPUVirtualAddress());
			ctx.list->Dispatch(1, 1, 1);

			const float redClear[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
			D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
			D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->ClearRenderTargetView(rtvH, redClear, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);

			D3D12_RESOURCE_BARRIER rbBarriers[2]{};
			rbBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			rbBarriers[0].Transition = { csOut.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
			rbBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			rbBarriers[1].Transition = { rt.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(2, rbBarriers);
			ctx.list->CopyBufferRegion(rbBuf.Get(), 0, csOut.Get(), 0, 4);
			D3D12_TEXTURE_COPY_LOCATION rtSrc{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION rbDst{ rbBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
			rbDst.PlacedFootprint.Offset = 512;
			rbDst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
			ctx.list->CopyTextureRegion(&rbDst, 0, 0, 0, &rtSrc, nullptr);
			std::swap(rbBarriers[0].Transition.StateBefore, rbBarriers[0].Transition.StateAfter);
			std::swap(rbBarriers[1].Transition.StateBefore, rbBarriers[1].Transition.StateAfter);
			ctx.list->ResourceBarrier(2, rbBarriers);
			ctx.ExecuteAndWait();
			DX12HuntOnPresent();

			uint8_t *p = nullptr;
			D3D12_RANGE r{ 0, 1024 };
			H8CheckHr(rbBuf->Map(0, &r, reinterpret_cast<void **>(&p)), "H8-10 map rb");
			uint32_t csWord = 0;
			std::memcpy(&csWord, p, 4);
			std::array<uint8_t, 4> px{ p[512], p[513], p[514], p[515] };
			D3D12_RANGE nw{ 0, 0 };
			rbBuf->Unmap(0, &nw);
			return { csWord, px };
		};

		DX12HuntResetSelection();
		DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED, -1, false, false, 1.0f, DX12HuntMarkingMode::Skip);
		DX12HotPathState::Update();
		DX12HuntNextCS();
		DX12HuntNextPS();
		runCsAndDraw(); // populate & select CS + PS

		// Under Skip: CS is skipped (sentinel stays 0x11111111u), draw & replacement draw are skipped (red clear),
		// YET [ShaderOverrideSkipCheck] pre & post variables STILL ran!
		MigotoCommandVmUtils::SetGlobal(L"$skip_pre", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$skip_post", 0.0);
		DX12HuntSetMarkingMode(DX12HuntMarkingMode::Skip);
		auto [csSkip, pxSkip] = runCsAndDraw();
		H8Require(csSkip == sentinel, "H8-10 marking_mode=skip suppressed selected CS dispatch");
		H8Require(pxSkip[0] == 255 && pxSkip[1] == 0 && pxSkip[2] == 0,
			"H8-10 marking_mode=skip suppressed both original and replacement draws");
		H8Require(std::fabs(MigotoCommandVmUtils::LookupVariable({}, L"$skip_pre") - 77.0) < 0.01 &&
			std::fabs(MigotoCommandVmUtils::LookupVariable({}, L"$skip_post") - 88.0) < 0.01,
			"H8-10 marking_mode=skip still executed [ShaderOverride*] pre & post command lists");

		// Under Pink and Zero: selected CS MUST run normally (DX11 parity: only Skip suppresses CS)!
		DX12HuntSetMarkingMode(DX12HuntMarkingMode::Pink);
		auto [csPink, pxPink] = runCsAndDraw();
		H8Require(csPink == 0x55AA1234u, "H8-10 marking_mode=pink did NOT skip selected CS (DX11 parity)");
		H8Require(pxPink[0] == 255 && pxPink[1] == 0 && pxPink[2] == 255,
			"H8-10 marking_mode=pink still rendered selected PS bright pink");

		DX12HuntSetMarkingMode(DX12HuntMarkingMode::Zero);
		auto [csZero, pxZero] = runCsAndDraw();
		H8Require(csZero == 0x55AA1234u, "H8-10 marking_mode=zero did NOT skip selected CS (DX11 parity)");
		H8Require(pxZero[0] == 0 && pxZero[1] == 0 && pxZero[2] == 0 && pxZero[3] == 0,
			"H8-10 marking_mode=zero still rendered selected PS zero");

		DX12HuntResetSelection();
		DX12HuntApplyConfiguration(HUNTING_MODE_DISABLED, -1, false, false, 1.0f, DX12HuntMarkingMode::Skip);
		DX12HotPathState::Update();
	}

	// --- Part 2: Frame Analysis F8 parity (whitespace + deferred_ctx_*, hold notice, t120 IniParams skip, deduped dump_on_unmap) ---
	{
		std::wstring unknownOpts;
		const unsigned parsed = DX12AnalysisOptions::Parse(
			L"\tdump_tex\tdeferred_ctx_immediate\r\ndeferred_ctx_accurate\tshare_dupes  buf\t", &unknownOpts);
		H8Require(unknownOpts.empty(), "H8-10 Parse accepts tab/newline separators and deferred_ctx_immediate/accurate without warnings");
		H8Require((parsed & DX12AnalysisOptions::Srv) != 0 &&
			(parsed & DX12AnalysisOptions::DeferredCtxImmediate) != 0 &&
			(parsed & DX12AnalysisOptions::DeferredCtxAccurate) != 0 &&
			(parsed & DX12AnalysisOptions::ShareDeduped) != 0 &&
			(parsed & DX12AnalysisOptions::Binary) != 0,
			"H8-10 Parse set all expected FrameAnalysis option flags");

		// Hold mode end notice + deduped dump_on_unmap
		const auto faHoldDir = dir / L"fa_hold_dedupe";
		H8Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faHoldDir.c_str()), "H8-10 begin FA hold dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		DX12FrameAnalysisState::SetHoldMode(true);
		DX12FrameAnalysisState::SetAnalyseFrameHeld(true);
		const uint32_t unmapData[4] = { 10, 20, 30, 40 };
		H8Require(DX12FrameAnalysis::WriteImmediateUpdateBuffer(L"unmap", reinterpret_cast<const void *>(0x1000),
				unmapData, sizeof(unmapData), DX12AnalysisOptions::Binary | DX12AnalysisOptions::ShareDeduped),
			"H8-10 first deduped dump_on_unmap succeeded");
		H8Require(DX12FrameAnalysis::WriteImmediateUpdateBuffer(L"unmap", reinterpret_cast<const void *>(0x2000),
				unmapData, sizeof(unmapData), DX12AnalysisOptions::Binary | DX12AnalysisOptions::ShareDeduped),
			"H8-10 second identical deduped dump_on_unmap succeeded");
		// Frame 1 ends while held -> increments to frame 2, returns 0.
		H8Require(DX12FrameAnalysis::EndCapture() == 0 && DX12FrameAnalysisState::CurrentFrameNumber() == 2,
			"H8-10 hold mode advances frame 1 -> 2 while key held");
		DX12FrameAnalysisState::SetAnalyseFrameHeld(false);
		DX12OverlayStatusState::ClearNotices();
		const UINT64 endedSession = DX12FrameAnalysis::EndCapture();
		H8Require(endedSession != 0, "H8-10 hold mode ended when key released");
		const auto infoNotices = DX12OverlayStatusState::GetOverlayNoticeMessages(DX12OverlayNoticeSeverity::Info);
		const bool foundHoldNotice = std::any_of(infoNotices.begin(), infoNotices.end(), [](const std::wstring &s) {
			return s.find(L"Frame analysis hold mode ended after 2 complete frames") != std::wstring::npos;
		});
		H8Require(foundHoldNotice,
			"H8-10 hold mode end emitted 'Frame analysis hold mode ended after 2 complete frames' notice");
		DX12FrameAnalysis::End(endedSession);

		size_t dedupedCount = 0, unmapLinkCount = 0;
		for (const auto &entry : std::filesystem::directory_iterator(dir / L"FrameAnalysisDeduped", ec)) {
			if (entry.is_regular_file() && entry.path().extension() == L".buf")
				++dedupedCount;
		}
		for (const auto &entry : std::filesystem::directory_iterator(faHoldDir, ec)) {
			const auto fn = entry.path().filename().wstring();
			if (entry.is_regular_file() && fn.find(L"unmap-") != std::wstring::npos && fn.ends_with(L".buf"))
				++unmapLinkCount;
		}
		H8Require(dedupedCount == 1 && unmapLinkCount == 2,
			"H8-10 share_dupes deduplicated two identical unmap dumps into 1 FrameAnalysisDeduped/.buf + 2 root links");
	}

	// --- Part 3: MCP functional fixes (TEXTURE_DHASH static texture, indexed_range validation, stage=ps disambiguation,
	//             real mod-injected draw source=mod, TRACE_ARM shader= + TRACE_CHAIN lineage + ClearColor resource) ---
	{
		// Validation: indexed_range=1 rejected for non-ib / non-draw_indexed
		const std::string badIdxRange = DX12Mcp::DispatchForAudit(
			"LIVE_ARM\tdraw_indexed\tvb\t0\t0\t1\t5\tbefore\t0\t16\t0\t0\t0\t0\t1\t0");
		H8Require(badIdxRange.find("\"error\":") != std::string::npos,
			"H8-10 LIVE_ARM rejected indexed_range=1 on non-IB binding");

		// Root sig: param 0 = VS CBV b0, param 1 = PS CBV b0, param 2 = PS SRV table t0 (static tex) + t120 (IniParams test)
		D3D12_DESCRIPTOR_RANGE srvRanges[2]{};
		srvRanges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		srvRanges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 120, 0, 1 };
		D3D12_ROOT_PARAMETER rps[3]{};
		rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		rps[0].Descriptor = { 0, 0 };
		rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		rps[1].Descriptor = { 0, 0 };
		rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rps[2].DescriptorTable = { 2, srvRanges };
		rps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsd{ 3, rps, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H8CheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "H8-10 serialize mcp RS");
		ComPtr<ID3D12RootSignature> mcpRs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&mcpRs)), "H8-10 create mcp RS");

		auto vsMcp = CompileH8Shader(
			"cbuffer VsCb : register(b0) { float4 scale; };\n"
			"struct VSIn { float4 pos : POSITION; };\n"
			"float4 main(VSIn i) : SV_Position { return i.pos * (scale.x > 0 ? 1.0 : 1.0); }\n",
			"main", "vs_5_0");
		auto psMcp = CompileH8Shader(
			"cbuffer PsCb : register(b0) { float4 tint; };\n"
			"Texture2D<float4> tex0 : register(t0);\n"
			"Texture1D<float4> iniP : register(t120);\n"
			"float4 main() : SV_Target { return tex0.Load(int3(0,0,0)) + tint * 0.001 + iniP.Load(int2(0,0)) * 0.001; }\n",
			"main", "ps_5_0");
		D3D12_INPUT_ELEMENT_DESC ie{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = mcpRs.Get();
		pd.VS = { vsMcp->GetBufferPointer(), vsMcp->GetBufferSize() };
		pd.PS = { psMcp->GetBufferPointer(), psMcp->GetBufferSize() };
		pd.InputLayout = { &ie, 1 };
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> mcpPso;
		H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&mcpPso)), "H8-10 create mcp PSO");
		DX12PsoShaderInfo mcpInfo{};
		H8Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(mcpPso.Get()), &mcpInfo) && mcpInfo.hasPS,
			"H8-10 mcp PS hash");

		// Static default-heap 16x16 Texture2D uploaded & transitioned to PIXEL_SHADER_RESOURCE on CL #1 (BEFORE LIVE_ARM!)
		auto staticTex = CreateH8Texture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
		std::vector<uint8_t> texBytes(16 * 256, 0);
		for (UINT y = 0; y < 16; ++y) {
			for (UINT x = 0; x < 16; ++x) {
				uint8_t *px = texBytes.data() + y * 256 + x * 4;
				px[0] = static_cast<uint8_t>(x * 16);
				px[1] = static_cast<uint8_t>(y * 16);
				px[2] = static_cast<uint8_t>((x + y) * 8);
				px[3] = 255;
			}
		}
		auto texUp = createUploadBuf(texBytes.data(), texBytes.size());
		// 1D texture bound at t120 to verify F8 skips IniParams slot t120!
		D3D12_RESOURCE_DESC t120Desc{};
		t120Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		t120Desc.Width = 4;
		t120Desc.Height = 1;
		t120Desc.DepthOrArraySize = 1;
		t120Desc.MipLevels = 1;
		t120Desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		t120Desc.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> t120Tex;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &t120Desc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&t120Tex)), "H8-10 create t120 tex");

		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION dLoc{ staticTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION sLoc{ texUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		sLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, 256 };
		ctx.list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);
		D3D12_RESOURCE_BARRIER toPsr{};
		toPsr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toPsr.Transition = { staticTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &toPsr);
		ctx.ExecuteAndWait();

		D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "H8-10 SRV heap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const auto srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu1{ srvCpu0.ptr + srvInc };
		ctx.wrappedDevice->CreateShaderResourceView(staticTex.Get(), nullptr, srvCpu0);
		ctx.wrappedDevice->CreateShaderResourceView(t120Tex.Get(), nullptr, srvCpu1);

		const uint32_t vsCbVal[4] = { 0x11111111u, 1u, 2u, 3u };
		const uint32_t psCbVal[4] = { 0x22222222u, 4u, 5u, 6u };
		auto vsCb = createUploadBuf(vsCbVal, sizeof(vsCbVal));
		auto psCb = createUploadBuf(psCbVal, sizeof(psCbVal));

		const float verts[12] = { -1.f, -1.f, 0.f, 1.f, -1.f, 3.f, 0.f, 1.f, 3.f, -1.f, 0.f, 1.f };
		auto vbUp = createUploadBuf(verts, sizeof(verts));
		ComPtr<ID3D12Resource> vbDef;
		const auto vbDefBd = makeBufDesc(64, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &vbDefBd,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&vbDef)), "H8-10 create vbDef");
		const uint16_t indices[6] = { 0, 1, 2, 0, 1, 2 };
		auto ibBuf = createUploadBuf(indices, sizeof(indices));
		D3D12_VERTEX_BUFFER_VIEW vbv{ vbDef->GetGPUVirtualAddress(), sizeof(verts), 16 };
		D3D12_INDEX_BUFFER_VIEW ibv{ ibBuf->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT };

		auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "H8-10 mcp RTV heap");
		const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

		// Seed vbDef once before MCP tests
		ctx.Reset();
		ctx.list->CopyBufferRegion(vbDef.Get(), 0, vbUp.Get(), 0, sizeof(verts));
		ctx.ExecuteAndWait();

		auto runMcpDraw = [&](UINT idxCount) {
			ctx.Reset();
			const float clr[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			D3D12_VIEWPORT vp{ 0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f };
			D3D12_RECT sc{ 0, 0, 8, 8 };
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
			ctx.list->ClearRenderTargetView(rtvH, clr, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(mcpRs.Get());
			ctx.list->SetGraphicsRootConstantBufferView(0, vsCb->GetGPUVirtualAddress());
			ctx.list->SetGraphicsRootConstantBufferView(1, psCb->GetGPUVirtualAddress());
			ctx.list->SetGraphicsRootDescriptorTable(2, srvHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetPipelineState(mcpPso.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->DrawIndexedInstanced(idxCount, 1, 0, 0, 0);
			ctx.ExecuteAndWait();
			DX12ReadbackPublishReady();
		};

		// 3a. TEXTURE_DHASH on static default-heap texture uploaded on an earlier CL (NOT transitioned in this CL!)
		{
			const std::string arm = DX12Mcp::DispatchForAudit("TEXTURE_DHASH\tdraw_indexed\t0\t0\t1\t5\t0\t16");
			const size_t idPos = arm.find("\"capture_id\":");
			H8Require(idPos != std::string::npos, "H8-10 TEXTURE_DHASH armed");
			const UINT64 capId = std::strtoull(arm.c_str() + idPos + 13, nullptr, 10);
			runMcpDraw(3);
			const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
			H8Require(st.find("\"state\":\"ready\"") != std::string::npos &&
				st.find("\"dhash\":null") == std::string::npos &&
				st.find("source_state_unobserved") == std::string::npos,
				"H8-10 TEXTURE_DHASH on static default-heap texture succeeded without source_state_unobserved");
		}

		// 3b. LIVE_ARM stage=ps disambiguates VS b0 vs PS b0!
		{
			const std::string armPs = DX12Mcp::DispatchForAudit(
				"LIVE_ARM\tdraw_indexed\tcbv\t0\t0\t1\t5\tbefore\t0\t16\t0\t0\t0\t0\t0\t0\tstage=ps");
			const size_t idPos = armPs.find("\"capture_id\":");
			H8Require(idPos != std::string::npos, "H8-10 LIVE_ARM stage=ps armed");
			const UINT64 capId = std::strtoull(armPs.c_str() + idPos + 13, nullptr, 10);
			runMcpDraw(3);
			const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
			H8Require(st.find("\"state\":\"ready\"") != std::string::npos, "H8-10 LIVE_ARM stage=ps resolved PS b0 cleanly");
			const std::string bytes = DX12Mcp::DispatchForAudit("LIVE_BYTES\t" + std::to_string(capId) + "\t0\t0\t4");
			uint32_t capturedWord = 0;
			H8Require(bytes.size() == 5 && bytes[0] == 'B', "H8-10 LIVE_BYTES returned 4 bytes for PS b0");
			std::memcpy(&capturedWord, bytes.data() + 1, 4);
			H8Require(capturedWord == 0x22222222u, "H8-10 LIVE_ARM stage=ps captured exact PS b0 payload (0x22222222)");
		}

		// 3c. Real mod-injected draw (`drawindexed = 6, 0, 0` in [ShaderOverride*]) captured by LIVE_ARM source=mod!
		{
			const auto modDrawIni = dir / L"mod_draw_h810.ini";
			{
				std::ostringstream ini;
				ini << "[ShaderOverrideModDraw]\n"
					<< "hash = " << hex64(mcpInfo.ps) << "\n"
					<< "handling = skip\n"
					<< "drawindexed = 6, 0, 0\n";
				WriteH8TextFile(modDrawIni, ini.str());
			}
			LoadH8Ini(modDrawIni, "H8-10 load mod_draw_h810.ini");
			DX12HotPathState::Update();

			const std::string armMod = DX12Mcp::DispatchForAudit(
				"LIVE_ARM\tdraw_indexed\tdraw\t0\t0\t1\t5\tbefore\t0\t0\t0\t0\t0\t0\t0\t0\tsource=mod");
			const size_t idPos = armMod.find("\"capture_id\":");
			H8Require(idPos != std::string::npos, "H8-10 LIVE_ARM source=mod armed for real mod draw");
			const UINT64 capId = std::strtoull(armMod.c_str() + idPos + 13, nullptr, 10);
			runMcpDraw(3); // game draws 3, mod skips & injects drawindexed=6!
			const std::string st = DX12Mcp::DispatchForAudit("LIVE_STATUS\t" + std::to_string(capId));
			H8Require(st.find("\"state\":\"ready\"") != std::string::npos &&
				st.find("\"source\":\"mod\"") != std::string::npos &&
				st.find("\"count\":6,") != std::string::npos,
				"H8-10 LIVE_ARM source=mod captured real mod-injected drawindexed=6 without test replay scope");

			const auto emptyIni = dir / L"empty_h810.ini";
			WriteH8TextFile(emptyIni, "[Constants]\n");
			LoadH8Ini(emptyIni, "H8-10 reload empty ini");
			DX12HotPathState::Update();
		}

		// 3d. TRACE_ARM shader=<psHash> keeps TRACE_LIST strictly filtered AND TRACE_CHAIN recovers upstream CopyBuffer!
		//     Also verifies ClearColor records the real RT resource pointer!
		{
			const std::string psHex = hex64(mcpInfo.ps);
			const std::string arm = DX12Mcp::DispatchForAudit("TRACE_ARM\t2\t0\t0\tshader=" + psHex);
			const size_t tidPos = arm.find("\"trace_id\":");
			H8Require(tidPos != std::string::npos, "H8-10 TRACE_ARM shader=<ps> armed");
			const UINT64 tid = std::strtoull(arm.c_str() + tidPos + 11, nullptr, 10);

			ctx.Reset();
			ctx.list->CopyBufferRegion(vbDef.Get(), 0, vbUp.Get(), 0, sizeof(verts));
			D3D12_RESOURCE_BARRIER bVb{};
			bVb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			bVb.Transition = { vbDef.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
			ctx.list->ResourceBarrier(1, &bVb);
			const float clr[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			D3D12_VIEWPORT vp{ 0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f };
			D3D12_RECT sc{ 0, 0, 8, 8 };
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
			ctx.list->ClearRenderTargetView(rtvH, clr, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(mcpRs.Get());
			ctx.list->SetGraphicsRootConstantBufferView(0, vsCb->GetGPUVirtualAddress());
			ctx.list->SetGraphicsRootConstantBufferView(1, psCb->GetGPUVirtualAddress());
			ctx.list->SetGraphicsRootDescriptorTable(2, srvHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetPipelineState(mcpPso.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetIndexBuffer(&ibv);
			ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			ctx.ExecuteAndWait();
			DX12Mcp::DispatchForAudit("TRACE_CANCEL");

			const std::string list = DX12Mcp::DispatchForAudit("TRACE_LIST\t" + std::to_string(tid) + "\t0");
			H8Require(list.find("\"kind\":\"draw_indexed\"") != std::string::npos &&
				list.find("\"kind\":\"copy_buffer\"") == std::string::npos,
				"H8-10 TRACE_LIST remains strictly filtered to matching PS draw_indexed");
			// Find the submitted draw_indexed event ID
			unsigned drawEvId = 0;
			size_t scan = 0;
			while ((scan = list.find("{\"event\":", scan)) != std::string::npos) {
				const size_t next = list.find("{\"event\":", scan + 1);
				const std::string seg = list.substr(scan, next == std::string::npos ? std::string::npos : next - scan);
				if (seg.find("\"kind\":\"draw_indexed\"") != std::string::npos &&
					seg.find("\"submission\":0,") == std::string::npos) {
					drawEvId = static_cast<unsigned>(std::strtoul(seg.c_str() + 9, nullptr, 10));
				}
				scan += 9;
			}
			H8Require(drawEvId > 0, "H8-10 found submitted draw_indexed anchor event");
			const std::string chain = DX12Mcp::DispatchForAudit(
				"TRACE_CHAIN\t" + std::to_string(tid) + "\t" + std::to_string(drawEvId));
			H8Require(chain.find("\"kind\":\"copy_buffer\"") != std::string::npos &&
				chain.find("\"edges\":[") != std::string::npos &&
				chain.find("\"to\":" + std::to_string(drawEvId)) != std::string::npos,
				"H8-10 TRACE_CHAIN recovered filtered-out upstream CopyBuffer producer across TRACE_ARM shader=");

			// Also verify unfiltered TRACE_ARM records real non-null RT pointer on clear_color!
			const std::string armAll = DX12Mcp::DispatchForAudit("TRACE_ARM\t2\t0\t0");
			const size_t tidAllPos = armAll.find("\"trace_id\":");
			H8Require(tidAllPos != std::string::npos, "H8-10 unfiltered TRACE_ARM armed");
			const UINT64 tidAll = std::strtoull(armAll.c_str() + tidAllPos + 11, nullptr, 10);
			runMcpDraw(3);
			DX12Mcp::DispatchForAudit("TRACE_CANCEL");
			const std::string listAll = DX12Mcp::DispatchForAudit("TRACE_LIST\t" + std::to_string(tidAll) + "\t0");
			const std::string rtPtrJson = DX12Mcp::Pointer(DX12WrapperRuntimeUtils::UnwrapResource(rt.Get()));
			H8Require(listAll.find("\"kind\":\"clear_color\"") != std::string::npos &&
				listAll.find("\"resource\":" + rtPtrJson) != std::string::npos,
				"H8-10 ClearRenderTargetView recorded real RT resource pointer in MCP trace");
		}

		// 3e. F8 SRV dump skips IniParams t120 while dumping game t0!
		{
			const auto faSrvDir = dir / L"fa_t120_skip";
			const auto faIni = dir / L"fa_t120.ini";
			WriteH8TextFile(faIni,
				"[Hunting]\nhunting = 1\nanalyse_options = dump_tex dds\n");
			LoadH8Ini(faIni, "H8-10 load fa_t120.ini");
			DX12HotPathState::Update();
			H8Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faSrvDir.c_str()), "H8-10 begin FA t120 dir");
			DX12FrameAnalysis::RequestCapture();
			DX12FrameAnalysis::BeginCapture();
			DX12BindingTracker::BeginFrame();
			DX12CaptureLedger::BeginCapture(static_cast<UINT64>(DX12RuntimeState::GetPresentCount()));
			DX12CommandListRuntime::BumpTrackingGeneration();
			DX12HotPathState::Update();

			runMcpDraw(3);

			DX12BindingTracker::DrainPendingEvents("H810T120");
			const UINT64 faSess = DX12FrameAnalysis::EndCapture();
			H8Require(faSess != 0, "H8-10 end FA t120 capture");
			DX12CaptureLedger::EndCapture(DX12CaptureLedger::LastCaptureSessionId(), faSess);
			DX12DumpFrameAnalysis(faSess);
			DX12CaptureLedger::Clear();
			DX12FrameAnalysis::End(faSess);

			bool sawT0 = false, sawT120 = false;
			for (const auto &entry : std::filesystem::directory_iterator(faSrvDir, ec)) {
				const auto fn = Bunny::IniDocumentText::ToLower(entry.path().filename().wstring());
				if (fn.find(L"ps-t0") != std::wstring::npos || fn.find(L"all-t0") != std::wstring::npos)
					sawT0 = true;
				if (fn.find(L"-t120") != std::wstring::npos)
					sawT120 = true;
			}
			H8Require(sawT0 && !sawT120,
				"H8-10 F8 SRV dump dumped game t0 and skipped internal IniParams slot t120");
		}
	}

	DX12Mcp::StopTrace();
	DX12Mcp::LiveStop();
	ctx.DumpDebugMessages();
	H8Require(ctx.debugErrorCount == 0, "H8-10 WARP test had 0 D3D12 Debug Layer errors");

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "H8-10 reload empty ini");
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-h8-10-hunting-frame-analysis-mcp\n");
}

void TestPr33CbvSnapshotAndPreSkinSuppress(IDXGIFactory4 *, ID3D12Device *device)
{
	const auto dir = std::filesystem::temp_directory_path() / L"projectbunny_pr33_cbv_preskin_suppress";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H8GpuContext ctx(device);
	ctx.DumpDebugMessages();
	ctx.debugErrorCount = 0;

	const auto createBuffer = [&](D3D12_HEAP_TYPE heapType, UINT64 byteWidth,
		D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initState) -> ComPtr<ID3D12Resource> {
		D3D12_HEAP_PROPERTIES hp{};
		hp.Type = heapType;
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = byteWidth;
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		bd.Flags = flags;
		ComPtr<ID3D12Resource> buf;
		H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
			initState, nullptr, IID_PPV_ARGS(&buf)), "PR33 create buffer");
		return buf;
	};
	const auto fillUploadFloat4 = [&](ID3D12Resource *buf, float r, float g, float b, float a) {
		void *mapped = nullptr;
		const D3D12_RANGE noRead{ 0, 0 };
		H8CheckHr(buf->Map(0, &noRead, &mapped), "PR33 map upload cbv");
		std::memset(mapped, 0, 256);
		const float rgba[4] = { r, g, b, a };
		std::memcpy(mapped, rgba, sizeof(rgba));
		buf->Unmap(0, nullptr);
	};

	// --- Part 1: Cross-draw / same-CL persistent CBV snapshot lookup & review fixes ---
	{
		const auto vsBlob = CompileH8Shader(
			"float4 main(uint id : SV_VertexID) : SV_Position {\n"
			"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
			"  return float4(p[id], 0.5, 1.0);\n"
			"}\n", "main", "vs_5_0");
		const auto psCapBlob = CompileH8Shader(
			"cbuffer ColorCb : register(b0) { float4 color; };\n"
			"float4 main() : SV_Target0 { return color; }\n", "main", "ps_5_0");
		const auto psUseBlob = CompileH8Shader(
			"cbuffer ColorCb : register(b0) { float4 color; };\n"
			"float4 main() : SV_Target0 { return float4(color.rgb, 0.99); }\n", "main", "ps_5_0");
		const auto psNullBlob = CompileH8Shader(
			"cbuffer ColorCb : register(b0) { float4 color; };\n"
			"float4 main() : SV_Target0 { return float4(color.rgb, 0.98); }\n", "main", "ps_5_0");

		const uint64_t psCapHash = DX12ModHashShaderBytecode(psCapBlob->GetBufferPointer(), psCapBlob->GetBufferSize());
		const uint64_t psUseHash = DX12ModHashShaderBytecode(psUseBlob->GetBufferPointer(), psUseBlob->GetBufferSize());
		const uint64_t psNullHash = DX12ModHashShaderBytecode(psNullBlob->GetBufferPointer(), psNullBlob->GetBufferSize());
		H8Require(psCapHash != psUseHash && psUseHash != psNullHash && psCapHash != psNullHash,
			"PR33 distinct PS hashes");

		D3D12_DESCRIPTOR_RANGE cbvRange{};
		cbvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
		cbvRange.NumDescriptors = 1;
		cbvRange.BaseShaderRegister = 0;
		cbvRange.RegisterSpace = 0;
		cbvRange.OffsetInDescriptorsFromTableStart = 0;
		D3D12_ROOT_PARAMETER rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		rootParam.DescriptorTable = { 1, &cbvRange };
		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.NumParameters = 1;
		rsDesc.pParameters = &rootParam;
		ComPtr<ID3DBlob> rsBlob, rsErr;
		H8CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "PR33 ser gfx RS");
		ComPtr<ID3D12RootSignature> gfxRs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&gfxRs)), "PR33 create gfx RS");

		const auto createGfxPso = [&](ID3DBlob *ps) -> ComPtr<ID3D12PipelineState> {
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
			H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "PR33 create gfx PSO");
			return pso;
		};
		const auto psoCap = createGfxPso(psCapBlob.Get());
		const auto psoUse = createGfxPso(psUseBlob.Get());
		const auto psoNull = createGfxPso(psNullBlob.Get());

		const auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "PR33 rtvHeap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvH);

		// CBV buffers: slot 0 = Red, slot 1 = Blue, slot 2 = Green, slot 3 = Yellow
		const auto cbRed = createBuffer(D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
		const auto cbBlue = createBuffer(D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
		const auto cbGreen = createBuffer(D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
		const auto cbYellow = createBuffer(D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
		fillUploadFloat4(cbRed.Get(), 1.0f, 0.0f, 0.0f, 1.0f);
		fillUploadFloat4(cbBlue.Get(), 0.0f, 0.0f, 1.0f, 1.0f);
		fillUploadFloat4(cbGreen.Get(), 0.0f, 1.0f, 0.0f, 1.0f);
		fillUploadFloat4(cbYellow.Get(), 1.0f, 1.0f, 0.0f, 1.0f);

		D3D12_DESCRIPTOR_HEAP_DESC cbvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> cbvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&cbvHd, IID_PPV_ARGS(&cbvHeap)), "PR33 cbvHeap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = cbvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = cbvHeap->GetGPUDescriptorHandleForHeapStart();
		ID3D12Resource *const cbs[4] = { cbRed.Get(), cbBlue.Get(), cbGreen.Get(), cbYellow.Get() };
		for (UINT i = 0; i < 4; ++i) {
			D3D12_CONSTANT_BUFFER_VIEW_DESC vd{ cbs[i]->GetGPUVirtualAddress(), 256 };
			ctx.wrappedDevice->CreateConstantBufferView(&vd, { cpu0.ptr + SIZE_T(i) * inc });
		}

		// Write static white CBV binary for null-mask test
		{
			std::array<float, 64> whiteData{};
			whiteData[0] = 1.0f;
			whiteData[1] = 1.0f;
			whiteData[2] = 1.0f;
			whiteData[3] = 1.0f;
			std::ofstream wf(dir / L"static_white_cb.bin", std::ios::binary | std::ios::trunc);
			wf.write(reinterpret_cast<const char *>(whiteData.data()), sizeof(whiteData));
		}

		char iniBuf[2048]{};
		std::snprintf(iniBuf, sizeof(iniBuf),
			"[Constants]\n"
			"global $cap_target = 0\n"
			"global $use_mode = 0\n"
			"[ResourceCapturedCb]\n"
			"[ResourceUnsubmittedCb]\n"
			"[ResourceCbAlias]\n"
			"[ResourceNullAlias]\n"
			"[ResourceStaticWhiteCb]\n"
			"type = Buffer\n"
			"stride = 16\n"
			"filename = static_white_cb.bin\n"
			"[ShaderOverrideCapture]\n"
			"hash = %016llx\n"
			"if $cap_target == 0\n"
			"  ResourceCapturedCb = copy ps-cb0\n"
			"  ResourceCbAlias = ref ResourceCapturedCb\n"
			"elif $cap_target == 1\n"
			"  ResourceUnsubmittedCb = copy ps-cb0\n"
			"endif\n"
			"[ShaderOverrideUse]\n"
			"hash = %016llx\n"
			"if $use_mode == 0\n"
			"  ps-cb0 = ResourceCapturedCb\n"
			"elif $use_mode == 1\n"
			"  ps-cb0 = ResourceCbAlias\n"
			"elif $use_mode == 2\n"
			"  ps-cb0 = unless_null ResourceUnsubmittedCb\n"
			"endif\n"
			"[ShaderOverrideNullMask]\n"
			"hash = %016llx\n"
			"if $use_mode == 0\n"
			"  ResourceStaticWhiteCb = copy ps-cb7\n"
			"  ps-cb0 = unless_null ResourceStaticWhiteCb\n"
			"elif $use_mode == 1\n"
			"  ResourceNullAlias = null\n"
			"  ps-cb0 = unless_null ResourceNullAlias\n"
			"endif\n",
			static_cast<unsigned long long>(psCapHash),
			static_cast<unsigned long long>(psUseHash),
			static_cast<unsigned long long>(psNullHash));
		const auto iniPath = dir / L"pr33_cbv.ini";
		WriteH8TextFile(iniPath, iniBuf);
		LoadH8Ini(iniPath, "PR33 load CBV snapshot ini");

		const auto setupDraw = [&](ID3D12GraphicsCommandList *cl) {
			const D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			cl->RSSetViewports(1, &vp);
			cl->RSSetScissorRects(1, &sc);
			cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
			cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			cl->SetGraphicsRootSignature(gfxRs.Get());
			ID3D12DescriptorHeap *heaps[1] = { cbvHeap.Get() };
			cl->SetDescriptorHeaps(1, heaps);
		};
		const auto readRtPixel = [&]() -> std::array<uint8_t, 4> {
			auto rb = createBuffer(D3D12_HEAP_TYPE_READBACK, 2048, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
			ctx.Reset();
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { rt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b);
			D3D12_TEXTURE_COPY_LOCATION src{ rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
			dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
			ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &b);
			ctx.ExecuteAndWait();
			std::array<uint8_t, 4> px{};
			void *p = nullptr;
			const D3D12_RANGE rng{ 0, 256 };
			H8CheckHr(rb->Map(0, &rng, &p), "PR33 map rb");
			std::memcpy(px.data(), p, 4);
			const D3D12_RANGE empty{ 0, 0 };
			rb->Unmap(0, &empty);
			return px;
		};

		// 1A: Same-CL unsubmitted capture (Red) -> Draw 2 binds Blue, overrides with ResourceCapturedCb => Red
		MigotoCommandVmUtils::SetGlobal(L"$cap_target", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$use_mode", 0.0);
		ctx.Reset();
		setupDraw(ctx.list.Get());
		ctx.list->SetPipelineState(psoCap.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(0) * inc }); // Red
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoUse.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(1) * inc }); // Blue (overridden -> Red)
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		auto px = readRtPixel();
		H8Require(px[0] == 255 && px[1] == 0 && px[2] == 0,
			"PR33-1A same-CL unsubmitted CBV snapshot resolves to captured Red");

		// 1B: Submitted cross-CL CBV snapshot via alias (ResourceCbAlias -> ResourceCapturedCb) without re-capturing
		MigotoCommandVmUtils::SetGlobal(L"$use_mode", 1.0);
		ctx.Reset();
		setupDraw(ctx.list.Get());
		ctx.list->SetPipelineState(psoUse.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(1) * inc }); // Blue (overridden -> Red via alias)
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		px = readRtPixel();
		H8Require(px[0] == 255 && px[1] == 0 && px[2] == 0,
			"PR33-1B submitted cross-CL CBV snapshot resolves through gResourceAliases");

		// 1C: Pooled persistent copy buffer reuse on new CL (captures Green) -> 0 Debug Layer errors!
		MigotoCommandVmUtils::SetGlobal(L"$cap_target", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$use_mode", 0.0);
		ctx.Reset();
		setupDraw(ctx.list.Get());
		ctx.list->SetPipelineState(psoCap.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(2) * inc }); // Green
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoUse.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(1) * inc }); // Blue -> Green
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		px = readRtPixel();
		H8Require(px[0] == 0 && px[1] == 255 && px[2] == 0,
			"PR33-1C pooled persistent copy reuse on fresh CL captures Green with valid barriers");

		// 1D: Unsubmitted CL reset drops pending persistent copy snapshot (must not resurrect discarded Yellow)
		MigotoCommandVmUtils::SetGlobal(L"$cap_target", 1.0);
		ctx.Reset();
		setupDraw(ctx.list.Get());
		ctx.list->SetPipelineState(psoCap.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(3) * inc }); // Yellow (discarded!)
		ctx.list->DrawInstanced(3, 1, 0, 0);
		H8CheckHr(ctx.list->Close(), "PR33 close unsubmitted CL");
		// Reset WITHOUT submitting!
		ctx.Reset();
		MigotoCommandVmUtils::SetGlobal(L"$use_mode", 2.0);
		setupDraw(ctx.list.Get());
		ctx.list->SetPipelineState(psoUse.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(1) * inc }); // Blue must be preserved by unless_null
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		px = readRtPixel();
		H8Require(px[0] == 0 && px[1] == 0 && px[2] == 255,
			"PR33-1D Reset without ExecuteCommandLists drops unsubmitted persistent copy snapshot");

		// 1E: Null-snapshot tombstone masks static loaded CBV + alias-to-null respects unless_null
		MigotoCommandVmUtils::SetGlobal(L"$use_mode", 0.0);
		ctx.Reset();
		setupDraw(ctx.list.Get());
		ctx.list->SetPipelineState(psoNull.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(1) * inc }); // Blue preserved despite static white resource
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		px = readRtPixel();
		H8Require(px[0] == 0 && px[1] == 0 && px[2] == 255,
			"PR33-1E null snapshot tombstone masks resident static CBV under unless_null");

		MigotoCommandVmUtils::SetGlobal(L"$use_mode", 1.0);
		ctx.Reset();
		setupDraw(ctx.list.Get());
		ctx.list->SetPipelineState(psoNull.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, { gpu0.ptr + SIZE_T(1) * inc }); // Blue preserved for null alias under unless_null
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();
		px = readRtPixel();
		H8Require(px[0] == 0 && px[1] == 0 && px[2] == 255,
			"PR33-1F alias-to-null preserves existing CBV under unless_null");
	}

	// --- Part 2: PreSkin skipped-dispatch resize redirect suppression & reactivation ---
	{
		const uint64_t prevGateReq = DX12StageGates::requested.load(std::memory_order_relaxed);
		const uint64_t prevGateEff = DX12StageGates::effective.load(std::memory_order_relaxed);
		{
			Bunny::IniDocument gateIni;
			const auto gateIniPath = dir / L"pr33_gates.ini";
			WriteH8TextFile(gateIniPath, "[DX12Gates]\ndescriptor_native_palette_views = 1\n");
			H8Require(gateIni.LoadFromFile(gateIniPath.c_str()), "PR33 load gate ini");
			DX12StageGates::Configure(gateIni, false, false);
		}

		const auto paletteBuf = createBuffer(D3D12_HEAP_TYPE_UPLOAD, 48, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
		const auto vanillaOutBuf = createBuffer(D3D12_HEAP_TYPE_DEFAULT, 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		{
			void *mapped = nullptr;
			const D3D12_RANGE noRead{ 0, 0 };
			H8CheckHr(paletteBuf->Map(0, &noRead, &mapped), "PR33 map palette");
			const std::array<UINT, 12> palData{ 1, 2, 3, 4, 41, 42, 43, 44, 9, 10, 11, 12 };
			std::memcpy(mapped, palData.data(), sizeof(palData));
			paletteBuf->Unmap(0, nullptr);
		}

		D3D12_DESCRIPTOR_HEAP_DESC csHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> csHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&csHd, IID_PPV_ARGS(&csHeap)), "PR33 csHeap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = csHeap->GetCPUDescriptorHandleForHeapStart();

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.Buffer.FirstElement = 1;
		srvDesc.Buffer.NumElements = 1;
		srvDesc.Buffer.StructureByteStride = 16;
		ctx.wrappedDevice->CreateShaderResourceView(paletteBuf.Get(), &srvDesc, cpu0);

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.Buffer.FirstElement = 0;
		uavDesc.Buffer.NumElements = 1;
		uavDesc.Buffer.StructureByteStride = 16;
		ctx.wrappedDevice->CreateUnorderedAccessView(vanillaOutBuf.Get(), nullptr, &uavDesc, { cpu0.ptr + inc });

		DX12DescriptorSummary palView{};
		H8Require(DX12FindNativePaletteView(cpu0.ptr, &palView) && palView.structureByteStride == 16,
			"PR33 resolve native palette SRV descriptor");
		const uint32_t paletteHash = DX12HashDescriptorBufferView(&palView, 0, palView.viewSize);

		const auto csBlob = CompileH8Shader(
			"StructuredBuffer<uint4> palette : register(t0);\n"
			"RWStructuredBuffer<uint4> dst : register(u0);\n"
			"[numthreads(1,1,1)]\n"
			"void main() { dst[0] = palette[0]; dst[1] = palette[0] + uint4(1,1,1,1); }\n",
			"main", "cs_5_0");
		const auto csPath = dir / L"pr33_preskin.cso";
		{
			std::ofstream f(csPath, std::ios::binary | std::ios::trunc);
			f.write(static_cast<const char *>(csBlob->GetBufferPointer()), csBlob->GetBufferSize());
		}

		constexpr uint64_t kPreSkinCsHash = 0x1122334455667788ull;
		char preSkinIni[2048]{};
		std::snprintf(preSkinIni, sizeof(preSkinIni),
			"[Constants]\n"
			"global $skin_active = 1\n"
			"[ShaderOverridePreSkin]\n"
			"hash = %016llx\n"
			"checktextureoverride = cs-t0\n"
			"[TextureOverridePreSkin]\n"
			"hash = 12345678\n"
			"cs_hash = %016llx\n"
			"match_cs_t0_hash = %08x\n"
			"cs_palette_srv_slot = 0\n"
			"cs_preskin_palette_resource = ResourcePreSkinPal\n"
			"cs_preskin_command_list = CommandListPreSkin\n"
			"cs_preskin_output_resource = ResourcePreSkinOut\n"
			"handling = skip\n"
			"[ResourcePreSkinPal]\n"
			"[ResourcePreSkinOut]\n"
			"type = RWStructuredBuffer\n"
			"stride = 16\n"
			"array = 2\n"
			"compute_scope = command_list\n"
			"compute_full_write = 1\n"
			"[CommandListPreSkin]\n"
			"if $skin_active == 1\n"
			"  run = CustomShaderPreSkin\n"
			"endif\n"
			"[CustomShaderPreSkin]\n"
			"cs = pr33_preskin.cso\n"
			"cs-t0 = ResourcePreSkinPal\n"
			"cs-u0 = ResourcePreSkinOut\n"
			"dispatch = 1, 1, 1\n",
			static_cast<unsigned long long>(kPreSkinCsHash),
			static_cast<unsigned long long>(kPreSkinCsHash),
			paletteHash);
		const auto preSkinIniPath = dir / L"pr33_preskin.ini";
		WriteH8TextFile(preSkinIniPath, preSkinIni);
		LoadH8Ini(preSkinIniPath, "PR33 load PreSkin suppress ini");

		const D3D12_DESCRIPTOR_RANGE csRanges[2] = {
			{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 },
			{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 }
		};
		D3D12_ROOT_PARAMETER csParam{};
		csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		csParam.DescriptorTable = { 2, csRanges };
		D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> csRsBlob, csRsErr;
		H8CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &csRsErr), "PR33 ser CS RS");
		ComPtr<ID3D12RootSignature> csRs;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
			IID_PPV_ARGS(&csRs)), "PR33 create CS RS");
		D3D12_COMPUTE_PIPELINE_STATE_DESC csPd{};
		csPd.pRootSignature = csRs.Get();
		csPd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
		ComPtr<ID3D12PipelineState> csPso;
		H8CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPd, IID_PPV_ARGS(&csPso)), "PR33 create CS PSO");

		ComPtr<ID3D12CommandAllocator> preSkinAlloc;
		ComPtr<ID3D12GraphicsCommandList> preSkinList;
		H8CheckHr(ctx.wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&preSkinAlloc)), "PR33 preSkin alloc");
		H8CheckHr(ctx.wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, preSkinAlloc.Get(), nullptr, IID_PPV_ARGS(&preSkinList)), "PR33 preSkin list");
		H8CheckHr(preSkinList->Close(), "PR33 close initial preSkin list");

		const UINT64 origVa = vanillaOutBuf->GetGPUVirtualAddress();
		const D3D12_VERTEX_BUFFER_VIEW origVbv{ origVa, 16, 16 };
		const bool hasVbv = true;
		auto *nativeOutBuf = DX12WrapperRuntimeUtils::UnwrapResource(vanillaOutBuf.Get());

		const auto resetPreSkinList = [&]() {
			H8CheckHr(preSkinAlloc->Reset(), "PR33 reset preSkin alloc");
			H8CheckHr(preSkinList->Reset(preSkinAlloc.Get(), nullptr), "PR33 reset preSkin list");
			preSkinList->SetComputeRootSignature(csRs.Get());
			ID3D12DescriptorHeap *heaps[1] = { csHeap.Get() };
			preSkinList->SetDescriptorHeaps(1, heaps);
			preSkinList->SetComputeRootDescriptorTable(0, csHeap->GetGPUDescriptorHandleForHeapStart());
			preSkinList->SetPipelineState(csPso.Get());
		};
		const auto executePreSkinList = [&]() {
			H8CheckHr(preSkinList->Close(), "PR33 close preSkin list");
			ID3D12CommandList *lists[1] = { preSkinList.Get() };
			ctx.queue->ExecuteCommandLists(1, lists);
			ctx.WaitIdle();
		};

		// 2A: Modded skin active -> resized output redirect active
		MigotoCommandVmUtils::SetGlobal(L"$skin_active", 1.0);
		resetPreSkinList();
		auto *nativeCl = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(preSkinList.Get()));
		bool skipNative = false;
		H8Require(DX12ModTryCapturePaletteOnly(nativeCl, kPreSkinCsHash, { 1, 1, 1 }, &skipNative) && skipNative,
			"PR33-2A modded PreSkin runs and requests handling=skip");
		DX12PreSkinOutputResizeBinding binding;
		H8Require(DX12ModResolvePreSkinOutputResizeByGpuVa(nativeCl, origVa, &binding) && binding.resizedByteWidth == 32,
			"PR33-2A IA resolves resized PreSkin buffer");
		H8Require(DX12ModMayNeedPreSkinOutputResizeRedirect(&origVbv, &hasVbv, 1),
			"PR33-2A fast redirect gate reports active resize");
		H8Require(DX12ModMayNeedPreSkinIaRedirectForViews(&origVbv, 1),
			"PR33-2A IA VA-range snapshot reports active resize");
		ID3D12Resource *const firstResizedPtr = binding.resizedResource;
		binding.Clear();

		// 2B: Same-frame skin switch ($skin_active = 0) -> immediately suppresses resize redirect!
		MigotoCommandVmUtils::SetGlobal(L"$skin_active", 0.0);
		const UINT64 genBeforeSuppress = DX12ModGetPreSkinOutputResizeGeneration();
		H8Require(DX12ModTryCapturePaletteOnly(nativeCl, kPreSkinCsHash, { 1, 1, 1 }, &skipNative) && !skipNative,
			"PR33-2B skipped PreSkin does not skip vanilla dispatch");
		H8Require(DX12ModGetPreSkinOutputResizeGeneration() != genBeforeSuppress,
			"PR33-2B suppression bumps output resize generation");
		H8Require(!DX12ModResolvePreSkinOutputResizeByGpuVa(nativeCl, origVa, &binding),
			"PR33-2B IA no longer resolves stale resized buffer on same CL");
		H8Require(!DX12ModMayNeedPreSkinOutputResizeRedirect(&origVbv, &hasVbv, 1),
			"PR33-2B fast redirect gate drops suppressed cache range");
		H8Require(!DX12ModMayNeedPreSkinIaRedirectForViews(&origVbv, 1),
			"PR33-2B IA VA-range snapshot drops suppressed cache range");

		// 2C: Preload guard (Bug 5): Acquire(..., allowReactivateSuppressed=false) & Preload must NOT reactivate suppressed entry!
		{
			ID3D12Resource *rUav = nullptr;
			ID3D12Resource *rVert = nullptr;
			ID3D12DescriptorHeap *rHeap = nullptr;
			D3D12_CPU_DESCRIPTOR_HANDLE rCpu{};
			H8Require(!AcquirePreSkinOutputResizeCacheEntry(
				device, nullptr, nativeOutBuf, 32, 16, 2, 0,
				&rUav, &rVert, &rHeap, &rCpu, nullptr, nullptr, false),
				"PR33-2C preload acquire must not reactivate suppressed cache entry");
			PreloadPreSkinOutputResizeCache(device);
			H8Require(!DX12ModResolvePreSkinOutputResizeByGpuVa(nativeCl, origVa, &binding),
				"PR33-2C PreloadPreSkinOutputResizeCache keeps suppressed entry suppressed");
		}

		// 2D: Reactivate modded skin ($skin_active = 1) -> reuses cached resized entry & bumps generation!
		MigotoCommandVmUtils::SetGlobal(L"$skin_active", 1.0);
		const UINT64 genBeforeReactivate = DX12ModGetPreSkinOutputResizeGeneration();
		H8Require(DX12ModTryCapturePaletteOnly(nativeCl, kPreSkinCsHash, { 1, 1, 1 }, &skipNative) && skipNative,
			"PR33-2D re-enabling skin runs modded PreSkin again");
		H8Require(DX12ModGetPreSkinOutputResizeGeneration() != genBeforeReactivate,
			"PR33-2D reactivation bumps output resize generation");
		H8Require(DX12ModResolvePreSkinOutputResizeByGpuVa(nativeCl, origVa, &binding) &&
			binding.resizedByteWidth == 32 && binding.resizedResource == firstResizedPtr,
			"PR33-2D reactivation transparently reuses cached resized vertex buffer");
		binding.Clear();
		executePreSkinList();

		// 2E: Cross-frame switch across Present (per-frame map cleared, cache + baseline persist) -> skipped dispatch suppresses cache + baseline!
		DX12RuntimeState::presentCount.fetch_add(1, std::memory_order_relaxed);
		DX12ModClearPreSkinOutputResizeMap();
		H8Require(DX12ModResolvePreSkinOutputResizeByGpuVa(nativeCl, origVa, &binding) && binding.resizedByteWidth == 32,
			"PR33-2E before skipped dispatch on next frame, persistent cache still resolves");
		binding.Clear();

		MigotoCommandVmUtils::SetGlobal(L"$skin_active", 0.0);
		resetPreSkinList();
		H8Require(DX12ModTryCapturePaletteOnly(nativeCl, kPreSkinCsHash, { 1, 1, 1 }, &skipNative) && !skipNative,
			"PR33-2E next-frame skipped PreSkin runs vanilla");
		H8Require(!DX12ModResolvePreSkinOutputResizeByGpuVa(nativeCl, origVa, &binding),
			"PR33-2E next-frame suppression drops persistent cache redirect");
		H8Require(!DX12ModMayNeedPreSkinOutputResizeRedirect(&origVbv, &hasVbv, 1),
			"PR33-2E next-frame fast redirect gate reports false");
		H8Require(!DX12ModMayNeedPreSkinIaRedirectForViews(&origVbv, 1),
			"PR33-2E next-frame IA VA-range snapshot reports false");
		executePreSkinList();
		DX12StageGates::requested.store(prevGateReq, std::memory_order_relaxed);
		DX12StageGates::effective.store(prevGateEff, std::memory_order_relaxed);
	}

	ctx.DumpDebugMessages();
	H8Require(ctx.debugErrorCount == 0, "PR33 WARP regression test had 0 D3D12 Debug Layer errors");

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "PR33 reload empty ini");
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-pr33-cbv-snapshot-and-preskin-suppress\n");
}

void WriteH8SinglePixelDds(const std::filesystem::path &texturePath, uint32_t pixel)
{
	const uint32_t magic = DX12ResourceDumpDdsUtils::DDS_MAGIC;
	DX12ResourceDumpDdsHeader header{};
	header.size = sizeof(header);
	header.flags = 0x100f;
	header.width = header.height = header.mipMapCount = 1;
	header.pitchOrLinearSize = 4;
	header.caps = 0x1000;
	header.ddspf = {sizeof(DX12ResourceDumpDdsPixelFormat), 0x41, 0, 32, 0xff, 0xff00, 0xff0000, 0xff000000};
	std::ofstream image(texturePath, std::ios::binary | std::ios::trunc);
	image.write(reinterpret_cast<const char *>(&magic), sizeof(magic));
	image.write(reinterpret_cast<const char *>(&header), sizeof(header));
	image.write(reinterpret_cast<const char *>(&pixel), sizeof(pixel));
	H8Require(image.good(), "PR34 write test DDS");
}

void TestPr34IndepCacheParserAndAuditFixes(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	H8GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"pb_pr34_audit_" + std::to_wstring(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. Bare `null` expression parser (Runtime allowed, non-Runtime/dynamic rejected) +
	//    NamespacedVariableTls empty-namespace guard + non-ASCII LocalNameBloomMask.
	{
		MigotoCommandVmUtils::State vm;
		vm.targetTextureFilter = [](void *, std::wstring_view targetName, std::wstring_view, bool candidateOnly) -> float {
			if (MigotoCommandVmUtils::EqualsAsciiI(targetName, L"od"))
				return candidateOnly ? 1.0f : 0.0f; // bound (+0.0f)
			return candidateOnly ? 0.0f : -0.0f; // unbound (-0.0f)
		};
		vm.textureFilter = [](void *, MigotoCommandVmUtils::SrvStage, unsigned slot, bool candidateOnly) -> float {
			if (slot == 0)
				return candidateOnly ? 1.0f : 0.0f; // bound (+0.0f)
			return candidateOnly ? 0.0f : -0.0f; // unbound (-0.0f)
		};
		auto rtCtx = vm.Context();
		{
			const std::wstring expr = L"oD !== null";
			MigotoCommandVmUtils::ExpressionParser p(expr, rtCtx, MigotoCommandVmUtils::ExpressionParser::Mode::Validated);
			const float v = p.Parse();
			H8Require(p.ok && v == 1.0f, "PR34-1 bound oD !== null validates and evaluates true");
		}
		{
			const std::wstring expr = L"o0 === null";
			MigotoCommandVmUtils::ExpressionParser p(expr, rtCtx, MigotoCommandVmUtils::ExpressionParser::Mode::Validated);
			const float v = p.Parse();
			H8Require(p.ok && v == 1.0f, "PR34-1 unbound o0 === null validates and evaluates true");
		}
		{
			const std::wstring expr = L"ps-t0 !== null && ps-t1 === null";
			MigotoCommandVmUtils::ExpressionParser p(expr, rtCtx, MigotoCommandVmUtils::ExpressionParser::Mode::Validated);
			const float v = p.Parse();
			H8Require(p.ok && v == 1.0f, "PR34-1 ps-t0 !== null && ps-t1 === null evaluates true");
		}
		{
			auto fileCtx = rtCtx;
			fileCtx.iniEvaluation = MigotoCommandVmUtils::IniEvaluation::FileCondition;
			const std::wstring expr = L"null";
			MigotoCommandVmUtils::ExpressionParser p(expr, fileCtx, MigotoCommandVmUtils::ExpressionParser::Mode::Validate);
			p.Parse();
			H8Require(!p.ok, "PR34-1 bare null rejected in non-runtime FileCondition mode");
		}
		{
			const std::wstring expr = L"null[0]";
			MigotoCommandVmUtils::ExpressionParser p(expr, rtCtx, MigotoCommandVmUtils::ExpressionParser::Mode::Validate);
			p.Parse();
			H8Require(!p.ok, "PR34-1 dynamic null[0] rejected");
		}
		H8Require(MigotoCommandVmUtils::NamespacedVariableTls(L"$Foo", L"") == L"$foo",
			"PR34-1 NamespacedVariableTls handles empty namespace without stripping $");
		H8Require(MigotoCommandVmUtils::NamespacedVariableTls(L"$Foo", L"NsA") == L"$\\nsa\\foo",
			"PR34-1 NamespacedVariableTls qualifies non-empty namespace");
		H8Require(MigotoCommandVmUtils::LocalNameBloomMask(L"$\\ns\\Foo_Val") ==
			MigotoCommandVmUtils::LocalNameBloomMask(L"$foo_val"),
			"PR34-1 LocalNameBloomMask folds ASCII case and strips namespace identically");
		H8Require(MigotoCommandVmUtils::LocalNameBloomMask(L"$\\ns\\\u00C9_val") ==
			MigotoCommandVmUtils::LocalNameBloomMask(MigotoCommandVmUtils::ToLowerFast(L"$\u00C9_val")),
			"PR34-1 LocalNameBloomMask matches ToLowerFast for non-ASCII identifiers");
		vm.PushLocalScope();
		std::unordered_map<std::wstring, double> seed;
		seed[L"$\u00E9_val"] = 42.0;
		vm.SeedTopLocalScope(seed);
		double *foundLocal = MigotoCommandVmUtils::FindLocal(vm.Context(), L"$\u00E9_val");
		H8Require(foundLocal && *foundLocal == 42.0, "PR34-1 LocalScopeBloom finds seeded non-ASCII local");
		vm.ClearLocalScopes();
	}

	// 2. DX12ResourceAliasStore::ScopedObserver transitive chain observation + cycle overflow.
	{
		Bunny::DX12ResourceAliasStore store;
		store.Add(L"ResourceChainB", L"ResourceLeaf1");
		{
			Bunny::DX12ResourceAliasStore::ScopedObserver obs(true);
			store.Add(L"ResourceChainA", L"ResourceChainB");
			const std::wstring resolved = store.Resolve(L"ResourceChainA");
			H8Require(resolved == L"ResourceLeaf1", "PR34-2 transitive chain resolves to ResourceLeaf1");
			H8Require(!obs.observer.overflow, "PR34-2 transitive chain does not overflow");
			const bool recordedExternalHop = std::any_of(obs.observer.reads.begin(), obs.observer.reads.end(),
				[](const auto &r) { return r.query == L"ResourceChainB" && r.result == L"ResourceLeaf1"; });
			H8Require(recordedExternalHop,
				"PR34-2 ScopedObserver records external hop ResourceChainB -> ResourceLeaf1 through self-written ResourceChainA");
		}
		{
			store.Clear();
			store.Add(L"ResourceCyc1", L"ResourceCyc2");
			store.Add(L"ResourceCyc2", L"ResourceCyc1");
			Bunny::DX12ResourceAliasStore::ScopedObserver obs(true);
			(void)store.Resolve(L"ResourceCyc1");
			H8Require(obs.observer.overflow, "PR34-2 ScopedObserver marks overflow on cyclic alias chain");
		}
	}

	// 3. IndependentDrawCache WARP end-to-end: self-read-then-write alias invalidation,
	//    `=== null` vs `== null` & precedence traps, float32 `===`/`!==` compare,
	//    `$var = time` + `$dst = $src` copy replay + 8-way variants + DrawLocalSavedCallerSrv +
	//    RunRegisteredCustomShaderElement post locals & zero-draw cache block + PrepareDeferredPresetDraw IniParams!
	{
		const D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 };
		D3D12_ROOT_PARAMETER rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParam.DescriptorTable = { 1, &srvRange };
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{ 1, &rootParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> sigBlob, sigErr;
		H8CheckHr(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &sigErr), "PR34 ser RS");
		ComPtr<ID3D12RootSignature> rootSig;
		H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
			IID_PPV_ARGS(&rootSig)), "PR34 create RS");

		constexpr char vsSrc[] = "float4 main(uint id:SV_VertexID):SV_Position{return float4(0,0,0,1);}";
		constexpr char psSrc[] = "Texture2D<float4> t0:register(t0); float4 main():SV_Target{return t0.Load(int3(0,0,0));}";
		auto vs = CompileH8Shader(vsSrc, "main", "vs_5_0");
		auto ps = CompileH8Shader(psSrc, "main", "ps_5_0");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &psoDesc);
		psoDesc.pRootSignature = rootSig.Get();
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
		psoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		ComPtr<ID3D12PipelineState> pso;
		H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "PR34 create PSO");

		const uint64_t prevGateReq = DX12StageGates::requested.load(std::memory_order_relaxed);
		const uint64_t prevGateEff = DX12StageGates::effective.load(std::memory_order_relaxed);
		{
			Bunny::IniDocument defaultGates;
			DX12StageGates::Configure(defaultGates, false);
		}

		const auto makeIb = [&](uint16_t a, uint16_t b, uint16_t c, size_t extraWords, ComPtr<ID3D12Resource> &bufOut, D3D12_INDEX_BUFFER_VIEW &viewOut) -> uint32_t {
			std::vector<uint16_t> data{ a, b, c, a, b, c };
			data.resize(6 + extraWords, static_cast<uint16_t>(a + 10));
			const size_t byteSize = data.size() * sizeof(uint16_t);
			D3D12_HEAP_PROPERTIES hp{};
			hp.Type = D3D12_HEAP_TYPE_UPLOAD;
			D3D12_RESOURCE_DESC rd{};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			rd.Width = byteSize;
			rd.Height = 1;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.SampleDesc.Count = 1;
			rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&bufOut)), "PR34 create IB");
			void *mapped = nullptr;
			const D3D12_RANGE noRead{};
			H8CheckHr(bufOut->Map(0, &noRead, &mapped), "PR34 map IB");
			std::memcpy(mapped, data.data(), byteSize);
			bufOut->Unmap(0, nullptr);
			viewOut = { bufOut->GetGPUVirtualAddress(), static_cast<UINT>(byteSize), DXGI_FORMAT_R16_UINT };
			return DX12HashIaBufferContentView(viewOut.BufferLocation, viewOut.SizeInBytes, 0, viewOut.Format, 0);
		};

		ComPtr<ID3D12Resource> ibAliasBuf, ibEqTrapBuf, ibCopyBuf, ibSaveBuf, ibCustomElBuf, ibGlowClearBuf;
		D3D12_INDEX_BUFFER_VIEW ibAliasView{}, ibEqTrapView{}, ibCopyView{}, ibSaveView{}, ibCustomElView{}, ibGlowClearView{};
		const uint32_t hAlias = makeIb(0, 1, 2, 0, ibAliasBuf, ibAliasView);
		const uint32_t hEqTrap = makeIb(1, 2, 3, 2, ibEqTrapBuf, ibEqTrapView);
		const uint32_t hCopy = makeIb(2, 3, 4, 4, ibCopyBuf, ibCopyView);
		const uint32_t hSave = makeIb(3, 4, 5, 6, ibSaveBuf, ibSaveView);
		const uint32_t hCustomEl = makeIb(4, 5, 6, 8, ibCustomElBuf, ibCustomElView);
		const uint32_t hGlowClear = makeIb(5, 6, 7, 10, ibGlowClearBuf, ibGlowClearView);
		H8Require(hAlias != hEqTrap && hAlias != hCopy && hAlias != hSave && hAlias != hCustomEl &&
			hEqTrap != hCopy && hEqTrap != hSave && hEqTrap != hCustomEl &&
			hCopy != hSave && hCopy != hCustomEl && hSave != hCustomEl &&
			hGlowClear != hAlias && hGlowClear != hEqTrap && hGlowClear != hCopy &&
			hGlowClear != hSave && hGlowClear != hCustomEl,
			"PR34 all 6 test IB hashes are pairwise distinct");

		const auto tex1Path = dir / L"pr34_t1.dds";
		const auto tex2Path = dir / L"pr34_t2.dds";
		const auto staticTexPath = dir / L"pr34_static.dds";
		WriteH8SinglePixelDds(tex1Path, 0xff112233u);
		WriteH8SinglePixelDds(tex2Path, 0xff445566u);
		WriteH8SinglePixelDds(staticTexPath, 0xff778899u);

		// Write simple custom shader HLSL for element tests
		const auto elVsPath = dir / L"pr34_vs.hlsl";
		const auto elPsPath = dir / L"pr34_ps.hlsl";
		WriteH8TextFile(elVsPath,
			"float4 main(uint id : SV_VertexID) : SV_Position { return float4(0,0,0,1); }\n");
		WriteH8TextFile(elPsPath,
			"Texture1D<float4> IniParams : register(t120);\n"
			"float4 main() : SV_Target { return IniParams.Load(int2(0,0)); }\n");

		const auto canonical = DX12HashIaBufferCanonicalFallback(ibAliasView.SizeInBytes, 0, ibAliasView.Format, 0);
		H8Require(canonical && canonical != hAlias, "PR34 exercise fallback separately from the actual hash");
		char iniBuf[8192];
		std::snprintf(iniBuf, sizeof(iniBuf),
			"[Constants]\n"
			"global $mode = 0\n"
			"global $src = 10\n"
			"global $dst = 0\n"
			"global $hb = 0\n"
			"global $cmp_a = 0\n"
			"global $cmp_b = 0\n"
			"global $cmp_res = 0\n"
			"global $show_el = 0\n"
			"global $save_mode = 0\n"
			"global $eq_branch = 0\n"
			"[ResourceTex1]\n"
			"filename = pr34_t1.dds\n"
			"[ResourceTex2]\n"
			"filename = pr34_t2.dds\n"
			"[ResourceStaticTex]\n"
			"filename = pr34_static.dds\n"
			"[ResourceIb1]\n"
			"type = Buffer\n"
			"format = R16_UINT\n"
			"data = 00 00 01 00 02 00 00 00 01 00 02 00\n"
			"[ResourceIb2]\n"
			"type = Buffer\n"
			"format = R16_UINT\n"
			"data = 02 00 01 00 00 00 02 00 01 00 00 00\n"
			"[ResourceCurIb]\n"
			"[ResourceTmpSrv]\n"
			"[ResourceUnclosedSrv]\n"
			"[TextureOverrideAliasPingPong]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"handling = skip\n"
			"ib = ResourceCurIb\n"
			"ResourceCurIb = ref ResourceIb2\n"
			"drawindexed = 6, 0, 0\n"
			"[TextureOverrideEqTrap]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"handling = skip\n"
			"if ps-t0 == null\n"
			"  $eq_branch = 1\n"
			"else\n"
			"  $eq_branch = 2\n"
			"endif\n"
			"drawindexed = 6, 0, 0\n"
			"[TextureOverrideCopyAndStrictCmp]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"handling = skip\n"
			"$hb = time\n"
			"$dst = $src\n"
			"if $cmp_a === $cmp_b\n"
			"  $cmp_res = 1\n"
			"else\n"
			"  $cmp_res = 2\n"
			"endif\n"
			"if $mode == 0\n"
			"  ps-t0 = ResourceTex1\n"
			"elif $mode == 1\n"
			"  ps-t0 = ResourceTex2\n"
			"elif $mode == 2\n"
			"  ps-t0 = ResourceTex1\n"
			"else\n"
			"  ps-t0 = ResourceTex2\n"
			"endif\n"
			"drawindexed = 6, 0, 0\n"
			"[TextureOverrideSaveRestore]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"handling = skip\n"
			"if $save_mode == 0\n"
			"  ResourceTmpSrv = ref ps-t0\n"
			"  ps-t0 = ResourceTex1\n"
			"  drawindexed = 6, 0, 0\n"
			"  ps-t0 = ref ResourceTmpSrv\n"
			"  ResourceTmpSrv = null\n"
			"elif $save_mode == 1\n"
			"  ResourceUnclosedSrv = ref ps-t0\n"
			"  drawindexed = 6, 0, 0\n"
			"else\n"
			"  ResourceStaticTex = ref ps-t0\n"
			"  ps-t0 = ResourceTex1\n"
			"  drawindexed = 6, 0, 0\n"
			"  ps-t0 = ref ResourceStaticTex\n"
			"  ResourceStaticTex = null\n"
			"endif\n"
			"[CustomShaderCondElement]\n"
			"vs = pr34_vs.hlsl\n"
			"ps = pr34_ps.hlsl\n"
			"local $saved_x0 = x0\n"
			"if $show_el == 1\n"
			"  x0 = 77\n"
			"  draw = 4, 0\n"
			"endif\n"
			"post x0 = $saved_x0\n"
			"[PresetDummy]\n"
			"[CustomShaderDeferredPresetEl]\n"
			"vs = pr34_vs.hlsl\n"
			"ps = pr34_ps.hlsl\n"
			"x0 = 55\n"
			"preset = PresetDummy\n"
			"draw = 4, 0\n"
			"post x0 = 0\n"
			"[TextureOverrideCondElement]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"run = CustomShaderCondElement\n"
			"[TextureOverrideCanonicalView]\n"
			"hash = %08x\nmatch_indexed_draw = 1\nmatch_first_index = 0\nmatch_index_count = 3\n"
			"handling = skip\ndrawindexed = 3, 0, 0\n"
			"[TextureOverrideCanonicalOverlap]\n"
			"hash = %08x\nmatch_indexed_draw = 1\nmatch_first_index = 3\nmatch_index_count = 3\n"
			"handling = skip\ndrawindexed = 3, 0, 0\n"
			"[TextureOverrideExactOverlap]\n"
			"hash = %08x\nmatch_indexed_draw = 1\nmatch_first_index = 3\nmatch_index_count = 3\n"
			"handling = skip\ndrawindexed = 3, 3, 0\n"
			"[ResourceGlowRT]\n"
			"[CommandListClearGlowRT]\n"
			"ResourceGlowRT = null\n"
			"[TextureOverrideGlowClear]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"handling = skip\n"
			"if ResourceGlowRT->width != o0->width || ResourceGlowRT->height != o0->height\n"
			"  ResourceGlowRT = copy_desc o0\n"
			"endif\n"
			"o0 = ResourceGlowRT\n"
			"drawindexed = 6, 0, 0\n"
			"o0 = caller\n"
			"clear = ResourceGlowRT 0.25 0.5 0.75 1.0\n",
			hAlias, hEqTrap, hCopy, hSave, hCustomEl, canonical, canonical, hAlias, hGlowClear);
		const auto iniPath = dir / L"pr34_audit.ini";
		WriteH8TextFile(iniPath, iniBuf);
		LoadH8Ini(iniPath, "PR34 load audit ini");

		// Preload ResourceIb1 & ResourceIb2 so their GPU VAs are known
		const auto ib1Loaded = EnsureLoadedResourceForPreSkin(device, L"ResourceIb1");
		const auto ib2Loaded = EnsureLoadedResourceForPreSkin(device, L"ResourceIb2");
		H8Require(ib1Loaded && ib1Loaded->resource && ib2Loaded && ib2Loaded->resource,
			"PR34 preload ResourceIb1 and ResourceIb2");
		const D3D12_GPU_VIRTUAL_ADDRESS ib1Va = ib1Loaded->resource->GetGPUVirtualAddress();
		const D3D12_GPU_VIRTUAL_ADDRESS ib2Va = ib2Loaded->resource->GetGPUVirtualAddress();
		H8Require(ib1Va != 0 && ib2Va != 0 && ib1Va != ib2Va, "PR34 ib1Va != ib2Va");

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.NumDescriptors = 4;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvHeap)), "PR34 create SRV heap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		auto gameTex = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		for (UINT s = 0; s < 4; ++s) {
			D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sd.Texture2D.MipLevels = 1;
			ctx.wrappedDevice->CreateShaderResourceView(gameTex.Get(), &sd,
				{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(s) * inc });
		}

		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(rootSig.Get());
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		auto *nativeCl = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(ctx.list.Get()));
		auto *runtime = DX12CommandListRuntime::GetStatePtrFast(nativeCl);
		H8Require(runtime != nullptr, "PR34 runtime state exists");
		const auto drawCall = DX12IaDrawInvocation::ForDrawIndexedInstanced(6, 1, 0, 0, 0).Parameters();

		// Repeated fallback hits, a format-only change, and a different size
		// mapping to the same cache slot must each use the current view.
		ComPtr<ID3D12Resource> wideIb;
		{
			const auto call = DX12IaDrawInvocation::ForDrawIndexedInstanced(3, 1, 0, 0, 0).Parameters();
			const auto check = [&](const D3D12_INDEX_BUFFER_VIEW &view, bool expected) {
				ctx.list->IASetIndexBuffer(&view);
				DX12ModIaReplacement *result = nullptr;
				const bool matched = DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, call, result);
				H8Require(matched == expected && (!expected || (result && result->skip &&
					result->draws.size() == 1 && result->draws[0].count == 3)), "canonical index view lookup");
				DX12ModReleaseIndependentDrawTransientRefs();
			};
			D3D12_INDEX_BUFFER_VIEW wideView{};
			makeIb(0, 1, 2, 16, wideIb, wideView);
			auto otherFormat = ibAliasView;
			otherFormat.Format = DXGI_FORMAT_R32_UINT;
			check(ibAliasView, true);
			check(ibAliasView, true);
			check(otherFormat, false);
			check(ibAliasView, true);
			check(wideView, false);
			auto slice = wideView;
			slice.BufferLocation += 4;
			slice.SizeInBytes = ibAliasView.SizeInBytes;
			check(slice, true);
			check(ibAliasView, true);
			const auto overlap = DX12IaDrawInvocation::ForDrawIndexedInstanced(3, 1, 3, 0, 0).Parameters();
			DX12ModIaReplacement *exact = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, overlap, exact) &&
				exact && exact->draws.size() == 1 && exact->draws.front().start == 3,
				"exact hash still wins over canonical fallback");
			DX12ModReleaseIndependentDrawTransientRefs();
		}

		// 3A: Self-read-then-write buffer alias (`ib = ResourceCurIb; ResourceCurIb = ref ResourceIb2`)
		gResourceAliases.Add(L"ResourceCurIb", L"ResourceIb1");
		ctx.list->IASetIndexBuffer(&ibAliasView);
		DX12ModIaReplacement *outAlias1 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outAlias1) &&
			outAlias1 && outAlias1->hasIndexBuffer && outAlias1->indexBuffer.BufferLocation == ib1Va,
			"PR34-3A Draw 1 binds initial ResourceIb1 via ResourceCurIb");
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(gResourceAliases.Resolve(L"ResourceCurIb") == L"ResourceIb2",
			"PR34-3A Draw 1 updated ResourceCurIb -> ResourceIb2");

		DX12ModIaReplacement *outAlias2 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outAlias2) &&
			outAlias2 && outAlias2->hasIndexBuffer && outAlias2->indexBuffer.BufferLocation == ib2Va,
			"PR34-3A Draw 2 MUST NOT hit stale Draw 1 entry; must bind updated ResourceIb2");
		DX12ModReleaseIndependentDrawTransientRefs();

		const UINT64 hitsBeforeAlias3 = DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits];
		DX12ModIaReplacement *outAlias3 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outAlias3) &&
			outAlias3 && outAlias3->hasIndexBuffer && outAlias3->indexBuffer.BufferLocation == ib2Va,
			"PR34-3A Draw 3 steady-state binds ResourceIb2");
		H8Require(DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits] == hitsBeforeAlias3 + 1,
			"PR34-3A Draw 3 hits IndependentDrawCache in steady state");
		DX12ModReleaseIndependentDrawTransientRefs();

		// 3B: `ps-t0 == null` MUST block IndependentDrawCache (only `===` / `!==` is nullness-only);
		//     also test precedence traps via ScanIndependentCacheExpr directly.
		ctx.list->IASetIndexBuffer(&ibEqTrapView);
		const UINT64 hitsBeforeEq = DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits];
		DX12ModIaReplacement *outEq1 = nullptr, *outEq2 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outEq1), "PR34-3B EqTrap draw 1");
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outEq2), "PR34-3B EqTrap draw 2");
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits] == hitsBeforeEq,
			"PR34-3B `ps-t0 == null` must NOT cache (only strict `===`/`!==` is nullness-only)");

		{
			DX12IaHashState ia{};
			DX12ModIaReplacement rep{};
			auto checkScanBlocked = [&](const wchar_t *expr, bool expectBlocked, const char *label) {
				DX12CommandListExecutor exec(device, nativeCl, ia, drawCall, &rep);
				exec.EnableIndependentCacheDepRecording();
				exec.ScanIndependentCacheExpr(expr, L"");
				H8Require(exec.IndependentCacheBlocked() == expectBlocked, label);
			};
			checkScanBlocked(L"ps-t0 === null", false, "PR34-3B `ps-t0 === null` allowed");
			checkScanBlocked(L"oD !== null && ps-t1 === null", false, "PR34-3B `oD !== null && ps-t1 === null` allowed");
			checkScanBlocked(L"ps-t0 == null", true, "PR34-3B `ps-t0 == null` blocked");
			checkScanBlocked(L"oD != null", true, "PR34-3B `oD != null` blocked");
			checkScanBlocked(L"ps-t0 === null + 1", true, "PR34-3B `ps-t0 === null + 1` precedence trap blocked");
			checkScanBlocked(L"!ps-t0 === null", true, "PR34-3B `!ps-t0 === null` unary precedence trap blocked");
			checkScanBlocked(L"!time != $hb", true, "PR34-3B `!time != $hb` unary precedence trap blocked");
			{
				DX12CommandListExecutor exec(device, nativeCl, ia, drawCall, &rep);
				exec.EnableIndependentCacheDepRecording();
				exec.ScanIndependentCacheExpr(L"!$cmp_a == $cmp_b", L"");
				H8Require(!exec.IndependentCacheBlocked() &&
					exec.GetIndependentCacheDeps().readGlobalCompares.empty() &&
					exec.GetIndependentCacheDeps().readGlobals.size() == 2,
					"PR34-3B `!$cmp_a == $cmp_b` avoids unsafe GlobalCompare and falls back to exact readGlobals");
			}
			checkScanBlocked(L"!(time != $hb)", false, "PR34-3B `!(time != $hb)` parenthesized negation allowed");
		}

		// 3C: `$hb = time`, `$dst = $src` copy replay (float32), `$cmp_a === $cmp_b` (+0.0 vs -0.0 strict bit compare),
		//     and 4 variants coexisting in 8-way bucket without eviction.
		ctx.list->IASetIndexBuffer(&ibCopyView);
		MigotoCommandVmUtils::frameTiming.store({ 12.5f, 0.016f }, std::memory_order_relaxed);
		MigotoCommandVmUtils::SetGlobal(L"$src", 123.5);
		MigotoCommandVmUtils::SetGlobal(L"$dst", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$hb", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$cmp_a", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$cmp_b", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$mode", 0.0);
		DX12ModIaReplacement *outC1 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outC1), "PR34-3C cold run");
		DX12ModReleaseIndependentDrawTransientRefs();
		auto readG = [](const wchar_t *name) {
			MigotoCommandVmUtils::State s;
			return s.Evaluate(name);
		};
		H8Require(readG(L"$hb") == 12.5 && readG(L"$dst") == 123.5 && readG(L"$cmp_res") == 1.0,
			"PR34-3C cold run sets $hb=12.5, $dst=123.5, $cmp_res=1");

		// Advance time and change $src while keeping $cmp_a === $cmp_b -> MUST HIT cache and replay both!
		MigotoCommandVmUtils::frameTiming.store({ 25.0f, 0.016f }, std::memory_order_relaxed);
		MigotoCommandVmUtils::SetGlobal(L"$src", 456.25);
		MigotoCommandVmUtils::SetGlobal(L"$dst", 0.0);
		MigotoCommandVmUtils::SetGlobal(L"$hb", 0.0);
		const UINT64 hitsBeforeC2 = DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits];
		DX12ModIaReplacement *outC2 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outC2), "PR34-3C hit run");
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits] == hitsBeforeC2 + 1,
			"PR34-3C cache hit on time/$src update");
		H8Require(readG(L"$hb") == 25.0 && readG(L"$dst") == 456.25,
			"PR34-3C cache hit replayed $hb=25.0 and $dst=456.25");

		// Flip $cmp_b to -0.0: `+0.0f === -0.0f` is FALSE (strict bit compare), so cache MUST miss and set $cmp_res = 2!
		MigotoCommandVmUtils::SetGlobal(L"$cmp_b", -0.0);
		DX12ModIaReplacement *outC3 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outC3), "PR34-3C strict -0.0 run");
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(readG(L"$cmp_res") == 2.0,
			"PR34-3C `+0.0 === -0.0` misses cache and evaluates false ($cmp_res=2)");

		// Populate 4 `$mode` variants (0..3) and verify all 4 hit cleanly in 8-way bucket.
		MigotoCommandVmUtils::SetGlobal(L"$cmp_b", 0.0);
		for (int m = 0; m < 4; ++m) {
			MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(m));
			DX12ModIaReplacement *outM = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outM), "PR34-3C warm variant");
			DX12ModReleaseIndependentDrawTransientRefs();
		}
		const UINT64 hitsBefore8Way = DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits];
		for (int m = 0; m < 4; ++m) {
			MigotoCommandVmUtils::SetGlobal(L"$mode", static_cast<double>(m));
			DX12ModIaReplacement *outM = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outM), "PR34-3C hit variant");
			DX12ModReleaseIndependentDrawTransientRefs();
		}
		H8Require(DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits] == hitsBefore8Way + 4,
			"PR34-3C all 4 variants hit 8-way IndependentDrawCache");

		// 3D: DrawLocalSavedCallerSrv cacheable save/restore, unclosed flush, and static DDS clear guard.
		ctx.list->IASetIndexBuffer(&ibSaveView);
		MigotoCommandVmUtils::SetGlobal(L"$save_mode", 0.0);
		DX12ModIaReplacement *outS1 = nullptr, *outS2 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outS1), "PR34-3D save/restore cold");
		DX12ModReleaseIndependentDrawTransientRefs();
		const UINT64 hitsBeforeS2 = DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits];
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outS2), "PR34-3D save/restore hit");
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(DX12PerfDiag::Counts::ReadMetrics(false)[DX12PerfDiag::Counts::IndependentHits] == hitsBeforeS2 + 1,
			"PR34-3D placeholder DrawLocalSavedCallerSrv caches and hits");

		// Unclosed `ResourceUnclosedSrv = ref ps-t0` must flush into gLoadedResources and block caching.
		MigotoCommandVmUtils::SetGlobal(L"$save_mode", 1.0);
		DX12ModIaReplacement *outSUnclosed = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outSUnclosed), "PR34-3D unclosed save");
		DX12ModReleaseIndependentDrawTransientRefs();
		{
			std::shared_ptr<const DX12TextureView> savedView;
			H8Require(DX12DrawTextureCaptureUtils::ReadNamedView(device, nativeCl, nullptr, L"ResourceUnclosedSrv", savedView) ==
				DX12NamedTextureResult::Resolved && savedView && savedView->resource,
				"PR34-3D unclosed ResourceUnclosedSrv flushed to gLoadedResources");
		}

		// Declared static DDS `ResourceStaticTex` must NOT use DrawLocalSavedCallerSrv shortcut:
		// `ResourceStaticTex = null` must actually clear it to `null`!
		MigotoCommandVmUtils::SetGlobal(L"$save_mode", 2.0);
		DX12ModIaReplacement *outSStatic = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outSStatic), "PR34-3D static DDS guard");
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(gResourceAliases.Resolve(L"ResourceStaticTex") == L"null",
			"PR34-3D declared static DDS ResourceStaticTex cleared to null rather than elided");

		// 3E: RunRegisteredCustomShaderElement:
		//     (1) conditional 0-draw custom element MUST block IndependentDrawCache;
		//     (2) `local $saved_x0 = x0; x0 = 77; draw = 4, 0; post x0 = $saved_x0` preserves $saved_x0 into post!
		ctx.list->IASetIndexBuffer(&ibCustomElView);
		MigotoCommandVmUtils::SetGlobal(L"x0", 12.5);
		MigotoCommandVmUtils::SetGlobal(L"$show_el", 0.0);
		DX12ModIaReplacement *outEl0 = nullptr;
		bool noEff0 = false;
		(void)DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outEl0, &noEff0);
		DX12ModReleaseIndependentDrawTransientRefs();
		H8Require(readG(L"x0") == 12.5, "PR34-3E 0-draw custom element preserves x0 = 12.5 via post local restore");

		MigotoCommandVmUtils::SetGlobal(L"$show_el", 1.0);
		DX12ModIaReplacement *outEl1 = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, outEl1) &&
			outEl1 && outEl1->customElementRecords.size() == 1,
			"PR34-3E flipping $show_el = 1 runs custom element (0-draw call did not poison IndependentDrawCache)");
		H8Require(!outEl1->customElementRecords[0].iniParams.empty() &&
			outEl1->customElementRecords[0].iniParams[0] == 77.0f,
			"PR34-3E custom element captured x0 = 77 at draw");
		H8Require(readG(L"x0") == 12.5,
			"PR34-3E post phase restored x0 = 12.5 from pre local $saved_x0 (not clobbered to 0)");
		DX12ModReleaseIndependentDrawTransientRefs();

		// 3F: PrepareDeferredPresetDraw snapshots IniParams BEFORE `post x0 = 0` runs!
		{
			MigotoCommandVmUtils::SetGlobal(L"x0", 9.0);
			DX12IaHashState ia{};
			DX12ModIaReplacement rep{};
			DX12CommandListExecutor exec(device, nativeCl, ia, drawCall, &rep);
			const auto snap = CommandExecutionRuntimeSnapshotTlsRef();
			H8Require(snap != nullptr, "PR34-3F runtime snapshot exists");
			const auto it = snap->commandLists.find(L"CustomShaderDeferredPresetEl");
			H8Require(it != snap->commandLists.end() && it->second, "PR34-3F CustomShaderDeferredPresetEl present");
			exec.RunCommandList(*it->second, 0, true, nullptr);
			H8Require(rep.customElementRecords.size() == 1, "PR34-3F deferred preset custom element recorded");
			H8Require(!rep.customElementRecords[0].iniParams.empty() &&
				rep.customElementRecords[0].iniParams[0] == 55.0f,
				"PR34-3F PrepareDeferredPresetDraw captured x0 = 55 before post x0 = 0");
			H8Require(readG(L"x0") == 0.0, "PR34-3F post x0 = 0 applied after draw snapshot");
		}

		// 3G: Declarative offscreen RTV `clear = ResourceGlowRT ...` + multi-resolution `copy_desc o0`
		//     pool caches in IndependentDrawCache across alternating RT sizes (4x4 <-> 8x8) with 0 blocked
		//     and 0 dynamicRtPayloadVersion thrash, while explicit `ResourceGlowRT = null` invalidates cleanly.
		ComPtr<ID3D12Resource> callerRt4;
		ComPtr<ID3D12Resource> callerRt8;
		ComPtr<ID3D12DescriptorHeap> callerRtvHeap;
		{
			callerRt4 = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
				D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
			callerRt8 = CreateH8Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
				D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
			D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&callerRtvHeap)), "PR34-3G create caller RTV heap");
			const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
			const D3D12_CPU_DESCRIPTOR_HANDLE rtv4 = callerRtvHeap->GetCPUDescriptorHandleForHeapStart();
			const D3D12_CPU_DESCRIPTOR_HANDLE rtv8{ rtv4.ptr + rtvInc };
			ctx.wrappedDevice->CreateRenderTargetView(callerRt4.Get(), nullptr, rtv4);
			ctx.wrappedDevice->CreateRenderTargetView(callerRt8.Get(), nullptr, rtv8);
			ctx.list->IASetIndexBuffer(&ibGlowClearView);

			const UINT64 blkBeforeAll = DX12PerfDiag::indepCacheBlocked.load(std::memory_order_relaxed);
			const UINT64 rtVerInitial = DX12DynamicRtPayloadVersion();

			// Frame 1 Pass A (4x4): allocates 4x4 variant and stores initial 4x4 cache entry (0 blocked!).
			ctx.list->OMSetRenderTargets(1, &rtv4, FALSE, nullptr);
			DX12ModIaReplacement *out4A = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out4A) &&
				out4A && out4A->draws.size() == 2 && out4A->draws[1].clearRenderTarget != nullptr,
				"PR34-3G Frame 1 Pass A (4x4) prepares clearRenderTarget");
			ID3D12Resource *const glowRes4 = out4A->draws[1].clearRenderTarget->resource.Get();
			H8Require(glowRes4 != nullptr && glowRes4->GetDesc().Width == 4, "PR34-3G 4x4 ResourceGlowRT created");
			DX12ModReleaseIndependentDrawTransientRefs();

			// Frame 1 Pass B (8x8): allocates 8x8 variant in pool WITHOUT retiring 4x4 or bumping rtPayloadVersion!
			ctx.list->OMSetRenderTargets(1, &rtv8, FALSE, nullptr);
			DX12ModIaReplacement *out8A = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out8A) &&
				out8A && out8A->draws.size() == 2 && out8A->draws[1].clearRenderTarget != nullptr,
				"PR34-3G Frame 1 Pass B (8x8) prepares clearRenderTarget");
			ID3D12Resource *const glowRes8 = out8A->draws[1].clearRenderTarget->resource.Get();
			H8Require(glowRes8 != nullptr && glowRes8 != glowRes4 && glowRes8->GetDesc().Width == 8,
				"PR34-3G 8x8 ResourceGlowRT created as distinct pooled variant");
			DX12ModReleaseIndependentDrawTransientRefs();
			H8Require(DX12DynamicRtPayloadVersion() == rtVerInitial,
				"PR34-3G multi-resolution copy_desc pool does NOT bump DX12DynamicRtPayloadVersion");

			// Frame 2 Pass A (4x4, entering with 8x8 active): warms the 8x8->4x4 transition variant in pool.
			ctx.list->OMSetRenderTargets(1, &rtv4, FALSE, nullptr);
			DX12ModIaReplacement *out4B = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out4B) &&
				out4B && out4B->draws[1].clearRenderTarget->resource.Get() == glowRes4,
				"PR34-3G Frame 2 Pass A (4x4) reuses pooled glowRes4 COM object");
			DX12ModReleaseIndependentDrawTransientRefs();

			// Frame 2 Pass B (8x8, entering with 4x4 active): MUST HIT IndependentDrawCache!
			const auto mBeforePingPong = DX12PerfDiag::Counts::ReadMetrics(false);
			ctx.list->OMSetRenderTargets(1, &rtv8, FALSE, nullptr);
			DX12ModIaReplacement *out8B = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out8B) &&
				out8B && out8B->draws[1].clearRenderTarget->resource.Get() == glowRes8,
				"PR34-3G Frame 2 Pass B (8x8) hits cache and activates glowRes8");
			DX12ModReleaseIndependentDrawTransientRefs();

			// Frame 3 Pass A (4x4) + Pass B (8x8): BOTH MUST HIT IndependentDrawCache with 0 blocked & 0 stores!
			ctx.list->OMSetRenderTargets(1, &rtv4, FALSE, nullptr);
			DX12ModIaReplacement *out4C = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out4C) &&
				out4C && out4C->draws[1].clearRenderTarget->resource.Get() == glowRes4 &&
				out4C->draws[1].clearRenderTarget->color[0] == 0.25f &&
				out4C->draws[1].clearRenderTarget->color[1] == 0.5f &&
				out4C->draws[1].clearRenderTarget->color[2] == 0.75f &&
				out4C->draws[1].clearRenderTarget->color[3] == 1.0f,
				"PR34-3G Frame 3 Pass A (4x4) hits IndependentDrawCache with exact clearRenderTarget op");
			DX12ModReleaseIndependentDrawTransientRefs();

			ctx.list->OMSetRenderTargets(1, &rtv8, FALSE, nullptr);
			DX12ModIaReplacement *out8C = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out8C) &&
				out8C && out8C->draws[1].clearRenderTarget->resource.Get() == glowRes8,
				"PR34-3G Frame 3 Pass B (8x8) hits IndependentDrawCache with exact glowRes8");
			DX12ModReleaseIndependentDrawTransientRefs();

			const auto mAfterPingPong = DX12PerfDiag::Counts::ReadMetrics(false);
			H8Require(mAfterPingPong[DX12PerfDiag::Counts::IndependentHits] ==
					mBeforePingPong[DX12PerfDiag::Counts::IndependentHits] + 3 &&
				mAfterPingPong[DX12PerfDiag::Counts::IndependentStores] ==
					mBeforePingPong[DX12PerfDiag::Counts::IndependentStores] &&
				DX12PerfDiag::indepCacheBlocked.load(std::memory_order_relaxed) == blkBeforeAll &&
				DX12DynamicRtPayloadVersion() == rtVerInitial,
				"PR34-3G alternating 4x4<->8x8 passes achieve 100% cache hits, 0 stores, 0 blocked, 0 version thrash");

			// Explicit `ResourceGlowRT = null` destroys the pooled variants, bumps DX12DynamicRtPayloadVersion,
			// and invalidates the cached entries cleanly!
			{
				DX12IaHashState ia{};
				DX12ModIaReplacement rep{};
				DX12CommandListExecutor exec(device, nativeCl, ia, drawCall, &rep);
				const auto snap = CommandExecutionRuntimeSnapshotTlsRef();
				const auto clIt = snap->commandLists.find(L"CommandListClearGlowRT");
				H8Require(clIt != snap->commandLists.end() && clIt->second, "PR34-3G CommandListClearGlowRT exists");
				exec.RunCommandList(*clIt->second, 0, true, nullptr);
			}
			H8Require(DX12DynamicRtPayloadVersion() > rtVerInitial,
				"PR34-3G explicit ResourceGlowRT = null bumps DX12DynamicRtPayloadVersion");

			ctx.list->OMSetRenderTargets(1, &rtv4, FALSE, nullptr);
			const auto mBeforeRebuild = DX12PerfDiag::Counts::ReadMetrics(false);
			DX12ModIaReplacement *out4Rebuilt = nullptr;
			H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out4Rebuilt) &&
				out4Rebuilt && out4Rebuilt->draws.size() == 2 && out4Rebuilt->draws[1].clearRenderTarget != nullptr,
				"PR34-3G re-evaluates after ResourceGlowRT = null");
			DX12ModReleaseIndependentDrawTransientRefs();
			const auto mAfterRebuild = DX12PerfDiag::Counts::ReadMetrics(false);
			H8Require(mAfterRebuild[DX12PerfDiag::Counts::IndependentHits] == mBeforeRebuild[DX12PerfDiag::Counts::IndependentHits] &&
				mAfterRebuild[DX12PerfDiag::Counts::IndependentStores] == mBeforeRebuild[DX12PerfDiag::Counts::IndependentStores] + 1,
				"PR34-3G stale cached RTV invalidated and re-stored after ResourceGlowRT = null");
		}

		H8CheckHr(ctx.list->Close(), "PR34 close list");
		ctx.WaitIdle();
		DX12StageGates::requested.store(prevGateReq, std::memory_order_relaxed);
		DX12StageGates::effective.store(prevGateEff, std::memory_order_relaxed);
	}

	// 4. VRAM eviction: low-FPS wall-clock eviction (120 presents < 300 + 301s elapsed)
	//    must retire BOTH the file texture and any <captured> alias referencing it.
	{
		const UINT64 gen = DX12ModGetReloadGenerationFast();
		std::shared_ptr<const DX12TextureView> pinnedView;
		H8Require(DX12DdsTextureLoadUtils::EnsureResidentTexture(device, L"ResourceTex1", false, &pinnedView) &&
			pinnedView && pinnedView->resource, "PR34-4 load ResourceTex1");
		H8Require(DX12DrawTextureCaptureUtils::Save(L"ResourcePr34LowFpsAlias", pinnedView, gen, 0),
			"PR34-4 save <captured> alias to ResourceTex1");
		pinnedView.reset();

		// First check (120 presents) establishes baseline wall-clock timestamp in gEvictLastActiveState.
		for (int i = 0; i < 120; ++i)
			DX12RuntimeState::presentCount.fetch_add(1, std::memory_order_relaxed);
		RetireExpiredLoadedResources();
		// Advance another 120 presents (total 240 < 300 critical frame threshold) + 1201s wall clock (> 20 min normal idle).
		for (int i = 0; i < 120; ++i)
			DX12RuntimeState::presentCount.fetch_add(1, std::memory_order_relaxed);
		DX12AdvanceVramEvictTestClockMs(1201000ull);
		RetireExpiredLoadedResources();
		{
			AcquireSRWLockShared(&gModLock);
			const bool texAlive = gLoadedResources.find(L"ResourceTex1") != gLoadedResources.end();
			const bool aliasAlive = gLoadedResources.find(L"ResourcePr34LowFpsAlias") != gLoadedResources.end();
			ReleaseSRWLockShared(&gModLock);
			H8Require(!texAlive && !aliasAlive,
				"PR34-4 low-FPS wall-clock eviction retires both ResourceTex1 and <captured> alias");
		}
	}

	ctx.DumpDebugMessages();
	H8Require(ctx.debugErrorCount == 0, "PR34 WARP regression test had 0 D3D12 Debug Layer errors");

	const auto emptyIni = dir / L"empty.ini";
	WriteH8TextFile(emptyIni, "[Constants]\n");
	LoadH8Ini(emptyIni, "PR34 reload empty ini");
	DX12HotPathState::Update();
	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-pr34-indep-cache-parser-and-audit-fixes\n");
}

void TestPr35PendingSrvAndAuditFixes(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	H8GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"pb_pr35_audit_" + std::to_wstring(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const uint64_t prevGateReq = DX12StageGates::requested.load(std::memory_order_relaxed);
	const uint64_t prevGateEff = DX12StageGates::effective.load(std::memory_order_relaxed);
	{
		Bunny::IniDocument npGates;
		H8Require(npGates.Parse(
			L"[DX12Gates]\n"
			L"descriptor_native_palette_views = 1\n"
			L"descriptor_logical = 0\n"
			L"descriptor_mirror = 0\n"),
			"PR35 parse NativePaletteViews gates");
		DX12StageGates::Configure(npGates, false, false);
	}
	H8Require(!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorSrv) &&
		DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews),
		"PR35 NativePaletteViews active with DescriptorSrv disabled");

	const auto redPath = dir / L"pr35_red.dds";
	const auto greenPath = dir / L"pr35_green.dds";
	const auto bluePath = dir / L"pr35_blue.dds";
	WriteH8SinglePixelDds(redPath, 0xff0000ffu);   // RGBA = (255, 0, 0, 255)
	WriteH8SinglePixelDds(greenPath, 0xff00ff00u); // RGBA = (0, 255, 0, 255)
	WriteH8SinglePixelDds(bluePath, 0xffff0000u);  // RGBA = (0, 0, 255, 255)

	constexpr uint32_t kHashRed = 0x35000001u;
	constexpr uint32_t kHashGreen = 0x35000002u;
	constexpr uint32_t kHashBlue = 0x35000003u;
	constexpr uint32_t kHashMiss = 0x35009999u;

	const auto iniPath = dir / L"d3dx.ini";
	WriteH8TextFile(iniPath,
		"[ResourceRepRed]\n"
		"filename = pr35_red.dds\n"
		"[ResourceRepGreen]\n"
		"filename = pr35_green.dds\n"
		"[ResourceRepBlue]\n"
		"filename = pr35_blue.dds\n"
		"[TextureOverrideRed]\n"
		"hash = 35000001\n"
		"this = ResourceRepRed\n"
		"[TextureOverrideGreen]\n"
		"hash = 35000002\n"
		"this = ResourceRepGreen\n"
		"[TextureOverrideBlue]\n"
		"hash = 35000003\n"
		"this = ResourceRepBlue\n");
	LoadH8Ini(iniPath, "PR35 load static texture replacements");
	DX12HotPathState::Update();
	H8Require(DX12HasStaticTextureReplacements(), "PR35 static texture replacements enabled");

	// Build a minimal WARP sampling pipeline to read back the exact RGBA pixel bound in any CPU staging SRV slot.
	const D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rootParam{};
	rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParam.DescriptorTable = { 1, &srvRange };
	rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rootDesc{ 1, &rootParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> sigBlob, sigErr;
	H8CheckHr(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &sigErr), "PR35 ser RS");
	ComPtr<ID3D12RootSignature> rootSig;
	H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
		IID_PPV_ARGS(&rootSig)), "PR35 create RS");

	constexpr char vsSrc[] =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);\n"
		"  return float4(p, 0.0, 1.0);\n"
		"}";
	constexpr char psSrc[] =
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0, 0, 0)); }";
	auto vs = CompileH8Shader(vsSrc, "main", "vs_5_0");
	auto ps = CompileH8Shader(psSrc, "main", "ps_5_0");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &psoDesc);
	psoDesc.pRootSignature = rootSig.Get();
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	psoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
	ComPtr<ID3D12PipelineState> pso;
	H8CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "PR35 create PSO");

	auto rt = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "PR35 RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_DESCRIPTOR_HEAP_DESC gpuHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> gpuHeap;
	H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&gpuHeapDesc, IID_PPV_ARGS(&gpuHeap)), "PR35 GPU heap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	D3D12_HEAP_PROPERTIES rbHp{ D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = 256 * 4;
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> rbBuf;
	H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)), "PR35 readback buffer");

	D3D12_HEAP_PROPERTIES cbHp{ D3D12_HEAP_TYPE_UPLOAD };
	D3D12_RESOURCE_DESC cbDesc = rbDesc;
	cbDesc.Width = 256;
	ComPtr<ID3D12Resource> cbBuf;
	H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&cbHp, D3D12_HEAP_FLAG_NONE, &cbDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cbBuf)), "PR35 CBV buffer");

	const auto sampleCpuSrvPixel = [&](D3D12_CPU_DESCRIPTOR_HANDLE srcCpuSrv) -> uint32_t {
		const D3D12_CPU_DESCRIPTOR_HANDLE gpuCpu = gpuHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CopyDescriptorsSimple(1, gpuCpu, srcCpuSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		ctx.Reset();
		ID3D12DescriptorHeap *heaps[] = { gpuHeap.Get() };
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		const float clearBlack[4] = { 0, 0, 0, 0 };
		const D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->SetPipelineState(pso.Get());
		ctx.list->SetGraphicsRootSignature(rootSig.Get());
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvH, clearBlack, 0, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		D3D12_RESOURCE_BARRIER toCopy{};
		toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toCopy.Transition = { rt.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &toCopy);
		D3D12_TEXTURE_COPY_LOCATION dstLoc{};
		dstLoc.pResource = rbBuf.Get();
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dstLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256 };
		D3D12_TEXTURE_COPY_LOCATION srcLoc{};
		srcLoc.pResource = rt.Get();
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		srcLoc.SubresourceIndex = 0;
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		D3D12_RESOURCE_BARRIER toRt{};
		toRt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toRt.Transition = { rt.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &toRt);
		ctx.ExecuteAndWait();
		void *mapped = nullptr;
		const D3D12_RANGE readRng{ 0, 4 };
		const D3D12_RANGE noWrite{ 0, 0 };
		H8CheckHr(rbBuf->Map(0, &readRng, &mapped), "PR35 map readback");
		uint32_t pixel = 0;
		std::memcpy(&pixel, mapped, sizeof(pixel));
		rbBuf->Unmap(0, &noWrite);
		return pixel;
	};

	const auto makeClearedGameTex = [&](const float rgba[4]) -> ComPtr<ID3D12Resource> {
		auto tex = CreateH8Texture2D(ctx.wrappedDevice.Get(), 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC tmpRtvDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> tmpRtv;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&tmpRtvDesc, IID_PPV_ARGS(&tmpRtv)), "PR35 tex RTV");
		const auto h = tmpRtv->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(tex.Get(), nullptr, h);
		ctx.Reset();
		ctx.list->ClearRenderTargetView(h, rgba, 0, nullptr);
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { tex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
		return tex;
	};

	const float kGray[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;

	D3D12_DESCRIPTOR_HEAP_DESC cpuHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 24, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> cpuHeap;
	H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&cpuHeapDesc, IID_PPV_ARGS(&cpuHeap)), "PR35 CPU heap");
	const auto cpuSlot = [&](UINT i) -> D3D12_CPU_DESCRIPTOR_HANDLE {
		return { cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + static_cast<SIZE_T>(i) * srvInc };
	};

	// 1. Overwriting a pending CPU SRV slot with an immediately-matching texture (TryWriteStaticShaderResourceView)
	//    must clear the stale pending entry so late hash arrival for the old texture cannot clobber the slot.
	{
		auto oldTex = makeClearedGameTex(kGray);
		auto newTex = makeClearedGameTex(kGray);
		ID3D12Resource *rawOld = DX12WrapperRuntimeUtils::UnwrapResource(oldTex.Get());
		ID3D12Resource *rawNew = DX12WrapperRuntimeUtils::UnwrapResource(newTex.Get());
		const D3D12_RESOURCE_DESC td = rawNew->GetDesc();
		H8Require(DX12CacheTextureHash(rawNew, kHashGreen, &td, "pr35_new_prehashed"), "PR35-1 seed newTex hash");

		ctx.wrappedDevice->CreateShaderResourceView(oldTex.Get(), &srvDesc, cpuSlot(0));
		ctx.wrappedDevice->CreateShaderResourceView(newTex.Get(), &srvDesc, cpuSlot(0));
		H8Require(sampleCpuSrvPixel(cpuSlot(0)) == 0xff00ff00u,
			"PR35-1 slot 0 immediately holds green replacement for newTex");

		// Now oldTex hash arrives (matching RED): slot 0 MUST NOT be overwritten with RED!
		H8Require(DX12CacheTextureHash(rawOld, kHashRed, &td, "pr35_old_late"), "PR35-1 publish oldTex hash");
		H8Require(sampleCpuSrvPixel(cpuSlot(0)) == 0xff00ff00u,
			"PR35-1 late hash for overwritten oldTex did NOT clobber newTex green replacement");
	}

	// 2. Pending CPU->CPU CopyDescriptorsSimple propagation + GPU heap CBV/SRV/UAV writes stay lock-free/safe.
	{
		auto tex = makeClearedGameTex(kGray);
		ID3D12Resource *rawTex = DX12WrapperRuntimeUtils::UnwrapResource(tex.Get());
		const D3D12_RESOURCE_DESC td = rawTex->GetDesc();
		ctx.wrappedDevice->CreateShaderResourceView(tex.Get(), &srvDesc, cpuSlot(1));
		ctx.wrappedDevice->CopyDescriptorsSimple(1, cpuSlot(2), cpuSlot(1), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		// Writing CBV/SRV/UAV onto shader-visible GPU heap must not interfere with CPU pending entries.
		const D3D12_CPU_DESCRIPTOR_HANDLE gpuSlot1{ gpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + srvInc };
		const D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{ cbBuf->GetGPUVirtualAddress(), 256 };
		ctx.wrappedDevice->CreateConstantBufferView(&cbvDesc, gpuSlot1);
		ctx.wrappedDevice->CreateShaderResourceView(tex.Get(), &srvDesc, gpuSlot1);

		H8Require(DX12CacheTextureHash(rawTex, kHashBlue, &td, "pr35_prop_blue"), "PR35-2 publish blue hash");
		H8Require(sampleCpuSrvPixel(cpuSlot(1)) == 0xffff0000u && sampleCpuSrvPixel(cpuSlot(2)) == 0xffff0000u,
			"PR35-2 pending CPU->CPU copy propagated and rewrote both source and destination slots to blue");
	}

	// 3. Hash-arrival race simulation: if a matching hash was already published right before
	//    DX12RecordCreatedShaderResourceViewFast ran, RecordPendingStaticTextureSrv rewrites immediately.
	{
		auto tex = makeClearedGameTex(kGray);
		ID3D12Resource *rawTex = DX12WrapperRuntimeUtils::UnwrapResource(tex.Get());
		const D3D12_RESOURCE_DESC td = rawTex->GetDesc();
		device->CreateShaderResourceView(rawTex, &srvDesc, cpuSlot(3));
		H8Require(DX12CacheTextureHash(rawTex, kHashRed, &td, "pr35_race_red"), "PR35-3 publish red hash before record");
		DX12ResourceTrackerHookRuntime::RecordCreatedShaderResourceView(device, rawTex, &srvDesc, cpuSlot(3));
		H8Require(sampleCpuSrvPixel(cpuSlot(3)) == 0xff0000ffu,
			"PR35-3 RecordPendingStaticTextureSrv immediately rewrote slot when matching hash was already ready");
	}

	// 4. Draining > 32 transient CPU staging heaps resets the 32-slot CPU heap filter instead of sticking overflow,
	//    and > 16 pending SRV slots for one resource do not orphan ownerByDest on unmatched hash miss.
	{
		auto manySlotsTex = makeClearedGameTex(kGray);
		ID3D12Resource *rawMany = DX12WrapperRuntimeUtils::UnwrapResource(manySlotsTex.Get());
		const D3D12_RESOURCE_DESC td = rawMany->GetDesc();
		for (UINT i = 4; i < 24; ++i)
			ctx.wrappedDevice->CreateShaderResourceView(manySlotsTex.Get(), &srvDesc, cpuSlot(i));
		H8Require(DX12CacheTextureHash(rawMany, kHashMiss, &td, "pr35_many_miss"), "PR35-4 publish unmatched hash");

		for (int h = 0; h < 40; ++h) {
			D3D12_DESCRIPTOR_HEAP_DESC transientDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			ComPtr<ID3D12DescriptorHeap> transientHeap;
			H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&transientDesc, IID_PPV_ARGS(&transientHeap)), "PR35 transient heap");
			auto tTex = makeClearedGameTex(kGray);
			ID3D12Resource *rawT = DX12WrapperRuntimeUtils::UnwrapResource(tTex.Get());
			ctx.wrappedDevice->CreateShaderResourceView(tTex.Get(), &srvDesc, transientHeap->GetCPUDescriptorHandleForHeapStart());
			H8Require(DX12CacheTextureHash(rawT, kHashMiss + 1u + static_cast<uint32_t>(h), &td, "pr35_transient_miss"),
				"PR35-4 transient miss drains pending table");
		}

		// Heap #41: verify both pending rewrite AND CBV-overwrite cancellation work cleanly.
		D3D12_DESCRIPTOR_HEAP_DESC heap41Desc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> heap41;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&heap41Desc, IID_PPV_ARGS(&heap41)), "PR35 heap 41");
		const D3D12_CPU_DESCRIPTOR_HANDLE h41s0 = heap41->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE h41s1{ h41s0.ptr + srvInc };
		auto texKeep = makeClearedGameTex(kGray);
		auto texCancel = makeClearedGameTex(kGray);
		ID3D12Resource *rawKeep = DX12WrapperRuntimeUtils::UnwrapResource(texKeep.Get());
		ID3D12Resource *rawCancel = DX12WrapperRuntimeUtils::UnwrapResource(texCancel.Get());
		ctx.wrappedDevice->CreateShaderResourceView(texKeep.Get(), &srvDesc, h41s0);
		ctx.wrappedDevice->CreateShaderResourceView(texCancel.Get(), &srvDesc, h41s1);
		const D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{ cbBuf->GetGPUVirtualAddress(), 256 };
		ctx.wrappedDevice->CreateConstantBufferView(&cbvDesc, h41s1);
		ctx.wrappedDevice->CreateShaderResourceView(manySlotsTex.Get(), &srvDesc, h41s1);

		H8Require(DX12CacheTextureHash(rawKeep, kHashGreen, &td, "pr35_h41_green"), "PR35-4 heap41 keep hash");
		H8Require(DX12CacheTextureHash(rawCancel, kHashRed, &td, "pr35_h41_cancel_red"), "PR35-4 heap41 cancel hash");
		H8Require(sampleCpuSrvPixel(h41s0) == 0xff00ff00u,
			"PR35-4 heap #41 pending slot rewritten to green after 40 transient heaps");
		H8Require(sampleCpuSrvPixel(h41s1) != 0xff0000ffu,
			"PR35-4 heap #41 overwritten slot was NOT clobbered by cancelled pending texture");
	}

	// 5. F10 reload disabling static texture replacements clears pending entries.
	{
		auto texPending = makeClearedGameTex(kGray);
		ID3D12Resource *rawPending = DX12WrapperRuntimeUtils::UnwrapResource(texPending.Get());
		const D3D12_RESOURCE_DESC td = rawPending->GetDesc();
		ctx.wrappedDevice->CreateShaderResourceView(texPending.Get(), &srvDesc, cpuSlot(4));

		const auto emptyIni = dir / L"empty.ini";
		WriteH8TextFile(emptyIni, "[Constants]\n");
		LoadH8Ini(emptyIni, "PR35-5 reload empty ini disabling static texture replacements");
		DX12HotPathState::Update();
		H8Require(!DX12HasStaticTextureReplacements(), "PR35-5 static texture replacements disabled after reload");

		H8Require(DX12CacheTextureHash(rawPending, kHashRed, &td, "pr35_after_disable"), "PR35-5 publish hash after disable");
		H8Require(sampleCpuSrvPixel(cpuSlot(4)) != 0xff0000ffu,
			"PR35-5 slot recorded before disable reload was NOT rewritten after reload");
	}

	ctx.WaitIdle();
	DX12StageGates::requested.store(prevGateReq, std::memory_order_relaxed);
	DX12StageGates::effective.store(prevGateEff, std::memory_order_relaxed);

	ctx.DumpDebugMessages();
	H8Require(ctx.debugErrorCount == 0, "PR35 WARP regression test had 0 D3D12 Debug Layer errors");

	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-pr35-pending-srv-and-audit-fixes\n");
}

void TestPr36AuditFixes(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	const auto dir = std::filesystem::temp_directory_path() /
		(L"pb_dx12_pr36_audit_fixes_" + std::to_wstring(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	H8GpuContext ctx(device);
	const uint64_t prevGateReq = DX12StageGates::requested.load(std::memory_order_relaxed);
	const uint64_t prevGateEff = DX12StageGates::effective.load(std::memory_order_relaxed);

	// 1. Consumer draw observing multi-res copy_desc RT switch on a fixed-size caller RT
	//    must NOT bind a stale cached variant when a separate producer switches variants,
	//    and must hit IndependentDrawCache once both variants are warm.
	//    Also verify concurrent duplicate-spec Save deduplicates without bloating the pool.
	{
		const auto makeIb = [&](uint16_t a, uint16_t b, uint16_t c, UINT extraBytes,
			ComPtr<ID3D12Resource> &bufOut, D3D12_INDEX_BUFFER_VIEW &viewOut) -> uint32_t {
			const UINT sz = 12u + extraBytes;
			D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
			D3D12_RESOURCE_DESC rd{};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			rd.Width = (sz + 255u) & ~255u;
			rd.Height = 1;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.SampleDesc.Count = 1;
			rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&bufOut)), "PR36 create IB");
			void *mapped = nullptr;
			D3D12_RANGE noRead{};
			H8CheckHr(bufOut->Map(0, &noRead, &mapped), "PR36 map IB");
			const uint16_t idx[6] = { a, b, c, a, b, c };
			std::memset(mapped, 0, static_cast<size_t>(rd.Width));
			std::memcpy(mapped, idx, sizeof(idx));
			bufOut->Unmap(0, nullptr);
			viewOut = { bufOut->GetGPUVirtualAddress(), sz, DXGI_FORMAT_R16_UINT };
			return DX12HashIaBufferContentView(viewOut.BufferLocation, viewOut.SizeInBytes, 0, viewOut.Format, 0);
		};

		ComPtr<ID3D12Resource> ibProdBuf, ibConsBuf;
		D3D12_INDEX_BUFFER_VIEW ibProdView{}, ibConsView{};
		const uint32_t hProd = makeIb(0, 1, 2, 0, ibProdBuf, ibProdView);
		const uint32_t hCons = makeIb(3, 4, 5, 256, ibConsBuf, ibConsView);
		H8Require(hProd != hCons, "PR36 producer and consumer IB hashes are distinct");

		const auto dummyDds = dir / L"pr36_dummy.dds";
		WriteH8SinglePixelDds(dummyDds, 0xff112233u);

		char iniBuf[4096];
		std::snprintf(iniBuf, sizeof(iniBuf),
			"[ResourceGlowRT]\n"
			"[ResourceStaticDummy]\n"
			"filename = pr36_dummy.dds\n"
			"[TextureOverrideStaticDummy]\n"
			"hash = 36000001\n"
			"this = ResourceStaticDummy\n"
			"[TextureOverrideGlowProducer]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"handling = skip\n"
			"if ResourceGlowRT->width != o0->width || ResourceGlowRT->height != o0->height\n"
			"  ResourceGlowRT = copy_desc o0\n"
			"endif\n"
			"drawindexed = 6, 0, 0\n"
			"[TextureOverrideGlowConsumer]\n"
			"hash = %08x\n"
			"match_indexed_draw = 1\n"
			"match_first_index = 0\n"
			"match_index_count = 6\n"
			"handling = skip\n"
			"o0 = ResourceGlowRT\n"
			"drawindexed = 6, 0, 0\n"
			"o0 = caller\n"
			"clear = ResourceGlowRT 0.1 0.2 0.3 1.0\n",
			hProd, hCons);
		const auto iniPath = dir / L"pr36_audit.ini";
		WriteH8TextFile(iniPath, iniBuf);
		LoadH8Ini(iniPath, "PR36 load audit ini");
		DX12HotPathState::Update();

		auto callerRt4 = CreateH8Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		auto callerRt8 = CreateH8Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		auto callerRt16 = CreateH8Texture2D(ctx.wrappedDevice.Get(), 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H8CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "PR36 RTV heap");
		const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv4 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv8{ rtv4.ptr + rtvInc };
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv16{ rtv4.ptr + rtvInc * 2u };
		ctx.wrappedDevice->CreateRenderTargetView(callerRt4.Get(), nullptr, rtv4);
		ctx.wrappedDevice->CreateRenderTargetView(callerRt8.Get(), nullptr, rtv8);
		ctx.wrappedDevice->CreateRenderTargetView(callerRt16.Get(), nullptr, rtv16);

		ctx.Reset();
		ID3D12GraphicsCommandList *nativeCl =
			static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(ctx.list.Get()));
		DX12SimulateContext *runtime = DX12CommandListRuntime::GetStatePtrFast(nativeCl);
		H8Require(runtime != nullptr, "PR36 runtime state exists");
		const auto drawCall = DX12IaDrawInvocation::ForDrawIndexedInstanced(6, 1, 0, 0, 0).Parameters();

		// Producer activates 4x4 variant, consumer runs on fixed 16x16 RT.
		ctx.list->IASetIndexBuffer(&ibProdView);
		ctx.list->OMSetRenderTargets(1, &rtv4, FALSE, nullptr);
		DX12ModIaReplacement *out = nullptr;
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out) && out != nullptr,
			"PR36-1 producer creates 4x4 ResourceGlowRT");
		DX12ModReleaseIndependentDrawTransientRefs();
		ID3D12Resource *const glow4 = DX12GetNamedActiveTextureResource(L"ResourceGlowRT");
		H8Require(glow4 != nullptr && glow4->GetDesc().Width == 4, "PR36-1 glow4 active");

		ctx.list->IASetIndexBuffer(&ibConsView);
		ctx.list->OMSetRenderTargets(1, &rtv16, FALSE, nullptr);
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out) &&
			out && out->draws.size() == 2 &&
			out->draws[0].outputOverride && out->draws[0].outputOverride->rtResources[0].Get() == glow4 &&
			out->draws[1].clearRenderTarget && out->draws[1].clearRenderTarget->resource.Get() == glow4,
			"PR36-1 consumer binds and clears glow4 on fixed 16x16 caller RT");
		DX12ModReleaseIndependentDrawTransientRefs();

		// Producer switches ResourceGlowRT to 8x8 WITHOUT bumping gDynamicRtPayloadVersion.
		const UINT64 rtVerBeforeSwitch = DX12DynamicRtPayloadVersion();
		ctx.list->IASetIndexBuffer(&ibProdView);
		ctx.list->OMSetRenderTargets(1, &rtv8, FALSE, nullptr);
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out) && out != nullptr,
			"PR36-1 producer switches ResourceGlowRT to 8x8");
		DX12ModReleaseIndependentDrawTransientRefs();
		ID3D12Resource *const glow8 = DX12GetNamedActiveTextureResource(L"ResourceGlowRT");
		H8Require(glow8 != nullptr && glow8 != glow4 && glow8->GetDesc().Width == 8 &&
			DX12DynamicRtPayloadVersion() == rtVerBeforeSwitch,
			"PR36-1 glow8 activated in pool without bumping dynamicRtPayloadVersion");

		// Consumer runs again on the SAME fixed 16x16 caller RT: MUST observe glow8, NOT stale glow4!
		ctx.list->IASetIndexBuffer(&ibConsView);
		ctx.list->OMSetRenderTargets(1, &rtv16, FALSE, nullptr);
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out) &&
			out && out->draws.size() == 2 &&
			out->draws[0].outputOverride && out->draws[0].outputOverride->rtResources[0].Get() == glow8 &&
			out->draws[1].clearRenderTarget && out->draws[1].clearRenderTarget->resource.Get() == glow8,
			"PR36-1 consumer detects active copy_desc variant switch and binds glow8 instead of stale glow4");
		DX12ModReleaseIndependentDrawTransientRefs();

		// Producer switches back to 4x4; consumer hits its cached glow4 variant with 0 stores!
		ctx.list->IASetIndexBuffer(&ibProdView);
		ctx.list->OMSetRenderTargets(1, &rtv4, FALSE, nullptr);
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out) && out != nullptr,
			"PR36-1 producer switches back to glow4");
		DX12ModReleaseIndependentDrawTransientRefs();

		const auto mBeforeConsHit = DX12PerfDiag::Counts::ReadMetrics(false);
		ctx.list->IASetIndexBuffer(&ibConsView);
		ctx.list->OMSetRenderTargets(1, &rtv16, FALSE, nullptr);
		H8Require(DX12ModPrepareIndependentIndexedDraw(nativeCl, *runtime, drawCall, out) &&
			out && out->draws.size() == 2 &&
			out->draws[0].outputOverride && out->draws[0].outputOverride->rtResources[0].Get() == glow4 &&
			out->draws[1].clearRenderTarget && out->draws[1].clearRenderTarget->resource.Get() == glow4,
			"PR36-1 consumer hits cached glow4 variant cleanly");
		DX12ModReleaseIndependentDrawTransientRefs();
		const auto mAfterConsHit = DX12PerfDiag::Counts::ReadMetrics(false);
		H8Require(mAfterConsHit[DX12PerfDiag::Counts::IndependentHits] ==
				mBeforeConsHit[DX12PerfDiag::Counts::IndependentHits] + 1 &&
			mAfterConsHit[DX12PerfDiag::Counts::IndependentStores] ==
				mBeforeConsHit[DX12PerfDiag::Counts::IndependentStores],
			"PR36-1 consumer achieved warm IndependentDrawCache hit on variant return");

		// 2. Duplicate-spec Save deduplication: saving a fresh copy_desc view with identical 4x4 desc
		//    must replace the existing 4x4 variant in-place, bump dynamicRtPayloadVersion, and keep count == 2.
		{
			auto dupTex = CreateH8Texture2D(device, 4, 4, DXGI_FORMAT_R8G8B8A8_TYPELESS,
				D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, DX12ModTextureReadState);
			D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			ComPtr<ID3D12DescriptorHeap> dupHeap;
			H8CheckHr(device->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&dupHeap)), "PR36-2 dup SRV heap");
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(dupTex.Get(), &srvDesc, dupHeap->GetCPUDescriptorHandleForHeapStart());
			auto dupView = std::make_shared<DX12TextureView>(device, dupTex.Get(), srvDesc, dupHeap.Get(), 0);
			dupView->isCopyDescTexture = true;

			const UINT64 rtVerBeforeDup = DX12DynamicRtPayloadVersion();
			H8Require(DX12DrawTextureCaptureUtils::Save(L"ResourceGlowRT", dupView, DX12ModGetReloadGenerationFast()),
				"PR36-2 save duplicate-spec copy_desc view");
			size_t variantCount = 0;
			{
				AcquireSRWLockShared(&gModLock);
				const auto it = gLoadedResources.find(L"ResourceGlowRT");
				if (it != gLoadedResources.end())
					variantCount = it->second.copyDescVariants.size();
				ReleaseSRWLockShared(&gModLock);
			}
			H8Require(variantCount == 2 &&
				DX12GetNamedActiveTextureResource(L"ResourceGlowRT") == dupTex.Get() &&
				DX12DynamicRtPayloadVersion() > rtVerBeforeDup,
				"PR36-2 concurrent same-spec copy_desc Save deduplicated in-place and bumped dynamicRtPayloadVersion");
		}

		// 3. Async readback eager hashing must still hash BC5 normal maps and Texture2DArray
		//    when static texture replacements are enabled (preserving H8-09 & PR #31).
		{
			H8Require(DX12HasStaticTextureReplacements(), "PR36-3 static texture replacements active");
			const auto uploadAndVerifyHash = [&](const D3D12_RESOURCE_DESC &texDesc, const char *label) {
				D3D12_HEAP_PROPERTIES defHp{ D3D12_HEAP_TYPE_DEFAULT };
				ComPtr<ID3D12Resource> dstTex;
				H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &texDesc,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dstTex)), label);
				D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
				UINT numRows = 0;
				UINT64 rowBytes = 0, totalBytes = 0;
				device->GetCopyableFootprints(&texDesc, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);
				D3D12_HEAP_PROPERTIES upHp{ D3D12_HEAP_TYPE_UPLOAD };
				D3D12_RESOURCE_DESC upDesc{};
				upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				upDesc.Width = (totalBytes + 255ull) & ~255ull;
				upDesc.Height = 1;
				upDesc.DepthOrArraySize = 1;
				upDesc.MipLevels = 1;
				upDesc.SampleDesc.Count = 1;
				upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				ComPtr<ID3D12Resource> upBuf;
				H8CheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &upDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf)), label);
				void *mapped = nullptr;
				D3D12_RANGE noRead{};
				H8CheckHr(upBuf->Map(0, &noRead, &mapped), label);
				std::memset(mapped, 0x5Au, static_cast<size_t>(totalBytes));
				upBuf->Unmap(0, nullptr);

				D3D12_TEXTURE_COPY_LOCATION dstLoc{};
				dstLoc.pResource = dstTex.Get();
				dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				dstLoc.SubresourceIndex = 0;
				D3D12_TEXTURE_COPY_LOCATION srcLoc{};
				srcLoc.pResource = upBuf.Get();
				srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				srcLoc.PlacedFootprint = fp;
				ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
				H8CheckHr(ctx.list->Close(), label);
				ID3D12CommandList *lists[] = { ctx.list.Get() };
				ctx.queue->ExecuteCommandLists(1, lists);
				ctx.WaitIdle();
				DX12ReadbackPublishReady();
				ID3D12Resource *rawDst = DX12WrapperRuntimeUtils::UnwrapResource(dstTex.Get());
				H8Require(DX12HasCachedTextureHash(rawDst), label);
				ctx.Reset();
			};

			D3D12_RESOURCE_DESC bc5Desc{};
			bc5Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			bc5Desc.Width = 16;
			bc5Desc.Height = 16;
			bc5Desc.DepthOrArraySize = 1;
			bc5Desc.MipLevels = 1;
			bc5Desc.Format = DXGI_FORMAT_BC5_UNORM;
			bc5Desc.SampleDesc.Count = 1;
			uploadAndVerifyHash(bc5Desc, "PR36-3 BC5_UNORM normal map eagerly hashed under static texture replacements");

			D3D12_RESOURCE_DESC arrDesc = bc5Desc;
			arrDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			arrDesc.DepthOrArraySize = 2;
			uploadAndVerifyHash(arrDesc, "PR36-3 Texture2DArray eagerly hashed under static texture replacements");
		}

		// 4. GetCurrentComputeAll root-constant TLS cache isolation under preferRuntimeSnapshot:
		//    calling with constants == nullptr on CL2 after CL1 cached constants must NOT poison
		//    a subsequent call with constants != nullptr on CL2.
		ComPtr<ID3D12RootSignature> csRs;
		{
			const auto csIniPath = dir / L"pr36_compute.ini";
			WriteH8TextFile(csIniPath,
				"[ResourcePreSkinVb]\n"
				"type = Buffer\n"
				"stride = 16\n"
				"data = 00000000000000000000000000000000\n"
				"[ShaderOverridePreSkinCs]\n"
				"hash = 3600000300000001\n"
				"cs-cb0 = ResourcePreSkinVb\n");
			LoadH8Ini(csIniPath, "PR36-4 load compute preskin ini");
			DX12HotPathState::Update();
			H8Require((DX12ModGetHotPathFlags() & DX12_MOD_HOT_DISPATCH_BINDINGS) != 0,
				"PR36-4 dispatch bindings active");

			D3D12_ROOT_PARAMETER csParam{};
			csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			csParam.Constants = { 0, 0, 2 };
			csParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			ComPtr<ID3DBlob> csSigBlob, csSigErr;
			H8CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csSigBlob, &csSigErr),
				"PR36-4 ser compute RS");
			H8CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csSigBlob->GetBufferPointer(), csSigBlob->GetBufferSize(),
				IID_PPV_ARGS(&csRs)), "PR36-4 create compute RS");

			ComPtr<ID3D12CommandAllocator> alloc2;
			ComPtr<ID3D12GraphicsCommandList> list2;
			H8CheckHr(ctx.wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2)),
				"PR36-4 alloc2");
			H8CheckHr(ctx.wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr,
				IID_PPV_ARGS(&list2)), "PR36-4 list2");
			ID3D12GraphicsCommandList *nativeCl2 =
				static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list2.Get()));
			DX12SimulateContext *runtime2 = DX12CommandListRuntime::GetStatePtrFast(nativeCl2);
			H8Require(runtime2 && !DX12CommandListRuntime::GetTrackingState(runtime2).trackBindings,
				"PR36-4 exercises preferRuntimeSnapshot fast path");

			const UINT vals1[2] = { 0x11223344u, 0x55667788u };
			const UINT vals2[2] = { 0xAABBCCDDu, 0xEEFF0011u };
			ctx.list->SetComputeRootSignature(csRs.Get());
			ctx.list->SetComputeRoot32BitConstants(0, 2, vals1, 0);
			list2->SetComputeRootSignature(csRs.Get());
			list2->SetComputeRoot32BitConstants(0, 2, vals2, 0);

			std::vector<DX12CurrentComputeUavBinding> uavs, srvs, cbvs;
			std::vector<DX12CurrentRootConstants> c1, c2;
			DX12BindingTracker::GetCurrentComputeAll(nativeCl, &uavs, &srvs, &cbvs, &c1);
			H8Require(c1.size() == 1 && c1[0].values[0] == vals1[0] && c1[0].values[1] == vals1[1],
				"PR36-4 CL1 root constants captured");

			// Call CL2 with constants == nullptr first, then with constants != nullptr.
			DX12BindingTracker::GetCurrentComputeAll(nativeCl2, &uavs, &srvs, &cbvs, nullptr);
			DX12BindingTracker::GetCurrentComputeAll(nativeCl2, &uavs, &srvs, &cbvs, &c2);
			H8Require(c2.size() == 1 && c2[0].values[0] == vals2[0] && c2[0].values[1] == vals2[1],
				"PR36-4 CL2 root constants NOT poisoned by earlier constants==nullptr query or CL1 snapshot");
			H8CheckHr(list2->Close(), "PR36-4 close list2");
		}

		// 5. Active namespace preload shutdown stays shut down until explicitly re-enabled,
		//    and failed scheduling does not permanently latch gPreSkinNamespacePreloadQueued.
		{
			DX12ShutdownActiveNamespacePreload();
			gPreSkinNamespacePreloadQueued[7].store(0, std::memory_order_relaxed);
			DX12ModScheduleActiveNamespacePreload(device, 7, L"NonExistentNs", DX12ModGetReloadGenerationFast());
			H8Require(gPreSkinNamespacePreloadQueued[7].load(std::memory_order_acquire) == 0,
				"PR36-5 scheduling after shutdown does not latch preload flag or recreate work");
			DX12SetAuditActiveNamespacePreloadEnabled(true);
			DX12ModScheduleActiveNamespacePreload(device, 7, L"NonExistentNs", DX12ModGetReloadGenerationFast());
			DX12WaitActiveNamespacePreloadForAudit();
			DX12SetAuditActiveNamespacePreloadEnabled(false);
			DX12ShutdownActiveNamespacePreload();
		}

		H8CheckHr(ctx.list->Close(), "PR36 close list");
		ctx.WaitIdle();
	}

	DX12StageGates::requested.store(prevGateReq, std::memory_order_relaxed);
	DX12StageGates::effective.store(prevGateEff, std::memory_order_relaxed);
	ctx.DumpDebugMessages();
	H8Require(ctx.debugErrorCount == 0, "PR36 WARP regression test had 0 D3D12 Debug Layer errors");

	std::filesystem::remove_all(dir, ec);
	std::printf("PASS parity-pr36-audit-fixes\n");
}

} // namespace

bool RunDx12ParityH8AuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--pr36-audit-fixes") == 0) {
		TestPr36AuditFixes(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--pr35-pending-srv-and-audit-fixes") == 0) {
		TestPr35PendingSrvAndAuditFixes(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--pr34-indep-cache-parser-and-audit-fixes") == 0) {
		TestPr34IndepCacheParserAndAuditFixes(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--pr33-cbv-snapshot-and-preskin-suppress") == 0) {
		TestPr33CbvSnapshotAndPreSkinSuppress(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-01-critical-memory-lock-crash-hud") == 0) {
		TestH801CriticalMemoryLockCrashHudParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-02-ssmt-overlay-language-reshade-swapchain") == 0) {
		TestH802SsmtOverlayLanguageReshadeSwapChainParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-03-dxgi-device-proxy-ini-parser") == 0) {
		TestH803DxgiDeviceProxyIniParserParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-04-expressions-constants-keys-presets") == 0) {
		TestH804ExpressionsConstantsKeysPresetsParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-05-commandlist-vm-fastpaths-locals-aborts") == 0) {
		TestH805CommandListVmFastPathsLocalsAbortsParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-06-present-clear-key-indirect-callbacks") == 0) {
		TestH806PresentClearKeyIndirectCallbacksParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-07-shaders-customshader-regex-decompiler") == 0) {
		TestH807ShadersCustomShaderRegexDecompilerParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-08-pools-copy-ref-clear-dump-store") == 0) {
		TestH808PoolsCopyRefClearDumpStoreParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-09-texture-override-region-dhash-tracking") == 0) {
		TestH809TextureOverrideRegionDHashTrackingParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h8-10-hunting-frame-analysis-mcp") == 0) {
		TestH810HuntingFrameAnalysisMcpParity(factory, device);
		return true;
	}
	return false;
}

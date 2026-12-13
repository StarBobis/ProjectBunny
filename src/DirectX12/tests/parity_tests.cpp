#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "ModRuntime/DX12ClearCommandLists.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

void ParityRequire(bool ok, const char *message)
{
	if (!ok) {
		std::fprintf(stderr, "FAIL parity: %s\n", message ? message : "(null)");
		throw std::runtime_error(message ? message : "parity assertion failed");
	}
}

void ParityCheckHr(HRESULT hr, const char *message)
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "FAIL parity hr=0x%08lx: %s\n",
			static_cast<unsigned long>(hr), message ? message : "(null)");
		throw std::runtime_error(message ? message : "HRESULT failure");
	}
}

std::filesystem::path CreateParityTempDir(const wchar_t *prefix)
{
	const auto dir = std::filesystem::current_path() /
		(std::wstring(prefix) + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	ParityRequire(!ec, "create parity fixture directory");
	return dir;
}

class ParityGpuContext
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

	explicit ParityGpuContext(ID3D12Device *device)
		: nativeDevice(device)
	{
		ComPtr<ID3D12Device> raw = device;
		void *ptr = raw.Detach();
		ParityRequire(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap D3D12 device");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		ParityCheckHr(wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "create direct queue");
		ParityCheckHr(wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
			"create command allocator");
		ParityCheckHr(wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(&list)), "create command list");
		ParityCheckHr(list->Close(), "close initial command list");
		ParityCheckHr(wrappedDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		ParityRequire(fenceEvent != nullptr, "create fence event");
	}

	~ParityGpuContext()
	{
		if (fenceEvent)
			CloseHandle(fenceEvent);
	}

	void Reset()
	{
		ParityCheckHr(allocator->Reset(), "reset allocator");
		ParityCheckHr(list->Reset(allocator.Get(), nullptr), "reset command list");
	}

	void SubmitAndWait()
	{
		ParityCheckHr(list->Close(), "close command list");
		ID3D12CommandList *rawList = list.Get();
		queue->ExecuteCommandLists(1, &rawList);
		++fenceValue;
		ParityCheckHr(queue->Signal(fence.Get(), fenceValue), "signal fence");
		if (fence->GetCompletedValue() < fenceValue) {
			ParityCheckHr(fence->SetEventOnCompletion(fenceValue, fenceEvent), "set fence event");
			ParityRequire(WaitForSingleObject(fenceEvent, 15000) == WAIT_OBJECT_0, "wait for GPU fence");
		}
	}
};

ComPtr<ID3DBlob> CompileHlsl(const char *source, const char *entry, const char *target)
{
	ComPtr<ID3DBlob> code, errors;
	const HRESULT hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr,
		entry, target, 0, 0, &code, &errors);
	if (FAILED(hr)) {
		if (errors)
			std::fprintf(stderr, "HLSL error: %.*s\n",
				static_cast<int>(errors->GetBufferSize()), static_cast<const char *>(errors->GetBufferPointer()));
		ParityCheckHr(hr, "compile HLSL test shader");
	}
	return code;
}

std::array<uint8_t, 4> ReadTexturePixel(
	ParityGpuContext &ctx,
	ID3D12Resource *texture,
	D3D12_RESOURCE_STATES currentState,
	UINT x,
	UINT y)
{
	const D3D12_RESOURCE_DESC desc = texture->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT numRows = 0;
	UINT64 rowSize = 0, totalBytes = 0;
	ctx.nativeDevice->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalBytes);

	D3D12_HEAP_PROPERTIES rbHeap{};
	rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = totalBytes;
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> readback;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)),
		"create readback buffer");

	ctx.Reset();
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER toCopy{};
		toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toCopy.Transition = { texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, currentState, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &toCopy);
	}
	D3D12_TEXTURE_COPY_LOCATION dst{};
	dst.pResource = readback.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = footprint;
	D3D12_TEXTURE_COPY_LOCATION src{};
	src.pResource = texture;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	src.SubresourceIndex = 0;
	ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER back{};
		back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		back.Transition = { texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, currentState };
		ctx.list->ResourceBarrier(1, &back);
	}
	ctx.SubmitAndWait();

	void *mapped = nullptr;
	ParityCheckHr(readback->Map(0, nullptr, &mapped), "map texture readback");
	const auto *bytes = static_cast<const uint8_t *>(mapped) + footprint.Offset +
		static_cast<size_t>(y) * footprint.Footprint.RowPitch + static_cast<size_t>(x) * 4;
	std::array<uint8_t, 4> pixel{ bytes[0], bytes[1], bytes[2], bytes[3] };
	readback->Unmap(0, nullptr);
	return pixel;
}

uint32_t ReadBufferUint(ParityGpuContext &ctx, ID3D12Resource *buffer, D3D12_RESOURCE_STATES currentState)
{
	D3D12_HEAP_PROPERTIES rbHeap{};
	rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = 256;
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> readback;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)),
		"create buffer readback");

	ctx.Reset();
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER toCopy{};
		toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toCopy.Transition = { buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, currentState, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &toCopy);
	}
	ctx.list->CopyBufferRegion(readback.Get(), 0, buffer, 0, sizeof(uint32_t));
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER back{};
		back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		back.Transition = { buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, currentState };
		ctx.list->ResourceBarrier(1, &back);
	}
	ctx.SubmitAndWait();

	void *mapped = nullptr;
	ParityCheckHr(readback->Map(0, nullptr, &mapped), "map buffer readback");
	uint32_t value = 0;
	std::memcpy(&value, mapped, sizeof(value));
	readback->Unmap(0, nullptr);
	return value;
}

std::string HexHash16(uint64_t hash)
{
	char buf[32]{};
	std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(hash));
	return buf;
}

void TestClearEventsBuiltInsAndOverlay(ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	ParityGpuContext ctx(device);
	const auto dir = CreateParityTempDir(L"f3-clear-builtin-");
	const auto root = dir / L"d3dx.ini";

	// --- Part 1: Clear events (RTV, DSV, UAV Uint, UAV Float) ---
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC rtDesc{};
	rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rtDesc.Width = 16;
	rtDesc.Height = 16;
	rtDesc.DepthOrArraySize = 1;
	rtDesc.MipLevels = 1;
	rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtDesc.SampleDesc.Count = 1;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rtTex;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)),
		"create 16x16 RTV texture");

	D3D12_RESOURCE_DESC dsDesc = rtDesc;
	dsDesc.Format = DXGI_FORMAT_D32_FLOAT;
	dsDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> dsTex;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &dsDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&dsTex)),
		"create 16x16 DSV texture");

	D3D12_RESOURCE_DESC uavBufDesc{};
	uavBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	uavBufDesc.Width = 256;
	uavBufDesc.Height = 1;
	uavBufDesc.DepthOrArraySize = 1;
	uavBufDesc.MipLevels = 1;
	uavBufDesc.SampleDesc.Count = 1;
	uavBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	uavBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> uavUintBuf, uavFloatBuf;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavUintBuf)),
		"create UAV uint buffer");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavFloatBuf)),
		"create UAV float buffer");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC uavCpuHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC uavGpuHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap, uavCpuHeap, uavGpuHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "create DSV heap");
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&uavCpuHeapDesc, IID_PPV_ARGS(&uavCpuHeap)), "create UAV CPU heap");
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&uavGpuHeapDesc, IID_PPV_ARGS(&uavGpuHeap)), "create UAV GPU heap");

	const auto rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const auto dsvHandle = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	const UINT uavStride = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const auto uavUintCpu = uavCpuHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE uavFloatCpu{ uavUintCpu.ptr + uavStride };
	const auto uavUintGpu = uavGpuHeap->GetGPUDescriptorHandleForHeapStart();
	const D3D12_GPU_DESCRIPTOR_HANDLE uavFloatGpu{ uavUintGpu.ptr + uavStride };

	ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvHandle);
	ctx.wrappedDevice->CreateDepthStencilView(dsTex.Get(), nullptr, dsvHandle);

	D3D12_UNORDERED_ACCESS_VIEW_DESC uavUintDesc{};
	uavUintDesc.Format = DXGI_FORMAT_R32_UINT;
	uavUintDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavUintDesc.Buffer = { 0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE };
	ctx.wrappedDevice->CreateUnorderedAccessView(uavUintBuf.Get(), nullptr, &uavUintDesc, uavUintCpu);
	ctx.wrappedDevice->CreateUnorderedAccessView(uavUintBuf.Get(), nullptr, &uavUintDesc,
		uavGpuHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_UNORDERED_ACCESS_VIEW_DESC uavFloatDesc = uavUintDesc;
	uavFloatDesc.Format = DXGI_FORMAT_R32_FLOAT;
	ctx.wrappedDevice->CreateUnorderedAccessView(uavFloatBuf.Get(), nullptr, &uavFloatDesc, uavFloatCpu);
	ctx.wrappedDevice->CreateUnorderedAccessView(uavFloatBuf.Get(), nullptr, &uavFloatDesc,
		D3D12_CPU_DESCRIPTOR_HANDLE{ uavGpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + uavStride });

	std::ofstream(root) <<
		"[Constants]\n"
		"global $skip_rtv = 0\n"
		"global $skip_uav_u = 0\n"
		"global $rtv_pre = 0\n"
		"global $rtv_post = 0\n"
		"global $rtv_matched = 0\n"
		"global $dsv_pre = 0\n"
		"global $dsv_post = 0\n"
		"global $uav_u_pre = 0\n"
		"global $uav_u_post = 0\n"
		"global $uav_f_pre = 0\n"
		"global $uav_f_after_abort = 0\n"
		"global $uav_f_post = 0\n"
		"[TextureOverrideClearRt16]\n"
		"match_type = Texture2D\n"
		"match_width = 16\n"
		"match_height = 16\n"
		"match_bind_flags = +render_target\n"
		"$rtv_matched = $rtv_matched + 1\n"
		"[ClearRenderTargetView]\n"
		"local $tag = 77\n"
		"$rtv_pre = $rtv_pre + 1\n"
		"CheckTextureOverride = this\n"
		"if $skip_rtv\n"
		"  handling = skip\n"
		"endif\n"
		"post $rtv_post = $tag\n"
		"[ClearDepthStencilView]\n"
		"local $dtag = 33\n"
		"$dsv_pre = $dsv_pre + 1\n"
		"post $dsv_post = $dtag\n"
		"[ClearUnorderedAccessViewUint]\n"
		"local $utag = 55\n"
		"$uav_u_pre = $uav_u_pre + 1\n"
		"if $skip_uav_u\n"
		"  handling = skip\n"
		"endif\n"
		"post $uav_u_post = $utag\n"
		"[ClearUnorderedAccessViewFloat]\n"
		"local $ftag = 99\n"
		"$uav_f_pre = $uav_f_pre + 1\n"
		"pre handling = abort\n"
		"$uav_f_after_abort = 1\n"
		"post $uav_f_post = $ftag\n";

	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load Clear event INI");
	DX12HotPathState::Update();
	ParityRequire(DX12HasActiveClearEvent(DX12ClearEventKind::RenderTargetView) &&
		DX12HasActiveClearEvent(DX12ClearEventKind::DepthStencilView) &&
		DX12HasActiveClearEvent(DX12ClearEventKind::UnorderedAccessViewUint) &&
		DX12HasActiveClearEvent(DX12ClearEventKind::UnorderedAccessViewFloat),
		"all 4 clear event mask bits active");

	Vm::State vm;
	// First clear: allow RTV to clear to BLUE (0, 0, 1, 1) and UAV uint to 0x11223344
	ctx.Reset();
	ID3D12DescriptorHeap *gpuHeaps[] = { uavGpuHeap.Get() };
	ctx.list->SetDescriptorHeaps(1, gpuHeaps);
	const float blue[4] = { 0.f, 0.f, 1.f, 1.f };
	ctx.list->ClearRenderTargetView(rtvHandle, blue, 0, nullptr);
	ctx.list->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
	const UINT initUint[4] = { 0x11223344u, 0, 0, 0 };
	ctx.list->ClearUnorderedAccessViewUint(uavUintGpu, uavUintCpu, uavUintBuf.Get(), initUint, 0, nullptr);
	const float initFloat[4] = { 2.5f, 0.f, 0.f, 0.f };
	ctx.list->ClearUnorderedAccessViewFloat(uavFloatGpu, uavFloatCpu, uavFloatBuf.Get(), initFloat, 0, nullptr);
	ctx.SubmitAndWait();

	ParityRequire(vm.Evaluate(L"$rtv_pre") == 1 && vm.Evaluate(L"$rtv_post") == 77 && vm.Evaluate(L"$rtv_matched") == 1,
		"ClearRenderTargetView ran pre/post, preserved locals, and matched CheckTextureOverride = this");
	ParityRequire(vm.Evaluate(L"$dsv_pre") == 1 && vm.Evaluate(L"$dsv_post") == 33,
		"ClearDepthStencilView ran pre/post and preserved locals");
	ParityRequire(vm.Evaluate(L"$uav_u_pre") == 1 && vm.Evaluate(L"$uav_u_post") == 55,
		"ClearUnorderedAccessViewUint ran pre/post and preserved locals");
	ParityRequire(vm.Evaluate(L"$uav_f_pre") == 1 && vm.Evaluate(L"$uav_f_after_abort") == 0 && vm.Evaluate(L"$uav_f_post") == 99,
		"ClearUnorderedAccessViewFloat honored pre handling=abort and still ran post");

	const auto pxBlue = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(pxBlue[0] == 0 && pxBlue[1] == 0 && pxBlue[2] == 255, "unskipped ClearRenderTargetView wrote blue");
	ParityRequire(ReadBufferUint(ctx, uavUintBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == 0x11223344u,
		"unskipped ClearUnorderedAccessViewUint wrote 0x11223344");
	const uint32_t floatBits = ReadBufferUint(ctx, uavFloatBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	float readFloat = 0.f;
	std::memcpy(&readFloat, &floatBits, sizeof(readFloat));
	ParityRequire(readFloat == 2.5f, "ClearUnorderedAccessViewFloat wrote 2.5f");

	// Second clear: enable handling = skip on RTV and UAV uint!
	Vm::SetGlobal(L"$skip_rtv", 1.0);
	Vm::SetGlobal(L"$skip_uav_u", 1.0);
	ctx.Reset();
	ctx.list->SetDescriptorHeaps(1, gpuHeaps);
	const float red[4] = { 1.f, 0.f, 0.f, 1.f };
	ctx.list->ClearRenderTargetView(rtvHandle, red, 0, nullptr);
	const UINT overwriteUint[4] = { 0xAABBCCDDu, 0, 0, 0 };
	ctx.list->ClearUnorderedAccessViewUint(uavUintGpu, uavUintCpu, uavUintBuf.Get(), overwriteUint, 0, nullptr);
	ctx.SubmitAndWait();

	const auto pxStillBlue = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(pxStillBlue[0] == 0 && pxStillBlue[1] == 0 && pxStillBlue[2] == 255,
		"handling=skip in ClearRenderTargetView prevented red clear");
	ParityRequire(ReadBufferUint(ctx, uavUintBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == 0x11223344u,
		"handling=skip in ClearUnorderedAccessViewUint preserved 0x11223344");

	// --- Part 2: Built-in sections (DisableScissorClipping, EnableScissorClipping, UnbindAllRenderTargets) ---
	const char *vsSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
		"  return float4(p, 0.0, 1.0);\n"
		"}\n";
	const char *psGreenSrc = "float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n";
	const char *psBlueSrc  = "float4 main() : SV_Target { return float4(0.0, 0.0, 1.0, 1.0); }\n";
	const auto vsBlob = CompileHlsl(vsSrc, "main", "vs_5_0");
	const auto psGreenBlob = CompileHlsl(psGreenSrc, "main", "ps_5_0");
	const auto psBlueBlob = CompileHlsl(psBlueSrc, "main", "ps_5_0");
	const uint64_t psGreenHash = DX12ModHashShaderBytecode(psGreenBlob->GetBufferPointer(), psGreenBlob->GetBufferSize());
	const uint64_t psBlueHash = DX12ModHashShaderBytecode(psBlueBlob->GetBufferPointer(), psBlueBlob->GetBufferSize());

	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr),
		"serialize empty root signature");
	ComPtr<ID3D12RootSignature> rootSig;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&rootSig)), "create empty root signature");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = rootSig.Get();
	psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	psoDesc.PS = { psGreenBlob->GetBufferPointer(), psGreenBlob->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoGreen, psoBlue;
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoGreen)), "create green PSO");
	psoDesc.PS = { psBlueBlob->GetBufferPointer(), psBlueBlob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoBlue)), "create blue PSO");

	// Verify built-in sections are automatically injected and DisableScissorClipping works on real WARP GPU!
	std::ofstream(root) <<
		"[ShaderOverrideDisableScissor]\n"
		"hash = " << HexHash16(psGreenHash) << "\n"
		"run = BuiltInCustomShaderDisableScissorClipping\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load DisableScissorClipping INI");
	DX12HotPathState::Update();
	ParityRequire(gDX12ActiveClearEventMask.load(std::memory_order_acquire) == 0,
		"reload without Clear sections clears active mask");
	ParityRequire(gCommandLists.contains(L"BuiltInCustomShaderDisableScissorClipping") &&
		gCommandLists.contains(L"BuiltInCustomShaderEnableScissorClipping") &&
		gCommandLists.contains(L"BuiltInCommandListUnbindAllRenderTargets"),
		"all 3 DX11 built-in sections are automatically injected");

	const D3D12_VIEWPORT vp{ 0.f, 0.f, 16.f, 16.f, 0.f, 1.f };
	const D3D12_RECT tinyScissor{ 0, 0, 1, 1 };
	const float black[4] = { 0.f, 0.f, 0.f, 1.f };
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rtvHandle, black, 0, nullptr);
	ctx.list->SetGraphicsRootSignature(rootSig.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &tinyScissor);
	// Draw 1 (green, overridden by BuiltInCustomShaderDisableScissorClipping): fills entire 16x16!
	ctx.list->SetPipelineState(psoGreen.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	// Draw 2 (blue, NOT overridden): must still be clipped to {0,0,1,1} (restored scissor rect)!
	ctx.list->SetPipelineState(psoBlue.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.SubmitAndWait();

	const auto pxOrigin = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 0);
	const auto pxCenter = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(pxOrigin[0] == 0 && pxOrigin[1] == 0 && pxOrigin[2] == 255,
		"subsequent unoverridden draw rendered blue inside restored {0,0,1,1} scissor");
	ParityRequire(pxCenter[0] == 0 && pxCenter[1] == 255 && pxCenter[2] == 0,
		"BuiltInCustomShaderDisableScissorClipping disabled scissor for Draw 1 and restored it before Draw 2");

	// Verify BuiltInCommandListUnbindAllRenderTargets unbinds RTV during overridden draw and restores after!
	std::ofstream(root) <<
		"[ShaderOverrideUnbindRt]\n"
		"hash = " << HexHash16(psGreenHash) << "\n"
		"run = BuiltInCommandListUnbindAllRenderTargets\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load UnbindAllRenderTargets INI");
	DX12HotPathState::Update();
	ParityRequire(gDX12CallerOutputGeneration.load(std::memory_order_acquire) != 0,
		"UnbindAllRenderTargets arms caller output tracking");

	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rtvHandle, red, 0, nullptr);
	ctx.list->SetGraphicsRootSignature(rootSig.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	const D3D12_RECT fullScissor{ 0, 0, 16, 16 };
	ctx.list->RSSetScissorRects(1, &fullScissor);
	// Draw 1 (green, RTV unbound -> pixel stays RED!)
	ctx.list->SetPipelineState(psoGreen.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.SubmitAndWait();
	const auto pxUnbound = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(pxUnbound[0] == 255 && pxUnbound[1] == 0 && pxUnbound[2] == 0,
		"BuiltInCommandListUnbindAllRenderTargets prevented green write to RTV");

	// Now draw green (unbound) followed by blue (normal) on the SAME command list -> RTV must be restored for blue!
	ctx.Reset();
	ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rtvHandle, red, 0, nullptr);
	ctx.list->SetGraphicsRootSignature(rootSig.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &fullScissor);
	ctx.list->SetPipelineState(psoGreen.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.list->SetPipelineState(psoBlue.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.SubmitAndWait();
	const auto pxRestored = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(pxRestored[0] == 0 && pxRestored[1] == 0 && pxRestored[2] == 255,
		"caller RTV restored after BuiltInCommandListUnbindAllRenderTargets draw");

	// --- Part 3: special = draw_3dmigoto_overlay ---
	std::ofstream(root) <<
		"[Constants]\n"
		"global $overlay_step = 0\n"
		"[Present]\n"
		"special = draw_3dmigoto_overlay\n"
		"special = unknown_special_ignored\n"
		"$overlay_step = 1\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load special = draw_3dmigoto_overlay INI");
	DX12HotPathState::Update();
	gDX12SuppressedAutoOverlayFrame.store(-1, std::memory_order_release);
	ParityRequire(!DX12IsAutoOverlaySuppressedForCurrentPresent(), "auto overlay not suppressed before Present");
	DX12PresentCall presentCall;
	DX12ModRunPresentPhase(nullptr, presentCall, false);
	ParityRequire(presentCall.overlayDrawn && DX12IsAutoOverlaySuppressedForCurrentPresent() &&
		vm.Evaluate(L"$overlay_step") == 1,
		"special = draw_3dmigoto_overlay marks overlayDrawn and suppresses duplicate auto-overlay");

	// Also verify executor records drawOverlayHere marker on draw-triggered path
	{
		Bunny::CommandListAction overlayAction;
		ParityRequire(Bunny::MigotoCommandListParser::ParseActionFromEntry(
			L"special", L"draw_3dmigoto_overlay", &overlayAction) &&
			overlayAction.kind == Bunny::CommandListActionKind::DrawOverlay,
			"parse special = draw_3dmigoto_overlay");
		Bunny::CommandListAction badAction;
		ParityRequire(!Bunny::MigotoCommandListParser::ParseActionFromEntry(
			L"special", L"not_valid", &badAction),
			"reject unknown special directive");
		DX12IaHashState emptyIa{};
		DX12ModIaReplacement rep;
		DX12CommandListExecutor exec(nullptr, nullptr, emptyIa, {}, &rep);
		std::vector<Bunny::CommandListAction> actions{ overlayAction };
		exec.RunActions(actions, 0, false, nullptr);
		ParityRequire(rep.customElementRecords.size() == 1 && rep.customElementRecords[0].drawOverlayHere,
			"draw-triggered special = draw_3dmigoto_overlay queues inline overlay record");
	}

	// Clean up runtime state and temp directory
	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F3 test");
	DX12HotPathState::Update();
	gDX12SuppressedAutoOverlayFrame.store(-1, std::memory_order_release);
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F3 clear events, built-in sections, and special = draw_3dmigoto_overlay");
}

} // namespace

bool RunDx12ParityAuditFlag(int argc, char **argv, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--clear-builtin-overlay") == 0) {
		TestClearEventsBuiltInsAndOverlay(device);
		return true;
	}
	return false;
}

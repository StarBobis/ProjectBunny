#include "DX12Core.h"
#include "ResourcePropertyResult.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "ModRuntime/DX12ClearCommandLists.h"
#include "ModRuntime/DX12DHashGpu.h"
#include "ModRuntime/DX12CustomShaderCompile.h"
#include "ModRuntime/DX12InheritedComputeViews.h"
#include "Core/Models/DX12PipelineStream.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include "ShaderTools/DX12HlslDecompile.h"
#include "Config/DX12ShaderDirectory.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include "IniSpatialPool.h"
#include "util.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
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
	mutable UINT64 debugErrorCount = 0;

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

	void DumpDebugMessages() const
	{
		ComPtr<ID3D12InfoQueue> infoQueue;
		if (FAILED(nativeDevice.As(&infoQueue)) || !infoQueue)
			return;
		const UINT64 count = infoQueue->GetNumStoredMessages();
		for (UINT64 i = 0; i < count; ++i) {
			SIZE_T len = 0;
			infoQueue->GetMessage(i, nullptr, &len);
			if (!len)
				continue;
			std::vector<char> buf(len);
			auto *msg = reinterpret_cast<D3D12_MESSAGE *>(buf.data());
			if (SUCCEEDED(infoQueue->GetMessage(i, msg, &len)) &&
				(msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
				 msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR)) {
				++debugErrorCount;
				std::fprintf(stderr, "D3D12[%d]: %s\n", static_cast<int>(msg->Severity), msg->pDescription);
			}
		}
		infoQueue->ClearStoredMessages();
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
		DumpDebugMessages();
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
	uavBufDesc.Width = 512; // Views cover 64 R32 elements, only half of the buffer.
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

	// DX11 checks exact hashes before fuzzy rules even when the latter have
	// lower priorities. Each group is ordered by increasing priority.
	DX12DescriptorSummary clearView{};
	ParityRequire(DX12FindDescriptorSummaryByCpuHandle(rtvHandle.ptr, &clearView) && clearView.hasResourceDesc,
		"resolve the live RTV for exact and fuzzy Clear checks");
	uint32_t clearHash = clearView.huntHash;
	if (!clearHash)
		clearHash = DX12TextureHashUtils::DescriptorHuntHash(device, clearView);
	if (!clearHash)
		clearHash = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(clearView.resourceDesc, 0);
	ParityRequire(clearHash != 0, "resolve the exact Clear hash");
	std::ofstream(root) <<
		"[Constants]\n"
		"global $phase_mode = 0\n"
		"global $phase_abort = 0\n"
		"global $phase_trace = 0\n"
		"global $before_clear = 0\n"
		"global $after_clear = 0\n"
		"global $draw_only_hit = 0\n"
		"[TextureOverrideHashB]\nhash=" << std::hex << clearHash << "\nmatch_priority=4\n"
		"$phase_trace=$phase_trace*10+1\npost $phase_trace=$phase_trace*10+5\n"
		"[TextureOverrideHashA]\nhash=" << clearHash << "\nmatch_priority=8\n"
		"$phase_trace=$phase_trace*10+2\npost $phase_trace=$phase_trace*10+6\n"
		"[TextureOverrideHashDrawOnly]\nhash=" << clearHash << "\nmatch_first_instance=0\n"
		"$draw_only_hit=1\npost $draw_only_hit=2\n"
		"[TextureOverrideClearB]\n"
		"match_type = Texture2D\n"
		"match_width = 16\n"
		"match_priority = 1\n"
		"$phase_trace = $phase_trace * 10 + 3\n"
		"if $phase_mode != 0\n"
		"  handling = skip\n"
		"endif\n"
		"post $phase_trace = $phase_trace * 10 + 7\n"
		"if $phase_abort == 2\n"
		"  post handling = abort\n"
		"endif\n"
		"[TextureOverrideClearA]\n"
		"match_type = Texture2D\n"
		"match_height = 16\n"
		"match_priority = 2\n"
		"$phase_trace = $phase_trace * 10 + 4\n"
		"if $phase_abort == 1\n"
		"  pre handling = abort\n"
		"endif\n"
		"post $phase_trace = $phase_trace * 10 + 8\n"
		"[ClearRenderTargetView]\n"
		"$phase_trace = 0\n"
		"$before_clear = -1\n"
		"$after_clear = -1\n"
		"if $phase_mode == 1\n"
		"  pre CheckTextureOverride = this\n"
		"elif $phase_mode == 2\n"
		"  post CheckTextureOverride = this\n"
		"else\n"
		"  CheckTextureOverride = this\n"
		"endif\n"
		"$before_clear = $phase_trace\n"
		"post $after_clear = $phase_trace\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load Clear event CheckTextureOverride phase INI");
	DX12HotPathState::Update();
	const auto checkClear = [&](int mode, int abortPhase, const float *color, int before, int after, const char *message) {
		Vm::SetGlobal(L"$phase_mode", mode);
		Vm::SetGlobal(L"$phase_abort", abortPhase);
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvHandle, color, 0, nullptr);
		ctx.SubmitAndWait();
		ParityRequire(vm.Evaluate(L"$before_clear") == before && vm.Evaluate(L"$after_clear") == after, message);
		ParityRequire(vm.Evaluate(L"$draw_only_hit") == 0, "Clear rejects exact hash matches requiring a draw");
	};
	checkClear(0, 0, red, 1234, 12345678, "implicit check splits the two phases around the clear");
	checkClear(1, 0, blue, 12345678, 12345678, "explicit pre runs all pre lists then all post lists before the clear");
	const auto skippedBlue = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(skippedBlue[0] == 255 && skippedBlue[2] == 0, "explicit pre propagates skip from a matched override");
	checkClear(2, 0, blue, 0, 12345678, "explicit post runs both phases only after the clear");
	const auto clearedBlue = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(clearedBlue[0] == 0 && clearedBlue[2] == 255, "post check cannot skip the completed clear");
	checkClear(1, 1, red, -1, 1234, "abort in explicit pre stops the check before any post list and aborts the caller phase");
	const auto skippedRed = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(skippedRed[0] == 0 && skippedRed[2] == 255, "pre abort preserves skip from the previous match");
	const float postAbortColor[4] = { 0.f, 1.f, 0.f, 1.f };
	checkClear(2, 2, postAbortColor, 0, -1, "abort in explicit post stops the caller phase");
	ParityRequire(vm.Evaluate(L"$phase_trace") == 1234567, "aborted post list prevents the next match from running");
	const auto clearedGreen = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(clearedGreen[1] == 255 && clearedGreen[2] == 0, "post abort leaves the completed clear intact");
	checkClear(0, 1, red, -1, 12345678, "implicit pre abort does not suppress the independent post phase");
	const auto clearedRed = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(clearedRed[0] == 255 && clearedRed[2] == 0, "abort without skip allows the native clear");

	// Reload matching rules without recreating the views. A Clear event has no
	// draw context, even for a predicate that compares a draw argument to zero.
	DX12DescriptorSummary uintView{};
	ParityRequire(DX12FindDescriptorSummaryByCpuHandle(uavUintCpu.ptr, &uintView) && uintView.hasResourceDesc,
		"resolve the live buffer UAV for exact Clear checks");
	const uint32_t uintHash = uintView.huntHash ? uintView.huntHash : DX12TextureHashUtils::DescriptorHuntHash(device, uintView);
	ParityRequire(uintHash != 0, "resolve the exact UAV hash");
	std::ofstream(root) <<
		"[Constants]\nglobal $clear_trace=0\nglobal $clear_miss=0\nglobal $rtv_end=-1\n"
		"global $depth_end=-1\nglobal $uint_end=-1\nglobal $float_end=-1\n"
		"global $uint_exact=0\n"
		"[TextureOverrideRtvHasNoUav]\nhash=" << std::hex << clearHash << "\nmatch_uav_bytes=0\n$clear_miss=5\n"
		"[TextureOverrideUavResourceSize]\nhash=" << uintHash << "\nmatch_uav_bytes=512\n$clear_miss=6\n"
		"[TextureOverrideUavViewSize]\nhash=" << uintHash << "\nmatch_uav_bytes=256\n$uint_exact=1\n"
		"[TextureOverrideDrawOnly]\nmatch_width=16\nmatch_index_count=0\n"
		"$clear_miss=1\npost $clear_miss=2\n"
		"[TextureOverrideOtherUav]\nmatch_uav_bytes=128\n"
		"$clear_miss=3\npost $clear_miss=4\n"
		"[TextureOverrideDepthB]\nmatch_type=Texture2D\nmatch_bind_flags=+depth_stencil\n"
		"$clear_trace=$clear_trace*10+2\npost $clear_trace=$clear_trace*10+4\n"
		"[TextureOverrideDepthA]\nmatch_type=Texture2D\nmatch_bind_flags=+depth_stencil\n"
		"$clear_trace=$clear_trace*10+1\npost $clear_trace=$clear_trace*10+3\n"
		"[TextureOverrideUav]\nmatch_type=Buffer\nmatch_uav_bytes=256\n"
		"$clear_trace=$clear_trace*10+3\nhandling=skip\npost $clear_trace=$clear_trace*10+4\n"
		"[ClearRenderTargetView]\npre CheckTextureOverride=this\n$rtv_end=$clear_trace\n"
		"[ClearDepthStencilView]\npre CheckTextureOverride=this\n$depth_end=$clear_trace\n"
		"[ClearUnorderedAccessViewUint]\n$clear_trace=0\npost CheckTextureOverride=this\npost $uint_end=$clear_trace\n"
		"[ClearUnorderedAccessViewFloat]\n$clear_trace=0\npre CheckTextureOverride=this\n$float_end=$clear_trace\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"reload Clear event rules for all four views");
	DX12HotPathState::Update();
	const float overwriteFloat[4] = { 9.f, 0.f, 0.f, 0.f };
	ctx.Reset();
	ctx.list->SetDescriptorHeaps(1, gpuHeaps);
	ctx.list->ClearRenderTargetView(rtvHandle, blue, 0, nullptr);
	ctx.list->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
	ctx.list->ClearUnorderedAccessViewUint(uavUintGpu, uavUintCpu, uavUintBuf.Get(), overwriteUint, 0, nullptr);
	ParityRequire(vm.Evaluate(L"$uint_exact") == 1, "exact hash observes the 256-byte UAV view on a 512-byte buffer");
	ctx.list->ClearUnorderedAccessViewFloat(uavFloatGpu, uavFloatCpu, uavFloatBuf.Get(), overwriteFloat, 0, nullptr);
	ctx.SubmitAndWait();
	ParityRequire(vm.Evaluate(L"$clear_miss") == 0 && vm.Evaluate(L"$rtv_end") == 0,
		"Clear excludes draw-only and wrong-size views and continues a check with no matches");
	const auto unfilteredBlue = ReadTexturePixel(ctx, rtTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
	ParityRequire(unfilteredBlue[0] == 0 && unfilteredBlue[2] == 255, "no eligible match leaves the RTV clear intact");
	ParityRequire(vm.Evaluate(L"$depth_end") == 1234 && vm.Evaluate(L"$uint_end") == 34 &&
		vm.Evaluate(L"$float_end") == 34, "DSV and both UAV checks execute both lists at the explicit phase");
	ParityRequire(ReadBufferUint(ctx, uavUintBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == overwriteUint[0] &&
		ReadBufferUint(ctx, uavFloatBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == floatBits,
		"UAV skip preserves the float buffer before Clear and cannot undo the uint buffer after Clear");
	ParityRequire(ctx.debugErrorCount == 0, "Clear events produced zero D3D12 debug errors");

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

void WriteSolidRgba8Dds(const std::filesystem::path &path, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	// Standard 1x1 R8G8B8A8_UNORM DDS (4-byte magic + 124-byte DDS_HEADER + 4-byte pixel).
	uint32_t header[32]{};
	header[0] = 0x20534444u; // "DDS "
	header[1] = 124;         // dwSize
	header[2] = 0x1u | 0x2u | 0x4u | 0x8u | 0x1000u; // CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT
	header[3] = 1;           // dwHeight
	header[4] = 1;           // dwWidth
	header[5] = 4;           // dwPitchOrLinearSize
	header[7] = 1;           // dwMipMapCount
	header[19] = 32;         // ddspf.dwSize
	header[20] = 0x41u;      // DDPF_RGB | DDPF_ALPHAPIXELS
	header[22] = 32;         // dwRGBBitCount
	header[23] = 0x000000FFu; // R mask
	header[24] = 0x0000FF00u; // G mask
	header[25] = 0x00FF0000u; // B mask
	header[26] = 0xFF000000u; // A mask
	header[27] = 0x1000u;    // DDSCAPS_TEXTURE
	const uint8_t px[4] = { r, g, b, a };
	std::ofstream out(path, std::ios::binary);
	out.write(reinterpret_cast<const char *>(header), sizeof(header));
	out.write(reinterpret_cast<const char *>(px), sizeof(px));
	ParityRequire(bool(out), "write solid RGBA8 DDS fixture");
}

void WriteRawBufferFile(const std::filesystem::path &path, const void *data, size_t bytes)
{
	std::ofstream out(path, std::ios::binary);
	out.write(static_cast<const char *>(data), static_cast<std::streamsize>(bytes));
	ParityRequire(bool(out), "write raw buffer fixture");
}

std::vector<uint32_t> ReadBufferUints(
	ParityGpuContext &ctx, ID3D12Resource *buffer, D3D12_RESOURCE_STATES currentState, size_t count)
{
	D3D12_HEAP_PROPERTIES rbHeap{};
	rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = (std::max)(count * sizeof(uint32_t), size_t{256});
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> readback;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)),
		"create multi-uint readback buffer");
	ctx.Reset();
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER toCopy{};
		toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toCopy.Transition = { buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, currentState, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &toCopy);
	}
	ctx.list->CopyBufferRegion(readback.Get(), 0, buffer, 0, count * sizeof(uint32_t));
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER back{};
		back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		back.Transition = { buffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, currentState };
		ctx.list->ResourceBarrier(1, &back);
	}
	ctx.SubmitAndWait();
	void *mapped = nullptr;
	ParityCheckHr(readback->Map(0, nullptr, &mapped), "map multi-uint readback");
	std::vector<uint32_t> values(count);
	std::memcpy(values.data(), mapped, count * sizeof(uint32_t));
	readback->Unmap(0, nullptr);
	return values;
}

void TestPostRestoreAndAbort(ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	ParityGpuContext ctx(device);
	const auto dir = CreateParityTempDir(L"f4-post-abort-");
	const auto root = dir / L"d3dx.ini";
	WriteSolidRgba8Dds(dir / L"green.dds", 0, 255, 0, 255);
	WriteSolidRgba8Dds(dir / L"blue.dds", 0, 0, 255, 255);

	const uint32_t csPreVal = 0x22222222u;
	const uint32_t csPostVal = 0x33333333u;
	WriteRawBufferFile(dir / L"cs_pre.buf", &csPreVal, sizeof(csPreVal));
	WriteRawBufferFile(dir / L"cs_post.buf", &csPostVal, sizeof(csPostVal));

	const std::array<float, 12> blueVerts = {
		0.f, 0.f, 1.f, 1.f,
		0.f, 0.f, 1.f, 1.f,
		0.f, 0.f, 1.f, 1.f,
	};
	WriteRawBufferFile(dir / L"post_vb_blue.buf", blueVerts.data(), sizeof(blueVerts));

	// Shared GPU textures: 4x4 gameRedTex (RTV+SRV), rt1, rt2, rt3
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC texDesc{};
	texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texDesc.Width = 4;
	texDesc.Height = 4;
	texDesc.DepthOrArraySize = 1;
	texDesc.MipLevels = 1;
	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texDesc.SampleDesc.Count = 1;
	texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	ComPtr<ID3D12Resource> gameRedTex, rt1, rt2, rt3;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&gameRedTex)),
		"create gameRedTex");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt1)),
		"create rt1");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt2)),
		"create rt2");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt3)),
		"create rt3");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const auto rtvAt = [&](UINT idx) {
		return D3D12_CPU_DESCRIPTOR_HANDLE{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(idx) * rtvInc };
	};
	ctx.wrappedDevice->CreateRenderTargetView(gameRedTex.Get(), nullptr, rtvAt(0));
	ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rtvAt(1));
	ctx.wrappedDevice->CreateRenderTargetView(rt2.Get(), nullptr, rtvAt(2));
	ctx.wrappedDevice->CreateRenderTargetView(rt3.Get(), nullptr, rtvAt(3));

	// Fill gameRedTex with RED (remains in RENDER_TARGET; Pass A transitions it inside the recording
	// so DX12TextureTransitions observes its live state for post copy ps-t0).
	{
		ctx.Reset();
		const float red[4] = { 1.f, 0.f, 0.f, 1.f };
		ctx.list->ClearRenderTargetView(rtvAt(0), red, 0, nullptr);
		ctx.SubmitAndWait();
	}
	const auto pxGameRed = ReadTexturePixel(ctx, gameRedTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 0);
	ParityRequire(pxGameRed[0] == 255 && pxGameRed[1] == 0 && pxGameRed[2] == 0 && pxGameRed[3] == 255,
		"gameRedTex cleared to solid red");

	// Graphics root signature: 1 SRV descriptor table at t0 (PS visibility)
	D3D12_DESCRIPTOR_RANGE gfxRange{};
	gfxRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	gfxRange.NumDescriptors = 1;
	gfxRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER gfxParam{};
	gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParam.DescriptorTable = { 1, &gfxRange };
	gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{};
	gfxRsDesc.NumParameters = 1;
	gfxRsDesc.pParameters = &gfxParam;
	gfxRsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> gfxRsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &rsErr), "serialize gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&gfxRs)), "create gfx RS");

	const char *vsFullSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
		"  return float4(p, 0.0, 1.0);\n"
		"}\n";
	const char *psSample1Src =
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main() : SV_Target { return tex0.Load(int3(0, 0, 0)); }\n";
	const char *psSample2Src =
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main() : SV_Target { return tex0.Load(int3(1, 0, 0)); }\n";
	const char *psSample3Src =
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main() : SV_Target { return tex0.Load(int3(0, 1, 0)); }\n";
	const auto vsFullBlob = CompileHlsl(vsFullSrc, "main", "vs_5_0");
	const auto ps1Blob = CompileHlsl(psSample1Src, "main", "ps_5_0");
	const auto ps2Blob = CompileHlsl(psSample2Src, "main", "ps_5_0");
	const auto ps3Blob = CompileHlsl(psSample3Src, "main", "ps_5_0");
	const uint64_t ps1Hash = DX12ModHashShaderBytecode(ps1Blob->GetBufferPointer(), ps1Blob->GetBufferSize());
	const uint64_t ps2Hash = DX12ModHashShaderBytecode(ps2Blob->GetBufferPointer(), ps2Blob->GetBufferSize());
	const uint64_t ps3Hash = DX12ModHashShaderBytecode(ps3Blob->GetBufferPointer(), ps3Blob->GetBufferSize());
	ParityRequire(ps1Hash != ps2Hash && ps1Hash != ps3Hash && ps2Hash != ps3Hash,
		"distinct PS hashes for Part 1");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = gfxRs.Get();
	psoDesc.VS = { vsFullBlob->GetBufferPointer(), vsFullBlob->GetBufferSize() };
	psoDesc.PS = { ps1Blob->GetBufferPointer(), ps1Blob->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoSample1, psoSample2, psoSample3;
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoSample1)), "create psoSample1");
	psoDesc.PS = { ps2Blob->GetBufferPointer(), ps2Blob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoSample2)), "create psoSample2");
	psoDesc.PS = { ps3Blob->GetBufferPointer(), ps3Blob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoSample3)), "create psoSample3");

	// Part 1: Graphics pre SRV auto-restore + post copy + post SRV + post draw + auto-restore after post draw
	std::ofstream(root) <<
		"[Constants]\n"
		"global $do_post_draw = 0\n"
		"[ResourceGreen]\n"
		"filename = green.dds\n"
		"[ResourceBlue]\n"
		"filename = blue.dds\n"
		"[ResourceAfterCopy]\n"
		"[ShaderOverridePostSrv]\n"
		"hash = " << HexHash16(ps1Hash) << "\n"
		"ps-t0 = ResourceGreen\n"
		"post ResourceAfterCopy = copy ps-t0\n"
		"if $do_post_draw\n"
		"  post ps-t0 = ResourceBlue\n"
		"  post draw = 3, 0\n"
		"endif\n"
		"[ShaderOverrideShowCopy]\n"
		"hash = " << HexHash16(ps3Hash) << "\n"
		"ps-t0 = ResourceAfterCopy\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load F4 graphics post SRV/copy INI");
	DX12ModRefreshRuntimeStateAfterReload();

	// Create shader-visible descriptor heap AFTER DX12ModRuntimeLoad so DescriptorSrv/MirrorSrv gates are armed.
	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create SRV/UAV heap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const auto srvCpu = [&](UINT idx) {
		return D3D12_CPU_DESCRIPTOR_HANDLE{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(idx) * srvInc };
	};
	const auto srvGpu = [&](UINT idx) {
		return D3D12_GPU_DESCRIPTOR_HANDLE{ srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(idx) * srvInc };
	};
	D3D12_SHADER_RESOURCE_VIEW_DESC texSrvDesc{};
	texSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	texSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	texSrvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(gameRedTex.Get(), &texSrvDesc, srvCpu(0));

	const D3D12_VIEWPORT vp{ 0.f, 0.f, 4.f, 4.f, 0.f, 1.f };
	const D3D12_RECT scissor{ 0, 0, 4, 4 };
	const float black[4] = { 0.f, 0.f, 0.f, 1.f };
	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

	// Pass A ($do_post_draw = 0): Draw 1 (overridden -> GREEN, post copies restored RED), Draw 2 (unoverridden -> RED), Draw 3 (shows ResourceAfterCopy -> RED)
	ctx.Reset();
	{
		D3D12_RESOURCE_BARRIER toSrv{};
		toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toSrv.Transition = { gameRedTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &toSrv);
	}
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu(0));
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &scissor);

	auto rt1H = rtvAt(1), rt2H = rtvAt(2), rt3H = rtvAt(3);
	ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
	ctx.list->SetPipelineState(psoSample1.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);

	ctx.list->OMSetRenderTargets(1, &rt2H, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rt2H, black, 0, nullptr);
	ctx.list->SetPipelineState(psoSample2.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);

	ctx.list->OMSetRenderTargets(1, &rt3H, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rt3H, black, 0, nullptr);
	ctx.list->SetPipelineState(psoSample3.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.SubmitAndWait();

	const auto pxRt1A = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	const auto pxRt2A = ReadTexturePixel(ctx, rt2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	const auto pxRt3A = ReadTexturePixel(ctx, rt3.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	if (!(pxRt1A[0] == 0 && pxRt1A[1] == 255 && pxRt1A[2] == 0)) {
		std::fprintf(stderr, "F4 Part1 PassA diag: rt1=(%u,%u,%u,%u) rt2=(%u,%u,%u,%u) rt3=(%u,%u,%u,%u) flags=0x%llx epoch0=%llu\n",
			pxRt1A[0], pxRt1A[1], pxRt1A[2], pxRt1A[3],
			pxRt2A[0], pxRt2A[1], pxRt2A[2], pxRt2A[3],
			pxRt3A[0], pxRt3A[1], pxRt3A[2], pxRt3A[3],
			static_cast<unsigned long long>(DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed)));
	}
	ParityRequire(pxRt1A[0] == 0 && pxRt1A[1] == 255 && pxRt1A[2] == 0,
		"pre ps-t0 = ResourceGreen rendered green on Draw 1");
	ParityRequire(pxRt2A[0] == 255 && pxRt2A[1] == 0 && pxRt2A[2] == 0,
		"game ps-t0 auto-restored to red before unoverridden Draw 2");
	ParityRequire(pxRt3A[0] == 255 && pxRt3A[1] == 0 && pxRt3A[2] == 0,
		"post ResourceAfterCopy = copy ps-t0 captured auto-restored red texture");

	// Pass B ($do_post_draw = 1): post ps-t0 = ResourceBlue + post draw overwrites rt1 with BLUE, and Draw 2 still sees restored RED!
	Vm::SetGlobal(L"$do_post_draw", 1.0);
	ctx.Reset();
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu(0));
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &scissor);

	ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
	ctx.list->SetPipelineState(psoSample1.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);

	ctx.list->OMSetRenderTargets(1, &rt2H, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rt2H, black, 0, nullptr);
	ctx.list->SetPipelineState(psoSample2.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.SubmitAndWait();

	const auto pxRt1B = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	const auto pxRt2B = ReadTexturePixel(ctx, rt2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	ParityRequire(pxRt1B[0] == 0 && pxRt1B[1] == 0 && pxRt1B[2] == 255,
		"post ps-t0 = ResourceBlue + post draw rendered blue");
	ParityRequire(pxRt2B[0] == 255 && pxRt2B[1] == 0 && pxRt2B[2] == 0,
		"game ps-t0 auto-restored to red after post draw");

	// Part 2: Persistent post vb0 = ResourcePostVb without post draw!
	const char *vsColorSrc =
		"struct Out { float4 pos : SV_Position; float4 col : COLOR0; };\n"
		"Out main(uint id : SV_VertexID, float4 col : COLOR0) {\n"
		"  Out o;\n"
		"  o.pos = float4((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0, 0.0, 1.0);\n"
		"  o.col = col;\n"
		"  return o;\n"
		"}\n";
	const char *psCol1Src = "float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return float4(col.rgb, 1.0); }\n";
	const char *psCol2Src = "float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return float4(col.rgb, 0.5); }\n";
	const auto vsColorBlob = CompileHlsl(vsColorSrc, "main", "vs_5_0");
	const auto psCol1Blob = CompileHlsl(psCol1Src, "main", "ps_5_0");
	const auto psCol2Blob = CompileHlsl(psCol2Src, "main", "ps_5_0");
	const uint64_t psCol1Hash = DX12ModHashShaderBytecode(psCol1Blob->GetBufferPointer(), psCol1Blob->GetBufferSize());
	const uint64_t psCol2Hash = DX12ModHashShaderBytecode(psCol2Blob->GetBufferPointer(), psCol2Blob->GetBufferSize());
	ParityRequire(psCol1Hash != psCol2Hash, "distinct PS hashes for Part 2");

	D3D12_INPUT_ELEMENT_DESC colElem{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	D3D12_GRAPHICS_PIPELINE_STATE_DESC vbPsoDesc = psoDesc;
	vbPsoDesc.VS = { vsColorBlob->GetBufferPointer(), vsColorBlob->GetBufferSize() };
	vbPsoDesc.PS = { psCol1Blob->GetBufferPointer(), psCol1Blob->GetBufferSize() };
	vbPsoDesc.InputLayout = { &colElem, 1 };
	ComPtr<ID3D12PipelineState> psoCol1, psoCol2;
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&vbPsoDesc, IID_PPV_ARGS(&psoCol1)), "create psoCol1");
	vbPsoDesc.PS = { psCol2Blob->GetBufferPointer(), psCol2Blob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&vbPsoDesc, IID_PPV_ARGS(&psoCol2)), "create psoCol2");

	D3D12_HEAP_PROPERTIES uploadHeap{};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC vbBufDesc{};
	vbBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	vbBufDesc.Width = sizeof(blueVerts);
	vbBufDesc.Height = 1;
	vbBufDesc.DepthOrArraySize = 1;
	vbBufDesc.MipLevels = 1;
	vbBufDesc.SampleDesc.Count = 1;
	vbBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> gameRedVb;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&uploadHeap, D3D12_HEAP_FLAG_NONE, &vbBufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&gameRedVb)),
		"create gameRedVb");
	{
		void *mapped = nullptr;
		ParityCheckHr(gameRedVb->Map(0, nullptr, &mapped), "map gameRedVb");
		const std::array<float, 12> redVerts = { 1.f,0.f,0.f,1.f, 1.f,0.f,0.f,1.f, 1.f,0.f,0.f,1.f };
		std::memcpy(mapped, redVerts.data(), sizeof(redVerts));
		gameRedVb->Unmap(0, nullptr);
	}

	std::ofstream(root) <<
		"[ResourcePostVb]\n"
		"type = Buffer\n"
		"stride = 16\n"
		"filename = post_vb_blue.buf\n"
		"[ShaderOverridePostVb]\n"
		"hash = " << HexHash16(psCol1Hash) << "\n"
		"post vb0 = ResourcePostVb\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load F4 persistent post vb0 INI");
	DX12ModRefreshRuntimeStateAfterReload();

	const D3D12_VERTEX_BUFFER_VIEW redVbv{ gameRedVb->GetGPUVirtualAddress(), sizeof(blueVerts), 16 };
	ctx.Reset();
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &redVbv);
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &scissor);

	// Draw 1 (overridden): draws RED using gameRedVb, then post binds ResourcePostVb persistently
	ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
	ctx.list->SetPipelineState(psoCol1.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);

	// Draw 2 (unoverridden, NO IASetVertexBuffers): inherits persistent post vb0 -> BLUE!
	ctx.list->OMSetRenderTargets(1, &rt2H, FALSE, nullptr);
	ctx.list->ClearRenderTargetView(rt2H, black, 0, nullptr);
	ctx.list->SetPipelineState(psoCol2.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.SubmitAndWait();

	const auto pxVb1 = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	const auto pxVb2 = ReadTexturePixel(ctx, rt2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
	ParityRequire(pxVb1[0] == 255 && pxVb1[1] == 0 && pxVb1[2] == 0,
		"Draw 1 used original red VB before post vb0 applied");
	ParityRequire(pxVb2[0] == 0 && pxVb2[1] == 0 && pxVb2[2] == 255,
		"persistent post vb0 = ResourcePostVb applied to subsequent draw");

	// Part 3: Compute pre cs-t0 + post cs-t0 rebind + post dispatch + restore before subsequent unoverridden dispatch
	const char *csSrc =
		"StructuredBuffer<uint> src : register(t0);\n"
		"RWStructuredBuffer<uint> dst : register(u0);\n"
		"[numthreads(1, 1, 1)]\n"
		"void main() {\n"
		"  uint idx = 0;\n"
		"  InterlockedAdd(dst[0], 1, idx);\n"
		"  dst[1 + idx] = src[0];\n"
		"}\n";
	const char *csSrc2 =
		"StructuredBuffer<uint> src : register(t0);\n"
		"RWStructuredBuffer<uint> dst : register(u0);\n"
		"[numthreads(1, 1, 1)]\n"
		"void main() {\n"
		"  uint idx = 0;\n"
		"  InterlockedAdd(dst[0], 1, idx);\n"
		"  dst[1 + idx] = src[0] ^ 0x00000001u;\n"
		"}\n";
	const auto csBlob = CompileHlsl(csSrc, "main", "cs_5_0");
	const auto csBlob2 = CompileHlsl(csSrc2, "main", "cs_5_0");
	const uint64_t csHash = DX12ModHashShaderBytecode(csBlob->GetBufferPointer(), csBlob->GetBufferSize());
	const uint64_t csHash2 = DX12ModHashShaderBytecode(csBlob2->GetBufferPointer(), csBlob2->GetBufferSize());
	ParityRequire(csHash != csHash2, "distinct CS hashes for Part 3");

	D3D12_DESCRIPTOR_RANGE csRanges[2]{};
	csRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	csRanges[0].NumDescriptors = 1;
	csRanges[0].BaseShaderRegister = 0;
	csRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	csRanges[1].NumDescriptors = 1;
	csRanges[1].BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER csParams[2]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[0].DescriptorTable = { 1, &csRanges[0] };
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[1].DescriptorTable = { 1, &csRanges[1] };
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{};
	csRsDesc.NumParameters = 2;
	csRsDesc.pParameters = csParams;
	ComPtr<ID3DBlob> csRsBlob;
	ParityCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr), "serialize cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRs)), "create cs RS");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
	csPsoDesc.pRootSignature = csRs.Get();
	csPsoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso, csPso2;
	ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "create csPso");
	csPsoDesc.CS = { csBlob2->GetBufferPointer(), csBlob2->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso2)), "create csPso2");

	D3D12_RESOURCE_DESC csBufDesc{};
	csBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	csBufDesc.Width = 256;
	csBufDesc.Height = 1;
	csBufDesc.DepthOrArraySize = 1;
	csBufDesc.MipLevels = 1;
	csBufDesc.SampleDesc.Count = 1;
	csBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> csGameSrc;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&uploadHeap, D3D12_HEAP_FLAG_NONE, &csBufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&csGameSrc)),
		"create csGameSrc");
	{
		void *mapped = nullptr;
		ParityCheckHr(csGameSrc->Map(0, nullptr, &mapped), "map csGameSrc");
		const uint32_t gameVal = 0x11111111u;
		std::memcpy(mapped, &gameVal, sizeof(gameVal));
		csGameSrc->Unmap(0, nullptr);
	}
	csBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> csDst;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &csBufDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&csDst)),
		"create csDst");

	D3D12_SHADER_RESOURCE_VIEW_DESC bufSrvDesc{};
	bufSrvDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	bufSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	bufSrvDesc.Buffer = { 0, 1, 4, D3D12_BUFFER_SRV_FLAG_NONE };
	ctx.wrappedDevice->CreateShaderResourceView(csGameSrc.Get(), &bufSrvDesc, srvCpu(1));

	D3D12_UNORDERED_ACCESS_VIEW_DESC bufUavDesc{};
	bufUavDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufUavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	bufUavDesc.Buffer = { 0, 16, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE };
	ctx.wrappedDevice->CreateUnorderedAccessView(csDst.Get(), nullptr, &bufUavDesc, srvCpu(2));

	D3D12_DESCRIPTOR_HEAP_DESC cpuUavHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> cpuUavHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&cpuUavHeapDesc, IID_PPV_ARGS(&cpuUavHeap)), "create cpuUavHeap");
	D3D12_UNORDERED_ACCESS_VIEW_DESC clearUavDesc{};
	clearUavDesc.Format = DXGI_FORMAT_R32_UINT;
	clearUavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	clearUavDesc.Buffer = { 0, 16, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE };
	ctx.wrappedDevice->CreateUnorderedAccessView(csDst.Get(), nullptr, &clearUavDesc,
		cpuUavHeap->GetCPUDescriptorHandleForHeapStart());
	ctx.wrappedDevice->CreateUnorderedAccessView(csDst.Get(), nullptr, &clearUavDesc, srvCpu(3));

	std::ofstream(root) <<
		"[ResourceCsPre]\n"
		"type = StructuredBuffer\n"
		"stride = 4\n"
		"filename = cs_pre.buf\n"
		"[ResourceCsPost]\n"
		"type = StructuredBuffer\n"
		"stride = 4\n"
		"filename = cs_post.buf\n"
		"[ShaderOverrideCsPost]\n"
		"hash = " << HexHash16(csHash) << "\n"
		"cs-t0 = ResourceCsPre\n"
		"post cs-t0 = ResourceCsPost\n"
		"post dispatch = 1, 1, 1\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load F4 compute post restore INI");
	DX12ModRefreshRuntimeStateAfterReload();

	// Re-write compute SRV/UAV descriptors after reload so tracking/mirror has live records for this generation.
	ctx.wrappedDevice->CreateShaderResourceView(csGameSrc.Get(), &bufSrvDesc, srvCpu(1));
	ctx.wrappedDevice->CreateUnorderedAccessView(csDst.Get(), nullptr, &bufUavDesc, srvCpu(2));
	ctx.wrappedDevice->CreateUnorderedAccessView(csDst.Get(), nullptr, &clearUavDesc, srvCpu(3));

	ctx.Reset();
	ctx.list->SetDescriptorHeaps(1, heaps);
	const UINT zeros[4] = { 0, 0, 0, 0 };
	ctx.list->ClearUnorderedAccessViewUint(srvGpu(3), cpuUavHeap->GetCPUDescriptorHandleForHeapStart(),
		csDst.Get(), zeros, 0, nullptr);
	D3D12_RESOURCE_BARRIER uavBarrier{};
	uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	uavBarrier.UAV.pResource = csDst.Get();
	ctx.list->ResourceBarrier(1, &uavBarrier);
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetComputeRootDescriptorTable(0, srvGpu(1));
	ctx.list->SetComputeRootDescriptorTable(1, srvGpu(2));
	ctx.list->SetPipelineState(csPso.Get());
	ctx.list->Dispatch(1, 1, 1);
	ctx.list->ResourceBarrier(1, &uavBarrier);
	// Subsequent unoverridden dispatch with no root rebind must observe restored game cs-t0!
	ctx.list->SetPipelineState(csPso2.Get());
	ctx.list->Dispatch(1, 1, 1);
	ctx.SubmitAndWait();

	const auto csOut = ReadBufferUints(ctx, csDst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4);
	ParityRequire(csOut[0] == 3 && csOut[1] == 0x22222222u && csOut[2] == 0x33333333u && csOut[3] == (0x11111111u ^ 0x00000001u),
		"compute pre cs-t0, post cs-t0 + post dispatch, and caller restore before subsequent dispatch all succeeded");

	// Part 4: TextureOverride post resource assignment + CheckTextureOverride abort propagation
	std::ofstream(root) <<
		"[Constants]\n"
		"global $abort_mode = 0\n"
		"global $to_pre_after = 0\n"
		"global $caller_pre_after = 0\n"
		"global $to_post = 0\n"
		"global $caller_post_after = 0\n"
		"[ResourceBlue]\n"
		"filename = blue.dds\n"
		"[ResourcePostAlias]\n"
		"[TextureOverrideCtoTarget]\n"
		"match_type = Texture2D\n"
		"match_width = 4\n"
		"match_height = 4\n"
		"if $abort_mode == 1\n"
		"  pre handling = abort\n"
		"endif\n"
		"if $abort_mode == 2\n"
		"  handling = abort\n"
		"endif\n"
		"$to_pre_after = 1\n"
		"post $to_post = 1\n"
		"post ResourcePostAlias = ref ResourceBlue\n"
		"[ShaderOverrideCtoCaller]\n"
		"hash = " << HexHash16(ps1Hash) << "\n"
		"CheckTextureOverride = ps-t0\n"
		"$caller_pre_after = 1\n"
		"post $caller_post_after = 1\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load F4 TextureOverride post & abort INI");
	DX12ModRefreshRuntimeStateAfterReload();
	ctx.wrappedDevice->CreateShaderResourceView(gameRedTex.Get(), &texSrvDesc, srvCpu(0));

	Vm::State vm;
	const auto hasPinnedTexture = [](const wchar_t *name) {
		AcquireSRWLockShared(&gModLock);
		const auto it = gLoadedResources.find(name);
		const bool pinned = it != gLoadedResources.end() && it->second.primaryTextureView && it->second.primaryTextureView->resource;
		ReleaseSRWLockShared(&gModLock);
		return pinned;
	};
	const auto runCtoDraw = [&](double mode) {
		Vm::SetGlobal(L"$abort_mode", mode);
		Vm::SetGlobal(L"$to_pre_after", 0.0);
		Vm::SetGlobal(L"$caller_pre_after", 0.0);
		Vm::SetGlobal(L"$to_post", 0.0);
		Vm::SetGlobal(L"$caller_post_after", 0.0);
		DX12DrawTextureCaptureUtils::Save(L"ResourcePostAlias", {}, DX12ModGetReloadGenerationFast());
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvGpu(0));
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &scissor);
		ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, nullptr);
		ctx.list->SetPipelineState(psoSample1.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
	};
	runCtoDraw(0.0);
	ParityRequire(vm.Evaluate(L"$to_pre_after") == 1 && vm.Evaluate(L"$caller_pre_after") == 1 &&
		vm.Evaluate(L"$to_post") == 1 && vm.Evaluate(L"$caller_post_after") == 1 &&
		hasPinnedTexture(L"ResourcePostAlias"),
		"CheckTextureOverride runs pre and post actions including post ResourceAssignment");

	runCtoDraw(1.0);
	ParityRequire(vm.Evaluate(L"$to_pre_after") == 0 && vm.Evaluate(L"$caller_pre_after") == 0 &&
		vm.Evaluate(L"$to_post") == 1 && vm.Evaluate(L"$caller_post_after") == 1 &&
		hasPinnedTexture(L"ResourcePostAlias"),
		"TextureOverride pre handling=abort propagates to caller pre while post still runs");

	runCtoDraw(2.0);
	ParityRequire(vm.Evaluate(L"$to_pre_after") == 0 && vm.Evaluate(L"$caller_pre_after") == 0 &&
		vm.Evaluate(L"$to_post") == 0 && vm.Evaluate(L"$caller_post_after") == 0 &&
		!hasPinnedTexture(L"ResourcePostAlias"),
		"TextureOverride bare handling=abort propagates across both pre and post of caller");

	// Part 5: Mixed / game-bound [Present] abort propagation & post actions
	std::ofstream(root) <<
		"[Constants]\n"
		"global $present_mode = 0\n"
		"global $p_pre_before = 0\n"
		"global $p_pre_after = 0\n"
		"global $p_post = 0\n"
		"[ResourceBlue]\n"
		"filename = blue.dds\n"
		"[ResourcePresentAlias]\n"
		"[CommandListPresentChild]\n"
		"if $present_mode == 1\n"
		"  pre handling = abort\n"
		"endif\n"
		"if $present_mode == 2\n"
		"  handling = abort\n"
		"endif\n"
		"[Present]\n"
		"if 0\n"
		"  CheckTextureOverride = vb0\n"
		"endif\n"
		"local $plocal = 44\n"
		"$p_pre_before = 1\n"
		"run = CommandListPresentChild\n"
		"$p_pre_after = 1\n"
		"post $p_post = $plocal\n"
		"post ResourcePresentAlias = ref ResourceBlue\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load F4 mixed Present abort INI");
	DX12ModRefreshRuntimeStateAfterReload();
	ParityRequire(DX12ModNeedsPresentReplacement(), "Present with CheckTextureOverride uses mixed game-bound path");

	const auto runMixedPresent = [&](double mode) {
		Vm::SetGlobal(L"$present_mode", mode);
		Vm::SetGlobal(L"$p_pre_before", 0.0);
		Vm::SetGlobal(L"$p_pre_after", 0.0);
		Vm::SetGlobal(L"$p_post", 0.0);
		DX12DrawTextureCaptureUtils::Save(L"ResourcePresentAlias", {}, DX12ModGetReloadGenerationFast());
		InterlockedExchange(&gPresentCommandListExecutedPresent, -1);
		DX12ModIaReplacement rep;
		ctx.Reset();
		DX12ModPreparePresentReplacement(DX12WrapperRuntimeUtils::UnwrapGraphicsCommandList(ctx.list.Get()), &rep);
		ctx.SubmitAndWait();
	};
	runMixedPresent(1.0);
	ParityRequire(vm.Evaluate(L"$p_pre_before") == 1 && vm.Evaluate(L"$p_pre_after") == 0 &&
		vm.Evaluate(L"$p_post") == 44 &&
		hasPinnedTexture(L"ResourcePresentAlias"),
		"mixed Present propagates nested pre handling=abort and preserves locals for post");

	runMixedPresent(2.0);
	ParityRequire(vm.Evaluate(L"$p_pre_before") == 1 && vm.Evaluate(L"$p_pre_after") == 0 &&
		vm.Evaluate(L"$p_post") == 0 &&
		!hasPinnedTexture(L"ResourcePresentAlias"),
		"mixed Present propagates nested bare handling=abort across both pre and post");

	// Part 6: Clear event CheckTextureOverride = this abort propagation
	std::ofstream(root) <<
		"[Constants]\n"
		"global $clear_after_abort = 0\n"
		"[TextureOverrideClearAbort]\n"
		"match_type = Texture2D\n"
		"match_width = 4\n"
		"match_height = 4\n"
		"match_bind_flags = +render_target\n"
		"pre handling = abort\n"
		"[ClearRenderTargetView]\n"
		"CheckTextureOverride = this\n"
		"$clear_after_abort = 1\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load F4 Clear CheckTextureOverride=this abort INI");
	DX12ModRefreshRuntimeStateAfterReload();
	ctx.Reset();
	ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
	ctx.SubmitAndWait();
	ParityRequire(vm.Evaluate(L"$clear_after_abort") == 0,
		"ClearRenderTargetView propagates handling=abort from CheckTextureOverride = this");

	// Clean up
	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F4 test");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F4 pre/post binding restore and dynamic abort propagation");
}

static void TestIniParamsSnapshotPacking()
{
	using Registers = Bunny::DX12CustomShaderRegisters;
	std::unordered_map<std::wstring, double> globals;
	const auto check = [&] {
		const auto expected = Registers::PackFloat4(Registers::kIniParamsFloat4Count, [&](const std::wstring &name) {
			const auto it = globals.find(name);
			return it == globals.end() ? 0.0 : it->second;
		});
		std::vector<float> actual(Registers::kIniParamsFloat4Count * 4, 0.0f);
		Registers::WriteGlobals(globals, actual);
		ParityRequire(actual.size() == expected.size() &&
			std::memcmp(actual.data(), expected.data(), expected.size() * sizeof(float)) == 0,
			"IniParams snapshot matches exact register lookup bit for bit");
	};
	check();
	for (const auto *name : {L"", L"x", L"X1", L"w01", L"z00", L"q1", L"$x1", L"y-1", L"z+1",
		L"x512", L"w999", L"y0 ", L"x1a", L"x1000", L"z\uFF11"})
		globals.emplace(name, 97.0);
	globals.emplace(std::wstring(L"x1\0", 3), 93.0);
	check();
	globals[L"x0"] = -0.0;
	globals[L"w511"] = std::numeric_limits<double>::infinity();
	globals[L"z10"] = std::numeric_limits<double>::quiet_NaN();
	globals[L"y1"] = 16777217.0;
	check();
	for (unsigned slot = 0; slot < Registers::kIniParamsFloat4Count; ++slot)
		for (unsigned component = 0; component < 4; ++component)
			globals[Registers::RegisterName(slot, component)] = slot * 4 + component + 0.25;
	check();
}

void TestStagesDynamicSlotsAndRanges(ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	TestIniParamsSnapshotPacking();
	ParityGpuContext ctx(device);
	const auto dir = CreateParityTempDir(L"f5-stages-ranges-");
	const auto root = dir / L"d3dx.ini";
	WriteSolidRgba8Dds(dir / L"red.dds", 255, 0, 0, 255);
	WriteSolidRgba8Dds(dir / L"green.dds", 0, 255, 0, 255);
	WriteSolidRgba8Dds(dir / L"blue.dds", 0, 0, 255, 255);
	const uint32_t csValA = 0x55551111u;
	WriteRawBufferFile(dir / L"cs_a.buf", &csValA, sizeof(csValA));
	const std::array<float, 12> blueVerts = {
		0.f, 0.f, 1.f, 1.f,
		0.f, 0.f, 1.f, 1.f,
		0.f, 0.f, 1.f, 1.f,
	};
	WriteRawBufferFile(dir / L"vb_blue.buf", blueVerts.data(), sizeof(blueVerts));

	// Parser checks for source-only rejection on LHS, valid dynamic/range forms, and invalid range rejection
	{
		Bunny::CommandListTarget t;
		ParityRequire(!Bunny::MigotoCommandListParser::ParseTarget(L"bb", &t, false, true) &&
			Bunny::MigotoCommandListParser::ParseTarget(L"bb", &t, true, false) && t.kind == Bunny::CommandListTargetKind::BackBuffer,
			"bb is source-only");
		ParityRequire(!Bunny::MigotoCommandListParser::ParseTarget(L"iniparams", &t, false, true) &&
			Bunny::MigotoCommandListParser::ParseTarget(L"iniparams", &t, true, false) && t.kind == Bunny::CommandListTargetKind::IniParams,
			"iniparams is source-only");
		ParityRequire(!Bunny::MigotoCommandListParser::ParseTarget(L"cursor_mask", &t, false, true) &&
			Bunny::MigotoCommandListParser::ParseTarget(L"cursor_mask", &t, true, false) && t.kind == Bunny::CommandListTargetKind::CursorMask,
			"cursor_mask is source-only");
		ParityRequire(!Bunny::MigotoCommandListParser::ParseTarget(L"cursor_color", &t, false, true) &&
			Bunny::MigotoCommandListParser::ParseTarget(L"cursor_color", &t, true, false) && t.kind == Bunny::CommandListTargetKind::CursorColor,
			"cursor_color is source-only");
		ParityRequire(Bunny::MigotoCommandListParser::ParseTarget(L"hs-t2", &t) &&
			t.kind == Bunny::CommandListTargetKind::ShaderResource && t.stage == Bunny::CommandListShaderStage::Hull && t.slot == 2,
			"parse hs-t2");
		ParityRequire(Bunny::MigotoCommandListParser::ParseTarget(L"ds-cb1", &t) &&
			t.kind == Bunny::CommandListTargetKind::ConstantBuffer && t.stage == Bunny::CommandListShaderStage::Domain && t.slot == 1,
			"parse ds-cb1");
		ParityRequire(Bunny::MigotoCommandListParser::ParseTarget(L"gs-t0", &t) &&
			t.kind == Bunny::CommandListTargetKind::ShaderResource && t.stage == Bunny::CommandListShaderStage::Geometry && t.slot == 0,
			"parse gs-t0");
		ParityRequire(Bunny::MigotoCommandListParser::ParseTarget(L"o[0]", &t) && t.kind == Bunny::CommandListTargetKind::RenderTarget && t.IsDynamicSlot(),
			"parse dynamic o[0]");
		ParityRequire(!Bunny::MigotoCommandListParser::ParseTarget(L"o[0:2]", &t, false, true) &&
			!Bunny::MigotoCommandListParser::ParseTarget(L"vb[0:2]", &t, false, true) &&
			!Bunny::MigotoCommandListParser::ParseTarget(L"so[0:2]", &t, false, true),
			"reject slot ranges on o/vb/so matching DX11");
		ParityRequire(Bunny::MigotoCommandListParser::ParseTarget(L"ps-t[0:3]", &t, false, true) && t.IsRange(),
			"parse ps-t[0:3] range");
		ParityRequire(Bunny::MigotoCommandListParser::ParseTarget(L"hs-t[$a:$b]", &t, false, true) &&
			t.stage == Bunny::CommandListShaderStage::Hull && t.IsRange(),
			"parse hs-t[$a:$b] range");
		ParityRequire(!Bunny::MigotoCommandListParser::ParseTarget(L"gs-u0", &t) &&
			!Bunny::MigotoCommandListParser::ParseTarget(L"vs-u[0:1]", &t, false, true),
			"reject UAV on non-PS/CS stages");
	}

	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_HEAP_PROPERTIES uploadHeap{};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC texDesc{};
	texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texDesc.Width = 4;
	texDesc.Height = 4;
	texDesc.DepthOrArraySize = 1;
	texDesc.MipLevels = 1;
	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texDesc.SampleDesc.Count = 1;
	texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	ComPtr<ID3D12Resource> gameRedTex, gameBlueTex, rt1, rt2;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&gameRedTex)),
		"create gameRedTex");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&gameBlueTex)),
		"create gameBlueTex");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt1)),
		"create rt1");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt2)),
		"create rt2");

	D3D12_RESOURCE_DESC depthDesc = texDesc;
	depthDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> gameDepthTex;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&gameDepthTex)),
		"create gameDepthTex");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "create DSV heap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const auto rtvAt = [&](UINT idx) {
		return D3D12_CPU_DESCRIPTOR_HANDLE{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(idx) * rtvInc };
	};
	ctx.wrappedDevice->CreateRenderTargetView(gameRedTex.Get(), nullptr, rtvAt(0));
	ctx.wrappedDevice->CreateRenderTargetView(gameBlueTex.Get(), nullptr, rtvAt(1));
	ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rtvAt(2));
	ctx.wrappedDevice->CreateRenderTargetView(rt2.Get(), nullptr, rtvAt(3));
	D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
	dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
	dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	ctx.wrappedDevice->CreateDepthStencilView(gameDepthTex.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

	// Fill gameRedTex = RED and gameBlueTex = BLUE, then transition both to ALL_SHADER_RESOURCE
	{
		ctx.Reset();
		const float red[4] = { 1.f, 0.f, 0.f, 1.f };
		const float blue[4] = { 0.f, 0.f, 1.f, 1.f };
		ctx.list->ClearRenderTargetView(rtvAt(0), red, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtvAt(1), blue, 0, nullptr);
		ctx.list->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
		D3D12_RESOURCE_BARRIER b[2]{};
		b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b[0].Transition = { gameRedTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		b[1].Transition = { gameBlueTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(2, b);
		ctx.SubmitAndWait();
	}

	const D3D12_VIEWPORT vp{ 0.f, 0.f, 4.f, 4.f, 0.f, 1.f };
	const D3D12_RECT scissor{ 0, 0, 4, 4 };
	const float black[4] = { 0.f, 0.f, 0.f, 1.f };
	const auto rt1H = rtvAt(2), rt2H = rtvAt(3);
	const auto dsvH = dsvHeap->GetCPUDescriptorHandleForHeapStart();

	// --- Part 1: Full 6-stage graphics targets (GS + HS + DS SRV replacement & CheckTextureOverride) ---
	{
		// Root signature with 3 SRV tables: param 0 = GS t0, param 1 = HS t0, param 2 = DS t0
		D3D12_DESCRIPTOR_RANGE gsRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		D3D12_DESCRIPTOR_RANGE hsRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		D3D12_DESCRIPTOR_RANGE dsRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER params[3]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[0].DescriptorTable = { 1, &gsRange };
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable = { 1, &hsRange };
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_HULL;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable = { 1, &dsRange };
		params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
		D3D12_ROOT_SIGNATURE_DESC rsDesc{ 3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> rsBlob, rsErr;
		ParityCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize 6-stage RS");
		ComPtr<ID3D12RootSignature> rs6;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs6)),
			"create 6-stage RS");

		// VS + GS + PS reading gs-t0
		const char *vsPassSrc =
			"float4 main(uint id : SV_VertexID) : POSITION {\n"
			"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
			"  return float4(p, 0.0, 1.0);\n"
			"}\n";
		const char *gsSrc =
			"Texture2D<float4> gsTex : register(t0);\n"
			"struct VsOut { float4 pos : POSITION; };\n"
			"struct GsOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
			"[maxvertexcount(3)]\n"
			"void main(triangle VsOut input[3], inout TriangleStream<GsOut> stream) {\n"
			"  float4 c = gsTex.Load(int3(0, 0, 0));\n"
			"  [unroll] for (int i = 0; i < 3; ++i) {\n"
			"    GsOut o; o.pos = input[i].pos; o.col = c; stream.Append(o);\n"
			"  }\n"
			"}\n";
		const char *psColSrc = "float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return col; }\n";
		const auto vsPassBlob = CompileHlsl(vsPassSrc, "main", "vs_5_0");
		const auto gsBlob = CompileHlsl(gsSrc, "main", "gs_5_0");
		const auto psColBlob = CompileHlsl(psColSrc, "main", "ps_5_0");
		const uint64_t gsHash = DX12ModHashShaderBytecode(gsBlob->GetBufferPointer(), gsBlob->GetBufferSize());

		D3D12_GRAPHICS_PIPELINE_STATE_DESC gsPsoDesc{};
		gsPsoDesc.pRootSignature = rs6.Get();
		gsPsoDesc.VS = { vsPassBlob->GetBufferPointer(), vsPassBlob->GetBufferSize() };
		gsPsoDesc.GS = { gsBlob->GetBufferPointer(), gsBlob->GetBufferSize() };
		gsPsoDesc.PS = { psColBlob->GetBufferPointer(), psColBlob->GetBufferSize() };
		gsPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gsPsoDesc.SampleMask = UINT_MAX;
		gsPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gsPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gsPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gsPsoDesc.NumRenderTargets = 1;
		gsPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gsPsoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> gsPso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gsPsoDesc, IID_PPV_ARGS(&gsPso)), "create GS PSO");

		// VS + HS + DS + PS reading BOTH hs-t0 (red channel) and ds-t0 (blue channel)
		const char *hsSrc =
			"Texture2D<float4> hsTex : register(t0);\n"
			"struct Cp { float4 pos : POSITION; float hsR : TEXCOORD0; };\n"
			"struct PatchConst { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };\n"
			"PatchConst PatchFn(InputPatch<Cp, 3> p) {\n"
			"  PatchConst pc; pc.edges[0] = 1; pc.edges[1] = 1; pc.edges[2] = 1; pc.inside = 1; return pc;\n"
			"}\n"
			"[domain(\"tri\")][partitioning(\"integer\")][outputtopology(\"triangle_cw\")][outputcontrolpoints(3)][patchconstantfunc(\"PatchFn\")]\n"
			"Cp main(InputPatch<Cp, 3> p, uint id : SV_OutputControlPointID) {\n"
			"  Cp o; o.pos = p[id].pos; o.hsR = hsTex.Load(int3(0, 0, 0)).g; return o;\n"
			"}\n";
		const char *vsPatchSrc =
			"struct Cp { float4 pos : POSITION; float hsR : TEXCOORD0; };\n"
			"Cp main(uint id : SV_VertexID) {\n"
			"  Cp o; o.pos = float4((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0, 0.0, 1.0); o.hsR = 0.0; return o;\n"
			"}\n";
		const char *dsSrc =
			"Texture2D<float4> dsTex : register(t0);\n"
			"struct Cp { float4 pos : POSITION; float hsR : TEXCOORD0; };\n"
			"struct PatchConst { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };\n"
			"struct DsOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
			"[domain(\"tri\")]\n"
			"DsOut main(PatchConst pc, float3 uvw : SV_DomainLocation, const OutputPatch<Cp, 3> p) {\n"
			"  DsOut o;\n"
			"  o.pos = p[0].pos * uvw.x + p[1].pos * uvw.y + p[2].pos * uvw.z;\n"
			"  float4 d = dsTex.Load(int3(0, 0, 0));\n"
			"  o.col = float4(d.r, p[0].hsR, d.b, 1.0);\n"
			"  return o;\n"
			"}\n";
		const auto vsPatchBlob = CompileHlsl(vsPatchSrc, "main", "vs_5_0");
		const auto hsBlob = CompileHlsl(hsSrc, "main", "hs_5_0");
		const auto dsBlob = CompileHlsl(dsSrc, "main", "ds_5_0");
		const uint64_t dsHash = DX12ModHashShaderBytecode(dsBlob->GetBufferPointer(), dsBlob->GetBufferSize());
		D3D12_GRAPHICS_PIPELINE_STATE_DESC tessPsoDesc = gsPsoDesc;
		tessPsoDesc.VS = { vsPatchBlob->GetBufferPointer(), vsPatchBlob->GetBufferSize() };
		tessPsoDesc.HS = { hsBlob->GetBufferPointer(), hsBlob->GetBufferSize() };
		tessPsoDesc.DS = { dsBlob->GetBufferPointer(), dsBlob->GetBufferSize() };
		tessPsoDesc.GS = {};
		tessPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
		ComPtr<ID3D12PipelineState> tessPso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&tessPsoDesc, IID_PPV_ARGS(&tessPso)), "create HS+DS PSO");

		std::ofstream(root) <<
			"[Constants]\n"
			"global $gs_cto = 0\n"
			"global $hs_cto = 0\n"
			"[ResourceGreen]\n"
			"filename = green.dds\n"
			"[ResourceBlue]\n"
			"filename = blue.dds\n"
			"[TextureOverrideFourByFour]\n"
			"match_type = Texture2D\n"
			"match_width = 4\n"
			"match_height = 4\n"
			"$gs_cto = $gs_cto + 1\n"
			"[ShaderOverrideGs]\n"
			"hash = " << HexHash16(gsHash) << "\n"
			"CheckTextureOverride = gs-t0\n"
			"gs-t0 = ResourceGreen\n"
			"[ShaderOverrideTess]\n"
			"hash = " << HexHash16(dsHash) << "\n"
			"CheckTextureOverride = hs-t0\n"
			"hs-t0 = ResourceGreen\n"
			"ds-t0 = ResourceBlue\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F5 6-stage HS/DS/GS INI");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create 6-stage SRV heap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC texSrvDesc{};
		texSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		texSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		texSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		texSrvDesc.Texture2D.MipLevels = 1;
		ctx.wrappedDevice->CreateShaderResourceView(gameRedTex.Get(), &texSrvDesc, srvHeap->GetCPUDescriptorHandleForHeapStart());
		const auto gpu0 = srvHeap->GetGPUDescriptorHandleForHeapStart();

		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(rs6.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, gpu0);
		ctx.list->SetGraphicsRootDescriptorTable(1, gpu0);
		ctx.list->SetGraphicsRootDescriptorTable(2, gpu0);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &scissor);
		// Draw 1: GS reads gs-t0 (game=RED, replaced with GREEN!)
		ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(gsPso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw 2: HS+DS reads hs-t0 (replaced GREEN -> G=1) and ds-t0 (replaced BLUE -> B=1, R=0) => CYAN (0,255,255)
		ctx.list->OMSetRenderTargets(1, &rt2H, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rt2H, black, 0, nullptr);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
		ctx.list->SetPipelineState(tessPso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		Vm::State vm;
		const auto pxGs = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxTess = ReadTexturePixel(ctx, rt2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxGs[0] == 0 && pxGs[1] == 255 && pxGs[2] == 0,
			"gs-t0 = ResourceGreen replaced geometry shader SRV on WARP GPU");
		ParityRequire(pxTess[0] == 0 && pxTess[1] == 255 && pxTess[2] == 255,
			"hs-t0 = ResourceGreen and ds-t0 = ResourceBlue replaced tessellation SRVs on WARP GPU");
		ParityRequire(vm.Evaluate(L"$gs_cto") == 2,
			"CheckTextureOverride matched on both gs-t0 and hs-t0");
		(void)srvInc;
	}

	// Shared 3-slot PS SRV root signature for Parts 2, 4, 5
	D3D12_DESCRIPTOR_RANGE ps3Range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 };
	D3D12_ROOT_PARAMETER ps3Param{};
	ps3Param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	ps3Param.DescriptorTable = { 1, &ps3Range };
	ps3Param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC ps3RsDesc{ 1, &ps3Param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> ps3RsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&ps3RsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &ps3RsBlob, &rsErr), "serialize ps3 RS");
	ComPtr<ID3D12RootSignature> ps3Rs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, ps3RsBlob->GetBufferPointer(), ps3RsBlob->GetBufferSize(), IID_PPV_ARGS(&ps3Rs)),
		"create ps3 RS");

	const char *vsFullSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
		"  return float4(p, 0.0, 1.0);\n"
		"}\n";
	const char *psSolidGreenSrc = "float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n";
	const char *psSolidRedSrc = "float4 main() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n";
	const char *psSampleT0Src =
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0, 0, 0)); }\n";
	const char *psIniParamsSrc =
		"Texture1D<float4> ip : register(t0);\n"
		"float4 main() : SV_Target { return ip.Load(int2(0, 0)); }\n";
	const char *psCombine3Src =
		"Texture2D<float4> t0 : register(t0);\n"
		"Texture2D<float4> t1 : register(t1);\n"
		"Texture2D<float4> t2 : register(t2);\n"
		"float4 main() : SV_Target {\n"
		"  return float4(t0.Load(int3(0,0,0)).r, t1.Load(int3(0,0,0)).g, t2.Load(int3(0,0,0)).b, 1.0);\n"
		"}\n";
	const auto vsFullBlob = CompileHlsl(vsFullSrc, "main", "vs_5_0");
	const auto psSolidGreenBlob = CompileHlsl(psSolidGreenSrc, "main", "ps_5_0");
	const auto psSolidRedBlob = CompileHlsl(psSolidRedSrc, "main", "ps_5_0");
	const auto psSampleT0Blob = CompileHlsl(psSampleT0Src, "main", "ps_5_0");
	const auto psIniParamsBlob = CompileHlsl(psIniParamsSrc, "main", "ps_5_0");
	const auto psCombine3Blob = CompileHlsl(psCombine3Src, "main", "ps_5_0");

	const uint64_t psSolidGreenHash = DX12ModHashShaderBytecode(psSolidGreenBlob->GetBufferPointer(), psSolidGreenBlob->GetBufferSize());
	const uint64_t psSampleT0Hash = DX12ModHashShaderBytecode(psSampleT0Blob->GetBufferPointer(), psSampleT0Blob->GetBufferSize());
	const uint64_t psIniParamsHash = DX12ModHashShaderBytecode(psIniParamsBlob->GetBufferPointer(), psIniParamsBlob->GetBufferSize());
	const uint64_t psCombine3Hash = DX12ModHashShaderBytecode(psCombine3Blob->GetBufferPointer(), psCombine3Blob->GetBufferSize());

	D3D12_GRAPHICS_PIPELINE_STATE_DESC basePso{};
	basePso.pRootSignature = ps3Rs.Get();
	basePso.VS = { vsFullBlob->GetBufferPointer(), vsFullBlob->GetBufferSize() };
	basePso.PS = { psSolidGreenBlob->GetBufferPointer(), psSolidGreenBlob->GetBufferSize() };
	basePso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	basePso.SampleMask = UINT_MAX;
	basePso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	basePso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	basePso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	basePso.NumRenderTargets = 1;
	basePso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	basePso.SampleDesc.Count = 1;

	ComPtr<ID3D12PipelineState> psoSolidGreen, psoSolidRed, psoSampleT0, psoIniParams, psoCombine3;
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&basePso, IID_PPV_ARGS(&psoSolidGreen)), "create psoSolidGreen");
	basePso.PS = { psSolidRedBlob->GetBufferPointer(), psSolidRedBlob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&basePso, IID_PPV_ARGS(&psoSolidRed)), "create psoSolidRed");
	basePso.PS = { psSampleT0Blob->GetBufferPointer(), psSampleT0Blob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&basePso, IID_PPV_ARGS(&psoSampleT0)), "create psoSampleT0");
	basePso.PS = { psIniParamsBlob->GetBufferPointer(), psIniParamsBlob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&basePso, IID_PPV_ARGS(&psoIniParams)), "create psoIniParams");
	basePso.PS = { psCombine3Blob->GetBufferPointer(), psCombine3Blob->GetBufferSize() };
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&basePso, IID_PPV_ARGS(&psoCombine3)), "create psoCombine3");

	// --- Part 2: o0..o7 / od redirect + restore + copy o0/od + CheckTextureOverride o0/od + ps-t0 = iniparams + cursor_mask ---
	{
		std::ofstream(root) <<
			"[Constants]\n"
			"global $o0_matched = 0\n"
			"global $od_matched = 0\n"
			"global $rt_slot = 0\n"
			"[ResourceCustomRt]\n"
			"type = Texture2D\n"
			"width = 4\n"
			"height = 4\n"
			"format = R8G8B8A8_UNORM\n"
			"bind_flags = render_target shader_resource\n"
			"[ResourceCapturedO0]\n"
			"[ResourceCapturedOd]\n"
			"[ResourceCursorMask]\n"
			"[TextureOverrideRt4]\n"
			"match_type = Texture2D\n"
			"match_width = 4\n"
			"match_height = 4\n"
			"match_bind_flags = +render_target\n"
			"$o0_matched = $o0_matched + 1\n"
			"[TextureOverrideDepth4]\n"
			"match_type = Texture2D\n"
			"match_width = 4\n"
			"match_height = 4\n"
			"match_bind_flags = +depth_stencil\n"
			"$od_matched = $od_matched + 1\n"
			"[ShaderOverrideRedirectRt]\n"
			"hash = " << HexHash16(psSolidGreenHash) << "\n"
			"CheckTextureOverride = o[$rt_slot]\n"
			"CheckTextureOverride = od\n"
			"ResourceCapturedO0 = copy o0\n"
			"ResourceCapturedOd = copy od\n"
			"ResourceCursorMask = ref cursor_mask\n"
			"o[$rt_slot] = ResourceCustomRt\n"
			"[ShaderOverrideShowCustomRt]\n"
			"hash = " << HexHash16(psSampleT0Hash) << "\n"
			"ps-t0 = ResourceCustomRt\n"
			"[ShaderOverrideIniParams]\n"
			"hash = " << HexHash16(psIniParamsHash) << "\n"
			"x0 = 0.25\n"
			"y0 = 0.5\n"
			"z0 = 1.0\n"
			"w0 = 1.0\n"
			"ps-t0 = iniparams\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F5 output target & iniparams INI");
		DX12ModRefreshRuntimeStateAfterReload();
		ParityRequire(gDX12CallerOutputGeneration.load(std::memory_order_acquire) != 0,
			"o0/od actions arm caller output tracking");

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create Part2 SRV heap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC texSrvDesc{};
		texSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		texSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		texSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		texSrvDesc.Texture2D.MipLevels = 1;
		for (UINT i = 0; i < 3; ++i) {
			ctx.wrappedDevice->CreateShaderResourceView(gameRedTex.Get(), &texSrvDesc,
				D3D12_CPU_DESCRIPTOR_HANDLE{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * srvInc });
		}
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(ps3Rs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &scissor);

		// Draw 1: Solid GREEN redirected into o0 = ResourceCustomRt (leaves rt1 BLACK!)
		ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, &dsvH);
		ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
		ctx.list->SetPipelineState(psoSolidGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Draw 2: Unoverridden Solid RED must land in restored caller rt1!
		ctx.list->SetPipelineState(psoSolidRed.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Draw 3: Sample ResourceCustomRt into rt2 -> must read GREEN written by Draw 1!
		ctx.list->OMSetRenderTargets(1, &rt2H, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rt2H, black, 0, nullptr);
		ctx.list->SetPipelineState(psoSampleT0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		Vm::State vm;
		const auto pxRt1 = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxRt2 = ReadTexturePixel(ctx, rt2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxRt1[0] == 255 && pxRt1[1] == 0 && pxRt1[2] == 0,
			"caller o0 restored after o[$rt_slot] = ResourceCustomRt redirect");
		ParityRequire(pxRt2[0] == 0 && pxRt2[1] == 255 && pxRt2[2] == 0,
			"Draw 1 rendered green into ResourceCustomRt and Draw 3 sampled it");
		ParityRequire(vm.Evaluate(L"$o0_matched") == 1 && vm.Evaluate(L"$od_matched") == 1,
			"CheckTextureOverride matched on dynamic o[$rt_slot] and od");
		{
			AcquireSRWLockShared(&gModLock);
			const auto itO0 = gLoadedResources.find(L"ResourceCapturedO0");
			const auto itOd = gLoadedResources.find(L"ResourceCapturedOd");
			const bool hasO0 = itO0 != gLoadedResources.end() && itO0->second.primaryTextureView && itO0->second.primaryTextureView->resource;
			const bool hasOd = itOd != gLoadedResources.end() && itOd->second.primaryTextureView && itOd->second.primaryTextureView->resource;
			ReleaseSRWLockShared(&gModLock);
			ParityRequire(hasO0 && hasOd, "copy o0 and copy od produced resident GPU texture snapshots");
		}

		// Test ps-t0 = iniparams
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(ps3Rs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &scissor);
		ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
		ctx.list->SetPipelineState(psoIniParams.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxIp = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxIp[0] >= 62 && pxIp[0] <= 66 && pxIp[1] >= 126 && pxIp[1] <= 130 && pxIp[2] == 255 && pxIp[3] == 255,
			"ps-t0 = iniparams uploaded and sampled live IniParams (0.25, 0.5, 1.0, 1.0)");
	}

	// --- Part 3: Stream Output (so0..so3, so[$i]) override, GPU stream-out readback & caller restore ---
	{
		const char *vsSoSrc =
			"float4 main(uint id : SV_VertexID) : POSITION {\n"
			"  return float4(float(id) + 1.0, 2.0, 3.0, 4.0);\n"
			"}\n";
		const auto vsSoBlob = CompileHlsl(vsSoSrc, "main", "vs_5_0");
		const uint64_t vsSoHash = DX12ModHashShaderBytecode(vsSoBlob->GetBufferPointer(), vsSoBlob->GetBufferSize());

		D3D12_SO_DECLARATION_ENTRY soDecl{ 0, "POSITION", 0, 0, 4, 0 };
		UINT soStride = 16;
		D3D12_ROOT_SIGNATURE_DESC emptyRsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT };
		ComPtr<ID3DBlob> emptyRsBlob;
		ParityCheckHr(D3D12SerializeRootSignature(&emptyRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &emptyRsBlob, &rsErr), "serialize SO RS");
		ComPtr<ID3D12RootSignature> soRs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, emptyRsBlob->GetBufferPointer(), emptyRsBlob->GetBufferSize(), IID_PPV_ARGS(&soRs)),
			"create SO RS");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC soPsoDesc{};
		soPsoDesc.pRootSignature = soRs.Get();
		soPsoDesc.VS = { vsSoBlob->GetBufferPointer(), vsSoBlob->GetBufferSize() };
		soPsoDesc.StreamOutput = { &soDecl, 1, &soStride, 1, D3D12_SO_NO_RASTERIZED_STREAM };
		soPsoDesc.SampleMask = UINT_MAX;
		soPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		soPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		soPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
		soPsoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> soPso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&soPsoDesc, IID_PPV_ARGS(&soPso)), "create SO PSO");

		std::ofstream(root) <<
			"[Constants]\n"
			"global $so_slot = 0\n"
			"[ResourceSoOut]\n"
			"type = Buffer\n"
			"stride = 16\n"
			"byte_width = 256\n"
			"bind_flags = stream_output vertex_buffer\n"
			"[ShaderOverrideSo]\n"
			"hash = " << HexHash16(vsSoHash) << "\n"
			"so[$so_slot] = ResourceSoOut\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F5 stream output INI");
		DX12ModRefreshRuntimeStateAfterReload();

		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(soRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
		ctx.list->SetPipelineState(soPso.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		ComPtr<ID3D12Resource> soBuf;
		{
			AcquireSRWLockShared(&gModLock);
			const auto it = gLoadedResources.find(L"ResourceSoOut");
			if (it != gLoadedResources.end() && it->second.soBuffer)
				soBuf = it->second.soBuffer;
			ReleaseSRWLockShared(&gModLock);
		}
		ParityRequire(soBuf != nullptr, "ResourceSoOut stream output buffer created");
		constexpr D3D12_RESOURCE_STATES kSoReadState =
			D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;
		const auto words = ReadBufferUints(ctx, soBuf.Get(), kSoReadState, 12);
		float floats[12]{};
		std::memcpy(floats, words.data(), sizeof(floats));
		ParityRequire(floats[0] == 1.f && floats[1] == 2.f && floats[2] == 3.f && floats[3] == 4.f &&
			floats[4] == 2.f && floats[8] == 3.f,
			"so[$so_slot] = ResourceSoOut captured 3 streamed vertices on WARP GPU");
	}

	// --- Part 4 & 5: Dynamic slots (ps-t[$i], vb[$i], cs-t[$i]), slot ranges (ps-t[0:2], cs-t[0:1]), broadcast, Pool<->Slot ranges, overlapping ranges, & range CheckTextureOverride ---
	{
		std::ofstream(root) <<
			"[Constants]\n"
			"global $mode = 0\n"
			"global $dyn_slot = 1\n"
			"global $range_start = 0\n"
			"global $range_end = 2\n"
			"global $cto_hits = 0\n"
			"global $cto_after_abort = 0\n"
			"global $do_abort = 0\n"
			"[ResourceRed]\n"
			"filename = red.dds\n"
			"[ResourceGreen]\n"
			"filename = green.dds\n"
			"[ResourceBlue]\n"
			"filename = blue.dds\n"
			"[PoolSrc]\n"
			"pool_size = 4\n"
			"[PoolDst]\n"
			"pool_size = 4\n"
			"[TextureOverrideOneByOne]\n"
			"match_type = Texture2D\n"
			"match_width = 1\n"
			"match_height = 1\n"
			"$cto_hits = $cto_hits + 1\n"
			"if $do_abort && $cto_hits == 2\n"
			"  pre handling = abort\n"
			"endif\n"
			"[ShaderOverrideRanges]\n"
			"hash = " << HexHash16(psCombine3Hash) << "\n"
			"if $mode == 0\n"
			"  ps-t[$dyn_slot] = ResourceGreen\n"
			"  ps-t[-1] = ResourceBlue\n"
			"  ps-t[128] = ResourceBlue\n"
			"endif\n"
			"if $mode == 1\n"
			"  ps-t[$range_start:$range_end] = ResourceGreen\n"
			"endif\n"
			"if $mode == 2\n"
			"  PoolSrc[0] = ref ResourceRed\n"
			"  PoolSrc[1] = ref ResourceGreen\n"
			"  PoolSrc[2] = ref ResourceBlue\n"
			"  ps-t[0:2] = ref PoolSrc[0:2]\n"
			"  ps-t[0:1] = ref PoolSrc[0:2]\n"
			"endif\n"
			"if $mode == 3\n"
			"  PoolSrc[0] = ref ResourceRed\n"
			"  PoolSrc[1] = ref ResourceGreen\n"
			"  PoolSrc[2] = ref ResourceBlue\n"
			"  ps-t[0:2] = ref PoolSrc[0:2]\n"
			"  PoolDst[0:2] = ref ps-t[0:2]\n"
			"  ps-t[0:2] = null\n"
			"  ps-t[0:2] = ref PoolDst[0:2]\n"
			"  CheckTextureOverride = PoolDst[0:2]\n"
			"endif\n"
			"if $mode == 4\n"
			"  ps-t0 = ResourceRed\n"
			"  ps-t1 = ResourceGreen\n"
			"  ps-t2 = ResourceBlue\n"
			"  ps-t[1:2] = ref ps-t[0:1]\n"
			"endif\n"
			"if $mode == 5\n"
			"  ps-t[0:2] = ResourceGreen\n"
			"  CheckTextureOverride = ps-t[0:2]\n"
			"  $cto_after_abort = 1\n"
			"endif\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F5 dynamic slots and slot ranges INI");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create Part4/5 SRV heap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC texSrvDesc{};
		texSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		texSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		texSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		texSrvDesc.Texture2D.MipLevels = 1;
		// Game binds [RED, RED, BLUE] at t0, t1, t2
		ctx.wrappedDevice->CreateShaderResourceView(gameRedTex.Get(), &texSrvDesc,
			D3D12_CPU_DESCRIPTOR_HANDLE{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 0 * SIZE_T(srvInc) });
		ctx.wrappedDevice->CreateShaderResourceView(gameRedTex.Get(), &texSrvDesc,
			D3D12_CPU_DESCRIPTOR_HANDLE{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 1 * SIZE_T(srvInc) });
		ctx.wrappedDevice->CreateShaderResourceView(gameBlueTex.Get(), &texSrvDesc,
			D3D12_CPU_DESCRIPTOR_HANDLE{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 2 * SIZE_T(srvInc) });
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

		const auto runMode = [&](double mode) {
			Vm::SetGlobal(L"$mode", mode);
			ctx.Reset();
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(ps3Rs.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &scissor);
			ctx.list->OMSetRenderTargets(1, &rt1H, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
			ctx.list->SetPipelineState(psoCombine3.Get());
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			return ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		};

		// Mode 0: dynamic ps-t[1] = ResourceGreen (t0=game RED, t1=GREEN, t2=game BLUE) => WHITE (255,255,255); out-of-bounds ignored!
		const auto px0 = runMode(0.0);
		ParityRequire(px0[0] == 255 && px0[1] == 255 && px0[2] == 255,
			"dynamic ps-t[$dyn_slot] bound green to t1 while ignoring out-of-bounds slots");

		// Mode 1: broadcast ps-t[0:2] = ResourceGreen => t0.r=0, t1.g=255, t2.b=0 => GREEN (0,255,0)
		const auto px1 = runMode(1.0);
		ParityRequire(px1[0] == 0 && px1[1] == 255 && px1[2] == 0,
			"slot range broadcast ps-t[0:2] = ResourceGreen bound green to all 3 slots");

		// Mode 2: PoolSrc[0:2] -> ps-t[0:2] ([R,G,B] => WHITE) and mismatched ps-t[0:1]=PoolSrc[0:2] safely ignored
		const auto px2 = runMode(2.0);
		ParityRequire(px2[0] == 255 && px2[1] == 255 && px2[2] == 255,
			"pool range -> slot range bound [R,G,B] and ignored mismatched range size");

		// Mode 3: ps-t[0:2] -> PoolDst[0:2] -> clear -> PoolDst[0:2] -> ps-t[0:2] + CheckTextureOverride=PoolDst[0:2] (3 hits!)
		Vm::SetGlobal(L"$cto_hits", 0.0);
		Vm::SetGlobal(L"$do_abort", 0.0);
		const auto px3 = runMode(3.0);
		Vm::State vm;
		ParityRequire(px3[0] == 255 && px3[1] == 255 && px3[2] == 255 && vm.Evaluate(L"$cto_hits") == 3,
			"slot range -> pool range round-trip and CheckTextureOverride = PoolDst[0:2] hit all 3 elements");

		// Mode 4: overlapping slot-to-slot range ps-t[1:2] = ref ps-t[0:1] shifts [R,G,B] -> [R,R,G] => (255,0,0)
		const auto px4 = runMode(4.0);
		ParityRequire(px4[0] == 255 && px4[1] == 0 && px4[2] == 0,
			"overlapping slot-to-slot range ps-t[1:2] = ref ps-t[0:1] snapshotted before writing");

		// Mode 5: CheckTextureOverride = ps-t[0:2] with abort on 2nd match stops at 2 hits and aborts caller pre!
		Vm::SetGlobal(L"$cto_hits", 0.0);
		Vm::SetGlobal(L"$cto_after_abort", 0.0);
		Vm::SetGlobal(L"$do_abort", 1.0);
		runMode(5.0);
		ParityRequire(vm.Evaluate(L"$cto_hits") == 2 && vm.Evaluate(L"$cto_after_abort") == 0,
			"CheckTextureOverride = ps-t[0:2] stopped on 2nd match and propagated handling=abort");
	}

	// --- Part 6: Compute dynamic slots (cs-t[$i]) & slot ranges (cs-t[0:1]) ---
	{
		const char *cs2Src =
			"StructuredBuffer<uint> src0 : register(t0);\n"
			"StructuredBuffer<uint> src1 : register(t1);\n"
			"RWStructuredBuffer<uint> dst : register(u0);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() {\n"
			"  dst[0] = src0[0];\n"
			"  dst[1] = src1[0];\n"
			"}\n";
		const auto cs2Blob = CompileHlsl(cs2Src, "main", "cs_5_0");
		const uint64_t cs2Hash = DX12ModHashShaderBytecode(cs2Blob->GetBufferPointer(), cs2Blob->GetBufferSize());

		D3D12_DESCRIPTOR_RANGE csRanges[2]{};
		csRanges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
		csRanges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER csParams[2]{};
		csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		csParams[0].DescriptorTable = { 1, &csRanges[0] };
		csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		csParams[1].DescriptorTable = { 1, &csRanges[1] };
		D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 2, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> csRsBlob;
		ParityCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr), "serialize F5 CS RS");
		ComPtr<ID3D12RootSignature> csRs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)),
			"create F5 CS RS");
		D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{ csRs.Get(), { cs2Blob->GetBufferPointer(), cs2Blob->GetBufferSize() }, 0, {}, D3D12_PIPELINE_STATE_FLAG_NONE };
		ComPtr<ID3D12PipelineState> csPso;
		ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "create F5 CS PSO");

		D3D12_RESOURCE_DESC bufDesc{};
		bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bufDesc.Width = 256;
		bufDesc.Height = 1;
		bufDesc.DepthOrArraySize = 1;
		bufDesc.MipLevels = 1;
		bufDesc.SampleDesc.Count = 1;
		bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> gameSrc;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&gameSrc)),
			"create F5 cs gameSrc");
		{
			void *mapped = nullptr;
			ParityCheckHr(gameSrc->Map(0, nullptr, &mapped), "map F5 cs gameSrc");
			const uint32_t v = 0x10101010u;
			std::memcpy(mapped, &v, sizeof(v));
			gameSrc->Unmap(0, nullptr);
		}
		bufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> csDst;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&csDst)),
			"create F5 csDst");

		std::ofstream(root) <<
			"[Constants]\n"
			"global $cs_a = 0\n"
			"global $cs_b = 1\n"
			"[ResourceCsA]\n"
			"type = StructuredBuffer\n"
			"stride = 4\n"
			"filename = cs_a.buf\n"
			"[ShaderOverrideCsRange]\n"
			"hash = " << HexHash16(cs2Hash) << "\n"
			"cs-t[$cs_a:$cs_b] = ResourceCsA\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F5 compute range INI");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_DESCRIPTOR_HEAP_DESC csHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> csHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&csHeapDesc, IID_PPV_ARGS(&csHeap)), "create F5 CS heap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC srvD{};
		srvD.Format = DXGI_FORMAT_UNKNOWN;
		srvD.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvD.Buffer = { 0, 1, 4, D3D12_BUFFER_SRV_FLAG_NONE };
		ctx.wrappedDevice->CreateShaderResourceView(gameSrc.Get(), &srvD, csHeap->GetCPUDescriptorHandleForHeapStart());
		ctx.wrappedDevice->CreateShaderResourceView(gameSrc.Get(), &srvD,
			D3D12_CPU_DESCRIPTOR_HANDLE{ csHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(inc) });
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavD{};
		uavD.Format = DXGI_FORMAT_UNKNOWN;
		uavD.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavD.Buffer = { 0, 4, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE };
		ctx.wrappedDevice->CreateUnorderedAccessView(csDst.Get(), nullptr, &uavD,
			D3D12_CPU_DESCRIPTOR_HANDLE{ csHeap->GetCPUDescriptorHandleForHeapStart().ptr + 2 * SIZE_T(inc) });

		ID3D12DescriptorHeap *heaps[] = { csHeap.Get() };
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0, csHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetComputeRootDescriptorTable(1,
			D3D12_GPU_DESCRIPTOR_HANDLE{ csHeap->GetGPUDescriptorHandleForHeapStart().ptr + 2 * UINT64(inc) });
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->Dispatch(1, 1, 1);
		ctx.SubmitAndWait();

		const auto out = ReadBufferUints(ctx, csDst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 2);
		ParityRequire(out[0] == csValA && out[1] == csValA,
			"compute slot range cs-t[$cs_a:$cs_b] = ResourceCsA broadcast to both t0 and t1 on WARP GPU");
	}

	// Clean up
	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F5 test");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F5 6-stage targets, output/SO targets, dynamic slots, and slot ranges");
}

void TestCopyOptionsRegionAndResourceOptions(ID3D12Device *rawDevice)
{
	using namespace Bunny;
	using Vm = MigotoCommandVmUtils;

	// --- Part 1: Parser coverage for [Resource*] options, copy options, Region refs, and reuse_unchanged validation ---
	{
		IniDocument doc;
		const wchar_t *iniText =
			L"[ResourceRich]\n"
			L"type = Texture3D\n"
			L"width = 4\n"
			L"height = 4\n"
			L"depth = 2\n"
			L"msaa = 4\n"
			L"msaa_quality = 0\n"
			L"width_multiply = 0.5\n"
			L"height_multiply = 0.25\n"
			L"format = R8G8B8A8_UNORM\n"
			L"bind_flags = render_target shader_resource\n"
			L"misc_flags = texturecube generate_mips\n"
			L"match_dhash = deadbeefcafebabe\n"
			L"match_confidence = 1.5\n"
			L"[ResourceRawBuf]\n"
			L"type = RWByteAddressBuffer\n"
			L"byte_width = 64\n"
			L"bind_flags = shader_resource\n"
			L"misc_flags = buffer_allow_raw_views\n"
			L"original_dhash = 0123456789abcdef\n"
			L"match_confidence = 0.8\n"
			L"[PoolLegacyHash]\n"
			L"original_dhash = fedcba9876543210\n"
			L"MATCH_DHASH = \n"
			L"[PoolFirstHash]\n"
			L"original_dhash = 1\n"
			L"match_dhash =\n"
			L"MATCH_DHASH = 0\n"
			L"match_dhash = 2\n"
			L"[ResourceEmptyHash]\n"
			L"original_dhash = 1\n"
			L"MATCH_DHASH = \n"
			L"match_dhash = 2\n"
			L"[ResourceInvalidHash]\n"
			L"match_dhash = invalid\n"
			L"original_dhash = 3\n"
			L"[ResourceZeroHash]\n"
			L"original_dhash = 4\n"
			L"match_dhash = 0\n"
			L"[CommandListOps]\n"
			L"ResourceA = copy_desc o0\n"
			L"ResourceB = copy_description ps-t0 mono no_view_cache\n"
			L"ResourceC = copy reuse_unchanged oD unless_null\n"
			L"ResourceD = ref ResourceRawBuf->Region(16, 32)\n"
			L"ResourceE = copy_desc ResourceRawBuf->Region(0, 32)\n"
			L"o0 = ref ResourceA set_viewport\n"
			L"cs-t0 = ref raw ResourceRawBuf\n"
			L"ps-cb0 = ref ResourceRawBuf->Region(0, 256)\n"
			L"ResourceBadReuse1 = copy reuse_unchanged o0\n"
			L"ResourceBadReuse2 = ref reuse_unchanged oD\n"
			L"ResourceBadReuse3 = copy_desc reuse_unchanged oD\n"
			L"ps-t0 = copy reuse_unchanged oD\n";
		ParityRequire(doc.Parse(iniText), "parse F6 INI document");

		ResourceMap resources;
		FileTexturePoolMap pools;
		Vm::GlobalVariables globals;
		std::vector<std::wstring> warnings;
		MigotoResourceParser::ParseSections(doc, resources, TextureColorSpace::Automatic, 0, globals, warnings, &pools);

		const auto richIt = resources.find(L"ResourceRich");
		ParityRequire(richIt != resources.end(), "ResourceRich parsed");
		const auto &rich = richIt->second;
		ParityRequire(rich.textureDepth == 2 && rich.msaaCount == 4 && rich.msaaQuality == 0 &&
			rich.widthMultiply == 0.5f && rich.heightMultiply == 0.25f &&
			rich.hasMatchDhash && rich.matchDhash == 0xdeadbeefcafebabeULL &&
			rich.matchConfidence == 1.0f &&
			(rich.miscFlagsMask & static_cast<uint32_t>(ResourceMiscFlags::TextureCube)) != 0 &&
			(rich.miscFlagsMask & static_cast<uint32_t>(ResourceMiscFlags::GenerateMips)) != 0 &&
			(rich.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)) != 0,
			"ResourceRich parsed depth/msaa/multipliers/misc_flags/bind_flags/match_dhash/clamped match_confidence");

		const auto rawIt = resources.find(L"ResourceRawBuf");
		ParityRequire(rawIt != resources.end(), "ResourceRawBuf parsed");
		const auto &rawBuf = rawIt->second;
		ParityRequire(rawBuf.bufferUavBinding.has_value() && !*rawBuf.bufferUavBinding &&
			(rawBuf.miscFlagsMask & static_cast<uint32_t>(ResourceMiscFlags::BufferAllowRawViews)) != 0 &&
			rawBuf.hasMatchDhash && rawBuf.matchDhash == 0x0123456789abcdefULL &&
			std::fabs(rawBuf.matchConfidence - 0.8f) < 1e-5f,
			"RWByteAddressBuffer respected bind_flags, misc_flags, original_dhash, match_confidence");
		const auto &legacyHash = pools.at(L"poollegacyhash")->resource;
		ParityRequire(legacyHash.hasMatchDhash && legacyHash.matchDhash == 0xfedcba9876543210ULL,
			"pool templates skip empty match_dhash and fall back to original_dhash");
		const auto &firstHash = pools.at(L"poolfirsthash")->resource;
		ParityRequire(firstHash.hasMatchDhash && firstHash.matchDhash == 0,
			"pool templates use the first nonempty match_dhash even when zero, ahead of the alias and later duplicates");
		ParityRequire(!resources.at(L"ResourceEmptyHash").hasMatchDhash &&
			!resources.at(L"ResourceInvalidHash").hasMatchDhash,
			"empty or invalid match_dhash masks original_dhash and later duplicates");
		ParityRequire(resources.at(L"ResourceZeroHash").hasMatchDhash &&
			resources.at(L"ResourceZeroHash").matchDhash == 0,
			"explicit zero match_dhash overrides original_dhash");

		CommandListMap lists;
		MigotoCommandListParser::ParseSections(doc, &lists);
		const auto clIt = lists.find(L"CommandListOps");
		ParityRequire(clIt != lists.end(), "CommandListOps parsed");
		// Exactly the 8 valid commands survive; all 4 invalid reuse_unchanged lines are rejected.
		ParityRequire(clIt->second.actions.size() == 8, "valid F6 actions parsed and invalid reuse_unchanged rejected");
		ParityRequire(HasCopyOption(clIt->second.actions[0].copyOptions, ResourceCopyOptionFlags::CopyDesc), "copy_desc flag");
		ParityRequire(HasCopyOption(clIt->second.actions[1].copyOptions, ResourceCopyOptionFlags::CopyDesc) &&
			HasCopyOption(clIt->second.actions[1].copyOptions, ResourceCopyOptionFlags::Mono) &&
			HasCopyOption(clIt->second.actions[1].copyOptions, ResourceCopyOptionFlags::NoViewCache),
			"copy_description + mono + no_view_cache flags");
		ParityRequire(HasCopyOption(clIt->second.actions[2].copyOptions, ResourceCopyOptionFlags::ReuseUnchanged) &&
			HasCopyOption(clIt->second.actions[2].copyOptions, ResourceCopyOptionFlags::UnlessNull),
			"copy reuse_unchanged oD unless_null accepted");
		ParityRequire(clIt->second.actions[3].bufferRegion && clIt->second.actions[3].bufferRegion->IsReference(),
			"ResourceD = ref ResourceRawBuf->Region parsed as reference");
		ParityRequire(clIt->second.actions[4].bufferRegion && clIt->second.actions[4].bufferRegion->IsCopyDesc(),
			"ResourceE = copy_desc ResourceRawBuf->Region parsed as copy_desc");
		ParityRequire(HasCopyOption(clIt->second.actions[5].copyOptions, ResourceCopyOptionFlags::SetViewport),
			"o0 = ref ResourceA set_viewport flag");
		ParityRequire(HasCopyOption(clIt->second.actions[6].copyOptions, ResourceCopyOptionFlags::RawView),
			"cs-t0 = ref raw ResourceRawBuf flag");
		ParityRequire(clIt->second.actions[7].kind == CommandListActionKind::SetConstantBuffer &&
			clIt->second.actions[7].bufferRegion && clIt->second.actions[7].bufferRegion->IsReference(),
			"ps-cb0 = ref ResourceRawBuf->Region parsed as CBV region ref");
	}

	ParityGpuContext ctx(rawDevice);

	const auto dir = CreateParityTempDir(L"f6-copy-region-res-");
	const auto root = dir / L"d3dx.ini";

	// Helper textures and upload buffers on disk
	WriteSolidRgba8Dds(dir / L"red4.dds", 255, 0, 0, 255);
	{
		// 512-byte CB: [0..255] = float4(1, 0, 0, 1) (RED); [256..511] = float4(0, 0, 1, 1) (BLUE)
		std::vector<float> cbData(128, 0.0f);
		cbData[0] = 1.0f; cbData[1] = 0.0f; cbData[2] = 0.0f; cbData[3] = 1.0f;
		cbData[64] = 0.0f; cbData[65] = 0.0f; cbData[66] = 1.0f; cbData[67] = 1.0f;
		std::ofstream out(dir / L"big_cb.buf", std::ios::binary);
		out.write(reinterpret_cast<const char *>(cbData.data()), cbData.size() * sizeof(float));
	}
	{
		// 64-byte source buffer with non-zero pattern (to prove copy_desc creates zeroed storage without copying!)
		const uint32_t pat[16] = {
			0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
			0x55555555u, 0x66666666u, 0x77777777u, 0x88888888u,
			0x99999999u, 0xAAAAAAAAu, 0xBBBBBBBBu, 0xCCCCCCCCu,
			0xDDDDDDDDu, 0xEEEEEEEEu, 0xFFFFFFFFu, 0x12345678u
		};
		std::ofstream out(dir / L"src64.buf", std::ios::binary);
		out.write(reinterpret_cast<const char *>(pat), sizeof(pat));
	}
	{
		// 96-byte VB: 6 vertices (stride 16 = float4 pos/color):
		// First 3 vertices (bytes 0..47): triangle with z=0 (mapped to RED by VS/PS)
		// Second 3 vertices (bytes 48..95): fullscreen triangle with w=1 (mapped to GREEN)
		const float vbData[24] = {
			// Region 0 (first 3 verts): color = 0.0 (RED)
			-1.0f,  1.0f, 0.0f, 0.0f,
			 3.0f,  1.0f, 0.0f, 0.0f,
			-1.0f, -3.0f, 0.0f, 0.0f,
			// Region 1 (bytes 48..95): color = 1.0 (GREEN)
			-1.0f,  1.0f, 0.0f, 1.0f,
			 3.0f,  1.0f, 0.0f, 1.0f,
			-1.0f, -3.0f, 0.0f, 1.0f,
		};
		std::ofstream out(dir / L"big_vb.buf", std::ios::binary);
		out.write(reinterpret_cast<const char *>(vbData), sizeof(vbData));
	}

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
	uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;

	D3D12_RESOURCE_DESC rtDesc{};
	rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rtDesc.Width = 4;
	rtDesc.Height = 4;
	rtDesc.DepthOrArraySize = 1;
	rtDesc.MipLevels = 1;
	rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtDesc.SampleDesc.Count = 1;
	rtDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rtMain, rtOut;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtMain)), "create F6 rtMain");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtOut)), "create F6 rtOut");
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create F6 RTV heap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtMainH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtOutH{ rtMainH.ptr + SIZE_T(rtvInc) };
	ctx.wrappedDevice->CreateRenderTargetView(rtMain.Get(), nullptr, rtMainH);
	ctx.wrappedDevice->CreateRenderTargetView(rtOut.Get(), nullptr, rtOutH);

	D3D12_RESOURCE_DESC dsvResDesc{};
	dsvResDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	dsvResDesc.Width = 4;
	dsvResDesc.Height = 4;
	dsvResDesc.DepthOrArraySize = 1;
	dsvResDesc.MipLevels = 1;
	dsvResDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	dsvResDesc.SampleDesc.Count = 1;
	dsvResDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	dsvResDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> depthTex;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &dsvResDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&depthTex)), "create F6 depthTex");
	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "create F6 DSV heap");
	D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
	dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
	dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	const D3D12_CPU_DESCRIPTOR_HANDLE dsvH = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateDepthStencilView(depthTex.Get(), &dsvDesc, dsvH);

	// Shared graphics root signature: param 0 = SRV table (t0), param 1 = CBV table (b0), param 2 = Root CBV (b1)
	D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_DESCRIPTOR_RANGE cbvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER gfxParams[3]{};
	gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[0].DescriptorTable = { 1, &srvRange };
	gfxParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[1].DescriptorTable = { 1, &cbvRange };
	gfxParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	gfxParams[2].Descriptor = { 1, 0 };
	gfxParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 3, gfxParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> gfxRsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &rsErr), "serialize F6 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)),
		"create F6 gfx RS");

	const char *vsFullSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
		"  return float4(p, 0.0, 1.0);\n"
		"}\n";
	const char *psGreenSrc = "float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n";
	const char *psBlueSrc = "float4 main() : SV_Target { return float4(0.0, 0.0, 1.0, 1.0); }\n";
	const char *psSampleT0Src =
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0, 0, 0)); }\n";
	const char *psSampleT0At11Src =
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(1, 1, 0)); }\n";
	const char *psReadCb0TableSrc =
		"cbuffer Cb0 : register(b0) { float4 color0; };\n"
		"float4 main() : SV_Target { return color0; }\n";
	const char *psReadCb1RootSrc =
		"cbuffer Cb1 : register(b1) { float4 color1; };\n"
		"float4 main() : SV_Target { return float4(color1.r, color1.g, color1.b, 0.5); }\n";
	const char *vsVbSrc =
		"struct VsOut { float4 pos : SV_Position; float flag : TEXCOORD0; };\n"
		"VsOut main(float4 v : POSITION) {\n"
		"  VsOut o; o.pos = float4(v.xy, 0.0, 1.0); o.flag = v.w; return o;\n"
		"}\n";
	const char *psVbFlagSrc =
		"struct PsIn { float4 pos : SV_Position; float flag : TEXCOORD0; };\n"
		"float4 main(PsIn i) : SV_Target { return i.flag > 0.5 ? float4(0,1,0,1) : float4(1,0,0,1); }\n";

	const auto vsFullBlob = CompileHlsl(vsFullSrc, "main", "vs_5_0");
	const auto psGreenBlob = CompileHlsl(psGreenSrc, "main", "ps_5_0");
	const auto psBlueBlob = CompileHlsl(psBlueSrc, "main", "ps_5_0");
	const auto psSampleT0Blob = CompileHlsl(psSampleT0Src, "main", "ps_5_0");
	const auto psSampleT0At11Blob = CompileHlsl(psSampleT0At11Src, "main", "ps_5_0");
	const auto psReadCb0TableBlob = CompileHlsl(psReadCb0TableSrc, "main", "ps_5_0");
	const auto psReadCb1RootBlob = CompileHlsl(psReadCb1RootSrc, "main", "ps_5_0");
	const auto vsVbBlob = CompileHlsl(vsVbSrc, "main", "vs_5_0");
	const auto psVbFlagBlob = CompileHlsl(psVbFlagSrc, "main", "ps_5_0");

	const uint64_t psGreenHash = DX12ModHashShaderBytecode(psGreenBlob->GetBufferPointer(), psGreenBlob->GetBufferSize());
	const uint64_t psBlueHash = DX12ModHashShaderBytecode(psBlueBlob->GetBufferPointer(), psBlueBlob->GetBufferSize());
	const uint64_t psSampleT0Hash = DX12ModHashShaderBytecode(psSampleT0Blob->GetBufferPointer(), psSampleT0Blob->GetBufferSize());
	const uint64_t psSampleT0At11Hash = DX12ModHashShaderBytecode(psSampleT0At11Blob->GetBufferPointer(), psSampleT0At11Blob->GetBufferSize());
	const uint64_t psReadCb0TableHash = DX12ModHashShaderBytecode(psReadCb0TableBlob->GetBufferPointer(), psReadCb0TableBlob->GetBufferSize());
	const uint64_t psReadCb1RootHash = DX12ModHashShaderBytecode(psReadCb1RootBlob->GetBufferPointer(), psReadCb1RootBlob->GetBufferSize());
	const uint64_t psVbFlagHash = DX12ModHashShaderBytecode(psVbFlagBlob->GetBufferPointer(), psVbFlagBlob->GetBufferSize());
	ParityRequire(psGreenHash != psBlueHash && psSampleT0Hash != psSampleT0At11Hash &&
		psReadCb0TableHash != psReadCb1RootHash, "F6 test shaders have distinct hashes");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC basePso{};
	basePso.pRootSignature = gfxRs.Get();
	basePso.VS = { vsFullBlob->GetBufferPointer(), vsFullBlob->GetBufferSize() };
	basePso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	basePso.SampleMask = UINT_MAX;
	basePso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	basePso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	basePso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	basePso.NumRenderTargets = 1;
	basePso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	basePso.SampleDesc.Count = 1;

	auto makePso = [&](ID3DBlob *ps, bool withDepth = false) {
		auto d = basePso;
		d.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		if (withDepth) {
			d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
			d.DepthStencilState.DepthEnable = FALSE;
		}
		ComPtr<ID3D12PipelineState> pso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)), "create F6 graphics PSO");
		return pso;
	};
	const auto psoGreen = makePso(psGreenBlob.Get(), true);
	const auto psoBlue = makePso(psBlueBlob.Get(), true);
	const auto psoSampleT0 = makePso(psSampleT0Blob.Get(), true);
	const auto psoSampleT0At11 = makePso(psSampleT0At11Blob.Get(), true);
	const auto psoReadCb0Table = makePso(psReadCb0TableBlob.Get(), false);
	const auto psoReadCb1Root = makePso(psReadCb1RootBlob.Get(), false);

	D3D12_INPUT_ELEMENT_DESC posElem{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	auto vbPsoDesc = basePso;
	vbPsoDesc.VS = { vsVbBlob->GetBufferPointer(), vsVbBlob->GetBufferSize() };
	vbPsoDesc.PS = { psVbFlagBlob->GetBufferPointer(), psVbFlagBlob->GetBufferSize() };
	vbPsoDesc.InputLayout = { &posElem, 1 };
	ComPtr<ID3D12PipelineState> psoVbFlag;
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&vbPsoDesc, IID_PPV_ARGS(&psoVbFlag)), "create F6 VB PSO");

	const D3D12_VIEWPORT vp4{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	const D3D12_RECT scissor4{ 0, 0, 4, 4 };
	const float black[4] = { 0, 0, 0, 1 };
	const float red[4] = { 1, 0, 0, 1 };

	// --- Part 2: copy_desc (Texture + Buffer), width_multiply/height_multiply, & set_viewport + restore ---
	{
		std::ofstream(root) <<
			"[Constants]\n"
			"global $desc_w = 0\n"
			"global $desc_h = 0\n"
			"[ResourceDescRt]\n"
			"width_multiply = 0.5\n"
			"height_multiply = 0.5\n"
			"bind_flags = render_target shader_resource\n"
			"[ResourceEmptyCopyDesc]\n"
			"[ResourceRedTex]\n"
			"filename = red4.dds\n"
			"[ShaderOverrideCopyDesc]\n"
			"hash = " << HexHash16(psGreenHash) << "\n"
			"ResourceDescRt = copy_desc o0\n"
			"$desc_w = ResourceDescRt->width\n"
			"$desc_h = ResourceDescRt->height\n"
			"o0 = ref ResourceDescRt set_viewport\n"
			"draw = from_caller\n"
			"handling = skip\n"
			"[ShaderOverrideReadDescRt]\n"
			"hash = " << HexHash16(psSampleT0At11Hash) << "\n"
			"ps-t0 = ResourceDescRt\n"
			"[ShaderOverrideCheckEmptyDesc]\n"
			"hash = " << HexHash16(psSampleT0Hash) << "\n"
			"ResourceEmptyCopyDesc = copy_desc ResourceRedTex\n"
			"ps-t0 = ResourceEmptyCopyDesc\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F6 Part 2 copy_desc/set_viewport INI");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create F6 Part2 SRV heap");
		D3D12_SHADER_RESOURCE_VIEW_DESC srvD{};
		srvD.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvD.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvD.Texture2D.MipLevels = 1;
		ctx.wrappedDevice->CreateShaderResourceView(rtMain.Get(), &srvD, srvHeap->GetCPUDescriptorHandleForHeapStart());
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtMainH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtMainH, red, 0, nullptr);
		// Draw 1: copy_desc o0 -> 2x2 ResourceDescRt, bind o0 = ResourceDescRt set_viewport, draw GREEN into 2x2, restore o0 & vp4!
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw 2: Verify original 4x4 viewport was restored by drawing BLUE to rtMain (must reach pixel (3,3)!)
		ctx.list->SetPipelineState(psoBlue.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw 3: Sample ResourceDescRt at (1,1) into rtOut -> must be GREEN!
		ctx.list->OMSetRenderTargets(1, &rtOutH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtOutH, black, 0, nullptr);
		ctx.list->SetPipelineState(psoSampleT0At11.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		Vm::State vm;
		ParityRequire(vm.Evaluate(L"$desc_w") == 2.0 && vm.Evaluate(L"$desc_h") == 2.0,
			"copy_desc o0 applied width_multiply=0.5 and height_multiply=0.5 (4x4 -> 2x2)");
		const auto pxCorner = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 3, 3);
		ParityRequire(pxCorner[0] == 0 && pxCorner[1] == 0 && pxCorner[2] == 255,
			"set_viewport restored caller 4x4 viewport so subsequent draw reached pixel (3,3)");
		const auto pxDescRt = ReadTexturePixel(ctx, rtOut.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxDescRt[0] == 0 && pxDescRt[1] == 255 && pxDescRt[2] == 0,
			"copy_desc RT with bind_flags=render_target rendered GREEN at (1,1) under set_viewport");

		// Draw 4: copy_desc ResourceRedTex must allocate empty (0,0,0,0), NOT copy RED pixels!
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtOutH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtOutH, red, 0, nullptr);
		ctx.list->SetPipelineState(psoSampleT0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxEmpty = ReadTexturePixel(ctx, rtOut.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxEmpty[0] == 0 && pxEmpty[1] == 0 && pxEmpty[2] == 0,
			"copy_desc ResourceRedTex allocated zeroed texture without copying RED pixels");
	}

	// --- Part 3: reuse_unchanged depth snapshot hits cache on unchanged oD and re-copies after ClearDepthStencilView ---
	{
		DX12RuntimeState::ResetDepthSnapshotReuseHits();
		std::ofstream(root) <<
			"[ResourceDepthSnap]\n"
			"[ShaderOverrideDepthSkip]\n"
			"hash = " << HexHash16(psGreenHash) << "\n"
			"ResourceDepthSnap = copy reuse_unchanged oD unless_null\n"
			"handling = skip\n"
			"[ShaderOverrideReadDepth]\n"
			"hash = " << HexHash16(psSampleT0Hash) << "\n"
			"ps-t0 = ResourceDepthSnap\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F6 Part 3 reuse_unchanged INI");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create F6 Part3 SRV heap");
		D3D12_SHADER_RESOURCE_VIEW_DESC srvD{};
		srvD.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvD.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvD.Texture2D.MipLevels = 1;
		ctx.wrappedDevice->CreateShaderResourceView(rtMain.Get(), &srvD, srvHeap->GetCPUDescriptorHandleForHeapStart());
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtMainH, FALSE, &dsvH);
		ctx.list->ClearDepthStencilView(dsvH, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
		// Two skipped draws with identical unchanged oD -> 1st copies (0.25), 2nd MUST reuse!
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		const uint64_t hitsAfterTwo = DX12RuntimeState::GetDepthSnapshotReuseHits();
		// Now ClearDepthStencilView to 0.75 -> bumps depthWriteVersion -> 3rd draw MUST copy fresh 0.75!
		ctx.list->ClearDepthStencilView(dsvH, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0, 0, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Sample ResourceDepthSnap into rtOut (R channel receives depth ~0.75 -> ~191)
		ctx.list->OMSetRenderTargets(1, &rtOutH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtOutH, black, 0, nullptr);
		ctx.list->SetPipelineState(psoSampleT0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		ParityRequire(hitsAfterTwo == 1 && DX12RuntimeState::GetDepthSnapshotReuseHits() == 1,
			"reuse_unchanged reused unchanged oD snapshot once and invalidated after ClearDepthStencilView");
		const auto pxDepth = ReadTexturePixel(ctx, rtOut.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxDepth[0] >= 185 && pxDepth[0] <= 197,
			"reuse_unchanged refreshed depth snapshot to 0.75 after ClearDepthStencilView");
	}

	// --- Part 4: ref ->Region(offset, len) for Graphics Table/Root CBV, VB Region, Compute CBV, & Zero-Copy In-Place UAV Region ---
	{
		// Upload game CB (RED = (1,0,0,1)) and game VB (region 0 = RED)
		D3D12_RESOURCE_DESC cbDesc{};
		cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		cbDesc.Width = 256;
		cbDesc.Height = 1;
		cbDesc.DepthOrArraySize = 1;
		cbDesc.MipLevels = 1;
		cbDesc.SampleDesc.Count = 1;
		cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> gameCb;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&gameCb)), "create F6 gameCb");
		{
			void *m = nullptr;
			ParityCheckHr(gameCb->Map(0, nullptr, &m), "map gameCb");
			const float c[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
			std::memcpy(m, c, sizeof(c));
			gameCb->Unmap(0, nullptr);
		}
		ComPtr<ID3D12Resource> gameVb;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&gameVb)), "create F6 gameVb");
		{
			void *m = nullptr;
			ParityCheckHr(gameVb->Map(0, nullptr, &m), "map gameVb");
			const float v[12] = { -1, 1, 0, 0,  3, 1, 0, 0,  -1, -3, 0, 0 };
			std::memcpy(m, v, sizeof(v));
			gameVb->Unmap(0, nullptr);
		}

		// Compute shader: reads c0.b from cs-cb0, writes uint(0xCAFE0000 + round(c0.b*255)) to u0[0]
		const char *csRegionSrc =
			"cbuffer Cb0 : register(b0) { float4 c0; };\n"
			"RWStructuredBuffer<uint> dst : register(u0);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() {\n"
			"  dst[0] = 0xCAFE0000u + (uint)(c0.b * 255.0 + 0.5);\n"
			"}\n";
		const auto csRegionBlob = CompileHlsl(csRegionSrc, "main", "cs_5_0");
		{
			std::ofstream out(dir / L"cs_region.cso", std::ios::binary);
			out.write(static_cast<const char *>(csRegionBlob->GetBufferPointer()), csRegionBlob->GetBufferSize());
		}

		// Compute shader to verify copy_desc buffer is zeroed (reads StructuredBuffer<uint> t0[0] and writes to u0[0])
		const char *csReadU32Src =
			"StructuredBuffer<uint> src : register(t0);\n"
			"RWStructuredBuffer<uint> dst : register(u0);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() {\n"
			"  dst[0] = src[0] ^ 0xA5A5A5A5u;\n"
			"}\n";
		const auto csReadU32Blob = CompileHlsl(csReadU32Src, "main", "cs_5_0");
		{
			std::ofstream out(dir / L"cs_read_u32.cso", std::ios::binary);
			out.write(static_cast<const char *>(csReadU32Blob->GetBufferPointer()), csReadU32Blob->GetBufferSize());
		}

		std::ofstream(root) <<
			"[ResourceBigCb]\n"
			"type = Buffer\n"
			"stride = 16\n"
			"filename = big_cb.buf\n"
			"[ResourceBigVb]\n"
			"type = Buffer\n"
			"stride = 16\n"
			"filename = big_vb.buf\n"
			"[ResourceSrc64]\n"
			"type = StructuredBuffer\n"
			"stride = 4\n"
			"filename = src64.buf\n"
			"[ResourceZeroDescBuf]\n"
			"type = StructuredBuffer\n"
			"stride = 4\n"
			"[ResourceBigUav]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 64\n"
			"[ResourceSubUav]\n"
			"[ResourceZeroCheckOut]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 16\n"
			"[CustomShaderRegionTest]\n"
			"cs = cs_region.cso\n"
			"ResourceSubUav = ref ResourceBigUav->Region(16, 16)\n"
			"cs-cb0 = ref ResourceBigCb->Region(256, 256)\n"
			"cs-cb0 = ref ResourceBigCb->Region(16, 256)\n"
			"cs-u0 = ResourceSubUav\n"
			"dispatch = 1, 1, 1\n"
			"[CustomShaderZeroDescCheck]\n"
			"cs = cs_read_u32.cso\n"
			"ResourceZeroDescBuf = copy_desc ResourceSrc64\n"
			"cs-t0 = ResourceZeroDescBuf\n"
			"cs-u0 = ResourceZeroCheckOut\n"
			"dispatch = 1, 1, 1\n"
			"[ShaderOverrideTableCb]\n"
			"hash = " << HexHash16(psReadCb0TableHash) << "\n"
			"ps-cb0 = ref ResourceBigCb->Region(256, 256)\n"
			"run = CustomShaderRegionTest\n"
			"run = CustomShaderZeroDescCheck\n"
			"[ShaderOverrideRootCb]\n"
			"hash = " << HexHash16(psReadCb1RootHash) << "\n"
			"ps-cb1 = ref ResourceBigCb->Region(256, 256)\n"
			"[ShaderOverrideVbRegion]\n"
			"hash = " << HexHash16(psVbFlagHash) << "\n"
			"vb0 = ref ResourceBigVb->Region(48, 48)\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F6 Part 4 Region ref INI");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> descHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&descHeap)), "create F6 Part4 desc heap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_CONSTANT_BUFFER_VIEW_DESC cbvD{ gameCb->GetGPUVirtualAddress(), 256 };
		ctx.wrappedDevice->CreateConstantBufferView(&cbvD,
			D3D12_CPU_DESCRIPTOR_HANDLE{ descHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(inc) });
		ID3D12DescriptorHeap *heaps[] = { descHeap.Get() };

		// Draw 1: Table CBV ps-cb0 overridden with Region(256,256) (BLUE) + runs CustomShaderRegionTest + CustomShaderZeroDescCheck
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, descHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetGraphicsRootDescriptorTable(1,
			D3D12_GPU_DESCRIPTOR_HANDLE{ descHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(inc) });
		ctx.list->SetGraphicsRootConstantBufferView(2, gameCb->GetGPUVirtualAddress());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtMainH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtMainH, black, 0, nullptr);
		ctx.list->SetPipelineState(psoReadCb0Table.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw 2: Root CBV ps-cb1 overridden with Region(256,256) (BLUE) -> renders into rtOut
		ctx.list->OMSetRenderTargets(1, &rtOutH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtOutH, black, 0, nullptr);
		ctx.list->SetPipelineState(psoReadCb1Root.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxTableCb = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxRootCb = ReadTexturePixel(ctx, rtOut.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxTableCb[0] == 0 && pxTableCb[1] == 0 && pxTableCb[2] == 255,
			"graphics descriptor-table CBV ps-cb0 = ref ResourceBigCb->Region(256, 256) read BLUE");
		ParityRequire(pxRootCb[0] == 0 && pxRootCb[1] == 0 && pxRootCb[2] == 255,
			"graphics root CBV ps-cb1 = ref ResourceBigCb->Region(256, 256) read BLUE");

		// Verify ResourceBigUav in-place write at offset 16 (index 4 == 0xCAFE00FFu, index 0 == 0!)
		{
			const auto bigUav = EnsureLoadedResourceForPreSkin(ctx.nativeDevice.Get(), L"ResourceBigUav");
			ParityRequire(bigUav && bigUav->uavResource, "ResourceBigUav allocated UAV backing");
			const auto uavWords = ReadBufferUints(ctx, bigUav->uavResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 8);
			ParityRequire(uavWords[0] == 0 && uavWords[4] == 0xCAFE00FFu,
				"ref ResourceBigUav->Region(16, 16) wrote in-place at byte offset 16 and cs-cb0 read BLUE while ignoring unaligned Region(16,256)");
		}
		// Verify copy_desc ResourceSrc64 allocated zeroed buffer (0 ^ 0xA5A5A5A5 == 0xA5A5A5A5, NOT 0x11111111 ^ ...)
		{
			const auto zeroOut = EnsureLoadedResourceForPreSkin(ctx.nativeDevice.Get(), L"ResourceZeroCheckOut");
			ParityRequire(zeroOut && zeroOut->uavResource, "ResourceZeroCheckOut allocated UAV backing");
			const auto words = ReadBufferUints(ctx, zeroOut->uavResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 2);
			ParityRequire(words[0] == 0xA5A5A5A5u,
				"copy_desc ResourceSrc64 allocated zero-initialized buffer without copying source bytes");
		}

		// Draw 3: vb0 = ref ResourceBigVb->Region(48, 48) -> binds 2nd half (flag=1 -> GREEN!)
		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_VERTEX_BUFFER_VIEW gameVbv{ gameVb->GetGPUVirtualAddress(), 48, 16 };
		ctx.list->IASetVertexBuffers(0, 1, &gameVbv);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtMainH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtMainH, black, 0, nullptr);
		ctx.list->SetPipelineState(psoVbFlag.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxVb = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxVb[0] == 0 && pxVb[1] == 255 && pxVb[2] == 0,
			"vb0 = ref ResourceBigVb->Region(48, 48) bound 2nd vertex region and rendered GREEN");
	}

	// --- Part 5: raw ByteAddressBuffer/RWByteAddressBuffer, misc_flags=buffer_allow_raw_views, mono, no_view_cache, & RWTexture3D (depth=2) ---
	{
		const char *csRawWriteSrc =
			"ByteAddressBuffer rawIn : register(t0);\n"
			"RWByteAddressBuffer rawOut : register(u0);\n"
			"RWTexture3D<uint> vol : register(u1);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() {\n"
			"  uint v = rawIn.Load(4);\n"
			"  rawOut.Store(0, v ^ 1u);\n"
			"  vol[uint3(1, 1, 1)] = 0x778899AAu;\n"
			"}\n";
		const char *csVolReadSrc =
			"Texture3D<uint> volIn : register(t0);\n"
			"RWByteAddressBuffer rawOut : register(u0);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() {\n"
			"  uint v = volIn.Load(int4(1, 1, 1, 0));\n"
			"  rawOut.Store(4, v);\n"
			"}\n";
		const auto csRawWriteBlob = CompileHlsl(csRawWriteSrc, "main", "cs_5_0");
		const auto csVolReadBlob = CompileHlsl(csVolReadSrc, "main", "cs_5_0");
		{
			std::ofstream out(dir / L"cs_raw_write.cso", std::ios::binary);
			out.write(static_cast<const char *>(csRawWriteBlob->GetBufferPointer()), csRawWriteBlob->GetBufferSize());
		}
		{
			std::ofstream out(dir / L"cs_vol_read.cso", std::ios::binary);
			out.write(static_cast<const char *>(csVolReadBlob->GetBufferPointer()), csVolReadBlob->GetBufferSize());
		}

		std::ofstream(root) <<
			"[ResourceRawIn]\n"
			"type = Buffer\n"
			"byte_width = 16\n"
			"misc_flags = buffer_allow_raw_views\n"
			"filename = src64.buf\n"
			"[ResourceRawOut]\n"
			"type = RWByteAddressBuffer\n"
			"byte_width = 16\n"
			"[ResourceVol3D]\n"
			"type = RWTexture3D\n"
			"width = 2\n"
			"height = 2\n"
			"depth = 2\n"
			"format = R32_UINT\n"
			"[CustomShaderRawAnd3D]\n"
			"cs = cs_raw_write.cso\n"
			"cs-t0 = ref raw no_view_cache ResourceRawIn\n"
			"cs-u0 = raw ResourceRawOut\n"
			"cs-u1 = ResourceVol3D\n"
			"dispatch = 1, 1, 1\n"
			"[CustomShaderReadVol3D]\n"
			"cs = cs_vol_read.cso\n"
			"cs-t0 = ref mono no_view_cache ResourceVol3D\n"
			"cs-u0 = raw ResourceRawOut\n"
			"dispatch = 1, 1, 1\n"
			"[ShaderOverrideRawAnd3D]\n"
			"hash = " << HexHash16(psGreenHash) << "\n"
			"run = CustomShaderRawAnd3D\n"
			"run = CustomShaderReadVol3D\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F6 Part 5 raw/3D INI");
		DX12ModRefreshRuntimeStateAfterReload();

		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtMainH, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtMainH, black, 0, nullptr);
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto rawOut = EnsureLoadedResourceForPreSkin(ctx.nativeDevice.Get(), L"ResourceRawOut");
		ParityRequire(rawOut && rawOut->uavResource, "ResourceRawOut RWByteAddressBuffer allocated");
		const auto outWords = ReadBufferUints(ctx, rawOut->uavResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 2);
		// src64.buf[1] == 0x22222222u -> ^ 1u == 0x22222223u; ResourceVol3D[1,1,1] == 0x778899AAu
		ParityRequire(outWords[0] == 0x22222223u && outWords[1] == 0x778899AAu,
			"raw ByteAddressBuffer/RWByteAddressBuffer + RWTexture3D (depth=2) + mono + no_view_cache verified on WARP GPU");
	}

	// Clean up
	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F6 test");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F6 copy options, Region refs, CBV windows, and full Resource options");
}

void TestFullClearAndGpuSyncStore(ID3D12Device *device)
{
	using namespace Bunny;
	using Vm = MigotoCommandVmUtils;

	const auto dir = CreateParityTempDir(L"dx12_f7_clear_store_");
	const auto root = dir / L"d3dx.ini";
	const auto dummyTexPath = dir / L"dummy.dds";
	WriteSolidRgba8Dds(dummyTexPath, 10, 20, 30, 255);

	// --- Part 1: Parser & boundary/failure checks for full clear and store ---
	{
		const std::wstring iniText =
			L"[Constants]\n"
			L"global $i = 0\n"
			L"global $k = 1\n"
			L"global $v = 0\n"
			L"[ResourceRt]\n"
			L"type = Texture2D\n"
			L"width = 4\n"
			L"height = 4\n"
			L"format = R8G8B8A8_UNORM\n"
			L"bind_flags = render_target shader_resource\n"
			L"[ResourceGpuOut]\n"
			L"type = RWStructuredBuffer\n"
			L"stride = 4\n"
			L"byte_width = 16\n"
			L"[PoolFloats]\n"
			L"pool_index_type = ring\n"
			L"pool_size = 4\n"
			L"pool_variable_default_value = -5.0\n"
			L"filename = dummy.dds\n"
			L"[CommandListParseCheck]\n"
			L"clear = o0 0 1 0 1\n"
			L"clear = o[$i] 0 0 1 1\n"
			L"clear = oD depth 0.5\n"
			L"clear = oD stencil 0x2A\n"
			L"clear = oD depth stencil 0.4 3\n"
			L"clear = oD 0.4 3\n"
			L"clear = cs-u0 int 0x11223344\n"
			L"clear = ps-u[$i] 0.25 0.5 0.75 1.0\n"
			L"clear = ResourceRt 1 0 1 1\n"
			L"clear = bad_unknown_target 1 0 0 1\n"
			L"clear = o0 badtoken\n"
			L"store = $v, ResourceGpuOut, 0\n"
			L"store = $PoolFloats[1 + $k], ResourceGpuOut, 2\n"
			L"store = $v, ps-cb0, 0\n"
			L"store = $v, cs-u[$i], 1\n"
			L"store = $v, ps-t0, 0\n"
			L"store = $v, vb0, 3\n"
			L"store = $v, ib, 0\n"
			L"store = $v, bad_unknown_src, 0\n"
			L"store = notavar, ResourceGpuOut, 0\n";

		IniDocument doc;
		ParityRequire(doc.Parse(iniText.c_str()), "parse F7 INI");
		ResourceMap resources;
		FileTexturePoolMap pools;
		Vm::GlobalVariables globals;
		std::vector<std::wstring> warnings;
		MigotoResourceParser::ParseSections(doc, resources, TextureColorSpace::Automatic, 0, globals, warnings, &pools);
		CommandListMap lists;
		MigotoCommandListParser::ParseSections(doc, &lists);
		const auto it = lists.find(L"CommandListParseCheck");
		ParityRequire(it != lists.end(), "CommandListParseCheck parsed");
		const auto &actions = it->second.actions;
		size_t clearCount = 0;
		size_t storeCount = 0;
		bool sawDepthOnly = false, sawStencilOnly = false, sawBothDsv = false, sawBareDsv = false;
		bool sawPoolStore = false, sawVbStore = false, sawIbStore = false, sawDynUavStore = false;
		for (const auto &a : actions) {
			if (a.kind == CommandListActionKind::ClearUav) {
				++clearCount;
				ParityRequire(static_cast<bool>(a.clearSpec), "ClearUav populates clearSpec");
				if (a.target.kind == CommandListTargetKind::DepthStencil) {
					const auto &s = *a.clearSpec;
					if (s.clearDepth && !s.clearStencil && std::fabs(s.dsvDepth - 0.5f) < 1e-5f)
						sawDepthOnly = true;
					else if (!s.clearDepth && s.clearStencil && s.dsvStencil == 0x2A)
						sawStencilOnly = true;
					else if (s.clearDepth && s.clearStencil && std::fabs(s.dsvDepth - 0.4f) < 1e-5f && s.dsvStencil == 3)
						sawBothDsv = true;
					else if (!s.clearDepth && !s.clearStencil && std::fabs(s.dsvDepth - 0.4f) < 1e-5f && s.dsvStencil == 3)
						sawBareDsv = true;
				}
			} else if (a.kind == CommandListActionKind::StoreBufferFloat) {
				++storeCount;
				if (a.key == L"$poolfloats[1 + $k]" && a.resource == L"ResourceGpuOut")
					sawPoolStore = true;
				else if (a.target.kind == CommandListTargetKind::VertexBuffer && a.target.slot == 0)
					sawVbStore = true;
				else if (a.target.kind == CommandListTargetKind::IndexBuffer)
					sawIbStore = true;
				else if (a.target.kind == CommandListTargetKind::UnorderedAccessView && a.target.IsDynamicSlot())
					sawDynUavStore = true;
			}
		}
		ParityRequire(clearCount == 9, "F7 parser accepted exactly 9 valid clear commands and rejected 2 invalid ones");
		ParityRequire(storeCount == 7, "F7 parser accepted exactly 7 valid store commands and rejected 2 invalid ones");
		ParityRequire(sawDepthOnly && sawStencilOnly && sawBothDsv && sawBareDsv,
			"F7 parser preserved DX11 depth/stencil flags and pre-propagation values");
		ParityRequire(sawPoolStore && sawVbStore && sawIbStore && sawDynUavStore,
			"F7 parser accepted $Pool[expr] destination and pipeline buffer slot sources");
		const auto pit = pools.find(L"poolfloats");
		ParityRequire(pit != pools.end() && pit->second && std::fabs(pit->second->variableDefault - (-5.0f)) < 1e-5f,
			"F7 parser captured pool_variable_default_value");
	}

	// --- Shared WARP GPU resources for Parts 2 & 3 ---
	ParityGpuContext ctx(device);
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_HEAP_PROPERTIES uploadHeap{};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;

	D3D12_RESOURCE_DESC rtDesc{};
	rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rtDesc.Width = 4;
	rtDesc.Height = 4;
	rtDesc.DepthOrArraySize = 1;
	rtDesc.MipLevels = 1;
	rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtDesc.SampleDesc.Count = 1;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rtMain, rtAux;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtMain)), "F7 rtMain");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtAux)), "F7 rtAux");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "F7 rtvHeap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[2] = {
		rtvHeap->GetCPUDescriptorHandleForHeapStart(),
		{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(rtvInc) }
	};
	ctx.wrappedDevice->CreateRenderTargetView(rtMain.Get(), nullptr, rtvHandles[0]);
	ctx.wrappedDevice->CreateRenderTargetView(rtAux.Get(), nullptr, rtvHandles[1]);

	// D24_UNORM_S8_UINT DSV + D32_FLOAT depth-only DSV
	D3D12_RESOURCE_DESC ds24Desc{};
	ds24Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	ds24Desc.Width = 4;
	ds24Desc.Height = 4;
	ds24Desc.DepthOrArraySize = 1;
	ds24Desc.MipLevels = 1;
	ds24Desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	ds24Desc.SampleDesc.Count = 1;
	ds24Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> ds24, ds32;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &ds24Desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&ds24)), "F7 ds24");
	D3D12_RESOURCE_DESC ds32Desc = ds24Desc;
	ds32Desc.Format = DXGI_FORMAT_D32_FLOAT;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &ds32Desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&ds32)), "F7 ds32");

	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "F7 dsvHeap");
	const UINT dsvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv24H = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv32H{ dsv24H.ptr + SIZE_T(dsvInc) };
	ctx.wrappedDevice->CreateDepthStencilView(ds24.Get(), nullptr, dsv24H);
	ctx.wrappedDevice->CreateDepthStencilView(ds32.Get(), nullptr, dsv32H);

	// Graphics Root Signature: [0] Table SRV(t0), [1] Table CBV(b0), [2] Root CBV(b1)
	D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_DESCRIPTOR_RANGE cbvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER gfxParams[3]{};
	gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[0].DescriptorTable = { 1, &srvRange };
	gfxParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[1].DescriptorTable = { 1, &cbvRange };
	gfxParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	gfxParams[2].Descriptor = { 1, 0 };
	gfxParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 3, gfxParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "F7 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "F7 create gfx RS");

	// Compute Root Signature: [0] Table UAV(u0)
	D3D12_DESCRIPTOR_RANGE uavRange{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER csParam{};
	csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParam.DescriptorTable = { 1, &uavRange };
	csParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	rsBlob.Reset(); rsErr.Reset();
	ParityCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "F7 cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "F7 create cs RS");

	const auto vsNear = CompileHlsl(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
		"  return float4(p, 0.25, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto vsFar = CompileHlsl(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
		"  return float4(p, 0.75, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto psTriggerClear = CompileHlsl("float4 main() : SV_Target { return float4(1, 0, 0, 1); }", "main", "ps_5_0");
	const auto psTriggerDsv = CompileHlsl("float4 main() : SV_Target { return float4(0.8, 0.1, 0.2, 1); }", "main", "ps_5_0");
	const auto psTriggerD32 = CompileHlsl("float4 main() : SV_Target { return float4(0.3, 0.4, 0.5, 1); }", "main", "ps_5_0");
	const auto psGreenDepthStencil = CompileHlsl("float4 main() : SV_Target { return float4(0, 1, 0, 1); }", "main", "ps_5_0");
	const auto psSampleT0 = CompileHlsl(
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main() : SV_Target { return tex0.Load(int3(1, 1, 0)); }\n", "main", "ps_5_0");
	const auto psSampleT0Rt = CompileHlsl(
		"Texture2D<float4> tex0 : register(t0);\n"
		"float4 main() : SV_Target { return tex0.Load(int3(0, 0, 0)); }\n", "main", "ps_5_0");
	const auto psTriggerStoreGfx = CompileHlsl("float4 main() : SV_Target { return float4(0.2, 0.6, 0.9, 1); }", "main", "ps_5_0");
	const auto csGameDummy = CompileHlsl(
		"RWStructuredBuffer<uint> outBuf : register(u0);\n"
		"[numthreads(1, 1, 1)]\n"
		"void main() { outBuf[0] = 0x11111111u; }\n", "main", "cs_5_0");
	const auto csGameStoreTrigger = CompileHlsl(
		"RWStructuredBuffer<float> outBuf : register(u0);\n"
		"[numthreads(1, 1, 1)]\n"
		"void main() { outBuf[3] = outBuf[3]; }\n", "main", "cs_5_0");

	const uint64_t psTriggerClearHash = DX12ModHashShaderBytecode(psTriggerClear->GetBufferPointer(), psTriggerClear->GetBufferSize());
	const uint64_t psTriggerDsvHash = DX12ModHashShaderBytecode(psTriggerDsv->GetBufferPointer(), psTriggerDsv->GetBufferSize());
	const uint64_t psTriggerD32Hash = DX12ModHashShaderBytecode(psTriggerD32->GetBufferPointer(), psTriggerD32->GetBufferSize());
	const uint64_t psSampleT0Hash = DX12ModHashShaderBytecode(psSampleT0->GetBufferPointer(), psSampleT0->GetBufferSize());
	const uint64_t psSampleT0RtHash = DX12ModHashShaderBytecode(psSampleT0Rt->GetBufferPointer(), psSampleT0Rt->GetBufferSize());
	const uint64_t psTriggerStoreGfxHash = DX12ModHashShaderBytecode(psTriggerStoreGfx->GetBufferPointer(), psTriggerStoreGfx->GetBufferSize());
	const uint64_t csGameDummyHash = DX12ModHashShaderBytecode(csGameDummy->GetBufferPointer(), csGameDummy->GetBufferSize());
	const uint64_t csGameStoreTriggerHash = DX12ModHashShaderBytecode(csGameStoreTrigger->GetBufferPointer(), csGameStoreTrigger->GetBufferSize());

	auto makeGfxPso = [&](ID3DBlob *vs, ID3DBlob *ps, DXGI_FORMAT dsvFmt, bool enableDsTest, UINT rtCount = 1) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = gfxRs.Get();
		pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.DepthStencilState.DepthEnable = enableDsTest ? TRUE : FALSE;
		pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
		pd.DepthStencilState.StencilEnable = enableDsTest ? TRUE : FALSE;
		pd.DepthStencilState.StencilReadMask = 0xFF;
		pd.DepthStencilState.StencilWriteMask = 0x00;
		pd.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
		pd.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
		pd.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
		pd.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
		pd.DepthStencilState.BackFace = pd.DepthStencilState.FrontFace;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = rtCount;
		for (UINT i = 0; i < rtCount; ++i)
			pd.RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.DSVFormat = dsvFmt;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "F7 gfx PSO");
		return pso;
	};
	auto makeCsPso = [&](ID3DBlob *cs) {
		D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = csRs.Get();
		pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
		ComPtr<ID3D12PipelineState> pso;
		ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), "F7 cs PSO");
		return pso;
	};

	const auto psoTriggerClear = makeGfxPso(vsNear.Get(), psTriggerClear.Get(), DXGI_FORMAT_UNKNOWN, false, 2);
	const auto psoTriggerDsv = makeGfxPso(vsNear.Get(), psTriggerDsv.Get(), DXGI_FORMAT_D24_UNORM_S8_UINT, false, 1);
	const auto psoTriggerD32 = makeGfxPso(vsNear.Get(), psTriggerD32.Get(), DXGI_FORMAT_D32_FLOAT, false, 1);
	const auto psoDsNear = makeGfxPso(vsNear.Get(), psGreenDepthStencil.Get(), DXGI_FORMAT_D24_UNORM_S8_UINT, true, 1);
	const auto psoDsFar = makeGfxPso(vsFar.Get(), psGreenDepthStencil.Get(), DXGI_FORMAT_D24_UNORM_S8_UINT, true, 1);
	const auto psoSampleT0 = makeGfxPso(vsNear.Get(), psSampleT0.Get(), DXGI_FORMAT_UNKNOWN, false, 1);
	const auto psoSampleT0Rt = makeGfxPso(vsNear.Get(), psSampleT0Rt.Get(), DXGI_FORMAT_UNKNOWN, false, 1);
	const auto psoTriggerStoreGfx = makeGfxPso(vsNear.Get(), psTriggerStoreGfx.Get(), DXGI_FORMAT_UNKNOWN, false, 1);
	const auto psoCsGameDummy = makeCsPso(csGameDummy.Get());
	const auto psoCsGameStoreTrigger = makeCsPso(csGameStoreTrigger.Get());

	// Custom compute shaders written to disk
	{
		const auto csRead3d = CompileHlsl(
			"Texture3D<uint> vol : register(t0);\n"
			"RWStructuredBuffer<uint> outBuf : register(u0);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() { outBuf[0] = vol.Load(int4(1, 1, 1, 0)); }\n", "main", "cs_5_0");
		std::ofstream out(dir / L"cs_read3d.cso", std::ios::binary);
		out.write(static_cast<const char *>(csRead3d->GetBufferPointer()), csRead3d->GetBufferSize());
	}
	{
		const auto csWriteFloats = CompileHlsl(
			"RWStructuredBuffer<float> dst : register(u0);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() {\n"
			"  dst[0] = 12.5;\n"
			"  dst[1] = -3.25;\n"
			"  dst[2] = 99.0;\n"
			"  dst[3] = 7.5;\n"
			"}\n", "main", "cs_5_0");
		std::ofstream out(dir / L"cs_write_floats.cso", std::ios::binary);
		out.write(static_cast<const char *>(csWriteFloats->GetBufferPointer()), csWriteFloats->GetBufferSize());
	}

	const D3D12_VIEWPORT vp4{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	const D3D12_RECT scissor4{ 0, 0, 4, 4 };
	const float black[4] = { 0, 0, 0, 1 };

	// --- Part 2: WARP GPU Full `clear` (o0, o[$i], ResourceRt, oD depth+stencil, D32_FLOAT stencil skip, RWTexture2D/3D, RWByteAddressBuffer, Region UAV, cs-u0) ---
	{
		std::ofstream(root) <<
			"[Constants]\n"
			"global $slot = 1\n"
			"[ResourceRt]\n"
			"type = Texture2D\n"
			"width = 4\n"
			"height = 4\n"
			"format = R8G8B8A8_UNORM\n"
			"bind_flags = render_target shader_resource\n"
			"[ResourceRwTex2D]\n"
			"type = RWTexture2D\n"
			"width = 4\n"
			"height = 4\n"
			"format = R8G8B8A8_UNORM\n"
			"[ResourceRwTex3D]\n"
			"type = RWTexture3D\n"
			"width = 2\n"
			"height = 2\n"
			"depth = 2\n"
			"format = R32_UINT\n"
			"[ResourceVolOut]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 16\n"
			"[ResourceRawUav]\n"
			"type = RWByteAddressBuffer\n"
			"byte_width = 16\n"
			"[ResourceBigUav]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 32\n"
			"[ResourceSubUav]\n"
			"[CustomShaderRead3D]\n"
			"cs = cs_read3d.cso\n"
			"cs-t0 = ResourceRwTex3D\n"
			"cs-u0 = ResourceVolOut\n"
			"dispatch = 1, 1, 1\n"
			"[ShaderOverrideClearAll]\n"
			"hash = " << HexHash16(psTriggerClearHash) << "\n"
			"clear = o0 0 1 0 1\n"
			"clear = o[$slot] 0 0 1 1\n"
			"clear = ResourceRt 1 0 1 1\n"
			"clear = ResourceRwTex2D 0.25 0.5 0.75 1.0\n"
			"clear = ResourceRwTex3D int 0x11223344\n"
			"run = CustomShaderRead3D\n"
			"clear = ResourceRawUav int 0xDEADBEEF\n"
			"clear = ResourceBigUav int 0x12345678\n"
			"ResourceSubUav = ref ResourceBigUav->Region(16, 16)\n"
			"clear = ResourceSubUav int 0xCAFEBABE\n"
			"handling = skip\n"
			"[ShaderOverrideClearDsv]\n"
			"hash = " << HexHash16(psTriggerDsvHash) << "\n"
			"clear = oD depth 0.5\n"
			"clear = oD stencil 0x2A\n"
			"handling = skip\n"
			"[ShaderOverrideClearD32Stencil]\n"
			"hash = " << HexHash16(psTriggerD32Hash) << "\n"
			"clear = oD stencil 5\n"
			"handling = skip\n"
			"[ShaderOverrideSampleRw2D]\n"
			"hash = " << HexHash16(psSampleT0Hash) << "\n"
			"ps-t0 = ResourceRwTex2D\n"
			"[ShaderOverrideSampleRt]\n"
			"hash = " << HexHash16(psSampleT0RtHash) << "\n"
			"ps-t0 = ResourceRt\n"
			"[ShaderOverrideCsUavClear]\n"
			"hash = " << HexHash16(csGameDummyHash) << "\n"
			"clear = cs-u0 int 0x55667788\n"
			"handling = skip\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F7 Part 2 clear INI");
		DX12ModRefreshRuntimeStateAfterReload();

		// Game UAV buffer for cs-u0 clear test
		D3D12_RESOURCE_DESC uavBufDesc{};
		uavBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		uavBufDesc.Width = 16;
		uavBufDesc.Height = 1;
		uavBufDesc.DepthOrArraySize = 1;
		uavBufDesc.MipLevels = 1;
		uavBufDesc.SampleDesc.Count = 1;
		uavBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		uavBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> gameCsUav;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&gameCsUav)), "F7 gameCsUav");

		D3D12_DESCRIPTOR_HEAP_DESC shDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> shHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&shDesc, IID_PPV_ARGS(&shHeap)), "F7 Part2 heap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC srvD{};
		srvD.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvD.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvD.Texture2D.MipLevels = 1;
		ctx.wrappedDevice->CreateShaderResourceView(rtMain.Get(), &srvD, shHeap->GetCPUDescriptorHandleForHeapStart());
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavD{};
		uavD.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavD.Buffer.NumElements = 4;
		uavD.Buffer.StructureByteStride = 4;
		ctx.wrappedDevice->CreateUnorderedAccessView(gameCsUav.Get(), nullptr, &uavD,
			D3D12_CPU_DESCRIPTOR_HANDLE{ shHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(inc) });
		ID3D12DescriptorHeap *heaps[] = { shHeap.Get() };

		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, shHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(2, rtvHandles, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandles[0], black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandles[1], black, 0, nullptr);
		// Trigger all RT/RWTexture/RWBuffer/Region clears
		ctx.list->SetPipelineState(psoTriggerClear.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Trigger compute UAV slot clear on gameCsUav
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0,
			D3D12_GPU_DESCRIPTOR_HANDLE{ shHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(inc) });
		ctx.list->SetPipelineState(psoCsGameDummy.Get());
		ctx.list->Dispatch(1, 1, 1);
		ctx.SubmitAndWait();

		const auto pxO0 = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxO1 = ReadTexturePixel(ctx, rtAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxO0[0] == 0 && pxO0[1] == 255 && pxO0[2] == 0, "clear = o0 0 1 0 1 cleared o0 to GREEN");
		ParityRequire(pxO1[0] == 0 && pxO1[1] == 0 && pxO1[2] == 255, "clear = o[$slot] 0 0 1 1 cleared dynamic o1 to BLUE");

		// Verify ResourceRwTex2D & ResourceRt via sampling draws
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, shHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtvHandles[0], FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandles[0], black, 0, nullptr);
		ctx.list->SetPipelineState(psoSampleT0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->OMSetRenderTargets(1, &rtvHandles[1], FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandles[1], black, 0, nullptr);
		ctx.list->SetPipelineState(psoSampleT0Rt.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxRw2D = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxResRt = ReadTexturePixel(ctx, rtAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxRw2D[0] >= 62 && pxRw2D[0] <= 66 && pxRw2D[1] >= 126 && pxRw2D[1] <= 130 &&
			pxRw2D[2] >= 189 && pxRw2D[2] <= 193,
			"clear = ResourceRwTex2D 0.25 0.5 0.75 1.0 cleared RWTexture2D");
		ParityRequire(pxResRt[0] == 255 && pxResRt[1] == 0 && pxResRt[2] == 255,
			"clear = ResourceRt 1 0 1 1 cleared named RT resource to MAGENTA");

		// Verify RWTexture3D, RWByteAddressBuffer, Region UAV clear, & game cs-u0 clear
		{
			const auto volOut = EnsureLoadedResourceForPreSkin(ctx.nativeDevice.Get(), L"ResourceVolOut");
			ParityRequire(volOut && volOut->uavResource, "ResourceVolOut allocated");
			const auto w = ReadBufferUints(ctx, volOut->uavResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 1);
			ParityRequire(w[0] == 0x11223344u, "clear = ResourceRwTex3D int 0x11223344 cleared RWTexture3D");
		}
		{
			const auto rawUav = EnsureLoadedResourceForPreSkin(ctx.nativeDevice.Get(), L"ResourceRawUav");
			ParityRequire(rawUav && rawUav->uavResource, "ResourceRawUav allocated");
			const auto w = ReadBufferUints(ctx, rawUav->uavResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4);
			ParityRequire(w[0] == 0xDEADBEEFu && w[3] == 0xDEADBEEFu,
				"clear = ResourceRawUav int 0xDEADBEEF cleared RWByteAddressBuffer");
		}
		{
			const auto bigUav = EnsureLoadedResourceForPreSkin(ctx.nativeDevice.Get(), L"ResourceBigUav");
			ParityRequire(bigUav && bigUav->uavResource, "ResourceBigUav allocated");
			const auto w = ReadBufferUints(ctx, bigUav->uavResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 8);
			ParityRequire(w[0] == 0x12345678u && w[3] == 0x12345678u &&
				w[4] == 0xCAFEBABEu && w[7] == 0xCAFEBABEu,
				"clear = ResourceSubUav int 0xCAFEBABE cleared only Region(16, 16) leaving prefix intact");
		}
		{
			const auto w = ReadBufferUints(ctx, gameCsUav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4);
			ParityRequire(w[0] == 0x55667788u && w[3] == 0x55667788u,
				"clear = cs-u0 int 0x55667788 cleared bound game compute UAV slot");
		}

		// Verify oD depth+stencil clear on D24_UNORM_S8_UINT and clean stencil-only skip on D32_FLOAT
		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtvHandles[0], FALSE, &dsv24H);
		ctx.list->ClearRenderTargetView(rtvHandles[0], black, 0, nullptr);
		ctx.list->ClearDepthStencilView(dsv24H, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.9f, 0x00, 0, nullptr);
		// Trigger clear = oD depth 0.5 + clear = oD stencil 0x2A
		ctx.list->SetPipelineState(psoTriggerDsv.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw near (z=0.25 < 0.5) with matching stencil 0x2A -> MUST PASS (GREEN) into rtMain
		ctx.list->OMSetStencilRef(0x2A);
		ctx.list->SetPipelineState(psoDsNear.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw far (z=0.75 > 0.5) with matching stencil 0x2A -> MUST FAIL depth (stays BLACK) into rtAux
		ctx.list->OMSetRenderTargets(1, &rtvHandles[1], FALSE, &dsv24H);
		ctx.list->ClearRenderTargetView(rtvHandles[1], black, 0, nullptr);
		ctx.list->SetPipelineState(psoDsFar.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw near with wrong stencil 0x11 -> MUST FAIL stencil (stays BLACK) into rtAux
		ctx.list->OMSetStencilRef(0x11);
		ctx.list->SetPipelineState(psoDsNear.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Trigger clear = oD stencil 5 on depth-only D32_FLOAT -> MUST cleanly skip with zero Debug Layer errors!
		ctx.list->OMSetRenderTargets(1, &rtvHandles[1], FALSE, &dsv32H);
		ctx.list->SetPipelineState(psoTriggerD32.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxDsPass = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxDsFail = ReadTexturePixel(ctx, rtAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxDsPass[0] == 0 && pxDsPass[1] == 255 && pxDsPass[2] == 0,
			"clear = oD depth 0.5 + stencil 0x2A passed z=0.25 with stencil 0x2A");
		ParityRequire(pxDsFail[0] == 0 && pxDsFail[1] == 0 && pxDsFail[2] == 0,
			"clear = oD depth 0.5 + stencil 0x2A rejected z=0.75 and mismatched stencil 0x11");
		ParityRequire(ctx.debugErrorCount == 0, "F7 Part 2 produced zero D3D12 Debug Layer errors");
	}

	// --- Part 3: WARP GPU Synchronous `store` (Default-Heap Named & Pipeline Buffers + $Pool[$i] + Reload Reset) ---
	{
		// Helper to create & upload a DEFAULT-heap buffer of floats, left in finalState
		auto createDefaultFloatBuf = [&](const std::array<float, 4> &vals, UINT64 sizeBytes,
			D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES finalState) {
			D3D12_RESOURCE_DESC bd{};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = sizeBytes;
			bd.Height = 1;
			bd.DepthOrArraySize = 1;
			bd.MipLevels = 1;
			bd.SampleDesc.Count = 1;
			bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			bd.Flags = flags;
			ComPtr<ID3D12Resource> defBuf, upBuf;
			ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
				&defaultHeap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&defBuf)), "F7 defBuf");
			D3D12_RESOURCE_DESC ud = bd;
			ud.Flags = D3D12_RESOURCE_FLAG_NONE;
			ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
				&uploadHeap, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf)), "F7 upBuf");
			void *mapped = nullptr;
			ParityCheckHr(upBuf->Map(0, nullptr, &mapped), "map upBuf");
			std::memset(mapped, 0, static_cast<size_t>(sizeBytes));
			std::memcpy(mapped, vals.data(), sizeof(vals));
			upBuf->Unmap(0, nullptr);
			ctx.Reset();
			ctx.list->CopyBufferRegion(defBuf.Get(), 0, upBuf.Get(), 0, sizeBytes);
			if (finalState != D3D12_RESOURCE_STATE_COMMON && finalState != D3D12_RESOURCE_STATE_COPY_DEST) {
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition = { defBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, finalState };
				ctx.list->ResourceBarrier(1, &b);
			}
			ctx.SubmitAndWait();
			return defBuf;
		};

		const auto gameDefaultCb = createDefaultFloatBuf({ 3.5f, -8.25f, 42.0f, 1.0f }, 256,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		const auto gameDefaultSrv = createDefaultFloatBuf({ 11.25f, 22.5f, 33.75f, 44.0f }, 64,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		const auto gameDefaultVb = createDefaultFloatBuf({ 5.5f, 6.25f, 7.75f, 8.5f }, 64,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		const auto gameDefaultUav = createDefaultFloatBuf({ 101.5f, -202.25f, 303.0f, 404.5f }, 64,
			D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		std::ofstream(root) <<
			"[Constants]\n"
			"global $uid = 42\n"
			"global $gpu0 = 0\n"
			"global $gpu1 = 0\n"
			"global $gpu_oob = 99\n"
			"global $read_pool_set = 0\n"
			"global $read_pool_default = 0\n"
			"global $read_fifo_set = 0\n"
			"global $read_fifo_other = 0\n"
			"global $pool_sum = 0\n"
			"global $cb_table = 0\n"
			"global $cb_root = 0\n"
			"global $srv_val = 0\n"
			"global $vb_val = 0\n"
			"global $uav_val = 0\n"
			"[ResourceGpuOut]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 16\n"
			"[PoolFloats]\n"
			"pool_index_type = ring\n"
			"pool_size = 4\n"
			"pool_variable_default_value = -5.0\n"
			"filename = dummy.dds\n"
			"[PoolFifo]\n"
			"pool_index_type = fifo\n"
			"pool_size = 4\n"
			"pool_variable_default_value = -7.0\n"
			"filename = dummy.dds\n"
			"[CustomShaderWriteGpuOut]\n"
			"cs = cs_write_floats.cso\n"
			"cs-u0 = ResourceGpuOut\n"
			"dispatch = 1, 1, 1\n"
			"[ShaderOverrideProduceGpuOut]\n"
			"hash = " << HexHash16(psTriggerClearHash) << "\n"
			"run = CustomShaderWriteGpuOut\n"
			"handling = skip\n"
			"[ShaderOverrideStoreGfx]\n"
			"hash = " << HexHash16(psTriggerStoreGfxHash) << "\n"
			"store = $gpu0, ResourceGpuOut, 0\n"
			"store = $gpu1, ResourceGpuOut, 1\n"
			"store = $gpu_oob, ResourceGpuOut, 999\n"
			"store = $PoolFloats[1], ResourceGpuOut, 2\n"
			"store = $PoolFifo[$uid], ResourceGpuOut, 3\n"
			"$read_pool_set = $PoolFloats[1]\n"
			"$read_pool_default = $PoolFloats[0]\n"
			"$read_fifo_set = $PoolFifo[$uid]\n"
			"$read_fifo_other = $PoolFifo[99]\n"
			"$pool_sum = $PoolFloats[1] + $PoolFifo[$uid]\n"
			"store = $cb_table, ps-cb0, 1\n"
			"store = $cb_root, ps-cb1, 2\n"
			"store = $srv_val, ps-t0, 2\n"
			"store = $vb_val, vb0, 3\n"
			"handling = skip\n"
			"[ShaderOverrideStoreCs]\n"
			"hash = " << HexHash16(csGameStoreTriggerHash) << "\n"
			"store = $uav_val, cs-u0, 1\n"
			"handling = skip\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F7 Part 3 GPU store INI");
		DX12ModRefreshRuntimeStateAfterReload();

		// Step A: Execute CustomShaderWriteGpuOut in CL 1 and wait for GPU completion
		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtvHandles[0], FALSE, nullptr);
		ctx.list->SetPipelineState(psoTriggerClear.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		// Step B: Bind game DEFAULT-heap CB/SRV/VB/UAV and trigger store in CL 2
		D3D12_DESCRIPTOR_HEAP_DESC shDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> shHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&shDesc, IID_PPV_ARGS(&shHeap)), "F7 Part3 heap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		// Slot 0: SRV for gameDefaultSrv
		D3D12_SHADER_RESOURCE_VIEW_DESC bufSrv{};
		bufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		bufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		bufSrv.Buffer.NumElements = 4;
		bufSrv.Buffer.StructureByteStride = 4;
		ctx.wrappedDevice->CreateShaderResourceView(gameDefaultSrv.Get(), &bufSrv, shHeap->GetCPUDescriptorHandleForHeapStart());
		// Slot 1: CBV for gameDefaultCb
		D3D12_CONSTANT_BUFFER_VIEW_DESC bufCbv{ gameDefaultCb->GetGPUVirtualAddress(), 256 };
		ctx.wrappedDevice->CreateConstantBufferView(&bufCbv,
			D3D12_CPU_DESCRIPTOR_HANDLE{ shHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(inc) });
		// Slot 2: UAV for gameDefaultUav
		D3D12_UNORDERED_ACCESS_VIEW_DESC bufUav{};
		bufUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		bufUav.Buffer.NumElements = 4;
		bufUav.Buffer.StructureByteStride = 4;
		ctx.wrappedDevice->CreateUnorderedAccessView(gameDefaultUav.Get(), nullptr, &bufUav,
			D3D12_CPU_DESCRIPTOR_HANDLE{ shHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(inc) * 2 });
		ID3D12DescriptorHeap *heaps[] = { shHeap.Get() };

		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, shHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetGraphicsRootDescriptorTable(1,
			D3D12_GPU_DESCRIPTOR_HANDLE{ shHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(inc) });
		ctx.list->SetGraphicsRootConstantBufferView(2, gameDefaultCb->GetGPUVirtualAddress());
		const D3D12_VERTEX_BUFFER_VIEW vbv{ gameDefaultVb->GetGPUVirtualAddress(), 16, 4 };
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtvHandles[0], FALSE, nullptr);
		ctx.list->SetPipelineState(psoTriggerStoreGfx.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Compute UAV store
		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0,
			D3D12_GPU_DESCRIPTOR_HANDLE{ shHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(inc) * 2 });
		ctx.list->SetPipelineState(psoCsGameStoreTrigger.Get());
		ctx.list->Dispatch(1, 1, 1);
		ctx.SubmitAndWait();

		Vm::State vm;
		ParityRequire(std::fabs(vm.Evaluate(L"$gpu0") - 12.5) < 1e-4, "store read ResourceGpuOut[0] == 12.5 from DEFAULT heap");
		ParityRequire(std::fabs(vm.Evaluate(L"$gpu1") - (-3.25)) < 1e-4, "store read ResourceGpuOut[1] == -3.25 from DEFAULT heap");
		ParityRequire(std::fabs(vm.Evaluate(L"$gpu_oob") - 0.0) < 1e-4, "store out-of-bounds offset returned 0.0");
		ParityRequire(std::fabs(vm.Evaluate(L"$read_pool_set") - 99.0) < 1e-4, "store into $PoolFloats[1] persisted 99.0");
		ParityRequire(std::fabs(vm.Evaluate(L"$read_pool_default") - (-5.0)) < 1e-4, "unset $PoolFloats[0] returned pool_variable_default_value -5.0");
		ParityRequire(std::fabs(vm.Evaluate(L"$read_fifo_set") - 7.5) < 1e-4, "store into $PoolFifo[$uid] persisted 7.5");
		ParityRequire(std::fabs(vm.Evaluate(L"$read_fifo_other") - (-7.0)) < 1e-4, "unset $PoolFifo[99] returned pool_variable_default_value -7.0");
		ParityRequire(std::fabs(vm.Evaluate(L"$pool_sum") - 106.5) < 1e-4, "expression evaluated $PoolFloats[1] + $PoolFifo[$uid] == 106.5");
		ParityRequire(std::fabs(vm.Evaluate(L"$cb_table") - (-8.25)) < 1e-4, "store read DEFAULT-heap table ps-cb0[1] == -8.25");
		ParityRequire(std::fabs(vm.Evaluate(L"$cb_root") - 42.0) < 1e-4, "store read DEFAULT-heap root ps-cb1[2] == 42.0");
		ParityRequire(std::fabs(vm.Evaluate(L"$srv_val") - 33.75) < 1e-4, "store read DEFAULT-heap ps-t0[2] == 33.75");
		ParityRequire(std::fabs(vm.Evaluate(L"$vb_val") - 8.5) < 1e-4, "store read DEFAULT-heap vb0[3] == 8.5");
		ParityRequire(std::fabs(vm.Evaluate(L"$uav_val") - (-202.25)) < 1e-4, "store read DEFAULT-heap cs-u0[1] == -202.25");
		ParityRequire(ctx.debugErrorCount == 0, "F7 Part 3 produced zero D3D12 Debug Layer errors");

		// Step C: Reload (F10) resets pool variables cleanly to updated pool_variable_default_value
		std::ofstream(root) <<
			"[Constants]\n"
			"global $after_reload = 0\n"
			"[PoolFloats]\n"
			"pool_index_type = ring\n"
			"pool_size = 4\n"
			"pool_variable_default_value = 123.0\n"
			"filename = dummy.dds\n"
			"[Present]\n"
			"$after_reload = $PoolFloats[1]\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"reload F7 pool variable reset INI");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12PresentCall presentCall;
		DX12ModRunPresentPhase(nullptr, presentCall, false);
		Vm::State vmReload;
		ParityRequire(std::fabs(vmReload.Evaluate(L"$after_reload") - 123.0) < 1e-4,
			"reload reset $PoolFloats[1] to updated pool_variable_default_value 123.0");
	}

	// Clean up
	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F7 test");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F7 full clear (RTV/DSV/UAV/textures/slots) and GPU synchronous store + $Pool[...]");
}

void TestGeneralPoolsSpatialExpirationPersistence(ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	ParityGpuContext ctx(device);
	const auto dir = CreateParityTempDir(L"parity-f8-pools-");
	const auto root = dir / L"d3dx.ini";
	const auto userIni = dir / L"d3dx_user.ini";
	const auto redDds = dir / L"red.dds";
	const auto blueDds = dir / L"blue.dds";
	WriteSolidRgba8Dds(redDds, 255, 0, 0, 255);
	WriteSolidRgba8Dds(blueDds, 0, 0, 255, 255);

	// --- Part 0: Unit verification of shared IniSpatialPool helpers ---
	{
		const uint32_t kOrigin = migoto::PackSpatialCellCoords(0.0f, 0.0f, 0.0f, 1.0f);
		const uint32_t kWrap = migoto::PackSpatialCellCoords(4095.0f, 0.0f, 0.0f, 1.0f);
		const uint32_t kMid = migoto::PackSpatialCellCoords(2048.0f, 0.0f, 0.0f, 1.0f);
		const uint32_t kPos = migoto::PackSpatialCellCoords(100.0f, 12.0f, 3000.0f, 1.0f);
		const auto uPos = migoto::UnpackSpatialCellCoords(kPos);
		ParityRequire(uPos.x == 100 && uPos.y == 12 && uPos.z == 3000, "spatial pack/unpack round-trip");
		ParityRequire(migoto::SpatialDistanceChebyshev(
			migoto::UnpackSpatialCellCoords(kOrigin), migoto::UnpackSpatialCellCoords(kWrap)) == 1u,
			"spatial toroidal wrap 4095->0 has Chebyshev distance 1");
		ParityRequire(migoto::SpatialDistanceChebyshev(
			migoto::UnpackSpatialCellCoords(kOrigin), migoto::UnpackSpatialCellCoords(kMid)) == 2048u,
			"spatial toroidal max X distance is 2048");
		ParityRequire(migoto::GetSpatialReuseRadius(2, 1.0f / 120.0f) == 2u, "spatial radius at 120 FPS stays base");
		ParityRequire(migoto::GetSpatialReuseRadius(2, 1.0f / 60.0f) == 4u, "spatial radius at 60 FPS doubles");
		ParityRequire(migoto::GetSpatialReuseRadius(2, 1.0f / 240.0f) == 1u, "spatial radius at 240 FPS scales to 1");
		ParityRequire(migoto::GetSpatialReuseRadius(UINT32_MAX, (std::numeric_limits<float>::max)()) == 2048u,
			"spatial radius saturates at toroidal max 2048");
		ParityRequire(migoto::GetSpatialReuseRadius(2, 0.0f) == 0u &&
			migoto::GetSpatialReuseRadius(2, -1.0f) == 0u &&
			migoto::GetSpatialReuseRadius(2, std::numeric_limits<float>::quiet_NaN()) == 0u &&
			migoto::GetSpatialReuseRadius(2, std::numeric_limits<float>::infinity()) == 0u,
			"spatial radius guards zero/negative/NaN/Inf frame time");
	}

	// Compile shaders shared across F8 GPU parts
	const auto vsFs = CompileHlsl(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0, 1);\n"
		"}\n", "main", "vs_5_0");
	const auto vsVbColor = CompileHlsl(
		"struct VSIn { float4 col : COLOR0; uint id : SV_VertexID; };\n"
		"struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
		"VSOut main(VSIn i) {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  VSOut o; o.pos = float4(p[i.id], 0, 1); o.col = i.col; return o;\n"
		"}\n", "main", "vs_5_0");
	const auto psPassCol = CompileHlsl(
		"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return col; }\n",
		"main", "ps_5_0");
	const auto psGreen = CompileHlsl("float4 main() : SV_Target { return float4(0,1,0,1); }\n", "main", "ps_5_0");
	const auto psBlue = CompileHlsl("float4 main() : SV_Target { return float4(0,0,1,1); }\n", "main", "ps_5_0");
	const auto psSampleT0 = CompileHlsl(
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)); }\n", "main", "ps_5_0");
	const auto psTriggerA = CompileHlsl("float4 main() : SV_Target { return float4(0.11,0.22,0.33,1); }\n", "main", "ps_5_0");
	const auto psTriggerB = CompileHlsl("float4 main() : SV_Target { return float4(0.44,0.55,0.66,1); }\n", "main", "ps_5_0");
	const auto psTriggerC = CompileHlsl("float4 main() : SV_Target { return float4(0.77,0.88,0.11,1); }\n", "main", "ps_5_0");
	const auto psTriggerD = CompileHlsl("float4 main() : SV_Target { return float4(0.21,0.31,0.41,1); }\n", "main", "ps_5_0");
	const auto psSamplePool0 = CompileHlsl(
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)) + float4(0,0,0,0.01); }\n", "main", "ps_5_0");
	const auto psSamplePool1 = CompileHlsl(
		"Texture2D<float4> t0 : register(t0);\n"
		"float4 main() : SV_Target { return t0.Load(int3(0,0,0)) + float4(0,0,0,0.02); }\n", "main", "ps_5_0");
	const auto psVb0 = CompileHlsl(
		"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return col + float4(0,0,0,0.01); }\n",
		"main", "ps_5_0");
	const auto psVb1 = CompileHlsl(
		"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target { return col + float4(0,0,0,0.02); }\n",
		"main", "ps_5_0");

	const auto csWriteA = CompileHlsl(
		"RWStructuredBuffer<float> u0 : register(u0);\n"
		"[numthreads(1,1,1)] void main() { u0[0] = 111.5; u0[1] = 1.0; }\n", "main", "cs_5_0");
	const auto csWriteB = CompileHlsl(
		"RWStructuredBuffer<float> u0 : register(u0);\n"
		"[numthreads(1,1,1)] void main() { u0[0] = 222.25; u0[1] = 2.0; }\n", "main", "cs_5_0");
	const auto csSumSrvs = CompileHlsl(
		"StructuredBuffer<float> t0 : register(t0);\n"
		"StructuredBuffer<float> t1 : register(t1);\n"
		"RWStructuredBuffer<float> u0 : register(u0);\n"
		"[numthreads(1,1,1)] void main() { u0[0] = t0[0] + t1[0]; }\n", "main", "cs_5_0");
	auto writeCso = [](const std::filesystem::path &path, ID3DBlob *blob) {
		std::ofstream out(path, std::ios::binary);
		out.write(static_cast<const char *>(blob->GetBufferPointer()), static_cast<std::streamsize>(blob->GetBufferSize()));
		ParityRequire(out.good(), "write F8 cso file");
	};
	writeCso(dir / L"cs_write_a.cso", csWriteA.Get());
	writeCso(dir / L"cs_write_b.cso", csWriteB.Get());
	writeCso(dir / L"cs_sum_srvs.cso", csSumSrvs.Get());

	const uint64_t psGreenHash = DX12ModHashShaderBytecode(psGreen->GetBufferPointer(), psGreen->GetBufferSize());
	const uint64_t psBlueHash = DX12ModHashShaderBytecode(psBlue->GetBufferPointer(), psBlue->GetBufferSize());
	const uint64_t psTriggerAHash = DX12ModHashShaderBytecode(psTriggerA->GetBufferPointer(), psTriggerA->GetBufferSize());
	const uint64_t psTriggerBHash = DX12ModHashShaderBytecode(psTriggerB->GetBufferPointer(), psTriggerB->GetBufferSize());
	const uint64_t psTriggerCHash = DX12ModHashShaderBytecode(psTriggerC->GetBufferPointer(), psTriggerC->GetBufferSize());
	const uint64_t psTriggerDHash = DX12ModHashShaderBytecode(psTriggerD->GetBufferPointer(), psTriggerD->GetBufferSize());
	const uint64_t psSamplePool0Hash = DX12ModHashShaderBytecode(psSamplePool0->GetBufferPointer(), psSamplePool0->GetBufferSize());
	const uint64_t psSamplePool1Hash = DX12ModHashShaderBytecode(psSamplePool1->GetBufferPointer(), psSamplePool1->GetBufferSize());
	const uint64_t psVb0Hash = DX12ModHashShaderBytecode(psVb0->GetBufferPointer(), psVb0->GetBufferSize());
	const uint64_t psVb1Hash = DX12ModHashShaderBytecode(psVb1->GetBufferPointer(), psVb1->GetBufferSize());

	// Graphics root signature: slot 0 = SRV table (t0)
	D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER gfxParam{};
	gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParam.DescriptorTable = { 1, &srvRange };
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 1, &gfxParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> sigBlob, errBlob;
	ParityCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob), "serialize F8 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)),
		"create F8 gfx RS");

	auto makePso = [&](ID3DBlob *vs, ID3DBlob *ps, bool withVb = false) {
		D3D12_INPUT_ELEMENT_DESC vbElem{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
		D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
		d.pRootSignature = gfxRs.Get();
		d.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
		d.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		if (withVb)
			d.InputLayout = { &vbElem, 1 };
		d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		d.SampleMask = UINT_MAX;
		d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		d.NumRenderTargets = 1;
		d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)), "create F8 PSO");
		return pso;
	};
	const auto psoGreen = makePso(vsFs.Get(), psGreen.Get());
	const auto psoBlue = makePso(vsFs.Get(), psBlue.Get());
	const auto psoTriggerA = makePso(vsFs.Get(), psTriggerA.Get());
	const auto psoTriggerB = makePso(vsFs.Get(), psTriggerB.Get());
	const auto psoTriggerC = makePso(vsFs.Get(), psTriggerC.Get());
	const auto psoTriggerD = makePso(vsFs.Get(), psTriggerD.Get());
	const auto psoSamplePool0 = makePso(vsFs.Get(), psSamplePool0.Get());
	const auto psoSamplePool1 = makePso(vsFs.Get(), psSamplePool1.Get());
	const auto psoVb0 = makePso(vsVbColor.Get(), psVb0.Get(), true);
	const auto psoVb1 = makePso(vsVbColor.Get(), psVb1.Get(), true);

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
	D3D12_RESOURCE_DESC rtDesc{};
	rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rtDesc.Width = 4;
	rtDesc.Height = 4;
	rtDesc.DepthOrArraySize = 1;
	rtDesc.MipLevels = 1;
	rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtDesc.SampleDesc.Count = 1;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rtMain, rtAux, dummySrvTex;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtMain)), "F8 rtMain");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtAux)), "F8 rtAux");
	rtDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&dummySrvTex)), "F8 dummySrvTex");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "F8 rtvHeap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv1{ rtv0.ptr + SIZE_T(rtvInc) };
	ctx.wrappedDevice->CreateRenderTargetView(rtMain.Get(), nullptr, rtv0);
	ctx.wrappedDevice->CreateRenderTargetView(rtAux.Get(), nullptr, rtv1);

	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "F8 srvHeap");
	ctx.wrappedDevice->CreateShaderResourceView(dummySrvTex.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());
	ID3D12DescriptorHeap *srvHeaps[] = { srvHeap.Get() };

	const D3D12_VIEWPORT vp4{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	const D3D12_RECT scissor4{ 0, 0, 4, 4 };
	const float black[4] = { 0, 0, 0, 1 };

	const auto savedTiming = Vm::frameTiming.load(std::memory_order_acquire);

	// --- Part 1: General Resource Pools (RWStructuredBuffer UAV, RT Texture2D, VB Buffer, Range Copy) ---
	{
		Vm::frameTiming.store({ 1.0f, 1.0f / 60.0f, 60.0f, 1.0f }, std::memory_order_release);
		std::ofstream(root) <<
			"[Constants]\n"
			"global $u0 = 0\n"
			"global $u1 = 0\n"
			"global $sum = 0\n"
			"global $u0_cleared = 0\n"
			"[ResourceSumOut]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 16\n"
			"[ResourceGreenVb]\n"
			"type = Buffer\n"
			"stride = 16\n"
			"data = R32G32B32A32_FLOAT 0 1 0 1 0 1 0 1 0 1 0 1\n"
			"[PoolUav]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 16\n"
			"pool_index_type = ring\n"
			"pool_size = 3\n"
			"pool_lazy_initialization = 0\n"
			"[PoolCopyDst]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"byte_width = 16\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"[PoolRt]\n"
			"type = Texture2D\n"
			"width = 4\n"
			"height = 4\n"
			"format = R8G8B8A8_UNORM\n"
			"bind_flags = render_target shader_resource\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"[PoolVb]\n"
			"type = Buffer\n"
			"stride = 16\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"data = R32G32B32A32_FLOAT 1 0 0 1 1 0 0 1 1 0 0 1\n"
			"[CustomShaderWriteA]\n"
			"cs = cs_write_a.cso\n"
			"cs-u0 = PoolUav[0]\n"
			"dispatch = 1, 1, 1\n"
			"[CustomShaderWriteB]\n"
			"cs = cs_write_b.cso\n"
			"cs-u0 = PoolUav[1]\n"
			"dispatch = 1, 1, 1\n"
			"[CustomShaderSumCopy]\n"
			"cs = cs_sum_srvs.cso\n"
			"cs-t0 = PoolCopyDst[0]\n"
			"cs-t1 = PoolCopyDst[1]\n"
			"cs-u0 = ResourceSumOut\n"
			"dispatch = 1, 1, 1\n"
			"[ShaderOverrideWritePools]\n"
			"hash = " << HexHash16(psTriggerAHash) << "\n"
			"run = CustomShaderWriteA\n"
			"run = CustomShaderWriteB\n"
			"PoolVb[1] = ref ResourceGreenVb\n"
			"handling = skip\n"
			"[ShaderOverrideStoreAndRangeCopy]\n"
			"hash = " << HexHash16(psTriggerBHash) << "\n"
			"store = $u0, PoolUav[0], 0\n"
			"store = $u1, PoolUav[1], 0\n"
			"PoolCopyDst[0:1] = copy PoolUav[0:1]\n"
			"run = CustomShaderSumCopy\n"
			"handling = skip\n"
			"[ShaderOverrideClearPoolUav]\n"
			"hash = " << HexHash16(psTriggerCHash) << "\n"
			"store = $sum, ResourceSumOut, 0\n"
			"clear = PoolUav[0] int 0x43480000\n"
			"handling = skip\n"
			"[ShaderOverrideReadCleared]\n"
			"hash = " << HexHash16(psTriggerDHash) << "\n"
			"store = $u0_cleared, PoolUav[0], 0\n"
			"handling = skip\n"
			"[ShaderOverrideRt0]\n"
			"hash = " << HexHash16(psGreenHash) << "\n"
			"o0 = PoolRt[0]\n"
			"[ShaderOverrideRt1]\n"
			"hash = " << HexHash16(psBlueHash) << "\n"
			"o0 = PoolRt[1]\n"
			"[ShaderOverrideSampleRt0]\n"
			"hash = " << HexHash16(psSamplePool0Hash) << "\n"
			"ps-t0 = PoolRt[0]\n"
			"[ShaderOverrideSampleRt1]\n"
			"hash = " << HexHash16(psSamplePool1Hash) << "\n"
			"ps-t0 = PoolRt[1]\n"
			"[ShaderOverrideVb0]\n"
			"hash = " << HexHash16(psVb0Hash) << "\n"
			"vb0 = PoolVb[0]\n"
			"[ShaderOverrideVb1]\n"
			"hash = " << HexHash16(psVb1Hash) << "\n"
			"vb0 = PoolVb[1]\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F8 Part 1 general resource pools INI");
		DX12ModRefreshRuntimeStateAfterReload();

		// CL 1: Populate PoolUav[0..1], PoolVb[1]=ref, render GREEN->PoolRt[0] and BLUE->PoolRt[1]
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, srvHeaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->SetPipelineState(psoTriggerA.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoBlue.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		// CL 2: store PoolUav[0..1], PoolCopyDst[0:1] = copy PoolUav[0:1], dispatch sum CS, sample PoolRt[0..1]
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, srvHeaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->SetPipelineState(psoTriggerB.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoSamplePool0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->SetPipelineState(psoSamplePool1.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxRt0 = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxRt1 = ReadTexturePixel(ctx, rtAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxRt0[0] == 0 && pxRt0[1] == 255 && pxRt0[2] == 0, "PoolRt[0] rendered and sampled GREEN");
		ParityRequire(pxRt1[0] == 0 && pxRt1[1] == 0 && pxRt1[2] == 255, "PoolRt[1] rendered and sampled BLUE");

		// CL 3: store sum, clear PoolUav[0], render using PoolVb[0] (RED) and PoolVb[1] (GREEN)
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, srvHeaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->SetPipelineState(psoTriggerC.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoVb0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->SetPipelineState(psoVb1.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxVb0 = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxVb1 = ReadTexturePixel(ctx, rtAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxVb0[0] == 255 && pxVb0[1] == 0 && pxVb0[2] == 0, "PoolVb[0] inline data rendered RED");
		ParityRequire(pxVb1[0] == 0 && pxVb1[1] == 255 && pxVb1[2] == 0, "PoolVb[1] = ref ResourceGreenVb rendered GREEN");

		// CL 4: store cleared PoolUav[0]
		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->SetPipelineState(psoTriggerD.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		Vm::State vm;
		ParityRequire(std::fabs(vm.Evaluate(L"$u0") - 111.5) < 1e-4, "PoolUav[0] store == 111.5");
		ParityRequire(std::fabs(vm.Evaluate(L"$u1") - 222.25) < 1e-4, "PoolUav[1] store == 222.25");
		ParityRequire(std::fabs(vm.Evaluate(L"$sum") - 333.75) < 1e-4, "PoolCopyDst[0:1] = copy PoolUav[0:1] summed to 333.75");
		ParityRequire(std::fabs(vm.Evaluate(L"$u0_cleared") - 200.0) < 1e-4, "clear = PoolUav[0] int 0x43480000 wrote 200.0");
		ParityRequire(ctx.debugErrorCount == 0, "F8 Part 1 produced zero D3D12 Debug Layer errors");
	}

	// --- Part 2: Variable Pools, pre/post, Element-Type Switch Reset, & pool_persist_variables ---
	{
		std::error_code ec;
		std::filesystem::remove(userIni, ec);
		Vm::frameTiming.store({ 2.0f, 1.0f / 60.0f, 60.0f, 2.0f }, std::memory_order_release);
		std::ofstream(root) <<
			"[Include]\n"
			"user_config = d3dx_user.ini\n"
			"[Constants]\n"
			"global $pre_seen = 0\n"
			"global $post_seen = 0\n"
			"global $v0_seen = 0\n"
			"global $sw_reset_before = 0\n"
			"global $sw_reset_after = 0\n"
			"global $sw_keep_after = 0\n"
			"global $p0 = 0\n"
			"global $p1 = 0\n"
			"global $p2 = 0\n"
			"global $pfifo = 0\n"
			"[ResourceBlueTex]\n"
			"filename = blue.dds\n"
			"[PoolVars]\n"
			"pool_index_type = ring\n"
			"pool_size = 4\n"
			"pool_variable_default_value = -5.0\n"
			"filename = red.dds\n"
			"[PoolSwitchReset]\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"pool_element_type_switch_reset = 1\n"
			"pool_variable_default_value = -9.0\n"
			"filename = red.dds\n"
			"[PoolSwitchKeep]\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"pool_element_type_switch_reset = 0\n"
			"pool_variable_default_value = -9.0\n"
			"filename = red.dds\n"
			"[PoolPersist]\n"
			"pool_index_type = ring\n"
			"pool_size = 3\n"
			"pool_variable_default_value = -2.0\n"
			"pool_persist_variables = 1\n"
			"filename = red.dds\n"
			"[PoolFifoNoPersist]\n"
			"pool_index_type = fifo\n"
			"pool_size = 3\n"
			"pool_variable_default_value = -4.0\n"
			"pool_persist_variables = 1\n"
			"filename = red.dds\n"
			"[ShaderOverrideVars]\n"
			"hash = " << HexHash16(psTriggerAHash) << "\n"
			"$PoolVars[0] = 42.5\n"
			"pre $PoolVars[1] = 10\n"
			"$pre_seen = $PoolVars[1]\n"
			"post $PoolVars[1] = $PoolVars[1] + 5\n"
			"$PoolSwitchReset[0] = 77\n"
			"$sw_reset_before = $PoolSwitchReset[0]\n"
			"PoolSwitchReset[0] = ref ResourceBlueTex\n"
			"$sw_reset_after = $PoolSwitchReset[0]\n"
			"$PoolSwitchKeep[0] = 77\n"
			"PoolSwitchKeep[0] = ref ResourceBlueTex\n"
			"$sw_keep_after = $PoolSwitchKeep[0]\n"
			"$PoolPersist[0] = 123.5\n"
			"$PoolPersist[2] = -45.25\n"
			"$PoolFifoNoPersist[7] = 88.0\n"
			"handling = skip\n"
			"[Present]\n"
			"$v0_seen = $PoolVars[0]\n"
			"$post_seen = $PoolVars[1]\n"
			"$p0 = $PoolPersist[0]\n"
			"$p1 = $PoolPersist[1]\n"
			"$p2 = $PoolPersist[2]\n"
			"$pfifo = $PoolFifoNoPersist[7]\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F8 Part 2 variable pools & persistence INI");
		DX12ModRefreshRuntimeStateAfterReload();

		ctx.Reset();
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->SetPipelineState(psoTriggerA.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		DX12PresentCall presentCall;
		DX12ModRunPresentPhase(nullptr, presentCall, false);
		Vm::State vm;
		ParityRequire(std::fabs(vm.Evaluate(L"$v0_seen") - 42.5) < 1e-4, "$PoolVars[0] == 42.5");
		ParityRequire(std::fabs(vm.Evaluate(L"$pre_seen") - 10.0) < 1e-4, "pre $PoolVars[1] == 10");
		ParityRequire(std::fabs(vm.Evaluate(L"$post_seen") - 15.0) < 1e-4, "post $PoolVars[1] == 15");
		ParityRequire(std::fabs(vm.Evaluate(L"$sw_reset_before") - 77.0) < 1e-4, "$PoolSwitchReset[0] before ref == 77");
		ParityRequire(std::fabs(vm.Evaluate(L"$sw_reset_after") - (-9.0)) < 1e-4,
			"pool_element_type_switch_reset=1 reset variable to -9.0 on resource ref");
		ParityRequire(std::fabs(vm.Evaluate(L"$sw_keep_after") - 77.0) < 1e-4,
			"pool_element_type_switch_reset=0 kept variable 77 on resource ref");
		ParityRequire(std::fabs(vm.Evaluate(L"$p0") - 123.5) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$p1") - (-2.0)) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$p2") - (-45.25)) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$pfifo") - 88.0) < 1e-4,
			"persisted ring pool and fifo pool values before save");

		DX12ModSavePersistStateOnExit();
		std::ifstream userIn(userIni, std::ios::binary);
		ParityRequire(userIn.good(), "d3dx_user.ini written for pool_persist_variables");
		const std::string userText((std::istreambuf_iterator<char>(userIn)), std::istreambuf_iterator<char>());
		ParityRequire(userText.find("$poolpersist[0]") != std::string::npos &&
			userText.find("$poolpersist[2]") != std::string::npos,
			"d3dx_user.ini contains persisted ring pool slots");
		ParityRequire(userText.find("$poolfifonopersist") == std::string::npos,
			"fifo pool with pool_persist_variables=1 was not persisted");

		// Reload (F10) and verify persisted ring pool slots survived while FIFO reset
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"reload F8 Part 2 after d3dx_user.ini save");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12ModRunPresentPhase(nullptr, presentCall, false);
		Vm::State vmReload;
		ParityRequire(std::fabs(vmReload.Evaluate(L"$p0") - 123.5) < 1e-4, "$PoolPersist[0] survived reload (123.5)");
		ParityRequire(std::fabs(vmReload.Evaluate(L"$p1") - (-2.0)) < 1e-4, "$PoolPersist[1] stayed default (-2.0)");
		ParityRequire(std::fabs(vmReload.Evaluate(L"$p2") - (-45.25)) < 1e-4, "$PoolPersist[2] survived reload (-45.25)");
		ParityRequire(std::fabs(vmReload.Evaluate(L"$pfifo") - (-4.0)) < 1e-4, "$PoolFifoNoPersist[7] reset to default (-4.0)");
		std::filesystem::remove(userIni, ec);
	}

	// --- Part 3 & 4: Spatial Index, Expiration & ->LastFrame ---
	{
		const float k100 = migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(100.0f, 0.0f, 0.0f, 1.0f));
		const float k102 = migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(102.0f, 0.0f, 0.0f, 1.0f));
		const float k104 = migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(104.0f, 0.0f, 0.0f, 1.0f));
		const float k106 = migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(106.0f, 0.0f, 0.0f, 1.0f));
		const float k4095 = migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(4095.0f, 0.0f, 0.0f, 1.0f));
		const float k0 = migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(0.0f, 0.0f, 0.0f, 1.0f));

		std::ofstream(root) <<
			"[Constants]\n"
			"global $step = 0\n"
			"global $key_a = 0\n"
			"global $key_b = 0\n"
			"global $key_c = 0\n"
			"global $key_d = 0\n"
			"global $key_w = 0\n"
			"global $key_z = 0\n"
			"global $sp_hit2 = 0\n"
			"global $sp_miss4 = 0\n"
			"global $sp_miss4_idx = 0\n"
			"global $sp_rekey_hit = 0\n"
			"global $sp_hit4_60 = 0\n"
			"global $sp_wrap = 0\n"
			"global $exp_lf_init = 0\n"
			"global $fifo_lf_miss = 0\n"
			"global $fifo_idx_miss = 0\n"
			"global $exp_lf_w = 0\n"
			"global $exp_val_13 = 0\n"
			"global $exp_val_14 = 0\n"
			"global $exp_lf_14 = 0\n"
			"global $ref_lf_12 = 0\n"
			"global $ref_val_15 = 0\n"
			"global $ref_val_19 = 0\n"
			"global $ref_lf_19 = 0\n"
			"[PoolSpat]\n"
			"pool_index_type = spatial\n"
			"pool_spatial_radius = 2\n"
			"pool_size = 4\n"
			"pool_variable_default_value = -3.0\n"
			"filename = red.dds\n"
			"[PoolExp]\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"pool_expiration_timeout_frames = 3\n"
			"pool_expiration_reset_elements = 1\n"
			"pool_expiration_refresh_on_read = 0\n"
			"pool_variable_default_value = -1.0\n"
			"filename = red.dds\n"
			"[PoolRef]\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"pool_expiration_timeout_frames = 3\n"
			"pool_expiration_reset_elements = 1\n"
			"pool_expiration_refresh_on_read = 1\n"
			"pool_variable_default_value = -1.0\n"
			"filename = red.dds\n"
			"[PoolFifoLf]\n"
			"pool_index_type = fifo\n"
			"pool_size = 2\n"
			"pool_allocate_slot_on_missing = 0\n"
			"filename = red.dds\n"
			"[Present]\n"
			"if $step == 1\n"
			"  $PoolSpat[$key_a] = 55.0\n"
			"  $sp_miss4 = $PoolSpat[$key_c]\n"
			"  $sp_miss4_idx = #PoolSpat[$key_c]\n"
			"  $sp_hit2 = $PoolSpat[$key_b]\n"
			"  $sp_rekey_hit = $PoolSpat[$key_c]\n"
			"  $PoolSpat[$key_w] = 88.0\n"
			"  $sp_wrap = $PoolSpat[$key_z]\n"
			"elif $step == 2\n"
			"  $sp_hit4_60 = $PoolSpat[$key_d]\n"
			"elif $step == 10\n"
			"  $exp_lf_init = PoolExp[0]->LastFrame\n"
			"  $fifo_lf_miss = PoolFifoLf[42]->LastFrame\n"
			"  $fifo_idx_miss = #PoolFifoLf[42]\n"
			"  $PoolExp[0] = 99.0\n"
			"  $PoolRef[0] = 77.0\n"
			"  $exp_lf_w = PoolExp[0]->LastFrame\n"
			"elif $step == 12\n"
			"  $ref_lf_12 = PoolRef[0]->LastFrame\n"
			"elif $step == 13\n"
			"  $exp_val_13 = $PoolExp[0]\n"
			"elif $step == 14\n"
			"  $exp_val_14 = $PoolExp[0]\n"
			"  $exp_lf_14 = PoolExp[0]->LastFrame\n"
			"elif $step == 15\n"
			"  $ref_val_15 = $PoolRef[0]\n"
			"elif $step == 19\n"
			"  $ref_lf_19 = PoolRef[0]->LastFrame\n"
			"  $ref_val_19 = $PoolRef[0]\n"
			"endif\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F8 Part 3/4 spatial & expiration INI");
		DX12ModRefreshRuntimeStateAfterReload();

		Vm::SetGlobal(L"$key_a", k100);
		Vm::SetGlobal(L"$key_b", k102);
		Vm::SetGlobal(L"$key_c", k104);
		Vm::SetGlobal(L"$key_d", k106);
		Vm::SetGlobal(L"$key_w", k4095);
		Vm::SetGlobal(L"$key_z", k0);

		DX12PresentCall presentCall;
		// Spatial at 120 FPS (radius 2)
		Vm::frameTiming.store({ 1.0f, 1.0f / 120.0f, 120.0f, 100.0f }, std::memory_order_release);
		Vm::SetGlobal(L"$step", 1.0);
		DX12ModRunPresentPhase(nullptr, presentCall, false);
		// Spatial at 60 FPS (radius scales to 4; key_c was rekeyed at 104, so 106 is within radius, wait: let's test key 108 = dist 4!)
		Vm::SetGlobal(L"$key_d", migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(108.0f, 0.0f, 0.0f, 1.0f)));
		Vm::frameTiming.store({ 1.02f, 1.0f / 60.0f, 60.0f, 101.0f }, std::memory_order_release);
		Vm::SetGlobal(L"$step", 2.0);
		DX12ModRunPresentPhase(nullptr, presentCall, false);

		// Expiration steps at frames 10, 12, 13, 14, 15, 19
		for (const int f : { 10, 12, 13, 14, 15, 19 }) {
			Vm::frameTiming.store({ float(f) / 60.0f, 1.0f / 60.0f, 60.0f, float(f) }, std::memory_order_release);
			Vm::SetGlobal(L"$step", double(f));
			DX12ModRunPresentPhase(nullptr, presentCall, false);
		}

		Vm::State vm;
		ParityRequire(std::fabs(vm.Evaluate(L"$sp_miss4") - (-3.0)) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$sp_miss4_idx") - (-1.0)) < 1e-4,
			"spatial miss at dist 4 (120 FPS) returns default and -1 index");
		ParityRequire(std::fabs(vm.Evaluate(L"$sp_hit2") - 55.0) < 1e-4, "spatial hit at dist 2 (120 FPS)");
		ParityRequire(std::fabs(vm.Evaluate(L"$sp_rekey_hit") - 55.0) < 1e-4,
			"spatial neighbor hit rekeyed slot 100->102 so 104 now hits within dist 2");
		ParityRequire(std::fabs(vm.Evaluate(L"$sp_hit4_60") - 55.0) < 1e-4,
			"spatial hit at dist 4 (104->108) when 60 FPS doubles radius");
		ParityRequire(std::fabs(vm.Evaluate(L"$sp_wrap") - 88.0) < 1e-4, "spatial toroidal wrap 4095->0 hit");
		ParityRequire(std::fabs(vm.Evaluate(L"$exp_lf_init") - (-1.0)) < 1e-4, "unwritten ring slot ->LastFrame == -1");
		ParityRequire(std::fabs(vm.Evaluate(L"$fifo_lf_miss") - 0.0) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$fifo_idx_miss") - (-1.0)) < 1e-4,
			"missing FIFO key ->LastFrame == 0 without allocating");
		ParityRequire(std::fabs(vm.Evaluate(L"$exp_lf_w") - 10.0) < 1e-4, "written ring slot ->LastFrame == 10");
		ParityRequire(std::fabs(vm.Evaluate(L"$exp_val_13") - 99.0) < 1e-4, "PoolExp alive at frame 13 (age 3 <= 3)");
		ParityRequire(std::fabs(vm.Evaluate(L"$exp_val_14") - (-1.0)) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$exp_lf_14") - (-1.0)) < 1e-4,
			"PoolExp expired at frame 14 (age 4 > 3) and reset element + LastFrame");
		ParityRequire(std::fabs(vm.Evaluate(L"$ref_lf_12") - 12.0) < 1e-4,
			"PoolRef ->LastFrame at frame 12 refreshed last_update_frame to 12 (DX11 parity)");
		ParityRequire(std::fabs(vm.Evaluate(L"$ref_val_15") - 77.0) < 1e-4,
			"PoolRef alive at frame 15 because frame 12 read refreshed expiration");
		ParityRequire(std::fabs(vm.Evaluate(L"$ref_val_19") - (-1.0)) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$ref_lf_19") - (-1.0)) < 1e-4,
			"PoolRef expired at frame 19 (age 4 after frame 15 refresh)");
	}

	// --- Part 5: Pool Proxy (= ref / = copy_desc / = null / cycle guard) & Per-Slot max_copies_per_frame ---
	{
		Vm::frameTiming.store({ 5.0f, 1.0f / 60.0f, 60.0f, 50.0f }, std::memory_order_release);
		std::ofstream(root) <<
			"[Constants]\n"
			"global $sz_proxied = 0\n"
			"global $sz_after_copy = 0\n"
			"global $sz_explicit_ref = 0\n"
			"global $val_target = 0\n"
			"global $sz_after_cycle = 0\n"
			"global $sz_clone = 0\n"
			"global $sz_detached = 0\n"
			"global $val_target_after_detach = 0\n"
			"[ResourceRedTex]\n"
			"filename = red.dds\n"
			"[ResourceBlueTex]\n"
			"filename = blue.dds\n"
			"[PoolTarget]\n"
			"pool_index_type = ring\n"
			"pool_size = 4\n"
			"pool_variable_default_value = -6.0\n"
			"filename = red.dds\n"
			"[PoolProxy]\n"
			"pool_index_type = ring\n"
			"pool_size = 1\n"
			"filename = red.dds\n"
			"[PoolClone]\n"
			"pool_index_type = ring\n"
			"pool_size = 1\n"
			"filename = red.dds\n"
			"[PoolLim]\n"
			"pool_index_type = ring\n"
			"pool_size = 2\n"
			"max_copies_per_frame = 1\n"
			"filename = red.dds\n"
			"[Present]\n"
			"PoolProxy = copy PoolTarget\n"
			"$sz_after_copy = #PoolProxy\n"
			"PoolProxy = PoolTarget\n"
			"$sz_proxied = #PoolProxy\n"
			"$PoolProxy[2] = 321.0\n"
			"$val_target = $PoolTarget[2]\n"
			"PoolTarget = ref PoolProxy\n"
			"$sz_after_cycle = #PoolTarget\n"
			"PoolClone = copy_desc PoolTarget\n"
			"$sz_clone = #PoolClone\n"
			"PoolProxy = null\n"
			"$sz_detached = #PoolProxy\n"
			"$val_target_after_detach = $PoolTarget[2]\n"
			"PoolProxy = ref PoolTarget\n"
			"$sz_explicit_ref = #PoolProxy\n"
			"PoolProxy = null\n"
			"[ShaderOverrideLimStep1]\n"
			"hash = " << HexHash16(psTriggerAHash) << "\n"
			"PoolLim[0] = ref ResourceRedTex\n"
			"PoolLim[0] = ref ResourceBlueTex\n"
			"PoolLim[1] = ref ResourceBlueTex\n"
			"handling = skip\n"
			"[ShaderOverrideLimReset]\n"
			"hash = " << HexHash16(psTriggerBHash) << "\n"
			"reset_per_frame_limits = PoolLim\n"
			"PoolLim[0] = ref ResourceBlueTex\n"
			"handling = skip\n"
			"[ShaderOverrideSampleLim0]\n"
			"hash = " << HexHash16(psSamplePool0Hash) << "\n"
			"ps-t0 = PoolLim[0]\n"
			"[ShaderOverrideSampleLim1]\n"
			"hash = " << HexHash16(psSamplePool1Hash) << "\n"
			"ps-t0 = PoolLim[1]\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F8 Part 5 proxy & per-slot limits INI");
		DX12ModRefreshRuntimeStateAfterReload();

		DX12PresentCall presentCall;
		DX12ModRunPresentPhase(nullptr, presentCall, false);
		Vm::State vm;
		ParityRequire(vm.Evaluate(L"$sz_after_copy") == 1.0, "whole-pool deep copy rejected");
		ParityRequire(vm.Evaluate(L"$sz_proxied") == 4.0 && vm.Evaluate(L"$sz_explicit_ref") == 4.0,
			"implicit and explicit pool references both forward capacity");
		ParityRequire(std::fabs(vm.Evaluate(L"$val_target") - 321.0) < 1e-4, "$PoolProxy[2] wrote through to $PoolTarget[2]");
		ParityRequire(std::fabs(vm.Evaluate(L"$sz_after_cycle") - 4.0) < 1e-4, "cycle PoolTarget = ref PoolProxy rejected safely");
		ParityRequire(std::fabs(vm.Evaluate(L"$sz_clone") - 4.0) < 1e-4, "PoolClone = copy_desc PoolTarget copied pool_size 4");
		ParityRequire(std::fabs(vm.Evaluate(L"$sz_detached") - 1.0) < 1e-4 &&
			std::fabs(vm.Evaluate(L"$val_target_after_detach") - 321.0) < 1e-4,
			"PoolProxy = null detached without wiping PoolTarget");

		// Per-slot max_copies_per_frame = 1: slot 0 stays RED on 2nd ref, slot 1 succeeds BLUE
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, srvHeaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->SetPipelineState(psoTriggerA.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoSamplePool0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->SetPipelineState(psoSamplePool1.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxLim0 = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxLim1 = ReadTexturePixel(ctx, rtAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxLim0[0] == 255 && pxLim0[1] == 0 && pxLim0[2] == 0,
			"PoolLim[0] blocked 2nd write in same frame (stayed RED)");
		ParityRequire(pxLim1[0] == 0 && pxLim1[1] == 0 && pxLim1[2] == 255,
			"PoolLim[1] had independent per-slot quota (became BLUE)");

		// reset_per_frame_limits = PoolLim allows slot 0 to update to BLUE in the same frame
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, srvHeaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->SetPipelineState(psoTriggerB.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoSamplePool0.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxLim0After = ReadTexturePixel(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(pxLim0After[0] == 0 && pxLim0After[1] == 0 && pxLim0After[2] == 255,
			"reset_per_frame_limits = PoolLim unlocked PoolLim[0] to BLUE");
		ParityRequire(ctx.debugErrorCount == 0, "F8 Part 5 produced zero D3D12 Debug Layer errors");
	}

	// Clean up
	Vm::frameTiming.store(savedTiming, std::memory_order_release);
	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F8 test");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F8 general resource pools, variable pools, spatial index, expiration & persistence");
}

void TestIdentityGettersReflectionHashesAndDrawGate(ID3D12Device *device)
{
	using namespace Bunny;
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateParityTempDir(L"parity-f9-id-refl-hash-");
	const auto root = dir / L"d3dx.ini";

	ParityGpuContext ctx(device);
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_HEAP_PROPERTIES uploadHeap{};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;

	// Create 4x4 RT and D32 DSV
	D3D12_RESOURCE_DESC rtDesc{};
	rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rtDesc.Width = 4;
	rtDesc.Height = 4;
	rtDesc.DepthOrArraySize = 1;
	rtDesc.MipLevels = 1;
	rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtDesc.SampleDesc.Count = 1;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rtMain;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtMain)), "F9 rtMain");

	D3D12_RESOURCE_DESC dsDesc = rtDesc;
	dsDesc.Format = DXGI_FORMAT_D32_FLOAT;
	dsDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> ds32;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &dsDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&ds32)), "F9 ds32");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "F9 rtvHeap");
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateRenderTargetView(rtMain.Get(), nullptr, rtv0);

	D3D12_DESCRIPTOR_HEAP_DESC dsvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)), "F9 dsvHeap");
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.wrappedDevice->CreateDepthStencilView(ds32.Get(), nullptr, dsv0);

	// Create 2x2 SRV texture, StructuredBuffer (stride 48), RawBuffer (64B), 2 CBs (256B), VB (3 vertices x 28B = 84B -> 256B), IB (3 uint32 = 12B -> 256B)
	auto makeUploadBuf = [&](const void *data, UINT bytes, UINT allocBytes = 256) -> ComPtr<ID3D12Resource> {
		D3D12_RESOURCE_DESC bd{};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = (std::max)(UINT64{allocBytes}, UINT64{bytes});
		bd.Height = 1;
		bd.DepthOrArraySize = 1;
		bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> res;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&res)), "F9 upload buf");
		void *mapped = nullptr;
		ParityCheckHr(res->Map(0, nullptr, &mapped), "F9 map upload buf");
		std::memset(mapped, 0, static_cast<size_t>(bd.Width));
		if (data && bytes)
			std::memcpy(mapped, data, bytes);
		res->Unmap(0, nullptr);
		return res;
	};

	// Vertex buffer: 3 vertices of {float3 pos (12B), float4 color (16B)} = 28 bytes/vertex
	const float vbData[21] = {
		-1.0f, -1.0f, 0.5f,  1.0f, 0.0f, 0.0f, 1.0f,
		-1.0f,  3.0f, 0.5f,  0.0f, 1.0f, 0.0f, 1.0f,
		 3.0f, -1.0f, 0.5f,  0.0f, 0.0f, 1.0f, 1.0f
	};
	ComPtr<ID3D12Resource> vbA = makeUploadBuf(vbData, sizeof(vbData), 256);
	const uint32_t ibData[3] = { 0, 1, 2 };
	ComPtr<ID3D12Resource> ibA = makeUploadBuf(ibData, sizeof(ibData), 256);

	const float cbAData[8] = { 10.5f, 20.5f, 30.5f, 1.0f, 100.0f, 200.0f, 300.0f, 400.0f };
	const float cbBData[8] = { 11.2f, 20.8f, 30.2f, 1.0f, 100.0f, 200.0f, 300.0f, 400.0f };
	ComPtr<ID3D12Resource> cbA = makeUploadBuf(cbAData, sizeof(cbAData), 256);
	ComPtr<ID3D12Resource> cbB = makeUploadBuf(cbBData, sizeof(cbBData), 256);

	const float sbData[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
	ComPtr<ID3D12Resource> sbBuf = makeUploadBuf(sbData, sizeof(sbData), 256);
	ComPtr<ID3D12Resource> rawBuf = makeUploadBuf(sbData, sizeof(sbData), 256);

	D3D12_RESOURCE_DESC texDesc = rtDesc;
	texDesc.Width = 2;
	texDesc.Height = 2;
	texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
	ComPtr<ID3D12Resource> tex2d;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&tex2d)), "F9 tex2d");

	D3D12_RESOURCE_DESC uavBufDesc{};
	uavBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	uavBufDesc.Width = 256;
	uavBufDesc.Height = 1;
	uavBufDesc.DepthOrArraySize = 1;
	uavBufDesc.MipLevels = 1;
	uavBufDesc.SampleDesc.Count = 1;
	uavBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	uavBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> csUavBuf;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&csUavBuf)), "F9 csUav");

	// Shader-visible CBV/SRV/UAV descriptor heap:
	// [0] t0 Texture2D, [1] t1 unused, [2] t2 StructuredBuffer(stride 48), [3..4] unused, [5] t5 RawBuffer
	// [6] b0 VS CB, [7] b1 PS CB, [8] b2 VS dyn CB, [9] CS t1 StructuredBuffer(stride 12), [10] CS u0 UAV
	D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 12, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "F9 srvHeap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto cpuAt = [&](UINT i) -> D3D12_CPU_DESCRIPTOR_HANDLE {
		return { srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * srvInc };
	};
	auto gpuAt = [&](UINT i) -> D3D12_GPU_DESCRIPTOR_HANDLE {
		return { srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * srvInc };
	};
	D3D12_SHADER_RESOURCE_VIEW_DESC t0Desc{};
	t0Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	t0Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	t0Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	t0Desc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(tex2d.Get(), &t0Desc, cpuAt(0));

	D3D12_SHADER_RESOURCE_VIEW_DESC t2Desc{};
	t2Desc.Format = DXGI_FORMAT_UNKNOWN;
	t2Desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	t2Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	t2Desc.Buffer.NumElements = 1;
	t2Desc.Buffer.StructureByteStride = 48;
	ctx.wrappedDevice->CreateShaderResourceView(sbBuf.Get(), &t2Desc, cpuAt(2));

	D3D12_SHADER_RESOURCE_VIEW_DESC t5Desc{};
	t5Desc.Format = DXGI_FORMAT_R32_TYPELESS;
	t5Desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	t5Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	t5Desc.Buffer.NumElements = 16;
	t5Desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	ctx.wrappedDevice->CreateShaderResourceView(rawBuf.Get(), &t5Desc, cpuAt(5));

	D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{ cbA->GetGPUVirtualAddress(), 256 };
	ctx.wrappedDevice->CreateConstantBufferView(&cbvDesc, cpuAt(6));
	ctx.wrappedDevice->CreateConstantBufferView(&cbvDesc, cpuAt(7));
	ctx.wrappedDevice->CreateConstantBufferView(&cbvDesc, cpuAt(8));

	D3D12_SHADER_RESOURCE_VIEW_DESC csT1Desc{};
	csT1Desc.Format = DXGI_FORMAT_UNKNOWN;
	csT1Desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	csT1Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	csT1Desc.Buffer.NumElements = 4;
	csT1Desc.Buffer.StructureByteStride = 12;
	ctx.wrappedDevice->CreateShaderResourceView(sbBuf.Get(), &csT1Desc, cpuAt(9));

	D3D12_UNORDERED_ACCESS_VIEW_DESC csU0Desc{};
	csU0Desc.Format = DXGI_FORMAT_UNKNOWN;
	csU0Desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	csU0Desc.Buffer.NumElements = 4;
	csU0Desc.Buffer.StructureByteStride = 4;
	ctx.wrappedDevice->CreateUnorderedAccessView(csUavBuf.Get(), nullptr, &csU0Desc, cpuAt(10));

	// Graphics Root Signature: [0] PS SRV table t0..t5, [1] VS CBV b0, [2] PS CBV b1 (table), [3] VS CBV b2
	D3D12_DESCRIPTOR_RANGE gfxSrvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0 };
	D3D12_DESCRIPTOR_RANGE gfxCb0Range{ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 0 };
	D3D12_DESCRIPTOR_RANGE gfxCb1Range{ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 0 };
	D3D12_DESCRIPTOR_RANGE gfxCb2Range{ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 2, 0, 0 };
	D3D12_ROOT_PARAMETER gfxParams[4]{};
	gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[0].DescriptorTable = { 1, &gfxSrvRange };
	gfxParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[1].DescriptorTable = { 1, &gfxCb0Range };
	gfxParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	gfxParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[2].DescriptorTable = { 1, &gfxCb1Range };
	gfxParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	gfxParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[3].DescriptorTable = { 1, &gfxCb2Range };
	gfxParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 4, gfxParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "F9 gfx RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "F9 create gfx RS");

	// Compute Root Signature: [0] CBV b0, [1] SRV t1, [2] UAV u0
	D3D12_DESCRIPTOR_RANGE csCb0Range{ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 0 };
	D3D12_DESCRIPTOR_RANGE csT1Range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0 };
	D3D12_DESCRIPTOR_RANGE csU0Range{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER csParams[3]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[0].DescriptorTable = { 1, &csCb0Range };
	csParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[1].DescriptorTable = { 1, &csT1Range };
	csParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	csParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[2].DescriptorTable = { 1, &csU0Range };
	csParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 3, csParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	rsBlob.Reset(); rsErr.Reset();
	ParityCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "F9 cs RS");
	ComPtr<ID3D12RootSignature> csRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&csRs)), "F9 create cs RS");

	// Compile shaders with rich CB & SRV declarations (DXBC SM5.0)
	const auto vsBlob = CompileHlsl(
		"cbuffer Cb0 : register(b0) { float4 v0; float4 v1; float4 v2; float4 v3; };\n"
		"cbuffer Cb2 : register(b2) { float4 arr[8]; };\n"
		"struct VsIn { float3 pos : POSITION; float4 col : COLOR; };\n"
		"struct VsOut { float4 pos : SV_Position; float4 col : COLOR; };\n"
		"VsOut main(VsIn input, uint vid : SV_VertexID) {\n"
		"  VsOut o;\n"
		"  o.pos = float4(input.pos.xy + (v0.xy + v3.xy) * 0.0001f, input.pos.z, 1.0);\n"
		"  o.col = input.col + arr[vid & 7] * 0.0001f;\n"
		"  return o;\n"
		"}\n", "main", "vs_5_0");
	const auto psBlob = CompileHlsl(
		"cbuffer PsCb1 : register(b1) { float4 p0; float4 p1; };\n"
		"Texture2D<float4> tex0 : register(t0);\n"
		"struct BigElem { float4 a; float4 b; float4 c; };\n"
		"StructuredBuffer<BigElem> sb2 : register(t2);\n"
		"ByteAddressBuffer raw5 : register(t5);\n"
		"float4 main(float4 pos : SV_Position, float4 col : COLOR) : SV_Target {\n"
		"  float4 s = tex0.Load(int3(0, 0, 0)) + sb2[0].a + asfloat(raw5.Load(0)) + p0 + p1;\n"
		"  return col + s * 0.0001f;\n"
		"}\n", "main", "ps_5_0");
	const auto csBlob = CompileHlsl(
		"cbuffer CsCb0 : register(b0) { float4 c0; float4 c1; float4 c2; };\n"
		"StructuredBuffer<float3> csIn : register(t1);\n"
		"RWStructuredBuffer<float> csOut : register(u0);\n"
		"[numthreads(1,1,1)]\n"
		"void main(uint3 id : SV_DispatchThreadID) {\n"
		"  csOut[0] = csIn[0].x + c0.x + c2.x;\n"
		"}\n", "main", "cs_5_0");

	const D3D12_INPUT_ELEMENT_DESC layoutElems[2] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxPsoDesc{};
	gfxPsoDesc.pRootSignature = gfxRs.Get();
	gfxPsoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	gfxPsoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
	gfxPsoDesc.InputLayout = { layoutElems, 2 };
	gfxPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gfxPsoDesc.SampleMask = UINT_MAX;
	gfxPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gfxPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gfxPsoDesc.DepthStencilState.DepthEnable = FALSE;
	gfxPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gfxPsoDesc.NumRenderTargets = 1;
	gfxPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gfxPsoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	gfxPsoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> gfxPso;
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gfxPsoDesc, IID_PPV_ARGS(&gfxPso)), "F9 create gfx PSO");

	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
	csPsoDesc.pRootSignature = csRs.Get();
	csPsoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> csPso;
	ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)), "F9 create cs PSO");

	const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
	const uint64_t csHash = DX12ModHashShaderBytecode(csBlob->GetBufferPointer(), csBlob->GetBufferSize());
	wchar_t psHex[32]{}, csHex[32]{};
	swprintf_s(psHex, L"%016llx", static_cast<unsigned long long>(psHash));
	swprintf_s(csHex, L"%016llx", static_cast<unsigned long long>(csHash));

	const D3D12_VERTEX_BUFFER_VIEW vbv{ vbA->GetGPUVirtualAddress(), sizeof(vbData), 28 };
	const D3D12_INDEX_BUFFER_VIEW ibv{ ibA->GetGPUVirtualAddress(), sizeof(ibData), DXGI_FORMAT_R32_UINT };
	const D3D12_VIEWPORT vp4{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	const D3D12_RECT scissor4{ 0, 0, 4, 4 };
	ID3D12DescriptorHeap *heaps[1] = { srvHeap.Get() };

	auto runGfxAndCs = [&](ID3D12Resource *psCbBuf) {
		D3D12_CONSTANT_BUFFER_VIEW_DESC d{ psCbBuf->GetGPUVirtualAddress(), 256 };
		ctx.wrappedDevice->CreateConstantBufferView(&d, cpuAt(7));
		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
		ctx.list->SetGraphicsRootDescriptorTable(1, gpuAt(6));
		ctx.list->SetGraphicsRootDescriptorTable(2, gpuAt(7));
		ctx.list->SetGraphicsRootDescriptorTable(3, gpuAt(8));
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &scissor4);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, &dsv0);
		ctx.list->SetPipelineState(gfxPso.Get());
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetComputeRootDescriptorTable(0, gpuAt(6));
		ctx.list->SetComputeRootDescriptorTable(1, gpuAt(9));
		ctx.list->SetComputeRootDescriptorTable(2, gpuAt(10));
		ctx.list->SetPipelineState(csPso.Get());
		ctx.list->Dispatch(1, 1, 1);
		ctx.SubmitAndWait();
	};

	const auto savedTiming = Vm::frameTiming.load(std::memory_order_acquire);
	Vm::frameTiming.store({ 1.0f, 1.0f / 120.0f, 120.0f, 10.0f }, std::memory_order_release);

	// === Part 1: @ Identity, BindFlags, SourceStride, ElementFormat/Offset, Shader Reflection (VS/PS/CS/unbound HS) ===
	{
		std::wofstream out(root);
		out << L"[Constants]\n"
			L"global $id_null = -1\n"
			L"global $id_res1 = 0\n"
			L"global $id_res2 = 0\n"
			L"global $id_poolA = 0\n"
			L"global $id_poolB = 0\n"
			L"global $id_poolB_ref = 0\n"
			L"global $id_poolB_null = 0\n"
			L"global $id_slot0 = 0\n"
			L"global $id_slot1 = 0\n"
			L"global $id_vb0 = 0\n"
			L"global $id_ib = 0\n"
			L"global $id_pst0 = 0\n"
			L"global $id_pscb1 = 0\n"
			L"global $id_o0 = 0\n"
			L"global $id_od = 0\n"
			L"global $bf_named = 0\n"
			L"global $bf_vb0 = 0\n"
			L"global $bf_ib = 0\n"
			L"global $bf_cb1 = 0\n"
			L"global $bf_o0 = 0\n"
			L"global $bf_od = 0\n"
			L"global $bf_null = -1\n"
			L"global $ss_copy = -9\n"
			L"global $ss_named = -9\n"
			L"global $ss_vb0 = -9\n"
			L"global $ef_pos = -9\n"
			L"global $eo_pos = -9\n"
			L"global $ef_col = -9\n"
			L"global $eo_col = -9\n"
			L"global $eo_col_after = -9\n"
			L"global $ef_missing = 0\n"
			L"global $vs_cb_mask = -9\n"
			L"global $vs_cb_cnt = -9\n"
			L"global $vs_cb_first = -9\n"
			L"global $vs_cb_last = -9\n"
			L"global $vs_cb_t0 = -9\n"
			L"global $vs_cb_s0 = -9\n"
			L"global $vs_cb_t1 = -9\n"
			L"global $vs_cb_s1 = -9\n"
			L"global $vs_cb_t2 = -9\n"
			L"global $vs_cb_s2 = -9\n"
			L"global $vs_cb_oob = 0\n"
			L"global $ps_srv_mask = -9\n"
			L"global $ps_srv_cnt = -9\n"
			L"global $ps_srv_first = -9\n"
			L"global $ps_srv_last = -9\n"
			L"global $ps_t0_type = -9\n"
			L"global $ps_t0_dim = -9\n"
			L"global $ps_t0_str = -9\n"
			L"global $ps_t2_type = -9\n"
			L"global $ps_t2_dim = -9\n"
			L"global $ps_t2_str = -9\n"
			L"global $ps_t5_type = -9\n"
			L"global $ps_t5_dim = -9\n"
			L"global $ps_t5_str = -9\n"
			L"global $ps_t1_type = -9\n"
			L"global $ps_t1_dim = 0\n"
			L"global $ps_t_oob = 0\n"
			L"global $hs_unbound = 9\n"
			L"global $hs_unbound_slot = 9\n"
			L"global $cs_cb_cnt = -9\n"
			L"global $cs_cb_s0 = -9\n"
			L"global $cs_srv_cnt = -9\n"
			L"global $cs_srv_first = -9\n"
			L"global $cs_srv_t1_type = -9\n"
			L"global $cs_srv_t1_str = -9\n"
			L"global $cs_srv_t1_dim = -9\n"
			L"global $cs_vs_unbound = 9\n"
			L"global $pool_slot_sz = -9\n"
			L"global $pool_slot_fmt = -9\n"
			L"global $o0_w = -9\n"
			L"global $o0_h = -9\n"
			L"global $o0_fmt = -9\n"
			L"global $od_fmt = -9\n"
			L"[ResourceNamedBuf]\n"
			L"type = Buffer\n"
			L"format = R32_FLOAT\n"
			L"bind_flags = vertex_buffer shader_resource\n"
			L"data = 1.0 2.0 3.0 4.0\n"
			L"[ResourceCopyVb]\n"
			L"type = Buffer\n"
			L"format = R32_FLOAT\n"
			L"[PoolIdA]\n"
			L"pool_size = 2\n"
			L"pool_index_type = ring\n"
			L"pool_lazy_initialization = 0\n"
			L"type = Buffer\n"
			L"format = R32_FLOAT\n"
			L"stride = 4\n"
			L"data = 9.0 8.0\n"
			L"[PoolIdB]\n"
			L"pool_size = 2\n"
			L"pool_index_type = ring\n"
			L"type = Buffer\n"
			L"stride = 4\n"
			L"[ShaderOverrideGfx]\n"
			L"hash = " << psHex << L"\n"
			L"$id_null = @null\n"
			L"$id_res1 = @ResourceNamedBuf\n"
			L"$id_res2 = @ResourceNamedBuf\n"
			L"$id_poolA = @PoolIdA\n"
			L"$id_poolB = @PoolIdB\n"
			L"PoolIdB = ref PoolIdA\n"
			L"$id_poolB_ref = @PoolIdB\n"
			L"PoolIdB = null\n"
			L"$id_poolB_null = @PoolIdB\n"
			L"$id_slot0 = @PoolIdA[0]\n"
			L"$id_slot1 = @PoolIdA[1]\n"
			L"$pool_slot_sz = PoolIdA[0]->Size\n"
			L"$pool_slot_fmt = PoolIdA[0]->Format\n"
			L"$o0_w = o0->Width\n"
			L"$o0_h = o0->Height\n"
			L"$o0_fmt = o0->Format\n"
			L"$od_fmt = oD->Format\n"
			L"$id_vb0 = @vb0\n"
			L"$id_ib = @ib\n"
			L"$id_pst0 = @ps-t0\n"
			L"$id_pscb1 = @ps-cb1\n"
			L"$id_o0 = @o0\n"
			L"$id_od = @oD\n"
			L"$bf_named = ResourceNamedBuf->BindFlags\n"
			L"$bf_vb0 = vb0->BindFlags\n"
			L"$bf_ib = ib->BindFlags\n"
			L"$bf_cb1 = ps-cb1->BindFlags\n"
			L"$bf_o0 = o0->BindFlags\n"
			L"$bf_od = oD->BindFlags\n"
			L"$bf_null = null->BindFlags\n"
			L"ResourceCopyVb = copy vb0\n"
			L"$ss_copy = ResourceCopyVb->SourceStride\n"
			L"$ss_named = ResourceNamedBuf->SourceStride\n"
			L"$ss_vb0 = vb0->SourceStride\n"
			L"$ef_pos = vb0->ElementFormat(POSITION, 0)\n"
			L"$eo_pos = vb0->ElementOffset(POSITION, 0)\n"
			L"$ef_col = vb0->ElementFormat(\"COLOR\", 0)\n"
			L"$eo_col = vb0->ElementOffset(COLOR, 0)\n"
			L"vb0->ElementOffset(COLOR, 0) = 16\n"
			L"$eo_col_after = vb0->ElementOffset(COLOR, 0)\n"
			L"$ef_missing = vb0->ElementFormat(NONEXISTENT, 0)\n"
			L"$vs_cb_mask = vs->cb_mask\n"
			L"$vs_cb_cnt = vs->cb_slot_count\n"
			L"$vs_cb_first = vs->cb_first_slot\n"
			L"$vs_cb_last = vs->cb_last_slot\n"
			L"$vs_cb_t0 = vs->cb_type(0)\n"
			L"$vs_cb_s0 = vs->cb_size(0)\n"
			L"$vs_cb_t1 = vs->cb_type(1)\n"
			L"$vs_cb_s1 = vs->cb_size(1)\n"
			L"$vs_cb_t2 = vs->cb_type(2)\n"
			L"$vs_cb_s2 = vs->cb_size(2)\n"
			L"$vs_cb_oob = vs->cb_type(14)\n"
			L"$ps_srv_mask = ps->srv_mask\n"
			L"$ps_srv_cnt = ps->srv_slot_count\n"
			L"$ps_srv_first = ps->srv_first_slot\n"
			L"$ps_srv_last = ps->srv_last_slot\n"
			L"$ps_t0_type = ps->srv_type(0)\n"
			L"$ps_t0_dim = ps->srv_dimension(0)\n"
			L"$ps_t0_str = ps->srv_stride(0)\n"
			L"$ps_t2_type = ps->srv_type(2)\n"
			L"$ps_t2_dim = ps->srv_dimension(2)\n"
			L"$ps_t2_str = ps->srv_stride(2)\n"
			L"$ps_t5_type = ps->srv_type(5)\n"
			L"$ps_t5_dim = ps->srv_dimension(5)\n"
			L"$ps_t5_str = ps->srv_stride(5)\n"
			L"$ps_t1_type = ps->srv_type(1)\n"
			L"$ps_t1_dim = ps->srv_dimension(1)\n"
			L"$ps_t_oob = ps->srv_type(128)\n"
			L"$hs_unbound = hs->cb_slot_count\n"
			L"$hs_unbound_slot = hs->cb_type(99)\n"
			L"[ShaderOverrideCs]\n"
			L"hash = " << csHex << L"\n"
			L"$cs_cb_cnt = cs->cb_slot_count\n"
			L"$cs_cb_s0 = cs->cb_size(0)\n"
			L"$cs_srv_cnt = cs->srv_slot_count\n"
			L"$cs_srv_first = cs->srv_first_slot\n"
			L"$cs_srv_t1_type = cs->srv_type(1)\n"
			L"$cs_srv_t1_str = cs->srv_stride(1)\n"
			L"$cs_srv_t1_dim = cs->srv_dimension(1)\n"
			L"$cs_vs_unbound = vs->cb_slot_count\n";
		out.close();

		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F9 Part 1 INI");
		DX12ModRefreshRuntimeStateAfterReload();
		runGfxAndCs(cbA.Get());

		std::unordered_map<std::wstring, double> g;
		Vm::CopyGlobals(&g);
		ParityRequire(g[L"$id_null"] == 0.0, "@null returns 0");
		ParityRequire(g[L"$id_res1"] > 0.0 && g[L"$id_res1"] == g[L"$id_res2"], "@ResourceNamedBuf returns stable positive float30 identity");
		ParityRequire(g[L"$id_poola"] > 0.0 && g[L"$id_poolb"] > 0.0 && g[L"$id_poola"] != g[L"$id_poolb"], "@PoolIdA and @PoolIdB are distinct");
		ParityRequire(g[L"$id_poolb_ref"] == g[L"$id_poola"], "@PoolIdB after ref resolves root pool identity");
		ParityRequire(g[L"$id_poolb_null"] == g[L"$id_poolb"], "@PoolIdB after null reverts to own identity");
		ParityRequire(g[L"$id_slot0"] > 0.0 && g[L"$id_slot1"] > 0.0 && g[L"$id_slot0"] != g[L"$id_slot1"], "@PoolIdA[0] and [1] are distinct");
		ParityRequire(g[L"$pool_slot_sz"] == 8.0 && g[L"$pool_slot_fmt"] == static_cast<double>(DXGI_FORMAT_R32_FLOAT),
			"PoolIdA[0]->Size == 8 and ->Format == R32_FLOAT");
		ParityRequire(g[L"$o0_w"] == 4.0 && g[L"$o0_h"] == 4.0 &&
			g[L"$o0_fmt"] == static_cast<double>(DXGI_FORMAT_R8G8B8A8_UNORM) &&
			g[L"$od_fmt"] == static_cast<double>(DXGI_FORMAT_D32_FLOAT),
			"o0->Width/Height/Format and oD->Format return exact output target properties");
		ParityRequire(g[L"$id_vb0"] > 0.0 && g[L"$id_ib"] > 0.0 && g[L"$id_vb0"] != g[L"$id_ib"], "@vb0 and @ib are distinct non-zero");
		ParityRequire(g[L"$id_pst0"] > 0.0 && g[L"$id_pscb1"] > 0.0 && g[L"$id_o0"] > 0.0 && g[L"$id_od"] > 0.0 && g[L"$id_o0"] != g[L"$id_od"],
			"@ps-t0, @ps-cb1, @o0, @oD return non-zero distinct identities");
		ParityRequire(g[L"$bf_named"] == 9.0, "ResourceNamedBuf->BindFlags == VERTEX_BUFFER|SHADER_RESOURCE (9)");
		ParityRequire((static_cast<uint32_t>(g[L"$bf_vb0"]) & 0x1u) != 0, "vb0->BindFlags has VERTEX_BUFFER");
		ParityRequire((static_cast<uint32_t>(g[L"$bf_ib"]) & 0x2u) != 0, "ib->BindFlags has INDEX_BUFFER");
		ParityRequire((static_cast<uint32_t>(g[L"$bf_cb1"]) & 0x4u) != 0, "ps-cb1->BindFlags has CONSTANT_BUFFER");
		ParityRequire((static_cast<uint32_t>(g[L"$bf_o0"]) & 0x20u) != 0, "o0->BindFlags has RENDER_TARGET");
		ParityRequire((static_cast<uint32_t>(g[L"$bf_od"]) & 0x40u) != 0, "oD->BindFlags has DEPTH_STENCIL");
		ParityRequire(g[L"$bf_null"] == 0.0, "null->BindFlags == 0");
		ParityRequire(g[L"$ss_copy"] == 28.0, "ResourceCopyVb->SourceStride preserved vb0 stride 28");
		ParityRequire(g[L"$ss_named"] == 0.0, "ResourceNamedBuf->SourceStride defaults to 0");
		ParityRequire(g[L"$ss_vb0"] == -1.0, "vb0->SourceStride returns -1 for non-custom slot");
		ParityRequire(g[L"$ef_pos"] == static_cast<double>(DXGI_FORMAT_R32G32B32_FLOAT), "vb0->ElementFormat(POSITION, 0)");
		ParityRequire(g[L"$eo_pos"] == 0.0, "vb0->ElementOffset(POSITION, 0) == 0");
		ParityRequire(g[L"$ef_col"] == static_cast<double>(DXGI_FORMAT_R32G32B32A32_FLOAT), "vb0->ElementFormat(COLOR, 0)");
		ParityRequire(g[L"$eo_col"] == 12.0, "vb0->ElementOffset(COLOR, 0) resolved APPEND_ALIGNED to 12");
		ParityRequire(g[L"$eo_col_after"] == 16.0, "vb0->ElementOffset(COLOR, 0) reflected pending override 16");
		ParityRequire(g[L"$ef_missing"] == -1.0, "vb0->ElementFormat(NONEXISTENT, 0) == -1");
		ParityRequire(g[L"$vs_cb_mask"] == 0.0, "vs->cb_mask == 0");
		ParityRequire(g[L"$vs_cb_cnt"] == 2.0 && g[L"$vs_cb_first"] == 0.0 && g[L"$vs_cb_last"] == 2.0, "vs CB slot summary");
		ParityRequire(g[L"$vs_cb_t0"] == 1.0 && g[L"$vs_cb_s0"] == 4.0, "vs cb0 immediate indexed, 4 float4s");
		ParityRequire(g[L"$vs_cb_t1"] == 0.0 && g[L"$vs_cb_s1"] == -1.0, "vs cb1 undeclared");
		ParityRequire(g[L"$vs_cb_t2"] == 2.0 && g[L"$vs_cb_s2"] == 8.0, "vs cb2 dynamic indexed, 8 float4s");
		ParityRequire(g[L"$vs_cb_oob"] == -1.0, "vs cb_type(14) OOB == -1");
		ParityRequire(g[L"$ps_srv_mask"] == 0.0 && g[L"$ps_srv_cnt"] == 3.0 && g[L"$ps_srv_first"] == 0.0 && g[L"$ps_srv_last"] == 5.0,
			"ps SRV slot summary");
		ParityRequire(g[L"$ps_t0_type"] == 1.0 && g[L"$ps_t0_dim"] == 4.0 && g[L"$ps_t0_str"] == 0.0, "ps t0 TYPED TEXTURE2D");
		ParityRequire(g[L"$ps_t2_type"] == 2.0 && g[L"$ps_t2_dim"] == 1.0 && g[L"$ps_t2_str"] == 48.0, "ps t2 STRUCTURED stride 48");
		ParityRequire(g[L"$ps_t5_type"] == 3.0 && g[L"$ps_t5_dim"] == 11.0 && g[L"$ps_t5_str"] == 0.0, "ps t5 RAW BUFFEREX");
		ParityRequire(g[L"$ps_t1_type"] == 0.0 && g[L"$ps_t1_dim"] == -1.0 && g[L"$ps_t_oob"] == -1.0, "ps undeclared/OOB SRV");
		const float hsUnbound = static_cast<float>(g[L"$hs_unbound"]);
		const float hsUnboundSlot = static_cast<float>(g[L"$hs_unbound_slot"]);
		ParityRequire(hsUnbound == 0.0f && std::signbit(hsUnbound), "unbound hs->cb_slot_count is -0.0");
		ParityRequire(hsUnboundSlot == 0.0f && std::signbit(hsUnboundSlot), "unbound hs->cb_type(99) is -0.0 before slot check");
		ParityRequire(g[L"$cs_cb_cnt"] == 1.0 && g[L"$cs_cb_s0"] == 3.0, "cs cb0 size 3 float4s");
		ParityRequire(g[L"$cs_srv_cnt"] == 1.0 && g[L"$cs_srv_first"] == 1.0 &&
			g[L"$cs_srv_t1_type"] == 2.0 && g[L"$cs_srv_t1_str"] == 12.0 && g[L"$cs_srv_t1_dim"] == 1.0, "cs t1 STRUCTURED stride 12");
		const float csVsUnbound = static_cast<float>(g[L"$cs_vs_unbound"]);
		ParityRequire(csVsUnbound == 0.0f && std::signbit(csVsUnbound), "unbound vs in compute dispatch is -0.0");
		ParityRequire(ctx.debugErrorCount == 0, "F9 Part 1 zero D3D12 Debug Layer errors");
	}

	// === Part 2: cache_resource_data policy, track_region_hashes, ->HashRegion, ->SpatialHash + Spatial Pool ===
	{
		const float expectedCbHash = migoto::EncodeFloat30(migoto::HashUnsigned32(crc32c_hw(0, cbAData, 16)));
		const float expectedVbHash = migoto::EncodeFloat30(migoto::HashUnsigned32(crc32c_hw(0, vbData, 16)));
		const float expectedSpatial = migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(10.5f, 20.5f, 30.5f, 1.0f));
		const float namedData[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
		const float expectedNamedHash = migoto::EncodeFloat30(migoto::HashUnsigned32(crc32c_hw(0, namedData, 16)));
		const unsigned char zeroCrc[] = { 0xab, 0x9b, 0xe0, 0x9b };
		ParityRequire(!crc32c_hw(0, zeroCrc, sizeof(zeroCrc)), "F9 zero CRC32C fixture");
		WriteRawBufferFile(dir / L"zero_crc.buf", zeroCrc, sizeof(zeroCrc));

		// 2a. cache_resource_data = constant_buffer (CB allowed, VB blocked) + SpatialHash -> Spatial Pool
		{
			std::wofstream out(root);
			out << L"[Rendering]\n"
				L"cache_resource_data = constant_buffer\n"
				L"[Constants]\n"
				L"global $h_cb = 0\n"
				L"global $h_cb_oob = 0\n"
				L"global $h_vb_blocked = 0\n"
				L"global $h_spat = 0\n"
				L"global $spat_read = 0\n"
				L"global $step = 0\n"
				L"[PoolSpat]\n"
				L"pool_size = 4\n"
				L"pool_index_type = spatial\n"
				L"pool_spatial_radius = 1\n"
				L"pool_variable_default_value = -1\n"
				L"[ShaderOverrideGfx]\n"
				L"hash = " << psHex << L"\n"
				L"$h_cb = ps-cb1->HashRegion(0, 16)\n"
				L"$h_cb_oob = ps-cb1->HashRegion(9999, 16)\n"
				L"$h_vb_blocked = vb0->HashRegion(0, 16)\n"
				L"$h_spat = ps-cb1->SpatialHash(0, 1, 2, 1.0)\n"
				L"if $step == 0\n"
				L"  $PoolSpat[ps-cb1->SpatialHash(0, 1, 2, 1.0)] = 777\n"
				L"else\n"
				L"  $spat_read = $PoolSpat[ps-cb1->SpatialHash(0, 1, 2, 1.0)]\n"
				L"endif\n";
			out.close();

			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F9 Part 2a INI");
			DX12ModRefreshRuntimeStateAfterReload();
			ParityRequire(DX12GetDataCacheBindFlags() == DX12DataCacheBindFlags::ConstantBuffer,
				"cache_resource_data = constant_buffer sets flag 0x4");

			// Step 0: draw with cbA (10.5, 20.5, 30.5)
			runGfxAndCs(cbA.Get());
			std::unordered_map<std::wstring, double> g;
			Vm::CopyGlobals(&g);
			ParityRequire(migoto::FloatToUInt32Bits(static_cast<float>(g[L"$h_cb"])) == migoto::FloatToUInt32Bits(expectedCbHash),
				"ps-cb1->HashRegion(0, 16) matches exact CRC32C float30");
			ParityRequire(g[L"$h_cb_oob"] == -1.0, "ps-cb1->HashRegion OOB returns -1");
			ParityRequire(g[L"$h_vb_blocked"] == -1.0, "vb0->HashRegion blocked when cache_resource_data = constant_buffer");
			ParityRequire(migoto::FloatToUInt32Bits(static_cast<float>(g[L"$h_spat"])) == migoto::FloatToUInt32Bits(expectedSpatial),
				"ps-cb1->SpatialHash(0, 1, 2, 1.0) matches exact packed 12/8/12 spatial hash");

			// Step 1: draw with cbB (11.2, 20.8, 30.2 — Chebyshev distance 1) -> reads 777 from PoolSpat!
			Vm::SetGlobal(L"$step", 1.0);
			runGfxAndCs(cbB.Get());
			Vm::CopyGlobals(&g);
			ParityRequire(g[L"$spat_read"] == 777.0, "SpatialHash fed into spatial pool matched neighbor within radius 1");
		}

		// 2b. cache_resource_data = none + track_region_hashes = 1 forces ALL (0x7)
		{
			std::wofstream out(root);
			out << L"[Rendering]\n"
				L"cache_resource_data = none\n"
				L"track_region_hashes = 1\n"
				L"[Constants]\n"
				L"global $h_vb = 0\n"
				L"global $h_named = 0\n"
				L"global $h_pool = 0\n"
				L"global $h_zero_crc = 0\n"
				L"[ResourceZeroCrc]\n"
				L"type = Buffer\n"
				L"format = R32_UINT\n"
				L"filename = zero_crc.buf\n"
				L"[ResourceNamedBuf]\n"
				L"type = Buffer\n"
				L"format = R32_FLOAT\n"
				L"data = 1.0 2.0 3.0 4.0\n"
				L"[PoolData]\n"
				L"pool_size = 2\n"
				L"pool_index_type = ring\n"
				L"pool_lazy_initialization = 0\n"
				L"type = Buffer\n"
				L"format = R32_FLOAT\n"
				L"data = 1.0 2.0 3.0 4.0\n"
				L"[ShaderOverrideGfx]\n"
				L"hash = " << psHex << L"\n"
				L"$h_vb = vb0->HashRegion(0, 16)\n"
				L"$h_named = ResourceNamedBuf->HashRegion(0, 16)\n"
				L"$h_zero_crc = ResourceZeroCrc->HashRegion(0, 4)\n"
				L"$h_pool = PoolData[0]->HashRegion(0, 16)\n";
			out.close();

			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F9 Part 2b INI");
			DX12ModRefreshRuntimeStateAfterReload();
			ParityRequire(DX12GetDataCacheBindFlags() == DX12DataCacheBindFlags::All,
				"track_region_hashes = 1 overrides cache_resource_data = none to ALL");

			runGfxAndCs(cbA.Get());
			std::unordered_map<std::wstring, double> g;
			Vm::CopyGlobals(&g);
			ParityRequire(migoto::FloatToUInt32Bits(static_cast<float>(g[L"$h_vb"])) == migoto::FloatToUInt32Bits(expectedVbHash),
				"vb0->HashRegion(0, 16) matches exact CRC32C float30");
			ParityRequire(migoto::FloatToUInt32Bits(static_cast<float>(g[L"$h_named"])) == migoto::FloatToUInt32Bits(expectedNamedHash),
				"ResourceNamedBuf->HashRegion(0, 16) matches exact CRC32C float30");
			ParityRequire(g.at(L"$h_zero_crc") == ResourcePropertyResult::UNKNOWN, "HashRegion preserves zero CRC sentinel");
			ParityRequire(migoto::FloatToUInt32Bits(static_cast<float>(g[L"$h_pool"])) == migoto::FloatToUInt32Bits(expectedNamedHash),
				"PoolData[0]->HashRegion(0, 16) matches exact CRC32C float30");
		}

		// Reuse the same names across F10 with different bytes and a previously cleared alias.
		const float replacementData[4] = { 5.0f, 6.0f, 7.0f, 8.0f };
		const float aliasData[2] = { 9.0f, 10.0f };
		std::vector<unsigned char> largeBuffer(65536);
		for (size_t i = 0; i < largeBuffer.size(); ++i)
			largeBuffer[i] = static_cast<unsigned char>(i * 37 + (i >> 8));
		const auto expectedBits = [](const void *data, size_t offset, size_t count) {
			const auto crc = crc32c_hw(0, static_cast<const unsigned char *>(data) + offset, count);
			ParityRequire(crc != 0, "nonzero reference CRC for HashRegion");
			return migoto::FloatToUInt32Bits(migoto::EncodeFloat30(migoto::HashUnsigned32(crc)));
		};
		for (const bool changed : {false, true}) {
			const auto *named = changed ? replacementData : namedData;
			const auto *pooled = changed ? namedData : replacementData;
			largeBuffer[19] = changed ? 31 : 7;
			WriteRawBufferFile(dir / L"region.buf", largeBuffer.data(), largeBuffer.size());
			std::wofstream out(root);
			out << L"[Rendering]\ncache_resource_data = none\n"
				L"[Constants]\nglobal $h_initial = 0\nglobal $h_named_tail = 0\nglobal $h_alias = 0\n"
				L"global $h_pool_tail = 0\nglobal $h_pool_alias = 0\nglobal $h_view = 0\n"
				L"global $h_slice = 0\nglobal $h_zero = 0\nglobal $h_end = 0\nglobal $h_null = 0\n"
				L"global $h_lazy = 0\nglobal $lazy_bytes = 0\nglobal $h_missing = 0\nglobal $missing_frame = -1\n"
				L"global $format_before = 0\nglobal $format_after = 0\nglobal $missing_index = 0\nglobal $h_retained = 0\n"
				L"global $h_short = 0\nglobal $h_direct = 0\nglobal $h_full = 0\n"
				L"[ResourceRegionBytes]\ntype = Buffer\nformat = R32_UINT\nfilename = region.buf\n"
				L"[ResourceNamedBuf]\ntype = Buffer\nformat = R32_FLOAT\ndata = "
				<< (changed ? L"5.0 6.0 7.0 8.0" : L"1.0 2.0 3.0 4.0") << L"\n"
				L"[ResourceHashAlias]\ntype = Buffer\nformat = R32_FLOAT\ndata = 9.0 10.0\n"
				L"[ResourceHashWindow]\n"
				L"[PoolData]\npool_size = 2\npool_index_type = ring\npool_lazy_initialization = 0\n"
				L"type = Buffer\nformat = R32_FLOAT\ndata = "
				<< (changed ? L"1.0 2.0 3.0 4.0" : L"5.0 6.0 7.0 8.0") << L"\n"
				L"[PoolLazy]\npool_size = 3\ntype = Buffer\nformat = R32_FLOAT\ndata = "
				<< (changed ? L"1.0 2.0 3.0 4.0" : L"5.0 6.0 7.0 8.0") << L"\n"
				L"[PoolMissing]\npool_size = 2\npool_index_type = fifo\npool_allocate_slot_on_missing = 0\n"
				L"type = Buffer\nformat = R32_FLOAT\ndata = 1.0 2.0 3.0 4.0\n"
				L"[PoolNewTemplate]\npool_size = 2\npool_index_type = fifo\ntype = Buffer\nformat = R32_UINT\n"
				L"[ShaderOverrideGfx]\nhash = " << psHex << L"\n"
				L"$h_short = ResourceRegionBytes->HashRegion(1, 16383)\n"
				L"$h_direct = ResourceRegionBytes->HashRegion(1, 16384)\n"
				L"$h_full = ResourceRegionBytes->HashRegion(0, 65536)\n"
				L"$h_lazy = PoolLazy[0]->HashRegion(1, 99)\n"
				L"$lazy_bytes = PoolLazy[1]->size\n"
				L"$h_missing = PoolMissing[93]->HashRegion(0, 16)\n"
				L"$format_before = PoolMissing[93]->format\n"
				L"$missing_index = PoolMissing[93]->Index\n"
				L"PoolMissing = copy_desc PoolNewTemplate\n"
				L"$format_after = PoolMissing[93]->format\n"
				L"$h_retained = PoolMissing[93]->HashRegion(0, 16)\n"
				L"$missing_frame = PoolMissing[93]->LastFrame\n"
				L"$h_initial = ResourceHashAlias->HashRegion(0, 8)\n"
				L"$h_named_tail = ResourceNamedBuf->HashRegion(1, 99)\n"
				L"$h_pool_tail = PoolData[0]->HashRegion(1, 99)\n"
				L"PoolData[1] = ref ResourceNamedBuf\n"
				L"$h_pool_alias = PoolData[1]->HashRegion(1, 99)\n"
				L"ResourceHashAlias = ref ResourceNamedBuf\n"
				L"$h_alias = ResourceHashAlias->HashRegion(1, 99)\n"
				L"ResourceHashWindow = ref ResourceHashAlias->Region(4, 8)\n"
				L"ResourceHashAlias = null\n"
				L"$h_view = ResourceHashWindow->size == 8 && @ResourceNamedBuf !== 0 && @ResourceHashWindow === @ResourceNamedBuf\n"
				L"$h_slice = ResourceHashWindow->HashRegion(1, 99)\n"
				L"$h_zero = ResourceNamedBuf->HashRegion(0, 0)\n"
				L"$h_end = ResourceHashWindow->HashRegion(8, 1)\n"
				L"$h_null = ResourceHashAlias->HashRegion(0, 8)\n";
			out.close();
			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
				"reload named HashRegion buffers, pool and Region reference");
			DX12ModRefreshRuntimeStateAfterReload();
			runGfxAndCs(cbA.Get());
			std::unordered_map<std::wstring, double> values;
			Vm::CopyGlobals(&values);
			const auto bits = [&](const wchar_t *name) {
				return migoto::FloatToUInt32Bits(static_cast<float>(values.at(name)));
			};
			ParityRequire(bits(L"$h_initial") == expectedBits(aliasData, 0, 8),
				"F10 restores the alias's declared bytes after null");
			ParityRequire(bits(L"$h_short") == expectedBits(largeBuffer.data(), 1, 16383) &&
				bits(L"$h_direct") == expectedBits(largeBuffer.data(), 1, 16384) &&
				bits(L"$h_full") == expectedBits(largeBuffer.data(), 0, largeBuffer.size()),
				"unaligned and full resident HashRegion reads use current file bytes after reload");
			const auto tail = expectedBits(named, 1, 15);
			ParityRequire(bits(L"$h_named_tail") == tail && bits(L"$h_alias") == tail &&
				bits(L"$h_pool_alias") == tail && bits(L"$h_pool_tail") == expectedBits(pooled, 1, 15),
				"HashRegion clips unaligned named, aliased and pooled reads to the current buffer");
			ParityRequire(values.at(L"$h_view") == 1 && bits(L"$h_slice") == expectedBits(named, 5, 7),
				"Region keeps the original allocation and hashes only parent bytes 5 through 11 after alias clear");
			ParityRequire(values.at(L"$h_zero") == -1 && values.at(L"$h_end") == -1 && values.at(L"$h_null") == -2,
				"HashRegion distinguishes empty or out-of-window queries from an unbound alias");
			ParityRequire(bits(L"$h_lazy") == expectedBits(pooled, 1, 15) && values.at(L"$lazy_bytes") == 16,
				"first reads of different lazy pool slots resolve hash and byte size from the current template");
			ParityRequire(bits(L"$h_missing") == migoto::FloatToUInt32Bits(expectedNamedHash) &&
				values.at(L"$missing_index") == -1 && values.at(L"$missing_frame") == 0,
				"missing FIFO reads hash the default template without marking a slot active");
			ParityRequire(values.at(L"$format_before") == static_cast<double>(DXGI_FORMAT_R32_FLOAT) &&
				values.at(L"$format_after") == static_cast<double>(DXGI_FORMAT_R32_UINT) &&
				bits(L"$h_retained") == bits(L"$h_missing"), "copy_desc updates the declaration and retains instantiated data");
			AcquireSRWLockShared(&gModLock);
			const auto missing = gFileTexturePools.find(L"poolmissing");
			const bool untouched = !gModResources.contains(L"\x1fpoollazy[2]") && missing != gFileTexturePools.end() &&
				missing->second->fifo && !missing->second->fifo->Find(93.0f);
			ReleaseSRWLockShared(&gModLock);
			ParityRequire(untouched, "lazy reads leave other slots and the FIFO index unallocated");
			ParityRequire(ctx.debugErrorCount == 0, "HashRegion queries produced zero debug layer errors");
		}

		// 2c. Invalid cache_resource_data flag does NOT retain old policy
		{
			std::wofstream out(root);
			out << L"[Rendering]\n"
				L"cache_resource_data = bogus_flag\n"
				L"[Constants]\n"
				L"global $h_cb_off = 0\n"
				L"[ShaderOverrideGfx]\n"
				L"hash = " << psHex << L"\n"
				L"$h_cb_off = ps-cb1->HashRegion(0, 16)\n";
			out.close();
			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F9 Part 2c INI");
			DX12ModRefreshRuntimeStateAfterReload();
			ParityRequire(DX12GetDataCacheBindFlags() == DX12DataCacheBindFlags::None,
				"invalid cache_resource_data resets policy to None");
			runGfxAndCs(cbA.Get());
			std::unordered_map<std::wstring, double> g;
			Vm::CopyGlobals(&g);
			ParityRequire(g[L"$h_cb_off"] == -1.0, "ps-cb1->HashRegion returns -1 when policy is None");
		}
		ParityRequire(ctx.debugErrorCount == 0, "F9 Part 2 zero D3D12 Debug Layer errors");
	}

	// === Part 3: Expanded draw_has_override_slots (o0, oD, fuzzy VB buffer match, invalid rejection) ===
	{
		// 3a. o0 fuzzy RT match -> draw_has_override == 1
		{
			std::wofstream out(root);
			out << L"[Rendering]\n"
				L"draw_has_override_slots = o0\n"
				L"[Constants]\n"
				L"global $has_ov = -1\n"
				L"[TextureOverrideRt4x4]\n"
				L"match_type = Texture2D\n"
				L"match_width = 4\n"
				L"match_height = 4\n"
				L"match_format = R8G8B8A8_UNORM\n"
				L"filter_index = 2\n"
				L"[ShaderOverrideGfx]\n"
				L"hash = " << psHex << L"\n"
				L"$has_ov = draw_has_override\n";
			out.close();
			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F9 Part 3a INI");
			DX12ModRefreshRuntimeStateAfterReload();
			runGfxAndCs(cbA.Get());
			std::unordered_map<std::wstring, double> g;
			Vm::CopyGlobals(&g);
			ParityRequire(g[L"$has_ov"] == 1.0, "draw_has_override_slots = o0 detects matching RT TextureOverride");
		}

		// 3b. oD with only RT TextureOverride (mismatch) -> draw_has_override == 0
		{
			std::wofstream out(root);
			out << L"[Rendering]\n"
				L"draw_has_override_slots = oD\n"
				L"[Constants]\n"
				L"global $has_ov = -1\n"
				L"[TextureOverrideRt4x4]\n"
				L"match_type = Texture2D\n"
				L"match_width = 4\n"
				L"match_height = 4\n"
				L"match_format = R8G8B8A8_UNORM\n"
				L"filter_index = 2\n"
				L"[ShaderOverrideGfx]\n"
				L"hash = " << psHex << L"\n"
				L"$has_ov = draw_has_override\n";
			out.close();
			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F9 Part 3b INI");
			DX12ModRefreshRuntimeStateAfterReload();
			runGfxAndCs(cbA.Get());
			std::unordered_map<std::wstring, double> g;
			Vm::CopyGlobals(&g);
			ParityRequire(g[L"$has_ov"] == 0.0, "draw_has_override_slots = oD returns 0 when only RT override exists");
		}

		// 3c. vb0 fuzzy buffer byte-width match -> draw_has_override == 1
		{
			std::wofstream out(root);
			out << L"[Rendering]\n"
				L"draw_has_override_slots = vb0\n"
				L"[Constants]\n"
				L"global $has_ov = -1\n"
				L"[TextureOverrideFuzzyVb]\n"
				L"match_type = Buffer\n"
				L"match_byte_width = 256\n"
				L"match_usage = Dynamic\n"
				L"filter_index = 3\n"
				L"[ShaderOverrideGfx]\n"
				L"hash = " << psHex << L"\n"
				L"$has_ov = draw_has_override\n";
			out.close();
			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F9 Part 3c INI");
			DX12ModRefreshRuntimeStateAfterReload();
			runGfxAndCs(cbA.Get());
			std::unordered_map<std::wstring, double> g;
			Vm::CopyGlobals(&g);
			ParityRequire(g[L"$has_ov"] == 1.0, "draw_has_override_slots = vb0 detects fuzzy buffer TextureOverride");
		}
		ParityRequire(ctx.debugErrorCount == 0, "F9 Part 3 zero D3D12 Debug Layer errors");
	}

	Vm::frameTiming.store(savedTiming, std::memory_order_release);
	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F9 test");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F9 @ identity, getters, shader reflection, cache_resource_data, HashRegion/SpatialHash & draw_has_override");
}

void UploadTexture2DMip(ParityGpuContext &ctx, ID3D12Resource *dstTex, UINT mipLevel,
	UINT width, UINT height, const uint8_t *rgbaPixels, D3D12_RESOURCE_STATES beforeState,
	D3D12_RESOURCE_STATES afterState)
{
	const UINT rowPitch = ((width * 4u) + (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u)) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
	const UINT64 uploadSize = static_cast<UINT64>(rowPitch) * height;
	D3D12_HEAP_PROPERTIES upHeap{ D3D12_HEAP_TYPE_UPLOAD };
	upHeap.CreationNodeMask = upHeap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC upDesc{};
	upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	upDesc.Width = uploadSize;
	upDesc.Height = 1;
	upDesc.DepthOrArraySize = 1;
	upDesc.MipLevels = 1;
	upDesc.SampleDesc.Count = 1;
	upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> upload;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)), "create F10 texture upload buffer");
	void *mapped = nullptr;
	ParityCheckHr(upload->Map(0, nullptr, &mapped), "map F10 texture upload buffer");
	for (UINT y = 0; y < height; ++y)
		std::memcpy(static_cast<uint8_t *>(mapped) + size_t(y) * rowPitch, rgbaPixels + size_t(y) * width * 4u, size_t(width) * 4u);
	upload->Unmap(0, nullptr);

	ctx.Reset();
	if (beforeState != D3D12_RESOURCE_STATE_COPY_DEST) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = dstTex;
		b.Transition.Subresource = mipLevel;
		b.Transition.StateBefore = beforeState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
		ctx.list->ResourceBarrier(1, &b);
	}
	D3D12_TEXTURE_COPY_LOCATION dstLoc{};
	dstLoc.pResource = dstTex;
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dstLoc.SubresourceIndex = mipLevel;
	D3D12_TEXTURE_COPY_LOCATION srcLoc{};
	srcLoc.pResource = upload.Get();
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	srcLoc.PlacedFootprint.Offset = 0;
	srcLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srcLoc.PlacedFootprint.Footprint.Width = width;
	srcLoc.PlacedFootprint.Footprint.Height = height;
	srcLoc.PlacedFootprint.Footprint.Depth = 1;
	srcLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;
	ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
	if (afterState != D3D12_RESOURCE_STATE_COPY_DEST) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = dstTex;
		b.Transition.Subresource = mipLevel;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		b.Transition.StateAfter = afterState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.SubmitAndWait();
}

void TestDHashFiltersAndTextureSnapshots(ID3D12Device *rawDevice)
{
	using Vm = MigotoCommandVmUtils;
	ParityGpuContext ctx(rawDevice);
	const auto dir = CreateParityTempDir(L"f10-dhash-filters-");
	const auto root = dir / L"d3dx.ini";

	WriteSolidRgba8Dds(dir / L"rep_red.dds", 255, 0, 0, 255);
	WriteSolidRgba8Dds(dir / L"rep_green.dds", 0, 255, 0, 255);
	WriteSolidRgba8Dds(dir / L"rep_cyan.dds", 0, 255, 255, 255);
	WriteSolidRgba8Dds(dir / L"rep_yellow.dds", 255, 255, 0, 255);

	// Prepare horizontal-descending gradient pixels (16x16): left=255 -> right=0 => all 64 dHash bits = 1 (0xFFFFFFFFFFFFFFFF)
	std::vector<uint8_t> grad16(16 * 16 * 4);
	for (UINT y = 0; y < 16; ++y) {
		for (UINT x = 0; x < 16; ++x) {
			const uint8_t v = static_cast<uint8_t>(255u - (x * 16u));
			const size_t idx = (size_t(y) * 16 + x) * 4;
			grad16[idx + 0] = v;
			grad16[idx + 1] = v;
			grad16[idx + 2] = v;
			grad16[idx + 3] = 255;
		}
	}
	std::vector<uint8_t> solidRed8(8 * 8 * 4);
	for (size_t i = 0; i < 64; ++i) {
		solidRed8[i * 4 + 0] = 255; solidRed8[i * 4 + 1] = 0; solidRed8[i * 4 + 2] = 0; solidRed8[i * 4 + 3] = 255;
	}
	std::vector<uint8_t> solidGreen16(16 * 16 * 4);
	for (size_t i = 0; i < 256; ++i) {
		solidGreen16[i * 4 + 0] = 0; solidGreen16[i * 4 + 1] = 255; solidGreen16[i * 4 + 2] = 0; solidGreen16[i * 4 + 3] = 255;
	}
	std::vector<uint8_t> solidBlue16(16 * 16 * 4);
	for (size_t i = 0; i < 256; ++i) {
		solidBlue16[i * 4 + 0] = 0; solidBlue16[i * 4 + 1] = 0; solidBlue16[i * 4 + 2] = 255; solidBlue16[i * 4 + 3] = 255;
	}

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;

	D3D12_RESOURCE_DESC texDesc{};
	texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texDesc.Width = 16;
	texDesc.Height = 16;
	texDesc.DepthOrArraySize = 1;
	texDesc.MipLevels = 2;
	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texDesc.SampleDesc.Count = 1;
	texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	ComPtr<ID3D12Resource> texGradDown;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texGradDown)), "create F10 texGradDown");
	UploadTexture2DMip(ctx, texGradDown.Get(), 0, 16, 16, grad16.data(),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	UploadTexture2DMip(ctx, texGradDown.Get(), 1, 8, 8, solidRed8.data(),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

	texDesc.MipLevels = 1;
	ComPtr<ID3D12Resource> texSolidGreen;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texSolidGreen)), "create F10 texSolidGreen");
	UploadTexture2DMip(ctx, texSolidGreen.Get(), 0, 16, 16, solidGreen16.data(),
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

	// --- Part 1: Direct GPU dHash verification (gradient, thermometer fallback, dhash_mip_size, rehash) ---
	{
		DX12DHashClearCache();
		DX12DHashSetActive(true);
		uint64_t hGradMip0 = 0;
		ParityRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texGradDown.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &hGradMip0), "compute mip0 dHash");
		ParityRequire(hGradMip0 == 0xFFFFFFFFFFFFFFFFULL, "horizontal descending gradient produces exact 0xFFFFFFFFFFFFFFFF dHash");

		// preferMipSize = 8 selects mip 1 (8x8 solid red -> thermometer r=0xFFFF, g=0, b=0, a=0xFFFF -> 0xFFFF00000000FFFF)
		uint64_t hGradMip1 = 0;
		ParityRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texGradDown.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 8, false, &hGradMip1), "compute mip1 dHash");
		ParityRequire(hGradMip1 == 0xFFFF00000000FFFFULL, "dhash_mip_size=8 selects 8x8 solid-red mip1 thermometer hash");

		uint64_t hGreen = 0;
		ParityRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texSolidGreen.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 256, false, &hGreen), "compute solid green dHash");
		ParityRequire(hGreen == 0x0000FFFF0000FFFFULL, "solid green thermometer hash is 0x0000FFFF0000FFFF");

		// Update mip 0 of texGradDown to solid blue (0x00000000FFFFFFFF) and test cache vs allowRehash
		uint64_t hCached = 0;
		ParityRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texGradDown.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &hCached), "re-cache mip0");
		ParityRequire(hCached == 0xFFFFFFFFFFFFFFFFULL, "re-cached mip0 matches gradient");

		UploadTexture2DMip(ctx, texGradDown.Get(), 0, 16, 16, solidBlue16.data(),
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

		uint64_t hNoRehash = 0;
		ParityRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texGradDown.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &hNoRehash), "cached dHash when allowRehash=false");
		ParityRequire(hNoRehash == 0xFFFFFFFFFFFFFFFFULL, "allowRehash=false keeps cached dHash after CopyTextureRegion");

		uint64_t hRehashed = 0;
		ParityRequire(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texGradDown.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, true, &hRehashed), "rehashed dHash when allowRehash=true");
		ParityRequire(hRehashed == 0x00000000FFFFFFFFULL, "allowRehash=true recomputes blue thermometer hash 0x00000000FFFFFFFF");

		// Restore texGradDown mip 0 to horizontal gradient for Parts 2 & 3
		UploadTexture2DMip(ctx, texGradDown.Get(), 0, 16, 16, grad16.data(),
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		DX12DHashClearCache();
		ParityRequire(ctx.debugErrorCount == 0, "F10 Part 1 zero D3D12 Debug Layer errors");
	}

	// Build a 2-RT graphics pipeline that reads t0 -> SV_Target0 and t1 -> SV_Target1
	D3D12_RESOURCE_DESC rtDesc{};
	rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rtDesc.Width = 4;
	rtDesc.Height = 4;
	rtDesc.DepthOrArraySize = 1;
	rtDesc.MipLevels = 1;
	rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtDesc.SampleDesc.Count = 1;
	rtDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> rt0, rt1;
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt0)), "create F10 rt0");
	ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt1)), "create F10 rt1");
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create F10 RTV heap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rt0H = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rt1H{ rt0H.ptr + SIZE_T(rtvInc) };
	ctx.wrappedDevice->CreateRenderTargetView(rt0.Get(), nullptr, rt0H);
	ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rt1H);

	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create F10 SRV heap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu1{ srvCpu0.ptr + SIZE_T(srvInc) };
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 2;
	ctx.wrappedDevice->CreateShaderResourceView(texGradDown.Get(), &srvDesc, srvCpu0);
	srvDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(texSolidGreen.Get(), &srvDesc, srvCpu1);

	D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rootParam{};
	rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParam.DescriptorTable = { 1, &srvRange };
	rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &rootParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> rsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize F10 RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)),
		"create F10 RS");

	const char *vsSrc =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
		"  return float4(p, 0.0, 1.0);\n"
		"}\n";
	const char *psDualSrc =
		"Texture2D<float4> t0 : register(t0);\n"
		"Texture2D<float4> t1 : register(t1);\n"
		"struct PsOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
		"PsOut main() {\n"
		"  PsOut o;\n"
		"  o.c0 = t0.Load(int3(0, 0, 0));\n"
		"  o.c1 = t1.Load(int3(0, 0, 0));\n"
		"  return o;\n"
		"}\n";
	const auto vsBlob = CompileHlsl(vsSrc, "main", "vs_5_0");
	const auto psDualBlob = CompileHlsl(psDualSrc, "main", "ps_5_0");
	const uint64_t psDualHash = DX12ModHashShaderBytecode(psDualBlob->GetBufferPointer(), psDualBlob->GetBufferSize());
	const std::string psHex = HexHash16(psDualHash);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = gfxRs.Get();
	psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	psoDesc.PS = { psDualBlob->GetBufferPointer(), psDualBlob->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 2;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoDual;
	ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoDual)), "create F10 dual RT PSO");

	auto runDualDraw = [&]() {
		const D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
		const D3D12_RECT sc{ 0, 0, 4, 4 };
		const float black[4] = { 0, 0, 0, 1 };
		const D3D12_CPU_DESCRIPTOR_HANDLE rts[2] = { rt0H, rt1H };
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rt0H, black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rt1H, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(2, rts, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetPipelineState(psoDual.Get());
		ID3D12DescriptorHeap *heaps[1] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
	};

	// --- Part 2: [Filter*] parsing, proxy chaining/cycle rejection, @Filter, ->Format/Confidence, ->HammingDistance ---
	{
		std::ofstream(root) <<
			"[Rendering]\n"
			"dhash_mip_size = 0\n"
			"dhash_allow_rehash = 0\n"
			"[FilterEmpty]\n"
			"[FilterGrad]\n"
			"match_dhash = FFFFFFFFFFFFFFFF\n"
			"match_format = R8G8B8A8_UNORM\n"
			"match_confidence = 0.9\n"
			"[FilterNearGrad]\n"
			"original_dhash = FFFFFFFFFFFFFFF0\n"
			"original_format = R8G8B8A8_UNORM\n"
			"match_confidence = 0.85\n"
			"[FilterNoHash]\n"
			"match_format = R8G8B8A8_UNORM\n"
			"[FilterProxyA]\n"
			"[FilterProxyB]\n"
			"[ResourceRefGrad]\n"
			"filename = rep_red.dds\n"
			"match_dhash = FFFFFFFFFFFFFFFE\n"
			"match_confidence = 0.95\n"
			"[PoolRefTex]\n"
			"type = Texture2D\n"
			"pool_size = 2\n"
			"filename = rep_green.dds\n"
			"match_dhash = 0000FFFF0000FFFF\n"
			"[Constants]\n"
			"global $id_empty = 99\n"
			"global $id_grad = 0\n"
			"global $fmt_grad = -1\n"
			"global $conf_grad = 0\n"
			"global $conf_empty = 0\n"
			"global $id_pa_after_ref = 0\n"
			"global $id_pb_chained = 0\n"
			"global $id_grad_after_cycle = 0\n"
			"global $id_pa_after_null = 99\n"
			"global $d_t0_grad = -9\n"
			"global $d_t0_near = -9\n"
			"global $d_t0_nohash = -9\n"
			"global $d_t0_res = -9\n"
			"global $d_t1_pool = -9\n"
			"global $d_null = -9\n"
			"global $d_unbound = -9\n"
			"global $d_res_filter = -9\n"
			"global $d_pool_filter = -9\n"
			"$id_empty = @FilterEmpty\n"
			"$id_grad = @FilterGrad\n"
			"$fmt_grad = FilterGrad->Format\n"
			"$conf_grad = FilterGrad->Confidence\n"
			"$conf_empty = FilterEmpty->Confidence\n"
			"FilterProxyA = ref FilterGrad\n"
			"$id_pa_after_ref = @FilterProxyA\n"
			"FilterProxyB = ref FilterProxyA\n"
			"$id_pb_chained = @FilterProxyB\n"
			"FilterGrad = ref FilterProxyB\n"
			"$id_grad_after_cycle = @FilterGrad\n"
			"FilterProxyA = null\n"
			"$id_pa_after_null = @FilterProxyA\n"
			"[ShaderOverrideInspect]\n"
			"hash = " << psHex << "\n"
			"$d_t0_grad = ps-t0->HammingDistance(FilterGrad)\n"
			"$d_t0_near = ps-t0->HammingDistance(FilterNearGrad)\n"
			"$d_t0_nohash = ps-t0->HammingDistance(FilterNoHash)\n"
			"$d_t0_res = ps-t0->HammingDistance(ResourceRefGrad)\n"
			"$d_t1_pool = ps-t1->HammingDistance(PoolRefTex[0])\n"
			"$d_null = null->HammingDistance(FilterGrad)\n"
			"$d_unbound = ps-t5->HammingDistance(FilterGrad)\n"
			"$d_res_filter = ResourceRefGrad->HammingDistance(FilterGrad)\n"
			"$d_pool_filter = PoolRefTex[0]->HammingDistance(FilterGrad)\n";

		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F10 Part 2 INI");
		DX12ModRefreshRuntimeStateAfterReload();
		runDualDraw();

		std::unordered_map<std::wstring, double> g;
		Vm::CopyGlobals(&g);
		ParityRequire(g[L"$id_empty"] == 0.0, "@FilterEmpty == 0");
		ParityRequire(g[L"$id_grad"] != 0.0, "@FilterGrad != 0");
		ParityRequire(g[L"$fmt_grad"] == 28.0, "FilterGrad->Format == R8G8B8A8_UNORM (28)");
		ParityRequire(std::abs(g[L"$conf_grad"] - 0.9) < 0.001, "FilterGrad->Confidence == 0.9");
		ParityRequire(std::abs(g[L"$conf_empty"] - 0.75) < 0.001, "FilterEmpty->Confidence defaults to 0.75");
		ParityRequire(g[L"$id_pa_after_ref"] == g[L"$id_grad"], "FilterProxyA = ref FilterGrad shares identity");
		ParityRequire(g[L"$id_pb_chained"] == g[L"$id_grad"], "FilterProxyB = ref FilterProxyA flattens chain");
		ParityRequire(g[L"$id_grad_after_cycle"] == g[L"$id_grad"], "FilterGrad = ref FilterProxyB cycle rejected");
		ParityRequire(g[L"$id_pa_after_null"] == 0.0, "FilterProxyA = null resets identity to 0");
		ParityRequire(g[L"$d_t0_grad"] == 0.0, "ps-t0->HammingDistance(FilterGrad) == 0");
		ParityRequire(g[L"$d_t0_near"] == 4.0, "ps-t0->HammingDistance(FilterNearGrad) == 4");
		ParityRequire(g[L"$d_t0_nohash"] == -1.0, "ps-t0->HammingDistance(FilterNoHash) == -1");
		ParityRequire(g[L"$d_t0_res"] == 1.0, "ps-t0->HammingDistance(ResourceRefGrad) == 1");
		ParityRequire(g[L"$d_t1_pool"] == 0.0, "ps-t1->HammingDistance(PoolRefTex[0]) == 0");
		ParityRequire(g[L"$d_null"] == -2.0, "null->HammingDistance(FilterGrad) == -2");
		ParityRequire(g[L"$d_unbound"] == -2.0, "ps-t5->HammingDistance(FilterGrad) == -2");
		ParityRequire(g[L"$d_res_filter"] == 32.0, "ResourceRefGrad (solid red) vs 0xFFFF.. == 32");
		ParityRequire(g[L"$d_pool_filter"] == 32.0, "PoolRefTex[0] (solid green) vs 0xFFFF.. == 32");
		ParityRequire(ctx.debugErrorCount == 0, "F10 Part 2 zero D3D12 Debug Layer errors");
	}

	// --- Part 3a: Format gating, confidence cutoff, multi-candidate Hamming competition + pixel readback ---
	{
		std::ofstream(root) <<
			"[Rendering]\n"
			"dhash_mip_size = 0\n"
			"[FilterWrongFmt]\n"
			"match_dhash = FFFFFFFFFFFFFFFF\n"
			"match_format = R16G16B16A16_FLOAT\n"
			"match_confidence = 0.9\n"
			"[FilterTooStrict]\n"
			"match_dhash = FFFFFFFFFFFFFFF0\n"
			"match_format = R8G8B8A8_UNORM\n"
			"match_confidence = 0.98\n"
			"[FilterNearGrad]\n"
			"match_dhash = FFFFFFFFFFFFFFF0\n"
			"match_format = R8G8B8A8_UNORM\n"
			"match_confidence = 0.85\n"
			"[ResourceRefGrad]\n"
			"filename = rep_red.dds\n"
			"match_dhash = FFFFFFFFFFFFFFFE\n"
			"match_confidence = 0.95\n"
			"[PoolRefTex]\n"
			"type = Texture2D\n"
			"pool_size = 2\n"
			"filename = rep_green.dds\n"
			"match_dhash = 0000FFFF0000FFFF\n"
			"[ResourceRed]\n"
			"filename = rep_red.dds\n"
			"[ResourceCyan]\n"
			"filename = rep_cyan.dds\n"
			"[ResourceYellow]\n"
			"filename = rep_yellow.dds\n"
			"[ShaderOverrideCompete]\n"
			"hash = " << psHex << "\n"
			"ps-t[FilterWrongFmt] = ResourceCyan\n"
			"ps-t[FilterTooStrict] = ResourceCyan\n"
			"ps-t[FilterNearGrad] = ResourceYellow\n"
			"ps->MatchTextures(ResourceRefGrad) = ResourceRed\n"
			"ps-t[FilterNearGrad] = ResourceCyan\n"
			"ps->MatchTextures(PoolRefTex[0]) = ResourceCyan\n";

		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F10 Part 3a INI");
		DX12ModRefreshRuntimeStateAfterReload();
		runDualDraw();

		const auto px0 = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 0);
		const auto px1 = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 0);
		ParityRequire(px0[0] == 255 && px0[1] == 0 && px0[2] == 0 && px0[3] == 255,
			"Part 3a rt0 pixel is RED (closer MatchTextures dist=1 beats dist=4 and resists later worse match)");
		ParityRequire(px1[0] == 0 && px1[1] == 255 && px1[2] == 255 && px1[3] == 255,
			"Part 3a rt1 pixel is CYAN (MatchTextures(PoolRefTex[0]) replaced t1)");
		ParityRequire(ctx.debugErrorCount == 0, "F10 Part 3a zero D3D12 Debug Layer errors");
	}

	// --- Part 3b: SnapshotInitialTextures idempotency + RestoreInitialTextures in pre ---
	{
		std::ofstream(root) <<
			"[Rendering]\n"
			"dhash_mip_size = 0\n"
			"[Constants]\n"
			"global $d_matched = -9\n"
			"global $d_restored = -9\n"
			"[FilterGrad]\n"
			"match_dhash = FFFFFFFFFFFFFFFF\n"
			"match_format = R8G8B8A8_UNORM\n"
			"[ResourceRed]\n"
			"filename = rep_red.dds\n"
			"[ShaderOverrideSnapRestore]\n"
			"hash = " << psHex << "\n"
			"run = SnapshotInitialTextures\n"
			"ps-t[FilterGrad] = ResourceRed\n"
			"$d_matched = ps-t0->HammingDistance(FilterGrad)\n"
			"run = SnapshotInitialTextures\n"
			"run = RestoreInitialTextures\n"
			"$d_restored = ps-t0->HammingDistance(FilterGrad)\n";

		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F10 Part 3b INI");
		DX12ModRefreshRuntimeStateAfterReload();
		runDualDraw();

		std::unordered_map<std::wstring, double> g;
		Vm::CopyGlobals(&g);
		ParityRequire(g[L"$d_matched"] == 32.0, "Part 3b after match ps-t0 sees RED (dist 32)");
		ParityRequire(g[L"$d_restored"] == 0.0, "Part 3b after idempotent 2nd snapshot + RestoreInitialTextures ps-t0 sees original gradient (dist 0)");
		const auto px0 = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 0);
		ParityRequire(px0[0] == 255 && px0[1] == 255 && px0[2] == 255 && px0[3] == 255,
			"Part 3b rt0 rendered original texGradDown pixel (255,255,255,255) after pre RestoreInitialTextures");
		ParityRequire(ctx.debugErrorCount == 0, "F10 Part 3b zero D3D12 Debug Layer errors");
	}

	// --- Part 3c: Bare run = RestoreOriginalTextures defaults to post phase ---
	{
		std::ofstream(root) <<
			"[Rendering]\n"
			"dhash_mip_size = 0\n"
			"[Constants]\n"
			"global $d_post_restored = -9\n"
			"[FilterGrad]\n"
			"match_dhash = FFFFFFFFFFFFFFFF\n"
			"match_format = R8G8B8A8_UNORM\n"
			"[ResourceRed]\n"
			"filename = rep_red.dds\n"
			"[ShaderOverridePostRestore]\n"
			"hash = " << psHex << "\n"
			"ps-t[FilterGrad] = ResourceRed\n"
			"run = RestoreOriginalTextures\n"
			"post $d_post_restored = ps-t0->HammingDistance(FilterGrad)\n";

		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load F10 Part 3c INI");
		DX12ModRefreshRuntimeStateAfterReload();
		runDualDraw();

		std::unordered_map<std::wstring, double> g;
		Vm::CopyGlobals(&g);
		const auto px0 = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 0);
		ParityRequire(px0[0] == 255 && px0[1] == 0 && px0[2] == 0 && px0[3] == 255,
			"Part 3c bare run=RestoreOriginalTextures stays in post so draw still samples RED");
		ParityRequire(g[L"$d_post_restored"] == 0.0,
			"Part 3c post phase saw restored original gradient (dist 0)");
		ParityRequire(ctx.debugErrorCount == 0, "F10 Part 3c zero D3D12 Debug Layer errors");
	}

	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F10 test");
	DX12ModRefreshRuntimeStateAfterReload();
	DX12DHashResetDeviceContext();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F10 dHash GPU shader, [Filter*], HammingDistance, MatchTextures & Snapshot/Restore");
}

void TestTextureOverrideCreationAndFuzzyMatching(ID3D12Device *device)
{
	using Vm = MigotoCommandVmUtils;
	ParityGpuContext ctx(device);

	const auto dir = CreateParityTempDir(L"dx12_f11_creation_fuzzy-");
	const auto root = dir / L"d3dx.ini";

	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_HEAP_PROPERTIES uploadHeap{};
	uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_HEAP_PROPERTIES readbackHeap{};
	readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;

	auto makeTex2DDesc = [](UINT64 w, UINT h, DXGI_FORMAT fmt, UINT16 arr, D3D12_RESOURCE_FLAGS flags) {
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d.Width = w;
		d.Height = h;
		d.DepthOrArraySize = arr;
		d.MipLevels = 1;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		d.Flags = flags;
		return d;
	};
	auto makeBufDesc = [](UINT64 bytes, D3D12_RESOURCE_FLAGS flags) {
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		d.Width = bytes;
		d.Height = 1;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.Format = DXGI_FORMAT_UNKNOWN;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		d.Flags = flags;
		return d;
	};

	// --- Part 1: Creation-time Format + ClearValue sync, Width/Height/multipliers, priority & Iteration ---
	{
		std::ofstream(root) <<
			"[TextureOverrideBaseCreate]\n"
			"match_type = Texture2D\n"
			"match_width = 16\n"
			"match_height = 16\n"
			"match_format = R8G8B8A8_UNORM\n"
			"match_bind_flags = +render_target\n"
			"match_priority = 1\n"
			"Format = R16G16B16A16_FLOAT\n"
			"Width = 32\n"
			"Height = 24\n"
			"\n"
			"[TextureOverrideHighPrioMul]\n"
			"match_type = Texture2D\n"
			"match_width = 16\n"
			"match_height = 16\n"
			"match_format = R8G8B8A8_UNORM\n"
			"match_bind_flags = +render_target\n"
			"match_priority = 5\n"
			"width_multiply = 2\n"
			"height_multiply = 2\n"
			"\n"
			"[TextureOverrideIterTex]\n"
			"match_type = Texture2D\n"
			"match_width = 8\n"
			"match_height = 8\n"
			"match_format = R8G8B8A8_UNORM\n"
			"width_multiply = 3\n"
			"height_multiply = 2\n"
			"Iteration = 2, 4\n";

		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F11 Part 1 INI");
		DX12ModRefreshRuntimeStateAfterReload();

		// 1a: Format + Width/Height + priority-ordered width_multiply/height_multiply + ClearValue Format sync
		const auto rtReq = makeTex2DDesc(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		D3D12_CLEAR_VALUE clearVal{};
		clearVal.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		clearVal.Color[3] = 1.0f;
		ComPtr<ID3D12Resource> rtTex;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtReq, D3D12_RESOURCE_STATE_RENDER_TARGET,
			&clearVal, IID_PPV_ARGS(&rtTex)), "create overridden RT with optimized clear value");
		const auto actualRt = rtTex->GetDesc();
		ParityRequire(actualRt.Format == DXGI_FORMAT_R16G16B16A16_FLOAT,
			"creation override changed Format to R16G16B16A16_FLOAT");
		ParityRequire(actualRt.Width == 64 && actualRt.Height == 48,
			"creation override applied Width/Height (prio 1) then width_multiply/height_multiply (prio 5) -> 64x48");

		// 1b: Iteration = 2, 4 paired cleanly across GetResourceAllocationInfo + CreatePlacedResource
		const auto iterReq = makeTex2DDesc(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_NONE);
		const auto unscaledInfo = ctx.wrappedDevice->GetResourceAllocationInfo(0, 1, &iterReq);
		for (int i = 1; i <= 5; ++i) {
			const auto allocInfo = ctx.wrappedDevice->GetResourceAllocationInfo(0, 1, &iterReq);
			D3D12_HEAP_DESC hd{};
			hd.SizeInBytes = allocInfo.SizeInBytes;
			hd.Properties = defaultHeap;
			hd.Alignment = allocInfo.Alignment;
			hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
			ComPtr<ID3D12Heap> heap;
			ParityCheckHr(ctx.wrappedDevice->CreateHeap(&hd, IID_PPV_ARGS(&heap)), "create placed heap for iteration test");
			ComPtr<ID3D12Resource> placed;
			ParityCheckHr(ctx.wrappedDevice->CreatePlacedResource(
				heap.Get(), 0, &iterReq, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&placed)),
				"create placed iteration texture");
			const auto d = placed->GetDesc();
			if (i == 2 || i == 4) {
				ParityRequire(d.Width == 24 && d.Height == 16,
					"Iteration 2 and 4 multiplied 8x8 -> 24x16");
				ParityRequire(allocInfo.SizeInBytes >= unscaledInfo.SizeInBytes,
					"GetResourceAllocationInfo previewed overridden size without consuming Iteration");
			} else {
				ParityRequire(d.Width == 8 && d.Height == 8,
					"Iterations 1, 3, 5 kept original 8x8");
			}
		}
		ctx.DumpDebugMessages();
		ParityRequire(ctx.debugErrorCount == 0, "F11 Part 1 zero D3D12 Debug Layer errors");
	}

	// --- Part 2: Creation-time buffer resize & [Rendering] allow_buffer_resize = 1 vs 0 ---
	{
		const auto writeBufIni = [&](bool allowResize) {
			std::ofstream(root) <<
				"[Rendering]\n"
				"allow_buffer_resize = " << (allowResize ? 1 : 0) << "\n"
				"[TextureOverrideResizeStrideCount]\n"
				"match_type = buffer\n"
				"match_byte_width = 256\n"
				"override_byte_stride = 32\n"
				"override_vertex_count = 32\n"
				"[TextureOverrideResizeByteWidth]\n"
				"match_type = buffer\n"
				"match_byte_width = 512\n"
				"override_byte_width = 2048\n";
			ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
				"load F11 Part 2 INI");
			DX12ModRefreshRuntimeStateAfterReload();
		};

		writeBufIni(true);
		const auto b256 = makeBufDesc(256, D3D12_RESOURCE_FLAG_NONE);
		const auto b512 = makeBufDesc(512, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		ComPtr<ID3D12Resource> c256, c512;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &b256, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c256)),
			"create resized 256->1024 buffer");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &b512, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c512)),
			"create resized 512->2048 buffer");
		ParityRequire(c256->GetDesc().Width == 1024, "override_byte_stride*override_vertex_count resized 256 -> 1024");
		ParityRequire(c512->GetDesc().Width == 2048, "override_byte_width resized 512 -> 2048");

		writeBufIni(false);
		ComPtr<ID3D12Resource> d256, d512;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &b256, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&d256)),
			"create unresized 256 buffer with allow_buffer_resize=0");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &b512, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&d512)),
			"create unresized 512 buffer with allow_buffer_resize=0");
		ParityRequire(d256->GetDesc().Width == 256, "allow_buffer_resize=0 kept 256-byte buffer");
		ParityRequire(d512->GetDesc().Width == 512, "allow_buffer_resize=0 kept 512-byte buffer");
		ctx.DumpDebugMessages();
		ParityRequire(ctx.debugErrorCount == 0, "F11 Part 2 zero D3D12 Debug Layer errors");
	}

	// --- Part 3: deny_cpu_read = 1 on staging (READBACK) & dynamic (UPLOAD) ---
	{
		std::ofstream(root) <<
			"[TextureOverrideDenyStaging]\n"
			"match_usage = staging\n"
			"match_cpu_access_flags = +read\n"
			"match_byte_width = 128\n"
			"deny_cpu_read = 1\n"
			"[TextureOverrideDenyUpload]\n"
			"match_usage = dynamic\n"
			"match_cpu_access_flags = +write\n"
			"match_byte_width = 128\n"
			"deny_cpu_read = 1\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F11 Part 3 INI");
		DX12ModRefreshRuntimeStateAfterReload();

		const auto b128 = makeBufDesc(128, D3D12_RESOURCE_FLAG_NONE);
		const auto b256 = makeBufDesc(256, D3D12_RESOURCE_FLAG_NONE);
		ComPtr<ID3D12Resource> rbDenied, rbAllowed, upDenied;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&readbackHeap, D3D12_HEAP_FLAG_NONE, &b128, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbDenied)),
			"create denied readback buffer");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&readbackHeap, D3D12_HEAP_FLAG_NONE, &b256, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbAllowed)),
			"create control readback buffer");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &b128, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upDenied)),
			"create denied upload buffer");

		void *ptr = reinterpret_cast<void *>(0x1);
		ParityRequire(rbDenied->Map(0, nullptr, &ptr) == E_ACCESSDENIED && ptr == nullptr,
			"deny_cpu_read rejected Map(nullptr) on staging buffer with E_ACCESSDENIED");
		D3D12_RANGE nonEmptyRead{ 0, 16 };
		ptr = reinterpret_cast<void *>(0x1);
		ParityRequire(rbDenied->Map(0, &nonEmptyRead, &ptr) == E_ACCESSDENIED && ptr == nullptr,
			"deny_cpu_read rejected Map(non-empty range) on staging buffer with E_ACCESSDENIED");

		D3D12_RANGE writeOnly{ 0, 0 };
		ptr = nullptr;
		ParityCheckHr(upDenied->Map(0, &writeOnly, &ptr), "deny_cpu_read allows write-only Map({0,0}) on upload buffer");
		ParityRequire(ptr != nullptr, "write-only Map returned valid pointer");
		upDenied->Unmap(0, nullptr);
		ptr = reinterpret_cast<void *>(0x1);
		ParityRequire(upDenied->Map(0, nullptr, &ptr) == E_ACCESSDENIED && ptr == nullptr,
			"deny_cpu_read rejected CPU-read Map(nullptr) on upload buffer");

		ptr = nullptr;
		ParityCheckHr(rbAllowed->Map(0, nullptr, &ptr), "control readback buffer Map succeeded");
		ParityRequire(ptr != nullptr, "control readback buffer returned valid pointer");
		rbAllowed->Unmap(0, nullptr);
		ctx.DumpDebugMessages();
		ParityRequire(ctx.debugErrorCount == 0, "F11 Part 3 zero D3D12 Debug Layer errors");
	}

	// --- Part 4: expand_region_copy = 1 verified by real GPU CopyTextureRegion + pixel readback ---
	{
		std::ofstream(root) <<
			"[TextureOverrideExpandCopy]\n"
			"match_type = Texture2D\n"
			"match_width = 8\n"
			"match_height = 4\n"
			"expand_region_copy = 1\n";
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F11 Part 4 INI");
		DX12ModRefreshRuntimeStateAfterReload();

		const auto desc8x4 = makeTex2DDesc(8, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_NONE);
		const auto desc4x4 = makeTex2DDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_NONE);
		ComPtr<ID3D12Resource> srcTex, dstExpanded, dstControl;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc8x4, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&srcTex)),
			"create expand_region_copy src 8x4");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc8x4, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dstExpanded)),
			"create expand_region_copy dst 8x4");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc4x4, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dstControl)),
			"create expand_region_copy control dst 4x4");

		std::vector<uint8_t> srcPixels(8 * 4 * 4, 0);
		std::vector<uint8_t> zeroPixels8(8 * 4 * 4, 0);
		std::vector<uint8_t> zeroPixels4(4 * 4 * 4, 0);
		for (UINT y = 0; y < 4; ++y) {
			for (UINT x = 0; x < 8; ++x) {
				const size_t idx = (y * 8 + x) * 4;
				srcPixels[idx + 0] = static_cast<uint8_t>(20 + x * 30);
				srcPixels[idx + 1] = static_cast<uint8_t>(40 + y * 50);
				srcPixels[idx + 2] = 77;
				srcPixels[idx + 3] = 255;
				zeroPixels8[idx + 3] = 255;
				if (x < 4)
					zeroPixels4[(y * 4 + x) * 4 + 3] = 255;
			}
		}
		UploadTexture2DMip(ctx, srcTex.Get(), 0, 8, 4, srcPixels.data(),
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		UploadTexture2DMip(ctx, dstExpanded.Get(), 0, 8, 4, zeroPixels8.data(),
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST);
		UploadTexture2DMip(ctx, dstControl.Get(), 0, 4, 4, zeroPixels4.data(),
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST);

		// Record partial horizontal copy [2..4) x [1..3) -> DstX=2, DstY=1 on BOTH destinations
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION srcLoc{};
		srcLoc.pResource = srcTex.Get();
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		srcLoc.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION dstExpLoc{};
		dstExpLoc.pResource = dstExpanded.Get();
		dstExpLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstExpLoc.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION dstCtlLoc{};
		dstCtlLoc.pResource = dstControl.Get();
		dstCtlLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstCtlLoc.SubresourceIndex = 0;
		const D3D12_BOX partialBox{ 2, 1, 0, 4, 3, 1 };
		ctx.list->CopyTextureRegion(&dstExpLoc, 2, 1, 0, &srcLoc, &partialBox);
		ctx.list->CopyTextureRegion(&dstCtlLoc, 2, 1, 0, &srcLoc, &partialBox);
		ctx.SubmitAndWait();

		// Matching 8x4 destination expanded x=[0..8) for rows y=1,2 while keeping rows y=0,3 untouched
		const auto expLeft = ReadTexturePixel(ctx, dstExpanded.Get(), D3D12_RESOURCE_STATE_COPY_DEST, 0, 1);
		const auto expRight = ReadTexturePixel(ctx, dstExpanded.Get(), D3D12_RESOURCE_STATE_COPY_DEST, 7, 2);
		const auto expTop = ReadTexturePixel(ctx, dstExpanded.Get(), D3D12_RESOURCE_STATE_COPY_DEST, 0, 0);
		ParityRequire(expLeft[0] == 20 && expLeft[1] == 90 && expLeft[2] == 77,
			"expand_region_copy copied x=0 on row y=1 despite original box left=2");
		ParityRequire(expRight[0] == 230 && expRight[1] == 140 && expRight[2] == 77,
			"expand_region_copy copied x=7 on row y=2 despite original box right=4");
		ParityRequire(expTop[0] == 0 && expTop[1] == 0 && expTop[2] == 0,
			"expand_region_copy preserved untouched row y=0");

		// Non-matching 4x4 control kept exact partial box [2..4)
		const auto ctlLeft = ReadTexturePixel(ctx, dstControl.Get(), D3D12_RESOURCE_STATE_COPY_DEST, 0, 1);
		const auto ctlInside = ReadTexturePixel(ctx, dstControl.Get(), D3D12_RESOURCE_STATE_COPY_DEST, 2, 1);
		ParityRequire(ctlLeft[0] == 0 && ctlLeft[1] == 0 && ctlLeft[2] == 0,
			"control texture without expand_region_copy left x=0 untouched");
		ParityRequire(ctlInside[0] == 80 && ctlInside[1] == 90 && ctlInside[2] == 77,
			"control texture copied exact requested region x=2,y=1");
		ParityRequire(ctx.debugErrorCount == 0, "F11 Part 4 zero D3D12 Debug Layer errors");
	}

	// --- Part 5: Complete fuzzy matching (immutable, 8-flag bind_flags, misc_flags, stride, real numeric match_uav_bytes) ---
	{
		// Build minimal graphics pipeline with t0..t3 (SRV), u0 (UAV), vb0, o0 (RTV)
		D3D12_DESCRIPTOR_RANGE ranges[2]{};
		ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 };
		ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 4 };
		D3D12_ROOT_PARAMETER rp{};
		rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rp.DescriptorTable = { 2, ranges };
		rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		ComPtr<ID3DBlob> rsBlob, rsErr;
		ParityCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize F11 Part 5 RS");
		ComPtr<ID3D12RootSignature> rs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)),
			"create F11 Part 5 RS");

		const char *vsSrc =
			"float4 main(float3 pos : POSITION) : SV_Position { return float4(pos, 1.0); }\n";
		const char *psSrc =
			"Texture2D<float4> t0 : register(t0);\n"
			"TextureCube<float4> t1 : register(t1);\n"
			"ByteAddressBuffer t2 : register(t2);\n"
			"StructuredBuffer<float4> t3 : register(t3);\n"
			"RWByteAddressBuffer u1 : register(u1);\n"
			"float4 main() : SV_Target0 {\n"
			"  uint v = t2.Load(0) + u1.Load(0);\n"
			"  return t0.Load(int3(0,0,0)) + t3[0] + float4(v, 0, 0, 1);\n"
			"}\n";
		const auto vsBlob = CompileHlsl(vsSrc, "main", "vs_5_0");
		const auto psBlob = CompileHlsl(psSrc, "main", "ps_5_0");
		const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
		const std::string psHex = HexHash16(psHash);

		D3D12_INPUT_ELEMENT_DESC ie{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = rs.Get();
		psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		psoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		psoDesc.InputLayout = { &ie, 1 };
		psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		psoDesc.SampleMask = UINT_MAX;
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.NumRenderTargets = 1;
		psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		psoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "create F11 Part 5 PSO");

		// Resources:
		// - dsDenySrv: 4x4 ALLOW_DEPTH_STENCIL | DENY_SHADER_RESOURCE (matches exact depth_stencil & +depth_stencil -shader_resource)
		// - dsWithSrv: 4x4 ALLOW_DEPTH_STENCIL (has SHADER_RESOURCE too -> does NOT match -shader_resource)
		// - rtColor: 4x4 ALLOW_RENDER_TARGET color target
		// - texImm: 4x4 read-only DEFAULT Texture2D (matches match_usage = immutable)
		// - texCube: 4x4x6 DEFAULT Texture2D viewed as TextureCube (matches match_misc_flags = +texturecube)
		// - bufRaw: 256B buffer viewed with RAW SRV (matches match_misc_flags = +buffer_allow_raw_views)
		// - bufStruct16: 256B buffer viewed as StructuredBuffer stride=16 (matches +buffer_structured & match_stride=16)
		// - bufStruct32: 256B buffer viewed as StructuredBuffer stride=32 (fails match_stride=16)
		// - bufUav512 / bufUav256: UAV buffers with 512B and 256B views (tests real numeric match_uav_bytes)
		// - vbBuf: vertex buffer bound with stride 24 vs stride 16
		const auto dsDenyDesc = makeTex2DDesc(4, 4, DXGI_FORMAT_D32_FLOAT, 1,
			D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
		const auto dsWithDesc = makeTex2DDesc(4, 4, DXGI_FORMAT_R32_TYPELESS, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		const auto rtWithDesc = makeTex2DDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		const auto immDesc = makeTex2DDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_NONE);
		const auto cubeDesc = makeTex2DDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 6, D3D12_RESOURCE_FLAG_NONE);
		const auto b256Desc = makeBufDesc(256, D3D12_RESOURCE_FLAG_NONE);
		const auto b512UavDesc = makeBufDesc(512, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		const auto b256UavDesc = makeBufDesc(256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

		ComPtr<ID3D12Resource> dsDenySrv, dsWithSrv, rtColor, texImm, texCube, bufRaw, bufStruct16, bufStruct32, bufUav512, bufUav256, vbBuf;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &dsDenyDesc,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&dsDenySrv)), "create dsDenySrv");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &dsWithDesc,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&dsWithSrv)), "create dsWithSrv");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtWithDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtColor)), "create rtColor");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &immDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&texImm)), "create texImm");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &cubeDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&texCube)), "create texCube");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &b256Desc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&bufRaw)), "create bufRaw");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &b256Desc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&bufStruct16)), "create bufStruct16");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &b256Desc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&bufStruct32)), "create bufStruct32");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &b512UavDesc,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&bufUav512)), "create bufUav512");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &b256UavDesc,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&bufUav256)), "create bufUav256");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &b256Desc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vbBuf)), "create vbBuf");

		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "create F11 RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtColor.Get(), nullptr, rtvH);

		D3D12_DESCRIPTOR_HEAP_DESC dsvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> dsvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)), "create F11 DSV heap");
		const UINT dsvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
		const D3D12_CPU_DESCRIPTOR_HANDLE dsvDenyH = dsvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE dsvWithH{ dsvDenyH.ptr + SIZE_T(dsvInc) };
		D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
		dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
		dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		ctx.wrappedDevice->CreateDepthStencilView(dsDenySrv.Get(), &dsvDesc, dsvDenyH);
		ctx.wrappedDevice->CreateDepthStencilView(dsWithSrv.Get(), &dsvDesc, dsvWithH);

		// Two 5-descriptor shader-visible tables: Table A (matching set) and Table B (non-matching set)
		D3D12_DESCRIPTOR_HEAP_DESC cbvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 10, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&cbvHd, IID_PPV_ARGS(&srvHeap)), "create F11 SRV/UAV heap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const D3D12_CPU_DESCRIPTOR_HANDLE baseCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_GPU_DESCRIPTOR_HANDLE baseGpu = srvHeap->GetGPUDescriptorHandleForHeapStart();
		auto cpuAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ baseCpu.ptr + SIZE_T(idx) * srvInc }; };
		auto gpuAt = [&](UINT idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{ baseGpu.ptr + UINT64(idx) * srvInc }; };

		D3D12_SHADER_RESOURCE_VIEW_DESC srv2d{};
		srv2d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srv2d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv2d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv2d.Texture2D.MipLevels = 1;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvCube{};
		srvCube.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvCube.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		srvCube.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvCube.TextureCube.MipLevels = 1;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvRaw{};
		srvRaw.Format = DXGI_FORMAT_R32_TYPELESS;
		srvRaw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvRaw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvRaw.Buffer.NumElements = 64;
		srvRaw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvStruct16{};
		srvStruct16.Format = DXGI_FORMAT_UNKNOWN;
		srvStruct16.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srvStruct16.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvStruct16.Buffer.NumElements = 16;
		srvStruct16.Buffer.StructureByteStride = 16;

		D3D12_SHADER_RESOURCE_VIEW_DESC srvStruct32 = srvStruct16;
		srvStruct32.Buffer.NumElements = 8;
		srvStruct32.Buffer.StructureByteStride = 32;

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav512{};
		uav512.Format = DXGI_FORMAT_R32_TYPELESS;
		uav512.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav512.Buffer.NumElements = 128;
		uav512.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav256 = uav512;
		uav256.Buffer.NumElements = 64;

		// Table A (slots 0..4): texImm, texCube, bufRaw, bufStruct16, bufUav512
		ctx.wrappedDevice->CreateShaderResourceView(texImm.Get(), &srv2d, cpuAt(0));
		ctx.wrappedDevice->CreateShaderResourceView(texCube.Get(), &srvCube, cpuAt(1));
		ctx.wrappedDevice->CreateShaderResourceView(bufRaw.Get(), &srvRaw, cpuAt(2));
		ctx.wrappedDevice->CreateShaderResourceView(bufStruct16.Get(), &srvStruct16, cpuAt(3));
		ctx.wrappedDevice->CreateUnorderedAccessView(bufUav512.Get(), nullptr, &uav512, cpuAt(4));

		// Table B (slots 5..9): non-matching for every rule:
		// texWritableSrv (ALLOW_RENDER_TARGET, not immutable, not cube), bufStruct32 (stride 32, not raw, not stride 16), bufUav256 (256B != 512B)
		ComPtr<ID3D12Resource> texWritableSrv;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtWithDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&texWritableSrv)), "create texWritableSrv");
		ctx.wrappedDevice->CreateShaderResourceView(texWritableSrv.Get(), &srv2d, cpuAt(5));
		ctx.wrappedDevice->CreateShaderResourceView(texWritableSrv.Get(), &srv2d, cpuAt(6));
		ctx.wrappedDevice->CreateShaderResourceView(bufStruct32.Get(), &srvStruct32, cpuAt(7));
		ctx.wrappedDevice->CreateShaderResourceView(bufStruct32.Get(), &srvStruct32, cpuAt(8));
		ctx.wrappedDevice->CreateUnorderedAccessView(bufUav256.Get(), nullptr, &uav256, cpuAt(9));

		std::ofstream(root) <<
			"[Constants]\n"
			"global $hit_imm = 0\n"
			"global $hit_ds_only = 0\n"
			"global $hit_cube = 0\n"
			"global $hit_raw = 0\n"
			"global $hit_struct16 = 0\n"
			"global $hit_uav512 = 0\n"
			"global $hit_vb24 = 0\n"
			"\n"
			"[TextureOverrideImmutable]\n"
			"match_usage = immutable\n"
			"match_type = Texture2D\n"
			"match_width = 4\n"
			"match_array = 1\n"
			"$hit_imm = $hit_imm + 1\n"
			"\n"
			"[TextureOverrideDsDenySrv]\n"
			"match_type = Texture2D\n"
			"match_bind_flags = +depth_stencil -shader_resource\n"
			"$hit_ds_only = $hit_ds_only + 1\n"
			"\n"
			"[TextureOverrideCube]\n"
			"match_misc_flags = +texturecube\n"
			"$hit_cube = $hit_cube + 1\n"
			"\n"
			"[TextureOverrideRawBuf]\n"
			"match_type = buffer\n"
			"match_bind_flags = +shader_resource\n"
			"match_misc_flags = +buffer_allow_raw_views\n"
			"$hit_raw = $hit_raw + 1\n"
			"\n"
			"[TextureOverrideStruct16]\n"
			"match_type = buffer\n"
			"match_misc_flags = +buffer_structured\n"
			"match_stride = 16\n"
			"$hit_struct16 = $hit_struct16 + 1\n"
			"\n"
			"[TextureOverrideUav512]\n"
			"match_type = buffer\n"
			"match_uav_bytes = 512\n"
			"$hit_uav512 = $hit_uav512 + 1\n"
			"\n"
			"[TextureOverrideVb24]\n"
			"match_usage = dynamic\n"
			"match_bind_flags = +vertex_buffer\n"
			"match_stride = 24\n"
			"$hit_vb24 = $hit_vb24 + 1\n"
			"\n"
			"[ShaderOverrideCheckAll]\n"
			"hash = " << psHex << "\n"
			"checktextureoverride = ps-t0\n"
			"checktextureoverride = ps-t1\n"
			"checktextureoverride = ps-t2\n"
			"checktextureoverride = ps-t3\n"
			"checktextureoverride = ps-u1\n"
			"checktextureoverride = oD\n"
			"checktextureoverride = vb0\n";

		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load F11 Part 5 INI");
		DX12ModRefreshRuntimeStateAfterReload();

		// Run matching draw (Table A + dsvDenyH + vb stride 24)
		{
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(rs.Get());
			ctx.list->SetPipelineState(pso.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(0));
			D3D12_VERTEX_BUFFER_VIEW vbv{ vbBuf->GetGPUVirtualAddress(), 256, 24 };
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, &dsvDenyH);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
		}
		std::unordered_map<std::wstring, double> g;
		Vm::CopyGlobals(&g);
		ParityRequire(g[L"$hit_imm"] == 1.0, "match_usage=immutable matched read-only DEFAULT texImm");
		ParityRequire(g[L"$hit_ds_only"] == 1.0, "match_bind_flags=+depth_stencil -shader_resource matched dsDenySrv");
		ParityRequire(g[L"$hit_cube"] == 1.0, "match_misc_flags=+texturecube matched TextureCube SRV");
		ParityRequire(g[L"$hit_raw"] == 1.0, "match_misc_flags=+buffer_allow_raw_views matched raw buffer SRV");
		ParityRequire(g[L"$hit_struct16"] == 1.0, "match_misc_flags=+buffer_structured + match_stride=16 matched structured SRV");
		ParityRequire(g[L"$hit_uav512"] == 1.0, "match_uav_bytes=512 matched 512B UAV buffer view");
		ParityRequire(g[L"$hit_vb24"] == 1.0, "match_bind_flags=+vertex_buffer + match_stride=24 matched vb0 stride 24");

		// Run non-matching draw (Table B + dsvWithH + vb stride 16)
		{
			ctx.Reset();
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(rs.Get());
			ctx.list->SetPipelineState(pso.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gpuAt(5));
			D3D12_VERTEX_BUFFER_VIEW vbv{ vbBuf->GetGPUVirtualAddress(), 256, 16 };
			ctx.list->IASetVertexBuffers(0, 1, &vbv);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const D3D12_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
			const D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, &dsvWithH);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
		}
		g.clear();
		Vm::CopyGlobals(&g);
		ParityRequire(g[L"$hit_imm"] == 1.0, "match_usage=immutable did NOT match ALLOW_RENDER_TARGET texture");
		ParityRequire(g[L"$hit_ds_only"] == 1.0, "match_bind_flags=+depth_stencil -shader_resource did NOT match SRV-readable DS");
		ParityRequire(g[L"$hit_cube"] == 1.0, "match_misc_flags=+texturecube did NOT match plain Texture2D");
		ParityRequire(g[L"$hit_raw"] == 1.0, "match_misc_flags=+buffer_allow_raw_views did NOT match structured buffer");
		ParityRequire(g[L"$hit_struct16"] == 1.0, "match_stride=16 did NOT match stride=32 structured buffer");
		ParityRequire(g[L"$hit_uav512"] == 1.0, "match_uav_bytes=512 did NOT match 256B UAV buffer view");
		ParityRequire(g[L"$hit_vb24"] == 1.0, "match_stride=24 did NOT match vb0 stride 16");
		ParityRequire(ctx.debugErrorCount == 0, "F11 Part 5 zero D3D12 Debug Layer errors");
	}

	std::ofstream(root) << "[Constants]\n";
	ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore clean state after F11 test");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F11 TextureOverride creation-time overrides, deny_cpu_read, expand_region_copy & complete fuzzy matching");
}

void TestShaderFixesDxilDecompileAndDecls(ID3D12Device *device)
{
	const auto dir = CreateParityTempDir(L"dx12-f12-shaderfixes-decompile-decls-");
	const auto fixesDir = dir / L"ShaderFixes";
	const auto cacheDir = dir / L"ShaderCache";
	const auto usageDir = dir / L"UsageOut";
	const auto root = dir / L"d3dx.ini";
	std::filesystem::create_directories(fixesDir);
	std::filesystem::create_directories(cacheDir);
	std::filesystem::create_directories(usageDir);

	auto loadIni = [&](const std::string &content, bool *outWarnings = nullptr) {
		std::ofstream(root, std::ios::binary) << content;
		bool warnings = false;
		ParityRequire(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings, nullptr, DX12ModLoadReason::UserReload),
			"load F12 test INI");
		DX12ModRefreshRuntimeStateAfterReload();
		if (outWarnings)
			*outWarnings = warnings;
	};

	auto readFileText = [](const std::filesystem::path &p) {
		std::ifstream in(p, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(in), {});
	};

	ParityGpuContext ctx(device);
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
	D3D12_HEAP_PROPERTIES readbackHeap{ D3D12_HEAP_TYPE_READBACK };

	// Ensure clean FNV default hashing before recording shaders.
	loadIni("[Rendering]\nshader_hash = 3dmigoto\ntexture_hash = 1\n");

	// =========================================================================
	// Part 1: ShaderFixes SM6 DXIL .txt assembly (Graphics PS + Compute CS +
	//         UTF-8 BOM + cache .bin + tamper rebuild + F10 live edit/rollback +
	//         export_fixed)
	// =========================================================================
	{
		std::string diag;
		const auto vsDxil = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
			"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
			"  float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? 3.0 : -1.0);\n"
			"  return float4(p, 0.0, 1.0);\n"
			"}\n",
			(dir / L"sm6_vs.hlsl").wstring(), "vs_6_0", diag);
		ParityRequire(bool(vsDxil), diag.c_str());

		const auto psDxil = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
			"float4 main() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n",
			(dir / L"sm6_ps.hlsl").wstring(), "ps_6_0", diag);
		ParityRequire(bool(psDxil), diag.c_str());

		const auto csDxil = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
			"RWByteAddressBuffer output : register(u0);\n"
			"[RootSignature(\"UAV(u0)\")]\n"
			"[numthreads(1,1,1)] void main() { output.Store(0, 17); }\n",
			(dir / L"sm6_cs.hlsl").wstring(), "cs_6_0", diag);
		ParityRequire(bool(csDxil), diag.c_str());

		const uint64_t psHash = DX12ModHashShaderBytecode(psDxil.data, psDxil.size);
		const uint64_t csHash = DX12ModHashShaderBytecode(csDxil.data, csDxil.size);

		// Create empty graphics RS and embedded compute RS
		D3D12_ROOT_SIGNATURE_DESC emptyRsDesc{};
		ComPtr<ID3DBlob> rsBlob;
		ParityCheckHr(D3D12SerializeRootSignature(&emptyRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr), "serialize empty RS");
		ComPtr<ID3D12RootSignature> gfxRs, csRs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)), "create gfx RS");
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, csDxil.data, csDxil.size, IID_PPV_ARGS(&csRs)), "create SM6 cs RS");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC gpsoDesc{};
		gpsoDesc.pRootSignature = gfxRs.Get();
		gpsoDesc.VS = { vsDxil.data, vsDxil.size };
		gpsoDesc.PS = { psDxil.data, psDxil.size };
		gpsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gpsoDesc.SampleMask = UINT_MAX;
		gpsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gpsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gpsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gpsoDesc.NumRenderTargets = 1;
		gpsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gpsoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> gfxPso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpsoDesc, IID_PPV_ARGS(&gfxPso)), "create SM6 gfx PSO");

		D3D12_COMPUTE_PIPELINE_STATE_DESC cpsoDesc{};
		cpsoDesc.pRootSignature = csRs.Get();
		cpsoDesc.CS = { csDxil.data, csDxil.size };
		ComPtr<ID3D12PipelineState> csPso;
		ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpsoDesc, IID_PPV_ARGS(&csPso)), "create SM6 cs PSO");

		// Create 4x4 RGBA8 RT + readback, and 16-byte UAV + readback
		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 4;
		rtDesc.Height = 4;
		rtDesc.DepthOrArraySize = 1;
		rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rtDesc.SampleDesc.Count = 1;
		rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> rtTex;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)), "create F12 RT");

		D3D12_RESOURCE_DESC uavDesc{};
		uavDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		uavDesc.Width = 256;
		uavDesc.Height = 1;
		uavDesc.DepthOrArraySize = 1;
		uavDesc.MipLevels = 1;
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.SampleDesc.Count = 1;
		uavDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		uavDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> uavBuf;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &uavDesc,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uavBuf)), "create F12 UAV");

		D3D12_RESOURCE_DESC rbBufDesc = uavDesc;
		rbBufDesc.Width = 4096;
		rbBufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		ComPtr<ID3D12Resource> rbBuf;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbBufDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)), "create F12 readback");

		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "create F12 RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvH);

		auto runGfxPixel = [&]() -> std::array<uint8_t, 4> {
			ctx.Reset();
			const float clearCol[4] = { 0, 0, 0, 1 };
			ctx.list->ClearRenderTargetView(rtvH, clearCol, 0, nullptr);
			D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(gfxPso.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);

			D3D12_RESOURCE_BARRIER b1{};
			b1.Transition = { rtTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b1);

			D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
			UINT rows = 0;
			UINT64 rowBytes = 0, totalBytes = 0;
			ctx.wrappedDevice->GetCopyableFootprints(&rtDesc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
			D3D12_TEXTURE_COPY_LOCATION dstLoc{};
			dstLoc.pResource = rbBuf.Get();
			dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			dstLoc.PlacedFootprint = fp;
			D3D12_TEXTURE_COPY_LOCATION srcLoc{};
			srcLoc.pResource = rtTex.Get();
			srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			srcLoc.SubresourceIndex = 0;
			ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

			D3D12_RESOURCE_BARRIER b2{};
			b2.Transition = { rtTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
			ctx.list->ResourceBarrier(1, &b2);
			ctx.SubmitAndWait();

			void *mapped = nullptr;
			D3D12_RANGE r{ 0, 16 };
			ParityCheckHr(rbBuf->Map(0, &r, &mapped), "map F12 RT readback");
			std::array<uint8_t, 4> px{};
			std::memcpy(px.data(), mapped, 4);
			D3D12_RANGE nw{ 0, 0 };
			rbBuf->Unmap(0, &nw);
			return px;
		};

		auto runCsValue = [&]() -> uint32_t {
			ctx.Reset();
			ctx.list->SetComputeRootSignature(csRs.Get());
			ctx.list->SetComputeRootUnorderedAccessView(0, uavBuf->GetGPUVirtualAddress());
			ctx.list->SetPipelineState(csPso.Get());
			ctx.list->Dispatch(1, 1, 1);

			D3D12_RESOURCE_BARRIER b1{};
			b1.Transition = { uavBuf.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b1);
			ctx.list->CopyBufferRegion(rbBuf.Get(), 0, uavBuf.Get(), 0, sizeof(uint32_t));
			D3D12_RESOURCE_BARRIER b2{};
			b2.Transition = { uavBuf.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
			ctx.list->ResourceBarrier(1, &b2);
			ctx.SubmitAndWait();

			void *mapped = nullptr;
			D3D12_RANGE r{ 0, sizeof(uint32_t) };
			ParityCheckHr(rbBuf->Map(0, &r, &mapped), "map F12 UAV readback");
			const uint32_t val = *static_cast<const uint32_t *>(mapped);
			D3D12_RANGE nw{ 0, 0 };
			rbBuf->Unmap(0, &nw);
			return val;
		};

		// Baseline original shaders
		const auto basePx = runGfxPixel();
		ParityRequire(basePx[0] == 255 && basePx[1] == 0 && basePx[2] == 0, "SM6 baseline PS outputs red");
		ParityRequire(runCsValue() == 17u, "SM6 baseline CS writes 17");

		// Disassemble SM6 PS & CS, edit IR, save into ShaderFixes/<hash>-<stage>.txt
		const auto psDisasm = DX12DisassembleDxil({ static_cast<const uint8_t *>(psDxil.data), psDxil.size });
		const auto csDisasm = DX12DisassembleDxil({ static_cast<const uint8_t *>(csDxil.data), csDxil.size });
		ParityRequire(bool(psDisasm) && bool(csDisasm), "disassemble SM6 PS and CS");

		std::string psIr(psDisasm->GetStringPointer(), psDisasm->GetStringLength());
		// Swap channel 0 (1.0 -> 0.0) and channel 1 (0.0 -> 1.0) in dx.op.storeOutput.f32
		const auto rStore = psIr.find("i8 0, float 1.000000e+00)");
		const auto gStore = psIr.find("i8 1, float 0.000000e+00)");
		ParityRequire(rStore != std::string::npos && gStore != std::string::npos, "find SM6 PS output stores");
		psIr.replace(rStore, std::strlen("i8 0, float 1.000000e+00)"), "i8 0, float 0.000000e+00)");
		const auto gStore2 = psIr.find("i8 1, float 0.000000e+00)");
		psIr.replace(gStore2, std::strlen("i8 1, float 0.000000e+00)"), "i8 1, float 1.000000e+00)");

		std::string csIr(csDisasm->GetStringPointer(), csDisasm->GetStringLength());
		const auto csValPos = csIr.find("i32 17, i32 undef");
		ParityRequire(csValPos != std::string::npos, "find SM6 CS store value 17");
		std::string csIr42 = csIr;
		csIr42.replace(csValPos, std::strlen("i32 17"), "i32 42");
		std::string csIr99 = csIr;
		csIr99.replace(csValPos, std::strlen("i32 17"), "i32 99");

		const auto psTxtPath = fixesDir / (std::wstring(L"") + std::filesystem::path(HexHash16(psHash) + "-ps.txt").wstring());
		const auto csTxtPath = fixesDir / (std::wstring(L"") + std::filesystem::path(HexHash16(csHash) + "-cs.txt").wstring());
		const auto psBinPath = fixesDir / (std::filesystem::path(HexHash16(psHash) + "-ps.bin").wstring());
		const auto csBinPath = fixesDir / (std::filesystem::path(HexHash16(csHash) + "-cs.bin").wstring());
		const auto csFixedBinPath = cacheDir / (std::filesystem::path(HexHash16(csHash) + "-cs_fixed.bin").wstring());

		// Write PS .txt with a UTF-8 BOM to test BOM stripping
		{
			std::ofstream f(psTxtPath, std::ios::binary);
			const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
			f.write(reinterpret_cast<const char *>(bom), 3);
			f.write(psIr.data(), static_cast<std::streamsize>(psIr.size()));
		}
		{
			std::ofstream f(csTxtPath, std::ios::binary);
			f.write(csIr42.data(), static_cast<std::streamsize>(csIr42.size()));
		}

		std::ostringstream ini;
		ini << "[Rendering]\n"
			<< "override_directory = " << fixesDir.string() << "\n"
			<< "cache_directory = " << cacheDir.string() << "\n"
			<< "cache_shaders = 1\n"
			<< "export_fixed = 1\n";
		loadIni(ini.str());

		const auto fixedPx = runGfxPixel();
		ParityRequire(fixedPx[0] == 0 && fixedPx[1] == 255 && fixedPx[2] == 0,
			"ShaderFixes SM6 PS .txt assembly replaced red with green on GPU");
		ParityRequire(runCsValue() == 42u, "ShaderFixes SM6 CS .txt assembly replaced 17 with 42 on GPU");
		ParityRequire(std::filesystem::exists(psBinPath) && std::filesystem::exists(csBinPath),
			"ShaderFixes SM6 .txt assembly cached .bin files");
		ParityRequire(std::filesystem::exists(csFixedBinPath),
			"export_fixed=1 exported ShaderFixes fixed binary into cache_directory");

		// Tamper with cached cs .bin digest while preserving timestamp -> must revalidate & reassemble from .txt
		{
			const auto savedTime = std::filesystem::last_write_time(csBinPath);
			std::string binData = readFileText(csBinPath);
			ParityRequire(binData.size() > 32, "cached SM6 .bin non-empty");
			binData[4] ^= static_cast<char>(0x80);
			{
				std::ofstream out(csBinPath, std::ios::binary | std::ios::trunc);
				out.write(binData.data(), static_cast<std::streamsize>(binData.size()));
			}
			std::filesystem::last_write_time(csBinPath, savedTime);
		}
		loadIni(ini.str());
		ParityRequire(runCsValue() == 42u, "tampered SM6 .bin cache was rejected and cleanly reassembled from .txt");

		// Live F10 edit -> 99
		{
			const auto nextTime = std::filesystem::last_write_time(csTxtPath) + std::chrono::seconds(4);
			{
				std::ofstream f(csTxtPath, std::ios::binary | std::ios::trunc);
				f.write(csIr99.data(), static_cast<std::streamsize>(csIr99.size()));
			}
			std::filesystem::last_write_time(csTxtPath, nextTime);
		}
		loadIni(ini.str());
		ParityRequire(runCsValue() == 99u, "F10 live edit on SM6 .txt updated GPU output to 99");

		// Broken LLVM IR edit -> rolls back to previous valid replacement (99)
		{
			const auto badTime = std::filesystem::last_write_time(csTxtPath) + std::chrono::seconds(4);
			{
				std::ofstream f(csTxtPath, std::ios::binary | std::ios::trunc);
				f << "; broken LLVM IR\nthis is not valid dxil\n";
			}
			std::filesystem::last_write_time(csTxtPath, badTime);
		}
		loadIni(ini.str());
		ParityRequire(runCsValue() == 99u, "broken SM6 .txt edit rolled back to previous valid ShaderFixes replacement");

		// Removing fix files restores original game shader (17)
		std::filesystem::remove(csTxtPath);
		std::filesystem::remove(csBinPath);
		std::filesystem::remove(psTxtPath);
		std::filesystem::remove(psBinPath);
		loadIni(ini.str());
		ParityRequire(runCsValue() == 17u, "removing SM6 .txt restores game shader (17)");

		// =========================================================================
		// Part 4 (reusing SM6 csPso): Extended SM6 DXIL InsertDeclarations on GPU
		// =========================================================================
		const auto extExportDir = dir / L"ExtDeclExport";
		auto runExtDeclCase = [&](const char *label, const std::string &replaceText, const std::string &declsText, uint32_t expected) {
			std::ostringstream s;
			s << "[Rendering]\nexport_fixed = 1\ncache_shaders = 0\ncache_directory = " << extExportDir.string() << "\n"
				<< "[Constants]\nglobal $decl_hit = 0\n"
				<< "[ShaderRegexExtDecl]\nshader_model = cs_6_0\n$decl_hit = $decl_hit + 1\n"
				<< "[ShaderRegexExtDecl.Pattern]\n"
				<< "^([ \\t]*call void @dx\\.op\\.bufferStore[^\\n]*?i32 undef, i32 )17(, i32 undef)\n"
				<< "[ShaderRegexExtDecl.Pattern.Replace]\n" << replaceText << "\n"
				<< "[ShaderRegexExtDecl.InsertDeclarations]\n" << declsText << "\n";
			bool warn = false;
			loadIni(s.str(), &warn);
			if (warn)
				std::fprintf(stderr, "F12 Part 4 warning in %s\n", label);
			ParityRequire(!warn, label);
			const uint32_t got = runCsValue();
			if (got != expected) {
				const auto candidatePath = extExportDir / (std::filesystem::path(HexHash16(csHash) + "-cs_regex.txt").wstring());
				const std::string cand = readFileText(candidatePath);
				std::string d;
				DX12AssembleDxilReplacement(
					{ static_cast<const uint8_t *>(csDxil.data), csDxil.size },
					cand, d);
				std::fprintf(stderr, "F12 Part 4 %s: got=%u expected=%u diag=%s\n", label, got, expected, d.c_str());
			}
			ParityRequire(got == expected, label);
			std::unordered_map<std::wstring, double> g;
			MigotoCommandVmUtils::CopyGlobals(&g);
			ParityRequire(g[L"$decl_hit"] == 1.0, "extended SM6 DXIL InsertDeclarations command ran");
		};

		// 4a: Multi-line struct + packed struct + implicit-external addrspace(3) TGSM + attributes #99 + numbered metadata
		runExtDeclCase("multi-line struct + packed struct + implicit-external TGSM + attributes #99 + numbered metadata",
			"%s_alloca = alloca %ModMulti, align 4\\n"
			"%s_f1 = getelementptr inbounds %ModMulti, %ModMulti* %s_alloca, i32 0, i32 1\\n"
			"store i32 30, i32* %s_f1, align 4\\n"
			"%s_v1 = load i32, i32* %s_f1, align 4\\n"
			"%p_alloca = alloca %ModPacked, align 4\\n"
			"%p_f0 = getelementptr inbounds %ModPacked, %ModPacked* %p_alloca, i32 0, i32 0\\n"
			"store i32 23, i32* %p_f0, align 4\\n"
			"%p_v0 = load i32, i32* %p_f0, align 4\\n"
			"%tgsm_ptr = getelementptr inbounds [2 x i32], [2 x i32] addrspace(3)* @modTgsm, i32 0, i32 1\\n"
			"store i32 %p_v0, i32 addrspace(3)* %tgsm_ptr, align 4\\n"
			"%tgsm_val = load i32, i32 addrspace(3)* %tgsm_ptr, align 4\\n"
			"%mx = call i32 @dx.op.binary.i32(i32 39, i32 %s_v1, i32 50)\\n"
			"%sum = add i32 %mx, %tgsm_val\\n"
			"${1}%sum${2}",
			"%ModMulti = type {\n"
			"  i32,\n"
			"  i32\n"
			"}\n"
			"%ModPacked = type <{ i32, i32 }>\n"
			"@modTgsm = addrspace(3) global [2 x i32] undef, align 4\n"
			"declare i32 @dx.op.binary.i32(i32, i32, i32) #99\n"
			"attributes #99 = { nounwind readnone }\n"
			"!999 = !{i32 1}",
			73u);

		// 4b: Unused metadata/attribute/multi-line type alone must NOT replace game PSO
		const std::string noopDeclIni =
			"[Constants]\n"
			"global $noop_hit = 0\n"
			"[ShaderRegexNoopDecl]\n"
			"shader_model = cs_6_0\n"
			"$noop_hit = $noop_hit + 1\n"
			"[ShaderRegexNoopDecl.Pattern]\n"
			"^define void @main\n"
			"[ShaderRegexNoopDecl.InsertDeclarations]\n"
			"%UnusedMulti = type {\n"
			"  i32\n"
			"}\n"
			"attributes #98 = { nounwind }\n"
			"!998 = !{i32 9}\n";
		loadIni(noopDeclIni);
		ParityRequire(runCsValue() == 17u, "unused-only extended DXIL declarations preserve game PSO (17)");
		ParityRequire(!DX12ModGetReplacementPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(csPso.Get())),
			"unused-only extended DXIL declarations create no replacement PSO");

		// 4c: Invalid !dx.* reserved metadata & unbalanced braces are rejected cleanly with warnings
		{
			bool badMetaWarn = false;
			loadIni(
				"[ShaderRegexBadMeta]\nshader_model = cs_6_0\n"
				"[ShaderRegexBadMeta.Pattern]\n^define void @main\n"
				"[ShaderRegexBadMeta.InsertDeclarations]\n!dx.resources = !{}\n",
				&badMetaWarn);
			ParityRequire(badMetaWarn && !gShaderRegexes.contains(L"ShaderRegexBadMeta"),
				"reserved !dx.* metadata in InsertDeclarations is rejected");

			bool badBraceWarn = false;
			loadIni(
				"[ShaderRegexBadBrace]\nshader_model = cs_6_0\n"
				"[ShaderRegexBadBrace.Pattern]\n^define void @main\n"
				"[ShaderRegexBadBrace.InsertDeclarations]\n%Unclosed = type {\n  i32\n",
				&badBraceWarn);
			ParityRequire(badBraceWarn && !gShaderRegexes.contains(L"ShaderRegexBadBrace"),
				"unbalanced braces in InsertDeclarations are rejected");
		}

		// 4d: Verify default-linkage addrspace(0) global & internal helper function recognition
		ParityRequire(Bunny::ShaderRegexEdits::IsDxilModuleVariable("@modG = addrspace(3) global [4 x i32] undef, align 4"),
			"recognize implicit-external addrspace(3) groupshared global");
		ParityRequire(Bunny::ShaderRegexEdits::IsDxilModuleVariable("@modW = global i32 5, align 4"),
			"recognize default-linkage addrspace(0) global");
		ParityRequire(Bunny::ShaderRegexEdits::IsDxilModuleVariable("@modA = internal alias i32, i32* @modW"),
			"recognize internal global alias");
		ParityRequire(Bunny::ShaderRegexEdits::IsDxilFunctionDefinition("define internal i32 @modFn(i32 %x) {\n  ret i32 %x\n}"),
			"recognize multi-line internal helper function definition");
		ParityRequire(!Bunny::ShaderRegexEdits::IsDxilFunctionDefinition("define void @main() {\n  ret void\n}"),
			"reject non-internal entry function overwrite in InsertDeclarations");
	}

	// =========================================================================
	// Part 2: DXBC HLSL Decompilation (export_hlsl 1/2/3) + GPU Recompile Parity
	// =========================================================================
	{
		const char *vsSrc =
			"float4 main(uint vid : SV_VertexID) : SV_Position {\n"
			"  float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? 3.0 : -1.0);\n"
			"  return float4(p, 0.0, 1.0);\n"
			"}\n";
		const char *psSrc =
			"cbuffer Params : register(b0) { float4 tint; };\n"
			"float4 main(float4 pos : SV_Position) : SV_Target {\n"
			"  return float4(tint.x * 0.5, tint.y, tint.z * 0.25, 1.0);\n"
			"}\n";
		ComPtr<ID3DBlob> vsBlob, psBlob, err;
		ParityCheckHr(D3DCompile(vsSrc, std::strlen(vsSrc), "f12_vs.hlsl", nullptr, nullptr, "main", "vs_5_0",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &err), "compile SM5 VS");
		ParityCheckHr(D3DCompile(psSrc, std::strlen(psSrc), "f12_ps.hlsl", nullptr, nullptr, "main", "ps_5_0",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &err), "compile SM5 PS");

		const std::span<const uint8_t> psSpan(
			static_cast<const uint8_t *>(psBlob->GetBufferPointer()), psBlob->GetBufferSize());
		std::string hlsl1, hlsl2, hlsl3, model1;
		ParityRequire(DX12DecompileDxbcToHlsl(psSpan, {1, 120, false}, hlsl1, &model1) && model1 == "ps_5_0",
			"DX12DecompileDxbcToHlsl level 1 succeeds for ps_5_0");
		ParityRequire(hlsl1.find("void main(") != std::string::npos &&
			hlsl1.find("Original ASM") == std::string::npos &&
			hlsl1.find("Recompiled ASM") == std::string::npos,
			"export_hlsl=1 outputs HLSL only");

		ParityRequire(DX12DecompileDxbcToHlsl(psSpan, {2, 120, false}, hlsl2),
			"DX12DecompileDxbcToHlsl level 2 succeeds");
		ParityRequire(hlsl2.find("Original ASM") != std::string::npos &&
			hlsl2.find("Recompiled ASM") == std::string::npos,
			"export_hlsl=2 appends Original ASM comment");

		ParityRequire(DX12DecompileDxbcToHlsl(psSpan, {3, 120, false}, hlsl3),
			"DX12DecompileDxbcToHlsl level 3 succeeds");
		ParityRequire(hlsl3.find("Original ASM") != std::string::npos &&
			hlsl3.find("Recompiled ASM") != std::string::npos &&
			hlsl3.find("HLSL errors") == std::string::npos,
			"export_hlsl=3 appends both Original ASM and Recompiled ASM cleanly");

		// Recompile decompiled HLSL and verify identical GPU pixel output
		ComPtr<ID3DBlob> recompiledPs, recompileErr;
		ParityCheckHr(D3DCompile(hlsl1.data(), hlsl1.size(), "decompiled_ps.hlsl", nullptr, nullptr, "main", "ps_5_0",
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &recompiledPs, &recompileErr), "recompile decompiled HLSL");

		D3D12_ROOT_PARAMETER rp{};
		rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		rp.Descriptor.ShaderRegister = 0;
		rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsd{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> rsSer;
		ParityCheckHr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsSer, nullptr), "serialize CBV RS");
		ComPtr<ID3D12RootSignature> rs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsSer->GetBufferPointer(), rsSer->GetBufferSize(), IID_PPV_ARGS(&rs)), "create CBV RS");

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

		// Enable auto-export (Part 3) right before creating original PSO so auto-export runs too!
		const auto autoCache = dir / L"AutoExportCache";
		std::ostringstream exportIni;
		exportIni << "[Rendering]\n"
			<< "override_directory = " << usageDir.string() << "\n"
			<< "cache_directory = " << autoCache.string() << "\n"
			<< "export_shaders = 1\n"
			<< "export_binary = 1\n"
			<< "export_hlsl = 2\n"
			<< "dump_usage = 1\n";
		loadIni(exportIni.str());

		ComPtr<ID3D12PipelineState> origPso, recompPso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&origPso)), "create orig SM5 PSO");
		pd.PS = { recompiledPs->GetBufferPointer(), recompiledPs->GetBufferSize() };
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&recompPso)), "create recompiled SM5 PSO");

		// Verify auto-export created .bin, .txt (ASM), and _replace.txt (HLSL + Original ASM) in cache_directory
		const uint64_t vsHash = DX12ModHashShaderBytecode(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize());
		const uint64_t psHash = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
		const auto psAutoBin = autoCache / (std::filesystem::path(HexHash16(psHash) + "-ps.bin").wstring());
		const auto psAutoTxt = autoCache / (std::filesystem::path(HexHash16(psHash) + "-ps.txt").wstring());
		const auto psAutoHlsl = autoCache / (std::filesystem::path(HexHash16(psHash) + "-ps_replace.txt").wstring());
		ParityRequire(std::filesystem::exists(psAutoBin) && std::filesystem::file_size(psAutoBin) == psBlob->GetBufferSize(),
			"export_binary=1 auto-exported original .bin");
		ParityRequire(std::filesystem::exists(psAutoTxt) && readFileText(psAutoTxt).find("ps_5_0") != std::string::npos,
			"export_shaders=1 auto-exported original ASM .txt");
		const std::string autoHlslText = readFileText(psAutoHlsl);
		ParityRequire(std::filesystem::exists(psAutoHlsl) &&
			autoHlslText.find("void main(") != std::string::npos &&
			autoHlslText.find("Original ASM") != std::string::npos,
			"export_hlsl=2 auto-exported decompiled _replace.txt with Original ASM");

		// Verify dump_usage=1 writes ShaderUsage.txt with XML shader, peer shader & static reflection registers
		ParityRequire(DX12DumpShaderUsageIfEnabled(), "DX12DumpShaderUsageIfEnabled wrote ShaderUsage.txt");
		const std::string usageText = readFileText(usageDir / L"ShaderUsage.txt");
		ParityRequire(usageText.find("<PixelShader hash=\"" + HexHash16(psHash) + "\"") != std::string::npos &&
			usageText.find("<VertexShader hash=\"" + HexHash16(vsHash) + "\"") != std::string::npos &&
			usageText.find("<PeerShaders>") != std::string::npos &&
			usageText.find("id=\"cb0\"") != std::string::npos,
			"ShaderUsage.txt contains XML stages, PeerShaders and reflected cb0 register");

		// Compare GPU pixel output of original vs decompiled+recompiled PSO
		D3D12_RESOURCE_DESC cbDesc{};
		cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		cbDesc.Width = 256;
		cbDesc.Height = 1;
		cbDesc.DepthOrArraySize = 1;
		cbDesc.MipLevels = 1;
		cbDesc.Format = DXGI_FORMAT_UNKNOWN;
		cbDesc.SampleDesc.Count = 1;
		cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> cbBuf, rbBuf;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cbBuf)), "create CB");
		cbDesc.Width = 4096;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)), "create RB");
		{
			void *p = nullptr;
			ParityCheckHr(cbBuf->Map(0, nullptr, &p), "map CB");
			const float tint[4] = { 1.0f, 0.75f, 1.0f, 1.0f };
			std::memcpy(p, tint, sizeof(tint));
			cbBuf->Unmap(0, nullptr);
		}
		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 4;
		rtDesc.Height = 4;
		rtDesc.DepthOrArraySize = 1;
		rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rtDesc.SampleDesc.Count = 1;
		rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> rtTex;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)), "create RT");
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvH);

		auto drawWith = [&](ID3D12PipelineState *pso) -> std::array<uint8_t, 4> {
			ctx.Reset();
			const float zero[4] = { 0, 0, 0, 0 };
			ctx.list->ClearRenderTargetView(rtvH, zero, 0, nullptr);
			D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
			D3D12_RECT sc{ 0, 0, 4, 4 };
			ctx.list->RSSetViewports(1, &vp);
			ctx.list->RSSetScissorRects(1, &sc);
			ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
			ctx.list->SetGraphicsRootSignature(rs.Get());
			ctx.list->SetGraphicsRootConstantBufferView(0, cbBuf->GetGPUVirtualAddress());
			ctx.list->SetPipelineState(pso);
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);

			D3D12_RESOURCE_BARRIER b1{};
			b1.Transition = { rtTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &b1);
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
			UINT rows = 0;
			UINT64 rowBytes = 0, totalBytes = 0;
			ctx.wrappedDevice->GetCopyableFootprints(&rtDesc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
			D3D12_TEXTURE_COPY_LOCATION dst{ rbBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp };
			D3D12_TEXTURE_COPY_LOCATION src{};
			src.pResource = rtTex.Get();
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			D3D12_RESOURCE_BARRIER b2{};
			b2.Transition = { rtTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
			ctx.list->ResourceBarrier(1, &b2);
			ctx.SubmitAndWait();

			void *p = nullptr;
			D3D12_RANGE r{ 0, 16 };
			ParityCheckHr(rbBuf->Map(0, &r, &p), "map RT RB");
			std::array<uint8_t, 4> px{};
			std::memcpy(px.data(), p, 4);
			D3D12_RANGE nw{ 0, 0 };
			rbBuf->Unmap(0, &nw);
			return px;
		};

		const auto origPx = drawWith(origPso.Get());
		const auto recompPx = drawWith(recompPso.Get());
		ParityRequire(origPx == recompPx && origPx[0] >= 127 && origPx[0] <= 128 &&
			origPx[1] >= 190 && origPx[1] <= 192 && origPx[2] >= 63 && origPx[2] <= 64,
			"decompiled+recompiled SM5 HLSL produces identical GPU pixel output");

		// =========================================================================
		// Part 3b: shader_hash (3dmigoto / embedded / bytecode) + texture_hash (0 vs 1)
		// =========================================================================
		ComPtr<ID3DBlob> psWithPriv;
		const char privPayload[] = "F12-private-metadata-chunk";
		ParityCheckHr(D3DSetBlobPart(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
			D3D_BLOB_PRIVATE_DATA, 0, privPayload, sizeof(privPayload), &psWithPriv), "attach PRIV chunk");

		loadIni("[Rendering]\nshader_hash = 3dmigoto\n");
		const uint64_t fnvBase = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
		const uint64_t fnvPriv = DX12ModHashShaderBytecode(psWithPriv->GetBufferPointer(), psWithPriv->GetBufferSize());
		ParityRequire(fnvBase != fnvPriv, "shader_hash=3dmigoto (FNV) changes when PRIV chunk is appended");

		loadIni("[Rendering]\nshader_hash = embedded\n");
		const uint64_t embBase = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
		uint32_t eh0 = 0, eh1 = 0;
		std::memcpy(&eh0, static_cast<const uint8_t *>(psBlob->GetBufferPointer()) + 4, 4);
		std::memcpy(&eh1, static_cast<const uint8_t *>(psBlob->GetBufferPointer()) + 8, 4);
		const uint64_t expectedEmb = _byteswap_uint64(static_cast<uint64_t>(eh0) | (static_cast<uint64_t>(eh1) << 32));
		ParityRequire(embBase == expectedEmb && embBase != fnvBase,
			"shader_hash=embedded reads byteswapped DXBC embedded hash");

		loadIni("[Rendering]\nshader_hash = bytecode\n");
		const uint64_t bcBase = DX12ModHashShaderBytecode(psBlob->GetBufferPointer(), psBlob->GetBufferSize());
		const uint64_t bcPriv = DX12ModHashShaderBytecode(psWithPriv->GetBufferPointer(), psWithPriv->GetBufferSize());
		ParityRequire(bcBase != 0 && bcBase == bcPriv && bcBase != fnvBase,
			"shader_hash=bytecode hashes whitelisted chunks and ignores PRIV metadata");

		// texture_hash: 1 (accurate default) vs 0 (legacy v1.2 width*height*array budget)
		D3D12_RESOURCE_DESC thDesc{};
		thDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		thDesc.Width = 4;
		thDesc.Height = 4;
		thDesc.DepthOrArraySize = 1;
		thDesc.MipLevels = 1;
		thDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		thDesc.SampleDesc.Count = 1;
		std::array<uint8_t, 64> texA{};
		std::array<uint8_t, 64> texB{};
		for (size_t i = 0; i < 16; ++i)
			texA[i] = texB[i] = static_cast<uint8_t>(i + 1);
		texA[32] = 0x11;
		texB[32] = 0xEE; // differs only in row 2 (beyond v1.2 4*4*1=16 byte budget)

		loadIni("[Rendering]\ntexture_hash = 1\n");
		uint32_t hA1 = 0, hB1 = 0;
		ParityRequire(DX12TextureHashUtils::Texture2DTopMipHashFromRows(thDesc, texA.data(), 16, 16, 4, &hA1) &&
			DX12TextureHashUtils::Texture2DTopMipHashFromRows(thDesc, texB.data(), 16, 16, 4, &hB1) &&
			hA1 != hB1, "texture_hash=1 hashes full rows and distinguishes row 2");

		loadIni("[Rendering]\ntexture_hash = 0\n");
		uint32_t hA0 = 0, hB0 = 0;
		ParityRequire(DX12TextureHashUtils::Texture2DTopMipHashFromRows(thDesc, texA.data(), 16, 16, 4, &hA0) &&
			DX12TextureHashUtils::Texture2DTopMipHashFromRows(thDesc, texB.data(), 16, 16, 4, &hB0) &&
			hA0 == hB0 && hA0 != hA1, "texture_hash=0 uses DX11 v1.2 legacy byte budget");

		// Omitting texture_hash restores DX12 accurate default (1)
		loadIni("[Constants]\n");
		ParityRequire(DX12GetTextureHashVersion() == 1 && DX12GetShaderHashType() == DX12ShaderHashType::Fnv,
			"omitting shader_hash and texture_hash restores DX12 defaults (3dmigoto, 1)");
	}

	ParityRequire(ctx.debugErrorCount == 0, "F12 zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F12 ShaderFixes DXIL .txt assembly, DXBC HLSL decompilation, [Rendering] export/hash options & extended SM6 DXIL InsertDeclarations");
}

struct alignas(void *) F13SubobjectSerializedRoot {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = dx12stream::SerializedRoot.type;
	dx12stream::SerializedRootBlobDesc desc{};
};

struct alignas(void *) F13SubobjectShader {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS;
	D3D12_SHADER_BYTECODE bc{};
};

struct alignas(void *) F13SubobjectRtFormats {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
	D3D12_RT_FORMAT_ARRAY formats{};
};

struct F13SerializedRootStream {
	F13SubobjectSerializedRoot root;
	F13SubobjectShader vs;
	F13SubobjectShader ps;
	F13SubobjectRtFormats rts;
};

void TestF13CustomShaderIndirectParity(ID3D12Device *device)
{
	ParityGpuContext ctx(device);
	const auto dir = CreateParityTempDir(L"dx12-f13-parity-");
	const auto rootIni = dir / L"d3dx.ini";
	const auto shaderFixesDir = dir / L"ShaderFixes";
	std::filesystem::create_directories(shaderFixesDir);

	auto loadIni = [&](const std::string &text) {
		std::ofstream out(rootIni);
		out << text;
		out.close();
		ParityRequire(DX12ModRuntimeLoad(rootIni.c_str()), "F13 DX12ModRuntimeLoad");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12HotPathState::Update();
	};
	auto writeBlob = [](const std::filesystem::path &path, ID3DBlob *blob) {
		std::ofstream out(path, std::ios::binary);
		out.write(static_cast<const char *>(blob->GetBufferPointer()), static_cast<std::streamsize>(blob->GetBufferSize()));
		ParityRequire(out.good(), "F13 write cso");
	};
	auto writeText = [](const std::filesystem::path &path, const std::string &text) {
		std::ofstream out(path);
		out << text;
		ParityRequire(out.good(), "F13 write text");
	};
	auto nearByte = [](uint8_t actual, uint8_t expected, int tol = 2) {
		return std::abs(static_cast<int>(actual) - static_cast<int>(expected)) <= tol;
	};
	auto makeBuffer = [&](UINT64 bytes, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES initialState,
		D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
		D3D12_HEAP_PROPERTIES hp{ heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		d.Width = bytes;
		d.Height = 1;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		d.Flags = flags;
		ComPtr<ID3D12Resource> res;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initialState, nullptr,
			IID_PPV_ARGS(&res)), "F13 create buffer");
		return res;
	};
	auto makeTex2D = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d.Width = w;
		d.Height = h;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.Flags = flags;
		ComPtr<ID3D12Resource> res;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
			IID_PPV_ARGS(&res)), "F13 create tex2d");
		return res;
	};
	auto fillTexSolid = [&](ID3D12Resource *tex, D3D12_RESOURCE_STATES afterState, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
		const auto desc = tex->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
		UINT64 totalBytes = 0;
		ctx.nativeDevice->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &totalBytes);
		auto up = makeBuffer(totalBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		void *p = nullptr;
		ParityCheckHr(up->Map(0, nullptr, &p), "map solid tex upload");
		auto *bytes = static_cast<uint8_t *>(p);
		for (UINT y = 0; y < desc.Height; ++y) {
			for (UINT x = 0; x < desc.Width; ++x) {
				auto *px = bytes + y * fp.Footprint.RowPitch + x * 4;
				px[0] = r; px[1] = g; px[2] = b; px[3] = a;
			}
		}
		up->Unmap(0, nullptr);
		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION dst{ tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION src{ up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
		src.PlacedFootprint = fp;
		ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		if (afterState != D3D12_RESOURCE_STATE_COPY_DEST) {
			D3D12_RESOURCE_BARRIER bar{};
			bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			bar.Transition = { tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, afterState };
			ctx.list->ResourceBarrier(1, &bar);
		}
		ctx.SubmitAndWait();
	};

	// Shared fullscreen VS and RTs
	const auto vsFs = CompileHlsl(
		"struct V { float4 pos : SV_Position; float4 col : COLOR; };\n"
		"V main(uint id : SV_VertexID) {\n"
		"  V o;\n"
		"  o.pos = float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
		"  o.col = float4(1.0, 0.0, 0.0, 1.0);\n"
		"  return o;\n"
		"}\n", "main", "vs_5_0");
	const auto rt0 = makeTex2D(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
	const auto rt1 = makeTex2D(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "F13 rtvHeap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv1{ rtv0.ptr + rtvInc };
	ctx.wrappedDevice->CreateRenderTargetView(rt0.Get(), nullptr, rtv0);
	ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rtv1);
	const D3D12_VIEWPORT vp4{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	const D3D12_RECT sc4{ 0, 0, 4, 4 };

	// Empty graphics root signature (NO t120, NO params)
	D3D12_ROOT_SIGNATURE_DESC emptyRsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> emptyRsBlob;
	ParityCheckHr(D3D12SerializeRootSignature(&emptyRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &emptyRsBlob, nullptr), "serialize empty RS");
	ComPtr<ID3D12RootSignature> emptyRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, emptyRsBlob->GetBufferPointer(), emptyRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&emptyRs)), "create empty RS");

	// --- Subtest 1: Per-RT Blend / Alpha / Mask + blend_state_merge ---
	{
		const auto psMrt = CompileHlsl(
			"struct Out { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
			"Out main() { Out o; o.c0 = float4(0.5, 0.25, 0.75, 0.5); o.c1 = float4(0.5, 0.25, 0.75, 0.5); return o; }\n",
			"main", "ps_5_0");
		const uint64_t psMrtHash = DX12ModHashShaderBytecode(psMrt->GetBufferPointer(), psMrt->GetBufferSize());
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = emptyRs.Get();
		pd.VS = { vsFs->GetBufferPointer(), vsFs->GetBufferSize() };
		pd.PS = { psMrt->GetBufferPointer(), psMrt->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 2;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> psoMrt;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoMrt)), "create MRT PSO");

		std::ostringstream ini;
		ini << "[ShaderOverrideMrt]\nhash=" << std::hex << psMrtHash
			<< "\nhandling=skip\nrun=CustomShaderPerRtBlend\n"
			<< "[CustomShaderPerRtBlend]\nblend_state_merge=true\n"
			<< "blend[0]=add one one\nmask[0]=r g\n"
			<< "blend[1]=disable\nmask[1]=b a\ndraw=from_caller\n";
		loadIni(ini.str());

		ctx.Reset();
		const D3D12_CPU_DESCRIPTOR_HANDLE rts[2] = { rtv0, rtv1 };
		const float baseCol[4] = { 0.25f, 0.25f, 0.25f, 1.0f };
		ctx.list->OMSetRenderTargets(2, rts, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, baseCol, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, baseCol, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoMrt.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto px0 = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto px1 = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(nearByte(px0[0], 191) && nearByte(px0[1], 128) && nearByte(px0[2], 64) && nearByte(px0[3], 255),
			"F13 per-RT blend[0]=add one one + mask[0]=r g");
		ParityRequire(nearByte(px1[0], 64) && nearByte(px1[1], 64) && nearByte(px1[2], 191) && nearByte(px1[3], 128),
			"F13 per-RT blend[1]=disable + mask[1]=b a");
	}

	// --- Subtest 2: 5-Stage Graphics (VS+HS+DS+GS+PS + PatchList) & Single-Stage VS-Only Override ---
	{
		const auto psColor = CompileHlsl(
			"float4 main(float4 pos : SV_Position, float4 col : COLOR) : SV_Target { return col; }\n",
			"main", "ps_5_0");
		const auto fiveVs = CompileHlsl(
			"struct V { float4 pos : POSITION; };\n"
			"V main(uint id : SV_VertexID) { V o; o.pos = float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0); return o; }\n",
			"main", "vs_5_0");
		const auto fiveHs = CompileHlsl(
			"struct V { float4 pos : POSITION; };\n"
			"struct P { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; };\n"
			"P pc(InputPatch<V, 3> p) { P o; o.e[0]=1; o.e[1]=1; o.e[2]=1; o.i=1; return o; }\n"
			"[domain(\"tri\")][partitioning(\"integer\")][outputtopology(\"triangle_cw\")][outputcontrolpoints(3)][patchconstantfunc(\"pc\")]\n"
			"V main(InputPatch<V, 3> p, uint idx : SV_OutputControlPointID) { return p[idx]; }\n",
			"main", "hs_5_0");
		const auto fiveDs = CompileHlsl(
			"struct V { float4 pos : POSITION; };\n"
			"struct P { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; };\n"
			"[domain(\"tri\")]\n"
			"V main(P pc, float3 b : SV_DomainLocation, const OutputPatch<V, 3> p) {\n"
			"  V o; o.pos = p[0].pos * b.x + p[1].pos * b.y + p[2].pos * b.z; return o;\n"
			"}\n", "main", "ds_5_0");
		const auto fiveGs = CompileHlsl(
			"struct V { float4 pos : POSITION; };\n"
			"struct G { float4 pos : SV_Position; float4 col : COLOR; };\n"
			"[maxvertexcount(3)]\n"
			"void main(triangle V inp[3], inout TriangleStream<G> stream) {\n"
			"  for (uint i = 0; i < 3; ++i) { G o; o.pos = inp[i].pos; o.col = float4(0.0, 1.0, 0.0, 1.0); stream.Append(o); }\n"
			"}\n", "main", "gs_5_0");
		const auto vsBlue = CompileHlsl(
			"struct V { float4 pos : SV_Position; float4 col : COLOR; };\n"
			"V main(uint id : SV_VertexID) {\n"
			"  V o; o.pos = float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0); o.col = float4(0.0, 0.0, 1.0, 1.0); return o;\n"
			"}\n", "main", "vs_5_0");
		writeBlob(dir / L"five_vs.cso", fiveVs.Get());
		writeBlob(dir / L"five_hs.cso", fiveHs.Get());
		writeBlob(dir / L"five_ds.cso", fiveDs.Get());
		writeBlob(dir / L"five_gs.cso", fiveGs.Get());
		writeBlob(dir / L"five_ps.cso", psColor.Get());
		writeBlob(dir / L"vs_blue.cso", vsBlue.Get());

		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = emptyRs.Get();
		pd.VS = { vsFs->GetBufferPointer(), vsFs->GetBufferSize() };
		pd.PS = { psColor->GetBufferPointer(), psColor->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> psoColor;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoColor)), "create color PSO");
		const uint64_t psColorHash = DX12ModHashShaderBytecode(psColor->GetBufferPointer(), psColor->GetBufferSize());

		// 2A: 5-stage graphics CustomShader (VS+HS+DS+GS+PS + PatchList)
		{
			std::ostringstream ini;
			ini << "[ShaderOverrideFive]\nhash=" << std::hex << psColorHash
				<< "\nhandling=skip\nrun=CustomShaderFiveStage\n"
				<< "[CustomShaderFiveStage]\nvs=five_vs.cso\nhs=five_hs.cso\nds=five_ds.cso\ngs=five_gs.cso\nps=five_ps.cso\n"
				<< "topology=3_control_point_patch_list\ncull=none\ndraw=3,0\n";
			loadIni(ini.str());

			ctx.Reset();
			const float black[4] = { 0, 0, 0, 1 };
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoColor.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
			ParityRequire(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255,
				"F13 5-stage VS+HS+DS+GS+PS CustomShader renders green on WARP");
		}

		// 2B: Single-stage VS-only CustomShader (inherits game PS)
		{
			std::ostringstream ini;
			ini << "[ShaderOverrideVsOnly]\nhash=" << std::hex << psColorHash
				<< "\nhandling=skip\nrun=CustomShaderVsOnly\n"
				<< "[CustomShaderVsOnly]\nvs=vs_blue.cso\ndraw=3,0\n";
			loadIni(ini.str());

			ctx.Reset();
			const float black[4] = { 0, 0, 0, 1 };
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoColor.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
			ParityRequire(px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255,
				"F13 single-stage VS-only CustomShader inherits caller PS and renders blue");
		}

		// --- Subtest 3: Stream Output (so0 + ps = null + so_decl) ---
		{
			const auto soVs = CompileHlsl(
				"struct V { float4 pos : SV_Position; float4 data : TEXCOORD0; };\n"
				"V main(uint id : SV_VertexID) {\n"
				"  V o; o.pos = float4(id, 0, 0, 1);\n"
				"  o.data = float4(10.0 + id, 20.0 + id, 30.0 + id, 40.0 + id);\n"
				"  return o;\n"
				"}\n", "main", "vs_5_0");
			writeBlob(dir / L"so_vs.cso", soVs.Get());

			std::ostringstream ini;
			ini << "[ResourceF13SoOut]\ntype=RWBuffer\nformat=R32_FLOAT\narray=16\n"
				<< "[ShaderOverrideSo]\nhash=" << std::hex << psColorHash
				<< "\nhandling=skip\nrun=CustomShaderF13So\n"
				<< "[CustomShaderF13So]\nvs=so_vs.cso\nps=null\nso_decl=0:TEXCOORD0.xyzw\n"
				<< "so0=ResourceF13SoOut\ndraw=3,0\n";
			loadIni(ini.str());

			ctx.Reset();
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoColor.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();

			ComPtr<ID3D12Resource> soBuf, soCounter;
			UINT64 soBytes = 0;
			D3D12_RESOURCE_STATES soState = D3D12_RESOURCE_STATE_COMMON;
			ParityRequire(DX12EnsureNamedStreamOutputBuffer(ctx.wrappedDevice.Get(), L"ResourceF13SoOut",
				soBuf, soCounter, soBytes, soState) && soBuf, "acquire ResourceF13SoOut");
			const auto words = ReadBufferUints(ctx, soBuf.Get(), soState, 12);
			auto asFloat = [&](size_t idx) {
				float f = 0.0f;
				std::memcpy(&f, &words[idx], sizeof(float));
				return f;
			};
			ParityRequire(asFloat(0) == 10.0f && asFloat(1) == 20.0f && asFloat(2) == 30.0f && asFloat(3) == 40.0f &&
				asFloat(4) == 11.0f && asFloat(8) == 12.0f && asFloat(11) == 42.0f,
				"F13 Stream Output (so0 + ps=null + so_decl) captures exact GPU vertices");
		}
	}

	// --- Subtest 4: Game PSO IniParams Root Signature Injection (Graphics & Compute ShaderFixes) ---
	{
		const auto psOrig = CompileHlsl("float4 main() : SV_Target { return float4(1, 0, 0, 1); }\n", "main", "ps_5_0");
		const auto csOrig = CompileHlsl(
			"RWStructuredBuffer<float4> outBuf : register(u0);\n"
			"[numthreads(1,1,1)] void main() { outBuf[0] = float4(1, 0, 0, 1); }\n", "main", "cs_5_0");
		const uint64_t psOrigHash = DX12ModHashShaderBytecode(psOrig->GetBufferPointer(), psOrig->GetBufferSize());
		const uint64_t csOrigHash = DX12ModHashShaderBytecode(csOrig->GetBufferPointer(), csOrig->GetBufferSize());

		// Write ShaderFixes replacements reading IniParams : register(t120) on game PSOs that DO NOT have t120!
		auto hexHash = [](uint64_t h) {
			char buf[32];
			std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
			return std::string(buf);
		};
		writeText(shaderFixesDir / (hexHash(psOrigHash) + "-ps_replace.txt"),
			"Texture1D<float4> IniParams : register(t120);\n"
			"float4 main() : SV_Target { return IniParams.Load(int2(0, 0)); }\n");
		writeText(shaderFixesDir / (hexHash(csOrigHash) + "-cs_replace.txt"),
			"Texture1D<float4> IniParams : register(t120);\n"
			"RWStructuredBuffer<float4> outBuf : register(u0);\n"
			"[numthreads(1,1,1)] void main() { outBuf[0] = IniParams.Load(int2(0, 0)); }\n");

		// Game graphics PSO with EMPTY root signature (0 params!)
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
		gpd.pRootSignature = emptyRs.Get();
		gpd.VS = { vsFs->GetBufferPointer(), vsFs->GetBufferSize() };
		gpd.PS = { psOrig->GetBufferPointer(), psOrig->GetBufferSize() };
		gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gpd.SampleMask = UINT_MAX;
		gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gpd.NumRenderTargets = 1;
		gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gpd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> gameGfxPso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&gameGfxPso)), "create gameGfxPso");

		// Game compute PSO with ONLY root UAV u0 (NO t120!)
		D3D12_ROOT_PARAMETER csParam{};
		csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		csParam.Descriptor = { 0, 0 };
		D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> csRsBlob;
		ParityCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, nullptr), "serialize csRs");
		ComPtr<ID3D12RootSignature> csRs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
			IID_PPV_ARGS(&csRs)), "create csRs");
		D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
		cpd.pRootSignature = csRs.Get();
		cpd.CS = { csOrig->GetBufferPointer(), csOrig->GetBufferSize() };
		ComPtr<ID3D12PipelineState> gameCsPso;
		ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&gameCsPso)), "create gameCsPso");

		const auto csOutBuf = makeBuffer(64, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() + "\n[Constants]\nx0=0.25\ny0=0.5\nz0=0.75\nw0=1.0\n");

		ctx.Reset();
		const float black[4] = { 0, 0, 0, 1 };
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(gameGfxPso.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetPipelineState(gameCsPso.Get());
		ctx.list->SetComputeRootUnorderedAccessView(0, csOutBuf->GetGPUVirtualAddress());
		ctx.list->Dispatch(1, 1, 1);
		ctx.SubmitAndWait();

		const auto gfxPx = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(nearByte(gfxPx[0], 64) && nearByte(gfxPx[1], 128) && nearByte(gfxPx[2], 191) && nearByte(gfxPx[3], 255),
			"F13 graphics ShaderFix IniParams root signature injection reads exact x0/y0/z0/w0");

		const auto csWords = ReadBufferUints(ctx, csOutBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4);
		float csFloats[4]{};
		std::memcpy(csFloats, csWords.data(), sizeof(csFloats));
		ParityRequire(csFloats[0] == 0.25f && csFloats[1] == 0.5f && csFloats[2] == 0.75f && csFloats[3] == 1.0f,
			"F13 compute ShaderFix IniParams root signature injection reads exact x0/y0/z0/w0");

		// Clean up ShaderFixes so later subtests don't interact with them
		std::filesystem::remove_all(shaderFixesDir);
	}

	// --- Subtest 5: Agility SDK Subobject 29 (SerializedRoot) Stream Parsing ---
	{
		F13SerializedRootStream stream{};
		stream.root.desc = { emptyRsBlob->GetBufferPointer(), emptyRsBlob->GetBufferSize() };
		stream.vs.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS;
		stream.vs.bc = { vsFs->GetBufferPointer(), vsFs->GetBufferSize() };
		stream.ps.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
		stream.ps.bc = { vsFs->GetBufferPointer(), vsFs->GetBufferSize() };
		stream.rts.formats.NumRenderTargets = 1;
		stream.rts.formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		const D3D12_PIPELINE_STATE_STREAM_DESC desc{ sizeof(stream), &stream };
		const dx12stream::Layout layout(&desc);
		ParityRequire(layout.complete && layout.offsets[dx12stream::SerializedRootSubobjectIndex] != 0,
			"F13 Agility SDK subobject 29 SerializedRoot parses cleanly");
		const auto readRoot = layout.Read(&stream, dx12stream::SerializedRoot);
		ParityRequire(readRoot.pSerializedBlob == emptyRsBlob->GetBufferPointer() &&
			readRoot.SerializedBlobSizeInBytes == emptyRsBlob->GetBufferSize(),
			"F13 subobject 29 SerializedRoot payload round-trips");
	}

	// --- Subtest 6: Compute Parity Gaps (Short-Tail Root CBV Blit, Component Inline Words, Unbounded Table Rebind, SM6.6 Dynamic Sampler) ---
	{
		// 6A: Short-tail Root CBV on unobserved default-heap state (20-byte buffer in COMMON)
		const auto shortCbvDefault = makeBuffer(20, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
		const auto shortCbvUpload = makeBuffer(20, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		{
			const uint32_t vals[5] = { 11u, 22u, 33u, 44u, 55u };
			void *p = nullptr;
			ParityCheckHr(shortCbvUpload->Map(0, nullptr, &p), "map shortCbvUpload");
			std::memcpy(p, vals, sizeof(vals));
			shortCbvUpload->Unmap(0, nullptr);
			ctx.Reset();
			ctx.list->CopyBufferRegion(shortCbvDefault.Get(), 0, shortCbvUpload.Get(), 0, sizeof(vals));
			ctx.SubmitAndWait(); // decays back to COMMON on GPU
		}
		const auto csGameShort = CompileHlsl(
			"cbuffer C : register(b0) { uint4 a; uint4 b; };\n"
			"RWStructuredBuffer<uint> outBuf : register(u0);\n"
			"[numthreads(1,1,1)] void main() { outBuf[0] = a.x; }\n", "main", "cs_5_0");
		const auto csCustomShort = CompileHlsl(
			"cbuffer C : register(b0) { uint4 a; uint4 b; };\n"
			"RWStructuredBuffer<uint> modOut : register(u1);\n"
			"[numthreads(1,1,1)] void main() {\n"
			"  modOut[0]=a.x; modOut[1]=a.y; modOut[2]=a.z; modOut[3]=a.w; modOut[4]=b.x; modOut[5]=b.y;\n"
			"}\n", "main", "cs_5_0");
		writeBlob(dir / L"cs_short_cbv.cso", csCustomShort.Get());

		D3D12_ROOT_PARAMETER shortParams[2]{};
		shortParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		shortParams[0].Descriptor = { 0, 0 };
		shortParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		shortParams[1].Descriptor = { 0, 0 };
		D3D12_ROOT_SIGNATURE_DESC shortRsDesc{ 2, shortParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> shortRsBlob;
		ParityCheckHr(D3D12SerializeRootSignature(&shortRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &shortRsBlob, nullptr), "serialize shortRs");
		ComPtr<ID3D12RootSignature> shortRs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, shortRsBlob->GetBufferPointer(), shortRsBlob->GetBufferSize(),
			IID_PPV_ARGS(&shortRs)), "create shortRs");
		D3D12_COMPUTE_PIPELINE_STATE_DESC shortPsoDesc{};
		shortPsoDesc.pRootSignature = shortRs.Get();
		shortPsoDesc.CS = { csGameShort->GetBufferPointer(), csGameShort->GetBufferSize() };
		ComPtr<ID3D12PipelineState> shortPso;
		ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&shortPsoDesc, IID_PPV_ARGS(&shortPso)), "create shortPso");
		const uint64_t shortCsHash = DX12ModHashShaderBytecode(csGameShort->GetBufferPointer(), csGameShort->GetBufferSize());
		const auto dummyGameUav = makeBuffer(64, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

		{
			std::ostringstream ini;
			ini << "[ResourceShortOut]\ntype=RWStructuredBuffer\nstride=4\narray=6\n"
				<< "[ShaderOverrideShortCbv]\nhash=" << std::hex << shortCsHash
				<< "\nrun=CustomShaderShortCbv\n"
				<< "[CustomShaderShortCbv]\ncs=cs_short_cbv.cso\ncs-u1=ResourceShortOut\ndispatch=1,1,1\n";
			loadIni(ini.str());

			ctx.Reset();
			ctx.list->SetComputeRootSignature(shortRs.Get());
			ctx.list->SetPipelineState(shortPso.Get());
			// Bind shortCbvDefault with NO barrier recorded on this command list (unobserved default-heap state!)
			ctx.list->SetComputeRootConstantBufferView(0, shortCbvDefault->GetGPUVirtualAddress());
			ctx.list->SetComputeRootUnorderedAccessView(1, dummyGameUav->GetGPUVirtualAddress());
			ctx.list->Dispatch(1, 1, 1);
			ctx.SubmitAndWait();

			const auto loaded = EnsureLoadedResourceForPreSkin(ctx.wrappedDevice.Get(), L"ResourceShortOut");
			ParityRequire(loaded && loaded->uavResource, "acquire ResourceShortOut");
			const auto w = ReadBufferUints(ctx, loaded->uavResource, loaded->uavState, 6);
			ParityRequire(w[0] == 11u && w[1] == 22u && w[2] == 33u && w[3] == 44u && w[4] == 55u && w[5] == 0u,
				"F13 short-tail root CBV with unobserved default-heap state copies exact words + zero padding via Root CBV blit");
		}

		// 6B: Component-level inline root constants (only word 0 written, shader reads v.x of uint4 v)
		{
			const auto csGameInline = CompileHlsl(
				"cbuffer C : register(b0) { uint4 v; };\n"
				"RWStructuredBuffer<uint> outBuf : register(u0);\n"
				"[numthreads(1,1,1)] void main() { outBuf[0] = v.x; }\n", "main", "cs_5_0");
			const auto csCustomInline = CompileHlsl(
				"cbuffer C : register(b0) { uint4 v; };\n"
				"RWStructuredBuffer<uint> modOut : register(u1);\n"
				"[numthreads(1,1,1)] void main() { modOut[0] = v.x + 1000u; }\n", "main", "cs_5_0");
			writeBlob(dir / L"cs_inline_comp.cso", csCustomInline.Get());

			D3D12_ROOT_PARAMETER inlParams[2]{};
			inlParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			inlParams[0].Constants = { 0, 0, 4 };
			inlParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			inlParams[1].Descriptor = { 0, 0 };
			D3D12_ROOT_SIGNATURE_DESC inlRsDesc{ 2, inlParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			ComPtr<ID3DBlob> inlRsBlob;
			ParityCheckHr(D3D12SerializeRootSignature(&inlRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &inlRsBlob, nullptr), "serialize inlRs");
			ComPtr<ID3D12RootSignature> inlRs;
			ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, inlRsBlob->GetBufferPointer(), inlRsBlob->GetBufferSize(),
				IID_PPV_ARGS(&inlRs)), "create inlRs");
			D3D12_COMPUTE_PIPELINE_STATE_DESC inlPsoDesc{};
			inlPsoDesc.pRootSignature = inlRs.Get();
			inlPsoDesc.CS = { csGameInline->GetBufferPointer(), csGameInline->GetBufferSize() };
			ComPtr<ID3D12PipelineState> inlPso;
			ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&inlPsoDesc, IID_PPV_ARGS(&inlPso)), "create inlPso");
			const uint64_t inlCsHash = DX12ModHashShaderBytecode(csGameInline->GetBufferPointer(), csGameInline->GetBufferSize());

			std::ostringstream ini;
			ini << "[ResourceInlineOut]\ntype=RWStructuredBuffer\nstride=4\narray=2\n"
				<< "[ShaderOverrideInlineComp]\nhash=" << std::hex << inlCsHash
				<< "\nrun=CustomShaderInlineComp\n"
				<< "[CustomShaderInlineComp]\ncs=cs_inline_comp.cso\ncs-u1=ResourceInlineOut\ndispatch=1,1,1\n";
			loadIni(ini.str());

			ctx.Reset();
			ctx.list->SetComputeRootSignature(inlRs.Get());
			ctx.list->SetPipelineState(inlPso.Get());
			// Only set word 0 (words 1..3 remain uninitialized!)
			ctx.list->SetComputeRoot32BitConstant(0, 777u, 0);
			ctx.list->SetComputeRootUnorderedAccessView(1, dummyGameUav->GetGPUVirtualAddress());
			ctx.list->Dispatch(1, 1, 1);
			ctx.SubmitAndWait();

			const auto loaded = EnsureLoadedResourceForPreSkin(ctx.wrappedDevice.Get(), L"ResourceInlineOut");
			ParityRequire(loaded && loaded->uavResource, "acquire ResourceInlineOut");
			const auto w = ReadBufferUints(ctx, loaded->uavResource, loaded->uavState, 1);
			ParityRequire(w[0] == 1777u,
				"F13 component-level inline root constant refinement allows inheriting v.x without writing v.yzw");
		}

		// 6C: Game CS Unbounded Descriptor Table Rebinding (NumDescriptors = UINT_MAX)
		{
			const auto csUnb = CompileHlsl(
				"StructuredBuffer<uint> a : register(t0);\n"
				"StructuredBuffer<uint> b : register(t1);\n"
				"RWStructuredBuffer<uint> outBuf : register(u0);\n"
				"[numthreads(1,1,1)] void main() { outBuf[0] = a[0] + b[0]; }\n", "main", "cs_5_0");
			D3D12_DESCRIPTOR_RANGE unbRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 0, 0 };
			D3D12_ROOT_PARAMETER unbParams[2]{};
			unbParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			unbParams[0].DescriptorTable = { 1, &unbRange };
			unbParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			unbParams[1].Descriptor = { 0, 0 };
			D3D12_ROOT_SIGNATURE_DESC unbRsDesc{ 2, unbParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			ComPtr<ID3DBlob> unbRsBlob;
			ParityCheckHr(D3D12SerializeRootSignature(&unbRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &unbRsBlob, nullptr), "serialize unbRs");
			ComPtr<ID3D12RootSignature> unbRs;
			ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, unbRsBlob->GetBufferPointer(), unbRsBlob->GetBufferSize(),
				IID_PPV_ARGS(&unbRs)), "create unbRs");
			D3D12_COMPUTE_PIPELINE_STATE_DESC unbPsoDesc{};
			unbPsoDesc.pRootSignature = unbRs.Get();
			unbPsoDesc.CS = { csUnb->GetBufferPointer(), csUnb->GetBufferSize() };
			ComPtr<ID3D12PipelineState> unbPso;
			ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&unbPsoDesc, IID_PPV_ARGS(&unbPso)), "create unbPso");
			const uint64_t unbCsHash = DX12ModHashShaderBytecode(csUnb->GetBufferPointer(), csUnb->GetBufferSize());

			auto buf10 = makeBuffer(16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			auto buf20 = makeBuffer(16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			{
				void *p = nullptr;
				ParityCheckHr(buf10->Map(0, nullptr, &p), "map buf10");
				uint32_t v = 10u; std::memcpy(p, &v, 4); buf10->Unmap(0, nullptr);
				ParityCheckHr(buf20->Map(0, nullptr, &p), "map buf20");
				v = 20u; std::memcpy(p, &v, 4); buf20->Unmap(0, nullptr);
			}
			D3D12_DESCRIPTOR_HEAP_DESC shDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			ComPtr<ID3D12DescriptorHeap> unbHeap;
			ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&shDesc, IID_PPV_ARGS(&unbHeap)), "create unbHeap");
			const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			D3D12_SHADER_RESOURCE_VIEW_DESC sbSrv{};
			sbSrv.Format = DXGI_FORMAT_UNKNOWN;
			sbSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			sbSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sbSrv.Buffer = { 0, 1, 4, D3D12_BUFFER_SRV_FLAG_NONE };
			const auto baseCpu = unbHeap->GetCPUDescriptorHandleForHeapStart();
			ctx.wrappedDevice->CreateShaderResourceView(buf10.Get(), &sbSrv, baseCpu);
			ctx.wrappedDevice->CreateShaderResourceView(buf20.Get(), &sbSrv, { baseCpu.ptr + inc });

			const auto unbOut = makeBuffer(16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			std::ostringstream ini;
			ini << "[ResourceVal99]\ntype=StructuredBuffer\nstride=4\ndata=R32_UINT 99\n"
				<< "[ShaderOverrideUnbCs]\nhash=" << std::hex << unbCsHash
				<< "\ncs-t1=ResourceVal99\n";
			loadIni(ini.str());

			ctx.Reset();
			ID3D12DescriptorHeap *heaps[1] = { unbHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetComputeRootSignature(unbRs.Get());
			ctx.list->SetPipelineState(unbPso.Get());
			ctx.list->SetComputeRootDescriptorTable(0, unbHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetComputeRootUnorderedAccessView(1, unbOut->GetGPUVirtualAddress());
			ctx.list->Dispatch(1, 1, 1);
			ctx.SubmitAndWait();

			const auto w = ReadBufferUints(ctx, unbOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 1);
			ParityRequire(w[0] == 109u, "F13 game CS unbounded descriptor table (UINT_MAX) rebinds t1=99 while preserving t0=10");
		}

		// 6D: SM6.6+ dynamic unbounded sampler array (createHandleFromBinding + DynamicTable)
		{
			const std::string dynHlsl =
				"Texture2D<float4> srcTex : register(t0);\n"
				"StructuredBuffer<uint> idxBuf : register(t1);\n"
				"SamplerState sampArr[] : register(s0);\n"
				"RWStructuredBuffer<float4> outBuf : register(u0);\n"
				"[numthreads(1,1,1)] void main() {\n"
				"  outBuf[0] = srcTex.SampleLevel(sampArr[idxBuf[0]], float2(0.5, 0.5), 0);\n"
				"}\n";
			const auto dynPath = dir / L"dyn_sampler_sm66.hlsl";
			writeText(dynPath, dynHlsl);
			std::wstring compErr;
			const auto dxilBc = Bunny::DX12CustomShaderCompile::CompileStageWithModel(dynPath.wstring(), 5, 6, &compErr);
			if (dxilBc && dxilBc.size > 0) {
				std::span<const uint8_t> dxilBytes(static_cast<const uint8_t *>(dxilBc.data), dxilBc.size);
				D3D12_SHADER_INPUT_BIND_DESC bindDesc{};
				bindDesc.Type = D3D_SIT_SAMPLER;
				bindDesc.BindPoint = 0;
				bindDesc.BindCount = 0; // unbounded
				bindDesc.uID = 0;
				std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
				std::vector<DX12ComputeSamplerSlot> slots;
				const auto res = DX12AppendStaticSamplerIndices(dxilBytes, bindDesc, ranges, slots);
				ParityRequire(res == DX12UnboundedSamplerResult::DynamicTable && ranges.size() == 1 &&
					ranges[0].NumDescriptors == UINT_MAX,
					"F13 SM6 dynamic unbounded sampler array resolves to DynamicTable");
			}
		}
	}

	// --- Subtest 7: Cross-Command-List GPU Indirect Arguments (List A Compute -> List B Draw & Present) ---
	{
		const auto csWriteArgs = CompileHlsl(
			"RWBuffer<uint> args : register(u0);\n"
			"[numthreads(1,1,1)] void main() { args[0] = 3; args[1] = 1; args[2] = 0; args[3] = 0; }\n",
			"main", "cs_5_0");
		const auto psTrigA = CompileHlsl("float4 main() : SV_Target { return float4(0.1, 0.1, 0.1, 1); }\n", "main", "ps_5_0");
		const auto psTrigB = CompileHlsl("float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1); }\n", "main", "ps_5_0");
		writeBlob(dir / L"cs_write_args.cso", csWriteArgs.Get());
		const uint64_t psTrigAHash = DX12ModHashShaderBytecode(psTrigA->GetBufferPointer(), psTrigA->GetBufferSize());
		const uint64_t psTrigBHash = DX12ModHashShaderBytecode(psTrigB->GetBufferPointer(), psTrigB->GetBufferSize());

		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = emptyRs.Get();
		pd.VS = { vsFs->GetBufferPointer(), vsFs->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		pd.PS = { psTrigA->GetBufferPointer(), psTrigA->GetBufferSize() };
		ComPtr<ID3D12PipelineState> psoTrigA, psoTrigB;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoTrigA)), "create psoTrigA");
		pd.PS = { psTrigB->GetBufferPointer(), psTrigB->GetBufferSize() };
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoTrigB)), "create psoTrigB");

		std::ostringstream ini;
		ini << "[ResourceF13CrossArgs]\ntype=RWBuffer\nformat=R32_UINT\narray=4\n"
			<< "[CustomShaderWriteArgs]\ncs=cs_write_args.cso\ncs-u0=ResourceF13CrossArgs\ndispatch=1,1,1\n"
			<< "[ShaderOverrideListA]\nhash=" << std::hex << psTrigAHash << "\nrun=CustomShaderWriteArgs\n"
			<< "[ShaderOverrideListB]\nhash=" << std::hex << psTrigBHash << "\nhandling=skip\ndrawinstancedindirect=ResourceF13CrossArgs,0\n";
		loadIni(ini.str());

		// List A writes GPU indirect args into persistent ResourceF13CrossArgs and submits.
		ctx.Reset();
		const float black[4] = { 0, 0, 0, 1 };
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetComputeRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoTrigA.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		// List B (completely separate command list, NO compute dispatch!) consumes ResourceF13CrossArgs!
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoTrigB.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto px = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		ParityRequire(px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255,
			"F13 cross-command-list GPU indirect arguments render green from List A UAV in List B");

		// Also verify Present overlay channel resolves GPU-written UAV buffer for cross-list indirect draw.
		auto *presentChannel = Bunny::DX12PresentOverlayChannel::ForDevice(ctx.nativeDevice.Get());
		ParityRequire(presentChannel != nullptr, "acquire Present overlay channel");
		Bunny::DX12PresentOverlayChannel::IndirectDraw presentInd{};
		ParityRequire(presentChannel->PrepareIndirectDraw(L"ResourceF13CrossArgs", 0, false, 0, false, presentInd) &&
			presentInd.signature != nullptr && presentInd.arguments != nullptr && presentInd.needsStateTransition,
			"F13 Present PrepareIndirectDraw resolves GPU-written UAV buffer across command lists");
		Bunny::DX12PresentOverlayChannel::ClearAll();
	}

	// --- Subtest 8: ExecuteIndirect Full Resource Operations (Graphics & Compute) ---
	{
		// 8A: Graphics ExecuteIndirect (ps-t0 override + post restore, and handling=skip)
		const auto psSample = CompileHlsl(
			"Texture2D<float4> tex0 : register(t0);\n"
			"float4 main() : SV_Target { return tex0.Load(int3(0, 0, 0)); }\n", "main", "ps_5_0");
		const uint64_t psSampleHash = DX12ModHashShaderBytecode(psSample->GetBufferPointer(), psSample->GetBufferSize());
		D3D12_DESCRIPTOR_RANGE gfxRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER gfxParam{};
		gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		gfxParam.DescriptorTable = { 1, &gfxRange };
		D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{ 1, &gfxParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		ComPtr<ID3DBlob> gfxRsBlob;
		ParityCheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, nullptr), "serialize gfxRs");
		ComPtr<ID3D12RootSignature> gfxRs;
		ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(),
			IID_PPV_ARGS(&gfxRs)), "create gfxRs");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = gfxRs.Get();
		pd.VS = { vsFs->GetBufferPointer(), vsFs->GetBufferSize() };
		pd.PS = { psSample->GetBufferPointer(), psSample->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> psoSample;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoSample)), "create psoSample");

		const auto redTex = makeTex2D(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
		const auto greenTex = makeTex2D(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
		fillTexSolid(redTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 255, 0, 0, 255);
		fillTexSolid(greenTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, 0, 255, 0, 255);
		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> gfxHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&gfxHeap)), "create gfxHeap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		ctx.wrappedDevice->CreateShaderResourceView(redTex.Get(), nullptr, gfxHeap->GetCPUDescriptorHandleForHeapStart());
		ctx.wrappedDevice->CreateShaderResourceView(greenTex.Get(), nullptr, { gfxHeap->GetCPUDescriptorHandleForHeapStart().ptr + inc });

		// Capture greenTex into ResourceF13Green via copy during a seed draw, or use a DDS/raw texture via ResourceCopy
		const auto psSeed = CompileHlsl("Texture2D<float4> tex0 : register(t0); float4 main() : SV_Target { return tex0.Load(int3(0,0,0)); }\n", "main", "ps_5_0");
		const auto psSeedAlt = CompileHlsl("Texture2D<float4> tex0 : register(t0); float4 main() : SV_Target { return tex0.Load(int3(0,0,0)) * 0.99; }\n", "main", "ps_5_0");
		const uint64_t psSeedHash = DX12ModHashShaderBytecode(psSeedAlt->GetBufferPointer(), psSeedAlt->GetBufferSize());
		pd.PS = { psSeedAlt->GetBufferPointer(), psSeedAlt->GetBufferSize() };
		ComPtr<ID3D12PipelineState> psoSeed;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&psoSeed)), "create psoSeed");

		D3D12_INDIRECT_ARGUMENT_DESC drawArgDesc{ D3D12_INDIRECT_ARGUMENT_TYPE_DRAW };
		D3D12_COMMAND_SIGNATURE_DESC drawSigDesc{ sizeof(D3D12_DRAW_ARGUMENTS), 1, &drawArgDesc, 0 };
		ComPtr<ID3D12CommandSignature> drawSig;
		ParityCheckHr(ctx.wrappedDevice->CreateCommandSignature(&drawSigDesc, nullptr, IID_PPV_ARGS(&drawSig)), "create drawSig");
		const auto drawArgBuf = makeBuffer(64, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		{
			D3D12_DRAW_ARGUMENTS da{ 3, 1, 0, 0 };
			void *p = nullptr;
			ParityCheckHr(drawArgBuf->Map(0, nullptr, &p), "map drawArgBuf");
			std::memcpy(p, &da, sizeof(da));
			drawArgBuf->Unmap(0, nullptr);
		}

		// 8A-1: ps-t0 override on ExecuteIndirect + restore
		{
			std::ostringstream ini;
			ini << "[ResourceF13Green]\n"
				<< "[ShaderOverrideSeed]\nhash=" << std::hex << psSeedHash << "\nResourceF13Green = copy ps-t0\n"
				<< "[ShaderOverrideIndDraw]\nhash=" << std::hex << psSampleHash << "\nif draw_type == 5\nps-t0 = ResourceF13Green\nendif\n";
			loadIni(ini.str());

			ctx.Reset();
			// Transition greenTex on the tracked command list so copy ps-t0 observes its exact state.
			D3D12_RESOURCE_BARRIER greenToSrv{};
			greenToSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			greenToSrv.Transition = { greenTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
			ctx.list->ResourceBarrier(1, &greenToSrv);
			const float black[4] = { 0, 0, 0, 1 };
			ID3D12DescriptorHeap *heaps[1] = { gfxHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			// Seed ResourceF13Green from greenTex
			ctx.list->SetPipelineState(psoSeed.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, { gfxHeap->GetGPUDescriptorHandleForHeapStart().ptr + inc });
			ctx.list->DrawInstanced(3, 1, 0, 0);
			// Bind redTex at t0, run ExecuteIndirect -> must render green to RT0
			ctx.list->SetPipelineState(psoSample.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gfxHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->ExecuteIndirect(drawSig.Get(), 1, drawArgBuf.Get(), 0, nullptr, 0);
			// Immediately run direct draw (draw_type != 5) into RT1 -> must see restored redTex!
			ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();

			const auto indPx = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
			const auto postPx = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
			ParityRequire(indPx[0] == 0 && indPx[1] == 255 && indPx[2] == 0 && indPx[3] == 255,
				"F13 ExecuteIndirect draw applies ps-t0 override (green)");
			ParityRequire(postPx[0] == 255 && postPx[1] == 0 && postPx[2] == 0 && postPx[3] == 255,
				"F13 ExecuteIndirect draw restores original ps-t0 (red) for subsequent draw");
		}

		// 8A-2: handling=skip on ExecuteIndirect draw
		{
			std::ostringstream ini;
			ini << "[ShaderOverrideIndSkip]\nhash=" << std::hex << psSampleHash << "\nhandling=skip\n";
			loadIni(ini.str());

			ctx.Reset();
			const float black[4] = { 0, 0, 0, 1 };
			ID3D12DescriptorHeap *heaps[1] = { gfxHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(gfxRs.Get());
			ctx.list->SetPipelineState(psoSample.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, gfxHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->ExecuteIndirect(drawSig.Get(), 1, drawArgBuf.Get(), 0, nullptr, 0);
			ctx.SubmitAndWait();

			const auto px = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
			ParityRequire(px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 255,
				"F13 ExecuteIndirect draw honors handling=skip");
		}

		// 8B: Compute ExecuteIndirect (cs-t0 override + post restore, and handling=skip)
		{
			const auto csInd = CompileHlsl(
				"StructuredBuffer<uint> src : register(t0);\n"
				"RWStructuredBuffer<uint> dst : register(u0);\n"
				"[numthreads(1,1,1)] void main() { dst[0] = src[0]; }\n", "main", "cs_5_0");
			const uint64_t csIndHash = DX12ModHashShaderBytecode(csInd->GetBufferPointer(), csInd->GetBufferSize());
			D3D12_DESCRIPTOR_RANGE csRanges[2]{
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 },
				{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 }
			};
			D3D12_ROOT_PARAMETER csTableParam{};
			csTableParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			csTableParam.DescriptorTable = { 2, csRanges };
			D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csTableParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			ComPtr<ID3DBlob> csRsBlob;
			ParityCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, nullptr), "serialize csIndRs");
			ComPtr<ID3D12RootSignature> csIndRs;
			ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
				IID_PPV_ARGS(&csIndRs)), "create csIndRs");
			D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
			cpd.pRootSignature = csIndRs.Get();
			cpd.CS = { csInd->GetBufferPointer(), csInd->GetBufferSize() };
			ComPtr<ID3D12PipelineState> csIndPso;
			ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csIndPso)), "create csIndPso");

			auto buf7 = makeBuffer(16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			{
				void *p = nullptr;
				ParityCheckHr(buf7->Map(0, nullptr, &p), "map buf7");
				uint32_t v = 7u; std::memcpy(p, &v, 4); buf7->Unmap(0, nullptr);
			}
			const auto outA = makeBuffer(16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto outB = makeBuffer(16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

			D3D12_DESCRIPTOR_HEAP_DESC csHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			ComPtr<ID3D12DescriptorHeap> csHeap;
			ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&csHeapDesc, IID_PPV_ARGS(&csHeap)), "create csHeap");
			D3D12_SHADER_RESOURCE_VIEW_DESC srvD{};
			srvD.Format = DXGI_FORMAT_UNKNOWN;
			srvD.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvD.Buffer = { 0, 1, 4, D3D12_BUFFER_SRV_FLAG_NONE };
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavD{};
			uavD.Format = DXGI_FORMAT_UNKNOWN;
			uavD.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			uavD.Buffer = { 0, 1, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE };
			const auto cBase = csHeap->GetCPUDescriptorHandleForHeapStart();
			ctx.wrappedDevice->CreateShaderResourceView(buf7.Get(), &srvD, cBase);
			ctx.wrappedDevice->CreateUnorderedAccessView(outA.Get(), nullptr, &uavD, { cBase.ptr + inc });
			ctx.wrappedDevice->CreateShaderResourceView(buf7.Get(), &srvD, { cBase.ptr + 2 * inc });
			ctx.wrappedDevice->CreateUnorderedAccessView(outB.Get(), nullptr, &uavD, { cBase.ptr + 3 * inc });

			D3D12_INDIRECT_ARGUMENT_DESC dispArgDesc{ D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH };
			D3D12_COMMAND_SIGNATURE_DESC dispSigDesc{ sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &dispArgDesc, 0 };
			ComPtr<ID3D12CommandSignature> dispSig;
			ParityCheckHr(ctx.wrappedDevice->CreateCommandSignature(&dispSigDesc, nullptr, IID_PPV_ARGS(&dispSig)), "create dispSig");
			const auto dispArgBuf = makeBuffer(64, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			{
				D3D12_DISPATCH_ARGUMENTS da{ 1, 1, 1 };
				void *p = nullptr;
				ParityCheckHr(dispArgBuf->Map(0, nullptr, &p), "map dispArgBuf");
				std::memcpy(p, &da, sizeof(da));
				dispArgBuf->Unmap(0, nullptr);
			}

			std::ostringstream ini;
			ini << "[ResourceIndVal77]\ntype=StructuredBuffer\nstride=4\ndata=R32_UINT 77\n"
				<< "[ShaderOverrideIndCs]\nhash=" << std::hex << csIndHash
				<< "\nif draw_type == 9\ncs-t0 = ResourceIndVal77\nendif\n";
			loadIni(ini.str());

			ctx.Reset();
			ID3D12DescriptorHeap *heaps[1] = { csHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetComputeRootSignature(csIndRs.Get());
			ctx.list->SetPipelineState(csIndPso.Get());
			ctx.list->SetComputeRootDescriptorTable(0, csHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->ExecuteIndirect(dispSig.Get(), 1, dispArgBuf.Get(), 0, nullptr, 0);
			ctx.list->SetComputeRootDescriptorTable(0, { csHeap->GetGPUDescriptorHandleForHeapStart().ptr + 2 * inc });
			ctx.list->Dispatch(1, 1, 1);
			ctx.SubmitAndWait();

			const auto wA = ReadBufferUints(ctx, outA.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 1);
			const auto wB = ReadBufferUints(ctx, outB.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 1);
			ParityRequire(wA[0] == 77u && wB[0] == 7u,
				"F13 ExecuteIndirect compute applies cs-t0 override (77) and restores original cs-t0 (7)");
		}
	}

	ParityRequire(ctx.debugErrorCount == 0, "F13 zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F13 CustomShader graphics/compute full parity, IniParams root injection & ExecuteIndirect resource ops");
}

void TestF14HuntingFullParity(ID3D12Device *device)
{
	ParityGpuContext ctx(device);
	const auto dir = CreateParityTempDir(L"dx12-f14-hunting-");
	const auto rootIni = dir / L"d3dx.ini";
	const auto shaderFixesDir = dir / L"ShaderFixes";
	std::filesystem::create_directories(shaderFixesDir);

	auto loadIni = [&](const std::string &text) {
		std::ofstream out(rootIni);
		out << text;
		out.close();
		ParityRequire(DX12ModRuntimeLoad(rootIni.c_str()), "F14 DX12ModRuntimeLoad");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12HotPathState::Update();
	};
	auto writeText = [](const std::filesystem::path &path, const std::string &text) {
		std::ofstream out(path);
		out << text;
		ParityRequire(out.good(), "F14 write text");
	};
	auto hexHash64 = [](uint64_t h) {
		char buf[32];
		std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
		return std::string(buf);
	};
	auto overlayText = []() {
		wchar_t buf[1024] = {};
		DX12HuntComposeOverlayText(buf, ARRAYSIZE(buf));
		return std::wstring(buf);
	};
	auto makeBuffer = [&](UINT64 bytes, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES initialState,
		D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
		D3D12_HEAP_PROPERTIES hp{ heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		d.Width = bytes;
		d.Height = 1;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		d.Flags = flags;
		ComPtr<ID3D12Resource> res;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initialState, nullptr,
			IID_PPV_ARGS(&res)), "F14 create buffer");
		return res;
	};
	auto makeRt = [&]() {
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d.Width = 4;
		d.Height = 4;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1;
		d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> res;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&res)), "F14 create RT");
		return res;
	};

	const auto rt0 = makeRt();
	const auto rt1 = makeRt();
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "F14 rtvHeap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv1{ rtv0.ptr + rtvInc };
	ctx.wrappedDevice->CreateRenderTargetView(rt0.Get(), nullptr, rtv0);
	ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rtv1);
	const D3D12_VIEWPORT vp4{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	const D3D12_RECT sc4{ 0, 0, 4, 4 };

	// Empty graphics root signature
	D3D12_ROOT_SIGNATURE_DESC emptyRsDesc{ 0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
	ComPtr<ID3DBlob> emptyRsBlob;
	ParityCheckHr(D3D12SerializeRootSignature(&emptyRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &emptyRsBlob, nullptr), "serialize emptyRs");
	ComPtr<ID3D12RootSignature> emptyRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, emptyRsBlob->GetBufferPointer(), emptyRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&emptyRs)), "create emptyRs");

	// Shaders for standard Red, Green, Regex-target, 5-stage tess+GS, and Compute
	const auto vsFs = CompileHlsl(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto psRed = CompileHlsl("float4 main() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n", "main", "ps_5_0");
	const auto psGreen = CompileHlsl("float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n", "main", "ps_5_0");
	const auto psRegexSrc = CompileHlsl("float4 main() : SV_Target { return float4(0.5, 0.25, 0.75, 1.0); }\n", "main", "ps_5_0");

	const auto vsPatch = CompileHlsl(
		"struct V { float4 pos : POSITION; };\n"
		"V main(uint id : SV_VertexID) { V o; o.pos = float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0); return o; }\n",
		"main", "vs_5_0");
	const auto hsPatch = CompileHlsl(
		"struct V { float4 pos : POSITION; };\n"
		"struct HSConst { float edge[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };\n"
		"HSConst PCF(InputPatch<V, 3> p) { HSConst c; c.edge[0]=1; c.edge[1]=1; c.edge[2]=1; c.inside=1; return c; }\n"
		"[domain(\"tri\")][partitioning(\"integer\")][outputtopology(\"triangle_cw\")][outputcontrolpoints(3)][patchconstantfunc(\"PCF\")]\n"
		"V main(InputPatch<V, 3> p, uint i : SV_OutputControlPointID) { return p[i]; }\n",
		"main", "hs_5_0");
	const auto dsPatch = CompileHlsl(
		"struct V { float4 pos : POSITION; };\n"
		"struct HSConst { float edge[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };\n"
		"[domain(\"tri\")] V main(HSConst c, float3 b : SV_DomainLocation, const OutputPatch<V, 3> p) {\n"
		"  V o; o.pos = p[0].pos * b.x + p[1].pos * b.y + p[2].pos * b.z; return o;\n"
		"}\n", "main", "ds_5_0");
	const auto gsPatch = CompileHlsl(
		"struct V { float4 pos : POSITION; };\n"
		"struct G { float4 pos : SV_Position; };\n"
		"[maxvertexcount(3)] void main(triangle V input[3], inout TriangleStream<G> s) {\n"
		"  for (int i = 0; i < 3; ++i) { G g; g.pos = input[i].pos; s.Append(g); }\n"
		"}\n", "main", "gs_5_0");
	const auto psCyan = CompileHlsl("float4 main() : SV_Target { return float4(0.0, 1.0, 1.0, 1.0); }\n", "main", "ps_5_0");

	const uint64_t psRedHash = DX12ModHashShaderBytecode(psRed->GetBufferPointer(), psRed->GetBufferSize());
	const uint64_t psGreenHash = DX12ModHashShaderBytecode(psGreen->GetBufferPointer(), psGreen->GetBufferSize());
	const uint64_t psRegexHash = DX12ModHashShaderBytecode(psRegexSrc->GetBufferPointer(), psRegexSrc->GetBufferSize());
	const uint64_t gsHash = DX12ModHashShaderBytecode(gsPatch->GetBufferPointer(), gsPatch->GetBufferSize());
	const uint64_t dsHash = DX12ModHashShaderBytecode(dsPatch->GetBufferPointer(), dsPatch->GetBufferSize());
	const uint64_t hsHash = DX12ModHashShaderBytecode(hsPatch->GetBufferPointer(), hsPatch->GetBufferSize());

	auto makeGfxPso = [&](ID3DBlob *vs, ID3DBlob *hs, ID3DBlob *ds, ID3DBlob *gs, ID3DBlob *ps,
		D3D12_PRIMITIVE_TOPOLOGY_TYPE topo, bool alphaBlend = false) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = emptyRs.Get();
		pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
		if (hs) pd.HS = { hs->GetBufferPointer(), hs->GetBufferSize() };
		if (ds) pd.DS = { ds->GetBufferPointer(), ds->GetBufferSize() };
		if (gs) pd.GS = { gs->GetBufferPointer(), gs->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		if (alphaBlend) {
			pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
			pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
			pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
			pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
			pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
			pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
			pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
		}
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = topo;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "F14 create gfx PSO");
		return pso;
	};

	const auto psoRed = makeGfxPso(vsFs.Get(), nullptr, nullptr, nullptr, psRed.Get(), D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, true);
	const auto psoGreen = makeGfxPso(vsFs.Get(), nullptr, nullptr, nullptr, psGreen.Get(), D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
	const auto psoRegex = makeGfxPso(vsFs.Get(), nullptr, nullptr, nullptr, psRegexSrc.Get(), D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
	const auto psoFive = makeGfxPso(vsPatch.Get(), hsPatch.Get(), dsPatch.Get(), gsPatch.Get(), psCyan.Get(), D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH);

	// Compute PSO writing 111u (replaced by ShaderFix writing 222u)
	const auto csOrig = CompileHlsl(
		"RWStructuredBuffer<uint> outBuf : register(u0);\n"
		"[numthreads(1,1,1)] void main() { outBuf[0] = 111u; }\n", "main", "cs_5_0");
	const uint64_t csOrigHash = DX12ModHashShaderBytecode(csOrig->GetBufferPointer(), csOrig->GetBufferSize());
	D3D12_ROOT_PARAMETER csParam{};
	csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	csParam.Descriptor = { 0, 0 };
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{ 1, &csParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ComPtr<ID3DBlob> csRsBlob;
	ParityCheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, nullptr), "serialize csRs");
	ComPtr<ID3D12RootSignature> csRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRs)), "create csRs");
	D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
	cpd.pRootSignature = csRs.Get();
	cpd.CS = { csOrig->GetBufferPointer(), csOrig->GetBufferSize() };
	ComPtr<ID3D12PipelineState> psoCs;
	ParityCheckHr(ctx.wrappedDevice->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&psoCs)), "create psoCs");
	const auto csOut = makeBuffer(64, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

	// Two distinct IBs and two distinct VBs (slot 0 and slot 1)
	auto makeUploadWith = [&](const void *data, UINT64 size) {
		auto buf = makeBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		void *p = nullptr;
		ParityCheckHr(buf->Map(0, nullptr, &p), "map upload");
		std::memcpy(p, data, static_cast<size_t>(size));
		buf->Unmap(0, nullptr);
		return buf;
	};
	const uint16_t idxA[4] = { 0, 1, 2, 0 };
	const uint32_t idxB[4] = { 2, 1, 0, 0 };
	const float vbDataA[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	const float vbDataB[16] = { 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24 };
	const auto ibA = makeUploadWith(idxA, sizeof(idxA));
	const auto ibB = makeUploadWith(idxB, sizeof(idxB));
	const auto vbA = makeUploadWith(vbDataA, sizeof(vbDataA));
	const auto vbB = makeUploadWith(vbDataB, sizeof(vbDataB));
	const D3D12_INDEX_BUFFER_VIEW ibvA{ ibA->GetGPUVirtualAddress(), 6, DXGI_FORMAT_R16_UINT };
	const D3D12_INDEX_BUFFER_VIEW ibvB{ ibB->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R32_UINT };
	const D3D12_VERTEX_BUFFER_VIEW vbvA{ vbA->GetGPUVirtualAddress(), 32, 16 };
	const D3D12_VERTEX_BUFFER_VIEW vbvB{ vbB->GetGPUVirtualAddress(), 64, 32 };

	// --- Subtest 1: Simultaneous Multi-Target Hunting (VS/PS/GS/DS/HS/CS/IB/VB/VB-Slot/RT) ---
	{
		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() +
			"\n[Hunting]\nhunting=1\nverbose_overlay=1\nmarking_mode=skip\n");
		DX12HuntResetSelection();

		// Activate all 9 categories simultaneously
		DX12HuntNextVS();
		DX12HuntNextPS();
		DX12HuntNextGS();
		DX12HuntNextDS();
		DX12HuntNextHS();
		DX12HuntNextCS();
		DX12HuntNextIB();
		DX12HuntNextVB();
		DX12HuntNextRT();

		// Record draws covering 5-stage tess+GS, standard draw, 2 IBs, 2 VB slots, 2 RTs, and compute
		ctx.Reset();
		const float black[4] = { 0, 0, 0, 1 };
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetIndexBuffer(&ibvA);
		const D3D12_VERTEX_BUFFER_VIEW vbsBoth[2] = { vbvA, vbvB };
		ctx.list->IASetVertexBuffers(0, 2, vbsBoth);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->SetPipelineState(psoFive.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
		ctx.list->IASetIndexBuffer(&ibvB);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		ctx.list->SetComputeRootSignature(csRs.Get());
		ctx.list->SetPipelineState(psoCs.Get());
		ctx.list->SetComputeRootUnorderedAccessView(0, csOut->GetGPUVirtualAddress());
		ctx.list->Dispatch(1, 1, 1);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();

		const std::wstring ov = overlayText();
		ParityRequire(ov.find(L"VS:1/") != std::wstring::npos && ov.find(L"PS:1/") != std::wstring::npos &&
			ov.find(L"CS:1/1") != std::wstring::npos && ov.find(L"IB:1/2") != std::wstring::npos &&
			ov.find(L"VB:1/2") != std::wstring::npos && ov.find(L"GS:1/1") != std::wstring::npos &&
			ov.find(L"DS:1/1") != std::wstring::npos && ov.find(L"HS:1/1") != std::wstring::npos &&
			ov.find(L"RT:1/2") != std::wstring::npos,
			"F14 simultaneous multi-target hunting populates and selects all 9 categories concurrently");
		wchar_t gsTok[32], dsTok[32], hsTok[32];
		swprintf_s(gsTok, L"GS %016llx", static_cast<unsigned long long>(gsHash));
		swprintf_s(dsTok, L"DS %016llx", static_cast<unsigned long long>(dsHash));
		swprintf_s(hsTok, L"HS %016llx", static_cast<unsigned long long>(hsHash));
		ParityRequire(ov.find(gsTok) != std::wstring::npos && ov.find(dsTok) != std::wstring::npos &&
			ov.find(hsTok) != std::wstring::npos,
			"F14 overlay displays armed GS/DS/HS hashes simultaneously");

		// Test VB Slot filtering: cycle to slot 0 (only vbvA) and slot 1 (only vbvB)
		DX12HuntResetSelection();
		DX12HuntNextVB();
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 2, vbsBoth);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();
		ParityRequire(overlayText().find(L"VB:1/2") != std::wstring::npos && DX12HuntGetSelectedVBSlot() == -1,
			"F14 VB hunting sees both slots when slot filter is -1");

		DX12HuntNextVBSlot(); // slot 0
		ParityRequire(DX12HuntGetSelectedVBSlot() == 0, "F14 next_vertexbuffer_slot selects slot 0");
		DX12HuntNextVB();
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 2, vbsBoth);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();
		ParityRequire(overlayText().find(L"VB:1/1[slot0]") != std::wstring::npos,
			"F14 VB slot 0 filter isolates slot 0 buffer only");

		// Test RenderTarget hunting: skip ONLY the selected RT while leaving the other RT untouched
		DX12HuntResetSelection();
		DX12HuntNextRT();
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();
		ParityRequire(overlayText().find(L"RT:1/2") != std::wstring::npos, "F14 RT hunting selects 1 of 2 RTs");

		// Draw again to both RTs: exactly one RT must be skipped (black) and the other rendered (red)
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxRt0 = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const auto pxRt1 = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		const bool rt0Red = (pxRt0[0] == 255 && pxRt0[1] == 0 && pxRt0[2] == 0);
		const bool rt1Red = (pxRt1[0] == 255 && pxRt1[1] == 0 && pxRt1[2] == 0);
		const bool rt0Black = (pxRt0[0] == 0 && pxRt0[1] == 0 && pxRt0[2] == 0);
		const bool rt1Black = (pxRt1[0] == 0 && pxRt1[1] == 0 && pxRt1[2] == 0);
		ParityRequire((rt0Black && rt1Red) || (rt1Black && rt0Red),
			"F14 RT hunting skips exclusively the selected render target while rendering the other");
		DX12HuntResetSelection();
	}

	// --- Subtest 2: marking_mode & next_marking_mode (skip/original/pink/mono/zero) on GPU ---
	{
		// Install blue ShaderFix for psRed and 222u ShaderFix for csOrig
		writeText(shaderFixesDir / (hexHash64(psRedHash) + "-ps_replace.txt"),
			"float4 main() : SV_Target { return float4(0.0, 0.0, 1.0, 1.0); }\n");
		writeText(shaderFixesDir / (hexHash64(csOrigHash) + "-cs_replace.txt"),
			"RWStructuredBuffer<uint> outBuf : register(u0);\n"
			"[numthreads(1,1,1)] void main() { outBuf[0] = 222u; }\n");

		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() +
			"\n[Hunting]\nhunting=1\nverbose_overlay=1\nmarking_mode=skip\nnext_marking_mode=VK_F20\n");
		DX12HuntResetSelection();
		DX12HuntNextPS();
		DX12HuntNextCS();

		auto runRedAndCs = [&]() {
			const float clearVal[4] = { 0.0f, 0.25f, 0.0f, 1.0f }; // dark green clear (0,64,0,255) distinguishes skip vs zero!
			ctx.Reset();
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv0, clearVal, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoRed.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.list->SetComputeRootSignature(csRs.Get());
			ctx.list->SetPipelineState(psoCs.Get());
			ctx.list->SetComputeRootUnorderedAccessView(0, csOut->GetGPUVirtualAddress());
			ctx.list->Dispatch(1, 1, 1);
			ctx.SubmitAndWait();
			DX12HuntOnPresent();
			return ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
		};

		// Warm up so PS and CS become visited & selected
		runRedAndCs();
		ParityRequire(overlayText().find(L"PS:1/1") != std::wstring::npos && overlayText().find(L"CS:1/1") != std::wstring::npos,
			"F14 PS and CS armed for marking_mode tests");

		// 2A: skip -> dark green clear (0,64,0,255) preserved, CS skipped (sentinel stays 999u)
		{
			auto zeroUpload = makeUploadWith("\xe7\x03\x00\x00", 4); // 999u
			ctx.Reset();
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition = { csOut.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST };
			ctx.list->ResourceBarrier(1, &toCopy);
			ctx.list->CopyBufferRegion(csOut.Get(), 0, zeroUpload.Get(), 0, 4);
			std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &toCopy);
			ctx.SubmitAndWait();
		}
		ParityRequire(DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Skip, "F14 initial marking_mode is skip");
		auto px = runRedAndCs();
		auto csVal = ReadBufferUints(ctx, csOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 1)[0];
		ParityRequire(px[0] == 0 && px[1] == 64 && px[2] == 0 && px[3] == 255 && csVal == 999u,
			"F14 marking_mode=skip suppresses both matched draw and compute dispatch");

		// 2B: cycle via next_marking_mode hotkey (VK_F20) -> original
		InterlockedExchange64(&DX12UiActions::PendingActions, 0);
		DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F20; }, 10000);
		ParityRequire(DX12UiActions::Consume() && DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Original,
			"F14 next_marking_mode cycles skip -> original");
		DX12UiActions::PollKeyboard([](int) { return false; }, 10100);
		px = runRedAndCs();
		csVal = ReadBufferUints(ctx, csOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 1)[0];
		ParityRequire(px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255 && csVal == 111u,
			"F14 marking_mode=original bypasses ShaderFix for both graphics (red) and compute (111u)");

		// 2C: cycle -> pink -> GPU renders magenta (255,0,255,255)
		DX12HuntNextMarkingMode();
		ParityRequire(DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Pink &&
			overlayText().find(L"Mode: pink") != std::wstring::npos, "F14 cycles to pink");
		px = runRedAndCs();
		ParityRequire(px[0] == 255 && px[1] == 0 && px[2] == 255 && px[3] == 255,
			"F14 marking_mode=pink renders bright magenta (255,0,255,255) on WARP GPU");

		// Reload with UNCHANGED marking_mode=skip in INI -> runtime pink mode must be preserved (DX11 parity)!
		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() +
			"\n[Hunting]\nhunting=1\nverbose_overlay=1\nmarking_mode=skip\nnext_marking_mode=VK_F20\n");
		ParityRequire(DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Pink,
			"F14 reload preserves cycled marking_mode when INI marking_mode is unchanged");
		// Re-arm PS after reload
		DX12HuntNextPS();
		runRedAndCs();

		// 2D: cycle -> mono -> renders modded blue (0,0,255,255) without skipping
		DX12HuntNextMarkingMode();
		ParityRequire(DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Mono &&
			overlayText().find(L"Mode: mono") != std::wstring::npos, "F14 cycles to mono");
		px = runRedAndCs();
		ParityRequire(px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255,
			"F14 marking_mode=mono renders draw cleanly without skipping");

		// 2E: cycle -> zero -> derived Zero PSO writes exact (0,0,0,0) (alpha=0 proves execution, not skip!)
		DX12HuntNextMarkingMode();
		ParityRequire(DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Zero &&
			overlayText().find(L"Mode: zero") != std::wstring::npos, "F14 cycles to zero");
		px = runRedAndCs();
		ParityRequire(px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 0,
			"F14 marking_mode=zero renders exact (0,0,0,0) via derived zero PSO on WARP GPU");

		// 2F: cycle wraps zero -> skip
		DX12HuntNextMarkingMode();
		ParityRequire(DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Skip, "F14 next_marking_mode wraps zero -> skip");
		DX12HuntResetSelection();
	}

	// --- Subtest 3: marking_actions (clipboard, hlsl, asm, regex, mono_snapshot, snapshot_if_pink) ---
	{
		// Clean ShaderFixes before mark dump tests
		std::filesystem::remove_all(shaderFixesDir);
		std::filesystem::create_directories(shaderFixesDir);

		// 3A: clipboard + hlsl writes ShaderFixes/<hash>-ps_replace.txt (with Original ASM comments)
		// and does not emit a conflicting .txt when HLSL compiles cleanly; clipboard + asm writes .txt.
		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() +
			"\n[Hunting]\nhunting=1\nmarking_mode=skip\nmarking_actions=clipboard hlsl asm\n");
		DX12HuntResetSelection();
		DX12HuntNextPS();
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();

		DX12HuntCopySelectedHash(HuntCopyTarget::PS);
		const std::string greenHex = hexHash64(psGreenHash);
		const std::wstring greenHexW(greenHex.begin(), greenHex.end());
		ParityRequire(DX12HuntGetLastMarkedHash() == greenHexW,
			"F14 marking_actions=clipboard records exact PS hash");
		const auto asmPath = shaderFixesDir / (greenHex + "-ps.txt");
		const auto hlslPath = shaderFixesDir / (greenHex + "-ps_replace.txt");
		ParityRequire(std::filesystem::exists(hlslPath) && std::filesystem::file_size(hlslPath) > 0,
			"F14 marking_actions=hlsl decompiles DXBC to ShaderFixes/<hash>-ps_replace.txt");
		ParityRequire(!std::filesystem::exists(asmPath),
			"F14 marking_actions=hlsl asm keeps only _replace.txt when HLSL compiles cleanly (no self-conflict)");

		// Verify marking_actions=clipboard asm writes ShaderFixes/<hash>-ps.txt cleanly.
		std::filesystem::remove(hlslPath);
		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() +
			"\n[Hunting]\nhunting=1\nmarking_mode=skip\nmarking_actions=clipboard asm\n");
		DX12HuntResetSelection();
		DX12HuntNextPS();
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();
		DX12HuntCopySelectedHash(HuntCopyTarget::PS);
		ParityRequire(std::filesystem::exists(asmPath) && std::filesystem::file_size(asmPath) > 0,
			"F14 marking_actions=asm writes ShaderFixes/<hash>-ps.txt");

		// 3B: regex marking action writes regex-patched ASM
		std::filesystem::remove_all(shaderFixesDir);
		std::filesystem::create_directories(shaderFixesDir);
		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() +
			"\n[Hunting]\nhunting=1\nmarking_mode=skip\nmarking_actions=regex asm\n"
			"[ShaderRegexF14Mark]\nshader_model=ps_5_0\n"
			"[ShaderRegexF14Mark.Pattern]\nmov (o0\\.xyzw), l\\(0\\.500000,0\\.250000,0\\.750000,1\\.000000\\)\n"
			"[ShaderRegexF14Mark.Pattern.Replace]\nmov $1, l(0.125000,0.875000,0.500000,1.000000)\n");
		DX12HuntResetSelection();
		DX12HuntNextPS();
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRegex.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();

		DX12HuntCopySelectedHash(HuntCopyTarget::PS);
		const auto regexDumpPath = shaderFixesDir / (hexHash64(psRegexHash) + "-ps.txt");
		ParityRequire(std::filesystem::exists(regexDumpPath), "F14 marking_actions=regex writes patched ASM file");
		std::ifstream regIn(regexDumpPath);
		const std::string regText((std::istreambuf_iterator<char>(regIn)), std::istreambuf_iterator<char>());
		ParityRequire(regText.find("0.125") != std::string::npos && regText.find("0.875") != std::string::npos,
			"F14 marking_actions=regex exports regex-patched shader instructions");

		// 3C: mono_snapshot + snapshot_if_pink on real WARP composition swapchain
		loadIni("[Rendering]\noverride_directory=" + shaderFixesDir.string() +
			"\n[Hunting]\nhunting=1\nmarking_mode=skip\nmarking_actions=mono_snapshot snapshot_if_pink\n");
		DX12HuntResetSelection();
		DX12HuntNextPS();
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		DX12HuntOnPresent();

		DX12HuntCopySelectedHash(HuntCopyTarget::PS);
		ParityRequire(!DX12HuntHasPendingSnapshot(),
			"F14 snapshot_if_pink suppresses mono_snapshot when marking_mode != pink");

		DX12HuntSetMarkingMode(DX12HuntMarkingMode::Pink);
		DX12HuntCopySelectedHash(HuntCopyTarget::PS);
		ParityRequire(DX12HuntHasPendingSnapshot(),
			"F14 mono_snapshot arms snapshot when marking_mode == pink");

		ComPtr<IDXGIFactory4> factory;
		ParityCheckHr(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "create DXGI factory for snapshot");
		ComPtr<IDXGIFactory4> wrappedFactory = factory;
		void *factoryPtr = wrappedFactory.Detach();
		ParityRequire(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &factoryPtr), "wrap DXGI factory");
		wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(factoryPtr));

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = scDesc.Height = 64;
		scDesc.BufferCount = 2;
		scDesc.SampleDesc.Count = 1;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		ComPtr<IDXGISwapChain1> swapChain;
		ParityCheckHr(wrappedFactory->CreateSwapChainForComposition(ctx.queue.Get(), &scDesc, nullptr, &swapChain),
			"create composition swapchain");
		ParityCheckHr(swapChain->Present(0, 0), "Present triggers mono_snapshot capture");
		// Drain the direct queue before releasing the swapchain so overlay compose work completes cleanly.
		++ctx.fenceValue;
		ParityCheckHr(ctx.queue->Signal(ctx.fence.Get(), ctx.fenceValue), "signal queue after snapshot Present");
		if (ctx.fence->GetCompletedValue() < ctx.fenceValue) {
			ParityCheckHr(ctx.fence->SetEventOnCompletion(ctx.fenceValue, ctx.fenceEvent), "wait snapshot Present");
			ParityRequire(WaitForSingleObject(ctx.fenceEvent, 15000) == WAIT_OBJECT_0, "snapshot Present GPU drain");
		}
		ctx.DumpDebugMessages();
		ParityRequire(!DX12HuntHasPendingSnapshot(), "F14 snapshot cleared after Present");
		const auto jpgPath = shaderFixesDir / (greenHex + "-ps.jpg");
		ParityRequire(std::filesystem::exists(jpgPath) && std::filesystem::file_size(jpgPath) > 32,
			"F14 mono_snapshot writes valid JPEG file on Present");
		{
			std::ifstream jf(jpgPath, std::ios::binary);
			unsigned char hdr[2]{};
			jf.read(reinterpret_cast<char *>(hdr), 2);
			ParityRequire(hdr[0] == 0xFF && hdr[1] == 0xD8, "F14 mono_snapshot output has valid JPEG SOI header");
		}
		DX12HuntResetSelection();
	}

	// --- Subtest 4 & 5: show_original Hold Key + reload_fixes Hotkey ---
	{
		std::filesystem::remove_all(shaderFixesDir);
		std::filesystem::create_directories(shaderFixesDir);
		writeText(shaderFixesDir / (hexHash64(psRedHash) + "-ps_replace.txt"),
			"float4 main() : SV_Target { return float4(0.0, 0.0, 1.0, 1.0); }\n");
		writeText(shaderFixesDir / (hexHash64(csOrigHash) + "-cs_replace.txt"),
			"RWStructuredBuffer<uint> outBuf : register(u0);\n"
			"[numthreads(1,1,1)] void main() { outBuf[0] = 222u; }\n");

		std::ostringstream ini;
		ini << "[Rendering]\noverride_directory=" << shaderFixesDir.string() << "\n"
			<< "[Constants]\nglobal $keep_me = 1\n"
			<< "[Hunting]\nhunting=2\nshow_original=VK_F21\nreload_fixes=VK_F22\n"
			<< "[ShaderOverrideSkipGreen]\nhash=" << std::hex << psGreenHash << "\nhandling=skip\n";
		loadIni(ini.str());
		MigotoCommandVmUtils::SetGlobal(L"$keep_me", 42.0);

		auto renderBothAndCs = [&](std::array<uint8_t, 4> &outPx0, std::array<uint8_t, 4> &outPx1, uint32_t &outCs) {
			const float black[4] = { 0, 0, 0, 1 };
			ctx.Reset();
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoRed.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);

			ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
			ctx.list->SetPipelineState(psoGreen.Get());
			ctx.list->DrawInstanced(3, 1, 0, 0);

			ctx.list->SetComputeRootSignature(csRs.Get());
			ctx.list->SetPipelineState(psoCs.Get());
			ctx.list->SetComputeRootUnorderedAccessView(0, csOut->GetGPUVirtualAddress());
			ctx.list->Dispatch(1, 1, 1);
			ctx.SubmitAndWait();
			outPx0 = ReadTexturePixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
			outPx1 = ReadTexturePixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 1);
			outCs = ReadBufferUints(ctx, csOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 1)[0];
		};

		std::array<uint8_t, 4> px0{}, px1{};
		uint32_t csVal = 0;

		// Normal modded state: rt0=blue (ShaderFix), rt1=black (handling=skip), cs=222u (ShaderFix)
		renderBothAndCs(px0, px1, csVal);
		ParityRequire(px0[2] == 255 && px0[0] == 0 && px1[1] == 0 && csVal == 222u,
			"F14 baseline modded state applies ShaderFixes and ShaderOverride skip");

		// Press & hold show_original (VK_F21)
		InterlockedExchange64(&DX12UiActions::PendingActions, 0);
		DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F21; }, 20000);
		ParityRequire(DX12UiActions::Consume() && DX12HuntIsShowingOriginal(),
			"F14 holding show_original activates original-rendering mode");
		renderBothAndCs(px0, px1, csVal);
		ParityRequire(px0[0] == 255 && px0[2] == 0 && px1[1] == 255 && csVal == 111u,
			"F14 show_original bypasses graphics ShaderFix (red), ShaderOverride skip (green) and compute ShaderFix (111u)");

		// Release show_original (VK_F21)
		DX12UiActions::PollKeyboard([](int) { return false; }, 20100);
		ParityRequire(DX12UiActions::Consume() && !DX12HuntIsShowingOriginal(),
			"F14 releasing show_original restores modded mode");
		renderBothAndCs(px0, px1, csVal);
		ParityRequire(px0[2] == 255 && px0[0] == 0 && px1[1] == 0 && csVal == 222u,
			"F14 releasing show_original immediately re-applies ShaderFixes and overrides");

		// Subtest 5: modify ShaderFix on disk (blue -> yellow) and trigger reload_fixes (VK_F22)
		writeText(shaderFixesDir / (hexHash64(psRedHash) + "-ps_replace.txt"),
			"float4 main() : SV_Target { return float4(1.0, 1.0, 0.0, 1.0); }\n");
		DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F22; }, 20200);
		ParityRequire(DX12UiActions::Consume(), "F14 reload_fixes hotkey consumed");
		DX12UiActions::PollKeyboard([](int) { return false; }, 20300);

		renderBothAndCs(px0, px1, csVal);
		ParityRequire(px0[0] == 255 && px0[1] == 255 && px0[2] == 0 && px0[3] == 255,
			"F14 reload_fixes hot-reloads modified ShaderFix (yellow) on GPU");
		std::unordered_map<std::wstring, double> globals;
		MigotoCommandVmUtils::CopyGlobals(&globals);
		const auto keepIt = globals.find(L"$keep_me");
		ParityRequire(keepIt != globals.end() && keepIt->second == 42.0,
			"F14 reload_fixes preserves [Constants] runtime global variables without full INI reload");
	}

	DX12HuntSetShowOriginal(false);
	DX12HuntApplyConfiguration(HUNTING_MODE_DISABLED);
	DX12ModClearHuntMarkingPipelines();
	ParityRequire(ctx.debugErrorCount == 0, "F14 zero D3D12 Debug Layer errors");
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F14 Hunting full parity (multi-target VS/PS/GS/DS/HS/CS/IB/VB/VB-Slot/RT, marking_mode, marking_actions, show_original, reload_fixes)");
}

void TestF15FrameAnalysisFullParity(ID3D12Device *device)
{
	using namespace Bunny;
	const auto dir = CreateParityTempDir(L"dx12_f15_frame_analysis_");
	const auto iniPath = dir / L"d3dx.ini";
	const auto captureRoot = dir / L"captures";
	std::filesystem::create_directories(captureRoot);

	ParityGpuContext ctx(device);

	const auto readBytes = [](const std::filesystem::path &path) {
		std::ifstream f(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(f), {});
	};
	const auto listFiles = [](const std::filesystem::path &folder, const std::wstring &prefix, const std::wstring &ext) {
		std::vector<std::filesystem::path> out;
		if (!std::filesystem::exists(folder))
			return out;
		for (const auto &entry : std::filesystem::directory_iterator(folder)) {
			if (!entry.is_regular_file())
				continue;
			const auto name = IniDocumentText::ToLower(entry.path().filename().wstring());
			if (!prefix.empty() && !name.starts_with(prefix))
				continue;
			if (!ext.empty() && IniDocumentText::ToLower(entry.path().extension().wstring()) != ext)
				continue;
			out.push_back(entry.path());
		}
		std::sort(out.begin(), out.end());
		return out;
	};
	const auto reloadIni = [&](const std::string &text) {
		std::ofstream(iniPath) << text;
		ParityRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"F15 reload d3dx.ini");
		DX12ModRefreshRuntimeStateAfterReload();
	};

	const D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
	const D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
	const auto makeBufDesc = [](UINT64 width) {
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		d.Width = width;
		d.Height = 1;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		return d;
	};
	const auto makeTex2dDesc = [](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) {
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d.Width = w;
		d.Height = h;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		d.Flags = flags;
		return d;
	};

	// Shared shaders & pipelines
	const auto vsFullBlob = CompileHlsl(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };\n"
		"  return float4(p[id % 3], 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto vsLeftFullYBlob = CompileHlsl(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1, -1), float2(-1, 1), float2(0, -1) };\n"
		"  return float4(p[id % 3], 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto vsRightFullYBlob = CompileHlsl(
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(0, -1), float2(0, 0), float2(1, -1) };\n"
		"  return float4(p[id % 3], 0.5, 1.0);\n"
		"}\n", "main", "vs_5_0");
	const auto psGreenBlob = CompileHlsl("float4 main() : SV_Target { return float4(0, 1, 0, 1); }\n", "main", "ps_5_0");
	const auto psBlueBlob = CompileHlsl("float4 main() : SV_Target { return float4(0, 0, 1, 1); }\n", "main", "ps_5_0");
	const auto psSampleExtBlob = CompileHlsl(
		"Texture2D t0 : register(t0);\n"
		"Texture2D t1 : register(t1);\n"
		"cbuffer cb0 : register(b0) { float4 c0; };\n"
		"float4 main() : SV_Target {\n"
		"  return t0.Load(int3(0,0,0)) * 0.25 + t1.Load(int3(0,0,0)) * 0.25 + c0 * 0.5;\n"
		"}\n", "main", "ps_5_0");

	const uint64_t psGreenHash = DX12ModHashShaderBytecode(psGreenBlob->GetBufferPointer(), psGreenBlob->GetBufferSize());
	const uint64_t psSampleExtHash = DX12ModHashShaderBytecode(psSampleExtBlob->GetBufferPointer(), psSampleExtBlob->GetBufferSize());

	// Root signature: [0]=SRV table(t0..t1), [1]=Root CBV(b0)
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 2;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER rp[2]{};
	rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[0].DescriptorTable = { 1, &srvRange };
	rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rp[1].Descriptor = { 0, 0 };
	rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.NumParameters = 2;
	rsDesc.pParameters = rp;
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	ParityCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "F15 serialize RS");
	ComPtr<ID3D12RootSignature> gfxRs;
	ParityCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRs)),
		"F15 create RS");

	const auto makePso = [&](ID3DBlob *vs, ID3DBlob *ps, DXGI_FORMAT dsvFmt) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = gfxRs.Get();
		pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pd.SampleMask = UINT_MAX;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = 1;
		pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.DSVFormat = dsvFmt;
		pd.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> pso;
		ParityCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "F15 create PSO");
		return pso;
	};
	const auto psoGreen = makePso(vsFullBlob.Get(), psGreenBlob.Get(), DXGI_FORMAT_UNKNOWN);
	const auto psoGreenLeft = makePso(vsLeftFullYBlob.Get(), psGreenBlob.Get(), DXGI_FORMAT_UNKNOWN);
	const auto psoBlueRight = makePso(vsRightFullYBlob.Get(), psBlueBlob.Get(), DXGI_FORMAT_UNKNOWN);
	const auto psoSampleExt = makePso(vsFullBlob.Get(), psSampleExtBlob.Get(), DXGI_FORMAT_D32_FLOAT);

	// -----------------------------------------------------------------------
	// Subtest 1: Full analyse_options tokens
	//   1A: dump_on_unmap + dump_on_update (WriteToSubresource + CopyBufferRegion)
	//   1B: clear_rt (clears once per session, does NOT re-clear on 2nd draw)
	//   1C: dump_indirect (ExecuteIndirect args + count buffer readback)
	//   1D: hold (multi-frame capture while analyse_frame held, <frameNo>. prefix)
	//   1E: jpg / jpg_dds / share_dupes / symlink / filename_reg / filename_handle
	// -----------------------------------------------------------------------
	{
		// 1A: dump_on_unmap + dump_on_update
		reloadIni("[Hunting]\nhunting = 1\nanalyse_options = dump_on_unmap dump_on_update buf dds\n");
		const auto cap1A = captureRoot / L"cap1A";
		wchar_t capDir[MAX_PATH] = {};
		UINT64 capId = 0;
		ParityRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(cap1A.c_str()), "F15 1A begin audit dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		ParityRequire(DX12FrameAnalysisState::GetPath(capDir, MAX_PATH, &capId), "F15 1A get path");
		DX12CaptureLedger::BeginCapture(101);
		const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();

		// Map/Unmap upload buffer
		const auto buf64 = makeBufDesc(64);
		ComPtr<ID3D12Resource> unmapBuf;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &buf64,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&unmapBuf)), "F15 1A unmapBuf");
		const std::array<uint32_t, 4> unmapSentinel{ 0xDEADBEEFu, 0xCAFEBABEu, 0x11223344u, 0x55667788u };
		{
			void *p = nullptr;
			ParityCheckHr(unmapBuf->Map(0, nullptr, &p), "F15 1A map");
			std::memcpy(p, unmapSentinel.data(), sizeof(unmapSentinel));
			const D3D12_RANGE written{ 0, sizeof(unmapSentinel) };
			unmapBuf->Unmap(0, &written);
		}
		const auto unmapFiles = listFiles(cap1A, L"unmap-", L".buf");
		ParityRequire(!unmapFiles.empty(), "F15 1A dump_on_unmap emitted unmap-*.buf");
		const auto unmapBytes = readBytes(unmapFiles.front());
		ParityRequire(unmapBytes.size() == sizeof(unmapSentinel) &&
			std::memcmp(unmapBytes.data(), unmapSentinel.data(), sizeof(unmapSentinel)) == 0,
			"F15 1A dump_on_unmap captured exact written bytes");

		// WriteToSubresource on custom CPU-accessible L0 Texture2D + CopyBufferRegion GPU readback
		D3D12_HEAP_PROPERTIES customCpuHeap{};
		customCpuHeap.Type = D3D12_HEAP_TYPE_CUSTOM;
		customCpuHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
		customCpuHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
		customCpuHeap.CreationNodeMask = 1;
		customCpuHeap.VisibleNodeMask = 1;
		const auto texUpdateDesc = makeTex2dDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
		ComPtr<ID3D12Resource> writeSubTex;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&customCpuHeap, D3D12_HEAP_FLAG_NONE, &texUpdateDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&writeSubTex)), "F15 1A writeSubTex");
		std::array<uint32_t, 16> texPixels{};
		texPixels.fill(0xFF00CC44u);
		const D3D12_RANGE emptyRead{ 0, 0 };
		ParityCheckHr(writeSubTex->Map(0, &emptyRead, nullptr), "F15 1A Map before WriteToSubresource");
		ParityCheckHr(writeSubTex->WriteToSubresource(0, nullptr, texPixels.data(), 16, 64),
			"F15 1A WriteToSubresource");
		writeSubTex->Unmap(0, nullptr);

		ComPtr<ID3D12Resource> srcCopyBuf, dstCopyBuf;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &buf64,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&srcCopyBuf)), "F15 1A srcCopyBuf");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &buf64,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dstCopyBuf)), "F15 1A dstCopyBuf");
		const std::array<uint32_t, 4> copySentinel{ 0xAABBCCDDu, 0x13579BDFu, 0x2468ACE0u, 0xFEDCBA98u };
		{
			void *p = nullptr;
			ParityCheckHr(srcCopyBuf->Map(0, nullptr, &p), "F15 1A map srcCopyBuf");
			std::memcpy(p, copySentinel.data(), sizeof(copySentinel));
			srcCopyBuf->Unmap(0, nullptr);
		}
		ctx.Reset();
		ctx.list->CopyBufferRegion(dstCopyBuf.Get(), 0, srcCopyBuf.Get(), 0, sizeof(copySentinel));
		ctx.SubmitAndWait();
		DX12ReadbackPublishReady();

		ParityRequire(DX12FrameAnalysis::EndCapture(capId) == capId, "F15 1A end capture");
		DX12FrameAnalysis::FinishCommandReadbacks(capDir, capId);
		DX12FrameAnalysis::End(capId);
		DX12CaptureLedger::EndCapture(ledgerId, capId);
		DX12CaptureLedger::Clear(ledgerId);

		const auto updateDdsFiles = listFiles(cap1A, L"update-", L".dds");
		const auto updateBufFiles = listFiles(cap1A, L"update-", L".buf");
		const bool sawWriteSubTex = !updateDdsFiles.empty() && readBytes(updateDdsFiles.front()).starts_with("DDS ");
		bool sawCopyBuf = false;
		for (const auto &p : updateBufFiles) {
			const auto b = readBytes(p);
			if (b.size() == sizeof(copySentinel) && std::memcmp(b.data(), copySentinel.data(), sizeof(copySentinel)) == 0)
				sawCopyBuf = true;
		}
		ParityRequire(sawWriteSubTex && sawCopyBuf,
			"F15 1A dump_on_update captured both WriteToSubresource Texture2D (.dds) and CopyBufferRegion (.buf) payloads");
	}

	{
		// 1B: clear_rt clears unseen bound RT once per session, does not re-clear on 2nd draw
		reloadIni("[Hunting]\nhunting = 1\nanalyse_options = clear_rt\n");
		const auto rtDesc = makeTex2dDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		ComPtr<ID3D12Resource> rtClear;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtClear)), "F15 1B rtClear");
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "F15 1B rtvHeap");
		const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtClear.Get(), nullptr, rtvH);

		// Pre-fill RT with RED before capture starts
		const float red[4] = { 1, 0, 0, 1 };
		const D3D12_VIEWPORT vp4{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc4{ 0, 0, 4, 4 };
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtvH, red, 0, nullptr);
		ctx.SubmitAndWait();

		const auto cap1B = captureRoot / L"cap1B";
		wchar_t capDir[MAX_PATH] = {};
		UINT64 capId = 0;
		ParityRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(cap1B.c_str()), "F15 1B begin audit dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		ParityRequire(DX12FrameAnalysisState::GetPath(capDir, MAX_PATH, &capId), "F15 1B get path");
		DX12CaptureLedger::BeginCapture(102);
		const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();

		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		// Draw 1: left half GREEN -> clear_rt clears RED to (0,0,0,0) first
		ctx.list->SetPipelineState(psoGreenLeft.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		// Draw 2: right half BLUE -> must NOT re-clear left half GREEN!
		ctx.list->SetPipelineState(psoBlueRight.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		ParityRequire(DX12FrameAnalysis::EndCapture(capId) == capId, "F15 1B end capture");
		DX12FrameAnalysis::End(capId);
		DX12CaptureLedger::EndCapture(ledgerId, capId);
		DX12CaptureLedger::Clear(ledgerId);

		const auto pxLeft = ReadTexturePixel(ctx, rtClear.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 3);
		const auto pxRight = ReadTexturePixel(ctx, rtClear.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 2, 3);
		const auto pxTopRight = ReadTexturePixel(ctx, rtClear.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 3, 0);
		ParityRequire(pxLeft[0] == 0 && pxLeft[1] == 255 && pxLeft[2] == 0 &&
			pxRight[0] == 0 && pxRight[1] == 0 && pxRight[2] == 255 &&
			pxTopRight[0] == 0 && pxTopRight[1] == 0 && pxTopRight[2] == 0 && pxTopRight[3] == 0,
			"F15 1B clear_rt cleared pre-existing RED to transparent black once without wiping Draw 1 on Draw 2");
	}

	{
		// 1C: dump_indirect dumps ExecuteIndirect args and count buffers
		reloadIni("[Hunting]\nhunting = 1\nanalyse_options = dump_indirect buf txt\n");
		D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
		argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
		D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
		sigDesc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
		sigDesc.NumArgumentDescs = 1;
		sigDesc.pArgumentDescs = &argDesc;
		ComPtr<ID3D12CommandSignature> cmdSig;
		ParityCheckHr(ctx.wrappedDevice->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&cmdSig)), "F15 1C cmdSig");

		const auto buf64 = makeBufDesc(64);
		ComPtr<ID3D12Resource> argBuf, cntBuf;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &buf64,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&argBuf)), "F15 1C argBuf");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &buf64,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cntBuf)), "F15 1C cntBuf");
		const D3D12_DRAW_ARGUMENTS drawArgs{ 3u, 1u, 0u, 0u };
		const UINT drawCount = 1u;
		{
			void *p = nullptr;
			ParityCheckHr(argBuf->Map(0, nullptr, &p), "F15 1C map argBuf");
			std::memcpy(p, &drawArgs, sizeof(drawArgs));
			argBuf->Unmap(0, nullptr);
			ParityCheckHr(cntBuf->Map(0, nullptr, &p), "F15 1C map cntBuf");
			std::memcpy(p, &drawCount, sizeof(drawCount));
			cntBuf->Unmap(0, nullptr);
		}
		const auto rtDesc = makeTex2dDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		ComPtr<ID3D12Resource> rtInd;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtInd)), "F15 1C rtInd");
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "F15 1C rtvHeap");
		const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtInd.Get(), nullptr, rtvH);

		const auto cap1C = captureRoot / L"cap1C";
		wchar_t capDir[MAX_PATH] = {};
		UINT64 capId = 0;
		ParityRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(cap1C.c_str()), "F15 1C begin audit dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		ParityRequire(DX12FrameAnalysisState::GetPath(capDir, MAX_PATH, &capId), "F15 1C get path");
		DX12CaptureLedger::BeginCapture(103);
		const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();

		const D3D12_VIEWPORT vp4{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc4{ 0, 0, 4, 4 };
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetPipelineState(psoGreen.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->ExecuteIndirect(cmdSig.Get(), 1, argBuf.Get(), 0, cntBuf.Get(), 0);
		ctx.SubmitAndWait();
		DX12ReadbackPublishReady();

		ParityRequire(DX12FrameAnalysis::EndCapture(capId) == capId, "F15 1C end capture");
		DX12FrameAnalysis::FinishCommandReadbacks(capDir, capId);
		DX12FrameAnalysis::End(capId);
		DX12CaptureLedger::EndCapture(ledgerId, capId);
		DX12CaptureLedger::Clear(ledgerId);

		const auto indBufs = listFiles(cap1C, L"indirect-", L".buf");
		const auto indTxts = listFiles(cap1C, L"indirect-", L".txt");
		bool sawArgs = false, sawCount = false;
		for (const auto &p : indBufs) {
			const auto b = readBytes(p);
			if (b.size() == sizeof(drawArgs) && std::memcmp(b.data(), &drawArgs, sizeof(drawArgs)) == 0)
				sawArgs = true;
			if (b.size() == sizeof(drawCount) && std::memcmp(b.data(), &drawCount, sizeof(drawCount)) == 0)
				sawCount = true;
		}
		ParityRequire(sawArgs && sawCount && indTxts.size() >= 2,
			"F15 1C dump_indirect captured both ExecuteIndirect arguments and count buffer in .buf and .txt");
	}

	{
		// 1D: hold multi-frame capture keeps capturing while analyse_frame held and prefixes <frameNo>.
		reloadIni("[Hunting]\nhunting = 1\nanalyse_options = hold buf\n");
		const auto cap1D = captureRoot / L"cap1D";
		wchar_t capDir[MAX_PATH] = {};
		UINT64 capId = 0;
		ParityRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(cap1D.c_str()), "F15 1D begin audit dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		ParityRequire(DX12FrameAnalysisState::GetPath(capDir, MAX_PATH, &capId), "F15 1D get path");
		DX12CaptureLedger::BeginCapture(104);
		const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();

		ParityRequire(DX12FrameAnalysisState::IsHoldMode() && DX12FrameAnalysisState::CurrentFrameNumber() == 1,
			"F15 1D hold mode active at frame 1");
		DX12FrameAnalysisState::SetAnalyseFrameHeld(true);
		const uint32_t f1Word = 0x11111111u;
		const uint32_t f2Word = 0x22222222u;
		ParityRequire(DX12FrameAnalysis::WriteCommandBuffer(capDir, 1, L"frame1",
			DX12AnalysisOptions::Binary, &f1Word, sizeof(f1Word), 4, capId, 0), "F15 1D write frame 1 dump");
		// While held, EndCapture advances to frame 2 and returns 0!
		ParityRequire(DX12FrameAnalysis::EndCapture(capId) == 0 &&
			DX12FrameAnalysisState::IsCapturing() &&
			DX12FrameAnalysisState::CurrentFrameNumber() == 2,
			"F15 1D EndCapture while analyse_frame held keeps capturing and increments frame to 2");
		ParityRequire(DX12FrameAnalysis::WriteCommandBuffer(capDir, 2, L"frame2",
			DX12AnalysisOptions::Binary, &f2Word, sizeof(f2Word), 4, capId, 0), "F15 1D write frame 2 dump");
		DX12FrameAnalysisState::SetAnalyseFrameHeld(false);
		ParityRequire(DX12FrameAnalysis::EndCapture(capId) == capId,
			"F15 1D EndCapture after release completes hold session");
		DX12FrameAnalysis::End(capId);
		DX12CaptureLedger::EndCapture(ledgerId, capId);
		DX12CaptureLedger::Clear(ledgerId);

		const auto f1Files = listFiles(cap1D, L"1.cmd-", L".buf");
		const auto f2Files = listFiles(cap1D, L"2.cmd-", L".buf");
		ParityRequire(f1Files.size() == 1 && f2Files.size() == 1,
			"F15 1D hold mode emitted frame-prefixed 1.cmd-* and 2.cmd-* files");
	}

	{
		// 1E: jpg / jpg_dds + share_dupes + symlink + filename_reg + filename_handle
		const auto cap1E_A = captureRoot / L"FrameAnalysis-A";
		const auto cap1E_B = captureRoot / L"FrameAnalysis-B";
		std::filesystem::create_directories(cap1E_A);
		std::filesystem::create_directories(cap1E_B);

		wchar_t sharedDirA[MAX_PATH] = {}, sharedDirB[MAX_PATH] = {};
		ParityRequire(DX12ResourceDumpCore::GetDedupedDirectory(cap1E_A.c_str(), true, sharedDirA, MAX_PATH) &&
			DX12ResourceDumpCore::GetDedupedDirectory(cap1E_B.c_str(), true, sharedDirB, MAX_PATH) &&
			std::wstring(sharedDirA) == std::wstring(sharedDirB) &&
			std::wstring(sharedDirA).ends_with(L"FrameAnalysisDeduped"),
			"F15 1E share_dupes resolves both captures to shared sibling FrameAnalysisDeduped directory");
		ParityRequire(DX12ResourceDumpCore::EnsureDirectory(sharedDirA), "F15 1E create shared deduped dir");

		// Build a 4x4 RGBA8 DumpTask and write jpg_dds + per-call link with filename_reg | filename_handle | symlink | hold
		DumpTask task;
		task.isTexture = true;
		task.sourceKind = DumpTaskSource::Output;
		task.outputBinding.drawId = 7;
		task.outputBinding.slot = 0;
		task.outputBinding.kind = DescriptorKind::RTV;
		task.source = reinterpret_cast<ID3D12Resource *>(uintptr_t{ 0x12340000 });
		task.desc = makeTex2dDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		task.textureFormats = DX12AnalysisOptions::Fmt2dJps;
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
		UINT rows = 0;
		UINT64 rowBytes = 0, totalBytes = 0;
		ctx.nativeDevice->GetCopyableFootprints(&task.desc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
		task.copyBytes = totalBytes;
		task.textureLayouts.push_back(fp);
		task.textureRows.push_back(rows);
		task.textureRowSizes.push_back(rowBytes);
		std::vector<uint8_t> pixels(static_cast<size_t>(totalBytes), 0);
		for (UINT y = 0; y < 4; ++y) {
			for (UINT x = 0; x < 4; ++x) {
				auto *px = pixels.data() + y * fp.Footprint.RowPitch + x * 4;
				px[0] = 255; px[1] = 128; px[2] = 0; px[3] = 255;
			}
		}
		DX12ResourceDumpFileWriter::TextViews textViews;
		DX12ResourceDumpFileWriter::WriteMappedBindings(sharedDirA, task, {}, pixels.data(), textViews);
		ParityRequire(!task.jpegFile.empty() && task.primaryFile == task.jpegFile &&
			std::filesystem::exists(std::filesystem::path(sharedDirA) / task.jpegFile),
			"F15 1E jpg texture option emitted JPEG file into shared deduped dir");
		const auto jpgBytes = readBytes(std::filesystem::path(sharedDirA) / task.jpegFile);
		ParityRequire(jpgBytes.size() > 16 &&
			static_cast<uint8_t>(jpgBytes[0]) == 0xFF && static_cast<uint8_t>(jpgBytes[1]) == 0xD8,
			"F15 1E JPEG starts with valid SOI marker 0xFF 0xD8");

		// jpg_dds fallback on BC1_UNORM (compressed formats cannot be JPEG-encoded -> falls back to DDS!)
		DumpTask bcTask = task;
		bcTask.desc = makeTex2dDesc(4, 4, DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_NONE);
		bcTask.textureFormats = DX12AnalysisOptions::Fmt2dAuto;
		bcTask.textureLayouts.clear();
		bcTask.textureRows.clear();
		bcTask.textureRowSizes.clear();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT bfp{};
		UINT brows = 0;
		UINT64 browBytes = 0, btotal = 0;
		ctx.nativeDevice->GetCopyableFootprints(&bcTask.desc, 0, 1, 0, &bfp, &brows, &browBytes, &btotal);
		bcTask.copyBytes = btotal;
		bcTask.textureLayouts.push_back(bfp);
		bcTask.textureRows.push_back(brows);
		bcTask.textureRowSizes.push_back(browBytes);
		std::vector<uint8_t> bcPixels(static_cast<size_t>(btotal), 0);
		DX12ResourceDumpFileWriter::WriteMappedBindings(sharedDirA, bcTask, {}, bcPixels.data(), textViews);
		ParityRequire(bcTask.jpegFile.empty() && bcTask.primaryFile.ends_with(L".dds") &&
			std::filesystem::exists(std::filesystem::path(sharedDirA) / bcTask.primaryFile),
			"F15 1E jpg_dds fell back to .dds for compressed BC1_UNORM texture format");

		// Per-call link naming with filename_reg | filename_handle | symlink | hold
		wchar_t linkName[MAX_PATH] = {};
		const unsigned linkOpts = DX12AnalysisOptions::Symlink | DX12AnalysisOptions::FilenameReg |
			DX12AnalysisOptions::FilenameHandle | DX12AnalysisOptions::Hold;
		DX12ResourceDumpNaming::BuildPerCallLinkName(task, linkOpts, true, 3, L"jpg", linkName, MAX_PATH);
		const std::wstring linkNameStr(linkName);
		ParityRequire(linkNameStr.starts_with(L"o0-3.d000007@") && linkNameStr.ends_with(L".jpg"),
			"F15 1E filename_reg + filename_handle + hold built o0-3.d000007@<ptr>.jpg");
		const std::wstring linkFull = (cap1E_A / linkNameStr).wstring();
		const std::wstring dedupeFull = (std::filesystem::path(sharedDirA) / task.jpegFile).wstring();
		const char *linkKind = DX12ResourceDumpFileWriter::CreateDedupedFileLink(linkFull, dedupeFull, true);
		ParityRequire(linkKind != nullptr && readBytes(linkFull) == jpgBytes,
			"F15 1E symlink/hardlink/copy per-call link resolves to exact deduped JPEG bytes");
	}

	// -----------------------------------------------------------------------
	// Subtest 2: Extended dump = targets
	//   Named ->Region, vb[$slot]->Region, ib, ps-cb0->Region, iniparams->Region,
	//   ps-t[0:1] slot range, o0, oD, PoolBuf[0:1], PoolTex[0], plus negative/skip cases
	// -----------------------------------------------------------------------
	{
		// Write fixture binary & DDS files
		const std::array<uint32_t, 8> buf0Words{ 10u, 20u, 30u, 40u, 50u, 60u, 70u, 80u };
		const std::array<uint32_t, 4> buf1Words{ 101u, 102u, 103u, 104u };
		std::ofstream(dir / L"buf0.bin", std::ios::binary).write(reinterpret_cast<const char *>(buf0Words.data()), sizeof(buf0Words));
		std::ofstream(dir / L"buf1.bin", std::ios::binary).write(reinterpret_cast<const char *>(buf1Words.data()), sizeof(buf1Words));
		WriteSolidRgba8Dds(dir / L"pool_red.dds", 255, 0, 0, 255);

		std::ostringstream ini;
		ini << "[Hunting]\nhunting = 1\nanalyse_options = buf dds\n"
			"[Constants]\nglobal $slot = 0\nx0 = 1.5\ny0 = 2.5\nz0 = 3.5\nw0 = 4.5\n"
			"[ResourceBuf0]\ntype = Buffer\nstride = 4\nfilename = buf0.bin\n"
			"[ResourceBuf1]\ntype = Buffer\nstride = 4\nfilename = buf1.bin\n"
			"[PoolBuf]\ntype = Buffer\nstride = 4\npool_index_type = ring\npool_size = 2\n"
			"[PoolTex]\npool_index_type = ring\npool_size = 2\nfilename = pool_red.dds\n"
			"[ShaderOverrideExtDump]\nhash = " << std::hex << psSampleExtHash << std::dec << "\n"
			"PoolBuf[0] = ref ResourceBuf0\n"
			"PoolBuf[1] = ref ResourceBuf1\n"
			"dump = buf ResourceBuf0->Region(4, 8)\n"
			"dump = buf vb[$slot]->Region(4, 8)\n"
			"dump = buf ib\n"
			"dump = buf ps-cb0->Region(0, 16)\n"
			"dump = buf iniparams->Region(0, 16)\n"
			"dump = jpg ps-t[0:1]\n"
			"dump = jpg desc o0\n"
			"dump = dds desc oD\n"
			"dump = buf PoolBuf[0:1]\n"
			"dump = jpg PoolTex[0]\n"
			"dump = buf ResourceBuf0->Region(9999, 8)\n"
			"dump = jpg ps-t99\n"
			"dump = buf o0->Region(0, 4)\n";
		reloadIni(ini.str());

		// GPU VB (DEFAULT heap!), IB (UPLOAD), CB0 (UPLOAD), SRV t0/t1 (DEFAULT textures), RT o0, DSV oD
		const auto vbUploadDesc = makeBufDesc(32);
		ComPtr<ID3D12Resource> vbUpload, vbDefault, ibUpload, cbUpload;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &vbUploadDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vbUpload)), "F15 S2 vbUpload");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &vbUploadDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&vbDefault)), "F15 S2 vbDefault");
		const std::array<uint32_t, 8> vbWords{ 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u, 5u, 6u, 7u, 8u };
		{
			void *p = nullptr;
			ParityCheckHr(vbUpload->Map(0, nullptr, &p), "F15 S2 map vbUpload");
			std::memcpy(p, vbWords.data(), sizeof(vbWords));
			vbUpload->Unmap(0, nullptr);
		}
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &vbUploadDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ibUpload)), "F15 S2 ibUpload");
		const std::array<uint32_t, 3> ibWords{ 0u, 1u, 2u };
		{
			void *p = nullptr;
			ParityCheckHr(ibUpload->Map(0, nullptr, &p), "F15 S2 map ibUpload");
			std::memcpy(p, ibWords.data(), sizeof(ibWords));
			ibUpload->Unmap(0, nullptr);
		}
		const auto cbDesc = makeBufDesc(256);
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cbUpload)), "F15 S2 cbUpload");
		const std::array<float, 4> cbVals{ 1.0f, 2.0f, 3.0f, 4.0f };
		{
			void *p = nullptr;
			ParityCheckHr(cbUpload->Map(0, nullptr, &p), "F15 S2 map cbUpload");
			std::memcpy(p, cbVals.data(), sizeof(cbVals));
			cbUpload->Unmap(0, nullptr);
		}

		const auto rtDesc = makeTex2dDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		const auto dsvDesc = makeTex2dDesc(4, 4, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		ComPtr<ID3D12Resource> texT0, texT1, rtO0, dsvOd;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texT0)), "F15 S2 texT0");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texT1)), "F15 S2 texT1");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtO0)), "F15 S2 rtO0");
		D3D12_CLEAR_VALUE dsvClear{ DXGI_FORMAT_D32_FLOAT, {} };
		dsvClear.DepthStencil.Depth = 0.5f;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &dsvDesc,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, &dsvClear, IID_PPV_ARGS(&dsvOd)), "F15 S2 dsvOd");

		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		D3D12_DESCRIPTOR_HEAP_DESC dsvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		D3D12_DESCRIPTOR_HEAP_DESC srvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap, srvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "F15 S2 rtvHeap");
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)), "F15 S2 dsvHeap");
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHd, IID_PPV_ARGS(&srvHeap)), "F15 S2 srvHeap");
		const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const auto rtvT0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvT1{ rtvT0.ptr + rtvInc };
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvO0{ rtvT0.ptr + 2 * rtvInc };
		const auto dsvH = dsvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(texT0.Get(), nullptr, rtvT0);
		ctx.wrappedDevice->CreateRenderTargetView(texT1.Get(), nullptr, rtvT1);
		ctx.wrappedDevice->CreateRenderTargetView(rtO0.Get(), nullptr, rtvO0);
		ctx.wrappedDevice->CreateDepthStencilView(dsvOd.Get(), nullptr, dsvH);

		D3D12_SHADER_RESOURCE_VIEW_DESC srvD{};
		srvD.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvD.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvD.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvD.Texture2D.MipLevels = 1;
		const auto srvCpu0 = srvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu1{ srvCpu0.ptr + srvInc };
		ctx.wrappedDevice->CreateShaderResourceView(texT0.Get(), &srvD, srvCpu0);
		ctx.wrappedDevice->CreateShaderResourceView(texT1.Get(), &srvD, srvCpu1);

		// Initialize vbDefault, texT0 (green), texT1 (blue), rtO0 (magenta), dsvOd (0.5)
		const float green[4] = { 0, 1, 0, 1 };
		const float blue[4] = { 0, 0, 1, 1 };
		const float magenta[4] = { 1, 0, 1, 1 };
		ctx.Reset();
		ctx.list->CopyBufferRegion(vbDefault.Get(), 0, vbUpload.Get(), 0, 32);
		ctx.list->ClearRenderTargetView(rtvT0, green, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtvT1, blue, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtvO0, magenta, 0, nullptr);
		ctx.list->ClearDepthStencilView(dsvH, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
		D3D12_RESOURCE_BARRIER initBarriers[3]{};
		initBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		initBarriers[0].Transition = { vbDefault.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
		initBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		initBarriers[1].Transition = { texT0.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		initBarriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		initBarriers[2].Transition = { texT1.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(3, initBarriers);
		ctx.SubmitAndWait();

		const auto capS2 = captureRoot / L"capS2";
		wchar_t capDir[MAX_PATH] = {};
		UINT64 capId = 0;
		ParityRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(capS2.c_str()), "F15 S2 begin audit dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		ParityRequire(DX12FrameAnalysisState::GetPath(capDir, MAX_PATH, &capId), "F15 S2 get path");
		DX12CaptureLedger::BeginCapture(105);
		const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();

		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		const D3D12_VERTEX_BUFFER_VIEW vbv{ vbDefault->GetGPUVirtualAddress(), 32, 4 };
		const D3D12_INDEX_BUFFER_VIEW ibv{ ibUpload->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R32_UINT };
		const D3D12_VIEWPORT vp4{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc4{ 0, 0, 4, 4 };

		ctx.Reset();
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetGraphicsRootConstantBufferView(1, cbUpload->GetGPUVirtualAddress());
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->OMSetRenderTargets(1, &rtvO0, FALSE, &dsvH);
		ctx.list->SetPipelineState(psoSampleExt.Get());
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		ctx.SubmitAndWait();
		DX12ReadbackPublishReady();

		ParityRequire(DX12FrameAnalysis::EndCapture(capId) == capId, "F15 S2 end capture");
		DX12FrameAnalysis::FinishCommandReadbacks(capDir, capId);
		DX12FrameAnalysis::End(capId);
		DX12CaptureLedger::EndCapture(ledgerId, capId);
		DX12CaptureLedger::Clear(ledgerId);

		const auto findCmdFile = [&](const std::wstring &substr, const std::wstring &ext) -> std::filesystem::path {
			for (const auto &p : listFiles(capS2, L"cmd-", ext)) {
				const auto name = IniDocumentText::ToLower(p.filename().wstring());
				if (name.find(substr) != std::wstring::npos)
					return p;
			}
			return {};
		};
		const auto pResRegion = findCmdFile(L"resourcebuf0", L".buf");
		const auto pVbRegion = findCmdFile(L"vb[$slot]", L".buf");
		const auto pIb = findCmdFile(L"-ib.", L".buf");
		const auto pCb0 = findCmdFile(L"ps-cb0", L".buf");
		const auto pIniParams = findCmdFile(L"iniparams", L".buf");
		const auto pT0 = findCmdFile(L"_slot0.", L".jpg");
		const auto pT1 = findCmdFile(L"_slot1.", L".jpg");
		const auto pO0Jpg = findCmdFile(L"-o0.", L".jpg");
		const auto pO0Dsc = findCmdFile(L"-o0.", L".dsc");
		const auto pOdDds = findCmdFile(L"-od.", L".dds");
		const auto pOdDsc = findCmdFile(L"-od.", L".dsc");
		const auto pPoolBuf0 = findCmdFile(L"poolbuf[0]", L".buf");
		const auto pPoolBuf1 = findCmdFile(L"poolbuf[1]", L".buf");
		const auto pPoolTex0 = findCmdFile(L"pooltex[0]", L".jpg");

		ParityRequire(!pResRegion.empty(), "F15 S2 ResourceBuf0->Region(4,8) dumped");
		{
			const auto b = readBytes(pResRegion);
			const std::array<uint32_t, 2> exp{ 20u, 30u };
			ParityRequire(b.size() == 8 && std::memcmp(b.data(), exp.data(), 8) == 0,
				"F15 S2 ResourceBuf0->Region(4,8) exact slice bytes");
		}
		ParityRequire(!pVbRegion.empty(), "F15 S2 vb[$slot]->Region(4,8) dumped from DEFAULT GPU VB");
		{
			const auto b = readBytes(pVbRegion);
			const std::array<uint32_t, 2> exp{ 0x22222222u, 0x33333333u };
			ParityRequire(b.size() == 8 && std::memcmp(b.data(), exp.data(), 8) == 0,
				"F15 S2 vb[$slot]->Region(4,8) exact GPU VB bytes");
		}
		ParityRequire(!pIb.empty(), "F15 S2 ib dumped");
		{
			const auto b = readBytes(pIb);
			ParityRequire(b.size() == 12 && std::memcmp(b.data(), ibWords.data(), 12) == 0,
				"F15 S2 ib exact index bytes");
		}
		ParityRequire(!pCb0.empty(), "F15 S2 ps-cb0->Region(0,16) dumped");
		{
			const auto b = readBytes(pCb0);
			ParityRequire(b.size() == 16 && std::memcmp(b.data(), cbVals.data(), 16) == 0,
				"F15 S2 ps-cb0->Region(0,16) exact constant buffer floats");
		}
		ParityRequire(!pIniParams.empty(), "F15 S2 iniparams->Region(0,16) dumped");
		{
			const auto b = readBytes(pIniParams);
			const std::array<float, 4> expIni{ 1.5f, 2.5f, 3.5f, 4.5f };
			ParityRequire(b.size() == 16 && std::memcmp(b.data(), expIni.data(), 16) == 0,
				"F15 S2 iniparams->Region(0,16) exact IniParams floats");
		}
		const auto isValidJpeg = [&](const std::filesystem::path &p) {
			if (p.empty()) return false;
			const auto b = readBytes(p);
			return b.size() > 16 && static_cast<uint8_t>(b[0]) == 0xFF && static_cast<uint8_t>(b[1]) == 0xD8;
		};
		ParityRequire(isValidJpeg(pT0) && isValidJpeg(pT1),
			"F15 S2 ps-t[0:1] slot range dumped valid JPEGs for both slot 0 and slot 1");
		ParityRequire(isValidJpeg(pO0Jpg) && !pO0Dsc.empty() &&
			readBytes(pO0Dsc).find("type=Texture2D width=4 height=4") != std::string::npos,
			"F15 S2 o0 dumped valid JPEG and .dsc");
		ParityRequire(!pOdDds.empty() && readBytes(pOdDds).starts_with("DDS ") && !pOdDsc.empty() &&
			readBytes(pOdDsc).find("D32_FLOAT") != std::string::npos,
			"F15 S2 oD dumped valid DDS and D32_FLOAT .dsc");
		ParityRequire(!pPoolBuf0.empty() && readBytes(pPoolBuf0).size() == sizeof(buf0Words) &&
			!pPoolBuf1.empty() && readBytes(pPoolBuf1).size() == sizeof(buf1Words),
			"F15 S2 PoolBuf[0:1] general pool range dumped both buffer slots");
		ParityRequire(isValidJpeg(pPoolTex0),
			"F15 S2 PoolTex[0] file texture pool dumped valid JPEG");

		const auto logS2 = readBytes(capS2 / L"log.jsonl");
		ParityRequire(logS2.find("\"reason\":\"region_out_of_bounds\"") != std::string::npos &&
			logS2.find("\"reason\":\"slot_unbound\"") != std::string::npos &&
			logS2.find("\"reason\":\"region_not_supported_for_texture\"") != std::string::npos,
			"F15 S2 negative/boundary dump targets cleanly logged CommandDumpSkipped reasons");
	}

	// -----------------------------------------------------------------------
	// Subtest 3: Native Render Pass (BeginRenderPass / EndRenderPass) deferred readback
	//   - Both GPU texture (o0) and DEFAULT-heap GPU buffer (vb0->Region) deferred inside Render Pass
	//   - Flushed cleanly right after EndRenderPass() with 0 D3D12 Debug Layer errors!
	//   - Suspending pass cleanly skips with unsafe_copy_scope and 0 Debug Layer errors!
	// -----------------------------------------------------------------------
	{
		ComPtr<ID3D12GraphicsCommandList4> list4;
		ParityCheckHr(ctx.list.As(&list4), "F15 S3 QueryInterface ID3D12GraphicsCommandList4");

		std::ostringstream ini;
		ini << "[Hunting]\nhunting = 1\nanalyse_options = buf dds\n"
			"[ShaderOverrideRpDump]\nhash = " << std::hex << psGreenHash << std::dec << "\n"
			"dump = jpg o0\n"
			"dump = buf vb0->Region(0, 16)\n";
		reloadIni(ini.str());

		const auto rtDesc = makeTex2dDesc(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		ComPtr<ID3D12Resource> rtPass;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtPass)), "F15 S3 rtPass");
		D3D12_DESCRIPTOR_HEAP_DESC rtvHd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		ParityCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap)), "F15 S3 rtvHeap");
		const auto rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtPass.Get(), nullptr, rtvH);

		const auto vbDesc = makeBufDesc(32);
		ComPtr<ID3D12Resource> vbUp, vbDef;
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &vbDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vbUp)), "F15 S3 vbUp");
		ParityCheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &vbDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&vbDef)), "F15 S3 vbDef");
		const std::array<uint32_t, 4> rpVbWords{ 0xFEEDFACEu, 0x12345678u, 0x9ABCDEF0u, 0x0BADF00Du };
		{
			void *p = nullptr;
			ParityCheckHr(vbUp->Map(0, nullptr, &p), "F15 S3 map vbUp");
			std::memcpy(p, rpVbWords.data(), sizeof(rpVbWords));
			vbUp->Unmap(0, nullptr);
		}
		ctx.Reset();
		ctx.list->CopyBufferRegion(vbDef.Get(), 0, vbUp.Get(), 0, sizeof(rpVbWords));
		D3D12_RESOURCE_BARRIER toVb{};
		toVb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toVb.Transition = { vbDef.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
		ctx.list->ResourceBarrier(1, &toVb);
		ctx.SubmitAndWait();

		const auto capS3 = captureRoot / L"capS3";
		wchar_t capDir[MAX_PATH] = {};
		UINT64 capId = 0;
		ParityRequire(DX12FrameAnalysisState::BeginAtDirectoryForAudit(capS3.c_str()), "F15 S3 begin audit dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		ParityRequire(DX12FrameAnalysisState::GetPath(capDir, MAX_PATH, &capId), "F15 S3 get path");
		DX12CaptureLedger::BeginCapture(106);
		const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();

		D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt{};
		rpRt.cpuDescriptor = rtvH;
		rpRt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
		rpRt.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rpRt.BeginningAccess.Clear.ClearValue.Color[3] = 1.0f;
		rpRt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

		const D3D12_VERTEX_BUFFER_VIEW vbv{ vbDef->GetGPUVirtualAddress(), 32, 4 };
		const D3D12_VIEWPORT vp4{ 0, 0, 4, 4, 0, 1 };
		const D3D12_RECT sc4{ 0, 0, 4, 4 };

		ctx.Reset();
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(psoGreen.Get());
		// Normal Render Pass -> queues deferred texture + buffer readbacks, flushes right after EndRenderPass()!
		list4->BeginRenderPass(1, &rpRt, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		list4->EndRenderPass();
		ctx.SubmitAndWait();
		DX12ReadbackPublishReady();

		// Suspending Render Pass -> cleanly skips with unsafe_copy_scope, 0 Debug Layer errors!
		ComPtr<ID3D12CommandAllocator> resumeAlloc;
		ComPtr<ID3D12GraphicsCommandList> resumeList;
		ComPtr<ID3D12GraphicsCommandList4> resumeList4;
		ParityCheckHr(ctx.wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&resumeAlloc)),
			"F15 S3 resume allocator");
		ParityCheckHr(ctx.wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, resumeAlloc.Get(), nullptr,
			IID_PPV_ARGS(&resumeList)), "F15 S3 resume list");
		ParityCheckHr(resumeList.As(&resumeList4), "F15 S3 resume list4");
		D3D12_RENDER_PASS_RENDER_TARGET_DESC rpPreserve = rpRt;
		rpPreserve.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
		ctx.Reset();
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(gfxRs.Get());
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(psoGreen.Get());
		list4->BeginRenderPass(1, &rpPreserve, nullptr, D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		list4->EndRenderPass();
		ParityCheckHr(ctx.list->Close(), "F15 S3 close suspending list");
		resumeList4->BeginRenderPass(1, &rpPreserve, nullptr, D3D12_RENDER_PASS_FLAG_RESUMING_PASS);
		resumeList4->EndRenderPass();
		ParityCheckHr(resumeList->Close(), "F15 S3 close resuming list");
		ID3D12CommandList *pairLists[2] = { ctx.list.Get(), resumeList.Get() };
		ctx.queue->ExecuteCommandLists(2, pairLists);
		++ctx.fenceValue;
		ParityCheckHr(ctx.queue->Signal(ctx.fence.Get(), ctx.fenceValue), "F15 S3 signal fence");
		if (ctx.fence->GetCompletedValue() < ctx.fenceValue) {
			ParityCheckHr(ctx.fence->SetEventOnCompletion(ctx.fenceValue, ctx.fenceEvent), "F15 S3 fence event");
			ParityRequire(WaitForSingleObject(ctx.fenceEvent, 15000) == WAIT_OBJECT_0, "F15 S3 wait fence");
		}
		ctx.DumpDebugMessages();
		DX12ReadbackPublishReady();

		ParityRequire(DX12FrameAnalysis::EndCapture(capId) == capId, "F15 S3 end capture");
		DX12FrameAnalysis::FinishCommandReadbacks(capDir, capId);
		DX12FrameAnalysis::End(capId);
		DX12CaptureLedger::EndCapture(ledgerId, capId);
		DX12CaptureLedger::Clear(ledgerId);

		const auto rpJpgs = listFiles(capS3, L"cmd-", L".jpg");
		const auto rpBufs = listFiles(capS3, L"cmd-", L".buf");
		const auto rpLog = readBytes(capS3 / L"log.jsonl");
		ParityRequire(rpLog.find("\"func\":\"RenderPassReadbackDeferred\"") != std::string::npos &&
			rpLog.find("\"kind\":\"texture\"") != std::string::npos &&
			rpLog.find("\"kind\":\"buffer\"") != std::string::npos &&
			rpLog.find("\"reason\":\"unsafe_copy_scope\"") != std::string::npos,
			"F15 S3 logged RenderPassReadbackDeferred for texture & buffer and skipped suspending pass cleanly");
		ParityRequire(rpJpgs.size() == 1 && rpBufs.size() == 1,
			"F15 S3 flushed deferred Render Pass o0 .jpg and vb0 .buf after EndRenderPass");
		const auto jpgB = readBytes(rpJpgs.front());
		const auto bufB = readBytes(rpBufs.front());
		ParityRequire(jpgB.size() > 16 && static_cast<uint8_t>(jpgB[0]) == 0xFF && static_cast<uint8_t>(jpgB[1]) == 0xD8 &&
			bufB.size() == sizeof(rpVbWords) && std::memcmp(bufB.data(), rpVbWords.data(), sizeof(rpVbWords)) == 0,
			"F15 S3 deferred Render Pass outputs contain valid JPEG and exact GPU vertex buffer bytes");
	}

	// Clean up
	reloadIni("[Constants]\n");
	ParityRequire(ctx.debugErrorCount == 0, "F15 zero D3D12 Debug Layer errors across all Frame Analysis & Render Pass tests");
	std::filesystem::remove_all(dir);
	std::puts("PASS DX12 F15 Frame Analysis F8 full parity (analyse_options, dump_indirect, dump_on_unmap/update, clear_rt, hold, share_dupes/symlink/jpg, extended dump targets & Render Pass deferred readback)");
}

} // namespace

bool RunDx12ParityAuditFlag(int argc, char **argv, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--clear-builtin-overlay") == 0) {
		TestClearEventsBuiltInsAndOverlay(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--post-restore-and-abort") == 0) {
		TestPostRestoreAndAbort(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--stages-dynamic-slots-ranges") == 0) {
		TestStagesDynamicSlotsAndRanges(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--copy-options-region-resource") == 0) {
		TestCopyOptionsRegionAndResourceOptions(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--clear-and-gpu-store") == 0) {
		TestFullClearAndGpuSyncStore(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--general-pools") == 0) {
		TestGeneralPoolsSpatialExpirationPersistence(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--identity-getters-reflection-hashes") == 0) {
		TestIdentityGettersReflectionHashesAndDrawGate(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--dhash-filters-snapshots") == 0) {
		TestDHashFiltersAndTextureSnapshots(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--texture-override-creation-fuzzy") == 0) {
		TestTextureOverrideCreationAndFuzzyMatching(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--shaderfixes-dxil-decompile-decls") == 0) {
		TestShaderFixesDxilDecompileAndDecls(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--customshader-indirect-parity") == 0) {
		TestF13CustomShaderIndirectParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--hunting-full-parity") == 0) {
		TestF14HuntingFullParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--frame-analysis-full-parity") == 0) {
		TestF15FrameAnalysisFullParity(device);
		return true;
	}
	return false;
}
